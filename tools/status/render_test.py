#!/usr/bin/env python3
"""Tests for the dashboard's Markdown subset. Run: python3 -m unittest discover -s tools/status -p '*_test.py'"""

import re
import tempfile
import unittest

import benchmarks
import render


class MarkdownToHtmlTest(unittest.TestCase):
    def test_deeper_headings_render_at_their_level(self):
        self.assertEqual(render.markdown_to_html("#### Details\n\nText."), "<h4>Details</h4>\n<p>Text.</p>")

    def test_a_paragraph_line_starting_with_a_hash_is_text(self):
        self.assertEqual(render.markdown_to_html("#tag and more"), "<p>#tag and more</p>")

    def test_a_paragraph_stops_at_a_table(self):
        out = render.markdown_to_html("Before.\n| a |\n| ---: |\n| 1 |")
        self.assertTrue(out.startswith("<p>Before.</p>\n<div class=\"table-wrap\">"), out)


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


if __name__ == "__main__":
    unittest.main()
