# Ryo LLVM IR Design

LLVM lowering consumes only concrete MIR instances that have passed generic
analysis, type substitution, concrete cleanup, Drop-glue, ABI preparation, and
MIR verification. Generic MIR templates never reach LLVM. LLVM lowering
preserves MIR control flow and source-language semantics; it does not perform
monomorphization, infer types, resolve names, or repeat Owner, Borrow, or Drop
analysis. MIR structure and verification are defined in [MIR Design](mir-design.md).

## 1. Target and Type Mapping

One target configuration is selected for a compiler invocation. The default is the host target. `--target=<triple>` selects an explicit target. Supported architectures are `aarch64` (arm64) and `x86_64` (x86-64), each for macOS, Windows, and Linux triples. Other architectures are rejected. LLVM `DataLayout` is obtained from the selected target machine and defines pointer widths, alignments, and aggregate layout. Fixed-width integer primitives use the signedness and width specified by their definitions. `bool` has two logical values. The target layout, LLVM representation, and literal storage rules for `string` are defined in [String and Byte Storage](string-and-byte-storage.md). Every `Vec[T]` is an owned aggregate containing a pointer, length, and capacity. The zero-tuple has no runtime payload. The complete ownership and validation rules are defined in [String and Byte Storage](string-and-byte-storage.md).

Raw pointers, Borrow values, and Owned Heap handles use target pointers. Borrow dependency metadata is compile-time-only and is not stored in runtime values.

Nonzero-sized Heap structures have stable addresses. Zero-sized objects do not require storage allocation; their nonzero, correctly aligned address may be shared with other zero-sized objects. An Owner's logical identity is maintained by MIR ownership state and is not derived from a zero-sized object's pointer. The compiler computes structure field offsets and alignments from LLVM storage types. A generated type-specific destruction function invokes user Drop, destroys Owned fields in reverse declaration order, then calls runtime `release(ptr)` only for nonzero storage.

Each concrete enum instance has one logical `EnumLayout` containing variant
identities, payload types, physical encodings, payload offsets and alignments,
total size and alignment, and its generated destruction entry. The layout is
created after generic type arguments are substituted and is not part of the
generic Owner/Borrow proof. Its physical encoding uses an explicit or packed
discriminant, a proven niche, or no stored discriminant when every consumer can
determine the active variant. The baseline encoding uses an explicit
discriminant. Each layout change preserves construction, copying, Move,
parameter transfer, return, switch, and destruction semantics.

## 2. Internal Calling Convention

Ryo functions use a private internal calling convention. Calls do not cross a foreign ABI. ABI classification uses the selected target triple and LLVM `DataLayout`; Ryo does not promise ABI stability across targets or compiler versions. Scalar and pointer parameters and results use direct LLVM values when the target convention permits.

Copy aggregates with a target size no greater than two machine words are passed directly by value. Larger Copy parameters use LLVM `byval` storage. Owned parameters use writable pointers and transfer ownership to the callee. `&T` parameters use read-only pointers. `&mut T` parameters use exclusive pointers and may carry LLVM `noalias` when the verified Borrow facts prove exclusivity. Small Copy results use the target's direct LLVM return lowering. Large Copy results and Owned results use a caller-provided `sret` slot. The caller owns an `sret` result only after normal return.

An enum parameter or result is classified using its Copy/Owned property, target size, target LLVM ABI, and `EnumLayout`. Copy enums follow the Copy aggregate rules above. Move-only and Owned enum parameters use writable pointers and transfer ownership. Large and Owned enum results use a hidden `sret` pointer. The compiler computes the classification once for each instantiated enum and target and uses it consistently at function definitions and call sites.

Arguments are evaluated from left to right. An Owned argument transfers to the callee at its parameter position. The caller cleans values that were not transferred. The callee establishes the result before caller cleanup. Borrow dependency summaries do not change the LLVM signature.

## 3. MIR Lowering

Each MIR block maps to an LLVM basic block, and each MIR edge maps to a branch or exception-handling edge. Address-free MIR values map to LLVM SSA values. MIR Slots map to entry-block allocas, Heap object fields, or enum payload storage according to their roots, projections, address-taking, and target layout. LLVM `mem2reg` and later optimization can promote eligible local storage.

Move lowers to the representation copy or pointer transfer required by the type; the MIR source state is already invalidated by analysis. Drop and cleanup instructions lower to generated destruction calls and release calls in MIR order. Enum construction, tag tests, and destruction use the same `EnumLayout` mapping.

LLVM attributes are emitted only from verified MIR facts. Proven Borrow exclusivity may justify `noalias` attributes. Raw-pointer parameters receive no validity or alias attributes without a proof.

Signed division and remainder use a checked lowering path. A zero divisor
transfers control to the language panic path before `sdiv` or `srem`. The
signed minimum value divided by `-1` is handled as the defined Ryo result
(`MIN` for division and `0` for remainder) without executing an LLVM operation
with that operand pair. This preserves Ryo's arithmetic rule without relying on
LLVM's poison-producing exceptional case.

A MIR print operation lowers to type-directed writes. The selected concrete
type and its fields, active enum variant, or vector element type come from
verified MIR and target layout. The generated code recursively formats values
and stops writing when the runtime reports failure.
The runtime writes bytes to standard output but has no Ryo type reflection or
format dispatch. The source-level contract is defined in [Print](print.md).

In `abort` mode, a panic terminator lowers to a non-returning runtime abort call and executes no pending cleanup. The LLVM lowering contract covers abort mode. Unwind-mode panic remains represented by the MIR panic and cleanup model and has no LLVM lowering contract.

## 4. Runtime ABI

The runtime storage interface is:

```text
alloc(size, align) -> ptr
release(ptr)
```

`alloc` returns suitably aligned raw storage for a nonzero size or enters the
runtime-fatal allocation-failure path, which performs no cleanup. A zero-size
request is not sent to the runtime allocator. LLVM lowering creates a private,
nonzero integer-to-pointer sentinel whose address equals the required ZST
alignment; these addresses are correctly aligned and may be shared by multiple
zero-sized objects. The sentinel is never dereferenced or released as storage.
The runtime allocator treats a zero-size request as an invalid internal call.
The observability of
allocation success and failure, including allocations whose result is unused,
is defined in [Undefined Behavior and Optimization](undefined-behavior-and-optimization.md#23-drop-and-allocation).
LLVM lowering and optimization follow that rule. `release` releases raw
storage and never invokes Drop. Compiler-generated destruction functions
perform user Drop, field destruction, and storage release in that order; a
zero-sized object has no storage release.

The runtime output interface is:

```text
write_stdout(bytes, length) -> bool
```

The runtime attempts to write all `length` bytes and retries partial writes.
It returns `true` after a complete write and `false` after a failure. A write
failure does not roll back bytes already written; `print` ignores the result
and returns `()` as defined in [Print](print.md).

## 5. LLVM Verification

LLVM verification runs after lowering and after each optimization pipeline. It checks LLVM structural validity; it does not replace MIR verification or source-language analysis. LLVM attributes and metadata cannot make an invalid MIR operation valid.

Optimizations preserve defined values, evaluation order, allocation-failure and runtime-fatal behavior, panic-mode behavior, cleanup execution, user Drop count and order, reverse field destruction, stable object addresses, logical enum values, and valid Borrow and raw-pointer accesses. Enum physical representation changes use one consistent `EnumLayout` transformation. Permitted and forbidden transformations are defined in [Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).
