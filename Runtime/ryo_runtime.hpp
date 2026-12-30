#pragma once

#include <cstddef>
#include <cstdint>

// GCC and Clang provide the 128-bit integer extension used by the software
// binary128 implementation. Naming the extension type once keeps -Wpedantic
// builds usable while preserving the native ABI.
namespace ryo::runtime {
__extension__ using RyoRuntimeU128 = unsigned __int128;
}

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

struct RyoRuntimeSuspensionStatus {
    bool suspended;
    void *boundary;
    bool cancelled;
};

static_assert(offsetof(RyoRuntimeSuspensionStatus, boundary) >= sizeof(bool));
static_assert(offsetof(RyoRuntimeSuspensionStatus, cancelled)
    == offsetof(RyoRuntimeSuspensionStatus, boundary) + sizeof(void *));

// Compiler/runtime ABI for a suspended effect task. The layout is shared
// by LLVM lowering and the runtime. Function pointers are represented as
// opaque pointers so this remains a C ABI record.
struct RyoRuntimeTaskInvocation {
    void *continuation;
    void *continuation_site;
    void *scope;
    void *result_storage;
    void *handler_result;
    RyoRuntimeSuspensionStatus *status;
    void *outer_continuation;
    void *outer_site;
    void *metadata;
    void *output_storage;
    std::uint64_t result_size;
    std::uint64_t result_alignment;
    // Compiler-generated module-local signature of the statically checked type.
    std::uint64_t result_signature;
};

static_assert(offsetof(RyoRuntimeTaskInvocation, result_size) == sizeof(void *) * 10);
static_assert(offsetof(RyoRuntimeTaskInvocation, result_alignment)
    == sizeof(void *) * 10 + sizeof(std::uint64_t));
static_assert(offsetof(RyoRuntimeTaskInvocation, result_signature)
    == sizeof(void *) * 10 + sizeof(std::uint64_t) * 2);

// Private compiler/runtime ABI. Declarations must match the generated native calls.
extern "C" {
void ryo_rt_trace_enter(RyoRuntimeTraceFrame *frame);
void ryo_rt_trace_leave(const RyoRuntimeTraceFrame *frame);
void *ryo_rt_alloc(std::uint64_t size, std::uint64_t alignment);
void ryo_rt_release(void *pointer);
void *ryo_rt_continuation_owner_create(void);
void *ryo_rt_continuation_owner_alloc(
    void *owner, std::uint64_t site, std::uint64_t size, std::uint64_t alignment);
void ryo_rt_continuation_owner_enter(void *owner);
void ryo_rt_continuation_owner_leave(void *owner);
void ryo_rt_continuation_owner_keep(void *owner);
void ryo_rt_continuation_owner_release(void *owner);
void *ryo_rt_task_invocation_set(void *invocation);
void *ryo_rt_task_detach_current(void);
std::uint64_t ryo_rt_task_current_id(void);
std::uint64_t ryo_rt_task_current_signature(void);
std::uint8_t ryo_rt_task_complete(std::uint64_t request_id, const void *result,
    std::uint64_t result_size, std::uint64_t result_alignment, std::uint64_t result_signature);
std::uint8_t ryo_rt_task_cancel(std::uint64_t request_id);
void ryo_rt_process_init(std::int32_t argc, const char *const *argv);
const char *const *ryo_rt_process_args(std::uint64_t *count);
void ryo_rt_error_trace_start(const void *bytes, std::uint64_t length);
void ryo_rt_error_trace_write_stderr(void);
void ryo_rt_error_trace_clear(void);
// Read and write return a byte count or -1, with the platform error in `error`.
std::int64_t ryo_rt_write(
    std::intptr_t handle, const void *buffer, std::uint64_t length, std::int32_t *error);
[[noreturn]] void ryo_rt_abort(void);
[[noreturn]] void ryo_rt_abort_at(const void *source, std::uint64_t length);
ryo::runtime::RyoRuntimeU128 ryo_rt_f128_add(
    ryo::runtime::RyoRuntimeU128 left, ryo::runtime::RyoRuntimeU128 right);
ryo::runtime::RyoRuntimeU128 ryo_rt_f128_subtract(
    ryo::runtime::RyoRuntimeU128 left, ryo::runtime::RyoRuntimeU128 right);
ryo::runtime::RyoRuntimeU128 ryo_rt_f128_multiply(
    ryo::runtime::RyoRuntimeU128 left, ryo::runtime::RyoRuntimeU128 right);
ryo::runtime::RyoRuntimeU128 ryo_rt_f128_divide(
    ryo::runtime::RyoRuntimeU128 left, ryo::runtime::RyoRuntimeU128 right);
ryo::runtime::RyoRuntimeU128 ryo_rt_f128_remainder(
    ryo::runtime::RyoRuntimeU128 left, ryo::runtime::RyoRuntimeU128 right);
int ryo_rt_f128_compare(ryo::runtime::RyoRuntimeU128 left, ryo::runtime::RyoRuntimeU128 right);
ryo::runtime::RyoRuntimeU128 ryo_rt_f128_from_i64(std::int64_t value);
ryo::runtime::RyoRuntimeU128 ryo_rt_f128_from_u64(std::uint64_t value);
ryo::runtime::RyoRuntimeU128 ryo_rt_f128_from_f32(float value);
ryo::runtime::RyoRuntimeU128 ryo_rt_f128_from_f64(double value);
float ryo_rt_f128_to_f32(ryo::runtime::RyoRuntimeU128 value);
double ryo_rt_f128_to_f64(ryo::runtime::RyoRuntimeU128 value);
std::uint64_t ryo_rt_f128_to_integer(
    ryo::runtime::RyoRuntimeU128 value, std::uint32_t width, std::uint8_t is_signed);
std::uint64_t ryo_rt_format_binary(const void *value, std::uint32_t byte_width,
    std::uint32_t decimal_precision, char *output, std::uint64_t capacity);
std::uint64_t ryo_rt_format_f32(float value, char *output, std::uint64_t capacity);
std::uint64_t ryo_rt_format_f64(double value, char *output, std::uint64_t capacity);
std::uint64_t ryo_rt_format_f128(
    ryo::runtime::RyoRuntimeU128 value, char *output, std::uint64_t capacity);
}
