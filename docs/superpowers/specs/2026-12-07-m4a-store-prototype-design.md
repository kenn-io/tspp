# M4a: the shared store and commit protocol, prototyped

The tspp design (`2026-12-05-tspp-design.md`) makes the storage layer the seam where checker tasks share work, and
calls its commit protocol the riskiest part of the plan. M4a builds that layer for real, in `src/store`, and drives
it with a synthetic workload before any checker code depends on it. Its results decide whether M4 starts porting a
checker slice onto it.

## Why now

tspp's single-threaded check now beats tsrs on VS Code (11.6 s against 12.2 s with PGO and BOLT), but tspp checks on
one thread. At 16 threads tsrs takes 3.4 s on VS Code against tspp's 9.6 s, and on t3code's server Bun takes 1.4 s,
tsrs 2.7 s and tspp 7.1 s. Bun is fastest there because it shares results between threads instead of rebuilding them
in each checker: it uses 1.8x its single-thread CPU at 16 threads, where tsrs uses 3.4x. tsrs tried to add sharing to
a faithful port and concluded it could not keep output exact without a wall-time cost. Bun redesigned its data model
to do it. tspp follows Bun's model under a function-by-function port of tsgo's checker, and M4a checks that the
model's machinery is correct and cheap in C++ before the port depends on it.

## Goals

Two prerequisites, without which no measurement counts:

1. **Deterministic report.** The workload's report (defined under "The report") is byte-identical at 1, 2, 4, 8, 16
   and 32 threads, over repeated runs and forced commit orders, and equal to the serial reference's. The store's
   tests pass under TSan, including the controlled-interleaving tests.
2. **An API the checker can be ported onto.** The three checker patterns under "Porting patterns" are written against
   the store API in unit tests, and each keeps its Go function's shape: a link field write becomes one table write
   and a lazy field read one table read.

Then the measurements, each with its denominator named (CPU means user plus system time):

3. **Cheap on one thread.** At one thread, the store-backed run's CPU is at most 10% above the private-store
   baseline's at one thread, on the t3code-shaped workload. This is the parent design's single-thread budget.
4. **Scales where work is duplicated.** On the t3code-shaped workload, the store's CPU at 16 threads is at most 2x
   its own CPU at one thread, and its wall time at 16 threads is at most half of the private-store baseline's wall
   time at 16 threads. On the VS Code-shaped workload, its wall time at 16 threads is no worse than the baseline's
   at 16 threads. (The parent design's product target, half of Bun's wall time on duplication-heavy projects, needs
   the real checker; this prototype target is its precondition.)
5. **Flat memory.** The store's peak RSS at 16 threads is less than 1.1x its peak RSS at one thread on the
   t3code-shaped workload.

**Decision.**
- **Pass:** both prerequisites hold and goals 3 to 5 pass. M4 starts with a checker slice on the store.
- **Fail:** a prerequisite fails, or goal 3 or 4 fails outside the measured range. M4a ends with the measurements
  and a written diagnosis, and the M4 design changes before any checker code moves.
- **Memory fails alone:** M4 may start, and the diagnosis names what grows and how M4 bounds it.
- **Inconclusive:** the generated private baseline does not reproduce the measured duplicate-work curve (see
  "Calibration"), or the paired run range straddles a threshold. The workload is recalibrated, or trace replay is
  built, before deciding.

A pass supports starting M4. Byte equality with `tsgo --singleThreaded` on real projects stays the real checker's
gate.

## Non-goals

- Porting any checker code onto the store, beyond the three patterns in unit tests. That is M4.
- The trust rules only the real checker exercises: cycles entered from a later file, recursion and instantiation
  limits, errors found while printing a message, and publishing record-keyed entries before a commit. The workload's
  order-dependent query kind (below) stands in for them and tests the shared machinery they rely on.
- Commits in the middle of a file. Bun commits inside long files when a task is idle, which needs extra withholding
  rules. M4a commits at file ends only and measures how uneven file costs are first.
- Replacing tsgo's uses of type ids in output (`compareTypes` tie-break, `isDeeplyNestedType`). That is checker
  work for M4. The workload's report never depends on id values.
- Pointer compression, the language server, and multi-program sessions.

## Anti-goals

- Output that depends on thread count or timing, even rarely. A flaky report is a failure even if it is fast.
- A read path that takes a lock or a hash lookup for node- and symbol-keyed results. Reads stay one load plus a
  stamp check.
- A store API that forces the ported checker away from Go's shape beyond "link field writes become table writes".

## Constraints

- C++20, oneTBB as the only scheduler (already a dependency at v2023.2.0), `ankerl::unordered_dense` maps, no
  exceptions below `src/driver`, arena objects trivially destructible, `TSPP_ASSERT` for broken invariants.
- One namespace and directory: `src/store`, `tspp::store`. Tests in `tests/store`. The workload is a benchmark tool
  under `bench/store`, not part of `tspp`.
- Unit tests never assert timing. Measurements go in `docs/research/rust-ports-and-cpp.md`.
- The gate (`scripts/check.sh --full --asan`) keeps passing. M4a adds a `tsan` preset for the store's tests and runs
  it in the gate.

## Approaches

Two decisions were made with the owner:

- **What M4a produces.** (a) A throwaway experiment under `bench/` whose only output is numbers, or (b) the real
  `src/store`, kept minimal, with unit tests and a synthetic driver. Chosen: **(b)**. Tables, record interning,
  commits and snapshots are needed in M4 regardless, and building them for real means the measurements describe the
  code the checker will use. The trust rules for cycles and limits stay out, because only the checker exercises them.
- **What drives it.** (1) A parametric generator whose parameters are measured from tspp's real checks of t3code and
  VS Code, or (2) a replay of a trace recorded from those checks. Chosen: **(1)**. It is deterministic, can sweep
  duplication, and needs only a small, uncommitted census in the checker. Trace replay is the fallback if the
  calibration check fails.

## Design

### Ids and ownership

- A **node or symbol key** is a dense 32-bit index: each file gets a base, and its nodes or symbols count up from it.
  In M4a the workload assigns these. M4 gives AST nodes and symbols such indices when files are bound.
- A **record id** (types, signatures and mappers in M4; generic records here) is 32 bits. Published records count up
  in one shared space. A record a task keeps to itself has the `LOCAL` bit set and counts from 0 within the task.
- **Published data refers only to program-lifetime storage.** Every key and value in a shared table, and every
  handle nested in a published record, is a published id or lives in the program-lifetime arena. A `LOCAL` id never
  appears in shared storage: in another task the same number names a different record, and after its task ends it
  names nothing. Publishable values wider than a cell are copied into the program-lifetime arena when they are
  published. Values that refer to task-local state stay in the task.
- **Task state and worker scratch are separate.** A task's stores (task-local records, buffered entries, logs,
  diagnostics) live as long as the task and are freed when it ends or is discarded. Scratch a worker thread reuses
  across tasks (buffers, maps) never holds anything a table refers to.

No output may depend on an id's value, only on keys and record contents.

### Tables

A table maps a dense key to a value that is written once. Its storage is virtual memory reserved at start and
zero-filled on first touch, so a page nobody writes never becomes resident, and a read is one load with no hashing.

Each table has a policy:

- **Frozen**: filled before tasks start (by the front end in M4, by the workload's setup here). Reads need no stamp.
- **Shared**: a task writes into its own task-local part and logs the key. A commit publishes logged entries into
  the shared part, first writer wins.
- **Task-local**: only the writing task reads it, such as results about expressions of the file a task is checking,
  and transient state like recursion flags. Never logged or published.

A shared cell holds the value and the number of the commit that stored it in one 64-bit word (32-bit value, 32-bit
stamp), so a read checks the stamp in the same load. Wider values are an index into program-lifetime storage. A
value encoding reserves zero for "not computed" and gives "computed but empty" its own non-zero encoding.

### Records

Records are hash-consed: equal content gives one id. A task interns a new record into the shared record store at
once, through a sharded find-or-add under the shard's lock, if the record refers only to published ids. Equal
records race to one id, and the loser's copy is never referenced. A record that refers to a `LOCAL` id gets a
`LOCAL` id in the task's own store. Published records are immutable; their lazily computed properties live in
record-keyed tables.

### Commits

A task commits after each file it checks:

1. **Prepare, without the lock.** Sort the log, drop entries whose key a commit has already filled, and build the
   cells.
2. **Decide, under the commit mutex.** Take the next commit number. Run the caller's validator against the current
   shared state; if it rejects, nothing is stored (see "Discard and recheck"). Recheck every slot that prepare found
   empty: a commit that took the lock first may have filled it, and then that entry loses. Only now is the winner of
   each key known.
3. **Publish, under the mutex.** Store record-keyed entries in log order, each with a release store, so a reader who
   finds one also finds everything stored while it was evaluated. A reader may see a prefix of a commit's
   record-keyed entries, never a later entry without an earlier one. Then store node- and symbol-keyed entries
   stamped with the commit's number. Last, publish the number as the global last stored commit, with a release
   store.
4. **Diagnostics.** A diagnostic travels with the entry whose evaluation reported it. It is published only if that
   entry won in step 2, and dropped otherwise. Diagnostics from a file's own walk belong to the file and are
   published with the commit that ends it.

### Snapshots

The first time a task looks up any node- or symbol-keyed entry of a file, hit or miss, it acquires the global last
stored commit number and keeps it as that file's snapshot. Entries stamped later do not exist for the task until its
walk reaches the next statement with nothing in progress, when other files' snapshots refresh. The snapshot of the
file the task is checking is taken when the visit starts and kept until it ends. So a file never changes under a
statement.

### Program order and the order-dependent kind

Some results depend on which file reached them first, and the serial answer is the one the first file in program
order would compute. The workload has one such query kind. Its specified serial answer is a function of its inputs
and of the rank of the first file in program order that requests it, directly or through a cached parent.

- An entry of this kind records the rank of the file whose task computed it. A task checking file A does not use
  such an entry if it was computed for a file later than A: an earlier file must compute it in its own context, as
  the serial run does. This mirrors Bun's rule that tasks ignore later files' entries where the first file to get
  there decides the result.
- A task may publish an entry of this kind only when every file before its own was final when the task started.
  Finality at write time is not enough: a file that became final after the task's snapshot may have committed the
  same result, unseen by the task. Otherwise the task is discarded and its file waits for the last round.
- The last round runs in program order and is trusted: it is never discarded, so it always ends.

### Discard and recheck

A rejected or discarded task stores nothing since its last commit, and its task state is freed. The driver resubmits
its file on any thread, starting after the commit it conflicted with, or holds it for the last round. The last round
is one task that checks the remaining files in program order while nothing else runs.

### Scheduling

The driver runs in one `tbb::task_arena` sized by `--threads`. Files are tasks in a `tbb::task_group` with work
stealing, heaviest first. Per-thread scratch uses `tbb::enumerable_thread_specific`.

### Porting patterns

Three checker patterns are written against the API in unit tests, so the API is reviewed against real use before M4:

- **A provisional value replaced later.** `checkComputedPropertyName` writes `circularConstraintType` as a
  placeholder, recurses (a recursive read must see the placeholder), then writes the answer. The placeholder is a
  task-private provisional write; only the final value is logged and eligible to publish.
- **A flag set and cleared around recursion.** `getNarrowedTypeOfSymbol` sets `InCheckIdentifier` on a node's links
  and clears it after the recursive call. It goes in a task-local table and is never published.
- **"Computed, empty" against "not computed".** Variance links distinguish an empty computed list from none at all.
  The value encoding gives the empty list a non-zero value.

### The workload (`bench/store`)

A deterministic generator builds a program of files. Each file is a list of statements, each statement a list of
queries. A query asks for a node- or symbol-keyed result, interns a record built from other results, computes a
record-keyed property, or asks for an order-dependent result. Queries depend on one another as a DAG, computing a
result costs a calibrated amount of work, and its value is a function of its inputs (and, for the order-dependent
kind, of the rank above). Some computations report diagnostics.

### The report

The report is a function of the program, not of what any execution did:

- For each statement, in source order, the results it requested, written as stable input keys and record contents
  (never ids).
- The diagnostics, each owned by the file and statement the serial run reports it in, in program order.

Reads, misses, cache hits, retries and discarded work are counters, outside the report. A file that hits a cached
result skips the reads the computing file made, and that must not change the report.

### Calibration

A temporary census in tspp's checker, not committed, records at selected query entry points and their miss paths
(such as `getTypeOfSymbol`, `getDeclaredTypeOfSymbol`, `resolveStructuredTypeMembers`, instantiation, `checkExpression`
caching): the hit and miss mix, the exclusive cost of a miss, cost skew across files, and how often expensive keys
recur across files. It runs on t3code's server and on VS Code. The measured parameters, the source revisions and the
generator seeds are committed under `bench/store` with the workload.

Before any shared result is interpreted, the private-store baseline's duplicate work is checked against reality:
its CPU at 4, 8 and 16 threads, divided by its CPU at one thread, must match tsrs's ratios on the same projects
within the run-to-run range. On t3code most duplicated work is Effect generics instantiated with project types (tsrs
attributes 54% of an extra checker's created types to them), so the workload must reproduce that shape. On VS Code
tsrs measured about 11% of an extra checker's instructions as repeated at eight checkers; the VS Code-shaped
workload is calibrated to that measurement, not to a share of keys.

### Verification

- Unit tests (`tests/store`) for tables (write-once, first writer wins, stamps, snapshots taken on a miss, the
  computed-empty encoding), records (equal content gives one id, `LOCAL` records stay local), commits (log order,
  validator rejection, diagnostics dropped with losing entries), ownership (publish, end the writing task, and reuse
  its local index in another task) and the three porting patterns.
- Controlled-interleaving tests, which catch ordering bugs that TSan cannot: two tasks that prepared the same empty
  slot before either took the lock; a reader paused in the middle of a commit, which may see a prefix of record-keyed
  entries but no stamped entry of that commit; and a validator that rejects the second writer.
- Report tests: a two-file diamond (both files need P, which needs Q) under both commit orders gives one report; a
  forced invalid commit followed by a successful recheck gives the serial report; an order-dependent result reached
  first by a later file gives the serial answer for the earlier file, including through a cached parent.
- A determinism test runs a small workload at 1 to 32 threads with seeded schedules and compares each report with
  the serial reference.
- The store's tests run under TSan in the `tsan` preset, which the gate runs.

### Measurements

With the release preset (all three executors are the same binary, so PGO does not change the comparison) on pinned
cores: the serial reference, the private-store baseline and the store at 1, 2, 4, 8, 16 and 32 threads, on the
t3code-shaped and VS Code-shaped workloads. Each configuration runs five times in rotation as a fresh process, so no
peak RSS carries over. The report gives medians with the paired ranges, wall time, user plus system CPU, peak RSS,
the cost per operation (table read, table write, record intern, commit per entry), time waiting for the commit lock,
CPU spent on discarded work, and the time of the serial last round. The results and the decision go in the research
doc.

## Left to the builder

- Page size and reservation size of tables, shard count of the record store, and the commit log's layout.
- The generator's internals, within the calibrated parameters.
- Test helper structure, within GoogleTest.
- How controlled interleavings are driven (hooks in the store compiled only into tests, or a test scheduler).
