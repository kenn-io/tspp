#include <chrono>
#include <utility>
#include <vector>

#include "store/task.hpp"

namespace tspp::store {

CommitResult Task::commit(const Validator& validator) {
  TSPP_ASSERT(!needsLastRound_ || lastRound_, "store: a task that needs the last round cannot commit");
  // 1. Prepare, without the lock: find slots that are still empty, and materialize PreparedEntry only when a
  // validator needs to inspect them.
  std::vector<PreparedEntry> prepared;
  std::vector<size_t> candidates;        // indexes into log_ of entries whose slot was empty
  std::vector<size_t> recordCandidates;  // the same for recordLog_
  if (validator) {
    prepared.reserve(log_.size() + recordLog_.size());
  }
  candidates.reserve(log_.size());
  for (size_t i = 0; i < log_.size(); i++) {
    const LogEntry& entry = log_[i];
    if (validator) {
      prepared.push_back(
          PreparedEntry{.table = entry.table, .file = entry.file, .key = entry.key, .value = entry.value});
    }
    if (cellValue(entry.table->load(entry.key)) == 0) {
      candidates.push_back(i);
    }
  }
  recordCandidates.reserve(recordLog_.size());
  for (size_t i = 0; i < recordLog_.size(); i++) {
    const RecordLogEntry& entry = recordLog_[i];
    if (validator) {
      prepared.push_back(PreparedEntry{.value = entry.value, .recordTable = entry.table, .record = entry.id});
    }
    if (cellValue(entry.table->load(entry.id)) == 0) {
      recordCandidates.push_back(i);
    }
  }
  if (program_.hooks_.afterPrepare) {
    program_.hooks_.afterPrepare(*this);
  }

  auto waitStart = std::chrono::steady_clock::now();
  std::lock_guard lock(program_.commitMutex_);
  program_.lockWaitNanos_.fetch_add(
      static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStart).count()),
      std::memory_order_relaxed);
  // 2. Decide: validate against the current shared state, then recheck each slot prepare found empty, since a
  // commit that took the lock first may have filled it.
  if (validator && !validator(prepared)) {
    clearLog();
    rejected_ = true;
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
  std::vector<size_t> recordWinners;
  recordWinners.reserve(recordCandidates.size());
  for (size_t i : recordCandidates) {
    if (cellValue(recordLog_[i].table->load(recordLog_[i].id)) == 0) {
      recordWinners.push_back(i);
    }
  }
  if (program_.hooks_.afterDecide) {
    program_.hooks_.afterDecide(*this);
  }

  // 3. Publish. Record-keyed entries first, in log order, each with a release CAS (so concurrent EarlyPublish::Allow
  // writers cannot be overwritten): a reader that finds one also finds everything stored before it. Then the stamped
  // entries, the diagnostics and payloads of the winners and of the file's walk, and last the commit's number, after
  // which the stamped entries become visible all at once.
  auto publishDiagnostics = [&](uint32_t first, uint32_t count) {
    if (count == 0) {
      return;
    }
    auto begin = entryDiagnostics_.begin() + first;
    program_.diagnostics_.insert(program_.diagnostics_.end(), begin, begin + count);
  };
  auto publishPayloads = [&](uint32_t first, uint32_t count) {
    if (count == 0) {
      return;
    }
    for (uint32_t k = 0; k < count; ++k) {
      program_.diagnosticPayloads_.push_back(std::move(entryPayloads_[first + k]));
    }
  };
  for (size_t i : recordWinners) {
    const RecordLogEntry& entry = recordLog_[i];
    uint64_t expected = 0;
    if (entry.table->cells_.at(entry.id).compare_exchange_strong(
            expected, packCell(entry.value, number), std::memory_order_acq_rel, std::memory_order_acquire)) {
      publishDiagnostics(entry.firstDiagnostic, entry.diagnosticCount);
      publishPayloads(entry.firstPayload, entry.payloadCount);
      if (program_.hooks_.afterRecordStore) {
        program_.hooks_.afterRecordStore(*this);
      }
    }
  }
  for (size_t i : winners) {
    const LogEntry& entry = log_[i];
    if (entry.rank != kNoRank) {
      // The rank is read after the value's acquire load, so a relaxed store before the value's release suffices.
      static_cast<OrderedTable*>(entry.table)->ranks_.at(entry.key).store(entry.rank, std::memory_order_relaxed);
    }
    entry.table->cells_.at(entry.key).store(packCell(entry.value, number), std::memory_order_release);
    publishDiagnostics(entry.firstDiagnostic, entry.diagnosticCount);
    publishPayloads(entry.firstPayload, entry.payloadCount);
  }
  if (!fileDiagnostics_.empty()) {
    program_.diagnostics_.insert(program_.diagnostics_.end(), fileDiagnostics_.begin(), fileDiagnostics_.end());
  }
  if (!filePayloads_.empty()) {
    for (DiagnosticPayload& p : filePayloads_) {
      program_.diagnosticPayloads_.push_back(std::move(p));
    }
  }
  if (program_.hooks_.beforeAnnounce) {
    program_.hooks_.beforeAnnounce(*this);
  }
  program_.lastCommit_ = number;
  program_.lastStored_.store(number, std::memory_order_release);

  clearLog();
  return CommitResult::Committed;
}

}  // namespace tspp::store
