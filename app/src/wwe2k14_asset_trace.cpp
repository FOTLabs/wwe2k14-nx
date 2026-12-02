// Opt-in diagnostics for archive entries whose texture payload never reaches guest memory.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <unordered_map>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/system/xmemory.h>
#include <rex/system/guest_backtrace.h>
#include <rex/system/xthread.h>

REXCVAR_DEFINE_BOOL(wwe2k14_asset_trace, false, "WWE2K14",
                   "Trace CData texture entries, BPE decoding and short LZX output");
REXCVAR_DEFINE_STRING(wwe2k14_asset_trace_dir, "", "WWE2K14",
                     "Optional existing directory for BPE input/output dumps (game data; empty disables dumps)");
REXCVAR_DEFINE_BOOL(wwe2k14_bink_trace, false, "WWE2K14",
                   "Report Bink source-voice queue depth, starvation and refill timing once per second");
#ifdef _WIN32
REXCVAR_DEFINE_STRING(wwe2k14_bink_pcm_trace_dir, "", "WWE2K14/Diagnostics",
                     "Existing directory for movie-only PCM submission records; empty disables capture");
#endif

REX_EXTERN(__imp__sub_82C35798);
REX_EXTERN(__imp__sub_82C41918);
REX_EXTERN(__imp__sub_82CA4088);
REX_EXTERN(__imp__sub_8359F3A8);
REX_EXTERN(__imp__sub_8359F068);
REX_EXTERN(__imp__sub_8359F490);
REX_EXTERN(__imp__sub_8359B058);
REX_EXTERN(__imp__sub_82CCCF30);
REX_EXTERN(__imp__sub_82CCB5F0);
REX_EXTERN(__imp__sub_82BD4360);
REX_EXTERN(__imp__sub_83419CC8);
REX_EXTERN(__imp__sub_82BB3E68);

namespace {
uint32_t Le32(const uint8_t* p) {
  return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
uint32_t Be32(const uint8_t* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
}
uint32_t Word(uint8_t* base, uint32_t a) {
  return Be32(rex::memory::GuestPtr<const uint8_t*>(base, a));
}
using Clock = std::chrono::steady_clock;
thread_local uint32_t g_diffuse_upload = 0;
struct VoiceTrace {
  uint32_t object = 0, queries = 0, empty = 0, submitted = 0, bytes = 0, min_queue = 16, max_queue = 0;
  Clock::time_point report{}, query{}, submit{};
  double query_gap = 0, submit_gap = 0;
};
VoiceTrace& Voice(uint32_t object) {
  static thread_local std::array<VoiceTrace, 16> voices{};
  for (auto& v : voices) if (v.object == object) return v;
  for (auto& v : voices) if (!v.object) { v.object = object; v.report = Clock::now(); return v; }
  auto& v = voices[0];
  v = {};
  v.object = object;
  v.report = Clock::now();
  return v;
}
uint64_t Hash(const uint8_t* p, uint32_t n) {
  uint64_t h = 1469598103934665603ull;
  for (uint32_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
  return h;
}
void Dump(const char* kind, uint64_t hash, const uint8_t* p, uint32_t n) {
  const auto dir = REXCVAR_GET(wwe2k14_asset_trace_dir);
  if (dir.empty()) return;
  const auto path = std::filesystem::path(dir) / fmt::format("bpe_{:016X}_{}.bin", hash, kind);
  if (auto* f = std::fopen(path.string().c_str(), "wb")) {
    const auto written = std::fwrite(p, 1, n, f);
    std::fclose(f);
    if (written != n) REXLOG_WARN("[asset] short diagnostic dump {}: {}/{}", path.string(), written, n);
  }
}
}  // namespace

REX_HOOK_RAW(sub_82C35798) {
  if (!REXCVAR_GET(wwe2k14_asset_trace) || (ctx.r6.u32 != 10 && ctx.r6.u32 != 12)) {
    __imp__sub_82C35798(ctx, base);
    return;
  }
  const uint32_t object = ctx.r3.u32, dst = ctx.r4.u32, capacity = ctx.r5.u32, entry = ctx.r6.u32;
  REXLOG_INFO("[asset] copy begin object {:08X} entry {} dst {:08X} capacity {:X} caller {:08X}",
              object, entry, dst, capacity, uint32_t(ctx.lr));
  __imp__sub_82C35798(ctx, base);
  REXLOG_INFO("[asset] copy end object {:08X} entry {} dst {:08X} result {:08X}", object, entry, dst, ctx.r3.u32);
}

REX_HOOK_RAW(sub_82C41918) {
  if (!REXCVAR_GET(wwe2k14_asset_trace)) {
    __imp__sub_82C41918(ctx, base);
    return;
  }
  const uint32_t src = ctx.r3.u32, dst = ctx.r4.u32, caller = uint32_t(ctx.lr);
  const auto* input = rex::memory::GuestPtr<const uint8_t*>(base, src);
  const uint32_t expanded = Le32(input + 12), packed = Le32(input + 8);
  // The file header counts packed stream bytes after the 16-byte BPE header.
  const bool bounded = packed <= (32u << 20) && expanded <= (64u << 20);
  const uint64_t hash = bounded ? Hash(input, packed + 16) : 0;
  if (hash == 0x667D3DEC4EF1A868ull) {
    auto* thread = rex::system::XThread::GetCurrentThread();
    const auto* guest = thread ? thread->guest_object<rex::system::X_KTHREAD>() : nullptr;
    if (guest)
      REXLOG_INFO("[asset] Elizabeth diffuse stack {}", rex::system::GuestBacktrace(
          ctx, uint32_t(guest->stack_limit), uint32_t(guest->stack_base), 24));
  }
  if (bounded) Dump("input", hash, input, packed + 16);
  REXLOG_INFO("[asset] bpe begin src {:08X} dst {:08X} packed {:X} expanded {:X} hash {:016X} caller {:08X}",
              src, dst, packed, expanded, hash, caller);
  const auto start = std::chrono::steady_clock::now();
  __imp__sub_82C41918(ctx, base);
  const uint32_t produced = ctx.r5.u32 - dst, consumed = ctx.r6.u32 + 1 - src;
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  REXLOG_INFO("[asset] bpe end src {:08X} dst {:08X} produced {:X}/{:X} consumed {:X} ms {:.3f}",
              src, dst, produced, expanded, consumed, ms);
  if (hash == 0x667D3DEC4EF1A868ull && produced == expanded)
    REXLOG_INFO("[asset] Elizabeth diffuse output hash {:016X}",
                Hash(rex::memory::GuestPtr<const uint8_t*>(base, dst), produced));
  if (bounded && produced <= (64u << 20))
    Dump("output", hash, rex::memory::GuestPtr<const uint8_t*>(base, dst), produced);
}

REX_HOOK_RAW(sub_82CA4088) {
  if (!REXCVAR_GET(wwe2k14_asset_trace)) {
    __imp__sub_82CA4088(ctx, base);
    return;
  }
  const uint32_t dst = ctx.r4.u32, length = ctx.r5.u32, src = ctx.r6.u32;
  const uint32_t available = ctx.r7.u32, total = ctx.r8.u32, offset = ctx.r9.u32;
  const uint32_t wanted = Be32(rex::memory::GuestPtr<const uint8_t*>(base, length));
  __imp__sub_82CA4088(ctx, base);
  const uint32_t written = Be32(rex::memory::GuestPtr<const uint8_t*>(base, length));
  const uint32_t expected = offset < total ? std::min(wanted, total - offset) : 0;
  if (written != expected)
    REXLOG_WARN("[asset] LZX short src {:08X} available {:X} total {:X} offset {:X} dst {:08X}: {:X}/{:X}",
                src, available, total, offset, dst, written, expected);
}

// binkxa2.cpp Ready: once started, this calls sourceVoice->GetState into its
// stack frame at +80 (BuffersQueued at +84). Read only on the path that called it.
REX_HOOK_RAW(sub_8359F3A8) {
  if (!REXCVAR_GET(wwe2k14_bink_trace)) {
    __imp__sub_8359F3A8(ctx, base);
    return;
  }
  const uint32_t object = ctx.r3.u32, stack = ctx.r1.u32;
  const bool queried = !Word(base, object + 104) && Word(base, object + 52) &&
                       Word(base, object + 136) && Word(base, object + 100);
  __imp__sub_8359F3A8(ctx, base);
  if (!queried) return;
  const uint32_t queued = Word(base, stack - 112 + 84);
  auto& v = Voice(object);
  const auto now = Clock::now();
  if (v.query != Clock::time_point{})
    v.query_gap = std::max(v.query_gap, std::chrono::duration<double, std::milli>(now - v.query).count());
  v.query = now;
  ++v.queries;
  v.empty += queued == 0;
  v.min_queue = std::min(v.min_queue, queued);
  v.max_queue = std::max(v.max_queue, queued);
  if (queued == 0 || now - v.report >= std::chrono::seconds(1)) {
    REXLOG_INFO("[binkvoice] object {:08X} queue {}..{} queries {} empty {} submits {} bytes {} "
                "max query gap {:.2f} ms submit gap {:.2f} ms; rate {} bits {} channels {} chunk {}",
                object, v.min_queue, v.max_queue, v.queries, v.empty, v.submitted, v.bytes,
                v.query_gap, v.submit_gap, Word(base, object + 32), Word(base, object + 36),
                Word(base, object + 40), Word(base, object + 128));
    v.report = now;
    v.queries = v.empty = v.submitted = v.bytes = v.max_queue = 0;
    v.min_queue = 16;
    v.query_gap = v.submit_gap = 0;
  }
}

#ifdef _WIN32
REX_HOOK_RAW(sub_8359B058) {
  if (REXCVAR_GET(wwe2k14_bink_pcm_trace_dir).empty()) {
    __imp__sub_8359B058(ctx, base);
    return;
  }
  const uint32_t track = Word(base, ctx.r3.u32 + 340) + ctx.r4.u32 * 384;
  const uint32_t before = Word(base, track), start = Word(base, track + 12), end = Word(base, track + 16);
  static thread_local std::unordered_map<uint32_t, uint32_t> last_write;
  auto& previous = last_write[track];
  if (previous && before != previous)
    REXLOG_INFO("[binkpcm] producer external reset track {:08X}: {:08X} -> {:08X}; reader {:08X}",
                track, previous, before, Word(base, track + 24));
  __imp__sub_8359B058(ctx, base);
  const uint32_t after = Word(base, track);
  if (after < before && before >= start && before < end) {
    const auto* tail = rex::memory::GuestPtr<const uint8_t*>(base, before);
    const size_t zeros = std::count(tail, tail + end - before, uint8_t(0));
    REXLOG_INFO("[binkpcm] producer wrap track {:08X} writer {:08X} -> {:08X}; reader {:08X}, tail {}/{} zero bytes",
                track, before, after, Word(base, track + 24), zeros, end - before);
  }
  previous = after;
}

REX_HOOK_RAW(sub_8359F490) {
  const uint32_t object = ctx.r3.u32, pointer_out = ctx.r4.u32, size_out = ctx.r5.u32;
  __imp__sub_8359F490(ctx, base);
  if (ctx.r3.u32 && !REXCVAR_GET(wwe2k14_bink_pcm_trace_dir).empty()) {
    const uint32_t read = Word(base, object + 24), end = Word(base, object + 16);
    const uint32_t bytes = Word(base, size_out);
    if (read && end > read && bytes && end - read >= bytes && bytes <= 131072) {
      const auto* source = rex::memory::GuestPtr<const uint8_t*>(base, read);
      if (std::all_of(source, source + bytes, [](uint8_t b) { return b == 0; }))
        REXLOG_INFO("[binkpcm] zero ring input read {:08X} write {:08X} start {:08X} end {:08X} capacity {} "
                    "copy {} to {:08X}; reset {} started {}",
                    read, Word(base, object), Word(base, object + 12), end, Word(base, object + 8),
                    bytes, Word(base, pointer_out), Word(base, object + 80), Word(base, object + 100));
    }
  }
}
#endif

REX_HOOK_RAW(sub_8359F068) {
#ifdef _WIN32
  const auto pcm_dir = REXCVAR_GET(wwe2k14_bink_pcm_trace_dir);
  if (!pcm_dir.empty()) {
    const uint32_t object = ctx.r3.u32, slot = ctx.r4.u32, bytes = ctx.r5.u32;
    const uint32_t chunk = Word(base, object + 128), pool = Word(base, object + 140);
    if (pool && slot < 16 && bytes && bytes <= chunk && chunk <= 131072) {
      const auto* pcm_bytes = rex::memory::GuestPtr<const uint8_t*>(base, pool + slot * chunk);
      if (slot == 0 && std::all_of(pcm_bytes, pcm_bytes + bytes, [](uint8_t b) { return b == 0; })) {
        auto* thread = rex::system::XThread::GetCurrentThread();
        const auto* guest = thread ? thread->guest_object<rex::system::X_KTHREAD>() : nullptr;
        REXLOG_INFO("[binkpcm] zero slot {} reset {} started {} slot {} filled {} threshold {} voice {:08X}",
                    slot, Word(base, object + 80), Word(base, object + 100), Word(base, object + 112),
                    Word(base, object + 116), Word(base, object + 120), Word(base, object + 136));
        if (guest) REXLOG_INFO("[binkpcm] zero submission stack {}", rex::system::GuestBacktrace(
            ctx, uint32_t(guest->stack_limit), uint32_t(guest->stack_base), 18));
      }
      const auto path = std::filesystem::path(pcm_dir) / fmt::format("movie-{:08X}.pcmrecords", object);
      if (auto* f = std::fopen(path.string().c_str(), "ab")) {
        const uint64_t timestamp = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            Clock::now().time_since_epoch()).count());
        const std::array<uint32_t, 6> header{object, slot, bytes, Word(base, object + 32),
                                            Word(base, object + 36), Word(base, object + 40)};
        std::fwrite(&timestamp, sizeof(timestamp), 1, f);
        std::fwrite(header.data(), sizeof(header), 1, f);
        std::fwrite(pcm_bytes, 1, bytes, f);
        std::fclose(f);
      }
    }
  }
#endif
  if (REXCVAR_GET(wwe2k14_bink_trace)) {
    auto& v = Voice(ctx.r3.u32);
    const auto now = Clock::now();
    if (v.submit != Clock::time_point{})
      v.submit_gap = std::max(v.submit_gap, std::chrono::duration<double, std::milli>(now - v.submit).count());
    v.submit = now;
    ++v.submitted;
    v.bytes += ctx.r5.u32;
  }
  __imp__sub_8359F068(ctx, base);
}

REX_HOOK_RAW(sub_82CCCF30) {
  const uint32_t src = ctx.r4.u32, size = ctx.r5.u32;
  const auto* data = rex::memory::GuestPtr<const uint8_t*>(base, src);
  const bool trace = REXCVAR_GET(wwe2k14_asset_trace) && src && size >= 128 && size <= (64u << 20) &&
                     Le32(data) == 0x20534444 && Le32(data + 12) == 1024 && Le32(data + 16) == 2048 &&
                     Le32(data + 84) == 0x31545844;
  if (!trace) {
    __imp__sub_82CCCF30(ctx, base);
    return;
  }
  const uint32_t output = Word(base, ctx.r1.u32 + 148);
  REXLOG_INFO("[asset] D3DX diffuse src {:08X} size {:X} mips {} output {:08X} width {} height {} "
              "levels {} usage {:X} format {:X} pool {:X}", src, size, Le32(data + 28), output,
              ctx.r6.u32, ctx.r7.u32, ctx.r9.u32, ctx.r10.u32, Word(base, ctx.r1.u32 + 84), Word(base, ctx.r1.u32 + 92));
  ++g_diffuse_upload;
  __imp__sub_82CCCF30(ctx, base);
  --g_diffuse_upload;
  const uint32_t texture = output ? Word(base, output) : 0;
  REXLOG_INFO("[asset] D3DX diffuse result {:08X} texture {:08X}", ctx.r3.u32, texture);
  if (texture) {
    const uint32_t physical = Word(base, texture + 32) & 0x1FFFF000u;
    const auto* pixels = REX_KERNEL_MEMORY()->TranslatePhysical<const uint8_t*>(physical);
    REXLOG_INFO("[asset] D3DX diffuse pixels {:08X} hash {:016X} nonzero {}", physical,
                Hash(pixels, 0x100000), std::count_if(pixels, pixels + 0x100000, [](uint8_t v) { return v != 0; }));
  }
  if (texture)
    for (uint32_t off = 0; off < 64; off += 16)
      REXLOG_INFO("[asset] texture +{:02X}: {:08X} {:08X} {:08X} {:08X}", off,
                  Word(base, texture + off), Word(base, texture + off + 4),
                  Word(base, texture + off + 8), Word(base, texture + off + 12));
}

REX_HOOK_RAW(sub_82CCB5F0) {
  if (!g_diffuse_upload) {
    __imp__sub_82CCB5F0(ctx, base);
    return;
  }
  const uint32_t surface = ctx.r3.u32;
  const uint32_t source = ctx.r6.u32;
  REXLOG_INFO("[asset] surface source {:08X} first 4096 hash {:016X} nonzero {}", source,
              Hash(rex::memory::GuestPtr<const uint8_t*>(base, source), 4096),
              std::count_if(rex::memory::GuestPtr<const uint8_t*>(base, source),
                            rex::memory::GuestPtr<const uint8_t*>(base, source) + 4096, [](uint8_t v) { return v != 0; }));
  REXLOG_INFO("[asset] surface copy dst {:08X} src {:08X} format {:08X} pitch {} rect {:08X} aux {:08X} "
              "stack {:08X} {:08X} {:08X} {:08X} {:08X}", surface, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32,
              ctx.r5.u32, ctx.r9.u32, Word(base, ctx.r1.u32 + 84), Word(base, ctx.r1.u32 + 92),
              Word(base, ctx.r1.u32 + 100), Word(base, ctx.r1.u32 + 108), Word(base, ctx.r1.u32 + 116));
  __imp__sub_82CCB5F0(ctx, base);
  REXLOG_INFO("[asset] surface copy dst {:08X} result {:08X}", surface, ctx.r3.u32);
}

REX_HOOK_RAW(sub_82BD4360) {
  const uint32_t object = ctx.r3.u32, src = ctx.r5.u32, size = ctx.r6.u32;
  const auto* data = rex::memory::GuestPtr<const uint8_t*>(base, src);
  const bool trace = REXCVAR_GET(wwe2k14_asset_trace) && src && size >= 128 && size <= (64u << 20) &&
                     Le32(data) == 0x20534444 && Le32(data + 12) == 1024 && Le32(data + 16) == 2048;
  __imp__sub_82BD4360(ctx, base);
  if (trace)
    REXLOG_INFO("[asset] texture object {:08X} name {:016X} source {:08X} -> texture {:08X}",
                object, uint64_t(Word(base, object + 16)) << 32 | Word(base, object + 20), src, Word(base, object + 80));
}

REX_HOOK_RAW(sub_83419CC8) {
  if (!REXCVAR_GET(wwe2k14_asset_trace)) { __imp__sub_83419CC8(ctx, base); return; }
  const uint32_t object = ctx.r3.u32;
  const uint32_t state = Word(base, object + 68), pending = Word(base, object + 72);
  __imp__sub_83419CC8(ctx, base);
  const uint32_t next = Word(base, object + 68), wait = Word(base, object + 72);
  thread_local std::unordered_map<uint32_t, uint64_t> seen;
  const uint64_t value = uint64_t(next) << 32 | wait;
  if (!seen.count(object) || seen[object] != value || state != next || pending != wait) {
    seen[object] = value;
    REXLOG_INFO("[asset] character texture state {:08X} active {} stage {} -> {} pending {} -> {} dimensions {}x{} levels {}",
                object, Word(base, object + 64), state, next, pending, wait,
                Word(base, object + 300), Word(base, object + 304), Word(base, object + 148));
  }
}

REX_HOOK_RAW(sub_82BB3E68) {
  const uint32_t texture = ctx.r6.u32;
  if (REXCVAR_GET(wwe2k14_asset_trace) && texture &&
      (Word(base, texture + 32) & 63) == 18 && Word(base, texture + 36) == 0x007FE7FF)
    REXLOG_INFO("[asset] queued diffuse resolve header {:08X} physical {:08X} caller {:08X} flags {:X} level {}",
                texture, Word(base, texture + 32) & 0x1FFFF000u, uint32_t(ctx.lr), ctx.r4.u32, ctx.r7.u32);
  __imp__sub_82BB3E68(ctx, base);
}
