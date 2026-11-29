# Coding Guidelines

## Direct Abstractions

Each abstraction directly owns and implements its behavior and state. Do not
add wrappers, proxies, nested implementation types, or forwarding functions
that only delegate to another object.

## Test General Rules

Prefer tests of general rules and observable behavior. Add a special-case test
only when it covers distinct semantics or a concrete regression; do not assert
internal token or AST shapes when the behavior is already covered.
Do not write tests that assert obsolete syntax, options, or other deleted
features are rejected.

## Compiler Phase Boundaries

The parser may normalize syntax when the transformation depends only on local
grammar. It must not resolve a name, infer a type, select a method, or insert
an operation whose validity depends on semantic context. Name resolution binds
declarations and scopes; type checking solves types and checks constraints;
HIR lowering makes checked semantic operations explicit. MIR lowering turns
those operations into control flow and explicit runtime operations. Later
phases must not reinterpret source spelling to complete an earlier phase's work.

Keep semantic results out of AST nodes. If a parser normalization needs its
original form for diagnostics or a later decision, represent that form
explicitly in the AST. Do not distribute the same semantic substitution or
name-based fallback across multiple lowering paths; establish the resolved
fact once and pass it to its consumers.

## Specification Maintenance

When changing syntax or desugaring, update `docs/syntax.md` with the accepted
forms and identify which forms are syntactic sugar. Put the resulting type
rules, behavior, and validity requirements in `docs/semantic.md` or the
relevant domain specification. Put phase ownership and representation
invariants, including HIR, MIR, and LLVM lowering rules, in
`docs/compiler-design.md`. Update examples and tests affected by a syntax
change in the same work.

## Documentation Writing Style

Write technical documentation in a concise, affirmative, and normative style.

- Describe what each component or phase owns, consumes, produces, and guarantees. Prefer positive definitions over explanations of what something is not.
- Avoid excessive negative or defensive phrasing, such as `does not`, `cannot`, `never`, `rather than`, and `not ... but ...`. Rewrite these as direct descriptions of responsibilities, behavior, and invariants where possible.
- Retain negative statements when they define genuine restrictions, forbidden operations, invalid states, or safety requirements. Do not mechanically eliminate necessary prohibitions.
- Separate architectural requirements from implementation rationale, historical explanations, and rejected alternatives.
- Avoid redundant explanations. Define concepts and invariants in their authoritative sections, and use consistent normative language (`must`, `may`, `should`).

**Guiding principle:** Write specifications in terms of responsibilities, contracts, transformations, and guarantees—not repeated disclaimers about what the system does not do.
