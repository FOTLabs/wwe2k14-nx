// wwe2k14 (2026-11-08): rebalancing the render task groups between the main thread and the job worker
// (wwe2k14_group_flip).
//
// The main thread's frame (sub_82260588) runs a 2-job list (sub_82C3B4B8): job 0 on the main thread itself, job 1 on a
// worker; both run the task executor (sub_82C2FA10), which walks ~72 render task groups (passes: each a list of
// objects recording their draws) and claims each through the D3D device's group table (device +136; the claim,
// sub_82BB4F90: entries of 16 bytes {thread (job index), first group, segment, segment size / 512}, a range per entry,
// ended by a segment of -1; a null table gives every group to job 0). Each entry's range records into its own command
// segment (device +104, 68 bytes each, played in segment order), so which thread records an entry does not change the
// command stream's order or the segment's size.
//
// In gameplay the table is a static one at 0x83625190 (set by sub_827B2068 through sub_82BB4128, made current in the
// Direct3D thread's exclusive section). Its split, timed per group on the PC (us a frame): main 0-12 (806), 22 (616),
// 24-26 (498), 32, 50-71 (65) = ~1990; worker 13-21 (130), 23 (23), 27-31 (626), 33-49 (170) = ~950. The main thread is
// the frame's critical path, so flipping an entry's thread to the worker shortens it.
//
// wwe2k14_group_flip: entry indices (comma-separated) whose thread is flipped (0 <-> 1) when the table is first set
// (sub_82BB4128 with it, on the main thread, before the Direct3D thread makes it current: no claim reads it then).
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>
#include <rex/system/xmemory.h>

REXCVAR_DEFINE_STRING(wwe2k14_group_flip, "", "WWE2K14",
                      "Render task group table entries (comma-separated indices) whose thread is flipped between the "
                      "main thread and the job worker");

REX_EXTERN(__imp__sub_82BB4128);

namespace {

constexpr uint32_t kGameplayTable = 0x83625190;

uint32_t Load(uint8_t *base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, rex::memory::GuestPtr<const uint8_t *>(base, a), 4);
  return __builtin_bswap32(v);
}
void Store(uint8_t *base, uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(rex::memory::GuestPtr<uint8_t *>(base, a), &v, 4);
}

}  // namespace

// sub_82BB4128(r3 object, r4 value): object +140 = value (the device's pending group table, and other objects' +140).
REX_HOOK_RAW(sub_82BB4128) {
  static bool done = false;
  if (!done && ctx.r4.u32 == kGameplayTable) {
    done = true;
    const std::string flip = REXCVAR_GET(wwe2k14_group_flip);
    uint32_t entries = 0;
    while (entries < 64 && Load(base, kGameplayTable + entries * 16 + 8) != 0xFFFFFFFF) ++entries;
    const char *p = flip.c_str();
    while (*p) {
      char *end;
      const long i = std::strtol(p, &end, 10);
      if (end == p) break;
      if (i >= 0 && uint32_t(i) < entries) {
        const uint32_t a = kGameplayTable + uint32_t(i) * 16, t = Load(base, a);
        if (t <= 1) Store(base, a, t ^ 1);
        REXLOG_INFO("[groups] entry {} (groups from {}, segment {}): thread {} -> {}", i, Load(base, a + 4),
                    Load(base, a + 8), t, Load(base, a));
      }
      p = *end ? end + 1 : end;
    }
  }
  __imp__sub_82BB4128(ctx, base);
}
