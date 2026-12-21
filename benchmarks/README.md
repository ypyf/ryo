# Benchmarks

`bench_vs_rust.py` compares native executables produced by Ryo and Rust, with
Go included when its compiler is available. Each language's program is stored
in its own file under `benchmarks/cases/`.

The script reports compiler time and executable runtime separately. Runtime
measurements discard warm-up launches and report the median, minimum, and
maximum from 100 measured launches after 5 warm-up launches by default. Every case must produce identical
standard output in all available languages. Array cases separately cover
allocation, sequential writes, and reading plus summation for 1,000,000
elements. Hash-map cases separately cover insertion, lookup, insertion followed
by lookup, and insertion after reserving capacity for 100,000 entries. Each
case is a standalone process, so reported runtime includes allocation and
setup. Compare `hashmap-lookup` with `hashmap-reserved` to estimate lookup cost,
and compare `array-read-sum` with `array-write` to estimate the additional read
and sum work. These comparisons share setup patterns but are not internal
operation-only timers. The suite also includes recursive Fibonacci, 100,000
loop iterations, and 128×128 matrix multiplication.

Run the complete benchmark from the repository root with:

```sh
python3 benchmarks/bench_vs_rust.py
```

The Ryo compiler is required and is resolved from `RYO_BIN` first, then from
`PATH`. Rust and Go are optional and are resolved from `RUSTC_BIN` and `GO_BIN`
respectively, then from `PATH`. Missing optional compilers are skipped. Useful
options include:

```sh
python3 benchmarks/bench_vs_rust.py --case 'fibonacci(25)' --runs 100 --warmups 5
python3 benchmarks/bench_vs_rust.py --case 'array-read-sum(1000000)' --runs 100
python3 benchmarks/bench_vs_rust.py --skip-go
```

The benchmark is intended for comparing one machine and one toolchain at a
time. Absolute timings are affected by compiler versions, linker behavior,
CPU frequency, and process startup overhead.
