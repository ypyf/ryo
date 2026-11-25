# Ryo Testing

This document defines source-level test blocks, the test command, and the
`expect` functions used to report expected results.

## Test Blocks

A test block is a top-level declaration.

```ebnf
test_decl ::= "test" [ test_name ] block
test_name ::= identifier | string_lit
```

The name is optional. A string name is used as written. An identifier name
uses its identifier spelling. Names need not be unique within a module. A
test report may identify an unnamed test by its source file and location; for
example, `PASS main.ryo:3`.

Each test block has its own local scope. It may refer to declarations visible
at its source location and may call ordinary functions. Locals declared in a
test block are not visible to another test block. Test blocks do not have
parameters or a result value. A test succeeds when execution reaches the end
of its block without a checked `Err`, panic, or other abnormal termination.

Test blocks are compiled and executed only by `ryo test`. The `build`,
`compile`, and `run` commands ignore test blocks: they do not type-check,
monomorphize, emit, or execute them. Errors inside a test block therefore
diagnose only when compiling in test mode.

## Expectation Functions

The `std/testing` module provides `expect` and `expect_eq` as ordinary
functions. It imports `std/result` for their result type:

```ryo
import "std/result";

type TestError enum {
    UnexpectedResult,
}

func expect(condition bool) result.Result[(), TestError];
func expect_eq[T](left T, right T) result.Result[(), TestError];
```

`expect` returns `Ok(())` when `condition` is true and
`Err(TestError.UnexpectedResult)` otherwise. `expect_eq` requires operands
with the same type and uses the language equality operation for that type. It
returns `Ok(())` when they compare equal and `Err(TestError.UnexpectedResult)`
otherwise. Its operands are evaluated exactly once, from left to right.

Both functions are ordinary library functions and may be called anywhere. In
ordinary code, their `Result` values follow the usual `Result` semantics and
must be handled by the caller.

Within a test block, a standalone expression statement whose value has type
`Result[T, E]` implicitly propagates its error. `Ok(value)` is consumed and
execution continues with the next statement. `Err(error)` propagates out of
the test block as a test failure and skips the remainder of the block. This
rule applies to any `Result[T, E]` expression statement, not only calls to
`expect` or `expect_eq`. A `Result` assigned to a variable or returned from a
function is not propagated implicitly.

On a propagated `Err`, the test report identifies the test and the source
location of the expression statement. If the error value has a supported
diagnostic representation, the report includes it. A panic or runtime-fatal
termination is reported as an abnormal test termination. It does not count
as a successful test. The test runner continues with the next test unit when
the current test fails; a process-level failure that prevents the runner from
continuing terminates the test command.

## Compile-Time Evaluation

The compiler may evaluate `expect` or `expect_eq` during compilation when all
required operands are compile-time constants and the operation's semantics
are fully determined at compile time. A statically successful result may be
omitted from generated test code. A statically failing result remains a test
failure; it is not a compile-time error. If the compiler cannot determine the
result during compilation, it is evaluated when its test runs.

Compile-time evaluation does not permit calls with runtime effects, memory
accesses, or other runtime-dependent operations to be executed during
compilation. Whether an expression is compile-time evaluable follows the
constant-expression rules of the language.

## Test Command

The command form is:

```text
ryo test [entry-module]
```

The command compiles the selected module's ordinary declarations together with its
test blocks, creates an independent entry for each test block, and runs the
test entries. Each test starts with a fresh invocation of its block; local
state is not shared between tests. Global state is not defined by the current
language.

The command reports each test as passed or failed, continues after a test
failure when execution can continue, and exits successfully only if every
test passes. An Entry Module with no test blocks is a successful test run with zero
tests executed.

The compiler may use any internal representation for test entries. It may
lower each test to a generated function or another equivalent entry form. The
generated entries and test-only support are absent from output produced by
`build`, `compile`, and `run`.

## Example

```ryo
import "std/testing";

func add(a i32, b i32) i32 {
    return a + b;
}

test addition {
    testing.expect(add(1, 2) == 3);
    testing.expect_eq(add(10, 20), 30);
}

test "layout queries" {
    testing.expect_eq(sizeof(u32), 4);
    testing.expect(sizeof(u64) != sizeof(u32));
}
```
