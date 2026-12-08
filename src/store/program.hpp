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

  RecordStore& records() { return records_; }
  const RecordStore& records() const { return records_; }

  // Gives each table an index, which keys its entries in a task's task-local part.
  uint32_t registerTable() { return tables_++; }

  // Every published diagnostic, in program order.
  std::vector<Diagnostic> diagnostics() const {
    std::lock_guard lock(commitMutex_);
    std::vector<Diagnostic> sorted = diagnostics_;
    std::ranges::sort(sorted);
    return sorted;
  }

#ifdef TSPP_STORE_TESTING
  void setHooksForTest(CommitHooks hooks) { hooks_ = std::move(hooks); }
  void advanceForTest(CommitNumber number) { lastStored_.store(number, std::memory_order_release); }
#endif

 private:
  friend class Task;

  std::vector<FileLayout> files_;
  // Serializes commits. Guards lastCommit_ and diagnostics_.
  mutable std::mutex commitMutex_;
  CommitNumber lastCommit_ = 0;
  std::vector<Diagnostic> diagnostics_;
  CommitHooks hooks_;
  RecordStore records_;
  std::atomic<CommitNumber> lastStored_{0};
  uint32_t tables_ = 0;
};

}  // namespace tspp::store
