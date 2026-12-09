#!/usr/bin/env python3
"""Tests for bench/run.py and bench/projects.json. Run: python3 -m unittest discover -s bench -p '*_test.py'"""

import json
import sys
import tempfile
import unittest
from pathlib import Path

import run as bench_run


class ProjectsManifestTest(unittest.TestCase):
    def test_manifest_lists_public_https_repos_and_full_commits(self):
        data = json.loads(bench_run.MANIFEST.read_text())
        self.assertIn("vscode", data["projects"])
        self.assertIn("t3code", data["projects"])
        self.assertIn("typescript", data["train"])
        for group in ("projects", "train"):
            for name, entry in data[group].items():
                self.assertTrue(entry["repo"].startswith("https://github.com/"), f"{name}: {entry['repo']}")
                self.assertEqual(len(entry["commit"]), 40, f"{name} commit must be a 40-hex SHA")
                self.assertTrue(entry["config"].endswith(".json"), f"{name} config")
                self.assertIn("--ignore-scripts", entry["install"], f"{name} must disable lifecycle scripts")


class BenchmarkRunHelpersTest(unittest.TestCase):
    def test_build_command_handles_single_and_multi_thread(self):
        cmd1 = bench_run.build_command("tspp", Path("/bin/tspp"), "src/tsconfig.json", "check", 1)
        self.assertIn("--singleThreaded", cmd1)
        self.assertEqual(cmd1[cmd1.index("--singleThreaded") + 1], "true")
        self.assertEqual(cmd1[cmd1.index("--checkers") + 1], "1")
        self.assertIn("--noEmit", cmd1)

        cmd16 = bench_run.build_command("tsgo", Path("/bin/tsc"), "src/tsconfig.json", "listFilesOnly", 16)
        self.assertEqual(cmd16[cmd16.index("--singleThreaded") + 1], "false")
        self.assertEqual(cmd16[cmd16.index("--checkers") + 1], "16")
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
        self.assertEqual(summary["wall_median_s"], 2.2)
        self.assertEqual(summary["wall_min_s"], 2.0)
        self.assertEqual(summary["wall_max_s"], 2.4)
        self.assertEqual(summary["cpu_median_s"], 15.5)
        self.assertEqual(summary["rss_median_gib"], 2.0)
        self.assertEqual(summary["errors"], 6)

    def test_measure_once_counts_diagnostics_and_exits(self):
        script = 'import sys; print("a.ts(1,1): error TS2322: bad"); print("b.ts(2,3): error TS2304: missing"); sys.exit(2)'
        result = bench_run.measure_once([sys.executable, "-c", script], Path.cwd(), timeout_s=10)
        self.assertEqual(result["status"], "ok")
        self.assertEqual(result["errors"], 2)
        self.assertGreaterEqual(result["wall_s"], 0.0)
        self.assertGreater(result["rss_kib"], 0)

    def test_format_markdown_table_includes_tsgo_ratio(self):
        rows = [
            {"tool": "tspp", "threads": 16, "status": "ok", "rounds": 3, "wall_median_s": 2.0,
             "wall_min_s": 1.9, "wall_max_s": 2.1, "cpu_median_s": 16.0, "rss_median_gib": 5.5, "errors": 6},
            {"tool": "tsgo", "threads": 16, "status": "ok", "rounds": 3, "wall_median_s": 10.0,
             "wall_min_s": 9.8, "wall_max_s": 10.2, "cpu_median_s": 75.0, "rss_median_gib": 6.8, "errors": 6},
        ]
        table = bench_run.format_markdown_table(rows, "t3code", "check", [16], ["tspp", "tsgo"])
        self.assertIn("| tspp | 16 | 2.00 | 1.90-2.10 | 16.00 | 5.50 | 6 | 0.20x |", table)
        self.assertIn("| tsgo | 16 | 10.00 | 9.80-10.20 | 75.00 | 6.80 | 6 | 1.00x |", table)

    def test_load_projects_custom_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tsconfig.json").write_text("{}\n")
            projects = bench_run.load_projects(bench_run.MANIFEST, root, None, root, "tsconfig.json")
            self.assertIn(root.name, projects)
            self.assertEqual(projects[root.name]["config"], "tsconfig.json")


if __name__ == "__main__":
    unittest.main()
