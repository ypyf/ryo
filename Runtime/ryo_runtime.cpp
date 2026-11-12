#include <cstddef>
#include <cstdint>
#include <cstdlib>

#if defined(_WIN32)
#include <malloc.h>
#endif

namespace {

[[noreturn]] void allocation_failure()
{
    std::abort();
}

bool valid_alignment(std::uint64_t alignment)
{
    return alignment != 0 && (alignment & (alignment - 1)) == 0
        && alignment >= alignof(void *);
}

} // namespace

extern "C" void *ryo_alloc(std::uint64_t size, std::uint64_t alignment)
{
    if (!valid_alignment(alignment)) allocation_failure();
    const auto actual_size = size == 0 ? alignment : size;
#if defined(_WIN32)
    if (actual_size > static_cast<std::uint64_t>(static_cast<std::size_t>(-1))) {
        allocation_failure();
    }
    if (auto *result = _aligned_malloc(static_cast<std::size_t>(actual_size),
            static_cast<std::size_t>(alignment)); result != nullptr) {
        return result;
    }
    allocation_failure();
#else
    void *result = nullptr;
    if (posix_memalign(&result, static_cast<std::size_t>(alignment),
            static_cast<std::size_t>(actual_size)) != 0 || result == nullptr) {
        allocation_failure();
    }
    return result;
#endif
}

extern "C" void ryo_release(void *pointer)
{
#if defined(_WIN32)
    _aligned_free(pointer);
#else
    std::free(pointer);
#endif
}

extern "C" [[noreturn]] void ryo_panic_abort()
{
    std::abort();
}
