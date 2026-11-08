// wwe2k14 (2026-11-08): per-stage frame costs (wwe2k14_stage_prof): the main thread (game + command building), the
// Direct3D thread (the command interpreter and Renut's capture/queue), the render thread and the GPU, per game frame,
// bucketed by draws a frame (light / medium / heavy) with a least-squares fixed + per-draw split. See the .cpp.
#pragma once

#include <cstdint>

namespace wwe2k14::stageprof {

bool On();
uint64_t Ticks();           // a cheap monotonic clock (the Switch's system tick; ns on the PC)
void AddCapture(uint64_t);  // ticks spent in one QueueDraw (one draw)
void AddPace(uint64_t);     // ticks in the vblank pacer's sleep (PaceSwap)
void OnCommand();           // one render command interpreted (the Direct3D thread)
void OnSwap();              // a game frame ends (D3DDevice_Swap, the Direct3D thread)
void OnRenderFrame(double busy_ms);  // the render thread (its handle is taken here)
void OnGpu(double ms);

// QueueDraw: capture + delta + push of one draw.
struct CaptureScope {
  uint64_t t0;
  CaptureScope() : t0(On() ? Ticks() : 0) {}
  ~CaptureScope() {
    if (t0) AddCapture(Ticks() - t0);
  }
};

}  // namespace wwe2k14::stageprof
