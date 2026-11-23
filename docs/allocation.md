# Ryo Allocation

Ryo exposes explicit memory allocation through the predeclared `Alloc` effect.
The effect is a byte-level protocol. Type-aware allocation is provided by the
core `allocate` and `deallocate` functions, whose slice contract is defined in
[Pointers and Slices](pointers-and-slices.md).

Ryo does not insert heap allocation or release implicitly.

## Alloc Effect

```ryo
type Alloc effect {
    alloc(size usize, alignment usize) *u8
    free(pointer *u8)
}
```

`Alloc.alloc` accepts a strictly positive byte count. Passing `size == 0` is
undefined behavior. `alignment` must be a power of two; any other alignment is
undefined behavior. On success, `alloc` returns the base address of a live
region containing at least `size` bytes and aligned to `alignment`.

`Alloc.free` accepts only the original base pointer returned by the same
underlying allocator instance. Passing a foreign pointer, a non-base pointer,
or a pointer that has already been freed is undefined behavior. A pointer may
be copied or returned; copying it does not copy the region or create another
valid release operation. Leaking a region is permitted. Ryo does not insert a
release when a pointer leaves a function or handler.

The effect does not define zero-allocation pointers, element counts, type
layouts, or overflow handling. Those are properties of the core wrappers.

## Core Allocation API

The core environment exports these generic functions:

```ryo
func allocate[T](count usize) Result[[]T, AllocationError] uses [Alloc]
func deallocate[T](items []T) uses [Alloc]
```

These are ordinary generic library functions. Their behavior is expressed by
the source-level slice and `Alloc` operations below; the compiler does not
special-case either function name.

`AllocationError` contains `Overflow`, which indicates that the requested
`size_of(T) * count` cannot be represented by `usize`. `allocate` reports this
case as `Result.Err(AllocationError.Overflow)` and does not perform an
allocation. The caller chooses whether to propagate, recover, or panic from
the error.

`checked_mul(a, b)` is a core arithmetic operation with result type
`Result[usize, ()]`. `Result.Ok(value)` contains the product; `Result.Err(())`
indicates that the product is outside the `usize` range. `allocate` converts
that error to `AllocationError.Overflow`.

The wrapper has three cases:

1. If `count == 0`, it returns an empty `[]T` value with logical length zero
   and does not invoke `Alloc`.
2. If `size_of(T) == 0` and `count > 0`, it returns `Result.Ok` containing a
   `[]T` value of logical length `count`. It does not invoke `Alloc`; its
   pointer may be null and is never dereferenced.
3. Otherwise it checks `size_of(T) * count` with checked multiplication. On
   success it invokes `Alloc.alloc(size, align_of(T))` and returns a `[]T`
   view over the resulting region with logical length `count`.

The returned view uses the slice-construction conversion defined in
[Pointers and Slices](pointers-and-slices.md). `deallocate` returns immediately when `items.len == 0`
or `size_of(T) == 0`; otherwise it passes the slice pointer to `Alloc.free`.
The caller must select the same underlying `Alloc` handler instance that
provided the allocation. A slice carries no allocator identity, so the wrapper
cannot verify this match. The pointer must be the original allocation base;
the slice length is not an allocation-size token and is not passed to
`Alloc.free`.

## Handlers

Every `Alloc` handler implements the byte-level operations above. A handler
must reject or otherwise make undefined any zero-size request and any
non-power-of-two alignment. It may forward valid requests to an enclosing
allocator:

```ryo
type Forward struct {}

handler (Forward) {
    alloc(size usize, alignment usize) {
        ptr := Alloc.alloc(size, alignment)
        return resume(ptr)
    }

    free(pointer *u8) {
        Alloc.free(pointer)
        return resume()
    }
}
```

`HeapAlloc` is a predeclared handler value for the process-wide default heap
allocator. It obeys the same `Alloc` contract as a user handler. For a valid
request it calls the runtime allocator with the requested byte count and
alignment. Allocation failure is runtime-fatal termination and does not resume
the operation. The runtime allocator is never called by the core wrappers for
an empty slice or a zero-sized element type.

## Runtime ABI

For a valid nonzero request, the default handler lowers to:

```text
ryo_alloc(byte_count: u64, alignment: u64) -> ptr
ryo_release(pointer: ptr) -> ()
```

The source-level `usize` values are converted to the target runtime ABI. There
is no runtime type lookup or allocation registry. Generic monomorphization,
layout calculation, and checked multiplication belong to the core wrappers;
the effect handler receives only bytes and alignment.

## Undefined Behavior And Termination

The following allocation operations are undefined behavior:

- calling `Alloc.alloc` with `size == 0`;
- calling `Alloc.alloc` with a non-power-of-two alignment;
- freeing a pointer with the wrong allocator instance;
- freeing a non-base pointer or freeing a nonzero allocation twice; and
- accessing storage after it has been released.

Overflow in the core `allocate` wrapper is not undefined behavior. It produces
`Result.Err(AllocationError.Overflow)` and does not call `Alloc`.

Failure of a valid nonzero allocation is runtime-fatal termination. The
runtime terminates without resuming the operation. The runtime does not
perform implicit cleanup for the failed operation.
