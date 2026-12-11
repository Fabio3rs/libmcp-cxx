#include <cstddef>
#include <cstdlib>
#include <new>

namespace {

struct AllocationCounts {
    std::size_t calls = 0;
    std::size_t bytes = 0;
};

thread_local AllocationCounts *active = nullptr;
thread_local AllocationCounts counts;

void account(std::size_t size) noexcept {
    if (active) {
        ++active->calls;
        active->bytes += size;
    }
}

void *allocate(std::size_t size, std::size_t alignment) {
    const auto requested = size == 0 ? 1 : size;
    for (;;) {
        void *result = nullptr;
        if (alignment == 0) {
            result = std::malloc(requested);
        } else if (::posix_memalign(&result, alignment, requested) != 0) {
            result = nullptr;
        }
        if (result) {
            account(size);
            return result;
        }
        const auto handler = std::get_new_handler();
        if (!handler) {
            throw std::bad_alloc();
        }
        handler();
    }
}

} // namespace

namespace benchmark_allocations {

void begin() noexcept {
    counts = {};
    active = &counts;
}

void end(std::size_t &calls, std::size_t &bytes) noexcept {
    active = nullptr;
    calls = counts.calls;
    bytes = counts.bytes;
}

} // namespace benchmark_allocations

void *operator new(std::size_t size) { return allocate(size, 0); }
void *operator new[](std::size_t size) { return allocate(size, 0); }
void *operator new(std::size_t size, std::align_val_t alignment) {
    return allocate(size, static_cast<std::size_t>(alignment));
}
void *operator new[](std::size_t size, std::align_val_t alignment) {
    return allocate(size, static_cast<std::size_t>(alignment));
}

void operator delete(void *ptr) noexcept { std::free(ptr); }
void operator delete[](void *ptr) noexcept { std::free(ptr); }
void operator delete(void *ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void *ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete(void *ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void *ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void *ptr, std::size_t, std::align_val_t) noexcept {
    std::free(ptr);
}
void operator delete[](void *ptr, std::size_t, std::align_val_t) noexcept {
    std::free(ptr);
}
