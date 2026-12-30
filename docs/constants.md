# Constants Specification

This document defines scalar and aggregate constants, constant expressions,
contextual typing, defaulting, and their boundary with runtime values. Product
type identity and aggregate construction are defined in the [Type System
Specification](semantic.md#product-types). Lexical forms are defined in
[Syntax](syntax.md). Primitive ranges and typed arithmetic are defined in
[Primitive Types](primitive-types.md). A string literal is an untyped sequence
of bytes that can implicitly convert to `[]const u8`.

## Value Categories

### Untyped constants

An untyped constant has a compile-time value and a constant category, but no
concrete type or runtime representation. The categories are:

| Category | Value | Initial sources | Default type |
| --- | --- | --- | --- |
| Untyped integer | An exact mathematical integer, without width or signedness | Integer and character literals | `i32` |
| Untyped floating-point | An exact rational number, with a sign for zero and no fixed precision | Floating-point literals and mixed untyped numeric arithmetic | `f64` |
| Untyped Boolean | `true` or `false` | Boolean literals | `bool` |
| Untyped string | An exact byte sequence | Decoded string literals | `[N]u8`, where `N` is the decoded byte count |

These categories are not source-level types. They cannot be used as variable,
field, parameter, result, or generic type arguments. Untyped strings are
arbitrary bytes: they may contain NUL and invalid UTF-8 bytes.

If all operands of a supported constant operation are untyped constants, its
result remains an untyped constant in the operation's result category until a
context requires a concrete type. The result category need not equal the
operand category: numeric and string comparisons produce untyped Booleans.
Category validity is checked before evaluation; being constant does not make an
otherwise invalid operation valid.

### Character literals

A character literal is an untyped integer constant whose value is the Unicode
code point selected by its spelling. It follows ordinary integer rules for
arithmetic, contextual typing, `const` bindings, generic value arguments, and
defaulting. Its lexical validity is defined in [Syntax](syntax.md#2-lexical-forms).

```ryo
let a = '한';          // i32, value 54620 (0xD55C)
let ascii: u8 = 'A';   // implicit conversion, value 65
const next = 'a' + 1;  // untyped integer, value 98
let b = u8('한');     // explicit truncation, value 92
let c = u8(a);        // ordinary runtime integer conversion, also 92
```

Implicit conversion requires representability: `let b: u8 = '한';` is invalid.
Explicit conversion follows the integer conversion rules in
[Primitive Types](primitive-types.md); it does not encode the code point as
UTF-8 bytes.

### Typed constants

A typed constant has a compile-time value and a concrete type selected by a
context, a generic value-parameter bound, or an explicit constant conversion.
An integer constant's value must be representable in its selected integer
primitive type. A floating-point constant has a concrete IEEE format, including
rounded finite values, signed zeros, infinities, and NaNs, as defined in
[Floating-Point Types](floating-point.md). A Boolean constant has type `bool`; a materialized string
constant has its selected array or read-only slice type. Typed constant operations follow ordinary
typed operator rules, including their result types; evaluation does not erase
the selected types.

### Runtime values

Variables, fields, parameters, aggregate members, and runtime temporaries have
concrete types. Reading one produces a typed runtime value, even if its
initializer was a constant or an optimizer can prove its value. Constant
folding does not change source-level typing or make a call a constant expression.

For example, `100 + 1` is an untyped integer constant, `let a = 100 + 1`
initializes an `i32` variable, and later reads of `a` produce `i32` values.
Similarly, `let flag = true` and `let text = "hello"` create variables of type
`bool` and `[5]u8`, not untyped constant bindings. Their storage and
lifetime follow the ordinary rules for those types. This distinction also
applies at module level: `const` binds a compile-time value, while `let` and `var`
create [global storage](semantic.md#global-variables), even when initialized
with a constant.

## Compile-time Value Bindings

A `const` declaration establishes a compile-time value binding. In a type
expression, `const` instead qualifies access through a pointer or slice, as
defined in [Pointers and Slices](pointers-and-slices.md).

```ryo
const a = 100;
const b = u8(100);
const c: u8 = 100;
const enabled = true;
const greeting = "hello" + " world";
```

The initializer is required and must be a constant expression defined by this
specification. `const` does not enable execution of ordinary function calls or
reads of runtime variables during compilation. Bindings contain scalar or
aggregate constants. Array constants may retain uninitialized elements, and
copying, returning, or passing such an array does not read those elements.
Every field of a structure constant, every payload component of an enum
constant, and every component of a tuple constant must itself be a compile-time
constant. Projecting an array element requires that element to be initialized.

Without a type annotation, the binding preserves the initializer's constant
category and typed or untyped status. Declaring or referencing the binding does
not itself trigger defaulting. With an annotation, the initializer is checked
against the declared type using contextual typing, and the binding is typed.
Thus `a` is untyped, while `b` and `c` are typed `u8` constants. Explicit
conversion and contextual checking remain distinct: `const x = u8(256);` binds
`u8(0)`, whereas `const x: u8 = 256;` is a compile-time error.

Each use of an untyped binding receives its own context; one use does not
change the binding or constrain another use:

```ryo
const count = 100;
let narrow: u8 = count;
let wide: i64 = count;
let inferred = count;        // i32, runtime and immutable
const next = count + 1;      // untyped integer constant
const large = 2147483648;    // no defaulting at the binding
```

A `const` binding cannot be reassigned. A typed binding has an immutable
addressable location: `&binding` produces `*const T`, and addressable aggregate
fields or array elements retain that read-only access. Repeated address-taking
for one binding identifies the same object. Its ordinary value references
remain compile-time constants with the selected type. An untyped binding has no
concrete runtime type or location and cannot be addressed; use an explicit
annotation or typed conversion when an address is needed. Byte constants
follow the materialization rules below.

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

## Aggregate constants

An aggregate constant is a compile-time value of an existing aggregate type.
It is not another type constructor: a constant `Color` has type `Color`, and a
constant tuple has the same type as a runtime tuple with those component types.
Neither form implies a heap allocation or shared mutable state. Product types
and contextual aggregate construction are specified in the [Type System
Specification](semantic.md#product-types).

Extend constant evaluation over typed aggregate construction and projection.
The same constant mechanism handles nominal and anonymous structures, arrays,
tuples (including the empty tuple), and enum constructors with constant
payloads.

An integer-backed enum variant is a compile-time constant of the enum's nominal
type. An explicit conversion from such a variant to its exact declared
underlying integer type is also a compile-time constant and yields the declared
variant value.

```ryo
type Color struct { r: u8, g: u8, b: u8, a: u8 }

const RED = Color{r: 230, g: 41, b: 55, a: 255};
const ORIGIN: (u8, u8) = (0, 0);
const LEVELS = [3]u8{0, 128, 255};
const RED_CHANNEL = RED.r;
```

Every component of a structure, enum, or tuple constant must satisfy the
supported constant-expression rules. Constant field selection and
constant-index array or tuple projection produce typed constant values;
invalid indexes are compile-time errors. A runtime variable
remains a runtime value even if its initializer is constant. For anonymous
objects created by literal address-taking, expression context determines
lifetime regardless of constant initialization; see
[Object storage and lifetime](pointers-and-slices.md#object-storage-and-lifetime).
A `const` binding is read-only. A writable object remains writable even when
initialized from constants. User-defined
equality or other ordinary function calls do not become compile-time operations
automatically.

Pointer offsets and `usize(pointer)` are runtime operations and cannot be
used to construct compile-time address constants. Existing string
constants may materialize read-only static byte storage inside an aggregate.
Typed null pointers and slices can be a separate explicit extension; they are
not required for the product and constant design.

A typed aggregate `const` has an immutable backing location when addressed;
`&RED` has type `*const Color`, and `&RED.r` has type `*const u8`. An untyped
aggregate binding has no such location. `var color = RED` materializes an
ordinary mutable value copy. Pointer and slice members retain their own access
and lifetime rules; `const` does not recursively freeze external storage.

Aggregate constants do not automatically become legal generic value arguments.
Keep the existing integer and Boolean parameter domain. Projections such as
`RED.r` can be used where their resulting integer type and value are accepted.
Generic constant dependencies and target layout queries remain symbolic until
substitution, under the existing constant-evaluation rules.

An unannotated aggregate constant fixes its type once. It does not become an
untyped aggregate that changes type at every use. Untyped scalar constants keep
their existing behavior until placed in a concretely typed aggregate. `nil`
components still need a type context.

## Integer Lexical Forms

An integer literal has one of these forms:

```text
decimal       ::= digit { digit | "_" }
hexadecimal   ::= "0x" { "_" } hex_digit { hex_digit | "_" }
binary        ::= "0b" { "_" } ("0" | "1") { "0" | "1" | "_" }
```

The prefixes are lowercase and are part of the literal syntax. The digits are
case-insensitive only for hexadecimal digits. `_` is a digit separator and is
removed before the mathematical value is evaluated. It may be repeated or
appear at the end of a digit sequence. A prefixed sequence still requires at
least one digit. A literal has no source-level width or signedness suffix. Its
mathematical value is the value represented by its digits; the base does not
affect later type selection.

The lexer accepts the literal's digit sequence without imposing a primitive
range. Semantic analysis parses it as an exact nonnegative integer. A malformed
prefix or a missing digit is a lexical error. The unary `-` operator remains a
separate expression operator; `-129` is normalized as the negation of the exact
constant `129` before contextual type checking.

## Contextual Typing

An untyped constant receives a concrete type when a context requires one.
The selected type must accept its category and value:

- An integer context selects an integer primitive and requires representability.
- A floating-point context accepts an untyped integer or floating-point constant
  using the rounding and range rules under [Floating-point evaluation](#floating-point-evaluation).
- A Boolean context selects `bool`.
- An untyped string constant initializes `[N]u8` when `N` equals its decoded
  byte count, or implicitly converts to `[]const u8` when required by context.
  Neither conversion changes its bytes; it cannot directly initialize `[]u8`.

Aliases follow their target types. These rules do not add implicit conversions
to distinct named types or between other constant categories. An untyped
floating-point constant does not implicitly convert to an integer, even if its
value is integral; use an explicit conversion.

```ryo
let a: []const u8 = "aaa"; // implicit conversion to the declared type
```

The declared type supplies the conversion target; this does not use the
default-type rule.

Contexts include declared variable, field, parameter, result, and assignment
types; typed operator operands; and expected types propagated through calls,
returns, and generic inference. A condition supplies a Boolean context.
Expected result types do not change an operation's operand categories: the
Boolean result of a comparison does not impose `bool` on its numeric or string
operands.

Integer-specific contexts also include generic integer value-parameter bounds
and fixed-array lengths, which require `usize` representability and the array
validity rules. Boolean generic value-parameter bounds select `bool`.

Examples:

```ryo
let a: i8 = 10;
let b: u8 = 255;
let c: i64 = 100000;
func Buffer[N: u8]() {}
Buffer[10]();
```

The following values are rejected because the selected type cannot represent
them:

```ryo
let a: u8 = 256;
let b: i8 = -129;
Buffer[256]();
```

An untyped constant does not acquire a type from a runtime value merely because
the value happens to be numerically equal. A typed runtime `i32` variable used
where `u8` is expected remains an `i32` value and requires the ordinary explicit
conversion rules.

### Byte storage and materialization

Without a slice context, a string constant materializes as `[N]u8`, including
`[0]u8` for the empty string. Array materialization copies the bytes into ordinary
value storage: `var bytes = "Hello";` is a writable five-element array, while
`const bytes: [5]u8 = "Hello";` is a read-only array binding. Array-to-slice
conversion then requires an array pointer, following the general
[slice construction rules](pointers-and-slices.md#slice-construction).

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
let bytes: []const u8 = greeting;        // static read-only bytes
let inferred = "\xFF\0";                // [2]u8
const fixed: []const u8 = "hello";         // typed slice constant
```

The typed binding `fixed` uses slice operator rules. Constant concatenation
remains an operation on untyped byte constants. Equality also accepts a
concrete fixed byte-array constant of type `[N]u8` against an untyped string
when the string has the required length. The comparison uses the decoded byte
sequences and does not extend to slices or other array element types.

## Constant Expressions

The compile-time constant sources are integer, floating-point, character, Boolean, and string
literals; references to `const` bindings;
[generic constant applications](generic-constants.md);
integer, Boolean, and fixed byte-array generic value parameters;
[type predicates and their captured value bindings](semantic.md#compile-time-type-predicates);
the operators listed below over constant operands; explicit scalar conversions
of constants; typed aggregate construction; constant field selection and
constant-index projection; byte-sequence slicing; `sizeof(T)`; `alignof(T)`;
and `.len` on a fixed-size array or constant byte slice. This list is exhaustive.
Constant-index projection includes byte indexing of string constants and generic
`[N]u8` value parameters. String constants and constant byte arrays may be
range-sliced with constant bounds; the resulting `[]const u8` value can be indexed
or queried for `.len` during constant evaluation. Bounds must satisfy the
ordinary indexing and slicing rules; invalid bounds fail constant evaluation.
Generic value parameters retain their declared types; layout queries and array
lengths retain their specified types. A string argument may supply a `[N]u8`
generic value parameter, with `N` determined by its decoded byte length.
Generic parameter kinds are defined in
[Type System Specification](semantic.md); array length and `.len` semantics are
defined in [Fixed-Size Arrays](fixed-arrays.md).

### Operations on untyped constants

| Operand category | Operators | Untyped result category |
| --- | --- | --- |
| Integer | Unary `-`, `~`; binary `+`, `-`, `*`, `/`, `%`, `&`, `\|`, `^`, `<<`, `>>` | Integer |
| Integer | `==`, `!=`, `<`, `<=`, `>`, `>=` | Boolean |
| Floating-point, or mixed integer/floating-point | Unary `-`; binary `+`, `-`, `*`, `/`, `%` | Floating-point |
| Floating-point, or mixed integer/floating-point | `==`, `!=`, `<`, `<=`, `>`, `>=` | Boolean |
| Boolean | `!`, `&&`, `\|\|`, `==`, `!=` | Boolean |
| String | `+` | String |
| String | `==`, `!=` | Boolean |

Binary operations in this table require the listed categories; mixed untyped
numeric operands follow the floating-point rules below. Parentheses preserve
the value and category. String ordering and
Boolean ordering are not defined.

```ryo
let total = 100 + 1;                 // untyped integer result, then i32
let ordered = 100 < 101;             // untyped Boolean result, then bool
let enabled = !false && true;        // untyped Boolean result, then bool
let same = "A" == "\x41";            // untyped Boolean result, then bool
let text = "hello" + " world";       // untyped string result, then [11]u8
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
let a: u8 = 10 + 20;
let b: i64 = 100 * 200;
let mask: u8 = 0xff & 0b1111;
```

The compiler first evaluates an all-untyped constant expression exactly, then
checks the resulting value against the selected target type. Thus `let x: u8 =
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

### Floating-point evaluation

A floating-point literal denotes an exact rational value: decimal exponents
scale by powers of ten, while hexadecimal significands and binary exponents
scale by powers of two. There is no host-precision or IEEE-format rounding at
lexing or at an untyped `const` declaration. Untyped values are finite and
retain the sign of zero; they do not include NaN or infinity.

For all-untyped numeric operands, the presence of a floating-point operand
selects exact rational arithmetic for `+`, `-`, `*`, `/`, and `%`. Division or
remainder by zero is a compile-time error. Two untyped integers still use integer division:
`1 / 2` is integer zero, whereas `1.0 / 2` is the exact floating-point constant
one-half. Comparisons compare exact values and produce untyped Booleans.
Unary negation flips the zero sign; other zero signs follow the nearest-even
rules in [Floating-Point Types](floating-point.md#arithmetic-and-comparisons).
Exact cancellation produces positive zero. No operation introduces rounding
until a concrete floating-point type is selected.

Implicitly converting an untyped integer constant to `f32`, `f64`, or `f128`
requires that the target format represent its mathematical value exactly.
Loss of precision or overflow is a compile-time error, including after generic
type inference or substitution. For example, `let x: f32 = 16777218;` is valid,
but `let x: f32 = 16777217;` is not. Exact representability concerns the
constant's value, not whether its magnitude fits within the format's
consecutive-integer range. An explicit cast such as `f32(16777217)` allows
rounding to nearest, ties to even, and produces 16777216.

Materializing an untyped floating-point constant rounds once to the target
format using nearest, ties to even. Rounding is permitted even when the exact
value is not representable, as for `0.1`. A finite constant whose rounded
result would be infinity is a compile-time error for either untyped numeric
category, including in an explicit conversion or defaulting. Underflow may produce a subnormal or
signed zero. An untyped integer zero materializes as positive zero; an untyped
floating-point zero retains its sign.

An all-untyped expression is evaluated before materialization, even when its
destination has an expected type. Thus `f32(0.1 + 0.2)` rounds the exact sum
once; `f32(0.1) + f32(0.2)` rounds each operand and then the typed addition.
A typed floating-point operand supplies its format to an untyped numeric
operand; subsequent arithmetic follows the typed IEEE rules. An untyped
floating-point operand cannot be combined with a typed integer operand without
an explicit conversion. Two typed floating-point operands use their common
format. These rules also apply when the typed operands are constants.

```ryo
const ratio = 1.0 / 10;          // exact, untyped
let small: f32 = ratio;          // rounded directly to binary32
let wide: f128 = ratio;          // independently rounded to binary128
let inferred = 0.5;             // f64
let half: f32 = 1 / 2;           // +0.0: integer division happened first
const equal = 0.1 + 0.2 == 0.3; // true: exact untyped arithmetic
const inf = f64(1) / f64(0);    // typed IEEE arithmetic: +infinity
const nan = f64(0) / f64(0);    // typed IEEE arithmetic: NaN
const negative_zero = -0.0;     // untyped negative zero
```

Typed floating-point constant evaluation uses the same format, rounding,
subnormal, NaN, infinity, and comparison rules as runtime evaluation. It may
produce infinity or NaN without a compilation error. Typed float-to-integer
conversion failures are compile-time errors when evaluated as constants, as
specified in [Floating-Point Types](floating-point.md#conversions).

Floating-point constants do not add floating-point generic value parameters.
An explicit conversion such as `usize(3.0)` can produce an integer constant
for an integer value parameter; the resulting integer follows its ordinary
range and validity rules.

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

During generic constant evaluation, a concrete `[N]u8` value parameter may be
compared with an untyped string using the same byte comparison. The literal is
accepted only when it is representable as the parameter's fixed array type.

`+` concatenates two untyped string constants by appending the right operand's
decoded bytes to the left operand's decoded bytes. Empty strings are identity
operands; NUL and invalid UTF-8 bytes are preserved. Concatenation does not
reprocess escapes or normalize Unicode, and its result remains an untyped
string constant. An enclosing context may then select `[]const u8` for the
result. Materialization follows the byte storage rules above.

```ryo
let greeting: []const u8 = "hello" + " world";
let equal = ("a" + "\0" + "b") == "a\0b";
let literal_escape = ("\\" + "n") == "\\n";
```

Boolean operations use ordinary typed rules when an operand is typed. A
typed Boolean operand supplies `bool` as the context for an untyped operand;
the result is a typed constant if all operands are constant, and a runtime
value otherwise.

## Default Types

After local expression constraints and enclosing contextual information have
been considered, an untyped constant that still needs a concrete type and has
no type selected by context receives its category's default type: integer
defaults to `i32`, floating-point to `f64`, Boolean to `bool`, and
string constants default to `[N]u8`, where `N` is their decoded byte count. An integer outside the `i32` range
is a compile-time error when defaulted; defaulting does not search for a wider
type. Floating-point defaulting applies the materialization rules above and
does not search for a wider format when the value overflows `f64`.

```ryo
let a = "aaa"; // no target type supplied; defaults to [3]u8
```

Defaulting applies to inferred local and module-level `var` and `let` declarations and
otherwise unconstrained generic call arguments. With `func identity[T](value: T) T`, `identity(10)`
infers `T = i32`, `identity(0.5)` infers `T = f64`, `identity(true)` infers `T = bool`, and `identity("hello")`
infers `T = [5]u8`. A function call produces its declared typed result,
not an untyped constant. `var x = expression`, `let x = expression`, and `x := expression` use the same
inference and defaulting rules. The first and third forms are mutable, while
`let` is immutable.

A parameter `value: [N]u8` can infer `N` from an untyped string argument,
including zero-length and multibyte strings. A parameter `value: []const u8`
accepts an untyped string through its contextual slice conversion. These are
distinct contexts: slice types are not generic value parameter constraints;
use `[N]u8` when a string or byte array is a generic value argument. The same
array rule applies to generic functions, constants, and types.

Only values that require materialization or a concrete type are defaulted;
intermediate untyped operands of an all-untyped constant expression retain
their categories during evaluation. Defaulting never overrides a concrete type
selected by context, changes a typed runtime value, or supplies missing generic
parameters unrelated to a constant argument.

Integer and Boolean generic parameter kinds, argument checking, inference, and
symbolic substitution are defined in
[Type System Specification](semantic.md#compile-time-value-parameters).

## Explicit Conversions

Conversions involving a floating-point type follow
[Floating-Point Types](floating-point.md#conversions), with untyped source
materialization as defined above. An explicit conversion from an untyped
floating-point constant to an integer truncates the exact rational value
toward zero and requires the result to fit the integer type. It does not
first round to `f64`, and it does not use integer-to-integer wrapping.

An explicit integer conversion uses the ordinary integer conversion semantics
in [Primitive Types](primitive-types.md), including when its source is an
untyped integer constant. The source mathematical value is reduced to the
target width by discarding high bits; the resulting bit pattern is interpreted
using the target type's signedness. Thus `u8(256)` is `0`, `u8(257)` is `1`,
and `i8(255)` is `-1`. An untyped integer constant assigned directly in a
context that selects the target type is instead checked for representability
and is not truncated.

```ryo
let a: i32 = 10;
let b: u8 = u8(a);
let c: u8 = u8(256);
```

The explicit conversion at `u8(a)` is required because `a` is a runtime `i32`
value. `let b: u8 = a` is not an untyped-constant conversion. In `u8(256)`, the
explicit conversion applies the target-width conversion semantics, whereas
`let c: u8 = 256` is rejected because contextual initialization requires
representability.

An explicit conversion from a Boolean constant to an integer produces the
integer constant `0` for `false` or `1` for `true`, with the target integer
type. For example, `i32(false)` is the typed integer constant `0` and
`u8(true)` is the typed integer constant `1`. This conversion is explicit;
Boolean values do not implicitly convert to integers, and integers do not
convert to Booleans.

## C string expressions

`c"..."` produces a typed native pointer to static NUL-terminated storage;
it is not an ordinary untyped string constant and is currently rejected in a
`const` initializer. Its boundary rules are defined in
[C Interoperability](c-interop.md#records-pointers-and-strings).
