#pragma once

// Port of tsc/internal/module (types.go, util.go, cache.go, resolver.go): Node-style module resolution, for tsconfig
// "extends" (ResolveConfig) and for the program's imports and type reference directives. The language service's
// entrypoint enumeration and the static resolver are not ported.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/diagnostic.hpp"
#include "core/flags.hpp"
#include "core/options.gen.hpp"
#include "diagnostics/diagnostics.hpp"
#include "packagejson/packagejson.hpp"
#include "tspath/path.hpp"
#include "vfs/vfs.hpp"

namespace tspp::module {

// types.go

class ResolutionHost {
 public:
  virtual ~ResolutionHost() = default;
  virtual vfs::FS& fs() = 0;
  virtual tspath::RootedDirectoryPath getCurrentDirectory() = 0;
};

struct ModeAwareCacheKey {
  std::string name;
  core::ModuleKind mode = core::ModuleKind::None;  // Go core.ResolutionMode
  friend bool operator==(const ModeAwareCacheKey&, const ModeAwareCacheKey&) = default;
};

// A key for looking up a ModeAwareCache without copying the name into a std::string.
struct ModeAwareCacheKeyView {
  std::string_view name;
  core::ModuleKind mode = core::ModuleKind::None;
};

struct ModeAwareCacheKeyHash {
  using is_avalanching = void;
  using is_transparent = void;
  size_t operator()(const ModeAwareCacheKeyView& key) const noexcept {
    return ankerl::unordered_dense::hash<std::string_view>{}(key.name) ^
           (static_cast<size_t>(key.mode) * 0x9e3779b97f4a7c15ULL);
  }
  size_t operator()(const ModeAwareCacheKey& key) const noexcept {
    return (*this)(ModeAwareCacheKeyView{.name = key.name, .mode = key.mode});
  }
};

struct ModeAwareCacheKeyEqual {
  using is_transparent = void;
  bool operator()(const ModeAwareCacheKey& a, const ModeAwareCacheKey& b) const noexcept { return a == b; }
  bool operator()(const ModeAwareCacheKeyView& a, const ModeAwareCacheKey& b) const noexcept {
    return a.mode == b.mode && a.name == b.name;
  }
  bool operator()(const ModeAwareCacheKey& a, const ModeAwareCacheKeyView& b) const noexcept { return (*this)(b, a); }
};

// Go ResolvedProjectReference: a project reference whose options apply to files of that project.
class ResolvedProjectReference {
 public:
  virtual ~ResolvedProjectReference() = default;
  virtual tspath::RootedFilePath configName() const = 0;
  virtual const std::shared_ptr<core::CompilerOptions>& compilerOptions() const = 0;
};

enum class NodeResolutionFeatures : int32_t {
  Imports = 1 << 0,
  SelfName = 1 << 1,
  Exports = 1 << 2,
  ExportsPatternTrailers = 1 << 3,
  ImportsPatternRoot = 1 << 4,

  None = 0,
  All = Imports | SelfName | Exports | ExportsPatternTrailers | ImportsPatternRoot,
  Node16Default = Imports | SelfName | Exports | ExportsPatternTrailers,
  NodeNextDefault = All,
  BundlerDefault = Imports | SelfName | Exports | ExportsPatternTrailers | ImportsPatternRoot,
};
TSPP_BITMASK(NodeResolutionFeatures)

struct PackageId {
  std::string name;
  std::string subModuleName;
  std::string version;
  std::string peerDependencies;

  std::string toString() const;
  std::string packageName() const;
};

struct ResolvedModule {
  std::vector<ast::DiagnosticPtr> resolutionDiagnostics;
  tspath::RootedFilePath resolvedFileName;
  tspath::PathKey resolvedPath;
  tspath::RootedFilePath originalPath;
  std::string extension;
  bool resolvedUsingTsExtension = false;
  bool resolvedUsingExtraExtensions = false;
  bool isExternalLibraryImport = false;
  bool isCustomResolution = false;
  PackageId packageId;
  tspath::RootedFilePath alternateResult;
  tspath::RootedFilePath unclaimedContentMapperFile;

  bool isResolved() const { return !resolvedFileName.empty(); }
};
using ResolvedModulePtr = std::shared_ptr<ResolvedModule>;

struct ResolvedTypeReferenceDirective {
  std::vector<ast::DiagnosticPtr> resolutionDiagnostics;
  bool primary = false;
  tspath::RootedFilePath resolvedFileName;
  tspath::PathKey resolvedPath;
  tspath::RootedFilePath originalPath;
  PackageId packageId;
  bool isExternalLibraryImport = false;

  bool isResolved() const { return !resolvedFileName.empty(); }
};
using ResolvedTypeReferenceDirectivePtr = std::shared_ptr<ResolvedTypeReferenceDirective>;

// Go ModeAwareCache[T].
template <class T>
using ModeAwareCache =
    ankerl::unordered_dense::map<ModeAwareCacheKey, T, ModeAwareCacheKeyHash, ModeAwareCacheKeyEqual>;

enum class Extensions : int32_t {
  None = 0,
  TypeScript = 1 << 0,
  JavaScript = 1 << 1,
  Declaration = 1 << 2,
  Json = 1 << 3,

  ImplementationFiles = TypeScript | JavaScript,
};
TSPP_BITMASK(Extensions)

std::string toString(Extensions e);

// resolver.go

struct DiagAndArgs {
  const diagnostics::Message* message;
  std::vector<std::string> args;
};

const std::shared_ptr<core::CompilerOptions>& getCompilerOptionsWithRedirect(
    const std::shared_ptr<core::CompilerOptions>& compilerOptions, const ResolvedProjectReference* redirectedReference);

// util.go
inline constexpr std::string_view inferredTypesContainingFile = "__inferred type names__.ts";
std::pair<std::string, std::string> parsePackageName(std::string_view moduleName);
std::string mangleScopedPackageName(std::string_view packageName);
bool isApplicableVersionedTypesKey(std::string_view key);
tspath::RootedDirectoryPath nodeModulePackageRootForFile(const tspath::RootedFilePath& resolved);
std::string getPackageNameFromTypesPackageName(std::string_view name);
std::string_view tryGetJSExtensionForFile(std::string_view name, const core::CompilerOptions& options);
std::vector<std::string> getConditions(const core::CompilerOptions& options, core::ModuleKind resolutionMode);
bool matchesAnyPath(const std::shared_ptr<collections::OrderedMap<std::string, core::Slice<std::string>>>& paths,
                    std::string_view candidate);
int comparePatternKeys(std::string_view a, std::string_view b);
// Go GetResolutionDiagnostic: the message for a resolved module the program will not include because of its
// extension, or null.
const diagnostics::Message* getResolutionDiagnostic(const core::CompilerOptions& options,
                                                    const ResolvedModule& resolvedModule, const ast::SourceFile& file);

// cache.go

class DefaultResolver;

class ResolutionData : public std::enable_shared_from_this<ResolutionData> {
 public:
  std::shared_ptr<DefaultResolver> newResolver(ResolutionHost& host);

  std::shared_ptr<core::CompilerOptions> compilerOptions;
  tspath::RootedDirectoryPath typingsLocation;
  std::string projectName;
  std::vector<std::string> extraExtensions;
  std::shared_ptr<packagejson::InfoCache> packageJsonInfoCache;
};

struct ResolverOptions;
std::shared_ptr<ResolutionData> newResolutionData(const ResolverOptions& opts);

struct ResolverOptions {
  ResolutionHost* host = nullptr;
  std::shared_ptr<core::CompilerOptions> compilerOptions;
  tspath::RootedDirectoryPath typingsLocation;
  std::string projectName;
  std::vector<std::string> extraExtensions;
  std::shared_ptr<packagejson::InfoCache> packageJsonCache;
};

// Go DefaultResolver. Safe to use from several threads at once.
class DefaultResolver {
 public:
  DefaultResolver(std::shared_ptr<ResolutionData> data, ResolutionHost& host);
  ~DefaultResolver();

  const tspath::RootedDirectoryPath& baseDirectory() const { return baseDirectory_; }
  const std::shared_ptr<ResolutionData>& getResolutionData() const { return data_; }
  packagejson::InfoCacheEntryPtr getPackageScopeForPath(const tspath::RootedDirectoryPath& directory);

  std::pair<ResolvedTypeReferenceDirectivePtr, std::vector<DiagAndArgs>> resolveTypeReferenceDirective(
      const std::string& typeReferenceDirectiveName, const tspath::RootedFilePath& containingFile,
      core::ModuleKind resolutionMode, const ResolvedProjectReference* redirectedReference);
  std::pair<ResolvedModulePtr, std::vector<DiagAndArgs>> resolveModuleName(
      const std::string& moduleName, const tspath::RootedFilePath& containingFile, core::ModuleKind resolutionMode,
      const ResolvedProjectReference* redirectedReference);

  ResolvedModulePtr resolvePackageDirectory(const std::string& moduleName, const tspath::RootedFilePath& containingFile,
                                            core::ModuleKind mode);
  // Go's unexported resolveConfig.
  std::shared_ptr<ResolvedModule> resolveConfig(std::string_view moduleName,
                                                const tspath::RootedFilePath& containingFile);

  const std::shared_ptr<ResolutionData>& data() const { return data_; }
  vfs::FS& fs() const { return fs_; }

  // The caches, defined in resolver.cpp.
  struct Caches;
  Caches& caches() { return *caches_; }

 private:
  std::pair<ResolvedModulePtr, std::vector<DiagAndArgs>> resolveModuleName_(
      const std::string& moduleName, const tspath::RootedPath& containingFile,
      const tspath::RootedDirectoryPath& containingDirectory, core::ModuleKind resolutionMode,
      const ResolvedProjectReference* redirectedReference);

  std::shared_ptr<ResolutionData> data_;
  vfs::FS& fs_;
  tspath::RootedDirectoryPath baseDirectory_;
  std::unique_ptr<Caches> caches_;
};

std::shared_ptr<DefaultResolver> newResolver(const ResolverOptions& opts);

// Resolves the module name of a config's "extends" like a module, from containingFile.
std::shared_ptr<ResolvedModule> resolveConfig(std::string_view moduleName, const tspath::RootedFilePath& containingFile,
                                              vfs::FS& fs);

std::vector<std::string> getAutomaticTypeDirectiveNames(const core::CompilerOptions& options,
                                                        const tspath::RootedDirectoryPath& baseDirectory, vfs::FS& fs);

}  // namespace tspp::module
