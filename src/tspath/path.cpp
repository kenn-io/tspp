// Port of tsc/internal/tspath/path.go (the functions ported so far).

#include "tspath/path.hpp"

#include <algorithm>

#include "gostd/strings.hpp"

namespace tspp::tspath {

namespace {

inline constexpr std::string_view urlSchemeSeparator = "://";

bool isAnyDirectorySeparator(char ch) { return ch == '/' || ch == '\\'; }

int32_t getFileUrlVolumeSeparatorEnd(std::string_view url, int32_t start) {
  if (static_cast<int32_t>(url.size()) <= start) {
    return -1;
  }
  char ch0 = url[start];
  if (ch0 == ':') {
    return start + 1;
  }
  if (ch0 == '%' && static_cast<int32_t>(url.size()) > start + 2 && url[start + 1] == '3') {
    char ch2 = url[start + 2];
    if (ch2 == 'a' || ch2 == 'A') {
      return start + 3;
    }
  }
  return -1;
}

// Go strings.IndexByte and strings.Index, as int32_t offsets with -1 for not found.
int32_t indexOf(std::string_view s, char c) {
  size_t i = s.find(c);
  return i == std::string_view::npos ? -1 : static_cast<int32_t>(i);
}

int32_t indexOf(std::string_view s, std::string_view sub) {
  size_t i = s.find(sub);
  return i == std::string_view::npos ? -1 : static_cast<int32_t>(i);
}

}  // namespace

bool isRootedDiskPath(std::string_view path) { return getEncodedRootLength(path) > 0; }

bool hasTrailingDirectorySeparator(std::string_view path) {
  return !path.empty() && isAnyDirectorySeparator(path.back());
}

bool isVolumeCharacter(char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); }

int32_t getEncodedRootLength(std::string_view path) {
  auto ln = static_cast<int32_t>(path.size());
  if (ln == 0) {
    return 0;
  }
  char ch0 = path[0];

  // POSIX or UNC
  if (ch0 == '/' || ch0 == '\\') {
    if (ln == 1 || path[1] != ch0) {
      return 1;  // POSIX: "/" (or non-normalized "\")
    }
    int32_t offset = 2;
    int32_t p1 = indexOf(path.substr(offset), ch0);
    if (p1 < 0) {
      return ln;  // UNC: "//server" or "\\server"
    }
    return p1 + offset + 1;  // UNC: "//server/" or "\\server\"
  }

  // DOS
  if (isVolumeCharacter(ch0) && ln > 1 && path[1] == ':') {
    if (ln == 2) {
      return 2;  // DOS: "c:" (but not "c:d")
    }
    char ch2 = path[2];
    if (ch2 == '/' || ch2 == '\\') {
      return 3;  // DOS: "c:/" or "c:\"
    }
  }

  // Untitled paths (e.g., "^/untitled/ts-nul-authority/Untitled-1")
  if (ch0 == '^' && ln > 1 && path[1] == '/') {
    if (path.starts_with(dynamicURIFileNamePrefix)) {
      auto prefixLen = static_cast<int32_t>(dynamicURIFileNamePrefix.size());
      int32_t schemeEnd = indexOf(path.substr(prefixLen), '/');
      if (schemeEnd != -1) {
        int32_t authorityStart = prefixLen + schemeEnd + 1;
        if (int32_t authorityEnd = indexOf(path.substr(authorityStart), '/'); authorityEnd != -1) {
          return authorityStart + authorityEnd + 1;
        }
        return ~ln;
      }
    }
    return 2;  // Untitled: "^/"
  }

  // URL
  int32_t schemeEnd = indexOf(path, urlSchemeSeparator);
  if (schemeEnd != -1) {
    int32_t authorityStart = schemeEnd + static_cast<int32_t>(urlSchemeSeparator.size());
    int32_t authorityLength = indexOf(path.substr(authorityStart), "/");
    if (authorityLength != -1) {  // URL: "file:///", "file://server/", "file://server/path"
      int32_t authorityEnd = authorityStart + authorityLength;
      // For local "file" URLs, include the leading DOS volume (if present). Per
      // https://www.ietf.org/rfc/rfc1738.txt, a host of "" or "localhost" is a special case interpreted as "the
      // machine from which the URL is being interpreted".
      std::string_view scheme = path.substr(0, schemeEnd);
      std::string_view authority = path.substr(authorityStart, authorityEnd - authorityStart);
      if (gostd::strings::equalFold(scheme, "file") &&
          (authority.empty() || gostd::strings::equalFold(authority, "localhost")) && (ln > authorityEnd + 2) &&
          isVolumeCharacter(path[authorityEnd + 1])) {
        int32_t volumeSeparatorEnd = getFileUrlVolumeSeparatorEnd(path, authorityEnd + 2);
        if (volumeSeparatorEnd != -1) {
          if (volumeSeparatorEnd == ln) {
            // URL: "file:///c:", "file://localhost/c:", "file:///c$3a", "file://localhost/c%3a" but not
            // "file:///c:d" or "file:///c%3ad"
            return ~volumeSeparatorEnd;
          }
          if (path[volumeSeparatorEnd] == '/') {
            // URL: "file:///c:/", "file://localhost/c:/", "file:///c%3a/", "file://localhost/c%3a/"
            return ~(volumeSeparatorEnd + 1);
          }
        }
      }
      return ~(authorityEnd + 1);  // URL: "file://server/", "http://server/"
    }
    return ~ln;  // URL: "file://server", "http://server"
  }

  // relative
  return 0;
}

int32_t getRootLength(std::string_view path) {
  int32_t rootLength = getEncodedRootLength(path);
  if (rootLength < 0) {
    return ~rootLength;
  }
  return rootLength;
}

std::string normalizeSlashes(std::string_view path) {
  std::string result(path);
  std::replace(result.begin(), result.end(), '\\', '/');
  return result;
}

std::string_view removeTrailingDirectorySeparator(std::string_view path) {
  if (hasTrailingDirectorySeparator(path)) {
    return path.substr(0, path.size() - 1);
  }
  return path;
}

std::string_view getBaseFileNameFromNormalized(std::string_view path) {
  // if the path provided is itself the root, then it has no file name.
  int32_t rootLength = getRootLength(path);
  if (rootLength == static_cast<int32_t>(path.size())) {
    return "";
  }
  // return the trailing portion of the path starting after the last (non-terminal) directory separator but not
  // including any trailing directory separator.
  path = removeTrailingDirectorySeparator(path);
  size_t lastSeparator = path.rfind(directorySeparator);
  int32_t lastIndex = lastSeparator == std::string_view::npos ? -1 : static_cast<int32_t>(lastSeparator);
  return path.substr(static_cast<size_t>(std::max(getRootLength(path), lastIndex + 1)));
}

bool pathIsRelative(std::string_view path) {
  // True if path is ".", "..", or starts with "./", "../", ".\\", or "..\\".
  if (path == "." || path == "..") {
    return true;
  }
  if (path.size() >= 2 && path[0] == '.' && (path[1] == '/' || path[1] == '\\')) {
    return true;
  }
  if (path.size() >= 3 && path[0] == '.' && path[1] == '.' && (path[2] == '/' || path[2] == '\\')) {
    return true;
  }
  return false;
}

bool isExternalModuleNameRelative(std::string_view moduleName) {
  // TypeScript 1.0 spec (April 2014): 11.2.1
  // An external module name is "relative" if the first term is "." or "..".
  // Update: We also consider a path like `C:\foo.ts` "relative" because we do not search for it in `node_modules` or
  // treat it as an ambient module.
  return pathIsRelative(moduleName) || isRootedDiskPath(moduleName);
}

}  // namespace tspp::tspath
