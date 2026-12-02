// wwe2k14 (2026-11-15, i-skin-direct): the CPU skinning's output reaches the render thread already in the host vertex
// layout. The native skinner (wwe2k14_native_skin.cpp) writes the guest vertices as before (bit-exact guest memory) and,
// for an output range the render thread has drawn, also converts them on the job thread (renut::gpu::ConvertVertices,
// the render thread's own function, with the layout the render thread published for that range) into a host copy.
// At a flush, FlushVertexFillsLocked (render/draw.cpp) asks Fill for each vertex stream it would convert: a stream that
// lies in a skinned range whose host copy is current (the store cards of its pages still hold the skinner's mark 2: no
// other writer since) is copied from it instead of converted. wwe2k14_skin_direct: 0 off, 1 counts only, 2 on.
#pragma once

#include <cstdint>

namespace renut::gpu {
struct HostVertexStream;
}

namespace wwe2k14::skin_direct {

// The store-card value the skinner leaves on the pages it wrote (guest stores leave 0, Renut's checks 1; every reader
// of the cards takes anything but 1 or kSkinCardSeen as written: draw.cpp PagesClean).
constexpr uint8_t kSkinCard = 2;
// wwe2k14 (2026-11-15, i-run-early task 2): a skinner's card Renut's check has seen (draw.cpp PagesClean turns 2 into 3
// by compare-and-swap, so a store's 0 is never overwritten): for Renut's caches the same as 1 (no write since the
// check), for the skinner's copy the same as 2 (no writer but the skinner since its mark). Before, the check set 1, and
// any check of a skinned page (a cached stream, index range or texture on it, or on the page after it) between the skin
// and the flush refused that page's copies as "cards written by another writer".
constexpr uint8_t kSkinCardSeen = 3;
// The skinner's proof on a card: only the skinner writes 2, and only Renut's check writes 3, from 2.
constexpr bool SkinCardHeld(uint8_t card) { return card == kSkinCard || card == kSkinCardSeen; }

// wwe2k14_skin_direct (0, 1 counts, 2 uses the copies).
int Mode();

// Render thread, at a flush, for a stream about to be converted ('guest' its first vertex, 'physical' that vertex's
// physical address or UINT32_MAX, 'cards' the store cards, nullptr while they are off: counted, never taken). True: 'host' holds the stream's converted vertices (from
// the skinner's copy, or converted here by a check or a race), and the caller converts nothing.
bool Fill(const renut::gpu::HostVertexStream &stream, const uint8_t *guest, uint32_t stride, uint32_t count,
          uint32_t endian, uint8_t *host, uint32_t physical, uint8_t *cards);

}  // namespace wwe2k14::skin_direct
