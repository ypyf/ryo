# Ryo Testing

This document defines source-level test blocks, the `ryo test` command, and
how test assertions use `std.effects.Failure[()]`.

## Test Blocks

A test block is a top-level declaration:

```ebnf
test_decl ::= "test" [ test_name ] block
test_name ::= identifier | string_lit
```

The name is optional. A string name is used as written; an identifier name
uses its identifier spelling. Names need not be unique within a module. Every
report includes the source path relative to the compiler invocation's current directory
and the test declaration line; a supplied name follows that location.

Each test block has its own local scope and can use the imports declared in its
source file, following the ordinary file-local import and shadowing rules.
It has no parameters or source-level
result value. A `return;` exits the current test block, skips its remaining
statements, and completes it normally. Test blocks do not accept a return value.
The test runner executes each block as an independent ordinary computation.
Local scopes and handler state are separate for each test block. Global
variables retain their shared storage across test blocks and are not reset by
the runner. Their initialization follows
[Global variables](semantic.md#global-variables).

The runner wraps each test entry in a generated `catch` for
`std/effects.Failure` with a unit payload. A failure that reaches this boundary marks the test
unsuccessful. This boundary is part of test execution, not a special rule for
individual assertion calls. Other effects remain subject to the ordinary
effect contracts and handler rules. A test that reaches the end of its block
normally is successful; abnormal termination also makes it unsuccessful.

Test blocks are compiled and executed only by `ryo test`. The `build`,
`compile`, and `run` commands ignore test blocks: they do not type-check,
monomorphize, emit, or execute them. Errors inside a test block therefore
diagnose only in test mode.

Functions and type-owned methods may be marked with `@test` when they are
support code for tests. Test-only declarations are included by `ryo test` and
removed before name resolution for the other commands. Ordinary declarations
cannot reference them outside test mode. A test-only declaration is not itself
a test entry and runs only when called by a test block or another test-only
declaration. It may also carry an `@inline` attribute.

## `testing.expect` and `testing.expect_eq`

The `std/testing` module exports two assertion functions using
`std/effects.Failure[()]`:

```ryo
import { Eq } from "std/ops";
import { Failure } from "std/effects";

pub func expect(condition: bool) uses {Failure[()]} {
    if !condition {
        Failure[()].raise(());
    }
}

pub func expect_eq[E: Eq[T], T](expected: E, actual: T) uses {Failure[()]} {
    if expected != actual {
        Failure[()].raise(());
    }
}
```

`expect` returns normally for a true condition and raises `Failure[()]` for a
false condition. `expect_eq` evaluates `expected` and `actual` once, in
that order, then applies the ordinary `!=` operator under the rules in
[Equality Protocol](equality.md). The operands have independent type
parameters constrained by the ordered `std/ops.Eq[Actual] for Expected`
instance relation. Standard-library instances require identical operand types;
custom instances may support different types. Built-in mixed-type operator
comparisons do not by themselves satisfy this constraint.
Neither assertion prints or returns a status; callers handle or propagate the
error through `uses` and `catch`.

## Locations and Failure Metadata

Every PASS or FAIL entry includes the complete source path relative to the
working directory where `ryo test` was invoked, the test declaration's line,
and its name when supplied. A failure additionally reports the assertion's
one-based line and column. A direct `Failure[()].raise(())` reports its
operation site. The declaration location identifies the test; it is not a substitute for
the failing assertion location.

In a test build, each internal function carries an implicit origin pointer. A
call expression creates the origin passed to its callee, and that callee
forwards the same origin to nested calls and effect operations. Test entry
functions start a fresh origin for their own calls. This is compiler metadata;
it is absent from source signatures and ordinary builds.

Failure metadata is associated with each error-operation invocation and follows
it through forwarding calls. When an unhandled assertion failure reaches the
generated test-entry catch, the runner reports its originating location. A
catch clause inside the test body can recover from the error. No runtime stack
walk, debug-symbol lookup, or shared last-failure state is used.

Test builds retain source locations for failure reports. Ordinary `build`,
`compile`, and `run` builds omit this diagnostic channel, including at
optimization level 0. Assertions and their failure operations still execute
normally when user code catches them.

For example:

```text
FAIL tests/count.ryo:8 count
  at tests/count.ryo:9:5
```

The report identifies the test and the originating failure location. A user
handler that recovers from a failure produces no automatic test report.

## Failure Handling

For each test entry, the runner generates a `catch` for `Failure` with a unit
payload. If an
assertion failure reaches this boundary, it records the test as failed. The
failed computation does not resume.

Consequently, a failed assertion abandons the remainder of the current test
computation unless the test body catches it first. Statements after an
uncaught failed assertion are not executed, and the runner reports the test as
failed. The default contract is first-failure termination; collecting several
failures in one test requires catching them explicitly.

The generated catch does not intercept unrelated effects or turn `panic()` or
runtime-fatal termination into normal test completion. Those conditions follow
their ordinary runtime rules.

## Multiple Assertions

A test may contain multiple assertions:

```ryo
import "std/testing";

test "collection operations" {
    let total = 2 + 3;
    testing.expect_eq(5, total);
    testing.expect_eq(3, total - 2);
    testing.expect(total * 2 == 10);
}
```

The assertions are evaluated in source order. If one raises `Failure[()]` and
the test body does not catch it, later assertions are skipped.

## Compile-Time Evaluation

Constant folding and optimization must preserve the observable failure
operation. A condition known to be false, or an `expect_eq` comparison whose
operands are known to differ, is not a compiler diagnostic; the compiled test
still reports failure when its assertion executes.

## Test Command

The command form is:

```text
ryo test [project-directory] [options]
```

The command compiles the selected module's ordinary declarations together
with its test blocks, creates an independent entry for each test block, and
runs those entries. It reports each test as passed or failed and exits
successfully only when every test completes successfully. If a process-level
failure prevents the runner from continuing, the test command terminates
according to the runtime rules.

The test command does not require a source-level `main` function. The runner's
generated entry invokes the selected test blocks; a source function named
`main`, if present, is an ordinary function and is not used as the test process
entry.

With `--emit=llvm-ir`, the command emits LLVM IR for the test runner and its
reachable declarations, then exits without linking or running tests. The
`--target` option selects the IR's target, and `-o` selects the output file.
The exit status reports compilation success. For example:

```sh
ryo test tests --emit=llvm-ir --target=x86_64-unknown-linux-gnu -o tests.ll
```

A root module with no test blocks is a successful test run with zero tests.
Generated test entries and test-only support are absent from output produced
by `build`, `compile`, and `run`.

## Example

```ryo
import "std/testing";

test "addition" {
    testing.expect(1 + 1 == 2);
}
```
