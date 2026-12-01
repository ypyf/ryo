# Ryo Allocation

Ryo exposes explicit memory allocation through the standard library
`Alloc` effect.
The effect is a byte-level protocol. Type-aware allocation is provided by the
standard library `alloc` and `free` functions, whose slice contract is defined in
[Pointers and Slices](pointers-and-slices.md).

These declarations are exported by `std/mem`; source code using them imports
that module and may refer to its declarations through the `mem` qualifier.
`import { alloc, AllocationError } from "std/mem"` binds selected declarations
directly; it does not create `mem`. A separate qualified import is required
when a source file uses `mem.alloc` or another `mem`-qualified name.

Ryo does not insert heap allocation or release implicitly.

## Alloc Effect

```ryo
type Alloc effect {
    alloc(size usize, alignment usize) *u8;
    free(pointer *u8);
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
layouts, or overflow handling. Those are properties of the standard library
wrappers.

## Standard Library Allocation API

The standard library provides these generic functions:

```ryo
func alloc[T](count usize) result.Result[[]T, AllocationError] uses [Alloc];
func free[T](items []T) uses [Alloc];
```

The `std/mem` module imports `std/result` for the return type.

These are ordinary generic library functions. Their behavior is expressed by
the source-level slice and `Alloc` operations below; the compiler does not
special-case either function name.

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
must reject or otherwise make undefined any zero-size request and any
non-power-of-two alignment. It may forward valid requests to an enclosing
allocator:

```ryo
type Forward struct {}

effect Alloc for Forward {
    func alloc(self Forward, size usize, alignment usize) *u8 uses [Alloc] {
        return Alloc.alloc(size, alignment);
    }

    func free(self Forward, pointer *u8) uses [Alloc] {
        Alloc.free(pointer);
    }
}
```

`HeapAlloc` is the standard library handler type for the process-wide default
heap allocator. It obeys the same `Alloc` contract as a user handler. For a valid
request it calls the runtime allocator with the requested byte count and
alignment. Allocation failure is runtime-fatal termination and does not resume
the operation. The runtime allocator is never called by the standard library wrappers for
an empty slice or a zero-sized element type.

## Runtime ABI

The default handler calls private external declarations for these native
symbols on a valid nonzero request:

```text
ryo_alloc(byte_count: u64, alignment: u64) -> ptr
ryo_release(pointer: ptr) -> ()
```

The source-level `usize` arguments match the runtime's 64-bit operands on the
supported targets. There is no runtime type lookup or allocation registry.
The compiler instantiates the ordinary generic library bodies and resolves
their layout queries; the wrappers perform checked multiplication and choose
whether to invoke Alloc. The handler receives only bytes and alignment.
No compiler recognition of the names `alloc`, `free`, or `HeapAlloc` replaces
those source calls or bypasses the selected handler.

## Undefined Behavior And Termination

The following allocation operations are undefined behavior:

- calling `Alloc.alloc` with `size == 0`;
- calling `Alloc.alloc` with a non-power-of-two alignment;
- freeing a pointer with the wrong allocator instance;
- freeing a non-base pointer or freeing a nonzero allocation twice; and
- accessing storage after it has been released.

Overflow in the standard library `alloc` wrapper is not undefined behavior. It produces
`result.Result.Err(AllocationError.Overflow)` and does not call `Alloc`.

Failure of a valid nonzero allocation is runtime-fatal termination. The
runtime terminates without resuming the operation. The runtime does not
perform implicit cleanup for the failed operation.
