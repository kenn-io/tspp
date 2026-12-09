#!/usr/bin/env python3
"""Render the tspp status dashboard: conformance, port completeness, and performance.

usage: tools/status/render.py --out DIR [--failures FILE] [--summary LINE] [--check-log FILE]

--failures is the file written by `tspp-conformance --failures`, --summary its last stdout line
("tspp-conformance: N passed, ..."), and --check-log a `scripts/check.sh --full` log. Each is optional; the page
shows what it is given. Conformance history comes from tools/conformance/passing.txt on origin/main, completeness
from comparing Go function names at the pin with C++ definitions in src/, and performance from the "tspp
measurements" section of docs/research/rust-ports-and-cpp.md and project rounds recorded by bench/dashboard.sh.
"""

import argparse
import collections
import datetime
import html
import json
import os
import re
import subprocess
import sys
from pathlib import Path

import benchmarks

ROOT = Path(__file__).resolve().parents[2]
GO_ROOT = ROOT / "ts-ref" / "tsc" / "internal"
PASSING = "tools/conformance/passing.txt"


def git(*args):
    return subprocess.run(["git", *args], cwd=ROOT, capture_output=True, text=True, check=True).stdout


def conformance_history():
    points = []
    for line in git("log", "--first-parent", "--format=%H %cs %s", "origin/main", "--", PASSING).splitlines():
        sha, date, subject = line.split(" ", 2)
        count = sum(1 for entry in git("show", f"{sha}:{PASSING}").splitlines() if entry.strip())
        points.append({"sha": sha[:7], "date": date, "subject": subject, "passing": count})
    points.reverse()
    # The ratchet counted syntax and binding diagnostics until the checker skeleton made every configuration that
    # reaches unported checker code fail; the history starts there, at its lowest point.
    if points:
        start = min(range(len(points)), key=lambda k: points[k]["passing"])
        points = points[start:]
    return points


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
    numbers = dict(re.findall(r"(\d+) (passed|failed|skipped)", line or ""))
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


def completeness():
    rows = []
    for src_dir in sorted(p for p in (ROOT / "src").iterdir() if p.is_dir()):
        go_dir = GO_ROOT / src_dir.name
        if not go_dir.is_dir():
            continue
        defined = set()
        for path in list(src_dir.glob("*.cpp")) + list(src_dir.glob("*.hpp")) + list(src_dir.glob("*.inc")):
            for match in CPP_DEF.finditer(path.read_text(errors="replace")):
                defined.add(match.group(1))
        go_names = []
        files = []
        for go_file in sorted(go_dir.glob("*.go")):
            if go_file.name.endswith("_test.go"):
                continue
            names = [lower_first(n) for n in GO_FUNC.findall(go_file.read_text(errors="replace"))]
            if not names:
                continue
            ported = sum(1 for n in names if n in defined or n[:1].upper() + n[1:] in defined)
            files.append({"file": go_file.name, "total": len(names), "ported": ported})
            go_names.extend(names)
        total = sum(f["total"] for f in files)
        ported = sum(f["ported"] for f in files)
        if total:
            rows.append({"package": src_dir.name, "total": total, "ported": ported, "files": files})
    return rows


def measurements_html():
    text = (ROOT / "docs/research/rust-ports-and-cpp.md").read_text()
    start = text.find("## tspp measurements")
    if start < 0:
        return "<p>No measurements recorded.</p>"
    body = text[start:].split("\n", 1)[1]
    following = re.search(r"^## ", body, re.M)
    if following:
        body = body[: following.start()]
    return markdown_to_html(body)


def inline(text):
    text = html.escape(text)
    text = re.sub(r"`([^`]+)`", r"<code>\1</code>", text)
    text = re.sub(r"\*\*([^*]+)\*\*", r"<strong>\1</strong>", text)
    return text


def markdown_to_html(markdown):
    out = []
    lines = markdown.strip("\n").splitlines()
    i = 0
    while i < len(lines):
        line = lines[i]
        if heading := re.match(r"(#{1,6}) (.*)", line):
            # The page's own headings are h1 and h2, so the measurements section starts at h3.
            level = max(3, len(heading.group(1)))
            out.append(f"<h{level}>{inline(heading.group(2))}</h{level}>")
            i += 1
        elif line.startswith("|"):
            rows = []
            while i < len(lines) and lines[i].startswith("|"):
                rows.append([cell.strip() for cell in lines[i].strip().strip("|").split("|")])
                i += 1
            header, body = rows[0], [r for r in rows[2:]]
            aligns = ["num" if cell.endswith(":") else "" for cell in rows[1]] if len(rows) > 1 else []
            out.append('<div class="table-wrap"><table><thead><tr>')
            out.extend(f'<th class="{aligns[k] if k < len(aligns) else ""}">{inline(c)}</th>' for k, c in enumerate(header))
            out.append("</tr></thead><tbody>")
            for row in body:
                out.append("<tr>" + "".join(
                    f'<td class="{aligns[k] if k < len(aligns) else ""}">{inline(c)}</td>' for k, c in enumerate(row)) + "</tr>")
            out.append("</tbody></table></div>")
        elif line.strip() == "":
            i += 1
        elif line.startswith("```"):
            i += 1
            block = []
            while i < len(lines) and not lines[i].startswith("```"):
                block.append(lines[i])
                i += 1
            i += 1
            out.append(f"<pre>{html.escape(chr(10).join(block))}</pre>")
        else:
            # The first line is text whatever it starts with (no other branch took it), so every pass advances.
            para = [line]
            i += 1
            while i < len(lines) and lines[i].strip() and not lines[i].startswith(("|", "```")) and \
                    not re.match(r"#{1,6} ", lines[i]):
                para.append(lines[i])
                i += 1
            joined = " ".join(para)
            if joined.startswith("- "):
                items = re.split(r"(?:^| )- ", joined)
                out.append("<ul>" + "".join(f"<li>{inline(x)}</li>" for x in items if x.strip()) + "</ul>")
            else:
                out.append(f"<p>{inline(joined)}</p>")
    return "\n".join(out)


def merged_prs():
    try:
        out = subprocess.run(["gh", "pr", "list", "--state", "merged", "--limit", "15", "--json",
                              "number,title,mergedAt"], cwd=ROOT, capture_output=True, text=True, check=True).stdout
        return json.loads(out)
    except (subprocess.CalledProcessError, FileNotFoundError, json.JSONDecodeError):
        return []


def open_prs():
    try:
        out = subprocess.run(["gh", "pr", "list", "--state", "open", "--json", "number,title,headRefName"],
                             cwd=ROOT, capture_output=True, text=True, check=True).stdout
        return json.loads(out)
    except (subprocess.CalledProcessError, FileNotFoundError, json.JSONDecodeError):
        return []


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
    for k, (x, y, p) in enumerate(zip(xs, ys, points)):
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


def render(args):
    history = conformance_history()
    summary = parse_summary(args.summary) if args.summary else {}
    failures = parse_failures(args.failures) if args.failures else None
    stages = parse_check_log(args.check_log) if args.check_log else []
    packages = completeness()
    head = git("rev-parse", "--short", "origin/main").strip()
    generated = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d %H:%M UTC")

    passing_main = history[-1]["passing"] if history else 0
    checked = summary.get("passed", 0) + summary.get("failed", 0)
    tiles = [("Passing on main", f"{passing_main:,}", "configurations in passing.txt")]
    if summary:
        tiles.append(("Latest run", f"{summary.get('passed', 0):,}",
                      f"{args.label or 'run'}: passing of {checked:,} checked; {summary.get('skipped', 0):,} skipped"))
    if failures:
        tiles.append(("Baseline mismatches", f"{len(failures[3])}", "must be 0 to merge"))
    checker = next((p for p in packages if p["package"] == "checker"), None)
    if checker:
        tiles.append(("Checker functions", f"{100 * checker['ported'] / checker['total']:.0f}%",
                      f"{checker['ported']:,} of {checker['total']:,} Go functions have a C++ definition"))

    parts = []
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

    rounds = benchmarks.read_rounds(args.bench_history) if args.bench_history else []
    parts.append(benchmarks.section(rounds))

    if failures:
        failing, reasons, sole, mismatches = failures
        parts.append('<section><h2>What blocks the rest</h2><p class="lede">Unported code paths reached by failing '
                     'configurations in the latest run. "Only blocker" counts configurations for which porting that '
                     'one path is the last thing missing.</p><div class="table-wrap"><table><thead><tr><th>Unported path</th>'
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

    parts.append('<section><h2>Port completeness</h2><p class="lede">Go functions in the pinned version with matching '
                 'C++ definitions, by package. Only functions in use are ported, so 100% is not the goal.</p><div class="table-wrap"><table><thead><tr><th>Package</th>'
                 '<th class="num">Ported</th><th class="num">Go functions</th><th class="num">Share</th><th class="barcol"></th></tr></thead><tbody>')
    for p in sorted(packages, key=lambda r: -r["total"]):
        share = 100 * p["ported"] / p["total"]
        parts.append(f'<tr><td><code>{p["package"]}</code></td><td class="num">{p["ported"]:,}</td>'
                     f'<td class="num">{p["total"]:,}</td><td class="num">{share:.0f}%</td>'
                     f'<td class="barcol"><span class="bar" style="width:{share:.1f}%"></span></td></tr>')
    parts.append("</tbody></table></div>")
    if checker:
        parts.append('<details><summary>Checker by Go file</summary><div class="table-wrap"><table><thead><tr><th>File</th>'
                     '<th class="num">Ported</th><th class="num">Go functions</th><th class="num">Share</th><th class="barcol"></th>'
                     '</tr></thead><tbody>')
        for f in sorted(checker["files"], key=lambda r: -r["total"]):
            share = 100 * f["ported"] / f["total"]
            parts.append(f'<tr><td><code>{f["file"]}</code></td><td class="num">{f["ported"]:,}</td><td class="num">{f["total"]:,}</td>'
                         f'<td class="num">{share:.0f}%</td><td class="barcol"><span class="bar" style="width:{share:.1f}%"></span></td></tr>')
        parts.append("</tbody></table></div></details>")
    parts.append("</section>")

    if stages:
        parts.append('<section><h2>Compiler comparisons</h2><p class="lede">Latest <code>scripts/check.sh --full</code> '
                     'comparison of each stage\'s output with tsgo over the corpus.</p><ul class="mono">' +
                     "".join(f"<li><strong>{html.escape(s)}</strong>: {html.escape(r)}</li>" for s, r in stages) + "</ul></section>")

    prs_open = open_prs()
    prs = merged_prs()
    if prs_open or prs:
        parts.append("<section><h2>Changes</h2>")
        if prs_open:
            parts.append("<h3>Open</h3><ul>" + "".join(
                f'<li>#{p["number"]} {html.escape(p["title"])}</li>' for p in prs_open) + "</ul>")
        if prs:
            parts.append("<h3>Recently merged</h3><ul>" + "".join(
                f'<li>#{p["number"]} {html.escape(p["title"])} <span class="muted">{p["mergedAt"][:10]}</span></li>'
                for p in prs) + "</ul>")
        parts.append("</section>")

    parts.append(f'<section><h2>Performance</h2><p class="lede">Measurements recorded in '
                 f'<code>docs/research/rust-ports-and-cpp.md</code>, release preset.</p>{measurements_html()}</section>')

    page = TEMPLATE.replace("{{generated}}", generated).replace("{{head}}", head).replace("{{body}}", "\n".join(parts))
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    (out / "index.html").write_text(page)
    data = {"generated": generated, "main": head, "history": history, "summary": summary,
            "packages": [{k: v for k, v in p.items() if k != "files"} for p in packages]}
    if rounds:
        data["benchmarks"] = rounds
    if failures:
        data["unported"] = dict(failures[1].most_common())
        data["mismatches"] = failures[3]
    (out / "status.json").write_text(json.dumps(data, indent=1))


TEMPLATE = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>tspp status</title>
<style>
:root {
  color-scheme: light;
  --bg: #fbfbfa; --surface: #ffffff; --text: #191919; --muted: #666666; --rule: #e4e4e0;
  --series: #257de0; --bar: #d6e6f8;
}
@media (prefers-color-scheme: dark) {
  :root { color-scheme: dark; --bg: #121212; --surface: #191919; --text: #efefef; --muted: #9c9c9c; --rule: #2e2e2e;
    --series: #338ced; --bar: #1d3550; }
}
* { box-sizing: border-box; }
body { margin: 0; background: var(--bg); color: var(--text);
  font: 15px/1.5 ui-sans-serif, system-ui, -apple-system, "Segoe UI", sans-serif; }
main { max-width: 980px; margin: 0 auto; padding: 32px 20px 64px; }
header h1 { margin: 0; font-size: 26px; letter-spacing: -0.01em; }
header p { margin: 4px 0 0; color: var(--muted); }
h2 { font-size: 18px; margin: 40px 0 6px; }
h3 { font-size: 15px; margin: 24px 0 8px; }
.lede, .muted { color: var(--muted); }
.lede { margin: 0 0 14px; max-width: 70ch; }
code, .mono { font-family: ui-monospace, "SF Mono", Menlo, monospace; font-size: 13px; }
.tiles { display: grid; grid-template-columns: repeat(auto-fit, minmax(200px, 1fr)); gap: 12px; margin-top: 24px; }
.tile { background: var(--surface); border: 1px solid var(--rule); border-radius: 10px; padding: 14px 16px; }
.tile-label { color: var(--muted); font-size: 13px; }
.tile-value { font-size: 28px; font-weight: 600; font-variant-numeric: tabular-nums; margin: 2px 0; }
.tile-note { color: var(--muted); font-size: 12px; }
.chart { width: 100%; height: auto; background: var(--surface); border: 1px solid var(--rule); border-radius: 10px; }
.chart .grid { stroke: var(--rule); stroke-width: 1; }
.chart .axis { stroke: var(--muted); stroke-width: 1; }
.chart .tick { fill: var(--muted); font-size: 11px; font-variant-numeric: tabular-nums; }
.chart .line { fill: none; stroke: var(--series); stroke-width: 2; stroke-linejoin: round; }
.chart .dot { fill: var(--series); stroke: var(--surface); stroke-width: 2; }
.chart .hit { fill: transparent; }
.chart .pt:hover .dot { r: 6; }
.table-wrap { overflow-x: auto; }
table { border-collapse: collapse; width: 100%; background: var(--surface); border: 1px solid var(--rule);
  border-radius: 10px; overflow: hidden; font-size: 14px; }
th, td { text-align: left; padding: 6px 12px; border-bottom: 1px solid var(--rule); vertical-align: top; }
th { color: var(--muted); font-weight: 500; font-size: 13px; }
td.num, th.num { text-align: right; font-variant-numeric: tabular-nums; white-space: nowrap; }
.barcol { width: 28%; min-width: 80px; }
.bar { display: block; height: 12px; margin-top: 5px; background: var(--series); opacity: 0.55; border-radius: 0 4px 4px 0; }
#benchmarks h3 { margin-top: 28px; }
#benchmarks h4 { margin: 18px 0 4px; font-size: 14px; }
.bench-pair { display: grid; grid-template-columns: repeat(auto-fit,minmax(min(100%,360px),1fr)); gap: 12px; }
.bench-pair caption, .bench-pair figcaption { text-align: left; color: var(--muted); font-size: 13px; padding: 4px 0; }
.bench-pair th, .bench-pair td { padding: 5px 8px; }
.bench-pair tbody th { color: var(--text); }
.bench-pair small { display: block; color: var(--muted); font-size: 11px; }
.relative { width: 27%; font-variant-numeric: tabular-nums; }
.ratio { display: block; width: 100%; height: 9px; }
.ratio rect { fill: var(--series); }
.ratio line { stroke: var(--text); vector-effect: non-scaling-stroke; }
.ratio .incomplete { stroke: var(--series); fill: var(--surface); }
.bench-pair figure { margin: 0; }
.bench-trend .series-1 { stroke: var(--series); fill: var(--series); stroke-width: 2; }
.bench-trend .series-16 { stroke: var(--text); fill: var(--text); stroke-width: 2; }
.bench-trend line.series-16 { stroke-dasharray: 5 3; }
.bench-trend .incomplete { fill: var(--surface); }
.legend { font-size: 13px; color: var(--muted); display: flex; gap: 16px; }
.legend span::before { content: ""; display: inline-block; vertical-align: middle; width: 18px;
  margin-right: 5px; border-top: 2px solid var(--series); }
.legend span + span::before { border-top: 2px dashed var(--text); }
#benchmarks dd { margin: 0 0 6px; overflow-wrap: anywhere; }
details { margin-top: 10px; }
summary { cursor: pointer; color: var(--muted); }
ul { padding-left: 20px; }
</style>
</head>
<body>
<main>
<header>
<h1>tspp</h1>
<p>C++20 port of the TypeScript 7 type checker. Main at <code>{{head}}</code>, generated {{generated}}.</p>
</header>
{{body}}
</main>
</body>
</html>
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", required=True)
    parser.add_argument("--failures")
    parser.add_argument("--summary")
    parser.add_argument("--label", help="what the latest run measured, such as a branch name")
    parser.add_argument("--check-log")
    data_home = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share")
    history = data_home / "tspp-bench/history.jsonl"
    parser.add_argument("--bench-history", type=Path, default=history if history.is_file() else None,
                        help="JSONL from bench/dashboard.sh (defaults to its durable history, if present)")
    render(parser.parse_args())


if __name__ == "__main__":
    sys.exit(main())
