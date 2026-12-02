// wwe2k14 (2026-11-11): the game's own command-list writers, native.
//
// The game records its Direct3D work as commands in per-thread segments (one recording thread a task group; the
// Direct3D thread interprets them later, sub_82BB53D0). Thirteen tiny writers append one command each: a 32-byte
// header (opcode, segment, size in 16-byte units minus one, an argument, the payload's count) and a payload of n
// 16-byte vectors copied from the caller (shader constants), then count the command in the segment's record. The
// material/effect parameter commit functions call them ~13,000 times a frame (console72), and the profile had them at
// 9.7 % of the main thread (console44): a ~7-load pointer chain, a save/restore of r29-r31, the header stores, and a
// call of a generic memcpy through the hook dispatcher. Here: the same loads and stores in the same order (so even an
// aliasing caller sees the same memory), the payload copied in one host memcpy, the store cards marked as the
// recompiled stores do, and the registers the original leaves set (r3 = the memcpy's return, r4/r5-r11 its own tail).
// Not set: r0, r12, CTR, CR0/CR1/CR6/CR7/XER and the vector scratch the memcpys leave (v0, v50-v63), r4 of shape A1
// (the vector memcpy leaves it path-dependent), and the dead stack words below the caller's stack pointer (the saved
// r29-r31/LR and the back chain). tools/call_site_liveness.py over all 3,467 direct call sites (2026-11-11): no caller
// reads any volatile r0/r3-r12, f0-f13 or v0-v13 after the call before writing it (the tool does not track CR, CTR,
// XER or v32-v63).
//
// Three shapes (all read from app/generated/default; code hashes from tools/guest_code_hash.py):
//  A1 sub_82BB27D8 (opcode 21), sub_82C1A998 (35): r3 an object (+4 := segment), r4 the argument, r5 the payload, r6 n;
//     header written straight into the segment, payload by sub_82261340 (the vector memcpy).
//  A2 sub_82BB1CF8 (28), sub_82BB2700 (27): as A1, the header's segment word re-read from the object's +4.
//  C  sub_82BB20E8 (32), 82BB28A8 (22), 82BB29B0 (23), 82BB2AB8 (24), 82BB2BC0 (25), 82C1AA68 (36), 82C1AB70 (37),
//     82C1AC78 (38), 82C1AD80 (39): the header built in the object (r3 +0..+20), its 32 bytes copied to the segment in
//     four doublewords, payload by sub_82C79000 (the CRT memcpy).
// Not replaced: sub_82BB1000 (opcode 12) and sub_82BB10C0 (15): fixed 32-byte commands, already leaves without a call
// (two 16-byte vector copies), little to gain.
//
// No buffer-full test, flush or wait exists in any of them (the segment's size is planned by the job system). The one
// case where a host copy could differ from the guest memcpys (forward copies; the vector one zeroes a cache line
// inside the destination before filling it) is a payload overlapping its destination: the native declines it and the
// original runs.
//
// IMPORTANT (2026-11-11): the generated code calls a function without a hook directly (__imp__sub_X: tools/
// direct_calls.py, and the localized copies app/generated/hot/n_*.h). Only sub_82BB27D8 (hooked by wwe2k14_stage_prof)
// is reached through its hook today; the other twelve hooks below engage only after tools/post_codegen.py has run again
// (direct_calls --redo and the localized copies regenerated).
//
// Thread safety: several recording threads call them (each into its own segment, picked by the thread's job object,
// r13 -> +1048 -> +32); the natives keep no state between calls. Statistics are per thread (one slot a thread).
//
// Settings: wwe2k14_native_cmdwrite (the switch), wwe2k14_cmdwrite_ab (natives and originals in turn, 600 frames
// each), wwe2k14_cmdwrite_stats ([cmdwrite] lines: calls and time a frame, calling threads). With sa2_cpu_verify (PC)
// every call runs the native, rolls its writes back, runs the original and compares memory and r1, r3-r11 (r4 not for
// A1), r13-r31 and the non-volatile f/v registers; a difference logs "[cmdwrite] DIFFERENCE" and switches that writer
// back to the original. In verify mode each sub_82BB27D8 call also checks one other writer in turn on its inputs, both
// versions rolled back (a shadow check), so all thirteen are checked even before the regeneration. Without verify the
// first 256 calls of each writer (process-wide) are checked the same way.
// wwe2k14_cmdwrite_direct (2026-11-14): in plain native mode a writer whose 256 checks passed runs its Write<shape><op>
// inline in its hook instead of through the out-of-line RunSlow/Exec dispatch and the indirect f.native call (console79
// sampled RunSlow at 1.7 % of main: it is the native path's dispatcher, not a fallback). Same native, same decline
// fallback, so the output is the same; the checks before that point run unchanged.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>

#include "cpu/sa2_enhancements.h"
#include "cpu/sa2_hot_common.h"

REXCVAR_DEFINE_BOOL(wwe2k14_native_cmdwrite, false, "WWE2K14",
                    "The game's command-list writers (thirteen functions that append one Direct3D command with its "
                    "constants to the recording thread's segment) run as native code instead of the recompiled ones");
REXCVAR_DEFINE_BOOL(wwe2k14_cmdwrite_ab, false, "WWE2K14",
                    "Diagnostics: the native command writers and the recompiled ones in turn, 600 frames each (the "
                    "output is the same), so one run times both (with wwe2k14_cmdwrite_stats and wwe2k14_stage_prof)");
REXCVAR_DEFINE_BOOL(wwe2k14_cmdwrite_direct, false, "WWE2K14",
                    "With wwe2k14_native_cmdwrite (and no verify, A/B or stats): once a writer has passed its 256 "
                    "checks, its hook runs the native inline (no out-of-line dispatch, no indirect call); the same "
                    "native code and fallback, so the same output");
REXCVAR_DEFINE_BOOL(wwe2k14_cmdwrite_stats, false, "WWE2K14",
                    "Diagnostics: the command writers' calls and time a frame, and the threads calling them, as "
                    "[cmdwrite] lines every 600 frames");

REXCVAR_DECLARE(bool, sa2_cpu_verify);

extern std::atomic<uint64_t> g_sa2_game_frames;

REX_EXTERN(__imp__sub_82BB27D8);
REX_EXTERN(__imp__sub_82C1A998);
REX_EXTERN(__imp__sub_82BB1CF8);
REX_EXTERN(__imp__sub_82BB2700);
REX_EXTERN(__imp__sub_82BB20E8);
REX_EXTERN(__imp__sub_82BB28A8);
REX_EXTERN(__imp__sub_82BB29B0);
REX_EXTERN(__imp__sub_82BB2AB8);
REX_EXTERN(__imp__sub_82BB2BC0);
REX_EXTERN(__imp__sub_82C1AA68);
REX_EXTERN(__imp__sub_82C1AB70);
REX_EXTERN(__imp__sub_82C1AC78);
REX_EXTERN(__imp__sub_82C1AD80);

namespace wwe2k14::cmdwrite {
namespace {

using sa2::hot::Raw;

inline uint32_t L32(uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, Raw(base, a), 4);
  return __builtin_bswap32(v);
}
inline void S32(uint8_t* base, uint32_t a, uint32_t v) {  // REX_STORE_U32_C: the store and its first byte's card
  v = __builtin_bswap32(v);
  std::memcpy(Raw(base, a), &v, 4);
  base[a >> 12] = 0;
}
inline void Copy64(uint8_t* base, uint32_t to, uint32_t from) {  // ld + std (REX_STORE_U64_C): the bytes as they are
  uint64_t v;
  std::memcpy(&v, Raw(base, from), 8);
  std::memcpy(Raw(base, to), &v, 8);
  base[to >> 12] = 0;
}
inline void Payload(uint8_t* base, uint32_t to, uint32_t from, uint32_t bytes) {
  if (!bytes) return;
  std::memcpy(Raw(base, to), Raw(base, from), bytes);  // never overlapping (Declines)
  sa2::hot::Card(base, to, bytes);
}

constexpr uint32_t kDevice = 0x8392D9B8u;  // lis r,-31853 (0x8393 << 16) ; lwz -9800 (verify run 1 caught 0x8292D9B8)

// The recording thread's segment: r13 -> [+0] -> [+1048] (the thread's job object, may be null) -> [+32] (the group
// index), the device [0x8392D9B8], segment = [[device+156] + index*4]; and the device's record list [device+104] (read
// in the same run of loads, before the object's +4 is stored).
struct Seg {
  uint32_t seg, list;
};
inline Seg Segment(uint8_t* base, const PPCContext& ctx, uint32_t device) {
  const uint32_t job = L32(base, L32(base, ctx.r13.u32) + 1048);
  const uint32_t index = job ? L32(base, job + 32) : 0;
  const uint32_t seg = L32(base, L32(base, device + 156) + (index << 2));
  return {seg, L32(base, device + 104)};
}
// The command's slot from the state before the call (loads only).
struct Pre {
  uint32_t device, rec, slot;
};
inline Pre Look(uint8_t* base, const PPCContext& ctx) {
  const uint32_t device = L32(base, kDevice);
  const auto [seg, list] = Segment(base, ctx, device);
  const uint32_t rec = seg * 68 + list;
  return {device, rec, (L32(base, rec + 4) << 4) + L32(base, rec + 0)};
}
// A payload overlapping its destination: the guest memcpys' copy order would show; the original runs instead.
inline bool Declines(uint8_t* base, const PPCContext& ctx) {
  const uint64_t bytes = uint32_t(ctx.r6.u32 << 4);
  if (!bytes) return false;
  const uint64_t src = ctx.r5.u32, dst = uint32_t(Look(base, ctx).slot + 32u);
  return src < dst + bytes && dst < src + bytes;
}

// The common tail (after the payload copy): the record of the segment word at `hdr`+4 counts the command (its counter
// [record + (device[32]+6)*4] += 1) and its cursor moves past it ([record+4] += [hdr+8] + 1). 64-bit sums as the
// generated code's adds.
struct Tail {
  uint64_t seg, d32, rec, count, old, sum, cursor;
};
inline Tail CountIt(uint8_t* base, uint32_t device, uint32_t hdr) {
  Tail t;
  t.seg = L32(base, hdr + 4);
  t.d32 = L32(base, device + 32);
  const uint64_t list = L32(base, device + 104);
  t.rec = t.seg * 68 + list;
  t.count = L32(base, hdr + 8);
  const uint32_t idx = uint32_t(uint32_t(t.d32 + 6) << 2);
  t.old = L32(base, uint32_t(idx + t.rec));
  S32(base, uint32_t(idx + t.rec), uint32_t(t.old + 1));
  t.sum = uint64_t(L32(base, uint32_t(t.rec) + 4)) + t.count;
  t.cursor = t.sum + 1;
  S32(base, uint32_t(t.rec) + 4, uint32_t(t.cursor));
  return t;
}

// Shape A1 (sub_82BB27D8, sub_82C1A998).
template <uint32_t kOp>
bool WriteA1(PPCContext& ctx, uint8_t* base) {
  if (Declines(base, ctx)) [[unlikely]] return false;
  const uint32_t obj = ctx.r3.u32, arg = ctx.r4.u32, src = ctx.r5.u32;
  const uint64_t n = ctx.r6.u64;
  const uint32_t device = L32(base, kDevice);
  const auto [seg, list] = Segment(base, ctx, device);
  S32(base, obj + 4, seg);
  const uint32_t rec = seg * 68 + list;
  const uint64_t slot64 = uint64_t(uint32_t(L32(base, rec + 4) << 4)) + L32(base, rec + 0);
  const uint32_t slot = uint32_t(slot64);
  S32(base, slot, kOp);
  S32(base, slot + 8, uint32_t(n + 1));
  S32(base, slot + 16, arg);
  S32(base, slot + 20, uint32_t(n));
  S32(base, slot + 4, seg);
  Payload(base, slot + 32, src, uint32_t(n) << 4);
  const Tail t = CountIt(base, device, slot);
  ctx.r3.u64 = slot64 + 32;  // sub_82261340 returns its destination
  ctx.r5.u64 = t.cursor;
  ctx.r6.u64 = t.old + 1;
  ctx.r7.u64 = t.seg;
  ctx.r8.u64 = t.old;
  ctx.r9.u64 = t.count;
  ctx.r10.u64 = t.sum;
  ctx.r11.u64 = t.rec;
  return true;
}

// Shape A2 (sub_82BB1CF8, sub_82BB2700): the header's segment word re-read from the object.
template <uint32_t kOp>
bool WriteA2(PPCContext& ctx, uint8_t* base) {
  if (Declines(base, ctx)) [[unlikely]] return false;
  const uint32_t obj = ctx.r3.u32, arg = ctx.r4.u32, src = ctx.r5.u32;
  const uint64_t n = ctx.r6.u64;
  const uint32_t device = L32(base, kDevice);
  const auto [seg, list] = Segment(base, ctx, device);
  S32(base, obj + 4, seg);
  const uint32_t rec = seg * 68 + list;
  const uint64_t slot64 = uint64_t(uint32_t(L32(base, rec + 4) << 4)) + L32(base, rec + 0);
  const uint32_t slot = uint32_t(slot64);
  S32(base, slot, kOp);
  S32(base, slot + 8, uint32_t(n + 1));
  S32(base, slot + 16, arg);
  S32(base, slot + 20, uint32_t(n));
  S32(base, slot + 4, L32(base, obj + 4));
  Payload(base, slot + 32, src, uint32_t(n) << 4);
  const Tail t = CountIt(base, device, slot);
  ctx.r3.u64 = slot64 + 32;
  ctx.r4.u64 = t.cursor;
  ctx.r5.u64 = t.old + 1;
  ctx.r6.u64 = t.seg;
  ctx.r7.u64 = t.d32 + 6;
  ctx.r8.u64 = t.old;
  ctx.r9.u64 = t.count;
  ctx.r10.u64 = t.sum;
  ctx.r11.u64 = t.rec;
  return true;
}

// Shape C (sub_82BB20E8 ...): the header built in the object, copied to the segment, the counts read from the object.
template <uint32_t kOp>
bool WriteC(PPCContext& ctx, uint8_t* base) {
  if (Declines(base, ctx)) [[unlikely]] return false;
  const uint32_t obj = ctx.r3.u32, arg = ctx.r4.u32, src = ctx.r5.u32;
  const uint64_t n = ctx.r6.u64;
  S32(base, obj + 0, kOp);
  S32(base, obj + 8, uint32_t(n + 1));
  S32(base, obj + 16, arg);
  S32(base, obj + 20, uint32_t(n));
  const uint32_t device = L32(base, kDevice);
  const auto [seg, list] = Segment(base, ctx, device);
  S32(base, obj + 4, seg);
  uint64_t first;
  std::memcpy(&first, Raw(base, obj), 8);  // ld r6,0(r31): before the record's words are read
  const uint32_t rec = seg * 68 + list;
  const uint64_t slot64 = uint64_t(uint32_t(L32(base, rec + 4) << 4)) + L32(base, rec + 0);
  const uint32_t slot = uint32_t(slot64);
  std::memcpy(Raw(base, slot), &first, 8);
  base[slot >> 12] = 0;
  Copy64(base, slot + 8, obj + 8);
  Copy64(base, slot + 16, obj + 16);
  Copy64(base, slot + 24, obj + 24);
  Payload(base, slot + 32, src, uint32_t(n) << 4);
  const Tail t = CountIt(base, device, obj);
  ctx.r3.u64 = slot64 + 32;  // sub_82C79000 returns its destination (ld r3,-8(r1))
  ctx.r4.u64 = t.cursor;
  ctx.r5.u64 = t.old + 1;
  ctx.r6.u64 = t.seg;
  ctx.r7.u64 = t.d32 + 6;
  ctx.r8.u64 = t.old;
  ctx.r9.u64 = t.count;
  ctx.r10.u64 = t.sum;
  ctx.r11.u64 = t.rec;
  return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// The writers, their checks and their code hashes.
struct Fn {
  const char* name;
  PPCFunc* orig;
  bool (*native)(PPCContext&, uint8_t*);
  bool header_in_object;  // shape C
  bool r4_defined;        // A2 and C leave r4 = the new cursor; A1 leaves the memcpy's r4
  uint32_t address, bytes;
  uint64_t hash;
  std::atomic<uint8_t> code{0};  // 0 not checked yet, 1 the code it was written from, 2 not (the original runs)
  std::atomic<bool> failed{false};
  std::atomic<uint8_t> ready{0};  // wwe2k14_cmdwrite_direct: code 1, first 256 checked, not failed (cleared on failure)
  std::atomic<uint32_t> guarded{0};
  std::atomic<uint64_t> checks{0}, shadows{0}, declined{0};
};

#define CMDWRITE_FN(ADDR, SHAPE, OP, C, R4, BYTES, HASH) \
  Fn g_##ADDR{"sub_" #ADDR, &__imp__sub_##ADDR, &Write##SHAPE<OP>, C, R4, 0x##ADDR##u, BYTES, HASH};
CMDWRITE_FN(82BB27D8, A1, 21, false, false, 208, 0x85D712A99701E060ull)
CMDWRITE_FN(82C1A998, A1, 35, false, false, 208, 0x51DF5B8DA97C9B9Bull)
CMDWRITE_FN(82BB1CF8, A2, 28, false, true, 216, 0x0A5F85193AE152A4ull)
CMDWRITE_FN(82BB2700, A2, 27, false, true, 216, 0xCF1DDFDE04C86E76ull)
CMDWRITE_FN(82BB20E8, C, 32, true, true, 264, 0x6C980837E6CD537Cull)
CMDWRITE_FN(82BB28A8, C, 22, true, true, 264, 0x45D0DBABE62701BAull)
CMDWRITE_FN(82BB29B0, C, 23, true, true, 264, 0xB7E8C44D4E2D9DDEull)
CMDWRITE_FN(82BB2AB8, C, 24, true, true, 264, 0x20CC4A44FCE5BDC6ull)
CMDWRITE_FN(82BB2BC0, C, 25, true, true, 264, 0x0802A8D83D26810Aull)
CMDWRITE_FN(82C1AA68, C, 36, true, true, 264, 0x529006C3EFCAD1EDull)
CMDWRITE_FN(82C1AB70, C, 37, true, true, 264, 0xDCEF1B41ED1018A9ull)
CMDWRITE_FN(82C1AC78, C, 38, true, true, 264, 0xEC75FBA0E2D10A95ull)
CMDWRITE_FN(82C1AD80, C, 39, true, true, 264, 0x888A0BBD698D2F81ull)
#undef CMDWRITE_FN
Fn* const g_all[] = {&g_82BB27D8, &g_82C1A998, &g_82BB1CF8, &g_82BB2700, &g_82BB20E8, &g_82BB28A8, &g_82BB29B0,
                     &g_82BB2AB8, &g_82BB2BC0, &g_82C1AA68, &g_82C1AB70, &g_82C1AC78, &g_82C1AD80};
constexpr int kFns = int(sizeof(g_all) / sizeof(g_all[0]));

// What a writer writes, from the state before the call: the object (+4, or +0..+23), the command, the record's cursor
// and counter. False: too large to check.
struct Ranges {
  sa2::hot::Region r[4];
  int n = 0;
  size_t Total() const {
    size_t t = 0;
    for (int i = 0; i < n; ++i) t += r[i].len;
    return t;
  }
};
bool RangesOf(const Fn& f, uint8_t* base, const PPCContext& ctx, Ranges& w) {
  const uint32_t n = ctx.r6.u32;
  if (n > (sa2::hot::Writes::kMaxBytes >> 4)) return false;
  const Pre p = Look(base, ctx);
  w.r[w.n++] = {ctx.r3.u32, f.header_in_object ? 24u : 8u};
  w.r[w.n++] = {p.slot, 32 + (n << 4)};
  w.r[w.n++] = {p.rec + 4, 4};
  w.r[w.n++] = {uint32_t((uint32_t(L32(base, p.device + 32) + 6) << 2) + p.rec), 4};
  for (int i = 0; i < w.n; ++i)
    if (uint64_t(w.r[i].addr) + w.r[i].len > 0x100000000ull) return false;
  return true;
}
void Save(uint8_t* base, const Ranges& w, uint8_t* to) {
  for (int i = 0; i < w.n; to += w.r[i].len, ++i) std::memcpy(to, Raw(base, w.r[i].addr), w.r[i].len);
}
void Restore(uint8_t* base, const Ranges& w, const uint8_t* from) {
  for (int i = 0; i < w.n; from += w.r[i].len, ++i) std::memcpy(Raw(base, w.r[i].addr), from, w.r[i].len);
}

std::string CompareRegs(const Fn& f, const PPCContext& a, const PPCContext& b) {
  const PPCRegister* ga[32] = {&a.r0,  &a.r1,  &a.r2,  &a.r3,  &a.r4,  &a.r5,  &a.r6,  &a.r7,  &a.r8,  &a.r9,  &a.r10,
                               &a.r11, &a.r12, &a.r13, &a.r14, &a.r15, &a.r16, &a.r17, &a.r18, &a.r19, &a.r20, &a.r21,
                               &a.r22, &a.r23, &a.r24, &a.r25, &a.r26, &a.r27, &a.r28, &a.r29, &a.r30, &a.r31};
  const PPCRegister* gb[32] = {&b.r0,  &b.r1,  &b.r2,  &b.r3,  &b.r4,  &b.r5,  &b.r6,  &b.r7,  &b.r8,  &b.r9,  &b.r10,
                               &b.r11, &b.r12, &b.r13, &b.r14, &b.r15, &b.r16, &b.r17, &b.r18, &b.r19, &b.r20, &b.r21,
                               &b.r22, &b.r23, &b.r24, &b.r25, &b.r26, &b.r27, &b.r28, &b.r29, &b.r30, &b.r31};
  for (int i = 1; i < 32; ++i) {
    if (i == 2 || i == 12 || (i == 4 && !f.r4_defined)) continue;
    if (ga[i]->u64 != gb[i]->u64) return fmt::format("r{} native={:#018x} original={:#018x}", i, ga[i]->u64, gb[i]->u64);
  }
  if (a.lr != b.lr) return fmt::format("lr native={:#x} original={:#x}", uint64_t(a.lr), uint64_t(b.lr));
  for (int i = 14; i < 32; ++i)  // f0..f31 and v0..v127 are consecutive (sa2_hot_guest.cpp relies on it too)
    if ((&a.f0)[i].u64 != (&b.f0)[i].u64) return fmt::format("f{}", i);
  for (int i = 14; i < 128; ++i) {
    if (i >= 32 && i < 64) continue;  // v32-v63 volatile (the vector memcpy uses v50-v63)
    if (std::memcmp((&a.v0)[i].u8, (&b.v0)[i].u8, 16) != 0) return fmt::format("v{}", i);
  }
  return {};
}

// One checked call: the native on a copy of the registers, its writes captured and rolled back, then the original
// (for real; with `shadow` its writes and registers are rolled back too, and the caller then makes the real call).
void Check(Fn& f, PPCContext& ctx, uint8_t* base, bool shadow) {
  Ranges w;
  if (!RangesOf(f, base, ctx, w)) {
    if (!shadow) f.orig(ctx, base);
    return;
  }
  std::vector<uint8_t> before(w.Total()), native_out(w.Total());
  Save(base, w, before.data());
  const uint32_t hw_before = ctx.fpscr.getcsr();
  const uint32_t csr_before = ctx.fpscr.csr;
  const PPCContext in = ctx;
  PPCContext nat = ctx;
  if (!f.native(nat, base)) {
    f.declined.fetch_add(1, std::memory_order_relaxed);
    if (!shadow) f.orig(ctx, base);
    return;
  }
  Save(base, w, native_out.data());
  Restore(base, w, before.data());
  f.orig(ctx, base);
  std::string diff = CompareRegs(f, nat, ctx);
  size_t off = 0;
  for (int i = 0; i < w.n && diff.empty(); off += w.r[i].len, ++i) {
    const uint8_t* now = Raw(base, w.r[i].addr);
    for (uint32_t k = 0; k < w.r[i].len; ++k) {
      if (now[k] != native_out[off + k]) {
        diff = fmt::format("memory {:#010x} (+{} of {:#010x}+{}) native={:#04x} original={:#04x}", w.r[i].addr + k, k,
                           w.r[i].addr, w.r[i].len, native_out[off + k], now[k]);
        break;
      }
    }
  }
  if (shadow) {  // nothing of the shadow call stays (the cards it zeroed only make Renut look again)
    Restore(base, w, before.data());
    ctx = in;
    ctx.fpscr.setcsr(hw_before);
    ctx.fpscr.csr = csr_before;
  }
  const uint64_t n = (shadow ? f.shadows : f.checks).fetch_add(1, std::memory_order_relaxed) + 1;
  sa2::enh::VerifyCheck();
  if (!diff.empty()) {
    // failed first, then ready (seq_cst, paired with Exec's ready := 1 then failed re-read): never ready while failed.
    const bool was_failed = f.failed.exchange(true, std::memory_order_seq_cst);
    f.ready.store(0, std::memory_order_seq_cst);
    if (!was_failed) {
      sa2::enh::VerifyDifference();
      REXLOG_ERROR("[cmdwrite] DIFFERENCE {}{}: {}; inputs r3={:#x} r4={:#x} r5={:#x} r6={:#x}; the original runs from now on",
                   f.name, shadow ? " (shadow check)" : "", diff, in.r3.u64, in.r4.u64, in.r5.u64, in.r6.u64);
    }
  } else if ((n & (n - 1)) == 0 && n >= 256) {
    REXLOG_INFO("[cmdwrite] {}: {} {}checks, no difference", f.name, n, shadow ? "shadow " : "");
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// The run mode, read once (cvars are loaded before the game's first frame): a byte load a call.
// kDirect: kNative with wwe2k14_cmdwrite_direct (Run's inline path for a ready writer; RunSlow sees it as kNative).
enum : uint8_t { kUninit = 0, kGuest, kNative, kVerify, kAB, kDirect, kStats = 0x80 };
std::atomic<uint8_t> g_mode{kUninit};
uint8_t ReadMode() {
  const bool on = REXCVAR_GET(wwe2k14_native_cmdwrite);
  const bool ab = REXCVAR_GET(wwe2k14_cmdwrite_ab);
  const bool stats = REXCVAR_GET(wwe2k14_cmdwrite_stats);
  uint8_t m = REXCVAR_GET(sa2_cpu_verify) && (on || ab) ? kVerify : ab ? kAB : on ? kNative : kGuest;
  if (m != kGuest || stats)
    REXLOG_INFO("[cmdwrite] command writers: {}{}",
                m == kVerify ? "native, verify (every call checked, plus shadow checks)"
                : m == kAB   ? "native and recompiled in turn, 600 frames each (recompiled in even windows)"
                : m == kNative ? "native (first 256 calls of each checked)"
                               : "recompiled",
                stats ? ", stats" : "");
  if (m == kNative && !stats && REXCVAR_GET(wwe2k14_cmdwrite_direct)) {
    m = kDirect;
    REXLOG_INFO("[cmdwrite] direct: a writer past its 256 checks runs the native inline in its hook");
  }
  if (stats) m |= kStats;
  g_mode.store(m, std::memory_order_relaxed);
  return m;
}
inline uint8_t Mode() {
  const uint8_t m = g_mode.load(std::memory_order_relaxed);
  return m != kUninit ? m : ReadMode();
}

// wwe2k14_cmdwrite_stats: per thread (one slot each, single writer: relaxed loads and stores, no read-modify-write),
// every call counted and one in eight timed; summed every 600 frames.
inline uint64_t Tick() {
#if defined(__aarch64__)
  uint64_t t;
  __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(t));  // (cntvct_el0 traps on Horizon)
  return t;
#else
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}
inline double TicksToMs(double t) {
#if defined(__aarch64__)
  uint64_t hz;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
  return t * 1000.0 / double(hz);
#else
  return t / 1e6;
#endif
}
struct alignas(64) ThreadStats {
  std::atomic<bool> taken{false};
  std::atomic<uint64_t> calls{0}, timed{0}, ticks{0};
  uint64_t seen_calls = 0, seen_timed = 0, seen_ticks = 0;  // the reporter's (one at a time: g_report)
};
constexpr int kThreads = 16;
ThreadStats g_ts[kThreads];
ThreadStats g_ts_shared;  // a 17th thread and beyond: read-modify-writes
thread_local ThreadStats* t_ts = nullptr;
std::atomic<uint64_t> g_window{~uint64_t(0)};
std::atomic<bool> g_report{false};

ThreadStats* Claim() {
  for (ThreadStats& s : g_ts) {
    bool none = false;
    if (s.taken.compare_exchange_strong(none, true, std::memory_order_relaxed)) return t_ts = &s;
  }
  return t_ts = &g_ts_shared;
}

void Report(uint64_t window, uint8_t mode, bool print) {
  const double frames = 600.0;
  if (mode & kStats) {
    const bool native = (mode & 0x7F) == kAB ? (window & 1) != 0 : (mode & 0x7F) != kGuest;
    double calls = 0, ms = 0;
    std::string threads;
    auto take = [&](ThreadStats& s) {
      const uint64_t c = s.calls.load(std::memory_order_relaxed), t = s.timed.load(std::memory_order_relaxed),
                     k = s.ticks.load(std::memory_order_relaxed);
      const uint64_t dc = c - s.seen_calls, dt = t - s.seen_timed, dk = k - s.seen_ticks;
      s.seen_calls = c, s.seen_timed = t, s.seen_ticks = k;
      if (!dc) return;
      calls += double(dc);
      if (dt) ms += TicksToMs(double(dk) * double(dc) / double(dt));
      threads += fmt::format(" {:.0f}", double(dc) / frames);
    };
    for (ThreadStats& s : g_ts) take(s);
    take(g_ts_shared);
    if (print)
      REXLOG_INFO("[cmdwrite] {} writers, window {} ({:.0f} frames): {:.0f} calls a frame, {:.3f} ms a frame ({:.1f} ns "
                  "a call, 1 call in 8 timed); calls a frame per calling thread:{}",
                  native ? "native" : "recompiled", window, frames, calls / frames, ms / frames,
                  calls ? ms * 1e6 / calls : 0.0, threads);
  }
  if ((mode & 0x7F) == kVerify && print) {
    std::string per;
    uint64_t total = 0, shadows = 0, declined = 0;
    int failed = 0;
    for (Fn* f : g_all) {
      const uint64_t c = f->checks.load(std::memory_order_relaxed), s = f->shadows.load(std::memory_order_relaxed);
      const bool bad = f->failed.load(std::memory_order_relaxed);
      total += c, shadows += s, failed += bad, declined += f->declined.load(std::memory_order_relaxed);
      per += fmt::format(" {}={}+{}s{}", f->name + 4, c, s, bad ? "(DIFFERENCE)" : "");
    }
    REXLOG_INFO("[cmdwrite] verify: {} calls and {} shadow calls checked, {} declined, {} writers with a difference;{}",
                total, shadows, declined, failed, per);
  }
}
void Window(uint8_t mode) {
  const uint64_t w = g_sa2_game_frames.load(std::memory_order_relaxed) / 600;
  uint64_t was = g_window.load(std::memory_order_relaxed);
  if (w == was || !g_window.compare_exchange_strong(was, w, std::memory_order_relaxed)) return;
  bool busy = false;
  if (!g_report.compare_exchange_strong(busy, true, std::memory_order_acquire)) return;
  Report(was, mode, was != ~uint64_t(0));  // the first call only takes the baseline
  g_report.store(false, std::memory_order_release);
}

bool CodeOk(Fn& f, uint8_t* base) {
  uint8_t c = f.code.load(std::memory_order_relaxed);
  if (c == 0) [[unlikely]] {
    c = sa2::enh::GuestCodeMatches(base, f.address, f.bytes, f.hash, "wwe2k14_native_cmdwrite") ? 1 : 2;
    f.code.store(c, std::memory_order_relaxed);
  }
  return c == 1;
}

std::atomic<uint32_t> g_shadow_next{0};

void Exec(Fn& f, PPCContext& ctx, uint8_t* base, uint8_t m) {
  if (m == kAB) m = ((g_sa2_game_frames.load(std::memory_order_relaxed) / 600) & 1) ? kNative : kGuest;
  if (m == kGuest || f.failed.load(std::memory_order_relaxed) || !CodeOk(f, base)) {
    f.orig(ctx, base);
  } else if (m == kVerify) {
    if (&f == &g_82BB27D8) {  // the one hook the generated code reaches today: check one other writer on its inputs
      Fn& o = *g_all[1 + g_shadow_next.fetch_add(1, std::memory_order_relaxed) % (kFns - 1)];
      if (!o.failed.load(std::memory_order_relaxed) && CodeOk(o, base)) Check(o, ctx, base, true);
    }
    Check(f, ctx, base, false);
  } else if (f.guarded.load(std::memory_order_relaxed) < 256) [[unlikely]] {
    const uint32_t g = f.guarded.fetch_add(1, std::memory_order_relaxed) + 1;
    Check(f, ctx, base, false);
    if (g == 256 && !f.failed.load(std::memory_order_relaxed)) {
      f.ready.store(1, std::memory_order_seq_cst);  // CodeOk passed above; a late difference in Check clears it
      if (f.failed.load(std::memory_order_seq_cst)) f.ready.store(0, std::memory_order_seq_cst);
      REXLOG_INFO("[cmdwrite] {}: first 256 calls checked, no difference; native from now on", f.name);
    }
  } else if (!f.native(ctx, base)) [[unlikely]] {
    f.declined.fetch_add(1, std::memory_order_relaxed);
    f.orig(ctx, base);
  }
}

[[gnu::noinline]] void RunSlow(Fn& f, PPCContext& ctx, uint8_t* base, uint8_t m) {
  const uint8_t mode = m & 0x7F;
  if (!(m & kStats)) {
    Exec(f, ctx, base, mode);
    if (mode == kVerify) Window(m);
    return;
  }
  ThreadStats* s = t_ts ? t_ts : Claim();
  const bool shared = s == &g_ts_shared;
  uint64_t c;
  if (shared) {
    c = s->calls.fetch_add(1, std::memory_order_relaxed) + 1;
  } else {
    c = s->calls.load(std::memory_order_relaxed) + 1;
    s->calls.store(c, std::memory_order_relaxed);
  }
  if ((c & 7) == 0) {
    const uint64_t t0 = Tick();
    Exec(f, ctx, base, mode);
    const uint64_t dt = Tick() - t0;
    if (shared) {
      s->ticks.fetch_add(dt, std::memory_order_relaxed);
      s->timed.fetch_add(1, std::memory_order_relaxed);
    } else {
      s->ticks.store(s->ticks.load(std::memory_order_relaxed) + dt, std::memory_order_relaxed);
      s->timed.store(s->timed.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
  } else {
    Exec(f, ctx, base, mode);
  }
  if ((c & 255) == 0 || mode == kVerify) Window(m);
}

// N is F.native (Write<shape><op>), a template argument so that the direct path inlines it.
template <Fn& F, bool (*N)(PPCContext&, uint8_t*)>
inline void Run(PPCContext& ctx, uint8_t* base) {
  const uint8_t m = Mode();
  if (m == kGuest) [[likely]] {  // all settings at their defaults: the original, exactly as before
    F.orig(ctx, base);
    return;
  }
  if (m == kDirect) {
    // Exec's kNative tail for a writer whose checks are done (failed false, CodeOk true, guarded >= 256), inline.
    if (F.ready.load(std::memory_order_relaxed)) [[likely]] {
      if (!N(ctx, base)) [[unlikely]] {
        F.declined.fetch_add(1, std::memory_order_relaxed);
        F.orig(ctx, base);
      }
      return;
    }
    RunSlow(F, ctx, base, kNative);
    return;
  }
  RunSlow(F, ctx, base, m);
}

}  // namespace
}  // namespace wwe2k14::cmdwrite

using namespace wwe2k14::cmdwrite;

// sub_82BB27D8 has one override, wwe2k14_stage_prof's counting hook (wwe2k14_stage_prof.cpp), which calls this.
void wwe2k14_cmdwrite_82BB27D8(PPCContext& ctx, uint8_t* base) { Run<g_82BB27D8, &WriteA1<21>>(ctx, base); }

REX_HOOK_RAW(sub_82C1A998) { Run<g_82C1A998, &WriteA1<35>>(ctx, base); }
REX_HOOK_RAW(sub_82BB1CF8) { Run<g_82BB1CF8, &WriteA2<28>>(ctx, base); }
REX_HOOK_RAW(sub_82BB2700) { Run<g_82BB2700, &WriteA2<27>>(ctx, base); }
REX_HOOK_RAW(sub_82BB20E8) { Run<g_82BB20E8, &WriteC<32>>(ctx, base); }
REX_HOOK_RAW(sub_82BB28A8) { Run<g_82BB28A8, &WriteC<22>>(ctx, base); }
REX_HOOK_RAW(sub_82BB29B0) { Run<g_82BB29B0, &WriteC<23>>(ctx, base); }
REX_HOOK_RAW(sub_82BB2AB8) { Run<g_82BB2AB8, &WriteC<24>>(ctx, base); }
REX_HOOK_RAW(sub_82BB2BC0) { Run<g_82BB2BC0, &WriteC<25>>(ctx, base); }
REX_HOOK_RAW(sub_82C1AA68) { Run<g_82C1AA68, &WriteC<36>>(ctx, base); }
REX_HOOK_RAW(sub_82C1AB70) { Run<g_82C1AB70, &WriteC<37>>(ctx, base); }
REX_HOOK_RAW(sub_82C1AC78) { Run<g_82C1AC78, &WriteC<38>>(ctx, base); }
REX_HOOK_RAW(sub_82C1AD80) { Run<g_82C1AD80, &WriteC<39>>(ctx, base); }
