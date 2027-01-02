# Ryo Equality Protocol

This specification defines `==`, `!=`, and their integration with the standard
`std/ops.Eq` interface.

## Protocol identity and instances

`std/ops` declares the following interface:

```ryo
pub type Eq[Rhs] interface {
    pub eq(self, other: Rhs) bool;
}
```

The implementing type is `Self`; `Rhs` independently specifies the right
operand type. Both are value parameters, and the omitted `uses` clause has the
empty upper bound under ordinary interface rules. An instance `Eq[R] for L`
therefore defines comparison of a left value of type `L` with a right value of
type `R`. Implementations must match the substituted signature and obey its
bound; pointer receivers do not match.

The compiler recognizes the resolved declaration identity of `std/ops.Eq`,
not the spelling `Eq` or `eq`. Import renaming and aliases preserve that
identity. A different interface with the same spelling or signature does not
provide operator behavior. Ordinary module imports and instance visibility
rules apply; an operator does not implicitly import arbitrary modules.

A user-defined nominal type supports equality only through a visible, explicit
instance of this interface. This includes structures, enums, empty structures,
and newtypes with scalar or aggregate fields.
Comparable fields or variant payloads do not establish
an instance. Type aliases retain their target's identity and equality behavior.
There is no automatic instance derivation or structural-comparison fallback
for user-defined nominal types. An empty `instance Eq[R] for T {}` is invalid
because it does not implement `eq`.

```ryo
import { Eq } from "std/ops";

type Point struct { x: i32, y: i32 }

instance Eq[Point] for Point {
    func eq(self: Self, other: Point) bool {
        return self.x == other.x && self.y == other.y;
    }
}

func same(left: Point, right: Point) bool {
    return left == right;
}
```

Normal instance authorization, uniqueness, generic matching, and method
visibility rules are defined in [Interfaces](interfaces.md). A type-owned
method named `eq` does not provide the protocol. Ordinary method-lookup
ambiguity involving an unrelated `eq` does not change operator selection:
the operator selects the standard interface owner explicitly.

## Operand types and selection

Untyped constants follow [Constants](constants.md) before runtime comparison
selection. Existing built-in numeric and pointer comparisons first use their
ordinary common-type rules. Otherwise, an ordered pair `(L, R)` requires an
applicable `Eq[R]` instance for the left operand type `L`. The two operand
types need not be equivalent. This protocol adds no implicit conversions.

A `nil` operand receives the pointer or slice type of the other operand under
[Pointers and Slices](pointers-and-slices.md). A slice compared with `nil`
therefore uses the same homogeneous `Eq` instance as two slice values, including
the element `Eq` requirement. There is no separate nil-comparison operation.
For a supported slice type, `s == nil` and `nil == s` are true exactly when
`s.len == 0`; `!=` is their negation. A non-null data pointer does not prevent
an empty slice from comparing equal to `nil`, and a null data pointer does not
make a nonempty slice of zero-sized elements compare equal to `nil`.
Neither case reads elements. Binding `nil` to a slice variable preserves the
same comparison behavior and type requirements.

Operand order is part of instance selection: `left == right` looks up
`Eq[R] for L`. The compiler never retries by exchanging operands. A program
that also needs `right == left` must provide an applicable `Eq[L] for R`
instance; the forward instance does not establish the reverse instance.

After operand typing, equality uses these rules:

| Operand types | Equality behavior |
| --- | --- |
| Built-in numeric pair with a common numeric type | Primitive comparison after common-type conversion. |
| `bool`, `bool` | Primitive Boolean comparison. |
| Pointer pair with a common pointer type | Address comparison, independently of pointee equality support. |
| Unit, Unit | Equal. |
| Other value pair `L`, `R` | A call to `Eq[R](L).eq`. Missing instance evidence is a compile-time error. |
| Function values | Equality is not defined. |

Primitive comparison is intrinsic; providing a standard primitive `Eq`
instance does not override its operator or make its implementation recursively
call itself. A pair of intrinsic operand types that fails the built-in
comparison rules is rejected rather than falling back to instance lookup.

The `std/ops` instance `instance[...T: Eq[T]] Eq[Self] for (...T)` compares
two tuples of the same type in ascending index order. Each component must
satisfy its own `Eq` bound, including components after the first mismatch.
At run time comparison stops at the first unequal pair. The empty tuple
satisfies the bound with no component comparisons.

`std/ops` defines homogeneous instances for `[N]T`, `[]T`, and `[]const T`,
each requiring `T: Eq[T]`, including when the length is zero.
Both operands are evaluated before comparison. Slices of different lengths
compare unequal without reading elements. Otherwise corresponding elements
are compared in ascending index order, stopping at the first unequal pair.
Empty arrays and empty slices compare equal. Slice addresses and array padding
do not participate. Every array element must be initialized under ordinary
array value rules; slice elements read by the comparison must be valid and
initialized under ordinary slice access rules. No ordering operators are added.

These comparisons are library implementations, not compiler-generated
structural comparisons. Nested arrays and slices use the corresponding
library instances recursively. Element instances are never automatically derived.

For every supported ordered operand pair, `!=` is the Boolean negation of the
same equality operation. It has no separate overload. For an instance-backed
pair `L, R`, `a != b` calls `Eq[R](L).eq` once and negates its result; it
does not call `==` twice or reverse the arguments. These rules do not introduce
overloads for ordering or other operators.

## Evaluation and value semantics

For instance-backed equality, operands are evaluated once, left to right, and
passed as ordinary value arguments. Conceptually, after built-in contextual
operand typing, `a == b` executes:

```text
left = evaluate a as a value
right = evaluate b as a value
result = call the selected Eq[R](L).eq(left, right)
```

If either evaluation does not complete normally, subsequent evaluation and
the comparison call do not occur. Operand expressions may perform effects
under ordinary rules; the selected `eq` itself exposes an empty effect bound.
The result is `bool`. No source-level addressability is required, so calls
such as `make_point() == other_point()` are valid.

Arguments follow ordinary function value-passing rules; the protocol adds no
special receiver adaptation or argument-passing semantics.

The empty algebraic effect bound is not a purity guarantee. The compiler must
not assume that a custom `eq` is reflexive, symmetric, transitive, or free of
observable behavior merely because it implements `Eq`. In particular, it
cannot replace `x == x` with `true`, reorder the arguments, or omit or duplicate
a comparison without independently proving the transformation valid. Primitive
floating-point comparisons retain their IEEE NaN behavior.

## Generic requirements

`L: Eq[R]` requires explicit standard-interface instance evidence and permits
`==` and `!=` for a left value of type `L` and a right value of type `R`.
The homogeneous constraint `T: Eq[T]` is the common case. Generic instances
resolve such calls statically through ordinary interface specialization; the
protocol introduces no runtime dictionary or method table.

```ryo
import { Eq } from "std/ops";

func equal[T: Eq[T]](left: T, right: T) bool {
    return left == right;
}

func equal_pair[L: Eq[R], R](left: L, right: R) bool {
    return left == right;
}
```

Unknown operand types may be inferred from a unique applicable instance under
ordinary interface matching rules. No homogeneous type is assumed merely
because the expression uses `==` or `!=`.

An inferred `EqualityComparable(L, R)` requirement follows the ordered
operand-selection rules above after substitution. For a nominal left type,
it requires explicit `Eq[R] for L` evidence; it never grants structural
equality. `L: Eq[R]`
discharges that requirement symbolically. Built-in operator support alone
does not synthesize interface evidence: an explicit `T: Eq[T]` bound still
needs an instance. The standard library provides primitive instances listed in
[Standard Library](standard-library.md#stdops). Arrays and slices obtain
homogeneous interface evidence from their library instances.
Pointer and Unit operators remain intrinsic. Pointer instances and the
empty expansion of the tuple instance supply their `Eq` evidence.

The protocol does not make user-defined function calls compile-time constant
expressions. Constant folding may optimize a comparison while preserving its
semantics, but cannot change its source-level classification.
