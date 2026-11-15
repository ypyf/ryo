# Ryo Implementation Status

This document records the current compiler implementation status. It is not a language or compiler-semantics specification. Normative definitions are contained in the design documents for syntax, the compiler contract, HIR, MIR, ownership analysis, LLVM IR, panic behavior, and undefined behavior.

## Implemented

- C++ compiler build and `ryo build`/`ryo compile`/`ryo run` command-line interface.
- Lexing, parsing, source spans, package discovery, visibility, aliases, new named types, methods, generic enum construction, and type checking.
- Typed HIR construction and HIR verification.
- MIR construction with CFG blocks, Slots, typed instructions, terminators, loop edges, switch edges, and source spans.
- Owner-state dataflow, Move validation, reassignment, explicit Drop, Borrow dependency propagation, `&mut` exclusivity, last-use analysis, loop back-edge checks, raw-pointer proof checks, Drop-effect analysis, and cleanup-plan elaboration.
- MIR verification and MIR debug dumps at initial, owner, borrow, drop, cleanup, and verified stages.
- LLVM IR lowering for the abort panic mode, including scalar values, strings, pointers, Borrow values, structures, enums, stack construction, Heap allocation calls, field projections, calls, returns, cleanup, Drop, release calls, branches, loops, switch lowering, and LLVM module verification.
- Target-selected internal ABI classification for AArch64, x86-64 SysV, and x86-64 Windows, including direct aggregates, `byval`, Owned pointers, Borrow attributes, and `sret` returns.
- A single compiler-owned enum layout record per instantiated enum, including discriminant, aligned payload storage, size, alignment, and all construction, access, switch, Move, and destruction paths.
- ABI attributes are emitted from verified MIR Borrow facts; sret and byval call sites carry matching attributes and alignment.
- `print(value)` lowers through HIR, MIR, LLVM, and the stdout writer; it formats values structurally and returns `()`.
- `Result[T, E]` is predeclared in core and uses the ordinary generic enum implementation.

## Runtime and Output

- The distributed runtime source implements `ryo_alloc`, `ryo_release`, `ryo_panic_abort`, and `ryo_write_stdout`.
- For executable builds, the compiler compiles the runtime source with the target Clang driver and links the resulting object with the Ryo object.
- `ryo compile` writes a target object file below `target/<triple>/O<level>/` in the invocation's current directory unless an explicit output path is provided.
- Executable output uses the package name below `target/<triple>/O<level>/` by default and accepts an explicit `-o` path.

## Not Implemented

- LLVM lowering for `-panic=unwind`, including landing pads and unwinding cleanup edges.

## Verification

The compiler build completes with the configured LLVM toolchain. The repository test suite passes. LLVM output is checked with the LLVM module verifier for supported abort-mode programs.
