# Ryo Compiler Contract

The compiler contract defines compilation-unit formation, compilation phases, mandatory static checks, command-line outputs, diagnostics, and compiler debug dumps.

## 1. Compilation Unit

The compiler accepts one package directory. All non-hidden `.ryo` files in that directory form one compilation unit. The source-level structure of the compilation unit is defined by [Syntax](syntax.md). The unit contains exactly one `main` function with no parameters or return value. Declarations in the unit may refer to one another regardless of source order. Name resolution, access control, type checking, HIR construction, MIR construction, ownership analysis, and backend lowering operate on that unit.

Types, aliases, functions, methods, structure fields, and enum variants are
public by default. A `private` declaration is visible only within its
declaring file, including when other files belong to the same compilation
unit. Inaccessible declarations cannot be named or selected.

## 2. Compilation Pipeline

The compiler processes a compilation unit in this order:

```text
source files
  -> lexical analysis
  -> parsing and AST construction
  -> name resolution and access-control checking
  -> type graph and generic instantiation
  -> type checking and HIR construction
  -> HIR verification
  -> MIR construction
  -> Owner, Borrow, raw-pointer, and Drop-effect analysis
  -> cleanup elaboration
  -> MIR verification
  -> LLVM IR lowering
  -> LLVM verification
  -> LLVM optimization
  -> LLVM verification
```

An error in a phase prevents all subsequent phases for that compilation unit. Optimization preserves source-level ownership, Borrow, Drop, panic, and evaluation-order semantics.

## 3. Static Checks

The compiler always performs type checking, Copy/Owned classification, Move validation, reassignment validation, Drop validation, Borrow dependency checking, `&mut T` exclusivity checking, control-flow state merging, cleanup analysis, and Drop-effect analysis.

`-check-unsafe` adds proof checking for raw-pointer address, validity, alignment, layout, and access conflicts. Failure to prove a raw-pointer condition is a compile-time error in that mode. The option does not disable or weaken any other static check.

## 4. Commands and Outputs

The command-line forms are:

```text
ryo build [package-directory]
ryo build [package-directory] -o output
ryo build [package-directory] --emit=llvm-ir [-o output.ll]
ryo build [package-directory] --emit=obj [-o output.o]
ryo run [package-directory] [-- program-arguments]
```

The `-o` option selects the output path. `--emit=llvm-ir` emits verified LLVM IR. Object and executable output use the runtime and target-linking contract. `ryo run` builds an executable and invokes it; arguments after `--` are passed to the executable.

`--target=<triple>` selects the LLVM target. Without this option the compiler uses the host target. The accepted target architectures are `aarch64` and `x86_64`; accepted operating systems are macOS, Windows, and Linux. Other target combinations are rejected.

The following options apply to compilation:

```text
-check-unsafe
-panic=abort|unwind
--emit-hir
--emit-mir[=stage[,stage...]]
--dump-on-error
--no-dump-on-error
--target=<triple>
```

One panic mode applies to the complete compilation unit. The panic semantics are defined in [Panic and Diagnostics](panic-and-diagnostics.md).

## 5. Diagnostics

A diagnostic contains a source file, line, column, severity, category, message, and source span when a source span exists. Diagnostics may include notes with their own source spans. A compiler error prevents output generation for the affected command.

## 6. Debug Dumps

Debug dumps do not affect program semantics.

`--emit-hir` emits a source-oriented HIR representation with typed operations, declarations, value categories, and semantic relationships.

`--emit-mir` emits MIR at the selected analysis stage. The default stage is `verified`. The stages are ordered as follows:

```text
initial -> owner -> borrow -> drop -> cleanup -> verified
```

Each MIR dump contains block and edge identifiers, predecessor relationships, source spans, instruction operands and destinations, resolved types, Slot projection paths, and cleanup references. Analysis facts are printed at the stage where they are available. Empty fact sets are omitted.

`--dump-on-error` writes the failing MIR stage to standard error when MIR verification or analysis reports an error. `--no-dump-on-error` disables this automatic dump.
