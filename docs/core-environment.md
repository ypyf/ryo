# Ryo Core Environment

Every compilation unit receives an implicit core environment containing
built-in operations and core library declarations. The declarations are
available without an import and share the source declaration namespace.

## Built-in Types

`int`, `bool`, `string`, and `u8` are predeclared value types. Their value and
Copy semantics are defined by [No-GC Memory Model](no-gc-memory-model.md) and
[String and Byte Storage](string-and-byte-storage.md).

`Vec[T]` is the core generic owned, mutable, dynamically sized sequence type.
It accepts exactly one type argument and follows ordinary generic type
checking. Every instantiation is Move-only and has the pointer, length, and
capacity representation defined by [String and Byte Storage](string-and-byte-storage.md);
the element type determines the element layout and drop behavior.

The core environment declares no source-level structure fields, methods, or
constructors for `Vec[T]`. The type is resolved through the ordinary type
lookup path and can be used in fields, parameters, return types, and generic
arguments.

`Copy` is the predeclared marker constraint. Its declaration and satisfaction
rules are defined by [Interfaces](interfaces.md).

## Core Library Declarations

The implicit core library declares `Result[T, E]` as an ordinary generic enum
with variants `Ok(T)` and `Err(E)`. It accepts two value-type arguments.
The declaration uses the same type checking,
ownership, Drop, layout, and variant construction rules as user-defined enums.
`Result` has no dedicated syntax or compiler-specific enum representation.

## Built-in Operations

`print` is a predeclared function-like operation. It accepts one value and
returns `()`. It uses compiler-defined structural printing
rules rather than an interface constraint. Its evaluation, formatting, and
failure behavior are defined by [Print](print.md).

## Resolution

Core declarations enter the compilation unit scope before source declarations.
A source declaration with the name `int`, `bool`, `string`, `u8`, `Vec`, `Copy`,
or `Result` is rejected as a duplicate declaration. A
package-level `print` declaration is also rejected. Core library types use
ordinary generic arity, constraint, and variant resolution. `Vec[int]`,
`Vec[u8]`, and user-defined element instantiations are all checked through the
same generic path.

The core environment is part of every compilation unit and requires no import
declaration.
