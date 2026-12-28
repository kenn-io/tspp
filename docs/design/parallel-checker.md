---
type: Explanation
title: Shared-store parallel checker design
description: Design and implementation status of the shared-store parallel checker.
generated: { by: codex/gpt-6.3-astra, at: "2026-12-28T05:12:00Z" }
---

# Shared-store parallel checker design

## Status and boundary

Today, tspp checks in parallel through `compiler::CheckerPool` (`--checkers N`), which runs `N` independent checkers
just like `tsgo`. The experimental `--store` option uses the shared-store architecture described here. It checks with
up to `--checkers N` tasks, at most one per file that needs checking. The default is 4, as in the pool, and
`--singleThreaded` gives one task.

- **The store.** The storage layer (`src/store/`) has per-table flat visited-file arrays, dense 64-slot pages,
  `KeepVisitedFileLocal`, lock-free read-side interners (`RecordStore`, `TypedInterner`, `LocalInterner`),
  `QueryFrameStack` + `DiagnosticPayload` ownership, and `holdBack` / `EarlyPublish::Allow` on `RecordTable`. It has
  ThreadSanitizer-gated unit and controlled-interleaving tests (`tests/store/`) and a synthetic workload driver
  (`bench/store/`).
  In `CheckerStoreLayout`, each file's symbol keys end before its node keys begin. So a symbol table and a node
  table with the same publication policy can share the array a task allocates for that file, and the pages that
  hold committed entries. For instance, the same cell array holds types of value symbols and types of type nodes.
- **The checker.** `CheckerStore` connects the store to `src/checker/`. It builds on immutable per-file dense keys
  (`DenseLinkStore` in `src/checker/links.hpp` and `Program::denseLayout()`), the shared `CheckerPrelude`, and
  structural ordering across tasks (`TypeRank`, `compareTypesByContent`, dense-key `compareSymbols`). A lone store
  checker keeps its links and intern tables private and uses creation order for types. `TSPP_CENSUS`
  (`src/checker/census.hpp`) counts results that depend on order.
- **Several tasks.** Tasks share types, symbols, intern tables and links (Steps 4b and 4c below). A program whose
  results may depend on the order of its files can require a second pass with one ordinary checker. The reference
  for every store task count is `tsgo --singleThreaded`. With `traceResolution` enabled, the store also loads
  files in that order so the same import gets credit for filling the package cache. The check can still run in parallel.

The full mutable-state inventory of `src/checker/` (about 286 `Checker` data members, ~50 lazy object fields, and 30
link stores) lives in [m4-checker-state-inventory.md](../research/m4-checker-state-inventory.md).

## Why independent checkers hit a ceiling

With `CheckerPool` at 16 checkers (measured at `129d478`, release preset, in
[rust-ports-and-cpp.md](../research/rust-ports-and-cpp.md)):

| Project | 1 checker check time (types) | 16 checkers wall / slowest / mean | 16 checkers total check time (types) |
| --- | --- | --- | --- |
| VS Code `src` | 13.54 s (2.54M) | 2.12 s / 1.73 s / 1.22 s | 19.5 s, 1.44x (4.38M, 1.72x) |
| t3code `apps/server` | 6.25 s (1.43M) | 2.64 s / 2.48 s / 1.16 s | 18.5 s, 3.0x (5.17M, 3.6x) |

Two costs limit the pool:

1. **Duplicated work.** Each checker owns private caches and rebuilds library and framework types needed by its files.
   On Effect-heavy t3code, 16 checkers perform 3.0x the single-checker work and create 3.6x as many types, while peak
   memory more than doubles.
2. **Static imbalance.** Files are partitioned ahead of time so each checker sees a fixed file order. On t3code the
   slowest checker finishes 1.3 s after the mean; on VS Code, 0.5 s after the mean.

Moving files dynamically between independent checkers changes evaluation order, which changes diagnostics where
TypeScript's checker depends on creation order or first-caller state. Scaling further while keeping deterministic
output requires sharing memoized checker results across threads.

## Shared-store protocol (`src/store/`)

`src/store/` implements an optimistic, commit-serialized result store modeled on the protocol in Bun's
`src/sema/check/commit.rs`.

### Keys, records, and ownership

- **Dense keys (`src/store/ids.hpp`).** Every node or symbol gets a 32-bit dense `Key` (`firstKey..firstKey+keyCount`
  per `FileId` in program order). Published records (types, signatures, mappers) get 32-bit `RecordId`s counting up
  from `kFirstRecordId` (reserving `0` for "not computed" and small sentinels for placeholders or "computed, empty").
  Task-private records set `kLocalBit` (`1u << 31`).
- **Closure invariant.** Published entries and published records may reference only published IDs and program-lifetime
  memory. A `kLocalBit` ID never enters shared storage.

### Virtual-memory tables (`src/store/cells.hpp`, `table.hpp`, `ordered.hpp`)

`CellArray` reserves virtual memory via `mmap` and relies on OS zero-fill on first touch, so untouched slots consume no
resident pages and reads take one load without hashing. Each 64-bit cell packs a 32-bit value and a 32-bit
`CommitNumber` stamp. Five table policies exist:

- `FrozenTable`: written before tasks start, read without stamps.
- `SharedTable`: tasks buffer writes locally and log keys; commits publish first-writer-wins with the commit stamp.
- `RecordTable`: keyed by published `RecordId`, written in log order with release stores and no stamp.
- `OrderedTable`: records the computing file's rank in program order; reads ignore entries computed by later files, and
  writes are trusted only if every earlier file was already final when the task started.
- `TaskLocalTable`: private to the writing task, never logged or published (used for visited-file expression caches and
  recursion flags).

### Tasks, snapshots, and commits (`src/store/task.hpp`, `commit.cpp`, `driver.cpp`)

1. **Per-file snapshots.** On a task's first lookup into another file, `Task` acquires `Program::lastStored()` and
   caches that `CommitNumber` as the file's snapshot. Entries stamped later remain invisible until `endStatement()`
   advances the task's snapshot epoch, so another file never changes mid-statement. The visited file's own snapshot is
   pinned for the whole visit.
2. **Provisional writes.** `writeProvisional` records recursive placeholders (such as `circularConstraintType` or
   `resolvingSignature_`) visible only to the writing task until the final value replaces them and gets logged.
3. **Serialized commit.** At file end, `Task::commit` prepares without locking (sorting the log and dropping already
   published keys), then takes `commitMutex_` to run any caller validator, recheck contested slots under first-writer-wins,
   publish `RecordTable` entries in log order (release stores), publish stamped `SharedTable` entries, and advance
   `lastStored_`.
4. **Diagnostic ownership.** Diagnostics produced while computing a cached entry travel with that log entry; if another
   task won the slot first, the losing task's diagnostics for that entry are dropped. File-walk diagnostics publish when
   the file commits.
5. **Discard and serial last round.** If validation fails or a task triggers an untrusted order-dependent event,
   `Driver` discards the task's buffered state and either retries the file or defers it to a final single-threaded round
   that checks remaining files in program order with full trust.

Unit tests in `tests/store/` verify write-once semantics, controlled commit interleavings, TSan cleanliness, and three
real checker patterns: provisional placeholder replacement (`checkComputedPropertyName`), recursion flags
(`getNarrowedTypeOfSymbol`), and computed-empty sentinels (`varianceLinks_`).

### Lessons from the synthetic prototype (`bench/store/`)

Running `store-sim` on synthetic workloads shaped like t3code and VS Code (recorded in
[rust-ports-and-cpp.md](../research/rust-ports-and-cpp.md), "Store prototype (M4a)") proved deterministic reports
across 1 to 32 threads and cut 16-thread wall time to 0.49x of private stores on the t3code shape, while exposing three
concrete constraints for real checker integration:

- **Per-operation cost.** In `src/store/`'s prototype, shared reads cost 4.4 ns, hash-map local writes cost 40 ns,
  commits cost 31 ns per entry, and mutex-sharded `RecordStore::intern` costs 309 to 768 ns. Real checker density is
  far higher than the synthetic workload, so the checker cannot pay a hash-map lookup per local write or a shard mutex
  per intern hit.
- **In-flight duplication.** 99.85% of parallel recomputation in the synthetic run occurred when two tasks computed the
  same entry before either committed, rather than from stale snapshots. Early publishing of pure record-keyed entries
  matters more than fresher snapshots.
- **Memory growth.** Peak RSS grew 1.43x from 1 to 16 threads in the synthetic run (against a 1.1x goal), pointing to
  allocator page retention and per-task buffer sizing as things to measure directly on the real checker.

## Order dependence and census findings

`src/checker/census.hpp` (enabled with `cmake --preset census`, `TSPP_CENSUS=ON`) measures per-file order-dependent
events (`TSPP_CENSUS_OUT`, keyed by `(programId, fileName)` so conformance tests stay distinct) and 1-vs-16 pool
per-table miss duplication (`TSPP_CENSUS_DUP_OUT`). Full tables live in
[rust-ports-and-cpp.md](../research/rust-ports-and-cpp.md) ("M4 step 0, part 1" and "part 2").

### Order-dependent event shares

Upper-bound check-time share of files hitting each event on VS Code `src` (9,389 files), t3code `apps/server`
(1,518 files), and the conformance corpus (43,172 file rows across 14,077 configs):

- **`compareTypes` creation-ID ties** (checked types): **78.9%** of check time on VS Code (362,326 ties), **85.4%** on
  t3code (34,976), and **34.6%** on conformance.
- **`isDeeplyNestedType` ID test:** **63.9%** on VS Code (137,202), **96.1%** on t3code (88,685), and **44.1%** on
  conformance.
- **`getResolvedSignature` keeping an inner result (`signature_reentry`):** **2.7%** on VS Code, **25.7%** on t3code,
  and **6.8%** on conformance.
- **Cut-short and unreliable relations (`relation_cut_short`, `relation_unreliable`):** up to **1.3%** on VS Code and
  **10.2%** on t3code (handled by keeping cut-short/unreliable results task-local).
- **Residual order-dependent events combined** (limits, resolution cycles, variance restarts, `compareSymbols` ties,
  cross-file deferrals, check-once guards outside the first declaring file, earlier-file diagnostics, serialization
  drops): **4.7%** of check time on VS Code (106 files) and **4.3%** on t3code (32 files).

### Pool table duplication (1 checker vs 16 checkers)

Measuring per-table misses across 1 vs 16 pool checkers establishes which tables drive duplication:

- **Transient symbols dominate `value_symbol` on t3code.** 80.7% of 1-checker `value_symbol` misses (and **85.8%** at
  16 checkers: 3.21M of 3.75M) belong to transient symbols created during member resolution of instantiated generics
  (`structured_members` 3.76x, `type_reference` 4.02x, `object_instantiation` 3.66x, `conditional_instantiation` 4.58x,
  `relation` 3.15x). Sharing resolved type member shapes and interned types eliminates those recomputations at the
  source.
- **Expression tables barely duplicate on VS Code.** `resolved_symbol` (1.15x), `resolved_signature` (1.05x), and
  `expr_type` (1.07x) account for 5.58M of 7.67M AST misses (**72.8%**) on VS Code while repeating only 5% to 15%
  across 16 checkers. Keeping visited-file expression entries task-local (`KEEPS_VISITED_FILE_LOCAL`) avoids logging
  and committing nearly three-quarters of AST writes there.
- **Cross-file declaration tables duplicate heavily.** `declared_type` (8.27x t3code, 4.32x VS Code), `variance`
  (9.61x / 3.07x), `type_node` (4.58x / 2.36x), `type_alias` (4.28x / 3.77x), `alias_target` (3.27x / 1.71x),
  `members_and_exports` (3.00x / 1.71x), and AST `value_symbol` (2.71x / 1.66x) carry the cross-file reuse.

### Deterministic structural ordering

Because creation-ID tie-breaks and `isDeeplyNestedType` touch 64% to 96% of check time, conservative last-round
fallback cannot cover them. Replacing creation-ID tie-breaks with Bun-style structural content rank (`height`,
`lastSyntax`, `contentHash`, plus structural comparison on equal ranks) and replacing `isDeeplyNestedType`'s
`s->id >= lastTypeId` check with height plus relation-stack push order was measured with a Step 0 probe across both
projects and all 14,077 conformance configurations:

- **VS Code `src`:** 0 diagnostic differences against `tsgo --singleThreaded`.
- **t3code `apps/server`:** 1 extra union-order diagnostic (`src/sourceControl/GitLabCli.ts(136,5): TS2322`), at the
  same union-reduction site triggered by seeded tie-breaks (`TSPP_ID_TIE_SEED`).
- **Conformance corpus:** **14,067 of 14,077** configurations match `tsgo` identically (3 differences from content
  order, 7 from nesting order, 5 of which are `tsgo`'s own `*CheckOrder` and `*UnionOrder` tests, zero hangs).

Several store tasks use these structural rules with the following exceptions.

- **Startup types.** The checker creates the `undefined`, missing-property and optional-chain intrinsics in that order.
  The union reducer removes the missing-property marker when it immediately follows `undefined`, so the store keeps
  their startup order.
- **Fresh literals.** A literal's regular type comes before its fresh one.
- **Spread unions.** `{ ...a, ...b }` makes one object type for each pair of constituents, all with the literal's
  symbol. Checking a literal numbers them as it makes them (`SpreadOrder`), and unions list them in that order. Their
  widened, regular and instantiated copies have the same numbers. One task runs the whole check, so the numbers do not
  depend on threads.
- **Nesting.** `isDeeplyNestedType` counts repetitions that get newer. A task knows which blocks of type ids it
  allocated and where each file began. Within that file, it uses creation order and treats types from elsewhere as
  older. Between two types from elsewhere it compares height, counting instantiated methods as newer. Block numbers
  across tasks depend on scheduling. Comparing them directly can change which errors appear between runs.

`tools/conformance/run.sh --store` requires all **14,077** configurations in the pool's passing list.
By itself the command runs one task. Use
`TS_TEST_STORE_TASKS=4 TS_TEST_STORE_THREADS=1 tools/conformance/run.sh --store` for the threaded check.
Run `tools/oracle/run-check.sh --build build/release --store` to compare VS Code and t3code at 1, 4, 16
and 64 tasks with the same single-checker reference. The default pool keeps its own oracle at matching counts.

## Integration plan and key architectural decisions

Moving `src/checker/` onto the shared store follows incremental, benchmark-gated stages that keep `scripts/check.sh`
and `CheckerPool` parity green throughout:

1. **Dense per-file node and symbol keys and non-allocating link reads (done).** Number nodes and symbols densely per
   file (not program-globally, so `CachedCompilerHost` can keep sharing parsed/bound `lib.*.d.ts` files across
   programs) and replace read-path `LinkStore::get` calls that allocate on miss with `tryGet()`. Keep `getNodeId` /
   `getSymbolId` intact for the binder oracle and `compareSymbols`.
2. **Frozen per-program prelude (done).** Construct startup intrinsic types, signatures, function mappers, global
   symbols, and global merges once per `Program` and freeze them. Pool checkers read the frozen prelude and write lazy
   fields of prelude types (such as `Array` members) into per-checker overlays, proving immutable published types while
   staying byte-identical to `tsgo`.
3. **Store upgrades and single-task store mode (done).** Before running multiple tasks, adapt `src/store/` for real
   checker density and wire single-task store mode (`--store` and `--store-recheck`) into `src/checker/`:
   - Per-table flat vectors for the visited file and dense 64-slot pages for other files, keeping visited-file
     expression caches task-local (`KEEPS_VISITED_FILE_LOCAL`).
   - Lock-free read-side typed interners over program-lifetime per-worker arenas (locking only on miss) with `LOCAL`
     handles for unpublished types, mappers, and transient symbols.
   - Query-frame stacks around resolution boundaries (`pushTypeResolution`, `checkExpressionCached`, `resolveCall`) so
     owned `ast::DiagnosticPtr`s attach to cached entries, verified by a single-task discard-and-recheck test mode.
   - A `holdBack` counter on `Task` so pure record-keyed entries (such as resolved `StructuredType` member shapes) can
     publish early without redesigning the store.
4. **Multi-task store mode with conservative fallback (4a to 4c done).**
   - **4a (done):** deterministic structural content/nesting order in store mode (`TypeRank`, `compareTypesByContent`,
     file-local creation order in `isDeeplyNestedType`, dense-key `compareSymbols` and deterministic unique ES symbol
     names).
   - **4b: one set of types for every task.** Bun keeps a task's records local and hash-conses them into the store
     at commit, rewriting local ids. tspp's types are pointer graphs, so replacing a duplicate at commit would mean
     rewriting every pointer to it. tspp shares at creation instead:
     - **4b.1 (done):** store mode runs on the prelude, and `CheckerStore` names types and signatures by program-wide
       ids, so an id in a shared table means the same object to every task.
     - **4b.2 (done):** identity is shared. `CheckerStore` names symbols program-wide (AST symbols by store key,
       others by an index the first task to name them takes). The identity-defining intern tables (literals, unions,
       intersections, instantiations, cached types and signatures) are one `InternTables` that every task uses. The
       prelude is not frozen in store mode, so its lazy fields are written in place like any type's. An object's links
       live with its owner: a task owns the symbols and nodes it creates, and the first task owns everything else
       (AST, prelude, source files); link stores forward other owners' keys. Pool mode keeps per-checker interns and
       prelude overlays, so `--checkers N` still matches tsgo.
     - **Harness:** `ProgramOptions::storeTasks` without `storeTaskThreads` (`TS_TEST_STORE_TASKS` in the conformance
       runner) checks the files on one thread with several store-mode tasks taking them in turn. The same rules for
       rechecking apply to both schedules.
   - **4c: parallel execution.** Running the harness's tasks on threads under ThreadSanitizer showed that 4b's link
     rule is a one-thread rule: a task that is not an object's owner writes the object's links into the owner's link
     stores and arena, and tasks insert into the shared intern tables at once. Threads need each task to write only
     its own state, with sharing through publication:
     - **4c.1 (done).** The intern tables use `InternMap` (`src/core/intern_map.hpp`). Reads probe without
       locks. An insert takes its shard's lock and keeps the first object published for a key, which every
       later insert returns. True intern tables (literals, unions, intersections, tuples, instantiations, layouts)
       use that rule. Memo caches (`cachedTypes_`, `propertiesTypes_`, the reverse-mapped caches,
       `cachedSignatures_`) are `MemoMap`s, whose entries record the task that wrote them: a task overwrites its own
       entry, as tsgo's map assignment does when a nested computation cached the key first, and keeps another task's.
       A placeholder stored while computing (`getSimplifiedIndexedAccessType`) stays on the task's own stack.
     - **Which links need sharing.** A task that recomputes a link can create a second symbol or type for
       something shared types already reference. This happens with late-bound members, a namespace's type-only
       export map and the assertion types a file's deferred checks read. State keyed by the object then splits
       between the two copies. Variance measurements and assignment positions define no object identities.
       Each task marks its own assignment walks and records the last assignments it found. Otherwise a task
       checking a closure could use a position before another task had finished the walk.
     - **Variances.** Overlapping cycles can give different flags depending on which symbol a task reaches first.
       Each task measures with its own marker types so another task cannot precompute the nested instantiations
       that decide where to stop. After the tasks join, compare their measurements by symbol. Inference alone
       cares only whether a parameter is contravariant. A relation can also use reliability and fallback flags,
       so if any task used the symbol in a comparison, all flags must agree.
     - **4c.3 (done):** link records, pages and page tables are installed once with a compare-and-swap and read with
       acquire loads; whatever a task installs comes from its own arena, so no thread allocates in another's.
       Keyed link stores and instantiation maps are `InternMap`s.
     - **4c.4 (done): lazy fields.** A group of lazy fields gets a state: free, claimed by a task, or complete. The
       claimer fills the group in place and publishes it with a release store; a task that finds it complete reads
       it; a task that finds it claimed waits, and the claimer itself, reaching the group again further down its
       stack, runs the computation as one checker does (and finds the same cycles). Claimed groups: a type's
       resolved members, an interface's declared members, a symbol's type and declared type, a signature's return
       type, a call's resolved signature, a cached expression, a type node's type, a deferred reference's type
       arguments, a class or interface's base types, a symbol's member tables, a module's exports, a computed property name,
       and a union's key property. Lazily set object flags live in an atomic word apart from the creation-time
       flags, and single-word lazy fields are read with acquire and written with release. Results that a store task
       keeps in its own table until it commits (declared types, type parameters, aliases, enum members, declaration
       signatures, expression types) are also published on the shared links, first publication winning, so a second
       task never builds a twin. A task keeps a completed call signature on the shared link before releasing
       the claim. This matters even for a file-local table entry. A second task can already see the contextual
       types of the callbacks and could otherwise repeat inference without visiting their bodies. Only the
       task holding the claim can treat an in-progress call as recursion when looking up an argument's
       contextual type. Temporary results from flow loops stay uncached. A task that detects a wait cycle
       (`claimWouldDeadlock`) resolves the group into a task-local overlay instead (`privatizeType`, one byte on the
       type says an overlay may be involved) or returns a temporary result. Either requires a recheck.
       The overlay checks for publication before copying each group. Even a completed member layout can have
       a partially filled property array, so the task fills its own slots. Only the task that claimed the enum
       can read its unfinished member values. A generic alias publishes its instantiation map after its
       parameter list, so seeing the map means the reader can use the parameters.
     - **Cached expressions.** An importer can reach an export assignment or a return statement while the
       declaring file checks it. Publishing just the result leaves both tasks free to check the same children
       and queue the same deferred checks. A task claims the expression on a cache miss and looks for a result
       again after it gets the claim. If waiting would close a cycle, it returns the error type for the pass
       that will be discarded. Tasks can still reach different expressions in the same file, so they publish
       the parsed JSX factory in one pointer and read its name from that node.
     - **Lazy properties.** The immutable layout gives the number of properties before any task allocates
       the array. Until a task finishes enumeration, lookups use the type's lock to read or install a slot.
       They instantiate the symbol outside the lock because that can recurse. Enumeration publishes
       `propertiesResolved` under the same lock. No task can change a slot after that, so callers can read
       the returned span without locks. A module's type-only export map becomes readable when the task
       that built it publishes `resolvedExports`.
     - **Contextual types.** A return statement and the function's inferred return type can lead different
       tasks to the same callback. Its context check sets `ContextChecked` before it assigns parameter
       types. The task holds the type node's claim through the check so another task can distinguish a
       finished check from recursion. If waiting would close a cycle, the other task uses the function's type.
     - **File assignment.** With `--store`, or `TS_TEST_STORE_THREADS=1` in the conformance runner, a whole-program check
       runs on the same TBB workers with large stacks as the checker pool. The workers can run several tasks
       in succession. Each task starts with one eligible file, then takes the next available file in program
       order. If the first request names a particular file, that file runs before the queue starts. Otherwise,
       another file can cache a cycle's result and change which file reports the error. Only the task that
       checks a file writes its owner entry. After the work group finishes, the program uses the entries to collect
       diagnostics and answer later queries. The harness can also assign files to tasks in turn on one thread.
     - **Rechecking.** A task calls `CheckerStore::noteOrderDependence` for cycles, limits, errors dropped while
       printing a type, and certain recursive comparisons and inferences. A comparison stops for nesting only
       when both sides expand on the same path. A repeat on just one side cannot change that decision.
     - **Recursive comparisons.** A cutoff assumes success. An earlier annotation can give a reference its own
       recursion identity, letting the comparison reach a property that would otherwise go unchecked. Track
       possible repetitions alongside the actual ones, including references inside intersections and mapped
       types. When the order of generic applications could change, retry both a cutoff and a failure that an
       earlier cutoff could hide. This also covers overloads and conditional types that use the comparison
       without asking for an error. Two distinct types cannot each have been created before the other.
     - **Base constraints.** An indexed access that leads directly back to itself always caches the circular
       constraint. The same holds when each step goes to a member of a union or to a conditional type's already
       resolved constraint. For `F<infer U>`, a cycle on `U` is safe only when both `U` and the corresponding
       parameter of the alias `F` have no constraint. Otherwise one task can encounter the cycle before another
       instantiates the constraint, hiding a type argument error. Retry if the parameter is unknown.
     - **Nested inference.** Inference can stop at `unknown` when the source and target each repeat a generic,
       even at different depths. An explicit annotation can hide a repetition if it creates the reference
       before a property read does. The checker tracks where each side expanded and where another file order
       could change that decision. It follows intersections and mapped types to the references inside them.
       A module-local argument can be used earlier through a re-export or another copy of a package. Follow
       importers of all paths that resolve to the same file. With `noResolve` the list can be incomplete.
       When the stopping point could change, the checker looks for changes to the candidates, their order and
       their priority. A repeated candidate can be harmless. A union with a single bare type parameter still
       needs care because stopping early can change which members of the union remain unmatched.
     - **Method order.** Reading `Holder<Item>["get"]` before comparing two nested holders can reverse the
       order of their methods. A cached alias, conditional type or call can hide the first read entirely.
       When a method or callback repeats, inference looks one level further to see what the cutoff could
       hide. It holds a new candidate aside until an unaffected path supplies the same candidate in the
       same position and at the same priority. A one-argument alias can use an existing variance measurement
       to tell which candidate list its argument would join. A different or missing candidate requires a retry.
       A file requested on its own runs before the other tasks start, so it knows the creation order.
     - **Retry.** Once a retry is certain, workers finish the current top-level statement or deferred node
       to release their claims. They leave unfinished files uncommitted. After the group finishes, an order warning
       or conflicting observations cause `Program::checkWithStoreTasks` to drop the store and its prelude.
       The pool's one unused checker then checks the requested files in query order, or all files in program order.
       It collects each file's diagnostics as it goes, because a later file can report an error in an earlier file
       after tsgo has already collected its diagnostics.
     - **What rechecking does not catch.** The note comes from the order that ran. If one task would hit a depth limit
       or drop an error but the threaded order happens not to, nothing is noted and the outputs can differ. Passing
       the corpus at several thread counts cannot rule out such an order.
     - **What a published result needs.** A result that other tasks can see before its task commits must bring
       everything a reader asks for next. A type reference's symbol is published before its type, or the reader skips
       the check of its type arguments. A late-bound member's symbol is read only once its parent's member table is
       complete.
     - **Status.** Threaded checking remains experimental. The
       [shared-store measurements](../research/rust-ports-and-cpp.md#checking-the-store-in-program-order-2026-12-27)
       cover one caller running a check with several workers. Concurrent requests on the same program need
       separate treatment. For example, `getTypeCheckerForFileExclusive` returns a store task without taking
       a lock after the check.
     - Gate: identical output across 1, 4, 16 and 64 threads and forced commit orders, and TSan.

     Checking with private checkers that pull files dynamically was measured as a shortcut: output varied between
     runs in tsgo's check-order tests, and a deterministic last round cost more than dynamic scheduling saved,
     because without shared results it rechecks from cold caches.
5. **Selective rule relaxation.** Add finer Bun-style rules (cycle trust, variance claims, mid-file commits,
   work-stealing scheduler) one at a time, each with a unit test reproducing the ordering edge case it guards, only if
   measurements show the residual last round or imbalance matters.

## Goals and tradeoffs

- **Single-thread overhead budget:** single-task store mode must stay within 5% of one-checker pool time on VS Code and
  t3code.
- **Scaling target:** at 16 threads, cut t3code wall time to at most 0.6x of the 16-checker pool (and no worse than the
  pool on VS Code), moving toward half of Bun's wall time on duplication-heavy projects.
- **Memory target:** peak RSS at 16 threads no higher than the 16-checker pool, aiming for under 1.1x growth from 1 to
  16 threads.
- **Main risk:** transient symbols and mutable symbol tables created during generic instantiation account for a large
  share of duplicated checker work on Effect-heavy projects; sharing resolved `StructuredType` member shapes as
  immutable published records (while keeping unfinished transient symbols `LOCAL`) is how tspp avoids rewriting
  `tsgo`'s checker structure.
