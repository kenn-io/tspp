#!/usr/bin/env python3
"""Self-serve reproducible benchmark runner for tspp and other TypeScript 7 checkers.

Builds tspp (release preset by default) and runs rotated rounds across available
compilers (tspp, tsgo, tsrs, tsc-rs, bun) on pinned public projects prepared by
bench/setup.sh or on any user-specified tsconfig.

Examples:
    bench/setup.sh
    python3 bench/run.py --rounds 3
    python3 bench/run.py --tspp-bin build/pgo/tspp --threads 1,16 --rounds 3
    python3 bench/run.py --dir /path/to/repo --config tsconfig.json --tools tspp,tsgo
"""

import argparse
import datetime
import hashlib
import json
import os
import platform
import re
import shutil
import signal
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path

BENCH = Path(__file__).resolve().parent
ROOT = BENCH.parent
MANIFEST = BENCH / "projects.json"

# "tspp-store" is the tspp binary with --store, its shared-store checker.
ALL_TOOLS = ("tspp", "tspp-store", "tsgo", "tsrs", "tsc-rs", "bun")
DIAGNOSTIC_RE = re.compile(rb"^(?:(?P<file>.+)\(\d+,\d+\): )?error TS(?P<code>\d+):")
# Diagnostic codes that report CLI, tsconfig, or program-loading failures before full checking.
PROGRAM_LOAD_ERROR_CODES = frozenset({
    5023,   # Unknown compiler option
    5024,   # Compiler option requires a value
    5025,   # Unknown compiler option (did you mean)
    5058,   # Specified path does not exist
    5083,   # Cannot read file
    6053,   # File not found
    6054,   # Unsupported file extension
    6082,   # Only amd/system modules supported with outFile
    18002,  # 'files' list in config file is empty
    18003,  # No inputs were found in config file
})
BUN_STOPPED_RE = re.compile(rb"^(?:note: Stopped before type checking|Found \d+ errors?, checked 0 files\b)")


def available_cpus():
    if hasattr(os, "sched_getaffinity"):
        return sorted(os.sched_getaffinity(0))
    count = os.cpu_count() or 1
    return list(range(count))


def cpu_model():
    cpuinfo = Path("/proc/cpuinfo")
    if cpuinfo.is_file():
        for line in cpuinfo.read_text(errors="replace").splitlines():
            if line.startswith("model name") and ":" in line:
                return line.split(":", 1)[1].strip()
    if sys.platform == "darwin":
        brand = safe_output(["sysctl", "-n", "machdep.cpu.brand_string"])
        if brand:
            return brand
    return platform.processor() or platform.machine()


def safe_output(cmd, cwd=None):
    try:
        return subprocess.check_output(cmd, cwd=cwd, stderr=subprocess.STDOUT, text=True).strip()
    except (OSError, subprocess.CalledProcessError):
        return None


def resolve_npm_binary(bench_dir, package_glob, rel_exe, fallback_bin):
    """Find a native platform binary under bench/node_modules, falling back to .bin."""
    node_modules = bench_dir / "node_modules"
    matches = sorted(node_modules.glob(package_glob))
    for pkg_dir in matches:
        exe = pkg_dir / rel_exe
        if exe.is_file() and os.access(exe, os.X_OK):
            pkg_json = pkg_dir / "package.json"
            version = None
            if pkg_json.is_file():
                try:
                    version = json.loads(pkg_json.read_text()).get("version")
                except json.JSONDecodeError:
                    pass
            return exe, version
    fallback = node_modules / ".bin" / fallback_bin
    if fallback.is_file() and os.access(fallback, os.X_OK):
        return fallback, None
    return None, None


def detect_tools(bench_dir, tspp_bin, requested):
    """Return {tool_name: (executable_path, version_string)} for available requested tools."""
    found = {}
    for name in requested:
        if name in ("tspp", "tspp-store"):
            if tspp_bin and tspp_bin.is_file() and os.access(tspp_bin, os.X_OK):
                ver = safe_output([str(tspp_bin), "--version"])
                found[name] = (tspp_bin, ver or str(tspp_bin))
        elif name == "tsgo":
            exe, pkg_ver = resolve_npm_binary(bench_dir, "@typescript/typescript-*", "lib/tsc", "tsc")
            if exe:
                cli_ver = safe_output([str(exe), "--version"])
                label = f"{pkg_ver} ({cli_ver})" if pkg_ver and cli_ver else (cli_ver or pkg_ver or str(exe))
                found["tsgo"] = (exe, label)
        elif name == "tsrs":
            exe, pkg_ver = resolve_npm_binary(bench_dir, "@tsrs/*", "tsrs", "tsrs")
            if exe:
                cli_ver = safe_output([str(exe), "--version"])
                label = f"{pkg_ver} ({cli_ver})" if pkg_ver and cli_ver else (cli_ver or pkg_ver or str(exe))
                found["tsrs"] = (exe, label)
        elif name == "tsc-rs":
            exe, pkg_ver = resolve_npm_binary(bench_dir, "@tsc-rs/*", "lib/tsc", "tsc-rs")
            if exe:
                cli_ver = safe_output([str(exe), "--version"])
                label = f"{pkg_ver} ({cli_ver})" if pkg_ver and cli_ver else (cli_ver or pkg_ver or str(exe))
                found["tsc-rs"] = (exe, label)
        elif name == "bun":
            bun = shutil.which("bun")
            if bun:
                ver = safe_output([bun, "--version"])
                found["bun"] = (Path(bun), ver or "bun")
    return found


def build_command(tool, binary, config, phase, threads):
    if tool == "bun":
        return [str(binary), "check", "--no-script", "--all", "--no-pretty",
                "--noCheck=false", f"--threads={threads}", "-p", config]
    mode = "--listFilesOnly" if phase == "listFilesOnly" else "--noEmit"
    cmd = [
        str(binary),
        "-p", config,
        "--pretty", "false",
        "--incremental", "false",
        "--composite", "false",
        "--singleThreaded", "true" if threads == 1 else "false",
        "--checkers", str(threads),
    ]
    if tool == "tspp-store":
        cmd.append("--store")
    if phase == "check":
        cmd.extend(["--noCheck", "false"])
    cmd.append(mode)
    return cmd


def _is_config_file(diag_file, cwd, config_path):
    diag_text = diag_file.decode("utf-8", errors="replace").strip()
    name = Path(diag_text).name
    if config_path is not None:
        try:
            if (Path(cwd) / diag_text).resolve() == config_path:
                return True
        except OSError:
            if name == config_path.name:
                return True
    return name.startswith("tsconfig") and name.endswith(".json")


def measure_once(cmd, cwd, cpus=None, timeout_s=300, config=None):
    """Run one command and return wall, user+sys CPU, peak RSS (KiB), status, and error count."""
    full_cmd = list(cmd)
    if cpus and shutil.which("taskset"):
        full_cmd = ["taskset", "-c", ",".join(map(str, cpus)), *full_cmd]

    config_path = (Path(cwd) / config).resolve() if config else None
    timed_out = False
    start = time.perf_counter()
    proc = subprocess.Popen(
        full_cmd,
        cwd=cwd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        start_new_session=True,
    )

    def kill_group():
        nonlocal timed_out
        timed_out = True
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass

    timer = threading.Timer(timeout_s, kill_group)
    timer.start()
    errors = 0
    source_errors = 0
    config_errors = 0
    program_load_error = False
    incomplete = False
    try:
        assert proc.stdout is not None
        for line in proc.stdout:
            match = DIAGNOSTIC_RE.match(line)
            if match:
                errors += 1
                diag_file = match.group("file")
                diag_code = int(match.group("code"))
                if diag_file is None:
                    program_load_error = True
                elif diag_code in PROGRAM_LOAD_ERROR_CODES:
                    program_load_error = True
                    config_errors += 1
                elif _is_config_file(diag_file, cwd, config_path):
                    config_errors += 1
                else:
                    source_errors += 1
            elif BUN_STOPPED_RE.match(line):
                program_load_error = True
            elif line.rstrip() == b"tspp: checking reached unported code":
                incomplete = True
        proc.stdout.close()
        _, wait_status, rusage = os.wait4(proc.pid, 0)
    except BaseException:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        if proc.stdout is not None and not proc.stdout.closed:
            proc.stdout.close()
        try:
            _, wait_status = os.waitpid(proc.pid, 0)
            proc.returncode = os.waitstatus_to_exitcode(wait_status)
        except ChildProcessError:
            proc.returncode = -signal.SIGKILL
        raise
    finally:
        timer.cancel()

    wall = time.perf_counter() - start
    code = os.waitstatus_to_exitcode(wait_status)
    proc.returncode = code
    # Linux reports ru_maxrss in KiB; macOS reports bytes.
    rss_kib = int(rusage.ru_maxrss // 1024) if sys.platform == "darwin" else int(rusage.ru_maxrss)
    user_s = round(rusage.ru_utime, 3)
    sys_s = round(rusage.ru_stime, 3)

    if timed_out:
        status = "timeout"
    elif code == 5 and incomplete:
        status = "incomplete"
    elif code == 0:
        status = "ok"
    elif code in (1, 2) and source_errors > 0 and not program_load_error:
        status = "ok"
    elif code in (1, 2) and (program_load_error or config_errors > 0):
        status = "config error"
    else:
        status = f"exit {code}"

    return {
        "status": status,
        "exit": code,
        "wall_s": round(wall, 4),
        "user_s": user_s,
        "sys_s": sys_s,
        "cpu_s": round(user_s + sys_s, 3),
        "rss_kib": rss_kib,
        "errors": errors if status in ("ok", "incomplete") else None,
    }


def summarize_samples(samples):
    """Return median and min-max stats across rounds for one (project, phase, tool, threads) cell."""
    attempted = len(samples)
    ok = [s for s in samples if s["status"] == "ok"]
    failed = [s for s in samples if s["status"] != "ok"]
    failure_statuses = sorted({s["status"] for s in failed})
    if not ok:
        status = failure_statuses[0] if len(failure_statuses) == 1 else (", ".join(failure_statuses) or "missing")
        return {
            "status": status,
            "rounds": 0,
            "attempted": attempted,
            "failed": len(failed),
            "failure_statuses": failure_statuses,
            "samples": samples,
        }
    walls = [s["wall_s"] for s in ok]
    cpus = [s["cpu_s"] for s in ok]
    rss_gib = [s["rss_kib"] / (1024 * 1024) for s in ok]
    return {
        "status": "ok" if not failed else "partial",
        "rounds": len(ok),
        "attempted": attempted,
        "failed": len(failed),
        "failure_statuses": failure_statuses,
        "wall_median_s": round(statistics.median(walls), 4),
        "wall_min_s": round(min(walls), 4),
        "wall_max_s": round(max(walls), 4),
        "cpu_median_s": round(statistics.median(cpus), 3),
        "rss_median_gib": round(statistics.median(rss_gib), 2),
        "errors": ok[-1]["errors"],
        "samples": samples,
    }


def format_markdown_table(summary_rows, project_name, phase, thread_counts, tool_order):
    """Render a clean Markdown comparison table for one project and phase."""
    by_key = {(r["tool"], r["threads"]): r for r in summary_rows}
    lines = [
        f"### {project_name} ({phase})",
        "",
        "| Tool | Threads | Rounds | Wall median (s) | Wall range (s) | CPU user+sys (s) | Peak RSS (GiB) | Diagnostics | vs tsgo |",
        "| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for threads in thread_counts:
        tsgo_row = by_key.get(("tsgo", threads))
        tsgo_wall = tsgo_row.get("wall_median_s") if tsgo_row and tsgo_row.get("status") == "ok" else None
        for tool in tool_order:
            row = by_key.get((tool, threads))
            if not row:
                continue
            attempted = row.get("attempted", row.get("rounds", 0))
            ok_rounds = row.get("rounds", 0)
            failures = row.get("failure_statuses") or ([] if row["status"] == "ok" else [row["status"]])
            rounds_cell = f"{ok_rounds}/{attempted}" if not failures else f"{ok_rounds}/{attempted} ({', '.join(failures)})"
            if row["status"] not in ("ok", "partial"):
                lines.append(f"| {tool} | {threads} | {rounds_cell} | - | - | - | - | - | - |")
                continue
            ratio = f"{row['wall_median_s'] / tsgo_wall:.2f}x" if (tsgo_wall and row["status"] == "ok") else "-"
            wall_range = (
                f"{row['wall_min_s']:.2f}-{row['wall_max_s']:.2f}"
                if ok_rounds > 1 else "-"
            )
            errs = "-" if row["errors"] is None else f"{row['errors']:,}"
            lines.append(
                f"| {tool} | {threads} | {rounds_cell} | {row['wall_median_s']:.2f} | {wall_range} | "
                f"{row['cpu_median_s']:.2f} | {row['rss_median_gib']:.2f} | {errs} | {ratio} |"
            )
    return "\n".join(lines)


def load_projects(manifest_path, bench_dir, selected_names, custom_dir, custom_config):
    if custom_dir:
        if not custom_config:
            raise ValueError("--config is required with --dir")
        cwd = Path(custom_dir).resolve()
        if not (cwd / custom_config).is_file():
            raise FileNotFoundError(cwd / custom_config)
        return {cwd.name: {"dir": cwd, "config": custom_config, "commit": safe_output(["git", "rev-parse", "HEAD"], cwd=cwd)}}

    manifest = json.loads(Path(manifest_path).read_text())
    entries = manifest.get("projects", {})
    names = selected_names or list(entries.keys())
    selected = {}
    for name in names:
        if name not in entries:
            raise ValueError(f"unknown project '{name}' (known: {', '.join(entries)})")
        cwd = bench_dir / ".work" / name
        cfg = entries[name]["config"]
        if not (cwd / cfg).is_file():
            raise FileNotFoundError(
                f"{cwd / cfg} not found; run 'bench/setup.sh --projects {name}' first"
            )
        selected[name] = {
            "dir": cwd,
            "config": cfg,
            "commit": safe_output(["git", "rev-parse", "HEAD"], cwd=cwd),
        }
    return selected


def parse_csv(value):
    return [item.strip() for item in value.split(",") if item.strip()]


def default_threads(cpus):
    n = len(cpus)
    if n >= 16:
        return [1, 16]
    if n >= 4:
        return [1, n]
    return [1]


def sha256_file(path):
    h = hashlib.sha256()
    with Path(path).open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def tspp_provenance(root, tspp_bin, built_here, explicit_commit=None):
    """Return executable provenance without falsely attributing supplied binaries to runner HEAD."""
    info = {
        "tspp_bin": str(tspp_bin) if tspp_bin else None,
        "tspp_bin_sha256": sha256_file(tspp_bin) if tspp_bin and Path(tspp_bin).is_file() else None,
    }
    if built_here:
        dirty = bool(safe_output(
            ["git", "status", "--porcelain", "--", "CMakeLists.txt", "CMakePresets.json", "cmake", "assets", "src"],
            cwd=root,
        ))
        info["tspp_commit"] = safe_output(["git", "rev-parse", "HEAD"], cwd=root)
        info["tspp_dirty"] = dirty
    else:
        info["tspp_commit"] = explicit_commit
        info["tspp_dirty"] = None
    return info


def build_tspp_release(root, jobs):
    ts_ref_lib = root / "ts-ref/tsc/internal/bundled/libs/lib.d.ts"
    ts_ref_script = root / "scripts/ts-ref.sh"
    if not ts_ref_lib.is_file():
        print("==> Preparing pinned ts-ref checkout (scripts/ts-ref.sh setup)", file=sys.stderr)
        subprocess.run([str(ts_ref_script), "setup"], cwd=root, check=True)
    else:
        subprocess.run([str(ts_ref_script), "verify"], cwd=root, check=True)
    subprocess.run(["cmake", "--preset", "release"], cwd=root, check=True)
    subprocess.run(["cmake", "--build", "build/release", "--target", "tspp", f"-j{jobs}"], cwd=root, check=True)
    return root / "build/release/src/driver/tspp"


def main(argv=None):
    cpus = available_cpus()
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--projects", help="comma-separated project names from bench/projects.json")
    parser.add_argument("--dir", type=Path, help="benchmark a custom project checkout instead of bench/.work")
    parser.add_argument("--config", help="tsconfig path relative to --dir (for example tsconfig.json)")
    parser.add_argument("--tools", default=",".join(ALL_TOOLS),
                        help="comma-separated tools to compare (default: all available)")
    parser.add_argument("--threads", help="comma-separated thread counts (default: 1,16 when >=16 CPUs exist)")
    parser.add_argument("--rounds", type=int, default=3, help="rotated rounds per configuration (default: 3)")
    parser.add_argument("--phase", choices=("check", "listFilesOnly", "both"), default="check")
    parser.add_argument("--tspp-bin", type=Path, help="path to an existing tspp binary (skips building release)")
    parser.add_argument("--tspp-commit", help="optional source commit label when supplying --tspp-bin or --no-build")
    parser.add_argument("--no-build", action="store_true", help="do not invoke cmake to build tspp")
    parser.add_argument("--pin-cpus", action="store_true",
                        help="pin each run to the first N CPUs via taskset (Linux)")
    parser.add_argument("--allow-oversubscribe", action="store_true",
                        help="allow thread counts greater than available CPUs")
    parser.add_argument("--timeout", type=int, default=300, help="per-run timeout in seconds (default: 300)")
    parser.add_argument("--bench-dir", type=Path, default=BENCH)
    parser.add_argument("--json-out", type=Path, help="write full machine-readable results to this path")
    args = parser.parse_args(argv)

    if args.rounds < 1:
        parser.error("--rounds must be >= 1")

    requested_tools = parse_csv(args.tools)
    unknown_tools = [t for t in requested_tools if t not in ALL_TOOLS]
    if unknown_tools:
        parser.error(f"unknown tools: {', '.join(unknown_tools)} (valid: {', '.join(ALL_TOOLS)})")

    thread_counts = [int(t) for t in parse_csv(args.threads)] if args.threads else default_threads(cpus)
    if any(t < 1 for t in thread_counts):
        parser.error("--threads values must be >= 1")
    if not args.allow_oversubscribe:
        too_high = [t for t in thread_counts if t > len(cpus)]
        if too_high:
            parser.error(f"requested threads {too_high} exceed {len(cpus)} available CPUs "
                         "(pass --threads or --allow-oversubscribe)")

    bench_dir = args.bench_dir.resolve()
    tspp_bin = args.tspp_bin.resolve() if args.tspp_bin else ROOT / "build/release/src/driver/tspp"
    built_tspp_here = False
    needs_tspp = "tspp" in requested_tools or "tspp-store" in requested_tools
    if needs_tspp and not args.tspp_bin and not args.no_build:
        print("==> Building tspp (release preset)", file=sys.stderr)
        tspp_bin = build_tspp_release(ROOT, min(len(cpus), 16))
        built_tspp_here = True

    tools = detect_tools(bench_dir, tspp_bin, requested_tools)
    if not tools:
        parser.error("no requested tools found; run bench/setup.sh or build tspp first")
    missing = [t for t in requested_tools if t not in tools]
    if missing:
        print(f"Skipping unavailable tools: {', '.join(missing)}", file=sys.stderr)

    selected_names = parse_csv(args.projects) if args.projects else None
    try:
        projects = load_projects(MANIFEST, bench_dir, selected_names, args.dir, args.config)
    except (ValueError, FileNotFoundError) as exc:
        parser.error(str(exc))

    phases = ("check", "listFilesOnly") if args.phase == "both" else (args.phase,)
    tool_names = [t for t in requested_tools if t in tools]

    provenance = (
        tspp_provenance(ROOT, tspp_bin, built_tspp_here, explicit_commit=args.tspp_commit)
        if "tspp" in tools or "tspp-store" in tools else {}
    )
    meta = {
        "date": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "platform": platform.platform(),
        "cpu": cpu_model(),
        "available_cpus": len(cpus),
        "pinned_cpus": bool(args.pin_cpus and shutil.which("taskset")),
        "rounds": args.rounds,
        "runner_commit": safe_output(["git", "rev-parse", "HEAD"], cwd=ROOT),
        **provenance,
        "versions": {name: ver for name, (_, ver) in tools.items()},
        "projects": {name: {"config": p["config"], "commit": p["commit"]} for name, p in projects.items()},
    }

    print(f"# tspp benchmark run ({meta['date']})")
    print(f"Host: {meta['cpu']} ({meta['available_cpus']} CPUs), {meta['platform']}")
    print(f"Rounds: {args.rounds} (rotated tool order), CPU pinning: {'on' if meta['pinned_cpus'] else 'off'}")
    for name in tool_names:
        print(f"- {name}: {tools[name][1]}")
    print()

    all_summaries = []
    for proj_name, proj in projects.items():
        for phase in phases:
            phase_tools = [t for t in tool_names if phase == "check" or t in ("tspp", "tsgo")]
            if not phase_tools:
                continue
            samples_by_key = {(t, k): [] for t in phase_tools for k in thread_counts}
            for round_idx in range(args.rounds):
                # Rotate tool order each round to reduce thermal or load drift bias.
                rotated = phase_tools[round_idx % len(phase_tools):] + phase_tools[:round_idx % len(phase_tools)]
                for threads in thread_counts:
                    pin = cpus[:threads] if args.pin_cpus else None
                    for tool in rotated:
                        cmd = build_command(tool, tools[tool][0], proj["config"], phase, threads)
                        sample = measure_once(
                            cmd, proj["dir"], cpus=pin, timeout_s=args.timeout, config=proj["config"]
                        )
                        samples_by_key[(tool, threads)].append(sample)
                        print(
                            f"[{proj_name} {phase} r{round_idx + 1}/{args.rounds}] "
                            f"{tool:10s} t={threads:2d} wall={sample['wall_s']:.2f}s "
                            f"cpu={sample['cpu_s']:.2f}s rss={sample['rss_kib'] / (1024 * 1024):.2f}GiB "
                            f"errs={sample['errors']} ({sample['status']})",
                            file=sys.stderr,
                            flush=True,
                        )
            phase_summaries = []
            for threads in thread_counts:
                for tool in phase_tools:
                    summary = summarize_samples(samples_by_key[(tool, threads)])
                    summary.update(project=proj_name, phase=phase, tool=tool, threads=threads)
                    phase_summaries.append(summary)
            all_summaries.extend(phase_summaries)
            print(format_markdown_table(phase_summaries, proj_name, phase, thread_counts, phase_tools))
            print()

    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        payload = {"metadata": meta, "results": all_summaries}
        args.json_out.write_text(json.dumps(payload, indent=2) + "\n")
        print(f"Wrote JSON results to {args.json_out}", file=sys.stderr)


if __name__ == "__main__":
    main()
