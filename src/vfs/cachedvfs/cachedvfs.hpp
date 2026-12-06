#pragma once

// Port of tsc/internal/vfs/cachedvfs/cachedvfs.go: a file system that caches existence checks, directory listings,
// real paths and stat results. Reads of the underlying file system happen outside the locks, so two threads may both
// miss and both store the same answer, as in Go.

#include <atomic>
#include <optional>

#include "collections/syncmap.hpp"
#include "vfs/vfs.hpp"

namespace tspp::vfs::cachedvfs {

class CachedFS final : public FS {
 public:
  explicit CachedFS(FS& fs) : fs_(fs) {}

  void disableAndClearCache();
  void enable() { enabled_.store(true); }
  void clearCache();

  tspath::CaseSensitivity caseSensitivity() override { return fs_.caseSensitivity(); }
  bool directoryExists(const tspath::RootedDirectoryPath& path) override;
  bool fileExists(const tspath::RootedFilePath& path) override;
  EntriesPtr getAccessibleEntries(const tspath::RootedDirectoryPath& path) override;
  std::optional<std::string> readFile(const tspath::RootedFilePath& path) override { return fs_.readFile(path); }
  tspath::RootedPath realpath(const tspath::RootedPath& path) override;
  std::optional<FileInfo> stat(const tspath::RootedPath& path) override;

 private:
  FS& fs_;
  std::atomic<bool> enabled_ = true;
  collections::SyncMap<tspath::RootedDirectoryPath, bool> directoryExistsCache_;
  collections::SyncMap<tspath::RootedFilePath, bool> fileExistsCache_;
  collections::SyncMap<tspath::RootedDirectoryPath, EntriesPtr> getAccessibleEntriesCache_;
  collections::SyncMap<tspath::RootedPath, tspath::RootedPath> realpathCache_;
  collections::SyncMap<tspath::RootedPath, std::optional<FileInfo>> statCache_;
};

}  // namespace tspp::vfs::cachedvfs
