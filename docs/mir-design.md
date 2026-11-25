# Ryo MIR Design

Ryo MIR is the typed control-flow representation between verified HIR and LLVM IR. MIR records evaluation order, storage, transfers, control-flow edges, and analysis facts. It contains no nested source expression tree and performs no source name resolution or type inference.

HIR expressions and their `Location` category are defined in [HIR Design](hir-design.md). MIR's `Slot` is a separate storage path produced when lowering a HIR `Location` or a value requiring addressable storage.

## 1. Function and Control-Flow Representation

Each function is a directed graph of basic blocks. Instructions in a block are in evaluation order. Every block ends with one terminator that defines all successor edges or has no successors. Each block, instruction, terminator, edge, and storage Slot has a stable function-local ID and source span.

An SSA value represents a computed Copy value or a borrowed/pointer address value that is directly represented as an operand. A `Slot` identifies storage:

```text
Slot {
    id: SlotId
    root: local | parameter | return_slot | temporary | indirect
    projections: field* | enum_payload* | dereference*
    type: TypeId
    scope_depth: integer
}
```

Slot roots and projections refer to HIR declarations and canonical types. A Slot's type is the type after applying its projection path. Slots represent addressable storage for initialization, assignment, and reads. Pointer values are SSA values; a dereference through one is represented by an `indirect` Slot root with the pointer SSA value recorded as its address source.

An explicitly address-taken structure literal initializes a temporary Slot
before the address instruction reads that Slot's address. The Slot's lifetime
ends with the innermost enclosing lexical block. If that block is a loop body,
its lifetime ends with the current iteration. Keeping the resulting
pointer elsewhere does not extend the Slot's lifetime. A zero-sized temporary
may use a storage-free representation, but its address is non-null and aligned
while it is live. Lowering does not introduce a heap allocation.

MIR instructions represent constants, reads, value transfer, initialization, assignment, field access, pointer address creation and dereference, structure and enum construction, allocation, calls, conversion, print, and control flow. Every instruction records its result and destination when present, operand IDs, resolved type, effects, and source span. Calls refer to a resolved `FunctionId` and retain the checked call signature. The typed print operation reads its operand and carries output/blocking effects. Its source-level contract is defined in [Print](print.md).

Terminator kinds are:

```text
Branch
ConditionalBranch
Switch
Return
Panic
Abort
Unreachable
```

`while`, `break`, and `continue` lower to explicit blocks and edges. Every edge has a stable ID, source block, target block when present, edge kind, and source span.

`panic()` is represented as a terminator with no operands, result, or normal
successor. It terminates the process as defined in
[Panic and Diagnostics](panic-and-diagnostics.md).

## 2. HIR-to-MIR Lowering

Lowering consumes verified HIR and produces one generic MIR template for each
generic HIR function or method and one ordinary MIR function for each
non-generic declaration. A generic template retains symbolic type parameters,
their constraints, and the checked body. The HIR-to-MIR transformation
preserves checked types, declaration identities, argument transfer modes,
selected call targets, variant identities, and source spans.
It does not inspect AST nodes or repeat name resolution, method selection,
intrinsic recognition, or type checking.

The lowering algorithm processes each HIR function in source evaluation order:

1. Create parameter, return, local, and temporary Slots with their resolved types and lexical scope depths.
2. Lower each expression's operands from left to right, emitting a typed MIR instruction for each semantic operation.
3. Lower each `LocationPath` to a MIR Slot root and projection sequence. A value read from that location emits a read or Move instruction according to the HIR transfer mode.
4. Lower structured statements to basic blocks, branches, switches, loop edges, and terminators.
5. Preserve HIR source spans on the instructions, blocks, and edges generated from each source construct.

Every HIR operation has one defined MIR lowering. A HIR construct without a MIR lowering is a compiler error.

## 3. Generic MIR and Monomorphization

Generic MIR is the reusable analysis form. A template contains symbolic type
parameters and symbolic type properties wherever the checked operation depends
on a constraint. It is still a complete CFG: all blocks, edges, transfer
operations, call targets, and source spans are explicit. A
generic call records the callee declaration and its type-argument expressions;
it does not require a concrete function body at this stage.

Generic MIR verification checks type consistency of the lowered template:
operand and result types, storage types, call signatures, symbolic
substitutions, and predicates required by operations. This verifies that
lowering preserved HIR's checked meaning; it does not repeat source name
resolution or infer types from source syntax. A mismatch is a compilation
error and cannot be deferred to LLVM lowering.

The compiler processes generic MIR in two phases. The first phase analyzes each
template once:

1. Verify the lowered generic CFG and all symbolic types.
2. Compute symbolic type properties and required predicates, including
   `KnownCopy`, `KnownNonCopy`, and `Requires(T: Copy)`.
3. Compute effect summaries to a fixed point over the generic call graph.
4. Run effect-bound and pointer analyses using those symbolic properties.
5. Verify and store the resulting generic summaries on the template.

The second phase collects and materializes only the concrete functions needed
by the selected entry points and reachable calls:

1. Start with the entry function and every externally required concrete root.
2. At a generic call, substitute the caller's concrete type arguments and
   resolve the callee's arguments from the call signature and constraints.
3. Normalize the ordered type arguments and use
   `(FunctionId, canonical type arguments)` as the instance-cache key.
4. Create one concrete MIR instance per cache key, substitute symbolic types,
   predicates and effect summaries, and enqueue
   its reachable calls.
5. Resolve concrete type properties, field and enum layouts, and target ABI
   classification for the instance.
6. Run final verification on the substituted instance, including concrete
   operation and call types, predicates, layouts, and ABI facts.
7. Pass the instance to LLVM lowering only if final verification succeeds.

If an instance is requested recursively, the cache entry is created before its
body is expanded; recursive calls therefore refer to the same instance. A
completed generic summary is reused as a proven analysis result after
substitution. Generic effect and pointer analyses are not rerun from scratch
for every concrete instance; concrete verification checks substituted facts
and performs the representation-dependent work deferred by the generic phase.
Concrete verification does not make an otherwise invalid generic definition
valid: HIR has already checked definition legality, and generic MIR
verification has already checked symbolic type consistency.

Generic analysis is independent of target layout. Concrete layout and ABI
classification happen only after type substitution and are part of concrete
MIR preparation.

## 4. Analysis Facts

Effect summaries and pointer proof results are analysis facts attached to MIR instructions, blocks, and edges. They are annotations on MIR rather than additional IR layers. Their static acceptance rules are defined in [Semantic Model](semantic.md) and [Effect System](effect-system.md).

Function dependency summaries are explicit entries mapping a returned projection to
formal parameter projections. Call-site analysis substitutes actual dependency
sources into those entries; the summary is not a set of unqualified parameter
indices.

Resource release occurs only through explicit source operations. Return,
`break`, `continue`, and loop edges preserve source evaluation and control flow;
they do not insert release operations.

## 5. MIR Invariants and Verification

Before generic analysis, every local and temporary has one declared symbolic
type and initialization role. Every operand and destination has a resolved
symbolic type. Every call has a resolved declaration, checked generic
signature, and recorded type-argument expressions. Every field and variant
operation refers to a resolved declaration. Every branch target exists, and
every CFG edge has consistent source and target relationships.

After semantic analysis, each operation satisfies its type, effect, pointer,
and control-flow requirements.

The generic verifier runs after template construction and after generic
analysis annotation. The concrete verifier runs after substitution and ABI
preparation, and immediately before LLVM lowering. A verifier failure prevents
later compilation stages.

These checks have distinct responsibilities. HIR checks whether a generic
definition is legal under the language rules and its declared constraints;
generic MIR checks type consistency of its lowered symbolic operations;
concrete MIR checks each final instance after substitution and target
preparation. None of these phases may defer a known type inconsistency to the
LLVM backend.

## 6. MIR Pipeline

The compiler constructs and validates MIR in this order:

1. Consume verified HIR.
2. Lower declarations into generic MIR templates and ordinary MIR functions.
3. Verify the generic CFG and symbolic operations.
4. Compute symbolic type properties and generic effect summaries.
5. Run generic effect and pointer analysis once per template.
6. Verify and retain generic analysis summaries.
7. Collect concrete monomorphization roots and reachable generic calls.
8. Instantiate concrete MIR using the cache key `(FunctionId, type arguments)`.
9. Substitute types and summaries, resolve layouts, and classify the target ABI.
10. Verify each concrete MIR instance.
11. Pass only verified concrete MIR instances to LLVM lowering.

LLVM representations, target layout, ABI classification, and lowering are defined in [LLVM IR Design](llvm-ir-design.md).
