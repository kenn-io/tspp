#!/usr/bin/env python3
"""Summarize a census report (TSPP_CENSUS_OUT, see src/checker/census.hpp).

For each event: how many times it happened, in how many files, and the share of the total check time that falls in
files where it happened at least once. That share is an upper bound on what a serial last round for that event
would take: shared work is charged to the first file that needs it, so early files carry more than their own cost.
Events outside a file's check are reported under <none>, which has no check time.

Usage: tools/census/summarize.py <report.tsv> [--exclude event,...]
"""

import argparse
import csv
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("report")
    parser.add_argument("--exclude", default="", help="events left out of the 'any event' line, comma-separated")
    args = parser.parse_args()
    rows = list(csv.DictReader(open(args.report), delimiter="\t"))
    if not rows:
        sys.exit("empty report")
    events = [c for c in rows[0] if c not in ("file", "check_us")]
    total = sum(int(r["check_us"]) for r in rows)
    checked = sum(1 for r in rows if int(r["check_us"]) > 0)
    print(f"files checked {checked}, total check time {total / 1e6:.2f} s")

    def share(files):
        return 100 * sum(int(r["check_us"]) for r in files) / max(total, 1)

    for e in events:
        files = [r for r in rows if int(r[e]) > 0]
        count = sum(int(r[e]) for r in rows)
        none = sum(int(r[e]) for r in rows if r["file"] == "<none>")
        print(f"  {e:26s} events {count:>10,}  (<none> {none:>7,})  files {len(files):>5}  share {share(files):5.1f}%")
    excluded = {e for e in args.exclude.split(",") if e}
    kept = [e for e in events if e not in excluded]
    files = [r for r in rows if any(int(r[e]) > 0 for e in kept)]
    label = "any event" + (f" except {', '.join(sorted(excluded))}" if excluded else "")
    print(f"  {label}: files {len(files)}, share {share(files):.1f}%")


if __name__ == "__main__":
    main()
