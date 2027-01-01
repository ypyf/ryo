import subprocess
import unittest
from pathlib import Path
from unittest.mock import patch

import bench


class BenchmarkTests(unittest.TestCase):
    def test_timer_requires_one_nonnegative_integer_for_the_language(self):
        self.assertEqual(bench.parse_timer_ns("Blood", "blood_timer_ns=0\n"), 0)
        for stderr in (
            "", "rust_timer_ns=1", "go_timer_ns=-1", "go_timer_ns=1.5",
            "go_timer_ns=100us", "go_timer_ns=1\ngo_timer_ns=2",
        ):
            with self.subTest(stderr=stderr), self.assertRaises(ValueError):
                bench.parse_timer_ns("Go", stderr)

    @patch.object(bench, "run_checked")
    def test_statistics_use_only_measured_timer_samples(self, run):
        case = bench.CASES[0]
        run.side_effect = [
            subprocess.CompletedProcess([], 0, case.expected_output, f"ryo_timer_ns={ns}\n")
            for ns in (99_000_000, 500_000, 1_000_000)
        ]
        result = bench.measure_runtime(case, "Ryo", Path("benchmark"), runs=2, warmups=1)
        self.assertEqual(result, bench.RuntimeMeasurement(0.75, 0.5, 1.0))

    @patch.object(bench, "run_checked")
    def test_incorrect_output_fails_even_during_warmup(self, run):
        run.return_value = subprocess.CompletedProcess([], 0, "wrong", "rust_timer_ns=1")
        with self.assertRaisesRegex(RuntimeError, "launch 1"):
            bench.measure_runtime(bench.CASES[0], "Rust", Path("benchmark"), runs=1, warmups=1)


if __name__ == "__main__":
    unittest.main()
