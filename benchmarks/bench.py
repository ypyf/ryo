"""Reproducible native benchmark for Rust, Go, Blood, and Ryo.

The driver times compilation. Each executable reports its own elapsed time in
nanoseconds on stderr and its result on stdout. All launches are validated.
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


LANGUAGES = ("Rust", "Go", "Blood", "Ryo")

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
        path = Path(configured).expanduser()
        return path.absolute() if path.is_file() else path
    found = shutil.which(default)
    if found:
        return Path(found).absolute()
    if default == "blood":
        return Path.home() / ".blood" / "bin" / "blood"
    return Path(default)


def require_tool(path: Path, label: str, environment_name: str) -> None:
    if (path.is_file() and os.access(path, os.X_OK)) or shutil.which(str(path)):
        return
    raise RuntimeError(f"Cannot find {label}. Set {environment_name} or add it to PATH.")


def run_checked(command: list[str], *, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    try:
        return subprocess.run(command, cwd=cwd, check=True, capture_output=True, text=True)
    except subprocess.CalledProcessError as error:
        details = error.stderr.strip() or error.stdout.strip()
        raise RuntimeError(
            f"command failed ({error.returncode}): {' '.join(command)}\n{details}"
        ) from error


def parse_timer_ns(language: str, stderr: str) -> int:
    prefix = f"{language.lower()}_timer_ns="
    values = [line[len(prefix):] for line in stderr.splitlines() if line.startswith(prefix)]
    if len(values) != 1 or not values[0].isascii() or not values[0].isdecimal():
        raise ValueError(f"expected one {prefix}<nanoseconds> on stderr, got {stderr!r}")
    return int(values[0])


def measure_runtime(
    case: BenchmarkCase, language: str, binary: Path, runs: int, warmups: int,
) -> RuntimeMeasurement:
    times_ns = []
    for index in range(warmups + runs):
        result = run_checked([str(binary)])
        context = f"{case.name} ({language}, launch {index + 1})"
        output = result.stdout.strip()
        if output != case.expected_output:
            raise RuntimeError(f"{context}: expected {case.expected_output!r}, got {output!r}")
        try:
            elapsed_ns = parse_timer_ns(language, result.stderr)
        except ValueError as error:
            raise RuntimeError(f"{context}: {error}") from error
        if index >= warmups:
            times_ns.append(elapsed_ns)
    return RuntimeMeasurement(
        median_ms=statistics.median(times_ns) / 1_000_000,
        min_ms=min(times_ns) / 1_000_000,
        max_ms=max(times_ns) / 1_000_000,
    )


def measure_compile(command: list[str], *, cwd: Path | None = None) -> float:
    started = time.perf_counter()
    run_checked(command, cwd=cwd)
    return (time.perf_counter() - started) * 1000.0


def compile_case(
    case: BenchmarkCase, directory: Path, rustc: Path | None, go: Path | None,
    blood: Path | None, ryo: Path,
) -> dict[str, tuple[Path, float]]:
    result: dict[str, tuple[Path, float]] = {}
    case_id = "".join(character if character.isalnum() else "_" for character in case.name)
    source_dir = Path(__file__).resolve().parent / "cases" / case.source_dir

    ryo_project = directory / f"{case_id}_ryo"
    ryo_project.mkdir()
    shutil.copyfile(source_dir / "main.ryo", ryo_project / "main.ryo")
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

    if blood is not None:
        blood_project = directory / f"{case_id}_blood"
        blood_project.mkdir()
        for name in ("package.blood", "main.blood"):
            shutil.copyfile(source_dir / name, blood_project / name)
        blood_binary = directory / f"{case_id}_blood_bin"
        blood_compile = measure_compile(
            [str(blood), "build", ".", "--release", "-o", str(blood_binary)],
            cwd=blood_project,
        )
        result["Blood"] = (blood_binary, blood_compile)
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
    parser.add_argument("--skip-blood", action="store_true", help="skip Blood benchmarks")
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
    blood = None if args.skip_blood else resolve_tool("BLOOD_BIN", "blood")
    if blood is not None and not (blood.is_file() or shutil.which(str(blood))):
        print("warning: blood was not found, continuing without Blood")
        blood = None

    selected = set(args.case or [case.name for case in CASES])
    cases = [case for case in CASES if case.name in selected]
    print("=== Native benchmark: Rust (-O), Go, Blood (--release), and Ryo (--release) ===")
    print(f"Ryo compiler  : {ryo}")
    print(f"Rust compiler : {rustc or 'unavailable'}")
    print(f"Go compiler   : {go or 'unavailable'}")
    print(f"Blood compiler: {blood or 'unavailable'}")
    print("Runtime       : in-process timers")
    print(f"Runs          : {args.runs} (+ {args.warmups} warm-up)\n")

    with tempfile.TemporaryDirectory(prefix="ryo_benchmark_") as temporary:
        directory = Path(temporary)
        for case in cases:
            print(f"--- {case.name} ---")
            artifacts = compile_case(case, directory, rustc, go, blood, ryo)
            measurements = {
                language: measure_runtime(
                    case, language, artifacts[language][0], args.runs, args.warmups
                )
                for language in LANGUAGES
                if language in artifacts
            }
            print(f"Output        : {case.expected_output} (verified for all launches)")
            for language, timing in measurements.items():
                print(f"{language + ' compile':14}: {artifacts[language][1]:9.2f} ms")
                print(
                    f"{language + ' runtime':14}: median={timing.median_ms:10.6f} ms, "
                    f"min={timing.min_ms:10.6f} ms, max={timing.max_ms:10.6f} ms"
                )
            print()
    print("Benchmark completed.")


if __name__ == "__main__":
    main()
