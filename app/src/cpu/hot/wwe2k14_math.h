// wwe2k14 (2026-11-13): hand-written natives of the game's hot vector-maths leaves (side-session note M3 / w3 rank 2).
//
//   sub_825D0618  sincos of a scalar angle: range reduction by 2 pi, two VMX polynomial dot products (main 2.7 %,
//                 skinning worker 4.2-8.8 % of the samples)
//   sub_82296630  4x4 matrix multiply, rows of r4 by r5 into r3 (VMX; main 0.8-1.6 %, worker 4.5 %)
//   sub_82C32A88  vec4 (r3) x mat4 (r4) into r3, scalar fmadds over the transposed matrix (main 1.9 %, worker 13.9 %)
//   sub_82C32BC0  vec4 (r5) x mat4 (r4) into r3, the same body with other registers (main 1.4 %)
//   sub_82C32DE0  rotation matrix about Y from an angle (wrap to [-pi, pi], sincos, 16 stores)
//   sub_82C32EC8  the same about Z
//
// Exactness. Each native performs the recompiled function's own operations (app/generated/default, the statements of
// the optimised codegen) in the same order, with the generated pch's own helpers and macros (REX_FMULS, REX_FADDS,
// std::fma for fmadds/fnmsubs, rex::ppc::SingleToDoublePure / QuietSingleBits / fctidz / GeZeroAnyMode,
// REX_RO_U32 / REX_RO_V128 / REX_RO_CFG_U32, REX_BSWAP128, REX_CARD) and the same simde calls for the VMX
// instructions (vmulfp128 = simde_mm_mul_ps, vmaddfp = add(mul) - two roundings, never fused -, vmsum4fp128 =
// simde_mm_dp_ps 0xFF, vspltw = shuffle_epi32, vmrghw/vmrglw = unpackhi/lo_epi32). On the Switch these simde calls
// are the NEON instructions themselves (SIMDE_ARM_NEON_A64V8_NATIVE: vmulq_f32, vaddq_f32, vmulq_f32 + vaddvq_f32,
// dup/zip), and on the PC (verify mode) they are the same SSE code the original runs, so the two versions agree on
// each platform, including dp's summation order, which differs between the platforms. The executable is compiled
// with -ffp-contract=off (app/CMakeLists.txt, also at the LTO link), so nothing is fused here that is not fused
// there. The flush-to-zero mode is switched exactly where the original switches it (ctx.fpscr's own functions,
// conditional or unconditional as generated), and Pin() keeps every floating-point operation on its side of each
// switch (an `msr fpcr` is a volatile asm without operands: the compiler could otherwise move register-only
// arithmetic across it).
//
// What differs is only where the values live: in host registers instead of PPCContext slots and guest stack bytes.
// The guest stack round trips of the originals (stfs x4 + lvx; stvx x4 + 16 lfs; stfs x4 + ld x2; stfs + lfs) become
// lane moves, the bytes they leave on the stack are still stored (once, in their final state), and every register
// the original writes is written with its final value (volatile ones too: the guard compares all of them, Cmp
// kAllNaN). Stack round trips are only equivalent when the stack is 16-aligned (lvx/stvx ignore the low four
// address bits) and no pointer argument points into the scratch area below r1: otherwise the native declines and
// the original runs (no caller does either; the decline is a test and a branch).
//
// Not here: sub_82C31CB0 (a tree search, pointer chasing: no arithmetic to gain) and the other 0x82C3xxxx leaves
// (each < 0.5 % in console76).
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace sa2::hot::wwe_math {

using VF = simde__m128;
using VI = simde__m128i;

// Keeps a value's computation before, and its uses after, this point relative to the flush-mode switches (volatile
// asm statements keep their order among themselves).
template <typename T>
[[gnu::always_inline]] inline void Pin(T& x) {
#if defined(__aarch64__) || defined(_M_ARM64)
  __asm__ __volatile__("" : "+w"(x));
#elif defined(__x86_64__) || defined(_M_X64)
  __asm__ __volatile__("" : "+x"(x));
#endif
}
template <typename... T>
[[gnu::always_inline]] inline void Pins(T&... x) {
  (Pin(x), ...);
}

[[gnu::always_inline]] inline VI LoadV(uint8_t* base, uint32_t ea) {  // lvx128 (ea already masked)
  return REX_BSWAP128(simde_mm_load_si128((simde__m128i*)REX_RAW_ADDR(ea)));
}
[[gnu::always_inline]] inline void StoreV(uint8_t* base, uint32_t ea, VI v) {  // stvx128 with its card
  REX_CARD(ea), simde_mm_store_si128((simde__m128i*)REX_RAW_ADDR(ea), REX_BSWAP128(v));
}
[[gnu::always_inline]] inline void PutV(PPCVRegister& r, VI v) { simde_mm_store_si128((simde__m128i*)r.u8, v); }
[[gnu::always_inline]] inline void PutV(PPCVRegister& r, VF v) { simde_mm_store_ps(r.f32, v); }
[[gnu::always_inline]] inline VF F(VI v) { return simde_mm_castsi128_ps(v); }
[[gnu::always_inline]] inline VI I(VF v) { return simde_mm_castps_si128(v); }
// Host lane L of a register (guest element 3-L: the context keeps vectors byte-reversed).
template <int L>
[[gnu::always_inline]] inline uint32_t Lane(VI v) {
  return uint32_t(simde_mm_extract_epi32(v, L));
}
template <int L>
[[gnu::always_inline]] inline uint32_t Lane(VF v) {
  return uint32_t(simde_mm_extract_epi32(I(v), L));
}
[[gnu::always_inline]] inline float BitsF(uint32_t b) {
  float f;
  std::memcpy(&f, &b, 4);
  return f;
}
[[gnu::always_inline]] inline uint32_t FBits(float f) {
  uint32_t b;
  std::memcpy(&b, &f, 4);
  return b;
}
// Big-endian words / doublewords into guest memory, no card (the caller marks the cards the original marks).
[[gnu::always_inline]] inline void StoreWords(uint8_t* base, uint32_t a, const uint32_t* w, int n) {
  uint32_t be[16];
  for (int i = 0; i < n; ++i) be[i] = __builtin_bswap32(w[i]);
  std::memcpy(REX_RAW_ADDR(a), be, size_t(n) * 4);
}
[[gnu::always_inline]] inline void Store64(uint8_t* base, uint32_t a, uint64_t v) {
  v = __builtin_bswap64(v);
  std::memcpy(REX_RAW_ADDR(a), &v, 8);
}
[[gnu::always_inline]] inline void Store32(uint8_t* base, uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(REX_RAW_ADDR(a), &v, 4);
}
// [a, a+an) and [b, b+bn) share a byte (64-bit sums: no wrap).
[[gnu::always_inline]] inline bool Overlap(uint32_t a, uint32_t an, uint32_t b, uint32_t bn) {
  return uint64_t(a) < uint64_t(b) + bn && uint64_t(b) < uint64_t(a) + an;
}

// ---------------------------------------------------------------------------------------------------------------------
// sub_825D0618: f1 = angle; *r4 and *r3 receive the two results (stfs), the 16 bytes below r1 the last dot product.
// Leaves r5-r11 = r1-16, f0-f13, v41-v63, flush mode off. The caller has checked r1 % 16 == 0.
struct SinCosOut {
  uint32_t at_r4, at_r3;  // the singles stored at r4 and r3
};
[[gnu::always_inline]] inline SinCosOut SinCos(PPCContext& ctx, uint8_t* base) {
  const uint32_t r3 = ctx.r3.u32, r4 = ctx.r4.u32;
  PPCRegister temp{}, fb13{};
  PPCRegister f0, f1 = ctx.f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, f13;
  temp.u32 = REX_RO_U32(0x82118560, 0x40490FDB);  // lfs f0 (pi)
  f0.f64 = rex::ppc::SingleToDoubleAnyMode(temp.u32);
  ctx.fpscr.disableFlushMode();
  Pins(f1.f64, f0.f64);
  f10.f64 = double(float(f1.f64 + f0.f64));  // fadds f10,f1,f0
  temp.u32 = REX_RO_U32(0x82003160, 0x3E22F983);
  f12.f64 = double(temp.f32);
  temp.u32 = REX_RO_U32(0x82000A98, 0x40C90FDB);
  f11.f64 = double(temp.f32);
  fb13.u32 = REX_RO_CFG_U32(0x8218B8C0, 0x3F800000u, REX_LOAD_U32(0x8218B8C0u));
  const uint32_t w0 = rex::ppc::QuietSingleBits(fb13.u32);  // stfs f13,-16(r1)
  const VI v62 = REX_RO_V128(0x82001C20, 0x3F800000BF000000ull, 0x3D2AAAABBAB60B61ull);
  const VI v60 = REX_RO_V128(0x82001C30, 0x37D00D01B493F27Eull, 0x310F76C8AD49CBA5ull);
  REX_FABS(f9, f10);
  const VI v58 = REX_RO_V128(0x82001C40, 0x29573F9FA53413C3ull, 0x20F2A15D9C8671CBull);
  const VI v59 = REX_RO_V128(0x82001C00, 0x3638EF1DB2D7322Bull, 0x2F309231AB573F9Full);
  const VI v57 = REX_RO_V128(0x82001C10, 0x274A963CA317A4DAull, 0x1EB8DC789A3B0DA1ull);
  const VI v61 = REX_RO_V128(0x82001BF0, 0x3F800000BE2AAAABull, 0x3C088889B9500D01ull);
  f8.f64 = REX_FMULS(f9.f64, f12.f64);
  f7.s64 = rex::ppc::fctidz(f8.f64);
  f6.f64 = double(f7.s64);
  f5.f64 = double(float(f6.f64));
  f4.f64 = double(float(-std::fma(f5.f64, f11.f64, -f9.f64)));  // fnmsubs f4,f5,f11,f9
  f3.f64 = REX_FSUBS(f4.f64, f0.f64);
  REX_FNEG(f2, f3);
  f0.f64 = rex::ppc::GeZeroAnyMode(f10.f64) ? f3.f64 : f2.f64;  // fsel
  float s1 = float(f0.f64);                                       // stfs f0,-12(r1)
  f13.f64 = REX_FMULS(f0.f64, f0.f64);
  float s2 = float(f13.f64);  // stfs f13,-8(r1)
  f1.f64 = REX_FMULS(f13.f64, f0.f64);
  float s3 = float(f1.f64);  // stfs f1,-4(r1)
  Pins(s1, s2, s3, f1.f64, f2.f64, f3.f64, f4.f64, f5.f64, f6.f64, f8.f64, f9.f64);
  ctx.fpscr.enableFlushModeUnconditional();
  // lvx128 v63,(r1-16): the four words just stored, guest element 0 (host lane 3) first.
  VI v63 = simde_mm_set_epi32(int(w0), int(FBits(s1)), int(FBits(s2)), int(FBits(s3)));
  Pin(v63);
  const VF v56 = simde_mm_mul_ps(F(v63), F(v63));
  const VI v52 = simde_mm_shuffle_epi32(v63, 0xAA);
  const VF v54 = simde_mm_dp_ps(v56, F(v62), 0xFF);
  const VI v55 = simde_mm_shuffle_epi32(v63, 0x55);
  const VI v53 = simde_mm_shuffle_epi32(I(v56), 0x0);
  const VF v50 = simde_mm_mul_ps(v56, F(v52));
  const VF v51 = simde_mm_mul_ps(F(v53), F(v55));
  // Each stvx to r1-16 is read back at once by an lfs of its first word (guest element 0 = host lane 3).
  f0.f64 = rex::ppc::SingleToDoublePure(Lane<3>(v54));
  const VF v47 = simde_mm_dp_ps(v50, F(v61), 0xFF);
  const VF v49 = simde_mm_mul_ps(v56, v51);
  f13.f64 = rex::ppc::SingleToDoublePure(Lane<3>(v47));
  const VF v48 = simde_mm_mul_ps(v50, v51);
  const VF v45 = simde_mm_dp_ps(v49, F(v60), 0xFF);
  f12.f64 = rex::ppc::SingleToDoublePure(Lane<3>(v45));
  const VF v43 = simde_mm_dp_ps(v48, F(v59), 0xFF);
  const VF v46 = simde_mm_mul_ps(v49, v51);
  f11.f64 = rex::ppc::SingleToDoublePure(Lane<3>(v43));
  const VF v42 = simde_mm_dp_ps(v46, F(v58), 0xFF);
  const VF v44 = simde_mm_mul_ps(v48, v51);
  f10.f64 = rex::ppc::SingleToDoublePure(Lane<3>(v42));
  VF v41 = simde_mm_dp_ps(v44, F(v57), 0xFF);
  // Every vector result before the mode goes off again.
  VF p56 = v56, p54 = v54, p50 = v50, p51 = v51, p47 = v47, p49 = v49, p48 = v48, p45 = v45, p43 = v43, p46 = v46,
     p42 = v42, p44 = v44;
  Pins(p56, p54, p50, p51, p47, p49, p48, p45, p43, p46, p42, p44, v41, f0.f64, f10.f64, f11.f64, f12.f64, f13.f64);
  ctx.fpscr.disableFlushModeUnconditional();
  float s7 = BitsF(Lane<3>(v41));  // lfs f7,-16(r1)
  Pins(f0.f64, f10.f64, f11.f64, f12.f64, f13.f64, s7);
  f9.f64 = REX_FADDS(f10.f64, f12.f64);
  f8.f64 = REX_FADDS(f9.f64, f0.f64);
  f7.f64 = double(s7);
  float o4 = float(f8.f64);  // stfs f8,0(r4)
  f6.f64 = REX_FADDS(f7.f64, f11.f64);
  f5.f64 = REX_FADDS(f6.f64, f13.f64);
  float o3 = float(f5.f64);  // stfs f5,0(r3)
  Pins(o3, o4, f5.f64, f6.f64, f7.f64, f8.f64, f9.f64);

  // Memory in the original's order: the stack's last vector, then r4, then r3 (later stores win if they alias).
  const uint32_t sp = (ctx.r1.u32 - 16u) & ~0xFu;
  StoreV(base, sp, I(v41));
  Store32(base, r4, FBits(o4));
  REX_CARD(r4);
  Store32(base, r3, FBits(o3));
  REX_CARD(r3);

  const int64_t r1m16 = ctx.r1.s64 + -16;
  ctx.r5.s64 = r1m16;
  ctx.r6.s64 = r1m16;
  ctx.r7.s64 = r1m16;
  ctx.r8.s64 = r1m16;
  ctx.r9.s64 = r1m16;
  ctx.r10.s64 = r1m16;
  ctx.r11.s64 = r1m16;
  ctx.f0 = f0;
  ctx.f1 = f1;
  ctx.f2 = f2;
  ctx.f3 = f3;
  ctx.f4 = f4;
  ctx.f5 = f5;
  ctx.f6 = f6;
  ctx.f7 = f7;
  ctx.f8 = f8;
  ctx.f9 = f9;
  ctx.f10 = f10;
  ctx.f11 = f11;
  ctx.f12 = f12;
  ctx.f13 = f13;
  PutV(ctx.v41, v41);
  PutV(ctx.v42, p42);
  PutV(ctx.v43, p43);
  PutV(ctx.v44, p44);
  PutV(ctx.v45, p45);
  PutV(ctx.v46, p46);
  PutV(ctx.v47, p47);
  PutV(ctx.v48, p48);
  PutV(ctx.v49, p49);
  PutV(ctx.v50, p50);
  PutV(ctx.v51, p51);
  PutV(ctx.v52, v52);
  PutV(ctx.v53, v53);
  PutV(ctx.v54, p54);
  PutV(ctx.v55, v55);
  PutV(ctx.v56, p56);
  PutV(ctx.v57, v57);
  PutV(ctx.v58, v58);
  PutV(ctx.v59, v59);
  PutV(ctx.v60, v60);
  PutV(ctx.v61, v61);
  PutV(ctx.v62, v62);
  PutV(ctx.v63, v63);
  return {FBits(o4), FBits(o3)};
}

}  // namespace sa2::hot::wwe_math

namespace sa2::hot::math_825D0618 {
inline bool Native(PPCContext& ctx, uint8_t* base) {
  if (ctx.r1.u32 & 0xFu) [[unlikely]] return false;  // lvx/stvx at r1-16 would not be r1-16
  wwe_math::SinCos(ctx, base);
  return true;
}
inline void Writes(const PPCContext& c, const uint8_t*, sa2::hot::Writes& w) {
  w.Add((c.r1.u32 - 16u) & ~0xFu, 16);
  w.Add(c.r4.u32, 4);
  w.Add(c.r3.u32, 4);
}
}  // namespace sa2::hot::math_825D0618

// ---------------------------------------------------------------------------------------------------------------------
// sub_82296630: r3 = r4 x r5 (rows; lvx128/stvx128, the low four address bits ignored). All loads come before the
// stores, so an output aliasing an input reads the same. Leaves r9-r11, v0-v13, v27-v31, v55-v63, flush mode on.
namespace sa2::hot::math_82296630 {
inline bool Native(PPCContext& ctx, uint8_t* base) {
  using namespace wwe_math;
  const uint32_t r3 = ctx.r3.u32, r4 = ctx.r4.u32, r5 = ctx.r5.u32;
  const VI v63 = LoadV(base, r5 & ~0xFu);
  VI v62 = LoadV(base, r4 & ~0xFu);
  const VI v61 = simde_mm_shuffle_epi32(v63, 0xFF);
  const VI v3a = simde_mm_shuffle_epi32(v63, 0xAA);
  const VI v4a = simde_mm_shuffle_epi32(v63, 0x55);
  const VI v60 = LoadV(base, (r5 + 16u) & ~0xFu);
  const VI v8a = simde_mm_shuffle_epi32(v63, 0x0);
  const VI v59 = LoadV(base, (r5 + 32u) & ~0xFu);
  const VI v58 = LoadV(base, (r5 + 48u) & ~0xFu);
  VI v0a = LoadV(base, (r4 + 16u) & ~0xFu);
  VI v13a = LoadV(base, (r4 + 32u) & ~0xFu);
  VI v12 = LoadV(base, (r4 + 48u) & ~0xFu);
  ctx.fpscr.enableFlushMode();
  Pins(v62, v0a, v13a, v12);  // every multiply has one of these as an operand: all of them after the switch
  const VF v2a = simde_mm_mul_ps(F(v61), F(v62));
  const VI v57 = simde_mm_shuffle_epi32(v60, 0xFF);
  const VI v56 = simde_mm_shuffle_epi32(v59, 0xFF);
  const VI v55 = simde_mm_shuffle_epi32(v58, 0xFF);
  const VI v1a = simde_mm_shuffle_epi32(v60, 0xAA);
  const VF v31 = simde_mm_mul_ps(F(v57), F(v62));
  const VI v30 = simde_mm_shuffle_epi32(v59, 0xAA);
  const VF v29 = simde_mm_mul_ps(F(v56), F(v62));
  const VI v28 = simde_mm_shuffle_epi32(v58, 0xAA);
  const VF v27 = simde_mm_mul_ps(F(v55), F(v62));
  const VI v5a = simde_mm_shuffle_epi32(v60, 0x55);
  const VI v6a = simde_mm_shuffle_epi32(v59, 0x55);
  const VI v7 = simde_mm_shuffle_epi32(v58, 0x55);
  const VI v9a = simde_mm_shuffle_epi32(v60, 0x0);
  const VI v10 = simde_mm_shuffle_epi32(v59, 0x0);
  const VF v3 = simde_mm_add_ps(simde_mm_mul_ps(F(v3a), F(v0a)), v2a);
  const VI v11 = simde_mm_shuffle_epi32(v58, 0x0);
  const VF v2 = simde_mm_add_ps(simde_mm_mul_ps(F(v1a), F(v0a)), v31);
  const VF v1 = simde_mm_add_ps(simde_mm_mul_ps(F(v30), F(v0a)), v29);
  const VF v0b = simde_mm_add_ps(simde_mm_mul_ps(F(v28), F(v0a)), v27);
  const VF v4 = simde_mm_add_ps(simde_mm_mul_ps(F(v4a), F(v13a)), v3);
  const VF v5 = simde_mm_add_ps(simde_mm_mul_ps(F(v5a), F(v13a)), v2);
  const VF v6 = simde_mm_add_ps(simde_mm_mul_ps(F(v6a), F(v13a)), v1);
  const VF v0c = simde_mm_add_ps(simde_mm_mul_ps(F(v7), F(v13a)), v0b);
  VF v8 = simde_mm_add_ps(simde_mm_mul_ps(F(v8a), F(v12)), v4);
  VF v9 = simde_mm_add_ps(simde_mm_mul_ps(F(v9a), F(v12)), v5);
  VF v13 = simde_mm_add_ps(simde_mm_mul_ps(F(v10), F(v12)), v6);
  VF v0 = simde_mm_add_ps(simde_mm_mul_ps(F(v11), F(v12)), v0c);
  Pins(v8, v9, v13, v0);
  StoreV(base, r3 & ~0xFu, I(v8));
  StoreV(base, (r3 + 16u) & ~0xFu, I(v9));
  StoreV(base, (r3 + 32u) & ~0xFu, I(v13));
  StoreV(base, (r3 + 48u) & ~0xFu, I(v0));
  ctx.r9.s64 = 16;
  ctx.r10.s64 = 32;
  ctx.r11.s64 = 48;
  PutV(ctx.v0, v0);
  PutV(ctx.v1, v1);
  PutV(ctx.v2, v2);
  PutV(ctx.v3, v3);
  PutV(ctx.v4, v4);
  PutV(ctx.v5, v5);
  PutV(ctx.v6, v6);
  PutV(ctx.v7, v7);
  PutV(ctx.v8, v8);
  PutV(ctx.v9, v9);
  PutV(ctx.v10, v10);
  PutV(ctx.v11, v11);
  PutV(ctx.v12, v12);
  PutV(ctx.v13, v13);
  PutV(ctx.v27, v27);
  PutV(ctx.v28, v28);
  PutV(ctx.v29, v29);
  PutV(ctx.v30, v30);
  PutV(ctx.v31, v31);
  PutV(ctx.v55, v55);
  PutV(ctx.v56, v56);
  PutV(ctx.v57, v57);
  PutV(ctx.v58, v58);
  PutV(ctx.v59, v59);
  PutV(ctx.v60, v60);
  PutV(ctx.v61, v61);
  PutV(ctx.v62, v62);
  PutV(ctx.v63, v63);
  return true;
}
inline void Writes(const PPCContext& c, const uint8_t*, sa2::hot::Writes& w) {
  w.Add(c.r3.u32 & ~0xFu, 64);
}
}  // namespace sa2::hot::math_82296630

// ---------------------------------------------------------------------------------------------------------------------
// sub_82C32A88 / sub_82C32BC0: out (r3) = the vector (r3 / r5) times the matrix at r4. The original saves LR at
// r1-8 and f26-f31 at r1-56 (__savefpr_26), transposes the matrix with vmrghw/vmrglw into r1-128..r1-65, reads it
// back as 16 singles, runs 4 fmuls + 12 fmadds (fused: std::fma, one rounding, then frsp), stores the four sums at
// r1-144, copies them to r3 with two ld/std pairs, and restores f26-f31 and LR from the stack. Here the 16 singles
// are the transposed vectors' lanes, the sums go to r3 from registers, f26-f31 keep their values (the restore reads
// back what the save stored), and the stack bytes are stored in their final state.
namespace sa2::hot::wwe_math {

struct Mat4Lanes {  // the 16 singles the original reads back from r1-128..r1-68, by stack offset
  VI v52, v53, v54, v55, v56, v57, v58, v59;
};
[[gnu::always_inline]] inline Mat4Lanes Transpose(VI v60, VI v61, VI v62, VI v63) {
  Mat4Lanes m;
  m.v59 = simde_mm_unpackhi_epi32(v61, v63);
  m.v58 = simde_mm_unpackhi_epi32(v60, v62);
  m.v57 = simde_mm_unpacklo_epi32(v61, v63);
  m.v56 = simde_mm_unpacklo_epi32(v60, v62);
  m.v55 = simde_mm_unpackhi_epi32(m.v58, m.v59);
  m.v54 = simde_mm_unpacklo_epi32(m.v58, m.v59);
  m.v53 = simde_mm_unpackhi_epi32(m.v56, m.v57);
  m.v52 = simde_mm_unpacklo_epi32(m.v56, m.v57);
  return m;
}
// lfs at r1+off for off in -128..-68: block (off+128)/16 holds v55, v54, v53, v52; word k of a block is host lane 3-k.
template <int Off>
[[gnu::always_inline]] inline double StackSingle(const Mat4Lanes& m) {
  constexpr int o = Off + 128, block = o / 16, lane = 3 - (o % 16) / 4;
  const VI v = block == 0 ? m.v55 : block == 1 ? m.v54 : block == 2 ? m.v53 : m.v52;
  return double(BitsF(Lane<lane>(v)));  // double(REX_LOAD_D_F32(r1, off)), flush mode off
}

// The stack bytes both functions leave (r1 % 16 == 0): r1-144 the four sums, r1-128 the transposed matrix, r1-56
// f26-f31, r1-8 the LR word; and their cards as the original marks them (the vector stores and __savefpr_26's).
[[gnu::always_inline]] inline void MatStack(PPCContext& ctx, uint8_t* base, const Mat4Lanes& m, const uint32_t* sums) {
  const uint32_t r1 = ctx.r1.u32;
  Store32(base, r1 - 8, uint32_t(ctx.lr));
  Store64(base, r1 - 56, ctx.f26.u64);
  Store64(base, r1 - 48, ctx.f27.u64);
  Store64(base, r1 - 40, ctx.f28.u64);
  Store64(base, r1 - 32, ctx.f29.u64);
  Store64(base, r1 - 24, ctx.f30.u64);
  Store64(base, r1 - 16, ctx.f31.u64);
  REX_CARD(r1 - 56);
  REX_CARD(r1 - 16);  // the six stores' pages: those of the first and the last
  StoreV(base, r1 - 128, m.v55);
  StoreV(base, r1 - 112, m.v54);
  StoreV(base, r1 - 96, m.v53);
  StoreV(base, r1 - 80, m.v52);
  StoreWords(base, r1 - 144, sums, 4);
}
[[gnu::always_inline]] inline bool MatDeclines(const PPCContext& ctx, uint32_t vec) {
  const uint32_t r1 = ctx.r1.u32;
  if (r1 & 0xFu) return true;
  return Overlap(vec, 16, r1 - 144, 144) || Overlap(ctx.r4.u32 & ~0xFu, 64, r1 - 144, 144) ||
         Overlap(ctx.r3.u32, 16, r1 - 144, 144);
}
// The registers the two leave alike: r4-r9 the stack addresses and 48, r10/r11 the two doublewords copied, r12 and LR
// the LR word, v52-v63.
[[gnu::always_inline]] inline void MatRegs(PPCContext& ctx, const Mat4Lanes& m, VI v60, VI v61, VI v62, VI v63,
                                           uint64_t d0, uint64_t d8) {
  const int64_t r1 = ctx.r1.s64;
  ctx.r4.s64 = r1 + -144;
  ctx.r5.s64 = r1 + -80;
  ctx.r6.s64 = r1 + -96;
  ctx.r7.s64 = r1 + -112;
  ctx.r8.s64 = r1 + -128;
  ctx.r9.s64 = 48;
  ctx.r10.u64 = d8;
  ctx.r11.u64 = d0;
  ctx.r12.u64 = uint32_t(ctx.lr);  // lwz r12,-8(r1) of the word stored from LR
  ctx.lr = ctx.r12.u64;
  PutV(ctx.v52, m.v52);
  PutV(ctx.v53, m.v53);
  PutV(ctx.v54, m.v54);
  PutV(ctx.v55, m.v55);
  PutV(ctx.v56, m.v56);
  PutV(ctx.v57, m.v57);
  PutV(ctx.v58, m.v58);
  PutV(ctx.v59, m.v59);
  PutV(ctx.v60, v60);
  PutV(ctx.v61, v61);
  PutV(ctx.v62, v62);
  PutV(ctx.v63, v63);
}

}  // namespace sa2::hot::wwe_math

namespace sa2::hot::math_82C32A88 {
inline bool Native(PPCContext& ctx, uint8_t* base) {
  using namespace wwe_math;
  const uint32_t r3 = ctx.r3.u32, r4 = ctx.r4.u32;
  if (MatDeclines(ctx, r3)) [[unlikely]] return false;
  VI v63 = LoadV(base, r4 & ~0xFu);
  ctx.fpscr.disableFlushMode();
  float in12 = REX_LOAD_D_F32(r3, 12), in8 = REX_LOAD_D_F32(r3, 8), in4 = REX_LOAD_D_F32(r3, 4),
        in0 = REX_LOAD_D_F32(r3, 0);
  VI v62 = LoadV(base, (r4 + 16u) & ~0xFu);
  VI v61 = LoadV(base, (r4 + 32u) & ~0xFu);
  VI v60 = LoadV(base, (r4 + 48u) & ~0xFu);
  Pins(in12, in8, in4, in0, v60, v61, v62, v63);  // every conversion and product after the switch
  const Mat4Lanes m = Transpose(v60, v61, v62, v63);
  PPCRegister f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, f13;
  f12.f64 = double(in12);
  f13.f64 = double(in8);
  f0.f64 = double(in4);
  f11.f64 = double(in0);
  double f26 = StackSingle<-100>(m);
  f10.f64 = StackSingle<-84>(m);
  f9.f64 = StackSingle<-76>(m);
  f7.f64 = StackSingle<-116>(m);
  f6.f64 = StackSingle<-112>(m);
  f5.f64 = StackSingle<-96>(m);
  f4.f64 = StackSingle<-80>(m);
  f2.f64 = StackSingle<-104>(m);
  f1.f64 = StackSingle<-88>(m);
  f3.f64 = StackSingle<-124>(m);
  const double f31 = StackSingle<-68>(m);
  const double f30 = StackSingle<-128>(m);
  const double f29 = StackSingle<-108>(m);
  const double f28 = StackSingle<-92>(m);
  const double f27 = StackSingle<-72>(m);
  f8.f64 = StackSingle<-120>(m);
  f8.f64 = REX_FMULS(f13.f64, f8.f64);
  f26 = REX_FMULS(f12.f64, f26);
  f10.f64 = REX_FMULS(f12.f64, f10.f64);
  f9.f64 = REX_FMULS(f0.f64, f9.f64);
  f8.f64 = double(float(std::fma(f12.f64, f7.f64, f8.f64)));
  f6.f64 = double(float(std::fma(f11.f64, f6.f64, f26)));
  f7.f64 = double(float(std::fma(f11.f64, f5.f64, f10.f64)));
  f5.f64 = double(float(std::fma(f11.f64, f4.f64, f9.f64)));
  f3.f64 = double(float(std::fma(f0.f64, f3.f64, f8.f64)));
  f4.f64 = double(float(std::fma(f13.f64, f2.f64, f6.f64)));
  f2.f64 = double(float(std::fma(f13.f64, f1.f64, f7.f64)));
  f1.f64 = double(float(std::fma(f12.f64, f31, f5.f64)));
  f11.f64 = double(float(std::fma(f11.f64, f30, f3.f64)));
  f12.f64 = double(float(std::fma(f0.f64, f29, f4.f64)));
  f10.f64 = double(float(std::fma(f0.f64, f28, f2.f64)));
  f9.f64 = double(float(std::fma(f13.f64, f27, f1.f64)));
  const uint32_t sums[4] = {FBits(float(f11.f64)), FBits(float(f12.f64)), FBits(float(f10.f64)),
                            FBits(float(f9.f64))};
  const uint64_t d0 = (uint64_t(sums[0]) << 32) | sums[1], d8 = (uint64_t(sums[2]) << 32) | sums[3];
  MatStack(ctx, base, m, sums);
  Store64(base, r3 + 0, d0);
  REX_CARD(r3 + 0);
  Store64(base, r3 + 8, d8);
  REX_CARD(r3 + 8);
  MatRegs(ctx, m, v60, v61, v62, v63, d0, d8);
  ctx.f0 = f0;
  ctx.f1 = f1;
  ctx.f2 = f2;
  ctx.f3 = f3;
  ctx.f4 = f4;
  ctx.f5 = f5;
  ctx.f6 = f6;
  ctx.f7 = f7;
  ctx.f8 = f8;
  ctx.f9 = f9;
  ctx.f10 = f10;
  ctx.f11 = f11;
  ctx.f12 = f12;
  ctx.f13 = f13;
  return true;
}
inline void Writes(const PPCContext& c, const uint8_t*, sa2::hot::Writes& w) {
  w.Add(c.r1.u32 - 144, 140);  // r1-144 .. r1-5
  w.Add(c.r3.u32, 16);
  w.Read(c.r4.u32 & ~0xFu, 64);  // the matrix: other threads rewrite it (console83 DIFFERENCE, guard race)
}
}  // namespace sa2::hot::math_82C32A88

namespace sa2::hot::math_82C32BC0 {
inline bool Native(PPCContext& ctx, uint8_t* base) {
  using namespace wwe_math;
  const uint32_t r3 = ctx.r3.u32, r4 = ctx.r4.u32, r5 = ctx.r5.u32;
  if (MatDeclines(ctx, r5)) [[unlikely]] return false;
  VI v63 = LoadV(base, r4 & ~0xFu);
  ctx.fpscr.disableFlushMode();
  float in8 = REX_LOAD_D_F32(r5, 8), in12 = REX_LOAD_D_F32(r5, 12), in0 = REX_LOAD_D_F32(r5, 0),
        in4 = REX_LOAD_D_F32(r5, 4);
  VI v62 = LoadV(base, (r4 + 16u) & ~0xFu);
  VI v61 = LoadV(base, (r4 + 32u) & ~0xFu);
  VI v60 = LoadV(base, (r4 + 48u) & ~0xFu);
  Pins(in8, in12, in0, in4, v60, v61, v62, v63);
  const Mat4Lanes m = Transpose(v60, v61, v62, v63);
  PPCRegister f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, f13;
  f0.f64 = double(in8);
  f13.f64 = double(in12);
  f12.f64 = double(in0);
  f11.f64 = double(in4);
  double f26 = StackSingle<-100>(m);
  f10.f64 = StackSingle<-84>(m);
  f9.f64 = StackSingle<-72>(m);
  f7.f64 = StackSingle<-116>(m);
  f6.f64 = StackSingle<-112>(m);
  f5.f64 = StackSingle<-96>(m);
  f4.f64 = StackSingle<-80>(m);
  f2.f64 = StackSingle<-104>(m);
  f1.f64 = StackSingle<-88>(m);
  f3.f64 = StackSingle<-124>(m);
  const double f31 = StackSingle<-76>(m);
  const double f29 = StackSingle<-108>(m);
  const double f30 = StackSingle<-128>(m);
  const double f28 = StackSingle<-92>(m);
  const double f27 = StackSingle<-68>(m);
  f8.f64 = StackSingle<-120>(m);
  f8.f64 = REX_FMULS(f0.f64, f8.f64);
  f26 = REX_FMULS(f13.f64, f26);
  f10.f64 = REX_FMULS(f13.f64, f10.f64);
  f9.f64 = REX_FMULS(f0.f64, f9.f64);
  f8.f64 = double(float(std::fma(f13.f64, f7.f64, f8.f64)));
  f6.f64 = double(float(std::fma(f12.f64, f6.f64, f26)));
  f7.f64 = double(float(std::fma(f12.f64, f5.f64, f10.f64)));
  f5.f64 = double(float(std::fma(f12.f64, f4.f64, f9.f64)));
  f3.f64 = double(float(std::fma(f11.f64, f3.f64, f8.f64)));
  f4.f64 = double(float(std::fma(f0.f64, f2.f64, f6.f64)));
  f2.f64 = double(float(std::fma(f0.f64, f1.f64, f7.f64)));
  f1.f64 = double(float(std::fma(f11.f64, f31, f5.f64)));
  f12.f64 = double(float(std::fma(f12.f64, f30, f3.f64)));
  f0.f64 = double(float(std::fma(f11.f64, f29, f4.f64)));
  f11.f64 = double(float(std::fma(f11.f64, f28, f2.f64)));
  f10.f64 = double(float(std::fma(f13.f64, f27, f1.f64)));
  const uint32_t sums[4] = {FBits(float(f12.f64)), FBits(float(f0.f64)), FBits(float(f11.f64)),
                            FBits(float(f10.f64))};
  const uint64_t d0 = (uint64_t(sums[0]) << 32) | sums[1], d8 = (uint64_t(sums[2]) << 32) | sums[3];
  MatStack(ctx, base, m, sums);
  Store64(base, r3 + 0, d0);
  REX_CARD(r3 + 0);
  Store64(base, r3 + 8, d8);
  REX_CARD(r3 + 8);
  MatRegs(ctx, m, v60, v61, v62, v63, d0, d8);
  ctx.f0 = f0;
  ctx.f1 = f1;
  ctx.f2 = f2;
  ctx.f3 = f3;
  ctx.f4 = f4;
  ctx.f5 = f5;
  ctx.f6 = f6;
  ctx.f7 = f7;
  ctx.f8 = f8;
  ctx.f9 = f9;
  ctx.f10 = f10;
  ctx.f11 = f11;
  ctx.f12 = f12;
  ctx.f13 = f13;
  return true;
}
inline void Writes(const PPCContext& c, const uint8_t*, sa2::hot::Writes& w) {
  w.Add(c.r1.u32 - 144, 140);
  w.Add(c.r3.u32, 16);
  w.Read(c.r4.u32 & ~0xFu, 64);  // the matrix
  w.Read(c.r5.u32, 16);          // the vector
}
}  // namespace sa2::hot::math_82C32BC0

// ---------------------------------------------------------------------------------------------------------------------
// sub_82C32DE0 (about Y) / sub_82C32EC8 (about Z): r3 = a rotation matrix for the angle f1. The original pushes a
// 112-byte frame (LR word at r1-8, r31 at r1-16, back chain at r1-112), wraps the angle into [-pi, pi], calls
// sub_825D0618 with r3/r4 = frame+80/+84, then stores the 16 words (zeros, ones, the two results and the negated
// one) and pops the frame. Here the sincos is the native above, inline, on the frame's stack pointer; it leaves the
// registers the nested call leaves, and this function's own epilogue then sets r10-r12, r31, r1, f0, f12, f13, LR.
namespace sa2::hot::wwe_math {

template <bool kAboutZ>
[[gnu::always_inline]] inline bool Rotation(PPCContext& ctx, uint8_t* base) {
  const uint32_t r1 = ctx.r1.u32, r3 = ctx.r3.u32;
  if ((r1 & 0xFu) || Overlap(r3, 64, r1 - 128, 128)) [[unlikely]] return false;
  const uint64_t lr0 = ctx.lr, r31_0 = ctx.r31.u64;
  PPCRegister frame = ctx.r1;
  frame.u32 = r1 - 112u;  // ea = -112 + r1; r1.u32 = ea (the upper word kept)
  Store32(base, r1 - 8, uint32_t(lr0));
  Store64(base, r1 - 16, r31_0);
  REX_CHAIN_STORE(REX_STORE_U32(r1 - 112u, r1));

  // The angle into [-pi, pi], exactly the original's branches and roundings.
  PPCCRRegister cr6{};
  PPCRegister temp{}, f0, f1 = ctx.f1, f13;
  ctx.fpscr.disableFlushMode();
  Pin(f1.f64);
  temp.u32 = REX_RO_U32(0x82118560, 0x40490FDB);
  f0.f64 = double(temp.f32);
  cr6.compare(f1.f64, f0.f64);
  if (cr6.gt) {
    temp.u32 = REX_RO_U32(0x82000A98, 0x40C90FDB);
    f0.f64 = double(temp.f32);
    f1.f64 = double(float(f1.f64 - f0.f64));
    temp.u32 = REX_RO_U32(0x82000A94, 0xC0490FDB);
    f0.f64 = double(temp.f32);
    cr6.compare(f1.f64, f0.f64);
    if (cr6.lt) f1.f64 = f0.f64;
  } else {
    REX_FLUSH_KNOWN_OFF();
    temp.u32 = REX_RO_U32(0x82000A94, 0xC0490FDB);
    f13.f64 = double(temp.f32);
    cr6.compare(f1.f64, f13.f64);
    if (cr6.lt) {
      temp.u32 = REX_RO_U32(0x82000A98, 0x40C90FDB);
      f13.f64 = double(temp.f32);
      f1.f64 = double(float(f1.f64 + f13.f64));
      cr6.compare(f1.f64, f0.f64);
      if (cr6.gt) f1.f64 = f0.f64;
    }
  }
  // bl sub_825D0618 on the frame: r3 = frame+80, r4 = frame+84. It overwrites f0-f13 and r5-r11.
  ctx.r1 = frame;
  ctx.r3.s64 = frame.s64 + 80;
  ctx.r4.s64 = frame.s64 + 84;
  ctx.f1 = f1;
  const SinCosOut sc = SinCos(ctx, base);

  // The matrix. fb0/fb13 are the constants 0.0 and 1.0 (REX_RO_CFG), then the two results read back from the frame.
  const uint32_t zero = rex::ppc::QuietSingleBits(REX_RO_CFG_U32(0x8218B8CC, 0x0u, REX_LOAD_U32(0x8218B8CCu)));
  const uint32_t one = rex::ppc::QuietSingleBits(REX_RO_CFG_U32(0x8218B8C0, 0x3F800000u, REX_LOAD_U32(0x8218B8C0u)));
  const uint32_t fb0 = sc.at_r3, fb13 = sc.at_r4;  // lfs f0,80(r1) / lfs f13,84(r1)
  PPCRegister g0, g12, g13;
  g0.f64 = rex::ppc::SingleToDoublePure(fb0);
  g13.f64 = rex::ppc::SingleToDoublePure(fb13);
  REX_FNEG(g12, g0);
  REX_FLUSH_KNOWN_OFF();
  const uint32_t neg = FBits(float(g12.f64));  // stfs f12
  const uint32_t c = rex::ppc::QuietSingleBits(fb13), s = rex::ppc::QuietSingleBits(fb0);
  uint32_t mat[16];
  if constexpr (!kAboutZ) {  // sub_82C32DE0
    const uint32_t m[16] = {c, zero, neg, zero, zero, one, zero, zero, s, zero, c, zero, zero, zero, zero, one};
    std::memcpy(mat, m, sizeof(m));
  } else {  // sub_82C32EC8
    const uint32_t m[16] = {c, s, zero, zero, neg, c, zero, zero, zero, zero, one, zero, zero, zero, zero, one};
    std::memcpy(mat, m, sizeof(m));
  }
  StoreWords(base, r3, mat, 16);
  REX_CARD(r3);
  REX_CARD(r3 + 60);  // the sixteen stfs' pages: those of the first and the last word

  // Epilogue: addi r1,r1,112; lwz r12,-8(r1); mtlr r12; ld r31,-16(r1). r10/r11 the constants' page.
  ctx.r1.s64 = ctx.r1.s64 + 112;
  ctx.r12.u64 = uint32_t(lr0);
  ctx.lr = ctx.r12.u64;
  ctx.r31.u64 = r31_0;
  ctx.r10.s64 = -2112290816;
  ctx.r11.s64 = -2112290816;
  ctx.f0 = g0;
  ctx.f12 = g12;
  ctx.f13 = g13;
  return true;
}
inline void RotationWrites(const PPCContext& c, sa2::hot::Writes& w) {
  w.Add(c.r1.u32 - 128, 128);  // the frame, the nested call's 16 bytes below it, the LR word and r31
  w.Add(c.r3.u32, 64);
}

}  // namespace sa2::hot::wwe_math

namespace sa2::hot::math_82C32DE0 {
inline bool Native(PPCContext& ctx, uint8_t* base) { return wwe_math::Rotation<false>(ctx, base); }
inline void Writes(const PPCContext& c, const uint8_t*, sa2::hot::Writes& w) { wwe_math::RotationWrites(c, w); }
}  // namespace sa2::hot::math_82C32DE0

namespace sa2::hot::math_82C32EC8 {
inline bool Native(PPCContext& ctx, uint8_t* base) { return wwe_math::Rotation<true>(ctx, base); }
inline void Writes(const PPCContext& c, const uint8_t*, sa2::hot::Writes& w) { wwe_math::RotationWrites(c, w); }
}  // namespace sa2::hot::math_82C32EC8
