# Ryo Runtime

The compiler links the target-built runtime source into executable programs.
The runtime exposes these C ABI functions to generated code:

```text
ryo_alloc(size: u64, alignment: u64) -> ptr
ryo_release(pointer: ptr) -> ()
ryo_panic_abort() -> Never
ryo_write_stdout(bytes: ptr, length: u64) -> bool
```

`ryo_alloc` accepts a nonzero size and a nonzero power-of-two alignment. It
returns nonnull storage with the requested alignment. Invalid arguments or an
allocation failure terminate the process without cleanup. The compiler does
not call it for zero-sized objects; their aligned, nonnull pointer is generated
without a runtime allocation. `ryo_release` releases storage returned by
`ryo_alloc` and does not invoke user Drop or destroy fields.

`ryo_panic_abort` terminates the process without returning or running pending
cleanup.

`ryo_write_stdout` makes one write attempt to standard output for the supplied
bytes, capped by the platform's maximum single-write size. It returns `true`
when that attempt writes all `length` bytes and `false` on an interrupted,
partial, or failed write. A partial write leaves its written prefix visible.
A zero-length call returns `true`.
