# Ryo Compiler Design

This document records compiler architecture: phase ownership, cross-phase
contracts, and invariants that source-language specifications do not need to
repeat. Source behavior is specified by the documents linked below; tests
define observable implementation behavior.

## Phase ownership

| Phase | Owns | Required handoff |
| --- | --- | --- |
| Parsing | Grammar and local normalization | Syntax and unresolved context-dependent forms |
| Module loading | Module identity and dependencies | Complete graph for name resolution |
| Name resolution | Declaration identity, scopes, and visibility | Bound declarations without type inference |
| Type checking | Source validity, canonical types, and constraints | Checked semantic facts |
| HIR lowering | Explicit checked operations | Resolved declarations and types |
| MIR lowering and analysis | Control flow, storage, effects, and obligations | Preserved types and source behavior |
| Concrete preparation | Substitution, layout, and ABI decisions | Discharged symbolic obligations |
| LLVM backend | Target representation and ABI classification | Verified target IR |

Implementations may combine traversals for efficiency, but they must preserve
these ownership boundaries. A later phase may reject a broken handoff; it must
not make a source-level decision owned by an earlier phase or repair an invalid
representation.

## Semantic ownership and identity

The AST is immutable and contains source syntax and locations, not semantic
results. Resolved declarations, inferred types, selected operations, access
capabilities, and conversions belong to compilation-owned semantic state. This
allows the same source declaration to be checked in multiple contexts without
retaining stale bindings in the AST.

Each semantic decision has one authoritative owner. Module loading owns module
identity and dependency edges; name resolution owns declaration bindings; the
shared type table owns canonical type identity; type checking owns source
validity and constraints; HIR records checked operations; MIR records
control-flow and storage facts; the backend owns physical ABI decisions.
Later phases consume those results instead of reconstructing them from source
spelling.

Type identity is shared from checking through HIR and MIR. Lowering and IR
copying must preserve identity and every embedded type reference. Unresolved
inference variables, unbound names, and checker recovery state cannot cross the
checked-HIR boundary. Recovery suppresses cascading diagnostics; it does not
authorize later phases to reinterpret invalid source.

The checker publishes type identities together with all references in checked
facts before HIR construction. Instance matching and overlap checks use local
type graphs. Only fully matched arguments may escape a probe, with their type
identities translated back to the caller’s graph.

After declaration syntax binding, the checker indexes the bound `Self`
parameter identities. Method checking uses that index with the shared type
substitution implementation, which can replace several parameters with one
type without allocating a binding entry for each parameter. Substitution
results remain local to one operation so different owners and changing type
definitions cannot reuse stale results. While scopes are still being bound,
`Self` substitution reads the current scopes.

Method body type syntax applies both generic and `Self` substitutions before
publishing checked types. Aggregate literal checking uses those types for its
elements so contextual conversions cannot retain an unbound `Self` parameter.

### Type lookup and analysis reuse

Use a local `TypeId` or a borrowed record for read-only queries. A copied
record may retain its old ID after substitution or import. Reuse that ID only
when the complete constructor matches the local record, including child IDs,
qualifiers, constant arguments, array length and function effects. Intern
fresh inference variables separately. During import, register the translated
constructor before following recursive nominal fields.

Share one `TypeAnalysis` across an expression's constraint queries or an
interface lookup while the inspected graph is stable. Each candidate probe
owns its own graph and analysis. Resolve parameter bindings before taking a
leaf shortcut. Generic instance completion specializes fields and alignment
expressions under the instance's bindings.

Keep [effect inference](effect-system.md#type-checking-and-lowering) at a
fixed point. Compare the final rows with the iteration's starting snapshot,
including variadic and instance rows. Newly discovered instances and
conditional functions also require another iteration.

## Parsing and name resolution boundaries

The parser may normalize only forms whose meaning follows from local grammar.
When declaration identity, type information, or value category affects the
meaning, the AST retains the ambiguity for semantic analysis.

The parser emits a structure, enum, or newtype followed by its methods in
source order. Each method records the enclosing type name and its source
span. Name resolution binds the owner in module scope and makes its generic
parameters available to the method. The parser never inserts a receiver.

The parser numbers positional field declarations in source order. Type
checking resolves constructor arguments and constant indices to field
identities, checks visibility, and records the result. HIR and MIR use
the same record construction and field projections as named structures.
Tuple indices retain their separate structural meaning.

Name resolution is identity-based rather than spelling-based. It owns lookup,
scope construction, visibility, and the source locations attached to binding
decisions. It must preserve the distinction between lookup categories after an
error so a failed lookup cannot silently change the meaning of the source.

## Constraint and lowering contracts

Type checking owns source-level compatibility and retains source provenance as
requirements propagate through generic uses. Requirements involving symbolic
parameters remain symbolic until specialization; forcing them into concrete
types during template checking would make validity depend on an arbitrary
caller.

Type-qualified method calls use the same expression constraint graph for owner
and method arguments. Inference variables retain their identity when a method
signature is substituted into that graph. The constraint solver publishes the
resolved owner and method arguments for call checking, which validates the
specialization and records the complete checked call. HIR lowering consumes
that checked call without reconstructing generic arguments from source syntax.
The inference rules are defined in
[Generic argument inference](semantic.md#generic-argument-inference).

HIR is the first representation where checked meaning is explicit. It carries
canonical type identity, selected operations, conversions, and the provenance
needed by later diagnostics. HIR verification protects this representation
contract; it is not a second source-language checker.

MIR may restructure operations into control flow, but it must preserve
evaluation order, panic and effect behavior, continuation targets, and
canonical type identity. Analyses and optimizations consume checked facts
rather than infer new source meaning.

## Lexical blocks and cleanup

HIR keeps block expressions and catch clauses inside their enclosing function.
A catch clause carries its checked error pattern, pattern bindings, and body.
Type checking records each block's result, including `never`, independently
of the catch expression's result. HIR lowering preserves that checked type.
Catch clause expression facts belong to the enclosing checked body. Dispatch
records identify the clause and its pattern parameters without copying that
body's accumulated facts. HIR lowering reads clauses in the same checked
context as the protected expression, including each variadic instance or
compile-time expansion iteration. Separately checked expansion bodies and
variadic instances inherit only the declaration, parameter, and constant
environment, keeping their expression results independent. Fallthrough analysis
reads each iteration's facts by const reference.

Outer variables retain their original declarations and storage. A clause
introduces a lexical scope and shares the enclosing callable and loop targets.
Closures retain their ordinary capture and callable-boundary rules.

MIR lowering builds local basic blocks for catch clauses. Error payloads enter
through ordinary block parameters, which initialize the clause's local bindings.
Normal results join through local storage. Explicit return, break, and continue
use the same lowering and scope-exit cleanup as other lexical blocks.

A temporary MIR catch installation associates checked error patterns with those
blocks. Generic specialization substitutes the patterns with the enclosing
function. A wildcard pattern accepts every generic instantiation of its error
operation without specializing the clause body for unused payload parameters.
Error lowering routes failures to matching local blocks and removes the
installations before the backend. It creates no catch helper functions or
capture environments.

HIR `Complete` supplies the normal result of expression-bodied closures and
handler adapters. HIR lowering establishes these completions, so MIR lowering
does not interpret a handler function's final statement.

Initial MIR construction and error lowering share the cleanup emission
protocol in `control_flow.hpp`. It tests the pending flag, clears it before
executing the action, and continues only on normal completion. MIR records
the invocation IDs for normal and unwind exits together with their shared
argument slots. Provider specialization updates all copies and their argument
layout together. Error lowering uses the first invocation as the recipe for
error exits, then discards the IDs. Scope selection and dynamic handler masks
remain explicit at the calling site.

## Compile-time evaluation

The semantic service owns generic-constant specialization and the associated
instance state. It retains immutable source declarations, creates isolated
evaluation scopes, and records checked facts, results, dependencies, cycles,
and resource accounting. The source-level rules for generic constants and
constant expressions are specified in [Generic Constants](generic-constants.md)
and [Constants](constants.md).

Compile-time integers and exact rational floating-point values use the GMP C
API. Internal RAII owners pair initialization with cleanup and deep-copy GMP
storage when a value is copied for mutation. GMP types stay inside the numeric
implementation. The compiler builds with C++ exceptions disabled and does not
depend on the GMP C++ wrapper library. Materialized floating-point values use
LLVM `APFloat` for IEEE rounding and operations.

Recursive evaluation must keep host stack frames small enough to reach the
supported evaluation-depth limit in debug builds. Large syntax dispatchers can
reserve stack space for temporaries in mutually exclusive branches even when
those branches are not executed. Adding a branch can therefore cause stack
overflow in otherwise unrelated recursive constants before the evaluator can
report its resource limit.

Keep recursive dispatch thin and isolate branch-specific temporaries in
helpers. Retain only state needed after a recursive call; avoid copying large
semantic state or adding per-call heap allocations as a substitute for bounded
frame size. Do not rely on optimization, a larger process stack, or a reduced
language evaluation limit to hide excessive stack use. Changes to recursive
evaluation paths must verify debug-build success at the supported depth and
the resource-limit diagnostic beyond it, including recursion through newly
supported expression forms. Regression coverage is in
[depth-default](../Tests/cases/generic-constants/depth-default/main.ryo),
[depth-override](../Tests/cases/generic-constants/depth-override/main.ryo), and
[string-projection](../Tests/cases/generic-constants/string-projection/main.ryo).

The module-level declaration boundary keeps specialization independent of an
enclosing execution frame. Local declarations with access to enclosing generic
parameters would require an implicit environment: those parameters would have
to accompany deferred applications and participate in instance identity, cache
lookup, and cycle detection. Access to ordinary local bindings would also need
separate rules distinguishing constants from mutable frame state; evaluation
at compile time does not itself make that state a constant expression.

Ryo avoids that additional environment model. Module-level helpers with explicit
generic arguments provide the same computations, with visible dependencies and
no captured frame. Local declarations would primarily improve scope and code
organization; that benefit does not justify the added binding and specialization
contracts. This is a language design boundary, not a parsing limitation.

Symbolic applications retain declaration identity, complete arguments, and a
result contract until concrete preparation can discharge their obligations.
Concrete preparation requests values from the semantic service and materializes
them through ordinary checked IR operations. It does not resolve source names,
recheck discarded paths, or interpret evaluation bodies a second time.

Type predicates follow the same ownership boundary. Parsing preserves their
source form; name resolution assigns binding identities; type checking records
canonical predicate and capture facts; specialization consumes those facts.
They remain semantic data rather than AST annotations, and later IR stages do
not implement a runtime type matcher.

When semantic state is transferred between type tables, table indices are not
identities. Transfers preserve nominal symbols and translate every embedded
type reference, including references inside symbolic applications and aggregate
constants.

## Storage and generic analysis

Storage identity and lifetime are compiler-wide invariants. MIR and its
analyses own storage reuse, alias visibility, and control-flow lifetime; HIR
provides the checked operations and source provenance needed to make those
decisions. The value and effect specifications define the observable lifetime
and resource rules.

Generic analysis creates a separate checked semantic instance for each required
shape. Type checking records each parameter-pack element and its obligations as
an ordered compile-time sequence. HIR lowers each element to an independent
parameter and call argument. No pack type or runtime tuple is introduced for
pack storage. MIR specializes types and storage without reinterpreting pack
syntax or rechecking the source body. Declaration signatures remain separate
from instance substitutions so recursive and cross-instance calls cannot reuse
a caller's facts accidentally. Ordinary tuple values keep their own aggregate
semantics.

Global initialization uses the ordinary initialization path and therefore shares
the normal control-flow, effect, storage, and reachability machinery. Its
source ordering and dependency rules are specified with module and global
declarations, not here.

## Backend boundary

Source-level type identity is independent of physical representation. Concrete
preparation supplies the backend with target-specific layout, calling
convention, and ABI decisions; the LLVM backend must not infer source types,
conversions, pointer validity, or language intent from LLVM types alone.

Every backend representation must implement the guarantees established by the
front end exactly. It must not add hidden terminators, lifetime extensions,
validity assumptions, or implicit conversions that are absent from the source
semantics. Extra storage is allowed only when it is part of the source-level
contract for that representation. A representation detail must never make an
invalid source operation appear valid.

The internal Ryo calling convention and native C ABI are separate contracts.
C layout and ABI classification remain backend responsibilities, while source
checking and concrete preparation provide the validated signatures and layout
inputs.

### LLVM storage representation

Cache [layout results](alignment.md#layout-cache-identity) by concrete type ID
within a backend instance bound to one type table and target data layout.
Use ordinary LLVM structs when the target layout implements the checked field
offsets and size. For explicit byte layouts, insert padding in a packed LLVM
struct and record the physical index of each source field. Construction,
projection and ABI classification must use the same mapping. Track the
alignment guaranteed by each storage location separately from its LLVM type.

Share identical immutable byte-slice literals within a module when their
storage identity is unobservable. Preserve the exact length and all bytes,
including embedded zeros. Keep C string termination separate. Pool source
descriptors and their text at stable offsets, then finalize both initializers
before module verification and [parallel code generation](toolchain.md#parallel-code-generation).

### Error result ABI

Error effects are non-resumable transfers. MIR lowers a concrete error
operation to an explicit payload and a control-flow edge. A matching catch
dispatches directly to its checked handler. An error returned by a call uses a
tagged result value whose success arm carries the source result and whose error
arm carries the error payload. The internal function signature records both
the physical result type and the logical source return type.

An ordinary effect remains continuation-based. Its result boundary transports
the tagged result so an error raised after resumption can leave the ordinary
effect computation and reach the enclosing catch. Error values do not enter the
continuation dispatcher. Deferred actions run before the transfer reaches its
selected catch or function boundary, and a new error from a deferred action
replaces the pending transfer while preserving at-most-once cleanup execution.

The LLVM backend implements the internal tagged-result convention. Native C
exports retain their declared C ABI and unwrap successful internal results at
the wrapper boundary. An escaping error cannot be represented by a native C
return signature and reaches the runtime abort path. This internal convention
is private and may change independently of source signatures.

## Performance-preserving lowering

Ryo does not promise a fixed execution time. Compiler changes must still
preserve optimization opportunities and avoid adding recurring runtime work to
hot paths without a semantic or measured reason. These are compiler
architecture requirements, not source-level timing guarantees.

- **Analyzable loops:** MIR and LLVM lowering must keep induction values,
  invariant bounds, exits, and back edges visible to ordinary control-flow and
  loop analyses. Effect, cleanup, and scope lowering must not obscure a loop
  unless source lifetime, address identity, cleanup, or suspension requirements
  require that form.
- **Accurate continuation state:** continuation frames must retain the values
  and storage that are live across the corresponding suspension. Values used
  only within a non-suspending region should remain eligible for SSA promotion,
  register allocation, and loop-invariant code motion. Hidden effect state and
  continuation setup must not be replicated in a loop unless an operation or
  reachable call can perform or resume an effect, or per-iteration cleanup
  requires that state.
- **Direct memory access:** indexing lowering should expose the base, index,
  and element operation directly. It must not introduce repeated aggregate
  copies, pointer materialization, or reloads when the value is not observable
  and alias analysis proves the operation redundant. Bounds assumptions and
  checks must follow the source semantics in
  [Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).
- **Calls and ABI values:** call lowering must preserve the source effect and
  ABI contracts without adding avoidable context dispatch or aggregate copies
  to ordinary calls. Inlining is an optimization choice, so a retained call in
  a hot loop must be evaluated with optimized IR, target code, and measurements
  rather than treated as harmless by default.
  Provider-specialized functions must also process local handler installations
  using the incoming provider environment. Local bindings retain precedence
  and masking rules. A handler requirement supplied by the incoming environment
  must remain eligible for direct dispatch inside the specialized function.
- **Error edges:** non-resumable error operations should lower to direct
  control-flow transfers when their operation is known. Error alternatives
  from calls should remain explicit tagged results with cold failure edges.
  These paths must not allocate an error object or route through the ordinary
  effect continuation dispatcher. Inspect optimized IR to verify that error
  handling machinery is absent from call paths that cannot propagate errors.
- **Evidence for representation changes:** changes to MIR storage, effects,
  continuations, calls, indexing, or LLVM lowering must be reviewed in
  optimized IR and target assembly for representative workloads. Inspect
  optimization remarks when loops do not vectorize or invariant loads remain
  in the loop. Compare operation-focused benchmarks on the same machine and
  toolchain, including allocation, writes, reads, lookups, and insertion with
  and without reserved capacity. Correctness tests remain authoritative for
  semantics. Timing measurements are evidence for performance and must record
  the target, toolchain, warm-up policy, and repeated-run distribution. Do not
  use machine-dependent absolute timings as semantic test assertions.

Vectorization and inlining are not mandatory when they would change observable
behavior, violate an ABI or effect contract, or cost more than they save. A
lowering change that prevents an optimization must identify the blocking
representation or proof obligation and include measured evidence when the
change is intentional.

## Diagnostics and verification

The phase that detects a source error owns its diagnostic. Lowering preserves
the source origin of generated operations so diagnostics can identify the
construct that caused them. HIR and MIR verification protect representation
invariants, and LLVM verification protects target IR. These gates distinguish
user-facing source errors from internal compiler invariant failures; they do
not duplicate language-level checking.

The driver resolves source spans to cached file, line, and byte-column records
before MIR transformations. Generated operations retain their original spans.
The backend consumes these records for LLVM line tables and panic locations.
When the selected profile retains debug information, each native activation
also registers a stack-local record with the runtime. Continuations reuse the
original MIR source mapping. Generated wrappers have null source records and
are hidden during reporting. The runtime owns thread-local linkage, native
unwinding, and best-effort symbol lookup. No source-stack records are generated
when profile settings disable or strip debug information. Error lowering emits
one origin-and-stack capture at each raising operation and consumes the saved
snapshot at catches. Tagged-result propagation never manufactures stack frames.
The runtime snapshots the active chain before error unwinding and preserves
outer snapshots across nested errors handled during cleanup. Snapshots retain
static source descriptors and raw native instruction addresses. Nested capture
uses two inline thread-local slots and OS-mapped overflow pages, with pointer
restoration when an error is handled. Static origins
remain available independently of source-stack instrumentation. Error and panic
reports share the layout in [Panic and Diagnostics](panic-and-diagnostics.md).

HIR and MIR declaration IDs index dense, ordered declaration tables. Verify
that each ID matches its position and bounds-check references before indexing.
Only declaration-backed storage roots inherit declaration alignment.
For potentially sparse MIR IDs, build lookup tables once per verification
pass. Index functions by ID and record each value's type, defining block and
instruction position together within its function. Reject duplicate IDs when
constructing these indexes.

MIR control-flow analysis includes catch, unwinding, and handler completion
edges. Dominance queries use immediate dominators computed in reverse
postorder and intervals in the resulting tree. Unreachable blocks dominate
only themselves. Definite initialization intersects word-sized slot bitsets
over reachable predecessors after structural verification establishes dense
slot identities. These analyses are rebuilt after transformations so each
verification gate checks the current program.

## Closure contracts

Parsing preserves function literal syntax. Type checking owns the inferred
function signature, effect requirements, and lexical capture set. HIR lowering
uses these checked results to create closure functions with separate ordinary
parameters and captures. Mandatory HIR lifetime analysis checks that closure
environments cannot escape their lexical scope, including through aggregates
and calls. The backend supplies the environment argument and stack-resident
value snapshots.
Internal function values and external C function pointers have distinct ABIs.
Effect optimization must account for indirect function requirements before
removing a handler scope. Closure storage is documented in [Closure storage](runtime.md#closure-storage).

## Conditional compilation and module loading

New control structures must implement the
[general rule for control structures](semantic.md#general-rule-for-control-structures).
Define which expressions determine selection, their evaluation order, and
which operations remain at runtime. The parser checks all syntax. The frontend
uses the shared constant evaluator and records each decision before checking
the retained bodies. Flow analysis and lowering consume that same decision.
Verify that syntax errors in discarded code are diagnosed, semantic errors
there are ignored, and the same errors in retained code are reported. Cover
generic specialization and runtime control flow when applicable.

The parser preserves module conditional branches and local control
statements, including inactive syntax. The loader builds selected module views
while retaining the parsed branch trees. It loads unconditional dependencies,
then asks `TypeChecker::select_compile_conditions` for semantic decisions.
Selection reuses constant expression resolution, generic constant application,
substitution, and Boolean evaluation. Successful decisions add declarations and
imports to the selected view. Unresolved conditions are retried after progress,
and their diagnostics are published when no further progress is possible.
Provisional declaration diagnostics are retained with the failed conditions.
The completed view undergoes the ordinary full semantic check.

The checker records the selected statement list for `if` and `switch` in
`CheckedExpressions::selected_branches` for each function instance and
compile-time expansion iteration. A null list removes the statement, including
a constant-false loop. A constant-true loop becomes a HIR `While` without a
condition. Its MIR header goes directly to the body, and only breaks targeting
that loop can reach its exit. A selected enum payload initializes a scoped
local from the checked constant value.
The checker establishes scope, effects, constraints, and control flow for
selected statements.

Dependent function bodies and their generic callers use frontend instances keyed
by declaration, variadic arity, and concrete generic arguments. Interface
calls retain the bound chosen during template checking. Tuple type patterns
retain a trailing pack symbol until a concrete tuple determines the arity.
Call inference revisits pending tuple shapes as member and projection
constraints resolve. A shape that still depends on an enclosing parameter
defers the expression to the concrete frontend instance.
The instance solver introduces one variable per remaining component. Shared
type substitution expands the tail and its element constraints. The checker
binds expansion indices as constants and checks the selected method body
for each concrete pack. The instance table maps checked arguments to verified
function IDs. Tuple equality follows this same path as a library method.
Each instance checks its effect bound after substitution and stores its own
constraints and operation uses. Declaration summaries keep their original
parameter identities across these checks.
Effect summaries propagate operation arguments and variadic arities to the enclosing handler
so a conditional implementation can be checked per operation use.
Only concrete bodies of functions that require branch selection are emitted.
HIR construction emits selected bodies as scoped blocks. It performs no
source-level condition evaluation or checking of inactive statements.

The frontend evaluates or rejects `compile_error` before lowering. Neither
HIR nor MIR provides a runtime intrinsic for it. Both verifiers require every
direct call to have a resolved function or interface target.

The loader recognizes the reserved `std/sys` identity and supplies its interface
from the same selected LLVM target triple used for compilation. Virtual-module
constants are inline compile-time values and have no runtime storage or
initializer. Physical `std/target` declarations follow normal module loading
and semantic checking.
