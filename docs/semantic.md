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

## Effects

An effect declaration names algebraic operations. Omitting `uses` or writing
`uses []` gives a function an empty effect bound; a nonempty clause allows the
listed unhandled operations. `handle` installs ordinary values whose `handler`
declarations implement those operations. An empty effect bound carries no
promise about unrelated side effects. See
[effect-system.md](effect-system.md) for the complete rules.
