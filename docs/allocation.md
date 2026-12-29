# Ryo Allocation

This document defines the allocation and release contracts of
[`std/mem`](standard-library.md#stdmem). The standard library document lists
its exported declarations; this document specifies valid requests, storage
lifetimes, API behavior, and handler obligations. Slice construction and
access rules are defined in [Pointers and Slices](pointers-and-slices.md).

Explicit allocation uses the `Alloc` effect. Non-escaping closures use stack
storage independently of `Alloc`. See [Closure storage](runtime.md#closure-storage).

## Alloc Effect

The [`std/mem.Alloc`](standard-library.md#stdmem) effect provides byte-level
allocation and release operations.

`Alloc.alloc` requires a strictly positive byte count and a nonzero
power-of-two alignment. Passing `size == 0`, `alignment == 0`, or an alignment
that is not a power of two is undefined behavior (UB). On success, it returns
the base address of a live region containing at least `size` bytes and aligned
to `alignment`. Typed allocation through `mem.alloc[T]` supplies `alignof(T)`
for a nonzero-sized `T`, which is the same as
the allocation's alignment guarantee for the returned element pointers.

`Alloc.free` requires the original base pointer of a live allocation returned
by the same underlying allocator instance. The following calls are UB:

- passing a null pointer;
- passing a pointer not returned by that allocator, including a pointer to
  stack or static storage or an allocation from another allocator;
- passing an interior pointer rather than the original allocation base;
- releasing an allocation that has already been released.

Accessing storage after release is UB under
[Invalid Pointer Access](undefined-behavior-and-optimization.md#31-invalid-pointer-access).
The meaning of UB and the compiler's obligations are defined in
[Behavior Categories](undefined-behavior-and-optimization.md#1-behavior-categories);
these allocation violations are included by
[Invalid Allocation and Release](undefined-behavior-and-optimization.md#34-invalid-allocation-and-release).

A pointer may be copied or returned; copying it does not copy the region or
create another valid release operation. Leaking a region is permitted. Ryo
does not insert a release when a pointer leaves a function or handler.

The effect contract applies to byte-level operations. Zero-count requests,
zero-sized element types, type layouts, and size overflow are defined by the
standard library allocation API.

## Standard Library Allocation API

The [`std/mem.alloc` and `std/mem.free`](standard-library.md#stdmem) functions
provide type-aware allocation and release through the `Alloc` effect.

`alloc[T](count)` returns a slice directly. Its two effects have different
roles. `Alloc` supplies storage, while `Failure[AllocationError]` lets the
caller handle or propagate a size overflow. Installing `HeapAlloc` handles
only `Alloc`. Heap exhaustion follows the [runtime contract](runtime.md#allocation).

1. If `count == 0`, the result is an empty slice and no allocation occurs.
2. If `sizeof(T) == 0`, the slice has logical length `count` and needs no
   storage. Its pointer may be null.
3. Otherwise, if `sizeof(T) * count` exceeds `usize`, the function raises
   `Failure[AllocationError].raise(AllocationError.Overflow)` before invoking
   the allocator. On success it calls `Alloc.alloc(size, alignof(T))`,
   uses `align_cast` to obtain a `*T` at the returned address and returns
   a slice of length `count` over the new region.

A caller can handle overflow at the allocation boundary and use the returned
slice directly on success.

```ryo
import "std/mem";
import { Failure } from "std/effects";

func try_buffer(count: usize) bool {
    return {
        let buffer = mem.alloc[u64](count);
        mem.free(buffer);
        true;
    } |> mem.HeapAlloc{} catch Failure.raise(_) => false;
}
```

The returned view uses the slice-construction conversion defined in
[Pointers and Slices](pointers-and-slices.md). `free` returns immediately
when `items.len == 0` or `sizeof(T) == 0`; otherwise it passes the slice
pointer to `Alloc.free`.
The caller must select the same underlying `Alloc` handler instance that
provided the allocation. A slice does not record allocator identity or the
original allocation size, so it cannot verify this match. The pointer passed
to `free` must be the original allocation base.

## Handlers

Every `Alloc` handler implements the byte-level operations above. A handler
must satisfy their contracts for valid requests. Invalid requests have the
behavior specified in [Invalid Allocation and Release](undefined-behavior-and-optimization.md#34-invalid-allocation-and-release);
a handler is not required to diagnose them. It may forward valid requests to
an enclosing allocator:

```ryo
type Forward struct {}

instance Alloc for Forward {
    func alloc(self: Forward, size: usize, alignment: usize) *u8 uses {Alloc} {
        return Alloc.alloc(size, alignment);
    }

    func free(self: Forward, pointer: *u8) uses {Alloc} {
        Alloc.free(pointer);
    }
}
```

`HeapAlloc` is the standard library handler for the process-wide default heap
allocator. It obeys the same `Alloc` contract as a user handler. Its native ABI
is defined in [Runtime: ABI](runtime.md#abi). Allocation-failure and
termination guarantees are defined in
[Runtime: Allocation](runtime.md#allocation) and
[Runtime: Termination](runtime.md#termination).
