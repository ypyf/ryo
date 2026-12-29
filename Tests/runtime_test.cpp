#include <doctest/doctest.h>

#include "../Runtime/ryo_runtime.hpp"
#include "../Runtime/time_conversion.hpp"

#include <bit>
#include <limits>

using ryo::runtime::filetime_unix_nanos;
using ryo::runtime::monotonic_nanos;
using ryo::runtime::unix_nanos;

namespace {
int task_callback_count = 0;
void task_test_callback(void *, void *input, void *output, void *, std::uint8_t mode)
{
    if (mode != 0)
        return;
    ++task_callback_count;
    *static_cast<std::uint32_t *>(output) = *static_cast<std::uint32_t *>(input) + 1;
}
}

TEST_CASE("Task completion claims a detached invocation once")
{
    std::uint32_t result = 0;
    std::uint32_t output = 0;
    RyoRuntimeSuspensionStatus status { false, nullptr, false };
    void *invocation[13] { };
    invocation[0] = reinterpret_cast<void *>(task_test_callback);
    invocation[3] = &result;
    invocation[5] = &status;
    invocation[9] = &output;
    invocation[10] = reinterpret_cast<void *>(sizeof(result));
    invocation[11] = reinterpret_cast<void *>(alignof(std::uint32_t));
    invocation[12] = reinterpret_cast<void *>((sizeof(result) << 32) ^ alignof(std::uint32_t));
    const auto previous = ryo_rt_task_invocation_set(invocation);
    CHECK(ryo_rt_task_detach_current() == &result);
    const auto request_id = ryo_rt_task_current_id();
    ryo_rt_task_invocation_set(previous);
    const std::uint32_t completed = 41;
    CHECK(ryo_rt_task_complete(request_id, &completed, sizeof(completed), alignof(std::uint32_t),
              ((sizeof(completed) << 32) ^ alignof(std::uint32_t)) + 1)
        == 0);
    CHECK(ryo_rt_task_complete(request_id, &completed, sizeof(completed), alignof(std::uint32_t),
              (sizeof(completed) << 32) ^ alignof(std::uint32_t))
        == 1);
    CHECK(output == 42);
    CHECK(task_callback_count == 1);
    CHECK(ryo_rt_task_complete(request_id, &completed, sizeof(completed), alignof(std::uint32_t),
              (sizeof(completed) << 32) ^ alignof(std::uint32_t))
        == 0);
    CHECK(ryo_rt_task_cancel(request_id) == 0);
}

TEST_CASE("Task cancellation rejects a later completion")
{
    std::uint32_t result = 0;
    std::uint32_t output = 0;
    RyoRuntimeSuspensionStatus status { false, nullptr, false };
    void *frame[6] { };
    void *site[2] { frame, nullptr };
    void *invocation[13] { };
    auto *owner = ryo_rt_continuation_owner_create();
    frame[5] = owner;
    invocation[0] = reinterpret_cast<void *>(task_test_callback);
    invocation[1] = site;
    invocation[3] = &result;
    invocation[5] = &status;
    invocation[9] = &output;
    invocation[10] = reinterpret_cast<void *>(sizeof(result));
    invocation[11] = reinterpret_cast<void *>(alignof(std::uint32_t));
    invocation[12] = reinterpret_cast<void *>((sizeof(result) << 32) ^ alignof(std::uint32_t));
    const auto previous = ryo_rt_task_invocation_set(invocation);
    CHECK(ryo_rt_task_detach_current() == &result);
    const auto request_id = ryo_rt_task_current_id();
    ryo_rt_task_invocation_set(previous);
    ryo_rt_continuation_owner_enter(owner);
    ryo_rt_continuation_owner_keep(owner);
    ryo_rt_continuation_owner_leave(owner);
    CHECK(ryo_rt_task_cancel(request_id) == 1);
    CHECK(status.cancelled);
    const std::uint32_t completed = 7;
    CHECK(ryo_rt_task_complete(request_id, &completed, sizeof(completed), alignof(std::uint32_t),
              (sizeof(completed) << 32) ^ alignof(std::uint32_t))
        == 0);
    CHECK(task_callback_count == 1);
}

TEST_CASE("continuation owner reuses aligned persistent allocation sites")
{
    auto *owner = ryo_rt_continuation_owner_create();
    auto *first = static_cast<std::uint64_t *>(ryo_rt_continuation_owner_alloc(
        owner, 0x100000001ULL, sizeof(std::uint64_t), alignof(std::uint64_t)));
    *first = 41;
    auto *reused = static_cast<std::uint64_t *>(ryo_rt_continuation_owner_alloc(
        owner, 0x100000001ULL, sizeof(std::uint64_t), alignof(std::uint64_t)));
    auto *separate = static_cast<std::uint64_t *>(ryo_rt_continuation_owner_alloc(
        owner, 0x100000002ULL, sizeof(std::uint64_t), alignof(std::uint64_t)));
    CHECK(reused == first);
    CHECK(separate != first);
    CHECK(*reused == 41);
    ryo_rt_continuation_owner_release(owner);
}

TEST_CASE("continuation owner defers release until active callbacks leave")
{
    auto *owner = ryo_rt_continuation_owner_create();
    auto *storage = static_cast<std::uint64_t *>(
        ryo_rt_continuation_owner_alloc(owner, 7, sizeof(std::uint64_t), alignof(std::uint64_t)));
    ryo_rt_continuation_owner_enter(owner);
    ryo_rt_continuation_owner_release(owner);
    *storage = 93;
    CHECK(*storage == 93);
    ryo_rt_continuation_owner_keep(owner);
    ryo_rt_continuation_owner_leave(owner);
    CHECK(*storage == 93);
    ryo_rt_continuation_owner_enter(owner);
    ryo_rt_continuation_owner_release(owner);
    ryo_rt_continuation_owner_leave(owner);
}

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

TEST_CASE("binary128 integer conversion preserves boundaries and truncation")
{
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    constexpr auto unsigned_maximum = std::numeric_limits<std::uint64_t>::max();
    CHECK(ryo_rt_f128_to_integer(ryo_rt_f128_from_i64(0), 64, 1) == 0);
    CHECK(ryo_rt_f128_to_integer(ryo_rt_f128_from_i64(minimum), 64, 1)
        == static_cast<std::uint64_t>(minimum));
    CHECK(ryo_rt_f128_to_integer(ryo_rt_f128_from_i64(maximum), 64, 1)
        == static_cast<std::uint64_t>(maximum));
    CHECK(
        ryo_rt_f128_to_integer(ryo_rt_f128_from_u64(unsigned_maximum), 64, 0) == unsigned_maximum);
    CHECK(ryo_rt_f128_to_integer(ryo_rt_f128_from_i64(-128), 8, 1) == 128);
    CHECK(ryo_rt_f128_to_integer(ryo_rt_f128_from_u64(255), 8, 0) == 255);
    CHECK(ryo_rt_f128_to_integer(ryo_rt_f128_from_f64(42.75), 8, 1) == 42);
    CHECK(ryo_rt_f128_to_integer(ryo_rt_f128_from_f64(-42.75), 8, 1) == 214);
}
