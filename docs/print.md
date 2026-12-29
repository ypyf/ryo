# Ryo Print

`print` is a predeclared function-like operation for development and debugging.
It has call syntax, accepts exactly one expression, writes the formatted value
without an automatic trailing newline, and returns `()`. It does not require or
invoke an interface method. Generic
operands are formatted according to their concrete type after instantiation.

## 1. Evaluation

`print(value)` evaluates `value` exactly once and formats the resulting value.
The unit result contains no reference to its operand.

An untyped string operand receives the context `[]const u8`, so
`print("\n")` writes a newline. A value already typed as an array retains
the array format below.

`print` is a predeclared operation. A source declaration with the same name
shadows it; calls to that name then use the source declaration.

## 2. Structural Format

The compiler selects formatting from the operand's resolved static type. It
does not call user methods, create an interface value, or use runtime type
reflection. Values are formatted as follows:

| Type | Output |
| --- | --- |
| signed integer primitive | Signed base-10 digits |
| unsigned integer primitive | Unsigned base-10 digits |
| `f32`, `f64`, `f128` | Round-trip decimal form as specified below |
| `bool` | `true` or `false` |
| `()` | `()` |
| Top-level `[]const u8` | Its bytes without quotes |
| Nested `[]const u8` | A quoted deterministic byte representation |
| Pointer `*T` or `*const T` | Its address as `0x` followed by lowercase hexadecimal digits, without dereferencing |
| Structure `T` | `T{field: value, field: value, ...}`, in field declaration order |
| Enum `E` | `E.Variant` or `E.Variant(payload)` for the active variant |
| Fixed-size array `[N]T` | `[value0, value1, ...]` in element order; an empty array is `[]` |
| New named type `N` | `N(value0, value1, ...)` in positional field order |

The byte format applies to every `[]const u8` value, regardless of whether
its bytes came from a literal, an array, or other live storage. Printing reads
those bytes under the ordinary slice validity rules. An alias has its target's
type identity and format. `std/vec.Vec[T]` follows
the structure rule. An empty structure prints `T{}`. All structure fields are
printed, including private fields, regardless of the call site. Printing
does not grant source code access to those fields.

Nested `[]const u8` values are surrounded by double quotes. Printable ASCII
bytes are written directly except for `"` and `\\`, which are escaped with a preceding
backslash. Line feed, carriage return, tab, and NUL use `\n`, `\r`, `\t`,
and `\0`. Every other byte is written as `\xNN` with two lowercase
hexadecimal digits. This formatting operates on the slice's bytes and does
not decode them as Unicode. The debug representation is not required to parse
as a Ryo expression.

Floating-point formatting is locale-independent. Finite nonzero values use
the shortest significant decimal digit sequence that rounds back to the same
value in the operand's format under nearest-even rounding. Among equally
short sequences, select the closest decimal value; ties select an even final
digit. Formatting must not narrow `f128` to `f64`.

Let `d` be the number of significant digits and `e` the decimal exponent of
the leading digit. Use fixed notation when `-4 <= e < d`, and scientific
notation otherwise. Fixed notation appends `.0` when no fractional part is
needed. Scientific notation uses lowercase `e`, an explicit exponent sign,
and no leading exponent zeros; its significand has one digit before the point
and omits the point when it has only one significant digit. Positive and
negative zero print as `0.0` and `-0.0`; infinities print as `inf` and `-inf`;
all NaNs print as `nan`, without exposing their sign or payload. These rules
also apply inside aggregates. The output is a debug representation, not a
promise that every spelling is a source literal.

A pointer is never dereferenced by `print`, even when it points to a valid
object; printing its address has no pointer proof obligation. The `0x` address
is process-specific and is not stable across runs.

## 3. Output and Failure

`print` writes the formatted value to standard output without adding a newline.
A write failure may leave a prefix of the output visible. `print` ignores the
failure and returns `()`.

Output may block. Its effect and failure behavior are defined above.

