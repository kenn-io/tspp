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

    def test_strip_milestone_m4_preserves_apple_m4(self):
        text = "Apple M4 runs fast. Store prototype (M4a) and M4 step 3a and M4 step 0, part 2."
        cleaned = render.strip_milestone_m4(text)
        self.assertIn("Apple M4", cleaned)
        self.assertNotIn("M4a", cleaned)
        self.assertNotIn("M4 step", cleaned)
        self.assertIn("Shared-store step 3a", cleaned)
        self.assertIn("Shared-store census, part 2", cleaned)

    def test_strip_markdown_section_drops_only_target_h2(self):
        md = "# Benchmarks\n\nIntro.\n\n## Latest comparison\n\n### Sub\nTable.\n\n## Tradeoffs\n\nBody.\n"
        trimmed = render.strip_markdown_section(md, "Latest comparison")
        self.assertIn("Intro.", trimmed)
        self.assertNotIn("Latest comparison", trimmed)
        self.assertNotIn("Table.", trimmed)
        self.assertIn("## Tradeoffs", trimmed)
        self.assertIn("Body.", trimmed)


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


class BenchmarkComponentsTest(unittest.TestCase):
    def test_log_ticks_use_1_2_5_and_thin_for_wide_ranges(self):
        self.assertEqual(benchmarks.log_ticks(1.71, 39.61), [1.0, 2.0, 5.0, 10.0, 20.0, 50.0])
        self.assertEqual(benchmarks.log_ticks(0.156, 0.989), [0.1, 0.2, 0.5, 1.0])
        self.assertEqual(benchmarks.log_ticks(0.05, 50.0), [0.01, 0.1, 1.0, 10.0, 100.0])
        ticks = benchmarks.log_ticks(2.0, 2.0)
        self.assertLess(ticks[0], 2.0)
        self.assertGreater(ticks[-1], 2.0)

    def test_trend_plots_equal_ratios_with_equal_vertical_spacing(self):
        rounds = [
            {
                "date": "2026-12-07T00:00:00+00:00",
                "platform": "linux-x86_64",
                "tspp_commit": "aaaa1111",
                "results": [
                    {"project": "p", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 100.0},
                    {"project": "p", "phase": "check", "tool": "tspp", "threads": 16, "status": "ok", "wall_s": 10.0},
                ],
            },
            {
                "date": "2026-12-08T00:00:00+00:00",
                "platform": "linux-x86_64",
                "tspp_commit": "bbbb2222",
                "results": [
                    {"project": "p", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 10.0},
                    {"project": "p", "phase": "check", "tool": "tspp", "threads": 16, "status": "ok", "wall_s": 1.0},
                ],
            },
        ]
        svg = benchmarks.trend(rounds, "p", "check")
        cy_values = [float(m) for m in re.findall(r'cy="([0-9.]+)"', svg)]
        self.assertEqual(cy_values, [24.0, 78.0, 78.0, 132.0])

    def test_trend_line_breaks_when_the_cpu_changes(self):
        def run(day, cpu, wall_s):
            return {"date": f"2026-12-{day:02}T00:00:00+00:00", "cpu": cpu, "results": [
                {"project": "p", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": wall_s}]}

        threadripper = "AMD Ryzen Threadripper PRO 5995WX 64-Cores"
        epyc = "AMD EPYC 7763 64-Core Processor"
        rounds = [run(7, None, 9.0), run(8, threadripper, 8.0), run(9, epyc, 10.0), run(10, epyc, 9.0)]
        svg = benchmarks.trend(rounds, "p", "check")
        self.assertEqual(svg.count("<circle"), 4)
        self.assertEqual(svg.count('<line class="series'), 2)
        self.assertIn("ok · AMD EPYC 7763</title>", svg)

    def test_comparison_uses_dynamic_threads_speedup_and_bolds_leaders(self):
        rows = [
            {"tool": "tspp", "threads": 10, "status": "ok", "wall_s": 2.0, "user_s": 15.0, "sys_s": 1.0,
             "rss_kib": 4 * 1024 * 1024, "errors": 6},
            {"tool": "tsgo", "threads": 10, "status": "ok", "wall_s": 10.0, "user_s": 70.0, "sys_s": 5.0,
             "rss_kib": 6 * 1024 * 1024, "errors": 6},
            {"tool": "bun", "threads": 10, "status": "ok", "wall_s": 1.5, "user_s": 10.0, "sys_s": 0.5,
             "rss_kib": 1 * 1024 * 1024, "errors": 5},
        ]
        html_out = benchmarks.comparison(rows, include_cpu=True)
        self.assertIn("<caption>10 threads</caption>", html_out)
        self.assertIn("CPU (s)", html_out)
        self.assertIn("Peak RSS (GiB)", html_out)
        self.assertIn("5.0×", html_out)
        self.assertIn("1.0×", html_out)
        self.assertIn("<strong>1.50</strong>", html_out)
        self.assertIn("<strong>1.00</strong>", html_out)
        self.assertNotIn("vs tsgo</small>", html_out)

    def test_merge_rounds_preserves_other_platforms_and_prefers_more_rounds(self):
        existing = [
            {"date": "2026-12-10T12:00:00+00:00", "platform": "darwin-arm64", "tspp_commit": "77d1355",
             "rounds": 3, "results": []},
            {"date": "2026-12-09T12:00:00+00:00", "platform": "linux-x86_64", "tspp_commit": "b5b4821",
             "rounds": 1, "results": []},
            {"date": "2026-12-10T12:35:00+00:00", "platform": "linux-x86_64",
             "tspp_commit": "77d13551704903271c81f3964e6abb7850c97efa", "rounds": 1, "results": []},
        ]
        incoming = [
            {"date": "2026-12-10T12:39:00+00:00", "platform": "linux-x86_64", "tspp_commit": "77d1355",
             "rounds": 3, "results": []},
            {"date": "2026-12-10T12:45:00+00:00", "tspp_commit": "77d13551704903271c81f3964e6abb7850c97efa",
             "rounds": 1, "results": []},
        ]
        merged = benchmarks.merge_rounds(existing, incoming)
        linux_77 = [r for r in merged if r["platform"] == "linux-x86_64" and r["tspp_commit"].startswith("77d1355")]
        self.assertEqual(len(linux_77), 1)
        self.assertEqual(linux_77[0]["rounds"], 3)
        latest = dict(benchmarks.latest_by_platform(merged))
        self.assertEqual(set(latest.keys()), {"linux-x86_64", "darwin-arm64"})
        self.assertEqual(latest["linux-x86_64"]["tspp_commit"], "77d1355")
        self.assertEqual(latest["darwin-arm64"]["tspp_commit"], "77d1355")

    def test_single_point_trend_centers_horizontally(self):
        rounds = [{
            "date": "2026-12-10T12:39:44+00:00",
            "platform": "darwin-arm64",
            "tspp_commit": "77d1355",
            "results": [
                {"project": "p", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 6.0},
            ],
        }]
        svg = benchmarks.trend(rounds, "p", "check")
        self.assertIn('cx="244.00"', svg)
        self.assertIn('text-anchor="middle"', svg)

    def test_read_run_json_preserves_unknown_binary_provenance(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "run.json"
            p.write_text(json.dumps({
                "metadata": {
                    "date": "2026-12-10T14:00:00+00:00",
                    "rounds": 3,
                    "tspp_commit": None,
                    "runner_commit": "77d13551704903271c81f3964e6abb7850c97efa",
                    "versions": {"tspp": "0.0.0"},
                    "projects": {"vscode": {"config": "src/tsconfig.json", "commit": "9cf0128b"}},
                },
                "results": [
                    {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1,
                     "status": "ok", "wall_median_s": 13.0, "cpu_median_s": 13.0, "samples": []},
                ],
            }))
            rec = benchmarks.read_run_json(p, "linux-x86_64", "Custom")
            self.assertEqual(rec["tspp_commit"], "")
            self.assertEqual(rec["runner_commit"], "77d13551704903271c81f3964e6abb7850c97efa")

            # Must not overwrite a genuine measurement for runner_commit.
            existing = [{
                "date": "2026-12-10T12:39:43+00:00",
                "platform": "linux-x86_64",
                "tspp_commit": "77d1355",
                "rounds": 3,
                "results": [
                    {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1,
                     "status": "ok", "wall_s": 12.72},
                ],
            }]
            merged = benchmarks.merge_rounds(existing, [rec])
            self.assertEqual(len(merged), 2)
            committed = [r for r in merged if r["tspp_commit"] == "77d1355"]
            self.assertEqual(committed[0]["results"][0]["wall_s"], 12.72)

    def test_merge_rounds_preserves_disjoint_phases_for_same_commit(self):
        existing = [{
            "date": "2026-12-10T12:39:43+00:00",
            "platform": "linux-x86_64",
            "tspp_commit": "77d1355",
            "rounds": 3,
            "projects": {"vscode": {"config": "src/tsconfig.json", "commit": "9cf0128b"}},
            "results": [
                {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 12.72},
                {"project": "vscode", "phase": "listFilesOnly", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 2.25},
            ],
        }]
        check_only = [{
            "date": "2026-12-10T15:00:00+00:00",
            "platform": "linux-x86_64",
            "tspp_commit": "77d1355",
            "rounds": 3,
            "projects": {"vscode": {"config": "src/tsconfig.json", "commit": "9cf0128b"}},
            "results": [
                {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 12.50},
            ],
        }]
        merged = benchmarks.merge_rounds(existing, check_only)
        self.assertEqual(len(merged), 1)
        by_phase = {r["phase"]: r for r in merged[0]["results"]}
        self.assertEqual(by_phase["check"]["wall_s"], 12.50)
        self.assertEqual(by_phase["listFilesOnly"]["wall_s"], 2.25)

    def test_merge_rounds_upgrades_preserved_weaker_cells_on_later_stronger_import(self):
        one_round_both = [{
            "date": "2026-12-10T12:00:00+00:00",
            "platform": "linux-x86_64",
            "tspp_commit": "77d1355",
            "rounds": 1,
            "results": [
                {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 14.0},
                {"project": "vscode", "phase": "listFilesOnly", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 2.6},
            ],
        }]
        three_round_check = [{
            "date": "2026-12-10T12:30:00+00:00",
            "platform": "linux-x86_64",
            "tspp_commit": "77d1355",
            "rounds": 3,
            "results": [
                {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 12.72},
            ],
        }]
        two_round_fe = [{
            "date": "2026-12-10T12:45:00+00:00",
            "platform": "linux-x86_64",
            "tspp_commit": "77d1355",
            "rounds": 2,
            "results": [
                {"project": "vscode", "phase": "listFilesOnly", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 2.25},
            ],
        }]
        step1 = benchmarks.merge_rounds(one_round_both, three_round_check)
        step2 = benchmarks.merge_rounds(step1, two_round_fe)
        by_phase = {r["phase"]: r for r in step2[0]["results"]}
        self.assertEqual(by_phase["check"]["wall_s"], 12.72)
        self.assertEqual(by_phase["listFilesOnly"]["wall_s"], 2.25)

    def test_merge_rounds_does_not_mix_incompatible_builds_or_workloads(self):
        pgo_both = [{
            "date": "2026-12-10T12:39:43+00:00",
            "platform": "linux-x86_64",
            "tspp_commit": "77d1355",
            "build_label": "PGO + BOLT",
            "rounds": 3,
            "projects": {"vscode": {"config": "src/tsconfig.json", "commit": "9cf0128b"}},
            "versions": {"tsgo": "7.1.0-beta"},
            "results": [
                {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 12.72},
                {"project": "vscode", "phase": "listFilesOnly", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 2.25},
            ],
        }]
        release_check = [{
            "date": "2026-12-10T15:00:00+00:00",
            "platform": "linux-x86_64",
            "tspp_commit": "77d1355",
            "build_label": "Release",
            "rounds": 3,
            "projects": {"vscode": {"config": "src/tsconfig.json", "commit": "9cf0128b"}},
            "versions": {"tsgo": "7.1.0-beta"},
            "results": [
                {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 15.50},
            ],
        }]
        diff_project_commit = [{
            "date": "2026-12-10T16:00:00+00:00",
            "platform": "linux-x86_64",
            "tspp_commit": "77d1355",
            "build_label": "PGO + BOLT",
            "rounds": 3,
            "projects": {"vscode": {"config": "src/tsconfig.json", "commit": "deadbeef"}},
            "versions": {"tsgo": "7.1.0-beta"},
            "results": [
                {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok", "wall_s": 12.40},
            ],
        }]
        merged_build = benchmarks.merge_rounds(pgo_both, release_check)
        self.assertEqual(len(merged_build), 2)
        rel = [r for r in merged_build if r["build_label"] == "Release"][0]
        self.assertEqual([r["phase"] for r in rel["results"]], ["check"])

        merged_proj = benchmarks.merge_rounds(pgo_both, diff_project_commit)
        self.assertEqual(len(merged_proj), 2)
        new_proj = [r for r in merged_proj if r["projects"]["vscode"]["commit"] == "deadbeef"][0]
        self.assertEqual([r["phase"] for r in new_proj["results"]], ["check"])

    def test_apple_silicon_metadata_adapts_to_imported_chip_model(self):
        m5_run = {
            "date": "2026-12-12T18:00:00+00:00",
            "platform": "darwin-arm64",
            "tspp_commit": "28b1b0b",
            "build_label": "PGO",
            "cpu": "Apple M5 Max",
            "available_cpus": 16,
            "rounds": 3,
            "versions": {"tspp": "0.0.0", "tsgo": "7.1.0-beta"},
            "projects": {"vscode": {"config": "src/tsconfig.json", "commit": "9cf0128b"}},
            "results": [
                {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok",
                 "wall_s": 4.50, "cpu_s": 4.50, "rss_kib": 3500000, "errors": 359},
                {"project": "vscode", "phase": "check", "tool": "tsgo", "threads": 1, "status": "ok",
                 "wall_s": 11.00, "cpu_s": 13.00, "rss_kib": 4800000, "errors": 371},
            ],
        }
        meta = benchmarks.platform_meta("darwin-arm64", m5_run)
        self.assertEqual(meta["tab"], "Apple M5 Max")
        self.assertEqual(meta["hash"], "apple-silicon")
        self.assertEqual(meta["short"], "Apple M5 Max · 16 cores")
        self.assertIn("Apple M5 Max · 16 cores · macOS arm64", meta["hardware"])
        overview = render.build_overview_page([], [m5_run], "7.1.1-rc")
        self.assertIn("Apple M5 Max", overview)
        self.assertNotIn("Apple M4", overview)


class MultiPageSiteRenderTest(unittest.TestCase):
    def _sample_rounds(self):
        return [
            {
                "date": "2026-12-10T12:39:43+00:00",
                "platform": "linux-x86_64",
                "tspp_commit": "77d13551",
                "build_label": "PGO + BOLT",
                "rounds": 3,
                "versions": {"tspp": "0.0.0", "tsgo": "7.1.0-beta"},
                "projects": {"vscode": {"config": "src/tsconfig.json", "commit": "9cf0128b"}},
                "results": [
                    {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok",
                     "wall_s": 12.72, "cpu_s": 12.72, "rss_kib": 4445962, "errors": 359},
                    {"project": "vscode", "phase": "check", "tool": "tsgo", "threads": 1, "status": "ok",
                     "wall_s": 35.02, "cpu_s": 42.24, "rss_kib": 4760535, "errors": 371},
                    {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 16, "status": "ok",
                     "wall_s": 1.71, "cpu_s": 16.60, "rss_kib": 5997854, "errors": 359},
                    {"project": "vscode", "phase": "check", "tool": "tsgo", "threads": 16, "status": "ok",
                     "wall_s": 5.67, "cpu_s": 63.77, "rss_kib": 7119831, "errors": 371},
                    {"project": "vscode", "phase": "listFilesOnly", "tool": "tspp", "threads": 1, "status": "ok",
                     "wall_s": 2.25, "cpu_s": 2.23, "rss_kib": 2663383, "errors": 0},
                    {"project": "vscode", "phase": "listFilesOnly", "tool": "tsgo", "threads": 1, "status": "ok",
                     "wall_s": 6.21, "cpu_s": 8.49, "rss_kib": 2275409, "errors": 0},
                    {"project": "vscode", "phase": "listFilesOnly", "tool": "tspp", "threads": 16, "status": "ok",
                     "wall_s": 0.38, "cpu_s": 2.87, "rss_kib": 2956984, "errors": 0},
                    {"project": "vscode", "phase": "listFilesOnly", "tool": "tsgo", "threads": 16, "status": "ok",
                     "wall_s": 1.17, "cpu_s": 11.21, "rss_kib": 2338324, "errors": 0},
                ],
            },
            {
                "date": "2026-12-10T12:39:44+00:00",
                "platform": "darwin-arm64",
                "tspp_commit": "77d13551",
                "build_label": "PGO",
                "rounds": 3,
                "versions": {"tspp": "0.0.0", "tsgo": "7.1.0-beta"},
                "projects": {"vscode": {"config": "src/tsconfig.json", "commit": "9cf0128b"}},
                "results": [
                    {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 1, "status": "ok",
                     "wall_s": 6.04, "cpu_s": 6.03, "rss_kib": 3743416, "errors": 359},
                    {"project": "vscode", "phase": "check", "tool": "tsgo", "threads": 1, "status": "ok",
                     "wall_s": 13.04, "cpu_s": 16.20, "rss_kib": 5075107, "errors": 371},
                    {"project": "vscode", "phase": "check", "tool": "tspp", "threads": 10, "status": "ok",
                     "wall_s": 1.59, "cpu_s": 11.95, "rss_kib": 4645191, "errors": 359},
                    {"project": "vscode", "phase": "check", "tool": "tsgo", "threads": 10, "status": "ok",
                     "wall_s": 4.32, "cpu_s": 34.71, "rss_kib": 6448742, "errors": 371},
                ],
            },
        ]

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
            # No generic KPI tiles or 2x2 marketing card grid on the homepage.
            self.assertNotIn('class="tiles"', index_html)
            self.assertNotIn('class="cards"', index_html)
            self.assertNotIn("Checker port", index_html)
            # Compact conformance chart retains endpoint dot without repeating the count label.
            self.assertNotIn('class="end-label"', index_html)
            self.assertIn('<circle class="dot"', index_html)
            status_html = (out / "status.html").read_text()
            self.assertNotIn("Conformance ratchet", status_html)
            arch_html = (out / "architecture.html").read_text()
            self.assertIn('id="shared-store-parallel-checker"', arch_html)
            self.assertIn('class="arch-diagram"', arch_html)
            self.assertIn("Read full architecture.md", arch_html)
            self.assertIn("Read full parallel-checker.md", arch_html)
            bench_html = (out / "benchmarks.html").read_text()
            datasets = re.findall(r'href="([^"/]+\.csv)"', bench_html)
            self.assertTrue(datasets)
            for name in datasets:
                self.assertEqual((out / name).read_bytes(), (render.ROOT / "docs/research" / name).read_bytes())
            status_data = json.loads((out / "status.json").read_text())
            self.assertEqual(status_data["site"], "https://tspp.kenn.io/")
            self.assertGreater(status_data["history"][-1]["passing"], 0)

    def test_renders_dual_platform_tables_and_switcher(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            hist = root / "history.jsonl"
            hist.write_text("\n".join(json.dumps(r) for r in self._sample_rounds()) + "\n")
            out = root / "site"
            render.main(["--out", str(out), "--bench-history", str(hist), "--site-data", ""])
            index_html = (out / "index.html").read_text()
            self.assertIn("Speed against tsgo", index_html)
            self.assertIn("Linux x86-64", index_html)
            self.assertIn("Apple M4", index_html)
            self.assertIn("16 threads", index_html)
            self.assertIn("10 threads", index_html)
            self.assertIn('id="plat-darwin-arm64"', index_html)
            self.assertIn("2.2× to 3.3×", index_html)
            bench_html = (out / "benchmarks.html").read_text()
            self.assertIn('id="results"', bench_html)
            for target in re.findall(r'href="(?:benchmarks\.html)?#([^"]+)"', bench_html):
                self.assertIn(f'id="{target}"', bench_html)
            self.assertIn("Front end only", bench_html)
            # Duplicate Markdown Latest comparison section must be stripped when live results render.
            self.assertNotIn('id="latest-comparison"', bench_html)
            status_data = json.loads((out / "status.json").read_text())
            self.assertEqual(len(status_data["benchmarks"]), 2)

    def test_falls_back_to_checked_in_site_data_in_shallow_ci_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            snap = root / "site-data.json"
            snap.write_text(json.dumps({
                "main": "77d1355",
                "history": [
                    {"sha": "aaa1111", "date": "2026-12-06", "subject": "early", "passing": 100},
                    {"sha": "bbb2222", "date": "2026-12-08", "subject": "full", "passing": 14077},
                ],
                "packages": [
                    {"package": "checker", "total": 3000, "ported": 2520,
                     "files": [{"file": "checker.go", "total": 3000, "ported": 2520}]},
                ],
                "benchmarks": self._sample_rounds(),
            }))
            out = root / "site"
            missing_go = root / "no-ts-ref"
            empty_xdg = root / "empty-xdg"
            with mock.patch.object(render, "GO_ROOT", missing_go), \
                 mock.patch.object(render, "git", side_effect=OSError("no git")), \
                 mock.patch.dict(os.environ, {"XDG_DATA_HOME": str(empty_xdg)}):
                render.main(["--out", str(out), "--site-data", str(snap)])
            status_data = json.loads((out / "status.json").read_text())
            self.assertEqual(status_data["main"], "77d1355")
            self.assertEqual(len(status_data["history"]), 2)
            self.assertEqual(status_data["packages"][0]["package"], "checker")
            self.assertEqual(len(status_data["benchmarks"]), 2)
            self.assertIn("Apple M4", (out / "index.html").read_text())
            self.assertIn("84%", (out / "status.html").read_text())


class MergeHistoryTest(unittest.TestCase):
    def test_shallow_boundary_inserts_before_overlapping_successor(self):
        fallback = [
            {"sha": "aaa1111", "date": "2026-12-06", "subject": "early", "passing": 100},
            {"sha": "bbb2222", "date": "2026-12-07", "subject": "mid", "passing": 14048},
            {"sha": "ccc3333", "date": "2026-12-08", "subject": "latest", "passing": 14077},
        ]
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
