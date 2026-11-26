# Ryo

Ryo is a compiler for the Ryo programming language. It lowers source files
through HIR and MIR to LLVM, then produces LLVM IR, an object file, or an
executable.

## Requirements

- CMake 3.28 or newer and a C++23 compiler.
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

For compiler commands and options, see `ryo --help`,
[Modules](docs/modules.md), and [Compiler Design](docs/compiler-design.md).
The standard library modules are described in the
[Standard Library](docs/standard-library.md) specification.
