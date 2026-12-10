#include "store/task.hpp"

#include <cstring>

#include "store/interner.hpp"

namespace tspp::store {

Task::TableLocal& Task::tableLocalFor(uint32_t tableIndex) {
  if (tableIndex >= tableLocals_.size()) {
    tableLocals_.resize(static_cast<size_t>(tableIndex) + 1);
  }
  return tableLocals_[tableIndex];
}

void Task::beginFile(FileId file) {
  TSPP_ASSERT(file < program_.fileCount(), "store: file out of range");
  if (visited_ != kNoFile) {
    if (file != visited_ && !log_.empty()) {
      for (const LogEntry& entry : log_) {
        if (entry.file == visited_) {
          TableLocal& tl = tableLocalFor(entry.table->index());
          tl.other.get(entry.key, localArena_) = LocalSlot{.value = entry.value, .meta = 2};
        }
      }
    }
    if (!provisionals_.empty()) {
      size_t keep = 0;
      for (const ProvisionalEntry& entry : provisionals_) {
        if (entry.file == visited_) {
          TableLocal& tl = tableLocalFor(entry.tableIndex);
          uint32_t rel = entry.key - visitedFirstKey_;
          if (rel < tl.visited.size() && tl.visited[rel].meta == visitedGen_) {
            tl.other.get(entry.key, localArena_) = LocalSlot{.value = tl.visited[rel].value, .meta = 1};
            provisionals_[keep++] = entry;
          }
        } else {
          provisionals_[keep++] = entry;
        }
      }
      provisionals_.resize(keep);
    }
  }
  visited_ = file;
  const FileLayout& layout = program_.layout(file);
  visitedFirstKey_ = layout.firstKey;
  visitedKeyCount_ = layout.keyCount;
  visitedGen_ += 2;
  if (visitedGen_ == 0) {
    visitedGen_ = 2;
    for (TableLocal& tl : tableLocals_) {
      if (!tl.isRecordTable) {
        tl.visited.clear();
      }
    }
  }
  if (!provisionals_.empty()) {
    size_t keep = 0;
    for (const ProvisionalEntry& entry : provisionals_) {
      if (entry.file == file) {
        TableLocal& tl = tableLocalFor(entry.tableIndex);
        if (LocalSlot* otherSlot = tl.other.tryGet(entry.key); otherSlot != nullptr && otherSlot->meta == 1) {
          if (tl.visited.size() < visitedKeyCount_) {
            tl.visited.resize(visitedKeyCount_);
          }
          tl.visited[entry.key - visitedFirstKey_] = LocalSlot{.value = otherSlot->value, .meta = visitedGen_};
          otherSlot->meta = 0;
          provisionals_[keep++] = entry;
        }
      } else {
        provisionals_[keep++] = entry;
      }
    }
    provisionals_.resize(keep);
  }
  if (!log_.empty()) {
    for (const LogEntry& entry : log_) {
      if (entry.file == file) {
        TableLocal& tl = tableLocalFor(entry.table->index());
        if (tl.visited.size() < visitedKeyCount_) {
          tl.visited.resize(visitedKeyCount_);
        }
        tl.visited[entry.key - visitedFirstKey_] = LocalSlot{.value = entry.value, .meta = visitedGen_ | 1u};
      }
    }
  }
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
  if (file == visited_) {
    if (table.policy() == TablePolicy::KeepVisitedFileLocal) {
      if (table.index() < tableLocals_.size()) {
        const auto& visited = tableLocals_[table.index()].visited;
        uint32_t rel = key - visitedFirstKey_;
        if (rel < visited.size()) {
          const LocalSlot& slot = visited[rel];
          if ((slot.meta & ~uint32_t{1}) == visitedGen_) {
            return slot.value;
          }
        }
      }
      // Reuse an entry published cross-file by an earlier commit before this visit started.
      uint64_t cell = table.load(key);
      if (cellValue(cell) != 0 && cellStamp(cell) <= visitedSnapshot_) {
        return cellValue(cell);
      }
      hiddenMisses_ += cellValue(cell) != 0 ? 1 : 0;
      return 0;
    }
    uint64_t cell = table.load(key);
    if (cellValue(cell) != 0 && cellStamp(cell) <= visitedSnapshot_) {
      return cellValue(cell);
    }
    if (table.index() < tableLocals_.size()) {
      const auto& visited = tableLocals_[table.index()].visited;
      uint32_t rel = key - visitedFirstKey_;
      if (rel < visited.size()) {
        const LocalSlot& slot = visited[rel];
        if ((slot.meta & ~uint32_t{1}) == visitedGen_) {
          return slot.value;
        }
      }
    }
    hiddenMisses_ += cellValue(cell) != 0 ? 1 : 0;
    return 0;
  }
  CommitNumber snapshot = snapshotOf(file);
  uint64_t cell = table.load(key);
  if (cellValue(cell) != 0 && cellStamp(cell) <= snapshot) {
    return cellValue(cell);
  }
  if (table.index() < tableLocals_.size()) {
    if (const LocalSlot* slot = tableLocals_[table.index()].other.tryGet(key); slot != nullptr && slot->meta != 0) {
      return slot->value;
    }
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
  entryPayloads_.clear();
  fileDiagnostics_.clear();
  filePayloads_.clear();
}

void Task::write(SharedTable& table, FileId file, Key key, uint32_t value, std::span<const Diagnostic> diagnostics,
                 std::span<const DiagnosticPayload> payloads) {
  checkKey(file, key);
  if (file == visited_) {
    TableLocal& tl = tableLocalFor(table.index());
    if (tl.visited.size() < visitedKeyCount_) {
      tl.visited.resize(visitedKeyCount_);
    }
    LocalSlot& slot = tl.visited[key - visitedFirstKey_];
    TSPP_ASSERT(slot.meta != (visitedGen_ | 1u), "store: a key is written once per task");
    if (table.policy() == TablePolicy::KeepVisitedFileLocal) {
      TSPP_ASSERT(value != 0, "store: 0 means not computed");
      slot = LocalSlot{.value = value, .meta = visitedGen_ | 1u};
      if (!diagnostics.empty()) {
        fileDiagnostics_.insert(fileDiagnostics_.end(), diagnostics.begin(), diagnostics.end());
      }
      if (!payloads.empty()) {
        filePayloads_.insert(filePayloads_.end(), payloads.begin(), payloads.end());
      }
      return;
    }
    checkValue(table.kind(), value);
    slot = LocalSlot{.value = value, .meta = visitedGen_ | 1u};
  } else {
    snapshotOf(file);  // pins the file's snapshot, so a commit of the same key cannot replace this value mid-statement
    checkValue(table.kind(), value);
    TableLocal& tl = tableLocalFor(table.index());
    LocalSlot& slot = tl.other.get(key, localArena_);
    TSPP_ASSERT(slot.meta != 2, "store: a key is written once per task");
    slot = LocalSlot{.value = value, .meta = 2};
  }
  log_.push_back(LogEntry{.table = &table,
                          .file = file,
                          .key = key,
                          .value = value,
                          .firstDiagnostic = static_cast<uint32_t>(entryDiagnostics_.size()),
                          .diagnosticCount = static_cast<uint32_t>(diagnostics.size()),
                          .firstPayload = static_cast<uint32_t>(entryPayloads_.size()),
                          .payloadCount = static_cast<uint32_t>(payloads.size()),
                          .rank = kNoRank});
  if (!diagnostics.empty()) {
    entryDiagnostics_.insert(entryDiagnostics_.end(), diagnostics.begin(), diagnostics.end());
  }
  if (!payloads.empty()) {
    entryPayloads_.insert(entryPayloads_.end(), payloads.begin(), payloads.end());
  }
}

void Task::writeProvisional(SharedTable& table, FileId file, Key key, uint32_t value) {
  checkKey(file, key);
  if (file == visited_) {
    TableLocal& tl = tableLocalFor(table.index());
    if (tl.visited.size() < visitedKeyCount_) {
      tl.visited.resize(visitedKeyCount_);
    }
    LocalSlot& slot = tl.visited[key - visitedFirstKey_];
    TSPP_ASSERT(slot.meta != (visitedGen_ | 1u), "store: a provisional value cannot replace a written one");
    bool wasProvisional = slot.meta == visitedGen_;
    slot = LocalSlot{.value = value, .meta = visitedGen_};
    if (!wasProvisional) {
      provisionals_.push_back(ProvisionalEntry{.tableIndex = table.index(), .file = file, .key = key});
    }
    return;
  }
  snapshotOf(file);  // pins the file's snapshot, so a recursive read sees this placeholder
  TableLocal& tl = tableLocalFor(table.index());
  LocalSlot& slot = tl.other.get(key, localArena_);
  TSPP_ASSERT(slot.meta != 2, "store: a provisional value cannot replace a written one");
  bool wasProvisional = slot.meta == 1;
  slot = LocalSlot{.value = value, .meta = 1};
  if (!wasProvisional) {
    provisionals_.push_back(ProvisionalEntry{.tableIndex = table.index(), .file = file, .key = key});
  }
}

uint32_t Task::read(const OrderedTable& table, FileId file, Key key) {
  checkKey(file, key);
  CommitNumber snapshot = snapshotOf(file);
  uint64_t cell = table.load(key);
  if (cellValue(cell) != 0 && cellStamp(cell) <= snapshot && table.rankAt(key) <= program_.rankOf(visited_)) {
    return cellValue(cell);
  }
  if (table.index() < tableLocals_.size()) {
    const TableLocal& tl = tableLocals_[table.index()];
    if (file == visited_) {
      uint32_t rel = key - visitedFirstKey_;
      if (rel < tl.visited.size()) {
        const LocalSlot& slot = tl.visited[rel];
        if ((slot.meta & ~uint32_t{1}) == visitedGen_) {
          return slot.value;
        }
      }
    } else if (const LocalSlot* slot = tl.other.tryGet(key); slot != nullptr && slot->meta != 0) {
      return slot->value;
    }
  }
  hiddenMisses_ += cellValue(cell) != 0 && cellStamp(cell) > snapshot ? 1 : 0;
  return 0;
}

void Task::write(OrderedTable& table, FileId file, Key key, uint32_t value, std::span<const Diagnostic> diagnostics,
                 std::span<const DiagnosticPayload> payloads) {
  TSPP_ASSERT(visited_ != kNoFile, "store: an ordered result needs the file it is computed for");
  write(static_cast<SharedTable&>(table), file, key, value, diagnostics, payloads);
  uint32_t rank = program_.rankOf(visited_);
  log_.back().rank = rank;
  // Trusted only if every earlier file was final when this task started: a file that became final later may have
  // committed this result after the task's snapshot, and the task would not have seen it.
  if (!lastRound_ && prefixAtStart_ < rank) {
    needsLastRound_ = true;
  }
}

void Task::growLocalRecords() {
  size_t newCap = localRecordSlots_.empty() ? 64 : localRecordSlots_.size() * 2;
  std::vector<uint64_t> next(newCap, 0);
  size_t mask = newCap - 1;
  for (uint64_t entry : localRecordSlots_) {
    if (entry == 0) {
      continue;
    }
    uint32_t localIdx = static_cast<uint32_t>(entry) - 1;
    uint64_t h = hashWords(localRecords_[localIdx]);
    size_t idx = static_cast<size_t>(h) & mask;
    while (next[idx] != 0) {
      idx = (idx + 1) & mask;
    }
    next[idx] = entry;
  }
  localRecordSlots_ = std::move(next);
  localRecordMaxLoad_ = (newCap * 13) / 20;
}

RecordId Task::intern(std::span<const uint32_t> words, bool refersToLocal) {
  if (!refersToLocal) {
    return program_.records().intern(words);
  }
  uint64_t hash = hashWords(words);
  uint32_t tag = internerTag(hash);
  if (!localRecordSlots_.empty()) {
    size_t mask = localRecordSlots_.size() - 1;
    size_t idx = static_cast<size_t>(hash) & mask;
    for (;;) {
      uint64_t entry = localRecordSlots_[idx];
      if (entry == 0) {
        break;
      }
      if (bucketTag(entry) == tag) {
        uint32_t localIdx = static_cast<uint32_t>(entry) - 1;
        std::span<const uint32_t> existing = localRecords_[localIdx];
        if (existing.size() == words.size() &&
            (words.empty() || std::memcmp(existing.data(), words.data(), words.size_bytes()) == 0)) {
          return kLocalBit | localIdx;
        }
      }
      idx = (idx + 1) & mask;
    }
  }
  if (localRecords_.size() >= localRecordMaxLoad_) {
    growLocalRecords();
  }
  uint32_t localIdx = static_cast<uint32_t>(localRecords_.size());
  TSPP_ASSERT(localIdx < (kLocalBit - 1), "store: too many task-local records");
  localRecords_.push_back(localArena_.copyArray(words));
  size_t mask = localRecordSlots_.size() - 1;
  size_t idx = static_cast<size_t>(hash) & mask;
  while (localRecordSlots_[idx] != 0) {
    idx = (idx + 1) & mask;
  }
  localRecordSlots_[idx] = (uint64_t{tag} << 32) | (localIdx + 1);
  return kLocalBit | localIdx;
}

std::span<const uint32_t> Task::contents(RecordId id) const {
  if (isLocal(id)) {
    return localRecords_.at(id & ~kLocalBit);
  }
  return program_.records().contents(id);
}

uint32_t Task::read(const RecordTable& table, RecordId id) {
  if (isLocal(id)) {
    if (table.index() < tableLocals_.size()) {
      const auto& slots = tableLocals_[table.index()].visited;
      uint32_t localIdx = id & ~kLocalBit;
      if (localIdx < slots.size() && slots[localIdx].meta != 0) {
        return slots[localIdx].value;
      }
    }
    return 0;
  }
  if (uint32_t value = cellValue(table.load(id)); value != 0) {
    return value;
  }
  if (table.index() < tableLocals_.size()) {
    if (const LocalSlot* slot = tableLocals_[table.index()].other.tryGet(id); slot != nullptr && slot->meta != 0) {
      return slot->value;
    }
  }
  return 0;
}

uint32_t Task::writeRecordImpl(RecordTable& table, RecordId id, uint32_t value, std::span<const Diagnostic> diagnostics,
                               std::span<const DiagnosticPayload> payloads) {
  TableLocal& tl = tableLocalFor(table.index());
  tl.isRecordTable = true;
  if (isLocal(id)) {
    // Results about a task-local record stay in the task, so its kind does not restrict them. Only this file can
    // reach the record, so the result's diagnostics and payloads are the file's own.
    uint32_t localIdx = id & ~kLocalBit;
    if (localIdx >= tl.visited.size()) {
      tl.visited.resize(static_cast<size_t>(localIdx) + 1);
    }
    tl.visited[localIdx] = LocalSlot{.value = value, .meta = 1};
    if (!diagnostics.empty()) {
      fileDiagnostics_.insert(fileDiagnostics_.end(), diagnostics.begin(), diagnostics.end());
    }
    if (!payloads.empty()) {
      filePayloads_.insert(filePayloads_.end(), payloads.begin(), payloads.end());
    }
    return value;
  }
  checkValue(table.kind(), value);
  LocalSlot& slot = tl.other.get(id, localArena_);
  TSPP_ASSERT(slot.meta != 2, "store: a key is written once per task");
  if (table.earlyPublish() == EarlyPublish::Allow && mayPublishEarly() && diagnostics.empty() && payloads.empty()) {
    uint64_t expected = 0;
    if (table.cells_.at(id).compare_exchange_strong(expected, packCell(value, 0), std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
      earlyPublishes_++;
      slot = LocalSlot{.value = value, .meta = 2};
      return value;
    }
    uint32_t winner = cellValue(expected);
    slot = LocalSlot{.value = winner, .meta = 2};
    return winner;
  }
  slot = LocalSlot{.value = value, .meta = 2};
  recordLog_.push_back(RecordLogEntry{.table = &table,
                                      .id = id,
                                      .value = value,
                                      .firstDiagnostic = static_cast<uint32_t>(entryDiagnostics_.size()),
                                      .diagnosticCount = static_cast<uint32_t>(diagnostics.size()),
                                      .firstPayload = static_cast<uint32_t>(entryPayloads_.size()),
                                      .payloadCount = static_cast<uint32_t>(payloads.size())});
  if (!diagnostics.empty()) {
    entryDiagnostics_.insert(entryDiagnostics_.end(), diagnostics.begin(), diagnostics.end());
  }
  if (!payloads.empty()) {
    entryPayloads_.insert(entryPayloads_.end(), payloads.begin(), payloads.end());
  }
  return value;
}

void Task::write(RecordTable& table, RecordId id, uint32_t value, std::span<const Diagnostic> diagnostics,
                 std::span<const DiagnosticPayload> payloads) {
  (void)writeRecordImpl(table, id, value, diagnostics, payloads);
}

uint32_t Task::writeEarly(RecordTable& table, RecordId id, uint32_t value) {
  return writeRecordImpl(table, id, value, {}, {});
}

}  // namespace tspp::store
