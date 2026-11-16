# Ryo Undefined Behavior and Compiler Optimization

This document independently defines Ryo undefined behavior, compiler handling, and LLVM optimization constraints. The language has no external functions, assembly, reflection, concurrent tasks, channels, globals, arrays, slices, maps, or closures.

## 1. Behavior Categories

Ryo classifies execution into four categories:

1. **Defined behavior:** the specification defines values, evaluation order, cleanup order, and observable effects.
2. **Compile-time error:** the program violates a static rule. The compiler rejects it and emits no LLVM IR, object file, or executable.
3. **Runtime-fatal termination:** the runtime immediately terminates the process without pending Drop. Runtime-fatal conditions include Heap allocation failure and any other failure that the runtime cannot report through the language-level panic behavior.
4. **Undefined behavior:** execution performs an operation listed in Section 3. The compiler need not preserve a result, order, termination mode, or memory effect for that execution and may optimize under the assumption that defined behavior holds.

A compile-time error is not undefined behavior. Owned, Move, Drop, Borrow dependency, type, and `&mut T` exclusivity checks run in every compiler mode. `-check-unsafe` only controls raw-pointer safety proofs.

## 1.1 Safety Levels

The default compiler mode guarantees type validity, Owner uniqueness, valid Move and Drop transitions, traceable Borrow dependencies, `&mut T` exclusivity, and cleanup order. It does not guarantee the preconditions of a raw-pointer operation that it cannot prove; violating such a precondition is undefined behavior.

`-check-unsafe` accepts a raw-pointer operation only after proving its address, target validity, layout, alignment, and access compatibility. A program accepted in this mode has the default guarantees and the proven raw-pointer guarantees. The option does not alter ownership, Borrow dependency, Drop, or `&mut T` rules.

The language has no concurrent execution primitive. Every Ryo source execution is sequential, so a Ryo source program cannot create a data race. Runtime-internal concurrency is not observable through Ryo operations. No concurrent operation is defined.

Borrow dependency inference, last-use analysis, and field projection analysis have no runtime cost. They determine which Owner and Borrow states are valid before LLVM generation. A defined execution does not retain dependency metadata after the corresponding Borrow operation ends.

## 2. Defined-Behavior Boundaries

### 2.1 Value Representation

Fixed-width integer primitives use the signedness and width specified by their
definitions. `bool` has only `true` and `false`. The zero-tuple type has only
the value `()`. After type checking, reading, copying, and comparing these
values have defined results.

An enum exposes only its active logical variant and payload. Construction,
assignment, Move, `switch`, and Drop process only that active payload. Source
code cannot access an inactive payload.

### 2.2 Owners and Borrows

Every Owned object has one valid Owner. Owner Move changes responsibility and does not change the object address; the source location becomes invalid. A moved local may be reassigned. A Dropped location cannot be reinitialized. The compiler guarantees correct Owner states, cleanup count, and cleanup order for defined behavior.

`&T` is a shared read-only Borrow. Multiple shared Borrows may coexist. `&mut T` is an exclusive mutable Borrow; it cannot overlap a shared Borrow, another mutable Borrow, or direct access to the same object. This rule is always enabled. A Borrow does not extend Owner validity. A Borrow may be stored in a field, variant, generic type instantiation, or return value only with a dependency on an Owner or Borrow that remains valid for the stored value's complete use interval. Destroying or moving a dependency source while a dependent Borrow remains live is a compile-time error.

### 2.3 Drop and Allocation

A successful `new` creates an Owned object. A nonzero-sized object has a stable Heap address. A zero-sized object has a nonzero, correctly aligned address that may be shared with other zero-sized objects; its address is not an object-identity token. The unique logical Owner destroys the object. User `Drop` runs first, Owned fields are then destroyed in reverse declaration order, and nonzero storage is released last. A defined execution performs one complete destruction sequence for each object. Creating a zero-sized object does not invoke the allocating runtime path and cannot fail as an allocation.

Allocation failure is runtime-fatal termination, not undefined behavior. It is
observable program behavior: a successful allocation continues execution, while
a failed allocation terminates the process. This remains observable even when
the allocation result is not used, so an optimization must not remove the
allocation attempt or turn its failure into continued execution. Allocation
failure runs no user Drop, field Drop, or other cleanup. Explicit `drop(x)`,
scope exit, return, `break`, and `continue` use the source-defined cleanup order.

`panic()` is defined non-returning termination. The compilation unit's panic mode determines whether pending cleanup runs: abort mode terminates immediately without cleanup; unwind mode runs cleanup in every unwound frame before uncaught termination. Optimization preserves the selected mode and its cleanup behavior.

Integer division and remainder by zero, checked bounds failures, explicit
`panic()`, and serious runtime corruption detected by the runtime use this
panic behavior. Stack exhaustion and invalid memory access follow the
detection boundary defined in [Panic and Diagnostics](panic-and-diagnostics.md).

Output produced by `print` is observable. Its failure and termination rules
are defined in [Print](print.md).

A memory leak is defined behavior. Leaked storage is not accessed through a valid Owner or Borrow, user `Drop` is not invoked for the leaked object, and the runtime may retain the storage until process termination. A leak does not make any subsequent access valid.

## 3. Closed List of Undefined Behavior

The language has only the following undefined behavior. Any source operation not listed here is not undefined behavior; a violation of a static rule is a compile-time error.

### 3.1 Invalid Raw-Pointer Dereference

Reading or writing `(*p).field` through `*T` is undefined behavior when any of these conditions holds:

- `p` is not the valid nonzero, correctly aligned address of an object of type `T`;
- `p` is null, dangling, freed, or points to storage reclaimed by the runtime;
- `p` does not satisfy the required alignment;
- the target storage is too small for the field;
- the actual object type is not `T` or the field offset is not part of its layout;
- access occurs before construction completes or after destruction begins;
- access reads an uninitialized field representation;
- a write produces a representation not permitted by the field type.

`addr(x)` is valid only while the object owned by `x` is alive. For a zero-sized object, the pointer is only guaranteed to be nonzero and correctly aligned and may equal the address of another zero-sized object. Owner Move does not invalidate the address. `drop(x)`, scope cleanup, and object destruction invalidate it immediately. Copying, passing, and returning a raw pointer do not extend target validity.

### 3.2 Raw-Pointer Access Conflicts

Raw-pointer access that violates the `&mut T` exclusivity rule is undefined behavior. This includes:

- a raw-pointer write overlapping an active `&T` Borrow;
- a raw-pointer read or write overlapping an active `&mut T` Borrow;
- a raw-pointer write overlapping another direct access to the same object;
- bypassing an `&mut T` exclusive permission while another access path exists.

Default mode does not prove these raw-pointer conflicts; the program must satisfy them at runtime. With `-check-unsafe`, failure to prove their absence is a compile-time error.

### 3.3 Corrupt Runtime Representation

The following states can arise only from the runtime, compiler-generated code, or code that crosses the Ryo ABI. Executing with such a state is undefined behavior:

- an Owner handle is not a valid unique Owner handle;
- a Borrow handle does not point to its declared source object;
- an enum physical encoding cannot decode to a legal logical variant;
- the decoded payload does not satisfy the layout or initialization requirements of that logical variant;
- a structure layout, field offset, or alignment disagrees with the current compilation unit;
- a runtime allocation, release, or destruction entry receives arguments outside the internal calling convention.

Valid Ryo source code cannot construct these states. Compiler-generated construction, Move, Borrow, and Drop paths produce valid representations.

### 3.4 Calls Across the Language Boundary

Calling an Ryo function from external code, fabricating an Ryo argument, or modifying Ryo object storage while violating the compiler-generated internal calling convention produces undefined behavior. The language defines no external declarations or FFI, so such calls are not valid Ryo source programs.

## 4. Not Undefined Behavior

- Reading, Borrowing, Dropping, or transferring a moved value is a compile-time error.
- Overlap between `&mut T` and another access is a compile-time error.
- A Borrow that survives a `while` back edge is a compile-time error.
- Moving, dropping, or replacing a Borrow source while its Borrow is active is a compile-time error.
- An invalid, missing, or duplicate `switch` variant is a compile-time error.
- `new` allocation failure is runtime-fatal termination.
- Stack exhaustion is a panic when detected by the runtime; otherwise its
  behavior is platform-defined.
- A memory leak is defined behavior and is not a use permission for the leaked storage.
- Integer overflow is defined two's-complement wraparound.
- A function without a valid cleanup path is a compile-time error.
- Allocation, blocking, panic, task start, Owned Move, Owned Drop, raw-pointer dereference, or recursion reachable from user `Drop` is a compile-time error.

## 5. `-check-unsafe` Boundary

Default mode allows a raw-pointer operation that the compiler cannot prove safe; execution still has the Section 3 requirements, and violating one is undefined behavior. Default mode does not weaken type, Owner, Move, Drop, Borrow dependency, or `&mut T` exclusivity checks.

For each raw-pointer dereference, `-check-unsafe` proves that the address is traceable to `addr(x)` in the current function or its Copy chain, the Owner is alive, the address is stable, the layout and alignment are valid, and no active Borrow or direct access conflicts. Failure is a compile-time error. The mode does not convert raw pointers to Borrows or extend their targets' validity.

## 6. Optimization Principles

The compiler performs equivalent transformations on programs that pass static checking. Optimized execution preserves:

- defined expression values and observable evaluation order;
- function results and the logical variants and payloads of enums;
- the count and order of user `Drop` calls and the receiver fields observed by each call;
- reverse Owned-field destruction, object-release timing, and stable object addresses (with shared addresses permitted for zero-sized objects);
- `new` success and allocation-failure behavior;
- runtime-fatal conditions and their ordering;
- values read or written by valid Borrow and raw-pointer operations;
- observable output bytes, their order, and the result of output operations.

These equivalence requirements do not apply to execution with undefined behavior. The compiler may eliminate protections for invalid raw-pointer states and may produce any result for such execution. Optimization does not change static diagnostics and runs only after Owner, Borrow dependency, and Drop analysis.

## 7. Permitted Optimizations

The following transformations are permitted when Section 6 remains true:

1. Constant folding and propagation for pure scalar and zero-tuple expressions, preserving wraparound and short-circuiting.
2. SSA conversion for locals that are not address-taken and have no reachable raw-pointer path, without changing Owner state or cleanup edges.
3. Copy propagation and dead-value elimination. An Owned temporary may be removed only when its Drop, allocation result, address, and observable effects are proven irrelevant.
4. Basic-block merging, unreachable-branch elimination, known-condition simplification, and equivalent cleanup-block merging.
5. Function inlining and outlining that preserve argument evaluation, Owner transfer, Borrow interval, return transfer, and Drop order.
6. Common-subexpression elimination for expressions with no allocation, Drop, raw-pointer access, possible fatal termination, or observable write.
7. Loop-invariant code motion, back-edge simplification, and loop unrolling that preserve each iteration's evaluation, cleanup, allocation, and Borrow end point.
8. Memory-access merging, reordering, or removal for Copy fields when no active raw-pointer alias exists and `&mut T` exclusivity holds.
9. Enum representation optimization through `EnumLayout`, including discriminant compression, niche encoding, payload overlap, payload relocation, and proven tag elimination. Construction, copying, Move, `switch`, and Drop must use one consistent encoding for each type instance.
10. Tail-call optimization only when the callee receives every Owned argument, the caller has no pending Drop, all Borrows have ended, and return transfer is unchanged.

No-alias optimization may use field projections only when projection-overlap analysis proves that the accesses are disjoint. A whole-object access, enum access, address-taking operation, or raw-pointer path invalidates the corresponding disjointness proof. Last-use shortening may remove a Borrow conflict only after all reachable paths have been checked and the source Owner remains valid through the final use.

## 8. Restricted and Forbidden Transformations

The following transformations require proof that defined behavior is unchanged:

- eliminating `new` or releasing a Heap object early;
- reordering allocation and calls in a way that changes allocation failure, user Drop, or runtime-fatal ordering;
- deleting or merging user Drop calls;
- treating `&mut T` as aliased or treating an unproven raw pointer as non-aliased;
- extending or shortening a Borrow across a conflict, field access, or raw-pointer access;
- moving a side-effecting expression across `return`, `break`, `continue`, or cleanup;
- changing the logical variant or active payload. A physical discriminant may change only when `EnumLayout` encoding and decoding preserve logical semantics.

The compiler must not remove required Drop, change reverse field destruction, turn allocation failure into continued execution, turn runtime-fatal termination into normal return, or mark an unproven raw-pointer access as statically safe.

## 9. LLVM Constraints

The compiler generates Typed HIR, Ryo MIR with explicit cleanup blocks, and then LLVM IR. LLVM attributes such as non-null, dereferenceable, exclusive-alias, read-only, and no-side-effect are emitted only when justified by source-level proofs. Raw-pointer parameters do not automatically receive these attributes.

LLVM verification runs before and after optimization. Generated and optimized IR retains user Drop, automatic field Drop, allocation-failure paths, and loop-exit cleanup paths. Physical enum encoding is an implementation detail; emitted LLVM IR is not a source-level Ryo ABI promise.

## 10. Acceptance Requirements

Tests cover valid and invalid raw-pointer accesses in default mode and `-check-unsafe`, every `&mut T` conflict combination, allocation failure and normal Drop, optimization-level changes in Drop count/order and field values, cleanup at `return`, `break`, `continue`, and loop back edges, variant construction and destruction, and successful LLVM verification before and after optimization.
