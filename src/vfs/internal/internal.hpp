#pragma once

// Port of tsc/internal/vfs/internal/internal.go: the file system operations shared by tsgo's file systems. Go's
// Common reads through an fs.FS rooted at each path's root (os.DirFS for osvfs); tspp has only the OS file system,
// so these call POSIX directly.

#include <optional>
#include <string>
#include <string_view>

#include "vfs/vfs.hpp"

namespace tspp::vfs::internal {

class Common {
 public:
  std::optional<FileInfo> stat(const tspath::RootedPath& path) const;
  bool fileExists(const tspath::RootedFilePath& path) const;
  bool directoryExists(const tspath::RootedDirectoryPath& path) const;
  Entries getAccessibleEntries(const tspath::RootedDirectoryPath& path) const;
  std::optional<std::string> readFile(const tspath::RootedFilePath& path) const;
};

// Decodes file bytes: UTF-16 with a byte order mark becomes UTF-8, and a UTF-8 byte order mark is dropped.
std::string decodeBytes(std::string bytes);

}  // namespace tspp::vfs::internal
