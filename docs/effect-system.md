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
effect instantiation identity. `State[i32]` and `State[string]` are distinct
effect instantiations, and `Flags[true]` and `Flags[false]` are distinct as
well. An operation call checks the declared argument and result types after
all effect and operation arguments have been substituted. Constant arguments
used in an operation signature are checked as constant expressions and may be
inferred from matching signature types such as `[N]T`. An effect name is not a
value type or an ordinary interface constraint. An effect has at least one
operation, and operation names within it are unique.

Omitting an operation's result type means `()`. Every operation remains
resumable according to its declared result type; there is no separate
non-resumable operation declaration in this design. A selected handler may
choose not to resume, but that choice does not change the operation's source
type or make its call statically non-returning. The remaining source path
must still type-check. This applies equally to operations named `fail` and
to ordinary operations.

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
statically resolved signature and are available to its handler. A generic
handler operation corresponds to the effect operation's parameter list by
position and kind. Integer constant parameters must have the same declared
integer type. For each type parameter, every constraint required by the
handler operation must be implied by the corresponding effect-operation
constraint; the handler may not impose a stronger requirement on callers.
After positional substitution, parameter types, result types, and variadic
status must match exactly.

The following productions extend the Ryo grammar. `type_params`,
`type_arg_list`, `method_owner`, `parameter_list`, `return_type`, `expression`, and `block`
have their usual meanings. Handler-group entries are comma-separated with an
optional trailing comma. Function-call arguments and effect-operation
parameters use the same optional trailing comma rule. Effect operations end
with an explicit semicolon.

```ebnf
effect_decl       ::= "type" identifier [ type_params ] "effect"
                      "{" effect_operation { effect_operation } "}"
effect_operation  ::= identifier [ type_params ]
                      "(" [ parameter_list ] ")"
                      [ return_type ] ";"
effect_name       ::= identifier [ "[" type_arg_list "]" ]
effect_set        ::= "[" [ effect_name { "," effect_name } ] "]"
effect_call       ::= effect_name "." identifier [ "[" type_arg_list "]" ]
                      "(" [ argument_list ] ")"
function_decl     ::= "func" identifier [ type_params ]
                      "(" [ parameter_list ] ")" [ return_type ]
                      [ "uses" effect_set ] block
method_decl       ::= "func" method_owner "." identifier
                      "(" [ parameter_list ] ")" [ return_type ]
                      [ "uses" effect_set ] block
handler_decl      ::= "handler" receiver "{"
                      handler_operation { handler_operation } "}"
handler_operation ::= identifier [ type_params ]
                      "(" [ parameter_list ] ")" block
function_type     ::= "func" "(" [ type_list ] ")"
                      [ return_type ] [ "uses" ( effect_set | identifier ) ]
type_list         ::= type_expr { "," type_expr }
argument_list     ::= expression { "," expression } [ "," ]
with_expr         ::= logical_or [ "with" ( logical_or | handler_group ) ]
                    | result_block "with" ( logical_or | handler_group )
handler_group     ::= "{" expression { "," expression } [ "," ] "}"
result_block      ::= "{" { statement } "}"
resume_expr       ::= "resume" "(" [ expression ] ")"
```

`with_expr` is a low-precedence expression form. `resume_expr` is a primary
expression. `effect`, `handler`, `with`, `resume`, and `uses` are reserved words.
A handler group contains at
least one value expression. Entries are evaluated once, left to right, under the outer
handler environment; all entries become active together before the body runs.
Each evaluated value remains available throughout the handler expression, and
its handlers use ordinary receiver passing rules. For an operation of `E`, a
handler entry matches `E` when its static receiver type has handler declarations
with the same names, parameter types, result types, and variadic status as
every operation of `E` after effect arguments and operation arguments have
been substituted. Handler
matching is structural: a receiver does not name or declare an effect that it
implements. One receiver can therefore match several nominally distinct
effects when their required handler operation sets are compatible. This
structural match does not make those effects interchangeable in effect bounds
or operation calls. The effect declaration supplies the type of the value
passed to `resume`; the enclosing `with` supplies the handler body's result
type. If two entries in one group match the same `E`, compilation fails.
If none match, resolution continues at the next enclosing handler group. One
handler declaration may handle operations from multiple effects when their
names and parameter types match; its body is checked separately for each selected
operation result type.
Operations executed while evaluating an entry are handled by the outer
environment and are not intercepted by the group being constructed.
The normal result of a `result_block` is its last expression; a normally
completing block with no final expression has type `()`. A path that exits
before reaching the end supplies no normal block result. The same result
rule applies to handler bodies.

A `handler` declaration belongs to an ordinary named receiver type but is not
an ordinary method. Its block contains one or more operation implementations:

```ryo
handler (h Console) {
    write(message string) {
        print(message);
        return resume();
    }
}
```

Each operation implementation is selected by effect matching and cannot be
called through ordinary value selection. Operation names are unique per
receiver type, separately from ordinary method names. When selected for `E`,
its body is checked in the context of that operation and the enclosing
`with` result type. `return` always exits the handler with its expression's
value.

## Handler execution

`body with { a, b }` installs the handler values `a` and `b` while
`body` runs. Entry order affects evaluation, but not handler precedence.
The nearest matching handler for an effect instantiation receives its operations.
A handler for another instantiation does not intercept them. The handler
expression has one result type, called `R` below. The normal result of `body`
and every normally completing selected handler must have that type. Type
checking solves these constraints together with the expected type at the
`with` site; `R` is not written in the handler declaration. A body with no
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

handler (h Answer) {
    value() {
        x := resume(41); // 41 is the i64 result supplied to Ask.value
        return x + 1;    // x has the enclosing with expression's result type R
    }
}
```

Here `i64` is the operation result type. `resume(41)` has type `R`, the result
type of the surrounding `with` expression. The handler can be used only at a
with site where its body type-checks for that `R`; adding a return type to the
handler declaration would conflate these two types.

When `E.op(arguments)` executes, its arguments are evaluated before the call
suspends. The selected handler receives their values. `resume(value)` supplies
the result of `op` and continues the suspended computation; when resuming an
operation with result type `()`, the form is `resume()`. When that computation
finishes, `resume` itself evaluates to the handler expression's result. The
handler may then compute the final result.

`resume` has type `operation result -> R` within a handler. A handler may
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
The compiler checks a handler body for each concrete `R` at its `with`
use; an incompatible body makes that use a compile-time error.

`resume` is available only inside a handler declaration. It is not a
value and cannot be stored, returned, passed to another function, or captured.
The compiler must prove that no reachable path can execute a second `resume`
for the same invocation, including paths that later panic or otherwise exit.
Zero and one resumption are both valid at a normal exit.
It analyzes the handler's control-flow graph, preserving possible resume
counts of zero, one, or more than one across joins and analyzing loops to a
fixed point. If the compiler cannot prove the rule, it rejects the handler;
the analysis may conservatively reject a handler that would satisfy the rule
at runtime. Each nested handler invocation has an independent count. A path
that calls `panic()` or does not complete normally need not resume.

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
earlier handler can return `110`. Abandonment is not a global cancellation of
all waiting handlers. Each suspended `resume` continues only if its own
computation completes normally with an `R`.

A resumption restores the handler environment at the suspended operation.
While a handler runs, its own effect handler is inactive, so calls to that
effect reach an outer handler. Other entries in the group remain active,
including when a handler calls a sibling effect. A sibling's `resume` does
not reactivate the effect handler of a handler that is still running.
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
surviving code, but no source cleanup or resource
release is inserted. A `return` written in the handler declaration itself
still follows the handler-return and at-most-once rules above.

```ryo
type Ask effect {
    value() i64;
}

type Log effect {
    write(message string);
}

type Answer struct {
    number i64,
}

handler (h Answer) {
    value() {
        Log.write("answering");
        return resume(h.number);
    }
}

type Console struct {}

handler (Console) {
    write(message string) {
        print(message);
        return resume();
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
reaches `Console`. `resume(41)` supplies the result of `Ask.value()`; the
suspended addition completes, so the handler expression evaluates to `42`.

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

handler (h Recover) {
    fail(code i64) {
        return h.fallback;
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
were used around a body whose normal result was `string`, the use would fail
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

handler (h Selective) {
    fail(code i64) {
        if code != 1 {
            Failure.fail(code);
        }
        return h.fallback;
    }
}
```

If the outer provider resumes, this handler returns its fallback and abandons
its original continuation. If the outer provider abandons, the return of
`h.fallback` is skipped. Resuming the original computation instead would
require an explicit `resume()` in this handler.

### Storage and resources

Suspended locals and temporaries remain live while the handler can still
resume or use arguments that refer to them. Returning without resuming ends
the abandoned scopes as control transfers to surviving code. The handler's
result must be established in storage that survives that transfer before the
discarded frames become invalid. Copying a pointer or slice descriptor does
not extend the lifetime of its referent; the ordinary pointer validity rules
still apply to results and forwarded error payloads.

Abandonment restores the handler environment for surviving code and ends
compiler-managed frame lifetimes. It does not call user cleanup, free heap
objects, undo mutations, or run skipped statements. Code after `resume` is
ordinary code, not a guaranteed cleanup action. Resource release must be
expressed on the paths that execute it under the existing allocation rules.

## Effect contracts and calls

An operation call contributes its effect instantiation. An ordinary call
contributes the callee's exposed effect set. Operations in handler entry
expressions contribute effects under the outer environment. A handler group
removes its provided effects from its body's unhandled set. Effects used by a
handler declaration are handled by sibling entries where available; calls to the handler's
own effect are forwarded to an outer handler. Effects not handled by the group
remain unhandled. Branches contribute the union of their possible paths.
Generic definitions are checked symbolically against their declared bounds.
When effects depend on type or effect-set parameters, the checker records those
symbolic bounds and obligations. Concrete substitution validates the recorded
facts; it does not supply missing constraints or postpone definition legality.

Omitting `uses` and writing `uses []` both declare an empty upper bound on a
function's unhandled algebraic operations. `uses [E, F]` declares an upper
bound containing those effects; an operation outside it is a compile-time
error. The compiler checks each body against its declared bound, including
calls to other functions. An effect handled inside a function does not escape
its body and need not be listed. A declared bound is the callable's exposed set even if its
current body performs fewer operations. The empty bound does not promise
freedom from I/O, memory mutation, allocation, or other observable behavior.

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

## Compiler Contract

The phase ownership, HIR operations, generic analyses, continuation preparation,
frame lifetimes, hidden ABI, and generated-helper verification are defined in
[Compiler Design](compiler-design.md#handler-and-continuation-preparation).
Handler and continuation state has the synchronous lifetime of the operation
and uses compiler-managed stack storage, without a runtime effect registry or
implicit heap allocation. Nested and recursive invocations have independent
state. Stack exhaustion follows the ordinary function-call rules.

A directly selected provider and a provider supplied through a caller's effect
context have the same source behavior. Optimizations may remove dispatch or
continuation machinery only when they preserve handler masking, resumption,
evaluation order, nonlocal exits, and storage lifetime. In particular,
`return resume(...)` does not promise tail-call or frame elimination. Current
implementation coverage is recorded separately in
[Implementation Status](implementation-status.md).

The cost target is ordinary control flow and explicit result propagation for
equivalent behavior. When a known handler never resumes, preparation may
eliminate the unused continuation callback and captured resume state. Local
handling may become a branch; propagation across calls may use a completion
tag and typed payload. Unknown providers must support both resumption and
abandonment. A mixed handler requires the state needed by its resuming paths.
These cases do not promise removal of context passing, indirect calls, stack
frames, or normal-path completion checks. No platform exception unwinder is
required by the semantics.

## Termination

`panic()` terminates the process immediately; no handler can catch or
resume it. Pending continuations receive no automatic cleanup. Storage
allocated through `Alloc` follows the explicit release rules in
[Allocation](allocation.md). Runtime storage for handlers and continuations
has bounded dynamic lifetime and requires no garbage collection.
