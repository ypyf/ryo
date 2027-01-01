# Ryo Effect System

Ryo effects are user-declared operations with lexical handlers. A computation
has an ordinary result and a required effect row. There is one effect row,
`uses`. Error declarations also contribute operations to this row. Error
operations are handled with `catch` and cannot be installed as providers, so
there is no separate error row.

## Declarations and calls

```ryo
type Writer effect {
    write(bytes: []const u8) usize;
}

func emit(text: []const u8) uses {Writer} {
    Writer.write(text);
}
```

Effect identity is nominal. Generic arguments are part of the identity and are
checked with ordinary generic argument rules. Effect operation calls are
resolved to the nearest active handler. An effect operation without a result
returns `()`. A `noreturn` operation has result type `Never` and cannot be
resumed. An operation declared by an `error` effect transfers control to the
nearest matching `catch` boundary. Its result is represented by the enclosing
computation's error path.

An effect operation declares the capability and signature only. It does not
carry a `uses` bound. Each `func` or `control` implementation supplies its own
additional requirements, since handlers may fail or perform different effects.
For example, a buffer writer may add `Failure[BufferError]`, while a console
writer may add no failure effect. This keeps the effect interface independent
of handler-specific failure behavior.

## Effect rows

Write `Γ ⊢ e : A ! R` for an expression returning `A` and requiring the effects
in `R`. Rows are sets. Sequential and alternative paths contribute their union,
and recursive definitions are inferred to a fixed point. An explicit
`uses {E, ...}` declaration is an upper bound. Every item names an Effect
definition, optionally with its generic arguments. If omitted, the compiler infers
the effects required by the body and called computations.

Effect rows have no runtime representation. A call either resolves statically
to a handler or contributes its effect to the enclosing row. `Result` remains
an ordinary library type. Effect propagation is implicit in ordinary calls and
does not require a marker expression.

A block may be used as the protected computation in a `catch` expression. This
provides an effect boundary for a sequence of operations. The block's local
scope ends before the catch result is returned.

`std.effects.Failure[E]` is a generic error type declared with `error` and one
operation, `raise(err: E)`. Its type parameter describes the error value. The
operation participates in `uses` and transfers its error payload to `catch`.
The name `Failure` has no special compiler meaning.

## Error catches

`catch` handles declared error operations raised while evaluating its protected
expression. A clause resolves to one error operation and may bind or discard
its arguments. A private error operation may only be named by a catch clause
inside the module that declares it. `_` handles any operation not named by an
earlier clause. When the protected expression has a normal result, that is the
catch expression's result type. If it cannot complete normally, the catching
clauses determine the result type. Clause bodies must produce compatible
results when they complete normally. A clause that raises another error
contributes an error path to this calculation. A statement block's final
expression supplies its result; otherwise normal completion produces `()`.

For a generic error effect, a catch operation may omit the effect's generic
arguments. The compiler infers them from the concrete error effects required by
the protected expression. Inference succeeds when exactly one matching effect
type is required. If no matching effect or more than one matching instantiation
is available, the compiler reports an inference diagnostic. Generic arguments
declared by the operation itself follow the ordinary operation-call rules.

A clause block shares its enclosing callable and loop boundaries. An explicit
`return` exits that callable and must match its result type. `break` exits the
nearest enclosing loop or tuple expansion, and `continue` advances it. Both
require a loop target in the same callable. These paths run scope-exit cleanup
and produce no normal catch result. A nested function literal introduces its
own callable boundary under the ordinary function rules.

## Implementations and handlers

### Function values as handlers

A function literal is an ordinary function value with a function type. It can
be stored, passed, or returned under ordinary value, ownership, and lifetime
rules. Its body may be an expression or a block, and its effect requirements
follow the same inference rules as other function bodies:

```ryo
const logged_compare: func (i32, i32) bool uses {Log} =
    (a: i32, b: i32): bool uses {Log} -> {
        Log.write("compare");
        return a < b;
    };
```

An effect name cannot serve as a value type. In a handler context,
a function value may implement a matching single-operation
effect when its selected operation is an ordinary function operation. This
includes closures, ordinary named functions, type-qualified methods, and
built-in functions whose function type matches the operation. For example,
a writer handler can handle the byte-writing operation required by
`fmt.write`:

```ryo
import "std/fmt";

var formatter = fmt.Formatter.new();
fmt.write(&formatter, "formatted output\n") |> io.Stdout{};
```

The handler context determines the effect identity. The function signature is
checked against the operation after generic substitution. Control operations
cannot be implemented by function values because they require continuation-
aware control flow. A function value implements one operation, so effects
with multiple operations are ineligible for this adaptation.

The matching requirements include effects introduced by inner handler
implementations. Forwarding an operation through an instance can therefore
select an outer function value, including a closure with inferred parameter
types. All such requirements participate in the same ambiguity checks.

### Effect implementations

`instance E for T` declares how a value of named type `T` handles the
operations of effect `E`. The declaration belongs in the module defining
`E` or `T`. Two implementations must never match the same effect and target
pair. Instance blocks and their members take no visibility modifier. Each
effect or error operation is private unless marked `pub`. A private effect operation is
inaccessible outside the effect's module and can only be implemented for a
target type declared in that module.

For example, a private error operation is visible only inside its module:

```ryo
pub type NetworkError error {
    raise(code: i32);
}
```

Generic implementations bind parameters through the target, as in
`instance Read[T] for Box[T]`. An explicit parameter list immediately after
`instance` is reserved for interface instances.

The first parameter of every implementation member is its receiver. Its type
must be the implementation target type, or an accepted pointer qualification
of that type.
The remaining parameters match the effect operation declaration in order.

```ryo
type Buffer struct { data: []u8 }

instance Writer for Buffer {
    func write(self: *Buffer, bytes: []const u8) {
        // implementation
    }
}

func main() {
    var buffer: Buffer;
    emit("hello") |> buffer;
}
```

`func` implementations resume automatically with their operation result.
`control` implementations can implement a `noreturn` operation and choose how
to handle its continuation. Control-body completion and return typing are
specified in [Effect control results](semantic.md#effect-control-results).
Ordinary continuations are lexical and one-shot. A continuation for an
operation declared `suspend` may be transferred to an execution provider under
the lifetime, ownership, and one-shot rules in
[Deferred Continuations for Effect Operations](continuation-runtime.md).

An effect implementation can raise a typed error, which a caller can handle
with `catch` and use to select a boundary result:

```ryo
import { Failure } from "std/effects";

type BufferError enum { Full, }
type WriteStatus enum { Complete, Failed(BufferError), }
type Buffer struct { data: []u8 }
type Writer effect { write(bytes: []const u8) usize; }

func emit(text: []const u8) uses {Writer} {
    Writer.write(text);
}

instance Writer for Buffer {
    control write(self: *Buffer, bytes: []const u8)
        uses {Failure[BufferError]}
    {
        if bytes.len > self.data.len {
            Failure[BufferError].raise(BufferError.Full);
        }
        resume(bytes.len);
    }
}

func write_message() WriteStatus uses {Writer} {
    emit("hello");
    return WriteStatus.Complete;
}

func main() {
    var storage: [2]u8;
    var buffer = Buffer{data: storage[..]};
    let status = write_message() |> &buffer catch {
        Failure.raise(err) => WriteStatus.Failed(err)
    };
}
```

On a failure, the catch clause supplies `Failed(err)` and abandons the
remaining computation. On normal completion, `write_message` supplies
`Complete`. The caller can inspect the result using ordinary enum matching.
This pattern composes effects, error operations, and `catch`.

### Handler pipelines

`body |> provider` installs a handler around the computation on its left.
Operations in that computation select the nearest active handler that
implements their effect. Provider values follow ordinary lifetime and
ownership rules.

Pipelines associate left to right. `body |> A |> B` means
`(body |> A) |> B`, so `A` is the inner handler. While a selected handler
runs, its own installation is masked for that effect. If it emits the effect
again, an outer handler can handle it. A handler that does not forward an
operation consumes it, so chaining handlers alone does not send every
operation to every handler.

```ryo
import "std/fmt";
import "std/iter";

func main() {
    let values = [_]u32{1, 2, 3};
    values.iterate()
        |> (v) -> iter.Yield.emit(v * 2)
        |> (v) -> fmt.print("{}\n", v);
    // prints 2, 4, and 6
}
```

The first handler doubles each emitted value and forwards it. The outer
handler prints the transformed value. The computation's result follows the
[handler result and continuation rules](semantic.md#effect-control-results).

A following `|>` or `catch` ends an unparenthesized closure expression body.
The example therefore has two handlers around `values.iterate()`. A
parenthesized body and a block body both allow an internal pipeline.

```ryo
values.iterate()
    |> (v) -> (iter.Yield.emit(v * 2) |> (value) -> fmt.print("{}\n", value));

values.iterate() |> (v) -> {
    iter.Yield.emit(v * 2) |> (value) -> fmt.print("{}\n", value);
};
```

In the first example, provider expressions are evaluated once, from outermost
to innermost, before iteration begins. In these two alternatives, the printing
handler is installed inside each invocation of the transforming closure.
An expression body returns its expression's value. A block body requires an
explicit `return` to return a value other than `()`.

A trailing `catch` protects the whole pipeline, including errors raised by
handlers. Parenthesize the closure body to keep a `catch` inside the closure.
The complete grouping rules are specified in
[Expressions](syntax.md#5-expressions).

The provider's handled effect labels are removed from the body's required
row. Requirements introduced while evaluating the provider or a handler remain
in the outer row unless another active handler resolves them.

## Type checking and lowering

Effect requirements are checked after generic substitution and interface
dispatch. A provider must implement every operation exactly once with matching
parameter, receiver, result, and generic signatures. The type checker owns
effect inference and bounds. HIR stores the single `uses_bounds` row, and later
lowering consumes that result without reinterpreting source syntax.

Effect inference records dependencies when checking calls and function values.
Subsequent iterations visit callees before callers and publish each checked row
within the iteration. Recursive dependencies continue to a fixed point, and
convergence compares against the rows at the start of the iteration. Dependency
discovery uses resolved semantic targets and remains within type checking.

After monomorphization, MIR computes the operations that can escape each
function. The analysis reaches a fixed point across direct calls and handler
dependencies. It matches the concrete effect, operation and generic arguments.
A catch removes only the operations it covers. Handler selection masks the
chosen installation of that effect while keeping outer providers and sibling
effects available. Calls through function values and external functions retain
their checked effect bounds when the individual operations are unknown.
When MIR proves that a function value has one non-escaping target, it reuses
that target's complete operation-sensitive requirement summary. This keeps
generic operation arguments and provider identity available to later
specialization without changing the checked function type.

A direct implementation returns the input of a tail `resume`. Every normal
return must forward the continuation result unchanged. Same-block copies
through private local storage preserve that result. Taking the address of
handler-owned storage, creating a capturing closure, or leaving a pending
cleanup requires retaining the handler frame. An address into a caller-owned
object can survive the handler. The suspension check applies to the selected
operation, so a synchronous operation may be specialized even when another
operation of that effect declares `suspend`.

MIR specializes direct calls with explicit provider parameters. The cache key
includes masking depth and which operations share a receiver. Recursive calls
can reuse the same specialization. Repeated installations that would grow the
environment without bound leave deeper forwarding dynamic. A direct operation
must resolve all ordinary effects introduced by its implementation, including
those of forwarded operations. An adapter that forwards its arguments and
result unchanged can call the underlying effect-free implementation directly.

Deferred calls use the [exit-time environment](defer.md#call-and-effect-environment).
MIR specializes each cleanup invocation after proving that the invocation
cannot transfer control to an ordinary handler outside its exit environment.
Unrelated suspending operations in the body do not block this proof. The saved
receiver is the value already evaluated for the installation. All exits share
its argument slot.

MIR recomputes escaping requirements after specialization and removes a
boundary only when all reachable calls and operations within it complete
synchronously under their path's concrete provider environment and a normal
completion value exists. Unreachable blocks do not keep a handler frame alive.
Source-level `uses` bounds and function types stay unchanged. A function
value's calling convention follows its checked type. The backend adapts
internal effect state at that boundary.

Error operations are non-resumable. A concrete operation transfers its typed
payload directly to the nearest matching catch or outward through an enclosing
ordinary effect boundary. Calls that can propagate an error carry an explicit
success-or-error result in the internal calling convention. This result does
not change the source function type or the rules for `uses` and `catch`.
Ordinary effect resumption retains its continuation semantics, including when
the resumed computation later raises an error.

Catch clauses use the shared [lexical block and cleanup
contracts](compiler-design.md#lexical-blocks-and-cleanup). Their bodies remain
local blocks in the enclosing function and access its original variable storage.
Error lowering routes failures to these blocks. The LLVM backend receives
ordinary calls, branches, and returns.

## Diagnostics and boundaries

The process entry calls the root `main` under a generated wildcard `catch`.
The root `main` may declare an explicit `uses` upper bound, which is checked by
the same rules as any other function. Normal completion returns exit status 0.
An escaping error follows the usual
[defer cleanup rules](defer.md) and returns status 1. Source calls to `main`,
including recursive calls, propagate its declared or inferred effects to their
caller.

Ordinary effects escaping the root `main` are compile-time errors. Global
initializers and C exports must handle all effects, including errors.
