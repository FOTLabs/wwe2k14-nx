// See wwe2k14_renderer_stats.h.
#include "wwe2k14_renderer_stats.h"

#include <rex/logging.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace wwe2k14::stats {

Counter g_counters[kKinds];
std::atomic<uint64_t> g_dropped[kDroppedKinds];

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
              "dropped: vs {} decl {} ps {}; type-0 fetches: bound by base {}, no header {}",
              renut ? "renut" : "xenos", game_frame, 1000.0 / frame_ms, frame_ms, thread_ms, process_ms, calls[kIndexed],
              ms[kIndexed], calls[kBegin], ms[kBegin], calls[kClear], ms[kClear], calls[kResolve], ms[kResolve],
              dropped[kDroppedNoVertexShader], dropped[kDroppedNoDeclaration], dropped[kDroppedNoPixelShader], dropped[kFetchByBase], dropped[kFetchNoHeader]);
}

}  // namespace wwe2k14::stats
