// wwe2k14 (2026-11-11, CPU batch B): where a draw's CPU time goes, by step, on the thread that draws (one thread at a
// time: the render thread, or the Direct3D thread with wwe2k14_render_inline). wwe2k14_draw_prof = true; the report is
// a [drawprof] line with the 10 s report. A step's time runs from the mark before it to the next mark.
#pragma once
#include <cstdint>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#elif defined(__x86_64__)
#include <x86intrin.h>
#endif

namespace renut::gpu::drawprof {
enum Step : uint32_t {
  kOutside,     // not in a draw
  kCapture,     // the delta made (CaptureDelta)
  kApply,       // the delta applied to the drawing side's device (DeviceForDraw)
  kShaders,     // shader records, declaration
  kConstPrep,   // float constants' sources, memexport gather
  kTargets,     // host shaders, targets, depth-only tests
  kTextures,    // textures and samplers
  kViewport,    // booleans, viewport, shared constants
  kGeometry,    // indices, tessellation, exported streams
  kFetchConst,  // vertex fetch data, constants uploaded or pushed
  kPipeline,    // the pipeline key and its lookup
  kBind,        // targets bound, viewport, blend constant, descriptor sets
  kStreams,     // vertex streams bound, the draw recorded
  kAfter,       // after the draw (the capture back to its pool)
  kFills,       // every wwe2k14_draw_kick draws: the vertex buffers read into their host copies
  kTexFills,    // ... the textures
  kKick,        // ... the command list submitted
  kPresent,     // the frame's last item (present); per draw like the rest
  kSteps
};
extern bool g_on;
extern uint64_t g_ticks[kSteps], g_last, g_draws;
extern uint32_t g_step;
inline uint64_t Tick() {
#if defined(__aarch64__)
  uint64_t t;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));
  return t;
#else
  return __rdtsc();
#endif
}
inline void Mark(Step next) {
  if (!g_on) [[likely]]
    return;
  const uint64_t now = Tick();
  g_ticks[g_step] += now - g_last;
  g_last = now;
  g_step = next;
}
void Report();  // one [drawprof] line, then the counters start again
}  // namespace renut::gpu::drawprof
