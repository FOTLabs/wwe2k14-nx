// wwe2k14 (2026-11-08): per-stage frame costs, to see which per-draw costs lie on the frame's critical path before any
// command-template work (wwe2k14_stage_prof = N: a report every N seconds; 0 off, nothing is timed).
//
// Stages, per game frame (D3DDevice_Swap on the Direct3D thread closes one):
//  - main thread (game logic + command building; it writes the draw commands, sub_82BB27D8 = opcode 21): its CPU time
//    (the kernel's per-thread tick count on the Switch), and its waits: sub_82261F38 (the job events), sub_82C3B908, and
//    sub_82C3BC60 (a synchronous request to the Direct3D thread, which waits for it to drain);
//  - Direct3D thread (sub_82BB53D0 interprets one command a call): its CPU time, its wait for the main thread
//    (sub_82C3BAE0), and of its CPU the time in Renut's QueueDraw (capture, delta, push);
//  - render thread: its CPU time and its busy time a frame; GPU: its frame time.
// No per-draw timer except QueueDraw's (two tick reads a draw). The waits are timed per call (a few hundred a frame).
//
// The report, cumulative over the run: per bucket of draws a frame (menu < 300, light <= 750, medium <= 1200, heavy),
// the mean of each value; then a least-squares fit over the gameplay frames, each value = fixed + per-draw * draws.
#include "wwe2k14_stage_prof.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>

#if defined(__SWITCH__)
#include <switch.h>
#endif

REXCVAR_DEFINE_INT32(wwe2k14_stage_prof, 0, "WWE2K14",
                     "Diagnostics: per-stage frame costs (main, Direct3D thread, capture, render thread, GPU) by draws a "
                     "frame, reported every this many seconds (0 off)");

REX_EXTERN(__imp__sub_82261F38);
REX_EXTERN(__imp__sub_82C3B908);
REX_EXTERN(__imp__sub_82C3BC60);
REX_EXTERN(__imp__sub_82C3BAE0);
REX_EXTERN(__imp__sub_82BB27D8);
REX_EXTERN(__imp__sub_82260588);

namespace wwe2k14::stageprof {

namespace {

enum Role : uint8_t { kNone, kMain, kD3D };
thread_local Role t_role = kNone;

enum Val { kFrame, kMainCpu, kWaitJobs, kWaitB908, kWaitD3D, kMainOther, kD3DCpu, kD3DWait, kPace, kCapture, kInterp,
           kRenderCpu, kRenderBusy, kGpu, kDraws, kWritten, kCmds, kVals };
const char *const kNames[kVals] = {"frame", "main cpu", "main wait jobs", "main wait B908", "main wait d3d",
                                   "main other", "d3d cpu", "d3d wait main", "d3d pace sleep", "capture", "d3d other", "render cpu",
                                   "render busy", "gpu", "draws", "written", "cmds"};
constexpr int kBuckets = 4;
const char *const kBucketNames[kBuckets] = {"menu (<300)", "light (<=750)", "medium (<=1200)", "heavy (>1200)"};

std::atomic<uint64_t> g_pace{0}, g_wait_jobs{0}, g_wait_b908{0}, g_wait_d3d{0}, g_d3d_wait{0}, g_capture{0}, g_draws{0},
    g_written{0}, g_cmds{0}, g_render_busy_us{0}, g_render_frames{0}, g_gpu_us{0}, g_gpu_frames{0};
std::atomic<uint32_t> g_main_handle{0}, g_d3d_handle{0}, g_render_handle{0};

struct Acc {
  double n = 0, sum[kVals] = {};
};
struct Fit {
  double n = 0, sx = 0, sxx = 0, sy[kVals] = {}, sxy[kVals] = {};
};

struct Frame {  // only the Direct3D thread (OnSwap)
  bool started = false;
  uint64_t t = 0, main_cpu = 0, d3d_cpu = 0, render_cpu = 0;
  uint64_t pace = 0, wait_jobs = 0, wait_b908 = 0, wait_d3d = 0, d3d_wait = 0, capture = 0, draws = 0, written = 0, cmds = 0,
           render_us = 0, render_n = 0, gpu_us = 0, gpu_n = 0;
  Acc acc[kBuckets];
  Fit fit;
  uint64_t report_t = 0, report_frames = 0;
} g;

double TicksToMs(uint64_t t) {
#if defined(__SWITCH__)
  return double(t) * 1000.0 / 19200000.0;
#else
  return double(t) / 1e6;
#endif
}

uint32_t CurHandle() {
#if defined(__SWITCH__)
  return threadGetCurHandle();
#else
  return 0;
#endif
}

// A thread's CPU time, in Ticks() units (the Switch: the kernel's count; the PC: none).
uint64_t ThreadCpu(uint32_t h) {
#if defined(__SWITCH__)
  u64 ticks = 0;
  if (h && R_SUCCEEDED(svcGetInfo(&ticks, InfoType_ThreadTickCount, h, UINT64_MAX))) return ticks;
#else
  (void)h;
#endif
  return 0;
}

int Bucket(double draws) { return draws < 300 ? 0 : draws <= 750 ? 1 : draws <= 1200 ? 2 : 3; }

// Only the outermost wait is timed: sub_82C3BC60 waits through sub_82261F38 (counted twice otherwise).
thread_local int t_wait_depth = 0;
template <typename F>
void Timed(std::atomic<uint64_t> &acc, Role role, F &&f) {
  if (!On() || t_role != role || t_wait_depth) return f();
  ++t_wait_depth;
  const uint64_t t0 = Ticks();
  f();
  acc.fetch_add(Ticks() - t0, std::memory_order_relaxed);
  --t_wait_depth;
}

uint64_t Delta(std::atomic<uint64_t> &a, uint64_t &last) {
  const uint64_t v = a.load(std::memory_order_relaxed), d = v - last;
  last = v;
  return d;
}

void Report(double seconds, uint64_t frames) {
  REXLOG_INFO("[stages] {:.1f} s: {:.2f} fps; cumulative, ms a frame (cpu: the thread's own CPU time):", seconds,
              frames / seconds);
  for (int b = 0; b < kBuckets; ++b) {
    const Acc &a = g.acc[b];
    if (a.n < 1) continue;
    std::string line = fmt::format("[stages]   {} {} frames:", kBucketNames[b], uint64_t(a.n));
    for (int v = 0; v < kVals; ++v)
      line += fmt::format(" {} {:.{}f}{}", kNames[v], a.sum[v] / a.n, v >= kDraws ? 0 : 2, v == kVals - 1 ? "" : ",");
    REXLOG_INFO("{}", line);
  }
  const Fit &f = g.fit;
  const double den = f.n * f.sxx - f.sx * f.sx;
  if (f.n < 10 || den <= 0) return;
  std::string line = fmt::format("[stages]   fit over {} gameplay frames, fixed ms + us a draw:", uint64_t(f.n));
  for (int v = 0; v < kDraws; ++v) {
    const double slope = (f.n * f.sxy[v] - f.sx * f.sy[v]) / den, fixed = (f.sy[v] - slope * f.sx) / f.n;
    line += fmt::format(" {} {:.2f} + {:.2f}{}", kNames[v], fixed, slope * 1000.0, v == kDraws - 1 ? "" : ",");
  }
  REXLOG_INFO("{}", line);
}

}  // namespace

bool On() {
  static const bool on = REXCVAR_GET(wwe2k14_stage_prof) > 0;
  return on;
}

uint64_t Ticks() {
#if defined(__SWITCH__)
  return armGetSystemTick();
#else
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}

void AddCapture(uint64_t t) {
  g_capture.fetch_add(t, std::memory_order_relaxed);
  g_draws.fetch_add(1, std::memory_order_relaxed);
}

void AddPace(uint64_t t) { g_pace.fetch_add(t, std::memory_order_relaxed); }

void OnCommand() {
  if (!On()) return;
  if (t_role == kNone) [[unlikely]] {
    t_role = kD3D;
    g_d3d_handle.store(CurHandle());
  }
  g_cmds.fetch_add(1, std::memory_order_relaxed);
}

void OnRenderFrame(double busy_ms) {
  if (!On()) return;
  if (!g_render_handle.load(std::memory_order_relaxed)) g_render_handle.store(CurHandle());
  g_render_busy_us.fetch_add(uint64_t(busy_ms * 1000.0), std::memory_order_relaxed);
  g_render_frames.fetch_add(1, std::memory_order_relaxed);
}

void OnGpu(double ms) {
  if (!On()) return;
  g_gpu_us.fetch_add(uint64_t(ms * 1000.0), std::memory_order_relaxed);
  g_gpu_frames.fetch_add(1, std::memory_order_relaxed);
}

void OnSwap() {
  if (!On()) return;
  const uint64_t now = Ticks();
  const uint64_t main_cpu = ThreadCpu(g_main_handle.load()), d3d_cpu = ThreadCpu(g_d3d_handle.load()),
                 render_cpu = ThreadCpu(g_render_handle.load());
  double v[kVals] = {};
  v[kFrame] = TicksToMs(now - g.t);
  v[kMainCpu] = TicksToMs(main_cpu - g.main_cpu);
  v[kWaitJobs] = TicksToMs(Delta(g_wait_jobs, g.wait_jobs));
  v[kWaitB908] = TicksToMs(Delta(g_wait_b908, g.wait_b908));
  v[kWaitD3D] = TicksToMs(Delta(g_wait_d3d, g.wait_d3d));
  v[kD3DCpu] = TicksToMs(d3d_cpu - g.d3d_cpu);
  v[kD3DWait] = TicksToMs(Delta(g_d3d_wait, g.d3d_wait));
  v[kCapture] = TicksToMs(Delta(g_capture, g.capture));
  v[kPace] = TicksToMs(Delta(g_pace, g.pace));
  v[kRenderCpu] = TicksToMs(render_cpu - g.render_cpu);
  const uint64_t rus = Delta(g_render_busy_us, g.render_us), rn = Delta(g_render_frames, g.render_n);
  const uint64_t gus = Delta(g_gpu_us, g.gpu_us), gn = Delta(g_gpu_frames, g.gpu_n);
  v[kRenderBusy] = rn ? rus / 1000.0 / rn : 0;
  v[kGpu] = gn ? gus / 1000.0 / gn : 0;
  v[kDraws] = double(Delta(g_draws, g.draws));
  v[kWritten] = double(Delta(g_written, g.written));
  v[kCmds] = double(Delta(g_cmds, g.cmds));
#if defined(__SWITCH__)
  v[kMainOther] = v[kFrame] - v[kMainCpu] - v[kWaitJobs] - v[kWaitB908] - v[kWaitD3D];  // other waits, preemption
#else
  v[kMainCpu] = v[kFrame] - v[kWaitJobs] - v[kWaitB908] - v[kWaitD3D];  // the PC: no thread CPU time; frame - waits
#endif
  v[kInterp] = v[kD3DCpu] - v[kCapture];
  g.t = now, g.main_cpu = main_cpu, g.d3d_cpu = d3d_cpu, g.render_cpu = render_cpu;
  if (!g.started || v[kFrame] > 200.0) {  // the first frame, or a load stall
    g.started = true;
    if (!g.report_t) g.report_t = now;
    return;
  }
  Acc &a = g.acc[Bucket(v[kDraws])];
  a.n += 1;
  for (int i = 0; i < kVals; ++i) a.sum[i] += v[i];
  if (v[kDraws] >= 300) {
    Fit &f = g.fit;
    const double x = v[kDraws];
    f.n += 1, f.sx += x, f.sxx += x * x;
    for (int i = 0; i < kVals; ++i) f.sy[i] += v[i], f.sxy[i] += x * v[i];
  }
  ++g.report_frames;
  static const double every_ms = REXCVAR_GET(wwe2k14_stage_prof) * 1000.0;
  const double since = TicksToMs(now - g.report_t);
  if (since >= every_ms) {
    Report(since / 1000.0, g.report_frames);
    g.report_t = now;
    g.report_frames = 0;
  }
}

}  // namespace wwe2k14::stageprof

using namespace wwe2k14::stageprof;

// The draw-command writer (opcode 21; more than one thread calls it): counted.
REX_HOOK_RAW(sub_82BB27D8) {
  if (On()) g_written.fetch_add(1, std::memory_order_relaxed);
  __imp__sub_82BB27D8(ctx, base);
}
// The main thread: the one that arrives at the frame barrier through sub_82260588 (console40's wait stacks).
REX_HOOK_RAW(sub_82260588) {
  if (On() && t_role != kMain) [[unlikely]] {
    t_role = kMain;
    g_main_handle.store(CurHandle());
  }
  __imp__sub_82260588(ctx, base);
}
REX_HOOK_RAW(sub_82261F38) { Timed(g_wait_jobs, kMain, [&] { __imp__sub_82261F38(ctx, base); }); }
REX_HOOK_RAW(sub_82C3B908) { Timed(g_wait_b908, kMain, [&] { __imp__sub_82C3B908(ctx, base); }); }
REX_HOOK_RAW(sub_82C3BC60) { Timed(g_wait_d3d, kMain, [&] { __imp__sub_82C3BC60(ctx, base); }); }
REX_HOOK_RAW(sub_82C3BAE0) { Timed(g_d3d_wait, kD3D, [&] { __imp__sub_82C3BAE0(ctx, base); }); }
