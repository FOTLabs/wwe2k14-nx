// See wwe2k14_renderer_stats.h.
#include "wwe2k14_renderer_stats.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

// wwe2k14 (2026-11-13): Scope (the header) and stageprof::OnCommand (wwe2k14_stage_prof.cpp).
REXCVAR_DEFINE_BOOL(wwe2k14_lean_timing, false, "WWE2K14",
                    "Diagnostics cost: the Direct3D hooks (draws, clears, resolves) are timed only while "
                    "wwe2k14_stage_prof is on, by the system tick, and only counted otherwise (the [frames] line then "
                    "shows their ms as 0); and wwe2k14_stage_prof's per-command count is a plain load and store with "
                    "no thread-local read. Off: two steady_clock reads and two atomic adds every hooked call, always, "
                    "and the atomic per command, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace wwe2k14::stats {

Counter g_counters[kKinds];
std::atomic<uint64_t> g_dropped[kDroppedKinds];
std::atomic<int8_t> g_scope_mode{-1};  // wwe2k14 (2026-11-13)

int8_t LatchScopeMode() {
  const int8_t m = !REXCVAR_GET(wwe2k14_lean_timing) ? kScopeClock
                   : ::wwe2k14::stageprof::On()       ? kScopeTicks
                                                      : kScopeCount;
  g_scope_mode.store(m, std::memory_order_relaxed);
  return m;
}

namespace {

constexpr uint64_t kFrames = 300;

#if defined(_WIN32)
uint64_t Ticks(const FILETIME& kernel, const FILETIME& user) {
  const auto value = [](const FILETIME& t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
  return value(kernel) + value(user);  // 100 ns units
}
double ProcessCpuMs() {
  FILETIME create, exit, kernel, user;
  return GetProcessTimes(GetCurrentProcess(), &create, &exit, &kernel, &user) ? Ticks(kernel, user) / 1.0e4 : 0.0;
}
double ThreadCpuMs() {
  FILETIME create, exit, kernel, user;
  return GetThreadTimes(GetCurrentThread(), &create, &exit, &kernel, &user) ? Ticks(kernel, user) / 1.0e4 : 0.0;
}
#else
double ProcessCpuMs() { return 0.0; }
double ThreadCpuMs() { return 0.0; }
#endif

}  // namespace

void OnFrame(uint64_t game_frame, bool renut) {
  // This function only formats diagnostics; the watchdog reads draw counters directly.
  const auto* logger = rex::GetLoggerRaw(rex::log::core());
  if (!logger || !logger->should_log(spdlog::level::info)) return;
  static auto last = std::chrono::steady_clock::now();
  static double last_process = ProcessCpuMs(), last_thread = ThreadCpuMs();
  if (game_frame % kFrames) return;
  const auto now = std::chrono::steady_clock::now();
  const double frame_ms = std::chrono::duration<double, std::milli>(now - last).count() / kFrames;
  const double process = ProcessCpuMs(), thread = ThreadCpuMs();
  const double process_ms = (process - last_process) / kFrames, thread_ms = (thread - last_thread) / kFrames;
  last = now;
  last_process = process;
  last_thread = thread;

  double calls[kKinds], ms[kKinds];
  for (int i = 0; i < kKinds; ++i) {
    calls[i] = double(g_counters[i].calls.exchange(0, std::memory_order_relaxed)) / kFrames;
    ms[i] = double(g_counters[i].ns.exchange(0, std::memory_order_relaxed)) / 1.0e6 / kFrames;
  }
  uint64_t dropped[kDroppedKinds];
  for (int i = 0; i < kDroppedKinds; ++i) dropped[i] = g_dropped[i].exchange(0, std::memory_order_relaxed);

  REXLOG_INFO("[frames] {} frame {}: {:.1f} fps, {:.2f} ms; CPU ms/frame: swap thread {:.2f}, process {:.2f}; per frame "
              "(calls, ms): indexed {:.1f} {:.2f}, begin {:.1f} {:.2f}, clear {:.1f} {:.2f}, resolve {:.1f} {:.2f}; "
              "dropped: vs {} decl {} ps {}; type-0 fetches: bound by base {}, no header {}{}",
              renut ? "renut" : "xenos", game_frame, 1000.0 / frame_ms, frame_ms, thread_ms, process_ms, calls[kIndexed],
              ms[kIndexed], calls[kBegin], ms[kBegin], calls[kClear], ms[kClear], calls[kResolve], ms[kResolve],
              dropped[kDroppedNoVertexShader], dropped[kDroppedNoDeclaration], dropped[kDroppedNoPixelShader], dropped[kFetchByBase], dropped[kFetchNoHeader],
              HooksTimed() ? "" : " (calls not timed: wwe2k14_lean_timing with wwe2k14_stage_prof off)");
}

}  // namespace wwe2k14::stats
