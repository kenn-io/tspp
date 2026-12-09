# M4: the parallel checker on the shared store

The tspp design (`2026-12-05-tspp-design.md`) ends in a checker whose tasks share results through `src/store` while
the output stays identical to a single-threaded run. M4a built the store and left its decision inconclusive
(`docs/research/rust-ports-and-cpp.md`, "Store prototype (M4a)"). Its rule was to recalibrate the synthetic workload,
or build trace replay, before deciding. This design replaces that rule with measurements on the real checker: step 0
counts what the synthetic workload could only estimate, and step 3 measures the store's single-thread overhead on
the checker itself. Since M4a, tspp has a real private-checker baseline, the pool ported from tsgo (#65), so the
real checker can be measured directly. This design says how the checker moves onto the store, in steps that each
keep the gate green and each produce a measurement.

The state the port has to move is inventoried in `docs/research/m4-checker-state-inventory.md`, with file and line
references for tspp and Bun. This document makes the decisions; the inventory is the evidence.

## Why now

The research doc's section "Checker pool: per-checker time at `129d478`" has one session's run (medians of three
rounds):

| Project | 1 checker: check time, types | 16 checkers: wall, slowest, mean, total check time, types |
| --- | --- | --- |
| VS Code `src` | 13.54 s, 2.54M | 2.12 s, 1.73 s, 1.22 s, 19.5 s, 4.38M |
| t3code `apps/server` | 6.25 s, 1.43M | 2.64 s, 2.48 s, 1.16 s, 18.5 s, 5.17M |

A perfect split of the single-checker work would give each of 16 threads 0.85 s on VS Code and 0.39 s on t3code. The
pool loses to two things:
- **Imbalance.** Files are assigned to checkers before checking starts. On VS Code the slowest checker runs 0.5 s
  past the mean; on t3code, 1.3 s.
- **Duplicated work.** Each checker rebuilds the types its files need. On t3code the 16 checkers create 3.6x the
  types of one checker and spend 3.0x its check time.

Neither can be fixed inside the pool. Moving a file to another checker changes the diagnostics that depend on check
order, and tsgo's `--checkers N` output is what the pool is gated against. Bun, which shares results between threads
and steals work, checked t3code in 1.30 s at 16 threads against tspp's 2.94 s in the dashboard round at `129d478`,
while being slower on one thread.

## Goals

Each goal is measured as M4a measured its goals: alternating rounds on an otherwise idle core range, paired ranges
reported, release preset as the primary build and the PGO plus BOLT build as a check. Both builds are compared at
the same commit, against the pool at that commit. A goal whose paired range straddles its limit is inconclusive and
is rerun before it is called met or missed.

1. **Deterministic output and parity.** `--singleThreaded` and `--checkers N` stay byte-identical to `tsgo` at the
   pin. In store mode (which adopts Bun-style structural content and nesting order, as settled by step 0):
   - diagnostics are byte-identical to store mode's own 1-thread run at 1, 4, 16 and 64 threads, and under a seeded
     forced-commit-order mode;
   - diagnostics match `tsgo --singleThreaded` at the pin on VS Code `src` (0 differences measured in step 0) and
     differ only at documented union-order sites on t3code `apps/server` (1 diagnostic in `GitLabCli.ts`, also
     triggered by seeded tie-breaks in step 0 part 1);
   - every conformance configuration outside the pinned creation-order allowlist (10 of 14,077 configurations measured
     in step 0: 3 from content order, 7 from nesting order) matches tsgo's baseline at 1 and 16 threads, and all
     14,077 match store mode's 1-thread output at 16 threads;
   - TSan reports nothing on a TSan build of `tspp` checking t3code at 16 threads and a conformance sample.
2. **One thread costs at most 5% more** than the pool at one checker, on VS Code and t3code.
3. **Scaling.** At 16 threads, store mode's wall time is at most 0.6x the pool's on t3code and no worse than the
   pool's on VS Code. The product target stays the parent design's: at most half of Bun's wall time on
   duplication-heavy projects. M4 is the step that makes it reachable, not the step that reaches it.
4. **Memory.** Peak RSS at 16 threads is at most the pool's at 16 checkers. Step 4's gate allows growth up to 1.3x
   from 1 to 16 threads. M4's exit target stays the parent design's: under 1.1x.

When goal 1 holds, store mode becomes tspp's default parallel mode. `--singleThreaded` and `--checkers N` stay for
exact parity with tsgo.

## Non-goals

- Changing the pool. It stays the mode that matches tsgo's `--checkers N` checker for checker, gated by
  `tools/oracle/run-check.sh`. tsgo's multi-checker output differs from its single-threaded output (12 more
  diagnostics on VS Code).
- The language server, incremental checking and emit.

## Decisions

- **Follow the inventory's order** (its section 4), revised with step 0's findings:
  - step 1 is split (below) and respects cross-program `SourceFile` sharing and binder-oracle ids;
  - type and nesting order use Bun-style deterministic structural rules instead of creation ids;
  - `src/store` is upgraded before step 3 to avoid hash-map local writes and mutex-per-hit interning.

  Each step ships as one or more PRs with the full gate.
- **Step 0 is complete and kept.** The census lives behind `TSPP_CENSUS` (`src/checker/census.hpp`), covering
  order-dependent events, 1-vs-16 pool table duplication (`TSPP_CENSUS_DUP_OUT`), and the content/nesting order
  probes (`TSPP_CONTENT_ORDER`, `TSPP_NESTING_ORDER`). Its measurements in `docs/research/rust-ports-and-cpp.md`
  ("M4 step 0, part 1" and "part 2") settle the ordering and table-sharing design below.
- **Bun-style structural ordering in store mode.** Step 0 showed `compareTypes` id ties hit 79-85% of check time and
  `isDeeplyNestedType` id tests hit 64-96%, making conservative last-round fallback impossible. Replacing them with
  structural rank (`height`, `lastSyntax`, `contentHash`, plus structural comparison on equal ranks) and height plus
  relation-stack push order resolved 99.5-99.8% of tie-breaks without creation IDs (the remaining 0.2-0.5% are
  un-interned identical duplicates that Step 3 hash-consing merges), producing 0 diagnostic differences on VS Code,
  1 known union-order diagnostic on t3code (`GitLabCli.ts`), and 10 differences across all 14,077 conformance
  configurations (5 of which are tsgo's own `*CheckOrder`/`*UnionOrder` tests). Store mode adopts both rules and pins
  those 10 configurations in a dedicated allowlist while keeping `--singleThreaded` and `--checkers N` on tsgo's
  creation-id order.
- **Steps that pay for themselves on one thread come first.**
  - Step 1 makes node and symbol keys dense per file and replaces link reads that allocate with plain lookups.
    Because `CachedCompilerHost` shares parsed and bound `lib.*.d.ts` `SourceFile`s concurrently across programs in
    the conformance runner, nodes and symbols store immutable **per-file** local indices rather than program-global
    offsets, and each `Program` maps file indices to table ranges. `getNodeId` and `getSymbolId` stay intact so the
    binder oracle (`binder_1.cpp:226, 295`, `ast/utilities.cpp:2022`), `compareSymbols`, and unique-symbol names
    never change. Lazily parsed JSDoc nodes (`SourceFile::lazyJSDocFactory`), reparsed clones, checker-synthesized
    nodes (`factory_`), and transient symbols route through fallback/`LOCAL` keys without adding bytes to
    `ast::Node`.
  - Step 2 builds the startup types and global symbols once per program instead of once per checker. Checker
    construction is only 0.2% of CPU at 16 checkers, so step 2 targets per-checker memory and proves the immutable
    published type plus external lazy-field overlay pattern while still gating against tsgo byte-for-byte.
  - Each step merges only without a single-thread regression beyond the run-to-run range, measured against `main`
    on one checker and at 16, unless its PR names the later step that the cost buys.
  - Id registries, `LOCAL` keys and accessors for lazy fields move to step 3 where the store uses them.
- **Conservative fallback for the tiny residual events.** With content/nesting order, provisional `signature_reentry`
  writes (eliminating 25.7% of t3code check time), and task-local storage for cut-short/unreliable relations
  (`relation_cut_short` and `relation_unreliable`, Bun's `relations_of_this_task`), step 0 measured the remaining
  order-dependent events at only **4.3% of check time on t3code** and **4.7% on VS Code**. In step 4, those
  residual events stay conservative and send their file to the serial last round:
  - limits (instantiation, conditional depth, type size, relation complexity/depth, flow depth) and resolution cycles;
  - variance restarts;
  - `compareSymbols` ties (0 on t3code and conformance, 2 on VS Code);
  - check-once flags outside the first declaring file (1.1% t3code, 0.0% VS Code);
  - diagnostics reported into earlier files (0.8% t3code, 0.0% VS Code);
  - cross-file deferral (0.7-0.8%);
  - serialization-level drops (0.0%).

  Bun's finer rules for these residual events (cycle trust, variance claims, `View::hides`, earlier-file diagnostic
  dropping, deferral tables) move to step 5+, each added only if step 4's last-round share shows it matters.
- **Upgrade `src/store` before step 3 for real checker density and duplication.** M4a's prototype (`src/store`)
  exposed three gaps that would break goal 2 (5% one-thread budget) and goal 3 (scaling on t3code) if plugged in
  unchanged:
  1. *Visited-file and cross-file local storage:* `store::Task::local_` hashes every read-miss and write into one
     map (40 ns write, 31 ns commit). Step 3 replaces that with per-table flat vectors for the visited file and
     dense 64-slot pages for other files, and keeps visited-file expression tables (`expr_type`,
     `resolved_signature`, `resolved_symbol`) task-local (`KEEPS_VISITED_FILE_LOCAL`), avoiding ~73% of AST
     write/commit traffic on VS Code where those tables duplicate only 1.05-1.15x.
  2. *Lock-free read-side typed interning:* `store::RecordStore::intern` takes a shard mutex on every lookup
     (309-768 ns) and serializes opaque `uint32_t[]` words. Step 3 replaces it with typed, program-lifetime arena
     records behind open-addressed lock-free read-side tables (locking only on miss) with a `LOCAL` bit for
     task-local types, mappers and transient symbols, and typed 32-bit handle tables (`TypeId`, `SigId`, `SymbolId`,
     arena-offset list/shape handles) plus owned `ast::DiagnosticPtr` attachment on query frames.
  3. *Sharing resolved type shapes and early publish:* Step 0 part 2 showed 80.7% of `value_symbol` misses on t3code
     (85.8% at 16 checkers) are on transient symbols created by `structured_members` (3.76x), `type_reference`
     (4.02x), `object_instantiation` (3.66x), `conditional_instantiation` (4.58x), `cached_type` (4.00x) and
     `relation` (3.15x). M4a also showed 99.85% of parallel recomputation happened in-flight before commit. Step 3
     shares resolved type shapes/members through record-keyed tables and includes a `holdBack` counter on `Task` so
     step 4/5 can publish pure record-keyed results immediately without redesigning the store.
- **Diagnostics travel with entries.** A query-frame stack around tsgo's resolution points (`pushTypeResolution`,
  `checkExpressionCached`, `resolveCall`) attaches owned `ast::DiagnosticPtr`s to the cached result whose
  computation reported them. It is built in step 3.
- **Arenas.** Published types, signatures, mappers and resolved member shapes live in program-lifetime per-worker
  arenas (as Bun does), avoiding a global arena lock; task-local (`LOCAL`) records live in per-task arenas freed on
  task end.

## Steps and their measurements

| Step | Change | Measured | Gate |
| --- | --- | --- | --- |
| 0 | Done (#72 + part 2): counters behind `TSPP_CENSUS`, pool per-table duplication, content/nesting order probes | Residual last-round share (4.3-4.7%), per-table duplication, 10/14,077 corpus delta | Unchanged; flag off by default |
| 1 | Per-file dense node and symbol indices (preserving `getNodeId`/`getSymbolId` and shared `lib.*.d.ts`); non-allocating link reads | One-thread time and RSS; link-store memory | Unchanged |
| 2 | Frozen prelude built once per program; lazy-field overlay on prelude types | RSS per checker; overlay read cost | Unchanged, pool at 1, 4, 16; TSan on t3code at 4 checkers |
| 3 | Upgrade `src/store` (flat/paged local tables, `KEEPS_VISITED_FILE_LOCAL`, lock-free read-side typed interners, `LOCAL` bit, `holdBack`, owned `DiagnosticPtr`s); id registries and lazy-field accessors; store mode with 1 task, content/nesting order, provisional `signature_reentry`, query frames | The real checker's store overhead (goal 2) | Store mode matches `tsgo --singleThreaded` on VS Code, known union-order diff on t3code, and 14,067/14,077 conformance configs; discard-and-recheck equals 1-task store mode |
| 4 | Several tasks, conservative fallback for residual events (4.3-4.7%), task-local cut-short/unreliable relations, early publish for pure record-keyed entries, last round | Goals 3 and 4; last-round share; discarded work | Goal 1 |
| 5+ | Bun's finer rules (cycle trust, variance claims, `View::hides`, mid-file commits, work-stealing scheduler), one at a time | Last-round share and wall time before and after | Goal 1 |

In step 3, every entry wins with one task, so a diagnostic attached to the wrong frame would still be published. The
discard-and-recheck mode closes that gap. It checks each file, discards the task, and checks the file again from
the published state. Output must stay identical, which exercises dropped diagnostics and diagnostics carried by
cache hits before step 4 depends on them.

## Risks

- **Transient symbols and mutable symbol tables** are the largest change to tsgo's code shape (inventory 2.3), and
  step 0 part 2 confirmed they account for 85.8% of `value_symbol` misses at 16 checkers on t3code. Sharing resolved
  `StructuredType` member shapes as immutable published records (and keeping unresolved transient symbols `LOCAL`
  until their owning memo publishes) removes that duplication without rewriting tsgo's checker structure.
- **Single-thread store overhead.** Goal 2's 5% budget requires flat visited-file storage, `KEEPS_VISITED_FILE_LOCAL`
  for expression tables, and lock-free read-side typed interning in step 3.
- **Memory.** M4a's synthetic workload grew 1.43x from 1 to 16 threads, and #74 showed global node/symbol ids inflate
  per-checker paged link stores. Steps 1 and 2 cut pool memory first and give step 4 room.
- **Noise.** This machine is shared, and one-thread ratios have varied by up to 1.25x between sessions. Goal 2's 5%
  is only measurable on an idle core range with paired rounds.
