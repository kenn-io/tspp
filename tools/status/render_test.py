#!/usr/bin/env python3
"""Tests for the dashboard's Markdown subset. Run: python3 -m unittest discover -s tools/status -p '*_test.py'"""

import tempfile
import unittest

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


if __name__ == "__main__":
    unittest.main()
