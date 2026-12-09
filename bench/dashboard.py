"""Record a round of project benchmarks. Run via bench/dashboard.sh on Linux."""

import argparse
import datetime
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

BENCH = Path(__file__).resolve().parent
TOOLS = {
    "tsgo": ("@typescript/typescript-linux-x64", "lib/tsc"),
    "tsrs": ("@tsrs/linux-x64-gnu", "tsrs"),
    "tsc-rs": ("@tsc-rs/linux-x64", "lib/tsc"),
}
DIAGNOSTIC = re.compile(rb"^(?:.*\(\d+,\d+\): )?error TS\d+:")


def output(*args, cwd=None):
    return subprocess.check_output(args, cwd=cwd, text=True).strip()


def projects(work):
    configs = {"vscode": "src/tsconfig.json", "t3code": "apps/server/tsconfig.json"}
    for checkout in sorted(work.iterdir()):
        if checkout.name not in configs and (checkout / "tsconfig.json").is_file():
            configs[checkout.name] = "tsconfig.json"
    for name, config in configs.items():
        if not (work / name / config).is_file():
            raise FileNotFoundError(work / name / config)
    return configs


def measured_training(work, configs, train):
    """The training configurations that lie inside a measured checkout, wherever symlinks lead."""
    measured = [(work / name).resolve() for name in configs]
    return [config for config in train if any(config.resolve().is_relative_to(m) for m in measured)]


def measure(command, cwd, cpus, scratch):
    stats = scratch / "time"
    log = scratch / "output"
    # timeout covers subprocesses too. GNU time reports their CPU time and peak RSS.
    command = ["/usr/bin/time", "-q", "-f", "%U %S %M", "-o", stats, "timeout",
               "--kill-after=10s", "5m", "taskset", "-c", ",".join(map(str, cpus)), *command]
    start = time.perf_counter()
    with log.open("wb") as stream:
        code = subprocess.run(command, cwd=cwd, stdout=stream, stderr=subprocess.STDOUT).returncode
    wall = time.perf_counter() - start
    user, system, rss = stats.read_text().split()
    errors = 0
    incomplete = False
    with log.open("rb") as stream:
        for line in stream:
            errors += bool(DIAGNOSTIC.match(line))
            if line.rstrip() == b"tspp: checking reached unported code":
                incomplete = True
    status = "ok"
    if code == 5 and incomplete:
        status = "incomplete"
    elif code == 124:
        status = "timeout"
    elif code != 0 and not (code in (1, 2) and errors):
        status = f"exit {code}"
    return dict(status=status, exit=code, wall_s=round(wall, 4), user_s=float(user), sys_s=float(system),
                rss_kib=int(rss), errors=errors if status in ("ok", "incomplete") else None)


def main():
    data_home = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bench-dir", type=Path, default=BENCH, help="contains .work checkouts and node_modules")
    parser.add_argument("--tspp-root", type=Path, default=BENCH.parent, help="checkout to build with the release preset")
    parser.add_argument("--pgo-train", type=Path, action="append", default=[], metavar="TSCONFIG",
                        help="build tspp with scripts/pgo.sh, trained on the conformance suite and this project "
                             "(repeatable), instead of the release preset")
    parser.add_argument("--history", type=Path, default=data_home / "tspp-bench/history.jsonl")
    args = parser.parse_args()
    bench = args.bench_dir.resolve()
    root = args.tspp_root.resolve()
    cpus = sorted(os.sched_getaffinity(0))
    if len(cpus) < 16:
        parser.error("the 16-thread benchmark needs 16 available CPUs")
    configs = projects(bench / ".work")
    for config in measured_training(bench / ".work", configs, args.pgo_train):
        parser.error(f"{config}: a measured project must not train the build")
    if output("git", "status", "--porcelain", "--", "CMakeLists.txt", "CMakePresets.json", "cmake", "assets", "src",
              cwd=root):
        parser.error("commit the tspp build inputs so its commit identifies the measured code")
    subprocess.run([root / "scripts/ts-ref.sh", "verify"], cwd=root, check=True)
    commit = output("git", "rev-parse", "HEAD", cwd=root)
    if args.pgo_train:
        # tsrs ships a PGO and BOLT build; this gives tspp the same kind of binary.
        train = [str(config.resolve()) for config in args.pgo_train]
        subprocess.run([root / "scripts/pgo.sh", *train], cwd=root, check=True, env={**os.environ, "JOBS": "16"})
        binaries = {"tspp": root / "build/pgo/tspp"}
        build = "PGO and BOLT, trained on the conformance suite and " + ", ".join(
            str(config.resolve().relative_to(bench)) if config.resolve().is_relative_to(bench) else str(config)
            for config in args.pgo_train)
    else:
        subprocess.run(["cmake", "--preset", "release"], cwd=root, check=True)
        subprocess.run(["cmake", "--build", "build/release", "--target", "tspp", "-j16"], cwd=root, check=True)
        binaries = {"tspp": root / "build/release/src/driver/tspp"}
        build = "the release preset"
    versions = {"tspp": f'{output(binaries["tspp"], "--version")}, built with {build}'}
    for name, (package, exe) in TOOLS.items():
        directory = bench / "node_modules" / package
        binaries[name] = directory / exe
        version = json.loads((directory / "package.json").read_text())["version"]
        versions[name] = f"{version} ({output(binaries[name], '--version')})"
    binaries["bun"] = shutil.which("bun")
    versions["bun"] = output(binaries["bun"], "--version") if binaries["bun"] else None

    results = []
    revisions = {}
    date = datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds")
    with tempfile.TemporaryDirectory() as tmp:
        scratch = Path(tmp)
        # Older revisions accepted a project but stopped before checking. Exercise a known semantic error.
        (scratch / "input.ts").write_text('let x: number = "text";\n')
        (scratch / "tsconfig.json").write_text('{"compilerOptions":{"skipLibCheck":true},"files":["input.ts"]}')
        probe = subprocess.run([binaries["tspp"], "-p", ".", "--noEmit", "--pretty", "false"],
                               cwd=scratch, capture_output=True)
        supports_check = b"error TS2322:" in probe.stdout
        for project, config in configs.items():
            cwd = bench / ".work" / project
            revision = output("git", "rev-parse", "HEAD", cwd=cwd) if (cwd / ".git").exists() else None
            revisions[project] = {"config": config, "commit": revision}
            for phase, names in [("check", binaries), ("listFilesOnly", ("tsgo", "tspp"))]:
                for name in names:
                    for threads in (1, 16):
                        row = dict(project=project, phase=phase, tool=name, threads=threads)
                        if not binaries[name]:
                            row.update(status="unavailable")
                        elif name == "tspp" and phase == "check" and not supports_check:
                            row.update(status="no semantic check" if probe.returncode == 5 else "probe failed")
                        else:
                            if name == "bun":
                                cmd = [binaries[name], "check", "--no-script", "--all", "--no-pretty",
                                       f"--threads={threads}", "-p", config]
                            else:
                                mode = "--listFilesOnly" if phase == "listFilesOnly" else "--noEmit"
                                cmd = [binaries[name], "-p", config, "--pretty", "false", "--incremental", "false",
                                       "--singleThreaded", str(threads == 1).lower(), "--checkers", str(threads), mode]
                            row.update(measure(cmd, cwd, cpus[:threads], scratch))
                        results.append(row)
                        print(project, phase, name, threads, row["status"], row.get("wall_s"), row.get("errors"))

    record = dict(date=date, tspp_commit=commit, tspp_build=build, versions=versions, projects=revisions, results=results)
    args.history.parent.mkdir(parents=True, exist_ok=True)
    with args.history.open("a") as history:
        history.write(json.dumps(record, separators=(",", ":")) + "\n")
        history.flush()
        os.fsync(history.fileno())
    print(f"Appended {len(results)} results to {args.history}")


if __name__ == "__main__":
    main()
