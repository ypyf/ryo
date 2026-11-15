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

Both names are supplied by the implicit [core environment](core-environment.md);
they do not require a module import.

## 2. Ownership and Copy Classification

`string` is intrinsically `Copy`. Copying a `string` copies its pointer and
length and duplicates its shared borrow dependency. Both copies keep the source
storage live for their respective use intervals. `string` has no Drop operation
and never releases the storage referenced by its pointer.

Every `Vec[T]` is Move-only. Moving a `Vec[T]` transfers its storage ownership
and invalidates the source value. A `Vec[T]` is dropped exactly once. Drop
destroys its initialized elements and releases its storage after those elements
have become inaccessible.

`Vec[T]` cannot implement `Copy`. A user-defined type containing a `Vec[T]`
cannot implement `Copy` because the field is not Copy.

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
var a string = "你好"
var b string = "\xFF"
var c string = "\xC3\xA9"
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

The resulting `string` carries a shared Borrow dependency on the source
`Vec[u8]`. Copying the resulting `string` duplicates that shared dependency;
both copies keep the source vector valid and immutable for their respective use
intervals.

Creating a `string` view does not allocate or copy bytes. Creating an owned
`Vec[u8]` from a `string` performs an explicit byte copy and produces an
independent Owner.

The compiler rejects a string view that would outlive its source vector. A
string view may be returned, stored in a field, or passed to another function
when the inferred Borrow dependency proves that the source vector remains
valid for the complete use interval.

## 5. Access and Mutation

Reading a `string` reads immutable bytes. A `string` has no operation that
mutates its bytes. Byte indexing, slicing, comparison, and concatenation use
byte offsets and byte values. Unicode-aware operations, including UTF-8
validation and decoding, are separate library operations.

Operations that read or write `Vec[T]` use the ordinary Borrow rules:

- shared access uses `&Vec[T]`;
- mutation, append, truncation, and capacity changes use `&mut Vec[T]`;
- an active `string` view prevents an overlapping mutable Borrow of its source
  vector;
- an operation that may reallocate the vector is also prohibited while an
  active `string` view depends on that vector.

The compiler tracks the dependency through field projections, function
arguments, return values, and stored values. No lifetime annotation is written
in source code.

Moving a `Vec[T]` transfers the Owner and its storage pointer. The move does
not invalidate dependent `string` views when the dependency is transferred to
the destination Owner. Dropping the vector or mutating it while a dependent
view remains live is a compile-time error.

## 6. Representation and ABI

The LLVM representation of `string` is the target layout of the aggregate
`{ pointer, target-sized unsigned byte length }`, in that order. Its size is
the aggregate size after alignment and padding, and its alignment is the
greater alignment of the two fields. It has no Drop glue.

The LLVM representation of `Vec[T]` is an aggregate containing a storage
pointer, a target-sized length, and a target-sized capacity. Its function
parameters and results follow the ordinary Move-only aggregate ABI. A moved
vector is represented by transferring this aggregate; the source is not used
after the transfer. Element layout and destruction are determined by `T`.

The runtime releases `Vec[T]` storage only after compiler-generated Drop
logic has established that no dependent `string` view remains live. Runtime
release never invokes language-level Drop.

## 7. Conversion Boundaries

The following operations are distinct:

| Operation | Allocation | Ownership result |
| --- | --- | --- |
| string literal to `string` | none | static storage view |
| `Vec[u8]` to `string` view | none | Borrowed view without encoding validation |
| `string` to `Vec[u8]` | byte copy | new `Vec[u8]` Owner |
| `Vec[T]` move | none | Owner transfer |
| `Vec[T]` append or growth | may reallocate | same Owner, existing views must be absent |

No implicit conversion changes a `string` view into an owning vector. No
implicit conversion changes a `Vec[u8]` Owner into a shared string view; the
conversion must be explicit so that the Borrow dependency is visible to type
and ownership analysis.

## 8. Deferred Facilities

This specification does not define `const`, string formatting interfaces,
standard output, interpolation, concatenation syntax, or general-purpose
sequence operations beyond the ownership and Borrow rules required by
`Vec[T]`.
