// Host allocator integration from blur-nx, renut-ultimate port 151 (GPL-3.0).
#include "host_small_alloc.h"
#include <rex/cvar.h>
#include <rex/logging.h>
#include <algorithm>
#include <cstdlib>
#include <new>
REXCVAR_DEFINE_INT32(blur_small_alloc_mb, 32, "WWE2K14/Performance",
    "Host small C++ allocation arena in MB, up to 512-byte requests (0: system allocator)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly).range(0, 1024);
namespace wwe2k14::small_alloc {
void Enable() {
#if defined(__SWITCH__)
  const int mb = REXCVAR_GET(blur_small_alloc_mb);
  if (mb <= 0) return;
  if (EnableArena(size_t(mb) << 20))
    REXLOG_INFO("[alloc] small host C++ allocations: {} MB arena, per-thread free lists", mb);
  else
    REXLOG_WARN("[alloc] {} MB small-block arena unavailable; using system allocator", mb);
#endif
}
}
#if defined(__SWITCH__)
namespace {
void* SystemNew(size_t n) {
  for (;;) {
    if (void* p = std::malloc(n ? n : 1)) return p;
    std::new_handler h = std::get_new_handler();
    if (!h) throw std::bad_alloc();
    h();
  }
}
}
void* operator new(std::size_t n) {
  if (void* p = wwe2k14::small_alloc::TryAllocate(n)) return p;
  return SystemNew(n);
}
void* operator new[](std::size_t n) {
  if (void* p = wwe2k14::small_alloc::TryAllocate(n)) return p;
  return SystemNew(n);
}
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
  if (void* p = wwe2k14::small_alloc::TryAllocate(n)) return p;
  return std::malloc(n ? n : 1);
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
  if (void* p = wwe2k14::small_alloc::TryAllocate(n)) return p;
  return std::malloc(n ? n : 1);
}
void operator delete(void* p) noexcept {
  if (p && !wwe2k14::small_alloc::TryFree(p)) std::free(p);
}
void operator delete[](void* p) noexcept {
  if (p && !wwe2k14::small_alloc::TryFree(p)) std::free(p);
}
void operator delete(void* p, std::size_t) noexcept {
  if (p && !wwe2k14::small_alloc::TryFree(p)) std::free(p);
}
void operator delete[](void* p, std::size_t) noexcept {
  if (p && !wwe2k14::small_alloc::TryFree(p)) std::free(p);
}
void operator delete(void* p, const std::nothrow_t&) noexcept {
  if (p && !wwe2k14::small_alloc::TryFree(p)) std::free(p);
}
void operator delete[](void* p, const std::nothrow_t&) noexcept {
  if (p && !wwe2k14::small_alloc::TryFree(p)) std::free(p);
}

#endif
