# Ryo Primitive Types

## 1. Syntax

Primitive names are identifiers. They are not lexer keywords and do not have a
separate token class.

The lexical status of `true` and `false` is defined by [Syntax](syntax.md);
they are currently keywords that form Boolean literals, not user-definable
primitive names.

```ryo
var count i32
var enabled bool
var byte u8
var text string
```

Primitive type names use the ordinary named-type syntax. Primitive literals use
the ordinary literal productions:

```ryo
true
false
42
"hello"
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
| `string` | defined in [String and Byte Storage](string-and-byte-storage.md) | Core primitive identity; value, storage, byte-operation, and borrow rules are defined there. |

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

If both operands have typed integer types, their types must be identical.
Otherwise, an explicit conversion is required.

When an untyped integer constant is used in a context requiring a specific
integer type, it is converted to that type if its value is representable.
Otherwise, the program is rejected at compile time.

When no context determines an integer type, an untyped integer constant
defaults to `i32`. This default is specific to Ryo and does not depend on
source declarations that shadow the name `i32`.

Shift expressions have separate typing rules. The left operand determines the
result type when it is typed. An untyped left operand remains an untyped exact
integer when the shift count is an untyped non-negative constant; the result is
then typed by its surrounding context or defaults to `i32` when no context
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
| `x := 1 + 2` | Legal; `x` has the default type `i32` |

An explicit conversion from an integer primitive of width `M` to an integer
primitive of width `N` converts the source bit pattern to the target width.
When `N > M`, a signed source is sign-extended and an unsigned source is
zero-extended. When `N < M`, the high bits are discarded. The resulting bit
pattern is interpreted using the target's signedness. A conversion does not
perform a runtime range check. There is no implicit conversion between
different integer primitive types.

Primitive semantics include:

1. A literal is accepted only when its value is in the selected primitive's
   domain.
2. An operator is valid only for the primitive operands specified by the
   language rules.
3. An integer value cannot be used as a Boolean value.
4. Copy, borrow, and Drop behavior is determined by the resolved type
   definition.
5. An invalid primitive value is not a valid Ryo value.

### 2.2 Primitive Ownership Properties

| Primitive | Copy | Drop | Ownership fact |
| --- | --- | --- | --- |
| `bool` | yes | no | one-byte scalar value |
| `i8`, `i16`, `i32`, `i64` | yes | no | signed scalar value; every bit pattern of the declared width is valid |
| `u8`, `u16`, `u32`, `u64` | yes | no | unsigned scalar value; every bit pattern of the declared width is valid |
| `string` | yes | no | Copy and ownership behavior are defined in [String and Byte Storage](string-and-byte-storage.md) |

Every primitive in this table is Copy and therefore is not an Owned value. The
Owned category applies to non-Copy values such as user-defined aggregates and
`Vec[T]`; it is not inferred from the primitive table's Drop column. The table
describes language properties. It does not by itself select a calling
convention or a target machine type. String-specific Copy and borrow behavior
is defined in [String and Byte Storage](string-and-byte-storage.md).

### 2.3 Boolean Semantics

The language values of `bool` are exactly `false` and `true`. Their memory
encodings are byte `0` and byte `1`. Integer values are not implicitly or
explicitly convertible to `bool`; use a comparison such as `x != 0` when a
Boolean condition is intended. `bool` values are produced by Boolean literals,
comparisons, `!`, `&&`, and `||`.

Boolean operators accept only `bool` operands. `&&` and `||` short-circuit,
and `==` and `!=` compare Boolean values. Every Boolean operator produces a
valid `bool`.

### 2.4 String Semantics

`string` is a core primitive. Its value domain, byte operations, storage
representation, conversions, and borrow dependencies are defined in [String
and Byte Storage](string-and-byte-storage.md).

## 3. Core Declarations and Source Programs

The core environment provides primitive declarations as predeclared library
declarations. A primitive is available without an import and uses the ordinary
type-name syntax.

Source declarations participate in ordinary name lookup. If a source program
declares a type with the same spelling as a core primitive, that source
declaration is selected in that scope and is an ordinary user-defined type. It
does not inherit the primitive's value domain, operators, Copy behavior, or
layout.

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
- Copy, borrow, and Drop properties;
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
literal storage, conversions, and borrow dependency rules.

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
value domain, literal rules, operator rules, and ownership facts to literals,
operators, assignments, calls, and conversions.

If a source declaration shadows a core primitive name, the source declaration's
identity and rules apply in that scope.

### 5.3 HIR

HIR records the selected primitive identity on typed expressions, declarations,
parameters, and results. Literals and operators in HIR have already been
checked against that definition.

### 5.4 MIR

MIR carries the selected primitive identity on values, MIR Slots, locations,
instructions, and function signatures. MIR analyses use its Copy, borrow, and
Drop facts.

### 5.5 Post-MIR Layout and ABI

After MIR has been verified and before LLVM lowering, the layout computation
evaluates every reachable resolved type for the selected target. For a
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
  width, signedness, value domain, valid Boolean encodings, and Copy/Drop
  properties.
- **Target layout:** the selected target's size, alignment, storage type, and
  physical representation for one resolved type identity.
- **ABI classification:** the selected target calling convention's parameter
  and result modes, computed from the target layout and the ABI contract.

ABI classification uses the target layout and the passing rules in [LLVM IR
Design](llvm-ir-design.md), Section 2.

For example, the `bool` definition supplies a one-byte size and alignment and
the valid stored range 0 through 1. A containing struct obtains that field
layout from the resolved `bool` identity, then applies its own padding and
alignment rules. The same rule applies to all integer primitives. For
`string`, the component layout is obtained from [String and Byte Storage]
(string-and-byte-storage.md).

### 5.6 LLVM Lowering

LLVM lowering consumes the layout and ABI results produced after MIR. It maps
the resolved primitive representation to the target LLVM value or storage
type, emits loads, stores, constants, comparisons, and calls using those
results, and uses the already classified parameter and result modes.

LLVM lowering represents the Boolean language value as LLVM `i1` where an SSA
value is required and uses one byte for memory. Stores extend `i1` to `i8`.
A non-0/1 byte is an invalid Boolean representation and has the undefined
behavior specified for invalid raw-pointer or runtime representations. Integer
overflow remains modulo `2^N`; the corresponding LLVM arithmetic has no
overflow assumptions. Signed division and remainder lower through a checked
path: division or remainder by zero invokes `panic()`, and the signed pair
`MIN / -1` produces `MIN` and zero without executing an LLVM `sdiv` or `srem`
whose operands have that pair. Other LLVM flags follow the guarantees of their
Ryo operator rules.
