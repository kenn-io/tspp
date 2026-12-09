"""Static charts and tables for the JSONL rounds written by bench/dashboard.sh."""

from datetime import datetime
from html import escape
import json
import math
from pathlib import Path

PHASES = {"check": "Type checking", "listFilesOnly": "File listing"}
TOOLS = {"tspp": "tspp", "tsgo": "tsgo", "tsrs": "tsrs", "tsc-rs": "ts-rust (tsc-rs)", "bun": "bun check"}


def read_rounds(path):
    return sorted((json.loads(line) for line in Path(path).read_text().splitlines() if line.strip()),
                  key=lambda r: r["date"])


def measured(row):
    return row and row["status"] in ("ok", "incomplete") and row["wall_s"] > 0


def format_rss_gib(row):
    rss = row.get("rss_kib")
    if not rss:
        return "—"
    return f"{rss / (1024 * 1024):.2f}"


def format_cpu_s(row):
    user = row.get("user_s")
    sys_s = row.get("sys_s")
    if user is None or sys_s is None:
        return "—"
    return f"{user + sys_s:.2f}"


def comparison(rows):
    indexed = {(r["tool"], r["threads"]): r for r in rows}

    def ratio(row):
        baseline = indexed.get(("tsgo", row["threads"]))
        if measured(row) and measured(baseline) and baseline["status"] == "ok":
            return row["wall_s"] / baseline["wall_s"]
        return None

    scale = max(1, *(ratio(r) or 0 for r in rows))
    panels = []
    for threads in (1, 16):
        body = []
        for tool, name in TOOLS.items():
            row = indexed.get((tool, threads))
            if not row:
                continue
            status = row["status"]
            value = ratio(row)
            bar = "—"
            if value is not None:
                width = 100 * value / scale
                mark = 100 / scale
                bar = (f'<svg class="ratio" viewBox="0 0 100 10" preserveAspectRatio="none" aria-hidden="true">'
                       f'<rect class="{status} tool-{escape(tool)}" width="{width:.2f}" height="8" y="1"/>'
                       f'<line x1="{mark:.2f}" x2="{mark:.2f}" y1="0" y2="10"/></svg>{value:.2f}×')
            errors = row.get("errors")
            count = "—" if errors is None else f"{errors:,}"
            baseline = indexed.get(("tsgo", threads))
            if tool == "tspp" and errors is not None and baseline and baseline.get("errors") is not None:
                diff = errors - baseline["errors"]
                if diff:
                    count += f'<small>{diff:+,} vs tsgo</small>'
            label = name if status == "ok" else f'{name}<small>{escape(status)}</small>'
            wall = f'{row["wall_s"]:.2f}' if "wall_s" in row else "—"
            cpu = format_cpu_s(row)
            rss = format_rss_gib(row)
            row_cls = ' class="row-tspp"' if tool == "tspp" else ""
            body.append(
                f'<tr{row_cls}><th scope="row">{label}</th><td class="relative">{bar}</td>'
                f'<td class="num">{wall}</td><td class="num">{cpu}</td>'
                f'<td class="num">{rss}</td><td class="num">{count}</td></tr>'
            )
        panels.append(
            f'<div class="table-wrap"><table><caption>{threads} thread{"s" if threads > 1 else ""}</caption>'
            '<thead><tr><th>Tool</th><th>vs tsgo</th><th class="num">Wall (s)</th>'
            '<th class="num">CPU (s)</th><th class="num">RSS (GiB)</th>'
            f'<th class="num">Errors</th></tr></thead><tbody>{"".join(body)}</tbody></table></div>'
        )
    return f'<div class="bench-pair">{"".join(panels)}</div>'


def overview_bars(latest_round):
    """Render compact horizontal wall-time bar charts for the latest check round (16 threads)."""
    if not latest_round:
        return ""
    panels = []
    for project, info in latest_round.get("projects", {}).items():
        rows = [
            r for r in latest_round.get("results", [])
            if r["project"] == project and r["phase"] == "check" and r["threads"] == 16 and measured(r)
        ]
        if not rows:
            continue
        by_tool = {r["tool"]: r for r in rows}
        ordered = [(t, TOOLS[t], by_tool[t]) for t in TOOLS if t in by_tool]
        vmax = max(r["wall_s"] for _, _, r in ordered)
        width, left, right, row_h, top = 460, 114, 128, 28, 10
        height = top + len(ordered) * row_h + 10
        plot_w = width - left - right
        svg = []
        for idx, (tool, label, row) in enumerate(ordered):
            y = top + idx * row_h
            bar_w = max(2.0, plot_w * row["wall_s"] / vmax)
            cls = "bar-tspp" if tool == "tspp" else "bar-other"
            rss = format_rss_gib(row)
            svg.append(
                f'<text class="bar-label" x="{left - 8}" y="{y + 16}" text-anchor="end">{escape(label)}</text>'
                f'<rect class="{cls}" x="{left}" y="{y + 4}" width="{bar_w:.1f}" height="16" rx="3"/>'
                f'<text class="bar-val" x="{left + bar_w + 6:.1f}" y="{y + 16}">'
                f'{row["wall_s"]:.2f}s · {rss} GiB</text>'
            )
        panels.append(
            f'<figure class="overview-chart"><figcaption><strong>{escape(project)}</strong> '
            f'<code>{escape(info["config"])}</code> · 16 threads (lower is faster)</figcaption>'
            f'<svg class="chart hbars" viewBox="0 0 {width} {height}" role="img" '
            f'aria-label="{escape(project)} 16-thread type-checking wall time by tool">'
            f'{"".join(svg)}</svg></figure>'
        )
    if not panels:
        return ""
    return f'<div class="bench-pair">{"".join(panels)}</div>'


def log_ticks(low, high):
    """Choose clean logarithmic grid ticks spanning [low, high] (both > 0)."""
    ticks = []
    for steps in ((1, 2, 5), (1, 5), (1,)):
        min_exp = math.floor(math.log10(low)) - 1
        max_exp = math.ceil(math.log10(high)) + 1
        candidates = [round(m * (10.0 ** e), max(0, -e)) for e in range(min_exp, max_exp + 1) for m in steps]
        lo_i = max(i for i, v in enumerate(candidates) if v <= low * (1 + 1e-9))
        hi_i = min(i for i, v in enumerate(candidates) if v >= high * (1 - 1e-9))
        if lo_i == hi_i:
            lo_i = max(0, lo_i - 1)
            hi_i = min(len(candidates) - 1, hi_i + 1)
        ticks = candidates[lo_i : hi_i + 1]
        if len(ticks) <= 6 or steps == (1,):
            return ticks
    return ticks


def format_tick(seconds):
    if seconds >= 1 and seconds == int(seconds):
        return f"{int(seconds)}s"
    if seconds >= 1e-4:
        return f"{seconds:.6f}".rstrip("0").rstrip(".") + "s"
    return f"{seconds:g}s"


def trend(rounds, project, phase):
    series = {1: [], 16: []}
    for run in rounds:
        date = datetime.fromisoformat(run["date"])
        rows = [r for r in run["results"] if (r["project"], r["phase"]) == (project, phase)]
        baseline = {r["threads"]: r.get("errors") for r in rows if r["tool"] == "tsgo"}
        for r in rows:
            if r["tool"] == "tspp":
                series[r["threads"]].append((date, run["tspp_commit"], r, baseline.get(r["threads"])))
    samples = [p for points in series.values() for p in points if measured(p[2])]
    if not samples:
        return ""
    dates = [p[0] for points in series.values() for p in points]
    first, last = min(dates), max(dates)
    span = (last - first).total_seconds()
    walls = [p[2]["wall_s"] for p in samples]
    ticks = log_ticks(min(walls), max(walls))
    log_lo, log_hi = math.log10(ticks[0]), math.log10(ticks[-1])

    def y_of(wall_s):
        return 132 - 108 * (math.log10(wall_s) - log_lo) / (log_hi - log_lo)

    # A dot also represents the first round, before there is a line to draw.
    svg = []
    for tick in ticks:
        y = y_of(tick)
        svg.append(f'<line class="grid" x1="52" x2="404" y1="{y:.2f}" y2="{y:.2f}"/>'
                   f'<text class="tick" x="46" y="{y + 4:.2f}" text-anchor="end">{format_tick(tick)}</text>')
    labels = [(52, "start", first.strftime("%b %d %H:%M"))]
    if span:
        labels.append((404, "end", last.strftime("%b %d %H:%M")))
    for x, anchor, label in labels:
        svg.append(f'<text class="tick" x="{x}" y="153" text-anchor="{anchor}">{label}</text>')
    for threads, points in series.items():
        previous = None
        for date, commit, row, go_errors in points:
            if not measured(row):
                previous = None
                continue
            x = 52 + 352 * (date - first).total_seconds() / span if span else 52
            y = y_of(row["wall_s"])
            status = row["status"]
            if previous and previous[2] == status:
                svg.append(f'<line class="series-{threads}" x1="{previous[0]:.2f}" y1="{previous[1]:.2f}" '
                           f'x2="{x:.2f}" y2="{y:.2f}"/>')
            title = escape(f'{date.isoformat()} · {commit[:8]} · {threads} threads · {row["wall_s"]:.2f}s · {status}')
            if go_errors is not None and row.get("errors") is not None:
                title += f' · {row["errors"]:,} errors ({row["errors"] - go_errors:+,} vs tsgo)'
            svg.append(f'<circle class="series-{threads} {status}" cx="{x:.2f}" cy="{y:.2f}" r="4">'
                       f'<title>{title}</title></circle>')
            previous = (x, y, status)
    name = PHASES[phase]
    return (f'<figure><figcaption>{name}</figcaption><svg class="chart bench-trend" viewBox="0 0 424 164" '
            f'role="img" aria-label="{escape(project)} tspp {name.lower()} wall time in seconds (log scale)">'
            f'{"".join(svg)}</svg></figure>')


def trends_section(rounds):
    if not rounds:
        return ""
    latest = rounds[-1]
    parts = ['<section id="timing-history"><h2>Benchmark timing history</h2>'
             '<p class="lede">tspp wall time across recorded dashboard rounds (log scale). '
             'Outlined marks show early partial checks before checker parity completed.</p>'
             '<div class="legend"><span>1 thread</span><span>16 threads</span></div>']
    for project, info in latest["projects"].items():
        charts = "".join(trend(rounds, project, phase) for phase in PHASES)
        if charts:
            parts.append(f'<h3>{escape(project)} <code>{escape(info["config"])}</code></h3>'
                         f'<div class="bench-pair">{charts}</div>')
    parts.append("</section>")
    return "".join(parts)


def section(rounds):
    if not rounds:
        return ""
    latest = rounds[-1]
    intro = (f'<section id="live-benchmarks"><h2>Latest recorded round</h2><p class="lede">'
             f'{escape(latest["date"][:16].replace("T", " "))} UTC · tspp <code>{escape(latest["tspp_commit"][:8])}</code> '
             f'({escape(latest.get("tspp_build", "the release preset"))}). '
             'Each tool ran once with 1 or 16 CPUs available. The vertical mark is tsgo at the same thread count and phase.</p>')
    parts = [intro]
    for project, info in latest["projects"].items():
        parts.append(f'<h3>{escape(project)} <code>{escape(info["config"])}</code></h3>')
        for phase, name in PHASES.items():
            rows = [r for r in latest["results"] if (r["project"], r["phase"]) == (project, phase)]
            if rows:
                parts.append(f'<h4>{name}</h4>{comparison(rows)}')
        charts = "".join(trend(rounds, project, phase) for phase in PHASES)
        if charts:
            parts.append('<h4>tspp timing history (log scale)</h4><div class="legend"><span>1 thread</span>'
                         f'<span>16 threads</span></div><div class="bench-pair">{charts}</div>')
    parts.append('<details><summary>Exact versions and project commits</summary><dl>')
    for name, version in latest["versions"].items():
        parts.append(f'<dt>{escape(TOOLS.get(name, name))}</dt><dd>{escape(version or "unavailable")}</dd>')
    for name, info in latest["projects"].items():
        parts.append(f'<dt>{escape(name)}</dt><dd><code>{escape(info["commit"] or "unversioned")}</code></dd>')
    parts.append('</dl><p><a href="status.json">Download full measurements (status.json)</a></p></details></section>')
    return "".join(parts)
