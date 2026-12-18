# Repository Tests

CTest is the common entry point. Python discovers and executes every Ryo test;
CTest also runs the Python runner's contract tests and the C++ internal API tests.
Internal runtime tests cover Unix and Windows time conversion boundaries.

```sh
cmake --build build --parallel
ctest --test-dir build --output-on-failure --parallel 6
ctest --test-dir build -L ryo --output-on-failure
ctest --test-dir build -R failure-metadata --output-on-failure
```

## Ryo Assertions

Use `test` blocks and `std/testing` for behavior that Ryo can assert directly.
Check values with `testing.expect` or `testing.expect_eq`. Output expectations
belong to tests of output itself, including formatting and CLI reports.
Use `test` blocks for language and semantic cases. Keep a source-level `main`
only when the case exercises entry-function rules, ordinary executable
startup, CLI execution, or reachability from the program entry point.
Tests for compiler diagnostics and runtime failures use `test` blocks with
`RUN: test`; `EXIT: failure` also accepts an already-built test artifact that
fails while running.

Organize `cases/` by the subject under test. Place standard library behavior
tests under `cases/std/<module>/`. Tests of language or compiler rules remain
in their subject directories even when they use standard library modules. Store each
independent single-file test in its own test directory; one source file can
contain several named test blocks. CTest asks the Python runner to discover
tests below the cases root, registers each source as one CTest test, and runs
each case from its project directory using the repository's current module and
CLI behavior. Generated artifacts use a temporary directory below that
project. Ordinary tests need no directives and run with `ryo test
--opt-level=0` and `--opt-level=3`.

Current subject directories are `arrays`, `backend`, `cli`, `effects`, `ffi`,
`generics`, `integers`, `interfaces`, `methods`, `modules`, `names`,
`output`, `pointers`, `slices`, `std`, `storage`, `syntax`, `testing`, `types`, and
`values`.

Multi-file tests use `// PROJECT: .` to select the annotated source's existing
project directory and include sibling helpers and imported modules.

```ryo
import "std/testing";

test "integer literal bases" {
    testing.expect_eq(255, 0xff);
    testing.expect_eq(10, 0b1010);
}
```

## External Expectations

`cases/<topic>/<case>/*.ryo` can use process-level checks for compiler
diagnostics, runtime failures, CLI behavior, formatted output, and emitted IR.
Put directives at the end of the relevant Ryo source to preserve source lines
used by diagnostic assertions. Each `RUN` starts a process step; following
expectations apply to that step.

```ryo
func main() { var value: u8 = 256; }

// RUN: compile
// EXIT: 1
// STDERR-CONTAINS: "integer constant is out of range"
// DIAGNOSTIC-COUNT: 1
```

| Directive | Meaning |
| --- | --- |
| `RUN: command args...` | Ryo command, or `execute` to run the artifact from a preceding build. Arguments support shell quoting; execution uses no shell. |
| `PROJECT: path` | Select this existing directory as the project root, relative to the annotated source. With no `PROJECT`, the annotated source's directory is the project root. |
| `CWD: path` | Step working directory relative to the selected project; defaults to `.`. |
| `DIRECTORY: path` | Project directory argument for a Ryo command, relative to `CWD`. |
| `EXIT: code` | Exact exit code, default `0`. `failure` accepts a nonzero runtime exit or signal for `execute`. |
| `TIMEOUT: seconds` | Per-process timeout, default `60`. |
| `DIAGNOSTIC-COUNT: count` | Number of primary diagnostics on stderr; excludes notes and source excerpts. |
| `STDOUT-EXACT: "text"` | Exact output, using JSON string escapes such as `\n`. |
| `STDERR-CONTAINS: "text"` | Required substring. May be repeated. |
| `ARTIFACT-ABSENT: "text"` | Forbidden substring in the emitted artifact. May be repeated. |

Each of `STDOUT`, `STDERR`, and `ARTIFACT` supports `EXACT`, `CONTAINS`, `ABSENT`,
`REGEX`, and `FILE`. Regex patterns use multiline matching. `FILE` takes a
quoted expected-output path relative to the annotated source. `CONTAINS`,
`ABSENT`, and `REGEX` directives accumulate expectations within a step.

Successful `compile`, `build`, and `test` steps must produce an artifact.
Negative compilation tests require exit code `1` and the expected diagnostics;
a crash or timeout fails the test. Runtime failures use a separate successful
build step, so a compiler failure cannot satisfy a runtime expectation.

```ryo
func main() { panic(); }

// RUN: build --opt-level=0
// RUN: execute
// EXIT: failure
// STDOUT-EXACT: ""
```

Use `test --emit=llvm-ir --target=...` for cross-target test-runner IR. A source
with `RUN` directives specifies its complete command sequence. Include native
O0/O3 `RUN: test` steps alongside target-specific IR checks when both are needed.

An empty or invalid project can keep its directives in a Ryo file in the case
directory and select the case directory with `PROJECT: .`. The runner keeps
source files in place and removes only the temporary target directory after
each case.

The runner executes cases in their project directories, stores artifacts in a
temporary directory below each project, and removes that directory after
success, failure, or timeout. CTest registration follows Python discovery and
refreshes when test sources change.
Record unresolved migration defects in
[Implementation Status](../docs/implementation-status.md).

## Installed macOS Toolchain

`RyoMacOSToolchain` installs and relocates the current build, then uses a PATH
containing only a failing C compiler substitute. It exercises pure Ryo build,
run, and test commands, runtime allocation, wall-clock and floating-point paths,
and executable linking for both bundled architectures. C source inputs exercise
the external compiler boundary. Object emission remains available when runtime
archives are unavailable. This test needs Xcode or Command Line Tools and a
macOS SDK. Foreign-architecture linking does not establish native execution
coverage for that architecture or the minimum supported OS release.

## Internal API Tests

`internal_test.cpp` tests BigInt, type solving and normalization, HIR ownership,
and MIR verification, including deliberately malformed IR. Its source inputs
live in `fixtures/`; C++ assertions inspect internal API results that the CLI
does not expose. Ryo assertions and source-comment expectations cover language
behavior and compiler diagnostics.

Runtime tests link the runtime as a separate translation unit. Floating-point
checks use its private C ABI, while pure time-conversion helpers allow boundary
tests without changing the system clock.

With `ENABLE_NO_EXCEPTIONS=ON`, doctest keeps all ordinary assertions enabled
and aborts the test executable on a fatal assertion failure.
