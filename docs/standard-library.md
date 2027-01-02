# Ryo Standard Library

The standard library is a set of modules supplied by the active Ryo toolchain.
This document lists their exported declarations and behavior. Standard library
modules use the ordinary type, function, enum, effect, and visibility rules.
API listings use `;` in place of function bodies and may omit private members.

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
pub type Task[T] struct {
    id_value: u64,
    signature_value: u64,

    pub func id(self: Self) u64;
}

pub func suspend_current[T]() T;
pub func current_task[T]() Task[T];
pub func complete[T](task: Task[T], value: T) bool;
pub func cancel[T](task: Task[T]) bool;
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
pub const is_signed(T): bool;
pub const is_unsigned(T): bool;
pub const is_integer(T): bool;
pub const is_array(T): bool;
pub const is_slice(T): bool;
pub const is_pointer(T): bool;
```

The integer predicates recognize the built-in signed and unsigned integer
types. The aggregate predicates recognize arrays, slices, and writable pointer
types.

## `std/limits`

This module provides named integer bounds for code that must express exact
representation limits:

```ryo
pub const max(T): T;
pub const min(T): T;
```

The constants are derived from the selected integer type and avoid repeating
large decimal literals. `max(T)` and `min(T)` return the bounds for either a
signed or unsigned integer type. Unsigned types have a minimum of zero.

## `std/ffi/cstring`

This module exports an owning, NUL-terminated byte string for C interoperation.

```ryo
pub type CString struct {
    pub func from_slice(bytes: []const u8) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func as_ptr(self: Self) *const ffi.c_char;
    pub func as_bytes(self: Self) []const u8;
    pub func len(self: Self) usize;
    pub func is_empty(self: Self) bool;
    pub func clone(self: Self) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func drop(self: *Self) uses {mem.Alloc};
}
```

`from_slice` copies the input and appends one NUL byte. `as_bytes` and `len`
exclude that final terminator. Embedded NUL bytes are retained, so C functions
that accept a NUL-terminated string observe only the prefix before the first
embedded NUL. `as_ptr` is borrowed from the value and remains valid until its
storage is freed. `clone` creates an independent copy. `drop` releases the
allocation. As with other owning library values, callers must use the same
allocator for allocation and release and must not use the value after `drop`.

## `std/result`

`Result[T, E]` is a generic enum that holds either a successful value or an
error.

```ryo
pub type Result[T, E] enum {
    Ok(T),
    Err(E),

    pub func is_ok(self: Self) bool;
    pub func is_err(self: Self) bool;
}
```

`is_ok()` returns `true` only for `Ok(value)`. `is_err()` returns `true` only
for `Err(err)`. Both methods inspect the variant without comparing the
payload. For example, `Ok(0)` and `Err(0)` give opposite answers even when
both payloads have the same type.

## `std/effects`

This module exports the generic `Failure[E]` error type:

```ryo
pub type Failure[E] error {
    pub raise(err: E);
}
```

`Failure[E]` declares a typed error operation. Calls participate in the
ordinary `uses` row and may be handled with `catch`. The compiler assigns no
special behavior to the `Failure` name.

## `std/iter`

This module defines the common traversal protocol:

```ryo
pub type Yield[T] effect {
    pub emit(value: T);
}

pub type Entry[K, V] struct {
    pub key: K,
    pub value: V,
}

pub type Iterable[T] interface {
    pub iterate(self) uses {Yield[T]};
}
```

An `Iterable[T]` implementation produces values by calling `Yield[T].emit`.
`Entry[K, V]` is the element type yielded by hash-map traversal. The protocol,
effect behavior, static dispatch rules, and lifetime contract are specified in
[Iteration](iteration.md). Instances are provided for mutable and read-only
slices, fixed arrays, `String`, `Vec[T]`, and `HashMap[K, V]`.

## `std/option`

`Option[T]` represents a value that may be absent.

```ryo
pub type Option[T] enum {
    Some(T),
    None,

    pub func is_some(self: Self) bool;
    pub func is_none(self: Self) bool;
}
```

With `import "std/option";`, the variants are `option.Option.Some(value)` and
`option.Option.None`. `is_some()` returns `true` for every `Some(value)`,
including `Some(false)` and `Some(0)`. `is_none()` returns `true` only for
`None`. Use `if value case option.Option.Some(item)` to access the payload.

## `std/unicode`

This module contains reusable UTF-8 scalar operations for byte slices:

```ryo
pub type Utf8Decode struct {
    pub value: u32,
    pub width: usize,
    pub valid: bool,
}

pub const scalar_width(N: usize, S: [N]u8, index: usize, end: usize): usize;
pub const scalar_value(N: usize, S: [N]u8, index: usize, end: usize): u32;
pub func decode_at(bytes: []const u8, index: usize) Utf8Decode;
pub func is_ascii(bytes: []const u8) bool;
pub func encode_scalar(value: u32, output: *[4]u8) usize;
pub func scalar_count(bytes: []const u8) usize;
pub func prefix_byte_length(bytes: []const u8, scalar_limit: usize) usize;
```

`scalar_width` and `scalar_value` are compile-time helpers for a bounded byte
array. They return zero for malformed or incomplete input. `is_ascii` reports
whether every byte is ASCII. `decode_at` returns
`valid = false` for an out-of-range index, malformed sequence, or incomplete
sequence. On success, `value` is one Unicode scalar
value and `width` is its encoded byte length. `encode_scalar` writes a valid
scalar to the supplied four-byte array and returns the number of bytes written.
It returns zero for surrogate values and values above U+10FFFF. The count and
prefix helpers require valid UTF-8 and panic on malformed bytes. They count
Unicode scalar values, without grapheme segmentation or normalization.

`std/string` uses these routines when decoding text, and `std/fmt` uses them
for text width, precision, and fill-character encoding.

## `std/string`

This module exports `String`, an owning UTF-8 byte string:

```ryo
pub type StringError enum {
    AllocationError,
    InvalidRange,
    InvalidUtf8,
    NotFound,
}

pub type String struct {
    pub func new() Self;
    pub func from_slice(bytes: []const u8) Self uses {mem.Alloc, effects.Failure[StringError]};
    pub func from_validated_slice(bytes: []const u8) Self uses {mem.Alloc, effects.Failure[StringError]};
    pub func from_slices(parts: ...[]const u8) Self uses {mem.Alloc, effects.Failure[StringError]};
    pub func from_validated_slices(parts: ...[]const u8) Self uses {mem.Alloc, effects.Failure[StringError]};
    pub func repeat(bytes: []const u8, count: usize) Self uses {mem.Alloc, effects.Failure[StringError]};
    pub func clone(self: Self) Self uses {mem.Alloc, effects.Failure[StringError]};
    pub func drop(self: *Self) uses {mem.Alloc};
    pub func as_bytes(self: Self) []const u8;
    pub func len(self: Self) usize;
    pub func is_empty(self: Self) bool;
    pub func reserve(self: *Self, additional: usize) uses {mem.Alloc, effects.Failure[StringError]};
    pub func byte_at(self: Self, index: usize) option.Option[u8];
    pub func append(self: *Self, suffix: []const u8) uses {mem.Alloc, effects.Failure[StringError]};
    pub func clear(self: *Self);
    pub func starts_with(self: Self, prefix: Self) bool;
    pub func ends_with(self: Self, suffix: Self) bool;
    pub func index_of(self: Self, needle: Self) option.Option[usize];
    pub func contains(self: Self, needle: Self) bool;
    pub func substring(self: Self, start: usize, end: usize) Self uses {mem.Alloc, effects.Failure[StringError]};
    pub func strip_prefix(self: Self, prefix: Self) Self uses {mem.Alloc, effects.Failure[StringError]};
    pub func strip_suffix(self: Self, suffix: Self) Self uses {mem.Alloc, effects.Failure[StringError]};
    pub func compare(self: Self, other: Self) i32;
    pub func is_ascii(self: Self) bool;
    pub func chars(self: Self) []u32 uses {mem.Alloc, effects.Failure[StringError]};
}

instance iter.Iterable[u32] for String {
    func iterate(self: Self) uses {iter.Yield[u32]};
}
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
normalization. The shared decoder in [`std/unicode`](#stdunicode) rejects stray continuation
bytes, truncated sequences, overlong encodings, surrogate values, and values
above U+10FFFF;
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
pub type Writer effect {
    pub write(bytes: []const u8) usize;
    pub write_all(bytes: []const u8);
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
pub type FixedBuffer struct {
    pub func new(data: []u8) Self;
    pub func written(self: Self) []const u8;
}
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
pub type IoError enum {
    OsError(i32),
    Closed,
    NotReadable,
    NotWritable,
    WriteZero,
    AllocationFailed,
}

pub type Reader effect {
    pub read(buffer: []u8) usize;
}

pub type FileMode enum { Read, Write, Append, ReadWrite, ReadAppend }

pub type File struct {
    pub func open(path: []const u8, mode: FileMode) Self uses {effects.Failure[IoError]};
    pub func close(self: *Self) uses {effects.Failure[IoError]};
    pub func flush(self: *Self) uses {effects.Failure[IoError]};
}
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
formatting through `io.Writer`. `fmt.write` writes to the active writer binding.
Callers can install `io.FixedBuffer` or a value with an `io.Writer` instance
through `|>`. `fmt.print` selects
standard output and `fmt.eprint` selects standard error. Formatting through a custom writer
propagates failures from its `write_all` operation.
`fmt.print` and `fmt.eprint` may raise `Failure[io.IoError]` for operating-system
errors:

```ryo
import { Failure } from "std/effects";

pub type Display interface {
    pub format(self, f: *Formatter) uses {io.Writer};
}

pub const parse(N: usize, S: [N]u8): Spec[N];
pub type Formatter struct {
    pub func new() Self;
    pub func width(self: *const Self) usize;
    pub func alignment(self: *const Self) Alignment;
    pub func fill(self: *const Self) u32;
    pub func precision(self: *const Self) option.Option[usize];
    pub func radix(self: *const Self) u8;
    pub func zero_pad(self: *const Self) bool;
}
pub func write_text(f: *Formatter, text: []const u8) uses {io.Writer};
pub func write[N: usize, T: Display](f: *Formatter, const template: [N]u8, args: ...T) uses {io.Writer};
pub func format[N: usize, T: Display](const template: [N]u8, args: ...T) uses {io.Writer};
pub func print[N: usize, T: Display](const template: [N]u8, args: ...T);
pub func eprint[N: usize, T: Display](const template: [N]u8, args: ...T);
```

```ryo
import { Failure } from "std/effects";
import "std/fmt";
import "std/io";

var storage: [64]u8;
var out = io.FixedBuffer.new(storage[..]);
type FormatStatus enum { Complete, Failed, }
let status = {
    var formatter = fmt.Formatter.new();
    fmt.write(&formatter, "name={}, age={}", "Alice"[..], i32(20));
    FormatStatus.Complete;
} |> &out catch {
    Failure.raise(_) => FormatStatus.Failed
};
```

```ryo
import "std/fmt";

fmt.print("name={}, age={}", "Alice"[..], i32(20));
fmt.eprint("warning: {}", "low disk space"[..]);
```

`parse` validates a compile-time byte-array format string. A literal or another
compile-time `[N]u8` value supplies the format string; a runtime slice does
not. The grammar accepts `{}` placeholders and the escapes `{{` and `}}`.
Format specifiers accept at most one alignment marker (`<`, `>`, `^`), optionally
preceded by one Unicode fill character. In `{:<<5}` the first `<` is the fill
and the second selects left alignment. A second alignment after a fill and
alignment pair, as in `{:*<>5}`, is invalid.

The remaining options, in order, are a zero-padding flag, width, precision,
and an integer radix type (`b`, `o`, `d`, or `x`). Integer precision sets the
minimum digit count and disables the zero-padding flag even when the value
already has enough digits. The field uses the specified fill or a space.
For example, `{:08.5}` formats `-42` as `  -00042`.

Byte slices are written verbatim. Fixed arrays are formatted as
`[v0, v1, ...]` when their element type implements `Display`, including
`[N]u8`. The array's format specification does not pad or truncate its
brackets or separators. Each element is formatted with the default
specification. Text width and precision
count Unicode scalar values, treating each malformed byte as one unit and
preserving its value. Truncation never splits a valid UTF-8 character.
Floating-point values use six fractional digits by default, and a precision specifier selects
the number of fractional digits for `f32`, `f64`, and `f128` values.
The number of placeholders is bounded only by the format string's length.

`write` calls `parse` at compile time. Callers create a `Formatter` and pass it
with the format string, for example `fmt.write(&formatter, "name={}, age={}",
"Alice", i32(20))`.

Custom `Display` implementations can query the active specification through
`width`, `alignment`, `fill`, `precision`, `radix`, and `zero_pad`. The
`write_text` helper applies the active width, alignment, fill, and text
precision to a UTF-8 byte slice. A custom implementation can render its value
into a temporary buffer and pass that slice to `write_text`.

`write` writes the format's literal bytes and each argument's `Display`
output, in placeholder order, through `Writer.write_all`. Arguments are
supplied as a constrained type pack, so their types are checked at compile time
and different formattable types may be mixed. Malformed format strings and too
few or too many arguments are compile-time errors reported through `compile_error`.
Calling `parse` directly also rejects malformed strings at compile time.
Nested formatting uses the current writer binding; an inner `|>` can select
another destination. `write` returns `()` on normal completion. A writer may
raise another typed error such as `Failure[E]`; callers can handle it with
`catch`, and output written before the error is not rolled back. `write` and
the built-in `Display` instances expose `io.Writer` and do not allocate.
`Formatter` stores mutable formatting state and has no IO operations. Custom
handlers and instances determine their own storage requirements and failure
types.

`fmt.format` creates a fresh `Formatter` and calls `fmt.write` to send the
formatted bytes to the active `io.Writer`. Use `fmt.write` directly when you
already have a formatter, such as the one passed to `Display.format`.

`fmt.print` formats through `io.Stdout`, and `fmt.eprint` formats through
`io.Stderr`, so callers do not need to install a writer handler. Neither adds a
newline. Their arguments use the `Display` interface. The standard IO and formatting
library do not depend on compiler-provided output operations.

`Display` instances are provided for `bool`, every built-in integer type,
`f32`, `f64`, `f128`, byte slices, `[N]T` when `T` implements `Display`,
and `String`. User types may implement `Display` by calling `fmt.write`
with the supplied `Formatter`.

## `std/vec`

This module exports `Vec[T]`:

```ryo
pub type Vec[T] struct {
    pub func new() Self;
    pub func from_slice(items: []const T) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func from_slices(parts: ...[]const T) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func repeat(items: []const T, count: usize) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func len(self: Self) usize;
    pub func capacity(self: Self) usize;
    pub func is_empty(self: Self) bool;
    pub func as_slice(self: Self) []const T;
    pub func as_mut_slice(self: *Self) []T;
    pub func reserve(self: *Self, additional: usize) uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func append(self: *Self, items: []const T) uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func push(self: *Self, value: T) uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func pop(self: *Self) option.Option[T];
    pub func truncate(self: *Self, new_len: usize);
    pub func clear(self: *Self);
    pub func clone(self: Self) Self uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func drop(self: *Self) uses {mem.Alloc};
}

instance[T] iter.Iterable[T] for Vec[T] {
    func iterate(self: Self) uses {iter.Yield[T]};
}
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
`*const T`. One tuple instance covers every arity, including `()`. Each
component must implement `Eq` for its own type. Comparison stops at the
first unequal component and returns true for the empty tuple. Generic array
and slice instances (`[N]T`, `[]T`, and `[]const T`) implement `Eq[[N]T]`,
`Eq[[]T]`, and `Eq[[]const T]`, respectively, and require `T: Eq[T]`; they
compare contents in index order, stopping at the first difference. Slices
first compare their lengths. No instances are automatically derived for
user-defined types.

## `std/hash`

This module exports the `Hash` and `Hasher` interfaces and the concrete
`DefaultHasher` type:

```ryo
pub type Hasher interface {
    pub finish(*const self) u64;
    pub write(*self, bytes: []const u8);
}

pub type Hash interface {
    pub hash[H: Hasher](self, state: *H);
}

pub type DefaultHasher struct {
    pub func new() Self;
}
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
pub type HashMap[K: hash.Hash, V] struct {
    pub func new() Self;
    pub func len(self: Self) usize;
    pub func capacity(self: Self) usize;
    pub func is_empty(self: Self) bool;
    pub func reserve(self: *Self, additional: usize) uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func insert(self: *Self, key: K, value: V) option.Option[V] uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func get(self: Self, key: K) option.Option[V];
    pub func contains_key(self: Self, key: K) bool;
    pub func remove(self: *Self, key: K) option.Option[V];
    pub func clear(self: *Self);
    pub func drop(self: *Self) uses {mem.Alloc};
    pub func keys(self: Self) uses {iter.Yield[K]};
}

instance[K: hash.Hash, V] iter.Iterable[Entry[K, V]] for HashMap[K, V] {
    func iterate(self: Self) uses {iter.Yield[Entry[K, V]]};
}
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

`keys()` emits each live key in the map's current storage order.

When `K` and `V` implement `fmt.Display`, `HashMap[K, V]` implements
`fmt.Display` and formats entries as `{key: value, ...}` using the same order as
`keys()`.

## `std/random`

This module provides deterministic, non-cryptographic pseudorandom numbers:

```ryo
pub type Random effect {
    pub next_u64() u64;
}

pub type SplitMix64 struct {
    pub state: u64,

    pub func new(seed: u64) Self;
}

pub func random_bool() bool uses {Random};
pub func random_u32() u32 uses {Random};
pub func random_bounded(upper_bound: u64) u64 uses {Random};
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
pub type Duration struct {
    nanos: u64,

    pub func from_nanos(value: u64) Self;
    pub func from_micros(value: u64) Self;
    pub func from_millis(value: u64) Self;
    pub func from_secs(value: u64) Self;
    pub func as_nanos(self: Self) u64;
    pub func as_micros(self: Self) u64;
    pub func as_millis(self: Self) u64;
    pub func as_secs(self: Self) u64;
    pub func checked_add(self: Self, other: Self) Option[Duration];
    pub func checked_sub(self: Self, other: Self) Option[Duration];
    pub func less_than(self: Self, other: Self) bool;
}

pub type Instant struct {
    nanos: u64,

    pub func from_nanos(value: u64) Self;
    pub func as_nanos(self: Self) u64;
    pub func duration_since(self: Self, earlier: Self) Duration;
    pub func checked_duration_since(self: Self, earlier: Self) Option[Duration];
    pub func checked_add(self: Self, duration: Duration) Option[Instant];
    pub func is_before(self: Self, other: Self) bool;
}

pub type Timestamp struct {
    unix_nanos: i64,

    pub func from_unix_nanos(value: i64) Self;
    pub func as_unix_nanos(self: Self) i64;
    pub func duration_since(self: Self, earlier: Self) Duration;
    pub func checked_duration_since(self: Self, earlier: Self) Option[Duration];
    pub func checked_add(self: Self, duration: Duration) Option[Timestamp];
    pub func is_before(self: Self, other: Self) bool;
}

pub type Clock effect {
    pub now() Timestamp;
}

pub type SystemClock struct {}

pub type MonotonicClock effect {
    pub now() Instant;
}

pub type Sleep effect {
    pub sleep(duration: Duration);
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

`SystemClock` implements `Clock`, `MonotonicClock`, and `Sleep`. Its
monotonic readings share one clock domain within a process, do not decrease,
and may be equal. The system wall clock can move forward or backward when
adjusted, so elapsed time must use `MonotonicClock`.

`SystemClock` must be installed explicitly. It requires no `Alloc` handler. If
reading the clock fails or its timestamp cannot be represented in `i64`, the
process terminates as with `panic()`. Custom `Clock` handlers follow the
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
    let timestamp = time.Clock.now() |> time.SystemClock{};
    let seed = u64(timestamp.as_unix_nanos());
    rng := random.SplitMix64.new(seed);
    fmt.print(random.Random.next_u64() |> rng);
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
pub type Alloc effect {
    pub alloc(size: usize, alignment: usize) *u8;
    pub free(pointer: *u8);
}

pub type AllocationError enum {
    Overflow,
}

pub func alloc[T](count: usize) []T uses {Alloc, effects.Failure[AllocationError]};
pub func free[T](items: []T) uses {Alloc};
pub func zero_bytes(bytes: []u8);
pub func copy[T](destination: []T, source: []const T) usize;

pub type ArenaAlloc struct {
    pub func new(chunk_size: usize) Self;
    pub func alloc[T](self: *Self, count: usize) []T
        uses {Alloc, effects.Failure[AllocationError]};
    pub func reset(self: *Self);
    pub func drop(self: *Self) uses {Alloc};
}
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
pub func expect(condition: bool) uses {effects.Failure[()]};
pub func expect_eq[E: Eq[T], T](expected: E, actual: T) uses {effects.Failure[()]};
```

Assertion behavior, equality requirements, failure metadata, and runner
reporting are specified in [Testing](testing.md).

## `std/env`

`std/env` exposes the native argument vector captured by the generated program
entry point through the common `std/iter` traversal protocol:

```ryo
pub type Args struct { values: []const *const ffi.c_char, }
pub func args() Args;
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
pub type Process effect {
    pub spawn(config: ProcessConfig) ProcessHandle;
    pub wait(handle: ProcessHandle) ExitStatus;
    pub try_wait(handle: ProcessHandle) Option[ExitStatus];
    pub kill(handle: ProcessHandle);
    pub detach(handle: ProcessHandle);
    pub exit(code: i32) noreturn;
}

pub type OsProcess struct {}

pub type ProcessHandle struct {
    pub func from_token(value: i32) ProcessHandle;
}

pub type Command struct {
    /* configuration fields are private */

    pub func new(program: []const u8) Command;
    pub func arg(self: *Self, value: []const u8);
    pub func env(self: *Self, name: []const u8, value: []const u8);
    pub func current_dir(self: *Self, value: []const u8);
    pub func spawn(self: *Self) Child uses {Process};
    pub func status(self: *Self) ExitStatus uses {Process};
    pub func output(self: *Self) Output
        uses {Process, mem.Alloc, effects.Failure[ProcessError], effects.Failure[io.IoError],
            effects.Failure[mem.AllocationError]};
}

pub type Child struct {
    /* process handle and cached status are private */

    pub func wait(self: *Self) ExitStatus uses {Process};
    pub func try_wait(self: *Self) Option[ExitStatus] uses {Process};
    pub func wait_with_output(self: *Self) Output
        uses {Process, mem.Alloc, effects.Failure[ProcessError], effects.Failure[io.IoError],
            effects.Failure[mem.AllocationError]};
    pub func kill(self: *Self) uses {Process};
    pub func detach(self: *Self) uses {Process};
    pub func stdin(self: *Self) *Pipe;
    pub func stdout(self: *Self) *Pipe;
    pub func stderr(self: *Self) *Pipe;
}

pub type Pipe struct {
    /* one standard stream endpoint, private state */

    pub func is_open(self: *Self) bool;
    pub func close(self: *Self) uses {effects.Failure[io.IoError]};
}

pub func exit(code: i32) noreturn;
pub type ExitKind enum { Exited(i32), Signaled(i32), Unknown, }

pub type ExitStatus struct {
    kind: ExitKind,

    pub func success(self: Self) bool;
    pub func code(self: Self) Option[i32];
    pub func signal(self: Self) Option[i32];
}

pub type Output struct { pub stdout: vec.Vec[u8], pub stderr: vec.Vec[u8], pub status: ExitStatus, }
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
and Windows. Each backend supplies its own null device. Windows quotes
arguments according to the Microsoft C runtime rules, including empty
arguments and backslashes before quotes. The platform backend owns temporary
buffers and pipe handles until a successful spawn transfers the parent
endpoints to the child object.

`Command.output` forces stdin to the null device and stdout and stderr to
pipes, then calls `Child.wait_with_output`. This method polls both streams
and the process synchronously so a full pipe cannot block the child while
the parent waits for exit. POSIX `detach` starts a background reaper.
Windows `detach` releases the process handle without waiting.
Other targets fail compilation through the module's conditional platform branch.

## `std/path`

`std/path` provides an owning `Path` value and allocation-owning path helpers
over UTF-8 byte slices:

```ryo
pub type Path struct {
    value: string.String,

    pub func from_slice(bytes: []const u8) Path;
    pub func as_bytes(self: Self) []const u8;
    pub func is_empty(self: Self) bool;
    pub func is_absolute(self: Self) bool;
    pub func join(self: Self, right: Self) Path;
    pub func basename(self: Self) Path;
    pub func dirname(self: Self) Path;
    pub func extension(self: Self) Path;
    pub func drop(self: *Self);
}
```

The helpers copy their results into `String` values and use `/` when joining
relative components. Both `/` and `\\` are recognized as separators.

## `std/fs`

`std/fs` wraps directory and basic filesystem operations without exposing
platform handles:

```ryo
pub func open(path: []const u8) Dir uses {mem.Alloc, effects.Failure[FsError]};

pub type Dir struct {
    pub func next(self: *Self) option.Option[DirEntry]
        uses {mem.Alloc, effects.Failure[FsError]};
    pub func close(self: *Self) uses {mem.Alloc, effects.Failure[FsError]};
}

pub func kind(path: []const u8) PathKind
    uses {mem.Alloc, effects.Failure[FsError]};
pub func exists(path: []const u8) bool
    uses {mem.Alloc, effects.Failure[FsError]};
pub func is_file(path: []const u8) bool
    uses {mem.Alloc, effects.Failure[FsError]};
pub func is_dir(path: []const u8) bool
    uses {mem.Alloc, effects.Failure[FsError]};
pub func create_dir(path: []const u8) uses {mem.Alloc, effects.Failure[FsError]};
pub func remove(path: []const u8) uses {mem.Alloc, effects.Failure[FsError]};
pub func rename(source: []const u8, destination: []const u8)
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
pub type HashSet[K: hash.Hash] struct {
    pub func new() Self;
    pub func len(self: Self) usize;
    pub func is_empty(self: Self) bool;
    pub func contains(self: Self, key: K) bool;
    pub func insert(self: *Self, key: K) bool
        uses {mem.Alloc, effects.Failure[mem.AllocationError]};
    pub func remove(self: *Self, key: K) bool;
    pub func clear(self: *Self);
    pub func drop(self: *Self) uses {mem.Alloc};
}
```

Keys must implement `hash.Hash`. `insert` and `remove` report whether the set
changed, and allocation failures use `Failure[mem.AllocationError]`.

When `K` implements `fmt.Display`, `HashSet[K]` implements `fmt.Display` and
formats keys as `{key, ...}` using the same order as `HashMap.keys()`.

## `std/algo`

The `timsort` and `stable_sort` functions in `std/algo` perform stable in-place
sorting:

```ryo
pub func timsort[T](items: []T, less: func (T, T) bool)
    uses {mem.Alloc, effects.Failure[mem.AllocationError]};
pub func stable_sort[T](items: []T, less: func (T, T) bool)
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
