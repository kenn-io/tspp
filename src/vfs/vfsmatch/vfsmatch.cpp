// Port of tsc/internal/vfs/vfsmatch/vfsmatch.go.

#include "vfs/vfsmatch/vfsmatch.hpp"

#include <algorithm>
#include <unordered_set>

#include "core/assert.hpp"
#include "gostd/strings.hpp"
#include "gostd/utf8.hpp"
#include "vfs/vfsmatch/prefetch.hpp"

namespace tspp::vfs::vfsmatch {

namespace {

std::string getIncludeBasePath(std::string_view absolute) {
  size_t wildcardOffset = absolute.find_first_of("*?");
  if (wildcardOffset == std::string_view::npos) {
    // No "*" or "?" in the path
    if (!tspath::hasExtension(absolute)) {
      return std::string(absolute);
    }
    return std::string(tspath::removeTrailingDirectorySeparator(tspath::getDirectoryPath(absolute)));
  }
  size_t lastSeparator = absolute.substr(0, wildcardOffset).rfind(tspath::directorySeparator);
  int64_t lastIndex = lastSeparator == std::string_view::npos ? -1 : static_cast<int64_t>(lastSeparator);
  return std::string(
      absolute.substr(0, static_cast<size_t>(std::max<int64_t>(lastIndex, tspath::getRootLength(absolute)))));
}

// getBasePaths computes the unique non-wildcard base paths amongst the provided include patterns.
std::vector<tspath::RootedDirectoryPath> getBasePaths(const tspath::RootedDirectoryPath& path,
                                                      std::span<const std::string> includes,
                                                      tspath::CaseSensitivity caseSensitivity) {
  // Storage for our results in the form of literal paths (e.g. the paths as written by the user).
  std::vector<tspath::RootedDirectoryPath> basePaths{path};
  if (!includes.empty()) {
    // Storage for literal base paths amongst the include patterns.
    std::vector<tspath::RootedDirectoryPath> includeBasePaths;
    for (const std::string& include : includes) {
      // We also need to check the relative paths by converting them to absolute and normalizing in case they escape
      // the base path (e.g "..\somedirectory")
      std::string absolute;
      if (tspath::isRootedDiskPath(include)) {
        absolute = tspath::normalizePath(include);
      } else {
        absolute = tspath::normalizePath(tspath::combinePaths(path.asString(), include));
      }
      // Append the literal and canonical candidate base paths.
      includeBasePaths.push_back(tspath::toRootedDirectoryPath(getIncludeBasePath(absolute), path));
    }
    // Sort the offsets array using either the literal or canonical path representations.
    std::stable_sort(includeBasePaths.begin(), includeBasePaths.end(),
                     [&](const tspath::RootedDirectoryPath& a, const tspath::RootedDirectoryPath& b) {
                       return caseSensitivity.comparePaths(a.asPath(), b.asPath()) < 0;
                     });
    // Iterate over each include base path and include unique base paths that are not a subpath of an existing base
    // path
    for (const tspath::RootedDirectoryPath& includeBasePath : includeBasePaths) {
      bool unique = std::all_of(basePaths.begin(), basePaths.end(), [&](const tspath::RootedDirectoryPath& basepath) {
        return !caseSensitivity.containsPath(basepath, includeBasePath.asPath());
      });
      if (unique) {
        basePaths.push_back(includeBasePath);
      }
    }
  }
  return basePaths;
}

enum class ComponentKind : uint8_t {
  Literal,         // exact match (e.g., "src")
  Wildcard,        // contains * or ? (e.g., "*.ts")
  DoubleAsterisk,  // ** matches zero or more directories
};

enum class SegmentKind : uint8_t {
  Literal,   // exact text
  Star,      // * matches any chars except /
  Question,  // ? matches single char except /
};

// A piece of a wildcard component. Example: "*.ts" becomes [segStar, segLiteral(".ts")]
struct Segment {
  SegmentKind kind;
  std::string literal;  // only for segLiteral
};

// A single path segment in a glob pattern. Examples: "src" (literal), "*" (wildcard), "*.ts" (wildcard), "**"
// (recursive)
struct Component {
  ComponentKind kind;
  std::string literal;            // for kindLiteral: the exact string to match
  std::vector<Segment> segments;  // for kindWildcard: parsed wildcard pattern
  // Include patterns with wildcards skip common package folders (node_modules, etc.)
  bool skipPackageFolders = false;
};

// parseSegments breaks "*.ts" into [segStar, segLiteral(".ts")]
std::vector<Segment> parseSegments(std::string_view s) {
  std::vector<Segment> result;
  size_t start = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '*' || s[i] == '?') {
      if (i > start) {
        result.push_back({SegmentKind::Literal, std::string(s.substr(start, i - start))});
      }
      result.push_back({s[i] == '*' ? SegmentKind::Star : SegmentKind::Question, {}});
      start = i + 1;
    }
  }
  if (start < s.size()) {
    result.push_back({SegmentKind::Literal, std::string(s.substr(start))});
  }
  return result;
}

// parseComponent converts a path segment string into a component.
Component parseComponent(std::string_view s, bool isInclude) {
  if (s == "**") {
    return Component{ComponentKind::DoubleAsterisk, {}, {}, false};
  }
  if (s.find_first_of("*?") == std::string_view::npos) {
    return Component{ComponentKind::Literal, std::string(s), {}, false};
  }
  return Component{ComponentKind::Wildcard, {}, parseSegments(s), isInclude};
}

// isHiddenPath checks if a path component is hidden (starts with dot).
bool isHiddenPath(std::string_view name) { return !name.empty() && name[0] == '.'; }

// isPackageFolder checks if name is a common package folder (node_modules, etc.)
bool isPackageFolder(std::string_view name) {
  switch (name.size()) {
    case std::string_view("node_modules").size():
      return gostd::strings::equalFold(name, "node_modules");
    case std::string_view("jspm_packages").size():
      return gostd::strings::equalFold(name, "jspm_packages");
    case std::string_view("bower_components").size():
      return gostd::strings::equalFold(name, "bower_components");
    default:
      return false;
  }
}

struct PathPart {
  std::string_view part;
  size_t nextOffset;
  bool ok;
};

// nextPathPart extracts the next path component from path starting at offset.
PathPart nextPathPartSingle(std::string_view s, size_t offset) {
  if (offset >= s.size()) {
    return {"", offset, false};
  }
  if (offset == 0 && !s.empty() && s[0] == '/') {
    return {"", 1, true};
  }
  while (offset < s.size() && s[offset] == '/') {
    ++offset;
  }
  if (offset >= s.size()) {
    return {"", offset, false};
  }
  std::string_view rest = s.substr(offset);
  if (size_t idx = rest.find('/'); idx != std::string_view::npos) {
    return {rest.substr(0, idx), offset + idx, true};
  }
  return {rest, s.size(), true};
}

PathPart nextPathPartParts(std::string_view prefix, std::string_view suffix, size_t offset) {
  // Fast paths: keep the hot single-string scan tight.
  if (suffix.empty()) {
    return nextPathPartSingle(prefix, offset);
  }
  if (prefix.empty()) {
    return nextPathPartSingle(suffix, offset);
  }
  // For matchFilesNoRegex call sites, prefix is a directory path ending in '/', and suffix is a single entry name (no
  // '/'). That makes this significantly simpler than a general-purpose "virtual concatenation" scanner.
  size_t totalLen = prefix.size() + suffix.size();
  if (offset >= totalLen) {
    return {"", offset, false};
  }
  // Handle leading slash (root of absolute path)
  if (offset == 0 && prefix[0] == '/') {
    return {"", 1, true};
  }
  // Scan within prefix.
  if (offset < prefix.size()) {
    while (offset < prefix.size() && prefix[offset] == '/') {
      ++offset;
    }
    if (offset < prefix.size()) {
      std::string_view rest = prefix.substr(offset);
      size_t idx = rest.find('/');
      // idx is guaranteed >= 0 for the call sites we care about because prefix ends in '/'.
      return {rest.substr(0, idx), offset + idx, true};
    }
    // Fall through into suffix region.
  }
  // Scan suffix: it's a single component.
  size_t sOff = offset - prefix.size();
  if (sOff >= suffix.size()) {
    return {"", offset, false};
  }
  return {suffix.substr(sOff), totalLen, true};
}

}  // namespace

// globPattern is a compiled glob pattern for matching file paths without regex.
class GlobPattern {
 public:
  std::vector<Component> components;  // path segments to match (e.g., ["src", "**", "*.ts"])
  bool isExclude = false;             // exclude patterns have different matching rules
  tspath::CaseSensitivity caseSensitivity;
  bool excludeMinJs = false;  // for "files" patterns, exclude .min.js by default
  bool matchAllNames = false;

  // matches returns true if path matches this pattern.
  bool matches(std::string_view path) const { return matchPathParts(path, "", 0, 0, false); }

  // matchesParts returns true if prefix+suffix matches this pattern.
  bool matchesParts(std::string_view prefix, std::string_view suffix) const {
    return matchPathParts(prefix, suffix, 0, 0, false);
  }

  // matchesPrefixParts returns true if files under prefix+suffix could match.
  bool matchesPrefixParts(std::string_view prefix, std::string_view suffix) const {
    return matchPathParts(prefix, suffix, 0, 0, true);
  }

 private:
  // matchPathParts is like matchPath, but operates on a virtual path formed by prefix+suffix. Offsets are in the
  // combined string.
  bool matchPathParts(std::string_view prefix, std::string_view suffix, size_t pathOffset, size_t compIdx,
                      bool prefixOnly) const {
    for (;;) {
      auto [pathPart, nextOffset, ok] = nextPathPartParts(prefix, suffix, pathOffset);
      if (!ok) {
        if (prefixOnly) {
          return true;
        }
        return patternSatisfied(compIdx);
      }
      if (compIdx >= components.size()) {
        return isExclude && !prefixOnly;
      }
      const Component& comp = components[compIdx];
      switch (comp.kind) {
        case ComponentKind::DoubleAsterisk:
          if (matchPathParts(prefix, suffix, pathOffset, compIdx + 1, prefixOnly)) {
            return true;
          }
          if (!isExclude && !matchAllNames && (isHiddenPath(pathPart) || isPackageFolder(pathPart))) {
            return false;
          }
          pathOffset = nextOffset;
          continue;
        case ComponentKind::Literal:
          TSPP_ASSERT(!(comp.skipPackageFolders && isPackageFolder(pathPart)),
                      "unreachable: literal components never have skipPackageFolders");
          if (!stringsEqual(comp.literal, pathPart)) {
            return false;
          }
          break;
        case ComponentKind::Wildcard:
          if (comp.skipPackageFolders && isPackageFolder(pathPart)) {
            return false;
          }
          if (!matchWildcard(comp.segments, pathPart)) {
            return false;
          }
          break;
      }
      pathOffset = nextOffset;
      ++compIdx;
    }
  }

  // patternSatisfied checks if remaining pattern components can match empty input.
  bool patternSatisfied(size_t compIdx) const {
    // A pattern is satisfied when remaining components can match empty input. For both include and exclude patterns,
    // only trailing "**" components may match nothing.
    for (size_t i = compIdx; i < components.size(); ++i) {
      if (components[i].kind != ComponentKind::DoubleAsterisk) {
        return false;
      }
    }
    return true;
  }

  // matchWildcard matches a path component against wildcard segments.
  bool matchWildcard(const std::vector<Segment>& segs, std::string_view s) const {
    // Include patterns: wildcards at start cannot match hidden files
    if (!isExclude && !matchAllNames && !segs.empty() && isHiddenPath(s) &&
        (segs[0].kind == SegmentKind::Star || segs[0].kind == SegmentKind::Question)) {
      return false;
    }
    // Fast path: single * followed by literal suffix (e.g., "*.ts")
    if (segs.size() == 2 && segs[0].kind == SegmentKind::Star && segs[1].kind == SegmentKind::Literal) {
      const std::string& suffix = segs[1].literal;
      if (s.size() < suffix.size() || !stringsEqual(suffix, s.substr(s.size() - suffix.size()))) {
        return false;
      }
      return shouldIncludeMinJs(s, segs);
    }
    return matchSegments(segs, s) && shouldIncludeMinJs(s, segs);
  }

  // matchSegments matches segments against string s using an iterative algorithm. This avoids exponential
  // backtracking by tracking only the last star position. The algorithm is O(n*m) where n is the string length and m
  // is pattern length.
  bool matchSegments(const std::vector<Segment>& segs, std::string_view s) const {
    size_t segIdx = 0;
    size_t sIdx = 0;
    int64_t starSegIdx = -1;
    size_t starSIdx = 0;
    while (sIdx < s.size()) {
      if (segIdx < segs.size()) {
        const Segment& seg = segs[segIdx];
        bool advanced = false;
        switch (seg.kind) {
          case SegmentKind::Literal: {
            size_t end = sIdx + seg.literal.size();
            if (end <= s.size() && stringsEqual(seg.literal, s.substr(sIdx, seg.literal.size()))) {
              sIdx = end;
              ++segIdx;
              advanced = true;
            }
            break;
          }
          case SegmentKind::Question:
            if (s[sIdx] != '/') {
              sIdx += static_cast<size_t>(gostd::utf8::decodeRuneInString(s.substr(sIdx)).size);
              ++segIdx;
              advanced = true;
            }
            break;
          case SegmentKind::Star:
            // Record star position for backtracking, then try matching zero chars.
            starSegIdx = static_cast<int64_t>(segIdx);
            starSIdx = sIdx;
            ++segIdx;
            advanced = true;
            break;
        }
        if (advanced) {
          continue;
        }
      }
      // Current segment didn't match. Backtrack to last star if possible.
      if (starSegIdx >= 0 && starSIdx < s.size() && s[starSIdx] != '/') {
        // Star consumes one more character (rune), retry from segment after star.
        starSIdx += static_cast<size_t>(gostd::utf8::decodeRuneInString(s.substr(starSIdx)).size);
        sIdx = starSIdx;
        segIdx = static_cast<size_t>(starSegIdx) + 1;
        continue;
      }
      return false;
    }
    // Consume any trailing stars.
    while (segIdx < segs.size() && segs[segIdx].kind == SegmentKind::Star) {
      ++segIdx;
    }
    return segIdx >= segs.size();
  }

  bool shouldIncludeMinJs(std::string_view filename, const std::vector<Segment>& segs) const {
    if (!excludeMinJs) {
      return true;
    }
    // Preserve legacy behavior:
    // - When matching is case-sensitive, only the exact ".min.js" suffix is excluded by default.
    // - When matching is case-insensitive, any casing variant is excluded by default.
    if (!hasMinJsSuffix(filename)) {
      return true;
    }
    // Allow when the user's pattern explicitly references the .min. suffix.
    return patternMentionsMinSuffix(segs);
  }

  bool hasMinJsSuffix(std::string_view filename) const {
    if (caseSensitivity.isCaseSensitive()) {
      return filename.ends_with(".min.js");
    }
    constexpr std::string_view minJs = ".min.js";
    if (filename.size() < minJs.size()) {
      return false;
    }
    return gostd::strings::equalFold(filename.substr(filename.size() - minJs.size()), minJs);
  }

  bool patternMentionsMinSuffix(const std::vector<Segment>& segs) const {
    for (const Segment& seg : segs) {
      if (seg.kind != SegmentKind::Literal) {
        continue;
      }
      std::string lit = seg.literal;
      if (caseSensitivity.isCaseInsensitive()) {
        lit = gostd::strings::toLower(lit);
      }
      if (lit.find(".min.js") != std::string::npos || lit.find(".min.") != std::string::npos) {
        return true;
      }
    }
    return false;
  }

  // stringsEqual compares strings with appropriate case sensitivity.
  bool stringsEqual(std::string_view a, std::string_view b) const {
    if (caseSensitivity.isCaseSensitive()) {
      return a == b;
    }
    return gostd::strings::equalFold(a, b);
  }
};

bool isImplicitGlob(std::string_view lastPathComponent) {
  return lastPathComponent.find_first_of(".*?") == std::string_view::npos;
}

namespace {

// compileGlobPattern compiles a glob spec (e.g., "src/**/*.ts") into a pattern. Returns false if the pattern would
// match nothing.
bool compileGlobPattern(std::string_view spec, const tspath::RootedDirectoryPath& basePath, Usage usage,
                        tspath::CaseSensitivity caseSensitivity, GlobPattern& p) {
  std::vector<std::string> parts = tspath::getNormalizedPathComponents(spec, basePath.asString());
  if (tspath::isEncodedDynamicFileName(parts[0])) {
    caseSensitivity = tspath::caseSensitive;
  }
  // "src/**" without a filename matches nothing (for include patterns)
  if (usage != Usage::Exclude && parts.back() == "**") {
    return false;
  }
  // Normalize root: "/home/" -> "/home"
  parts[0] = std::string(tspath::removeTrailingDirectorySeparator(parts[0]));
  if (tspath::isEncodedDynamicFileName(parts[0])) {
    std::vector<std::string> rootParts;
    std::string_view root = parts[0];
    for (;;) {
      size_t slash = root.find('/');
      if (slash == std::string_view::npos) {
        rootParts.emplace_back(root);
        break;
      }
      rootParts.emplace_back(root.substr(0, slash));
      root.remove_prefix(slash + 1);
    }
    rootParts.insert(rootParts.end(), parts.begin() + 1, parts.end());
    parts = std::move(rootParts);
  }
  // Directories implicitly match all files: "src" -> "src/**/*"
  if (isImplicitGlob(parts.back())) {
    parts.emplace_back("**");
    parts.emplace_back("*");
  }
  p.isExclude = usage == Usage::Exclude;
  p.caseSensitivity = caseSensitivity;
  p.excludeMinJs = usage == Usage::Files;
  p.matchAllNames = usage == Usage::ContentMapperInclude;
  p.components.reserve(parts.size());
  for (const std::string& part : parts) {
    p.components.push_back(parseComponent(part, usage != Usage::Exclude && usage != Usage::ContentMapperInclude));
  }
  return true;
}

// globMatcher combines include and exclude patterns for file matching.
struct GlobMatcher {
  std::vector<GlobPattern> includes;
  std::vector<GlobPattern> excludes;
  bool hadIncludes = false;  // true if include specs were provided (even if none compiled)

  // matchesFileParts checks if prefix+suffix matches against the glob patterns. Returns the index of the matching
  // include pattern, or -1 if not matched.
  int matchesFileParts(std::string_view prefix, std::string_view suffix) const {
    for (const GlobPattern& exclude : excludes) {
      if (exclude.matchesParts(prefix, suffix)) {
        return -1;
      }
    }
    if (includes.empty()) {
      return hadIncludes ? -1 : 0;
    }
    for (size_t i = 0; i < includes.size(); ++i) {
      if (includes[i].matchesParts(prefix, suffix)) {
        return static_cast<int>(i);
      }
    }
    return -1;
  }

  // matchesDirectoryParts checks if files under the directory prefix+suffix could match any pattern.
  bool matchesDirectoryParts(std::string_view prefix, std::string_view suffix) const {
    for (const GlobPattern& exclude : excludes) {
      if (exclude.matchesParts(prefix, suffix)) {
        return false;
      }
    }
    if (includes.empty()) {
      return !hadIncludes;
    }
    for (const GlobPattern& include : includes) {
      if (include.matchesPrefixParts(prefix, suffix)) {
        return true;
      }
    }
    return false;
  }
};

GlobMatcher newGlobMatcher(std::span<const std::string> includeSpecs, std::span<const std::string> excludeSpecs,
                           const tspath::RootedDirectoryPath& basePath, tspath::CaseSensitivity caseSensitivity,
                           Usage usage) {
  GlobMatcher m;
  m.hadIncludes = !includeSpecs.empty();
  m.includes.reserve(includeSpecs.size());
  m.excludes.reserve(excludeSpecs.size());
  for (const std::string& spec : includeSpecs) {
    if (GlobPattern p; compileGlobPattern(spec, basePath, usage, caseSensitivity, p)) {
      m.includes.push_back(std::move(p));
    }
  }
  for (const std::string& spec : excludeSpecs) {
    if (GlobPattern p; compileGlobPattern(spec, basePath, Usage::Exclude, caseSensitivity, p)) {
      m.excludes.push_back(std::move(p));
    }
  }
  return m;
}

// globVisitor traverses directories matching files against glob patterns.
struct GlobVisitor {
  FS& host;
  const GlobMatcher& fileMatcher;
  const GlobMatcher& directoryMatcher;
  std::span<const std::string_view> extensions;
  tspath::CaseSensitivity caseSensitivity;
  std::unordered_set<tspath::PathKey> visited;
  std::vector<std::vector<tspath::RootedFilePath>> results;
  PrefetchedDirectories prefetched;

  // visit walks a directory tree, collecting files that match the glob patterns. resolvedRealPath, when non-empty,
  // is the already-resolved real path for this directory (computed incrementally from the parent). When empty,
  // Realpath is called to resolve symlinks.
  void visit(const tspath::RootedDirectoryPath& absolutePath, int depth,
             const tspath::RootedDirectoryPath& resolvedRealPath) {
    // Detect symlink cycles
    auto prefetchedDirectory = prefetched.find(absolutePath);
    bool hasPrefetched = prefetchedDirectory != prefetched.end();
    tspath::RootedDirectoryPath realPath;
    if (!resolvedRealPath.empty()) {
      realPath = resolvedRealPath;
    } else if (hasPrefetched) {
      realPath = prefetchedDirectory->second.realPath;
    } else {
      realPath = tspath::rootedDirectoryPathFromPath(host.realpath(absolutePath.asPath()));
    }
    if (!visited.insert(caseSensitivity.pathKey(realPath.asPath())).second) {
      return;
    }
    EntriesPtr entries = hasPrefetched ? prefetchedDirectory->second.entries : host.getAccessibleEntries(absolutePath);
    std::string absPrefix = tspath::ensureTrailingDirectorySeparator(absolutePath.asString());
    for (const std::string& file : entries->files) {
      if (!extensions.empty() && !tspath::fileExtensionIsOneOf(file, extensions)) {
        continue;
      }
      if (int idx = fileMatcher.matchesFileParts(absPrefix, file); idx >= 0) {
        results[static_cast<size_t>(idx)].push_back(absolutePath.resolveFile(file));
      }
    }
    if (depth != unlimitedDepth) {
      --depth;
      if (depth == 0) {
        return;
      }
    }
    for (const std::string& dir : entries->directories) {
      if (!directoryMatcher.matchesDirectoryParts(absPrefix, dir)) {
        continue;
      }
      tspath::RootedDirectoryPath absDir = absolutePath.resolveDirectory(dir);
      tspath::RootedDirectoryPath childRealPath;
      if (entries->symlinks.has_value()) {
        if (!entries->symlinks->contains(dir)) {
          // Non-symlink directory: compute realpath incrementally.
          childRealPath = realPath.resolveDirectory(dir);
        }
        // else: symlink directory; leave childRealPath empty to force Realpath call.
      }
      // If Symlinks is nil, the FS doesn't track symlinks; leave childRealPath empty to call Realpath (preserving old
      // behavior).
      visit(absDir, depth, childRealPath);
    }
  }
};

}  // namespace

std::vector<tspath::RootedFilePath> readDirectory(FS& host, const tspath::RootedDirectoryPath& path,
                                                  std::span<const std::string_view> extensions,
                                                  std::span<const std::string> excludes,
                                                  std::span<const std::string> includes, int depth,
                                                  bool singleThreaded) {
  tspath::CaseSensitivity caseSensitivity = host.caseSensitivity();
  GlobMatcher fileMatcher = newGlobMatcher(includes, excludes, path, caseSensitivity, Usage::Files);
  GlobMatcher directoryMatcher = newGlobMatcher(includes, excludes, path, caseSensitivity, Usage::Directories);
  GlobVisitor v{host, fileMatcher, directoryMatcher, extensions, caseSensitivity, {}, {}, {}};
  v.results.resize(std::max<size_t>(fileMatcher.includes.size(), 1));
  std::vector<tspath::RootedDirectoryPath> basePaths = getBasePaths(path, includes, caseSensitivity);
  if (!singleThreaded) {
    auto matchesDirectoryParts = [&](std::string_view prefix, std::string_view suffix) {
      return directoryMatcher.matchesDirectoryParts(prefix, suffix);
    };
    v.prefetched = prefetchDirectories(host, matchesDirectoryParts, caseSensitivity, basePaths, depth);
  }
  for (const tspath::RootedDirectoryPath& basePath : basePaths) {
    v.visit(basePath, depth, tspath::RootedDirectoryPath());
  }
  // Fast path: a single include bucket (or no includes) doesn't need flattening.
  if (v.results.size() == 1) {
    return std::move(v.results[0]);
  }
  std::vector<tspath::RootedFilePath> flattened;
  for (auto& bucket : v.results) {
    for (auto& file : bucket) {
      flattened.push_back(std::move(file));
    }
  }
  return flattened;
}

SpecMatcher::SpecMatcher(std::vector<GlobPattern> patterns) : patterns_(std::move(patterns)) {}

SpecMatcher::~SpecMatcher() = default;

bool SpecMatcher::matchString(std::string_view path) const {
  return std::any_of(patterns_.begin(), patterns_.end(), [&](const GlobPattern& p) { return p.matches(path); });
}

int SpecMatcher::matchIndex(std::string_view path) const {
  for (size_t i = 0; i < patterns_.size(); ++i) {
    if (patterns_[i].matches(path)) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

std::unique_ptr<SpecMatcher> newSpecMatcher(std::span<const std::string> specs,
                                            const tspath::RootedDirectoryPath& basePath, Usage usage,
                                            tspath::CaseSensitivity caseSensitivity) {
  if (specs.empty()) {
    return nullptr;
  }
  std::vector<GlobPattern> patterns;
  patterns.reserve(specs.size());
  for (const std::string& spec : specs) {
    if (GlobPattern p; compileGlobPattern(spec, basePath, usage, caseSensitivity, p)) {
      patterns.push_back(std::move(p));
    }
  }
  if (patterns.empty()) {
    return nullptr;
  }
  return std::make_unique<SpecMatcher>(std::move(patterns));
}

}  // namespace tspp::vfs::vfsmatch
