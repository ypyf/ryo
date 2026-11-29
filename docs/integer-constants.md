# Integer Constants Specification

This document defines integer literal values, integer constant expressions,
contextual typing, defaulting, and the boundary between compile-time constants
and runtime integer values. The lexical forms are listed in
[Syntax](syntax.md). Primitive ranges and runtime arithmetic are defined in
[Primitive Types](primitive-types.md).

## Integer Value Categories

Ryo distinguishes these integer value categories:

### Untyped integer constant

An untyped integer constant is an exact mathematical integer value with no
integer primitive type, width, signedness, or runtime representation. Decimal,
hexadecimal, and binary integer literals initially produce this category. A
constant expression made entirely from untyped integer constants can remain in
this category while its enclosing context is analyzed.

The value is represented exactly during constant evaluation. It is not subject
to the width, signedness, overflow, or runtime representation of an integer
primitive until a context assigns a type.

### Typed integer constant

A typed integer constant is an integer constant whose value has been assigned a
specific integer primitive type by context, a generic value-parameter bound, or
an explicit constant conversion. Its value must be representable in that
primitive type. The typed constant remains a compile-time value while it is
used in a constant-expression context.

This specification does not introduce a `const` declaration. A future constant
declaration may expose either category according to its own declaration rules;
the declaration must not change the rules for literals and expressions defined
here.

### Runtime integer value

A runtime integer value has a concrete integer primitive type and is stored in a
variable, field, parameter, aggregate, or temporary runtime object. Reading a
runtime value never makes it an untyped integer constant. It follows ordinary
typed operator, assignment, argument, return, and conversion rules.

For example, `10` starts as an untyped integer constant, `var a u8 = 10`
contextually produces a typed `u8` constant for initialization, and a later
read of `a` is a runtime `u8` value.

## Lexical Forms

An integer literal has one of these forms:

```text
decimal       ::= digit { digit }
hexadecimal   ::= "0x" hex_digit { hex_digit }
binary        ::= "0b" ("0" | "1") { "0" | "1" }
```

The prefixes are lowercase and are part of the literal syntax. The digits are
case-insensitive only for hexadecimal digits. A literal has no source-level
width or signedness suffix. Its mathematical value is the value represented by
its digits; the base does not affect later type selection.

The lexer accepts the literal's digit sequence without imposing a primitive
range. Semantic analysis parses it as an exact nonnegative integer. A malformed
prefix or a missing digit is a lexical error. The unary `-` operator remains a
separate expression operator; `-129` is normalized as the negation of the exact
constant `129` before contextual type checking.

## Contextual Typing

An untyped integer constant is assigned a type only when a rule supplies an
integer context. The context must select one concrete integer primitive type.
The constant is accepted exactly when its value is representable in that type;
otherwise the program has a compile-time error.

The following are integer contexts:

- an explicitly typed variable, field, parameter, result, or assignment
  destination;
- an integer operand position whose other operand has a concrete integer type;
- a generic integer value parameter such as `N: u8`;
- a fixed-array length, which requires `usize` representability and the array
  validity rules;
- an integer generic argument whose declared bound supplies an integer type;
- a type or operation rule that otherwise requires one specific integer type;
- an expected result type supplied by a surrounding expression, call, return,
  or interface signature.

Examples:

```ryo
var a i8 = 10;
var b u8 = 255;
var c i64 = 100000;
func Buffer[N: u8]() {}
Buffer[10]();
```

The following values are rejected because the selected type cannot represent
them:

```ryo
var a u8 = 256;
var b i8 = -129;
Buffer[256]();
```

An untyped constant does not acquire a type from a runtime value merely because
the value happens to be numerically equal. A typed runtime `i32` variable used
where `u8` is expected remains an `i32` value and requires the ordinary explicit
conversion rules.

## Constant Expressions

The compile-time constant sources are integer and Boolean literals and
parameters, supported integer and Boolean operators over constant operands,
explicit integer conversions of constants, `sizeof(T)`, `alignof(T)`, and
`.len` on a fixed-size array. This list is exhaustive. Generic parameter kinds
and contexts that require constant values are defined in
[Type System Specification](semantic.md); array length and `.len` semantics
are defined in [Fixed-Size Arrays](fixed-arrays.md).

An integer constant expression is formed from integer constants and the
integer operators below. Its operands may remain untyped while the expression
is analyzed. If every integer operand is untyped, the expression is evaluated
exactly and remains an untyped integer constant until its context assigns a
type.

For untyped integer operands, `+`, `-`, and `*` use exact mathematical
arithmetic. `/` truncates toward zero and `%` gives the corresponding
remainder; a zero divisor is a compile-time error. Bitwise `&`, `|`, and `^`
use the infinite two's-complement interpretation of mathematical integers,
and `~x` equals `-x - 1`. A left shift by nonnegative `n` multiplies by `2^n`;
a right shift by nonnegative `n` is arithmetic division by `2^n`, rounded
toward negative infinity. Negative constant shift counts are compile-time
errors. Once an operand has a concrete integer type, the typed operation rules
in [Primitive Types](primitive-types.md) apply instead.

```ryo
var a u8 = 10 + 20;
var b i64 = 100 * 200;
var mask u8 = 0xff & 0b1111;
```

The compiler first evaluates an all-untyped constant expression exactly, then
checks the resulting value against the selected target type. Thus `var x u8 =
200 + 100` is rejected because the exact result `300` is not representable in
`u8`.

When a constant expression contains a typed integer constant or a runtime
integer operand, the ordinary typed operator rules apply. An untyped integer
constant used alongside a concrete typed integer operand is contextually
converted to that operand's type when representable. Two typed integer
operands use the lossless common-type rules in
[Primitive Types](primitive-types.md#lossless-integer-conversions-and-common-types).

When both operands of an integer comparison are untyped constants, each is
assigned the default type `i32` after enclosing context is considered, and both
values must be representable in `i32`. If an integer context selects a common
concrete operand type, both constants are checked against that type. If one
comparison operand has a concrete integer type, an untyped constant operand is
converted to that type when representable. The comparison result is typed
`bool`. Boolean operators apply the Boolean rules and do not turn runtime
integers into constants.

Constant evaluation occurs after the enclosing generic arguments and expected
types have supplied all available context. A symbolic integer constant
parameter keeps its symbolic value until substitution. A constant expression
that depends on a symbolic parameter is validated after substitution and is
never solved by algebraically reversing an expression.

Division or remainder by zero and a negative constant shift count are
compile-time errors when encountered during evaluation. A constant expression
is valid only when every operation it evaluates is defined by the integer
operator rules.

A Boolean constant expression consists of Boolean literals or parameters and
the operators `!`, `&&`, `||`, `==`, `!=`, `<`, `<=`, `>`, and `>=` applied to
constant operands of compatible types. Its result is `bool`. `&&` and `||`
short-circuit: an unselected operand is not evaluated. Integer comparison
operands follow the contextual typing rules above.

## Default Type

After local expression constraints and all enclosing contextual information
have been considered, an untyped integer constant that still has no selected
integer type is assigned the default type `i32`. The value must be
representable in `i32`; a value outside that range is a compile-time error.

Defaulting applies to ordinary expressions and inferred local declarations:

```ryo
var x = 10;
var y = 1 + 2;
```

Both `x` and `y` have type `i32`. The shorthand `y := 1 + 2` has the same
meaning. Defaulting also supplies the integer type for an otherwise
unconstrained generic call argument, so `identity(10)` with
signature `func identity[T](value T) T` infers `T` as `i32`. It never changes
a typed runtime value and never overrides a concrete type selected by context.

Integer and Boolean generic parameter kinds, argument checking, inference, and
symbolic substitution are defined in
[Type System Specification](semantic.md#compile-time-value-parameters).

## Explicit Conversions

An explicit integer conversion uses the ordinary integer conversion semantics
in [Primitive Types](primitive-types.md), including when its source is an
untyped integer constant. The source mathematical value is reduced to the
target width by discarding high bits; the resulting bit pattern is interpreted
using the target type's signedness. Thus `u8(256)` is `0`, `u8(257)` is `1`,
and `i8(255)` is `-1`. An untyped integer constant assigned directly in a
context that selects the target type is instead checked for representability
and is not truncated.

```ryo
var a i32 = 10;
var b u8 = u8(a);
var c u8 = u8(256);
```

The explicit conversion at `u8(a)` is required because `a` is a runtime `i32`
value. `var b u8 = a` is not an untyped-constant conversion. In `u8(256)`, the
explicit conversion applies the target-width conversion semantics, whereas
`var c u8 = 256` is rejected because contextual initialization requires
representability.
