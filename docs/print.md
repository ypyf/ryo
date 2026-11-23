# Ryo Print

`print` is a predeclared function-like operation for development and debugging.
It has call syntax, accepts exactly one expression, appends one newline, and
returns `()`. It does not require or invoke an interface
method. The formatting rules below apply to every Ryo value type, including
generic type parameters after instantiation.

## 1. Evaluation

`print(value)` evaluates `value` exactly once and formats the resulting value.
The unit result contains no reference to its operand.

`print` is resolved as the predeclared core operation. A package-level source
declaration cannot replace it, and a local value cannot be called as `print`.

## 2. Structural Format

The compiler selects formatting from the operand's resolved static type. It
does not call user methods, create an interface value, or use runtime type
reflection. Values are formatted as follows:

| Type | Output |
| --- | --- |
| signed integer primitive | Signed base-10 digits |
| unsigned integer primitive | Unsigned base-10 digits |
| `bool` | `true` or `false` |
| `()` | `()` |
| Top-level `string` | Its bytes without quotes; byte semantics are defined in [String and Byte Storage](string-and-byte-storage.md) |
| Nested `string` | A quoted deterministic byte representation |
| Raw pointer `*T` | Its address as `0x` followed by lowercase hexadecimal digits, without dereferencing |
| Borrow `&T` or `&mut T` | The referenced value, recursively formatted |
| `Vec[T]` | `[element, element, ...]`, in index order |
| Structure `T` | `T{field: value, field: value, ...}`, in field declaration order |
| Enum `E` | `E.Variant` or `E.Variant(payload)` for the active variant |
| New named type `N` | `N(value)` using its underlying value format |

An alias has its target's type identity and format. An empty vector prints
`[]`; an empty structure prints `T{}`. All structure fields are printed,
including `private` fields, regardless of the call site. Printing does not
grant source code access to those fields.

Nested strings are surrounded by double quotes. Printable ASCII bytes are
written directly except for `"` and `\\`, which are escaped with a preceding
backslash. Line feed, carriage return, tab, and NUL use `\\n`, `\\r`, `\\t`,
and `\\0`. Every other byte is written as `\\xNN` with two lowercase
hexadecimal digits. This formatting operates on the arbitrary bytes defined
by [String and Byte Storage](string-and-byte-storage.md); it does not decode
the value as Unicode. The debug representation is not required to parse as a
Ryo expression.

A raw pointer is never dereferenced by `print`, even when it points to a valid
object; printing its address has no raw-pointer proof obligation. A Borrow is
different: it refers to a statically validated live source and is recursively
read. The `0x` address is process-specific and is not stable across runs.

## 3. Output and Failure

`print` writes the formatted value followed by one `\n` to standard output.
A write failure may leave a prefix of the output visible. `print` ignores the
failure and returns `()`.

Output may block. Its effect and failure behavior are defined above.

Nested Borrows are recursively dereferenced without cycle detection or a
depth limit. A cycle or sufficiently deep value may exhaust the process stack.
Stack exhaustion follows the detection boundary in [Panic and Diagnostics]
(panic-and-diagnostics.md): when detected it invokes panic, and otherwise its
behavior is platform-defined. It is not an I/O error.

