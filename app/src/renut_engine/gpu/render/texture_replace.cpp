/**
 * @file    gpu/render/texture_replace.cpp
 * @brief   Load-time texture replacement keyed by content hash (see texture_replace.h).
 */
#include "renut_engine/gpu/render/texture_replace.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_set>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <rex/cvar.h>

#include "renut_engine/gpu/banjo_renut_tuning.h"
#include "renut_engine/gpu/guest/guest_memory.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#include "renut_engine/gpu/log.h"

REXCVAR_DEFINE_STRING(wwe2k14_button_icons, "auto", "WWE2K14",
                      "The button prompts: Nintendo Switch buttons by position (\"position\": the Xbox A, the bottom "
                      "button, shows as the Switch B, the bottom one there, and so on), by letter (\"letter\": the Xbox "
                      "A shows as the Switch A), \"xbox\" for the game's own, or \"auto\": as the controls go "
                      "(input_xbox_layout: by position when on, by letter when off; by position on the PC). Read when a "
                      "texture is loaded: set it before starting");

REXCVAR_DEFINE_INT32(wwe2k14_tex_dump_dds, 0, "WWE2K14",
                     "Write each distinct texture of at most this many texels wide and high (level 0, BC1-3 and 8:8:8:8 "
                     "only) as texdump_dds/<hash>_<width>x<height>_<format>.dds beside the executable, once per "
                     "content hash: the hash wwe2k14_button_icons' replacements are keyed by (0 = off)");

REXCVAR_DEFINE_INT32(wwe2k14_tex_dump_dds_after, 0, "WWE2K14",
                     "wwe2k14_tex_dump_dds starts this many seconds after the first texture upload (dumping slows the "
                     "boot down; set it to reach a later screen first)");

REXCVAR_DEFINE_INT32(wwe2k14_dds_sweep_at, 0, "WWE2K14",
                     "PC: this many seconds after the first texture upload, scan guest memory once for DDS files (the "
                     "game's PACs hold its textures as DDS, decompressed in memory once loaded) and write each as "
                     "texdump_dds/sweep_<hash>_<width>x<height>_<format>.dds, <hash> being the key texture replacements "
                     "use. Finds textures of screens the PC cannot reach yet (0 = off)");
REXCVAR_DEFINE_INT32(wwe2k14_dds_sweep_count, 1, "WWE2K14",
                     "wwe2k14_dds_sweep_at: how many sweeps, wwe2k14_dds_sweep_every seconds apart (a PAC's DDS files "
                     "stay in memory only while it loads)");
REXCVAR_DEFINE_INT32(wwe2k14_dds_sweep_every, 2, "WWE2K14", "wwe2k14_dds_sweep_count: seconds between sweeps");

#if defined(__SWITCH__)
REXCVAR_DECLARE(bool, input_xbox_layout);  // sdk/src/input/switch/switch_input_driver.cpp
#endif

namespace renut::gpu {
namespace {

// One rectangle of a level, in host blocks (texels for uncompressed formats, 4x4 blocks for BC): rows of
// w * host_block_bytes bytes, packed, per icon set (the same data when the sets agree).
struct ReplacementPatch {
  uint32_t level, x, y, w, h;
  const uint8_t *by_position;
  const uint8_t *by_letter;
};

// The rectangles of a texture that are replaced; the rest of it stays the game's.
struct TextureReplacement {
  uint64_t hash;  // XXH3 of level 0's staging rows (packed)
  uint32_t width, height;
  plume::RenderFormat host;
  uint32_t patch_count;
  const ReplacementPatch *patches;
};

#include "renut_engine/gpu/render/texture_replace_data.inc"

enum class IconSet { Xbox, Position, Letter };

IconSet ChosenIconSet() {
  static const IconSet set = [] {
    std::string v = REXCVAR_GET(wwe2k14_button_icons);
    for (char &c : v)
      c = char(std::tolower(static_cast<unsigned char>(c)));
    if (v == "xbox" || v == "off" || v == "none" || v == "0")
      return IconSet::Xbox;
    if (v == "letter")
      return IconSet::Letter;
    if (v == "position")
      return IconSet::Position;
#if defined(__SWITCH__)
    return REXCVAR_GET(input_xbox_layout) ? IconSet::Position : IconSet::Letter;
#else
    return IconSet::Position;
#endif
  }();
  return set;
}

const TextureReplacement *FindReplacement(uint64_t hash, uint32_t width, uint32_t height, plume::RenderFormat host) {
  for (const TextureReplacement &r : kTextureReplacements) {
    if (r.hash == hash && r.width == width && r.height == height && r.host == host)
      return &r;
  }
  return nullptr;
}

// Whether any built-in replacement has this size (the cheap test before hashing).
bool ReplacementSize(uint32_t width, uint32_t height) {
  for (const TextureReplacement &r : kTextureReplacements) {
    if (r.width && r.width == width && r.height == height)
      return true;
  }
  return false;
}

// The texture whose level 0 was replaced last, which its later levels follow (fills come level by level).
struct Follow {
  uint32_t page = 0;
  const TextureReplacement *replacement = nullptr;
};
Follow g_follow;

uint64_t PackedHash(const uint8_t *dst, uint32_t row_bytes, uint32_t rows, uint32_t row_pitch) {
  if (row_pitch == row_bytes)
    return XXH3_64bits(dst, size_t(row_bytes) * rows);
  XXH3_state_t state;
  XXH3_64bits_reset(&state);
  for (uint32_t y = 0; y < rows; ++y)
    XXH3_64bits_update(&state, dst + size_t(y) * row_pitch, row_bytes);
  return XXH3_64bits_digest(&state);
}

// The patches of one level, clipped to the level's blocks.
void ApplyPatches(const TextureReplacement &r, bool letter, uint32_t level, uint32_t block_bytes, uint32_t blocks_w,
                  uint32_t blocks_h, uint8_t *dst, uint32_t row_pitch) {
  for (uint32_t i = 0; i < r.patch_count; ++i) {
    const ReplacementPatch &p = r.patches[i];
    if (p.level != level || p.x + p.w > blocks_w || p.y + p.h > blocks_h)
      continue;
    const uint8_t *src = letter ? p.by_letter : p.by_position;
    const size_t bytes = size_t(p.w) * block_bytes;
    for (uint32_t y = 0; y < p.h; ++y)
      std::memcpy(dst + size_t(p.y + y) * row_pitch + size_t(p.x) * block_bytes, src + y * bytes, bytes);
  }
}

// --- wwe2k14_tex_dump_dds -----------------------------------------------------------------------------------------

const char *DumpFormatName(plume::RenderFormat host) {
  switch (host) {
  case plume::RenderFormat::BC1_UNORM:
    return "bc1";
  case plume::RenderFormat::BC2_UNORM:
    return "bc2";
  case plume::RenderFormat::BC3_UNORM:
    return "bc3";
  case plume::RenderFormat::R8G8B8A8_UNORM:
    return "rgba8";
  default:
    return nullptr;
  }
}

void DumpDds(uint64_t hash, uint32_t width, uint32_t height, const TextureFormatInfo &info, const TextureFetch &fetch,
             const uint8_t *dst, uint32_t blocks_w, uint32_t blocks_h, uint32_t row_pitch) {
  static std::unordered_set<uint64_t> seen;
  const char *name = DumpFormatName(info.host);
  if (!name || info.decoded_blocks || !seen.insert(hash).second)
    return;
  const std::filesystem::path dir = banjo::renut_gpu::NextToExecutable("texdump_dds");
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const std::string path =
      (dir / fmt::format("{:016x}_{}x{}_{}.dds", hash, width, height, name)).string();
  FILE *f = std::fopen(path.c_str(), "wb");
  if (!f)
    return;
  const uint32_t bs = info.block_size;
  const uint32_t row_bytes = blocks_w * info.host_block_bytes;
  uint32_t header[32] = {};
  header[0] = 0x20534444u;  // "DDS "
  header[1] = 124;
  header[2] = 0x1007u | (info.compressed ? 0x80000u : 0x8u);  // caps, height, width, pixel format; linear size / pitch
  header[3] = blocks_h * bs;
  header[4] = blocks_w * bs;
  header[5] = info.compressed ? row_bytes * blocks_h : row_bytes;
  header[19] = 32;  // pixel format size
  if (info.compressed) {
    header[20] = 0x4u;  // DDPF_FOURCC
    header[21] = info.host == plume::RenderFormat::BC1_UNORM   ? 0x31545844u   // DXT1
                 : info.host == plume::RenderFormat::BC2_UNORM ? 0x33545844u   // DXT3
                                                               : 0x35545844u;  // DXT5
  } else {
    header[20] = 0x41u;  // DDPF_RGB | DDPF_ALPHAPIXELS
    header[22] = 32;
    header[23] = 0x000000FFu;
    header[24] = 0x0000FF00u;
    header[25] = 0x00FF0000u;
    header[26] = 0xFF000000u;
  }
  header[27] = 0x1000u;  // DDSCAPS_TEXTURE
  std::fwrite(header, 1, sizeof(header), f);
  for (uint32_t y = 0; y < blocks_h; ++y)
    std::fwrite(dst + size_t(y) * row_pitch, 1, row_bytes, f);
  std::fclose(f);
  RGPU_WARN("[texreplace] dumped {:016x}: {}x{} {} swizzle {:03o} page {:05X} to {}", hash, width, height, name,
            fetch.Swizzle(), fetch.BasePage(), path);
}

// wwe2k14_dds_sweep_at: every DDS file in guest physical memory (committed pages only), once.
void SweepGuestDds() {
#if defined(_WIN32)
  u8 *const base = detail::GuestPhysicalBase();
  const size_t span = size_t(512) << 20;
  const std::filesystem::path dir = banjo::renut_gpu::NextToExecutable("texdump_dds");
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  static std::unordered_set<uint64_t> seen;  // across sweeps
  size_t found = 0;
  for (size_t at = 0; at < span;) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(base + at, &mbi, sizeof(mbi)))
      break;
    const size_t region_end = std::min(span, size_t(static_cast<u8 *>(mbi.BaseAddress) - base) + mbi.RegionSize);
    if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
      const u8 *p = base + at, *end = base + region_end;
      static const u8 kMagic[8] = {'D', 'D', 'S', ' ', 0x7C, 0, 0, 0};
      while (end - p >= 128) {
        p = static_cast<const u8 *>(std::memchr(p, 'D', size_t(end - p) - 127));
        if (!p)
          break;
        if (std::memcmp(p, kMagic, 8) != 0) {
          ++p;
          continue;
        }
        uint32_t h[32];
        std::memcpy(h, p, sizeof(h));  // little-endian DDS header as stored in the PAC
        const uint32_t height = h[3], width = h[4], pf_flags = h[20], fourcc = h[21], bits = h[22];
        size_t bytes = 0;
        const char *name = nullptr;
        if ((pf_flags & 4) && (fourcc == 0x31545844u || fourcc == 0x33545844u || fourcc == 0x35545844u)) {
          const size_t block = fourcc == 0x31545844u ? 8 : 16;
          name = fourcc == 0x31545844u ? "bc1" : fourcc == 0x33545844u ? "bc2" : "bc3";
          bytes = size_t(std::max(1u, (width + 3) / 4)) * std::max(1u, (height + 3) / 4) * block;
        } else if (bits == 32) {
          name = "rgba8";
          bytes = size_t(width) * height * 4;
        }
        if (name && width && height && width <= 8192 && height <= 8192 && p + 128 + bytes <= end) {
          const uint64_t hash = XXH3_64bits(p + 128, bytes);
          if (seen.insert(hash).second) {
            const std::string path =
                (dir / fmt::format("sweep_{:016x}_{}x{}_{}.dds", hash, width, height, name)).string();
            if (FILE *f = std::fopen(path.c_str(), "wb")) {
              std::fwrite(p, 1, 128 + bytes, f);
              std::fclose(f);
              ++found;
            }
          }
        }
        p += 8;
      }
    }
    at = region_end;
  }
  RGPU_WARN("[texreplace] DDS sweep of guest memory: {} distinct textures written to {}", found, dir.string());
#endif
}

}  // namespace

bool TextureReplaceActive() {
  static const bool active =
      REXCVAR_GET(wwe2k14_tex_dump_dds) > 0 || REXCVAR_GET(wwe2k14_dds_sweep_at) > 0 || (ChosenIconSet() != IconSet::Xbox && std::size(kTextureReplacements) > 1);
  return active;
}

void ReplaceTextureFill(const TextureFormatInfo &info, const TextureFetch &fetch, uint32_t width, uint32_t height,
                        uint32_t level, uint32_t slice, uint32_t blocks_w, uint32_t blocks_h, uint8_t *dst,
                        uint32_t row_pitch) {
  if (slice != 0 || fetch.Dimension() != TextureDimension::Tex2D || fetch.Stacked())
    return;
  const uint32_t row_bytes = blocks_w * info.host_block_bytes;
  const uint32_t rows = info.decoded_blocks ? blocks_h * info.block_size : blocks_h;
  const uint32_t page = fetch.BasePage();
  // Patches are in blocks; a format the renderer decodes to texels (decoded_blocks) is not replaced.
  if (level != 0) {
    if (g_follow.replacement && g_follow.page == page && !info.decoded_blocks)
      ApplyPatches(*g_follow.replacement, ChosenIconSet() == IconSet::Letter, level, info.host_block_bytes,
                   blocks_w, blocks_h, dst, row_pitch);
    return;
  }
  if (g_follow.page == page)
    g_follow = {};
  const int32_t dump_max = REXCVAR_GET(wwe2k14_tex_dump_dds);
  static const auto start = std::chrono::steady_clock::now();
  if (const int32_t sweep_at = REXCVAR_GET(wwe2k14_dds_sweep_at); sweep_at > 0) {
    static int32_t swept = 0;
    const int32_t every = std::max(1, int32_t(REXCVAR_GET(wwe2k14_dds_sweep_every)));
    if (swept < REXCVAR_GET(wwe2k14_dds_sweep_count) &&
        std::chrono::steady_clock::now() - start >= std::chrono::seconds(sweep_at + swept * every)) {
      ++swept;
      SweepGuestDds();
    }
  }
  const bool dump = dump_max > 0 && width <= uint32_t(dump_max) && height <= uint32_t(dump_max) &&
                    std::chrono::steady_clock::now() - start >= std::chrono::seconds(REXCVAR_GET(wwe2k14_tex_dump_dds_after));
  const IconSet set = ChosenIconSet();
  const bool replace = set != IconSet::Xbox && !info.decoded_blocks && ReplacementSize(width, height);
  if (!dump && !replace)
    return;
  const uint64_t hash = PackedHash(dst, row_bytes, rows, row_pitch);
  if (dump)
    DumpDds(hash, width, height, info, fetch, dst, blocks_w, blocks_h, row_pitch);
  if (!replace)
    return;
  const TextureReplacement *r = FindReplacement(hash, width, height, info.host);
  if (!r)
    return;
  ApplyPatches(*r, set == IconSet::Letter, 0, info.host_block_bytes, blocks_w, blocks_h, dst, row_pitch);
  g_follow = {page, r};
  static uint32_t logged = 0;
  if (logged++ < 16)
    RGPU_INFO("[texreplace] {:016x} ({}x{}) replaced: Switch button icons by {}", hash, width, height,
              set == IconSet::Letter ? "letter" : "position");
}

}  // namespace renut::gpu
