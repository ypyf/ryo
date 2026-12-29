# Ryo Pointers and Slices

Alignment declarations and `align_cast` are specified in
[Ryo Alignment](alignment.md). This document applies those rules to pointer,
slice, lifetime, and object-access operations.

## Pointers

`*T` is a pointer to a value of type `T`. `&x` obtains a pointer to an
addressable location, and `*p` accesses the pointed-to value. A function call
result is an addressable temporary for the duration of its containing full
expression, so `&make_value()` is valid. For field
selection, `p.field` implicitly dereferences `p` as many times as needed to
reach the structure containing `field`; for example, with `p: ***User`,
`p.age`, `(*p).age`, `(**p).age`, and `(***p).age` all access the same
`User.age` field. Field selection performs any remaining dereferences needed
to reach the structure. The same implicit dereference rule applies to array
`.len` and slice `.ptr` or `.len` properties, so these properties can be
selected through pointers to arrays or slices.

`*const T` is a pointer whose access path does not permit modifying the
directly pointed-to `T`; `*T` permits reads and writes subject to the ordinary
pointer validity rules. `const` is shallow: it does not recursively qualify
pointer fields or the objects they point to, freeze the object globally, or
extend its lifetime. For example, `*const *T` points to a read-only pointer
slot, while `**const T` points to a writable pointer slot whose stored pointer
provides read-only access to its pointee.

`void` is an incomplete pointee type used for type erasure. `*void` accepts an
implicit conversion from any data pointer `*T`; `*const void` accepts `*T` and
`*const T`. The conversion may add read-only qualification but cannot remove
it. It preserves the address and does not inspect or access the pointed-to
object. A `*void` value cannot be dereferenced; use `ptr_cast[*T]` to recover a
typed pointer, subject to the usual validity rules. `void` may be aliased, and
aliases preserve these pointer conversion rules. Named incomplete types remain
distinct: they convert to `*void`, but converting back requires `ptr_cast`.
Erasure is not recursive: `**T` cannot implicitly convert to `**void`.

Dereferencing `*const T` produces a read-only location. Field selection through
it preserves that restriction, and a field reached this way cannot be
assigned. Taking the address of a read-only location of type `U` produces
`*const U`. Array element and enum payload locations preserve the access
capability of their containing location. Reading copies the value with its
ordinary type; a local initialized from that copy is an ordinary writable
local. The same rules apply to pointer-receiver method calls: a read-only location cannot supply a `*T`
receiver, but it can supply a `*const T` receiver. Reading a pointer field
from a read-only structure still yields the field's declared pointer type;
the shallow qualifier does not propagate through the field value. The same
rule applies to slices: reading a `[]T` field from a read-only structure still
allows writing through that slice. Other writable aliases may change the
storage observed through a read-only view.

`&x` always addresses the location `x`. For a mutable local
`var items: []const T`, `&items` has type `*[]const T` and points to the descriptor;
`items.ptr` has type `*const T` and points to the elements. Reassigning `items`
replaces the descriptor under ordinary variable rules.

A `let` variable or typed `const` binding is an addressable read-only location. Taking its address
produces `*const T`, and repeated address-taking refers to the same object for
the binding's lifetime. Addressable fields and array elements of a const
aggregate remain read-only. The same applies to a `let` aggregate. Untyped `const` bindings have no location because
they have no concrete type; they cannot be addressed. Ordinary reads of typed
constants still use their compile-time values.

```ryo
var value: i32 = 1;
let view: *const i32 = &value;
value = 2;                       // *view now reads 2
var copy = *view;
copy = 3;                        // value is unchanged
// *view = 4;                    // rejected: read-only location

var values: [2]i32 = [2]i32{10, 20};
let items: []const i32 = &values;
values[0] = 30;                  // items[0] now reads 30
// items[0] = 40;                // rejected: read-only element
```

### Object storage and lifetime

Scope, lifetime, and storage duration are separate concepts:

- **Scope** determines where a name is visible.
- **Lifetime** determines when a logical object is valid.
- **Storage duration** determines when its physical storage is available.

Read-only qualification is independent of all three. A `const` binding is
immutable; a constant initializer alone neither makes an object read-only nor
gives it static lifetime. Untyped constants such as `const a = 1000;` remain
compile-time values without addressable object storage.

A named object's declared storage region determines its lifetime. A local
object normally lives through the current execution of its lexical block;
a global object lives for the program's execution. A subobject, including a
field or array element, shares its containing object's lifetime.

Each evaluation of `&T{...}`, `&[N]T{...}`, or `&function_call(...)` creates a
fresh writable anonymous object, even if its initializer is a constant. Its
lifetime is determined by the expression context:

- An unbound temporary lives through the full expression that evaluates it.
  This includes arguments and intermediate results of the complete call chain.
- Temporaries created within a declaration's initializer are extended to the
  binding's lifetime. This also applies to references inside aggregate values
  and to a reference forwarded by a function; it never extends an object
  created inside that function's own body.
- A global declaration's initializer binds its temporaries for program
  lifetime. Initialization executes once, in the declaration's ordinary
  evaluation order, regardless of whether it is a constant computation.
- Captured arguments of `defer` remain valid through that deferred invocation.
- A pattern-match scrutinee remains valid through the selected arm. A result
  expression in a handler body uses the consuming expression's context.

A full expression is a statement's expression (including both sides of an
assignment), a declaration's initializer, a return operand, or a control-flow
condition/scrutinee. The binding, defer, and pattern contexts above extend the
applicable temporaries. A loop condition ends its full expression before the
body begins; a loop body ends its local objects and bound temporaries on every
iteration exit, including `continue` and `break`.

Copying or assigning a pointer, slice, or aggregate of references does not
extend any referent's lifetime. In particular, assigning a reference to an
outer variable does not move an inner object into that variable's region.
Every legal use must occur within the referent's lifetime. Leaving a reference
variable's scope does not end an independently owned referent's lifetime.

```ryo
type Cell struct { value: i32 }

func local() i32 {
    let a = &Cell{value: 10}; // bound temporary; current block lifetime
    let b = a;                // same object and lifetime
    { let c = b; c.value += 1; } // leaving c's scope does not destroy the object
    return b.value;
}

func dangling() *Cell {
    return &Cell{value: 1}; // no caller-lifetime extension; later use is UB
}
```

References to an iteration's objects cannot legally survive into another
iteration. Implementations may reuse storage after each lifetime ends, but
must preserve each evaluation's initialization, cleanup order, and identities
of simultaneously live objects. A function's stack allocation may therefore
outlast several successive logical objects. Register allocation and static
storage placement are optimizations only when they preserve all observable
behavior; they cannot turn fresh writable objects into shared mutable state.

`&T{field: value}` has type `*T`. `&[3]i32{10, 20, 30}` has type `*[3]i32`;
`&[_]i32{10, 20, 30}` has the same type. A pointer-to-array conversion to
`[]T` or `[]const T` creates a view without changing the array's identity,
lifetime, storage duration, or mutability. Arrays have no special lifetime rule.

Use after an object's lifetime ends is undefined behavior in default mode.
The optional `-check-unsafe` analysis diagnoses unproved lifetime obligations,
including escapes; it never extends a lifetime. These rules neither add
implicit heap ownership/reference counting nor make arbitrary values
addressable. Ending an object lifetime does not implicitly free separately
allocated storage; existing explicit resource management and `defer` apply.

For a zero-sized `T`, `&T{}` still denotes a live logical `T` object and
produces a non-null pointer carrying the object's actual alignment guarantee that
may be accessed while the object is alive. Its lifetime follows the same
expression-context rules. No object bytes need be stored or accessed. Distinct
zero-sized temporaries need not have distinct addresses. This pointer is
different from the non-object pointer produced by taking the address of a
zero-sized slice element, which cannot be dereferenced.

`nil` is an untyped literal that requires an expected pointer or slice type.
For `*T` or `*const T`, it produces a null pointer. For `[]T` or `[]const T`,
it produces an empty slice with a null `.ptr` and zero `.len`, without
allocation. Contextual typing applies at initialization, assignment, argument,
field or element initialization, and return boundaries. In `==` or `!=`, the
other operand supplies the type, and ordinary equality rules then apply.
Type aliases preserve these rules; distinct named types do not implicitly
accept `nil` merely because their underlying type is a pointer or slice.
Without an expected pointer or slice type, `nil` has no inferable type and is
a compile-time error; this includes `let value = nil` and `nil == nil`.

A pointer to `T` carries the actual alignment guarantee of its address. Every
non-null `*T` or `*const T` value used for object access must satisfy the
pointer's `pointer_alignment`, including pointers produced by address-taking,
allocation, slice construction, and pointer casts. The guarantee may be lower or
higher than `alignof(T)` when it comes from an object or field with an explicit
alignment. For zero-sized `T`, it is zero. A null value is
valid for either pointer form without a pointee object. The pointer
representation has its own storage layout, but that layout does not replace
the pointee's alignment requirement. Pointer values may be copied, passed,
returned, and compared without accessing the pointee. Copying a pointer copies
its address, not the pointed-to object, and does not extend that object's
lifetime.

Equality between pointers compares addresses and ignores provenance when the
pointee types match after alias normalization; operands may differ in their
outermost `const` qualification and are compared after qualification weakening
to `*const T` when they differ. Equal addresses do not make pointers interchangeable for
object access.

### Addresses and pointer arithmetic

`usize(p)` explicitly reads the numeric address of a data pointer, including
a read-only or incomplete pointer. A typed null pointer yields zero. This
conversion never reads the pointee. The integer carries no provenance and
cannot be converted back to a pointer. Other integer targets, implicit
address conversions and conversions from function values are invalid.

For `p: *T` or `p: *const T` and an integer `n`, the expressions `p + n`
and `p - n` preserve the pointer type, access qualification and provenance.
The pointee must be complete, so arithmetic on pointers to `void` or
`unknown` is invalid. The offset retains its integer type and signedness.
The address changes by the mathematical value of `n * sizeof(T)` bytes,
added or subtracted respectively. This includes any tail padding. A
zero-sized element has zero stride. Use a byte pointer for byte offsets.

`p += n` and `p -= n` follow the ordinary single-evaluation compound
assignment rules. For pointers `p` and `q`, the expressions `n + p`, `p + q`
and `p - q` are compile-time errors.

```ryo
let values = [3]u32{10, 20, 30};
p := &values[0];
p += 3;                             // one past the last element
let last = *(p - 1);                // 30
p -= 3;                             // back to the first element
let bytes = usize(p + 1) - usize(p); // sizeof(u32)
```

Both the starting position and the result must lie in the same live array
or its one-past position. A standalone object counts as one element. For
raw allocated storage, the corresponding range is the live allocation,
including its end. A byte pointer derived from an interior address may move
back to the start of that allocation. A cast does not enlarge the range.
These limits apply at each step, even when no memory is accessed. They
also apply to logical positions with zero stride.

Arithmetic on a null or expired pointer, leaving the permitted range and
overflowing the target address space are undefined behavior. A one-past
pointer can be compared, converted to an address or moved back into range.
Dereferencing it is undefined behavior. In-range arithmetic alone gives no
proof of initialization, alignment, object type or writability.

### Pointer casts and access

`ptr_cast[P](pointer)` converts a pointer to the specified pointer type `P`,
which may be `*T` or `*const T`. It permits changing the pointee type and
adding or removing qualification at any pointer level.
It preserves the address and provenance, does not access memory, and does not
change object lifetimes. Removing `const` changes only the static access type;
it does not make read-only storage writable. The conversion does not check
alignment or establish that a `T` object exists at the address. A later access
through the converted pointer must satisfy the ordinary alignment, object
validity, lifetime, initialization, and writability requirements; violating
them is undefined behavior.

`align_cast(pointer)` converts a data pointer to the surrounding expression's
`*T` or `*const T` type while
applying the alignment rule for `T`. It preserves the address, provenance, and
outer `const` qualification. It never moves or reallocates the address, creates
an object, or validates the pointee's type, lifetime, initialization, range, or
writability. In the default mode, a non-null operand whose address fails
`pointer_alignment(result)` violates a precondition and has undefined
behavior. In `-check-unsafe` mode, the compiler must prove the alignment or
insert a runtime check. Null operands and zero pointer alignment guarantee pass the
alignment check, but later dereference still requires a valid live object.

Reading through either pointer form requires a non-null, correctly aligned
pointer associated with a live object of the required type, with the access
within that object. The object must be initialized before a read. Writing
through `*T` additionally requires storage that permits mutation, and must
produce a valid representation for the destination type. Writing through
`*const T` is a compile-time error. An address obtained by `&x` or `&T{...}`
can access that object only while it remains alive.
Copying, passing, and returning a pointer do not extend the object's or
allocation's lifetime.
Violating these requirements is undefined behavior. `&*p` evaluates the
dereference before taking its address, preserves its access capability, and
has the same requirements as `*p`.
The static checking behavior is defined in
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).

There is no general implicit conversion between pointer and slice types. The
specific conversion from a pointer to a fixed-size array to a slice is defined
below.

`[]T` is a writable non-owning view of a contiguous sequence of `T` values.
`[]const T` is a read-only view of the same kind of sequence. A slice contains
a pointer and a logical length. It does not contain an allocator identity and
does not release its storage automatically. `const` applies to elements
accessed through the slice; it does not make the descriptor immutable or
recursively qualify pointers stored in its elements. Allocation and release
of slice storage are defined by [Allocation](allocation.md).

## Syntax And Semantic Representation

The slice types are written `[]T` and `[]const T`:

```ryo
let bytes: []u8 = nil;
let users: []User = nil;
let text: []const u8 = nil;
```

The element type is a complete source type. Conceptually, `[]T` has a pointer
component of type `*T` and a length component of type `usize`; `[]const T` has
a pointer component of type `*const T` and the same length component. The
`.ptr` and `.len` selectors expose these components as value projections, not
source-level structure fields. The slice element access capability is part of
the slice type.

`items.ptr` and `items.len` are non-addressable value projections; neither
selector can be assigned or addressed. The descriptor is a semantic model,
not a required ABI or LLVM representation. An
implementation may use another representation as long as all specified slice
operations have the same observable behavior.

Slice equality is provided by the `std/ops.Eq` instances, comparing lengths
and contents under [Equality Protocol](equality.md). Untyped string constant
comparisons are evaluated at compile time as specified in [Constants](constants.md).

`*T` and `*const T` have identical layout and ABI classification; so do `[]T`
and `[]const T`. Qualification carries no runtime tag and introduces no
allocation or cleanup. It is an access permission, not a promise that the
referenced storage cannot change.

## Slice Construction

A slice value is formed with `[]T(pointer, length)` or
`[]const T(pointer, length)`. The resulting value contains `length` elements
beginning at `pointer`, with access capability given by its slice type.

For `[]T(pointer, length)`, the pointer operand must have static type `*T`.
For `[]const T(pointer, length)`, it may have type `*T` or `*const T`. The
length operand must have static type `usize`.

In a type-compatibility context, the following conversions are supported:

| Source | Target |
| --- | --- |
| `*[N]T` | `[]T` or `[]const T` |
| `*const [N]T` | `[]const T` |

Element types must match exactly after alias normalization. Initialization,
assignment, call arguments, and return values use these rules. An array value
does not implicitly convert to a slice; take its address to obtain an array
pointer. A read-only array pointer cannot supply a writable slice. The
conversion views the original storage without copying, transferring ownership,
or extending its lifetime. The slice length is `N`; zero-length arrays require
no element address. These rules do not permit general pointer-to-slice
conversion. An untyped string constant has a separate contextual conversion to
`[]const u8`; its static backing and default array type are specified in
[Constants](constants.md#byte-storage-and-materialization).

The only implicit pointer and slice qualification conversions add read-only
access at the outermost level: `*T` converts to `*const T`, and `[]T` converts
to `[]const T`. The reverse conversions are not implicit. Qualification is
not recursively propagated through nested pointers; for example, `**T` does
not convert to `**const T`. Other pointer and slice element types must match
exactly after alias normalization. This prevents writing a read-only pointer
into a writable pointer slot through a converted alias. The permitted
`**T` to `*const *T` conversion makes that slot read-only instead.
Qualification conversions preserve addresses and lengths, perform no object
copy or allocation, and do not extend storage lifetime. They apply at the same
value boundaries as other implicit conversions. Exact type matching, including
interface signatures and generic type identity, still distinguishes the types.

For `N > 0`, the resulting view covers all `N` array elements and must satisfy
the ordinary slice construction requirements, including initialization of
elements when required for `T`. For `N == 0`, no element address is formed;
the conversion yields a zero-length slice using the suitably aligned base
address of the array. A slice that refers to array storage is valid only while
that array remains alive. A zero-length slice and a slice of zero-sized
elements require no backing storage and follow the exceptions below.

Slices can view a named array through its address or an array literal through
its temporary address:

```ryo
var values: [_]i32 = [_]i32{10, 20, 30};
let items: []i32 = &values;
let literal_items: []i32 = &[_]i32{10, 20, 30};
```

Here `&values` has type `*[3]i32` and is implicitly converted to `[]i32`;
`items` has length three and refers to `values`' storage. The array elements
are initialized and contiguous, so the slice construction requirements hold.
The conversion does not copy the array or extend its lifetime. The equivalent
explicit construction is `[]i32(&values[0], values.len)`. A read-only view
can be formed with `[]const i32(&values[0], values.len)` or
`let read_only: []const i32 = &values`.
`literal_items` binds the anonymous array for the declaration's lifetime.
For a local binding this is the current lexical block execution; the constant
initializer does not give the array program lifetime.

Returning a slice whose backing array is a local does not extend that array's
lifetime:

```ryo
func dangling() []i32 {
    var values: [_]i32 = [_]i32{10, 20, 30};
    return &values;
}
```

After `dangling` returns, the returned slice refers to a destroyed array. Any
use of that slice is undefined behavior. In `-check-unsafe` mode, the escape
must be rejected or guarded by a valid lifetime check according to the safety
rules.

The conversion does not allocate, initialize, or release storage.

For a non-zero-sized element type `T` and `length > 0`, the memory region
beginning at `pointer` must contain `length` adjacent, properly aligned,
initialized elements of `T`. The required byte size `sizeof(T) * length`
must be representable, and computing the address of the region's end must not
overflow. The pointer and the complete region must satisfy the pointer
validity and lifetime rules.

For a zero-sized element type `T`, no backing storage is required. The pointer
argument is not dereferenced and may be null. Its pointer alignment guarantee is
zero, so a non-null value needs no nonzero address alignment. It need not point
to valid storage and does not represent a `T` object.
The resulting slice retains the specified logical length.

When `length` is zero, no backing storage, live allocation, or associated
objects are required, and `pointer` need not be dereferenceable. It must still
be a valid pointer value of the corresponding pointer type (`*T` or
`*const T`) and satisfy `the backing object's pointer alignment when non-null. It may be null when null
is valid for that pointer type. Invalid pointer representations and non-null
misaligned values are not made valid by zero length.

The conversion does not extend the lifetime of referenced storage. A slice
with nonzero length and non-zero-sized elements is valid only while its entire
backing region is alive. Once that region's lifetime ends, any use of the
dangling slice is undefined behavior, including copying or passing its
descriptor, reading `.ptr` or `.len`, indexing it, or taking an element address.
Retaining the slice descriptor does not extend the region's lifetime. For a
zero-sized element type, no backing storage is required and its required
pointer alignment is zero. For zero length, the pointer-value validity and
alignment requirements above apply, but no object or allocation association is
required.

All other valid implicit conversions must preserve the value's pointer or
slice category.

`*[]T` and `*[]const T` are distinct from their slice types and are not
implicitly converted. Accessing `items.ptr` explicitly produces `*T` for
`[]T` and `*const T` for `[]const T`; taking the address of `items[index]`
produces the corresponding pointer type. Neither operation constructs or
updates a slice.

Reading `items.ptr` or `items.len` reads only the slice value; it does not
access the referenced memory. The pointer may be null or non-dereferenceable,
subject to the applicable pointer-value rules.

## Zero-Sized Elements

For `sizeof(T) == 0`, an in-bounds `items[index]` read is valid, and a write
is valid only through `[]T`. The implementation may perform either operation
without memory access; zero size does not remove the read-only restriction. The pointer stored in
the slice must not be dereferenced or used as storage for a field or element.
A zero-sized slice may still be copied, passed to functions, and returned.

`free` recognizes both `len == 0` and `sizeof(T) == 0` and returns
without invoking `Alloc.free`.

## Access

An index has an integer type and follows the ordinary integer literal typing
rules. Indexing evaluates the slice and index once in that order and requires
`0 <= index < items.len`, compared without truncating the index. A negative or
out-of-bounds index is undefined behavior in the default mode. In
`-check-unsafe` mode, the compiler must prove the index is in bounds or insert
a runtime check. A failed runtime check terminates with `panic()`. An in-bounds
access to a nonzero-sized slice accesses the corresponding initialized `T`
object. For `[]const T`, indexing produces a read-only location, so assignment
through the indexed expression is a compile-time error.

Taking the address of an in-bounds element is separate from accessing it. For
a nonzero-sized element type, `&items[index]` produces a pointer to the
corresponding initialized object: `*T` for `[]T`, and `*const T` for
`[]const T`. For a zero-sized element type, it produces the corresponding
pointer type, which may be null. Its zero pointer alignment guarantee is satisfied, but
it designates no object and must not be dereferenced or used as storage.

The pointer validity and aliasing rules apply to every nonzero-sized slice access.

## Range slicing

`value[start..end]` produces a slice view of the half-open range `[start, end)`.
Either bound may be omitted: the start defaults to zero and the end to the
source length. `value[..]` therefore views the entire source. The result is
always a slice, even when both bounds are constants.

| Source | Result |
| --- | --- |
| Addressable mutable `[N]T` | `[]T` |
| Addressable read-only `[N]T` | `[]const T` |
| `*[N]T` | `[]T` |
| `*const [N]T` | `[]const T` |
| `[]T` | `[]T` |
| `[]const T` | `[]const T` |
| Untyped string constant | `[]const u8` |

A slice binding's own read-only status does not change its element permission.
Array values without an addressable location cannot be sliced directly; an
explicit address of an anonymous array follows the existing temporary-storage
rules. Ordinary element pointers have no length and cannot be range-sliced.
This operation does not introduce an implicit array-value-to-slice conversion.

The base, explicit start, and explicit end are evaluated once, in that order.
Omitted bounds use the already evaluated base. Bounds must be integers; their
mathematical values must satisfy `0 <= start <= end <= length`. Violating this
condition is undefined behavior in the default mode. In `-check-unsafe` mode,
the compiler must prove the range valid or check it before narrowing bounds to
pointer-sized offsets. A failed runtime check terminates with `panic()`.
Element-index bounds follow the separate rules in [Access](#access).

Empty ranges, including `value[length..]`, are valid. A nil slice may be sliced
with `[..]`, and zero-sized elements follow the existing slice validity rules.
Slicing shares storage without copying elements, allocating storage, or
extending the source object's lifetime. Mutations are visible through all
views; dangling views follow the existing lifetime rules. String bounds count
bytes and may split a UTF-8 sequence.

```ryo
let data: [5]u8 = [5]u8{1, 2, 3, 4, 5};
let middle = data[1..3];
let prefix = data[..3];
let whole = data[..];
let tail = whole[1..];
let empty = data[5..5];
```

The range separator is confined to slice brackets; steps, inclusive end bounds,
and range assignment are not supported.

## Native C function pointers

`extern "C" func(...) Result` is a native function pointer type, distinct from
a data pointer and an ordinary Ryo function contract. It supports typed `nil`,
equality, storage and indirect calls. Function signatures, exports, userdata,
and callback lifetime/thread restrictions are specified in
[C Interoperability](c-interop.md#function-pointers-and-callbacks). `ptr_cast`
continues to convert data pointers; it does not erase C function signatures.
