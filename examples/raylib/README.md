# raylib from Ryo

`main.ryo` draws a window using C records, C strings and explicit C declarations.
`log.c` adapts raylib's `va_list` log callback to a pointer-and-length callback.
The test uses real raylib without opening a window.

With raylib installed, run from this directory:

```sh
ryo test
ryo run
```

The included `ryo.toml` configures `log.c`, the raylib library, and the header and
library search paths. Its paths use Homebrew on Apple Silicon (`/opt/homebrew`).
For other installations, adjust `include_dirs` and `library_dirs` in `ryo.toml`.

The log bridge truncates messages to 1023 bytes and lends the buffer only during
the callback. Copy it before retaining it. Use this example on one thread;
callbacks from foreign threads are not supported. `defer` unregisters the callback
and closes the window. See [C interoperability](../../docs/c-interop.md).
