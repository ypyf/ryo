# Conditional Compilation

All control structures follow the same
[selection rule](semantic.md#general-rule-for-control-structures).
The compiler parses every branch, checks the code retained by compile-time
selection, and preserves any decisions that depend on runtime values.

```ryo
import "std/sys";

if sys.target.os == "linux" {
    func platform_initialize() { linux_initialize(); }
} else if sys.target.os == "windows" {
    func platform_initialize() { win32_initialize(); }
} else if sys.target.os == "macos" && sys.target.arch == "arm64" {
    func platform_initialize() { apple_initialize(); }
} else {
    func platform_initialize() { generic_initialize(); }
}
```

At module scope, each reached condition must be a compile-time `bool`.
Only the selected platform implementation supplies declarations.

A selected import is visible throughout its source file. For example, a
field can use the platform type directly, even above the conditional import.

```ryo
import "std/sys";

type Resource struct { handle: platform.Handle, }

if sys.target.os == "windows" {
    import "windows" as platform;
} else {
    import "posix" as platform;
}
```

Here the choice depends only on `sys.target.os`. A separate condition can
query `sizeof(Resource)` once the import is available. Using that query to
choose the import itself would create a circular dependency.

In a function, constant and runtime conditions can occur in the same chain.

```ryo
func choose[N: usize](flag: bool) i32 {
    if N == 0 {
        compile_error("N must be positive");
    } else if 1 + 2 == 4 {
        return unavailable();
    } else if flag {
        return 1;
    } else {
        return 2;
    }
}
```

For `choose[1]`, only the runtime test of `flag` remains. The discarded call
to `unavailable` needs no declaration. Instantiating `choose[0]` reports
`N must be positive` during semantic checking.

A constant-false loop and unselected case bodies need only parse.

```ryo
func width[N: usize]() usize {
    while N == 0 { unavailable(); }
    switch N {
        case 1: return 8;
        case 2: return 16;
        case _: compile_error("unsupported width");
    }
}
```

For `width[2]`, the loop disappears and the function returns `16`.
For `width[3]`, the selected fallback reports `unsupported width`.
A loop with a constant-true condition still executes at runtime.

## Compilation environment

`std/sys` is a reserved, compiler-generated virtual standard module. Ordinary
qualified imports, aliases, and named imports apply. The compiler supplies its
interface before evaluating conditions that use it. It has no source file in
the standard library installation and introduces no runtime library or linker
dependency.

`sys.target` describes the target of the current compilation. Its fields are
read-only compile-time constants. String fields have type `[]const u8` and
support compile-time string equality. `pointer_width` has type `usize` and is
measured in bits.

| Property | Meaning |
| --- | --- |
| `os` | Target operating system |
| `arch` | Target CPU architecture |
| `abi` | Target ABI |
| `vendor` | Target vendor |
| `endianness` | `"little"` or `"big"` for a recognized architecture |
| `pointer_width` | Target pointer width in bits |

The compiler normalizes recognized target spellings, including versioned OS
names. For example, `aarch64` becomes `"arm64"`, `macosx15.0` becomes `"macos"`,
and a Windows GNU target uses ABI `"mingw"`. Linux Android targets use OS and ABI
`"android"`. Darwin-family targets without an explicit environment use ABI
`"darwin"`. WASI targets without an explicit environment use ABI `"wasi"`.
Absent identifiers become `"unknown"`. Additional identifiers are retained in
lowercase and are never silently replaced with a different known platform.
An unrecognized architecture has pointer width zero and byte order `"unknown"`.
These environment descriptions do not extend the backend's supported targets.

## Standard identifiers and enums

`std/target` is an ordinary physical standard library module. It defines `Arch`,
`Os`, `Abi`, and `Vendor` enums independently of the compilation environment.
Enum members use the standard library's initial-capital naming convention.
Each row below associates a string identifier with its enum member.

| Enum | Identifiers and members |
| --- | --- |
| `Arch` | `x86` / `X86`, `x86_64` / `X86_64`, `arm` / `Arm`, `arm64` / `Arm64`, `riscv32` / `Riscv32`, `riscv64` / `Riscv64`, `wasm32` / `Wasm32`, `wasm64` / `Wasm64`, `unknown` / `Unknown` |
| `Os` | `windows` / `Windows`, `linux` / `Linux`, `macos` / `Macos`, `ios` / `Ios`, `android` / `Android`, `freebsd` / `Freebsd`, `openbsd` / `Openbsd`, `netbsd` / `Netbsd`, `wasi` / `Wasi`, `unknown` / `Unknown` |
| `Abi` | `gnu` / `Gnu`, `musl` / `Musl`, `msvc` / `Msvc`, `mingw` / `Mingw`, `itanium` / `Itanium`, `darwin` / `Darwin`, `eabi` / `Eabi`, `eabihf` / `Eabihf`, `gnueabi` / `Gnueabi`, `gnueabihf` / `Gnueabihf`, `android` / `Android`, `wasi` / `Wasi`, `none` / `None`, `unknown` / `Unknown` |
| `Vendor` | `apple` / `Apple`, `pc` / `Pc`, `ibm` / `Ibm`, `nvidia` / `Nvidia`, `amd` / `Amd`, `intel` / `Intel`, `qualcomm` / `Qualcomm`, `samsung` / `Samsung`, `mediatek` / `Mediatek`, `broadcom` / `Broadcom`, `sifive` / `Sifive`, `unknown` / `Unknown` |

```ryo
import { Arch, Os } from "std/target";

func describe(architecture: Arch, operating_system: Os) {}
func main() { describe(Arch.Arm64, Os.Macos); }
```

## Command line

`--target` selects the target triple. Both argument forms are supported.

```sh
ryo compile . --target x86_64-unknown-linux-gnu
ryo compile . --target=x86_64-unknown-linux-gnu
```

The default is the current host target. The same selected triple drives the
compilation environment, frontend ABI choices, LLVM target and data layout,
and external toolchain invocations. Cross-compilation still requires the SDK,
runtime, and linker support described in [Toolchain](toolchain.md).
