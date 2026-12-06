#pragma once

// Port of tsc/internal/execute/tsc/extendedconfigcache.go: parses each extended config once per run, even when
// several threads ask for it at the same time.

#include <memory>
#include <mutex>
#include <unordered_map>

#include "tsoptions/tsoptions.hpp"

namespace tspp::driver {

class ExtendedConfigCache final : public tsoptions::ExtendedConfigCache {
 public:
  std::shared_ptr<tsoptions::ExtendedConfigCacheEntry> getExtendedConfig(
      const tspath::RootedFilePath& fileName, const tspath::PathKey& path,
      std::span<const tspath::PathKey> resolutionStack, vfs::FS& fs) override;

 private:
  struct Entry {
    std::mutex mu;
    std::shared_ptr<tsoptions::ExtendedConfigCacheEntry> entry;
  };

  std::mutex mu_;
  std::unordered_map<tspath::PathKey, std::shared_ptr<Entry>> m_;
};

}  // namespace tspp::driver
