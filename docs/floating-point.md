# Ryo Floating-Point Types

This specification defines floating-point values, operations, and conversions.
Literal grammar is defined in [Syntax](syntax.md#2-lexical-forms); exact untyped
constants and their materialization are defined in [Constants](constants.md).
Implementation work is tracked in [Implementation Status](implementation-status.md#floating-point).

Ryo's floating-point model is based on [IEEE Std 754-2019, *IEEE Standard for
Floating-Point Arithmetic*](https://doi.org/10.1109/IEEESTD.2019.8766229), for
the binary32, binary64, and binary128 formats and their arithmetic. Where IEEE
754 permits choices, Ryo fixes the rounding mode to roundTiesToEven and uses
default nontrapping arithmetic behavior. Ryo exposes no dynamic rounding mode
or floating-point status flags. Ryo's NaN propagation policy is informed by
[Rust RFC 3514](https://rust-lang.github.io/rfcs/3514-float-semantics.html),
while the rules below define Ryo's own guarantees.

## Types and representation

`f32`, `f64`, and `f128` are predeclared primitive type names, following the
same name-resolution and shadowing rules as `i32`. They are distinct types,
not aliases or reserved keywords.

| Type | IEEE 754 format | Storage bytes | Significand precision, including the leading bit | Normal unbiased exponent range |
| --- | --- | --- | --- | --- |
| `f32` | binary32 | 4 | 24 bits | −126 through +127 |
| `f64` | binary64 | 8 | 53 bits | −1022 through +1023 |
| `f128` | binary128 | 16 | 113 bits | −16382 through +16383 |

Each format includes finite normal and subnormal values, positive and negative
zero, positive and negative infinity, and NaNs. All bit patterns are valid
representations; encountering a NaN is not undefined behavior. Storage uses
the corresponding IEEE interchange encoding in the target's byte order.
Alignment follows the target layout and is observable with `alignof`.
`sizeof(f32)`, `sizeof(f64)`, and `sizeof(f128)` are 4, 8, and 16, respectively.

`f128` always means binary128. It must not be substituted with binary64,
x87 extended precision, double-double arithmetic, or the host's `long double`.
Targets without native binary128 arithmetic may use software support.

## Arithmetic and comparisons

Floating-point operands support unary `-`, binary `+`, `-`, `*`, `/`, `%`, and
the comparisons `==`, `!=`, `<`, `<=`, `>`, `>=`. Compound assignments
`+=`, `-=`, `*=`, `/=`, and `%=` use the ordinary assignment rules. Remainder
`%` follows the C `fmod` operation. A zero divisor, an infinite dividend, or a
NaN operand produces a NaN. A zero dividend preserves its sign, and a finite
dividend with an infinite divisor is returned unchanged. Bitwise operations,
shifts, and Boolean operators do not accept floating-point operands. Conditions
still require `bool`.

For two typed floating-point operands, the wider format is the common type:
`f32 < f64 < f128`. Both operands convert to that type before the operation.
Arithmetic returns that type; comparisons return `bool`. An expected result
type does not change the operation's precision. Integer/floating-point pairs
have no common type; a typed integer operand requires an explicit conversion.
Untyped numeric operands follow [Constants](constants.md#floating-point-evaluation).

Each typed arithmetic operation is rounded to its result format using
round-to-nearest, ties-to-even. Subnormals are supported with gradual
underflow; neither inputs nor outputs are flushed to zero. Overflow produces
the infinity with the appropriate sign. Underflow may produce a subnormal
or signed zero. Intermediate results do not use excess precision.

Under roundTiesToEven, adding negative zero preserves every non-NaN operand:
`x + (-0) = x`, including positive and negative zero, subnormal values, and
infinities. In particular, `(-0) + (-0)` is negative zero. A NaN operand
remains a NaN result; NaNs compare unequal to themselves under IEEE equality.

Division follows IEEE 754 default nontrapping behavior. In particular, a
finite nonzero value divided by zero produces a signed infinity; zero divided
by zero and infinity divided by infinity produce NaN. Invalid arithmetic,
such as subtracting an infinity from itself, produces NaN. These operations
do not panic and introduce no effect requirement. They differ from integer
division and from exact untyped constant division.

Unary negation flips the sign, including for zero and infinity. Multiplication
and division determine the sign of a zero result from the operand signs.
Under the fixed rounding mode, exact cancellation of nonzero values produces
positive zero; adding two negative zeros produces negative zero.

Positive and negative zero compare equal. NaN compares unequal to every value,
including itself: `x != x` is true exactly when `x` is NaN. Every ordering
comparison involving NaN is false; `!=` is true when either operand is NaN.
Infinities order below or above every finite value according to their sign.
Consequently, floating-point ordering is not a total order. Built-in array
comparison applies these rules to floating-point elements. User-defined
aggregate comparison follows its explicit [Equality Protocol](equality.md)
implementation. IEEE equality cannot be replaced by byte comparison or assumed
reflexive.

NaN propagation distinguishes quiet and signaling NaNs. If an operation with
no NaN operand produces NaN, its result is quiet NaN. If its NaN operands are
all quiet NaNs, its result is quiet NaN. If any operand is a signaling NaN,
the result remains a NaN but may be quiet or signaling. This latitude permits
an implementation to preserve a signaling NaN when it eliminates an
operation such as multiplication by one. Ryo does not expose IEEE exception
flags or traps; in particular, signaling a language-visible invalid-operation
exception is not required. Comparisons are nontrapping. Ordinary storage
copies preserve bits, and unary negation changes only the sign bit. The sign
and payload of a NaN produced by arithmetic or conversion are unspecified.
No operation may rely on a particular generated NaN payload.

An IEEE binary interchange NaN has an all-ones exponent and a nonzero
fraction; a quiet NaN has the quiet bit in the most significant fraction
position set. The software binary128 arithmetic currently chooses the positive
canonical quiet NaN encoding `0x7fff8000000000000000000000000000`. This is a
valid IEEE binary128 encoding; the language does not require other
implementations or binary32/binary64 target arithmetic to use the same sign
or payload. Choosing a signaling NaN result when a signaling NaN operand is
present does not permit an invalid IEEE encoding: the exponent and fraction
must still encode a NaN in the corresponding interchange format.

Ryo exposes neither a mutable rounding mode nor floating-point exception flags.
All optimization levels preserve the rules above. Reassociation, replacing
division with a rounded reciprocal, assuming finite operands or nonzero values,
and contracting `a * b + c` into fused multiply-add are invalid unless proven
to preserve observable behavior, including signed zeros and NaN comparisons.
This proposal adds no fused operation or fast-math mode.

## Conversions

Conversion syntax is the ordinary `T(value)` syntax. These rules apply to
primitive identities after alias normalization; distinct newtypes retain
their existing nominal conversion rules. Conversions apply to scalar values,
not recursively to arrays, slices, pointers, or generic instances.

| Source and destination | Implicit | Explicit behavior |
| --- | --- | --- |
| Narrower float to wider float | Yes | Finite values, infinities, and signed zeros are preserved exactly; NaNs remain NaNs. |
| Wider float to narrower float | No | Round to nearest, ties to even; overflow produces infinity and underflow may produce a signed zero. |
| Typed integer to float | No | Round the mathematical integer to the destination format, using nearest, ties to even. |
| Typed float to integer | No | Truncate toward zero, then require that the resulting integer fit the destination range. |
| Boolean to/from float | No | Invalid. |

A float-to-integer conversion invokes `panic()` if its operand is NaN or
infinite, or if the truncated integer is outside the destination range. It
does not wrap, saturate, or produce an unspecified integer. Both zero signs
convert to integer zero. Range checking applies after truncation: `i32(-1.9)`
is `-1`, and `u8(-0.5)` is `0`. A conversion evaluated as part of a constant
expression rejects these failing cases at compile time. Merely optimizing a
runtime expression does not change its source-level classification.

```ryo
var count: i32 = 3;
var scale: f32 = 0.5;
var product = f32(count) * scale; // f32
var wide: f64 = product;          // exact implicit widening
var small = f32(wide);           // explicit narrowing
var rounded_down = i32(3.9);     // 3
```

Untyped constants have separate materialization rules: a numeric constant can
initialize a floating-point type without first becoming an integer or `f64`.
See [Constants](constants.md#floating-point-evaluation).

Representative boundary cases:

| Expression or declaration | Result |
| --- | --- |
| `var x: f32 = 16777217;` | Compile-time error; the untyped integer is not exactly representable. |
| `f32(16777217)` | 16777216; explicit conversion allows rounding. |
| `f32(i32(16777217))` | 16777216; explicit conversion of a typed integer rounds. |
| `var x: f32 = 16777217.0;` | 16777216; an untyped floating-point constant may round implicitly. |
| `var x: f32 = i32(1);` | Type error; a typed integer requires explicit conversion. |
| `f32(1e100)` | Compile-time error; an untyped finite constant may not materialize as infinity. |
| `f32(f64(1e100))` | Positive infinity; explicit narrowing of a typed value. |
| `f64(1) / -0.0` | Negative infinity. |
| `f64(0) / f64(0)` | NaN; testing the result for equality with itself yields false. |
| `u8(255.9)` | 255, after truncation. |
| `u8(256.0)` | Compile-time error; unlike integer-to-integer `u8(256)`, it does not wrap. |
| `var x: f32 = 1; x += f64(1);` | Type error; compound assignment does not implicitly narrow. |

## Generics and interfaces

Floating-point types are ordinary type arguments and may have explicit
interface instances under the existing instance rules. Generic arithmetic
records numeric or floating-point requirements as specified in
[Semantics](semantic.md#constraint-generation). It must not assume that
arithmetic always wraps or that equality is reflexive.

This design adds floating-point `const` bindings, but not floating-point generic
value parameters. Generic value parameters remain integer or Boolean; a
floating-point value must be explicitly converted to a valid integer constant
to be used in an integer value argument or array length. Type arguments such
as `Vec[f32]` remain valid independently of that restriction.

## Target support and native calls

Hardware and software implementations must implement the same value semantics.
Software arithmetic support must not require implicit heap allocation, an
effect handler, or a runtime effect registry. Binary128 may be substantially
slower than native binary32 or binary64; the type does not promise a particular
instruction sequence or execution cost.

The toolchain must supply and link any arithmetic, conversion, or formatting
helpers required by the selected target, including in cross compilation. If
that support is unavailable for a used format, compilation or linking must
report the unsupported configuration rather than silently change precision.

Native call signatures require the target's actual format and ABI. In
particular, `f128` does not mean C `long double`; a native declaration is valid
only when the foreign definition uses a matching binary128 representation and
calling convention. External code must preserve or restore the floating-point
environment required by Ryo before returning or calling back into Ryo. Ryo
code executes with nearest-even rounding, gradual underflow, and nontrapping
exceptions; foreign environment settings cannot change these language rules.
