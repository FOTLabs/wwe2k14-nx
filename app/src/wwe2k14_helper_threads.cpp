// wwe2k14 (2026-11-08): the priority of the helper threads the main thread waits on (wwe2k14_helper_boost).
//
// Every guest thread runs at Horizon priority 0x3B (59). Cores 1-3 carry ~260 % of guest load at that priority in
// gameplay (the Direct3D thread ~50 %, a ~33 % thread, physics ~28 %, audio ~16 %), and Horizon only preempts
// equal-priority threads on a 10 ms tick (cores 0-2, priority 59): a helper woken by the main thread can wait behind a
// busy peer for milliseconds before it runs. Console41b's main thread waited ~0.9 ms a frame on the rope thread
// (group 24, sub_825D0438), though the rope simulation needs ~0.9 ms of CPU and is kicked ~2 ms before group 24.
//
// The helpers (each named in wwe2k14_helper_boost, comma-separated; their thread entry functions hooked here):
//   rope     the ring rope thread ("BaneRopeThread"; entry sub_824FAF80, loop sub_824FAF10)
//   jobs     the job list's worker (entry sub_82C3B640 for a non-inline job: the render task groups' second thread)
//   physics  the physics fork-join worker (entry sub_82506A50; the main thread waits on it in sub_825051A8)
// A boosted helper gets wwe2k14_helper_priority (above the 0x3B peers, below audio 0x2B and the render thread 0x2C)
// and the core mask wwe2k14_helper_mask (default 0xE: off core 0, the main thread's, so it never preempts it there).
// Each helper's entry is logged with its result either way.
#include <cstdint>
#include <cstring>
#include <string>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>
#include <rex/system/xmemory.h>

#ifdef __SWITCH__
#include <switch.h>
extern "C" bool RexSwitchSetCurrentThreadPriorityOk(int priority);
#endif

REXCVAR_DEFINE_STRING(wwe2k14_helper_boost, "", "WWE2K14",
                      "Helper threads the main thread waits on, raised above their 0x3B peers (comma-separated: rope, "
                      "jobs, physics)");
REXCVAR_DEFINE_INT32(wwe2k14_helper_priority, 0x3A, "WWE2K14", "Horizon priority of a boosted helper thread");
REXCVAR_DEFINE_INT32(wwe2k14_helper_mask, 0xE, "WWE2K14", "Core mask of a boosted helper thread (0 = unchanged)");

REX_EXTERN(__imp__sub_824FAF80);
REX_EXTERN(__imp__sub_82C3B640);
REX_EXTERN(__imp__sub_82506A50);

namespace {

bool Named(const char *helper) {
  const std::string list = "," + REXCVAR_GET(wwe2k14_helper_boost) + ",";
  return list.find("," + std::string(helper) + ",") != std::string::npos;
}

// On the helper's own thread, at its entry.
void Boost(const char *helper) {
  if (!Named(helper)) {
    REXLOG_INFO("[helpers] {} thread started (not boosted)", helper);
    return;
  }
#ifdef __SWITCH__
  const int priority = REXCVAR_GET(wwe2k14_helper_priority);
  const uint32_t mask = uint32_t(REXCVAR_GET(wwe2k14_helper_mask)) & 0xF;
  const bool prio_ok = RexSwitchSetCurrentThreadPriorityOk(priority);
  bool mask_ok = true;
  if (mask) {
    const Handle h = threadGetCurHandle() ? threadGetCurHandle() : CUR_THREAD_HANDLE;
    mask_ok = R_SUCCEEDED(svcSetThreadCoreMask(h, -1, mask));
    if (!mask_ok) mask_ok = R_SUCCEEDED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, mask));
  }
  REXLOG_INFO("[helpers] {} thread boosted: priority {:#x} ({}), core mask {:#x} ({})", helper, priority,
              prio_ok ? "ok" : "FAILED", mask, mask ? (mask_ok ? "ok" : "FAILED") : "unchanged");
#else
  REXLOG_INFO("[helpers] {} thread started (boost is Switch only)", helper);
#endif
}

uint32_t Load(uint8_t *base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, rex::memory::GuestPtr<const uint8_t *>(base, a), 4);
  return __builtin_bswap32(v);
}

}  // namespace

REX_HOOK_RAW(sub_824FAF80) {
  Boost("rope");
  __imp__sub_824FAF80(ctx, base);
}

// r3: the job; +28 its inline flag (an inline job returns at once: it runs on the thread that runs the list).
REX_HOOK_RAW(sub_82C3B640) {
  if (!Load(base, ctx.r3.u32 + 28)) Boost("jobs");
  __imp__sub_82C3B640(ctx, base);
}

REX_HOOK_RAW(sub_82506A50) {
  Boost("physics");
  __imp__sub_82506A50(ctx, base);
}
