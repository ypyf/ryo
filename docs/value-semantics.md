# Value Semantics and Parameter Passing

This specification defines how Ryo values are copied and how callable
parameters and results behave. It separates these source-language rules from
the compiler's physical representation and calling convention.

## Value model

Every expression that produces a value has a type and denotes a value of that
type. Initialization, assignment, argument passing, return, and ordinary
pattern binding transfer that value by copy. A copy does not itself consume
or invalidate its source binding; the ordinary scope and lifetime rules still
apply. Ryo has no source-level move operation, implicit ownership transfer,
or user-defined copy constructor.

Copying an aggregate copies its stored components according to their types:

- A structure copies its fields.
- An enum copies its active variant and payload.
- A fixed-size array copies its elements into the destination value.
- A pointer copies its address; a slice copies its pointer and length.

These are value copies, not necessarily deep copies of reachable storage.
Pointer and slice copies preserve sharing and aliasing of the referenced
objects or elements. Mutating shared storage through a writable pointer or
slice remains observable through other aliases. The ordinary mutability,
initialization, validity, and lifetime rules continue to apply. Copying a
pointer or slice does not allocate or duplicate the referenced storage.
Copying an aggregate containing pointers or slices copies those components
according to their respective value semantics, without duplicating their
referenced storage. Storage for the copied value itself is a separate concern.
None of these copies extends the lifetime of referenced storage or transfers
ownership. See [Pointers and Slices](pointers-and-slices.md) and
[Fixed-Size Arrays](fixed-arrays.md) for their detailed rules.

The wildcard payload pattern `_` is a deliberate exception to binding: it
matches without introducing a local value. Its behavior is specified in
[Type System](semantic.md).

## Callable parameters and results

An ordinary parameter has value semantics. Its declared type specifies the
value accepted by the function or method; it does not select a physical
parameter-passing mode. Assigning to a parameter or mutating its inline value
does not mutate the caller's separate value. An explicit pointer or slice
parameter is itself copied by value and may provide access to shared storage
under its declared type and access qualification.

```ryo
type Pair struct { first: i32, second: i32 }

func edit(value: Pair) {
    value.first = 99;
}

func example() i32 {
    original := Pair{first: 1, second: 2};
    edit(original);
    return original.first; // 1, regardless of the physical calling convention
}
```

Method receivers follow the same rule as other parameters. A value receiver
receives a value copy. A pointer receiver receives a copied pointer and can
mutate the pointed-to object when that pointer type permits writes. Interface
method signatures, including `Eq`, describe these source values and do not
specify the machine-level argument representation.

A normal return produces a value under the same transfer rules. Returning a
pointer, slice, or aggregate containing them may preserve aliases to other
storage; it does not extend that storage's lifetime. A function result and an
argument are never implicitly converted into a reference parameter mode.

Source evaluation order and control-flow behavior are independent of physical
argument placement. Calls evaluate their arguments according to the ordinary
call rules. Deferred calls save evaluated argument values according to these
same rules at registration time; see [Defer](defer.md).

## Address identity and lifetime

Taking `&value` addresses the parameter's own location, as specified by
[Pointers and Slices](pointers-and-slices.md#pointers). When an address is
observable, the implementation must preserve the address identity and
independence required by the specified copy semantics. It must not expose
the same storage as two distinct copied values when a legal program can
distinguish their addresses. Existing allowances for zero-sized objects still
apply; value copying does not impose additional address uniqueness on them.

For example, the following comparison must return `false`:

```ryo
type Large struct { items: [8]i64 }

func inspect(value: Large, original: *const Large) bool {
    return &value == original;
}

func inspect_copy() bool {
    original := Large{items: [8]i64{0, 0, 0, 0, 0, 0, 0, 0}};
    return inspect(original, &original);
}
```

Both objects are live during `inspect`, and pointer comparison observes their
distinct addresses. An indirect ABI argument may identify storage for the
parameter copy, but cannot expose the caller's `original` as that copy.

Addresses may be passed or stored subject to ordinary pointer rules; doing so
does not extend the lifetime of a parameter, local, or referenced object.
Returning a slice of a local array does not keep the array alive, regardless
of where the ABI places the result. Validity after storage lifetime ends,
including the restrictions on slice use, is defined by
[Pointers and Slices](pointers-and-slices.md). Native callees may also observe
addresses supplied under their [external contract](external-functions.md);
an optimizer cannot assume that such an address is unobserved merely because
the native body is unavailable. The optional `-check-unsafe` analysis does not
change the source value model or grant additional optimization freedoms; see
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).

## Flexible physical representation

The compiler may choose direct register or stack values, indirect ABI
arguments, caller-provided temporary storage, copy elimination, in-place
construction, physical moves, or storage reuse. These choices may vary by
target, type, call site, and optimization level. They are implementation
strategies only: an indirect ABI address does not turn a source parameter
into a pointer or a by-reference parameter.

Sharing caller storage with a callee is valid only when no legal program
context can observe behavior that differs
from the specified value transfer. A physical move may reuse or overwrite
storage only when no legal later observation can distinguish it from the
specified copy. It must preserve both the independence of copied values and
the alias relationships established by their components: it cannot merge
independent values or duplicate storage that their pointers or slices must
continue to share. It does not introduce source-level consumption or make
the source unusable. Likewise, storage reuse and copy elimination must respect values retained
across effect suspension and resumption.

Ryo does not promise that every copy is eliminated or that its internal ABI is
stable across targets or compiler versions. The boundary between the internal
convention and target-specific ABI is described in
[Compiler Design](compiler-design.md#backend-boundary).
Native declarations instead obey their explicit boundary contract in
[External Functions](external-functions.md).

The implementation must preserve the observable behavior of the abstract
value model. Physical representation, parameter placement, and storage
management must not introduce observable differences in value independence,
address identity, aliasing, mutation, evaluation order, lifetime, or program
effects, within the guarantees of the corresponding language rules.

## Scope and current callable features

Ryo currently has no closure capture of local variables: function values do
not capture lexical storage. Any future feature that captures values must
specify how captured values and their lifetimes behave under this value model;
indirect representation alone cannot imply a borrow, shared mutable capture,
or lifetime extension.

Ryo has no general implicit ownership, borrowing, reference-parameter, or
copy-customization mechanism. Explicit pointers and slices express access to
other storage. Their semantics are language-visible and remain distinct from
hidden indirection used by an internal calling convention.
