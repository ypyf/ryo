
# Engineering Principles

## General

- Understand existing architecture before making changes.
- Prefer simple, direct solutions over unnecessary abstractions.
- Keep changes focused and minimize unrelated modifications.
- Follow established conventions; avoid unnecessary dependencies.
- Base decisions on verified facts, not assumptions.
- Preserve existing behavior unless a change is intentional.

## C++ Design

- Use modern, idiomatic C++ with concise, meaningful names.
- Make ownership and lifetime explicit; prefer RAII and value semantics.
- Prefer `emplace_back` over `push_back` when appending elements to containers, especially when constructing elements in place.
- Use `push_back` when an existing object is being appended and `emplace_back` provides no meaningful benefit.
- Prefer `std::format` (`<format>`) over manual string concatenation (`operator+`) for string formatting.
- Use string concatenation (`operator+`) when it is simpler and more readable, such as joining a small number of strings.

## Compiler Architecture

- Keep each phase responsible for its own transformations and invariants.
- Parser normalization handles grammar-local transformations.
- Name resolution owns declaration and scope binding.
- Type checking owns inference and constraint validation.
- HIR lowering makes validated semantics explicit.
- MIR lowering translates semantics into control flow and runtime operations.
- Later phases consume established semantic results; they must not reinterpret source syntax or repeat semantic analysis.
- Keep semantic results out of AST nodes. Preserve source syntax and locations when needed.
- Give each semantic result a single authoritative owner and share it across consumers.
- Do not let later phases repair invalid earlier representations.

## LLVM IR

- Follow the project's configured LLVM version and APIs.
- Keep LLVM-specific details within the backend.
- Maintain clear ownership and lifetime of LLVM objects.
- Generate structurally and semantically valid IR, including control flow and PHI nodes.
- Preserve target and data layout requirements.
- Verify IR after changes to generation or transformation logic.
- Understand optimization pass correctness and pipeline implications before introducing passes.

## Performance

- Avoid redundant traversals, allocations, copying, and intermediate representations.
- Prefer efficient data structures and preserve optimization opportunities across phases.
- Keep compilation fast and generated code efficient.
- Optimize based on evidence, not assumptions.

## Diagnostics

- Handle errors explicitly.
- Report errors in the phase responsible for detecting them.
- Use structured diagnostics with source locations and relevant context.
- Distinguish user errors from internal invariant violations.

## Testing

- Prefer `test` blocks with `std/testing` assertions.
- Test intended behavior and observable contracts, not implementation details.
- Add focused regression tests for bug fixes and meaningful boundary cases.
- Keep compile-failure tests minimal and test only the intended rejection.
- Do not write tests whose sole purpose is to assert that old implementations, deprecated diagnostics, legacy messages, or obsolete code paths no longer exist.
- Prefer verifying the correctness of new behavior over asserting the absence of old behavior.
- Negative tests are appropriate when rejection or failure is explicitly required by the language specification.
- Ensure every test has a clear purpose and verifies a meaningful requirement.

## Specifications and Documentation

- Update `docs/syntax.md` for syntax and desugaring changes.
- Update `docs/semantic.md` for language semantics and validity rules.
- Update `docs/compiler-design.md` for phase responsibilities, representation invariants, and lowering rules.
- Keep specifications, examples, and tests consistent.
- Write concise, normative documentation with one authoritative definition for each concept.
- Document why, not how. Focus on design rationale, architectural decisions, and trade-offs rather than implementation details.
- Document boundaries and contracts. Explain module responsibilities, dependencies, cross-phase contracts, and architectural invariants.
- Document non-obvious constraints. Preserve important rules, edge cases, and limitations that are difficult to discover from code alone.
- Avoid duplication. Do not repeat information readily available in source code, tests, comments, or dedicated specifications.
- Be concise. Every section should provide architectural insight. Link to implementation or tests when further details are needed.

Goal: Preserve essential architectural knowledge without turning design documentation into a duplicate of the source code.

## Development Workflow

For non-trivial changes:

1. Trace the relevant implementation, callers, dependencies, and tests.
2. Identify the responsible compiler phase and its invariants.
3. Check relevant specifications.
4. Implement the smallest coherent change.
5. Add or update tests and documentation as needed.
6. Build, test, and verify affected intermediate representations.
7. Review the final diff for correctness and scope.

For small changes, avoid unnecessary investigation and process.
