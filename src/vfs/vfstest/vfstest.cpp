// Port of tsc/internal/vfs/vfstest/vfstest.go, read through iovfs.From and internal.Common as Go reads it. Go builds
// an fstest.MapFS keyed by canonical paths without the leading '/', so the root directory is "." and a Windows path
// "c:/a" is the key "c:/a"; this keeps the same keys.

#include "vfs/vfstest/vfstest.hpp"

#include <algorithm>
#include <vector>

#include "core/assert.hpp"
#include "vfs/internal/internal.hpp"

namespace tspp::vfs::vfstest {

namespace {

struct File {
  bool isDir = false;
  bool isSymlink = false;
  std::string data;      // the contents, or a symlink's canonical target
  std::string realpath;  // the path as written (Go's sys.realpath)
};

// Go sorts with comparePathsByParts, which compares component by component while both paths have a '/' left and then
// compares what remains as whole strings. That is not a strict weak order (a/b.ts < a-b/c.ts < a.b.ts < a/b.ts), which
// Go's sort tolerates and C++'s sorts do not. The order only decides which spelling of a directory creates it first,
// and for paths that both continue into a directory the two comparators agree, so this compares the component
// sequences lexicographically instead.
int comparePathComponents(std::string_view a, std::string_view b) {
  for (;;) {
    size_t aSlash = a.find('/');
    size_t bSlash = b.find('/');
    if (int r = a.substr(0, aSlash).compare(b.substr(0, bSlash)); r != 0) {
      return r;
    }
    if (aSlash == std::string_view::npos || bSlash == std::string_view::npos) {
      return (aSlash == std::string_view::npos ? 0 : 1) - (bSlash == std::string_view::npos ? 0 : 1);
    }
    a.remove_prefix(aSlash + 1);
    b.remove_prefix(bSlash + 1);
  }
}

std::string dirName(std::string_view p) {
  size_t slash = p.rfind('/');
  return slash == std::string_view::npos ? std::string() : std::string(p.substr(0, slash));
}

std::string_view baseName(std::string_view p) {
  size_t slash = p.rfind('/');
  return slash == std::string_view::npos ? p : p.substr(slash + 1);
}

enum class LookupError { None, NotExist, BrokenSymlink };

class MapFS final : public FS {
 public:
  explicit MapFS(tspath::CaseSensitivity caseSensitivity) : caseSensitivity_(caseSensitivity) {}

  // Go convertMapFS, given keys without the leading '/'.
  void build(std::vector<std::pair<std::string, File>> input) {
    std::map<std::string, std::string> canonicalPaths;
    for (const auto& [path, file] : input) {
      std::string canonical = getCanonicalPath(path);
      auto [it, inserted] = canonicalPaths.try_emplace(canonical, path);
      TSPP_ASSERT(inserted, "vfstest: duplicate paths with the same canonical path");
    }
    // Sort the input by depth and path so we ensure parent dirs are created before their children.
    std::sort(input.begin(), input.end(),
              [](const auto& a, const auto& b) { return comparePathComponents(a.first, b.first) < 0; });
    for (auto& [path, file] : input) {
      // Create all missing intermediate directories so we can attach the realpath to each of them.
      if (std::string dir = dirName(path); !dir.empty()) {
        TSPP_ASSERT(mkdirAll(dir), "vfstest: failed to create intermediate directories");
      }
      setEntry(path, getCanonicalPath(path), std::move(file));
    }
  }

  tspath::CaseSensitivity caseSensitivity() override { return caseSensitivity_; }

  bool fileExists(const tspath::RootedFilePath& path) override {
    std::optional<FileInfo> info = stat(path.asPath());
    return info.has_value() && !info->isDir;
  }

  std::optional<std::string> readFile(const tspath::RootedFilePath& path) override {
    std::optional<std::string> key = keyFor(path.asString());
    if (!key.has_value()) {
      return std::nullopt;
    }
    const File* file = open(*key);
    if (file == nullptr || file->isDir) {
      return std::nullopt;
    }
    return internal::decodeBytes(file->data);
  }

  bool directoryExists(const tspath::RootedDirectoryPath& path) override {
    std::optional<FileInfo> info = stat(path.asPath());
    return info.has_value() && info->isDir;
  }

  // Go internal.Common GetAccessibleEntries over the map's ReadDir.
  EntriesPtr getAccessibleEntries(const tspath::RootedDirectoryPath& path) override {
    auto result = std::make_shared<Entries>();
    result->symlinks.emplace();
    auto addToResult = [&](const std::string& name, bool isDir, bool isRegular, bool isLink) {
      if (isDir) {
        result->directories.push_back(name);
      } else if (isRegular) {
        result->files.push_back(name);
      } else {
        return false;
      }
      if (isLink) {
        result->symlinks->insert(name);
      }
      return true;
    };
    for (const DirEntry& entry : readDir(path.asString())) {
      if (addToResult(entry.name, entry.isDir, !entry.isDir && !entry.isSymlink, false)) {
        continue;
      }
      if (entry.isSymlink) {
        if (std::optional<FileInfo> info = stat(path.resolveFile(entry.name).asPath())) {
          addToResult(entry.name, info->isDir, info->isRegular, true);
        }
      }
    }
    return result;
  }

  std::optional<FileInfo> stat(const tspath::RootedPath& path) override {
    std::optional<std::string> key = keyFor(path.asString());
    if (!key.has_value()) {
      return std::nullopt;
    }
    if (key->empty()) {
      return FileInfo{.isDir = true};  // the synthesized root directory "."
    }
    const File* file = open(*key);
    if (file == nullptr) {
      return std::nullopt;
    }
    return FileInfo{.isDir = file->isDir, .isRegular = !file->isDir, .size = static_cast<int64_t>(file->data.size())};
  }

  // Go ioFS.Realpath over MapFS.Realpath: the original spelling of the path symbolic links lead to.
  tspath::RootedPath realpath(const tspath::RootedPath& path) override {
    // Go passes the path without its leading '/' to MapFS.Realpath, so a drive root keeps its trailing separator
    // ("c:/") and is not found, and a root other than '/' or a drive is not found either.
    const std::string& text = path.asString();
    std::string_view name = text;
    if (name.starts_with('/')) {
      name.remove_prefix(1);
    }
    auto [file, canonical, error] = getFollowingSymlinks(getCanonicalPath(name));
    if (error != LookupError::None) {
      return path;
    }
    std::string result = text.starts_with('/') ? "/" + file->realpath : file->realpath;
    return tspath::rootedPathFromAbsolute(result);
  }

 private:
  struct DirEntry {
    std::string name;
    bool isDir;
    bool isSymlink;
  };

  std::string getCanonicalPath(std::string_view p) const { return caseSensitivity_.canonicalize(p); }

  // The map key of an absolute path, as Go's Common.RootAndPath and RootFor reach it: the path without its leading
  // '/' and trailing separator, "" for the root. Roots other than '/' and a drive letter have no key.
  static std::optional<std::string> keyFor(std::string_view path) {
    int32_t rootLength = tspath::getEncodedRootLength(path);
    if (rootLength < 0) {
      rootLength = ~rootLength;
    }
    TSPP_ASSERT(rootLength != 0, "vfs: path is not absolute");
    std::string_view root = path.substr(0, static_cast<size_t>(rootLength));
    std::string_view rest = tspath::removeTrailingDirectorySeparator(path.substr(static_cast<size_t>(rootLength)));
    if (root == "/") {
      return std::string(rest);
    }
    if (root.size() == 3 && root[1] == ':' && root[2] == '/') {
      std::string key(root.substr(0, 2));
      if (!rest.empty()) {
        key += "/";
        key += rest;
      }
      return key;
    }
    return std::nullopt;
  }

  // Go getFollowingSymlinks: the file a canonical path leads to, the canonical path it was found at, and why it was
  // not found.
  std::tuple<const File*, std::string, LookupError> getFollowingSymlinks(const std::string& p, int depth = 0) const {
    TSPP_ASSERT(depth < 1000, "vfstest: symbolic link cycle");
    if (auto it = m_.find(p); it != m_.end() && !it->second.isSymlink) {
      return {&it->second, p, LookupError::None};
    }
    if (auto it = symlinks_.find(p); it != symlinks_.end()) {
      return getFollowingSymlinks(it->second, depth + 1);
    }
    // This could be a path underneath a symlinked directory. Go ranges over its map in random order; when symbolic
    // links nest, the order here is fixed.
    for (const auto& [other, target] : symlinks_) {
      if (other.size() < p.size() && p.compare(0, other.size(), other) == 0 && p[other.size()] == '/') {
        return getFollowingSymlinks(target + p.substr(other.size()), depth + 1);
      }
    }
    return {nullptr, p, depth > 0 ? LookupError::BrokenSymlink : LookupError::NotExist};
  }

  void setEntry(const std::string& realpath, const std::string& canonical, File file) {
    TSPP_ASSERT(!realpath.empty() && !canonical.empty(), "empty path");
    file.realpath = realpath;
    if (file.isSymlink) {
      symlinks_[canonical] = getCanonicalPath(file.data);
    }
    m_[canonical] = std::move(file);
  }

  // Go mkdirAll; false where Go returns an error.
  bool mkdirAll(std::string p) {
    // Fast path; already exists.
    if (auto [other, otherPath, error] = getFollowingSymlinks(getCanonicalPath(p)); error == LookupError::None) {
      return other->isDir;
    }
    std::vector<std::string> toCreate;
    size_t offset = 0;
    for (;;) {
      // Go splitPath(p, offset).
      size_t slash = p.find('/', offset);
      std::string dir = slash == std::string::npos ? p : p.substr(0, slash);
      std::string rest = slash == std::string::npos ? std::string() : p.substr(slash + 1);
      std::string canonical = getCanonicalPath(dir);
      auto [other, otherPath, error] = getFollowingSymlinks(canonical);
      if (error == LookupError::BrokenSymlink) {
        return false;
      }
      if (error == LookupError::NotExist) {
        toCreate.push_back(dir);
      } else {
        if (!other->isDir) {
          return false;
        }
        if (canonical != otherPath) {
          // We have a symlinked parent, reset and start again.
          p = other->realpath + "/" + rest;
          toCreate.clear();
          offset = 0;
          continue;
        }
      }
      if (rest.empty()) {
        break;
      }
      offset = dir.size() + 1;
    }
    for (const std::string& dir : toCreate) {
      setEntry(dir, getCanonicalPath(dir), File{.isDir = true});
    }
    return true;
  }

  // Go MapFS.Open: the file or directory at key, following symbolic links.
  const File* open(const std::string& key) const {
    auto [file, canonical, error] = getFollowingSymlinks(getCanonicalPath(key));
    if (error != LookupError::None) {
      return nullptr;
    }
    return file;
  }

  // fs.ReadDir through MapFS.Open: the entries of the directory at path, sorted by canonical name, each named by its
  // real path's base name.
  std::vector<DirEntry> readDir(std::string_view path) const {
    std::vector<DirEntry> entries;
    std::optional<std::string> key = keyFor(path);
    if (!key.has_value()) {
      return entries;
    }
    std::string dir;
    if (!key->empty()) {
      auto [file, canonical, error] = getFollowingSymlinks(getCanonicalPath(*key));
      if (error != LookupError::None || !file->isDir) {
        return entries;
      }
      dir = canonical;
    }
    std::string prefix = dir.empty() ? std::string() : dir + "/";
    std::vector<std::pair<std::string, DirEntry>> children;
    for (auto it = m_.lower_bound(prefix); it != m_.end() && it->first.starts_with(prefix); ++it) {
      std::string_view rest = std::string_view(it->first).substr(prefix.size());
      if (rest.empty() || rest.find('/') != std::string_view::npos) {
        continue;
      }
      children.emplace_back(std::string(rest), DirEntry{std::string(baseName(it->second.realpath)), it->second.isDir,
                                                        it->second.isSymlink});
    }
    std::sort(children.begin(), children.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto& [name, entry] : children) {
      entries.push_back(std::move(entry));
    }
    return entries;
  }

  tspath::CaseSensitivity caseSensitivity_;
  std::map<std::string, File> m_;
  std::map<std::string, std::string> symlinks_;
};

}  // namespace

std::unique_ptr<FS> fromMap(const std::map<std::string, MapEntry>& files, tspath::CaseSensitivity caseSensitivity) {
  bool posix = false;
  bool windows = false;
  auto checkPath = [&](const std::string& p) {
    TSPP_ASSERT(tspath::isRootedDiskPath(p), "vfstest: non-rooted path");
    TSPP_ASSERT(tspath::removeTrailingDirectorySeparator(tspath::normalizePath(p)) == p,
                "vfstest: non-normalized path");
    if (p.starts_with('/')) {
      posix = true;
    } else {
      windows = true;
    }
  };
  std::vector<std::pair<std::string, File>> input;
  for (const auto& [path, entry] : files) {
    checkPath(path);
    File file;
    if (const Symlink* symlink = std::get_if<Symlink>(&entry)) {
      checkPath(symlink->target);
      file.isSymlink = true;
      file.data = symlink->target.starts_with('/') ? symlink->target.substr(1) : symlink->target;
    } else {
      file.data = std::get<std::string>(entry);
    }
    input.emplace_back(path.starts_with('/') ? path.substr(1) : path, std::move(file));
  }
  TSPP_ASSERT(!(posix && windows), "vfstest: mixed posix and windows paths");
  auto fs = std::make_unique<MapFS>(caseSensitivity);
  fs->build(std::move(input));
  return fs;
}

}  // namespace tspp::vfs::vfstest
