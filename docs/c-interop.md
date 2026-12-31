# C Interoperability

This document defines the explicit C boundary and its supported subset. Future
work and known differences are recorded in [Implementation Status](implementation-status.md).
External function declarations use the C ABI described in
[External Functions](external-functions.md).
Runtime declarations use the same source-level FFI representation, while
compiler-generated runtime calls are governed by the private signature table
described in [Runtime](runtime.md#abi).

## Declarations and linking

```ryo
import "std/ffi";
extern "C" func length(text: *const ffi.c_char) ffi.c_size_t as "strlen";
extern "C" func printf(format: *const ffi.c_char, ...) ffi.c_int;
```

`extern "C"` declares a concrete, top-level native function. It has no body,
generic parameters, methods, or `uses` clause. The default native symbol is the
unqualified function name; `as "symbol"` overrides it. Names obey ordinary
module visibility. Symbols must be nonempty and contain no NUL byte. Repeated
explicit C declarations must agree on their native signatures; incompatible
declarations and duplicate exports are errors. The compiler cannot check that
a separately compiled C implementation actually matches the declaration.

Compatibility includes the selected C calling convention, fixed and variadic
status, parameter and result types, C record layouts, and required ABI
attributes. The linker cannot validate these source-level contracts against an
independently compiled implementation.

`noreturn` is permitted only when the native implementation never returns.
Normal calls, including fixed arguments of variadic functions, use ordinary
Ryo argument typing and conversion rules.

Executable-producing commands (`build`, `run`, `test`) accept repeatable native
inputs:

| Option | Meaning |
| --- | --- |
| `--c-source=bridge.c` | Compile a C11 source and link its object. |
| `--object=path` | Link an existing object file. |
| `-Ipath` | C header search directory. |
| `-Lpath` | Library search directory. |
| `-lname` | Link a native library. |
| `--framework=Name` | Link an Apple framework through Clang. |

Separated option values are also accepted. Command-line paths are relative to
the command's working directory. Paths in `[native.NAME]` project configuration
are relative to the project root. C compilation uses the Ryo target, sysroot,
optimization level and selected Clang driver. The Driver resolves one target
triple for semantic ABI
selection, LLVM code generation, C compilation and linking. Runtime archives
must match that target. All Clang invocations share that triple and the explicit
`--sysroot`, when set. Bundled runtime selection and the pure Ryo macOS linker
path are defined in [Runtime](runtime.md#build-and-link).
Architecture is selected by the triple; separate CPU/architecture override
options are not currently exposed. The LLVM backend does not consume SDK
headers or a sysroot. When no sysroot is specified, Clang uses its default SDK
lookup. Supply matching headers, libraries and target toolchain; prebuilt
objects and libraries are not ABI-validated by Ryo.
`compile` emits the Ryo object or verified LLVM IR; it does not compile these C
sources or link native inputs. The `[native.NAME]` project tables can declare
`sources`, `objects`, `library_files`, `include_dirs`, `library_dirs`,
`libraries`, `frameworks`, `c_args` and `link_args` directly. `objects` is for
individual object files; `library_files` is for prebuilt static or dynamic
libraries. `c_args` apply to configured C source compilation and `link_args`
apply to the final link command. See
[Modules](modules.md#native-dependencies). There is no automatic dependency
discovery, header import, or static/shared-library packaging.

## C scalar types

`std/ffi` exports aliases, not new nominal scalar types. Thus `ffi.c_int(123)`
is the ordinary Ryo conversion syntax, and `ffi.c_int` is equivalent to `i32`.
Current 64-bit target mappings are:

| Ryo alias | Representation |
| --- | --- |
| `ffi.c_char` | `u8` on AArch64 Linux; `i8` on other supported profiles |
| `ffi.c_schar`, `ffi.c_uchar` | `i8`, `u8` |
| `ffi.c_short`, `ffi.c_ushort` | `i16`, `u16` |
| `ffi.c_int`, `ffi.c_uint` | `i32`, `u32` |
| `ffi.c_long`, `ffi.c_ulong` | `i32`, `u32` on Windows; `i64`, `u64` elsewhere |
| `ffi.c_longlong`, `ffi.c_ulonglong` | `i64`, `u64` |
| `ffi.c_float`, `ffi.c_double`, `ffi.c_bool` | `f32`, `f64`, `bool` (C `_Bool`) |
| `ffi.c_size_t`, `ffi.c_uintptr_t` | `usize` |
| `ffi.c_ptrdiff_t`, `ffi.c_intptr_t` | `isize` |
| `ffi.c_void` | Alias of `void`; use `*ffi.c_void` or `*const ffi.c_void` |

The compiler selects these profiles from the target; it does not query compiler
flags or infer arbitrary C implementations.

`ffi.c_bool` has an explicit C-boundary lowering. Its storage has size and
alignment of one byte, with
only `0` and `1` valid, while its scalar LLVM call value is `i1`. C imports and
exports use target-specific attributes for both parameters and results:
`zeroext` on x86-64 and Darwin AArch64, no extension attribute on AAPCS64
(AArch64 Linux). These rules also apply to indirect calls and callbacks;
ordinary Ryo bool calls keep the internal Ryo calling convention.
C record layout uses the one-byte storage representation, and aggregate ABI
classification includes that byte in the record's normal C padding. The FFI
suite tests C-to-Ryo and Ryo-to-C bool calls, bool-containing records, and
reported C/Ryo sizes and alignments on each executable test target.

Padding bytes are part of the C representation but are not Ryo language values;
equality, hashing, and validity checks must not inspect arbitrary padding.

The C compiler configuration must preserve the ABI profile selected by Ryo.
ABI-affecting compiler options that alter scalar representations, alignment,
record layout or calling conventions are unsupported unless the corresponding
Ryo ABI profile explicitly accounts for them. This includes unsigned-char
overrides and structure packing. C integer rank is not retained
as a separate type identity. C enum values should be exposed through an integer
shim when their underlying representation is not known. An ordinary optimized
Ryo enum is never implicitly treated as a C enum.

## Records, pointers and strings

```ryo
type Color extern "C" struct { r: ffi.c_uchar, g: ffi.c_uchar, b: ffi.c_uchar, a: ffi.c_uchar }
type Image unknown;
extern "C" func ColorToInt(color: Color) ffi.c_int;
extern "C" func release(image: *Image);
```

An `extern "C" struct` may use the `align` declaration modifier on the
record and on supported fields. The requested record and field alignments must
be valid for the selected target C ABI. An `extern "C" struct` uses
declaration-order fields and one target ABI layout.
Its `sizeof`, `alignof`, field offsets, field accesses and by-value ABI
classification all come from the same target data layout. Field offsets are not
computed by the ordinary Ryo record-layout algorithm. The backend lowers field
access through the target LLVM `DataLayout`, preserving C padding between fields
and trailing record padding. It is a nominal Ryo type and supports existing
named construction, field access, copying, `sizeof` and `alignof`:

```ryo
let red = Color{r: 230, g: 41, b: 55, a: 255};
let packed = ColorToInt(red);
```

Compile-time layout queries and runtime layout queries use the same selected
C-compatible profile; the backend's target `DataLayout` is the authority when
lowering concrete field access and native calls. LLVM's ability to represent an
alignment does not by itself establish C ABI compatibility. The selected ABI
profile must define the alignment, padding, `sizeof`, field offsets, by-value
passing, `byval`, and `sret` behavior together. Packed records, bit-fields, and
other C implementation extensions remain unsupported unless that profile
explicitly defines them.

C records must be nonempty and nongeneric. Fields may be supported scalar
values, data/function pointers, other C records, or nonempty fixed arrays of
such fields. Arrays are supported inside records, not as by-value function
parameters/results. Ordinary Ryo records, slices, enums, tuples, `f128`, and
incomplete values cannot cross the explicit boundary by value. Nominal scalar
wrappers are not C scalar aliases; expose their primitive representation.

Fixed arrays embedded in C records use C array layout: every element has the
element type's target ABI size and alignment, the element stride is the
element's allocation size (including trailing padding), and the array size is
the stride multiplied by its fixed element count. For example:

```ryo
type Matrix extern "C" struct {
    values: [16]ffi.c_float
}
```

`Matrix.values[i]` therefore uses the same stride as `float[16]` in the selected
C target. Nested arrays and C records follow the same recursive rule.

An explicit C ABI enum declaration, when enabled by the selected target profile,
is payloadless and uses the profile's declared integer representation and
discriminant rules. Its `sizeof`, `alignof`, value range, and native argument
classification come from that profile. A Ryo integer-backed enum such as
`type Direction(u8) enum { North = 0, South = 1 }` has a stable Ryo
representation, but it does not become a C enum implicitly. If no explicit C
ABI enum form is available for a target, expose the value through the target's
integer shim.

`type Image unknown;` declares a type with no public layout. Its pointers may
cross the boundary; construction, by-value use, dereference, `sizeof` and
`alignof` are invalid. Pointers do not establish ownership, alignment, validity,
thread safety or lifetime extension. A pointer to an ordinary Ryo object may
be carried as userdata, but does not give C permission to assume its layout.
Data pointers implicitly convert to `*ffi.c_void` (and read-only data pointers
to `*const ffi.c_void`). Use `ptr_cast` when recovering the original pointee
type from callback userdata.

`c"hello"` is a typed `*const ffi.c_char` expression pointing to immutable static
bytes with an appended NUL. The `c` must be adjacent to the quote. Ordinary
string escapes apply; embedded NUL bytes are retained. C consumers stop at the
first NUL. Ordinary Ryo strings remain byte slices and do not automatically
convert to C strings. C string literals currently work in runtime expressions,
not `const` initializers. Dynamic strings need an explicitly terminated buffer
whose storage remains live for the entire native use.

## Function pointers and callbacks

```ryo
type Callback = extern "C" func(value: ffi.c_int, data: *ffi.c_void) ffi.c_int;
extern "C" func invoke(callback: Callback, data: *ffi.c_void) ffi.c_int;

export "C" func add(value: ffi.c_int, data: *ffi.c_void) ffi.c_int as "ryo_add" {
    let total = ptr_cast[*ffi.c_int](data);
    *total += value;
    return *total;
}

func example() ffi.c_int {
    var total: ffi.c_int = 10;
    let callback = add;
    return invoke(callback, &total);
}
```

A C function type denotes a native function pointer; do not add `*` to obtain
that representation. The type itself carries the C ABI, not merely the
declaration that introduced it. Identity includes the C function type category,
ordered parameter types, result, and variadic marker. Signatures are checked
with the same C boundary rules. Initialization, parameter passing, returns and
field or array storage preserve this type; every indirect invocation uses its
C ABI regardless of where the pointer originated.
Function pointers can be stored in variables, fields and arrays, passed,
returned, compared for equality and initialized to `nil`. Calling `nil` is
invalid. Calling a field or returned pointer, such as `table.call(x)` or
`get_callback()(x)`, evaluates the target once. `defer callback(x)` saves the
pointer and arguments when registered.

An explicit C import or export name, including a module-qualified name,
produces its native pointer in value position. For an export, this is the C ABI
wrapper's address, never the internal Ryo entry point. Ordinary Ryo functions and
capturing closures do not implicitly convert to C pointers.

`export "C"` requires a nongeneric, fixed-arity top-level function. The
compiler emits a C ABI wrapper with external linkage and preserves the symbol
even without a Ryo reference. The symbol defaults to the function name.
`as` overrides it. `main` is reserved for the compiler-generated program entry.

Both `export "C" func` and `pub export "C" func` export the same C symbol.
Only the latter lets other Ryo modules call the function or take its address
by its Ryo name. In the example above, C can call `ryo_add` while the Ryo
name `add` is private to its module. Calls
by its Ryo name continue to obey Ryo semantics. Exports may accept and return C
records. A callback must handle all effects inside its own body; it cannot
access a caller's lexical effect handlers through C. Suspension may not escape
the wrapper. Panic terminates the process and does not unwind across C frames.

For ordinary C imports and exports, only synchronous calls on the Ryo execution
thread are supported. Nested C/Ryo re-entry is permitted with independent
invocation state. When a C API stores a callback and userdata, the userdata
owner must keep it alive until the last callback returns; unregistering must
establish that no invocation is in flight before the userdata is released.
Function code lifetime does not extend userdata lifetime. APIs without userdata
require a stateless export or an explicit C-owned adapter. Foreign-thread
invocations of ordinary Ryo C exports are unsupported and are not guarded by a
runtime thread check. This boundary provides no ownership or concurrency
management.

C `longjmp` and C++ exceptions must not cross active Ryo frames.

The private completion ABI for a detached continuation is a separate runtime
boundary. It is the only permitted route for an asynchronous native callback to
report completion to Ryo. It does not permit a C callback to retain a Ryo stack
address or call `resume`. A native worker callback may post completion data to
the provider's event queue. The provider-selected worker converts it and calls
the private ABI, which does not execute Ryo code on the native callback stack;
see
[Deferred Continuations for Effect Operations](continuation-runtime.md#11-ffi-boundary).

## Variadic calls

```ryo
printf(c"count=%d ratio=%.1f\n", ffi.c_int(7), ffi.c_double(1.5));
```

Bare trailing `...` declares C variadics and requires at least one fixed
parameter. It is distinct from Ryo's compile-time parameter packs. Numeric operands
in the variadic tail must have explicit types: bare `7` or `1.5` is rejected;
a typed variable or `ffi.c_int(7)` is accepted. Supported operands are scalar
integers, `f32`/`f64`, Boolean values, data pointers and C function pointers.
Records and slices are rejected. Variadic argument promotions follow the C
default argument promotions, evaluated using the selected target's C ABI
profile. The checker derives them from the resolved Ryo primitive
representation and that profile. For the currently supported profiles, integer
types narrower than 32 bits and Boolean values become `i32`, `f32` becomes
`f64`, and other supported types retain their representation. This is
equivalent to the C integer-promotion rule because the target `int` is wide
enough to represent every supported sub-`int` integer type. `ffi.c_long` and
`ffi.c_longlong` therefore remain ordinary aliases; they are not special Ryo
types merely to preserve C rank. A future profile in which two C integer types
with the same Ryo representation require different promotions may add internal
C type metadata without changing alias semantics or Ryo type identity. The
currently supported profiles all use a 32-bit C `int`; a general arbitrary-range
profile model is not implemented yet.

The caller must match the native function's actual variadic contract, including
format specifiers; no format-string checking is performed. C variadic function
pointers support the same calls. Defining a variadic Ryo export is unsupported.

## `va_list`, macros and advanced C types

Keep compiler-specific C constructs inside a C shim compiled against the
library's headers. Do not model `va_list` as `*ffi.c_void`: it can be an array,
record or other target-specific type, and passing it can change its state.
For raylib logs, the C shim formats the arguments and lends Ryo a byte span:

```c
#include <raylib.h>
#include <stdarg.h>
#include <stdio.h>
extern void ryo_log(int, const char *, size_t);
static void log_bridge(int level, const char *format, va_list args) {
    char text[1024];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(text, sizeof text, format, copy);
    va_end(copy);
    if (n >= 0)
        ryo_log(level, text, (size_t)n < sizeof text ? (size_t)n : sizeof text - 1);
}
void install_log(void) { SetTraceLogCallback(log_bridge); }
```

```ryo
export "C" func ryo_log(level: ffi.c_int, text: *const ffi.c_char, length: ffi.c_size_t) {
    fmt.print([]const u8(ptr_cast[*const u8](text), length));
}
extern "C" func install_log();
```

This example truncates to 1023 bytes. The pointer expires when the callback
returns; copy bytes to retain them. A complete registering/unregistering bridge
and executable raylib example are in [examples/raylib](../examples/raylib/README.md).

Bitfields likewise remain C-owned; handwritten or generated bindings expose
incomplete objects and ordinary accessors, not guessed offsets:

```c
struct Flags { unsigned enabled : 1; unsigned mode : 3; };
unsigned flags_mode(const struct Flags *p) { return p->mode; }
```

```ryo
type Flags unknown;
extern "C" func flags_mode(value: *const Flags) ffi.c_uint;
```

Expose macro expressions or `static inline` operations through a C function
when needed: `int raylib_version_major(void) { return RAYLIB_VERSION_MAJOR; }`.
Integer constants whose value and representation are verified may be written
as ordinary Ryo constants. Unions, packed/over-aligned records, flexible-array
members, native vectors, atomics, `long double`, nondefault calling conventions,
volatile objects, and C++ ABI types have no direct representation in this
boundary. Use incomplete handles, pointers and scalar/record adapters. Native
globals and thread-local values require C address/get/set functions;
`extern "C" var` and `offsetof` are not implemented. There is no header
translator; generated Ryo declarations must obey the same rules as source
declarations.

## Implementation and verification scope

The LLVM backend classifies the supported naturally aligned record subset for
AArch64, x86-64 SysV and Windows x64, separately from the internal Ryo ABI.
Independent C translation units exercise small/mixed/large records, homogeneous
floating aggregates, register exhaustion, scalar promotions, indirect calls,
exports, userdata and shim callbacks at O0/O3. macOS AArch64 and x86-64 have
runtime coverage; Linux and Windows target emission alone does not establish
runtime ABI conformance. Cross-target use requires additional native testing.
The raylib example has a headless test for `Color` and formatted logs.
