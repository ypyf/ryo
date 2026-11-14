# Ryo String and Byte Storage

This document defines the built-in `string` view and the owned byte storage
used to create and manipulate string data. It does not define formatting
interfaces, output functions, or `const` declarations.

## 1. Types

`string` is an immutable view of valid UTF-8 bytes. Its value representation
contains a pointer to the first byte and a byte length. The pointer does not
give the value ownership of the bytes.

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
length and copies its Borrow dependency facts. `string` has no Drop operation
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

A string literal has type `string`. Its bytes are stored in immutable static
storage and remain valid for the complete execution of the program. Copying or
returning a string literal does not create a Borrow dependency on a local
Owner.

String literals do not create a `Vec[u8]`. Creating owned mutable byte storage
from a literal requires an explicit byte copy into a `Vec[u8]`.

## 4. Borrowing a Byte Vector as a String

Creating a `string` view from a `Vec[u8]` performs UTF-8 validation. The
operation succeeds only when the selected byte range contains valid UTF-8. A
failed validation produces the operation's declared UTF-8 error result; it does
not produce a `string` value.

The resulting `string` carries a shared Borrow dependency on the source
`Vec[u8]`. Copying the resulting `string` copies that dependency. The source
vector must remain valid and immutable for every use of the view.

Creating a `string` view does not allocate or copy bytes. Creating an owned
`Vec[u8]` from a `string` performs an explicit byte copy and produces an
independent Owner.

The compiler rejects a string view that would outlive its source vector. A
string view may be returned, stored in a field, or passed to another function
when the inferred Borrow dependency proves that the source vector remains
valid for the complete use interval.

## 5. Access and Mutation

Reading a `string` reads immutable UTF-8 bytes. A `string` has no operation that
mutates its bytes.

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

The LLVM representation of `string` is an aggregate containing a byte pointer
and a target-sized byte length. It has no Drop glue.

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
| `Vec[u8]` to `string` view | none | Borrowed view with UTF-8 validation |
| `string` to `Vec[u8]` | byte copy | new `Vec[u8]` Owner |
| `Vec[T]` move | none | Owner transfer |
| `Vec[T]` append or growth | may reallocate | same Owner, existing views must be absent |

No implicit conversion changes a `string` view into an owning vector. No
implicit conversion changes a `Vec[u8]` Owner into a shared string view; the
conversion must be explicit so that the UTF-8 check and Borrow dependency are
visible to type and ownership analysis.

## 8. Deferred Facilities

This specification does not define `const`, string formatting interfaces,
standard output, interpolation, concatenation syntax, or general-purpose
sequence operations beyond the ownership and Borrow rules required by
`Vec[T]`.
