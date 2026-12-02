// wwe2k14 (2026-11-13): the helper-thread boost made measurable in one run, core 0 lent to the physics worker while
// the main thread waits for it, and the main thread's job waits split by caller. See wwe2k14_physics_boost.cpp.
#pragma once

#include <cstdint>

namespace wwe2k14::physboost {

// What the main thread is inside when it waits in sub_82261F38 (the job events).
enum Tag : uint8_t { kTagNone, kPhysA, kPhysC, kRope, kSkin, kList, kTags };

// Sets the calling thread's wait tag for its lifetime (nested scopes restore the outer one). Nothing when neither
// wwe2k14_stage_prof nor wwe2k14_physics_core0 is set.
struct TagScope {
  uint8_t prev;
  bool on;
  explicit TagScope(uint8_t tag);
  ~TagScope();
};

// A helper thread at its entry, on its own thread (wwe2k14_helper_threads.cpp): its handle, its priority and core
// mask before any boost, whether it was boosted and to what.
void RegisterHelper(const char *name, uint32_t handle, int orig_priority, uint32_t orig_mask, bool boosted,
                    int boost_priority, uint32_t boost_mask);

// Around every sub_82261F38 call (wwe2k14_stage_prof.cpp's hook; obj = r3 at entry, outermost = not inside another
// timed main-thread wait). WaitExit only when WaitEnter returned true.
bool WaitEnter(uint32_t obj, uint8_t *base, bool outermost);
void WaitExit();

// The Direct3D thread's wait for the render thread, ms (to be called from renut's frame_stats::OnGameThreadWait).
void OnD3DRenderWait(double ms);

// Phases of the in-run A/B (wwe2k14_helper_boost_ab). wwe2k14 (2026-11-14): with wwe2k14_d3d_boost, a phase in which
// the Direct3D thread's boost is on is the helper phase + kD3DOn ("off+d3d", "boost+d3d", "core0+d3d").
// wwe2k14 (2026-11-15): a frame whose Swap waited late (wwe2k14_swap_wait_late) is that phase + kLateOn ("...+late").
enum Phase : int {
  kOff, kBoost, kCore0, kHelperPhases, kD3DOn = kHelperPhases, kLateOn = 2 * kHelperPhases,
  kMaxPhases = 4 * kHelperPhases
};
const char *PhaseName(int phase);
int Phases();  // phases in the alternation (1: none)

// wwe2k14 (2026-11-14, wwe2k14_d3d_boost): the guest Direct3D thread at its D3DDevice_Swap, every frame (stage_prof's
// OnSwap, before its wwe2k14_stage_prof check): registers its handle once and applies the fixed (no A/B) state.
void D3DSwap();
// Around the main thread's wait for the Direct3D thread (sub_82C3BC60, stage_prof's hook): in wwe2k14_d3d_boost mode 1
// the Direct3D thread is raised to wwe2k14_d3d_priority while any thread waits there, restored when the last returns.
struct D3DWaitScope {
  bool counted;
  D3DWaitScope();
  ~D3DWaitScope();
  D3DWaitScope(const D3DWaitScope &) = delete;
  D3DWaitScope &operator=(const D3DWaitScope &) = delete;
};

// wwe2k14 (2026-11-15, wwe2k14_swap_wait_late): the Direct3D thread's D3DDevice_Swap (device.cpp, after OnFrame): true
// when this Swap waits for the frame before's present after the frame barrier's release (the cvar, or the current
// phase of wwe2k14_swap_wait_late_ab). SwapWaitAfterRelease: after that release (wwe2k14_pace_defer.cpp's
// sub_82C3BB38 hook), takes the wait (render_thread::FinishFrameWait) when this thread owes one.
bool SwapWaitLate();
void SwapWaitAfterRelease();

// A game frame ends (stage_prof's OnSwap, the Direct3D thread). Returns the phase that was in effect during the
// frame, then switches phase every wwe2k14_helper_boost_ab frames and samples per-core busy at each switch.
int OnFrame();

// This frame's extra [stages] values (ms), in kExtraNames order.
constexpr int kExtra = 10;
extern const char *const kExtraNames[kExtra];
void TakeFrame(double out[kExtra]);

// Extra [stages] report lines: per-core busy per phase, lend counts.
void ReportLines();

// wwe2k14 (2026-11-15, side-session note i-main-waits.md): the main thread's waits on the rope thread and in B908.
// NoteMain: the main thread, every frame (stage_prof's sub_82260588 hook, any mode): marks it for the rope lend.
void NoteMain();
// The rope thread ("BaneRopeThread", loop sub_824FAF10). RopeKick: main, after sub_826C82C8 returned (it kicked the
// thread when [0x836F4CC8] and [0x83768A00] are set). RopeWork: the rope thread, around its simulation sub_826C82E0.
void RopeKick(uint8_t *base);
void RopeWorkBegin();
void RopeWorkEnd();
// Around group 24's wait for the rope (sub_824FAF70; wwe2k14_group_balance.cpp's hook). On the main thread with
// wwe2k14_rope_core0, while the rope has not finished, the rope thread's core mask gets core 0 (otherwise idle: main
// is blocked here) and is restored when the wait returns, on every path; its timing either way (wwe2k14_stage_prof).
struct RopeWaitScope {
  bool on, lent;
  uint64_t t0;
  RopeWaitScope();
  ~RopeWaitScope();
  RopeWaitScope(const RopeWaitScope &) = delete;
  RopeWaitScope &operator=(const RopeWaitScope &) = delete;
};
// B908 (sub_82C3B908: WaitForSingleObject([r3+20], INFINITE), a COMDAT-folded Wait() of several classes) on the main
// thread with wwe2k14_stage_prof: by caller (lr) and vtable, and which thread sets the event waited for (OnSetEvent,
// the sub_82262260 hook). Diagnostics only.
void B908Enter(uint32_t obj, uint32_t lr, uint8_t *base);
void B908Exit(uint64_t ticks);
void OnSetEvent(uint32_t handle);

}  // namespace wwe2k14::physboost
