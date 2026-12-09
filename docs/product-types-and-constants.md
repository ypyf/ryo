# Structures, tuples, and aggregate constants

This document is the normative specification for product types, aggregate
constants, and contextual aggregate initialization. Implementation coverage and
known differences are recorded in [Implementation Status](implementation-status.md).

## Specification

Support aggregate constants, positional tuples, and anonymous structure types.
Use `struct { field Type }` in type positions and `{ field: value }`
for contextual initialization. Keep tuples positional; do not add labeled tuple
types or literals. Retain nominal structures for domain identity, visibility,
and methods.

These features answer different questions:

| Feature | Purpose |
| --- | --- |
| Nominal structure | A declared type with its own identity, visibility, and methods |
| Anonymous structure | A structural type whose components have field names |
| Positional tuple | A structural product whose components have positions |
| Aggregate constant | A compile-time value of an existing aggregate type |
| Contextual initializer | Construction syntax that obtains its type from context |

An aggregate constant is not another type constructor. A constant `Color` has
type `Color`; a constant tuple has the same type as a runtime tuple with those
component types. Neither form implies a heap allocation or shared mutable state.

## Existing constraints

Ryo currently has nominal structures, nominal newtypes, aliases, arrays, and
the zero-tuple `()`, but no general tuple or structural-record type. Constants
support integers, floating-point values, Booleans, and strings. The compiler's
`CompileTimeValue` variant contains only these scalar/byte categories.

Preserve existing rules from [Types](../semantic.md), [Constants](../constants.md),
[Value Semantics](../value-semantics.md), and [Equality](../equality.md):

- Equal field shapes do not make two nominal declarations the same type.
- Aliases preserve type identity; newtypes create a distinct identity.
- Aggregate transfer copies component values, including shallow pointer/slice
  copies. Constant evaluation does not add ownership or lifetime extension.
- Ordinary functions do not become callable at compile time merely because
  all arguments happen to be constants.

## Tuple syntax and identity

Use parentheses for tuple types and values. Components are positional and have
no field labels.

| Form | Type | Value |
| --- | --- | --- |
| Empty product | `()` | `()` |
| One positional component | `(i32,)` | `(1,)` |
| Positional product | `(i32, bool)` | `(1, true)` |

`(T)` and `(value)` are grouping, so a one-component tuple requires the comma.
Permit trailing commas. The empty tuple is the existing unit type. Named empty
structures remain distinct from `()`.

A tuple is interned by its ordered component types after alias normalization.
`type Pair = (i32, i32);` creates an alias with no new nominal identity or method
owner. There is no implicit conversion between a tuple and a nominal structure,
even when their component types match.

## Anonymous structure types

Allow `struct { field Type, ... }` wherever an ordinary value type is accepted,
including function results, parameters, annotations, aliases, and generic type
arguments. Reuse structure field declaration syntax, without private fields.

```ryo
func size() struct { width i32, height i32 } {
    return {width: 800, height: 450};
}

dimensions := size();
print(dimensions.width);
```

The return annotation is a type; its field names do not declare local variables.
The parser consumes the closing brace of that type before opening the function
body. Type entries use `name Type`; initializer entries use `name: expression`.
Thus neither labeled parentheses nor a special named-return grammar is needed.

Anonymous structure identity consists of the ordered field names and normalized
field types. Repeated identical shapes denote the same type; changing field order
changes the type. Duplicate field names are invalid. The empty anonymous
`struct {}` is distinct from `()` and from nominal empty structures.

`type Size = struct { width i32, height i32 };` aliases the structural type.
Existing `type Size struct { width i32, height i32 }` declares a nominal type.
An alias creates no method owner. There is no implicit conversion between
anonymous and nominal structures, between differently ordered structure types,
or between structures and tuples. Anonymous structures use `.field` access and
the existing component-copy and addressability rules.

## Inference and construction

Expected tuple types provide component contexts. Without an expected type,
infer each component separately and apply ordinary scalar
defaulting; unrelated tuple components do not need a common numeric type.
An explicit annotation on a `const` binding supplies the same component contexts
as an annotation on a variable. Ordinary representability checks, lossless
implicit scalar conversions, and explicit scalar conversions apply independently
to each initializer component.

Tuple initializers evaluate their components once in written order. An already
typed tuple value does not acquire another tuple type through implicit per-element
conversion; reconstruct it with the required element conversions explicitly.

```ryo
const ORIGIN (u8, u8) = (0, 0); // Component contexts select u8.
const wrapped (u8, u8) = (u8(256), 0); // Explicit conversion produces zero.
// const bad (u8, u8) = (256, 0); // Invalid: 256 is not representable in u8.
const pair = (1, 2); // Type is (i32, i32).
// var bytes (u8, u8) = pair; // Invalid: no implicit aggregate narrowing.
```

An unannotated aggregate constant fixes its type once. Do not add an "untyped
aggregate" category that changes type at every use. Untyped scalar constants keep
their existing behavior until placed in a concretely typed aggregate. `nil`
components still need a type context.

## Tuple results, access, and destructuring

Every function still has exactly one result type. Multiple-result notation is
simply a tuple result:

```ryo
func dimensions() (i32, i32) { return (800, 450); }

size := dimensions();
print(size[0]);
(width, height) := dimensions();
```

Reuse indexing for positional tuple projection. The index must be a nonnegative
compile-time integer less than the arity; its selected component determines the
result type. A runtime index is invalid even when all components have the same
type; use an array for homogeneous dynamic indexing.
This avoids new `.0` selector syntax and its lexical interactions with floating
literals such as nested `value.0.1` projections.

Allow tuple types wherever an ordinary value type is allowed, including arrays,
generic arguments, enum payloads, and function results. Accept explicitly written
`()` results as well as omitted unit results; this intentionally removes the
current exception forbidding explicit unit result annotations. Return a nominal
or anonymous structure when the result needs named fields. Tuple result types do not declare
named return variables.

Initial destructuring supports positional tuple local declarations with nested
patterns and `_` for discarded components. Evaluate the right-hand side once;
bindings receive ordinary component-value copies, not implicit references.
No declaration mixing existing and new names, destructuring assignment, implicit
argument spreading, or special `return a, b` syntax is needed initially.

Component projections of an addressable mutable tuple are mutable locations.
Value-only projections are not addressable. Extend existing aggregate-temporary
lifetime rules consistently to tuple literals: taking a literal's address
materializes lexical-block storage, without extending its lifetime on escape.

## Aggregate constants

Extend constant evaluation over typed aggregate construction and projection.
The same constant mechanism handles nominal and anonymous structures, arrays,
tuples, unit, and enum constructors with constant payloads.

```ryo
type Color struct { r u8, g u8, b u8, a u8 }

const RED = Color{r: 230, g: 41, b: 55, a: 255};
const ORIGIN (u8, u8) = (0, 0);
const LEVELS = [3]u8{0, 128, 255};
const RED_CHANNEL = RED.r;
```

Every component must satisfy the supported constant-expression rules. Constant
field selection and constant-index array/tuple projection produce typed constant
values; invalid indexes are compile-time errors. A runtime variable remains a
runtime value even if its initializer is constant. User-defined equality or other
ordinary function calls do not become compile-time operations automatically.

The first implementation need not introduce arbitrary constant pointers, mutable
slice backing, function values, or pointer arithmetic. Existing string constants
may materialize read-only static byte storage inside an aggregate. Typed null
pointers/slices can be a separate explicit extension; they are not required for
the product/constant design above.

A `const` binding has no addressable runtime location: `&RED` is invalid.
`var color = RED` materializes an ordinary mutable value copy. The compiler may
choose immediate values, read-only data, or copies without promising constant
address identity. Pointer/slice members retain their own access/lifetime rules;
`const` does not recursively freeze external storage.

Aggregate constants do not automatically become legal generic value arguments.
Keep the existing integer/Boolean parameter domain. Projections such as
`RED.r` can be used where their resulting integer type/value is accepted.
Generic constant dependencies and target layout queries remain symbolic until
substitution, under existing constant-evaluation rules.

## Contextual structure initialization

Use `{ ... }` as an expression when a unique expected nominal or anonymous
structure type is available:

```ryo
const RED Color = {r: 230, g: 41, b: 55, a: 255};
```

The initializer constructs `Color` directly. Expected types may also come from
checked function parameters, return types, assignments, or enclosing aggregate fields.

`value := {x: 1, y: 2}` remains invalid without a type context. Anonymous
types can be written explicitly; this specification does not additionally infer an
anonymous structure type from an unannotated initializer. Supply a structure
type through an annotation or an explicit named constructor. No search through
all declared structures is performed. Unknown generic target types are insufficient
context. Privacy, required fields, duplicate fields, conversions, and evaluation order match the
ordinary constructor. Existing `Color{...}` remains available everywhere.

Initializers check the complete field set and use the expected type's field
order for storage. Evaluate fields in written initializer order. A differently
ordered initializer can construct the expected type; an already typed structure
value does not implicitly change type through field reordering.

Type expressions retain `struct { field Type }`; contextual initializers use
`{ field: expression }` without a prefix. Do not additionally support
`struct { field: expression }`, `.{...}`, or labeled tuple literals.

### Braces and parsing contexts

The parser recognizes initializer syntax without resolving its expected type.
Type checking supplies and validates that type later. Preserve existing block
and handler-group syntax with the following rules:

- At the start of a statement, or where a control-flow/function body is required,
  `{` begins a block. A standalone initializer expression must be parenthesized.
- Immediately after `with`, `{` begins a handler group. Use an explicit named
  constructor for a handler value when its type must be supplied.
- In expression position, `{ identifier :` begins a field initializer. Other
  nonempty brace forms retain the existing block-with-handler grammar; a plain
  block does not become a general expression.
- In expression position, empty `{}` is an initializer, except that `{} with ...`
  retains its existing empty-block meaning. Parenthesize an empty initializer
  as `({})` when it is the expression being handled by a following `with`.

Empty initialization is valid only when the expected structure has no required
fields; it introduces no implicit zero initialization or field defaults.
Initializer fields use `name: expression`, which is not a statement form in
the current language. Future statement labels or general block expressions must
preserve or explicitly revise these disambiguation rules.

## Methods, protocols, and layout

Tuples and anonymous structures have no declaration-owning module or private fields. Aliases do not
create ownership. Use nominal structures when custom methods, private
representation, or domain identity matter. User interface instances for a
tuple or anonymous structure follow interface-module authorization; a local alias must not grant new
authority to implement foreign interfaces.

Provide standard structural equality for identical tuple or anonymous structure types when each
component satisfies the existing `Eq` requirements. Resolve the existing
`std/ops.Eq` identity and prepare component comparisons before lowering, as for
other structural standard cases; do not compare storage bytes. Structural equality
does not imply automatic equality for nominal structures or newtypes. Supporting
tuples of arbitrary arity needs compiler-supported standard instance schemas,
not an incidental new variadic-generics feature. Hash support can follow the same
component-based design when supported by each component's protocol.

Use shared product storage and projection machinery, while preserving nominal
identity and field/position distinctions in semantic types. Source field order
does not promise a portable C ABI. Tuples and anonymous structures are ordinary Ryo values; C records
still require the explicit representation and boundary rules of the
[C Interoperability](c-interop.md).

## Implementation order

Implement aggregate constants for existing types first; they do not depend on
tuples or anonymous structures. Then add positional tuples and anonymous
structure types with shared aggregate construction/projection machinery and
distinct type identities. Add contextual structure initialization and tuple
destructuring under those rules. No closures, reflection, general CTFE,
implicit allocation, named-return variables, or multiple-result ABI is required.

Parser AST nodes retain syntax and source locations. Type checking owns product
identity, field resolution, expected-type construction, and constant eligibility.
The constant evaluator owns typed component values and symbolic dependencies.
HIR makes construction, projection, and destructuring explicit; MIR preserves
evaluation order and storage lifetime; the backend consumes prepared layouts.
Do not implement structural types by generating a fresh nominal declaration at
each literal site, or implement constants as hidden mutable globals.

Acceptance tests must cover repeated structural type identity, nominal
incompatibility, field order versus initializer order, empty/singleton products,
contextual inference, constant projection, invalid indexes, once-only evaluation,
addressability, generic substitution, protocol selection, and effectful component
evaluation. Include brace parsing tests for empty/nonempty initializers, blocks,
handler groups, nested fields, return expressions, and function arguments.
The syntax, semantic, constant, equality, value-semantics, and compiler-design
documents reference this specification. Their phase-specific rules remain
authoritative for the corresponding compiler phase.
