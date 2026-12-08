#include <vector>

#include "store/task.hpp"

namespace tspp::store {

CommitResult Task::commit(const Validator& validator) {
  // 1. Prepare, without the lock: the logged entries with their values, and which slots are still empty.
  std::vector<PreparedEntry> prepared;
  std::vector<size_t> candidates;  // indexes into log_ of entries whose slot was empty
  prepared.reserve(log_.size());
  for (size_t i = 0; i < log_.size(); i++) {
    const LogEntry& entry = log_[i];
    uint32_t value = local_.find(localKey(*entry.table, entry.key))->second.value;
    prepared.push_back(PreparedEntry{.table = entry.table, .file = entry.file, .key = entry.key, .value = value});
    if (cellValue(entry.table->load(entry.key)) == 0) {
      candidates.push_back(i);
    }
  }
  if (program_.hooks_.afterPrepare) {
    program_.hooks_.afterPrepare(*this);
  }

  std::lock_guard lock(program_.commitMutex_);
  // 2. Decide: validate against the current shared state, then recheck each slot prepare found empty, since a
  // commit that took the lock first may have filled it.
  if (validator && !validator(prepared)) {
    log_.clear();
    entryDiagnostics_.clear();
    fileDiagnostics_.clear();
    return CommitResult::Rejected;
  }
  CommitNumber number = program_.lastCommit_ + 1;
  std::vector<size_t> winners;
  winners.reserve(candidates.size());
  for (size_t i : candidates) {
    if (cellValue(log_[i].table->load(log_[i].key)) == 0) {
      winners.push_back(i);
    }
  }
  if (program_.hooks_.afterDecide) {
    program_.hooks_.afterDecide(*this);
  }

  // 3. Publish: the stamped entries, then the diagnostics of the winners and of the file's walk, and last the
  // commit's number, after which its entries become visible all at once.
  for (size_t i : winners) {
    const LogEntry& entry = log_[i];
    entry.table->cells_.at(entry.key).store(packCell(prepared[i].value, number), std::memory_order_release);
    auto first = entryDiagnostics_.begin() + entry.firstDiagnostic;
    program_.diagnostics_.insert(program_.diagnostics_.end(), first, first + entry.diagnosticCount);
  }
  program_.diagnostics_.insert(program_.diagnostics_.end(), fileDiagnostics_.begin(), fileDiagnostics_.end());
  if (program_.hooks_.beforeAnnounce) {
    program_.hooks_.beforeAnnounce(*this);
  }
  program_.lastCommit_ = number;
  program_.lastStored_.store(number, std::memory_order_release);

  log_.clear();
  entryDiagnostics_.clear();
  fileDiagnostics_.clear();
  return CommitResult::Committed;
}

}  // namespace tspp::store
