#pragma once

// The state every task of one program shares: the files in program order, the commit counter, and the tables'
// registry.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include "core/assert.hpp"
#include "store/commit.hpp"
#include "store/ids.hpp"
#include "store/records.hpp"

namespace tspp::store {

// The keys of one file: its nodes and symbols count up from firstKey.
struct FileLayout {
  Key firstKey;
  Key keyCount;
};

class Program {
 public:
  explicit Program(std::vector<FileLayout> filesInProgramOrder) : files_(std::move(filesInProgramOrder)) {}
  Program(const Program&) = delete;
  Program& operator=(const Program&) = delete;

  size_t fileCount() const { return files_.size(); }
  const FileLayout& layout(FileId file) const {
    TSPP_ASSERT(file < files_.size(), "store: file out of range");
    return files_[file];
  }
  // File ids are indexes in program order, so a file's rank is its id. M4 maps checker files to ranks here.
  uint32_t rankOf(FileId file) const {
    TSPP_ASSERT(file < files_.size(), "store: file out of range");
    return file;
  }
  // The number of the last commit whose entries are all stored. Acquire: a reader that sees the number also sees
  // the entries stamped with it.
  CommitNumber lastStored() const { return lastStored_.load(std::memory_order_acquire); }

  // The number of leading files in program order whose results are final.
  uint32_t finalPrefix() const { return finalPrefix_.load(std::memory_order_acquire); }
  void markFinal(FileId file) {
    std::lock_guard lock(finalMutex_);
    TSPP_ASSERT(file < files_.size(), "store: file out of range");
    final_.resize(files_.size(), false);
    final_[file] = true;
    uint32_t prefix = finalPrefix_.load(std::memory_order_relaxed);
    while (prefix < final_.size() && final_[prefix]) {
      prefix++;
    }
    finalPrefix_.store(prefix, std::memory_order_release);
  }
  // Total time tasks waited for the commit mutex.
  uint64_t lockWaitNanos() const { return lockWaitNanos_.load(std::memory_order_relaxed); }

  RecordStore& records() { return records_; }
  const RecordStore& records() const { return records_; }

  // Gives each table an index, which keys its entries in a task's task-local part.
  uint32_t registerTable() { return tables_++; }
  uint32_t tableCount() const { return tables_; }

  // Every published diagnostic, in program order.
  std::vector<Diagnostic> diagnostics() const {
    std::lock_guard lock(commitMutex_);
    std::vector<Diagnostic> sorted = diagnostics_;
    std::ranges::sort(sorted);
    return sorted;
  }

  // Every published opaque diagnostic payload from winning entries and committed files.
  std::vector<DiagnosticPayload> diagnosticPayloads() const {
    std::lock_guard lock(commitMutex_);
    return diagnosticPayloads_;
  }

  // Number of published diagnostic payloads so far.
  size_t diagnosticPayloadCount() const {
    std::lock_guard lock(commitMutex_);
    return diagnosticPayloads_.size();
  }

  // Published opaque diagnostic payloads in [from, diagnosticPayloadCount()).
  std::vector<DiagnosticPayload> diagnosticPayloadsSince(size_t from) const {
    std::lock_guard lock(commitMutex_);
    if (from >= diagnosticPayloads_.size()) {
      return {};
    }
    return std::vector<DiagnosticPayload>(diagnosticPayloads_.begin() + static_cast<ptrdiff_t>(from),
                                          diagnosticPayloads_.end());
  }

#ifdef TSPP_STORE_TESTING
  void setHooksForTest(CommitHooks hooks) { hooks_ = std::move(hooks); }
  void advanceForTest(CommitNumber number) { lastStored_.store(number, std::memory_order_release); }
#endif

 private:
  friend class Task;

  std::vector<FileLayout> files_;
  // Serializes commits. Guards lastCommit_, diagnostics_, and diagnosticPayloads_.
  mutable std::mutex commitMutex_;
  CommitNumber lastCommit_ = 0;
  std::vector<Diagnostic> diagnostics_;
  std::vector<DiagnosticPayload> diagnosticPayloads_;
  CommitHooks hooks_;
  RecordStore records_;
  std::mutex finalMutex_;
  std::vector<bool> final_;
  std::atomic<uint32_t> finalPrefix_{0};
  std::atomic<uint64_t> lockWaitNanos_{0};
  std::atomic<CommitNumber> lastStored_{0};
  uint32_t tables_ = 0;
};

}  // namespace tspp::store
