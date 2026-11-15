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
ryo compile [package-directory] [-o output.o]
ryo compile [package-directory] --emit=llvm-ir [-o output.ll]
ryo run [package-directory] [-- program-arguments]
```

`ryo build` compiles and links an executable. `ryo compile` emits a target
object without compiling the runtime or linking; `--emit=llvm-ir` selects
verified LLVM IR instead. `--emit` is valid only with `compile`. The `-o`
option selects the output path. `ryo run` builds an executable and invokes it;
arguments after `--` are passed to the executable.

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
--sysroot=<path>
--opt-level=<0|1|2|3>
```

`--opt-level` selects the LLVM module and target code generation optimization
level. The default is `3`, corresponding to LLVM `-O3`. The selected pipeline
applies to LLVM IR output, object files, and executables. Level `0` uses
LLVM's O0 pipeline. For executable builds, Clang compiles the runtime source
with the selected target triple and the same numeric optimization level, then
links its object with the Ryo object. The compiler finds the source relative
to its own executable at `../share/ryo/runtime/ryo_runtime.cpp`; both the CMake
build and install layouts provide this path. The runtime object, Ryo object,
and default executable are written beneath `target/<triple>/O<level>/` in the
current directory. `ryo compile` does not compile the runtime.

`--sysroot=<path>` passes a target system root to Clang for runtime compilation
and executable linking. Cross-target executable builds require a Clang driver,
target headers, libraries, and linker that support the selected target. A
missing target toolchain causes a compilation or linker diagnostic.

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
