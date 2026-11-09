// See wwe2k14_debug_watch.h. Nothing here pauses a thread: guest registers and stacks are read as they stand, so a
// running thread can show a stale frame, and a thread blocked in a kernel call shows where it blocked.
#include "wwe2k14_debug_watch.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/system/guest_backtrace.h>
#include <rex/system/kernel_state.h>
#include <rex/system/thread_state.h>
#include <rex/system/xthread.h>
#include <rex/ui/window.h>
#include <rex/ui/windowed_app_context.h>

#include "wwe2k14_renderer_stats.h"

#if REX_PLATFORM_SWITCH
#include <switch.h>
#endif

REXCVAR_DEFINE_INT32(wwe2k14_watch_exit_s, 0, "WWE2K14", "Close the game this many seconds after start (0 = never)");
REXCVAR_DEFINE_INT32(wwe2k14_watch_no_draw_exit_s, 0, "WWE2K14",
                     "Close the game after this many seconds without a draw (0 = never)");
REXCVAR_DEFINE_INT32(wwe2k14_watch_dump_s, 0, "WWE2K14",
                     "With no draw in the last 10 s, log every guest thread this often, up to 8 times (0 = never)");

namespace wwe2k14::debug {
namespace {

constexpr int kBeatSeconds = 5;
constexpr int kCloseAfterDumpSeconds = 5;
constexpr int kForceAfterCloseSeconds = 30;
constexpr int kMaxDumps = 8;

void DumpThreads(const char* why) {
  auto* kernel = REX_KERNEL_STATE();
  if (!kernel) return;
  REXLOG_WARN("[watch] threads ({}):", why);
  for (const auto& thread : kernel->object_table()->GetObjectsByType<rex::system::XThread>()) {
    // A finished thread stays in the table with its stack released.
    if (!thread || !thread->is_guest_thread() || !thread->is_running() || !thread->thread_state()) continue;
    if (!rex::system::GuestReadable(thread->guest_object())) continue;
    const auto* kthread = thread->guest_object<rex::system::X_KTHREAD>();
    if (!kthread) continue;
    const PPCContext& ctx = *thread->thread_state()->context();
    const auto* host = thread->thread();
    // wwe2k14 (2026-11-09): r3 read as a critical section (the argument of a blocked RtlEnterCriticalSection), and the
    // thread's KTHREAD, so a lock's owner can be matched to a thread. A WWE run with the DLC deadlocked with two
    // threads entering the same Wwise section and no other thread running. Layout as X_RTL_CRITICAL_SECTION:
    // lock count at +0x10 (host order), recursion +0x14 and owner +0x18 (big-endian).
    std::string cs;
    const uint32_t r3 = ctx.r3.u32;
    if (r3 >= 0x40000000u && !(r3 & 3) && rex::system::GuestReadable(r3) && rex::system::GuestReadable(r3 + 0x1B)) {
      const uint8_t* p = REX_KERNEL_MEMORY()->TranslateVirtual<const uint8_t*>(r3);
      const int32_t lock_count = *reinterpret_cast<const int32_t*>(p + 0x10);
      const int32_t recursion = *reinterpret_cast<const rex::be<int32_t>*>(p + 0x14);
      const uint32_t owner = *reinterpret_cast<const rex::be<uint32_t>*>(p + 0x18);
      cs = fmt::format(" | as a lock: count {} recursion {} owner {:08X}", lock_count, recursion, owner);
    }
    REXLOG_WARN("[watch]   id {} '{}' kthread {:08X} state {} r1 {:08X} r3 {:08X} r4 {:08X} r5 {:08X} r6 {:08X} | {}{}",
                thread->thread_id(), host ? host->name() : std::string(), thread->guest_object(),
                int(kthread->thread_state), ctx.r1.u32, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                rex::system::GuestBacktrace(ctx, uint32_t(kthread->stack_limit), uint32_t(kthread->stack_base)), cs);
  }
  rex::FlushLogging();
}

[[noreturn]] void ForceExit() {
  REXLOG_ERROR("[watch] the normal close did not finish; ending the process");
  rex::FlushLogging();
#if REX_PLATFORM_SWITCH
  // From this thread, not __libnx_exit: that switches to the main thread's stack while the main thread may be running.
  // The system reports this end as "closed because an error occurred", which is the price of a last resort.
  std::fflush(nullptr);
  svcExitProcess();
#else
  std::_Exit(0);
#endif
}

// On its own thread, so a thread dump that blocks on a lock held by a stuck thread cannot stop the game closing.
void CloseSoon(rex::ui::WindowedAppContext* context, rex::ui::Window* window) {
  std::this_thread::sleep_for(std::chrono::seconds(kCloseAfterDumpSeconds));
  REXLOG_WARN("[watch] closing the game");
  rex::FlushLogging();
  // Ends where HOME ends: the window's listeners stop the title, then the process exits. On the UI thread.
  context->CallInUIThreadDeferred([window] { window->RequestClose(); });
  std::this_thread::sleep_for(std::chrono::seconds(kForceAfterCloseSeconds));
  ForceExit();
}

void Run(rex::ui::WindowedAppContext* context, rex::ui::Window* window) {
  using namespace std::chrono_literals;
  const int exit_s = REXCVAR_GET(wwe2k14_watch_exit_s);
  const int no_draw_exit_s = REXCVAR_GET(wwe2k14_watch_no_draw_exit_s);
  const int dump_s = REXCVAR_GET(wwe2k14_watch_dump_s);
  REXLOG_WARN("[watch] on: close at {} s, or after {} s without a draw; thread dumps every {} s while not drawing",
              exit_s, no_draw_exit_s, dump_s);

  uint64_t draws_seen = 0;
  int since_draw = 0, dumps = 0, since_dump = 0;
  for (int elapsed = 1;; ++elapsed) {
    std::this_thread::sleep_for(1s);
    const uint64_t draws = stats::g_counters[stats::kIndexed].calls.load(std::memory_order_relaxed) +
                           stats::g_counters[stats::kBegin].calls.load(std::memory_order_relaxed);
    since_draw = draws == draws_seen ? since_draw + 1 : 0;
    draws_seen = draws;
    ++since_dump;

    if (elapsed % kBeatSeconds == 0) {
      REXLOG_WARN("[watch] {} s: {} draws, {} clears, {} resolves, {} s since a draw", elapsed, draws,
                  stats::g_counters[stats::kClear].calls.load(std::memory_order_relaxed),
                  stats::g_counters[stats::kResolve].calls.load(std::memory_order_relaxed), since_draw);
    }
    if (dump_s > 0 && since_draw >= 10 && since_dump >= dump_s && dumps < kMaxDumps) {
      ++dumps;
      since_dump = 0;
      DumpThreads("not drawing");
    }

    const bool time_up = exit_s > 0 && elapsed >= exit_s;
    const bool stuck = no_draw_exit_s > 0 && since_draw >= no_draw_exit_s;
    if (!time_up && !stuck) continue;

    REXLOG_WARN("[watch] {} at {} s", stuck ? "no draws" : "time limit", elapsed);
    rex::FlushLogging();
    new std::thread(CloseSoon, context, window);  // Never detached: the Switch cannot.
    DumpThreads("closing");
    return;
  }
}

}  // namespace

void StartWatch(rex::ui::WindowedAppContext& context, rex::ui::Window* window) {
  if (!window || (REXCVAR_GET(wwe2k14_watch_exit_s) <= 0 && REXCVAR_GET(wwe2k14_watch_no_draw_exit_s) <= 0 &&
                  REXCVAR_GET(wwe2k14_watch_dump_s) <= 0)) {
    return;
  }
  // Lives until the process ends. Never detached: pthread_detach is not implemented on the Switch and throws.
  new std::thread(Run, &context, window);
}

}  // namespace wwe2k14::debug
