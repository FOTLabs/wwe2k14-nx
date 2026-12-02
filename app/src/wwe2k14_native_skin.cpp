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
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>
#include <rex/system/xmemory.h>

#include "renut_engine/gpu/render/vertex_format.h"  // wwe2k14 (i-skin-direct): ConvertVertices, the host layout
#include "wwe2k14_skin_direct.h"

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

// wwe2k14 (2026-11-15, i-skin-direct; wwe2k14_skin_direct.h): the skinned vertices converted on the job thread into the
// host layout the render thread draws them in, and taken from there at the flush instead of converted again.
REXCVAR_DEFINE_INT32(wwe2k14_skin_direct, 0, "WWE2K14",
                     "The CPU skinning's output in the host vertex layout: 0 off; 1 counts only (which converted vertex "
                     "streams are skinning outputs, [skindirect] lines every 600 frames; nothing else changes); 2 the "
                     "native skinner also converts each drawn output on its job thread and the render thread copies "
                     "that instead of converting (guest memory written as before)");
REXCVAR_DEFINE_INT32(wwe2k14_skin_direct_verify, 256, "WWE2K14",
                     "wwe2k14_skin_direct 2: the first this many uses of a skinner's copy (and every 1024th after) are "
                     "compared with a real conversion of the guest vertices; a difference logs [skindirect] DIFFERENCE "
                     "and turns the copies off for the rest of the run (0: no comparison)");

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
void SkinFast(PPCContext& ctx, uint8_t* base, bool mark) {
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
  if (mark)  // wwe2k14 (i-skin-direct): else SkinCall marks the pages (kSkinCard)
    rex::memory::MarkStoreCardsAt(base, out, end - out);
  // The registers the original leaves set (the rest are restored or volatile).
  ctx.r3.u64 = end - 28 + 24;
  ctx.f1.f64 = double(u0);
  ctx.f2.f64 = double(u1);
  ctx.fpscr.disableFlushMode();
}

template <int kBones>
void SkinSlow(PPCContext& ctx, uint8_t* base, bool mark);

bool SkinFastNow() {
  static const bool fast = REXCVAR_GET(wwe2k14_native_skin_fast);
  static const bool ab = REXCVAR_GET(wwe2k14_skin_ab) && REXCVAR_GET(wwe2k14_skin_stats);
  return ab ? ((g_sa2_game_frames.load(std::memory_order_relaxed) / 600) & 1) != 0 : fast;
}

template <int kBones>
void Skin(PPCContext& ctx, uint8_t* base, bool mark = true) {
  const bool fast = SkinFastNow();
  if (fast)
    SkinFast<kBones>(ctx, base, mark);
  else
    SkinSlow<kBones>(ctx, base, mark);
}

template <int kBones>
void SkinSlow(PPCContext& ctx, uint8_t* base, bool mark) {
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
  if (mark)  // wwe2k14 (i-skin-direct): else SkinCall marks the pages (kSkinCard)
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

// wwe2k14 (2026-11-15, i-skin-direct; wwe2k14_skin_direct.h). The skinned ranges by physical address, each with the
// host layout the render thread last converted a stream of it in ("want") and the skinner's conversion of its last skin
// in that layout ("front"). Exactness: the render thread's conversion at a flush is ConvertVertices(layout, guest
// vertices at the flush); the copy is ConvertVertices(the same layout, the guest vertices the skinner just wrote), the
// same function, so the two are equal when the guest bytes are (each host vertex depends only on its own guest vertex in
// the word-copy layouts taken here, so a sub-range is a slice of the whole). The guest bytes are the skinner's while:
//  - no skinner is writing the range (Entry::busy, checked before and after the copy);
//  - no other writer touched its pages: the skinner leaves kSkinCard on all four views of each page, every guest store
//    and every other host writer of guest memory leaves 0, Renut's checks 1; the render thread takes the copy only when
//    every card of the range's pages (and of the page before, when the range starts in a page's first 16 bytes: an
//    unaligned store running over from it marks that page only) still reads kSkinCard; i-skin-pagebefore: when only
//    the page before's card is not held, the stream's first vertex (the only one with bytes in that page's first 16)
//    is taken when its guest bytes still equal the bytes its copy vertex was converted from (Entry::leads);
//  - the copy is of the range's last skin: a skin of an overlapping range, or a skin that finds a page of its range
//    written by another writer (a card not kSkinCard), invalidates every other entry on those bytes or pages.
// Locks: g_reg.mutex guards the map and each entry's fields but 'busy' and 'back'; the skinner converts into 'back'
// outside it (claimed by busy 0 -> 1) and publishes under it; the render thread works under it for a whole Fill.
namespace direct {

constexpr uint32_t kStride = 28;          // the skinning's output vertex
constexpr size_t kPruneAt = 1024, kMaxEntries = 4096;
constexpr uint64_t kIdleFrames = 1200;    // an entry not skinned for this long goes at a prune

int ModeNow() {
  static const int mode = REXCVAR_GET(wwe2k14_skin_direct);
  return mode;
}

// The fields of a host stream ConvertVertices reads in the layouts taken here (every element copied as words: Copy32,
// inside the guest vertex), and the endian mode.
struct Sig {
  uint32_t host_stride = 0, endian = 0, elements = 0;
  struct E {
    uint8_t guest_offset, host_offset, host_size, swap_halves;
  } e[8] = {};
  bool operator==(const Sig& o) const { return std::memcmp(this, &o, sizeof(Sig)) == 0; }
};
static_assert(sizeof(Sig) == 44, "Sig compared with memcmp: no padding");

bool MakeSig(const renut::gpu::HostVertexStream& s, uint32_t endian, Sig& out) {
  out = Sig{};
  if (!s.host_stride || s.host_stride > 64 || s.elements.empty() || s.elements.size() > 8)
    return false;
  out.host_stride = s.host_stride;
  out.endian = endian;
  out.elements = uint32_t(s.elements.size());
  uint64_t covered = 0;  // the host bytes some element writes
  bool same_layout = s.host_stride == kStride;
  for (size_t i = 0; i < s.elements.size(); ++i) {
    const renut::gpu::HostVertexElement& e = s.elements[i];
    if (e.conversion != renut::gpu::ElementConversion::Copy32 || !e.host_size || e.host_size % 4 ||
        e.guest_offset + e.host_size > kStride || e.host_offset + e.host_size > s.host_stride)
      return false;
    out.e[i] = {uint8_t(e.guest_offset), uint8_t(e.host_offset), uint8_t(e.host_size), uint8_t(e.swap_halves ? 1 : 0)};
    covered |= (e.host_size >= 64 ? ~uint64_t(0) : (uint64_t(1) << e.host_size) - 1) << e.host_offset;
    same_layout &= e.host_offset == e.guest_offset && !e.swap_halves;
  }
  // ConvertVertices' element path builds each host vertex in an uninitialised stack chunk: a host byte no element writes
  // is whatever that chunk held, so it differs between two conversions (no shader reads it, but the checks would see a
  // difference). Taken only when every host byte is written, or on the whole-vertex word-swap path (host stride = guest
  // stride, every element at its guest offset, no halves swapped), which writes every byte from the guest bytes.
  const uint64_t all = s.host_stride >= 64 ? ~uint64_t(0) : (uint64_t(1) << s.host_stride) - 1;
  return same_layout || (covered & all) == all;
}

// wwe2k14 (2026-11-15, i-skin-pagebefore): a vertex of a range that starts in a page's first 16 bytes (the bytes a
// store starting on the page before may run into while marking only that page's card), its guest bytes as read once
// after the skinner's mark; the copy's host vertex for it is converted from these bytes, not from guest memory, so a
// stream starting at it may be taken with the page before's card not held when the guest bytes still equal these.
struct Lead {
  uint32_t index = 0;                   // the vertex within the entry
  alignas(16) uint8_t bytes[kStride]{};  // its guest bytes, as converted into the copy
};

struct Entry {
  uint32_t physical = 0, count = 0;  // count vertices of 28 bytes from this physical address (fixed)
  std::atomic<uint32_t> busy{0};     // a skinner is writing the range
  // Under g_reg.mutex:
  bool valid = false;  // 'front' is the conversion of the range's last skin, in 'layout'
  Sig layout{};
  std::vector<uint8_t> front;
  std::vector<Lead> leads;  // i-skin-pagebefore: front's vertices starting in a page's first 16 bytes (index order)
  bool want = false;  // the layout the render thread last converted a stream of the range in
  Sig want_sig{};
  renut::gpu::HostVertexStream want_stream;
  uint64_t frame = 0;  // the game frame of the last skin
  // The claiming skinner's (busy 1):
  std::vector<uint8_t> back;
  std::vector<Lead> back_leads;  // i-skin-pagebefore: back's leads (swapped with 'leads' with back)
  uint64_t End() const { return uint64_t(physical) + uint64_t(count) * kStride; }
};

struct Registry {
  std::mutex mutex;
  std::map<uint64_t, std::shared_ptr<Entry>> entries;  // by physical << 32 | count
  uint32_t max_bytes = 0;
  uint64_t pruned_frame = 0;
};
Registry g_reg;

// Diagnostics ([skindirect] lines, the render thread's Fill reports them every 600 game frames).
enum : int { kRefLayout, kRefNoCopy, kRefOtherLayout, kRefBusy, kRefCards, kRefCount };
struct Counters {
  std::atomic<uint64_t> fills{0}, fill_bytes{0}, skin_fills{0}, skin_bytes{0}, direct{0}, direct_bytes{0}, raced{0};
  std::atomic<uint64_t> refused[kRefCount] = {};
  std::atomic<uint64_t> calls{0}, registered{0}, unclaimed{0}, full{0}, converted{0}, convert_ticks{0};
  std::atomic<uint64_t> compared{0}, differences{0};
  // i-run-early task 2: the kRefCards refusals by the card found: 0 (a guest store or host writer), 1 (Renut's check
  // of a page some other writer had written), other; those without cards (the store cards off); and of the first
  // three, those where only the page before the range was not held (the range starts in a page's first 16 bytes).
  std::atomic<uint64_t> cards_seen[5] = {};
  // i-skin-pagebefore: streams whose own pages' cards were all held but the page before's was not (the stream starts in
  // a page's first 16 bytes): taken because the guest bytes of its first vertex still equal the lead the copy was
  // converted from (before_taken); refused because they differ (before_changed) or the copy has no lead there
  // (before_nolead). The two refusals are also counted in cards_seen[4] and kRefCards, as before.
  std::atomic<uint64_t> before_taken{0}, before_changed{0}, before_nolead{0};
  std::atomic<uint64_t> before_compared{0};  // of the checks' 'compared', those of lead-compare uses (run total)
};
Counters g_count;
std::atomic<bool> g_off{false};  // a check found a difference
std::atomic<uint64_t> g_uses{0};
std::atomic<uint64_t> g_direct_total{0};  // copies taken for a draw, run total (the [skindirect] line)
// i-skin-pagebefore: uses accepted by the lead compare (run total), with their own check schedule (the first 'verify'
// of them and every 1024th), so the newly accepted streams are byte-compared whatever the shared schedule does.
std::atomic<uint64_t> g_before_uses{0};

// Entries meeting [a, b) (lock held).
template <class F>
void ForOverlapping(uint64_t a, uint64_t b, F&& f) {
  const uint64_t from = a > g_reg.max_bytes ? a - g_reg.max_bytes : 0;
  for (auto it = g_reg.entries.lower_bound(from << 32); it != g_reg.entries.end() && (it->first >> 32) < b; ++it) {
    Entry& e = *it->second;
    if (e.End() > a)
      f(e);
  }
}

// The physical address of a guest address in one of the views of physical memory (as draw.cpp PhysicalOf), or
// UINT32_MAX.
uint32_t PhysicalOfGuest(uint32_t va) {
  if (va >= 0xA0000000u)
    return (va & 0x1FFFFFFFu) + (va >= 0xE0000000u ? 0x1000u : 0u);
  if (va >= 0x7F000000u && va < 0x80000000u)
    return va - 0x7F000000u;
  return UINT32_MAX;
}

// A physical page's cards, as draw.cpp PagesClean reads them: the views 0xA0000000, 0xC0000000, 0xE0000000 (one page
// lower) and, in the first 16 MB, 0x7F000000.
inline void Views(uint8_t* cards, uint32_t page, uint8_t* v[4]) {
  v[0] = cards + 0xA0000u + page;
  v[1] = cards + 0xC0000u + page;
  v[2] = page ? cards + 0xE0000u + page - 1 : v[0];
  v[3] = page < 0x1000u ? cards + 0x7F000u + page : v[0];
}

std::shared_ptr<Entry> FindOrAdd(uint32_t physical, uint32_t count, uint64_t frame) {  // lock held
  const uint64_t key = uint64_t(physical) << 32 | count;
  const auto it = g_reg.entries.find(key);
  if (it != g_reg.entries.end())
    return it->second;
  if (g_reg.entries.size() >= kPruneAt && frame - g_reg.pruned_frame >= 600) {
    g_reg.pruned_frame = frame;
    g_reg.max_bytes = 0;
    for (auto at = g_reg.entries.begin(); at != g_reg.entries.end();) {
      Entry& e = *at->second;
      if (e.frame + kIdleFrames < frame && !e.busy.load(std::memory_order_acquire)) {
        at = g_reg.entries.erase(at);  // a skinner holding it keeps it alive (shared_ptr) until it is done
      } else {
        g_reg.max_bytes = std::max(g_reg.max_bytes, e.count * kStride);
        ++at;
      }
    }
  }
  if (g_reg.entries.size() >= kMaxEntries) {
    g_count.full.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  auto e = std::make_shared<Entry>();
  e->physical = physical;
  e->count = count;
  e->frame = frame;
  g_reg.max_bytes = std::max(g_reg.max_bytes, count * kStride);
  g_reg.entries.emplace(key, e);
  g_count.registered.fetch_add(1, std::memory_order_relaxed);
  return e;
}

// The pages of [physical, physical + bytes) marked kSkinCard; any page some other writer had marked (a card not
// kSkinCard: 0 written, 1 checked by Renut since, either way not proof of the skinner's bytes) invalidates every other
// entry on it (and on the next page's first 16 bytes: a store running over). Lock held.
void MarkPages(uint8_t* cards, uint32_t physical, uint32_t bytes, const Entry* self) {
  const uint32_t first = physical >> 12, last = uint32_t((uint64_t(physical) + bytes - 1) >> 12);
  for (uint32_t page = first; page <= last; ++page) {
    uint8_t* v[4];
    Views(cards, page, v);
    bool written = false;
    // (i-run-early task 2: 3, a skinner's card Renut has checked since, is no other writer either.)
    for (uint8_t* c : v)
      written |= !wwe2k14::skin_direct::SkinCardHeld(
          __atomic_exchange_n(c, wwe2k14::skin_direct::kSkinCard, __ATOMIC_SEQ_CST));
    if (written) {
      const uint64_t a = uint64_t(page) << 12;
      ForOverlapping(a, a + 4096 + 16, [&](Entry& o) {
        if (&o != self)
          o.valid = false;
      });
    }
  }
}

// (i-run-early task 2) 'seen': the first card that is not the skinner's (0 a store or host writer, 1 Renut's check
// after one, else other), and 'before': it is the page before's (the range's own pages all held), for the refusal's
// count. The range's own pages are read first, then the page before: the same cards, the same answer.
bool CardsHeld(uint8_t* cards, uint32_t physical, uint32_t bytes, uint8_t& seen, bool& before) {
  const uint32_t first = physical >> 12;
  const uint32_t last = uint32_t((uint64_t(physical) + bytes - 1) >> 12);
  before = false;
  const auto held = [&seen, cards](uint32_t page) {
    uint8_t* v[4];
    Views(cards, page, v);
    for (uint8_t* c : v) {
      // i-run-early task 2: 2 (the skinner's mark) or 3 (that mark, seen by Renut's check since): no other writer.
      const uint8_t card = __atomic_load_n(c, __ATOMIC_SEQ_CST);
      if (!wwe2k14::skin_direct::SkinCardHeld(card)) {
        seen = card;
        return false;
      }
    }
    return true;
  };
  for (uint32_t page = first; page <= last; ++page)
    if (!held(page))
      return false;
  if ((physical & 0xFFFu) < 16 && first && !held(first - 1)) {
    before = true;
    return false;
  }
  return true;
}

}  // namespace direct

// A skinning call (instead of Skin) with wwe2k14_skin_direct on: the guest vertices as before; with 2, also their
// conversion into the layout the render thread asked for, published with the pages' cards.
template <int kBones>
void SkinCall(PPCContext& ctx, uint8_t* base) {
  using namespace direct;
  const int mode = ModeNow();
  if (!mode)
    return Skin<kBones>(ctx, base);
  const uint32_t out = ctx.r6.u32;
  const int32_t count = int32_t(Guest{base}.U32(ctx.r4.u32));
  const uint32_t physical = PhysicalOfGuest(out);
  if (count <= 0 || physical == UINT32_MAX || uint64_t(count) * kStride > 0x20000000u - physical)
    return Skin<kBones>(ctx, base);
  g_count.calls.fetch_add(1, std::memory_order_relaxed);
  const uint32_t bytes = uint32_t(count) * kStride;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  std::shared_ptr<Entry> e;
  bool have = false;
  Sig want{};
  renut::gpu::HostVertexStream stream;
  {
    std::lock_guard lock(g_reg.mutex);
    e = FindOrAdd(physical, uint32_t(count), frame);
    // (After a check's difference the copies are never taken again: no conversion on the job threads either.)
    if (e && mode >= 2 && e->want && !g_off.load(std::memory_order_relaxed)) {
      have = true;
      want = e->want_sig;
      stream = e->want_stream;
    }
    if (e && mode < 2)
      e->frame = frame;
  }
  if (mode < 2)
    return Skin<kBones>(ctx, base);
  uint32_t idle = 0;
  if (!e || !e->busy.compare_exchange_strong(idle, 1u, std::memory_order_seq_cst)) {
    // Not claimed (the map full, or another skinner on the range): written and marked as without the copies.
    g_count.unclaimed.fetch_add(1, std::memory_order_relaxed);
    Skin<kBones>(ctx, base);
    std::lock_guard lock(g_reg.mutex);
    ForOverlapping(physical, uint64_t(physical) + bytes, [](Entry& o) { o.valid = false; });
    return;
  }
  Skin<kBones>(ctx, base, false);
  {
    // The pages marked right after the guest writes, where the loop marked them (kSkinCard instead of 0: written, for
    // every other reader of the cards); the copy is published below, while busy keeps the render thread off it.
    std::lock_guard lock(g_reg.mutex);
    MarkPages(base, physical, bytes, e.get());
  }
  if (have) {
    const uint64_t t0 = SkinTick();
    e->back.resize(size_t(count) * want.host_stride);
    const uint8_t* src = rex::memory::GuestPtr<const uint8_t*>(base, out);
    // i-skin-pagebefore: the vertices starting in a page's first 16 bytes, their guest bytes read once now (after the
    // mark above: a write to them from here on is a card 0 on their page or a change of these bytes), before the
    // conversion; at most one such vertex a page (28 > 16).
    e->back_leads.clear();
    {
      const uint64_t lo = physical, hi = uint64_t(physical) + bytes;
      for (uint64_t page = lo >> 12; (page << 12) < hi; ++page) {
        const uint64_t at = page << 12;
        const uint64_t index = at <= lo ? 0 : (at - lo + kStride - 1) / kStride;
        if (index >= uint64_t(count) || lo + index * kStride >= at + 16)
          continue;
        Lead& l = e->back_leads.emplace_back();
        l.index = uint32_t(index);
        std::memcpy(l.bytes, src + index * kStride, kStride);
      }
    }
    renut::gpu::ConvertVertices(stream, src, kStride, uint32_t(count), want.endian, e->back.data());
    // ... and their host vertices converted from those bytes (ConvertVertices is per-vertex pure for the word-copy
    // layouts taken: the same bytes give the same host vertex), so the copy's vertex is exactly the lead's conversion.
    for (const Lead& l : e->back_leads)
      renut::gpu::ConvertVertices(stream, l.bytes, kStride, 1, want.endian,
                                  e->back.data() + size_t(l.index) * want.host_stride);
    g_count.convert_ticks.fetch_add(SkinTick() - t0, std::memory_order_relaxed);
    g_count.converted.fetch_add(uint64_t(count), std::memory_order_relaxed);
  }
  {
    std::lock_guard lock(g_reg.mutex);
    ForOverlapping(physical, uint64_t(physical) + bytes, [&](Entry& o) {
      if (&o != e.get())
        o.valid = false;
    });
    e->valid = have && e->want && e->want_sig == want;
    if (e->valid) {
      e->front.swap(e->back);
      e->leads.swap(e->back_leads);  // i-skin-pagebefore: the leads of the copy now in front
      e->layout = want;
    }
    e->frame = frame;
  }
  e->busy.store(0, std::memory_order_seq_cst);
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
      SkinCall<kBones>(ctx, base);
    else
      original(ctx, base);
    SkinNote(desc, matrices, out, count > 0 ? uint32_t(count) : 0, SkinTick() - t0);
    return;
  }
  if (!on) return original(ctx, base);
  if (!verify) return SkinCall<kBones>(ctx, base);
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
  SkinCall<kBones>(ctx, base);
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

// wwe2k14 (2026-11-15, i-skin-direct): the render thread's side (wwe2k14_skin_direct.h).
namespace wwe2k14::skin_direct {

int Mode() { return ::direct::ModeNow(); }

namespace {

// Every 600 game frames, from the render thread (Fill's only caller, under the video lock).
void Report() {
  using namespace ::direct;
  static uint64_t window = ~uint64_t(0);
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (frame / 600 == window)
    return;
  const bool report = window != ~uint64_t(0);
  window = frame / 600;
  constexpr double kFrames = 600.0;
  const auto take = [](std::atomic<uint64_t>& a) { return double(a.exchange(0, std::memory_order_relaxed)); };
  const double fills = take(g_count.fills) / kFrames, fill_kb = take(g_count.fill_bytes) / kFrames / 1024.0;
  const double skin = take(g_count.skin_fills) / kFrames, skin_kb = take(g_count.skin_bytes) / kFrames / 1024.0;
  const double taken = take(g_count.direct) / kFrames, taken_kb = take(g_count.direct_bytes) / kFrames / 1024.0;
  const double raced = take(g_count.raced) / kFrames;
  double refused[kRefCount];
  for (int i = 0; i < kRefCount; ++i)
    refused[i] = take(g_count.refused[i]) / kFrames;
  const double calls = take(g_count.calls) / kFrames, unclaimed = take(g_count.unclaimed) / kFrames;
  const double converted = take(g_count.converted) / kFrames, ticks = take(g_count.convert_ticks);
  const double registered = take(g_count.registered), full = take(g_count.full);
  double seen[5];  // i-run-early task 2: the card refusals by the card found
  for (int i = 0; i < 5; ++i)
    seen[i] = take(g_count.cards_seen[i]) / kFrames;
  // i-skin-pagebefore: page before not held, own pages held: taken by the lead compare / bytes changed / no lead.
  const double before_taken = take(g_count.before_taken) / kFrames;
  const double before_changed = take(g_count.before_changed) / kFrames;
  const double before_nolead = take(g_count.before_nolead) / kFrames;
#if defined(__aarch64__)
  uint64_t hz;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
  const double ms = ticks * 1000.0 / double(hz) / kFrames;
#else
  const double ms = ticks / 1e6 / kFrames;
#endif
  if (!report)
    return;
  size_t entries;
  {
    std::lock_guard lock(g_reg.mutex);
    entries = g_reg.entries.size();
  }
  REXLOG_INFO("[skindirect] mode {}{}, 600 frames: {:.1f} vertex streams converted a frame ({:.0f} KB of guest "
              "vertices), {:.1f} of them in a skinned range ({:.0f} KB); taken from the skinner's copy {:.1f} ({:.0f} "
              "KB host); not taken: {:.1f} layout not word copies, {:.1f} no copy yet, {:.1f} copy in another layout, "
              "{:.1f} skinner writing, {:.1f} cards written by another writer (card 0 {:.1f}, card 1 {:.1f}, other "
              "{:.1f}, no cards {:.1f}; only the page before {:.1f}: of these, its bytes changed {:.1f}, no lead "
              "{:.1f}); page before not held but the first vertex's bytes unchanged (taken) {:.1f}; {:.1f} raced a "
              "skinner (converted); "
              "skinner: {:.1f} calls a frame, {:.0f} vertices converted a frame ({:.3f} ms a frame on the job "
              "threads), {:.1f} unclaimed; {} ranges ({:.0f} new, {:.0f} refused, map full); checks: {} compared "
              "({} of them page-before lead uses), {} differences; run totals: {} copies used, {} uses (taken or "
              "checked), {} page-before lead uses",
              ModeNow(), g_off.load(std::memory_order_relaxed) ? " (off after a difference)" : "", fills, fill_kb,
              skin, skin_kb, taken, taken_kb, refused[kRefLayout], refused[kRefNoCopy], refused[kRefOtherLayout],
              refused[kRefBusy], refused[kRefCards], seen[0], seen[1], seen[2], seen[3], seen[4], before_changed,
              before_nolead, before_taken, raced, calls,
              converted, ms,
              unclaimed, entries, registered, full,
              g_count.compared.load(std::memory_order_relaxed),
              g_count.before_compared.load(std::memory_order_relaxed),
              g_count.differences.load(std::memory_order_relaxed),
              g_direct_total.load(std::memory_order_relaxed), g_uses.load(std::memory_order_relaxed),
              g_before_uses.load(std::memory_order_relaxed));
}

}  // namespace

bool Fill(const renut::gpu::HostVertexStream& stream, const uint8_t* guest, uint32_t stride, uint32_t count,
          uint32_t endian, uint8_t* host, uint32_t physical, uint8_t* cards) {
  using namespace ::direct;
  const int mode = ModeNow();
  if (!mode)
    return false;
  Report();
  g_count.fills.fetch_add(1, std::memory_order_relaxed);
  g_count.fill_bytes.fetch_add(uint64_t(count) * stride, std::memory_order_relaxed);
  if (stride != kStride || !count || !guest || physical == UINT32_MAX ||
      uint64_t(count) * kStride > 0x20000000u - physical)
    return false;
  const uint32_t bytes = count * kStride;
  Sig sig{};
  const bool words = mode >= 2 && MakeSig(stream, endian, sig);
  std::lock_guard lock(g_reg.mutex);
  Entry* hit = nullptr;
  bool any = false;
  ForOverlapping(physical, uint64_t(physical) + 1, [&](Entry& e) {
    if (e.physical > physical || e.End() < uint64_t(physical) + bytes || (physical - e.physical) % kStride)
      return;
    any = true;
    if (words && (!e.want || !(e.want_sig == sig))) {  // the layout its next skin converts into
      e.want = true;
      e.want_sig = sig;
      e.want_stream = stream;
    }
    if (e.valid && !hit)
      hit = &e;
  });
  if (!any)
    return false;
  g_count.skin_fills.fetch_add(1, std::memory_order_relaxed);
  g_count.skin_bytes.fetch_add(bytes, std::memory_order_relaxed);
  if (mode < 2 || g_off.load(std::memory_order_relaxed))
    return false;
  const auto refuse = [](int why) {
    g_count.refused[why].fetch_add(1, std::memory_order_relaxed);
    return false;
  };
  if (!words)
    return refuse(kRefLayout);
  if (!hit)
    return refuse(kRefNoCopy);
  if (!(hit->layout == sig))
    return refuse(kRefOtherLayout);
  if (hit->busy.load(std::memory_order_seq_cst))
    return refuse(kRefBusy);
  uint8_t seen = 0;
  bool before = false;
  bool by_lead = false;  // i-skin-pagebefore: taken with the page before's card not held, by the lead compare
  if (!cards || !CardsHeld(cards, physical, bytes, seen, before)) {  // (no cards: the store cards off, no proof)
    if (cards && before) {
      // i-skin-pagebefore: the stream's own pages are all held (no writer but the skinner started a store on them
      // since its mark); only a store starting on the page before, running into this page's first 16 bytes, is not
      // excluded. The stream's bytes there all belong to its first vertex (28 > 16), whose copy vertex was converted
      // from the lead's bytes: equal guest bytes now give that same host vertex.
      const uint32_t index = (physical - hit->physical) / kStride;
      const Lead* lead = nullptr;
      for (const Lead& l : hit->leads)
        if (l.index == index) {
          lead = &l;
          break;
        }
      if (!lead) {
        g_count.before_nolead.fetch_add(1, std::memory_order_relaxed);
      } else if (std::memcmp(guest, lead->bytes, kStride) != 0) {
        g_count.before_changed.fetch_add(1, std::memory_order_relaxed);
      } else {
        by_lead = true;
        g_count.before_taken.fetch_add(1, std::memory_order_relaxed);
      }
    }
    if (!by_lead) {
      g_count.cards_seen[!cards ? 3 : seen <= 1 ? seen : 2].fetch_add(1, std::memory_order_relaxed);
      if (cards && before)
        g_count.cards_seen[4].fetch_add(1, std::memory_order_relaxed);
      return refuse(kRefCards);
    }
  }
  const size_t offset = size_t((physical - hit->physical) / kStride) * sig.host_stride;
  const size_t n = size_t(count) * sig.host_stride;
  if (offset + n > hit->front.size())
    return refuse(kRefNoCopy);  // (cannot happen: front holds the entry's whole range)
  const uint8_t* copy = hit->front.data() + offset;
  static const int verify = REXCVAR_GET(wwe2k14_skin_direct_verify);
  const uint64_t use = g_uses.fetch_add(1, std::memory_order_relaxed);
  // i-skin-pagebefore: a lead-compare use is also checked on its own schedule (the first 'verify' of them, every 1024th).
  const uint64_t before_use = by_lead ? g_before_uses.fetch_add(1, std::memory_order_relaxed) : 1;
  const bool before_check = by_lead && (before_use < uint64_t(verify) || before_use % 1024 == 0);
  if (verify > 0 && (use < uint64_t(verify) || use % 1024 == 0 || before_check)) {
    // The real conversion, compared with the copy; the draw gets the conversion.
    static std::vector<uint8_t> real;
    real.resize(n);
    renut::gpu::ConvertVertices(stream, guest, stride, count, endian, real.data());
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (hit->busy.load(std::memory_order_seq_cst)) {
      g_count.raced.fetch_add(1, std::memory_order_relaxed);  // a skinner started on it: not a fair comparison
    } else {
      g_count.compared.fetch_add(1, std::memory_order_relaxed);
      if (by_lead)
        g_count.before_compared.fetch_add(1, std::memory_order_relaxed);  // i-skin-pagebefore (run total)
      if (std::memcmp(real.data(), copy, n) != 0) {
        size_t at = 0;
        while (real[at] == copy[at])
          ++at;
        g_count.differences.fetch_add(1, std::memory_order_relaxed);
        g_off.store(true, std::memory_order_relaxed);
        size_t differing = 0;
        for (size_t k = at; k < n; ++k)
          differing += real[k] != copy[k];
        REXLOG_ERROR("[skindirect] DIFFERENCE at use {}: physical {:08X} (range {:08X}, {} vertices; stream at host "
                     "offset {} of the copy), {} vertices of host stride {}, {} elements, endian {}: stream byte {} = "
                     "vertex {} byte {} copy {:02X} conversion {:02X}, {} bytes differ{}; the skinner's copies are off "
                     "for the rest of the run (the normal conversion from now on)",
                     use, physical, hit->physical, hit->count, offset, count, sig.host_stride, sig.elements, endian, at,
                     at / sig.host_stride, at % sig.host_stride, copy[at], real[at], differing,
                     by_lead ? " (taken by the page-before lead compare)" : "");
      }
    }
    std::memcpy(host, real.data(), n);
    return true;
  }
  std::memcpy(host, copy, n);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (hit->busy.load(std::memory_order_seq_cst)) {
    // A skinner started on the range during the copy: what the guest holds now, as the conversion would have read.
    renut::gpu::ConvertVertices(stream, guest, stride, count, endian, host);
    g_count.raced.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  g_count.direct.fetch_add(1, std::memory_order_relaxed);
  g_count.direct_bytes.fetch_add(n, std::memory_order_relaxed);
  g_direct_total.fetch_add(1, std::memory_order_relaxed);
  return true;
}

}  // namespace wwe2k14::skin_direct

REX_HOOK_RAW(sub_82508738) { Run<2>(ctx, base, __imp__sub_82508738); }
REX_HOOK_RAW(sub_82508958) { Run<3>(ctx, base, __imp__sub_82508958); }
