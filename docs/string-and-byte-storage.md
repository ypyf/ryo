# Ryo String and Byte Storage

This document defines the built-in `string` view and the owned byte storage
used to create and manipulate string data. It does not define formatting
interfaces, output functions, or `const` declarations.

## 1. Types

`string` is an immutable view of an arbitrary byte sequence. Its value representation is
an aggregate with the pointer field first and a target-sized unsigned byte
length field second. The length counts bytes, not Unicode code points. The two
fields use their natural target alignments; padding between them and trailing
padding follow the ordinary aggregate layout rule. The pointer does not give
the value ownership of the bytes. A zero-length string may use a null pointer;
a non-empty string must use a non-null pointer. A string may contain any byte,
including `0`; the bytes are not required to be valid UTF-8.

`Vec[T]` is an owned, mutable, dynamically sized sequence of `T` values. Its
value representation contains a storage pointer, a length, and a capacity.
Allocation metadata is not part of the source-level value and no allocator
pointer is stored in the value. `Vec[u8]` is the byte-storage instantiation
used by the string conversion rules below.

`u8` is an unsigned eight-bit integer type. A byte in `Vec[u8]` is one `u8`
value. A `Vec[u8]` may contain arbitrary bytes; it is not required to contain
valid UTF-8.

`string` and every `Vec[T]` have different type identities. A `string` is not
an alias for `Vec[u8]`, and a `Vec[u8]` is not a string value.

`string` is a primitive type. `Vec[T]` is exported by `std/vec` and requires
an import; source code refers to it through the module qualifier, such as
`vec.Vec[T]`. Its declaration is summarized in [Standard Library](standard-library.md).

## 2. Value Semantics

`string` is intrinsically `Copy`. Copying a `string` copies its pointer and
length. It never releases the storage referenced by its pointer.

Every `Vec[T]` value contains a storage pointer, length, and capacity. Copying
the value copies those fields and does not copy the referenced storage. The
copies therefore refer to the same storage. Storage is released only through
an explicit allocation API call.

An empty `Vec[T]` has length and capacity zero. Its storage pointer is not
dereferenced. An empty `string` has length zero and has no readable byte.

## 3. String Literals

A string literal has type `string`. Its source representation is read as
UTF-8. Each unescaped Unicode scalar value in the source contributes its
UTF-8 encoding to the
literal's bytes. The `\xHH` escape contributes one byte with the hexadecimal
value `HH`, so a literal can contain bytes that do not form valid UTF-8. The
escapes `\\`, `\"`, `\n`, `\r`, `\t`, and `\0` contribute their defined single
byte values.

The resulting bytes are stored in immutable static storage and remain valid
for the complete execution of the program. Copying or returning a string
literal does not create a Borrow dependency on a local Owner.

For example:

```ryo
var a string = "你好";
var b string = "\xFF";
var c string = "\xC3\xA9";
```

`a` contains the UTF-8 encoding of the two source characters, `b` contains
one byte `0xFF`, and `c` contains two bytes `0xC3` and `0xA9`. The latter two
values are valid `string` values regardless of whether their bytes are valid
UTF-8.

String literals do not create a `Vec[u8]`. Creating owned mutable byte storage
from a literal requires an explicit byte copy into a `Vec[u8]`.

## 4. Borrowing a Byte Vector as a String

Creating a `string` view from a `Vec[u8]` does not validate the bytes. Any
selected byte range produces a valid `string` view.

The resulting `string` is a view over the source `Vec[u8]` bytes. Copying the
resulting `string` copies its pointer and length. The view does not keep the
source storage alive; every use requires the bytes to remain valid.

Creating a `string` view does not allocate or copy bytes. Creating an owned
`Vec[u8]` from a `string` performs an explicit byte copy and produces an
independent Owner.

The source storage must remain valid and unchanged for every use of the
resulting view.

## 5. Access and Mutation

Reading a `string` reads immutable bytes. A `string` has no operation that
mutates its bytes. Byte indexing, slicing, comparison, and concatenation use
byte offsets and byte values. Unicode-aware operations, including UTF-8
validation and decoding, are separate library operations.

Operations that read or write `Vec[T]` must satisfy the pointer validity
rules for every accessed element. An operation that may reallocate the vector
invalidates existing views into its old storage.

## 6. Representation and ABI

The LLVM representation of `string` is the target layout of the aggregate
`{ pointer, target-sized unsigned byte length }`, in that order. Its size is
the aggregate size after alignment and padding, and its alignment is the
greater alignment of the two fields.

The LLVM representation of `Vec[T]` is an aggregate containing a storage
pointer, a target-sized length, and a target-sized capacity. Its function
parameters and results follow the ordinary aggregate ABI. Element layout is
determined by `T`.

The runtime releases `Vec[T]` storage only when an explicit release operation
passes the matching allocation base pointer. Runtime release does not invoke
language-level code.

## 7. Conversion Boundaries

The following operations are distinct:

| Operation | Allocation | Result |
| --- | --- | --- |
| string literal to `string` | none | static storage view |
| `Vec[u8]` to `string` view | none | non-owning view without encoding validation |
| `string` to `Vec[u8]` | byte copy | new independently allocated storage |
| `Vec[T]` assignment | none | field copy; storage is shared |
| `Vec[T]` append or growth | may reallocate | updated storage; old views are invalid |

No implicit conversion changes a `string` view into an owning vector. No
implicit conversion changes a `Vec[u8]` value into a string view; the
conversion must be explicit.

## 8. Deferred Facilities

This specification does not define `const`, string formatting interfaces,
standard output, interpolation, concatenation syntax, or general-purpose
sequence operations beyond the ownership and Borrow rules required by
`Vec[T]`.
