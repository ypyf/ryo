# Ryo Standard Library

The standard library is a set of modules supplied by the active Ryo toolchain.
This document lists their exported declarations and behavior. Standard library
modules use the ordinary type, function, enum, effect, and visibility rules.

## `std/ffi`

Provides C scalar aliases with collision-resistant names such as
`ffi.c_char`, `ffi.c_int`, `ffi.c_bool`, `ffi.c_size_t`, and `ffi.c_void`.
The complete alias list, target mappings, and boundary rules are in
[C Interoperability](c-interop.md#c-scalar-types). `std/ffi/scalars` is an
implementation helper.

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

## `std/effects`

This module exports the generic `Failure[E]` error type:

```ryo
type Failure[E] error {
    raise(err: E);
}
```

`Failure[E]` declares a typed error operation. Calls participate in the
ordinary `uses` row and may be handled with `catch`. The compiler assigns no
special behavior to the `Failure` name.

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

## `std/string`

This module exports `String`, a byte string with explicitly allocated storage:

```ryo
type String struct { private storage: vec.Vec[u8] }

type StringError enum {
    AllocationOverflow,
    InvalidRange,
    InvalidUtf8,
    NotFound,
}

func String.empty() Self;
func String.from_slice(bytes: []const u8) result.Result[Self, StringError] uses [mem.Alloc];
func String.clone(self: Self) result.Result[Self, StringError] uses [mem.Alloc];
func String.drop(self: *Self) uses [mem.Alloc];
func String.as_bytes(self: Self) []const u8;
func String.len(self: Self) usize;
func String.is_empty(self: Self) bool;
func String.byte_at(self: Self, index: usize) option.Option[u8];
func String.append(self: *Self, suffix: []const u8) result.Result[(), StringError] uses [mem.Alloc];
func String.clear(self: *Self);
func String.starts_with(self: Self, prefix: Self) bool;
func String.ends_with(self: Self, suffix: Self) bool;
func String.index_of(self: Self, needle: Self) option.Option[usize];
func String.contains(self: Self, needle: Self) bool;
func String.substring(self: Self, start: usize, end: usize) result.Result[Self, StringError] uses [mem.Alloc];
func String.strip_prefix(self: Self, prefix: Self) result.Result[Self, StringError] uses [mem.Alloc];
func String.strip_suffix(self: Self, suffix: Self) result.Result[Self, StringError] uses [mem.Alloc];
func String.compare(self: Self, other: Self) i32;
func String.is_ascii(self: Self) bool;
func String.chars(self: Self) result.Result[[]u32, StringError] uses [mem.Alloc];
```

`String.empty()` creates an empty string without allocating. `from_slice`
validates UTF-8 and copies the bytes into independent storage; `clone` makes
another independent copy. Both allocate exactly the byte length when nonempty.
NUL is permitted and no NUL terminator is added. `from_slice` returns
`InvalidUtf8` for malformed UTF-8. `len()` returns the byte length.

`append` validates and copies a UTF-8 suffix after the existing bytes, reusing
capacity when possible and growing geometrically otherwise. An empty suffix is
a no-op.
Appending the string's own byte view, or a subview of its initialized bytes,
is supported, including when growth reallocates storage. A size overflow
returns `InvalidUtf8` or `AllocationOverflow` without modifying the string.
`clear` sets the length to zero while retaining capacity. `drop` releases the allocation and
resets that particular descriptor to the empty state; calling it again on that
reset descriptor is a no-op. Allocation and release follow
[Allocation](allocation.md), including allocator identity and failure behavior.

Owning storage is a library contract, not a new language ownership rule.
Ordinary assignment and parameter passing shallow-copy the descriptor; they
neither duplicate bytes nor transfer or invalidate the source. Callers must
release each allocation exactly once and use `clone` for an independent owner.
A descriptor copy must not be used after the allocation is freed or replaced by
growth. Mutation through one descriptor does not update another descriptor's
length or capacity. Reassigning a live owning descriptor does not free its
previous allocation. All allocation and release operations must use the same
underlying allocator; the string stores no allocator identity. There is no
implicit destructor, reference count, or release on scope exit; callers can
register `defer text.drop()` explicitly.

`as_bytes()` returns a read-only view of the current contents. It does not
allocate or extend the storage lifetime. In-place changes can be observed
through existing views, while reallocation or release invalidates them. Normal
slice and pointer validity rules apply. `byte_at` returns `Option.None` for an
out-of-range index. Prefix, suffix, search, and comparison operations use bytes;
`index_of` returns the first matching byte offset, or `Option.None`. The empty
string matches at offset zero and is a prefix and suffix of every string.
`compare` returns `-1`, `0`, or `1` in lexicographic unsigned-byte order, with
proper prefixes ordered first. `is_ascii` returns true exactly when every byte
is at most `0x7f`, including for the empty string.

`substring(start, end)` copies the half-open byte range into a new owning
string; it returns `InvalidRange` unless `start <= end <= len()`, and
`InvalidUtf8` if either endpoint splits an encoded scalar. Empty ranges
allocate nothing. `strip_prefix` and `strip_suffix` remove one matching prefix
or suffix and return an independent copy of the remainder, or `NotFound` on a
mismatch. These operations use byte boundaries, which need not be UTF-8 scalar
boundaries.

`String` maintains valid UTF-8 through its constructors and mutation methods.
`chars()` decodes it into a newly allocated slice of Unicode scalar values
(`[]u32`). Its elements are code points, not grapheme clusters. It performs no
normalization. The decoder rejects stray continuation bytes, truncated
sequences, overlong encodings, surrogate values, and values above U+10FFFF;
malformed storage is not constructible through the safe API. Valid input is
counted before allocating exactly the required number of `u32` elements; size overflow returns
`AllocationOverflow`. Empty input returns an empty slice without allocation.
The result is independent of the string; the caller releases it with
`mem.free` using the allocator that produced it. It is not a view or cast of the
UTF-8 bytes.

`String` implements `ops.Eq[String]` by comparing byte contents and
`hash.Hash` using the same length-prefixed byte sequence as `[]const u8`.
Equal strings therefore hash identically, independently of their addresses or
capacities. Comparisons and hashing do not allocate and require no `Alloc`
handler.

## `std/meta`

`const len(T): usize` returns the number of tuple components or the outer
length of a fixed array. Other types are rejected. For a runtime tuple or
array `args`, use `meta.len(typeof(args))`; its element values are not evaluated.

## `std/io`

`Writer` supplies byte output through a lexically installed handler:

```ryo
type Writer effect {
    write_all(bytes: []const u8);
}
```

Resuming a write means every byte was written. A handler may instead abandon
the handled computation on failure; already written bytes need not be rolled
back. The handler must not retain the input slice after the operation completes.
Writing does not imply flushing or durable storage. Error handling is determined
by the selected handler, independently of the effect's operation signature.

`Console` is a zero-state `Writer` handler that sends each byte slice to
standard output through the built-in `print` operation. It adds no newline and
does not report write failures:

```ryo
import "std/io";

type Console struct {}
io.Writer.write_all("ready") |> &io.Console{};
```

`FixedBuffer` is a non-owning writer into caller-provided byte storage:

```ryo
type BufferError enum {
    BufferTooSmall,
}

type FixedBuffer struct {
    private data: []u8,
    private used: usize,
}

func FixedBuffer.new(data: []u8) Self;
func FixedBuffer.written(self: Self) []const u8;
// FixedBuffer provides a Writer handler with a mutable pointer receiver.
```

`FixedBuffer.new` records caller storage. Its `write_all` implementation copies
bytes only when all of them fit. Insufficient capacity raises
`effects.Failure[BufferError]` with `BufferError.BufferTooSmall`. This abandons
the remaining computation and preserves bytes written by earlier successful
operations. Callers can observe or recover from the failure with `catch`. The
writer operation and `fmt.format` do not return `Result`.
`written` returns a read-only view of the initialized prefix. Mutation of the
buffer or its storage invalidates the view. The buffer does not own or extend
the storage lifetime and performs no allocation.

## `std/fmt`

This module provides compile-time parsed format strings and allocation-free
formatting through `io.Writer`. For `format`, callers install `io.FixedBuffer`
or their own writer handler with `|>`. `fmt.print` selects console output:

```ryo
type Display interface {
    write(self) uses [io.Writer];
}

const parse(N: usize, S: [N]u8): Spec[N];
func format[N: usize, T: Display](const fmt: [N]u8, args: ...T) uses [io.Writer];
func print[N: usize, T: Display](const template: [N]u8, args: ...T);
```

```ryo
import "std/fmt";
import "std/io";

var storage: [64]u8;
var out = io.FixedBuffer.new(storage[..]);
type FormatStatus enum { Complete, Failed(io.BufferError), }
status := {
    fmt.format("name={}, age={}", "Alice", i32(20));
    FormatStatus.Complete;
} |> &out catch {
    effects.Failure[io.BufferError].raise(err) => FormatStatus.Failed(err)
};
```

```ryo
import "std/fmt";

fmt.print("name={}, age={}", "Alice", i32(20));
```

`parse` is a generic constant and returns an opaque `Spec[N]` containing the
parsed representation of its compile-time byte-array argument. A literal or
another compile-time `[N]u8` value supplies the format string; a runtime slice
does not. The grammar accepts `{}` placeholders and the escapes `{{` and `}}`.
Any other brace form, including a format specifier such as `{:x}`, is invalid.
The number of placeholders is bounded only by the format string's length.

`format` calls `parse` at compile time. Callers pass the format string directly,
for example `fmt.format("name={}, age={}", "Alice", i32(20))`.
Different format strings specialize the formatting wrapper. Integer conversion
is independent of both the format string and the concrete writer type.

`format` writes the format's literal bytes and each argument's `Display`
output, in placeholder order, through the writer. Arguments are supplied as a
constrained type pack, so their types are checked at compile time and different
formattable types may be mixed. Malformed format strings and too few or too
many arguments are compile-time errors reported through `compile_error`.
Calling `parse` directly also rejects malformed strings at compile time.
Nested formatting uses the current writer binding; an inner `|>` can select
another destination. `format` returns `()` on normal completion. A writer may
raise a typed error such as `Failure[E]`; callers can handle it with `catch`,
and output written before the error is not rolled back. `format` and the
built-in `Display` instances expose `io.Writer` and do not allocate. Custom
handlers and instances determine their own storage requirements.

`fmt.print` formats through `io.Console`, so callers do not need to install a
writer handler. It writes to standard output without adding a newline. Its
arguments use `Display`, unlike the language's built-in `print`, which uses
structural debug formatting. The built-in `print` can also be supplied directly
as the byte-writing handler for `fmt.format`.

`Display` instances are provided for `bool`, every built-in integer type,
`[]const u8`, `[]u8`, `[N]u8`, and `String`. Floating-point types, aggregate
types, alignment, base conversion, and positional placeholder syntax are not
provided; user types may implement `Display`.

## `std/vec`

This module exports `Vec[T]`:

```ryo
type Vec[T] struct {
    private data: *T,
    private length: usize,
    private cap: usize,
}

func Vec.new() Self;
func Vec.from_slice(items: []const T) result.Result[Self, mem.AllocationError] uses [mem.Alloc];
func Vec.len(self: Self) usize;
func Vec.capacity(self: Self) usize;
func Vec.is_empty(self: Self) bool;
func Vec.as_slice(self: Self) []const T;
func Vec.as_mut_slice(self: *Self) []T;
func Vec.reserve(self: *Self, additional: usize) result.Result[(), mem.AllocationError] uses [mem.Alloc];
func Vec.append(self: *Self, items: []const T) result.Result[(), mem.AllocationError] uses [mem.Alloc];
func Vec.push(self: *Self, value: T) result.Result[(), mem.AllocationError] uses [mem.Alloc];
func Vec.pop(self: *Self) option.Option[T];
func Vec.truncate(self: *Self, new_len: usize);
func Vec.clear(self: *Self);
func Vec.clone(self: Self) result.Result[Self, mem.AllocationError] uses [mem.Alloc];
func Vec.drop(self: *Self) uses [mem.Alloc];
```

`Vec[T]` owns a manually managed allocation described by its private `data`,
`length`, and `cap` fields. `new` is empty and allocation-free. `from_slice` and `clone` copy
elements into independent storage using `mem.copy`. `as_slice` and `as_mut_slice` expose only
the initialized prefix. `reserve(n)` ensures capacity for at least `len + n`
elements, growing geometrically when needed. `push` adds one value; `append`
copies all supplied values; `pop` removes and returns the last value, or
`Option.None` when empty. `truncate` lowers the length when requested, and
`clear` sets the length to zero while retaining capacity. These operations do
not run destructors for truncated elements.

`append` supports a source slice that aliases the vector, including when growth
reallocates: it copies the old elements and appended elements before releasing
the old allocation. `reserve`, `push`, `append`, `from_slice`, and `clone`
return `mem.AllocationError.Overflow` when size arithmetic or the typed
allocation count cannot be represented.
Zero-sized element vectors track logical length and capacity without allocating
storage. `drop` releases nonzero-sized backing storage and resets that
descriptor to the empty state.

As with `String`, this is a library resource contract, not compiler-enforced
ownership. Copying a `Vec` copies its descriptor and aliases its allocation;
use `clone` for independent storage. The caller must release each allocation
exactly once, must not use descriptor copies after storage is released or
reallocated, and must use the same underlying `Alloc` instance for growth and
release. No automatic destructor or implicit allocation is provided.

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
    write(*self, bytes: []const u8);
}

type Hash interface {
    hash[H: Hasher](self, state: *H);
}

type DefaultHasher struct { private state: u64 }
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

type SplitMix64 struct { state: u64 }
func SplitMix64.new(seed: u64) Self;

func random_bool() bool uses [Random];
func random_u32() u32 uses [Random];
func random_bounded(upper_bound: u64) u64 uses [Random];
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
type Timestamp struct { private nanos: i64 }

func Timestamp.from_unix_nanos(nanos: i64) Self uses [];
func Timestamp.unix_nanos(self: Self) i64 uses [];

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
print(random.Random.next_u64() |> rng);
}
```

The conversion follows ordinary integer conversion rules, including for
negative timestamps. Time-derived seeds are predictable and may repeat; they
provide neither unique seeds nor cryptographic entropy.

## `std/mem`

This module exports the byte-level `Alloc` effect, the `HeapAlloc` handler
type, the `AllocationError` enum, and the generic `alloc`, `free`, and `copy`
functions:

```ryo
type Alloc effect {
    alloc(size: usize, alignment: usize) *u8;
    free(pointer: *u8);
}

type AllocationError enum {
    Overflow,
}

func alloc[T](count: usize) result.Result[[]T, AllocationError] uses [Alloc];
func free[T](items: []T) uses [Alloc];
func copy[T](destination: []T, source: []const T) usize;
```

`copy` transfers the common prefix of the source and destination slices and
returns the number of elements copied. It supports overlapping regions, copies
the ordinary value representation of each element, and does not allocate or
require an `Alloc` handler. A zero-sized element type and an empty common prefix
perform no memory access. The source elements and writable destination range
must be valid, and the byte size of the copied prefix must be representable;
the ordinary slice validity rules apply. The operation uses the Runtime's
target-provided bulk move implementation, which can be optimized for the
selected architecture. It makes no fixed throughput guarantee.

`HeapAlloc` values provide the process-wide default heap allocator through
the explicit `Alloc` implementation for that type. Allocation sizes, alignment,
zero-sized element handling, overflow reporting, and release requirements are
specified in [Allocation](allocation.md). The native ABI and runtime failure
behavior are specified in [Runtime](runtime.md#allocation). Slice construction
and pointer validity are specified in [Pointers and Slices](pointers-and-slices.md).

## `std/testing`

Assertions use `std.effects.Failure[()]`. This module exports two assertion
functions:

```ryo
func expect(condition: bool) uses [effects.Failure[()]];
func expect_eq[E: Eq[T], T](expected: E, actual: T) uses [effects.Failure[()]];
```

Assertion behavior, equality requirements, failure metadata, and runner
reporting are specified in [Testing](testing.md).

## Module Availability

An unavailable `std/...` module is a compile-time error. Standard library
modules may use compiler or runtime facilities internally, but their public
declarations obey the same module and visibility rules as user modules.
