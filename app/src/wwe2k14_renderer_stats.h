// WWE 2K14: what the game asks the renderer to do and what it costs on the game thread, with either renderer
// (sa2_renderer = xenos or renut, chosen at boot), in one [frames] log line every 300 frames.
//
// Cost is the time inside each Direct3D function as the game sees it, so "indexed" under xenos is the guest's own PM4
// writer and under renut is Renut's hook. Process CPU counts every thread, including the render or command thread.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

#include "wwe2k14_stage_prof.h"  // wwe2k14 (2026-11-13): Ticks, On (Scope's timed mode)

namespace wwe2k14::stats {

enum Kind : int {
  kIndexed,      // D3DDevice_DrawIndexedVertices
  kBegin,        // D3DDevice_BeginVertices
  kClear,        // D3DDevice_ClearF
  kResolve,      // D3DDevice_Resolve
  kKinds,
};

struct Counter {
  std::atomic<uint64_t> calls{0};
  std::atomic<uint64_t> ns{0};
};
extern Counter g_counters[kKinds];

// What Renut's render thread gave up on or had to work around, counted by reason.
enum Dropped : int {
  kDroppedNoVertexShader,   // the vertex shader's container is not in the shader table
  kDroppedNoDeclaration,    // the vertex declaration is not one the renderer knows
  kDroppedNoPixelShader,    // the pixel shader's container is not in the shader table
  kFetchByBase,             // a fetch constant with type 0 and no texture, bound by its base address
  kFetchNoHeader,           // ... with no header known at that address: the null texture
  kDroppedKinds,
};
extern std::atomic<uint64_t> g_dropped[kDroppedKinds];
inline void NoteDropped(Dropped why) { g_dropped[why].fetch_add(1, std::memory_order_relaxed); }

// wwe2k14 (2026-11-13, wwe2k14_lean_timing): how Scope times a call, latched once (-1: not yet).
//   kScopeClock:   steady_clock at both ends (clock_gettime twice a draw), a call count and a time; the key off.
//   kScopeCount:   the call count only (the [frames] line's and the watchdog's); the key on, wwe2k14_stage_prof off.
//   kScopeTicks:   the count and the time by the system tick (stageprof::Ticks); the key on, wwe2k14_stage_prof on.
enum ScopeMode : int8_t { kScopeClock = 0, kScopeCount = 1, kScopeTicks = 2 };
extern std::atomic<int8_t> g_scope_mode;
int8_t LatchScopeMode();
inline int8_t CurrentScopeMode() {
  const int8_t m = g_scope_mode.load(std::memory_order_relaxed);
  return m < 0 ? LatchScopeMode() : m;
}
// Whether the hooks' times are taken (the [frames] line's ms; 0 when only counted).
inline bool HooksTimed() { return CurrentScopeMode() != kScopeCount; }

// Times one call of a Direct3D function for as long as it is in scope.
class Scope {
 public:
  explicit Scope(Kind kind) : kind_(kind), mode_(CurrentScopeMode()) {
    if (mode_ == kScopeClock)
      start_ = std::chrono::steady_clock::now();
    else if (mode_ == kScopeTicks)
      t0_ = ::wwe2k14::stageprof::Ticks();
  }
  ~Scope() {
    if (mode_ == kScopeClock) {
      const auto ns = std::chrono::steady_clock::now() - start_;
      g_counters[kind_].calls.fetch_add(1, std::memory_order_relaxed);
      g_counters[kind_].ns.fetch_add(uint64_t(std::chrono::nanoseconds(ns).count()), std::memory_order_relaxed);
      return;
    }
    g_counters[kind_].calls.fetch_add(1, std::memory_order_relaxed);
    if (mode_ == kScopeTicks)
      g_counters[kind_].ns.fetch_add(::wwe2k14::stageprof::TicksToNs(::wwe2k14::stageprof::Ticks() - t0_),
                                     std::memory_order_relaxed);
  }

 private:
  Kind kind_;
  int8_t mode_;
  std::chrono::steady_clock::time_point start_{};
  uint64_t t0_ = 0;
};

// Called at each Swap, on the game's thread, with the new game frame number.
void OnFrame(uint64_t game_frame, bool renut);

}  // namespace wwe2k14::stats
