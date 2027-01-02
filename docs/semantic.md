# Type System Specification

This document specifies Ryo type representation, inference, generic
constraints, compatibility, and type errors. Accepted type syntax is defined
in [Syntax](syntax.md). Constant categories, contextual typing, and
defaulting are specified in [Constants](constants.md).
Numeric ranges and conversions are detailed in
[Primitive Types](primitive-types.md); fixed-size arrays are defined in
[Fixed-Size Arrays](fixed-arrays.md); pointer and slice rules are in
[Pointers and Slices](pointers-and-slices.md); alignment and `align_cast` are
defined in [Ryo Alignment](alignment.md); interface instances and
satisfaction are specified in [Interfaces](interfaces.md); effect bounds are in
[Effect System](effect-system.md).

## C boundary types

[C Interoperability](c-interop.md) defines the C-compatible subset, native
symbols, promotions, callbacks and pointer lifetime obligations. Explicit C
records remain nominal and use target C layout. Incomplete nominal types have identity but
no by-value representation. C function pointers are structural types whose
identity includes the C ABI category, result, ordered parameters and the
variadic marker. The ABI belongs to the type and survives storage, parameter
passing and returns; it is not a property only of the original declaration. They
accept contextually typed `nil` and equality comparison; ordinary Ryo functions
do not implicitly convert to them. `std/ffi` scalar names such as `ffi.c_int` are target-selected
aliases, so ordinary type annotation and explicit conversion rules apply.

C declarations are checked before lowering. Native signature incompatibility,
unsupported by-value types, untyped numeric variadic arguments, and effects
escaping an export are source errors. Calls have no implicit foreign lifetime,
ownership, purity, non-aliasing or callback-thread guarantees. C callbacks must
resolve all effects within their bodies, including through local handlers.

## Type Representation

### Type identities and constructors

The type system distinguishes primitive types, declared nominal types,
parameterized types, pointers, slices, fixed-size arrays, tuples, anonymous
structures, and function types. The empty tuple is the unit type. Type identity
is determined by the declaration and its ordered generic arguments, except
where an alias is defined to be equivalent to its target.

The core scalar types are `i8`, `i16`, `i32`, `i64`, `isize`, `u8`, `u16`,
`u32`, `u64`, `usize`, `f32`, `f64`, `f128`, and `bool`. Integer types are
distinct from one another and from floating-point types; `bool` is neither
an integer nor a floating-point type. The empty tuple's source spelling is
`()`. `Never` is the type of an expression that cannot complete normally.

`void` is an incomplete type with no storage layout. It cannot be instantiated,
passed or returned by value, used as an array element, or used as a named
or positional field. It may be the pointee of a data pointer; `*void`
is a type-erased data pointer and cannot be dereferenced. Every data pointer
`*T` implicitly converts to `*void`, and `*const T` converts to `*const void`.
The conversion follows the ordinary outer pointer qualification rule, so a
read-only pointer cannot convert to writable `*void`. The reverse conversion
requires `ptr_cast`. The conversion changes only the static pointee type and
does not establish object validity or extend a lifetime. `void` is an ordinary
type expression and may be aliased; an alias such as `type Erased = void;`
retains these same rules.

Every typed data pointer carries the actual alignment guarantee of its address.
A non-null `*T` or `*const T` used for object access must satisfy the
pointer's `pointer_alignment` guarantee. An object or field declaration may
make that guarantee lower or higher than `alignof(T)`. For a zero-sized type it
is zero, even when the type's layout alignment is nonzero. The requirement
applies to address-taking, allocation, slice construction, pointer casts, and
calls across the language boundary.
`*void` has no pointee alignment requirement because it does not designate a
concrete object type. The complete distinction between type alignment,
object-storage alignment, and pointer requirements is specified in
[Ryo Alignment](alignment.md).

`type Name unknown;` declares a distinct incomplete nominal type. It has no
known layout and is usable only behind a pointer. It differs from `void` by
having nominal identity: pointers to separate unknown declarations are distinct
pointer types. They may be erased to `*void`, but an arbitrary pointer cannot
implicitly convert to a pointer to a named unknown type.
An incomplete nominal type may be the sole positional field of a newtype.
That newtype is also incomplete. `unknown` is a declaration form, not a type
expression; `type Name = unknown;` is invalid.

### Alignment and object storage

The `align` declaration modifier and `align_cast(pointer)` expression are
defined in [Ryo Alignment](alignment.md). `align` may appear on a type,
`extern "C" struct`, enum, newtype, addressable `var` or `let` object, or
named or positional field. Its argument must be an integer compile-time constant,
including a substituted generic constant. Untyped constants have no runtime
object and cannot carry `align`.
Enum variants cannot carry `align`. Their payloads use the payload type's
layout.

Type layout uses one target-aware layout result. That result supplies
`sizeof(T)`, `alignof(T)`, field offsets, array stride, and ABI lowering.
Explicit alignment on a type can increase its effective layout alignment, but it cannot
lower the type's natural alignment. Object and field declarations may choose a
lower or higher storage boundary. A declaration's alignment is checked after
constant evaluation and before layout is computed. The value must be positive,
a power of two, representable by `usize`, and supported by the target ABI.

An aligned object declaration changes the storage guarantee for that object.
It does not change the type's `sizeof` or `alignof`. A field alignment affects
its offset and the containing record's alignment and tail padding. A zero-sized
type may retain a nonzero `alignof`, while its typed pointers have zero pointer alignment guarantee. Generic layout results are keyed by the concrete type and constant
arguments together with the target data layout.

A type alias is equivalent to its target after its arguments are substituted.
A newtype has its own identity, distinct from every field type.
Named structures and enums are
nominal types; tuples and anonymous structures are structural types. Each
parameterized nominal instance includes its declaration identity and ordered
type and constant arguments. Complete value types must have a finite by-value
representation. A pointer or slice does not embed its referent by value.

An enum may declare a direct built-in integer type in parentheses before `enum`,
such as `type Status(i32) enum { Ready = 1, Done, }`. The underlying type must
be a built-in signed or unsigned integer type. A type alias or generic parameter
is not accepted, and the enum cannot have payload variants. Each variant has a
unique value representable by the underlying type. An omitted value starts at
zero and increments the preceding value, while an explicit value resets the
sequence. Each explicit value must be a compile-time integer constant.

An explicit conversion from an integer-backed enum to its exact declared
underlying integer type is allowed. The reverse conversion is rejected because
an arbitrary integer may not identify a declared variant.

An ordinary enum has an optimization-permitted representation. The compiler may
choose its discriminant width, tag and payload placement, padding, or a niche
representation, provided that construction, variant selection, payload access,
equality, pattern matching, and initialization validity retain their specified
semantics. Its layout is not stable across compiler versions or target
platforms. An enum with a declared integer representation has a stable
discriminant representation based on that integer type. C ABI enum declarations,
when supported by the selected ABI profile, use the profile's representation
and cannot rely on an optimization outside that profile. The alignment and
size consequences of these choices are specified in [Ryo Alignment](alignment.md).

`*T` and `*const T` are pointer types; `[]T` and `[]const T` are slice types.
Their element or pointee types and direct access qualification are part of
their identities. `const` qualifies only the directly pointed-to object or
slice elements. `[N]T` is a fixed-size array type whose identity includes both
its element type and its normalized integer length. These are distinct
constructors: no substitution of `T` can make a pointer, slice, or array type
equivalent to another constructor. Array rules are specified in
[Fixed-Size Arrays](fixed-arrays.md). `nil` has no standalone type and requires
a pointer or slice type from context, as defined in
[Pointers and Slices](pointers-and-slices.md).

A function type consists of its parameter types, variadic status, result type,
and exposed effect bound. A callable can be used where a function type is
expected only when its parameter and result types agree and its effect bound
is no wider than the destination bound. A reference to a non-generic,
non-variadic ordinary function can initialize a compatible function value and
be called indirectly through that value. The function keeps its declared
calling behavior, including any inferred effect requirements. Function values
do not capture a handler. See [External Functions](external-functions.md) for
native callback and ABI rules.

In ordinary and C function types, optional parameter names serve only as
documentation. They introduce no bindings and have no effect on type identity
or ABI compatibility. Calls remain positional. Function declarations still
require distinct parameter names.

### Function attributes

Function and method definitions may carry `@inline`, `@inline(always)`,
`@inline(never)`, and `@test` attributes. Attribute names and arguments are
validated during semantic checking. `@inline` supplies an optimization hint,
`@inline(always)` requests aggressive inlining, and `@inline(never)` prevents
inlining. These attributes do not change the source-level function type or
calling convention. In multi-unit builds, the backend runs the inliner while
the complete module is visible so `@inline` functions can be considered across
the later code generation unit split. The attribute remains a hint, and the
backend may retain a call when inlining is impossible or rejected by LLVM.

`@test` declarations are available only in test mode. They participate in
normal name resolution and type checking when compiling with `ryo test` and
are removed from the ordinary build view before name resolution. A reference
from ordinary code reports a test-only declaration diagnostic. Test-only
declarations may call ordinary declarations. Attributes on interface methods
and effect operations are rejected because those declarations have no function
body. `@test` cannot be applied to an external declaration, an export,
or a control implementation.

## Type queries

`typeof(expression)` denotes the static type of an expression, while
`typeof(type_expr)` denotes the type denoted by `type_expr`. Both forms are
valid wherever an ordinary type is accepted and neither evaluates its operand
nor produces a runtime type value. The expression form follows ordinary value
lookup. The type form follows type lookup; a generic type parameter is a valid
type operand. In a function signature, value parameters are not in scope: a
same-named outer binding is resolved there, while function parameters become
visible in the body.

The expression must have a uniquely determined type under ordinary type
inference. A query may depend on generic parameters; substitution resolves that
dependence when the generic declaration is specialized. Calls inside a query
are checked for type correctness, but their runtime effects are not required
because the operand is unevaluated.

## Conditional compilation

### General rule for control structures

Every control structure, including any added in the future, must apply the
same rule wherever a constant expression determines which code can execute.

1. Parse the entire construct. Syntax errors are errors even in discarded code.
2. Check and evaluate the controlling expressions needed to make the decision,
   in the order defined by the construct. If the decision depends on generic
   arguments, defer it until those arguments are concrete.
3. Discard the parts excluded by that decision before checking their contents.
   They contribute no imports, name resolution, type constraints, effects,
   control flow, compile-time diagnostics, or generated code.
4. Fully check the selected code and every alternative that still depends on
   runtime values. Apply the same rule recursively within each retained part.

Selecting a block at compile time preserves its scope and the behavior of
`return`, `break`, and `continue`. Operations in the block may still execute
at runtime. A nested selection cannot remove an enclosing runtime dependency
for [compile-time diagnostics](#compile-time-diagnostics).

### Conditional branches

An `if` without a `case` pattern selects a branch at compile time when its
whole condition is a [constant expression](constants.md#constant-expressions)
of type `bool`. Literals, ordinary and generic constants, type predicates, and
compilation environment constants use the same evaluation rules as in generic
constant bodies. Integer truthiness is invalid.

Evaluate conditions in source order, stopping at the first true condition.
If all are false, select the final `else` if present. Conditions following
a compile-time match receive syntax checking only.

At module scope, every reached condition must evaluate to a compile-time
`bool`. A runtime dependency is an error, including in a reached `else if`.
Selected imports and declarations belong to the enclosing
source file and module under the ordinary import and visibility rules. Selected
imports alone cause module loading. Nested conditional declarations follow the
same rules. Only the dependencies needed to decide a condition must be
available independently of that condition's own selection. These include
alias targets for type comparisons and field types for layout queries.
An unresolved or cyclic selection dependency is a compilation error.
Other declarations may use selected imports and are checked after selection.

In a function, a condition that depends on runtime values must have type
`bool` and retains ordinary control flow. Both alternatives are checked.
Each nested `if`, including an `else if`, follows the same rule independently.
A constant condition can therefore eliminate part of a runtime chain.
An `if case` in an ordinary function remains a runtime pattern match.

### Loops and switches

A `while` condition follows the same Boolean evaluation rules. A constant
`false` removes the entire loop. Its body must parse but receives no semantic
checking. A constant `true` retains a runtime loop, including its ordinary
`break` and `continue` behavior. Only a reachable `break` targeting that
loop allows execution to continue after it. A runtime condition retains both
the test and the loop body.

A `switch` with a constant scrutinee selects a single case at compile time.
Integer and Boolean case expressions are evaluated in source order until
the first match. Enum selection checks the matching variant pattern and
binds its payload in the selected block. Later labels and all unselected
bodies receive syntax checking only. The `_` case is a fallback regardless
of its position. If there is no match or fallback, a scalar switch disappears
and an enum switch reports a missing case for the selected variant. A
runtime switch checks all cases.

The syntax is defined in [Syntax](syntax.md). Compilation environment values are
specified in [Conditional Compilation](conditional-compilation.md).

## Compile-time type predicates

`A is B` produces a typed `bool` constant by testing type identity or matching
a type structure. Its left operand denotes a type, not a value whose runtime
type is inspected. Syntax is defined in [Syntax](syntax.md#5-expressions).
The predicate is resolved at compile time and generates no runtime type test.
Its Boolean result may be used by ordinary expressions and control flow.

The complete left operand must be a valid type in the surrounding scope,
including every nested type argument and referent. Matching cannot turn an
unresolved name into a capture or suppress an invalid operand on a constructor
mismatch. Only the right-hand pattern may introduce captures.

### Type identity

When the right operand contains no captures, `is` tests exact type identity
after generic substitution and transparent alias normalization. Representation,
implicit conversion, and assignability do not establish identity. Distinct
nominal declarations remain distinct, including a newtype and its
field types. Access qualifications and all other identity-bearing type
components remain significant.

```ryo
type UserId = u64;
type AccountId = UserId;

const first = UserId is u64;       // true
const second = AccountId is u64;   // true
const same = UserId is AccountId;  // true

type DistinctId(u64) struct {}
const distinct = DistinctId is u64; // false
```

### Structural patterns and captures

A type pattern matches constructors recursively after alias normalization.
`[N]T` matches or captures an array length and its element type. `[_]T`
matches a fixed-size array of any length and its element type without binding
the length. Pointer and slice patterns match
their qualification and referent type; tuple patterns match ordered elements
and arity. Other type constructors retain all components of their ordinary
identity. A nominal generic pattern matches only instances of the same
declaration, then matches its ordered type and constant arguments. Matching
does not unwrap a nominal type to inspect its underlying representation.

Tuple patterns may end in one rest marker. `(...)` matches every tuple,
including `()`, and rejects non-tuple types. `(A, B)` still matches exactly
two components; `(A, ...)` matches at least one component. A rest marker
after a nonempty prefix may bind the remaining tuple type, as in
`(Head, ...Tail)`. The remainder is `()` when the prefix consumes all
components. The rest marker must be last; it is pattern syntax, not a tuple
type or value constructor. These patterns may be nested in other patterns.

Rest bindings follow the ordinary type-capture rules below, including
existing-name references, repeated-capture equality, and successful-match scope.

An unqualified identifier may introduce a capture when it occupies a complete
nested type position, an entire array-length position, or an entire generic
argument position. The enclosing constructor must be known. A visible name
always refers to its existing binding; a pattern does not shadow it. Otherwise
the identifier introduces a new capture of the kind required by that position.
Qualified names and the outermost bare type name are references, never captures:
`T is Unknown` is invalid if `Unknown` does not resolve to a type. A name of the
wrong kind is an error, not a new capture or a failed match.

Type captures bind types. An array-length capture binds a typed `usize`
constant; a generic value-argument capture retains the corresponding
parameter's integer or Boolean type. Repeated occurrences of a capture must
have compatible kinds and match the same type identity or normalized constant
value. For example, `(U, U)` requires two identical element types.

Captures are direct extraction, not algebraic inference. In `[N + 1]U`, `N`
must already be bound; the matcher does not solve for it. Existing value
expressions in patterns obey ordinary constant-expression and type-position
requirements. Mutable local variables cannot supply pattern lengths or generic
value arguments. All captures are established together on a successful match;
a failed match exposes no partial bindings.

```ryo
const element_size(T): usize = {
    if T is [N]U {
        const length = N;
        var buffer: [length]U;
        return sizeof(U);
    }
    return sizeof(T);
};
```

Here `N` and `U` come from the matched type, not mutable execution-frame state.
They may participate in type construction under the usual validity rules.
Structure mismatch produces `false`; an invalid type, unresolved reference,
or invalid constant expression remains an error wherever semantic checking is
required.

### Conditional binding scope

A successful pattern introduces immutable bindings into the remainder of its
`&&` condition and the corresponding true branch. Parentheses preserve this
scope. Each following conjunct can use bindings established by preceding
conjuncts:

```ryo
if T is [N]U && U is u8 {
    var bytes: [N]u8;
}
```

In a generic constant body, an `if` condition using `is` selects a compile-time
type pattern after generic substitution. Captures from a successful match are
available in that `if` branch. `switch` selects values or enum variants; it
does not select types. Use `if T is Pattern` for type-dependent computation.

Bindings do not escape to the `else` branch or beyond the conditional. Neither
`||` nor `!` exports captures from its operands; a capture from one `||` operand
is not visible in another. Their operands may still contain local conjunctions
that use their own captures. Saving a predicate's Boolean result in a binding
does not save or export its captures. No bindings are recovered from a later
test of that Boolean or from an early return on the opposite path.

### Dependent predicates and constant expressions

A predicate depending on unresolved generic parameters remains symbolic until
the required arguments are concrete; an unresolved match is not `false`.
This applies to either operand of a type identity test, including `typeof`
queries of bindings introduced by ordinary tuple iteration or parameter-pack
iteration. Pack names themselves are available only to expansion syntax.
Successful capture bindings retain their dependency on that match. They are
not inferred independently from uses in its branch.

Type predicates are constant expressions. Captured value bindings are constant
sources, subject to their successful-match scope. Storing a predicate result
or a captured value in `var` does not make reads of that variable constant
expressions. The constant-expression and type-construction boundaries remain
those defined in [Constants](constants.md#constant-expressions).

In generic constant bodies, predicates use
[selected-branch specialization](generic-constants.md#specialization-and-selected-branches).
Pattern captures are supported in those bodies' `if` branches.
In ordinary functions, a predicate used as an `if` condition follows
[conditional compilation](#conditional-compilation), including selection
after substitution of generic arguments.
A predicate produces a Boolean value; it does not introduce type-valued
constants or conditional type aliases.

## Product types

Ryo supports nominal structures, positional tuples, and anonymous structures.
These forms answer different questions:

| Feature | Purpose |
| --- | --- |
| Nominal structure | A declared type with its own identity, visibility, and methods |
| Anonymous structure | A structural type whose components have field names |
| Positional tuple | A structural product whose components have positions |
| Aggregate constant | A compile-time value of an existing aggregate type; its rules are in [Constants](constants.md#aggregate-constants) |
| Contextual initializer | Construction syntax that obtains its type from context |

Equal field shapes do not make two nominal declarations the same type. Aliases
preserve type identity; newtypes create a distinct identity. Aggregate transfer
copies component values, including shallow pointer and slice copies. Constant
evaluation does not add ownership or lifetime extension. Ordinary functions do
not become callable at compile time merely because all arguments happen to be
constants.

### Tuple syntax and identity

Use parentheses for tuple types and values. Components are positional and have
no field labels.

| Form | Type | Value |
| --- | --- | --- |
| Empty product | `()` | `()` |
| One positional component | `(i32,)` | `(1,)` |
| Positional product | `(i32, bool)` | `(1, true)` |

`(T)` and `(value)` are grouping, so a one-component tuple requires the comma.
Trailing commas are permitted. The empty tuple is the unit type. Named empty
structures remain distinct from `()`.

A tuple is interned by its ordered component types after alias normalization.
`type Pair = (i32, i32);` creates an alias with no new nominal identity or
method owner. There is no implicit conversion between a tuple and a nominal
structure, even when their component types match.

### Anonymous structure types

Allow `struct { field Type, ... }` wherever an ordinary value type is accepted,
including function results, parameters, annotations, aliases, and generic type
arguments. Anonymous fields are always accessible and take no visibility modifier.

```ryo
func size() struct { width i32, height i32 } {
    return {width: 800, height: 450};
}

let dimensions = size();
fmt.print(dimensions.width);
```

The return annotation is a type; its field names do not declare local variables.
Type entries use `name Type`; initializer entries use `name: expression`.
Anonymous structure identity consists of the ordered field names and normalized
field types. Repeated identical shapes denote the same type; changing field
order changes the type. Duplicate field names are invalid. The empty anonymous
`struct {}` is distinct from `()` and from nominal empty structures.

`type Size = struct { width i32, height i32 };` aliases the structural type.
Existing `type Size struct { width i32, height i32 }` declares a nominal type.
An alias creates no method owner. There is no implicit conversion between
anonymous and nominal structures, between differently ordered structure types,
or between structures and tuples. Anonymous structures use `.field` access and
the existing component-copy and addressability rules.

### Product inference and construction

Expected tuple types provide component contexts. Without an expected type,
infer each component separately and apply ordinary scalar defaulting; unrelated
tuple components do not need a common numeric type. Ordinary representability
checks, lossless implicit scalar conversions, and explicit scalar conversions
apply independently to each initializer component.

Tuple initializers evaluate their components once in written order. An already
typed tuple value does not acquire another tuple type through implicit
per-element conversion; reconstruct it with the required element conversions
explicitly. `nil` components still need a type context. Constant-specific rules
are defined in
[Constants](constants.md#aggregate-constants).

### Tuple results, access, and destructuring

Every function still has exactly one result type. Multiple-result notation is
simply a tuple result:

```ryo
func dimensions() (i32, i32) { return (800, 450); }

let size = dimensions();
fmt.print(size[0]);
(width, height) := dimensions();
```

Reuse indexing for positional tuple projection. The index must be a
nonnegative compile-time integer less than the arity; its selected component
determines the result type. A runtime index is invalid even when all components
have the same type; use an array for homogeneous dynamic indexing. This avoids
new `.0` selector syntax and its lexical interactions with floating literals.

Allow tuple types wherever an ordinary value type is allowed, including arrays,
generic arguments, enum payloads, and function results. Accept explicitly
written `()` results as well as omitted unit results. Return a nominal or
anonymous structure when the result needs named fields. Tuple result types do
not declare named return variables.

Initial destructuring supports positional tuple local declarations with nested
patterns and `_` for discarded components. Evaluate the right-hand side once;
bindings receive ordinary component-value copies, not implicit references.

Component projections of an addressable mutable tuple are mutable locations.
A value-only tuple projection is not itself a location, though explicit
address-of may materialize storage for a temporary tuple result. Such storage
follows the general expression-context lifetime and binding-extension rules.
Copying or returning a reference does not extend it.

### Compile-time tuple expansion

The statement `...tuple |item| { ... }` expands its body once for each
component in tuple order. A tuple's arity and ordered component types are part
of its static type, so its values may be computed at run time; expansion does
not require compile-time element values. The iterable expression is evaluated
once, and each component value is copied into that iteration's mutable `item`
binding. Assigning to `item` changes only that copy.

In `...tuple |index, item| { ... }`, `index` is a zero-based `usize` constant.
It can project the corresponding component of another tuple as `other[index]`.
The same index binding is available when iterating a parameter pack.
Either binding may be `_`. Named bindings must be distinct, even for an
empty expansion. Each iteration has a separate lexical scope. `break` and
`continue` target the nearest tuple expansion or `while` loop.
`return` exits the enclosing function or compile-time constant evaluation.
Expansion is a statement and produces no value. Expanding `()` or an empty
pack executes no bodies.

A `catch` clause block introduces neither a callable nor a loop boundary.
An explicit `return` exits the enclosing callable and is checked against its
result type. `break` and `continue` target the nearest enclosing loop or tuple
expansion and require such a target. A nested function literal introduces its
own callable boundary and cannot target an outer callable's loops.
These statements have no normal completion, so a catch branch ending with
one does not constrain the catch expression's result type. Normal completion
supplies the catch block's final expression, or `()` when absent. Scope-exit
cleanup runs for every exited scope on either path. Assignments in a catch
block update the original outer variables under ordinary lexical scope rules.

### Contextual structure initialization

Use `{ ... }` as an expression when a unique expected nominal or anonymous
structure type is available:

```ryo
const RED: Color = {r: 230, g: 41, b: 55, a: 255};
```

Expected types may also come from checked function parameters, return types,
assignments, or enclosing aggregate fields. `let value = {x: 1, y: 2}` remains
invalid without a type context. Anonymous types can be written explicitly;
the language does not infer an anonymous structure type from an unannotated
initializer. No search through all declared structures is performed. Privacy,
required fields, duplicate fields, conversions, and evaluation order match the
ordinary constructor. Existing `Color{...}` remains available everywhere.

Initializers check the complete field set and use the expected type's field
order for storage. Evaluate fields in written initializer order. A differently
ordered initializer can construct the expected type; an already typed structure
value does not implicitly change type through field reordering.

Type expressions retain `struct { field Type }`; contextual initializers use
`{ field: expression }` without a prefix. Do not additionally support
`struct { field: expression }`, `.{...}`, or labeled tuple literals.

The parser recognizes initializer syntax without resolving its expected type.
Type checking supplies and validates that type later. At the start of a
statement, or where a control-flow or function body is required, `{` begins a
block; a standalone initializer expression must be parenthesized. In expression
position, `{ identifier :` begins a field initializer; other nonempty brace
forms are blocks, and an empty `{}` is an initializer. Parenthesize an empty
initializer when needed to make its expression position explicit.

Empty initialization is valid only when the expected structure has no required
fields; it introduces no implicit zero initialization or field defaults.
Initializer fields use `name: expression`, which is not a statement form.

### Product methods, protocols, and layout

Tuples and anonymous structures have no declaration-owning module or private
fields. Aliases do not create ownership. Use nominal structures when custom
methods, private representation, or domain identity matter. User interface
instances for a tuple or anonymous structure follow interface-module
authorization; a local alias must not grant new authority to implement foreign
interfaces.

The compiler does not derive interface instances from product structure.
The [standard tuple equality instance](equality.md) requires each component
to implement `Eq` for its own type. The intrinsic comparison of two unit values
does not itself supply interface evidence.

Use shared product storage and projection machinery while preserving nominal
identity and field/position distinctions in semantic types. Source field order
does not promise a portable C ABI. Tuples and anonymous structures are ordinary
Ryo values; C records still require the explicit representation and boundary
rules of [C Interoperability](c-interop.md).

### Instance declarations

In `instance C for T`, name resolution binds `C` and type checking classifies
the resolved declaration after alias expansion. An interface instance provides
evidence for a constraint on `T`. An effect instance provides operations for
a handler of type `T`. The two forms have separate overlap checks and dispatch
rules, so an interface method and an effect operation may share a name on
the same target. Members of `interface`, `effect` and `error` declarations
are private by default, even when the enclosing type is public. Each method
or operation may be marked `pub`. Only the defining module can access a
private member. A private interface method or effect operation restricts
implementations to target types defined in that module. Errors are handled
with `catch` and cannot have instances.

Interfaces are compile-time method-set constraints, not runtime value types.
An interface constraint is discharged by a unique explicit interface instance
for its target type, declared with `instance I for T { ... }` as specified in
[Interfaces](interfaces.md#2-method-owners-and-interface-instances). Effects are nominal operation sets and are not ordinary
value types; their
generic arguments and bounds follow [Effect System](effect-system.md).
An interface bound entails its transitively embedded prerequisite bounds for
the same target, with generic arguments substituted. Each entailed bound uses
its separately declared instance and preserves that interface's method owners.
`Self` is bound in interface method specifications and method implementations
as specified in [Interfaces](interfaces.md), and denotes the target type inside
an effect implementation as specified in [Effect System](effect-system.md).
In `body |> provider`, the provider value installs a handler for the lexical
extent of `body`. Row parameters have a
distinct kind and cannot stand for value types or constants. The
[handler typing rules](effect-system.md#implementations-and-handlers) determine both
the resulting value type and the remaining effect requirements.

### Imported symbols

Top-level declarations, named structure fields and type-owned methods are
private to their module unless marked `pub`. This rule also applies to the
Ryo name of a [C export](c-interop.md#function-pointers-and-callbacks).
`export "C"` always exports the native symbol regardless of `pub`.
See [Visibility](modules.md#visibility) for member access and instance visibility.

The selected project directory defines the Root Module and the base for all
ordinary imports, including transitive imports. The `std/` prefix selects the
toolchain's standard library search root. All physical modules follow the same
[directory rules](modules.md#path-resolution-requirements). Only the Root Module's `main`
is the program entry function; imported `main` declarations are ordinary
functions. Project selection and path resolution follow [Modules](modules.md).

An explicit qualified import binds a module qualifier, and a named import binds
selected exported symbols to direct names in the importing file. Name
resolution establishes the symbol identity before type arguments, calls,
selectors, patterns, effect bounds, or visibility checks are applied. A named
import therefore has the same type identity, generic signature, variant
identity, and member semantics as the symbol reached through a module
qualifier. The import form changes only the source spelling and the available
binding.

For a module-qualified member, name resolution determines whether the member
exists and is accessible before validating its use. The selected declaration
has the same identity in value, call, and type contexts. A missing member is a
name-resolution error; using an existing member as an unsupported kind of
expression or type is a separate validity error. Local bindings may shadow a
module qualifier, in which case member access follows the local value's type.

The named form supplies no module qualifier. A reference using the source
module's default or explicit qualifier requires a separate qualified import.
Named imports are file-local bindings; they do not modify the exporting module,
re-export declarations, or expose the exporting module's imports. Conflicting
bindings and targets that are private, absent, or not exported are compile-time
errors. Complete lookup and import-graph rules
are specified in [Modules](modules.md#imports).

### Variable declarations

`var` and local `:=` declarations introduce mutable variables. `let` introduces
an immutable variable with a required initializer. The initializer is evaluated
once when the declaration executes and follows ordinary type inference and
conversion rules. An immutable variable retains an ordinary runtime type and
storage location. Its initializer does not make its name a constant expression.
Only `const` introduces a compile-time constant binding.

An immutable variable cannot be reassigned, including through compound
assignment. Its aggregate fields and array elements are read-only locations,
and taking their addresses produces read-only pointers. Reading a pointer or
slice value retains its declared pointee or element access capability, so
`let` does not make referenced storage read-only. Pointer-receiver calls and
array-to-slice conversions respect these location capabilities. Lexical scope,
shadowing, lifetime, and capture rules otherwise apply unchanged.

### Global variables

A `var` declaration at module level declares one mutable storage location for
that module binding, with program lifetime. Functions, test blocks, qualified
imports, and named imports refer to the same location. Ordinary type inference,
assignment, copying, and addressability rules apply. A global participates in
the module declaration namespace. Module-level `var`, `let` and `const` bindings
are private unless prefixed with `pub`. Local bindings may shadow them.
A module-level `let` has the same storage lifetime and runtime initialization
order, with read-only access after initialization. Typed module-level `const`
bindings remain compile-time values and also have
read-only locations when their addresses are taken, with program lifetime.
Untyped constants have no addressable location; the distinction is specified in
[Constants](constants.md#compile-time-value-bindings).

Global storage is zero-initialized before any explicit initializer runs.
An explicit initializer runs once before program entry or the first test.
Imported modules initialize before their importers. Within a module, files are
visited in lexical filename order and declarations in source order. A global
referenced directly by another initializer is initialized first, including
forward references; cycles in these direct dependencies are errors. Calls in
initializers observe the current contents of global storage and do not add
implicit dependency edges from the called function's body. Unhandled effects
cannot escape an initializer.

### Values and storage

Object lifetime and mutability are independent. The authoritative rules for
named and anonymous objects, expression contexts, subobjects and reference
propagation are in [Object storage and lifetime](pointers-and-slices.md#object-storage-and-lifetime).
A constant initializer does not give a writable object `const` qualification.

Runtime values stored in variables, fields, and enum payloads have their
declared type. Copying, parameter and result transfer, aggregate components,
and the separation between value semantics and physical calling convention
are specified in [Value Semantics and Parameter Passing](value-semantics.md).
The language does not implicitly allocate or release heap storage. Array
storage and pointer or slice access are specified in
[Fixed-Size Arrays](fixed-arrays.md) and
[Pointers and Slices](pointers-and-slices.md).

In `switch` and `if case`, a payload pattern `_` matches the selected variant
without introducing a name or copying its payload into a local binding. The
scrutinee remains usable after the match.

A runtime `switch` over an enum uses enum patterns and must cover each variant
exactly once unless it has a `_` case. A `switch` over an integer or Boolean
value uses constant-expression cases convertible to the scrutinee type.
Runtime case values must be unique after conversion and generic substitution.
`_` is an optional default case and may occur once. It handles the value only
when no explicit case matches, regardless of its position. The scrutinee is
evaluated once and cases do not fall through. Without a default, a scalar
switch with no matching case executes no case body. [Conditional compilation](#conditional-compilation)
defines selection for constant scrutinees in functions and generic constants.

Type-dependent selection uses `if` with `is`; a type is not a `switch`
scrutinee.

Array representation, inferred-length syntax, initialization, indexing,
`.len`, and array-specific constant requirements are specified in
[Fixed-Size Arrays](fixed-arrays.md).

Deferred calls use ordinary value-passing rules at registration and execute on
lexical scope exit, as specified in [Defer](defer.md) and
[Value Semantics and Parameter Passing](value-semantics.md).

## Type Inference

Inference is local to an expression and its enclosing statement. Operand
types, declarations, expected result types, function parameters, and explicit
type arguments contribute information together; source evaluation order does
not select a type. The result must be determined before the expression is
accepted. An expected type is required for expressions such as `nil` and
payloadless generic enum variants when their type cannot be inferred from
other expressions.

A generic enum variant constructor may omit the enum's generic arguments when
its payload and expression context together uniquely determine every argument.
For `Option[T]` with a variant `Some(T)`, `Option.Some("hello")` determines
`T = [5]u8`. An expected enum type can supply arguments absent from the
selected payload: returning `result.Result.Err(err)` from a function with
result type `result.Result[[]T, AllocationError]` determines both arguments.
Function parameter types, explicit function generic arguments, and an expected
call result type contribute through the same expression inference rules.

The same rules apply to enum constructors in constant expressions. For example,
`const x = Option.Some(1);` infers `Option[i32]`, and the annotation in
`const y: Option[Option[u8]] = Option.Some(Option.None);` supplies the inner
variant's type. Explicit arguments must agree with the expected type. Each
payload must itself be a constant expression.

When `Self` denotes an enum, selecting a variant through `Self` fixes every
type and constant argument to the corresponding argument of the current
owner. In a method of `Option[T]`, `let x = Self.None;` therefore determines
the type of `x` without an expected type. A conflicting expected type is an
error. In `return Option.None;`, a result type of `Self` supplies `T` through
ordinary inference.

For `Variant[B, C]` with variants `First(B)` and `Second(C)`,
`Variant.First("hello")` determines `B = [5]u8` and leaves `C` undetermined.
`Variant.Second(true)` determines `C = bool` and leaves `B` undetermined.
Each construction needs additional context or a complete explicit argument
list, such as `Variant[[]const u8, bool].First("hello")`. Separate statements do
not share inference variables.

Integer, floating-point, character, Boolean, and string literal typing, constant evaluation,
contextual conversion, generic inference, and category-specific defaulting follow
[Constants](constants.md). Integer primitive ranges and
runtime conversions follow [Primitive Types](primitive-types.md).
Floating-point operations and conversions follow [Floating-Point Types](floating-point.md).

An untyped literal can participate in inference for a call, but it cannot make
a rigid type parameter concrete inside a generic declaration. Rigid
parameters are resolved only by a concrete instantiation and its propagated
constraints.

Compile-time value bindings use `const`. Their scope, constant requirements,
and per-use contextual typing are defined in
[Constants](constants.md#compile-time-value-bindings). An untyped binding has a
constant category rather than a runtime type; a typed binding retains its
concrete type at every reference.

### Inference variables

An inference variable denotes a type not yet determined by the source
context. It may be assigned a type while solving the equations for the
enclosing expression. Variables are distinct from declared generic type
parameters: a variable is a temporary unknown to solve, while a generic
parameter is a named symbolic type with an identity and a scope.

An inference variable is determined by all available equations, including
expected types and the parameter/result types of a call. A generic argument
that remains undetermined after those equations are considered is an error;
the program may provide that argument explicitly.

### Generic argument inference

For a generic use without an explicit argument list, each type parameter and
integer, Boolean, or byte-array constant parameter starts as a distinct
unknown in its own domain.
The actual argument types and an expected result type constrain the
substituted signature. Matching a parameterized type recursively compares
type arguments and integer or Boolean constant arguments. A byte-array
parameter additionally matches a constant `[N]u8` value, including an untyped
string literal. For example, matching `[N]T` with
`[3]i32` determines `N = 3` and `T = i32`; matching `Tagged[B]` with
`Tagged[true]` determines `B = true`. These equations are solved
together; argument order does not choose a solution. Conflicts are errors,
and every parameter must be uniquely determined. An explicit argument list
is checked against the same signature requirements. For functions and generic
constants without a parameter pack, leading integer parameters may be omitted
when their values are determined by the lengths of supplied byte-array value
arguments. For example, `[N: usize, S: [N]u8]` accepts `["hello"]` and infers
`N = 5`. Supplied arguments occupy the remaining trailing positions; other
partial explicit argument lists are not defined.

For example, given `func copy[T](destination: []T, source: []const T) usize`,
`copy(destination, source)` infers `T` from the slice element types; the
explicit call `copy[u8](destination, source)` remains available. In a generic
caller, the inferred element type may be one of that caller's type parameters.

An untyped constant argument contributes its category and exact value. Other
arguments, the expected result, and propagated generic constraints may select
an admissible concrete type. Conflicting types are an error. After signature
inference, constants that still need a type use the category-specific defaults
in [Constants](constants.md).
A type or value parameter left undetermined after literal defaulting and all
signature inference equations remains an inference error.

The same inference rules apply to generic parameters declared by an
Interface-instance method. The checker first resolves the interface method
owner, then infers or validates the method's complete argument list against
the substituted method signature. Method constraints validate the inferred or
explicit arguments and remain obligations when their terms contain rigid
parameters. The method argument list is complete when explicit; partial
method argument lists are invalid.

Type-owned method calls apply the same inference equations to the owner's type
and constant parameters. When the owner argument list is omitted, each owner
parameter starts as an inference variable. The checker substitutes those
variables into the selected method signature, then matches the call arguments
and expected result against that signature. The owner's parameters and the
method's own parameters are solved together, including type, integer, Boolean,
and byte-array constant parameters. An explicit list on the owner fixes the
owner parameters only. An explicit list on the method fixes the method
parameters only. Each explicit list must be complete.

After signature inference and literal defaulting, an entirely undetermined
owner parameter may obtain the corresponding argument from the current method
owner, provided both owners resolve to the same nominal declaration. This
context is available in Type-owned and Interface-instance method bodies.
Argument and expected-result evidence takes precedence, so a call may infer a
different specialization of the same declaration. This rule does not select an
unrelated declaration with the same name and does not inspect the callee body.
A parameter constrained to a partially known compound type still requires a
unique solution.

Every owner parameter must be determined before validating the owner and
checking its constraints. An unresolved parameter is an inference error, with
the undetermined owner parameters identified in the diagnostic. Conflicting
signature evidence is an error and does not cause a retry with the current
owner's arguments. Value-form calls retain the owner's arguments from the
receiver type. Selecting a method through `Self` fixes the complete current
owner binding.

Known argument and expected-result types provide exact evidence for an
inferred type parameter. Numeric widening applies after that parameter has
been determined; inference does not search for a wider replacement to
reconcile conflicting evidence. Thus `same[T](a T, b T)` called with typed
`i8` and `i32` arguments fails inference in either order, while explicitly
calling `same[i32]` accepts both through value conversion. By contrast,
`f[A, B](a A, b B)` infers the two argument types independently; its body's
common-type computations are checked using that substitution.

Likewise, typed `f32` and `f64` arguments do not infer a shared `T` for
`same[T]`; explicitly calling `same[f64]` permits the floating-point widening.

For binary operations governed by common-type rules, a single unknown
operand type receives the known other operand's type as context.
Independently known operand types select the common type. For arithmetic
with two unknown operands, a numeric expected-result type supplies their
context before literal defaulting. Instance-backed equality instead follows
the ordered operand inference rules in [Equality Protocol](equality.md).

When the left operand of `+` or `-` resolves to a data pointer, its type
determines the result. The integer offset is inferred independently.
For example, `p: *T` and `n: N` in `p + n` require `Complete(T)` and
`Integer(N)`. A bare rigid parameter with no pointer constructor still
follows the numeric common-type rules.

### Unification

Unification solves equations between inferred types. It may bind an inference
variable to a type or to another inference variable, subject to the occurs
check. If both sides have the same type constructor, their corresponding
arguments are unified recursively. Aliases are normalized before identity is
compared. Two incompatible known constructors or nominal identities conflict.

`Never` has no normally produced value and can satisfy a required expression
type without imposing an equality on that type. This does not make `Never` a
general-purpose subtype or a value that can be stored and used normally.

For a callable declared with `noreturn`, the checked result is `Never`, so a
call to that callable has type `Never` and terminates its current evaluation
path. Its body must have no reachable normal completion; a return expression
that itself has type `Never` is permitted because it does not return normally.
An `extern "C" func` may declare `noreturn` as a contract for its native
implementation.

Field access and dereference on a Never-valued operand have type `Never`.
An index expression has type `Never` when its base or index cannot complete
normally. Evaluation follows the ordinary base-before-index order and stops
at the divergent operand; no element location or element read is produced.
Address-taking and assignment also terminate when their location operand
diverges. In an assignment, this occurs before evaluation of the right-hand
side. A Never-valued destination supplies no value-type context for that side.

Unification does not choose an arbitrary type to satisfy an interface or
operation rule. If the source context does not determine a required argument,
the argument remains an inference error.

## Generic Parameters

### Compile-time value parameters

A function parameter declared `const name: Type` binds a compile-time value
from an ordinary call argument. Its type must be an existing generic value
parameter type: a built-in integer, `bool`, or fixed byte array, including
aliases. The argument must be a constant expression; a runtime variable does
not qualify even when initialized from a constant. Enclosing generic constant
parameters may be forwarded symbolically until specialization.

Each such parameter introduces a hidden generic value parameter, without an
explicit generic argument slot. Ordinary signature inference still determines
declared parameters such as `N` in `const text: [N]u8`. Specializations are
identified by the converted constant values together with the other generic
arguments; different values have distinct instances, and equal values reuse
an instance. A `const` parameter is immutable and available as a constant
expression throughout the function body. It has no runtime argument slot;
runtime uses materialize its value inside the specialization. Parameter names
retain their ordinary scope and are not made visible in signature types.
This modifier does not make the function a compile-time computation.
It is supported on ordinary functions and type-owned methods, for fixed
parameters only. Interface and effect operation signatures and foreign
function boundaries do not admit `const` parameters.

A generic parameter is either a type parameter or a compile-time value
parameter. In `T: Reader`, `T` is a type parameter constrained by an
interface. When the constraint resolves to a built-in integer type, as in
`N: u8`, `N` is an integer constant parameter. When it resolves to `bool`, as
in `B: bool`, `B` is a Boolean constant parameter. A fixed byte-array
constraint `[N]u8` declares an array-valued constant parameter, as in
`S: [N]u8`. A symbolic length `N` must be declared as an integer parameter;
its omission at an application follows [generic argument inference](#generic-argument-inference).
Aliases to built-in integers, `bool`, and fixed byte arrays retain their value
kinds; distinct named types do not. Slice types such
as `[]const u8` are not generic value parameter constraints. Other
non-interface constraints are errors. Integer constraints specify the value
kind and representable range; they are not interface obligations.

Type and constant parameters may be declared by generic functions, parameterized
aliases, structures, enums, interfaces, and effects. An effect operation may
declare its own type and constant parameters. Methods on parameterized named
types carry the owner's complete parameter list and may declare additional
method parameters. The owner and method argument lists are separate.
Effect-set parameters used in function types and `uses` bounds are a separate
parameter kind with the rules in [Effect System](effect-system.md); they are
not type parameters or compile-time value parameters.

Type, integer, Boolean, and byte-array constant arguments occupy one ordered
generic argument list. Each argument is checked against the corresponding
parameter's kind. A type argument cannot satisfy a value parameter, and a
constant cannot satisfy a type parameter. Type, scalar-constant, and
byte-array inference use separate domains and equations; a value is never
represented as a type or unified with a type variable.

Type parameters are inferred by matching parameter types and an expected
result type as specified above. Integer and Boolean constant parameters are
inferred by matching constant arguments embedded in those types. A byte-array
parameter's length is inferred by matching its constant argument to the
`[N]u8` constraint. For example,
a parameter of type `[N]T` matched with an argument of type `[3]i32`
determines `N = 3`
and `T = i32`; a nominal type `Flagged[B]` matched with `Flagged[true]`
determines `B = true`. An expected result type can provide the same
information. Every inferred argument must be uniquely determined. The compiler
does not inspect a function body or runtime values to guess a generic argument.
Thus a
parameter used only in the body, as in
`func value[N: u8]() u8 { return N; }`, requires an explicit argument such as
`value[3]()`. The result type `u8` gives no information about the value of
`N`.

For example, `func foo[N: u8](a: *i32) u8 { if *a > 0 { return N; } return N + 1; }`
cannot infer `N` from `foo(&x)`, because neither the parameter type nor the
result type depends on the value. The call must provide `foo[7](&x)`. By
contrast, `func first[N: usize, T](xs: [N]T) T` can infer both parameters from
an argument of type `[3]i32`, producing `N = 3` and `T = i32`.

A local `var x: I = expr` or `let x: I = expr` whose complete annotation
resolves to an interface, constraint alias, or interface composition requires
an initializer. Infer its type as for the corresponding inferred declaration,
then check that the inferred type satisfies every
constituent of `I` at the declaration. The variable retains that concrete type
for member access and subsequent reads. A `var` retains its existing assignment
capability. This rule excludes globals, constants, and nested annotations.

A direct function parameter annotation that resolves to an interface, constraint
alias, or interface composition introduces a fresh, inferred type parameter with
that constraint.
`func render(value: Drawable)` is equivalent to
`func render[T: Drawable](value: T)`. Each parameter introduces an independent
type: `func render(a: Drawable, b: Drawable)` permits different argument types.
Use an explicit shared type parameter to require identical types. Anonymous
parameters are inferred from calls and have no explicit generic argument slot;
explicit arguments continue to refer only to declared generic parameters.
This shorthand applies only to the complete parameter annotation, not nested
types, fields, local variables, or result types, and follows the support boundaries
of the corresponding explicit generic declaration. A variadic annotation
`args: ...Drawable` introduces a fresh constrained parameter pack.

Parameter packs are compile-time sequences. A declaration may use a concrete
element type, an unconstrained homogeneous type parameter, a constrained
heterogeneous type pack, or `any` to infer a heterogeneous pack. For example,
`func sum[T](args: ...T)` has one inferred element type shared by every element,
while `func render[T: Display](args: ...T)` checks each element against
`Display` independently. `T` in a constrained pack denotes the element under
that constraint. Pack declarations are supported on functions, methods,
interface methods, and effect operations. Pack shapes are checked per call,
including control effect implementations.

An explicit final type pack `...T` on a function, method, or interface
instance binds an ordered sequence of zero or more types. In a tuple type
`(A, ...T)`, substitution appends the sequence after the fixed prefix.
For an empty pack, `(...T)` becomes `()` and `(A, ...T)` becomes `(A,)`.
An interface constraint on the pack applies independently to each element.
Within that constraint, a bare `T` denotes the current element, so
`...T: Eq[T]` requires each element to implement equality with itself.

A function must expose its pack through a tuple parameter ending in `...T`
or a variadic parameter `args: ...T`. For example,
`func identity[...T](v: (...T)) (...T) { return v; }` infers the pack from
any argument tuple of known arity. Any fixed prefix consumes its components
first. Other occurrences must agree with the same sequence. If the arity
depends on an enclosing generic parameter, checking resumes when that
parameter is bound. Explicit arguments such as
`identity[bool, i32]((true, 2))` supply the sequence directly. Forwarding
an empty pack with `identity[...T]` fixes the arity at zero. Instance
matching is specified in [Interfaces](interfaces.md).

A pack name is not a type or runtime value. It is valid only in compile-time
iteration or as an explicit expansion. `...args |item| { ... }` checks and
lowers the body once per element, in order. `callee(...args)` expands elements
into ordinary arguments. `callee[...T](...)` expands generic type arguments,
and `constant(...N)` expands generic constant arguments. Expanded arguments
participate in ordinary matching, inference, constraints, and implicit
conversions. An empty pack contributes no arguments. A pack cannot be indexed,
assigned, returned, passed as one value, queried with `typeof`, or used as a
single generic argument. This also applies to effect bounds, where
`uses {E[(...T)]}` supplies a tuple type and `uses {E[T]}` is invalid.
A type pack must be expanded before a type-level
operation such as `sizeof` can inspect each type.

Ordinary tuple values retain their independent value semantics. `...tuple`
expands an ordinary tuple expression into separate call arguments. The tuple
expression is evaluated once, and its components follow ordinary matching and
conversion rules. Arrays and slices do not implicitly expand. Passing a tuple
without `...` passes one tuple value. A parameter pack is never materialized as
such a tuple during execution. Fixed and expanded arguments are evaluated once
in source order. Source variadics do not use the native C varargs convention.

When equations conflict, the call is rejected. If a type or constant argument
remains undetermined after signature matching and expected-type information
have been considered, the call is rejected and may be made explicit. Explicit
arguments follow declaration order. A variadic generic parameter collects the
arguments assigned to its sequence position, and `...pack` can splice an
existing sequence into that list.

Each type parameter must be used in its declaration or body. An occurrence
in the owner, receiver, parameter or result types, a generic constraint, an
effect bound, or a body type expression counts as use. A type parameter with
its own declared interface constraint counts as used. Declaring an unused
type parameter is a type error reported by name at its declaration.

An integer constant parameter is used when it occurs in a type-level integer
expression, another generic argument, or a body expression. A Boolean
constant parameter is used when it occurs in a generic argument or body
expression. A byte-array constant parameter follows the same use rule.
Declaring an unused value parameter is a type error. A parameter used only in
the body may still require an explicit argument when no call input or expected
result determines it.

A generic constant may declare one final parameter pack. An unconstrained
`...T` is a type pack, and a constrained `...N: C` is a value pack whose
elements must satisfy `C`. Both are compile-time sequences and may be empty.
Use compile-time iteration or explicitly expand the sequence into another
generic constant application. They are not tuple types or tuple constants.
Fixed parameters precede the pack, and no parameter may follow it.

### Rigid type variables

Within a generic declaration, each declared type parameter is rigid. It cannot
be bound by unification. Distinct parameters such as `T` and `E` are not
assumed equal merely because a later caller might choose the same type for
both. Rigidity does not prevent them from denoting the same type: a concrete
substitution may map both to equivalent types and thereby satisfy an equality
constraint.

For example, a body using `a + b` where `a: T` and `b: E` requires a common
numeric type under [Primitive Types](primitive-types.md#lossless-integer-conversions-and-common-types)
or [Floating-Point Types](floating-point.md#arithmetic-and-comparisons).
The result has the type computed from both substituted operand types. The
parameters remain independent: `T = i32, E = u8` produces `i32`, while
`T = i16, E = u16` also produces `i32`. Returning the result as `T` adds a
separate requirement that the common type implicitly convert to `T`.
`T = f32, E = f64` produces `f64`, while `T = i32, E = f64` has no common type.

A value parameter declared `N: u8` has type `u8` in body expressions. Thus
`func foo[T, N: u8](a: T) T { return a + N; }` accepts
`foo[i32, 2](12)`: the addition has type `i32` and returns `14`. Choosing
`T = i8` fails the return conversion, even for a small value of `N`, because
`i8` and `u8` have common type `i16`.

### Symbolic constant parameters

An integer or Boolean constant parameter is a rigid symbolic value within its
generic declaration. It is not an inference variable and cannot be assigned a
value by analyzing the generic body. A byte-array parameter is likewise a
rigid compile-time value whose length is fixed by its argument. Distinct
parameters are not assumed equal; a concrete substitution may map them to the same value. Constraints
relating symbolic values remain obligations and must be propagated and
validated like type constraints. Type and value substitutions are separate,
even when both occur in one generic type such as `[N]T`.

Generic constants use the same parameter kinds, pack syntax, and binding identities. Their
bodies obey [compile-time evaluation semantics](generic-constants.md), with
branch checks selected by concrete arguments. Local `const` still requires an
ordinary constant expression; mutable frame values cannot enter type
construction, directly or through a generic application.

### Declared generic constraints

A type parameter may declare an interface constraint such as `T: Reader` or
`T: Comparable[E]`. The concrete type argument must have the unique explicit
instance for the fully substituted interface `Comparable[E]`. That instance
must implement its directly declared methods with the required signatures
and establish its explicit prerequisite instances. Interface argument inference
matches canonical interface arguments supplied by instance evidence, including
entailed prerequisite bounds; a method name by itself does not determine a type
argument. See
[Interfaces](interfaces.md#5-static-interface-constraints).

## Constraint System

Generic body operations and generic calls may require facts that involve
rigid type or constant parameters. Such a fact is a type or value constraint.
Constraints are conjunctive requirements, not proofs that the relation is
already true.
Keeping a constraint means it must still be propagated and checked; it may
never be discarded just because one of its type or value terms is symbolic.

### Constraint generation

A constraint is generated when a typing rule requires a relation that cannot
be decided from the currently known concrete types or values, but can be decided after
substituting the rigid parameters. The current inferred constraint forms are:

| Constraint | Generation rule | It holds when |
| --- | --- | --- |
| `Equal(A, B)` | A typing rule requires two types to agree and at least one is a rigid type parameter. This includes structural type matching and relations requiring exact type identity. | After alias normalization and substitution, `A` and `B` are equivalent; `Never` may satisfy a required expression type because it has no normal value. |
| `Convertible(A, B)` | A value boundary or operand conversion requires an implicit conversion involving symbolic types. | After substitution, `A` and `B` are equivalent or the specified implicit conversion from `A` to `B` is valid. |
| `Numeric(T)` | Arithmetic `+`, `-`, `*`, `/`, `%`, ordering, unary `-`, or an untyped integer's numeric context requires a numeric type that is still represented by a rigid parameter. | `T` resolves to a supported integer or floating-point scalar type. |
| `Floating(T)` | An untyped floating-point constant requires a floating-point context that is still represented by a rigid parameter. | `T` resolves to `f32`, `f64`, or `f128`. |
| `Integer(T)` | Bitwise operations, shifts, unary `~`, or another integer-only rule requires an integer type that is still represented by a rigid parameter. | `T` resolves to a supported integer scalar type. `bool` does not satisfy it. |
| `Pointer(T)` | A pointer-only operation requires a pointer type that is still represented by a rigid parameter. | `T` resolves to a pointer type. |
| `Complete(T)` | Pointer arithmetic requires a stride for a symbolic pointee. | `T` resolves to a complete type, including a zero-sized type. |
| `NilCompatible(T)` | A `nil` literal has an expected type that is still represented by a rigid parameter. | `T` resolves to a pointer or slice type after alias normalization. |
| `EqualityComparable(L, R)` | `==` or `!=` has an ordered operand pair whose support depends on rigid parameters. | The [Equality Protocol](equality.md) accepts the ordered operand pair. A non-intrinsic pair requires standard `Eq[R] for L` instance evidence, including the homogeneous array and slice instances. |

A common-type expression `Common(A, B)` denotes the result of operand type
selection. Equivalent operand types select that type; distinct integer
primitives follow the common integer rules. Two floating-point primitives
select the wider format; a typed integer/floating-point pair has no common
type. Pointer operands with equivalent
pointee types and different outermost access qualifications select `*const T`.
Other pairs have no common type.
`Never` contributes no value and selects the other operand's type. A symbolic
common type remains a type computation under substitution; it does not equate
its operands.

Common-type evaluation has three outcomes:

- **Resolved**: the computation produces a type `C`. Requirements that consume
  the result, such as `Integer(C)`, are then checked independently.
- **Unresolved**: the available substitutions leave the result undetermined.
  The computation and its dependent requirements are preserved and propagated.
- **Failed**: the operand types have no common type. This is the independent
  type error `NoCommonType(A, B)`; it is not an unsatisfied integer or equality
  constraint, and it is not a new constraint to propagate.

A failed computation invalidates every enclosing type computation and
requirement that consumes its result. Those dependent requirements are not
checked against a fabricated result type and do not produce additional errors
for that failure. Independent requirements remain subject to validation.
These rules apply to nested type computations and to substitution through any
number of generic calls. A concrete instance requires every type computation
to resolve successfully before its dependent requirements can be satisfied.

Diagnostics for `NoCommonType` identify the incompatible operand types and the
source operation that introduced the computation, including when a generic
substitution exposes the failure. For example, `[]const u8 - bool` fails with
`NoCommonType([]const u8, bool)`, whereas `[]const u8 - []const u8` resolves
its common type to `[]const u8` and then fails the numeric-operand requirement.
Both programs are invalid for distinct reasons.

String constant concatenation follows [Constants](constants.md) and is resolved
during constant evaluation. For typed operands, `+`, `-`, `*`, `/`, and `%`
generate `Numeric(Common(A, B))`; bitwise operations require an integer common
type. Equality preserves the ordered operand types and generates
`EqualityComparable(A, B)` when evidence is deferred. Built-in numeric and
pointer cases retain their ordinary common-type rules; an interface-backed
comparison selects `Eq[B] for A`.
Ordering requires a numeric common type. Operand conversions target this
common type. A surrounding value
boundary can additionally generate `Convertible(Common(A, B), R)`. Each
nested type computation must be defined after substitution, and each
resulting constraint must hold. The same propagation and validation rules
apply when a common-type expression appears inside another type expression.

When a relation is already decidable, it is checked immediately instead of
being recorded as a generic constraint. A known constructor mismatch is also
an immediate error. For example, `*T` cannot equal `[]E` under any substitution,
so it is rejected even though `T` and `E` are still generic.

An untyped numeric constant does not add a separate persistent constraint
form. Its type is solved with the expression's equations under
[Constants](constants.md). If its required type remains a
rigid parameter in a generic body, contextual materialization records
`Numeric(T)` for an untyped integer or `Floating(T)` for an untyped
floating-point value. Integer-only contexts additionally require `Integer(T)`.
Each concrete instance must satisfy the constraints and the constant's
materialization rules in [Constants](constants.md#contextual-typing). An
unconstrained constant that needs a type uses its category's default before
the expression is accepted.

### Constraint normalization

Normalization may replace a type computation or requirement with an equivalent
form. For every substitution and selected target, the replacement must preserve
whether the computation is defined, its resulting type identity, and whether
each requirement holds. Equal storage size or integer range alone is
insufficient to establish type equivalence. Unresolved computations retain
their dependencies; failed computations retain their originating source and
remain failures in every enclosing requirement.

The following common-type identities hold, with failures propagated from
any retained computation:

- `Common(A, B) = Common(B, A)`.
- `Common(A, A) = A`.
- `Common(A, Never) = A`.
- `Common(Common(A, B), A) = Common(A, B)` and
  `Common(Common(A, B), B) = Common(A, B)`.

`Common` is not generally associative. On a 64-bit target:

```text
Common(Common(i32, u32), isize) = i64
Common(i32, Common(u32, isize)) = isize
```

The result of each nested computation is an input to its parent. A rewrite
that changes grouping must establish equivalence under the complete type
selection rules, including pointer-sized type identity and failure behavior.

Equivalent requirements may be combined while retaining their source origins.
`Equal(A, B)` and `Equal(B, A)` express the same requirement; the operand order
of `Convertible(A, B)` determines its direction. `ConstantEqual(A, B)` and
`ConstantEqual(B, A)` likewise express the same requirement. Constant
representability requirements include their target integer type in their
identity. Combining requirements
preserves their propagation and final validation conditions. The language
requires equivalent acceptance and rejection regardless of the internal
sharing, deduplication, or caching strategy.

Type-computation normalization preserves the value operations that use the
resulting types. In particular, it supplies no permission to reassociate
arithmetic or move a conversion across an operation. For `a: u8 = 255`,
`b: u8 = 1`, and `c: i32 = 0`, `(a + b) + c` evaluates to `0`, while
`a + (b + c)` evaluates to `256`; the intermediate addition uses a different
integer width.

### Constraint propagation

Every constraint belongs to the generic body or call whose typing rule
generated it and retains the source locations of the rules requiring it. A
generic call must meet both its signature requirements and the requirements
generated by its body after applying the call's complete generic arguments.

If a call occurs inside another generic body and its argument types or values
still contain that body's parameters, substitution produces a requirement of
the enclosing generic computation. Nested calls apply substitution along the
call path, preserving the requirement and its origins. A requirement remains
symbolic until its terms become concrete or the enclosing body is instantiated.
The presence of two parameters in one call supplies no equality evidence by
itself.

The transitive requirement set contains the direct requirements contributed by
each finite generic call chain after substitution. A recursive invocation
contributes its requirements again when its concrete instance is reached; each
such instance is validated after complete substitution. This gives recursive
programs the same constraint semantics as non-recursive programs. An
implementation may represent the recursive requirement set compactly, provided
that every reachable concrete instance receives the same validation result.

For a generic call `f[A, B](x, y)`, for example, if `f` requires `A = B` and
the caller supplies its own rigid parameters `X` and `Y`, the instantiated
callee requirement remains attached to that call with `X` and `Y` substituted
for `A` and `B`. It is unresolved while those caller parameters remain rigid.
A later substitution may satisfy it by mapping both to `i32`, or fail it by
mapping them to `i32` and `i64`. The requirement may not be dropped merely
because its operands are symbolic.

### Constraint solving

Constraint solving determines whether each requirement holds under the
available substitutions and declared interface bounds. A constraint whose
types or values still contain rigid parameters remains unresolved and continues
to be propagated. It is not treated as satisfied. A concrete constraint that
contradicts the type rules fails. Inference variables are solved by unification
before they are treated as unresolved generic parameters; unresolved required
inference variables are errors rather than generic constraints.

The compiler may perform this solving at different points. The language
meaning does not depend on whether a constraint is checked while analyzing a
template, a call, or a concrete instance: every program must receive the same
accept/reject result, and an implementation may not emit code for a concrete
instance while one of its required constraints remains unresolved.

### Constant argument obligations

Compile-time value parameters have obligations separate from type constraints.
Matching types may generate these obligations:

| Obligation | Generated when | It holds when |
| --- | --- | --- |
| `ConstantEqual(A, B)` | Type matching requires corresponding integer generic arguments or array lengths to agree, an array literal has a symbolic length, and at least one side is symbolic. | Both expressions evaluate to the same normalized value after substitution. |
| `Representable(N, I)` | A value is supplied or inferred for a parameter declared with integer type `I`. | The value is representable in `I`. |
| `BooleanEqual(A, B)` | Type matching requires corresponding Boolean generic arguments to agree, and at least one is symbolic. | Both expressions evaluate to the same Boolean value after substitution. |
| `ValidArrayLength(N, T)` | An array type `[N]T` is formed. | `N` and the complete array layout satisfy [Fixed-Size Arrays](fixed-arrays.md). |
| `ConstantExpressionDefined(E)` | A constant expression or layout query depends on a symbolic parameter. | After substitution, `E` satisfies [Constants](constants.md) and the relevant type or layout rules; type-level values additionally satisfy the required integer or Boolean kind. |

A direct unknown parameter matched with a known value determines that
parameter. A compound expression is not algebraically inverted; its equality
remains unresolved until its parameters are substituted, then the expression
is evaluated and compared. For example, `[N]T` matched with `[3]i32`
determines `N = 3` and `T = i32`, while `[N + 1]T` matched with `[4]i32`
does not determine `N`.

An obligation depending on a symbolic constant is propagated with its source
location and validated after substitution. A failed or unresolved obligation
cannot be treated as satisfied; a concrete instance with unresolved constant
obligations is invalid. These rules apply alongside, but are not encoded as,
the type obligations in the preceding table.

### Constraint validation

The following template validation rules apply to ordinary generic declarations.
For [conditional compilation](#conditional-compilation), only the selected
branch contributes constraints. If selection depends on generic arguments,
the branch is checked when those arguments become concrete.
Generic constants instead use [selected-branch specialization](generic-constants.md#specialization-and-selected-branches).

A generic declaration is valid as a template when its body is well-typed under
its inferred and declared constraints and its constraint set is well-formed.
The set need not be proven satisfiable if the template is never instantiated;
an unsatisfiable set simply has no valid concrete use.

Every reachable concrete instance must satisfy all constraints after complete
substitution. A failed constraint rejects that instance and is reported at
the source operation or call that generated it. A supposedly concrete
instance that still contains an unbound type or constant parameter is invalid. Code
generation may consume only instances for which validation has discharged all
constraints.

## Type Checking

Type checking applies the representation, inference, unification, generic
constraint, and declared interface rules to each source construct. It produces
fully determined expression, argument, and result types; it does not defer an
unknown inference variable to later compilation stages.

### Callable results

A callable declaration with no written result type has result type `()`.
Ordinary functions and methods may reach the end of their body normally in
this case; this is equivalent to returning unit. Effect operations and function
types with no written result type also have result type `()`. A non-unit result
must be produced on every reachable normal exit. `noreturn` declares that no
normal result is produced. `()` is also permitted as an explicitly written
callable result type.

### Effect control results

For `body |> provider`, each `control` implementation handles an operation's
suspended continuation and may either resume it or abandon it. `resume(value)`
supplies the operation result to that continuation. `return value` abandons the
continuation and supplies `value` as the result of the handled `body |> provider`
expression. A bare `return;` supplies `()` and is valid only when that handled
expression has result type `()`.

For an operation declared `suspend`, a control implementation may instead
transfer the continuation through the private runtime ABI defined in
[Deferred Continuations for Effect Operations](continuation-runtime.md). A
successful transfer consumes the invocation and is not ordinary control-block
completion or abandonment. The runtime later resumes or cancels the transferred
continuation under that specification.

Reaching the end of a `control` block also abandons the continuation. The block's
normal result is supplied to the handled expression, using its final expression
when present and `()` otherwise. This differs from an explicit `return` by
evaluating the remaining statements; explicit return exits the control body
immediately and follows the ordinary scope-exit rules. Every normal
control-block completion must match the handled expression's result type. The
operation result type does not determine that boundary result. In particular,
a `noreturn` operation cannot be resumed, but handling it may still complete
the handled expression with `()` or another result type.

### Type compatibility

Types must be equivalent after alias normalization unless a specified
implicit conversion applies. Pointer and slice qualification conversions,
including `*T` to `*const T` and `[]T` to `[]const T`, follow
[Pointers and Slices](pointers-and-slices.md#slice-construction). Integer value
boundaries permit the lossless conversions defined in [Primitive Types](primitive-types.md#lossless-integer-conversions-and-common-types).
Floating-point widening follows [Floating-Point Types](floating-point.md#conversions).
Typed integers and floating-point values require explicit conversion between
the two families, even when every source value would fit the destination.
An explicit conversion from `bool` to an integer primitive is permitted and
maps `false` to zero and `true` to one. This conversion is not implicit;
integer-to-`bool` conversion is invalid.
An explicit `usize(p)` conversion accepts data pointers. The address has
no implicit conversion to or from a pointer and no integer-to-pointer
conversion exists.
Composite types match their constituent types by equivalence; widening a
numeric element does not convert an entire array, slice, pointer, tuple,
anonymous structure, or generic instance to a different element type. Distinct
newtypes retain their nominal identity. A pointer to a fixed-size array has the specific implicit conversion
to a slice defined in [Pointers and Slices](pointers-and-slices.md). Explicit
conversions follow [Primitive Types](primitive-types.md) and
[Pointers and Slices](pointers-and-slices.md). Untyped constants and `Never`
follow their specific contextual rules above.

### Construction of new named types

`type Name(T0, T1, ...) struct {}` declares a nominal type with one or more
positional fields. Its body may define methods only. Inside a method, `Self`
denotes the enclosing type with its generic arguments. A newtype has its own
[method set](interfaces.md#2-method-owners-and-interface-instances).

`Name(value0, value1, ...)` constructs a value with exactly one argument per
field in declaration order. Each substituted field type provides the context
for checking its argument, including materialization of untyped constants.
Inside a newtype method, `Self(...)` constructs the enclosing type.

`value[i]` selects a field by a zero-based compile-time integer index within
the field count. As with tuple indexing, a field inherits the addressability
and mutability of its base. Field types contribute no implicit members to
the newtype. A newtype and its fields have independent
[visibility](modules.md#visibility). Construction requires access to every
field. Indexing requires access to the selected field.

```ryo
type A(i32) struct {}
type B(i32, bool) struct {}
type Wrapped((i32, bool)) struct {}

func example() i32 {
    let a = A(i32(1));
    let b = B(2, true);
    let w = Wrapped((a[0], b[1]));
    return w[0][0] + b[0];
}
```

Construction and field selection are explicit. For `type A(T) struct {}`,
`T(a)` cannot extract the field, even when `T` is a primitive, enum, slice,
pointer, tuple, or another newtype. Select `a[0]` instead. Nested newtypes
require a separate index for each level. Ryo provides no layout or ABI
equivalence between a newtype and its fields. See [Alignment](alignment.md).

```ryo
type ByteView([]const u8) struct {
    func length(self: Self) usize { return self[0].len; }
    func first_byte(self: Self) u8 { return *self[0].ptr; }
}
```

`ByteView("hello")` stores a slice in its first field. Copying the slice
preserves its data pointer and length without copying the referenced bytes
or extending their lifetime.

### Call compatibility

For ordinary calls, each argument must be compatible with the corresponding
parameter after generic substitution. The result has the substituted result
type. Methods use the same signature rules; an explicit owner selects one
method, while a value-form call infers an owner only when exactly one matching
Type-owned method or available Interface-instance method exists. The value
form may supply its base as the first argument and take its address only when
the method's first parameter and the base permit it. Full method lookup and
interface instance inference from the first argument are defined in
[Interfaces](interfaces.md#4-method-lookup-and-calls).

Constant expressions first follow the category and contextual typing rules in
[Constants](constants.md). Operand selection, explicit `Eq` instances for
user-defined types, built-in equality, value-argument semantics, and `!=`
are defined by the [Equality Protocol](equality.md). Structures, enums, and
distinct named types have no automatic structural equality.

Ordering operators require a common numeric operand type. Numeric arithmetic
`+`, `-`, `*`, `/`, `%` produces that common numeric type. Pointer-left
`+`, `-`, `+=` and `-=` use the element stride and range rules in
[Addresses and pointer arithmetic](pointers-and-slices.md#addresses-and-pointer-arithmetic).
Bitwise operators
require and produce a common integer type. Shift operands
must both be integers; the result has the left operand's type. Logical
operators require `bool` operands and produce `bool`. Unary `-` accepts a
numeric operand; unary `~` requires an integer; unary `!` requires `bool`. Detailed integer-domain,
overflow, and conversion behavior is specified in
[Primitive Types](primitive-types.md).

Conditions require `bool`. Assignment, initialization, returns, structure
fields, enum payloads, pattern bindings, handler results, and resumed values
must satisfy their corresponding declared or inferred type. A function value
must satisfy its destination parameter and result types, and its exposed
effect bound must be no wider than the destination bound. Type and interface
errors are diagnosed during type checking or when a concrete generic
constraint is validated.

Local initialization state and uninitialized-read behavior are specified in
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).

### Assignment

Assignment requires a writable location. The read-only access rules for
dereference, field projection, and indexing are defined in
[Pointers and Slices](pointers-and-slices.md). Reading from a read-only location
produces a value of its ordinary type; access qualification belongs to the
location and pointer or slice constructor, not to a standalone `const T` type.
A typed `const` binding is a read-only location when addressed; an untyped
constant remains a compile-time value without a location.

An assignment evaluates its destination location before its right-hand value,
then stores the value in that location. Compound assignment `target op= value`
evaluates the destination location once, reads its current value, evaluates the
right-hand expression once, applies `op`, and stores the result in the saved
location. Side effects in a base, pointer, or index expression occur once;
changes made by the right-hand expression do not replace the saved location or
the already-read left operand.

Compound assignments use the corresponding binary operator's type, conversion,
overflow, and shift rules. The result must be implicitly convertible to the
destination type; compound assignment introduces no implicit narrowing.
Shift counts retain their own integer type. Generic bodies propagate these
requirements for validation after substitution. The initial read requires an
initialized value under the ordinary storage rules. Assignment is a statement
and produces no value.

Suspension preserves the saved destination and left operand. Resumption
continues evaluation from the suspension point. A transfer that abandons the
assignment skips its remaining computation and store; already-performed side
effects remain observable.

### Range slice expressions

Compile-time byte-sequence slicing is defined in [Constant Expressions](constants.md#constant-expressions).

Range slice expressions produce borrowed views of array storage or existing
slices. Their source permissions, evaluation order, and bounds validity are
specified in [Range slicing](pointers-and-slices.md#range-slicing). Invalid
range bounds and out-of-bounds element indexing are undefined behavior in the
default mode. `-check-unsafe` checks range bounds and requires element-index
bounds to be proven or checked at runtime.

### Type errors

A type error occurs when known types conflict, a required type cannot be
inferred, an argument violates a declared interface constraint, an operator
or construct's requirements are not met, or a concrete generic instance fails
one of its propagated constraints. A known conflict is reported at the source
construct that introduced it. A generic constraint failure is reported at
the originating constraint's source location, not at an arbitrary use of the
type parameter.

A `uses`-bound diagnostic identifies the required effect with its type arguments
and the call, operation, or handler that introduces the requirement. An
accompanying note identifies the enclosing function or interface method and its
permitted `uses` set. Repeated requirements for the same effect within a function
share a diagnostic at their first recorded source location.

Compilation must stop before code generation if type checking or concrete
constraint validation fails. A later phase may substitute checked type
arguments and verify the resulting instance; it may not invent missing source
types, reinterpret source syntax to repair a typing decision, or erase a
failed constraint.

## Recovery after semantic errors

An invalid initializer does not make its declared name undeclared. During
compiler recovery, the declaration remains bound in its lexical scope, but its
value and inferred type are unavailable. Uses depending on that failure do not
produce additional unknown-name or dependent type diagnostics. Independent
errors, duplicate declarations, and normal shadowing are still checked.

When a handler provider's type is unavailable because of an earlier error,
ordinary effect requirements that reach that handler have indeterminate
coverage. They do not produce dependent unhandled-effect or `uses`-bound
diagnostics. Requirements outside that handler, effects of evaluating its
provider, and error effects handled exclusively by `catch` remain subject to
normal checking. A provider with a known type retains normal handler selection
even when it does not implement the required effect.

Recovery does not make the program valid or assign runtime behavior to invalid
expressions. Semantic errors prevent lowering and code generation.

## Related specifications

Evaluation order and observable effects are defined by
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md),
[Pointers and Slices](pointers-and-slices.md), and
[Effect System](effect-system.md). Module visibility is specified in
[Modules](modules.md); test-entry and assertion behavior is specified in
[Testing](testing.md).

## Compile-time diagnostics

`compile_error(message)` is a built-in call of type `never`. When reached during
constant evaluation, it reports `message` through the ordinary semantic diagnostic
system and fails that evaluation. The message must evaluate to a string or a
`[N]u8` constant. Discarded generic-constant branches and uninstantiated applications
do not emit diagnostics. Evaluation notes identify the enclosing constant calls.

At module scope and in a function branch selected at compile time, the
compiler evaluates `compile_error` during semantic checking. For example,
`if true { compile_error("unsupported"); }` reports `unsupported`.
An unselected branch never triggers the call.

A runtime call to `compile_error` is invalid. This includes ordinary function
statements, either arm of a runtime `if`, runtime short-circuit operands,
deferred calls, catch clauses, and the bodies of runtime loops and switches.
For example, `flag && compile_error("invalid")` is rejected when `flag` is
a runtime value. A nested constant condition can discard the call but cannot
remove an enclosing runtime dependency. A function's `const` parameters can
determine branch selection without making its entire body a constant evaluation.
The operation has no runtime representation.

```ryo
const checked(N: usize): usize = {
    if N == 0 { compile_error("count must be positive"); }
    return N;
};
func use_count(const n: usize) usize {
    const valid = checked(n);
    return valid;
}
```

## Function values and closures

A function literal creates an ordinary function value. Its function type
specifies parameter types, result type, and effect requirements. Missing
parameter or result annotations require an expected function type. A fully
annotated literal needs no expected type. Expression bodies produce their
expression result. Block bodies must return a value on every reachable path
unless the result type is `()`.

A literal captures referenced lexical bindings by value at creation, including
bindings needed by nested literals. Each evaluation creates an independent
snapshot. Mutating a captured `var` changes that environment, without changing
the enclosing binding or another literal's snapshot. Captured `const` bindings
remain read-only. Copying a function value refers to the same closure environment.
Pointers and slices in captures retain their ordinary aliasing and lifetime rules.

Closures cannot escape their defining lexical scope. They may be stored in local
aggregates and passed to functions that do not retain them beyond that scope.
Returning a locally created closure, storing it in longer-lived storage, or
passing it to a call whose retention cannot be proved safe is an error. These
checks are mandatory and do not depend on `--check-unsafe`. Returning a reference
to captured storage does not extend that storage's lifetime.

Effect requirements are inferred from the body. An explicit `uses` list adds
requirements and need not enumerate every inferred requirement. Creating a
closure does not perform its body or install its effects. Calling it requires
its function type's effects at the invocation site. A function value may be
converted to an otherwise identical function type with additional effect
requirements. In a handler context, closures, ordinary named functions,
type-qualified methods can provide a matching single-operation function
effect. The handler's operation determines the expected function signature.

An expression-bodied function literal returns its expression's value. A
block-bodied function literal follows ordinary function return rules. Its
final expression statement does not supply a result. Normal completion
without an explicit `return` produces `()`, and a non-unit result requires
an explicit return on every normally completing path.

Pipeline and `catch` suffixes following an unparenthesized expression body
belong to the enclosing expression. Consequently, a trailing provider in a
handler chain surrounds the preceding computation and is evaluated once
before that computation runs. To install a handler inside each closure
invocation, write a parenthesized pipeline expression or a pipeline statement
inside a block body. The grouping rules are specified in
[Expressions](syntax.md#5-expressions).

Handler matching includes requirements introduced by inner handler
implementations, under the same selection and ambiguity rules as requirements
of the protected computation.

Function types can occur wherever ordinary value types are accepted. Named
effects are not value types. Function values adapt to named effects only in
handler contexts, as specified in
[Function values as handlers](effect-system.md#function-values-as-handlers).
C function pointers retain their external ABI and cannot carry captures.
