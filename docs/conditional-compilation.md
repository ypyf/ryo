# Conditional Compilation

The semantics of `compile_if` are defined in
[Language Semantics](semantic.md#conditional-compilation).

```ryo
import "std/sys";

compile_if sys.target.os == "linux" {
    func platform_initialize() { linux_initialize(); }
} else if sys.target.os == "windows" {
    func platform_initialize() { win32_initialize(); }
} else if sys.target.os == "macos" && sys.target.arch == "arm64" {
    func platform_initialize() { apple_initialize(); }
} else {
    func platform_initialize() { generic_initialize(); }
}
```

The initialization functions in this example are supplied by the selected
platform implementation. Function declarations use Ryo's existing `func` keyword.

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
