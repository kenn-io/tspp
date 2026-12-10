# Benchmarks

This page compares tspp against the TypeScript 7 compiler ecosystem: Microsoft's Go compiler (`tsgo`), two file-by-file
Rust ports (`tsrs` and `tsc-rs`), and Bun's redesigned Rust/Zig checker (`bun check`). It reports both where tspp leads
and where other checkers still beat it, along with the exact commits, flags, hardware, and caveats needed to reproduce
the numbers yourself.

## Latest comparison (PGO + BOLT)

Measured on 2026-12-09 from a single dashboard round (`b5b4821a`) on a 64-core / 128-thread AMD Ryzen Threadripper PRO
5995WX running Linux x86-64, capped to 16 CPUs (`CPUQuota=1600%`, pinned via `taskset`). tspp was built with
`scripts/pgo.sh` (Clang 21 `-O3` ThinLTO + PGO + BOLT), trained on the conformance suite and
`microsoft/TypeScript@c63de15a992d` (`src/compiler/tsconfig.json`). Neither measured project was in the training set.

### VS Code `src` (10,427 files)

| Tool | Threads | Wall (s) | CPU user+sys (s) | Peak RSS (GiB) | Diagnostics |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** (PGO + BOLT) | 1 | 13.10 | 13.08 | 4.28 | 359 |
| `tsgo` 7.1.0-beta | 1 | 39.83 | 39.81 | 4.76 | 371 |
| `tsrs` 7.1.0-beta.tsrs9 | 1 | **11.18** | 11.17 | 2.01 | 371 |
| `tsc-rs` 0.8.0 | 1 | 17.09 | 17.06 | 4.40 | 371 |
| `bun check` 1.4.5 | 1 | 17.55 | 17.53 | **1.53** | 359 |
| **tspp** (PGO + BOLT) | 16 | 1.71 | 18.05 | 6.00 | 359 |
| `tsgo` 7.1.0-beta | 16 | 5.69 | 58.69 | 6.60 | 371 |
| `tsrs` 7.1.0-beta.tsrs9 | 16 | 1.80 | 16.54 | 2.75 | 371 |
| `tsc-rs` 0.8.0 | 16 | 2.71 | 26.17 | 6.07 | 371 |
| `bun check` 1.4.5 | 16 | **1.55** | 22.30 | **1.88** | 359 |

Front end only (`--listFilesOnly`, parse + module resolution; `tsgo` also binds): tspp takes **2.02 s** (1 thread) and
**0.36 s** (16 threads) versus `tsgo`'s **7.34 s** and **1.28 s** (3.5x faster at 16 threads).

### t3code `apps/server` (2,948 files, Effect-heavy)

| Tool | Threads | Wall (s) | CPU user+sys (s) | Peak RSS (GiB) | Diagnostics |
| --- | ---: | ---: | ---: | ---: | ---: |
| **tspp** (PGO + BOLT) | 1 | **5.12** | 5.11 | 2.08 | 6 |
| `tsgo` 7.1.0-beta | 1 | 24.20 | 24.17 | 2.51 | 6 |
| `tsrs` 7.1.0-beta.tsrs9 | 1 | 5.30 | 5.28 | 1.02 | 6 |
| `tsc-rs` 0.8.0 (with Effect rules) | 1 | 12.66 | 12.65 | 2.44 | 60 |
| `bun check` 1.4.5 | 1 | 8.97 | 8.96 | **0.81** | 5 |
| **tspp** (PGO + BOLT) | 16 | 2.17 | 16.38 | 5.53 | 6 |
| `tsgo` 7.1.0-beta | 16 | 10.89 | 76.01 | 6.89 | 6 |
| `tsrs` 7.1.0-beta.tsrs9 | 16 | 2.32 | 17.36 | 2.76 | 6 |
| `tsc-rs` 0.8.0 (with Effect rules) | 16 | 3.45 | 28.90 | 5.46 | 60 |
| `bun check` 1.4.5 | 16 | **1.53** | 17.79 | **1.01** | 5 |

Front end only (`--listFilesOnly`): tspp takes **0.75 s** (1 thread) and **0.16 s** (16 threads) versus `tsgo`'s
**2.57 s** and **0.41 s**.

## Where tspp leads, and where competitors lead

**Where tspp leads today:**

- **Against `tsgo`:** 3.0x to 5.0x faster wall time across both projects at 1 and 16 threads, with byte-identical
  diagnostics against `tsgo` at the pinned 7.1.1-rc commit across single-threaded, 4-checker, and 16-checker modes.
- **Against `tsc-rs`:** 1.5x to 2.5x faster across both projects (noting that `tsc-rs` also runs Effect language-service
  rules on t3code).
- **Single-thread checking against `bun check`:** 1.34x faster on VS Code and 1.75x faster on t3code.
- **16-thread VS Code and 1/16-thread t3code against `tsrs`:** slightly ahead on wall time once PGO + BOLT is enabled
  (1.71 s vs 1.80 s on VS Code at 16 threads; 5.12 s vs 5.30 s and 2.17 s vs 2.32 s on t3code).

**Where competitors beat tspp today:**

- **Peak memory (`tsrs` and `bun check` win clearly).** tspp uses 4.28 to 6.00 GiB on VS Code and 2.08 to 5.53 GiB on
  t3code, roughly 2x `tsrs` and 3x to 5.5x `bun check`. Three factors cause this: native 64-bit pointers instead of
  `tsrs`'s 32-bit compressed handles, ~1.2 to 1.5 GiB of transparent huge-page padding from mimalloc (which trades RAM
  for ~17% faster wall time), and private caches duplicated across 16 independent pool checkers.
- **16-thread scaling on duplication-heavy projects (`bun check` wins clearly).** On t3code at 16 threads, `bun check`
  finishes in 1.53 s at 1.01 GiB peak RSS versus tspp's 2.17 s at 5.53 GiB. Because tspp currently uses `tsgo`'s
  `CheckerPool`, 16 checkers spend 3.2x the single-thread CPU rebuilding shared Effect types. Closing that gap is the
  goal of the [shared-store parallel checker design](design/parallel-checker.md).
- **Single-threaded VS Code wall time (`tsrs` wins).** On 1 thread, `tsrs` finishes VS Code in 11.18 s versus tspp's
  13.10 s (and in controlled 3-round medians before the inline bind optimization, 10.87 s vs 10.15 s on one build and
  12.08 s vs 15.87 s without PGO + BOLT). Cachegrind shows tspp makes ~25% more data references and ~62% more
  last-level cache misses than `tsrs` because of its larger memory footprint, and `tsrs` also creates ~12% fewer types
  on VS Code.

## Release build vs PGO + BOLT

`tsrs` ships a PGO + BOLT binary on Linux, so head-to-head comparisons use tspp's `scripts/pgo.sh` build. Without PGO
and BOLT, Clang's plain `release` preset (`-O3 -g -DNDEBUG -flto=thin`) is roughly 25% to 35% slower in the checker.

Controlled 5-round rotated medians on VS Code `src` (`--noEmit --singleThreaded --checkers 1`, pinned to 1 core, commit
`7138ee7`):

| Build | Wall (s) | Parse (s) | Bind (s) | Check (s) | Peak RSS (GB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| tspp, Clang 21 `release` | 15.57 | 2.10 | 0.70 | 12.46 | 4.66 |
| tspp, PGO only | 12.80 | 1.93 | 0.58 | 9.85 | 4.66 |
| tspp, PGO + BOLT (`scripts/pgo.sh`) | 11.60 | 1.87 | 0.59 | 8.85 | 4.67 |
| `tsrs` 7.1.0-beta.tsrs9 | 12.20 | 1.36 | 0.60 | 10.10 | 2.11 |

Historical optimization studies, allocator comparisons (`mimalloc`, `jemalloc`, `tbbmalloc`, `glibc`), and synthetic
store measurements are archived in [research/rust-ports-and-cpp.md](research/rust-ports-and-cpp.md).

## Methodology and caveats

- **Exact versions and commits.**
  - `tspp`: commit `b5b4821a`, porting `microsoft/TypeScript@7528064209` (`7.1.1-rc`).
  - `tsgo`: npm `typescript@7.1.0-beta` (`@typescript/typescript-linux-x64`).
  - `tsrs`: npm `tsrs@7.1.0-beta.tsrs9` (`microsoft/TypeScript@3e9236361fa9`).
  - `tsc-rs`: npm `tsc-rs@0.8.0` (`Version 7.1.0-dev`).
  - `bun check`: `bun 1.4.5`.
  - VS Code: `https://github.com/microsoft/vscode` at `9cf0128b9822dcd8a533f08ef7312956a4390301` (`src/tsconfig.json`).
  - t3code: `https://github.com/pingdotgg/t3code` at `9bd1d8009a6b7c50f9dd9458e2bf27d481ff3b43`
    (`apps/server/tsconfig.json`).
  - PGO training project: `https://github.com/microsoft/TypeScript` at `c63de15a992d37f0d6cec03ac7631872838602cb`
    (`src/compiler/tsconfig.json`).
- **Diagnostic count differences.** Different tools pin different TypeScript versions, so error counts differ for
  upstream reasons:
  - `tspp` matches `tsgo` built from the pinned 7.1.1-rc commit (`7528064209`) byte-for-byte on both VS Code and
    t3code at `--singleThreaded`, `--checkers 4`, and `--checkers 16` (verified by `tools/oracle/run-check.sh`). In the
    dashboard round above, `tspp` reports 359 errors on VS Code and 6 on t3code, while npm `tsgo` 7.1.0-beta and `tsrs`
    7.1.0-beta.tsrs9 report 371 on VS Code and 6 on t3code.
  - `tsc-rs` enables Effect language-service diagnostics on t3code (60 errors instead of 6), so it does extra work
    there.
  - `bun 1.4.5` implements TypeScript 7.0 semantics (359 errors on VS Code, 5 on t3code).
- **Single-round vs multi-round noise.** The latest table above comes from one automated `bench/dashboard.sh` round on
  a shared workstation; treat differences under ~10% in single-round runs as noise. Use `bench/run.py --rounds 3` (or
  5) on an idle machine for controlled head-to-head comparisons.
- **Flags.** Every `tsc`-compatible binary runs with `-p <tsconfig> --noEmit --incremental false --pretty false` plus
  `--singleThreaded true --checkers 1` (for 1 thread) or `--singleThreaded false --checkers N` (for N threads). Bun
  runs with `bun check --no-script --all --no-pretty --threads=N -p <tsconfig>`.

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

# Optional: build a PGO + BOLT binary using a held-out TypeScript checkout (requires llvm-21 and bolt-21)
bench/setup.sh --with-train
scripts/pgo.sh bench/.train/typescript/src/compiler/tsconfig.json
python3 bench/run.py --tspp-bin build/pgo/tspp --rounds 3
```

See [bench/README.md](../bench/README.md) for all flags (custom projects, thread counts, CPU pinning, and JSON/Markdown
output).
