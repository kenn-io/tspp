# Benchmarks

Everything in `bench/` runs against public repositories with no private accounts or custom infrastructure.

## Prerequisites

- To build `tspp`: Clang 21 (or GCC 15), CMake 3.28+, Ninja.
- To install reference compilers and project dependencies: `node`, `npm`, `pnpm` (for `t3code`), `git`, and `python3`.
- Optional: `bun` in `PATH` to include `bun check` in comparisons.
- Optional for PGO + BOLT builds on Linux: `llvm-profdata`, `llvm-bolt`, `merge-fdata`, and `libclang-rt-21-dev`
  (Debian/Ubuntu: `llvm-21`, `bolt-21`, `libclang-rt-21-dev`).

## 1. Set up projects and reference compilers

`bench/projects.json` pins the public repositories and exact commits used for comparisons:

- `vscode`: `microsoft/vscode` (`src/tsconfig.json`, ~10,427 files)
- `t3code`: `pingdotgg/t3code` (`apps/server/tsconfig.json`, ~2,948 Effect-heavy files)
- `train/typescript` (optional, `--with-train`): `microsoft/TypeScript` (`src/compiler/tsconfig.json`), kept separate
  from measured projects for PGO + BOLT training

Run the reference checkout and benchmark setup scripts from the repository root:

```sh
scripts/ts-ref.sh setup
bench/setup.sh
```

`scripts/ts-ref.sh setup` fetches the pinned `microsoft/TypeScript` lib files required to build `tspp`. `bench/setup.sh`
installs pinned npm versions of `tsgo` (`typescript@7.1.0-beta`), `tsrs`, and `tsc-rs` in `bench/node_modules`, clones
the pinned public repos shallowly into `bench/.work/`, and installs their dependencies with `--ignore-scripts`.

## 2. Run the comparison suite

`bench/run.py` builds `tspp` with the Clang `release` preset and runs rotated rounds across all installed tools,
printing median wall time, min-max range, user+sys CPU time, peak RSS, diagnostic count, and ratio vs `tsgo`:

```sh
python3 bench/run.py --rounds 3
```

Common options:

```sh
# Pin runs to the first N CPUs on Linux and save machine-readable JSON
python3 bench/run.py --rounds 5 --pin-cpus --json-out build/bench-results.json

# Pick specific projects, tools, or thread counts
python3 bench/run.py --projects t3code --tools tspp,tsgo,tsrs,bun --threads 1,4,8,16

# Include front-end file listing (--listFilesOnly) alongside full type checking
python3 bench/run.py --phase both --rounds 3

# Benchmark any local TypeScript project
python3 bench/run.py --dir /path/to/project --config tsconfig.json --tools tspp,tsgo
```

## 3. Compare with a PGO + BOLT build

`tsrs` ships a profile-guided and BOLT-optimized Linux binary. To build the same kind of `tspp` binary without training
on any measured project:

```sh
scripts/ts-ref.sh setup
bench/setup.sh --with-train
scripts/pgo.sh bench/.train/typescript/src/compiler/tsconfig.json
python3 bench/run.py --tspp-bin build/pgo/tspp --rounds 3 --pin-cpus
```

## 4. Quick TSV thread-scaling sweep

To print a raw TSV scaling matrix for a single checkout across custom thread counts:

```sh
TSPP_BIN=build/release/src/driver/tspp bench/scaling.sh bench/.work/t3code apps/server/tsconfig.json 1 4 8 16
```

## Notes on comparing results

- **Error counts differ across compilers by upstream version.** `tspp` matches `tsgo` at its pinned 7.1.1-rc commit
  byte-for-byte (`tools/oracle/run-check.sh`). The npm `typescript@7.1.0-beta`, `tsrs`, and `tsc-rs` packages target
  7.1.0-beta (`tsc-rs` also runs Effect rules on `t3code`), and `bun 1.4.5` targets TypeScript 7.0.
- **Run on an idle machine.** Single-round runs on a shared machine can vary by 10% or more; use `--rounds 3` or `5`
  with `--pin-cpus` for head-to-head comparisons.
- **Profiling.** Use `bench/profile.sh cpu` or `bench/profile.sh syscall` to capture `pprof` CPU profiles or `strace`
  summaries.
