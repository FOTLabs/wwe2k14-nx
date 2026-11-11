// wwe2k14 (2026-11-07): WWE 2K14's software vertex skinning, native.
//
// sub_82508738 (two bones) and sub_82508958 (three bones) blend each vertex of a mesh on the CPU: a 28-byte source vertex
// (position xyz, normal xyz, big-endian floats) through up to two or three 64-byte bone matrices (row-vector times
// matrix, rows at +0/16/32/48), weighted, into a 28-byte output vertex (position, normal, then the UV packed as two
// halves by sub_82C148F8, the Xenos FLOAT16_2 pack). The console profile of a 1v1 (console28) had the skinning worker
// in these two for 58 % of its time, and the main thread waits for that worker's jobs (sub_8251D3F0).
//
// Same arithmetic in the same order as the recompiled code (multiply, then add, each rounded: the build has
// -ffp-contract=off; the vector part with denormals flushed, as the recompiled code's vector instructions), so the
// output is bit-identical: wwe2k14_native_skin_verify runs the original first and compares (PC check).
//
// Arguments (both): r4 the mesh's skinning descriptor ([+0] vertex count, [+104] -> pointer to the source vertices,
// [+108] the per-vertex bone records, [+112] the UVs, two floats per vertex), r5 the bone matrices, r6 the output.
// Bone records: two bones, 16 bytes (index byte +0, weight +4, index byte +8); three bones, 24 bytes (+0 index, +4
// weight, +8 index, +12 weight, +16 index). Index 255: no bone. The last bone's weight is one minus the others (the
// constants at 0x8218B8C0 and, for an absent bone's weight, 0x8218B8CC).
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <cstdint>
#include <cstring>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>
#include <rex/system/xmemory.h>

REXCVAR_DEFINE_BOOL(wwe2k14_native_skin, true, "WWE2K14",
                    "The CPU vertex skinning (two and three bones) runs as native code instead of the recompiled loop");
REXCVAR_DEFINE_BOOL(wwe2k14_native_skin_verify, false, "WWE2K14",
                    "Runs the recompiled skinning first and compares the native output with it (logs [skin] mismatches)");

REXCVAR_DEFINE_BOOL(wwe2k14_native_skin_fast, false, "WWE2K14",
                    "The native skinning's faster loop (2026-11-11): whole big-endian vectors loaded and stored at once, "
                    "each bone matrix converted once a call, the loop's pointers read once (off: the first native loop)");
REXCVAR_DEFINE_BOOL(wwe2k14_skin_ab, false, "WWE2K14",
                    "Diagnostics, with wwe2k14_skin_stats: the two native loops in turn, 600 frames each (their output "
                    "is the same), so one run times both");
REXCVAR_DEFINE_BOOL(wwe2k14_skin_stats, false, "WWE2K14",
                    "Diagnostics: the CPU skinning's calls, vertices and time a frame, and the calls that repeat one "
                    "of the same frame (same mesh descriptor and bone matrices), as [skin] lines every 600 frames");

REX_EXTERN(__imp__sub_82508738);
REX_EXTERN(__imp__sub_82508958);

extern std::atomic<uint64_t> g_sa2_game_frames;


namespace {

typedef float v4 __attribute__((vector_size(16)));

constexpr uint32_t kOne = 0x8218B8C0u;   // f30: 1.0 (read from the image, as the original)
constexpr uint32_t kNone = 0x8218B8CCu;  // f31: an absent bone's weight

struct Guest {
  uint8_t* base;
  uint32_t U32(uint32_t a) const {
    uint32_t v;
    std::memcpy(&v, rex::memory::GuestPtr<const uint8_t*>(base, a), 4);
    return __builtin_bswap32(v);
  }
  uint8_t U8(uint32_t a) const { return *rex::memory::GuestPtr<const uint8_t*>(base, a); }
  float F32(uint32_t a) const {
    const uint32_t u = U32(a);
    float f;
    std::memcpy(&f, &u, 4);
    return f;
  }
  v4 Row(uint32_t a) const {  // lvx: 16-byte aligned
    a &= ~0xFu;
    return v4{F32(a), F32(a + 4), F32(a + 8), F32(a + 12)};
  }
  void Put32(uint32_t a, uint32_t v) const {
    v = __builtin_bswap32(v);
    std::memcpy(rex::memory::GuestPtr<uint8_t*>(base, a), &v, 4);
  }
  void Put16(uint32_t a, uint16_t v) const {
    v = __builtin_bswap16(v);
    std::memcpy(rex::memory::GuestPtr<uint8_t*>(base, a), &v, 2);
  }
  void PutF(uint32_t a, float f) const {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    Put32(a, u);
  }
};

inline v4 Splat(float f) { return v4{f, f, f, f}; }

// One bone's contribution, as the recompiled vmulfp/vmaddfp sequence: position P * M (with the translation row) and
// normal N * M (without it), each times the weight.
inline void Bone(const Guest& g, uint32_t matrix, const float p[3], const float n[3], float w, v4& out_p, v4& out_n) {
  const v4 r0 = g.Row(matrix), r1 = g.Row(matrix + 16), r2 = g.Row(matrix + 32), r3 = g.Row(matrix + 48);
  v4 nn = Splat(n[2]) * r2;
  v4 pp = r2 * Splat(p[2]) + r3;
  nn = Splat(n[1]) * r1 + nn;
  pp = Splat(p[1]) * r1 + pp;
  nn = Splat(n[0]) * r0 + nn;
  pp = Splat(p[0]) * r0 + pp;
  out_n = nn * Splat(w);
  out_p = pp * Splat(w);
}

// sub_82C148F8's vpkd3d128 (FLOAT16_2) of one float: the Xenos half (no infinity: NaN and above 65504 give 0x7FFF;
// small values shifted out, not rounded).
inline uint16_t Half(float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  const uint32_t a = u & 0x7FFFFFFFu;
  float af;
  std::memcpy(&af, &a, 4);
  const uint8_t ex = (af != af) || (af > 65504.0f) ? 0xFF : uint8_t((u & 0x7f800000u) >> 23);
  const uint16_t m = ex != 0xFF ? uint16_t((u & 0x7FE000u) >> 13) : 0;
  uint16_t h = ex != 0xFF ? uint16_t(ex > 0x70 ? (((ex - 0x70) << 10) + m)
                                               : (0x71 - ex > 31 ? 0 : ((0x400 + m) >> (0x71 - ex))))
                          : 0x7FFF;
  h |= uint16_t((u & 0x80000000u) >> 16);
  return h;
}

// wwe2k14 (2026-11-11, wwe2k14_native_skin_fast): the same arithmetic in the same order, with less around it. The first
// loop read every float through its own byte swap (48 for a bone's matrix, for each bone of each vertex), and the
// source pointer and the count again for each vertex as the recompiled code does. Here: a 16-byte load or store and one
// byte shuffle for four floats; a bone's four rows converted once a call (a mesh's few dozen bones serve its hundreds
// of vertices); the descriptor's pointers and count read once (the output does not overlap the descriptor).
// wwe2k14_native_skin_verify compares it with the recompiled code like the first loop.
typedef uint8_t b16 __attribute__((vector_size(16)));
inline v4 LoadBE(const uint8_t* p) {
  b16 b;
  std::memcpy(&b, p, 16);
  b = __builtin_shufflevector(b, b, 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  v4 f;
  std::memcpy(&f, &b, 16);
  return f;
}
inline void StoreBE(uint8_t* p, v4 f) {
  b16 b;
  std::memcpy(&b, &f, 16);
  b = __builtin_shufflevector(b, b, 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  std::memcpy(p, &b, 16);
}
inline float LoadF(const uint8_t* p) {
  uint32_t u;
  std::memcpy(&u, p, 4);
  u = __builtin_bswap32(u);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}
struct BoneRows {
  v4 r[4];
};
inline void BoneFast(const BoneRows& m, v4 px, v4 py, v4 pz, v4 nx, v4 ny, v4 nz, float w, v4& out_p, v4& out_n) {
  v4 nn = nz * m.r[2];
  v4 pp = m.r[2] * pz + m.r[3];
  nn = ny * m.r[1] + nn;
  pp = py * m.r[1] + pp;
  nn = nx * m.r[0] + nn;
  pp = px * m.r[0] + pp;
  out_n = nn * Splat(w);
  out_p = pp * Splat(w);
}

template <int kBones>
void SkinFast(PPCContext& ctx, uint8_t* base) {
  const Guest g{base};
  const uint32_t desc = ctx.r4.u32, matrices = ctx.r5.u32, out = ctx.r6.u32;
  const int32_t count = int32_t(g.U32(desc));
  if (count <= 0) return;
  const float one = g.F32(kOne), none = g.F32(kNone);
  constexpr uint32_t kRecord = kBones == 2 ? 16 : 24;
  const uint8_t* src = rex::memory::GuestPtr<const uint8_t*>(base, g.U32(g.U32(desc + 104)));
  const uint8_t* rec = rex::memory::GuestPtr<const uint8_t*>(base, g.U32(desc + 108));
  const uint8_t* uv = rex::memory::GuestPtr<const uint8_t*>(base, g.U32(desc + 112));
  const uint8_t* mat = rex::memory::GuestPtr<const uint8_t*>(base, matrices & ~0xFu);  // lvx: 16-byte aligned
  uint8_t* o = rex::memory::GuestPtr<uint8_t*>(base, out);
  BoneRows rows[255];
  uint8_t have[255] = {};
  const auto bone = [&](uint8_t b) -> const BoneRows& {
    BoneRows& m = rows[b];
    if (!have[b]) {
      have[b] = 1;
      const uint8_t* at = mat + (uint32_t(b) << 6);
      m.r[0] = LoadBE(at);
      m.r[1] = LoadBE(at + 16);
      m.r[2] = LoadBE(at + 32);
      m.r[3] = LoadBE(at + 48);
    }
    return m;
  };
  ctx.fpscr.enableFlushMode();  // the vector instructions' mode (the scalar weights are never denormal)
  float u0 = 0, u1 = 0;
  for (int32_t i = 0; i < count; ++i, src += 28, rec += kRecord, uv += 8, o += 28) {
    const v4 a = LoadBE(src);       // position x y z, normal x
    const v4 c = LoadBE(src + 12);  // normal x y z, the UV word after it (not used)
    const v4 px = Splat(a[0]), py = Splat(a[1]), pz = Splat(a[2]);
    const v4 nx = Splat(c[0]), ny = Splat(c[1]), nz = Splat(c[2]);
    v4 p0{}, n0{}, p1{}, n1{}, p2{}, n2{};
    float w0 = none, w1 = none;
    const uint8_t b0 = rec[0];
    if (b0 != 255) {
      w0 = LoadF(rec + 4);
      BoneFast(bone(b0), px, py, pz, nx, ny, nz, w0, p0, n0);
    }
    const uint8_t b1 = rec[8];
    v4 sp, sn;
    if constexpr (kBones == 2) {
      if (b1 != 255) BoneFast(bone(b1), px, py, pz, nx, ny, nz, float(one - w0), p1, n1);
      sp = p0 + p1;
      sn = n0 + n1;
    } else {
      if (b1 != 255) {
        w1 = LoadF(rec + 12);
        BoneFast(bone(b1), px, py, pz, nx, ny, nz, w1, p1, n1);
      }
      const uint8_t b2 = rec[16];
      if (b2 != 255) BoneFast(bone(b2), px, py, pz, nx, ny, nz, float(float(one - w0) - w1), p2, n2);
      sp = (p0 + p1) + p2;
      sn = (n0 + n1) + n2;
    }
    // Position (its fourth float lands on the normal's first), then the normal (its fourth on the UV), then the UV.
    StoreBE(o, sp);
    StoreBE(o + 12, sn);
    u0 = LoadF(uv);
    u1 = LoadF(uv + 4);
    const uint16_t h0 = __builtin_bswap16(Half(u0)), h1 = __builtin_bswap16(Half(u1));
    std::memcpy(o + 24, &h0, 2);
    std::memcpy(o + 26, &h1, 2);
  }
  const uint32_t end = out + uint32_t(count) * 28;
  rex::memory::MarkStoreCardsAt(base, out, end - out);
  // The registers the original leaves set (the rest are restored or volatile).
  ctx.r3.u64 = end - 28 + 24;
  ctx.f1.f64 = double(u0);
  ctx.f2.f64 = double(u1);
  ctx.fpscr.disableFlushMode();
}

template <int kBones>
void SkinSlow(PPCContext& ctx, uint8_t* base);

bool SkinFastNow() {
  static const bool fast = REXCVAR_GET(wwe2k14_native_skin_fast);
  static const bool ab = REXCVAR_GET(wwe2k14_skin_ab) && REXCVAR_GET(wwe2k14_skin_stats);
  return ab ? ((g_sa2_game_frames.load(std::memory_order_relaxed) / 600) & 1) != 0 : fast;
}

template <int kBones>
void Skin(PPCContext& ctx, uint8_t* base) {
  const bool fast = SkinFastNow();
  if (fast)
    SkinFast<kBones>(ctx, base);
  else
    SkinSlow<kBones>(ctx, base);
}

template <int kBones>
void SkinSlow(PPCContext& ctx, uint8_t* base) {
  const Guest g{base};
  const uint32_t desc = ctx.r4.u32, matrices = ctx.r5.u32, out = ctx.r6.u32;
  int32_t count = int32_t(g.U32(desc));
  if (count <= 0) return;
  const float one = g.F32(kOne), none = g.F32(kNone);
  const uint32_t uv = g.U32(desc + 112);
  uint32_t rec = g.U32(desc + 108);
  constexpr uint32_t kRecord = kBones == 2 ? 16 : 24;
  ctx.fpscr.enableFlushMode();  // the vector instructions' mode (the scalar weights are never denormal)
  float u0 = 0, u1 = 0;
  uint32_t o = out;
  for (int32_t i = 0; i < count; ++i, rec += kRecord, o += 28) {
    const uint32_t src = g.U32(g.U32(desc + 104)) + uint32_t(i) * 28;  // re-read each vertex, as the original
    const float p[3] = {g.F32(src), g.F32(src + 4), g.F32(src + 8)};
    const float n[3] = {g.F32(src + 12), g.F32(src + 16), g.F32(src + 20)};
    v4 p0{}, n0{}, p1{}, n1{}, p2{}, n2{};
    float w0 = none, w1 = none;
    const uint8_t b0 = g.U8(rec);
    if (b0 != 255) {
      w0 = g.F32(rec + 4);
      Bone(g, matrices + (uint32_t(b0) << 6), p, n, w0, p0, n0);
    }
    const uint8_t b1 = g.U8(rec + 8);
    v4 sp, sn;
    if constexpr (kBones == 2) {
      if (b1 != 255) Bone(g, matrices + (uint32_t(b1) << 6), p, n, float(one - w0), p1, n1);
      sp = p0 + p1;
      sn = n0 + n1;
    } else {
      if (b1 != 255) {
        w1 = g.F32(rec + 12);
        Bone(g, matrices + (uint32_t(b1) << 6), p, n, w1, p1, n1);
      }
      const uint8_t b2 = g.U8(rec + 16);
      if (b2 != 255) Bone(g, matrices + (uint32_t(b2) << 6), p, n, float(float(one - w0) - w1), p2, n2);
      sp = (p0 + p1) + p2;
      sn = (n0 + n1) + n2;
    }
    g.PutF(o, sp[0]);
    g.PutF(o + 4, sp[1]);
    g.PutF(o + 8, sp[2]);
    g.PutF(o + 12, sn[0]);
    g.PutF(o + 16, sn[1]);
    g.PutF(o + 20, sn[2]);
    u0 = g.F32(uv + uint32_t(i) * 8);
    u1 = g.F32(uv + uint32_t(i) * 8 + 4);
    g.Put16(o + 24, Half(u0));
    g.Put16(o + 26, Half(u1));
    count = int32_t(g.U32(desc));  // the loop's bound, re-read as the original
  }
  rex::memory::MarkStoreCardsAt(base, out, o - out);
  // The registers the original leaves set (the rest are restored or volatile).
  ctx.r3.u64 = o - 28 + 24;
  ctx.f1.f64 = double(u0);
  ctx.f2.f64 = double(u1);
  ctx.fpscr.disableFlushMode();
}

// wwe2k14_skin_stats (2026-11-11). Several workers may skin at once: a lock, diagnostics only.
inline uint64_t SkinTick() {
#if defined(__aarch64__)
  uint64_t t;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));  // (cntvct_el0 traps on Horizon)
  return t;
#else
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}
struct SkinStats {
  std::mutex mutex;
  uint64_t frame = 0, window = ~uint64_t(0);
  uint64_t calls = 0, vertices = 0, ticks = 0, repeats = 0, repeat_vertices = 0, same_out = 0;
  std::vector<std::array<uint32_t, 4>> seen;  // this frame's (descriptor, matrices, output, vertices)
};
SkinStats g_skin_stats;
void SkinNote(uint32_t desc, uint32_t matrices, uint32_t out, uint32_t count, uint64_t ticks) {
  SkinStats& s = g_skin_stats;
  std::lock_guard lock(s.mutex);
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (frame != s.frame) {
    s.frame = frame;
    s.seen.clear();
    if (frame / 600 != s.window) {
      const bool report = s.window != ~uint64_t(0) && s.calls;
      const bool was_fast = REXCVAR_GET(wwe2k14_skin_ab) ? (s.window & 1) != 0 : REXCVAR_GET(wwe2k14_native_skin_fast);
      s.window = frame / 600;
      const double frames = 600.0;
      if (report) {
#if defined(__aarch64__)
      uint64_t hz;
      __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
      const double ms = double(s.ticks) * 1000.0 / double(hz);
#else
      const double ms = double(s.ticks) / 1e6;
#endif
      REXLOG_INFO("[skin] {} loop, {:.0f} frames: {:.1f} calls and {:.0f} vertices a frame, {:.3f} ms a frame ({:.1f} ns "
                  "a vertex); repeats of a call of the same frame (same descriptor and matrices): {:.1f} calls, {:.0f} "
                  "vertices a frame ({:.1f} into the same output)",
                  was_fast ? "fast" : "first", frames, double(s.calls) / frames, double(s.vertices) / frames, ms / frames,
                  s.vertices ? ms * 1e6 / double(s.vertices) : 0.0, double(s.repeats) / frames,
                  double(s.repeat_vertices) / frames, double(s.same_out) / frames);
      }
      s.calls = s.vertices = s.ticks = s.repeats = s.repeat_vertices = s.same_out = 0;
    }
  }
  ++s.calls;
  s.vertices += count;
  s.ticks += ticks;
  for (const auto& e : s.seen) {
    if (e[0] == desc && e[1] == matrices) {
      ++s.repeats;
      s.repeat_vertices += count;
      if (e[2] == out)
        ++s.same_out;
      return;
    }
  }
  s.seen.push_back({desc, matrices, out, count});
}

template <int kBones>
void Run(PPCContext& ctx, uint8_t* base, void (*original)(PPCContext&, uint8_t*)) {
  static const bool on = REXCVAR_GET(wwe2k14_native_skin);
  static const bool verify = REXCVAR_GET(wwe2k14_native_skin_verify);
  static const bool stats = REXCVAR_GET(wwe2k14_skin_stats);
  if (stats && !verify) {
    const Guest g{base};
    const uint32_t desc = ctx.r4.u32, matrices = ctx.r5.u32, out = ctx.r6.u32;
    const int32_t count = int32_t(g.U32(desc));
    const uint64_t t0 = SkinTick();
    if (on)
      Skin<kBones>(ctx, base);
    else
      original(ctx, base);
    SkinNote(desc, matrices, out, count > 0 ? uint32_t(count) : 0, SkinTick() - t0);
    return;
  }
  if (!on) return original(ctx, base);
  if (!verify) return Skin<kBones>(ctx, base);
  // Verify: the original's output, then the native one over it, compared.
  const Guest g{base};
  const int32_t count = int32_t(g.U32(ctx.r4.u32));
  const uint32_t out = ctx.r6.u32;
  const uint64_t r4 = ctx.r4.u64, r5 = ctx.r5.u64, r6 = ctx.r6.u64;  // the inputs (not the whole context: its cached
  original(ctx, base);                                                 // FPSCR mode must stay the host's)
  const uint64_t r3 = ctx.r3.u64;
  std::vector<uint8_t> want;
  if (count > 0) {
    want.resize(size_t(count) * 28);
    std::memcpy(want.data(), rex::memory::GuestPtr<const uint8_t*>(base, out), want.size());
  }
  ctx.r4.u64 = r4, ctx.r5.u64 = r5, ctx.r6.u64 = r6;
  Skin<kBones>(ctx, base);
  static std::atomic<uint64_t> calls{0}, bad{0};
  const uint64_t n = ++calls;
  if (count > 0 && std::memcmp(want.data(), rex::memory::GuestPtr<const uint8_t*>(base, out), want.size()) != 0) {
    size_t at = 0;
    const uint8_t* got = rex::memory::GuestPtr<const uint8_t*>(base, out);
    while (want[at] == got[at]) ++at;
    if (++bad <= 20)
      REXLOG_INFO("[skin] {} bones: MISMATCH, {} vertices, first at vertex {} byte {} ({:02X} vs {:02X})", kBones, count,
                  at / 28, at % 28, got[at], want[at]);
  } else if (r3 != ctx.r3.u64 && ++bad <= 20) {
    REXLOG_INFO("[skin] {} bones: r3 {:X} vs {:X}", kBones, ctx.r3.u64, r3);
  }
  if ((n & (n - 1)) == 0)
    REXLOG_INFO("[skin] verify: {} calls, {} mismatches (last: {} bones, {} vertices)", n, bad.load(), kBones, count);
}

}  // namespace

REX_HOOK_RAW(sub_82508738) { Run<2>(ctx, base, __imp__sub_82508738); }
REX_HOOK_RAW(sub_82508958) { Run<3>(ctx, base, __imp__sub_82508958); }
