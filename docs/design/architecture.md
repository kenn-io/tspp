---
type: Explanation
title: tspp architecture
description: Architecture, goals, and implementation of the tspp TypeScript checker.
generated: { by: claude-code/claude-opus-5.6, at: "2026-12-25T21:04:51Z" }
---

# tspp architecture

tspp is a TypeScript 7 type checker written in C++20 with oneTBB. It ports Microsoft's Go compiler (`tsgo`, in
`microsoft/TypeScript` `tsc/internal`) and targets byte-identical diagnostics alongside high single-thread speed and
many-core scaling.

## Goals and scope

1. **Exact diagnostic parity.** `tspp -p <tsconfig> --noEmit` matches `tsgo` at the pinned TypeScript commit on file,
   position, diagnostic code, message text, message chain, and ordering. `--singleThreaded` matches
   `tsgo --singleThreaded`; `--checkers N` matches `tsgo --checkers N`.
2. **Single-thread speed.** Beat `tsgo` by eliminating garbage-collection overhead and tightening memory layout, and
   compete directly with native Rust ports (`tsrs`, `tsc-rs`, `bun check`) on one thread.
3. **Many-core scaling.** Parallelize every stage on oneTBB, and move from independent checkers toward shared,
   deterministic checking across threads (see [parallel-checker.md](parallel-checker.md)).
4. **Maintainable C++20.** Ownership lives in arenas with clear lifetimes, concurrency is explicit, and every ported
   checker function stays recognizable next to its Go original so upstream TypeScript diffs translate cleanly.

### Current scope and non-goals

tspp focuses on `--noEmit` type checking, declaration-emit diagnostics (used by `isolatedDeclarations` and conformance
tests), and `--listFilesOnly`. JavaScript emit, `.d.ts` file output, source maps, `--build`, `--watch`, incremental
builds, localized messages, tracing, and WebAssembly are out of scope for now. Partial language-service request paths
(`src/ls/`) exist where the conformance test runner exercises `editorfirst` requests. Linux x86-64 is the primary
target; platform-specific code stays isolated so macOS and Windows ports remain straightforward.

### Constraints

- **Upstream pin.** `microsoft/TypeScript` commit `75280642094620aaa7fa01077be1f456d0178655` (`7.1.1-rc`), recorded in
  `cmake/Pin.cmake`. Pin updates happen in dedicated pull requests.
- **Compilers and build.** C++20 built with Clang 21 (primary) and GCC 15 (secondary, also tested in the local gate),
  CMake 3.28+, and Ninja.
- **Dependencies.** Pinned via CMake `FetchContent` with SHA-256 hashes (`cmake/Dependencies.cmake`): oneTBB `v2023.2.0`,
  mimalloc `v3.6.1` (default global allocator on non-ASan builds), `ankerl::unordered_dense` `v5.3.2`, GoogleTest
  `v1.18.0`, and Google Benchmark `v1.10.0`.
- **License.** MIT License, Copyright (c) 2026 Kenn Software, Inc. (`LICENSE`). Because tspp is a derivative
  port of TypeScript 7 and bundles `lib.*.d.ts`, Microsoft's Apache License 2.0 text and third-party notices are
  preserved in `LICENSE-TYPESCRIPT` and `NOTICE`.

## Why a hybrid port

Existing native TypeScript 7 checkers split into two designs (measured in
[rust-ports-and-cpp.md](../research/rust-ports-and-cpp.md)):

- **File-by-file ports with private checkers (`tsrs`, `tsc-rs`).** These reach parity quickly and run fast on one
  thread, but each parallel checker rebuilds the same types and instantiations, so CPU time and peak memory multiply
  with thread count.
- **Full data-model redesign (`bun check`).** Bun shares memoized checker results across threads so CPU and memory stay
  nearly flat, at the cost of slower single-threaded checking and higher effort to track upstream TypeScript changes.

tspp uses a hybrid design. The front end, arena memory model, allocator setup, and shared-store infrastructure are
written in idiomatic C++20 for parallelism, while checker logic ports Go functions in file and function order. Because
`tsgo` already routes most checker state through ~30 link stores (`checker/links.go`), those stores form the boundary
where tspp can swap in shared tables without rewriting TypeScript's type-checking rules.

## Pipeline and source layout

```text
tsconfig -> compiler::Program (FileLoader / FilesParser on TBB WorkGroup)
              -> per-file scan + parse + bind (same worker thread)
              -> deterministic DFS program file order
              -> compiler::CheckerPool (--checkers N, FENNEL partition)
              -> sorted diagnostics -> driver output
```

Directories under `src/` mirror Go's `tsc/internal/<pkg>` packages, with namespace `tspp::<pkg>`:

| Directory | Role |
| --- | --- |
| `src/core`, `src/collections` | `Arena`, `LinkStore`, `WorkGroup`, compiler options, assertions, stack helper |
| `src/gostd`, `src/stringutil`, `src/jsnum`, `src/tspath`, `src/semver` | Go stdlib semantics (UTF-8, Unicode tables generated from Go), JS numbers, paths |
| `src/diagnostics`, `src/diagnosticwriter` | Generated diagnostic message table, diagnostic records, formatting |
| `src/ast`, `src/astnav` | Generated node kinds, AST layout, factories, visitors, token navigation |
| `src/scanner`, `src/parser`, `src/binder` | Lexer (including JSX, JSDoc, and 8-byte comment scanning), parser, binder |
| `src/vfs`, `src/bundled`, `src/tsoptions`, `src/module`, `src/packagejson`, `src/symlinks` | Virtual filesystem, bundled `lib.*.d.ts`, tsconfig parsing, module resolution |
| `src/compiler` | `Program`, parallel `FilesParser` / `FileLoader`, `CheckerPool`, emit wiring |
| `src/checker`, `src/evaluator`, `src/pseudochecker` | Type checker, constant expression evaluator, `TSPP_CENSUS` hooks |
| `src/declarations`, `src/nodebuilder`, `src/printer`, `src/modulespecifiers` | Type serialization, declaration diagnostics, diagnostic type printing |
| `src/ls`, `src/lsutil` | Language-service requests used by conformance `editorfirst` tests |
| `src/store` | Shared-store prototype (dense tables, hash-consed records, commit protocol) |
| `src/driver` | CLI (`tspp`), `--extendedDiagnostics` statistics, exit fast-path |
| `tools/` | Code generators (`gen`), Go oracles (`oracle`), conformance runner (`conformance`), static site (`status`) |

## Memory and ownership

- **Arenas own graph objects.** `core::Arena` (`src/core/arena.hpp`) is a bump allocator that gets 16-byte aligned
  chunks through global `operator new`. Chunks grow from 4 KiB to 1 MiB by default. Node factories stop growing
  chunks at 16 KiB because every source file keeps its unused tail until the program releases it. A single larger
  allocation still gets a chunk that fits. Every object placed in an arena must satisfy
  `static_assert(std::is_trivially_destructible_v<T>)`, so freeing an arena releases chunks without running per-object
  destructors.
- **No smart pointers for graph edges.** `const ast::Node*`, `ast::Symbol*`, and `checker::Type*` are non-owning plain
  pointers into arena memory. Top-level containers (`Program`, `SourceFile`, `Checker`) hold owning `std::unique_ptr`s.
  The few link structs that own dynamic containers allocate from a pointer-stable `std::deque` instead of an arena so
  their destructors run on teardown.
- **Global allocator and transparent huge pages.** Non-ASan builds link static `mimalloc-obj` (`v3.6.1`,
  `MI_OVERRIDE=ON`), overriding global allocation for arenas and STL containers alike. On Linux, mimalloc's default
  transparent huge pages cut single-threaded VS Code wall time by ~17% at the cost of ~1.2 to 1.5 GB of extra resident
  memory from 2 MiB page padding (measured in [rust-ports-and-cpp.md](../research/rust-ports-and-cpp.md)).
  `MI_ENABLE_LARGE_PAGES=0` gives each block above 64 KiB its own allocation. By default every thread keeps a 4 MiB
  page for each block size from 64 to 512 KiB, and with many threads most of that space is never used.
- **No exit teardown on CLI runs.** `src/driver/main.cpp` sets `disableFree = true`, causing `src/driver/tsc.cpp` to
  hand `Program` and `CompilerHost` to `core::buryPointer` so the OS reclaims process memory on exit, matching `tsgo`.
- **Pointer compression.** tspp uses native 64-bit pointers for AST nodes, symbols, and types. `tsrs` measured 14%
  lower memory for 6.5% more instructions with 32-bit handles; tspp defers pointer compression until shared-store
  checking lands and real multi-thread footprints are measured.

## Front end

Files are independent through parsing and binding:

1. **Parallel discovery and parsing.** `compiler::FileLoader` and `compiler::FilesParser` schedule file loading through
   `core::WorkGroup` (`src/core/workgroup.hpp`), backed by `tbb::task_group` (or a LIFO loop under `--singleThreaded`).
   Module resolution caches and `packagejson::InfoCache` use sharded `ankerl::unordered_dense` maps with cache-line
   padding.
2. **Inline bind after parse.** Once a file is parsed and its imports are queued, the same worker thread binds the file
   immediately while its AST is still hot in cache. After binding, the file's AST and symbol arena are read-only; lazy
   data such as line maps publish safely across threads.
3. **Deep recursion stacks.** TypeScript syntax and types can nest deeply. `src/driver/main.cpp` configures TBB worker
   threads and the main call stack with `core::goMaxStackSize` (matching Go's stack limit).
4. **Deterministic program order.** Regardless of task completion order, `Program` computes the final file list via a
   deterministic depth-first walk of the parsed import graph, matching `tsgo --listFilesOnly` byte-for-byte.

## Type checker

### 32-byte `Type` header

Go's `Type` embeds a 40-byte header containing a `checker` back-pointer. tspp drops that back-pointer (every call site
already has a `Checker` in scope), shrinking `checker::Type` to 32 bytes (half a cache line, enforced by
`static_assert(sizeof(Type) == 32)` in `src/checker/types.hpp`) and keeping type objects independent of single-checker
ownership. Concrete type subclasses derive from `Type` with no virtual functions and expose checked `static_cast`
accessors (`asObjectType`, etc.) matching Go's names.

### Paged link stores

`Checker` stores most per-node and per-symbol state across ~30 link stores (`src/core/linkstore.hpp`,
`src/checker/links.hpp`), keyed by lazily assigned block IDs in a 3-level radix tree of 256-slot pages:

- Pointer-sized link structs (such as resolved symbols, reference kinds, and merged symbols) live **inline inside the
  page** with a per-slot presence bitset, avoiding both the pointer indirection and duplicate memory.
- Larger link structs stay in pointer pages backed by the checker arena (or `std::deque` for non-trivial links),
  preventing sparse multi-checker pools from paying for unused inline slots across global IDs.

### Control-flow indexing

On generated files with thousands of top-level `export const` declarations, naive control-flow walks become quadratic
when every identifier reference walks back through unrelated declarations. `Checker` indexes straight runs of plain
declarations and calls in the flow graph so long walks jump directly to the nearest relevant node without changing any
diagnostic.

### Checker pool

`compiler::CheckerPool` (`src/compiler/checkerpool.hpp`) ports `tsgo`'s `compiler/checkerpool.go`. By default tspp
creates 4 checkers (or `N` with `--checkers N`, or 1 with `--singleThreaded`), partitioning files across checkers using
`tsgo`'s FENNEL weighted streaming import-graph partitioner. Each checker owns its own arena, type IDs, and link stores,
producing byte-identical diagnostics to `tsgo --checkers N`.

With the experimental `--store` option, the same number of checkers share their results instead, and each takes the next
unchecked file when it is free. [parallel-checker.md](parallel-checker.md) describes how.

### Porting rules

- One `.cpp` file per Go source file (split into numbered parts such as `checker_1.cpp`..`checker_5.cpp` for large
  files), with functions kept in Go's order.
- Exported Go names become `lowerCamelCase` (`getTypeOfSymbol`); types are `UpperCamelCase`.
- Go bit flags and enums map to `enum class`; `(T, bool)` returns map to `std::optional<T>`.
- No exceptions below `src/driver`; Go `panic` maps to `TSPP_ASSERT` or `core::fatal`.
- Generated files end in `.gen.hpp` / `.gen.cpp`, come from `tools/gen`, and are verified by `tools/gen/check.sh`.

## Verification

Every ported stage is gated against `tsgo` built from `ts-ref` at the pinned commit via `scripts/check.sh`:

- **Differential oracles (`tools/oracle/`).** Small Go programs built inside `ts-ref` dump canonical text for tokens,
  ASTs, bound symbols/flow graphs, JSDoc, `astnav`, parsed tsconfigs, and resolved programs. `tspp-dump` emits the same
  format and streams directly into `cmp`. Byte equality is required across the full TypeScript compiler/conformance
  corpus and local real-world trees (VS Code and t3code).
- **Conformance suite (`tools/conformance/`).** A C++ port of `tsgo`'s test runner compares each configuration's
  `.errors.txt` baseline against `ts-ref/tsc/testdata/baselines/reference`. All 14,077 runnable configurations listed in
  `tools/conformance/passing.txt` pass with zero mismatches.
- **Whole-project check oracle (`tools/oracle/run-check.sh`).** Compares `tspp` and `tsgo` diagnostics byte-for-byte on
  VS Code `src` and t3code `apps/server` at `--singleThreaded`, `--checkers 4`, and `--checkers 16`.
- **Sanitizers and build presets (`CMakePresets.json`).** `scripts/check.sh --full --asan` builds and tests `dev`
  (Clang debug), `gcc` (GCC debug + ASan/UBSan, plus full conformance under ASan/UBSan), `tsan` (GCC ThreadSanitizer
  on `src/store` tests), and `census` (`TSPP_CENSUS` build), along with `clang-format` and generator freshness checks.
- **PGO and BOLT (`scripts/pgo.sh`).** Trains Clang profile-guided optimization on the conformance suite and optional
  held-out tsconfigs, in the default mode and with the shared store, then applies LLVM BOLT basic-block layout optimization to produce `build/pgo/tspp`.
