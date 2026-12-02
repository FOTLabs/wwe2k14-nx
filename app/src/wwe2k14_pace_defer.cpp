// wwe2k14 (2026-11-08): the vblank pacer's sleep after the frame barrier's release (wwe2k14_pace_after_release).
//
// WWE 2K14's Direct3D thread runs a per-frame barrier (its loop sub_82BB5CC0): it interprets the frame's commands,
// waits until every registered thread (the main thread through sub_82260588, and the worker threads) has arrived
// (sub_82C3BAE0; they wait in sub_82C3BC60), runs an exclusive section while they are all parked, and releases them
// (sub_82C3BB38). D3DDevice_Swap runs in that exclusive section (sub_82BA84E8 -> sub_82C227E8), and with it Renut's
// vblank pacer (sa2::renut::PaceSwap), which sleeps there: console40 had it at 2-8 % of the Direct3D thread's time in
// gameplay at 52-55 fps (0.4-1.5 ms a frame), every guest thread parked for it, the main thread (the frame's critical
// path) included.
//
// Here the sleep is taken right after the release instead, on the Direct3D thread alone: it still sleeps once a loop
// (the game stays paced to the display), and the main thread builds its next frame meanwhile. A deferred sleep not yet
// taken when the next Swap comes is taken there first, so none is lost.
#include <atomic>
#include <cstdint>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/ppc/context.h>

#include "renut_engine/gpu/sa2_renut_pacing.h"
#include "wwe2k14_physics_boost.h"  // wwe2k14 (2026-11-15): SwapWaitAfterRelease
#include "wwe2k14_stage_prof.h"

REXCVAR_DEFINE_BOOL(wwe2k14_pace_after_release, false, "WWE2K14",
                    "The vblank pacer's sleep after the Direct3D thread's frame barrier releases the game threads, not "
                    "inside it (the main thread then builds its next frame meanwhile)");

REX_EXTERN(__imp__sub_82C3BB38);

namespace wwe2k14 {

namespace {

std::atomic<uint32_t> g_pending{0};  // the Swap's device, its pacing not yet taken

void Pace(uint32_t device_va) {
  const bool timed = stageprof::On();
  const uint64_t t0 = timed ? stageprof::Ticks() : 0;
  sa2::renut::PaceSwap(device_va);
  if (timed) stageprof::AddPace(stageprof::Ticks() - t0);
}

}  // namespace

void PaceAtSwap(uint32_t device_va) {
  static const bool defer = REXCVAR_GET(wwe2k14_pace_after_release);
  if (const uint32_t late = g_pending.exchange(0)) Pace(late);  // a release never came: taken now
  if (!defer || !device_va) return Pace(device_va);
  g_pending.store(device_va);
}

}  // namespace wwe2k14

REX_HOOK_RAW(sub_82C3BB38) {
  __imp__sub_82C3BB38(ctx, base);
  if (const uint32_t device_va = wwe2k14::g_pending.exchange(0)) wwe2k14::Pace(device_va);
  // wwe2k14 (2026-11-15, wwe2k14_swap_wait_late): the rest of the Swap's wait for the render thread (the frame before's
  // present), on the Direct3D thread alone, before it plays the next list.
  wwe2k14::physboost::SwapWaitAfterRelease();
}
