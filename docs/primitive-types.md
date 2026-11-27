# Ryo Primitive Types

## 1. Syntax

Primitive names are identifiers. They are not lexer keywords and do not have a
separate token class.

The lexical status of `true` and `false` is defined by [Syntax](syntax.md);
they are currently keywords that form Boolean literals, not user-definable
primitive names.

```ryo
var count i32 = 0;
var enabled bool = false;
var byte u8 = 0;
var text string = "";
```

Primitive type names use the ordinary named-type syntax. Primitive literals use
the ordinary literal productions:

```ryo
true;
false;
42;
"hello";
```

The literal's type and validity are determined after name resolution and
semantic checking.

## 2. Language Semantics

The core environment provides these primitive types:

| Type | Valid values | Required semantic facts |
| --- | --- | --- |
| `bool` | `true` and `false` only | Boolean operators and conditions accept this type; every stored value must be the byte `0` or `1`, and no other bit pattern is a valid `bool`. |
| `i8` | signed 8-bit integers | Decimal integer literals, arithmetic, comparison, and conversion rules use the signed 8-bit domain. |
| `i16` | signed 16-bit integers | Decimal integer literals, arithmetic, comparison, and conversion rules use the signed 16-bit domain. |
| `i32` | signed 32-bit integers | Decimal integer literals, arithmetic, comparison, and conversion rules use the signed 32-bit domain. |
| `i64` | signed 64-bit integers | Decimal integer literals, arithmetic, comparison, and conversion rules use the signed 64-bit domain. |
| `u8` | unsigned 8-bit integers | Decimal integer literals, arithmetic, comparison, and conversion rules use the unsigned 8-bit domain. |
| `u16` | unsigned 16-bit integers | Decimal integer literals, arithmetic, comparison, and conversion rules use the unsigned 16-bit domain. |
| `u32` | unsigned 32-bit integers | Decimal integer literals, arithmetic, comparison, and conversion rules use the unsigned 32-bit domain. |
| `u64` | unsigned 64-bit integers | Decimal integer literals, arithmetic, comparison, and conversion rules use the unsigned 64-bit domain. |
| `isize` | signed integer with the target pointer width | Its width is the selected target's pointer width. |
| `usize` | unsigned integer with the target pointer width | Its width is the selected target's pointer width. |
| `string` | defined in [String and Byte Storage](string-and-byte-storage.md) | Core primitive identity and storage representation. |

Each fixed-width integer's width and signedness are part of its primitive
definition. No integer primitive is an alias of another integer primitive.

### 2.1 Integer Literals and Arithmetic

Integer constants are untyped and represent exact mathematical integer values.
An integer constant remains untyped when it is used in a constant expression
whose operands are all untyped integer constants. Such constant expressions
are evaluated exactly and do not overflow.

The minus sign remains a unary operator in source syntax. During constant
expression normalization, the sign and decimal digits are combined before
type assignment and evaluated as one arbitrary-precision signed constant. The
normalized constant value therefore represents the complete value. Thus
`-9223372036854775808` is one signed constant for range checking against
`i64`; it is not first evaluated as a positive `i64` literal and then negated.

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

Integer comparisons use the operand types' signedness. If both operands are
signed, `<`, `<=`, `>`, and `>=` compare their two's-complement values. If both
operands are unsigned, they compare their unsigned values. A comparison
between a signed and an unsigned integer requires an explicit conversion; no
implicit common integer type is selected.

When an untyped integer constant is used as an operand of a binary integer
operation with a typed integer operand, the constant is implicitly converted to
the type of the typed operand. The constant must be representable by that type.
The same contextual conversion applies when generic constraint solving selects
the operand type; the conversion is delayed until the enclosing expression's
constraints have been solved.

If both operands have typed integer types, their types must be identical.
Otherwise, an explicit conversion is required.

When an untyped integer constant is used in a context requiring a specific
integer type, including a type selected by generic constraint solving, it is
converted to that type if its value is representable. Otherwise, the program
is rejected at compile time. The context must select one concrete type; no
implicit least-common or widening integer type is introduced.

When no context determines an integer type after local constraint solving, an
untyped integer constant defaults to `isize`. Integer constants retain
arbitrary precision until this defaulting or another context assigns a
concrete integer type. The constant must be representable by that type.

Shift expressions have separate typing rules. The left operand determines the
result type when it is typed. An untyped left operand remains an untyped exact
integer when the shift count is an untyped non-negative constant; the result is
then typed by its surrounding context or defaults to `isize` when no context
exists. A typed left operand accepts an integer shift count, including an
untyped constant that is representable as a non-negative shift count. A
negative constant shift count is a compile-time error; a negative runtime
shift count invokes `panic()`. A shift count greater than or equal to the
operand width is permitted and produces the result specified below.

For example:

| Expression | Result |
| --- | --- |
| `var x u8 = 1 + 2` | Legal; `x` has type `u8` |
| `var x u8 = 200 + 100` | Compile-time error; `300` is not representable by `u8` |
| `var a u8 = 10; b := a + 2` | Legal; `b` has type `u8` |
| `var a i32 = 10; b := a + 2` | Legal; `b` has type `i32` |
| `var a i32 = 10; var b u8 = a + 2` | Compile-time error; both operands are typed differently |
| `var a u8 = 10; var b i32 = 20; c := a + b` | Compile-time error; both operands are typed differently |
| `x := 1 + 2` | Legal; `x` has the default type `isize` |
| `value := identity[i32](7); expect_eq(7, value)` | Legal when the equality constraint selects `i32` for the untyped expected constant |

An explicit conversion from an integer primitive of width `M` to an integer
primitive of width `N` converts the source bit pattern to the target width.
When `N > M`, a signed source is sign-extended and an unsigned source is
zero-extended. When `N < M`, the high bits are discarded. The resulting bit
pattern is interpreted using the target's signedness. A conversion does not
perform a runtime range check. There is no implicit conversion between
different integer primitive types.

An explicit conversion is never used to resolve an otherwise conflicting
operator or call constraint. It changes the type of the converted expression
at the conversion site; the resulting value must then satisfy the surrounding
operation's ordinary same-type rules.

Primitive semantics include:

1. A literal is accepted only when its value is in the selected primitive's
   domain.
2. An operator is valid only for the primitive operands specified by the
   language rules.
3. An integer value cannot be used as a Boolean value.
4. An invalid primitive value is not a valid Ryo value.

### 2.2 Boolean Semantics

The language values of `bool` are exactly `false` and `true`. Their memory
encodings are byte `0` and byte `1`. Integer values are not implicitly or
explicitly convertible to `bool`; use a comparison such as `x != 0` when a
Boolean condition is intended. `bool` values are produced by Boolean literals,
comparisons, `!`, `&&`, and `||`.

Boolean operators accept only `bool` operands. `&&` and `||` short-circuit,
and `==` and `!=` compare Boolean values. Every Boolean operator produces a
valid `bool`.

### 2.3 String Semantics

`string` is a core primitive. Its byte values and storage
representation are defined in [String
and Byte Storage](string-and-byte-storage.md).

## 3. Core Declarations and Source Programs

The core environment provides primitive declarations as predeclared core
declarations. A primitive is available without an import and uses the ordinary
type-name syntax.

Source declarations participate in ordinary name lookup. If a source program
declares a type with the same spelling as a core primitive, that source
declaration is selected in that scope and is an ordinary user-defined type. It
does not inherit the primitive's value domain, operators, or layout.

```ryo
type i32 struct {
    value bool
}
```

This is an ordinary structure declaration with the same spelling as a core
declaration. After it is selected by lookup, `i32` denotes the structure in
that scope; it does not denote the core integer type.

The core declaration supplies the primitive's semantic definition. A primitive
is a terminal value definition rather than a composite source definition.

There is currently no qualified `core::` path in the source syntax. A source
declaration that shadows a primitive name therefore makes the core declaration
inaccessible by that name in the shadowed scope. A different scope can still
resolve the core declaration when ordinary name lookup does not encounter the
shadowing declaration.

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
from user-visible fields. The representation and storage rules for `string`
are defined in [String and Byte Storage](string-and-byte-storage.md).

For example, the definition of `bool` supplies the two language values
`true` and `false`, the valid stored-byte range 0 through 1, and the rule that
its language representation is one byte. Each integer definition supplies its
own signedness, width, and value domain. A composite type containing a
primitive obtains that component's information from the selected primitive
definition.

The `string` primitive definition is resolved using the representation and
storage rules in [String and Byte Storage](string-and-byte-storage.md). That
document supplies the pointer-and-length representation, byte semantics,
literal storage and conversions.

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
[Internal Calling Convention](compiler-design.md#internal-calling-convention).

For example, the `bool` definition supplies a one-byte size and alignment and
the valid stored range 0 through 1. A containing struct obtains that field
layout from the resolved `bool` identity, then applies its own padding and
alignment rules. The same rule applies to all integer primitives. For
`string`, the component layout is obtained from
[String and Byte Storage](string-and-byte-storage.md).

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
