#pragma once

// Port of tsc/internal/tspath (path.go, rooted_path.go, pathkey.go, relative_path.go, file_spec.go,
// source_map_location.go, module_specifier.go, extension.go, dynamic.go): the functions ported so far.
//
// Go's typed path strings (RootedPath, RootedFilePath, RootedDirectoryPath, PathKey, ...) are distinct C++ classes
// holding a std::string. Constructing one from a string is Go's unchecked conversion (RootedPath(s)); the named
// constructors (toRootedPath, rootedPathFromNormalized, ...) validate or normalize, as in Go.

#include <compare>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

namespace tspp::tspath {

// A typed path: Go's `type T string`.
template <class Tag>
class TypedPath {
 public:
  TypedPath() = default;
  explicit TypedPath(std::string value) : value_(std::move(value)) {}
  explicit TypedPath(std::string_view value) : value_(value) {}
  explicit TypedPath(const char* value) : value_(value) {}

  const std::string& asString() const { return value_; }
  bool empty() const { return value_.empty(); }
  size_t size() const { return value_.size(); }

  friend bool operator==(const TypedPath&, const TypedPath&) = default;
  friend std::strong_ordering operator<=>(const TypedPath& a, const TypedPath& b) { return a.value_ <=> b.value_; }

 protected:
  std::string value_;
};

class RootedPath;
class RootedFilePath;
class RootedDirectoryPath;
class PathKey;
class RelativePath;
class ModuleSpecifier;
class FileNameStem;
class CaseSensitivity;

// dynamic.go
inline constexpr std::string_view dynamicURIFileNamePrefix = "^/~ts-uri~/";
bool isEncodedDynamicFileName(std::string_view path);
std::string canonicalDynamicURIPath(std::string_view path);
std::string encodeDynamicRelativeURIPath(std::string_view path);
std::string encodeDynamicRelativeURIDirectoryPath(std::string_view path);
std::string encodeDynamicModuleSpecifier(std::string_view specifier);
std::string encodeDynamicDirectorySpecifier(std::string_view specifier);
std::string decodeDynamicURIPath(std::string_view path);
// Go DecodeDynamicURIPathForDisk: false when the decoded path is not a plain relative path.
bool decodeDynamicURIPathForDisk(std::string_view path, std::string& result);
std::string decodeDynamicURIPathSegment(std::string_view segment);
bool tryDecodeDynamicURIPathSegment(std::string_view segment, std::string& result);

// path.go
inline constexpr char directorySeparator = '/';
inline constexpr std::string_view urlSchemeSeparator = "://";
constexpr bool isAnyDirectorySeparator(char ch) { return ch == '/' || ch == '\\'; }
bool isUrl(std::string_view path);
bool isRootedDiskPath(std::string_view path);
bool isDynamicFileName(std::string_view fileName);
bool pathIsAbsolute(std::string_view path);
bool hasTrailingDirectorySeparator(std::string_view path);
std::string combinePaths(std::string_view firstPath, std::initializer_list<std::string_view> paths);
std::string combinePaths(std::string_view firstPath, std::string_view path);
std::vector<std::string> getPathComponents(std::string_view path);
std::vector<std::string> resolvePathComponents(std::string_view path, std::string_view currentDirectory);
std::vector<std::string> pathComponents(std::string_view path, int32_t rootLength);
bool isVolumeCharacter(char ch);
int32_t getEncodedRootLength(std::string_view path);
int32_t getRootLength(std::string_view path);
std::string getDirectoryPath(std::string_view path);
std::string_view getDirectoryPathFromNormalized(std::string_view path);
std::string getPathFromPathComponents(std::span<const std::string> pathComponents);
std::string normalizeSlashes(std::string_view path);
std::vector<std::string> reducePathComponents(std::span<const std::string> components);
std::string resolvePath(std::string_view path, std::initializer_list<std::string_view> paths = {});
std::string resolvePathWithoutTrailingDirectorySeparator(std::string_view path,
                                                         std::initializer_list<std::string_view> parts);
std::vector<std::string> getNormalizedPathComponents(std::string_view path, std::string_view currentDirectory);
std::string getNormalizedAbsolutePath(std::string_view fileName, const RootedDirectoryPath& currentDirectory);
std::string getNormalizedAbsolutePathFromDirectory(std::string_view fileName,
                                                   const RootedDirectoryPath& currentDirectory);
std::string getNormalizedAbsolutePathFromNormalizedSlashes(std::string_view fileName);
bool hasRelativePathSegment(std::string_view p);
std::string normalizePath(std::string_view path);
std::string toFileNameLowerCase(std::string_view fileName);
std::string_view removeTrailingDirectorySeparator(std::string_view path);
std::string_view removeTrailingDirectorySeparators(std::string_view path);
std::string ensureTrailingDirectorySeparator(std::string_view path);
std::vector<std::string> getPathComponentsRelativeTo(std::vector<std::string> fromComponents,
                                                     std::vector<std::string> toComponents,
                                                     const CaseSensitivity& caseSensitivity);
std::string getRelativePathFromDirectory(std::string_view fromDirectory, std::string_view to,
                                         CaseSensitivity caseSensitivity);
std::string getRelativePathFromFile(std::string_view from, std::string_view to, CaseSensitivity caseSensitivity);
std::string convertToRelativePath(std::string_view absoluteOrRelativePath, const RootedDirectoryPath& currentDirectory,
                                  const CaseSensitivity& caseSensitivity);
std::string resolveRelativePathToDirectoryOrUrl(std::string_view directoryPathOrUrl,
                                                std::string_view relativeOrAbsolutePath, bool isAbsolutePathAnUrl,
                                                const RootedDirectoryPath& currentDirectory,
                                                const CaseSensitivity& caseSensitivity);
std::string getBaseFileName(std::string_view path);
std::string_view getBaseFileNameFromNormalized(std::string_view path);
std::string getAnyExtensionFromPath(std::string_view path, std::span<const std::string_view> extensions,
                                    const CaseSensitivity& caseSensitivity);
std::string_view getAnyExtensionFromNormalizedPath(std::string_view path);
std::string getLongestExtensionFromPath(std::string_view path, std::span<const std::string> extensions,
                                        CaseSensitivity caseSensitivity);
bool pathIsRelative(std::string_view path);
std::string ensurePathIsNonModuleName(std::string_view path);
bool isExternalModuleNameRelative(std::string_view moduleName);
int comparePaths(std::string_view a, std::string_view b, CaseSensitivity caseSensitivity);
bool fileExtensionIs(std::string_view path, std::string_view extension);
bool hasExtension(std::string_view fileName);

// CaseSensitivity controls canonical path identity and comparison. Its zero value is CaseInsensitive.
class CaseSensitivity {
 public:
  enum Value : uint8_t { Insensitive, Sensitive };
  constexpr CaseSensitivity() = default;
  constexpr CaseSensitivity(Value value) : value_(value) {}  // NOLINT(google-explicit-constructor)

  constexpr bool isCaseSensitive() const { return value_ == Sensitive; }
  constexpr bool isCaseInsensitive() const { return value_ == Insensitive; }
  friend constexpr bool operator==(CaseSensitivity, CaseSensitivity) = default;

  // path.go
  std::string canonicalize(std::string_view text) const;
  // Go TrimPrefix: text without prefix, or nothing when the prefix does not match.
  bool trimPrefix(std::string_view text, std::string_view prefix, std::string_view& rest) const;
  int compare(std::string_view a, std::string_view b) const;  // Go GetComparer()(a, b)
  bool equal(std::string_view a, std::string_view b) const;   // Go getEqualityComparer()(a, b)

  // rooted_path.go
  int compareFilePaths(const RootedFilePath& a, const RootedFilePath& b) const;
  int comparePaths(const RootedPath& a, const RootedPath& b) const;
  bool containsFilePath(const RootedDirectoryPath& parent, const RootedFilePath& child) const;
  bool containsPath(const RootedDirectoryPath& parent, const RootedPath& child) const;
  bool relativeFilePathFromDirectory(const RootedDirectoryPath& directory, const RootedFilePath& fileName,
                                     RelativePath& result) const;
  bool relativePathWithinDirectory(const RootedDirectoryPath& directory, const RootedPath& path,
                                   RelativePath& result) const;

  // Go CommonDirectoryOfFiles: the deepest directory containing every file, spelled as in the first file name.
  RootedDirectoryPath commonDirectoryOfFiles(std::span<const RootedFilePath> fileNames) const;

  // pathkey.go
  PathKey pathKey(const RootedPath& path) const;

  // Go's unexported trimContainedPath, used across the tspath package.
  bool trimContainedPath(std::string_view parent, std::string_view child, std::string_view& relative) const;

  // relative_path.go
  bool relativePathFromDirectory(const RootedDirectoryPath& directory, const RootedFilePath& fileName,
                                 RelativePath& result) const;
  bool relativePathFromPath(const RootedDirectoryPath& directory, const RootedPath& rootedPath,
                            RelativePath& result) const;
  bool relativePathFromFile(const RootedFilePath& from, const RootedFilePath& to, RelativePath& result) const;
  bool relativePathFromFileToPath(const RootedFilePath& from, const RootedPath& to, RelativePath& result) const;

 private:
  int compareRootedText(std::string_view a, std::string_view b) const;

  Value value_ = Insensitive;
};

inline constexpr CaseSensitivity caseInsensitive{CaseSensitivity::Insensitive};
inline constexpr CaseSensitivity caseSensitive{CaseSensitivity::Sensitive};

// rooted_path.go

// A rooted, slash-normalized, lexically normalized path that may name a file or a directory.
class RootedPath : public TypedPath<RootedPath> {
 public:
  using TypedPath::TypedPath;
  RootedDirectoryPath directory() const;
  std::string_view baseName() const;
  bool isDynamic() const;
  // Go RootAndRelativePath.
  std::pair<RootedDirectoryPath, std::string_view> rootAndRelativePath() const;
  // Go RelativeTo: false when the path is not within directory (compared case-sensitively).
  bool relativeTo(const RootedDirectoryPath& directory, RelativePath& result) const;
};

// A RootedPath used as a file path.
class RootedFilePath : public TypedPath<RootedFilePath> {
 public:
  using TypedPath::TypedPath;
  RootedPath asPath() const { return RootedPath(value_); }
  ModuleSpecifier asModuleSpecifier() const;
  RootedDirectoryPath directory() const;
  RootedFilePath appendSuffix(std::string_view suffix) const;
  FileNameStem asStem() const;
  FileNameStem removeFileExtension() const;
  FileNameStem removeExtension(std::string_view extension) const;
  RootedFilePath changeExtension(std::string_view extension) const;
  std::string_view baseName() const;
  bool extensionIs(std::string_view extension) const;
  bool extensionIsOneOf(std::span<const std::string_view> extensions) const;
  std::string_view extension() const;
  // Go AnyExtension with no extensions: the extension after the last dot of the base name.
  std::string_view anyExtension() const;
  bool hasExtension() const { return baseName().find('.') != std::string_view::npos; }
  std::string withoutRoot() const;
  std::string declarationEmitExtension() const;
  std::string longestExtension(std::span<const std::string> extensions, CaseSensitivity caseSensitivity) const;
  bool hasImplementationTSFileExtension() const;
  std::string_view tryExtractTSExtension() const;
  std::vector<std::string> possibleOriginalInputExtensions() const;
  bool hasJSFileExtension() const;
  bool isDeclarationFile() const;
  bool relativeTo(const RootedDirectoryPath& directory, RelativePath& result) const;
  // Go SplitAtLastComponent: the directories before and through the last occurrence of component.
  bool splitAtLastComponent(std::string_view component, RootedDirectoryPath& before,
                            RootedDirectoryPath& through) const;
  bool containsLowercaseDirectorySequence(std::string_view sequence) const {
    return value_.find(sequence) != std::string::npos;
  }
};

// A RootedPath used as a directory path.
class RootedDirectoryPath : public TypedPath<RootedDirectoryPath> {
 public:
  using TypedPath::TypedPath;
  RootedPath asPath() const { return RootedPath(value_); }
  std::string_view baseName() const;
  bool containsLowercaseDirectorySequence(std::string_view sequence) const {
    return value_.find(sequence) != std::string::npos;
  }
  RootedFilePath resolveFile(std::string_view path) const;
  RootedFilePath resolveRelativeFile(const RelativePath& path) const;
  RootedFilePath resolveFileFromNormalizedRelative(std::string_view path) const;
  RootedDirectoryPath resolveDirectory(std::string_view path) const;

  // Go ForEachAncestorDirectory: calls callback on this directory and each ancestor until it returns true. Returns
  // whether it did.
  template <class F>
  bool forEachAncestorDirectory(F&& callback) const {
    RootedDirectoryPath directory = *this;
    for (;;) {
      if (callback(directory)) {
        return true;
      }
      RootedDirectoryPath parent(getDirectoryPathFromNormalized(directory.asString()));
      if (parent == directory) {
        return false;
      }
      directory = std::move(parent);
    }
  }
};

// A rooted filename prefix, not a normalized path.
class FileNameStem : public TypedPath<FileNameStem> {
 public:
  using TypedPath::TypedPath;
  RootedFilePath appendSuffix(std::string_view suffix) const;
};

RootedPath toRootedPath(std::string_view path, const RootedDirectoryPath& currentDirectory);
RootedPath rootedPathFromAbsolute(std::string_view path);
bool tryRootedPathFromAbsolute(std::string_view path, RootedPath& result);
RootedPath rootedPathFromNormalized(std::string_view path);
bool tryRootedPathFromNormalized(std::string_view path, RootedPath& result);
RootedFilePath toRootedFilePath(std::string_view fileName, const RootedDirectoryPath& currentDirectory);
RootedFilePath rootedFilePathFromNormalized(std::string_view fileName);
RootedDirectoryPath toRootedDirectoryPath(std::string_view directory, const RootedDirectoryPath& currentDirectory);
RootedDirectoryPath rootedDirectoryPathFromAbsolute(std::string_view directory);
RootedDirectoryPath rootedDirectoryPathFromNormalized(std::string_view directory);
inline RootedFilePath rootedFilePathFromPath(const RootedPath& path) { return RootedFilePath(path.asString()); }
inline RootedDirectoryPath rootedDirectoryPathFromPath(const RootedPath& path) {
  return RootedDirectoryPath(path.asString());
}
std::string relativePathFromNormalizedPaths(std::string_view from, std::string_view to,
                                            CaseSensitivity caseSensitivity);

// pathkey.go: a canonical key for a rooted, normalized path under a CaseSensitivity.
class PathKey : public TypedPath<PathKey> {
 public:
  using TypedPath::TypedPath;
  // The lexical parent key; root keys are fixed points.
  PathKey parent() const { return PathKey(getDirectoryPathFromNormalized(value_)); }
  bool extensionIsOneOf(std::span<const std::string_view> extensions) const;
  bool hasJSFileExtension() const;
  PathKey caseInsensitiveKey() const;
};

// relative_path.go: a normalized path without a root.
class RelativePath : public TypedPath<RelativePath> {
 public:
  using TypedPath::TypedPath;
  ModuleSpecifier asModuleSpecifier() const;
  bool isParentRelative() const { return value_ == ".." || std::string_view(value_).starts_with("../"); }
  bool hasTrailingDirectorySeparator() const { return tspath::hasTrailingDirectorySeparator(value_); }
  RelativePath withoutTrailingDirectorySeparator() const;
  RelativePath withTrailingDirectorySeparator() const;
  bool requiresResolution() const { return isParentRelative() || tspath::hasTrailingDirectorySeparator(value_); }
};

// module_specifier.go: source text that identifies a module.
class ModuleSpecifier : public TypedPath<ModuleSpecifier> {
 public:
  using TypedPath::TypedPath;
};

// file_spec.go: a file name as written in a configuration file, and an include or exclude pattern.
class FileSpec : public TypedPath<FileSpec> {
 public:
  using TypedPath::TypedPath;
};
class PathPattern : public TypedPath<PathPattern> {
 public:
  using TypedPath::TypedPath;
};

// source_map_location.go: a slash-normalized source-map location, relative, rooted or URL-like.
class SourceMapLocation : public TypedPath<SourceMapLocation> {
 public:
  using TypedPath::TypedPath;
};
SourceMapLocation toSourceMapLocation(std::string_view path);

// extension.go
inline constexpr std::string_view extensionTs = ".ts";
inline constexpr std::string_view extensionTsx = ".tsx";
inline constexpr std::string_view extensionDts = ".d.ts";
inline constexpr std::string_view extensionJs = ".js";
inline constexpr std::string_view extensionJsx = ".jsx";
inline constexpr std::string_view extensionJson = ".json";
inline constexpr std::string_view extensionTsBuildInfo = ".tsbuildinfo";
inline constexpr std::string_view extensionMjs = ".mjs";
inline constexpr std::string_view extensionMts = ".mts";
inline constexpr std::string_view extensionDmts = ".d.mts";
inline constexpr std::string_view extensionCjs = ".cjs";
inline constexpr std::string_view extensionCts = ".cts";
inline constexpr std::string_view extensionDcts = ".d.cts";

using ExtensionGroups = std::vector<std::vector<std::string_view>>;
extern const std::vector<std::string_view> supportedDeclarationExtensions;
extern const std::vector<std::string_view> supportedTSImplementationExtensions;
extern const std::vector<std::string_view> extensionsNotSupportingExtensionlessResolution;
extern const ExtensionGroups allSupportedExtensions;
extern const ExtensionGroups supportedTSExtensions;
extern const ExtensionGroups allSupportedExtensionsWithJson;
extern const ExtensionGroups supportedTSExtensionsWithJson;
extern const std::vector<std::string_view> supportedTSExtensionsFlat;
extern const std::vector<std::string_view> supportedJSExtensionsFlat;
extern const std::vector<std::string_view> supportedTSExtensionsWithJsonFlat;

bool extensionIsTs(std::string_view ext);

std::string removeFileExtension(std::string_view path);
std::string_view tryGetExtensionFromPath(std::string_view p);
std::string removeExtension(std::string_view path, std::string_view extension);
bool fileExtensionIsOneOf(std::string_view path, std::span<const std::string_view> extensions);
std::string_view tryExtractTSExtension(std::string_view fileName);
bool hasTSFileExtension(std::string_view path);
bool hasImplementationTSFileExtension(std::string_view path);
bool hasJSFileExtension(std::string_view path);
bool extensionIsOneOf(std::string_view ext, std::span<const std::string_view> extensions);
bool isDeclarationFileName(std::string_view fileName);
std::string getDeclarationFileExtension(std::string_view fileName);
std::string getDeclarationEmitExtensionForPath(std::string_view path);
std::string_view getDeclarationFileExtensionFromNormalized(std::string_view fileName);
std::string changeAnyExtension(std::string_view path, std::string_view ext,
                               std::span<const std::string_view> extensions, CaseSensitivity caseSensitivity);
std::string changeExtension(std::string_view path, std::string_view newExtension);
std::string changeFullExtension(std::string_view path, std::string_view ext);
std::vector<std::string> getPossibleOriginalInputExtensionForExtension(std::string_view path);

}  // namespace tspp::tspath

template <class Tag>
struct std::hash<tspp::tspath::TypedPath<Tag>> {
  using is_avalanching = void;
  size_t operator()(const tspp::tspath::TypedPath<Tag>& p) const noexcept {
    return ankerl::unordered_dense::hash<std::string_view>{}(p.asString());
  }
};
template <>
struct std::hash<tspp::tspath::RootedPath> : std::hash<tspp::tspath::TypedPath<tspp::tspath::RootedPath>> {};
template <>
struct std::hash<tspp::tspath::RootedFilePath> : std::hash<tspp::tspath::TypedPath<tspp::tspath::RootedFilePath>> {};
template <>
struct std::hash<tspp::tspath::RootedDirectoryPath>
    : std::hash<tspp::tspath::TypedPath<tspp::tspath::RootedDirectoryPath>> {};
template <>
struct std::hash<tspp::tspath::PathKey> : std::hash<tspp::tspath::TypedPath<tspp::tspath::PathKey>> {};
