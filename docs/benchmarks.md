---
type: Reference
title: Benchmarks
description: Benchmark results and methodology for tspp and other TypeScript checkers.
generated: { by: antigravity/gemini-4-neon-high, at: "2026-12-18T20:44:56Z" }
---

# Benchmarks

We measured five checkers on VS Code and t3code at one and 16 threads. Each value is the median of ten
rotated runs, placing every checker in every position twice. We divide tsgo’s median wall time by each
tool’s median wall time to calculate speedup. CPU time sums work across threads. Peak RSS measures resident
memory.

## Latest comparison

Both hosts ran tspp at `66b7215` with the default checker pool. Bold values mark the lowest wall time and
peak RSS at each thread count. Smaller differences can fall within run-to-run variation.

### Linux x86-64 (16 CPUs, PGO + BOLT)

#### VS Code `src` (10,427 files)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** | 1 | 12.55 | 2.8× | 12.54 | 3.71 |
| tsgo 7.1.0-beta | 1 | 34.92 | 1.0× | 41.68 | 4.57 |
| tsrs 7.1.0-beta.tsrs9 | 1 | **12.38** | 2.8× | 12.43 | 2.01 |
| tsc-rs 0.8.0 | 1 | 19.15 | 1.8× | 19.16 | 4.40 |
| bun check 1.4.5 | 1 | 19.67 | 1.8× | 19.82 | **1.52** |
| **tspp** | 16 | **1.53** | 3.7× | 18.00 | 5.15 |
| tsgo 7.1.0-beta | 16 | 5.70 | 1.0× | 61.51 | 6.64 |
| tsrs 7.1.0-beta.tsrs9 | 16 | 1.60 | 3.6× | 17.04 | 2.76 |
| tsc-rs 0.8.0 | 16 | 2.57 | 2.2× | 26.74 | 6.07 |
| bun check 1.4.5 | 16 | 1.58 | 3.6× | 22.90 | **1.88** |

#### t3code `apps/server` (3,014 files, generic-heavy)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** | 1 | **5.36** | 3.8× | 5.36 | 1.75 |
| tsgo 7.1.0-beta | 1 | 20.19 | 1.0× | 23.43 | 2.40 |
| tsrs 7.1.0-beta.tsrs9 | 1 | 5.38 | 3.8× | 5.38 | 1.02 |
| tsc-rs 0.8.0 | 1 | 12.06 | 1.7× | 12.06 | 2.44 |
| bun check 1.4.5 | 1 | 7.76 | 2.6× | 7.79 | **0.81** |
| **tspp** | 16 | 2.68 | 4.2× | 19.78 | 4.58 |
| tsgo 7.1.0-beta | 16 | 11.21 | 1.0× | 82.00 | 6.93 |
| tsrs 7.1.0-beta.tsrs9 | 16 | 2.38 | 4.7× | 18.05 | 2.76 |
| tsc-rs 0.8.0 | 16 | 3.24 | 3.5× | 28.45 | 5.45 |
| bun check 1.4.5 | 16 | **1.28** | 8.8× | 15.23 | **1.02** |

### Apple M5 Max (18 cores, 128 GiB, Clang PGO)

#### VS Code `src` (10,427 files)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** | 1 | 6.02 | 2.1× | 5.95 | 3.58 |
| tsgo 7.1.0-beta | 1 | 12.47 | 1.0× | 16.17 | 4.59 |
| tsrs 7.1.0-beta.tsrs9 | 1 | **5.41** | 2.3× | 5.65 | 2.02 |
| tsc-rs 0.8.0 | 1 | 8.20 | 1.5× | 8.12 | 4.52 |
| bun check 1.4.5 | 1 | 6.84 | 1.8× | 6.82 | **1.59** |
| **tspp** | 16 | 1.02 | 2.6× | 11.41 | 4.66 |
| tsgo 7.1.0-beta | 16 | 2.67 | 1.0× | 32.95 | 6.73 |
| tsrs 7.1.0-beta.tsrs9 | 16 | **0.88** | 3.0× | 10.01 | 2.78 |
| tsc-rs 0.8.0 | 16 | 1.75 | 1.5× | 14.88 | 6.17 |
| bun check 1.4.5 | 16 | 0.89 | 3.0× | 11.90 | **1.99** |

#### t3code `apps/server` (3,014 files, generic-heavy)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** | 1 | 2.78 | 3.3× | 2.77 | 1.66 |
| tsgo 7.1.0-beta | 1 | 9.08 | 1.0× | 10.65 | 2.55 |
| tsrs 7.1.0-beta.tsrs9 | 1 | **2.46** | 3.7× | 2.46 | 1.03 |
| tsc-rs 0.8.0 | 1 | 5.94 | 1.5× | 5.93 | 2.49 |
| bun check 1.4.5 | 1 | 2.89 | 3.1× | 2.86 | **0.85** |
| **tspp** | 16 | 1.27 | 4.1× | 10.56 | 4.27 |
| tsgo 7.1.0-beta | 16 | 5.27 | 1.0× | 44.29 | 7.31 |
| tsrs 7.1.0-beta.tsrs9 | 16 | 1.09 | 4.9× | 9.20 | 3.00 |
| tsc-rs 0.8.0 | 16 | 1.91 | 2.8× | 17.26 | 6.80 |
| bun check 1.4.5 | 16 | **0.78** | 6.7× | 8.20 | **1.13** |

## Where tspp leads, and where competitors lead

- **Against tsgo**, tspp ran 2.8× to 4.2× as fast on Linux and 2.1× to 4.1× as fast on the M5 Max.
  Median peak RSS was 19% to 42% lower across the eight full checks.
- **At one thread**, tspp and tsrs were effectively tied on Linux (12.55 s vs 12.38 s on VS Code;
  5.36 s vs 5.38 s on t3code, with overlapping ranges). On the M5 Max, tsrs led by about 10%.
- **At 16 threads**, tspp, tsrs, and bun check were within 72 ms on VS Code on Linux (1.53 s, 1.60 s,
  and 1.58 s), while tsrs and bun check edged ahead on the M5 Max. On t3code, bun check led on both
  hosts (1.28 s on Linux, 0.78 s on the M5 Max).
- **Peak memory** fell materially between `0a349d2` and `66b7215` (on t3code at 16 threads, from
  5.69 GiB to 4.58 GiB on Linux and from 5.13 GiB to 4.27 GiB on the M5 Max), but remains behind
  tsrs (2.76–3.00 GiB) and bun check (1.02–1.13 GiB).

Checking t3code with 16 independent checkers took 3.7× the CPU time of one checker on Linux and 3.8× on
the M5 Max. Several checkers can rebuild the same generic types. The experimental
[shared store](design/parallel-checker.md) lets tasks reuse those results, cutting 16-thread t3code wall
time by 47% (to 1.31 s, matching bun check) and peak memory by 45% (to 2.64 GiB) in separate Linux runs.
The remaining challenge is to produce the same diagnostics in any task order.

## Release build vs PGO + BOLT

The main tables use optimized builds on both platforms. An earlier Linux experiment isolated the effect
of each optimization on VS Code. With the same source and core, PGO reduced median wall time from
15.57 s to 12.80 s. Adding BOLT reduced it to 11.60 s.

These are five rotated rounds at commit `7138ee7`, pinned to one core with
`--noEmit --singleThreaded --checkers 1`. The original measurements use decimal GB for memory.

| Build | Wall (s) | Parse (s) | Bind (s) | Check (s) | Peak RSS (GB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| tspp, Clang 21 `release` | 15.57 | 2.10 | 0.70 | 12.46 | 4.66 |
| tspp, PGO only | 12.80 | 1.93 | 0.58 | 9.85 | 4.66 |
| tspp, PGO + BOLT (`scripts/pgo.sh`) | 11.60 | 1.87 | 0.59 | 8.85 | 4.67 |
| tsrs 7.1.0-beta.tsrs9 | 12.20 | 1.36 | 0.60 | 10.10 | 2.11 |

See the [measurements log](research/rust-ports-and-cpp.md) for earlier optimization studies, allocator
comparisons and shared-store experiments.

## Methodology and caveats

We ran ten rotated rounds per configuration at tspp commit `66b7215` on 2026-12-13 UTC on both Linux and
macOS. Both hosts used the default checker pool and the same project commits and locked
dependencies. Compare tools within a host. The processors, operating systems and available compiler
optimizations differ.

- **Linux x86-64** used 16 physical cores on an AMD Ryzen Threadripper PRO 5995WX. The benchmark process
  and its children shared a 1600% CPU quota and CPU affinity mask. Clang 21 built tspp with ThinLTO,
  profile-guided optimization (PGO) and BOLT.
- **Apple M5 Max** used macOS arm64 with 18 cores and 128 GiB of unified memory. We requested one and 16
  threads and let macOS schedule them. Apple Clang 21 built tspp with ThinLTO and PGO.
- **Training** used the TypeScript conformance suite and a separate checkout of the TypeScript compiler.
  BOLT used only the compiler project. We held VS Code and t3code out of training.
- **Scope** covers full checks with no emit and separate file listing runs for tspp and tsgo. The file listing
  includes parsing and module resolution. tsgo also binds files. The shared store is experimental and was
  disabled throughout.
- **Variation** matters most for the short file listing runs. For example, tspp listed t3code at 16 threads
  in 144–162 ms on Linux and 100–112 ms on the M5 Max. The tables show medians.
- **Build warnings** included five object hash collisions during BOLT instrumentation and two during
  layout on Linux. On macOS, Apple Clang discarded profile counts for five functions whose control flow
  differed from the training build. We allowed those backend warnings for this build.
- **Project size** comes from tspp's file listing. A fresh install of t3code's locked dependencies brings
  in 66 more declaration files than the earlier Linux runs (3,014 files vs 2,948). Changes in that series
  can reflect both the checker and its inputs.

### Projects and versions

| Repository | Commit | Configuration |
| --- | --- | --- |
| microsoft/vscode | `9cf0128b9822dcd8a533f08ef7312956a4390301` | `src/tsconfig.json` |
| pingdotgg/t3code | `9bd1d8009a6b7c50f9dd9458e2bf27d481ff3b43` | `apps/server/tsconfig.json` |
| microsoft/TypeScript (training) | `c63de15a992d37f0d6cec03ac7631872838602cb` | `src/compiler/tsconfig.json` |

The tools target different TypeScript revisions and can report different errors. We timed the npm release
of tsgo. In a separate correctness check on Linux, tspp matched tsgo built from the pinned TypeScript
commit `7528064209` byte for byte on both projects at 1, 4 and 16 checkers.

| Tool | VS Code errors | t3code errors | Version and scope |
| --- | ---: | ---: | --- |
| tspp | 359 | 6 | TypeScript 7.1.1-rc at `7528064209` |
| tsgo | 371 | 6 | `typescript@7.1.0-beta` |
| tsrs | 371 | 6 | `tsrs@7.1.0-beta.tsrs9` at `3e9236361fa9` |
| tsc-rs | 371 | 60 | `tsc-rs@0.8.0` also runs Effect rules on t3code |
| bun check | 359 | 5 | Bun 1.4.5 |

For full checks the runner passes `--noEmit --incremental false --composite false --noCheck false --pretty false`
with `--checkers N` and `--singleThreaded` set to true only at one thread. Bun uses
`bun check --no-script --all --no-pretty --noCheck=false --threads=N -p <tsconfig>`.

## Run the benchmarks yourself

Start from a clean checkout with Bun, npm and pnpm available. We used Node.js 26.15.0 and pnpm 11.10.0.
Install the reference sources, other checkers, both test projects and the separate training project.

```sh
scripts/ts-ref.sh setup
bench/setup.sh --with-train
config=bench/.train/typescript/src/compiler/tsconfig.json
commit=$(git rev-parse --short HEAD)
```

On Linux, choose 16 physical cores for the affinity mask. We used CPUs 16–31.

```sh
systemd-run --user --scope -p CPUQuota=1600% env JOBS=16 scripts/pgo.sh "$config"
systemd-run --user --scope -p CPUQuota=1600% taskset -c 16-31 \
  python3 bench/run.py --rounds 3 --phase both --tspp-bin build/pgo/tspp \
    --tspp-commit "$commit" --json-out linux.json
```

On macOS, use Apple Clang and the linker flags below to omit the Linux relocation option. Start with an
empty profile directory. As in `scripts/pgo.sh`, diagnostics during training can produce exit codes 1 or 2.

```sh
set -e
profile="$PWD/build/pgo-profile"
mkdir -p "$profile/raw"
cmake --preset pgo-generate -DCMAKE_CXX_SCAN_FOR_MODULES=OFF
cmake --build build/pgo-generate --target tspp tspp-conformance -j12
LLVM_PROFILE_FILE="$profile/raw/conformance-%m.profraw" \
  build/pgo-generate/tools/conformance/tspp-conformance || test "$?" -le 2
LLVM_PROFILE_FILE="$profile/raw/compiler-%m.profraw" \
  build/pgo-generate/src/driver/tspp -p "$config" --noEmit --singleThreaded \
    --incremental false --composite false || test "$?" -le 2
xcrun llvm-profdata merge -o "$profile/tspp.profdata" "$profile"/raw/*.profraw
flags="-O3 -DNDEBUG -flto=thin -fprofile-use=$profile/tspp.profdata"
flags="$flags -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date"
cmake --preset pgo -DCMAKE_CXX_SCAN_FOR_MODULES=OFF \
  -DCMAKE_CXX_FLAGS_RELEASE="$flags -Wno-error=backend-plugin" \
  -DCMAKE_EXE_LINKER_FLAGS="-flto=thin -fprofile-use=$profile/tspp.profdata"
cmake --build build/pgo --target tspp --clean-first -j12
python3 bench/run.py --rounds 3 --phase both --tspp-bin build/pgo/src/driver/tspp \
  --tspp-commit "$commit" --json-out macos.json
```

For a plain release build, run `python3 bench/run.py --rounds 3 --phase both` after setup.
See [bench/README.md](../bench/README.md) for custom projects, thread counts and output formats.
