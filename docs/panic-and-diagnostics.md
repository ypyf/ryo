# Ryo Panic and Diagnostics

## 1. Panic

`panic()` is a built-in function with type `Never`. It accepts no arguments and has no result value. Evaluation terminates normal control flow at the call site. No source-level handler or recovery operation is defined.

`panic()` terminates the process immediately. It does not run deferred source
operations; operations already executed before the call retain their effects.

The following checked failures invoke the same `panic()` behavior:

- integer division or remainder by zero;
- a negative runtime shift count;
- an out-of-bounds indexed access detected by a runtime check in `-check-unsafe` mode;
- an explicit `panic()` call; and
- serious runtime corruption when the runtime can detect and take ownership of
  the failure.

Stack exhaustion may invoke `panic()` when the runtime can detect it. When the
platform cannot provide such detection, its stack-exhaustion behavior is
platform-defined. An invalid memory access invokes `panic()` only when the
runtime detects and owns the fault; otherwise it is undefined behavior.

The compiler represents `panic()` as a MIR terminator with no normal successor.

## 2. Unhandled error effects

The generated process entry catches every error effect that escapes the root
`main`, regardless of the error effect type. It writes
`Unhandled error: <Effect>.<operation>` to standard error, performs the normal
defer cleanup, and exits with status `1`. An error handled by a source `catch`
does not reach this report.

The report does not depend on the standard library `Failure` type. Any source
error effect that escapes the entry boundary uses the same process-entry
behavior. Its title is `Unhandled error: <Effect>.<operation>`.

## 3. Failure report layout

Errors and panics share one trace layout. The first line describes the failure.
An available origin follows as `  at file:line:column`. The origin is the source
operation that raised the error or invoked the built-in `panic()`, including a
checked operation that panics. It is independent of the runtime call stack.
The current `panic()` accepts no message and uses the title
`Panic: execution aborted`.

The runtime captures the active call stack when the failure occurs. Error
snapshots survive unwinding and defer execution until a source catch handles
the error or the process entry reports it. The stack is never reconstructed
from error propagation sites. Repeated recursive activations remain distinct.
A replacement error raised by a catch starts a new origin and stack.
A nested error handled during deferred cleanup preserves the pending outer
error's snapshot.

The origin and stack have separate responsibilities and are never deduplicated.
After the origin, the report prints a blank line and `Stack trace`, followed by
the full captured chain. A location may appear both as the origin and as a stack
frame. Repeated recursive activations also remain separate. Both error kinds
use this rule. Empty sections are omitted when no stack can be captured.

```text
Unhandled error: IoError.failed
  at std/io/file.ryo:50:9

Stack trace:
  at std/io/file.ryo:50:9
  at app/main.ryo:18:5
```

Real runtime abort entry points remain visible in panic stacks.

```text
Panic: execution aborted
  at app/main.ryo:18:5

Stack trace:
  at 0x00000001001d0c1c ryo_rt_abort_at + 16
  at app/main.ryo:18:5
```

A stack frame with Ryo source metadata is printed as
`  at file:line:column`. A frame without that metadata is printed as
`  at 0xADDRESS symbol + offset` when the platform can resolve its symbol.
The absolute instruction address is hexadecimal and padded to the target
pointer width. The byte offset from the function entry is decimal. Standard
library frames and real native frames are retained. Compiler-generated
continuations and entry wrappers with no source-level activation are hidden,
as are diagnostic capture and printing helpers. The generated call into the
root `main` never adds its declaration as a caller frame. Real calls inside
`main`, including recursive calls, retain their ordinary frames.

Profiles with `debug = true` and `strip = "none"` maintain source records for
active calls. Other profiles retain static origin information and use native
symbols or instruction addresses for callers where supported. Default release
execution has no source-stack maintenance overhead. Error stack capture runs
only on the error path, and panic capture runs only when execution aborts.
A panic terminates immediately without running source-level defers.
Trace capacity and platform limitations are specified in
[Runtime](runtime.md#error-trace-abi).

## 4. Diagnostic Records

`diagnostic(message)` accepts a `[]const u8` expression. A diagnostic record
contains the exact bytes of the evaluated slice. The record payload is
not formatted or interpolated.

The diagnostic record definition does not specify storage, record ordering, lifetime, reporting, or compile-time removal.

## 5. Compiler Diagnostics

A compiler diagnostic contains a source file, line, column, severity,
category, message, and source span when one exists. Notes may have their own
source spans. A compiler error prevents output generation for the affected
command. Compiler diagnostics are distinct from the source-level
`diagnostic(message)` record above.

Generated operations preserve the source construct that caused them as their
primary diagnostic origin, with related operand or declaration spans as notes.
Type-constraint conflicts identify their originating constraints. Generic
instantiation failures report the requesting call chain, and failures at a
verification gate identify that gate. The phase-independent source-mapping
contract is defined in
[Compiler Design](compiler-design.md#diagnostics-and-verification).
