#!/usr/bin/env python3
"""Render the tspp.kenn.io static site: overview, architecture, benchmarks, and port status.

usage: tools/status/render.py [--out DIR] [--update-data] [--failures FILE] [--summary LINE]
                              [--check-log FILE] [--bench-history FILE] [--site-data FILE] [--site-url URL]

Zero external dependencies (Python 3 standard library only). Outputs index.html,
architecture.html, benchmarks.html, status.html, style.css, icon.svg, and status.json.
"""

import argparse
import collections
import datetime
import html
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

import benchmarks

ROOT = Path(__file__).resolve().parents[2]
GO_ROOT = ROOT / "ts-ref" / "tsc" / "internal"
PASSING = "tools/conformance/passing.txt"
DEFAULT_SITE_DATA = ROOT / "tools/status/data/site-data.json"
DEFAULT_SITE_URL = "https://tspp.kenn.io/"

# Map repository-relative Markdown links into static site pages when rendering docs.
DOC_LINK_MAP = {
    "architecture.md": "architecture.html",
    "design/architecture.md": "architecture.html",
    "parallel-checker.md": "architecture.html#shared-store-parallel-checker",
    "design/parallel-checker.md": "architecture.html#shared-store-parallel-checker",
    "benchmarks.md": "benchmarks.html",
    "../benchmarks.md": "benchmarks.html",
    "research/rust-ports-and-cpp.md": "benchmarks.html#measurements-archive",
    "../research/rust-ports-and-cpp.md": "benchmarks.html#measurements-archive",
    "../research/m4-checker-state-inventory.md": "architecture.html#shared-store-parallel-checker",
    "../bench/README.md": "benchmarks.html#run-the-benchmarks-yourself",
}


def git(*args):
    return subprocess.run(["git", *args], cwd=ROOT, capture_output=True, text=True, check=True).stdout


def read_pin():
    pin_path = ROOT / "cmake/Pin.cmake"
    if not pin_path.is_file():
        return "7.1.1-rc", ""
    text = pin_path.read_text()
    ver = re.search(r'TSPP_TS_VERSION\s+"([^"]+)"', text)
    sha = re.search(r'TSPP_TS_COMMIT\s+"([^"]+)"', text)
    return (ver.group(1) if ver else "7.1.1-rc"), (sha.group(1) if sha else "")


def load_site_data(path):
    if not path:
        return {}
    p = Path(path)
    if not p.is_file():
        return {}
    return json.loads(p.read_text())


def merge_history(live_points, fallback_points):
    if not fallback_points:
        return list(live_points)
    if not live_points:
        return list(fallback_points)

    fallback_index = {p["sha"]: i for i, p in enumerate(fallback_points)}
    anchors = []
    last_fi = -1
    for li, point in enumerate(live_points):
        fi = fallback_index.get(point["sha"])
        if fi is not None and fi > last_fi:
            anchors.append((fi, li))
            last_fi = fi

    if not anchors:
        if live_points[-1].get("date", "") < fallback_points[-1].get("date", ""):
            ordered = list(live_points) + list(fallback_points)
        else:
            ordered = list(fallback_points) + list(live_points)
        merged, seen = [], set()
        for point in ordered:
            if point["sha"] not in seen:
                merged.append(point)
                seen.add(point["sha"])
        return merged

    merged, seen = [], set()

    def add(point):
        if point["sha"] not in seen:
            merged.append(point)
            seen.add(point["sha"])

    f_cursor = 0
    l_cursor = 0
    for fi, li in anchors:
        for point in fallback_points[f_cursor:fi]:
            add(point)
        for point in live_points[l_cursor:li]:
            add(point)
        add(live_points[li])
        f_cursor = fi + 1
        l_cursor = li + 1

    for point in fallback_points[f_cursor:]:
        add(point)
    for point in live_points[l_cursor:]:
        add(point)
    return merged


def conformance_history(fallback=None):
    points = []
    try:
        ref = "origin/main"
        try:
            git("rev-parse", "--verify", ref)
        except subprocess.CalledProcessError:
            ref = "HEAD"
        for line in git("log", "--first-parent", "--format=%H %cs %s", ref, "--", PASSING).splitlines():
            sha, date, subject = line.split(" ", 2)
            count = sum(1 for entry in git("show", f"{sha}:{PASSING}").splitlines() if entry.strip())
            points.append({"sha": sha[:7], "date": date, "subject": subject, "passing": count})
        points.reverse()
        # The passing list counted syntax and binding diagnostics until the checker skeleton made every configuration
        # that reaches unported checker code fail; the history starts there, at its lowest point.
        if points:
            start = min(range(len(points)), key=lambda k: points[k]["passing"])
            points = points[start:]
    except (OSError, subprocess.CalledProcessError):
        points = []
    return merge_history(points, fallback)


def parse_failures(path):
    """Return (failing configs, unported reason counts, sole-blocker counts, mismatches)."""
    failing = 0
    reasons = collections.Counter()
    sole = collections.Counter()
    mismatches = []
    current = None
    unported = False

    def finish():
        if current is not None and not unported:
            mismatches.append(current)

    for line in Path(path).read_text(errors="replace").splitlines():
        if line.startswith("FAIL "):
            finish()
            current = line[5:].strip()
            unported = False
            failing += 1
        elif line.startswith("UNPORTED: ") and current is not None:
            unported = True
            names = [name.strip() for name in line[len("UNPORTED: "):].split(",") if name.strip()]
            reasons.update(names)
            if len(names) == 1:
                sole[names[0]] += 1
    finish()
    return failing, reasons, sole, mismatches


def parse_summary(line):
    numbers = {kind: int(count) for count, kind in re.findall(r"(\d+) (passed|failed|skipped)", line or "")}
    unported = re.search(r"\((\d+) unported\)", line or "")
    if unported:
        numbers["unported"] = int(unported.group(1))
    return numbers


def parse_check_log(path):
    """The result of each --full stage, from the summary line scripts/check.sh prints for it."""
    stages = []
    for line in Path(path).read_text(errors="replace").splitlines():
        if match := re.match(r"^check: ([a-z-]+) passed \([^)]*\): (.*)$", line):
            stages.append((match.group(1), f"passed: {match.group(2)}"))
        elif match := re.match(r"^check: ([a-z-]+) unchanged since a passing run", line):
            stages.append((match.group(1), "unchanged since a passing run"))
        elif match := re.match(r"^check: ([a-z-]+) failed \(", line):
            stages.append((match.group(1), "failed"))
    return stages


GO_FUNC = re.compile(r"^func (?:\([^)]*\) )?([A-Za-z_]\w*)\s*[\[(]", re.M)
CPP_DEF = re.compile(r"^[A-Za-z_][\w:<>,*& ]*?\b(?:\w+::)?([A-Za-z_]\w*)\(", re.M)


def lower_first(name):
    return name[:1].lower() + name[1:]


def completeness(fallback=None):
    if not GO_ROOT.is_dir():
        return list(fallback) if fallback else []
    rows = []
    for src_dir in sorted(p for p in (ROOT / "src").iterdir() if p.is_dir()):
        go_dir = GO_ROOT / src_dir.name
        if not go_dir.is_dir():
            continue
        defined = set()
        for path in list(src_dir.glob("*.cpp")) + list(src_dir.glob("*.hpp")) + list(src_dir.glob("*.inc")):
            for match in CPP_DEF.finditer(path.read_text(errors="replace")):
                defined.add(match.group(1))
        files = []
        for go_file in sorted(go_dir.glob("*.go")):
            if go_file.name.endswith("_test.go"):
                continue
            names = [lower_first(n) for n in GO_FUNC.findall(go_file.read_text(errors="replace"))]
            if not names:
                continue
            ported = sum(1 for n in names if n in defined or n[:1].upper() + n[1:] in defined)
            files.append({"file": go_file.name, "total": len(names), "ported": ported})
        total = sum(f["total"] for f in files)
        ported = sum(f["ported"] for f in files)
        if total:
            rows.append({"package": src_dir.name, "total": total, "ported": ported, "files": files})
    return rows


def slugify(text):
    plain = re.sub(r"`([^`]+)`", r"\1", text)
    plain = re.sub(r"[^a-zA-Z0-9]+", "-", plain.lower()).strip("-")
    return plain or "section"


def rewrite_link(href):
    if href.startswith(("http://", "https://", "#", "mailto:")):
        return href
    path_part, _, frag = href.partition("#")
    mapped = DOC_LINK_MAP.get(path_part)
    if mapped:
        if frag and "#" not in mapped:
            return f"{mapped}#{frag}"
        return mapped
    return href


def inline(text):
    # Extract inline code spans first so link/bold/italic regexes never rewrite inside code.
    codes = []

    def stash_code(match):
        codes.append(f"<code>{html.escape(match.group(1))}</code>")
        return f"\x00CODE{len(codes) - 1}\x00"

    text = re.sub(r"`([^`]+)`", stash_code, text)
    text = html.escape(text)

    def render_link(match):
        label = match.group(1)
        href = html.unescape(match.group(2))
        target = html.escape(rewrite_link(href), quote=True)
        return f'<a href="{target}">{label}</a>'

    text = re.sub(r"\[([^\]]+)\]\(([^)]+)\)", render_link, text)
    text = re.sub(r"\*\*([^*]+)\*\*", r"<strong>\1</strong>", text)
    text = re.sub(r"(?<!\w)\*([^*]+)\*(?!\w)", r"<em>\1</em>", text)

    for idx, snippet in enumerate(codes):
        text = text.replace(f"\x00CODE{idx}\x00", snippet)
    return text


def markdown_to_html(markdown, heading_offset=0, min_heading=3, add_ids=False, strip_h1=False):
    out = []
    lines = markdown.strip("\n").splitlines()
    i = 0
    seen_ids = collections.Counter()
    while i < len(lines):
        line = lines[i]
        if heading := re.match(r"(#{1,6}) (.*)", line):
            raw_level = len(heading.group(1))
            if strip_h1 and raw_level == 1:
                i += 1
                continue
            level = min(6, max(min_heading, raw_level + heading_offset))
            title = heading.group(2)
            if add_ids:
                slug = slugify(title)
                seen_ids[slug] += 1
                hid = slug if seen_ids[slug] == 1 else f"{slug}-{seen_ids[slug]}"
                out.append(f'<h{level} id="{hid}">{inline(title)}</h{level}>')
            else:
                out.append(f"<h{level}>{inline(title)}</h{level}>")
            i += 1
        elif line.startswith("|"):
            rows = []
            while i < len(lines) and lines[i].startswith("|"):
                rows.append([cell.strip() for cell in lines[i].strip().strip("|").split("|")])
                i += 1
            header, body = rows[0], rows[2:]
            aligns = ["num" if cell.endswith(":") else "" for cell in rows[1]] if len(rows) > 1 else []
            out.append('<div class="table-wrap"><table><thead><tr>')
            out.extend(f'<th class="{aligns[k] if k < len(aligns) else ""}">{inline(c)}</th>'
                       for k, c in enumerate(header))
            out.append("</tr></thead><tbody>")
            for row in body:
                out.append("<tr>" + "".join(
                    f'<td class="{aligns[k] if k < len(aligns) else ""}">{inline(c)}</td>'
                    for k, c in enumerate(row)) + "</tr>")
            out.append("</tbody></table></div>")
        elif line.strip() == "":
            i += 1
        elif line.strip() == "---":
            out.append("<hr>")
            i += 1
        elif line.startswith("```"):
            lang = line[3:].strip()
            i += 1
            block = []
            while i < len(lines) and not lines[i].startswith("```"):
                block.append(lines[i])
                i += 1
            i += 1
            cls = f' class="lang-{html.escape(lang)}"' if lang else ""
            out.append(f"<pre{cls}><code>{html.escape(chr(10).join(block))}</code></pre>")
        elif line.startswith("> "):
            quote = []
            while i < len(lines) and lines[i].startswith("> "):
                quote.append(lines[i][2:])
                i += 1
            out.append(f"<blockquote><p>{inline(' '.join(quote))}</p></blockquote>")
        elif re.match(r"^- ", line):
            items = []
            while i < len(lines) and (re.match(r"^- ", lines[i]) or re.match(r"^  +\S", lines[i])):
                if lines[i].startswith("- "):
                    items.append([lines[i][2:].strip()])
                elif re.match(r"^  +- ", lines[i]):
                    # Keep nested bullets legible as sub-clauses within the parent item.
                    items[-1].append("· " + lines[i].lstrip()[2:].strip())
                else:
                    items[-1].append(lines[i].strip())
                i += 1
            out.append("<ul>" + "".join(f"<li>{inline(' '.join(item))}</li>" for item in items) + "</ul>")
        elif re.match(r"^\d+\. ", line):
            items = []
            while i < len(lines) and (re.match(r"^\d+\. ", lines[i]) or re.match(r"^  +\S", lines[i])):
                if m := re.match(r"^\d+\. (.*)", lines[i]):
                    items.append([m.group(1).strip()])
                elif re.match(r"^  +- ", lines[i]):
                    items[-1].append("· " + lines[i].lstrip()[2:].strip())
                else:
                    items[-1].append(lines[i].strip())
                i += 1
            out.append("<ol>" + "".join(f"<li>{inline(' '.join(item))}</li>" for item in items) + "</ol>")
        else:
            para = [line]
            i += 1
            while (
                i < len(lines)
                and lines[i].strip()
                and not lines[i].startswith(("|", "```", "> ", "- "))
                and not re.match(r"#{1,6} ", lines[i])
                and not re.match(r"^\d+\. ", lines[i])
                and lines[i].strip() != "---"
            ):
                para.append(lines[i])
                i += 1
            out.append(f"<p>{inline(' '.join(para))}</p>")
    return "\n".join(out)


def measurements_html():
    path = ROOT / "docs/research/rust-ports-and-cpp.md"
    if not path.is_file():
        return "<p>No measurements recorded.</p>"
    text = path.read_text()
    start = text.find("## tspp measurements")
    if start < 0:
        return "<p>No measurements recorded.</p>"
    body = text[start:].split("\n", 1)[1]
    following = re.search(r"^## ", body, re.M)
    if following:
        body = body[: following.start()]
    return markdown_to_html(body, min_heading=3)


def history_chart(points):
    if len(points) < 2:
        return ""
    width, height = 720, 240
    left, right, top, bottom = 56, 16, 16, 32
    values = [p["passing"] for p in points]
    vmax = max(values)
    step = 1000
    ymax = ((vmax // step) + 1) * step
    xs = [left + (width - left - right) * k / (len(points) - 1) for k in range(len(points))]
    ys = [top + (height - top - bottom) * (1 - v / ymax) for v in values]
    grid = []
    for tick in range(0, ymax + 1, step * (2 if ymax > 8000 else 1)):
        y = top + (height - top - bottom) * (1 - tick / ymax)
        grid.append(f'<line class="grid" x1="{left}" x2="{width - right}" y1="{y:.1f}" y2="{y:.1f}"/>'
                    f'<text class="tick" x="{left - 8}" y="{y + 4:.1f}" text-anchor="end">{tick:,}</text>')
    path = " ".join(f"{'M' if k == 0 else 'L'}{x:.1f},{y:.1f}" for k, (x, y) in enumerate(zip(xs, ys)))
    dots = []
    for x, y, p in zip(xs, ys, points):
        label = html.escape(f"{p['date']} · {p['passing']:,} passing · {p['subject']}")
        dots.append(f'<g class="pt"><circle class="hit" cx="{x:.1f}" cy="{y:.1f}" r="12"><title>{label}</title></circle>'
                    f'<circle class="dot" cx="{x:.1f}" cy="{y:.1f}" r="4"/></g>')
    first = points[0]["date"]
    last = points[-1]["date"]
    return f'''<svg class="chart" viewBox="0 0 {width} {height}" role="img" aria-label="Passing conformance configurations per merged change">
{''.join(grid)}
<line class="axis" x1="{left}" x2="{width - right}" y1="{height - bottom}" y2="{height - bottom}"/>
<text class="tick" x="{left}" y="{height - 10}">{first}</text>
<text class="tick" x="{width - right}" y="{height - 10}" text-anchor="end">{last}</text>
<path class="line" d="{path}"/>
{''.join(dots)}
</svg>'''


def latest_metric(rounds, project, threads, tool="tspp"):
    if not rounds:
        return None
    for r in rounds[-1].get("results", []):
        if (r.get("project"), r.get("phase"), r.get("tool"), r.get("threads")) == (project, "check", tool, threads):
            if benchmarks.measured(r):
                return r
    return None


def page_shell(*, title, description, active, body, head, generated, site_url, canonical_path=""):
    nav_items = [
        ("index", "index.html", "Overview"),
        ("architecture", "architecture.html", "Architecture"),
        ("benchmarks", "benchmarks.html", "Benchmarks"),
        ("status", "status.html", "Status"),
    ]
    nav_parts = []
    for key, href, label in nav_items:
        current = ' aria-current="page"' if key == active else ""
        nav_parts.append(f'<a href="{href}"{current}>{label}</a>')
    nav_html = "".join(nav_parts)
    canonical = site_url.rstrip("/") + "/" + canonical_path.lstrip("/")
    return f"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{html.escape(title)}</title>
<meta name="description" content="{html.escape(description)}">
<link rel="canonical" href="{html.escape(canonical)}">
<link rel="icon" type="image/svg+xml" href="icon.svg">
<link rel="stylesheet" href="style.css">
</head>
<body>
<header class="site-header">
  <div class="header-inner">
    <a class="brand" href="index.html">
      <img src="icon.svg" width="28" height="28" alt="">
      <span>tspp</span>
    </a>
    <nav aria-label="Primary">{nav_html}</nav>
  </div>
</header>
<main>
{body}
</main>
<footer class="site-footer">
  <div class="footer-inner">
    <p><strong>tspp.kenn.io</strong> · Apache License 2.0, Copyright (c) 2026 Kenn Software, Inc. · Derivative port of Microsoft TypeScript 7 (see <code>NOTICE</code>).</p>
    <p class="muted">Main at <code>{html.escape(head)}</code> · Generated {html.escape(generated)} · <a href="status.json">status.json</a></p>
  </div>
</footer>
</body>
</html>
"""


def build_overview_page(history, packages, rounds, ts_version, ts_commit):
    passing_main = history[-1]["passing"] if history else 0
    checker = next((p for p in packages if p["package"] == "checker"), None)
    bars = benchmarks.overview_bars(rounds[-1]) if rounds else ""

    tiles = [
        ("Conformance baselines", f"{passing_main:,}", "compiler and conformance configs matching tsgo"),
    ]
    if bars:
        # The 16-thread chart below shows 16-thread times and memory; tiles show 1-thread times only.
        vscode_1 = latest_metric(rounds, "vscode", 1, "tspp")
        vscode_go_1 = latest_metric(rounds, "vscode", 1, "tsgo")
        if vscode_1 and vscode_go_1:
            speedup = vscode_go_1["wall_s"] / vscode_1["wall_s"]
            tiles.append(("VS Code src (1t)", f"{vscode_1['wall_s']:.2f} s",
                          f"{speedup:.1f}x faster than tsgo ({vscode_go_1['wall_s']:.2f} s)"))
        t3_1 = latest_metric(rounds, "t3code", 1, "tspp")
        t3_go_1 = latest_metric(rounds, "t3code", 1, "tsgo")
        if t3_1 and t3_go_1:
            speedup1 = t3_go_1["wall_s"] / t3_1["wall_s"]
            tiles.append(("t3code server (1t)", f"{t3_1['wall_s']:.2f} s",
                          f"{speedup1:.1f}x faster than tsgo ({t3_go_1['wall_s']:.2f} s)"))

    if checker:
        tiles.append(("Checker port", f"{100 * checker['ported'] / checker['total']:.0f}%",
                      f"{checker['ported']:,} of {checker['total']:,} Go functions ported"))

    tiles_html = '<section class="tiles">' + "".join(
        f'<div class="tile"><div class="tile-label">{html.escape(a)}</div>'
        f'<div class="tile-value">{html.escape(b)}</div>'
        f'<div class="tile-note">{html.escape(c)}</div></div>'
        for a, b, c in tiles
    ) + "</section>"

    bench_block = ""
    if bars:
        latest = rounds[-1]
        bench_block = (
            '<section><h2>16-thread snapshot</h2>'
            f'<p class="lede">Latest recorded run (<code>{html.escape(latest["tspp_commit"][:8])}</code>, '
            f'{html.escape(latest.get("tspp_build", "release build"))}). '
            '<a href="benchmarks.html">Full tables, memory breakdown, and caveats</a>.</p>'
            f'{bars}</section>'
        )

    if not bench_block:
        bench_block = (
            '<section><h2>Benchmark snapshot (PGO + BOLT)</h2>'
            '<p class="lede">Recorded on Linux x86-64 (16 CPUs, held-out PGO + BOLT training). '
            'tsrs and bun check use less peak memory. <a href="benchmarks.html">Read full tables and caveats</a>.</p>'
            '<div class="table-wrap"><table><thead><tr><th>Project</th><th>Threads</th>'
            '<th class="num">tspp</th><th class="num">tsgo</th><th class="num">tsrs</th>'
            '<th class="num">tsc-rs</th><th class="num">bun check</th></tr></thead><tbody>'
            '<tr><td>VS Code <code>src</code></td><td>1 / 16</td>'
            '<td class="num">13.10 / 1.71 s</td><td class="num">39.83 / 5.69 s</td>'
            '<td class="num">11.18 / 1.80 s</td><td class="num">17.09 / 2.71 s</td>'
            '<td class="num">17.55 / 1.55 s</td></tr>'
            '<tr><td>t3code <code>apps/server</code></td><td>1 / 16</td>'
            '<td class="num">5.12 / 2.17 s</td><td class="num">24.20 / 10.89 s</td>'
            '<td class="num">5.30 / 2.32 s</td><td class="num">12.66 / 3.45 s</td>'
            '<td class="num">8.97 / 1.53 s</td></tr>'
            '</tbody></table></div></section>'
        )

    pin_short = f"{ts_version} ({ts_commit[:10]})" if ts_commit else ts_version
    return f"""<section class="hero">
  <h1>TypeScript 7 type checking in C++20</h1>
  <p class="hero-lead">tspp ports Microsoft's Go TypeScript 7 compiler (<code>tsgo</code>, pinned at
  <code>{html.escape(pin_short)}</code>) to C++20 and oneTBB. It targets byte-identical diagnostics,
  fast single-thread execution without garbage collection, and many-core scaling.</p>
  <div class="actions">
    <a class="btn btn-primary" href="architecture.html">Read architecture</a>
    <a class="btn" href="benchmarks.html">Benchmarks &amp; caveats</a>
    <a class="btn" href="status.html">Port status</a>
  </div>
</section>
{tiles_html}
{bench_block}
<section>
  <h2>How tspp is built</h2>
  <div class="cards">
    <div class="card">
      <h3>Arena-allocated C++20</h3>
      <p>Bump-allocating arenas backed by <code>mimalloc</code> v3.6.1 own AST nodes, symbols, and types.
      <code>checker::Type</code> stays 32 bytes (half a cache line, no virtual dispatch), and pointer-sized link
      entries live inline inside radix pages.</p>
    </div>
    <div class="card">
      <h3>Parallel front end on oneTBB</h3>
      <p>Files scan, parse, and bind on the same worker thread while trees stay warm in cache, then settle into
      tsgo's exact depth-first program order. Type checking runs across <code>CheckerPool</code> workers partitioned
      by import affinity.</p>
    </div>
    <div class="card">
      <h3>Verification</h3>
      <p>Every stage compares byte-for-byte against Go programs built from <code>microsoft/TypeScript</code> at the
      pin: scanner, parser, binder, JSDoc, tsconfig, program order, 14,077 conformance baselines, and full checks on
      VS Code and t3code.</p>
    </div>
    <div class="card">
      <h3>Next: shared-store parallel checker</h3>
      <p>Independent checkers duplicate work on generic-heavy projects like t3code (3.0x CPU at 16 threads). The
      <code>src/store/</code> commit-protocol prototype and <code>TSPP_CENSUS</code> instrumentation lay the base for
      sharing types across threads. <a href="architecture.html#shared-store-parallel-checker">See the design</a>.</p>
    </div>
  </div>
</section>
<section>
  <h2>Build and reproduce benchmarks</h2>
  <p class="lede">Requires Clang 21 (or GCC 15), CMake 3.28+, and Ninja. C++ dependencies fetch at configure time at
  pinned SHA-256 versions.</p>
  <pre><code>scripts/ts-ref.sh setup
cmake --preset release
cmake --build build/release --target tspp

# Clone pinned public projects (VS Code, t3code) and compare against tsgo, tsrs, tsc-rs, and bun
bench/setup.sh
python3 bench/run.py --rounds 3</code></pre>
  <p><a href="benchmarks.html#run-the-benchmarks-yourself">Full benchmark setup and PGO + BOLT instructions</a>.</p>
</section>
"""


def build_architecture_page():
    arch_md = (ROOT / "docs/design/architecture.md").read_text()
    par_md = (ROOT / "docs/design/parallel-checker.md").read_text()
    arch_html = markdown_to_html(arch_md, min_heading=2, add_ids=True, strip_h1=True)
    par_html = markdown_to_html(par_md, min_heading=3, heading_offset=1, add_ids=True, strip_h1=True)
    return f"""<section class="page-head">
  <h1>Architecture</h1>
  <nav class="subnav" aria-label="On this page">
    <a href="#goals-and-scope">Goals</a>
    <a href="#pipeline-and-source-layout">Pipeline</a>
    <a href="#memory-and-ownership">Memory</a>
    <a href="#front-end">Front end</a>
    <a href="#type-checker">Checker</a>
    <a href="#verification">Verification</a>
    <a href="#shared-store-parallel-checker">Shared-store parallel checker</a>
  </nav>
</section>
<article class="prose">
{arch_html}
<hr>
<h2 id="shared-store-parallel-checker">Shared-store parallel checker design</h2>
{par_html}
</article>
"""


def build_benchmarks_page(rounds):
    bench_md = (ROOT / "docs/benchmarks.md").read_text()
    bench_doc_html = markdown_to_html(bench_md, min_heading=2, add_ids=True, strip_h1=True)
    live_html = benchmarks.section(rounds) if rounds else ""
    archive_html = measurements_html()
    return f"""<section class="page-head">
  <h1>Benchmarks</h1>
  <nav class="subnav" aria-label="On this page">
    <a href="#latest-comparison-pgo-bolt">Latest comparison</a>
    <a href="#where-tspp-leads-and-where-competitors-lead">Tradeoffs</a>
    <a href="#release-build-vs-pgo-bolt">PGO + BOLT</a>
    <a href="#methodology-and-caveats">Methodology</a>
    <a href="#run-the-benchmarks-yourself">Run it yourself</a>
    <a href="#measurements-archive">History log</a>
  </nav>
</section>
<article class="prose">
{bench_doc_html}
</article>
{live_html}
<section id="measurements-archive">
  <h2>Detailed measurements log</h2>
  <p class="lede">Source: <code>docs/research/rust-ports-and-cpp.md</code>.</p>
  <details>
    <summary>Scanner, parser, allocator, cache tuning, checker pool, census, store prototype</summary>
    <div class="prose archive-body">{archive_html}</div>
  </details>
</section>
"""


def build_status_page(history, summary, failures, stages, packages, rounds, label):
    passing_main = history[-1]["passing"] if history else 0
    checked = summary.get("passed", 0) + summary.get("failed", 0)
    tiles = [("Passing on main", f"{passing_main:,}", "configurations in passing.txt")]
    if summary:
        tiles.append(("Latest run", f"{summary.get('passed', 0):,}",
                      f"{label or 'run'}: passing of {checked:,} checked; {summary.get('skipped', 0):,} skipped"))
    if failures:
        tiles.append(("Baseline mismatches", f"{len(failures[3])}", "must be 0 to merge"))
    checker = next((p for p in packages if p["package"] == "checker"), None)
    if checker:
        tiles.append(("Checker functions", f"{100 * checker['ported'] / checker['total']:.0f}%",
                      f"{checker['ported']:,} of {checker['total']:,} Go functions have a C++ definition"))

    parts = ['<section class="page-head"><h1>Port status</h1></section>']
    parts.append('<section class="tiles">' + "".join(
        f'<div class="tile"><div class="tile-label">{html.escape(a)}</div><div class="tile-value">{html.escape(b)}</div>'
        f'<div class="tile-note">{html.escape(c)}</div></div>' for a, b, c in tiles) + "</section>")

    parts.append('<section><h2>Conformance over time</h2><p class="lede">tsgo compiler and conformance test '
                 'configurations whose errors match tsgo exactly, at each merge to main since tests reaching '
                 'unfinished code began counting as failures.</p>')
    parts.append(history_chart(history))
    parts.append('<details><summary>Table view</summary><div class="table-wrap"><table><thead><tr><th>Date</th>'
                 '<th>Commit</th><th class="num">Passing</th><th>Change</th></tr></thead><tbody>')
    for p in reversed(history):
        parts.append(f'<tr><td>{p["date"]}</td><td><code>{p["sha"]}</code></td><td class="num">{p["passing"]:,}</td>'
                     f'<td>{html.escape(p["subject"])}</td></tr>')
    parts.append("</tbody></table></div></details></section>")

    if rounds:
        parts.append(benchmarks.trends_section(rounds))

    if failures:
        _, reasons, sole, mismatches = failures
        parts.append('<section><h2>What blocks the rest</h2><p class="lede">Unported code paths reached by failing '
                     'configurations in the latest run.</p><div class="table-wrap"><table><thead><tr><th>Unported path</th>'
                     '<th class="num">Configurations</th><th class="barcol"></th><th class="num">Only blocker</th></tr></thead><tbody>')
        top = max(reasons.values()) if reasons else 1
        for name, count in reasons.most_common(30):
            bar = 100 * count / top
            parts.append(f'<tr><td><code>{html.escape(name)}</code></td><td class="num">{count:,}</td>'
                         f'<td class="barcol"><span class="bar" style="width:{bar:.1f}%"></span></td>'
                         f'<td class="num">{sole.get(name, 0):,}</td></tr>')
        parts.append("</tbody></table></div>")
        if mismatches:
            parts.append('<h3>Baseline mismatches</h3><ul class="mono">' +
                         "".join(f"<li>{html.escape(m)}</li>" for m in mismatches) + "</ul>")
        parts.append("</section>")

    if packages:
        parts.append('<section><h2>Port completeness</h2><p class="lede">Go functions in the pinned version with matching '
                     'C++ definitions, by package. Only functions in use are ported, so 100% is not the goal.</p>'
                     '<div class="table-wrap"><table><thead><tr><th>Package</th>'
                     '<th class="num">Ported</th><th class="num">Go functions</th><th class="num">Share</th>'
                     '<th class="barcol"></th></tr></thead><tbody>')
        for p in sorted(packages, key=lambda r: -r["total"]):
            share = 100 * p["ported"] / p["total"]
            parts.append(f'<tr><td><code>{p["package"]}</code></td><td class="num">{p["ported"]:,}</td>'
                         f'<td class="num">{p["total"]:,}</td><td class="num">{share:.0f}%</td>'
                         f'<td class="barcol"><span class="bar" style="width:{share:.1f}%"></span></td></tr>')
        parts.append("</tbody></table></div>")
        if checker:
            parts.append('<details><summary>Checker by Go file</summary><div class="table-wrap"><table><thead><tr><th>File</th>'
                         '<th class="num">Ported</th><th class="num">Go functions</th><th class="num">Share</th>'
                         '<th class="barcol"></th></tr></thead><tbody>')
            for f in sorted(checker["files"], key=lambda r: -r["total"]):
                share = 100 * f["ported"] / f["total"]
                parts.append(f'<tr><td><code>{f["file"]}</code></td><td class="num">{f["ported"]:,}</td>'
                             f'<td class="num">{f["total"]:,}</td><td class="num">{share:.0f}%</td>'
                             f'<td class="barcol"><span class="bar" style="width:{share:.1f}%"></span></td></tr>')
            parts.append("</tbody></table></div></details>")
        parts.append("</section>")

    if stages:
        parts.append('<section><h2>Verification</h2><p class="lede">Latest <code>scripts/check.sh --full</code> '
                     'comparison of each stage against tsgo over the corpus.</p><ul class="mono">' +
                     "".join(f"<li><strong>{html.escape(s)}</strong>: {html.escape(r)}</li>" for s, r in stages) +
                     "</ul></section>")

    return "\n".join(parts)


STYLESHEET = """/* tspp.kenn.io static stylesheet */
:root {
  color-scheme: light;
  --bg: #f8fafc;
  --surface: #ffffff;
  --surface-alt: #f1f5f9;
  --text: #0f172a;
  --muted: #475569;
  --rule: #e2e8f0;
  --accent: #0f766e;
  --accent-hover: #115e59;
  --accent-soft: #ccfbf1;
  --series: #0d9488;
  --bar-other: #94a3b8;
}
@media (prefers-color-scheme: dark) {
  :root {
    color-scheme: dark;
    --bg: #0e1319;
    --surface: #151c25;
    --surface-alt: #1b2430;
    --text: #f1f5f9;
    --muted: #94a3b8;
    --rule: #253140;
    --accent: #2dd4bf;
    --accent-hover: #5eead4;
    --accent-soft: #134e4a;
    --series: #2dd4bf;
    --bar-other: #475569;
  }
}
* { box-sizing: border-box; }
body {
  margin: 0;
  background: var(--bg);
  color: var(--text);
  font: 15px/1.6 ui-sans-serif, system-ui, -apple-system, "Segoe UI", Roboto, sans-serif;
}
a { color: var(--accent); text-decoration: none; }
a:hover { text-decoration: underline; }
strong { font-weight: 700; }
code, .mono {
  font-family: ui-monospace, "SF Mono", "JetBrains Mono", Menlo, Consolas, monospace;
  font-size: 0.88em;
}
:not(pre) > code {
  background: var(--surface-alt);
  padding: 1px 5px;
  border-radius: 4px;
}
pre {
  background: var(--surface);
  border: 1px solid var(--rule);
  border-radius: 10px;
  padding: 14px 16px;
  overflow-x: auto;
  line-height: 1.5;
  margin: 14px 0;
}
pre code { background: none; padding: 0; font-size: 13px; }
hr { border: 0; border-top: 1px solid var(--rule); margin: 36px 0; }
blockquote {
  margin: 16px 0;
  padding: 8px 16px;
  border-left: 3px solid var(--accent);
  background: var(--surface);
  border-radius: 0 8px 8px 0;
}

.site-header {
  position: sticky;
  top: 0;
  z-index: 10;
  background: var(--surface);
  border-bottom: 1px solid var(--rule);
}
.header-inner {
  max-width: 1020px;
  margin: 0 auto;
  padding: 12px 20px;
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 16px;
  flex-wrap: wrap;
}
.brand {
  display: inline-flex;
  align-items: center;
  gap: 10px;
  font-weight: 700;
  font-size: 18px;
  letter-spacing: -0.02em;
  color: var(--text);
}
.brand:hover { text-decoration: none; }
.site-header nav { display: flex; gap: 6px; flex-wrap: wrap; }
.site-header nav a {
  color: var(--muted);
  font-size: 14px;
  font-weight: 500;
  padding: 6px 12px;
  border-radius: 7px;
}
.site-header nav a:hover { color: var(--text); background: var(--surface-alt); text-decoration: none; }
.site-header nav a[aria-current="page"] {
  color: var(--accent);
  background: var(--surface-alt);
  font-weight: 600;
}

main { max-width: 1020px; margin: 0 auto; padding: 32px 20px 64px; }
.hero, .page-head { padding: 8px 0 12px; }
h1 { margin: 0; font-size: 32px; line-height: 1.2; letter-spacing: -0.025em; font-weight: 700; }
.hero-lead {
  font-size: 17px;
  line-height: 1.55;
  color: var(--muted);
  margin: 10px 0 20px;
  max-width: 68ch;
}
.actions { display: flex; flex-wrap: wrap; gap: 10px; margin-bottom: 12px; }
.btn {
  display: inline-block;
  padding: 9px 16px;
  border-radius: 8px;
  font-size: 14px;
  font-weight: 600;
  border: 1px solid var(--rule);
  background: var(--surface);
  color: var(--text);
}
.btn:hover { text-decoration: none; border-color: var(--accent); color: var(--accent); }
.btn-primary { background: #0f766e; border-color: #0f766e; color: #ffffff; }
.btn-primary:hover { background: #115e59; border-color: #115e59; color: #ffffff; }

.subnav { display: flex; flex-wrap: wrap; gap: 8px 16px; padding-top: 10px; font-size: 14px; }
.subnav a { color: var(--muted); }
.subnav a:hover { color: var(--accent); }

h2 { font-size: 21px; letter-spacing: -0.015em; margin: 40px 0 8px; font-weight: 650; }
h3 { font-size: 16px; margin: 24px 0 8px; font-weight: 650; }
h4 { font-size: 14px; margin: 18px 0 6px; font-weight: 600; color: var(--muted); }
h2[id], h3[id], h4[id], section[id] { scroll-margin-top: 72px; }
.lede, .muted { color: var(--muted); }
.lede { margin: 0 0 16px; max-width: 74ch; }
.prose p, .prose li { max-width: 78ch; }
.prose ul, .prose ol { padding-left: 22px; }
.prose li { margin: 4px 0; }

.tiles {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(210px, 1fr));
  gap: 12px;
  margin: 20px 0 8px;
}
.tile {
  background: var(--surface);
  border: 1px solid var(--rule);
  border-radius: 10px;
  padding: 14px 16px;
}
.tile-label { color: var(--muted); font-size: 13px; }
.tile-value { font-size: 26px; font-weight: 700; font-variant-numeric: tabular-nums; margin: 2px 0; }
.tile-note { color: var(--muted); font-size: 12px; }

.cards {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 14px;
  margin-top: 14px;
}
@media (max-width: 700px) {
  .cards { grid-template-columns: 1fr; }
}
.card {
  background: var(--surface);
  border: 1px solid var(--rule);
  border-radius: 10px;
  padding: 16px 18px;
}
.card h3 { margin: 0 0 6px; font-size: 15px; }
.card p { margin: 0; font-size: 14px; color: var(--muted); }

.chart {
  width: 100%;
  height: auto;
  background: var(--surface);
  border: 1px solid var(--rule);
  border-radius: 10px;
}
.chart .grid { stroke: var(--rule); stroke-width: 1; }
.chart .axis { stroke: var(--muted); stroke-width: 1; }
.chart .tick { fill: var(--muted); font-size: 11px; font-variant-numeric: tabular-nums; }
.chart .line { fill: none; stroke: var(--series); stroke-width: 2; stroke-linejoin: round; }
.chart .dot { fill: var(--series); stroke: var(--surface); stroke-width: 2; }
.chart .hit { fill: transparent; }
.chart .pt:hover .dot { r: 6; }

.hbars .bar-label { fill: var(--text); font-size: 12px; font-weight: 500; }
.hbars .bar-val { fill: var(--muted); font-size: 11.5px; font-variant-numeric: tabular-nums; }
.hbars .bar-tspp { fill: var(--series); }
.hbars .bar-other { fill: var(--bar-other); opacity: 0.72; }

.table-wrap { overflow-x: auto; margin: 12px 0; }
table {
  border-collapse: collapse;
  width: 100%;
  background: var(--surface);
  border: 1px solid var(--rule);
  border-radius: 10px;
  overflow: hidden;
  font-size: 13.5px;
  font-variant-numeric: tabular-nums;
}
th, td { text-align: left; padding: 7px 11px; border-bottom: 1px solid var(--rule); vertical-align: top; }
tbody tr:last-child th, tbody tr:last-child td { border-bottom: 0; }
th { color: var(--muted); font-weight: 600; font-size: 12.5px; white-space: nowrap; }
td.num, th.num { text-align: right; white-space: nowrap; }
tr.row-tspp { background: var(--surface-alt); }
.barcol { width: 26%; min-width: 80px; }
.bar { display: block; height: 11px; margin-top: 5px; background: var(--series); opacity: 0.65; border-radius: 0 4px 4px 0; }

.bench-pair {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(min(100%, 420px), 1fr));
  gap: 14px;
}
.bench-pair caption, .bench-pair figcaption {
  text-align: left;
  color: var(--muted);
  font-size: 13px;
  padding: 4px 0 6px;
}
.bench-pair th, .bench-pair td { padding: 5px 8px; }
.bench-pair tbody th { color: var(--text); font-weight: 500; }
.bench-pair small { display: block; color: var(--muted); font-size: 11px; }
.relative { width: 22%; min-width: 78px; font-variant-numeric: tabular-nums; }
.ratio { display: block; width: 100%; height: 9px; }
.ratio rect { fill: var(--bar-other); opacity: 0.75; }
.ratio rect.tool-tspp { fill: var(--series); opacity: 1; }
.ratio line { stroke: var(--text); vector-effect: non-scaling-stroke; }
.ratio .incomplete { stroke: var(--series); fill: var(--surface); }
.bench-pair figure { margin: 0; }
.bench-trend .series-1 { stroke: var(--series); fill: var(--series); stroke-width: 2; }
.bench-trend .series-16 { stroke: var(--text); fill: var(--text); stroke-width: 2; }
.bench-trend line.series-16 { stroke-dasharray: 5 3; }
.bench-trend .incomplete { fill: var(--surface); }
.legend { font-size: 13px; color: var(--muted); display: flex; gap: 16px; margin-bottom: 10px; }
.legend span::before {
  content: "";
  display: inline-block;
  vertical-align: middle;
  width: 18px;
  margin-right: 5px;
  border-top: 2px solid var(--series);
}
.legend span + span::before { border-top: 2px dashed var(--text); }

dl { display: grid; grid-template-columns: max-content 1fr; gap: 4px 16px; font-size: 13.5px; }
dt { font-weight: 600; }
dd { margin: 0; color: var(--muted); overflow-wrap: anywhere; }
details { margin-top: 12px; }
summary { cursor: pointer; color: var(--accent); font-weight: 500; font-size: 14px; }
.archive-body { margin-top: 16px; }

.site-footer {
  border-top: 1px solid var(--rule);
  background: var(--surface);
  margin-top: 40px;
}
.footer-inner {
  max-width: 1020px;
  margin: 0 auto;
  padding: 20px;
  font-size: 13px;
}
.footer-inner p { margin: 4px 0; }
"""


def render(args):
    site_data = load_site_data(args.site_data)
    history = conformance_history(fallback=site_data.get("history"))
    summary = parse_summary(args.summary) if args.summary else {}
    failures = parse_failures(args.failures) if args.failures else None
    stages = parse_check_log(args.check_log) if args.check_log else []
    packages = completeness(fallback=site_data.get("packages"))
    if args.bench_history == "":
        rounds = []
    elif args.bench_history is not None:
        rounds = benchmarks.read_rounds(args.bench_history)
    else:
        data_home = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share")
        local_history = data_home / "tspp-bench/history.jsonl"
        if local_history.is_file():
            rounds = benchmarks.read_rounds(local_history)
        else:
            rounds = list(site_data.get("benchmarks", []))
    ts_version, ts_commit = read_pin()
    try:
        try:
            head = git("rev-parse", "--short", "origin/main").strip()
        except subprocess.CalledProcessError:
            head = git("rev-parse", "--short", "HEAD").strip()
    except (OSError, subprocess.CalledProcessError):
        head = site_data.get("main", "unknown")

    if args.update_data:
        target = Path(args.site_data) if args.site_data else DEFAULT_SITE_DATA
        target.parent.mkdir(parents=True, exist_ok=True)
        snapshot = {
            "main": head,
            "typescript_pin": {"version": ts_version, "commit": ts_commit},
            "history": history,
            "packages": packages,
            "benchmarks": rounds,
        }
        target.write_text(json.dumps(snapshot, indent=1) + "\n")

    if not args.out:
        return

    generated = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
    site_url = args.site_url

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    (out / "style.css").write_text(STYLESHEET)
    icon_src = ROOT / "assets/icon.svg"
    if icon_src.is_file():
        shutil.copyfile(icon_src, out / "icon.svg")

    pages = [
        (
            "index.html",
            "tspp: TypeScript 7 type checker in C++20",
            "C++20 and oneTBB port of Microsoft's TypeScript 7 type checker (tsgo), built for many-core machines.",
            "index",
            "",
            build_overview_page(history, packages, rounds, ts_version, ts_commit),
        ),
        (
            "architecture.html",
            "Architecture | tspp",
            "C++20 memory model, oneTBB front end, 32-byte Type layout, differential Go oracles, and shared-store parallel checker design.",
            "architecture",
            "architecture.html",
            build_architecture_page(),
        ),
        (
            "benchmarks.html",
            "Benchmarks | tspp",
            "Performance and memory comparison of tspp against tsgo, tsrs, tsc-rs, and bun check, with reproducible setup.",
            "benchmarks",
            "benchmarks.html",
            build_benchmarks_page(rounds),
        ),
        (
            "status.html",
            "Port status | tspp",
            "Conformance history, Go-to-C++ port completeness, differential oracle results, and timing trends.",
            "status",
            "status.html",
            build_status_page(history, summary, failures, stages, packages, rounds, args.label),
        ),
    ]
    for filename, title, desc, active, canonical_path, body in pages:
        (out / filename).write_text(page_shell(
            title=title,
            description=desc,
            active=active,
            body=body,
            head=head,
            generated=generated,
            site_url=site_url,
            canonical_path=canonical_path,
        ))

    data = {
        "site": site_url,
        "generated": generated,
        "main": head,
        "typescript_pin": {"version": ts_version, "commit": ts_commit},
        "history": history,
        "summary": summary,
        "packages": [{k: v for k, v in p.items() if k != "files"} for p in packages],
    }
    if rounds:
        data["benchmarks"] = rounds
    if failures:
        data["unported"] = dict(failures[1].most_common())
        data["mismatches"] = failures[3]
    (out / "status.json").write_text(json.dumps(data, indent=1))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out")
    parser.add_argument("--update-data", action="store_true",
                        help="refresh checked-in site data snapshot from local git, ts-ref, and benchmark history")
    parser.add_argument("--failures")
    parser.add_argument("--summary")
    parser.add_argument("--label", help="what the latest run measured, such as a branch name")
    parser.add_argument("--check-log")
    parser.add_argument("--site-url", default=DEFAULT_SITE_URL,
                        help=f"Public URL (default: {DEFAULT_SITE_URL})")
    parser.add_argument("--site-data", default=str(DEFAULT_SITE_DATA),
                        help="checked-in JSON fallback for shallow or CI builds (pass '' to disable)")
    parser.add_argument("--bench-history", default=None,
                        help="JSONL from bench/dashboard.sh (defaults to local durable history or site-data.json; pass '' to disable)")
    args = parser.parse_args(argv)
    if not args.out and not args.update_data:
        parser.error("--out or --update-data is required")
    render(args)


if __name__ == "__main__":
    sys.exit(main())
