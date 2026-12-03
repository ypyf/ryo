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
