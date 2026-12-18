<img src="assets/icon.svg" width="64" height="64" alt="">

# tspp

A TypeScript 7 type checker in C++20 and oneTBB, built for many-core machines. tspp ports Microsoft's Go compiler
(`tsgo`) and verifies every stage against Go differential oracles and 14,077 compiler and conformance baselines.

Documentation ([tspp.kenn.io](https://tspp.kenn.io)):

- [Architecture](docs/design/architecture.md)
- [Shared-store parallel checker design](docs/design/parallel-checker.md)
- [Benchmarks and methodology](docs/benchmarks.md)
- [Background research and engineering log](docs/research/rust-ports-and-cpp.md)

## Build

Requirements: Clang 21 or GCC 15, CMake 3.28+, Ninja. Dependencies (oneTBB, mimalloc, `ankerl::unordered_dense`,
GoogleTest, Google Benchmark) are fetched at configure time at pinned SHA-256 versions.

```sh
scripts/ts-ref.sh setup   # once: fetch pinned TypeScript libs and reference sources
cmake --preset release    # Clang -O3 ThinLTO; also: dev (Clang debug), gcc (GCC + ASan/UBSan)
cmake --build build/release --target tspp
scripts/check.sh          # local gate: dev, gcc, tsan, and census builds, unit tests, formatting
```

Clang sanitizer builds and PGO/BOLT builds (`scripts/pgo.sh`) need Clang's runtime libraries (`libclang-rt-21-dev`,
`llvm-21`, and `bolt-21` on Debian and Ubuntu).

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

## License

MIT License, Copyright (c) 2026 Kenn Software, Inc. See [LICENSE](LICENSE).

tspp is a derivative port of Microsoft's TypeScript 7 (Apache-2.0, see [LICENSE-TYPESCRIPT](LICENSE-TYPESCRIPT)) and
bundles TypeScript's `lib.*.d.ts` files; see [NOTICE](NOTICE).
