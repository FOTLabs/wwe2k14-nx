// WWE 2K14 (2026-11-07) - the runtime of the native replacements of hot guest functions (the hooks' guard, counters and
// slots), restored from sa2-nx's sa2_hot_guest.cpp (f0cb1cfe^) without SA2's own hooks. WWE 2K14's copies are the bulk
// ones: tools/localize_native.py --bulk app/src/cpu/hot/localized_bulk.txt writes their hooks
// (app/generated/hot/localized_bulk_hooks_<N>.inc, compiled by sa2_hot_bulk_<N>.cpp), each a localized copy of the
// recompiled function (its own operations, exact by construction) with its key sa2_cpu_native_sub_<ADDR>.
// The list: the maths library and memcpy, ranked by the console profile of a 1v1 (console28) over all guest threads.
//
// What follows is sa2-nx's text, unchanged. (g_banjo_store_cards is defined in sa2_compat.cpp for this game.)
#include "sa2_hot_prelude.h"

#include <algorithm>
#include <string>
#include <vector>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/logging.h>

REXCVAR_DEFINE_BOOL(sa2_cpu_verify, false, "SA2 enhancements",
                    "Verify mode: every call of a native replacement runs both versions and compares them (slow; "
                    "'[verify]' lines report the checks and differences), and the renderer's self-checks check every "
                    "use")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(sa2_hot_guard_calls, 256, "SA2 enhancements",
                     "Native replacements: the first N calls of each thread are checked against the recompiled original")
    .range(0, 1000000000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(sa2_hot_guard_period, 4096, "SA2 enhancements",
                     "Native replacements: after the first N calls every P-th call is checked (rounded to a power of two)")
    .range(1, 1 << 24)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace sa2::hot {

SA2_ENHANCEMENT(g_counter_shared, sa2_cpu_hook_counter_shared, sa2::enh::kCpu, true,
                "Native replacements: one relaxed call counter per hook shared by all threads instead of a thread_local "
                "one (on the Switch every thread_local access is a call to __aarch64_read_tp, on every hooked call)");

SA2_ENHANCEMENT(g_counter_ctx, sa2_cpu_hook_counter_ctx, sa2::enh::kCpu, true,
                "Native replacements: each hook's call counter lives in the calling thread's own context "
                "(PPCContext::host_counters) instead of one counter shared by all threads: no store into a cache line "
                "every calling thread pulls to its core, and still no thread_local (sasrt-nx's, 2026-10-12)");

void TakeCtxSlot(std::atomic<uint8_t>& slot) {
  if (slot.load(std::memory_order_relaxed) != kNoSlot) return;
  static std::atomic<uint32_t> next_slot{0};
  const uint32_t s = next_slot.fetch_add(1, std::memory_order_relaxed);
  uint8_t none = kNoSlot;
  slot.compare_exchange_strong(none, s < kCtxSlots ? uint8_t(s) : kSlotsFull, std::memory_order_relaxed);
}

void InitHook(Hook& h, uint8_t* base) {
  // May run on several threads at once for the first call: every writer stores the same values.
  TakeCtxSlot(h.slot);
  bool on = h.key->active;
  if (on && !sa2::enh::GuestCodeMatches(base, h.code_address, h.code_bytes, h.code_hash, h.key->key)) on = false;
  const bool verify = REXCVAR_GET(sa2_cpu_verify);
  const uint32_t guard_calls = verify ? 0xFFFFFFFFu : uint32_t(std::max(0, REXCVAR_GET(sa2_hot_guard_calls)));
  const uint32_t period = uint32_t(std::max(1, REXCVAR_GET(sa2_hot_guard_period)));
  uint32_t p2 = 1;
  while (p2 < period) p2 <<= 1;
  h.guard_calls = guard_calls;
  h.period_mask = p2 - 1;
  if (on && h.state.load(std::memory_order_relaxed) == kUninit) {
    if (verify) {
      REXLOG_INFO("[hot] {} ({}): native replacement ON, verify mode (every call checked)", h.name, h.key->key);
    } else {
      REXLOG_INFO("[hot] {} ({}): native replacement ON (guard: first {} calls, then 1 in {})", h.name, h.key->key,
                  guard_calls, p2);
    }
  }
  h.state.store(on ? kOn : kOff, std::memory_order_release);
}

namespace {

const PPCRegister* Gpr(const PPCContext& c, int n) {
  switch (n) {
#define G(i) case i: return &c.r##i;
    G(0) G(1) G(2) G(3) G(4) G(5) G(6) G(7) G(8) G(9) G(10) G(11) G(12) G(13) G(14) G(15) G(16) G(17) G(18) G(19)
    G(20) G(21) G(22) G(23) G(24) G(25) G(26) G(27) G(28) G(29) G(30) G(31)
#undef G
  }
  return nullptr;
}
const PPCRegister* Fpr(const PPCContext& c, int n) { return &c.f0 + n; }       // f0..f31 are consecutive
const PPCVRegister* Vr(const PPCContext& c, int n) { return &c.v0 + n; }       // v0..v127 are consecutive
const PPCCRRegister* Cr(const PPCContext& c, int n) { return &c.cr0 + n; }     // cr0..cr7 are consecutive

// First difference between the native result (a) and the original (b), or an empty string.
std::string CompareRegs(Cmp cmp, const PPCContext& a, const PPCContext& b) {
  const bool all = CmpAll(cmp);
  const bool nan = CmpNaN(cmp);
  const bool ret_fp = cmp != Cmp::kReturnInt && cmp != Cmp::kReturnIntNaN;  // f1 / v1: a float return value
  for (int i = 0; i < 32; ++i) {
    const bool want = all || i == 1 || i == 3 || i >= 13;
    if (want && Gpr(a, i)->u64 != Gpr(b, i)->u64)
      return fmt::format("r{} native={:#018x} original={:#018x}", i, Gpr(a, i)->u64, Gpr(b, i)->u64);
  }
  for (int i = 0; i < 32; ++i) {
    const bool want = all || (ret_fp && i == 1) || i >= 14;
    const uint64_t x = Fpr(a, i)->u64, y = Fpr(b, i)->u64;
    if (want && x != y && !(nan && IsNaN64(x) && IsNaN64(y)))
      return fmt::format("f{} native={:#018x} original={:#018x}", i, x, y);
  }
  for (int i = 0; i < 128; ++i) {
    const bool want = all || (ret_fp && i == 1) || (i >= 14 && i < 32) || i >= 64;
    bool differ = want && std::memcmp(Vr(a, i)->u8, Vr(b, i)->u8, 16) != 0;
    if (differ && nan) {
      differ = false;
      for (int k = 0; k < 4; ++k) {
        const uint32_t x = Vr(a, i)->u32[k], y = Vr(b, i)->u32[k];
        if (x != y && !(IsNaN32(x) && IsNaN32(y))) differ = true;
      }
    }
    if (differ) {
      const auto* x = Vr(a, i)->u32;
      const auto* y = Vr(b, i)->u32;
      return fmt::format("v{} native={:08x}{:08x}{:08x}{:08x} original={:08x}{:08x}{:08x}{:08x}", i, x[0], x[1], x[2],
                         x[3], y[0], y[1], y[2], y[3]);
    }
  }
  if (all) {
    for (int i = 0; i < 8; ++i)
      if (Cr(a, i)->raw() != Cr(b, i)->raw())
        return fmt::format("cr{} native={:x} original={:x}", i, Cr(a, i)->raw(), Cr(b, i)->raw());
    if (a.ctr.u64 != b.ctr.u64) return fmt::format("ctr native={:#x} original={:#x}", a.ctr.u64, b.ctr.u64);
    if (a.xer.so != b.xer.so || a.xer.ov != b.xer.ov || a.xer.ca != b.xer.ca) return "xer";
    if (a.reserved.u64 != b.reserved.u64) return "reserved";
    if (a.lr != b.lr) return fmt::format("lr native={:#x} original={:#x}", a.lr, b.lr);
  }
  // Only the guest-visible bits (rounding, flush): host sticky exception flags (x86 MXCSR) may differ harmlessly.
  constexpr uint32_t kGuest = rex::ppc::FPSCRRegister::GuestMask;
  if ((a.fpscr.csr & kGuest) != (b.fpscr.csr & kGuest))
    return fmt::format("fpscr.csr native={:#x} original={:#x}", a.fpscr.csr, b.fpscr.csr);
  return {};
}

}  // namespace

void Check(Hook& h, PPCContext& ctx, uint8_t* base) {
  Writes w;
  h.writes(ctx, base, w);
  if (w.overflow) {  // cannot verify: do not trust the native version for this call
    h.orig(ctx, base);
    return;
  }
  size_t total = 0;
  for (int i = 0; i < w.n; ++i) total += w.r[i].len;
  std::vector<uint8_t> before(total), native_out(total);
  size_t off = 0;
  for (int i = 0; i < w.n; ++i) {
    std::memcpy(before.data() + off, Raw(base, w.r[i].addr), w.r[i].len);
    off += w.r[i].len;
  }
  // The declared inputs outside the written ranges (Writes::Read), as they are before either run reads them.
  uint8_t reads_before[Writes::kMaxReads * Writes::kMaxReadBytes];
  size_t reads_total = 0;
  for (int i = 0; i < w.n_in; ++i) {
    std::memcpy(reads_before + reads_total, Raw(base, w.in[i].addr), w.in[i].len);
    reads_total += w.in[i].len;
  }
  const uint32_t hw_before = ctx.fpscr.getcsr();
  const uint32_t csr_before = ctx.fpscr.csr;
  const PPCContext in = ctx;  // inputs for the report
  PPCContext nat = ctx;
  if (!h.native(nat, base)) {  // declined: the original runs, nothing to compare
    h.orig(ctx, base);
    return;
  }
  const uint32_t hw_native = nat.fpscr.getcsr();
  off = 0;
  for (int i = 0; i < w.n; ++i) {
    std::memcpy(native_out.data() + off, Raw(base, w.r[i].addr), w.r[i].len);
    std::memcpy(Raw(base, w.r[i].addr), before.data() + off, w.r[i].len);  // roll back
    off += w.r[i].len;
  }
  ctx.fpscr.setcsr(hw_before);
  ctx.fpscr.csr = csr_before;
  h.orig(ctx, base);  // the call for real
  const uint32_t hw_orig = ctx.fpscr.getcsr();

  // The native result (registers n, hardware FPCR hw_n, written bytes n_out) against the original's (ctx, memory now).
  auto compare = [&](const PPCContext& n, uint32_t hw_n, const std::vector<uint8_t>& n_out) {
    std::string diff = CompareRegs(h.cmp, n, ctx);
    if (diff.empty() && (hw_n & rex::ppc::FPSCRRegister::GuestMask) != (hw_orig & rex::ppc::FPSCRRegister::GuestMask))
      diff = fmt::format("hardware FPCR native={:#x} original={:#x}", hw_n, hw_orig);
    if (!diff.empty()) return diff;
    size_t off = 0;
    for (int i = 0; i < w.n && diff.empty(); ++i) {
      const uint8_t* now = Raw(base, w.r[i].addr);
      for (uint32_t k = 0; k < w.r[i].len; ++k) {
        if (now[k] != n_out[off + k]) {
          if (CmpNaN(h.cmp) && k / 4 * 4 + 4 <= w.r[i].len) {  // a float NaN word on both sides is equal
            const uint32_t q = k / 4 * 4;
            uint32_t x, y;
            std::memcpy(&x, n_out.data() + off + q, 4);
            std::memcpy(&y, now + q, 4);
            if (IsNaN32(__builtin_bswap32(x)) && IsNaN32(__builtin_bswap32(y))) {
              k = q + 3;
              continue;
            }
          }
          diff = fmt::format("memory {:#010x} (+{} of range {:#010x}+{}) native={:#04x} original={:#04x}",
                             w.r[i].addr + k, k, w.r[i].addr, w.r[i].len, n_out[off + k], now[k]);
          break;
        }
      }
      off += w.r[i].len;
    }
    return diff;
  };
  std::string diff = compare(nat, hw_native, native_out);
  // wwe2k14 (console83): sub_82C32A88 still tripped once (10:37:54, an output mantissa byte 0x2a vs 0x11) with the
  // native op for op the generated code's: its matrix (r4, not a written range) was rewritten by another thread
  // between the native's read and the original's, and again before the retry's (which reads it later still: any
  // preemption of this thread in between makes that likely). With declared inputs the verdict uses one snapshot:
  // taken before the native, compared again after the original; unchanged = both runs read exactly those bytes and
  // a difference is real (the retry below still runs, for races inside the written ranges); changed = the runs read
  // different inputs: not counted, the original's result stands, native stays on.
  if (!diff.empty() && w.n_in > 0) {
    size_t roff = 0;
    bool moved = false;
    for (int i = 0; i < w.n_in && !moved; ++i) {
      moved = std::memcmp(reads_before + roff, Raw(base, w.in[i].addr), w.in[i].len) != 0;
      roff += w.in[i].len;
    }
    if (moved) {
      REXLOG_WARN("[hot] {} ({}): inputs read changed during a check ({}); not counted, native stays on", h.name,
                  h.key->key, diff);
      diff.clear();
    }
  }
  // wwe2k14 (2026-11-14): one retry before a difference counts. The native reads the inputs first and the original
  // reads them again afterwards: another guest thread writing them in between makes the two runs see different inputs
  // (console78: sub_82296630 on the helper jobs thread, the same call r4=0xa4c217c0 r5=0xa4c21800 in two runs, v2
  // element 1 native -x then 0, original +x both times; the native's own result did not repeat, so its inputs moved).
  // The retry runs the native again from the same register inputs on the memory the original has just read, then puts
  // the original's written bytes and hardware mode back. A real difference repeats (a native is deterministic for
  // given inputs); an input inside a written range that another thread changed still differs: still reported.
  // wwe2k14 (console82): the retry starts from the written ranges as they were before the call (what the original
  // read there), not the original's output: sub_82C32A88 works in place (vector in and out at r3), so a retry over
  // the original's output always differed and an input race on its matrix (r4) was reported as a DIFFERENCE (r10 =
  // the result's second doubleword: z,w 12.0 vs 1.0 at 00:22:38, its only difference).
  if (!diff.empty()) {
    std::vector<uint8_t> orig_out(total), retry_out(total);
    off = 0;
    for (int i = 0; i < w.n; ++i) {
      std::memcpy(orig_out.data() + off, Raw(base, w.r[i].addr), w.r[i].len);
      std::memcpy(Raw(base, w.r[i].addr), before.data() + off, w.r[i].len);  // the inputs the original read
      off += w.r[i].len;
    }
    PPCContext nat2 = in;
    nat2.fpscr.setcsr(hw_before);
    nat2.fpscr.csr = csr_before;
    const bool ran = h.native(nat2, base);
    const uint32_t hw_native2 = nat2.fpscr.getcsr();
    off = 0;
    for (int i = 0; i < w.n; ++i) {
      std::memcpy(retry_out.data() + off, Raw(base, w.r[i].addr), w.r[i].len);
      std::memcpy(Raw(base, w.r[i].addr), orig_out.data() + off, w.r[i].len);  // the original's bytes back
      off += w.r[i].len;
    }
    ctx.fpscr.setcsr(hw_orig);  // the hardware mode the original left
    if (ran && compare(nat2, hw_native2, retry_out).empty()) {
      REXLOG_WARN("[hot] {} ({}): inputs changed during a check ({}); the retry matched, native stays on", h.name,
                  h.key->key, diff);
      diff.clear();
    }
  }
  const uint64_t n = h.checks.fetch_add(1, std::memory_order_relaxed) + 1;
  sa2::enh::VerifyCheck();
  if (!diff.empty()) {
    h.failed.store(true, std::memory_order_relaxed);
    sa2::enh::VerifyDifference();
    REXLOG_ERROR(
        "[hot] DIFFERENCE {} ({}): {}; inputs r3={:#x} r4={:#x} r5={:#x} r6={:#x} r7={:#x} f1={:#x} f2={:#x} "
        "f3={:#x}; native replacement switched off for the rest of the run",
        h.name, h.key->key, diff, in.r3.u64, in.r4.u64, in.r5.u64, in.r6.u64, in.r7.u64, in.f1.u64, in.f2.u64,
        in.f3.u64);
  } else if (n == 4096 || n == (1u << 20)) {
    REXLOG_INFO("[hot] {} ({}): {} checks, no difference", h.name, h.key->key, n);
  }
}

}  // namespace sa2::hot

// wwe2k14 (2026-11-08): the XDK's shader float-constant writers, byte-identical to SA2's (the same code hashes): the
// native upload (hot/n_d3d_constants.h, one copy and the dirty mask's 'or'), guarded as in SA2. Console profile
// (console36): sub_82CB0658 was 7.7 % of the Direct3D thread, which the main thread waits for at every frame.
#include "hot/n_d3d_constants.h"
namespace sa2::hot::n_82CB0730 {
inline bool Native(PPCContext& ctx, uint8_t* base) { return d3d_constants::Upload(ctx, base, 376, 8); }
inline void Writes(const PPCContext& c, const uint8_t*, sa2::hot::Writes& w) { d3d_constants::WritesOf(c, w, 376, 8); }
}  // namespace sa2::hot::n_82CB0730
namespace sa2::hot::n_82CB0658 {
inline bool Native(PPCContext& ctx, uint8_t* base) { return d3d_constants::Upload(ctx, base, 120, 0); }
inline void Writes(const PPCContext& c, const uint8_t*, sa2::hot::Writes& w) { d3d_constants::WritesOf(c, w, 120, 0); }
}  // namespace sa2::hot::n_82CB0658
SA2_HOT_HOOK(82CB0730, sa2_cpu_native_d3d_constants_a, "Native Direct3D constant upload (sub_82CB0730, constants 376+): one copy",
             sa2::hot::n_82CB0730, &sa2::hot::n_82CB0730::Writes, sa2::hot::Cmp::kReturn, 216, 0xA97944CBFFA1143Aull)
SA2_HOT_HOOK(82CB0658, sa2_cpu_native_d3d_constants_b, "Native Direct3D constant upload (sub_82CB0658, constants 120+): one copy",
             sa2::hot::n_82CB0658, &sa2::hot::n_82CB0658::Writes, sa2::hot::Cmp::kReturn, 216, 0x9C7F63BCBF9EE982ull)

// wwe2k14 (2026-11-13): hand-written natives of the hot vector-maths leaves (hot/wwe2k14_math.h: each function's own
// operations with the generated helpers, values in host registers instead of the context and guest stack round trips;
// every register and stack byte the original leaves is written, so the guard compares everything, NaN payloads
// excepted). Console76 profile: main 2.7 + 1.9 + 1.4 + 0.8 %, the skinning worker 13.9 % (82C32A88) + 8.8 % + 4.5 %.
// Off in code, on in sa2_switch.toml. These functions were bulk localized copies (localized_bulk.txt): their copies'
// hooks expand to nothing (SA2_HAND_NATIVE_<ADDR>, sa2_hot_guest.h) and tools/localize_native.py leaves them out of the
// bulk list (it reads the SA2_HOT_HOOK lines of this file). sub_82296630 had no hook: the generated code calls
// __imp__sub_82296630 directly (tools/direct_calls.py) until tools/post_codegen.py runs again.
#include "hot/wwe2k14_math.h"
SA2_HOT_HOOK_DEFAULT(825D0618, sa2_cpu_native_math_sincos, false,
                     "Native sincos (sub_825D0618): the VMX polynomial without the guest stack round trips",
                     sa2::hot::math_825D0618, &sa2::hot::math_825D0618::Writes, sa2::hot::Cmp::kAllNaN, 344,
                     0x07B1D2CB678D2570ull)
SA2_HOT_HOOK_DEFAULT(82296630, sa2_cpu_native_math_mat4_mul, false,
                     "Native 4x4 matrix multiply (sub_82296630): VMX in host registers",
                     sa2::hot::math_82296630, &sa2::hot::math_82296630::Writes, sa2::hot::Cmp::kAllNaN, 192,
                     0x57FFEC64D909AF08ull)
SA2_HOT_HOOK_DEFAULT(82C32A88, sa2_cpu_native_math_vec4_mat4, false,
                     "Native vec4 x mat4 (sub_82C32A88): no stack transpose, no __savefpr/__restfpr calls",
                     sa2::hot::math_82C32A88, &sa2::hot::math_82C32A88::Writes, sa2::hot::Cmp::kAllNaN, 312,
                     0xEC00FDF873FB4928ull)
SA2_HOT_HOOK_DEFAULT(82C32BC0, sa2_cpu_native_math_vec4_mat4_b, false,
                     "Native vec4 x mat4 (sub_82C32BC0, vector in r5): no stack transpose, no __savefpr/__restfpr calls",
                     sa2::hot::math_82C32BC0, &sa2::hot::math_82C32BC0::Writes, sa2::hot::Cmp::kAllNaN, 312,
                     0x3024BD715BE8B26Aull)
SA2_HOT_HOOK_DEFAULT(82C32DE0, sa2_cpu_native_math_rot_y, false,
                     "Native rotation matrix about Y (sub_82C32DE0) with the sincos inline",
                     sa2::hot::math_82C32DE0, &sa2::hot::math_82C32DE0::Writes, sa2::hot::Cmp::kAllNaN, 232,
                     0xE931D7B80FB10C04ull)
SA2_HOT_HOOK_DEFAULT(82C32EC8, sa2_cpu_native_math_rot_z, false,
                     "Native rotation matrix about Z (sub_82C32EC8) with the sincos inline",
                     sa2::hot::math_82C32EC8, &sa2::hot::math_82C32EC8::Writes, sa2::hot::Cmp::kAllNaN, 232,
                     0xEB70A12F6D6F56B5ull)
