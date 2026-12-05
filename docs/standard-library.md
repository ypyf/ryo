# Ryo Standard Library

The standard library is a set of modules supplied by the active Ryo toolchain.
This document lists their exported declarations and behavior. Standard library
modules use the ordinary type, function, enum, effect, and visibility rules.

## `std/result`

This module exports `Result[T, E]`, an ordinary generic enum representing a
successful value or an error:

```ryo
type Result[T, E] enum {
    Ok(T),
    Err(E),
}
```

The `Ok` and `Err` variants represent successful values and errors,
respectively, and follow the ordinary generic enum semantics.

## `std/option`

This module exports `Option[T]`, an enum representing a value that may be
absent:

```ryo
type Option[T] enum {
    Some(T),
    None,
}
```

The declaration is `option.Option`; its variants are
`option.Option.Some(value)` and `option.Option.None`. Programs may declare a
separate type with another name, but that type is not the standard `Option`.

## `std/vec`

This module exports `Vec[T]`:

```ryo
type Vec[T] struct {
    ptr *T,
    len usize,
    cap usize,
}
```

`Vec[T]` is an ordinary library structure with `ptr *T`, `len usize`, and
`cap usize` fields. Its value and pointer behavior follow the ordinary
structure and pointer rules. No constructors, methods, or implicit conversions
are defined for it here.

## `std/ops`

This module exports the generic `Eq[Rhs]` interface for ordered equality comparison.
Its signature and operator contract are defined in [Equality Protocol](equality.md).

Homogeneous `Eq[Self] for T` instances are provided for `bool`, `i8`, `i16`, `i32`, `i64`,
`u8`, `u16`, `u32`, `u64`, `isize`, `usize`, `f32`, `f64`, and `f128`.
Standard instances require identical operand types. Each delegates to the
primitive comparison, preserving IEEE NaN behavior for floating-point values.
Pointer instances compare addresses for `*T` with `*T` and `*const T` with
`*const T`. The Unit instance returns true. Generic array
and slice instances (`[N]T`, `[]T`, and `[]const T`) implement `Eq[[N]T]`,
`Eq[[]T]`, and `Eq[[]const T]`, respectively, and require `T: Eq[T]`; they
compare contents in index order, stopping at the first difference. Slices
first compare their lengths. No instances are automatically derived for
user-defined types.

## `std/hash`

This module exports the `Hash` and `Hasher` interfaces and the concrete
`DefaultHasher` implementation:

```ryo
type Hasher interface {
    finish(*const self) u64;
    write(*self, bytes []const u8);
}

type Hash interface {
    hash[H: Hasher](self, state *H);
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
`u16`, `u32`, `u64`, `isize`, and `usize`, as well as arrays and slices whose
element type implements `Hash`. A Boolean writes one byte with
value `0` or `1`. Integer values write their fixed-width two's-complement or
unsigned representation in little-endian byte order. `isize` and `usize` write
the target-width representation in little-endian byte order.

`[N]T`, `[]T`, and `[]const T` implement `Hash` when `T: Hash`. Each writes
its length using the `usize` instance, followed by each element's `Hash` in
index order. Empty sequences write only their zero length. This rule applies
recursively to nested sequences, preserving sequence boundaries; it does not
hash addresses or object padding. Arrays and slices with the same element
type and contents produce the same byte sequence, regardless of slice
mutability. For byte slices, `hash` includes the length prefix, whereas
`Hasher.write` writes only the supplied bytes.

FNV-1a is a non-cryptographic hash. It is intended for ordinary hash-table
work, not collision-resistant security. Hash output reflects the byte sequence
provided to the hasher.

## `std/random`

This module provides deterministic, non-cryptographic pseudorandom numbers:

```ryo
type Random effect {
    next_u64() u64;
}

type SplitMix64 struct { state u64 }
func SplitMix64.new(seed u64) Self;

func random_bool() bool uses [Random];
func random_u32() u32 uses [Random];
func random_bounded(upper_bound u64) u64 uses [Random];
```

`SplitMix64.new(seed)` initializes `state` to the supplied seed. Every `u64`
seed, including zero, is valid. The `Random` implementation for `SplitMix64`
uses a pointer receiver and advances that generator's state on each operation.
It adds `0x9E3779B97F4A7C15`, then mixes the new state with XOR-right-shifts
of 30, 27, and 31 bits, multiplying after the first two shifts by
`0xBF58476D1CE4E5B9` and `0x94D049BB133111EB`, respectively. Arithmetic wraps
modulo 2^64. The first output from seed zero is `0xe220a8397b1dcdaf`.

Equal seeds and equal draw sequences produce equal outputs across targets.
Copying a generator copies its current state into an independent stream.
Saving and restoring `state` reproduces subsequent outputs; assigning a new
seed to `state` restarts the sequence from that seed. Seed selection is explicit.
The implementation uses no heap allocation or external entropy source.

`random_bool` uses the low bit of one word; `random_u32` returns the low 32
bits of one word. `random_bounded(n)` returns a value in `[0, n)`. It rejects
words below `2^64 mod n`, then returns the accepted word modulo `n`, avoiding
modulo bias for uniformly distributed input words. A zero bound invokes
`panic()` before drawing a word. Every successful bounded call consumes at
least one word, including when `n` is one; rejection may consume additional
words. A custom handler that never produces an acceptable word causes the
call to continue sampling indefinitely.

These APIs are intended for simulation, randomized algorithms, and reproducible
tests. Cryptographic randomness requires a separate secure random source.

## `std/time`

This module provides wall-clock Unix timestamps:

```ryo
type Timestamp struct { private nanos i64 }

func Timestamp.from_unix_nanos(nanos i64) Self uses [];
func Timestamp.unix_nanos(self Self) i64 uses [];

type WallClock effect {
    now() Timestamp;
}

type SystemTime struct {}
```

`Timestamp` is a time value containing signed nanoseconds since
1970-01-01 00:00:00 UTC, using the platform's
Unix time convention without a separate representation for leap seconds.
`from_unix_nanos` accepts every `i64` value; negative values denote times before
the epoch. `unix_nanos()` returns the stored value exactly. These ordinary
functions perform no effects and require no installed clock. A timestamp can
be copied and used after the handler installation ends; it captures no handler
or continuation.

`SystemTime` implements `WallClock.now()` by reading the system clock and
returning a `Timestamp`. Nanoseconds specify the unit, not the clock's
resolution. Successive readings may be equal or decrease when
the system clock is adjusted; this clock is unsuitable for measuring elapsed
time reliably.

The system implementation requires explicit installation, performs no heap
allocation, and terminates the process as with `panic()` if reading the clock
fails or its timestamp cannot be represented in `i64`. Custom implementations
use the ordinary effect implementation and handler rules.

A timestamp can initialize a pseudorandom generator:

```ryo
import "std/time";
import "std/random";

func main() {
    timestamp := time.WallClock.now() with time.SystemTime{};
    seed := u64(timestamp.unix_nanos());
    rng := random.SplitMix64.new(seed);
    print(random.Random.next_u64() with rng);
}
```

The conversion follows ordinary integer conversion rules, including for
negative timestamps. Time-derived seeds are predictable and may repeat; they
provide neither unique seeds nor cryptographic entropy.

## `std/mem`

This module exports the byte-level `Alloc` effect, the `HeapAlloc` handler
type, the `AllocationError` enum, and the generic `alloc` and `free`
functions:

```ryo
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

`HeapAlloc` values provide the process-wide default heap allocator through
the explicit `Alloc` implementation for that type. Allocation sizes, alignment,
zero-sized element handling, overflow reporting, and release requirements are
specified in [Allocation](allocation.md). The native ABI and runtime failure
behavior are specified in [Runtime](runtime.md#allocation). Slice construction
and pointer validity are specified in [Pointers and Slices](pointers-and-slices.md).

## `std/testing`

This module exports the nominal `Failure` effect and two assertion functions:

```ryo
type Failure effect {
    fail();
}

func expect(condition bool) uses [Failure];
func expect_eq[E: Eq[T], T](expected E, actual T) uses [Failure];
```

Assertion behavior, equality requirements, failure metadata, and runner
reporting are specified in [Testing](testing.md).

## Module Availability

An unavailable `std/...` module is a compile-time error. Standard library
modules may use compiler or runtime facilities internally, but their public
declarations obey the same module and visibility rules as user modules.
