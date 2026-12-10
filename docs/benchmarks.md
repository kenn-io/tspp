# Benchmarks

This page compares tspp against the TypeScript 7 compiler ecosystem: Microsoft's Go compiler (tsgo), two file-by-file
Rust ports (tsrs and tsc-rs), and Bun's redesigned Rust/Zig checker (bun check). It reports both where tspp leads and
where other checkers still beat it, across Linux x86-64 and Apple Silicon, along with the commits, flags, hardware, and
caveats needed to reproduce the numbers yourself.

## Latest comparison

Measured on 2026-12-10 at commit `77d1355` across 3 rotated rounds per cell (median wall time, CPU time, and peak RSS)
using `bench/run.py --rounds 3 --phase both`. Neither measured project was in tspp's PGO training set.

### Linux x86-64 (16 CPUs, PGO + BOLT)

Measured on a 64-core / 128-thread AMD Ryzen Threadripper PRO 5995WX running Linux x86-64, capped to 16 CPUs
(`CPUQuota=1600%`). tspp was built with `scripts/pgo.sh` (Clang 21 `-O3` ThinLTO + PGO + BOLT), trained on the
conformance suite and `microsoft/TypeScript@c63de15a992d` (`src/compiler/tsconfig.json`).

#### VS Code `src` (10,427 files)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** (PGO + BOLT) | 1 | **12.72** | 2.8× | 12.72 | 4.24 |
| tsgo 7.1.0-beta | 1 | 35.02 | 1.0× | 42.24 | 4.54 |
| tsrs 7.1.0-beta.tsrs9 | 1 | 13.44 | 2.6× | 13.49 | 2.00 |
| tsc-rs 0.8.0 | 1 | 19.75 | 1.8× | 19.76 | 4.40 |
| bun check 1.4.5 | 1 | 20.64 | 1.7× | 20.81 | **1.51** |
| **tspp** (PGO + BOLT) | 16 | 1.71 | 3.3× | 16.60 | 5.72 |
| tsgo 7.1.0-beta | 16 | 5.67 | 1.0× | 63.77 | 6.79 |
| tsrs 7.1.0-beta.tsrs9 | 16 | **1.56** | 3.6× | 16.47 | 2.74 |
| tsc-rs 0.8.0 | 16 | 2.51 | 2.3× | 25.65 | 6.07 |
| bun check 1.4.5 | 16 | 1.57 | 3.6× | 23.13 | **1.85** |

Front end only (`--listFilesOnly`, parse + module resolution; tsgo also binds): tspp takes **2.25 s** (1 thread) and
**0.38 s** (16 threads) versus tsgo's **6.21 s** and **1.17 s** (2.8× and 3.1× faster).

#### t3code `apps/server` (2,948 files, generic-heavy)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** (PGO + BOLT) | 1 | **5.62** | 4.0× | 5.61 | 2.06 |
| tsgo 7.1.0-beta | 1 | 22.21 | 1.0× | 25.92 | 2.37 |
| tsrs 7.1.0-beta.tsrs9 | 1 | 5.95 | 3.7× | 5.96 | 1.02 |
| tsc-rs 0.8.0 | 1 | 13.55 | 1.6× | 13.56 | 2.44 |
| bun check 1.4.5 | 1 | 8.68 | 2.6× | 8.72 | **0.81** |
| **tspp** (PGO + BOLT) | 16 | 2.28 | 4.8× | 16.38 | 5.45 |
| tsgo 7.1.0-beta | 16 | 10.96 | 1.0× | 82.10 | 6.94 |
| tsrs 7.1.0-beta.tsrs9 | 16 | 2.23 | 4.9× | 16.90 | 2.75 |
| tsc-rs 0.8.0 | 16 | 3.19 | 3.4× | 26.67 | 5.45 |
| bun check 1.4.5 | 16 | **1.29** | 8.5× | 15.27 | **1.01** |

Front end only (`--listFilesOnly`): tspp takes **0.73 s** (1 thread) and **0.15 s** (16 threads) versus tsgo's
**2.01 s** and **0.40 s** (2.8× and 2.7× faster).

### Apple M4 (10 cores: 4P + 6E, 24 GiB, macOS arm64, Clang PGO)

Measured on Apple M4 (10 cores: 4 performance, 6 efficiency, 24 GiB unified memory, macOS arm64). tspp was built with
Apple Clang 21 (`-O3` ThinLTO + PGO, trained on the same held-out conformance suite and TypeScript compiler project;
BOLT targets ELF binaries and does not run on macOS Mach-O).

#### VS Code `src` (10,427 files)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** (PGO) | 1 | 6.04 | 2.2× | 6.03 | 3.57 |
| tsgo 7.1.0-beta | 1 | 13.04 | 1.0× | 16.20 | 4.84 |
| tsrs 7.1.0-beta.tsrs9 | 1 | **5.48** | 2.4× | 5.71 | 2.02 |
| tsc-rs 0.8.0 | 1 | 8.35 | 1.6× | 8.35 | 4.52 |
| bun check 1.4.5 | 1 | 7.13 | 1.8× | 7.16 | **1.58** |
| **tspp** (PGO) | 10 | 1.59 | 2.7× | 11.95 | 4.43 |
| tsgo 7.1.0-beta | 10 | 4.32 | 1.0× | 34.71 | 6.15 |
| tsrs 7.1.0-beta.tsrs9 | 10 | 1.49 | 2.9× | 11.20 | 2.58 |
| tsc-rs 0.8.0 | 10 | 2.28 | 1.9× | 17.03 | 5.71 |
| bun check 1.4.5 | 10 | **1.44** | 3.0× | 13.32 | **1.86** |

Front end only (`--listFilesOnly`): tspp takes **1.38 s** (1 thread) and **0.37 s** (10 threads) versus tsgo's
**2.43 s** and **0.82 s** (1.8× and 2.2× faster). Without PGO, Apple M4 `release` (`-O3` ThinLTO) runs VS Code in
**7.27 s** (1 thread) and **1.82 s** (10 threads).

#### t3code `apps/server` (2,948 files, generic-heavy)

| Tool | Threads | Wall (s) | Speedup vs tsgo | CPU (s) | Peak RSS (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** (PGO) | 1 | 2.88 | 3.4× | 2.88 | 1.79 |
| tsgo 7.1.0-beta | 1 | 9.89 | 1.0× | 12.16 | 2.56 |
| tsrs 7.1.0-beta.tsrs9 | 1 | **2.57** | 3.8× | 2.58 | 1.03 |
| tsc-rs 0.8.0 | 1 | 6.46 | 1.5× | 6.45 | 2.49 |
| bun check 1.4.5 | 1 | 3.16 | 3.1× | 3.16 | **0.85** |
| **tspp** (PGO) | 10 | 1.69 | 4.2× | 11.46 | 4.33 |
| tsgo 7.1.0-beta | 10 | 7.06 | 1.0× | 41.66 | 5.48 |
| tsrs 7.1.0-beta.tsrs9 | 10 | 1.50 | 4.7× | 8.79 | 2.30 |
| tsc-rs 0.8.0 | 10 | 2.64 | 2.7× | 18.57 | 5.45 |
| bun check 1.4.5 | 10 | **0.84** | 8.4× | 7.57 | **1.02** |

Front end only (`--listFilesOnly`): tspp takes **0.47 s** (1 thread) and **0.14 s** (10 threads) versus tsgo's
**0.81 s** and **0.26 s** (1.7× and 1.9× faster). Without PGO, Apple M4 `release` (`-O3` ThinLTO) runs t3code in
**3.38 s** (1 thread) and **1.91 s** (10 threads).

## Where tspp leads, and where competitors lead

Where tspp leads today:

- Against tsgo: 2.8× to 4.8× faster wall time on Linux x86-64 and 2.2× to 4.2× faster on Apple M4, with lower peak RSS
  than tsgo on every run on both platforms and byte-identical diagnostics at the pinned 7.1.1-rc commit across 1, 4,
  and 16 checkers.
- Single-thread Linux checking: fastest of all five checkers on both VS Code (12.72 s vs tsrs 13.44 s) and t3code
  (5.62 s vs tsrs 5.95 s).
- Against tsc-rs: 1.4× to 2.4× faster across both platforms and both projects (noting that tsc-rs also runs Effect
  language-service rules on t3code).
- Single-thread checking against bun check: faster on both platforms and both projects (1.6× on Linux VS Code, 1.5× on
  Linux t3code, 1.2× on Apple M4 VS Code, 1.1× on Apple M4 t3code).

Where competitors beat tspp today:

- Peak memory (tsrs and bun check win clearly): tspp uses 4.24 to 5.72 GiB on Linux VS Code (3.57 to 4.43 GiB on
  macOS) and 2.06 to 5.45 GiB on Linux t3code (1.79 to 4.33 GiB on macOS), roughly 2× tsrs and 2.5× to 5.4× bun check.
  Three factors cause this: native 64-bit pointers instead of tsrs's 32-bit compressed handles, Linux transparent
  huge-page padding from mimalloc (absent on macOS, which accounts for most of the Linux vs macOS RSS gap), and
  private caches duplicated across independent pool checkers.
- Multi-thread scaling on generic-heavy projects (bun check wins clearly): on t3code, bun check finishes in 1.29 s at
  16 threads on Linux (0.84 s at 10 threads on Apple M4) with ~1.0 GiB RSS versus tspp's 2.28 s (1.69 s on Apple M4).
  Because tspp currently runs independent checkers like tsgo, 16 checkers spend ~3.0× the single-thread CPU rebuilding
  shared Effect types. Closing that gap is the goal of the
  [shared-store parallel checker design](design/parallel-checker.md).
- Apple M4 single-thread and multi-thread VS Code wall time (tsrs and bun check lead): on Apple M4 without BOLT, tsrs
  leads at 1 thread by ~10% on both projects (5.48 s vs 6.04 s on VS Code; 2.57 s vs 2.88 s on t3code), and bun check
  and tsrs edge ahead at 10 threads on VS Code (1.44 s and 1.49 s vs 1.59 s).

## Release build vs PGO + BOLT

tsrs ships a PGO + BOLT binary on Linux (and PGO on macOS), so head-to-head comparisons use tspp's `scripts/pgo.sh`
build on Linux and Clang PGO on macOS. Without PGO and BOLT, Clang's plain `release` preset (`-O3 -g -DNDEBUG
-flto=thin`) is roughly 25% to 35% slower on Linux x86-64 and 15% to 17% slower on Apple M4.

Controlled 5-round rotated medians on Linux x86-64 VS Code `src` (`--noEmit --singleThreaded --checkers 1`, pinned to
1 core, commit `7138ee7`):

| Build | Wall (s) | Parse (s) | Bind (s) | Check (s) | Peak RSS (GB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| tspp, Clang 21 `release` | 15.57 | 2.10 | 0.70 | 12.46 | 4.66 |
| tspp, PGO only | 12.80 | 1.93 | 0.58 | 9.85 | 4.66 |
| tspp, PGO + BOLT (`scripts/pgo.sh`) | 11.60 | 1.87 | 0.59 | 8.85 | 4.67 |
| tsrs 7.1.0-beta.tsrs9 | 12.20 | 1.36 | 0.60 | 10.10 | 2.11 |

On Apple M4 (3-round rotated medians at `77d1355`), Clang PGO cuts single-thread VS Code from 7.27 s to 6.04 s (-17%)
and t3code from 3.38 s to 2.88 s (-15%), and cuts 10-thread times from 1.82 s to 1.59 s (VS Code) and 1.91 s to 1.69 s
(t3code) with identical peak RSS.

Historical optimization studies, allocator comparisons (mimalloc, jemalloc, tbbmalloc, glibc), and synthetic store
measurements are archived in [research/rust-ports-and-cpp.md](research/rust-ports-and-cpp.md).

## Methodology and caveats

Exact versions and commits:

- tspp: commit `77d1355`, porting `microsoft/TypeScript@7528064209` (`7.1.1-rc`).
- tsgo: npm `typescript@7.1.0-beta`.
- tsrs: npm `tsrs@7.1.0-beta.tsrs9` (`microsoft/TypeScript@3e9236361fa9`).
- tsc-rs: npm `tsc-rs@0.8.0` (`Version 7.1.0-dev`).
- bun check: `bun 1.4.5`.
- VS Code: `https://github.com/microsoft/vscode` at `9cf0128b9822dcd8a533f08ef7312956a4390301` (`src/tsconfig.json`).
- t3code: `https://github.com/pingdotgg/t3code` at `9bd1d8009a6b7c50f9dd9458e2bf27d481ff3b43`
  (`apps/server/tsconfig.json`).
- PGO training project: `https://github.com/microsoft/TypeScript` at `c63de15a992d37f0d6cec03ac7631872838602cb`
  (`src/compiler/tsconfig.json`).

Diagnostic counts differ across tools because each pins a different upstream TypeScript version (counts do not vary by
thread count or platform):

| Tool | VS Code `src` | t3code `apps/server` | Upstream version / notes |
| --- | ---: | ---: | --- |
| tspp | 359 | 6 | Matches tsgo built from the pinned 7.1.1-rc commit (`7528064209`) byte for byte at 1, 4, and 16 checkers |
| tsgo | 371 | 6 | npm `typescript@7.1.0-beta` |
| tsrs | 371 | 6 | npm `tsrs@7.1.0-beta.tsrs9` (`microsoft/TypeScript@3e9236361fa9`) |
| tsc-rs | 371 | 60 | npm `tsc-rs@0.8.0`; enables Effect language-service rules on t3code |
| bun check | 359 | 5 | `bun 1.4.5` (TypeScript 7.0 semantics) |

Flags and measurement setup:

- Every tsc-compatible binary runs with `-p <tsconfig> --noEmit --incremental false --composite false --noCheck false
  --pretty false` plus `--singleThreaded true --checkers 1` (for 1 thread) or `--singleThreaded false --checkers N`
  (for N threads). Bun runs with `bun check --no-script --all --no-pretty --noCheck=false --threads=N -p <tsconfig>`.
- Do not compare raw wall times directly across platforms: 10 heterogeneous Apple M4 cores (4 performance, 6 efficiency)
  on macOS arm64 are not comparable to 16 symmetric x86-64 CPUs capped on a 64-core workstation. Compare tools within
  each platform.

## Run the benchmarks yourself

Everything needed to reproduce these benchmarks against public repositories lives in `bench/`. No private repos,
credentials, or custom infrastructure are required.

```sh
# 1. Fetch pinned TypeScript bundled libs and reference sources (once per clone)
scripts/ts-ref.sh setup

# 2. Install reference compilers (tsgo, tsrs, tsc-rs) and clone pinned public projects (vscode, t3code)
bench/setup.sh

# 3. Build tspp (Clang release preset) and run 3 rotated rounds across available tools
python3 bench/run.py --rounds 3

# Optional (Linux x86-64): build a PGO + BOLT binary using a held-out TypeScript checkout
bench/setup.sh --with-train
scripts/pgo.sh bench/.train/typescript/src/compiler/tsconfig.json
python3 bench/run.py --tspp-bin build/pgo/tspp --rounds 3
```

See [bench/README.md](../bench/README.md) for all flags (custom projects, thread counts, CPU pinning, and JSON/Markdown
output).
