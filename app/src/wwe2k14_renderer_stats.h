// WWE 2K14: what the game asks the renderer to do and what it costs on the game thread, with either renderer
// (sa2_renderer = xenos or renut, chosen at boot), in one [frames] log line every 300 frames.
//
// Cost is the time inside each Direct3D function as the game sees it, so "indexed" under xenos is the guest's own PM4
// writer and under renut is Renut's hook. Process CPU counts every thread, including the render or command thread.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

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

// Times one call of a Direct3D function for as long as it is in scope.
class Scope {
 public:
  explicit Scope(Kind kind) : kind_(kind), start_(std::chrono::steady_clock::now()) {}
  ~Scope() {
    const auto ns = std::chrono::steady_clock::now() - start_;
    g_counters[kind_].calls.fetch_add(1, std::memory_order_relaxed);
    g_counters[kind_].ns.fetch_add(uint64_t(std::chrono::nanoseconds(ns).count()), std::memory_order_relaxed);
  }

 private:
  Kind kind_;
  std::chrono::steady_clock::time_point start_;
};

// Called at each Swap, on the game's thread, with the new game frame number.
void OnFrame(uint64_t game_frame, bool renut);

}  // namespace wwe2k14::stats
