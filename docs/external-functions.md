# Ryo External Functions

Use [C Interoperability](c-interop.md) for native records,
function pointers, variadic calls and `export "C"` wrappers. This document also
defines the external C function declaration contract used by the runtime and
standard library.

An `extern` declaration binds a Ryo function name to a native link symbol
provided outside its source body. Its syntax is defined in
[Syntax](syntax.md#33-functions-and-methods). It declares no body and ends
with a semicolon. External declarations have no generic parameters and are
top-level functions, not methods or handlers. They obey ordinary module
visibility and name-resolution rules.

```ryo
import "std/ffi";

extern "C" func ryo_rt_alloc(size: ffi.c_size_t, alignment: ffi.c_size_t)
    *ffi.c_void;
extern "C" func ryo_rt_release(pointer: *ffi.c_void);
```

The default symbol is the function's declared name, without the importing
module's qualifier. An optional `as "symbol"` selects another native symbol.
External declarations are module-private by default. `pub extern "C" func`
exposes the Ryo name to importers without changing the native symbol.
These declarations illustrate a runtime binding. Platform-specific bindings
for the standard library HeapAlloc handler are defined in `std/mem/heap`.
A direct external call invokes native work; calling the Alloc operation instead
performs ordinary lexical handler selection.

## Types and Effects

External C declarations have concrete parameter and result types drawn from the
supported C boundary types. Arguments and results are checked at uses by the
ordinary call rules.
The compiler cannot check a native body;
the linked implementation is responsible for satisfying that declaration's
value, effect, and ABI contract. An empty effect bound does not assert that
native code is pure, cannot allocate, or cannot mutate accessible storage.
Native work is not itself a resumable Ryo operation and is not intercepted by
`with`.

An external declaration may use `noreturn` as its result contract. The native
implementation must not return normally; the compiler uses that guarantee for
control-flow and backend optimization.

Floating-point native signatures must match both the representation and target
ABI. The floating-point environment obligations and binary128 restrictions are
defined in [Floating-Point Types](floating-point.md#target-support-and-native-calls).

Declarations in different modules may refer to the same native symbol. Their
native signatures must be compatible. Incompatible declarations of one symbol
within a compilation are a compile-time error. A missing native definition is
a link error when linking is required. External declarations are not templates
and do not participate in generic function instantiation.

Ryo source variadic parameters are compile-time packs and do not declare a C
variadic function. Each call expands its arguments into scalar parameters in
the specialized Ryo function. Ryo function values carry the Ryo calling
contract; they cannot be treated as native callback pointers without an
explicit compiler/runtime ABI bridge. `export "C"` requests that bridge;
`extern "C" func(...)` denotes the resulting native pointer type. Declaring an external function does not
export ordinary Ryo functions or create such a callback bridge automatically.

## ABI and Validity

External calls use the prepared native target signature with explicit
arguments and target-required result storage. They do not receive implicit
Ryo effect or continuation context. Native code must match the parameter,
result, representation, alignment, and calling-convention requirements.
Ryo aggregate and function-value layouts are not a stable cross-version or
cross-target C interface. The compiler's boundary contract is specified in
[Compiler Backend Boundary](compiler-design.md#backend-boundary); the runtime's supported
C symbols have their own exact signatures in [Runtime](runtime.md).

An incorrect declaration or native implementation that violates those
requirements has the undefined behavior described in
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).
The compiler must reject a mismatch it can establish statically. It must not
infer pointer validity, non-aliasing, purity, or lifetime extension merely
from an external declaration. Pointer analyses use a conservative summary
unless the particular implementation has a justified contract.
