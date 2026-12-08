# M4a Store Prototype Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build the minimal shared store (`src/store`) and a calibrated synthetic workload (`bench/store`), prove the
workload's report is independent of thread count, and measure single-thread overhead and scaling against a
private-store baseline.

**Architecture:** Dense write-once tables of 64-bit cells (32-bit value, 32-bit commit stamp) over reserved virtual
memory; hash-consed records interned at once into a sharded shared store; tasks that write task-locally and publish
at file ends through numbered commits under one mutex; per-file snapshots by commit number; discard and recheck;
a trusted serial last round. Scheduling on oneTBB.

**Tech Stack:** C++20, oneTBB 2023.2, `ankerl::unordered_dense`, GoogleTest, CMake presets, Clang ThreadSanitizer.

**Spec:** `docs/superpowers/specs/2026-12-07-m4a-store-prototype-design.md`

## Global Constraints

- One namespace and directory: `src/store`, `tspp::store`; tests in `tests/store`; workload in `bench/store`, not
  linked into `tspp`.
- No exceptions below `src/driver`; broken invariants are `TSPP_ASSERT`; arena objects trivially destructible.
- oneTBB is the only scheduler; per-thread scratch uses `tbb::enumerable_thread_specific`.
- No output may depend on a record id's value, only on keys and record contents.
- A `LOCAL` record id never appears in shared storage.
- Reads of node- and symbol-keyed results take no lock and no hash on the shared path: one load plus a stamp check.
- Unit tests never assert timing.
- `scripts/check.sh --full --asan` keeps passing, and runs the store's tests under the new `tsan` preset.
- Commits end with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`; messages explain why.

## Review Focus

- A read during another task's commit: it may see a prefix of record-keyed entries but never a stamped entry of an
  unfinished commit, and never a torn cell. (Task 3, `ReaderPausedMidCommitSeesNoStampedEntry`.)
- A discarded task: none of its table entries or diagnostics become visible, while records it interned may exist
  but are referenced by nothing. (Task 5, `DiscardedTaskLeavesNoEntriesOrDiagnostics`.)
- A file with no queries, or a task that writes nothing: it still commits, becomes final, and advances the final
  prefix. (Task 5, `EmptyFileBecomesFinal`.)
- More threads than files, and `--threads 1`: the store's report equals the serial reference's. (Task 7,
  `DeterministicAcrossThreadCounts` includes 64 threads on an 8-file program and 1 thread.)
- A key or file id out of range: `TSPP_ASSERT` fires; no out-of-bounds write. (Task 1,
  `OutOfRangeKeyAsserts`, a death test.)

## PR grouping

- PR 1 "Add the shared store": Tasks 1-6.
- PR 2 "Drive the store with a synthetic workload": Task 7.
- PR 3 "Calibrate and measure the store prototype": Tasks 8-9.

Each PR runs the full gate before merge.

---

### Task 1: Ids, cell arrays, frozen and task-local tables, and the TSan preset

**Files:**
- Create: `src/store/CMakeLists.txt`, `src/store/ids.hpp`, `src/store/cells.hpp`, `src/store/cells.cpp`,
  `src/store/table.hpp`
- Modify: `src/CMakeLists.txt` (add `add_subdirectory(store)` after `core`), `tests/CMakeLists.txt`,
  `CMakePresets.json` (add `tsan`), `scripts/check.sh` (third preset job)
- Test: `tests/store/table_test.cpp`

**Interfaces:**
- Produces (`ids.hpp`):
  - `using Key = uint32_t;` dense node or symbol index. `using FileId = uint32_t;` `using RecordId = uint32_t;`
    `using CommitNumber = uint32_t;` (0 means "set before tasks start").
  - `inline constexpr RecordId kLocalBit = 1u << 31;` `constexpr bool isLocal(RecordId id);`
- Produces (`cells.hpp`): `class CellArray { explicit CellArray(size_t capacity); std::atomic<uint64_t>& at(size_t
  index); size_t capacity() const; }` over `mmap(PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE)`,
  unmapped in the destructor. `inline uint64_t packCell(uint32_t value, CommitNumber stamp)`,
  `inline uint32_t cellValue(uint64_t)`, `inline CommitNumber cellStamp(uint64_t)`.
- Produces (`table.hpp`):
  - `class FrozenTable { explicit FrozenTable(size_t keys); void set(Key, uint32_t value); uint32_t get(Key)
    const; }` (set only before tasks start; `get` returns 0 for "not computed").
  - `class TaskLocalTable { uint32_t get(Key) const; void set(Key, uint32_t value); void clear(Key); }` backed by
    `ankerl::unordered_dense::map<Key, uint32_t>`; owned by a task.

- [ ] **Step 1: Write the failing tests** in `tests/store/table_test.cpp`:
  `FrozenTableReadsZeroUntilSet` (fresh table, `get(7) == 0`; after `set(7, 42)`, `get(7) == 42`);
  `CellPacksValueAndStamp` (`cellValue(packCell(5, 9)) == 5`, `cellStamp(packCell(5, 9)) == 9`);
  `TaskLocalTableSetsAndClears` (set then clear returns 0); `LargeTableTouchesOnlyWrittenPages` (a `CellArray` of
  `1u << 30` cells constructs and one `at(1u << 29)` store succeeds; no RSS assertion);
  `OutOfRangeKeyAsserts` (`EXPECT_DEATH(table.get(keys), "")` for a `FrozenTable(keys)`).
- [ ] **Step 2: Register** `tspp_add_test(store_test SOURCES store/table_test.cpp DEPS tspp_store)` and
  `tspp_add_library(store SOURCES cells.cpp DEPS tspp_core TBB::tbb)`; run `cmake --build build/dev --target
  store_test`. Expected: compile errors for the missing headers.
- [ ] **Step 3: Implement** `ids.hpp`, `cells.hpp/.cpp`, `table.hpp` as specified. Bounds checks use `TSPP_ASSERT`.
- [ ] **Step 4: Run** `build/dev/tests/store_test`. Expected: all pass.
- [ ] **Step 5: Add the `tsan` preset** (inherits `base`; Clang; `CMAKE_BUILD_TYPE` RelWithDebInfo;
  `CMAKE_CXX_FLAGS` `-fsanitize=thread -g`; linker flag `-fsanitize=thread`; `TSPP_ALLOCATOR` `system`) and a
  third job in `scripts/check.sh` that configures `tsan`, builds only `store_test`, and runs it, logging to
  `build/gate/preset-tsan.log` like the other presets. Run `scripts/check.sh` (without `--full`). Expected: the
  three presets pass.
- [ ] **Step 6: Commit** the new files, `src/CMakeLists.txt`, `tests/CMakeLists.txt`, `CMakePresets.json`,
  `scripts/check.sh`.

### Task 2: Program, tasks, shared tables and snapshots

**Files:**
- Create: `src/store/program.hpp`, `src/store/program.cpp`, `src/store/task.hpp`, `src/store/task.cpp`
- Modify: `src/store/table.hpp` (add `SharedTable`), `src/store/CMakeLists.txt`, `tests/CMakeLists.txt`
- Test: `tests/store/task_test.cpp`

**Interfaces:**
- Consumes: Task 1's ids, `CellArray`, `packCell`.
- Produces:
  - `struct FileLayout { Key firstKey; Key keyCount; };`
  - `class Program { explicit Program(std::vector<FileLayout> filesInProgramOrder); size_t fileCount() const;
    uint32_t rankOf(FileId) const; CommitNumber lastStored() const; /* acquire */ };` File ids are program-order
    indexes, so `rankOf(f) == f` in M4a; the function exists for M4.
  - `class SharedTable { SharedTable(Program&, size_t keys); }` holding a `CellArray`.
  - `class Task { Task(Program&); void beginFile(FileId); void endStatement(); uint32_t read(const SharedTable&,
    FileId, Key); void write(SharedTable&, FileId, Key, uint32_t value); void writeProvisional(SharedTable&,
    FileId, Key, uint32_t value); }`.
  - `read` semantics: the shared cell is used if its stamp is at most the task's snapshot for that file; otherwise,
    or if empty, the task-local part. The first lookup of a file's entry, hit or miss, takes `lastStored()` as its
    snapshot. `endStatement()` drops snapshots of files other than the one being visited. `beginFile` pins the
    visited file's snapshot until the next `beginFile`.
  - `write` stores into the task-local part and logs `(table, file, key)`; `writeProvisional` stores into the
    task-local part without logging, and a later `write` of the same key replaces it.

- [ ] **Step 1: Write the failing tests** in `tests/store/task_test.cpp`: `ReadsOwnWritesBeforeCommit`;
  `ProvisionalWriteIsReadableAndReplaced` (provisional 1, read 1, write 2, read 2, the log has one entry);
  `SnapshotTakenOnFirstMiss` (task A misses key k of file 1; a stamped entry with a later commit is placed in the
  shared cell through a test-only `SharedTable::publishForTest(Key, uint32_t, CommitNumber)` and the program's
  `lastStored` is advanced through `Program::advanceForTest(CommitNumber)`; A still reads 0 until
  `endStatement()`, then reads the value); `VisitedFileSnapshotHeldUntilNextFile` (same, for the visited file,
  unchanged across `endStatement()`).
- [ ] **Step 2: Run** `build/dev/tests/store_test --gtest_filter='Task*'`. Expected: FAIL to compile.
- [ ] **Step 3: Implement** `Program`, `SharedTable`, `Task` (task-local part: one
  `ankerl::unordered_dense::map<uint64_t, uint32_t>` keyed by (table index, key); log: a vector of entries).
  `publishForTest` and `advanceForTest` exist only when `TSPP_STORE_TESTING` is defined, which `store_test`
  defines.
- [ ] **Step 4: Run** the filter. Expected: PASS. Run under `build/tsan` too.
- [ ] **Step 5: Commit.**

### Task 3: Commits

**Files:**
- Create: `src/store/commit.hpp`, `src/store/commit.cpp`
- Modify: `src/store/task.hpp/.cpp`, `src/store/program.hpp/.cpp`
- Test: `tests/store/commit_test.cpp`

**Interfaces:**
- Consumes: Task 2.
- Produces:
  - `struct Diagnostic { FileId file; uint32_t statement; uint32_t code; uint64_t payload; };` ordered by
    `(file, statement, code, payload)`.
  - `void Task::write(SharedTable&, FileId, Key, uint32_t value, std::span<const Diagnostic> diagnostics = {})`
    (diagnostics travel with the entry); `void Task::reportInFile(Diagnostic)` (owned by the visited file).
  - `struct PreparedEntry { const SharedTable* table; FileId file; Key key; uint32_t value; };`
  - `using Validator = std::function<bool(std::span<const PreparedEntry>)>;` (null means accept).
  - `enum class CommitResult { Committed, Rejected };`
    `CommitResult Task::commit(const Validator& validator = {});` implementing the spec's four steps: prepare
    without the lock; under `Program`'s mutex take the next number, run the validator, recheck each prepared-empty
    slot; publish record-keyed entries (Task 4 adds them) then stamped entries; release-store `lastStored`.
  - `std::vector<Diagnostic> Program::diagnostics() const` (published diagnostics, sorted).
  - `struct CommitHooks { std::function<void()> afterPrepare, afterDecide, beforeAnnounce; };`
    `void Program::setHooksForTest(CommitHooks)` under `TSPP_STORE_TESTING`.

- [ ] **Step 1: Write the failing tests** in `tests/store/commit_test.cpp`: `FirstWriterWins` (tasks A and B write
  key k with 1 and 2; A commits first; a fresh task reads 1); `LosingEntryDropsItsDiagnostics` (B's diagnostic
  attached to its losing entry is absent from `diagnostics()`, A's present); `TwoPreparedWritersOneWins` (hooks:
  A pauses at `afterPrepare` while B commits the same key; A resumes; exactly one value is visible and A's entry
  and diagnostic are dropped); `ReaderPausedMidCommitSeesNoStampedEntry` (A pauses at `beforeAnnounce`; reader C
  with a fresh snapshot reads 0 for A's stamped key; after A finishes and C ends its statement, C reads A's value);
  `ValidatorRejectsSecondWriter` (validator rejects when a prepared key is already filled; B's commit returns
  `Rejected` and stores nothing, its diagnostics absent); `FileDiagnosticsPublishWithFileCommit`.
  Pausing uses `std::latch` pairs, never sleeps.
- [ ] **Step 2: Run** `--gtest_filter='Commit*'`. Expected: compile failure.
- [ ] **Step 3: Implement** `Task::commit` and `Program::diagnostics`.
- [ ] **Step 4: Run** under `build/dev` and `build/tsan`. Expected: PASS, no TSan reports.
- [ ] **Step 5: Commit.**

### Task 4: Records and record-keyed tables

**Files:**
- Create: `src/store/records.hpp`, `src/store/records.cpp`
- Modify: `src/store/task.hpp/.cpp`, `src/store/commit.cpp`, `src/store/program.hpp`
- Test: `tests/store/records_test.cpp`

**Interfaces:**
- Consumes: Tasks 2-3.
- Produces:
  - `class RecordStore { RecordId intern(std::span<const uint32_t> words); std::span<const uint32_t>
    contents(RecordId) const; size_t size() const; }` sharded find-or-add (shard by hash; one mutex per shard);
    contents live in a program-lifetime arena. Ids count from 1.
  - `RecordId Task::intern(std::span<const uint32_t> words, bool refersToLocal)`: when `refersToLocal` is false,
    `Program::records().intern(words)`; otherwise a task-local record with `kLocalBit | localIndex`.
  - `std::span<const uint32_t> Task::contents(RecordId)` for either kind.
  - `class RecordTable { RecordTable(Program&, size_t capacity); }`; `uint32_t Task::read(const RecordTable&,
    RecordId)` and `void Task::write(RecordTable&, RecordId, uint32_t value, std::span<const Diagnostic> = {})`.
    `LOCAL` keys stay task-local; published keys are logged and committed in log order with release stores and no
    stamp, before the stamped entries.
  - Commit asserts (`TSPP_ASSERT`) that no published entry's key or value has `kLocalBit` set.

- [ ] **Step 1: Write the failing tests**: `EqualContentGivesOneId` (two tasks on two threads intern the same
  words; one id); `LocalRecordsStayLocal` (a record with `refersToLocal` gets `isLocal(id)` and is not in
  `records().size()`); `RecordKeyedEntriesVisibleInLogOrder` (A writes record-keyed entries r1 then r2 and pauses
  at `beforeAnnounce` after publishing them; a reader that sees r2 also sees r1); `PublishedDataOutlivesWriter`
  (task A interns and commits a record-keyed entry, A is destroyed, task B creates a local record that reuses
  local index 0; a third task reads A's entry and contents unchanged); `LocalIdNeverPublished` (death test:
  committing a shared entry whose value has `kLocalBit` asserts).
- [ ] **Step 2: Run** `--gtest_filter='Record*:Published*:Local*'`. Expected: compile failure.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** under dev and tsan. Expected: PASS.
- [ ] **Step 5: Commit.**

### Task 5: Program order, discard, recheck and the last round

**Files:**
- Create: `src/store/ordered.hpp`, `src/store/driver.hpp`, `src/store/driver.cpp`
- Modify: `src/store/program.hpp/.cpp`, `src/store/task.hpp/.cpp`
- Test: `tests/store/driver_test.cpp`

**Interfaces:**
- Consumes: Tasks 2-4.
- Produces:
  - `class OrderedTable { OrderedTable(Program&, size_t keys); }` storing value and the computing file's rank.
    `uint32_t Task::read(const OrderedTable&, FileId, Key)` returns 0 for an entry computed for a file ranked
    after the visited file. `void Task::write(OrderedTable&, FileId, Key, uint32_t value)` marks the task
    `needsLastRound()` unless `Program::finalPrefix() >= rankOf(visitedFile)` or the task is the last-round task.
  - `uint32_t Program::finalPrefix() const` (count of leading files in program order that are final);
    `void Program::markFinal(FileId)`.
  - `enum class FileOutcome { Done, Recheck, LastRound };`
    `using FileChecker = std::function<FileOutcome(Task&, FileId)>;` (the checker calls `beginFile`, does its
    work, and returns `Recheck` or `LastRound` to discard).
  - `struct DriverStats { uint64_t commits, rejected, rechecks, lastRoundFiles; double lockWaitSeconds,
    discardedSeconds, lastRoundSeconds; };`
    `DriverStats runProgram(Program&, int threads, const FileChecker&, const Validator& = {});` running files in a
    `tbb::task_arena(threads)` / `tbb::task_group`, heaviest first by an optional weight callback
    (`std::function<uint64_t(FileId)>`, default program order), committing after each `Done` file, resubmitting
    `Recheck` and files whose commit was `Rejected`, holding `LastRound` files, then running the last round
    serially in program order with a task flagged `lastRound()` that is never discarded.

- [ ] **Step 1: Write the failing tests**: `EmptyFileBecomesFinal`; `DiscardedTaskLeavesNoEntriesOrDiagnostics`;
  `OrderedEntryHiddenFromEarlierFile` (file 2's task writes ordered key k; file 1's task reads 0 and computes its
  own); `OrderedWriteBeforeFinalPrefixGoesToLastRound`; `LastRoundIsNeverDiscarded` (a checker that always
  writes an ordered key still finishes); `RecheckAfterRejectedCommitSucceeds` (validator rejects the first commit
  of file 3 only; the run ends with file 3 committed once and `rechecks == 1`).
- [ ] **Step 2: Run** `--gtest_filter='*Final*:*Discard*:*Ordered*:*LastRound*:*Recheck*'`. Expected: compile
  failure.
- [ ] **Step 3: Implement.** `discardedSeconds` sums the wall time of tasks that ended in `Recheck`, `LastRound`
  or `Rejected`; `lockWaitSeconds` the time from requesting to holding the commit mutex.
- [ ] **Step 4: Run** under dev and tsan. Expected: PASS.
- [ ] **Step 5: Commit.**

### Task 6: Porting patterns

**Files:**
- Test: `tests/store/porting_test.cpp`
- Modify (only if a pattern needs it): `src/store/task.hpp/.cpp`

**Interfaces:**
- Consumes: `Task::writeProvisional`, `TaskLocalTable`, `SharedTable`.
- Produces: nothing new unless a test shows a gap; any addition is named in the commit message.

- [ ] **Step 1: Write the tests**, each a small function written in the shape of its Go original:
  `ProvisionalPlaceholderThenAnswer` (shape of `checkComputedPropertyName`: read 0, `writeProvisional`
  placeholder, a recursive call reads the placeholder, `write` the answer; after commit, another task reads the
  answer and never the placeholder); `FlagSetAndClearedAroundRecursion` (shape of `getNarrowedTypeOfSymbol`'s
  `InCheckIdentifier`: a `TaskLocalTable` flag set, recursive call sees it, cleared after; nothing logged);
  `ComputedEmptyDistinctFromUncomputed` (variance shape: value encoding with `kEmpty = 1`, list records otherwise;
  a fresh task reads 0 before any write and `kEmpty` after commit).
- [ ] **Step 2: Run** `--gtest_filter='*Placeholder*:*Flag*:*ComputedEmpty*'`. Expected: PASS, or a failure that
  names a missing API, which this task then adds.
- [ ] **Step 3: Run** `scripts/check.sh --full --asan`. Expected: pass. Open PR 1 (Tasks 1-6).
- [ ] **Step 4: Commit.**

### Task 7: The workload, executors and report

**Files:**
- Create: `bench/store/CMakeLists.txt`, `bench/store/workload.hpp`, `bench/store/workload.cpp` (generator and
  parameters), `bench/store/executors.hpp`, `bench/store/executors.cpp` (serial, private, store),
  `bench/store/report.hpp`, `bench/store/report.cpp`, `bench/store/main.cpp` (`store-sim`)
- Modify: `CMakeLists.txt` (add `add_subdirectory(bench/store)`), `tests/CMakeLists.txt`
- Test: `tests/store/workload_test.cpp`

**Interfaces:**
- Consumes: Tasks 1-5.
- Produces:
  - `struct Parameters { uint32_t files, statementsPerFile, queriesPerStatement; double sharedFraction,
    recordFraction, orderedFraction, diagnosticFraction; uint32_t dependencyDepth; uint32_t sharedKeys;
    double readersPerSharedKey; uint64_t workPerComputation; double fileCostSkew; uint64_t seed; };`
    `Parameters loadParameters(const std::string& path);` (one `name = value` per line).
  - `struct Workload { /* files, statements, queries, DAG */ };` `Workload generate(const Parameters&);`
  - `struct Report { std::vector<std::string> lines; };` (per statement: requested keys and result contents in
    source order; then diagnostics in program order); `std::string Report::digest() const` (hex of a 64-bit
    FNV-1a over the lines; it only needs to tell reports apart).
  - `struct Counters { uint64_t computed, hits, misses; DriverStats driver; };`
  - `Report runSerial(const Workload&, Counters&);` `Report runPrivate(const Workload&, int threads, Counters&);`
    `Report runStore(const Workload&, int threads, Counters&);`
  - `store-sim --params <file> --executor serial|private|store --threads N [--report <file>]` prints one line
    `executor=… threads=… wall=… user=… sys=… digest=…` plus counters.
  - `store-sim --microbench` prints nanoseconds per shared-table read (hit and miss), task write, record intern
    (new and existing), and commit per entry, each over 10M operations on one thread.

- [ ] **Step 1: Write the failing tests**: `DiamondGivesOneReportInBothCommitOrders` (two files both need P, which
  needs Q; forcing either file to commit first through `CommitHooks` gives the serial report);
  `InvalidCommitThenRecheckGivesSerialReport`; `OrderedReachedFirstByLaterFileThroughCachedParent` (file 2
  computes parent R which requests ordered O; file 1 later requests R; the report has file 1's serial answer for
  O); `DeterministicAcrossThreadCounts` (a 200-file generated workload at 1, 2, 4, 8, 16, 32 threads and a 64-thread
  run on an 8-file workload, each equal to `runSerial`); `PrivateEqualsSerial`.
- [ ] **Step 2: Register** `tspp_add_test(store_workload_test SOURCES store/workload_test.cpp DEPS
  tspp_store_workload)` with `TSPP_STORE_TESTING` defined (the workload library `tspp_store_workload` is
  `bench/store` minus `main.cpp`), and run `build/dev/tests/store_workload_test`. Expected: compile failure.
- [ ] **Step 3: Implement** the generator (seeded `std::mt19937_64`; values are hashes of inputs and, for ordered
  queries, the rank of the first requesting file in program order), the three executors (the private executor
  gives each thread its own `FrozenTable`-like dense arrays and its own record map, no atomics, and splits files
  round-robin as tsgo does), and `store-sim`.
- [ ] **Step 4: Run** the tests under dev and tsan. Expected: PASS.
- [ ] **Step 5: Run** `scripts/check.sh --full --asan`; open PR 2. **Commit.**

### Task 8: Calibration

**Files:**
- Create: `bench/store/params/t3code-server.params`, `bench/store/params/vscode.params`,
  `bench/store/calibrate.sh`
- Temporary, never committed: a census patch to `src/checker` (counters at `getTypeOfSymbol`,
  `getDeclaredTypeOfSymbol`, `resolveStructuredTypeMembers`, instantiation, and `checkExpressionCached`, at entry
  and on their miss paths: hit and miss counts, exclusive miss instructions via callgrind, requesting file per key)

**Interfaces:**
- Consumes: Task 7's `Parameters` format and `store-sim`.
- Produces: two parameter files, each starting with comment lines naming the tspp, t3code and VS Code revisions and
  the seed; `calibrate.sh <params> <tsrs> <project>` prints the private executor's CPU ratios at 4, 8 and 16 threads
  over one thread next to tsrs's `--checkers 4|8|16` ratios on the project.

- [ ] **Step 1: Apply the census patch** in a scratch worktree, run it on t3code `apps/server/tsconfig.json` and VS
  Code `src/tsconfig.json`, and derive `Parameters` (files, statements and queries per file, shared fraction,
  readers per shared key, dependency depth, record share, cost per computation so the serial reference matches the
  checker's time per computed entry, file cost skew).
- [ ] **Step 2: Write** both `.params` files and `calibrate.sh`.
- [ ] **Step 3: Run** `bench/store/calibrate.sh` for both. Expected: the private ratios fall within tsrs's run
  range at each thread count; if not, adjust `sharedFraction`/`readersPerSharedKey` and rerun. If no setting
  matches, stop and report "inconclusive" per the spec.
- [ ] **Step 4: Commit** the parameter files and script (not the census patch).

### Task 9: Measurements and the decision

**Files:**
- Create: `bench/store/measure.sh`
- Modify: `docs/research/rust-ports-and-cpp.md` (new section "Store prototype (M4a), <date>")

**Interfaces:**
- Consumes: `store-sim`, the parameter files.
- Produces: `measure.sh <params>` runs serial, private and store at 1, 2, 4, 8, 16, 32 threads, five rotations, each
  a fresh process under `/usr/bin/time`, pinned with `taskset`, and prints medians with min-max of wall, user+sys,
  peak RSS, and the store's lock wait, discarded CPU and last-round time.

- [ ] **Step 1: Write** `measure.sh`.
- [ ] **Step 2: Run** it for both parameter files on a quiet core range (`systemd-run --user --scope -p
  CPUQuota=3200% taskset -c 96-127`). Also run `store-sim`'s per-operation microbenchmarks.
- [ ] **Step 3: Write** the research section: tables, the goal-by-goal verdict (goals 3, 4, 5 with their named
  denominators), and the decision (pass, fail with diagnosis, memory-only fail, or inconclusive).
- [ ] **Step 4: Run** `scripts/check.sh --full --asan`; open PR 3. **Commit.**
