# Toolchain Support

## First milestone

The initial bundled runtime profiles are `aarch64-apple-macos` and
`x86_64-apple-macos`. Both use the native macOS C ABI, target macOS 15 or later,
and link against the platform's `libSystem`. Runtime layout, versioning, and
selection are defined in [Runtime](runtime.md#build-and-link).

A macOS build installs both archives alongside a compiler for the configured
host architecture. This does not produce a universal compiler executable.
Pure Ryo builds use the installed runtime and Apple's linker through `xcrun`.
Xcode or Command Line Tools with a macOS SDK remain platform prerequisites.
C source inputs and custom native configurations require an external Clang
toolchain. The LLVM backend remains responsible only for target code generation.

Each parallel codegen unit owns an independent LLVM context, module, and target
machine. The optimizer and object emitter reuse those objects. Bitcode transfers
partitions out of the original shared context before parallel optimization.
Optimized units keep the complete LLVM pipeline for the selected optimization
level. Explicit mem2reg promotion runs only at O0 because optimized pipelines
already perform SROA and promotion.

Linux and Windows target emission is available, but bundled runtime publication
and native executable conformance remain future work. Their host builds retain
the existing external toolchain workflow. Cross-target object or IR emission
does not establish native executable support.

When the selected target architecture and operating system match the running
host, LLVM uses the detected host CPU for code generation. Targets for another
architecture or operating system use LLVM's generic CPU model. Host-target
artifacts may use instructions unavailable on older processors with the same
architecture, so deployments that require a wider CPU baseline should select
and validate an appropriate target configuration.

## Release validation

Each macOS architecture needs native execution validation of runtime behavior
and C interoperability. An archive that links for another architecture is only
a cross-linking result. Execution under translation is additional coverage.
The oldest supported OS must also be tested before claiming a release runs
there. The runtime's deployment version alone does not establish that the
compiler and its LLVM, GMP, or other dependencies support the same OS version.

Installation tests cover relocation, bundled runtime selection, all application
optimization levels, and the external C compiler boundary. Source-tree builds
must build the `ryo` target before running CTest. A distribution must keep its
`bin`, `lib`, and `share` directories together and supply the compiler's own
shared-library dependencies according to its build configuration.

Bundling the linker, SDK redistribution, compiler dependency packaging, toolchain
updates, and automatic cross-target installation are outside this milestone.
