// banjo-nx (package 27c): QueueKickFlush. See banjo_renut_checks.h.
#include "renut_engine/gpu/banjo_renut_checks.h"

#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/render/texture_layout.h"
#include <rex/logging.h>
#include <cstdlib>

namespace banjo::renut_gpu::checks {

// Exercises the actual target conversion at startup, including the final 8 bytes.
void TextureFetchSelfCheck() {
  uint32_t seed = 0xBADC0DEu;
  for (unsigned trial = 0; trial < 512; ++trial) {
    ::renut::gpu::d3d::TextureFetchConstant guest{};
    uint32_t expected[6];
    for (unsigned i = 0; i < 6; ++i) {
      seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
      expected[i] = seed;
      guest.dword[i] = seed;
    }
    const auto fetch = ::renut::gpu::TextureFetch::FromGuest(guest);
    for (unsigned i = 0; i < 6; ++i) if (fetch.dword[i] != expected[i]) {
      REXLOG_ERROR("[renut] TextureFetch conversion self-check failed at trial {} word {}", trial, i);
      std::abort();
    }
  }
  REXLOG_INFO("[renut] TextureFetch conversion self-check: 3072 words, zero differences");
}

void QueueKickFlush() {
  ::renut::gpu::render_thread::Queue([] {
    ::renut::gpu::FlushVertexFillsLocked();
    ::renut::gpu::FlushTextureFillsLocked();
    ::renut::gpu::Video::KickLocked();  // banjo-nx (2026-10-19): the ring cleaner and the kick submits
  });
}

}  // namespace banjo::renut_gpu::checks
