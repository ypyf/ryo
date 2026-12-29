# Ryo Implementation Status

This document records compiler implementation coverage.
Normative language definitions are
contained in the domain specifications. [Compiler Design](compiler-design.md)
describes implementation organization and internal IR contracts.
An implemented subsystem does not by itself establish conformance to every
representation, analysis, or verification rule in those documents.

Repository test organization and execution are documented in
[Testing](../Tests/README.md).

## Implemented

- C++ compiler build and `ryo build`/`ryo compile`/`ryo run` command-line interface.
- Lexing, parsing, source spans, package discovery, visibility, aliases, new named types, methods, generic enum construction, and type checking.
- Explicit interface `instance I for T { ... }` declarations, including empty interfaces,
  generic target parameters, instance overlap and module authorization checks,
  prerequisite-instance validation and transitive bound propagation,
  equal-priority method owner selection, and static specialization of calls
  through interface constraints.
- Lexical-block `defer` for supported direct function, method, generic,
  effect-operation, print, and panic calls. Operands are saved at registration;
  scope exits and continuation abandonment consume pending calls in LIFO order.
  Tests cover loop exits, nested handlers, resumption, interrupted cleanup,
  argument evaluation, and panic. Function-value calls remain subject to the
  compiler's ordinary indirect-call implementation coverage.
- Module-level `var` and `let` declarations with inferred or explicit types, shared mutable or
  read-only storage, address-taking, private visibility, and qualified or named imports.
  Initializers support ordinary calls and handled effects. Regression coverage
  includes startup, forward references, direct initialization cycles, aggregate
  storage, and access across nested blocks and modules. Initialization semantics
  are defined in [Global variables](semantic.md#global-variables).
- Typed HIR construction and HIR verification.
- MIR construction with CFG blocks, Slots, typed instructions, terminators, loop edges, switch edges, and source spans.
- Compound assignment for arithmetic, bitwise, and shift operators, with one
  destination evaluation, shared binary type rules, and generic constraints.
- Effect declarations, effect inference and bounds, lexical `with` provider
  resolution, at-most-once `resume` checking, continuation lowering, and
  static handler-wrapper calls when the provider is known at the operation site.
  A normally completing handler may abandon its continuation and supply the
  `with` result. Coverage limits are recorded under
  [Effect abandonment](#effect-abandonment).
- [Process](effect-system.md#diagnostics-and-boundaries) and [test](testing.md)
  entries share generated wrappers. Generated functions have internal identities
  and do not introduce names into the source module.
- External symbol declarations and direct native calls, including the
  standard library HeapAlloc handler's private platform declarations. All
  runtime bindings use the explicit C FFI representation. Compiler-generated
  runtime calls use a separate internal runtime ABI signature table, so the
  source FFI contract and private compiler ABI remain distinct. External
  declarations have concrete signatures and no generic parameters.
- Data pointer address conversion with `usize(p)`, element offsets and
  compound pointer assignments. Checked offsets detect null bases and
  address overflow. Raw pointers carry no dynamic bounds.
- Pointer address and dereference lowering, structure and enum values, calls, returns, branches, loops, switch lowering, and LLVM module verification.
- MIR indirect roots retain evaluated pointer operands. Slice locations snapshot
  their base and apply mode-dependent bounds semantics before evaluating an
  assignment's right-hand side;
  switch scrutinees are evaluated once. Narrow unsigned indices are widened
  without sign extension before address calculation.
- Address-taken literals use expression-context lifetimes, extended by their
  initializing binding or deferred invocation. Constant initialization does not
  force static storage. Only a global binding gives its temporaries program
  lifetime. Pointer-to-array address semantics are unchanged.
- Checked HIR owns object lifetime regions; MIR Slots retain them separately
  from lexical scope identities. Fixed invocation storage is reusable across
  loop conditions and body iterations. Bound temporaries remain valid through
  synchronous continuation resumption; copying references never extends them.
- Boolean source storage uses bytes 0/1 and logical scalar values use LLVM i1.
  Empty tuple components have zero size. Structure construction evaluates
  fields in source order and places their values using the resolved field
  identities. Recursive structures through slice descriptors have finite
  layouts.
- MIR verification checks table references, external signatures, operand counts,
  unique storage roots, acyclic by-value layouts, Slot projections and pointer
  types, scope ownership, SSA dominance, definite initialization across CFG
  joins, enum construction and exhaustive dispatch. Storage writes use explicit
  initialization or assignment, including enum payload bindings.
  Continuation metadata is checked after splitting suspension points, including
  missing points, mismatched effects, and premature capture of suspension results.
- Native declarations reuse compatible symbols and diagnose incompatible LLVM
  signatures or `byval`/`sret` storage contracts, including types and alignment.
  Generic collection limits instantiation depth to 64 and total
  generated instances to 4096, with an instantiation chain in diagnostics.
- Target-selected internal ABI classification for AArch64, x86-64 SysV, and x86-64 Windows, including direct aggregates, `byval`, and `sret` returns.
- Enum layout with a discriminant and aligned payload storage.
  Opaque payload storage uses integer chunks up to eight bytes wide, with a
  chunk size that divides the payload alignment. Rounding the payload to these
  chunks consumes its existing tail padding and preserves size, alignment, and
  payload offset. This avoids byte-wise expansion of aggregate copies in LLVM
  SROA. Compiler-generated error results retain their typed payload fields.
- `print(value)` lowers through HIR, MIR, LLVM, and the stdout writer; it formats values structurally and returns `()`.

- Test reports include paths relative to the compiler invocation directory,
  test declaration lines, and precise assertion call locations. Implicit
  compiler origin metadata preserves locations through wrappers and effect
  continuations.
- `expect_eq[E, T]` delegates to ordinary `!=`. Test-only Failure Metadata
  carries the already evaluated expected and actual values to the runner.
  Ordinary builds omit this metadata.
- The build refreshes the bundled standard library before compiling/running its
  dependent compiler and test targets, so changed library sources do not require
  a separate CMake reconfiguration.

Named imports bind public types, effects, functions, variables, constants, enum
variants, and effect operations to their original symbols. Repeated import declarations contribute
independent local bindings while the compiler deduplicates module dependencies
by resolved identity. Coverage includes repeated imports, aliases, mixed
qualified and named imports, and direct member imports.

## Specified but pending implementation

The language specification now defines the `aligns` declaration modifier and
`align_cast(pointer)` in [Ryo Alignment](alignment.md), with corresponding
syntax, type-layout, pointer-safety, and C-ABI rules. These documents describe
the intended language contract. Full compiler support is still pending,
including parsing and semantic validation for every permitted declaration,
target-aware layout propagation, object-storage alignment, alignment proof
tracking, `-check-unsafe` checks, and code generation for `align_cast`.
The optimized ordinary-enum layout policy, niche selection, and explicit C ABI
enum representation described by the layout specification also require
conformance work. The currently implemented discriminant-plus-payload lowering
does not by itself provide those representation guarantees.

Existing typed-pointer alignment handling in the backend, or an IR alignment
field, does not by itself implement this contract. Until the pending work is
complete, the implementation-status claims below must not be read as support
for arbitrary `aligns` declarations or `align_cast` expressions.

## Product types and aggregate constants differences

Positional tuples are implemented as structural value types, including tuple
construction, generic use, compile-time indexing, component mutation and
addressing, aggregate constants, structural equality, and function/effect
lowering. Tuples do not cross the C ABI. Tuple destructuring, anonymous
structures, and contextual structure initialization remain unavailable. The
[Type System Specification](semantic.md#product-types) defines the planned
behavior for those product forms. Parameter packs are compile-time sequences
that lower to scalar parameters and arguments. Functions, methods, interface
methods, effect operations, and generic constants support pack declarations and
explicit expansion. Ordinary tuple values retain aggregate value semantics.

## C interoperability differences

The following parts of the C interoperability specification are not implemented:

- Foreign-thread callbacks and direct `va_list` values.
- Direct by-value support for unions, packed or over-aligned records, bitfields,
  flexible-array members, `long double`, C++ ABI types, and volatile objects.
- Explicit C ABI enum declarations and their target-specific by-value
  classifications.
- Native global/thread-local variable declarations and `offsetof` queries.
- Static/shared-library packaging for exported Ryo functions.
- Header translation, automatic native dependency discovery, and package-manager
  integration.

The C string literal restriction remains: a `c"..."` expression cannot be used
as a compile-time `const` initializer. Runtime C/ABI execution coverage is
currently native on macOS AArch64 and x86-64; Linux and Windows coverage is
limited to target emission and IR checks. See [C Interoperability](c-interop.md)
for the implemented boundary and its supported shim paths.

## Runtime and Output

- The runtime implements `ryo_rt_alloc`, `ryo_rt_release`, `ryo_rt_abort`,
  `ryo_rt_write`, floating-point print formatters, and the private error-trace
  helpers. `ryo_rt_write` reports the count accepted by one platform write and
  retries only `EINTR` on Unix. The standard library handles negative results
  and repeats short writes for `write_all`; compiler-generated diagnostics and
  failure reports use the write helper on a best-effort basis. HeapAlloc calls
  the selected platform allocation API through ordinary private external
  declarations.
  Filesystem, IO, time, and process operations bind their platform APIs from
  their owning standard-library modules. Print, panic, and unhandled error
  lowering use their specified compiler-runtime entry points.
- Panic and unhandled-error reports share an origin and call-stack layout.
  Error stacks are captured at the raising operation and survive unwinding,
  including nested errors caught during deferred cleanup. Compact snapshots
  use static source references and native addresses, two thread-local slots,
  and OS-mapped pages for deeper nesting. Restoration copies no snapshots and
  storage has no `malloc` or `free` dependency. Propagation sites
  do not become stack frames. Profiles with retained debug information emit
  function names and source line tables. Traces map active Ryo frames to source
  locations and hide generated glue. macOS and Linux retain real runtime and
  native frames, resolving symbols when available. Default release builds omit
  source-stack registration and preserve static failure origins on the failure
  path. See [Panic and Diagnostics](panic-and-diagnostics.md).
- macOS builds install AArch64 and x86-64 runtime archives with a macOS 15
  deployment minimum. Pure Ryo executable builds on macOS use Apple's linker
  through `xcrun`; C sources and custom native configurations use Clang.
  Other hosts retain source-based runtime builds. See
  [Toolchain support](toolchain.md) for validation boundaries and
  [Runtime](runtime.md#build-and-link) for the distribution contract.
- `ryo compile` writes generated artifacts below `target/<triple>/O<level>/` in the invocation's current directory by default. `--target-dir=<path>` selects a different artifact root, and an explicit output path still controls the requested object or executable path.
- Executable output uses the package name below the selected target artifact root by default and accepts an explicit `-o` path.

## Conformance and Verification

### Floating-point

The `f32`, `f64`, and `f128` language and runtime paths in
[Floating-Point Types](floating-point.md) are implemented. Exact untyped
floating-point values and compile-time operations use the compiler's `BigFloat`
representation. Typed operations preserve the selected IEEE format; binary128
arithmetic, comparison, and conversions use software runtime helpers where
needed. `print` uses format-specific runtime helpers and does not narrow
binary128.

Tests cover typed arithmetic, NaNs and infinities, subnormals, signed zero,
integer conversion boundaries, binary128 extremes, and exact floating-point
output at optimization levels 0 and 3. NaN tests check that invalid operations
and quiet-NaN inputs produce quiet NaNs, while signaling-NaN inputs produce a
NaN without requiring quieting. The current test environment validates the
host toolchain; cross-target native-call ABI and floating-point environment
behavior still require target-specific validation.

No floating-point `Hash` instance, math library, parsing API, fused operation,
fast-math mode, or floating-point generic value parameter is introduced by this
design. Those require separate specifications if added.

### Verification coverage

LLVM output is checked with the LLVM module verifier. The repository tests
exercise compiler behavior, including native allocation calls. Build and test
results are specific to a toolchain and revision; this file makes no standing
claim that all tests pass.

Generic function summaries now propagate canonical constraints through a
memoized call-edge worklist, including recursive call edges. Symbolic
requirements and source origins remain available through HIR and MIR. The
indirect-call contracts and final continuation/layout/ABI verification described
in Compiler Design still require conformance validation beyond the subsystem list
above. Grammar
support or an IR enum member alone is not evidence that the entire contract is
implemented.

AST type expressions contain syntax only. Compilation-owned tables hold import
bindings and checked type IDs. Checking builds the HIR type table, which HIR
construction takes over and MIR preserves without translating type records.
Child types use IDs in this table. Generic arguments are tagged type IDs or
constant expressions; constant values have a separate inference and
substitution domain. The table owns type
interning, substitution, equivalence, and generic member instantiation; LLVM
consumes these IDs directly. Generic parameters have distinct identities, and
core registry membership determines primitive identity.

The implementation still performs continuation helper generation and target ABI
preparation inside the LLVM backend. Scope annotations and conservative storage
retention are not a complete lifetime/provenance proof system; in particular,
Closure values are checked unconditionally and cannot escape their defining lexical scope.
`-check-unsafe` additionally checks contextual lifetime escapes through local aliases,
aggregate references, returns and direct-call summaries, including recursion.
Unknown/native calls conservatively retain pointer-bearing arguments. Its
scope and field joins can reject safe programs. Complete pointer provenance,
alignment, initialization, allocation/free and external contract proofs remain
unimplemented; passing the current check is not a complete memory-safety proof.
The verifier does not yet prove every enum payload guard or independently
establish complete continuation liveness. Continuation preparation now computes
slot use/definition liveness on the MIR control-flow graph and retains only the
union of live roots and live values in each function's continuation frame.
Continuation lowering still creates local spill storage for all MIR values so
callback blocks have addressable state, even when a value is not copied into a
frame. These frames and captured values lower to LLVM stack `alloca` storage,
not calls to the runtime heap allocator.

The internal ABI currently adds five hidden pointer parameters to every
non-external Ryo function (six in test builds, where one carries diagnostic
provenance). At O0, ordinary effect-free calls retain this ABI and its context
plumbing. LLVM O3 removed the helper calls and hidden arguments in a small probe
where the entire pure call chain could be inlined and folded; this does not
establish removal for arbitrary ordinary calls. Continuation-free lowering and
dispatch simplification also remain conditional on concrete analysis and
provider selection. In an O3 probe with non-tail resumption, continuation
callbacks and stack frames remained in the output.

AArch64 direct passing of small aggregates containing sub-word arrays still
needs ABI coercion. For example, two values of a structure containing `bool`,
`[3]u8`, and `[2]i32` can arrive with shifted fields when an internal call's
hidden context parameters exhaust argument registers. The failure was observed
at O0; the aggregate's in-memory values were correct before the call.

### Effect implementations

The compiler implements `instance E for T` with nominal owner-pair matching,
module authorization, overlap and operation-signature validation, and
private effect operations restricted to target types in the effect module. Ordinary `func` members keep
their function bodies and receive HIR dispatch adapters for automatic
resumption. `control` bodies have separate checked specializations for each
handling result and generic context. Generic effect, target, and operation
arguments survive checking and dispatch specialization. The standard library
and compiler fixtures use this syntax.

One-shot analysis runs on the verified generic MIR control-flow graph. Dispatch
masks the selected effect binding, preserving sibling effects and outer
bindings. Continuations retain both the suspended computation and the
handling boundary's completion route.

Suspending effect operations are recognized in declarations and retained in
HIR. The compiler rejects suspending error operations and operations with the
`Never` result. `std/task` provides an opaque `Task` bridge for typed
suspending effect controls. `suspend_current[T]` publishes the current
continuation, `current_task()` obtains its opaque task handle, and
`complete[T]` or `cancel` finish it. Completion and cancellation claim the task
under a runtime lock, so stale and duplicate IDs are rejected. The
compiler-generated invocation record carries the typed result size and the
output storage needed by a resumed continuation.

### Effect row polymorphism

Effect row polymorphism is specified but not implemented. In particular, the
documented `R: effects` parameter and `..R` row tail are not recognized and
checked as an open effect row. The compiler supports closed `uses` bounds
containing concrete effect types, explicit upper-bound checking, and inferred
effect sets for declarations whose `uses` clause is omitted.

The current generic parameter model has no effect-row parameter kind, and
effect requirements are represented as sets of concrete effect type IDs. There
is no row-tail representation or row substitution and unification. Completing
the feature therefore requires coordinated changes to syntax and binding,
generic argument inference, effect-row composition and handler masking, and
interface and effect-implementation signature checking. Checked symbolic rows
must also remain available through HIR and compiler verification. Rows have no
runtime representation, so this work should not add runtime row values or
backend dispatch overhead.

This is a substantial type-checker and semantic-model change rather than a
parser-only extension. Before implementation, the specification must settle
row-tail inference and ambiguity, how rows compose when a declaration adds
concrete effects, and how open rows interact with handler masking and
interface bounds. The feature is useful for reusable generic APIs that must
preserve an unknown set of caller effects, but closed bounds and inferred rows
already cover APIs with a fixed or body-determined effect set. Its priority
should be based on concrete generic-interface or library use cases that need
open effect sets.

### Pending effect optimizations

An arm64 release-build inspection of the
[array-read-sum](../benchmarks/cases/array-read-sum-1000000/main.ryo) and
[hashmap-insert](../benchmarks/cases/hashmap-insert-100000/main.ryo) benchmarks
found two current performance limitations. Before continuation liveness was
made precise, array indexing in the effect-bearing benchmark retained all
function storage in the continuation frame and its loops remained scalar.
The frame now retains only live storage. The optimized IR for the same
array-read-sum workload contains a vectorized loop, while default-mode indexing
continues to use an assumption rather than a per-access panic branch.

The hashmap-insert loop retains a call to the effectful insertion function.
LLVM's inlining remark reports the call as too costly at its threshold, and
the generated callee has an 8,224-byte stack frame for effect and continuation
state. The frame size alone does not measure bytes written per call, and the
benchmark includes process startup. These observations identify compiler
investigation targets without attributing the entire runtime gap to one cause.

Changes to continuation preparation, effect-call lowering, MIR storage, or
LLVM optimization should be checked against the performance-preserving
lowering requirements in [Compiler Design](compiler-design.md#performance-preserving-lowering).
For relevant workloads, retain optimized IR, target assembly, and optimization
remarks when they establish why a loop, call, or memory operation did not
optimize as expected.

The continuation-frame liveness optimization is covered by
`Tests/cases/backend/continuation-frame-liveness`. The following optimization
candidates remain unimplemented.

Continuation-capable functions now use one LLVM body for both the initial call
and later resumption. The ordinary ABI entry initializes the frame and forwards
to the continuation callback, while a null result pointer selects the initial
path in that callback. This avoids lowering the complete MIR body twice and
keeps the existing frame, handler, and unwind contracts.

- **Effect-free ABI and calls:** omit hidden effect-context and completion-state
  parameters and associated call plumbing for functions proven effect-free.
- **Suspension-free calls:** avoid continuation callbacks, frames, and
  suspension-only completion routing when concrete analysis proves calls
  cannot suspend.
- **Continuation spill elimination:** avoid creating local spill allocas for
  callback-only values that are neither live in a frame nor required by the
  callback lowering representation, while preserving referent lifetimes and
  observable address identity.
- **Cleanup-aware simplification:** optimize bodies with pending deferred calls
  while preserving execution order, execution-time handler environments, and
  cleanup interrupted by abandonment.
- **Static forwarding:** resolve operations under masks of specific bindings,
  including sibling and outer providers, and eliminate dispatch where the
  selected binding and completion route are proved.
- **Non-tail resumption:** specialize continuations with post-resumption work
  while preserving normal completion, outward abandonment, and the lifetime of
  the waiting handler computation.
- **Non-resuming handlers:** eliminate unused resume callbacks and state captured
  only for resumption when the selected handler cannot resume. Argument storage,
  handler results, and abandonment cleanup must remain live as required.

### Effect abandonment

The type checker accepts control bodies that normally complete without
resuming and checks their result against the `with` result. MIR verifies
zero-or-one resumption per invocation. Tests cover direct abandonment, final-expression aggregate
results, an expected result for a body with no normal completion, mixed
resume/abandon branches, inferred results for an inline body with no normal
completion, underdetermined and conflicting handler results, and rejection of
repeated resume before termination. MIR marks handler-only completion blocks
as effect completion entries; LLVM routes matching abandonment through them
to the value consumed after `with`.

This is not full conformance to the effect contract in
[Effect System](effect-system.md):

- Completion routing, nonlocal exits across callbacks, operation-result
  initialization, frame lifetimes, and generated-helper verification have not
  been exhaustively verified for recursive, indirect, nested, or aggregate
  control-flow cases. Existing tests cover representative execution paths,
  not the complete matrix in the effect-system design.

The effect design therefore describes the target contract; the items above
remain implementation and verification work.
