#pragma once

// A task checks files on one thread. It reads the shared tables and its own task-local part, and writes only its
// own part until a commit publishes what it logged.

#include <ankerl/unordered_dense.h>

#include <cstdint>
#include <vector>

#include "store/commit.hpp"
#include "store/ids.hpp"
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

  size_t loggedCount() const { return log_.size(); }

 private:
  struct Local {
    uint32_t value;
    bool logged;
  };
  struct LogEntry {
    SharedTable* table;
    FileId file;
    Key key;
    // The entry's diagnostics are entryDiagnostics_[firstDiagnostic, firstDiagnostic + diagnosticCount).
    uint32_t firstDiagnostic;
    uint32_t diagnosticCount;
  };

  static uint64_t localKey(const SharedTable& table, Key key) { return (uint64_t{table.index()} << 32) | key; }
  CommitNumber snapshotOf(FileId file);
  void checkKey(FileId file, Key key) const;

  Program& program_;
  static constexpr FileId kNoFile = ~FileId{0};
  FileId visited_ = kNoFile;
  CommitNumber visitedSnapshot_ = 0;
  ankerl::unordered_dense::map<FileId, CommitNumber> snapshots_;
  ankerl::unordered_dense::map<uint64_t, Local> local_;
  std::vector<LogEntry> log_;
  std::vector<Diagnostic> entryDiagnostics_;
  std::vector<Diagnostic> fileDiagnostics_;
};

}  // namespace tspp::store
