# Ryo Compiler Design

This document defines ownership of source normalization and semantic facts
across compiler phases, the compilation pipeline, and its validation gates.
Source compilation units and entry selection are defined in
[Modules](modules.md). This document also specifies the HIR, MIR, and LLVM
lowering contracts.
The contracts are normative; [Implementation Status](implementation-status.md)
records implementation coverage separately.

## Phase Responsibilities

| Phase | Responsibility | Output requirement |
| --- | --- | --- |
| Parser | Recognize grammar, retain source forms needed later, and normalize only forms determined by local syntax. Do not bind names, infer types, select methods, or insert operations requiring semantic validation. | Syntax-only AST; disambiguation information is nonauthoritative until name resolution and type checking. |
| Module loading | Discover compilation units and resolve import paths in the module graph. | Import-to-module bindings separate from the written import declarations. |
| Name resolution | Bind identifiers to declarations and scopes, applying module visibility. | Resolved declaration identities; unresolved or ambiguous names are errors. |
| Type checking | Infer expression types and generic type/value arguments, solve constraints, validate definitions, method requirements, and handler uses. | Canonical types, complete kinded generic arguments, resolved call and handler requirements, and source-boundary identities. |
| HIR lowering | Expand forms that require resolved names or types; make semantic operations explicit. | Typed HIR with canonical types and resolved operations, independent of source spelling. |
| MIR lowering | Normalize control flow and make storage and runtime operations explicit. | Typed MIR whose operations and edges preserve verified HIR semantics. |
| MIR analysis | Check effect bounds, resume usage, and pointer obligations over the CFG. | Verified summaries with explicit assumptions and unresolved proof obligations. |
| Concrete preparation | Substitute generic arguments, materialize method implementations, lower continuations, and prepare target layout and ABI. | Concrete MIR and generated helpers with all representation decisions verified before LLVM. |

The phase division is a responsibility boundary; an implementation may run
adjacent phases in one pass, provided each phase's output requirements are met
before later decisions use them. The validation gates below remain distinct
even when their implementation shares traversal code.

### Parser and AST Invariants

The parsed AST is an immutable input to semantic analysis. A type expression
records written names, type arguments, pointer/slice/array structure, and source
spans. Generic arguments retain type, integer constant, or Boolean constant
syntax; a bare name is resolved against the declared parameter kind during type checking. A
form retained to disambiguate a type expression from a value expression
does not assert that the name denotes a type. The parser must preserve enough
of that form for the responsible semantic phase to decide it once.
An inferred array length marker is retained explicitly in the AST; it is valid
only for array literals and initialized local declarations. It is not a
symbolic length or a type-level inference variable.

Integer tokens are converted to the compiler's exact `BigInt` value
while parsing. The AST retains the original token spelling for source
diagnostics, but HIR and MIR carry only the normalized value. The compile-time
integer evaluator owns constant arithmetic, comparison, representability, and
conversion operations; parser, type checker, and IR layers do not depend on
LLVM integer classes. The LLVM backend converts a checked integer value to an
LLVM bit vector only when emitting an LLVM constant.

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
written path and alias; the module loader owns their resolved destinations.
Primitive identity comes from the core environment, not a flag on a parsed
type declaration or a match against its name.

HIR owns the semantic type system; it is distinct from AST type expressions,
not an additional representation between checking and HIR. The checker starts
the HIR type table before constructing expression and statement HIR. Checked
annotations, generic arguments, and child types refer to its records by
`TypeId`. Temporary records used to construct or query a type have the same
HIR type structure; they do not form another type language or recursive tree.

Nominal types, effects, and generic parameters have explicit identities;
a generic parameter shadows
an equally named nominal type without acquiring its fields or methods.
Substitution uses parameter identity, including through pointer and aggregate
types. Source spelling is diagnostic metadata, not a fallback identity in HIR
or MIR. Semantic-only types such as `Never` belong to this semantic
table and are not parser type-expression variants. The table owns interning,
substitution, alias equivalence, and generic member instantiation. These rules
must not be reimplemented by individual lowering paths or the backend.

The checker and HIR builder may use compilation-local tables keyed by AST nodes
while those nodes are alive. HIR construction takes over the checker's type
table and preserves its IDs. MIR carries the same type records and IDs forward;
it does not translate them into another semantic type structure. A copied IR
owns its copied table, and newly instantiated types extend that table without
renumbering existing types. The solver's inference variables remain private to
constraint solving and must resolve to HIR types before verified HIR is built.
HIR and MIR retain no pointers into checking tables or the source AST.
They remain usable after source syntax and checking state are destroyed.
Failed semantic checking returns diagnostics without constructing a purportedly
checked HIR from incomplete annotations.

## Desugaring Boundary

A syntactic normalization depends only on the parsed local form. The parser may
apply it without knowing whether a name denotes a type or a value, what type
an expression has, or which declaration a selector resolves to. For example,
the first interface parameter `self` may be represented as an explicitly typed
parameter using the syntactic type keyword `Self`; `*self` may similarly use
`*Self`. This does not bind `Self` to an implementing type.

A semantic expansion depends on a resolved name, type, constraint, value
category, or other contextual fact. It happens after those facts are checked
and is recorded in HIR. For example, `value.method(args)` requires method
selection and may require an `AddressOf` operation for its first argument.
The parser cannot make that decision from the selector's spelling.

AST nodes need not preserve every surface distinction once a purely syntactic
normalization is complete. They must preserve distinctions needed for later
semantic decisions or useful source diagnostics. Semantic facts belong to the
name-resolution and type-checking results, not to mutable AST annotations.
After HIR verification, MIR and backend stages consume explicit operations and
resolved identities; they do not infer meaning from source syntax.

### Source Mapping

Each parsed construct has a source file identity and span. A synthetically
normalized node uses the span of the construct that caused its creation;
unchanged operands retain their own spans. For example, an inserted `Self`
type points to the written `self` parameter, and an implicit address operation
points to the selector base. Compiler-generated entries without a source
expression identify their
generating declaration or test block explicitly.

Constraint records retain origin IDs that the checker maps to these spans;
the solver returns the origins involved in a conflict without interpreting
source syntax. HIR and MIR preserve primary and related origins through
expansion, cloning, and instantiation. Source origins are diagnostic metadata,
not a substitute for resolved declaration, scope, or propagation-boundary IDs.
Exact source reproduction and formatting may require tokens and trivia outside
the semantic IR.

### Optional effect diagnostics

Generated test failure handlers carry an explicit role flag and test identity.
Backend reporting uses that resolved role; it never infers it from a function's
spelling.

In test mode, the driver resolves Call and Perform spans to relative file paths,
lines, and columns before instantiation. LLVM emits immutable location records.
Every non-external internal function in a test build receives one hidden origin
pointer, except a generated test entry, which starts a fresh origin for its own
calls. Calls pass a constant for their source expression; nested calls and
handlers forward the current pointer. The test-only invocation record appends
that pointer after its ordinary six fields, and continuation frames retain the
suspended origin. Ordinary builds have neither the hidden parameter nor the
extra invocation/frame field.

The hidden pointer refers directly to immutable source-location data. Nested
calls and effect forwarding preserve the original caller location. Ordinary
builds omit this metadata entirely.

An already active suspension propagated out of a handler must retain its target
and result. The adapter must not store a normal result on that path, and the
performing frame must propagate it before recording its own handler completion.
Otherwise forwarding to an outer abandoning handler can overwrite that outer
result and incorrectly continue the test.

## Compilation Pipeline

The Entry Module and its transitive imports form the program's module graph.
Each module is a compilation unit.
Declarations within each module may refer to one another regardless of source
order. Module loading and visibility are defined in [Modules](modules.md).
Test blocks are included only by `ryo test`, as defined in
[Testing](testing.md).

In test mode, each selected test entry is lowered with an enclosing handler
for `std/testing.Failure`. This is an ordinary effect boundary represented by
the same `Handle`, `Perform`, and handler-completion machinery used elsewhere;
the compiler does not add a separate assertion-failure operation.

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
obligations. HIR records those checked identities without creating concrete
function bodies. Generic function and method bodies become reusable MIR
templates. Effect and pointer analyses store summaries on those templates.
Monomorphization starts from the selected program or test entries and follows
calls, function-value references, and handler bindings. Instances are keyed by
the template identity and ordered canonical generic arguments, including
effect-set arguments. Context-dependent handler templates additionally retain
their checked operation and enclosing result-type context. LLVM receives only
verified concrete MIR instances and generated helpers.

Type checking checks language legality under declared parameters and
constraints. The subsequent validation gates have these inputs and duties:

| Gate | Input and required result |
| --- | --- |
| `verify_hir` | Checked semantic operations, signatures, locations, scopes, and normalized control flow; no inference variables or source-based fallback. |
| `verify_generic_mir` | Symbolic MIR CFGs; verify operand types, substitutions, SSA availability, storage use, and control-flow structure before analysis. |
| `verify_generic_analysis_summaries` | The same CFGs with analysis facts; verify effect bounds, resume usage, summary assumptions and references, and pointer-proof status. |
| `verify_concrete_mir` | Substituted MIR plus generated continuation and ABI helpers; verify concrete operations, discharged assumptions, layouts, lifetimes, and every call ABI. |
| LLVM verification | LLVM structure after lowering and after optimization; does not replace any preceding gate. |

Non-generic bodies pass the template gates with empty generic arguments.
External declarations have signatures and conservative summaries but no Ryo
body to verify. A known inconsistency cannot be deferred to LLVM. An error
prevents output generation for the command.

The compiler always checks types, interface constraints, effect bounds,
pointer operations, and control flow. `-check-unsafe` adds pointer proofs and
local initialization checks defined in
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md)
without weakening other checks. Optimization preserves the source-language
value, effect, panic, and evaluation-order semantics.

## HIR

### Purpose

HIR is the compiler representation produced after type checking. It records
verified types, declarations, and operations. HIR lowering expands forms that
depend on resolved names, types, or other semantic facts. Purely syntactic
normalization may already have happened in the parser; phase ownership is
defined above.

HIR is not a second copy of the AST. The AST represents parsed grammar,
possibly with purely syntactic forms normalized. HIR represents the meaning
accepted by the type checker. After HIR construction, later phases do not
inspect AST nodes, source names, or source syntax to determine type,
declaration, call target, conversion, or intrinsic operation.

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
declared type and integer or Boolean constant parameters and constraints, including its
signatures, type uses, operations, and interface obligations. A definition
cannot rely on a
particular future instantiation to become valid. Concrete function bodies are
not emitted at this stage.

### Representation Boundary

`--emit-hir` writes a source-oriented HIR dump containing typed operations,
declarations, value categories, and resolved semantic relationships. A dump
does not change compilation semantics.

The HIR translation boundary is:

```text
source
  -> lexer
  -> AST
  -> name resolution
  -> type checking (using the type solver for expression constraints)
  -> HIR construction
  -> verified HIR
  -> subsequent compiler stage
```

The type solver receives canonical type terms, equations, operation
requirements, and opaque origin IDs; it does not inspect AST or HIR. The type
checker consumes name-resolution results and AST, builds these terms, and
separates solving inference variables from checking requirements. Unification
binds only inference variables. A relation involving rigid generic parameters
is retained as a typed constraint with its originating source span. Integer
requirements can default an otherwise unconstrained inference variable;
pointer and equality-comparability requirements cannot be defaulted. An
unresolved required inference variable is reported before verified HIR is
produced. Defaulting and inference failure follow
[Type Inference](semantic.md#type-inference).

The type checker revisits constraints when expression information grows, such
as when field or method lookup reveals additional types. It then records
remaining generic constraints on their owning HIR function. HIR verification
checks that each constraint has valid type references, the required operands,
and a dependency on one of that function's generic parameters. HIR-to-MIR
lowering copies these records and their source spans; later phases do not
reconstruct constraints by parsing operator spellings.

Generic function bodies are analyzed before non-generic callers. The checker
repeatedly analyzes generic function bodies until the set of recorded
constraints reaches a fixed point.

Constraints discovered in a generic callee's body are propagated to its
callers, regardless of source declaration order. Only new, deduplicated
constraints are added during each iteration. Unresolved constraints remain
unresolved and are never treated as satisfied. Integer literal defaulting for
an expression occurs after this local propagation and constraint solving, as
specified in [Type Inference](semantic.md#type-inference).

Declared generic parameters remain symbolic and have identities determined by
their owner and parameter index. They are not unsolved inference variables.
The HIR builder reads AST and checked annotations, without copying AST node
kinds or child containers. Its semantic fields record operations, operands,
declarations, canonical types, and resolved substitutions.

The type checker binds `Self` to the method owner in method signatures and
bodies. It passes the checked types to HIR construction; HIR type interning
does not infer a binding from the function currently being lowered. Structure
literal checking likewise identifies each initialized field declaration. HIR
construction uses those identities directly, including for generic instances
and structures with no fields.

HIR construction consumes AST and produces a representation independent of AST node kinds and containers. HIR records source spans for diagnostics but retains no AST node, AST pointer, or AST-specific child structure.

### HIR Contents

#### Program

`HIRProgram` contains:

- canonical `TypeId` records;
- type declarations, fields, variants, aliases, and new types;
- resolved declarations and their visibility;
- resolved function signatures and method ownership for lookup and interface checks;
- function bodies, external symbol declarations, and selected test entries;
- effect and operation identities, handler declarations and checked handler
  specializations, interface method requirements, and satisfaction records;
- lexical scopes, temporary lifetimes, and function/test propagation boundaries;
- source spans for diagnostics;

Every declaration referenced by a HIR node has one declaration record. Every type referenced by a HIR node has one canonical type record.

`TypeId` identifies one canonical type. Equal structural types share an
identity; nominal declarations remain distinct. An alias resolves to its
target's identity. Each parameterized structure, enum, or interface constraint
has an identity determined by its declaration and ordered canonical arguments.
Creating a substituted type identity does not copy a generic function body.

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

HIR uses canonical type identities. A type record contains its kind, name, type arguments, underlying type when applicable, fields or variants, and source declaration.

HIR preserves the language type forms:

- primitive and nominal named types;
- pointer types `*T`;
- slice types `[]T`;
- fixed-size array types `[N]T`, with a normalized or symbolic integer length;
- function types with parameter types, variadic status, result, and effect bound;
- the unit type `()`;
- the Never type;
- declared symbolic type parameters;
- structure and enum instances whose arguments are canonical generic
  arguments, possibly symbolic.

HIR does not infer a type again. Every expression, parameter, local, field, variant payload, function result, and operation result stores a canonical `TypeId`.

Each parameterized named type, interface constraint, or effect has a distinct
canonical identity for each ordered generic-argument sequence, including
sequences that contain declared symbolic parameters or constant expressions.
A parameterized alias substitutes into its target and resolves to that
target's identity. Interface constraints and effect instances are compile-time
records, not value types. Effect instances are nominal: their declaration
identities remain distinct even when operation signatures coincide.

Generic parameters have a checked kind. Their argument representation is:

```text
GenericArgument = Type(TypeId) | Constant(ConstValue) | Effects(EffectSetId)
```

`ConstValue` is a typed Boolean or integer value. A concrete value is
normalized; a symbolic value is a well-kinded constant expression over
declared constant parameters. Integer expressions retain their integer type
and Boolean expressions retain `bool`. Constant values are not TypeIds.
Constant-expression evaluation is performed by semantic analysis using checked
parameter kinds and retained source spans; MIR and LLVM do not reinterpret
source spelling. A fixed-size array type identity includes its element TypeId
and normalized or symbolic integer length. Substitution and type equivalence
compare normalized lengths as well as element types.

Generic inference matches the checked signature structurally. A direct
constant parameter in a generic argument or array-length position can be
bound to the corresponding concrete value. Repeated occurrences must agree.
The checker does not solve equations backward through arithmetic expressions;
it records dependent equality and validates it after substitution. It also
does not inspect a function body or runtime argument values to infer a
constant. Type inference variables and integer or Boolean value variables remain
separate throughout constraint generation, solving, and validation.

An effect set is canonicalized by resolved effect identities and canonical
arguments: duplicates are removed and order does not change its identity.
Symbolic sets also record declared effect-set parameters. Substitution
normalizes unions again. The empty set has a canonical identity. Effect-set
parameters and arguments are never encoded as value TypeIds. Every generic
reference records the complete ordered argument list, even when no parameter
or result type mentions one of the arguments.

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

The checker determines source categories; HIR normalization preserves them and
assigns categories to inserted semantic operations. `Location(path)` identifies
a location; `Read(location, type)` copies its stored value and has category
`Value` on normal completion. Taking an address does not perform this read.
An operation whose evaluation cannot complete normally has category `Never`.

Initialization, assignment, parameter passing, payload binding, and return
copy values according to [Values and storage](semantic.md#values-and-storage).
A Location in a value position receives an explicit `Read`. Copying is the
sole value-transfer rule and requires no per-operation mode field.
Direct LLVM arguments, `byval`, and `sret` are later ABI choices, not value
categories or additional source transfer semantics.

#### Expressions

HIR expressions are semantic operations. The expression set is:

```text
Literal(value, type)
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
           | Requirement(requirement_id, implementing_type,
                         generic_arguments, satisfaction_id)
           | Indirect(function_value, function_type)
```

`Direct` refers to an ordinary function, method, or external declaration.
`Requirement` names a resolved interface method requirement and its checked
satisfaction obligation. It is used when the implementation depends on a
declared type parameter. Instantiation substitutes the recorded obligation
and materializes its implementing method; it does not look up source spelling.
`Indirect` evaluates a typed function value once before the arguments and
uses that value's checked signature and exposed effect bound. No target
retains an AST callee. `FunctionValue` takes a Direct or Requirement target,
with all generic arguments supplied; it captures no receiver or handler.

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
A Never operand terminates that evaluation path before invocation and needs
no fabricated argument value. Variadic source arguments become one
`PackArguments` operand of type `[]T` for the final parameter; the signature
retains the source variadic flag for interface and function-type matching.
The pack's elements are evaluated and copied in order. Its backing temporary
lasts through the complete call, including synchronous effect suspension.

Method calls use the same target and argument representation as ordinary
function calls. Method ownership is a declaration fact used for lookup and
interface checks, not a distinct call target. Implicit address-taking occurs
only for the value-form selector call and is explicit as an `AddressOf`
argument before verification.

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

The checker supplies `T`, applying the default integer type `i32` when no
context selects another type under [Integer Constants](integer-constants.md).
HIR construction inserts a Read if the initializer is a location.
The parser does not infer `T`.

For `var x T`, HIR records a local with its resolved type and no initializer.
For `var x [_]T = initializer`, type checking resolves the array type from the
initializer and HIR stores that type without the inference marker. Initialization
state analysis follows [Undefined Behavior and Optimization](undefined-behavior-and-optimization.md);
array type and length inference rules are in [Fixed-Size Arrays](fixed-arrays.md).

#### Method Call Normalization

The source form:

```text
Type.method(arguments)
receiver.method(arguments)
```

resolve to the same method declaration. The type-qualified form uses precisely
its written arguments; it has no implicit address-taking or dereference. The
instance-call form supplies the base as its first argument:

```text
Call(
    target=Direct(method_id, owner_arguments),
    arguments=[receiver, ...]
)
```

The base expression is evaluated once before remaining arguments. Only in the
instance-call form, if the first parameter is `*T` and the base is an
addressable `T`, HIR places `AddressOf(base)` in the first argument position.
Otherwise it places the base there without adjustment. In particular, a
pointer base is not implicitly dereferenced for a value parameter. A bare
structure literal does not become an addressable base through method-call
normalization; `(&T{}).method()` contains an explicit address-of operation.
The checker establishes argument compatibility before HIR construction; HIR
verification confirms that normalization preserves the checked signature.
Method calls contain no separate receiver operand or receiver mode.
The type-qualified form obtains generic method arguments from the owner type;
the instance form obtains them from the base type. Both record the substituted
argument and result types and complete generic arguments on the same resolved
function call. A call through a symbolic interface constraint instead records
a Requirement target with the same explicit argument rules.

#### Enum Pattern Normalization

The parser records an enum pattern as `(enum_type, variant, binding|discard?)`.
Semantic analysis validates it and resolves its payload type. HIR represents
pattern statements as `Switch` cases with resolved variant and binding or
discard information. `switch` is exhaustive; `if case` has a success case and
failure cases for its optional `else` body.

Tag dispatch reads the scrutinee without consuming it. A successful payload
binding creates a value copy of the payload. `discard` ignores the selected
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
For `&T{...}`, HIR initializes a temporary `T` location and applies
`AddressOf` to that location. The temporary is live through the innermost
enclosing lexical block, including later statements in that block. If that
block is a loop body, its lifetime ends with the current iteration. No
implicit heap allocation is introduced. A zero-sized literal has a logical
temporary object even when its representation requires no object bytes.
For `&[N]T{...}`, HIR similarly initializes an array temporary location and
applies `AddressOf`; the array literal's elements are evaluated once in source
order. A subsequent checked conversion from `*[N]T` to `[]T` constructs a
slice view over that temporary without loading or copying the array.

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

`[]T(pointer, length)` becomes ConstructSlice with two value operands of types
`*T` and `usize`, evaluated in that order. A checked implicit conversion from
`*[N]T` to `[]T` is also made explicit in HIR as construction of a slice view
with the array base address and length `N`; it does not load or copy the array.
The resulting slice retains its pointer, length, and storage obligations;
construction performs no allocation or initialization. Slice `.ptr` and
`.len` resolve to canonical field records.
Fixed-array `.len` is resolved from the checked array TypeId and produces its
normalized or symbolic length as `usize`; it is not a field projection and
does not load the array storage. In an ordinary expression context its base
expression is evaluated once, while a location base is formed without reading
its value. In a constant-expression context the base is typechecked but not
evaluated or emitted. Slice `.len` remains a runtime descriptor-field read.
Indexing uses the LocationPath index projection below, including its bounds
check and zero-sized-element rules.

Variadic packing is a checked call normalization described in
[Variadic Parameters](pointers-and-slices.md#variadic-parameters). PackArguments
initializes temporary elements from the supplied values and returns a slice
over them. An empty pack needs no backing storage; a zero-sized element pack
retains its logical length without dereferenceable element storage. Packing
does not invoke Alloc.

`sizeof(T)` and `alignof(T)` become TypeSize and TypeAlignment whose operand is
the checked TypeId, not a runtime expression. Their result is `usize`.
Generic queries remain symbolic until target layout is available during
concrete preparation. Fixed-array `.len` becomes a typed `usize` constant from
the checked array type's normalized or symbolic length; it is not a field
projection or runtime memory operation. In a constant-expression context its
base is typechecked but not emitted. In an ordinary expression context the
base's effects are preserved without loading array storage for the length
query. `ptr_cast` becomes a checked pointer Convert that preserves address and
provenance and establishes no pointee-validity proof.

Allocation calls remain ordinary calls to library functions and Perform
operations for the resolved Alloc effect. Native allocation and release appear
as calls to resolved external declarations in the selected implementation.

#### Location Structure

`Location` is the value category defined in [Value Categories](#value-categories). Every expression with category `Location` carries a `LocationPath`. The path identifies storage and is not itself the stored value. Its structure is a root followed by a projection chain:

```text
LocationPath {
    root: LocationRoot
    projections: Projection*
    root_type: TypeId
    result_type: TypeId
}

LocationRoot = local(declaration)
             | parameter(declaration)
             | temporary(initializer, lifetime)
             | indirect(pointer_value)

Projection = field(field_declaration)
           | enum_payload(variant_declaration)
           | index(index_value)
```

Field selection over a Location appends a `field` projection and produces an expression with category `Location`. Dereferencing a pointer creates an `indirect` root; subsequent field selection appends projections to that root. A field selection on a temporary value, including a call result, uses a `temporary` root. The value is evaluated once before its field is accessed. `root_type` is the type identified by the root, and `result_type` is the type obtained after applying the complete projection chain.

An explicitly address-taken structure literal uses a `temporary(initializer, lifetime)`
root. Materializing this root does not change the value category of a bare
structure literal or make it eligible for method-call auto-addressing.

`Read` and `AddressOf` take a Location expression; Assign has the same
destination requirement. A Read produces a value, never another Location.
All root initializers, pointer values, and indices are semantic operands, not
AST selectors. Selecting a field through multiple pointer levels inserts the
necessary intermediate pointer reads and indirect roots in HIR, so MIR does
not decide how many implicit dereferences source spelling requires.

An index projection accepts a slice and a checked integer index and identifies
an element location. It retains the bounds obligation and the slice's
provenance separately from an ordinary indirect root. It does not assume an
element object exists when the element type is zero-sized. Field selection on
such a logical zero-sized element preserves this storage-free access behavior.
An enum_payload projection carries a resolved variant and is usable only on a
path where the corresponding active variant has been established.

Materializing a value for reading a field or printing does not grant source
addressability. Explicit `&T{...}` temporaries have the enclosing lexical
block's lifetime; ordinary value temporaries last through their consuming
evaluation, and variadic packs through their call. Synthetic Sequence and
MatchEnum nodes do not introduce new source lifetime boundaries.

The type checker validates each projection against the preceding type. `verify_hir` validates that the root declaration or initializer exists, that each projection is valid for its input type, and that `root_type` and `result_type` match the types at the beginning and end of the path.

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
Never cases contribute no result. These are structured semantic expressions,
not nested AST statement containers.

#### Effects and Handlers

Perform records a nominal effect instance, its operation declaration, complete
effect and operation generic arguments, checked value arguments, and result
type. The checker resolves operation identity before HIR. A call through a
function value uses its declared effect bound, independently of whether the
implementation is known.

Handle records handler entry expressions in evaluation order, the body,
handler-scope identity, and checked bindings from effect instances to entries
and handler operation specializations. Entries are evaluated once under the
outer environment and become active together. No body operation may execute
before all entries are ready. If the provider comes from a caller, HIR records
an effect-context requirement instead of inventing a local binding.

A handler specialization identifies the handler declaration, receiver type,
selected effect and operation arguments, operation result type, and enclosing
Handle result type R. Type checking establishes its body in that context,
symbolically where these types contain declared parameters. A use that needs
another R is a distinct checked specialization. Unselected handler syntax does
not stand for a universally checked function body. These specializations have
stable identities; later stages consume their checked bodies and never
re-read the handler AST to choose semantics.

Type checking solves R from the expected Handle type, the body's normal
result, and the selected handlers' normal results. A Never body contributes
no normal result constraint and does not make the Handle itself Never when a
handler can complete it. Handler returns retain their checked handler
boundary; the invocation supplies the dynamic handling boundary. Repeated or
recursive invocations of one specialization must remain distinguishable even
when they share the same handling delimiter.

Resume refers to the current handler invocation's continuation identity. Its
operand has the operation result type (unit for `resume()`); its normally
produced value has type R. It is not a storable function value. HIR verifies
the identity and types; CFG analysis proves its usage count and non-escape.
Bindings preserve self-handler masking, sibling availability, and the suspended
handler environment required by the effect semantics.

A handler Return or implicit normal completion supplies R after zero or one
resumption. Ordinary Perform signatures remain resumable, including
unit-result error operations. Abandonment inferred for a selected
specialization is an analysis fact for preparation, not a change to the
operation's checked type.

#### Print

`Print` records the operand's resolved type. An rvalue is materialized in a
temporary that remains live through printing.
Its result type is fixed by [Print](print.md).

#### Panic

`panic()` becomes the HIR `Panic` operation with result type Never. It has no arguments and no normal result.

### Statements

HIR statements contain semantic operands and structured bodies, without AST statement kinds or source expression containers:

```text
Local(name, declaration, initializer)
Assign(destination_location, value)
Expression(value)
If(condition, then_body, else_body)
While(condition, body)
Switch(value, cases)
Break(loop_id)
Continue(loop_id)
Return(boundary_id, value)
```

Each local statement stores its resolved declaration and canonical type. Each assignment stores a verified Location-category destination with its `LocationPath` and a value whose type is already checked against the destination type. Each switch case stores the resolved variant declaration and optional payload binding or discard information.

Statement bodies remain structured in HIR and have lexical scope identities.
Return identifies the ordinary function or handler body it exits. Resume
produces an expression result in the handler; normal handler completion permits
zero or one resumption on that path. A handler Return with no prior resumption
abandons that invocation's suspended computation and supplies its boundary's R;
it does not return a value from the function that performed the operation. A
test assertion failure is represented by the `Perform` of
`std/testing.Failure.fail()` and the generated test handler's non-resuming
completion; it does not require a distinct statement kind.
Unit returns carry a unit value. Initialization is tracked for each local and
addressable aggregate subobject. A read must be statically proven initialized
or guarded by a runtime check in `-check-unsafe` mode. Control-flow joins retain
only facts true on every reachable incoming path; uncertain reads may require
runtime checks. This does not require a runtime flag for every local.

### HIR Verification

`verify_hir(HIRProgram)` validates the HIR contract before it is consumed by subsequent compiler stages.

It verifies:

- every referenced type, declaration, template, requirement, operation,
  satisfaction record, scope, and boundary exists;
- every expression has a canonical result type;
- every operation has the required operand count and operand form;
- every expression with category `Location` carries a valid `LocationPath`;
- every `Read` and `AddressOf` operand, and every `Assign` destination, has category `Location`;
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
- slice construction, indices, packs, and layout queries have the required
  operand types and retain bounds, lifetime, and symbolic layout obligations;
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
  site; each selected handler body is checked in its recorded operation/result
  context, and no unresolved inference variables remain;
- synthetic scopes and origins preserve source lifetime and diagnostic
  boundaries instead of changing them during normalization;

Verification failure prevents subsequent compilation.

### HIR API

The compiler exposes these internal interfaces:

```text
HIRResult analyze_to_hir(const SourceFiles&);
VerificationResult verify_hir(HIRProgram);
```

`HIRResult` contains either a complete `HIRProgram` or translation and type-checking diagnostics. The caller passes a successful result's program to `verify_hir`. `VerificationResult` contains either `VerifiedHIR` or HIR contract diagnostics. `VerifiedHIR` owns the verified program, has no public constructor, and can be created only by `verify_hir`. Neither interface exposes backend objects.

The verifier runs in every build configuration. It is a required compiler phase and cannot be disabled by a command-line option or build mode.

## MIR

Ryo MIR is the typed control-flow representation between verified HIR and LLVM.
It records evaluation order, storage, copies, control-flow edges, and analysis
facts. It contains no nested expression tree, source name resolution, or type
inference. A template may use declared symbolic parameters; a concrete instance
contains their substitutions. Both use the same operation contracts.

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
value and no incoming normal edge. This does not depend on LLVM phi nodes;
LLVM may subsequently promote those Slots to SSA.

A Slot is a storage path, not a renamed HIR LocationPath:

```text
Slot {
    id: SlotId
    root: local(declaration) | parameter(declaration) | return_slot
        | temporary(storage_id) | indirect(pointer_value)
        | slice_element(slice_value, index_value)
    projections: (field(field_id) | enum_payload(variant_id))*
    root_type: TypeId
    type: TypeId
    scope: ScopeId
}
```

HIR root and index expressions are evaluated to SSA operands before creating
the Slot path. Each pointer dereference creates an indirect root; MIR does not
also encode the same access as a dereference projection. A slice_element root
retains both the evaluated slice and index, its bounds obligation, and its
zero-sized-element semantics. Accessing a pointer or another slice stored in
one path requires an explicit read before forming the next path. Field and
variant projections are checked against the preceding type.

Each lexical scope has an identity and parent. Owned storage records its
lifetime start and all exit points, including loop, return, and effect
abandonment edges. The Slot's scope records where its path is available; it
does not extend the lifetime of storage reached through an indirect or
slice_element root.
Pointer facts record those storage dependencies separately. Scope depth alone
cannot identify a lifetime or distinguish sibling scopes.

Each evaluation of `&T{...}` initializes a fresh logical temporary whose
lifetime is the enclosing source block, even when evaluation occurs repeatedly
in a loop condition outside the body block. Storage may be reused only when
previous objects are no longer live or reuse is unobservable. A loop-body
scope ends on each iteration. Zero-sized object temporaries need no bytes but
have live-object identity and a non-null aligned address; zero-sized slice
elements instead retain their specified non-object address behavior.

MIR instructions cover constants, function values, reads, initialization,
assignment, addresses, structure/enum/slice construction, variadic storage,
layout queries, conversions, scalar operators, calls, Perform, handler-region
entry/exit, Resume, and Print. Each instruction carries typed operand IDs,
result IDs, semantic operation identity, and source origins. Only explicit
initialization and assignment instructions carry storage destinations; reading
an enum payload and initializing its pattern binding are separate operations.
Calls retain their checked signature, complete generic
arguments, and direct, requirement, or indirect target. Runtime external calls
are distinguished by their resolved declaration and calling convention.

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

### HIR-to-MIR Lowering

Lowering produces one template for each checked ordinary body and handler
specialization. A non-generic body is a template with no generic arguments.
External declarations retain signatures but have no CFG. Lowering preserves
resolved declarations, substitutions, semantic copy rules, effect environments,
lexical scopes, propagation boundaries, and source origins. It does not
repeat method selection, intrinsic recognition, or source type checking.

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
   normal exit. Do not fabricate a body result to keep this exit reachable.
9. Preserve source origins and source lifetime boundaries on all generated
   instructions, scopes, and edges.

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

The compiler first verifies each template's structure, then analyzes the
program's template dependency graph. Effect and pointer summaries are computed
to a conservative fixed point over recursive components; resume-count analysis
also iterates over loops. Summaries are cached per checked template context,
not recomputed from scratch for each concrete instantiation. Iteration may use
sound widening to terminate. An unknown result remains unknown rather than
becoming a positive proof.

Instance collection proceeds as follows:

1. Start from the selected program entry or test entries and explicitly
   required compiler-generated support. Follow reachable direct calls,
   FunctionValue references, and selected handler specializations. An indirect
   call does not justify dropping the bodies referenced by function values.
2. Substitute the caller's already recorded generic arguments into the
   callee's recorded arguments. Normalize types, constants, and effect sets. Resolve a
   Requirement target using its recorded satisfaction relation and canonical
   substitutions. Do not infer arguments from a source signature or name.
3. Use `(TemplateId, ordered canonical GenericArguments)` as the instance key.
   The key includes normalized constant values as well as TypeIds and effect
   identities; values with different kinds or values never share an instance.
   Ordinary body templates are identified by FunctionId. A checked handler
   template additionally identifies its declaration, receiver, effect/operation
   context, and enclosing result type; symbolic parts are substituted in the
   key. Runtime receiver values are operands, not specialization keys.
4. Reserve the key before expanding the body. Substitute types, constants, and effect sets,
   method targets, and summary facts, remap local IDs, and enqueue newly
   referenced bodies. External declarations resolve to their recorded symbol
   and ABI signature without inventing a body.
5. Validate summary assumptions, resolve concrete type layouts and layout
   queries, prepare continuation frames and generated helpers, and classify
   all ordinary, indirect, handler, helper, and external call ABIs.
6. Verify the resulting concrete MIR and every generated helper before LLVM.

The cache is scoped to a target configuration and compiler invocation.
Persistent caches must additionally distinguish target, checking options,
compiler contract version, and dependencies that affect their facts. Generated
helpers have identities derived from the concrete instance, helper role, and
source operation/handler site, so incompatible frames or signatures cannot
share a helper accidentally.

Reserving a key handles recursion with the same key. It does not stop growing
sequences such as `grow[T]` calling `grow[*T]`. Collection enforces finite,
deterministic limits on active instantiation depth and total instances;
exceeding either produces a compilation diagnostic containing the applicable
limit and instantiation chain. These implementation resource limits do not
make an ill-typed generic definition valid. The source-level compilation rule
is described in [Constraint Validation](semantic.md#constraint-validation).

When a generic function instance is created, monomorphization substitutes its
ordered type and constant arguments into every recorded constraint as well as
into the function's signature and body. A constant parameter used as an
ordinary expression becomes a typed constant value in the concrete instance.
Symbolic integer expressions in array lengths and other type-level positions
are normalized after substitution. A constraint that still contains a type or
constant parameter remains conditional while the enclosing template is being
checked.
For a concrete instance, MIR verification checks equality after alias
normalization, integer and pointer requirements, and equality support. A
failed check is diagnosed at the retained source span. Verification does not
infer a replacement type, reinterpret source syntax, or discard a constraint;
only verified concrete instances proceed to LLVM lowering.

Generic analysis does not choose target layout or ABI. Concrete preparation
validates conditional facts and performs the representation-dependent work
that the symbolic phase explicitly deferred. It never repairs an invalid
source definition or repeats name resolution.

### Analysis Facts

Analysis facts are annotations on MIR and summaries, not additional IR layers.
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
This distinction does not relax structural, type, initialization, effect-bound,
or resume-count verification.

No control-flow edge inserts a source resource release. Ending a temporary
lifetime or restoring internal handler state is distinct from calling Alloc.free.

### Handler and Continuation Preparation

Generic CFG analysis verifies that no path resumes an invocation more than
once and that continuation identities do not escape. It tracks zero, one,
and more-than-one resume counts across joins and loops, including nested
invocations with independent identities. Both zero and one are valid at a
normal exit. A second resumption is invalid even on a path that later panics,
loops forever, or exits nonlocally; checking only normal exits is insufficient.
The right to resume is consumed on entry to Resume, before the suspended
computation runs. A non-normal Resume completion has no normal successor.
These results are part of the verified generic summary.

Summaries also record whether a checked handler can resume and whether it can
normally return without resuming. These facts are tied to the specialization
and its verified assumptions. An unknown provider permits either behavior.
The operation's declared result type and a callee's exposed effect bound do
not encode a promise that a continuation will be resumed. Summary recursion
or an unknown fact cannot justify assuming that an effectful call returns
normally or that its operation result has been initialized.

Concrete preparation identifies potentially suspending Perform operations and
calls using their exposed bounds, splits their continuations, and computes the
values, Slots, scope state, and handler environment live across each point.
It creates typed stack frames and callback bodies with explicit state dispatch.
The frames have the synchronous lifetime of the suspended invocation; nested
and recursive invocations have distinct frame instances. Capturing a Slot's
address must not move its live object or change its source lifetime.

If preparation proves the selected handler cannot resume, it may eliminate
that invocation's resume callback and state captured only for resumption.
Argument evaluation and storage needed by the handler, its result, or other
live invocations must remain. This optimization requires a proved provider
selection and summary; source names and operation names do not establish that
resumption is impossible. Mixed or unknown providers retain the machinery
required for possible resumption.

A known local provider becomes a direct call to a generated handler adapter.
An unknown provider is read from the hidden context using the resolved effect
identity and fixed dispatch layout; there is no source-name lookup or runtime
registry. Both paths use the same invocation and continuation contract. The
adapter supplies the operation arguments, receiver, continuation, and the
checked result context to the selected handler specialization.

While that handler runs, its own binding is masked and sibling/outer bindings
remain available as required by the recorded environment. Resume invokes the
saved continuation under the suspended environment and, on normal completion,
returns its R result to the handler. Non-tail resume preserves the handler's
remaining computation. Tail-resume elimination is an optimization, not a
semantic assumption.

Normal handler return after zero resumptions supplies R and abandons only
that invocation's captured computation. No operation result is initialized
on this path. Normal handler return after one resumption supplies the final
R after the continuation has completed. The completion representation must
distinguish a normal result delivered to a waiting Resume from a transfer
that bypasses it. A nested handler return can normally complete an earlier
resumption at the same delimiter, allowing that earlier handler's post-Resume
code to execute. A transfer to an outer delimiter can instead discard that
code. Routing uses dynamic invocation identities as well as checked source
boundaries; a single cancellation flag or a jump to the outermost Handle exit
cannot represent these cases.

Nonlocal Return, Break, and Continue exits preserve their lexical targets
across generated callback boundaries. Handler completion without resumption is
represented separately with its checked handling target and typed boundary
result; it does not fabricate a normal R for Resume.
It uses the same completion-routing infrastructure with its own checked
handling target and R payload, and is neither Panic nor a lexical return from
the performing function. Generated calls and callbacks propagate completion
information before loading normal results. Only a normal Resume completion
initializes its R result; only an actual resumption initializes the suspended
operation's result. Unit and zero-sized payloads still require the correct
control-flow classification. Abandoned expression paths do not execute their
remaining operations.
Panic and runtime-fatal abort terminate the process directly. Internal context
restoration and frame lifetime handling do not call user cleanup operations.

The preparation pass establishes the handler result in surviving storage
before ending abandoned frame lifetimes. Suspended objects referenced by
operation arguments remain live through their uses in the handler, even if
its continuation will never resume. Retaining a frame temporarily does not
extend the source lifetime of an object after its scope has been exited.
Pointer and slice payloads retain their referent obligations; copying their
descriptors into a completion record does not discharge those obligations.
Context restoration and lifetime ends occur on each actual exit, including
forwarding through another handler. They cannot be modeled by appending
cleanup solely after Resume.

Known local completion may lower to an ordinary branch. Cross-call completion
may use a tag and typed payload with checks before normal continuation. These
are prepared control flow and ABI decisions, not a second exception runtime.
The cost target is equivalence to explicit control flow for the same behavior;
the generic contract does not promise elimination of frames, dispatch, or
normal-path completion checks. Compiler-managed stack state, synchronous
invocation lifetime, and non-escape remain required for both completion paths.

Final concrete MIR contains explicit frame/context storage, calls, dispatch,
completion routing, and ordinary terminators. No unresolved Perform, Handle,
or Resume operation reaches LLVM. Generated adapters and callbacks receive
the same type, SSA, lifetime, and ABI verification as source bodies.

### MIR Invariants and Verification

`verify_generic_mir` checks the following structural and symbolic invariants:

- every operand, Slot, declaration, scope, and target exists and has the required
  canonical type; generic arguments have the declared kinds;
- SSA definitions are unique and dominate uses; merge Slots are initialized on
  every incoming normal path before reading;
- block terminators are complete, edge endpoints agree, and no reachable
  instruction follows a terminator;
- a handler-only `HandleEnd` block is marked as an effect completion entry.
  It has no normal body operand and is entered only by matching dynamic
  abandonment routing. Reachability and SSA dominance treat it as an additional
  CFG root, while LLVM emits the matching runtime dispatch to that block;
- storage root identities are unique; by-value layout dependencies are acyclic;
- directly owned storage reads may be uninitialized in default mode, where
  reading one has undefined behavior; in `-check-unsafe` mode each read is
  supported by initialization facts or a runtime check; aliasing writes update
  or invalidate those facts; a fresh temporary is initialized before its
  dynamically created address is used; projections match their
  input types, and enum payload access is guarded by the active variant;
- indirect address sources and slice/index operands are available at each use;
  pointer and slice backing-lifetime obligations are retained through every
  operation that may access referenced storage, including after control-flow
  joins; pointer obligations are recorded even if a location is only addressed;
- scope/lifetime boundaries, loop targets, and return/test boundaries agree;
- calls preserve checked target kinds, signatures, substitutions, and effect
  bounds; handler and continuation operations use their checked identities.

`verify_generic_analysis_summaries` checks effect-bound acceptance, resume
usage, assumptions, dependency substitution, proof statuses, and references
from facts back to the verified CFG. Known invalid source operations cannot be
hidden behind an unknown summary.

`verify_concrete_mir` repeats structural checks after substitution and generated
control-flow expansion. All required method implementations, type properties,
layouts, frame fields, external symbols, and ABI signatures must be concrete.
It checks conditional summary facts before use, required pointer proofs for
the selected mode, handler masking/restoration, frame liveness, generated
completion routing, and agreement between every call site and entry signature.
For every suspension site retained after continuation preparation, continuation
metadata has matching effects and valid resume edges subject to the
at-most-once proof, or records the verified reason that no resume edge is
needed. Every normal handler result has a destination even if the handled
body has no normal successor. The
verifier checks that abandonment edges skip suspended source operations,
that a waiting Resume continues only on its own normal completion, and that
all completion payloads are initialized with the target's required type.
The operation result is produced only by resumption and cannot be captured
as an input live value at its own suspension point or loaded on abandonment.
Frame lifetime ends cannot precede handler argument uses or transfer of the
result into surviving storage. Eliminated continuation state requires the
recorded non-resumption proof and must have no remaining uses.
A symbolic query or unresolved requirement cannot reach LLVM. Any verifier
failure prevents output generation.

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
the compiler writes the failing MIR representation and names the actual gate
or preparation step, including a failed/unverified status. Such a diagnostic
dump is not evidence that the `verified` snapshot was successfully reached and
need not coincide with one of the two user-selected snapshots.

## LLVM IR

LLVM lowering consumes only concrete MIR instances and generated helpers that
have passed generic analysis, substitution, continuation preparation, target
layout, ABI preparation, and final MIR verification. Generic
MIR templates never reach LLVM. LLVM lowering preserves MIR control flow and
source-language semantics; it does not perform monomorphization, infer types,
resolve names, or repeat semantic analysis. MIR structure and verification are defined in the MIR section.

Instruction shape and operand types are checked by the MIR verifier in every
build mode, rather than by debug-only assertions in LLVM lowering. In particular,
slice construction requires a slice result, a pointer to its element type, and
a `usize` length, with aliases resolved by the shared type table. Lowering
consumes these verified operands directly; it must not silently repair malformed
MIR by substituting `undef`, dropping arguments, or guessing operand types.
Runtime checks required by source semantics, such as bounds and division checks,
remain part of the generated code.

### Target and Type Mapping

One target configuration is selected for a compiler invocation. The default is the host target. `--target=<triple>` selects an explicit target. Supported architectures are `aarch64` (arm64) and `x86_64` (x86-64), each for macOS, Windows, and Linux triples. Other architecture or operating-system combinations are rejected. LLVM `DataLayout` is obtained from the selected target machine and defines pointer widths, alignments, and aggregate layout. Fixed-width integer primitives use the signedness and width specified by their definitions. `bool` has two logical values. The target layout, LLVM representation, and literal storage rules for `string` are defined in [String and Byte Storage](string-and-byte-storage.md). `[]T` is a language-level slice type; its semantic model and source operations are defined in [Pointers and Slices](pointers-and-slices.md), while its backend representation is selected by the implementation. `std/vec.Vec[T]` is an ordinary library structure containing a pointer, length, and capacity. The zero-tuple has no runtime payload.

Pointer values use target pointers. Function values use a callable code address
and the prepared Ryo signature; they do not capture a receiver, lexical values,
or a handler environment. Any adapter needed for a checked effect-bound
conversion or an external declaration is prepared and verified before LLVM.
`[]T` uses the backend-selected
representation described in [Pointers and Slices](pointers-and-slices.md); it is not required to have a
fixed LLVM layout.

Nonzero-sized objects have stable addresses while live. Zero-sized objects do
not require storage allocation; their nonzero, correctly aligned address may
be shared with other zero-sized objects. The compiler computes structure field
offsets and alignments from LLVM storage types.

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

Aggregate classification considers size, alignment, and target rules. For the
supported integer/pointer aggregates, AArch64 permits direct aggregates up to
16 bytes with alignment up to 16; x86-64 System V additionally requires natural
field alignment. x86-64 Windows permits direct aggregates of 1, 2, 4, or 8 bytes
with alignment up to 8. Other aggregates use caller-provided copy storage and
indirect results use `sret`. Zero-sized results have no runtime payload.
The exact LLVM argument types and attributes are part of the prepared ABI
record and agree at definitions, direct calls, and indirect calls.

An enum parameter or result is classified using its target size, target LLVM
ABI, and `EnumLayout`. The compiler computes the classification once for each
instantiated enum and target and uses it consistently at function definitions
and call sites.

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

### External Calls

An external declaration records an unmangled link symbol derived from its
declared function name and a native target calling convention. It has no Ryo
body or generic parameter list. Its parameter and result types are concrete;
it is never cloned by generic specialization. Prepared external calls pass
their explicit arguments, any target-required aggregate/result storage, and
no implicit Ryo effect or continuation context.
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

### MIR Lowering

A MIR block may expand into several LLVM blocks for checked arithmetic,
formatting, or other explicitly specified primitive operations. Lowering records
the entry and normal exits of each expansion; MIR successor edges connect to
those exits, and failure paths have no normal successor. It preserves the
already prepared continuation and nonlocal-exit routing. Source panic uses no
exception-unwinding or recovery edge.

Address-free MIR values map to LLVM SSA values. Owned Slots map to stack
storage, including prepared continuation frames; indirect Slots address the
storage identified by their pointer operands. Field and payload projections
use verified layout. An entry-block alloca is valid only when its reuse
preserves every logical object's lifetime and observable address. Repeated
evaluations with overlapping temporary lifetimes require distinct storage.
LLVM `mem2reg` and later optimization may promote eligible storage.

Value transfer lowers to the representation copy required by the type. Enum
construction, tag tests, and access use the same `EnumLayout` mapping.
String equality remains a typed MIR equality operation; LLVM lowering expands
it into length and byte comparisons according to
[String and Byte Storage](string-and-byte-storage.md).

LLVM attributes are emitted only from verified MIR facts. Pointer
parameters receive no validity, alignment, dereferenceability, or alias
attributes without a source-level proof. Pointer equality lowers to an address
comparison and does not establish that either pointer can access an object.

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

Slice indexing evaluates its operands once and checks the logical bounds,
including negative signed indices, before forming or accessing an element.
It must not narrow an out-of-range index into a valid one. Nonzero-sized elements use verified
layout and pointer-access obligations. Zero-sized elements require no storage
access and their address operation does not establish a dereferenceable
object. TypeSize and TypeAlignment have already been resolved from the same
concrete layouts used by all consumers.

A MIR print operation lowers to type-directed formatting. The selected concrete
type and its fields or active enum variant come from
verified MIR and target layout. The generated code formats in one pass into a
fixed-size buffer, writes full buffers as needed, appends a newline, and writes
the remaining bytes. After a failed write, it makes no further output calls.
The source-level contract is defined in [Print](print.md); the linked runtime
interface is defined in [Runtime](runtime.md).

The panic terminator lowers to a non-returning runtime abort call.

### Runtime Calls

Generated code calls the functions defined in [Runtime](runtime.md). The
byte-level allocation lowering is specified in [Allocation](allocation.md);
slice construction and zero-sized element handling are specified in
[Pointers and Slices](pointers-and-slices.md).

### LLVM Verification

LLVM verification runs after lowering and after each optimization pipeline. It checks LLVM structural validity; it does not replace MIR verification or source-language analysis. LLVM attributes and metadata cannot make an invalid MIR operation valid.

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

