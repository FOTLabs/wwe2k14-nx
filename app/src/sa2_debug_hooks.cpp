// Temporary boot-debugging hooks: log who calls a function and with which arguments, then call the original.
// Each entry says which crash it is chasing; remove it once the cause is fixed.
//
// Pattern (the setjmp/longjmp case of the fourth boot is written up in docs/sa2-notes.md):
//   extern "C" REX_FUNC(__imp__sub_XXXXXXXX);
//   REX_HOOK_RAW(sub_XXXXXXXX) {
//     REXLOG_WARN("[dbg] sub_XXXXXXXX(r3={:08X}) from lr={:08X}", ctx.r3.u32, uint32_t(ctx.lr));
//     __imp__sub_XXXXXXXX(ctx, base);
//   }

#include <atomic>
#include <chrono>
#include <cstdint>

#include <rex/hook.h>
#include <rex/logging.h>

#include "sa2_capture.h"

#if !SA2_RENUT_RENDERER
namespace {
// WWE 2K14's draw functions: calls per 300 frames, to learn which ones Renut has to take. 82CB1520 BeginVertices and
// 82CB19E0 DrawIndexedVertices are exact twins of MK9's; 82CB9250, 82CB9900, 82CB9D20 have the same flush but match
// nothing MK9 hooks. 82CAE7D0 is a helper of the resolve core.
enum : int { kBegin, kIndexed, k9250, k9900, k9D20, kResolveDraw, kClear, kResolve, kDrawKinds };
std::atomic<uint64_t> g_draw_calls[kDrawKinds];
}  // namespace

#define WWE_COUNT_CALLS(address, kind)                                 \
  extern "C" REX_FUNC(__imp__sub_##address);                           \
  REX_HOOK_RAW(sub_##address) {                                        \
    g_draw_calls[kind].fetch_add(1, std::memory_order_relaxed);        \
    __imp__sub_##address(ctx, base);                                   \
  }
WWE_COUNT_CALLS(82CB1520, kBegin)
WWE_COUNT_CALLS(82CB19E0, kIndexed)
WWE_COUNT_CALLS(82CB9250, k9250)
WWE_COUNT_CALLS(82CB9900, k9900)
WWE_COUNT_CALLS(82CB9D20, k9D20)
WWE_COUNT_CALLS(82CAE7D0, kResolveDraw)
WWE_COUNT_CALLS(82CB4B00, kClear)
WWE_COUNT_CALLS(82CAFB88, kResolve)

// D3DDevice_Swap counts game frames (Renut's Swap hook does it when Renut draws), so the frame capture runs, and logs the
// frame rate every 300 frames. Address from the MK9 census; Jarrodfeng's port hooks the same function.
extern "C" REX_FUNC(__imp__sub_82CB37C0);
REX_HOOK_RAW(sub_82CB37C0) {
  const uint64_t frame = g_sa2_game_frames.fetch_add(1, std::memory_order_relaxed) + 1;
  if (frame % 300 == 0) {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last).count();
    last = now;
    uint64_t n[kDrawKinds];
    for (int i = 0; i < kDrawKinds; ++i) n[i] = g_draw_calls[i].exchange(0, std::memory_order_relaxed);
    REXLOG_INFO("[frames] game frame {}, {:.1f} fps; per frame: begin {:.1f} indexed {:.1f} 9250 {:.1f} 9900 {:.1f} 9D20 {:.1f} "
                "resolve-draw {:.1f} clear {:.1f} resolve {:.1f}",
                frame, 300.0 / seconds, n[kBegin] / 300.0, n[kIndexed] / 300.0, n[k9250] / 300.0, n[k9900] / 300.0,
                n[k9D20] / 300.0, n[kResolveDraw] / 300.0, n[kClear] / 300.0, n[kResolve] / 300.0);
  }
  __imp__sub_82CB37C0(ctx, base);
}
#endif
