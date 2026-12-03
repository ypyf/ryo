# Constants Specification

This document defines integer, Boolean, and untyped string constants, constant
expressions, contextual typing, defaulting, and their boundary with runtime
values. Lexical forms are defined in [Syntax](syntax.md). Primitive ranges and
typed arithmetic are defined in [Primitive Types](primitive-types.md). A string
literal is an untyped sequence of bytes that can implicitly convert to
`[]const u8`.

## Value Categories

### Untyped constants

An untyped constant has a compile-time value and a constant category, but no
concrete type or runtime representation. The categories are:

| Category | Value | Initial sources | Default type |
| --- | --- | --- | --- |
| Untyped integer | An exact mathematical integer, without width or signedness | Integer and character literals | `i32` |
| Untyped Boolean | `true` or `false` | Boolean literals | `bool` |
| Untyped string | An exact byte sequence | Decoded string literals | `[]const u8` |

These categories are not source-level types. They cannot be used as variable,
field, parameter, result, or generic type arguments. Untyped strings are
arbitrary bytes: they may contain NUL and invalid UTF-8 bytes.

If all operands of a supported constant operation are untyped constants, its
result remains an untyped constant in the operation's result category until a
context requires a concrete type. The result category need not equal the
operand category: integer and string comparisons produce untyped Booleans.
Category validity is checked before evaluation; being constant does not make an
otherwise invalid operation valid.

### Character literals

A character literal is an untyped integer constant whose value is the Unicode
code point selected by its spelling. It follows ordinary integer rules for
arithmetic, contextual typing, `const` bindings, generic value arguments, and
defaulting. Its lexical validity is defined in [Syntax](syntax.md#2-lexical-forms).

```ryo
var a = '한';          // i32, value 54620 (0xD55C)
var ascii u8 = 'A';   // implicit conversion, value 65
const next = 'a' + 1;  // untyped integer, value 98
var b = u8('한');     // explicit truncation, value 92
var c = u8(a);        // ordinary runtime integer conversion, also 92
```

Implicit conversion requires representability: `var b u8 = '한';` is invalid.
Explicit conversion follows the integer conversion rules in
[Primitive Types](primitive-types.md); it does not encode the code point as
UTF-8 bytes.

### Typed constants

A typed constant has a compile-time value and a concrete type selected by a
context, a generic value-parameter bound, or an explicit constant conversion.
An integer constant's value must be representable in its selected integer
primitive type. A Boolean constant has type `bool`; a materialized string
constant has type `[]const u8`. Typed constant operations follow ordinary
typed operator rules, including their result types; evaluation does not erase
the selected types.

### Runtime values

Variables, fields, parameters, aggregate members, and runtime temporaries have
concrete types. Reading one produces a typed runtime value, even if its
initializer was a constant or an optimizer can prove its value. Constant
folding does not change source-level typing or make a call a constant expression.

For example, `100 + 1` is an untyped integer constant, `var a = 100 + 1`
initializes an `i32` variable, and later reads of `a` produce `i32` values.
Similarly, `var flag = true` and `var text = "hello"` create variables of type
`bool` and `[]const u8`, not untyped constant bindings. Their storage and
lifetime follow the ordinary rules for those types.

## Compile-time Value Bindings

A `const` declaration establishes a compile-time value binding. In a type
expression, `const` instead qualifies access through a pointer or slice, as
defined in [Pointers and Slices](pointers-and-slices.md).

```ryo
const a = 100;
const b = u8(100);
const c u8 = 100;
const enabled = true;
const greeting = "hello" + " world";
```

The initializer is required and must be a constant expression defined by this
specification. `const` does not enable execution of ordinary function calls or
reads of runtime variables during compilation. Bindings contain integer,
Boolean, or string constants.

Without a type annotation, the binding preserves the initializer's constant
category and typed or untyped status. Declaring or referencing the binding does
not itself trigger defaulting. With an annotation, the initializer is checked
against the declared type using contextual typing, and the binding is typed.
Thus `a` is untyped, while `b` and `c` are typed `u8` constants. Explicit
conversion and contextual checking remain distinct: `const x = u8(256);` binds
`u8(0)`, whereas `const x u8 = 256;` is a compile-time error.

Each use of an untyped binding receives its own context; one use does not
change the binding or constrain another use:

```ryo
const count = 100;
var narrow u8 = count;
var wide i64 = count;
var inferred = count;       // i32
const next = count + 1;      // untyped integer constant
const large = 2147483648;    // no defaulting at the binding
```

A `const` binding is a value, not an assignable or addressable location. It
cannot be reassigned or addressed with `&`. A typed binding also remains a
compile-time constant when referenced; its type is preserved. The declaration
creates no runtime variable or initialization action. Byte constants follow
the materialization rules below.

Declarations may appear at module level or in statement blocks. Module-level
bindings follow ordinary module visibility and import rules. References to
module-level bindings may precede their declarations; dependencies between
initializers and type annotations must be acyclic. A dependency cycle is a
compile-time error, including a self-reference.

A local binding is visible after its declaration through the rest of its
lexical block and nested scopes. Its initializer and type annotation use the
surrounding scope before that binding is introduced. Ordinary name-collision
and shadowing rules apply. Inside a generic body, a binding may depend on
compile-time value parameters or supported layout queries. Such a binding
retains its symbolic constant expression and obligations until substitution;
each concrete instance must satisfy them.

## Integer Lexical Forms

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

An untyped constant receives a concrete type when a context requires one.
The selected type must accept its category and value:

- An integer context selects an integer primitive and requires representability.
- A Boolean context selects `bool`.
- An untyped string constant implicitly converts to `[]const u8` when that
  type is required by context, without changing its bytes.

Aliases follow their target types. These rules do not add implicit conversions
to distinct named types or between constant categories. A materialized string
literal is a read-only byte slice.

```ryo
var a []const u8 = "aaa"; // implicit conversion to the declared type
```

The declared type supplies the conversion target; this does not use the
default-type rule.

Contexts include declared variable, field, parameter, result, and assignment
types; typed operator operands; and expected types propagated through calls,
returns, and generic inference. A condition supplies a Boolean context.
Expected result types do not change an operation's operand categories: the
Boolean result of a comparison does not impose `bool` on its integer or string
operands.

Integer-specific contexts also include generic integer value-parameter bounds
and fixed-array lengths, which require `usize` representability and the array
validity rules. Boolean generic value-parameter bounds select `bool`.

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

### Byte storage and materialization

Each unescaped Unicode scalar value in a literal contributes its UTF-8
encoding. Escapes contribute the bytes defined in [Syntax](syntax.md).
The constant records the exact decoded bytes and their count; neither UTF-8
validity nor NUL termination is required.

Converting an untyped string constant to `[]const u8` produces an ordinary
slice over immutable static storage, with `.len` equal to the decoded byte
count and `.ptr` of type `*const u8`. The bytes remain alive throughout the
program. Materialization performs no heap allocation; the compiler may share
constant storage, so byte constants do not promise distinct addresses. Empty
constants produce zero-length slices and require no readable backing byte.
No trailing NUL is part of the value or guaranteed accessible.

Copying or returning the slice copies its descriptor under ordinary slice
rules. Mutation of its static backing bytes, including through an explicitly
cast pointer, is undefined behavior. A literal cannot initialize `[]u8`;
writable bytes require separately provided mutable storage.

```ryo
const prefix = "hello";                  // untyped byte constant
const greeting = prefix + " world";      // untyped byte constant
var bytes []const u8 = greeting;        // static read-only bytes
var inferred = "\xFF\0";                // []const u8, length 2
const fixed []const u8 = "hello";         // typed slice constant
```

The typed binding `fixed` uses slice operator rules. Only untyped byte
constants participate in the constant concatenation and equality rules below.

## Constant Expressions

The compile-time constant sources are integer, character, Boolean, and string
literals; references to `const` bindings; integer and Boolean generic value parameters;
the operators listed below over
constant operands; explicit integer conversions of constants; `sizeof(T)`;
`alignof(T)`; and `.len` on a fixed-size array. This list is exhaustive. Generic
value parameters retain their declared types; layout queries and array lengths
retain their specified types. String constants do not add string-valued generic
parameters. Generic parameter kinds are defined in
[Type System Specification](semantic.md); array length and `.len` semantics are
defined in [Fixed-Size Arrays](fixed-arrays.md).

### Operations on untyped constants

| Operand category | Operators | Untyped result category |
| --- | --- | --- |
| Integer | Unary `-`, `~`; binary `+`, `-`, `*`, `/`, `%`, `&`, `\|`, `^`, `<<`, `>>` | Integer |
| Integer | `==`, `!=`, `<`, `<=`, `>`, `>=` | Boolean |
| Boolean | `!`, `&&`, `\|\|`, `==`, `!=` | Boolean |
| String | `+` | String |
| String | `==`, `!=` | Boolean |

Binary operations in this table require both operands to have the listed
category. Parentheses preserve the value and category. String ordering and
Boolean ordering are not defined.

```ryo
var total = 100 + 1;                 // untyped integer result, then i32
var ordered = 100 < 101;             // untyped Boolean result, then bool
var enabled = !false && true;        // untyped Boolean result, then bool
var same = "A" == "\x41";            // untyped Boolean result, then bool
var text = "hello" + " world";       // untyped string result, then []const u8
```

### Integer evaluation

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

An integer comparison with two untyped operands compares their exact
mathematical values and produces an untyped Boolean. Its operands are not
defaulted to `i32`: `2147483648 > 0` is a valid untyped Boolean constant even
though its left operand cannot be represented in `i32`. A concrete typed
integer operand instead supplies a type context for the other operand, and the
comparison follows the ordinary typed rules with result type `bool`.

Constant evaluation occurs after the enclosing generic arguments and expected
types have supplied all available context. A symbolic integer constant
parameter keeps its symbolic value until substitution. A constant expression
that depends on a symbolic parameter is validated after substitution and is
never solved by algebraically reversing an expression.

Division or remainder by zero and a negative constant shift count are
compile-time errors when encountered during evaluation. A constant expression
is valid only when every operation it evaluates is defined by the integer
operator rules.

### Boolean and string evaluation

Boolean operations use the ordinary truth tables. `&&` and `||` short-circuit:
both operands must be valid Boolean expressions, but the unselected operand is
not evaluated. Evaluation errors in an unselected operand do not occur. An
unselected runtime operand does not turn the whole expression into a constant;
the untyped propagation rule requires all operands to be untyped constants.

Equality between two untyped string constants compares decoded byte sequences
by length and byte content, with no Unicode normalization. Thus
`"A" == "\x41"` and
`"\xFF" == "\xff"` are true; `"a\0b" == "a\0c"` is false. String
constant evaluation does not require a runtime allocation.

`+` concatenates two untyped string constants by appending the right operand's
decoded bytes to the left operand's decoded bytes. Empty strings are identity
operands; NUL and invalid UTF-8 bytes are preserved. Concatenation does not
reprocess escapes or normalize Unicode, and its result remains an untyped
string constant. An enclosing context may then select `[]const u8` for the
result. Materialization follows the byte storage rules above.

```ryo
var greeting []const u8 = "hello" + " world";
var equal = ("a" + "\0" + "b") == "a\0b";
var literal_escape = ("\\" + "n") == "\\n";
```

Boolean operations use ordinary typed rules when an operand is typed. A
typed Boolean operand supplies `bool` as the context for an untyped operand;
the result is a typed constant if all operands are constant, and a runtime
value otherwise.

## Default Types

After local expression constraints and enclosing contextual information have
been considered, an untyped constant that still needs a concrete type and has
no type selected by context receives its category's default type: integer
defaults to `i32`, Boolean to `bool`, and
string constants default to `[]const u8`. An integer outside the `i32` range
is a compile-time error when defaulted; defaulting does not search for a wider
type.

```ryo
var a = "aaa"; // no target type supplied; defaults to []const u8
```

Defaulting applies to inferred local declarations and otherwise unconstrained
generic call arguments. With `func identity[T](value T) T`, `identity(10)`
infers `T = i32`, `identity(true)` infers `T = bool`, and `identity("hello")`
infers `T = []const u8`. A function call produces its declared typed result,
not an untyped constant. `var x = expression` and `x := expression` use the same rules.

Only values that require materialization or a concrete type are defaulted;
intermediate untyped operands of an all-untyped constant expression retain
their categories during evaluation. Defaulting never overrides a concrete type
selected by context, changes a typed runtime value, or supplies missing generic
parameters unrelated to a constant argument.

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
