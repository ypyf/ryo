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
  <a href="#a-different-way-to-control-computation">Why Ryo</a> ·
  <a href="#a-taste-of-ryo">Examples</a> ·
  <a href="#get-started">Get Started</a> ·
  <a href="#documentation">Documentation</a>
</p>

---

## Features

- **Algebraic Effects**
- **Static Effect Checking**
- **Explicit Memory Management**
- **Continuations without Heap Allocation**
- **Const Generics & Static Interfaces**
- **Algebraic Data Types & Pattern Matching**
- **Lexical Scope Cleanup**
- **Native Compilation**

Ryo is experimental and under active development. See [Implementation Status](docs/implementation-status.md) for what is implemented and what still needs verification.

## A taste of the language

A small Ryo program:

```ryo
import "std/testing";

type Point struct {
    x: f64,
    y: f64,
}

func squared_distance(p: Point) f64 {
    return p.x * p.x + p.y * p.y;
}

test "distance from origin" {
    origin := Point{x: 0, y: 0};
    point := Point{x: 3.0, y: 4.0};

    testing.expect_eq(0, squared_distance(origin));
    testing.expect_eq(25.0, squared_distance(point));
}
```

## A different way to control computation

An account deletion can ask for authorization without knowing how the decision
is made:

```ryo
type Authorization effect {
    allow(action: []const u8) bool;
}

func delete_account() bool uses [Authorization] {
    if Authorization.allow("delete account") {
        print("account deleted");
        return true;
    }

    print("request rejected");
    return false;
}
```

A normal `func` handler supplies the decision and automatically resumes the
computation:

```ryo
type Admin struct {}

effect Authorization for Admin {
    func allow(self: Admin, action: []const u8) bool {
        return true;
    }
}
```

A `control` handler can stop at the authorization point, so the deletion code
never runs:

```ryo
type LockedDown struct {}

effect Authorization for LockedDown {
    control allow(self: LockedDown, action: []const u8) {
        return false;
    }
}
```

Or it can resume the computation, then inspect the result:

```ryo
type AuditedAdmin struct {}

effect Authorization for AuditedAdmin {
    control allow(self: AuditedAdmin, action: []const u8) {
        result := resume(true);
        if result {
            print(action);
        }
        return result;
    }
}
```

The same function runs under each policy:

```ryo
func main() {
    delete_account() with Admin{};
    delete_account() with LockedDown{};
    delete_account() with AuditedAdmin{};
}
```

`func` handlers automatically resume with the operation result. `control`
handlers decide whether to resume and can run code before or after the
suspended computation. A handler is an ordinary value installed in a lexical
`with` scope; the effect model needs no runtime effect registry or garbage
collector.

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

The typed `std/mem` API is built on top of these operations:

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

## Generics, enums, and pattern matching

Ryo's generic system allows compile-time values to participate in types.

For example, array length can be part of a generic function's signature:

```ryo
import "std/testing";

func length[T, N: usize](items: [N]T) usize {
    return N;
}

test "array lengths are part of their types" {
    values := [_]i64{10, 20, 30};
    testing.expect_eq(3, length(values));
}
```

`length` works for any element type and any array length. The length is known from the array's type; no runtime counting is needed.

Generic constants extend this to recursive compile-time computation:

```ryo
const fibonacci[n: i32]: i32 = {
    if n <= 1 { return n; }
    return fibonacci[n - 1] + fibonacci[n - 2];
};

const fib = fibonacci[10]; // 55, evaluated at compile time
```

Each application evaluates the body with concrete generic arguments. Results
are cached for repeated applications, and no runtime function is generated.
See [Generic Constants](docs/generic-constants.md).

Ryo's enums are algebraic data types. `switch` matches their variants and
must cover every case:

```ryo
type Rectangle struct {
    width: i64,
    height: i64,
}

type Shape enum {
    Circle(i64),
    Rectangle(Rectangle),
}

func measure(shape: Shape) i64 {
    switch shape {
    case Shape.Circle(radius):
        return radius * radius;
    case Shape.Rectangle(rect):
        return rect.width * rect.height;
    }
}
```

## Get started

### Requirements

- CMake 3.28 or newer.
- A C++23 compiler.
- LLVM with AArch64 and X86 targets enabled.
- Python 3.9 or newer when building tests.
- `clang` on `PATH` for executable builds and runs.
- Network access during the first CMake configuration to fetch `unordered_dense`.

### Build

From the repository root:

```bash
cmake -S . -B build/Release -DCMAKE_BUILD_TYPE=Release
cmake --build build/Release --parallel
ctest --test-dir build/Release --output-on-failure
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

Ryo is experimental software under active development.

The repository contains a working compiler, standard library, runtime integration, and test suite. However, implementation of a language feature does not automatically mean every aspect of its specification has been fully verified.

Some areas of the design are still being implemented or validated. In particular, see the implementation-status document for the current limitations around effect abandonment, continuation verification, pointer provenance, and unsafe checking.

Please treat the specifications as the design contract and the implementation-status document as the source of truth for current compiler coverage.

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
