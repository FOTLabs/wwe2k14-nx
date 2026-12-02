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
#include <vector>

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

REXCVAR_DEFINE_INT32(wwe2k14_prompt_dump, 0, "WWE2K14",
                     "Find the button art still drawn Xbox-style (in-match prompts, the controls screen's pad picture; "
                     "their PACs are XCTD-compressed and cannot be read offline): write each distinct texture of at most "
                     "this many texels wide and high (level 0, BC1-3 and 8:8:8:8) that shows an Xbox A/B/X/Y colour in "
                     "3+ blocks as texdump_dds/<hash>_<width>x<height>_<format>.dds beside the executable, with a "
                     "[texreplace] prompt-dump log line (0 = off; 2048 catches everything; at most 1500 files; "
                     "wwe2k14_tex_dump_dds_after delays it too)");

#if defined(__SWITCH__)
REXCVAR_DECLARE(bool, input_xbox_layout);  // sdk/src/input/switch/switch_input_driver.cpp
REXCVAR_DECLARE(bool, input_buttons_by_label);  // the same file: true overrides input_xbox_layout (by letter)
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
    return REXCVAR_GET(input_xbox_layout) && !REXCVAR_GET(input_buttons_by_label) ? IconSet::Position : IconSet::Letter;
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
  // One write of the whole file: a write per block row on the Switch's SD went at ~45 KB/s (a 2 MB dump held the
  // upload thread, and so every draw, for 40+ s: console89 sa2_135.log, black screen).
  std::vector<uint8_t> file(sizeof(header) + size_t(row_bytes) * blocks_h);
  std::memcpy(file.data(), header, sizeof(header));
  for (uint32_t y = 0; y < blocks_h; ++y)
    std::memcpy(file.data() + sizeof(header) + size_t(y) * row_bytes, dst + size_t(y) * row_pitch, row_bytes);
  std::fwrite(file.data(), 1, file.size(), f);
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

// --- The glyph-layout fallback and the per-texture prompt log (2026-11-15, text glyph re-audit) ----------------------
//
// The two button glyph atlases are keyed by the hash of their copy in pac/menu/fontHD.pac. In every log since the
// second one was added (90 PC and Switch runs, 2026-11-10..15) the first (aa3341f6b09a3b35) was replaced and the
// second (b7cc925013ae3823) never once, though the user still sees Xbox glyphs inside text: an upload whose bytes differ
// anywhere from the PAC's copy misses the hash. So a BC3 texture showing the Xbox face buttons' colours in the face
// cells of the atlases' grid gets the matching atlas's patches whatever its hash (no other texture of ~190 dumped
// matches), and every prompt texture is logged once, replaced or not.

// Which Xbox face-button colour a BC2/BC3 host block shows (the mean of its colour endpoints; opaque blocks only):
// 1 green (A), 2 red (B), 3 blue (X), 4 amber (Y), 0 none.
int BlockButtonHue(const uint8_t *blk, bool bc3) {
  if (bc3) {
    if (std::max(blk[0], blk[1]) < 160)
      return 0;
  } else {
    uint32_t a = 0;
    for (int i = 0; i < 8; ++i)
      a = std::max({a, uint32_t(blk[i] & 15u), uint32_t(blk[i] >> 4)});
    if (a < 10)
      return 0;
  }
  const uint32_t c0 = blk[8] | uint32_t(blk[9]) << 8, c1 = blk[10] | uint32_t(blk[11]) << 8;
  const auto ch = [](uint32_t c, uint32_t shift, uint32_t mask) { return int((c >> shift & mask) * 255 / mask); };
  const int r = (ch(c0, 11, 31) + ch(c1, 11, 31)) / 2;
  const int g = (ch(c0, 5, 63) + ch(c1, 5, 63)) / 2;
  const int b = (ch(c0, 0, 31) + ch(c1, 0, 31)) / 2;
  if (g > 100 && g > r + 40 && g > b + 40)
    return 1;
  if (r > 120 && r > g + 70 && r > b + 70)
    return 2;
  if (b > 120 && b > r + 60 && b > g + 10)
    return 3;
  if (r > 150 && g > 80 && b < 90 && r > g + 15)
    return 4;
  return 0;
}

constexpr uint64_t kAtlas1Hash = 0xAA3341F6B09A3B35ull;  // fontHD.pac, 512x512 (spec.py BUTTON_ATLAS_GLYPHS)
constexpr uint64_t kAtlas2Hash = 0xB7CC925013AE3823ull;  // fontHD.pac, 256x512 (spec.py BUTTON_ATLAS2_GLYPHS)

const TextureReplacement *ReplacementByHash(uint64_t hash) {
  for (const TextureReplacement &r : kTextureReplacements) {
    if (r.hash == hash && r.width)
      return &r;
  }
  return nullptr;
}

// The atlas whose grid a BC3 level 0 has: the face cells X Y B A (texels, inclusive) show blue, amber, red and green.
// Both atlases share them; the second has RS left-right / up-down glyphs at y 308-347, where the first is empty.
const TextureReplacement *ReplacementByLayout(uint32_t blocks_w, uint32_t blocks_h, const uint8_t *dst,
                                              uint32_t row_pitch) {
  struct FaceCell {
    uint32_t x0, y0, x1, y1;
    int hue;
  };
  static constexpr FaceCell kFaceCells[] = {
      {3, 1, 40, 38, 3}, {67, 1, 104, 38, 4}, {131, 1, 168, 38, 2}, {195, 1, 232, 38, 1}};
  if (blocks_w < 64 || blocks_h < 88)
    return nullptr;
  const auto block = [&](uint32_t bx, uint32_t by) { return dst + size_t(by) * row_pitch + size_t(bx) * 16; };
  for (const FaceCell &c : kFaceCells) {
    int n = 0;
    for (uint32_t by = c.y0 / 4; by <= c.y1 / 4; ++by)
      for (uint32_t bx = c.x0 / 4; bx <= c.x1 / 4; ++bx)
        n += BlockButtonHue(block(bx, by), true) == c.hue;
    if (n < 6)
      return nullptr;
  }
  int opaque = 0;
  for (uint32_t by = 308 / 4; by < 348 / 4; ++by)
    for (uint32_t bx = 1; bx < 12; ++bx)
      opaque += std::max(block(bx, by)[0], block(bx, by)[1]) >= 160;
  return ReplacementByHash(opaque >= 8 ? kAtlas2Hash : kAtlas1Hash);
}

// Whether a BC2/BC3 level 0 holds Xbox button art of an unknown layout: all four face colours, 6 blocks each at least
// (the two atlases have 8 and more; no other dumped texture has).
bool LooksLikeButtonArt(bool bc3, uint32_t blocks_w, uint32_t blocks_h, const uint8_t *dst, uint32_t row_pitch,
                        int counts[4]) {
  int c[5] = {};
  for (uint32_t by = 0; by < blocks_h; ++by) {
    const uint8_t *row = dst + size_t(by) * row_pitch;
    for (uint32_t bx = 0; bx < blocks_w; ++bx)
      ++c[BlockButtonHue(row + size_t(bx) * 16, bc3)];
  }
  for (int i = 0; i < 4; ++i)
    counts[i] = c[i + 1];
  return *std::min_element(counts, counts + 4) >= 6;
}

// --- In-match prompt icons and the Controls screen's pad, by content (2026-11-16, PC capture) ---------------------
//
// In-match prompts are single-button BC3 textures (64x64 A ball, 64x64 RT pill, 64x32 LB pill, 32x32 RS), loaded
// when the prompt first shows; spec.py keys the ones seen by hash. A face-button icon not seen yet (B, X, Y, or a
// copy whose bytes differ) is found by its look: a 64x64 BC3 ball (clear corner blocks, also one block in, opaque
// edge middles and an opaque centre) whose blocks show one Xbox face colour (a quarter of them at least, any other at most an eighth of
// that); it gets spec.py's generic icon of that colour (a tag hash). The shaded balls need looser colour tests than
// BlockButtonHue's. Checked offline on ~900 dumped textures: only the A ball passes (the red "F" badge fails).
constexpr uint64_t kFaceTag = 0xFACE000000000000ull;  // spec.py FACE_TAG

int BallBlockHue(const uint8_t *blk) {  // a BC3 block: 1 green, 2 red, 3 blue, 4 amber, 0 none / not opaque
  if (std::max(blk[0], blk[1]) < 128)
    return 0;
  const uint32_t c0 = blk[8] | uint32_t(blk[9]) << 8, c1 = blk[10] | uint32_t(blk[11]) << 8;
  const auto ch = [](uint32_t c, uint32_t shift, uint32_t mask) { return int((c >> shift & mask) * 255 / mask); };
  const int r = (ch(c0, 11, 31) + ch(c1, 11, 31)) / 2;
  const int g = (ch(c0, 5, 63) + ch(c1, 5, 63)) / 2;
  const int b = (ch(c0, 0, 31) + ch(c1, 0, 31)) / 2;
  if (g >= 60 && g > r + 25 && g > b + 25)
    return 1;
  if (r >= 90 && r > g + 50 && r > b + 40)
    return 2;
  if (b >= 90 && b > r + 40 && b >= g)
    return 3;
  if (r >= 120 && g >= 60 && r > g && b < g - 30)
    return 4;
  return 0;
}

const TextureReplacement *FaceIconByContent(uint32_t width, uint32_t height, uint32_t blocks_w, uint32_t blocks_h,
                                            const uint8_t *dst, uint32_t row_pitch) {
  if (width != 64 || height != 64 || blocks_w != 16 || blocks_h != 16)
    return nullptr;
  const auto block = [&](uint32_t bx, uint32_t by) { return dst + size_t(by) * row_pitch + size_t(bx) * 16; };
  const auto alpha = [](const uint8_t *b) { return std::max(b[0], b[1]); };  // BC3 alpha endpoints
  for (const uint8_t *b : {block(0, 0), block(15, 0), block(0, 15), block(15, 15), block(1, 1), block(14, 1),
                           block(1, 14), block(14, 14)})
    if (alpha(b) >= 64)
      return nullptr;
  for (const uint8_t *b : {block(7, 0), block(0, 7), block(15, 8), block(8, 15)})
    if (alpha(b) < 160)
      return nullptr;
  // Comeback / WrestleMania feedback rings have the same clear corners and coloured rim as a face button,
  // but their centre is transparent. Replacing the green ring as A stamps a Switch B over the actual prompt;
  // the red failure ring is similarly mistaken for B. A button ball (including its printed letter) is solid.
  for (const uint8_t *b : {block(7, 7), block(8, 7), block(7, 8), block(8, 8)})
    if (alpha(b) < 160)
      return nullptr;
  int c[5] = {};
  for (uint32_t by = 0; by < 16; ++by)
    for (uint32_t bx = 0; bx < 16; ++bx)
      ++c[BallBlockHue(block(bx, by))];
  int hue = 1;
  for (int h = 2; h <= 4; ++h)
    if (c[h] > c[hue])
      hue = h;
  if (c[hue] * 4 < 256)
    return nullptr;
  for (int h = 1; h <= 4; ++h)
    if (h != hue && c[h] * 8 > c[hue])
      return nullptr;
  return ReplacementByHash(kFaceTag | uint64_t(width) << 24 | uint64_t(height) << 8 | uint64_t(hue));
}

// The Controls screen's 512x512 pad picture (spec.py CONTROLS_PAD_HASH) by its face buttons: amber, red, green and
// blue at the 360 pad's Y, B, A and X (texel centres; 3+ blocks of the colour in the 3x3 blocks around each, by
// BallBlockHue; the dump has 5/7/9/8, no other of 39 dumped 512x512 BC3 textures passes).
constexpr uint64_t kControlsPadHash = 0x7E5850C1F6187F4Full;

const TextureReplacement *PadByLayout(uint32_t width, uint32_t height, uint32_t blocks_w, const uint8_t *dst,
                                      uint32_t row_pitch) {
  if (width != 512 || height != 512 || blocks_w != 128)
    return nullptr;
  struct Face {
    uint32_t x, y;
    int hue;
  };
  static constexpr Face kFaces[] = {{375, 151, 4}, {404, 177, 2}, {378, 201, 1}, {348, 174, 3}};
  for (const Face &f : kFaces) {
    int n = 0;
    for (uint32_t by = f.y / 4 - 1; by <= f.y / 4 + 1; ++by)
      for (uint32_t bx = f.x / 4 - 1; bx <= f.x / 4 + 1; ++bx)
        n += BallBlockHue(dst + size_t(by) * row_pitch + size_t(bx) * 16) == f.hue;
    if (n < 3)
      return nullptr;
  }
  return ReplacementByHash(kControlsPadHash);
}

// wwe2k14_prompt_dump: the Xbox face colour of an RGB triple (BlockButtonHue's thresholds), 1 A .. 4 Y, 0 none.
int RgbButtonHue(int r, int g, int b) {
  if (g > 100 && g > r + 40 && g > b + 40)
    return 1;
  if (r > 120 && r > g + 70 && r > b + 70)
    return 2;
  if (b > 120 && b > r + 60 && b > g + 10)
    return 3;
  if (r > 150 && g > 80 && b < 90 && r > g + 15)
    return 4;
  return 0;
}

// wwe2k14_prompt_dump: whether a level 0 shows any Xbox face colour in 3+ blocks (BC1-3: a block's endpoints; 8:8:8:8:
// the texel in the middle of each 4x4 tile); counts per colour A/B/X/Y.
bool PromptDumpCandidate(plume::RenderFormat host, uint32_t blocks_w, uint32_t blocks_h, const uint8_t *dst,
                         uint32_t row_pitch, int counts[4]) {
  int c[5] = {};
  if (host == plume::RenderFormat::BC2_UNORM || host == plume::RenderFormat::BC3_UNORM) {
    const bool bc3 = host == plume::RenderFormat::BC3_UNORM;
    for (uint32_t by = 0; by < blocks_h; ++by)
      for (uint32_t bx = 0; bx < blocks_w; ++bx)
        ++c[BlockButtonHue(dst + size_t(by) * row_pitch + size_t(bx) * 16, bc3)];
  } else if (host == plume::RenderFormat::BC1_UNORM) {
    const auto ch = [](uint32_t v, uint32_t shift, uint32_t mask) { return int((v >> shift & mask) * 255 / mask); };
    for (uint32_t by = 0; by < blocks_h; ++by)
      for (uint32_t bx = 0; bx < blocks_w; ++bx) {
        const uint8_t *blk = dst + size_t(by) * row_pitch + size_t(bx) * 8;
        const uint32_t c0 = blk[0] | uint32_t(blk[1]) << 8, c1 = blk[2] | uint32_t(blk[3]) << 8;
        ++c[RgbButtonHue((ch(c0, 11, 31) + ch(c1, 11, 31)) / 2, (ch(c0, 5, 63) + ch(c1, 5, 63)) / 2,
                         (ch(c0, 0, 31) + ch(c1, 0, 31)) / 2)];
      }
  } else if (host == plume::RenderFormat::R8G8B8A8_UNORM) {  // blocks are texels here
    for (uint32_t y = 2; y < blocks_h; y += 4)
      for (uint32_t x = 2; x < blocks_w; x += 4) {
        const uint8_t *t = dst + size_t(y) * row_pitch + size_t(x) * 4;
        if (t[3] >= 160)
          ++c[RgbButtonHue(t[0], t[1], t[2])];
      }
  }
  for (int i = 0; i < 4; ++i)
    counts[i] = c[i + 1];
  return *std::max_element(counts, counts + 4) >= 3;
}

// One line per distinct prompt texture (by hash) at its first upload: replaced or not.
void LogPromptTexture(uint64_t hash, uint32_t width, uint32_t height, const TextureFormatInfo &info,
                      const TextureFetch &fetch, const TextureReplacement *r, bool by_layout, const int counts[4],
                      IconSet set) {
  static std::unordered_set<uint64_t> logged;
  if (logged.size() >= 64 || !logged.insert(hash).second)
    return;
  const char *name = DumpFormatName(info.host);
  if (r) {
    RGPU_INFO("[texreplace] prompt texture {:016x} {}x{} {} levels {} page {:05X}: replaced yes, Switch icons by {} "
              "({})",
              hash, width, height, name ? name : "?", fetch.MaxMipLevel() + 1, fetch.BasePage(),
              set == IconSet::Letter ? "letter" : "position",
              by_layout ? fmt::format("by its content/layout; table {:016x}", r->hash)
                        : std::string("by hash"));
    if (fetch.MaxMipLevel() > 0)
      RGPU_WARN("[texreplace] prompt texture {:016x}: levels 1-{} are not patched (Xbox glyphs where it is drawn small)",
                hash, fetch.MaxMipLevel());
  } else {
    RGPU_WARN("[texreplace] prompt texture {:016x} {}x{} {} levels {} page {:05X}: replaced NO (Xbox A/B/X/Y colours "
              "in {}/{}/{}/{} blocks, no table fits: dump it with wwe2k14_tex_dump_dds={})",
              hash, width, height, name ? name : "?", fetch.MaxMipLevel() + 1, fetch.BasePage(), counts[0],
              counts[1], counts[2], counts[3], std::max(width, height));
  }
}

}  // namespace

bool TextureReplaceActive() {
  static const bool active =
      REXCVAR_GET(wwe2k14_tex_dump_dds) > 0 || REXCVAR_GET(wwe2k14_prompt_dump) > 0 || REXCVAR_GET(wwe2k14_dds_sweep_at) > 0 || (ChosenIconSet() != IconSet::Xbox && std::size(kTextureReplacements) > 1);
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
  const bool dump_after =
      std::chrono::steady_clock::now() - start >= std::chrono::seconds(REXCVAR_GET(wwe2k14_tex_dump_dds_after));
  const bool dump = dump_max > 0 && width <= uint32_t(dump_max) && height <= uint32_t(dump_max) && dump_after;
  const int32_t prompt_max = REXCVAR_GET(wwe2k14_prompt_dump);
  const bool prompt_dump = !dump && prompt_max > 0 && dump_after && !info.decoded_blocks && width >= 16 &&
                           height >= 16 && width <= uint32_t(prompt_max) && height <= uint32_t(prompt_max) &&
                           DumpFormatName(info.host) != nullptr;
  const IconSet set = ChosenIconSet();
  const bool icons = set != IconSet::Xbox && !info.decoded_blocks;
  const bool bc3 = info.host == plume::RenderFormat::BC3_UNORM;
  const bool by_size = icons && ReplacementSize(width, height);  // the cheap test before hashing
  const bool by_layout = icons && bc3 && blocks_w >= 64 && blocks_h >= 88;  // ReplacementByLayout's grid fits
  const bool scan = icons && (bc3 || info.host == plume::RenderFormat::BC2_UNORM) && width >= 128 && height >= 128 &&
                    width <= 512 && height <= 512;
  if (!dump && !prompt_dump && !by_size && !by_layout && !scan)
    return;
  uint64_t hash = 0;
  bool hashed = false;
  const auto Hash = [&] {  // of the game's bytes: before any patch
    if (!hashed) {
      hash = PackedHash(dst, row_bytes, rows, row_pitch);
      hashed = true;
    }
    return hash;
  };
  if (dump)
    DumpDds(Hash(), width, height, info, fetch, dst, blocks_w, blocks_h, row_pitch);
  if (prompt_dump) {  // before any patch: the game's bytes
    static std::unordered_set<uint64_t> prompt_seen;
    int pc[4] = {};
    if (prompt_seen.size() < 1500 && PromptDumpCandidate(info.host, blocks_w, blocks_h, dst, row_pitch, pc) &&
        prompt_seen.insert(Hash()).second) {
      RGPU_WARN("[texreplace] prompt-dump {:016x} {}x{} {} levels {} page {:05X}: Xbox A/B/X/Y colours in {}/{}/{}/{} "
                "blocks",
                hash, width, height, DumpFormatName(info.host), fetch.MaxMipLevel() + 1, fetch.BasePage(), pc[0], pc[1],
                pc[2], pc[3]);
      DumpDds(hash, width, height, info, fetch, dst, blocks_w, blocks_h, row_pitch);
    }
  }
  const TextureReplacement *r = by_size ? FindReplacement(Hash(), width, height, info.host) : nullptr;
  bool layout = !r && by_layout && (r = ReplacementByLayout(blocks_w, blocks_h, dst, row_pitch)) != nullptr;
  if (!r && by_size && bc3) {  // in-match face prompts and the Controls pad, by content
    r = FaceIconByContent(width, height, blocks_w, blocks_h, dst, row_pitch);
    if (!r)
      r = PadByLayout(width, height, blocks_w, dst, row_pitch);
    layout = r != nullptr;
  }
  int counts[4] = {};
  if (r) {
    Hash();
    ApplyPatches(*r, set == IconSet::Letter, 0, info.host_block_bytes, blocks_w, blocks_h, dst, row_pitch);
    g_follow = {page, r};
    LogPromptTexture(hash, width, height, info, fetch, r, layout, counts, set);
    return;
  }
  if (scan && LooksLikeButtonArt(bc3, blocks_w, blocks_h, dst, row_pitch, counts))
    LogPromptTexture(Hash(), width, height, info, fetch, nullptr, false, counts, set);
}

}  // namespace renut::gpu
