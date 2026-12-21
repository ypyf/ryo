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

## 2. Diagnostic Records

`diagnostic(message)` accepts a `[]const u8` expression. A diagnostic record
contains the exact bytes of the evaluated slice. The record payload is
not formatted or interpolated.

The diagnostic record definition does not specify storage, record ordering, lifetime, reporting, or compile-time removal.

## 3. Compiler Diagnostics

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
