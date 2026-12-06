// Port of tsc/internal/vfs/internal/internal.go.

#include "vfs/internal/internal.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <vector>

#include "core/assert.hpp"
#include "gostd/utf8.hpp"

namespace tspp::vfs::internal {

namespace {

// os.DirFS refuses names that fs.ValidPath rejects, and the kernel cannot take a name with a NUL byte; tsgo's
// lookups of such paths fail.
bool usable(std::string_view path) { return path.find('\0') == std::string_view::npos; }

std::optional<FileInfo> statPath(const std::string& path) {
  if (!usable(path)) {
    return std::nullopt;
  }
  struct stat st {};
  int result;
  do {
    result = ::stat(path.c_str(), &st);
  } while (result != 0 && errno == EINTR);
  if (result != 0) {
    return std::nullopt;
  }
  return FileInfo{.isDir = S_ISDIR(st.st_mode), .isRegular = S_ISREG(st.st_mode), .size = st.st_size};
}

// Go os.ReadDir: the directory's entries sorted by name, each with its type (not following symlinks).
struct DirEntry {
  std::string name;
  bool isDir;
  bool isRegular;
  bool isSymlink;
};

std::vector<DirEntry> readDir(const std::string& path) {
  std::vector<DirEntry> entries;
  if (!usable(path)) {
    return entries;
  }
  DIR* dir = ::opendir(path.c_str());
  if (dir == nullptr) {
    return entries;
  }
  while (struct dirent* entry = ::readdir(dir)) {
    std::string_view name = entry->d_name;
    if (name == "." || name == "..") {
      continue;
    }
    unsigned char type = entry->d_type;
    if (type == DT_UNKNOWN) {
      struct stat st {};
      std::string full = path;
      if (!full.ends_with('/')) {
        full.push_back('/');
      }
      full += name;
      if (::lstat(full.c_str(), &st) != 0) {
        continue;
      }
      type = S_ISDIR(st.st_mode) ? DT_DIR : S_ISREG(st.st_mode) ? DT_REG : S_ISLNK(st.st_mode) ? DT_LNK : DT_UNKNOWN;
    }
    entries.push_back({std::string(name), type == DT_DIR, type == DT_REG, type == DT_LNK});
  }
  ::closedir(dir);
  std::sort(entries.begin(), entries.end(), [](const DirEntry& a, const DirEntry& b) { return a.name < b.name; });
  return entries;
}

// Go utf16.Decode then string([]rune): unpaired surrogates become U+FFFD.
std::string decodeUtf16(std::string_view s, bool bigEndian) {
  std::string out;
  out.reserve(s.size());
  size_t n = s.size() / 2;
  auto unit = [&](size_t i) -> uint32_t {
    auto b0 = static_cast<unsigned char>(s[2 * i]);
    auto b1 = static_cast<unsigned char>(s[2 * i + 1]);
    return bigEndian ? (b0 << 8) | b1 : (b1 << 8) | b0;
  };
  for (size_t i = 0; i < n; ++i) {
    uint32_t r = unit(i);
    if (r < 0xD800 || r >= 0xE000) {
      gostd::utf8::appendRune(out, static_cast<Rune>(r));
    } else if (r < 0xDC00 && i + 1 < n && unit(i + 1) >= 0xDC00 && unit(i + 1) < 0xE000) {
      uint32_t r2 = unit(i + 1);
      gostd::utf8::appendRune(out, static_cast<Rune>((((r - 0xD800) << 10) | (r2 - 0xDC00)) + 0x10000));
      ++i;
    } else {
      gostd::utf8::appendRune(out, gostd::utf8::runeError);
    }
  }
  return out;
}

}  // namespace

std::optional<FileInfo> Common::stat(const tspath::RootedPath& path) const {
  TSPP_ASSERT(tspath::getEncodedRootLength(path.asString()) != 0, "vfs: path is not absolute");
  return statPath(path.asString());
}

bool Common::fileExists(const tspath::RootedFilePath& path) const {
  std::optional<FileInfo> info = stat(path.asPath());
  return info.has_value() && !info->isDir;
}

bool Common::directoryExists(const tspath::RootedDirectoryPath& path) const {
  std::optional<FileInfo> info = stat(path.asPath());
  return info.has_value() && info->isDir;
}

Entries Common::getAccessibleEntries(const tspath::RootedDirectoryPath& path) const {
  Entries result;
  result.symlinks.emplace();
  auto addToResult = [&](const std::string& name, bool isDir, bool isRegular, bool isLink) {
    if (isDir) {
      result.directories.push_back(name);
    } else if (isRegular) {
      result.files.push_back(name);
    } else {
      return false;
    }
    if (isLink) {
      result.symlinks->insert(name);
    }
    return true;
  };
  for (const DirEntry& entry : readDir(path.asString())) {
    if (addToResult(entry.name, entry.isDir, entry.isRegular, false)) {
      continue;
    }
    if (entry.isSymlink) {
      // Easy case; UNIX-like system will clearly mark symlinks.
      if (std::optional<FileInfo> info = stat(path.resolveFile(entry.name).asPath())) {
        addToResult(entry.name, info->isDir, info->isRegular, true);
      }
      continue;
    }
  }
  return result;
}

std::optional<std::string> Common::readFile(const tspath::RootedFilePath& path) const {
  const std::string& name = path.asString();
  if (!usable(name)) {
    return std::nullopt;
  }
  int fd;
  do {
    fd = ::open(name.c_str(), O_RDONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    return std::nullopt;
  }
  std::string bytes;
  struct stat st {};
  if (::fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
    ::close(fd);
    return std::nullopt;
  }
  if (st.st_size > 0) {
    bytes.reserve(static_cast<size_t>(st.st_size));
  }
  char buffer[1 << 16];
  for (;;) {
    ssize_t n = ::read(fd, buffer, sizeof buffer);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      ::close(fd);
      return std::nullopt;
    }
    if (n == 0) {
      break;
    }
    bytes.append(buffer, static_cast<size_t>(n));
  }
  ::close(fd);
  return decodeBytes(std::move(bytes));
}

std::string decodeBytes(std::string bytes) {
  if (bytes.size() >= 2) {
    auto b0 = static_cast<unsigned char>(bytes[0]);
    auto b1 = static_cast<unsigned char>(bytes[1]);
    if (b0 == 0xFF && b1 == 0xFE) {
      return decodeUtf16(std::string_view(bytes).substr(2), false);
    }
    if (b0 == 0xFE && b1 == 0xFF) {
      return decodeUtf16(std::string_view(bytes).substr(2), true);
    }
  }
  if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
      static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF) {
    bytes.erase(0, 3);
  }
  return bytes;
}

}  // namespace tspp::vfs::internal
