# Benchmarks

Run the native benchmarks from the repository root.

```sh
python3 benchmarks/bench.py
```

Ryo is required. Set `RYO_BIN` to select a compiler such as
`build/Release/bin/ryo`. Rust, Go and Blood are optional. Set `RUSTC_BIN`,
`GO_BIN` or `BLOOD_BIN` to select their compilers. The driver otherwise
searches `PATH` and also checks `~/.blood/bin/blood` for Blood. It skips
missing optional compilers. Rust uses `rustc -O`, Go uses `go build`, and
Ryo and Blood use `build --release`. The driver builds each Blood package
in a temporary directory containing its `main.blood` and `package.blood`.

```sh
python3 benchmarks/bench.py --case 'fibonacci(25)' --runs 100 --warmups 5
python3 benchmarks/bench.py --case 'array-read-sum(1000000)' --runs 10
python3 benchmarks/bench.py --skip-go
python3 benchmarks/bench.py --skip-blood
```

## Timing and validation

Python measures the elapsed time of each compiler invocation separately.
Each executable starts its own timer before setup and stops it after computing
the result, before printing. Process startup, result output and process teardown
are outside the interval. Work inside a timed helper, including any cleanup
before it returns, counts toward the elapsed time.

| Language | Timer | stderr record |
| --- | --- | --- |
| Rust | `std::time::Instant` | `rust_timer_ns=<integer>` |
| Go | `time.Now` and `time.Since` | `go_timer_ns=<integer>` |
| Blood | `std.time.Timer` | `blood_timer_ns=<integer>` |
| Ryo | `std/time.MonotonicClock` with `SystemClock` | `ryo_timer_ns=<integer>` |

Each launch must print the expected result to stdout and exactly one timer
record in nonnegative integer nanoseconds to stderr. The driver checks warm-ups
as well as measured launches. By default it discards 5 warm-ups and reports
the median, minimum and maximum of 100 samples in milliseconds. Timer resolution
depends on the platform. Short intervals can round to zero.

## Workloads

- Recursive Fibonacci, 100,000 FizzBuzz iterations and 128×128 matrix multiplication.
- Arrays of 1,000,000 elements. Allocation, sequential writes, and writes followed
  by summation have separate cases.
- Hash maps with 1,000,000 entries. Insertion and mixed insertion/lookup start
  with an empty map. Reserved insertion and lookup reserve capacity first.
  The lookup time includes reserving and populating the map.
- Strings cover 1,000,000 concatenations of two 32-byte strings, 1,000,000
  four-byte appends, 10,000 UTF-8 decoding passes and 10,000 substring searches
  split evenly between hits and misses. Ryo iterates code points with
  `std/iter.Iterable` and `std/iter.Yield`.
- Formatting reuses a buffer with an initial capacity of 64 bytes and checksums
  every output byte for 1,000,000 records with a 14-byte payload. Rust uses
  `write!`, Go uses `fmt.Fprintf` with a `bytes.Buffer`, and Ryo uses
  `fmt.write` with a `String` writer. Blood appends numbers and text directly
  to a `std.text.Builder`.

Compare results on the same machine. Compiler versions, build caches, CPU
frequency and differences in library APIs can all affect the measurements.
