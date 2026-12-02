// Standalone test of the exact pool used by the Switch global new/delete front.
#include "host_small_alloc.h"
#include <cassert>
#include <cstring>
#include <thread>
#include <vector>

using namespace wwe2k14::small_alloc;
int main() {
  assert(!TryAllocate(16));
  assert(!EnableArena(0));
  assert(!EnableArena(65537));
  assert(EnableArena(1 << 20));
  assert(!TryAllocate(0));
  assert(!TryAllocate(513));
  int outside = 0;
  assert(!TryFree(&outside));
  assert(!TryFree(nullptr));
  for (size_t size = 1; size <= 512; ++size) {
    void* p = TryAllocate(size);
    assert(p && reinterpret_cast<uintptr_t>(p) % 16 == 0);
    std::memset(p, 0xA5, size);
    assert(TryFree(p));
  }
  // Objects commonly move from a producer thread to the render thread.
  std::vector<void*> transferred;
  std::thread producer([&] {
    for (int i = 0; i < 128; ++i) {
      void* p = TryAllocate(96);
      assert(p);
      std::memset(p, 0x6C, 96);
      transferred.push_back(p);
    }
  });
  producer.join();
  for (void* p : transferred) {
    for (int i = 0; i < 96; ++i) assert(static_cast<unsigned char*>(p)[i] == 0x6C);
    assert(TryFree(p));
  }
  // Repeated thread exit returns cached blocks to the global lists.
  for (int round = 0; round < 12; ++round) {
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) threads.emplace_back([t] {
      for (int i = 0; i < 2000; ++i) {
        const size_t size = 1 + (i * 37 + t * 11) % 512;
        if (void* p = TryAllocate(size)) {
          std::memset(p, t, size);
          assert(TryFree(p));
        }
      }
    });
    for (auto& thread : threads) thread.join();
  }
  // Exhaustion must return nullptr for the new/delete front to fall back to malloc.
  std::vector<void*> held;
  while (void* p = TryAllocate(512)) held.push_back(p);
  assert(!held.empty() && Exhausted() > 0);
  for (void* p : held) assert(TryFree(p));
  assert(TryAllocate(512));
}
