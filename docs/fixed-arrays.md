# Ryo Fixed-Size Arrays

Array layout alignment and zero-sized pointer requirements are specified in
[Ryo Alignment](alignment.md).

## Array Types

`[N]T` is a fixed-size array containing exactly `N` values of type `T`.
`N` is an integer constant expression whose value must be nonnegative and
representable as `usize` on the selected target. The element type is complete.
An array value owns storage for exactly its `N` elements. The elements are
contiguous and stored inline as part of the array value; the storage is not a
separate heap allocation. A pointer refers to an object without owning it, and
a slice is a non-owning view over referenced storage. Copying a pointer or
slice does not copy or take ownership of that storage.

Array types are structural: `[N]T` and `[M]U` are equivalent exactly when
`N` and `M` have the same normalized value and `T` and `U` are equivalent
after alias normalization. A generic array type is distinct for each length
and element type. Arrays break no by-value representation cycle; a structure
containing an array contains all of its elements inline. A pointer or slice
can be used to break such a cycle.

The total storage size `N * sizeof(T)` and its layout alignment follow the
selected target layout. A layout whose size or required alignment cannot be
represented is rejected. For `N == 0`, the array has zero elements and zero
storage size. It retains the layout alignment of `T`, while a pointer to the
zero-sized array has zero pointer alignment guarantee. A zero-length array
performs no element access.

## Construction and Values

An array literal has the form `[N]T{e0, ..., eN-1}`. It evaluates its element
expressions once each, from left to right, and initializes the corresponding
elements. The number of expressions must equal `N`; each expression must have
type `T`. If `N` is symbolic, the literal generates an equality requirement
between `N` and its number of elements; that requirement must hold after
substitution. `[0]T{}` constructs the unique zero-element array value. An
array literal does not allocate heap storage.

An array literal may use `[_]T{e0, ..., eM-1}` to infer its length from the
number `M` of element expressions. Its type is `[M]T`; the empty literal
`[_]T{}` has type `[0]T`. Element expressions are still checked against `T`
and evaluated in source order. `_` is only a length-inference marker here; it
does not occur in the resulting type.

An array literal constructs an array directly. An untyped string constant can
also initialize an exact-length byte array under [Constants](constants.md). A variable,
field, or parameter may also receive an array value by assignment, copy, or
function return according to the ordinary value rules. There is no implicit
zero-fill construction: `var x: [N]T` creates storage without initializing its
elements, and reading any element before that element is initialized is
undefined behavior.

Applying `&` directly to an array literal creates an anonymous array object
and produces a pointer to the complete array type. Its context-dependent
lifetime, binding extension, and initialization follow the general
[object storage rules](pointers-and-slices.md#object-storage-and-lifetime).
This permits the pointer-to-array-to-slice conversion without copying the
array.

A local or module-level variable declaration may infer its array length by writing
`let x: [_]T = initializer`. The initializer must have a fixed-array type with
element type `T`; its length becomes the declared type's length. This supports
both a concrete initializer such as `[3]T{...}` and an initializer whose array
length is symbolic in an enclosing generic declaration. If the initializer
does not have a fixed-array type with the required element type, the
declaration is ill-typed. The marker is invalid without an initializer because
there is no value from which to determine the length. This is direct length
matching; the compiler does not solve an arithmetic equation backward.

The inferred-length form is limited to array literals and initialized `var` or `let`
declarations. Array types in fields, parameters, results, generic
arguments, aliases, and other type positions require an explicit length.

Array values are copied by value. Each copy owns its own element storage and
contains a copy of every element. If an element is itself a pointer or slice,
copying the array copies that reference value only; it does not copy or take
ownership of the referenced object or storage. Parameters, results, locals,
and fields may have array types. A nested array's element storage is owned as
part of the containing value.

An array may be declared without an initializer under the ordinary local
declaration rule. Its elements are independently addressable subobjects.
Reading an element before that element has been initialized is undefined
behavior, subject to the checking rules in
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).

## Access

For an array value or an expression whose type is `[N]T`, `array.len` yields
the number of elements `N` as a compile-time `usize` constant determined by
the array type. It is available for
zero-length arrays and for arrays whose elements have not been initialized.
In a generic context the result is the symbolic length parameter and becomes
concrete when the generic instance is substituted. This selector does not
conflict with a structure field named `len`; its meaning is selected from the
resolved base type. A pointer to an array follows the ordinary implicit
pointer dereference rules for selectors.

The length comes from the array type, so it is available without reading or
initializing any element. In a
constant-expression context, the base is typechecked but not evaluated; this
lets the constant participate in every context that accepts a compile-time
integer constant. Outside such a context, the base expression is evaluated
exactly once to preserve its ordinary evaluation effects. If it is a location,
the location is formed without reading the array value or its elements; if it
is a value expression, its array value is evaluated and discarded.

Indexing an array evaluates the array and index once, in that order. The index
must have an integer type and satisfy `0 <= index < N`; the comparison does not
truncate the index. A negative or out-of-range index is undefined behavior in
the default mode. In `-check-unsafe` mode, the compiler must prove the index is
in bounds or insert a runtime check. A failed runtime check terminates with
`panic()`. An in-bounds read or write accesses the corresponding element and
follows its initialization and type rules.

Taking the address of an in-bounds element produces `*T` from a writable
location and `*const T` from a read-only location, and follows ordinary pointer
validity and lifetime rules. Array pointers implicitly convert to slices under
[Slice Construction](pointers-and-slices.md#slice-construction), which defines
access capability, storage identity, and lifetime requirements. Array values
require taking their address first.

An element of a zero-sized type is still a logical array element. Taking its
address produces a pointer whose alignment guarantee is zero, valid only while
the containing array is alive; distinct elements need not have distinct
addresses. Such an element may be read or written when initialized, subject to
the ordinary rules for zero-sized objects.

For `N == 0`, no element index is in bounds and taking the address of a first
element is invalid. An empty slice can be initialized directly with `nil`,
as in `let items: []T = nil` or `let items: []const T = nil`, under the contextual
typing rules in [Pointers and Slices](pointers-and-slices.md). Explicit
pointer-and-length construction remains available under the same specification.
Taking `&x` for `x: [0]T` produces `*[0]T`; the pointer-to-array conversion
described above can form a zero-length slice from it.

Array comparability, element comparison order, and initialization requirements
are defined in [Equality Protocol](equality.md#operand-types-and-selection).
Array equality is provided by `std/ops`, requiring `T: Eq[T]` for the
element type; it does not derive instances for elements.

`fmt.write` formats an array as `[v0, v1, ...]` when the element type
implements `fmt.Display`, using the format of each element
and preserving element order. The empty array prints as `[]`. Formatting an
array reads every element and therefore requires every element to be
initialized.

Arrays passed as parameters or returned as results use the ordinary aggregate
value ABI selected for the target. The language guarantees contiguous inline
elements and value-copy semantics, but does not expose the target-specific
register, stack, or indirect-result classification.

## Integer Constant Expressions

An array length is a compile-time integer constant expression. Its allowed
forms and evaluation are defined in [Constants](constants.md).
Its nonnegative `usize` range and layout validity are part of the
`ValidArrayLength` requirement in
[Type System Specification](semantic.md#constant-argument-obligations).
Generic inference for array lengths follows the direct structural matching
rules in [Type System Specification](semantic.md#generic-argument-inference).
