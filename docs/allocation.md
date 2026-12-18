# Ryo Allocation

This document defines the allocation and release contracts of
[`std/mem`](standard-library.md#stdmem). The standard library document lists
its exported declarations; this document specifies valid requests, storage
lifetimes, wrapper behavior, and handler obligations. Slice construction and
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
to `alignment`.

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

The effect does not define zero-allocation pointers, element counts, type
layouts, or overflow handling. Those are properties of the standard library
wrappers.

## Standard Library Allocation API

The [`std/mem.alloc` and `std/mem.free`](standard-library.md#stdmem) functions
provide type-aware allocation and release. They are ordinary generic library
functions implemented through slice and `Alloc` operations; the compiler does
not special-case either function name.

`AllocationError` contains `Overflow`, which indicates that the requested
`sizeof(T) * count` cannot be represented by `usize`. `alloc` reports this
case as `result.Result.Err(AllocationError.Overflow)` and does not perform an
allocation. The caller chooses whether to propagate, recover, or panic from
the error.

The wrapper has three cases:

1. If `count == 0`, it returns an empty `[]T` value with logical length zero
   and does not invoke `Alloc`.
2. If `sizeof(T) == 0` and `count > 0`, it returns `result.Result.Ok` containing a
   `[]T` value of logical length `count`. It does not invoke `Alloc`; its
   pointer may be null and is never dereferenced.
3. Otherwise it checks whether `sizeof(T) * count` is representable by
   `usize`. If not, it returns `result.Result.Err(AllocationError.Overflow)` without
   invoking `Alloc`. On success it invokes `Alloc.alloc(size, alignof(T))`
   and returns a `[]T` view over the resulting region with logical length
   `count`.

The returned view uses the slice-construction conversion defined in
[Pointers and Slices](pointers-and-slices.md). `free` returns immediately
when `items.len == 0` or `sizeof(T) == 0`; otherwise it passes the slice
pointer to `Alloc.free`.
The caller must select the same underlying `Alloc` handler instance that
provided the allocation. A slice carries no allocator identity, so the wrapper
cannot verify this match. The pointer must be the original allocation base;
the slice length is not an allocation-size token and is not passed to
`Alloc.free`.

## Handlers

Every `Alloc` handler implements the byte-level operations above. A handler
must satisfy their contracts for valid requests. Invalid requests have the
behavior specified in [Invalid Allocation and Release](undefined-behavior-and-optimization.md#34-invalid-allocation-and-release);
a handler is not required to diagnose them. It may forward valid requests to
an enclosing allocator:

```ryo
type Forward struct {}

effect Alloc for Forward {
    func alloc(self: Forward, size: usize, alignment: usize) *u8 uses [Alloc] {
        return Alloc.alloc(size, alignment);
    }

    func free(self: Forward, pointer: *u8) uses [Alloc] {
        Alloc.free(pointer);
    }
}
```

`HeapAlloc` is the standard library handler type for the process-wide default
heap allocator. It obeys the same `Alloc` contract as a user handler. For a valid
request it calls the runtime allocator with the requested byte count and
alignment. The native ABI is defined in [Runtime: ABI](runtime.md#abi).
Its allocation-failure and termination guarantees are defined in
[Runtime: Allocation](runtime.md#allocation) and
[Runtime: Termination](runtime.md#termination).
