
# Coding Guidelines

## Code Style
- Use concise, meaningful names and clean, readable code.
- Prefer modern C++ features and idiomatic practices.
- Keep functions small, focused, and shallowly nested (at most three levels).
- Prefer early returns and clear control flow.
- Favor direct, minimal abstractions with explicit ownership and responsibilities.
- Avoid unnecessary wrappers, proxies, forwarding layers, and indirection.
- Avoid redundant logic, over-engineering, and premature generalization.

## Performance
- Keep compilation fast.
- Avoid redundant AST traversals, allocations, and intermediate representations.
- Prefer efficient data structures and cache-friendly layouts.
- Minimize unnecessary copying and repeated computation.
- Preserve optimization opportunities across compiler phases.
- Ensure generated code is efficient without compromising compilation correctness.

## Debugging
- Narrow down problems systematically to identify root causes.
- Prefer binary search and targeted experiments over random changes.
- Verify hypotheses with evidence before implementing fixes.
- Keep fixes minimal and address the underlying cause.

## Testing
- Prefer `test` blocks with `std/testing` assertions for behavioral tests.
- Keep compile-failure tests minimal.
- Test general rules and observable behavior.
- Add special-case tests only for distinct semantics or concrete regressions.
- Avoid testing implementation details or obsolete behavior.

## Compiler Phase Boundaries
- Keep each compiler phase responsible for its own transformations and invariants.
- Parser normalization may perform transformations determined entirely by local grammar.
- Name resolution owns declaration and scope binding.
- Type checking owns type inference and constraint validation.
- HIR lowering makes validated semantic operations explicit.
- MIR lowering translates semantic operations into control flow and runtime operations.
- Later phases consume established semantic results without reinterpreting source syntax.
- Keep semantic results out of AST nodes.
- Preserve original syntax explicitly when needed for diagnostics or subsequent decisions.
- Resolve semantic substitutions once and share the results across consumers.

## Specification Maintenance
- Update `docs/syntax.md` when changing syntax or desugaring, documenting accepted forms and syntactic sugar.
- Update `docs/semantic.md` or the relevant domain specification with type rules, behavior, and validity requirements.
- Update `docs/compiler-design.md` with phase ownership, representation invariants, and lowering rules.
- Keep affected examples and tests synchronized with specification changes.

## Documentation
- Write concise, affirmative, and normative technical documentation.
- Describe component responsibilities, inputs, outputs, contracts, and guarantees.
- Prefer direct definitions over defensive explanations.
- Separate requirements, implementation rationale, and historical context.
- Use `must`, `should`, and `may` consistently.
- Define each concept and invariant in its authoritative section.

## Guiding Principles
- Simplicity over complexity.
- Direct ownership over indirection.
- Clear responsibilities over scattered logic.
- Explicit semantics over implicit behavior.
- Evidence-driven debugging and optimization.
- Correctness, performance, and maintainability by design.
