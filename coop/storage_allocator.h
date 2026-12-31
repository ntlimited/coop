#pragma once

#include <cstddef>

namespace coop
{

// Borrowed storage for consumers that account memory. Allocate returns writable storage
// with the requested power-of-two alignment, or nullptr to refuse. Deallocate receives
// the identical size and alignment. Neither callback may block or yield. Keep the hooks
// and state alive through the last deallocation, including queued shutdown work.
// Producers can allocate concurrently and release on another thread. A stack pool also
// uses its allocator during construction and destruction.
//
struct StorageAllocator
{
    void* state;
    void* (*allocate)(void* state, size_t bytes, size_t alignment) noexcept;
    void (*deallocate)(void* state, void* ptr, size_t bytes, size_t alignment) noexcept;

    void* Allocate(size_t bytes, size_t alignment) const noexcept
    {
        return allocate(state, bytes, alignment);
    }

    void Deallocate(void* ptr, size_t bytes, size_t alignment) const noexcept
    {
        deallocate(state, ptr, bytes, alignment);
    }
};

} // namespace coop
