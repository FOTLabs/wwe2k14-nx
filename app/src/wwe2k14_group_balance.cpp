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
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>
#include <rex/system/xmemory.h>

#include "wwe2k14_physics_boost.h"

REXCVAR_DEFINE_STRING(wwe2k14_group_flip, "", "WWE2K14",
                      "Render task group table entries (comma-separated indices) whose thread is flipped between the "
                      "main thread and the job worker");

REX_EXTERN(__imp__sub_82BB4128);
REX_EXTERN(__imp__sub_824FC918);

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

// Diagnostics: the async object group 24 (sub_825D0438) waits on ([0x836F4CC8], made here): its vtable and event names.
REX_HOOK_RAW(sub_824FC918) {
  const uint32_t obj = ctx.r3.u32;
  __imp__sub_824FC918(ctx, base);
  std::string vt;
  const uint32_t v = Load(base, obj);
  for (uint32_t i = 0; i < 16; ++i) vt += fmt::format(" {:08X}", Load(base, v + i * 4));
  auto str = [&](uint32_t a) { return std::string(rex::memory::GuestPtr<const char *>(base, a)); };
  REXLOG_INFO("[async] object {:08X} vtable {:08X}:{}; events '{}' '{}'", obj, v, vt, str(0x82020000u - 18216u),
              str(0x82020000u - 18236u));
}

// Diagnostics (wwe2k14_rope_log): the frame timing of the rope thread ("BaneRope"; its loop sub_824FAF10 runs the rope
// simulation sub_826C82E0 when kicked by sub_826C82C8) against the main thread's task phase (sub_82C302A0) and group
// 24's wait for it (sub_824FAF70), averaged over 600 task phases, in us.
REXCVAR_DEFINE_BOOL(wwe2k14_rope_log, false, "WWE2K14", "Diagnostics: the rope thread's timing against the task phase");
REX_EXTERN(__imp__sub_82C3B450);
REX_EXTERN(__imp__sub_826C82C8);
REX_EXTERN(__imp__sub_826C82E0);
REX_EXTERN(__imp__sub_824FAF70);
namespace {
int64_t NowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
bool RopeLog() {
  static const bool on = REXCVAR_GET(wwe2k14_rope_log);
  return on;
}
std::atomic<int64_t> g_kick{0}, g_work0{0}, g_work1{0}, g_phase0{0};
std::atomic<int64_t> g_job_wake{0}, g_job_wall{0};  // the worker's job: phase start -> its start, its run
std::atomic<uint32_t> g_job_runs{0};
struct RopeSums {
  int64_t kick_to_phase = 0, kick_to_work = 0, work = 0, phase_to_wait = 0, wait = 0, phase = 0, work_end_to_phase_end = 0;
  uint32_t n = 0, kicked = 0, waited = 0, kick_after_phase = 0;
} g_rs;  // the main thread's (phase / wait hooks run there)
}  // namespace
REX_EXTERN(__imp__sub_82C2FA10);
// The task executor (r3 the task manager, r4 the job index): the worker's (index 1) wake latency and run, from the
// phase start.
REX_HOOK_RAW(sub_82C2FA10) {
  if (!RopeLog()) return __imp__sub_82C2FA10(ctx, base);
  const uint32_t index = ctx.r4.u32;
  const int64_t t0 = NowNs();
  __imp__sub_82C2FA10(ctx, base);
  if (index != 0) {
    g_job_wake.fetch_add(t0 - g_phase0.load());
    g_job_wall.fetch_add(NowNs() - t0);
    g_job_runs.fetch_add(1);
  }
}
REX_HOOK_RAW(sub_826C82C8) {
  wwe2k14::physboost::RopeKick(base);  // wwe2k14 (2026-11-15, i-main-waits): before the kick (timing, lend state)
  if (RopeLog()) g_kick.store(NowNs());
  __imp__sub_826C82C8(ctx, base);
}
REX_HOOK_RAW(sub_826C82E0) {
  wwe2k14::physboost::RopeWorkBegin();  // wwe2k14 (2026-11-15, i-main-waits): the rope thread's simulation
  if (!RopeLog()) {
    __imp__sub_826C82E0(ctx, base);
    wwe2k14::physboost::RopeWorkEnd();
    return;
  }
  g_work0.store(NowNs());
  __imp__sub_826C82E0(ctx, base);
  g_work1.store(NowNs());
  wwe2k14::physboost::RopeWorkEnd();
}
REX_HOOK_RAW(sub_824FAF70) {
  wwe2k14::physboost::TagScope tag(wwe2k14::physboost::kRope);  // [stages] "jobs rope" (2026-11-13)
  // wwe2k14 (2026-11-15, wwe2k14_rope_core0): core 0 lent to the rope thread while main waits here; restored at scope
  // end (declared after the tag, so destroyed before it).
  wwe2k14::physboost::RopeWaitScope rope_lend;
  if (!RopeLog()) return __imp__sub_824FAF70(ctx, base);
  const int64_t t0 = NowNs();
  __imp__sub_824FAF70(ctx, base);
  const int64_t t1 = NowNs(), kick = g_kick.load(), w0 = g_work0.load(), w1 = g_work1.load();
  RopeSums &s = g_rs;
  ++s.waited;
  s.phase_to_wait += t0 - g_phase0.load();
  s.wait += t1 - t0;
  if (kick && w0 >= kick && w1 >= w0) s.kick_to_work += w0 - kick, s.work += w1 - w0, s.work_end_to_phase_end += t1 - w1;
}
// The main thread's task phase starts with its workers' kick (sub_82C3B450; sub_82C302A0 itself is native code).
REX_HOOK_RAW(sub_82C3B450) {
  if (RopeLog()) {
    const int64_t t0 = NowNs(), kick = g_kick.load();
    g_phase0.store(t0);
    RopeSums &s = g_rs;
    ++s.n;
    if (kick && t0 - kick < 40'000'000) ++s.kicked, s.kick_to_phase += t0 - kick;
    if (s.n == 600) {
      auto us = [](int64_t v, uint32_t c) { return c ? double(v) / c / 1000.0 : 0.0; };
      REXLOG_INFO("[rope] {} phases: kicked {} (kick->phase start {:.0f}); group 24 waited {}: phase start->wait "
                  "{:.0f}, wait {:.0f}; rope work: kick->start {:.0f}, work {:.0f}, work end->wait end {:.0f}",
                  s.n, s.kicked, us(s.kick_to_phase, s.kicked), s.waited, us(s.phase_to_wait, s.waited),
                  us(s.wait, s.waited), us(s.kick_to_work, s.waited), us(s.work, s.waited),
                  us(s.work_end_to_phase_end, s.waited));
      const uint32_t jr = g_job_runs.exchange(0);
      REXLOG_INFO("[rope] job worker: {} runs, phase start->job start {:.0f} us, job run {:.0f} us", jr,
                  us(g_job_wake.exchange(0), jr), us(g_job_wall.exchange(0), jr));
      s = RopeSums{};
    }
  }
  __imp__sub_82C3B450(ctx, base);
}
