// Port of tsc/internal/vfs/osvfs/os.go, with nativepath's Linux realpath and network path test.

#include "vfs/osvfs/os.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include <cerrno>
#include <string>

#include "core/assert.hpp"
#include "gostd/strings.hpp"
#include "gostd/unicode.hpp"
#include "vfs/internal/internal.hpp"

namespace tspp::vfs::osvfs {

namespace {

// nativepath.Realpath on Linux: open with O_PATH, which follows every symlink, and read the canonical path the
// kernel computed back from /proc/self/fd. Falls back to realpath(3) without procfs.
bool nativeRealpath(const std::string& path, std::string& result) {
  if (path.find('\0') != std::string::npos) {
    return false;
  }
#ifdef __linux__
  static const bool hasProcSelfFD = [] {
    struct stat st{};
    return ::stat("/proc/self/fd/", &st) == 0;
  }();
  if (hasProcSelfFD) {
    int fd;
    do {
      fd = ::open(path.c_str(), O_CLOEXEC | O_PATH);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
      return false;
    }
    std::string procPath = "/proc/self/fd/" + std::to_string(fd);
    std::string buffer(256, '\0');
    bool ok = false;
    for (;;) {
      ssize_t n = ::readlink(procPath.c_str(), buffer.data(), buffer.size());
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (static_cast<size_t>(n) < buffer.size()) {
        buffer.resize(static_cast<size_t>(n));
        result = std::move(buffer);
        ok = true;
        break;
      }
      buffer.assign(buffer.size() * 2, '\0');
    }
    ::close(fd);
    return ok;
  }
#endif
  char* resolved = ::realpath(path.c_str(), nullptr);
  if (resolved == nullptr) {
    return false;
  }
  result = resolved;
  ::free(resolved);  // NOLINT(cppcoreguidelines-no-malloc)
  return true;
}

// Go filepath.Clean, which filepath.Abs applies to an already absolute path.
std::string cleanPath(std::string_view path) {
  std::string normalized = tspath::getNormalizedAbsolutePathFromNormalizedSlashes(path);
  if (normalized.size() > 1 && normalized.ends_with('/')) {
    normalized.pop_back();
  }
  return normalized;
}

// Converts all lowercase chars to uppercase, and vice-versa.
std::string swapCase(std::string_view str) {
  return gostd::strings::map(
      [](Rune r) {
        Rune upper = gostd::unicode::toUpper(r);
        if (upper == r) {
          return gostd::unicode::toLower(r);
        }
        return upper;
      },
      str);
}

// Determined once at startup: as a proxy for case-insensitivity, whether the current executable exists under a
// different case.
tspath::CaseSensitivity fileSystemCaseSensitivity() {
  static const tspath::CaseSensitivity value = [] {
    std::string exe(4096, '\0');
#ifdef __APPLE__
    uint32_t size = static_cast<uint32_t>(exe.size());
    if (_NSGetExecutablePath(exe.data(), &size) != 0) {
      exe.resize(size);
      TSPP_ASSERT(_NSGetExecutablePath(exe.data(), &size) == 0, "vfs: failed to get executable path");
    }
    exe.resize(std::char_traits<char>::length(exe.c_str()));
#else
    ssize_t n = ::readlink("/proc/self/exe", exe.data(), exe.size());
    TSPP_ASSERT(n > 0, "vfs: failed to get executable path");
    exe.resize(static_cast<size_t>(n));
#endif
    std::string swapped = swapCase(exe);
    struct stat st{};
    if (::stat(swapped.c_str(), &st) != 0) {
      TSPP_ASSERT(errno == ENOENT || errno == ENOTDIR, "vfs: failed to stat the swapped-case executable path");
      return tspath::caseSensitive;
    }
    return tspath::caseInsensitive;
  }();
  return value;
}

class OsFS final : public FS {
 public:
  tspath::CaseSensitivity caseSensitivity() override { return fileSystemCaseSensitivity(); }

  std::optional<std::string> readFile(const tspath::RootedFilePath& path) override {
    if (isNetworkPath(path.asString())) {
      return std::nullopt;
    }
    return common_.readFile(path);
  }

  bool directoryExists(const tspath::RootedDirectoryPath& path) override {
    if (isNetworkPath(path.asString())) {
      return false;
    }
    return common_.directoryExists(path);
  }

  bool fileExists(const tspath::RootedFilePath& path) override {
    if (isNetworkPath(path.asString())) {
      return false;
    }
    return common_.fileExists(path);
  }

  EntriesPtr getAccessibleEntries(const tspath::RootedDirectoryPath& path) override {
    if (isNetworkPath(path.asString())) {
      return std::make_shared<const Entries>();
    }
    return std::make_shared<const Entries>(common_.getAccessibleEntries(path));
  }

  std::optional<FileInfo> stat(const tspath::RootedPath& path) override {
    if (isNetworkPath(path.asString())) {
      return std::nullopt;
    }
    return common_.stat(path);
  }

  tspath::RootedPath realpath(const tspath::RootedPath& path) override {
    const tspath::RootedPath& orig = path;
    if (isNetworkPath(orig.asString())) {
      return orig;
    }
    std::string nativePath;
    if (!nativeRealpath(path.asString(), nativePath)) {
      return orig;
    }
    nativePath = cleanPath(nativePath);
    // A local path may resolve to a network location, e.g. through a mapped network drive. Keep the original path so
    // later accesses stay on it.
    if (isNetworkPath(nativePath)) {
      return orig;
    }
    return tspath::rootedPathFromAbsolute(nativePath);
  }

 private:
  internal::Common common_;
};

}  // namespace

// nativepath.IsNetworkPath: UNC, Win32 device and NT object paths, which tsgo never accesses on any platform.
bool isNetworkPath(std::string_view path) {
  if (path.size() < 2 || !tspath::isAnyDirectorySeparator(path[0])) {
    return false;
  }
  if (tspath::isAnyDirectorySeparator(path[1])) {
    return true;
  }
  return path.size() >= 3 && path[1] == '?' && path[2] == '?' &&
         (path.size() == 3 || tspath::isAnyDirectorySeparator(path[3]));
}

FS& fs() {
  static OsFS osVFS;
  return osVFS;
}

}  // namespace tspp::vfs::osvfs
