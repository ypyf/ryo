# Ryo

<p align="center">
  <strong>Make control explicit. Keep memory yours.</strong>
</p>

<p align="center">
  A native systems programming language built around algebraic effects,
  explicit memory management, and compile-time generics.
</p>

<p align="center">
  <a href="#features">Features</a> ·
  <a href="#hello-world">Hello World</a> ·
  <a href="#get-started">Get Started</a> ·
  <a href="#documentation">Documentation</a>
</p>

---

## Features

- **Algebraic effects** let computations declare what they need while callers
  choose how those operations are handled, with requirements checked statically.
- **Typed errors and resumable control** let handlers recover, inspect a
  suspended computation, or abandon the work that follows a failure.
- **Explicit memory management** keeps allocation policy visible and cleanup
  tied to lexical scope with `defer`.
- **Compile-time generics, static interfaces, and algebraic data types** make
  reusable abstractions and exhaustive pattern matching available to native code.
- **Native compilation and C interoperability** bring these abstractions to
  systems programming.

## Hello World

```ryo
import "std/fmt";
import "std/iter";
import "std/io";

type Point struct {
    x: i32,
    y: i32,
}

instance fmt.Display for Point {
    func format(self: Self, f: *fmt.Formatter) uses {io.Writer} {
        fmt.write(f, "({}, {})", self.x, self.y);
    }
}

func write_point_line(value: Point) uses {io.Writer} {
    var formatter = fmt.Formatter.new();
    fmt.write(&formatter, "{}\n", value);
}

func main() {
    let values = [_]Point {
        Point{x: 1, y: 2},
        Point{x: 3, y: 4},
        Point{x: 5, y: 6},
    };

    file := io.File.open("output.txt", io.FileMode.Write) catch _ => {
        fmt.print("File open failed.\n");
        return;
    };
    defer file.close();

    values.iterate()
        |> (v) -> iter.Yield.emit(Point{x: v.x * 2, y: v.y * 2})
        |> write_point_line
        |> file;
}
```

output.txt:

```txt
(2, 4)
(6, 8)
(10, 12)
```

## Get started

### Requirements

- CMake 3.28 or newer.
- A C++23 compiler.
- LLVM with AArch64 and X86 targets enabled.
- Python 3.9 or newer when building tests.
- On macOS, Xcode or Command Line Tools with a macOS SDK for executable builds.
  Pure Ryo projects use the bundled AArch64 or x86-64 runtime and Apple's linker.
  C sources, custom sysroots, and other native link configuration require `clang`
  on `PATH`.
- On other hosts, `clang` and a target toolchain for executable builds.
- Network access during the first CMake configuration to fetch `unordered_dense`.

### Build

From the repository root:

```bash
cmake -S . -B build/Release -DCMAKE_BUILD_TYPE=Release
cmake --build build/Release --parallel
ctest --test-dir build/Release -j 8 --output-on-failure
```

If CMake cannot locate LLVM, specify its installation:

```bash
cmake -S . -B build/Release \
  -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_DIR=/path/to/llvm/lib/cmake/llvm
```

The compiler executable is:

```text
build/Release/bin/ryo
```

### Install

```bash
cmake --install build/Release --prefix /path/to/ryo
```

Keep the installed `bin`, `lib`, and `share` directories together when moving
an installation. macOS installs include both runtime archives targeting macOS
15 or later. Building the compiler itself still requires the development
dependencies above. Compiler shared-library dependencies are determined by the
build and are not bundled by this install command.

See [Toolchain support](docs/toolchain.md) for target coverage and remaining
platform dependencies.

### Run a program

Put the compiler's `bin` directory on your `PATH`.

Save a Ryo program as `main.ryo`, then:

```bash
ryo run
```

To run a project from another directory:

```bash
ryo run path/to/project
```

The selected directory is the project root for `ryo.toml` and all ordinary
imports. Without a directory argument, the current directory is the project
root. Configuration is not searched in parent directories.

Build a native executable:

```bash
ryo build
```

Run the test blocks in your project:

```bash
ryo test
```

Use `ryo --help` to see available commands and options.

## Documentation

The language is specified in focused documents:

| Topic | Document |
|---|---|
| Syntax | [Syntax](docs/syntax.md) |
| Type system | [Semantics](docs/semantic.md) |
| Value semantics and parameter passing | [Value Semantics](docs/value-semantics.md) |
| Compile-time values and generics | [Constants](docs/constants.md) |
| Algebraic effects | [Effect System](docs/effect-system.md) |
| Iteration | [Iteration](docs/iteration.md) |
| Memory allocation | [Allocation](docs/allocation.md) |
| Scope cleanup | [Defer](docs/defer.md) |
| Pointers and slices | [Pointers and Slices](docs/pointers-and-slices.md) |
| Alignment and `align_cast` | [Ryo Alignment](docs/alignment.md) |
| Interfaces | [Interfaces](docs/interfaces.md) |
| Enums and pattern matching | [Syntax](docs/syntax.md#52-variant-construction-and-destructuring) |
| C libraries and callbacks | [C Interoperability](docs/c-interop.md) |
| Standard library | [Standard Library](docs/standard-library.md) |
| Modules | [Modules](docs/modules.md) |
| Testing | [Testing](docs/testing.md) |
| Compiler architecture | [Compiler Design](docs/compiler-design.md) |
| Implementation coverage | [Implementation Status](docs/implementation-status.md) |

## Project status

Ryo is experimental and under active development. The specifications describe
the language design, while [Implementation Status](docs/implementation-status.md)
tracks compiler coverage and current limitations.

## Contributing

Ryo is an open project exploring a different way to build native software.

Contributions, experiments, bug reports, design discussions, and thoughtful criticism are welcome.

If you are interested in:

- Algebraic effects and compiler implementation;
- Explicit memory management and allocator design;
- Generic programming and static interfaces;
- Native code generation and ABI design;

take a look at the specifications and implementation roadmap, then open an issue or pull request.

## License

Ryo is licensed under either of the following licenses, at your option:

- MIT License ([LICENSE-MIT](LICENSE-MIT))
- Apache License, Version 2.0 ([LICENSE-APACHE](LICENSE-APACHE))
