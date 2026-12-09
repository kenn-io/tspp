#!/usr/bin/env python3
"""Tests for the dashboard's Markdown subset. Run: python3 -m unittest discover -s tools/status -p '*_test.py'"""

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


if __name__ == "__main__":
    unittest.main()
