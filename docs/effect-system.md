# Ryo Effect System

This specification defines algebraic operations declared by effects,
handlers, continuations, and effect contracts. A handler has lexical extent.
Each handler invocation may resume its suspended continuation at most once.
It may instead return a result without resuming, abandoning the suspended
computation. A continuation cannot be reused or escape its handler invocation.
Effect handling requires neither garbage collection nor a runtime effect
registry. Suspension, resumption, and abandonment do not themselves allocate
or release user-owned storage.

Error handling uses these ordinary effect and handler rules. Implementation
coverage is recorded in
[Implementation Status](implementation-status.md#effect-abandonment).

## Diagnostic provenance

An effect invocation may carry compiler diagnostic metadata independently of
its source-level parameters and result. This metadata changes neither effect
identity nor handler matching. The current consumer is the test runner's
Failure report; ordinary builds omit the diagnostic channel.

In test builds, source locations are constants resolved at compile time. Each
internal call receives an implicit origin derived from its call expression.
When that function calls another internal function or performs an effect, the
origin is forwarded automatically. A function entered at a test boundary starts
a fresh origin for its own calls. This metadata is absent from source-level
signatures, `uses` contracts, and ordinary builds.

Handlers receive the location metadata of the operation they are handling.
Forwarding preserves that origin, and continuations preserve their suspended
computation's provenance. Resuming one does not replace it with the handler's
latest operation location. There is no runtime source-stack tracking or
debug-symbol lookup. See [Testing](testing.md) for the test report format.

## Declarations and calls

An effect declares operations using method specifications. An operation call
suspends the current computation and transfers control to the active handler
for that effect instantiation.

```ryo
type State[T] effect {
    get() T;
    put(value T);
}

func read() i32 uses [State[i32]] {
    return State[i32].get();
}
```

Effect generic arguments follow the ordinary generic-parameter rules. An
effect may declare type parameters and integer or Boolean constant parameters;
its ordered arguments, including normalized constant values, are part of the
effect instantiation identity. `State[i32]` and `State[[]const u8]` are distinct
effect instantiations, and `Flags[true]` and `Flags[false]` are distinct as
well. An operation call checks the declared argument and result types after
all effect and operation arguments have been substituted. Constant arguments
used in an operation signature are checked as constant expressions and may be
inferred from matching signature types such as `[N]T`. An effect name is not a
value type or an ordinary interface constraint. An effect has at least one
operation, and operation names within it are unique.

Omitting an operation's result type means `()`. An operation may instead
declare `noreturn`; its call has type `Never`, so its suspended computation
cannot return normally to the call site. An enclosing `with` expression may
still complete when a `control` implementation abandons that continuation and
returns the handling result. Such a handler cannot use `resume`. A `func`
implementation must itself have a `noreturn` result and must not complete
normally. An operation that declares an ordinary result remains resumable
according to that result type; a handler choosing not to resume does not change
the operation's call type.

Effect identity is nominal. Each effect declaration introduces a distinct
effect identity, and each concrete ordered generic-argument sequence produces
a distinct instantiation of that identity. Two effects with identical operation
signatures are still different effects: a `uses` bound for one does not admit
the other, and an operation selected from one is not an operation of the
other. Effects have no implicit structural equivalence or subtyping relation.

An operation may declare its own type or integer/Boolean constant parameters,
independently of the parameters of its enclosing effect. The operation generic
arguments are written after the operation name at the call site, as in
`E.op[T, 3](value)`. They use the same substitution, constant-expression,
constraint checking, inference, and monomorphization rules as generic
functions and methods. The operation's concrete arguments are part of its
statically resolved signature and are available to its handler. Operation
implementations obey the generic matching rules below.

## Effect implementations

An `effect E for T { ... }` declaration provides the operations of `E` with
`T` as the implementation owner. `E` must resolve to an effect instantiation
and `T` to a named value type. Aliases use the canonical target; pointer types
are not implementation targets. The declaration introduces an implementation
identity, while `T` supplies the ordinary value representation and state:

```ryo
type Ask effect {
    value() i64;
}

type Answer struct {
    number i64,
}

effect Ask for Answer {
    func value(self Answer) i64 {
        return self.number;
    }
}

func read() i64 uses [Ask] {
    return Ask.value();
}

func main() {
    provider := Answer{number: 42};
    result := read() with provider;
    print(result);
}
```

Handler values use ordinary construction, assignment, parameter, result, and
lifetime rules. A stateless implementation may use an empty structure. Creating
or copying a value of `T` does not install a handler or capture a continuation;
`with` creates handler bindings for the duration of its body.

An implementation contains exactly one definition for each operation of `E`,
using either `func` or `control`. Both forms may occur in the same block.
Missing, extra, or duplicate operation definitions are compile-time errors.
The first explicit parameter of each definition declares its receiver as `T`,
`*T`, or `*const T`. Its name is arbitrary; `self` is an ordinary parameter
name. The remaining parameters match the effect operation's parameters. `Self` denotes
`T` in implementation signatures and bodies. Receiver passing follows the
member's explicit parameter, independently of the implementation owner. Both
`func` and `control` members may use any receiver form, including different
forms within one implementation.

The implementation owner is the pair `(effect instantiation, target type)`,
including all canonical generic arguments. Distinct owners may use the same
operation names. Implementation functions and control bodies are scoped to
this owner, separately from Type-owned and Interface-instance methods. An
ordinary function name within that scope denotes the function and obeys normal
lexical shadowing; `E.op(...)` denotes an effect invocation. Implementation
members do not enter the target type's ordinary method lookup. A `control`
definition is callable only through effect dispatch and is not a function value.

Generic target bindings, module authorization, alias identity, and overlap
checks follow the corresponding rules for
[interface instances](interfaces.md#2-method-owners-and-interface-instances),
with the effect definition module taking the role of the interface definition
module. Thus either the effect definition module or the target type definition
module may declare an implementation. Two implementations whose owner pairs
can coincide are a compile-time error. A generic target such as `Cell[T]`
binds its parameters throughout the header and bodies, allowing
`effect State[T] for Cell[T] { ... }`. Implementations of two distinct effects
remain distinct even when their operation signatures are identical.

Each operation implementation repeats the operation's generic parameters by
position and kind. Integer constant parameters have the same declared integer
type; implementation constraints must be implied by the operation constraints.
After substitution, the parameters following the receiver and their variadic
status match exactly. A `func` result type also matches the operation result
exactly. A `control` definition uses the operation result as the input type of
`resume`; its own result is determined at the enclosing `with` use. Both forms
may declare `uses`. A body-bearing implementation may omit it to infer its
effect bound; an explicit clause supplies its complete upper bound.

### Function syntax as handler shorthand

An effect implementation's `func` member is syntactic sugar for a `control`
handler that calls the function body and resumes with its result. For
`effect E for T { func op(self T, x X) Y uses B { Body } }`, the normalized
semantics are:

```ryo
func op$body(self T, x X) Y uses B { Body }

control op(self T, x X) uses B {
    return resume(op$body(self, x));
}
```

Here `B` is the member's exposed bound: an explicit `uses` bound, or the
inferred effects of `op$body` when `uses` is omitted. The generated call and
`resume` form one handler dispatch operation; ordinary calls to other
functions retain their normal call semantics.

Given an evaluated receiver `t`, argument `x`, and suspended continuation `K`
at handling boundary `H`, dispatch proceeds as follows:

```text
Dispatch(E.op, t, x, K, H):
    execute under the selected implementation's masked handler environment
    y = Call(F, t, x)          // ordinary function-return boundary, result Y
    r = Resume(K, y)           // consume K, restore its saved environment, result R
    CompleteHandler(H, r)      // complete this invocation with the resumed result
```

`K`, `H`, and these operations are semantic notation, not source values or
callable APIs. Generic arguments are substituted before this expansion.
Operation arguments are evaluated once before dispatch, and the receiver is
supplied according to the implementation's ordinary value-passing rules.
For a unit operation result, the call completes with `()` and the next step
is the equivalent of `resume()`.

The function body returns its operation result through its own function
boundary. The normalized control then passes that result to `resume` and
returns the resumed value through the handler boundary. Each step runs only
after the preceding step completes normally:

- `return y` in `F`, including an early return, exits only `F`. The dispatch
  then resumes `K` with `y`; it does not complete `H` directly.
- Panic in `F` terminates execution before automatic resumption. Panic after
  entry into `K` terminates execution with the resumption right already
  consumed. Neither path completes the remaining dispatch steps.
- Calling `E.op` from `F` forwards to an outer active binding because the
  current binding is masked. That call creates a separate operation invocation
  and continuation. If the outer handler resumes, execution continues inside
  `F`; automatic resumption of the original `K` occurs only after `F` returns.
  If the outer handler abandons the boundary containing this dispatch, it skips
  the rest of `F` and the automatic Resume of `K`.
- A nonlocal transfer during resumed execution keeps its checked target.
  If it exits the handling boundary, Resume supplies no normal `r` and
  `CompleteHandler` is skipped. A later handler invocation that completes the
  resumed computation normally can instead supply `r`, under the ordinary
  [handler execution](#handler-execution) rules.

Thus `Y` is the function and operation result, while `R` is the result of the
handled computation. The function body retains its own return boundary even
when the implementation inlines the call.

This dispatch adaptation is semantic shorthand. It requires neither a source
closure nor a runtime closure allocation.
Compiler phase ownership is specified in
[Compiler Design](compiler-design.md#effects-and-handlers).

### Control implementations

A `control` definition explicitly controls the suspended continuation. It has
ordinary explicit parameters and may declare operation generic parameters;
its result type is determined by the `with` expression. It accepts the same
`uses` bound as the `func` shorthand. The compiler passes its escaping-effect
set to the shared bound checker in each selected handling context. The checker
validates an explicit bound or exposes the actual set when omitted, then
propagates that set with the current binding inactive. Sibling and outer
bindings can satisfy the bound; an unmatched effect contributes to the
enclosing function's bound.

A control body may resume at most once or complete without resuming. The
declaration kind fixes this behavior; the presence or absence of a `resume`
expression does not change the implementation kind. Return, final-expression,
and unit-fallthrough rules and an example are specified under
[Handler execution](#handler-execution).
The accepted grammar is defined in [Syntax](syntax.md#33-functions-and-methods).

### Handler selection

A handler group contains at least one value expression. Entries are evaluated
once, left to right, under the outer handler environment; all entries become
active together before the body runs. Each evaluated value remains available
throughout the handler expression.

For an operation of effect instantiation `E`, an entry of static type `T`,
`*T`, or `*const T` selects a visible explicit `effect E for T` implementation.
Matching uses canonical effect and owner identities, including generic arguments. Each
member's explicit receiver must accept the entry under ordinary method
receiver rules:

- A `T` receiver captures a value of type `T` at installation.
- A `*T` receiver captures an explicitly supplied `*T`, or takes the address
  of an addressable writable entry of type `T`. The captured pointer accesses
  the original storage, including across repeated calls and installations.
- A `*const T` receiver captures a `*T` or `*const T`, or takes the address of
  an addressable entry of type `T`, including a read-only location. Ordinary
  read-only access rules apply; a `*const T` entry cannot supply a `*T` receiver.
- A temporary value requires an explicit address expression for a pointer
  receiver. A pointer entry does not implicitly convert to a value receiver.

Receiver captures for each entry are completed before evaluating the next
entry. An entry used by both value and pointer receivers captures
both its value and its address; later mutations affect pointer receivers while
value receivers retain the installation snapshot. Captured pointers obey the
ordinary pointer lifetime rules.

Matching operation names or signatures alone establishes no implementation.
If two entries in one group provide `E`, compilation fails. If none provide
`E`, resolution continues at the next enclosing handler group. One target type
may provide several effects through separate explicit implementation blocks.
Implementation visibility is defined in [Modules](modules.md#visibility).

Operations executed while evaluating an entry use the outer environment. The
normal result of a handled block is its final expression, or `()` when it
falls through without a final expression. A path that exits before the end
supplies no normal block result.

## Handler execution

`body with { a, b }` installs the handler values `a` and `b` while
`body` runs. Entry order affects evaluation, but not handler precedence.
The nearest matching handler for an effect instantiation receives its operations.
A handler for another instantiation does not intercept them. The handler
expression has one result type, called `R` below. The normal result of `body`
and every normally completing selected handler must have that type. Type
checking solves these constraints together with the expected type at the
`with` site; `R` is not written in a `control` definition. A body with no
normal completion contributes no result constraint, but a handler can still
produce an `R`. If neither the body nor its handlers can complete normally,
the expression has no normal result. An undetermined result type is an
inference error, not evidence of non-completion. There is no implicit wrapping
or conversion between body and handler results. The result type in the effect
declaration and the result type of a handler therefore have different roles:

```ryo
type Ask effect {
    value() i64;
}

type Answer struct {}

effect Ask for Answer {
    control value(self Answer) {
        x := resume(41); // 41 is the i64 result supplied to Ask.value
        return x + 1;    // x has the enclosing with expression's result type R
    }
}
```

Here `i64` is the operation result type. `resume(41)` has type `R`, the result
type of the surrounding `with` expression. The handler can be used only at a
`with` site where its control body type-checks for that `R`. A `func`
implementation instead declares the operation result and passes it to its
automatic resumption adapter.

When `E.op(arguments)` executes, its arguments are evaluated before the call
suspends. The selected handler receives their values. `resume(value)` supplies
the result of `op` and continues the suspended computation; when resuming an
operation with result type `()`, the form is `resume()`. When that computation
finishes, `resume` itself evaluates to the handler expression's result. The
handler may then compute the final result.

`resume` has type `operation result -> R` within a control body. That body may
resume its associated continuation once or complete without resuming it.
A normal `return` returns an `R` and exits the handler; it never implicitly
resumes. Returning before resumption abandons that invocation's suspended
computation and supplies the result at its handling boundary. Returning after
resumption supplies the handler's final result after the resumed computation
has completed. Thus `return resume(x)` explicitly resumes and returns the
resulting `R`. A handler may also store the result of `resume(x)`, perform
additional work, and return an `R` afterward. Completing through a final
expression or unit fallthrough follows the same rules as an explicit return;
unit fallthrough is valid only when `R` is `()`.
The compiler checks a control body for each concrete `R` at its `with`
use; an incompatible body makes that use a compile-time error.

`resume` is available only inside a `control` body. It is not a
value and cannot be stored, returned, passed to another function, or captured.
The compiler must prove that no reachable path can execute a second `resume`
for the same invocation, including paths that later panic or otherwise exit.
Zero and one resumption are both valid at a normal exit.
If the compiler cannot prove the rule, it rejects the handler;
the analysis may conservatively reject a handler that would satisfy the rule
at runtime. Each nested handler invocation has an independent count. A path
that calls `panic()` or does not complete normally need not resume.
The CFG dataflow algorithm, including branch joins, loops, operand evaluation,
and invocation identities, is defined in
[Resume Analysis](compiler-design.md#resume-analysis).

The handling boundary belongs to the dynamic invocation of the selected
`with`, not to the function that performed the operation. Abandonment skips
the suspended remainder up to that boundary, including intervening function
computations. It does not return an operation result or implicitly return
from the function containing the operation. Effects already performed remain
observable; abandonment does not roll back state.

Resumption consumes the invocation's right to resume before entering the
suspended computation. A later operation can invoke the same handler again,
with a fresh continuation. If that later invocation returns without resuming,
its `R` can normally complete the computation awaited by the earlier `resume`.
The earlier handler then continues after that `resume`. For example, if an
earlier handler computes `x := resume(value); return x + 100;` and a later
invocation at the same handling boundary returns `10` without resuming, the
earlier handler can return `110`. Completion distinguishes dynamic handler
invocations and their selected handling boundaries. Each suspended `resume`
continues only if its own computation completes normally with an `R`;
outward abandonment skips waiting computations inside the abandoned
continuation.

A resumption restores the handler environment at the suspended operation.
While an implementation runs, the selected binding for that effect
instantiation is inactive. Lookup skips inactive bindings and selects the
nearest active matching binding, including an outer binding of the same
effect instantiation. The mask covers every operation of the selected binding.
Bindings for other effects remain active, including those provided by the same
handler value. A sibling's `resume` does not reactivate the effect binding of
an implementation that is still running.
An inner group shadows outer handlers for the effects it lists until it
finishes. The group and its continuations cease to exist when the handler
expression completes.

A `return`, `break`, or `continue` in the handled body keeps its lexical
function or loop target. If that target leaves the handler expression, the
transfer exits that expression without producing an R value. A suspended
`resume` on that path does not complete normally, so the remaining handler
code after that resumption does not run. Abandonment at an outer handling
boundary likewise skips any waiting handler computations inside the abandoned
continuation. Internal handler environments are restored on transfers to
surviving code. Exited lexical scopes run their pending deferred calls under
[Defer](defer.md); suspended scopes retain their registrations. A `return`
written in a `control` body
still follows the handler-return and at-most-once rules above.

```ryo
type Ask effect {
    value() i64;
}

type Log effect {
    write(message []const u8);
}

type Answer struct {
    number i64,
}

effect Ask for Answer {
    func value(self Answer) i64 uses [Log] {
        Log.write("answering");
        return self.number;
    }
}

type Console struct {}

effect Log for Console {
    func write(self Console, message []const u8) {
        print(message);
    }
}

func compute() i64 uses [Ask, Log] {
    Log.write("computing");
    return Ask.value() + 1;
}

func main() {
    result := compute() with {
        Answer{number: 41},
        Console{}
    };
    print(result);
}
```

Both effects are handled by the same group. `Log.write` in the `Answer` handler
reaches `Console`. Automatic resumption supplies `41` to `Ask.value()`; the
suspended addition completes, so the handler expression evaluates to `42`.

### Handler nesting and forwarding

The following example installs two values of the same type for the same
`Ask` instantiation:

```ryo
type Ask effect {
    value() i64;
}

type Answer struct {
    number i64,
}

effect Ask for Answer {
    func value(self Answer) i64 { return self.number; }
}

func nested() i64 uses [Ask] {
    first := Ask.value();
    return first + Ask.value();
}

func compute() i64 uses [Ask] {
    before := Ask.value();
    inner := Answer{number: 20};
    result := nested() with inner;
    after := Ask.value();
    return before + result + after;
}

func main() {
    outer := Answer{number: 10};
    result := compute() with outer;
    print(result); // 60: 10 + (20 + 20) + 10
}
```

Both operations in `nested` select `inner`. Each automatic Resume restores
that operation's saved environment, making `inner` available to the next
operation in the resumed computation. After the inner `with` completes,
`after` selects `outer` again. Each operation receives a fresh continuation.

A forwarding implementation makes the temporary mask observable. Using the
same `Ask` and `Answer` declarations:

```ryo
type Offset struct {
    amount i64,
}

effect Ask for Offset {
    func value(self Offset) i64 uses [Ask] {
        return Ask.value() + self.amount;
    }
}

func forwarded() i64 uses [Ask] {
    return Ask.value() with Offset{amount: 20};
}

func forwarding_example() {
    result := forwarded() with Answer{number: 10};
    print(result); // 30
}
```

The inner operation selects `Offset`. While its function runs, the Offset
binding is inactive, so its `Ask.value()` selects the outer `Answer`. The
outer Resume restores the forwarding call's environment, in which Offset is
still masked. The function receives `10` and returns `30`. Only then does the
inner dispatch resume its original continuation, restoring the environment
where Offset was active. Masking is per dynamic binding and effect
instantiation, not per target type. Other effect bindings remain available.

## Error handling by abandonment

An ordinary effect can carry an error value to a handler. The following
example uses an integer code only to keep the example self-contained; error
payloads may be ordinary enums or structures.

```ryo
type Failure effect {
    fail(code i64);
}

type Recover struct {
    fallback i64,
}

effect Failure for Recover {
    control fail(self Recover, code i64) {
        return self.fallback;
    }
}

func readNumber() i64 uses [Failure] {
    Failure.fail(1);
    print("resumed");
    return 7;
}

func main() {
    result := (readNumber() + 1) with Recover{fallback: 0};
    print(result);
}
```

The result is `0`. The `print` in `readNumber`, its `return 7`, and the addition
do not execute. The handler returns an `i64` for the entire `with`; it does
not make `readNumber` return `0` and then perform the addition. If this handler
were used around a body whose normal result was `[]const u8`, the use would fail
type checking. The operation itself has result type `()`, independently of
the handler's `i64` result. A different handler could call `resume()` and
allow `readNumber` to continue.

A body need not have a normal result to be handled successfully. For example,
`{ Failure.fail(1); panic(); } with Recover{fallback: 0}` has result type `i64`
and evaluates to `0`. The body has no normal completion, but the handler does.
This does not make `panic()` catchable: if reached, it terminates the process.

The boundary may also return an ordinary enum containing success and error
cases. In that case the body's successful path explicitly constructs the
success case and the handler constructs the error case of the same enum type.
No compiler-recognized error carrier or conversion protocol is needed.

### Passing an error to an outer handler

While a handler runs, calling its own effect again selects an outer provider
under the existing masking rule. The call contributes that effect to the
handler's unhandled requirements unless an outer provider handles it. There
is no implicit rethrow or fallback to process termination when a provider is
missing; the ordinary effect-bound checks apply.

Such a call has ordinary operation semantics. If the outer handler abandons
its continuation, it also skips the inner handler computation captured by
that outer invocation. If the outer handler resumes, execution continues
after the forwarding call in the inner handler. The inner handler must then
decide whether to resume its own original continuation or return its own `R`.
Forwarding does not automatically transfer, resume, or invalidate that
original continuation. These rules apply even when the two `with` expressions
have different result types; each handler produces its own boundary's `R`.

For example, using `Failure` above, this handler handles code `1` locally and
passes other codes to an outer provider:

```ryo
type Selective struct {
    fallback i64,
}

effect Failure for Selective {
    control fail(self Selective, code i64) {
        if code != 1 {
            Failure.fail(code);
        }
        return self.fallback;
    }
}
```

If the outer provider resumes, this handler returns its fallback and abandons
its original continuation. If the outer provider abandons, the return of
`self.fallback` is skipped. Resuming the original computation instead would
require an explicit `resume()` in this handler.

### Storage and resources

A state handler can hold a pointer to storage owned by its caller:

```ryo
type StateEffect effect {
    get() i64;
    put(value i64);
}

type State struct {
    value *i64,
}

effect StateEffect for State {
    func get(self State) i64 {
        return *self.value;
    }

    func put(self State, value i64) {
        *self.value = value;
    }
}

func main() {
    var current i64 = 0;
    provider := State{value: &current};
    {
        value := StateEffect.get();
        StateEffect.put(value + 1);
    } with provider;
    print(current); // 1
}
```

The example has three distinct lifetimes:

- **Handler value:** `provider` is an ordinary local value. `with` retains its
  evaluated entry throughout the handled computation. Passing `self` by value
  copies the pointer, so every operation accesses the same storage.
- **State storage:** `current` belongs to the caller's scope and remains live
  after `with` completes. Its storage must remain valid for every access through
  `State.value`; copying or installing the handler does not extend that lifetime.
- **Continuation:** each effect invocation has its own suspended continuation.
  The `func` adapter resumes it once after normal return. It belongs to that
  invocation within the active `with` boundary, is not stored in `provider`, and
  cannot escape the boundary. Reusing a handler value creates fresh operation
  invocations, not reusable continuations.

Suspended locals and temporaries remain live while the handler can still
resume or use arguments that refer to them. Returning without resuming ends
the abandoned scopes as control transfers to surviving code. The handler's
result must be established in storage that survives that transfer before the
discarded frames become invalid. Copying a pointer or slice descriptor does
not extend the lifetime of its referent; the ordinary pointer validity rules
still apply to results and forwarded error payloads.

Abandonment runs the pending deferred calls of exited lexical scopes before
ending their storage lifetimes, then completes the transfer to surviving code.
Deferred calls follow [Defer](defer.md), including consumption before invocation
and interruption by another effect transfer. Skipped ordinary statements,
including code following an abandoned `resume`, remain skipped. Resource
release requires explicit calls, which may be registered with `defer`.

## Effect contracts and calls

An operation call contributes its effect instantiation. An ordinary call
contributes the callee's exposed effect set. Operations in handler entry
expressions contribute effects under the outer environment. A handler group
checks its body's requirements under the installed bindings. At each `with`
use, the compiler checks selected implementations in every reachable handler
environment, preserving the accumulated binding masks through the
implementation call chain. Both implementation forms expose their declared
`uses` bound, or their inferred effect set when the clause is omitted. An
explicit bound is checked against the body; an inferred set is the effects
that remain unhandled in its checking context. The checker checks a `func`
body independently and checks a `control` body in each selected handling
context. It checks the resulting bound in that context with the selected
binding inactive. Lookup follows
[Handler execution](#handler-execution). A requirement with no active matching
binding remains unhandled and contributes to the enclosing function's bound.
Branches contribute the union of their possible paths. The contextual checking
algorithm is specified in
[Compiler Design](compiler-design.md#contextual-effect-checking).

Generic definitions are checked symbolically. When effects depend on type or
effect-set parameters, the checker records those symbolic bounds and
obligations. Concrete substitution validates the recorded facts; it does not
supply missing constraints or postpone definition legality.

For a function definition with a body, omitting `uses` asks the compiler to
infer its exposed algebraic effect set from the body and calls it makes.
Inference includes recursive and mutually recursive calls and repeats until
the summaries stabilize. `uses []` explicitly declares an empty upper bound;
`uses [E, F]` declares an upper bound containing those effects. An operation
outside an explicit bound is a compile-time error. Calls expose the declared
bound when one is written and the inferred set otherwise. An effect handled
inside a function does not escape its body. A declared bound remains the
callable's exposed set even when its body performs fewer operations. An empty
algebraic effect set does not promise freedom from I/O, mutation, allocation,
or other observable behavior.

Interface methods have no body, so their omitted `uses` clause denotes an
empty call bound. An implementation's explicit or inferred bound must be a
subset of its interface method's bound. Function types and declarations
without bodies also use `uses` as a call contract; an omitted clause there is
an empty bound.

At a call site, the caller must have an active handler for each effect in the
callee's exposed set or list that effect in its own `uses` bound. An operation
with no applicable handler likewise requires a listed effect. A function that
has an empty bound cannot propagate either kind of effect. `main` has no caller:
all effects reachable from its body must be handled before that boundary.
Missing or ambiguous effect names, operation names, arguments, handler
declarations, and effect bounds are compile-time errors.

A call uses the lexically active handler environment at its invocation. A
provider need not be known statically at the operation site; the compiler's
context-passing contract is defined in
[Compiler Design](compiler-design.md#internal-calling-convention).
A function value does not capture the handler active when the value is formed;
its invocation uses the handler
active at the call site. An indirect call contributes the function type's
effect bound. A callable with a smaller bound can satisfy a function type with
a larger bound when its parameter and result types agree. A function type
without `uses` or with `uses []` has the empty bound.

```ryo
func invoke[T, U, E](value T, callback func(T) U uses E) U uses [E] {
    return callback(value);
}
```

Here `E` denotes an effect-set parameter inferred from the callable's bound;
an identifier inside `State[T]` is an ordinary type parameter. Effect-set
parameters have no runtime representation. The same generic parameter cannot
serve as both a type and an effect set. An effect-set parameter may instantiate
to the empty set. Every required effect-set argument must be determined by
checking before HIR verification. Effect-set identity ignores ordering and
duplicates after substitution; effects with different declaration identities
remain distinct. Generic references retain these arguments alongside their
type arguments, so different exposed bounds cannot accidentally share an
incompatible analyzed or compiled instance.

Native work performed by an external function is not a resumable Ryo effect
operation and is not intercepted by `with`. An external call's native side
effects do not contribute to its algebraic effect set. The effect set tracks
declared Ryo operations, including operations invoked through Ryo callbacks
when an explicit ABI bridge provides a valid invocation. External symbol and
callback requirements are defined in [External Functions](external-functions.md).

## Execution Guarantees

Handler and continuation state has the synchronous lifetime of the operation
and uses compiler-managed stack storage, without a runtime effect registry or
implicit heap allocation. Nested and recursive invocations have independent
state. Stack exhaustion follows the ordinary function-call rules.

A directly selected provider and a provider supplied through a caller's effect
context have the same source behavior. The compiler follows these performance
constraints:

- Ordinary calls whose bodies and callees perform no effects should incur no
  runtime work solely because the language supports effects.
- Ordinary local variables and values captured for resumption remain in
  compiler-managed stack storage. Continuation support must not move them to
  the heap solely to preserve suspended computation state.
- Calls that cannot suspend after provider selection should not use continuation
  callbacks, frames, or suspension-only completion routing. A frame should
  contain only values and storage proven live across its suspension points,
  plus the state needed to resume or abandon them.
- When the active handler binding is statically known, dispatch should use a
  direct call rather than dynamic context lookup or indirect provider dispatch.

These are compiler design goals, not source-level zero-cost guarantees. The
compiler applies them when lowering and optimization can establish the required
facts; unknown calls and dynamic providers may retain the general path. Every
elimination must preserve handler masking, forwarding, resumption, evaluation
order, nonlocal exits, cleanup, and storage lifetime. In particular,
`return resume(...)` does not promise tail-call or frame elimination. Current
implementation coverage is recorded separately in
[Implementation Status](implementation-status.md).

The lowering algorithms, continuation representation, hidden ABI, and
optimization rationale are described in
[Compiler Design](compiler-design.md#handler-and-continuation-preparation).

## Termination

`panic()` terminates the process immediately; no handler can catch or
resume it. Pending continuations receive no automatic cleanup. Storage
allocated through `Alloc` follows the explicit release rules in
[Allocation](allocation.md). Runtime storage for handlers and continuations
has bounded dynamic lifetime and requires no garbage collection.
