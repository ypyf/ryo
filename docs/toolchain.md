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

For Linux targets the LLVM module and every target machine use
position-independent code. This applies to standalone objects and to
each parallel code generation unit so the system linker can build a PIE.
The linker retains the toolchain's default executable policy.
Linux executable links include `libdl` for native symbol lookup and `libm`
for floating-point operations such as remainder.

## Parallel code generation

Dev, test and release builds share the same lowering and partitioning rules.
Honor the selected [build profile](modules.md#compilation-units) and CLI
overrides. Keep local IR names for textual LLVM output. Object emission may
discard local names while preserving linkage names and requested debug data.

1. Finalize [module storage](compiler-design.md#llvm-storage-representation)
   and verify the module. Before splitting, honor always-inline requests.
   At optimized levels, run the LLVM inliner with all definitions available,
   including direct calls exposed by provider specialization. This decision
   is independent of the presence of inline hints. Order functions by
   decreasing instruction count and distribute them round-robin. Bound the
   unit count by the number of function definitions.
2. Run `StripDeadPrototypesPass` on each partition before serialization.
   Preserve referenced imports. Submit each partition as soon as its bitcode
   is ready. Only serialized bitcode crosses LLVM context boundaries.
3. Give each unit its own LLVM context, module and target machine with the
   selected target settings. Verify the unit before and after the full LLVM
   pipeline for its optimization level. Run explicit mem2reg only at O0.
   Optimized pipelines already perform SROA and promotion.
4. Collect diagnostics and results in partition order. For executable builds,
   emit each object on the worker using the same target machine. For single
   object output, link the optimized bitcode in one context and verify the
   combined module before emission. Textual LLVM output bypasses partitioning.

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
