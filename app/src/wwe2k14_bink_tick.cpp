// The movie worker decodes pending frames, advances frames whose presentation
// time has elapsed, clears its wake flag, then publishes the decoded surfaces.
// An advance can leave another decode pending. Keep that work scheduled on the
// existing worker, with its original decode and surface publication sequence.
#include <chrono>
#include <cstdint>
#include <cstring>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/system/xmemory.h>

#ifdef __SWITCH__
#include <switch.h>
extern "C" bool RexSwitchSetCurrentThreadPriorityOk(int priority);
#endif

REXCVAR_DEFINE_BOOL(wwe2k14_bink_drain_ready_frames, false, "WWE2K14/Bink",
                    "Keep the existing movie worker awake when its frame "
                    "advance has left another frame ready to "
                    "decode, rather than waiting for a new game tick. Requires "
                    "async decode off");
REXCVAR_DECLARE(bool, wwe2k14_bink_async_decode);
REXCVAR_DECLARE(bool, wwe2k14_bink_decode_stats);
REXCVAR_DEFINE_INT32(wwe2k14_bink_worker_priority, 0, "WWE2K14/Bink",
                      "Switch priority of the game's existing movie worker; 0 leaves it unchanged. "
                      "Does not create a decoder thread or change its core mask")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REX_EXTERN(__imp__sub_82806200);

namespace {
uint32_t Word(uint8_t *base, uint32_t address) {
  const auto *p = rex::memory::GuestPtr<const uint8_t *>(base, address);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 |
         p[3];
}
} // namespace

REX_HOOK_RAW(sub_82806200) {
  const uint32_t manager = ctx.r3.u32;
  const bool worker = uint32_t(ctx.lr) == 0x828069C0;
#ifdef __SWITCH__
  if (worker) {
    static thread_local bool configured = false;
    if (!configured) {
      configured = true;
      const int want = REXCVAR_GET(wwe2k14_bink_worker_priority);
      if (want > 0) {
        const int priority = want < 0x2D ? 0x2D : (want > 0x3B ? 0x3B : want);
        const bool ok = RexSwitchSetCurrentThreadPriorityOk(priority);
        u64 thread_id = 0;
        svcGetThreadId(&thread_id, CUR_THREAD_HANDLE);
        REXLOG_INFO("[binktick] original movie worker {} priority {:#x} ({})", thread_id,
                    priority, ok ? "ok" : "FAILED");
      }
    }
  }
#endif
  __imp__sub_82806200(ctx, base);
  if (!worker || !REXCVAR_GET(wwe2k14_bink_drain_ready_frames) ||
      REXCVAR_GET(wwe2k14_bink_async_decode))
    return;
  const uint32_t count = Word(base, manager + 8),
                 list = Word(base, manager + 4);
  if (!list || count > 64)
    return;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t movie = Word(base, list + i * 4);
    if (!movie || Word(base, movie + 4) || Word(base, movie + 8) ||
        !Word(base, movie + 12) || Word(base, movie + 20) ||
        Word(base, movie + 24))
      continue;
    // These are the original decoder's eligibility tests (sub_82806590).
    const uint32_t wake = __builtin_bswap32(1u);
    std::memcpy(rex::memory::GuestPtr<uint8_t *>(base, manager + 12), &wake,
                sizeof(wake));
    rex::memory::MarkStoreCardsAt(base, manager + 12, 4);
    if (REXCVAR_GET(wwe2k14_bink_decode_stats)) {
      using Clock = std::chrono::steady_clock;
      static auto report = Clock::now();
      static uint32_t frames = 0;
      ++frames;
      if (Clock::now() - report >= std::chrono::seconds(1)) {
        REXLOG_INFO("[binktick] {} ready frames kept the movie worker awake",
                    frames);
        frames = 0;
        report = Clock::now();
      }
    }
    break;
  }
}
