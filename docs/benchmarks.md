# Benchmarks

We measured five checkers on VS Code and t3code at one and 16 threads. Each value is the median of three
runs, rotating tool order each round. We divide tsgo’s median wall time by each tool’s median wall time
to calculate speedup. CPU time sums work across threads. Peak RSS measures resident memory.

## Latest comparison

Both hosts ran tspp at `0a349d2` with the default checker pool. Bold values mark the lowest wall time and
peak RSS at each thread count. Smaller differences can fall within run-to-run variation.

### Linux x86-64 (16 CPUs, PGO + BOLT)

#### VS Code `src` (10,427 files)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** | 1 | 11.58 | 2.7× | 11.57 | 3.80 |
| tsgo 7.1.0-beta | 1 | 31.20 | 1.0× | 38.05 | 4.58 |
| tsrs 7.1.0-beta.tsrs9 | 1 | **11.09** | 2.8× | 11.13 | 2.01 |
| tsc-rs 0.8.0 | 1 | 16.82 | 1.9× | 16.82 | 4.41 |
| bun check 1.4.5 | 1 | 17.60 | 1.8× | 17.72 | **1.52** |
| **tspp** | 16 | 1.76 | 3.0× | 18.04 | 5.37 |
| tsgo 7.1.0-beta | 16 | 5.27 | 1.0× | 57.99 | 6.71 |
| tsrs 7.1.0-beta.tsrs9 | 16 | 1.55 | 3.4× | 16.55 | 2.76 |
| tsc-rs 0.8.0 | 16 | 2.50 | 2.1× | 25.59 | 6.08 |
| bun check 1.4.5 | 16 | **1.50** | 3.5× | 21.95 | **1.87** |

With `--listFilesOnly`, tspp took 2.01 s at one thread and 0.36 s at 16 threads. tsgo took 5.59 s and 1.10 s.

#### t3code `apps/server` (3,014 files, generic-heavy)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** | 1 | 5.57 | 3.6× | 5.57 | 1.94 |
| tsgo 7.1.0-beta | 1 | 20.07 | 1.0× | 23.56 | 2.40 |
| tsrs 7.1.0-beta.tsrs9 | 1 | **5.40** | 3.7× | 5.41 | 1.02 |
| tsc-rs 0.8.0 | 1 | 12.09 | 1.7× | 12.09 | 2.45 |
| bun check 1.4.5 | 1 | 7.95 | 2.5× | 7.98 | **0.81** |
| **tspp** | 16 | 2.29 | 4.8× | 19.25 | 5.69 |
| tsgo 7.1.0-beta | 16 | 11.07 | 1.0× | 86.34 | 7.26 |
| tsrs 7.1.0-beta.tsrs9 | 16 | 2.30 | 4.8× | 18.15 | 2.98 |
| tsc-rs 0.8.0 | 16 | 3.43 | 3.2× | 32.07 | 6.71 |
| bun check 1.4.5 | 16 | **1.22** | 9.1× | 14.74 | **1.03** |

With `--listFilesOnly`, tspp took 0.69 s at one thread and 0.15 s at 16 threads. tsgo took 1.92 s and 0.37 s.

### Apple M5 Max (18 cores, 128 GiB, Clang PGO)

#### VS Code `src` (10,427 files)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** | 1 | 6.04 | 2.0× | 6.04 | 3.66 |
| tsgo 7.1.0-beta | 1 | 12.39 | 1.0× | 16.17 | 4.60 |
| tsrs 7.1.0-beta.tsrs9 | 1 | **5.14** | 2.4× | 5.40 | 2.02 |
| tsc-rs 0.8.0 | 1 | 8.04 | 1.5× | 7.99 | 4.52 |
| bun check 1.4.5 | 1 | 6.66 | 1.9× | 6.68 | **1.59** |
| **tspp** | 16 | 1.12 | 2.2× | 11.41 | 4.85 |
| tsgo 7.1.0-beta | 16 | 2.43 | 1.0× | 30.73 | 6.75 |
| tsrs 7.1.0-beta.tsrs9 | 16 | **0.82** | 3.0× | 9.47 | 2.77 |
| tsc-rs 0.8.0 | 16 | 1.56 | 1.6× | 13.48 | 6.17 |
| bun check 1.4.5 | 16 | 0.85 | 2.9× | 11.44 | **1.99** |

With `--listFilesOnly`, tspp took 1.33 s at one thread and 0.31 s at 16 threads. tsgo took 2.30 s and 0.55 s.

#### t3code `apps/server` (3,014 files, generic-heavy)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** | 1 | 2.88 | 3.2× | 2.87 | 1.83 |
| tsgo 7.1.0-beta | 1 | 9.09 | 1.0× | 10.64 | 2.55 |
| tsrs 7.1.0-beta.tsrs9 | 1 | **2.51** | 3.6× | 2.52 | 1.03 |
| tsc-rs 0.8.0 | 1 | 5.98 | 1.5× | 5.94 | 2.49 |
| bun check 1.4.5 | 1 | 3.01 | 3.0× | 3.00 | **0.85** |
| **tspp** | 16 | 1.40 | 4.0× | 11.60 | 5.13 |
| tsgo 7.1.0-beta | 16 | 5.57 | 1.0× | 46.67 | 7.31 |
| tsrs 7.1.0-beta.tsrs9 | 16 | 1.18 | 4.7× | 9.93 | 3.00 |
| tsc-rs 0.8.0 | 16 | 2.07 | 2.7× | 18.57 | 6.80 |
| bun check 1.4.5 | 16 | **0.81** | 6.9× | 8.61 | **1.13** |

With `--listFilesOnly`, tspp took 0.44 s at one thread and 0.11 s at 16 threads. tsgo took 0.76 s and 0.18 s.

## Where tspp leads, and where competitors lead

- **Against tsgo**, tspp ran 2.7× to 4.8× as fast on Linux and 2.0× to 4.0× as fast on the M5 Max.
  Median peak RSS was 17% to 30% lower across the eight full checks.
- **At one thread**, tsrs had the lowest median wall time on both projects and both hosts. tspp came
  second in all four comparisons. On Linux the VS Code ranges overlap, with tsrs at 10.97–11.63 s
  and tspp at 11.36–11.71 s.
- **At 16 threads**, bun check led on t3code on both hosts. On VS Code, bun check led on Linux and
  tsrs led on the M5 Max. On Linux t3code, tspp and tsrs were effectively tied at 2.29 s and 2.30 s,
  with overlapping ranges. Bun took 1.22 s.
- **Peak memory** remains a gap. On t3code at 16 threads, tspp used 5.69 GiB on Linux and 5.13 GiB
  on the M5 Max. tsrs used about 3 GiB and bun check used just over 1 GiB on each host.

Checking t3code with 16 independent checkers took 3.5× the CPU time of one checker on Linux and 4.0× on
the M5 Max. Several checkers can rebuild the same generic types. The experimental
[shared store](design/parallel-checker.md) lets tasks reuse those results. The remaining challenge is to
produce the same diagnostics in any task order.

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

We ran `bench/run.py --rounds 3 --phase both` at tspp commit `0a349d2` on 2026-12-12 UTC (Linux) and
2026-12-13 UTC (macOS). Both hosts used the default checker pool and the same project commits and locked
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
