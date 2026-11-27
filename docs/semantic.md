# Type System Specification

This document specifies Ryo type representation, inference, generic
constraints, compatibility, and type errors. Accepted type syntax is defined
in [Syntax](syntax.md). Numeric ranges and conversions are detailed in
[Primitive Types](primitive-types.md); pointer and slice rules are in
[Pointers and Slices](pointers-and-slices.md); interface satisfaction is in
[Interfaces](interfaces.md); effect bounds are in
[Effect System](effect-system.md).

## Type Representation

### Type identities and constructors

The type system distinguishes primitive types, declared nominal types,
parameterized types, pointers, slices, the unit type, and function types.
Type identity is determined by the declaration and its ordered type
arguments, except where an alias is defined to be equivalent to its target.

The core scalar types are `i8`, `i16`, `i32`, `i64`, `isize`, `u8`, `u16`,
`u32`, `u64`, `usize`, `bool`, and `string`. Integer types are distinct from
one another; `bool` is not an integer type. `Unit` has the source spelling
`()`. `Never` is the type of an expression that cannot complete normally.

A type alias is equivalent to its target after its arguments are substituted.
A newly declared named type is nominally distinct from its underlying type,
even when both have the same representation. Structures and enums are nominal
types; each parameterized instance includes its declaration identity and
ordered arguments. Type declarations must have a finite by-value
representation. A pointer or slice does not embed its referent by value.

`*T` is a pointer type and `[]T` is a slice type. Their element or pointee
types are part of their identities. They are different constructors: no
substitution of `T` can make a pointer type equivalent to a slice type.
`nil` has no standalone pointer type and requires a pointer type from context.

A function type consists of its parameter types, variadic status, result type,
and exposed effect bound. A callable can be used where a function type is
expected only when its parameter and result types agree and its effect bound
is no wider than the destination bound. Function values do not capture a
handler. See [External Functions](external-functions.md) for native callback
and ABI rules.

Interfaces are compile-time method-set constraints, not runtime value types.
Effects are nominal operation sets and are not ordinary value types; their
generic arguments and bounds follow [Effect System](effect-system.md).
`Self` is bound only in interface method declarations and named-type method
declarations as specified in [Interfaces](interfaces.md).

### Values and storage

Values stored in variables, fields, and enum payloads have their declared
type. Initialization, assignment, argument passing, return, and pattern
binding copy the value; copying a structure copies its fields and copying an
enum copies its active variant and payload. The source remains usable after
the copy. Pointer and slice values follow their separate validity and lifetime
rules. The language does not implicitly allocate or release heap storage.

## Type Inference

Inference is local to an expression and its enclosing statement. Operand
types, declarations, expected result types, function parameters, and explicit
type arguments contribute information together; source evaluation order does
not select a type. The result must be determined before the expression is
accepted. An expected type is required for expressions such as `nil` and
payloadless generic enum variants when their type cannot be inferred from
other expressions.

A generic enum variant constructor may omit the enum's type arguments when
the enclosing expression supplies an expected instance of that same enum.
The expected instance determines all enum type arguments before the variant
payload is checked. For example, a `return result.Result.Err(error);` inside a
function returning `result.Result[[]T, AllocationError]` infers the enum
arguments as `[[]T, AllocationError]`. If no matching expected enum type is
available, the constructor must provide enough explicit type arguments; the
payload alone does not currently infer missing enum arguments.

Integer literals can take an integer type supplied by context, provided the
literal is representable in that type. When context does not select an
integer type, the literal defaults to `isize`. Full range and conversion rules
are specified in [Primitive Types](primitive-types.md).

An untyped integer literal is not defaulted while a local expression is still
collecting type information. Its exact mathematical value is retained while
the compiler gathers operand requirements, parameter types, expected result
types, and generic constraints. Defaulting to `isize` is performed only after
those constraints have been generated and solved for the enclosing expression.

Context supplied through a generic call is treated in the same way as any
other type context. A literal argument may constrain an inference variable,
and a relation involving that variable may select the concrete integer type.
For example, if a call relates an expected literal to an `i32` actual value by
the ordinary equality rule, the literal is assigned type `i32` when its value
is representable. This rule is not specific to an assertion function. If
constraints select conflicting concrete integer types, the call is rejected;
the compiler does not search for an implicit common integer type. If no
constraint selects a type, the literal defaults to `isize` and is then checked
for representability.

An untyped literal can participate in inference for a call, but it cannot make
a rigid type parameter concrete inside a generic declaration. Rigid
parameters are resolved only by a concrete instantiation and its propagated
constraints.

### Inference variables

An inference variable denotes a type not yet determined by the source
context. It may be assigned a type while solving the equations for the
enclosing expression. Variables are distinct from declared generic type
parameters: a variable is a temporary unknown to solve, while a generic
parameter is a named symbolic type with an identity and a scope.

An inference variable is determined by all available equations, including
expected types and the parameter/result types of a call. A generic argument
that remains undetermined after those equations are considered is an error;
the program may provide that argument explicitly.

### Generic argument inference

For a generic call without an explicit type argument list, each declared type
parameter starts as a distinct inference variable. The call's argument types
constrain the substituted parameter types, and an expected result type
constrains the substituted result type. These equations are solved together;
the order in which arguments are written does not choose a solution. If two
generic parameters are constrained by the same concrete argument type, both
may resolve to that type. Conflicting equations are a type error, and every
parameter must be determined before the call is accepted. An explicit type
argument list fixes the complete ordered list and is checked against the same
parameter, result, and interface requirements.

An untyped integer literal argument does not immediately bind its parameter's
type variable to `isize`. It contributes a contextual-integer requirement: its
type must be an integer type that can represent its exact value. The call's
other arguments, expected result, and propagated generic constraints may
determine that type. If they determine one concrete integer type, the literal
is assigned that type; if they determine conflicting types, the call fails.
Only after this information has been solved does a still-unconstrained literal
default to `isize`. A type parameter left undetermined after literal
defaulting and all other inference equations remains an inference error.

### Unification

Unification solves equations between inferred types. It may bind an inference
variable to a type or to another inference variable, subject to the occurs
check. If both sides have the same type constructor, their corresponding
arguments are unified recursively. Aliases are normalized before identity is
compared. Two incompatible known constructors or nominal identities conflict.

`Never` has no normally produced value and can satisfy a required expression
type without imposing an equality on that type. This does not make `Never` a
general-purpose subtype or a value that can be stored and used normally.

Unification does not choose an arbitrary type to satisfy an interface or
operation rule. If the source context does not determine a required argument,
the argument remains an inference error.

## Generic Parameters

Generic parameters name types that are supplied by a generic use. A generic
function call records every argument in declaration order, including
parameters that do not occur in its ordinary parameter or result types. An
explicit type argument fixes its parameter; otherwise, the call's arguments
and expected result contribute equations. Every supplied or inferred argument
must satisfy the parameter's declared interface constraint.

Each function type parameter must be used in its declaration or body. An
occurrence in the owner, receiver, parameter or result types, a generic
constraint, an effect bound, or a body type expression counts as use. A
parameter with its own declared interface constraint also counts as used.
Declaring a parameter with no such use is a type error reported by name at the
parameter declaration; for example, `D` produces `unused type parameter 'D'`.
A parameter used only in the body may still require an explicit type argument
when no call input or expected result determines it.

### Rigid type variables

Within a generic declaration, each declared type parameter is rigid. It cannot
be bound by unification. Distinct parameters such as `T` and `E` are not
assumed equal merely because a later caller might choose the same type for
both. Rigidity does not prevent them from denoting the same type: a concrete
substitution may map both to equivalent types and thereby satisfy an equality
constraint.

For example, a body using `a + b` where `a: T` and `b: E` requires `T` and `E`
to resolve to the same supported integer type under the current arithmetic
rules. The declaration can be used with equal concrete arguments. A call that
substitutes different integer types does not satisfy that requirement.

### Declared generic constraints

A type parameter may declare an interface constraint such as `T: Reader` or
`T: Comparable[E]`. The concrete type argument must satisfy the complete
substituted interface method set, including parameter and result types and
embedded interfaces. Interface argument inference uses those signatures; a
method name by itself does not determine a type argument. See
[Interfaces](interfaces.md#generic-constraints-and-satisfaction).

## Constraint System

Generic body operations and generic calls may require facts that involve
rigid type parameters. Such a fact is a type constraint. Constraints are
conjunctive requirements, not proofs that the relation is already true.
Keeping a constraint means it must still be propagated and checked; it may
never be discarded just because one of its types is symbolic.

### Constraint generation

A constraint is generated when a typing rule requires a relation that cannot
be decided from the currently known concrete types, but can be decided after
substituting the rigid parameters. The current inferred constraint forms are:

| Constraint | Generation rule | It holds when |
| --- | --- | --- |
| `Equal(A, B)` | A typing rule requires two types to agree and at least one is a rigid type parameter. This includes same-type operands and generic call-argument relations. | After alias normalization and substitution, `A` and `B` are equivalent; `Never` may satisfy a required expression type because it has no normal value. |
| `Integer(T)` | An arithmetic, bitwise, shift, ordering, unary integer, or contextual integer rule requires an integer type that is still represented by a rigid parameter. | `T` resolves to a supported integer scalar type. `bool` does not satisfy it. |
| `Pointer(T)` | A pointer-only context, including a context that gives `nil` its expected type, requires a pointer type that is still represented by a rigid parameter. | `T` resolves to a pointer type. |
| `EqualityComparable(T)` | `==` or `!=` requires an equality-capable type that is still represented by a rigid parameter. | The ordinary equality rule accepts the resolved type. Slices do not currently satisfy this constraint. |

When a relation is already decidable, it is checked immediately instead of
being recorded as a generic constraint. A known constructor mismatch is also
an immediate error. For example, `*T` cannot equal `[]E` under any substitution,
so it is rejected even though `T` and `E` are still generic.

An untyped integer constant does not add a separate persistent constraint
form. Within an expression, its integer requirement is solved together with
the expression's equations. If solving determines a concrete integer type,
the constant is checked for representability in that type. If its type remains
a rigid parameter in a generic body, the ordinary `Integer(T)` constraint is
recorded and propagated; each concrete instance must satisfy that constraint
and the constant's representability check. If no context determines a type,
the constant defaults to `isize` before the expression is accepted.

### Constraint propagation

Every constraint belongs to the generic body or call whose typing rule
generated it and retains the source location of that rule. A generic call
must meet both its signature requirements and the requirements generated by
its body after applying the call's type arguments.

If a call occurs inside another generic body and its argument types still
contain that body's parameters, the resulting relation remains a requirement
of the generic computation. Nested generic calls apply substitution
repeatedly; each step preserves the constraint and its origin. A constraint
is propagated until its types are concrete or until the enclosing generic
body is itself instantiated. Constraints are never turned into equality
assumptions merely because two type parameters happen to occur in the same
call.

For a generic call `f[A, B](x, y)`, for example, if `f` requires `A = B` and
the caller supplies its own rigid parameters `X` and `Y`, the instantiated
callee requirement remains attached to that call with `X` and `Y` substituted
for `A` and `B`. It is unresolved while those caller parameters remain rigid.
A later substitution may satisfy it by mapping both to `i32`, or fail it by
mapping them to `i32` and `i64`. The requirement may not be dropped merely
because its operands are symbolic.

### Constraint solving

Constraint solving determines whether each requirement holds under the
available substitutions and declared interface bounds. A constraint whose
types still contain rigid parameters remains unresolved and continues to be
propagated. It is not treated as satisfied. A concrete constraint that
contradicts the type rules fails. Inference variables are solved by unification
before they are treated as unresolved generic parameters; unresolved required
inference variables are errors rather than generic constraints.

The compiler may perform this solving at different points. The language
meaning does not depend on whether a constraint is checked while analyzing a
template, a call, or a concrete instance: every program must receive the same
accept/reject result, and an implementation may not emit code for a concrete
instance while one of its required constraints remains unresolved.

### Constraint validation

A generic declaration is valid as a template when its body is well-typed under
its inferred and declared constraints and its constraint set is well-formed.
The set need not be proven satisfiable if the template is never instantiated;
an unsatisfiable set simply has no valid concrete use.

Every reachable concrete instance must satisfy all constraints after complete
substitution. A failed constraint rejects that instance and is reported at
the source operation or call that generated it. A supposedly concrete
instance that still contains an unbound type parameter is invalid. Code
generation may consume only instances for which validation has discharged all
constraints.

## Type Checking

Type checking applies the representation, inference, unification, generic
constraint, and declared interface rules to each source construct. It produces
fully determined expression, argument, and result types; it does not defer an
unknown inference variable to later compilation stages.

### Type compatibility

Types must be equivalent after alias normalization unless an explicit rule
states otherwise. There are no general implicit conversions between distinct
integer types, newtypes, pointers, slices, function parameters, or function
results. Explicit conversions follow [Primitive Types](primitive-types.md)
and [Pointers and Slices](pointers-and-slices.md). Integer literals and
`Never` follow their specific contextual rules above.

For ordinary calls, each argument must be compatible with the corresponding
parameter after generic substitution. The result has the substituted result
type. Methods use the same signature rules; the value-form method call may
supply its base as the first argument and take its address only when the
method's first parameter and the base permit it. Full method lookup and
satisfaction rules are defined in [Interfaces](interfaces.md).

Equality operators require compatible operand types under the current same-
type rule. `==` and `!=` also require an equality-capable type; slices are
rejected. String equality compares byte sequences as specified in
[String and Byte Storage](string-and-byte-storage.md). Ordering operators
require equal integer operand types. Arithmetic
and bitwise operators require equal integer operand types. Shift operands
must both be integers; the result has the left operand's type. Logical
operators require `bool` operands and produce `bool`. Unary integer operators
require an integer; unary `!` requires `bool`. Detailed integer-domain,
overflow, and conversion behavior is specified in
[Primitive Types](primitive-types.md).

Conditions require `bool`. Assignment, initialization, returns, structure
fields, enum payloads, pattern bindings, handler results, and resumed values
must satisfy their corresponding declared or inferred type. A function value
must satisfy its destination parameter and result types, and its exposed
effect bound must be no wider than the destination bound. Type and interface
errors are diagnosed during type checking or when a concrete generic
constraint is validated.

A local may be declared without an initializer using `var name Type`. This
establishes its type and storage but does not initialize its value. Assignment
to the local initializes it. For a structure local, assigning a field
initializes that field independently; sibling fields remain uninitialized.
Reading an uninitialized local or subobject has undefined behavior. A whole
value read, including copying, argument passing, or returning a structure,
requires the value being read to be initialized. Initialization behavior and
`-check-unsafe` guarantees are specified in
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).

### Type errors

A type error occurs when known types conflict, a required type cannot be
inferred, an argument violates a declared interface constraint, an operator
or construct's requirements are not met, or a concrete generic instance fails
one of its propagated constraints. A known conflict is reported at the source
construct that introduced it. A generic constraint failure is reported at
the originating constraint's source location, not at an arbitrary use of the
type parameter.

Compilation must stop before code generation if type checking or concrete
constraint validation fails. A later phase may substitute checked type
arguments and verify the resulting instance; it may not invent missing source
types, reinterpret source syntax to repair a typing decision, or erase a
failed constraint.

## Related specifications

Evaluation order and observable effects are defined by
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md),
[Pointers and Slices](pointers-and-slices.md), and
[Effect System](effect-system.md). Module visibility is specified in
[Modules](modules.md); test-entry and assertion behavior is specified in
[Testing](testing.md).
