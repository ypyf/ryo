# Ryo Standard Library

The standard library is a set of modules supplied by the active Ryo
toolchain. A source file must import a module before using its declarations.
Standard library modules use the ordinary type, function, enum, effect, and
visibility rules.

The examples below use the default qualifier derived from each module's final
path component. An explicit alias may be used instead.

## `std/result`

This module exports `Result[T, E]`, an ordinary generic enum representing a
successful value or an error:

```ryo
type Result[T, E] enum {
    Ok(T),
    Err(E),
}
```

The declaration is referred to as `result.Result`; its variants are selected
through the type, for example `result.Result.Ok(value)`. Construction and
matching follow the ordinary enum rules.

## `std/option`

This module exports `Option[T]`, an enum representing a value that may be
absent:

```ryo
type Option[T] enum {
    Some(T),
    None,
}
```

The declaration is referred to as `option.Option`; its variants are
`option.Option.Some(value)` and `option.Option.None`. Programs may declare a
separate type with another name, but that type is not the standard `Option`.

## `std/vec`

This module exports `Vec[T]`:

```ryo
import "std/vec";

func byte_count(bytes vec.Vec[u8]) usize {
    return bytes.len;
}
```

`Vec[T]` is an ordinary library structure with `ptr *T`, `len usize`, and
`cap usize` fields. Its value and pointer behavior follow the ordinary
structure and pointer rules. No constructors, methods, or string conversions
are defined for it here.

## `std/mem`

This module exports the byte-level `Alloc` effect, the `HeapAlloc` handler
value, the `AllocationError` enum, and the generic `alloc` and `free`
functions:

```ryo
import "std/result";

type Alloc effect {
    alloc(size usize, alignment usize) *u8;
    free(pointer *u8);
}

type AllocationError enum {
    Overflow,
}

func alloc[T](count usize) result.Result[[]T, AllocationError] uses [Alloc];
func free[T](items []T) uses [Alloc];
```

`AllocationError` has the variant `Overflow`. `alloc` reports multiplication
overflow as `result.Result.Err(AllocationError.Overflow)`; callers choose how
to handle the error. `checked_mul(a usize, b usize)` returns `Ok(a * b)` when
the product fits in `usize` and `Err(())` otherwise.

`HeapAlloc` provides the process-wide default heap allocator and implements
the same `Alloc` contract as any user handler. Allocation sizes, alignment,
zero-sized element handling, release requirements, failure behavior, and
runtime ABI are specified in [Allocation](allocation.md). Slice construction
and pointer validity are specified in [Pointers and Slices](pointers-and-slices.md).

## `std/testing`

This module exports the nominal `Failure` effect and two assertion functions:

```ryo
type Failure effect {
    fail();
}

func expect(condition bool) uses [Failure];
func expect_eq[E, T](expected E, actual T) uses [Failure];
```

These signatures summarize functions whose bodies are supplied by the library.
`expect` returns for true and performs `Failure.fail()` for false. `expect_eq`
evaluates its two arguments once, left to right, and performs the same operation
when they differ. The first argument is expected; the second is actual.

`expect_eq` uses the ordinary `!=` operator on its two values. Its expected
and actual arguments have independently inferred type parameters; the operator
still applies its ordinary operand compatibility and equality rules, so the
generic function carries the corresponding requirements to each concrete
instance. Under the current same-type equality rule, the two arguments must
resolve to equivalent types; separate parameters do not imply a conversion
between them. An untyped integer literal passed to either argument remains
untyped while the call's equality constraint is solved. If the other argument
selects a concrete integer type and the literal is representable, the literal
is contextually assigned that type; only an otherwise unconstrained literal
defaults to `isize`. This is the ordinary generic inference rule and is not a
special case in `expect_eq`. The function evaluates both arguments once and
performs no separate comparison of its own. In test mode, a failed assertion
reports the evaluated expected and actual values.

The test runner's handler reports the failure and abandons that test's
continuation. Outside a test, callers handle or propagate `Failure` normally.
The operation has no source-level parameters, but test builds attach compiler
Failure Metadata containing the caller location and, for a mismatch, the two
values. The runner formats that metadata; the assertion functions do not print.
Ordinary builds omit the metadata and diagnostic formatting. See
[Testing](testing.md) for comparison, location propagation, and output rules.

## Module Availability

An unavailable `std/...` import is a compile-time error. Standard library
modules may use compiler or runtime facilities internally, but their public
declarations obey the same module and visibility rules as user modules.
