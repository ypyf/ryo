# Ryo Undefined Behavior and Compiler Optimization

This document defines Ryo undefined behavior, compiler handling, and LLVM
optimization constraints. The language has no assembly, reflection, concurrent
tasks, channels, or maps. Global storage and initialization are defined
in [Global variables](semantic.md#global-variables), and fixed arrays in
[Fixed-Size Arrays](fixed-arrays.md). Pointer and slice semantics
are defined in [Pointers and Slices](pointers-and-slices.md); native symbol
declarations are defined in [External Functions](external-functions.md), and
alignment declarations and `align_cast` are defined in [Ryo Alignment](alignment.md).

## 1. Behavior Categories

Ryo classifies execution into four categories:

1. **Defined behavior:** the specification defines values, evaluation order, and observable effects.
2. **Compile-time error:** the program violates a static rule. The compiler rejects it and emits no LLVM IR, object file, or executable.
3. **Runtime-fatal termination:** the runtime immediately terminates the process. Runtime-fatal conditions include Heap allocation failure and any other failure that the runtime cannot report through the language-level panic behavior.
4. **Undefined behavior:** execution performs an operation listed in Section 3. The compiler need not preserve a result, order, termination mode, or memory effect for that execution and may optimize under the assumption that defined behavior holds.

A compile-time error is not undefined behavior. Type checking runs in every
compiler mode. `-check-unsafe` controls pointer-access proof requirements and
requires reads of locals and subobjects to be proven initialized or checked at
runtime.

## 1.1 Safety Levels

The default compiler mode guarantees type validity. It does not guarantee the
preconditions of a pointer operation that it cannot prove; violating such
a precondition is undefined behavior.

`-check-unsafe` accepts a pointer operation only after proving target
validity, layout, alignment, initialization, and access compatibility. For
local initialization, the compiler may prove a read safe statically or insert
a runtime check when it cannot. A failed runtime check terminates execution
with a runtime-fatal error. The option does not alter source-level pointer or
initialization rules.

`align_cast(pointer)` has an alignment precondition. Its target pointer type is
inferred from the surrounding expression. In default mode, a
non-null operand must satisfy `pointer_alignment(result)` or the execution
has undefined behavior. In `-check-unsafe` mode, the compiler must statically
prove that condition or insert a runtime check before the result is used for an
access. The check covers the pointer address only. It does not establish an
object, type compatibility, lifetime, initialization, range, or writability.
Null operands and a zero pointer alignment guarantee pass this alignment check, while a
later dereference remains subject to the ordinary pointer rules.

Ryo source execution is sequential and has no concurrent execution primitive.
An external implementation must respect the synchronous Ryo invocation and
object-access contracts when it calls back or accesses Ryo storage. External
code does not introduce a Ryo synchronization or concurrent-callback guarantee.

## 2. Defined-Behavior Boundaries

### 2.1 Value Representation

Fixed-width integer primitives use the signedness and width specified by their
definitions. `bool` has only `true` and `false`. The zero-tuple type has only
the value `()`. After type checking, reading, copying, and comparing these
values have defined results.

Floating-point representations, nontrapping arithmetic, and checked numeric
conversions follow [Floating-Point Types](floating-point.md). NaNs, infinities,
and signed zeros are valid values, not invalid runtime representations.

An enum exposes only its active logical variant and payload. Construction,
assignment, and `switch` process only that active payload. Source code cannot
access an inactive payload.

### 2.2 Local Initialization

`var name: Type` creates a local with storage and a known type, but leaves its
value uninitialized. `var name = expression` and `let name = expression`
initialize the local only after
the initializer completes normally. The alternate spelling
`name := expression` has the same initialization behavior because it is
defined to be equivalent to that form.
`var name: Type = expression` also initializes the local after its initializer
completes normally. `let` requires an initializer and prevents later
assignment, while `var` and `:=` remain mutable.
Assignment to a whole local initializes it only after the destination and
right-hand side have been evaluated and the write occurs. For a structure
local, assigning one field initializes
that field without initializing its siblings. Nested field assignments
initialize only the designated subobject. An enum is initialized as a whole
value; inactive variant payloads are not independently addressable fields. A
whole-structure read requires all of its fields to be initialized.
The same rule applies to arrays: assigning `a[i]` initializes only the
selected element, and reading an uninitialized element is undefined behavior.

Reading an uninitialized local or subobject is undefined behavior. This
includes using its value in an expression, returning an element, or passing an
uninitialized element as an argument. Copying a partially initialized aggregate
preserves its initialization state; it does not read the uninitialized elements.
Returning, assigning, or passing a partially initialized aggregate as a whole
also preserves that state. A later field or element access remains subject to
the initialization requirement.
Merely forming
an assignable location, such as the destination `x.name`, does not read the
old value of that location. An operation that reads the old value, such as
`x.count = x.count + 1`, is undefined if `x.count` was not initialized.

At a control-flow merge, a local or subobject is statically known initialized
only if it is initialized on every reachable incoming path. Initialization
on only some branches does not establish initialization after the merge.
Only reachable incoming paths that continue past the merge contribute; paths
that return, break, continue, or otherwise do not reach it are excluded. The
same rule applies to loop exits and back edges; a loop body may execute zero
times unless its control flow proves otherwise. In default mode, violating an
initialization requirement is undefined behavior. In `-check-unsafe` mode,
the compiler must prove each read initialized or insert a runtime check; a
failed check causes runtime-fatal termination. The compiler may eliminate a
check when dataflow proves initialization, and need not allocate a runtime
flag for every local or field.

### 2.3 Allocation

Allocation-specific validity, release, zero-allocation, and failure rules are
defined in [Allocation](allocation.md). Those rules are observable
when applying the optimization constraints below; allocation and release
occur only when the source-level APIs are explicitly invoked.

`panic()` is defined non-returning termination. It terminates immediately.
Optimization preserves this behavior.

Integer division and remainder by zero, negative runtime shift counts,
out-of-bounds element indexing detected in `-check-unsafe` mode, explicit
`panic()`, and serious runtime corruption detected by the runtime use this
panic behavior. Stack exhaustion and invalid memory access follow the
detection boundary defined in [Panic and Diagnostics](panic-and-diagnostics.md).

Output produced by `fmt.print` is observable. Its failure and termination rules
are defined by `std/io` writer operations.

A memory leak is defined behavior. A leak does not make any subsequent access
to its storage valid.

## 3. Closed List of Undefined Behavior

The language has only the following undefined behavior. Any source operation not listed here is not undefined behavior; a violation of a static rule is a compile-time error.

### 3.1 Invalid Pointer Access

Computing a pointer offset outside the live range through one past its end
is undefined behavior even if the result is never dereferenced. The same
applies to a null or expired base and to address overflow or underflow.
Dereferencing a one-past, misaligned, out-of-range or expired pointer is
undefined behavior. See [Addresses and pointer arithmetic](pointers-and-slices.md#addresses-and-pointer-arithmetic).

Pointer access, slice construction, or range slicing that violates the validity, layout,
alignment, initialization, provenance, region-size, or lifetime requirements
in [Pointers and Slices](pointers-and-slices.md) is undefined behavior. An
array or slice element index outside its bounds is also undefined behavior in
the default mode. In `-check-unsafe` mode, the compiler must prove the index is
valid or insert a runtime bounds check whose failure invokes `panic()`. Invalid
range bounds are undefined behavior in the default mode. In `-check-unsafe`
mode, the compiler must prove the range is valid or insert a runtime check
whose failure invokes `panic()`. This includes using a slice after the
lifetime of its backing region has ended.

An `align_cast` whose non-null operand does not satisfy
`pointer_alignment(result)` is included in this rule in default mode. The
`-check-unsafe` check for `align_cast` verifies only that address condition and
does not turn an invalid or absent object into a valid `T` object.

### 3.2 Corrupt Runtime Representation

The following states can arise only from the runtime, compiler-generated code, or code that crosses the Ryo ABI. Executing with such a state is undefined behavior:

- an enum physical encoding cannot decode to a legal logical variant;
- the decoded payload does not satisfy the layout or initialization requirements of that logical variant;
- a structure layout, field offset, or alignment disagrees with the current compilation unit;
- a runtime allocation or release entry receives arguments outside the internal calling convention.

Valid Ryo source code cannot construct these states. Compiler-generated value
construction and enum operations produce valid representations.

### 3.3 Calls Across the Language Boundary

Calling an external symbol through a declaration that disagrees with its
native signature, or an external implementation violating its declared value
or effect contract, produces undefined behavior. The compiler rejects a
mismatch it can establish statically. Calling an ordinary Ryo function from
external code, fabricating an Ryo argument, or modifying Ryo storage must also
respect the compiler-generated internal calling convention and object rules.
An `extern` declaration does not export ordinary Ryo functions or automatically
adapt native callbacks. See [External Functions](external-functions.md).
The floating-point environment and format-matching requirements for native
calls are part of this contract; see
[Target support and native calls](floating-point.md#target-support-and-native-calls).

### 3.4 Invalid Allocation and Release

Calling `Alloc.alloc` or `Alloc.free` in violation of the input requirements
in [Allocation: Alloc Effect](allocation.md#alloc-effect) is undefined behavior.
Access to released storage is covered by [Invalid Pointer Access](#31-invalid-pointer-access).
Defined wrapper behavior is specified in
[Standard Library Allocation API](allocation.md#standard-library-allocation-api),
and native allocation-failure behavior in [Runtime: Allocation](runtime.md#allocation).

### 3.5 Uninitialized Reads

Reading a local or aggregate subobject before it has been initialized is
undefined behavior. This includes reads reached after control-flow merges
where initialization occurred on only some incoming paths. Whole-object
assignment, argument passing, and return copy an aggregate with its
initialization state and do not read its fields or elements. A later field or
element access still requires that component to be initialized. Pointer-based
reads are also subject to the object initialization requirements in
[Pointers and Slices](pointers-and-slices.md).

## 4. Not Undefined Behavior

- Initialization, assignment, argument passing, and return copy values; the
  original value remains usable under its ordinary lifetime requirements.
- An invalid, missing, or duplicate `switch` variant is a compile-time error.
- Failure of a valid nonzero `Alloc` allocation is runtime-fatal termination.
- Stack exhaustion is a panic when detected by the runtime; otherwise its
  behavior is platform-defined.
- A memory leak is defined behavior and is not a use permission for the leaked storage.
- Integer overflow is defined two's-complement wraparound.
- Floating-point exceptional results and failed float-to-integer conversions
  have the behavior specified in [Floating-Point Types](floating-point.md),
  not undefined behavior.
- Forming a one-past pointer from the same live array is valid.
  Subtracting one pointer directly from another is a compile-time error.

## 5. `-check-unsafe` Boundary

Default mode allows a pointer operation that the compiler cannot prove safe; execution still has the Section 3 requirements, and violating one is undefined behavior.

For pointer offsets, `-check-unsafe` checks the base for null and the full
scaled address calculation for overflow or underflow. A failed check invokes
`panic()`. Raw pointers carry no length. These checks alone cannot establish
allocation bounds or the lifetime of an arbitrary address.

For each pointer dereference, `-check-unsafe` attempts to prove that the
target remains live and that type, layout, alignment, initialization, and
access requirements hold. Failure is a compile-time error in this mode.
This also applies to dereferences used only to form a location, such as `&*p`.
Conditional generic proof facts may be used only after their assumptions are
validated. Unknown facts do not constitute proofs. External calls invalidate
affected pointer facts conservatively unless a justified contract provides
more precise behavior; type checking alone does not certify a native body.

For a slice with nonzero length and non-zero-sized elements,
`-check-unsafe` must establish that its backing region remains live whenever
the slice value is used. The compiler may prove this from tracked storage
lifetimes or use a runtime liveness check when it has the required lifetime
information. A failed runtime check terminates with a runtime-fatal error. If
neither a proof nor a valid runtime check can be established, the use is a
compile-time error in this mode. Zero-length slices and slices of zero-sized
elements do not require backing storage.

For local values and aggregate subobjects, `-check-unsafe` requires every read
to be proven initialized or guarded by a runtime initialization check. The
tracked state is per readable subobject: initializing one structure field
does not initialize its siblings. An addressable location used only as a
write destination does not require an initialized old value. When a local's
address escapes, or a call or pointer write may modify it through an alias,
the compiler must update the affected initialization facts when justified or
invalidate them conservatively. A later read then needs proof or a runtime
check. Runtime checks may use flags, shadow state, or another mechanism; no
per-variable flag is required where static analysis proves safety.

For array and slice element indexing, `-check-unsafe` requires the index to be
proven in bounds or guarded by a runtime bounds check. A failed bounds check
terminates with `panic()`. Default mode does not guarantee detection of an
out-of-bounds index.

Taking the address of an uninitialized local does not itself read its value.
A later pointer read is subject to the same initialization requirement and
must be checked against the pointed-to object's state.

## 6. Optimization Principles

The compiler performs equivalent transformations on programs that pass static checking. Optimized execution preserves:

- defined expression values and observable evaluation order;
- function results and the logical variants and payloads of enums;
- object-release timing and stable addresses of live objects;
- successful `Alloc` requests and allocation-failure behavior;
- runtime-fatal conditions and their ordering;
- values read or written by valid pointer operations;
- observable output bytes, their order, and the result of output operations.

These equivalence requirements do not apply to execution with undefined behavior. The compiler may eliminate protections for invalid pointer states and may produce any result for such execution. Optimization does not change static diagnostics and runs after semantic analysis.

## 7. Permitted Optimizations

The following transformations are permitted when Section 6 remains true:

1. Constant folding and propagation for pure scalar and zero-tuple expressions, preserving wraparound and short-circuiting.
2. SSA conversion for locals that are not address-taken and have no reachable pointer path.
3. Copy propagation and dead-value elimination when the allocation result, address, and observable effects are proven irrelevant.
4. Basic-block merging, unreachable-branch elimination, and known-condition simplification.
5. Function inlining and outlining that preserve argument evaluation and return values.
6. Common-subexpression elimination for expressions with no allocation, pointer access, possible fatal termination, or observable write.
7. Loop-invariant code motion, back-edge simplification, and loop unrolling that preserve each iteration's evaluation, allocation, and control flow.
8. Memory-access merging, reordering, or removal when no valid pointer access observes a changed result.
9. Enum representation optimization through `EnumLayout`, including discriminant compression, niche encoding, payload overlap, payload relocation, and proven tag elimination. Construction, copying, `switch`, and access must use one consistent encoding for each type instance.
10. Tail-call optimization when argument and return semantics are unchanged.

No-alias optimization may use field projections only when projection-overlap analysis proves that the accesses are disjoint. A whole-object access, enum access, address-taking operation, or pointer path invalidates the corresponding disjointness proof.

## 8. Restricted and Forbidden Transformations

The following transformations require proof that defined behavior is unchanged:

- floating-point reassociation, contraction, or elimination of NaN and signed-zero
  behavior; see [Floating-point arithmetic](floating-point.md#arithmetic-and-comparisons);
- eliminating a valid allocation or releasing its storage early;
- reordering allocation and calls in a way that changes allocation failure or runtime-fatal ordering;
- treating an unproven pointer as non-aliased;
- moving a side-effecting expression across `return`, `break`, or `continue`;
- changing the logical variant or active payload. A physical discriminant may change only when `EnumLayout` encoding and decoding preserve logical semantics.

The compiler must not turn allocation failure into continued execution, turn runtime-fatal termination into normal return, or mark an unproven pointer access as statically safe.

## 9. LLVM Constraints

The compiler generates Typed HIR, Ryo MIR, and then LLVM IR. LLVM attributes such as non-null, dereferenceable, exclusive-alias, read-only, and no-side-effect are emitted only when justified by source-level proofs. Pointer parameters do not automatically receive these attributes.

LLVM verification runs before and after optimization. Generated and optimized IR retains allocation-failure paths and the control-flow behavior of explicit releases. Physical enum encoding is an implementation detail; emitted LLVM IR is not a source-level Ryo ABI promise.
LLVM IR must never encode a source-level pointer alignment requirement of zero
as an LLVM `align 0` attribute. Zero-sized Ryo types use zero required pointer
alignment, while LLVM alignment metadata is emitted only when a positive
target-supported alignment is justified by the source layout.

## 10. Acceptance Requirements

Tests cover valid and invalid pointer accesses in default mode and `-check-unsafe`, allocation failure, optimization-level changes in observable values, control flow at `return`, `break`, `continue`, and loop back edges, variant construction and access, and successful LLVM verification before and after optimization.
