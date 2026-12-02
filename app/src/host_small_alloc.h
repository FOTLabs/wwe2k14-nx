// Host small-block pool from blur-nx / renut-ultimate port 151 (GPL-3.0).
#pragma once
#include <cstddef>
#include <cstdint>
namespace wwe2k14::small_alloc {
void Enable();  // Switch only, after runtime setup; 0 MB keeps the system allocator.
bool EnableArena(size_t bytes);
void* TryAllocate(size_t bytes);  // nullptr: use the system allocator.
bool TryFree(void* ptr);         // false: ptr belongs to the system allocator.
uint64_t Exhausted();
}
