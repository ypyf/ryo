# Semantic Model

This document summarizes the language semantics. Syntax is defined
in [syntax.md](syntax.md); effects are defined in
[effect-system.md](effect-system.md).
Pointer and slice semantics are defined in
[Pointers and Slices](pointers-and-slices.md).

## Values and storage

Ryo values are stored directly in variables, fields, and enum payloads.
Assigning a value copies its representation. Aggregate assignment copies each
field recursively. Pointer and slice value behavior is defined in
[Pointers and Slices](pointers-and-slices.md).

The language does not implicitly allocate or release storage. Allocation APIs
are provided through effects, whose handlers are selected by lexical scope.

## Calls and methods

Function arguments are checked against parameter types. Methods are declared
as `func Type.method(...) { ... }` and have ordinary explicit parameters. A selector call
`value.method(args)` supplies the base as the first argument to
`Type.method`. Only this value form may automatically take the address of an
addressable `T` when the first parameter is `*T`. The type-qualified form
`Type.method(args)` checks its written arguments without hidden adjustments.
Neither form implicitly dereferences a pointer to satisfy a value parameter.
Generic functions are instantiated for concrete type arguments. Interface
constraints compare all explicit method parameters and the result type.

`private` restricts a declaration, field, or method to its declaring module.
Source files within that module share access to it; other modules do not.
Enum variants have no independent visibility: every variant of a public enum
is accessible wherever the enum is accessible, while variants of a private
enum are accessible only within its declaring module. The same rule applies
to variant construction and pattern matching.

## Control flow and patterns

`if case` and `switch` use enum patterns. Testing a tag reads the discriminant
without consuming the enum. A successful payload binding produces a value copy
of that payload. Each branch is checked and lowered independently, then
control flow joins at the branch continuation. `discard` explicitly ignores a
matched payload.

## Effects

An effect declaration names algebraic operations. Omitting `uses` or writing
`uses []` gives a function an empty effect bound; a nonempty clause allows the
listed unhandled operations. `with` installs ordinary values whose `handler`
declarations implement those operations. An empty effect bound carries no
promise about unrelated side effects. See
[effect-system.md](effect-system.md) for the complete rules.
