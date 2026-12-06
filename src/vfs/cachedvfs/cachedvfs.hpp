#pragma once

// Port of tsc/internal/vfs/cachedvfs/cachedvfs.go: a file system that caches existence checks, directory listings,
// real paths and stat results. Go's SyncMaps become mutex-sharded maps; reads of the underlying file system happen
// outside the locks, so two threads may both miss and both store the same answer, as in Go.

#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "vfs/vfs.hpp"

namespace tspp::vfs::cachedvfs {

template <class K, class V>
class ShardedMap {
 public:
  std::optional<V> load(const K& key) {
    Shard& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);
    auto it = shard.map.find(key);
    if (it == shard.map.end()) {
      return std::nullopt;
    }
    return it->second;
  }
  void store(const K& key, V value) {
    Shard& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);
    shard.map.insert_or_assign(key, std::move(value));
  }
  void clear() {
    for (Shard& shard : shards_) {
      std::lock_guard lock(shard.mutex);
      shard.map.clear();
    }
  }

 private:
  struct Shard {
    std::mutex mutex;
    std::unordered_map<K, V> map;
  };
  Shard& shardFor(const K& key) { return shards_[std::hash<K>{}(key) % shards_.size()]; }
  std::array<Shard, 64> shards_;
};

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
  ShardedMap<tspath::RootedDirectoryPath, bool> directoryExistsCache_;
  ShardedMap<tspath::RootedFilePath, bool> fileExistsCache_;
  ShardedMap<tspath::RootedDirectoryPath, EntriesPtr> getAccessibleEntriesCache_;
  ShardedMap<tspath::RootedPath, tspath::RootedPath> realpathCache_;
  ShardedMap<tspath::RootedPath, std::optional<FileInfo>> statCache_;
};

}  // namespace tspp::vfs::cachedvfs
