# Ryo MIR Design

Ryo MIR is the typed control-flow representation between verified HIR and LLVM IR. MIR records evaluation order, storage, transfers, control-flow edges, analysis facts, and cleanup operations. It contains no nested source expression tree and performs no source name resolution or type inference.

HIR expressions and their `Location` category are defined in [HIR Design](hir-design.md). MIR's `Slot` is a separate storage path produced when lowering a HIR `Location` or a value requiring addressable storage.

## 1. Function and Control-Flow Representation

Each function is a directed graph of basic blocks. Instructions in a block are in evaluation order. Every block ends with one terminator that defines all successor edges or has no successors. Each block, instruction, terminator, edge, and storage Slot has a stable function-local ID and source span.

An SSA value represents a computed Copy value or a borrowed/raw address value that is directly represented as an operand. A `Slot` identifies storage:

```text
Slot {
    id: SlotId
    root: local | parameter | return_slot | temporary | indirect
    projections: field* | enum_payload* | dereference*
    type: TypeId
    scope_depth: integer
}
```

Slot roots and projections refer to HIR declarations and canonical types. A Slot's type is the type after applying its projection path. Owned values use Slots so initialization, assignment, Move, Drop, and cleanup are explicit. Raw pointer values are SSA values; a dereference through one is represented by an `indirect` Slot root with the pointer SSA value recorded as its address source.

MIR instructions represent constants, reads, Copy, Move, initialization, assignment, field access, Borrow creation and reborrow, raw address creation and dereference, structure and enum construction, allocation, calls, conversion, print, Drop, release, and cleanup. Every instruction records its result and destination when present, operand IDs, resolved type, effects, and source span. Calls refer to a resolved `FunctionId` and retain the checked call signature. The typed print operation reads its operand without moving it and carries output/blocking effects. Its source-level contract is defined in [Print](print.md).

Terminator kinds are:

```text
Branch
ConditionalBranch
Switch
Return
Panic
Unwind
Abort
Unreachable
```

`while`, `break`, and `continue` lower to explicit blocks and edges. Every edge has a stable ID, source block, target block when present, edge kind, source span, and optional cleanup-block reference.

`panic()` is represented as a terminator with no operands, result, or normal successor. The panic mode and cleanup behavior are defined in [Panic and Diagnostics](panic-and-diagnostics.md). MIR records the mode-specific terminal or unwind edges.

## 2. HIR-to-MIR Lowering

Lowering consumes verified HIR and produces one generic MIR template for each
generic HIR function or method and one ordinary MIR function for each
non-generic declaration. A generic template retains symbolic type parameters,
their constraints, and the checked body. The HIR-to-MIR transformation
preserves checked types, declaration identities, argument transfer modes,
receiver modes, selected call targets, variant identities, and source spans.
It does not inspect AST nodes or repeat name resolution, method selection,
intrinsic recognition, or type checking.

The lowering algorithm processes each HIR function in source evaluation order:

1. Create parameter, receiver, return, local, and temporary Slots with their resolved types and lexical scope depths.
2. Lower each expression's operands from left to right, emitting a typed MIR instruction for each semantic operation.
3. Lower each `LocationPath` to a MIR Slot root and projection sequence. A value read from that location emits a read or Move instruction according to the HIR transfer mode.
4. Lower structured statements to basic blocks, branches, switches, loop edges, and terminators.
5. Preserve HIR source spans on the instructions, blocks, and edges generated from each source construct.

Every HIR operation has one defined MIR lowering. A HIR construct without a MIR lowering is a compiler error.

## 3. Generic MIR and Monomorphization

Generic MIR is the reusable analysis form. A template contains symbolic type
parameters and symbolic type properties wherever the checked operation depends
on a constraint. It is still a complete CFG: all blocks, edges, transfer
operations, receiver modes, call targets, and source spans are explicit. A
generic call records the callee declaration and its type-argument expressions;
it does not require a concrete function body at this stage.

The compiler processes generic MIR in two phases. The first phase analyzes each
template once:

1. Verify the lowered generic CFG and all symbolic types.
2. Compute symbolic type properties and required predicates, including
   `KnownCopy`, `KnownNonCopy`, `Requires(T: Copy)`, Borrow shape, and
   conditional Drop requirements.
3. Compute dependency summaries to a fixed point over the generic call graph.
4. Run Owner dataflow, Borrow dataflow, raw-pointer obligation propagation,
   and Drop-effect analysis using those symbolic properties.
5. Verify and store the resulting generic summaries on the template.

The second phase collects and materializes only the concrete functions needed
by the selected entry points and reachable calls:

1. Start with the entry function and every externally required concrete root.
2. At a generic call, substitute the caller's concrete type arguments and
   resolve the callee's arguments from the call signature and constraints.
3. Normalize the ordered type arguments and use
   `(FunctionId, canonical type arguments)` as the instance-cache key.
4. Create one concrete MIR instance per cache key, substitute symbolic types,
   predicates, dependency summaries, and conditional Drop effects, and enqueue
   its reachable calls.
5. Resolve concrete type properties, field and enum layouts, Drop glue, cleanup
   sequences, and target ABI classification for the instance.
6. Verify the concrete instance, then pass it to LLVM lowering.

If an instance is requested recursively, the cache entry is created before its
body is expanded; recursive calls therefore refer to the same instance. A
completed generic summary is reused as a proven analysis result after
substitution. Owner, Borrow, dependency, and Drop analyses are not rerun from
scratch for every concrete instance; concrete verification checks the
substituted facts and performs the representation-dependent work deferred by
the generic phase.

Generic analysis is independent of target layout. Concrete layout and ABI
classification happen only after type substitution and are part of concrete
MIR preparation.

## 4. Analysis Facts and Cleanup

Owner states, Borrow loans and dependencies, liveness, Drop effects, and raw-pointer proof results are analysis facts attached to MIR Slots, instructions, blocks, and edges. They are annotations on MIR rather than additional IR layers. Their dataflow algorithms and static acceptance rules are defined in [Ownership, Borrow, and Dependency Analysis](ownership-borrow-analysis.md).

Function dependency summaries are explicit entries mapping a returned projection to
formal parameter projections. Call-site analysis substitutes actual dependency
sources into those entries; the summary is not a set of unqualified parameter
indices.

After concrete type substitution, each control-flow exit edge carries an
ordered cleanup sequence. Cleanup uses explicit MIR operations to invoke user
Drop, destroy Owned fields in reverse declaration order, release Heap object
storage, and end compiler temporaries. Edge-specific cleanup blocks represent
sequences that require control flow. A cleanup block has one incoming edge and
one continuation, except terminal return, unwind, and abort cleanup. Cleanup
blocks are ordinary MIR blocks and pass the same verifier as other blocks.

Return transfers its result before cleaning remaining locals. `break`, `continue`, and loop back edges clean scopes that are exited before branching. Unwind edges clean live Owned values in reverse initialization order. Abort and runtime-fatal edges run no pending cleanup.

## 5. MIR Invariants and Verification

Before generic analysis, every local and temporary has one declared symbolic
type and initialization role. Every operand and destination has a resolved
symbolic type. Every call has a resolved declaration, checked generic
signature, and recorded type-argument expressions. Every field and variant
operation refers to a resolved declaration. Every branch target exists, and
every CFG edge has consistent source and target relationships.

After Owner analysis, every Owned read, Move, assignment, and destruction is valid on every reachable path. Reachable predecessors agree on each live outer Owner state at merges. No cleanup path destroys a moved, uninitialized, or already-dropped location.

After Borrow analysis, each Borrow has a dependency description, every dependency remains valid through the full reachable use interval, mutable access is exclusive, and no loop back edge carries a live Borrow. Calls use complete dependency summaries.

After Drop-effect analysis, each user Drop's transitive effects satisfy the language restrictions and its call graph contains no cycle.

After cleanup elaboration, normal, loop-control, unwind, abort, and runtime-fatal exits have their specified cleanup behavior. Runtime-fatal and abort edges contain no cleanup; unwind edges contain cleanup for all live values in unwound frames.

The generic verifier runs after template construction and after generic
analysis annotation. The concrete verifier runs after substitution, concrete
cleanup and Drop-glue elaboration, ABI preparation, and immediately before
LLVM lowering. A verifier failure prevents later compilation stages.

## 6. MIR Pipeline

The compiler constructs and validates MIR in this order:

1. Consume verified HIR.
2. Lower declarations into generic MIR templates and ordinary MIR functions.
3. Verify the generic CFG and symbolic operations.
4. Compute symbolic type properties and generic dependency summaries.
5. Run generic Owner, Borrow, raw-pointer-obligation, and Drop-effect analysis
   once per template.
6. Verify and retain generic analysis summaries.
7. Collect concrete monomorphization roots and reachable generic calls.
8. Instantiate concrete MIR using the cache key `(FunctionId, type arguments)`.
9. Substitute types and summaries, resolve layouts and Drop glue, elaborate
   concrete cleanup blocks, and classify the target ABI.
10. Verify each concrete MIR instance.
11. Pass only verified concrete MIR instances to LLVM lowering.

LLVM representations, target layout, ABI classification, and lowering are defined in [LLVM IR Design](llvm-ir-design.md).
