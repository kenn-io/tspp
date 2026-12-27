---
type: Reference
title: Benchmarks
description: Benchmark results and methodology for tspp and other TypeScript checkers.
generated: { by: codex/gpt-6.3-astra, at: "2026-12-27T19:29:54Z" }
---

# Benchmarks

We measured five checkers on VS Code and t3code at one and 16 threads. Each value is the median of rotated
runs, 12 on Linux and ten on macOS, placing every checker in every position twice. We divide tsgo’s median wall
time by each tool’s median wall time to calculate speedup. CPU time sums work across threads. Peak RSS measures
resident memory.

## Latest comparison

On Linux, tspp ran at `cfa977e` in both of its modes: the default pool of separate checkers, and `--store`, where
they share results. The macOS tables are from an earlier run, at `66b7215` with the default pool only and with an
older Bun. Bold values mark the lowest wall time and peak RSS at each thread count. Smaller differences can fall
within run-to-run variation.

### Linux x86-64 (AMD EPYC 7763, 16 CPUs, PGO + BOLT)

#### VS Code `src` (10,427 files)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** | 1 | 15.56 | 2.8× | 15.55 | 3.58 |
| **tspp --store** | 1 | 17.59 | 2.5× | 17.58 | 3.98 |
| tsgo 7.1.0-beta | 1 | 43.18 | 1.0× | 52.27 | 4.56 |
| tsrs 7.1.0-beta.tsrs9 | 1 | **15.53** | 2.8× | 15.58 | 2.01 |
| tsc-rs 0.8.0 | 1 | 23.24 | 1.9× | 23.25 | 4.40 |
| bun check 1.5.0 | 1 | 24.77 | 1.7× | 24.86 | **1.00** |
| **tspp** | 16 | **1.73** | 3.9× | 21.58 | 4.76 |
| **tspp --store** | 16 | 1.76 | 3.8× | 21.77 | 4.28 |
| tsgo 7.1.0-beta | 16 | 6.73 | 1.0× | 74.18 | 6.66 |
| tsrs 7.1.0-beta.tsrs9 | 16 | 1.92 | 3.5× | 20.69 | 2.77 |
| tsc-rs 0.8.0 | 16 | 3.14 | 2.1× | 32.12 | 6.07 |
| bun check 1.5.0 | 16 | 1.95 | 3.4× | 28.16 | **1.27** |

#### t3code `apps/server` (3,014 files, generic-heavy)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** | 1 | **7.02** | 4.0× | 7.01 | 1.56 |
| **tspp --store** | 1 | 7.68 | 3.7× | 7.67 | 1.71 |
| tsgo 7.1.0-beta | 1 | 28.09 | 1.0× | 32.80 | 2.42 |
| tsrs 7.1.0-beta.tsrs9 | 1 | 7.39 | 3.8× | 7.40 | 1.02 |
| tsc-rs 0.8.0 | 1 | 16.59 | 1.7× | 16.59 | 2.45 |
| bun check 1.5.0 | 1 | 11.40 | 2.5× | 11.42 | **0.61** |
| **tspp** | 16 | 2.35 | 6.1× | 20.76 | 3.90 |
| **tspp --store** | 16 | **0.93** | 15.5× | 11.33 | 1.98 |
| tsgo 7.1.0-beta | 16 | 14.38 | 1.0× | 111.18 | 7.46 |
| tsrs 7.1.0-beta.tsrs9 | 16 | 2.93 | 4.9× | 23.18 | 2.98 |
| tsc-rs 0.8.0 | 16 | 4.42 | 3.3× | 40.78 | 6.71 |
| bun check 1.5.0 | 16 | 1.42 | 10.1× | 14.57 | **0.80** |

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

- **Against tsgo**, the default pool ran 2.8× to 6.1× as fast on Linux and 2.1× to 4.1× as fast on the M5 Max.
  With `--store`, tspp checked t3code 15.5× as fast at 16 threads.
- **At 16 threads on Linux**, tspp had the lowest times on both projects. The store checked t3code in 0.93 s, against
  1.42 s for bun check, 2.35 s for the default pool and 2.93 s for tsrs. On VS Code the two tspp modes took 1.73 s
  and 1.76 s, tsrs 1.92 s and bun check 1.95 s.
- **At one thread on Linux**, tspp and tsrs were tied on VS Code (15.56 s and 15.53 s), and tspp led on t3code
  (7.02 s and 7.39 s). On the M5 Max, tsrs led by about 10%.
- **On the M5 Max at 16 threads**, tsrs and bun check led on VS Code and bun check led on t3code. The store was not
  measured there.
- **Peak memory** is where tspp is behind. At 16 threads on Linux, bun check used 1.27 GiB on VS Code and 0.80 GiB
  on t3code. The store used 3.4 and 2.5 times as much.

### When to use `--store`

With the default pool, several checkers can build the same generic types. Checking t3code with 16 checkers took 3.0×
the CPU time of one. The [shared store](design/parallel-checker.md) lets them reuse each other’s results, which cut
wall time by 61% and peak memory by 49%. VS Code repeats much less work: the store took 2% longer and used 10% less
memory.

At one thread there is nothing to share. At `cfa977e` the store’s bookkeeping took 13% more time on VS Code and
9% more on t3code. [Later release measurements](research/rust-ports-and-cpp.md#checking-the-store-in-program-order-2026-12-27)
cover the cheaper single-task path and the cost of repeating a check when file order matters. The store remains
experimental.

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

We ran 12 rotated rounds per configuration on Linux on 2026-12-26 UTC at tspp commit `cfa977e`, and ten on macOS on
2026-12-13 UTC at `66b7215`. Both hosts used the same project commits and locked dependencies. Compare tools
within a host. The processors, operating systems, compiler optimizations and Bun versions differ.

- **Linux x86-64** used 16 physical cores of one socket of a two-socket AMD EPYC 7763 machine, set with a CPU
  affinity mask. Other users’ jobs were running on the other socket. Clang 21 built tspp with ThinLTO,
  profile-guided optimization (PGO) and BOLT. Linux results before this run came from an AMD Ryzen Threadripper PRO
  5995WX, which runs one thread faster, so do not compare the times.
- **Apple M5 Max** used macOS arm64 with 18 cores and 128 GiB of unified memory. We requested one and 16
  threads and let macOS schedule them. Apple Clang 21 built tspp with ThinLTO and PGO.
- **Training** used the TypeScript conformance suite and a separate checkout of the TypeScript compiler.
  BOLT used only the compiler project. We held VS Code and t3code out of training.
- **Scope** covers full checks with no emit and separate file listing runs for tspp and tsgo. The file listing
  includes parsing and module resolution. tsgo also binds files.
- **Variation** matters most for the short file listing runs. For example, tspp listed t3code at 16 threads
  in 150–174 ms on Linux and 100–112 ms on the M5 Max. The tables show medians.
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
| bun check | 359 | 6 | Bun 1.5.0 on Linux. Bun 1.4.5, used on macOS, reports 5 on t3code |

For full checks the runner passes `--noEmit --incremental false --composite false --noCheck false --pretty false`
with `--checkers N` and `--singleThreaded` set to true only at one thread. The runner’s `tspp-store` tool adds
`--store`. Bun uses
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

On Linux, choose 16 physical cores for the affinity mask, on one socket. This example uses CPUs 16–31.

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
