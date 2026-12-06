#pragma once

// Port of tsc/internal/vfs/vfs.go: a file system over rooted, normalized paths. The write operations (WriteFile,
// AppendFile, Remove, Chtimes) arrive with emit.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "tspath/path.hpp"

namespace tspp::vfs {

struct Entries {
  std::vector<std::string> files;
  std::vector<std::string> directories;
  // The names of entries in files or directories that were symbolic links on disk. nullopt means symlink
  // information is not available.
  std::optional<std::unordered_set<std::string>> symlinks;
};
using EntriesPtr = std::shared_ptr<const Entries>;

// The parts of Go's fs.FileInfo that tspp reads.
struct FileInfo {
  bool isDir = false;
  bool isRegular = false;
  int64_t size = 0;
};

class FS {
 public:
  virtual ~FS() = default;

  // Whether path comparison is case-sensitive.
  virtual tspath::CaseSensitivity caseSensitivity() = 0;

  virtual bool fileExists(const tspath::RootedFilePath& path) = 0;

  // The file's contents, or nothing if it cannot be read (Go's ok == false).
  virtual std::optional<std::string> readFile(const tspath::RootedFilePath& path) = 0;

  virtual bool directoryExists(const tspath::RootedDirectoryPath& path) = 0;

  // The files and directories in path, following symlinks. Never null.
  virtual EntriesPtr getAccessibleEntries(const tspath::RootedDirectoryPath& path) = 0;

  virtual std::optional<FileInfo> stat(const tspath::RootedPath& path) = 0;

  // The real path of path, following symlinks and correcting filename casing.
  virtual tspath::RootedPath realpath(const tspath::RootedPath& path) = 0;
};

}  // namespace tspp::vfs
