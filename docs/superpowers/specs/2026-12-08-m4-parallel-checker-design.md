# M4: the parallel checker on the shared store

The tspp design (`2026-12-05-tspp-design.md`) ends in a checker whose tasks share results through `src/store` while
the output stays identical to a single-threaded run. M4a built the store and left its decision inconclusive
(`docs/research/rust-ports-and-cpp.md`, "Store prototype (M4a)"). Since then tspp has a real private-checker
baseline, the pool ported from tsgo (#65), and measurements of what it leaves on the table. This design says how the
real checker moves onto the store, in steps that each keep the gate green and each produce a measurement.

The state the port has to move is inventoried in `docs/research/m4-checker-state-inventory.md`, with file and line
references for tspp and Bun. This document makes the decisions; the inventory is the evidence.

## Why now

Measured on current `main` (release preset, cores 96-127, see the research doc):

| Project | 1 checker: check time, types | 16 checkers: slowest, mean, total check time, types |
| --- | --- | --- |
| VS Code `src` | 13.95 s, 2.54M | 1.60 s, 1.10 s, 17.6 s, 4.38M |
| t3code `apps/server` | 6.48 s, 1.43M | 2.66 s, 1.19 s, 19.1 s, 5.17M |

A perfect split of the single-checker work would give each of 16 threads 0.87 s on VS Code and 0.41 s on t3code. The
pool loses to two things:
- **Imbalance.** Files are assigned to checkers before checking starts. On VS Code the slowest checker runs 0.5 s
  past the mean; on t3code, 1.5 s.
- **Duplicated work.** Each checker rebuilds the types its files need. On t3code the 16 checkers create 3.6x the
  types of one checker.

Neither can be fixed inside the pool. Moving a file to another checker changes the diagnostics that depend on check
order, and tsgo's `--checkers N` output is what the pool is gated against. Bun, which shares results between threads
and steals work, checks t3code in 1.30 s at 16 threads against tspp's 2.94 s, while being slower on one thread.

## Goals

1. **Identical output.** In store mode, diagnostics are byte-identical to `tsgo --singleThreaded` at the pin, at 1,
   4, 16 and 64 threads, on every gate project and the conformance corpus, under TSan, and under a seeded
   forced-commit-order mode.
2. **One thread costs at most 5% more** than the pool at one checker, on VS Code and t3code, PGO and BOLT builds
   alternated. Single-threaded speed is the other front this project presses on, so M4 must not give it back.
3. **Scaling.** At 16 threads, store mode's wall time is at most 0.6x the pool's on t3code and no worse than the
   pool's on VS Code. The product target stays the parent design's: Bun's wall time or better on
   duplication-heavy projects.
4. **Memory.** Peak RSS at 16 threads is at most the pool's at 16 checkers, and grows less than 1.3x from 1 to 16
   threads.

## Non-goals

- Changing the pool. `--checkers N` stays the mode that matches tsgo's `--checkers N` checker for checker, gated by
  `tools/oracle/run-check.sh`. tsgo's multi-checker output differs from its single-threaded output (12 more
  diagnostics on VS Code), so store mode gets its own flag and its own gate.
- The language server, incremental checking and emit.

## Decisions

- **Follow the inventory's order** (its section 4): a census, then dense keys and accessors, then a frozen prelude,
  then the store with one task, then several tasks with conservative trust, then Bun's finer rules one at a time.
  Each step ships as one or more PRs with the full gate.
- **Steps 1 and 2 must pay for themselves on one thread.**
  - Step 1 replaces link reads that allocate with plain lookups, and radix pages of pointers with dense per-field
    arrays.
  - Step 2 builds the startup types and global symbols once per program instead of once per checker.

  Each is measured on one thread and at 16 checkers against `main` before it merges. A step that costs single-thread
  time needs that cost to buy a later step's gain, written down in its PR.
- **Conservative trust first.** In step 4, any order-dependent event in a file sends the file to the serial last
  round:
  - limits and cycles;
  - variance restarts;
  - type-id tie-breaks between types made by different tasks;
  - check-once flags;
  - diagnostics in earlier files;
  - cross-file deferral.

  Rules that let a task trust such results come later, each with a test that reproduces the order it guards. This
  makes correctness a property of the fallback, not of every rule.
- **Type ids in output are settled by measurement, not assumed.** tsgo orders union members by creation id
  (`compareTypes`), so ids reach printed messages. Bun replaced creation order with a content order that is not
  tsgo's. The census (step 0) counts cross-task tie-breaks on real projects and the corpus:
  - **Rare:** they stay last-round events.
  - **Common:** a content order has to be proven, on the whole corpus, never to change tsgo's output, before step
    4's design is final.
- **Diagnostics travel with entries.** A query-frame stack around tsgo's resolution points (`pushTypeResolution`,
  `checkExpressionCached`, `resolveCall`) attaches a diagnostic to the cached result whose computation reported it.
  It is built in step 3, where one task makes every entry win, so the bookkeeping is tested before it matters.

## Steps and their measurements

| Step | Change | Measured | Gate |
| --- | --- | --- | --- |
| 0 | Temporary counters for order-dependent events and duplicated misses per table | Last-round share, tie-break frequency, which tables carry the duplication | None (not merged) |
| 1 | Dense node and symbol keys; non-allocating link reads; accessors for lazy fields; id registries | One-thread time and RSS; link-store memory | Unchanged |
| 2 | Frozen prelude built once per program | RSS per checker; construction time; overlay read cost | Unchanged, pool at 1, 4, 16 |
| 3 | Store mode, one task, commits per file | The real checker's store overhead (goal 2) | Store mode equals `--singleThreaded` |
| 4 | Several tasks, conservative trust, last round | Goals 3 and 4; last-round share; discarded work | Goal 1 |
| 5+ | Bun's finer rules, one at a time | Last-round share before and after | Goal 1 |

Step 0's results go into the research doc and decide the order of tables in steps 1 and 4.

## Risks

- **Transient symbols and mutable symbol tables** are the largest change to tsgo's code shape (inventory 2.3). tspp
  keeps the shape by publishing a transient symbol only as part of the memo entry that finishes it.
- **The last round may be large.** If most files hit an order-dependent event, conservative trust buys little and
  step 5's rules carry the result. Step 0 measures this before any code moves.
- **Memory.** M4a's synthetic workload grew 1.43x from 1 to 16 threads. Steps 1 and 2 are expected to cut the pool's
  memory first, which gives step 4 room.
