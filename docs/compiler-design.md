# Ryo Compiler Design

This document records architectural decisions, phase boundaries, and invariants
that are not adequately expressed by implementation code or language
specifications. Language specifications define source behavior; tests define
observable behavior. This document explains why the compiler is divided into
phases and what each phase must guarantee to the next.

## Phase ownership

| Phase | Owns | Required handoff |
| --- | --- | --- |
| Parsing | Grammar and local normalization | Syntax and context-dependent ambiguity |
| Module loading | Module identity and dependencies | Complete graph for name resolution |
| Name resolution | Declaration identity, scopes, and visibility | Bound declarations without type inference |
| Type checking | Source validity, canonical types, and constraints | Checked semantic facts |
| HIR lowering | Explicit checked operations | Resolved declarations and types |
| MIR lowering and analysis | Control flow, storage, effects, and obligations | Preserved types and source behavior |
| Concrete preparation | Substitution, layout, and ABI decisions | Discharged symbolic obligations |
| LLVM backend | Target representation and ABI classification | Verified target IR |

An implementation may combine traversals for efficiency, but it must preserve
these ownership boundaries. A later phase can reject a broken contract; it
cannot make a semantic decision assigned to an earlier phase or silently repair
its result.

## Semantic ownership and identity

The parsed AST is immutable and contains source syntax and locations, not
semantic results. Resolved declarations, inferred types, selected operations,
access capabilities, and conversions belong to compilation-owned semantic
state. This allows syntax to be checked in different contexts without stale
bindings being retained in the AST.

Each semantic decision has one authoritative owner. Module loading owns module
identity and dependency edges; name resolution owns declaration bindings; the
shared HIR type table owns canonical type identity; type checking owns
source-level validity and constraints; HIR records checked operations;
MIR records control-flow and storage facts; the backend owns physical ABI
decisions. Later phases consume those results rather than reconstructing them
from source spelling.

Type identity is shared from checking through HIR and MIR. This avoids lossy
per-phase type translations that could change nominal identity, aliases, or
generic instantiations. Lowering and IR copying must preserve identity and all
references to it. Unresolved inference variables or unbound names cannot cross
the checked-HIR boundary.

Checker recovery state, such as a poisoned binding, is not a language type and
must not escape into HIR or MIR. Recovery exists to suppress cascading errors;
it does not authorize later phases to reinterpret or repair an invalid
program.

## Parsing and name resolution boundaries

The parser may normalize only forms whose meaning follows from local grammar.
When declaration identity, type information, or value category determines the
meaning, the AST must retain the ambiguity for semantic analysis.

Name resolution is identity-based rather than spelling-based. In particular,
a generic parameter takes precedence over an equally named nominal type in its
active generic scope. A selector that denotes a module must remain a module
lookup when that lookup fails; it must not fall back to value lookup and change
the meaning of the source after an error.

## Constraint and lowering contracts

Type checking owns source-level compatibility and retains source provenance as
requirements propagate through generic calls. Requirements on rigid generic
parameters remain symbolic until specialization; forcing them into concrete
types during checking would make generic validity depend on an arbitrary
caller.

HIR is the first representation where checked meaning is explicit. It carries
canonical type identity and selected semantic operations, including accepted
conversions. Later phases consume these decisions rather than rechecking
whether source expressions are compatible. HIR verification protects this
representation contract; it detects invalid compiler state rather than
providing a second interpretation of the source language.

MIR may restructure operations into control flow, but it must preserve
evaluation order, panic and effect behavior, continuation targets, and canonical
type identity. Analyses and optimizations must use the checked facts rather
than infer new source-level meaning.

## Compile-time evaluation

Generic constant specialization is owned by the semantic service. It retains
immutable source declarations because branch selection depends on concrete
arguments. Each invocation owns isolated scopes and checked facts; the service
owns instance identity, successful results, cycle detection, and resource
budgets. Ordinary constant resolution cannot read mutable execution frames.
This enforces the same constant-expression boundary in local `const`
initializers and type construction.

Symbolic applications retain declaration identity, complete arguments, and a
result contract. Concrete preparation requests their values from the semantic
service and materializes the resulting scalar or aggregate through ordinary
IR operations. It does not resolve source names or check discarded branches.
Type-table compaction and retained semantic state have different index spaces;
transfers preserve nominal symbols and translate every embedded type reference,
including references inside application arguments and aggregate constants.
No table index can be used as a cross-table identity.

## Storage and generic analysis

Storage identity and lifetime are observable through pointers, slices, deferred
calls, handlers, and external calls. A storage slot may be reused only when
analysis proves that no surviving alias can distinguish the reuse. Values
whose addresses are observed or whose lifetimes overlap require distinct
storage; keeping address-free values in SSA remains an implementation choice
that must preserve this invariant.

For source variadics, checking owns the element signature, the parameter's body
slice type, and each call's fixed-argument boundary and instantiated slice type.
HIR makes packing explicit as a temporary array, its address, and an array-to-slice
conversion. MIR consumes these operations through ordinary storage and effect
lifetime analysis; it does not rediscover variadic semantics from declarations.
For a generic type pack, checking instead binds the pack to the ordered tuple of
trailing argument types and records the call's fixed boundary and tuple type.
Before checking a variadic generic body, checking specializes its parameter list
by tuple arity. The pack becomes an ordinary tuple of independent generic element
types; the body uses the existing tuple rules for indexing, mutation, copying,
and addressability. Each declaration/arity pair owns its checked body, obligations,
and effect summary. Recursive calls reuse the same instance; newly discovered
arities enter the checking work queue. Uncalled pack bodies have no instantiated
shape and are not lowered.

HIR consumes those checked instances as ordinary generic functions, constructs
one tuple argument, and records the flattened element type arguments on calls.
MIR specializes element types without interpreting packs or rechecking bodies.
Declaration signatures remain separate from instance facts so recursive and
cross-instance calls cannot accidentally reuse a caller's type substitution.

Generic MIR remains symbolic until concrete preparation. Effect, resume, and
pointer analyses summarize obligations across calls and substitute canonical
type arguments through the call graph. This avoids rechecking a callee body for
every caller while ensuring that concrete code is emitted only after its
obligations are discharged.

Global initialization uses the ordinary initialization-function path so the
existing control-flow, effect, storage, and reachability rules apply uniformly.
Global locations remain shared roots rather than invocation-owned storage.

## Backend boundary

Source-level type identity is independent of physical representation. The
internal Ryo calling convention and native C ABI are separate contracts; C
layout and ABI classification are target-dependent backend responsibilities.
The backend must consume prepared signatures and must not infer source types,
conversions, pointer validity, or C intent from LLVM's opaque pointer types.

Tuple identity belongs to the shared type table and is determined by the
ordered component types after alias normalization. Type checking records each
tuple construction and its compile-time projection index in HIR; lowering does
not recover tuple meaning from parentheses or recheck index validity. The
backend uses aggregate storage for tuples and preserves component order for
projection and protocol equality. Equality invokes the checked component
operations and never compares padding or storage bytes. Tuple values remain
inside the Ryo ABI; zero-sized parameters are omitted consistently from both
internal signatures and call sites so they cannot shift later machine
arguments.

## Diagnostics and verification

The phase that detects a source error owns its diagnostic. Lowering preserves
the source origin of generated operations so diagnostics can identify the
construct that caused them. Later verification layers protect representation
invariants: HIR checks checked semantic facts, MIR checks symbolic and concrete
structure, and LLVM verification checks target IR. These gates distinguish a
user-facing source error from an internal compiler invariant failure; they do
not duplicate language-level checking.
