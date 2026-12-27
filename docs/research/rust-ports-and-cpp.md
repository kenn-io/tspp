---
type: Explanation
title: Native TypeScript checkers
description: Research on Rust TypeScript checker ports and C++ performance.
generated: { by: codex/gpt-6.3-astra, at: "2026-12-27T19:29:54Z" }
---

# Native TypeScript checkers: what the Rust ports did, and whether C++20 can beat them

Research notes from 2026-12-05. Measurements are from one 128-core Linux x86-64 host with a load average of 7 to 20 from
other work. Medians were not taken, so treat differences under about 10% as noise.

## Summary

- ts-rust (`tsc-rs`), tsrs and `bun check` are all LLM-assisted Rust ports of Microsoft's Go compiler (TypeScript 7,
  formerly typescript-go). None of them redesigns TypeScript's algorithms. tsrs and ts-rust are file-by-file ports.
  Bun ports the rules and rebuilds the data model around them.
- The speedup over Go comes from memory layout and the absence of a garbage collector. tsrs gets it with leaked
  per-thread arenas, 32-bit handles, mimalloc, transparent huge pages, PGO and BOLT. C++20 has all of these and
  compiles through the same LLVM, so C++ by itself buys nothing over tsrs.
- The real ceiling is in TypeScript's semantics. The checker's output depends on the order in which it computes things.
  Lazy fields and caches keep whatever the first asker computed, and creation-order type ids still break ties in two
  places.
  tsgo, tsrs and tsc-rs therefore run N private checkers that rebuild the same types. On t3code's server, tsrs uses
  5.7 s of CPU on one thread and 31.7 s on 64.
- Bun is the only one that shares work between threads. Its CPU and memory barely move from 1 to 64 threads. It pays
  for that with single-threaded checking about 1.7x slower than tsrs (1.5x for the check phase alone).
- No one has combined tsrs-level single-thread code with Bun-level sharing. A rough model puts that at about 2x faster
  than Bun on t3code at 16 threads. That gap is the opening for a new implementation, in C++20 or anything else.
- oneTBB is a good fit for the front end and for scheduling, and it composes well inside a language server. The hard
  part of parallel checking is speculative execution with deterministic commits, and no task library supplies that.
  Rayon already gives the Rust projects a TBB-style work-stealing scheduler.

## The projects

| | ts-rust (`tsc-rs`) | tsrs | `bun check` |
| --- | --- | --- | --- |
| Upstream | microsoft/TypeScript `3e9236361fa9` (7.1.0-beta) | same pin (7.1 RC on main) | TS 7.0 semantics in 1.4.5; 7.1 merged in oven-sh/bun#46383 |
| Rust lines | ~874k | ~658k | ~402k in `src/sema` |
| Method | Agents porting Go one file at a time. The README says GPT models spent $400k+ and stalled near 84% compatibility. Opus 5.5 restarted from scratch and reached parity for ~$24k over two weeks. | Mechanical port. "Every Rust function should be recognizable next to its Go original." Large performance notebook (`notes/`). | Ports the checker's rules, with a new data model: HIR, hash-consed types, task-local stores and commits |
| Threads | Go's 4 checkers by default; `--fast` picks up to 16 | Go's 4 by default; `--fast` adapts and steals work | One thread per core |
| Extras | Effect language-service diagnostics built in | Oxlint type-aware lint backend, WASI build | `-b` shares work between projects |

Two C++ efforts exist. John Rysana announced a C++ port of TS6 (the JavaScript compiler) claiming 100% parity and
25-750x speed, with no public source yet. kartikkabadi/typescript-cpp has a C++23 port of only the scanner and parser,
byte-identical on the conformance corpus.

## Measurements

`bench/scaling.sh` reproduces these. The checkouts are the commits tsrs pins in `bench/projects.json`. tsgo, tsrs and
tsc-rs share the 7.1.0-beta pin. Bun 1.4.5 matches TypeScript 7.0.2 exactly (359 errors on vscode, 5 on t3code; checked
against `typescript@7.0.2`), so its error counts differ from the others for upstream reasons. tsc-rs runs the Effect
plugin's diagnostics on t3code (60 errors), so it does more work there than the others.

t3code `apps/server` (2,948 files, 1.35M lines, Effect-heavy):

| checker | threads | wall s | user CPU s | peak RSS GiB |
| --- | ---: | ---: | ---: | ---: |
| tsgo 7.1-beta | 1 | 21.7 | 37.2 | 2.4 |
| | 16 | 10.5 | 95.9 | 6.6 |
| | 64 | 8.6 | 195.2 | 12.4 |
| tsrs | 1 | 5.2 | 5.7 | 1.05 |
| | 16 | 2.3 | 16.1 | 2.8 |
| | 64 | 2.0 | 31.7 | 5.1 |
| tsc-rs (with Effect rules) | 1 | 12.4 | 13.3 | 2.5 |
| | 16 | 3.1 | 25.8 | 5.4 |
| | 64 | 2.6 | 51.9 | 10.0 |
| bun check | 1 | 8.6 | 8.0 | 0.80 |
| | 16 | 1.32 | 13.7 | 1.01 |
| | 64 | 1.31 | 14.3 | 1.01 |

vscode `src` (10,427 files):

| checker | threads | wall s | user CPU s | peak RSS GiB |
| --- | ---: | ---: | ---: | ---: |
| tsgo 7.1-beta | 1 | 28.3 | 52.6 | 4.6 |
| | 16 | 5.0 | 78.7 | 6.3 |
| tsrs | 1 | 10.8 | 12.5 | 2.0 |
| | 16 | 1.47 | 15.4 | 2.8 |
| | 64 | 1.15 | 25.2 | 3.6 |
| tsc-rs | 1 | 15.7 | 18.9 | 4.4 |
| | 16 | 2.5 | 24.8 | 6.1 |
| bun check | 1 | 18.5 | 17.5 | 1.5 |
| | 16 | 1.55 | 20.1 | 1.8 |
| | 64 | 1.57 | 20.5 | 1.9 |

Single-threaded phase times on t3code (`--extendedDiagnostics`, and `--timing` for Bun):

| | parse | bind | check |
| --- | ---: | ---: | ---: |
| tsgo | 0.21 s | 0.07 s | 19.8 s |
| tsrs | 0.09 s | (in parse) | 5.3 s |
| bun | 0.75 s load | | 7.9 s |

The front end is under 5% of a cold check, so a faster parser matters little. The checker is the whole game.

## Where the speed over Go comes from

tsgo and tsrs run the same algorithm and create about the same objects (9.77M vs 9.69M instantiations on t3code). tsrs
still checks 3.7x faster on one thread. tsrs's `docs/RUST.md` lists the measured contributors:

- No garbage collector. Arena objects live until exit, and a few proven-dead objects go back to free lists. tsgo at one
  checker spends 37 s of CPU for 20 s of wall time, so its GC threads burn about 17 s.
- `P<T>`, a 32-bit handle into one reserved range, so `Option<P<T>>` is 4 bytes. That cut peak memory by 14-15% for
  6.5% more instructions.
- Packed structs with size assertions, lazy members, Fx hashing, small vectors.
- mimalloc v3 (3-14% faster than jemalloc or glibc), 2 MiB-aligned arena chunks with `MADV_HUGEPAGE` (2-6% wall),
  fat LTO with one codegen unit, PGO (-13.5% instructions) and BOLT (-1 to -4% wall).

Every item on that list is available in C++20, most of them more directly. Clang and rustc share the LLVM backend, so
the generated code for the same data layout will be close. That turns the question into which language is cheaper to
build this design in, and which one lets you build a better design.

## What Rust costs these projects

The ports give up most of what idiomatic Rust offers:

- tsrs has no lifetimes. All arena data is `'static`. `P<T>` is `Send + Sync` "by decree", so the compiler doesn't
  police sharing between threads. They wrote `OwnedCell` and `FrozenCell` (a `RefCell` without the borrow flag) to share
  AST and symbols across checkers, plus a `checked-cells` debug build and a ThreadSanitizer gate to catch what the type
  system no longer catches.
- tsrs tracks 498 `unsafe` sites in a reviewed TSV, with a separate inventory of every `unsafe impl Send/Sync`.
- `notes/fix-arena-recycle-uaf.md` records a bug that exists only in Rust. A free-list write into an object reached
  through `&T` is undefined behavior because `&T` is `noalias readonly`. LLVM deleted the write under `panic = "abort"`
  and every such build crashed.
- Bun's checker needs nightly Rust (`allocator_ext`, `thread_local`, `rust_cold_cc`).
- Checker-owned state still uses `Cell` and `RefCell`, which pay a runtime borrow flag on every access.

C++ does not have these frictions. An arena-allocated graph with raw or compressed pointers is ordinary C++. It also
gives no compile-time race checking, but these projects already turned that off for the data that matters.

What C++ costs:

- Packaging. The npm packages ship prebuilt binaries for six targets including Windows on arm64. That is routine for a
  C++ project with Clang everywhere (clang-cl on Windows), but it is real work.
- WebAssembly. wasi-sdk and Emscripten both work. The Rust ports cite Wasm as a reason to pick Rust over Go, and it
  applies equally to C++.
- Correctness tooling. ASan, TSan, UBSan and MSan are mature in Clang. Rust's Miri has no full C++ equivalent, though
  tsrs runs Miri only on its arena code.

## The parallelism ceiling

TypeScript's checker is a big memoized, lazily evaluated graph, and its output depends on evaluation order:

- `c.TypeCount++; t.id = TypeId(c.TypeCount)` (tsgo `checker.go`). TypeScript 7 sorts union members with a stable
  comparator (`CompareTypes` in `checker/utilities.go`: flags, names, declaration positions, literal values), so ids
  only break the final tie there. tsrs's `notes/design-shared-type-layer.md` finds ids still reach output in that
  tie-break and in the increasing-id rule of `isDeeplyNestedType`.
- Lazy fields such as resolved members, base constraints and variances hold whatever the first caller computed.
  Recursion limits and circularity errors depend on where the checker entered a cycle.

tsgo's answer is N independent checkers, each with its own type graph, and a file-to-checker assignment fixed by the
program and N. That is why its output can change with `--checkers`. tsrs's notes measure what this costs:

- `notes/perf-checker-scaling.md`, on a 38k-file codebase, finds 138% duplicated instructions at 16 checkers. A router
  aggregator file costs 3 ms with one checker and 2.06 s at 16, because every checker rebuilds the same service graph.
- `notes/mem-per-checker-duplication.md` finds that at 32 checkers, 63-78% of all checker instructions repeat work another
  checker did on the app projects.
- `notes/perf-shared-checker.md` finds that the read-mostly library part is only 3.6% of the duplicated work. The rest
  is library generics instantiated with project types and project types themselves.
- `notes/spike-shared-graph.md` and `notes/design-shared-type-layer.md` built a frozen seed graph that forks read
  through. Output stayed identical and memory fell up to 31%, but wall time rose 2-16%. The design note concludes that
  no design meets both exact output and no wall regression.

### How Bun gets around it

Bun redesigned the data model so evaluation order stops mattering. Its rules are in `src/sema/check/commit.rs`,
`task.rs`, `table.rs`, `local.rs` and `types.rs` (oven-sh/bun at `2c6e2911`).

- Types, signatures and mappers are hash-consed. Equal types have equal ids, whoever created them. Union order uses a
  declaration-position key `(bool, FileId, u32)` instead of creation order.
- Results live in dense tables indexed by node, symbol or type number. A cell is written once and read with one load.
  The zero-filled pages are never touched, so they never become resident.
- A task checks files on one thread and writes only into task-local stores. Ids it creates carry a `LOCAL` bit and
  count from zero within the task.
- After each file, the task commits its log into the shared tables under one mutex. Commits are numbered, and the first
  entry for a key wins. A task reading a file sees a snapshot as of a commit number, so a file does not change under a
  statement.
- A commit that depends on order is detected (for example conflicting variances) and discarded. The driver rechecks the
  file. Results computed at a recursion limit, and results about cycles entered from the wrong place, are distrusted
  until all earlier files are final.
- A last round checks the leftover files one at a time in program order, matching `tsc --singleThreaded`.

In other words, Bun runs optimistic transactions over the checker's memo tables, with a serial commit order and
validation. It reproduces single-threaded output, measured as the same report at 1 to 16 threads. On t3code at 16
threads it uses 1.7x the single-thread CPU, where tsrs uses 2.8x and tsgo 2.6x.

Bun pays in single-thread speed. Its check phase on t3code is 7.9 s against tsrs's 5.3 s, and vscode is 18.5 s against
10.8 s. Part of that is the task-local and commit machinery. Part is probably plain engineering time, since tsrs has
months of profile-driven tuning and Bun's checker is a few months old.

## The opening

Take tsrs's single-thread check cost and Bun's sharing overhead. On t3code that is 5.3 s × 1.7 / 16 ≈ 0.56 s of check
at 16 threads, plus about 0.1 s of front end. Bun takes 1.3 s and tsrs 2.3 s. The model ignores imbalance and the
sequential last round, so treat it as an upper bound on the gain, about 2x over the best shipping tool. The gain grows
with duplication. Effect, zod and MUI-style projects gain the most. vscode, where duplication is about 11%, gains
little.

Memory should follow Bun's curve, about 1 GiB flat on t3code, against tsrs's 5 GiB at 64 threads.

## Where C++20 and oneTBB fit

What C++20 gives this design:

- Arenas, compressed pointers and write-once tables without fighting aliasing rules. `std::pmr` resources, or a small
  custom arena, do the job.
- `std::atomic_ref` and `std::atomic<T>::wait` for write-once cells and commit numbers. Concepts keep generic table
  code readable.
- Coroutines look tempting for suspending a query that hits an unfinished entry. They are probably a trap here. The
  checker recurses deeply (Bun records up to 1.1 MB of stack), and stackless coroutines would have to color every
  function on the path.

What oneTBB gives:

- `parallel_for` and `flow::graph` for the load, parse and bind pipeline. That phase is small, as shown above.
- A work-stealing scheduler for check tasks, with `task_group` for discard-and-recheck and `task_arena` to isolate
  concurrent programs in a language server or `-b` build. Composability is TBB's real advantage. A language server that
  runs a checker, a linter and emit at once should not oversubscribe the machine.
- `enumerable_thread_specific` for per-thread arenas and stores.
- `concurrent_hash_map` is the wrong tool for the hot tables. Bun's dense write-once arrays avoid hashing entirely.

The scheduling is the easy 10%. The hard 90% is the rule set that makes speculative results safe to share: the
first-writer-wins tables, snapshots by commit number, cycle and limit trust rules, and the deterministic last round.
That rule set is language-neutral, and Bun's comments document it well.

## Risks

- Effort. tsrs's checker crate alone is 110k lines of Rust, out of 658k for the whole port. ts-rust reports ~$24k of agent tokens for a port that reached parity.
  A redesign like Bun's costs more, because each data-model change has to be validated against Go's output on 13.7k
  conformance configurations and real projects.
- The compatibility infrastructure is the moat. Oracle tools, baseline runners, real-project gates and a monthly upstream
  catch-up process are most of what tsrs and ts-rust built. Any new project needs the same before its speed numbers
  mean anything.
- Merging is already happening. Cloudflare says it is working with Theo Browne to merge tsc-rs into tsrs. Bun has its
  own team. A fourth implementation needs a clear edge, and "C++" alone is not one.
- Upstream speedups shrink the target. TypeScript 7.1 beta is up to 2.5x faster than 7.0, partly from tsrs patches.

## Possible next steps

1. Profile Bun's single-thread gap against tsrs on the same files with `perf`. If it is mostly engineering, the
   cheapest path to the combined result may be contributing to Bun.
2. If a new implementation is worth it, prototype the core risk first. Build a hash-consed type store with write-once
   dense tables and Bun's commit protocol in C++20 with TBB. Drive it with a synthetic workload shaped like
   t3code's duplication and measure per-thread overhead against a private-store baseline.
3. Port a vertical slice (scanner, parser, binder) mechanically from Go with byte-identical AST gates, as
   kartikkabadi/typescript-cpp did, to stand up the oracle infrastructure early.

## Sources

- [pingdotgg/ts-rust](https://github.com/pingdotgg/ts-rust), README and `docs/`
- [oxc-project/tsrs](https://github.com/oxc-project/tsrs): `docs/PORTING.md`, `docs/RUST.md`, `bench/RESULTS.md`, and
  `notes/` (perf-checker-scaling, mem-per-checker-duplication, perf-shared-checker, spike-shared-graph,
  design-shared-type-layer, fix-arena-recycle-uaf)
- [Cloudflare: TypeScript Rust port](https://blog.cloudflare.com/typescript-rust-port/)
- [oven-sh/bun](https://github.com/oven-sh/bun) `src/sema`, and PRs
  [#44807](https://github.com/oven-sh/bun/pull/44807), [#45217](https://github.com/oven-sh/bun/pull/45217),
  [#45595](https://github.com/oven-sh/bun/pull/45595), [#46383](https://github.com/oven-sh/bun/pull/46383)
- [Bun `bun check` docs](https://bun.com/docs/runtime/check.md)
- [John Rysana's C++ port announcement](https://x.com/jrysana/status/2107568601662439709)
- [kartikkabadi/typescript-cpp PR #1](https://github.com/kartikkabadi/typescript-cpp/pull/1)

## tspp measurements

### Project checks, 2026-12-07

Release build of tspp at `34178f03` (TypeScript 7.1.1-rc), against tsgo 7.1.0-beta. Each process had 1 or 16
CPUs available on a shared machine. This tspp revision loads files in parallel and checks them with one semantic
checker. Both tspp checks reached unported code and exited with status 5. Error counts were the same at both
thread counts.

| Project | tspp wall s, 1 / 16 | tsgo wall s, 1 / 16 | tspp / tsgo errors |
| --- | ---: | ---: | ---: |
| vscode `src` | 39.61 / 34.07 | 49.46 / 8.10 | 1,000 / 371 |
| t3code `apps/server` | 13.90 / 11.28 | 29.66 / 11.57 | 734 / 6 |

`bench/dashboard.sh` also measures tsrs, ts-rust and Bun, and times tspp and tsgo separately with
`--listFilesOnly`. The dashboard reads each round from `$XDG_DATA_HOME/tspp-bench/history.jsonl`
(default `~/.local/share/tspp-bench/history.jsonl`).

### Scanner (M1a), 2026-12-05

Release preset (Clang 21, `-O3`, ThinLTO, no PGO), on the same 128-core host with a load average near 40 from
other work. Single runs; treat differences under 10% as noise.

`scanner_bench` (Google Benchmark, one thread, text already in memory):

| Input | Size | Throughput |
| --- | ---: | ---: |
| `lib.dom.d.ts` | 2.4 MB | 778 MiB/s |
| `manyConstExports.ts` (largest corpus file) | 154 KB | 258 MiB/s |

`tspp-dump scan-tree` scans every `.ts`/`.tsx`/`.js` file under a directory with `tbb::parallel_for_each`, each file
memory-mapped. These are warm-cache runs, so the time includes `mmap`, page faults and `munmap`:

| Tree | Files | Bytes | 1 thread | 16 threads | 64 threads |
| --- | ---: | ---: | ---: | ---: | ---: |
| vscode `src` | 9,641 | 134 MB | 0.50 s | 0.10 s | 0.11 s |
| vscode `node_modules` | 25,660 | 312 MB | 1.19 s | 0.23 s | 0.29 s |

Scanning scales to about 16 threads and then gets slightly slower. A likely cause, not yet profiled: each `munmap`
flushes the TLB of every core running the process. tsrs measured the same cost when it returns memory at 32
checkers (`notes/mem-leaf-regions-32.md`). The front end loads each file once, so M2 should map files once per
program and unmap them together at exit.

Correctness: on the 13,203 compiler and conformance test files and on 94,627 `.ts`/`.tsx`/`.js`/`.mts`/`.cts`
files from vscode and t3code (sources and `node_modules`), the token streams match tsgo's byte for byte. The
comparison covers five modes: `Scan` with and without trivia (plus rescans of `/`, `}` and `>`), `ScanJsxToken`,
`ScanJSDocToken` and `ScanJSDocCommentTextToken`.

### Parser (M1b), 2026-12-05

Release preset, same host, load average near 35 from other work; single runs. `tspp-dump parse-tree` parses every
`.ts`/`.tsx`/`.js` file under a directory with `tbb::parallel_for_each`, each file memory-mapped, every worker on a
1 GiB stack (Go's limit):

| Tree | Files | Bytes | Nodes | 1 thread | 16 threads | 64 threads |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| vscode `src` | 9,641 | 134 MB | 16.9M | 1.79 s | 0.148 s | 0.148 s |

For context, `--extendedDiagnostics` on `src/tsconfig.json` (10,427 program files, including lib and `node_modules`
declarations, with file reads and module resolution) reports Parse time 5.56 s for tsgo 7.1.0-beta with
`--singleThreaded`, 0.42 s for tsgo with default concurrency, and 0.15 s for tsrs. The file sets and what each
counts differ, so these are not a head-to-head comparison; M2's program loader will give one.

The arena holds 1.14 GB after parsing the 134 MB, 8.5 bytes per source byte, or 68 bytes per node. That includes
nodes created by speculative parses that were rewound; how much of it is garbage is not measured yet.

Correctness: every unit of the compiler and conformance tests, split into files by tsgo's test runner (18,145
units), and 131,555 `.ts`/`.tsx`/`.js`/`.json` files from vscode and t3code (sources and `node_modules`) produce the
same AST and parse results as tsgo: every node with its kind, range, flags and every schema member, its real parent,
eagerly parsed JSDoc, diagnostics, imports, pragmas, references and module indicators. Both the Clang build and the
GCC build with ASan and UBSan pass.

### Binder (M2a), 2026-12-05

Release preset, same host, load average near 18; single runs. `tspp-dump parse-tree --bind` parses and binds every
file:

| vscode `src` (9,641 files, 134 MB) | 1 thread | 16 threads | 64 threads | Arena |
| --- | ---: | ---: | ---: | ---: |
| Parse | 1.57 s | 0.114 s | 0.120 s | 1.28 GB |
| Parse and bind | 2.18 s | 0.156 s | 0.117 s | 1.63 GB |

Binding costs about 40% of parse time on one thread. Nodes now carry Go's 8-byte id (assigned on first
`getNodeId`), which is most of the arena growth since M1b (16.9M nodes); the dense per-file ids in the design would
remove it.

Correctness: on the same 18,145 corpus units and 131,555 vscode and t3code files, the bound file matches tsgo: every
node's symbol, local symbol, locals table and flow nodes, every symbol's flags, name, parent, declarations, members
and exports, every flow node's flags, node and antecedents, and the binder diagnostics. Clang and GCC with ASan and
UBSan both pass.

### Program loader (M2b), 2026-12-05

Release preset, same host, load average near 26; `/usr/bin/time` over three runs (two for one thread), median shown.
`tsc -p src/tsconfig.json --listFilesOnly` in vscode (10,427 program files: libs, sources and `node_modules`
declarations), against the tsgo 7.1.0-beta binary in `bench/node_modules`:

| | Default threads | `--singleThreaded` | Peak RSS (default) |
| --- | ---: | ---: | ---: |
| tspp | 0.74 s | 3.05 s | 3.29 GB |
| tsgo | 0.92 s | 6.16 s | 2.37 GB |

The runs do not do the same work: with `--listFilesOnly` tsgo also binds every file (its bind diagnostics are
dropped), which tspp skips. tspp holds more memory, which fits the arena growth measured for the binder above.

### Allocator and program-loader tuning, 2026-12-06

Release preset (Clang 21, `-O3`, ThinLTO, no PGO), 16-core `systemd-run` quota (`CPUQuota=1600%`), `/usr/bin/time`
medians over 3 runs (2 for `--singleThreaded`). Profiled with `bench/profile.sh` (`cpu` + `syscall`), which traced
the initial M2b baseline's 51,841 `mprotect` syscalls and ~25% allocator CPU to `MI_OVERRIDE=OFF` leaving STL
containers on glibc `malloc`, per-file `DefaultResolver` reconstruction inside `loadSourceFileMetaData`,
`std::unordered_map` deep copies and `std::_Hash_bytes` across `SyncMap`/`ModeAwareCache`/`ProcessedFiles`, and
unaligned 64 KiB minimum `Arena` chunks.

Changes: static `mimalloc-obj` global override (`MI_OVERRIDE=ON`, `TSPP_ALLOCATOR` option defaulting to `mimalloc` on
non-ASan builds and `system` on ASan), `Arena` sized from source length using standard aligned `operator new`/`delete`,
cache-line-padded `SyncMap` and `ModeAwareCache`/`ProcessedFiles` on `ankerl::unordered_dense` with wyhash, sharded
`packagejson::InfoCache`, `loadSourceFileMetaData` reusing `FileLoader::resolver`, and `FilesParser` `loadOrEmplace` +
`std::move`:

| Workload (`--listFilesOnly`) | Before (M2b) | After (`mimalloc v3.6.1`) | Speedup |
| --- | ---: | ---: | ---: |
| vscode `src` (10,427 files, 16-core) | 0.94 s (user 3.53 s, sys 0.88 s, 2.60 GiB) | 0.44 s (user 2.46 s, sys 0.52 s, 2.48 GiB) | 2.14x |
| vscode `src` (`--singleThreaded`) | 3.49 s (user 2.85 s, sys 0.64 s, 2.54 GiB) | 2.35 s (user 2.05 s, sys 0.30 s, 2.19 GiB) | 1.49x |
| t3code `apps/server` (16-core) | 0.33 s (user 1.31 s, sys 0.35 s, 0.88 GiB) | 0.18 s (user 0.99 s, sys 0.26 s, 1.09 GiB) | 1.83x |

Syscalls on vscode `src` (`strace -f -c`): `mprotect` dropped from 51,841 to 7, `futex` from 15,003 to 4,109, and
total syscalls from 165,381 to 101,959 (vs tsgo's 177,641).

Head-to-head allocator comparison on the same post-tuning release binary (`-DTSPP_ALLOCATOR=system` with `LD_PRELOAD`
for `jemalloc` and `tbbmalloc_proxy`; medians of 3 runs, 2 for `--singleThreaded`):

| Allocator | vscode 16-core | vscode 1-thread | t3code 16-core | parse+bind 16t (`vscode/src`) |
| --- | ---: | ---: | ---: | ---: |
| `mimalloc v3.6.1` (default, THP) | 0.43 s / 2.46 GiB / 3.1k minflt | 2.35 s / 2.19 GiB | 0.18 s / 1.09 GiB | 0.24 s / 231 MiB |
| `jemalloc` (`thp:always`) | 0.44 s / 2.19 GiB / 21.5k minflt | n/a | 0.19 s / 0.77 GiB | n/a |
| `jemalloc` (default, 4 KiB) | 0.70 s / 1.66 GiB / 441k minflt | 3.51 s / 1.67 GiB | 0.28 s / 0.55 GiB | 0.24 s / 98 MiB |
| `mimalloc v3.6.1` (`ALLOW_THP=0`) | 0.73 s / 1.64 GiB / 438k minflt | n/a | 0.28 s / 0.55 GiB | n/a |
| `tbbmalloc_proxy` (oneTBB 2023.2) | 0.76 s / 1.68 GiB / 449k minflt | 3.83 s / 1.69 GiB | 0.31 s / 0.55 GiB | 0.28 s / 160 MiB |
| `glibc` | 0.83 s / 1.62 GiB / 430k minflt | 3.74 s / 1.63 GiB | 0.37 s / 0.53 GiB | 0.24 s / 41 MiB |

Transparent huge pages account for most of the gap between default `mimalloc` (0.43 s) and default `jemalloc` (0.70 s)
or `tbbmalloc` (0.76 s), at the cost of ~0.8 GiB of 2 MiB THP padding on vscode. With THP enabled on both, `mimalloc`
still edges out `jemalloc` on wall and user time and builds cleanly from source across platforms via `FetchContent`.

Correctness: on 13,777 programs, the program matches tsgo. That covers every compiler and conformance test, built from
its own tsconfig or from its option directives with the test runner's root files and `@link` symlinks, plus every
tsconfig and jsconfig in vscode and t3code. The comparison covers the file order, each file's module format and
package.json scope, every module and type reference resolution, the syntactic diagnostics, and the
`--traceResolution` output. Traced programs are built single-threaded on both sides, because which trace says a
package.json was cached depends on task order. Clang and GCC with ASan and UBSan both pass.

### Checker cache hashes, 2026-12-07

The inference and active-mapper caches use keys that contain raw type IDs. For an active mapper without an alias,
only the low 32 bits vary. For union pairs with the same alias and reduction, the high bits of the old hash
depended only on the first type ID. The dense map uses the high bits to choose where to start probing. Mixing the
combined key with `ankerl::unordered_dense::hash<uint64_t>` spreads these lookups across the table.

Both builds used the Clang 21 release preset (`-O3`, ThinLTO) at `0c96fe89f64c`. The second included both hash
changes. The table gives median wall times and ranges over four runs per build. The runs alternated which build
went first in each pair, on the same 16 physical cores with `CPUQuota=1600%` on a shared Threadripper PRO 5995WX.

| Workload | Before, s (range) | After, s (range) |
| --- | ---: | ---: |
| VS Code `src` diagnostics (10,427 files) | 28.94 (28.07–30.24) | 12.89 (12.69–13.26) |
| t3code `apps/server` diagnostics (2,948 files) | 8.57 (8.54–9.69) | 8.22 (8.05–8.32) |
| Compiler and conformance runner | 5.79 (5.24–6.26) | 5.65 (5.00–6.04) |

The project driver loaded each tsconfig and bound its files before timing `getSemanticDiagnostics(nullptr)` and
`getGlobalDiagnostics()` together. VS Code (`9cf0128b9822`) produced 1,000 diagnostics and t3code (`9bd1d8009a6b`)
produced 734. Their diagnostic output matched byte for byte across all runs.

The corpus timing covers the whole `tspp-conformance --failures <file>` process. Wall-time ranges overlap on this
workload. Median user CPU time fell from 41.98 s to 37.98 s. The result lines and failure details matched byte for
byte, with all 11,363 listed configurations passing, 2,703 blocked by unported checker functions and 1,773 skipped.

### Whole-program check against tsrs and tsgo, 2026-12-07

`tspp --extendedDiagnostics` now reports Go's statistics table, so phase times and type counts compare directly
with tsgo and tsrs. Each tool checked VS Code `src/tsconfig.json` (`9cf0128b9822`, 10,427 files) with
`--noEmit --singleThreaded --checkers 1`, pinned to one core of the shared Threadripper PRO 5995WX (load average
7–18), three runs each in rotation. tspp was the Clang 21 release preset at `3c206170e4b0`. The table gives
medians.

| Tool | Wall, s | Parse, s | Bind, s | Check, s | Types | Instantiations | Peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| tspp | 15.87 | 2.09 | 0.71 | 12.79 | 2,542,909 | 3,384,547 | 4.66 GB |
| tsrs 7.1.0-beta.tsrs9 | 12.08 | 1.30 | 0.60 | 10.05 | 2,246,120 | 3,211,356 | 2.11 GB |
| tsgo 7.1.0-beta | 48.24 | 5.38 | 1.73 | 33.19 | 2,547,474¹ | 3,390,724¹ | 4.95 GB |

¹ From tsgo at the pin, which has the counts of a faithful port to compare against: tspp's differ from it by under
0.2%.

All three report the same 359 diagnostics. tspp's output matches `tsgo --singleThreaded` at the pin byte for byte,
elaborations included; tsgo's default multi-checker run reports 12 more, from the order in which its checkers
resolve types. tspp is 3.0x faster than tsgo and 1.31x slower than tsrs. tsrs creates 12% fewer types and 5% fewer
instantiations than tsgo, so part of its lead in check time is algorithmic; its parse and program load are 0.8 s
faster, and it holds less than half the memory.

### Profile-guided and BOLT build, 2026-12-07

tsrs's published numbers come from its profile-guided build with BOLT on Linux (notes/perf-pgo.md in tsrs: PGO cuts
its CPU time by 7–14%), so the table above compared tsrs's optimized release with tspp's plain one.
`scripts/pgo.sh` builds the same kind of binary for tspp: Clang 21 at `-O3` with ThinLTO from the profile of an
instrumented build, then BOLT's code layout from the profile of an instrumented copy of that binary. Both profiles
came from the conformance suite (PGO only) and t3code's `apps/server/tsconfig.json`; VS Code, which neither profile
saw, was checked as above (`--noEmit --singleThreaded --checkers 1`, one core, five runs in rotation, load average
9–33) at `7138ee7`. The table gives medians.

| Build | Wall, s | User, s | Parse, s | Bind, s | Check, s | Peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| tspp, Clang 21 release preset | 15.57 | 15.15 | 2.10 | 0.70 | 12.46 | 4.66 GB |
| tspp, PGO | 12.80 | 12.33 | 1.93 | 0.58 | 9.85 | 4.66 GB |
| tspp, PGO and BOLT (`scripts/pgo.sh`) | 11.60 | 11.19 | 1.87 | 0.59 | 8.85 | 4.67 GB |
| tsrs 7.1.0-beta.tsrs9 | 12.20 | 11.63 | 1.36 | 0.60 | 10.10 | 2.11 GB |

All outputs are byte for byte the same. With both profiles tspp checks VS Code 5% faster than tsrs, 12% faster in
the check phase; it still parses 0.5 s slower and holds more than twice the memory. GCC 15's PGO was tried first and
took only 12% off (14.7 s against Clang's 12.9 s in the same rotation), because its profile tools ship with the
compiler; Clang's need llvm-profdata and llvm-bolt.

Cachegrind (simulated caches, same VS Code check) shows where the rest of the gap was before BOLT: tspp's GCC PGO
build executed 81.4G instructions against tsrs's 78.4G (+4%), but made 33.2G data references against 26.6G (+25%)
and 126M last-level cache misses against 78M (+62%), most of them writes of newly allocated memory, spread over
every allocation site. A smaller footprint, not fewer instructions, is the remaining lever.

#### Training on the shared store, 2026-12-23

With 16 threads the plain release build checks VS Code slightly faster with
the threaded store than with the default pool, but the PGO + BOLT build was
slower with the store. `scripts/pgo.sh` trained only the default mode, so the
compiler and BOLT treated the store's own code as cold. The script now also
trains on the conformance suite and the given projects with the store.

I built `fc00fd1` with both versions of the script, training on the
conformance suite and the TypeScript compiler. These are medians of 12 runs
with 16 threads.

| Project | Mode | User instructions, old → new | Instruction-cache misses, old → new |
| --- | --- | ---: | ---: |
| VS Code | store | 98.5B → 93.8B | 200M → 130M |
| VS Code | pool | 93.1B → 93.3B | 159M → 138M |
| t3code server | store | 48.4B → 46.0B | 66M → 49M |
| t3code server | pool | 105.8B → 106.8B | 111M → 106M |

On VS Code the store ran 6% more instructions than the pool before and 0.5%
more now. Peak memory and output did not change.

A second build with the new script gave the same instruction counts to within
0.2%. The host was busier then, and the store's cache misses fell by only 5–7%.

Elapsed times at 16 threads varied too much to compare, because other jobs
kept the host busy. With four threads on the four idlest cores, the store
took less time with the new training in 11 of 14 pairs on VS Code (median
8.10 → 7.08 s) and 12 of 14 on t3code (3.53 → 3.12 s). The direction is
clear, but the size of the gain needs a quiet host.

### Checker pool, 2026-12-08

tspp now checks on a pool of checkers, ported from tsgo's `compiler/checkerpool.go`: four by default, with files
assigned to checkers by the same weighted partition of the import graph. With N checkers its diagnostics match tsgo's
at the pin with N checkers byte for byte, on VS Code `src` and t3code `apps/server` at 1, 4 and 16 checkers
(`tools/oracle/run-check.sh`, now in the gate). This gives tspp the parallelism tsgo has by default, and gives M4 a
real private-checker baseline to beat.

Each tool checked each project with `--noEmit --incremental false --checkers N` (Bun: `--threads=N`), pinned to 32
cores of the Threadripper PRO 5995WX (cores 96–127, otherwise idle), three rounds in rotated order; medians, with CPU
as user plus system time. tspp was the plain Clang 21 release preset at `7ec299f`, **without** the PGO and BOLT
build above, which took 25% off its single-threaded VS Code check: the LLVM profile tools were not installed for
this run. tsgo was built at the pin; tsrs was 7.1.0-beta.tsrs9 and Bun 1.4.5.

VS Code `src`, wall s (CPU s, peak RSS GB):

| Threads | tspp | tsgo (pin) | tsrs | Bun |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 12.81 (15.7, 5.1) | 22.45 (37.7, 3.7) | 9.64 (12.0, 2.0) | 17.31 (17.5, 1.5) |
| 4 | 4.80 (17.4, 5.6) | 8.01 (41.8, 4.2) | 3.24 (13.3, 2.3) | 4.66 (18.4, 1.6) |
| 8 | 3.38 (19.1, 5.9) | 5.43 (44.6, 4.6) | 2.12 (14.5, 2.5) | 2.69 (20.6, 1.7) |
| 16 | 2.64 (21.1, 6.5) | 4.33 (53.7, 5.2) | 1.59 (16.4, 2.8) | 1.52 (22.0, 1.9) |

t3code `apps/server`:

| Threads | tspp | tsgo (pin) | tsrs | Bun |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 7.70 (9.0, 2.8) | 11.81 (18.3, 1.7) | 4.93 (5.8, 1.1) | 7.66 (7.7, 0.8) |
| 4 | 5.33 (14.8, 4.0) | 7.88 (29.8, 2.6) | 2.92 (10.0, 1.8) | 2.32 (9.0, 0.9) |
| 8 | 4.68 (23.2, 5.3) | 6.60 (43.4, 3.8) | 2.48 (13.5, 2.3) | 1.51 (11.4, 0.9) |
| 16 | 4.16 (24.5, 6.0) | 6.23 (51.3, 4.3) | 2.16 (16.5, 2.8) | 1.26 (14.9, 1.0) |

tspp's pool is 1.4–1.75x faster than tsgo's at every count and holds more memory. It trails tsrs by 1.3–1.9x and,
at 16 threads, Bun by 1.7x on VS Code and 3.3x on t3code. Three gaps, in the order they bound the result:

- **Per-thread speed.** At one checker tsrs is 1.33x faster on VS Code and 1.56x on t3code. Before this run tsrs was
  measured single-threaded on one core (12.1 s), so `--checkers 1` with parallel parsing on 32 cores (9.6 s)
  favors it more than the earlier comparison suggested. The PGO and BOLT build is needed before concluding.
- **Duplicated work.** tspp's CPU grows 1.35x from 1 to 16 checkers on VS Code and 2.7x on t3code; Bun's grows 1.26x
  and 1.93x while sharing results between threads. On t3code, where checkers rebuild the same library and
  framework types, this is the shared store's case.
- **Memory.** tspp holds 2.1–2.5x the peak RSS of tsrs and grows with each checker's private caches.

### Checker pool with PGO and BOLT, 2026-12-08

The same comparison with tspp built by `scripts/pgo.sh` at `1ef0c1a`, next to the plain release preset at the same
commit. The profiles came from the conformance suite and t3code's `apps/server`, so t3code is the profiles' own
training input and VS Code is not. Same flags, cores 96–127, three rounds in rotated order, medians. The machine was
busier than for the previous section (tsrs took 10.87 s at one thread here against 9.64 s there), so compare numbers
within a section only. Wall s (CPU s, peak RSS GB):

VS Code `src`:

| Threads | tspp, PGO and BOLT | tspp, release | tsrs | Bun |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 10.15 (12.9, 5.3) | 14.55 (17.8, 5.3) | 10.87 (13.1, 2.1) | 18.93 (19.1, 1.6) |
| 4 | 3.89 (14.0, 5.8) | 5.15 (18.2, 5.8) | 3.30 (13.5, 2.4) | 5.03 (19.8, 1.7) |
| 8 | 2.71 (14.7, 6.2) | 3.47 (19.6, 6.2) | 2.09 (14.6, 2.6) | 2.70 (20.6, 1.8) |
| 16 | 2.17 (16.4, 6.9) | 2.73 (21.8, 6.9) | 1.48 (16.4, 2.9) | 1.52 (21.9, 2.0) |

t3code `apps/server`:

| Threads | tspp, PGO and BOLT | tspp, release | tsrs | Bun |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 5.56 (6.8, 3.0) | 8.25 (9.7, 3.0) | 5.05 (5.9, 1.1) | 7.94 (7.9, 0.9) |
| 4 | 4.01 (11.5, 4.1) | 5.66 (15.8, 4.2) | 3.03 (10.4, 1.9) | 2.55 (10.0, 0.9) |
| 8 | 3.57 (17.7, 5.6) | 4.84 (23.9, 5.6) | 2.44 (13.5, 2.4) | 1.45 (10.8, 1.0) |
| 16 | 3.14 (18.6, 6.2) | 4.36 (25.3, 6.3) | 2.14 (16.6, 2.9) | 1.28 (15.0, 1.1) |

With profiles, one checker is 7% faster than tsrs on VS Code and 10% slower on t3code, so per-thread speed is no
longer the main gap. The tools do not report identical diagnostics (tsrs reports 371 errors on VS Code against
tspp's and Bun's 359; Bun reports 5 on t3code against 6), so they do not do exactly the same work.

Where the 16-checker time goes on VS Code, from `--extendedDiagnostics` of the PGO build (two runs, cores 64–95):
parse 0.20 s, bind 0.57 s, check 1.18 s; total 2.02 s against 2.33 s wall. A timed release build attributes the
difference: computing the statistics that `--extendedDiagnostics` prints takes about 0.1 s, freeing the program 0.1 s,
and the rest of process exit 0.04 s. Three causes stand out:

- **Binding is serial.** `Program::bindSourceFiles` binds the files one after another; tsgo's `bindSourceFiles` queues
  one task per file. At one thread the bind is 0.6 s of a 10 s run; at 16 it is a quarter of the run.
- **Teardown.** Freeing the program's memory at exit takes 0.1 s. tsgo exits without freeing.
- **Balance.** A temporary probe in the release build timed each checker: at 16 checkers their check times range from
  0.91 to 1.59 s around a mean of 1.07 s, so the slowest checker finishes 0.4 s after the next one. Perfect balance
  would save at most the 0.5 s between the slowest checker and the mean.

On t3code the same probe shows imbalance and duplication together, and a floor under both:

- **Balance and duplication.** At 16 checkers the checkers' times range from 0.24 to 4.12 s around a mean of 1.59 s,
  and the slowest checker bounds the run. The partition puts the generated files that import
  `packages/effect-codex-app-server/src/_generated/schema.gen.ts` on other checkers than that file. On one checker
  `meta.gen.ts` and `namespaces.gen.ts` reuse its types and take under 0.15 s each; at 16 checkers they take 1.66 and
  1.59 s, rebuilding those types. `theme.test.ts` creates 317k types and takes 1.3 s on its own checker.
- **One file is the floor.** `schema.gen.ts` itself takes 2.3 s in the release build whichever checker it lands on.
  With duplication and imbalance removed, no assignment of whole files to threads finishes before that file does.
  (Correction: the next section finds the file's cost was a quadratic flow walk, which tsrs and Bun avoid. Bun
  checks whole files per thread; it does not split them.)

Peak memory on VS Code with one checker, from the same probe (transparent huge pages off, peak RSS 3.94 GB):

| Component | Size |
| --- | ---: |
| Source text | 0.15 GB |
| Syntax trees (17.5M nodes, 76 bytes each; identifiers alone 6.1M nodes, 0.42 GB) | 1.32 GB |
| Binder data, in the files' arenas | 0.37 GB |
| Checker arena (2.54M types; largest: symbol arrays 144 MB, value symbol links 137 MB, object types 101 MB) | 1.38 GB |
| Everything else: touched parts of the arenas' unused chunk tails (0.50 GB reserved), allocator overhead, other heap | 0.72 GB |

With transparent huge pages on, the default, the unused chunk tails and the allocator's freed pages become resident:
the probe's peak grows by 1.2 GB after parsing and by 1.5 GB at the end. Huge pages also take 17% off the wall time
(PGO build, one checker, three alternating runs each: 10.1 s against 12.1 s), so turning them off is not the fix.
The checker arena is spread over many record kinds; the largest is a tenth of it. tsrs holds 2.1 GB in all, less
than tspp's syntax trees and checker data alone, so matching it needs smaller records as well as less waste. This
breakdown is for one checker; at 16 checkers peak RSS grows from 5.3 to 6.9 GB with each checker's private data.

What this means for the next steps:
- Binding in parallel, as tsgo does, and skipping the teardown at exit are small changes that remove about 0.6 s
  from VS Code at 16 checkers.
- Sharing results between checkers (M4) addresses t3code's duplication.
- Dynamic assignment of files to threads would fix balance. But it changes which checker sees which file, and with
  it the diagnostics that depend on check order.

### Flow walks past unrelated declarations, 2026-12-08

Checked on its own, t3code's `packages/effect-codex-app-server/src/_generated/schema.gen.ts` (2.3 MB, 2,328
`export const x = Schema.Struct(...)` declarations) took tspp's PGO build 1.6 s to check, tsrs 0.55 s, Bun 0.67 s and
tsgo 2.6 s. A profile put 61% of tspp's time in `isMatchingReference`, called from the flow walk. Each reference to
`Schema` walked back past every earlier declaration, so n references after n declarations take n * n steps. Bun's
checker indexes the straight runs of its flow graph to skip nodes that leave a reference alone
(`skip_unrelated_nodes` in its `src/sema/check/flow.rs`); tsgo has no such index.

tspp now indexes runs of plain declarations and calls, and a long walk jumps to the nearest earlier node that can
matter: a declaration named like an identifier in the reference's access chain, or a call whose effects are not
known to be none. Every node passed would have returned nothing without computing anything, so diagnostics are
unchanged. Release preset, wall s, medians of alternating runs (5 rounds; VS Code 3) on cores 96–127:

| Check | Before | After |
| --- | ---: | ---: |
| `schema.gen.ts` alone, one checker | 2.47 | 0.66 |
| t3code `apps/server`, one checker | 8.55 | 6.61 |
| t3code `apps/server`, 16 checkers | 4.02 | 2.68 |
| VS Code `src`, one checker | 13.90 | 13.60 |
| VS Code `src`, 16 checkers | 1.97 | 1.92 |

The file now checks about as fast as in tsrs and Bun, and t3code at 16 checkers loses a third of its wall time.

### Checker pool: per-checker time at `129d478`, 2026-12-08

What the pool leaves for M4, measured with a temporary probe that timed each checker's share of the check and summed
its type count. Release preset with the probe compiled in, `--noEmit --incremental false --checkers N`, cores 96-127
(load average about 66 from other work), three rounds, medians. Wall time includes parsing, binding and exit; check
times are each checker's time in its group of files.

| Project | Checkers | Wall, s | Slowest checker, s | Mean, s | Total check, s | Types |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| VS Code `src` | 1 | 13.89 | 13.54 | 13.54 | 13.54 | 2.54M |
| VS Code `src` | 16 | 2.12 | 1.73 | 1.22 | 19.5 | 4.38M |
| t3code `apps/server` | 1 | 6.40 | 6.25 | 6.25 | 6.25 | 1.43M |
| t3code `apps/server` | 16 | 2.64 | 2.48 | 1.16 | 18.5 | 5.17M |

At 16 checkers:
- **VS Code:** the checkers spend 1.44x the single checker's check time and create 1.72x its types. The slowest
  checker finishes 0.5 s after the mean, against 0.85 s for a perfect split of the single checker's work.
- **t3code:** the checkers spend 3.0x the check time and create 3.6x the types. The slowest checker finishes 1.3 s
  after the mean, against 0.39 s for a perfect split.

The M4 design (`docs/design/parallel-checker.md`) starts from these numbers. In the
dashboard round at the same commit (16 cores), Bun checked t3code in 1.30 s and VS Code in 1.62 s, against tspp's
2.94 s and 2.22 s.

### Binding each file after parsing it, 2026-12-08

tsgo parses every file, then binds them all in a second pass, after each tree has left the cache. On t3code's
single-threaded front end, cachegrind put 34% of last-level read misses in `Binder::bind`. tspp now binds each file
on the thread that parsed it, once the file's imports are queued, so no imported file waits on the bind. Release
preset, wall s, medians of 5 alternating runs against `main`, cores 96-127:

| Project | Checkers | Before | After |
| --- | ---: | ---: | ---: |
| VS Code `src` | 1 | 13.44 | 12.66 |
| VS Code `src` | 16 | 1.95 | 1.92 |
| t3code `apps/server` | 1 | 6.52 | 6.54 |
| t3code `apps/server` | 16 | 2.78 | 2.72 |

Parse plus bind alone, on one core, took 2.40 s before and 2.26 s after on VS Code. The one-checker VS Code rows vary
by up to 1.5 s between rounds, so the measured gain is the front end's.

### M4 step 0, part 1: order-dependent events, 2026-12-08

The census (`src/checker/census.hpp`, preset `census`, which the gate compiles) counts, per checked file, the events
whose result depends on the order in which a checker computes things. Each file's check time is recorded with its
counts. Run on cores 64-95 (busy machine) at this PR's head:

```sh
cmake --preset census && cmake --build build/census --target tspp
TSPP_CENSUS_OUT=report.tsv build/census/src/driver/tspp -p src --noEmit --incremental false --pretty false --singleThreaded
tools/census/summarize.py report.tsv --exclude type_id_tie,startup_type_id_tie,symbol_id_tie,nesting_id_test
```

A share is the check time of the files where an event happened at least once, as a fraction of total check time. It
is an upper bound on a serial last round for that event, not its size: serial order charges shared work, such as lib
and imported declarations resolved on demand, to the first file that needs it. No event happened outside a file's
check (`<none>`).

| Event | VS Code `src` | t3code `apps/server` |
| --- | ---: | ---: |
| `compareTypes` id tie, at least one type made while checking | 79.4% (362,326) | 84.3% (34,976) |
| `compareTypes` id tie between types made before the first file | 38.6% (26,311) | 75.8% (6,802) |
| `isDeeplyNestedType` with enough matches that the id test decided | 64.8% (137,202) | 96.5% (88,685) |
| `compareSymbols` id tie | 0.0% (2) | 0 |
| Resolution cycles, any caller of `findResolutionCycleStartIndex` | 3.2% (284) | 1.6% (47) |
| `getResolvedSignature` kept an inner resolution's result | 2.7% (54) | 31.2% (750) |
| Variance computation found in progress | 0.8% (44) | 0.7% (3) |
| `checkNodeDeferred` into another file | 0.8% (1,924) | 0.7% (332) |
| Limits (instantiation, tail recursion, conditional depth, type size, relation complexity, overflow replay, relation depth, flow depth), default-type cycles | 0 | 0 |
| Any event except the id tests | 6.9% | 32.8% |

The counts are lower bounds for what they cover. Not yet counted:
- check-once flags;
- diagnostics reported into earlier files;
- serialization drops;
- relation results cached under `maybeKeys` assumptions;
- work duplicated across pool checkers, which part 2 measures.

The census ran on the two projects, not yet on the conformance corpus.

**Id ties.** Even without the ties among startup types, whose order no schedule changes, ties between types made
while checking occur in files holding 79-84% of the check time. tsgo keeps a union's members sorted with
`CompareTypes` (`insertType`), and lookups such as `containsType` search them the same way. So creation order
decides union member order and union identity throughout. A last round for every file with such a tie would leave
almost nothing to run in parallel.

**How much output depends on tie-break order.** With `TSPP_ID_TIE_SEED=<n>`, a census build breaks `compareTypes` and
`compareSymbols` ties by a seeded hash of the id instead. `isDeeplyNestedType`'s id test and every cache effect of
creating types in another order are unchanged, so this measures tie-break order, not creation order. Error baselines
only: the conformance runner compares diagnostics, not printed types. Three seeds:
- **Conformance:** 3, 3 and 2 of 14,077 passing configurations change. Every change comes from one of three tests:
  `compiler/destructuringFromUnionSpread.ts`, `compiler/indexedAccessAccessFlagsUnionOrder.ts` (both `checkorder`
  configurations) and `compiler/strictOptionalProperties1.ts`.
- **VS Code `src`:** unchanged under every seed.
- **t3code `apps/server`:** a diagnostic is added under one seed of three. A full reversal of the tie-break added
  one too, a failed assignability check in `GitLabCli.ts`.

Tie-break order rarely reaches diagnostics, but where it does it can change a result, not only how a union prints.

**What this settles for M4.**
- Conservative trust is not viable for id ties or for `isDeeplyNestedType`'s id test.
- Step 4 needs an order that does not depend on which task created a type, and a nesting test that does not depend
  on creation ids.
- Any such order differs from tsgo's on cases like the ones above. So goal 1, byte-identical to
  `tsgo --singleThreaded`, needs either an order that reproduces serial creation order wherever it reaches output,
  or an explicit, listed exception. The design must choose before step 4.
- `getResolvedSignature` keeping an inner result is the largest of the rest on t3code (31% of check time) and needs
  its own rule, as Bun's provisional writes provide.

### M4 step 0, part 2: remaining events, pool duplication and Bun-style ordering, 2026-12-09

Part 2 adds the remaining order-dependent events (`check_once_cross_file`, `earlier_file_diagnostic`,
`serialization_drop`, `relation_cut_short`, `relation_unreliable`), keys rows by `(programId, fileName)` so
conformance configurations stay distinct, and measures per-table miss duplication between 1 and 16 pool checkers
(`TSPP_CENSUS_DUP_OUT`). A temporary Step 0 ordering probe (not kept in-tree, since Step 3 builds content and nesting
order directly from immutable hash-consed keys) also measured Bun-style structural content and nesting order across VS
Code, t3code and all 14,077 conformance configurations.

```sh
cmake --preset census && cmake --build build/census --target tspp tspp-conformance
TSPP_CENSUS_OUT=t3code.tsv TSPP_CENSUS_DUP_OUT=t3code-dup-1.tsv build/census/src/driver/tspp -p bench/.work/t3code/apps/server --noEmit --incremental false --pretty false --singleThreaded
TSPP_CENSUS_DUP_OUT=t3code-dup-16.tsv build/census/src/driver/tspp -p bench/.work/t3code/apps/server --noEmit --incremental false --pretty false --checkers 16
TSPP_CENSUS_OUT=conformance.tsv build/census/tools/conformance/tspp-conformance
```

**Remaining order-dependent events and conformance corpus.** Rows are keyed by `(programId, fileName)` so separate
conformance configurations sharing virtual filenames such as `/.src/a.ts` stay distinct while pool checkers within one
program aggregate. Shares are upper bounds (check time of file rows with at least one event divided by total check
time):

| Event | VS Code `src` (9,389 files) | t3code `apps/server` (1,518 files) | Conformance corpus (43,172 file rows) |
| --- | ---: | ---: | ---: |
| `compareTypes` id tie (checked types) | 78.9% (362,326) | 85.4% (34,976) | 34.6% (13,447,756) |
| `compareTypes` id tie (startup types) | 38.9% (26,311) | 76.2% (6,802) | 17.5% (4,780) |
| `isDeeplyNestedType` id test | 63.9% (137,202) | 96.1% (88,685) | 44.1% (588,274) |
| `compareSymbols` id tie | 0.0% (2) | 0 | 0 |
| `getResolvedSignature` kept inner result (`signature_reentry`) | 2.7% (54) | 25.7% (750) | 6.8% (4,173) |
| `expandingFlags == Both` (`relation_cut_short`) | 0.8% (146) | 5.6% (14) | 12.6% (90,360) |
| Relation cached with `ReportsUnreliable`/`Unmeasurable` (`relation_unreliable`) | 1.3% (988) | 10.2% (270) | 27.1% (8,267) |
| Resolution cycles (`resolution_cycle`) | 3.1% (284) | 1.3% (47) | 6.1% (1,461) |
| Variance restart (`variance_restart`) | 0.8% (44) | 0.5% (3) | 19.2% (358) |
| `checkNodeDeferred` into another file (`cross_file_deferral`) | 0.8% (1,924) | 0.7% (332) | 0.0% (10,896) |
| Check-once guard outside first declaring file (`check_once_cross_file`) | 0.0% (7) | 1.1% (3) | 0.4% (1,094) |
| Diagnostic reported into an earlier file (`earlier_file_diagnostic`) | 0.0% (0) | 0.8% (11) | 0.1% (67) |
| Diagnostic dropped at serialization level (`serialization_drop`) | 0.0% (0) | 0.0% (0) | 0.0% (18) |
| Limits (instantiation, conditional depth, type size, relation complexity/overflow/depth, flow depth, default-type cycles) | 0 | 0 | 21.8% max (exercised across corpus) |
| Any event except id tests and `signature_reentry` | 5.8% (150 files) | 14.3% (44 files) | 66.2% (1,725 rows) |
| Any event except id tests, `signature_reentry`, `relation_cut_short`, `relation_unreliable` | 4.7% (106 files) | 4.3% (32 files) | 51.2% (1,385 rows) |

Once id ordering, provisional `signature_reentry` writes, and task-local cut-short/unreliable relations (`relations_of_this_task`)
are handled, the remaining conservative last round covers at most 4.3% of check time on t3code and 4.7% on VS Code.
Meanwhile, the conformance corpus exercises every limit, cycle, check-once, earlier-file diagnostic and serialization
drop path.

**Pool duplication per table (1 checker vs 16 checkers).** For node- and symbol-keyed tables, all 16 checkers share
the same AST `Node*` and bound `Symbol*` pointers, so unique AST keys across checkers and the transient/synthetic
share are exact. For type-, instantiation- and relation-keyed tables, `16c / 1c` gives the total duplication ratio.

t3code `apps/server`:

| Table | 1 checker misses | 16 checkers misses | 16c / 1c | Transient/synth share (1c) | Unique AST keys (16c) | AST dup ratio (16c) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `value_symbol` | 1,019,078 | 3,745,873 | 3.68x | 80.7% | 197,173 | 2.71x |
| `declared_type` | 12,332 | 102,619 | 8.32x | 0.9% | 12,216 | 8.27x |
| `type_alias` | 5,568 | 23,814 | 4.28x | 0.0% | 5,568 | 4.28x |
| `type_node` | 131,273 | 601,073 | 4.58x | 0.0% | 131,273 | 4.58x |
| `expr_type` | 89,146 | 147,114 | 1.65x | 0.0% | 89,128 | 1.65x |
| `resolved_signature` | 238,550 | 455,236 | 1.91x | 0.0% | 238,527 | 1.91x |
| `resolved_symbol` | 841,552 | 1,836,382 | 2.18x | 0.0% | 841,552 | 2.18x |
| `alias_target` | 29,550 | 96,681 | 3.27x | 0.1% | 29,517 | 3.27x |
| `members_and_exports` | 67,597 | 195,741 | 2.90x | 0.1% | 64,917 | 3.00x |
| `variance` | 236 | 2,287 | 9.69x | 4.2% | 226 | 9.61x |
| `structured_members` | 615,810 | 2,316,015 | 3.76x | - | - | - |
| `type_reference` | 510,140 | 2,052,644 | 4.02x | - | - | - |
| `object_instantiation` | 272,063 | 994,996 | 3.66x | - | - | - |
| `type_alias_instantiation` | 3,122 | 17,726 | 5.68x | - | - | - |
| `conditional_instantiation` | 136,594 | 625,603 | 4.58x | - | - | - |
| `union_type` | 113,458 | 382,477 | 3.37x | - | - | - |
| `intersection_type` | 54,077 | 214,011 | 3.96x | - | - | - |
| `cached_type` | 174,532 | 697,901 | 4.00x | - | - | - |
| `relation` | 789,427 | 2,487,683 | 3.15x | - | - | - |
| `signature_instantiation` | 66,995 | 201,400 | 3.01x | - | - | - |

VS Code `src`:

| Table | 1 checker misses | 16 checkers misses | 16c / 1c | Transient/synth share (1c) | Unique AST keys (16c) | AST dup ratio (16c) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `value_symbol` | 1,851,605 | 3,232,142 | 1.75x | 40.4% | 1,102,968 | 1.66x |
| `declared_type` | 48,289 | 209,859 | 4.35x | 0.7% | 47,945 | 4.32x |
| `type_alias` | 5,183 | 19,537 | 3.77x | 0.0% | 5,183 | 3.77x |
| `type_node` | 509,390 | 1,200,466 | 2.36x | 0.0% | 509,400 | 2.36x |
| `expr_type` | 453,264 | 483,760 | 1.07x | 0.0% | 453,244 | 1.07x |
| `resolved_signature` | 1,108,148 | 1,162,041 | 1.05x | 0.0% | 1,107,579 | 1.05x |
| `resolved_symbol` | 4,023,661 | 4,621,481 | 1.15x | 0.0% | 4,023,662 | 1.15x |
| `alias_target` | 185,331 | 317,466 | 1.71x | 0.0% | 185,282 | 1.71x |
| `members_and_exports` | 249,796 | 396,170 | 1.59x | 0.1% | 230,230 | 1.71x |
| `variance` | 1,663 | 5,130 | 3.08x | 1.9% | 1,601 | 3.07x |
| `structured_members` | 772,137 | 1,343,242 | 1.74x | - | - | - |
| `type_reference` | 377,406 | 664,749 | 1.76x | - | - | - |
| `object_instantiation` | 329,010 | 574,201 | 1.75x | - | - | - |
| `type_alias_instantiation` | 4,791 | 14,827 | 3.09x | - | - | - |
| `conditional_instantiation` | 96,168 | 321,886 | 3.35x | - | - | - |
| `union_type` | 218,143 | 416,550 | 1.91x | - | - | - |
| `intersection_type` | 21,704 | 57,892 | 2.67x | - | - | - |
| `cached_type` | 286,164 | 446,718 | 1.56x | - | - | - |
| `relation` | 1,506,492 | 2,100,065 | 1.39x | - | - | - |
| `signature_instantiation` | 86,274 | 131,660 | 1.53x | - | - | - |

Three architectural facts follow from these tables:
- **Transient symbols dominate `value_symbol` on t3code.** 80.7% of 1-checker `value_symbol` misses (and 85.8% at
  16 checkers: 3.21M of 3.75M) are on transient symbols created during member resolution of instantiated generics
  (`structured_members`: 3.76x, `type_reference`: 4.02x, `object_instantiation`: 3.66x, `conditional_instantiation`:
  4.58x, `relation`: 3.15x). Sharing AST-keyed `valueSymbolLinks_` alone misses most of t3code's work; sharing
  resolved type members and interned types eliminates those transient recomputations at the source.
- **Expression tables barely duplicate on VS Code.** `resolved_symbol` (1.15x), `resolved_signature` (1.05x) and
  `expr_type` (1.07x) account for 5.58M of 7.67M AST misses (72.8%) on VS Code while repeating 5-15% across 16
  checkers. Keeping visited-file expression entries task-local (Bun's `KEEPS_VISITED_FILE_LOCAL`) avoids logging
  and committing roughly three-quarters of AST writes on VS Code.
- **Cross-file declaration tables duplicate heavily.** `declared_type` (8.27x on t3code, 4.32x on VS Code),
  `variance` (9.61x / 3.07x), `type_node` (4.58x / 2.36x), `type_alias` (4.28x / 3.77x), `alias_target` (3.27x /
  1.71x), `members_and_exports` (3.00x / 1.71x) and AST `value_symbol` (2.71x / 1.66x) are the node- and
  symbol-keyed tables that pay back sharing.

**Bun-style content and nesting order experiment (temporary Step 0 probe).** Using a temporary Step 0 probe
(removed before merge because Step 3 builds content and nesting order directly from immutable hash-consed keys), we
replaced creation-id tie-breaks in `compareTypes` with structural rank (`height`, `lastSyntax`, `contentHash`, plus
structural comparison on equal ranks) and `isDeeplyNestedType`'s `s->id >= lastTypeId` check with height plus stack
push order (leaving `compareSymbols` unchanged since `symbol_id_tie` is 0 on t3code and the corpus and 2 on VS Code):
- **Tie-break coverage:** the probe resolved 99.5-99.8% of tie-breaks without creation IDs (88 of 53,287 on t3code,
  2,656 of 548,217 on VS Code, 50,954 of 14,893,559 on conformance), with the remaining fallbacks coming from tsgo's
  un-interned duplicate types (such as spread objects and conditional types) and un-hash-consed synthetic properties
  that Step 3's immutable keys represent directly.
- **VS Code `src`:** 0 diagnostic differences against `tsgo --singleThreaded`.
- **t3code `apps/server`:** 1 extra diagnostic (`src/sourceControl/GitLabCli.ts(136,5): TS2322`) from content order
  (0 from nesting order), at the same union-reduction site triggered by seeded tie-breaks in part 1.
- **Conformance corpus:** 14,067 of 14,077 configurations match `tsgo` (10 differences total, zero hangs):
  - Content order alone (3 differences): `compiler/destructuringFromUnionSpread.ts`,
    `compiler/indexedAccessAccessFlagsUnionOrder.ts` (`checkorder=default`), `compiler/strictOptionalProperties1.ts`.
  - Nesting order alone (7 differences): `compiler/inferenceDeeplyNestedCheckOrder.ts`,
    `compiler/inferenceFromUnionOfTypeParameterAndPromiseLike.ts`,
    `compiler/inferenceThroughGenericAliasCallSignature.ts`,
    `compiler/inferenceThroughSortOfFlattenedIterable.ts`, `compiler/relationDeeplyNestedCheckOrder.ts`,
    `compiler/relationTruncatedCacheCheckOrder.ts` (`checkorder=typesfirst`),
    `compiler/typeReferenceRecursionIdentityCheckOrder.ts` (`checkorder=default`).

Five of the ten differences are tsgo's own `*CheckOrder` and `*UnionOrder` tests. This settles the M4 ordering
decision: store mode adopts deterministic structural content and nesting order, with 0 diffs on VS Code, 1 known
union-order diagnostic difference on t3code, and a 10-test allowlist on the conformance corpus.

### M4 step 1: per-file dense keys and non-allocating link reads, 2026-12-09

Step 1 replaces lazily CAS-assigned global node/symbol block ids in checker link stores with immutable per-file and
checker-local dense keys, and converts all read-only link lookups in `src/checker/` to non-allocating `tryGet`.
- **Immutable keys (`sizeof(ast::Node) == 32`, `sizeof(ast::Symbol) == 24`):** `Node::id` and `Symbol::id` pack
  `kDenseKeyBit` (bit 63), a 2-bit `DenseNodeClass` (bits 61..62: `0` for symbols, `1` `SymbolNodes`, `2` `Signatures`,
  `3` `TypeNodes`), a monotonic 37-bit `fileUid` (bits 24..60), and a 24-bit `localIndex` (bits 0..23). Parsed AST nodes
  and bound symbols write this key once during parse/bind and never mutate it during checking, so `CachedCompilerHost`
  can share `lib.*.d.ts` `SourceFile`s concurrently across programs. `ast::getNodeId` and `ast::getSymbolId` preserve
  exact sequential `1, 2, 3, ...` ids via a thread-safe `denseKey`-keyed side-table for the rare sites that expose them
  (binder private/pattern names, `getModuleInstanceStateCached`, unique symbol names, `compareSymbols`).
- **Per-program layout and link stores:** `Program::denseLayout()` computes page-aligned 64-slot page bases once after
  binding into compact SoA arrays (`4 B` per file per class; hash fallback when UIDs are sparse). Hot stores
  (`signatureLinks_`, `symbolNodeLinks_`, `typeNodeLinks_`, `valueSymbolLinks_`) cache the compact base pointer and use
  a 1-level flat page table; `valueSymbolLinks_` keeps checker-local transient symbols in inline 64-slot pages (99.96%
  full on VS Code, 99.98% on t3code), and sparse `membersAndExportsLinks_` (9.8% AST fill) uses `core::LinkStore`.
  Partitioning node keys by `DenseNodeClass` was essential: indexing all 17.8M AST nodes in one space inflated VS Code
  1c link memory to 625 MB (+243 MB RSS), while 3-class partitioning cut it to 368 MB (`signatureLinks_` 81% full per
  page, `typeNodeLinks_` 50%, `symbolNodeLinks_` 49%).

Clang 21 release preset (`-O3`, ThinLTO), 5 alternating paired rounds against `main` (`0c9b615`) under
`CPUQuota=1600%`, medians with paired ratio ranges; all four workloads produced byte-identical diagnostics:

| Workload | Wall, s (`main` -> Step 1) | Paired wall ratio (range) | Check, s (`main` -> Step 1) | Peak RSS, MB (`main` -> Step 1) | Step 1 link stores |
| --- | --- | --- | --- | --- | ---: |
| VS Code `src` (1c) | 16.81 -> 16.75 | 0.990x (0.984-1.032) | 13.93 -> 13.85 | 4,372.8 -> 4,345.6 (-27.2) | 368.0 MB |
| VS Code `src` (16c) | 2.27 -> 2.25 | 0.994x (0.956-1.012) | 1.63 -> 1.62 | 6,149.0 -> 5,879.8 (-269.2) | 645.3 MB (sum) |
| t3code `apps/server` (1c) | 7.75 -> 7.84 | 1.005x (0.973-1.195) | 6.77 -> 6.87 | 2,127.5 -> 2,109.4 (-18.1) | 127.2 MB |
| t3code `apps/server` (16c) | 2.98 -> 3.29 | 1.005x (0.919-1.238) | 2.69 -> 3.00 | 5,684.9 -> 5,564.6 (-120.3) | 433.5 MB (sum) |

Hardware cycle counts (`perf stat -e instructions,cycles`, single-threaded) improved on both projects: VS Code
`65.45B -> 64.71B` cycles (-1.13%), t3code `29.26B -> 29.24B` cycles (-0.08%).

### M4 step 2: frozen prelude and per-checker lazy-field overlay, 2026-12-09

Step 2 builds startup checker state once per multi-checker `Program` (`CheckerPrelude`: built-in types, signatures,
mappers, `IndexInfo`s, `fileIndexMap_`, `globals_`, `mergedSymbols_`, and `patternAmbientModules_`) and freezes it so
all pool checkers share it read-only. Single-checker programs (`checkerCount == 1`) stay on the standalone path with
no prelude allocation.

- **Zero-byte prelude tags and cold slow paths:** `CheckerPrelude::freeze()` sets `Type::isPrelude` (using 1 padding
  byte after `TypeKind`, keeping `sizeof(Type) == 32`) and `SignatureFlags::Prelude` (bit 31, masked out of
  `Signature::getFlags()` and `PropagatingFlags`). Lazy-field accessors check the in-object tag and call
  `[[gnu::noinline, gnu::cold]]` slow paths for per-checker `PreludeTypeOverlay` / `PreludeSignatureOverlay` storage
  and copy-on-write sub-objects (`StructuredTypeExtra`, `LazyState`, `InstantiationMap`, `SymbolTable`,
  `SignatureExtra`). `Checker::getMergedSymbol` reads `prelude_->checker().mergedSymbols_` directly through a single
  pointer (`activeMergedSymbols_`) until a post-prelude merge occurs, and `mergeSymbol`/`mergeSymbolTable` clone
  prelude-merged symbols before mutation.
- **Why cold slow paths mattered:** The initial implementation checked `t->id <= preludeTypeCount_` and inlined the
  overlay lookup, adding +120 KB to `.text`, +12% L1 I-cache misses, and +2.9-3.6% user instructions on single-threaded
  runs. Moving to `Type::isPrelude` + out-of-line cold helpers (and out-of-line `DenseLinkStore::getSlow`/`tryGetSlow`)
  brought single-threaded instruction overhead down to +1.07% on VS Code (`91.78B -> 92.76B`, user cycles
  `71.60B -> 70.97B`, -0.88%, branch misses -2.15%) and +1.94% on t3code (`49.03B -> 49.98B`).

Clang 21 release preset (`-O3`, ThinLTO), 5 alternating paired rounds against `main` (`2a1de35`) under
`CPUQuota=1600%`, medians with paired ratio ranges (shared host had background load during the paired run); all four
workloads produced byte-identical diagnostics, symbols, types, and instantiation counts:

| Workload | Wall, s (`main` -> Step 2) | Paired wall ratio (range) | Check, s (`main` -> Step 2) | Peak RSS, MiB (`main` -> Step 2) |
| --- | --- | --- | --- | --- |
| VS Code `src` (1c) | 18.04 -> 17.67 | 0.951x (0.826-1.288) | 17.34 -> 16.85 | 4,638.8 -> 4,648.4 (+9.6) |
| VS Code `src` (16c) | 4.50 -> 4.23 | 0.984x (0.942-1.106) | 3.28 -> 3.18 | 5,886.9 -> 5,883.9 (-2.9) |
| t3code `apps/server` (1c) | 10.13 -> 10.01 | 1.034x (0.544-1.415) | 9.74 -> 9.70 | 2,435.5 -> 2,457.2 (+21.7) |
| t3code `apps/server` (16c) | 3.15 -> 3.42 | 1.094x (0.931-1.127) | 2.89 -> 3.13 | 5,564.6 -> 5,584.7 (+20.1) |

Single-threaded (`--singleThreaded`, one mimalloc heap) RSS stayed within 0.3% (`2,104.3 -> 2,110.4 MiB` on t3code,
`4,335.2 -> 4,325.0 MiB` on VS Code). Startup prelude state is only a few megabytes per checker, so total 16-checker
RSS stays within mimalloc segment rounding (-18 MiB on VS Code and -42 MiB on t3code uncapped; -2.9 / +20.1 MiB under
`CPUQuota=1600%`). The real 16-checker RSS reduction comes in steps 3 and 4 when post-startup resolved type shapes and
caches move into the shared store; step 2 proves the immutable-object + external lazy-field overlay pattern under
Clang TSan (0 warnings on t3code and VS Code at 4 checkers) and multi-checker conformance (14,066 passed, 0 failed
with `TS_TEST_PROGRAM_SINGLE_THREADED=false`; 14,077 passed, 0 failed single-threaded).

### Store prototype (M4a), 2026-12-07

M4a built the shared store (`src/store`) and a synthetic workload (`bench/store`) to decide, before porting the
checker onto the store, whether sharing results between threads pays for itself
(`docs/design/parallel-checker.md`). The workload's shape comes from a temporary
census in tspp's checker: checked files, statements per file, distinct cached results, and how unevenly check time
falls on files. Neither project had a circularity, so the order-dependent kind is off.

**How much work private checkers repeat.** The census also counted which files need each cached result, but it
undercounts: caches it did not hook break the chains of results a first computation requests. It gave t3code's
`apps/server` 1.28x at 16 threads, where tsrs, which runs under valgrind, executes 3.12x. The workloads are fitted
to tsrs instead: tsrs 7.1.0-beta.tsrs9 in its default mode (tsgo's file assignment to private checkers, nothing
shared), callgrind instruction counts with `--noEmit`, the front end (the same run with `--listFilesOnly`) subtracted,
identical diagnostics at every checker count:

| Project | 1 checker | 4 | 8 | 16 |
| --- | ---: | ---: | ---: | ---: |
| t3code `apps/server` | 39.3G | 76.1G (1.93x) | 100.9G (2.57x) | 122.9G (3.12x) |
| VS Code `src` | 64.7G | 71.3G (1.10x) | 75.8G (1.17x) | 84.3G (1.30x) |

VS Code's 4- and 8-checker counts subtract a front end of 13.5G, between the measured 13.46G at one checker and
13.54G at 16. A small project repeats far more: each of t3code's checkers resolves much of the same library and
framework types, while VS Code's files mostly depend on their neighbors.

The workloads are fitted at 16 threads and to tspp's single-threaded check times (8.8 s and 19.0 s). On the idle
machine below, the serial runs take 7.52 s and 16.48 s, about 14% under those targets; the fit was not redone. The
design asks
the private executor's CPU ratios to match tsrs's at 4, 8 and 16 threads; in the runs below they do not:

| Private CPU over one thread | 4 | 8 | 16 |
| --- | ---: | ---: | ---: |
| t3code workload | 1.59x (tsrs 1.93x) | 2.32x (2.57x) | 3.19x (3.12x) |
| VS Code workload | 1.18x (tsrs 1.10x) | 1.35x (1.17x) | 1.40x (1.30x) |

The results computed by `calibrate.sh`, which are deterministic, have the same shape: t3code 1.63x, 2.25x, 3.12x;
VS Code 1.20x, 1.26x, 1.31x. One generator does not fit both curves. t3code's duplication rises faster at low thread
counts than the generator's, and VS Code's rises more slowly. CPU also exceeds the result count on VS Code (1.40x
against 1.31x), because a result count weighs every miss alike and leaves out memory effects. The private executor
also differs from tsgo's checkers in two ways that cut opposite ways. Its flat-array lookups favor it, and its
contiguous file ranges hurt it against tsgo's assignment by import affinity and load (compiler/checkerpool.go).

Release preset, `systemd-run ... -p CPUQuota=3200% taskset -c 96-127`, five rotated fresh processes per
configuration, on an otherwise idle machine, medians with ranges. Every report matched the serial one. Runs beside
other jobs on this shared machine gave one-thread ratios up to 1.25, and 16-thread ones up to 0.55, so these
timings need an idle machine.

t3code-shaped (`bench/store/params/t3code-server.params`):

| Executor | Threads | Wall, s | CPU, s | Peak RSS, GB |
| --- | ---: | ---: | ---: | ---: |
| serial | 1 | 7.52 (7.42-7.84) | 7.52 (7.42-7.84) | 0.69 (0.68-0.69) |
| private | 1 | 7.56 (7.46-7.61) | 7.55 (7.45-7.60) | 0.66 (0.66-0.67) |
| private | 4 | 3.05 (2.96-3.22) | 12.04 (11.59-12.58) | 0.75 (0.75-0.75) |
| private | 8 | 2.33 (2.32-2.35) | 17.53 (17.50-17.57) | 0.89 (0.89-0.90) |
| private | 16 | 1.71 (1.70-1.71) | 24.05 (24.02-24.06) | 1.00 (0.97-1.03) |
| private | 32 | 1.31 (1.27-1.74) | 32.97 (32.93-33.01) | 1.32 (1.23-1.37) |
| store | 1 | 7.85 (7.80-8.37) | 7.85 (7.79-8.36) | 0.69 (0.69-0.69) |
| store | 4 | 2.19 (2.17-2.33) | 8.62 (8.54-9.17) | 0.73 (0.73-0.74) |
| store | 8 | 1.36 (1.35-1.36) | 10.53 (10.49-10.58) | 0.88 (0.77-0.88) |
| store | 16 | 0.84 (0.83-0.84) | 12.67 (12.62-12.71) | 0.99 (0.97-1.06) |
| store | 32 | 0.58 (0.58-0.59) | 16.81 (16.70-16.96) | 1.18 (1.15-1.18) |

VS Code-shaped (`vscode.params`):

| Executor | Threads | Wall, s | CPU, s | Peak RSS, GB |
| --- | ---: | ---: | ---: | ---: |
| serial | 1 | 16.48 (16.45-17.11) | 16.47 (16.44-17.10) | 1.45 (1.42-1.45) |
| private | 1 | 16.67 (16.64-16.81) | 16.66 (16.62-16.80) | 1.38 (1.38-1.39) |
| private | 4 | 5.97 (5.94-6.03) | 19.58 (19.49-19.86) | 1.47 (1.47-1.48) |
| private | 8 | 4.06 (4.05-4.12) | 22.45 (22.38-22.57) | 1.61 (1.59-1.62) |
| private | 16 | 2.52 (2.51-2.53) | 23.38 (23.36-23.43) | 1.69 (1.67-1.72) |
| private | 32 | 1.42 (1.39-1.53) | 24.22 (24.22-24.27) | 2.41 (2.39-2.42) |
| store | 1 | 17.72 (17.54-18.25) | 17.70 (17.53-18.23) | 1.46 (1.46-1.46) |
| store | 4 | 4.68 (4.44-4.80) | 18.33 (17.42-18.81) | 1.49 (1.48-1.50) |
| store | 8 | 2.54 (2.54-2.56) | 19.42 (19.38-19.46) | 1.52 (1.51-1.52) |
| store | 16 | 1.35 (1.34-1.37) | 19.53 (19.52-19.63) | 1.64 (1.62-1.65) |
| store | 32 | 0.77 (0.76-0.80) | 19.87 (19.83-19.93) | 1.84 (1.83-1.89) |

The store's wall time over the private stores' in the same round (median, with the range over five rounds):

| Threads | t3code | VS Code |
| ---: | ---: | ---: |
| 1 | 1.039 (1.036-1.122) | 1.065 (1.044-1.086) |
| 2 | 0.893 (0.885-0.918) | 0.931 (0.924-0.979) |
| 4 | 0.712 (0.678-0.768) | 0.776 (0.744-0.796) |
| 8 | 0.586 (0.579-0.586) | 0.625 (0.616-0.634) |
| 16 | 0.489 (0.489-0.494) | 0.536 (0.533-0.541) |
| 32 | 0.448 (0.335-0.461) | 0.549 (0.524-0.553) |

Per operation, one thread (`store-sim --microbench`): shared read 4.4 ns (hit) and 4.5 ns (miss), task write 40 ns,
commit 31 ns per entry, record intern 768 ns (new) and 309 ns (existing). The miss runs on a task with an empty local
map; a miss in the workload also probes a populated one, so 4.5 ns is a lower bound.

Against the design's goals:

- Deterministic report and API fit: met. This covers the report tests, TSan and the three checker patterns. A
  review then reproduced two ways the public API could break the store's contract, both now fixed with tests:
  - An ordered table passed as a shared table skipped its rank and trust rules. OrderedTable is now a private base.
  - A task-local record result dropped its diagnostics.
- Goal 3, one thread within 10% of private stores. On t3code the paired ratio is 1.039, but one of five rounds
  gave 1.122, so the range straddles the limit. A previous idle run gave 1.001 to 1.071. callgrind counts 65.09G
  instructions for the store against 63.62G for the private store (+2.3%). This holds only at the workload's
  density: each result costs about 3.8 µs of work, so the store's task write and commit (about 71 ns) add about 2%.
  The real checker reads and writes results far more often per unit of work, and its overhead follows from the
  per-operation costs above, not from this ratio. By the design's rule, inconclusive.
- Goal 4, on t3code at 16 threads. The store's CPU is 1.61x its one-thread CPU (limit 2x). Its wall time is 0.489x
  the private stores' in every round (0.489-0.494; limit 0.5x): met. On VS Code it is 0.536x (0.533-0.541): no
  worse, as required.
- Goal 5, peak RSS within 1.1x from 1 to 16 threads on t3code: 1.43x (0.69 to 0.99 GB), **not met**. Freed pages
  the allocator keeps are a plausible part: in a shorter run, `MIMALLOC_PURGE_DELAY=0` cut the growth from 1.26x to
  1.14x. Nothing has measured what makes up the rest: concurrent task maps, commit buffers, and the report's
  copied strings.

Decision: **inconclusive.** Goal 4 passes and memory fails, which alone would let M4 start. But the private baseline
reproduces tsrs's duplicate-work curve only near 16 threads, and goal 3's range straddles its limit. By the design's
rule, the workload is recalibrated, or trace replay is built, before deciding.

What the measurements already settle for M4:

1. **In-flight sharing.** On t3code's shape at 16 threads, the store computes 2.94M results against the serial
   run's 1.98M (1.48x); private stores compute 6.19M. (The benchmark installs no validator, so no commit can be
   rejected.) Only 1,462 of the 0.96M extra
   computations missed an entry that another task had already published after the reader's snapshot. The rest were
   computed by two tasks before either published. So fresher snapshots would not help. Publishing completed
   record-keyed results early (Bun's held-back counter), or claiming in-progress work, would.
2. **Memory.** Measure peak RSS by component before choosing a fix. Then compare with tsgo's per-checker copies on
   the real checker.
3. **Calibration.** Either fit the generator's duplication curve to tsrs at every thread count, with tsgo's
   file assignment in the private executor, or replay a recorded trace of the real checker's queries.
4. **The real check.** Byte equality with `tsgo --singleThreaded` on real projects stays the gate.

### Store upgrades (M4 Step 3a), 2026-12-09

Upgraded `src/store/` ahead of wiring single-task store mode into `src/checker/`: per-table flat visited-file arrays
with 2-level 64x64 arena-backed `DenseLocalPages` for cross-file keys and `TaskLocalTable` (removing
`ankerl::unordered_dense::map` from `Task` and `TaskLocalTable`), `TablePolicy::KeepVisitedFileLocal`, wait-free
read-side sharded bucket tables for `RecordStore` and generic `TypedInterner` / `LocalInterner`, `holdBack` and
`EarlyPublish::Allow` on `RecordTable`, and opaque `DiagnosticPayload` attachment with `QueryFrameStack`.

Release preset (Clang 21, `-O3`, ThinLTO), `systemd-run --user --scope -p CPUQuota=1600%`, single runs before
(`f59fa2e`) and after on `store-sim --microbench` (1M keys):

| Operation | Before (`f59fa2e`) | After (Step 3a) | Speedup |
| --- | ---: | ---: | ---: |
| `task-write` | 37.87 ns | 12.23 ns | 3.10x |
| `commit-per-entry` | 30.90 ns | 11.74 ns | 2.63x |
| `shared-read-hit` | 4.22 ns | 3.95 ns | 1.07x |
| `shared-read-miss` | 4.30 ns | 3.34 ns | 1.29x |
| `intern-new` (`RecordStore`) | 700.39 ns | 89.37 ns | 7.84x |
| `intern-existing` (`RecordStore`) | 306.57 ns | 43.86 ns | 6.99x |
| `keep-visited-local-write` | n/a | 4.67 ns | n/a |
| `keep-visited-local-read` | n/a | 4.37 ns | n/a |
| `early-publish-record` | n/a | 10.60 ns | n/a |
| `typed-intern-new` | n/a | 56.10 ns | n/a |
| `typed-intern-existing` | n/a | 12.98 ns | n/a |

On `bench/store/params/t3code-server.params` (`--executor store`, identical digest `761335d2019233c9`, with
`EarlyPublish::Allow` on the `properties` `RecordTable`):

| Threads | Before (`f59fa2e`) | After (Step 3a) |
| --- | --- | --- |
| 1 | wall 8.864 s, user 8.824 s, 1,982,628 computed | wall 8.237 s (-7.1%), user 8.202 s, 1,982,628 computed |
| 16 | wall 0.854 s, user 12.799 s, 2,962,009 computed | wall 0.836 s (-2.1%), user 12.554 s, 2,870,087 computed (-91,922) |

### Single-task store mode (M4 Step 3b), 2026-12-10

Wired `CheckerStore` (`--store` and `--store-recheck` CLI flags, `TS_TEST_USE_STORE` / `TS_TEST_STORE_RECHECK`
conformance harness env vars) into `src/checker/` over one `store::Task`: 7 `ShareAll` tables (`valueSymbolTypes`,
`declaredTypes`, `typeAliases`, `aliasTargets`, `typeNodes`, `typeReferenceSymbols`, `declarationSignatures`), 3
`KeepVisitedFileLocal` tables (`exprTypes`, `resolvedSignatures`, `resolvedSymbols`), `QueryFrameStack<DiagnosticPayload>`
diagnostic ownership in `Checker::addDiagnostic`, provisional writes for `getDeclaredTypeOfClassOrInterface`,
`getTypeFromMappedTypeNode`, and re-entrant `getDeclaredTypeOfEnum`, plus a per-file dirty bitmap (`fileWriteBits_`)
on `store::SharedTable` and inline `Task::read` fast paths.

Correctness: 14,077 / 14,077 conformance configurations pass under both `TS_TEST_USE_STORE=1` and
`TS_TEST_STORE_RECHECK=1` (discard-and-recheck on a fresh `Checker` asserting `lastStored() == 0` and
`diagnosticPayloadCount() == 0` before the committed pass), and diagnostics match `--singleThreaded` byte-for-byte on
`t3code` (`apps/server`, 11 lines) and `vscode` (`src`, 361 lines).

Single-thread overhead (release preset: Clang 21 `-O3` ThinLTO, `systemd-run --user --scope -p CPUQuota=1600%`, 1 warmup
plus 5 paired alternating rounds, medians, `--noEmit --singleThreaded --extendedDiagnostics` vs adding `--store`):

| Project | Metric | `--singleThreaded` | `--singleThreaded --store` | Delta |
| --- | --- | ---: | ---: | ---: |
| `t3code` (`apps/server`) | Total time | 6.662 s | 6.819 s | +2.36% |
| | Check time | 5.873 s | 6.076 s | +3.46% |
| | Peak RSS | 2,109 MiB | 2,184 MiB | +3.52% |
| `vscode` (`src`) | Total time | 14.712 s | 15.436 s | +4.92% |
| | Check time | 12.379 s | 13.083 s | +5.69% |
| | Peak RSS | 4,348 MiB | 4,504 MiB | +3.60% |

Both projects stay within the 5% single-thread overhead budget with ~3.6% RSS overhead. `fileWriteBits_` cut minor page
faults on `--store` by 58% on `t3code` (33k to 14k) and 63% on `vscode` (153k to 56k). Enabling `MADV_HUGEPAGE` on
`CellArray` was tested and reverted: it cut page faults further but inflated RSS by +302 MiB on `t3code` and +772 MiB on
`vscode` and regressed wall time.

### Deterministic structural ordering in store mode (M4 Step 4a), 2026-12-10

Replaced creation-ID ordering in `--store` mode with immutable structural `TypeRank` (`height`, `lastSyntax`,
`contentHash`, plus structural tie-break across all 8 `TypeMapperKind`s) in `compareTypes`, height-based recursion
detection in `isDeeplyNestedType`, dense-key `compareSymbols`, and deterministic `StoreKey`-based unique ES symbol
names (`__@<name>@<key>`), leaving `--singleThreaded` and `--checkers N` unchanged on `tsgo`'s creation-ID order.

Correctness:
- **VS Code `src`:** 0 diagnostic differences against `--singleThreaded`.
- **t3code `apps/server`:** the 1 expected union-order diagnostic (`src/sourceControl/GitLabCli.ts(136,5): TS2322`).
- **Conformance corpus (`tools/conformance/run.sh --store`):** **14,067 / 14,077** configurations pass under both
  `TS_TEST_USE_STORE=1` and `TS_TEST_STORE_RECHECK=1` (0 hangs, identical results between store and discard-recheck),
  with the 10 expected ordering differences pinned in `tools/conformance/store-order-allowlist.txt` (6 of which are
  `tsgo`'s own `*CheckOrder` / `*UnionOrder` / `#65291` order-dependence tests; `destructuringFromUnionSpread.ts` and
  `inferFromNestedSameShapeTuple.ts` both pass).

Single-thread overhead (release preset: Clang 21 `-O3` ThinLTO, `systemd-run --user --scope -p CPUQuota=1600%`, 1 warmup
plus 3 paired alternating rounds, medians, `--noEmit --singleThreaded --extendedDiagnostics` vs adding `--store`):

| Project | Metric | `--singleThreaded` | `--singleThreaded --store` | Delta |
| --- | --- | ---: | ---: | ---: |
| `t3code` (`apps/server`) | Total time | 7.790 s | 8.084 s | +3.77% |
| | Check time | 6.901 s | 7.195 s | +4.26% |
| | Peak RSS | 2,107 MiB | 2,222 MiB | +5.45% |
| `vscode` (`src`) | Total time | 15.266 s | 15.954 s | +4.51% |
| | Check time | 12.778 s | 13.394 s | +4.82% |
| | Peak RSS | 4,343 MiB | 4,564 MiB | +5.07% |

Both projects stay within the 5% total-time budget. The extra ~38 MiB (`t3code`) / ~60 MiB (`vscode`) RSS over Step 3b
comes from `Checker::storeTypeRanks_` (`24 B * typeCount`). Step 4b made type IDs global and kept ranks local to each task.

### Store mode on the shared prelude (M4 Step 4b.1), 2026-12-10

Store mode now starts every task from the frozen prelude, and `CheckerStore` names types and signatures by
program-wide ids, handed to tasks in blocks, so an id in a shared table means the same object to every task. The
prelude orders its own unions by content when store mode is on, as a store-mode checker would.

Output is unchanged: `tools/conformance/run.sh --store` passes the same 14,067 configurations, and so does
`TS_TEST_STORE_RECHECK=1`; VS Code and t3code give byte-identical diagnostics.

Cost against `main`'s store mode, same session, release preset, one core each: instructions rise 0.65% on t3code
(52.23G to 52.58G) and 0.5% on VS Code (98.62G to 99.12G). Cycles rose about 3% on t3code and were within noise on
VS Code; five alternating wall-time rounds on a machine with a load near 15 gave +1.6% to +3.3%. A profile shows no
single hot spot: `preludeOverlaySlow`, the lazy-field path for frozen types, is 0.09% of cycles. The cost buys the
shared prelude every task needs once several tasks share records (Step 4b.2).

### One set of types for every store-mode task (M4 Step 4b.2), 2026-12-10

A harness with several store-mode tasks on one thread, taking files in turn (`ProgramOptions::storeTasks`), found
each thing tasks did not yet share, in this order: symbol codes in shared tables were per task; literals, unions and
instantiations were interned per task (another task's `"info"` was not the one in the first task's union); the
prelude's lazy fields went to per-task overlays; and links stayed in the store of whichever task computed them
(transient symbols' targets and mappers, an alias's type parameters and instantiations, a file's deferred nodes).
With symbols named program-wide, one `InternTables`, the prelude written in place, and links kept with their owner:

| Check | 2 tasks | 4 tasks |
| --- | --- | --- |
| VS Code `src`, against 1 task | identical | identical |
| t3code `apps/server`, against 1 task | identical | identical |
| Conformance (`TS_TEST_USE_STORE=1`), passing | 14,064 | 14,064 |

Single-task store mode passes 14,067. The three configurations that differ are `checkOrderAwaitedCycle` (isolated and
reverse order) and `checkOrderCircularDefaults` (isolated), whose cycles make the result depend on which file is
checked first.

Cost, instructions on one core, release preset: single-task store mode falls 0.45% on t3code (52.58G to 52.34G) and
0.64% on VS Code (99.11G to 98.48G) against Step 4b.1, because the prelude no longer goes through overlays in store
mode. `--singleThreaded` without the store is within 0.1% of `main` (50.34G to 50.39G, 93.40G to 93.47G).

### Concurrent intern tables (M4 Step 4c.1), 2026-12-10

Running the 4b harness's tasks on threads under ThreadSanitizer, on a four-file project with two threads, reported 48
races and ended in a bad type cast. Most came from tasks writing links into another task's link stores and arena; the
rest from inserts into the shared intern tables. `InternMap` replaces the intern tables: lock-free reads, a shard lock
on insert, first object wins. A map private to one checker keeps one shard and takes no lock.

Cost against Step 4b.2, release preset, t3code `apps/server` unless noted:

| Mode | Instructions | Cycles |
| --- | --- | --- |
| `--singleThreaded` | 50.38G to 50.32G | within noise (28.9G to 29.0G, 4 runs each) |
| `--singleThreaded --store` | 52.23G to 52.20G | within noise (31.2G to 30.9G) |
| `--checkers 16` | 144.47G to 144.29G | 80.7G to 81.5G (5 runs each, base range 79.1G to 81.5G) |
| VS Code `--singleThreaded` | 93.48G to 93.37G | |
| VS Code `--singleThreaded --store` | 98.27G to 98.24G | |

Peak RSS with 16 checkers rises 0.8% (5.71 GB to 5.75 GB). A first version kept 16 cache-line-aligned shards inside
every map, about 55 KB per checker, and cost 3% more cycles at 16 checkers with fewer instructions; keeping a private
map's single shard on the heap removed most of that.

### Store tasks on threads (M4 Step 4c.4), 2026-12-11

Lazy fields claimed or published among store tasks, with the harness's tasks on threads of their own
(`TSPP_STORE_TASKS=N TSPP_STORE_THREADS=1 --singleThreaded --store`). Release preset, 16 cores (`taskset`, CPU quota
1600%), best of 3 runs; files go to tasks round-robin.

t3code `apps/server`:

| Mode | Wall | Peak RSS | Errors against one store task |
| --- | --- | --- | --- |
| Pool, 1 checker | 7.18 s | 2.20 GB | (pool order) |
| Pool, 4 / 8 / 16 checkers | 3.84 / 3.22 / 3.07 s | 3.79 / 5.24 / 5.98 GB | (pool order) |
| Store, 1 task | 7.84 s | 2.34 GB | |
| Store, 2 / 4 tasks on threads | 5.12 / 3.14 s | 2.48 / 2.61 GB | identical |
| Store, 8 tasks on threads | 2.49 s | 2.85 GB | some runs add one error (inference order) |
| Store, 16 tasks on threads | 2.31 s | 3.27 GB | identical |

At 16 threads the store tasks take 0.75x the pool's wall time in 0.55x its memory.

VS Code `src` gave identical output at 4, 8 and 16 tasks. One store task took 16.3 s and 16 tasks took 4.07 s
(6.5 GB), against 2.15 s (6.6 GB) for the 16-checker pool. The store runs used `--singleThreaded` to load files
while the pool loaded them in parallel. The next measurement isolates that difference.

Cost on one thread, against `main` (`96e6a78`), minimum of five interleaved runs on t3code and one run on VS Code:

| Project, mode | Instructions | Cycles |
| --- | --- | --- |
| t3code `--singleThreaded` | 50.63G to 52.52G (+3.7%) | 29.44G to 30.39G (+3.3%) |
| t3code `--singleThreaded --store` | 52.78G to 54.31G (+2.9%) | 31.29G to 32.34G (+3.4%) |
| VS Code `--singleThreaded` | 94.29G to 95.88G (+1.7%) | 65.99G to 66.67G (+1.0%) |
| VS Code `--singleThreaded --store` | 99.63G to 101.60G (+2.0%) | 70.80G to 72.69G (+2.7%) |

The largest single cost was an overlay check that every lazy-field accessor inlined. It reached 7.6% more
instructions on t3code until the check became one byte on the type. Atomic acquire loads on lazy fields and the
claim checks account for most of the rest.

### Allocate type ranks on demand, 2026-12-12

On `ca31bfb`, 16 store tasks checking VS Code took 4.26 s with `--singleThreaded` and 2.22 s without it.
The flag serializes parsing and binding even when the store runs its tasks on threads. With `--extendedDiagnostics`,
median parse time fell from 2.30 s to 0.30 s and check time changed from 1.66 s to 1.64 s. The 16-checker pool
took 2.30 s with parallel loading. All three modes printed the same diagnostics over three runs.

Each task grew a vector of 24-byte ranks up to the largest program-wide type ID it ranked. At the end of a
16-task VS Code check, the vectors held 38.4 million slots (880 MiB) across all tasks. Only 595,000 ranks
(14 MiB) were complete. On t3code, 470 MiB of slots held 10 MiB of completed ranks. These are debugger counts
of initialized slots, excluding unused vector capacity. Allocating 64 ranks at a time with `DenseLocalPages`
took 111 MiB on VS Code and 90 MiB on t3code including page tables. Each task still tracks its own cycles.

The table gives medians of five paired runs alternating the release builds on 16 physical cores of a
Threadripper PRO 5995WX with a 1600% CPU quota. Both builds used parallel loading on the projects pinned
in `bench/projects.json` with `TSPP_STORE_TASKS=16 TSPP_STORE_THREADS=1 tspp -p <config> --noEmit --pretty false --store`.

| Project | Peak RSS before | Peak RSS after | Wall before | Wall after |
| --- | ---: | ---: | ---: | ---: |
| VS Code `src` | 6.47 GiB | 5.67 GiB | 2.17 s | 2.11 s |
| t3code `apps/server` | 3.52 GiB | 3.09 GiB | 1.71 s | 1.83 s |

Six more t3code pairs on a second set of 16 cores gave 3.52 vs 3.06 GiB and 1.79 s for both builds.
The memory savings reproduced. The wall-time difference varied. Both builds printed 359 diagnostics on VS Code.
On t3code both produced the same two outputs, seven diagnostics or eight with the intermittent TS2345 at
`packages/contracts/src/model.ts(71,5)`. The default checker pool does not use structural ranks.

### Limit file arena growth, 2026-12-12

On `7ecd2a3`, the parser estimated the first arena chunk at nine times the source length. When a file needed
just a little more, the next chunk could add half that much again. Every file retained its unused space
through checking. Node factories now start at 4 KiB and double up to 16 KiB. Larger individual requests
still get contiguous storage. Checker arenas keep their 1 MiB growth limit.

With `--listFilesOnly`, limits of 8, 16 and 32 KiB gave median peak RSS of 2,499, 2,348 and 2,459 MiB on VS Code
and 1,002, 942 and 978 MiB on t3code (six rotating rounds). At the end of a 16-checker run, unused file arena
space measured in the debugger fell from 412 to 77 MiB on VS Code and from 144 to 22 MiB on t3code. The VS Code
chunk count rose from 18,043 to 115,633. Its chunk descriptors grew from 0.3 to 2.4 MiB. RSS also includes allocator overhead
and resident pages outside these arenas.

Medians of five paired release runs against `7ecd2a3`, alternating build order on the same 16 physical cores
(Threadripper PRO 5995WX, 1600% CPU quota, mimalloc). Both builds used `-p <config> --noEmit --pretty false`
on the pinned projects. The default pool has four checkers. The other runs added `--checkers 16` or
`--store` with `TSPP_STORE_TASKS=16 TSPP_STORE_THREADS=1`.

| Project | Mode | Peak RSS before | Peak RSS after | Wall before | Wall after |
| --- | --- | ---: | ---: | ---: | ---: |
| VS Code | Default | 5,404 MiB | 4,845 MiB | 4.639 s | 4.529 s |
| VS Code | 16 checkers | 6,413 MiB | 5,886 MiB | 2.133 s | 2.155 s |
| VS Code | 16 store tasks | 5,817 MiB | 5,235 MiB | 2.021 s | 2.030 s |
| t3code | Default | 3,811 MiB | 3,531 MiB | 3.824 s | 3.866 s |
| t3code | 16 checkers | 5,970 MiB | 5,767 MiB | 3.020 s | 3.002 s |
| t3code | 16 store tasks | 3,139 MiB | 2,867 MiB | 1.774 s | 1.696 s |

Peak RSS fell in all six cases. Wall time varied in both directions. The t3code store runs had seven or
eight diagnostics on the baseline and seven on the new build. The intermittent TS2345 remains a source of
variation in threaded store measurements.

### Back off during long waits for shared types, 2026-12-12

A store task that needs a type another task is resolving used to keep calling `std::this_thread::yield`
until the result was ready or the tasks formed a wait cycle. Yielding leaves the waiter runnable even
when the work takes a long time. With 16 tasks on t3code, median system CPU time fell from 3.63 to 1.54 s
when each waiter started requesting 10 µs sleeps after 1,024 yields. The sleep can last longer than requested.
The task checks for cycles every 64 yields and on each wake while the claim is still held. A cycle can form
without the claim changing, so a waiter must be able to wake without a release.

Medians of six alternating pairs of release builds against `f011d72`, on 16 physical cores of the same
Threadripper with a 1600% CPU quota. The pinned projects ran with parallel loading and
`TSPP_STORE_TASKS=N TSPP_STORE_THREADS=1 tspp -p <config> --noEmit --pretty false --store`.
CPU time sums user and system time across all threads.

| Project | Tasks | CPU before | CPU after | Wall before | Wall after |
| --- | ---: | ---: | ---: | ---: | ---: |
| t3code | 4 | 10.92 s | 10.04 s | 2.69 s | 2.68 s |
| t3code | 8 | 12.61 s | 11.04 s | 1.92 s | 1.91 s |
| t3code | 16 | 15.49 s | 12.32 s | 1.72 s | 1.70 s |
| VS Code | 4 | 20.00 s | 19.67 s | 4.83 s | 4.77 s |
| VS Code | 8 | 21.30 s | 21.50 s | 3.00 s | 3.02 s |
| VS Code | 16 | 22.37 s | 22.42 s | 2.04 s | 2.04 s |

Median peak RSS changed by less than 0.4% in each case. With four t3code tasks, sleeping after only 64 yields
cost 5.0% in wall time on one set of cores and 2.5% on another. With 1,024 yields, six more pairs on the
second set gave 2.67 s for both builds and 7.2% less CPU time. The extra TS2345 on t3code still varied at
16 tasks. The default checker pool does not wait on shared claims.

### Allocate intern map entries in smaller chunks, 2026-12-12

The default checker pool created 83,242 per-type instantiation maps on VS Code. Of these, 73,767 held
at most four entries, but the first insert allocated space for 64. Each shard now allocates four slots,
then another 16, then chunks of 64. The arrays stay in place as the list of chunks grows. Private maps
free the old bucket array after rehashing. Shared maps retain it until destruction because a reader can
still be probing it, even when the map has only one shard.

At the end of checking, the debugger showed the same entry counts on both builds. On VS Code the
per-type maps reserved 45.2 MiB for 1,157,394 entries, down from 188.7 MiB. On t3code they reserved
64.0 MiB for 1,919,983 entries, down from 101.4 MiB. Their chunk descriptor vectors grew by 1.9 and
1.2 MiB respectively. Across those maps and the four checkers' own intern tables, retired buckets
fell from 38.9 and 49.8 MiB to zero. Peak RSS also includes other caches and allocator overhead.

Medians of five paired release runs against `28b1b0b`, alternating build order on 16 physical cores
of a Threadripper PRO 5995WX with a 1600% CPU quota and mimalloc. The pinned projects ran with
`-p <config> --noEmit --pretty false` using the default four checkers, `--checkers 16`, or
`--store` with `TSPP_STORE_TASKS=16 TSPP_STORE_THREADS=1`.

| Project | Mode | Peak RSS before | Peak RSS after | Wall before | Wall after |
| --- | --- | ---: | ---: | ---: | ---: |
| VS Code | Default | 4,853 MiB | 4,573 MiB | 4.984 s | 5.121 s |
| VS Code | 16 checkers | 5,882 MiB | 5,478 MiB | 2.349 s | 2.331 s |
| VS Code | 16 store tasks | 5,229 MiB | 5,086 MiB | 2.046 s | 2.050 s |
| t3code | Default | 3,523 MiB | 3,390 MiB | 4.172 s | 4.104 s |
| t3code | 16 checkers | 5,770 MiB | 5,496 MiB | 3.058 s | 3.111 s |
| t3code | 16 store tasks | 2,857 MiB | 2,844 MiB | 1.683 s | 1.705 s |

Peak RSS fell in all 20 checker-pool pairs. Default VS Code wall time rose in all five pairs.
Six more pairs on a second set of cores gave 5.209 vs 5.215 s and 4,848 vs 4,574 MiB. Median CPU
time for that case rose 1.9% in the first batch and 1.5% in the second. With 16 checkers, six more
t3code pairs gave 3.190 vs 3.172 s and 5,783 vs 5,509 MiB. The small difference on t3code in store
mode is inconclusive given the intermittent extra TS2345 in threaded runs.

### Where bun check scales better, 2026-12-12

The default tspp pool assigns files to independent checkers with private caches. Bun 1.4.5
[publishes results for other tasks to read](https://github.com/oven-sh/bun/blob/a7733435cf40429e3b35c36072769df2052b80f1/src/sema/check/commit.rs#L1-L29)
while a check is running. It also [starts expensive files early and lets idle workers take files from busy ones](https://github.com/oven-sh/bun/blob/a7733435cf40429e3b35c36072769df2052b80f1/src/sema/driver/lib.rs#L4100-L4133).
The two projects expose different costs of tspp's design.

With `--listFilesOnly`, both tools listed the same 10,353 paths on VS Code and 2,920 on the t3code
server, excluding bundled libraries. Both matched pinned tsgo's 359 diagnostic locations and codes
on VS Code. On t3code, tspp matched all six. Bun reported five, missing TS2322 on line 284 of
`record-pi-rpc-replay-fixture.ts`.

#### Inference on the last VS Code checker

In VS Code, the checker that owned `mapSessionEvents.test.ts` finished last. The file asks for event
payloads through `Extract`. A trace counted 212 inferences between the same two 141-member unions,
or 4.2 million source and target pairs. In four alternating pairs of release runs with per-file
timers, the file took a median 792 ms of thread CPU time before and 338 ms after. The CPU time
gap between the two busiest checkers fell from 559 ms to 103 ms (difference of medians).

[Bun also filters identity comparisons](https://github.com/oven-sh/bun/blob/a7733435cf40429e3b35c36072769df2052b80f1/src/sema/check/infer.rs#L894-L944)
and [recognizes repeated conditional branches](https://github.com/oven-sh/bun/blob/a7733435cf40429e3b35c36072769df2052b80f1/src/sema/check/infer.rs#L1005-L1050).
tspp keeps tsgo's visit order. It skips an identity comparison when a cached normalization proves
the flags differ. For a conditional with one generic object in its true branch and `never` in its
false branch, it can reuse the priority already recorded for that object. The checker still records
the outer visit so recursive inference sees it. Both shortcuts use private checker caches only.

A verification build ran the full path for every shortcut on VS Code with 16 checkers. All
4,263,854 skipped comparisons returned false. All 4,185,985 reused priorities matched, with the
same inference candidates and no additional types, symbols, signatures or instantiations.

Release preset against `91319ff`, Linux Threadripper PRO 5995WX, 16 physical cores and a 16-CPU
quota. The projects and flags come from `bench/run.py`. Medians of six alternating pairs at 16
checkers and three at 1 and 4. Instructions are user-space counts from `perf stat` for the whole process.

| Project | Checkers | Instructions before | After | Wall before | After | Peak RSS before | After |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| VS Code | 1 | 95.49G | 90.72G | 19.17 s | 19.08 s | 3,891 MiB | 3,891 MiB |
| VS Code | 4 | 103.33G | 98.55G | 5.55 s | 5.42 s | 4,577 MiB | 4,591 MiB |
| VS Code | 16 | 117.94G | 113.15G | 2.56 s | 2.45 s | 5,487 MiB | 5,489 MiB |
| t3code | 1 | 52.45G | 52.38G | 11.02 s | 10.57 s | 1,975 MiB | 1,976 MiB |
| t3code | 4 | 91.90G | 91.75G | 5.18 s | 5.75 s | 3,455 MiB | 3,446 MiB |
| t3code | 16 | 163.55G | 163.35G | 3.46 s | 3.04 s | 5,839 MiB | 5,825 MiB |

VS Code used about 4.8 billion fewer instructions at every checker count. The shared host was
busy during these runs. Wall times on t3code varied in both directions with less than 0.2% change
in instructions. Peak RSS changed by less than 0.4% throughout. Both builds matched pinned tsgo's
diagnostics byte for byte on the two projects.

Follow-up pairs used the PGO + BOLT builds, alternating the build that ran first. Each pair
checked both outputs against pinned tsgo. The 16-checker runs started after the corpus jobs
finished. Other users were active on the host.

| Project | Checkers | Pairs | Median time before | After | Faster pairs | Instructions before | After |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| VS Code | 4 | 6 | 4.015 s | 3.865 s | 6 | 85.65G | 81.95G |
| VS Code | 16 | 8 | 1.925 s | 1.740 s | 5 | 97.60G | 93.94G |
| t3code | 4 | 12 | 3.330 s | 3.385 s | 1 | 75.91G | 75.70G |
| t3code | 16 | 8 | 2.400 s | 2.395 s | 5 | 134.73G | 134.28G |

On a second set of 16 cores, VS Code improved in all eight pairs, from a median 1.810 to
1.550 s. Total CPU time held at 18.59 vs 18.58 s. Finishing the slowest file sooner made
a larger difference to wall time than to total CPU time. Peak RSS changed by less than 0.2%
in all five groups of PGO + BOLT pairs.

The four-checker slowdown on t3code also appeared with PGO alone (3.395 to 3.460 s in
six pairs). Six more pairs using the release preset on the same cores went from 4.230 to
4.195 s. The instruction count fell slightly in all three builds. The cause of the extra
cycles in the profile-guided builds remains open.

#### Repeated work on t3code

With PGO + BOLT, the patched tspp used 43.29 billion instructions on one thread and 134.31 billion
on 16. Bun went from 44.52 to 68.03 billion. These are whole-process medians of three rotated runs
at one thread and six at 16. The runs overlapped other work on the host.

t3code's server has a different bottleneck. The private pool made 9.75 million type instantiations
with one checker and 45.74 million with 16. Four conditional types in Effect's RPC declarations
accounted for 52% of the increase. The counts charge each instantiation inside `getConditionalType`
to the innermost active call, by the source location of its initial conditional. Tail calls in the
same loop stay with that location.

| Effect type | 1 checker | 16 checkers | 16, related files together |
| --- | ---: | ---: | ---: |
| `Rpc.IsStream` | 1,280,864 | 7,623,048 | 1,281,415 |
| `Rpc.ExtractProvides` | 1,188,583 | 7,064,570 | 1,188,827 |
| `Rpc.ExtractRequires` | 860,857 | 5,117,093 | 860,985 |
| `RpcGroup.HandlersServices` | 477,985 | 2,828,482 | 478,007 |

The last column groups files that import many modules with the files that depend on them,
directly or transitively. Moving 15 files cut instructions from 163.54 to 118.63 billion and
peak RSS from 5,847 to 4,445 MiB (medians of three pairs on the release build at 16 checkers).
All six t3code diagnostics matched, but the same rule lost TS5114 on a small recursive type.
One file computed `Deep<30>`, so a second file on that checker could reuse the result to reach
`Deep<60>`. With four checkers, pinned tsgo put the files on separate checkers and reported the
error. The default partition stays unchanged.

In a controlled example, 16 files import a type that looks up the context for each of 180 jobs.
Each lookup distributes a conditional over a union of all jobs. A second version spells out the same
180 context strings. Each client assigns a valid string and an invalid one. All modes reported exactly
the same 16 errors as pinned tsgo. Medians of three rotated runs with PGO + BOLT and Bun 1.4.5 on Linux.

| Checker | One thread, derived | 16 threads, derived | 16 threads, explicit | 16 threads, derived peak RSS |
| --- | ---: | ---: | ---: | ---: |
| tspp private pool | 0.69G | 7.86G | 0.15G | 901 MiB |
| tspp experimental shared store | 0.70G | 0.74G | 0.15G | 161 MiB |
| bun check | 0.72G | 1.86G | 0.14G | 93 MiB |

The columns in billions count user-space instructions. Sharing removes most of the repeated work
in this example. The shared store still has diagnostic differences on the full server project.

### Reusing conditional inference buffers, 2026-12-13

The 16-checker pool on t3code's server created 666,199 inference contexts for conditional
types, with 3,320,902 parameter records. The checker kept each record and its candidate
vectors until the end of the check. Once a union member has fixed every inferred type,
the two mappers that lazy types can still reach only need the answers. Saving those
answers let the next member reuse the context 585,098 times. Unfinished inferences keep
their context. This reuse is local to one distribution in a private checker.

In three pairs, a build with just the reuse change saved 356 MiB on t3code at 16 checkers.
The complete patch also removes duplicate copies of type parameter and argument arrays.
An array mapper already copies both inputs into the arena.

Medians of three alternating pairs against `1efd572` on the Linux Threadripper PRO 5995WX,
release preset, CPUs 48–63 with a 16-CPU quota. One checker uses `--singleThreaded`.
Each run used `bench/run.py`'s check flags and matched pinned tsgo's diagnostics byte for byte.
Other jobs ran on the host, including the correctness gate during the one-checker runs.

| Project | Checkers | Peak RSS before | After | Instructions before | After | Wall before | After |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| t3code | 1 | 1,978 MiB | 1,857 MiB | 52.38G | 52.21G | 8.80 s | 8.49 s |
| t3code | 4 | 3,459 MiB | 3,137 MiB | 91.82G | 91.37G | 4.01 s | 4.02 s |
| t3code | 16 | 5,836 MiB | 5,177 MiB | 163.34G | 162.45G | 2.88 s | 2.84 s |
| VS Code | 1 | 3,892 MiB | 3,855 MiB | 90.72G | 90.63G | 20.03 s | 20.09 s |
| VS Code | 4 | 4,569 MiB | 4,533 MiB | 98.56G | 98.43G | 4.71 s | 4.67 s |
| VS Code | 16 | 5,482 MiB | 5,418 MiB | 113.15G | 112.97G | 1.81 s | 1.84 s |

Six PGO + BOLT pairs per group on CPUs 48–63 overlapped the local gate. The
repeat used six pairs on CPUs 32–47 after the gate finished. Other builds were
active on the host. Both versions trained on the conformance suite and the
TypeScript compiler. Each process matched pinned tsgo.

| Project | Checkers | Peak RSS before | After | Wall before | After | Repeat before | After |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| t3code | 4 | 3,468 MiB | 3,136 MiB | 3.195 s | 3.135 s | 3.370 s | 3.225 s |
| t3code | 16 | 5,834 MiB | 5,174 MiB | 2.340 s | 2.310 s | 2.500 s | 2.450 s |
| VS Code | 4 | 4,581 MiB | 4,529 MiB | 3.515 s | 3.585 s | 3.650 s | 3.745 s |
| VS Code | 16 | 5,481 MiB | 5,420 MiB | 1.525 s | 1.500 s | 1.645 s | 1.680 s |

At 16 checkers the server used 11.3% less memory in the first set of PGO + BOLT
pairs. The t3code web app went from 4,150 to 3,973 MiB in three additional pairs.
On VS Code at four checkers, PGO + BOLT took 2.0% longer and the repeat took
2.6% longer despite 0.6% fewer instructions in both sets. Six more release pairs
on VS Code gave 4.69 to 4.70 s at four checkers and 1.81 to 1.83 s at 16.
With PGO alone at four checkers, each version won three of six pairs. Times
ranged from 3.43 to 4.75 s across those runs, so the cause remains unclear.

#### What still costs CPU time

Across `Rpc.IsStream`, `Rpc.ExtractProvides` and `Rpc.ExtractRequires` at 16 checkers,
568,210 of 571,600 visits already had different first string literal arguments before
inference. Tracing the three conditionals counted 4.95 million instantiations preparing
the types, 963 collecting candidates, 10.85 million applying the inferred types to the
`extends` clause, and 3.99 million in the comparison and false branch on paths returning
that branch directly. These counts include nested work. The low count for candidate
collection measures instantiations only, excluding the cost of traversing the types.

An experimental early return for mismatched arguments cut instructions on t3code by
14.2% but changed diagnostics. A generic can ignore the argument. Even for a required,
invariant tag, a mapped lookup over a union of 650 jobs reached TS2589 in both tsgo
and Bun 1.4.5. Skipping the mismatches took tspp from 5,015,654 instantiations to
2,979,003 and replaced TS2589 with TS2322. The patch keeps the original checks.

#### Evaluating members with another tag twice, 2026-12-22

The comparison above can be skipped if the count is kept. Bun's checker does
this in `src/sema/check/tag_filter.rs`, and `src/checker/tagfilter.cpp` follows
it. When the variances of the generic type decide alone and the tag's parameter
is not independent, two different string tags never match. What the checker does
before it reaches them does not depend on the tag. It evaluates such a member
twice and records what the second time adds to the instantiation count. After
that it adds the count and returns `never`.

Inferring a type also clears the caches of the active mappers, so the next
member counts one instantiation more. A first version did not repeat that. On a
lookup of n tags over n members it counted (n - 1)(n - 3) too few, and tsgo
reported TS2589 from 488 members while tspp still reported TS2322. The count is
now exact on that input from 10 to 600 members, including every size from 480
to 495.

A verification build evaluated every skipped member as well. On the t3code
server with 16 private checkers, all 465,483 skips would have returned `never`.
Five of them differed in count, by 50 of 16.1 million in total. The final build
counts 41,070,611 instantiations against 41,070,031 without the filter. VS Code
does not use this pattern.

I alternated PGO + BOLT builds with and without the change on the t3code server,
on physical cores of a Linux Threadripper PRO 5995WX. The store rows use
`--store`, `TSPP_STORE_TASKS` and `TSPP_STORE_THREADS=1`. Instructions are from
one run of the release preset.

| Mode | Threads | Pairs | Before (s) | After (s) | Faster pairs | Peak RSS, MiB | Instructions |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Default | 4 | 6 | 3.230 | 2.828 | 6 | 2,784 → 2,605 | 91.2G → 78.9G |
| Default | 16 | 12 | 2.411 | 2.022 | 12 | 4,669 → 4,372 | 151.7G → 131.1G |
| Store | 16 | 12 | 1.149 | 0.825 | 12 | 2,677 → 2,565 | |

The store gains more because one file, `ws.ts`, computed these types while up to
eight others waited for it. On one thread the server ran 53.2G instructions
before and 49.0G after. VS Code at 16 threads stayed within 0.1%.

All runs matched the diagnostics of pinned tsgo, as did 465 configs from VS
Code, t3code and the TypeScript compiler.

None of those projects showed a mistake that review found. For
`infer Body extends void`, a body that is not void is replaced by `void`, and
TypeScript then compares the types by structure, where a member can match
another tag. The filter now leaves such types alone. I also compared 7,400
generated programs with tsgo, with random generic types, variances, constraints
and unions of 8 to 12 members. Without that fix, 7 of the first 400 programs
had different diagnostics. With it, none of the 7,400 do.

The count was too high in 74 of the 7,400, by 0.08% to 0.57%, and too low in
none. This happens when a second conditional type looks up the same union. In
tsgo it reuses types that the first one created. Here the first one skipped
them, so the second creates and counts them. An exact count would need the work
that the filter avoids. A statement that ends just under the limit of 5,000,000
in tsgo could therefore report TS2589 here.

#### When parallel tasks compute the same key

A variant of the 180-job example gives the job input an extra field `owner: X` in
`Registry<X>`. The generic `Scopes<T>` looks up each key in a registry `T`.

```ts
type Keys = Registry<unknown>["key"];
type JobContext<J, K extends string> = J extends Job<K, infer I, infer O, infer C> ? C : never;
type Scopes<T> = { [K in Keys]: JobContext<T, K> }[Keys];
```

Each of 16 clients either defines `type Local = Scopes<Registry<10>>` or imports the
result of that same expression declared once in the library. The assignments and the
resulting set of context strings are the same. All builds matched the 16 expected
errors for each project. Medians of three rotated runs in billions of user-space
instructions, PGO + BOLT for tspp.

| Checker | Per file, 1 thread | Per file, 16 threads | Imported, 1 thread | Imported, 16 threads |
| --- | ---: | ---: | ---: | ---: |
| tspp private pool | 0.57 | 6.10 | 0.57 | 6.10 |
| tspp experimental shared store | 0.60 | 6.31 | 0.59 | 0.62 |
| bun check 1.4.5 | 0.73 | 5.31 | 0.71 | 5.01 |

A trace of the per-file case counted 2,879 computations of `JobContext` across 180
distinct keys in one shared instantiation map. In 2,386 cases another computation
had already published the answer by the time the task was ready to insert it.
Running the same 16 tasks serially reduced the count to 180. Computing the expression
in the library also took 180 in parallel.

A prototype let one task compute a distribution of at least 64 members while
others waited for the key. This took the per-file case from 7.17 to 0.76 billion
instructions in six release pairs. Giving each client a distinct owner took
8.61 billion with either build. On t3code's server, the private pool made 1,068 large distributions
per Effect alias across six checkers. In three 16-task traces the shared store already
computed just 178 per alias, each key once. The prototype left the server at about
65.5 billion instructions in four pairs. Both store builds produced extra diagnostics.

### Reusing completed calls in the shared store, 2026-12-13

The experimental store had two sources of extra errors on t3code. The union reducer
expects the missing-property marker immediately after `undefined`. Preserving the
startup order of the three undefined intrinsics removed TS2322 in `GitLabCli.ts`.
On the separate `apps/web` project, this change alone took a single store task from
110 errors to zero, matching pinned tsgo. Of those errors, 107 were TS2326.

The intermittent TS2345 in `packages/contracts/src/model.ts` came from resolving a
call twice. A task could reuse the contextual types of the callbacks before it could
read the signature from the other task's table. Repeating inference skipped the
callback bodies and narrowed a type argument. In a four-line example the second
checker inferred `Codec<number, string>` in place of `Codec<number, string | number>`.
Keeping the completed signature on the call's shared link lets both tasks use the
original answer. When looking up an argument's contextual type, only the task that
holds the call's claim can treat the in-progress marker as recursion.

In three pairs of instrumented release runs isolating signature reuse after the
union fix, the median number of call resolutions on t3code fell from 284,350 to
262,918. On VS Code the count barely moved, from 1,105,065 to 1,104,426.

The following medians compare the complete change with `f111167` on a Linux
Threadripper PRO 5995WX. Each pair alternated which build ran first. Both builds
used the same 16 physical cores and a 1600% CPU quota, with parallel loading and
`TSPP_STORE_TASKS=16 TSPP_STORE_THREADS=1` and `--store`. Instructions are billions
in user space. The PGO + BOLT builds trained on conformance and the TypeScript
compiler. Other work on the host made elapsed times variable.

| Project | Build | Pairs | Instructions before | After | Peak MiB before | After | Exact matches before | After |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| t3code server | Release | 8 | 65.43 | 59.23 | 2,782 | 2,723 | 0 | 8 |
| t3code server | PGO + BOLT | 6 | 58.01 | 52.82 | 2,785 | 2,716 | 0 | 6 |
| VS Code | Release | 6 | 110.15 | 109.74 | 5,064 | 5,061 | 6 | 6 |
| VS Code | PGO + BOLT | 6 | 97.62 | 97.66 | 5,067 | 5,061 | 6 | 6 |

Exact matches compare the full diagnostic output with pinned tsgo. All 14
baseline server runs had the extra TS2322 and nine also had TS2345. The new build
matched all six server errors and all 359 VS Code errors in every pair. Both the
release and optimized builds also matched tsgo on the web app and the TypeScript
compiler in three eight-task runs each.

With less load on the host, six more release pairs took the server from 1.750 to
1.470 s and VS Code from 2.060 to 2.045 s. Eight rotated rounds with the optimized
builds on those cores gave the following medians. The pool used 16 private checkers.
Bun 1.4.5 ran with `--threads=16` and the flags in `bench/run.py`.

| Checker | Server time | Server peak RSS | VS Code time | VS Code peak RSS |
| --- | ---: | ---: | ---: | ---: |
| tspp pool | 2.285 s | 5,162 MiB | 1.695 s | 5,421 MiB |
| tspp store before | 1.470 s | 2,773 MiB | 1.805 s | 5,062 MiB |
| tspp store after | 1.290 s | 2,726 MiB | 1.820 s | 5,067 MiB |
| bun check | 1.240 s | 1,045 MiB | 1.695 s | 1,921 MiB |

The corrected store finished sooner in all eight server rounds and in four of
eight VS Code rounds. The pool and corrected store matched tsgo throughout.
Bun matched the VS Code diagnostic locations and codes but missed TS2322 in
`record-pi-rpc-replay-fixture.ts` in all eight server runs. The server's time
gap narrowed to 50 ms while the store still used 2.6 times Bun's peak memory.

The two-task corpus still varies across runs. The JavaScript setter in
`checkObjectDefineProperty.ts` sometimes lost its contextual type when one task
saw the other task's recursion marker. In 240 randomized rounds per build, the test
failed three times with the union fix alone, 56 times after adding signature
sharing, and zero times after checking which task holds the claim.
The complete change still left 15 mismatches in one two-task run. An additional
ThreadSanitizer run on t3code matched the six errors but reported races in lazy
property arrays and alias links. The shared store remains experimental.

#### How much does file assignment cost?

A separate release build gave each of 16 store tasks its next file from a shared
queue. One policy kept files in program order. A second put files with more
identifiers first. The control used the current round-robin assignment. Median
whole-process time in seconds across six rotated rounds per policy, on the same
16 cores. All 36 runs matched tsgo's complete diagnostic output.

| Project | Round-robin | Queue in program order | Queue by identifier count |
| --- | ---: | ---: | ---: |
| t3code server | 1.575 | 1.335 | 1.345 |
| VS Code | 2.105 | 1.750 | 1.725 |

In six more rounds with per-file timestamps, the median gap between the eighth
and last task finishing fell from 637 to 240 ms on t3code and from 505 to 61 ms
on VS Code with the program-order queue. The two-task corpus had 15 mismatches
with round-robin and 16 with either queue in one run each. The failing cases
include check-order tests whose results already vary with round-robin. These
measurements isolate the effect of scheduling on the two projects. They do
not establish that either queue preserves diagnostics in general.

### Sharing the file queue between store tasks, 2026-12-13

The threaded store gives each worker one file. When it finishes, it takes the
next eligible file in program order. The program remembers which checker
handled each file for later queries. If the first request names one file, the
store finishes it before starting the queue. Otherwise a different file can
resolve a cycle first and change where the error appears. The default checker
pool and the single-threaded store harness keep their file assignments.

To separate scheduling from synchronization, I compared three release builds.
The baseline was `351cc87`. The control used the new checker with the baseline
`program.cpp`, which assigned every sixteenth file to the same task. The third
build also used the queue. I rotated the builds for six rounds with
`--store --checkers 16`, `TSPP_STORE_TASKS=16` and `TSPP_STORE_THREADS=1` on
16 physical cores of a Linux Threadripper PRO 5995WX under a 1600% CPU quota.
Other builds and tests ran on separate CPUs. These are whole-process medians.

| Project | Baseline | Control | Queue | Peak RSS, baseline → queue |
| --- | ---: | ---: | ---: | ---: |
| t3code server | 1.450 s | 1.480 s | 1.315 s | 2,722 → 2,757 MiB |
| VS Code | 2.640 s | 2.675 s | 2.275 s | 5,065 → 5,063 MiB |

The queue beat the baseline in all six rounds on both projects. All 36 runs
matched the complete output from pinned tsgo, including six errors on the
server and 359 on VS Code. The queue kept more workers busy. Median CPU time
rose from 11.55 to 12.37 seconds on the server and from 27.95 to 28.55 seconds
on VS Code. Both instruction counts rose by less than 1%.

In six more rotations with less load on the host the queue again beat the
baseline in every round. Server time fell from 1.445 to 1.295 seconds and
VS Code from 2.000 to 1.735 seconds. The control took 1.460 and 2.020 seconds
respectively. All 36 outputs still matched tsgo.

The effect depended on the worker count. In three alternating release pairs
at each of two, four and eight workers the server took 0.5–2.0% longer.
VS Code took 1% longer at two, 3% less at four and 8% less at eight. With
the default pool, median elapsed times at one and 16 checkers changed by at
most 1.4% on either project. Peak RSS changed by less than 0.2%.

On the TypeScript compiler and t3code web app, the queue finished sooner
in all three pairs at eight and 16 workers with both release and PGO + BOLT
builds. Both builds matched tsgo throughout. At 16 workers, the optimized
compiler check fell from 0.32 to 0.30 seconds and peak RSS rose from 599 to
627 MiB. The web app went from 0.70 to 0.67 seconds and 1,843 to 1,859 MiB.

#### Comparing with Bun at 16 workers

I rotated four commands for eight more rounds after the other jobs finished.
The tspp builds used PGO + BOLT trained on conformance and the TypeScript
compiler. The default pool ran 16 private checkers. Bun 1.4.5 used
`--threads=16` and the flags in `bench/run.py`.

| Checker | Server time | Server peak RSS | VS Code time | VS Code peak RSS |
| --- | ---: | ---: | ---: | ---: |
| tspp pool | 2.210 s | 5,170 MiB | 1.480 s | 5,424 MiB |
| Store before | 1.275 s | 2,726 MiB | 1.720 s | 5,073 MiB |
| Store with queue | 1.145 s | 2,757 MiB | 1.500 s | 5,072 MiB |
| bun check | 1.220 s | 1,049 MiB | 1.505 s | 1,924 MiB |

The queue beat the previous store in every round. It finished 75 ms ahead
of Bun on the server. The 5 ms gap on VS Code is smaller than the timer's
10 ms resolution. On both projects the store with the queue still used
about 2.6 times Bun's peak memory. All tspp runs matched tsgo byte for byte.
Bun matched the VS Code diagnostic locations and codes but missed TS2322
at line 284 of `record-pi-rpc-replay-fixture.ts` in every server run.

To compare scaling, I also ran three single-threaded rounds and four
alternating rounds pinned to four and eight physical cores. CPU affinity
matters because `--checkers` alone leaves more cores available for loading
and binding. The server changed leaders twice.

| Threads | Server, store | Server, Bun | VS Code, store | VS Code, Bun |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 6.140 s | 7.610 s | 13.070 s | 17.160 s |
| 4 | 2.165 s | 2.295 s | 3.845 s | 4.640 s |
| 8 | 1.580 s | 1.395 s | 2.310 s | 2.630 s |

At eight cores the store used fewer CPU seconds on the server (8.58 vs
10.71), yet took 185 ms longer. Dividing CPU time by elapsed time for each
run gives a median of 5.4 cores busy for the store and 7.7 for Bun. On VS
Code the difference was smaller at 7.2 vs 7.7 cores busy. These process
totals cannot separate waiting on other tasks from running out of files.

#### What the concurrency checks cover

A worker can look up one inherited property while another enumerates the
same generic type. Enumeration now freezes the array under the same lock
used to install individual entries. Workers also synchronize accesses to
alias, expression, property and flow links. A worker checking a callback
holds the node's claim while it assigns contextual parameter types.

The six-file regression case combines property lookup, object spread, a
returned callback and a type-only re-export. With GCC ThreadSanitizer, the
baseline reported a race in 6 of 24 runs and the queue in 0 of 24, with 12
runs per build at each of two and four tasks. Both builds matched tsgo's four
errors every time. At 16 tasks the baseline reported six warnings on t3code
and five on VS Code in one run each. The queue matched tsgo with no warnings
in two runs per project. This additional checker build used `-O1` except for
`inference.cpp`, where GCC 15 rejected an optimized standard-library copy
under `-Werror=array-bounds` and I used `-O0`.

Single-task store checks and discard-and-recheck passed all 14,068 expected
configurations with the same nine exceptions. The following counts include
those exceptions. Each threaded run covered 14,077 configurations. Every
mismatch with the queue also appeared in the baseline runs.

| Tasks | Baseline mismatches per run | Queue mismatches per run |
| --- | --- | --- |
| 2 | 16, 14, 16 | 11, 14, 14 |
| 4 | 16, 15 | 13, 12 |

With four workers, `checkOrderAwaitedCycle` failed in 87 of 240 reverse
runs and 228 of 240 isolated runs on the baseline. Both passed all 240
runs with the queue. Whole-program checking still depends on order. The
same test failed in 172 of 240 default runs, down from 217. The threaded
store remains experimental.

### Reusing type argument arrays, 2026-12-13

The checker kept temporary arrays until it released the whole arena.
An array mapper copied both lists even when another object in the arena
already owned them. A reference lookup could allocate a new list even on
a cache hit. On a miss the cache made its own copy.

Array mappers now reuse immutable parameters and arguments when their
storage outlives the mapper. A conditional type owns its parameters but
builds its arguments in a local vector, so its mapper still copies those
arguments. An interface that needs an implicit `this` gets a separate array
with that argument appended. The original reference stays unchanged.

Reference lookups can now use a local buffer of eight pointers. Longer
lists still use the arena. In an instrumented release run with 16 private
checkers, eight slots covered 95.29% of the 3,134,452 lists that changed
during substitution on the t3code server and 99.99% of 466,337 on VS Code.
On the server, lists of five to eight arguments alone account for 64.8 MiB of
pointer storage over the run. This is a cumulative count.

I compared `453cc79` with this change on 16 physical cores of a Linux
Threadripper PRO 5995WX under a 1600% CPU quota. I alternated
which build went first. The commands used the check phase of `bench/run.py`
with 16 checkers. The experimental rows add `--store`, `TSPP_STORE_TASKS=16`
and `TSPP_STORE_THREADS=1`. Both optimized builds used `scripts/pgo.sh`
with the TypeScript compiler configuration. The table shows process medians
over six release pairs and eight PGO + BOLT pairs per row. The release store
runs overlapped other jobs on separate CPUs.

| Project | Checker | Build | Peak RSS before → after (MiB) | Elapsed before → after (s) |
| --- | --- | --- | ---: | ---: |
| t3code server | Default | Release | 5,175 → 4,928 | 2.795 → 2.800 |
| VS Code | Default | Release | 5,425 → 5,378 | 1.820 → 1.820 |
| t3code server | Store | Release | 2,747 → 2,701 | 1.425 → 1.395 |
| VS Code | Store | Release | 5,054 → 5,045 | 2.810 → 2.785 |
| t3code server | Default | PGO + BOLT | 5,166 → 4,930 | 2.360 → 2.325 |
| VS Code | Default | PGO + BOLT | 5,419 → 5,380 | 1.470 → 1.495 |
| t3code server | Store | PGO + BOLT | 2,752 → 2,712 | 1.140 → 1.170 |
| VS Code | Store | PGO + BOLT | 5,084 → 5,049 | 1.510 → 1.505 |

Peak RSS fell in all 28 default-pool pairs in the table. Elapsed time
varied by project. With PGO + BOLT the server finished 35 ms sooner, but
VS Code took 25 ms longer. VS Code used more CPU time in all eight pairs,
with a median increase of 1.7%. User-space instruction counts changed by
less than 0.1% on both optimized default-pool workloads.

The store saved less because it already shares instantiations between
tasks. Peak RSS fell in 26 of the 28 store pairs. In the optimized build
the server took 30 ms longer. VS Code finished 5 ms sooner, below the
timer's 10 ms resolution. In an earlier six-pair optimized comparison
both projects took longer, by 5 ms and 20 ms respectively.

In a separate six-round release comparison, I rotated the baseline, the
mapper changes alone and the full change. Median peak RSS on the server
was 5,167, 5,023 and 4,923 MiB respectively. On VS Code it was 5,417,
5,371 and 5,377 MiB. The local buffer accounts for much of the additional
saving on the server, where generic references have longer argument lists.

With one core pinned, peak RSS fell in all four optimized pairs per project.
Median savings were 53 MiB on the server and 18 MiB on VS Code. Elapsed
time fell by 1.8% and 0.6%. In three earlier pairs per project under heavier
load it rose by 0.9% and 5.4%. At 16 private checkers, three
optimized pairs on the t3code web app saved 103 MiB and took 10 ms longer.
The TypeScript compiler used 2 MiB less and took 10 ms longer.

All tspp benchmark runs matched the full output of pinned tsgo. A separate
check of 18 generic argument counts, from one to 128, matched all 180
diagnostics. As a negative control I deliberately retained the local buffer
in a cached type. AddressSanitizer caught a read after return in the new
lazy member test. With the fix, the test passed and ThreadSanitizer reported
no warnings in two 16-task runs each on the server and VS Code. I used
the same extra GCC sanitizer build settings as for the queue comparison.

The single-task store passed all 14,068 expected configurations both on
the first run and after discarding and rechecking results. The nine known
exceptions remain. Across three two-task and two four-task runs, the
threaded store missed 10 to 13 of 14,077 configurations per run, including
those nine. Every failing case also appeared in the five baseline runs.

In six further rotations against Bun 1.4.5 at 16 workers, the optimized
pool, store and Bun took 2.200, 1.160 and 1.215 s on the server. The store
finished first every time. On VS Code the three medians were within 15 ms
of each other at 1.490, 1.505 and 1.495 s. The store still used about
2.6 times Bun's peak RSS on both projects. Bun matched the VS Code
diagnostic locations and codes but missed one of the six server errors
in every run, the same TS2322 as in the queue comparison.

### Compact member layouts, 2026-12-13

A checker used to grow a symbol table for each member layout. The arena
kept every intermediate array. Now each checker reuses a temporary table
and copies the finished entries and lookup index into the layout. Resolving
a base type can build another layout, so the outer table stays in use until
the copy is complete.

The entries already give the property order. Declared members come first
and override inherited members. With one base, every remaining member
comes from that base. Only layouts with multiple bases need an array of
base indexes, and only inherited members need entries in it.

In one instrumented VS Code run with 16 private checkers, I replayed the
unique insertions for 142,216 nonempty tables in separate arenas. Growing
each table individually requested 137.72 MiB. Reusing storage took
0.79 MiB for temporary tables and 63.30 MiB for the finished copies.
Base indexes went from 16.05 to 1.02 MiB. These are cumulative allocation
requests. The figures below measure peak resident memory for the process.

I compared `3eb281d` with this change on 16 physical cores of a Linux
Threadripper PRO 5995WX under a 1600% CPU quota. The commands used the
check phase of `bench/run.py` with 16 checkers. The experimental store
also used `--store`, `TSPP_STORE_TASKS=16` and `TSPP_STORE_THREADS=1`.
I alternated which release build went first for six pairs per row. For
PGO + BOLT I rotated the four tspp commands and Bun 1.4.5 ten times per
project. Each command ran twice in each position. Both optimized builds
trained on conformance and the TypeScript compiler.

| Project | Build | Mode | Median peak RSS, MiB | Median elapsed time, s |
| --- | --- | --- | ---: | ---: |
| t3code server | Release | Default | 4,931 → 4,912 | 2.950 → 3.000 |
| VS Code | Release | Default | 5,385 → 5,280 | 2.430 → 2.135 |
| t3code server | Release | Store | 2,698 → 2,691 | 1.325 → 1.320 |
| VS Code | Release | Store | 5,042 → 4,978 | 1.780 → 1.750 |
| t3code server | PGO + BOLT | Default | 4,922 → 4,914 | 2.560 → 2.470 |
| VS Code | PGO + BOLT | Default | 5,386 → 5,278 | 1.745 → 1.660 |
| t3code server | PGO + BOLT | Store | 2,715 → 2,704 | 1.285 → 1.305 |
| VS Code | PGO + BOLT | Store | 5,037 → 4,992 | 1.760 → 1.670 |

Peak RSS fell in 59 of the 64 pairs, including all 32 on VS Code. The
server savings were smaller. It built 29,849 nonempty member tables in
the instrumented pool run, saving 14.98 MiB on tables and 2.21 MiB on
base indexes.

Elapsed times varied with other work on the host. The release pool
finished sooner on VS Code in only three of six pairs. Other jobs used a
median of 7.0 sibling hardware threads during baseline checks and 4.4
during checks with the patch. In the optimized pool, VS Code used 2.3%
more CPU time despite the lower median elapsed time. The optimized store
took 20 ms longer on the server. User-space instruction counts changed by
less than 0.3% in all eight comparisons.

On the server the optimized pool executed 133 billion instructions,
compared with 53 billion for the store and 70 billion for Bun. The store
and Bun took almost the same time, 1.305 and 1.315 seconds. Dividing CPU
time by elapsed time per run gives medians of 9.1 cores busy for the store
and 11.9 for Bun. The store still used 2.6 times Bun's peak RSS on both
projects. On VS Code each tspp mode finished ahead of Bun in eight of
ten rounds. Bun took 1.820 seconds at the median and matched the 359
diagnostic locations and codes. It missed the same server TS2322 as in
the queue comparison in all ten rounds.

In six more release pairs per project with the default pool, the patch
used less memory every time. Median savings were 23 MiB on the server
and 101 MiB on VS Code. Each build won three pairs on each project.

With four physical cores, peak RSS fell in all 16 optimized pairs across
the two projects and both modes. The server took 95 ms longer with the
pool and 35 ms longer with the store. VS Code took 380 ms less with the
pool and 60 ms less with the store.

To check single-core performance I started both commands together on
separate physical cores with separate L3 caches, swapping cores for each
of four pairs per build. Peak RSS fell by 7–8 MiB on the server and
41–42 MiB on VS Code. Release took 4.1% longer on the server and 3.3%
less time on VS Code. The optimized builds took 0.9% and 2.6% less time.
In earlier alternating runs under varying load the optimized server took
27.7% longer and release took 16.7% longer on VS Code. Instruction counts
fell by less than 0.2% in both experiments. Other jobs shared the memory
bus and sometimes ran on the sibling hardware threads.

In eight further optimized rotations, the t3code web app saved 42 MiB
in the default pool and 8 MiB in the store. Both medians were 5 ms faster,
below the timer's 10 ms resolution. On the TypeScript compiler the pool
took 10 ms longer and the store 5 ms longer. Median peak RSS fell by
only 2 and 1 MiB respectively. It fell in just three of eight pairs in
each mode. In an earlier three-pair comparison the compiler used 16 MiB
more with the pool.

A reusable table can also waste time if clearing it erases the entire
index after every layout. I checked one interface with 32,768 properties
followed by 4,096 two-property interfaces on one core. In six release
rotations a prototype that cleared the full index used 631 million
user-space instructions, up from 571 million on the baseline. Rebuilding
only the part needed by the next layout brought that down to 569 million.
All three builds matched both tsgo diagnostics.

Every tspp run on the four projects matched the full output of pinned tsgo.
A separate input varied the number of extra base properties from zero to
1,025 and used 16 files that instantiated the same generic interface. Both
release and PGO + BOLT matched all 204 diagnostics. ThreadSanitizer
reported no warnings in two runs each of that input, the server and VS Code.
I used the extra GCC build settings from the queue comparison.

The single-task store passed the expected 14,068 configurations, including
after discarding and rechecking results. The threaded store still depends
on check order. Across three two-task and two four-task runs it missed
10–12 configurations per run, including the nine known exceptions. The
baseline missed 11–14.

One case, `moduleExportsSelfReferenceCircularity`, failed only on the
patch during those runs. On its own it failed 599 times on the baseline
and 516 times with the patch in 2,880 tries each. The harness compares
two programs and reported different combinations of diagnostics. I also
ran the two JavaScript files directly through the CLI. In 480 threaded runs
per build, both produced the same two incorrect outputs. One omitted TS7022
on `exports`. The other replaced TS7022 on `export=` with TS2339 on `z`.

### Loading files on every core, 2026-12-22

I compared how tspp and Bun 1.5.0 use 16 threads. Each run used the flags in
`bench/run.py` on 16 physical cores of a Linux Threadripper PRO 5995WX. The
tspp build was PGO + BOLT at `66b7215`. One-thread figures come from one run
and 16-thread figures are medians of four.

| Project | Checker | Extra user instructions, 1 → 16 threads | Cores busy at 16 | Elapsed at 1 → 16 (s) |
| --- | --- | ---: | ---: | ---: |
| VS Code | tspp pool | +24% | 11.0 | 12.89 → 1.68 |
| VS Code | tspp store | +12% | 12.2 | 15.09 → 1.58 |
| VS Code | Bun | +3% | 13.3 | 19.68 → 1.77 |
| t3code server | tspp pool | +187% | 7.4 | 6.15 → 2.48 |
| t3code server | tspp store | +12% | 9.2 | 7.22 → 1.26 |
| t3code server | Bun | +26% | 10.3 | 8.91 → 1.17 |

Bun ran about as many instructions as the pool on one thread and took 45–53%
longer. It scales better because it repeats less work and leaves fewer cores
idle.

Part of tspp's idle time came before checking. On VS Code about 180 ms ran on
one core. The program listed directories for the config's `include` patterns,
tested whether 10,000 root files exist, joined the parsed files into a list,
freed the loader, and looked up every import to assign files to checkers.

Directories are now read in parallel ahead of the ordered walk, as in tsgo's
`prefetch.go`. Root files are tested in parallel, the loader is freed in the
background, and imports are looked up in parallel. Joining the files no longer
looks up each import's record by path. With `--singleThreaded` all of this
stays on one thread. The serial walks still decide the order of files.

I alternated the two PGO + BOLT builds on 16 physical cores, against `2d7d01d`.
Both trained on conformance and the TypeScript compiler. Other users were
active on the host.

| Project | Command | Pairs | Before (s) | After (s) | Faster pairs |
| --- | --- | ---: | ---: | ---: | ---: |
| VS Code | `--listFilesOnly` | 16 | 0.421 | 0.297 | 16 |
| t3code server | `--listFilesOnly` | 16 | 0.171 | 0.148 | 16 |
| VS Code | full check | 12 | 1.784 | 1.711 | 8 |
| t3code server | full check | 12 | 2.895 | 2.809 | 5 |

Loading got faster in every pair. The full checks varied by more than the
124 ms and 23 ms saved, so they do not measure the gain on their own. Peak
memory changed by less than 0.5%. On 465 configs from VS Code, t3code and the
TypeScript compiler, the file list and `--explainFiles` output matched pinned
tsgo. ThreadSanitizer reported no races while loading both projects or
checking two smaller ones with eight checkers.

### Repeatable output from the threaded store, 2026-12-22

The threaded store's output still varied between runs in six conformance configurations. Three causes were bugs or
tsgo behavior that the store can avoid, and the rest are results that depend on the order of files.

- **Lost errors.** A task publishes the type of a type reference at once but kept the reference's symbol to itself
  until it committed. Another task that found the type and no symbol skipped the check of the type arguments. In
  `subclassThisTypeAssignable01`, 212 of 1,600 runs at four and eight tasks missed one or two TS2344 errors. None of
  1,600 did after publishing the symbol too.
- **Half-built symbols.** ThreadSanitizer found tasks reading the symbol of a member with a computed name while
  another task was still adding its declarations. Readers now wait for the member table.
- **Errors queued late.** tsgo runs missing-property errors at the end of a file and drops any that running them
  queues. Whether it reports the error in `a.ts` of `selfReferencingObjectLiteralErrorSharedChecker` depends on which
  file comes first. The store now runs them all, so that test joins the list of expected differences.
- **Order-dependent results.** After a cycle, a limit, an error dropped while printing a type, or a wait cycle, the
  program is checked again by one task.

tsgo itself printed the same output with `--singleThreaded`, four and eight checkers on 465 configs from VS Code,
t3code and the TypeScript compiler. Its reference baselines are single-threaded, so that is the output to match.

| Check | Runs | Result |
| --- | ---: | --- |
| Conformance corpus, 3 to 16 threaded tasks | 8 | the ten listed differences each time, as with one task |
| 465 configs, 4 and 16 threaded tasks | 1,860 | no config varied; 464 match tsgo |
| 464 configs, 4 and 8 threaded tasks, overloaded host | 9,587 | no config varied |
| Four of the varying tests on their own, 4, 8 and 16 tasks | 6,000 | one output per test |

The config that differs is t3code's `tsconfig.base.json`, which the store orders differently on any number of tasks:
two errors among 46,039 lines name another union member.

Rechecks are rare in real projects. The TypeScript compiler's `tsconfig-base.json` is rechecked every time. Among the
others it happened once in the 1,860 runs and once in the 9,587, where a type's base constraint led back to itself only
in the order those threads took. The first version also rechecked when two tasks each waited for the other's variances,
once in about 90 runs of VS Code on an overloaded host. In a build that never waits for another task's variances,
9 to 67 types per run were measured twice, and the output of VS Code, t3code and the corpus stayed the same.
The conclusion that every starting point gave the same result was too broad. See the
[overlapping cycles in TanStack Table](#overlapping-variance-cycles-in-tsgo-2026-12-27).

ThreadSanitizer reported no races on the t3code server, the store's unit tests, or 40 runs of five small programs that
also check the library files. Unpinned on 128 CPUs it sometimes hung in oneTBB's idle workers while loading files,
before any checking, so those runs were pinned to a few CPUs each.

I alternated release builds on 16 physical cores of a Linux Threadripper PRO 5995WX, against `6e941dd`, with 16
threaded tasks. Other users were active on the host. Medians of 12 pairs:

| Project | Before (s) | After (s) | Faster pairs | User instructions | Peak RSS (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| t3code server | 1.220 | 1.210 | 6 | 54.6B → 54.6B | 2,566 → 2,566 |
| VS Code | 2.250 | 2.290 | 6 | 110.5B → 111.0B | 4,980 → 4,998 |

### Large array literals, 2026-12-23

Checking a long array literal took time that grew with the square of its
length ([#119](https://github.com/kenn-io/tspp/issues/119)). Two steps did
work for every element that tsgo does not do. `getContextualType` searched
the array from the start for each element, where tsgo uses a binary search.
`removeSubtypes` copied the whole list of element types before it compared
each one.

These are user instructions, in billions, for a file with one array of
`{id, name}` rows. I used release builds with `--singleThreaded`. The middle
column has only the first fix.

| Elements | tsgo | Binary search only | Both fixes |
| ---: | ---: | ---: | ---: |
| 50,000 | 4.2 | 3.2 | 2.2 |
| 100,000 | 7.7 | 7.8 | 3.8 |
| 200,000 | 12.5 | 22.8 | 7.1 |
| 400,000 | 24.7 | 75.5 | 13.7 |

At 400,000 elements tspp took 1.8 seconds and tsgo took 4.5. With the first
fix alone it took 14.7. At 100,000 elements it took 24.6 seconds without
either fix. Other jobs were running on the host, so the times are rough.

To look for other cases like this, I generated 72 kinds of source, such as
long unions, switches, classes and argument lists, and compared the
instruction counts of the two checkers. Before the fixes, tspp ran up to 3.5
times tsgo's instructions on arrays of 8,000 objects. On the other kinds that
cost enough to measure, it ran at most about 30% more. I then checked the 39
cheapest kinds with 80,000 items and both fixes. tspp ran fewer instructions
than tsgo on all of them. Every output matched tsgo's.

### Unused allocator pages, 2026-12-24

After a check with 16 store tasks, 652 MiB of the t3code server's resident
memory and 814 MiB of VS Code's had never been written. I stopped the process
at exit and looked for resident pages that held only zeros.

Almost all of it was in mimalloc's 4 MiB pages. Each thread keeps one of these
for every block size it uses between 64 and 512 KiB, about 15 sizes. Most of
the pages held one to three blocks. On t3code, for example, 105 MiB was
reserved for 160 KiB blocks and 10 MiB of it was in use. Transparent huge pages
make the empty parts resident too. The arenas wasted very little.

Building mimalloc with `MI_ENABLE_LARGE_PAGES=0` gives each block above 64 KiB
its own allocation.

With 16 threads I ran three release builds at once on separate sets of 16 cores
of a Threadripper PRO 5995WX and rotated the sets for 10 or 11 rounds. The
third build was a copy of the old one, to show the noise. Time and cycles are
medians of the per-round ratios.

| Project | Mode | Peak RSS (MiB) | Wall time | User cycles | Faster rounds |
| --- | --- | ---: | ---: | ---: | ---: |
| VS Code | 16 checkers | 5,269 → 4,991 | +0.2% | +1.5% | 3 of 10 |
| VS Code | 16 store tasks | 4,994 → 4,558 | +2.3% | +2.5% | 5 of 11 |
| t3code server | 16 checkers | 4,370 → 4,137 | +0.9% | +1.1% | 2 of 10 |
| t3code server | 16 store tasks | 2,567 → 2,187 | 0.0% | -1.0% | 5 of 11 |

The two copies of the old build differed by up to 1%. An earlier set of 40
pairs, 10 for each row, had the new build faster in 14. So the change probably
costs about 1% of the time. Instruction counts and output are the same.

Single runs of the other modes:

| Mode | VS Code peak RSS (MiB) | t3code peak RSS (MiB) |
| --- | ---: | ---: |
| `--listFilesOnly`, 16 cores | 2,439 → 2,192 | 990 → 849 |
| Default, 4 checkers | 4,505 → 4,240 | 2,841 → 2,648 |
| `--singleThreaded` | 3,775 → 3,757 | 1,718 → 1,698 |

Turning huge pages off (`MIMALLOC_ALLOW_THP=0`) saved more, 942 MiB on VS Code
and 785 MiB on t3code with 16 store tasks, but earlier measurements showed that
checking gets slower.

### Packing the type ranks, 2026-12-24

In store mode each task remembers how the types it has compared sort. It kept
these 24-byte ranks in pages of 64 consecutive type ids, but a task ranks few
of the ids in each page. With 16 tasks the pages took 105 MiB on VS Code and
82 MiB on the t3code server. An earlier count found about 14 and 10 MiB of
finished ranks.

The pages now hold a 4-byte position for each id, and the ranks sit next to
each other in a separate array.

I ran three release builds at once on separate sets of 16 cores and rotated
the sets for eight rounds. The third build was a copy of the first, to show
the noise. Each run used 16 threaded store tasks.

| Project | Peak RSS before (MiB) | Peak RSS after (MiB) |
| --- | ---: | ---: |
| VS Code | 4,989 | 4,931 |
| t3code server | 2,565 | 2,513 |

The output is the same. User cycles rose by about 1%, no more than between the
two copies of the old build. The default checker pool does not use ranks.

### Reusing inference contexts, 2026-12-25

A checker makes an inference context, with one record per type parameter,
each time it infers type arguments. Go's garbage collector frees them. tspp
kept them all until it exited, about 400,000 on each project. A checker now
uses a context again after the call that made it, unless a type, symbol or
signature can still reach one of its mappers. That is rare: 94% of the
contexts could be reused on t3code and 91% on VS Code.

The fields that can keep a mapper have their own type, `StoredMapper`, which
marks the mapper when it is assigned. A released context is also cut off from
its mappers, so a mark that is missing causes a crash, not a wrong result. I
checked this with a build that ignored the marks. It crashed on both projects.
AddressSanitizer builds do not reuse contexts and report any access to a
released one.

Peak memory in MiB, release builds on a Linux Threadripper PRO 5995WX. The
rows for the store are medians of two runs, and the others are single runs.

| Project | Mode | Before | After |
| --- | --- | ---: | ---: |
| t3code server | one checker | 1,703 | 1,584 |
| t3code server | 4 checkers | 2,525 | 2,343 |
| t3code server | store, 16 threads | 2,127 | 2,010 |
| VS Code | one checker | 3,770 | 3,660 |
| VS Code | 4 checkers | 4,149 | 4,042 |
| VS Code | store, 16 threads | 4,482 | 4,382 |

User instructions changed by less than 0.2%, about as much as between two
copies of the same build. The host was too busy to compare times. The output
was the same with one checker and with the store on 16 threads.

### Matching tsgo's order in the store, 2026-12-26

tsgo breaks ties by type id, the order in which it made the types. Store
tasks make types in a different order on every run, so the store breaks ties
by content instead. I ran the store on one task with tsgo's ids and counted
how often the content rules agree with them.

**Union order.** On VS Code and t3code, leaving out types with equal content,
the content rules were no better than chance. Most tied pairs were of two
kinds:

- The fresh and regular types of one literal. tsgo makes the regular one
  first. A hash of the content decided, and was wrong for half of them.
- Object types from spreading a union. They share a symbol, and the taller
  type or the hash decided. tsgo makes them in the order of the constituents.

The store now follows tsgo in both cases. Before, `{ ...u, ...v }` with two
unions listed its types in a scrambled order in errors. This was the cause of
the one config of 465 that differed, t3code's `tsconfig.base.json`.

**Nesting.** `isDeeplyNestedType` counts a type only if it is newer than the
last one with the same identity. The store takes a type at least as tall as
the last to be newer. This is already close: it was right for every pair where
one type contains the other. Decisions that differ from tsgo's, of those with
enough matches for order to matter:

| Rule | VS Code | t3code server | Conformance |
| --- | ---: | ---: | ---: |
| Height | 4,617 of 137,202 | 6,306 of 88,685 | 138,298 of 588,278 |
| Height, and methods are newer (used) | 4,599 | 6,306 | 138,366 |
| A shorter type is older only if the last was built from it | 10,416 | 11,433 | 216,994 |

A method's type is instantiated when a relation reaches it, so it is newer
than the type before it. That rule fixes two conformance tests. In one,
`inferenceFromUnionOfTypeParameterAndPromiseLike`, tsgo gives the same answer
in any order, so the store was simply different.

**The eight that remain.** tsgo has a test mode, `TS_CHECK_ORDER_FUZZ`, that
asks for types in random orders before it checks a file. With 60 orders each,
it changed tsgo's own errors in six of the eight tests.

- `nestedGenericArrayAssignabilityAfterErrors`: no change in 1,260 orders, but
  the tsgo command prints all four errors, as the store does. Its baseline
  has two.
- `inferenceThroughGenericAliasCallSignature`: no change in 1,260 orders.
  Using the types earlier in the file makes tsgo's first error the same as the
  store's. I found nothing that changes the second, which the store does not
  report.

| Check | Result |
| --- | --- |
| 465 configs, 4 and 16 threaded tasks | all match tsgo (464 before) |
| Conformance, one task and four threads | 14,069 of 14,077 (14,067 before) |
| Conformance, default checker pool | 14,077 of 14,077 |

User instructions fell by 0.0% to 0.7% on both projects, with one task and
with 16 threads. Peak memory changed by less than 1%.

### Comparing the store with tsgo on 24 more projects, 2026-12-26

The 465 configs came from three codebases, so I compared 2,246 more, every
`tsconfig*.json` in 24 public projects, most of them libraries with difficult
types: Effect, zod, tRPC, TanStack Query, Router and Table, Vue, Drizzle,
Kysely, Hono, Playwright, Nest, TypeORM, Excalidraw, tldraw, fp-ts, type-fest,
RxJS, ArkType, XState, Redux Toolkit, Remeda, Valibot and Astro. I installed
dependencies without running scripts, and three installs failed. That is
useful here, because missing modules give many errors: tsgo printed 171,353
lines for 1,930 of the configs.

| Mode | Configs that match tsgo |
| --- | ---: |
| Default checkers, one thread | 2,246 |
| Store, 4 and 16 threads, before | 2,238 |
| Store, 4 and 16 threads, after | 2,240 |

**False errors.** On both XState configs that differed, the threaded store
reported two circular return types that tsgo does not. tsgo finds these cycles
as well, but only while it checks later files. By then it has collected the
diagnostics of the file they are in, so it never prints them. When the store
rechecks a program with one task, it checked every file before it collected any
diagnostics. It now collects each file's as it goes.

**What still differs.**

- Two TanStack Router configs and three from type-fest report the same errors
  with a different explanation. The rule for deeply nested types decides them.
  With tsgo's type ids they match.
- RxJS has 22,030 errors with the store, at every thread count. The
  explanation under some of them varies between runs. tsgo also varies: it has
  22,031 errors with one checker and 22,030 with four.

**Rechecks.** With four threads, 72 configs in 16 projects were checked again
by one task. In 63 of them a base constraint led back to itself. These
programs gain nothing from the store.

### Overlapping variance cycles in tsgo, 2026-12-27

On [TanStack Table at 1c9b275](https://github.com/TanStack/table/tree/1c9b27536fba1a39c809392a47a0554dbcabbf9e/packages/table-core),
the pinned tsgo (7.1.1-rc, `7528064209`) checks `packages/table-core/tsconfig.json` cleanly with
`--singleThreaded`. With `--checkers 6` it can report TS2345 at
`src/core/headers/buildHeaderGroups.ts(138,30)`. I also saw that error with 12 and 24 checkers.

The `--generateTrace` output shows two answers for the last type parameter of `Header_Core` in the same
six-checker run. Starting from `Cell` in `coreCellsFeature.ts` gives `out`, as in the single-checker run.
Starting from `Header` in `constructHeader.ts` gives `in out`. Restarting a cycle at its smallest symbol
doesn't settle the order in which the checker encounters overlapping cycles.

Use one tsgo checker in program order as the reference for every store task count. The default pool still
tracks tsgo with the same number of checkers. The small `CheckerStore.OverlappingVarianceCyclesFollowFileOrder`
test exercises both entry points by swapping the files.

### Checking the store in program order, 2026-12-27

Keep `--store` opt-in for now. It met the time targets on t3code and VS Code. Across 24 other
projects, a second pass on a few expensive configs outweighed the savings everywhere else.
At four workers the release store took 37% longer in total than the pool. Most of the extra
time went to checking again on one thread.

The store now passes all 14,077 configurations on the conformance list, including the eight previously
excluded. I ran the release build with one task, four tasks taking turns, 4, 16 and 64 threaded tasks,
and a discarded first pass. The runner skipped the same 1,762 unsupported configurations. Many tests have
only one file to check. Adding an unrelated file before and after the eight cases also gave the same
diagnostics as the single-threaded tsgo command.

**Where order matters.** In a nested generic, tsgo counts repeated types that get newer. Resolving a
property can make an inner type after the outer one, even when the inner type is shorter. Two workers
can make those types in either order. The difference can change an inferred type to `unknown`, hide an
error or change the property named in the explanation.

A worker knows which types it made in the current file and in what order. It still estimates age by
height between types it picked up elsewhere. Each worker measures variance with its own marker types.
If measurements disagree in a way that affects a comparison, or a worker sees a potentially
order-dependent error or inference, the program uses one ordinary checker. Workers finish active files
to release their claims and stop taking new files. The second pass starts with empty caches and collects
each file's diagnostics before moving on to the next one.

To find out whether a project needs a second pass, build with the existing census counters.

```sh
cmake --preset census
cmake --build build/census --target tspp
TSPP_CENSUS_OUT=build/store.tsv build/census/src/driver/tspp --store --checkers 4 \
  --noEmit --incremental false --composite false -p path/to/tsconfig.json
python3 tools/census/summarize.py build/store.tsv
```

`store_recheck` counts discarded passes in the `<none>` row, once per program that retried.
`store_order_warning` counts warnings in the file being checked. Several files can raise warnings
before the workers stop. Conflicting variances can force a retry after the workers finish even
without a warning in any file. Counting events changes the schedule, so time the release build.

For example, in a four-task census of type-fest with dependencies installed, the TSV showed two
warnings in `test-d/apply-default-options.ts` and one retry for the project. The compiler reported
no errors. On t3code server and VS Code both counters were zero.

On Table core I saw a retry in all 108 runs, 12 each at 2, 3, 4, 6, 8, 12, 16, 24 and 32 tasks.
All were clean. On t3code server an earlier build retried once in 48 runs. At 24 tasks it discarded
work on 476 of 1,518 files and took 9.47 s. With the current changes I saw no retries in the same
48 runs or in another 100 runs each at 4, 16 and 24 tasks. All matched the reference. A schedule
that rarely triggers a retry can still matter for latency.

**Where work went away.** A single task needs neither shared intern tables nor another task's symbol
links. It can use its own type ids to order unions and decide when to stop recursion. The store also
uses two shortcuts from the pool for conditional inference. The first reuses an entry in the current
inference's visited pairs. The second skips impossible matches when a conditional is already known to
stay conditional after normalization. An instrumented build ran the full comparisons as well and
checked their results and side effects.

Symbol keys and node keys occupy different parts of a file's key range. Pairing three symbol tables
with three node tables lets each pair use one array per task and one set of committed pages. The
tables still have separate accessors so callers identify which kind of result they expect.

**Checking the result.** In both the release build and the PGO and BOLT build, the store matched
`tsgo --singleThreaded` on all 2,711 configs at each of `--checkers 1`, `4`, `16` and `64`. I compared
the exit status and the SHA-256 of stdout and checked that stderr was empty. Both compilers ran
from the directory containing the config with `-p` and
`--noEmit --pretty false --incremental false --composite false --noErrorTruncation --diagnostics false
--extendedDiagnostics false`.

- VS Code (136 configs at `9cf0128b98`), t3code (313 at `9bd1d8009a`) and TypeScript (16 at
  `c63de15a99`) accounted for 465 configs. Of those, 429 had diagnostics.
- The [24 other projects](store-corpus-2026-12-27.csv) accounted for 2,246 configs, every tracked
  `tsconfig*.json`. Of those, 1,930 had diagnostics. Some include errors from missing dependencies.
  I used `pnpm install --frozen-lockfile --ignore-scripts` or `npm ci --ignore-scripts` where the
  CSV names a package manager. Four projects had no dependencies installed.

I repeated 214 of those configs with dependencies installed for ArkType, Zod, Nest and type-fest.
For Zod I used pnpm with the workspaces in `package.json` and let it resolve missing packages in the
lockfile. All 214 matched in both builds at all four counts, including the 32 that checked cleanly.
Installing the dependencies exposed two problems.

- On type-fest, both the pool and the store gave `unknown` for `{ [K in T as string]: K }[string]`
  when `T` was `never`. The mapped type has to visit the key once. It can still make a string index
  signature, with value type `never`.
- Two Zod configs trace module resolution. Two imports can find the same package. Whichever goes
  first fills the cache and gets a different trace message. The store now loads files in order when
  tracing is on, then checks them in parallel.

Clang ThreadSanitizer found races when two files reached the same expression, accessor, JSX factory,
module or enum. The checker now claims the expression or symbol while resolving it and publishes
single fields atomically.

I also split recursive types, functions and initializers across pairs of files so that workers
could enter the same cycle from opposite sides. When two interfaces extended each other, a worker
that could no longer wait took a private copy of the other worker's data and cleared the unfinished
fields. Copying those fields was itself a race. The reader now checks which fields are ready before
it copies anything. Checking only the final diagnostics missed this problem because the program
discarded the first pass.

Other examples involved circular return types, annotations, enum members, closures and generic
aliases. The checker keeps assignment positions private to the worker that walked the function.
It publishes an alias's parameters with its instantiation map. In a wait cycle, the worker can
temporarily use the error type for a return type or an unknown enum value. The single checker
recomputes the result.

I ran 51 variations under both Clang and GCC ThreadSanitizer. The tests used 12 or 16 files per
program, 2 to 16 tasks and extra runs of the two cases involving closures and generic aliases.
All 1,268 runs per compiler matched single-threaded tsgo with no sanitizer reports.
Both compilers also passed the conformance list under ThreadSanitizer with 4 and 16 threaded tasks.
With Clang I checked Table core, t3code server, VS Code and type-fest under ThreadSanitizer as well.
All four matched the reference without a sanitizer report.

I generated 32,700 small programs to stress variance. Each had a file of mutually recursive generic
interfaces and three files making assignments that entered the cycles in different places. I varied the
edges, made some references function parameters, and changed the order of members and interfaces.
With two to four tasks, the store at `943fb6e` differed from tsgo on 6,783 programs in this run.
The new store matched on all 32,700. It rechecked 29,380, including 6,511 of the previous misses.
The other 272 matched on the first pass. This set deliberately concentrates the hard cases. The
exact counts vary with the schedule.

Another 60,000 generated cases varied nested arrays, generic references and aliases. Some files
accessed an inner type before another file tried to infer its arguments. The store matched the
reference on all of them and rechecked 24,169. These counts include different programs that
can produce the same types.

**Worker reuse.** The store now runs tasks on the same TBB pool that parses and binds files. Previously
each task started a thread that started a second thread with a large stack. At 16 tasks, reusing workers
cut peak RSS from 2,000 to 1,923 MiB on t3code and from 4,337 to 4,279 MiB on VS Code. Across four
and 16 tasks, wall times changed by at most 2.5% in either direction. I used the same six-round method
as for the two large projects below, changing only how the store ran its tasks.

One worker may run several tasks in succession. With the process restricted to a single CPU, the
prototype matched tsgo on 679 configs at 4 and 64 tasks. I also checked eight files with 5,000 or more
nested calls each, asking for up to 64 tasks with one, two or eight CPUs available.

#### What a second pass costs

I used 16 physical cores of one AMD EPYC 7763 socket on Linux, with a 16-CPU quota. Other work
ran on the machine. The timing runs used the same flags as the output comparisons. Each check
started a new process. Release means Clang 21 with `-O3` and ThinLTO.

For PGO and BOLT I ran `scripts/pgo.sh` with the TypeScript compiler config at `c63de15a99`.
Clang trained on the conformance suite and that config. BOLT trained on the config. Neither
trained on VS Code or t3code. BOLT warned of seven object hash collisions during instrumentation
and four during layout. The [benchmark page](../benchmarks.md) reports a separate run.

**24 projects.** I ran each of the 2,246 configs three times in each mode at four workers. I
rotated the order of the modes for each config and each round. The table gives the median of
the three round totals in seconds, including process startup and capturing diagnostics. I timed
one check at a time. Each row has its own median, so rows need not add up. A separate run with
a counter identified which configs retried. That set can change with the schedule.

| Release at 4 workers | Configs | Store at `943fb6e` | Store | Pool |
| --- | ---: | ---: | ---: | ---: |
| All | 2,246 | 217.08 | 188.31 | 137.58 |
| Retried in the separate run | 59 | 116.62 | 90.71 | 37.85 |
| Others | 2,187 | 100.45 | 97.57 | 99.68 |
| Clean | 316 | 34.18 | 33.93 | 22.07 |
| Clean and retried | 15 | 20.26 | 20.02 | 8.05 |
| All three modes matched the reference | 2,238 | 162.23 | 161.94 | 124.64 |

Every store check on the new build matched the single-checker reference. The old store differed on
six configs and the new pool on three, with one in common. All 6,738 pool checks matched tsgo
with four checkers, including the differences on RxJS, Drizzle and Table's declaration test.
Even on the 2,238 where all three agreed, the store took 30% longer than the pool. The 59 configs
that retried accounted for more than the whole gap on the full set. They included 29 of the 52
configs that took at least 250 ms in the pool. On the other 2,187 the store took 2% less time in
total.

With PGO and BOLT I ran four rounds. Each mode occupied each position once per config. The
same separate run identified retries at each worker count. The totals below are medians in
seconds. All 17,968 store checks matched single-threaded tsgo and all 17,968 pool checks matched
tsgo at the same count.

| PGO and BOLT | Store, 4 | Pool, 4 | Store, 16 | Pool, 16 |
| --- | ---: | ---: | ---: | ---: |
| All 2,246 configs | 157.32 | 116.26 | 154.11 | 100.63 |
| Retried (59 at 4, 61 at 16) | 72.40 | 30.59 | 72.41 | 19.70 |
| Others | 84.87 | 85.70 | 81.74 | 80.90 |
| All 316 clean configs | 27.70 | 18.38 | 26.74 | 14.89 |
| Clean and retried (15 at 4, 16 at 16) | 15.66 | 6.45 | 15.76 | 4.19 |

At 16 workers the pool got faster and the store spent almost as long on the configs that retried.
Even on the clean configs the gap grew. The [project results](store-corpus-2026-12-27.csv) give
the commit, dependency setup and timings for each repository. Columns without a build or worker
count use release at four workers. A mismatch counts a config once if any round differed from
single-threaded tsgo, including the expected differences for the pool.

**Time in the second pass.** I added timers around semantic checking in a release build and
ran another three rotated rounds on the 59 configs. At four workers, 56 or 57 retried in each round.
At 16 workers, 57 or 58 did. The first-pass and retry times below cover only the checks that
actually retried. The total includes all 59, with loading, binding and writing diagnostics.
Each column gives the median total in seconds.

| Mode | Total | Discarded first pass | Of which, freeing the store | Checking again |
| --- | ---: | ---: | ---: | ---: |
| Store, 4 workers | 90.04 | 9.76 | 0.14 | 76.85 |
| Store, 16 workers | 88.93 | 8.31 | 0.25 | 77.03 |
| Pool, `--checkers 1` with parallel front end | 80.97 | | | |

At four workers the second pass alone took twice as long as the ordinary four-checker pool took
for the whole set. Even detecting every retry before starting the first file would leave that cost.
The [individual results](store-rechecks-2026-12-27.csv) show four-worker medians in seconds,
how often each config retried and which warnings fired when allowed to finish. A blank timer
means there was no timed retry. The three configs flagged only at 16 workers have no timed runs
with the extra counters.

**Reducing the cost of instantiation.** On type-fest the single checker made about three billion
pointer comparisons looking up type parameters in long tuples. It also kept clearing tables of
2,048 or 4,096 slots after caching just a few results. The mapper now indexes the initial run of
parameters with consecutive ids. When a later instantiation uses only a small fraction of a large
table, the checker shrinks it before reuse.

On [type-fest at `3e07917`](https://github.com/sindresorhus/type-fest/tree/3e079170b4a928a045d02d10af7a1c5c8c044f2c)
with dependencies installed, these two changes cut the four-worker store from 23.25 to 20.24 s
and from 187.93 to 164.34 billion user instructions. Both builds included the mapped type fix.
The pool took 7.64 s. These are medians of three rotated rounds on the root config. All nine checks
were clean. The store still spent most of its time on a single checker.

On that same project a single checker called `compareTypes` 300 million times. Sorting unions with
at least 64 members that were already in order accounted for 175 million of those comparisons.
The checker now scans large unions before sorting. It still removes duplicates in both paths.
I checked 1,800 generated programs with 61 to 512 initial members, including duplicate members and
out-of-order pairs at the end. The pool on one thread and the store with 1, 4 and 64 tasks all
matched the reference.

I isolated that change in four rotated rounds on a Threadripper PRO 5995WX, with a 12-CPU quota
and four store tasks. Median user instructions fell from 164.31 to 137.62 billion. Median wall time
fell from 25.37 to 22.79 s, with individual times from 18.42 to 29.69 s on the shared machine.
The check was clean in all eight runs. On t3code and VS Code at 4 and 16 tasks, the instruction
counts changed by less than 1%.

Back on the EPYC I measured the type-fest root config with dependencies installed. In six
rotated release rounds the four-worker store took 23.300 s before the mapper changes, 20.295 s
in the build with those changes and worker reuse, and 17.935 s with all the changes. I also ran
four rounds with PGO and BOLT. All 52 runs, including the two intermediate builds, were clean.
The table gives medians in seconds and billions of user instructions from `perf stat`.

| Build | Workers | Store time | Pool time | Store instructions | Pool instructions |
| --- | ---: | ---: | ---: | ---: | ---: |
| Release | 4 | 17.935 | 6.480 | 137.67 | 137.12 |
| Release | 16 | 17.725 | 2.630 | 143.03 | 141.93 |
| PGO and BOLT | 4 | 14.795 | 5.415 | 116.41 | 115.82 |
| PGO and BOLT | 16 | 14.660 | 2.220 | 121.26 | 119.68 |

The two modes executed almost the same number of instructions. On this project the pool can
spread that work over more cores. The store does most of it on the one checker that starts over.

**Which warnings mattered.** A retry is expensive, but keeping the first answer is unsafe. A
separate build let the first pass finish, recorded every warning and returned that pass's diagnostics.
I ran it on all 62 configs that retried with four or 16 workers, three times at each count. The first
answer differed from the reference in 25 of 372 runs. RxJS, Table core and two XState configs differed
in all six runs each. Table's declaration test differed once. Every wrong answer raised a warning
or had conflicting variance measurements.

Of the 59 configs flagged at four workers, 11 showed only nested inference across those six runs.
All 66 answers matched. The ordinary four-worker store took 16.76 s for the 11, against 6.78 s in
the pool. In the separate build without retries they took 6.00 s. These are medians of three round
totals. The last figure includes writing the warnings and comes from a separate run.

I tried those 11 at 2, 3, 6, 8, 12, 24, 32 and 64 workers. All 88 runs with retries disabled
matched the reference. So did the 88 with retries enabled, 84 of which retried.

The same warning protects real errors. I took the three programs from
`CheckerStore.NestedReferencesKeepTheInferenceCutoffAcrossFiles` and
`CheckerStore.NestedAliasesFollowTheFirstPropertyRead` and ran each 20 times at two workers.
Nested inference was the only warning in all 60 runs without retries. They missed TS2571
(`Object is of type 'unknown'`) 20 times and added it 19 times. With retries enabled the store
matched the reference every time. To save the 11 expensive checks, the checker needs to establish
whether reading a property in another file can change the order of the two types it compares.

The same caution applies when the project has no errors. On a separate Linux machine (Threadripper
PRO 5995WX, 12-CPU quota) I tested the 32 clean configs with dependencies installed. In a separate
run at four workers, eight called for a retry. These were six ArkType configs, one Zod config and
one type-fest config. Each cell below gives the median total in seconds over three rotated rounds.
Medians for separate groups need not add up. The machine was busy.

| Configs | Count | Store at `943fb6e` | Store | Pool |
| --- | ---: | ---: | ---: | ---: |
| All | 32 | 78.04 | 44.16 | 17.96 |
| Called for a retry | 8 | 69.33 | 42.69 | 16.20 |
| Others | 24 | 8.71 | 1.46 | 1.76 |
| Clean on every build | 31 | 40.01 | 23.01 | 9.81 |

The old store gave errors on type-fest in all three rounds. Both modes of the new binary checked
all 32 cleanly. Even excluding type-fest, the store took more than twice the pool's time.

All eight were clean even with the retry disabled in three runs each at 4 and 16 workers. Every
one of the 48 runs hit at least two places that request a retry. On ArkType the first warning
came from a cycle while resolving a union's base constraint. On type-fest the checker also saw
recursive comparisons, nested inference and the 1,000-step limit on conditional types. Relaxing
any one of those checks would have saved no retries on this set.

#### Two large projects

Medians of six rotated rounds on `t3code/apps/server` and `vscode/src`, in seconds and MiB of peak
RSS from GNU time. The first store column is the release build at `943fb6e`. The other two columns
use the same new binary, with and without `--store`. The first row for each project uses
`--singleThreaded` for the whole compiler. The others use `--checkers N` and a parallel front end.
All 108 runs matched the single-checker reference.

| Project | Workers | Store at `943fb6e` | Store | Pool |
| --- | ---: | ---: | ---: | ---: |
| t3code server | 1 | 9.900 s / 1,740 | 9.530 s / 1,645 | 9.220 s / 1,597 |
| | 4 | 2.845 s / 1,901 | 2.820 s / 1,860 | 4.505 s / 2,466 |
| | 16 | 1.095 s / 2,027 | 1.080 s / 1,925 | 2.990 s / 3,994 |
| VS Code | 1 | 23.470 s / 4,066 | 21.940 s / 3,738 | 21.175 s / 3,665 |
| | 4 | 5.895 s / 4,214 | 5.885 s / 4,135 | 5.920 s / 4,098 |
| | 16 | 2.055 s / 4,380 | 1.940 s / 4,276 | 2.165 s / 4,874 |

The store met the [time targets](../design/parallel-checker.md#goals-and-tradeoffs) in this run.
One thread cost 3.4% more than the pool on t3code and 3.6% more on VS Code. At 16 workers the store
took 36% and 90% of the pool's time respectively, with lower peak memory on both. At four workers,
the default count, VS Code took 5.76 to 5.91 s in the store and 5.77 to 6.01 s in the pool. The
store used 37 MiB more. Small timing differences on a shared machine can be noise.

Peak memory grew by 17% on t3code and 14% on VS Code from one thread to 16, above the 10% goal.
That comparison includes parallel file loading and binding. I also tried `--checkers 1` to
keep the front end parallel, in four more rotated release rounds. All 16 checks matched. The
store took 8.605 s and 1,743 MiB on t3code, against 8.285 s and 1,695 MiB in the pool. On VS Code
it took 19.200 s and 3,807 MiB, against 18.375 s and 3,729 MiB. From that starting point the
store's peak memory grew 10.5% and 12.3% at 16 workers.

With PGO and BOLT I repeated the same six-round comparison on the new binary. All 72 runs
matched the reference. Neither project was in the training set.

| Project | Workers | Store | Pool |
| --- | ---: | ---: | ---: |
| t3code server | 1 | 7.265 s / 1,653 | 7.060 s / 1,602 |
| | 4 | 2.245 s / 1,864 | 3.460 s / 2,464 |
| | 16 | 0.925 s / 1,931 | 2.335 s / 3,995 |
| VS Code | 1 | 16.390 s / 3,744 | 15.755 s / 3,673 |
| | 4 | 4.380 s / 4,139 | 4.345 s / 4,103 |
| | 16 | 1.520 s / 4,285 | 1.720 s / 4,878 |

One thread cost 2.9% more on t3code and 4.0% more on VS Code. At 16 workers the store took
40% and 88% of the pool's time respectively. As in the release build, VS Code was close at four
workers, with a small increase in peak memory. Peak memory grew by 17% and 14% from one thread to
16, much as it did without the profiles.

In a separate instrumented release build that still used dedicated threads,
I kept the front end parallel and counted the space for links after checking. From one to two
workers, the VS Code checker's links grew from 279 to 416 MiB. Links for value symbols and type
nodes accounted for 114 MiB of the increase. The first task to compute a type publishes it there
so another task can read it before the file commits. Adding 14 more workers cost only another 11 MiB
of links. The shared tables and id registries also grew little after the second worker, from 201
to 204 MiB resident according to `/proc/self/smaps`.
