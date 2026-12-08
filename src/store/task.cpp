#include "store/task.hpp"

namespace tspp::store {

void Task::beginFile(FileId file) {
  TSPP_ASSERT(file < program_.fileCount(), "store: file out of range");
  visited_ = file;
  // The final prefix is read before the snapshot: the files it counts committed before they became final, so the
  // snapshot, and every later one, includes their entries.
  prefixAtStart_ = program_.finalPrefix();
  visitedSnapshot_ = program_.lastStored();
  epoch_++;
}

void Task::endStatement() { epoch_++; }

CommitNumber Task::snapshotOf(FileId file) {
  if (file == visited_) {
    return visitedSnapshot_;
  }
  if (snapshots_.empty()) {
    snapshots_.resize(program_.fileCount(), 0);
  }
  uint64_t& slot = snapshots_[file];
  if ((slot >> 32) != epoch_) {
    slot = (epoch_ << 32) | program_.lastStored();
  }
  return static_cast<CommitNumber>(slot);
}

void Task::checkKey(FileId file, Key key) const {
  const FileLayout& layout = program_.layout(file);
  TSPP_ASSERT(key - layout.firstKey < layout.keyCount, "store: key outside its file");
}

uint32_t Task::read(const SharedTable& table, FileId file, Key key) {
  checkKey(file, key);
  CommitNumber snapshot = snapshotOf(file);
  uint64_t cell = table.load(key);
  if (cellValue(cell) != 0 && cellStamp(cell) <= snapshot) {
    return cellValue(cell);
  }
  auto it = local_.find(localKey(table, key));
  if (it != local_.end()) {
    return it->second.value;
  }
  hiddenMisses_ += cellValue(cell) != 0 ? 1 : 0;
  return 0;
}

void Task::checkValue(ValueKind kind, uint32_t value) {
  TSPP_ASSERT(value != 0, "store: 0 means not computed");
  TSPP_ASSERT(kind != ValueKind::Record || !isLocal(value), "store: a task-local record id cannot be published");
}

void Task::clearLog() {
  log_.clear();
  recordLog_.clear();
  entryDiagnostics_.clear();
  fileDiagnostics_.clear();
}

void Task::write(SharedTable& table, FileId file, Key key, uint32_t value, std::span<const Diagnostic> diagnostics) {
  checkKey(file, key);
  snapshotOf(file);  // pins the file's snapshot, so a commit of the same key cannot replace this value mid-statement
  checkValue(table.kind(), value);
  Local& local = local_[localKey(table, key)];
  TSPP_ASSERT(!local.logged, "store: a key is written once per task");
  local = Local{.value = value, .logged = true};
  log_.push_back(LogEntry{.table = &table,
                          .file = file,
                          .key = key,
                          .firstDiagnostic = static_cast<uint32_t>(entryDiagnostics_.size()),
                          .diagnosticCount = static_cast<uint32_t>(diagnostics.size()),
                          .rank = kNoRank});
  entryDiagnostics_.insert(entryDiagnostics_.end(), diagnostics.begin(), diagnostics.end());
}

void Task::writeProvisional(SharedTable& table, FileId file, Key key, uint32_t value) {
  checkKey(file, key);
  snapshotOf(file);  // pins the file's snapshot, so a recursive read sees this placeholder
  Local& local = local_[localKey(table, key)];
  TSPP_ASSERT(!local.logged, "store: a provisional value cannot replace a written one");
  local = Local{.value = value, .logged = false};
}

uint32_t Task::read(const OrderedTable& table, FileId file, Key key) {
  checkKey(file, key);
  CommitNumber snapshot = snapshotOf(file);
  uint64_t cell = table.load(key);
  if (cellValue(cell) != 0 && cellStamp(cell) <= snapshot && table.rankAt(key) <= program_.rankOf(visited_)) {
    return cellValue(cell);
  }
  auto it = local_.find(localKey(table, key));
  if (it != local_.end()) {
    return it->second.value;
  }
  hiddenMisses_ += cellValue(cell) != 0 && cellStamp(cell) > snapshot ? 1 : 0;
  return 0;
}

void Task::write(OrderedTable& table, FileId file, Key key, uint32_t value, std::span<const Diagnostic> diagnostics) {
  TSPP_ASSERT(visited_ != kNoFile, "store: an ordered result needs the file it is computed for");
  write(static_cast<SharedTable&>(table), file, key, value, diagnostics);
  uint32_t rank = program_.rankOf(visited_);
  log_.back().rank = rank;
  // Trusted only if every earlier file was final when this task started: a file that became final later may have
  // committed this result after the task's snapshot, and the task would not have seen it.
  if (!lastRound_ && prefixAtStart_ < rank) {
    needsLastRound_ = true;
  }
}

RecordId Task::intern(std::span<const uint32_t> words, bool refersToLocal) {
  if (!refersToLocal) {
    return program_.records().intern(words);
  }
  std::string bytes(reinterpret_cast<const char*>(words.data()), words.size_bytes());
  auto [it, inserted] = localRecordIds_.try_emplace(std::move(bytes), 0);
  if (inserted) {
    it->second = kLocalBit | static_cast<RecordId>(localRecords_.size());
    localRecords_.emplace_back(words.begin(), words.end());
  }
  return it->second;
}

std::span<const uint32_t> Task::contents(RecordId id) const {
  if (isLocal(id)) {
    return localRecords_.at(id & ~kLocalBit);
  }
  return program_.records().contents(id);
}

uint32_t Task::read(const RecordTable& table, RecordId id) {
  if (!isLocal(id)) {
    if (uint32_t value = cellValue(table.load(id)); value != 0) {
      return value;
    }
  }
  auto it = local_.find(localKey(table, id));
  return it == local_.end() ? 0 : it->second.value;
}

void Task::write(RecordTable& table, RecordId id, uint32_t value, std::span<const Diagnostic> diagnostics) {
  Local& local = local_[localKey(table, id)];
  TSPP_ASSERT(!local.logged, "store: a key is written once per task");
  if (isLocal(id)) {
    // Results about a task-local record stay in the task, so its kind does not restrict them. Only this file can
    // reach the record, so the result's diagnostics are the file's own.
    local = Local{.value = value, .logged = false};
    fileDiagnostics_.insert(fileDiagnostics_.end(), diagnostics.begin(), diagnostics.end());
    return;
  }
  checkValue(table.kind(), value);
  local = Local{.value = value, .logged = true};
  recordLog_.push_back(RecordLogEntry{.table = &table,
                                      .id = id,
                                      .firstDiagnostic = static_cast<uint32_t>(entryDiagnostics_.size()),
                                      .diagnosticCount = static_cast<uint32_t>(diagnostics.size())});
  entryDiagnostics_.insert(entryDiagnostics_.end(), diagnostics.begin(), diagnostics.end());
}

}  // namespace tspp::store
