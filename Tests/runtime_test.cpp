#include <doctest/doctest.h>

#include "../Runtime/ryo_runtime.hpp"
#include "../Runtime/time_conversion.hpp"

#include <bit>
#include <limits>

using ryo::runtime::filetime_unix_nanos;
using ryo::runtime::monotonic_nanos;
using ryo::runtime::unix_nanos;

TEST_CASE("Unix nanoseconds preserve the epoch and signed range")
{
    CHECK(unix_nanos(0, 0) == 0);
    CHECK(unix_nanos(1, 123) == 1000000123);
    CHECK(unix_nanos(-1, 999999999) == -1);
    CHECK(unix_nanos(-1, 0) == -1000000000);
    CHECK(unix_nanos(-9223372037LL, 145224192) == std::numeric_limits<std::int64_t>::min());
    CHECK(unix_nanos(9223372036LL, 854775807) == std::numeric_limits<std::int64_t>::max());
    CHECK_FALSE(unix_nanos(-9223372037LL, 145224191).has_value());
    CHECK_FALSE(unix_nanos(9223372036LL, 854775808).has_value());
    CHECK_FALSE(unix_nanos(-9223372038LL, 999999999).has_value());
    CHECK_FALSE(unix_nanos(9223372037LL, 0).has_value());
    CHECK_FALSE(unix_nanos(0, -1).has_value());
    CHECK_FALSE(unix_nanos(0, 1000000000).has_value());
}

TEST_CASE("Windows FILETIME converts its epoch and checks nanosecond overflow")
{
    constexpr std::uint64_t epoch = 116444736000000000;
    CHECK(filetime_unix_nanos(epoch) == 0);
    CHECK(filetime_unix_nanos(epoch + 1) == 100);
    CHECK(filetime_unix_nanos(epoch - 1) == -100);
    CHECK(filetime_unix_nanos(epoch + 10000000) == 1000000000);
    CHECK(filetime_unix_nanos(epoch - 10000000) == -1000000000);
    CHECK(filetime_unix_nanos(epoch + 92233720368547758) == 9223372036854775800LL);
    CHECK(filetime_unix_nanos(epoch - 92233720368547758) == -9223372036854775800LL);
    CHECK_FALSE(filetime_unix_nanos(epoch + 92233720368547759).has_value());
    CHECK_FALSE(filetime_unix_nanos(epoch - 92233720368547759).has_value());
    CHECK_FALSE(filetime_unix_nanos(0).has_value());
    CHECK_FALSE(filetime_unix_nanos(~std::uint64_t(0)).has_value());
}

TEST_CASE("monotonic nanoseconds convert unsigned clock values safely")
{
    CHECK(monotonic_nanos(0, 0) == 0);
    CHECK(monotonic_nanos(1, 123) == 1000000123);
    CHECK(monotonic_nanos(std::numeric_limits<std::uint64_t>::max() / 1000000000, 0).has_value());
    CHECK_FALSE(
        monotonic_nanos(std::numeric_limits<std::uint64_t>::max() / 1000000000 + 1, 0).has_value());
    CHECK_FALSE(monotonic_nanos(0, 1000000000).has_value());
}

TEST_CASE("binary128 arithmetic emits the chosen IEEE quiet NaN encoding")
{
    using u128 = ryo::runtime::RyoRuntimeU128;
    constexpr auto quiet_nan = u128 { 0x7fff800000000000ULL } << 64;
    constexpr auto infinity = u128 { 0x7fff } << 112;
    constexpr auto signaling_nan = infinity | 1;

    CHECK(ryo_rt_f128_divide(0, 0) == quiet_nan);
    CHECK(ryo_rt_f128_add(quiet_nan, 0) == quiet_nan);
    CHECK(ryo_rt_f128_add(signaling_nan, 0) == quiet_nan);
    CHECK(ryo_rt_f128_multiply(infinity, 0) == quiet_nan);
    CHECK(ryo_rt_f128_subtract(infinity, infinity) == quiet_nan);

    const auto f32_qnan = std::bit_cast<float>(std::uint32_t { 0x7fc00001 });
    const auto f32_snan = std::bit_cast<float>(std::uint32_t { 0x7f800001 });
    const auto f64_qnan = std::bit_cast<double>(std::uint64_t { 0x7ff8000000000001ULL });
    const auto f64_snan = std::bit_cast<double>(std::uint64_t { 0x7ff0000000000001ULL });
    CHECK(ryo_rt_f128_from_f32(f32_qnan) == quiet_nan);
    CHECK(ryo_rt_f128_from_f32(f32_snan) == quiet_nan);
    CHECK(ryo_rt_f128_from_f64(f64_qnan) == quiet_nan);
    CHECK(ryo_rt_f128_from_f64(f64_snan) == quiet_nan);
    CHECK(std::bit_cast<std::uint32_t>(ryo_rt_f128_to_f32(quiet_nan)) == 0x7fc00000);
    CHECK(std::bit_cast<std::uint64_t>(ryo_rt_f128_to_f64(quiet_nan)) == 0x7ff8000000000000ULL);
}
