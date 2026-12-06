#pragma once

// Port of tsc/internal/vfs/vfstest (with the iovfs and internal.Common layers it is read through): an in-memory file
// system built from a map of paths, with symbolic links and optional case-insensitivity. The test harness compiles
// conformance tests on it. Writing is not ported; nothing that reads it writes yet.

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>

#include "vfs/vfs.hpp"

namespace tspp::vfs::vfstest {

// Go vfstest.Symlink: a map value that makes its path a symbolic link to target.
struct Symlink {
  std::string target;
};

using MapEntry = std::variant<std::string, Symlink>;

// Go FromMap: paths must be normalized absolute paths without trailing separators, all POSIX-style or all
// Windows-style.
std::unique_ptr<FS> fromMap(const std::map<std::string, MapEntry>& files, tspath::CaseSensitivity caseSensitivity);

}  // namespace tspp::vfs::vfstest
