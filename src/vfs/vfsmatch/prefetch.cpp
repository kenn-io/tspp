#include "vfs/vfsmatch/prefetch.hpp"

#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/workgroup.hpp"
#include "vfs/vfsmatch/vfsmatch.hpp"

namespace tspp::vfs::vfsmatch {

namespace {

struct PrefetchItem {
  tspath::RootedDirectoryPath path;
  // Empty when it must be resolved with the host.
  tspath::RootedDirectoryPath realPath;
  int depth;
};

struct DirectoryPrefetcher {
  FS& host;
  core::FunctionRef<bool(std::string_view, std::string_view)> matchesDirectoryParts;
  tspath::CaseSensitivity caseSensitivity;
  core::WorkGroup wg{false /*singleThreaded*/};

  std::mutex mu;
  std::unordered_set<tspath::RootedDirectoryPath> scheduled;
  PrefetchedDirectories results;

  void queue(PrefetchItem item) {
    wg.queue([this, item = std::move(item)] { run(item); });
  }

  void run(const PrefetchItem& item) {
    std::vector<PrefetchItem> children;
    PrefetchedDirectory dir = fetch(item, children);
    {
      std::lock_guard lock(mu);
      results.emplace(item.path, std::move(dir));
      std::erase_if(children, [&](const PrefetchItem& child) { return !scheduled.insert(child.path).second; });
    }
    for (PrefetchItem& child : children) {
      queue(std::move(child));
    }
  }

  PrefetchedDirectory fetch(const PrefetchItem& item, std::vector<PrefetchItem>& children) {
    tspath::RootedDirectoryPath realPath = item.realPath;
    if (realPath.empty()) {
      realPath = tspath::rootedDirectoryPathFromPath(host.realpath(item.path.asPath()));
    }
    EntriesPtr entries = host.getAccessibleEntries(item.path);

    int depth = item.depth;
    if (depth != unlimitedDepth) {
      depth--;
      if (depth == 0) {
        return {realPath, entries};
      }
    }

    std::string absPrefix = tspath::ensureTrailingDirectorySeparator(item.path.asString());
    for (const std::string& name : entries->directories) {
      if (!matchesDirectoryParts(absPrefix, name)) {
        continue;
      }
      tspath::RootedDirectoryPath childPath = item.path.resolveDirectory(name);
      tspath::RootedDirectoryPath childRealPath = realPath.resolveDirectory(name);
      if (entries->symlinks.has_value()) {
        if (entries->symlinks->contains(name)) {
          continue;
        }
      } else {
        // The host does not report symlinks; resolve the child to find out.
        tspath::RootedDirectoryPath resolved = tspath::rootedDirectoryPathFromPath(host.realpath(childPath.asPath()));
        if (caseSensitivity.pathKey(resolved.asPath()) != caseSensitivity.pathKey(childRealPath.asPath())) {
          continue;
        }
        childRealPath = std::move(resolved);
      }
      children.push_back({std::move(childPath), std::move(childRealPath), depth});
    }
    return {std::move(realPath), std::move(entries)};
  }
};

}  // namespace

PrefetchedDirectories prefetchDirectories(
    FS& host, core::FunctionRef<bool(std::string_view, std::string_view)> matchesDirectoryParts,
    tspath::CaseSensitivity caseSensitivity, std::span<const tspath::RootedDirectoryPath> basePaths, int depth) {
  DirectoryPrefetcher p{
      .host = host, .matchesDirectoryParts = matchesDirectoryParts, .caseSensitivity = caseSensitivity};
  std::vector<PrefetchItem> items;
  for (const tspath::RootedDirectoryPath& basePath : basePaths) {
    if (p.scheduled.insert(basePath).second) {
      items.push_back({basePath, {}, depth});
    }
  }
  for (PrefetchItem& item : items) {
    p.queue(std::move(item));
  }
  p.wg.runAndWait();
  return std::move(p.results);
}

}  // namespace tspp::vfs::vfsmatch
