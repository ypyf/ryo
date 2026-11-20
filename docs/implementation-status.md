# Ryo Implementation Status

This document records the current compiler implementation status. It is not a language or compiler-semantics specification. Normative definitions are contained in the syntax, semantic, Effect System, runtime, and undefined-behavior documents.

## Implemented

- C++ compiler build and `ryo build`/`ryo compile`/`ryo run` command-line interface.
- Lexing, parsing, source spans, package discovery, visibility, aliases, new named types, methods, generic enum construction, and type checking.
- Typed HIR construction and HIR verification.
- MIR construction with CFG blocks, Slots, typed instructions, terminators, loop edges, switch edges, and source spans.
- Effect declarations, effect inference and bounds, lexical `handle` provider
  resolution, one-shot `resume` checking, continuation lowering, and static
  handler-wrapper calls when the provider is known at the operation site.
- MIR construction with CFG blocks, Slots, typed instructions, terminators, loop edges, switch edges, and source spans.
- Raw pointer address and dereference lowering, structure and enum values, calls, returns, branches, loops, switch lowering, and LLVM module verification.
- Target-selected internal ABI classification for AArch64, x86-64 SysV, and x86-64 Windows, including direct aggregates, `byval`, and `sret` returns.
- Enum layout with a discriminant and aligned payload storage.
- `print(value)` lowers through HIR, MIR, LLVM, and the stdout writer; it formats values structurally and returns `()`.

## Runtime and Output

- The distributed runtime source implements `ryo_alloc`, `ryo_release`,
  `ryo_panic_abort`, and `ryo_write_stdout`; runtime-backed core effect
  handlers carry generic native implementation metadata that selects these
  functions during lowering.
- For executable builds, the compiler compiles the runtime source with the target Clang driver and links the resulting object with the Ryo object.
- `ryo compile` writes a target object file below `target/<triple>/O<level>/` in the invocation's current directory unless an explicit output path is provided.
- Executable output uses the package name below `target/<triple>/O<level>/` by default and accepts an explicit `-o` path.

## Verification

The compiler build completes with the configured LLVM toolchain. The repository test suite passes. LLVM output is checked with the LLVM module verifier.
