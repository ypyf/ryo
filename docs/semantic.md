# Ryo Semantic Specification

This document defines Ryo's value, storage, ownership, Borrow, raw-pointer,
Drop, and dependency semantics, together with the compiler analyses that check
them. Borrow dependency, Owned, Move, Drop, and type checks are always enabled.
The exclusivity rule for `&mut T` is always enabled. `-check-unsafe` only adds
static proofs for raw-pointer address, alignment, target validity, and access
conflicts. Analysis failure is a compile-time error; LLVM IR is generated only
after analysis succeeds.

The input is generic Ryo MIR produced from verified HIR after parsing, name
resolution, access-control checking, type checking, and HIR verification. The
output of this document's generic phase is an analyzed MIR template with
reusable Owner, Borrow, dependency, Drop-effect, and raw-pointer summaries.
Concrete MIR instances are created later by substituting type arguments; their
layout-dependent cleanup and ABI preparation occur after that substitution.

## 0. Compiler Boundary

Borrow checking is an independent compiler module. HIR construction and verification resolve declarations, canonical types, operations, locations, calls, conversions, receiver modes, and transfer modes. HIR-to-MIR lowering converts those facts into generic MIR instructions, Slots, blocks, terminators, and edges. The Borrow checker consumes generic MIR and does not perform parsing, name lookup, overload selection, type inference, operation selection, monomorphization, or LLVM lowering. It returns analysis diagnostics and persists successful ownership, Borrow, dependency, raw-pointer, and Drop-effect facts on the templates; concrete cleanup is performed after instance substitution.

The module interface is:

```text
BorrowChecker::check(GenericMirProgram&, check_unsafe) -> BorrowCheckResult
BorrowCheckResult = { diagnostics }
```

`GenericMirProgram` contains canonical `TypeId` values, symbolic type
parameters and constraints, resolved `FunctionId` values, MIR `Slot` paths,
typed instructions, explicit transfer operations, expression results, and CFG
edge identifiers. Every CFG node, instruction, terminator, edge, and Slot has
a source position. MIR Slots are the storage paths used by ownership analysis;
HIR `LocationPath` values have already been lowered into them. The checker
never reconstructs semantic information from AST nodes or source text.

`BorrowChecker::check` mutates the generic MIR program by attaching Owner,
Borrow, dependency, raw-pointer, and Drop-effect facts and reusable summaries.
It returns diagnostics separately. A successful result leaves the analyzed
templates available to concrete instance preparation.

The implementation is split into four components:

1. `slot` defines roots, field paths, projections, overlap, and move destinations.
2. `cfg` defines basic blocks, exceptional and normal exits, loop back edges, and cleanup edges.
3. `owner_dataflow` computes `Uninit`, `Live`, `Moved`, and `Dropped` states and validates state merges.
4. `loan_dataflow` computes Borrow liveness, dependency propagation, exclusivity conflicts, escape paths, and loop-back-edge constraints.

These components exchange immutable symbolic `TypeProperties` and typed CFG records. They do not call the parser or the expression checker.

The compiler invokes the checker after verified HIR has been lowered to generic
MIR and before monomorphization. The checker reports diagnostics without
producing LLVM IR. A failed analysis prevents concrete instance creation and
LLVM lowering.

## 1. Type Pre-Analysis

For each symbolic type, the compiler computes a `TypeProperties` record:
identity, Copy/Owned classification when known, Borrow dependency shape, Drop
requirements, field and variant declarations, and predicates needed to decide
the unresolved properties. Concrete layout, field offsets, enum encoding, and
the Drop entry are deferred until the type arguments are substituted. A
variant's logical labels and payload declarations are available during generic
analysis; its target-dependent `EnumLayout` is created for each concrete
instance.

Scalar types and `*T` are Copy. A user-defined structure, enum, or new type is
Copy only with the explicit empty marker method `func (T) Copy() {}` and Copy
stored values; otherwise its classification is Move-only or Owned according to
its representation. A Heap structure is Owned. Borrow types may occur in
fields, variant payloads, generic arguments, parameters, and return types. A
by-value ownership cycle is rejected. A Borrow dependency that cannot be
represented or proven through the type's transfers is rejected.

`Vec[T]` is Move-only. The storage and lifetime rules for `string` and
`Vec[T]` are defined in [String and Byte Storage](string-and-byte-storage.md).

Type identities needed by HIR type checking are instantiated by complete
type-argument sequence. The cache key is the declaration plus that sequence.
This type instantiation supplies symbolic or concrete type properties to the
checker; it does not create a function body instance. Copy/Owned classification
and Borrow dependency shape are computed recursively over all payloads. A
by-value recursion or an invalid Borrow dependency is reported at the
type-argument use site.

Type checking proceeds as follows:

1. Build symbol tables and check duplicate names, type-parameter counts, fields, and variants.
2. Resolve type expressions and instantiate generic variants.
3. Resolve method calls, field access, variant construction, assignments, and control flow, and compute expression types.
4. After function-body types are known, lower the checked bodies to generic
   MIR and perform the analyses defined below on those templates.

There are no implicit value conversions. Explicit conversions accept only Copy types in the same scalar family. Method calls use the receiver's static type. A `Location`-category `T` receiver may be implicitly Borrowed to match an `&T` or `&mut T` receiver. Function arguments follow the same rule: a `T` location passed to an `&T` or `&mut T` parameter is implicitly Borrowed for the call. An existing compatible Borrow value may also be passed directly.

A `switch` pattern must be visible in the current file and must cover every visible variant exactly once. A file cannot switch over an enum containing private variants declared in another file.

### 1.1 Symbolic analysis properties

For a type parameter, a property is represented by the strongest fact proved
from its declared constraints:

```text
KnownCopy
KnownNonCopy
Requires(T: Copy)
Unknown
```

The same form is used for Borrow shape, raw-pointer obligations, and Drop
requirements. An operation
that needs a concrete fact either succeeds from `KnownCopy`/`KnownNonCopy`,
records the corresponding predicate for later substitution, or reports a
generic-body error when the declaration provides no way to prove the fact.
Conditional Owner transitions and Drop effects retain the predicate that
guards them. These symbolic facts are the inputs to the generic dataflow
passes and are instantiated later with the concrete type arguments.

### 1.2 Storage and value model

Structure fields may contain Copy values, Owned values, or Borrow values, and
every field is initialized. Recursive by-value ownership is a compile-time
error. Partial moves are not supported. Copy values are duplicated; non-Copy
values are moved. A non-Copy structure, enum, or new type is Owned and carries
the responsibility for destroying its object. Raw pointers are Copy and do not
carry ownership.

The transfer rules are:

| Operation | Copy | Owned | Borrow |
| --- | --- | --- | --- |
| Assignment | Copy | Move; source becomes invalid | `&T` copies; `&mut T` moves |
| Argument | Copy | Move to the parameter | Shared or exclusive call Borrow |
| Return | Copy | Move to the caller | Transfer the Borrow dependency |
| Field or variant construction | Copy | Move into the destination | Store the dependency |
| `drop(x)` | No operation | Destroy the object | End it after dependent uses |

`T{...}` constructs a value in the current stack or temporary destination.
`new(T{...})` creates an Owned Heap value for a nonzero-sized type. A zero-sized
value has a nonzero, correctly aligned address that may be shared with other
zero-sized values; its address is not an identity token and no storage is
allocated or released. Allocation failure terminates the process immediately
without cleanup. Moving an Owner does not change the object's address.

Reading, Borrowing, or dropping a moved source is a compile-time error. A
moved location may be assigned a new value. Field assignment evaluates the
new value, drops the old value, and then commits the new value. A source object
or field cannot be moved, dropped, or replaced while a conflicting Borrow is
active.

A function returns at most one value. An Owned result is placed in the return
slot before remaining locals are dropped. A result containing a Borrow also
transfers its dependency set; every source must remain valid for the complete
use interval of the returned value. Returning a Borrow from a local Owner or
temporary that is cleaned during the return is invalid.

Enum construction copies a Copy payload and moves an Owned payload into the
active variant. Dropping an Owned enum destroys only the Owned payload of its
active variant; inactive payload storage is never read. Variant assignment,
argument passing, return, and field storage follow the same Copy/Owned rules.

## 2. Analysis State

The compiler converts each generic function template to a CFG. A basic block
contains straight-line statements and ends in a branch, jump, or return. A
`while` has a condition block, body entry, back edge, and exit block. `break`
jumps to the exit; `continue` jumps to the condition. Return and runtime-fatal
edges have no successor. The same CFG is copied for a concrete instance only
after type substitution; the generic facts below are attached to the template
and then specialized for that instance.

Each CFG point stores:

```text
owners:  Slot -> OwnerState
borrows: BorrowSlot -> BorrowState
loans:   LoanId -> Loan
temps:   temporary Owned stack
```

`Slot` is a root and a projection sequence. A projection selects a structure
field or an active enum payload. `OwnerState` is `Uninit`, `Live`, `Moved`, or
`Dropped`, optionally guarded by a symbolic type predicate. Copy locations are
absent from `owners` when Copy is proved; a `Requires(T: Copy)` fact records the
predicate needed to omit them after substitution. `BorrowState` is `Uninit`,
`Live(LoanId)`, or `Moved`; a Borrow variable owns no Heap object.

A `Loan` contains the root Owner, projection, permission (`Shared` or `Mutable`), creation position, loop depth, and dependency sources. A BorrowSlot also stores the dependency set of the value in that slot. Dependency sources are Owner slots or BorrowSlots; transfers copy or move the set according to the value's Copy/Owned classification.

Two Slots overlap only when they have the same root and one projection is a prefix of the other, or when their first differing projections designate the same storage. Slots with different roots are disjoint. Distinct structure fields are disjoint. A whole-object operation overlaps every projection under its root. Enum payload projections overlap the enum itself and each other because only one payload is active and the representation may be optimized. A field-level Borrow therefore conflicts only with accesses to the same field, an enclosing Slot, or an overlapping projection. The checker uses whole-object overlap for object Move, object Drop, object replacement, raw address acquisition, and any operation that can change the object's address or representation.

## 3. Owner Data Flow

Owner analysis traverses the CFG forward. Owned parameters are `Live` at function entry. A local does not exist before declaration and receives the state produced by its initializer. Every edge carries a complete `FlowState`; unreachable edges do not participate in merges.

The state transitions are:

- Reading an Owned Slot requires `Live` and leaves it unchanged.
- Moving an Owned Slot requires `Live`, changes the source to `Moved`, and gives the destination `Live`.
- Constructing an Owned variant moves the Owned payload into the active payload and copies a Copy payload. Enum pattern tests read the tag without moving the scrutinee. A successful binding moves an Owned payload and marks its source `Moved`, or copies a Copy payload and keeps the source live; `discard` explicitly discards the active payload. Match branches retain their path-specific states until the merge.
- `drop(x)` requires `Live` and no conflicting Loan, performs Drop, and changes the state to `Dropped`.
- `x = expr` analyzes `expr` first. A `Live` target is dropped; an `Uninit` or `Moved` target is not dropped; the target then becomes `Live`. Assignment to `Dropped` is an error.
- A local declaration uses a new name only. A successful Owned initializer produces `Live`.
- A value-receiver call Moves the receiver to the callee. A Borrow-receiver call leaves the Owner state unchanged.
- A return writes the result to the return slot, transfers its Borrow dependency set, verifies that every dependency outlives the returned value, cleans remaining `Live` Owners, and does not participate in later merges. A dependency on a local Owner or temporary cleaned by the return is rejected.

The checker applies these transitions to local bindings, parameters, value-receiver method calls, function arguments, return expressions, `drop`, `switch` payload bindings, and Borrow expressions. It snapshots Owner states at `if` and `while` control-flow boundaries. Ordinary branch merges use the path-sensitive rule in Section 4; loop back edges require consistent outer Owner states. Loan records are attached to Borrow bindings and are released at the last counted use or scope exit.

Call arguments are checked in source order. An Owned argument is consumed when the parameter is Owned. An implicit or explicit `&T` or `&mut T` argument creates a call loan that remains active through argument evaluation and is released when the call completes. Two call arguments that create overlapping conflicting loans are rejected before the call is accepted. A value-receiver method call consumes the receiver; Borrow-receiver calls keep the receiver Owner live.

For `x = x`, the right-hand-side Move and left-hand-side write name the same Slot and are rejected. A moved local can be restored to `Live` by one new assignment. Reading, Borrowing, or dropping it before that assignment is rejected. `Dropped` is terminal and cannot be reinitialized.

## 4. CFG Merges and Loops

At an ordinary merge, ownership is merged by path. If one incoming path is
`Moved` or `Dropped` and another is `Live`, the value is treated as consumed
for later uses; the live incoming path receives cleanup before the merge.
Other incompatible states remain errors. A local declared inside a branch is
cleaned before branch exit and does not enter the outer merge. An `if` without
`else` uses the input state for its false edge.

Let the state at a `while` condition entry be `H`. The condition cannot change an outer Owner state. The false edge enters the exit with `H`. Normal body completion and `continue` clean loop locals and must produce `H` for the back edge. Each `break` cleans loop locals and must produce `H` before entering the exit. Inconsistent states are errors; no permissive merge is used.

Every Owner and Borrow declared in the loop body is cleaned on every back edge, `break`, and `return` in reverse order. No Loan may appear on a back edge. A Borrow created in the body cannot escape through `break`. A Borrow created outside the loop may pass through `break` but cannot pass through the back edge.

## 5. Borrow Dependencies and Conflicts

Ryo uses non-lexical lifetime (NLL) analysis: Borrow validity is based on
control-flow liveness and last reachable use, not only on lexical scope. Ryo
has no source-level lifetime parameters, outlives clauses, or annotations
relating a returned Borrow to an input Borrow. The types `&T` and `&mut T`
specify access permission; the compiler infers provenance and valid use
intervals from MIR and function bodies.

For every Borrow local, the compiler computes CFG liveness. For each block, `Use[b]` contains BorrowSlots read before their first definition, and `Def[b]` contains BorrowSlots initialized, moved, or reassigned. It iterates to the least fixed point:

```text
LiveOut[b] = union(LiveIn[s] for s in successors(b))
LiveIn[b]  = Use[b] union (LiveOut[b] - Def[b])
```

Terminal blocks have empty `LiveOut`. A Loan is active when its BorrowSlot is in `LiveIn` or is used by the current statement. A temporary Borrow ends after the last statement that uses it. Borrow reassignment evaluates the new Borrow, ends the old Loan, and stores the new Borrow in that order.

The checker separates BorrowSlot liveness from dependency liveness. A BorrowSlot is live when a future CFG path reads it or when its value has been transferred to a destination whose use continues. A source Loan is live while any live Borrow value, including a value stored in a field, enum payload, return slot, or call result, depends on that Loan. A transfer ends the source slot's liveness only when the transfer is a Move; a Copy transfer of `&T` leaves both values live. The last-use point is the first program point after which no reachable path reads or transfers the value. The checker ends a local Loan at that point and emits no cleanup operation for the Borrow itself.

For each Borrow-bearing expression, the checker computes a dependency expression. A dependency expression is a set of source paths guarded by CFG predicates:

```text
Dependency ::= { (guard, source_path) }
```

Creating a Borrow adds the source path under the current guard. Copying, moving, field storage, variant storage, and returning substitute the source expression into the destination expression. At a CFG merge, entries with the same source path are joined by guard disjunction; entries with different source paths are retained. A source is required at a program point when at least one reachable guard selects it. This preserves branch information inside a function and degrades to the union of all reachable sources when the caller cannot observe the guard.

The checker derives a function dependency summary from every reachable return path. The summary maps each returned projection to explicit formal Borrow parameter projections, receiver projections, and retained field projections on which it depends, together with the path guard. A call substitutes the actual dependency expressions for the corresponding formal sources. An internal call without a complete summary is a compile-time error. A concrete MIR instance receives the template summary after type arguments and payload projections are substituted. A returned or stored Borrow is accepted only when every substituted source remains valid for the complete destination use interval.

Dependency propagation uses the following fixed-point algorithm:

1. Initialize `DepIn[entry]` from parameter and receiver sources. Initialize every other `DepIn` and every function summary to the empty relation.
2. For each CFG edge, propagate `DepOut[block]` to the successor under the edge guard. At a merge, join equal source paths by guard disjunction and retain distinct source paths.
3. For each statement, apply its transfer function. Borrow creation adds a source path; Copy and Move substitute the source expression; field and variant stores project the expression; a call substitutes the current actual expressions into the callee summary; and a return records the expression for the returned projection.
4. For each function in a recursive call-graph SCC, repeat steps 2 and 3 until no `DepIn`, `DepOut`, or summary relation changes. The relation domain is finite because sources are formal parameters, receiver projections, and declared destination projections.
5. Reject a return or store whose final relation contains a local Owner, a temporary, or an unresolved call source. Reject a call whose callee summary is unavailable or whose substituted source does not remain valid for the destination use interval.

The summary calculation is independent of runtime representation. It records provenance and guards for static checking; it does not insert a source identifier into a Borrow value.

Creating a shared Borrow with `&x` or `&x.field` requires a `Live` root Owner
and no active Mutable Loan under that root. Creating a mutable Borrow with
`&mut x` or `&mut x.field` requires a `Live` root Owner and no active Loan
under that root. A Borrow expression can initialize a typed local or infer
its type with `:=`; a typed local does not automatically borrow its initializer.
A matching Borrow parameter applies the same rule implicitly for the duration
of a call. Success registers a Loan and sets the Borrow variable or call
transfer to `Live(LoanId)`.

Access rules are:

- Reading a Copy field requires no overlapping Mutable Loan unless the access uses the corresponding Borrow.
- Writing a Copy field requires no overlapping Loan unless the write uses the corresponding `&mut` Borrow. Field replacement, Move, Drop, and raw address acquisition require no Loan overlapping the complete affected object unless the operation is performed through the current exclusive Borrow without changing the root address.
- `&T` can be copied. Assigning `&mut T` to another `&mut T` moves it.
- An `&mut T` location reborrows as `&T` for a shared Borrow initializer, assignment, or call argument. It reborrows as `&mut T` for a matching call parameter. The source remains usable after the reborrow's last use; it cannot be used in conflict with an active reborrow.
- An `&T` argument holds a Shared Loan for the call. An `&mut T` argument holds a Mutable Loan. The temporary Loan ends when the callee returns.
- An implicit or explicit method Borrow lasts from receiver evaluation through the complete dependency interval required by the call result and arguments. It ends at method return when no retained value depends on it.
- A Borrow may be stored in a field, variant, or return slot. The checker transfers its dependency set with the value and rejects the operation when a source does not outlive the destination or when the transfer cannot be proven.

Two Shared Loans under one root coexist. Shared and Mutable conflict, as do two Mutable Loans. Loans under different roots do not conflict. Every loop back edge requires that no Loan is active.

`*T` is a non-owning, Copy raw pointer. `addr(x)` obtains a raw address and
does not create a Borrow value. A raw pointer may be copied, passed, or
returned, but does not extend target validity. It cannot move, drop, or replace
an object. Dereference requires a valid address, alignment, live target, and
non-conflicting access; the compiler checks these obligations only when
`-check-unsafe` is enabled. Ryo has no `unsafe` block. For a zero-sized type,
the pointer is only guaranteed to be nonzero and correctly aligned, and may be
shared with another zero-sized object.

### 5.1 Generic Summary Instantiation

Owner transitions and Drop effects use the same substitution boundary. A
conditional transition or effect guarded by `T: Copy`, a Borrow shape, or a
Drop predicate is retained in the generic summary. Concrete instance
preparation evaluates the guard from the substituted `TypeProperties`, then
materializes the corresponding state transition, cleanup operation, or Drop
entry. A guard that cannot be proven is a generic analysis error, not a reason
to guess a representation.

### 5.2 Limits of Inference

A function whose returned Borrow always comes from one parameter can have that
relationship inferred without an annotation. When a result may come from
several inputs and the caller cannot distinguish the path, the summary requires
every possible source to remain valid for the result's use interval. For
example, a function that returns either `a: &T` or `b: &T` depending on a
condition may force the caller to retain both sources. If a dependency cannot
be traced, a callee summary is unavailable, or a required source cannot be
proved live, compilation fails. Ryo has no signature annotation with which to
state a Borrow relationship for the caller; an annotation in another language
would still have to be checked against the function body.

This limits APIs whose Borrow relationships must be stated independently of
an available body, and can reject safe programs when control-flow or alias
facts are lost at a call boundary. The current compilation unit contains the
bodies used for summary inference; a separately compiled or opaque function
cannot supply a Borrow-return contract through source declarations alone.
The prohibition on loans across loop back edges and the requirement that outer
Owner states agree on loop back edges are additional checker restrictions;
lifetime annotations alone would not remove them. Ordinary branch merges use
the path-sensitive consumption rule in Section 4 rather than requiring all
incoming Owner states to be identical.

Conservative dependencies can keep a Borrow live longer, blocking a Move or
mutation and requiring a different program structure or an Owned transfer.
Such alternatives may increase allocation or copying costs; the Borrow itself
has no fixed runtime lifetime-tracking cost. Explicit lifetime relationships
in a language such as Rust can express some contracts that Ryo cannot state,
but do not by themselves make Borrow values faster at runtime.

## 6. Drop and destruction

An Owned local is dropped at scope exit in reverse initialization order. A
function transfers its result first, then drops remaining Owned locals from
inner scopes outward. `drop(x)` explicitly destroys an Owner; using `x`
afterward is invalid. A moved or uninitialized location is skipped.

Each structure type may define one `Drop` method. Destruction invokes user
`Drop` first, destroys Owned fields in reverse declaration order, and releases
nonzero storage last. `Drop` receives `&mut T`, cannot move or drop fields,
allocate, block, panic, or start an asynchronous task, and does not return an
error. The transitive `Drop` call graph must satisfy the same restrictions.

A new named structure uses only its own user-defined `Drop`; its underlying
type's user-defined `Drop` is not inherited. Owned fields still follow the
normal destruction sequence. An alias has its target's Drop behavior.

At an ordinary branch join, a value consumed on any incoming path is
unavailable after the join; live incoming paths are cleaned up. Loop back
edges require the same outer Owner states on every iteration. Loop locals are
cleaned on back edges, `break`, `continue`, and `return`. No Borrow may remain
active on a loop back edge. Panic and runtime-fatal termination run no pending
Drop.

## 7. Method-Call State Transitions

An Owned field cannot be consumed by a value-receiver call because partial
moves are prohibited. A shared or mutable Borrow of a field continues to
protect the root Owner.

Method resolution filters methods visible in the current file and selects one declaration:

1. A value receiver requires a `Live` Owned Slot or Owned temporary and Moves it to the callee.
2. An `&T` receiver uses an existing `&T` Borrow, a shared reborrow of `&mut T`, or an implicit shared Borrow of a `Location`-category `T` receiver. Its Shared Loan remains active for every returned or stored value that depends on the receiver and ends at the last dependent use. It ends at return when no retained value depends on it.
3. An `&mut T` receiver creates a mutable Borrow and uses the resulting BorrowSlot. A mutable receiver suspends and then restores the original slot.
4. After receiver evaluation, explicit arguments are evaluated in source order. Each Owned argument is moved to a call temporary immediately after successful evaluation.
5. The return value enters an expression temporary. An untransferred Owned result is dropped in reverse temporary-stack order.

The method body uses ordinary Owner and Borrow analysis. Receiver access and parameter permissions are determined statically at the call site.

## 8. Temporary Values and Cleanup Plans

The expression checker returns `(Type, ValueKind, CleanupStack)`. Each Owned expression result enters a temporary slot. Transfer to a variable, field, argument, or return slot removes it from the stack. Untransferred slots are dropped in reverse order at expression end.

Calls, method calls, variant construction, structure construction, and field assignment emit source-order evaluation steps. Expression temporaries are dropped in reverse order before control leaves the expression. Condition temporaries are cleaned before branch entry; `while`-condition temporaries are cleaned before body entry or loop exit.

Each scope maintains an Owner stack in initialization order. Normal exit, `break`, `continue`, and `return` traverse the innermost stack in reverse order. `Live` executes Drop and becomes `Dropped`; `Moved`, `Uninit`, and already-cleaned locations are skipped. Control transfers only after cleanup. Loop-body locations are cleared independently on all back and exit edges.

Field assignment has this fixed order: evaluate the new value and its dependency set, verify that every dependency remains valid for the destination field's use interval, end the old field's related Borrow when no dependent value remains, Drop the old field object, write the new field, and transfer the new source and dependency set. Created temporaries are cleaned in reverse order. A nested lexical block is the source-level mechanism for ending local Borrow bindings declared in that block before the enclosing block continues; transferred Borrow values remain active at their destinations.

## 9. Drop-Effect Analysis

The compiler computes an `EffectSet` containing `Alloc`, `MoveOwned`, `DropOwned`, `UnsafeDeref`, `Block`, `Spawn`, `Fatal`, and `Call`. Atomic operations have fixed effects. Calls add callee summaries. A conditional, loop, or `switch` uses the union of all reachable-path effects.

Ordinary function summaries are the least fixed point over strongly connected components of the call graph. Ordinary recursive functions are allowed. The `Drop` call graph is checked separately and cannot contain a cycle. Every function reachable from `Drop` must exclude `Alloc`, `MoveOwned`, `DropOwned`, `UnsafeDeref`, `Block`, `Spawn`, and `Fatal`. A violation is reported at the first offending call.

The compiler-generated destruction entry is excluded from source effect summaries. It calls user `Drop`, then destroys Owned fields in reverse order. Source code cannot call `Drop`; the cleanup plan and generated entry determine every destruction count.

## 10. Diagnostics

Every diagnostic contains a file, line, column, error category, and involved Slot or Loan. Diagnostics identify the source position and the involved Slot, Loan, declaration, or control-flow edge. A diagnostic does not change the program state or continue compilation with an invalid analysis result.
