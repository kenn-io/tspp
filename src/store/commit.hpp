#pragma once

// What a commit publishes and the hooks around it. Task::commit (commit.cpp) is the protocol; the design doc's
// "Commits" section explains its steps.

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <tuple>

#include "store/ids.hpp"

namespace tspp::store {

class SharedTable;
class Task;

// A diagnostic, owned either by the entry whose evaluation reported it or by the file whose walk reported it.
struct Diagnostic {
  FileId file;
  uint32_t statement;
  uint32_t code;
  uint64_t payload;

  friend bool operator==(const Diagnostic&, const Diagnostic&) = default;
  friend auto operator<=>(const Diagnostic& a, const Diagnostic& b) {
    return std::tie(a.file, a.statement, a.code, a.payload) <=> std::tie(b.file, b.statement, b.code, b.payload);
  }
};

// Opaque owned diagnostic payload (such as ast::DiagnosticPtr in src/checker), keeping src/store decoupled from AST
// types while still participating in commit winner/loser and discard ownership.
using DiagnosticPayload = std::shared_ptr<const void>;

class RecordTable;

// A logged entry with its value, as the validator sees it: a node- or symbol-keyed entry (table, file, key) or a
// record-keyed one (recordTable, record).
struct PreparedEntry {
  const SharedTable* table = nullptr;
  FileId file = 0;
  Key key = 0;
  uint32_t value = 0;
  const RecordTable* recordTable = nullptr;
  RecordId record = 0;
};

// Decides under the commit mutex whether a commit is valid. A null validator accepts every commit.
using Validator = std::function<bool(std::span<const PreparedEntry>)>;

enum class CommitResult { Committed, Rejected };

// Test-only pause points in Task::commit.
struct CommitHooks {
  // After preparing, before taking the commit mutex.
  std::function<void(const Task&)> afterPrepare;
  // Under the mutex, after the winners are decided and before anything is stored.
  std::function<void(const Task&)> afterDecide;
  // Under the mutex, after each record-keyed entry is stored.
  std::function<void(const Task&)> afterRecordStore;
  // Under the mutex, after every entry is stored and before the commit's number is announced.
  std::function<void(const Task&)> beforeAnnounce;
};

}  // namespace tspp::store
