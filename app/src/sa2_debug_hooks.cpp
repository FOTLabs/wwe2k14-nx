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
// WWE 2K14 with the emulated GPU: D3DDevice_Swap counts game frames (Renut's Swap hook does it when Renut draws), so the
// frame capture runs, and logs the frame rate every 300 frames. Address from the MK9 census; Jarrodfeng's port hooks the
// same function.
extern "C" REX_FUNC(__imp__sub_82CB37C0);
REX_HOOK_RAW(sub_82CB37C0) {
  const uint64_t frame = g_sa2_game_frames.fetch_add(1, std::memory_order_relaxed) + 1;
  if (frame % 300 == 0) {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last).count();
    last = now;
    REXLOG_INFO("[frames] game frame {}, {:.1f} fps over the last 300", frame, 300.0 / seconds);
  }
  __imp__sub_82CB37C0(ctx, base);
}
#endif
