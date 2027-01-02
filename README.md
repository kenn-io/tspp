<p align="center">
  <img src="assets/icon.svg" width="160" height="160" alt="tspp logo">
</p>

<h1 align="center">tspp</h1>

<p align="center">
  <a href="CMakeLists.txt"><img src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&amp;logoColor=white" alt="C++20"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-yellow.svg" alt="License: MIT"></a>
  <a href="https://tspp.kenn.io"><img src="https://img.shields.io/badge/Docs-tspp.kenn.io-blue" alt="Docs"></a>
  <a href="https://discord.gg/fDnmxB8Wkq"><img src="https://img.shields.io/badge/Discord-Join-5865F2?logo=discord&amp;logoColor=white" alt="Discord"></a>
</p>

<p align="center">
  <a href="https://tspp.kenn.io">Documentation</a> ·
  <a href="#build">Setup Guide</a> ·
  <a href="https://tspp.kenn.io/benchmarks.html">Benchmarks</a>
</p>

**A TypeScript 7 type checker in C++20 and oneTBB, built for many-core machines.**

tspp ports Microsoft's Go compiler (`tsgo`) and verifies every stage against Go differential oracles and 14,077
compiler and conformance baselines. It checks types only: run it with `--noEmit`, since it does not write JavaScript
or `.d.ts` files. It runs on Linux x86-64 and Apple Silicon Macs.

<p align="center">
  <img src=".github/assets/benchmarks-overview.png" alt="The tspp website's overview page, with tables comparing tspp and tsgo check times for VS Code and t3code on Linux and an Apple M5 Max.">
</p>

## What you can do

- **Type-check a project.** `tspp -p tsconfig.json --noEmit` aims to report the same diagnostics as `tsgo` at the
  pinned TypeScript commit, in the same order. See [Architecture](docs/design/architecture.md).
- **Use more cores.** Files are loaded, parsed and bound in parallel, then checked by a pool of four checkers. Change
  the pool size with `--checkers N`, or use one thread with `--singleThreaded`.
- **Share work between checkers (experimental).** Normally each checker works alone, so several can build the same types.
  With `--store` they share results. On a project with many generic types this
  [cut the time by 61% and halved the memory](docs/benchmarks.md#when-to-use---store). The store aims to match
  `tsgo --singleThreaded` at every thread count. When file order can change an error, one checker may have to
  start over. On those projects the default pool is usually faster.
- **See what a check covers and costs.** `--listFilesOnly` prints the program's files without checking them, and
  `--extendedDiagnostics` prints statistics for a run.
- **Compare it with other checkers.** The [benchmarks](docs/benchmarks.md) measure tspp against `tsgo`, `tsrs`,
  `tsc-rs` and `bun check`, and you can [run the comparison yourself](#reproduce-benchmarks).
- **Follow the design.** Read the [shared-store parallel checker design](docs/design/parallel-checker.md), which is
  still experimental, and the [background research and engineering log](docs/research/rust-ports-and-cpp.md).

## Build

Requirements: Clang 21 or GCC 15, CMake 3.28+, Ninja. Dependencies (oneTBB, mimalloc, `ankerl::unordered_dense`,
GoogleTest, Google Benchmark) are fetched at configure time at pinned SHA-256 versions.

```sh
scripts/ts-ref.sh setup   # once: fetch pinned TypeScript libs and reference sources
cmake --preset release    # Clang -O3 ThinLTO; also: dev (Clang debug), gcc (GCC + ASan/UBSan)
cmake --build build/release --target tspp
mise run check            # local gate: dev, gcc, tsan, and census builds, unit tests, formatting
```

The built checker is `build/release/src/driver/tspp`.

Clang sanitizer builds and PGO/BOLT builds (`scripts/pgo.sh`) need Clang's runtime libraries (`libclang-rt-21-dev`,
`llvm-21`, and `bolt-21` on Debian and Ubuntu).

## Contributing documentation

Follow [Kit's OKF profile](https://github.com/kenn-io/kit/blob/main/docs/adopting-docs.md). Stage new files, then
run `mise run check-docs` with [mise](https://mise.jdx.dev). It checks changed Markdown in the working tree against
`HEAD`, including unstaged edits. Pass a base commit to check an entire branch. No C++ build is needed.

For an optional local check, add this to an executable `.git/hooks/pre-commit` in a standard checkout:

```sh
#!/bin/sh
mise run check-docs || exit 1
```

## Reproduce benchmarks

Clone the pinned public benchmark repositories (`microsoft/vscode` and `pingdotgg/t3code`), install pinned reference
compilers (`tsgo`, `tsrs`, `tsc-rs`), and run rotated multi-round comparisons:

```sh
scripts/ts-ref.sh setup
bench/setup.sh
python3 bench/run.py --rounds 3
```

See [bench/README.md](bench/README.md) for PGO + BOLT training, CPU pinning, custom projects, and caveats.

## Static site

`tools/status/render.py` generates the static `tspp.kenn.io` site using Python 3 standard library only (backed by
`tools/status/data/site-data.json` when `ts-ref/` or local benchmark history is absent, as in `vercel.json` builds):

```sh
python3 tools/status/render.py --out build/site
```

## Contributing

We welcome bug reports and feature requests from everyone. To protect our users'
security, we accept pull requests only from trusted collaborators, so please do
not send unsolicited ones. See [CONTRIBUTING.md](CONTRIBUTING.md) for how to
report a problem, request a feature, or become a collaborator.

## License

MIT License, Copyright (c) 2026 Kenn Software, Inc. See [LICENSE](LICENSE).

tspp is a derivative port of Microsoft's TypeScript 7 (Apache-2.0, see [LICENSE-TYPESCRIPT](LICENSE-TYPESCRIPT)) and
bundles TypeScript's `lib.*.d.ts` files; see [NOTICE](NOTICE).
