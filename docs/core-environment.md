# Ryo Core Environment

Every compilation unit receives a core environment containing primitive type
names and compiler-provided operations. These names are available without
imports; they are not parser keywords or a separate syntax category. Standard
library declarations are provided by the modules described in
[Standard Library](standard-library.md).

## Built-in Types

`bool`, `string`, `i8`, `i16`, `i32`, `i64`, `u8`, `u16`, `u32`, `u64`, `isize`,
and `usize` are predeclared value types. Their value semantics are defined by
[Primitive Types](primitive-types.md) and [String and Byte
Storage](string-and-byte-storage.md). The integer names are distinct fixed
width types; there is no predeclared `int` type.

`[]T` is the core non-owning slice type. Its representation and access rules
are defined in [Pointers and Slices](pointers-and-slices.md).

## Built-in Operations

`print` is a predeclared function-like operation. It accepts one value and
returns `()`. It uses compiler-defined structural printing
rules rather than an interface constraint. Its evaluation, formatting, and
failure behavior are defined by [Print](print.md).

`sizeof(T)` and `alignof(T)` are predeclared layout queries. Their single
argument is a type expression, and each returns `usize`. Results are determined
by the selected compilation target's type layout.

`ptr_cast[*T](pointer)` is the predeclared pointer conversion described in
[Pointers and Slices](pointers-and-slices.md). Like the other core operations,
it is recognized by its resolved declaration identity. `panic()` is the
predeclared terminating operation defined in
[Panic and Diagnostics](panic-and-diagnostics.md).

## Resolution

Core declarations are fallback declarations. A source declaration with a name
provided by core takes precedence for that compilation unit; references to that
name then resolve to the source declaration and follow its ordinary declaration
kind, arity, and type-checking rules. A second source declaration with the same
top-level name remains a duplicate declaration. This rule applies to primitive
types and function-like operations such as `print` and `panic`: a user
declaration occupies the name, and the core declaration participates only when
no source declaration occupies it.

The source syntax currently has no qualified path for a shadowed core
declaration. A shadowed declaration is therefore inaccessible by that name in
the shadowing scope; no compiler-only escape syntax is provided.

The core environment is part of every compilation unit and requires no import
declaration. Standard library modules require explicit imports.
