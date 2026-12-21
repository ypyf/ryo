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
  <a href="#formatting-through-an-effect-handler">Why Ryo</a> ·
  <a href="#formatting-through-an-effect-handler">Examples</a> ·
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

## Formatting through an effect handler

Formatting combines a compile-time parsed format string, static interface
dispatch, and a writer selected at the call site:

```ryo
import "std/fmt";
import "std/io";

type Point struct {
    x: i32,
    y: i32,
}

instance fmt.Display for Point {
    func write(self: Self) {
        fmt.format("({}, {})", self.x, self.y);
    }
}

func main() {
    fmt.format("position: {}\n", Point{x: 3, y: 4}) |> print;
}
```

The format string is parsed and type-checked at compile time. `fmt.format` writes through the `io.Writer` effect, allowing the caller to choose the output destination by providing a handler. Here, the built-in `print` function handles the writer operation and prints the formatted output. See [Formatting](docs/standard-library.md#stdfmt).

## Typed errors can cross effect handlers

The writer does not choose a failure policy. `FixedBuffer` raises a typed
error when full, and the caller turns that failure into a status while the
unfinished computation is abandoned:

```ryo
import "std/effects";
import "std/io";

type WriteStatus enum {
    Complete,
    Failed(io.BufferError),
}

func write_message() WriteStatus uses [io.Writer] {
    io.Writer.write_all("hello");
    io.Writer.write_all("!");
    return WriteStatus.Complete;
}

func main() {
    var storage: [5]u8;
    var buffer = io.FixedBuffer.new(storage[..]);
    status := write_message() |> &buffer catch {
        effects.Failure[io.BufferError].raise(err) => WriteStatus.Failed(err)
    };
}
```

The first write fills the buffer. The second raises `Failure[io.BufferError]`,
so `catch` produces `Failed(err)` and the function never reaches
`Complete`. A `control` handler can decide whether to resume and can run code
before or after the suspended computation. Effect rows have no runtime
representation, and handled operations lower to direct calls and control flow.
See [Effect System](docs/effect-system.md).

## Memory Allocation is an effect, too

The standard library defines an `Alloc` effect for byte-level allocation and release. The allocator is supplied by a handler.

This means allocation policy is a replaceable part of the computation's environment.

```ryo
type Alloc effect {
    alloc(size: usize, alignment: usize) *u8;
    free(pointer: *u8);
}
```

A handler implements the allocation contract. The standard library's `HeapAlloc` provides access to the process-wide heap allocator, but it is installed explicitly like any other handler. User-defined handlers can provide other allocation policies.

The typed `std/mem` API is built on top of these operations. It returns a
slice directly and raises `effects.Failure[mem.AllocationError]` if the typed
byte count overflows. A caller handles that failure with a `catch` boundary.

```text
std/mem.alloc[T](count)
          |
          v
      Alloc.alloc
          |
          v
    Alloc handler
          |
          v
  allocator implementation
```

Ryo does not insert heap allocation or release implicitly. Leaving a scope does not silently free an allocation.

You can build higher-level allocation policies on this foundation without making every value carry allocator machinery.

**Memory policy belongs to the program, not to hidden runtime conventions.**

See [Allocation](docs/allocation.md) and [Pointers and Slices](docs/pointers-and-slices.md).

## Cleanup without hidden ownership machinery

Explicit allocation needs explicit cleanup.

Ryo provides `defer` to register a call for execution when its lexical scope exits:

```ryo
func process() {
    resource := acquire();
    defer release(resource);

    use(resource);
}
```

Pending calls execute in last-in, first-out order when their scopes exit.

See [Defer](docs/defer.md).

## Compile-time computation

Ryo generics work with types, compile-time values, and argument packs. They can
describe data shapes, generate scalar calls from a pack, or make decisions by
inspecting a type.

An array's length can be part of a function's type and known without counting
at runtime:

```ryo
func element_count[T, N: usize](items: [N]T) usize {
    return N;
}
```

Compile-time values can also include fixed byte arrays, so a string literal's
contents and length can participate in a generic constant application:

```ryo
const byte_length(N: usize, text: [N]u8): usize = N;
const greeting_size = byte_length("hello"); // 5
```

Parameter packs let a function process any number of arguments while each
argument remains an ordinary value:

```ryo
func sum(args: ...i32) i32 {
    var result: i32 = 0;
    ...args |item| { result += item; }
    return result;
}

// sum(4, 8, 15) produces 27
```

A type pack can drive compile-time computation across a set of types:

```ryo
const total_size(...T): usize = {
    var result: usize = 0;
    ...T |Item| { result += sizeof(Item); }
    return result;
};

const header_size = total_size(u8, u16, u32); // 7 bytes
```

Generic constants can also match and decompose types. This one recognizes
fixed arrays and extracts both their length and element type:

```ryo
const storage_bytes(T): usize = {
    if T is [N]U {
        return N * sizeof(U);
    }
    return sizeof(T);
};

const packet_size = storage_bytes([16]u8); // 16 bytes
```

Tuple patterns can recursively inspect aggregate shape in the same way:

```ryo
const tuple_arity(T): usize = {
    if T is () { return 0; }
    if T is (Head, ...Tail) { return 1 + tuple_arity(Tail); }
    compile_error("expected a tuple");
};

const coordinates = tuple_arity((f32, f32, f32)); // 3
```

These generic constant applications are evaluated at compile time and produce
no runtime function. See [Generics](docs/generic-constants.md) and
[Type Predicates](docs/semantic.md#compile-time-type-predicates).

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
| Enums and pattern matching | [Syntax](docs/syntax.md#52-variant-construction-and-destructuring) |
| Scope cleanup | [Defer](docs/defer.md) |
| Memory allocation | [Allocation](docs/allocation.md) |
| Pointers and slices | [Pointers and Slices](docs/pointers-and-slices.md) |
| Static interfaces | [Interfaces](docs/interfaces.md) |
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
