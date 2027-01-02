# Generic Constants

This document specifies generic constant declarations and compile-time evaluation.

## Declaration and application

A generic constant accepts generic arguments and produces a compile-time
constant value. It is not a function value or a runtime computation.

```ryo
const fib(N: usize) = {
    if N <= 1 {
        return N;
    }
    return fib(N - 1) + fib(N - 2);
};

const result = fib(10);
const size(T): usize = sizeof(T);
```

Both expression and block initializers are supported. A block is a dedicated
compile-time evaluation body, not a new general-purpose expression form.
The declaration ends with `;` in either form.

Declaration syntax is defined in [Syntax](syntax.md#34-generic-constants).

Generic constants may be declared only at module level. Ordinary visibility,
imports, name collisions, and declaration identity apply. Forward references,
self-recursion, and mutual recursion are supported. Generic constant declarations
inside functions, nested blocks, or other generic constant bodies are not
permitted, nor are captures of an enclosing local environment. The rationale is described in
[Compile-time evaluation](compiler-design.md#compile-time-evaluation).

Parameters reuse the existing type, integer, Boolean, and fixed byte-array
value parameter kinds. A byte-array value parameter is constrained by
`[N]u8`; an untyped string argument supplies that array value. The length
parameter `N` must be declared. A slice constraint such as `[]const u8` is not
a generic value parameter kind. Fixed application arguments are supplied in
order. A bare generic constant name is not a value; `fib(10)` instantiates the
constant at compile time.

String literals and concatenations used as generic arguments retain their
exact decoded bytes and infer the byte-array length. Constant array values of
type `[N]u8` are also accepted. This is the same value-parameter rule as for
generic functions and types; it does not turn a slice into a generic constant
value.

Generic constants use parentheses around their parameter list and application
arguments. They may declare one final parameter pack. An unconstrained `...T`
is a compile-time sequence of types. A constrained `...N: C` is a compile-time
sequence of values whose elements satisfy `C`. Either sequence may be empty.
Use compile-time iteration in the constant body or explicitly expand the pack
into another generic constant application:

```ryo
const count(...T): usize = {
    var result: usize = 0;
    ...T |_| { result += 1; }
    return result;
};
const second(...N: usize): usize = {
    var result: usize = 0;
    ...N |item| { result = item; }
    return result;
};
const add(A: usize, B: usize): usize = A + B;
const forward(...N: usize): usize = add(...N);
const text(N: usize, S: [N]u8): [N]u8 = S;

const a = count(i32, bool);
const b = second(10, 20);
const c = forward(10, 20);
const d = text("Alice");
```

Pack arguments are checked before the constant body is evaluated. A type pack
cannot receive values, a value pack cannot receive types, and a value outside
its bound is rejected. A pack name cannot be used as an ordinary type,
constant, or value expression. A type pack can form a tuple type, for example
`const size(...T): usize = sizeof((...T));`. Pack iteration accepts an
optional zero-based constant index as in `...T |index, Item| { ... }`.

Declaration identity determines whether `base(...)` is an ordinary call or a
generic constant application. Generic constant arguments may denote types or
constant values. Function and type generic argument lists still use brackets.
Module-qualified and imported generic constants follow the same rule.

Type arguments must be valid in the application's scope, including nested
referents and generic arguments, even when the constant body does not use the
parameter. An unbound name is an error, not a symbolic generic parameter.

## Constant-expression boundary

Generic constant application is one additional source in the exhaustive
constant-expression list in [Constants](constants.md#constant-expressions).
This permits ordinary constant initializers, generic value arguments, and
array lengths to use its result when its arguments satisfy ordinary constant
expression rules. It does not make arbitrary blocks, ordinary
calls, or variable reads into constant expressions.

```ryo
const count = fib(10);
let value = fib(10);
var bytes: [fib(10)]u8;

func example[N: usize]() {
    const count = fib(N);
    var bytes: [fib(N)]u8;
}
```

An application with unresolved enclosing generic parameters remains symbolic.
It is evaluated when its required arguments become concrete. Type positions
retain all existing kind, representability, and layout requirements.
An application is never algebraically inverted to infer an argument: matching
`[fib(N)]u8` against `[55]u8` does not determine `N`.

Outside a compile-time evaluation body, a runtime variable cannot supply a
generic value argument, even when initialized from a constant.

Compile-time evaluability, constant-expression validity, and eligibility for
use in a type are distinct properties. Evaluation may read frame variables;
constant expressions may not. A type-level constant must additionally satisfy
the kind, representability, and layout requirements of its type position.
Evaluating an initializer does not promote its variable binding to a constant,
and an intervening `const` cannot bypass these requirements.

## Results and arithmetic

An explicit result annotation supplies the return context. Without one, result
inference preserves typed or untyped status and must determine a unique result
type or constant category. Recursive inference is permitted when it has a
determining constraint; the `return N` base case anchors the example's result
to `usize`. Recursive groups without a unique result require annotations.

A declaration has a consistent result contract. It may depend on type
parameters and symbolic constant dimensions, but changing a value parameter
must not arbitrarily switch between incompatible result types or constant
categories. A Boolean-selected integer/string result is not an implicit union
or a supported form of type computation.

Only selected branches contribute body checks, as specified below. Result
inference must not eagerly check discarded branches to discover a signature.
If the consistent result contract cannot be established under that restriction,
an explicit annotation is required. Inferring a signature from whichever use
happens to be checked first is not permitted; acceptance must be independent of
instantiation order. An annotation makes the signature available before any
body execution and is checked against each selected return.

All numeric operations, conversions, contextual typing, and defaulting retain
the rules in [Constants](constants.md) and [Primitive Types](primitive-types.md).
Compile-time execution does not introduce a different arithmetic mode.
Consequently, `fib(10)` above is a typed `usize` constant with value `55`;
addition at larger arguments follows the selected target's `usize` width and
modular arithmetic. All-untyped arithmetic retains its existing exact rules.
The expected type at a use does not change an instance's internal computation.

Results may use the existing scalar, string, and aggregate constant domains.
Aggregate construction and projection are supported. Arbitrary pointer values,
function values, dynamic allocation, and mutable slice backing are not added.

## Specialization and selected branches

After generic arguments become concrete, the compiler checks only the selected
branches of the evaluation body. Ordinary functions use the same selection
rules for [constant conditions and switches](semantic.md#conditional-compilation).
Ordinary functions retain runtime control flow when an expression depends on
runtime values.

All source must be lexically and grammatically valid. Declaration headers and
generic signatures must also be valid. Body name resolution, member lookup,
type checking, operation restrictions, and constant obligations are deferred
where they depend on branch selection. A discarded branch is not semantically
checked and need not name existing members or contain type-correct expressions.

Each reached condition or scrutinee is checked before it is evaluated. Its
value selects the branch whose body is checked and executed. `switch` and
`if case` use enum patterns for enum values; a `switch` may use one `_` case as
a fallback wherever it appears. Explicit matching cases take precedence.
The selected enum variant must be covered. Only the selected arm's
statements are checked. Pattern bindings exist only in their matching branch.

[Type predicates](semantic.md#compile-time-type-predicates) can select a branch
by type identity or structure. Successful structural matches provide scoped
type and constant bindings for the selected computation.

```ryo
const is_integer(T): bool = {
    return T is i8 || T is i16 || T is i32 || T is i64 || T is isize
        || T is u8 || T is u16 || T is u32 || T is u64 || T is usize;
};

const capacity(T): usize = {
    if T is u8 {
        return 128;
    } else if T is u64 {
        return 16;
    }
    return 64;
};

const check = is_integer(i32); // true
const byte_capacity = capacity(u8); // 128
```

Type-pattern `if` conditions are resolved after generic argument substitution.
Their selected body is checked with the successful pattern's captures in scope.
`switch` dispatches on values or enum variants and does not accept type patterns;
use `if T is Pattern` for type-dependent computation.

```ryo
const guarded(N: usize): usize = {
    if N == 0 {
        return 0;
    }
    return 10 / N;
};
```

`guarded(0)` returns without checking or evaluating the subsequent division.
Likewise, `fib(0)` must not instantiate `fib(N - 1)` or `fib(N - 2)`. `return`
terminates the current evaluation; statements after that return on the selected
path do not generate semantic obligations.

Every selected body must produce a value through an explicit `return` or fail
evaluation with [`compile_error`](semantic.md#compile-time-diagnostics).
There is no implicit final-expression return or implicit unit result. Use
`return ();` for the empty tuple. Fallthrough is rejected by checking the
specialized control flow; discarded paths do not need returns.

Uninstantiated bodies are parsed but do not require speculative execution or
semantic validation of every possible specialization. A concrete instance
must satisfy its signature and every requirement of its selected computation.

## Statements and local bindings

The permitted statements are local `var`, `:=`, `let`, `const`, assignment,
compound assignment, nested blocks, `if`/`else`, `if case`, `switch`, `while`,
tuple expansion, `break`, `continue`, `return`, and constant expression statements
(including `compile_error(message)`). Tuple expansion follows the
ordinary tuple semantics in
[Compile-time tuple expansion](semantic.md#compile-time-tuple-expansion).

Tuple type structure can be processed with recursive type patterns such as
`T is (Head, ...Tail)`. Type patterns inspect tuple type structure without
constructing tuple values or emitting runtime operations.
Iteration and recursive generic constant application share the evaluation's
computation and memory budgets.

`while` evaluates its condition before every iteration, including the first.
The condition must evaluate to a Boolean during the current specialization;
it may read initialized frame variables. A false condition skips the body.
Each iteration has a fresh body scope. `break` exits the nearest loop or tuple
expansion, `continue` advances that iteration construct (`while` rechecks its
condition), and `return` exits the generic constant. Condition evaluation is
charged to the shared computation budget even for an empty body or an
unconditional `continue`, so nonterminating loops fail with a resource-limit
diagnostic. Sequential iterations do not increase generic evaluation depth.

`var`, `let`, and `const` retain their ordinary binding semantics. A `let`
frame variable requires an initializer and cannot be reassigned. Variables have
concrete types, ordinary defaulting, and lexical scope. During
compile-time execution its value is held in the evaluation frame. That storage
does not make reads of the variable into ordinary constant expressions.
A variable initializer accepts every supported constant-expression form and
may additionally read frame variables or pass their values to generic constants.
A declaration without an initializer preserves ordinary uninitialized storage
semantics; reading that storage during evaluation is invalid.
Array locals use the same element initialization state. `r[i] = value`
initializes only that element; reading an element before such a write is
undefined behavior and the compile-time evaluator rejects the evaluation.

A partially initialized aggregate may be returned, assigned as a whole, or
passed as an aggregate argument. These operations preserve the initialization
state and do not read the aggregate's fields or elements. A later field or
element projection still requires that component to be initialized.

Local `const` follows the same constant-expression rules as every ordinary
`const`. It may depend on generic value parameters and other constants, and
may participate in type construction subject to the type position's usual
requirements. It cannot snapshot a frame variable or an application whose
arguments depend on frame variables.

```ryo
const calculate(N: usize): usize = {
    const length = next(N);
    var bytes: [length]u8;
    let x = N;
    var y = next(x);
    y += 1;
    return y;
};
```

`const frozen = x;` and `const frozen = next(x);` are invalid when `x` is a
frame variable. Likewise, `[x]u8` and `[next(x)]u8` are invalid types.
Compile-time execution capability does not confer constant-expression
eligibility, and inserting a `const` cannot promote a variable into a
constant-expression source.

Aggregate locals support construction, reading, and whole-value assignment.
In-place assignment to aggregate fields or elements is not permitted. During
constant evaluation, fixed `[N]u8` values may compare with untyped strings by
their bytes. Slices and arrays with other element types do not gain this
operation. Existing string and aggregate constant rules remain authoritative.

## Allowed operations and storage

Execution may use existing constant operations, aggregate constructors and
projections, explicit constant conversions, layout queries, local value
operations, and generic constant applications. Ordinary function and method
calls, effects, external calls, `defer`, access to external mutable state, and
arbitrary pointer operations are prohibited on selected paths. An interface
bound does not by itself make a method executable at compile time.

A generic constant body generates no runtime function or initialization
computation. Its result can still require immediate values, static strings or
aggregate data, and ordinary code that uses or copies that result.

An application is a constant value expression without an addressable object
identity. Direct address-taking of the instance is not supported. To obtain an
address, establish an ordinary typed `const` binding and use its existing
storage rules. Evaluation-cache identity is not storage identity.

## Evaluation service and resource limits

An instance is identified by declaration identity and the complete ordered,
normalized generic arguments. Types use canonical identities; integer and
Boolean arguments are checked and normalized according to parameter bounds.
Successful results are cached within a compilation session and target
configuration. Layout queries and pointer-sized types prevent unconditional
reuse across targets. Persistent cross-build caching is not part of the
language contract.

Instance states distinguish pending evaluation, active evaluation, completion,
and failure. Re-entering the same active instance is a cyclic evaluation
dependency. Recursion with different arguments is allowed. Ordinary constant
and type/layout dependencies must participate in cycle detection where they
interact with these instances.

Compile-time execution has independently configurable recursion depth,
cumulative computation, instance-count, and memory limits. Nested evaluation
shares the budget of its initiating evaluation; a call cannot reset it.
Accounting covers large arithmetic and aggregate/string growth as well as
statement execution and cache growth. Limits are separate from runtime
function monomorphization limits. The default recursion limit is 512 active
generic constant evaluations. Other default limits and configuration spelling
are implementation-defined.

Resource exhaustion is distinct from a proven dependency cycle or an invalid
operation. Diagnostics retain the source operation, concrete arguments, and a
bounded instantiation trace. Evaluation limits must fail gracefully rather
than overflow the host stack or exhaust host memory.

## Compiler contracts

Parsing owns syntax and preserves branches without resolving their semantic
meaning. Name resolution owns declaration identity, visibility, and binding in
the selected specialization. Type checking owns instance validity, result
inference, selected operations, and constant obligations. Specialization may
interleave checking and evaluation to choose branches; evaluation consumes
checked operations and does not independently resolve names or choose types.

Checked facts for one specialization must not overwrite facts for another.
The AST remains immutable. A compilation-owned evaluation service owns frames,
instance results, cycle detection, and budgets, and reuses existing constant
values, arithmetic, conversions, and generic bindings.

Symbolic applications record declaration identity, arguments, and result
information. They survive dependency analysis, substitution, type identity,
and constant obligations until evaluation is possible. Concrete preparation
may request evaluation through the same semantic service. It must not read
source syntax and repair an unchecked application itself.

Substitution must preserve short-circuit control dependence: an application in
a logical right operand stays unevaluated until the left operand selects it.
An evaluation failure retains the semantic service's diagnostic and adds caller
context; consumers must not replace it with a generic obligation failure.

Generic constant applications must not be propagated as unconditional runtime
generic-call edges. A discarded branch contributes neither a callee instance
nor its obligations. HIR lowering consumes checked semantic results; MIR and
LLVM consume concrete values and necessary storage, without implementing a
second language interpreter.
