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

Lowering consumes verified HIR and produces one MIR function for each HIR function. The HIR-to-MIR transformation preserves checked types, declaration identities, argument transfer modes, receiver modes, selected call targets, variant identities, and source spans. It does not inspect AST nodes or repeat name resolution, method selection, intrinsic recognition, or type checking.

The lowering algorithm processes each HIR function in source evaluation order:

1. Create parameter, receiver, return, local, and temporary Slots with their resolved types and lexical scope depths.
2. Lower each expression's operands from left to right, emitting a typed MIR instruction for each semantic operation.
3. Lower each `LocationPath` to a MIR Slot root and projection sequence. A value read from that location emits a read or Move instruction according to the HIR transfer mode.
4. Lower structured statements to basic blocks, branches, switches, loop edges, and terminators.
5. Preserve HIR source spans on the instructions, blocks, and edges generated from each source construct.

Every HIR operation has one defined MIR lowering. A HIR construct without a MIR lowering is a compiler error.

## 3. Analysis Facts and Cleanup

Owner states, Borrow loans and dependencies, liveness, Drop effects, and raw-pointer proof results are analysis facts attached to MIR Slots, instructions, blocks, and edges. They are annotations on MIR rather than additional IR layers. Their dataflow algorithms and static acceptance rules are defined in [Ownership, Borrow, and Dependency Analysis](ownership-borrow-analysis.md).

Function dependency summaries refer to formal parameter and receiver projections. Call-site analysis substitutes actual dependency sources into those summaries.

After analysis, each control-flow exit edge carries an ordered cleanup sequence. Cleanup uses explicit MIR operations to invoke user Drop, destroy Owned fields in reverse declaration order, release Heap object storage, and end compiler temporaries. Edge-specific cleanup blocks represent sequences that require control flow. A cleanup block has one incoming edge and one continuation, except terminal return, unwind, and abort cleanup. Cleanup blocks are ordinary MIR blocks and pass the same verifier as other blocks.

Return transfers its result before cleaning remaining locals. `break`, `continue`, and loop back edges clean scopes that are exited before branching. Unwind edges clean live Owned values in reverse initialization order. Abort and runtime-fatal edges run no pending cleanup.

## 4. MIR Invariants and Verification

Before analysis, every local and temporary has one declared type and initialization role. Every operand and destination has a resolved type. Every call has a resolved function and checked signature. Every field and variant operation refers to a resolved declaration. Every branch target exists, and every CFG edge has consistent source and target relationships.

After Owner analysis, every Owned read, Move, assignment, and destruction is valid on every reachable path. Reachable predecessors agree on each live outer Owner state at merges. No cleanup path destroys a moved, uninitialized, or already-dropped location.

After Borrow analysis, each Borrow has a dependency description, every dependency remains valid through the full reachable use interval, mutable access is exclusive, and no loop back edge carries a live Borrow. Calls use complete dependency summaries.

After Drop-effect analysis, each user Drop's transitive effects satisfy the language restrictions and its call graph contains no cycle.

After cleanup elaboration, normal, loop-control, unwind, abort, and runtime-fatal exits have their specified cleanup behavior. Runtime-fatal and abort edges contain no cleanup; unwind edges contain cleanup for all live values in unwound frames.

The MIR verifier runs after construction, after analysis annotation, after cleanup elaboration, and immediately before LLVM lowering. A verifier failure prevents later compilation stages.

## 5. MIR Pipeline

The compiler constructs and validates MIR in this order:

1. Consume verified HIR.
2. Lower functions into typed instructions, Slots, blocks, terminators, and edges.
3. Compute type properties used by ownership analysis, including Copy/Owned classification, Borrow-bearing projections, and logical enum payload tables.
4. Compute function dependency summaries to a fixed point.
5. Run forward Owner dataflow.
6. Run Borrow liveness, dependency propagation, conflict, escape, and raw-pointer analyses.
7. Compute transitive Drop effects.
8. Elaborate edge cleanup blocks.
9. Verify the resulting MIR before passing it to LLVM lowering.

LLVM representations, target layout, ABI classification, and lowering are defined in [LLVM IR Design](llvm-ir-design.md).
