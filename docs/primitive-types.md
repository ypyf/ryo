# Ryo Primitive Types

## 1. Syntax

Primitive names are identifiers. They are not lexer keywords and do not have a
separate token class.

The lexical status of `true` and `false` is defined by [Syntax](syntax.md);
they are currently keywords that form Boolean literals, not user-definable
primitive names.

```ryo
let count: i32 = 0;
let enabled: bool = false;
let byte: u8 = 0;
```

Primitive type names use the ordinary named-type syntax. Primitive literals use
the ordinary literal productions:

```ryo
true;
false;
42;
```

Integer, floating-point, and Boolean literals initially have the untyped categories defined in
[Constants](constants.md). Contextual typing and defaulting select their
concrete primitive types during semantic checking.

## 2. Language Semantics

The core environment provides these primitive types:

| Type | Valid values | Required semantic facts |
| --- | --- | --- |
| `bool` | `true` and `false` only | Boolean operators and conditions accept this type; every stored value must be the byte `0` or `1`, and no other bit pattern is a valid `bool`. |
| `i8` | signed 8-bit integers | Arithmetic, comparison, and conversion rules use the signed 8-bit domain. |
| `i16` | signed 16-bit integers | Arithmetic, comparison, and conversion rules use the signed 16-bit domain. |
| `i32` | signed 32-bit integers | Arithmetic, comparison, and conversion rules use the signed 32-bit domain. |
| `i64` | signed 64-bit integers | Arithmetic, comparison, and conversion rules use the signed 64-bit domain. |
| `u8` | unsigned 8-bit integers | Arithmetic, comparison, and conversion rules use the unsigned 8-bit domain. |
| `u16` | unsigned 16-bit integers | Arithmetic, comparison, and conversion rules use the unsigned 16-bit domain. |
| `u32` | unsigned 32-bit integers | Arithmetic, comparison, and conversion rules use the unsigned 32-bit domain. |
| `u64` | unsigned 64-bit integers | Arithmetic, comparison, and conversion rules use the unsigned 64-bit domain. |
| `isize` | signed integer with the target pointer width | Its width is the selected target's pointer width. |
| `usize` | unsigned integer with the target pointer width | Its width is the selected target's pointer width. |
| `f32` | IEEE 754 binary32 values | See [Floating-Point Types](floating-point.md). |
| `f64` | IEEE 754 binary64 values | See [Floating-Point Types](floating-point.md). |
| `f128` | IEEE 754 binary128 values | See [Floating-Point Types](floating-point.md). |

Each fixed-width integer's width and signedness are part of its primitive
definition. No integer primitive is an alias of another integer primitive.

### 2.1 Integer Literals and Arithmetic

Integer literal categories, contextual typing, constant evaluation, defaulting,
and conversion from untyped values are specified in
[Constants](constants.md).

For an integer type with width `N`, addition, subtraction, and multiplication
produce the unique result modulo `2^N`. Signed results use the corresponding
two's-complement interpretation; unsigned results use the unsigned
interpretation. Integer overflow and underflow are therefore defined behavior.
Division and remainder truncate toward zero. For signed operands, the
remainder has the sign of the dividend. Division or remainder by zero invokes
`panic()`. Signed minimum divided by `-1` produces the minimum signed value and
remainder zero. Bitwise operators operate on the fixed-width representation.
Left shifts discard bits shifted out; right shifts are arithmetic for signed
operands and logical for unsigned operands. A shift count greater than or
equal to the operand width is permitted: left shift produces zero, and right
shift produces the sign-fill or zero-fill result. A negative runtime shift
count invokes `panic()`.

#### Lossless integer conversions and common types

A typed integer value of type `S` implicitly converts to integer primitive
`T` when every value representable by `S` is representable by `T`. This rule
uses the source type's full range, including for typed compile-time constants.
It applies to initializers, assignments, arguments, returns, and aggregate
elements and fields. Aliases use their underlying primitive identity; distinct
user-defined newtypes require explicit construction and field access.

For source width `M` and target width `N`, the permitted conversions are:

- Same signedness: `M <= N`.
- Unsigned to signed: `M < N`.

Signed-to-unsigned conversion requires an explicit conversion. Implicit
conversions preserve the mathematical value and require no runtime range check.

Arithmetic (`+`, `-`, `*`, `/`, `%`), bitwise (`&`, `|`, `^`), and integer
comparison (`==`, `!=`, `<`, `<=`, `>`, `>=`) operators select a common integer
type for two typed integer operands. Both operands implicitly convert to that type
before the operation. Arithmetic and bitwise results have the common type;
comparisons produce `bool` and use the common type's signedness.

For a data pointer on the left of `+` or `-`, the integer offset retains
its own type. Address arithmetic and the explicit `usize(pointer)` conversion
follow [Pointers and Slices](pointers-and-slices.md#addresses-and-pointer-arithmetic).

The common type is determined as follows after alias normalization:

1. Identical types retain that type.
2. If exactly one operand type can losslessly represent the other, select it.
3. If both types represent the same range, select the fixed-width primitive
   with that range. This resolves ties involving `isize` or `usize`.
4. Otherwise, select the smallest supported signed fixed-width primitive
   whose range contains both operand ranges. If none exists, the operation
   is a type error.

Pointer-sized types use the selected target's pointer width. Examples include
`u8 + i32 -> i32`, `i16 + u16 -> i32`, and `u8 + u16 -> u16`.
`i64` and `u64` have no common integer type. Selection depends on types, even
when a particular operand's value would fit in a smaller type. An expected
result type may receive a lossless conversion of the result; it does not
change the operation's common type or overflow width.

Untyped operands first follow [Constants](constants.md).
Shifts use the separate rule below.

Shift result typing and runtime behavior follow the left operand's integer
type. Constant shift counts and untyped operands follow
[Constants](constants.md). A negative runtime shift count
invokes `panic()`. A shift count greater than or equal to the operand width is
permitted and produces the result specified below.

For example:

| Expression | Result |
| --- | --- |
| `let a: u8 = 10; let b = a + 2` | Legal; `b` has type `u8` |
| `let a: i32 = 10; let b = a + 2` | Legal; `b` has type `i32` |
| `let a: i32 = 10; let b: u8 = a + 2` | Compile-time error; the `i32` result cannot implicitly narrow to `u8` |
| `let a: u8 = 10; let b: i32 = 20; let c = a + b` | Legal; `c` has type `i32` and value `30` |

An explicit conversion from an integer primitive of width `M` to an integer
primitive of width `N` converts the source bit pattern to the target width.
When `N > M`, a signed source is sign-extended and an unsigned source is
zero-extended. When `N < M`, the high bits are discarded. The resulting bit
pattern is interpreted using the target's signedness. An explicit conversion performs no
runtime range check.

An explicit conversion from `bool` to any integer primitive is also permitted.
It materializes `false` as integer zero and `true` as integer one. This is a
one-way explicit conversion: it is not an implicit conversion, and integer to
`bool` conversion remains invalid. The resulting integer then follows the
target type's ordinary width and signedness rules.

An explicit conversion is never used to resolve an otherwise conflicting
operator or call constraint. It changes the type of the converted expression
at the conversion site; the resulting value must then satisfy the surrounding
operation's ordinary operand rules.

Primitive semantics include:

1. A literal is accepted only under its category's materialization rules in
   [Constants](constants.md), including integer representability and
   floating-point rounding.
2. An operator is valid only for the primitive operands specified by the
   language rules.
3. An integer value cannot be used as a Boolean value.
4. An invalid primitive value is not a valid Ryo value.

### 2.2 Boolean Semantics

The language values of `bool` are exactly `false` and `true`. Their memory
encodings are byte `0` and byte `1`. Integer values are not implicitly or
explicitly convertible to `bool`; use a comparison such as `x != 0` when a
Boolean condition is intended. A `bool` may be explicitly converted to an
integer, with `false` becoming `0` and `true` becoming `1`. `bool` values are
produced by Boolean literals, comparisons, `!`, `&&`, and `||`.

Boolean operators accept only `bool` operands. `&&` and `||` short-circuit,
and `==` and `!=` compare Boolean values. Every Boolean operator produces a
valid `bool`.

### 2.3 Floating-Point Semantics

Floating-point representation, arithmetic, comparisons, conversions, and target
support are defined in [Floating-Point Types](floating-point.md). Floating-point
arithmetic does not use integer overflow, division-by-zero, or conversion rules.

## 3. Core Declarations and Source Programs

The core environment provides primitive declarations as predeclared core
declarations. A primitive is available without an import and uses the ordinary
type-name syntax.

Source declarations participate in ordinary name lookup. A source type may use
the same spelling as a core primitive; it then has an independent nominal
identity and uses the source declaration's representation and type rules. The
source type does not inherit the primitive's value domain, operators, or layout,
and the core primitive identity remains unchanged.

```ryo
type i32 struct {
    value: bool
}
```

This is an ordinary structure declaration with the same spelling as a core
declaration. Within that module, unqualified `i32` denotes the structure; the
core integer remains a separate declaration with its own identity and rules.

The core declaration supplies the primitive's semantic definition. A primitive
is a terminal value definition rather than a composite source definition.

The source language currently provides no qualified path for selecting the core
declaration from a scope containing a same-spelled source type. A different
scope can resolve the core primitive when ordinary lookup selects the core
declaration.

## 4. Compiler Data for a Resolved Primitive

The resolved definition of a primitive contains:

- the primitive's value domain;
- literal and operator rules;
- signedness, width, or encoding when applicable;
- signedness and width properties;
- target-independent memory-representation rules; and
- the layout rule used by the target layout computation.

These facts belong to the selected primitive definition. A user declaration
with the same spelling has a different identity and a different definition.

A primitive definition is terminal because it has no Ryo-defined underlying
type, fields, or variants from which its representation can be derived. Its
representation is supplied by the primitive definition rather than derived
from user-visible fields.

For example, the definition of `bool` supplies the two language values
`true` and `false`, the valid stored-byte range 0 through 1, and the rule that
its language representation is one byte. Each integer definition supplies its
own signedness, width, and value domain. A composite type containing a
primitive obtains that component's information from the selected primitive
definition.

The primitive definition is target-independent. A selected target produces its
own size and alignment result. One resolved primitive identity may
produce a different target layout for each selected target configuration. The
target layout result is cached and keyed by the selected target configuration;
the ABI classification is a separate result computed from that target layout
and Ryo's internal ABI contract.

## 5. Use Across Compilation Stages

Primitive information is carried forward as resolved type information. Each
stage uses a different part of that information:

### 5.1 Lexing and Parsing

Primitive names are read as named types. Literal and operator syntax is formed
before semantic type assignment. Constant-expression normalization may combine
a unary minus with its decimal literal as specified in Section 2.1.

### 5.2 Name Resolution and Semantic Analysis

Name resolution selects a declaration from the source and core declarations.
If the selected declaration is a primitive, semantic analysis applies its
value domain, literal rules, and operator rules to literals,
operators, assignments, calls, and conversions.

If a source declaration shadows a core primitive name, the source declaration's
identity and rules apply in that scope.

### 5.3 HIR

HIR records the selected primitive identity on typed expressions, declarations,
parameters, and results. Literals and operators in HIR have already been
checked against that definition.

### 5.4 MIR

MIR carries the selected primitive identity on values, MIR Slots, locations,
instructions, and function signatures.

### 5.5 Concrete MIR Layout and ABI

After generic MIR and its summaries have been verified and types substituted,
concrete MIR preparation evaluates every reachable resolved type for the
selected target. Layout and ABI facts pass final concrete MIR verification
before LLVM lowering. Symbolic `sizeof(T)` and `alignof(T)` queries are resolved
at this stage from the same layout records. For a
primitive identity, evaluation terminates at the primitive definition and
applies its layout rule to the selected target data layout. For a user-defined type, the general composite
layout algorithm recursively requests the layouts of its fields or payloads;
when one of those types is primitive, that request uses the primitive terminal
definition.

The layout result records the final target-dependent facts needed by lowering,
including size, alignment, and physical representation. A primitive itself has
no field or payload offsets. If it is used in an aggregate, the enclosing
aggregate layout computes that field's or payload's offset from the primitive's
size and alignment.

The three kinds of information remain distinct:

- **Resolved type definition:** target-independent language facts such as
  width, signedness, value domain, and valid Boolean encodings.
- **Target layout:** the selected target's size, alignment, storage type, and
  physical representation for one resolved type identity.
- **ABI classification:** the selected target calling convention's parameter
  and result modes, computed from the target layout and the ABI contract.

ABI classification uses the target layout and the passing rules in
[Compiler Backend Boundary](compiler-design.md#backend-boundary).

For example, the `bool` definition supplies a one-byte size and alignment and
the valid stored range 0 through 1. A containing struct obtains that field
layout from the resolved `bool` identity, then applies its own padding and
alignment rules. The same rule applies to all integer primitives.

### 5.6 LLVM Lowering

LLVM lowering consumes the verified concrete MIR layout and ABI results. It maps
the resolved primitive representation to the target LLVM value or storage
type, emits loads, stores, constants, comparisons, and calls using those
results, and uses the already classified parameter and result modes.

LLVM lowering represents the Boolean language value as LLVM `i1` where an SSA
value is required and uses one byte for memory. Stores extend `i1` to `i8`.
A non-0/1 byte is an invalid Boolean representation and has the undefined
behavior specified for invalid pointer or runtime representations. Integer
overflow remains modulo `2^N`; the corresponding LLVM arithmetic has no
overflow assumptions. Signed division and remainder lower through a checked
path: division or remainder by zero invokes `panic()`, and the signed pair
`MIN / -1` produces `MIN` and zero without executing an LLVM `sdiv` or `srem`
whose operands have that pair. Other LLVM flags follow the guarantees of their
Ryo operator rules.

Unsigned division and remainder also check for a zero divisor. Shift lowering
checks a signed runtime count for negativity before any narrowing, then
handles counts at least the operand width with the specified zero-fill or
sign-fill result. No emitted LLVM shift executes with an out-of-range count,
including when a select is used for the final result. These checks preserve
the source count's meaning rather than masking it to the operand width.

## C scalar aliases

`std/ffi` supplies target-selected C scalar aliases such as `ffi.c_int`. They
retain ordinary Ryo annotation, conversion and arithmetic rules; they do not introduce distinct
C integer-rank identities. The current implementation derives C variadic
promotions from the resolved Ryo primitive types and selected target profile;
this is sufficient for the supported ABI profiles. A future profile that needs
to distinguish C ranks sharing one Ryo representation may add compiler-internal
metadata while preserving these aliases. The authoritative mappings and C
variadic promotion rules are in [C Interoperability](c-interop.md#c-scalar-types).
