# Benchmarks

`bench_vs_rust.py` compares native executables produced by Ryo, Rust, Go, and
Odin. Rust, Go, and Odin are included when their compilers are available.
Each language's program is stored in its own file under `benchmarks/cases/`.

The script reports compiler time and executable runtime separately. Runtime
measurements discard warm-up launches and report the median, minimum, and
maximum from 100 measured launches after 5 warm-up launches by default. Every
case must produce identical standard output in all available languages. Array
cases separately cover allocation, sequential writes, and reading plus
summation for 1,000,000 elements. The Odin allocation case uses `non_zero_make`
and a volatile pointer store to preserve the allocation without initializing or
reading its elements. Hash-map cases separately cover insertion,
lookup, insertion followed by lookup, and insertion after reserving capacity
for 1,000,000 entries. Each case is a standalone process, so reported runtime
includes allocation and setup. Compare `hashmap-lookup` with `hashmap-reserved`
to estimate lookup cost, and compare `array-read-sum` with `array-write` to
estimate the additional read and sum work. These comparisons share setup patterns but are not internal
operation-only timers. String cases cover 1,000,000 concatenations of two
32-byte strings, 1,000,000 four-byte appends, 10,000 UTF-8 decoding passes,
10,000 substring searches split evenly between hits and misses, and 1,000,000
formatted strings containing a 14-byte payload. The string-concat case creates
one eager 64-byte result from two already-valid string byte views on every
iteration. The Ryo string-read case uses the common `std/iter.Iterable` and
`std/iter.Yield` protocol, so it walks code points without materializing an
intermediate slice. The formatting case
reuses an owning output buffer with an initial capacity of 64 bytes and checksums
every formatted byte. Ryo writes through the `String` writer, Rust uses
`write!`, Go uses `fmt.Fprintf` with a `bytes.Buffer`, and Odin uses `fmt.sbprintf`
with a `strings.Builder`. Odin uses built-in maps, string iteration for UTF-8
decoding, and `core:strings` operations for concatenation, appending, and searching.
These cases use each language's current APIs, so allocation and setup details
vary between implementations. The suite also includes recursive Fibonacci, 100,000 FizzBuzz loop
iterations, and 128×128 matrix multiplication.

Run the complete benchmark from the repository root with:

```sh
python3 benchmarks/bench_vs_rust.py
```

The Ryo compiler is required and is resolved from `RYO_BIN` first, then from
`PATH`. Rust, Go, and Odin are optional and are resolved from `RUSTC_BIN`,
`GO_BIN`, and `ODIN_BIN` respectively, then from `PATH`. Missing optional
compilers are skipped. Odin is built with `-o:speed` and default bounds checks.
Useful options include

```sh
python3 benchmarks/bench_vs_rust.py --case 'fibonacci(25)' --runs 100 --warmups 5
python3 benchmarks/bench_vs_rust.py --case 'array-read-sum(1000000)' --runs 100
python3 benchmarks/bench_vs_rust.py --skip-go
python3 benchmarks/bench_vs_rust.py --skip-odin
```

The benchmark is intended for comparing one machine and one toolchain at a
time. Absolute timings are affected by compiler versions, linker behavior,
CPU frequency, and process startup overhead. Runtime measurements also include
result formatting, captured standard output, and process teardown.
