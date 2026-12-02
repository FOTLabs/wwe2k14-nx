// wwe2k14 (2026-11-21): Bink 2 movies decode on their own thread, so movie audio keeps up on the Switch.
//
// The game plays movies with the standard Bink loop, once per 60 Hz game tick (its movie object: sub_82806158 per
// tick, sub_82805608 decode):
//   BinkWait (sub_8359B430) -> BinkNextFrame (sub_8359E6F0) -> BinkDoFrame (sub_8359E6E8)
// opened by sub_8359E140 (flags | BINKSNDTRACK 0x4000). Bink 2 decodes a frame's video AND its audio in BinkDoFrame
// (skipping DoFrame for every other frame cut the audio to 13 of the 16 buffers a second it needs), on the calling
// thread: the game links no async decode (RAD's thread wrapper sub_835C31C8 only starts "Bink Snd" and "Bink IO").
//
// On the Switch a 1280x704 frame takes ~26 ms (the movie thread at ~77 % of its core at 29.97 fps; ~8 ms on the PC),
// i.e. two game ticks. Called once per tick, the loop can then never run faster than 30 fps, so every frame that
// decodes late (frame times vary ~1.6x) costs a tick that is never caught up: the movie falls behind, its audio with
// it, and Bink's XAudio2 voice runs dry every ~2 s (console150 [binkvoice]: queue 0 every ~2.1 s, 1-2 % short).
// The PC with 25 ms added to each decode (wwe2k14_bink_slow_ms) reproduces it exactly: 20-21 frames a second and the
// voice queue falling 12 -> 0.
//
// wwe2k14_bink_async_decode does what Bink 2's own async API (BinkDoFrameAsync) is for: BinkDoFrame runs on a
// dedicated guest thread ("Bink Decode") and the game's call returns at once. While a movie's decode is in flight,
// BinkWait on it answers "wait" (its own meaning: the next frame is not ready) without entering Bink, and every other
// Bink call the game makes waits for the decodes in flight first (Bink's rule for async decoding: nothing else on a
// movie while it decodes). Bink decodes into the frame buffer set that is not on screen (the game registers two per
// movie, sub_828057B8), so the frame being drawn is never the one being written. The decode is no longer tied to the
// game's ticks: it can start the moment the previous frame is shown and run across tick boundaries, so a late frame
// is caught up (up to ~1/26 ms = 38 fps on the Switch) instead of lost.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/system/xthread.h>

#ifdef _WIN32
#include <windows.h>
#endif

#ifdef __SWITCH__
#include <switch.h>
extern "C" bool RexSwitchSetCurrentThreadPriorityOk(int priority);
#endif

REXCVAR_DEFINE_BOOL(wwe2k14_bink_async_decode, false, "WWE2K14",
                    "Bink movies decode on their own thread (BinkDoFrame off the game's movie loop), so a movie that "
                    "decodes slower than the game ticks catches up instead of falling behind with its audio (the "
                    "movie audio dropouts). false = decoded on the game thread, as the game does. Off: on the Switch the other cores are busy, so the decode thread ran at half speed (40-58 ms a frame, console98) and the game drew frames mid-decode (flicker)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_bink_decode_priority, 0x3A, "WWE2K14",
                     "Switch: Horizon priority of the Bink decode thread (0x3B = the guest threads' own; 0x3A lets it "
                     "preempt them so a decode is not time-sliced away)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_bink_decode_mask, 0xE, "WWE2K14",
                     "Switch: core mask of the Bink decode thread (0xE = cores 1-3, off the main thread's core 0; "
                     "0 = unchanged)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_bink_wait_budget_ms, 16, "WWE2K14/Bink",
                     "When the game asks a tick after handing a movie frame over whether the next is ready and its "
                     "decode is still running, wait up to this many milliseconds for it rather than lose another tick "
                     "(0 = never wait)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_bink_tick_load_ms, 0, "WWE2K14/Diagnostics",
                     "Testing: milliseconds of other work added to the game's thread at each movie frame (the Switch "
                     "tick's own load), so the PC models a decode that shares the tick with the game");
REXCVAR_DEFINE_INT32(wwe2k14_bink_slow_ms, 0, "WWE2K14/Diagnostics",
                     "Testing only: every BinkDoFrame takes this many ms longer (a PC stand-in for the Switch's "
                     "slower movie decode); 0 = off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(wwe2k14_bink_decode_stats, false, "WWE2K14/Diagnostics",
                    "Log BinkDoFrame time (mean, max), frames decoded and the game's waits on the decode thread once "
                    "per second while a movie plays")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#ifdef _WIN32
REXCVAR_DEFINE_BOOL(wwe2k14_bink_probe_0400, false, "WWE2K14/Diagnostics",
                    "PC testing only: replace the title movie with season/0400.bik2 for repeatable decoder measurements")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#endif

// The Bink entry points the game calls (every call from game code into Bink 2, 0x83596000-0x835CFFFF).
REX_EXTERN(__imp__sub_8359E140);  // BinkOpen (name, flags)
REX_EXTERN(__imp__sub_8359E6E8);  // BinkDoFrame
REX_EXTERN(__imp__sub_8359B430);  // BinkWait
REX_EXTERN(__imp__sub_8359E6F0);  // BinkNextFrame
REX_EXTERN(__imp__sub_8359EBC8);  // BinkClose
REX_EXTERN(__imp__sub_8359B7D8);  // summary (the game's progress percentage)
REX_EXTERN(__imp__sub_8359AB88);  // frame buffer registration
REX_EXTERN(__imp__sub_8359B9C8);  // track volume
REX_EXTERN(__imp__sub_8359BFC8);  // track id
REX_EXTERN(__imp__sub_8359BA60);  // speaker volumes
REX_EXTERN(__imp__sub_8359AC90);
REX_EXTERN(__imp__sub_8359E8A8);
REX_EXTERN(__imp__sub_8359C1A0);
REX_EXTERN(__imp__sub_8359C1A8);
REX_EXTERN(__imp__sub_835996C0);

namespace {

uint32_t Be32(uint8_t *base, uint32_t a) {
  const auto *p = rex::memory::GuestPtr<const uint8_t *>(base, a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
}
using Clock = std::chrono::steady_clock;
double Ms(Clock::duration d) {
  return std::chrono::duration<double, std::milli>(d).count();
}
bool ThreadCpuMs(double &value) {
#ifdef __SWITCH__
  u64 ticks = 0;
  const Handle handle = threadGetCurHandle();
  if (!handle || R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, handle, UINT64_MAX)))
    return false;
  value = double(ticks) * 1000.0 / armGetSystemTickFreq();
  return true;
#elif defined(_WIN32)
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
    return false;
  const uint64_t kernel_ticks = uint64_t(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime;
  const uint64_t user_ticks = uint64_t(user.dwHighDateTime) << 32 | user.dwLowDateTime;
  value = double(kernel_ticks + user_ticks) / 10000.0;
  return true;
#else
  return false;
#endif
}
// Testing: busy for this long (a sleep is rounded up to the Windows timer's 15.6 ms, and the Switch's cost is CPU time).
void Spin(int ms) {
  const auto end = Clock::now() + std::chrono::milliseconds(ms);
  while (Clock::now() < end) {
  }
}

// Per-second figures (wwe2k14_bink_decode_stats), kept under the decode mutex.
struct Stats {
  Clock::time_point report = Clock::now();
  uint32_t frames = 0, not_ready = 0, waits = 0, last_wait = 0;
  double decode_ms = 0, decode_max = 0, wait_ms = 0, latency_ms = 0, latency_max = 0;
  double decode_cpu_ms = 0, decode_cpu_max = 0;
  uint32_t decode_cpu_frames = 0;
  uint32_t handed = 0;
  uint32_t bink = 0;
};

struct Decoder {
  std::mutex mutex;
  std::condition_variable wake, done;
  std::deque<uint32_t> queue;     // movies waiting for the decode thread
  std::vector<uint32_t> pending;  // movies queued or decoding
  bool started = false, failed = false;
  std::unordered_map<uint32_t, uint32_t> polls;  // per movie: the game's readiness checks since its last hand-off
  Clock::time_point queued_at;       // when the game last handed a frame over
  rex::system::object_ref<rex::system::XThread> thread;
  Stats stats;
};
Decoder &D() {
  static Decoder *d = new Decoder();  // never destroyed: the decode thread lives until the process ends
  return *d;
}

// Only the game's own calls are routed: Bink calls some of these entry points itself (from its sound and IO threads
// too), and those must neither wait for a decode nor be handed off.
bool FromGame(const PPCContext &ctx) {
  const uint32_t lr = uint32_t(ctx.lr);
  return lr < 0x83596000u || lr >= 0x835D0000u;
}

bool Pending(Decoder &d, uint32_t bink) {
  return std::find(d.pending.begin(), d.pending.end(), bink) != d.pending.end();
}

void DecodeNow(PPCContext &ctx, uint8_t *base, uint32_t bink) {
  static const int slow_ms = REXCVAR_GET(wwe2k14_bink_slow_ms);
  static const bool stats = REXCVAR_GET(wwe2k14_bink_decode_stats);
  if (slow_ms > 0)
    Spin(slow_ms);
  double cpu_before = 0, cpu_after = 0;
  const bool cpu_valid = stats && ThreadCpuMs(cpu_before);
  const auto start = Clock::now();
  ctx.r3.u64 = bink;
  __imp__sub_8359E6E8(ctx, base);
  if (!stats)
    return;
  const double ms = Ms(Clock::now() - start);
  const bool cpu_measured = cpu_valid && ThreadCpuMs(cpu_after);
  const double cpu_ms = cpu_measured ? cpu_after - cpu_before : 0.0;
  Decoder &d = D();
  std::lock_guard<std::mutex> lock(d.mutex);
  Stats &s = d.stats;
  ++s.frames;
  s.decode_ms += ms;
  s.decode_max = std::max(s.decode_max, ms);
  if (cpu_measured) {
    ++s.decode_cpu_frames;
    s.decode_cpu_ms += cpu_ms;
    s.decode_cpu_max = std::max(s.decode_cpu_max, cpu_ms);
  }
  s.bink = bink;
  if (Clock::now() - s.report >= std::chrono::seconds(1)) {
    REXLOG_INFO("[bink] decode: {} frames, mean {:.2f} ms, max {:.2f} ms; frame {}/{}; the game: {} ticks not ready, "
                "{} waits ({:.1f} ms, last in sub_{:08X}); hand-off to done {:.1f} ms mean, {:.1f} max",
                s.frames, s.decode_ms / s.frames, s.decode_max, Be32(base, bink + 12), Be32(base, bink + 8),
                s.not_ready, s.waits, s.wait_ms, s.last_wait,
                s.handed ? s.latency_ms / s.handed : 0.0, s.latency_max);
    if (s.decode_cpu_frames) {
      REXLOG_INFO("[bink] decode CPU: {:.2f} ms mean, {:.2f} max ({} frames); elapsed {:.2f} ms mean",
                  s.decode_cpu_ms / s.decode_cpu_frames, s.decode_cpu_max, s.decode_cpu_frames,
                  s.decode_ms / s.frames);
    }
    s = Stats{};
  }
}

// The decode thread's body: a guest thread (own stack and context) whose entry is this host function.
void DecodeThreadMain(PPCContext &ctx, uint8_t *base) {
#ifdef __SWITCH__
  const int priority = REXCVAR_GET(wwe2k14_bink_decode_priority);
  const uint32_t mask = uint32_t(REXCVAR_GET(wwe2k14_bink_decode_mask)) & 0xF;
  const bool prio_ok = priority > 0 && RexSwitchSetCurrentThreadPriorityOk(std::clamp(priority, 0x2D, 0x3B));
  const bool mask_ok = !mask || R_SUCCEEDED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, mask));
  REXLOG_INFO("[bink] decode thread started: priority {:#x} ({}), core mask {:#x} ({})", priority,
              prio_ok ? "ok" : "FAILED", mask, mask ? (mask_ok ? "ok" : "FAILED") : "unchanged");
#else
  REXLOG_INFO("[bink] decode thread started");
#endif
  Decoder &d = D();
  for (;;) {
    uint32_t bink;
    {
      std::unique_lock<std::mutex> lock(d.mutex);
      d.wake.wait(lock, [&] { return !d.queue.empty(); });
      bink = d.queue.front();
      d.queue.pop_front();
    }
    DecodeNow(ctx, base, bink);
    {
      std::lock_guard<std::mutex> lock(d.mutex);
      const double latency = Ms(Clock::now() - d.queued_at);
      ++d.stats.handed;
      d.stats.latency_ms += latency;
      d.stats.latency_max = std::max(d.stats.latency_max, latency);
      d.pending.erase(std::find(d.pending.begin(), d.pending.end(), bink));
    }
    d.done.notify_all();
  }
}

// Started on the first decode; false (and the game decodes on its own thread, as before) if it cannot be.
bool EnsureDecodeThread(Decoder &d) {
  if (d.started || d.failed)
    return d.started;
  auto *runtime = rex::Runtime::instance();
  auto *dispatcher = runtime ? runtime->function_dispatcher() : nullptr;
  auto *kernel = REX_KERNEL_STATE();
  const uint32_t entry = dispatcher ? dispatcher->AllocateThunk(&DecodeThreadMain, 0) : 0;
  if (!entry || !kernel) {
    REXLOG_ERROR("[bink] no decode thread (entry {:08X}): movies decode on the game thread", entry);
    d.failed = true;
    return false;
  }
  d.thread = rex::system::object_ref<rex::system::XThread>(
      new rex::system::XThread(kernel, 0x40000, 0, entry, 0, 0, true));
  d.thread->set_name("Bink Decode");
  const rex::X_STATUS status = d.thread->Create();
  if (XFAILED(status)) {
    REXLOG_ERROR("[bink] decode thread creation failed ({:08X}): movies decode on the game thread", status);
    d.thread.reset();
    d.failed = true;
    return false;
  }
  d.started = true;
  return true;
}

// Before any other Bink call from the game: the decode in flight is finished (Bink's rule for async decoding). A call
// on one movie (bink != 0: its first argument is the HBINK) waits for that movie's decode only; any other call for
// every decode in flight.
void WaitDecodes(uint32_t addr, uint32_t bink) {
  if (!REXCVAR_GET(wwe2k14_bink_async_decode))
    return;
  Decoder &d = D();
  std::unique_lock<std::mutex> lock(d.mutex);
  const auto busy = [&] { return bink ? Pending(d, bink) : !d.pending.empty(); };
  if (!busy())
    return;
  const auto start = Clock::now();
  d.done.wait(lock, [&] { return !busy(); });
  ++d.stats.waits;
  d.stats.wait_ms += Ms(Clock::now() - start);
  d.stats.last_wait = addr;
}

}  // namespace

// BinkOpen as the game calls it: r3 the file name, r4 the open flags; returns the HBINK (Width +0, Height +4,
// Frames +8, FrameNum +12, FrameRate +20, FrameRateDiv +24).
REX_HOOK_RAW(sub_8359E140) {
  uint32_t name = ctx.r3.u32;
#ifdef _WIN32
  if (REXCVAR_GET(wwe2k14_bink_probe_0400) && name &&
      std::strcmp(rex::memory::GuestPtr<const char *>(base, name), "GAME:\\movies\\title_logo.bik2") == 0) {
    // Keep the filename alive for the movie's IO thread as well as BinkOpen itself.
    static const uint32_t probe_name = [&] {
      constexpr char path[] = "GAME:\\movies\\season\\0400.bik2";
      const uint32_t address = REX_KERNEL_STATE()->memory()->SystemHeapAlloc(sizeof(path));
      if (address)
        std::memcpy(rex::memory::GuestPtr<char *>(base, address), path, sizeof(path));
      return address;
    }();
    if (probe_name) {
      name = probe_name;
      ctx.r3.u64 = name;
      ctx.r4.u64 &= ~uint64_t(0x00100000);  // Match the normal 0400 movie's open flags (no alpha request).
      REXLOG_INFO("[binkprobe] replacing the title movie with season/0400.bik2");
    }
  }
#endif
  const uint32_t flags = ctx.r4.u32;
  __imp__sub_8359E140(ctx, base);
  const uint32_t bink = ctx.r3.u32;
  const char *path = name ? rex::memory::GuestPtr<const char *>(base, name) : "";
  if (bink) {
    REXLOG_INFO("[bink] open '{}' flags {:08X}: {}x{}, {} frames at {}/{} fps", path, flags, Be32(base, bink),
                Be32(base, bink + 4), Be32(base, bink + 8), Be32(base, bink + 20), Be32(base, bink + 24));
  } else {
    REXLOG_WARN("[bink] open '{}' flags {:08X} failed", path, flags);
  }
}

// BinkDoFrame: handed to the decode thread. The game does not read its result (sub_82805608).
REX_HOOK_RAW(sub_8359E6E8) {
  static const bool async = REXCVAR_GET(wwe2k14_bink_async_decode);
  static const int tick_load_ms = REXCVAR_GET(wwe2k14_bink_tick_load_ms);
  const auto tick_load = [&] {
    if (tick_load_ms > 0 && FromGame(ctx))
      Spin(tick_load_ms);
  };
  const uint32_t bink = ctx.r3.u32;
  Decoder &d = D();
  if (async && bink && FromGame(ctx)) {
    std::unique_lock<std::mutex> lock(d.mutex);
    if (EnsureDecodeThread(d)) {
      // The game decodes a movie again only after BinkNextFrame, which waited for its last decode.
      d.done.wait(lock, [&] { return !Pending(d, bink); });
      d.pending.push_back(bink);
      d.queue.push_back(bink);
      d.queued_at = Clock::now();
      d.polls[bink] = 0;
      lock.unlock();
      d.wake.notify_one();
      tick_load();
      ctx.r3.u64 = 0;
      return;
    }
  }
  tick_load();
  DecodeNow(ctx, base, bink);
}

// BinkWait: while the movie's next frame is still decoding, it is not ready - "wait", without entering Bink.
REX_HOOK_RAW(sub_8359B430) {
  if (REXCVAR_GET(wwe2k14_bink_async_decode) && FromGame(ctx)) {
    static const int budget_ms = REXCVAR_GET(wwe2k14_bink_wait_budget_ms);
    const uint32_t bink = ctx.r3.u32;
    Decoder &d = D();
    std::unique_lock<std::mutex> lock(d.mutex);
    // The game hands a frame over, asks for the next later in the same tick, and once a tick after that; the next
    // frame is handed over the tick after the answer is "ready". A decode still running at that second check is waited
    // for (up to the budget): otherwise a decode a little longer than a tick costs three ticks, not two - 20 frames
    // a second rather than 30, and the movie's sound runs short. The first check never waits, so a decode never
    // lengthens the tick that handed it over.
    if (Pending(d, bink) && ++d.polls[bink] >= 2 && budget_ms > 0) {
      const auto t0 = Clock::now();
      d.done.wait_for(lock, std::chrono::milliseconds(budget_ms), [&] { return !Pending(d, bink); });
      ++d.stats.waits;
      d.stats.wait_ms += Ms(Clock::now() - t0);
      d.stats.last_wait = 0x8359B430;
    }
    if (Pending(d, bink)) {
      ++d.stats.not_ready;
      ctx.r3.u64 = 1;
      return;
    }
  }
  __imp__sub_8359B430(ctx, base);
}

#define WWE_BINK_AFTER_DECODES(addr, per_movie)                            REX_HOOK_RAW(sub_##addr) {                                                  if (FromGame(ctx))                                                          WaitDecodes(0x##addr, (per_movie) ? ctx.r3.u32 : 0);                    __imp__sub_##addr(ctx, base);                                           }
// Per movie: the game passes the HBINK first (BinkNextFrame, BinkClose, the summary, frame buffer registration, the
// volume and track calls). The rest wait for every decode.
WWE_BINK_AFTER_DECODES(8359E6F0, true)
WWE_BINK_AFTER_DECODES(8359EBC8, true)
// sub_8359B7D8 (realtime stats: timing counters the game polls each tick) runs alongside a decode; waiting there serialised the decode with the game tick.
WWE_BINK_AFTER_DECODES(8359AB88, true)
WWE_BINK_AFTER_DECODES(8359B9C8, true)
WWE_BINK_AFTER_DECODES(8359BFC8, true)
WWE_BINK_AFTER_DECODES(8359BA60, true)
WWE_BINK_AFTER_DECODES(8359AC90, true)
WWE_BINK_AFTER_DECODES(8359E8A8, false)
WWE_BINK_AFTER_DECODES(8359C1A0, false)
WWE_BINK_AFTER_DECODES(8359C1A8, false)
WWE_BINK_AFTER_DECODES(835996C0, false)
#undef WWE_BINK_AFTER_DECODES
