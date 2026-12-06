#pragma once

// Port of tsc/internal/module (types.go, util.go, cache.go, resolver.go): Node-style module resolution. The functions
// ported so far are those tsconfig "extends" resolution (ResolveConfig) reaches; the program's module and type
// reference resolution arrive with the program loader.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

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

// util.go
std::pair<std::string, std::string> parsePackageName(std::string_view moduleName);
std::string mangleScopedPackageName(std::string_view packageName);
bool isApplicableVersionedTypesKey(std::string_view key);
tspath::RootedDirectoryPath nodeModulePackageRootForFile(const tspath::RootedFilePath& resolved);
int comparePatternKeys(std::string_view a, std::string_view b);

// cache.go

class ResolutionData {
 public:
  std::shared_ptr<const core::CompilerOptions> compilerOptions;
  tspath::RootedDirectoryPath typingsLocation;
  std::string projectName;
  std::vector<std::string> extraExtensions;
  std::shared_ptr<packagejson::InfoCache> packageJsonInfoCache;
};

struct ResolverOptions;
std::shared_ptr<ResolutionData> newResolutionData(const ResolverOptions& opts);

struct ResolverOptions {
  ResolutionHost* host = nullptr;
  std::shared_ptr<const core::CompilerOptions> compilerOptions;
  tspath::RootedDirectoryPath typingsLocation;
  std::string projectName;
  std::vector<std::string> extraExtensions;
  std::shared_ptr<packagejson::InfoCache> packageJsonCache;
};

class DefaultResolver {
 public:
  DefaultResolver(std::shared_ptr<ResolutionData> data, ResolutionHost& host);

  const tspath::RootedDirectoryPath& baseDirectory() const { return baseDirectory_; }

  // Go's unexported resolveConfig.
  std::shared_ptr<ResolvedModule> resolveConfig(std::string_view moduleName,
                                                const tspath::RootedFilePath& containingFile);

  const std::shared_ptr<ResolutionData>& data() const { return data_; }
  vfs::FS& fs() const { return fs_; }

 private:
  std::shared_ptr<ResolutionData> data_;
  vfs::FS& fs_;
  tspath::RootedDirectoryPath baseDirectory_;
};

std::unique_ptr<DefaultResolver> newResolver(const ResolverOptions& opts);

// Resolves the module name of a config's "extends" like a module, from containingFile.
std::shared_ptr<ResolvedModule> resolveConfig(std::string_view moduleName, const tspath::RootedFilePath& containingFile,
                                              vfs::FS& fs);

}  // namespace tspp::module
