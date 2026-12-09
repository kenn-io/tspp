#!/usr/bin/env python3
"""Tests for bench/run.py. Run: python3 -m unittest discover -s bench -p '*_test.py'"""

import os
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

import run as bench_run


class BenchmarkRunHelpersTest(unittest.TestCase):
    def test_build_command_handles_single_and_multi_thread(self):
        cmd1 = bench_run.build_command("tspp", Path("/bin/tspp"), "src/tsconfig.json", "check", 1)
        self.assertIn("--singleThreaded", cmd1)
        self.assertEqual(cmd1[cmd1.index("--singleThreaded") + 1], "true")
        self.assertEqual(cmd1[cmd1.index("--checkers") + 1], "1")
        self.assertEqual(cmd1[cmd1.index("--composite") + 1], "false")
        self.assertIn("--noEmit", cmd1)

        cmd16 = bench_run.build_command("tsgo", Path("/bin/tsc"), "src/tsconfig.json", "listFilesOnly", 16)
        self.assertEqual(cmd16[cmd16.index("--singleThreaded") + 1], "false")
        self.assertEqual(cmd16[cmd16.index("--checkers") + 1], "16")
        self.assertEqual(cmd16[cmd16.index("--composite") + 1], "false")
        self.assertIn("--listFilesOnly", cmd16)

        cmd_bun = bench_run.build_command("bun", Path("/bin/bun"), "apps/server/tsconfig.json", "check", 8)
        self.assertEqual(cmd_bun[:4], ["/bin/bun", "check", "--no-script", "--all"])
        self.assertIn("--threads=8", cmd_bun)

    def test_summarize_samples_computes_medians_and_ranges(self):
        samples = [
            {"status": "ok", "wall_s": 2.4, "cpu_s": 16.0, "rss_kib": 2 * 1024 * 1024, "errors": 6},
            {"status": "ok", "wall_s": 2.0, "cpu_s": 15.0, "rss_kib": 3 * 1024 * 1024, "errors": 6},
            {"status": "ok", "wall_s": 2.2, "cpu_s": 15.5, "rss_kib": 2 * 1024 * 1024, "errors": 6},
        ]
        summary = bench_run.summarize_samples(samples)
        self.assertEqual(summary["status"], "ok")
        self.assertEqual(summary["rounds"], 3)
        self.assertEqual(summary["attempted"], 3)
        self.assertEqual(summary["failed"], 0)
        self.assertEqual(summary["wall_median_s"], 2.2)
        self.assertEqual(summary["wall_min_s"], 2.0)
        self.assertEqual(summary["wall_max_s"], 2.4)
        self.assertEqual(summary["cpu_median_s"], 15.5)
        self.assertEqual(summary["rss_median_gib"], 2.0)
        self.assertEqual(summary["errors"], 6)

    def test_summarize_samples_marks_mixed_outcomes_partial(self):
        samples = [
            {"status": "ok", "wall_s": 2.2, "cpu_s": 15.5, "rss_kib": 2 * 1024 * 1024, "errors": 6},
            {"status": "timeout", "wall_s": 300.0, "cpu_s": 0.0, "rss_kib": 0, "errors": None},
            {"status": "exit 137", "wall_s": 1.0, "cpu_s": 0.0, "rss_kib": 0, "errors": None},
        ]
        summary = bench_run.summarize_samples(samples)
        self.assertEqual(summary["status"], "partial")
        self.assertEqual(summary["rounds"], 1)
        self.assertEqual(summary["attempted"], 3)
        self.assertEqual(summary["failed"], 2)
        self.assertEqual(summary["failure_statuses"], ["exit 137", "timeout"])
        self.assertEqual(summary["wall_median_s"], 2.2)

        rows = [
            {"tool": "tspp", "threads": 16, **summary},
            {"tool": "tsgo", "threads": 16, "status": "ok", "rounds": 3, "attempted": 3, "failed": 0,
             "failure_statuses": [], "wall_median_s": 10.0, "wall_min_s": 9.8, "wall_max_s": 10.2,
             "cpu_median_s": 75.0, "rss_median_gib": 6.8, "errors": 6},
        ]
        table = bench_run.format_markdown_table(rows, "t3code", "check", [16], ["tspp", "tsgo"])
        self.assertIn("| tspp | 16 | 1/3 (exit 137, timeout) | 2.20 | - | 15.50 | 2.00 | 6 | - |", table)

    def test_measure_once_counts_diagnostics_and_exits(self):
        script = 'import sys; print("a.ts(1,1): error TS2322: bad"); print("b.ts(2,3): error TS2304: missing"); sys.exit(2)'
        result = bench_run.measure_once([sys.executable, "-c", script], Path.cwd(), timeout_s=10)
        self.assertEqual(result["status"], "ok")
        self.assertEqual(result["errors"], 2)
        self.assertGreaterEqual(result["wall_s"], 0.0)
        self.assertGreater(result["rss_kib"], 0)

    def test_measure_once_terminates_child_group_on_interrupt(self):
        # Print pid immediately then sleep; interrupt on the first line read and confirm process is gone.
        script = "import os, sys, time; print(os.getpid(), flush=True); time.sleep(60)"
        child_pid = []

        real_popen = bench_run.subprocess.Popen

        class InterruptingStdout:
            def __init__(self, stream):
                self._stream = stream
                self.closed = False

            def __iter__(self):
                line = self._stream.readline()
                child_pid.append(int(line.strip()))
                raise KeyboardInterrupt

            def close(self):
                self.closed = True
                self._stream.close()

        def wrapped_popen(*args, **kwargs):
            p = real_popen(*args, **kwargs)
            p.stdout = InterruptingStdout(p.stdout)
            return p

        with mock.patch.object(bench_run.subprocess, "Popen", side_effect=wrapped_popen):
            with self.assertRaises(KeyboardInterrupt):
                bench_run.measure_once([sys.executable, "-c", script], Path.cwd(), timeout_s=10)

        self.assertEqual(len(child_pid), 1)
        # Reaped child must no longer exist.
        for _ in range(20):
            try:
                os.kill(child_pid[0], 0)
            except ProcessLookupError:
                break
            time.sleep(0.01)
        with self.assertRaises(ProcessLookupError):
            os.kill(child_pid[0], 0)

    def test_tspp_provenance_does_not_attribute_supplied_binary_to_head(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake_bin = Path(tmp) / "tspp"
            fake_bin.write_bytes(b"binary-bytes")
            supplied = bench_run.tspp_provenance(bench_run.ROOT, fake_bin, built_here=False)
            self.assertIsNone(supplied["tspp_commit"])
            self.assertIsNone(supplied["tspp_dirty"])
            self.assertEqual(len(supplied["tspp_bin_sha256"]), 64)

            labeled = bench_run.tspp_provenance(bench_run.ROOT, fake_bin, built_here=False, explicit_commit="abc123")
            self.assertEqual(labeled["tspp_commit"], "abc123")

            built = bench_run.tspp_provenance(bench_run.ROOT, fake_bin, built_here=True)
            self.assertIsNotNone(built["tspp_commit"])
            self.assertIsInstance(built["tspp_dirty"], bool)

    def test_format_markdown_table_includes_tsgo_ratio(self):
        rows = [
            {"tool": "tspp", "threads": 16, "status": "ok", "rounds": 3, "attempted": 3, "failed": 0,
             "failure_statuses": [], "wall_median_s": 2.0, "wall_min_s": 1.9, "wall_max_s": 2.1,
             "cpu_median_s": 16.0, "rss_median_gib": 5.5, "errors": 6},
            {"tool": "tsgo", "threads": 16, "status": "ok", "rounds": 3, "attempted": 3, "failed": 0,
             "failure_statuses": [], "wall_median_s": 10.0, "wall_min_s": 9.8, "wall_max_s": 10.2,
             "cpu_median_s": 75.0, "rss_median_gib": 6.8, "errors": 6},
        ]
        table = bench_run.format_markdown_table(rows, "t3code", "check", [16], ["tspp", "tsgo"])
        self.assertIn("| tspp | 16 | 3/3 | 2.00 | 1.90-2.10 | 16.00 | 5.50 | 6 | 0.20x |", table)
        self.assertIn("| tsgo | 16 | 3/3 | 10.00 | 9.80-10.20 | 75.00 | 6.80 | 6 | 1.00x |", table)

    def test_load_projects_custom_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tsconfig.json").write_text("{}\n")
            projects = bench_run.load_projects(bench_run.MANIFEST, root, None, root, "tsconfig.json")
            self.assertIn(root.name, projects)
            self.assertEqual(projects[root.name]["config"], "tsconfig.json")


if __name__ == "__main__":
    unittest.main()
