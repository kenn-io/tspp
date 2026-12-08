#include "store/task.hpp"

namespace tspp::store {

void Task::beginFile(FileId file) {
  TSPP_ASSERT(file < program_.fileCount(), "store: file out of range");
  visited_ = file;
  visitedSnapshot_ = program_.lastStored();
  snapshots_.clear();
}

void Task::endStatement() { snapshots_.clear(); }

CommitNumber Task::snapshotOf(FileId file) {
  if (file == visited_) {
    return visitedSnapshot_;
  }
  auto [it, inserted] = snapshots_.try_emplace(file, 0);
  if (inserted) {
    it->second = program_.lastStored();
  }
  return it->second;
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
  return it == local_.end() ? 0 : it->second.value;
}

void Task::write(SharedTable& table, FileId file, Key key, uint32_t value, std::span<const Diagnostic> diagnostics) {
  checkKey(file, key);
  TSPP_ASSERT(value != 0, "store: 0 means not computed");
  Local& local = local_[localKey(table, key)];
  TSPP_ASSERT(!local.logged, "store: a key is written once per task");
  local = Local{.value = value, .logged = true};
  log_.push_back(LogEntry{.table = &table,
                          .file = file,
                          .key = key,
                          .firstDiagnostic = static_cast<uint32_t>(entryDiagnostics_.size()),
                          .diagnosticCount = static_cast<uint32_t>(diagnostics.size())});
  entryDiagnostics_.insert(entryDiagnostics_.end(), diagnostics.begin(), diagnostics.end());
}

void Task::writeProvisional(SharedTable& table, FileId file, Key key, uint32_t value) {
  checkKey(file, key);
  Local& local = local_[localKey(table, key)];
  TSPP_ASSERT(!local.logged, "store: a provisional value cannot replace a written one");
  local = Local{.value = value, .logged = false};
}

}  // namespace tspp::store
