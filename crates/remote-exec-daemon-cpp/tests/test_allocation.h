#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <new>

#include "test_assert.h"

// Include once in the driver of a single-threaded standalone test executable.
// These replacement operators observe actual allocation sizes without imposing
// failure thresholds or changing the production allocator.
namespace allocation_probe {
bool active = false;
std::size_t largest = 0U;
class Capture {
public:
    Capture() {
        TEST_ASSERT(!active);
        largest = 0U;
        active = true;
    }
    ~Capture() { active = false; }
};
} // namespace allocation_probe

void* operator new(std::size_t size) {
    if (allocation_probe::active)
        allocation_probe::largest = std::max(allocation_probe::largest, size);
    if (void* pointer = std::malloc(size ? size : 1U))
        return pointer;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) {
    return ::operator new(size);
}
// Keep GCC from diagnosing the instrumented malloc/free replacement as a
// mismatched user new/delete pair after inlining it into standard containers.
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void operator delete(void* pointer) noexcept {
    std::free(pointer);
}
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void operator delete[](void* pointer) noexcept {
    std::free(pointer);
}
