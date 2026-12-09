# raylib from Ryo

`main.ryo` draws a window using C records, C strings and explicit C declarations.
`log.c` adapts raylib's `va_list` log callback to a pointer-and-length callback.
The test uses real raylib without opening a window.

With raylib installed, run from this directory:

```sh
ryo test --c-source=log.c -lraylib
ryo run --c-source=log.c -lraylib
```

For Homebrew on Apple Silicon, add `-I/opt/homebrew/include -L/opt/homebrew/lib`.
Other installations may require additional library search paths or transitive
libraries/frameworks. Use headers and libraries for the same raylib version and
target. raylib is an optional example dependency, not part of the compiler tests.

The log bridge truncates messages to 1023 bytes and lends the buffer only during
the callback. Copy it before retaining it. Use this example on one thread;
callbacks from foreign threads are not supported. `defer` unregisters the callback
and closes the window. See [C interoperability](../../docs/c-interop.md).
