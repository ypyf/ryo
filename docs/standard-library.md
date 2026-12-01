# Ryo Standard Library

The standard library is a set of modules supplied by the active Ryo
toolchain. A source file must import a module before using its declarations.
Standard library modules use the ordinary type, function, enum, effect, and
visibility rules.

The examples below use qualified imports unless a named import demonstrates
the direct form. A qualified import supplies the default qualifier derived
from the module's final path component; an explicit alias may be used instead.

## `std/result`

This module exports `Result[T, E]`, an ordinary generic enum representing a
successful value or an error:

```ryo
type Result[T, E] enum {
    Ok(T),
    Err(E),
}
```

The declaration is referred to as `result.Result` after
`import "std/result"`. A named import selects the same declaration without
introducing `result`:

```ryo
import { Result } from "std/result";

func decode() Result[i32, string] {
    return Result.Ok(1);
}
```

The `Ok` and `Err` variants represent successful values and errors,
respectively, and follow the ordinary generic enum semantics. A source file
that needs both spellings declares both import forms explicitly.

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
`option.Option.Some(value)` and `option.Option.None`. A named import such as
`import { Option } from "std/option"` binds `Option` directly and leaves the
`option` qualifier unavailable. Programs may declare a separate type with
another name, but that type is not the standard `Option`.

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

## `std/hash`

This module exports the `Hash` and `Hasher` interfaces and the concrete
`DefaultHasher` implementation:

```ryo
type Hasher interface {
    finish(*self) u64;
    write(*self, bytes []u8);
}

type Hash interface {
    hash[H: Hasher](*self, state *H);
}

type DefaultHasher struct { private state u64 }
func DefaultHasher.new() Self;
```

`DefaultHasher.new()` initializes a 64-bit FNV-1a state. `write` processes
bytes in order, XORing each byte into the state and multiplying by the FNV
prime modulo 2^64. `finish` returns the current state without modifying it;
writing additional bytes continues from that state. The empty input therefore
produces the FNV offset basis `14695981039346656037`.

`Hash` instances are provided for `bool`, `i8`, `i16`, `i32`, `i64`, `u8`,
`u16`, `u32`, `u64`, `isize`, and `usize`. A Boolean writes one byte with
value `0` or `1`. Integer values write their fixed-width two's-complement or
unsigned representation in little-endian byte order. `isize` and `usize` write
the target-width representation in little-endian byte order.

FNV-1a is a non-cryptographic hash. It is intended for ordinary hash-table
work, not collision-resistant security. Hash output reflects the byte sequence
provided to the hasher.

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

Assertion behavior, equality requirements, failure metadata, and runner
reporting are specified in [Testing](testing.md).

## Module Availability

An unavailable `std/...` import is a compile-time error. Standard library
modules may use compiler or runtime facilities internally, but their public
declarations obey the same module and visibility rules as user modules.
