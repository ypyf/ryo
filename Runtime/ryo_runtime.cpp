#include "ryo_runtime.hpp"
#include "time_conversion.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <limits>
#include <optional>
#include <atomic>

#if defined(_WIN32)
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    include <windows.h>
#elif defined(__APPLE__) || defined(__linux__)
#    include <csignal>
#    include <ctime>
#    include <dirent.h>
#    include <dlfcn.h>
#    include <fcntl.h>
#    include <pthread.h>
#    include <sys/mman.h>
#    include <sys/stat.h>
#    include <sys/types.h>
#    include <sys/wait.h>
#    include <unistd.h>
#    include <unwind.h>
#else
#    error "Unsupported Ryo runtime platform"
#endif

namespace {

void *reap_detached_process(void *opaque)
{
    const auto pid = static_cast<pid_t>(reinterpret_cast<std::intptr_t>(opaque));
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    return nullptr;
}

[[noreturn]] void allocation_failure() { std::abort(); }

bool valid_alignment(std::uint64_t alignment)
{
    return alignment != 0 && (alignment & (alignment - 1)) == 0;
}

struct alignas(std::max_align_t) SmallAllocationHeader {
    void *base;
    std::uint64_t mapped_size;
    std::uint8_t bucket;
    std::uint8_t magic;
};

struct SmallFreeBlock {
    SmallFreeBlock *next;
};

constexpr std::size_t small_bucket_count = 9;
constexpr std::size_t small_bucket_limit = 256;
constexpr std::uint8_t small_allocation_magic = 0xa5;
constexpr std::uint8_t uncached_allocation_bucket = 0xff;

struct RyoRuntimeContinuationAllocation {
    std::uint64_t site;
    std::uint64_t size;
    std::uint64_t alignment;
    void *storage;
};

struct RyoRuntimeContinuationOwner {
    RyoRuntimeContinuationAllocation *allocations;
    std::size_t capacity;
    std::size_t size;
    std::size_t active_calls;
    bool release_requested;
};
constexpr std::size_t small_slab_blocks = 1024;
thread_local std::array<SmallFreeBlock *, small_bucket_count> small_free_lists { };
thread_local std::array<bool, small_bucket_count> small_slab_initialized { };
constexpr std::size_t error_trace_capacity = 64;
struct ErrorTraceEntry {
    // Source descriptors are static. Native entries keep only the unwind PC.
    const RyoRuntimeSourceLocation *source;
    std::uintptr_t pc;
};
struct ErrorTracePage;
struct ErrorTrace {
    RyoRuntimeSourceLocation origin;
    ErrorTraceEntry stack[error_trace_capacity];
    std::size_t size;
    ErrorTrace *previous;
    ErrorTracePage *page;
};
struct alignas(ErrorTrace) ErrorTracePage {
    ErrorTracePage *previous;
    std::size_t mapped_size;
    std::size_t used;
};
thread_local ErrorTrace inline_error_traces[2] { };
thread_local ErrorTrace *error_trace = nullptr;
thread_local ErrorTracePage *error_trace_page = nullptr;
thread_local RyoRuntimeTraceFrame *source_trace = nullptr;

struct TaskPending {
    enum class State : std::uint8_t {
        Suspended,
        Resuming,
        Completed,
        Cancelling,
        Cleaned,
    };

    void *invocation = nullptr;
    std::uint64_t id = 0;
    State state = State::Suspended;
    TaskPending *next = nullptr;
};

std::atomic_flag task_lock = ATOMIC_FLAG_INIT;
TaskPending *task_pending = nullptr;
std::uint64_t task_next_id = 1;
thread_local void *task_invocation = nullptr;
thread_local std::uint64_t task_current_id = 0;
thread_local std::uint64_t task_current_signature = 0;

RyoRuntimeTaskInvocation *task_invocation_record(void *invocation)
{
    return static_cast<RyoRuntimeTaskInvocation *>(invocation);
}

void lock_task()
{
    while (task_lock.test_and_set(std::memory_order_acquire)) { }
}

void unlock_task() { task_lock.clear(std::memory_order_release); }

TaskPending *claim_task(std::uint64_t id, TaskPending::State claimed_state)
{
    lock_task();
    TaskPending **link = &task_pending;
    while (*link != nullptr && (*link)->id != id)
        link = &(*link)->next;
    auto *pending = *link;
    if (pending != nullptr && pending->state == TaskPending::State::Suspended) {
        pending->state = claimed_state;
        *link = pending->next;
    } else {
        pending = nullptr;
    }
    unlock_task();
    return pending;
}

TaskPending *claim_completion_task(std::uint64_t id, std::uint64_t result_size,
    std::uint64_t result_alignment, std::uint64_t result_signature)
{
    lock_task();
    TaskPending **link = &task_pending;
    while (*link != nullptr && (*link)->id != id)
        link = &(*link)->next;
    auto *pending = *link;
    if (pending == nullptr || pending->state != TaskPending::State::Suspended) {
        unlock_task();
        return nullptr;
    }
    const auto *record = task_invocation_record(pending->invocation);
    if (record->result_size != result_size || record->result_alignment != result_alignment
        || record->result_signature != result_signature) {
        unlock_task();
        return nullptr;
    }
    pending->state = TaskPending::State::Resuming;
    *link = pending->next;
    unlock_task();
    return pending;
}

void destroy_task(TaskPending *pending)
{
    if (pending == nullptr)
        return;
    ryo_rt_release(pending);
}

const char *const *process_arguments = nullptr;
std::uint64_t process_argument_count = 0;

struct RyoRuntimeDirectory {
#if defined(_WIN32)
    HANDLE handle = INVALID_HANDLE_VALUE;
    WIN32_FIND_DATAA data { };
    bool first = true;
    char *pattern = nullptr;
#else
    DIR *directory = nullptr;
#endif
};

void destroy_directory(RyoRuntimeDirectory *directory)
{
#if defined(_WIN32)
    ryo_rt_release(directory->pattern);
#endif
    directory->~RyoRuntimeDirectory();
    ryo_rt_release(directory);
}

void write_trace_location(const void *bytes, std::uint64_t length)
{
    static constexpr char prefix[] = "  at ";
    static constexpr char newline[] = "\n";
    ryo_rt_write(2, prefix, sizeof(prefix) - 1, nullptr);
    ryo_rt_write(2, bytes, length, nullptr);
    ryo_rt_write(2, newline, sizeof(newline) - 1, nullptr);
}

void capture_trace_frame(ErrorTrace &snapshot, ErrorTraceEntry entry)
{
    if (snapshot.size < error_trace_capacity)
        snapshot.stack[snapshot.size++] = entry;
}

#if defined(__APPLE__) || defined(__linux__)
struct StackTrace {
    ErrorTrace &snapshot;
    void *boundary = nullptr;
    std::size_t frames = 0;
    bool started = false;
    bool pending = false;
    void *address = nullptr;
    std::uintptr_t pc = 0;
    bool include_boundary = true;
};

void write_native_frame(std::uintptr_t pc)
{
    Dl_info symbol { };
    char text[512];
    // Unwind PCs point after the call. Look up the preceding instruction so
    // a call at the end of a function is not attributed to the next symbol.
    const auto length = dladdr(reinterpret_cast<void *>(pc - 1), &symbol) && symbol.dli_sname
        ? ::snprintf(text, sizeof(text), "0x%0*" PRIxPTR " %s + %" PRIuPTR,
              static_cast<int>(sizeof(pc) * 2), pc, symbol.dli_sname,
              pc - reinterpret_cast<std::uintptr_t>(symbol.dli_saddr))
        : ::snprintf(text, sizeof(text), "0x%0*" PRIxPTR, static_cast<int>(sizeof(pc) * 2), pc);
    if (length > 0)
        write_trace_location(text,
            static_cast<std::size_t>(length) < sizeof(text) ? static_cast<std::size_t>(length)
                                                            : sizeof(text) - 1);
}

void capture_stack_frame(const StackTrace &trace, bool source_frame)
{
    bool registered = false;
    if (source_frame)
        for (auto *frame = source_trace; frame != nullptr; frame = frame->previous) {
            if (frame->address != trace.address)
                continue;
            registered = true;
            // Null locations hide compiler-generated glue. Inlined records can
            // share one native frame and retain their logical source order.
            if (frame->location != nullptr)
                capture_trace_frame(trace.snapshot, { frame->location, 0 });
        }
    if (registered)
        return;
    capture_trace_frame(trace.snapshot, { nullptr, trace.pc });
}

_Unwind_Reason_Code visit_stack_frame(_Unwind_Context *context, void *data)
{
    auto &trace = *static_cast<StackTrace *>(data);
    const auto pc = static_cast<std::uintptr_t>(_Unwind_GetIP(context));
#    if defined(__aarch64__) || defined(__arm64__)
    auto *address = reinterpret_cast<void *>(_Unwind_GetGR(context, 29));
#    elif defined(__x86_64__)
    auto *address = reinterpret_cast<void *>(_Unwind_GetGR(context, 6));
#    endif
    if (!trace.started) {
        if (address == trace.boundary) {
            trace.started = true;
            if (trace.include_boundary)
                capture_trace_frame(trace.snapshot, { nullptr, pc });
        }
        return _URC_NO_REASON;
    }
    // A native callee that omits its frame pointer inherits its caller's
    // register. Delay matching until the next frame to avoid attributing that
    // native call to the Ryo caller's source location.
    if (trace.pending)
        capture_stack_frame(trace, trace.address != address);
    trace.pending = false;
    if (pc == 0 || trace.frames++ >= 64)
        return _URC_END_OF_STACK;
    trace.address = address;
    trace.pc = pc;
    trace.pending = true;
    return _URC_NO_REASON;
}
#endif

void write_diagnostic_trace(const ErrorTrace &snapshot)
{
    if (snapshot.origin.length != 0)
        write_trace_location(snapshot.origin.bytes, snapshot.origin.length);
    if (snapshot.size != 0) {
        const char *heading = snapshot.origin.length == 0 ? "Stack trace:\n" : "\nStack trace:\n";
        ryo_rt_write(2, heading, ::strlen(heading), nullptr);
        for (std::size_t index = 0; index < snapshot.size; ++index) {
            const auto &entry = snapshot.stack[index];
            if (entry.source != nullptr)
                write_trace_location(entry.source->bytes, entry.source->length);
#if defined(__APPLE__) || defined(__linux__)
            else
                write_native_frame(entry.pc);
#endif
        }
    }
}

[[noreturn]] void abort_with_diagnostics(const char *source, std::uint64_t length, void *boundary)
{
    static constexpr char message[] = "Panic: execution aborted\n";
    ryo_rt_write(2, message, sizeof(message) - 1, nullptr);
    // Panic cannot return, so it can reuse the first inline snapshot.
    auto &snapshot = inline_error_traces[0];
    snapshot.size = 0;
    snapshot.origin = { source, length };
#if defined(__APPLE__) || defined(__linux__)
    StackTrace trace { .snapshot = snapshot, .boundary = boundary };
    _Unwind_Backtrace(visit_stack_frame, &trace);
    if (trace.pending)
        capture_stack_frame(trace, true);
#else
    (void)boundary;
    for (auto *frame = source_trace; frame != nullptr; frame = frame->previous)
        if (frame->location != nullptr)
            capture_trace_frame(snapshot, { frame->location, 0 });
#endif
    write_diagnostic_trace(snapshot);
    ::abort();
}

std::size_t os_page_size()
{
#if defined(_WIN32)
    SYSTEM_INFO info { };
    GetSystemInfo(&info);
    return static_cast<std::size_t>(info.dwPageSize);
#else
    const auto result = sysconf(_SC_PAGESIZE);
    return result > 0 ? static_cast<std::size_t>(result) : std::size_t { 4096 };
#endif
}

void *os_reserve(std::size_t size)
{
#if defined(_WIN32)
    return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void *result = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return result == MAP_FAILED ? nullptr : result;
#endif
}

void os_release(void *pointer, std::size_t size)
{
#if defined(_WIN32)
    (void)size;
    VirtualFree(pointer, 0, MEM_RELEASE);
#else
    munmap(pointer, size);
#endif
}

std::size_t page_round_up(std::uint64_t size)
{
    const auto page = os_page_size();
    if (size > std::numeric_limits<std::size_t>::max() - page + 1)
        allocation_failure();
    return (static_cast<std::size_t>(size) + page - 1) / page * page;
}

ErrorTrace *push_error_trace(const void *bytes, std::uint64_t length)
{
    ErrorTrace *snapshot;
    ErrorTracePage *page = nullptr;
    if (error_trace == nullptr) {
        snapshot = &inline_error_traces[0];
    } else if (error_trace == &inline_error_traces[0]) {
        snapshot = &inline_error_traces[1];
    } else {
        // Page slots and pending snapshots are both managed in LIFO order.
        page = error_trace_page;
        if (page == nullptr
            || page->used == (page->mapped_size - sizeof(ErrorTracePage)) / sizeof(ErrorTrace)) {
            const auto size = page_round_up(sizeof(ErrorTracePage) + sizeof(ErrorTrace));
            auto *memory = os_reserve(size);
            if (memory == nullptr)
                allocation_failure();
            page = ::new (memory) ErrorTracePage { error_trace_page, size, 0 };
            error_trace_page = page;
        }
        auto *memory
            = reinterpret_cast<unsigned char *>(page + 1) + page->used * sizeof(ErrorTrace);
        snapshot = ::new (memory) ErrorTrace;
        ++page->used;
    }
    snapshot->origin = { static_cast<const char *>(bytes), length };
    snapshot->size = 0;
    snapshot->previous = error_trace;
    snapshot->page = page;
    error_trace = snapshot;
    return snapshot;
}

void pop_error_trace()
{
    if (error_trace == nullptr)
        return;
    auto *page = error_trace->page;
    error_trace = error_trace->previous;
    if (page != nullptr && --page->used == 0) {
        error_trace_page = page->previous;
        os_release(page, page->mapped_size);
    }
}

std::size_t small_bucket(std::uint64_t size)
{
    if (size == 0 || size > small_bucket_limit)
        return small_bucket_count;
    std::size_t bucket = 0;
    std::size_t capacity = 1;
    while (capacity < size) {
        capacity <<= 1;
        ++bucket;
    }
    return bucket;
}

using u128 = ryo::runtime::RyoRuntimeU128;
__extension__ using i128 = __int128;

constexpr unsigned f128_fraction_bits = 112;
constexpr unsigned f128_precision = 113;
constexpr int f128_bias = 16383;
constexpr u128 f128_sign = u128 { 1 } << 127;
// Software binary128 arithmetic chooses one positive canonical quiet NaN,
// including when an input is signaling. Ryo permits either NaN class when
// signaling NaN input participates; this is the deterministic qNaN choice.
constexpr u128 f128_quiet_nan = (u128 { 0x7fff } << f128_fraction_bits) | (u128 { 1 } << 111);

enum class FloatKind { Finite, Zero, Infinity, NaN };

struct FloatParts {
    FloatKind kind = FloatKind::Zero;
    bool negative = false;
    int exponent = 0;
    u128 significand = 0;
};

unsigned highest_bit(u128 value)
{
    const auto high = static_cast<std::uint64_t>(value >> 64);
    return high != 0
        ? 127U - static_cast<unsigned>(std::countl_zero(high))
        : 63U - static_cast<unsigned>(std::countl_zero(static_cast<std::uint64_t>(value)));
}

u128 shift_right_jam(u128 value, unsigned count)
{
    if (count == 0)
        return value;
    if (count < 128) {
        const auto lost = (value << (128 - count)) != 0;
        return (value >> count) | static_cast<u128>(lost);
    }
    return static_cast<u128>(value != 0);
}

FloatParts decode_binary(u128 bits, unsigned precision, unsigned exponent_bits, int bias)
{
    const auto fraction_bits = precision - 1;
    const auto exponent_mask = (u128 { 1 } << exponent_bits) - 1;
    const auto fraction_mask = (u128 { 1 } << fraction_bits) - 1;
    const auto sign_index = exponent_bits + fraction_bits;
    const bool negative = ((bits >> sign_index) & 1) != 0;
    const auto exponent_field = static_cast<unsigned>((bits >> fraction_bits) & exponent_mask);
    const auto fraction = bits & fraction_mask;
    const auto max_exponent = static_cast<unsigned>(exponent_mask);
    if (exponent_field == max_exponent)
        return { fraction == 0 ? FloatKind::Infinity : FloatKind::NaN, negative, 0, fraction };
    if (exponent_field == 0 && fraction == 0)
        return { FloatKind::Zero, negative, 0, 0 };
    if (exponent_field != 0) {
        const auto significand = ((u128 { 1 } << fraction_bits) | fraction)
            << (f128_precision - precision);
        return { FloatKind::Finite, negative, static_cast<int>(exponent_field) - bias,
            significand };
    }
    const auto shift = fraction_bits - highest_bit(fraction);
    return { FloatKind::Finite, negative, 1 - bias - static_cast<int>(shift),
        (fraction << shift) << (f128_precision - precision) };
}

u128 pack_special(FloatKind kind, bool negative, unsigned precision, unsigned exponent_bits)
{
    const auto fraction_bits = precision - 1;
    const auto sign = static_cast<u128>(negative) << (fraction_bits + exponent_bits);
    if (kind == FloatKind::Zero)
        return sign;
    if (kind == FloatKind::Infinity)
        return sign | (((u128 { 1 } << exponent_bits) - 1) << fraction_bits);
    const auto quiet = u128 { 1 } << (fraction_bits - 1);
    return sign | (((u128 { 1 } << exponent_bits) - 1) << fraction_bits) | quiet;
}

u128 pack_extended(bool negative, int exponent, u128 extended, unsigned precision,
    unsigned exponent_bits, int bias)
{
    const int minimum = 1 - bias;
    const int maximum = static_cast<int>((u128 { 1 } << exponent_bits) - 2) - bias;
    const auto top_bit = precision + 2;
    const auto hidden_bit = u128 { 1 } << (precision - 1);
    const auto sign = static_cast<u128>(negative) << (precision - 1 + exponent_bits);
    if (extended == 0)
        return sign;
    if ((extended & (u128 { 1 } << (top_bit + 1))) != 0) {
        extended = shift_right_jam(extended, 1);
        ++exponent;
    }
    while ((extended & (u128 { 1 } << top_bit)) == 0) {
        extended <<= 1;
        --exponent;
    }
    if (exponent < minimum) {
        extended = shift_right_jam(extended, static_cast<unsigned>(minimum - exponent));
        exponent = minimum;
    }
    auto significand = extended >> 3;
    const auto rounding = static_cast<unsigned>(extended & 7);
    if (rounding > 4 || (rounding == 4 && (significand & 1) != 0))
        ++significand;
    if (significand >= (hidden_bit << 1)) {
        significand >>= 1;
        ++exponent;
    }
    if (exponent > maximum)
        return pack_special(FloatKind::Infinity, negative, precision, exponent_bits);
    const auto fraction_mask = hidden_bit - 1;
    const auto exponent_field
        = significand < hidden_bit ? 0U : static_cast<unsigned>(exponent + bias);
    return sign | (static_cast<u128>(exponent_field) << (precision - 1))
        | (significand & fraction_mask);
}

u128 round_to_binary(const FloatParts &value, unsigned precision, unsigned exponent_bits, int bias)
{
    if (value.kind != FloatKind::Finite)
        return pack_special(value.kind, value.negative, precision, exponent_bits);
    const auto extended = shift_right_jam(value.significand << 3, f128_precision - precision);
    return pack_extended(value.negative, value.exponent, extended, precision, exponent_bits, bias);
}

FloatParts decode_f128(u128 bits) { return decode_binary(bits, f128_precision, 15, f128_bias); }

u128 f128_add(u128 left_bits, u128 right_bits)
{
    auto left = decode_f128(left_bits);
    auto right = decode_f128(right_bits);
    if (left.kind == FloatKind::NaN || right.kind == FloatKind::NaN)
        return f128_quiet_nan;
    if (left.kind == FloatKind::Infinity || right.kind == FloatKind::Infinity) {
        if (left.kind == FloatKind::Infinity && right.kind == FloatKind::Infinity
            && left.negative != right.negative)
            return f128_quiet_nan;
        return left.kind == FloatKind::Infinity ? left_bits : right_bits;
    }
    if (left.kind == FloatKind::Zero && right.kind == FloatKind::Zero)
        return pack_special(
            FloatKind::Zero, left.negative == right.negative && left.negative, f128_precision, 15);
    if (left.kind == FloatKind::Zero)
        return right_bits;
    if (right.kind == FloatKind::Zero)
        return left_bits;
    if (left.exponent < right.exponent
        || (left.exponent == right.exponent && left.significand < right.significand))
        std::swap(left, right);
    const auto exponent = left.exponent;
    auto a = left.significand << 3;
    auto b = shift_right_jam(
        right.significand << 3, static_cast<unsigned>(left.exponent - right.exponent));
    if (left.negative == right.negative)
        return pack_extended(left.negative, exponent, a + b, f128_precision, 15, f128_bias);
    if (a == b)
        return 0;
    return pack_extended(left.negative, exponent, a - b, f128_precision, 15, f128_bias);
}

u128 f128_subtract(u128 left, u128 right) { return f128_add(left, right ^ f128_sign); }

struct UInt256 {
    std::uint64_t words[4] { };
};

void add_word(UInt256 &value, unsigned index, std::uint64_t word)
{
    while (word != 0 && index < 4) {
        const auto old = value.words[index];
        value.words[index] += word;
        word = value.words[index] < old ? 1 : 0;
        ++index;
    }
}

void add_shifted(UInt256 &value, u128 addend, unsigned shift)
{
    const auto offset = shift / 64;
    const auto remainder = shift % 64;
    const auto low = static_cast<std::uint64_t>(addend);
    const auto high = static_cast<std::uint64_t>(addend >> 64);
    if (remainder == 0) {
        add_word(value, offset, low);
        add_word(value, offset + 1, high);
    } else {
        add_word(value, offset, low << remainder);
        add_word(value, offset + 1, (high << remainder) | (low >> (64 - remainder)));
        add_word(value, offset + 2, high >> (64 - remainder));
    }
}

UInt256 multiply(u128 left, u128 right)
{
    UInt256 result;
    for (unsigned bit = 0; bit < f128_precision; ++bit)
        if (((right >> bit) & 1) != 0)
            add_shifted(result, left, bit);
    return result;
}

bool bit(const UInt256 &value, unsigned index)
{
    return ((value.words[index / 64] >> (index % 64)) & 1) != 0;
}

unsigned highest_bit(const UInt256 &value)
{
    for (unsigned i = 256; i != 0; --i)
        if (bit(value, i - 1))
            return i - 1;
    return 0;
}

u128 shifted_with_jam(const UInt256 &value, unsigned shift)
{
    u128 result = 0;
    bool lost = false;
    for (unsigned i = 0; i < shift; ++i)
        lost |= bit(value, i);
    for (unsigned i = 0; i < 128 && shift + i < 256; ++i)
        if (bit(value, shift + i))
            result |= u128 { 1 } << i;
    return result | static_cast<u128>(lost);
}

u128 f128_multiply(u128 left_bits, u128 right_bits)
{
    const auto left = decode_f128(left_bits);
    const auto right = decode_f128(right_bits);
    const bool negative = left.negative != right.negative;
    if (left.kind == FloatKind::NaN || right.kind == FloatKind::NaN)
        return f128_quiet_nan;
    if ((left.kind == FloatKind::Infinity && right.kind == FloatKind::Zero)
        || (right.kind == FloatKind::Infinity && left.kind == FloatKind::Zero))
        return f128_quiet_nan;
    if (left.kind == FloatKind::Infinity || right.kind == FloatKind::Infinity)
        return pack_special(FloatKind::Infinity, negative, f128_precision, 15);
    if (left.kind == FloatKind::Zero || right.kind == FloatKind::Zero)
        return pack_special(FloatKind::Zero, negative, f128_precision, 15);
    const auto product = multiply(left.significand, right.significand);
    const auto high = highest_bit(product);
    const auto exponent = left.exponent + right.exponent + (high == 225 ? 1 : 0);
    const auto extended = shifted_with_jam(product, high - (f128_precision + 2));
    return pack_extended(negative, exponent, extended, f128_precision, 15, f128_bias);
}

u128 f128_divide(u128 numerator_bits, u128 denominator_bits)
{
    const auto numerator = decode_f128(numerator_bits);
    const auto denominator = decode_f128(denominator_bits);
    const bool negative = numerator.negative != denominator.negative;
    if (numerator.kind == FloatKind::NaN || denominator.kind == FloatKind::NaN)
        return f128_quiet_nan;
    if ((numerator.kind == FloatKind::Zero && denominator.kind == FloatKind::Zero)
        || (numerator.kind == FloatKind::Infinity && denominator.kind == FloatKind::Infinity))
        return f128_quiet_nan;
    if (numerator.kind == FloatKind::Infinity || denominator.kind == FloatKind::Zero)
        return pack_special(FloatKind::Infinity, negative, f128_precision, 15);
    if (numerator.kind == FloatKind::Zero || denominator.kind == FloatKind::Infinity)
        return pack_special(FloatKind::Zero, negative, f128_precision, 15);
    int exponent = numerator.exponent - denominator.exponent;
    u128 remainder;
    if (numerator.significand >= denominator.significand)
        remainder = numerator.significand - denominator.significand;
    else {
        remainder = (numerator.significand << 1) - denominator.significand;
        --exponent;
    }
    u128 quotient = u128 { 1 } << (f128_precision + 2);
    for (unsigned bit_index = f128_precision + 2; bit_index != 0; --bit_index) {
        remainder <<= 1;
        if (remainder >= denominator.significand) {
            remainder -= denominator.significand;
            quotient |= u128 { 1 } << (bit_index - 1);
        }
    }
    if (remainder != 0)
        quotient |= 1;
    return pack_extended(negative, exponent, quotient, f128_precision, 15, f128_bias);
}

u128 f128_remainder(u128 numerator_bits, u128 denominator_bits)
{
    const auto numerator = decode_f128(numerator_bits);
    const auto denominator = decode_f128(denominator_bits);
    if (numerator.kind == FloatKind::NaN || denominator.kind == FloatKind::NaN
        || numerator.kind == FloatKind::Infinity || denominator.kind == FloatKind::Zero)
        return f128_quiet_nan;
    if (numerator.kind == FloatKind::Zero || denominator.kind == FloatKind::Infinity)
        return numerator_bits;

    const auto exponent_delta = numerator.exponent - denominator.exponent;
    if (exponent_delta < 0)
        return numerator_bits;

    // The significands are integers with a common binary scale. Compute
    // (numerator.significand * 2^exponent_delta) modulo the denominator
    // significand, then restore that scale to obtain the remainder.
    u128 remainder = 0;
    for (unsigned bit_index = f128_precision; bit_index != 0; --bit_index) {
        remainder = (remainder << 1) | ((numerator.significand >> (bit_index - 1)) & 1);
        remainder %= denominator.significand;
    }
    for (int shift = 0; shift < exponent_delta; ++shift)
        remainder = (remainder << 1) % denominator.significand;
    if (remainder == 0)
        return pack_special(FloatKind::Zero, numerator.negative, f128_precision, 15);

    const auto high_bit = highest_bit(remainder);
    const auto exponent
        = denominator.exponent - static_cast<int>(f128_fraction_bits) + static_cast<int>(high_bit);
    const auto significand = remainder << (f128_fraction_bits - high_bit);
    return pack_extended(
        numerator.negative, exponent, significand << 3, f128_precision, 15, f128_bias);
}

int f128_compare(u128 left_bits, u128 right_bits)
{
    const auto left = decode_f128(left_bits);
    const auto right = decode_f128(right_bits);
    if (left.kind == FloatKind::NaN || right.kind == FloatKind::NaN)
        return 2;
    if (left.kind == FloatKind::Zero && right.kind == FloatKind::Zero)
        return 0;
    if (left.kind == FloatKind::Zero)
        return right.negative ? 1 : -1;
    if (right.kind == FloatKind::Zero)
        return left.negative ? -1 : 1;
    if (left.negative != right.negative)
        return left.negative ? -1 : 1;
    if (left.kind == FloatKind::Infinity || right.kind == FloatKind::Infinity) {
        if (left.kind == right.kind)
            return 0;
        const auto magnitude = left.kind == FloatKind::Infinity ? 1 : -1;
        return left.negative ? -magnitude : magnitude;
    }
    const auto magnitude = left.exponent != right.exponent ? left.exponent < right.exponent ? -1 : 1
        : left.significand < right.significand             ? -1
        : left.significand > right.significand             ? 1
                                                           : 0;
    return left.negative ? -magnitude : magnitude;
}

u128 f128_from_integer(u128 magnitude, bool negative)
{
    if (magnitude == 0)
        return pack_special(FloatKind::Zero, negative, f128_precision, 15);
    const auto exponent = static_cast<int>(highest_bit(magnitude));
    const auto significand = magnitude << (f128_fraction_bits - exponent);
    return pack_extended(negative, exponent, significand << 3, f128_precision, 15, f128_bias);
}

std::optional<std::uint64_t> f128_to_integer(u128 bits, unsigned width, bool is_signed)
{
    const auto value = decode_f128(bits);
    if (value.kind == FloatKind::NaN || value.kind == FloatKind::Infinity)
        return std::nullopt;
    u128 magnitude = 0;
    if (value.kind == FloatKind::Finite && value.exponent >= 0) {
        if (value.exponent > static_cast<int>(f128_fraction_bits))
            return std::nullopt;
        magnitude = value.significand >> (f128_fraction_bits - value.exponent);
    }
    const u128 modulus = u128 { 1 } << width;
    if (is_signed) {
        const auto limit = u128 { 1 } << (width - 1);
        if (value.negative ? magnitude > limit : magnitude >= limit)
            return std::nullopt;
    } else if ((value.negative && magnitude != 0) || magnitude >= modulus) {
        return std::nullopt;
    }
    const auto encoded = value.negative ? (modulus - magnitude) & (modulus - 1) : magnitude;
    return static_cast<std::uint64_t>(encoded);
}

FloatParts decode_float_input(float value)
{
    return decode_binary(std::bit_cast<std::uint32_t>(value), 24, 8, 127);
}

FloatParts decode_double_input(double value)
{
    return decode_binary(std::bit_cast<std::uint64_t>(value), 53, 11, 1023);
}

u128 float_to_f128(const FloatParts &value)
{
    if (value.kind != FloatKind::Finite)
        return pack_special(value.kind, value.negative, f128_precision, 15);
    return pack_extended(
        value.negative, value.exponent, value.significand << 3, f128_precision, 15, f128_bias);
}

float f128_to_float(u128 value)
{
    const auto parts = decode_f128(value);
    const auto bits = static_cast<std::uint32_t>(round_to_binary(parts, 24, 8, 127));
    return std::bit_cast<float>(bits);
}

double f128_to_double(u128 value)
{
    const auto parts = decode_f128(value);
    const auto bits = static_cast<std::uint64_t>(round_to_binary(parts, 53, 11, 1023));
    return std::bit_cast<double>(bits);
}

constexpr std::uint32_t decimal_base = 1000000000;
// The unnormalized exact decimal denominator for the smallest binary128
// subnormal is 10^16606, which needs 1846 base-10^9 words.
constexpr unsigned decimal_capacity = 1900;

struct DecimalBig {
    std::uint32_t words[decimal_capacity] { };
    unsigned size = 0;

    static DecimalBig from_u128(u128 value)
    {
        DecimalBig result;
        while (value != 0) {
            result.words[result.size++] = static_cast<std::uint32_t>(value % decimal_base);
            value /= decimal_base;
        }
        return result;
    }

    static DecimalBig one()
    {
        DecimalBig result;
        result.words[0] = 1;
        result.size = 1;
        return result;
    }

    void normalize()
    {
        while (size != 0 && words[size - 1] == 0)
            --size;
    }

    void multiply_small(std::uint32_t factor)
    {
        if (factor == 0 || size == 0) {
            size = 0;
            return;
        }
        std::uint64_t carry = 0;
        for (unsigned i = 0; i < size; ++i) {
            const auto product = static_cast<std::uint64_t>(words[i]) * factor + carry;
            words[i] = static_cast<std::uint32_t>(product % decimal_base);
            carry = product / decimal_base;
        }
        while (carry != 0) {
            if (size == decimal_capacity)
                std::abort();
            words[size++] = static_cast<std::uint32_t>(carry % decimal_base);
            carry /= decimal_base;
        }
    }

    void add_small(std::uint32_t value)
    {
        if (size == 0) {
            if (value != 0) {
                words[0] = value;
                size = 1;
            }
            return;
        }
        std::uint64_t carry = value;
        for (unsigned i = 0; carry != 0 && i < size; ++i) {
            carry += words[i];
            words[i] = static_cast<std::uint32_t>(carry % decimal_base);
            carry /= decimal_base;
        }
        if (carry != 0) {
            if (size == decimal_capacity)
                std::abort();
            words[size++] = static_cast<std::uint32_t>(carry);
        }
    }

    void multiply_power_two(unsigned exponent)
    {
        while (exponent >= 29) {
            multiply_small(1U << 29);
            exponent -= 29;
        }
        if (exponent != 0)
            multiply_small(1U << exponent);
    }

    void multiply_power_five(unsigned exponent)
    {
        constexpr std::uint32_t power = 244140625; // 5^12
        while (exponent >= 12) {
            multiply_small(power);
            exponent -= 12;
        }
        while (exponent-- != 0)
            multiply_small(5);
    }

    void multiply_power_ten(unsigned exponent)
    {
        const auto whole = exponent / 9;
        if (whole != 0 && size != 0) {
            if (size + whole > decimal_capacity)
                std::abort();
            for (unsigned i = size; i != 0; --i)
                words[i - 1 + whole] = words[i - 1];
            std::fill_n(words, whole, 0);
            size += whole;
        }
        constexpr std::uint32_t remainder_powers[]
            = { 1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000 };
        multiply_small(remainder_powers[exponent % 9]);
    }

    void shift_base(unsigned places)
    {
        if (size == 0 || places == 0)
            return;
        if (size + places > decimal_capacity)
            std::abort();
        for (unsigned i = size; i != 0; --i)
            words[i - 1 + places] = words[i - 1];
        std::fill_n(words, places, 0);
        size += places;
    }

    [[nodiscard]] int compare(const DecimalBig &other) const
    {
        if (size != other.size)
            return size < other.size ? -1 : 1;
        for (unsigned i = size; i != 0; --i)
            if (words[i - 1] != other.words[i - 1])
                return words[i - 1] < other.words[i - 1] ? -1 : 1;
        return 0;
    }

    void subtract(const DecimalBig &other)
    {
        std::int64_t borrow = 0;
        for (unsigned i = 0; i < size; ++i) {
            auto value = static_cast<std::int64_t>(words[i]) - borrow
                - (i < other.size ? other.words[i] : 0);
            borrow = value < 0;
            if (borrow)
                value += decimal_base;
            words[i] = static_cast<std::uint32_t>(value);
        }
        normalize();
    }

    std::uint32_t divide_small(std::uint32_t divisor)
    {
        std::uint64_t remainder = 0;
        for (unsigned i = size; i != 0; --i) {
            const auto value = remainder * decimal_base + words[i - 1];
            words[i - 1] = static_cast<std::uint32_t>(value / divisor);
            remainder = value % divisor;
        }
        normalize();
        return static_cast<std::uint32_t>(remainder);
    }

    [[nodiscard]] unsigned decimal_digits() const
    {
        if (size == 0)
            return 1;
        auto leading = words[size - 1];
        unsigned digits = (size - 1) * 9;
        do {
            ++digits;
            leading /= 10;
        } while (leading != 0);
        return digits;
    }

    [[nodiscard]] bool odd() const { return size != 0 && (words[0] & 1) != 0; }

    [[nodiscard]] u128 to_u128() const
    {
        u128 result = 0;
        for (unsigned i = size; i != 0; --i)
            result = result * decimal_base + words[i - 1];
        return result;
    }

    void to_digits(char *output, unsigned &length) const
    {
        if (size == 0) {
            output[0] = '0';
            length = 1;
            return;
        }
        auto leading = words[size - 1];
        char reverse[16];
        unsigned count = 0;
        do {
            reverse[count++] = static_cast<char>('0' + leading % 10);
            leading /= 10;
        } while (leading != 0);
        length = 0;
        while (count != 0)
            output[length++] = reverse[--count];
        for (unsigned i = size - 1; i != 0; --i) {
            auto value = words[i - 1];
            for (unsigned digit = 0; digit < 9; ++digit) {
                output[length + 8 - digit] = static_cast<char>('0' + value % 10);
                value /= 10;
            }
            length += 9;
        }
    }
};

void divide_big(const DecimalBig &numerator, const DecimalBig &denominator, DecimalBig &quotient,
    DecimalBig &remainder)
{
    quotient = { };
    remainder = numerator;
    if (denominator.size == 0)
        std::abort();
    if (numerator.compare(denominator) < 0)
        return;
    const auto offset = numerator.size - denominator.size;
    if (offset >= decimal_capacity)
        std::abort();
    quotient.size = offset + 1;
    for (unsigned index = offset + 1; index != 0; --index) {
        const auto place = index - 1;
        auto shifted = denominator;
        shifted.shift_base(place);
        std::uint32_t low = 0;
        std::uint32_t high = decimal_base - 1;
        std::uint32_t best = 0;
        while (low <= high) {
            const auto middle = low + (high - low) / 2;
            auto product = shifted;
            product.multiply_small(middle);
            if (product.compare(remainder) <= 0) {
                best = middle;
                low = middle + 1;
            } else {
                if (middle == 0)
                    break;
                high = middle - 1;
            }
        }
        quotient.words[place] = best;
        if (best != 0) {
            auto product = shifted;
            product.multiply_small(best);
            remainder.subtract(product);
        }
    }
    quotient.normalize();
}

int compare_ratio_power_ten(
    const DecimalBig &numerator, const DecimalBig &denominator, int exponent)
{
    if (exponent >= 0) {
        auto scaled = denominator;
        scaled.multiply_power_ten(static_cast<unsigned>(exponent));
        return numerator.compare(scaled);
    }
    auto scaled = numerator;
    scaled.multiply_power_ten(static_cast<unsigned>(-exponent));
    return scaled.compare(denominator);
}

int compare_ratio_power_two(
    const DecimalBig &numerator, const DecimalBig &denominator, int exponent)
{
    if (exponent >= 0) {
        auto scaled = denominator;
        scaled.multiply_power_two(static_cast<unsigned>(exponent));
        return numerator.compare(scaled);
    }
    auto scaled = numerator;
    scaled.multiply_power_two(static_cast<unsigned>(-exponent));
    return scaled.compare(denominator);
}

void exact_decimal(const FloatParts &value, DecimalBig &numerator, DecimalBig &denominator)
{
    numerator = DecimalBig::from_u128(value.significand);
    const auto exponent = value.exponent - static_cast<int>(f128_fraction_bits);
    if (exponent >= 0) {
        numerator.multiply_power_two(static_cast<unsigned>(exponent));
        denominator = DecimalBig::one();
    } else {
        const auto scale = static_cast<unsigned>(-exponent);
        numerator.multiply_power_five(scale);
        denominator = DecimalBig::one();
        denominator.multiply_power_ten(scale);
    }
}

u128 decimal_to_binary(const DecimalBig &coefficient, int decimal_scale, bool negative,
    unsigned precision, unsigned exponent_bits, int bias)
{
    auto numerator = coefficient;
    auto denominator = DecimalBig::one();
    if (decimal_scale >= 0)
        numerator.multiply_power_ten(static_cast<unsigned>(decimal_scale));
    else
        denominator.multiply_power_ten(static_cast<unsigned>(-decimal_scale));
    const auto decimal_exponent
        = static_cast<int>(coefficient.decimal_digits()) - 1 + decimal_scale;
    constexpr std::int64_t log2_ten_numerator = 3321928094887362LL;
    constexpr std::int64_t log2_ten_denominator = 1000000000000000LL;
    const auto approximate = static_cast<i128>(decimal_exponent) * log2_ten_numerator;
    auto exponent = approximate >= 0
        ? static_cast<int>(approximate / log2_ten_denominator)
        : -static_cast<int>((-approximate + log2_ten_denominator - 1) / log2_ten_denominator);
    while (compare_ratio_power_two(numerator, denominator, exponent) < 0)
        --exponent;
    while (compare_ratio_power_two(numerator, denominator, exponent + 1) >= 0)
        ++exponent;
    const auto binary_scale = static_cast<int>(precision + 2) - exponent;
    auto scaled_numerator = numerator;
    auto scaled_denominator = denominator;
    if (binary_scale >= 0)
        scaled_numerator.multiply_power_two(static_cast<unsigned>(binary_scale));
    else
        scaled_denominator.multiply_power_two(static_cast<unsigned>(-binary_scale));
    DecimalBig quotient, remainder;
    divide_big(scaled_numerator, scaled_denominator, quotient, remainder);
    auto significand = quotient.to_u128();
    if (remainder.size != 0)
        significand |= 1;
    return pack_extended(negative, exponent, significand, precision, exponent_bits, bias);
}

std::uint64_t format_binary(u128 bits, unsigned precision, unsigned exponent_bits, int bias,
    unsigned maximum_digits, char *output, std::uint64_t capacity)
{
    const auto value = decode_binary(bits, precision, exponent_bits, bias);
    char result[128];
    unsigned length = 0;
    if (value.kind == FloatKind::NaN) {
        std::memcpy(result, "nan", 3);
        length = 3;
    } else if (value.kind == FloatKind::Infinity) {
        if (value.negative)
            result[length++] = '-';
        std::memcpy(result + length, "inf", 3);
        length += 3;
    } else if (value.kind == FloatKind::Zero) {
        if (value.negative)
            result[length++] = '-';
        std::memcpy(result + length, "0.0", 3);
        length += 3;
    } else {
        DecimalBig numerator, denominator;
        exact_decimal(value, numerator, denominator);
        auto exponent = static_cast<int>(numerator.decimal_digits())
            - static_cast<int>(denominator.decimal_digits());
        if (compare_ratio_power_ten(numerator, denominator, exponent) < 0)
            --exponent;
        DecimalBig coefficient;
        int scale = 0;
        for (unsigned digits = 1; digits <= maximum_digits; ++digits) {
            const auto decimal_shift = static_cast<int>(digits) - 1 - exponent;
            auto scaled_numerator = numerator;
            auto scaled_denominator = denominator;
            if (decimal_shift >= 0)
                scaled_numerator.multiply_power_ten(static_cast<unsigned>(decimal_shift));
            else
                scaled_denominator.multiply_power_ten(static_cast<unsigned>(-decimal_shift));
            DecimalBig remainder;
            divide_big(scaled_numerator, scaled_denominator, coefficient, remainder);
            auto twice_remainder = remainder;
            twice_remainder.multiply_small(2);
            const auto half = twice_remainder.compare(scaled_denominator);
            scale = exponent - static_cast<int>(digits) + 1;
            auto lower = coefficient;
            auto upper = lower;
            upper.add_small(1);
            const bool round_up = half > 0 || (half == 0 && lower.odd());
            // At asymmetric rounding boundaries, the adjacent candidate may
            // round-trip even when the nearest decimal candidate does not.
            auto nearest = round_up ? upper : lower;
            auto adjacent = round_up ? lower : upper;
            if (decimal_to_binary(nearest, scale, value.negative, precision, exponent_bits, bias)
                == bits) {
                coefficient = nearest;
                break;
            }
            if (decimal_to_binary(adjacent, scale, value.negative, precision, exponent_bits, bias)
                == bits) {
                coefficient = adjacent;
                break;
            }
            if (digits == maximum_digits)
                std::abort();
        }
        while (coefficient.size != 0 && coefficient.words[0] % 10 == 0) {
            coefficient.divide_small(10);
            ++scale;
        }
        char digits[64];
        unsigned digit_count = 0;
        coefficient.to_digits(digits, digit_count);
        const auto decimal_exponent = static_cast<int>(digit_count) - 1 + scale;
        if (value.negative)
            result[length++] = '-';
        if (decimal_exponent >= -4 && decimal_exponent < static_cast<int>(digit_count)) {
            const auto point = decimal_exponent + 1;
            if (point <= 0) {
                result[length++] = '0';
                result[length++] = '.';
                for (int i = 0; i < -point; ++i)
                    result[length++] = '0';
                std::memcpy(result + length, digits, digit_count);
                length += digit_count;
            } else if (point >= static_cast<int>(digit_count)) {
                std::memcpy(result + length, digits, digit_count);
                length += digit_count;
                for (int i = static_cast<int>(digit_count); i < point; ++i)
                    result[length++] = '0';
                result[length++] = '.';
                result[length++] = '0';
            } else {
                std::memcpy(result + length, digits, static_cast<unsigned>(point));
                length += static_cast<unsigned>(point);
                result[length++] = '.';
                std::memcpy(result + length, digits + point, digit_count - point);
                length += digit_count - point;
            }
        } else {
            result[length++] = digits[0];
            if (digit_count > 1) {
                result[length++] = '.';
                std::memcpy(result + length, digits + 1, digit_count - 1);
                length += digit_count - 1;
            }
            result[length++] = 'e';
            result[length++] = decimal_exponent < 0 ? '-' : '+';
            auto magnitude = static_cast<unsigned>(
                decimal_exponent < 0 ? -decimal_exponent : decimal_exponent);
            char reverse[16];
            unsigned count = 0;
            do {
                reverse[count++] = static_cast<char>('0' + magnitude % 10);
                magnitude /= 10;
            } while (magnitude != 0);
            while (count != 0)
                result[length++] = reverse[--count];
        }
    }
    if (length > capacity)
        return 0;
    std::memcpy(output, result, length);
    return length;
}

} // namespace

extern "C" void *ryo_rt_alloc(std::uint64_t size, std::uint64_t alignment)
{
    if (!valid_alignment(alignment))
        allocation_failure();
    if (size == 0)
        allocation_failure();
    const auto actual_alignment = std::max<std::uint64_t>(alignment, alignof(void *));
    if (actual_alignment <= alignof(std::max_align_t)) {
        const auto bucket = small_bucket(size);
        if (bucket < small_bucket_count) {
            if (!small_slab_initialized[bucket]) {
                const auto capacity = std::uint64_t { 1 } << bucket;
                const auto stride
                    = (sizeof(SmallAllocationHeader) + capacity + alignof(std::max_align_t) - 1)
                    / alignof(std::max_align_t) * alignof(std::max_align_t);
                const auto slab_size = page_round_up(stride * small_slab_blocks);
                auto *slab = static_cast<std::byte *>(os_reserve(slab_size));
                if (slab == nullptr)
                    allocation_failure();
                for (std::size_t index = 0; index < small_slab_blocks; ++index) {
                    auto *header = reinterpret_cast<SmallAllocationHeader *>(slab + index * stride);
                    header->base = slab;
                    header->mapped_size = slab_size;
                    header->bucket = static_cast<std::uint8_t>(bucket);
                    header->magic = small_allocation_magic;
                    auto *block = reinterpret_cast<SmallFreeBlock *>(
                        reinterpret_cast<std::byte *>(header) + sizeof(SmallAllocationHeader));
                    block->next = small_free_lists[bucket];
                    small_free_lists[bucket] = block;
                }
                small_slab_initialized[bucket] = true;
            }
            auto *cached = small_free_lists[bucket];
            if (cached != nullptr) {
                small_free_lists[bucket] = cached->next;
                return cached;
            }
        }
    }
    const auto extra = sizeof(SmallAllocationHeader) + actual_alignment - 1;
    if (size > std::numeric_limits<std::uint64_t>::max() - extra)
        allocation_failure();
    const auto mapped_size = page_round_up(size + extra);
    auto *base = static_cast<std::byte *>(os_reserve(mapped_size));
    if (base == nullptr)
        allocation_failure();
    auto address = reinterpret_cast<std::uintptr_t>(base) + sizeof(SmallAllocationHeader);
    address = (address + actual_alignment - 1) & ~(actual_alignment - 1);
    auto *header
        = reinterpret_cast<SmallAllocationHeader *>(address - sizeof(SmallAllocationHeader));
    header->base = base;
    header->mapped_size = mapped_size;
    header->bucket = uncached_allocation_bucket;
    header->magic = small_allocation_magic;
    return reinterpret_cast<void *>(address);
}

extern "C" void *ryo_rt_continuation_owner_create()
{
    auto *owner = static_cast<RyoRuntimeContinuationOwner *>(
        ryo_rt_alloc(sizeof(RyoRuntimeContinuationOwner), alignof(RyoRuntimeContinuationOwner)));
    *owner = { nullptr, 0, 0, 0, false };
    return owner;
}

extern "C" void *ryo_rt_continuation_owner_alloc(
    void *opaque_owner, std::uint64_t site, std::uint64_t size, std::uint64_t alignment)
{
    auto *owner = static_cast<RyoRuntimeContinuationOwner *>(opaque_owner);
    if (owner == nullptr || !valid_alignment(alignment))
        allocation_failure();
    if (owner->capacity == 0 || (owner->size + 1) * 4 >= owner->capacity * 3) {
        const auto new_capacity = owner->capacity == 0 ? std::size_t { 8 } : owner->capacity * 2;
        if (new_capacity < owner->capacity
            || new_capacity > std::numeric_limits<std::size_t>::max()
                    / sizeof(RyoRuntimeContinuationAllocation))
            allocation_failure();
        auto *allocations = static_cast<RyoRuntimeContinuationAllocation *>(
            ryo_rt_alloc(new_capacity * sizeof(RyoRuntimeContinuationAllocation),
                alignof(RyoRuntimeContinuationAllocation)));
        std::memset(allocations, 0,
            new_capacity * sizeof(RyoRuntimeContinuationAllocation));
        for (std::size_t index = 0; index < owner->capacity; ++index) {
            const auto &old = owner->allocations[index];
            if (old.storage == nullptr)
                continue;
            auto slot = static_cast<std::size_t>(old.site) & (new_capacity - 1);
            while (allocations[slot].storage != nullptr)
                slot = (slot + 1) & (new_capacity - 1);
            allocations[slot] = old;
        }
        ryo_rt_release(owner->allocations);
        owner->allocations = allocations;
        owner->capacity = new_capacity;
    }

    auto slot = static_cast<std::size_t>(site) & (owner->capacity - 1);
    while (owner->allocations[slot].storage != nullptr) {
        auto &existing = owner->allocations[slot];
        if (existing.site == site) {
            if (existing.size != size || existing.alignment != alignment)
                allocation_failure();
            return existing.storage;
        }
        slot = (slot + 1) & (owner->capacity - 1);
    }
    auto *storage = ryo_rt_alloc(size, alignment);
    owner->allocations[slot] = { site, size, alignment, storage };
    ++owner->size;
    return storage;
}

extern "C" void ryo_rt_continuation_owner_enter(void *opaque_owner)
{
    auto *owner = static_cast<RyoRuntimeContinuationOwner *>(opaque_owner);
    if (owner == nullptr || owner->active_calls == std::numeric_limits<std::size_t>::max())
        allocation_failure();
    ++owner->active_calls;
}

extern "C" void ryo_rt_continuation_owner_keep(void *opaque_owner)
{
    auto *owner = static_cast<RyoRuntimeContinuationOwner *>(opaque_owner);
    if (owner != nullptr)
        owner->release_requested = false;
}

extern "C" void ryo_rt_continuation_owner_release(void *opaque_owner)
{
    auto *owner = static_cast<RyoRuntimeContinuationOwner *>(opaque_owner);
    if (owner == nullptr)
        return;
    owner->release_requested = true;
    if (owner->active_calls != 0)
        return;
    for (std::size_t index = 0; index < owner->capacity; ++index)
        ryo_rt_release(owner->allocations[index].storage);
    ryo_rt_release(owner->allocations);
    ryo_rt_release(owner);
}

extern "C" void ryo_rt_continuation_owner_leave(void *opaque_owner)
{
    auto *owner = static_cast<RyoRuntimeContinuationOwner *>(opaque_owner);
    if (owner == nullptr || owner->active_calls == 0)
        allocation_failure();
    --owner->active_calls;
    if (owner->active_calls == 0 && owner->release_requested)
        ryo_rt_continuation_owner_release(owner);
}

extern "C" void *ryo_rt_task_invocation_set(void *invocation)
{
    auto *previous = task_invocation;
    task_invocation = invocation;
    task_current_id = 0;
    task_current_signature = 0;
    return previous;
}

extern "C" void *ryo_rt_task_detach_current()
{
    auto *invocation = task_invocation;
    if (invocation == nullptr)
        return nullptr;
    auto *record = task_invocation_record(invocation);
    auto *status = record->status;
    if (status == nullptr || status->suspended)
        return nullptr;
    if (status->cancelled)
        ryo_rt_abort();
    auto *pending = static_cast<TaskPending *>(
        ryo_rt_alloc(sizeof(TaskPending), alignof(TaskPending)));
    pending->invocation = invocation;
    pending->state = TaskPending::State::Suspended;
    lock_task();
    if (task_next_id == 0) {
        unlock_task();
        destroy_task(pending);
        return nullptr;
    }
    pending->id = task_next_id++;
    pending->next = task_pending;
    task_pending = pending;
    unlock_task();
    status->suspended = true;
    status->cancelled = false;
    task_current_id = pending->id;
    task_current_signature = record->result_signature;
    return record->result_storage;
}

extern "C" std::uint64_t ryo_rt_task_current_id()
{
    return task_current_id;
}

extern "C" std::uint64_t ryo_rt_task_current_signature()
{
    return task_current_signature;
}

extern "C" std::uint8_t ryo_rt_task_complete(
    std::uint64_t request_id, const void *result, std::uint64_t result_size,
    std::uint64_t result_alignment, std::uint64_t result_signature)
{
    if (result == nullptr)
        return 0;
    const auto address = reinterpret_cast<std::uintptr_t>(result);
    if (result_alignment == 0 || address % result_alignment != 0)
        return 0;
    auto *pending = claim_completion_task(
        request_id, result_size, result_alignment, result_signature);
    if (pending == nullptr)
        return 0;
    auto *record = task_invocation_record(pending->invocation);
    std::memcpy(record->result_storage, result, static_cast<std::size_t>(result_size));
    auto *status = record->status;
    status->suspended = false;
    status->cancelled = false;
    if (task_invocation == pending->invocation) {
        pending->state = TaskPending::State::Completed;
        destroy_task(pending);
        return 1;
    }
    using Continuation = void (*)(void *, void *, void *, void *, std::uint8_t);
    auto callback = reinterpret_cast<Continuation>(record->continuation);
    callback(record->continuation_site, record->result_storage,
        record->output_storage, record->scope, 0);
    pending->state = TaskPending::State::Completed;
    destroy_task(pending);
    return 1;
}

extern "C" std::uint8_t ryo_rt_task_cancel(std::uint64_t request_id)
{
    auto *pending = claim_task(request_id, TaskPending::State::Cancelling);
    if (pending == nullptr)
        return 0;
    auto *record = task_invocation_record(pending->invocation);
    if (record->status != nullptr)
        record->status->cancelled = true;
    using Continuation = void (*)(void *, void *, void *, void *, std::uint8_t);
    auto callback = reinterpret_cast<Continuation>(record->continuation);
    callback(record->continuation_site, record->result_storage,
        record->output_storage, record->scope, 1);
    pending->state = TaskPending::State::Cleaned;
    auto *site = static_cast<void **>(record->continuation_site);
    auto *frame = site == nullptr ? nullptr : static_cast<void *>(site[0]);
    auto *frame_fields = static_cast<void **>(frame);
    if (frame_fields != nullptr && frame_fields[5] != nullptr)
        ryo_rt_continuation_owner_release(frame_fields[5]);
    destroy_task(pending);
    return 1;
}

extern "C" void ryo_rt_release(void *pointer)
{
    if (pointer == nullptr)
        return;
    auto *header = reinterpret_cast<SmallAllocationHeader *>(
        reinterpret_cast<std::uintptr_t>(pointer) - sizeof(SmallAllocationHeader));
    if (header->magic == small_allocation_magic) {
        if (header->bucket < small_bucket_count) {
            auto *block = static_cast<SmallFreeBlock *>(pointer);
            block->next = small_free_lists[header->bucket];
            small_free_lists[header->bucket] = block;
            return;
        }
        os_release(header->base, header->mapped_size);
        return;
    }
}

extern "C" void ryo_rt_memmove(void *destination, const void *source, std::uint64_t byte_count)
{
    if (byte_count == 0)
        return;
    std::memmove(destination, source, static_cast<std::size_t>(byte_count));
}

extern "C" void ryo_rt_memcpy(void *destination, const void *source, std::uint64_t byte_count)
{
    if (byte_count == 0)
        return;
    std::memcpy(destination, source, static_cast<std::size_t>(byte_count));
}

extern "C" void ryo_rt_memset_zero(void *destination, std::uint64_t byte_count)
{
    if (byte_count == 0)
        return;
    std::memset(destination, 0, static_cast<std::size_t>(byte_count));
}

extern "C" void ryo_rt_process_init(std::int32_t argc, const char *const *argv)
{
    process_argument_count = argc > 0 ? static_cast<std::uint64_t>(argc) : 0;
    process_arguments = argv;
}

extern "C" const char *const *ryo_rt_process_args(std::uint64_t *count)
{
    if (count != nullptr)
        *count = process_argument_count;
    return process_arguments;
}

namespace {

void set_process_status(int status, std::int32_t *kind, std::int32_t *code)
{
    if (kind != nullptr)
        *kind = 2;
    if (code != nullptr)
        *code = 0;
#if defined(_WIN32)
    if (kind != nullptr)
        *kind = 0;
    if (code != nullptr)
        *code = status;
#else
    if (WIFEXITED(status)) {
        if (kind != nullptr)
            *kind = 0;
        if (code != nullptr)
            *code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        if (kind != nullptr)
            *kind = 1;
        if (code != nullptr)
            *code = WTERMSIG(status);
    }
#endif
}

void set_process_error(std::int32_t *error, std::int32_t value)
{
    if (error != nullptr)
        *error = value;
}

}

extern "C" std::int32_t ryo_rt_process_spawn(const char *program, const char *const *arguments,
    std::uint64_t count, const char *const *environment, std::uint64_t environment_count,
    const char *working_directory, std::uint32_t stdin_mode,
    std::uint32_t stdout_mode, std::uint32_t stderr_mode, std::intptr_t *handle,
    std::intptr_t *stdin_handle, std::intptr_t *stdout_handle, std::intptr_t *stderr_handle,
    std::int32_t *error)
{
    set_process_error(error, 0);
    if (handle != nullptr)
        *handle = -1;
    if (stdin_handle != nullptr)
        *stdin_handle = -1;
    if (stdout_handle != nullptr)
        *stdout_handle = -1;
    if (stderr_handle != nullptr)
        *stderr_handle = -1;
    if (program == nullptr || (count != 0 && arguments == nullptr)
        || (environment_count != 0 && environment == nullptr)) {
#if defined(_WIN32)
        set_process_error(error, static_cast<std::int32_t>(ERROR_INVALID_PARAMETER));
#else
        set_process_error(error, EINVAL);
#endif
        return -1;
    }
#if defined(_WIN32)
    if (environment_count != 0) {
        set_process_error(error, ERROR_NOT_SUPPORTED);
        return -1;
    }
    std::size_t command_length = std::strlen(program) + 3;
    for (std::uint64_t index = 0; index < count; ++index)
        command_length += (arguments[index] == nullptr ? 0 : std::strlen(arguments[index])) + 3;
    auto *command = static_cast<char *>(ryo_rt_alloc(command_length, alignof(char)));
    std::size_t offset = 0;
    const auto append_argument = [&](const char *value) {
        command[offset++] = '"';
        if (value != nullptr)
            while (*value != '\0') {
                if (*value == '"' || *value == '\\')
                    command[offset++] = '\\';
                command[offset++] = *value++;
            }
        command[offset++] = '"';
        command[offset++] = ' ';
    };
    append_argument(program);
    for (std::uint64_t index = 0; index < count; ++index)
        append_argument(arguments[index]);
    command[offset] = '\0';
    STARTUPINFOA startup { };
    startup.cb = sizeof(startup);
    HANDLE null_handle = INVALID_HANDLE_VALUE;
    HANDLE child_stdin = INVALID_HANDLE_VALUE;
    HANDLE child_stdout = INVALID_HANDLE_VALUE;
    HANDLE child_stderr = INVALID_HANDLE_VALUE;
    HANDLE parent_stdin = INVALID_HANDLE_VALUE;
    HANDLE parent_stdout = INVALID_HANDLE_VALUE;
    HANDLE parent_stderr = INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES security { sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    PROCESS_INFORMATION process { };
    BOOL created = FALSE;
    if (stdin_mode != 0 || stdout_mode != 0 || stderr_mode != 0) {
        startup.dwFlags |= STARTF_USESTDHANDLES;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    }
    if (stdin_mode == 2 && !CreatePipe(&parent_stdin, &child_stdin, &security, 0))
        goto windows_spawn_failed;
    if (stdout_mode == 2 && !CreatePipe(&child_stdout, &parent_stdout, &security, 0))
        goto windows_spawn_failed;
    if (stderr_mode == 2 && !CreatePipe(&child_stderr, &parent_stderr, &security, 0))
        goto windows_spawn_failed;
    if (stdin_mode == 2)
        SetHandleInformation(parent_stdin, HANDLE_FLAG_INHERIT, 0);
    if (stdout_mode == 2)
        SetHandleInformation(parent_stdout, HANDLE_FLAG_INHERIT, 0);
    if (stderr_mode == 2)
        SetHandleInformation(parent_stderr, HANDLE_FLAG_INHERIT, 0);
    if (stdin_mode == 1 || stdout_mode == 1 || stderr_mode == 1) {
        null_handle = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (null_handle == INVALID_HANDLE_VALUE) {
            set_process_error(error, static_cast<std::int32_t>(GetLastError()));
            ryo_rt_release(command);
            return -1;
        }
        startup.hStdInput = stdin_mode == 1 ? null_handle : GetStdHandle(STD_INPUT_HANDLE);
        startup.hStdOutput = stdout_mode == 1 ? null_handle : GetStdHandle(STD_OUTPUT_HANDLE);
        startup.hStdError = stderr_mode == 1 ? null_handle : GetStdHandle(STD_ERROR_HANDLE);
    }
    if (stdin_mode == 2) {
        startup.hStdInput = child_stdin;
    }
    if (stdout_mode == 2) {
        startup.hStdOutput = child_stdout;
    }
    if (stderr_mode == 2) {
        startup.hStdError = child_stderr;
    }
    created = CreateProcessA(nullptr, command, nullptr, nullptr,
        stdin_mode != 0 || stdout_mode != 0 || stderr_mode != 0, 0, nullptr,
        (working_directory != nullptr && working_directory[0] != '\0') ? working_directory
                                                                       : nullptr,
        &startup, &process);
    ryo_rt_release(command);
    if (null_handle != INVALID_HANDLE_VALUE)
        CloseHandle(null_handle);
    if (child_stdin != INVALID_HANDLE_VALUE)
        CloseHandle(child_stdin);
    if (child_stdout != INVALID_HANDLE_VALUE)
        CloseHandle(child_stdout);
    if (child_stderr != INVALID_HANDLE_VALUE)
        CloseHandle(child_stderr);
    if (!created) {
        set_process_error(error, static_cast<std::int32_t>(GetLastError()));
        if (parent_stdin != INVALID_HANDLE_VALUE)
            CloseHandle(parent_stdin);
        if (parent_stdout != INVALID_HANDLE_VALUE)
            CloseHandle(parent_stdout);
        if (parent_stderr != INVALID_HANDLE_VALUE)
            CloseHandle(parent_stderr);
        return -1;
    }
    CloseHandle(process.hThread);
    if (handle != nullptr)
        *handle = reinterpret_cast<std::intptr_t>(process.hProcess);
    else
        CloseHandle(process.hProcess);
    if (stdin_handle != nullptr && stdin_mode == 2)
        *stdin_handle = reinterpret_cast<std::intptr_t>(parent_stdin);
    if (stdout_handle != nullptr && stdout_mode == 2)
        *stdout_handle = reinterpret_cast<std::intptr_t>(parent_stdout);
    if (stderr_handle != nullptr && stderr_mode == 2)
        *stderr_handle = reinterpret_cast<std::intptr_t>(parent_stderr);
    return 0;

windows_spawn_failed:
    set_process_error(error, static_cast<std::int32_t>(GetLastError()));
    if (parent_stdin != INVALID_HANDLE_VALUE)
        CloseHandle(parent_stdin);
    if (parent_stdout != INVALID_HANDLE_VALUE)
        CloseHandle(parent_stdout);
    if (parent_stderr != INVALID_HANDLE_VALUE)
        CloseHandle(parent_stderr);
    if (child_stdin != INVALID_HANDLE_VALUE)
        CloseHandle(child_stdin);
    if (child_stdout != INVALID_HANDLE_VALUE)
        CloseHandle(child_stdout);
    if (child_stderr != INVALID_HANDLE_VALUE)
        CloseHandle(child_stderr);
    ryo_rt_release(command);
    return -1;
#else
    if (count > (std::numeric_limits<std::size_t>::max() / sizeof(char *)) - 2) {
        set_process_error(error, EOVERFLOW);
        return -1;
    }
    auto **argv = static_cast<char **>(ryo_rt_alloc((count + 2) * sizeof(char *), alignof(char *)));
    argv[0] = const_cast<char *>(program);
    for (std::uint64_t index = 0; index < count; ++index)
        argv[index + 1] = const_cast<char *>(arguments[index]);
    argv[count + 1] = nullptr;
    int child_stdin = -1;
    int child_stdout = -1;
    int child_stderr = -1;
    int parent_stdin = -1;
    int parent_stdout = -1;
    int parent_stderr = -1;
    int spawn_error_read = -1;
    int spawn_error_write = -1;
    int spawn_error_pipe[2] {};
    int child_error = 0;
    std::size_t child_error_bytes = 0;
    pid_t child = -1;
    if (::pipe(spawn_error_pipe) != 0)
        goto posix_spawn_failed;
    spawn_error_read = spawn_error_pipe[0];
    spawn_error_write = spawn_error_pipe[1];
    if (::fcntl(spawn_error_write, F_SETFD, FD_CLOEXEC) != 0)
        goto posix_spawn_failed;
    if (stdin_mode == 2) {
        int pipe_fds[2];
        if (::pipe(pipe_fds) != 0)
            goto posix_spawn_failed;
        child_stdin = pipe_fds[0];
        parent_stdin = pipe_fds[1];
    }
    if (stdout_mode == 2) {
        int pipe_fds[2];
        if (::pipe(pipe_fds) != 0)
            goto posix_spawn_failed;
        parent_stdout = pipe_fds[0];
        child_stdout = pipe_fds[1];
    }
    if (stderr_mode == 2) {
        int pipe_fds[2];
        if (::pipe(pipe_fds) != 0)
            goto posix_spawn_failed;
        parent_stderr = pipe_fds[0];
        child_stderr = pipe_fds[1];
    }
    child = ::fork();
    if (child < 0) {
        set_process_error(error, errno);
        goto posix_spawn_failed;
    }
    if (child == 0) {
        ::close(spawn_error_read);
        if (child_stdin >= 0) {
            ::dup2(child_stdin, STDIN_FILENO);
            ::close(child_stdin);
            ::close(parent_stdin);
        }
        if (child_stdout >= 0) {
            ::dup2(child_stdout, STDOUT_FILENO);
            ::close(child_stdout);
            ::close(parent_stdout);
        }
        if (child_stderr >= 0) {
            ::dup2(child_stderr, STDERR_FILENO);
            ::close(child_stderr);
            ::close(parent_stderr);
        }
        if (stdin_mode == 1 || stdout_mode == 1 || stderr_mode == 1) {
            const int input = stdin_mode == 1 ? ::open("/dev/null", O_RDONLY) : -1;
            const int output = stdout_mode == 1 ? ::open("/dev/null", O_WRONLY) : -1;
            const int diagnostic = stderr_mode == 1 ? ::open("/dev/null", O_WRONLY) : -1;
            if ((stdin_mode == 1 && input < 0) || (stdout_mode == 1 && output < 0)
                || (stderr_mode == 1 && diagnostic < 0)) {
                const int failure = errno;
                (void)::write(spawn_error_write, &failure, sizeof(failure));
                ::_exit(127);
            }
            if (input >= 0)
                ::dup2(input, STDIN_FILENO);
            if (output >= 0)
                ::dup2(output, STDOUT_FILENO);
            if (diagnostic >= 0)
                ::dup2(diagnostic, STDERR_FILENO);
            if (input >= 0)
                ::close(input);
            if (output >= 0)
                ::close(output);
            if (diagnostic >= 0)
                ::close(diagnostic);
        }
        if (working_directory != nullptr && working_directory[0] != '\0'
            && ::chdir(working_directory) != 0) {
            const int failure = errno;
            (void)::write(spawn_error_write, &failure, sizeof(failure));
            ::_exit(127);
        }
        for (std::uint64_t index = 0; index < environment_count; ++index) {
            const char *entry = environment[index];
            const char *separator = entry == nullptr ? nullptr : std::strchr(entry, '=');
            if (separator == nullptr || separator == entry) {
                const int failure = EINVAL;
                (void)::write(spawn_error_write, &failure, sizeof(failure));
                ::_exit(127);
            }
            if (::putenv(const_cast<char *>(entry)) != 0) {
                const int failure = errno;
                (void)::write(spawn_error_write, &failure, sizeof(failure));
                ::_exit(127);
            }
        }
        ::execvp(program, argv);
        const int failure = errno;
        (void)::write(spawn_error_write, &failure, sizeof(failure));
        ::_exit(127);
    }
    ::close(spawn_error_write);
    spawn_error_write = -1;
    while (child_error_bytes < sizeof(child_error)) {
        const auto read_count = ::read(spawn_error_read,
            reinterpret_cast<char *>(&child_error) + child_error_bytes,
            sizeof(child_error) - child_error_bytes);
        if (read_count > 0) {
            child_error_bytes += static_cast<std::size_t>(read_count);
        } else if (read_count < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    ::close(spawn_error_read);
    spawn_error_read = -1;
    if (child_error_bytes != 0) {
        int status = 0;
        (void)::waitpid(child, &status, 0);
        set_process_error(error, child_error);
        goto posix_spawn_failed;
    }
    ryo_rt_release(argv);
    if (child_stdin >= 0)
        ::close(child_stdin);
    if (child_stdout >= 0)
        ::close(child_stdout);
    if (child_stderr >= 0)
        ::close(child_stderr);
    if (handle != nullptr)
        *handle = static_cast<std::intptr_t>(child);
    if (stdin_handle != nullptr)
        *stdin_handle = static_cast<std::intptr_t>(parent_stdin);
    if (stdout_handle != nullptr)
        *stdout_handle = static_cast<std::intptr_t>(parent_stdout);
    if (stderr_handle != nullptr)
        *stderr_handle = static_cast<std::intptr_t>(parent_stderr);
    return 0;

posix_spawn_failed:
    if (spawn_error_read >= 0)
        ::close(spawn_error_read);
    if (spawn_error_write >= 0)
        ::close(spawn_error_write);
    if (child_stdin >= 0)
        ::close(child_stdin);
    if (child_stdout >= 0)
        ::close(child_stdout);
    if (child_stderr >= 0)
        ::close(child_stderr);
    if (parent_stdin >= 0)
        ::close(parent_stdin);
    if (parent_stdout >= 0)
        ::close(parent_stdout);
    if (parent_stderr >= 0)
        ::close(parent_stderr);
    if (argv != nullptr)
        ryo_rt_release(argv);
    if (error != nullptr && *error == 0)
        *error = errno;
    return -1;
#endif
}

extern "C" std::int32_t ryo_rt_process_wait(
    std::intptr_t handle, std::int32_t *kind, std::int32_t *code, std::int32_t *error)
{
    set_process_error(error, 0);
#if defined(_WIN32)
    const auto process = reinterpret_cast<HANDLE>(handle);
    if (process == nullptr || WaitForSingleObject(process, INFINITE) != WAIT_OBJECT_0) {
        set_process_error(error, static_cast<std::int32_t>(GetLastError()));
        return -1;
    }
    DWORD status = 0;
    if (!GetExitCodeProcess(process, &status)) {
        set_process_error(error, static_cast<std::int32_t>(GetLastError()));
        CloseHandle(process);
        return -1;
    }
    CloseHandle(process);
    set_process_status(static_cast<std::int32_t>(status), kind, code);
    return 0;
#else
    if (handle <= 0) {
        set_process_error(error, EINVAL);
        return -1;
    }
    int status = 0;
    pid_t result = 0;
    do {
        result = ::waitpid(static_cast<pid_t>(handle), &status, 0);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        set_process_error(error, errno);
        return -1;
    }
    set_process_status(status, kind, code);
    return 0;
#endif
}

extern "C" std::int32_t ryo_rt_process_try_wait(std::intptr_t handle, std::uint8_t *exited,
    std::int32_t *kind, std::int32_t *code, std::int32_t *error)
{
    set_process_error(error, 0);
    if (exited != nullptr)
        *exited = 0;
#if defined(_WIN32)
    const auto process = reinterpret_cast<HANDLE>(handle);
    const DWORD wait = process == nullptr ? WAIT_FAILED : WaitForSingleObject(process, 0);
    if (wait == WAIT_TIMEOUT)
        return 0;
    if (wait != WAIT_OBJECT_0) {
        set_process_error(error, static_cast<std::int32_t>(GetLastError()));
        return -1;
    }
    DWORD status = 0;
    if (!GetExitCodeProcess(process, &status)) {
        set_process_error(error, static_cast<std::int32_t>(GetLastError()));
        CloseHandle(process);
        return -1;
    }
    CloseHandle(process);
    if (exited != nullptr)
        *exited = 1;
    set_process_status(static_cast<std::int32_t>(status), kind, code);
    return 0;
#else
    if (handle <= 0) {
        set_process_error(error, EINVAL);
        return -1;
    }
    int status = 0;
    const pid_t result = ::waitpid(static_cast<pid_t>(handle), &status, WNOHANG);
    if (result == 0)
        return 0;
    if (result < 0) {
        set_process_error(error, errno);
        return -1;
    }
    if (exited != nullptr)
        *exited = 1;
    set_process_status(status, kind, code);
    return 0;
#endif
}

extern "C" std::int32_t ryo_rt_process_kill(std::intptr_t handle, std::int32_t *error)
{
    set_process_error(error, 0);
#if defined(_WIN32)
    if (!TerminateProcess(reinterpret_cast<HANDLE>(handle), 1)) {
        set_process_error(error, static_cast<std::int32_t>(GetLastError()));
        return -1;
    }
#else
    if (handle <= 0) {
        set_process_error(error, EINVAL);
        return -1;
    }
    if (::kill(static_cast<pid_t>(handle), SIGKILL) != 0) {
        set_process_error(error, errno);
        return -1;
    }
#endif
    return 0;
}

extern "C" std::int32_t ryo_rt_process_detach(std::intptr_t handle, std::int32_t *error)
{
    set_process_error(error, 0);
#if defined(_WIN32)
    if (!CloseHandle(reinterpret_cast<HANDLE>(handle))) {
        set_process_error(error, static_cast<std::int32_t>(GetLastError()));
        return -1;
    }
    return 0;
#else
    if (handle <= 0) {
        set_process_error(error, EINVAL);
        return -1;
    }
    pthread_t thread;
    if (pthread_create(&thread, nullptr, reap_detached_process,
            reinterpret_cast<void *>(handle)) != 0) {
        set_process_error(error, errno);
        return -1;
    }
    pthread_detach(thread);
    return 0;
#endif
}

extern "C" [[noreturn]] void ryo_rt_process_exit(std::int32_t code) { std::exit(code); }

extern "C" void ryo_rt_trace_enter(RyoRuntimeTraceFrame *frame)
{
    frame->previous = source_trace;
    source_trace = frame;
}

extern "C" void ryo_rt_trace_leave(const RyoRuntimeTraceFrame *frame)
{
    source_trace = frame->previous;
}

extern "C" [[noreturn]] void ryo_rt_abort(void)
{
#if defined(__APPLE__) || defined(__linux__)
    abort_with_diagnostics(nullptr, 0, __builtin_frame_address(0));
#else
    abort_with_diagnostics(nullptr, 0, nullptr);
#endif
}

extern "C" [[noreturn]] void ryo_rt_abort_at(const void *source, std::uint64_t length)
{
#if defined(__APPLE__) || defined(__linux__)
    abort_with_diagnostics(static_cast<const char *>(source), length, __builtin_frame_address(0));
#else
    abort_with_diagnostics(static_cast<const char *>(source), length, nullptr);
#endif
}

extern "C" u128 ryo_rt_f128_add(u128 left, u128 right) { return f128_add(left, right); }

extern "C" u128 ryo_rt_f128_subtract(u128 left, u128 right) { return f128_subtract(left, right); }

extern "C" u128 ryo_rt_f128_multiply(u128 left, u128 right) { return f128_multiply(left, right); }

extern "C" u128 ryo_rt_f128_divide(u128 left, u128 right) { return f128_divide(left, right); }

extern "C" u128 ryo_rt_f128_remainder(u128 left, u128 right) { return f128_remainder(left, right); }

extern "C" int ryo_rt_f128_compare(u128 left, u128 right) { return f128_compare(left, right); }

extern "C" u128 ryo_rt_f128_from_i64(std::int64_t value)
{
    const auto bits = static_cast<std::uint64_t>(value);
    const auto magnitude = value < 0 ? std::uint64_t { 0 } - bits : bits;
    return f128_from_integer(magnitude, value < 0);
}

extern "C" u128 ryo_rt_f128_from_u64(std::uint64_t value)
{
    return f128_from_integer(value, false);
}

extern "C" u128 ryo_rt_f128_from_f32(float value)
{
    return float_to_f128(decode_float_input(value));
}

extern "C" u128 ryo_rt_f128_from_f64(double value)
{
    return float_to_f128(decode_double_input(value));
}

extern "C" float ryo_rt_f128_to_f32(u128 value) { return f128_to_float(value); }

extern "C" double ryo_rt_f128_to_f64(u128 value) { return f128_to_double(value); }

extern "C" std::uint64_t ryo_rt_f128_to_integer(
    u128 value, std::uint32_t width, std::uint8_t is_signed)
{
    const auto result = f128_to_integer(value, width, is_signed != 0);
    if (!result)
        ryo_rt_abort();
    return *result;
}

extern "C" std::uint64_t ryo_rt_format_f32(float value, char *output, std::uint64_t capacity)
{
    return format_binary(std::bit_cast<std::uint32_t>(value), 24, 8, 127, 9, output, capacity);
}

extern "C" std::uint64_t ryo_rt_format_f64(double value, char *output, std::uint64_t capacity)
{
    return format_binary(std::bit_cast<std::uint64_t>(value), 53, 11, 1023, 17, output, capacity);
}

extern "C" std::uint64_t ryo_rt_format_f128(u128 value, char *output, std::uint64_t capacity)
{
    return format_binary(value, f128_precision, 15, f128_bias, 36, output, capacity);
}

extern "C" std::int64_t ryo_rt_unix_nanos()
{
#if defined(_WIN32)
    FILETIME time { };
    GetSystemTimeAsFileTime(&time);
    const auto ticks = (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    const auto value = ryo::runtime::filetime_unix_nanos(ticks);
#else
    timespec time { };
    if (clock_gettime(CLOCK_REALTIME, &time) != 0)
        std::abort();
    const auto value = ryo::runtime::unix_nanos(time.tv_sec, time.tv_nsec);
#endif
    if (!value)
        std::abort();
    return *value;
}

extern "C" std::uint64_t ryo_rt_monotonic_nanos()
{
#if defined(_WIN32)
    LARGE_INTEGER counter { };
    LARGE_INTEGER frequency { };
    if (!QueryPerformanceCounter(&counter) || !QueryPerformanceFrequency(&frequency)
        || counter.QuadPart < 0 || frequency.QuadPart <= 0)
        std::abort();
    const auto nanos
        = static_cast<u128>(counter.QuadPart) * 1000000000 / static_cast<u128>(frequency.QuadPart);
    if (nanos > std::numeric_limits<std::uint64_t>::max())
        std::abort();
    return static_cast<std::uint64_t>(nanos);
#else
    timespec time { };
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0 || time.tv_sec < 0)
        std::abort();
    const auto value = ryo::runtime::monotonic_nanos(
        static_cast<std::uint64_t>(time.tv_sec), static_cast<std::uint64_t>(time.tv_nsec));
    if (!value)
        std::abort();
    return *value;
#endif
}

extern "C" void ryo_rt_sleep_nanos(std::uint64_t nanos)
{
#if defined(_WIN32)
    constexpr std::uint64_t nanos_per_millisecond = 1000000;
    constexpr auto maximum_milliseconds = std::numeric_limits<DWORD>::max();
    while (nanos != 0) {
        auto milliseconds = nanos / nanos_per_millisecond;
        if (nanos % nanos_per_millisecond != 0)
            ++milliseconds;
        if (milliseconds > maximum_milliseconds)
            milliseconds = maximum_milliseconds;
        ::Sleep(static_cast<DWORD>(milliseconds));
        const auto slept = milliseconds * nanos_per_millisecond;
        if (slept >= nanos)
            return;
        nanos -= slept;
    }
#else
    constexpr std::uint64_t nanos_per_second = 1000000000;
    const auto time_t_maximum = static_cast<std::uint64_t>(std::numeric_limits<time_t>::max());
    const auto maximum_seconds
        = time_t_maximum < std::numeric_limits<std::uint64_t>::max() / nanos_per_second
        ? time_t_maximum
        : std::numeric_limits<std::uint64_t>::max() / nanos_per_second;
    while (nanos != 0) {
        auto seconds = nanos / nanos_per_second;
        if (seconds > maximum_seconds)
            seconds = maximum_seconds;
        auto chunk = seconds * nanos_per_second;
        if (seconds < maximum_seconds)
            chunk += nanos % nanos_per_second;
        timespec request { static_cast<time_t>(seconds),
            static_cast<long>(chunk % nanos_per_second) };
        while (::nanosleep(&request, &request) != 0) {
            if (errno != EINTR)
                std::abort();
        }
        nanos -= chunk;
    }
#endif
}

extern "C" void ryo_rt_error_trace_start(const void *bytes, std::uint64_t length)
{
    auto *snapshot = push_error_trace(bytes, length);
#if defined(__APPLE__) || defined(__linux__)
    StackTrace trace {
        .snapshot = *snapshot, .boundary = __builtin_frame_address(0), .include_boundary = false
    };
    _Unwind_Backtrace(visit_stack_frame, &trace);
    if (trace.pending)
        capture_stack_frame(trace, true);
#else
    for (auto *frame = source_trace; frame != nullptr; frame = frame->previous)
        if (frame->location != nullptr)
            capture_trace_frame(*snapshot, { frame->location, 0 });
#endif
}

extern "C" void ryo_rt_error_trace_write_stderr(void)
{
    if (error_trace != nullptr)
        write_diagnostic_trace(*error_trace);
    ryo_rt_error_trace_clear();
}

extern "C" void ryo_rt_error_trace_clear(void) { pop_error_trace(); }

extern "C" std::intptr_t ryo_rt_open(const char *path, std::uint32_t mode, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
    if (path == nullptr) {
#if defined(_WIN32)
        if (error != nullptr)
            *error = static_cast<std::int32_t>(ERROR_INVALID_PARAMETER);
#else
        if (error != nullptr)
            *error = EINVAL;
#endif
        return -1;
    }
#if defined(_WIN32)
    DWORD access = 0;
    DWORD creation = OPEN_EXISTING;
    switch (mode) {
    case 0:
        access = GENERIC_READ;
        break;
    case 1:
        access = GENERIC_WRITE;
        creation = CREATE_ALWAYS;
        break;
    case 2:
        access = FILE_APPEND_DATA;
        creation = OPEN_ALWAYS;
        break;
    case 3:
        access = GENERIC_READ | GENERIC_WRITE;
        creation = CREATE_ALWAYS;
        break;
    case 4:
        access = GENERIC_READ | FILE_APPEND_DATA;
        creation = OPEN_ALWAYS;
        break;
    default:
        if (error != nullptr)
            *error = static_cast<std::int32_t>(ERROR_INVALID_PARAMETER);
        return -1;
    }
    std::array<wchar_t, 32768> wide_path { };
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide_path.data(),
            static_cast<int>(wide_path.size()))
        == 0) {
        if (error != nullptr)
            *error = static_cast<std::int32_t>(GetLastError());
        return -1;
    }
    const auto handle = CreateFileW(wide_path.data(), access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, creation,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        if (error != nullptr)
            *error = static_cast<std::int32_t>(GetLastError());
        return -1;
    }
    return reinterpret_cast<std::intptr_t>(handle);
#else
    int flags = 0;
    switch (mode) {
    case 0:
        flags = O_RDONLY;
        break;
    case 1:
        flags = O_WRONLY | O_CREAT | O_TRUNC;
        break;
    case 2:
        flags = O_WRONLY | O_CREAT | O_APPEND;
        break;
    case 3:
        flags = O_RDWR | O_CREAT | O_TRUNC;
        break;
    case 4:
        flags = O_RDWR | O_CREAT | O_APPEND;
        break;
    default:
        if (error != nullptr)
            *error = EINVAL;
        return -1;
    }
#    if defined(O_CLOEXEC)
    flags |= O_CLOEXEC;
#    endif
    auto handle = ::open(path, flags, 0666);
    while (handle < 0 && errno == EINTR)
        handle = ::open(path, flags, 0666);
    if (handle < 0) {
        if (error != nullptr)
            *error = errno;
        return -1;
    }
    if (handle <= 2) {
        auto promoted = ::fcntl(handle, F_DUPFD_CLOEXEC, 3);
        while (promoted < 0 && errno == EINTR)
            promoted = ::fcntl(handle, F_DUPFD_CLOEXEC, 3);
        const auto open_error = errno;
        static_cast<void>(::close(handle));
        if (promoted < 0) {
            if (error != nullptr)
                *error = open_error;
            return -1;
        }
        return promoted;
    }
    return handle;
#endif
}

extern "C" std::int64_t ryo_rt_read(
    std::intptr_t handle, void *buffer, std::uint64_t length, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
    if (length == 0)
        return 0;
#if defined(_WIN32)
    HANDLE native = nullptr;
    switch (handle) {
    case 0:
        native = GetStdHandle(STD_INPUT_HANDLE);
        break;
    case 1:
        native = GetStdHandle(STD_OUTPUT_HANDLE);
        break;
    case 2:
        native = GetStdHandle(STD_ERROR_HANDLE);
        break;
    default:
        native = reinterpret_cast<HANDLE>(handle);
        break;
    }
    DWORD count = 0;
    const auto requested
        = static_cast<DWORD>(std::min<std::uint64_t>(length, std::numeric_limits<DWORD>::max()));
    if (!ReadFile(native, buffer, requested, &count, nullptr)) {
        if (error != nullptr)
            *error = static_cast<std::int32_t>(GetLastError());
        return -1;
    }
    return static_cast<std::int64_t>(count);
#else
    const auto requested = static_cast<std::size_t>(std::min<std::uint64_t>(
        length, static_cast<std::uint64_t>(std::numeric_limits<ssize_t>::max())));
    auto count = ::read(static_cast<int>(handle), buffer, requested);
    while (count < 0 && errno == EINTR)
        count = ::read(static_cast<int>(handle), buffer, requested);
    if (count < 0 && error != nullptr)
        *error = errno;
    return static_cast<std::int64_t>(count);
#endif
}

extern "C" std::int64_t ryo_rt_write(
    std::intptr_t handle, const void *buffer, std::uint64_t length, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
    if (length == 0)
        return 0;
#if defined(_WIN32)
    HANDLE native = nullptr;
    switch (handle) {
    case 0:
        native = GetStdHandle(STD_INPUT_HANDLE);
        break;
    case 1:
        native = GetStdHandle(STD_OUTPUT_HANDLE);
        break;
    case 2:
        native = GetStdHandle(STD_ERROR_HANDLE);
        break;
    default:
        native = reinterpret_cast<HANDLE>(handle);
        break;
    }
    DWORD count = 0;
    const auto requested
        = static_cast<DWORD>(std::min<std::uint64_t>(length, std::numeric_limits<DWORD>::max()));
    if (!WriteFile(native, buffer, requested, &count, nullptr)) {
        if (error != nullptr)
            *error = static_cast<std::int32_t>(GetLastError());
        return -1;
    }
    return static_cast<std::int64_t>(count);
#else
    const auto requested = static_cast<std::size_t>(std::min<std::uint64_t>(
        length, static_cast<std::uint64_t>(std::numeric_limits<ssize_t>::max())));
    auto count = ::write(static_cast<int>(handle), buffer, requested);
    while (count < 0 && errno == EINTR)
        count = ::write(static_cast<int>(handle), buffer, requested);
    if (count < 0 && error != nullptr)
        *error = errno;
    return static_cast<std::int64_t>(count);
#endif
}

extern "C" std::int32_t ryo_rt_close(std::intptr_t handle, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
#if defined(_WIN32)
    if (handle >= 0 && handle <= 2) {
        if (error != nullptr)
            *error = static_cast<std::int32_t>(ERROR_INVALID_HANDLE);
        return -1;
    }
    if (!CloseHandle(reinterpret_cast<HANDLE>(handle))) {
        if (error != nullptr)
            *error = static_cast<std::int32_t>(GetLastError());
        return -1;
    }
#else
    if (::close(static_cast<int>(handle)) != 0) {
        if (error != nullptr)
            *error = errno;
        return -1;
    }
#endif
    return 0;
}

extern "C" std::int32_t ryo_rt_flush(std::intptr_t handle, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
    if (handle >= 0 && handle <= 2)
        return 0;
#if defined(_WIN32)
    HANDLE native = handle <= 2 ? GetStdHandle(handle == 0 ? STD_INPUT_HANDLE
                                          : handle == 1    ? STD_OUTPUT_HANDLE
                                                           : STD_ERROR_HANDLE)
                                : reinterpret_cast<HANDLE>(handle);
    if (!FlushFileBuffers(native)) {
        if (error != nullptr)
            *error = static_cast<std::int32_t>(GetLastError());
        return -1;
    }
#else
    if (::fsync(static_cast<int>(handle)) != 0) {
        if (error != nullptr)
            *error = errno;
        return -1;
    }
#endif
    return 0;
}

extern "C" std::intptr_t ryo_rt_dir_open(const char *path, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
    if (path == nullptr) {
#if defined(_WIN32)
        if (error != nullptr)
            *error = ERROR_INVALID_PARAMETER;
#else
        if (error != nullptr)
            *error = EINVAL;
#endif
        return -1;
    }
    auto *result = static_cast<RyoRuntimeDirectory *>(
        ryo_rt_alloc(sizeof(RyoRuntimeDirectory), alignof(RyoRuntimeDirectory)));
    ::new (static_cast<void *>(result)) RyoRuntimeDirectory { };
#if defined(_WIN32)
    result->handle = INVALID_HANDLE_VALUE;
    result->first = true;
    std::size_t length = std::strlen(path);
    if (length > std::numeric_limits<std::size_t>::max() - 3) {
        destroy_directory(result);
        if (error != nullptr)
            *error = ERROR_BUFFER_OVERFLOW;
        return -1;
    }
    result->pattern = static_cast<char *>(ryo_rt_alloc(length + 3, alignof(char)));
    std::memcpy(result->pattern, path, length);
    if (length != 0 && result->pattern[length - 1] != '\\' && result->pattern[length - 1] != '/')
        result->pattern[length++] = '\\';
    result->pattern[length++] = '*';
    result->pattern[length] = '\0';
    result->handle = FindFirstFileA(result->pattern, &result->data);
    if (result->handle == INVALID_HANDLE_VALUE) {
        if (error != nullptr)
            *error = static_cast<std::int32_t>(GetLastError());
        destroy_directory(result);
        return -1;
    }
#else
    result->directory = ::opendir(path);
    if (result->directory == nullptr) {
        if (error != nullptr)
            *error = errno;
        destroy_directory(result);
        return -1;
    }
#endif
    return reinterpret_cast<std::intptr_t>(result);
}

extern "C" std::int32_t ryo_rt_dir_next(std::intptr_t handle, char *name, std::uint64_t capacity,
    std::uint8_t *kind, std::uint64_t *length, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
    if (length != nullptr)
        *length = 0;
    if (kind != nullptr)
        *kind = 0;
    auto *directory = reinterpret_cast<RyoRuntimeDirectory *>(handle);
    if (directory == nullptr || name == nullptr || capacity == 0) {
#if defined(_WIN32)
        if (error != nullptr)
            *error = ERROR_INVALID_PARAMETER;
#else
        if (error != nullptr)
            *error = EINVAL;
#endif
        return -1;
    }
#if defined(_WIN32)
    for (;;) {
        if (!directory->first) {
            if (!FindNextFileA(directory->handle, &directory->data)) {
                if (GetLastError() == ERROR_NO_MORE_FILES)
                    return 0;
                if (error != nullptr)
                    *error = static_cast<std::int32_t>(GetLastError());
                return -1;
            }
        }
        directory->first = false;
        const char *entry = directory->data.cFileName;
        if (std::strcmp(entry, ".") == 0 || std::strcmp(entry, "..") == 0)
            continue;
        const auto entry_length = std::strlen(entry);
        if (entry_length >= capacity) {
            if (error != nullptr)
                *error = ERROR_INSUFFICIENT_BUFFER;
            return -1;
        }
        std::memcpy(name, entry, entry_length + 1);
        if (length != nullptr)
            *length = entry_length;
        if (kind != nullptr)
            *kind = (directory->data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? 1 : 2;
        return 1;
    }
#else
    for (;;) {
        errno = 0;
        auto *entry = ::readdir(directory->directory);
        if (entry == nullptr) {
            if (errno != 0 && error != nullptr)
                *error = errno;
            return errno == 0 ? 0 : -1;
        }
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
            continue;
        const auto entry_length = std::strlen(entry->d_name);
        if (entry_length >= capacity) {
            if (error != nullptr)
                *error = ERANGE;
            return -1;
        }
        std::memcpy(name, entry->d_name, entry_length + 1);
        if (length != nullptr)
            *length = entry_length;
        if (kind != nullptr)
            *kind = entry->d_type == DT_DIR ? 1 : entry->d_type == DT_REG ? 2 : 3;
        return 1;
    }
#endif
}

extern "C" std::int32_t ryo_rt_dir_close(std::intptr_t handle, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
    auto *directory = reinterpret_cast<RyoRuntimeDirectory *>(handle);
    if (directory == nullptr)
        return 0;
#if defined(_WIN32)
    if (directory->handle != INVALID_HANDLE_VALUE && !FindClose(directory->handle)) {
        if (error != nullptr)
            *error = static_cast<std::int32_t>(GetLastError());
        destroy_directory(directory);
        return -1;
    }
#else
    if (directory->directory != nullptr && ::closedir(directory->directory) != 0) {
        if (error != nullptr)
            *error = errno;
        destroy_directory(directory);
        return -1;
    }
#endif
    destroy_directory(directory);
    return 0;
}

extern "C" std::int32_t ryo_rt_path_kind(const char *path, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
    if (path == nullptr) {
#if defined(_WIN32)
        if (error != nullptr)
            *error = ERROR_INVALID_PARAMETER;
#else
        if (error != nullptr)
            *error = EINVAL;
#endif
        return -1;
    }
#if defined(_WIN32)
    const auto attributes = GetFileAttributesA(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        if (error != nullptr)
            *error = static_cast<std::int32_t>(GetLastError());
        return 0;
    }
    return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? 2 : 1;
#else
    struct stat info { };
    if (::stat(path, &info) != 0) {
        if (errno == ENOENT || errno == ENOTDIR)
            return 0;
        if (error != nullptr)
            *error = errno;
        return -1;
    }
    if (S_ISDIR(info.st_mode))
        return 2;
    if (S_ISREG(info.st_mode))
        return 1;
    return 3;
#endif
}

extern "C" std::int32_t ryo_rt_mkdir(const char *path, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
#if defined(_WIN32)
    const auto result = CreateDirectoryA(path, nullptr);
    if (!result && error != nullptr)
        *error = static_cast<std::int32_t>(GetLastError());
#else
    const auto result = ::mkdir(path, 0777);
    if (result != 0 && error != nullptr)
        *error = errno;
    return result == 0 ? 0 : -1;
#endif
#if defined(_WIN32)
    return result ? 0 : -1;
#endif
}

extern "C" std::int32_t ryo_rt_remove(const char *path, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
#if defined(_WIN32)
    const auto attributes = GetFileAttributesA(path);
    const auto result
        = (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        ? RemoveDirectoryA(path)
        : DeleteFileA(path);
    if (!result && error != nullptr)
        *error = static_cast<std::int32_t>(GetLastError());
#else
    const auto result = std::remove(path);
    if (result != 0 && error != nullptr)
        *error = errno;
#endif
    return result == 0 ? 0 : -1;
}

extern "C" std::int32_t ryo_rt_rename(const char *from, const char *to, std::int32_t *error)
{
    if (error != nullptr)
        *error = 0;
#if defined(_WIN32)
    const auto result = MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING);
    if (!result && error != nullptr)
        *error = static_cast<std::int32_t>(GetLastError());
#else
    const auto result = std::rename(from, to);
    if (result != 0 && error != nullptr)
        *error = errno;
#endif
    return result == 0 ? 0 : -1;
}
