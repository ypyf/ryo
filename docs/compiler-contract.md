# Ryo Compiler Contract

The compiler contract defines compilation-unit formation, compilation phases, mandatory static checks, command-line outputs, diagnostics, and compiler debug dumps.

## 1. Compilation Unit

The compiler accepts one Entry Module within a project Root Module. The Entry
Module and every module in its transitive import closure form one program
compilation unit. Each module in it is a separate source-level compilation
unit containing all `.ryo` files directly in that module directory; the Root
Module defines import resolution and path boundaries. Module
loading, imports, qualified names, visibility, and the entry function are
defined in [Modules](modules.md); source syntax is defined in
[Syntax](syntax.md). Declarations within each module may refer to one another
regardless of source order. Name resolution, access control, type checking,
HIR construction, generic MIR construction, semantic analysis,
monomorphization, and backend lowering operate on the complete imported
module graph.

Top-level test declarations are compiled only by `ryo test`; other commands
exclude them from semantic checking and generated output. Their syntax and
execution contract are defined in [Testing](testing.md).

## 2. Compilation Pipeline

The compiler processes a compilation unit in this order:

```text
source files
  -> lexical analysis
  -> parsing and AST construction
  -> name resolution and access-control checking
  -> type checking and HIR construction
  -> HIR verification
  -> generic MIR construction
  -> generic MIR verification
  -> generic effect and pointer analysis
  -> generic analysis-summary verification
  -> monomorphization collection
  -> concrete MIR instantiation
  -> concrete ABI preparation
  -> concrete MIR verification
  -> LLVM IR lowering
  -> LLVM verification
  -> LLVM optimization
  -> LLVM verification
```

HIR constructs the canonical type identities needed for semantic type
checking, including substituted generic type identities used by expressions,
fields, variants, and interface obligations. This is type instantiation, not
creation of concrete function bodies. Generic function and method bodies are
lowered once to generic MIR templates. Effect and pointer analysis runs on
those templates and stores reusable summaries. Monomorphization collection
then starts from the entry points and reachable calls, creates concrete MIR
instances keyed by `(FunctionId, canonical type arguments)`, substitutes the
generic summaries, and performs representation-dependent layout and ABI work.
LLVM receives only verified concrete MIR instances.

Generic validation has three separate gates: HIR checks each generic
definition against its symbolic parameters and declared constraints; generic
MIR verifies type consistency of the lowered symbolic body; monomorphization
substitutes concrete arguments and concrete MIR verification performs the
final instance checks, including target-dependent layout and ABI facts. A
failure at any gate stops compilation before LLVM lowering.

An error in a phase prevents all subsequent phases for that compilation unit. Optimization preserves source-level value, effect, panic, and evaluation-order semantics.

## 3. Static Checks

The compiler always performs type checking, type and interface constraint
checking, effect-bound checking, pointer checking, and control-flow
validation.

`-check-unsafe` adds proof checking for pointer address, validity, alignment, layout, and access conflicts. Failure to prove a pointer condition is a compile-time error in that mode. The option does not disable or weaken any other static check.

## 4. Commands and Outputs

The command-line forms are:

```text
ryo build [entry-module] [-o output]
ryo compile [entry-module] [-o output.o]
ryo compile [entry-module] --emit=llvm-ir [-o output.ll]
ryo run [entry-module] [-- program-arguments]
ryo test [entry-module]
```

`ryo build` compiles and links an executable. `ryo compile` emits a target
object without compiling the runtime or linking; `--emit=llvm-ir` selects
verified LLVM IR instead. `--emit` is valid only with `compile`. The `-o`
option selects the output path. `ryo run` builds an executable and invokes it;
arguments after `--` are passed to the executable.
`ryo test` compiles and runs each top-level test block independently, as
defined in [Testing](testing.md).

The compiler uses the current working directory as the Root Module and import
root. `ryo.toml` is optional; when absent, the compiler runs in standalone
mode without project metadata or project-level configuration. The compiler
does not search parent directories. The optional positional directory selects
the Entry Module relative to the Root Module; when omitted, the Entry Module
is the Root Module. Imports are always resolved relative to the Root Module.
Compilation begins at the Entry Module and includes its transitive import
closure.

`--target=<triple>` selects the LLVM target. Without this option the compiler uses the host target. The accepted target architectures are `aarch64` and `x86_64`; accepted operating systems are macOS, Windows, and Linux. Other target combinations are rejected.

The following options apply to compilation:

```text
-check-unsafe
--emit-hir
--emit-mir[=stage[,stage...]]
--dump-on-error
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
to its own executable at `../share/runtime/ryo_runtime.cpp`; both the CMake
build and install layouts provide this path. The runtime object, Ryo object,
and default executable are written beneath `target/<triple>/O<level>/` in the
current directory. `ryo compile` does not compile the runtime.

`--sysroot=<path>` passes a target system root to Clang for runtime compilation
and executable linking. Cross-target executable builds require a Clang driver,
target headers, libraries, and linker that support the selected target. A
missing target toolchain causes a compilation or linker diagnostic.

Panic semantics are defined in [Panic and Diagnostics](panic-and-diagnostics.md).

## 5. Diagnostics

A diagnostic contains a source file, line, column, severity, category, message, and source span when a source span exists. Diagnostics may include notes with their own source spans. A compiler error prevents output generation for the affected command.

## 6. Debug Dumps

Debug dumps do not affect program semantics.

`--emit-hir` emits a source-oriented HIR representation with typed operations, declarations, value categories, and semantic relationships.

`--emit-mir` emits MIR at the selected stage. The default stage is `verified`.

```text
initial -> verified
```

`initial` describes MIR before verification. `verified` describes concrete MIR
after generic instantiation and verification. When a command materializes
more than one instance, the dump identifies the function and its canonical
type arguments.

Each MIR dump contains block and edge identifiers, predecessor relationships, source spans, instruction operands and destinations, resolved types, and Slot projection paths. Analysis facts are printed at the stage where they are available. Empty fact sets are omitted.

By default, MIR verification and analysis errors report diagnostics without an automatic dump. `--dump-on-error` also writes the failing MIR stage to standard error.
