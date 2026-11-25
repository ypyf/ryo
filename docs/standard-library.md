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
matching follow the ordinary enum rules. In a test block, a standalone
`result.Result` expression statement propagates `Err` according to
[Testing](testing.md).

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

This module exports `Vec[T]`, a generic mutable, dynamically sized sequence:

```ryo
import "std/vec";

var bytes vec.Vec[u8];
```

Its value semantics, element access, representation, and string conversions
are defined in [String and Byte Storage](string-and-byte-storage.md). No
additional source-level structure fields, constructors, or methods are
defined here beyond the linked library contracts.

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

This module exports `TestError`, `expect`, and `expect_eq`. They are ordinary
functions and may be called from any function:

```ryo
import "std/result";

type TestError enum {
    UnexpectedResult,
}

func expect(condition bool) result.Result[(), TestError];
func expect_eq[T](left T, right T) result.Result[(), TestError];
```

Their result values follow ordinary `Result` semantics in program code. Test
blocks additionally propagate standalone `Result` expression statements as
defined in [Testing](testing.md).

## Module Availability

An unavailable `std/...` import is a compile-time error. Standard library
modules may use compiler or runtime facilities internally, but their public
declarations obey the same module and visibility rules as user modules.
