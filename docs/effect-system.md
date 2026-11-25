# Ryo Effect System

This specification defines algebraic operations declared by effects,
handlers, continuations, and effect contracts. A handler has lexical extent.
Every handler invocation that completes normally must resume its suspended
continuation exactly once. A continuation cannot be abandoned, reused, or
allowed to escape its handler invocation during normal execution. Effect
handling requires neither garbage collection nor a runtime effect registry.
Suspending and resuming a continuation do not themselves allocate or release
storage.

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

Effect type arguments follow ordinary type-parameter rules. `State[i32]` and
`State[string]` are distinct effect instantiations. An operation call checks
the declared argument and result types after substitution. An effect name is
not a value type or an ordinary interface constraint. An effect has at least
one operation, and operation names within it are unique.

Effect identity is nominal. Each effect declaration introduces a distinct
effect identity, and each concrete type-argument sequence produces a distinct
instantiation of that identity. Two effects with identical operation
signatures are still different effects: a `uses` bound for one does not admit
the other, and an operation selected from one is not an operation of the
other. Effects have no implicit structural equivalence or subtyping relation.

An operation may declare its own type parameters, independently of the type
parameters of its enclosing effect. The operation type arguments are written
after the operation name at the call site, as in `E.op[T](value)`. They use
the same substitution, constraint checking, and monomorphization rules as
generic functions and methods. The operation's concrete type arguments are
part of its statically resolved signature and are available to its handler.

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
with the same names and parameter types as every operation of `E` after effect
type arguments and operation type arguments have been substituted. Handler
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
The result of a `result_block` is its last expression; a block with no final
expression has type `()`. The same result rule applies to handler bodies.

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
expression has the result type of `body`. Each selected handler declaration is
checked with that result type, called `R` below; it is inferred at the `with`
site and is not written in the declaration. The result type in the effect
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
the result of `op` and continues the suspended computation; `resume()` is
required for an operation with result type `()`. When that computation
finishes, `resume` itself evaluates to the handler expression's result. The
handler may then compute the final result.

`resume` has type `operation result -> R` within a handler. A handler must
resume its associated continuation exactly once before completing normally.
A normal `return` returns an `R` and exits the handler; it never implicitly
resumes. It is valid only after the continuation has been resumed. Thus
`return resume(x)` explicitly resumes and returns the resulting `R`. A handler
may also store the result of `resume(x)`, perform additional work, and return
an `R` afterward. It cannot return a replacement result without resuming.
The compiler checks a handler body for each concrete `R` at its `with`
use; an incompatible body makes that use a compile-time error.

`resume` is available only inside a handler declaration. It is not a
value and cannot be stored, returned, passed to another function, or captured.
The compiler must prove that every reachable normal exit from a handler has
completed exactly one `resume` and that no path can execute a second one.
It analyzes the handler's control-flow graph, preserving possible resume
counts of zero, one, or more than one across joins and analyzing loops to a
fixed point. If the compiler cannot prove the rule, it rejects the handler;
the analysis may conservatively reject a handler that would satisfy the rule
at runtime. Each nested handler invocation has an independent count. A path
that calls `panic()` or does not complete normally need not resume.

A resumption restores the handler environment at the suspended operation.
While a handler runs, its own effect handler is inactive, so calls to that
effect reach an outer handler. Other entries in the group remain active,
including when a handler calls a sibling effect. A sibling's `resume` does
not reactivate the effect handler of a handler that is still running.
An inner group shadows outer handlers for the effects it lists until it
finishes. The group and its continuations cease to exist when the handler
expression completes.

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

## Effect contracts and calls

An operation call contributes its effect instantiation. An ordinary call
contributes the callee's exposed effect set. Operations in handler entry
expressions contribute effects under the outer environment. A handler group
removes its provided effects from its body's unhandled set. Effects used by a
handler declaration are handled by sibling entries where available; calls to the handler's
own effect are forwarded to an outer handler. Effects not handled by the group
remain unhandled. Branches contribute the union of their possible paths.
Generic functions are checked after substitution where their effects depend
on type arguments.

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

Effect context is passed through calls as hidden arguments with a statically
fixed ABI. There is no runtime registry or name-based search. When a provider
cannot be selected at the operation site, the hidden context supplies the
lexically active handler entry at runtime. A function value does not capture
the handler active when the value is formed; its invocation uses the handler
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
to the empty set.

Native work performed by an external function is not a resumable Ryo effect
operation and is not intercepted by `with`. An external call's native side
effects do not contribute to its algebraic effect set. The effect set tracks
declared Ryo operations, including operations invoked through Ryo callbacks.

## Current lowering and optimization

The language does not prescribe a machine-level continuation representation.
The current compiler lowers a function that can suspend to a state-machine
continuation. It splits the MIR after each potentially suspending operation or
effectful call, records the values and storage locations needed by the
continuation, and emits a callback that dispatches on the saved continuation
state. Nested handlers and recursive calls can therefore produce several
continuation frames.

Continuation state is stored in compiler-generated stack storage for the
one-shot, synchronous lifetime of the operation. `resume(value)` invokes the
saved continuation with `value`; when that continuation completes, the result
is returned to the handler. The implementation does not use a garbage
collector, a runtime effect registry, or implicit heap allocation for this
state. Stack exhaustion has the same behavior as exhaustion from ordinary
function calls. The current frame layout is conservative: it reserves storage
for the function's slots and SSA values that may participate in any
continuation point, so it may retain more state than a minimal per-point frame.

The compiler performs a static handler selection pass while lowering a
`with` expression. When the operation and the nearest matching handler are
known in the same lowered function, the operation calls a statically generated
handler wrapper directly. The wrapper then calls the selected user handler or
core handler. This removes the operation-function-pointer lookup and indirect
handler call from that path.

When static selection is unavailable, the operation uses the hidden effect
context: it loads the current dispatch entry, checks for a missing handler,
builds the invocation record, and performs the indirect wrapper call. This is
needed for calls through functions whose `uses` effects are supplied by their
caller, and for other cases where the active provider cannot be proven at the
operation's lowering site. Static selection does not remove the continuation
state machine, handler context setup, invocation record, or live-state storage.
The generated wrapper still performs the ordinary handler ABI work and invokes
the continuation callback when the handler resumes.

`return resume(...)` has the shape of a tail resumption. LLVM may inline the
generated wrapper and simplify the resulting calls and control flow, but the
current compiler has no separate source-level tail-resume lowering and does not
guarantee elimination of continuation state. A non-tail `resume` must preserve
the continuation because the handler continues computing after the resumed
computation returns.
Recursive calls and nested effects can require multiple simultaneous frames;
running out of stack space is treated the same as stack exhaustion from
ordinary function calls.

## Termination

`panic()` terminates the process immediately; no handler can catch or
resume it. Pending continuations receive no automatic cleanup. Storage
allocated through `Alloc` follows the explicit release rules in
[Allocation](allocation.md). Runtime storage for handlers and continuations
has bounded dynamic lifetime and requires no garbage collection.
