#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <limits>

#if defined(_WIN32)
#include <malloc.h>
#include <io.h>
#include <fcntl.h>
#else
#include <unistd.h>
#endif

namespace {

[[noreturn]] void allocation_failure()
{
    std::abort();
}

bool valid_alignment(std::uint64_t alignment)
{
    return alignment != 0 && (alignment & (alignment - 1)) == 0;
}

} // namespace

extern "C" void *ryo_alloc(std::uint64_t size, std::uint64_t alignment)
{
    if (!valid_alignment(alignment)) allocation_failure();
    const auto actual_size = size == 0 ? alignment : size;
    const auto actual_alignment = std::max<std::uint64_t>(alignment, alignof(void *));
#if defined(_WIN32)
    if (actual_size > static_cast<std::uint64_t>(static_cast<std::size_t>(-1))) {
        allocation_failure();
    }
    if (auto *result = _aligned_malloc(static_cast<std::size_t>(actual_size),
            static_cast<std::size_t>(actual_alignment)); result != nullptr) {
        return result;
    }
    allocation_failure();
#else
    void *result = nullptr;
    if (posix_memalign(&result, static_cast<std::size_t>(actual_alignment),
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

extern "C" bool ryo_write_stdout(const void *bytes, std::uint64_t length)
{
    const auto *data = static_cast<const unsigned char *>(bytes);
#if defined(_WIN32)
    if (_setmode(1, _O_BINARY) == -1) return false;
#else
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) return false;
#endif
    while (length != 0) {
#if defined(_WIN32)
        const auto chunk = static_cast<unsigned int>(std::min<std::uint64_t>(length,
            static_cast<std::uint64_t>(std::numeric_limits<int>::max())));
        const auto written = _write(1, data, chunk);
#else
        const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(length,
            static_cast<std::uint64_t>(std::numeric_limits<ssize_t>::max())));
        const auto written = write(1, data, chunk);
#endif
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        data += written;
        length -= static_cast<std::uint64_t>(written);
    }
    return true;
}
