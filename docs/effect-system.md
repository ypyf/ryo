# Ryo Effect System

Ryo effects are user-declared operations with lexical handlers. A computation
has an ordinary result and a required effect row. There is one effect row,
`uses`. Errors can be represented by ordinary effects, including the standard
library's `std.effects.Failure[E]`. The compiler does not classify effects by
name and there is no separate error row or error-handling syntax.

## Declarations and calls

```ryo
type Writer effect {
    write(bytes: []const u8);
}

func emit(text: []const u8) uses [Writer] {
    Writer.write(text);
}
```

Effect identity is nominal. Generic arguments are part of the identity and are
checked with ordinary generic argument rules. Operation calls are resolved to
the nearest active handler. An operation without a result returns `()`. A
`noreturn` operation has result type `Never` and cannot be resumed.

## Effect rows

Write `Γ ⊢ e : A ! R` for an expression returning `A` and requiring the effects
in `R`. Rows are sets. Sequential and alternative paths contribute their union,
and recursive definitions are inferred to a fixed point. An explicit
`uses [E, ...]` declaration is an upper bound. If omitted, the compiler infers
the effects required by the body and called computations.

Effect rows have no runtime representation. A call either resolves statically
to a handler or contributes its effect to the enclosing row. `Result` remains
an ordinary library type. Effect propagation is implicit in ordinary calls and
does not require a marker expression.

`std.effects.Failure[E]` is an ordinary generic effect with one operation,
`raise(err: E) noreturn`. Its type parameter describes the error value. It
propagates through `uses` and is handled through the same provider rules as any
other effect. The operation name and the `noreturn` result do not add special
error semantics.

## Error catches

`catch` handles declared error operations raised while evaluating its protected
expression. A clause resolves to one error operation and may bind or discard
its arguments. `_` handles any operation not named by an earlier clause. When
the protected expression has a normal result, that is the catch expression's
result type. If it cannot complete normally, the catching clauses determine
the result type. Clause bodies must produce compatible results when they
complete normally. A statement block's final expression supplies its result;
otherwise normal completion produces `()`.

## Implementations and handlers

An implementation binds an effect to an ordinary value type.

```ryo
type Buffer struct { data: []u8 }

effect Writer for Buffer {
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
The continuation is lexical, one-shot, and cannot escape its handler scope.

An error-producing handler can raise a typed failure, then a caller can handle
it with another ordinary provider and choose the boundary result:

```ryo
type BufferError enum { Full, }
type WriteStatus enum { Complete, Failed(BufferError), }
type Capture struct {}

effect Failure[BufferError] for Capture {
    control raise(self: Self, err: BufferError) {
        return WriteStatus.Failed(err);
    }
}

effect Writer for Buffer {
    control write(self: *Buffer, bytes: []const u8)
        uses [Failure[BufferError]]
    {
        if bytes.len > self.data.len {
            Failure[BufferError].raise(BufferError.Full);
        }
        resume();
    }
}

func write_message() WriteStatus uses [Writer] {
    emit("hello");
    return WriteStatus.Complete;
}

status := write_message() |> buffer |> Capture{};
```

On a failure, `Capture` abandons the remaining computation and supplies
`Failed(err)`. On normal completion, `write_message` supplies `Complete`. The
caller can inspect the result using ordinary enum matching. This pattern is
composed from effects, `noreturn`, and control handlers.

For `body |> provider`, the provider's effect labels are removed from the
body's required row. Requirements introduced while evaluating the provider or
a handler remain in the outer row. Pipeline nesting is specified in
[Expressions](syntax.md#5-expressions). Provider values are ordinary values
and have ordinary lifetime and ownership rules.

## Type checking and lowering

Effect requirements are checked after generic substitution and interface
dispatch. A provider must implement every operation exactly once with matching
parameter, receiver, result, and generic signatures. The type checker owns
effect inference and bounds. HIR stores the single `uses_bounds` row, and later
lowering consumes that result without reinterpreting source syntax.

Handlers and statically resolved operations are lowered to direct calls and
explicit control flow. Pure calls and handlers that immediately resume carry
no implicit effect context. A continuation is materialized only when non-tail
resumption or live cleanup requires it.

## Diagnostics and boundaries

An unhandled effect at program entry, global initialization, or a C boundary is
a compile-time diagnostic. Diagnostics identify the operation and the
enclosing `uses` bound. Libraries may define effects for failure, logging,
cancellation, or any other control behavior.
