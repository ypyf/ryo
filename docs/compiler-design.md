# Ryo Compiler Design

This document describes the Ryo compiler architecture and its design rationale. It covers phase responsibilities, semantic data ownership, IR representations, analysis and lowering algorithms, and the invariants verified at phase boundaries.

Language behavior and program validity are defined in the domain
specifications, including [Type System](semantic.md), [Constants](constants.md),
[Effects](effect-system.md), [Fixed-Size Arrays](fixed-arrays.md), and
[Modules](modules.md). Those
specifications are authoritative for source semantics. This document explains
how the compiler implements them; [Implementation Status](implementation-status.md)
records coverage separately.

## Phase Responsibilities

| Phase | Responsibility | Output requirement |
| --- | --- | --- |
| Parser | Recognize grammar, retain source forms needed later, and perform syntax-local normalization. | Syntax-only AST with explicit forms for ambiguities that name resolution and type checking resolve. |
| Module loading | Resolve module paths and construct the deduplicated dependency graph. | Module identities and dependency edges separate from symbol-import declarations. |
| Name resolution | Bind identifiers to declarations and scopes, applying module visibility. | Resolved declaration identities; unresolved or ambiguous names are errors. |
| Type checking | Infer expression types and generic type/value arguments, solve constraints, validate definitions, method owners, interface instances and effect implementations, and check handler uses. | Canonical types, complete kinded generic arguments, resolved calls and handler requirements, and source-boundary identities. |
| HIR lowering | Expand forms that require resolved names or types; make semantic operations explicit. | Typed HIR with canonical types and resolved operations, independent of source spelling. |
| MIR lowering | Normalize control flow and make storage and runtime operations explicit. | Typed MIR whose operations and edges preserve verified HIR semantics. |
| MIR analysis | Check effect bounds, resume usage, and pointer obligations over the CFG. | Verified summaries with explicit assumptions and unresolved proof obligations. |
| Concrete preparation | Substitute generic arguments, materialize method implementations, lower continuations, and prepare target layout and ABI. | Concrete MIR and generated helpers with all representation decisions verified before LLVM. |

The phase division is a responsibility boundary; an implementation may run
adjacent phases in one pass, provided each phase's output requirements are met
before later decisions use them. The validation gates below remain distinct
even when their implementation shares traversal code.

### Global storage and initialization

Name resolution binds global references to their source declarations and applies
module visibility. Type checking owns global types and initialization order,
checks initializer expressions with an empty outward effect bound, and detects
direct initialization cycles. These results live in checked facts, not the AST.
HIR publishes global declaration identities, global location roots, and a
compiler-generated initialization function containing ordinary assignments.
MIR preserves these roots as shared storage, distinct from invocation-owned slots.
The initializer is a reachability root during monomorphization and effect
simplification. LLVM emits zero-initialized global storage and a module constructor
that calls the initializer using the ordinary internal ABI. Both HIR and MIR
verify global root declaration identities and types.

### Parser and AST Invariants

`VarDecl` represents both `var` and `const`, retaining the written declaration
kind and shared name, type, initializer, and source span. Statement blocks and
top-level declarations reuse this node; its enclosing position determines scope.
There is no separate global-variable AST node or semantic storage flag.

`VarRef` pairs a `VarDecl` reference with its defining source-file index. Module
variable and constant bindings, including imported bindings, share this reference
type. Declaration collection uses `VarDecl::Kind` to route each binding to
runtime-variable checking or compile-time constant evaluation. `VarRef` carries
source identity; checked types and constant values remain in semantic tables.

The parsed AST is an immutable input to semantic analysis. A type expression
records written names, type arguments, pointer/slice/array structure, written
`const` qualifiers, and source spans. Type checking resolves qualifications
and location access capabilities into compilation-owned semantic facts; it
must not annotate the AST with those results. Generic arguments retain type, integer constant, or Boolean constant
syntax. Type checking resolves a bare name against the declared parameter
kind. The AST retains each syntactically valid interpretation of an ambiguous
type/value form; the responsible semantic phase selects its meaning once.
An inferred array length is represented by the written `_` marker. The marker
is valid only for array literals and initialized variable declarations; type
checking determines the resulting length.

The parser represents `noreturn` in the same result-type slot as an ordinary
callable result, using the internal `Never` type marker. It accepts this marker
only in callable and operation result positions; type checking rejects
`Never` in every source storage-type position. HIR carries `Never` as the
checked result type, so call inference and control-flow analysis use the same
type representation as other non-completing expressions.
An omitted callable result is represented as the canonical unit type. An
explicitly written unit type is accepted in a result position. A Type-owned
method's AST retains its
written owner name without type arguments. Type checking resolves that name to
the owner declaration, makes its generic parameters available in the method's
semantic scope, and records the instantiated symbolic owner type in checked
facts. This works across source files of the same module and does not alter the
syntax tree or add method-level generic parameters.

Calls whose callee is written as an explicit type expression use the same
`Call` AST shape as other calls, with a `TypeConstructor` callee node. A named
call such as `i32(value)` remains a name call until semantic analysis resolves
whether the name denotes a conversion or a function. The type checker records
that resolution; HIR then selects the checked conversion or construction
operation.

Resolved declarations, generic parameter bindings, inferred types, selected
operations, effect results, and storage or layout decisions belong to separate
compilation-owned results. They must not be cached in AST fields, including
`mutable` fields. Rechecking the same syntax with a different module environment
must not reuse bindings from an earlier check. Import declarations retain the
written form, path, module alias, and named-import items; module loading owns
resolved module identities and deduplicated dependency edges, and name
resolution owns the selected symbol identities and local binding names. A
named import is resolved against the exporting module and becomes an ordinary
local symbol binding for checking. Repeated imports retain independent local
bindings while equal dependency edges are merged. HIR stores the resolved
symbol identity, including the owner and member identity of imported variants
and effect operations. It stores no import-specific semantic copy or
unresolved import spelling, and imports add no runtime values.

Module member lookup has one symbol lookup entry for types, effects, functions,
variables, and constants. Selector resolution records the selected declaration
and an explicit result: not a module selection, missing, private, or found.
Constraint collection and expression checking share this result; a failed
module selection never falls back to treating the module qualifier as a value.
Qualified type syntax and named imports use the same symbol lookup. Existence
and visibility diagnostics belong to name resolution; callability and value or
type use are checked only after resolving the declaration.

Selectors whose bases are values retain type-dependent field, property, and
method resolution. Generic method selection can require constraint solving;
it is not forced into the earlier module lookup. The selector cache is scoped
to the active expression and lexical environment. Final checked facts carry
the chosen operations into HIR lowering without repeating name lookup.

Module paths are interned once per compilation as `ModuleId`s. Declaration
indexes use `(ModuleId, identifier)` keys; core types occupy a separate module.
Qualified type syntax and structure literals retain the qualifier separately
from the member name. Resolution reads these components directly and never
serializes or splits a qualified symbol key. Import conflicts compare module
or declaration identities, including variant and operation identities.
Declaration references are indexed directly by `SymbolId` during collection.
Once bound, type and effect validation and declaration dependency graphs use
these identities; they must not scan declaration tables or resolve display names.

Selector binding produces a compilation-owned `SelectorResolution` shared by
constraint collection and final checking, including module functions, owner
types, enum variants, and effect operations. These bindings are scoped to an
expression-checking context so local shadowing and nested handler checks cannot
reuse bindings from another environment. Visibility and argument checks consume
the selected declarations. Effect sets use `TypeId`; interface recursion tracks
pairs of `TypeId`s. Neither serializes semantic identities as strings.

An effect implementation AST retains its effect and target type syntax and
its member declaration kinds. `func` members retain ordinary function bodies;
`control` members retain explicit control bodies. The parser preserves these
forms without resolving owners or inserting resumption. Name resolution binds
the effect, target, and member identities; type checking validates the explicit
implementation and records the selected member kind at handler uses. HIR
lowering consumes those facts to make automatic resumption explicit.

Primitive identity is the declaration identity registered by the core
environment. Consumers recognize primitives through that registry.

The HIR type table is the shared semantic type system for checking and
lowering. The checker creates this table before expression and statement HIR
construction. Checked annotations and child types refer to its records by
`TypeId`; generic arguments distinguish type IDs from constant expressions. Temporary records
used to construct or query a type use the same HIR type structure.

Nominal types, effects, and generic parameters have explicit identities. A
generic parameter shadows an equally named nominal type without acquiring its
fields or methods.
Substitution uses parameter identity, including through pointer and aggregate
types. HIR and MIR identify types through canonical IDs and retain source
spelling for diagnostics. The semantic table also represents types introduced
by analysis, such as `Never`. The table owns interning, alias equivalence, and
generic member instantiation; `TypeSubstitution` owns binding-specific graph
traversals. Lowering paths use these shared semantic operations.

The checker and HIR builder may use compilation-local tables keyed by AST nodes
while those nodes are alive. HIR construction takes over the checker's type
table and preserves its IDs. MIR carries the same type records and IDs
forward. A copied IR owns its copied table. Newly instantiated types extend
that table while preserving existing IDs. The solver's inference variables
remain private to constraint solving and must resolve to HIR types before
verified HIR is built.
HIR and MIR own the semantic data they consume and remain usable after source
syntax and checking state are destroyed.
HIR construction requires complete checked annotations. Failed semantic
checking returns diagnostics and stops HIR construction.

#### Rationale: Syntax and Semantic Ownership

Keeping syntax immutable allows the same parsed input to be checked against
different module environments. Compilation-owned annotations give each check
its own bindings and types. Storing those facts on AST nodes would couple
syntax reuse to invalidation of the previous environment's results.

Retaining ambiguous forms until checking places the decision where declaration
identity and type information are available. For example, both `items[0].len`
and `Factory[3].make()` contain brackets followed by a selector; punctuation
alone cannot distinguish indexing from generic application. The additional
syntax representation preserves both interpretations until checking selects
one operation for lowering.

The shared HIR type table gives checking, substitution, and lowering one
definition of type identity and equivalence. Separate semantic type models
per phase would require translations that preserve nominal identities,
generic substitutions, and alias relationships. A shared table removes those
semantic-model translations. TypeIds are stable within each published graph;
HIR publication removes inference-only nodes and remaps all references together,
preserving canonical type identity.

## Desugaring Boundary

A syntactic normalization is determined entirely by the parsed local grammar.
The parser applies these transformations before name resolution and type
checking. Interface receiver shorthands `self`, `*self`, and `*const self`
normalize to explicitly typed parameters using `Self`, `*Self`, and
`*const Self`, respectively. Pointer forms use the same child-type structure
and qualification as explicit pointer syntax. Type checking subsequently binds
`Self` to the implementing type.

A semantic expansion depends on a resolved name, type, constraint, value
category, or other contextual fact. It happens after those facts are checked
and is recorded in HIR. For example, `value.method(args)` requires method
selection and may require an `AddressOf` operation for its first argument.
Type checking selects the method and validates argument compatibility; HIR
lowering makes the resulting address operation explicit.

AST normalization preserves distinctions needed for subsequent semantic
decisions and source diagnostics under the
[AST ownership rules](#parser-and-ast-invariants).

### Diagnostics and error recovery

Type solver failures retain both conflicting type operands and distinguish exact
type requirements from directed conversions. Type checking renders the resolved
types in diagnostics. A failed structural conversion reports the complete source
and target types, preserving pointer and slice qualification and nesting.

The phase that detects an error owns its diagnostic. `DiagnosticEngine` stores
phase-independent `DiagnosticRecord` values with a phase, severity, primary
location, and optional related origins. Lexer, parser, semantic checking,
HIR/MIR verification, and LLVM lowering return this common payload. MIR records
may retain opaque function and block IDs for error dumps; the diagnostic module
does not depend on IR definitions. The driver attaches file paths and source
text, producing renderable `Diagnostic` values. Parser token spans and lexical
line/column positions share the same source attachment and rendering path.
`DiagnosticEngine` checkpoints support rollback of speculative checks; snapshots support repeated
inference passes. Rendering does not decide which semantic errors to suppress.

A failed local declaration still introduces its name into its lexical scope.
The checker records a `Poisoned` binding without fabricating a type or constant.
Lookup therefore distinguishes an absent declaration from a present declaration
whose semantics failed. Duplicate declarations and shadowing retain their usual
rules. A declaration depending on a poisoned binding is poisoned in turn.

Before collecting constraints for an expression containing poisoned bindings,
the checker visits its independent operands and skips operations requiring the
failed inputs. Callee references are checked as references, rather than as
standalone values. A failed expression may retain a partial type for contextual
diagnostics; a declaration is valid only when checking returned a type and
emitted no error. Assignment location checks and defer call checks require
a checked operand type. Constant initialization uses the same dependency
recovery instead of diagnosing a poisoned dependency as a nonconstant value.

Poison is a checker recovery state, not a language type, `Never`, or an inference
variable. It is not written to AST nodes or lowered into HIR. Existing diagnostic
gates stop HIR construction after semantic failure; later phases do not repair
or interpret poisoned bindings. Recovery continues at independent operands and
subsequent statements rather than suppressing all diagnostics in a block.

### Source Mapping

`diagnostics.hpp` and `diagnostics.cpp` own diagnostic records, accumulation,
source-location calculation, and stream rendering. `source_location.hpp` defines
`SourceSpan` independently of the parser. The driver attaches source text and
file paths; the command-line entry point selects the output stream. The
diagnostics module resolves line and column from source text and span when
both are present. Module-loading errors and semantic diagnostics
use this same conversion before returning their diagnostic records.

Each parsed construct has a source file identity and span. A synthetically
normalized node uses the span of the construct that caused its creation;
unchanged operands retain their own spans. For example, an inserted `Self`
type points to the written `self` parameter, and an implicit address operation
points to the selector base. Compiler-generated entries without a source
expression identify their
generating declaration or test block explicitly.

Constraint records retain origin IDs that the checker maps to these spans;
the solver returns the opaque origins involved in a conflict for the checker
to resolve into diagnostics. HIR and MIR preserve primary and related origins through
expansion, cloning, and instantiation. Source origins are diagnostic metadata,
not a substitute for resolved declaration, scope, or propagation-boundary IDs.
Exact source reproduction and formatting may require tokens and trivia outside
the semantic IR.

### Optional effect diagnostics

Generated test failure handlers carry an explicit role flag and test identity.
Backend reporting selects its behavior from that role and identity.

In test mode, the driver resolves Call and Perform spans to relative file paths,
lines, and columns before instantiation. LLVM emits immutable location records.
Every non-external internal function in a test build receives one hidden origin
pointer to an immutable location record, except a generated test entry and its
generated unit-returning body function, which start origins at their own calls. Calls pass a constant for their source expression; nested calls and
handlers forward the current pointer. The test-only invocation record appends
that pointer after its ordinary six fields, and continuation frames retain the
suspended origin. Ordinary builds have neither the hidden parameter nor the
extra invocation/frame field.

Nested calls and effect forwarding preserve the original caller location.

An already active suspension propagated out of a handler must retain its target
and result. The adapter must not store a normal result on that path, and the
performing frame must propagate it before recording its own handler completion.
Otherwise forwarding to an outer abandoning handler can overwrite that outer
result and incorrectly continue the test.

## Compilation Pipeline

The driver canonicalizes the selected project directory, loads only its
`ryo.toml`, and resolves all ordinary imports beneath that directory. The
root module has the empty project-relative module key; loaded source files
carry `is_root_module` for entry-function validation and lowering. There is
no separate selectable entry module within the project. Standard library
resolution remains independent of the project root.

The Root Module and its transitive imports form the program's module graph.
Each module is a compilation unit.
Declarations within each module may refer to one another regardless of source
order. Module loading and visibility are defined in [Modules](modules.md).
Test blocks are included only by `ryo test`, as defined in
[Testing](testing.md).

In test mode, each test declaration is lowered to a unit-returning body
function and a Boolean-returning entry. The entry invokes the body under an
enclosing `std/testing.Failure` handler, then returns success after normal body
completion. A source `return;` exits the body function and reaches that success
path. The handler boundary is represented by the same `Handle`, `Perform`, and
handler-completion machinery used for ordinary effects.

```text
source files
  -> lexical analysis
  -> parsing, syntactic normalization, and AST construction
  -> name resolution and access-control checking
  -> type checking and constraint validation
  -> HIR lowering and semantic normalization
  -> HIR verification
  -> MIR template construction
  -> verify_generic_mir
  -> generic effect, resume-usage, and pointer analysis
  -> verify_generic_analysis_summaries
  -> monomorphization collection
  -> concrete substitution and summary validation
  -> continuation preparation, target layout, and ABI preparation
  -> verify_concrete_mir (including generated helpers)
  -> LLVM IR lowering and verification
  -> LLVM optimization and verification
```

Type checking establishes canonical type identities, including substituted
generic identities needed by expressions, fields, variants, arrays, and interface
obligations. HIR records those checked identities and retains generic bodies
under their declared parameters. Generic function and method bodies become
reusable MIR templates. Effect and pointer analyses store summaries on those templates.
Monomorphization starts from the selected program or test entries and follows
calls, function-value references, and handler bindings. Instance keys and
handler contexts are described in
[Generic MIR and Monomorphization](#generic-mir-and-monomorphization).

Type checking checks language legality under declared parameters and
constraints. The subsequent validation gates have these inputs and duties:

| Gate | Input and required result |
| --- | --- |
| `verify_hir` | Checked semantic operations, signatures, locations, scopes, and normalized control flow, with inference variables resolved and references bound to canonical identities. |
| `verify_generic_mir` | Symbolic MIR CFGs; verify operand types, substitutions, SSA availability, storage use, and control-flow structure before analysis. |
| `verify_generic_analysis_summaries` | The same CFGs with analysis facts; verify effect bounds, resume usage, summary assumptions and references, and pointer-proof status. |
| `verify_concrete_mir` | Substituted MIR plus generated continuation and ABI helpers; verify concrete operations, discharged assumptions, layouts, lifetimes, and every call ABI. |
| LLVM verification | LLVM structural validity after lowering and after optimization, following successful completion of every preceding gate. |

Non-generic bodies pass the template gates with empty generic arguments.
External declarations have signatures and conservative summaries but no Ryo
body to verify. Each gate rejects violations of its input contract before
passing the program to the next phase. A failed gate prevents output generation.
All gates run in every build configuration; command-line options and build
modes cannot disable them.
Source-level type errors and constraint failures follow
[Type Errors](semantic.md#type-errors).

Type checking validates source types, interface constraints, and pointer
operation types. MIR analysis checks effect bounds, pointer obligations, and
control flow; the verification gates validate each phase's results.
`-check-unsafe` adds pointer proofs and local initialization checks defined in
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md)
without weakening other checks. Optimization preserves the source-language
value, effect, panic, and evaluation-order semantics.

## HIR

### Purpose

HIR represents the semantically checked program through canonical types,
resolved declarations, and explicit operations. HIR lowering expands forms
that depend on checked semantic facts, following the
[Desugaring Boundary](#desugaring-boundary).

The following facts are established before verified HIR is produced:

- resolve every value, type, field, method, constructor, and conversion reference;
- enforce declaration visibility and declaration rules;
- resolve canonical types and instantiate the generic type identities required by type checking;
- check expression, statement, function, method, field, and variant types;
- determine expression value categories and value transfer semantics;
- insert value reads where initialization, assignment, arguments, or results
  require a copy;
- preserve initialization facts for locals and aggregate subobjects so
  `-check-unsafe` can prove reads safe or arrange runtime checks;
- normalize source syntax into explicit semantic operations;
- provide the verified semantic program consumed by subsequent compiler stages.

Generic declarations are checked symbolically before verified HIR is produced.
Type checking verifies that each generic definition is well-formed under its
declared type and integer or Boolean constant parameters and constraints,
including its signatures, type uses, operations, and interface obligations.
A definition cannot rely on a particular future instantiation to become valid.
Monomorphization later produces concrete function bodies from the checked
templates.

### Representation Boundary

`--emit-hir` writes a source-oriented HIR dump containing typed operations,
declarations, value categories, and resolved semantic relationships. A dump
does not change compilation semantics.

The type solver receives canonical type IDs, equations, operation
requirements, and source-origin collections. The type checker consumes name-resolution
results and AST, builds these solver inputs, and separates solving inference
variables from checking requirements. Unification binds only inference
variables. A relation involving rigid generic parameters
is retained as a typed constraint with its source-origin collection. Integer
requirements can default an otherwise unconstrained inference variable;
pointer and equality-comparability requirements cannot be defaulted. An
unresolved required inference variable is reported before verified HIR is
produced. Defaulting and inference failure follow
[Type Inference](semantic.md#type-inference).

#### Type Computation DAG and Constraint Identity

Integer primitive range metadata supplies lossless conversion and common-type
selection. The solver distinguishes type equations from directional conversion
requirements. An unresolved operand may receive the other operand's type as
context; independently known operand types retain their identities.

`HIRTypeTable` owns the canonical type-computation DAG. A `Common` node has
exactly two child TypeIds, and its identity excludes source metadata. Its
structural fields remain immutable after interning; substitution produces
canonical result nodes. The interning index maps structural keys to shared
nodes; keys include constructor kind, declaration or parameter identity,
child IDs, pointer/slice access qualifications, and constant arguments.
Copying the table preserves IDs and its index within the copy.

Interning resolves operand aliases, folds known primitive pairs, and applies
the identities in [Constraint Normalization](semantic.md#constraint-normalization).
It orders the two children for commutativity and applies direct-child
absorption. Each remaining nested computation retains its own node and grouping.
`TypeSubstitution` owns a binding environment and a node-result cache. One
instance covers a complete specialization, including its signature, type and
constant constraints, storage, instructions, and nested type operands in
constant expressions. Shared subgraphs are substituted once within that
operation. Constraint sets merge requirements that become identical after
substitution.

Type interning establishes identity only. Nominal definitions are published
through `HIRTypeTable::define`; publishing a definition starts a new definition
revision and invalidates existing instance completion results. This includes
HIR publication of field, variant, and type declaration identities. Consumers
must not mutate published nominal definitions directly.

The type table indexes definitions by symbol and queues newly interned nominal
instances. Within a definition revision, each instance is completed once;
completion substitutes its members and completes newly encountered dependencies.
An in-progress instance breaks nominal recursion through pointers without
changing type identity. Completion boundaries drain the pending queue, including
instances created during substitution. Repeated completion without new types or
definition publication performs no traversal of the type graph. Copies of a type
table own their completion state; final HIR type remapping republishes definitions
in the destination table. Alias lookup itself only follows established type IDs;
the checker ensures the queried instance is complete before resolving it.

`TypeConstraints` owns each function's normalized type requirements. Its semantic
key is the constraint kind and normalized operand IDs. Equality orders its
operands; conversion retains source-to-target order. Each entry separately
owns a deduplicated collection of source spans. Adding a new requirement or a
new origin increments the set's revision. Duplicate origins leave it unchanged.
HIR and MIR carry this collection through lowering and specialization.
`ConstantConstraints` applies the same identity/provenance separation to
constant equality, representability, boolean-kind, and definedness requirements.
Its key uses normalized constant expressions and the optional bound type;
constant equality orders its operands. Both collections participate in
summary propagation and concrete-instance validation.

The local inference solver records equations directly over TypeIds in the
canonical graph. Inference nodes have fresh identities; `TypeSolution` owns
their bindings and memoized resolved nodes. Binding changes invalidate the
resolution cache. `TypeAnalysis` memoizes dependencies, inference-node
reachability, and the first failed common-type computation across a stable
graph traversal. Resolution rebuilds affected constructors through the type
table's interner, which also owns common-type normalization. Structural
matching binds inference variables and records requirements involving rigid
parameters or symbolic computations.

`TypeSolution` resolves constant arguments and requirements with the same
type bindings, including type operands nested in `sizeof` and `alignof`.
Constant-variable substitution alone is insufficient: a constant expression
can still refer to an inferred type. Before publishing a call's arguments or
propagating its requirements, expression checking resolves both domains;
requirements over the caller's rigid parameters remain symbolic.

During call-argument discovery, a common-type node may still contain
expression-inference variables whose types become available from the full
argument check. The solver preserves requirements depending on such a node
while discovering generic arguments. Argument inference reruns the solver with
checked argument types, then validates the resolved computation and its
requirements. Generic function analysis propagates symbolic requirements over
rigid parameters into the function's constraint summary using the same pending
state.

HIR construction publishes the checked graph with a single TypeId remapping.
Temporary inference nodes and constructors containing them are discarded;
references from HIR declarations, operations, constraints, and type metadata
are remapped together. A reference that still depends on an inference variable
is rejected by HIR verification.

`HIRTypeConstraint::satisfied` defines the shared three-state predicate query:
satisfied, unsatisfied, or dependent on unresolved evidence. Local constraint
solving, checked compatibility, and MIR verification use this query. Each
phase retains its own verification boundary and source diagnostics.

Equality comparability follows [Equality Protocol](equality.md). Built-in
scalar and pointer cases use their intrinsic rules. An ordered pair `L, R`
otherwise requires standard `Eq[R] for L` instance evidence, including instance
parameter bounds, without inspecting fields, payloads, or underlying types to
infer support. Symbolic pair requirements remain attached to the checked
comparison until substitution resolves them.

After inference and defaulting, the solver checks type computations before
validating requirements that consume them. A concrete `Common` that remains
after normalization represents `NoCommonType`; the error carries that
computation's operand IDs and source origins. Traversal checks nested computations
first and suppresses requirement errors caused by their failure. Symbolic
computations remain attached to their unresolved requirements. MIR constraint
verification applies the same failure-before-predicate ordering after concrete
substitution.

Expression analysis maps opaque solver origin IDs to origin collections.
A callee requirement is submitted once with its complete origin collection;
propagating it merges these origins into the caller's requirement. Diagnostics
render substituted operand types at a primary source operation and preserve
other origins as related locations. Shared failure diagnostics distinguish an
undefined type computation from a valid type that fails an operator requirement.

Type checking records each accepted implicit conversion's source and target
types. HIR construction materializes scalar conversions, including explicit
Boolean-to-integer conversion, as `Convert`, and array-pointer conversions as
`ArrayToSlice`. Binary operations consume operands of their checked common
type; shifts retain independent operand types.
Monomorphization substitutes types in both conversions and operations. Concrete
verification requires resolved common types and satisfied conversion
requirements before LLVM lowering consumes these operations.

This representation preserves generic parameter independence while allowing an
operation's result type to depend on several parameters. Keeping the type
calculation in the canonical graph gives local inference and specialization
one shared rule for selecting the result.

The type checker revisits constraints when expression information grows, such
as when field or method lookup reveals additional types. It then records
remaining generic constraints on their owning HIR function. HIR verification
checks that each constraint has valid type references, the required operands,
and a dependency on one of that function's generic parameters. HIR-to-MIR
lowering preserves these typed records and their source spans for subsequent
substitution and verification.

Generic function bodies are analyzed before non-generic callers. Each body
produces direct type and constant requirements together with symbolic generic
call edges. Summary propagation substitutes canonical generic arguments through
these edges and adds only new normalized requirements and source origins to the
caller. The source body is not rechecked for each propagation step.

The propagation worklist is independent of declaration order. It memoizes
function-and-argument expansion states, composes nested substitutions, and
retains unresolved requirements as symbolic summary entries. A summary path
instantiates each callee's direct requirements while it extends through new
functions. When the next edge would repeat a function, summary extension
stops; the repeated edge remains represented by the generic call itself, and
concrete instance collection validates every reachable
specialization after substitution. The summary phase therefore computes the
finite simple-path closure, while recursive runtime behavior is handled by
instance validation and its separate specialization limits. Integer literal
defaulting for an expression occurs after local propagation and constraint
solving, as specified in [Type Inference](semantic.md#type-inference).

Termination follows from the summary state space. The set of generic
functions and their checked call edges is finite. Every queued summary path
adds a function that is absent from its visited set, so its length is bounded
by the number of generic functions. Memoization removes duplicate
function-and-argument expansions, and origin merging can add only the finite
set of source spans present in the program. The propagation phase therefore
reaches its closure without a round budget or a timeout-based acceptance rule.

Declared generic parameters remain symbolic and have identities determined by
their owner and parameter index. Inference variables have a separate identity
domain and are resolved during checking. The HIR builder translates AST and
checked annotations into semantic operations, operands, declarations, canonical
types, and resolved substitutions.

The type checker resolves `Self` to the Type-owned owner type or the
Interface-instance target type in method signatures and bodies. HIR
construction receives the resulting canonical types and preserves their
established identities. Interface-instance methods use their explicitly
declared target type in parameter checking. Structure literal checking
likewise resolves initialized field declarations for HIR construction,
including generic instances and empty structures.

#### Rationale: Inference and Generic Requirements

Inference variables represent choices that checking can solve; declared
parameters represent inputs to every legal instance of a generic definition.
Keeping their identities separate allows a relation such as `Equal(T, E)` to
be recorded while preserving both parameters. Concrete substitution can then
establish the relation, including when both arguments are `i32`.

Binary DAG nodes retain the distinction between fixed-width and pointer-sized
types. Direct-child absorption is valid because a successful common type
already represents each operand's complete domain; rejoining that same operand
preserves the chosen identity, including the fixed-width tie rule. A failed
inner computation remains present and propagates its failure. This reduction
handles recurrent joins without assuming associativity or changing value-level
operations.

Separating provenance from semantic identity lets repeated source requirements
share validation while preserving useful diagnostics. Substitution memoization
is local to its binding environment; function-instance caches remain scoped
to the target configuration and use concrete type/value arguments. Diagnostic
origins are excluded from those keys.

Constraint propagation over the finite simple-path closure makes checking
independent of declaration order, including calls through several generic
functions. Summary call edges and canonical expansion keys compute this
closure from the recorded body summaries. Recursive symbolic growth is handled
by validating each concrete specialization; the specialization phase retains
its independent depth and instance-count diagnostics for genuinely unbounded
type expansion.

### Interface Instance Representation

The parser retains each `instance I for T { ... }` header, including empty
blocks. Its method declarations share that syntactic owner and use ordinary
function syntax. Name binding establishes the header's explicit parameter scope, or inherits
parameters from a named target when no parameter list is written; type checking resolves the interface and target types,
authorization, overlap, and complete method signatures. Once all instance
headers have been resolved and validated, the type checker runs a separate
coherence pass over the complete instance table before checking prerequisites
or implementation signatures. This prevents prerequisite lookup from observing
an ambiguous table and makes overlap independent of declaration bodies or use
sites.
Header interface arguments bind `Self` to the resolved target before the
canonical instance is registered, including for instances with empty bodies.

`InterfaceInstances` stores canonical interface and target patterns, ordered
instance parameters, method FunctionIds, and source origins. Interface method
signatures carry a separate ordered method-parameter list; concrete calls carry
the instance arguments followed by the method arguments. Instance matching
substitutes fresh inference variables and uses the shared type and constant
solvers. Selection requires resolved matches; overlap checking asks whether
two patterns can unify. Generic bounds constrain valid arguments while the
patterns determine overlap.
Fully concrete instances and queries use canonical type equivalence directly
for matching and overlap checks; they do not require an inference solver.
Overlap is determined by joint unification of interface and target patterns;
parameter constraints do not make otherwise unifiable patterns disjoint. The
check is conservative and does not attempt to prove whether their bounds have a
common satisfying type. It may therefore reject patterns whose constraints are
in fact disjoint; missing implementations in the current compilation unit are
not treated as proof of disjointness.

Instance method tables index only directly declared methods. The checker
substitutes embedded interfaces as prerequisite obligations and validates their
explicit instances, including for unused and generic instance declarations.
A declaration-identity DFS rejects embedding cycles before constraint closure
is computed. This also bounds paths through changing generic arguments.

Bound propagation traverses prerequisite interfaces and applicable parameter
constraints. It deduplicates canonical interface-and-target pairs. Method lookup
reads each owner's own signatures, so diamonds retain one candidate while
methods declared by distinct interfaces remain distinct candidates. This
representation preserves coherence without synthesizing prerequisite instances
or forwarding implementations.

Type checking selects methods by resolved owner identity. Concrete calls carry
a FunctionId and ordered arguments; calls through a symbolic interface bound
carry an interface requirement. HIR and MIR preserve those facts. Concrete
preparation resolves requirements using the instance table and substitutes the
selected method's arguments. Concrete MIR verification requires direct calls
with complete signatures and discharged interface requirements.

### Array and Constant Generic Representation

The parser represents a bracket application by its base and written arguments.
Name resolution and type checking determine whether it denotes indexing or
generic application. The checked annotation supplies HIR with the resolved
reference or index operation. This contract applies uniformly to
`items[0].len`, `Factory[3].make()`, and `sizeof(Buffer[3])`.
Generic argument syntax is separate from type syntax; an ambiguous argument
retains both type and expression parses for semantic analysis. Pointer and
array syntax each own one element type. Checked type annotations contain only
TypeIds, while a separate table contains checked generic arguments.
An omitted array length records the written `_` marker only. Literal counts
and initializer types determine its length during type checking.

Each checked generic parameter owns its symbol, kind, and optional bound.
Symbolic interface requirements read that bound by parameter identity in every
declaration context. Method lookup traverses embedded interfaces and
substituted bounds on the subject, deduplicating instantiated requirements.
This gives declaration checking and call inference the same interface-instance
evidence.
Functions, named types, interfaces, and effects use the ordered argument
representation defined under [HIR Types](#types).
`GenericBindings` holds separate type and constant substitutions. Type
substitution, member instantiation, layout-query substitution, and
monomorphization consume the same bindings.

Type checking generates structural equations over type terms and generic
arguments; `TypeSolver` unifies their type components. `ConstantSolver` binds
value inference variables with an occurs check, reconciles repeated
occurrences, and retains symbolic equations.
Declared parameters remain rigid. Compound constant expressions are evaluated
after substitution rather than inverted to infer their operands. Compatibility
equations permit the specified outermost qualification and array-pointer to
slice conversions; exact type equality includes qualification and does not
imply conversion. Generic substitution preserves each constructor's
qualification and revalidates symbolic conversion obligations.

`constant_evaluator` evaluates semantic `ConstantExpression` records for integer,
floating-point, Boolean, and byte constants. It consumes resolved operators and decoded bytes;
it does not traverse source expressions.
Checked expressions carry resolved `ScalarOperator` values and numeric-domain
information, including the selected floating-point format. Contextual numeric
conversion follows the category's materialization rule; explicit integer-to-integer
conversion truncates. Substitution preserves the domain of an argument's
expression before checking or converting its resulting value. Layout queries
carry TypeIds and use the compiler's independent storage-layout module. The
supported 64-bit targets share pointer width and the storage layout facts
consumed by this module; backend ABI argument classification remains separate
from object layout.

Dependent constant obligations retain their generating source spans on the
function template. Reachable specialization substitutes and discharges those
obligations, including those introduced by calls in the specialized body.
Constant-obligation validation follows concrete call edges. Generic summary
propagation handles symbolic type and constant requirements, while instance
collection applies its recursion and resource limits to value-changing
specializations. Invalid or unresolved concrete obligations stop emission.
Concrete MIR validation also walks nested types and validates constant argument
bounds and complete layouts, including parameterized fields that were symbolic
at declaration time.

HIR makes array construction and pointer-to-array to slice conversion explicit.
An ordinary array `.len` is a constant with an optional base-evaluation operand;
a location base is formed without reading its elements. In a constant context
only the checked length remains. MIR uses ordinary aggregate slots, projections,
reads, and writes for array storage. Index checks preserve the integer index's
width and reject negative or out-of-range values before accessing storage.
The backend consumes concrete lengths, emits inline LLVM arrays and counted
loops for element comparison and formatting, and never substitutes an invalid
or unresolved length with zero. Array copies use aggregate value semantics;
array-to-slice conversion creates a non-owning pointer/length descriptor.

#### Rationale: Constant Arguments and Evaluation

Tagged type and constant arguments express their different substitution and
validation rules directly. Type arguments participate in type equivalence;
constant arguments carry integer or Boolean values, with arithmetic domains
and representability obligations for integers. Separate solver domains preserve these rules
while structural matching connects them through types such as `[N]T`.

Direct matching implements the language's inference boundary predictably.
Solving a compound expression backward would require choosing among possibly
multiple values, especially with wrapping integer arithmetic. Retaining the
expression as an obligation lets explicit arguments and other signature
positions determine the value before validation.

Compiler-owned `BigInt` values and a shared constant evaluator keep exact
arithmetic available to parsing, checking, and specialization independently of
LLVM. Checked integer domains determine when to apply representability checks
or truncation. The independent storage-layout module extends that separation
to compile-time layout queries; its target layout rules must remain consistent
with the backend's object layouts.

### HIR Contents

#### Program

`HIRProgram` contains:

- canonical `TypeId` records;
- type declarations, fields, variants, aliases, and new types;
- resolved declarations and their visibility;
- resolved function signatures, Type-owned and Interface-instance owners, and
  explicit interface-instance evidence for lookup and interface checks;
- function bodies, external symbol declarations, and selected test entries;
- effect and operation identities, explicit effect implementation owners and
  their member kinds, checked control specializations and function adapters,
  interface method requirements, and explicit instance evidence;
- lexical scopes, temporary lifetimes, and function/test propagation boundaries;
- source spans for diagnostics;

Every declaration referenced by a HIR node has one declaration record. Every type referenced by a HIR node has one canonical type record.

`TypeId` identifies one canonical type. Equal structural types share an
identity; nominal declarations remain distinct. An alias resolves to its
target's identity. Each parameterized structure, enum, or interface constraint
has an identity determined by its declaration and ordered canonical arguments.
Creating a substituted type identity does not copy a generic function body.
Pointer and slice type identities also retain their direct access capability;
`*T` differs from `*const T`, and `[]T` differs from `[]const T`. Safe
qualification weakening is represented as a checked conversion and is not
applied recursively through nested pointer types.

Type checking treats a new named type as distinct from its underlying type:
values of the two types are not implicitly interchangeable. A new type uses
its underlying representation and does not inherit methods. An alias retains
its target's identity and method set. Alias and by-value representation cycles
are rejected during type graph construction. Pointer and slice types break
by-value representation cycles: their referents are not embedded in the
pointer or slice descriptor. Fixed-size arrays embed their elements by value
and therefore do not break such cycles. MIR verification repeats the
finite-layout check after substitution.

#### Types

HIR uses canonical type identities. A type record contains its kind, name,
ordered generic arguments, underlying type when applicable, fields or
variants, and source declaration.

HIR preserves the language type forms:

- primitive and nominal named types;
- pointer types `*T` and `*const T`, retaining direct access qualification;
- slice types `[]T` and `[]const T`, retaining element access qualification;
- fixed-size array types `[N]T`, with a normalized or symbolic integer length;
- function types with parameter types, variadic status, result, and effect bound;
- the unit type `()`;
- the Never type;
- declared symbolic type parameters;
- structure and enum instances whose arguments are canonical generic
  arguments, possibly symbolic.

Every HIR expression, parameter, local, field, variant payload, function
result, and operation result refers to the canonical checked type in the
published graph.

An interface type record retains each method's parameter, result, and effect
bound types as canonical `TypeId` references. Interface substitution applies
to all three signature components. A symbolic method `Requirement` carries the
substituted effect bounds through HIR and MIR so effect checking uses the
interface contract before a concrete instance is selected.

Each parameterized named type, interface constraint, or effect has a distinct
canonical identity for each ordered generic-argument sequence, including
sequences that contain declared symbolic parameters or constant expressions.
A parameterized alias substitutes into its target and resolves to that
target's identity. Interface constraints and effect instances are compile-time
records, not value types. Effect instances are nominal: their declaration
identities remain distinct even when operation signatures coincide.

Generic parameters have a checked kind. Their argument representation is:

```text
GenericArgument = Type(TypeId) | Constant(ConstantExpression)
```

In generic value arguments, `ConstantExpression` must represent an integer or
Boolean compile-time result. General constant evaluation additionally supports
floating-point and byte constants; these do not add generic value-parameter
kinds. Evaluation produces a tagged `CompileTimeValue`. A
concrete value is normalized; a symbolic value is a well-kinded constant
expression over declared constant parameters. Integer expressions retain
their integer type and Boolean expressions retain `bool`.
Constant-expression evaluation is performed by semantic analysis using checked
parameter kinds and retained source spans. MIR and LLVM consume the checked
argument variants. A fixed-size array type identity includes its element TypeId
and normalized or symbolic integer length. Substitution and type equivalence
compare normalized lengths as well as element types.

The solver organization is described in
[Array and Constant Generic Representation](#array-and-constant-generic-representation);
inference follows [Generic Argument Inference](semantic.md#generic-argument-inference).

An effect set has an order-independent canonical identity derived from its
distinct resolved effects and their canonical arguments. Symbolic sets also
record declared effect-set parameters. Substitution normalizes unions again,
including the empty set. Effect-set identities are separate from value
TypeIds. Every generic reference records its complete ordered argument list,
including arguments absent from parameter and result types.

Generic function and method declarations retain their parameter kinds,
constraints, symbolic constant expressions, and typed bodies in HIR. Type
checking substitutes type, constant, and effect-set arguments when it needs
to validate a use, construct a type identity, or discharge an interface
obligation. The resulting checked declaration remains one generic declaration;
the concrete code instances are selected after generic MIR analysis.
For a method on a parameterized named type, its generic parameters come from
the owner binding list, in owner declaration order.

#### Value Categories

Every HIR expression has one value category:

- `Value`: the expression produces a value;
- `Location`: evaluating the expression identifies storage that can be read, written, or addressed according to its type;
- `Never`: evaluation cannot continue normally.

A Never result takes precedence over the ordinary category of a field access,
index, dereference, or local reference. A divergent projection retains its
checked base and index operands in evaluation order and produces no location.

The checker determines source categories; HIR normalization preserves them and
assigns categories to inserted semantic operations. `Location(path)` identifies
a location; `Read(location, type)` copies its stored value and has category
`Value` on normal completion. Taking an address does not perform this read.

Initialization, assignment, parameter passing, payload binding, and return
follow [Value Semantics and Parameter Passing](value-semantics.md). A Location
in a value position receives an explicit `Read`. The semantic `Read` requires
the specified value, not a particular machine copy instruction; physical
storage and transfer decisions remain downstream.

#### Expressions

HIR expressions are semantic operations. The expression set is:

```text
Literal(value, type)
Null(type)
Location(path)
Read(location, type)
FunctionValue(target, function_type)
ConstructStruct(type, fields)
ConstructEnum(enum_type, variant, payload)
ConstructSlice(pointer, length, slice_type)
PackArguments(values, element_type, lifetime)
Call(target, arguments, signature)
Convert(target_type, value)
AddressOf(location, pointer_type)
TypeSize(queried_type)
TypeAlignment(queried_type)
Unary(operator, operand, result_type)
Binary(operator, left, right, result_type)
Sequence(statements, result, result_type)
MatchEnum(value, cases, result_type)
Perform(operation, generic_arguments, arguments, signature)
Handle(entries, bindings, body, handler_scope, result_type)
Resume(continuation, value, result_type)
Print(value, result_type)
Panic
```

Each operation stores explicit typed operands and source origins. A call target
is one of the following semantic forms:

```text
CallTarget = Direct(FunctionId, generic_arguments)
           | Requirement(interface_type, target_type, method_index, signature)
           | Indirect(function_value, function_type)
```

`Direct` refers to an ordinary function, a Type-owned method, an
Interface-instance method, or an external declaration. `Requirement` names a
resolved interface and target types, a position in the interface's directly
declared methods, and its checked signature. Generic method requirements also
carry the original method parameter declarations and call-specific arguments;
their parameter, result, and effect-bound types contain the corresponding
substitution. A symbolic requirement contributes the interface method's
declared effect bound to contextual effect checking. A
Requirement is used when the implementation depends on a declared type
parameter. Instantiation substitutes the requirement, selects the unique
matching instance, and materializes its implementation.
`Indirect` evaluates a typed function value once before the arguments and
uses that value's checked signature and exposed effect bound. These target
variants contain the complete semantic callee representation. `FunctionValue`
takes a Direct or Requirement target and captures no receiver or handler.

The call signature records substituted parameter and result types, variadic
status, and the exposed algebraic effect set. Compatibility of a function
value with a larger effect bound is recorded as a checked conversion; it does
not change the implementation's declaration signature. Enum construction,
effect performance, and language intrinsics have their own operations.

The argument list stores one `HIRArgument` per parameter:

```text
HIRArgument {
    value: HIRExpression
    parameter_type: TypeId
}
```

An argument produces a Value of the parameter type on normal completion.
A Never operand terminates that evaluation path before invocation. Variadic
source arguments become one `PackArguments` operand of type `[]T` for the final
parameter; the signature
retains the source variadic flag for interface and function-type matching.
The pack's elements are evaluated and copied in order. Its backing temporary
lasts through the complete call, including synchronous effect suspension.

Method calls use the same target and argument representation as ordinary
function calls. The resolved owner is a Type declaration for a Type-owned
method or an interface-instance identity for an Interface-instance method.
The resulting method uses an ordinary resolved call target. Interface-instance
evidence records the canonical interface and target pair required by a
Requirement target.
Implicit address-taking occurs only for the value-form selector call and is
explicit as an `AddressOf` argument before verification.

### Syntax Normalization

HIR removes the remaining distinctions in source forms that do not survive as
distinct semantic operations. Equivalent forms resolve to the same declaration
identities and operations here, whether the parser already normalized their
purely syntactic parts or HIR lowering expands their checked meaning.

#### Local Declaration Initialization

The standard source form:

```text
var x = expression
```

The alternate spelling `x := expression` is normalized to `var x = expression`.
Both forms therefore become a typed local declaration with one initializer
expression:

```text
Local(name=x, type=T, initializer=expression)
```

The checker supplies `T`, applying category-specific constant defaulting when
no context selects a type under [Constants](constants.md).
HIR construction inserts a Read if the initializer is a location.
The parser records the written declaration; type checking supplies its type.

For `var x T`, HIR records a local with its resolved type and no initializer.
For `var x [_]T = initializer`, type checking resolves the array type from the
initializer and HIR stores the resolved type. Initialization
state analysis follows [Undefined Behavior and Optimization](undefined-behavior-and-optimization.md);
array type and length inference rules are in [Fixed-Size Arrays](fixed-arrays.md).

#### Method Call Normalization

The source forms:

```text
Type.method(arguments)
Interface(Type).method(arguments)
receiver.method(arguments)
```

resolve to a method declaration. The explicit owner forms use precisely their
written arguments; they have no implicit address-taking or dereference. The
instance-call form supplies the base as its first argument. A value-form call
collects all matching Type-owned and available Interface-instance owners; one
candidate selects the owner, multiple candidates are ambiguous, and no
candidate is a missing method:

```text
Call(
    target=Direct(method_id, owner_identity),
    arguments=[receiver, ...]
)
```

The base expression is evaluated once before remaining arguments. Only in the
instance-call form, a pointer receiver on an addressable `T` becomes
`AddressOf(base)`, with a checked qualification conversion when needed. A
`*T` receiver requires a writable base; `*const T` accepts either access
capability. Explicit pointer arguments follow ordinary qualification
conversion rules. In particular, a
pointer base is not implicitly dereferenced for a value parameter. A bare
structure literal does not become an addressable base through method-call
normalization; `(&T{}).method()` contains an explicit address-of operation.
The checker establishes argument compatibility before HIR construction; HIR
verification confirms that normalization preserves the checked signature.
The receiver is the first ordinary call argument.
The Type-owned form obtains generic method arguments from the owner type. The
Interface-instance form obtains instance arguments from the interface and
target types, then resolves the method's own generic arguments from an explicit
list or call-site inference. The value form obtains its owner arguments from
the selected owner and base type. All forms use the resolved call
representation defined under [Expressions](#expressions). A call through a
symbolic interface constraint records a Requirement target whose method
arguments and parameter/result signature are already substituted.

#### Enum Pattern Normalization

The parser records an enum pattern as `(enum_type, variant, binding|discard?)`,
representing `_` with the discard flag and no binding name.
Semantic analysis validates it and resolves its payload type. HIR represents
pattern statements as `Switch` cases with resolved variant and binding or
discard information. `switch` is exhaustive; `if case` has a success case and
failure cases for its optional `else` body.

Tag dispatch reads the scrutinee without consuming it. A successful payload
binding creates a value copy of the payload. The discard flag ignores the selected
payload.

#### Intrinsic Operations

The source expressions `&x` and `*p` use the location model:

```text
AddressOf(location, *T)
Location(root=indirect(pointer_value), projections=[], result_type=T)
Print(value, ())
Panic
```

The indirect Location is the representation of `*p`. A value use adds Read;
assignment and address-taking use the Location directly. The pointer operand
is evaluated once. Creating an indirect location retains the dereference's
access obligation even in `&*p`, as required by
[Pointers and Slices](pointers-and-slices.md). Proof checking and optimization
must not erase this obligation before applying the selected checking mode.
Intrinsics are recognized from resolved core declarations, including when a
source declaration shadows the same spelling.

The semantic lifetime classification for address-taken literals follows
[Object storage and lifetime](pointers-and-slices.md#object-storage-and-lifetime).
A post-typing HIR pass records validity regions, their parents, declaration
regions, expression evaluation regions, and temporary-owner regions in one
`HIRObjectLifetimes` table. Name visibility remains a scope concern; actual
allocation is a lowering concern. Initializer binding, deferred arguments,
and pattern scrutinees select the appropriate lifetime extension. Copying an
existing reference never changes its recorded owner region.

A temporary bound by a global declaration receives a HIR backing global;
MIR initializes it at the original expression evaluation point, preserving
side effects and declaration order. Other literal objects remain temporaries,
including constant-initialized objects. LLVM may change storage placement only
when fresh-object identity and all legal mutations and uses remain equivalent.

For `&[N]T{...}`, HIR uses the same contextual lifetime and `AddressOf`
operation as structures; elements are evaluated once in source order. A checked
conversion from `*[N]T` to `[]T` or `[]const T` constructs a view without loading
or copying the array. A read-only array pointer converts only to `[]const T`.
A zero-sized literal still denotes a logical object.

#### Type Conversion

A source conversion becomes:

```text
Convert(target_type, value)
```

The target type and conversion validity are already established. A type name used as a conversion target is not represented as a runtime function.

#### Enum Variant Construction

A source variant constructor becomes:

```text
ConstructEnum(enum_type, variant_declaration, payload)
```

The enum declaration, variant declaration, instantiated payload type, and result type are stored directly.
A variant is selected through its enum type name, as in `Option.Some(value)`.
Type arguments are inferred from the expected enum type or payload, supplied
by a type alias, or written explicitly as in `Option[Item].Some(value)`.

#### Slices, Variadic Arguments, and Layout Queries

`[]T(pointer, length)` and `[]const T(pointer, length)` become ConstructSlice
with a pointer operand of type `*T` or `*const T`, respectively, and a `usize`
length operand, evaluated in that order. A checked implicit conversion from
`*[N]T` to `[]T` or `[]const T`, and from `*const [N]T` to `[]const T`,
constructs a descriptor using the array base address and length `N`. Both
forms create a view over existing storage and retain their access and lifetime
obligations. Construction performs no backing-storage allocation, read,
initialization, or copy. Array and slice properties are explicit HIR
`PropertyProjection` expressions, not synthetic fields or field declarations.
When member selection implicitly dereferences a pointer, HIR places explicit
dereference expressions between the base and its property projection.
Slice `.ptr` and `.len` lower to a MIR property projection over the slice value;
the backend extracts the corresponding descriptor component, and `.ptr` retains
the slice element's access qualification. These projections are non-addressable
values.

Fixed-array `.len` is represented as an HIR property projection and lowers to
the checked array type's normalized or symbolic length as a `usize` constant.
In an ordinary expression context the base is evaluated once; a location base
is formed without reading its stored value. In a constant-expression context
the base is typechecked but not evaluated or emitted. The length itself is
obtained from the type in both contexts. Member resolution unwraps newtype
representations for these properties, while leaving their nominal type identity
and method set unchanged.
Indexing uses the LocationPath index projection below, including its bounds
check and zero-sized-element rules.

Variadic packing is a checked call normalization described in
[Variadic Parameters](pointers-and-slices.md#variadic-parameters). PackArguments
initializes temporary elements from the supplied values and returns a slice
over them. An empty pack needs no backing storage; a zero-sized element pack
retains its logical length without dereferenceable element storage. Packing
does not invoke Alloc.

`sizeof(T)` and `alignof(T)` become TypeSize and TypeAlignment whose operand is
the checked TypeId. Their result is `usize`. Generic queries remain symbolic
until target layout is available during concrete preparation.

`ptr_cast` becomes a checked pointer Convert that preserves address and
provenance; it establishes no pointee-validity proof.

Allocation calls remain ordinary calls to library functions and Perform
operations for the resolved Alloc effect. Native allocation and release appear
as calls to resolved external declarations in the selected implementation.

#### Location Structure

`Location` is the value category defined in [Value Categories](#value-categories).
Every expression with category `Location` carries a `LocationPath` identifying
storage. Reading that storage is an explicit `Read` operation. A path consists
of a root followed by a projection chain:

```text
LocationPath {
    root: LocationRoot
    projections: Projection*
    root_type: TypeId
    result_type: TypeId
    access: Writable | ReadOnly
}

LocationRoot = local(declaration)
             | parameter(declaration)
             | temporary(initializer, lifetime)
             | indirect(pointer_value)

Projection = field(field_declaration)
           | enum_payload(variant_declaration)
           | index(index_value)
```

Field selection over a Location appends a `field` projection and produces an expression with category `Location`. Dereferencing a pointer creates an `indirect` root; subsequent field selection appends projections to that root. A field or index projection on a Value uses a `temporary` root, including structure and array literals and call results. The root owns the single evaluation of its initializer; nested projections extend that root. `root_type` is the type identified by the root, and `result_type` is the type obtained after applying the complete projection chain.

An address-taken structure literal uses a `temporary(initializer, lifetime)`
root. Materializing this root does not change the value category of a bare
structure literal or make it eligible for method-call auto-addressing.

`Read` and `AddressOf` take a Location expression; Assign additionally
requires writable access. Type checking derives access capability from the
root and projections and records it on the checked location. Reads produce
values with ordinary types. `AddressOf` uses `*T` for writable locations and
`*const T` for read-only locations; dereferencing a loaded pointer or indexing
a loaded slice establishes a new location using that value's qualification.
HIR and MIR verification check these rules independently of source syntax.
A typed `const` reference remains a constant value in ordinary expressions.
When it is the operand of address-taking, HIR resolves it to its declaration's
immutable storage root; aggregate projections preserve that access capability.
Untyped constants have no such root. Local and module-level const initializers
use initialization operations, while subsequent writes through their locations
are rejected.
A Read produces a Value. Root initializers, pointer
values, and indices are typed semantic operands. HIR expands field selection
through multiple pointer levels into explicit intermediate pointer reads and
indirect roots; MIR lowers that checked sequence.

An index projection accepts a slice and a checked integer index and identifies
an element location. It retains the bounds obligation and the slice's
provenance separately from an ordinary indirect root. It does not assume an
element object exists when the element type is zero-sized. Field selection on
such a logical zero-sized element preserves this storage-free access behavior.
An enum_payload projection carries a resolved variant and is usable only on a
path where the corresponding active variant has been established.

Materializing a value for reading a field or printing does not grant source
addressability. Temporary validity regions come from checked HIR expression
contexts and binding extension, not from constant folding or name visibility.
Ordinary unbound value temporaries last through their full expression, and
variadic packs through their call. Synthetic Sequence and
MatchEnum nodes do not introduce new source lifetime boundaries.

The type checker validates each projection against the preceding type. `verify_hir` validates that the root declaration or initializer exists, that each projection is valid for its input type, and that `root_type` and `result_type` match the types at the beginning and end of the path.

#### Operator Representation

The parser owns a static table of operator spellings, syntactic contexts,
syntax identities, and binary precedence. Unary, binary, and assignment
parsing consume this table. AST operator nodes retain `SyntaxOperator` and
source spans; names retain their spelling and literals carry their decoded values.

Type checking maps syntax identities to `ScalarOperator`, shares operator
classification across constraint collection and validation, and records checked
operations outside the AST. Binary expressions and compound assignments share
the same binary checking rules. One semantic mapping table supplies ordinary and
compound operator identities and diagnostic spelling. Address-taking and
dereference have dedicated location semantics. Constant evaluation consumes enum identities as well.

HIR construction consumes checked operations or folded constants. For
[Equality Protocol](equality.md) calls, checking records the standard interface
owner applied to the right operand type, the left operand as the target, the
substituted value-parameter signature, and the selected implementation or
symbolic instance requirement. HIR represents the comparison as an ordinary
call with left-to-right value evaluation; `!=` adds Boolean negation. Generic
specialization resolves the requirement through the ordinary instance path.
Built-in equality keeps its intrinsic semantic operation. An inferred equality
requirement explicitly permits intrinsic evidence after substitution; otherwise
it selects the canonical ordered `Eq[R] for L` instance through the same
requirement resolution path. If a generic pair specializes to built-in numeric
or pointer comparison, specialization makes its common-type conversions
explicit before emitting the intrinsic operation. Array and slice comparison loops are ordinary standard library bodies.
Neither MIR lowering nor LLVM synthesizes aggregate equality helpers.

`nil` contextual typing generates `NilCompatible(T)`, independently of the
`Pointer(T)` requirement used by pointer-only operations. In equality with
one `nil` literal, constraint collection equates its contextual type with the
other operand's type before ordinary equality selection. Slice comparisons
with `nil` use the same checked `Eq` calls as other slice comparisons.

HIR `Null(type)` lowers to a zero-operand MIR `Null` instruction. Its type is
a pointer, a slice, or a rigid parameter with a retained `NilCompatible`
obligation. Specialization substitutes that type and validates the obligation;
LLVM emits a null pointer or a slice descriptor containing a null pointer and
zero length. Nil identity is carried by the instruction kind, never inferred
from literal text, so byte constants such as `"nil"` remain distinct.

MIR and LLVM consume established calls and semantic operation identities.
Diagnostic rendering derives operator spelling from the semantic identity.

#### Compile-time Value Bindings

The parser represents `const` with `VarDecl::Kind::Const`, using the shared
[declaration representation](#parser-and-ast-invariants). Name resolution binds
local references in lexical order and module-level references after declaration
collection. An imported binding retains its declaration identity through `VarRef`.

Type checking validates constant initializers and their dependency graph,
rejects cycles, and records the constant category, value or symbolic expression,
and optional concrete type in compilation-owned facts. Untyped bindings are
not defaulted at declaration; their uses are checked independently. Generic
bindings retain substitution obligations with the enclosing generic body.

`CheckedExpressions` caches each source expression's constant candidate and
records its validated constant separately from its contextual runtime type.
Constraint collection and validation consume the same candidate; HIR consumes
only the validated result. Integer domains, exact untyped rational values,
typed floating-point formats and encodings, typed Boolean values, and typed
slice targets for byte constants survive folding and substitution. Local typed
bindings share one location model: variables are writable and typed constants
are read-only. Untyped constants remain compile-time bindings without a runtime
location.

Module bindings are resolved once per declaration with active-dependency cycle
checks. Layout operands and annotations undergo ordinary type validation even
when their values are folded. Array length queries encountered during signature
binding retain a shared deferred constant node until declaration types are
available. The checker typechecks each query operand without evaluating it,
resolves query dependencies, and rejects cycles before lowering. Constant
substitution removes resolved deferred nodes. Generic-dependent values retain
their symbolic expression and validity obligations until specialization.

HIR construction consumes resolved binding references and checked constants.
Typed constants have declaration storage initialized from their validated
constant values; taking their address lowers through that read-only location.
Untyped constants have no storage or initializer instruction and lower directly
from their constant expression. Constant initialization does not evaluate a
runtime expression or introduce an effect requirement; symbolic constants are
resolved during specialization.

#### Product Types and Aggregate Constants

The parser retains tuple, anonymous-structure, contextual-initializer, and
destructuring syntax with source locations. Type checking owns product identity,
field resolution, expected-type construction, and constant eligibility. The
constant evaluator owns typed component values and symbolic dependencies. HIR
makes construction, projection, and destructuring explicit; MIR preserves
evaluation order and storage lifetime; the backend consumes prepared layouts.
Do not implement structural types by generating a fresh nominal declaration at
each literal site, or implement constants as hidden mutable globals.

Implementation should add aggregate constants for existing types first, then
positional tuples and anonymous structures with shared aggregate
construction/projection machinery, followed by contextual structure
initialization and tuple destructuring. This does not require closures,
reflection, general CTFE, implicit allocation, named-return variables, or a
multiple-result ABI.

Acceptance coverage must include repeated structural type identity, nominal
incompatibility, field order versus initializer order, empty and singleton
products, contextual inference, constant projection, invalid indexes,
once-only evaluation, addressability, generic substitution, protocol
selection, and effectful component evaluation. Brace parsing tests must cover
empty and nonempty initializers, blocks, handler groups, nested fields, return
expressions, and function arguments.

#### Integer Literal Constants

The lexer emits decimal, hexadecimal, and binary integer spellings as integer
tokens without imposing a machine-width limit. The parser converts each token
to the compiler-owned exact `BigInt` representation and retains the original
spelling and source span for diagnostics. Type checking owns the untyped
integer category, contextual typing, defaulting, and representability checks;
the constant evaluator owns integer constant operations and conversions. HIR
and MIR carry the checked normalized value, and LLVM converts that value to an
integer bit vector when emitting a constant.

#### Floating-Point Literal Constants

The lexer recognizes the decimal and hexadecimal grammar in
[Syntax](syntax.md#2-lexical-forms) without limiting values to a machine format.
The parser decodes a literal into exact significand and exponent syntax data
and preserves its source span. It does not choose `f64` or round through a
host floating-point type. Semantic constant evaluation normalizes untyped
values to exact rationals with signed zero. Arithmetic, equality, and
materialization consume that representation, never the source spelling.

Type checking owns category selection, common numeric types, explicit
conversion validity, and contextual rounding. Generic summaries distinguish
`Numeric`, `Floating`, and `Integer` requirements as defined in
[Semantics](semantic.md#constraint-generation); they retain dependent constant
obligations until substitution. An operator's concrete numeric domain is
established before lowering.

Typed floating-point evaluation uses software format-aware operations with
the language's fixed rounding mode. Host `float`, `double`, or `long double`
must not determine source semantics. HIR and MIR carry the checked IEEE bit
pattern and TypeId, including signed zeros and nonfinite values, plus explicit
numeric conversion operations. An integer constant materialized as a float
carries a floating-point encoding, never an integer-literal marker. Constants
whose representation depends on a generic type remain symbolic until
specialization substitutes the type and validates their materialization
obligations; only then is the concrete encoding produced. LLVM consumes these
facts without reparsing, defaulting, or repeating semantic conversion selection. Exact constant
evaluation may diagnose resource exhaustion; it must not silently round an
untyped value to a bounded precision to continue compilation.

#### Boolean Literal Constants

The lexer recognizes `true` and `false` as keyword tokens. The parser records
them as Boolean expressions with their source spelling and span. Type checking
owns the untyped Boolean category, contextual typing, and defaulting, while the
constant evaluator operates on Boolean values. HIR consumes the validated
constant; LLVM represents runtime Boolean values as `i1` and uses the valid
memory bytes `0` and `1`, as defined in [Primitive Types](primitive-types.md).

#### Character Literal Constants

Lexical analysis validates a character literal's UTF-8 or escape spelling and
produces one Unicode scalar value. Its token retains the decoded value and
original source lexeme. The parser normalizes it to an ordinary integer
expression with that value and preserves its source span. Type checking,
constant evaluation, and lowering consume the existing integer representation;
no later phase decodes the character spelling or assigns a separate character
type.

#### String Literal Constants

Lexical analysis validates and decodes string escapes once. String tokens
retain both the source lexeme and the decoded byte sequence. The parser uses
the decoded bytes for string expressions, import paths, and quoted test names;
source spans retain the original spelling for diagnostics.

Type checking owns constant categories, constant evaluation, contextual typing,
and defaulting under [Constants](constants.md). Decoding does not select a
type. The checker applies implicit conversion to `[]const u8` when required
by context, or selects that default type when a concrete type is needed and
no context supplies one. HIR construction consumes the resolved type and byte
value. LLVM must not choose defaults or evaluate source-level constant
expressions.

AST string values, HIR byte literals, and MIR byte constants carry bytes
without source delimiters, preserving embedded NULs and arbitrary high bytes.
HIR materialization records immutable static byte storage and an ordinary
`[]const u8` descriptor; there is no separate runtime string type. LLVM emits
the recorded bytes and length without interpreting source escapes. Debug dumps
quote decoded bytes: printable ASCII is literal except for escaped quote and
backslash; LF, CR, tab, and NUL use `\n`, `\r`, `\t`, and `\0`; every other
byte uses `\xNN` with two lowercase hexadecimal digits.

#### Short-Circuit Operators

`&&` and `||` are HIR binary operations with short-circuit evaluation semantics.
Their right operand is evaluated only on the appropriate outcome of the left
operand. This includes any nested Sequence, MatchEnum, or Handle expression.
HIR records the operator identity and operand types; it never hoists the right
operand into unconditional evaluation.

#### Expression Sequences

Sequence evaluates its statements in order and then its result expression.
It has no normal result if a statement exits the evaluation; a Sequence of
type Never can omit the result. MatchEnum evaluates its enum value once,
selects an exhaustive case by resolved variant identity, copies the selected
payload into a case-local binding when needed, and evaluates that case's
result expression. All normally completing cases produce its result type;
Never cases contribute no result. These structured semantic expressions have
typed operands and explicit control-flow semantics.

#### Effects and Handlers

Perform records a nominal effect instance, its operation declaration, complete
effect and operation generic arguments, checked value arguments, and result
type. The checker resolves operation identity before HIR. A call through a
function value uses its declared effect bound, independently of whether the
implementation is known.

Handle records handler entry expressions in evaluation order, the body,
handler-scope identity, and checked bindings from effect instances to entries,
explicit effect implementation identities, and operation specializations.
Type checking resolves the named implementation owner separately from each
member's explicit receiver and applies the same address conversion as ordinary
method calls. Checked bindings record each operation's receiver capture and
qualified receiver type. MIR materializes any required qualification weakening
as an ordinary conversion of the captured value.
HIR represents implicit receiver addresses as AddressOf expressions and marks
value snapshots needed when an entry also supplies pointer receivers.
MIR evaluates each entry once under the outer environment, creates its value
snapshots before evaluating the next entry, and assigns each operation an
explicit receiver operand. All bindings become active together before body
evaluation begins. LLVM dispatch consumes these operands without inferring
receiver conversions from types or source spelling.
A provider supplied by a caller is represented by an effect-context
requirement. Each effect binding has its own masking identity even when one
entry provides several effects.

A control specialization identifies the explicit effect implementation,
operation member, target type, complete effect and operation arguments,
operation result type, and enclosing Handle result type R. Type checking
establishes its body in that context, symbolically where the types contain
declared parameters. A use that needs another R is a distinct checked
specialization. Unselected control syntax does not stand for a universally
checked function body. Later stages consume each specialization's checked
body through its stable identity.

An effect implementation's `func` member normalizes to a `control` dispatch
that calls the member body and resumes with its result. HIR records the
function call, Resume, and both return boundaries in one handler adapter. Unit
results feed a unit value to Resume. The function's Return exits its body; the
adapter's Return exits the handler invocation. Paths that do not return
normally from the call do not reach Resume. The adapter runs under the same
handler masking and sibling environment as a source `control` implementation.
Ordinary calls to other functions retain their normal signature and body.

The adapter identity includes the selected implementation and function,
complete generic arguments, and R. MIR lowers the call and continuation through
the normal handler paths; LLVM consumes the prepared operations and ABI. A
source closure or heap allocation is not required by the normalization.

Type checking solves R from the expected Handle type and the normal results
of the body and selected handlers. A Never body contributes no normal result
constraint; a normally completing handler can still supply R. Handler returns
retain their checked handler boundary; the invocation supplies the dynamic
handling boundary. Repeated or recursive invocations of one specialization
must remain distinguishable even when they share the same handling delimiter.

Resume refers to the current handler invocation's continuation identity. Its
operand has the operation result type (unit for `resume()`); its normally
produced value has type R. It is not a storable function value. HIR verifies
the identity and types; CFG analysis proves its usage count and non-escape.
Bindings preserve self-handler masking, sibling availability, and the suspended
handler environment required by the effect semantics.

A control Return or implicit normal completion supplies R after zero or one
resumption; an automatically resuming adapter returns the resumed result.
Ordinary Perform signatures remain resumable, including unit-result error
operations. Abandonment inferred for a selected specialization is an analysis fact for preparation, not a change to the
operation's checked type.

##### Effect Bound Inference

Type checking initializes inferred function bounds to the empty set and
rechecks body-bearing functions against the current callee summaries. Calls
substitute the callee's generic arguments into its bound; operations and calls
captured by active handlers add no escaping effect. An unmatched requirement
adds its instantiated effect to the function summary. The checker repeats this
process across recursive call components until all summaries stabilize, then
publishes each result as the function's HIR effect bound. Explicit `uses`
clauses remain upper-bound contracts checked against the body and define the
bound exposed to callers. Declarations without bodies use their written bound
as a contract and default to the empty set when omitted.

The same bound-validation operation consumes the escaping-effect set from each
body. Ordinary functions supply the set from body inference; effect
implementations supply it while checking the selected handler context. An
effect implementation's `func` member is normalized to a control dispatch
whose call uses the function's checked declared or inferred bound. A source
`control` body supplies its own escaping-effect set. Both paths validate the
explicit bound or expose the actual set when omitted. The selected binding
stays inactive during contextual propagation, so same-effect operations reach
the nearest active outer binding.

##### Contextual Effect Checking

Type checking owns a worklist of selected bindings and their invocation
contexts. A binding identity combines a handler installation with an exact
effect instantiation. Each context retains the ordered handler environment
and the set of inactive bindings.

1. A requirement selects the nearest active matching binding. The checker
   records that selection together with its invocation context. An unmatched
   requirement contributes to the enclosing function's unhandled effects.
2. To check a selection, the checker restores its recorded environment and
   adds the selected binding to the inactive set. It checks each normalized
   effect implementation in the operation and Handle result context. The
   shared bound checker verifies explicit `uses` clauses and returns the
   declared upper bound; when omitted, it returns the escaping-effect set.
   The `func` shorthand's generated call propagates that checked bound through
   the same recorded environment.
3. Requirements discovered during this check enqueue further selections with
   the accumulated masks. Nested Handle expressions install fresh bindings;
   outward dispatch retains the other active bindings at the operation site.
4. The checker drains the worklist after the enclosing function body has
   established its Handle result types. Selections discovered for an already
   visited Handle remain part of the worklist. Result-inference probes use
   temporary worklist entries; completed result types govern final checks.
5. Worklist deduplication includes the selected binding, ordered environment,
   and inactive-binding set. The checker retains one operation specialization
   per selected binding and type context. Its nested Handle binding records
   accumulate selections from every checked invocation context before HIR
   construction.

For example, dispatch from binding E to sibling F and back to E retains E's
mask while checking F. The final requirement selects an outer E binding or
remains unhandled.

#### Print

`Print` records the operand's resolved type. An rvalue is materialized in a
temporary that remains live through printing.
Its result type is fixed by [Print](print.md).

#### Deferred Calls

The parser retains `defer` as a statement with its written expression. Name
resolution and type checking resolve the call, receiver conversions, generic
arguments, and argument types using ordinary call rules. Constructors,
conversions, and Resume are invalid deferred targets. Registration checks
operand effects; the invocation bound is checked in the owning scope's exit
environment with the existing contextual handler checks. Every possible exit
context must satisfy the bound, and unhandled requirements are unioned.

HIR Defer retains the resolved executable operation and typed operand
expressions. MIR lowering evaluates those operands at registration and saves
them in invocation storage. Each registration has a pending bit, its lexical
scope identity, and the enclosing handler-region identities. The bit becomes
true only after all operands finish evaluation. Loop-body exits consume each
iteration's registration before the next iteration can register again.

Normal exit edges invoke pending calls in reverse order after establishing any
result value. CleanupEnter restores handler environments crossed before reaching
the registration's owning scope. Each pending bit is cleared before invoking
its saved call. Calls retain ordinary Call, Perform, Print, or Panic semantics.

Each function with defers has a completion-unwind entry. CleanupTest combines
the pending bit with the dynamic transfer target: a local handling boundary
exits only registrations inside that boundary; a transfer out of the function
exits all remaining registrations. The Unwind terminator resumes completion
routing after those calls. Cleanup operand storage belongs to the invocation
frame while its pending lifetime belongs to the source scope; referenced user
storage retains its ordinary lifetime obligations.

Continuation callbacks share registration storage with the original invocation.
Completion targets and payload storage remain available while cleanup calls
suspend. A new abandonment replaces the pending transfer, preserves remaining
registrations, and bypasses consumed calls. CFG analyses include exceptional
edges to cleanup and handler completion entries. LLVM consumes these resolved
operations and scope identities without inspecting source syntax. Panic bypasses
cleanup routing. An explicit `noreturn` result contract may become LLVM
`noreturn` on an ordinary non-resumable function. Handler and continuation entry
points retain their completion-transfer ABI; their Never result alone does not
justify that LLVM attribute.

#### Panic

`panic()` becomes the HIR `Panic` operation with result type Never. It has no arguments and no normal result.

### Statements

HIR statements contain semantic operands and structured bodies:

```text
Local(name, declaration, initializer)
Assign(destination_location, value, optional_binary_operator)
Expression(value)
Block(body)
Defer(checked_call)
If(condition, then_body, else_body)
While(condition, body)
Switch(value, cases)
Break(loop_id)
Continue(loop_id)
Return(boundary_id, value)
```

Each local statement stores its resolved declaration and canonical type. Each assignment stores a verified Location-category destination with its `LocationPath` and a checked right-hand operand. The stored result satisfies the destination type. Each switch case stores the resolved variant declaration and optional payload binding or discard information.

The parser retains the assignment syntax identity and both operands. Type
checking shares binary-operator rules between binary expressions and compound
assignments, checks assignment-result compatibility, and records the resolved
scalar operator outside the AST. HIR carries that operator and checked operand
conversions; shift counts preserve their independently checked integer type.
MIR lowering evaluates the destination once and emits its Read before lowering
the right operand, followed by Binary and Assign to the same Slot. Ordinary
assignment emits no initial Read. Existing continuation and storage analyses
preserve the evaluated location and old value across suspension. LLVM consumes
these ordinary MIR operations.

Statement bodies remain structured in HIR and have lexical scope identities.
Return identifies the ordinary function or handler body it exits. Resume
produces an expression result in the handler; normal handler completion permits
zero or one resumption on that path. A handler Return with no prior resumption
abandons that invocation's suspended computation and supplies its boundary's R;
it does not return a value from the function that performed the operation. A
test assertion failure is represented by the `Perform` of
`std/testing.Failure.fail()` and the generated test handler's non-resuming
completion.

Unit returns carry a unit value. Initialization is tracked for each local and
addressable aggregate subobject. A read must be statically proven initialized
or guarded by a runtime check in `-check-unsafe` mode. Control-flow joins retain
only facts true on every reachable incoming path. Runtime tracking is needed
only where static analysis leaves a required initialization check unresolved.

### HIR Verification

`verify_hir(HIRProgram)` validates the HIR contract before it is consumed by subsequent compiler stages.

It verifies:

- every referenced type, declaration, template, requirement, operation,
  interface-instance record, scope, and boundary exists;
- every expression has a canonical result type;
- every nil value has a pointer or slice type, or a generic type subject to
  its retained nil-compatibility obligation;
- every operation has the required operand count and operand form;
- every expression with category `Location` carries a valid `LocationPath`;
- every `Read` and `AddressOf` operand, and every `Assign` destination, has
  category `Location`; every `Assign` destination is writable, and `AddressOf`
  preserves the location's access qualification;
- every Location-category expression's type equals its `LocationPath.result_type`;
- every field projection references a field of the preceding type;
- every Enum construction references a variant of the result enum type;
- every call target has the checked substituted signature, complete generic
  arguments of the correct kinds, and a valid direct, requirement, or indirect
  target form;
- each normally completing argument has Value category and the parameter type;
  inserted Reads and variadic packs preserve source copy and evaluation rules;
- every function-value conversion preserves parameter/result types and only
  widens the exposed effect bound as allowed by the semantic rules;
- slice construction has a slice result, a pointer with matching element type
  and access qualification, and a `usize` length after alias normalization; indices, packs, and layout queries
  have the required operand types, and all retain their bounds, lifetime, and
  symbolic layout obligations;
- Sequence and MatchEnum preserve result types, exhaustive variants, and
  propagation targets, with no normal value manufactured for Never;
- Perform, Handle, and Resume reference checked operations, specializations,
  environments, and continuation identities with compatible types;
- every intrinsic has its required semantic operands and result type;
- every `Print` has one typed operand and the result
  type defined by [Print](print.md);
- every `Panic` has result type Never and cannot produce a normal value;
- every statement body and switch case is structurally complete;
- no HIR node retains an AST node, AST kind, unresolved source name, or unresolved callee;
- every source construct accepted by semantic checking has a defined HIR
  translation, including external declarations and selected test entries;
- every ordinary generic declaration is represented and checked using its declared
  symbolic parameters and constraints, without depending on a concrete call
  site; each selected control body is checked in its recorded operation/result
  context and each function adapter preserves its checked function call; no
  unresolved inference variables remain;
- synthetic scopes and origins preserve source lifetime and diagnostic
  boundaries instead of changing them during normalization;

### HIR API

The compiler exposes these internal interfaces:

```text
HIRResult analyze_to_hir(const SourceFiles&);
VerificationResult verify_hir(HIRProgram);
```

`HIRResult` contains either a complete `HIRProgram` or translation and
type-checking diagnostics. The caller passes a successful result's program to
`verify_hir`. `VerificationResult` contains either `VerifiedHIR` or HIR contract
diagnostics. `VerifiedHIR` owns the verified program and is constructed
exclusively by `verify_hir`. These interfaces use only source, HIR, and
diagnostic types.

## MIR

Ryo MIR is the typed control-flow representation between verified HIR and LLVM.
It records evaluation order, storage, copies, control-flow edges, and analysis
facts as typed instructions with explicit operands. Name and type identities
come from verified HIR. A template may use declared symbolic parameters; a
concrete instance contains their substitutions. Both use the same operation
contracts.

### Function and Control-Flow Representation

Each body is a graph of basic blocks with one entry. Instructions are in
execution order and each block ends in exactly one terminator. Blocks,
instructions, values, Slots, edges, and scopes have stable function-local IDs
and source origins. Cloning an instance remaps these IDs and every fact that
refers to them. An analysis-changing rewrite invalidates or recomputes affected
facts and reruns the appropriate verifier.

An SSA value is defined once, with a canonical type. Its definition must
precede and dominate every reachable use, including uses inside storage
address operands and terminators. MIR uses explicit temporary Slots for values
merged across branches or loop iterations: each incoming normal path
initializes the Slot before the join reads it. A Never path contributes no
value and no incoming normal edge. LLVM may subsequently promote merge Slots
to SSA.

A Slot is a storage path whose root and projections use evaluated operands:

```text
Slot {
    id: SlotId
    root: local(declaration) | parameter(declaration) | return_slot
        | temporary(storage_id) | indirect(pointer_value)
        | slice_element(slice_value, index_value)
    projections: (field(field_id) | enum_payload(variant_id))*
    root_type: TypeId
    type: TypeId
    access: Writable | ReadOnly
    scope: ScopeId
    lifetime: LifetimeId? // semantic object validity, independent of scope
}
```

HIR root and index expressions are evaluated to SSA operands before creating
the Slot path. Each pointer dereference is represented by an indirect root.
A slice_element root retains both the evaluated slice and index, its bounds
obligation, and its zero-sized-element semantics. Accessing a pointer or another slice stored in
one path requires an explicit read before forming the next path. Field and
variant projections are checked against the preceding type.

MIR preserves the checked HIR location access capability. Verification rejects
a store through a read-only Slot or an address result that loses its
qualification. Initialization of fresh compiler storage remains distinct from
assignment through a source access path.

Each lexical scope has an identity and parent. The Slot's scope records where
its path is available; its separate lifetime ID refers to the checked HIR
validity region. Initialization begins a logical object instance, while the
owning expression or block exit ends its validity, including loop, return,
and effect-abandonment exits. These boundaries do not require physical
allocation or deallocation at each evaluation. An indirect or slice_element
path does not extend the lifetime of the storage it reaches. Pointer facts
record those dependencies separately; scope depth alone cannot identify an
object lifetime or distinguish sibling regions.

Each evaluation of `&T{...}` creates a fresh logical temporary, with the
validity region already established in HIR. Loop conditions end their full
expressions before entering the body. Each body execution ends its lexical
regions before the next iteration, including continue and break paths. No
legal reference crosses those lifetime ends, so fixed invocation storage can
be reused with initialization repeated at each evaluation. Recursive calls
and suspended synchronous invocations keep distinct invocation storage.
Zero-sized object temporaries retain a non-null aligned address; zero-sized
slice elements retain their specified non-object address behavior.

MIR instructions cover constants, function values, reads, initialization,
assignment, addresses, structure/enum/slice construction, variadic storage,
layout queries, conversions, scalar operators, calls, Perform, handler-region
entry/exit, Resume, and Print. Each instruction carries typed operand IDs,
result IDs, and semantic operation identity. Only explicit
initialization and assignment instructions carry storage destinations; reading
an enum payload and initializing its pattern binding are separate operations.
Calls retain their checked signature, complete generic
arguments, and direct, requirement, or indirect target. Runtime external calls
are distinguished by their resolved declaration and calling convention.

For a Never-valued projection, MIR lowering evaluates the base location or
value and then the index until control flow terminates. The projection emits
no load or element access. A Location-category base is evaluated as storage,
so a divergent index does not introduce a read of the entire aggregate.
Address-taking and assignment destination evaluation use the same path: a
divergent destination terminates before computing an address or evaluating
the assignment's right-hand side.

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

Edges record their source, target, kind, and scope exits. Return identifies its
checked boundary until generated continuation control flow has routed it to
the corresponding concrete exit. Panic has no operands or normal successor;
Abort represents a runtime-fatal path. Unreachable requires a structural or
verified semantic reason and cannot replace an unresolved proof obligation.

#### Rationale: Explicit Storage and Lifetime

Merge Slots let MIR express branch results, initialization, and addressable
storage using the same read/write operations. This simplifies control-flow
lowering and allows storage to remain explicit across effect suspension.
The tradeoff is additional temporary storage in initial MIR; LLVM promotion
can recover SSA values where addresses and lifetimes permit it.

Scope identities and storage roots distinguish a path's availability from
the lifetime of its referent. Scope depth alone loses the distinction between
sibling scopes. Likewise, one allocation per source expression is insufficient
when repeated address-taken temporaries remain live together. Explicit
identities support lifetime analysis and permit storage reuse when it preserves
observable addresses.

### Optional Object Lifetime Checking

Type checking owns lifetime resolution and the optional check over resolved
HIR. The checker consumes the shared region table and tracks storage roots,
region ancestry, and reference-bearing value copies.
Subobjects share the owner's lifetime; loading a pointer-bearing field reads
its reference dependencies. Static roots have program lifetime. Interprocedural
summaries distinguish references returned from parameters from references
retained elsewhere, reaching a fixed point for recursive direct calls.
Native, indirect and unresolved calls conservatively retain arguments.

The current analysis joins branch and loop aliases and aggregate fields
conservatively. A rejected operation is a source diagnostic only under
`-check-unsafe`; default mode retains the UB contract. This check does not
establish all pointer validity, initialization, bounds or allocation/free
obligations. Later lowering consumes the established storage categories rather
than inferring them from source syntax or optimizer results.

### HIR-to-MIR Lowering

Lowering produces one template for each checked ordinary body and handler
specialization. A non-generic body is a template with no generic arguments.
External declarations retain signatures but have no CFG. Lowering preserves
resolved declarations, substitutions, semantic copy rules, effect environments,
lexical scopes and propagation boundaries. Checked method
targets, intrinsic identities, and types are inputs to this translation.

1. Establish parameter, local, return, and temporary storage and lexical scope
   records. Storage initialization remains at the source evaluation point.
2. For eagerly evaluated operations, evaluate operands left to right; evaluate
   an indirect callee before its arguments and a method base before written
   arguments. Materialize each required value once. Stop the normal path as
   soon as an operand does not complete normally.
3. For `&&` and `||`, emit the left operand and a conditional branch first.
   Evaluate the right operand only in its selected successor. Store the chosen
   Boolean result into a merge Slot before the join.
4. Lower Sequence in place and MatchEnum to tag dispatch and case blocks.
   Normally completing cases initialize the result merge Slot. Return and
   Panic cases do not reach the expression's join. Handler abandonment also
   bypasses the join through the ordinary completion path.
5. Lower If, While, Switch, Break, and Continue to explicit edges. A While
   condition, including nested Handle expressions, belongs in its test block
   and is evaluated again on each back edge.
6. Evaluate LocationPath roots and indices once before using the resulting
   Slot. Read copies the value; AddressOf obtains an address while preserving
   access obligations. An assignment evaluates its destination location before
   its value and writes only if both evaluations complete normally.
7. Retain typed slice bounds and representation obligations. Zero-sized slice
   accesses must not become pointer dereferences. Retain TypeSize and
   TypeAlignment until concrete layout resolves them.
8. Evaluate Handle entries under the outer environment, activate their checked
   bindings together, and lower its body. Preserve masking and restoration on
   all outgoing paths. Perform and potentially effectful calls retain their
   normal successors and suspension semantics for continuation preparation.
   Record the Handle's typed result destination and exit independently of the
   body's normal successor: a handler can supply R even when the body has no
   normal exit. Such an exit receives its result through handler completion.
9. Attach origins to generated instructions, scopes, and edges according to
   [Source Mapping](#source-mapping), preserving source lifetime boundaries.

Variadic packing initializes temporary elements in argument order and supplies
one slice value to the final parameter. Its storage remains live until the
invocation completes, including synchronous suspension and resumption. Leaving
this lifetime never releases pointer-referenced heap objects. Every HIR
operation has a defined MIR translation; missing translations are compiler
errors.

### Generic MIR and Monomorphization

A template has a complete CFG and canonical symbolic types, generic arguments,
constraints, and method requirements. Layout queries and type-dependent
properties remain explicit. Generic validation must establish definition
legality without relying on a future caller to provide missing source types
or undeclared constraints.

`verify_generic_mir` validates each template's structure. Generic MIR analysis
then traverses the template dependency graph, computing effect and pointer
summaries to a conservative fixed point over recursive components. Resume-count
analysis also iterates over loops. Summaries are cached per checked template
context and reused by concrete instantiations through substitution and
validation. Iteration may use sound widening to terminate. An unknown result
remains unknown rather than becoming a positive proof.

Instance collection proceeds as follows:

1. Start from the selected program entry or test entries and explicitly
   required compiler-generated support. Follow reachable direct calls,
   FunctionValue references, and selected handler specializations. FunctionValue
   references retain their target bodies for indirect invocation.
2. Substitute the caller's already recorded generic arguments into the
   callee's recorded arguments. Normalize types, constants, and effect sets.
   Resolve a Requirement target by substituting its canonical interface and
   target types, matching the unique instance pattern, and selecting the
   recorded method implementation.
3. Use `(TemplateId, ordered canonical GenericArguments)` as the instance key.
   The key includes normalized constant values as well as TypeIds and effect
   identities, distinguishing arguments by both kind and value.
   Ordinary body templates are identified by FunctionId. A checked control or
   function-adapter template additionally identifies its explicit effect
   implementation, operation member, receiver, effect/operation context, and
   enclosing result type; symbolic parts are substituted in the key. Runtime receiver values are operands, not specialization keys.
4. Reserve the key before expanding the body. Substitute types, constants, and effect sets,
   method targets, and summary facts, remap local IDs, and enqueue newly
   referenced bodies. External declarations resolve directly to their recorded
   symbol and ABI signature.
5. Validate summary assumptions, resolve concrete type layouts and layout
   queries, prepare continuation frames and generated helpers, and classify
   all ordinary, indirect, handler, helper, and external call ABIs.
6. Verify the resulting concrete MIR and every generated helper before LLVM.

The cache is scoped to a target configuration and compiler invocation.
Persistent caches must additionally distinguish target, checking options,
compiler contract version, and dependencies that affect their facts. Generated
helpers are keyed by the concrete instance, helper role, and source
operation/handler site. Helper reuse requires matching frame layouts and
signatures.

Reserving a key handles recursion with the same key. Expanding sequences such
as `grow[T]` calling `grow[*T]` are bounded by finite, deterministic limits on
active instantiation depth and total instances. Exceeding either limit produces
a compilation diagnostic containing the limit and instantiation chain.
Definition validity is checked independently under
[Constraint Validation](semantic.md#constraint-validation).

When a generic function instance is created, monomorphization substitutes its
ordered type and constant arguments into every recorded constraint as well as
into the function's signature and body. A constant parameter used as an
ordinary expression becomes a typed constant value in the concrete instance.
Symbolic integer expressions in array lengths and other type-level positions
are normalized after substitution. A constraint that still contains a type or
constant parameter remains conditional while the enclosing template is being
checked.
For a concrete instance, MIR verification checks equality after alias
normalization, implicit conversions, numeric, floating-point, integer and
pointer requirements, and equality support. A
failed check is diagnosed at the retained source span. Verification does not
infer a replacement type, reinterpret source syntax, or discard a constraint;
only verified concrete instances proceed to LLVM lowering.

Generic analysis establishes symbolic facts under declared constraints.
Concrete preparation substitutes those facts, validates their conditions, and
resolves the deferred target layout and ABI decisions. Invalid source
definitions remain compilation errors.

Symbolic checking is a compile-time activity. A concrete generic instance must
not receive runtime checks solely to revalidate a fact already established by
symbolic analysis and concrete substitution. Emit runtime checks only when the
program's runtime values require them under the relevant language rule, such as
a bounds or liveness check that could not be proved statically. Reuse validated
facts across verification and lowering for the same concrete instance rather
than independently reconstructing equivalent obligations.

#### Rationale: Template Analysis and Concrete Preparation

Checking templates establishes reusable facts before instance collection.
This avoids repeating source-level name resolution and constraint generation
for every argument sequence. Concrete preparation supplies the information
needed for layout, method materialization, and ABI classification, while
conditional summaries retain the assumptions that each instance must validate.

Canonical instance keys let equivalent argument expressions share generated
code. Reserving a key before expanding its body handles recursive references
to that instance. Recursion that changes arguments creates new keys, so finite
resource limits provide a bounded compilation failure with an instantiation
chain. Constant obligations follow these concrete edges because expanding
value-changing calls into a template's constraint set can itself generate an
unbounded sequence of requirements.

### Analysis Facts

MIR annotations and per-template summaries store analysis facts.
Each summary records its template context, symbolic parameters, assumptions,
results, outstanding proof obligations, and the operation/scope IDs to which
those facts apply. A reusable unconditional fact must hold for every legal
substitution. A conditional fact may be used only after its recorded
predicates have been established; failed or unknown predicates cannot justify
LLVM attributes or elimination of an access check.

Effect summaries distinguish the declared exposed algebraic effect bound from
observations such as output, mutation, allocation, panic, and blocking. A
function's empty algebraic bound does not imply LLVM purity. Calls use the
exposed bound even when a body happens to perform fewer operations. A symbolic
method or indirect call uses the checked interface or function signature's
bound. Unknown pointer behavior or external native behavior receives a
conservative summary unless an independently justified contract is available.

Pointer summaries record dependencies from returned projections to formal
parameter projections, together with reads, writes, escapes, and lifetime or
alias facts affected through pointer arguments. Call-site substitution maps
these paths to actual sources; unqualified parameter indices are insufficient.
Writes or unknown aliases invalidate affected facts. Recursive components use
the same conservative fixed-point rules as ordinary calls. Layout-dependent
predicates, such as zero-sized element handling, remain conditional until
concrete preparation.

The generic summary verifier checks that assumptions refer to declared
constraints or explicit deferred obligations and that each claimed result is
supported by the analysis. Default mode can retain unproved pointer access
obligations under the language UB contract. `-check-unsafe` requires proof of
the access preconditions, after concrete layout discharges any deferred
representation predicates; failure to prove them is a compile-time error.
Structural, type, initialization, effect-bound, and resume-count verification
remain required in both modes.

No control-flow edge inserts a source resource release. Ending a temporary
lifetime or restoring internal handler state is distinct from calling Alloc.free.

### Handler and Continuation Preparation

#### Resume Analysis

Resume analysis runs on the verified generic MIR CFG for each control
specialization and automatic-resumption adapter, before continuation lowering.
It implements the source contract in
[Handler execution](effect-system.md#handler-execution). The baseline algorithm
is forward, flow-sensitive, and path-insensitive: it respects CFG edges and
instruction order but merges predecessor facts without retaining branch
predicates. It must include handler-completion and nonlocal-exit edges from
[Function and Control-Flow Representation](#function-and-control-flow-representation),
not just ordinary fallthrough edges.

For the current invocation's continuation identity, the abstract state is a
subset of `{0, 1, many}`: the possible numbers of resumptions so far, with
`many` meaning at least two. The empty set means unreachable. Initialize the
entry to `{0}` and other block inputs to the empty set. Join predecessor
outputs by set union and process changed blocks with a worklist until no input
or output changes. The finite lattice guarantees convergence, including loops.

| Operation | Transfer and check |
| --- | --- |
| Ordinary instruction or normally returning call | Preserve the current invocation's count. |
| `Resume` for the current identity | Map `0` to `1`, `1` to `many`, and `many` to `many`; reject if the result contains `many`. |
| Conditional branch or enum dispatch | Propagate to every feasible successor; join incoming states by union. |
| `Return`, panic, or an exit leaving this invocation | Record the exit state and terminate that path; prior invalid resumptions remain errors. |

Resume operands are evaluated before the Resume instruction. The transfer
consumes the right to resume immediately before entering the suspended
computation, even when that computation subsequently panics or abandons an
outer boundary. Normal return from Resume preserves the consumed state.
For example, an inner `resume` in the operand of another `resume` consumes the
right first; reaching the outer Resume is a second use. If operand evaluation
exits before reaching any Resume, that Resume consumes nothing.

An `if` or `switch` with one Resume in each exclusive arm joins to `{1}`, not
`many`. An arm that resumes and an arm that does not join to `{0, 1}`; a later
Resume is rejected because one incoming path has consumed the continuation.
Early return, panic, and outward abandonment remove only their own subsequent
paths. A second Resume followed by panic is still rejected.

Loop headers join entry and back-edge states to a fixed point. A reachable
Resume whose normal successor can reach itself through a back edge is rejected. `continue`
propagates to the loop header; `break` propagates to the loop exit. A loop may
contain Resume when every path after it leaves the loop before another
iteration, provided later code also respects the consumed state. The baseline
does not prove iteration counts or correlations between repeated conditions.
An implementation may refine feasibility with sound constant or predicate
proofs; every removed edge must be justified, and unknown conditions retain
all successors. This permits conservative rejection of safe correlated paths
without making source acceptance depend on backend optimization level.

Source binding restricts `resume` to its enclosing control body; an ordinary
function, including a nested function if supported, cannot capture or indirectly
invoke that body's continuation. A nested control body binds its own identity.
Calls and Perform may invoke other handlers, but those dynamic invocations
start at `{0}` independently, including recursive calls to the same control
specialization. Their resumptions never increment the caller's count. A call's
possible normal return preserves that count; a proven outward exit terminates
the relevant path. Unknown call behavior retains the possible normal successor.
Generated callbacks that represent pieces of one invocation preserve its
original identity and must not reset its count.

Record the proof, exit states, reachability assumptions, and source origins in
the verified generic summary. Apply the same verification to synthesized
adapters: their ordinary function call preserves `{0}`, and their normal-return
path performs one Resume. Non-escape follows from source binding plus HIR/MIR
checks that continuation identities occur only in their permitted operations.

Summaries also record whether a checked handler can resume and whether it can
normally return without resuming. These facts are tied to the specialization
and its verified assumptions. An unknown provider permits either behavior.
The operation's declared result type and a callee's exposed effect bound do
not encode a promise that a continuation will be resumed. Summary recursion
or an unknown fact cannot justify assuming that an effectful call returns
normally or that its operation result has been initialized.

The source-level performance constraints and non-guarantees are defined in
[Effect System: Execution Guarantees](effect-system.md#execution-guarantees).
The following sections specify concrete lowering and optimization behavior.

#### Direct Resumption Simplification

Concrete MIR optimization runs after generic substitution and semantic
verification, before continuation construction. It derives conservative
execution summaries from Perform operations and the concrete call graph.
Call-graph propagation reaches a fixed point, including recursive cycles.
An external body's exposed effect bound is its conservative summary. Public
`uses` bounds remain source contracts; an unused permission in a visible
body does not by itself require dispatch or continuation storage.

A handler specialization may become an ordinary function when every normal
return is a tail Resume, its computation cannot perform effects or install
handlers, and ending its frame before the suspended computation runs preserves
storage lifetimes. The ordinary function returns the Resume input, whose type
is the operation result rather than the handling boundary's result. Panic and
divergence retain their original behavior. The current proof excludes pending
cleanup, address-taking and array-to-slice construction in the handler frame,
and calls whose execution summary is unknown or contains control machinery.
The same proof applies to explicit control bodies and automatic-resumption
adapters for `func` implementations.

Provider selection tracks the lexical installation stack over ordinary CFG
edges. Conflicting incoming stacks prevent specialization of that function.
Lookup uses the complete effect instantiation, operation identity and operation
generic arguments. An inner binding shadows an outer binding even when the
inner implementation cannot be simplified. Receiver values and pointer
captures are evaluated at their original installation sites.

A proved Perform becomes a call to the ordinary provider function. An ordinary
helper may be specialized when its transitive operations all have proved
providers and it contains no handler installation, Resume, or cleanup routing.
The specialization receives captured receivers as extra ordinary parameters;
it captures no runtime handler context. Reuse keys contain the concrete helper
and provider identities, while receiver values remain call arguments. Recursive
calls reuse an identity reserved before processing the specialization's body.

A handling boundary may be removed when all its reachable body paths contain
no remaining suspension or unknown call, all child boundaries can also be
removed, and its normal result is available from the body. Removing
HandleEnd substitutes that body value at every use. Entry evaluation remains
in place. Other boundaries and handler implementations retain ordinary masking,
forwarding, resumption, abandonment and cleanup lowering. MIR verification runs
again before continuation analysis; subsequent LLVM optimization may inline
ordinary calls and promote their storage.

#### Continuation Construction

Concrete preparation identifies potentially suspending Perform operations and
calls from the remaining concrete bodies and conservative execution summaries.
It splits their continuations and computes the values, Slots, scope state, and
handler environment live across each point.
It creates typed stack frames and callback bodies with explicit state dispatch.

If preparation proves the selected handler cannot resume, it may eliminate
that invocation's resume callback and state captured only for resumption.
Argument evaluation and storage needed by the handler, its result, or other
live invocations must remain. This optimization requires a proved provider
selection and summary. Mixed or unknown providers retain the machinery
required for possible resumption.

#### Handler Dispatch and Environment Restoration

Concrete preparation lowers a known local provider to a direct call to a
handler adapter. For an unknown provider, it emits a hidden-context lookup
using the resolved effect identity and fixed dispatch layout. The adapter
supplies the operation arguments, receiver, continuation, and checked result
context to the selected handler specialization.

Dispatch distinguishes the environment saved at the operation site from the
environment used to execute its selected implementation. The latter masks the
selected dynamic binding while preserving existing masks and the required
sibling/outer bindings. Lookup uses the complete effect instantiation identity
and selects the nearest active binding. Two installations of the same target
type remain distinct bindings with distinct receiver values and boundaries.
Forwarding performs a new lookup in the implementation environment; it does
not reuse the masked provider.

Resume invokes the saved continuation under the operation-site environment.
Its normal return restores the implementation environment, including that
implementation's mask. For the observable nesting and forwarding trace, see
[Handler nesting and forwarding](effect-system.md#handler-nesting-and-forwarding).
Context restoration
occurs on each actual exit, including forwarding through another handler and
completion paths that bypass Resume. Internal restoration does not call user
cleanup operations.

#### Completion Classification

The completion representation implements the distinction between normal
resumption completion and outward abandonment defined in
[Handler execution](effect-system.md#handler-execution). Routing records the
dynamic invocation identity, checked handling target, completion kind, and
typed payload. Dynamic handling boundaries retain their parent boundary,
independently of the effect lookup slots and their masks. Each invocation also
retains the completion callback and frame
for its handling boundary. When a handler finishes inside an outer resumed
computation, this route continues after the inner boundary toward the outer
delimiter. A normal completion selects the waiting Resume's successor;
an outward transfer selects the target boundary's completion entry and
bypasses the abandoned continuation.

If the completed handler's boundary encloses the waiting continuation's
delimiter, completion transfers outward to that boundary and abandons the
waiting continuation. The completed result is stored before unwinding;
execution after the target boundary occurs once. This includes an outer
handler invoking an active inner sibling whose resumption completes the outer
handler.

Nonlocal Return, Break, and Continue exits preserve their lexical targets
across generated callback boundaries. Handler completion without resumption
uses the same routing infrastructure with a distinct completion kind, checked
handling target, and typed R payload. Unit and zero-sized payloads follow the
same control-flow classification. Panic and runtime-fatal abort terminate the
process directly.

Concrete preparation may lower a local completion to a branch and a cross-call
completion to a tag and typed payload. It records these choices in the
prepared control flow and ABI records.

#### Result Propagation

Generated calls and callbacks propagate completion information before loading
normal results. Only a normal Resume completion initializes its R result;
only an actual resumption initializes the suspended operation's result. A
non-tail Resume retains the handler computation that follows its normal
completion. Abandoned expression paths skip their remaining operations.

The preparation pass establishes the handler result in surviving storage
before ending abandoned frame lifetimes. A handler result destination remains
available even when the handled body has no normal successor.

#### Continuation Lifetime

Continuation frames have the synchronous lifetime of the suspended invocation;
nested and recursive invocations have distinct frame instances. Capturing a
Slot's address must not move its live object or change its source lifetime.
Compiler-managed stack state and non-escape apply to both completion paths.

Suspended objects referenced by operation arguments remain live through their
uses in the handler, even when the continuation will not resume. Retaining a
frame does not extend an object's source lifetime after scope exit. Pointer
and slice payloads retain their referent obligations when their descriptors
are copied into completion records.

Frame lifetime ends occur on each actual exit, including forwarding and
completion paths that bypass Resume. Deferred calls execute before the
corresponding exited source scopes and frame storage become invalid.

#### Prepared Output

Final concrete MIR contains explicit frame/context storage, calls, dispatch,
completion routing, and ordinary terminators. Every Perform, Handle, and Resume
has been expanded into these concrete operations before LLVM lowering.
Generated adapters and callbacks pass the checks described under
[Generated Helper Verification](#generated-helper-verification).

#### Optimization Rationale

Dynamic invocation identities distinguish repeated uses of the same handler
and handling boundary. Completion kind and target distinguish a normal result
for a waiting Resume from an outward transfer. A single cancellation flag
loses that distinction, and routing every completion to the outermost Handle
would skip handler code that should run after normal resumption. Explicit
completion records preserve both cases across generated callback boundaries,
at the cost of carrying and checking completion state where it remains needed.

The cost target is ordinary control flow and explicit result propagation for
equivalent behavior. A proved non-resuming provider permits elimination of
its resume callback and state captured solely for resumption. Unknown
providers retain support for both completion paths; mixed handlers retain
the state required by their resuming paths. Context passing, indirect calls,
frames, and completion checks depend on the available analysis facts. Tail
resumption alone is insufficient to establish that this machinery can be
eliminated.

### MIR Invariants and Verification

#### Generic Structure and Storage

`verify_generic_mir` checks the following structural and symbolic invariants:

- every operand, Slot, declaration, scope, and target exists and has the required
  canonical type; generic arguments have the declared kinds;
- SSA definitions are unique and dominate uses; merge Slots are initialized on
  every incoming normal path before reading;
- block terminators are complete, edge endpoints agree, and no reachable
  instruction follows a terminator;
- a handler-only `HandleEnd` block is marked as an effect completion entry.
  It has no normal body operand and is entered only by matching dynamic
  abandonment routing. Analysis control flow includes an edge from its matching
  `HandleBegin` to this completion block; LLVM emits the corresponding runtime
  dispatch. A value operand on a normal `HandleEnd` is checked on its ordinary
  incoming path, while handler completion supplies the result through the
  handling-result slot;
- storage root identities are unique; by-value layout dependencies are acyclic;
- directly owned storage reads may be uninitialized in default mode, where
  reading one has undefined behavior; in `-check-unsafe` mode each read is
  supported by initialization facts or a runtime check; aliasing writes update
  or invalidate those facts;
- a fresh temporary is initialized before its dynamically created address is used;
- projections match their input types, and enum payload access is guarded by
  the active variant;
- indirect address sources and slice/index operands are available at each use;
- pointer and slice backing-lifetime obligations are retained through every
  operation that may access referenced storage, including after control-flow
  joins; pointer obligations are recorded even if a location is only addressed;
- scope/lifetime boundaries, loop targets, and return/test boundaries agree;
- calls preserve checked target kinds, signatures, substitutions, and effect
  bounds; handler and continuation operations use their checked identities.

#### Analysis Summary Validation

`verify_generic_analysis_summaries` checks effect-bound acceptance, resume
usage, assumptions, dependency substitution, proof statuses, and references
from facts back to the verified CFG. Known invalid source operations cannot be
hidden behind an unknown summary.

#### Concrete Types and Layouts

`verify_concrete_mir` repeats structural checks after substitution and generated
control-flow expansion. All required method implementations, type properties,
layouts, frame fields, external symbols, and ABI signatures must be concrete.
It checks conditional summary facts before use and required pointer proofs for
the selected mode, and verifies agreement between every call site and entry
signature. A symbolic query or unresolved requirement cannot reach LLVM.

#### Completion and Result Validation

For every retained suspension site, the concrete verifier checks that
continuation metadata has matching effects and valid resume edges subject to
the at-most-once proof, or a verified reason for omitting the resume edge.
Every normal handler result has a destination even if the handled body has no
normal successor.

The verifier checks that abandonment edges skip suspended source operations,
a waiting Resume continues only on its own normal completion, and completion
payloads are initialized with the target's required type. The operation result
is produced only by resumption and cannot be captured as an input live value
at its own suspension point or loaded on abandonment.

#### Frame and Environment Validation

The concrete verifier checks handler masking and restoration on each exit,
and frame liveness through handler argument uses and result transfer to
surviving storage. Eliminated continuation state requires a recorded
non-resumption proof and must have no remaining uses.

#### Generated Helper Verification

Generated adapters and callbacks undergo the same structural, type, SSA,
lifetime, and ABI checks as source bodies. `verify_concrete_mir` checks their
completion routing and agreement between every call site and entry signature,
including hidden context, frame, and result parameters.

### MIR Dumps

`--emit-mir[=stage[,stage...]]` accepts `initial` and `verified`; the default is
`verified`. These names designate exactly these snapshots:

| Stage | Snapshot |
| --- | --- |
| `initial` | Immediately after HIR-to-MIR template construction, before `verify_generic_mir`, generic analysis, or instance collection. Includes non-generic bodies and symbolic templates. |
| `verified` | After concrete substitution, summary validation, continuation/layout/ABI preparation, and successful `verify_concrete_mir`. Contains the materialized instances and generated helpers used by LLVM. |

Each dump identifies its snapshot, representation form, and verification status.
Template dumps show declared parameters and recorded argument expressions;
concrete dumps show canonical type and effect-set arguments and helper origins.
Both include block/edge IDs, predecessors, typed operands, Slot roots and
projections, scope identities, and source origins. Available analysis facts are
included; absent facts must not be presented as proofs. Dumps do not change
compilation semantics.

Failures produce diagnostics without an automatic dump. With `--dump-on-error`,
the compilation driver writes the failing MIR representation and names the
actual gate or preparation step, including a failed/unverified status. Such a diagnostic
dump is not evidence that the `verified` snapshot was successfully reached and
need not coincide with one of the two user-selected snapshots.

## LLVM IR

LLVM lowering consumes only concrete MIR instances and generated helpers that
have passed [concrete MIR verification](#mir-invariants-and-verification).
It maps concrete types, operands, control flow, and prepared calling
conventions to LLVM while preserving source-language semantics.

Lowering maps verified operands directly to LLVM operations, using the shared
type table for canonical types and alias normalization.
Runtime checks required by source semantics, such as bounds and division checks,
remain part of the generated code.

### Target and Type Mapping

One target configuration is selected for a compiler invocation. The default is the host target. `--target=<triple>` selects an explicit target. Supported architectures are `aarch64` (arm64) and `x86_64` (x86-64), each for macOS, Windows, and Linux triples. Other architecture or operating-system combinations are rejected. LLVM `DataLayout` is obtained from the selected target machine and defines pointer widths, alignments, and aggregate layout. Fixed-width integer primitives use the signedness and width specified by their definitions. `bool` has two logical values. String literal bytes use static storage when materialized as `[]const u8`; slice layout and source operations are defined in [Pointers and Slices](pointers-and-slices.md), while backend representation is selected by the implementation. `std/vec.Vec[T]` is an ordinary library structure containing a pointer, length, and capacity. The zero-tuple has no runtime payload.

Pointer values use target pointers. Access qualification changes neither
layout nor ABI classification for corresponding pointer or slice types.
Qualification-only conversions require no runtime work. Function values use a callable code address
and the prepared Ryo signature; they do not capture a receiver, lexical values,
or a handler environment. Any adapter needed for a checked effect-bound
conversion or an external declaration is prepared and verified before LLVM.
`[]T` uses the backend-selected
representation described in [Pointers and Slices](pointers-and-slices.md); it is not required to have a
fixed LLVM layout.

Nonzero-sized objects have stable addresses while live. Zero-sized objects do
not require storage allocation; their nonzero, correctly aligned address may
be shared with other zero-sized objects. Concrete preparation computes
structure field offsets and alignments from the selected target's storage
layout. LLVM lowering uses those prepared layouts.

Each concrete enum instance has one logical `EnumLayout` containing variant
identities, payload types, physical encodings, payload offsets and alignments,
and total size and alignment. The layout is
created after generic type arguments are substituted. Its physical encoding uses an explicit or packed
discriminant, a proven niche, or no stored discriminant when every consumer can
determine the active variant. The baseline encoding uses an explicit
discriminant. Each layout change preserves construction, copying, parameter
transfer, return, switch, and access semantics.

### Internal Calling Convention

Ryo-defined functions use a private internal calling convention. External
declarations use the distinct boundary below. ABI classification uses the
selected target triple and LLVM DataLayout; Ryo does not promise internal ABI
stability across targets or compiler versions. Scalar and pointer parameters
and results use direct LLVM values when the target convention permits.

ABI preparation and subsequent optimization choose physical representations
under [Value Semantics and Parameter Passing](value-semantics.md). Definitions,
calls, and generated adapters must agree on the chosen convention.

Aggregate classification considers size, alignment, and target rules. For the
supported integer/pointer aggregates, AArch64 permits direct aggregates up to
16 bytes with alignment up to 16; x86-64 System V additionally requires natural
field alignment. x86-64 Windows permits direct aggregates of 1, 2, 4, or 8 bytes
with alignment up to 8. Other aggregates use caller-provided copy storage and
indirect results use `sret`. Zero-sized results have no runtime payload.
The exact LLVM argument types and attributes are part of the prepared ABI
record and agree at definitions, direct calls, and indirect calls.
The backend builds one parameter attribute list per function ABI, including
typed `byval`, typed `sret`, and alignment. Definitions, ordinary calls, and
handler dispatch adapters consume this same list. An opaque LLVM pointer
argument alone does not describe the aggregate transfer convention.

An enum parameter or result is classified using its target size, target LLVM
ABI, and `EnumLayout`. ABI preparation computes the classification once per
instantiated enum and target. LLVM lowering uses that record at function
definitions and call sites.

Arguments are evaluated from left to right. The callee establishes the result
before returning to the caller.

The ABI record also describes hidden effect context, continuation/completion
state, and generated frame arguments. Their types and order are fixed for each
prepared signature and verified at all callers, adapters, and callback entries.
It specifies how callers distinguish normal results from completion transfers,
which dynamic boundary receives each transfer, and the layout of its typed
payload. A bypassed call has no initialized ordinary result, including in an
indirect or aggregate-return ABI; callers inspect completion before accessing
that result. An ordinary void LLVM callback return alone does not establish
normal Ryo completion.
An indirect call obtains its environment from the call site. Variadic source
parameters lower to one ordinary slice argument after HIR packing; they do not
become LLVM varargs. Indirect passing still implements a value copy, so a
callee's by-value parameter cannot alias the caller's object in a way that
changes source behavior.

#### Rationale: Prepared Calling Conventions

One prepared ABI record gives definitions, direct calls, indirect calls, and
generated adapters the same classification of arguments, results, and hidden
state. Computing these decisions independently at emission sites would
duplicate target rules and make aggregate storage or completion-state
disagreements harder to detect. Preparation exposes those disagreements to
MIR verification before LLVM emission.

The private Ryo convention accommodates effect contexts and completion
transfers. Native calls use the linked implementation's convention and
explicit boundary types. Keeping these conventions separate supports changes
to internal representation while making native interoperability depend on a
checked ABI bridge.

### External Calls

An external declaration records an unmangled link symbol from its declared
name or explicit symbol alias, a native target calling convention, and concrete
parameter and result types. Its implementation is supplied at link time; the
same declaration is used across generic specializations. External declarations
have neither a Ryo body nor generic parameters. Prepared external calls pass
only their explicit arguments and target-required aggregate/result storage.
The linked implementation must match the classified signature and source
value contract. The runtime symbols in [Runtime](runtime.md) have explicit
C ABI contracts; arbitrary Ryo aggregate layouts are not a portable C ABI.

All declarations of the same external symbol, including declarations in
different modules, must have compatible native signatures. A known signature
conflict is a compile-time error; missing native definitions are link errors.
Compatibility includes `byval`/`sret` attributes, their storage types, and
alignment requirements. Equal LLVM function types containing opaque pointers
alone do not establish ABI compatibility.
Source effect bounds still constrain callers but do not cause native work to
be intercepted by Handle. Ryo function values and native callback pointers
are not interchangeable without a prepared ABI bridge. No automatic export of
ordinary Ryo functions to a public native ABI is implied.

### Explicit C Boundary

[C Interoperability](c-interop.md) owns the source contract. Parsing preserves
ABI markers, symbol aliases, C record and `unknown` declarations, C string literals
and C variadic syntax. Resolution binds source declarations normally. The type
checker owns C signature compatibility, field validity, function-pointer
identity, export effect restrictions and variadic promotion decisions. Promotions
are recorded as checked implicit conversions and emitted as HIR conversions;
the backend must not infer numeric source intent or repeat these checks. For the
currently supported C ABI profiles, the checker derives variadic integer
promotions from the resolved Ryo primitive type and target profile. C rank is
not a separate Ryo type identity; profiles that eventually need distinctions
between C types with the same Ryo representation may add internal metadata at
the type-resolution boundary. All currently supported profiles use a 32-bit C
`int`, so the current checker does not implement a general arbitrary-range
promotion model.

The Driver resolves the target triple once for semantic ABI selection and LLVM
code generation. Runtime compilation, native C compilation and linking share
Clang target arguments, including an explicitly selected sysroot. Architecture
comes from that triple; the backend does not consume SDK headers. Prebuilt
native inputs must match the selected ABI profile.

The type table owns `c_layout`, nominal declaration kind (including unknown
declarations), and the `CFunction` signature (result followed by parameter
types, plus a variadic flag). `void` has its own HIR type kind; unknown named
types remain `Named` and carry `TypeDecl::Kind::Unknown`. The `CFunction` kind itself
encodes the C ABI and participates in type identity. LLVM indirect calls derive
signature classification and attributes from the callee operand's semantic
type, not from its originating declaration or LLVM's opaque pointer type.
Function-address lowering selects the C wrapper for exports, never the internal
Ryo body. HIR makes native function
addresses and indirect calls explicit. MIR retains `FunctionAddress` and
`IndirectCall`, native symbols and C ABI flags. The target is evaluated once;
`defer` captures it together with the argument values. Exported functions are
reachability roots during monomorphization and effect simplification, and
function-address instructions retain their callees.

C Boolean storage uses `i8` (size/alignment 1, canonical bytes 0/1), while
scalar call values use `i1`. C signature preparation explicitly selects
`zeroext` for bool parameters/results on x86-64 and Darwin AArch64; AAPCS64
uses `i1` without an extension attribute. Indirect calls and export wrappers
share this rule. This is a native ABI decision, not a consequence of using
LLVM `i1` internally. Bool fields and arrays use byte storage before aggregate
classification. Variadic bool operands have already been promoted to `i32` by
semantic checking.

LLVM owns physical ABI classification, including scalar extension attributes,
SysV integer/SSE eightbytes and register exhaustion, AArch64 homogeneous float
aggregates and integer coercions, Windows x64 small-record coercions, and
indirect/byval/sret storage. Classification for explicit C records is separate
from the internal Ryo ABI. Direct native calls, indirect calls and export
wrappers share signature preparation. Coercion temporaries accommodate both
representations and initialize padding before transfer. LLVM module verification
runs after generation and optimization.

For an explicit C record, LLVM `DataLayout` is the single layout authority:
record size and alignment, field offsets, field GEPs, nested records, and fixed
array element strides all use that layout. The ordinary Ryo record layout
algorithm is not used to compute C field addresses. Fixed arrays are emitted as
LLVM arrays, whose element allocation size supplies the C stride and whose total
allocation size supplies the containing field's size. Compile-time
`sizeof`/`alignof` folding uses the shared C-compatible storage-layout facts;
for the currently supported 64-bit profiles those facts match the target
`DataLayout`. Adding a target with different aggregate rules must update that
profile before constant folding is enabled for it.

An export wrapper accepts the physical C signature, reconstructs Ryo arguments,
creates independent Ryo invocation state and calls the ordinary internal body.
It converts the result back to the C representation. No lexical effect context
is inherited through C. Unexpected suspension aborts; panic cannot unwind
across the boundary. Cross-thread entry is unsupported, with no runtime thread
check. C strings lower to immutable NUL-terminated globals.

### MIR Lowering

#### Control-Flow Expansion

A MIR block may expand into several LLVM blocks for checked arithmetic,
formatting, or other explicitly specified primitive operations. Lowering records
the entry and normal exits of each expansion; MIR successor edges connect to
those exits, and failure paths have no normal successor. It preserves the
already prepared continuation and nonlocal-exit routing. Source panic uses no
exception-unwinding or recovery edge.

#### Storage and Value Transfer

Address-free MIR values map to LLVM SSA values. Owned Slots map to stack
storage, including prepared continuation frames; indirect Slots address the
storage identified by their pointer operands. Field and payload projections
use verified layout. An entry-block alloca is valid only when its reuse
preserves every logical object's lifetime and observable address. Repeated
evaluations with overlapping temporary lifetimes require distinct storage.

Effect dispatch scratch storage belongs to each generated LLVM function
invocation. Boundary tokens, captured receiver cells, parent dispatch entries,
masked contexts, operation arguments and results, invocation records, resume
results, and continuation-site records use entry-block allocations. Repeated
execution of a dispatch site reuses these cells after its synchronous handling
completes. Recursive calls and continuation callback invocations own separate
frames, keeping simultaneously active dispatches distinct. This storage policy
preserves source temporary identity and lifetime requirements above.

C ABI conversion buffers, indirect argument copies, return buffers, enum
representation scratch and formatter scratch use entry-block storage. These
buffers have no independently observable source object identity; repeated
synchronous uses reuse them. Source temporaries use fixed invocation storage
as well: lifetime checks prohibit legal cross-iteration references, while
separate sites and recursive invocations preserve overlapping object identity.
Their initialization remains at the evaluation site; storage allocation does
not mark the beginning of a logical lifetime. Print output buffers use paired
stack save and restore operations. A lifetime-end marker alone would not reclaim stack
space from repeated allocations.

LLVM `mem2reg` promotes eligible storage at every optimization level, including
O0. It does not promote address-observed objects. Module verification runs
before representation promotion and after the optimization pipeline.

#### Copy Elimination and Storage Reuse

The correctness contract is defined in
[Value Semantics and Parameter Passing](value-semantics.md#flexible-physical-representation).
The following are permitted optimization opportunities, not guarantees that
the current lowering and LLVM pipeline eliminate every eligible copy:

- An aggregate copy may be replaced by its observable fields. If a call
  modifies the caller's object through a second pointer argument, a value
  parameter must retain its pre-call contents, but only fields subsequently
  observed need be saved when all other observations can be excluded.
- A comparison between the addresses of distinct live non-zero-sized values
  may fold to false when their distinct identity is established. If the
  comparison is their only address use, this may eliminate both address
  computations and otherwise unnecessary storage; it does not permit exposing
  one address as two distinguishable objects.
- In-place result construction and reuse of dead storage require that no
  surviving alias can distinguish the change. Liveness of a local name alone
  is insufficient: pointers, slices, deferred calls, and effect continuations
  may still observe its storage. Copied pointer and slice components must
  retain their specified sharing relationships.

An unavailable external body is a proof boundary. Given pointers to both an
original and a parameter copy, a native callee may compare their addresses or
mutate either object within its contract. Without a justified stronger
summary, the optimizer must preserve both objects' independence. A handler
that receives a parameter address may similarly observe it before or after
resumption; suspension alone does not make that storage dead.

Failure to prove storage sharing safe requires retaining the necessary value
or storage, not necessarily copying the entire aggregate. These optimization
proof obligations apply in every compilation mode. They are distinct from
the optional `-check-unsafe` analysis that proves source memory accesses safe;
disabling that analysis does not authorize an otherwise unproven rewrite.

Value transfer lowers to the representation copy required by the type. Enum
construction, tag tests, and access use the same `EnumLayout` mapping.
Custom equality reaches LLVM as ordinary calls selected by the checked ordered
`Eq[R] for L` protocol, with the same value-passing ABI as other functions. LLVM does not
synthesize structure, enum, or newtype equality from layout. Built-in scalar
and pointer equality uses typed MIR operations. Array and slice comparisons
arrive as ordinary library calls and loops. Unit comparisons are intrinsic.
Equality between untyped string constants is resolved during constant evaluation.

#### Pointer Attributes

LLVM lowering emits attributes only from verified MIR facts. Pointer
parameters receive no validity, alignment, dereferenceability, or alias
attributes without a source-level proof. `const` alone also does not justify
LLVM `readonly`, invariant-memory, or no-alias assumptions: other aliases and
explicit pointer casts may still permit writes to mutable backing storage. Pointer equality lowers to an address
comparison and does not establish that either pointer can access an object.

#### Integer and Boolean Operations

Signed division and remainder use a checked lowering path. A zero divisor
transfers control to the language panic path before `sdiv` or `srem`. The
signed minimum value divided by `-1` is handled as the defined Ryo result
(`MIN` for division and `0` for remainder) without executing an LLVM operation
with that operand pair. This preserves Ryo's arithmetic rule without relying on
LLVM's poison-producing exceptional case.

Unsigned division and remainder likewise check zero before their LLVM
operation. Integer addition, subtraction, multiplication, and negation preserve
modulo arithmetic and carry no unproved `nsw` or `nuw` flags. Boolean SSA values
use i1 and memory uses the valid bytes 0 and 1 as specified in
[Primitive Types](primitive-types.md).

Shift lowering checks a signed runtime count for negativity before narrowing
or converting it. A negative count takes the panic path. Counts at least the
left operand's bit width produce the specified zero-fill or sign-fill result.
Every emitted LLVM shift receives an in-range count, including when lowering
uses selects; masking or truncating an oversized source count must not turn it
into an ordinary small shift. Integer conversions extend according to source
signedness and truncate only as required by the checked target type.

#### Floating-Point Operations

Floating-point rules are defined in [Floating-Point Types](floating-point.md).
Concrete MIR must distinguish integer and floating-point arithmetic,
comparisons, and conversions from the checked operand types. The verifier
checks the selected operation, result format, and conversion mode; later
phases must not reinterpret a source operator to repair a missing distinction.

LLVM maps binary32, binary64, and binary128 to `float`, `double`, and `fp128`,
respectively. It uses ordered floating-point predicates for `==` and ordering,
and unordered-or-not-equal for `!=`. The standard array and slice `Eq`
instances compare elements through their equality operation, preserving these
rules for floating-point elements, including self-comparisons. Custom `Eq`
calls retain their implementation's behavior. Arithmetic carries
no fast-math flags that assume away NaNs, infinities, signed zeros, or rounding
boundaries. FMA contraction and excess precision must be disabled unless
proved equivalent. Target settings and any software helpers must preserve
gradual underflow and the fixed nontrapping environment. Constant folding and
runtime lowering implement the same typed operation rules.

Float-to-integer lowering checks finiteness and the range of the truncated
value before executing LLVM `fptosi` or `fptoui`; invalid operands take the
panic path. Rounded floating-point representations of integer maximum bounds
are not sufficient range checks. No execution may reach a poison-producing
conversion, including through speculative expressions or a `select`.

Binary128 legalization may require software helper calls. Target preparation
owns their availability, link dependencies, and ABI classification, including
aggregate fields and internal, external, handler, and continuation signatures.
It must not reuse integer argument classification just because storage sizes
match. Object emission must make helper dependencies available to the link
step; the host's C `long double` is not a portable binary128 implementation.
Formatting must also consume the selected format without narrowing `f128`.
Unavailable target support is diagnosed rather than replaced with a lower
precision. These helpers introduce neither source effects nor implicit heap
allocation.

#### Indexed Access

Slice indexing evaluates its operands once and checks the logical bounds,
including negative signed indices, before forming or accessing an element.
It must not narrow an out-of-range index into a valid one. Nonzero-sized elements use verified
layout and pointer-access obligations. Zero-sized elements require no storage
access and their address operation does not establish a dereferenceable
object. TypeSize and TypeAlignment have already been resolved from the same
concrete layouts used by all consumers.

#### Output and Panic

A MIR print operation lowers to type-directed formatting. The selected concrete
type and its fields or active enum variant come from
verified MIR and target layout. The generated code formats in one pass into a
fixed-size buffer, writes full buffers as needed, appends a newline, and writes
the remaining bytes. Floating-point leaves use the matching private runtime
formatter; binary128 is passed as its IEEE bit pattern and is never narrowed.
After a failed write, generated code makes no further output calls. The
source-level contract is defined in [Print](print.md); the linked runtime
interface is defined in [Runtime](runtime.md).

The panic terminator lowers to a non-returning runtime abort call.

### Runtime Calls

Generated code calls the functions defined in [Runtime](runtime.md). The
byte-level allocation lowering is specified in [Allocation](allocation.md);
slice construction and zero-sized element handling are specified in
[Pointers and Slices](pointers-and-slices.md).

### LLVM Verification

LLVM verification runs after lowering and after each optimization pipeline.
It checks LLVM structural validity after the source-language and MIR
validation gates have succeeded. LLVM attributes and metadata cannot make an
invalid MIR operation valid.

Optimizations preserve defined values, evaluation order, allocation-failure
and runtime-fatal behavior, panic-mode behavior, stable object addresses,
logical enum values, and valid pointer accesses.
Enum physical representation changes use one consistent `EnumLayout`
transformation. Permitted and forbidden transformations are defined in
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).

`--opt-level=<0|1|2|3>` selects the LLVM module and target code generation
optimization level; the default is `3`. The selected level applies to LLVM IR
output, objects, and executables. Level `0` uses LLVM's O0 pipeline. Runtime
compilation uses the same numeric level for executable builds, as defined in
[Runtime](runtime.md).


### Incomplete types and pointer erasure

The parser retains the keyword `void` in the existing named type-expression
form; no synthetic core declaration or AST semantic flag is created.
Type syntax resolution produces `HIRType::Kind::Void`. An unknown declaration
has `TypeDecl::Kind::Unknown`; its semantic type uses the existing nominal
`Named` representation and declaration identity. `unknown` is not a type
expression and the parser rejects it there.

The type table's `incomplete` query follows alias and newtype underlying
types to `Void` or a nominal unknown declaration. Type checking rejects
incomplete value uses and void-based newtypes, while permitting aliases and
pointers to incomplete types. Storage layout never invents a layout for an
incomplete type. MIR's recursive type validation permits incomplete referents
and their aliases without treating a missing layout as overflow.

Implicit pointer erasure is a directed conversion owned by the type table,
with the usual outer access qualification rule. Constraint solving retains
this as conversion rather than unifying the pointees. Exact type equality and
nested pointer identity remain unchanged. HIR/MIR conversion operations and
the backend consume the validated pointer conversion; they do not interpret
the source spelling or recognize `ffi.c_void` specially.
