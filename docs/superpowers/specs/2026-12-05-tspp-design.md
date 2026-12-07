# tspp design: a parallel TypeScript type checker in C++20

Status: approved approach (hybrid, option 3 of the research discussion), 2026-12-05.
Background and measurements: [docs/research/rust-ports-and-cpp.md](../../research/rust-ports-and-cpp.md).

## Intent

tspp is a TypeScript type checker written in idiomatic C++20. It reports the same diagnostics as Microsoft's
TypeScript 7 compiler (tsgo), and it should be the fastest checker available on a many-core machine.

The research found two kinds of speed in the existing native checkers. tsrs has the fastest single-threaded code, but
every extra thread rebuilds the same types, so its CPU and memory grow with the thread count. `bun check` shares work
between threads, so its CPU and memory stay flat, but its single-threaded code is about 1.7x slower than tsrs. Nobody
has both. tspp aims for both: code faster than tsrs on one thread, and Bun-class sharing across threads, with every
phase built for parallelism the way mold builds a linker.

## Goals

1. `tspp -p <tsconfig> --noEmit` prints the same diagnostics as `tsgo --singleThreaded` at the pinned TypeScript
   commit: same file, position, code, message text and order. The output does not change with the thread count.
2. On one thread, check time below tsrs's on every benchmark project. Nothing in C++ makes it slower than Rust, so
   tsrs's time is the floor to beat, not a target to approach.
3. On 16 threads, wall time at most half of Bun's on duplication-heavy projects (t3code-server, mui-docs), and no worse
   than tsrs or Bun on vscode. Peak memory grows by less than 10% from 1 to 16 threads.
4. Idiomatic modern C++. Ownership is visible in types, lifetimes come from arenas with clear scopes, and threading is
   explicit. A C++ reader can follow the code without knowing Go.
5. Each checker function stays recognizable next to its Go original, so a TypeScript upgrade becomes a reviewable
   translation of the upstream diff.

## Non-goals for now

JavaScript and declaration emit, source maps, `--build`, `--watch`, incremental builds, the language server, the
Node API, localized messages, tracing, and WebAssembly. The design must not rule these out. In particular, the
storage layer must allow an editor session to retire old file versions later. Windows and macOS builds are deferred,
but code stays portable: no Linux-only calls outside one platform module.

## Anti-goals

These would make tspp a failure even if it passed the conformance tests:

- Output that depends on the thread count, the machine or timing.
- A line-by-line transliteration of Go that only a Go reader can follow. One example is pointer soup with no stated
  owner. Another is copying Go's mutable lazy fields onto shared objects.
- A parallel design that costs more than 10% of single-threaded speed.
- Claims of speed without the benchmark that shows it.

## Constraints

- **Pin.** microsoft/TypeScript `75280642094620aaa7fa01077be1f456d0178655` (7.1.1-rc), the same pin as tsrs. The
  checkout lives in `ts-ref/` (git-ignored). A pin change is its own pull request.
- **Reference.** The published `typescript@7.1.1-rc` native binary and the Go sources at the pin. Go 1.27 is installed
  and builds oracle programs.
- **Toolchain.** C++20, Clang 21 as the primary compiler and GCC 15 as a second one that must also build. CMake 4 with
  Ninja. Dependencies come through CMake `FetchContent`, pinned by release tag and hash. Picks: oneTBB 2023.2.0,
  mimalloc 3.6.1, ankerl unordered_dense 5.3.2, GoogleTest 1.18.0, Google Benchmark 1.10.0. Each release is at least
  two weeks old.
- **License.** tspp is a derivative of TypeScript, so it ships under Apache-2.0 with Microsoft's notice in `NOTICE`.
  Bundled `lib.*.d.ts` files keep their license.

## Approaches considered

1. **Faithful port, then parallelize** (tsrs, ts-rust). Each Go file becomes one target file, with N private
   checkers as in tsgo. This reaches parity fastest. tsrs then tried to add sharing to this design and measured that
   it could not get both exact output and no wall-time cost.
2. **Full redesign** (Bun). Bun rebuilt the data model for sharing and kept TypeScript's rules. It has the best
   scaling, but every upstream change has to be translated by hand into a different structure.
3. **Hybrid (chosen).** The front end and the storage layer are new, idiomatic C++ designed for parallelism. The
   checker logic is ported function by function from Go and runs on that storage layer. tsgo already keeps nearly all
   checker state in link stores keyed by node, symbol or type (`checker/links.go`, 30+ stores declared at
   `checker.go:710`), so that is the seam where tspp replaces Go's data structures with its own.

## Architecture

```text
 tsconfig ─▶ program loader ─▶ scan/parse ─▶ bind ─▶ checker tasks ─▶ diagnostics
             (TBB pipeline,    (per file,     (per    (TBB work-        (sorted,
              module            parallel)      file)    stealing,          printed)
              resolution)                               commits)
       ─────────────── front end: files are independent ───────────────  ── shared storage layer ──
```

Source tree (one directory and namespace per Go package where a Go package exists):

| Directory | Namespace | Role | Go source |
| --- | --- | --- | --- |
| `src/core` | `tspp::core` | arenas, ids, text ranges, small utilities, platform module | core, collections |
| `src/stringutil`, `src/jsnum`, `src/tspath` | same | text helpers, JavaScript number semantics, paths | stringutil, jsnum, tspath |
| `src/diagnostics` | `tspp::diagnostics` | generated message table, diagnostic records, writer | diagnostics, diagnosticwriter |
| `src/ast` | `tspp::ast` | node kinds, node layout, factories, visitors (mostly generated) | ast |
| `src/scanner`, `src/parser`, `src/binder` | same | ported, run per file | scanner, parser, binder |
| `src/vfs`, `src/tsoptions`, `src/module` | same | file system, tsconfig parsing, module resolution | vfs, tsoptions, module, packagejson |
| `src/program` | `tspp::program` | loading, file order, the TBB pipeline | compiler (program parts) |
| `src/store` | `tspp::store` | ids, tables, type store, task-local stores, commits | new |
| `src/checker` | `tspp::checker` | ported checker on the store | checker, evaluator |
| `src/driver` | `tspp::driver` | command line, scheduling, output | execute (subset) |
| `tools/` | | generators, Go oracles, conformance runner, bench scripts | |

### Memory and ownership

- **Arenas own long-lived objects.** Each source file has an arena for its tokens, nodes, symbols and strings. Each
  checker task has an arena for what it creates. A program-wide arena holds published types. An arena is a bump
  allocator over large chunks from mimalloc, with 2 MiB-aligned chunks advised for huge pages on Linux.
- **Arena objects are trivially destructible** wherever possible, and that is checked with `static_assert`. Spans into
  the arena replace owning vectors. A few types that must own heap memory register a destructor list with their arena.
- **Plain pointers are non-owning.** `const Node*` and `const Symbol*` point into frozen file arenas. Ownership lives
  in the arena and program objects (`std::unique_ptr` at the top). Smart pointers are not used for graph edges.
- **Dense ids name everything a table is keyed by.** Every node and symbol has a 32-bit (file, local index) pair
  assigned by its file in creation order. Types, signatures and mappers carry a 32-bit id. Tables are arrays indexed
  by id, so a lookup is one load and no hash.
- **Pointer compression is a measured decision.** tsrs measured -14% memory for +6.5% instructions with 32-bit handles.
  tspp starts with plain pointers for AST and symbols and ids for everything checker-created, and revisits after M5.

### Front end, mold-style

Files are independent until binding ends, so this phase is data-parallel:

1. The VFS maps files read-only with `mmap` and caches directory listings in a concurrent map.
2. Program loading runs as a TBB `parallel_for_each` with a feeder: each parsed file feeds its imports, triple-slash
   references and type references into the loop. Module resolution results are cached in a concurrent map keyed by
   (directory, specifier, mode).
3. The final file order must equal tsgo's program order. tspp computes it serially from the loaded import graph,
   which is cheap. Discovery order never reaches output.
4. Parse and bind run per file on the thread that loaded it. After binding, a file and everything in its arena is
   frozen and never written again. Lazily computed per-file data, such as line maps, uses `std::call_once` or an
   atomic publish.
5. Global merges, such as the global symbol table and module augmentations, run once after all files are bound. They
   are the only serial step in the front end.

The front end is under 5% of runtime on the benchmark projects, so it must not cost much. It does not need to be
clever.

### Storage layer (`src/store`)

This is the new part. Its job is to let checker tasks share results while the output stays identical to a
single-threaded run. It follows the protocol documented in Bun's `src/sema/check/commit.rs`, re-derived for this
design.

- **Tables.** Each Go link store becomes a table keyed by node, symbol or type id. A table entry is written once. Every
  table has a policy. Frozen means the front end fills it. Shared means a commit publishes it. Task-local means only
  the writing task ever reads it, for example results about expressions of the file a task is visiting.
- **Type store.** A type that tsgo would intern, such as unions, intersections, instantiations or literals, is interned
  by its defining key. Equal keys give one type, whichever task made it first. Object types record their origin (the
  declaration or node and the mapper), and their members resolve on demand into a table rather than a field.
  Mutable lazy fields on Go's `Type` become table entries, so a published type is immutable.
- **Tasks.** A task checks files on one thread with one `Checker`. It writes only into its own stores. Types it
  creates are task-local until a commit publishes them.
- **Commits.** After each file, a task commits its logged entries. Commits are numbered and serialized under one
  lock, and the first entry for a key wins. A task reads each file's entries as of a fixed commit number, so nothing
  changes under a statement. A commit that conflicts with an earlier one is dropped, and the file is checked again.
- **Order-dependent results.** Some results depend on what the checker computed before: recursion and instantiation
  limits, cycles, variances, and the two places where type ids reach output (`CompareTypes` tie-break and
  `isDeeplyNestedType`). A task does not trust these unless every earlier file in program order is final. Otherwise
  it discards them, and a final serial round checks the remaining files in program order, exactly like
  `--singleThreaded`.
- **Diagnostics travel with the entry that produced them.** If an entry loses the race, its diagnostics are dropped.

The protocol is the riskiest part of the design. It gets its own prototype milestone (M4a) before the checker
depends on it.

### Checker port

- One `.cpp` file per Go file, split into numbered parts when a Go file is huge (`checker.go` has 33k lines). Functions
  stay in Go's order so diffs line up.
- Go method `getTypeOfSymbol` becomes C++ member `getTypeOfSymbol`. Types are `UpperCamelCase`, functions and
  variables `lowerCamelCase`. Go names stay searchable in C++.
- Go `x.field = v` on a link becomes a table write through the store API. Go reads of lazy fields become table reads.
  These are the only systematic deviations from Go's code shape, and they are what make sharing possible.
- Go bit flags become `enum class` with operators. Go enums become `enum class`. A Go `(T, bool)` result becomes
  `std::optional<T>`. Go callbacks become templated callables or `function_ref`.
- Go `panic` becomes a fatal assertion. Exceptions are not used inside the checker. Fatal I/O and configuration
  errors may throw at the top level only.
- Go maps become `ankerl::unordered_dense` maps. Iteration order of a hash map never reaches output.

### Threading

- oneTBB is the only scheduler. Front-end loading uses `parallel_for_each`. Checking uses a `task_group` that runs
  file tasks with work stealing. The driver runs inside one `task_arena` sized by `--threads` (default: all cores
  in the process's affinity mask). A future language server can give each request its own arena.
- Per-thread state uses `tbb::enumerable_thread_specific`, never `thread_local` scattered through the code.
- Every atomic with an ordering weaker than `seq_cst` has a comment saying why it is enough.
- Before M4, a simple mode runs N private checkers, like tsgo. It gives early parallel numbers and a baseline that
  shows what the commit protocol buys.

## Verification

- **Scanner and parser oracle.** A Go program built from `ts-ref` dumps a canonical AST text (kinds, ranges, flags,
  parse diagnostics) for a file. tspp dumps the same format. The gate is byte equality on all 13,203 compiler and
  conformance test files.
- **Binder oracle.** The same approach for symbols, flags and binder diagnostics.
- **Conformance runner.** tspp's own runner reads the test case directives and produces `.errors.txt` in tsgo's
  baseline format. The gate is byte equality with `testdata/baselines/reference` (7,666 error baselines). `.types`
  and `.symbols` baselines come later.
- **Real projects.** The projects in `bench/` (vscode, t3code-server, and more from tsrs's catalog) must match tsgo's
  output exactly, at 1, 4, 16 and 64 threads.
- **Sanitizers.** CI builds run ASan and UBSan on the unit tests and a conformance sample, and TSan on the parallel
  gates.
- **Benchmarks.** `bench/scaling.sh` compares wall time, CPU and peak RSS against tsgo, tsrs and Bun. Unit tests never
  assert timing. Google Benchmark covers the scanner, parser and store.

## Milestones

Each milestone ends with its gates passing and a benchmark recorded.

- **M0. Foundation.** CMake project, pinned dependencies, warning flags, formatting and lint config, `ts-ref` setup
  script, reference-binary resolver, CI-equivalent `scripts/check.sh`.
- **M1. Scanner and parser.** `core`, `diagnostics`, generated AST, scanner, parser, JSDoc, reparser. Gate: AST oracle
  byte-identical on the whole corpus. Benchmark: parallel parse of vscode against tsgo and tsrs.
- **M2. Program and binder.** VFS, tsconfig, module resolution, lib files, program order, binder, the mold-style
  loader. Gates: `--listFilesOnly` identical to tsgo on the bench projects, binder oracle identical on the corpus.
- **M3. Single-threaded checker.** The checker ported onto the store API, with every table task-local. Sub-milestones
  follow the checker's clusters: relations, inference, flow analysis, generics, JSX, JSDoc and JS. Gate: every
  conformance error baseline, then real projects at one thread.
- **M4a. Commit protocol prototype.** The type store and commit protocol on a synthetic workload shaped like
  t3code-server's duplication. Measure single-thread overhead and scaling before the checker depends on it.
- **M4. Parallel checker.** Shared tables and commits in the real checker. Gate: identical output at 1, 4, 16 and 64
  threads on every gate project, under TSan.
- **M5. Performance.** Profile-driven tuning, PGO, BOLT, huge pages, layout work, pointer compression decision.
  Target: the goals above.
- **Later.** Emit, `--build`, language server, Node API, WebAssembly, macOS and Windows.

## Left to the builder

- Arena chunk sizes, table page sizes and the exact store API, decided by measurement in M4a.
- Whether identifiers are interned globally (tsrs measured +9% parse time; Bun interns), decided by measurement in M2.
- Code generators for the AST, diagnostic messages and option tables: write them in TypeScript or Python, whichever
  reads the Go sources more simply.
- Test layout and helper libraries, within GoogleTest.
