<img src="assets/icon.svg" width="64" height="64" alt="">

# tspp

A TypeScript type checker in C++20, built for many-core machines. tspp ports the type checker of TypeScript 7
(Microsoft's Go compiler) and aims to report exactly the same diagnostics, at any thread count.

Status: early. See the [design](docs/superpowers/specs/2026-12-05-tspp-design.md) and the
[research behind it](docs/research/rust-ports-and-cpp.md).

## Build

Requirements: Clang 21 or GCC 15, CMake 3.28+, Ninja. Dependencies (oneTBB, mimalloc, unordered_dense,
GoogleTest, Google Benchmark) are fetched at configure time at pinned versions.

```sh
cmake --preset dev        # Clang debug; also: gcc (GCC + ASan/UBSan), release (Clang -O3 ThinLTO)
cmake --build build/dev
ctest --test-dir build/dev
scripts/check.sh          # the local gate: dev and gcc builds, tests, formatting
```

Clang sanitizer builds need Clang's runtime libraries (`libclang-rt-21-dev` on Debian and Ubuntu).

## License

Apache-2.0. tspp is a derivative of TypeScript; see [NOTICE](NOTICE).
