"""Reproducible native benchmark for Rust, Go, Odin, and Ryo.

Compilation and executable runtime are reported separately. Runtime numbers
discard warm-up launches and report the median, minimum, and maximum of repeated
process launches. Each case compares stdout before reporting timing results.
"""

from __future__ import annotations

import argparse
import os
import shutil
import statistics
import subprocess
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path


@dataclass(frozen=True)
class BenchmarkCase:
    name: str
    source_dir: str
    expected_output: str


@dataclass(frozen=True)
class RuntimeMeasurement:
    median_ms: float
    min_ms: float
    max_ms: float


LANGUAGES = ("Rust", "Go", "Odin", "Ryo")

CASES = (
    BenchmarkCase("fibonacci(25)", "fibonacci-25", "75025"),
    BenchmarkCase("fizzbuzz(1..100000)", "fizzbuzz-100000", "2666706665"),
    BenchmarkCase("array-allocation(1000000)", "array-allocation-1000000", "1000000"),
    BenchmarkCase("array-write(1000000)", "array-write-1000000", "999999"),
    BenchmarkCase("array-read-sum(1000000)", "array-read-sum-1000000", "499999500000"),
    BenchmarkCase("hashmap-insert(1000000)", "hashmap-insert-1000000", "1000000"),
    BenchmarkCase("hashmap-lookup(1000000)", "hashmap-lookup-1000000", "1499999500000"),
    BenchmarkCase("hashmap-mixed(1000000)", "hashmap-mixed-1000000", "1499999500000"),
    BenchmarkCase("hashmap-reserved(1000000)", "hashmap-reserved-1000000", "1000000"),
    BenchmarkCase("string-concat(1000000x64 bytes)", "string-concat-64-1000000", "126250000"),
    BenchmarkCase("string-append(1000000)", "string-append-1000000", "395000000"),
    BenchmarkCase("string-read(10000 passes)", "string-read-utf8", "452190720000"),
    BenchmarkCase("string-contains(10000 searches)", "string-contains", "5000"),
    BenchmarkCase("string-format(1000000x14 bytes)", "string-format-14-1000000", "2169889056"),
    BenchmarkCase("matrix-multiplication(128x128)", "matrix-multiplication-128", "37222875136"),
)


def resolve_tool(environment_name: str, default: str) -> Path:
    configured = os.environ.get(environment_name)
    if configured:
        return Path(configured).expanduser()
    found = shutil.which(default)
    return Path(found) if found else Path(default)


def require_tool(path: Path, label: str, environment_name: str) -> None:
    if (path.is_file() and os.access(path, os.X_OK)) or shutil.which(str(path)):
        return
    raise RuntimeError(f"Cannot find {label}. Set {environment_name} or add it to PATH.")


def run_checked(command: list[str]) -> subprocess.CompletedProcess[str]:
    try:
        return subprocess.run(command, check=True, capture_output=True, text=True)
    except subprocess.CalledProcessError as error:
        details = error.stderr.strip() or error.stdout.strip()
        raise RuntimeError(
            f"command failed ({error.returncode}): {' '.join(command)}\n{details}"
        ) from error


def measure_runtime(command: list[str], runs: int, warmups: int) -> tuple[RuntimeMeasurement, str]:
    for _ in range(warmups):
        run_checked(command)
    times: list[float] = []
    output = ""
    for _ in range(runs):
        started = time.perf_counter()
        result = run_checked(command)
        times.append((time.perf_counter() - started) * 1000.0)
        output = result.stdout.strip()
    return RuntimeMeasurement(
        median_ms=statistics.median(times),
        min_ms=min(times),
        max_ms=max(times),
    ), output


def measure_compile(command: list[str]) -> float:
    started = time.perf_counter()
    run_checked(command)
    return (time.perf_counter() - started) * 1000.0


def compile_case(
    case: BenchmarkCase, directory: Path, rustc: Path | None, go: Path | None,
    odin: Path | None, ryo: Path,
) -> dict[str, tuple[Path, float]]:
    result: dict[str, tuple[Path, float]] = {}
    case_id = "".join(character if character.isalnum() else "_" for character in case.name)
    source_dir = Path(__file__).resolve().parent / "cases" / case.source_dir

    ryo_project = directory / f"{case_id}_ryo"
    ryo_project.mkdir()
    (ryo_project / "main.ryo").write_text(
        (source_dir / "main.ryo").read_text(encoding="utf-8"), encoding="utf-8"
    )
    ryo_binary = directory / f"{case_id}_ryo_bin"
    ryo_compile = measure_compile([
        str(ryo), "build", str(ryo_project), "--release", "-o", str(ryo_binary),
        "--target-dir", str(directory / f"{case_id}_ryo_target"),
    ])
    result["Ryo"] = (ryo_binary, ryo_compile)

    if rustc is not None:
        rust_file = source_dir / "main.rs"
        rust_binary = directory / f"{case_id}_rust"
        rust_compile = measure_compile([
            str(rustc), "-O", str(rust_file), "-o", str(rust_binary),
        ])
        result["Rust"] = (rust_binary, rust_compile)

    if go is not None:
        go_file = source_dir / "main.go"
        go_binary = directory / f"{case_id}_go"
        go_compile = measure_compile([
            str(go), "build", "-o", str(go_binary), str(go_file),
        ])
        result["Go"] = (go_binary, go_compile)

    if odin is not None:
        odin_file = source_dir / "main.odin"
        odin_binary = directory / f"{case_id}_odin"
        odin_compile = measure_compile([
            str(odin), "build", str(odin_file), "-file", "-o:speed", f"-out:{odin_binary}",
        ])
        result["Odin"] = (odin_binary, odin_compile)
    return result


def parse_arguments() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=int, default=100, help="measured launches per program")
    parser.add_argument("--warmups", type=int, default=5, help="unmeasured launches per program")
    parser.add_argument(
        "--case", action="append", choices=[case.name for case in CASES],
        help="run only this case, repeat the option to select several cases",
    )
    parser.add_argument("--skip-go", action="store_true", help="skip Go benchmarks")
    parser.add_argument("--skip-odin", action="store_true", help="skip Odin benchmarks")
    return parser.parse_args()


def main() -> None:
    args = parse_arguments()
    if args.runs < 1 or args.warmups < 0:
        raise SystemExit("--runs must be positive and --warmups must be nonnegative")

    ryo = resolve_tool("RYO_BIN", "ryo")
    require_tool(ryo, "Ryo compiler", "RYO_BIN")
    rustc = resolve_tool("RUSTC_BIN", "rustc")
    if not (rustc.is_file() or shutil.which(str(rustc))):
        print("warning: rustc was not found, continuing without Rust")
        rustc = None
    go = None if args.skip_go else resolve_tool("GO_BIN", "go")
    if go is not None and not (go.is_file() or shutil.which(str(go))):
        print("warning: go was not found, continuing without Go")
        go = None
    odin = None if args.skip_odin else resolve_tool("ODIN_BIN", "odin")
    if odin is not None and not (odin.is_file() or shutil.which(str(odin))):
        print("warning: odin was not found, continuing without Odin")
        odin = None

    selected = set(args.case or [case.name for case in CASES])
    cases = [case for case in CASES if case.name in selected]
    print("=== Native benchmark: Rust (-O), Go, Odin (-o:speed), and Ryo (--release) ===")
    print(f"Ryo compiler : {ryo}")
    print(f"Rust compiler: {rustc or 'unavailable'}")
    print(f"Go compiler  : {go or 'unavailable'}")
    print(f"Odin compiler: {odin or 'unavailable'}")
    print(f"Runs        : {args.runs} (+ {args.warmups} warm-up)\n")

    with tempfile.TemporaryDirectory(prefix="ryo_benchmark_") as temporary:
        directory = Path(temporary)
        for case in cases:
            print(f"--- {case.name} ---")
            artifacts = compile_case(case, directory, rustc, go, odin, ryo)
            measurements = {
                language: measure_runtime([str(artifacts[language][0])], args.runs, args.warmups)
                for language in LANGUAGES
                if language in artifacts
            }
            outputs = {language: value[1] for language, value in measurements.items()}
            if len(set(outputs.values())) != 1:
                raise RuntimeError(f"{case.name}: output mismatch: {outputs!r}")
            if next(iter(outputs.values())) != case.expected_output:
                raise RuntimeError(
                    f"{case.name}: expected {case.expected_output!r}, got {outputs!r}"
                )
            print("Output      : " + " | ".join(f"{k}={v!r}" for k, v in outputs.items()))
            for language in LANGUAGES:
                if language in artifacts and artifacts[language][1]:
                    print(f"{language + ' compile':14}: {artifacts[language][1]:9.2f} ms")
                if language in measurements:
                    timing = measurements[language][0]
                    print(
                        f"{language + ' runtime':14}: median={timing.median_ms:9.3f} ms, "
                        f"min={timing.min_ms:9.3f} ms, max={timing.max_ms:9.3f} ms"
                    )
            print()
    print("Benchmark completed.")


if __name__ == "__main__":
    main()
