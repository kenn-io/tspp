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

1. **Identical output.** In store mode:
   - diagnostics are byte-identical to `tsgo --singleThreaded` at the pin on VS Code `src` and t3code `apps/server`,
     at 1, 4, 16 and 64 threads, and under a seeded forced-commit-order mode;
   - every conformance configuration gives the same baseline in store mode as tspp's serial run, at 1 and 16
     threads, so the ratchet holds;
   - TSan reports nothing on a TSan build of `tspp` checking t3code at 16 threads and a conformance sample.
2. **One thread costs at most 5% more** than the pool at one checker, on VS Code and t3code.
3. **Scaling.** At 16 threads, store mode's wall time is at most 0.6x the pool's on t3code and no worse than the
   pool's on VS Code. The product target stays the parent design's: at most half of Bun's wall time on
   duplication-heavy projects. M4 is the step that makes it reachable, not the step that reaches it.
4. **Memory.** Peak RSS at 16 threads is at most the pool's at 16 checkers. Step 4's gate allows growth up to 1.3x
   from 1 to 16 threads. M4's exit target stays the parent design's: under 1.1x.

When goal 1 holds, store mode becomes tspp's default, as the parent design's goal of output identical to a
single-threaded run at any thread count requires. `--checkers N` stays for parity with tsgo's `--checkers N`.

## Non-goals

- Changing the pool. It stays the mode that matches tsgo's `--checkers N` checker for checker, gated by
  `tools/oracle/run-check.sh`. tsgo's multi-checker output differs from its single-threaded output (12 more
  diagnostics on VS Code).
- The language server, incremental checking and emit.

## Decisions

- **Follow the inventory's order** (its section 4), with two changes recorded here:
  - step 1 is split (below);
  - the last-round rule is the conservative one for every step-0 event.

  Each step ships as one or more PRs with the full gate.
- **Step 0 is kept.** The census lives behind a compile-time flag (`TSPP_CENSUS`), so its numbers can be reproduced.
  It is merged with its results in the research doc. Its duplication count covers node- and symbol-keyed tables,
  keyed by (file, position) and (file, declaration position). Type-keyed tables are not counted: `KeyBuilder` keys
  types by per-checker creation ids, which differ between checkers for the same type and would undercount sharing.
  Counting them needs a structural fingerprint, which step 3's records provide.
- **Steps that pay for themselves on one thread come first.**
  - Step 1 makes node and symbol keys dense per file and replaces link reads that allocate with plain lookups.
  - Step 2 builds the startup types and global symbols once per program instead of once per checker.
  - Each step merges only without a single-thread regression beyond the run-to-run range, measured against `main`
    on one checker and at 16, unless its PR names the later step that the cost buys.
  - Id registries, `LOCAL` keys and accessors for lazy fields cost time on one thread and pay off only with the
    store, so they move to step 3.
  - `compareSymbols` and unique-symbol names keep `getSymbolId`'s first-use order. They are not table keys, and
    changing them could change output where symbol ids tie.
- **Conservative trust first.** In step 4, every order-dependent event step 0 counts sends its file to the serial
  last round:
  - limits and cycles;
  - variance restarts;
  - type-id tie-breaks in `compareTypes` between distinct types, whoever created them;
  - `isDeeplyNestedType` decisions where the id test mattered;
  - `compareSymbols` ties;
  - check-once flags;
  - diagnostics reported into earlier files;
  - cross-file deferral;
  - serialization-level drops.

  The inventory's rules that handle some of these without the last round (earlier-file diagnostics dropped,
  check-once checks in the first declaring file, deferral through a table) move to step 5, each with a test that
  reproduces the order it guards. This makes correctness a property of the fallback, not of every rule.
- **Type ids in output are settled by measurement, not assumed.** tsgo orders union members by creation id
  (`compareTypes`), so ids reach printed messages. Bun replaced creation order with a content order that is not
  tsgo's. Step 0 counts every distinct-type tie-break on real projects and the corpus:
  - **Rare:** they stay last-round events.
  - **Common:** a content order has to be proven, on the whole corpus, never to change tsgo's output, before step
    4's design is final.

  A task's own types are not exempt. A task that did not see a type published by an earlier file creates it itself,
  possibly after a type that serial order created later.
- **Diagnostics travel with entries.** A query-frame stack around tsgo's resolution points (`pushTypeResolution`,
  `checkExpressionCached`, `resolveCall`) attaches a diagnostic to the cached result whose computation reported it.
  It is built in step 3.
- **Arenas.** Where published records live, whether in a program-wide arena (the parent design) or per-worker arenas
  that last as long as the program (inventory 2.3, as Bun does), is decided in step 3 by measurement.

## Steps and their measurements

| Step | Change | Measured | Gate |
| --- | --- | --- | --- |
| 0 | Counters behind `TSPP_CENSUS`: order-dependent events per file, duplicated misses in node- and symbol-keyed tables | Last-round share, tie-break frequency, which tables carry the duplication | Unchanged; flag off by default |
| 1 | Dense node and symbol keys per file; link reads that don't allocate | One-thread time and RSS; link-store memory | Unchanged |
| 2 | Frozen prelude built once per program | RSS per checker; construction time; overlay read cost | Unchanged, pool at 1, 4, 16; TSan build of `tspp` checking t3code at 4 checkers |
| 3 | Id registries, `LOCAL` keys and lazy-field accessors; store mode with one task, commits per file; query frames | The real checker's store overhead (goal 2) | Store mode equals `--singleThreaded`; a discard-and-recheck mode equals it too |
| 4 | Several tasks, conservative trust, last round | Goals 3 and 4; last-round share; discarded work | Goal 1 |
| 5+ | Bun's finer rules, one at a time | Last-round share before and after | Goal 1 |

In step 3, every entry wins with one task, so a diagnostic attached to the wrong frame would still be published. The
discard-and-recheck mode closes that gap. It checks each file, discards the task, and checks the file again from
the published state. Output must stay identical, which exercises dropped diagnostics and diagnostics carried by
cache hits before step 4 depends on them.

Step 0's results go into the research doc and decide the order of tables in steps 1 and 4.

## Risks

- **Transient symbols and mutable symbol tables** are the largest change to tsgo's code shape (inventory 2.3). tspp
  keeps the shape by publishing a transient symbol only as part of the memo entry that finishes it.
- **The last round may be large.** If most files hit an order-dependent event, conservative trust buys little and
  step 5's rules carry the result. Step 0 measures this before any checker code moves.
- **Memory.** M4a's synthetic workload grew 1.43x from 1 to 16 threads. Steps 1 and 2 are expected to cut the pool's
  memory first, which gives step 4 room.
- **Noise.** This machine is shared, and one-thread ratios have varied by up to 1.25x between sessions. Goal 2's 5%
  is only measurable on an idle core range with paired rounds.
