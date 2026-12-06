// Port of tsc/internal/execute/tsc/extendedconfigcache.go.

#include "driver/extendedconfigcache.hpp"

namespace tspp::driver {

std::shared_ptr<tsoptions::ExtendedConfigCacheEntry> ExtendedConfigCache::getExtendedConfig(
    const tspath::RootedFilePath& fileName, const tspath::PathKey& path,
    std::span<const tspath::PathKey> resolutionStack, vfs::FS& fs) {
  // Go loadOrStoreNewLockedEntry: the entry is locked while it is parsed, so a second caller waits for the first.
  std::shared_ptr<Entry> entry;
  {
    std::lock_guard lock(mu_);
    auto [it, inserted] = m_.try_emplace(path);
    if (inserted) {
      it->second = std::make_shared<Entry>();
    }
    entry = it->second;
  }
  std::lock_guard lock(entry->mu);
  if (entry->entry == nullptr) {
    entry->entry = tsoptions::parseExtendedConfig(fileName, path, resolutionStack, fs, this);
  }
  return entry->entry;
}

}  // namespace tspp::driver
