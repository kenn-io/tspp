#pragma once

// A task checks files on one thread. It reads the shared tables and its own task-local part, and writes only its
// own part until a commit publishes what it logged (or an EarlyPublish::Allow RecordTable entry publishes via CAS).

#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "core/arena.hpp"
#include "core/assert.hpp"
#include "store/commit.hpp"
#include "store/dense_pages.hpp"
#include "store/ids.hpp"
#include "store/ordered.hpp"
#include "store/program.hpp"
#include "store/query_frame.hpp"
#include "store/table.hpp"

namespace tspp::store {

class Task {
 public:
  explicit Task(Program& program) : program_(program), tableLocals_(program.tableCount()) {}
  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;

  // Starts checking `file`. Its snapshot is taken now and kept until the next beginFile, so the file does not
  // change during the visit. Must be called with no uncommitted writes, diagnostics, or unresolved provisional
  // placeholders pending from a previous file.
  void beginFile(FileId file);
  FileId visitedFile() const { return visited_; }
  bool earlierFilesFinalAtStart() const { return prefixAtStart_ >= visited_; }
  // Called at a statement boundary with nothing in progress: other files' entries committed since their snapshots
  // become visible.
  void endStatement();

  uint32_t read(const SharedTable& table, FileId file, Key key) {
    if (file == visited_) {
      uint32_t rel = key - visitedFirstKey_;
      TSPP_ASSERT(rel < visitedKeyCount_, "store: key outside its file");
      if (table.index() < tableLocals_.size()) {
        const auto& visited = tableLocals_[table.index()].visited;
        if (rel < visited.size()) {
          const LocalSlot& slot = visited[rel];
          if ((slot.meta & kVisitedGenMask) == visitedGen_) {
            if ((slot.meta & kDiagBit) != 0) [[unlikely]] {
              holdBackEnclosingQueries();
            }
            return slot.value;
          }
        }
      }
      if (!table.fileHasWrite(file)) {
        return 0;
      }
      uint64_t cell = table.load(key);
      if (cellValue(cell) != 0 && cellStamp(cell) <= visitedSnapshot_) {
        return cellValue(cell);
      }
      hiddenMisses_ += cellValue(cell) != 0 ? 1 : 0;
      return 0;
    }
#ifndef NDEBUG
    checkKey(file, key);
#endif
    if (file < snapshots_.size()) [[likely]] {
      uint64_t slot = snapshots_[file];
      if ((slot >> 32) == epoch_) [[likely]] {
        CommitNumber snapshot = static_cast<CommitNumber>(slot);
        uint32_t sharedVal = 0;
        if (table.fileHasWrite(file)) {
          uint64_t cell = table.load(key);
          sharedVal = cellValue(cell);
          if (sharedVal != 0 && cellStamp(cell) <= snapshot) [[likely]] {
            return sharedVal;
          }
        }
        if (uint32_t local = readOtherLocal(table, key); local != 0) {
          return local;
        }
        hiddenMisses_ += sharedVal != 0 ? 1 : 0;
        return 0;
      }
    }
    return readOtherSlow(table, file, key);
  }
  // Stores `value` for this task and logs it for the next commit (unless `table` is KeepVisitedFileLocal and
  // `file == visited`, in which case the entry stays local and its diagnostics/payloads publish with the file).
  // A key is written once per task. Diagnostics and payloads are published only if this entry wins its key.
  void write(SharedTable& table, FileId file, Key key, uint32_t value, std::span<const Diagnostic> diagnostics = {},
             std::span<const DiagnosticPayload> payloads = {});
  void writeWithPayloads(SharedTable& table, FileId file, Key key, uint32_t value,
                         std::span<const DiagnosticPayload> payloads) {
    write(table, file, key, value, {}, payloads);
  }
  // Reports a diagnostic of the visited file's own walk, published by the commit that ends the file.
  void reportInFile(Diagnostic diagnostic) {
    fileDiagnostics_.push_back(diagnostic);
    holdBackEnclosingQueries();
  }
  void reportInFilePayload(DiagnosticPayload payload) {
    filePayloads_.push_back(std::move(payload));
    holdBackEnclosingQueries();
  }
  void reportInFilePayloads(std::span<const DiagnosticPayload> payloads) {
    if (!payloads.empty()) {
      filePayloads_.insert(filePayloads_.end(), payloads.begin(), payloads.end());
      holdBackEnclosingQueries();
    }
  }
  // Publishes what this task logged since its last commit. On rejection nothing is stored, and the caller discards
  // the task.
  CommitResult commit(const Validator& validator = {});
  // Stores a placeholder this task reads until it writes the answer, such as a circularity marker set before
  // recursing. Never logged.
  void writeProvisional(SharedTable& table, FileId file, Key key, uint32_t value);

  // Interns a record. A record whose words refer to a task-local record stays in this task with a kLocalBit id;
  // any other is published at once.
  RecordId intern(std::span<const uint32_t> words, bool refersToLocal);
  std::span<const uint32_t> contents(RecordId id) const;

  uint32_t read(const RecordTable& table, RecordId id);
  void write(RecordTable& table, RecordId id, uint32_t value, std::span<const Diagnostic> diagnostics = {},
             std::span<const DiagnosticPayload> payloads = {});
  void writeWithPayloads(RecordTable& table, RecordId id, uint32_t value, std::span<const DiagnosticPayload> payloads) {
    write(table, id, value, {}, payloads);
  }
  // Writes a diagnostic-free RecordTable entry. When `table.earlyPublish() == EarlyPublish::Allow`,
  // `mayPublishEarly()`, and `!isLocal(id)`, publishes immediately via CAS and returns the canonical winning value
  // (ours or an earlier thread's). Otherwise behaves like write() and returns `value`.
  uint32_t writeEarly(RecordTable& table, RecordId id, uint32_t value);

  // Order-dependent results. A read ignores an entry computed for a file later than the visited one. A write marks
  // the task as needing the last round unless every earlier file was final when the task started, or this is the
  // last-round task.
  uint32_t read(const OrderedTable& table, FileId file, Key key);
  void write(OrderedTable& table, FileId file, Key key, uint32_t value, std::span<const Diagnostic> diagnostics = {},
             std::span<const DiagnosticPayload> payloads = {});
  void writeWithPayloads(OrderedTable& table, FileId file, Key key, uint32_t value,
                         std::span<const DiagnosticPayload> payloads) {
    write(table, file, key, value, {}, payloads);
  }
  bool needsLastRound() const { return needsLastRound_; }
  // The last-round task checks files in program order while nothing else runs; it is never discarded.
  void setLastRound() { lastRound_ = true; }
  bool lastRound() const { return lastRound_; }

  // Nestable hold-back counter preventing early publication of pure RecordTable entries while speculative or
  // order-dependent evaluation is active.
  void beginHoldBack() { holdBack_++; }
  void endHoldBack() {
    TSPP_ASSERT(holdBack_ > 0, "store: unbalanced endHoldBack");
    holdBack_--;
  }
  uint32_t holdBackDepth() const { return holdBack_; }
  // Permanently disables early publication for the remainder of this task.
  void stopEarlyPublish() { earlyPublishDisabled_ = true; }
  bool mayPublishEarly() const {
    return holdBack_ == 0 && activeProvisionals_ == 0 && !earlyPublishDisabled_ && !needsLastRound_;
  }
  uint64_t earlyPublishes() const { return earlyPublishes_; }

  class HoldBackGuard {
   public:
    explicit HoldBackGuard(Task& task) : task_(task) { task_.beginHoldBack(); }
    HoldBackGuard(const HoldBackGuard&) = delete;
    HoldBackGuard& operator=(const HoldBackGuard&) = delete;
    ~HoldBackGuard() { task_.endHoldBack(); }

   private:
    Task& task_;
  };

  // Tracks nested query scopes on this task: if any child query buffers an entry carrying diagnostics or payloads,
  // every enclosing query scope holds back early publication until it exits, while independent sibling or later
  // queries remain eligible for early publication.
  void beginQuery() { queryHeldBack_.push_back(false); }
  void endQuery() {
    TSPP_ASSERT(!queryHeldBack_.empty(), "store: unbalanced endQuery");
    if (queryHeldBack_.back()) {
      endHoldBack();
    }
    queryHeldBack_.pop_back();
  }

  class QueryGuard {
   public:
    explicit QueryGuard(Task& task) : task_(task) { task_.beginQuery(); }
    QueryGuard(const QueryGuard&) = delete;
    QueryGuard& operator=(const QueryGuard&) = delete;
    ~QueryGuard() { task_.endQuery(); }

   private:
    Task& task_;
  };

  // Combines Task::QueryGuard with QueryFrameStack<Diag>::Scope so nested cached queries automatically propagate
  // unpublished diagnostic dependencies to enclosing early-publish eligibility.
  template <class Diag>
  class QueryFrameScope {
   public:
    QueryFrameScope(Task& task, QueryFrameStack<Diag>& stack) : query_(task), scope_(stack) {}
    QueryFrameScope(const QueryFrameScope&) = delete;
    QueryFrameScope& operator=(const QueryFrameScope&) = delete;

    std::span<const Diag> peek() const { return scope_.peek(); }
    bool isHeldBack() const { return scope_.isHeldBack(); }
    void commitAndDrop() { scope_.commitAndDrop(); }
    std::vector<Diag> take() { return scope_.take(); }
    void bubble() { scope_.bubble(); }
    void discard() { scope_.discard(); }

   private:
    QueryGuard query_;
    typename QueryFrameStack<Diag>::Scope scope_;
  };

  size_t loggedCount() const { return log_.size() + recordLog_.size(); }
  // Reads that missed although another task had published the entry, because this task's snapshot predates it.
  uint64_t hiddenMisses() const { return hiddenMisses_; }

 private:
  struct LocalSlot {
    uint32_t value = 0;
    // Bit 31 (kDiagBit) marks an entry carrying (or depending on) uncommitted diagnostics/payloads.
    // For SharedTable::visited: low 31 bits match visitedGen_ (provisional) or visitedGen_ | 1 (logged).
    // For SharedTable::other and RecordTable: low 31 bits are 0 = empty, 1 = provisional/local-record, 2 = logged.
    uint32_t meta = 0;
  };
  static constexpr uint32_t kDiagBit = uint32_t{1} << 31;
  static constexpr uint32_t kVisitedGenMask = ~(uint32_t{1} | kDiagBit);
  struct TableLocal {
    // SharedTable: flat array for visited file (indexed by key - visitedFirstKey_).
    // RecordTable: flat array for local records (indexed by id & ~kLocalBit).
    std::vector<LocalSlot> visited;
    // SharedTable: 2-level 64x64 pages for cross-file keys.
    // RecordTable: 2-level 64x64 pages for published record ids.
    DenseLocalPages<LocalSlot> other;
    bool isRecordTable = false;
  };
  struct RecordLogEntry {
    RecordTable* table;
    RecordId id;
    uint32_t value;
    uint32_t firstDiagnostic;
    uint32_t diagnosticCount;
    uint32_t firstPayload;
    uint32_t payloadCount;
  };
  struct LogEntry {
    SharedTable* table;
    FileId file;
    Key key;
    uint32_t value;
    // The entry's diagnostics are entryDiagnostics_[firstDiagnostic, firstDiagnostic + diagnosticCount).
    uint32_t firstDiagnostic;
    uint32_t diagnosticCount;
    // The entry's opaque payloads are entryPayloads_[firstPayload, firstPayload + payloadCount).
    uint32_t firstPayload;
    uint32_t payloadCount;
    // For an OrderedTable entry, the rank of the file it was computed for; kNoRank otherwise.
    uint32_t rank;
  };
  static constexpr uint32_t kNoRank = ~uint32_t{0};

  static void checkValue(ValueKind kind, uint32_t value);
  bool currentQueryHeldBack() const { return !queryHeldBack_.empty() && queryHeldBack_.back(); }
  void holdBackEnclosingQueries();
  TableLocal& tableLocalFor(uint32_t tableIndex);
  uint32_t writeRecordImpl(RecordTable& table, RecordId id, uint32_t value, std::span<const Diagnostic> diagnostics,
                           std::span<const DiagnosticPayload> payloads);
  void growLocalRecords();
  uint32_t readOtherLocal(const SharedTable& table, Key key) {
    if (table.index() < tableLocals_.size()) {
      if (const LocalSlot* slot = tableLocals_[table.index()].other.tryGet(key);
          slot != nullptr && (slot->meta & ~kDiagBit) != 0) {
        if ((slot->meta & kDiagBit) != 0) [[unlikely]] {
          holdBackEnclosingQueries();
        }
        return slot->value;
      }
    }
    return 0;
  }
  [[gnu::noinline]] uint32_t readOtherSlow(const SharedTable& table, FileId file, Key key);
  void clearLog();
  CommitNumber snapshotOf(FileId file);
  void checkKey(FileId file, Key key) const;

  Program& program_;
  static constexpr FileId kNoFile = ~FileId{0};
  FileId visited_ = kNoFile;
  Key visitedFirstKey_ = 0;
  Key visitedKeyCount_ = 0;
  uint32_t visitedGen_ = 2;
  CommitNumber visitedSnapshot_ = 0;
  CommitNumber epochCommit_ = 0;
  uint32_t prefixAtStart_ = 0;
  // Per file, the snapshot taken in the current epoch: (epoch << 32) | commit number. A new statement or file starts
  // a new epoch, which drops every snapshot without touching the array.
  std::vector<uint64_t> snapshots_;
  uint64_t epoch_ = 1;
  core::Arena localArena_;
  std::vector<TableLocal> tableLocals_;
  bool needsLastRound_ = false;
  bool lastRound_ = false;
  uint32_t holdBack_ = 0;
  bool earlyPublishDisabled_ = false;
  uint64_t earlyPublishes_ = 0;
  std::vector<LogEntry> log_;
  std::vector<RecordLogEntry> recordLog_;
  std::vector<PreparedEntry> commitPrepared_;
  std::vector<size_t> commitCandidates_;
  std::vector<size_t> commitRecordCandidates_;
  std::vector<size_t> commitWinners_;
  std::vector<size_t> commitRecordWinners_;
  uint32_t activeProvisionals_ = 0;
  bool hasVisitedLocalWrites_ = false;
  bool rejected_ = false;
  std::vector<bool> queryHeldBack_;
  std::vector<Diagnostic> entryDiagnostics_;
  std::vector<DiagnosticPayload> entryPayloads_;
  std::vector<std::span<const uint32_t>> localRecords_;
  std::vector<uint64_t> localRecordSlots_;
  size_t localRecordMaxLoad_ = 0;
  std::vector<Diagnostic> fileDiagnostics_;
  std::vector<DiagnosticPayload> filePayloads_;
  uint64_t hiddenMisses_ = 0;
};

}  // namespace tspp::store
