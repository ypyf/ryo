# Ryo Runtime

The Ryo runtime is the small platform-dependent support library linked into
executables produced by the compiler. It provides process termination,
allocation, release, byte-memory operations, wall-clock time, floating-point
formatting, and stream I/O primitives. It does not implement source-level
type checking, value semantics, or language-level automatic cleanup.

## ABI

Floating-point arithmetic may additionally require target-specific compiler
support helpers, particularly for binary128. Their implementation and linkage
must satisfy [Floating-Point Types](floating-point.md#target-support-and-native-calls).
They are not source effect operations or new public `ryo_*` APIs. This design
does not assume that the host C++ library supplies binary128 support.

The runtime exports the following C ABI symbols:

```text
ryo_rt_alloc(byte_count: u64, alignment: u64) -> ptr
ryo_rt_release(pointer: ptr) -> ()
ryo_rt_memmove(destination: ptr, source: ptr, byte_count: u64) -> ()
ryo_rt_memcpy(destination: ptr, source: ptr, byte_count: u64) -> ()
ryo_rt_memset_zero(destination: ptr, byte_count: u64) -> ()
ryo_rt_process_init(argc: i32, argv: ptr) -> ()
ryo_rt_process_args(count: ptr) -> ptr
ryo_rt_process_spawn(program: ptr, arguments: ptr, count: u64,
                     environment: ptr, environment_count: u64,
                     working_directory: ptr, stdin_mode: u32,
                     stdout_mode: u32, stderr_mode: u32,
                     handle: ptr, stdin_handle: ptr, stdout_handle: ptr,
                     stderr_handle: ptr, error_code: ptr) -> i32
ryo_rt_process_wait(handle: isize, kind: ptr, code: ptr, error_code: ptr) -> i32
ryo_rt_process_try_wait(handle: isize, exited: ptr, kind: ptr, code: ptr, error_code: ptr) -> i32
ryo_rt_process_kill(handle: isize, error_code: ptr) -> i32
ryo_rt_process_detach(handle: isize, error_code: ptr) -> i32
ryo_rt_process_exit(code: i32) -> Never
ryo_rt_abort() -> Never
ryo_rt_abort_at(source: ptr, length: u64) -> Never
ryo_rt_trace_enter(frame: ptr) -> ()
ryo_rt_trace_leave(frame: ptr) -> ()
ryo_rt_open(path: ptr, mode: u32, error_code: ptr) -> isize
ryo_rt_read(handle: isize, buffer: ptr, length: u64, error_code: ptr) -> i64
ryo_rt_write(handle: isize, buffer: ptr, length: u64, error_code: ptr) -> i64
ryo_rt_close(handle: isize, error_code: ptr) -> i32
ryo_rt_flush(handle: isize, error_code: ptr) -> i32
ryo_rt_dir_open(path: ptr, error_code: ptr) -> isize
ryo_rt_dir_next(handle: isize, name: ptr, capacity: u64, kind: ptr, length: ptr, error_code: ptr) -> i32
ryo_rt_dir_close(handle: isize, error_code: ptr) -> i32
ryo_rt_path_kind(path: ptr, error_code: ptr) -> i32
ryo_rt_mkdir(path: ptr, error_code: ptr) -> i32
ryo_rt_remove(path: ptr, error_code: ptr) -> i32
ryo_rt_rename(source: ptr, destination: ptr, error_code: ptr) -> i32
ryo_rt_error_trace_start(bytes: ptr, length: u64) -> ()
ryo_rt_error_trace_write_stderr() -> ()
ryo_rt_error_trace_clear() -> ()
ryo_rt_unix_nanos() -> i64
ryo_rt_monotonic_nanos() -> u64
ryo_rt_sleep_nanos(nanos: u64) -> ()
ryo_rt_format_f32(value: f32, output: ptr, capacity: u64) -> u64
ryo_rt_format_f64(value: f64, output: ptr, capacity: u64) -> u64
ryo_rt_format_f128(bits: u128, output: ptr, capacity: u64) -> u64
```

`u64` and `i64` are unsigned and signed 64-bit integers. `isize` is a signed
pointer-width integer and `ptr` is a target native pointer. `Never` indicates
a function that does not return. These symbols are compiler-runtime
interfaces with a version-specific ABI. Source and standard-library code may
refer to native symbols through matching `extern "C" func` declarations, as defined
in [External Functions](external-functions.md). The compiler also emits calls
to these symbols for the corresponding checked language operations. A source
declaration must match the native signature; it does not change the runtime
contract or make it stable across compiler versions.

Internal Ryo functions that can propagate an error may use a private tagged
result ABI. The tag distinguishes normal completion from an error payload.
This representation is part of the compiler's internal calling convention,
not a runtime allocation or a source-visible function type. Native C exports
keep their declared C return ABI and must handle source errors before they
cross the boundary. If an error reaches a C wrapper without a native error
channel, the wrapper follows the runtime abort path.

The source-facing representation of every runtime binding is the same C FFI
representation used for other native declarations. The compiler keeps the
compiler-generated runtime calls in a separate runtime ABI signature table.
That table owns the internal symbol names, generated call signatures, and
target-specific ABI details. Sharing the FFI representation at the source
boundary does not turn the private runtime ABI into a public or stable API.

The `std/runtime` module declares the native functions used by the standard
library. These declarations are grouped in one module so `std/mem`, `std/io`,
and `std/time` share the same source-level ABI declarations. The module is a
low-level binding layer. User code should normally use those higher-level
modules. The C ABI signatures remain toolchain-specific and are not a stable
external API.

The standard library uses `ryo_rt_memmove` for byte movement.
For a zero byte count it returns without accessing either pointer. For a nonzero
count, the source and destination must each designate a valid byte range of that
size. The ranges may overlap; the runtime delegates to the target C runtime's
`memmove` implementation. The source-level [`std/mem.copy`](standard-library.md#stdmem)
operation relies on its documented slice and size preconditions and supplies
the byte count. This helper does not validate either range, allocate, inspect
element types, or retain either pointer.

`ryo_rt_memcpy` has the same byte-range preconditions, with the additional
requirement that the source and destination ranges do not overlap. It also
returns without accessing either pointer when the byte count is zero.

The standard library uses `ryo_rt_memset_zero` to clear byte ranges. For a zero
byte count it returns without accessing the destination. For a nonzero count,
the destination must designate a valid byte
range of that size. The operation sets each byte in the range to zero.

The generated native `main` passes its host `argc` and `argv` to
`ryo_rt_process_init`. `ryo_rt_process_args` returns the host argument pointer
array and writes its element count to `count`. The returned array and its
NUL-terminated strings are borrowed for the lifetime of the process.
`ryo_rt_process_spawn` starts a child process and returns an opaque process
handle. The argument array contains only child arguments because the runtime
supplies `argv[0]` from `program`. `ryo_rt_process_wait` consumes the handle
and writes an exit kind and value. `ryo_rt_process_try_wait` reports whether
the child has exited without blocking. `ryo_rt_process_kill` requests forced
termination. `ryo_rt_process_detach` releases the native handle where the
platform supports safe detachment and returns an error otherwise.
The standard stream mode values are `0` for inherit, `1` for the null device,
and `2` for a pipe. Pipe handle outputs are set to `-1` when the corresponding
mode is not a pipe. Exit kind `0` means a normal exit, `1` means termination by
a signal, and `2` means an unavailable status.

The standard library HeapAlloc handler uses `ryo_rt_alloc` and `ryo_rt_release`.
Its `usize` operands have the runtime's 64-bit width on the supported targets.
Handler dispatch remains an ordinary Alloc effect operation; only the selected
handler implementation makes the native call.

The `ryo_format_f*` functions are private compiler-generated calls used by
`print`; they are not source-level APIs. They write the formatted bytes into
`output` and return their length without appending a terminator. A return value
of zero means the supplied capacity was insufficient. The `f128` argument is
the IEEE binary128 bit pattern passed as an unsigned 128-bit integer. These
helpers implement the format specified in [Print](print.md), do not narrow
binary128, and do not allocate heap memory.

## Allocation

`ryo_rt_alloc` requires a positive `byte_count` and a nonzero power-of-two
`alignment`. On success it returns the base address of a live region containing
at least `byte_count` bytes and satisfying the requested alignment. The runtime
may provide a larger alignment than requested when required by the platform.

An invalid size or alignment, a request that exceeds the target's representable
allocation size, or an allocation failure terminates the process without
returning. The runtime does not return a null pointer for a failed request.
The compiler is responsible for applying the language-level allocation
contract before reaching this ABI.

`ryo_rt_release` requires the original base address returned by `ryo_rt_alloc` for
the same runtime allocator. Passing a null, foreign, non-base, or already
released pointer violates the runtime ABI. The runtime does not receive a
source-level type, element count, alignment, or allocation token. Releasing
bytes does not inspect or transform language values stored there.

The runtime performs no type lookup and maintains no allocation registry.
It does not release leaked regions automatically.

The allocator obtains backing regions directly from the operating system. It
uses `mmap` on Unix targets and `VirtualAlloc` on Windows. Small allocations
are served from per-thread page slabs and returned blocks are reused by the
same runtime thread. Larger allocations are page-rounded mappings released by
`ryo_rt_release`; the C library heap is not used for language allocations.

## Termination

`ryo_rt_abort` terminates the process immediately and never returns. It does
not run language-level cleanup, invoke user code, or flush language buffers.
The runtime uses the platform abort mechanism for this operation.

Stack exhaustion, invalid memory access, and operating-system termination are
handled by the target platform unless the compiler-generated program reaches
`ryo_rt_abort` first.

## Stream I/O

`ryo_rt_read`, `ryo_rt_write`, and `ryo_rt_close` use an `isize` handle. Handles
`0`, `1`, and `2` identify standard input, standard output, and standard error.
Other handles are the opaque values returned by `ryo_rt_open`. The Windows
implementation maps the three standard handles to the corresponding operating
system handles. Unix implementations pass other handles to the C library as
file descriptors.

`ryo_rt_flush` requests the platform flush operation for a handle. Directory
handles are opaque values returned by `ryo_rt_dir_open`; `ryo_rt_dir_next`
returns one UTF-8 entry name and a kind value of 1 for directories, 2 for
regular files, and 3 for other entries. A zero return indicates end of
directory. `ryo_rt_path_kind` returns 0 for a missing path, 1 for a regular
file, 2 for a directory, and 3 for another existing kind.

`ryo_rt_write` returns the number of bytes accepted, or `-1` on failure. If
`error_code` is non-null, the runtime initializes it to zero and stores the
platform error when the call fails. A zero `length` returns zero without
accessing `buffer`. For a nonzero length, `buffer` must designate the bytes
needed by the requested write. The runtime limits one platform call to the
largest count accepted by that platform and returns the count from that call.
Unix retries a call interrupted by `EINTR`; it does not retry a short write.
Windows performs one `WriteFile` call and also does not retry a short write.
Bytes accepted before a short or failed write remain observable, and the
runtime does not append a terminator.

The source-level `std/io` handlers check the negative return value and convert
the platform error to `IoError.OsError`. Their `write_all` helpers repeat
short writes and raise `IoError.WriteZero` when a write makes no progress.
Compiler-generated `print` buffering stops adding output after a short or
failed buffer flush. The source-level `print` operation has no error result,
so a write failure is not propagated to its caller. Compiler-generated test
reports, unhandled-error reports, panic text, and error trace lines are also
best-effort outputs and ignore their write result while reporting the original
failure.

## Error trace ABI

`ryo_rt_error_trace_start` records the error's immutable source origin and
captures the active call stack before unwinding. The compiler emits it at the
raising operation, including in profiles without debug information.
Propagation through tagged results does not append frames or change the origin.
`ryo_rt_error_trace_write_stderr` prints the saved origin and stack using the
shared [failure report layout](panic-and-diagnostics.md#3-failure-report-layout),
then clears that error's record. `ryo_rt_error_trace_clear` discards a handled
error when a source catch is entered. The generated entry catch prints the
record before clearing it. These are private compiler-runtime operations.

Error snapshots are per thread. Each snapshot stores an origin byte span and up
to 64 compact stack entries. Source entries reference compiler-owned immutable
location descriptors. Both descriptors and their text have static lifetime,
so capture does not copy source strings or retain pointers into returned stack
frames. Source text is not truncated. Native entries store only the captured
instruction address. Recursive frames are preserved even when their source
locations are equal.

Two thread-local snapshot slots cover the first pending error and one nested
error without allocation. Deeper nesting uses slots in page-sized mappings
obtained through the existing runtime OS allocation helpers. A mapping holds
as many complete snapshots as fit after its aligned header. Pending snapshots
form a stack, leaving outer snapshots in place. Clearing an inner error restores
the outer snapshot by switching a pointer, without copying either snapshot.
An empty overflow mapping is immediately released. There is no fixed nesting
limit beyond available memory. Mapping failure follows the runtime's fatal
allocation-failure behavior. This storage uses neither `malloc` nor `free` and
adds no C++ library linkage. A fatal panic can reuse the first thread-local
slot because it cannot return to a pending error.

Active source frames use a separate private record.
`ryo_rt_trace_enter` links a stack-allocated `RyoRuntimeTraceFrame` for the
current generated function and `ryo_rt_trace_leave` unlinks it before return.
The record contains the previous record, an optional immutable
`RyoRuntimeSourceLocation`, and the native frame address. A null location marks
compiler-generated glue and suppresses that frame, including the synthetic
call into `main` at its declaration span. Actual source calls are retained.

On macOS and Linux both error snapshots and panic reports walk native unwind
tables. Reporting resolves stored native addresses with `dladdr` for frames
without Ryo source metadata. The compiler
enables unwind tables for runtime objects. Native unwinding skips the trace
capture helpers. Panic traces retain the terminating `ryo_rt_abort` or
`ryo_rt_abort_at` entry. Error traces exclude `ryo_rt_error_trace_start`, which
is diagnostic instrumentation rather than an error operation. At most 64
caller activations are visited, subject to the snapshot entry limit above.
Targets without native unwind support retain available Ryo source records and
omit unresolved native frames.

Code without retained debug information does not register source frames.
Static source origins remain available independently of `debug` and `strip`.
`ryo_rt_abort_at` receives the panic site's immutable UTF-8 `file:line:column`
bytes and length on the failure path. Both abort entry points write
`Panic: execution aborted`, print the shared trace layout, and invoke the
platform abort mechanism. A native abort without a supplied source origin
prints its available stack directly.

Symbol lookup uses the instruction preceding a return PC so a call at the end
of a function resolves to that function. Native frames show the absolute
instruction address in hexadecimal, padded to the target pointer width.
A resolved symbol is followed by the decimal byte offset from its entry.
Lookup is best effort, with only the instruction address when no symbol is
available. Symbols are resolved at report time, so unloading or replacing a
native library between capture and reporting can affect symbol resolution.
Native frame descriptions use a 512-byte formatting buffer at report time.
Linux links the runtime with `libdl`. Diagnostics use C and platform APIs
without adding C++ library linkage.

## Floating-Point Formatting

The runtime formatter implements the locale-independent shortest round-trip
decimal format defined in [Print](print.md). It handles binary32, binary64,
and binary128 directly. Binary128 formatting does not depend on a host
`long double` or binary128 library type. Its exact decimal conversion uses
fixed-capacity stack storage; it does not allocate memory or depend on a
floating-point `printf` implementation.

## Wall-Clock and Monotonic Time

`ryo_rt_unix_nanos` reads the platform's wall clock and returns nanoseconds
since the Unix epoch:

| Target | Native interface | Conversion |
| --- | --- | --- |
| macOS, Linux | `clock_gettime(CLOCK_REALTIME)` | Unix seconds and nanoseconds. |
| Windows | `GetSystemTimeAsFileTime` | Unsigned 100-nanosecond ticks since 1601-01-01; subtract the 11,644,473,600-second epoch offset. |

The macOS interface is available within the project's macOS 15 deployment
target. Linux requires a libc providing `clock_gettime` without a separate
`librt` dependency, such as glibc 2.17 or later or musl. The Windows interface
is supplied by Kernel32 and requires no high-resolution clock API. Its
100-nanosecond representation does not imply 100-nanosecond clock resolution.
An unavailable native declaration or symbol is a build or link error.

The conversion checks the full signed 64-bit range, including negative timestamps,
before performing arithmetic that could overflow. A failed clock read,
invalid subsecond value, or unrepresentable result terminates the process
immediately, with the same cleanup behavior as `ryo_rt_abort`.

The operation performs no heap allocation and guarantees neither monotonicity
nor nanosecond resolution. The `std/time` implementation of `WallClock.now()`
for `SystemClock` imports this symbol from `std/runtime` and
wraps its result in a `Timestamp`. Extracting nanoseconds from that value makes
no native call.

`ryo_rt_monotonic_nanos` returns a nondecreasing nanosecond count from a
monotonic platform clock. macOS and Linux use `clock_gettime(CLOCK_MONOTONIC)`.
Windows uses `QueryPerformanceCounter` scaled by `QueryPerformanceFrequency`.
The origin is platform-defined and the value is not a Unix timestamp. The
operation performs no heap allocation. Overflow or an unavailable platform
clock terminates execution with the runtime's fatal behavior.

`ryo_rt_sleep_nanos` blocks the current thread for at least the requested
nanoseconds. A zero value returns immediately. Unix targets use `nanosleep` and
retry when interrupted. Windows targets use `Sleep` in bounded millisecond
chunks, rounding a nonzero submillisecond request upward. Large waits are split
into multiple calls. An unexpected platform error terminates execution with
the runtime's fatal behavior. Whether the monotonic clock advances during
system suspend is platform-defined.

The `std/time` implementation of `MonotonicClock.now()` for `SystemClock`
wraps this count in an `Instant`. `Instant` values can be ordered and their
elapsed interval is represented by `Duration`. They must not be used as
calendar timestamps or mixed with `Timestamp` values.

## C++ Dependencies

The runtime is compiled as C++ with exceptions and RTTI disabled and exposes
only C ABI functions. C++ types and inline facilities such as
`std::numeric_limits` and `std::optional` may be used internally; they must not
introduce C++ standard-library linkage, dynamic initialization, implicit heap
allocation, or exception handling. Native dependencies are supplied by the
target C runtime, operating-system libraries, and any target compiler support
libraries required by the numeric implementation. Linking must not require
libc++ or libstdc++.

## Build And Link

### Bundled macOS runtime

macOS toolchain builds produce runtime archives for both AArch64 and x86-64,
with a macOS 15 minimum deployment version. Each runtime is compiled at O2,
independently of the application's optimization level. The installation prefix contains `bin/ryo` and the following archives.

```text
<prefix>/lib/runtime/aarch64-apple-macos/libryo_runtime.a
<prefix>/lib/runtime/x86_64-apple-macos/libryo_runtime.a
```

Runtime archives must come from the same toolchain build as the compiler.
The compiler/runtime ABI is private and may change between releases.
The runtime source remains a development input and is not installed by macOS
builds. Missing bundled archives are installation errors and do not trigger
source compilation.

The default target on macOS uses the host architecture and macOS 15 deployment
version. Unversioned macOS triples also use macOS 15. Versioned macOS triples
select their own deployment version. Bundled-runtime executable builds reject
versions below 15. Object and LLVM IR
emission do not require a runtime archive.

On macOS hosts, pure Ryo executable builds use `/usr/bin/xcrun` to locate the
macOS SDK and invoke Apple's linker directly. The linker resolves system calls
through `libSystem`. Xcode or Command Line Tools and their SDK remain required.
No C compiler is invoked on this path. Custom sysroots, runtime archives, or
native build inputs use the external Clang driver, preserving its C compilation
and linker-argument conventions. This includes configured native include paths,
compiler arguments, library paths, libraries, objects, and frameworks.

### External targets

`--runtime-library=<path>` selects an existing target runtime archive instead
of the bundled archive. Relative paths are resolved from the invocation's
working directory. The caller must supply a runtime matching the selected
target and compiler ABI. The driver does not validate foreign archive contents.
A macOS installation requires this option for executable targets without a
bundled profile. Such builds also require an external Clang driver and matching
headers, libraries, and linker. `--sysroot=<path>` is passed to that driver for
C compilation and linking.

Non-macOS toolchain builds retain the source-based runtime workflow until their
native runtime and linking support is validated. They install
`<prefix>/share/runtime/ryo_runtime.cpp`, which is compiled with the target
Clang driver at the application's optimization level unless an explicit runtime
archive is supplied.

`ryo compile` emits the Ryo object or LLVM IR without compiling or linking the
runtime. Generated application objects and default executables are written under
`target/<triple>/O<level>/` in the current directory. Source-based external builds
also write their runtime object there.

## Closure storage

Ordinary function values carry a code pointer and an environment pointer.
Environments contain captured value snapshots in stack storage. The compiler
checks that closure uses cannot outlive the defining lexical scope. Closure
creation requires no runtime allocation helper or `Alloc` effect. Stack storage
is released when its containing call returns, including effectful calls.
