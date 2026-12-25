#pragma once

#include <cstdint>
#include <limits>
#include <optional>

namespace ryo::runtime {

[[nodiscard]] inline std::optional<std::uint64_t> monotonic_nanos(
    std::uint64_t seconds, std::uint64_t nanos)
{
    constexpr std::uint64_t billion = 1000000000;
    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
    if (nanos >= billion || seconds > (maximum - nanos) / billion)
        return std::nullopt;
    return seconds * billion + nanos;
}

[[nodiscard]] inline std::optional<std::int64_t> unix_nanos(
    std::int64_t seconds, std::int64_t nanos)
{
    constexpr std::int64_t billion = 1000000000;
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    constexpr auto first_second = minimum / billion - 1;
    constexpr auto first_nanos = billion + minimum % billion;
    constexpr auto last_second = maximum / billion;
    constexpr auto last_nanos = maximum % billion;
    if (nanos < 0 || nanos >= billion || seconds < first_second || seconds > last_second)
        return std::nullopt;
    if (seconds == first_second) {
        if (nanos < first_nanos)
            return std::nullopt;
        // Multiplying this second by a billion would underflow before adding nanos.
        return minimum + (nanos - first_nanos);
    }
    if (seconds == last_second && nanos > last_nanos)
        return std::nullopt;
    return seconds * billion + nanos;
}

[[nodiscard]] inline std::optional<std::int64_t> filetime_unix_nanos(std::uint64_t ticks)
{
    // FILETIME counts 100 ns units since 1601-01-01. Divide before converting
    // to signed seconds, so even the full unsigned input range is safe.
    constexpr std::uint64_t ticks_per_second = 10000000;
    constexpr std::int64_t epoch_seconds = 11644473600;
    const auto seconds = static_cast<std::int64_t>(ticks / ticks_per_second) - epoch_seconds;
    const auto nanos = static_cast<std::int64_t>(ticks % ticks_per_second) * 100;
    return unix_nanos(seconds, nanos);
}

} // namespace ryo::runtime
