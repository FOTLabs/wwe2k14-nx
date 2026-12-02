// wwe2k14 (2026-11-08): per-stage frame costs (wwe2k14_stage_prof): the main thread (game + command building), the
// Direct3D thread (the command interpreter and Renut's capture/queue), the render thread and the GPU, per game frame,
// bucketed by draws a frame (light / medium / heavy) with a least-squares fixed + per-draw split. See the .cpp.
#pragma once

#include <atomic>
#include <cstdint>

namespace wwe2k14::stageprof {

// wwe2k14 (2026-11-13): wwe2k14_stage_prof > 0, latched once into a byte (-1: not yet) and read with a plain load.
// It had been a function-local static in the .cpp: a call and a guard load (ldar) at every draw and every command.
extern std::atomic<int8_t> g_on;
bool LatchOn();
inline bool On() {
  const int8_t on = g_on.load(std::memory_order_relaxed);
  return on < 0 ? LatchOn() : on != 0;
}
uint64_t Ticks();           // a cheap monotonic clock (the Switch's system tick; ns on the PC)
uint64_t TicksToNs(uint64_t ticks);  // wwe2k14 (2026-11-13): Ticks() units to ns
void AddCapture(uint64_t);  // ticks spent in one QueueDraw (one draw)
void AddPace(uint64_t);     // ticks in the vblank pacer's sleep (PaceSwap)
void OnCommand();           // one render command interpreted (the Direct3D thread)
void OnSwap();              // a game frame ends (D3DDevice_Swap, the Direct3D thread)
void OnRenderFrame(double busy_ms);  // the render thread (its handle is taken here)
void OnGpu(double ms);

// wwe2k14 (2026-11-14, wwe2k14_spike_ms): cumulative renderer counters (plain relaxed increments, never reset),
// snapshotted at every swap for the per-spike record. Writers: the render thread (draw.cpp, textures.cpp, pipelines).
enum SpikeCounter : int {
  kSpChainMiss,     // draw_run: the previous draw's key not reused
  kSpStreamConv,    // vertex streams converted at a flush (uncached into the ring)
  kSpStreamHashed,  // TrackConvertedStream's whole-stream hashes
  kSpStreamNew,     // copies made into the pool (promotions)
  kSpStreamEvict,   // streams and index ranges dropped by idle eviction
  kSpTexCreated,
  kSpTexUpload,
  kSpPipeBuilt,
  kSpScaled,        // frames the heavy scene drew scaled
  kSpCount
};
extern std::atomic<uint64_t> g_spike_counts[kSpCount];
extern std::atomic<uint32_t> g_spike_hold;  // heavyscale's hold at the last frame end (a gauge)
inline void SpikeCount(SpikeCounter c, uint64_t n = 1) { g_spike_counts[c].fetch_add(n, std::memory_order_relaxed); }

// QueueDraw: capture + delta + push of one draw.
struct CaptureScope {
  uint64_t t0;
  CaptureScope() : t0(On() ? Ticks() : 0) {}
  ~CaptureScope() {
    if (t0) AddCapture(Ticks() - t0);
  }
};

}  // namespace wwe2k14::stageprof
