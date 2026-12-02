# Ryo

**A native systems language. Control the effects. Own the memory.**

Ryo is a statically typed programming language that combines algebraic effects,
explicit memory management, and generics with native compilation through LLVM.

[Features](#features) · [A Taste of Ryo](#a-taste-of-ryo) ·
[Get Started](#get-started) · [Documentation](#documentation)

## Features

- **Algebraic Effects**
- **Explicit Memory Management**
- **Const Generics**
- **Algebraic Data Types & Pattern Matching**
- **Built-in Testing**
- **Static Interfaces**
- **Native Compilation & Interop**

Ryo is under active development. See [Implementation Status](docs/implementation-status.md)
for current coverage and limitations.

## A Taste of Ryo

### One computation, different handlers

A handler can supply a value, wrap the rest of a computation, or stop it at
an effect call. The same `compute()` works with all three:

```ryo
type Ask effect {
    value() i64;
}

type Answer struct { number i64 }

effect Ask for Answer {
    func value(self Answer) i64 {
        return self.number;
    }
}

type Amplify struct {}

effect Ask for Amplify {
    control value(self Amplify) {
        result := resume(41); // Run the rest of compute(): 41 + 1 = 42.
        return result * 10;   // Transform the whole computation's result.
    }
}

type Stop struct {}

effect Ask for Stop {
    control value(self Stop) {
        return -1; // Skip the rest of compute(), including its print.
    }
}

func compute() i64 uses [Ask] {
    number := Ask.value();
    print("computation continued");
    return number + 1;
}

func main() {
    print(compute() with Answer{number: 41}); // 42
    print(compute() with Amplify{});         // 420
    print(compute() with Stop{});            // -1
}
```

Output:

```text
computation continued
42
computation continued
420
-1
```

`func` resumes automatically with its return value. `control` chooses whether
and when to resume, then can act on the result of the resumed computation.
Returning without `resume` completes the `with` expression immediately.

Handlers are ordinary values. They can carry state, be passed to functions,
and be installed in nested scopes. The same mechanism powers the standard
library's allocation and test-failure handling.

### Types and sizes, inferred together

Array lengths participate in generic signatures. This function works for any
element type and array length:

```ryo
import "std/testing";

func length[T, N: usize](items [N]T) usize {
    return N;
}

test "array lengths are part of their types" {
    values := [_]i64{10, 20, 30};
    testing.expect_eq(3, length(values));
}
```

## Get Started

Build the compiler using the instructions below, then put its `bin` directory
on your `PATH`. Save the first example as `main.ryo` in an empty directory.
From that directory:

```sh
ryo run      # Compile and run
ryo build    # Produce a native executable
ryo test     # Run test blocks
```

A directory is a module. You can start with a single `.ryo` file; project
metadata in `ryo.toml` is optional. Use `ryo --help` for command-line options.

## Requirements

- CMake 3.28 or newer and a C++23 compiler.
- Python 3.9 or newer when building tests.
- LLVM with the AArch64 and X86 targets enabled. CMake must be able to find
  `LLVMConfig.cmake`; set `LLVM_DIR` when LLVM is not in a standard location.
- Network access for the first CMake configuration, which fetches
  `unordered_dense`.
- `clang` on `PATH` when `ryo build` or `ryo run` produces an executable.
  Cross-target builds also require the target's headers, libraries, and linker.

## Build and Test

From the repository root:

```sh
cmake -S . -B build/Release -DCMAKE_BUILD_TYPE=Release
cmake --build build/Release --parallel
ctest --test-dir build/Release --output-on-failure
```

If CMake cannot locate LLVM, add
`-DLLVM_DIR=/path/to/llvm/lib/cmake/llvm` to the configuration command.
The compiler executable is `build/Release/bin/ryo` (`ryo.exe` on Windows).
For a development build, replace `Release` with `Debug` in the commands above.
Tests are enabled by default; pass `-DBUILD_TESTING=OFF` to configure without
them.

CTest runs the C++ internal API tests and invokes Python for every Ryo test.
`Tests/cases` contains all Ryo tests. Directly asserted `test` blocks use
`std/testing`; source comments describe diagnostics, process failures, CLI
output, and emitted IR. Ordinary test suites require only Ryo source files and
run at O0 and O3.
C++ tests cover compiler data structures, API ownership, and IR invariants.
See [Testing](Tests/README.md) for fixture conventions and targeted commands.

## Install

```sh
cmake --install build/Release --prefix /path/to/prefix
```

The install contains:

```text
<prefix>/bin/ryo
<prefix>/share/runtime/ryo_runtime.cpp
```

Keep this directory layout intact when distributing or moving the compiler.
For executable builds, `ryo` finds the runtime source relative to its own
location and compiles it for the selected target and optimization level.
There is no prebuilt host runtime library to install. `clang` and any target
SDK remain external toolchain requirements.

## Documentation

- [Syntax](docs/syntax.md) and [Semantics](docs/semantic.md) — the language reference.
- [Effect System](docs/effect-system.md) — operations, handlers, and continuations.
- [Defer](docs/defer.md) — saved calls, lexical scope exits, and abandonment.
- [Interfaces](docs/interfaces.md) — static contracts and explicit instances.
- [Allocation](docs/allocation.md) and [Pointers and Slices](docs/pointers-and-slices.md) — memory and storage.
- [Modules](docs/modules.md) and [Standard Library](docs/standard-library.md) — organizing and reusing code.
- [Testing](docs/testing.md) — test blocks and assertions.
- [Compiler Design](docs/compiler-design.md) and [Implementation Status](docs/implementation-status.md) — architecture and current progress.
