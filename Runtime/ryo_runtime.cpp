#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <algorithm>
#include <csignal>
#include <limits>
#include <optional>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <malloc.h>
#include <io.h>
#include <fcntl.h>
#elif defined(__APPLE__) || defined(__linux__)
#include <time.h>
#include <unistd.h>
#else
#error "Unsupported Ryo runtime platform"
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

std::optional<std::int64_t> unix_nanos(std::int64_t seconds, std::int64_t nanos)
{
    constexpr std::int64_t billion = 1000000000;
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    constexpr auto first_second = minimum / billion - 1;
    constexpr auto first_nanos = billion + minimum % billion;
    constexpr auto last_second = maximum / billion;
    constexpr auto last_nanos = maximum % billion;
    if (nanos < 0 || nanos >= billion
        || seconds < first_second || seconds > last_second)
        return std::nullopt;
    if (seconds == first_second) {
        if (nanos < first_nanos) return std::nullopt;
        // Multiplying this second by a billion would underflow before adding nanos.
        return minimum + (nanos - first_nanos);
    }
    if (seconds == last_second && nanos > last_nanos)
        return std::nullopt;
    return seconds * billion + nanos;
}

[[maybe_unused]] std::optional<std::int64_t> filetime_unix_nanos(std::uint64_t ticks)
{
    // FILETIME counts 100 ns units since 1601-01-01. Divide before converting
    // to signed seconds, so even the full unsigned input range is safe.
    constexpr std::uint64_t ticks_per_second = 10000000;
    constexpr std::int64_t epoch_seconds = 11644473600;
    const auto seconds = static_cast<std::int64_t>(ticks / ticks_per_second) - epoch_seconds;
    const auto nanos = static_cast<std::int64_t>(ticks % ticks_per_second) * 100;
    return unix_nanos(seconds, nanos);
}

} // namespace

extern "C" void *ryo_alloc(std::uint64_t size, std::uint64_t alignment)
{
    if (!valid_alignment(alignment)) allocation_failure();
    if (size == 0) allocation_failure();
    const auto actual_alignment = std::max<std::uint64_t>(alignment, alignof(void *));
#if defined(_WIN32)
    if (size > static_cast<std::uint64_t>(static_cast<std::size_t>(-1))) {
        allocation_failure();
    }
    if (auto *result = _aligned_malloc(static_cast<std::size_t>(size),
            static_cast<std::size_t>(actual_alignment)); result != nullptr) {
        return result;
    }
    allocation_failure();
#else
    void *result = nullptr;
    if (posix_memalign(&result, static_cast<std::size_t>(actual_alignment),
            static_cast<std::size_t>(size)) != 0 || result == nullptr) {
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

extern "C" std::int64_t ryo_time_unix_nanos()
{
#if defined(_WIN32)
    FILETIME time {};
    GetSystemTimeAsFileTime(&time);
    const auto ticks = (static_cast<std::uint64_t>(time.dwHighDateTime) << 32)
        | time.dwLowDateTime;
    const auto value = filetime_unix_nanos(ticks);
#else
    timespec time {};
    if (clock_gettime(CLOCK_REALTIME, &time) != 0) std::abort();
    const auto value = unix_nanos(time.tv_sec, time.tv_nsec);
#endif
    if (!value) std::abort();
    return *value;
}

extern "C" bool ryo_write_stdout(const void *bytes, std::uint64_t length)
{
    if (length == 0) return true;
    const auto *data = static_cast<const unsigned char *>(bytes);
#if defined(_WIN32)
    if (_setmode(1, _O_BINARY) == -1) return false;
    const auto count = static_cast<unsigned int>(std::min<std::uint64_t>(length,
        static_cast<std::uint64_t>(std::numeric_limits<int>::max())));
    const auto written = _write(1, data, count);
#else
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) return false;
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(length,
        static_cast<std::uint64_t>(std::numeric_limits<ssize_t>::max())));
    const auto written = write(1, data, count);
#endif
    return written >= 0 && static_cast<std::uint64_t>(written) == length;
}
