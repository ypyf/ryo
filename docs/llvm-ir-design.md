# Ryo LLVM IR Design

LLVM lowering consumes only concrete MIR instances that have passed generic
analysis, type substitution, ABI preparation, and MIR verification. Generic
MIR templates never reach LLVM. LLVM lowering preserves MIR control flow and
source-language semantics; it does not perform monomorphization, infer types,
resolve names, or repeat semantic analysis. MIR structure and verification are
defined in [MIR Design](mir-design.md).

## 1. Target and Type Mapping

One target configuration is selected for a compiler invocation. The default is the host target. `--target=<triple>` selects an explicit target. Supported architectures are `aarch64` (arm64) and `x86_64` (x86-64), each for macOS, Windows, and Linux triples. Other architectures are rejected. LLVM `DataLayout` is obtained from the selected target machine and defines pointer widths, alignments, and aggregate layout. Fixed-width integer primitives use the signedness and width specified by their definitions. `bool` has two logical values. The target layout, LLVM representation, and literal storage rules for `string` are defined in [String and Byte Storage](string-and-byte-storage.md). `[]T` is a language-level slice type; its semantic model and source operations are defined in [Pointers and Slices](pointers-and-slices.md), while its backend representation is selected by the implementation. Every `Vec[T]` from `std/vec` is an owned aggregate containing a pointer, length, and capacity. The zero-tuple has no runtime payload. The complete ownership and validation rules are defined in [String and Byte Storage](string-and-byte-storage.md).

Pointer values use target pointers. `[]T` uses the backend-selected
representation described in [Pointers and Slices](pointers-and-slices.md); it is not required to have a
fixed LLVM layout.

Nonzero-sized objects have stable addresses while live. Zero-sized objects do
not require storage allocation; their nonzero, correctly aligned address may
be shared with other zero-sized objects. The compiler computes structure field
offsets and alignments from LLVM storage types.

Each concrete enum instance has one logical `EnumLayout` containing variant
identities, payload types, physical encodings, payload offsets and alignments,
and total size and alignment. The layout is
created after generic type arguments are substituted. Its physical encoding uses an explicit or packed
discriminant, a proven niche, or no stored discriminant when every consumer can
determine the active variant. The baseline encoding uses an explicit
discriminant. Each layout change preserves construction, copying, parameter
transfer, return, switch, and access semantics.

## 2. Internal Calling Convention

Ryo functions use a private internal calling convention. Calls do not cross a foreign ABI. ABI classification uses the selected target triple and LLVM `DataLayout`; Ryo does not promise ABI stability across targets or compiler versions. Scalar and pointer parameters and results use direct LLVM values when the target convention permits.

Small aggregates with a target size no greater than two machine words are
passed directly by value. Larger aggregates use caller-provided storage. Small
results use the target's direct LLVM return lowering; large results use a
caller-provided `sret` slot.

An enum parameter or result is classified using its target size, target LLVM
ABI, and `EnumLayout`. The compiler computes the classification once for each
instantiated enum and target and uses it consistently at function definitions
and call sites.

Arguments are evaluated from left to right. The callee establishes the result
before returning to the caller.

## 3. MIR Lowering

Each MIR block maps to an LLVM basic block, and each MIR edge maps to a branch or exception-handling edge. Address-free MIR values map to LLVM SSA values. MIR Slots map to entry-block allocas, Heap object fields, or enum payload storage according to their roots, projections, address-taking, and target layout. LLVM `mem2reg` and later optimization can promote eligible local storage.

Value transfer lowers to the representation copy required by the type. Enum
construction, tag tests, and access use the same `EnumLayout` mapping.

LLVM attributes are emitted only from verified MIR facts. Pointer
parameters receive no validity, alignment, dereferenceability, or alias
attributes without a source-level proof. Pointer equality lowers to an address
comparison and does not establish that either pointer can access an object.

Signed division and remainder use a checked lowering path. A zero divisor
transfers control to the language panic path before `sdiv` or `srem`. The
signed minimum value divided by `-1` is handled as the defined Ryo result
(`MIN` for division and `0` for remainder) without executing an LLVM operation
with that operand pair. This preserves Ryo's arithmetic rule without relying on
LLVM's poison-producing exceptional case.

A MIR print operation lowers to type-directed formatting. The selected concrete
type and its fields, active enum variant, or vector element type come from
verified MIR and target layout. The generated code formats in one pass into a
fixed-size buffer, writes full buffers as needed, appends a newline, and writes
the remaining bytes. After a failed write, it makes no further output calls.
The source-level contract is defined in [Print](print.md); the linked runtime
interface is defined in [Runtime](runtime.md).

The panic terminator lowers to a non-returning runtime abort call.

## 4. Runtime Calls

Generated code calls the functions defined in [Runtime](runtime.md). The
byte-level allocation lowering is specified in [Allocation](allocation.md);
slice construction and zero-sized element handling are specified in
[Pointers and Slices](pointers-and-slices.md).

## 5. LLVM Verification

LLVM verification runs after lowering and after each optimization pipeline. It checks LLVM structural validity; it does not replace MIR verification or source-language analysis. LLVM attributes and metadata cannot make an invalid MIR operation valid.

Optimizations preserve defined values, evaluation order, allocation-failure
and runtime-fatal behavior, panic-mode behavior, stable object addresses,
logical enum values, and valid pointer accesses.
Enum physical representation changes use one consistent `EnumLayout`
transformation. Permitted and forbidden transformations are defined in
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).
