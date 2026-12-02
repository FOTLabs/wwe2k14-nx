// wwe2k14 (2026-11-13): the Direct3D thread's command-list player, native (design study C, item D1, phase 1).
//
// The game's Direct3D thread replays the command lists the main and job threads recorded (wwe2k14_native_cmdwrite.cpp
// has the format): sub_82BB5CC0 calls the playback loop sub_82BB5BE8, which walks the recorder's segments and calls
// the interpreter sub_82BB53D0 once a command; the interpreter range-checks the opcode, jumps through a 105-way table
// and calls one small handler, which looks the device up (sub_82BA71A0) and calls the Direct3D function that does the
// work. Profile console76: loop + interpreter 22.8 % of the Direct3D thread, the handler wrappers 12.3 %.
//
// Here, one override of sub_82BB5BE8 (this file's REX_HOOK_RAW; tools/localize_native.py then leaves its bulk copy
// out): the loop's own loads and stores in the generated order (its registers as locals, written back exactly as the
// localized copy does), a prefetch of the command stream ahead of the cursor, and for the enabled opcodes the
// interpreter's case and the handler transcribed in place, ending in a call of the SAME callee with the SAME
// registers and the same stack image the original produces:
//   35  sub_82C1A2A8: sub_82CB0658 (PS constants) then sub_82CB0730 (VS constants), through their SA2_HOT_HOOK natives
//   21  sub_82BB2348: sub_82CB0658                                  28  sub_82BB1868: sub_82CB0730
//   27  sub_82BB22F8: __imp__sub_82CB0808 (bool constants, as the handler calls it)
//   14  sub_82BB4180: __imp__sub_82CAB3C8 (vertex-fetch slot, as the handler calls it)
//   15  sub_82BB41E8: sub_82CB19E0 (Renut's DrawIndexedVertices hook)       3  sub_82BB4130: the device's setter table
// Every other opcode, and every disabled or failed one, calls sub_82BB53D0 exactly as the loop did (the census hook,
// so [cmdcensus] and the stage profile are unchanged); the player calls the census and stageprof::OnCommand itself
// for the commands it runs, once each, as that hook does.
//
// Exactness (what is reproduced): every guest memory write (the callees are the same functions with the same inputs;
// the loop's stores of [obj+44] with their store cards and of the cursor at [r1+80]; the stack words of the skipped
// frames: the interpreter's saved LR/r30/r31 and back chain, the handler's saved LR/r30/r31 (or r28-r31 for 35) and
// back chain, so even stale stack data below the loop is the same: SA2_GEN_BACK_CHAIN_ELIDE and NV_SAVES_ELIDE are
// off because a game read such data once); the registers at each callee's entry: r0 (the jump-table word), r1, r3-r12,
// r28-r31, LR (the return addresses the original sets); the registers at the loop's exit (r1, r3-r12, r29-r31, LR,
// as the localized copy writes them back). Not reproduced: nothing guest-visible that the original's code (rather
// than its callees) writes. CR/XER/CTR are locals in this codegen (REX_CONFIG_*_AS_LOCAL), as they are in the original.
//
// The hex literals below are return addresses inside functions, never function starts of the bulk list: the bulk
// tool counts any 82xxxxxx in app sources as "hooked" and would drop that copy (so the handlers' code checks name
// their addresses as G(high, low)).
//
// Verify (wwe2k14_native_cmdplay_verify = N > 0: one command in N of each dual-run opcode; and always the first 256
// of each): the native transcription runs on a copy of the registers; the written ranges (computed from the state
// before the command: the stack window [Li-1024, Li+128) of the loop's frame Li, plus the callee's write set: the
// constant block and dirty mask for 21/28/35, the bool words and [dev+32] for 27, the slot words, [dev+16/24],
// [dev+13928 path excluded] for 14) are saved, rolled back, the original __imp__sub_82BB53D0 runs for real on the real
// context, and the ranges' bytes and r0-r31 + LR are compared (r4-r11 not for 21/28/35: the constant hooks' guard may
// run the original upload in one run and the native in the other, which differ in that scratch only). A difference
// logs "[cmdplay] DIFFERENCE" and that opcode falls back for the rest of the run. 15 and 3 (off in code:
// wwe2k14_native_cmdplay_op15 / _op3) are dual-run without calling their callee twice: 15's native side skips the
// Renut draw shim (which leaves ctx alone, so every register and the window compare; not checkable with Direct3D's own
// draw), and 3's setter slot in the dispatch table points at a capture stub for the two runs, whose entry states
// (r0-r31, LR, the window) are compared, then r1/r2/r12-r31/LR after the command; the setter runs once.
#include "cpu/sa2_hot_prelude.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>

#include "cpu/hot/n_d3d_constants.h"
#include "cpu/sa2_enhancements.h"
#include "renut_engine/gpu/banjo_renut_select.h"
#include "wwe2k14_stage_prof.h"

REXCVAR_DEFINE_BOOL(wwe2k14_native_cmdplay, false, "WWE2K14",
                    "The Direct3D thread's command-list player (sub_82BB5BE8) as native code: the hot opcodes run "
                    "without the interpreter and handler wrappers, the command stream is prefetched");
REXCVAR_DEFINE_STRING(wwe2k14_native_cmdplay_ops, "35,21,28,27,14", "WWE2K14",
                      "Opcodes the native player runs itself (comma-separated; of 35,21,28,27,14,15,3); the others "
                      "go through the game's interpreter. 15 and 3 also have their own switches below");
REXCVAR_DEFINE_BOOL(wwe2k14_native_cmdplay_op15, false, "WWE2K14",
                    "Native player: play opcode 15 (DrawIndexedVertices, sub_82BB41E8) natively too (as if listed in "
                    "wwe2k14_native_cmdplay_ops); dual-run checked like the others");
REXCVAR_DEFINE_BOOL(wwe2k14_native_cmdplay_op3, false, "WWE2K14",
                    "Native player: play opcode 3 (the device's setter table, sub_82BB4130) natively too (as if "
                    "listed in wwe2k14_native_cmdplay_ops); dual-run checked like the others");
REXCVAR_DEFINE_INT32(wwe2k14_native_cmdplay_verify, 0, "WWE2K14",
                     "Diagnostics: dual-run one natively played command in this many (per opcode) against the "
                     "original interpreter and compare memory and registers (0: only the first 256 of each)");
REXCVAR_DEFINE_INT32(wwe2k14_native_cmdplay_prefetch, 256, "WWE2K14",
                     "Native player: prefetch the command stream this many bytes ahead of the cursor (0 off)");
REXCVAR_DEFINE_BOOL(wwe2k14_cmdplay_ab, false, "WWE2K14",
                    "Diagnostics: the native player and the recompiled loop in turn, 600 frames each (recompiled in "
                    "even windows)");

extern std::atomic<uint64_t> g_sa2_game_frames;

namespace wwe2k14::cmdcensus {
bool Active();
void Note(uint8_t* base, uint32_t addr);
}  // namespace wwe2k14::cmdcensus

REX_EXTERN(__imp__sub_82BB5BE8);
REX_EXTERN(__imp__sub_82BB53D0);
REX_EXTERN(sub_82BB53D0);
REX_EXTERN(sub_82CB0658);
REX_EXTERN(sub_82CB0730);
REX_EXTERN(sub_82CB19E0);
REX_EXTERN(__imp__sub_82CB0808);
REX_EXTERN(__imp__sub_82CAB3C8);

namespace wwe2k14::cmdplay {
namespace {

using sa2::hot::Raw;

constexpr uint32_t G(uint32_t hi, uint32_t lo) { return hi << 16 | lo; }

inline uint32_t L32(uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, Raw(base, a), 4);
  return __builtin_bswap32(v);
}
inline uint64_t L64(uint8_t* base, uint32_t a) {
  uint64_t v;
  std::memcpy(&v, Raw(base, a), 8);
  return __builtin_bswap64(v);
}
inline void S32(uint8_t* base, uint32_t a, uint32_t v) {  // stack store: no card (tools/store_cards.py)
  v = __builtin_bswap32(v);
  std::memcpy(Raw(base, a), &v, 4);
}
inline void S64(uint8_t* base, uint32_t a, uint64_t v) {
  v = __builtin_bswap64(v);
  std::memcpy(Raw(base, a), &v, 8);
}
inline void S32C(uint8_t* base, uint32_t a, uint32_t v) {  // REX_STORE_D_U32_C
  S32(base, a, v);
#if !defined(REX_STORE_CARDS_OFF)
  base[a >> 12] = 0;
#endif
}
inline void Chain(uint8_t* base, uint32_t ea, uint32_t r1) {  // REX_CHAIN_STORE(stwu's back chain)
#if defined(REX_BACK_CHAIN_ELIDE)
  (void)base, (void)ea, (void)r1;
#else
  S32(base, ea, r1);
#endif
}
constexpr uint64_t kTopBit = 0x8000000000000000ull;  // rotlwi/rldicr of 1 by 63

// ---------------------------------------------------------------------------------------------------------------------
// The transcriptions. Entry state (all ops): ctx as the loop leaves it at its call of the interpreter (r1 = the loop's
// frame Li, r3 = the recorder object, r4 = Li + 80 (the cursor word), r5-r11/r29-r31 the loop's, LR = 0x82BB5C88).

// sub_82BB53D0 up to its case's call (prologue, opcode load, table word), then the case's 'lwz r3,0(r31)' and LR.
inline void InterpEnter(PPCContext& ctx, uint8_t* base, uint32_t ret) {
  ctx.r12.u64 = ctx.lr;
  S32(base, ctx.r1.u32 - 8, ctx.r12.u32);
  S64(base, ctx.r1.u32 - 24, ctx.r30.u64);
  S64(base, ctx.r1.u32 - 16, ctx.r31.u64);
  const uint32_t ea = ctx.r1.u32 - 112;
  Chain(base, ea, ctx.r1.u32);
  ctx.r1.u32 = ea;
  ctx.r11.u64 = L32(base, ctx.r4.u32);
  ctx.r30.u64 = ctx.r3.u64;
  ctx.r31.u64 = ctx.r4.u64;
  ctx.r11.u64 = L32(base, ctx.r11.u32);
  ctx.r12.s64 = -2101673984;
  ctx.r0.u64 = uint32_t(ctx.r11.u32 << 2);
  ctx.r12.s64 = ctx.r12.s64 + 21524;
  ctx.r0.u64 = L32(base, ctx.r12.u32 + ctx.r0.u32);
  ctx.r3.u64 = L32(base, ctx.r31.u32);
  ctx.lr = ret;
}
// The interpreter's common return (loc_82BB5BD0).
inline void InterpLeave(PPCContext& ctx, uint8_t* base) {
  ctx.r1.s64 = ctx.r1.s64 + 112;
  ctx.r12.u64 = L32(base, ctx.r1.u32 - 8);
  ctx.lr = ctx.r12.u64;
  ctx.r30.u64 = L64(base, ctx.r1.u32 - 24);
  ctx.r31.u64 = L64(base, ctx.r1.u32 - 16);
}
// sub_82BA71A0 (the device: [[r13]+1032], else [r3+132]); a leaf without stack.
inline void DeviceOf(PPCContext& ctx, uint8_t* base) {
  ctx.r11.u64 = L32(base, ctx.r13.u32);
  ctx.r10.s64 = 1032;
  ctx.r11.u64 = L32(base, ctx.r10.u32 + ctx.r11.u32);
  if (ctx.r11.u32 != 0) {
    ctx.r3.u64 = ctx.r11.u64;
    return;
  }
  ctx.r3.u64 = L32(base, ctx.r3.u32 + 132);
}
// The handlers' common start: r11 = 0x83930000 (lis), the device pointer [0x83929A68] into r3, the lookup.
inline void LookUp(PPCContext& ctx, uint8_t* base, uint32_t lr) {
  ctx.r3.u64 = L32(base, ctx.r11.u32 - 26008);
  ctx.lr = lr;
  DeviceOf(ctx, base);
}
// Frames of 112 (stw lr / std r30 / std r31) and 96 (stw lr / std r31) bytes.
inline void Frame112(PPCContext& ctx, uint8_t* base) {
  ctx.r12.u64 = ctx.lr;
  S32(base, ctx.r1.u32 - 8, ctx.r12.u32);
  S64(base, ctx.r1.u32 - 24, ctx.r30.u64);
  S64(base, ctx.r1.u32 - 16, ctx.r31.u64);
  const uint32_t ea = ctx.r1.u32 - 112;
  Chain(base, ea, ctx.r1.u32);
  ctx.r1.u32 = ea;
}
inline void Leave112(PPCContext& ctx, uint8_t* base) {
  ctx.r1.s64 = ctx.r1.s64 + 112;
  ctx.r12.u64 = L32(base, ctx.r1.u32 - 8);
  ctx.lr = ctx.r12.u64;
  ctx.r30.u64 = L64(base, ctx.r1.u32 - 24);
  ctx.r31.u64 = L64(base, ctx.r1.u32 - 16);
}
inline void Frame96(PPCContext& ctx, uint8_t* base) {
  ctx.r12.u64 = ctx.lr;
  S32(base, ctx.r1.u32 - 8, ctx.r12.u32);
  S64(base, ctx.r1.u32 - 16, ctx.r31.u64);
  const uint32_t ea = ctx.r1.u32 - 96;
  Chain(base, ea, ctx.r1.u32);
  ctx.r1.u32 = ea;
}
inline void Leave96(PPCContext& ctx, uint8_t* base) {
  ctx.r1.s64 = ctx.r1.s64 + 96;
  ctx.r12.u64 = L32(base, ctx.r1.u32 - 8);
  ctx.lr = ctx.r12.u64;
  ctx.r31.u64 = L64(base, ctx.r1.u32 - 16);
}
// The constant handlers' dirty-bit mask (srad of the top bit, then srd by start/4).
inline uint64_t SraTop(uint64_t top, uint64_t amount) {
  uint64_t t = amount & 0x7F;
  if (t > 0x3F) t = 0x3F;
  return uint64_t(int64_t(top) >> t);
}
inline uint64_t Srd(uint64_t v, PPCRegister by) { return by.u8 & 0x40 ? 0 : (v >> (by.u8 & 0x7F)); }

// 21 (sub_82BB2348 -> sub_82CB0658) and 28 (sub_82BB1868 -> sub_82CB0730): one shape.
template <bool kVs>
void OpConst(PPCContext& ctx, uint8_t* base) {
  InterpEnter(ctx, base, kVs ? 0x82BB57D4u : 0x82BB5780u);
  Frame112(ctx, base);
  ctx.r11.s64 = -2087518208;
  ctx.r31.u64 = ctx.r3.u64;
  ctx.r30.s64 = ctx.r3.s64 + 16;
  LookUp(ctx, base, kVs ? 0x82BB1890u : 0x82BB2370u);
  ctx.r4.u64 = L32(base, ctx.r31.u32 + 16);
  ctx.r10.s64 = 1;
  ctx.r6.u64 = L32(base, ctx.r31.u32 + 20);
  ctx.r5.s64 = ctx.r30.s64 + 16;
  ctx.r9.u64 = ctx.r4.u32 >> 2;
  ctx.r11.u64 = ctx.r4.u64 + ctx.r6.u64;
  ctx.r8.u64 = kTopBit;
  ctx.r7.s64 = ctx.r11.s64 + -1;
  ctx.r11.u64 = ctx.r7.u32 >> 2;
  ctx.r10.u64 = ctx.r11.u64 - ctx.r9.u64;
  ctx.r7.u64 = ctx.r10.u64 & 0xFFFFFFFFull;
  ctx.r11.u64 = SraTop(ctx.r8.u64, ctx.r7.u64);
  ctx.r7.u64 = Srd(ctx.r11.u64, ctx.r9);
  if constexpr (kVs) {
    ctx.lr = 0x82BB18C8u;
    sub_82CB0730(ctx, base);
  } else {
    ctx.lr = 0x82BB23A8u;
    sub_82CB0658(ctx, base);
  }
  Leave112(ctx, base);
  InterpLeave(ctx, base);
}

// 35 (sub_82C1A2A8): both uploads, its frame by __savegprlr_28 / __restgprlr_28.
void Op35(PPCContext& ctx, uint8_t* base) {
  InterpEnter(ctx, base, 0x82BB5828u);
  ctx.r12.u64 = ctx.lr;
  ctx.lr = 0x82C1A2B0u;
  S64(base, ctx.r1.u32 - 40, ctx.r28.u64);
  S64(base, ctx.r1.u32 - 32, ctx.r29.u64);
  S64(base, ctx.r1.u32 - 24, ctx.r30.u64);
  S64(base, ctx.r1.u32 - 16, ctx.r31.u64);
  S32(base, ctx.r1.u32 - 8, ctx.r12.u32);
  const uint32_t ea = ctx.r1.u32 - 128;
  Chain(base, ea, ctx.r1.u32);
  ctx.r1.u32 = ea;
  ctx.r11.s64 = -2087518208;
  ctx.r31.s64 = ctx.r3.s64 + 16;
  LookUp(ctx, base, 0x82C1A2C4u);
  ctx.r4.u64 = L32(base, ctx.r31.u32);
  ctx.r10.s64 = 1;
  ctx.r6.u64 = L32(base, ctx.r31.u32 + 4);
  ctx.r29.s64 = ctx.r31.s64 + 16;
  ctx.r9.u64 = ctx.r4.u32 >> 2;
  ctx.r11.u64 = ctx.r4.u64 + ctx.r6.u64;
  ctx.r30.u64 = kTopBit;
  ctx.r8.s64 = ctx.r11.s64 + -1;
  ctx.r28.u64 = ctx.r3.u64;
  ctx.r7.u64 = ctx.r8.u32 >> 2;
  ctx.r5.u64 = ctx.r7.u64 - ctx.r9.u64;
  ctx.r11.u64 = ctx.r5.u64 & 0xFFFFFFFFull;
  ctx.r5.u64 = ctx.r29.u64;
  ctx.r10.u64 = SraTop(ctx.r30.u64, ctx.r11.u64);
  ctx.r7.u64 = Srd(ctx.r10.u64, ctx.r9);
  ctx.r11.s64 = ctx.r31.s64 + 4;
  ctx.lr = 0x82C1A308u;
  sub_82CB0658(ctx, base);
  ctx.r4.u64 = L32(base, ctx.r31.u32);
  ctx.r5.u64 = ctx.r29.u64;
  ctx.r6.u64 = L32(base, ctx.r31.u32 + 4);
  ctx.r3.u64 = ctx.r28.u64;
  ctx.r9.u64 = ctx.r4.u32 >> 2;
  ctx.r11.u64 = ctx.r4.u64 + ctx.r6.u64;
  ctx.r8.s64 = ctx.r11.s64 + -1;
  ctx.r7.u64 = ctx.r8.u32 >> 2;
  ctx.r11.u64 = ctx.r7.u64 - ctx.r9.u64;
  ctx.r10.u64 = ctx.r11.u64 & 0xFFFFFFFFull;
  ctx.r8.u64 = SraTop(ctx.r30.u64, ctx.r10.u64);
  ctx.r7.u64 = Srd(ctx.r8.u64, ctx.r9);
  ctx.lr = 0x82C1A33Cu;
  sub_82CB0730(ctx, base);
  ctx.r1.s64 = ctx.r1.s64 + 128;
  ctx.r28.u64 = L64(base, ctx.r1.u32 - 40);
  ctx.r29.u64 = L64(base, ctx.r1.u32 - 32);
  ctx.r30.u64 = L64(base, ctx.r1.u32 - 24);
  ctx.r31.u64 = L64(base, ctx.r1.u32 - 16);
  ctx.r12.u64 = L32(base, ctx.r1.u32 - 8);
  ctx.lr = ctx.r12.u64;
  InterpLeave(ctx, base);
}

// 27 (sub_82BB22F8 -> __imp__sub_82CB0808).
void Op27(PPCContext& ctx, uint8_t* base) {
  InterpEnter(ctx, base, 0x82BB57C8u);
  Frame112(ctx, base);
  ctx.r11.s64 = -2087518208;
  ctx.r31.u64 = ctx.r3.u64;
  ctx.r30.s64 = ctx.r3.s64 + 16;
  LookUp(ctx, base, 0x82BB2320u);
  ctx.r5.s64 = ctx.r30.s64 + 16;
  ctx.r6.u64 = L32(base, ctx.r31.u32 + 20);
  ctx.r4.u64 = L32(base, ctx.r31.u32 + 16);
  ctx.lr = 0x82BB2330u;
  __imp__sub_82CB0808(ctx, base);
  Leave112(ctx, base);
  InterpLeave(ctx, base);
}

// 14 (sub_82BB4180 -> __imp__sub_82CAB3C8).
void Op14(PPCContext& ctx, uint8_t* base) {
  InterpEnter(ctx, base, 0x82BB56E4u);
  Frame96(ctx, base);
  ctx.r11.s64 = -2087518208;
  ctx.r31.u64 = ctx.r3.u64;
  LookUp(ctx, base, 0x82BB41A0u);
  ctx.r4.u64 = L32(base, ctx.r31.u32 + 16);
  ctx.r10.s64 = 1;
  ctx.r7.u64 = L32(base, ctx.r31.u32 + 28);
  ctx.r9.u64 = uint64_t(95) - ctx.r4.u64;
  ctx.r6.u64 = L32(base, ctx.r31.u32 + 24);
  ctx.r8.u64 = kTopBit;
  ctx.r5.u64 = L32(base, ctx.r31.u32 + 20);
  ctx.r11.s64 = int64_t(ctx.r9.u64 * uint64_t(21846));
  ctx.r11.u64 = ctx.r11.u32 >> 16;
  ctx.r10.s64 = ctx.r11.s64 + 32;
  ctx.r9.u64 = ctx.r10.u64 & 0xFFFFFFFFull;
  ctx.r8.u64 = Srd(ctx.r8.u64, ctx.r9);
  ctx.lr = 0x82BB41D4u;
  __imp__sub_82CAB3C8(ctx, base);
  Leave96(ctx, base);
  InterpLeave(ctx, base);
}

// 15 (sub_82BB41E8 -> sub_82CB19E0): index count = table[prim].a * [cmd+28] + table[prim].b (table 0x82001B78).
// kProbe (the dual run's native side only): the callee is not called. With Renut active the callee is the
// WWE_RENUT_HOOK_TIMED shim around a void host function, which reads r3-r7 and writes nothing in ctx, so the probe's
// registers after the command equal the original's (r3-r11 still hold the callee's entry values in both).
template <bool kProbe>
void Op15T(PPCContext& ctx, uint8_t* base) {
  InterpEnter(ctx, base, 0x82BB56F0u);
  Frame96(ctx, base);
  ctx.r11.s64 = -2087518208;
  ctx.r31.u64 = ctx.r3.u64;
  LookUp(ctx, base, 0x82BB4208u);
  ctx.r4.u64 = L32(base, ctx.r31.u32 + 16);
  ctx.r10.s64 = -2113929216;
  ctx.r9.u64 = L32(base, ctx.r31.u32 + 28);
  ctx.r11.s64 = ctx.r10.s64 + 7032;
  ctx.r6.u64 = L32(base, ctx.r31.u32 + 24);
  ctx.r8.u64 = uint32_t(ctx.r4.u32 << 3);
  ctx.r5.u64 = L32(base, ctx.r31.u32 + 20);
  ctx.r7.s64 = ctx.r11.s64 + 4;
  ctx.r10.u64 = L32(base, ctx.r8.u32 + ctx.r11.u32);
  ctx.r11.u64 = L32(base, ctx.r8.u32 + ctx.r7.u32);
  ctx.r10.s64 = int64_t(ctx.r10.s32) * int64_t(ctx.r9.s32);
  ctx.r7.u64 = ctx.r10.u64 + ctx.r11.u64;
  ctx.lr = 0x82BB423Cu;
  if constexpr (!kProbe) sub_82CB19E0(ctx, base);
  Leave96(ctx, base);
  InterpLeave(ctx, base);
}

// 3 (sub_82BB4130): the device's setter [device + [cmd+16] + 64] with r4 = [cmd+20].
void Op3(PPCContext& ctx, uint8_t* base) {
  InterpEnter(ctx, base, 0x82BB5648u);
  Frame96(ctx, base);
  ctx.r11.s64 = -2087518208;
  ctx.r31.u64 = ctx.r3.u64;
  LookUp(ctx, base, 0x82BB4150u);
  ctx.r11.u64 = L32(base, ctx.r31.u32 + 16);
  ctx.r4.u64 = L32(base, ctx.r31.u32 + 20);
  ctx.r10.u64 = ctx.r11.u64 + ctx.r3.u64;
  ctx.r9.u64 = L32(base, ctx.r10.u32 + 64);
  ctx.lr = 0x82BB4168u;
  REX_CALL_INDIRECT_FUNC(ctx.r9.u32);
  Leave96(ctx, base);
  InterpLeave(ctx, base);
}

// ---------------------------------------------------------------------------------------------------------------------
// Opcode table, code checks, state.
struct Op {
  uint8_t op;
  void (*run)(PPCContext&, uint8_t*);
  void (*probe)(PPCContext&, uint8_t*);  // what the dual run's native side runs (run, or 15's without its callee)
  bool dual;     // can be verified by a dual run
  bool scratch;  // r4-r11 are the constant hooks' scratch (not compared)
  uint32_t address, bytes;
  uint64_t hash;
  std::atomic<bool> failed{false};
  std::atomic<uint64_t> checks{0}, skipped{0};
};
Op g_ops[] = {
    {35, &Op35, &Op35, true, true, G(0x82C1, 0xA2A8), 160, 0xC45F1873DAF023A9ull},
    {21, &OpConst<false>, &OpConst<false>, true, true, G(0x82BB, 0x2348), 120, 0x7DED560986482586ull},
    {28, &OpConst<true>, &OpConst<true>, true, true, G(0x82BB, 0x1868), 120, 0x38FFF653509C57A1ull},
    {27, &Op27, &Op27, true, false, G(0x82BB, 0x22F8), 80, 0x8390CBC4CC4A3A3Aull},
    {14, &Op14, &Op14, true, false, G(0x82BB, 0x4180), 104, 0x155AC10D3C40D3A1ull},
    {15, &Op15T<false>, &Op15T<true>, true, false, G(0x82BB, 0x41E8), 104, 0xB2BB7FE9C5857D6Bull},
    {3, &Op3, &Op3, true, false, G(0x82BB, 0x4130), 80, 0x0E4C52031C68F278ull},
};
constexpr int kOps = int(sizeof(g_ops) / sizeof(g_ops[0]));

struct State {
  uint8_t mode = 0;  // 0 uninit, 1 recompiled loop, 2 player, 3 A/B
  int8_t slot[105];  // opcode -> g_ops index, -1 = interpreter
  uint32_t verify_every = 0;
  int32_t prefetch = 0;
  bool census = false;
};
State g;
std::atomic<uint8_t> g_ready{0};

void Init(uint8_t* base) {
  std::memset(g.slot, -1, sizeof(g.slot));
  const bool on = REXCVAR_GET(wwe2k14_native_cmdplay), ab = REXCVAR_GET(wwe2k14_cmdplay_ab);
  bool code = sa2::enh::GuestCodeMatches(base, G(0x82BB, 0x5BE8), 216, 0x4510CA9D04ADF1FFull, "wwe2k14_native_cmdplay") &&
              sa2::enh::GuestCodeMatches(base, G(0x82BB, 0x53D0), 2072, 0x0B3A8112F751F1B5ull, "wwe2k14_native_cmdplay") &&
              sa2::enh::GuestCodeMatches(base, G(0x82BA, 0x71A0), 40, 0xBB042B209CE9073Cull, "wwe2k14_native_cmdplay");
  g.mode = !(on || ab) || !code ? 1 : ab ? 3 : 2;
  g.verify_every = uint32_t(std::max(0, REXCVAR_GET(wwe2k14_native_cmdplay_verify)));
  g.prefetch = std::max(0, REXCVAR_GET(wwe2k14_native_cmdplay_prefetch));
  g.census = ::wwe2k14::cmdcensus::Active();
  std::string list = REXCVAR_GET(wwe2k14_native_cmdplay_ops), used;
  if (REXCVAR_GET(wwe2k14_native_cmdplay_op15)) list += ",15";
  if (REXCVAR_GET(wwe2k14_native_cmdplay_op3)) list += ",3";
  for (size_t i = 0; i < list.size();) {
    size_t j = list.find(',', i);
    if (j == std::string::npos) j = list.size();
    const int want = std::atoi(list.substr(i, j - i).c_str());
    for (int k = 0; k < kOps; ++k) {
      if (g_ops[k].op != want || (want >= 0 && want < 105 && g.slot[want] == int8_t(k))) continue;  // listed twice
      if (sa2::enh::GuestCodeMatches(base, g_ops[k].address, g_ops[k].bytes, g_ops[k].hash, "wwe2k14_native_cmdplay")) {
        g.slot[want] = int8_t(k);
        used += fmt::format(" {}", want);
      }
    }
    i = j + 1;
  }
  if (on || ab)
    REXLOG_INFO("[cmdplay] command-list player: {}; opcodes played natively:{}; verify {}; prefetch {} bytes",
                g.mode == 1 ? "recompiled (guest code differs)" : g.mode == 3 ? "native and recompiled in turn" : "native",
                used.empty() ? " none" : used,
                g.verify_every ? fmt::format("1 in {}", g.verify_every) : std::string("first 256 of each"), g.prefetch);
  g_ready.store(1, std::memory_order_release);
}

// ---------------------------------------------------------------------------------------------------------------------
// Verify: the write set of one command, from the state before it.
struct Ranges {
  sa2::hot::Region r[12];
  int n = 0;
  uint32_t total = 0;
  bool Add(uint32_t a, uint32_t len) {
    if (!len) return true;
    if (n == 12 || uint64_t(a) + len > 0x100000000ull || len > 65536) return false;
    r[n++] = {a, len};
    total += len;
    return true;
  }
};
uint32_t PeekDevice(uint8_t* base, const PPCContext& ctx) {
  const uint32_t d = L32(base, L32(base, ctx.r13.u32) + 1032);
  // Same lis/lwz address as LookUp: -2087518208 - 26008 = 0x83929A68.
  // The adjacent 0x83939A68 contains unrelated data, not a device owner.
  return d ? d : L32(base, L32(base, 0x83929A68u) + 132);
}
bool RangesOf(uint8_t op, uint8_t* base, const PPCContext& ctx, uint32_t cmd, Ranges& w) {
  if (!w.Add(ctx.r1.u32 - 1024, 1024 + 128)) return false;
  const uint32_t dev = PeekDevice(base, ctx);
  const uint32_t start = L32(base, cmd + 16), count = L32(base, cmd + 20);
  auto upload = [&](uint32_t first, uint32_t mask) {
    PPCContext c{};
    c.r3.u64 = dev, c.r4.u64 = start, c.r5.u64 = cmd + 32u, c.r6.u64 = count;
    const auto p = sa2::hot::d3d_constants::PlanOf(c, first, mask);
    return p.bytes <= 65536 && w.Add(p.dst, uint32_t(p.bytes)) && w.Add(p.mask, 8);
  };
  switch (op) {
    case 21: return upload(120, 0);
    case 28: return upload(376, 8);
    case 35: return upload(120, 0) && upload(376, 8);
    case 27: {
      if (count == 0 || count > 4096 || uint64_t(start) + count > 0xFFFFFFFFull) return false;  // 0: a 2^32 loop
      const uint32_t a = ((start >> 5) + 2528) << 2, b = (((start + count - 1) >> 5) + 2528) << 2;
      return w.Add(dev + a, b - a + 4) && w.Add(dev + 32, 8);
    }
    case 14: {
      const uint64_t r4 = start;
      if (L32(base, cmd + 20)) {
        w.Add(uint32_t(uint32_t(uint64_t(17) - r4 + 222) << 3) + dev, 4);
        w.Add(uint32_t((uint32_t(uint64_t(17) - r4) << 3) + uint64_t(dev)) + 1780, 4);
        w.Add(dev + 24, 8);
      }
      const uint32_t r27 = uint32_t(uint32_t(r4 + 3209) << 2);
      const uint32_t r28 = L32(base, r27 + dev);
      if (r28) {
        if (!L32(base, dev + 11036)) {
          if (L32(base, dev + 11040) & L32(base, r28)) return false;  // the ring path (sub_82CB8478): not checked
        } else if (!w.Add(r28 + 8, 4)) {
          return false;
        }
      }
      return w.Add(r27 + dev, 4) && w.Add(dev + uint32_t(r4) + 12904, 1) && w.Add(dev + 16, 8);
    }
    // 15 and 3 write only the stack window themselves (their callees run once, in the original run). 15's check needs
    // the callee to be the Renut shim (which leaves ctx alone); with Direct3D's own draw it is not checkable.
    case 15: return ::banjo::renut_gpu::Active();
    case 3: return true;  // the setter's dispatch slot is checked in Check
  }
  return false;
}

void Save(uint8_t* base, const Ranges& w, uint8_t* to) {
  for (int i = 0; i < w.n; to += w.r[i].len, ++i) std::memcpy(to, Raw(base, w.r[i].addr), w.r[i].len);
}
void Restore(uint8_t* base, const Ranges& w, const uint8_t* from) {
  for (int i = 0; i < w.n; from += w.r[i].len, ++i) std::memcpy(Raw(base, w.r[i].addr), from, w.r[i].len);
}

// Opcode 3's dual run: the setter is called through the dispatch table (REX_CALL_INDIRECT_FUNC), so for the two runs
// its slot points at a capture stub. In the native run the stub records the registers and the stack window at the
// setter's entry and returns; in the original run it records the same and then calls the setter (once, for real).
// Any other thread that calls the setter meanwhile goes straight through the stub to it. A stub is bound to one
// target for good (its real function never changes), so a thread that read the slot just before it was put back
// still reaches the right function.
struct Capture {
  const Ranges* w;
  uint8_t* bytes;
  bool forward, hit = false;
  PPCContext regs;
};
thread_local Capture* t_capture = nullptr;
struct SetterStub {
  std::atomic<uint32_t> target{0};
  std::atomic<PPCFunc*> real{nullptr};
};
constexpr int kStubs = 32;
SetterStub g_stubs[kStubs];
inline void StubRun(SetterStub& s, PPCContext& ctx, uint8_t* base) {
  if (Capture* c = t_capture) [[unlikely]] {
    t_capture = nullptr;
    c->hit = true;
    c->regs = ctx;
    Save(base, *c->w, c->bytes);
    if (!c->forward) return;
  }
  s.real.load(std::memory_order_relaxed)(ctx, base);
}
template <int I>
void Stub(PPCContext& ctx, uint8_t* base) {
  StubRun(g_stubs[I], ctx, base);
}
template <int... I>
constexpr std::array<PPCFunc*, sizeof...(I)> StubList(std::integer_sequence<int, I...>) {
  return {&Stub<I>...};
}
constexpr auto kStubFns = StubList(std::make_integer_sequence<int, kStubs>{});
// The slot of op 3's target for this command, or nullptr (not in the table's range, no function, no free stub).
PPCFunc** SetterSlot(uint8_t* base, const PPCContext& ctx, uint32_t cmd, int& stub) {
  const uint32_t t = L32(base, L32(base, cmd + 16) + PeekDevice(base, ctx) + 64);
  if (uint32_t(t - REX_CODE_BASE) >= REX_CODE_SIZE + REX_THUNK_RESERVE_SIZE) return nullptr;
  PPCFunc** slot = &REX_LOOKUP_FUNC(base, t);
  PPCFunc* real = __atomic_load_n(slot, __ATOMIC_RELAXED);
  if (!real) return nullptr;
  for (PPCFunc* f : kStubFns)
    if (real == f) return nullptr;  // still patched (a failed restore)
  for (int i = 0; i < kStubs; ++i) {
    const uint32_t bound = g_stubs[i].target.load(std::memory_order_relaxed);
    if (bound == t) {
      if (g_stubs[i].real.load(std::memory_order_relaxed) != real) return nullptr;  // the slot was re-registered
      stub = i;
      return slot;
    }
    if (bound == 0) {
      g_stubs[i].real.store(real, std::memory_order_relaxed);
      g_stubs[i].target.store(t, std::memory_order_release);
      stub = i;
      return slot;
    }
  }
  return nullptr;
}

// One checked command: the native on a copy of the registers, its writes captured and rolled back, then the original
// interpreter for real. Leaves the state exactly as the original would. The callees of 15 and 3 run once, in the
// original run: 15's native side skips its callee (the Renut shim, which changes nothing in ctx, so all registers and
// the window still compare); 3's setter is reached through a capture stub in both runs, and the two entries (every
// register, LR, the window) are compared, then the registers the setter preserves after the command.
[[gnu::noinline]] void Check(Op& o, PPCContext& ctx, uint8_t* base, uint32_t cmd) {
  Ranges w;
  if (!RangesOf(o.op, base, ctx, cmd, w)) {
    o.skipped.fetch_add(1, std::memory_order_relaxed);
    __imp__sub_82BB53D0(ctx, base);
    return;
  }
  // Op 3: the setter's slot, pointed at a capture stub for the two runs (see SetterStub).
  const bool setter = o.op == 3;
  int stub = -1;
  PPCFunc** slot = setter ? SetterSlot(base, ctx, cmd, stub) : nullptr;
  if (setter && !slot) {
    o.skipped.fetch_add(1, std::memory_order_relaxed);
    __imp__sub_82BB53D0(ctx, base);
    return;
  }
  static std::vector<uint8_t> before, out, entry_nat, entry_orig;  // the Direct3D thread only (sub_82BB5BE8's caller)
  before.resize(w.total);
  out.resize(w.total);
  Save(base, w, before.data());
  const PPCContext in = ctx;
  PPCContext nat = ctx;
  Capture cn{&w, nullptr, false}, co{&w, nullptr, true};
  PPCFunc* real = nullptr;
  if (setter) {
    entry_nat.resize(w.total);
    entry_orig.resize(w.total);
    cn.bytes = entry_nat.data();
    co.bytes = entry_orig.data();
    real = g_stubs[stub].real.load(std::memory_order_relaxed);
    __atomic_store_n(slot, kStubFns[stub], __ATOMIC_RELEASE);
    t_capture = &cn;
  }
  o.probe(nat, base);  // 15: without its callee; 3: the stub records the setter's entry and returns
  Save(base, w, out.data());
  Restore(base, w, before.data());
  if (setter) t_capture = &co;
  __imp__sub_82BB53D0(ctx, base);  // the original, for real (3: the stub records the entry, then calls the setter)
  if (setter) {
    t_capture = nullptr;
    PPCFunc* expect = kStubFns[stub];
    __atomic_compare_exchange_n(slot, &expect, real, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
  std::string diff;
  if (setter) {
    // The setter's entry: every register, LR and the stack window, in both runs.
    if (!cn.hit || !co.hit) diff = fmt::format("setter stub reached: native {} original {}", cn.hit, co.hit);
    const PPCRegister* ea = &cn.regs.r0;
    const PPCRegister* eb = &co.regs.r0;
    for (int i = 0; i < 32 && diff.empty(); ++i)
      if (ea[i].u64 != eb[i].u64)
        diff = fmt::format("setter entry r{} native={:#018x} original={:#018x}", i, ea[i].u64, eb[i].u64);
    if (diff.empty() && cn.regs.lr != co.regs.lr)
      diff = fmt::format("setter entry lr native={:#x} original={:#x}", cn.regs.lr, co.regs.lr);
    for (uint32_t k = 0; k < w.total && diff.empty(); ++k)
      if (entry_nat[k] != entry_orig[k])
        diff = fmt::format("setter entry stack byte {} of the window at {:#010x}: native={:#04x} original={:#04x}", k,
                           w.r[0].addr, entry_nat[k], entry_orig[k]);
  }
  const PPCRegister* ga = &nat.r0;
  const PPCRegister* gb = &ctx.r0;
  for (int i = 0; i < 32 && diff.empty(); ++i) {
    if (o.scratch && i >= 4 && i <= 11) continue;
    if (setter && (i == 0 || (i >= 3 && i <= 11))) continue;  // the setter's volatile scratch (only the original ran it)
    if (ga[i].u64 != gb[i].u64) diff = fmt::format("r{} native={:#018x} original={:#018x}", i, ga[i].u64, gb[i].u64);
  }
  if (diff.empty() && nat.lr != ctx.lr) diff = fmt::format("lr native={:#x} original={:#x}", nat.lr, ctx.lr);
  size_t off = 0;
  // After the command, op 3's window holds the setter's own frames in the original run only: compared at its entry.
  for (int i = 0; i < w.n && diff.empty() && !setter; off += w.r[i].len, ++i) {
    const uint8_t* now = Raw(base, w.r[i].addr);
    for (uint32_t k = 0; k < w.r[i].len; ++k) {
      if (now[k] != out[off + k]) {
        diff = fmt::format("memory {:#010x} (+{} of {:#010x}+{}) native={:#04x} original={:#04x}", w.r[i].addr + k, k,
                           w.r[i].addr, w.r[i].len, out[off + k], now[k]);
        break;
      }
    }
  }
  const uint64_t n = o.checks.fetch_add(1, std::memory_order_relaxed) + 1;
  sa2::enh::VerifyCheck();
  if (!diff.empty()) {
    if (!o.failed.exchange(true, std::memory_order_relaxed)) {
      sa2::enh::VerifyDifference();
      REXLOG_ERROR("[cmdplay] DIFFERENCE opcode {}: {}; command {:#010x}, r1={:#x}; the interpreter plays it from now on",
                   o.op, diff, cmd, in.r1.u64);
    }
  } else if (n == 256 || n == 4096 || n == 65536 || n == (1u << 20) || n == (1u << 24)) {
    REXLOG_INFO("[cmdplay] opcode {}: {} dual-run checks, no difference ({} not checkable)", o.op, n,
                o.skipped.load(std::memory_order_relaxed));
  }
}

uint32_t g_seen[kOps];  // natively played commands per opcode (the Direct3D thread only)

inline void RunCommand(PPCContext& ctx, uint8_t* base, uint32_t cmd, uint32_t op) {
  const int k = op < 105 ? g.slot[op] : -1;
  if (k < 0 || g_ops[k].failed.load(std::memory_order_relaxed)) {
    sub_82BB53D0(ctx, base);  // the census hook: census, stage profile, the original
    return;
  }
  if (g.census) [[unlikely]]
    ::wwe2k14::cmdcensus::Note(base, cmd);
  ::wwe2k14::stageprof::OnCommand();
  Op& o = g_ops[k];
  if (o.dual) {
    const uint32_t c = g_seen[k]++;
    if (c < 256 || (g.verify_every && c % g.verify_every == 0)) [[unlikely]] {
      Check(o, ctx, base, cmd);
      return;
    }
  }
  o.run(ctx, base);
}

// sub_82BB5BE8, transcribed from app/generated/default (the localized copy app/generated/hot/n_82BB5BE8.h is the same
// statements): locals for its 14 registers, the same loads, stores, cards and write-backs.
void Play(PPCContext& ctx, uint8_t* base) {
  PPCRegister r1 = ctx.r1, r3 = ctx.r3, r4 = ctx.r4, r5 = ctx.r5, r6 = ctx.r6, r7 = ctx.r7, r8 = ctx.r8, r9 = ctx.r9,
              r10 = ctx.r10, r11 = ctx.r11, r12 = ctx.r12, r29 = ctx.r29, r30 = ctx.r30, r31 = ctx.r31;
  const int32_t pf = g.prefetch;
  r12.u64 = ctx.lr;
  ctx.lr = 0x82BB5BF0u;
  ctx.r12 = r12;
  S64(base, r1.u32 - 32, r29.u64);  // __savegprlr_29
  S64(base, r1.u32 - 24, r30.u64);
  S64(base, r1.u32 - 16, r31.u64);
  S32(base, r1.u32 - 8, r12.u32);
  {
    const uint32_t ea = r1.u32 - 128;
    Chain(base, ea, r1.u32);
    r1.u32 = ea;
  }
  r11.u64 = L32(base, r3.u32 + 132);
  r31.u64 = r3.u64;
  r29.s64 = 0;
  if (!(r11.u32 > 0)) goto out;
  r30.s64 = 0;
seg:
  r11.u64 = L32(base, r31.u32 + 108);
  r11.u64 = r30.u64 + r11.u64;
  r10.u64 = L32(base, r11.u32 + 16);
  r9.u64 = L32(base, r11.u32 + 12);
  S32C(base, r31.u32 + 44, r10.u32);
  r8.u64 = L32(base, r31.u32 + 44);
  r7.u64 = r9.u64 - r8.u64;
  if (pf) __builtin_prefetch(Raw(base, r11.u32 + 68), 0, 3);  // the next segment's record
  if (r7.s32 == 0) goto seg_end;
cmd:
  r11.u64 = L32(base, r31.u32 + 36);
  r10.u64 = L32(base, r31.u32 + 44);
  r8.s64 = r11.s64 + 12;
  r11.u64 = L32(base, r31.u32 + 36);
  r9.u64 = uint32_t(r10.u32 << 4);
  r7.u64 = L32(base, r31.u32 + 44);
  r6.u64 = uint32_t(r8.u32 << 2);
  r5.s64 = r11.s64 + 12;
  r10.u64 = uint32_t(r7.u32 << 4);
  r4.u64 = uint32_t(r5.u32 << 2);
  r11.u64 = L32(base, r6.u32 + r31.u32);
  r9.u64 = r11.u64 + r9.u64;
  S32(base, r1.u32 + 80, r9.u32);
  r11.u64 = L32(base, r4.u32 + r31.u32);
  r3.u64 = L32(base, r11.u32 + r10.u32);
  if (r3.s32 == 105) goto out;
  r11.u64 = L32(base, r9.u32);
  if (r11.s32 == 104) goto seg_end;
  r4.s64 = r1.s64 + 80;
  r3.u64 = r31.u64;
  ctx.lr = 0x82BB5C88u;
  ctx.r1 = r1, ctx.r3 = r3, ctx.r4 = r4, ctx.r5 = r5, ctx.r6 = r6, ctx.r7 = r7, ctx.r8 = r8, ctx.r9 = r9;
  ctx.r10 = r10, ctx.r11 = r11, ctx.r29 = r29, ctx.r30 = r30, ctx.r31 = r31;
  if (pf) {
    const uint8_t* p = Raw(base, r9.u32);
    __builtin_prefetch(p + pf, 0, 3);
    __builtin_prefetch(p + pf + 64, 0, 3);
  }
  RunCommand(ctx, base, r9.u32, r11.u32);
  r1 = ctx.r1, r3 = ctx.r3, r4 = ctx.r4, r5 = ctx.r5, r6 = ctx.r6, r7 = ctx.r7, r8 = ctx.r8, r9 = ctx.r9;
  r10 = ctx.r10, r11 = ctx.r11, r12 = ctx.r12, r29 = ctx.r29, r30 = ctx.r30, r31 = ctx.r31;
  r11.u64 = L32(base, r1.u32 + 80);
  r10.u64 = L32(base, r31.u32 + 44);
  r11.u64 = L32(base, r11.u32 + 8);
  r11.s64 = r11.s64 + 1;
  r10.u64 = r10.u64 + r11.u64;
  S32C(base, r31.u32 + 44, r10.u32);
  goto cmd;
seg_end:
  r11.u64 = L32(base, r31.u32 + 132);
  r29.s64 = r29.s64 + 1;
  r30.s64 = r30.s64 + 68;
  if (r29.u32 < r11.u32) goto seg;
out:
  r1.s64 = r1.s64 + 128;
  ctx.r1 = r1;  // __restgprlr_29
  ctx.r29.u64 = L64(base, r1.u32 - 32);
  ctx.r30.u64 = L64(base, r1.u32 - 24);
  ctx.r31.u64 = L64(base, r1.u32 - 16);
  ctx.r12.u64 = L32(base, r1.u32 - 8);
  ctx.lr = ctx.r12.u64;
  ctx.r3 = r3, ctx.r4 = r4, ctx.r5 = r5, ctx.r6 = r6, ctx.r7 = r7, ctx.r8 = r8, ctx.r9 = r9, ctx.r10 = r10;
  ctx.r11 = r11;
}

}  // namespace
}  // namespace wwe2k14::cmdplay

// The one override of sub_82BB5BE8 (its bulk localized copy is left out by tools/localize_native.py once this file
// names it; until app/generated/hot/localized_bulk_hooks_2.inc is regenerated the link has two definitions).
REX_HOOK_RAW(sub_82BB5BE8) {
  using namespace wwe2k14::cmdplay;
  if (!g_ready.load(std::memory_order_acquire)) [[unlikely]]
    Init(base);
  uint8_t m = g.mode;
  if (m == 3) m = ((g_sa2_game_frames.load(std::memory_order_relaxed) / 600) & 1) ? 2 : 1;
  if (m == 2) [[likely]] {
    Play(ctx, base);
    return;
  }
  __imp__sub_82BB5BE8(ctx, base);
}
