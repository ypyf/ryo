# Ryo High-Level Intermediate Representation

## 1. Purpose

HIR is the compiler representation produced by semantic analysis. Its primary purpose is to perform and record type checking. HIR is also the normalization boundary at which source syntax is resolved into typed language operations and the supported syntactic sugar is removed.

HIR is not a second copy of the AST. The AST represents source spelling and grammar. HIR represents the meaning accepted by the type checker. After HIR construction, later phases do not inspect AST nodes, source names, or source syntax to determine type, declaration, call target, conversion, or intrinsic operation.

HIR has these responsibilities:

- resolve every value, type, field, method, constructor, and conversion reference;
- enforce declaration visibility and declaration rules;
- resolve canonical types and instantiate the generic type identities required by type checking;
- check expression, statement, function, method, field, and variant types;
- determine Copy, Owned, shared Borrow, mutable Borrow, Location, and Never categories;
- determine the transfer mode of every function argument and result;
- normalize source syntax into explicit semantic operations;
- provide the verified semantic program consumed by subsequent compiler stages.

Generic declarations are checked in HIR in their symbolic form. HIR verifies
that each generic definition is well-formed under its declared type
parameters and constraints, including its signatures, type uses, operations,
and interface obligations. A definition cannot rely on a particular future
instantiation to become valid. Concrete function bodies are not emitted at
this stage.

## 2. Representation Boundary

The HIR translation boundary is:

```text
source
  -> lexer
  -> AST
  -> HIR construction and type checking
  -> verified HIR
  -> subsequent compiler stage
```

AST is available only to the parser and HIR construction. The HIR builder reads AST nodes while constructing HIR, but it does not copy AST node kinds or retain AST child containers as HIR fields. A HIR node has semantic fields for its operation, operands, declarations, types, and transfer modes.

HIR construction consumes AST and produces a representation independent of AST node kinds and containers. HIR records source spans for diagnostics but retains no AST node, AST pointer, or AST-specific child structure.

## 3. HIR Contents

### 3.1 Program

`HIRProgram` contains:

- canonical `TypeId` records;
- type declarations, fields, variants, aliases, and new types;
- resolved declarations and their visibility;
- resolved function signatures and method ownership for lookup and interface checks;
- verified function bodies;
- source spans for diagnostics;

Every declaration referenced by a HIR node has one declaration record. Every type referenced by a HIR node has one canonical type record.

`TypeId` identifies one canonical type. Equal structural types share an identity. A declared new type has its own identity. A type alias resolves to the identity of its target. Each instantiated parameterized enum or interface constraint has an identity determined by its declaration and ordered canonical type arguments. These identities are created when type checking needs the substituted type; they do not imply that a generic function body has been copied.

Type checking treats a new named type as distinct from its underlying type:
values of the two types are not implicitly interchangeable. A new type uses
its underlying representation and does not inherit methods. An alias retains
its target's identity and method set. Alias and by-value representation cycles
are rejected during type graph construction.

### 3.2 Types

HIR uses canonical type identities. A type record contains its kind, name, type arguments, underlying type when applicable, fields or variants, and source declaration.

HIR preserves the language type forms:

- named types;
- pointer types `*T`;
- the unit type `()`;
- the Never type;
- fully instantiated enum types and interface constraints.

HIR does not infer a type again. Every expression, parameter, local, field, variant payload, function result, and operation result stores a canonical `TypeId`.

Each parameterized enum or interface constraint is instantiated with one distinct canonical type identity for each ordered type-argument sequence. A parameterized alias substitutes its arguments into its target and resolves to that target's identity; it does not create a new `TypeId`. Interface constraint identities are compile-time records and cannot be used as value types or type arguments.

Generic function and method declarations retain their type parameters, constraints,
and typed bodies in HIR. HIR type checking substitutes type arguments when it
needs to validate a use, construct a type identity, or discharge an interface
obligation. The resulting checked declaration remains one generic declaration;
the concrete code instances are selected after generic MIR analysis.
For a method on a parameterized named type, its generic parameters come from
the owner binding list, in owner declaration order.

### 3.3 Value Categories

Every HIR expression has one value category:

- `Value`: the expression produces a value;
- `Location`: evaluating the expression identifies storage that can be read, written, or addressed according to its type;
- `Never`: evaluation cannot continue normally.

The category is a type-checking result and is stored on the expression.

### 3.4 Expressions

HIR expressions are semantic operations. The expression set is:

```text
Literal(value, type)
Read(location, type, category)
ConstructStruct(type, fields)
ConstructEnum(enum_type, variant, payload)
Allocate(type, value)
Call(target, arguments, result_type)
Convert(target_type, value)
AddressOf(location, pointer_type)
Unary(operator, operand, result_type)
Binary(operator, left, right, result_type)
Print(value, result_type)
Panic
```

Each operation stores explicit typed operands. A call does not contain a callee expression. It stores a resolved call target:

```text
CallTarget = Function(FunctionId)
```

Enum variant construction and language intrinsics have dedicated HIR operations and are not call targets.

The argument list stores one `HIRArgument` per parameter:

```text
HIRArgument {
    value: HIRExpression
    parameter_type: TypeId
    transfer: Value
}
```

Method calls use the same target and argument representation as ordinary
function calls. Method ownership is a declaration fact used for lookup and
interface checks, not a distinct call target. Implicit address-taking occurs
only for the value-form selector call and is explicit as an `AddressOf`
argument before verification.

## 4. Syntax Normalization

HIR removes syntax that does not need to survive as a distinct backend concern.
Equivalent source forms resolve to the same declaration identities and
semantic operations here.

### 4.1 Local Declaration Initialization

The source form:

```text
x := expression
```

becomes a typed local declaration with one initializer expression:

```text
Local(name=x, type=T, initializer=expression)
```

The type `T` and the initialization transfer mode are fixed during HIR construction.

### 4.2 Method Call Normalization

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
    target=Function(method_id),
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
After normalization, every argument is checked against the corresponding parameter.
Method calls contain no separate receiver operand or receiver mode.
The type-qualified form obtains generic method arguments from the owner type;
the instance form obtains them from the base type. Both record the substituted
argument and result types on the same resolved function call.

### 4.3 Enum Pattern Normalization

The parser records an enum pattern as `(enum_type, variant, binding|discard?)`.
Semantic analysis validates it and resolves its payload type. HIR represents
pattern statements as `Switch` cases with resolved variant and binding or
discard information. `switch` is exhaustive; `if case` has a success case and
failure cases for its optional `else` body.

Tag dispatch reads the scrutinee without consuming it. A successful payload
binding creates a value copy of the payload. `discard` ignores the selected
payload.

### 4.4 Intrinsic Operations

The source expressions `&x` and `*p` become address-of and dereference HIR
operations. `print(value)` and `panic()` become explicit HIR operations:

```text
AddressOf(location, *T)
Dereference(pointer, T)
Print(value)
Panic
```

They are not represented as ordinary calls with a source-name callee. Their arity, operand category, result type, and Location requirements are checked before HIR construction completes.
For `&T{...}`, HIR initializes a temporary `T` location and applies
`AddressOf` to that location. The temporary is live through the innermost
enclosing lexical block, including later statements in that block. If that
block is a loop body, its lifetime ends with the current iteration. No
implicit heap allocation is introduced. A zero-sized literal has a logical
temporary object even when its representation requires no object bytes.

### 4.5 Type Conversion

A source conversion becomes:

```text
Convert(target_type, value)
```

The target type and conversion validity are already established. A type name used as a conversion target is not represented as a runtime function.

### 4.6 Enum Variant Construction

A source variant constructor becomes:

```text
ConstructEnum(enum_type, variant_declaration, payload)
```

The enum declaration, variant declaration, instantiated payload type, and result type are stored directly.
A variant is selected through its enum type name, as in `Option.Some(value)`.
Type arguments are inferred from the expected enum type or payload, supplied
by a type alias, or written explicitly as in `Option[Item].Some(value)`.

### 4.7 Location Structure

`Location` is the value category defined in Section 3.3. Every expression with category `Location` carries a `LocationPath`. The path identifies storage and is not itself the stored value. Its structure is a root followed by a projection chain:

```text
LocationPath {
    root: LocationRoot
    projections: Projection*
    root_type: TypeId
    result_type: TypeId
}

LocationRoot = local(declaration)
             | parameter(declaration)
             | temporary(initializer)
             | indirect(pointer_value)

Projection = field(field_declaration)
           | enum_payload(variant_declaration)
```

Field selection over a Location appends a `field` projection and produces an expression with category `Location`. Dereferencing a pointer creates an `indirect` root; subsequent field selection appends projections to that root. A field selection on an Owned temporary uses a `temporary` root. `root_type` is the type identified by the root, and `result_type` is the type obtained after applying the complete projection chain.

An explicitly address-taken structure literal uses a `temporary(initializer)`
root. Materializing this root does not change the value category of a bare
structure literal or make it eligible for method-call auto-addressing.

`Read` and `AddressOf` take an expression whose category is `Location` and whose payload is a `LocationPath`. An `Assign` destination has the same category and payload requirement. The HIR operands contain the normalized root and projection chain, not an AST selector or unary expression. `Read` produces the loaded value with its resolved type and value category.

The type checker validates each projection against the preceding type. `verify_hir` validates that the root declaration or initializer exists, that each projection is valid for its input type, and that `root_type` and `result_type` match the types at the beginning and end of the path.

### 4.8 Short-Circuit Operators

`&&` and `||` are HIR binary operations with short-circuit evaluation semantics. HIR records operand types and the operator semantics.

### 4.9 Print

`Print` records the operand's resolved type and a shared-read transfer. An
rvalue is materialized in a temporary that remains live through printing.
Its result type is fixed by [Print](print.md).

### 4.10 Panic

`panic()` becomes the HIR `Panic` operation with result type Never. It has no arguments and no normal result.

## 5. Statements

HIR statements contain semantic operands and structured bodies, without AST statement kinds or source expression containers:

```text
Local(name, declaration, initializer)
Assign(destination_location, value)
Expression(value)
If(condition, then_body, else_body)
While(condition, body)
Switch(value, cases)
Break
Continue
Return(value)
```

Each local statement stores its resolved declaration and canonical type. Each assignment stores a verified Location-category destination with its `LocationPath` and a value whose type is already checked against the destination type. Each switch case stores the resolved variant declaration and optional payload binding or discard information.

Statement bodies remain structured in HIR.

## 6. AST-to-HIR Translation

HIR construction is a semantic construction algorithm. It does not perform a structural AST copy.

### 6.1 Declaration Collection

1. Collect all type, field, variant, function, method, parameter, and local declarations across every source file in each module.
2. Assign declaration identities and source spans.
3. Build the type graph, resolve aliases and new types, and reject invalid recursive value representations.
4. Build method sets, interface constraint records, and constructor indexes.
5. Apply module-level declaration visibility rules while preserving file-level import aliases.

No expression HIR is emitted before declaration collection completes.

### 6.2 Type Canonicalization

1. Resolve every type expression to a canonical `TypeId`.
2. Substitute type arguments into every instantiated enum payload.
3. Resolve field and variant types.
4. Resolve parameter and result transfer types.
5. Record function parameter and result types. An omitted source result type resolves to `()`. Resolve interface constraints, including parameter substitutions and F-bounded obligations, with the finite constraint algorithm defined by the interface contract.

### 6.3 Expression Construction

For each source expression, the builder performs these steps:

1. Determine the expected type from the surrounding operation.
2. Resolve the expression's declaration, field, method, constructor, conversion, or intrinsic form.
3. Recursively build semantic operand HIR nodes.
4. Check operand types, value categories, Location requirements, visibility, and transfer rules.
5. Normalize selector-method calls to their explicit method target and argument list, including required address-taking.
6. Select the semantic HIR operation from the resolved meaning.
7. Assign the canonical result type and value category.
8. Record the source span for diagnostics.

The builder rejects an expression when any required declaration, type, operand, transfer mode, or `LocationPath` property is unresolved. It never emits a partially resolved HIR expression.

### 6.4 Statement Construction

For each source statement, the builder:

1. resolves or creates its declaration;
2. builds all condition, initializer, destination, return, and case expressions;
3. checks statement-specific type and control-flow requirements;
4. records structured HIR bodies;
5. rejects the statement if any required expression is invalid.

`return`, `break`, `continue`, and `panic` carry explicit non-continuation semantics where their operation cannot continue normally. `Panic` has result type Never and cannot produce a normal value. An expression that contains a Never operand is not automatically Never: the expression's control-flow semantics determine whether evaluation can complete, including for short-circuit operators.

## 7. HIR Verification

`verify_hir(HIRProgram)` validates the HIR contract before it is consumed by subsequent compiler stages.

It verifies:

- every referenced `TypeId`, `DeclarationId`, `FunctionId`, and variant exists;
- every expression has a canonical result type;
- every operation has the required operand count and operand form;
- every expression with category `Location` carries a valid `LocationPath`;
- every `Read` and `AddressOf` operand, and every `Assign` destination, has category `Location`;
- every Location-category expression's type equals its `LocationPath.result_type`;
- every field projection references a field of the preceding type;
- every Enum construction references a variant of the result enum type;
- every call target has the exact signature stored at the call site;
- every argument transfer mode matches the parameter type and category;
- every intrinsic has its required semantic operands and result type;
- every `Print` has one typed operand, a shared-read transfer, and the result
  type defined by [Print](print.md);
- every `Panic` has result type Never and cannot produce a normal value;
- every statement body and switch case is structurally complete;
- no HIR node retains an AST node, AST kind, unresolved source name, or unresolved callee;
- every source construct accepted by the parser has one defined HIR translation;
- every generic declaration is represented and checked using its declared
  symbolic parameters and constraints, without depending on a concrete call
  site;

Verification failure prevents subsequent compilation.

## 8. Translation Output Interface

`analyze_to_hir(const SourceFiles&)` consumes parsed source files and produces a `HIRResult`. The result contains either a complete `HIRProgram` or diagnostics. It never returns a partially typed program for use by later stages.

Every build configuration runs `verify_hir`; verification is not conditional on optimization level or debug mode and has no disabling option. Subsequent stages consume only `VerifiedHIR`. They do not perform name lookup, type inference, method selection, intrinsic recognition, or source-syntax normalization. Any need for one of these operations indicates an incomplete HIR translation or failed HIR verification.

## 9. HIR API

The compiler exposes these internal interfaces:

```text
HIRResult analyze_to_hir(const SourceFiles&);
VerificationResult verify_hir(HIRProgram);
```

`HIRResult` contains either a complete `HIRProgram` or translation and type-checking diagnostics. The caller passes a successful result's program to `verify_hir`. `VerificationResult` contains either `VerifiedHIR` or HIR contract diagnostics. `VerifiedHIR` owns the verified program, has no public constructor, and can be created only by `verify_hir`. Neither interface exposes backend objects.

The verifier runs in every build configuration. It is a required compiler phase and cannot be disabled by a command-line option or build mode.

## 10. Language Forms Represented

HIR defines a translation for every construct in the language syntax. The following forms have no HIR node because they are not part of that syntax: function types and function pointers, closures, arrays, tuples with nonzero arity, compound assignment, and labeled `break` or `continue`. Slice types, slice construction, and slice indexing are represented by their ordinary type, explicit conversion, and location projection operations. The type and value `()` remain supported.

Conversions are explicit only. Each valid explicit conversion becomes `Convert(target_type, value)`. Type checking does not insert implicit conversions.

## 11. HIR-Owned Compiler Facts

The owner of each compiler fact is fixed:

| Fact | HIR owns it |
|---|---:|
| declaration resolution | yes |
| canonical type | yes |
| conversion selection | yes |
| method selection and selector-call normalization | yes |
| intrinsic selection | yes |
| argument transfer mode | yes |
| expression value category | yes |
| structured source control flow | yes |

Later stages consume these facts as HIR data. HIR contains no backend representation.
