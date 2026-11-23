# Ryo Undefined Behavior and Compiler Optimization

This document independently defines Ryo undefined behavior, compiler handling, and LLVM optimization constraints. The language has no external functions, assembly, reflection, concurrent tasks, channels, globals, arrays, maps, or closures. Slice semantics are defined in [Slices](slices.md).

## 1. Behavior Categories

Ryo classifies execution into four categories:

1. **Defined behavior:** the specification defines values, evaluation order, and observable effects.
2. **Compile-time error:** the program violates a static rule. The compiler rejects it and emits no LLVM IR, object file, or executable.
3. **Runtime-fatal termination:** the runtime immediately terminates the process. Runtime-fatal conditions include Heap allocation failure and any other failure that the runtime cannot report through the language-level panic behavior.
4. **Undefined behavior:** execution performs an operation listed in Section 3. The compiler need not preserve a result, order, termination mode, or memory effect for that execution and may optimize under the assumption that defined behavior holds.

A compile-time error is not undefined behavior. Type checking runs in every
compiler mode. `-check-unsafe` controls whether raw-pointer access
preconditions must be proven by the compiler.

## 1.1 Safety Levels

The default compiler mode guarantees type validity. It does not guarantee the
preconditions of a raw-pointer operation that it cannot prove; violating such
a precondition is undefined behavior.

`-check-unsafe` accepts a raw-pointer operation only after proving target
validity, layout, alignment, initialization, and access compatibility. A
program accepted in this mode has the default guarantees and the proven
raw-pointer guarantees. The option does not alter source-level pointer rules.

The language has no concurrent execution primitive. Every Ryo source execution is sequential, so a Ryo source program cannot create a data race. Runtime-internal concurrency is not observable through Ryo operations. No concurrent operation is defined.

## 2. Defined-Behavior Boundaries

### 2.1 Value Representation

Fixed-width integer primitives use the signedness and width specified by their
definitions. `bool` has only `true` and `false`. The zero-tuple type has only
the value `()`. After type checking, reading, copying, and comparing these
values have defined results.

An enum exposes only its active logical variant and payload. Construction,
assignment, and `switch` process only that active payload. Source code cannot
access an inactive payload.

### 2.3 Allocation

Allocation-specific validity, release, zero-allocation, and failure rules are
defined in [Allocation](allocation.md). Those rules are observable
when applying the optimization constraints below; allocation and release are
explicit effect operations and are never inserted implicitly.

`panic()` is defined non-returning termination. It terminates immediately.
Optimization preserves this behavior.

Integer division and remainder by zero, checked bounds failures, explicit
`panic()`, and serious runtime corruption detected by the runtime use this
panic behavior. Stack exhaustion and invalid memory access follow the
detection boundary defined in [Panic and Diagnostics](panic-and-diagnostics.md).

Output produced by `print` is observable. Its failure and termination rules
are defined in [Print](print.md).

A memory leak is defined behavior. A leak does not make any subsequent access
to its storage valid.

## 3. Closed List of Undefined Behavior

The language has only the following undefined behavior. Any source operation not listed here is not undefined behavior; a violation of a static rule is a compile-time error.

### 3.1 Invalid Raw-Pointer Access

Reading or writing through `*T`, including `*p` and `(*p).field`, is undefined
behavior unless the pointer is non-null, correctly aligned, associated with a
live object of the required type, and the accessed bytes are within that
object. The access must occur after construction completes and before the
object's lifetime ends. A read requires an initialized, valid value
representation; a write must produce a representation permitted by the
destination type. A ZST slice element address designates no object and cannot
be dereferenced, even though an in-bounds ZST slice read or write is permitted
by [Slices](slices.md) without storage access.

An address obtained by `&x` can access that object only while it remains alive.
Copying, passing, and returning a pointer do not extend object or allocation
lifetime. `&*p` evaluates a dereference and has these same validity
requirements; it is not a way to validate or normalize a pointer.

### 3.2 Corrupt Runtime Representation

The following states can arise only from the runtime, compiler-generated code, or code that crosses the Ryo ABI. Executing with such a state is undefined behavior:

- an enum physical encoding cannot decode to a legal logical variant;
- the decoded payload does not satisfy the layout or initialization requirements of that logical variant;
- a structure layout, field offset, or alignment disagrees with the current compilation unit;
- a runtime allocation or release entry receives arguments outside the internal calling convention.

Valid Ryo source code cannot construct these states. Compiler-generated value
construction and enum operations produce valid representations.

### 3.3 Calls Across the Language Boundary

Calling an Ryo function from external code, fabricating an Ryo argument, or modifying Ryo object storage while violating the compiler-generated internal calling convention produces undefined behavior. The language defines no external declarations or FFI, so such calls are not valid Ryo source programs.

## 4. Not Undefined Behavior

- Accessing a moved value is a compile-time error.
- An invalid, missing, or duplicate `switch` variant is a compile-time error.
- Failure of a valid nonzero `Alloc` allocation is runtime-fatal termination.
- Stack exhaustion is a panic when detected by the runtime; otherwise its
  behavior is platform-defined.
- A memory leak is defined behavior and is not a use permission for the leaked storage.
- Integer overflow is defined two's-complement wraparound.
- Raw-pointer arithmetic and pointer subtraction are compile-time errors.

## 5. `-check-unsafe` Boundary

Default mode allows a raw-pointer operation that the compiler cannot prove safe; execution still has the Section 3 requirements, and violating one is undefined behavior.

For each raw-pointer dereference, `-check-unsafe` attempts to prove that the
target remains live and that type, layout, alignment, initialization, and
access requirements hold. Failure is a compile-time error in this mode.

## 6. Optimization Principles

The compiler performs equivalent transformations on programs that pass static checking. Optimized execution preserves:

- defined expression values and observable evaluation order;
- function results and the logical variants and payloads of enums;
- object-release timing and stable addresses of live objects;
- successful `Alloc` requests and allocation-failure behavior;
- runtime-fatal conditions and their ordering;
- values read or written by valid raw-pointer operations;
- observable output bytes, their order, and the result of output operations.

These equivalence requirements do not apply to execution with undefined behavior. The compiler may eliminate protections for invalid raw-pointer states and may produce any result for such execution. Optimization does not change static diagnostics and runs after semantic analysis.

## 7. Permitted Optimizations

The following transformations are permitted when Section 6 remains true:

1. Constant folding and propagation for pure scalar and zero-tuple expressions, preserving wraparound and short-circuiting.
2. SSA conversion for locals that are not address-taken and have no reachable raw-pointer path.
3. Copy propagation and dead-value elimination when the allocation result, address, and observable effects are proven irrelevant.
4. Basic-block merging, unreachable-branch elimination, and known-condition simplification.
5. Function inlining and outlining that preserve argument evaluation and return values.
6. Common-subexpression elimination for expressions with no allocation, raw-pointer access, possible fatal termination, or observable write.
7. Loop-invariant code motion, back-edge simplification, and loop unrolling that preserve each iteration's evaluation, allocation, and control flow.
8. Memory-access merging, reordering, or removal when no valid raw-pointer access observes a changed result.
9. Enum representation optimization through `EnumLayout`, including discriminant compression, niche encoding, payload overlap, payload relocation, and proven tag elimination. Construction, copying, `switch`, and access must use one consistent encoding for each type instance.
10. Tail-call optimization when argument and return semantics are unchanged.

No-alias optimization may use field projections only when projection-overlap analysis proves that the accesses are disjoint. A whole-object access, enum access, address-taking operation, or raw-pointer path invalidates the corresponding disjointness proof.

## 8. Restricted and Forbidden Transformations

The following transformations require proof that defined behavior is unchanged:

- eliminating a valid allocation or releasing its storage early;
- reordering allocation and calls in a way that changes allocation failure or runtime-fatal ordering;
- treating an unproven raw pointer as non-aliased;
- moving a side-effecting expression across `return`, `break`, or `continue`;
- changing the logical variant or active payload. A physical discriminant may change only when `EnumLayout` encoding and decoding preserve logical semantics.

The compiler must not turn allocation failure into continued execution, turn runtime-fatal termination into normal return, or mark an unproven raw-pointer access as statically safe.

## 9. LLVM Constraints

The compiler generates Typed HIR, Ryo MIR, and then LLVM IR. LLVM attributes such as non-null, dereferenceable, exclusive-alias, read-only, and no-side-effect are emitted only when justified by source-level proofs. Raw-pointer parameters do not automatically receive these attributes.

LLVM verification runs before and after optimization. Generated and optimized IR retains allocation-failure paths and the control-flow behavior of explicit releases. Physical enum encoding is an implementation detail; emitted LLVM IR is not a source-level Ryo ABI promise.

## 10. Acceptance Requirements

Tests cover valid and invalid raw-pointer accesses in default mode and `-check-unsafe`, allocation failure, optimization-level changes in observable values, control flow at `return`, `break`, `continue`, and loop back edges, variant construction and access, and successful LLVM verification before and after optimization.
