// Port of tsc/internal/vfs/cachedvfs/cachedvfs.go.

#include "vfs/cachedvfs/cachedvfs.hpp"

namespace tspp::vfs::cachedvfs {

void CachedFS::disableAndClearCache() {
  bool expected = true;
  if (enabled_.compare_exchange_strong(expected, false)) {
    clearCache();
  }
}

void CachedFS::clearCache() {
  directoryExistsCache_.clear();
  fileExistsCache_.clear();
  getAccessibleEntriesCache_.clear();
  realpathCache_.clear();
  statCache_.clear();
}

bool CachedFS::directoryExists(const tspath::RootedDirectoryPath& path) {
  if (enabled_.load()) {
    if (std::optional<bool> ret = directoryExistsCache_.load(path)) {
      return *ret;
    }
  }
  bool ret = fs_.directoryExists(path);
  if (enabled_.load()) {
    directoryExistsCache_.store(path, ret);
  }
  return ret;
}

bool CachedFS::fileExists(const tspath::RootedFilePath& path) {
  if (enabled_.load()) {
    if (std::optional<bool> ret = fileExistsCache_.load(path)) {
      return *ret;
    }
  }
  bool ret = fs_.fileExists(path);
  if (enabled_.load()) {
    fileExistsCache_.store(path, ret);
  }
  return ret;
}

EntriesPtr CachedFS::getAccessibleEntries(const tspath::RootedDirectoryPath& path) {
  if (enabled_.load()) {
    if (std::optional<EntriesPtr> ret = getAccessibleEntriesCache_.load(path)) {
      return *ret;
    }
  }
  EntriesPtr ret = fs_.getAccessibleEntries(path);
  if (enabled_.load()) {
    getAccessibleEntriesCache_.store(path, ret);
  }
  return ret;
}

tspath::RootedPath CachedFS::realpath(const tspath::RootedPath& path) {
  if (enabled_.load()) {
    if (std::optional<tspath::RootedPath> ret = realpathCache_.load(path)) {
      return *ret;
    }
  }
  tspath::RootedPath ret = fs_.realpath(path);
  if (enabled_.load()) {
    realpathCache_.store(path, ret);
  }
  return ret;
}

std::optional<FileInfo> CachedFS::stat(const tspath::RootedPath& path) {
  if (enabled_.load()) {
    if (std::optional<std::optional<FileInfo>> ret = statCache_.load(path)) {
      return *ret;
    }
  }
  std::optional<FileInfo> ret = fs_.stat(path);
  if (enabled_.load()) {
    statCache_.store(path, ret);
  }
  return ret;
}

}  // namespace tspp::vfs::cachedvfs
