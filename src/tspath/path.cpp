// Port of tsc/internal/tspath/path.go (the functions ported so far).

#include "tspath/path.hpp"

#include <algorithm>

#include "core/assert.hpp"
#include "gostd/strings.hpp"
#include "gostd/unicode.hpp"
#include "gostd/utf8.hpp"
#include "stringutil/compare.hpp"

namespace tspp::tspath {

namespace {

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

int32_t lastIndexOf(std::string_view s, char c) {
  size_t i = s.rfind(c);
  return i == std::string_view::npos ? -1 : static_cast<int32_t>(i);
}

std::string_view prefix(std::string_view s, int32_t n) { return s.substr(0, static_cast<size_t>(n)); }

}  // namespace

bool isUrl(std::string_view path) { return getEncodedRootLength(path) < 0; }

bool isRootedDiskPath(std::string_view path) { return getEncodedRootLength(path) > 0; }

bool isDynamicFileName(std::string_view fileName) { return fileName.starts_with("^/"); }

bool pathIsAbsolute(std::string_view path) { return getEncodedRootLength(path) != 0; }

bool hasTrailingDirectorySeparator(std::string_view path) {
  return !path.empty() && isAnyDirectorySeparator(path.back());
}

std::string combinePaths(std::string_view firstPath, std::initializer_list<std::string_view> paths) {
  std::string result = normalizeSlashes(firstPath);
  for (std::string_view trailingPath : paths) {
    if (trailingPath.empty()) {
      continue;
    }
    std::string normalized = normalizeSlashes(trailingPath);
    bool resultIsEmpty = result.empty();
    bool trailingPathIsRooted = !resultIsEmpty && getRootLength(normalized) != 0;
    if (resultIsEmpty || trailingPathIsRooted) {
      // `trailingPath` is absolute.
      result = std::move(normalized);
    } else {
      if (!hasTrailingDirectorySeparator(result)) {
        result.push_back(directorySeparator);
      }
      result += normalized;
    }
  }
  return result;
}

std::string combinePaths(std::string_view firstPath, std::string_view path) { return combinePaths(firstPath, {path}); }

std::vector<std::string> getPathComponents(std::string_view path) {
  std::string normalized = normalizeSlashes(path);
  return pathComponents(normalized, getRootLength(normalized));
}

std::vector<std::string> resolvePathComponents(std::string_view path, std::string_view currentDirectory) {
  std::string combined = combinePaths(currentDirectory, path);
  return pathComponents(combined, getRootLength(combined));
}

std::vector<std::string> pathComponents(std::string_view path, int32_t rootLength) {
  std::vector<std::string> result;
  result.emplace_back(prefix(path, rootLength));
  // Go strings.Split(rest, "/"), dropping a trailing empty element.
  std::string_view rest = path.substr(static_cast<size_t>(rootLength));
  std::vector<std::string_view> parts;
  for (;;) {
    size_t slash = rest.find('/');
    if (slash == std::string_view::npos) {
      parts.push_back(rest);
      break;
    }
    parts.push_back(rest.substr(0, slash));
    rest.remove_prefix(slash + 1);
  }
  if (!parts.empty() && parts.back().empty()) {
    parts.pop_back();
  }
  for (std::string_view part : parts) {
    result.emplace_back(part);
  }
  return result;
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
      if (stringutil::equateStringCaseInsensitive(scheme, "file") &&
          (authority.empty() || stringutil::equateStringCaseInsensitive(authority, "localhost")) &&
          (ln > authorityEnd + 2) && isVolumeCharacter(path[authorityEnd + 1])) {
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

std::string getDirectoryPath(std::string_view path) {
  std::string normalized = normalizeSlashes(path);
  return std::string(getDirectoryPathFromNormalized(normalized));
}

std::string_view getDirectoryPathFromNormalized(std::string_view path) {
  // If the path provided is itself a root, then return it.
  int32_t rootLength = getRootLength(path);
  if (rootLength == static_cast<int32_t>(path.size())) {
    return path;
  }
  // return the leading portion of the path up to the last (non-terminal) directory separator but not including any
  // trailing directory separator.
  path = removeTrailingDirectorySeparator(path);
  return prefix(path, std::max(rootLength, lastIndexOf(path, '/')));
}

std::string getPathFromPathComponents(std::span<const std::string> pathComponents) {
  if (pathComponents.empty()) {
    return "";
  }
  std::string root = pathComponents[0];
  if (!root.empty()) {
    root = ensureTrailingDirectorySeparator(root);
  }
  for (size_t i = 1; i < pathComponents.size(); ++i) {
    if (i > 1) {
      root.push_back('/');
    }
    root += pathComponents[i];
  }
  return root;
}

std::string normalizeSlashes(std::string_view path) {
  std::string result(path);
  std::replace(result.begin(), result.end(), '\\', '/');
  return result;
}

std::vector<std::string> reducePathComponents(std::span<const std::string> components) {
  if (components.empty()) {
    return {};
  }
  std::vector<std::string> reduced{components[0]};
  for (size_t i = 1; i < components.size(); ++i) {
    const std::string& component = components[i];
    if (component.empty()) {
      continue;
    }
    if (component == ".") {
      continue;
    }
    if (component == "..") {
      if (reduced.size() > 1) {
        if (reduced.back() != "..") {
          reduced.pop_back();
          continue;
        }
      } else if (!reduced[0].empty()) {
        continue;
      }
    }
    reduced.push_back(component);
  }
  return reduced;
}

std::string resolvePath(std::string_view path, std::initializer_list<std::string_view> paths) {
  std::string combinedPath;
  if (paths.size() > 0) {
    combinedPath = combinePaths(path, paths);
  } else {
    combinedPath = normalizeSlashes(path);
  }
  return normalizePath(combinedPath);
}

namespace {

std::vector<std::string> getNormalizedPathComponentsFromCombined(std::string_view path) {
  auto rootLength = static_cast<size_t>(getRootLength(path));
  // Always include the root component (empty string for relative paths).
  std::vector<std::string> components;
  components.reserve(8);
  components.emplace_back(path.substr(0, rootLength));
  for (size_t i = rootLength; i < path.size();) {
    // Skip directory separators (handles consecutive separators and trailing '/').
    while (i < path.size() && path[i] == '/') {
      ++i;
    }
    if (i >= path.size()) {
      break;
    }
    size_t start = i;
    while (i < path.size() && path[i] != '/') {
      ++i;
    }
    std::string_view component = path.substr(start, i - start);
    if (component.empty() || component == ".") {
      continue;
    }
    if (component == "..") {
      if (components.size() > 1) {
        if (components.back() != "..") {
          components.pop_back();
          continue;
        }
      } else if (!components[0].empty()) {
        // If this is an absolute path, we can't go above the root.
        continue;
      }
    }
    components.emplace_back(component);
  }
  return components;
}

}  // namespace

std::string resolvePathWithoutTrailingDirectorySeparator(std::string_view path,
                                                         std::initializer_list<std::string_view> parts) {
  auto resolved = resolvePath(path, parts);
  if (resolved.size() > static_cast<size_t>(getRootLength(resolved)))
    resolved.resize(removeTrailingDirectorySeparator(resolved).size());
  return resolved;
}
std::vector<std::string> getNormalizedPathComponents(std::string_view path, std::string_view currentDirectory) {
  std::string combined = combinePaths(currentDirectory, path);
  return getNormalizedPathComponentsFromCombined(combined);
}

std::string getNormalizedAbsolutePath(std::string_view fileName, const RootedDirectoryPath& currentDirectory) {
  int32_t rootLength = getRootLength(fileName);
  std::string combined;
  if (rootLength == 0 && !currentDirectory.empty()) {
    combined = combinePaths(currentDirectory.asString(), fileName);
  } else {
    // CombinePaths normalizes slashes, so not necessary in other branch
    combined = normalizeSlashes(fileName);
  }
  return getNormalizedAbsolutePathFromNormalizedSlashes(combined);
}

namespace {

std::string appendPathToDirectory(std::string_view directory, std::string_view path) {
  std::string result(directory);
  if (!hasTrailingDirectorySeparator(directory)) {
    result.push_back('/');
  }
  result += path;
  return result;
}

bool simpleNormalizePath(std::string_view path, std::string& result) {
  // Most paths don't require normalization
  if (!hasRelativePathSegment(path)) {
    result = path;
    return true;
  }
  // Some paths only require cleanup of `/./` or leading `./`
  std::string simplified(path);
  for (size_t at = simplified.find("/./"); at != std::string::npos; at = simplified.find("/./", at + 1)) {
    simplified.replace(at, 3, "/");
  }
  std::string_view trimmed = simplified;
  if (trimmed.starts_with("./")) {
    trimmed.remove_prefix(2);
  }
  if (trimmed != path && !hasRelativePathSegment(trimmed) && !(trimmed != simplified && trimmed.starts_with("/"))) {
    // If we trimmed a leading "./" and the path now starts with "/", we changed the meaning
    result = trimmed;
    return true;
  }
  return false;
}

}  // namespace

std::string getNormalizedAbsolutePathFromDirectory(std::string_view fileName,
                                                   const RootedDirectoryPath& currentDirectory) {
  int32_t rootLength = getRootLength(fileName);
  std::string combined;
  if (rootLength == 0 && !currentDirectory.empty()) {
    if (fileName.empty()) {
      combined = currentDirectory.asString();
    } else {
      combined = appendPathToDirectory(currentDirectory.asString(), normalizeSlashes(fileName));
    }
  } else {
    // CombinePaths normalizes slashes, so not necessary in other branch
    combined = normalizeSlashes(fileName);
  }
  return getNormalizedAbsolutePathFromNormalizedSlashes(combined);
}

std::string getNormalizedAbsolutePathFromNormalizedSlashes(std::string_view fileName) {
  auto rootLength = static_cast<size_t>(getRootLength(fileName));
  if (std::string simpleNormalized; simpleNormalizePath(fileName, simpleNormalized)) {
    size_t length = simpleNormalized.size();
    if (length > rootLength) {
      return std::string(removeTrailingDirectorySeparator(simpleNormalized));
    }
    if (length == rootLength && rootLength != 0) {
      return ensureTrailingDirectorySeparator(simpleNormalized);
    }
    return simpleNormalized;
  }

  size_t length = fileName.size();
  std::string_view root = fileName.substr(0, rootLength);
  // `normalized` is only initialized once `fileName` is determined to be non-normalized. `changed` is set at the same
  // time.
  bool changed = false;
  std::string normalized;
  size_t segmentStart = 0;
  size_t index = rootLength;
  size_t normalizedUpTo = index;
  bool seenNonDotDotSegment = rootLength != 0;
  auto lastSlashAtOrBefore = [](std::string_view s) -> int64_t {
    size_t i = s.rfind('/');
    return i == std::string_view::npos ? -1 : static_cast<int64_t>(i);
  };
  auto updateSeenNonDotDot = [&] {
    seenNonDotDotSegment = (normalized.size() != rootLength || rootLength != 0) && normalized != ".." &&
                           !std::string_view(normalized).ends_with("/..");
  };
  while (index < length) {
    // At beginning of segment
    segmentStart = index;
    char ch = fileName[index];
    while (ch == '/') {
      ++index;
      if (index < length) {
        ch = fileName[index];
      } else {
        break;
      }
    }
    if (index > segmentStart) {
      // Seen superfluous separator
      if (!changed) {
        normalized = fileName.substr(
            0, static_cast<size_t>(std::max(static_cast<int64_t>(rootLength), static_cast<int64_t>(segmentStart) - 1)));
        changed = true;
      }
      if (index == length) {
        break;
      }
      segmentStart = index;
    }
    // Past any superfluous separators
    size_t segmentEnd;
    if (size_t found = fileName.substr(index + 1).find('/'); found == std::string_view::npos) {
      segmentEnd = length;
    } else {
      segmentEnd = found + index + 1;
    }
    size_t segmentLength = segmentEnd - segmentStart;
    if (segmentLength == 1 && fileName[index] == '.') {
      // "." segment (skip)
      if (!changed) {
        normalized = fileName.substr(0, normalizedUpTo);
        changed = true;
      }
    } else if (segmentLength == 2 && fileName[index] == '.' && fileName[index + 1] == '.') {
      // ".." segment
      if (!seenNonDotDotSegment) {
        if (changed) {
          if (normalized.size() == rootLength) {
            normalized += "..";
          } else {
            normalized += "/..";
          }
        } else {
          normalizedUpTo = index + 2;
        }
      } else if (!changed) {
        if (normalizedUpTo >= 1) {
          int64_t lastSlash = lastSlashAtOrBefore(fileName.substr(0, normalizedUpTo - 1));
          normalized =
              fileName.substr(0, static_cast<size_t>(std::max<int64_t>(static_cast<int64_t>(rootLength), lastSlash)));
        } else {
          normalized = fileName.substr(0, normalizedUpTo);
        }
        changed = true;
        updateSeenNonDotDot();
      } else {
        int64_t lastSlash = lastSlashAtOrBefore(normalized);
        if (lastSlash != -1) {
          normalized.resize(static_cast<size_t>(std::max<int64_t>(static_cast<int64_t>(rootLength), lastSlash)));
        } else {
          normalized = root;
        }
        updateSeenNonDotDot();
      }
    } else if (changed) {
      if (normalized.size() != rootLength) {
        normalized += "/";
      }
      seenNonDotDotSegment = true;
      normalized += fileName.substr(segmentStart, segmentEnd - segmentStart);
    } else {
      seenNonDotDotSegment = true;
      normalizedUpTo = segmentEnd;
    }
    index = segmentEnd + 1;
  }
  if (changed) {
    return normalized;
  }
  if (length > rootLength) {
    return std::string(removeTrailingDirectorySeparators(fileName));
  }
  if (length == rootLength) {
    return ensureTrailingDirectorySeparator(fileName);
  }
  return std::string(fileName);
}

bool hasRelativePathSegment(std::string_view p) {
  size_t n = p.size();
  if (n == 0) {
    return false;
  }
  if (p == "." || p == "..") {
    return true;
  }
  // Leading "./" OR "../"
  if (p[0] == '.') {
    if (n >= 2 && p[1] == '/') {
      return true;
    }
    // Leading "../"
    if (n >= 3 && p[1] == '.' && p[2] == '/') {
      return true;
    }
  }
  // Trailing "/." OR "/.."
  if (p[n - 1] == '.') {
    if (n >= 2 && p[n - 2] == '/') {
      return true;
    }
    if (n >= 3 && p[n - 2] == '.' && p[n - 3] == '/') {
      return true;
    }
  }
  // Now look for any `//` or `/./` or `/../`
  bool prevSlash = false;
  int segLen = 0;    // length of current segment since last slash
  int dotCount = 0;  // consecutive dots at start of the current segment; -1 => not only dots
  for (char c : p) {
    if (c == '/') {
      // "//"
      if (prevSlash) {
        return true;
      }
      // "/./" or "/../"
      if ((segLen == 1 && dotCount == 1) || (segLen == 2 && dotCount == 2)) {
        return true;
      }
      prevSlash = true;
      segLen = 0;
      dotCount = 0;
      continue;
    }
    if (c == '.') {
      if (dotCount >= 0) {
        ++dotCount;
      }
    } else {
      dotCount = -1;
    }
    ++segLen;
    prevSlash = false;
  }
  // Trailing "/." or "/.."
  return (segLen == 1 && dotCount == 1) || (segLen == 2 && dotCount == 2);
}

std::string normalizePath(std::string_view path) {
  std::string slashes = normalizeSlashes(path);
  std::string normalized = getNormalizedAbsolutePathFromNormalizedSlashes(slashes);
  if (!normalized.empty() && hasTrailingDirectorySeparator(slashes)) {
    normalized = ensureTrailingDirectorySeparator(normalized);
  }
  return normalized;
}

namespace {

// Go trimRuneCount: the suffix of s after skipping up to runeCount runes.
std::string_view trimRuneCount(std::string_view s, size_t runeCount) {
  size_t i = 0;
  for (size_t n = 0; n < runeCount; ++n) {
    if (i >= s.size()) {
      break;
    }
    i += static_cast<size_t>(gostd::utf8::decodeRuneInString(s.substr(i)).size);
  }
  return s.substr(i);
}

size_t runeCountInString(std::string_view s) {
  size_t n = 0;
  while (!s.empty()) {
    s.remove_prefix(static_cast<size_t>(gostd::utf8::decodeRuneInString(s).size));
    ++n;
  }
  return n;
}

}  // namespace

std::string toFileNameLowerCase(std::string_view fileName) {
  constexpr Rune iWithDot = 0x0130;
  bool ascii = true;
  bool needsLower = false;
  for (char ch : fileName) {
    auto c = static_cast<unsigned char>(ch);
    if (c >= 0x80) {
      ascii = false;
      break;
    }
    if ('A' <= c && c <= 'Z') {
      needsLower = true;
    }
  }
  if (ascii) {
    std::string result(fileName);
    if (needsLower) {
      for (char& c : result) {
        if ('A' <= c && c <= 'Z') {
          c = static_cast<char>(c + ('a' - 'A'));
        }
      }
    }
    return result;
  }
  return gostd::strings::map(
      [](Rune r) {
        if (r == iWithDot) {
          return r;
        }
        return gostd::unicode::toLower(r);
      },
      fileName);
}

std::string_view removeTrailingDirectorySeparator(std::string_view path) {
  if (hasTrailingDirectorySeparator(path)) {
    return path.substr(0, path.size() - 1);
  }
  return path;
}

std::string_view removeTrailingDirectorySeparators(std::string_view path) {
  while (hasTrailingDirectorySeparator(path)) {
    path = removeTrailingDirectorySeparator(path);
  }
  return path;
}

std::string ensureTrailingDirectorySeparator(std::string_view path) {
  if (!hasTrailingDirectorySeparator(path)) {
    return std::string(path) + "/";
  }
  return std::string(path);
}

namespace {

std::vector<std::string> resolvePathComponentsRelativeTo(std::string_view from, std::string_view to,
                                                         const RootedDirectoryPath& currentDirectory,
                                                         const CaseSensitivity& caseSensitivity) {
  return getPathComponentsRelativeTo(reducePathComponents(resolvePathComponents(from, currentDirectory.asString())),
                                     reducePathComponents(resolvePathComponents(to, currentDirectory.asString())),
                                     caseSensitivity);
}

std::string getRelativePathToDirectoryOrUrl(std::vector<std::string> pathComponents, bool isAbsolutePathAnUrl) {
  const std::string& firstComponent = pathComponents[0];
  if (isAbsolutePathAnUrl && isRootedDiskPath(firstComponent)) {
    std::string_view prefix = firstComponent[0] == directorySeparator ? "file://" : "file:///";
    pathComponents[0] = std::string(prefix) + firstComponent;
  }
  return getPathFromPathComponents(pathComponents);
}

}  // namespace

std::vector<std::string> getPathComponentsRelativeTo(std::vector<std::string> fromComponents,
                                                     std::vector<std::string> toComponents,
                                                     const CaseSensitivity& caseSensitivity) {
  size_t start = 0;
  size_t maxCommonComponents = std::min(fromComponents.size(), toComponents.size());
  for (; start < maxCommonComponents; ++start) {
    const std::string& fromComponent = fromComponents[start];
    const std::string& toComponent = toComponents[start];
    if (start == 0) {
      if (!stringutil::equateStringCaseInsensitive(fromComponent, toComponent)) {
        break;
      }
    } else {
      if (!caseSensitivity.equal(fromComponent, toComponent)) {
        break;
      }
    }
  }
  if (start == 0) {
    return toComponents;
  }
  size_t numDotDotSlashes = fromComponents.size() - start;
  std::vector<std::string> result;
  result.reserve(1 + numDotDotSlashes + toComponents.size() - start);
  result.emplace_back();
  // Add all the relative components until we hit a common directory.
  for (size_t i = 0; i < numDotDotSlashes; ++i) {
    result.emplace_back("..");
  }
  // Now add all the remaining components of the "to" path.
  for (size_t i = start; i < toComponents.size(); ++i) {
    result.push_back(std::move(toComponents[i]));
  }
  return result;
}

std::string getRelativePathFromDirectory(std::string_view fromDirectory, std::string_view to,
                                         CaseSensitivity caseSensitivity) {
  TSPP_ASSERT((getRootLength(fromDirectory) > 0) == (getRootLength(to) > 0),
              "paths must either both be absolute or both be relative");
  std::vector<std::string> pathComponents =
      getPathComponentsRelativeTo(reducePathComponents(getPathComponents(fromDirectory)),
                                  reducePathComponents(getPathComponents(to)), caseSensitivity);
  return getPathFromPathComponents(pathComponents);
}

std::string getRelativePathFromFile(std::string_view from, std::string_view to, CaseSensitivity caseSensitivity) {
  return ensurePathIsNonModuleName(getRelativePathFromDirectory(getDirectoryPath(from), to, caseSensitivity));
}

std::string convertToRelativePath(std::string_view absoluteOrRelativePath, const RootedDirectoryPath& currentDirectory,
                                  const CaseSensitivity& caseSensitivity) {
  if (!isRootedDiskPath(absoluteOrRelativePath)) {
    return std::string(absoluteOrRelativePath);
  }
  return resolveRelativePathToDirectoryOrUrl(currentDirectory.asString(), absoluteOrRelativePath,
                                             false /*isAbsolutePathAnUrl*/, currentDirectory, caseSensitivity);
}

std::string resolveRelativePathToDirectoryOrUrl(std::string_view directoryPathOrUrl,
                                                std::string_view relativeOrAbsolutePath, bool isAbsolutePathAnUrl,
                                                const RootedDirectoryPath& currentDirectory,
                                                const CaseSensitivity& caseSensitivity) {
  return getRelativePathToDirectoryOrUrl(
      resolvePathComponentsRelativeTo(directoryPathOrUrl, relativeOrAbsolutePath, currentDirectory, caseSensitivity),
      isAbsolutePathAnUrl);
}

std::string getBaseFileName(std::string_view path) {
  std::string normalized = normalizeSlashes(path);
  return std::string(getBaseFileNameFromNormalized(normalized));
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
  return path.substr(static_cast<size_t>(std::max(getRootLength(path), lastIndexOf(path, directorySeparator) + 1)));
}

namespace {

std::string tryGetExtensionFromPathWithComparer(std::string_view path, std::string_view extension,
                                                const CaseSensitivity& caseSensitivity) {
  std::string ext(extension);
  if (!ext.starts_with(".")) {
    ext = "." + ext;
  }
  if (path.size() >= ext.size() && path[path.size() - ext.size()] == '.') {
    std::string_view pathExtension = path.substr(path.size() - ext.size());
    if (caseSensitivity.equal(pathExtension, ext)) {
      return std::string(pathExtension);
    }
  }
  return "";
}

}  // namespace

std::string getAnyExtensionFromPath(std::string_view path, std::span<const std::string_view> extensions,
                                    const CaseSensitivity& caseSensitivity) {
  // Retrieves any string from the final "." onwards from a base file name. Unlike extensionFromPath, which throws an
  // exception on unrecognized extensions.
  if (!extensions.empty()) {
    std::string_view trimmed = removeTrailingDirectorySeparator(path);
    for (std::string_view extension : extensions) {
      std::string result = tryGetExtensionFromPathWithComparer(trimmed, extension, caseSensitivity);
      if (!result.empty()) {
        return result;
      }
    }
    return "";
  }
  std::string normalized = normalizeSlashes(path);
  return std::string(getAnyExtensionFromNormalizedPath(normalized));
}

std::string_view getAnyExtensionFromNormalizedPath(std::string_view path) {
  std::string_view baseFileName = getBaseFileNameFromNormalized(path);
  size_t extensionIndex = baseFileName.rfind('.');
  if (extensionIndex != std::string_view::npos) {
    return baseFileName.substr(extensionIndex);
  }
  return "";
}

std::string getLongestExtensionFromPath(std::string_view path, std::span<const std::string> extensions,
                                        CaseSensitivity caseSensitivity) {
  path = removeTrailingDirectorySeparator(path);
  std::string longest;
  for (const std::string& extension : extensions) {
    if (extension.size() > longest.size()) {
      if (std::string matched = tryGetExtensionFromPathWithComparer(path, extension, caseSensitivity);
          !matched.empty()) {
        longest = std::move(matched);
      }
    }
  }
  return longest;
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

std::string ensurePathIsNonModuleName(std::string_view path) {
  if (!pathIsAbsolute(path) && !pathIsRelative(path)) {
    return "./" + std::string(path);
  }
  return std::string(path);
}

bool isExternalModuleNameRelative(std::string_view moduleName) {
  // TypeScript 1.0 spec (April 2014): 11.2.1
  // An external module name is "relative" if the first term is "." or "..".
  // Update: We also consider a path like `C:\foo.ts` "relative" because we do not search for it in `node_modules` or
  // treat it as an ambient module.
  return pathIsRelative(moduleName) || isRootedDiskPath(moduleName);
}

std::string CaseSensitivity::canonicalize(std::string_view text) const {
  if (isCaseSensitive()) {
    return std::string(text);
  }
  return toFileNameLowerCase(text);
}

bool CaseSensitivity::trimPrefix(std::string_view text, std::string_view prefix, std::string_view& rest) const {
  if (isCaseSensitive()) {
    if (!text.starts_with(prefix)) {
      return false;
    }
    rest = text.substr(prefix.size());
    return true;
  }
  std::string canonicalPrefix = canonicalize(prefix);
  if (!canonicalize(text).starts_with(canonicalPrefix)) {
    return false;
  }
  rest = trimRuneCount(text, runeCountInString(canonicalPrefix));
  return true;
}

int CaseSensitivity::compare(std::string_view a, std::string_view b) const {
  return isCaseSensitive() ? stringutil::compareStringsCaseSensitive(a, b)
                           : stringutil::compareStringsCaseInsensitive(a, b);
}

bool CaseSensitivity::equal(std::string_view a, std::string_view b) const {
  return isCaseSensitive() ? stringutil::equateStringCaseSensitive(a, b)
                           : stringutil::equateStringCaseInsensitive(a, b);
}

int comparePaths(std::string_view aPath, std::string_view bPath, CaseSensitivity caseSensitivity) {
  std::string a = combinePaths("", aPath);
  std::string b = combinePaths("", bPath);
  if (a == b) {
    return 0;
  }
  if (a.empty()) {
    return -1;
  }
  if (b.empty()) {
    return 1;
  }

  // NOTE: Performance optimization - shortcut if the root segments differ as there would be no
  //       need to perform path reduction.
  std::string_view aRoot = std::string_view(a).substr(0, static_cast<size_t>(getRootLength(a)));
  std::string_view bRoot = std::string_view(b).substr(0, static_cast<size_t>(getRootLength(b)));
  if (int result = stringutil::compareStringsCaseInsensitive(aRoot, bRoot); result != 0) {
    return result;
  }

  // NOTE: Performance optimization - shortcut if there are no relative path segments in
  //       the non-root portion of the path
  std::string_view aRest = std::string_view(a).substr(aRoot.size());
  std::string_view bRest = std::string_view(b).substr(bRoot.size());
  if (!hasRelativePathSegment(aRest) && !hasRelativePathSegment(bRest)) {
    return caseSensitivity.compare(aRest, bRest);
  }

  // The path contains a relative path segment. Normalize the paths and perform a slower component
  // by component comparison.
  std::vector<std::string> aComponents = reducePathComponents(getPathComponents(a));
  std::vector<std::string> bComponents = reducePathComponents(getPathComponents(b));
  size_t sharedLength = std::min(aComponents.size(), bComponents.size());
  for (size_t i = 1; i < sharedLength; i++) {
    if (int result = caseSensitivity.compare(aComponents[i], bComponents[i]); result != 0) {
      return result;
    }
  }
  return aComponents.size() < bComponents.size() ? -1 : aComponents.size() > bComponents.size() ? 1 : 0;
}

bool fileExtensionIs(std::string_view path, std::string_view extension) {
  return path.size() > extension.size() && path.ends_with(extension);
}

bool hasExtension(std::string_view fileName) { return getBaseFileName(fileName).find('.') != std::string::npos; }

}  // namespace tspp::tspath
