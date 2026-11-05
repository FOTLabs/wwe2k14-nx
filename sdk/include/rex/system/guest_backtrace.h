// Walks a guest thread's PowerPC stack, for debug logs. Each frame's first word links to the caller's frame, and the
// Xbox 360 compiler saves LR 8 bytes below the frame it was called with. Leaf functions leave no entry. The result is a
// list of guest return addresses, innermost first, and reads stop at the given stack limits.
#pragma once

#include <cstdint>
#include <string>

#include <rex/ppc/context.h>

namespace rex::system {

// Whether a read of this guest address is safe from any thread, without relying on a fault being handled. A finished
// thread's stack, for one, is released, and a read of it ends the process.
bool GuestReadable(uint32_t guest_address);

std::string GuestBacktrace(const PPCContext& ctx, uint32_t stack_low, uint32_t stack_high, int max_frames = 16);

}  // namespace rex::system
