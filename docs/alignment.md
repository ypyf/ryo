# Ryo Alignment

This document defines declared object alignment, type layout alignment, pointer
alignment requirements, and `align_cast`. The syntax is specified in
[Syntax](syntax.md). Type checking and layout rules in
[Type System Specification](semantic.md) refer to this document for the
alignment contract.

## Alignment concepts

Ryo keeps four separate alignment properties.

* `natural_alignment(T)` is the target ABI alignment produced by `T`'s
  representation before a type-level `align` declaration.
* `alignof(T)` is the effective alignment of the type layout. A type declaration
  can increase it, but cannot reduce the natural alignment required by the
  representation.
* An object's alignment is the address guarantee of one `var` or `let` object.
  It may be lower or higher than `alignof(T)` and does not change the type or
  its size.
* A field's alignment is the boundary used to place that field in its enclosing
  layout. A field declaration may lower or raise the boundary independently of
  the field type.

`pointer_alignment(p)` is the alignment guarantee carried by a pointer value.
It describes the address represented by that value, rather than the natural
alignment of its pointee type. Pointers obtained from an object or field carry
that storage guarantee. An `align` clause after a pointer variable's type
aligns the pointer slot itself, for example `var ptr: *u32 align(64);`.

For a zero-sized type, the pointer alignment guarantee is zero. Its `alignof(T)`
may still be nonzero and continues to participate in containing layouts.

## Declared alignment

`align` is a reserved keyword. An alignment declaration has the form

```ryo
align(constant_integer)
```

Type alignment follows the type name and generic parameters. For a newtype,
it follows the positional field list. Fields and objects place the modifier
after their type.

```ryo
pub type CacheLine align(64) struct {
    value: u8,
}

var counter: u32 align(64);

pub type Packet struct {
    pub payload: u8 align(32),
}
```

An alignment modifier may occur at most once on a declaration. Repeating it is
a syntax or declaration error. The compiler never selects the last modifier or
combines repeated modifiers.

Declared alignment is accepted on the following declarations.

* `struct` types
* `enum` types
* newtypes
* `extern "C" struct` types
* addressable `var` and `let` objects
* named and positional fields

Enum variants do not accept `align`. A variant payload is laid out according
to its payload type and the enum representation.

An untyped `const` has no runtime object and cannot carry `align`. Interfaces,
effects, aliases, and `unknown` declarations have no applicable object layout
and cannot carry `align`. Destructuring bindings do not introduce a separate
alignment declaration.

The canonical modifier order is `pub type Name align(...)`,
`pub field: Type align(...)`, or `var name: Type align(...)`.

```ryo
pub type Pair(pub i32, pub bool align(32)) align(64) struct {}
```

`Pair` has fields at offsets 0 and 32, alignment 64, and size 64.

## Alignment expressions

The expression inside `align(...)` must evaluate to an integer during compile
time evaluation. It may be a constant binding, a generic constant parameter, or
an expression composed from compile-time integer values.

```ryo
const cache_alignment: usize = 64;
var cache: [64]u8 align(cache_alignment);
var pointer: *u32 align(64);

type Buffer[N: usize] align(N) struct {
    data: [N]u8,
}
```

Evaluation and validation happen in this order.

1. Evaluate the expression in the compile-time constant environment.
2. Reject a value that is not an integer or whose evaluation fails.
3. Require a value greater than zero.
4. Require a power-of-two value.
5. Require the value to fit in `usize` without truncation.
6. Require the value to be supported by the selected target ABI.

The compiler does not truncate an arbitrary integer to `usize` before checking
these rules. Generic declarations repeat the validation after substitution for
each concrete instance. A failed evaluation or invalid alignment prevents
layout computation and code generation.

The maximum supported alignment belongs to the selected target ABI. LLVM's
ability to represent a larger alignment does not by itself make that alignment
valid for a Ryo target.

## Type layout

For every type with a runtime layout, the effective alignment is at least its
natural alignment.

```text
alignof(T) = max(natural_alignment(T), declared_alignment(T))
```

An explicit alignment may increase alignment. It may never reduce the natural
alignment required by the representation. A request below the natural
alignment leaves the natural alignment in effect.

The layout size is rounded up to the effective alignment.

```text
sizeof(T) % alignof(T) == 0
```

The natural alignment of a structure is the maximum effective alignment of its
fields. The natural alignment of an enum includes its tag and every payload.

Positional fields use the same declaration order and alignment rules as
named structure fields. A newtype has its own layout. No layout equivalence
with any field type is guaranteed.

For a single positional field, the effective alignment is the maximum of
its natural alignment, its declared alignment and the newtype's declared
alignment. The following declarations have identical size and alignment.

```ryo
type A(i32) align(64) struct {}
type B(i32 align(64)) struct {}
type C(i32 align(64)) align(64) struct {}
```

The layout engine computes size, alignment, field offsets, field alignments,
and array stride as one result. `sizeof`, `alignof`, field access, array access,
and ABI lowering consume that result rather than independently recomputing
layout facts.

## Struct and enum layout policies

Ordinary structures use a fixed layout. Fields remain in declaration order, and
the compiler does not reorder them to reduce padding. Each field starts at the
next offset satisfying its field alignment. This makes ordinary
structure offsets predictable for debugging, serialization, memory-mapped data,
and source-level layout queries. A future packed or reordered representation
must be an explicit layout mode with its own ABI contract.

Ordinary enums use an optimization-permitted layout. The compiler may choose
the discriminant width, tag and payload placement, payload padding, and a niche
representation when the choice preserves all source-level enum semantics. A
niche may encode a variant in an otherwise invalid value, such as a null pointer
for a pointer-carrying optional variant, only when the Ryo representation rules
make that value available for the enum. The compiler must preserve variant
selection, payload access, construction, equality, pattern matching, and
initialization validity.

The natural alignment and size of an optimized enum come from the selected enum
representation. They include every alignment requirement needed by its tag,
payloads, or niche representation. The discriminant's storage width is chosen
from its valid representation and value range, rather than from the number of
variants alone. Explicit variant values, duplicate values, payload layouts, and
ABI constraints all participate in that choice.

Stable layout is used where the representation is part of a contract. An
integer-backed enum such as `type Direction(u8) enum { North = 0, South = 1 }`
uses its declared integer type as the discriminant representation and has that
type's size and natural alignment before any `align` increase. A C ABI enum
uses the selected target ABI profile and cannot use an optimization that the
profile does not define. Ordinary optimized enums do not promise identical
bytes across compiler versions or target platforms.

For either layout policy, a type-level `align` declaration can increase the
effective alignment and rounds the final size accordingly. It cannot reduce the
alignment required by the selected enum or ABI representation.

## Fields and nested layouts

A field uses its declared alignment when one is present. Otherwise it uses the
alignment of its field type. A declared field alignment may lower or raise the
boundary used for field placement. Lowering a field boundary does not change
the alignment of the field type or standalone objects of that type. The field
offset is rounded up to the selected field alignment.

```text
field_offset % field_alignment == 0
```

The containing structure's natural alignment is the maximum of its selected
field alignments. Its size is rounded up to the containing type alignment.

```ryo
type Packet struct {
    tag: u8,
    payload: u8 align(32),
}
```

The `payload` field begins at an offset divisible by 32. A field declared with
`align(1)` may begin at an odd offset even when its type is `u32`. `Packet`'s
alignment is derived from its selected field boundaries and any type-level
`align` declaration.

The same rules apply recursively to nested structures and enums. A field's
alignment guarantee is valid only when the containing object's address and the
field offset together satisfy the field alignment.

An alignment after a pointer variable's type is object alignment for the
pointer value itself. It controls where the pointer slot is stored. It does not
change the alignment guarantee of the address held in that pointer. A pointer
target alignment guarantee is obtained from the object or field whose address
was taken and is tracked separately from the pointer slot's alignment.

## Arrays and zero-sized types

Ryo arrays are tightly packed according to the allocation size of their element
type.

```text
array_stride(T) = sizeof(T)
sizeof([N]T) = N * array_stride(T)
alignof([N]T) = alignof(T)
```

For a zero-sized element, the stride and array size are zero. The array still
retains the element type alignment. If an array object has a reduced object
alignment, its element addresses carry that reduced guarantee. Accesses must
use an operation that supports the resulting alignment on the selected target.
A zero-sized array does not create an addressable sequence of nonzero-sized
objects.

A zero-sized type can have a nonzero layout alignment.

```ryo
type Marker align(64) struct {}
```

For this type, `sizeof(Marker)` is zero and `alignof(Marker)` is 64, while
`pointer_alignment(&Marker{})` is zero. A pointer to a zero-sized type
does not need a nonzero address alignment and does not designate storage that
may be dereferenced or used for a field or element. `align_cast(pointer)` does
not need an alignment check.

The zero-sized rule applies to pointer access requirements only. A zero-sized
field with an explicit alignment still affects its containing structure's field
offsets, alignment, and final size.

## Object alignment

An aligned `var` or `let` declaration gives that object storage with the
declared alignment guarantee. The declared value may be lower or higher than
the alignment of its type.

```ryo
var counter: u32 align(64);
```

This does not change `alignof(u32)` or `sizeof(u32)`. It changes the storage
guarantee for `counter`. The guarantee applies to stack and global storage. An
optimization may remove physical storage for an object whose address and value
are not observable, but it must preserve the language-level result of any
address-taking or access that remains.

Object alignment is distinct from type alignment. A pointer to an object uses
the object's actual storage guarantee when proving an `align_cast` operation.

## `align_cast`

`align_cast(pointer)` converts a data pointer to the pointer type required by
its surrounding expression while checking the alignment guarantee carried by
that target pointer type. The target is taken from the expression's expected
type. It does not silently replace a lower pointer guarantee with the pointee
type's natural alignment.

```ryo
let raw: *void = obtain_pointer();
let value: *u64 = align_cast(raw);
```

The operation preserves the address and provenance. It does not move the
address, allocate storage, adjust the address, create an object, extend a
lifetime, or validate the pointee's type, initialization, range, or writability.

The result preserves the source pointer's outer read-only qualification.

```ryo
let raw: *const void = obtain_readonly_pointer();
let value: *const u64 = align_cast(raw);
```

Removing `const` through `align_cast` is rejected. Adding `const` follows the
ordinary pointer qualification rules. A null operand remains null and passes
the alignment check. A later dereference of that null result is still invalid.

The operation has this precondition for a non-null result.

```text
pointer_alignment(result) == 0
or address(pointer) % pointer_alignment(result) == 0
```

In the default compiler mode, failure of the precondition is undefined behavior.
The compiler may use a static proof and may represent the operation as a plain
pointer conversion after preserving that proof.

In `-check-unsafe` mode, the compiler must prove the precondition or insert a
runtime check before any access that relies on the result. The check succeeds
for a null pointer or a zero pointer alignment guarantee. A failed check uses the normal
runtime-fatal path and does not return an unverified pointer.

The check verifies alignment only. It does not verify object existence,
lifetime, type compatibility, initialization, accessible range, or mutability.

## Alignment proof propagation

The compiler may carry an alignment proof with a pointer value. A proof records
the guaranteed alignment, its pointer provenance, and the operation that
established it.

Proofs may originate from typed object addresses, object declarations, field
declarations, allocation APIs, and a checked `align_cast`. The proof records
the actual address guarantee, which may be lower than `alignof(T)`. Proofs must
be propagated conservatively through pointer
conversions, calls, returns, conditional expressions, and phi-like merges.

Pointer arithmetic reduces the proof according to the byte displacement.
For a known nonzero displacement, the greatest common divisor of the base
guarantee and the displacement is guaranteed. For a dynamic element index
the stride can be used in place of the displacement. A zero displacement
preserves the base guarantee. An implementation may use a conservative lower bound, but it
must never retain an alignment that is no longer guaranteed. At a merge, the
result can retain only an alignment guaranteed by every incoming path.

An alignment proof never proves object lifetime, object type, initialization,
range, aliasing, or mutability.

## ABI and C records

An `extern "C" struct` may carry `align` on the record and its fields. The
selected target C ABI must support the requested layout. Ryo does not infer
compatibility merely because LLVM can represent the requested alignment.

The same target layout result must drive `sizeof`, `alignof`, field offsets,
by-value arguments, `byval` copies, `sret` results, global objects, and stack
slots. Packed records, bit-fields, and other C implementation extensions remain
unsupported unless the selected Ryo ABI profile explicitly defines them.

## Layout cache identity

The layout cache key includes the generic type identity, all concrete generic
arguments, and the selected target data layout. Instances such as `Buffer[16]`
and `Buffer[64]` cannot share an unparameterized layout result, and layouts from
different targets cannot be reused.
