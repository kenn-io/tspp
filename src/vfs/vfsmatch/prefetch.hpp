#pragma once

// Port of tsc/internal/vfs/vfsmatch/prefetch.go, without its handling of panics: a tspp host that fails ends the
// process.

#include <span>
#include <string_view>
#include <unordered_map>

#include "core/function_ref.hpp"
#include "vfs/vfs.hpp"

namespace tspp::vfs::vfsmatch {

struct PrefetchedDirectory {
  tspath::RootedDirectoryPath realPath;
  EntriesPtr entries;
};
using PrefetchedDirectories = std::unordered_map<tspath::RootedDirectoryPath, PrefetchedDirectory>;

// Reads the directories that GlobVisitor::visit is expected to walk, several at a time, so that the ordered walk
// afterwards does not wait on one read after another. The walk remains the source of truth and reads anything missing
// from the result itself. matchesDirectoryParts is the directory matcher's.
//
// Each directory is queued at most once. Base paths are all marked as queued before any is read, so a walk from an
// ancestor base path stops at a descendant base path rather than reading its subtree again.
//
// Symlinked directories are not followed. Every prefetched directory is then reached through its only non-aliased
// spelling below a base path, so the prefetch cannot cycle and its result does not depend on scheduling. The walk
// reads symlinked subtrees itself, exactly as it would without a prefetch.
PrefetchedDirectories prefetchDirectories(
    FS& host, core::FunctionRef<bool(std::string_view prefix, std::string_view suffix)> matchesDirectoryParts,
    tspath::CaseSensitivity caseSensitivity, std::span<const tspath::RootedDirectoryPath> basePaths, int depth);

}  // namespace tspp::vfs::vfsmatch
