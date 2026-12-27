# Defer

This specification defines deferred calls and their execution when a lexical
scope exits. A `defer` statement registers one call. Registration evaluates its
call target and operands immediately; the call itself runs when its owning
scope exits.

## Syntax and validity

The grammar is defined in [Syntax](syntax.md#4-statements). The deferred
operand must resolve under ordinary call rules to an invocable function,
method, function value, effect operation, or built-in call. A type conversion,
constructor, or arbitrary expression is not a deferred call. The result of the
deferred call is discarded. `resume` is not a deferred call:
it is an operation on the current control continuation and is valid only
under the rules in [Effects](effect-system.md).

`defer` is a statement and belongs to the lexical scope containing it. It
does not create a closure or extend the lifetime of a local variable. A
deferred call can use only the callee, receiver, and argument values evaluated
by its call expression at registration.

## Registration

Each time execution reaches a `defer` statement, it evaluates the call target,
receiver when present, and arguments exactly once, using ordinary call
evaluation order. An indirect callee is evaluated before its arguments; a
method base is evaluated before its explicit arguments; arguments are
evaluated from left to right. Any calls, effects, or other side effects in
these expressions occur at registration.

The resolved call target, receiver, and arguments are saved according to
Ryo's ordinary argument-passing and storage rules. Defer introduces no
additional copying, borrowing, or lifetime extension. Reassigning a source
variable after registration does not change the saved argument value under
Ryo's ordinary by-value argument semantics, specified in
[Values and storage](semantic.md#values-and-storage). A saved pointer remains
a pointer to the same referent; it does not extend the referent's storage
lifetime.

The registration becomes pending only after the target, receiver, and all
arguments complete evaluation normally. A transfer during their evaluation
creates no registration for that statement.

Registration does not invoke the deferred call. The call's own effects occur
only when the saved call is invoked during scope exit. A deferred effect
operation therefore performs at scope exit, while effects in its target,
receiver, or argument expressions occur at registration.

```ryo
func observe(value: i32) {}

func example() {
    value := 1;
    defer observe(value);
    value = 2;
}
```

`observe` receives the value `1`, which was saved when execution reached the
`defer` statement.

## Scope exit and execution order

Every dynamic execution of a `defer` statement appends one pending call to the
innermost lexical scope containing that statement. A statement that is not
reached registers no call. Repeated execution, including execution on separate
loop iterations, creates separate registrations. A loop body is a fresh scope
on each iteration; a selected `switch` case has its own scope. Standalone blocks
can shorten a resource's cleanup lifetime without introducing a function.

When control exits a scope, its pending calls execute in last-in, first-out
order before the scope's local storage lifetime ends. A call that completes
normally is followed by the next older pending call. When one transfer exits
multiple scopes, each inner scope's pending calls execute before those of its
parent scope.

Scope-exit processing applies to normal block completion, `return`, `break`,
`continue`, and effect-continuation abandonment. It follows the lexical scopes
actually exited by the transfer. Thus `continue` processes the scopes of the
current iteration, and a `return` processes every exited scope up to the
function boundary. When a `return` expression completes normally, its result
value is established before deferred calls execute. A normally returning
deferred call preserves that value; later assignments to the source locals
do not change it. A new abandonment may replace the pending return itself. Mutations through
pointers or slices contained in the result remain observable according to
ordinary aliasing rules.
Panic is immediate termination rather than a scope-exit transfer; its effect
on pending deferred calls is defined in
[Panic and Diagnostics](panic-and-diagnostics.md#1-panic).

On abandonment, pending calls belonging to scopes in the abandoned
continuation execute before those scopes' storage lifetimes end. Scopes that
remain in the surviving computation are not exited by that abandonment.
Deferral does not implicitly release heap storage or perform other cleanup;
resource release must be expressed by a deferred call or by ordinary code on
the paths that execute it.

## Call and effect environment

The deferred call executes with its saved target and operand values under the
handler environment active when that call executes. Handler bindings are not
captured at registration. Effect dispatch follows the ordinary handler
selection, masking, forwarding, and continuation rules in
[Effects](effect-system.md). In particular, when a deferred call runs while a
control implementation is executing, that implementation's selected handler
binding remains inactive; other active bindings, including matching outer
bindings, remain eligible. The defers of a handled body run before leaving its
handler environment. Before running a defer owned by an enclosing scope, the
exit restores the environment outside any intervening `with` expressions.
An inner abandonment that leaves the enclosing scope alive retains that
scope's registrations.

When a block is protected by `catch`, its deferred calls run while the block's
catch boundary is active. A failure from the block or from one of those cleanup
calls can therefore be handled by the surrounding catch clauses.

Effects from evaluating the call target, receiver, and arguments are checked
at registration. The deferred call's exposed effect bound contributes to the
enclosing body's effect requirements at every reachable control-flow exit on
which its registration remains pending. The compiler checks each such exit
under that exit's handler environment; handler availability is determined
where the deferred call executes, not where it was registered. It checks all
possible exit paths, including paths with different handler environments, and
unions the effects left unhandled across those paths. An effect with no active
matching handler on any such path contributes to the enclosing body's
inferred effect set or must be covered by its explicit bound. Each path's
checks preserve active-binding masks, including a control implementation's
inactive selected binding.

## Control flow during deferred calls

A pending registration is consumed immediately before invocation. Each dynamic
registration starts at most once. Suspension retains the pending registrations
of live scopes; resumption continues with that same state. A detached effect
continuation preserves the same registrations and cleanup state, as specified
in [Deferred Continuations for Effect Operations](continuation-runtime.md).

| Deferred call outcome | Scope-exit behavior |
| --- | --- |
| Normal completion | Continue with the next pending registration. |
| Effect followed by resumption | Continue the deferred call, then continue scope exit when it completes. |
| Abandonment that exits the deferred call | Skip its remaining statements and process pending registrations in the scopes exited by the new transfer. |
| Divergence | Older registrations remain pending and are not reached. |
| Panic | Follow [Panic and Diagnostics](panic-and-diagnostics.md#1-panic). |

A new transfer replaces the abandoned transfer's target and result. Pending
registrations remain attached to their scope activations; transferring control
neither discards that state nor restarts consumed registrations. This guarantees
at-most-once invocation, not successful completion of every cleanup body.

For this specification, divergence means the call never completes and never
transfers control out of the computation whose exit is being processed. This
includes infinite loops, nonterminating functions, and permanently blocked
calls. Process termination follows the separate panic rules.
