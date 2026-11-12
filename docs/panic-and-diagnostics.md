# Ryo Panic and Diagnostics

## 1. Panic

`panic()` is a built-in expression with type `Never`. It accepts no arguments and has no result value. Evaluation terminates normal control flow at the call site. No source-level handler or recovery operation is defined.

Every compilation unit uses one panic mode. The command-line option `-panic=abort` selects abort mode; `-panic=unwind` selects unwind mode. Abort mode is the default. A function has no source-level panic-mode annotation, and the compiler defines no `nopanic` function property.

In abort mode, `panic()` terminates the process immediately. It does not run pending `Drop` methods or other cleanup actions. Normal returns and other non-panic exits retain their defined cleanup behavior.

In unwind mode, `panic()` unwinds every active Ryo frame. Each unwound frame runs cleanup for every live Owned value in reverse initialization order. Owned-field destruction follows the normal destruction order. After all frames have unwound, the runtime terminates the process with a non-zero status. A second panic during unwinding terminates the process immediately.

The panic mode does not alter type checking, Owner-state checking, Borrow dependency checking, `&mut T` exclusivity, or `Drop` effect checking. These rules have identical requirements in both modes. Unwind cleanup is a runtime behavior, not a relaxation of static memory rules.

The compiler represents `panic()` as a MIR terminator. It has no normal successor. In abort mode, its disposition is process termination. In unwind mode, the backend emits an exceptional transfer through the cleanup path; that transfer is not a normal continuation of the source control flow.

## 2. Diagnostic Records

`diagnostic(message)` accepts a `string` expression. A diagnostic record contains the exact UTF-8 bytes of the evaluated string value. The record payload is not formatted or interpolated.

The diagnostic record definition does not specify storage, record ordering, lifetime, reporting, or compile-time removal.
