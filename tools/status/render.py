#!/usr/bin/env python3
"""Render the tspp.kenn.io static site: overview, architecture, benchmarks, and port status.

usage: tools/status/render.py [--out DIR] [--update-data] [--failures FILE] [--summary LINE]
                              [--check-log FILE] [--bench-history FILE] [--site-data FILE] [--site-url URL]

Zero external dependencies (Python 3 standard library only). Outputs index.html,
architecture.html, benchmarks.html, status.html, style.css, icon.svg, status.json,
and the store measurements linked from the benchmark archive.
"""

import argparse
import collections
import datetime
import html
import json
import math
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
    "../design/parallel-checker.md": "architecture.html#shared-store-parallel-checker",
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
        if frag and mapped == "benchmarks.html#measurements-archive":
            return f"benchmarks.html#{frag}"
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


def read_document(path):
    text = path.read_text()
    if text.startswith("---\n"):
        _, separator, body = text[4:].partition("\n---\n")
        if separator:
            return body.lstrip("\n")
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


def strip_milestone_m4(text):
    """Replace internal milestone labels (M4, M4a, M4 step N) so 'M4' refers only to Apple M4 on the site."""
    text = re.sub(r"\(M4a\)", "(store prototype)", text)
    text = re.sub(r"\bM4 step 0,\s*part\s*(\d+)", r"Shared-store census, part \1", text)
    text = re.sub(r"\bM4 step 0\b", "Shared-store census", text)
    text = re.sub(r"\bM4 step (\d+[a-z]?)\b", r"Shared-store step \1", text)
    text = re.sub(r"\bM4a\b", "the store prototype", text)
    text = re.sub(r"(?<!Apple )\bM4\b", "shared-store", text)
    return text


def strip_markdown_section(markdown, heading_title):
    """Remove a level-2 Markdown section (## <heading_title>) up to the next ## heading."""
    lines = markdown.splitlines()
    out = []
    skipping = False
    target = f"## {heading_title}".lower()
    for line in lines:
        if line.startswith("## "):
            if line.strip().lower() == target:
                skipping = True
                continue
            if skipping:
                skipping = False
        if not skipping:
            out.append(line)
    return "\n".join(out)


def split_markdown_intro(markdown):
    """Return (intro_before_first_h2, rest_from_first_h2) stripping the leading # H1."""
    lines = markdown.splitlines()
    intro = []
    rest = []
    in_rest = False
    for line in lines:
        if not in_rest and line.startswith("# ") and not line.startswith("## "):
            continue
        if not in_rest and line.startswith("## "):
            in_rest = True
        if in_rest:
            rest.append(line)
        else:
            intro.append(line)
    return "\n".join(intro).strip(), "\n".join(rest).strip()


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
    return markdown_to_html(strip_milestone_m4(body), min_heading=3, add_ids=True)


def history_chart(points, compact=False):
    if len(points) < 2:
        return ""
    if compact:
        width, height = 440, 168
        left, right, top, bottom = 58, 16, 16, 28
    else:
        width, height = 720, 224
        left, right, top, bottom = 68, 16, 16, 32
    values = [p["passing"] for p in points]
    vmax = max(values)
    step = 1000
    ymax = ((vmax // step) + 1) * step
    xs = [left + (width - left - right) * k / (len(points) - 1) for k in range(len(points))]
    ys = [top + (height - top - bottom) * (1 - v / ymax) for v in values]

    tick_step = step * (4 if compact and ymax > 8000 else (2 if ymax > 8000 else 1))
    ticks = list(range(0, ymax + 1, tick_step))
    grid = []
    for idx, tick in enumerate(ticks):
        y = top + (height - top - bottom) * (1 - tick / ymax)
        cls = "tick" if idx in (0, len(ticks) - 1) or len(ticks) <= 4 else "tick tick-minor"
        grid.append(f'<line class="grid" x1="{left}" x2="{width - right}" y1="{y:.1f}" y2="{y:.1f}"/>'
                    f'<text class="{cls}" x="{left - 8}" y="{y + 4:.1f}" text-anchor="end">{tick:,}</text>')
    path = " ".join(f"{'M' if k == 0 else 'L'}{x:.1f},{y:.1f}" for k, (x, y) in enumerate(zip(xs, ys)))
    dots = []
    if compact:
        lx, ly = xs[-1], ys[-1]
        dots.append(f'<circle class="dot" cx="{lx:.1f}" cy="{ly:.1f}" r="3.5"/>')
    else:
        for x, y, p in zip(xs, ys, points):
            label = html.escape(f"{p['date']} · {p['passing']:,} passing · {p['subject']}")
            dots.append(f'<g class="pt"><circle class="hit" cx="{x:.1f}" cy="{y:.1f}" r="11"><title>{label}</title></circle>'
                        f'<circle class="dot" cx="{x:.1f}" cy="{y:.1f}" r="3"/></g>')
    first = points[0]["date"]
    last = points[-1]["date"]
    return f'''<svg class="chart" viewBox="0 0 {width} {height}" role="img" aria-label="Passing conformance configurations per merged change">
{''.join(grid)}
<line class="axis" x1="{left}" x2="{width - right}" y1="{height - bottom}" y2="{height - bottom}"/>
<text class="tick" x="{left}" y="{height - 8}">{first}</text>
<text class="tick" x="{width - right}" y="{height - 8}" text-anchor="end">{last}</text>
<path class="line" d="{path}"/>
{''.join(dots)}
</svg>'''


HASH_SYNC_SCRIPT = (
    '<script>(function(){function s(){var h=location.hash.slice(1);if(!h)return;'
    'var r=document.querySelector(\'.plat-input[data-hash="\'+h+\'"]\');if(r)r.checked=true;}'
    's();addEventListener("hashchange",s);})();</script>'
)


def page_shell(*, title, description, active, body, updated_date, site_url, canonical_path="", include_hash_sync=False):
    nav_items = [
        ("index", "index.html", "Overview"),
        ("benchmarks", "benchmarks.html", "Benchmarks"),
        ("architecture", "architecture.html", "Architecture"),
        ("status", "status.html", "Status"),
    ]
    nav_parts = []
    for key, href, label in nav_items:
        current = ' aria-current="page"' if key == active else ""
        nav_parts.append(f'<a href="{href}"{current}>{label}</a>')
    nav_html = "".join(nav_parts)
    canonical = site_url.rstrip("/") + "/" + canonical_path.lstrip("/")
    script = HASH_SYNC_SCRIPT if include_hash_sync else ""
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
      <img src="icon.svg" width="26" height="26" alt="">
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
    <p><strong>tspp.kenn.io</strong> · <a href="https://github.com/kenn-io/tspp">github.com/kenn-io/tspp</a> · MIT License, Copyright (c) 2026 Kenn Software, Inc. · Derivative port of Microsoft TypeScript 7 (Apache-2.0).</p>
    <p class="muted">Updated {html.escape(updated_date)} · <a href="status.json">status.json</a></p>
  </div>
</footer>
{script}
</body>
</html>
"""


def build_overview_page(history, rounds, ts_version):
    passing_main = history[-1]["passing"] if history else 0
    latest_platforms = benchmarks.latest_by_platform(rounds)
    sp_range = benchmarks.speedup_range(latest_platforms)
    if sp_range:
        range_text = f"{sp_range[0]:.1f}× to {sp_range[1]:.1f}×"
    else:
        range_text = "2× to 4×"

    apple_run = dict(latest_platforms).get("darwin-arm64")
    apple_name = benchmarks.platform_meta("darwin-arm64", apple_run)["tab"] if apple_run else "Apple Silicon"

    hero_html = f"""<section class="hero">
  <h1>The TypeScript 7 type checker, ported to C++20</h1>
  <p class="hero-lead">On Linux and {html.escape(apple_name)}, tspp checked VS Code and t3code {range_text} as fast
  as the npm release of tsgo, Microsoft’s Go compiler. On Linux at 16 threads it was the fastest of the five checkers
  we measured on both projects: its experimental shared store checked t3code in 0.93 s, against 1.42 s for bun check.
  bun check used the least memory.</p>
  <p class="hero-meta">Tracks TypeScript {html.escape(ts_version)} · Type checking only (<code>--noEmit</code>) · Linux x86-64 and macOS arm64 · MIT License</p>
  <div class="actions">
    <a class="btn btn-primary" href="benchmarks.html">Benchmarks</a>
    <a class="text-link" href="architecture.html">Architecture</a>
    <a class="text-link" href="https://github.com/kenn-io/tspp">GitHub</a>
  </div>
</section>"""

    summary_tables = benchmarks.tsgo_summary_tables(latest_platforms)
    if summary_tables:
        rounds_run = sorted({r.get("rounds", 1) for _, r in latest_platforms})
        n_rounds = rounds_run[-1]
        rounds_text = f"{rounds_run[0]} to {n_rounds}" if len(rounds_run) > 1 else str(n_rounds)
        run_note = (f"Median wall time across {rounds_text} rotated rounds for a full check (<code>--noEmit</code>)."
                    if n_rounds > 1 else
                    "Wall time for a full check (<code>--noEmit</code>). One run per cell; treat gaps under 10% as noise.")
        tsgo_section = f"""<section>
  <h2>Speed against tsgo</h2>
  {summary_tables}
  <p class="note">{run_note} Shorter bar means faster. <a href="benchmarks.html#methodology-and-caveats">Methodology</a>.</p>
</section>"""
    else:
        tsgo_section = ""

    all_checkers_body = benchmarks.overview_all_checkers(latest_platforms)
    all_checkers_section = f"""<section>
  <h2>All five checkers</h2>
  {all_checkers_body}
</section>""" if all_checkers_body else ""

    conf_chart = history_chart(history, compact=True)
    conf_figure = (
        f'<figure class="conf-figure">{conf_chart}'
        '<figcaption>Configurations matching tsgo, per merged change. '
        '<a href="status.html">Port status</a>.</figcaption></figure>'
        if conf_chart else
        '<p class="muted"><a href="status.html">Port status</a>.</p>'
    )
    conformance_section = f"""<section>
  <h2>Same diagnostics as tsgo</h2>
  <p class="lede">We compare diagnostics byte for byte with tsgo built from the TypeScript revision that tspp
  tracks. The npm release in the benchmarks uses a different revision.</p>
  <div class="split-2">
    <ul class="fact-list">
      <li><strong>{passing_main:,} conformance configurations.</strong> Every runnable configuration in TypeScript's
      compiler and conformance suites produces the error baseline tsgo produces.</li>
      <li><strong>Whole projects.</strong> Full checks of VS Code and t3code match tsgo with 1, 4, and 16 checkers.</li>
      <li><strong>Each stage.</strong> Tokens, syntax trees, bound symbols, JSDoc, tsconfig parsing, and file order
      are compared byte for byte with tsgo's.</li>
      <li><strong>Sanitizers.</strong> The conformance suite also runs under AddressSanitizer and
      UndefinedBehaviorSanitizer.</li>
    </ul>
    {conf_figure}
  </div>
</section>"""

    design_section = """<section>
  <h2>Design</h2>
  <dl class="def-rows">
    <div>
      <dt>Arenas, no garbage collector</dt>
      <dd>mimalloc manages syntax trees, symbols, and types in groups that are freed together.</dd>
    </div>
    <div>
      <dt>32-byte types</dt>
      <dd>A type header is half a cache line with no virtual calls. tsgo's is 40 bytes.</dd>
    </div>
    <div>
      <dt>Parallel front end</dt>
      <dd>Each file is scanned, parsed, and bound on one worker while its syntax tree is still in cache. File order
      is recomputed afterward, so output never depends on thread timing.</dd>
    </div>
    <div>
      <dt>A port, function by function</dt>
      <dd>Checker code follows tsgo's Go source in the same file and function order, so an upstream change maps to
      a small C++ diff.</dd>
    </div>
  </dl>
</section>"""

    sharing_section = """<section>
  <h2>Sharing checker work across threads</h2>
  <p class="lede">By default, tspp checks files with a pool of independent checkers, and several can build the same
  types. With <code>--store</code> they share their results. In the December 26 Linux benchmark that cut t3code
  from 2.35 s to 0.93 s at 16 threads and halved its peak memory.</p>
  <ol class="roadmap">
    <li class="done"><span class="step-text">Read shared data without allocating memory.</span><span class="step-state">Merged</span></li>
    <li class="done"><span class="step-text">Build and freeze built-in types once per program.</span><span class="step-state">Merged</span></li>
    <li class="done"><span class="step-text">Size the store using measurements from real projects.</span><span class="step-state">Merged</span></li>
    <li class="done"><span class="step-text">Share types, symbols and cached results across tasks.</span><span class="step-state">Merged</span></li>
    <li class="done"><span class="step-text">Check the store against the full conformance list.</span><span class="step-state">Done</span></li>
    <li class="next"><span class="step-text">Reduce the cost of checking some projects twice before making the store the default.</span><span class="step-state">In progress</span></li>
  </ol>
  <p class="note">The store is experimental. When the order of files can change a result, one checker repeats the
  check in program order. This can take longer than the default pool.
  <a href="architecture.html#shared-store-parallel-checker">Read the design</a>.</p>
</section>"""

    build_section = """<section>
  <h2>Build and reproduce</h2>
  <p class="lede">Requires Clang 21 (or GCC 15), CMake 3.28+, and Ninja. Libraries download at fixed, verified
  versions during configuration.</p>
  <pre><code>scripts/ts-ref.sh setup
cmake --preset release
cmake --build build/release --target tspp

# Clone VS Code + t3code and benchmark
bench/setup.sh
python3 bench/run.py --rounds 3</code></pre>
  <p class="note"><a href="benchmarks.html#run-the-benchmarks-yourself">Full benchmark setup and PGO + BOLT instructions</a>.</p>
</section>"""

    return "\n".join(p for p in (
        hero_html,
        tsgo_section,
        all_checkers_section,
        conformance_section,
        design_section,
        sharing_section,
        build_section,
    ) if p)


def build_architecture_page():
    arch_md = strip_milestone_m4(read_document(ROOT / "docs/design/architecture.md"))
    par_md = strip_milestone_m4(read_document(ROOT / "docs/design/parallel-checker.md"))
    arch_full_html = markdown_to_html(arch_md, min_heading=3, heading_offset=1, add_ids=False, strip_h1=True)
    par_full_html = markdown_to_html(par_md, min_heading=3, heading_offset=1, add_ids=False, strip_h1=True)
    gh_tree = "https://github.com/kenn-io/tspp/tree/main"
    gh_blob = "https://github.com/kenn-io/tspp/blob/main"

    pipeline_svg = """<svg class="arch-diagram" viewBox="0 0 920 148" width="920" height="148" role="img" aria-label="tspp compilation pipeline from tsconfig through parallel front end, deterministic file ordering, type checking, and sorted diagnostics">
  <defs>
    <marker id="arch-arrow" viewBox="0 0 10 10" refX="8" refY="5" markerWidth="6" markerHeight="6" orient="auto-start-reverse">
      <path d="M 1 1 L 9 5 L 1 9 z" fill="var(--muted)"/>
    </marker>
  </defs>
  <rect x="6" y="18" width="150" height="96" rx="7" fill="var(--surface)" stroke="var(--rule-strong)"/>
  <text x="18" y="42" class="diag-kicker">1. CONFIG &amp; VFS</text>
  <text x="18" y="64" class="diag-title">tsconfig &amp; files</text>
  <text x="18" y="84" class="diag-sub">tsoptions, vfs,</text>
  <text x="18" y="100" class="diag-sub">bundled lib.*.d.ts</text>
  <line x1="156" y1="66" x2="180" y2="66" stroke="var(--muted)" stroke-width="1.5" marker-end="url(#arch-arrow)"/>

  <rect x="184" y="18" width="186" height="96" rx="7" fill="var(--accent-soft)" stroke="var(--accent)"/>
  <text x="196" y="42" class="diag-kicker diag-accent">2. PARALLEL FRONT END</text>
  <text x="196" y="64" class="diag-title">scan + parse + bind</text>
  <text x="196" y="84" class="diag-sub">oneTBB WorkGroup; inline</text>
  <text x="196" y="100" class="diag-sub">bind while AST is in cache</text>
  <line x1="370" y1="66" x2="394" y2="66" stroke="var(--muted)" stroke-width="1.5" marker-end="url(#arch-arrow)"/>

  <rect x="398" y="18" width="144" height="96" rx="7" fill="var(--surface)" stroke="var(--rule-strong)"/>
  <text x="410" y="42" class="diag-kicker">3. PROGRAM</text>
  <text x="410" y="64" class="diag-title">DFS file order</text>
  <text x="410" y="84" class="diag-sub">deterministic order</text>
  <text x="410" y="100" class="diag-sub">independent of threads</text>
  <line x1="542" y1="66" x2="566" y2="66" stroke="var(--muted)" stroke-width="1.5" marker-end="url(#arch-arrow)"/>

  <rect x="570" y="18" width="186" height="96" rx="7" fill="var(--accent-soft)" stroke="var(--accent)"/>
  <text x="582" y="42" class="diag-kicker diag-accent">4. TYPE CHECKER</text>
  <text x="582" y="64" class="diag-title">CheckerPool / Store</text>
  <text x="582" y="84" class="diag-sub">FENNEL partition (default)</text>
  <text x="582" y="100" class="diag-sub">or shared store (exp.)</text>
  <line x1="756" y1="66" x2="780" y2="66" stroke="var(--muted)" stroke-width="1.5" marker-end="url(#arch-arrow)"/>

  <rect x="784" y="18" width="130" height="96" rx="7" fill="var(--surface)" stroke="var(--rule-strong)"/>
  <text x="796" y="42" class="diag-kicker">5. OUTPUT</text>
  <text x="796" y="64" class="diag-title">Diagnostics</text>
  <text x="796" y="84" class="diag-sub">sorted, byte-exact</text>
  <text x="796" y="100" class="diag-sub">with tsgo --noEmit</text>

  <text x="184" y="136" class="diag-note">All AST nodes, symbols, and types live in trivially destructible bump arenas backed by mimalloc.</text>
</svg>"""

    type_layout_svg = """<svg class="arch-diagram" viewBox="0 0 460 198" width="460" height="198" role="img" aria-label="Comparison of 32-byte Type header in tspp against 40-byte Type header in tsgo">
  <text x="14" y="24" class="diag-kicker">TYPE HEADER SIZE</text>
  <text x="14" y="44" class="diag-title">Half a cache line, no virtual calls</text>

  <text x="14" y="74" class="diag-label">tspp (C++20)</text>
  <text x="446" y="74" text-anchor="end" class="diag-mono diag-accent">32 bytes</text>
  <rect x="14" y="82" width="110" height="28" rx="4" fill="var(--accent-soft)" stroke="var(--accent)"/>
  <text x="69" y="100" text-anchor="middle" class="diag-cell">flags + id</text>
  <rect x="128" y="82" width="110" height="28" rx="4" fill="var(--accent-soft)" stroke="var(--accent)"/>
  <text x="183" y="100" text-anchor="middle" class="diag-cell">symbol*</text>
  <rect x="242" y="82" width="110" height="28" rx="4" fill="var(--accent-soft)" stroke="var(--accent)"/>
  <text x="297" y="100" text-anchor="middle" class="diag-cell">alias / data</text>
  <rect x="356" y="82" width="90" height="28" rx="4" fill="none" stroke="var(--rule-strong)" stroke-dasharray="3 3"/>
  <text x="401" y="100" text-anchor="middle" class="diag-sub">8 B saved</text>

  <text x="14" y="138" class="diag-label">tsgo (Go)</text>
  <text x="446" y="138" text-anchor="end" class="diag-mono">40 bytes</text>
  <rect x="14" y="146" width="104" height="28" rx="4" fill="var(--surface-alt)" stroke="var(--rule-strong)"/>
  <text x="66" y="164" text-anchor="middle" class="diag-cell">flags + id</text>
  <rect x="122" y="146" width="104" height="28" rx="4" fill="var(--surface-alt)" stroke="var(--rule-strong)"/>
  <text x="174" y="164" text-anchor="middle" class="diag-cell">symbol*</text>
  <rect x="230" y="146" width="104" height="28" rx="4" fill="var(--surface-alt)" stroke="var(--rule-strong)"/>
  <text x="282" y="164" text-anchor="middle" class="diag-cell">alias / data</text>
  <rect x="338" y="146" width="108" height="28" rx="4" fill="var(--surface-alt)" stroke="var(--rule-strong)"/>
  <text x="392" y="164" text-anchor="middle" class="diag-cell">checker*</text>
</svg>"""

    return f"""<section class="page-head">
  <h1>Architecture</h1>
  <p class="lede">tspp is a hybrid C++20 port of Microsoft's Go TypeScript 7 type checker (<code>tsgo</code>).
  The front end, arena memory model, and shared-store infrastructure are written in C++20 for many-core machines;
  checker logic mirrors Go's files and function order so upstream diffs stay small.</p>
  <nav class="subnav" aria-label="On this page">
    <a href="#pipeline-and-source-layout">Pipeline</a>
    <a href="#memory-and-ownership">Memory</a>
    <a href="#type-checker">Front end &amp; checker</a>
    <a href="#verification">Verification</a>
    <a href="#shared-store-parallel-checker">Shared store</a>
    <a href="#full-design-docs">Full specs</a>
  </nav>
</section>

<section id="pipeline-and-source-layout">
  <h2>Pipeline and source layout</h2>
  <p class="lede">Files are scanned, parsed, and bound in parallel on oneTBB, ordered deterministically by import
  graph DFS, and checked with byte-identical diagnostics to <code>tsgo --noEmit</code>.</p>
  <figure class="arch-figure">{pipeline_svg}</figure>
  <div class="table-wrap">
    <table>
      <thead><tr><th>Directories</th><th>Role</th></tr></thead>
      <tbody>
        <tr><td><a href="{gh_tree}/src/core"><code>src/core</code></a>, <a href="{gh_tree}/src/collections"><code>collections</code></a>, <a href="{gh_tree}/src/gostd"><code>gostd</code></a></td><td><code>Arena</code>, <code>LinkStore</code>, <code>WorkGroup</code>, Go UTF-8/Unicode semantics, JS numbers, paths</td></tr>
        <tr><td><a href="{gh_tree}/src/ast"><code>src/ast</code></a>, <a href="{gh_tree}/src/scanner"><code>scanner</code></a>, <a href="{gh_tree}/src/parser"><code>parser</code></a>, <a href="{gh_tree}/src/binder"><code>binder</code></a></td><td>Generated node kinds, AST factories, JSX/JSDoc lexer, parser, symbol binder</td></tr>
        <tr><td><a href="{gh_tree}/src/vfs"><code>src/vfs</code></a>, <a href="{gh_tree}/src/bundled"><code>bundled</code></a>, <a href="{gh_tree}/src/tsoptions"><code>tsoptions</code></a>, <a href="{gh_tree}/src/module"><code>module</code></a></td><td>Virtual filesystem, bundled <code>lib.*.d.ts</code>, tsconfig parsing, sharded module resolution</td></tr>
        <tr><td><a href="{gh_tree}/src/compiler"><code>src/compiler</code></a>, <a href="{gh_tree}/src/driver"><code>driver</code></a></td><td><code>Program</code>, parallel <code>FilesParser</code>/<code>FileLoader</code>, <code>CheckerPool</code>, CLI entry point</td></tr>
        <tr><td><a href="{gh_tree}/src/checker"><code>src/checker</code></a>, <a href="{gh_tree}/src/evaluator"><code>evaluator</code></a>, <a href="{gh_tree}/src/nodebuilder"><code>nodebuilder</code></a></td><td>Type checker (Go file and function order), constant evaluation, diagnostic type printing</td></tr>
        <tr><td><a href="{gh_tree}/src/store"><code>src/store</code></a></td><td>Experimental shared-store layer (dense <code>mmap</code> tables, hash-consed records, commit protocol)</td></tr>
        <tr><td><a href="{gh_tree}/tools"><code>tools/</code></a></td><td>Code generators (<code>gen</code>), Go differential oracles (<code>oracle</code>), conformance runner, status site</td></tr>
      </tbody>
    </table>
  </div>
</section>

<section id="memory-and-ownership">
  <h2>Memory and ownership</h2>
  <p class="lede">Graph nodes live in bump arenas with no garbage collector and no reference counting. Lifetimes map
  directly to compilation stages.</p>
  <dl class="def-rows">
    <div>
      <dt>Bump arenas</dt>
      <dd><code>core::Arena</code> allocates 16-byte aligned chunks (4 KiB to 1 MiB, capped at 16 KiB per source file
      for ASTs) and requires <code>std::is_trivially_destructible_v&lt;T&gt;</code>, so teardown frees chunks without
      per-object destructors.</dd>
    </div>
    <div>
      <dt>Plain pointers for graph edges</dt>
      <dd>AST nodes, symbols, and types are non-owning raw pointers into arena memory. Top-level
      <code>Program</code>, <code>SourceFile</code>, and <code>Checker</code> objects hold owning
      <code>std::unique_ptr</code>s; CLI runs hand them to <code>core::buryPointer</code> so the OS reclaims pages
      on exit.</dd>
    </div>
    <div>
      <dt>mimalloc and huge pages</dt>
      <dd>Non-ASan builds statically link <code>mimalloc v3.6.1</code> as the global allocator. On Linux, transparent
      huge pages speed up 1-thread VS Code checks by ~17% at the cost of ~1.2 to 1.5 GB of 2 MiB page padding.</dd>
    </div>
    <div>
      <dt>64-bit pointers today</dt>
      <dd>Nodes, symbols, and types use native 64-bit pointers (averaging 76 B per AST node on VS Code). Shrinking
      record layouts and moving to 32-bit arena handles remain straightforward memory headroom.</dd>
    </div>
  </dl>
</section>

<section id="type-checker">
  <h2 id="front-end">Front end and type checker</h2>
  <p class="lede">The front end exploits file independence on oneTBB, while the checker stays close to Go's structure
  and tightens hot data layouts.</p>
  <div class="split-2">
    <figure class="arch-figure">{type_layout_svg}<figcaption>Dropping Go's per-type <code>checker*</code> back-pointer keeps <code>sizeof(Type) == 32</code> (enforced by <code>static_assert</code>) and decouples types from single-checker ownership.</figcaption></figure>
    <ul class="fact-list">
      <li><strong>Inline bind after parse.</strong> Each worker scans, parses, queues imports, and immediately binds
      the file while its AST is still hot in cache. Afterward the AST and symbol arena are immutable.</li>
      <li><strong>Paged link stores.</strong> Checker state routes through ~30 link stores in a 3-level 256-slot radix
      tree; pointer-sized links live inline with a presence bitset, larger structs live in arena pages.</li>
      <li><strong>Control-flow indexing.</strong> Straight runs of top-level declarations are indexed so generated
      files with thousands of <code>export const</code> bindings avoid quadratic flow walks.</li>
      <li><strong>Function-for-function port.</strong> Each Go file maps to a C++ file in Go's order (split into
      numbered parts for large files), using <code>enum class</code> flags, <code>std::optional</code>, and no
      exceptions below <code>src/driver</code>.</li>
    </ul>
  </div>
</section>

<section id="verification">
  <h2>Verification and oracles</h2>
  <p class="lede">Correctness is defined by source-built <code>tsgo</code> at pinned TypeScript commit
  <code>7528064</code> (<code>7.1.1-rc</code>), enforced by <code>scripts/check.sh --full --asan</code>.</p>
  <div class="table-wrap">
    <table>
      <thead><tr><th>Gate</th><th>Coverage</th><th>Entry point</th></tr></thead>
      <tbody>
        <tr><td><strong>Differential Go oracles</strong></td><td>Scanner tokens, ASTs, bound symbols, JSDoc, <code>astnav</code>, tsconfig, and program file order streamed directly into <code>cmp</code></td><td><code>tools/oracle/run-*.sh</code></td></tr>
        <tr><td><strong>Conformance ratchet</strong></td><td>All 14,077 runnable TypeScript compiler and conformance configurations match reference <code>.errors.txt</code> baselines</td><td><code>tools/conformance/run.sh</code></td></tr>
        <tr><td><strong>Whole-project parity</strong></td><td>Byte-identical diagnostics against <code>tsgo</code> on VS Code <code>src</code> and <code>t3code</code> at 1, 4, and 16 checkers</td><td><code>tools/oracle/run-check.sh</code></td></tr>
        <tr><td><strong>Sanitizers &amp; PGO/BOLT</strong></td><td>Clang 21 <code>dev</code>/<code>release</code>, GCC 15 ASan/UBSan across all 14,077 tests, TSan on <code>src/store</code>, Clang PGO + LLVM BOLT</td><td><code>scripts/check.sh</code>, <code>scripts/pgo.sh</code></td></tr>
      </tbody>
    </table>
  </div>
</section>

<section id="shared-store-parallel-checker">
  <h2>Shared-store parallel checker <span class="badge-exp">Experimental</span></h2>
  <p class="lede">The default <code>CheckerPool</code> runs independent workers just like <code>tsgo</code>, so 16
  checkers on generic-heavy <code>t3code</code> execute 3.7× the CPU time of one checker. Because <code>tsgo</code>
  routes checker state through ~30 link stores, tspp can swap in shared tables without rewriting TypeScript's rules.</p>
  <div class="table-wrap" style="margin: 18px 0 24px">
    <table>
      <caption>t3code server · Linux · 16 threads (12 rotated rounds at cfa977e) · current conformance</caption>
      <thead><tr><th>Mode</th><th class="num">Wall</th><th class="num">Peak RSS</th><th class="num">CPU</th><th class="num">Conformance</th></tr></thead>
      <tbody>
        <tr><td>tspp default (<code>CheckerPool</code>)</td><td class="num">2.35 s</td><td class="num">3.90 GiB</td><td class="num">20.8 s</td><td class="num">14,077 / 14,077</td></tr>
        <tr><th class="tool-tspp">tspp shared store (experimental)</th><td class="num strong-num">0.93 s (-61%)</td><td class="num strong-num">1.98 GiB (-49%)</td><td class="num strong-num">11.3 s (-45%)</td><td class="num">14,077 / 14,077</td></tr>
        <tr><td>bun check 1.5.0</td><td class="num">1.42 s</td><td class="num">0.80 GiB</td><td class="num">14.6 s</td><td class="num">reference comparator</td></tr>
      </tbody>
    </table>
  </div>
  <dl class="def-rows">
    <div>
      <dt>Dense keys &amp; closure invariant</dt>
      <dd>Every node and symbol gets a 32-bit dense <code>Key</code> in program order; published types and signatures
      get 32-bit <code>RecordId</code>s. Task-private IDs never enter shared tables.</dd>
    </div>
    <div>
      <dt>Zero-fill <code>mmap</code> tables</dt>
      <dd><code>CellArray</code> reserves virtual memory and packs a 32-bit value and 32-bit <code>CommitNumber</code>
      per 64-bit cell across five policies: <code>Frozen</code>, <code>Shared</code>, <code>Record</code>,
      <code>Ordered</code>, and <code>TaskLocal</code>.</dd>
    </div>
    <div>
      <dt>Snapshots &amp; serialized commits</dt>
      <dd>Tasks pin per-file commit snapshots per statement, buffer provisional recursive placeholders locally, and
      commit first-writer-wins under a short commit lock.</dd>
    </div>
    <div>
      <dt>Remaining open problem</dt>
      <dd>Some errors depend on the order in which tsgo makes types. The store uses single-threaded tsgo as its
      reference at every thread count. A worker can detect a conflict that forces one checker to start over, and
      a different schedule can expose other conflicts.
      <a href="{gh_blob}/docs/research/rust-ports-and-cpp.md#tspp-measurements">Read the measurements</a>.</dd>
    </div>
  </dl>
</section>

<section id="full-design-docs">
  <h2>Full internal design specs</h2>
  <p class="lede">The complete 5,000-word implementation specifications live in the repository at
  <a href="{gh_blob}/docs/design/architecture.md"><code>docs/design/architecture.md</code></a> and
  <a href="{gh_blob}/docs/design/parallel-checker.md"><code>docs/design/parallel-checker.md</code></a>
  (MIT License; Microsoft TypeScript Apache-2.0 notices in
  <a href="{gh_blob}/LICENSE-TYPESCRIPT"><code>LICENSE-TYPESCRIPT</code></a> and
  <a href="{gh_blob}/NOTICE"><code>NOTICE</code></a>).</p>
  <details>
    <summary>Read full architecture.md</summary>
    <div class="prose archive-body">{arch_full_html}</div>
  </details>
  <details>
    <summary>Read full parallel-checker.md</summary>
    <div class="prose archive-body">{par_full_html}</div>
  </details>
</section>
"""


def build_benchmarks_page(rounds):
    bench_md = read_document(ROOT / "docs/benchmarks.md")
    latest_platforms = benchmarks.latest_by_platform(rounds)
    if latest_platforms:
        trimmed = strip_markdown_section(bench_md, "Latest comparison")
        intro_md, rest_md = split_markdown_intro(trimmed)
        intro_html = markdown_to_html(intro_md, min_heading=2, add_ids=True) if intro_md else ""
        results_html = benchmarks.benchmarks_results_section(latest_platforms)
        rest_html = markdown_to_html(rest_md, min_heading=2, add_ids=True) if rest_md else ""
        body_html = f'<article class="prose">{intro_html}</article>{results_html}<article class="prose">{rest_html}</article>'
    else:
        body_html = f'<article class="prose">{markdown_to_html(bench_md, min_heading=2, add_ids=True, strip_h1=True)}</article>'
    archive_html = measurements_html()
    return f"""<section class="page-head">
  <h1>Benchmarks</h1>
  <nav class="subnav" aria-label="On this page">
    <a href="#results">Results</a>
    <a href="#where-tspp-leads-and-where-competitors-lead">Tradeoffs</a>
    <a href="#release-build-vs-pgo-bolt">PGO + BOLT</a>
    <a href="#methodology-and-caveats">Methodology</a>
    <a href="#run-the-benchmarks-yourself">Reproduce</a>
    <a href="#measurements-archive">History log</a>
  </nav>
</section>
{body_html}
<section id="measurements-archive">
  <h2>Detailed measurements log</h2>
  <p class="lede">Source: <code>docs/research/rust-ports-and-cpp.md</code>.</p>
  <details>
    <summary>Scanner, parser, allocator, cache tuning, checker pool, census, store prototype</summary>
    <div class="prose archive-body">{archive_html}</div>
  </details>
</section>
"""


def build_status_page(history, summary, failures, stages, packages, rounds, label, head):
    passing_main = history[-1]["passing"] if history else 0
    checked = summary.get("passed", 0) + summary.get("failed", 0)
    checker = next((p for p in packages if p["package"] == "checker"), None)
    meta_rows = [
        ("Passing on main", f"{passing_main:,} configurations in passing.txt"),
        ("Main commit", f"<code>{html.escape(head)}</code>"),
    ]
    if summary:
        meta_rows.append(("Latest run",
                          f"{html.escape(label or 'run')}: {summary.get('passed', 0):,} passing of {checked:,} checked; "
                          f"{summary.get('skipped', 0):,} skipped"))
    if failures:
        meta_rows.append(("Baseline mismatches", f"{len(failures[3])} (must be 0 to merge)"))

    meta_dl = "".join(f"<div><dt>{html.escape(k)}</dt><dd>{v}</dd></div>" for k, v in meta_rows)
    parts = [
        '<section class="page-head"><h1>Port status</h1>'
        f'<dl class="status-meta">{meta_dl}</dl></section>'
    ]

    parts.append('<section><h2>Conformance over time</h2><p class="lede">tsgo compiler and conformance test '
                 'configurations whose errors match tsgo exactly, at each merge to main since tests reaching '
                 'unfinished code began counting as failures.</p>')
    parts.append(history_chart(history, compact=False))
    parts.append('<details><summary>Table view</summary><div class="table-wrap"><table class="open-table"><thead><tr><th>Date</th>'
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
                     'configurations in the latest run.</p><div class="table-wrap"><table class="open-table"><thead><tr><th>Unported path</th>'
                     '<th class="num">Configurations</th><th class="barcol"></th><th class="num">Only blocker</th></tr></thead><tbody>')
        top = max(reasons.values()) if reasons else 1
        for name, count in reasons.most_common(30):
            bar = 100 * count / top
            parts.append(f'<tr><td><code>{html.escape(name)}</code></td><td class="num">{count:,}</td>'
                         f'<td class="barcol"><div class="bar-track"><span class="bar bar-tspp" style="width:{bar:.1f}%"></span></div></td>'
                         f'<td class="num">{sole.get(name, 0):,}</td></tr>')
        parts.append("</tbody></table></div>")
        if mismatches:
            parts.append('<h3>Baseline mismatches</h3><ul class="mono">' +
                         "".join(f"<li>{html.escape(m)}</li>" for m in mismatches) + "</ul>")
        parts.append("</section>")

    if packages:
        parts.append('<section><h2>Port completeness</h2><p class="lede">Go functions in the pinned version with matching '
                     'C++ definitions, by package. Only functions in use are ported, so 100% is not the goal.</p>'
                     '<div class="table-wrap"><table class="open-table"><thead><tr><th>Package</th>'
                     '<th class="num">Ported</th><th class="num">Go functions</th><th class="num">Share</th>'
                     '<th class="barcol"></th></tr></thead><tbody>')
        for p in sorted(packages, key=lambda r: -r["total"]):
            share = 100 * p["ported"] / p["total"]
            parts.append(f'<tr><td><code>{p["package"]}</code></td><td class="num">{p["ported"]:,}</td>'
                         f'<td class="num">{p["total"]:,}</td><td class="num">{share:.0f}%</td>'
                         f'<td class="barcol"><div class="bar-track"><span class="bar bar-tspp" style="width:{share:.1f}%"></span></div></td></tr>')
        parts.append("</tbody></table></div>")
        if checker:
            parts.append('<details><summary>Checker by Go file</summary><div class="table-wrap"><table class="open-table"><thead><tr><th>File</th>'
                         '<th class="num">Ported</th><th class="num">Go functions</th><th class="num">Share</th>'
                         '<th class="barcol"></th></tr></thead><tbody>')
            for f in sorted(checker["files"], key=lambda r: -r["total"]):
                share = 100 * f["ported"] / f["total"]
                parts.append(f'<tr><td><code>{f["file"]}</code></td><td class="num">{f["ported"]:,}</td>'
                             f'<td class="num">{f["total"]:,}</td><td class="num">{share:.0f}%</td>'
                             f'<td class="barcol"><div class="bar-track"><span class="bar bar-tspp" style="width:{share:.1f}%"></span></div></td></tr>')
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
  --bg: #fafaf8;
  --surface: #ffffff;
  --surface-alt: #f2f2ef;
  --text: #17191c;
  --muted: #5a616c;
  --rule: #e3e3df;
  --rule-strong: #c8c8c3;
  --accent: #0b6b63;
  --accent-hover: #08524c;
  --btn-text: #ffffff;
  --bar-tspp: #0b6b63;
  --bar-other: #a3a9b3;
  --accent-soft: #e8f4f2;
  --mono: ui-monospace, "SF Mono", "JetBrains Mono", Menlo, Consolas, monospace;
}
@media (prefers-color-scheme: dark) {
  :root {
    color-scheme: dark;
    --bg: #0f1113;
    --surface: #16181b;
    --surface-alt: #1e2125;
    --text: #e9ebee;
    --muted: #9ba2ad;
    --rule: #2a2e33;
    --rule-strong: #3a3f46;
    --accent: #4fd1c0;
    --accent-hover: #7ce2d4;
    --btn-text: #0f1113;
    --bar-tspp: #34c3b3;
    --bar-other: #5f6670;
    --accent-soft: #132b28;
  }
}
* { box-sizing: border-box; }
body {
  margin: 0;
  background: var(--bg);
  color: var(--text);
  font: 16px/1.6 ui-sans-serif, system-ui, -apple-system, "Segoe UI", Roboto, sans-serif;
  -webkit-font-smoothing: antialiased;
}
a { color: var(--accent); text-decoration: none; }
a:hover { text-decoration: underline; }
strong { font-weight: 650; }
.sr-only {
  position: absolute;
  width: 1px;
  height: 1px;
  padding: 0;
  margin: -1px;
  overflow: hidden;
  clip: rect(0, 0, 0, 0);
  white-space: nowrap;
  border: 0;
}
code, .mono {
  font-family: ui-monospace, "SF Mono", "JetBrains Mono", Menlo, Consolas, monospace;
  font-size: 0.88em;
}
:not(pre) > code {
  background: var(--surface-alt);
  padding: 1px 4px;
  border-radius: 3px;
}
pre {
  background: var(--surface);
  border: 1px solid var(--rule);
  border-radius: 6px;
  padding: 16px 18px;
  overflow-x: auto;
  line-height: 1.5;
  margin: 16px 0;
}
pre code { background: none; padding: 0; font-size: 13.5px; }
hr { border: 0; border-top: 1px solid var(--rule); margin: 40px 0; }
blockquote {
  margin: 16px 0;
  padding: 8px 16px;
  border-left: 3px solid var(--accent);
  background: var(--surface);
}

.site-header {
  position: sticky;
  top: 0;
  z-index: 10;
  background: var(--bg);
  border-bottom: 1px solid var(--rule);
}
.header-inner {
  max-width: 1080px;
  margin: 0 auto;
  padding: 12px 24px;
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 16px;
  flex-wrap: wrap;
}
.brand {
  display: inline-flex;
  align-items: center;
  gap: 9px;
  font-weight: 700;
  font-size: 17px;
  letter-spacing: -0.02em;
  color: var(--text);
}
.brand:hover { text-decoration: none; }
.site-header nav { display: flex; gap: 4px; flex-wrap: wrap; }
.site-header nav a {
  color: var(--muted);
  font-size: 14px;
  font-weight: 500;
  padding: 6px 11px;
  border-radius: 6px;
}
.site-header nav a:hover { color: var(--text); background: var(--surface-alt); text-decoration: none; }
.site-header nav a[aria-current="page"] {
  color: var(--text);
  background: var(--surface-alt);
  font-weight: 600;
}

main { max-width: 1080px; margin: 0 auto; padding: 40px 24px 72px; }
.hero { padding: 12px 0 8px; }
.hero h1 {
  margin: 0;
  font-size: clamp(2rem, 1.2rem + 3.2vw, 3.25rem);
  line-height: 1.08;
  letter-spacing: -0.03em;
  font-weight: 700;
  max-width: 20ch;
}
.hero-lead {
  font-size: 19px;
  line-height: 1.5;
  color: var(--text);
  margin: 20px 0 16px;
  max-width: 62ch;
}
.hero-meta {
  font-size: 13.5px;
  color: var(--muted);
  margin: 0 0 24px;
}
.actions { display: flex; align-items: center; flex-wrap: wrap; gap: 18px; }
.btn {
  display: inline-block;
  padding: 9px 18px;
  border-radius: 6px;
  font-size: 14.5px;
  font-weight: 600;
  border: 1px solid var(--rule-strong);
  background: var(--surface);
  color: var(--text);
}
.btn:hover { text-decoration: none; border-color: var(--accent); color: var(--accent); }
.btn-primary { background: var(--accent); border-color: var(--accent); color: var(--btn-text); }
.btn-primary:hover { background: var(--accent-hover); border-color: var(--accent-hover); color: var(--btn-text); }
.text-link { font-size: 15px; font-weight: 600; color: var(--accent); }

.page-head { padding: 4px 0 12px; }
.page-head h1 { margin: 0; font-size: 2rem; line-height: 1.15; letter-spacing: -0.025em; font-weight: 700; }
.subnav { display: flex; flex-wrap: wrap; gap: 8px 18px; padding-top: 12px; font-size: 14px; }
.subnav a { color: var(--muted); }
.subnav a:hover { color: var(--accent); }

h2 { font-size: 1.5rem; letter-spacing: -0.02em; margin: 72px 0 14px; font-weight: 650; }
main > section:first-child + section h2 { margin-top: 56px; }
.page-head + article h2:first-child, .page-head + section h2 { margin-top: 28px; }
h3 { font-size: 17px; margin: 28px 0 10px; font-weight: 650; letter-spacing: -0.01em; }
h4 { font-size: 14px; margin: 20px 0 6px; font-weight: 600; color: var(--muted); }
h2[id], h3[id], h4[id], section[id] { scroll-margin-top: 72px; }
.lede, .muted, .note { color: var(--muted); }
.lede { margin: 0 0 18px; max-width: 70ch; }
.note { font-size: 13.5px; margin: 14px 0 0; max-width: 72ch; }
.platform-reading { margin: 18px 0 0; max-width: 72ch; color: var(--muted); font-size: 15px; }
.prose p, .prose li { max-width: 72ch; }
.prose ul, .prose ol { padding-left: 22px; }
.prose li { margin: 5px 0; }

/* Open tables */
.table-wrap { overflow-x: auto; margin: 10px 0 16px; }
table {
  border-collapse: collapse;
  width: 100%;
  font-size: 14px;
  font-variant-numeric: tabular-nums;
}
th, td {
  text-align: left;
  padding: 8px 10px;
  border-bottom: 1px solid var(--rule);
  vertical-align: middle;
}
thead th {
  color: var(--muted);
  font-weight: 600;
  font-size: 12.5px;
  white-space: nowrap;
  border-bottom: 1px solid var(--rule-strong);
  padding-top: 6px;
  padding-bottom: 8px;
}
tbody th { font-weight: 500; color: var(--text); white-space: nowrap; }
tbody th.tool-tspp { font-weight: 650; }
tbody tr:last-child th, tbody tr:last-child td { border-bottom: 0; }
td.num, th.num { text-align: right; white-space: nowrap; }
td.strong-num { font-weight: 650; }
.comp-table td.num { color: var(--muted); }
.comp-table td.num strong { color: var(--text); font-weight: 650; }
table caption {
  text-align: left;
  color: var(--muted);
  font-size: 13px;
  font-weight: 600;
  padding: 0 0 8px;
}
.fe-table { max-width: 520px; }

/* CSS bars */
.barcol { width: 28%; min-width: 84px; }
.bar-track {
  position: relative;
  width: 100%;
  height: 10px;
  display: flex;
  align-items: center;
}
.bar {
  display: block;
  height: 8px;
  min-width: 2px;
  border-radius: 0 2px 2px 0;
}
.bar-tspp { background: var(--bar-tspp); }
.bar-other { background: var(--bar-other); }
.bar-incomplete { background: transparent; border: 1.5px solid var(--bar-tspp); }
.bar-tick {
  position: absolute;
  top: -1px;
  bottom: -1px;
  width: 1.5px;
  background: var(--text);
  opacity: 0.55;
}
.pair-bars { display: flex; flex-direction: column; gap: 3px; }
.pair-bars .bar { height: 6px; }

.summary-grid, .bench-pair {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 28px 36px;
}
@media (max-width: 840px) {
  .summary-grid, .bench-pair { grid-template-columns: 1fr; gap: 24px; }
}

/* CSS-only platform switch */
.platforms { position: relative; }
.plat-input { position: absolute; opacity: 0; pointer-events: none; }
.plat-switch {
  display: inline-flex;
  gap: 4px;
  padding: 3px;
  background: var(--surface-alt);
  border-radius: 7px;
  margin-bottom: 18px;
}
.plat-switch label {
  cursor: pointer;
  padding: 6px 14px;
  border-radius: 5px;
  font-size: 14px;
  font-weight: 500;
  color: var(--muted);
  user-select: none;
}
.plat-switch label:hover { color: var(--text); }
#plat-linux-x86_64:checked ~ .plat-panel[data-plat="darwin-arm64"],
#plat-darwin-arm64:checked ~ .plat-panel[data-plat="linux-x86_64"] { display: none; }
#plat-linux-x86_64:checked ~ .plat-switch label[for="plat-linux-x86_64"],
#plat-darwin-arm64:checked ~ .plat-switch label[for="plat-darwin-arm64"] {
  color: var(--text);
  background: var(--surface);
  font-weight: 600;
  box-shadow: 0 0 0 1px var(--rule-strong);
}
#plat-linux-x86_64:focus-visible ~ .plat-switch label[for="plat-linux-x86_64"],
#plat-darwin-arm64:focus-visible ~ .plat-switch label[for="plat-darwin-arm64"] {
  outline: 2px solid var(--accent);
  outline-offset: 2px;
}
@media print {
  .plat-panel { display: block !important; }
  .plat-switch { display: none; }
}

/* Conformance split */
.split-2 {
  display: grid;
  grid-template-columns: minmax(0, 1.15fr) minmax(0, 1fr);
  gap: 28px 36px;
  align-items: start;
}
@media (max-width: 820px) {
  .split-2 { grid-template-columns: 1fr; }
}
.fact-list { list-style: none; padding: 0; margin: 0; }
.fact-list li {
  padding: 10px 0;
  border-bottom: 1px solid var(--rule);
  font-size: 15px;
}
.fact-list li:first-child { padding-top: 0; }
.fact-list li:last-child { border-bottom: 0; }
.conf-figure { margin: 0; }
.conf-figure figcaption { font-size: 13px; color: var(--muted); margin-top: 8px; }

/* Hairline definition rows */
.def-rows { margin: 0; display: block; }
.def-rows > div {
  display: grid;
  grid-template-columns: minmax(180px, 260px) minmax(0, 1fr);
  gap: 8px 32px;
  padding: 16px 0;
  border-bottom: 1px solid var(--rule);
}
.def-rows > div:first-child { border-top: 1px solid var(--rule); }
.def-rows dt { font-weight: 650; color: var(--text); font-size: 15.5px; }
.def-rows dd { margin: 0; color: var(--muted); font-size: 15px; max-width: 60ch; }
@media (max-width: 660px) {
  .def-rows > div { grid-template-columns: 1fr; gap: 4px; }
}

/* Shared-store progress list */
.roadmap { list-style: none; padding: 0; margin: 18px 0 0; max-width: 68ch; }
.roadmap li {
  display: flex;
  align-items: baseline;
  justify-content: space-between;
  gap: 16px;
  padding: 10px 0;
  border-bottom: 1px solid var(--rule);
  font-size: 15px;
}
.roadmap li:first-child { border-top: 1px solid var(--rule); }
.roadmap .step-text { display: flex; align-items: baseline; gap: 10px; }
.roadmap .step-text::before {
  content: "";
  flex: 0 0 8px;
  width: 8px;
  height: 8px;
  border-radius: 50%;
  transform: translateY(-1px);
}
.roadmap li.done .step-text::before { background: var(--accent); }
.roadmap li.next .step-text::before { border: 2px solid var(--accent); background: transparent; }
.roadmap li.planned .step-text::before { border: 1.5px solid var(--muted); background: transparent; }
.roadmap .step-state { font-size: 13px; font-weight: 600; color: var(--muted); white-space: nowrap; }
.roadmap li.done .step-state { color: var(--accent); }
.roadmap li.next .step-state { color: var(--text); }

/* Status header metadata */
.status-meta {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(220px, 1fr));
  gap: 10px 28px;
  margin: 18px 0 0;
  padding: 14px 0;
  border-top: 1px solid var(--rule);
  border-bottom: 1px solid var(--rule);
}
.status-meta > div { display: flex; flex-direction: column; gap: 2px; }
.status-meta dt { font-size: 12.5px; font-weight: 600; color: var(--muted); }
.status-meta dd { margin: 0; font-size: 14.5px; color: var(--text); font-variant-numeric: tabular-nums; }

/* Charts */
.chart {
  width: 100%;
  height: auto;
  background: var(--surface);
  border: 1px solid var(--rule);
  border-radius: 6px;
}
.chart .grid { stroke: var(--rule); stroke-width: 1; }
.chart .axis { stroke: var(--rule-strong); stroke-width: 1; }
.chart .tick { fill: var(--muted); font-size: 11px; font-variant-numeric: tabular-nums; }
.chart .line { fill: none; stroke: var(--bar-tspp); stroke-width: 2; stroke-linejoin: round; }
.chart .dot { fill: var(--bar-tspp); }
.chart .hit { fill: transparent; }
.chart .pt:hover .dot { r: 5; }

.bench-pair figure { margin: 0; }
.bench-pair figcaption { color: var(--muted); font-size: 13px; font-weight: 600; margin-bottom: 6px; }
.bench-trend .series-low { stroke: var(--bar-tspp); fill: var(--bar-tspp); stroke-width: 2; }
.bench-trend .series-high { stroke: var(--text); fill: var(--text); stroke-width: 2; }
.bench-trend line.series-high { stroke-dasharray: 5 3; }
.bench-trend .incomplete { fill: var(--surface); }
.legend { font-size: 13px; color: var(--muted); display: flex; gap: 16px; margin-bottom: 10px; }
.legend span::before {
  content: "";
  display: inline-block;
  vertical-align: middle;
  width: 18px;
  margin-right: 6px;
}
.legend .leg-low::before { border-top: 2px solid var(--bar-tspp); }
.legend .leg-high::before { border-top: 2px dashed var(--text); }

/* Architecture diagrams */
.arch-figure { margin: 18px 0 24px; }
.arch-figure figcaption { font-size: 13px; color: var(--muted); margin-top: 8px; }
.arch-diagram {
  display: block;
  width: 100%;
  height: auto;
  background: var(--surface);
  border: 1px solid var(--rule);
  border-radius: 8px;
}
.arch-diagram .diag-kicker { font-size: 10px; font-weight: 700; letter-spacing: 0.06em; fill: var(--muted); }
.arch-diagram .diag-accent { fill: var(--accent); }
.arch-diagram .diag-title { font-size: 14px; font-weight: 650; fill: var(--text); }
.arch-diagram .diag-label { font-size: 13px; font-weight: 600; fill: var(--text); }
.arch-diagram .diag-sub { font-size: 11.5px; fill: var(--muted); }
.arch-diagram .diag-cell { font-size: 11.5px; font-weight: 500; fill: var(--text); font-family: var(--mono); }
.arch-diagram .diag-mono { font-size: 12.5px; font-weight: 650; fill: var(--muted); font-family: var(--mono); }
.arch-diagram .diag-note { font-size: 11.5px; fill: var(--muted); }
.badge-exp {
  display: inline-block;
  vertical-align: middle;
  margin-left: 8px;
  padding: 2px 8px;
  font-size: 12px;
  font-weight: 600;
  color: var(--accent);
  background: var(--accent-soft);
  border-radius: 999px;
}

dl { display: grid; grid-template-columns: max-content 1fr; gap: 4px 16px; font-size: 14px; }
dt { font-weight: 600; }
dd { margin: 0; color: var(--muted); overflow-wrap: anywhere; }
details { margin-top: 14px; }
summary { cursor: pointer; color: var(--accent); font-weight: 500; font-size: 14px; }
.archive-body { margin-top: 16px; }

.site-footer {
  border-top: 1px solid var(--rule);
  margin-top: 56px;
}
.footer-inner {
  max-width: 1080px;
  margin: 0 auto;
  padding: 24px;
  font-size: 13px;
}
.footer-inner p { margin: 4px 0; }

@media (max-width: 560px) {
  .site-header { position: static; }
  .col-cpu { display: none; }
  .summary-table .barcol { display: none; }
  .chart .tick { font-size: 17px; }
  .chart .tick-minor { display: none; }
}
@media (max-width: 480px) {
  .header-inner, main, .footer-inner { padding-left: 16px; padding-right: 16px; }
  table { font-size: 13px; }
  th, td { padding: 7px 6px; }
  .barcol { min-width: 56px; }
}
"""


def parse_import_run_spec(spec):
    """Parse PLATFORM=PATH:LABEL (or PLATFORM=PATH) into (platform_id, path, build_label)."""
    if "=" not in spec:
        raise ValueError(f"invalid --import-run {spec!r}; expected PLATFORM=PATH[:BUILD_LABEL]")
    plat, rest = spec.split("=", 1)
    if ":" in rest:
        path_str, build_label = rest.rsplit(":", 1)
    else:
        path_str, build_label = rest, "Release"
    return plat.strip(), Path(path_str.strip()), build_label.strip()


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
        rounds = benchmarks.merge_rounds(site_data.get("benchmarks", []), benchmarks.read_rounds(args.bench_history))
    else:
        data_home = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share")
        local_history = data_home / "tspp-bench/history.jsonl"
        local_rounds = benchmarks.read_rounds(local_history) if local_history.is_file() else []
        rounds = benchmarks.merge_rounds(site_data.get("benchmarks", []), local_rounds)

    for spec in args.import_run or []:
        plat, run_path, build_label = parse_import_run_spec(spec)
        imported = benchmarks.read_run_json(run_path, plat, build_label)
        rounds = benchmarks.merge_rounds(rounds, [imported])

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

    now_utc = datetime.datetime.now(datetime.timezone.utc)
    generated = now_utc.strftime("%Y-%m-%d %H:%M UTC")
    updated_date = now_utc.strftime("%Y-%m-%d")
    site_url = args.site_url

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    (out / "style.css").write_text(STYLESHEET)
    icon_src = ROOT / "assets/icon.svg"
    if icon_src.is_file():
        shutil.copyfile(icon_src, out / "icon.svg")
    for name in ("store-corpus-2026-12-27.csv", "store-rechecks-2026-12-27.csv"):
        shutil.copyfile(ROOT / "docs/research" / name, out / name)

    pages = [
        (
            "index.html",
            "tspp: TypeScript 7 type checker in C++20",
            "C++20 and oneTBB port of Microsoft's TypeScript 7 type checker (tsgo), built for Linux x86-64 and Apple Silicon.",
            "index",
            "",
            build_overview_page(history, rounds, ts_version),
            True,
        ),
        (
            "architecture.html",
            "Architecture | tspp",
            "C++20 memory model, oneTBB front end, 32-byte Type layout, differential Go oracles, and shared-store parallel checker design.",
            "architecture",
            "architecture.html",
            build_architecture_page(),
            False,
        ),
        (
            "benchmarks.html",
            "Benchmarks | tspp",
            "Linux x86-64 and Apple Silicon performance and memory comparison of tspp against tsgo, tsrs, tsc-rs, and bun check.",
            "benchmarks",
            "benchmarks.html",
            build_benchmarks_page(rounds),
            True,
        ),
        (
            "status.html",
            "Port status | tspp",
            "Conformance history, Go-to-C++ port completeness, differential oracle results, and timing trends.",
            "status",
            "status.html",
            build_status_page(history, summary, failures, stages, packages, rounds, args.label, head),
            False,
        ),
    ]
    for filename, title, desc, active, canonical_path, body, hash_sync in pages:
        (out / filename).write_text(page_shell(
            title=title,
            description=desc,
            active=active,
            body=body,
            updated_date=updated_date,
            site_url=site_url,
            canonical_path=canonical_path,
            include_hash_sync=hash_sync,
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
    parser.add_argument("--import-run", action="append", default=[], metavar="PLATFORM=PATH:LABEL",
                        help="import a bench/run.py --json-out file for PLATFORM (repeatable)")
    parser.add_argument("--failures")
    parser.add_argument("--summary")
    parser.add_argument("--label", help="what the latest run measured, such as a branch name")
    parser.add_argument("--check-log")
    parser.add_argument("--site-url", default=DEFAULT_SITE_URL,
                        help=f"Public URL (default: {DEFAULT_SITE_URL})")
    parser.add_argument("--site-data", default=str(DEFAULT_SITE_DATA),
                        help="checked-in JSON fallback for shallow or CI builds (pass '' to disable)")
    parser.add_argument("--bench-history", default=None,
                        help="JSONL from bench/dashboard.sh (defaults to local durable history merged with site-data.json; pass '' to disable)")
    args = parser.parse_args(argv)
    if not args.out and not args.update_data:
        parser.error("--out or --update-data is required")
    render(args)


if __name__ == "__main__":
    sys.exit(main())
