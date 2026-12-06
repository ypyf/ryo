#include <doctest/doctest.h>

// Test time conversion boundaries without changing the host's system clock.
#include "../Runtime/ryo_runtime.cpp"

TEST_CASE("Unix nanoseconds preserve the epoch and signed range")
{
    CHECK(unix_nanos(0, 0) == 0);
    CHECK(unix_nanos(1, 123) == 1000000123);
    CHECK(unix_nanos(-1, 999999999) == -1);
    CHECK(unix_nanos(-1, 0) == -1000000000);
    CHECK(unix_nanos(-9223372037LL, 145224192)
        == std::numeric_limits<std::int64_t>::min());
    CHECK(unix_nanos(9223372036LL, 854775807)
        == std::numeric_limits<std::int64_t>::max());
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

TEST_CASE("binary128 arithmetic emits the chosen IEEE quiet NaN encoding")
{
    constexpr auto exponent_mask = u128 { 0x7fff } << f128_fraction_bits;
    constexpr auto fraction_mask = (u128 { 1 } << f128_fraction_bits) - 1;
    constexpr auto quiet_bit = u128 { 1 } << (f128_fraction_bits - 1);
    constexpr auto infinity = exponent_mask;
    constexpr auto signaling_nan = exponent_mask | 1;

    CHECK(f128_quiet_nan == u128 { 0x7fff800000000000ULL } << 64);
    CHECK((f128_quiet_nan & exponent_mask) == exponent_mask);
    CHECK((f128_quiet_nan & fraction_mask) != 0);
    CHECK((f128_quiet_nan & quiet_bit) != 0);
    CHECK((f128_quiet_nan & (quiet_bit - 1)) == 0);
    CHECK((f128_quiet_nan & f128_sign) == 0);

    CHECK(f128_divide(0, 0) == f128_quiet_nan);
    CHECK(f128_add(f128_quiet_nan, 0) == f128_quiet_nan);
    CHECK(f128_add(signaling_nan, 0) == f128_quiet_nan);
    CHECK(f128_multiply(infinity, 0) == f128_quiet_nan);
    CHECK(f128_subtract(infinity, infinity) == f128_quiet_nan);

    const auto f32_qnan = std::bit_cast<float>(std::uint32_t { 0x7fc00001 });
    const auto f32_snan = std::bit_cast<float>(std::uint32_t { 0x7f800001 });
    const auto f64_qnan = std::bit_cast<double>(std::uint64_t { 0x7ff8000000000001ULL });
    const auto f64_snan = std::bit_cast<double>(std::uint64_t { 0x7ff0000000000001ULL });
    CHECK(float_to_f128(decode_float_input(f32_qnan)) == f128_quiet_nan);
    CHECK(float_to_f128(decode_float_input(f32_snan)) == f128_quiet_nan);
    CHECK(float_to_f128(decode_double_input(f64_qnan)) == f128_quiet_nan);
    CHECK(float_to_f128(decode_double_input(f64_snan)) == f128_quiet_nan);
    CHECK(std::bit_cast<std::uint32_t>(f128_to_float(f128_quiet_nan)) == 0x7fc00000);
    CHECK(std::bit_cast<std::uint64_t>(f128_to_double(f128_quiet_nan))
        == 0x7ff8000000000000ULL);
}
