# Ryo Core Environment

Every compilation unit receives an implicit core environment containing
predeclared library types and operations. These declarations are available
without an import and share the source declaration namespace. They are
provided before source declarations are resolved and are not parser keywords
or a separate syntax category.

## Built-in Types

`bool`, `string`, `i8`, `i16`, `i32`, `i64`, `u8`, `u16`, `u32`, `u64`, `isize`,
and `usize` are predeclared value types. Their value semantics are defined by
[Primitive Types](primitive-types.md) and [String and Byte
Storage](string-and-byte-storage.md). The integer names are distinct fixed
width types; there is no predeclared `int` type.

`Vec[T]` is the core generic mutable, dynamically sized sequence type.
It accepts exactly one type argument and follows ordinary generic type
checking. Every instantiation has the pointer, length, and capacity
representation defined by [String and Byte Storage](string-and-byte-storage.md);
the element type determines the element layout.

The core environment declares no source-level structure fields, methods, or
constructors for `Vec[T]`. The type is resolved through the ordinary type
lookup path and can be used in fields, parameters, return types, and generic
arguments.

`[]T` is the core non-owning slice type. Its representation and access rules
are defined in [Pointers and Slices](pointers-and-slices.md).

## Core Library Declarations

The implicit core library declares `Result[T, E]` as an ordinary generic enum
with variants `Ok(T)` and `Err(E)`. It accepts two value-type arguments.
The declaration uses the same type checking, layout, and variant construction
rules as user-defined enums.
`Result` has no dedicated syntax or compiler-specific enum representation.

The core environment also declares `AllocationError` as an ordinary enum with
the variant `Overflow`:

```ryo
type AllocationError enum {
    Overflow
}
```

It is the error type returned by `alloc` when the requested byte count
cannot be represented by `usize`.

The core environment declares `checked_mul(a usize, b usize)` as an ordinary
function returning `Result[usize, ()]`. It returns `Ok(a * b)` when the product
fits in `usize`, and `Err(())` otherwise.

The core environment declares `Alloc` as a byte-level effect with `alloc` and
`free` operations, `HeapAlloc` as a predeclared value handling that effect,
and `alloc` and `free` as generic slice allocation wrappers. Their
contracts are defined in [Allocation](allocation.md).

The compiler registers the operations of `HeapAlloc` as core handler
declarations. They participate in effect selection and signature checking like
user handlers. A function or handler may carry native implementation metadata
consisting of a target symbol and its call signature mapping. The selected
metadata is consumed during lowering and does not affect effect selection;
`HeapAlloc` uses the same mechanism as future external functions, methods, or
handlers.

## Built-in Operations

`print` is a predeclared function-like operation. It accepts one value and
returns `()`. It uses compiler-defined structural printing
rules rather than an interface constraint. Its evaluation, formatting, and
failure behavior are defined by [Print](print.md).

`sizeof(T)` and `alignof(T)` are predeclared layout queries. Their single
argument is a type expression, and each returns `usize`. Results are determined
by the selected compilation target's type layout.

The core library provides `TestError`, `expect`, and `expect_eq`. These are
ordinary declarations and may be used in any function. Test-block handling of
standalone `Result` expression statements is defined in [Testing](testing.md).

## Resolution

Core declarations are fallback declarations. A source declaration with a name
provided by core takes precedence for that compilation unit; references to that
name then resolve to the source declaration and follow its ordinary declaration
kind, arity, and type-checking rules. A second source declaration with the same
top-level name remains a duplicate declaration. This rule applies equally to
core types and to function-like operations such as `print` and `panic`: a user
declaration occupies the name, and the built-in operation participates only when
no source declaration occupies it.

When no source declaration shadows a core name, core library types use ordinary
generic arity, constraint, and variant resolution. `Vec[i32]`, `Vec[u8]`, and
user-defined element instantiations are all checked through the same generic
path.

The source syntax currently has no qualified path for a shadowed core
declaration. A shadowed declaration is therefore inaccessible by that name in
the shadowing scope; no compiler-only escape syntax is provided.

The core environment is part of every compilation unit and requires no import
declaration.
