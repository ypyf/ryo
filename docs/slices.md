# Ryo Slices

`[]T` is a non-owning view of a contiguous sequence of `T` values. A slice
contains a pointer and a logical length. It does not contain an allocator
identity and does not release its storage automatically. Allocation and
release of slice storage are defined by [Allocation](allocation.md).

## Syntax And Semantic Representation

The slice type is written `[]T`:

```ryo
var bytes []u8
var users []User
```

The element type is a complete source type. Conceptually, `[]T` is the
language-level slice type `Slice[T]`, with the following semantic fields:

```ryo
type Slice[T] struct {
    ptr *T
    len usize
}
```

`items.ptr` and `items.len` are the source-level projections. This structure
is a semantic model, not a required ABI or LLVM representation. An
implementation may use another representation as long as all specified slice
operations have the same observable behavior. An empty slice has `len == 0`;
its pointer is not dereferenced.

The core operation

```ryo
empty_slice[T](length usize) []T
```

creates a slice with the requested logical length without allocating or
releasing storage. `length` must be zero unless `size_of(T) == 0`.

The core operation

```ryo
slice[T](pointer *T, length usize) []T
```

creates a view over an existing region. The region must contain `length`
adjacent initialized elements of `T`. `slice` does not allocate or release
storage.

## Zero-Sized Elements

For `size_of(T) == 0`, `empty_slice[T](count)` preserves the requested logical
length without allocating storage. Its pointer is a special zero-allocation
pointer that satisfies the alignment requirement of `*T`.

The pointer does not designate a `T` object. It must not be dereferenced,
passed to `Alloc.free`, or used as storage for a field or element. A
zero-sized slice may still be copied, compared by length, passed to functions,
and returned. Operations that only manipulate the logical length do not access
the pointer.

`deallocate` recognizes both `len == 0` and `size_of(T) == 0` and returns
without invoking `Alloc.free`.

The special pointer is an implementation detail of the slice contract. Its
numeric value is not an object identity. An implementation may represent it by
`null` internally, provided the source-level non-dereference and alignment
rules remain satisfied.

## Access

Indexing a nonempty slice requires `index < items.len`. An in-bounds access to
a nonzero-sized slice accesses the corresponding initialized `T` object. An
out-of-bounds access is a checked runtime failure. Access through a zero-sized
slice must not dereference its special pointer; a compiler may implement
zero-sized element reads and writes without storage access.

Slicing a slice creates another view over the selected range without copying
elements. The resulting view must remain within the source view's range.
Creating a view does not extend the lifetime of its storage. The raw-pointer
validity and aliasing rules apply to every nonzero-sized slice access.

## Allocation Example

```ryo
func make_bytes(count usize) Result[[]u8, AllocationError] uses [Alloc] {
    return allocate[u8](count)
}

func release_bytes(bytes []u8) uses [Alloc] {
    deallocate(bytes)
}
```
