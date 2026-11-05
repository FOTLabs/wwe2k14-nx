// WWE 2K14's job dispatcher, with the reset first. From Jarrodfeng's wwe2k14-recomp, src/job_dispatch_fix.h (BSD-3-Clause,
// games/wwe2k14/LICENSE.jarrodfeng), who reproduced a permanent freeze in the first entrance on a PC held to 4 logical
// processors. The Switch has fewer cores than that.
//
// sub_8251D1F0 (object at [0x83763038]) marks the job pending, wakes the worker (go event, +104), and only then resets the
// done event (+108). On the 360 the reset follows at once. With few cores the woken worker can take the core, finish the
// job and set "done" before the reset, which erases it, and sub_8251D3F0 waits on "done" forever.
//
// Same three steps with the reset first, so "done" can only be set after it was cleared. The instructions were read from
// our disc's image and match his description: offsets +104, +100, +108 and calls of 82262260 and 82C8F0F0.
#include <cstdint>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/ppc/context.h>
#include <rex/system/xmemory.h>

REXCVAR_DEFINE_BOOL(wwe2k14_job_reset_first, true, "WWE2K14",
                    "The job dispatcher clears the job's done event before waking its worker, not after");

REX_EXTERN(__imp__sub_8251D1F0);
REX_EXTERN(sub_82262260);  // SetEvent(handle)
REX_EXTERN(sub_82C8F0F0);  // ResetEvent(handle)

namespace {
uint32_t Load32(uint8_t* base, uint32_t address) {
  const uint8_t* p = rex::memory::GuestPtr<const uint8_t*>(base, address);
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
void Store32(uint8_t* base, uint32_t address, uint32_t value) {
  uint8_t* p = rex::memory::GuestPtr<uint8_t*>(base, address);
  p[0] = uint8_t(value >> 24), p[1] = uint8_t(value >> 16), p[2] = uint8_t(value >> 8), p[3] = uint8_t(value);
}
}  // namespace

REX_HOOK_RAW(sub_8251D1F0) {
  if (!REXCVAR_GET(wwe2k14_job_reset_first)) {
    __imp__sub_8251D1F0(ctx, base);
    return;
  }
  const uint32_t job = Load32(base, 0x83763038u);
  if (!job) return;
  const uint32_t go = Load32(base, job + 104);
  if (!go) return;
  ctx.r3.u64 = Load32(base, job + 108);  // the done event, cleared first
  sub_82C8F0F0(ctx, base);
  Store32(base, job + 100, 1);  // pending
  ctx.r3.u64 = go;              // then wake the worker
  sub_82262260(ctx, base);
}
