"""Static charts and tables for multi-platform tspp benchmark rounds."""

from datetime import datetime
from html import escape
import json
import math
import re
import statistics
from pathlib import Path

PHASES = {"check": "Type checking", "listFilesOnly": "File listing"}
TOOLS = {
    "tspp": "tspp",
    "tspp-store": "tspp --store",
    "tsgo": "tsgo",
    "tsrs": "tsrs",
    "tsc-rs": "tsc-rs",
    "bun": "bun check",
}
PROJECTS = {
    "vscode": ("VS Code src", "10,427 files"),
    "t3code": ("t3code server", "3,014 files, generic-heavy"),
}
PLATFORM_ORDER = ("linux-x86_64", "darwin-arm64")
PLATFORMS = {
    "linux-x86_64": {
        "tab": "Linux x86-64",
        "hash": "linux-x86_64",
        "short": "Linux x86-64 · 16 CPUs",
        "hardware": "Linux x86-64 · 16 CPUs (AMD Ryzen Threadripper PRO 5995WX)",
        "reading": "On t3code, independent checkers rebuild shared generic types. With --store they share them.",
    },
    "darwin-arm64": {
        "tab": "Apple M4",
        "hash": "apple-silicon",
        "short": "Apple M4 · 10 cores (4P + 6E)",
        "hardware": "Apple M4 · 10 cores (4 performance, 6 efficiency) · 24 GiB · macOS arm64",
        "reading": "The macOS build uses Clang PGO. The Linux build also uses BOLT.",
    },
}


def round_platform(run):
    return run.get("platform") or "linux-x86_64"


def cpu_name(cpu):
    """Drop the core count that AMD appends: a run may use only some of the cores."""
    return re.sub(r"\s+\d+-Cores?( Processor)?$", "", cpu.strip())


def platform_meta(platform_id, run=None):
    base = dict(PLATFORMS.get(platform_id, {
        "tab": platform_id,
        "hash": platform_id,
        "short": platform_id,
        "hardware": platform_id,
        "reading": "",
    }))
    if not run:
        return base
    if platform_id == "darwin-arm64":
        cpu = (run.get("cpu") or "").strip()
        cpus = run.get("available_cpus")
        if cpu.startswith("Apple "):
            base["tab"] = cpu
            if cpu != "Apple M4":
                core_str = f"{cpus} cores" if cpus else f"{max(round_threads(run.get('results', [])), default=1)} threads"
                base["short"] = f"{cpu} · {core_str}"
                base["hardware"] = f"{cpu} · {core_str} · macOS arm64"
    elif platform_id == "linux-x86_64" and run.get("cpu"):
        base["hardware"] = f"{base['short']} ({cpu_name(run['cpu'])})"
    return base


def project_heading(project_id, config=None):
    if project_id in PROJECTS:
        name, detail = PROJECTS[project_id]
        return f"{name} · {detail}"
    if config:
        return f"{project_id} ({config})"
    return project_id


def short_build_label(run):
    if run.get("build_label"):
        return run["build_label"]
    raw = (run.get("tspp_build") or "").lower()
    if "bolt" in raw:
        return "PGO + BOLT"
    if "pgo" in raw:
        return "PGO"
    return "Release"


def round_threads(rows):
    return sorted({r["threads"] for r in rows if "threads" in r})


def read_rounds(path):
    rounds = []
    for line in Path(path).read_text().splitlines():
        if not line.strip():
            continue
        rec = json.loads(line)
        rec.setdefault("platform", "linux-x86_64")
        rounds.append(rec)
    return sorted(rounds, key=lambda r: r["date"])


def read_run_json(path, platform_id, build_label):
    """Convert a bench/run.py --json-out payload into a canonical multi-platform round record."""
    raw = json.loads(Path(path).read_text())
    meta = raw["metadata"]
    results = []
    for row in raw["results"]:
        ok_samples = [s for s in row.get("samples", []) if s.get("status") == "ok"]
        user_s = None
        sys_s = None
        rss_kib = None
        if ok_samples:
            # Pick median-consistent values from successful samples.
            user_vals = sorted(s["user_s"] for s in ok_samples if "user_s" in s)
            sys_vals = sorted(s["sys_s"] for s in ok_samples if "sys_s" in s)
            rss_vals = sorted(s["rss_kib"] for s in ok_samples if "rss_kib" in s)
            if user_vals:
                user_s = round(statistics.median(user_vals), 3)
            if sys_vals:
                sys_s = round(statistics.median(sys_vals), 3)
            if rss_vals:
                rss_kib = int(statistics.median(rss_vals))
        elif row.get("rss_median_gib") is not None:
            rss_kib = int(round(row["rss_median_gib"] * 1024 * 1024))
        item = {
            "project": row["project"],
            "phase": row["phase"],
            "tool": row["tool"],
            "threads": row["threads"],
            "status": row["status"],
            "wall_s": row.get("wall_median_s"),
            "wall_min_s": row.get("wall_min_s"),
            "wall_max_s": row.get("wall_max_s"),
            "cpu_s": row.get("cpu_median_s"),
            "user_s": user_s,
            "sys_s": sys_s,
            "rss_kib": rss_kib,
            "errors": row.get("errors"),
        }
        results.append(item)
    record = {
        "date": meta["date"],
        "platform": platform_id,
        "tspp_commit": meta.get("tspp_commit") or "",
        "build_label": build_label,
        "tspp_build": build_label,
        "rounds": meta.get("rounds", 1),
        "versions": meta.get("versions", {}),
        "projects": meta.get("projects", {}),
        "results": results,
    }
    if meta.get("runner_commit"):
        record["runner_commit"] = meta["runner_commit"]
    cpu = (meta.get("cpu") or "").strip()
    if cpu and cpu.lower() not in ("arm", "arm64", "x86_64", "amd64"):
        record["cpu"] = cpu
    if meta.get("available_cpus"):
        record["available_cpus"] = meta["available_cpus"]
    return record


def _runs_compatible(prev, incoming):
    """Two runs for the same (platform, commit) may merge cells only when build and workload match."""
    if short_build_label(prev) != short_build_label(incoming):
        return False
    prev_cpu = (prev.get("cpu") or "").strip()
    inc_cpu = (incoming.get("cpu") or "").strip()
    if prev_cpu and inc_cpu and prev_cpu != inc_cpu:
        return False
    prev_projects = prev.get("projects") or {}
    inc_projects = incoming.get("projects") or {}
    for proj in set(prev_projects) & set(inc_projects):
        a, b = prev_projects[proj] or {}, inc_projects[proj] or {}
        if (a.get("config"), a.get("commit")) != (b.get("config"), b.get("commit")):
            return False
    prev_vers = prev.get("versions") or {}
    inc_vers = incoming.get("versions") or {}
    for tool in (set(prev_vers) & set(inc_vers)) - {"tspp"}:
        if prev_vers[tool] != inc_vers[tool]:
            return False
    return True


def _merge_pair(prev, incoming):
    """Merge two compatible records for the same (platform, commit), keeping the stronger sample per cell."""
    prev_rank = (prev.get("rounds", 1), prev.get("date", ""))
    inc_rank = (incoming.get("rounds", 1), incoming.get("date", ""))
    primary, secondary = (incoming, prev) if inc_rank >= prev_rank else (prev, incoming)
    top_rounds = primary.get("rounds", 1)
    top_date = primary.get("date", "")

    cells = {}
    order = []
    for rec in (prev, incoming):
        rec_rounds = rec.get("rounds", 1)
        rec_date = rec.get("date", "")
        for raw in rec.get("results", []):
            cell_key = (raw["project"], raw["phase"], raw["tool"], raw["threads"])
            cell_rank = (raw.get("status") == "ok", raw.get("rounds", rec_rounds), raw.get("date", rec_date))
            if cell_key not in cells:
                order.append(cell_key)
                cells[cell_key] = (cell_rank, dict(raw))
            elif cell_rank >= cells[cell_key][0]:
                cells[cell_key] = (cell_rank, dict(raw))

    merged_results = []
    for cell_key in order:
        (_, cell_rounds, cell_date), row = cells[cell_key]
        if cell_rounds != top_rounds:
            row["rounds"] = cell_rounds
        else:
            row.pop("rounds", None)
        if cell_date != top_date:
            row["date"] = cell_date
        else:
            row.pop("date", None)
        merged_results.append(row)

    merged = dict(primary)
    merged["projects"] = {**secondary.get("projects", {}), **primary.get("projects", {})}
    merged["versions"] = {**secondary.get("versions", {}), **primary.get("versions", {})}
    merged["results"] = merged_results
    return merged


def merge_rounds(existing, incoming):
    """Merge benchmark rounds across platforms, preserving disjoint cells only for compatible runs."""
    buckets = {}
    for rec in list(existing or []) + list(incoming or []):
        item = dict(rec)
        plat = round_platform(item)
        item["platform"] = plat
        commit = (item.get("tspp_commit") or "")[:7]
        key = (plat, "commit", commit) if commit else (plat, "uncommitted", item.get("date", ""))
        group = buckets.setdefault(key, [])
        for idx, prev in enumerate(group):
            if _runs_compatible(prev, item):
                group[idx] = _merge_pair(prev, item)
                break
        else:
            group.append(item)
    merged = [rec for group in buckets.values() for rec in group]
    return sorted(merged, key=lambda r: (r.get("date", ""), r["platform"]))


def latest_by_platform(rounds):
    """Return ordered list of (platform_id, latest_round) pairs."""
    latest = {}
    for run in sorted(rounds or [], key=lambda r: r.get("date", "")):
        latest[round_platform(run)] = run
    ordered = []
    for plat in PLATFORM_ORDER:
        if plat in latest:
            ordered.append((plat, latest[plat]))
    for plat in sorted(latest):
        if plat not in PLATFORM_ORDER:
            ordered.append((plat, latest[plat]))
    return ordered


def measured(row):
    return bool(row and row.get("status") in ("ok", "incomplete") and (row.get("wall_s") or 0) > 0)


def format_rss_gib(row):
    rss = row.get("rss_kib")
    if not rss:
        return "n/a"
    return f"{rss / (1024 * 1024):.2f}"


def format_cpu_s(row):
    if row.get("cpu_s") is not None:
        return f"{row['cpu_s']:.2f}"
    user = row.get("user_s")
    sys_s = row.get("sys_s")
    if user is None or sys_s is None:
        return "n/a"
    return f"{user + sys_s:.2f}"


def speedup_range(latest_platforms):
    """Return (min_speedup, max_speedup) of tspp over tsgo across every check row on all platforms."""
    ratios = []
    for _, run in latest_platforms:
        indexed = {
            (r["project"], r["threads"], r["tool"]): r
            for r in run.get("results", [])
            if r.get("phase") == "check"
        }
        for (proj, threads, tool), row in indexed.items():
            if tool != "tspp" or not measured(row):
                continue
            go = indexed.get((proj, threads, "tsgo"))
            if measured(go) and go["status"] == "ok":
                ratios.append(go["wall_s"] / row["wall_s"])
    if not ratios:
        return None
    return min(ratios), max(ratios)


def tsgo_summary_tables(latest_platforms):
    """Render side-by-side tspp-vs-tsgo summary tables for every measured platform."""
    if not latest_platforms:
        return ""
    panels = []
    for plat, run in latest_platforms:
        meta = platform_meta(plat, run)
        build = short_build_label(run)
        indexed = {
            (r["project"], r["threads"], r["tool"]): r
            for r in run.get("results", [])
            if r.get("phase") == "check"
        }
        body = []
        for proj in run.get("projects", {}):
            proj_name = PROJECTS[proj][0] if proj in PROJECTS else proj
            proj_rows = [r for r in run.get("results", []) if r["project"] == proj and r["phase"] == "check"]
            for threads in round_threads(proj_rows):
                go = indexed.get((proj, threads, "tsgo"))
                cpp = indexed.get((proj, threads, "tspp"))
                if not (measured(go) and measured(cpp)):
                    continue
                ratio = cpp["wall_s"] / go["wall_s"]
                speedup = go["wall_s"] / cpp["wall_s"]
                scale = max(1.0, ratio)
                go_w = 100.0 / scale
                cpp_w = max(2.0, 100.0 * ratio / scale)
                t_label = "1 thread" if threads == 1 else f"{threads} threads"
                bar_html = (
                    '<div class="pair-bars" aria-hidden="true">'
                    f'<span class="bar bar-other" style="width:{go_w:.1f}%"></span>'
                    f'<span class="bar bar-tspp" style="width:{cpp_w:.1f}%"></span>'
                    '</div>'
                )
                body.append(
                    f'<tr><th scope="row">{escape(proj_name)} · {t_label}</th>'
                    f'<td class="barcol">{bar_html}</td>'
                    f'<td class="num muted">{go["wall_s"]:.2f}</td>'
                    f'<td class="num strong-num">{cpp["wall_s"]:.2f}</td>'
                    f'<td class="num strong-num">{speedup:.1f}×</td></tr>'
                )
        if not body:
            continue
        panels.append(
            '<div class="table-wrap"><table class="open-table summary-table">'
            f'<caption>{escape(meta["short"])} · {escape(build)}</caption>'
            '<thead><tr><th>Workload</th><th class="barcol"><span class="sr-only">Relative time</span></th>'
            '<th class="num">tsgo (s)</th><th class="num">tspp (s)</th><th class="num">Speedup</th></tr></thead>'
            f'<tbody>{"".join(body)}</tbody></table></div>'
        )
    if not panels:
        return ""
    return f'<div class="summary-grid">{"".join(panels)}</div>'


def comparison(rows, include_cpu=False):
    """Render single-line open tables paired by thread count (1 thread and N threads)."""
    indexed = {(r["tool"], r["threads"]): r for r in rows}
    threads_list = round_threads(rows)
    if not threads_list:
        return ""

    panels = []
    for threads in threads_list:
        t_rows = [indexed[(t, threads)] for t in TOOLS if (t, threads) in indexed]
        if not t_rows:
            continue
        baseline = indexed.get(("tsgo", threads))
        measured_rows = [r for r in t_rows if measured(r)]
        max_wall = max((r["wall_s"] for r in measured_rows), default=0.0)
        min_wall = min((r["wall_s"] for r in measured_rows), default=None)
        rss_values = [r["rss_kib"] for r in measured_rows if r.get("rss_kib")]
        min_rss = min(rss_values) if rss_values else None
        show_tick = bool(measured(baseline) and max_wall > baseline["wall_s"] * 1.01)
        tick_pct = (100.0 * baseline["wall_s"] / max_wall) if (show_tick and max_wall > 0) else None

        body = []
        for tool, name in TOOLS.items():
            row = indexed.get((tool, threads))
            if not row:
                continue
            status = row["status"]
            is_tspp = tool in ("tspp", "tspp-store")
            if measured(row) and max_wall > 0:
                width_pct = 100.0 * row["wall_s"] / max_wall
                cls = "bar-tspp" if is_tspp else "bar-other"
                if status != "ok":
                    cls += " bar-incomplete"
                tick_html = (f'<span class="bar-tick" style="left:{tick_pct:.1f}%"></span>'
                             if tick_pct is not None else "")
                bar_html = (f'<div class="bar-track" aria-hidden="true">'
                            f'<span class="bar {cls}" style="width:{width_pct:.1f}%"></span>{tick_html}</div>')
            else:
                bar_html = '<span class="muted">n/a</span>'

            if measured(row):
                wall_str = f'{row["wall_s"]:.2f}'
                if min_wall is not None and abs(row["wall_s"] - min_wall) < 1e-9:
                    wall_str = f'<strong>{wall_str}</strong>'
            else:
                wall_str = "n/a"

            if measured(row) and measured(baseline) and baseline["status"] == "ok":
                sp = baseline["wall_s"] / row["wall_s"]
                speedup_str = "1.0×" if tool == "tsgo" else f"{sp:.1f}×"
            else:
                speedup_str = "n/a"

            rss_str = format_rss_gib(row)
            if rss_str != "n/a" and min_rss is not None and row.get("rss_kib") == min_rss:
                rss_str = f'<strong>{rss_str}</strong>'

            cpu_td = f'<td class="num col-cpu">{format_cpu_s(row)}</td>' if include_cpu else ""
            label = escape(name) if status == "ok" else f'{escape(name)} <span class="muted">({escape(status)})</span>'
            th_cls = ' class="tool-tspp"' if is_tspp else ""
            body.append(
                f'<tr><th scope="row"{th_cls}>{label}</th><td class="barcol">{bar_html}</td>'
                f'<td class="num">{wall_str}</td><td class="num">{speedup_str}</td>'
                f'{cpu_td}<td class="num">{rss_str}</td></tr>'
            )

        cpu_th = '<th class="num col-cpu">CPU (s)</th>' if include_cpu else ""
        t_cap = "1 thread" if threads == 1 else f"{threads} threads"
        panels.append(
            f'<div class="table-wrap"><table class="open-table comp-table"><caption>{t_cap}</caption>'
            '<thead><tr><th>Tool</th><th class="barcol"><span class="sr-only">Relative time</span></th>'
            f'<th class="num">Wall (s)</th><th class="num">vs tsgo</th>{cpu_th}'
            f'<th class="num">Peak RSS (GiB)</th></tr></thead><tbody>{"".join(body)}</tbody></table></div>'
        )
    return f'<div class="bench-pair">{"".join(panels)}</div>'


def frontend_table(rows):
    """Render a compact two-row front-end (--listFilesOnly) table per project."""
    threads_list = round_threads(rows)
    if not threads_list:
        return ""
    indexed = {(r["tool"], r["threads"]): r for r in rows}
    t_low = threads_list[0]
    t_high = threads_list[-1]
    body = []
    for tool in ("tspp", "tsgo"):
        r_low = indexed.get((tool, t_low))
        r_high = indexed.get((tool, t_high))
        if not r_low and not r_high:
            continue
        low_s = f'{r_low["wall_s"]:.2f}' if measured(r_low) else "n/a"
        high_s = f'{r_high["wall_s"]:.2f}' if measured(r_high) else "n/a"
        go_high = indexed.get(("tsgo", t_high))
        if tool == "tsgo":
            sp_s = "1.0×"
        elif measured(r_high) and measured(go_high):
            sp_s = f'{go_high["wall_s"] / r_high["wall_s"]:.1f}×'
        else:
            sp_s = "n/a"
        th_cls = ' class="tool-tspp"' if tool == "tspp" else ""
        body.append(
            f'<tr><th scope="row"{th_cls}>{escape(TOOLS[tool])}</th>'
            f'<td class="num">{low_s}</td><td class="num">{high_s}</td><td class="num">{sp_s}</td></tr>'
        )
    if not body:
        return ""
    low_hdr = "1 thread (s)" if t_low == 1 else f"{t_low} threads (s)"
    high_hdr = f"{t_high} threads (s)"
    return (
        '<div class="table-wrap"><table class="open-table fe-table">'
        '<caption>Front end only (<code>--listFilesOnly</code>)</caption>'
        f'<thead><tr><th>Tool</th><th class="num">{low_hdr}</th>'
        f'<th class="num">{high_hdr}</th><th class="num">vs tsgo</th></tr></thead>'
        f'<tbody>{"".join(body)}</tbody></table></div>'
    )


def platform_switcher(panels, group="plat"):
    """Render CSS-only radio tabs for multi-platform panels, stacking cleanly without CSS or in print."""
    if not panels:
        return ""
    if len(panels) == 1:
        _, _, content = panels[0]
        return content

    inputs = []
    labels = []
    sections = []
    for idx, (plat_id, label, content) in enumerate(panels):
        meta = platform_meta(plat_id)
        radio_id = f"{group}-{plat_id}"
        checked = " checked" if idx == 0 else ""
        inputs.append(
            f'<input class="plat-input" type="radio" name="{escape(group)}" id="{escape(radio_id)}" '
            f'data-hash="{escape(meta["hash"])}"{checked}>'
        )
        labels.append(f'<label for="{escape(radio_id)}">{escape(label)}</label>')
        sections.append(
            f'<div class="plat-panel" data-plat="{escape(plat_id)}" id="{escape(meta["hash"])}">{content}</div>'
        )
    return (
        f'<div class="platforms">{"".join(inputs)}'
        f'<div class="plat-switch" role="tablist">{"".join(labels)}</div>'
        f'{"".join(sections)}</div>'
    )


def overview_all_checkers(latest_platforms):
    """Render Homepage Section 3: all five checkers behind the CSS-only platform switch."""
    panels = []
    for plat, run in latest_platforms:
        meta = platform_meta(plat, run)
        blocks = []
        for proj, info in run.get("projects", {}).items():
            rows = [r for r in run.get("results", []) if r["project"] == proj and r["phase"] == "check"]
            if not rows:
                continue
            heading = project_heading(proj, info.get("config"))
            blocks.append(f'<h3>{escape(heading)}</h3>{comparison(rows, include_cpu=False)}')
        if meta.get("reading"):
            blocks.append(f'<p class="platform-reading">{escape(meta["reading"])}</p>')
        panels.append((plat, meta["tab"], "".join(blocks)))
    return platform_switcher(panels, group="plat")


def benchmarks_results_section(latest_platforms):
    """Render Benchmarks page Results section behind the CSS-only platform switch."""
    if not latest_platforms:
        return ""
    panels = []
    for plat, run in latest_platforms:
        meta = platform_meta(plat, run)
        build = short_build_label(run)
        date_str = run.get("date", "")[:10]
        n_rounds = run.get("rounds", 1)
        runs_note = f"median of {n_rounds} rotated rounds" if n_rounds > 1 else "1 run per cell"
        blocks = [
            f'<p class="lede">{escape(meta["hardware"])} · {escape(build)} · {escape(date_str)} · {runs_note}.</p>'
        ]
        for proj, info in run.get("projects", {}).items():
            heading = project_heading(proj, info.get("config"))
            check_rows = [r for r in run.get("results", []) if r["project"] == proj and r["phase"] == "check"]
            fe_rows = [r for r in run.get("results", []) if r["project"] == proj and r["phase"] == "listFilesOnly"]
            blocks.append(f'<h3>{escape(heading)}</h3>')
            if check_rows:
                blocks.append(comparison(check_rows, include_cpu=True))
            if fe_rows:
                blocks.append(frontend_table(fe_rows))
        if meta.get("reading"):
            blocks.append(f'<p class="platform-reading">{escape(meta["reading"])}</p>')

        versions_dl = []
        for name, version in run.get("versions", {}).items():
            versions_dl.append(f'<dt>{escape(TOOLS.get(name, name))}</dt><dd>{escape(version or "unavailable")}</dd>')
        for proj, info in run.get("projects", {}).items():
            commit = info.get("commit") or "unversioned"
            versions_dl.append(f'<dt>{escape(proj)}</dt><dd><code>{escape(commit)}</code></dd>')
        blocks.append(
            '<details><summary>Exact versions and project commits</summary>'
            f'<dl>{"".join(versions_dl)}</dl>'
            '<p><a href="status.json">Download full measurements (status.json)</a></p></details>'
        )
        panels.append((plat, meta["tab"], "".join(blocks)))
    return (
        '<section id="results"><h2>Results</h2>'
        f'{platform_switcher(panels, group="plat")}'
        '</section>'
    )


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
    series = {}
    for run in rounds:
        date = datetime.fromisoformat(run["date"])
        rows = [r for r in run["results"] if (r["project"], r["phase"]) == (project, phase)]
        for r in rows:
            if r["tool"] == "tspp":
                series.setdefault(r["threads"], []).append((date, run.get("tspp_commit", ""), r, run.get("cpu")))
    if not series:
        return ""
    ordered_threads = sorted(series)
    samples = [p for points in series.values() for p in points if measured(p[2])]
    if not samples:
        return ""
    dates = [p[0] for points in series.values() for p in points]
    first, last = min(dates), max(dates)
    span = (last - first).total_seconds()
    walls = [p[2]["wall_s"] for p in samples]
    ticks = log_ticks(min(walls), max(walls))
    log_lo, log_hi = math.log10(ticks[0]), math.log10(ticks[-1])

    left, right = 68, 420
    def y_of(wall_s):
        return 132 - 108 * (math.log10(wall_s) - log_lo) / (log_hi - log_lo)

    svg = []
    for idx, tick in enumerate(ticks):
        y = y_of(tick)
        cls = "tick" if idx in (0, len(ticks) - 1) or len(ticks) <= 4 else "tick tick-minor"
        svg.append(f'<line class="grid" x1="{left}" x2="{right}" y1="{y:.2f}" y2="{y:.2f}"/>'
                   f'<text class="{cls}" x="{left - 6}" y="{y + 4:.2f}" text-anchor="end">{format_tick(tick)}</text>')
    mid = (left + right) / 2
    if span:
        labels = [
            (left, "start", first.strftime("%b %d %H:%M")),
            (right, "end", last.strftime("%b %d %H:%M")),
        ]
    else:
        labels = [(mid, "middle", first.strftime("%b %d %H:%M"))]
    for x, anchor, label in labels:
        svg.append(f'<text class="tick" x="{x}" y="153" text-anchor="{anchor}">{label}</text>')

    for idx, threads in enumerate(ordered_threads):
        points = series[threads]
        s_cls = "series-low" if idx == 0 else "series-high"
        previous = None
        previous_cpu = None
        for date, commit, row, cpu in points:
            if not measured(row):
                previous = None
                continue
            # Times on different CPUs are not a trend. The first runs did not record theirs.
            if cpu and previous_cpu and cpu != previous_cpu:
                previous = None
            previous_cpu = cpu or previous_cpu
            x = left + (right - left) * (date - first).total_seconds() / span if span else mid
            y = y_of(row["wall_s"])
            status = row["status"]
            if previous and previous[2] == status:
                svg.append(f'<line class="{s_cls}" x1="{previous[0]:.2f}" y1="{previous[1]:.2f}" '
                           f'x2="{x:.2f}" y2="{y:.2f}"/>')
            commit_part = f" · {commit[:8]}" if commit else ""
            cpu_part = f" · {cpu_name(cpu)}" if cpu else ""
            title = escape(f'{date.isoformat()[:16]}{commit_part} · {threads} threads · {row["wall_s"]:.2f} s · {status}{cpu_part}')
            svg.append(f'<circle class="{s_cls} {status}" cx="{x:.2f}" cy="{y:.2f}" r="3">'
                       f'<title>{title}</title></circle>')
            previous = (x, y, status)
    name = PHASES[phase]
    return (f'<figure><figcaption>{name}</figcaption><svg class="chart bench-trend" viewBox="0 0 440 164" '
            f'role="img" aria-label="{escape(project)} tspp {name.lower()} wall time in seconds (log scale)">'
            f'{"".join(svg)}</svg></figure>')


def trends_section(rounds):
    """Render per-platform timing history charts on Status."""
    if not rounds:
        return ""
    by_plat = {}
    for run in sorted(rounds, key=lambda r: r.get("date", "")):
        by_plat.setdefault(round_platform(run), []).append(run)
    ordered_plats = [p for p in PLATFORM_ORDER if p in by_plat] + [p for p in sorted(by_plat) if p not in PLATFORM_ORDER]

    parts = [
        '<section id="timing-history"><h2>Benchmark timing history</h2>'
        '<p class="lede">tspp wall time (log scale). '
        'Outlined marks show early partial checks before checker parity completed. '
        'A line breaks where the runs moved to a different CPU.</p>'
    ]
    for plat in ordered_plats:
        plat_rounds = by_plat[plat]
        latest = plat_rounds[-1]
        meta = platform_meta(plat, latest)
        all_rows = [r for run in plat_rounds for r in run.get("results", []) if r.get("tool") == "tspp"]
        t_list = round_threads(all_rows)
        legend_items = "".join(
            f'<span class="{"leg-low" if i == 0 else "leg-high"}">'
            f'{"1 thread" if t == 1 else f"{t} threads"}</span>'
            for i, t in enumerate(t_list)
        )
        parts.append(f'<h3>{escape(meta["tab"])}</h3><div class="legend">{legend_items}</div>')
        for proj, info in latest.get("projects", {}).items():
            charts = "".join(trend(plat_rounds, proj, phase) for phase in PHASES)
            if charts:
                # Older checkouts can have a different file count from the latest run.
                name = PROJECTS[proj][0] if proj in PROJECTS else project_heading(proj, info.get("config"))
                parts.append(f'<h4>{escape(name)}</h4>'
                             f'<div class="bench-pair">{charts}</div>')
    parts.append("</section>")
    return "".join(parts)
