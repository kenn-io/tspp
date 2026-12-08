#pragma once

// A task checks files on one thread. It reads the shared tables and its own task-local part, and writes only its
// own part until a commit publishes what it logged.

#include <ankerl/unordered_dense.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "store/commit.hpp"
#include "store/ids.hpp"
#include "store/ordered.hpp"
#include "store/program.hpp"
#include "store/table.hpp"

namespace tspp::store {

class Task {
 public:
  explicit Task(Program& program) : program_(program) {}
  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;

  // Starts checking `file`. Its snapshot is taken now and kept until the next beginFile, so the file does not
  // change during the visit.
  void beginFile(FileId file);
  // Called at a statement boundary with nothing in progress: other files' entries committed since their snapshots
  // become visible.
  void endStatement();

  uint32_t read(const SharedTable& table, FileId file, Key key);
  // Stores `value` for this task and logs it for the next commit. A key is written once per task. `diagnostics` were
  // reported while evaluating it; they are published only if this entry wins its key.
  void write(SharedTable& table, FileId file, Key key, uint32_t value, std::span<const Diagnostic> diagnostics = {});
  // Reports a diagnostic of the visited file's own walk, published by the commit that ends the file.
  void reportInFile(Diagnostic diagnostic) { fileDiagnostics_.push_back(diagnostic); }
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
  void write(RecordTable& table, RecordId id, uint32_t value, std::span<const Diagnostic> diagnostics = {});

  // Order-dependent results. A read ignores an entry computed for a file later than the visited one. A write marks
  // the task as needing the last round unless every earlier file was final when the task started, or this is the
  // last-round task.
  uint32_t read(const OrderedTable& table, FileId file, Key key);
  void write(OrderedTable& table, FileId file, Key key, uint32_t value, std::span<const Diagnostic> diagnostics = {});
  bool needsLastRound() const { return needsLastRound_; }
  // The last-round task checks files in program order while nothing else runs; it is never discarded.
  void setLastRound() { lastRound_ = true; }
  bool lastRound() const { return lastRound_; }

  size_t loggedCount() const { return log_.size() + recordLog_.size(); }
  // Reads that missed although another task had published the entry, because this task's snapshot predates it.
  uint64_t hiddenMisses() const { return hiddenMisses_; }

 private:
  struct Local {
    uint32_t value;
    bool logged;
  };
  struct RecordLogEntry {
    RecordTable* table;
    RecordId id;
    uint32_t firstDiagnostic;
    uint32_t diagnosticCount;
  };
  struct LogEntry {
    SharedTable* table;
    FileId file;
    Key key;
    // The entry's diagnostics are entryDiagnostics_[firstDiagnostic, firstDiagnostic + diagnosticCount).
    uint32_t firstDiagnostic;
    uint32_t diagnosticCount;
    // For an OrderedTable entry, the rank of the file it was computed for; kNoRank otherwise.
    uint32_t rank;
  };
  static constexpr uint32_t kNoRank = ~uint32_t{0};

  static uint64_t localKey(const SharedTable& table, Key key) { return (uint64_t{table.index()} << 32) | key; }
  static uint64_t localKey(const RecordTable& table, RecordId id) { return (uint64_t{table.index()} << 32) | id; }
  static void checkValue(ValueKind kind, uint32_t value);
  void clearLog();
  CommitNumber snapshotOf(FileId file);
  void checkKey(FileId file, Key key) const;

  Program& program_;
  static constexpr FileId kNoFile = ~FileId{0};
  FileId visited_ = kNoFile;
  CommitNumber visitedSnapshot_ = 0;
  uint32_t prefixAtStart_ = 0;
  // Per file, the snapshot taken in the current epoch: (epoch << 32) | commit number. A new statement or file starts
  // a new epoch, which drops every snapshot without touching the array.
  std::vector<uint64_t> snapshots_;
  uint64_t epoch_ = 1;
  ankerl::unordered_dense::map<uint64_t, Local> local_;
  bool needsLastRound_ = false;
  bool lastRound_ = false;
  std::vector<LogEntry> log_;
  std::vector<RecordLogEntry> recordLog_;
  std::vector<Diagnostic> entryDiagnostics_;
  std::vector<std::vector<uint32_t>> localRecords_;
  ankerl::unordered_dense::map<std::string, RecordId> localRecordIds_;
  std::vector<Diagnostic> fileDiagnostics_;
  uint64_t hiddenMisses_ = 0;
};

}  // namespace tspp::store
