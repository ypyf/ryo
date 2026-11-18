# Ryo Panic and Diagnostics

## 1. Panic

`panic()` is a built-in function with type `Never`. It accepts no arguments and has no result value. Evaluation terminates normal control flow at the call site. No source-level handler or recovery operation is defined.

`panic()` terminates the process immediately without running pending `Drop`
methods or other cleanup actions. Normal returns and other non-panic exits
retain their defined cleanup behavior.

The following checked failures invoke the same `panic()` behavior:

- integer division or remainder by zero;
- an out-of-bounds indexed access when the operation provides bounds checking;
- an explicit `panic()` call; and
- serious runtime corruption when the runtime can detect and take ownership of
  the failure.

Stack exhaustion may invoke `panic()` when the runtime can detect it. When the
platform cannot provide such detection, its stack-exhaustion behavior is
platform-defined. An invalid memory access invokes `panic()` only when the
runtime detects and owns the fault; otherwise it is undefined behavior.

The compiler represents `panic()` as a MIR terminator with no normal

## 2. Diagnostic Records

`diagnostic(message)` accepts a `string` expression. A diagnostic record
contains the exact bytes of the evaluated string value. The record payload is
not formatted or interpolated.

The diagnostic record definition does not specify storage, record ordering, lifetime, reporting, or compile-time removal.
