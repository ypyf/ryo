# Ryo Implementation Status

This document records compiler implementation coverage. It is not a language
or compiler-semantics specification. Normative definitions are contained in
the language domain documents and [Compiler Design](compiler-design.md).
An implemented subsystem does not by itself establish conformance to every
representation, analysis, or verification rule in those documents.

## Repository Test Organization

Language-level behavior tests that can be expressed with Ryo test blocks and
`std/testing` live under `Tests/ryo` and run through the same `ryo test`
command available to users. The migrated suite covers generic calls, pointer
and slice behavior, allocation, layout queries, methods and interfaces, enum
matching, effects and continuations, evaluation order, and temporary storage
lifetime.

C++ tests still cover compiler APIs, diagnostics and source spans,
parser/AST/HIR/MIR/LLVM contracts, ABI and target/optimization matrices,
malformed or rejected programs, module and project discovery, native symbol
compatibility, and exact test-runner output. Some runtime behavior tests also
remain where they exercise those compiler-specific dimensions or behavior not
yet represented by the current language-level suite. A passing `ryo test`
suite therefore supplements rather than replaces the complete C++ test set.

### Migration Anomalies

The following attempted language-level migrations exposed compiler failures and
remain covered by their C++ tests until the implementation bugs are fixed:

- An effect operation whose result type differs from the handled body's result
  type triggered an LLVM `ICmp` assertion during test compilation. Keep the
  corresponding tail-resume/result-domain regression in
  `Tests/driver_test.cpp` (`a tail resume preserves an operation result distinct
  from the handle result`).
- Combining effect dispatch, a pointer argument, a generic enum, and `if case`
  triggered the same LLVM `ICmp` assertion. Keep
  `one-shot effect dispatch works through a pointer and generic enum` in
  `Tests/driver_test.cpp` as a regression until this combination compiles and
  runs as a language test.
- Extending an effect-handler aggregate result with a `string` field also
  triggered the LLVM `ICmp` assertion. The attempted extension was withdrawn;
  existing C++ coverage for aggregate handler results remains in place.
- A broader generic-inference migration that matched the payload of an
  inferred generic enum compiled through type checking but failed MIR generic
  verification (`payload read has an invalid variant or type`, followed by a
  type mismatch involving the unresolved payload parameter). The final Ryo
  migration keeps the inference calls but avoids that payload projection; the
  generic enum matching behavior remains covered by concrete-type language
  tests and the original C++ semantic coverage until generic payload
  substitution is fixed.
- One draft interface-inference test used an explicit receiver where the
  interface method used receiver shorthand. That draft failed to infer the
  constrained type; correcting the test declaration to match the interface
  made it pass. This was a test construction error, not a compiler regression.

These are compiler failures, not reasons to weaken or rewrite the tests. No
compiler implementation change is part of the test migration. Re-attempt these
migrations after fixing the underlying LLVM lowering issue, and remove the C++
runtime test only after the equivalent Ryo test passes. Other retained C++ tests
are intentionally outside the migration target because they verify compiler
interfaces, diagnostics, intermediate representations, targets, or runner
contracts that Ryo test blocks cannot observe directly.

## Implemented

- C++ compiler build and `ryo build`/`ryo compile`/`ryo run` command-line interface.
- Lexing, parsing, source spans, package discovery, visibility, aliases, new named types, methods, generic enum construction, and type checking.
- Typed HIR construction and HIR verification.
- MIR construction with CFG blocks, Slots, typed instructions, terminators, loop edges, switch edges, and source spans.
- Effect declarations, effect inference and bounds, lexical `with` provider
  resolution, at-most-once `resume` checking, continuation lowering, and
  static handler-wrapper calls when the provider is known at the operation site.
  A normally completing handler may abandon its continuation and supply the
  `with` result. Coverage limits are recorded under
  [Effect abandonment](#effect-abandonment).
- External symbol declarations and direct native calls, including the
  standard library HeapAlloc handler's private runtime declarations. External
  declarations have concrete signatures and no generic parameters.
- Pointer address and dereference lowering, structure and enum values, calls, returns, branches, loops, switch lowering, and LLVM module verification.
- MIR indirect roots retain evaluated pointer operands. Slice locations snapshot
  their base and check bounds before evaluating an assignment's right-hand side;
  switch scrutinees are evaluated once. Narrow unsigned indices are widened
  without sign extension before address calculation.
- MIR Slots carry lexical scope identities. Explicitly address-taken structure
  literals evaluated repeatedly in a loop condition receive fresh storage;
  copies of earlier addresses keep referring to their original objects,
  including across synchronous continuation resumption.
- Boolean source storage uses bytes 0/1 and logical scalar values use LLVM i1.
  Unit fields have zero size. Structure construction evaluates fields in source
  order and places their values using the resolved field identities. Recursive
  structures through slice descriptors have finite layouts.
- MIR verification checks table references, external signatures, operand counts,
  unique storage roots, acyclic by-value layouts, Slot projections and pointer
  types, scope ownership, SSA dominance, definite initialization across CFG
  joins, enum construction and exhaustive dispatch. Storage writes use explicit
  initialization or assignment, including enum payload bindings.
  Continuation metadata is checked after splitting suspension points, including
  missing points, mismatched effects, and premature capture of suspension results.
- Native declarations reuse compatible symbols and diagnose incompatible LLVM
  signatures or `byval`/`sret` storage contracts, including types and alignment.
  Generic collection limits instantiation depth to 64 and total
  generated instances to 4096, with an instantiation chain in diagnostics.
- Target-selected internal ABI classification for AArch64, x86-64 SysV, and x86-64 Windows, including direct aggregates, `byval`, and `sret` returns.
- Enum layout with a discriminant and aligned payload storage.
- `print(value)` lowers through HIR, MIR, LLVM, and the stdout writer; it formats values structurally and returns `()`.

- Test reports include paths relative to the compiler invocation directory,
  test declaration lines, and precise assertion call locations. Implicit
  compiler origin metadata preserves locations through wrappers and effect
  continuations.
- `expect_eq[E, T]` delegates to ordinary `!=`. Test-only Failure Metadata
  carries the already evaluated expected and actual values to the runner.
  Ordinary builds omit this metadata.
- The build refreshes the bundled standard library before compiling/running its
  dependent compiler and test targets, so changed library sources do not require
  a separate CMake reconfiguration.

## Runtime and Output

- The distributed runtime source implements `ryo_alloc`, `ryo_release`,
  `ryo_panic_abort`, and `ryo_write_stdout`. HeapAlloc calls allocation and
  release through ordinary private external declarations. Print and panic
  lowering use their specified compiler-runtime entry points.
- For executable builds, the compiler compiles the runtime source with the target Clang driver and links the resulting object with the Ryo object.
- `ryo compile` writes a target object file below `target/<triple>/O<level>/` in the invocation's current directory unless an explicit output path is provided.
- Executable output uses the package name below `target/<triple>/O<level>/` by default and accepts an explicit `-o` path.

## Conformance and Verification

LLVM output is checked with the LLVM module verifier. The repository tests
exercise compiler behavior, including native allocation calls. Build and test
results are specific to a toolchain and revision; this file makes no standing
claim that all tests pass.

The complete generic-summary pipeline, symbolic requirement and indirect-call
contracts, variadic packing, and final
continuation/layout/ABI verification described in Compiler Design require
conformance validation beyond the subsystem list above. Grammar support or an
IR enum member alone is not evidence that the entire contract is implemented.

AST type expressions contain syntax only. Compilation-owned tables hold import
bindings and checked type IDs. Checking builds the HIR type table, which HIR
construction takes over and MIR preserves without translating type records.
Child types and generic arguments use IDs in this table. The table owns type
interning, substitution, equivalence, and generic member instantiation; LLVM
consumes these IDs directly. Generic parameters have distinct identities, and
core registry membership determines primitive identity.

The implementation still performs continuation helper generation and target ABI
preparation inside the LLVM backend. Scope annotations and conservative storage
retention are not a complete lifetime/provenance proof system; in particular,
the full pointer summary pipeline and enforcement of `-check-unsafe` remain
unimplemented.
The verifier does not yet prove every enum payload guard or independently
establish complete continuation liveness; current frame generation retains
storage conservatively.
The parser still has an ambiguity between generic arguments and indexing
followed by field selection; parenthesizing the indexed expression avoids it
(for example, `(node.children[0]).value`). The layout regression uses that
accepted form and does not establish general postfix parsing conformance.
The provisional `string` design is recorded separately and is not a stable ABI
commitment. These gaps must not be read as conformance established by the
storage and verifier checks listed above.

### Effect abandonment

The type checker accepts handlers that normally complete without resuming,
checks zero-or-one resume usage, and checks the handler result against the
`with` result. Tests cover direct abandonment, final-expression aggregate
results, an expected result for a body with no normal completion, mixed
resume/abandon branches, inferred results for an inline body with no normal
completion, underdetermined and conflicting handler results, and rejection of
repeated resume before termination. MIR marks handler-only completion blocks
as effect completion entries; LLVM routes matching abandonment through them
to the value consumed after `with`.

This is not full conformance to the effect contract in
[Effect System](effect-system.md):

- HIR stores one body and result type per handler declaration. It cannot yet
  represent separate checked specializations for the same declaration at
  distinct handling result types. Such a use is diagnosed rather than emitted.
- Completion routing, nonlocal exits across callbacks, operation-result
  initialization, frame lifetimes, and generated-helper verification have not
  been exhaustively verified for recursive, indirect, nested, or aggregate
  control-flow cases. Existing tests cover representative execution paths,
  not the complete matrix in the effect-system design.
- No effect optimization based on a handler being non-resuming is claimed.

The effect design therefore describes the target contract; the items above
remain implementation and verification work.
