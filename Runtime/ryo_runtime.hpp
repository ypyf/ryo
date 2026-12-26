#pragma once

#include <cstdint>

// Private source-stack ABI. Location descriptors and their bytes have static lifetime.
struct RyoRuntimeSourceLocation {
    const char *bytes;
    std::uint64_t length;
};

struct RyoRuntimeTraceFrame {
    RyoRuntimeTraceFrame *previous;
    const RyoRuntimeSourceLocation *location;
    void *address;
};

// Private compiler/runtime ABI. Declarations must match the generated native calls.
extern "C" {
void ryo_rt_trace_enter(RyoRuntimeTraceFrame *frame);
void ryo_rt_trace_leave(const RyoRuntimeTraceFrame *frame);
void *ryo_rt_alloc(std::uint64_t size, std::uint64_t alignment);
void ryo_rt_release(void *pointer);
void ryo_rt_memmove(void *destination, const void *source, std::uint64_t byte_count);
void ryo_rt_memcpy(void *destination, const void *source, std::uint64_t byte_count);
void ryo_rt_memset_zero(void *destination, std::uint64_t byte_count);
std::int64_t ryo_rt_unix_nanos();
std::uint64_t ryo_rt_monotonic_nanos();
void ryo_rt_sleep_nanos(std::uint64_t nanos);
void ryo_rt_error_trace_start(const void *bytes, std::uint64_t length);
void ryo_rt_error_trace_write_stderr(void);
void ryo_rt_error_trace_clear(void);
// Handles 0, 1, and 2 identify stdin, stdout, and stderr. Other handles are
// returned by open and remain opaque to Ryo programs.
// Open modes match std/io.FileMode declaration order: read, write, append,
// read-write, and read-append.
std::intptr_t ryo_rt_open(const char *path, std::uint32_t mode, std::int32_t *error);
// Read and write return a byte count or -1, with the platform error in `error`.
std::int64_t ryo_rt_read(
    std::intptr_t handle, void *buffer, std::uint64_t length, std::int32_t *error);
std::int64_t ryo_rt_write(
    std::intptr_t handle, const void *buffer, std::uint64_t length, std::int32_t *error);
std::int32_t ryo_rt_close(std::intptr_t handle, std::int32_t *error);
[[noreturn]] void ryo_rt_abort(void);
[[noreturn]] void ryo_rt_abort_at(const void *source, std::uint64_t length);
unsigned __int128 ryo_rt_f128_add(unsigned __int128 left, unsigned __int128 right);
unsigned __int128 ryo_rt_f128_subtract(unsigned __int128 left, unsigned __int128 right);
unsigned __int128 ryo_rt_f128_multiply(unsigned __int128 left, unsigned __int128 right);
unsigned __int128 ryo_rt_f128_divide(unsigned __int128 left, unsigned __int128 right);
unsigned __int128 ryo_rt_f128_remainder(unsigned __int128 left, unsigned __int128 right);
int ryo_rt_f128_compare(unsigned __int128 left, unsigned __int128 right);
unsigned __int128 ryo_rt_f128_from_i64(std::int64_t value);
unsigned __int128 ryo_rt_f128_from_u64(std::uint64_t value);
unsigned __int128 ryo_rt_f128_from_f32(float value);
unsigned __int128 ryo_rt_f128_from_f64(double value);
float ryo_rt_f128_to_f32(unsigned __int128 value);
double ryo_rt_f128_to_f64(unsigned __int128 value);
std::uint64_t ryo_rt_f128_to_integer(
    unsigned __int128 value, std::uint32_t width, std::uint8_t is_signed);
std::uint64_t ryo_rt_format_f32(float value, char *output, std::uint64_t capacity);
std::uint64_t ryo_rt_format_f64(double value, char *output, std::uint64_t capacity);
std::uint64_t ryo_rt_format_f128(unsigned __int128 value, char *output, std::uint64_t capacity);
}
