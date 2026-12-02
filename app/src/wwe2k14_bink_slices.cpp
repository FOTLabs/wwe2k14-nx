// Bink 2 already supports decoding the two halves of a frame independently.
// Split only the codec call; the game's movie worker still prepares, joins and
// publishes each frame synchronously through its original path.
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/system/xthread.h>

REXCVAR_DEFINE_BOOL(wwe2k14_bink_parallel_slices, false, "WWE2K14/Bink",
                    "Decode Bink 2's two slices concurrently, joining before the original movie worker publishes")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_bink_slice_verify_frames, 8, "WWE2K14/Diagnostics",
                     "Compare the first N split frames per movie buffer with serial decoding; disable splitting on mismatch")
    .range(0, 1000000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(wwe2k14_bink_slice_reference_trace, false, "WWE2K14/Diagnostics",
                    "Carry an independent serial image reference while playing split output; report accumulated pixel differences")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_835B8970);
REX_EXTERN(__imp__sub_835B85D8);

namespace {
uint32_t Word(uint8_t* base, uint32_t address) {
  uint32_t value;
  std::memcpy(&value, rex::memory::GuestPtr<const uint8_t*>(base, address), 4);
  return __builtin_bswap32(value);
}
struct Splitter {
  std::mutex mutex;
  std::condition_variable wake, done;
  bool started = false, failed = false, busy = false, queued = false, finished = false;
  std::atomic<bool> mismatch{false};
  std::array<uint64_t, 7> args{};
  PPCContext input{};
  uint32_t fp_state = 0, fp_control = 0, result = 0, checked = 0, seam = 0;
  std::unordered_map<uint64_t, uint32_t> checks_per_buffer;
  uint64_t shadow_key = 0;
  uint32_t differing_frames = 0, worst_pixel_error = 0;
  std::vector<std::vector<uint8_t>> shadow;
  rex::system::object_ref<rex::system::XThread> thread;
};
Splitter& State() {
  static auto* state = new Splitter();
  return *state;
}
void SliceWorker(PPCContext& ctx, uint8_t* base) {
  auto& s = State();
  for (;;) {
    {
      std::unique_lock lock(s.mutex);
      s.wake.wait(lock, [&] { return s.queued; });
      const auto own_stack = ctx.r1;
      const auto own_pcr = ctx.r13;
      std::memcpy(&ctx, &s.input, offsetof(PPCContext, host_counters));
      ctx.r1 = own_stack;
      ctx.r13 = own_pcr;
      ctx.r3.u64 = s.args[0];
      ctx.r4.u64 = s.args[1];
      ctx.r5.u64 = s.args[2];
      ctx.r6.u64 = s.args[3];
      ctx.r7.u64 = s.args[4];
      ctx.r8.u64 = (s.args[5] & ~uint64_t(3)) | 2;
      ctx.r9.u64 = s.args[6];
      ctx.fpscr.csr = s.fp_state;
      ctx.fpscr.setcsr(s.fp_control);
      s.queued = false;
    }
    __imp__sub_835B8970(ctx, base);
    {
      std::lock_guard lock(s.mutex);
      s.result = ctx.r3.u32;
      s.finished = true;
    }
    s.done.notify_all();
  }
}
bool Start(Splitter& s) {
  if (s.started || s.failed) return s.started;
  auto* runtime = rex::Runtime::instance();
  auto* dispatcher = runtime ? runtime->function_dispatcher() : nullptr;
  auto* kernel = REX_KERNEL_STATE();
  const uint32_t entry = dispatcher ? dispatcher->AllocateThunk(&SliceWorker, 0) : 0;
  if (!entry || !kernel) {
    s.failed = true;
    return false;
  }
  // The split codec records four bytes of deferred seam-filter data per
  // 32-pixel block column, preceded by a byte count. Only the lower slice
  // produces these records. Reserve a fallback for callers without a workspace.
  s.seam = kernel->memory()->SystemHeapAlloc(4096);
  if (!s.seam) {
    s.failed = true;
    return false;
  }
  s.thread = rex::system::object_ref<rex::system::XThread>(
      new rex::system::XThread(kernel, 0x40000, 0, entry, 0, 0, true));
  s.thread->set_name("Bink Slice");
  const auto status = s.thread->Create();
  if (XFAILED(status)) {
    REXLOG_ERROR("[binkslice] worker creation failed {:08X}; using serial decoder", status);
    s.thread.reset();
    s.failed = true;
    return false;
  }
  s.started = true;
  REXLOG_INFO("[binkslice] two-slice decoder worker started (original frame publication retained)");
  return true;
}
struct Plane {
  uint32_t address;
  std::vector<uint8_t> before, split;
};
bool Snapshot(uint8_t* base, uint32_t buffers, std::vector<Plane>& planes) {
  // BINKFRAMEBUFFERS: TotalFrames, YA width/height, cRcB width/height,
  // FrameNum, then two sets of four {Allocate, Buffer, BufferPitch} planes.
  if (Word(base, buffers) != 2 || Word(base, buffers + 20) > 1) return false;
  for (uint32_t frame = 0; frame < 2; ++frame) {
    for (uint32_t plane = 0; plane < 4; ++plane) {
      const uint32_t entry = buffers + 24 + frame * 48 + plane * 12;
      const uint32_t address = Word(base, entry + 4), pitch = Word(base, entry + 8);
      if (!address) continue;
      const uint32_t height = Word(base, buffers + ((plane == 0 || plane == 3) ? 8 : 16));
      if (!height || height > 2160 || !pitch || pitch > 8192) return false;
      Plane p{address, std::vector<uint8_t>(size_t(pitch) * height), {}};
      std::memcpy(p.before.data(), rex::memory::GuestPtr<const uint8_t*>(base, address), p.before.size());
      planes.push_back(std::move(p));
    }
  }
  return !planes.empty();
}
}  // namespace

REX_HOOK_RAW(sub_835B8970) {
  auto& s = State();
  const uint32_t buffers = ctx.r3.u32;
  const uint32_t slices = ctx.r8.u32 & 3;
  // Small images are a single slice in this decoder. Leave explicit slice
  // requests alone, and retain the serial path until this experiment is enabled.
  if (!REXCVAR_GET(wwe2k14_bink_parallel_slices) || s.mismatch.load() ||
      !buffers || slices != 3 ||
      !Word(base, buffers + 4) || Word(base, buffers + 4) > 4096 || Word(base, buffers + 8) <= 96) {
    __imp__sub_835B8970(ctx, base);
    return;
  }
  std::unique_lock lock(s.mutex);
  s.done.wait(lock, [&] { return !s.busy; });
  if (s.mismatch.load() || !Start(s)) {
    lock.unlock();
    __imp__sub_835B8970(ctx, base);
    return;
  }
  const PPCContext input = ctx;
  const uint32_t fp_control = ctx.fpscr.getcsr();
  std::vector<Plane> planes;
  const uint64_t key = uint64_t(buffers) << 32 |
                       uint64_t(Word(base, buffers + 4)) << 16 | Word(base, buffers + 8);
  auto& buffer_checks = s.checks_per_buffer[key];
  const bool verify = buffer_checks < uint32_t(REXCVAR_GET(wwe2k14_bink_slice_verify_frames));
  if (verify && !Snapshot(base, buffers, planes)) {
    s.mismatch.store(true);
    lock.unlock();
    REXLOG_WARN("[binkslice] unsupported frame-buffer layout ({}, {}, {}, {}, {}, {}); splitting disabled",
                Word(base, buffers), Word(base, buffers + 4), Word(base, buffers + 8),
                Word(base, buffers + 12), Word(base, buffers + 16), Word(base, buffers + 20));
    __imp__sub_835B8970(ctx, base);
    return;
  }
  const bool diagnostic = REXCVAR_GET(wwe2k14_bink_slice_reference_trace);
  if (verify && (s.shadow_key != key || s.shadow.size() != planes.size())) {
    s.shadow_key = key;
    s.shadow.clear();
    for (const auto& p : planes) s.shadow.push_back(p.before);
  }
  s.busy = s.queued = true;
  s.finished = false;
  s.args = {ctx.r3.u64, ctx.r4.u64, ctx.r5.u64, ctx.r6.u64, ctx.r7.u64, ctx.r8.u64, ctx.r9.u64};
  s.input = ctx;
  const uint32_t seam = input.r9.u32 ? input.r9.u32 : s.seam;
  std::memset(rex::memory::GuestPtr<uint8_t*>(base, seam), 0, 4);
  rex::memory::MarkStoreCardsAt(base, seam, 4);
  s.args[6] = seam;
  s.fp_state = ctx.fpscr.csr;
  s.fp_control = fp_control;
  lock.unlock();
  s.wake.notify_one();
  ctx.r8.u64 = (ctx.r8.u64 & ~uint64_t(3)) | 1;
  // Only the bottom slice produces seam records; keep the top slice from
  // observing or updating the bottom worker's append cursor.
  ctx.r9.u64 = 0;
  __imp__sub_835B8970(ctx, base);
  lock.lock();
  s.done.wait(lock, [&] { return s.finished; });
  const uint32_t decoded = ctx.r3.u32 || s.result;
  // Normally the game's original finalizer performs the seam pass afterwards.
  // For verification, finish it now so we compare completed images. The pass
  // clears its byte count, making the later original finalizer a no-op. A
  // caller without its own workspace also needs us to finish our local one.
  if (verify || !input.r9.u32) {
    ctx.r3.u64 = input.r3.u64;
    ctx.r4.u64 = input.r5.u64;
    ctx.r5.u64 = input.r6.u64;
    ctx.r6.u64 = seam;
    __imp__sub_835B85D8(ctx, base);
  }
  ctx.r3.u64 = decoded;
  if (verify) {
    const uint32_t split_result = ctx.r3.u32;
    size_t plane_index = 0;
    for (auto& p : planes) {
      p.split.resize(p.before.size());
      auto* bytes = rex::memory::GuestPtr<uint8_t*>(base, p.address);
      std::memcpy(p.split.data(), bytes, p.split.size());
      std::memcpy(bytes, s.shadow[plane_index++].data(), p.before.size());
      rex::memory::MarkStoreCardsAt(base, p.address, uint32_t(p.before.size()));
    }
    ctx = input;
    ctx.fpscr.setcsr(fp_control);
    __imp__sub_835B8970(ctx, base);
    bool same = ctx.r3.u32 == split_result;
    size_t different_pixels = 0;
    uint32_t max_error = 0;
    for (size_t n = 0; n < planes.size(); ++n) {
      auto& p = planes[n];
      auto* bytes = rex::memory::GuestPtr<uint8_t*>(base, p.address);
      for (size_t i = 0; i < p.split.size(); ++i) {
        if (bytes[i] != p.split[i]) {
          ++different_pixels;
          max_error = std::max(max_error, uint32_t(std::abs(int(bytes[i]) - int(p.split[i]))));
        }
      }
      // Carry an independent serial reference across frames. In the deep PC
      // diagnostic, playback carries the parallel result, including any drift.
      std::memcpy(s.shadow[n].data(), bytes, p.split.size());
      if (diagnostic) {
        std::memcpy(bytes, p.split.data(), p.split.size());
        rex::memory::MarkStoreCardsAt(base, p.address, uint32_t(p.split.size()));
      }
    }
    same &= different_pixels == 0;
    ++s.checked;
    ++buffer_checks;
    s.worst_pixel_error = std::max(s.worst_pixel_error, max_error);
    if (!same) {
      ++s.differing_frames;
      if (!diagnostic || max_error > 32 || ctx.r3.u32 != split_result) {
        s.mismatch.store(true);
        REXLOG_ERROR("[binkslice] frame {} DIFFERENCE from serial decode; splitting disabled ({} bytes, max error {})",
                     s.checked, different_pixels, max_error);
      } else if (s.differing_frames <= 3 || s.checked % 64 == 0) {
        REXLOG_WARN("[binkslice] diagnostic frame {} differs in {} bytes; max error {}, worst {}, differing frames {}",
                    s.checked, different_pixels, max_error, s.worst_pixel_error, s.differing_frames);
      }
    } else if (buffer_checks <= 3 || s.checked % 64 == 0) {
      REXLOG_INFO("[binkslice] frame {} matches serial decode in all {} plane buffers; worst prior error {}",
                  s.checked, planes.size(), s.worst_pixel_error);
    }
  }

  s.busy = false;
  lock.unlock();
  s.done.notify_all();
}
