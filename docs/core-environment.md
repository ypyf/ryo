# Ryo Core Environment

Every compilation unit receives a core environment containing primitive type
names and compiler-provided operations. These names are available without
imports; they are not parser keywords or a separate syntax category. Standard
library declarations are provided by the modules described in
[Standard Library](standard-library.md).

## Built-in Types

`bool`, `i8`, `i16`, `i32`, `i64`, `u8`, `u16`, `u32`, `u64`, `isize`, and
`usize` are predeclared value types. Their value semantics are defined by
[Primitive Types](primitive-types.md). The integer names are distinct fixed
width types; there is no predeclared `int` or `string` type.

`[]T` and `[]const T` are core non-owning slice types. Their representation
and access rules are defined in [Pointers and Slices](pointers-and-slices.md).
Type layout queries and alignment rules are defined in
[Ryo Alignment](alignment.md).

`__c_char`, `__c_long` and `__c_ulong` are toolchain-internal target-selected
aliases used to implement `std/ffi`. Source bindings should use the public
[C scalar aliases](c-interop.md#c-scalar-types).

## Built-in Operations

`print` is a predeclared function-like operation. It accepts one value and
returns `()`. It uses compiler-defined structural printing
rules rather than an interface constraint. Its evaluation, formatting, and
failure behavior are defined by [Print](print.md).

`sizeof(T)` and `alignof(T)` are predeclared layout queries. Their single
argument is a type expression, and each returns `usize`. Results are determined
by the selected compilation target's type layout.

`ptr_cast[*T](pointer)` and `align_cast(pointer)` are predeclared pointer
conversions described in [Pointers and Slices](pointers-and-slices.md) and
[Ryo Alignment](alignment.md). Like the other core operations, each is
recognized by its resolved declaration identity. `panic()` is the
predeclared terminating operation defined in
[Panic and Diagnostics](panic-and-diagnostics.md).

## Resolution

Core declarations have fixed identities supplied by the compilation
environment. A source declaration may use the same spelling in its module; it
then introduces an independent declaration with that module's ordinary
visibility, representation, and type rules. The source declaration participates
in unqualified lookup within that module, while the core declaration remains
unchanged and is selected in scopes without the source declaration.

The same rule applies to primitive types and predeclared operations such as
`print` and `panic`. A source declaration with one of those spellings is an
ordinary user declaration; it does not replace or modify the corresponding core
declaration. The current source syntax has no qualified path for selecting a
core declaration from a scope containing a same-spelled source declaration.

The core environment is part of every compilation unit and requires no import
declaration. Standard library modules require explicit imports.
