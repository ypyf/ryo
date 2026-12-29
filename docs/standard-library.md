# Ryo Standard Library

The standard library is a set of modules supplied by the active Ryo toolchain.
This document lists their exported declarations and behavior. Standard library
modules use the ordinary type, function, enum, effect, and visibility rules.

## `std/ffi`

Provides C scalar aliases with collision-resistant names such as
`ffi.c_char`, `ffi.c_int`, `ffi.c_bool`, `ffi.c_size_t`, and `ffi.c_void`.
The complete alias list, target mappings, and boundary rules are in
[C Interoperability](c-interop.md#c-scalar-types).

Platform bindings are declared alongside their owning standard-library
modules. `std/fs`, `std/io`, and `std/time` use conditional compilation to bind
the system APIs for supported targets. Compiler-owned allocation, task,
diagnostic, and numeric runtime entry points remain private runtime interfaces.

## `std/task`

This module provides the opaque task bridge used by suspending domain effects.
Domain modules declare their own typed effects and operation parameters. The
task module does not define a universal request format or interpret domain
payloads. `Task[T]` identifies a suspended logical operation and its typed
result. It is independent of operating-system threads. A provider may drive
tasks on a thread, but the task handle does not identify that thread or promise
thread affinity.

```ryo
type Task[T] struct {
    private id_value: u64,
    private signature_value: u64,
}
func Task.id(self: Self) u64;
func suspend_current[T]() T;
func current_task[T]() Task[T];
func complete[T](task: Task[T], value: T) bool;
func cancel[T](task: Task[T]) bool;
```

`suspend_current` is called from a suspending effect control implementation.
The provider submits `current_task()` to its driver, then calls
`complete` with a value whose type matches the suspended operation. The
`Task[T]` parameter and the compiler generated completion ABI preserve that
result type through the runtime. A provider may call `cancel` to abandon the
task. Cancellation runs the continuation's synchronous cleanup path. The task
and its continuation storage are opaque to source code.

## `std/types`

This module provides compile-time type predicates:

```ryo
const is_signed(T): bool;
const is_unsigned(T): bool;
const is_integer(T): bool;
const is_array(T): bool;
const is_slice(T): bool;
const is_pointer(T): bool;
```

The integer predicates recognize the built-in signed and unsigned integer
types. The aggregate predicates recognize arrays, slices, and writable pointer
types.

## `std/limits`

This module provides named integer bounds for code that must express exact
representation limits:

```ryo
const max(T): T;
const min(T): T;
```

The constants are derived from the selected integer type and avoid repeating
large decimal literals. `max(T)` and `min(T)` return the bounds for either a
signed or unsigned integer type. Unsigned types have a minimum of zero.

## `std/ffi/cstring`

This module exports an owning, NUL-terminated byte string for C interoperation.

```ryo
func CString.from_slice(bytes: []const u8) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func CString.as_ptr(self: Self) *const ffi.c_char;
func CString.as_bytes(self: Self) []const u8;
func CString.len(self: Self) usize;
func CString.is_empty(self: Self) bool;
func CString.clone(self: Self) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func CString.drop(self: *Self) uses {mem.Alloc};
```

`from_slice` copies the input and appends one NUL byte. `as_bytes` and `len`
exclude that final terminator. Embedded NUL bytes are retained, so C functions
that accept a NUL-terminated string observe only the prefix before the first
embedded NUL. `as_ptr` is borrowed from the value and remains valid until its
storage is freed. `clone` creates an independent copy. `drop` releases the
allocation. As with other owning library values, callers must use the same
allocator for allocation and release and must not use the value after `drop`.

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

## `std/iter`

This module defines the common traversal protocol:

```ryo
type Yield[T] effect {
    emit(value: T);
}

type Entry[K, V] struct {
    key: K,
    value: V,
}

type Iterable[T] interface {
    iterate(self) uses {Yield[T]};
}
```

An `Iterable[T]` implementation produces values by calling `Yield[T].emit`.
`Entry[K, V]` is the element type yielded by hash-map traversal. The protocol,
effect behavior, static dispatch rules, and lifetime contract are specified in
[Iteration](iteration.md). Instances are provided for mutable and read-only
slices, fixed arrays, `String`, `Vec[T]`, and `HashMap[K, V]`.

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

This module exports `String`, an owning UTF-8 byte string:

```ryo
type StringError enum {
    AllocationError,
    InvalidRange,
    InvalidUtf8,
    NotFound,
}

func String.new() Self;
func String.from_slice(bytes: []const u8) Self uses {mem.Alloc, effects.Failure[StringError]};
func String.from_validated_slice(bytes: []const u8) Self uses {mem.Alloc, effects.Failure[StringError]};
func String.from_slices(parts: ...[]const u8) Self uses {mem.Alloc, effects.Failure[StringError]};
func String.from_validated_slices(parts: ...[]const u8) Self uses {mem.Alloc, effects.Failure[StringError]};
func String.repeat(bytes: []const u8, count: usize) Self uses {mem.Alloc, effects.Failure[StringError]};
func String.clone(self: Self) Self uses {mem.Alloc, effects.Failure[StringError]};
func String.drop(self: *Self) uses {mem.Alloc};
func String.as_bytes(self: Self) []const u8;
func String.len(self: Self) usize;
func String.is_empty(self: Self) bool;
func String.reserve(self: *Self, additional: usize) uses {mem.Alloc, effects.Failure[StringError]};
func String.byte_at(self: Self, index: usize) option.Option[u8];
func String.append(self: *Self, suffix: []const u8) uses {mem.Alloc, effects.Failure[StringError]};
func String.clear(self: *Self);
func String.starts_with(self: Self, prefix: Self) bool;
func String.ends_with(self: Self, suffix: Self) bool;
func String.index_of(self: Self, needle: Self) option.Option[usize];
func String.contains(self: Self, needle: Self) bool;
func String.substring(self: Self, start: usize, end: usize) Self uses {mem.Alloc, effects.Failure[StringError]};
func String.strip_prefix(self: Self, prefix: Self) Self uses {mem.Alloc, effects.Failure[StringError]};
func String.strip_suffix(self: Self, suffix: Self) Self uses {mem.Alloc, effects.Failure[StringError]};
func String.compare(self: Self, other: Self) i32;
func String.is_ascii(self: Self) bool;
func String.chars(self: Self) []u32 uses {mem.Alloc, effects.Failure[StringError]};
func String.iterate(self: Self) uses {iter.Yield[u32]};
```

`String.new()` creates an empty string without allocating. `from_slice`
validates UTF-8 and copies the bytes into independent storage.
`from_validated_slice` copies bytes without validating them and is only valid
for input already known to be valid UTF-8. `from_slices` validates each input
slice and copies all slices into one independent allocation.
`from_validated_slices` skips validation and is only valid when every input
slice is already known to contain valid UTF-8. Both multi-slice constructors
preserve argument order and perform one result allocation. `clone` makes
another independent copy. NUL is permitted and no NUL terminator is added.
`len()` returns the byte length.
`repeat` validates one input and creates one owned string containing that input
repeated `count` times. Empty input or a zero count produces an empty string.

Fallible operations return their successful values directly and raise
`effects.Failure[StringError]` on error. `from_slice` and `append` raise
`StringError.InvalidUtf8` for malformed UTF-8. String operations translate
`mem.AllocationError` into `StringError.AllocationError`.

`reserve` ensures capacity for additional bytes without changing the length.
`append` validates and copies a UTF-8 suffix after the existing bytes. An empty
suffix is a no-op. Appending the string's own byte view, or a subview of its
initialized bytes, is supported. A failed append leaves the string unchanged.
`clear` sets the length to zero. `drop` releases the allocation and resets that
value to the empty state; calling it again on that reset value is a
no-op. Allocation and release follow
[Allocation](allocation.md), including allocator identity and failure behavior.

Owning storage is a library contract, not a new language ownership rule.
Copying a `String` value does not duplicate its bytes or transfer storage.
Callers must release each allocation exactly once and use `clone` for an
independent owner. A copied value must not be used after the allocation is
freed or invalidated by mutation. Length changes made through one value are not
reflected by another copy. Replacing a live owning value does not release its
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
string. It raises `InvalidRange` unless `start <= end <= len()`, and
`InvalidUtf8` if either endpoint splits an encoded scalar. A valid empty
range allocates nothing. `strip_prefix` and `strip_suffix` remove one matching
prefix or suffix and return an independent copy of the remainder. They raise
`NotFound` on a mismatch.

`String` maintains valid UTF-8 through its constructors and mutation methods.
It implements `iter.Iterable[u32]`. `iterate` emits Unicode scalar values in
byte order and does not allocate a code-point array. `chars` remains the
materializing API for callers that explicitly require an independent `[]u32`.
`chars()` decodes it into a newly allocated slice of Unicode scalar values
(`[]u32`). Its elements are code points, not grapheme clusters. It performs no
normalization. The decoder rejects stray continuation bytes, truncated
sequences, overlong encodings, surrogate values, and values above U+10FFFF;
malformed storage is not constructible through the safe API. Valid input is
converted to a slice of `u32` elements. Empty input returns an empty slice.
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
    write(bytes: []const u8) usize;
    write_all(bytes: []const u8);
}
```

`write` returns the number of bytes accepted by that call, from zero through the
input length. A handler may also abandon the handled computation by raising a
typed failure. Already written bytes need not be rolled back. The handler must
not retain the input slice after the operation completes. `write_all` completes
the entire slice, retrying partial writes. If a write makes no progress before
the slice is complete, the handler raises a typed failure. Writing does not
imply flushing or durable storage.

`Reader.read` returns the number of bytes read, from zero through the supplied
buffer length. For a non-empty buffer, a zero return indicates end-of-file
(EOF). An empty buffer returns zero without determining EOF. A read error raises
a typed failure. `Stdin` implements `Reader`. `Stdout` and `Stderr`
implement `Writer` and write to their respective process streams. `write`
performs one operating-system write and returns its byte count. `write_all`
retries until all bytes are written or raises `Failure[IoError]`, including
`IoError.WriteZero` if the operation makes no progress. Standard streams are
unbuffered by the runtime, so flushing them is unnecessary. `File.flush`
requests the host flush operation after checking that the file is open and
writable. The operating system may still retain data in lower layers.

```ryo
import "std/io";

let count = io.Writer.write("ready\n") |> io.Stdout{};
io.Writer.write("warning\n") |> io.Stderr{};
```

`FixedBuffer` is a non-owning writer into caller-provided byte storage:

```ryo
func FixedBuffer.new(data: []u8) Self;
func FixedBuffer.written(self: Self) []const u8;
```

`FixedBuffer.new` uses caller-provided storage. A write copies as many bytes as
fit and returns that count. It returns zero when no capacity remains.
`write_all` raises `Failure[IoError]` if the buffer fills before the whole slice
is accepted, and the bytes already copied remain in the buffer.
`written` returns a read-only view of the initialized prefix. Mutation of the
buffer or its storage invalidates the view. The buffer does not own or extend
the storage lifetime and performs no allocation.

`FileMode` selects read, write, append, read/write, or read/append access.
`File` implements both `Reader` and `Writer` for file input and output.

The module selects `std/io/platform/posix` on Linux and macOS or
`std/io/platform/windows` on Windows at compile time. These modules implement
file opening, reads, writes, flushing, closing, and standard stream handles
with the host operating system's APIs. The public `File` API is shared across
the platform modules.

```ryo
type IoError enum {
    OsError(i32),
    Closed,
    NotReadable,
    NotWritable,
    WriteZero,
    AllocationFailed,
}

type Reader effect {
    read(buffer: []u8) usize;
}

type FileMode enum { Read, Write, Append, ReadWrite, ReadAppend }
func File.open(path: []const u8, mode: FileMode) Self uses {effects.Failure[IoError]};
func File.close(self: *Self) uses {effects.Failure[IoError]};
func File.flush(self: *Self) uses {effects.Failure[IoError]};
```

`Read` opens an existing file for reading. `Write` creates or truncates a file,
and `Append` creates a file if needed and appends writes. `ReadWrite` creates or
truncates a file for both operations. `ReadAppend` creates a file if needed,
allows reads, and appends writes. A failed open or stream operation raises
`Failure[IoError]`. Opening can raise `AllocationFailed` if the path cannot be
prepared. `Reader.read` returns up to the requested number of bytes, including
a short read. For a non-empty buffer, a zero return indicates EOF. An empty
buffer returns zero without determining EOF. A successful count never exceeds
the buffer length. Read failures raise `Failure[IoError]`. `Writer.write`
returns the byte count from one operating-system write. `Writer.write_all`
retries partial writes and raises `Failure[IoError]` with `IoError.WriteZero`
if no bytes can be written while input remains. `close` is a no-op for an
already closed file. A file does not close automatically when its value
leaves scope, so callers should use `defer file.close()` where appropriate and
handle the declared failure effect.

`BufferedReader` and `BufferedWriter` provide explicit buffering around an
opaque native handle. A reader fills its private byte buffer and exposes
`read` and `read_line`. A writer batches writes until its buffer is full or
`flush` is called. Both types own their buffers and require an explicit
`drop`; `BufferedWriter.flush` must be called before `drop` when buffered bytes
must be delivered.

## `std/fmt`

This module provides compile-time parsed format strings and allocation-free
formatting through `io.Writer`. For `format`, callers install `io.FixedBuffer`
or a value with an `io.Writer` instance through `|>`. `fmt.print` selects
standard output and `fmt.eprint` selects standard error. Formatting through a custom writer
propagates failures from its `write_all` operation.
`fmt.print` and `fmt.eprint` may raise `Failure[io.IoError]` for operating-system
errors:

```ryo
import { Failure } from "std/effects";

type Display interface {
    write(self) uses {io.Writer};
}

const parse(N: usize, S: [N]u8): Spec[N];
func format[N: usize, T: Display](const fmt: [N]u8, args: ...T)
    uses {io.Writer};
func print[N: usize, T: Display](const template: [N]u8, args: ...T);
func eprint[N: usize, T: Display](const template: [N]u8, args: ...T);
```

```ryo
import { Failure } from "std/effects";
import "std/fmt";
import "std/io";

var storage: [64]u8;
var out = io.FixedBuffer.new(storage[..]);
type FormatStatus enum { Complete, Failed, }
let status = {
    fmt.format("name={}, age={}", "Alice", i32(20));
    FormatStatus.Complete;
} |> &out catch {
    Failure.raise(_) => FormatStatus.Failed
};
```

```ryo
import "std/fmt";

fmt.print("name={}, age={}", "Alice", i32(20));
fmt.eprint("warning: {}", "low disk space");
```

`parse` validates a compile-time byte-array format string. A literal or another
compile-time `[N]u8` value supplies the format string; a runtime slice does
not. The grammar accepts `{}` placeholders and the escapes `{{` and `}}`.
Any other brace form, including a format specifier such as `{:x}`, is invalid.
The number of placeholders is bounded only by the format string's length.

`format` calls `parse` at compile time. Callers pass the format string directly,
for example `fmt.format("name={}, age={}", "Alice", i32(20))`.

`format` writes the format's literal bytes and each argument's `Display`
output, in placeholder order, through `Writer.write_all`. Arguments are
supplied as a constrained type pack, so their types are checked at compile time
and different formattable types may be mixed. Malformed format strings and too
few or too many arguments are compile-time errors reported through `compile_error`.
Calling `parse` directly also rejects malformed strings at compile time.
Nested formatting uses the current writer binding; an inner `|>` can select
another destination. `format` returns `()` on normal completion. A writer may
raise another typed error such as `Failure[E]`; callers can handle it with
`catch`, and output written before the error is not rolled back. `format` and
the built-in `Display` instances expose `io.Writer` and do not allocate. Custom
handlers and instances determine their own storage requirements and failure
types.

`fmt.print` formats through `io.Stdout`, and `fmt.eprint` formats through
`io.Stderr`, so callers do not need to install a writer handler. Neither adds a
newline. Their arguments use `Display`, unlike the language's built-in `print`,
which uses structural debug formatting. The built-in `print` is not used by
the standard IO or formatting library.

`Display` instances are provided for `bool`, every built-in integer type,
`[]const u8`, `[]u8`, `[N]u8`, and `String`. Floating-point types, aggregate
types, alignment, base conversion, and positional placeholder syntax are not
provided; user types may implement `Display`.

## `std/vec`

This module exports `Vec[T]`:

```ryo
func Vec.new() Self;
func Vec.from_slice(items: []const T) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func Vec.from_slices(parts: ...[]const T) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func Vec.repeat(items: []const T, count: usize) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func Vec.len(self: Self) usize;
func Vec.capacity(self: Self) usize;
func Vec.is_empty(self: Self) bool;
func Vec.as_slice(self: Self) []const T;
func Vec.as_mut_slice(self: *Self) []T;
func Vec.reserve(self: *Self, additional: usize) uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func Vec.append(self: *Self, items: []const T) uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func Vec.push(self: *Self, value: T) uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func Vec.pop(self: *Self) option.Option[T];
func Vec.truncate(self: *Self, new_len: usize);
func Vec.clear(self: *Self);
func Vec.clone(self: Self) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func Vec.drop(self: *Self) uses {mem.Alloc};
func Vec.iterate(self: Self) uses {iter.Yield[T]};
```

`Vec[T]` owns its storage. `new` is empty and allocation-free. `from_slice`
and `from_slices` copy elements into independent storage. `from_slices`
concatenates all input slices in argument order with one allocation. `as_slice` and
`as_mut_slice` expose the initialized elements. `reserve(n)` ensures room for
at least `len + n` elements. `push` adds one value; `append` copies all supplied
values; `pop` removes and returns the last value, or
`Option.None` when empty. `truncate` lowers the length when requested, and
`clear` sets the length to zero while retaining capacity. These operations do
not run destructors for truncated elements.
`repeat` creates one vector containing `count` copies of `items`. Empty input or
a zero count produces an empty vector. If the repeated size does not fit in
`usize`, it raises `effects.Failure[mem.AllocationError]` with
`AllocationError.Overflow`.

`append` supports a source slice that aliases the vector, including when growth
occurs. `reserve`, `push`, `append`, `from_slice`, and `clone` raise
`effects.Failure[mem.AllocationError]` when size arithmetic overflows. A failed
operation leaves the vector unchanged. Zero-sized element vectors can have a
nonzero length without requiring storage. `drop` releases the owned storage
and resets the value to the empty state.

`Vec[T]` implements `iter.Iterable[T]` and emits its initialized elements in
index order. The traversal borrows the vector for the duration of `iterate`.

As with `String`, this is a library resource contract, not compiler-enforced
ownership. Copying a `Vec` does not duplicate its elements; use `clone` for
independent storage. The caller must release each allocation exactly once and
must not use a copied value after storage is released or invalidated by
mutation. Growth and release must use the same underlying `Alloc` instance.
No automatic destructor or implicit allocation is provided.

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
`DefaultHasher` type:

```ryo
type Hasher interface {
    finish(*const self) u64;
    write(*self, bytes: []const u8);
}

type Hash interface {
    hash[H: Hasher](self, state: *H);
}

func DefaultHasher.new() Self;
```

`DefaultHasher` provides a deterministic 64-bit hash. `write` incorporates the
supplied bytes in order, independently of how the input is divided across write
calls. `finish` returns the current hash without modifying the hasher, so
additional writes continue from the same state. The exact hash values are an
implementation detail and may change between language releases.

`Hash` instances are provided for `bool`, `i8`, `i16`, `i32`, `i64`, `u8`,
`u16`, `u32`, `u64`, `isize`, and `usize`, as well as arrays and slices whose
element type implements `Hash`.

`[N]T`, `[]T`, and `[]const T` implement `Hash` when `T: Hash`. Hashes depend
on sequence contents and boundaries rather than addresses. Arrays and slices
with equal contents and element types produce equal hash values.

`DefaultHasher` is intended for ordinary hash-table use. It is not
collision-resistant and is unsuitable for security-sensitive hashing.

## `std/collections/hashmap`

`HashMap[K, V]` stores one value per key. Keys must implement
[`hash.Hash`](#stdhash) and support equality with other keys of the same type.
Equal keys must hash identically. Keys must retain their equality and hash
behavior while stored in the map.

```ryo
func HashMap.new() Self;
func HashMap.len(self: Self) usize;
func HashMap.capacity(self: Self) usize;
func HashMap.is_empty(self: Self) bool;
func HashMap.reserve(self: *Self, additional: usize) uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func HashMap.insert(self: *Self, key: K, value: V) option.Option[V] uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func HashMap.get(self: Self, key: K) option.Option[V];
func HashMap.contains_key(self: Self, key: K) bool;
func HashMap.remove(self: *Self, key: K) option.Option[V];
func HashMap.clear(self: *Self);
func HashMap.drop(self: *Self) uses {mem.Alloc};
func HashMap.iterate(self: Self) uses {iter.Yield[Entry[K, V]]};
```

`new` creates an empty map without allocating. `insert` returns `None` for a
new key and `Some(previous)` when replacing a value. Replacement preserves the
length and capacity. `get` and `remove` return `Some(value)` for a present key
and `None` for an absent key. Only `remove` deletes the entry.

`capacity()` reports the current capacity measured in map slots. `reserve(n)`
ensures room for at least `len() + n` entries. If the required capacity or
allocation size cannot be represented, `reserve` and `insert` raise
`effects.Failure[mem.AllocationError]` with
`mem.AllocationError.Overflow`. A failed operation leaves the map unchanged.

`clear` removes all entries and retains capacity. `drop` releases owned storage
and resets the map. Use the same allocator for growth and release. Copying a map
does not duplicate its entries' storage, so the copies must not be used
independently after either copy is mutated or dropped. Callers remain
responsible for any resources owned by keys or values.

`HashMap[K, V]` implements `iter.Iterable[Entry[K, V]]`. Traversal emits
each live entry once. Entry order follows the map's current storage layout and
is not part of the map contract.

## `std/random`

This module provides deterministic, non-cryptographic pseudorandom numbers:

```ryo
type Random effect {
    next_u64() u64;
}

type SplitMix64 struct { state: u64 }
func SplitMix64.new(seed: u64) Self;

func random_bool() bool uses {Random};
func random_u32() u32 uses {Random};
func random_bounded(upper_bound: u64) u64 uses {Random};
```

`SplitMix64.new(seed)` initializes `state` to the supplied seed. Every `u64`
seed, including zero, is valid. `SplitMix64` advances its state on each
`Random.next_u64` operation.

Equal seeds and equal draw sequences produce equal outputs across targets.
Copying a generator copies its current state into an independent stream.
Saving and restoring `state` reproduces subsequent outputs; assigning a new
seed to `state` restarts the sequence from that seed. Seed selection is explicit.
The generator does not require external entropy.

`random_bool` and `random_u32` derive their result from one `u64` draw.
`random_bounded(n)` returns a value in `[0, n)` and avoids modulo bias when the
handler supplies uniformly distributed words. A zero bound invokes `panic()`
before drawing a word. Every successful bounded call consumes at least one
word, including when `n` is one; it may consume additional words. A custom
handler that never supplies a usable word causes the call to continue sampling
indefinitely.

These APIs are intended for simulation, randomized algorithms, and reproducible
tests. Cryptographic randomness requires a separate secure random source.

## `std/time`

This module provides durations, wall-clock Unix timestamps, monotonic instants,
and sleeping:

```ryo
type Duration struct { private nanos: u64, }
func Duration.from_nanos(value: u64) Self;
func Duration.from_micros(value: u64) Self;
func Duration.from_millis(value: u64) Self;
func Duration.from_secs(value: u64) Self;
func Duration.as_nanos(self: Self) u64;
func Duration.as_micros(self: Self) u64;
func Duration.as_millis(self: Self) u64;
func Duration.as_secs(self: Self) u64;
func Duration.checked_add(self: Self, other: Self) Option[Duration];
func Duration.checked_sub(self: Self, other: Self) Option[Duration];
func Duration.less_than(self: Self, other: Self) bool;

type Instant struct { private nanos: u64, }
func Instant.from_nanos(value: u64) Self;
func Instant.as_nanos(self: Self) u64;
func Instant.duration_since(self: Self, earlier: Self) Duration;
func Instant.checked_duration_since(self: Self, earlier: Self) Option[Duration];
func Instant.checked_add(self: Self, duration: Duration) Option[Instant];
func Instant.is_before(self: Self, other: Self) bool;

type Timestamp struct { private unix_nanos: i64, }
func Timestamp.from_unix_nanos(value: i64) Self;
func Timestamp.as_unix_nanos(self: Self) i64;
func Timestamp.duration_since(self: Self, earlier: Self) Duration;
func Timestamp.checked_duration_since(self: Self, earlier: Self) Option[Duration];
func Timestamp.checked_add(self: Self, duration: Duration) Option[Timestamp];
func Timestamp.is_before(self: Self, other: Self) bool;

type WallClock effect {
    now() Timestamp;
}

type SystemClock struct {}

type MonotonicClock effect {
    now() Instant;
}

type Sleep effect {
    sleep(duration: Duration);
}
```

All three representations use nanoseconds as their unit. This specifies the
API unit and does not promise nanosecond hardware precision. `Duration` stores a
nonnegative length and its maximum is about 584 years. Unit conversion
constructors panic on multiplication overflow. The `as_micros`, `as_millis`,
and `as_secs` accessors discard the fractional part. Checked arithmetic returns
`Option` instead of using integer wraparound. `Duration`, `Instant`, and
`Timestamp` implement `std/ops.Eq` by comparing their stored nanosecond values.

`Timestamp` stores signed nanoseconds since 1970-01-01 00:00:00 UTC under the
POSIX time convention and does not represent leap seconds separately. It
accepts times before the epoch. The `i64` representation limits the supported
range to approximately 1677 through 2262. `as_unix_nanos()` returns the exact
stored value.

`Instant` stores a monotonic reading. Its origin has no calendar meaning and it
cannot be converted to a `Timestamp`. `duration_since` returns the elapsed
duration and saturates to zero when the readings are in reverse order.
`checked_duration_since` returns `None` for that case. `checked_add` returns
`None` on overflow. Applications must compare instants from the same monotonic
clock domain.

`Timestamp.duration_since` has the same saturating-to-zero behavior, while
`Timestamp.checked_duration_since` preserves the reverse-order indication.

`SystemClock` implements `WallClock`, `MonotonicClock`, and `Sleep`. Its
monotonic readings share one clock domain within a process, do not decrease,
and may be equal. The system wall clock can move forward or backward when
adjusted, so elapsed time must use `MonotonicClock`.

`SystemClock` must be installed explicitly. It requires no `Alloc` handler. If
reading the clock fails or its timestamp cannot be represented in `i64`, the
process terminates as with `panic()`. Custom `WallClock` handlers follow the
ordinary effect and handler rules.

`Sleep.sleep(duration)` blocks the current execution thread until at least the
requested duration has elapsed and may return later. A zero duration completes
immediately and does not promise to yield the thread. Interrupted system calls
are retried internally. Long waits may be split into multiple platform calls.
If the platform clock or wait facility fails, the implementation calls
`panic()`. Monotonic clock behavior during system suspend is platform-defined.

A timestamp can initialize a pseudorandom generator:

```ryo
import "std/time";
import "std/random";

func main() {
    let timestamp = time.WallClock.now() |> time.SystemClock{};
    let seed = u64(timestamp.as_unix_nanos());
    rng := random.SplitMix64.new(seed);
    print(random.Random.next_u64() |> rng);
}
```

The conversion follows ordinary integer conversion rules, including for
negative timestamps. Time-derived seeds are predictable and may repeat; they
provide neither unique seeds nor cryptographic entropy.

## `std/mem`

This module exports the byte-level `Alloc` effect, `ArenaAlloc`, the `HeapAlloc` handler
type, the `AllocationError` enum, and the generic `alloc`, `free`, `zero_bytes`,
and `copy` functions:

```ryo
type Alloc effect {
    alloc(size: usize, alignment: usize) *u8;
    free(pointer: *u8);
}

type AllocationError enum {
    Overflow,
}

func alloc[T](count: usize) []T uses {Alloc, effects.Failure[AllocationError]};
func free[T](items: []T) uses {Alloc};
func zero_bytes(bytes: []u8);
func copy[T](destination: []T, source: []const T) usize;
type ArenaAlloc struct { ... }
func ArenaAlloc.new(chunk_size: usize) Self;
func ArenaAlloc.alloc[T](self: *Self, count: usize) []T
    uses {Alloc, effects.Failure[AllocationError]};
func ArenaAlloc.reset(self: *Self);
func ArenaAlloc.drop(self: *Self) uses {Alloc};
```

`zero_bytes` sets every byte in its slice to zero. An empty slice performs no
memory access.

`copy` transfers the common prefix of the source and destination slices and
returns the number of elements copied. It supports overlapping regions and
does not allocate or require an `Alloc` handler. A zero-sized element type and
an empty common prefix perform no memory access. The source elements and
writable destination range must be valid, and the byte size of the copied
prefix must be representable; the ordinary slice validity rules apply.

`HeapAlloc` values provide the process-wide default heap allocator through
the `Alloc` handler. Allocation sizes, alignment,
zero-sized element handling, overflow reporting, and release requirements are
specified in [Allocation](allocation.md). The native ABI and runtime failure
behavior are specified in [Runtime](runtime.md#allocation). Slice construction
and pointer validity are specified in [Pointers and Slices](pointers-and-slices.md).

`ArenaAlloc` serves typed slices from linked chunks supplied by the active
`Alloc` handler. Each chunk is aligned for the first type placed in it.
The arena rounds each offset up to the requested alignment and scans retained
chunks for sufficient alignment and space before appending a chunk.
Empty and zero-sized requests consume no storage. Size overflow raises
`Failure[AllocationError]` before requesting storage.
`reset` keeps chunks for reuse and invalidates
all slices returned before the reset. `drop` releases every chunk. Arena
allocation never individually frees an item, so it is intended for values with
a shared lifetime.

## `std/testing`

Assertions use `std.effects.Failure[()]`. This module exports two assertion
functions:

```ryo
func expect(condition: bool) uses {effects.Failure[()]};
func expect_eq[E: Eq[T], T](expected: E, actual: T) uses {effects.Failure[()]};
```

Assertion behavior, equality requirements, failure metadata, and runner
reporting are specified in [Testing](testing.md).

## `std/env`

`std/env` exposes the native argument vector captured by the generated program
entry point through the common `std/iter` traversal protocol:

```ryo
type Args struct { private values: []const *const ffi.c_char, }
func args() Args;
instance iter.Iterable[[]const u8] for Args;
```

`args()` starts at the executable name when the host supplies one. Each
emitted byte slice borrows the corresponding native argument string and remains
valid for the process lifetime. Traversing an `Args` value emits all arguments
in order.

## `std/process`

`std/process` separates process capability from command configuration. `Process`
is a lexically handled effect, so an operating-system backend and a test
backend can implement the same operations:

```ryo
type Process effect {
    spawn(config: ProcessConfig) ProcessHandle;
    wait(handle: ProcessHandle) ExitStatus;
    try_wait(handle: ProcessHandle) Option[ExitStatus];
    suspend wait_with_output(handle: ProcessHandle) Output;
    kill(handle: ProcessHandle);
    detach(handle: ProcessHandle);
    exit(code: i32) noreturn;
}

type OsProcess struct {}
type Command struct { /* configuration fields are private */ }
type Child struct { /* process handle and cached status are private */ }
type Pipe struct { /* one standard stream endpoint, private state */ }
func ProcessHandle.from_token(value: i32) ProcessHandle;

func Command.new(program: []const u8) Command;
func Command.arg(self: *Self, value: []const u8);
func Command.env(self: *Self, name: []const u8, value: []const u8);
func Command.current_dir(self: *Self, value: []const u8);
func Command.spawn(self: *Self) Child uses {Process};
func Command.status(self: *Self) ExitStatus uses {Process};
func Command.output(self: *Self) Output
    uses {Process, mem.Alloc, effects.Failure[ProcessError], effects.Failure[mem.AllocationError]};
func Child.wait(self: *Self) ExitStatus uses {Process};
func Child.try_wait(self: *Self) Option[ExitStatus] uses {Process};
func Child.wait_with_output(self: *Self) Output
    uses {Process, mem.Alloc, effects.Failure[ProcessError], effects.Failure[mem.AllocationError]};
func Child.kill(self: *Self) uses {Process};
func Child.detach(self: *Self) uses {Process};
func Child.stdin(self: *Self) *Pipe;
func Child.stdout(self: *Self) *Pipe;
func Child.stderr(self: *Self) *Pipe;
func Pipe.is_open(self: *Self) bool;
func Pipe.close(self: *Self) uses {effects.Failure[io.IoError]};
func exit(code: i32) noreturn;
type ExitKind enum { Exited(i32), Signaled(i32), Unknown, }
type ExitStatus struct { private kind: ExitKind, }
func ExitStatus.success(self: Self) bool;
func ExitStatus.code(self: Self) Option[i32];
func ExitStatus.signal(self: Self) Option[i32];
type Output struct { stdout: vec.Vec[u8], stderr: vec.Vec[u8], status: ExitStatus, }
```

`Command` only stores configuration. `spawn` is the first operation that can
create an operating-system process. `Child` owns the opaque process handle and
its optional standard stream endpoints. `Child.wait` caches its result, and later
waits return the cached status. `Child.wait_with_output` consumes its pipe
endpoints, closes piped stdin, drains stdout and stderr concurrently, and caches
the returned status. `try_wait` returns `None` while the child is
running. A nonzero exit code is ordinary process data and does not become a
`Failure[ProcessError]`. Operating-system failures are mapped by `OsProcess` to
`Failure[ProcessError]`. The POSIX and Windows backends support inherited,
null-device, and manually consumed `Piped` standard streams on Linux, macOS,
and Windows. `std/process/process.ryo` calls the selected platform module
directly and uses its result types without a second result layer.
`Process.wait_with_output` is a
suspending typed operation for draining a child whose output streams are pipes.
The operating-system provider drains both native streams concurrently until
EOF, waits for process termination, converts its private task result into
`Output`, and resumes the operation. `Command.output` forces stdin to the null
device and stdout and stderr to pipes, then delegates through
`Child.wait_with_output`. Concurrent draining prevents a child that writes
heavily to both streams from deadlocking on a full pipe. POSIX `detach` starts a
background reaper so a detached child does not remain a zombie, and Windows
uses a background wait thread. Other targets fail compilation through the
module's conditional platform branch.

## `std/path`

`std/path` provides an owning `Path` value and allocation-owning path helpers
over UTF-8 byte slices:

```ryo
type Path struct { private value: string.String, }
func Path.from_slice(bytes: []const u8) Path;
func Path.as_bytes(self: Self) []const u8;
func Path.is_empty(self: Self) bool;
func Path.is_absolute(self: Self) bool;
func Path.join(self: Self, right: Self) Path;
func Path.basename(self: Self) Path;
func Path.dirname(self: Self) Path;
func Path.extension(self: Self) Path;
func Path.drop(self: *Self);
```

The helpers copy their results into `String` values and use `/` when joining
relative components. Both `/` and `\\` are recognized as separators.

## `std/fs`

`std/fs` wraps directory and basic filesystem operations without exposing
platform handles:

```ryo
func open(path: []const u8) Dir uses {mem.Alloc, effects.Failure[FsError]};
func Dir.next(self: *Self) option.Option[DirEntry]
    uses {mem.Alloc, effects.Failure[FsError]};
func Dir.close(self: *Self) uses {mem.Alloc, effects.Failure[FsError]};
func kind(path: []const u8) PathKind
    uses {mem.Alloc, effects.Failure[FsError]};
func exists(path: []const u8) bool
    uses {mem.Alloc, effects.Failure[FsError]};
func is_file(path: []const u8) bool
    uses {mem.Alloc, effects.Failure[FsError]};
func is_dir(path: []const u8) bool
    uses {mem.Alloc, effects.Failure[FsError]};
func create_dir(path: []const u8) uses {mem.Alloc, effects.Failure[FsError]};
func remove(path: []const u8) uses {mem.Alloc, effects.Failure[FsError]};
func rename(source: []const u8, destination: []const u8)
    uses {mem.Alloc, effects.Failure[FsError]};
```

`EntryKind` identifies directory entries as directories, regular files, or
other entries. `PathKind` is returned by `kind` and additionally distinguishes
missing paths. `std/fs/platform/posix` supplies the Linux and macOS
implementation, while `std/fs/platform/windows` supplies the Windows
implementation. Compile-time selection keeps platform APIs out of the shared
filesystem operations.

Directory entries own their `String` names. Callers release each name and close
the directory explicitly. `exists` returns false for a missing path and
propagates other operating-system failures.

## `std/collections/hashset`

`HashSet[K]` is an open-addressed set built on `std/collections/hashmap`:

```ryo
func HashSet.new() Self;
func HashSet.len(self: Self) usize;
func HashSet.is_empty(self: Self) bool;
func HashSet.contains(self: Self, key: K) bool;
func HashSet.insert(self: *Self, key: K) bool;
func HashSet.remove(self: *Self, key: K) bool;
func HashSet.clear(self: *Self);
func HashSet.drop(self: *Self) uses {mem.Alloc};
```

Keys must implement `hash.Hash`. `insert` and `remove` report whether the set
changed, and allocation failures use `Failure[mem.AllocationError]`.

## `std/algo`

The `timsort` and `stable_sort` functions in `std/algo` perform stable in-place
sorting:

```ryo
func timsort[T](items: []T, less: func (T, T) bool)
    uses {mem.Alloc, effects.Failure[mem.AllocationError]};
func stable_sort[T](items: []T, less: func (T, T) bool)
    uses {mem.Alloc, effects.Failure[mem.AllocationError]};
```

The implementation extends short runs with insertion sort and merges them with
the left item selected on comparator equality, preserving input order for
equivalent values.

## Module Availability

An unavailable `std/...` module is a compile-time error. Standard library
public declarations follow the same module and visibility rules as user modules.

## `std/sys` and `std/target`

`std/sys` provides read-only compilation target constants through `sys.target`.
It is a compiler-generated virtual module available without a standard library
source installation. `std/target` is a physical module defining the `Arch`, `Os`,
`Abi`, and `Vendor` enums. Their complete interfaces and identifiers are defined
in [Conditional Compilation](conditional-compilation.md).
