# Semantic Model

This document summarizes the language semantics. Syntax is defined
in [syntax.md](syntax.md); effects are defined in
[effect-system.md](effect-system.md).
Slice representation and access are defined in [slices.md](slices.md).

## Values and storage

Ryo values are stored directly in variables, fields, array elements, and enum
payloads. Assigning a value copies its representation. Aggregate assignment
copies each field recursively; pointer assignment copies the address and does
not copy the pointed-to object. Aliasing through pointers is governed by the
pointer rules in [undefined-behavior-and-optimization.md](undefined-behavior-and-optimization.md).

The language does not implicitly allocate or release storage. Allocation APIs
are provided through effects, whose handlers are selected by lexical scope.

## Calls and methods

Function arguments are checked against parameter types. Methods use the
receiver type and its ordinary value semantics; a receiver is not implicitly
borrowed. Generic functions are instantiated for concrete type arguments.
Interface constraints are checked against the required method set.

## Control flow and patterns

`if case` and `switch` use enum patterns. Testing a tag reads the discriminant
without consuming the enum. A successful payload binding produces a value copy
of that payload. Each branch is checked and lowered independently, then
control flow joins at the branch continuation. `discard` explicitly ignores a
matched payload.

## Pointers

`*T` is a pointer type. `&x` obtains the address of a location, and `*p`
accesses the pointed-to value. Pointer validity, alignment, object
lifetime, and aliasing are not established by the type system. Violating the
pointer preconditions is undefined behavior. `-check-unsafe` rejects an
operation when its safety cannot be proven by the compiler.

Null is a valid pointer value when it satisfies the pointer type's alignment
requirement. Pointer values may be copied, passed, returned, and compared
without accessing the pointee. Equality between pointers of the same type
compares addresses and ignores provenance; equal addresses do not make
pointers interchangeable for object access. Pointer arithmetic and pointer
subtraction are unsupported and are compile-time errors. The explicit
conversion syntax does not convert pointers to integers or to other pointer
types.

`nil` is an untyped null pointer literal. An expected pointer type `*T` gives
it that type, so it may initialize, be passed to, or be returned from a context
requiring `*T`. In a pointer equality comparison, the other operand supplies
the type. Without an expected pointer type, `nil` has no inferable type and is
a compile-time error.

`&*p` evaluates the dereference before taking its address. It has the same
non-null, alignment, object-validity, and lifetime requirements as `*p`, even
if the compiler removes the redundant address computation. A ZST slice element
address may be null; it designates no object and cannot be dereferenced.

## Effects

An effect declaration names algebraic operations. Omitting `uses` or writing
`uses []` gives a function an empty effect bound; a nonempty clause allows the
listed unhandled operations. `handle` installs ordinary values whose `handler`
declarations implement those operations. An empty effect bound carries no
promise about unrelated side effects. See
[effect-system.md](effect-system.md) for the complete rules.
