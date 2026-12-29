# Iteration

Ryo uses one traversal protocol for strings, arrays, slices, vectors, maps, and
user-defined collections. The protocol is provided by `std/iter`.

```ryo
pub type Yield[T] effect {
    pub emit(value: T);
}

pub type Iterable[T] interface {
    pub iterate(self) uses {Yield[T]};
}
```

Iteration in Ryo is an effect. An iterable does not need to know what happens
to the values it produces. It emits them, and the consumer decides what to do
by handling the effect.

```ryo
import "std/fmt";
import "std/iter";

type Sum struct {
    total: u64,
}

instance iter.Yield[u32] for Sum {
    func emit(self: *Self, value: u32) {
        self.total += u64(value);
    }
}

func main() {
    let values = [3]u32{1, 2, 3};
    var sum = Sum{total: 0};

    values.iterate() |> sum;
    // sum.total == 6

    values.iterate() |> (v) -> fmt.print("{}\n", v);
    // prints 1, 2, and 3
}
```

The same iterable can be handled in different ways. Here the first handler
accumulates a sum, while the closure handles each emitted value by printing it.
The iterable only emits values and does not need to know which handler is used.

Handlers can also transform and forward values to another handler.

```ryo
let values = [_]u32{1, 2, 3};
values.iterate()
    |> (v) -> iter.Yield.emit(v * 2)
    |> (v) -> fmt.print("{}\n", v);
// prints 2, 4, and 6
```

The first handler doubles each value and emits it again. The next handler
prints the transformed values. The iterable remains unchanged.

An `Iterable[T]` instance produces zero or more values of type `T` by calling
`Yield[T].emit`. The producer owns its traversal state in local variables, so a
source value remains reusable and independent traversals do not share a
cursor. The producer must emit values in its documented order and must not emit
after its `iterate` call completes.

`Iterable[T]` is a compile-time interface constraint. It is not a runtime
object and does not prescribe a representation for traversal state. The
`Yield[T]` effect is the common element-delivery mechanism. A consumer installs
a handler for `Yield[T]`, and the handler decides what to do with each value.

There is no separate iterator object or traversal protocol to learn. An
iterator is an effectful computation.

An implementation may require additional effects only when those effects are
included in the interface method's bound. Traversal of a type that maintains a
valid representation should keep ordinary success-path requirements empty
apart from `Yield[T]`. Errors from a checked source are raised before or during
`iterate` through its declared error effect and follow ordinary error
propagation rules.

When the concrete iterable and `Yield[T]` handler are statically known, the
compiler specializes the interface call and the effect handler together. The
optimized form is a direct loop with the handler body at the emission site. It
does not require an interface object, effect context, continuation, or element
buffer. Dynamic calls retain the general effect dispatch semantics.

The source remains valid while `iterate` executes. An implementation must not
retain borrowed source storage after the call returns. A handler may stop
consuming values through ordinary structured control flow, which also runs
the producer's deferred cleanup according to the normal effect rules.
