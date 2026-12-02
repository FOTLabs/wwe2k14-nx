// wwe2k14 (2026-11-13): the main thread's job waits at stock CPU (1020 MHz), measured and attacked in one run.
//
// At 1020 MHz the main thread waits ~6.2 ms a frame in sub_82261F38 (the job events): ~3.6 ms on the physics worker's
// phase A (sub_825051A8's wait on [mgr+920]), ~0.9 ms on the physics join in sub_825047B0, ~1.6 ms on the rope thread
// (group 24, sub_824FAF70), ~0.2 ms the job list. The physics worker (entry sub_82506A50, 0x3B, mask 0xE) is runnable
// but not running ~4.4 ms a frame (side-session note d-job-wait-study.md).
//
// 1. In-run A/B (wwe2k14_helper_boost_ab = N frames): the helpers named in wwe2k14_helper_boost alternate between
//    their original priority/mask ("off") and the boost ("boost": wwe2k14_helper_priority / wwe2k14_helper_mask), by
//    svcSetThreadPriority / svcSetThreadCoreMask on their handles at a frame boundary (the Direct3D thread's swap).
//    [stages] reports each phase's buckets separately, so one match gives before and after.
// 2. wwe2k14_physics_core0: while the main thread is blocked in sub_825051A8's wait on [mgr+920] (phase A of the
//    physics worker), the worker's core mask is widened to 0xF so Horizon can run it on core 0 (otherwise idle then:
//    main is pinned there alone by wwe2k14_main_core); it is restored right after the wait returns, on the main thread,
//    unconditionally. With the A/B on, it is the third phase ("core0" = boost + lend), otherwise always on.
//    Hang analysis: the mask mutex covers only the syscalls, never the kernel wait. The worker,
//    after setting +920, sets +944 and blocks on +932, which only main sets after this wait: so the worker leaves
//    core 0 within microseconds of waking main, even at 0x3A above main's 0x3B. The restore needs main to run, and
//    main runs as soon as the worker blocks; no path makes the worker wait on main while keeping core 0. A failed
//    restore is retried once, then logged and lending is disabled for the rest of the run.
// 3. Instrumentation (wwe2k14_stage_prof only): the main thread's sub_82261F38 time by caller (tags set by scope hooks
//    on sub_825051A8, sub_825047B0, sub_8251D3F0, the rope wait sub_824FAF70 and the job list sub_82C3B4B8); physics
//    kick (sub_825053C0) -> worker start (its wait on +940 returns), phase A wall and CPU (start -> its wait on +932),
//    kick -> main's arrival in sub_825051A8; the Direct3D thread's wait for the render thread (OnD3DRenderWait, fed by
//    renut's frame_stats::OnGameThreadWait); per-core busy from four sampler threads (one per core, IdleTickCount of
//    the calling thread's core), read at each phase switch.
#include "wwe2k14_physics_boost.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>
#include <rex/system/xmemory.h>

#include "renut_engine/gpu/backend/render_thread.h"  // wwe2k14 (2026-11-15): FinishFrameWait
#include "wwe2k14_stage_prof.h"

#if defined(__SWITCH__)
#include <switch.h>
#endif

REXCVAR_DEFINE_INT32(wwe2k14_helper_boost_ab, 0, "WWE2K14",
                     "In-run A/B of wwe2k14_helper_boost (and wwe2k14_physics_core0): switch phase every this many "
                     "frames, [stages] per phase (0 off)");
REXCVAR_DEFINE_BOOL(wwe2k14_physics_core0, false, "WWE2K14",
                    "Lend core 0 to the physics worker while the main thread waits for its phase A (sub_825051A8)");

// wwe2k14 (2026-11-14): the guest Direct3D thread's priority (side-session note i-d3d-priority.md). console80, stock
// clocks, heavy frames (25.6 ms, ~2100 draws): main waits 5.6 ms a frame in sub_82C3BC60 for the Direct3D thread,
// which is runnable but off a core ~5.4 ms of it: it runs at 0x3B on mask 0xE under the boosted physics/rope threads
// (0x3A). Mode 1 raises it only while a thread waits for it there (priority inheritance at the wait site; the last
// waiter to leave restores it, on its own thread, on every path); mode 2 raises it for the whole phase. Never above
// 0x39 (the render thread 0x2C, audio 0x2B and the port's workers stay above it) and never on core 0 (the main
// thread's, wwe2k14_main_core). In-run A/B: wwe2k14_d3d_boost_ab seconds a phase, [stages] phases "...+d3d".
REXCVAR_DEFINE_INT32(wwe2k14_d3d_boost, 0, "WWE2K14",
                     "The guest Direct3D thread's boost: 0 off, 1 while main waits for it (sub_82C3BC60), 2 always");
REXCVAR_DEFINE_INT32(wwe2k14_d3d_priority, 0x3A, "WWE2K14",
                     "Horizon priority of the boosted Direct3D thread (clamped to 0x39-0x3B)");
REXCVAR_DEFINE_INT32(wwe2k14_d3d_mask, 0, "WWE2K14",
                     "Core mask of the Direct3D thread while its boost phase is on (0 = unchanged; core 0 never)");
REXCVAR_DEFINE_INT32(wwe2k14_d3d_boost_ab, 0, "WWE2K14",
                     "In-run A/B of wwe2k14_d3d_boost: off / on every this many seconds, [stages] per phase (0 off; "
                     "needs wwe2k14_stage_prof)");
// wwe2k14 (2026-11-15, side-session note i-swap-wait-late): the Swap runs inside the Direct3D thread's frame barrier
// with every game thread parked, and its wait for the render thread (render_thread::QueueFrame: the frame before done)
// was 4.3 of main's 7.0 ms wait a heavy frame (console83). Split: inside, only until the frame before has read its
// guest data; its present after the release (SwapWaitAfterRelease), while the main thread builds its next frame.
REXCVAR_DEFINE_BOOL(wwe2k14_swap_wait_late, false, "WWE2K14",
                    "The Swap's wait for the render thread split: inside the Direct3D thread's frame barrier only until "
                    "the frame before has read its guest data, the wait for its present after the barrier releases the "
                    "game threads (the main thread builds its next frame meanwhile)");
REXCVAR_DEFINE_INT32(wwe2k14_swap_wait_late_ab, 0, "WWE2K14",
                     "In-run A/B of wwe2k14_swap_wait_late: off / on every this many frames, [stages] phases "
                     "\"...+late\" (0 off; needs wwe2k14_stage_prof)");
// wwe2k14 (2026-11-15, side-session note i-main-waits.md): console86 medium frames, main waits 1.85 ms a frame for the
// rope thread at group 24, whose simulation needs ~1.05 ms of CPU a frame: the rope (0x3A, cores 1-3) sits queued
// behind the render thread (0x2C, core 1) or the physics worker (0x3A) - Horizon moves a waiting thread only onto an
// idle core - while core 0 idles under the blocked main thread. Same shape as wwe2k14_physics_core0.
REXCVAR_DEFINE_BOOL(wwe2k14_rope_core0, false, "WWE2K14",
                    "Lend core 0 to the rope thread while the main thread waits for it at group 24 (sub_824FAF70)");

REXCVAR_DECLARE(std::string, wwe2k14_helper_boost);  // wwe2k14_helper_threads.cpp

REX_EXTERN(__imp__sub_825053C0);
REX_EXTERN(__imp__sub_825051A8);
REX_EXTERN(__imp__sub_825047B0);
REX_EXTERN(__imp__sub_8251D3F0);

namespace wwe2k14::physboost {

const char *const kExtraNames[kExtra] = {"jobs physA", "jobs physC", "jobs rope",   "jobs skin",   "jobs list",
                                         "phys start", "phys A wall", "phys A cpu", "phys arrive", "d3d wait render"};

namespace {

constexpr uint32_t kMgrPtr = 0x836F4DA4;  // the physics manager ([0x836F4DA4]: lis r11,-31889; lwz 19876(r11))

uint32_t Load(uint8_t *base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, rex::memory::GuestPtr<const uint8_t *>(base, a), 4);
  return __builtin_bswap32(v);
}

uint64_t ThreadCpu(uint32_t h) {
#if defined(__SWITCH__)
  u64 t = 0;
  if (R_SUCCEEDED(svcGetInfo(&t, InfoType_ThreadTickCount, h ? Handle(h) : CUR_THREAD_HANDLE, UINT64_MAX))) return t;
#else
  (void)h;
#endif
  return 0;
}

double TicksMs(uint64_t t) { return double(stageprof::TicksToNs(t)) / 1e6; }

bool Core0Cfg() {
  static const bool on = REXCVAR_GET(wwe2k14_physics_core0);
  return on;
}
bool TagsOn() {
  static const bool on = stageprof::On() || Core0Cfg();
  return on;
}

// ---- helpers ----
enum Slot { kSlotRope, kSlotJobs, kSlotPhysics, kSlots };
struct Helper {
  std::atomic<uint32_t> handle{0};
  int orig_priority = 0x3B, boost_priority = 0x3B;
  uint32_t orig_mask = 0, boost_mask = 0;
  bool boosted = false;
} g_helpers[kSlots];
std::atomic<bool> g_dirty{false};
std::atomic<uint32_t> g_phys_mask{0};  // the physics worker's mask outside a lend (the current phase's)
// Serialize mask changes, never the guest wait itself. A phase switch during a
// lend updates the restore mask but leaves core 0 available until main wakes.
std::mutex g_phys_mask_mutex;
bool g_phys_lent = false;  // protected by g_phys_mask_mutex
std::atomic<int8_t> g_lend_state{-1};  // -1 not set, 0 off, 1 lend (the A/B phase sets it)
std::atomic<bool> g_lend_broken{false};
std::atomic<uint32_t> g_lends{0}, g_lend_fail{0};

// ---- the rope thread (wwe2k14_rope_core0; i-main-waits) ----
bool RopeCore0Cfg() {
  static const bool on = REXCVAR_GET(wwe2k14_rope_core0);
  return on;
}
thread_local bool t_main = false;  // NoteMain (sub_82260588's thread)
// Serialize the rope's mask changes (main's lend/restore, Apply's phase switch), never a guest wait.
std::mutex g_rope_mask_mutex;
bool g_rope_lent = false;      // protected by g_rope_mask_mutex
uint32_t g_rope_restore = 0;   // protected by g_rope_mask_mutex: the mask to restore (Apply updates it during a lend)
std::atomic<bool> g_rope_lend_broken{false};
// Kicks / simulation starts / ends since boot (each kick is followed by one start and one end on the rope thread).
std::atomic<uint32_t> g_rope_kicks{0}, g_rope_starts{0}, g_rope_ends{0};
std::atomic<uint64_t> g_rope_kick_t{0}, g_rope_start_t{0}, g_rope_end_t{0};
// Cumulative (the main thread writes, the report reads; Ticks() units).
enum RopeStat {
  kRsWaits, kRsNotStarted, kRsRunning, kRsDone, kRsLent, kRsLendFail, kRsWaitT, kRsLentWaitT, kRsLentWaits,
  kRsTimed, kRsKickStartT, kRsWorkT, kRsKickArriveT, kRsKickArriveN, kRsArriveEndT, kRsEndResumeT, kRsStats
};
std::atomic<uint64_t> g_rs[kRsStats];
void RsAdd(int i, uint64_t v) { g_rs[i].fetch_add(v, std::memory_order_relaxed); }

// ---- B908 attribution (i-main-waits) ----
struct B908Slot {
  std::atomic<uint32_t> vt{0}, lr{0}, obj{0};
  std::atomic<uint64_t> calls{0}, ticks{0};
};
constexpr int kB908Slots = 8;
B908Slot g_b908[kB908Slots];
std::atomic<uint64_t> g_b908_other{0}, g_b908_other_ticks{0};  // calls past the 8 slots
thread_local int t_b908_slot = -1;
std::atomic<uint32_t> g_b908_event{0};  // the handle main waits on now / waited on last
struct B908Setter {
  std::atomic<uint32_t> handle{0};
  std::atomic<uint64_t> sets{0};
};
B908Setter g_b908_setters[4];
std::atomic<uint64_t> g_b908_sets_other{0};

thread_local uint8_t t_tag = kTagNone;
thread_local bool t_is_physics = false, t_in_wait = false, t_lent = false;
thread_local uint8_t t_wait_tag = kTagNone;
thread_local uint32_t t_wait_obj = 0;
thread_local uint64_t t_wait_t0 = 0, t_phys_t0 = 0, t_phys_cpu0 = 0;
thread_local uint8_t *t_base = nullptr;

// ---- counters (Ticks() units) ----
std::atomic<uint64_t> g_tag_ticks[kTags];
std::atomic<uint64_t> g_kick{0}, g_phys_start{0}, g_phys_wall{0}, g_phys_cpu{0}, g_arrive{0}, g_render_wait_us{0};
// wwe2k14 (2026-11-15, i-main-d3d-handoff): the thread that calls D3DDevice_Swap (D3DSwap, every Swap, any mode).
thread_local bool t_swap_thread = false;
uint64_t g_last[kExtra] = {};  // the Direct3D thread's (TakeFrame)

bool LendNow() {
  int8_t s = g_lend_state.load(std::memory_order_relaxed);
  if (s < 0) {  // not set by a phase yet (no A/B, or before its first frame): the cvar
    int8_t expected = -1;
    g_lend_state.compare_exchange_strong(expected, Core0Cfg() ? 1 : 0, std::memory_order_relaxed);
    s = g_lend_state.load(std::memory_order_relaxed);
  }
  return s > 0 && !g_lend_broken.load(std::memory_order_relaxed);
}

#if defined(__SWITCH__)
bool SetMask(uint32_t h, uint32_t mask) { return R_SUCCEEDED(svcSetThreadCoreMask(Handle(h), -1, mask)); }
#endif

// ---- phases ----
int g_phase_list[kMaxPhases] = {kOff};
int g_phase_count = 0;
int g_phase_idx = 0;
std::atomic<int> g_phase{kOff};
uint64_t g_frames = 0;
bool g_applied = false;

void InitPhases() {
  if (g_phase_count) return;
  bool named = false;
  {
    const std::string list = "," + REXCVAR_GET(wwe2k14_helper_boost) + ",";
    for (const char *n : {"rope", "jobs", "physics"})
      if (list.find("," + std::string(n) + ",") != std::string::npos) named = true;
  }
  const bool ab = REXCVAR_GET(wwe2k14_helper_boost_ab) > 0 && stageprof::On();
  if (ab) {
    g_phase_list[g_phase_count++] = kOff;
    if (named) g_phase_list[g_phase_count++] = kBoost;
    if (Core0Cfg()) g_phase_list[g_phase_count++] = kCore0;
  }
  if (g_phase_count < 2) {  // no alternation: the fixed state
    g_phase_count = 1;
    g_phase_list[0] = Core0Cfg() ? kCore0 : named ? kBoost : kOff;
    g_phase.store(g_phase_list[0]);
    return;
  }
  g_phase.store(g_phase_list[0]);
  REXLOG_INFO("[physboost] A/B: {} phases of {} frames ({}{}{})", g_phase_count, REXCVAR_GET(wwe2k14_helper_boost_ab),
              PhaseName(g_phase_list[0]), g_phase_count > 1 ? std::string(", ") + PhaseName(g_phase_list[1]) : "",
              g_phase_count > 2 ? std::string(", ") + PhaseName(g_phase_list[2]) : "");
}

// Sets every boosted helper to the phase's state (the Direct3D thread).
void Apply(int phase) {
  g_lend_state.store(phase == kCore0 ? 1 : 0, std::memory_order_relaxed);
#if defined(__SWITCH__)
  for (int s = 0; s < kSlots; ++s) {
    Helper &h = g_helpers[s];
    const uint32_t handle = h.handle.load(std::memory_order_acquire);
    if (!handle || !h.boosted) continue;
    const bool up = phase != kOff;
    const int prio = up ? h.boost_priority : h.orig_priority;
    const uint32_t mask = up ? h.boost_mask : h.orig_mask;
    const bool p_ok = R_SUCCEEDED(svcSetThreadPriority(Handle(handle), u32(prio)));
    bool m_ok = true;
    if (s == kSlotPhysics) {
      std::lock_guard lock(g_phys_mask_mutex);
      g_phys_mask.store(mask, std::memory_order_relaxed);
      if (!g_phys_lent && mask) m_ok = SetMask(handle, mask);
    } else if (s == kSlotRope) {  // wwe2k14 (2026-11-15, wwe2k14_rope_core0): during a lend, the restore takes it
      std::lock_guard lock(g_rope_mask_mutex);
      if (g_rope_lent) {
        if (mask) g_rope_restore = mask;
      } else if (mask) {
        m_ok = SetMask(handle, mask);
      }
    } else if (mask) {
      m_ok = SetMask(handle, mask);
    }
    if (!p_ok || !m_ok)
      REXLOG_WARN("[physboost] phase {}: helper {} priority {:#x} ({}) mask {:#x} ({})", PhaseName(phase), s, prio,
                  p_ok ? "ok" : "FAILED", mask, m_ok ? "ok" : "FAILED");
  }
#endif
}

// ---- the Direct3D thread's boost (wwe2k14_d3d_boost) ----
int D3DMode() {
  static const int m = std::clamp(REXCVAR_GET(wwe2k14_d3d_boost), 0, 2);
  return m;
}
int D3DPriority() {  // never above 0x39: no guest thread above what the port already gives the boosted helpers + 1
  static const int p = std::clamp(REXCVAR_GET(wwe2k14_d3d_priority), 0x39, 0x3B);
  return p;
}
uint32_t D3DMask() {  // never core 0 (the main thread's)
  static const uint32_t m = uint32_t(REXCVAR_GET(wwe2k14_d3d_mask)) & 0xE;
  return m;
}
bool D3DAbOn() {
  static const bool on = D3DMode() > 0 && REXCVAR_GET(wwe2k14_d3d_boost_ab) > 0 && stageprof::On();
  return on;
}

// ---- the Swap's wait after the release (wwe2k14_swap_wait_late), the Direct3D thread's ----
uint64_t LateAbFrames() {  // latched: 0 off
  static const uint64_t n = [] {
    const int ab = REXCVAR_GET(wwe2k14_swap_wait_late_ab);
    return ab > 0 && stageprof::On() ? uint64_t(ab) : uint64_t(0);
  }();
  return n;
}
bool LateAbOn() { return LateAbFrames() > 0; }
bool g_late_phase = false;  // the A/B's phase (OnFrame); the first is off
uint64_t g_late_swaps = 0, g_late_released = 0, g_late_ticks = 0;  // late Swaps; their waits taken after the release

std::atomic<uint32_t> g_d3d{0};  // the Direct3D thread's handle, published once by D3DSwap
// The syscalls on the Direct3D thread and the fields below. Held only around svcGet/SetThread*, never across a guest
// wait, so no wait can block on it for longer than a syscall.
std::mutex g_d3d_mutex;
bool g_d3d_on = false;         // the current phase's boost (D3DApply)
int g_d3d_waiters = 0;         // mode 1: threads inside sub_82C3BC60
bool g_d3d_raised = false;     // mode 1: raised for the current waiters, to be restored to g_d3d_restore
int g_d3d_restore = 0x3B;
uint64_t g_d3d_raise_t0 = 0;
bool g_d3d_static = false;     // mode 2 / mask: the phase's state applied, restored to the values below
int g_d3d_static_prio = 0x3B;
uint32_t g_d3d_static_mask = 0;
std::atomic<bool> g_d3d_broken{false};  // a restore failed twice: no further raise this run
std::atomic<uint32_t> g_d3d_raises{0}, g_d3d_skips{0}, g_d3d_fail{0};
std::atomic<uint64_t> g_d3d_raised_ticks{0};
bool g_d3d_phase = false;      // the A/B phase (the Direct3D thread only)
uint64_t g_d3d_switch_t = 0;

#if defined(__SWITCH__)
bool SetPrio(uint32_t h, int p) { return R_SUCCEEDED(svcSetThreadPriority(Handle(h), u32(p))); }

// Under g_d3d_mutex: mode 1's raise undone (tried twice; then logged, and no further raise this run).
void D3DLowerLocked(uint32_t h) {
  if (!g_d3d_raised) return;
  g_d3d_raised = false;
  g_d3d_raised_ticks.fetch_add(stageprof::Ticks() - g_d3d_raise_t0, std::memory_order_relaxed);
  if (SetPrio(h, g_d3d_restore) || SetPrio(h, g_d3d_restore)) return;
  g_d3d_fail.fetch_add(1, std::memory_order_relaxed);
  if (!g_d3d_broken.exchange(true))
    REXLOG_ERROR("[d3dboost] restoring the Direct3D thread's priority {:#x} FAILED: boost disabled", g_d3d_restore);
}
#endif

// The Direct3D thread (D3DSwap, OnFrame): the boost phase on or off. Off restores everything on every mode.
void D3DApply(bool on) {
  std::lock_guard lock(g_d3d_mutex);
  g_d3d_on = on;
#if defined(__SWITCH__)
  const uint32_t h = g_d3d.load(std::memory_order_acquire);
  if (!h) return;
  if (!on) D3DLowerLocked(h);
  const bool want = on && !g_d3d_broken.load(std::memory_order_relaxed) && (D3DMode() == 2 || D3DMask());
  if (want == g_d3d_static) return;
  bool p_ok = true, m_ok = true;
  if (want) {  // the values to restore, as they are now
    s32 p = 0x3B, preferred = -1;
    u64 m = 0;
    svcGetThreadPriority(&p, Handle(h));
    svcGetThreadCoreMask(&preferred, &m, Handle(h));
    g_d3d_static_prio = int(p), g_d3d_static_mask = uint32_t(m) & 0xF;
    if (D3DMode() == 2 && p > D3DPriority()) p_ok = SetPrio(h, D3DPriority());
    if (D3DMask()) m_ok = SetMask(h, D3DMask());
  } else {
    if (D3DMode() == 2) p_ok = SetPrio(h, g_d3d_static_prio) || SetPrio(h, g_d3d_static_prio);
    if (D3DMask() && g_d3d_static_mask) m_ok = SetMask(h, g_d3d_static_mask) || SetMask(h, g_d3d_static_mask);
  }
  g_d3d_static = want;
  if (!p_ok || !m_ok)
    REXLOG_WARN("[d3dboost] {}: priority {:#x} ({}) mask {:#x} ({})", want ? "on" : "off",
                want ? D3DPriority() : g_d3d_static_prio, p_ok ? "ok" : "FAILED", want ? D3DMask() : g_d3d_static_mask,
                m_ok ? "ok" : "FAILED");
#endif
}

// OnFrame (the Direct3D thread): true when the A/B switched phase this frame.
bool D3DAbTick() {
  if (!D3DAbOn() || !g_d3d.load(std::memory_order_relaxed)) return false;
  const uint64_t now = stageprof::Ticks();
  if (!g_d3d_switch_t) {
    g_d3d_switch_t = now;
    return false;
  }
  if (double(stageprof::TicksToNs(now - g_d3d_switch_t)) < REXCVAR_GET(wwe2k14_d3d_boost_ab) * 1e9) return false;
  g_d3d_switch_t = now;
  g_d3d_phase = !g_d3d_phase;
  D3DApply(g_d3d_phase);
  REXLOG_INFO("[d3dboost] A/B phase {} (mode {}, priority {:#x}, mask {:#x})", g_d3d_phase ? "on" : "off", D3DMode(),
              D3DPriority(), D3DMask());
  return true;
}

// ---- per-core busy (the Switch) ----
constexpr int kCores = 4;
struct CoreSampler {
#if defined(__SWITCH__)
  Thread thread;
  UEvent ev;
#endif
  bool ok = false;
  std::atomic<uint64_t> idle{0}, tick{0}, seq{0};
} g_cores[kCores];
bool g_cores_started = false;
uint64_t g_core_last_idle[kCores] = {}, g_core_last_tick[kCores] = {}, g_core_last_seq[kCores] = {};
bool g_core_have_last = false;
int g_core_last_phase = kOff, g_core_pending_phase = kOff;
double g_core_idle_sum[kMaxPhases][kCores] = {}, g_core_tick_sum[kMaxPhases][kCores] = {};

#if defined(__SWITCH__)
void SamplerMain(void *arg) {
  CoreSampler &c = g_cores[uintptr_t(arg)];
  for (;;) {
    if (R_FAILED(waitSingle(waiterForUEvent(&c.ev), UINT64_MAX))) continue;
    u64 idle = 0;
    if (R_FAILED(svcGetInfo(&idle, InfoType_IdleTickCount, INVALID_HANDLE, UINT64_MAX))) continue;
    c.idle.store(idle, std::memory_order_relaxed);
    c.tick.store(armGetSystemTick(), std::memory_order_relaxed);
    c.seq.fetch_add(1, std::memory_order_release);
  }
}
#endif

void StartSamplers() {
  g_cores_started = true;
#if defined(__SWITCH__)
  for (int k = 0; k < kCores; ++k) {
    CoreSampler &c = g_cores[k];
    ueventCreate(&c.ev, true);
    Result r = threadCreate(&c.thread, SamplerMain, reinterpret_cast<void *>(uintptr_t(k)), nullptr, 0x2000, 0x2A, k);
    if (R_FAILED(r)) r = threadCreate(&c.thread, SamplerMain, reinterpret_cast<void *>(uintptr_t(k)), nullptr, 0x2000,
                                      0x2C, k);
    c.ok = R_SUCCEEDED(r) && R_SUCCEEDED(threadStart(&c.thread));
    if (!c.ok) REXLOG_WARN("[physboost] core {} busy sampler not started ({:#x})", k, r);
  }
#endif
}

// At a phase switch (or every N frames without the A/B): the samples taken at the previous switch close the interval
// before it, whose phase is attributed; then sample again (one switch of lag).
void SampleCores(int new_phase) {
  if (!g_cores_started) StartSamplers();
  uint64_t idle[kCores], tick[kCores], seq[kCores];
  bool all = true;
  for (int k = 0; k < kCores; ++k) {
    seq[k] = g_cores[k].seq.load(std::memory_order_acquire);
    idle[k] = g_cores[k].idle.load(std::memory_order_relaxed);
    tick[k] = g_cores[k].tick.load(std::memory_order_relaxed);
    if (g_cores[k].ok && seq[k] == g_core_last_seq[k]) all = false;  // that sampler did not run since: skip
  }
  if (all) {
    if (g_core_have_last)
      for (int k = 0; k < kCores; ++k) {
        if (!g_cores[k].ok || tick[k] <= g_core_last_tick[k]) continue;
        g_core_idle_sum[g_core_last_phase][k] += double(idle[k] - g_core_last_idle[k]);
        g_core_tick_sum[g_core_last_phase][k] += double(tick[k] - g_core_last_tick[k]);
      }
    for (int k = 0; k < kCores; ++k) g_core_last_idle[k] = idle[k], g_core_last_tick[k] = tick[k], g_core_last_seq[k] = seq[k];
    g_core_have_last = true;
    g_core_last_phase = g_core_pending_phase;
  }
  g_core_pending_phase = new_phase;
#if defined(__SWITCH__)
  for (int k = 0; k < kCores; ++k)
    if (g_cores[k].ok) ueventSignal(&g_cores[k].ev);
#endif
}

}  // namespace

const char *PhaseName(int phase) {
  static const char *const kNames[kMaxPhases] = {"off",      "boost",        "core0",          "off+d3d",
                                                 "boost+d3d", "core0+d3d",    "off+late",       "boost+late",
                                                 "core0+late", "off+d3d+late", "boost+d3d+late", "core0+d3d+late"};
  return phase >= 0 && phase < kMaxPhases ? kNames[phase] : "?";
}

int Phases() { return g_phase_count * (D3DAbOn() ? 2 : 1) * (LateAbOn() ? 2 : 1); }

bool SwapWaitLate() {
  static const bool fixed = REXCVAR_GET(wwe2k14_swap_wait_late);
  const bool late = LateAbOn() ? g_late_phase : fixed;
  if (late) ++g_late_swaps;
  return late;
}

void SwapWaitAfterRelease() {
  const uint64_t t0 = stageprof::Ticks();
  if (!renut::gpu::render_thread::FinishFrameWait()) return;  // nothing owed by this thread
  ++g_late_released;
  g_late_ticks += stageprof::Ticks() - t0;
}

void D3DSwap() {
  t_swap_thread = true;  // wwe2k14 (2026-11-15): OnD3DRenderWait counts this thread's waits only
  if (!D3DMode() || g_d3d.load(std::memory_order_relaxed)) return;
#if defined(__SWITCH__)
  const Handle cur = threadGetCurHandle();
  if (!cur) return;
  s32 prio = 0x3B, preferred = -1;
  u64 mask = 0;
  svcGetThreadPriority(&prio, cur);
  svcGetThreadCoreMask(&preferred, &mask, cur);
  g_d3d.store(uint32_t(cur), std::memory_order_release);
  REXLOG_INFO("[d3dboost] Direct3D thread handle {:#x}: priority {:#x} mask {:#x}; mode {} priority {:#x} mask {:#x}, "
              "A/B {} s",
              uint32_t(cur), prio, uint32_t(mask) & 0xF, D3DMode(), D3DPriority(), D3DMask(),
              D3DAbOn() ? REXCVAR_GET(wwe2k14_d3d_boost_ab) : 0);
#else
  g_d3d.store(1, std::memory_order_release);  // the PC: no syscalls, phases only
#endif
  g_d3d_phase = !D3DAbOn();  // with the A/B the first phase is off
  D3DApply(g_d3d_phase);
}

D3DWaitScope::D3DWaitScope() : counted(false) {
#if defined(__SWITCH__)
  if (D3DMode() != 1) return;
  const uint32_t h = g_d3d.load(std::memory_order_acquire);
  if (!h || g_d3d_broken.load(std::memory_order_relaxed) || uint32_t(threadGetCurHandle()) == h) return;
  counted = true;
  std::lock_guard lock(g_d3d_mutex);
  if (g_d3d_waiters++ != 0 || !g_d3d_on || g_d3d_raised || g_d3d_broken.load(std::memory_order_relaxed)) return;
  s32 p = 0x3B;
  if (R_FAILED(svcGetThreadPriority(&p, Handle(h))) || p <= D3DPriority()) {  // unreadable, or already that high
    g_d3d_skips.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (!SetPrio(h, D3DPriority())) return;  // nothing changed: nothing to restore
  g_d3d_restore = int(p);
  g_d3d_raised = true;
  g_d3d_raise_t0 = stageprof::Ticks();
  g_d3d_raises.fetch_add(1, std::memory_order_relaxed);
#endif
}

D3DWaitScope::~D3DWaitScope() {
#if defined(__SWITCH__)
  if (!counted) return;
  std::lock_guard lock(g_d3d_mutex);
  if (--g_d3d_waiters == 0) D3DLowerLocked(g_d3d.load(std::memory_order_acquire));
#endif
}

TagScope::TagScope(uint8_t tag) : prev(t_tag), on(TagsOn()) {
  if (on) t_tag = tag;
}
TagScope::~TagScope() {
  if (on) t_tag = prev;
}

void RegisterHelper(const char *name, uint32_t handle, int orig_priority, uint32_t orig_mask, bool boosted,
                    int boost_priority, uint32_t boost_mask) {
  const int s = !std::strcmp(name, "rope") ? kSlotRope : !std::strcmp(name, "jobs") ? kSlotJobs : kSlotPhysics;
  if (s == kSlotPhysics && stageprof::On()) t_is_physics = true;  // its phase timing: diagnostics only
  Helper &h = g_helpers[s];
  if (h.handle.load(std::memory_order_relaxed) == handle && handle) {  // the jobs worker: every job
    if (boosted && g_phase.load(std::memory_order_relaxed) == kOff) g_dirty.store(true, std::memory_order_relaxed);
    return;
  }
  h.orig_priority = orig_priority, h.orig_mask = orig_mask, h.boosted = boosted;
  h.boost_priority = boosted ? boost_priority : orig_priority;
  h.boost_mask = boosted ? boost_mask : orig_mask;
  if (s == kSlotPhysics) g_phys_mask.store(boosted ? boost_mask : orig_mask, std::memory_order_relaxed);
  h.handle.store(handle, std::memory_order_release);
  g_dirty.store(true, std::memory_order_relaxed);
  REXLOG_INFO("[physboost] helper {} handle {:#x}: priority {:#x} mask {:#x}, boosted {} ({:#x}, mask {:#x})", name,
              handle, orig_priority, orig_mask, boosted, h.boost_priority, h.boost_mask);
}

bool WaitEnter(uint32_t obj, uint8_t *base, bool outermost) {
  if ((!t_tag && !t_is_physics) || t_in_wait) return false;
  t_in_wait = true;
  t_wait_obj = obj;
  t_base = base;
  t_lent = false;
  t_wait_tag = outermost ? t_tag : kTagNone;
  t_wait_t0 = stageprof::Ticks();
  if (t_is_physics) {  // the worker reaches its wait on +932: phase A has ended
    const uint32_t mgr = Load(base, kMgrPtr);
    if (mgr && t_phys_t0 && obj == Load(base, mgr + 932)) {
      g_phys_wall.fetch_add(t_wait_t0 - t_phys_t0, std::memory_order_relaxed);
      g_phys_cpu.fetch_add(ThreadCpu(g_helpers[kSlotPhysics].handle.load(std::memory_order_relaxed)) - t_phys_cpu0,
                           std::memory_order_relaxed);
      t_phys_t0 = 0;
    }
  } else if (t_tag == kPhysA && LendNow()) {  // main, about to block on phase A
#if defined(__SWITCH__)
    const uint32_t mgr = Load(base, kMgrPtr), ph = g_helpers[kSlotPhysics].handle.load(std::memory_order_acquire);
    if (mgr && ph && obj == Load(base, mgr + 920)) {
      std::lock_guard lock(g_phys_mask_mutex);
      t_lent = SetMask(ph, 0xF);
      g_phys_lent = t_lent;
      if (t_lent) g_lends.fetch_add(1, std::memory_order_relaxed);
    }
#endif
  }
  return true;
}

void WaitExit() {
  const uint64_t now = stageprof::Ticks();
#if defined(__SWITCH__)
  if (t_lent) {  // restore, unconditionally
    std::lock_guard lock(g_phys_mask_mutex);
    const uint32_t ph = g_helpers[kSlotPhysics].handle.load(std::memory_order_acquire);
    const uint32_t mask = g_phys_mask.load(std::memory_order_relaxed) ? g_phys_mask.load(std::memory_order_relaxed)
                                                                       : 0xE;
    if (!SetMask(ph, mask) && !SetMask(ph, mask)) {
      g_lend_fail.fetch_add(1, std::memory_order_relaxed);
      if (!g_lend_broken.exchange(true))
        REXLOG_ERROR("[physboost] restoring the physics worker's core mask {:#x} FAILED: lending disabled", mask);
    }
    t_lent = false;
    g_phys_lent = false;
  }
#endif
  if (t_wait_tag && stageprof::On()) g_tag_ticks[t_wait_tag].fetch_add(now - t_wait_t0, std::memory_order_relaxed);
  if (t_is_physics && stageprof::On()) {  // the worker's wait on +940 returned: phase A starts
    const uint32_t mgr = Load(t_base, kMgrPtr);
    if (mgr && t_wait_obj == Load(t_base, mgr + 940)) {
      t_phys_t0 = now;
      t_phys_cpu0 = ThreadCpu(g_helpers[kSlotPhysics].handle.load(std::memory_order_relaxed));
      const uint64_t kick = g_kick.load(std::memory_order_relaxed);
      if (kick && now > kick && TicksMs(now - kick) < 50.0)
        g_phys_start.fetch_add(now - kick, std::memory_order_relaxed);
    }
  }
  t_in_wait = false;
}

void OnD3DRenderWait(double ms) {
  // Only the Direct3D thread's waits (the Swap's frames-ahead wait, render_thread::QueueFrame, and its BlockOnFence):
  // the Swap's runs in its exclusive section, where main is parked in sub_82C3BC60. Main's own fence waits not counted.
  if (t_swap_thread && stageprof::On()) g_render_wait_us.fetch_add(uint64_t(ms * 1000.0), std::memory_order_relaxed);
}

// ---- wwe2k14 (2026-11-15, side-session note i-main-waits.md): the rope thread and B908 ----
namespace {
bool RopeTrack() {  // fixed for the run (both latched)
  static const bool on = RopeCore0Cfg() || stageprof::On();
  return on;
}
// The current kick's progress: 0 none yet, 1 kicked, 2 simulating, 3 simulated (its done event follows at once).
// Kick, start and end are sequential (main kicks only after its previous wait returned); a kick whose simulation the
// game cancelled (sub_824FAEC0 clears +60) stays at 1, which only makes the next wait lend core 0 needlessly.
std::atomic<int> g_rope_state{0};
uint32_t CurThread() {
#if defined(__SWITCH__)
  return uint32_t(threadGetCurHandle());
#else
  return 0;
#endif
}
uint64_t ThreadId(uint32_t h) {
#if defined(__SWITCH__)
  u64 id = 0;
  if (h && R_SUCCEEDED(svcGetThreadId(&id, Handle(h)))) return id;
#else
  (void)h;
#endif
  return 0;
}
}  // namespace

void NoteMain() { t_main = true; }

void RopeKick(uint8_t *base) {
  // Called before sub_826C82C8 runs: it kicks (sub_824FCA58: +60 = [0x83768A00], set +52, reset +56) only when the
  // rope object [0x836F4CC8] exists; the thread simulates only when +60 is not null.
  if (!RopeTrack() || !Load(base, 0x836F4CC8) || !Load(base, 0x83768A00)) return;
  g_rope_kick_t.store(stageprof::Ticks(), std::memory_order_relaxed);
  g_rope_kicks.fetch_add(1, std::memory_order_relaxed);
  g_rope_state.store(1, std::memory_order_release);
}

void RopeWorkBegin() {
  if (!RopeTrack()) return;
  g_rope_start_t.store(stageprof::Ticks(), std::memory_order_relaxed);
  g_rope_starts.fetch_add(1, std::memory_order_relaxed);
  g_rope_state.store(2, std::memory_order_release);
}

void RopeWorkEnd() {
  if (!RopeTrack()) return;
  g_rope_end_t.store(stageprof::Ticks(), std::memory_order_relaxed);
  g_rope_ends.fetch_add(1, std::memory_order_relaxed);
  g_rope_state.store(3, std::memory_order_release);
}

RopeWaitScope::RopeWaitScope() : on(false), lent(false), t0(0) {
  // Only the main thread (pinned to core 0 by wwe2k14_main_core): lending core 0 while another thread waits here
  // (wwe2k14_group_flip "4" moves group 24 to the job worker) could let the rope preempt a running main thread.
  if (!t_main || !RopeTrack()) return;
  on = true;
  t0 = stageprof::Ticks();
  const int st = g_rope_state.load(std::memory_order_acquire);
  if (stageprof::On()) {
    RsAdd(kRsWaits, 1);
    RsAdd(st == 3 ? kRsDone : st == 2 ? kRsRunning : kRsNotStarted, 1);
    const uint64_t k = g_rope_kick_t.load(std::memory_order_relaxed);
    if (st >= 1 && k && t0 > k && TicksMs(t0 - k) < 50.0) {
      RsAdd(kRsKickArriveT, t0 - k);
      RsAdd(kRsKickArriveN, 1);
    }
  }
  if (st == 3 || !RopeCore0Cfg() || g_rope_lend_broken.load(std::memory_order_relaxed)) return;
#if defined(__SWITCH__)
  const uint32_t h = g_helpers[kSlotRope].handle.load(std::memory_order_acquire);
  if (!h) return;
  std::lock_guard lock(g_rope_mask_mutex);
  s32 preferred = -1;
  u64 m = 0;
  if (R_FAILED(svcGetThreadCoreMask(&preferred, &m, Handle(h)))) return;
  const uint32_t mask = uint32_t(m) & 0xF;
  if (!mask || (mask & 1)) return;   // core 0 allowed already (the rope not boosted: 0xF): nothing to lend
  if (!SetMask(h, mask | 1)) return; // widening never waits (the rope's current core stays allowed); failed: unchanged
  g_rope_restore = mask;
  g_rope_lent = true;
  lent = true;
  RsAdd(kRsLent, 1);
#endif
}

RopeWaitScope::~RopeWaitScope() {
  if (!on) return;
  const uint64_t now = stageprof::Ticks();
#if defined(__SWITCH__)
  if (lent) {  // restore, unconditionally. If the rope still runs on core 0 (it set its done event a few instructions
               // ago and is about to block on its kick event), the call returns once it has left core 0.
    std::lock_guard lock(g_rope_mask_mutex);
    const uint32_t h = g_helpers[kSlotRope].handle.load(std::memory_order_acquire);
    const uint32_t mask = g_rope_restore ? g_rope_restore : 0xE;
    // Ideal core 2 when allowed: a rope that ran on core 0 moves there (not to the highest core of the mask, core 3,
    // where the physics worker lands after its own lend, nor core 1, the render thread's), and is kicked there next
    // frame. Placement only; -1 (as the physics restore) when the mask lacks core 2.
    const s32 ideal = (mask & 0x4) ? 2 : -1;
    auto restore = [&] { return R_SUCCEEDED(svcSetThreadCoreMask(Handle(h), ideal, mask)); };
    if (!restore() && !SetMask(h, mask)) {
      RsAdd(kRsLendFail, 1);
      if (!g_rope_lend_broken.exchange(true))
        REXLOG_ERROR("[ropelend] restoring the rope thread's core mask {:#x} FAILED: lending disabled", mask);
    }
    g_rope_lent = false;
  }
#endif
  if (!stageprof::On()) return;
  const uint64_t w = now - t0;
  RsAdd(kRsWaitT, w);
  if (lent) {
    RsAdd(kRsLentWaits, 1);
    RsAdd(kRsLentWaitT, w);
  }
  if (g_rope_state.load(std::memory_order_acquire) != 3) return;  // no complete simulation this kick
  const uint64_t k = g_rope_kick_t.load(std::memory_order_relaxed), s = g_rope_start_t.load(std::memory_order_relaxed),
                 e = g_rope_end_t.load(std::memory_order_relaxed);
  if (!k || s < k || e < s || now < e || TicksMs(now - k) > 50.0) return;
  RsAdd(kRsTimed, 1);
  RsAdd(kRsKickStartT, s - k);
  RsAdd(kRsWorkT, e - s);
  RsAdd(kRsArriveEndT, e > t0 ? e - t0 : 0);
  RsAdd(kRsEndResumeT, now - (e > t0 ? e : t0));
}

void B908Enter(uint32_t obj, uint32_t lr, uint8_t *base) {
  const uint32_t vt = obj ? Load(base, obj) : 0, ev = obj ? Load(base, obj + 20) : 0;
  g_b908_event.store(ev, std::memory_order_relaxed);
  t_b908_slot = kB908Slots;
  for (int i = 0; i < kB908Slots; ++i) {  // only the main thread fills slots (lr != 0 marks a used one)
    B908Slot &s = g_b908[i];
    const uint32_t slr = s.lr.load(std::memory_order_acquire);
    if (!slr) {
      s.obj.store(obj, std::memory_order_relaxed);
      s.vt.store(vt, std::memory_order_relaxed);
      s.lr.store(lr ? lr : 1, std::memory_order_release);
      t_b908_slot = i;
      break;
    }
    if (slr == (lr ? lr : 1) && s.vt.load(std::memory_order_relaxed) == vt) {
      t_b908_slot = i;
      break;
    }
  }
}

void B908Exit(uint64_t ticks) {
  if (t_b908_slot >= 0 && t_b908_slot < kB908Slots) {
    g_b908[t_b908_slot].calls.fetch_add(1, std::memory_order_relaxed);
    g_b908[t_b908_slot].ticks.fetch_add(ticks, std::memory_order_relaxed);
  } else {
    g_b908_other.fetch_add(1, std::memory_order_relaxed);
    g_b908_other_ticks.fetch_add(ticks, std::memory_order_relaxed);
  }
  t_b908_slot = -1;
}

void OnSetEvent(uint32_t handle) {
  const uint32_t ev = g_b908_event.load(std::memory_order_relaxed);
  if (!ev || handle != ev) return;
  const uint32_t me = CurThread();
  for (B908Setter &s : g_b908_setters) {
    uint32_t h = s.handle.load(std::memory_order_relaxed);
    if (!h && me && s.handle.compare_exchange_strong(h, me)) h = me;
    if (h == me) {
      s.sets.fetch_add(1, std::memory_order_relaxed);
      return;
    }
  }
  g_b908_sets_other.fetch_add(1, std::memory_order_relaxed);
}

int OnFrame() {
  InitPhases();
  const int was = g_phase.load(std::memory_order_relaxed);
  const int every = REXCVAR_GET(wwe2k14_helper_boost_ab) > 0 ? REXCVAR_GET(wwe2k14_helper_boost_ab) : 600;
  if (g_phase_count > 1) {
    if (!g_applied || g_dirty.exchange(false)) {
      g_applied = true;
      Apply(was);
    }
  }
  const int d3d_was = g_d3d_phase ? kD3DOn : 0;  // wwe2k14 (2026-11-14): the Direct3D boost's phase this frame
  // wwe2k14 (2026-11-15): whether the Swap that opened this frame waited late (device.cpp reads SwapWaitLate after
  // this, so the state now is the one the last Swap used; its late part and main's earlier start fall in this frame).
  static const bool late_fixed = REXCVAR_GET(wwe2k14_swap_wait_late);
  const int late_was = (LateAbOn() ? g_late_phase : late_fixed) ? kLateOn : 0;
  bool sample = false;
  if (++g_frames % uint64_t(every) == 0) {
    if (g_phase_count > 1) {
      g_phase_idx = (g_phase_idx + 1) % g_phase_count;
      const int next = g_phase_list[g_phase_idx];
      g_phase.store(next, std::memory_order_relaxed);
      Apply(next);
    }
    sample = true;
  }
  if (D3DAbTick()) sample = true;  // wwe2k14_d3d_boost_ab: every N seconds
  if (LateAbOn() && g_frames % LateAbFrames() == 0) {  // wwe2k14_swap_wait_late_ab
    g_late_phase = !g_late_phase;
    sample = true;
    REXLOG_INFO("[handoff] wwe2k14_swap_wait_late A/B phase {} (every {} frames)", g_late_phase ? "on" : "off",
                LateAbFrames());
  }
  if (sample && stageprof::On())
    SampleCores(g_phase.load(std::memory_order_relaxed) + (g_d3d_phase ? kD3DOn : 0) +
                ((LateAbOn() ? g_late_phase : late_fixed) ? kLateOn : 0));
  return was + d3d_was + late_was;
}

void TakeFrame(double out[kExtra]) {
  uint64_t now[kExtra];
  for (int t = kPhysA; t < kTags; ++t) now[t - kPhysA] = g_tag_ticks[t].load(std::memory_order_relaxed);
  now[5] = g_phys_start.load(std::memory_order_relaxed);
  now[6] = g_phys_wall.load(std::memory_order_relaxed);
  now[7] = g_phys_cpu.load(std::memory_order_relaxed);
  now[8] = g_arrive.load(std::memory_order_relaxed);
  now[9] = g_render_wait_us.load(std::memory_order_relaxed);
  for (int i = 0; i < kExtra; ++i) {
    const uint64_t d = now[i] - g_last[i];
    g_last[i] = now[i];
    out[i] = i == 9 ? d / 1000.0 : TicksMs(d);  // thread CPU ticks are system ticks too; the PC has none (0)
  }
}

void ReportLines() {
  std::string line = "[stages]   cores busy %:";
  bool any = false;
  for (int p = 0; p < kMaxPhases; ++p) {
    double t = 0;
    for (int k = 0; k < kCores; ++k) t += g_core_tick_sum[p][k];
    if (t <= 0) continue;
    any = true;
    line += fmt::format(" {}", PhaseName(p));
    for (int k = 0; k < kCores; ++k) {
      const double ticks = g_core_tick_sum[p][k];
      line += ticks > 0 ? fmt::format(" c{} {:.1f}", k, 100.0 * (1.0 - g_core_idle_sum[p][k] / ticks))
                        : fmt::format(" c{} -", k);
    }
    line += fmt::format(" ({:.0f} s);", t / kCores / 19200000.0);
  }
  if (any) REXLOG_INFO("{}", line);
  if (Core0Cfg())
    REXLOG_INFO("[stages]   physics core 0 lends {}, restore failures {}{}", g_lends.load(), g_lend_fail.load(),
                g_lend_broken.load() ? " (lending disabled)" : "");
  // wwe2k14 (2026-11-15, wwe2k14_swap_wait_late): cumulative.
  static const bool late_fixed = REXCVAR_GET(wwe2k14_swap_wait_late);
  if (late_fixed || LateAbOn())
    REXLOG_INFO("[stages]   swap wait late (A/B {} frames, phase now {}): {} Swaps late, {} of their waits taken after "
                "the release ({:.2f} ms each: the part of d3d wait render main no longer waits for), {} at the next "
                "Swap (no release came)",
                LateAbFrames(), (LateAbOn() ? g_late_phase : late_fixed) ? "on" : "off", g_late_swaps,
                g_late_released, g_late_released ? TicksMs(g_late_ticks) / double(g_late_released) : 0.0,
                g_late_swaps - g_late_released);
  // wwe2k14 (2026-11-14): the Direct3D boost's counts, and each known hot thread's priority / mask as they are now.
  if (D3DMode()) {
    std::string now;
#if defined(__SWITCH__)
    auto add = [&now](const char *name, uint32_t h) {
      if (!h) return;
      s32 p = -1, preferred = -1;
      u64 m = 0;
      svcGetThreadPriority(&p, Handle(h));
      svcGetThreadCoreMask(&preferred, &m, Handle(h));
      now += fmt::format(" {} {:#x}/{:#x}", name, p, uint32_t(m) & 0xF);
    };
    add("d3d", g_d3d.load());
    add("rope", g_helpers[kSlotRope].handle.load());
    add("jobs", g_helpers[kSlotJobs].handle.load());
    add("physics", g_helpers[kSlotPhysics].handle.load());
#endif
    REXLOG_INFO("[stages]   d3d boost mode {} priority {:#x} mask {:#x}: phase {}, raises {}, already high {}, raised "
                "{:.1f} ms in all, restore failures {}{}; priority/mask now:{}",
                D3DMode(), D3DPriority(), D3DMask(), g_d3d_phase ? "on" : "off", g_d3d_raises.load(),
                g_d3d_skips.load(), TicksMs(g_d3d_raised_ticks.load()), g_d3d_fail.load(),
                g_d3d_broken.load() ? " (boost disabled)" : "", now);
  }
  // wwe2k14 (2026-11-15, i-main-waits): the rope wait (cumulative; ms are means per wait / per timed kick).
  {
    uint64_t r[kRsStats];
    for (int i = 0; i < kRsStats; ++i) r[i] = g_rs[i].load(std::memory_order_relaxed);
    auto per = [](uint64_t t, uint64_t n) { return n ? TicksMs(t) / double(n) : 0.0; };
    const uint64_t not_lent = r[kRsWaits] - r[kRsLentWaits];
    REXLOG_INFO("[stages]   rope: {} waits by main ({:.2f} ms each); at main's arrival not started {}, simulating {}, "
                "done {}; kicks {} starts {} ends {}; kick->arrival {:.2f} ms; per timed kick ({}): kick->start {:.2f}, "
                "simulation {:.2f}, arrival->end {:.2f}, end->main resumes {:.2f} ms",
                r[kRsWaits], per(r[kRsWaitT], r[kRsWaits]), r[kRsNotStarted], r[kRsRunning], r[kRsDone],
                g_rope_kicks.load(), g_rope_starts.load(), g_rope_ends.load(), per(r[kRsKickArriveT], r[kRsKickArriveN]),
                r[kRsTimed], per(r[kRsKickStartT], r[kRsTimed]), per(r[kRsWorkT], r[kRsTimed]),
                per(r[kRsArriveEndT], r[kRsTimed]), per(r[kRsEndResumeT], r[kRsTimed]));
    if (RopeCore0Cfg())
      REXLOG_INFO("[stages]   rope core 0 lends {} ({:.2f} ms a lent wait, {:.2f} ms a wait not lent), restore failures "
                  "{}{}",
                  r[kRsLent], per(r[kRsLentWaitT], r[kRsLentWaits]),
                  per(r[kRsWaitT] - r[kRsLentWaitT], not_lent), r[kRsLendFail],
                  g_rope_lend_broken.load() ? " (lending disabled)" : "");
  }
  // wwe2k14 (2026-11-15, i-main-waits): B908 by caller and vtable, and the threads that set the event it waits on.
  {
    std::string line = "[stages]   B908 (main, cumulative):";
    for (const B908Slot &s : g_b908) {
      const uint32_t lr = s.lr.load(std::memory_order_acquire);
      if (!lr) break;
      const uint64_t n = s.calls.load(std::memory_order_relaxed);
      line += fmt::format(" lr {:08X} vtable {:08X} object {:08X}: {} calls {:.1f} ms;", lr, s.vt.load(), s.obj.load(),
                          n, TicksMs(s.ticks.load(std::memory_order_relaxed)));
    }
    line += fmt::format(" other {} calls {:.1f} ms; event set by:", g_b908_other.load(), TicksMs(g_b908_other_ticks.load()));
    for (const B908Setter &s : g_b908_setters) {
      const uint32_t h = s.handle.load(std::memory_order_relaxed);
      if (!h) continue;
      int prio = -1;
      uint32_t mask = 0;
#if defined(__SWITCH__)
      s32 p = -1, preferred = -1;
      u64 m = 0;
      if (R_SUCCEEDED(svcGetThreadPriority(&p, Handle(h)))) prio = int(p);
      if (R_SUCCEEDED(svcGetThreadCoreMask(&preferred, &m, Handle(h)))) mask = uint32_t(m) & 0xF;
#endif
      line += fmt::format(" thread {} (handle {:#x}, priority {:#x} mask {:#x}) {} times;", ThreadId(h), h, prio, mask,
                          s.sets.load(std::memory_order_relaxed));
    }
    line += fmt::format(" others {}; rope thread {}", g_b908_sets_other.load(),
                        ThreadId(g_helpers[kSlotRope].handle.load()));
    REXLOG_INFO("{}", line);
  }
}

}  // namespace wwe2k14::physboost

using namespace wwe2k14::physboost;

// The main thread's physics step (sub_825053C0): its first calls set [mgr+940], the worker's phase A kick.
REX_HOOK_RAW(sub_825053C0) {
  if (wwe2k14::stageprof::On()) g_kick.store(wwe2k14::stageprof::Ticks(), std::memory_order_relaxed);
  __imp__sub_825053C0(ctx, base);
}
// Main's phase A join (its wait on [mgr+920]), then phase B's kick-and-wait.
REX_HOOK_RAW(sub_825051A8) {
  if (wwe2k14::stageprof::On()) {
    const uint64_t now = wwe2k14::stageprof::Ticks(), kick = g_kick.load(std::memory_order_relaxed);
    if (kick && now > kick && TicksMs(now - kick) < 50.0) g_arrive.fetch_add(now - kick, std::memory_order_relaxed);
  }
  TagScope tag(kPhysA);
  __imp__sub_825051A8(ctx, base);
}
// Called indirectly; its join wait (phase C side) is in a callee.
REX_HOOK_RAW(sub_825047B0) {
  TagScope tag(kPhysC);
  __imp__sub_825047B0(ctx, base);
}
// The skinning dispatch's wait (expected to be zero).
REX_HOOK_RAW(sub_8251D3F0) {
  TagScope tag(kSkin);
  __imp__sub_8251D3F0(ctx, base);
}
