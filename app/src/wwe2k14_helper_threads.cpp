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

#include "wwe2k14_physics_boost.h"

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

// On the helper's own thread, at its entry. Its handle, original priority/mask and boost are registered with
// wwe2k14_physics_boost.cpp (the in-run A/B, wwe2k14_helper_boost_ab, and the physics worker's core 0 lend).
void Boost(const char *helper) {
  const bool named = Named(helper);
#ifdef __SWITCH__
  const Handle cur = threadGetCurHandle();
  s32 orig_priority = 0x3B, preferred = -1;
  u64 orig_mask = 0;
  if (cur) {
    svcGetThreadPriority(&orig_priority, cur);
    svcGetThreadCoreMask(&preferred, &orig_mask, cur);
  }
  const int priority = REXCVAR_GET(wwe2k14_helper_priority);
  const uint32_t mask = uint32_t(REXCVAR_GET(wwe2k14_helper_mask)) & 0xF;
  bool prio_ok = false;
  if (named) {
    prio_ok = RexSwitchSetCurrentThreadPriorityOk(priority);
    bool mask_ok = true;
    if (mask) {
      const Handle h = cur ? cur : CUR_THREAD_HANDLE;
      mask_ok = R_SUCCEEDED(svcSetThreadCoreMask(h, -1, mask));
      if (!mask_ok) mask_ok = R_SUCCEEDED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, mask));
    }
    REXLOG_INFO("[helpers] {} thread boosted: priority {:#x} ({}), core mask {:#x} ({})", helper, priority,
                prio_ok ? "ok" : "FAILED", mask, mask ? (mask_ok ? "ok" : "FAILED") : "unchanged");
  } else {
    REXLOG_INFO("[helpers] {} thread started (not boosted)", helper);
  }
  if (cur)
    wwe2k14::physboost::RegisterHelper(helper, uint32_t(cur), int(orig_priority), uint32_t(orig_mask) & 0xF,
                                       named && prio_ok, priority, mask ? mask : uint32_t(orig_mask) & 0xF);
  else
    REXLOG_WARN("[helpers] {} thread: no handle, not registered for the A/B or the core 0 lend", helper);
#else
  REXLOG_INFO("[helpers] {} thread started (boost is Switch only)", helper);
  wwe2k14::physboost::RegisterHelper(helper, 0, 0x3B, 0, false, 0x3B, 0);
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

// wwe2k14 (2026-11-20, side-session note j-console93-crash-audio.md): audio skips in movies. The host pipeline and the
// guest client callback deliver every frame (console93: 0 requests without data, 0 silent gaps in any movie window),
// so the skip is upstream of the guest mix: Bink 2's sound thread ("Bink Snd", entry sub_8359C230, created by RAD's
// thread wrapper sub_835C31C8 with priority 0 = the 0x3B of every guest thread) fills the movie's XAudio2 voice
// (binkxa2.cpp). While a movie plays the game loads its menus under it (main thread hitches of 100-300 ms, loader
// threads busy) and Horizon time-slices the 0x3B threads 10 ms at a time, so the Bink sound thread can sit runnable
// for tens of ms and the movie voice runs dry. It wakes, refills and sleeps (little CPU): raising it above its 0x3B
// peers lets it preempt them. 0 = unchanged.
REXCVAR_DEFINE_INT32(wwe2k14_bink_snd_priority, 0, "WWE2K14",
                     "Horizon priority of Bink 2's audio feeders: its sound thread (sub_8359C230) and its IO thread "
                     "(sub_83599FE8, which services a streamed movie's sound between its reads); 0 = unchanged (0x3B), "
                     "clamped to 0x2D-0x3B (below the render and audio threads)");
// 2026-11-20 (console94): the sound thread alone was not enough. BinkOpen (sub_8359CC10) starts "Bink Snd" only
// when the file layer has no background thread; a streamed movie (the title movie, the WM30 previews) gets "Bink IO"
// (sub_8359A6B0 -> sub_835C31C8, entry sub_83599FE8) instead, which reads the file AND services the sound - also at
// 0x3B. Bink's own priority calls after creation (sub_835C2B20 -> SetThreadPriority) are no-ops here
// (ignore_thread_priorities), so the value set at entry holds.
REX_EXTERN(__imp__sub_8359C230);
REX_EXTERN(__imp__sub_83599FE8);
namespace {
void BinkBoost(const char *which) {
  const int want = REXCVAR_GET(wwe2k14_bink_snd_priority);
  if (!want) return;
  const int priority = want < 0x2D ? 0x2D : (want > 0x3B ? 0x3B : want);
#ifdef __SWITCH__
  const bool ok = RexSwitchSetCurrentThreadPriorityOk(priority);
#else
  const bool ok = false;
#endif
  REXLOG_INFO("[helpers] Bink {} thread started: priority {:#x} ({})", which, priority, ok ? "ok" : "FAILED");
}
}  // namespace
REX_HOOK_RAW(sub_8359C230) {
  BinkBoost("sound");
  __imp__sub_8359C230(ctx, base);
}
REX_HOOK_RAW(sub_83599FE8) {
  BinkBoost("IO");
  __imp__sub_83599FE8(ctx, base);
}
