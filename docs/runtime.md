# Ryo Runtime

The Ryo runtime is the small platform-dependent support library linked into
executables produced by the compiler. It provides process termination,
allocation, release, and standard-output primitives. It does not implement
source-level type checking, value semantics, or automatic cleanup.

## ABI

The runtime exports the following C ABI symbols:

```text
ryo_alloc(byte_count: u64, alignment: u64) -> ptr
ryo_release(pointer: ptr) -> ()
ryo_panic_abort() -> Never
ryo_write_stdout(bytes: ptr, length: u64) -> bool
```

`u64` is an unsigned 64-bit integer. `ptr` is a target native pointer. `Never`
indicates a function that does not return. These symbols are compiler-runtime
interfaces with a version-specific ABI. Source and standard-library code may
refer to native symbols through matching `extern func` declarations, as defined
in [External Functions](external-functions.md). The compiler also emits calls
to these symbols for the corresponding checked language operations. A source
declaration must match the native signature; it does not change the runtime
contract or make it stable across compiler versions.

The standard library HeapAlloc handler uses private external declarations for
allocation and release. Its `usize` operands have the runtime's 64-bit width
on the supported targets. Handler dispatch remains an ordinary Alloc effect
operation; only the selected handler implementation makes the native call.

## Allocation

`ryo_alloc` requires a positive `byte_count` and a nonzero power-of-two
`alignment`. On success it returns the base address of a live region containing
at least `byte_count` bytes and satisfying the requested alignment. The runtime
may provide a larger alignment than requested when required by the platform.

An invalid size or alignment, a request that exceeds the target's representable
allocation size, or an allocation failure terminates the process without
returning. The runtime does not return a null pointer for a failed request.
The compiler is responsible for applying the language-level allocation
contract before reaching this ABI.

`ryo_release` requires the original base address returned by `ryo_alloc` for
the same runtime allocator. Passing a null, foreign, non-base, or already
released pointer violates the runtime ABI. The runtime does not receive a
source-level type, element count, alignment, or allocation token. Releasing
bytes does not inspect or transform language values stored there.

The runtime does not release leaked regions automatically.

## Termination

`ryo_panic_abort` terminates the process immediately and never returns. It does
not run language-level cleanup, invoke user code, or flush language buffers.
The runtime uses the platform abort mechanism for this operation.

Stack exhaustion, invalid memory access, and operating-system termination are
handled by the target platform unless the compiler-generated program reaches
`ryo_panic_abort` first.

## Standard Output

`ryo_write_stdout` makes one write attempt to standard output for the supplied
byte sequence. When `length == 0`, it returns `true` without accessing `bytes`.
For a nonzero length, `bytes` must point to at least `length` readable bytes.

The runtime caps one platform write attempt at the largest count accepted by
the target output API. It returns `true` only when the complete requested
length is written by that attempt. It returns `false` for an interrupted,
partial, or failed write. Bytes written before a partial or failed write remain
observable. The function does not retry and does not append a terminator.

## Build And Link

The compiler compiles the target-specific `ryo_runtime.cpp` with the selected
target triple and optimization level, then links the resulting object with the
Ryo object file. `ryo compile` emits the Ryo object or LLVM IR without compiling
or linking the runtime. Executable builds require a Clang driver and the target
SDK, headers, libraries, and linker.

The installed runtime source is located at:

```text
<prefix>/share/runtime/ryo_runtime.cpp
```

The compiler expects this path relative to its installed executable at
`../share/runtime/ryo_runtime.cpp`. Runtime symbols and behavior are
target-specific implementation details behind the ABI above.

The compiler writes the runtime object, Ryo object, and default executable
under `target/<triple>/O<level>/` in the current directory. `--sysroot=<path>`
passes a target system root to Clang for runtime compilation and executable
linking. Cross-target executable builds require a Clang driver, headers,
libraries, and linker that support the selected target; a missing target
toolchain produces a compilation or linker diagnostic.
