#!/usr/bin/env python3
"""Tests for the tspp.kenn.io static site generator. Run: python3 -m unittest discover -s tools/status -p '*_test.py'"""

import json
import os
import re
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import benchmarks
import render


class MarkdownToHtmlTest(unittest.TestCase):
    def test_deeper_headings_render_at_their_level(self):
        self.assertEqual(render.markdown_to_html("#### Details\n\nText."), "<h4>Details</h4>\n<p>Text.</p>")

    def test_a_paragraph_line_starting_with_a_hash_is_text(self):
        self.assertEqual(render.markdown_to_html("#tag and more"), "<p>#tag and more</p>")

    def test_a_paragraph_stops_at_a_table(self):
        out = render.markdown_to_html("Before.\n| a |\n| ---: |\n| 1 |")
        self.assertTrue(out.startswith('<p>Before.</p>\n<div class="table-wrap">'), out)

    def test_links_and_inline_code_render_without_corrupting_code(self):
        out = render.markdown_to_html("See [parallel](parallel-checker.md) and `*not italic*` and **bold**.")
        self.assertIn('<a href="architecture.html#shared-store-parallel-checker">parallel</a>', out)
        self.assertIn("<code>*not italic*</code>", out)
        self.assertIn("<strong>bold</strong>", out)

    def test_ordered_lists_and_heading_ids(self):
        out = render.markdown_to_html("## Goals & scope\n\n1. First item\n2. Second item", min_heading=2, add_ids=True)
        self.assertIn('<h2 id="goals-scope">Goals &amp; scope</h2>', out)
        self.assertIn("<ol><li>First item</li><li>Second item</li></ol>", out)


class ParseCheckLogTest(unittest.TestCase):
    def test_reads_the_gate_summary_of_each_stage(self):
        with tempfile.NamedTemporaryFile("w", suffix=".log") as log:
            log.write("check: the gcc preset failed (build/gate/preset-gcc.log):\n"
                      "check: program passed (320s): all 13196 configs identical\n"
                      "check: scan unchanged since a passing run, skipped\n"
                      "check: checker failed (build/gate/checker.log):\n"
                      "unrelated line\n")
            log.flush()
            self.assertEqual(render.parse_check_log(log.name), [
                ("program", "passed: all 13196 configs identical"),
                ("scan", "unchanged since a passing run"),
                ("checker", "failed"),
            ])


class BenchmarkTrendLogScaleTest(unittest.TestCase):
    def test_log_ticks_use_1_2_5_and_thin_for_wide_ranges(self):
        self.assertEqual(benchmarks.log_ticks(1.71, 39.61), [1.0, 2.0, 5.0, 10.0, 20.0, 50.0])
        self.assertEqual(benchmarks.log_ticks(0.156, 0.989), [0.1, 0.2, 0.5, 1.0])
        self.assertEqual(benchmarks.log_ticks(0.05, 50.0), [0.01, 0.1, 1.0, 10.0, 100.0])
        # Single or identical values still produce a non-degenerate range.
        ticks = benchmarks.log_ticks(2.0, 2.0)
        self.assertLess(ticks[0], 2.0)
        self.assertGreater(ticks[-1], 2.0)

    def test_trend_plots_equal_ratios_with_equal_vertical_spacing(self):
        rounds = [
            {
                "date": "2026-12-07T00:00:00+00:00",
                "tspp_commit": "aaaa1111",
                "results": [
                    {"project": "p", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 100.0},
                    {"project": "p", "phase": "check", "tool": "tspp", "threads": 16, "status": "ok", "wall_s": 10.0},
                ],
            },
            {
                "date": "2026-12-08T00:00:00+00:00",
                "tspp_commit": "bbbb2222",
                "results": [
                    {"project": "p", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 10.0},
                    {"project": "p", "phase": "check", "tool": "tspp", "threads": 16, "status": "ok", "wall_s": 1.0},
                ],
            },
        ]
        svg = benchmarks.trend(rounds, "p", "check")
        # 1s, 10s, 100s span two equal decades across [132, 24] -> y = 132, 78, 24.
        cy_values = [float(m) for m in re.findall(r'cy="([0-9.]+)"', svg)]
        self.assertEqual(cy_values, [24.0, 78.0, 78.0, 132.0])

    def test_comparison_includes_cpu_and_peak_rss(self):
        rows = [
            {"tool": "tspp", "threads": 16, "status": "ok", "wall_s": 2.0, "user_s": 15.0, "sys_s": 1.0,
             "rss_kib": 5 * 1024 * 1024, "errors": 6},
            {"tool": "tsgo", "threads": 16, "status": "ok", "wall_s": 10.0, "user_s": 70.0, "sys_s": 5.0,
             "rss_kib": 7 * 1024 * 1024, "errors": 6},
        ]
        html_out = benchmarks.comparison(rows)
        self.assertIn("CPU (s)", html_out)
        self.assertIn("RSS (GiB)", html_out)
        self.assertIn("16.00", html_out)
        self.assertIn("5.00", html_out)


class MultiPageSiteRenderTest(unittest.TestCase):
    def test_renders_all_pages_for_tspp_kenn_io(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "site"
            render.main(["--out", str(out), "--bench-history", "", "--site-data", ""])
            for name in ("index.html", "architecture.html", "benchmarks.html", "status.html",
                         "style.css", "icon.svg", "status.json"):
                self.assertTrue((out / name).is_file(), f"missing {name}")
                self.assertGreater((out / name).stat().st_size, 0, f"empty {name}")
            index_html = (out / "index.html").read_text()
            self.assertIn('rel="canonical" href="https://tspp.kenn.io/"', index_html)
            # Without live bar charts, the fallback table carries both 1t and 16t times so benchmark tiles are omitted.
            self.assertNotIn("VS Code src (16t)", index_html)
            self.assertNotIn("t3code server (1t / 16t)", index_html)
            arch_html = (out / "architecture.html").read_text()
            self.assertIn('id="shared-store-parallel-checker"', arch_html)
            status_data = json.loads((out / "status.json").read_text())
            self.assertEqual(status_data["site"], "https://tspp.kenn.io/")
            self.assertGreater(status_data["history"][-1]["passing"], 0)

    def test_renders_live_charts_when_bench_history_provided(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            hist = root / "history.jsonl"
            sample_round = {
                "date": "2026-12-09T14:48:47+00:00",
                "tspp_commit": "b5b4821af8236a16",
                "tspp_build": "PGO and BOLT",
                "versions": {"tspp": "0.0.0", "tsgo": "7.1.0-beta"},
                "projects": {"vscode": {"config": "src/tsconfig.json", "commit": "9cf0128b"}},
                "results": [
                    {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok",
                     "wall_s": 13.1, "user_s": 12.7, "sys_s": 0.4, "rss_kib": 4487905, "errors": 359},
                    {"project": "vscode", "phase": "check", "tool": "tsgo", "threads": 1, "status": "ok",
                     "wall_s": 39.8, "user_s": 36.4, "sys_s": 3.4, "rss_kib": 4991221, "errors": 371},
                    {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 16, "status": "ok",
                     "wall_s": 1.71, "user_s": 17.0, "sys_s": 1.0, "rss_kib": 6291456, "errors": 359},
                    {"project": "vscode", "phase": "check", "tool": "tsgo", "threads": 16, "status": "ok",
                     "wall_s": 5.69, "user_s": 53.5, "sys_s": 5.2, "rss_kib": 6920601, "errors": 371},
                ],
            }
            hist.write_text(json.dumps(sample_round) + "\n")
            out = root / "site"
            render.main(["--out", str(out), "--bench-history", str(hist), "--site-data", ""])
            index_html = (out / "index.html").read_text()
            self.assertIn('class="chart hbars"', index_html)
            self.assertIn("1.71s", index_html)
            # Tiles show 1-thread times only, not duplicating the 16-thread bar chart.
            self.assertIn("VS Code src (1t)", index_html)
            self.assertNotIn("VS Code src (16t)", index_html)
            bench_html = (out / "benchmarks.html").read_text()
            self.assertIn('id="live-benchmarks"', bench_html)
            self.assertIn("RSS (GiB)", bench_html)
            status_data = json.loads((out / "status.json").read_text())
            self.assertEqual(len(status_data["benchmarks"]), 1)

    def test_falls_back_to_checked_in_site_data_in_shallow_ci_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            snap = root / "site-data.json"
            snap.write_text(json.dumps({
                "main": "0c9b615",
                "history": [
                    {"sha": "aaa1111", "date": "2026-12-06", "subject": "early", "passing": 100},
                    {"sha": "bbb2222", "date": "2026-12-08", "subject": "full", "passing": 14077},
                ],
                "packages": [
                    {"package": "checker", "total": 3000, "ported": 2520,
                     "files": [{"file": "checker.go", "total": 3000, "ported": 2520}]},
                ],
                "benchmarks": [{
                    "date": "2026-12-09T14:48:47+00:00",
                    "tspp_commit": "b5b4821af8236a16",
                    "tspp_build": "PGO and BOLT",
                    "versions": {"tspp": "0.0.0", "tsgo": "7.1.0-beta"},
                    "projects": {"vscode": {"config": "src/tsconfig.json", "commit": "9cf0128b"}},
                    "results": [
                        {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 16, "status": "ok",
                         "wall_s": 1.71, "user_s": 17.0, "sys_s": 1.0, "rss_kib": 6291456, "errors": 359},
                        {"project": "vscode", "phase": "check", "tool": "tsgo", "threads": 16, "status": "ok",
                         "wall_s": 5.69, "user_s": 53.5, "sys_s": 5.2, "rss_kib": 6920601, "errors": 371},
                    ],
                }],
            }))
            out = root / "site"
            missing_go = root / "no-ts-ref"
            empty_xdg = root / "empty-xdg"
            with mock.patch.object(render, "GO_ROOT", missing_go), \
                 mock.patch.object(render, "git", side_effect=OSError("no git")), \
                 mock.patch.dict(os.environ, {"XDG_DATA_HOME": str(empty_xdg)}):
                render.main(["--out", str(out), "--site-data", str(snap)])
            status_data = json.loads((out / "status.json").read_text())
            self.assertEqual(status_data["main"], "0c9b615")
            self.assertEqual(len(status_data["history"]), 2)
            self.assertEqual(status_data["packages"][0]["package"], "checker")
            self.assertEqual(len(status_data["benchmarks"]), 1)
            self.assertIn("84%", (out / "index.html").read_text())
            self.assertIn("1.71s", (out / "index.html").read_text())


class MergeHistoryTest(unittest.TestCase):
    def test_shallow_boundary_inserts_before_overlapping_successor(self):
        fallback = [
            {"sha": "aaa1111", "date": "2026-12-06", "subject": "early", "passing": 100},
            {"sha": "bbb2222", "date": "2026-12-07", "subject": "mid", "passing": 14048},
            {"sha": "ccc3333", "date": "2026-12-08", "subject": "latest", "passing": 14077},
        ]
        # A shallow boundary commit between bbb2222 and ccc3333 appears before ccc3333 in git log.
        live = [
            {"sha": "8d2e501", "date": "2026-12-08", "subject": "boundary", "passing": 14048},
            {"sha": "ccc3333", "date": "2026-12-08", "subject": "latest", "passing": 14077},
        ]
        merged = render.merge_history(live, fallback)
        self.assertEqual([p["sha"] for p in merged], ["aaa1111", "bbb2222", "8d2e501", "ccc3333"])
        self.assertEqual(merged[-1]["passing"], 14077)

    def test_shallow_history_does_not_drop_older_fallback_when_lengths_match(self):
        fallback = [
            {"sha": "aaa1111", "date": "2026-12-06", "subject": "early", "passing": 100},
            {"sha": "bbb2222", "date": "2026-12-07", "subject": "mid", "passing": 14048},
            {"sha": "ccc3333", "date": "2026-12-08", "subject": "prev", "passing": 14077},
        ]
        live = [
            {"sha": "8d2e501", "date": "2026-12-08", "subject": "boundary", "passing": 14048},
            {"sha": "ccc3333", "date": "2026-12-08", "subject": "prev", "passing": 14077},
            {"sha": "ddd4444", "date": "2026-12-09", "subject": "new", "passing": 14090},
        ]
        merged = render.merge_history(live, fallback)
        self.assertEqual([p["sha"] for p in merged], ["aaa1111", "bbb2222", "8d2e501", "ccc3333", "ddd4444"])
        self.assertEqual(merged[-1]["passing"], 14090)

    def test_non_overlapping_shallow_history_orders_newest_last(self):
        fallback = [
            {"sha": "aaa1111", "date": "2026-12-06", "subject": "early", "passing": 100},
            {"sha": "ccc3333", "date": "2026-12-08", "subject": "prev", "passing": 14077},
        ]
        newer_live = [{"sha": "ddd4444", "date": "2026-12-09", "subject": "new", "passing": 14090}]
        older_live = [{"sha": "8d2e501", "date": "2026-12-07", "subject": "old", "passing": 14048}]
        self.assertEqual([p["sha"] for p in render.merge_history(newer_live, fallback)],
                         ["aaa1111", "ccc3333", "ddd4444"])
        self.assertEqual([p["sha"] for p in render.merge_history(older_live, fallback)],
                         ["8d2e501", "aaa1111", "ccc3333"])


if __name__ == "__main__":
    unittest.main()
