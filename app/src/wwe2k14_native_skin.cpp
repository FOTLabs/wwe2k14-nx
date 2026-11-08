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
#include <atomic>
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

REX_EXTERN(__imp__sub_82508738);
REX_EXTERN(__imp__sub_82508958);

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

template <int kBones>
void Skin(PPCContext& ctx, uint8_t* base) {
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

template <int kBones>
void Run(PPCContext& ctx, uint8_t* base, void (*original)(PPCContext&, uint8_t*)) {
  static const bool on = REXCVAR_GET(wwe2k14_native_skin);
  static const bool verify = REXCVAR_GET(wwe2k14_native_skin_verify);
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
