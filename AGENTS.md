# Engineering Principles

## 1. General Principles

- Understand the existing architecture, conventions, dependencies, and invariants before changing code.
- Prefer simple, direct solutions. Avoid speculative abstractions, unnecessary indirection, redundant validation, and unrelated refactoring.
- Base decisions on source code, specifications, tests, and observed behavior rather than assumptions.
- Fix root causes instead of hiding symptoms with workarounds or fallback logic.
- Preserve existing behavior unless a change is intentional and justified.
- Keep changes focused while allowing necessary architectural corrections.
- Treat the working tree as user-owned. Never overwrite or discard unrelated changes.
- Never claim that code, tests, builds, or tools succeeded without actual verification.

## 2. C++ Design

- Use modern, idiomatic C++ consistent with the project's configured standard and conventions.
- Make ownership, lifetime, and mutation explicit. Prefer RAII and value semantics.
- Use standard library facilities appropriately; avoid unnecessary dependencies, allocations, copies, dynamic dispatch, and abstraction layers.
- Prefer `emplace_back` for direct construction and `push_back` for existing objects.
- Use `std::format` when it improves formatting clarity; otherwise prefer simpler string operations.
- Favor type safety and compile-time guarantees without overcomplicating interfaces.
- Handle exceptions, resource cleanup, and error propagation consistently.
- Avoid premature optimization while preventing obviously inefficient designs.

## 3. Compiler Architecture

**Strict phase ownership is a fundamental architectural invariant.** Each compiler phase owns its transformations, semantic responsibilities, invariants, and diagnostics.

### 3.1 Phase Responsibilities

- **Parser:** Grammar recognition, syntax normalization, and grammar-local transformations.
- **Name Resolution:** Declaration lookup, scope binding, symbol identity, and name-related diagnostics.
- **Type Checking:** Type inference, constraint generation/evaluation, compatibility checking, and source-level semantic validation.
- **HIR Lowering:** Converts established semantic results into explicit, validated HIR.
- **HIR Verification:** Detects malformed HIR and internal invariant violations.
- **MIR Lowering:** Translates established semantics into control flow, data flow, and runtime operations.
- **Backend:** Implements the semantics and guarantees established by earlier phases.

### 3.2 Cross-Phase Invariants

- Later phases consume established semantic results; they must not repeat earlier semantic analysis or reinterpret source syntax.
- HIR lowering must never perform name resolution, type checking, discover source-level semantic errors, or repair missing semantic results.
- HIR diagnostics are exclusively for malformed HIR and internal invariant violations, not fallback reporting of frontend errors.
- Keep semantic results outside AST nodes. AST preserves source syntax and source locations.
- Every semantic result must have one authoritative owner and be shared by consumers.
- Fix invariant violations in the phase responsible for establishing them, never in downstream phases.
- Keep transformations local to their owning phase and make cross-phase contracts explicit.

### 3.3 Backend Semantic Fidelity

- Backend representations must faithfully implement frontend semantics.
- Never introduce implicit conversions, hidden terminators, lifetime extensions, validity assumptions, or behavior not guaranteed by the source language.
- Extra storage and implementation guarantees are permitted only when justified by source semantics.
- Preserve observable behavior across lowering and optimization.
- Treat ABI, calling conventions, memory layout, ownership, and lifetime as explicit contracts.
- Never let implementation details make invalid source operations appear valid.

## 4. Constraint System Architecture

- Use one shared constraint representation with explicit, mandatory operands in each constraint payload.
- Adding a constraint kind should normally require only its payload, substitution rules, and evaluation semantics.
- Type checking and generic instantiation must share constraint substitution, normalization, and evaluation.
- Preserve unresolved dependencies during deferred evaluation and retain failure causes and context when rejected.
- HIR lowering carries checked constraints without evaluating them.
- Keep phase-specific integration local: source constraint generation, binding inference, and other phase-specific behavior belong to their respective phases.
- Avoid duplicated constraint semantics across compiler phases; shared rules belong in the common constraint implementation.
- Ensure new constraints compose correctly with existing constraints and generic instantiation.

## 5. LLVM Backend

- Follow the project's configured LLVM version, APIs, target configuration, and conventions.
- Keep LLVM-specific representations and implementation details within the backend.
- Maintain correct ownership and lifetime of LLVM objects and resources.
- Generate valid LLVM IR, preserving structural invariants such as basic blocks, terminators, control flow, and PHI nodes.
- Preserve target-specific requirements, including target triple, data layout, ABI, and alignment.
- Ensure generated IR faithfully implements source-language semantics. Never rely on undefined behavior, poison values, or optimizer assumptions unless justified by explicit source-language guarantees.
- Understand optimization correctness, analysis preservation, and pipeline implications before introducing or modifying passes.
- Verify generated IR after relevant changes and inspect it when necessary to diagnose correctness or code generation issues.

## 6. Performance

- Avoid redundant traversals, allocations, copies, and intermediate representations.
- Consider both compile-time and runtime costs, including template instantiation and binary size.
- Preserve optimization opportunities across compiler phases and let LLVM optimize where appropriate.
- Identify actual bottlenecks and use measurements and workload characteristics to guide optimization.
- Prefer efficient data structures without sacrificing architectural clarity or correctness.

## 7. Diagnostics and Testing

### Diagnostics
- Report errors at the earliest phase that has sufficient information to determine them reliably.
- Suppress cascading diagnostics caused by an earlier error, avoiding redundant or misleading reports.
- Use structured, precise diagnostics with accurate source locations and relevant context.
- Distinguish user errors from internal invariant violations.
- Preserve meaningful error causes through transformations and deferred evaluation.

### Testing
- Test observable behavior and semantic contracts rather than implementation details.
- Add focused regression tests for bug fixes, semantic changes, and relevant boundary cases.
- Prefer project-supported `test` blocks and `std/testing` assertions.
- Test relevant interactions across compiler phases, including generic instantiation, nested scopes, and control flow when affected.
- Keep negative tests focused on explicitly required rejection behavior.
- Avoid brittle tests and tests that merely assert obsolete implementation details or diagnostic wording.
- Ensure every test verifies a meaningful requirement.

## 8. Specifications and Documentation

- Update `docs/syntax.md` for syntax and desugaring changes.
- Update `docs/semantic.md` for language semantics and validity rules.
- Keep specifications, examples, and tests consistent.
- Document architectural rationale, module responsibilities, dependencies, phase boundaries, invariants, and non-obvious limitations.
- Prefer concise normative definitions with one authoritative source per concept.
- Document why and important contracts rather than duplicating implementation details.
- Update documentation when externally observable behavior or architectural contracts change.

## 9. Development Workflow

Follow an adaptive, evidence-driven workflow proportional to the complexity and risk of each change.

- **Investigate:** Inspect relevant code, dependencies, tests, specifications, and working-tree changes. Trace affected execution paths and establish the actual root cause before modifying code.
- **Plan:** For nontrivial changes, identify affected components, architectural invariants, behavioral contracts, and verification requirements. Avoid unnecessary planning for simple changes.
- **Implement:** Make the smallest coherent change that addresses the root cause. Respect established conventions and architectural boundaries. Avoid unrelated refactoring, speculative abstractions, and workarounds.
- **Verify:** Use the project's actual build and test infrastructure. Run relevant tests, inspect diagnostics and generated IR when appropriate, and apply configured formatting and lint tools when practical. Reverify after corrective changes.
- **Review:** Inspect the final diff for correctness, semantic fidelity, architectural consistency, regressions, unnecessary complexity, and missing tests or documentation.

Investigate failures rather than blindly retrying. Distinguish implementation problems from environmental limitations. Never claim unexecuted checks passed, and explicitly report anything that remains unverified.

## 10. Autonomous Execution and Completion

- Work autonomously within the requested scope. Use available repository and development tools when they materially help.
- Preserve unrelated user changes and established architecture. Do not silently expand scope or replace existing designs without justification.
- Ask for clarification only when an important design or compatibility decision genuinely requires user input.
- Resolve architectural conflicts at the responsible boundary rather than introducing downstream workarounds.

A change is complete when the requested behavior is implemented, its root cause is addressed, architectural invariants are preserved, relevant verification is performed, and documentation is consistent.

Final reports should briefly summarize changes, important design decisions, verification results, and remaining limitations.

**Prioritize correctness, architectural integrity, maintainability, and verified results over code volume or task count.**
