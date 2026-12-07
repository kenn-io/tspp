// Port of tsc/internal/module/resolver.go, without the language service's entrypoint enumeration. Go's `*resolved` is
// a nullable pointer; continueSearching() is nullptr.

#include <algorithm>
#include <map>
#include <mutex>
#include <unordered_set>

#include "collections/syncmap.hpp"
#include "core/assert.hpp"
#include "core/compileroptions.hpp"
#include "core/pattern.hpp"
#include "core/tristate.hpp"
#include "core/version.hpp"
#include "diagnostics/messages.gen.hpp"
#include "module/module.hpp"
#include "packagejson/packagejson.hpp"

namespace tspp::module {

namespace {

struct Resolved {
  tspath::RootedFilePath path;
  std::string extension;
  PackageId packageId;
  tspath::RootedFilePath originalPath;
  bool resolvedUsingTsExtension = false;
  bool resolvedUsingExtraExtensions = false;

  bool isResolved() const { return !path.empty(); }
};
using ResolvedPtr = std::shared_ptr<Resolved>;

bool shouldContinueSearching(const ResolvedPtr& r) { return r == nullptr; }
ResolvedPtr continueSearching() { return nullptr; }
ResolvedPtr unresolved() { return std::make_shared<Resolved>(); }

// resolutionCandidate is a rooted, normalized lookup location. Its FileName omits any trailing separator;
// directoryOnly preserves the resolver behavior that skips file lookup for candidates written with directory intent.
struct ResolutionCandidate {
  tspath::RootedPath path;
  tspath::RootedDirectoryPath directoryPath;
  bool directoryOnly = false;

  std::string asString() const {
    if (directoryOnly) {
      return tspath::ensureTrailingDirectorySeparator(path.asString());
    }
    return path.asString();
  }
  tspath::RootedDirectoryPath asDirectoryPath() const {
    if (!directoryPath.empty()) {
      return directoryPath;
    }
    return tspath::rootedDirectoryPathFromPath(path);
  }
  tspath::RootedDirectoryPath directory() const { return path.directory(); }
  bool hasTrailingDirectorySeparator() const { return directoryOnly; }
  tspath::FileNameStem removeFileExtension() const {
    return tspath::rootedFilePathFromPath(path).removeFileExtension();
  }
  tspath::FileNameStem removeExtension(std::string_view extension) const {
    return tspath::rootedFilePathFromPath(path).removeExtension(extension);
  }
  bool hasDirectoryPrefix(const tspath::RootedDirectoryPath& directory) const {
    tspath::RelativePath relative;
    bool ok = path.relativeTo(directory, relative);
    return ok && (!relative.empty() || directoryOnly);
  }
  tspath::RelativePath relativeToDirectory(const tspath::RootedDirectoryPath& directory) const {
    tspath::RelativePath relative;
    TSPP_ASSERT(path.relativeTo(directory, relative), "resolution candidate must be within prefix");
    if (directoryOnly) {
      return relative.withTrailingDirectorySeparator();
    }
    return relative;
  }
  std::pair<tspath::FileNameStem, std::string> splitExtension(std::span<const std::string> extraExtensions) const {
    tspath::RootedFilePath fileName = tspath::rootedFilePathFromPath(path);
    std::string extension(fileName.extension());
    tspath::FileNameStem extensionless = removeFileExtension();
    if (extensionless.asString() == path.asString()) {
      extension = fileName.longestExtension(extraExtensions, tspath::caseSensitive);
      if (extension.empty()) {
        const std::string& p = path.asString();
        extension = p.substr(p.rfind('.'));
      }
      extensionless = removeExtension(extension);
    }
    return {extensionless, extension};
  }
};

ResolutionCandidate resolutionCandidateFromFileName(const tspath::RootedFilePath& fileName) {
  return ResolutionCandidate{.path = fileName.asPath()};
}

std::string pathForDynamicResolution(const tspath::RootedDirectoryPath& directory, std::string_view path,
                                     bool directoryOnly) {
  if (tspath::isEncodedDynamicFileName(directory.asString()) && !tspath::pathIsAbsolute(path)) {
    if (directoryOnly) {
      return tspath::encodeDynamicDirectorySpecifier(path);
    }
    return tspath::encodeDynamicModuleSpecifier(path);
  }
  return std::string(path);
}

ResolutionCandidate resolutionCandidateFromEncodedPaths(const tspath::RootedDirectoryPath& directory,
                                                        const std::string& filePath, const std::string& directoryPath,
                                                        bool directoryOnly) {
  if (filePath == directoryPath) {
    // File and directory resolution of the same input are identical.
    return ResolutionCandidate{.path = directory.resolveFile(filePath).asPath(), .directoryOnly = directoryOnly};
  }
  tspath::RootedDirectoryPath resolvedDirectoryPath = directory.resolveDirectory(directoryPath);
  if (directoryOnly) {
    return ResolutionCandidate{.path = resolvedDirectoryPath.asPath(), .directoryOnly = true};
  }
  ResolutionCandidate candidate{.path = directory.resolveFile(filePath).asPath()};
  if (resolvedDirectoryPath.asPath() != candidate.path) {
    candidate.directoryPath = resolvedDirectoryPath;
  }
  return candidate;
}

ResolutionCandidate resolutionCandidateFromDirectoryPath(const tspath::RootedDirectoryPath& directory,
                                                         std::string_view path) {
  std::string filePath = pathForDynamicResolution(directory, path, false);
  std::string directoryPath = pathForDynamicResolution(directory, path, true);
  return resolutionCandidateFromEncodedPaths(directory, filePath, directoryPath,
                                             tspath::hasTrailingDirectorySeparator(path));
}

ResolutionCandidate resolutionCandidateFromDynamicLogicalPath(const tspath::RootedDirectoryPath& directory,
                                                              std::string path) {
  bool empty = path.empty();
  bool directoryOnly = path.empty() || tspath::hasTrailingDirectorySeparator(path);
  if (!path.empty() && directoryOnly) {
    path = std::string(tspath::removeTrailingDirectorySeparator(path));
  }
  if (empty) {
    return ResolutionCandidate{.path = directory.asPath(), .directoryOnly = true};
  }
  return resolutionCandidateFromEncodedPaths(directory, tspath::encodeDynamicRelativeURIPath(path),
                                             tspath::encodeDynamicRelativeURIDirectoryPath(path), directoryOnly);
}

ResolutionCandidate resolutionCandidateFromDiskLogicalPath(const tspath::RootedDirectoryPath& directory,
                                                           std::string path, bool directoryOnly) {
  if (!path.empty() && directoryOnly) {
    path = std::string(tspath::removeTrailingDirectorySeparator(path));
  }
  if (path.empty()) {
    return ResolutionCandidate{.path = directory.asPath(), .directoryOnly = directoryOnly};
  }
  return ResolutionCandidate{.path = directory.resolveFileFromNormalizedRelative(path).asPath(),
                             .directoryOnly = directoryOnly};
}

ResolutionCandidate resolutionCandidateFromRelativePath(const tspath::RootedDirectoryPath& directory,
                                                        tspath::RelativePath path) {
  bool directoryOnly = path.empty() || path.hasTrailingDirectorySeparator();
  if (!path.empty() && directoryOnly) {
    path = path.withoutTrailingDirectorySeparator();
  }
  if (path.empty()) {
    return ResolutionCandidate{.path = directory.asPath(), .directoryOnly = true};
  }
  return ResolutionCandidate{.path = directory.resolveRelativeFile(path).asPath(), .directoryOnly = directoryOnly};
}

using ResolutionKindSpecificLoader = std::function<ResolvedPtr(Extensions, const ResolutionCandidate&)>;

class Tracer {
 public:
  void write(const diagnostics::Message& diag, std::vector<std::string> args = {}) {
    traces_.push_back(DiagAndArgs{&diag, std::move(args)});
  }
  std::vector<DiagAndArgs> getTraces() const { return traces_; }

  void traceResolutionUsingProjectReference(const ResolvedProjectReference* redirectedReference);
  void traceTypeReferenceDirectiveResult(const std::string& typeReferenceDirectiveName,
                                         const ResolvedTypeReferenceDirective& result);

 private:
  std::vector<DiagAndArgs> traces_;
};

std::string boolText(bool b) { return b ? "true" : "false"; }

bool extensionIsOk(Extensions extensions, std::string_view extension);
NodeResolutionFeatures getNodeResolutionFeatures(const core::CompilerOptions& options);

struct ParsedPatterns {
  std::unordered_set<std::string> matchableStringSet;
  std::vector<core::Pattern> patterns;
};

using PathsMap = collections::OrderedMap<std::string, core::Slice<std::string>>;

std::shared_ptr<ParsedPatterns> tryParsePatterns(const std::shared_ptr<PathsMap>& pathMappings);
core::Pattern matchPatternOrExact(const ParsedPatterns& patterns, std::string_view candidate);
ResolutionCandidate normalizePathForCJSResolution(const tspath::RootedDirectoryPath& containingDirectory,
                                                  std::string_view moduleName);
bool matchesPatternWithTrailer(std::string_view target, std::string_view name);

class ResolutionState {
 public:
  ResolutionState(std::string name, tspath::RootedDirectoryPath containingDirectory, bool isTypeReferenceDirective,
                  core::ModuleKind resolutionMode, const core::CompilerOptions& compilerOptions,
                  DefaultResolver& resolver, Tracer* traceBuilder);

  ResolvedModulePtr resolvePackageDirectory();
  std::shared_ptr<ResolvedModule> resolveNodeLike();
  ResolvedTypeReferenceDirectivePtr resolveTypeReferenceDirective(
      std::span<const tspath::RootedDirectoryPath> typeRoots, bool fromConfig, bool fromInferredTypesContainingFile);
  packagejson::InfoCacheEntryPtr getPackageScopeForPath(const tspath::RootedDirectoryPath& directory);
  ResolvedPtr loadModuleFromImmediateNodeModulesDirectory(Extensions extensions,
                                                          const tspath::RootedDirectoryPath& directory,
                                                          bool typesScopeOnly);
  std::shared_ptr<ResolvedModule> createResolvedModule(const ResolvedPtr& resolved, bool isExternalLibraryImport);

  bool isConfigLookup = false;
  Extensions extensions_ = Extensions::None;

 private:
  std::string containingDirectoryPath() const;
  ResolutionCandidate getCandidateFromTypeRoot(const tspath::RootedDirectoryPath& typeRoot);
  std::string mangleScopedPackageNameTraced(std::string_view name);
  ResolvedPtr resolveFromTypeRoot();
  std::shared_ptr<ResolvedModule> resolveNodeLikeWorker();
  ResolvedPtr loadModuleFromSelfNameReference();
  ResolvedPtr loadModuleFromImports();
  ResolvedPtr loadModuleFromExports(const packagejson::InfoCacheEntryPtr& packageInfo, Extensions ext,
                                    const std::string& subpath);
  ResolvedPtr loadModuleFromExportsOrImports(Extensions extensions, const std::string& moduleName,
                                             const packagejson::JSONObject& lookupTable,
                                             const packagejson::InfoCacheEntryPtr& scope, bool isImports);
  ResolvedPtr loadModuleFromTargetExportOrImport(Extensions extensions, const std::string& moduleName,
                                                 const packagejson::InfoCacheEntryPtr& scope, bool isImports,
                                                 const packagejson::ExportsOrImports& target,
                                                 const std::string& subpath, bool isPattern, const std::string& key);
  ResolvedPtr tryLoadInputFileForPath(const ResolutionCandidate& finalCandidate, const std::string& entry,
                                      const tspath::RootedFilePath& packagePath, bool isImports);
  std::vector<tspath::RootedDirectoryPath> getOutputDirectories();
  ResolvedPtr loadModuleFromNearestNodeModulesDirectory(bool typesScopeOnly);
  ResolvedPtr loadModuleFromNearestNodeModulesDirectoryWorker(Extensions ext, core::ModuleKind mode,
                                                              bool typesScopeOnly);
  ResolvedPtr loadModuleFromSpecificNodeModulesDirectory(Extensions ext, const std::string& moduleName,
                                                         const tspath::RootedDirectoryPath& nodeModulesDirectory);
  std::shared_ptr<ResolvedModule> createResolvedModuleHandlingSymlink(const ResolvedPtr& resolved);
  bool shouldResolveSymlink(const tspath::RootedFilePath& fileName);
  ResolvedTypeReferenceDirectivePtr createResolvedTypeReferenceDirective(const ResolvedPtr& resolved, bool primary);
  std::pair<tspath::RootedFilePath, tspath::RootedFilePath> getOriginalAndResolvedFileName(
      const tspath::RootedFilePath& fileName);
  ResolvedPtr tryLoadModuleUsingOptionalResolutionSettings();
  std::shared_ptr<ParsedPatterns> getParsedPatternsForPaths();
  ResolvedPtr tryLoadModuleUsingPathsIfEligible();
  ResolvedPtr tryLoadModuleUsingPaths(Extensions extensions, const std::string& moduleName,
                                      const tspath::RootedDirectoryPath& containingDirectory,
                                      const std::shared_ptr<PathsMap>& paths, const ParsedPatterns& pathPatterns,
                                      const ResolutionKindSpecificLoader& loader);
  ResolvedPtr tryLoadModuleUsingRootDirs();
  ResolvedPtr nodeLoadModuleByRelativeName(Extensions extensions, const ResolutionCandidate& candidate,
                                           bool considerPackageJson);
  ResolvedPtr loadModuleFromFile(Extensions extensions, const ResolutionCandidate& candidate);
  ResolvedPtr loadModuleFromFileNoImplicitExtensions(Extensions extensions, const ResolutionCandidate& candidate);
  ResolvedPtr tryAddingExtensions(const tspath::FileNameStem& extensionless,
                                  const tspath::RootedDirectoryPath& directory, Extensions extensions,
                                  const std::string& originalExtension);
  ResolvedPtr tryExtension(std::string_view extension, const tspath::FileNameStem& extensionless,
                           bool resolvedUsingTsExtension);
  bool tryFile(const ResolutionCandidate& fileName, std::string extension, tspath::RootedFilePath& result);
  bool tryFileLookup(const tspath::RootedFilePath& fileName);
  ResolvedPtr loadNodeModuleFromDirectory(Extensions extensions, const ResolutionCandidate& candidate,
                                          bool considerPackageJson);
  ResolvedPtr loadNodeModuleFromDirectoryWorker(Extensions ext, const tspath::RootedDirectoryPath& candidate,
                                                const packagejson::InfoCacheEntryPtr& packageInfo);
  ResolvedPtr loadFileNameFromPackageJSONField(Extensions extensions, const ResolutionCandidate& candidate,
                                               const std::string& packageJSONValue);
  bool getPackageFile(Extensions extensions, const packagejson::InfoCacheEntryPtr& packageInfo,
                      ResolutionCandidate& result);
  packagejson::InfoCacheEntryPtr getPackageJsonInfo(const packagejson::PackageDirectory& packageDirectory);
  packagejson::PackageDirectory packageDirectory(const tspath::RootedDirectoryPath& directory);
  PackageId getPackageId(const tspath::RootedFilePath& resolvedFileName,
                         const packagejson::InfoCacheEntryPtr& packageInfo);
  std::string readPackageJsonPeerDependencies(const packagejson::InfoCacheEntryPtr& packageJsonInfo);
  tspath::RootedFilePath realPath(const tspath::RootedFilePath& path);
  bool validatePackageJSONField(std::string_view fieldName, const packagejson::Expected<std::string>& field);
  bool validatePackageJSONField(std::string_view fieldName,
                                const packagejson::Expected<std::map<std::string, std::string>>& field);
  bool getPackageJSONPathField(std::string_view fieldName, const packagejson::Expected<std::string>& field,
                               const tspath::RootedDirectoryPath& directory, ResolutionCandidate& result);
  bool conditionMatches(std::string_view condition);
  packagejson::TraceFunc getTraceFunc();

  DefaultResolver& resolver_;
  Tracer* tracer_;

  // request fields
  std::string name_;
  tspath::RootedDirectoryPath containingDirectory_;
  bool containingDirectoryHasTrailingSeparator_ = false;
  NodeResolutionFeatures features_ = NodeResolutionFeatures::None;
  bool esmMode_ = false;
  std::vector<std::string> conditions_;
  const core::CompilerOptions& compilerOptions_;
  bool resolvePackageDirectoryOnly_ = false;

  // state fields
  bool candidateEndingIsFromConfig_ = false;
  bool resolvedPackageDirectory_ = false;
  std::vector<ast::DiagnosticPtr> diagnostics_;
  tspath::RootedFilePath unclaimedCandidate_;
};

ResolutionState::ResolutionState(std::string name, tspath::RootedDirectoryPath containingDirectory,
                                 bool isTypeReferenceDirective, core::ModuleKind resolutionMode,
                                 const core::CompilerOptions& compilerOptions, DefaultResolver& resolver,
                                 Tracer* traceBuilder)
    : resolver_(resolver),
      tracer_(traceBuilder),
      name_(std::move(name)),
      containingDirectory_(std::move(containingDirectory)),
      compilerOptions_(compilerOptions) {
  if (isTypeReferenceDirective) {
    extensions_ = Extensions::Declaration;
  } else if (compilerOptions.noDtsResolution == core::Tristate::True) {
    extensions_ = Extensions::ImplementationFiles;
  } else {
    extensions_ = Extensions::TypeScript | Extensions::JavaScript | Extensions::Declaration;
  }
  if (!isTypeReferenceDirective && core::getResolveJsonModule(compilerOptions)) {
    extensions_ |= Extensions::Json;
  }
  switch (core::getModuleResolutionKind(compilerOptions)) {
    case core::ModuleResolutionKind::Node16:
      features_ = NodeResolutionFeatures::Node16Default;
      esmMode_ = resolutionMode == core::ModuleKind::ESNext;
      conditions_ = getConditions(compilerOptions, resolutionMode);
      break;
    case core::ModuleResolutionKind::NodeNext:
      features_ = NodeResolutionFeatures::NodeNextDefault;
      esmMode_ = resolutionMode == core::ModuleKind::ESNext;
      conditions_ = getConditions(compilerOptions, resolutionMode);
      break;
    case core::ModuleResolutionKind::Bundler:
      features_ = getNodeResolutionFeatures(compilerOptions);
      conditions_ = getConditions(compilerOptions, resolutionMode);
      break;
    default:
      break;
  }
}

std::string ResolutionState::containingDirectoryPath() const {
  if (containingDirectoryHasTrailingSeparator_) {
    return tspath::ensureTrailingDirectorySeparator(containingDirectory_.asString());
  }
  return containingDirectory_.asString();
}

// cache.go's keys.

size_t hashCombine(size_t seed, size_t value) {
  return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
}

struct ModuleResolutionCacheKey {
  tspath::RootedDirectoryPath containingDirectory;
  std::string moduleName;
  core::ModuleKind resolutionMode;
  tspath::RootedFilePath redirectConfigName;
  friend bool operator==(const ModuleResolutionCacheKey&, const ModuleResolutionCacheKey&) = default;
};

struct ModuleResolutionCacheKeyHash {
  using is_avalanching = void;
  size_t operator()(const ModuleResolutionCacheKey& key) const noexcept {
    ankerl::unordered_dense::hash<std::string_view> hasher;
    size_t h = hasher(key.containingDirectory.asString());
    h = hashCombine(h, hasher(key.moduleName));
    h = hashCombine(h, static_cast<size_t>(key.resolutionMode));
    return hashCombine(h, hasher(key.redirectConfigName.asString()));
  }
};

struct TypeRefDirectiveResolutionCacheKey {
  tspath::RootedDirectoryPath containingDirectory;
  std::string typeReferenceName;
  core::ModuleKind resolutionMode;
  tspath::RootedFilePath redirectConfigName;
  bool fromInferredTypesContainingFile;
  friend bool operator==(const TypeRefDirectiveResolutionCacheKey&,
                         const TypeRefDirectiveResolutionCacheKey&) = default;
};

struct TypeRefDirectiveResolutionCacheKeyHash {
  using is_avalanching = void;
  size_t operator()(const TypeRefDirectiveResolutionCacheKey& key) const noexcept {
    ankerl::unordered_dense::hash<std::string_view> hasher;
    size_t h = hasher(key.containingDirectory.asString());
    h = hashCombine(h, hasher(key.typeReferenceName));
    h = hashCombine(h, static_cast<size_t>(key.resolutionMode));
    h = hashCombine(h, hasher(key.redirectConfigName.asString()));
    return hashCombine(h, static_cast<size_t>(key.fromInferredTypesContainingFile));
  }
};

tspath::RootedFilePath getRedirectConfigName(const ResolvedProjectReference* redirect) {
  if (redirect == nullptr) {
    return {};
  }
  return redirect->configName();
}

}  // namespace

const std::shared_ptr<core::CompilerOptions>& getCompilerOptionsWithRedirect(
    const std::shared_ptr<core::CompilerOptions>& compilerOptions,
    const ResolvedProjectReference* redirectedReference) {
  if (redirectedReference == nullptr) {
    return compilerOptions;
  }
  if (const std::shared_ptr<core::CompilerOptions>& optionsFromRedirect = redirectedReference->compilerOptions();
      optionsFromRedirect != nullptr) {
    return optionsFromRedirect;
  }
  return compilerOptions;
}

struct DefaultResolver::Caches {
  // Go moduleResolutionCache: the first result stored for a key wins.
  collections::SyncMap<ModuleResolutionCacheKey, ResolvedModulePtr, ModuleResolutionCacheKeyHash> moduleResolutionCache;
  // Go typeRefDirectiveResolutionCache: the last result stored for a key wins.
  collections::SyncMap<TypeRefDirectiveResolutionCacheKey, ResolvedTypeReferenceDirectivePtr,
                       TypeRefDirectiveResolutionCacheKeyHash>
      typeRefDirectiveResolutionCache;
  // Cached representations for `core.CompilerOptions.paths`, keyed by the path mappings themselves. This does not
  // handle other path patterns such as `typesVersions`.
  collections::SyncMap<std::shared_ptr<PathsMap>, std::shared_ptr<ParsedPatterns>> parsedPatternsForPaths;
};

DefaultResolver::DefaultResolver(std::shared_ptr<ResolutionData> data, ResolutionHost& host)
    : data_(std::move(data)),
      fs_(host.fs()),
      baseDirectory_(host.getCurrentDirectory()),
      caches_(std::make_unique<Caches>()) {
  TSPP_ASSERT(!baseDirectory_.empty(), "resolver must have a rooted base directory");
  TSPP_ASSERT(data_->packageJsonInfoCache->caseSensitivity() == fs_.caseSensitivity(),
              "package JSON cache and resolver must use the same case sensitivity");
}

DefaultResolver::~DefaultResolver() = default;

std::shared_ptr<DefaultResolver> newResolver(const ResolverOptions& opts) {
  return newResolutionData(opts)->newResolver(*opts.host);
}

std::shared_ptr<DefaultResolver> ResolutionData::newResolver(ResolutionHost& host) {
  return std::make_shared<DefaultResolver>(shared_from_this(), host);
}

namespace {

std::unique_ptr<Tracer> newTraceBuilder(const core::CompilerOptions& compilerOptions) {
  if (compilerOptions.traceResolution == core::Tristate::True) {
    return std::make_unique<Tracer>();
  }
  return nullptr;
}

std::vector<DiagAndArgs> getTraces(const std::unique_ptr<Tracer>& tracer) {
  if (tracer != nullptr) {
    return tracer->getTraces();
  }
  return {};
}

std::string joinTypeRoots(std::span<const tspath::RootedDirectoryPath> typeRoots, std::string_view separator) {
  std::string result;
  for (size_t i = 0; i < typeRoots.size(); ++i) {
    if (i > 0) {
      result += separator;
    }
    result += typeRoots[i].asString();
  }
  return result;
}

}  // namespace

packagejson::InfoCacheEntryPtr DefaultResolver::getPackageScopeForPath(const tspath::RootedDirectoryPath& directory) {
  ResolutionState state(std::string(), tspath::RootedDirectoryPath(), false, core::ModuleKind::None,
                        *data_->compilerOptions, *this, nullptr);
  return state.getPackageScopeForPath(directory);
}

ResolvedModulePtr DefaultResolver::resolvePackageDirectory(const std::string& moduleName,
                                                           const tspath::RootedFilePath& containingFile,
                                                           core::ModuleKind mode) {
  ResolutionState state(moduleName, containingFile.directory(), false, mode, *data_->compilerOptions, *this, nullptr);
  return state.resolvePackageDirectory();
}

namespace {

void Tracer::traceResolutionUsingProjectReference(const ResolvedProjectReference* redirectedReference) {
  if (redirectedReference != nullptr && redirectedReference->compilerOptions() != nullptr) {
    write(diagnostics::Using_compiler_options_of_project_reference_redirect_0,
          {redirectedReference->configName().asString()});
  }
}

}  // namespace

std::pair<ResolvedTypeReferenceDirectivePtr, std::vector<DiagAndArgs>> DefaultResolver::resolveTypeReferenceDirective(
    const std::string& typeReferenceDirectiveName, const tspath::RootedFilePath& containingFile,
    core::ModuleKind resolutionMode, const ResolvedProjectReference* redirectedReference) {
  tspath::RootedDirectoryPath containingDirectory = containingFile.directory();
  std::unique_ptr<Tracer> traceBuilder = newTraceBuilder(*data_->compilerOptions);

  bool fromInferredTypesContainingFile = containingFile.baseName() == inferredTypesContainingFile;

  TypeRefDirectiveResolutionCacheKey cacheKey{
      .containingDirectory = containingDirectory,
      .typeReferenceName = typeReferenceDirectiveName,
      .resolutionMode = resolutionMode,
      .redirectConfigName = getRedirectConfigName(redirectedReference),
      .fromInferredTypesContainingFile = fromInferredTypesContainingFile,
  };

  if (traceBuilder == nullptr) {
    if (std::optional<ResolvedTypeReferenceDirectivePtr> cached =
            caches_->typeRefDirectiveResolutionCache.load(cacheKey)) {
      return {*cached, {}};
    }
  }

  const std::shared_ptr<core::CompilerOptions>& compilerOptions =
      getCompilerOptionsWithRedirect(data_->compilerOptions, redirectedReference);

  auto [typeRoots, fromConfig] = core::getEffectiveTypeRoots(*compilerOptions, baseDirectory_);
  if (traceBuilder != nullptr) {
    traceBuilder->write(diagnostics::Resolving_type_reference_directive_0_containing_file_1_root_directory_2,
                        {typeReferenceDirectiveName, containingFile.asString(), joinTypeRoots(typeRoots, ",")});
    traceBuilder->traceResolutionUsingProjectReference(redirectedReference);
  }

  ResolutionState state(typeReferenceDirectiveName, containingDirectory, true /*isTypeReferenceDirective*/,
                        resolutionMode, *compilerOptions, *this, traceBuilder.get());
  ResolvedTypeReferenceDirectivePtr result =
      state.resolveTypeReferenceDirective(typeRoots, fromConfig, fromInferredTypesContainingFile);

  if (traceBuilder != nullptr) {
    traceBuilder->traceTypeReferenceDirectiveResult(typeReferenceDirectiveName, *result);
  }

  caches_->typeRefDirectiveResolutionCache.store(cacheKey, result);

  return {result, getTraces(traceBuilder)};
}

namespace {
ResolvedModulePtr tryResolveFromTypingsLocation(DefaultResolver& r, const std::string& moduleName,
                                                const tspath::RootedDirectoryPath& containingDirectory,
                                                const ResolvedModulePtr& originalResult, Tracer* traceBuilder);
}  // namespace

std::pair<ResolvedModulePtr, std::vector<DiagAndArgs>> DefaultResolver::resolveModuleName(
    const std::string& moduleName, const tspath::RootedFilePath& containingFile, core::ModuleKind resolutionMode,
    const ResolvedProjectReference* redirectedReference) {
  return resolveModuleName_(moduleName, containingFile.asPath(), containingFile.directory(), resolutionMode,
                            redirectedReference);
}

std::pair<ResolvedModulePtr, std::vector<DiagAndArgs>> DefaultResolver::resolveModuleName_(
    const std::string& moduleName, const tspath::RootedPath& containingFile,
    const tspath::RootedDirectoryPath& containingDirectory, core::ModuleKind resolutionMode,
    const ResolvedProjectReference* redirectedReference) {
  std::unique_ptr<Tracer> traceBuilder = newTraceBuilder(*data_->compilerOptions);

  ModuleResolutionCacheKey cacheKey{
      .containingDirectory = containingDirectory,
      .moduleName = moduleName,
      .resolutionMode = resolutionMode,
      .redirectConfigName = getRedirectConfigName(redirectedReference),
  };

  if (traceBuilder == nullptr) {
    if (std::optional<ResolvedModulePtr> cached = caches_->moduleResolutionCache.load(cacheKey)) {
      return {*cached, {}};
    }
  }

  const std::shared_ptr<core::CompilerOptions>& compilerOptions =
      getCompilerOptionsWithRedirect(data_->compilerOptions, redirectedReference);
  if (traceBuilder != nullptr) {
    traceBuilder->write(diagnostics::Resolving_module_0_from_1, {moduleName, containingFile.asString()});
    traceBuilder->traceResolutionUsingProjectReference(redirectedReference);
  }

  core::ModuleResolutionKind moduleResolution = core::getModuleResolutionKind(*compilerOptions);
  if (compilerOptions->moduleResolution != moduleResolution) {
    if (traceBuilder != nullptr) {
      traceBuilder->write(diagnostics::Module_resolution_kind_is_not_specified_using_0,
                          {std::string(core::toString(moduleResolution))});
    }
  } else {
    if (traceBuilder != nullptr) {
      traceBuilder->write(diagnostics::Explicitly_specified_module_resolution_kind_Colon_0,
                          {std::string(core::toString(moduleResolution))});
    }
  }

  ResolvedModulePtr result;
  switch (moduleResolution) {
    case core::ModuleResolutionKind::Node16:
    case core::ModuleResolutionKind::NodeNext:
    case core::ModuleResolutionKind::Bundler: {
      ResolutionState state(moduleName, containingDirectory, false /*isTypeReferenceDirective*/, resolutionMode,
                            *compilerOptions, *this, traceBuilder.get());
      result = state.resolveNodeLike();
      break;
    }
    default:
      core::fatal("Unexpected moduleResolution");
  }

  if (traceBuilder != nullptr) {
    if (result->isResolved()) {
      if (!result->packageId.name.empty()) {
        traceBuilder->write(diagnostics::Module_name_0_was_successfully_resolved_to_1_with_Package_ID_2,
                            {moduleName, result->resolvedFileName.asString(), result->packageId.toString()});
      } else {
        traceBuilder->write(diagnostics::Module_name_0_was_successfully_resolved_to_1,
                            {moduleName, result->resolvedFileName.asString()});
      }
    } else {
      traceBuilder->write(diagnostics::Module_name_0_was_not_resolved, {moduleName});
    }
  }

  ResolvedModulePtr finalResult =
      tryResolveFromTypingsLocation(*this, moduleName, containingDirectory, result, traceBuilder.get());
  caches_->moduleResolutionCache.loadOrStore(cacheKey, finalResult);

  return {finalResult, getTraces(traceBuilder)};
}

namespace {

ResolvedModulePtr tryResolveFromTypingsLocation(DefaultResolver& r, const std::string& moduleName,
                                                const tspath::RootedDirectoryPath& containingDirectory,
                                                const ResolvedModulePtr& originalResult, Tracer* traceBuilder) {
  const std::shared_ptr<ResolutionData>& data_ = r.data();
  if (data_->typingsLocation.empty() || tspath::isExternalModuleNameRelative(moduleName) ||
      (!originalResult->resolvedFileName.empty() &&
       tspath::extensionIsOneOf(originalResult->extension, tspath::supportedTSExtensionsWithJsonFlat))) {
    return originalResult;
  }

  ResolutionState state(moduleName, containingDirectory, false /*isTypeReferenceDirective*/,
                        core::ModuleKind::None /*resolutionMode*/, *data_->compilerOptions, r, traceBuilder);
  if (traceBuilder != nullptr) {
    traceBuilder->write(
        diagnostics::
            Auto_discovery_for_typings_is_enabled_in_project_0_Running_extra_resolution_pass_for_module_1_using_cache_location_2,
        {data_->projectName, moduleName, data_->typingsLocation.asString()});
  }
  ResolvedPtr globalResolved =
      state.loadModuleFromImmediateNodeModulesDirectory(Extensions::Declaration, data_->typingsLocation, false);
  if (globalResolved == nullptr) {
    return originalResult;
  }
  ResolvedModulePtr result = state.createResolvedModule(globalResolved, true);
  std::vector<ast::DiagnosticPtr> diagnostics = originalResult->resolutionDiagnostics;
  diagnostics.insert(diagnostics.end(), result->resolutionDiagnostics.begin(), result->resolutionDiagnostics.end());
  result->resolutionDiagnostics = std::move(diagnostics);
  return result;
}

}  // namespace

std::shared_ptr<ResolvedModule> DefaultResolver::resolveConfig(std::string_view moduleName,
                                                               const tspath::RootedFilePath& containingFile) {
  tspath::RootedDirectoryPath containingDirectory = containingFile.directory();
  ResolutionState state(std::string(moduleName), containingDirectory, false /*isTypeReferenceDirective*/,
                        core::ModuleKind::CommonJS, *data_->compilerOptions, *this, nullptr);
  state.isConfigLookup = true;
  state.extensions_ = Extensions::Json;
  return state.resolveNodeLike();
}

namespace {

void Tracer::traceTypeReferenceDirectiveResult(const std::string& typeReferenceDirectiveName,
                                               const ResolvedTypeReferenceDirective& result) {
  if (!result.isResolved()) {
    write(diagnostics::Type_reference_directive_0_was_not_resolved, {typeReferenceDirectiveName});
  } else if (!result.packageId.name.empty()) {
    write(diagnostics::Type_reference_directive_0_was_successfully_resolved_to_1_with_Package_ID_2_primary_Colon_3,
          {typeReferenceDirectiveName, result.resolvedFileName.asString(), result.packageId.toString(),
           boolText(result.primary)});
  } else {
    write(diagnostics::Type_reference_directive_0_was_successfully_resolved_to_1_primary_Colon_2,
          {typeReferenceDirectiveName, result.resolvedFileName.asString(), boolText(result.primary)});
  }
}

ResolvedTypeReferenceDirectivePtr ResolutionState::resolveTypeReferenceDirective(
    std::span<const tspath::RootedDirectoryPath> typeRoots, bool fromConfig, bool fromInferredTypesContainingFile) {
  // Primary lookup
  if (!typeRoots.empty()) {
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Resolving_with_primary_search_path_0, {joinTypeRoots(typeRoots, ", ")});
    }
    for (const tspath::RootedDirectoryPath& typeRoot : typeRoots) {
      ResolutionCandidate candidate = getCandidateFromTypeRoot(typeRoot);
      bool directoryExists = resolver_.fs().directoryExists(typeRoot);
      if (!directoryExists) {
        if (tracer_ != nullptr) {
          tracer_->write(diagnostics::Directory_0_does_not_exist_skipping_all_lookups_in_it, {typeRoot.asString()});
        }
        continue;
      }
      if (fromConfig) {
        // Custom typeRoots resolve as file or directory just like we do modules
        if (!candidate.hasTrailingDirectorySeparator()) {
          if (ResolvedPtr resolvedFromFile = loadModuleFromFile(Extensions::Declaration, candidate);
              !shouldContinueSearching(resolvedFromFile)) {
            tspath::RootedDirectoryPath packageDirectoryPath = nodeModulePackageRootForFile(resolvedFromFile->path);
            if (!packageDirectoryPath.empty()) {
              resolvedFromFile->packageId =
                  getPackageId(resolvedFromFile->path, getPackageJsonInfo(packageDirectory(packageDirectoryPath)));
            }
            return createResolvedTypeReferenceDirective(resolvedFromFile, true /*primary*/);
          }
        }
      }
      if (ResolvedPtr resolvedFromDirectory =
              loadNodeModuleFromDirectory(Extensions::Declaration, candidate, true /*considerPackageJson*/);
          !shouldContinueSearching(resolvedFromDirectory)) {
        return createResolvedTypeReferenceDirective(resolvedFromDirectory, true /*primary*/);
      }
    }
  } else if (tracer_ != nullptr) {
    tracer_->write(diagnostics::Root_directory_cannot_be_determined_skipping_primary_search_paths);
  }

  // Secondary lookup
  ResolvedPtr resolved;
  if (!fromConfig || !fromInferredTypesContainingFile) {
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Looking_up_in_node_modules_folder_initial_location_0, {containingDirectoryPath()});
    }
    if (!tspath::isExternalModuleNameRelative(name_)) {
      resolved = loadModuleFromNearestNodeModulesDirectory(false /*typesScopeOnly*/);
    } else {
      ResolutionCandidate candidate = normalizePathForCJSResolution(containingDirectory_, name_);
      resolved = nodeLoadModuleByRelativeName(Extensions::Declaration, candidate, true /*considerPackageJson*/);
    }
  } else if (tracer_ != nullptr) {
    tracer_->write(
        diagnostics::
            Resolving_type_reference_directive_for_program_that_specifies_custom_typeRoots_skipping_lookup_in_node_modules_folder);
  }
  return createResolvedTypeReferenceDirective(resolved, false /*primary*/);
}

}  // namespace

namespace {

ResolutionCandidate ResolutionState::getCandidateFromTypeRoot(const tspath::RootedDirectoryPath& typeRoot) {
  std::string nameForLookup = name_;
  if (typeRoot.baseName() == "@types" && typeRoot.asPath().directory().baseName() == "node_modules") {
    nameForLookup = mangleScopedPackageNameTraced(name_);
  }
  return resolutionCandidateFromDirectoryPath(typeRoot, nameForLookup);
}

std::string ResolutionState::mangleScopedPackageNameTraced(std::string_view name) {
  std::string mangled = mangleScopedPackageName(name);
  if (tracer_ != nullptr && mangled != name) {
    tracer_->write(diagnostics::Scoped_package_detected_looking_in_0, {mangled});
  }
  return mangled;
}

// resolveFromTypeRoot tries to resolve a module name from the configured typeRoots. This is used as a fallback after
// node_modules resolution fails, for declaration file lookups. Returns nil if typeRoots is not configured or if no
// matching module is found in any typeRoot directory.
ResolvedPtr ResolutionState::resolveFromTypeRoot() {
  if (compilerOptions_.typeRoots.isNil()) {
    return nullptr;
  }
  for (const tspath::RootedDirectoryPath& typeRoot : compilerOptions_.typeRoots) {
    ResolutionCandidate candidate = getCandidateFromTypeRoot(typeRoot);
    bool directoryExists = resolver_.fs().directoryExists(typeRoot);
    if (!directoryExists) {
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::Directory_0_does_not_exist_skipping_all_lookups_in_it, {typeRoot.asString()});
      }
      continue;
    }
    if (!candidate.hasTrailingDirectorySeparator()) {
      if (ResolvedPtr resolvedFromFile = loadModuleFromFile(Extensions::Declaration, candidate);
          !shouldContinueSearching(resolvedFromFile)) {
        tspath::RootedDirectoryPath packageDirectoryPath = nodeModulePackageRootForFile(resolvedFromFile->path);
        if (!packageDirectoryPath.empty()) {
          resolvedFromFile->packageId =
              getPackageId(resolvedFromFile->path, getPackageJsonInfo(packageDirectory(packageDirectoryPath)));
        }
        return resolvedFromFile;
      }
    }
    if (ResolvedPtr resolved = loadNodeModuleFromDirectory(Extensions::Declaration, candidate, true);
        !shouldContinueSearching(resolved)) {
      return resolved;
    }
  }
  return nullptr;
}

packagejson::InfoCacheEntryPtr ResolutionState::getPackageScopeForPath(const tspath::RootedDirectoryPath& directory) {
  // Go packagejson.ForEachAncestorDirectoryStoppingAtGlobalCache.
  packagejson::PackageDirectory current = resolver_.data()->packageJsonInfoCache->packageDirectory(directory);
  for (;;) {
    packagejson::InfoCacheEntryPtr result = getPackageJsonInfo(current);
    bool stop = result != nullptr;
    if (stop || current.asDirectoryPath() == resolver_.data()->typingsLocation) {
      return result;
    }
    packagejson::PackageDirectory parent = current.parent();
    if (parent == current) {
      return nullptr;
    }
    current = std::move(parent);
  }
}

std::shared_ptr<ResolvedModule> ResolutionState::resolveNodeLike() {
  if (tracer_ != nullptr) {
    std::string conditions;
    for (size_t i = 0; i < conditions_.size(); ++i) {
      if (i > 0) {
        conditions += ", ";
      }
      conditions += "'" + conditions_[i] + "'";
    }
    tracer_->write(diagnostics::Resolving_in_0_mode_with_conditions_1, {esmMode_ ? "ESM" : "CJS", conditions});
  }
  std::shared_ptr<ResolvedModule> result = resolveNodeLikeWorker();
  if (resolvedPackageDirectory_ && !isConfigLookup && core::hasFlag(features_, NodeResolutionFeatures::Exports) &&
      core::hasFlag(extensions_, Extensions::TypeScript | Extensions::Declaration) &&
      !tspath::isExternalModuleNameRelative(name_) && result->isResolved() && result->isExternalLibraryImport &&
      !extensionIsOk(Extensions::TypeScript | Extensions::Declaration, result->extension) &&
      std::find(conditions_.begin(), conditions_.end(), "import") != conditions_.end()) {
    if (tracer_ != nullptr) {
      tracer_->write(
          diagnostics::
              Resolution_of_non_relative_name_failed_trying_with_modern_Node_resolution_features_disabled_to_see_if_npm_library_needs_configuration_update);
    }
    features_ = features_ & ~NodeResolutionFeatures::Exports;
    extensions_ = extensions_ & (Extensions::TypeScript | Extensions::Declaration);
    size_t diagnosticsCount = diagnostics_.size();
    if (std::shared_ptr<ResolvedModule> diagnosticResult = resolveNodeLikeWorker();
        diagnosticResult->isResolved() && diagnosticResult->isExternalLibraryImport) {
      result->alternateResult = diagnosticResult->resolvedFileName;
    }
    diagnostics_.resize(diagnosticsCount);
  }
  return result;
}

std::shared_ptr<ResolvedModule> ResolutionState::resolveNodeLikeWorker() {
  if (ResolvedPtr resolved = tryLoadModuleUsingOptionalResolutionSettings(); !shouldContinueSearching(resolved)) {
    return createResolvedModuleHandlingSymlink(resolved);
  }
  if (!tspath::isExternalModuleNameRelative(name_)) {
    if (core::hasFlag(features_, NodeResolutionFeatures::Imports) && name_.starts_with("#")) {
      if (ResolvedPtr resolved = loadModuleFromImports(); !shouldContinueSearching(resolved)) {
        return createResolvedModuleHandlingSymlink(resolved);
      }
    }
    if (core::hasFlag(features_, NodeResolutionFeatures::SelfName)) {
      if (ResolvedPtr resolved = loadModuleFromSelfNameReference(); !shouldContinueSearching(resolved)) {
        return createResolvedModuleHandlingSymlink(resolved);
      }
    }
    if (name_.find(':') != std::string::npos) {
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::Skipping_module_0_that_looks_like_an_absolute_URI_target_file_types_Colon_1,
                       {name_, toString(extensions_)});
      }
      return createResolvedModule(nullptr, false);
    }
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Loading_module_0_from_node_modules_folder_target_file_types_Colon_1,
                     {name_, toString(extensions_)});
    }
    if (ResolvedPtr resolved = loadModuleFromNearestNodeModulesDirectory(false /*typesScopeOnly*/);
        !shouldContinueSearching(resolved)) {
      return createResolvedModuleHandlingSymlink(resolved);
    }
    if (core::hasFlag(extensions_, Extensions::Declaration)) {
      if (ResolvedPtr resolved = resolveFromTypeRoot(); !shouldContinueSearching(resolved)) {
        return createResolvedModuleHandlingSymlink(resolved);
      }
    }
  } else {
    ResolutionCandidate candidate = normalizePathForCJSResolution(containingDirectory_, name_);
    ResolvedPtr resolved = nodeLoadModuleByRelativeName(extensions_, candidate, true);
    return createResolvedModule(
        resolved, resolved != nullptr && resolved->path.containsLowercaseDirectorySequence("/node_modules/"));
  }
  return createResolvedModule(nullptr, false);
}

ResolvedPtr ResolutionState::loadModuleFromSelfNameReference() {
  packagejson::InfoCacheEntryPtr scope = getPackageScopeForPath(containingDirectory_);
  if (!packagejson::exists(scope) || scope->contents->fields.exports.isFalsy()) {
    // !!! falsy check seems wrong?
    return continueSearching();
  }
  const std::string* name = scope->contents->fields.name.getValue();
  if (name == nullptr) {
    return continueSearching();
  }
  std::vector<std::string> parts = tspath::getPathComponents(name_);
  std::vector<std::string> nameParts = tspath::getPathComponents(*name);
  if (parts.size() < nameParts.size() || !std::equal(nameParts.begin(), nameParts.end(), parts.begin())) {
    return continueSearching();
  }
  std::string subpath;
  if (parts.size() > nameParts.size()) {
    // Go tspath.CombinePaths(".", trailingParts...)
    subpath = ".";
    for (size_t i = nameParts.size(); i < parts.size(); ++i) {
      subpath = tspath::combinePaths(subpath, parts[i]);
    }
  } else {
    subpath = ".";
  }
  // Maybe TODO: splitting extensions_ into two priorities should be unnecessary, except
  // https://github.com/microsoft/TypeScript/issues/50762 makes the behavior different. As long as that bug exists, we
  // need to do two passes here in self-name loading in order to be consistent with (non-self) library-name loading in
  // `loadModuleFromNearestNodeModulesDirectoryWorker`, which uses two passes in order to prioritize `@types` packages
  // higher up the directory tree over untyped implementation packages. See the selfNameModuleAugmentation.ts test for
  // why this matters.
  //
  // However, there's an exception. If the user has `allowJs` and `declaration`, we need to ensure that self-name
  // imports of their own package can resolve back to their input JS files via `tryLoadInputFileForPath` at a higher
  // priority than their output declaration files, so we need to do a single pass with all extensions_ for that case.
  if (core::getAllowJS(compilerOptions_) &&
      !containingDirectory_.containsLowercaseDirectorySequence("/node_modules/")) {
    return loadModuleFromExports(scope, extensions_, subpath);
  }
  Extensions priorityExtensions = extensions_ & (Extensions::TypeScript | Extensions::Declaration);
  Extensions secondaryExtensions = extensions_ & ~(Extensions::TypeScript | Extensions::Declaration);
  if (ResolvedPtr resolved = loadModuleFromExports(scope, priorityExtensions, subpath);
      !shouldContinueSearching(resolved)) {
    return resolved;
  }
  return loadModuleFromExports(scope, secondaryExtensions, subpath);
}

ResolvedPtr ResolutionState::loadModuleFromImports() {
  if (name_ == "#" ||
      (name_.starts_with("#/") && !core::hasFlag(features_, NodeResolutionFeatures::ImportsPatternRoot))) {
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Invalid_import_specifier_0_has_no_possible_resolutions, {name_});
    }
    return continueSearching();
  }
  const tspath::RootedDirectoryPath& directoryPath = containingDirectory_;
  packagejson::InfoCacheEntryPtr scope = getPackageScopeForPath(directoryPath);
  if (!packagejson::exists(scope)) {
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Directory_0_has_no_containing_package_json_scope_Imports_will_not_resolve,
                     {directoryPath.asString()});
    }
    return continueSearching();
  }
  if (scope->contents->fields.imports.type != packagejson::JSONValueType::Object) {
    // !!! Old compiler only checks for undefined, but then assumes `imports` is an object if present. Maybe should
    // have a new diagnostic for imports of an invalid type. Also, array should be handled?
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::X_package_json_scope_0_has_no_imports_defined, {scope->packageDirectory.toString()});
    }
    return continueSearching();
  }
  if (ResolvedPtr result =
          loadModuleFromExportsOrImports(extensions_, name_, scope->contents->fields.imports.asObject(), scope, true);
      !shouldContinueSearching(result)) {
    return result;
  }
  if (tracer_ != nullptr) {
    tracer_->write(diagnostics::Import_specifier_0_does_not_exist_in_package_json_scope_at_path_1,
                   {name_, scope->packageDirectory.toString()});
  }
  return continueSearching();
}

ResolvedPtr ResolutionState::loadModuleFromExports(const packagejson::InfoCacheEntryPtr& packageInfo, Extensions ext,
                                                   const std::string& subpath) {
  // !!! This is ported exactly, but the falsy check seems wrong
  if (!packagejson::exists(packageInfo) || packageInfo->contents->fields.exports.isFalsy()) {
    return continueSearching();
  }
  const packagejson::ExportsOrImports& exports = packageInfo->contents->fields.exports;
  if (subpath == ".") {
    const packagejson::ExportsOrImports* mainExport = nullptr;
    switch (exports.type) {
      case packagejson::JSONValueType::String:
      case packagejson::JSONValueType::Array:
        mainExport = &exports;
        break;
      case packagejson::JSONValueType::Object:
        if (exports.isConditions()) {
          mainExport = &exports;
        } else if (const packagejson::JSONValue* dot = exports.asObject().get(".")) {
          mainExport = dot;
        }
        break;
      default:
        break;
    }
    if (mainExport != nullptr && mainExport->type != packagejson::JSONValueType::NotPresent) {
      return loadModuleFromTargetExportOrImport(ext, subpath, packageInfo, false /*isImports*/, *mainExport, "",
                                                false /*isPattern*/, ".");
    }
  } else if (exports.type == packagejson::JSONValueType::Object && exports.isSubpaths()) {
    if (ResolvedPtr result = loadModuleFromExportsOrImports(ext, subpath, exports.asObject(), packageInfo, false);
        !shouldContinueSearching(result)) {
      return result;
    }
  }
  if (tracer_ != nullptr) {
    tracer_->write(diagnostics::Export_specifier_0_does_not_exist_in_package_json_scope_at_path_1,
                   {subpath, packageInfo->packageDirectory.toString()});
  }
  return continueSearching();
}

ResolvedPtr ResolutionState::loadModuleFromExportsOrImports(Extensions extensions, const std::string& moduleName,
                                                            const packagejson::JSONObject& lookupTable,
                                                            const packagejson::InfoCacheEntryPtr& scope,
                                                            bool isImports) {
  if (!moduleName.ends_with("/") && moduleName.find('*') == std::string::npos) {
    if (const packagejson::JSONValue* target = lookupTable.get(moduleName)) {
      return loadModuleFromTargetExportOrImport(extensions, moduleName, scope, isImports, *target, "",
                                                false /*isPattern*/, moduleName);
    }
  }
  std::vector<std::string> expandingKeys;
  expandingKeys.reserve(lookupTable.size());
  for (const std::string& key : lookupTable.keys()) {
    if (std::count(key.begin(), key.end(), '*') == 1 || key.ends_with("/")) {
      expandingKeys.push_back(key);
    }
  }
  std::sort(expandingKeys.begin(), expandingKeys.end(),
            [](const std::string& a, const std::string& b) { return comparePatternKeys(a, b) < 0; });
  for (const std::string& potentialTarget : expandingKeys) {
    if (core::hasFlag(features_, NodeResolutionFeatures::ExportsPatternTrailers) &&
        matchesPatternWithTrailer(potentialTarget, moduleName)) {
      const packagejson::JSONValue& target = lookupTable.valueAt(potentialTarget);
      size_t starPos = potentialTarget.find('*');
      std::string subpath =
          moduleName.substr(starPos, moduleName.size() - (potentialTarget.size() - 1 - starPos) - starPos);
      return loadModuleFromTargetExportOrImport(extensions, moduleName, scope, isImports, target, subpath, true,
                                                potentialTarget);
    }
    if (potentialTarget.ends_with("*") &&
        moduleName.starts_with(std::string_view(potentialTarget).substr(0, potentialTarget.size() - 1))) {
      const packagejson::JSONValue& target = lookupTable.valueAt(potentialTarget);
      std::string subpath = moduleName.substr(potentialTarget.size() - 1);
      return loadModuleFromTargetExportOrImport(extensions, moduleName, scope, isImports, target, subpath, true,
                                                potentialTarget);
    }
    if (moduleName.starts_with(potentialTarget)) {
      const packagejson::JSONValue& target = lookupTable.valueAt(potentialTarget);
      std::string subpath = moduleName.substr(potentialTarget.size());
      return loadModuleFromTargetExportOrImport(extensions, moduleName, scope, isImports, target, subpath, false,
                                                potentialTarget);
    }
  }
  return continueSearching();
}

// Go strings.ReplaceAll(s, old, replacement).
std::string replaceAll(std::string_view s, char old, std::string_view replacement) {
  std::string result;
  for (char c : s) {
    if (c == old) {
      result += replacement;
    } else {
      result.push_back(c);
    }
  }
  return result;
}

ResolvedPtr ResolutionState::loadModuleFromTargetExportOrImport(
    Extensions extensions, const std::string& moduleName, const packagejson::InfoCacheEntryPtr& scope, bool isImports,
    const packagejson::ExportsOrImports& target, const std::string& subpath, bool isPattern, const std::string& key) {
  std::string scopeName = scope->packageDirectory.toString();
  switch (target.type) {
    case packagejson::JSONValueType::String: {
      const std::string& targetString = target.asString();
      if (!isPattern && !subpath.empty() && !targetString.ends_with("/")) {
        if (tracer_ != nullptr) {
          tracer_->write(diagnostics::X_package_json_scope_0_has_invalid_type_for_target_of_specifier_1,
                         {scopeName, moduleName});
        }
        return continueSearching();
      }
      if (!targetString.starts_with("./")) {
        if (isImports && !targetString.starts_with("../") && !targetString.starts_with("/") &&
            !tspath::isRootedDiskPath(targetString)) {
          std::string combinedLookup = targetString + subpath;
          if (isPattern) {
            combinedLookup = replaceAll(targetString, '*', subpath);
          }
          std::string scopeContainingDirectory =
              tspath::ensureTrailingDirectorySeparator(scope->packageDirectory.asDirectoryPath().asString());
          if (tracer_ != nullptr) {
            tracer_->write(diagnostics::Using_0_subpath_1_with_target_2, {"imports", key, combinedLookup});
            tracer_->write(diagnostics::Resolving_module_0_from_1, {combinedLookup, scopeContainingDirectory});
          }
          std::string savedName = name_;
          tspath::RootedDirectoryPath savedContainingDirectory = containingDirectory_;
          bool savedHasTrailingSeparator = containingDirectoryHasTrailingSeparator_;
          name_ = combinedLookup;
          containingDirectory_ = scope->packageDirectory.asDirectoryPath();
          containingDirectoryHasTrailingSeparator_ = true;
          std::shared_ptr<ResolvedModule> result = resolveNodeLike();
          name_ = std::move(savedName);
          containingDirectory_ = std::move(savedContainingDirectory);
          containingDirectoryHasTrailingSeparator_ = savedHasTrailingSeparator;
          if (result->isResolved()) {
            auto r = std::make_shared<Resolved>();
            r->path = result->resolvedFileName;
            r->extension = result->extension;
            r->packageId = result->packageId;
            r->originalPath = result->originalPath;
            r->resolvedUsingTsExtension = result->resolvedUsingTsExtension;
            return r;
          }
          return continueSearching();
        }
        if (tracer_ != nullptr) {
          tracer_->write(diagnostics::X_package_json_scope_0_has_invalid_type_for_target_of_specifier_1,
                         {scopeName, moduleName});
        }
        return continueSearching();
      }
      std::vector<std::string> parts = tspath::getPathComponents(targetString);
      if (tspath::pathIsRelative(targetString)) {
        parts.erase(parts.begin());
      }
      auto containsInvalid = [](auto begin, auto end) {
        return std::any_of(
            begin, end, [](const std::string& part) { return part == ".." || part == "." || part == "node_modules"; });
      };
      if (containsInvalid(parts.begin() + 1, parts.end())) {
        if (tracer_ != nullptr) {
          tracer_->write(diagnostics::X_package_json_scope_0_has_invalid_type_for_target_of_specifier_1,
                         {scopeName, moduleName});
        }
        return continueSearching();
      }
      // TODO: Assert that `resolvedTarget` is actually within the package directory? That's what the spec says....
      // but I'm not sure we need to be in the business of validating everyone's import and export map correctness.
      std::vector<std::string> subpathParts = tspath::getPathComponents(subpath);
      if (containsInvalid(subpathParts.begin(), subpathParts.end())) {
        if (tracer_ != nullptr) {
          tracer_->write(diagnostics::X_package_json_scope_0_has_invalid_type_for_target_of_specifier_1,
                         {scopeName, moduleName});
        }
        return continueSearching();
      }
      std::string targetPath = isPattern ? replaceAll(targetString, '*', subpath) : targetString + subpath;
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::Using_0_subpath_1_with_target_2,
                       {isImports ? "imports" : "exports", key, targetPath});
      }
      ResolutionCandidate finalPath =
          resolutionCandidateFromDirectoryPath(scope->packageDirectory.asDirectoryPath(), targetPath);
      if (ResolvedPtr inputLink = tryLoadInputFileForPath(
              finalPath, subpath, scope->packageDirectory.resolveFile("package.json"), isImports);
          !shouldContinueSearching(inputLink)) {
        inputLink->packageId = getPackageId(inputLink->path, scope);
        return inputLink;
      }
      if (ResolvedPtr result = loadFileNameFromPackageJSONField(extensions, finalPath, targetString);
          !shouldContinueSearching(result)) {
        result->packageId = getPackageId(result->path, scope);
        return result;
      }
      return continueSearching();
    }
    case packagejson::JSONValueType::Object: {
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::Entering_conditional_exports);
      }
      const packagejson::JSONObject& object = target.asObject();
      for (const std::string& condition : object.keys()) {
        if (conditionMatches(condition)) {
          if (tracer_ != nullptr) {
            tracer_->write(diagnostics::Matched_0_condition_1, {isImports ? "imports" : "exports", condition});
          }
          const packagejson::JSONValue& subTarget = object.valueAt(condition);
          if (ResolvedPtr result = loadModuleFromTargetExportOrImport(extensions, moduleName, scope, isImports,
                                                                      subTarget, subpath, isPattern, key);
              !shouldContinueSearching(result)) {
            if (result->isResolved() && tracer_ != nullptr) {
              tracer_->write(diagnostics::Resolved_under_condition_0, {condition});
            }
            if (tracer_ != nullptr) {
              tracer_->write(diagnostics::Exiting_conditional_exports);
            }
            return result;
          }
          if (tracer_ != nullptr) {
            tracer_->write(diagnostics::Failed_to_resolve_under_condition_0, {condition});
          }
        } else if (tracer_ != nullptr) {
          tracer_->write(diagnostics::Saw_non_matching_condition_0, {condition});
        }
      }
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::Exiting_conditional_exports);
      }
      return continueSearching();
    }
    case packagejson::JSONValueType::Array:
      if (target.asArray().empty()) {
        if (tracer_ != nullptr) {
          tracer_->write(diagnostics::X_package_json_scope_0_has_invalid_type_for_target_of_specifier_1,
                         {scopeName, moduleName});
        }
        return continueSearching();
      }
      for (const packagejson::JSONValue& elem : target.asArray()) {
        if (ResolvedPtr result = loadModuleFromTargetExportOrImport(extensions, moduleName, scope, isImports, elem,
                                                                    subpath, isPattern, key);
            !shouldContinueSearching(result)) {
          return result;
        }
      }
      break;
    case packagejson::JSONValueType::Null:
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::X_package_json_scope_0_explicitly_maps_specifier_1_to_null,
                       {scopeName, moduleName});
      }
      return unresolved();
    default:
      break;
  }
  if (tracer_ != nullptr) {
    tracer_->write(diagnostics::X_package_json_scope_0_has_invalid_type_for_target_of_specifier_1,
                   {scopeName, moduleName});
  }
  return continueSearching();
}

ResolvedPtr ResolutionState::tryLoadInputFileForPath(const ResolutionCandidate& finalCandidate,
                                                     const std::string& entry,
                                                     const tspath::RootedFilePath& packagePath, bool isImports) {
  if (finalCandidate.directoryOnly) {
    return continueSearching();
  }
  tspath::RootedFilePath finalFileName = tspath::rootedFilePathFromPath(finalCandidate.path);
  tspath::CaseSensitivity caseSensitivity = resolver_.fs().caseSensitivity();
  // Replace any references to outputs for files in the program with the input files to support package self-names
  // used with outDir
  if (!isConfigLookup && (!compilerOptions_.declarationDir.empty() || !compilerOptions_.outDir.empty()) &&
      !finalFileName.containsLowercaseDirectorySequence("/node_modules/") &&
      (compilerOptions_.configFilePath.empty() ||
       caseSensitivity.containsFilePath(packagePath.directory(), compilerOptions_.configFilePath))) {
    // Note: this differs from Strada's tryLoadInputFileForPath in that it does not attempt to perform "guesses",
    // instead requring a clear root indicator.
    tspath::RootedDirectoryPath rootDir;
    if (!compilerOptions_.rootDir.empty()) {
      // A `rootDir` compiler option strongly indicates the root location
      rootDir = compilerOptions_.rootDir;
    } else if (!compilerOptions_.configFilePath.empty()) {
      // When no explicit rootDir is set, treat the config file's directory as the project root, which establishes the
      // common source directory, so no other locations need to be checked.
      rootDir = compilerOptions_.configFilePath.directory();
    } else {
      diagnostics_.push_back(ast::newDiagnostic(
          nullptr, core::TextRange(),
          isImports
              ? diagnostics::
                    The_project_root_is_ambiguous_but_is_required_to_resolve_import_map_entry_0_in_file_1_Supply_the_rootDir_compiler_option_to_disambiguate
              : diagnostics::
                    The_project_root_is_ambiguous_but_is_required_to_resolve_export_map_entry_0_in_file_1_Supply_the_rootDir_compiler_option_to_disambiguate,
          // replace empty string with `.` - the reverse of the operation done when entries are built - so main
          // entrypoint errors don't look weird
          {entry.empty() ? "." : entry, packagePath.asString()}));
      return unresolved();
    }
    for (const tspath::RootedDirectoryPath& candidateDir : getOutputDirectories()) {
      tspath::RelativePath pathFragment;
      if (caseSensitivity.relativeFilePathFromDirectory(candidateDir, finalFileName, pathFragment)) {
        // The matched export is looking up something in either the out declaration or js dir, now map the written
        // path back into the source dir and source extension
        tspath::RootedFilePath possibleInputBase = rootDir.resolveRelativeFile(pathFragment);
        for (std::string_view ext :
             {tspath::extensionMjs, tspath::extensionCjs, tspath::extensionJs, tspath::extensionJson,
              tspath::extensionDmts, tspath::extensionDcts, tspath::extensionDts}) {
          if (possibleInputBase.extensionIs(ext)) {
            for (const std::string& possibleExt : possibleInputBase.possibleOriginalInputExtensions()) {
              if (!extensionIsOk(extensions_, possibleExt)) {
                continue;
              }
              tspath::RootedFilePath possibleInputWithInputExtension = possibleInputBase.changeExtension(possibleExt);
              if (resolver_.fs().fileExists(possibleInputWithInputExtension)) {
                ResolvedPtr resolved = loadFileNameFromPackageJSONField(
                    extensions_, resolutionCandidateFromFileName(possibleInputWithInputExtension), "");
                if (!shouldContinueSearching(resolved)) {
                  return resolved;
                }
              }
            }
          }
        }
      }
    }
  }
  return continueSearching();
}

std::vector<tspath::RootedDirectoryPath> ResolutionState::getOutputDirectories() {
  std::vector<tspath::RootedDirectoryPath> candidateDirectories;
  if (!compilerOptions_.declarationDir.empty()) {
    candidateDirectories.push_back(compilerOptions_.declarationDir);
  }
  if (!compilerOptions_.outDir.empty() && compilerOptions_.outDir != compilerOptions_.declarationDir) {
    candidateDirectories.push_back(compilerOptions_.outDir);
  }
  return candidateDirectories;
}

ResolvedModulePtr ResolutionState::resolvePackageDirectory() {
  if (tspath::isExternalModuleNameRelative(name_)) {
    auto directory = containingDirectory_.resolveDirectory(name_);
    if (!resolver_.fs().directoryExists(directory)) return {};
    auto [original, path] = getOriginalAndResolvedFileName(tspath::rootedFilePathFromPath(directory.asPath()));
    auto result = std::make_shared<Resolved>();
    result->path = path;
    result->originalPath = original;
    return createResolvedModuleHandlingSymlink(result);
  }
  resolvePackageDirectoryOnly_ = true;
  auto resolved = loadModuleFromNearestNodeModulesDirectory(false);
  return resolved && resolved->isResolved() ? createResolvedModuleHandlingSymlink(resolved) : nullptr;
}

ResolvedPtr ResolutionState::loadModuleFromNearestNodeModulesDirectory(bool typesScopeOnly) {
  core::ModuleKind mode = core::ModuleKind::CommonJS;
  if (esmMode_ || conditionMatches("import")) {
    mode = core::ModuleKind::ESNext;
  }
  // Do (up to) two passes through node_modules:
  //   1. For each ancestor node_modules directory, try to find:
  //      i.  TS/DTS files in the implementation package
  //      ii. DTS files in the @types package
  //   2. For each ancestor node_modules directory, try to find:
  //      i.  JS files in the implementation package
  Extensions priorityExtensions = extensions_ & (Extensions::TypeScript | Extensions::Declaration);
  Extensions secondaryExtensions = extensions_ & ~(Extensions::TypeScript | Extensions::Declaration);
  // (1)
  if (priorityExtensions != Extensions::None) {
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Searching_all_ancestor_node_modules_directories_for_preferred_extensions_Colon_0,
                     {toString(priorityExtensions)});
    }
    if (ResolvedPtr result = loadModuleFromNearestNodeModulesDirectoryWorker(priorityExtensions, mode, typesScopeOnly);
        !shouldContinueSearching(result)) {
      return result;
    }
  }
  // (2)
  if (secondaryExtensions != Extensions::None && !typesScopeOnly) {
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Searching_all_ancestor_node_modules_directories_for_fallback_extensions_Colon_0,
                     {toString(secondaryExtensions)});
    }
    return loadModuleFromNearestNodeModulesDirectoryWorker(secondaryExtensions, mode, typesScopeOnly);
  }
  return continueSearching();
}

ResolvedPtr ResolutionState::loadModuleFromNearestNodeModulesDirectoryWorker(Extensions ext, core::ModuleKind mode,
                                                                             bool typesScopeOnly) {
  (void)mode;
  tspath::RootedDirectoryPath directory = containingDirectory_;
  for (;;) {
    // !!! stop at global cache
    if (directory.asPath().baseName() != "node_modules") {
      ResolvedPtr result = loadModuleFromImmediateNodeModulesDirectory(ext, directory, typesScopeOnly);
      if (!shouldContinueSearching(result)) {
        return result;
      }
    }
    tspath::RootedDirectoryPath parent(tspath::getDirectoryPathFromNormalized(directory.asString()));
    if (parent == directory) {
      return nullptr;
    }
    directory = std::move(parent);
  }
}

ResolvedPtr ResolutionState::loadModuleFromImmediateNodeModulesDirectory(Extensions extensions,
                                                                         const tspath::RootedDirectoryPath& directory,
                                                                         bool typesScopeOnly) {
  tspath::RootedDirectoryPath nodeModulesFolder = directory.resolveDirectory("node_modules");
  if (!resolver_.fs().directoryExists(nodeModulesFolder)) {
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Directory_0_does_not_exist_skipping_all_lookups_in_it,
                     {nodeModulesFolder.asString()});
    }
    return continueSearching();
  }
  if (!typesScopeOnly) {
    if (ResolvedPtr packageResult = loadModuleFromSpecificNodeModulesDirectory(extensions, name_, nodeModulesFolder);
        !shouldContinueSearching(packageResult)) {
      return packageResult;
    }
  }
  if (core::hasFlag(extensions, Extensions::Declaration)) {
    tspath::RootedDirectoryPath nodeModulesAtTypes = nodeModulesFolder.resolveDirectory("@types");
    if (!resolver_.fs().directoryExists(nodeModulesAtTypes)) {
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::Directory_0_does_not_exist_skipping_all_lookups_in_it,
                       {nodeModulesAtTypes.asString()});
      }
      return continueSearching();
    }
    return loadModuleFromSpecificNodeModulesDirectory(Extensions::Declaration, mangleScopedPackageNameTraced(name_),
                                                      nodeModulesAtTypes);
  }
  return continueSearching();
}

ResolvedPtr ResolutionState::loadModuleFromSpecificNodeModulesDirectory(
    Extensions ext, const std::string& moduleName, const tspath::RootedDirectoryPath& nodeModulesDirectory) {
  // Strip any trailing directory separator so that imports like `pkg/` and `pkg` produce identical `candidate` and
  // `packageDirectory` strings. Otherwise the `package.json` info cache (which is keyed by normalized path but stores
  // the caller's `PackageDirectory` verbatim) can hand back, under concurrent inserts, an entry whose
  // `PackageDirectory` doesn't match `candidate`, causing `loadNodeModuleFromDirectoryWorker`'s
  // `ComparePaths(candidate, ...)` check to fail and skip loading the package's `main`/`types` entry.
  // https://github.com/microsoft/TypeScript/tsc/issues/3526
  ResolutionCandidate candidate = resolutionCandidateFromDirectoryPath(nodeModulesDirectory, moduleName);
  tspath::RootedDirectoryPath candidateDirectory = candidate.asDirectoryPath();
  auto [packageName, rest] = parsePackageName(moduleName);
  tspath::RootedDirectoryPath packageDirectoryPath;
  if (packageName.empty()) {
    packageDirectoryPath = candidateDirectory;
  } else {
    packageDirectoryPath =
        nodeModulesDirectory.resolveDirectory(pathForDynamicResolution(nodeModulesDirectory, packageName, true));
  }
  if (resolvePackageDirectoryOnly_) {
    if (resolver_.fs().directoryExists(packageDirectoryPath)) {
      auto r = std::make_shared<Resolved>();
      r->path = tspath::rootedFilePathFromPath(packageDirectoryPath.asPath());
      return r;
    }
    return continueSearching();
  }
  packagejson::InfoCacheEntryPtr rootPackageInfo;
  // First look for a nested package.json, as in `node_modules/foo/bar/package.json`
  packagejson::InfoCacheEntryPtr packageInfo = getPackageJsonInfo(packageDirectory(candidateDirectory));
  // But only if we're not respecting export maps (if we are, we might redirect around this location)
  if (!rest.empty() && packagejson::exists(packageInfo)) {
    if (core::hasFlag(features_, NodeResolutionFeatures::Exports)) {
      rootPackageInfo = getPackageJsonInfo(packageDirectory(packageDirectoryPath));
    }
    if (!packagejson::exists(rootPackageInfo) ||
        rootPackageInfo->contents->fields.exports.type == packagejson::JSONValueType::NotPresent) {
      if (ResolvedPtr fromFile = loadModuleFromFile(ext, candidate); !shouldContinueSearching(fromFile)) {
        return fromFile;
      }
      if (ResolvedPtr fromDirectory = loadNodeModuleFromDirectoryWorker(ext, candidateDirectory, packageInfo);
          !shouldContinueSearching(fromDirectory)) {
        fromDirectory->packageId = getPackageId(fromDirectory->path, packageInfo);
        return fromDirectory;
      }
    }
  }
  ResolutionKindSpecificLoader loader = [&](Extensions extensions, const ResolutionCandidate& c) -> ResolvedPtr {
    if (!rest.empty() || !esmMode_) {
      if (ResolvedPtr fromFile = loadModuleFromFile(extensions, c); !shouldContinueSearching(fromFile)) {
        fromFile->packageId = getPackageId(fromFile->path, packageInfo);
        return fromFile;
      }
    }
    if (ResolvedPtr fromDirectory = loadNodeModuleFromDirectoryWorker(extensions, c.asDirectoryPath(), packageInfo);
        !shouldContinueSearching(fromDirectory)) {
      fromDirectory->packageId = getPackageId(fromDirectory->path, packageInfo);
      return fromDirectory;
    }
    if (rest.empty() && packagejson::exists(packageInfo) &&
        (packageInfo->contents->fields.exports.type == packagejson::JSONValueType::NotPresent ||
         packageInfo->contents->fields.exports.type == packagejson::JSONValueType::Null) &&
        esmMode_) {
      // EsmMode disables index lookup in `loadNodeModuleFromDirectoryWorker` generally, however non-relative package
      // resolutions still assume a default `index.js` entrypoint if no `main` or `exports` are present
      ResolutionCandidate indexCandidate = resolutionCandidateFromDirectoryPath(c.asDirectoryPath(), "index.js");
      if (ResolvedPtr indexResult = loadModuleFromFile(extensions, indexCandidate);
          !shouldContinueSearching(indexResult)) {
        indexResult->packageId = getPackageId(indexResult->path, packageInfo);
        return indexResult;
      }
    }
    return continueSearching();
  };
  if (!rest.empty()) {
    packageInfo = rootPackageInfo;
    if (packageInfo == nullptr) {
      // Previous `packageInfo` may have been from a nested package.json; ensure we have the one from the package root
      // now.
      packageInfo = getPackageJsonInfo(packageDirectory(packageDirectoryPath));
    }
  }
  if (packageInfo != nullptr) {
    resolvedPackageDirectory_ = true;
    if (core::hasFlag(features_, NodeResolutionFeatures::Exports) && packagejson::exists(packageInfo) &&
        !packageInfo->contents->fields.exports.isFalsy()) {
      // package exports are higher priority than file/directory/typesVersions lookups and (and, if there's exports
      // present*, blocks them) *Well, weirdly enough a top-level `"exports": null` does NOT block fallback resolution.
      // https://github.com/microsoft/TypeScript/pull/49327
      return loadModuleFromExports(packageInfo, ext, tspath::combinePaths(".", rest));
    }
    if (!rest.empty() && packagejson::exists(packageInfo)) {
      const packagejson::VersionPaths& versionPaths = packageInfo->contents->getVersionPaths(getTraceFunc());
      if (versionPaths.exists()) {
        if (tracer_ != nullptr) {
          tracer_->write(
              diagnostics::
                  X_package_json_has_a_typesVersions_entry_0_that_matches_compiler_version_1_looking_for_a_pattern_to_match_module_name_2,
              {versionPaths.version, std::string(core::version()), rest});
        }
        std::shared_ptr<ParsedPatterns> pathPatterns = tryParsePatterns(versionPaths.getPaths());
        if (ResolvedPtr fromPaths = tryLoadModuleUsingPaths(ext, rest, packageDirectoryPath, versionPaths.getPaths(),
                                                            *pathPatterns, loader);
            !shouldContinueSearching(fromPaths)) {
          return fromPaths;
        }
      }
    }
  }
  return loader(ext, candidate);
}

std::shared_ptr<ResolvedModule> ResolutionState::createResolvedModuleHandlingSymlink(const ResolvedPtr& resolved) {
  bool isExternalLibraryImport =
      resolved != nullptr && resolved->path.containsLowercaseDirectorySequence("/node_modules/");
  if (isExternalLibraryImport && resolved->originalPath.empty() && shouldResolveSymlink(resolved->path)) {
    auto [originalPath, resolvedFileName] = getOriginalAndResolvedFileName(resolved->path);
    if (!originalPath.empty()) {
      resolved->path = resolvedFileName;
      resolved->originalPath = originalPath;
    }
  }
  return createResolvedModule(resolved, isExternalLibraryImport);
}

// shouldResolveSymlink reports whether a module resolved at fileName is loaded under its realpath.
bool ResolutionState::shouldResolveSymlink(const tspath::RootedFilePath& fileName) {
  return compilerOptions_.preserveSymlinks != core::Tristate::True &&
         fileName.containsLowercaseDirectorySequence("/node_modules/") && !tspath::isExternalModuleNameRelative(name_);
}

std::shared_ptr<ResolvedModule> ResolutionState::createResolvedModule(const ResolvedPtr& resolved,
                                                                      bool isExternalLibraryImport) {
  auto resolvedModule = std::make_shared<ResolvedModule>();
  resolvedModule->resolutionDiagnostics = diagnostics_;
  if (resolved != nullptr) {
    if (resolved->isResolved()) {
      resolvedModule->resolvedFileName = resolved->path;
      resolvedModule->resolvedPath = resolver_.fs().caseSensitivity().pathKey(resolved->path.asPath());
      if (!resolved->originalPath.empty()) {
        resolvedModule->originalPath = resolved->originalPath;
      }
    }
    resolvedModule->isExternalLibraryImport = isExternalLibraryImport;
    resolvedModule->resolvedUsingTsExtension = resolved->resolvedUsingTsExtension;
    resolvedModule->resolvedUsingExtraExtensions = resolved->resolvedUsingExtraExtensions;
    resolvedModule->extension = resolved->extension;
    resolvedModule->packageId = resolved->packageId;
  }
  return resolvedModule;
}

ResolvedTypeReferenceDirectivePtr ResolutionState::createResolvedTypeReferenceDirective(const ResolvedPtr& resolved,
                                                                                        bool primary) {
  auto resolvedTypeReferenceDirective = std::make_shared<ResolvedTypeReferenceDirective>();
  resolvedTypeReferenceDirective->resolutionDiagnostics = diagnostics_;

  if (resolved != nullptr && resolved->isResolved()) {
    TSPP_ASSERT(tspath::extensionIsTs(resolved->extension), "expected a TypeScript file extension");
    resolvedTypeReferenceDirective->resolvedFileName = resolved->path;
    resolvedTypeReferenceDirective->primary = primary;
    resolvedTypeReferenceDirective->packageId = resolved->packageId;
    resolvedTypeReferenceDirective->isExternalLibraryImport =
        resolved->path.containsLowercaseDirectorySequence("/node_modules/");

    if (compilerOptions_.preserveSymlinks != core::Tristate::True) {
      auto [originalPath, resolvedFileName] = getOriginalAndResolvedFileName(resolved->path);
      if (!originalPath.empty()) {
        resolvedTypeReferenceDirective->resolvedFileName = resolvedFileName;
        resolvedTypeReferenceDirective->originalPath = originalPath;
      }
    }
    resolvedTypeReferenceDirective->resolvedPath =
        resolver_.fs().caseSensitivity().pathKey(resolvedTypeReferenceDirective->resolvedFileName.asPath());
  }
  return resolvedTypeReferenceDirective;
}

std::pair<tspath::RootedFilePath, tspath::RootedFilePath> ResolutionState::getOriginalAndResolvedFileName(
    const tspath::RootedFilePath& fileName) {
  tspath::RootedFilePath resolvedFileName = realPath(fileName);
  tspath::CaseSensitivity caseSensitivity = resolver_.fs().caseSensitivity();
  if (caseSensitivity.compareFilePaths(fileName, resolvedFileName) == 0) {
    // If the fileName and realpath are differing only in casing, prefer fileName so that we can issue correct errors
    // for casing under forceConsistentCasingInFileNames
    return {tspath::RootedFilePath(), fileName};
  }
  return {fileName, resolvedFileName};
}

ResolvedPtr ResolutionState::tryLoadModuleUsingOptionalResolutionSettings() {
  if (ResolvedPtr resolved = tryLoadModuleUsingPathsIfEligible(); !shouldContinueSearching(resolved)) {
    return resolved;
  }
  if (!tspath::isExternalModuleNameRelative(name_)) {
    // No more tryLoadModuleUsingBaseUrl.
    return continueSearching();
  }
  return tryLoadModuleUsingRootDirs();
}

std::shared_ptr<ParsedPatterns> ResolutionState::getParsedPatternsForPaths() {
  // Go DefaultResolver.getParsedPatternsForPaths, cached by the paths map's identity.
  const std::shared_ptr<PathsMap>& paths = compilerOptions_.paths;
  auto& cache = resolver_.caches().parsedPatternsForPaths;
  if (std::optional<std::shared_ptr<ParsedPatterns>> patterns = cache.load(paths)) {
    return *patterns;
  }
  return cache.loadOrStore(paths, tryParsePatterns(paths)).first;
}

ResolvedPtr ResolutionState::tryLoadModuleUsingPathsIfEligible() {
  if (compilerOptions_.paths != nullptr && compilerOptions_.paths->size() > 0 && !tspath::pathIsRelative(name_)) {
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::X_paths_option_is_specified_looking_for_a_pattern_to_match_module_name_0, {name_});
    }
  } else {
    return continueSearching();
  }
  tspath::RootedDirectoryPath baseDirectory = core::getPathsBasePath(compilerOptions_, resolver_.baseDirectory());
  std::shared_ptr<ParsedPatterns> pathPatterns = getParsedPatternsForPaths();
  return tryLoadModuleUsingPaths(extensions_, name_, baseDirectory, compilerOptions_.paths, *pathPatterns,
                                 [this](Extensions exts, const ResolutionCandidate& candidate) {
                                   return nodeLoadModuleByRelativeName(exts, candidate, true /*considerPackageJson*/);
                                 });
}

ResolvedPtr ResolutionState::tryLoadModuleUsingPaths(Extensions extensions, const std::string& moduleName,
                                                     const tspath::RootedDirectoryPath& containingDirectory,
                                                     const std::shared_ptr<PathsMap>& paths,
                                                     const ParsedPatterns& pathPatterns,
                                                     const ResolutionKindSpecificLoader& loader) {
  if (core::Pattern matchedPattern = matchPatternOrExact(pathPatterns, moduleName); matchedPattern.isValid()) {
    std::string matchedStar(matchedPattern.matchedText(moduleName));
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Module_name_0_matched_pattern_1, {moduleName, std::string(matchedPattern.text)});
    }
    core::Slice<std::string> substitutions = paths->getOrZero(std::string(matchedPattern.text));
    for (const std::string& subst : substitutions) {
      std::string path = subst;
      if (size_t star = path.find('*'); star != std::string::npos) {
        path.replace(star, 1, matchedStar);
      }
      ResolutionCandidate candidate = resolutionCandidateFromDirectoryPath(containingDirectory, path);
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::Trying_substitution_0_candidate_module_location_Colon_1, {subst, path});
      }
      // A path mapping may have an extension
      std::string_view extensionFromSubst = tspath::tryGetExtensionFromPath(subst);
      if (!extensionFromSubst.empty()) {
        if (tspath::RootedFilePath tried; tryFile(candidate, std::string(extensionFromSubst), tried)) {
          auto r = std::make_shared<Resolved>();
          r->path = tried;
          r->extension = extensionFromSubst;
          return r;
        }
      }
      // When the substitution path has an explicit extension, the extension came from the paths config, not the
      // module specifier. Suppress resolvedUsingTsExtension in that case.
      bool saveCandidateEndingIsFromConfig = candidateEndingIsFromConfig_;
      if (!extensionFromSubst.empty()) {
        candidateEndingIsFromConfig_ = true;
      }
      ResolvedPtr resolved = loader(extensions, candidate);
      candidateEndingIsFromConfig_ = saveCandidateEndingIsFromConfig;
      if (!shouldContinueSearching(resolved)) {
        return resolved;
      }
    }
  }
  return continueSearching();
}

ResolvedPtr ResolutionState::tryLoadModuleUsingRootDirs() {
  const core::Slice<tspath::RootedDirectoryPath>& rootDirs = core::getEffectiveRootDirs(compilerOptions_);
  if (rootDirs.empty()) {
    return continueSearching();
  }
  if (tracer_ != nullptr) {
    tracer_->write(diagnostics::X_rootDirs_option_is_set_using_it_to_resolve_relative_module_name_0, {name_});
  }
  ResolutionCandidate candidate = resolutionCandidateFromDirectoryPath(containingDirectory_, name_);
  tspath::RootedDirectoryPath matchedRootDir;
  for (const tspath::RootedDirectoryPath& rootDir : rootDirs) {
    bool isLongestMatchingPrefix =
        candidate.hasDirectoryPrefix(rootDir) && (matchedRootDir.empty() || matchedRootDir.size() < rootDir.size());
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Checking_if_0_is_the_longest_matching_prefix_for_1_2,
                     {tspath::ensureTrailingDirectorySeparator(rootDir.asString()), candidate.asString(),
                      boolText(isLongestMatchingPrefix)});
    }
    if (isLongestMatchingPrefix) {
      matchedRootDir = rootDir;
    }
  }
  if (!matchedRootDir.empty()) {
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Longest_matching_prefix_for_0_is_1,
                     {candidate.asString(), tspath::ensureTrailingDirectorySeparator(matchedRootDir.asString())});
    }
    tspath::RelativePath suffix = candidate.relativeToDirectory(matchedRootDir);
    // first - try to load from a initial location
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Loading_0_from_the_root_dir_1_candidate_location_2,
                     {suffix.asString(), tspath::ensureTrailingDirectorySeparator(matchedRootDir.asString()),
                      candidate.asString()});
    }
    auto loader = [this](Extensions exts, const ResolutionCandidate& c) {
      return nodeLoadModuleByRelativeName(exts, c, true /*considerPackageJson*/);
    };
    if (ResolvedPtr resolvedFileName = loader(extensions_, candidate); !shouldContinueSearching(resolvedFileName)) {
      return resolvedFileName;
    }
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Trying_other_entries_in_rootDirs);
    }
    // then try to resolve using remaining entries in rootDirs
    for (const tspath::RootedDirectoryPath& rootDir : rootDirs) {
      if (rootDir == matchedRootDir) {
        // skip the initially matched entry
        continue;
      }
      std::string logicalSuffix = suffix.asString();
      bool directoryOnly = suffix.empty() || suffix.hasTrailingDirectorySeparator();
      ResolutionCandidate rootCandidate;
      if (tspath::isEncodedDynamicFileName(rootDir.asString())) {
        if (tspath::isEncodedDynamicFileName(matchedRootDir.asString())) {
          logicalSuffix = tspath::decodeDynamicURIPath(logicalSuffix);
        }
        rootCandidate = resolutionCandidateFromDynamicLogicalPath(rootDir, logicalSuffix);
      } else if (tspath::isEncodedDynamicFileName(matchedRootDir.asString())) {
        std::string decoded;
        if (!tspath::decodeDynamicURIPathForDisk(logicalSuffix, decoded)) {
          continue;
        }
        rootCandidate = resolutionCandidateFromDiskLogicalPath(rootDir, decoded, directoryOnly);
      } else {
        rootCandidate = resolutionCandidateFromRelativePath(rootDir, suffix);
      }
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::Loading_0_from_the_root_dir_1_candidate_location_2,
                       {suffix.asString(), rootDir.asString(), rootCandidate.asString()});
      }
      if (ResolvedPtr resolvedFileName = loader(extensions_, rootCandidate);
          !shouldContinueSearching(resolvedFileName)) {
        return resolvedFileName;
      }
    }
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Module_resolution_using_rootDirs_has_failed);
    }
  }
  return continueSearching();
}

ResolvedPtr ResolutionState::nodeLoadModuleByRelativeName(Extensions extensions, const ResolutionCandidate& candidate,
                                                          bool considerPackageJson) {
  if (tracer_ != nullptr) {
    tracer_->write(
        diagnostics::Loading_module_as_file_Slash_folder_candidate_module_location_0_target_file_types_Colon_1,
        {candidate.asString(), toString(extensions)});
  }
  if (!candidate.hasTrailingDirectorySeparator()) {
    tspath::RootedDirectoryPath parentOfCandidate = candidate.directory();
    if (!resolver_.fs().directoryExists(parentOfCandidate)) {
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::Directory_0_does_not_exist_skipping_all_lookups_in_it,
                       {parentOfCandidate.asString()});
      }
      return continueSearching();
    }
    ResolvedPtr resolvedFromFile = loadModuleFromFile(extensions, candidate);
    if (resolvedFromFile != nullptr) {
      if (considerPackageJson) {
        if (tspath::RootedDirectoryPath packageDirectoryPath = nodeModulePackageRootForFile(resolvedFromFile->path);
            !packageDirectoryPath.empty()) {
          resolvedFromFile->packageId =
              getPackageId(resolvedFromFile->path, getPackageJsonInfo(packageDirectory(packageDirectoryPath)));
        }
      }
      return resolvedFromFile;
    }
  }
  if (!resolver_.fs().directoryExists(candidate.asDirectoryPath())) {
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Directory_0_does_not_exist_skipping_all_lookups_in_it, {candidate.asString()});
    }
    return continueSearching();
  }
  // esm mode relative imports shouldn't do any directory lookups (either inside `package.json` files or implicit
  // `index.js`es). This is a notable departure from cjs norms, where `./foo/pkg` could have been redirected by
  // `./foo/pkg/package.json` to an arbitrary location!
  if (!esmMode_) {
    return loadNodeModuleFromDirectory(extensions, candidate, considerPackageJson);
  }
  return continueSearching();
}

ResolvedPtr ResolutionState::loadModuleFromFile(Extensions extensions, const ResolutionCandidate& candidate) {
  // ./foo.js -> ./foo.ts
  ResolvedPtr resolvedByReplacingExtension = loadModuleFromFileNoImplicitExtensions(extensions, candidate);
  if (resolvedByReplacingExtension != nullptr) {
    return resolvedByReplacingExtension;
  }
  // ./foo -> ./foo.ts
  if (!esmMode_) {
    return tryAddingExtensions(tspath::rootedFilePathFromPath(candidate.path).asStem(), candidate.directory(),
                               extensions, "");
  }
  return continueSearching();
}

ResolvedPtr ResolutionState::loadModuleFromFileNoImplicitExtensions(Extensions extensions,
                                                                    const ResolutionCandidate& candidate) {
  std::string_view base = candidate.path.baseName();
  if (base.find('.') == std::string_view::npos) {
    return continueSearching();  // extensionless import, no lookups performed, since we don't support extensionless
                                 // files
  }
  auto [extensionless, extension] = candidate.splitExtension(resolver_.data()->extraExtensions);
  if (tracer_ != nullptr) {
    tracer_->write(diagnostics::File_name_0_has_a_1_extension_stripping_it, {candidate.asString(), extension});
  }
  return tryAddingExtensions(extensionless, candidate.directory(), extensions, extension);
}

ResolvedPtr ResolutionState::tryAddingExtensions(const tspath::FileNameStem& extensionless,
                                                 const tspath::RootedDirectoryPath& directory, Extensions extensions,
                                                 const std::string& originalExtension) {
  if (!directory.empty() && !resolver_.fs().directoryExists(directory)) {
    return continueSearching();
  }
  auto has = [&](Extensions e) { return core::hasFlag(extensions, e); };
  auto tryInOrder = [&](std::initializer_list<std::pair<std::string_view, bool>> candidates) -> ResolvedPtr {
    for (const auto& [extension, usingTs] : candidates) {
      if (ResolvedPtr resolved = tryExtension(extension, extensionless, usingTs); !shouldContinueSearching(resolved)) {
        return resolved;
      }
    }
    return continueSearching();
  };
  const std::string& orig = originalExtension;
  if (orig == tspath::extensionMjs || orig == tspath::extensionMts || orig == tspath::extensionDmts) {
    bool usingTs = orig == tspath::extensionMts || orig == tspath::extensionDmts;
    if (has(Extensions::TypeScript)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionMts, usingTs}}); r) {
        return r;
      }
    }
    if (has(Extensions::Declaration)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionDmts, usingTs}}); r) {
        return r;
      }
    }
    if (has(Extensions::JavaScript)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionMjs, false}}); r) {
        return r;
      }
    }
    return continueSearching();
  }
  if (orig == tspath::extensionCjs || orig == tspath::extensionCts || orig == tspath::extensionDcts) {
    bool usingTs = orig == tspath::extensionCts || orig == tspath::extensionDcts;
    if (has(Extensions::TypeScript)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionCts, usingTs}}); r) {
        return r;
      }
    }
    if (has(Extensions::Declaration)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionDcts, usingTs}}); r) {
        return r;
      }
    }
    if (has(Extensions::JavaScript)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionCjs, false}}); r) {
        return r;
      }
    }
    return continueSearching();
  }
  if (orig == tspath::extensionJson) {
    if (has(Extensions::Declaration)) {
      if (ResolvedPtr r = tryInOrder({{".d.json.ts", false}}); r) {
        return r;
      }
    }
    if (has(Extensions::Json)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionJson, false}}); r) {
        return r;
      }
    }
    return continueSearching();
  }
  if (orig == tspath::extensionTsx || orig == tspath::extensionJsx) {
    // basically idendical to the ts/js case below, but prefers matching tsx and jsx files exactly before falling back
    // to the ts or js file path (historically, we disallow having both a a.ts and a.tsx file in the same compilation,
    // since their outputs clash)
    // TODO: We should probably error if `"./a.tsx"` resolved to `"./a.ts"`, right?
    bool usingTs = orig == tspath::extensionTsx;
    if (has(Extensions::TypeScript)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionTsx, usingTs}, {tspath::extensionTs, usingTs}}); r) {
        return r;
      }
    }
    if (has(Extensions::Declaration)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionDts, usingTs}}); r) {
        return r;
      }
    }
    if (has(Extensions::JavaScript)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionJsx, false}, {tspath::extensionJs, false}}); r) {
        return r;
      }
    }
    return continueSearching();
  }
  if (orig == tspath::extensionTs || orig == tspath::extensionDts || orig == tspath::extensionJs || orig.empty()) {
    bool usingTs = orig == tspath::extensionTs || orig == tspath::extensionDts;
    if (has(Extensions::TypeScript)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionTs, usingTs}, {tspath::extensionTsx, usingTs}}); r) {
        return r;
      }
    }
    if (has(Extensions::Declaration)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionDts, usingTs}}); r) {
        return r;
      }
    }
    if (has(Extensions::JavaScript)) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionJs, false}, {tspath::extensionJsx, false}}); r) {
        return r;
      }
    }
    if (isConfigLookup) {
      if (ResolvedPtr r = tryInOrder({{tspath::extensionJson, false}}); r) {
        return r;
      }
    }
    return continueSearching();
  }
  const std::vector<std::string>& extraExtensions = resolver_.data()->extraExtensions;
  bool isExtraExtension = core::hasFlag(extensions_, Extensions::TypeScript) &&
                          std::find(extraExtensions.begin(), extraExtensions.end(), orig) != extraExtensions.end();
  if (isExtraExtension) {
    // A fully specified import of an extraExtension resolves directly to the file.
    if (ResolvedPtr resolved = tryExtension(orig, extensionless, false); !shouldContinueSearching(resolved)) {
      resolved->resolvedUsingExtraExtensions = true;
      return resolved;
    }
  }
  tspath::RootedFilePath fileName = extensionless.appendSuffix(orig);
  if (has(Extensions::Declaration) && !fileName.isDeclarationFile()) {
    // Overlapping registrations can emit declaration names using different extensions.
    for (std::string extension = orig; !extension.empty();
         extension = tspath::getLongestExtensionFromPath(std::string_view(extension).substr(1), extraExtensions,
                                                         tspath::caseSensitive)) {
      if (ResolvedPtr resolved = tryExtension(".d" + extension + ".ts", fileName.removeExtension(extension), false);
          !shouldContinueSearching(resolved)) {
        return resolved;
      }
    }
  }
  return continueSearching();
}

ResolvedPtr ResolutionState::tryExtension(std::string_view extension, const tspath::FileNameStem& extensionless,
                                          bool resolvedUsingTsExtension) {
  ResolutionCandidate fileName = resolutionCandidateFromFileName(extensionless.appendSuffix(extension));
  if (tspath::RootedFilePath path; tryFile(fileName, std::string(extension), path)) {
    auto r = std::make_shared<Resolved>();
    r->path = path;
    r->extension = extension;
    r->resolvedUsingTsExtension = !candidateEndingIsFromConfig_ && resolvedUsingTsExtension;
    return r;
  }
  return continueSearching();
}

bool ResolutionState::tryFile(const ResolutionCandidate& fileName, std::string extension,
                              tspath::RootedFilePath& result) {
  if (fileName.directoryOnly) {
    return false;
  }
  const std::vector<std::string>& extraExtensions = resolver_.data()->extraExtensions;
  bool isExtraExtension = std::find(extraExtensions.begin(), extraExtensions.end(), extension) != extraExtensions.end();
  if (!isExtraExtension) {
    extension = tspath::rootedFilePathFromPath(fileName.path).extension();
  }
  if (compilerOptions_.moduleSuffixes.empty()) {
    tspath::RootedFilePath candidate = tspath::rootedFilePathFromPath(fileName.path);
    if (tryFileLookup(candidate)) {
      result = candidate;
      return true;
    }
    return false;
  }
  tspath::FileNameStem fileNameNoExtension = fileName.removeExtension(extension);
  for (const std::string& suffix : compilerOptions_.moduleSuffixes) {
    tspath::RootedFilePath path = fileNameNoExtension.appendSuffix(suffix + extension);
    if (tryFileLookup(path)) {
      result = path;
      return true;
    }
  }
  return false;
}

bool ResolutionState::tryFileLookup(const tspath::RootedFilePath& fileName) {
  if (resolver_.fs().fileExists(fileName)) {
    // No content mapper file matcher is ever set in tspp, so no existing file is unclaimed.
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::File_0_exists_use_it_as_a_name_resolution_result, {fileName.asString()});
    }
    return true;
  }
  if (tracer_ != nullptr) {
    tracer_->write(diagnostics::File_0_does_not_exist, {fileName.asString()});
  }
  return false;
}

ResolvedPtr ResolutionState::loadNodeModuleFromDirectory(Extensions extensions, const ResolutionCandidate& candidate,
                                                         bool considerPackageJson) {
  tspath::RootedDirectoryPath candidateDirectory = candidate.asDirectoryPath();
  packagejson::InfoCacheEntryPtr packageInfo;
  if (considerPackageJson) {
    packageInfo = getPackageJsonInfo(packageDirectory(candidateDirectory));
  }
  return loadNodeModuleFromDirectoryWorker(extensions, candidateDirectory, packageInfo);
}

ResolvedPtr ResolutionState::loadNodeModuleFromDirectoryWorker(Extensions ext,
                                                               const tspath::RootedDirectoryPath& candidate,
                                                               const packagejson::InfoCacheEntryPtr& packageInfo) {
  ResolutionCandidate packageFile;
  packagejson::VersionPaths versionPaths;
  if (packagejson::exists(packageInfo)) {
    versionPaths = packageInfo->contents->getVersionPaths(getTraceFunc());
    tspath::CaseSensitivity caseSensitivity = resolver_.fs().caseSensitivity();
    if (caseSensitivity.comparePaths(candidate.asPath(), packageInfo->packageDirectory.asDirectoryPath().asPath()) ==
        0) {
      if (ResolutionCandidate file; getPackageFile(ext, packageInfo, file)) {
        packageFile = file;
      }
    }
  }
  ResolutionKindSpecificLoader loader = [&](Extensions extensions, const ResolutionCandidate& c) -> ResolvedPtr {
    if (ResolvedPtr fromFile = loadFileNameFromPackageJSONField(extensions, c, packageFile.asString());
        !shouldContinueSearching(fromFile)) {
      return fromFile;
    }
    // Even if `extensions == extensionsDeclaration`, we can still look up a .ts file as a result of package.json
    // "types"
    // !!! should we not set this before the filename lookup above?
    Extensions expandedExtensions = extensions;
    if (extensions == Extensions::Declaration) {
      expandedExtensions = Extensions::TypeScript | Extensions::Declaration;
    }
    // Disable `esmMode` for the resolution of the package path for CJS-mode packages (so the `main` field can omit
    // extensions)
    bool saveESMMode = esmMode_;
    bool saveCandidateEndingIsFromConfig = candidateEndingIsFromConfig_;
    candidateEndingIsFromConfig_ = true;
    if (packagejson::exists(packageInfo) && packageInfo->contents->fields.type.value != "module") {
      esmMode_ = false;
    }
    ResolvedPtr result = nodeLoadModuleByRelativeName(expandedExtensions, c, false /*considerPackageJson*/);
    esmMode_ = saveESMMode;
    candidateEndingIsFromConfig_ = saveCandidateEndingIsFromConfig;
    return result;
  };
  ResolutionCandidate indexPath =
      resolutionCandidateFromFileName(candidate.resolveFile(isConfigLookup ? "tsconfig" : "index"));
  if (versionPaths.exists() &&
      (packageFile.path.empty() || tspath::caseInsensitive.containsPath(candidate, packageFile.path))) {
    const tspath::RootedPath& modulePath = !packageFile.path.empty() ? packageFile.path : indexPath.path;
    tspath::RelativePath relativeModulePath;
    TSPP_ASSERT(tspath::caseInsensitive.relativePathFromDirectory(candidate, tspath::rootedFilePathFromPath(modulePath),
                                                                  relativeModulePath),
                "package module path must have the same root as its candidate directory");
    std::string moduleName = relativeModulePath.asString();
    if (tspath::isEncodedDynamicFileName(candidate.asString())) {
      moduleName = tspath::decodeDynamicURIPath(moduleName);
    }
    if (tracer_ != nullptr) {
      tracer_->write(
          diagnostics::
              X_package_json_has_a_typesVersions_entry_0_that_matches_compiler_version_1_looking_for_a_pattern_to_match_module_name_2,
          {versionPaths.version, std::string(core::version()), moduleName});
    }
    std::shared_ptr<ParsedPatterns> pathPatterns = tryParsePatterns(versionPaths.getPaths());
    if (ResolvedPtr result =
            tryLoadModuleUsingPaths(ext, moduleName, candidate, versionPaths.getPaths(), *pathPatterns, loader);
        !shouldContinueSearching(result)) {
      TSPP_ASSERT(result->packageId.name.empty(), "expected packageId to be empty");
      return result;
    }
  }
  if (!packageFile.path.empty()) {
    if (ResolvedPtr packageFileResult = loader(ext, packageFile); !shouldContinueSearching(packageFileResult)) {
      TSPP_ASSERT(packageFileResult->packageId.name.empty(), "expected packageId to be empty");
      return packageFileResult;
    }
  }
  // ESM mode resolutions don't do package 'index' lookups
  if (!esmMode_) {
    if (!resolver_.fs().directoryExists(candidate)) {
      return continueSearching();
    }
    return loadModuleFromFile(ext, indexPath);
  }
  return continueSearching();
}

// This function is only ever called with paths written in package.json files - never module specifiers written in
// source files - and so it always allows the candidate to end with a TS extension (but will also try substituting a
// JS extension for a TS extension).
ResolvedPtr ResolutionState::loadFileNameFromPackageJSONField(Extensions extensions,
                                                              const ResolutionCandidate& candidate,
                                                              const std::string& packageJSONValue) {
  if (candidate.directoryOnly) {
    return continueSearching();
  }
  tspath::RootedFilePath fileName = tspath::rootedFilePathFromPath(candidate.path);
  if ((core::hasFlag(extensions, Extensions::TypeScript) && fileName.hasImplementationTSFileExtension()) ||
      (core::hasFlag(extensions, Extensions::Declaration) && fileName.isDeclarationFile())) {
    if (tspath::RootedFilePath path; tryFile(candidate, std::string(fileName.extension()), path)) {
      std::string_view extension = path.tryExtractTSExtension();
      // resolvedUsingTsExtension should be true when the pattern ends with * and the candidate file ends in a TS
      // extension. This means the * matched a TS extension from the module specifier. For example:
      // - import "pkg/foo.ts" with pattern "./*" -> true
      // - import "pkg/foo.ts.omg" with pattern "./*.omg" -> true (star matched .ts)
      // - import "pkg/foo" with pattern "./*.ts" -> false (extension in pattern, not specifier)
      bool resolvedUsingTsExtension = packageJSONValue.ends_with("*") && !extension.empty();
      auto r = std::make_shared<Resolved>();
      r->path = path;
      r->extension = extension;
      r->resolvedUsingTsExtension = resolvedUsingTsExtension;
      return r;
    }
    return continueSearching();
  }
  if (isConfigLookup && core::hasFlag(extensions, Extensions::Json) && fileName.extensionIs(tspath::extensionJson)) {
    if (tspath::RootedFilePath path; tryFile(candidate, std::string(tspath::extensionJson), path)) {
      auto r = std::make_shared<Resolved>();
      r->path = path;
      r->extension = tspath::extensionJson;
      return r;
    }
  }
  return loadModuleFromFileNoImplicitExtensions(extensions, candidate);
}

bool ResolutionState::getPackageFile(Extensions extensions, const packagejson::InfoCacheEntryPtr& packageInfo,
                                     ResolutionCandidate& result) {
  if (!packagejson::exists(packageInfo)) {
    return false;
  }
  const packagejson::Fields& fields = packageInfo->contents->fields;
  const tspath::RootedDirectoryPath& directory = packageInfo->packageDirectory.asDirectoryPath();
  if (isConfigLookup) {
    return getPackageJSONPathField("tsconfig", fields.tsconfig, directory, result);
  }
  if (core::hasFlag(extensions, Extensions::Declaration)) {
    if (getPackageJSONPathField("typings", fields.typings, directory, result)) {
      return true;
    }
    if (getPackageJSONPathField("types", fields.types, directory, result)) {
      return true;
    }
  }
  if (core::hasFlag(extensions, Extensions::ImplementationFiles | Extensions::Declaration)) {
    return getPackageJSONPathField("main", fields.main, directory, result);
  }
  return false;
}

packagejson::InfoCacheEntryPtr ResolutionState::getPackageJsonInfo(
    const packagejson::PackageDirectory& packageDirectory) {
  packagejson::InfoCache& cache = *resolver_.data()->packageJsonInfoCache;
  if (packagejson::InfoCacheEntryPtr existing = cache.get(packageDirectory)) {
    if (existing->contents != nullptr) {
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::File_0_exists_according_to_earlier_cached_lookups,
                       {packageDirectory.resolveFile("package.json").asString()});
      }
      return existing->withPackageDirectory(existing, packageDirectory);
    }
    if (existing->directoryExists && tracer_ != nullptr) {
      tracer_->write(diagnostics::File_0_does_not_exist_according_to_earlier_cached_lookups,
                     {packageDirectory.resolveFile("package.json").asString()});
    }
    return nullptr;
  }
  tspath::RootedFilePath packageJsonFileName = packageDirectory.resolveFile("package.json");
  bool directoryExists = resolver_.fs().directoryExists(packageDirectory.asDirectoryPath());
  if (directoryExists && resolver_.fs().fileExists(packageJsonFileName)) {
    // Ignore error
    std::string contents = resolver_.fs().readFile(packageJsonFileName).value_or("");
    auto packageJson = std::make_shared<packagejson::PackageJson>();
    packageJson->parseable = packagejson::parse(contents, packageJson->fields);
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Found_package_json_at_0, {packageJsonFileName.asString()});
    }
    auto result = std::make_shared<packagejson::InfoCacheEntry>();
    result->packageDirectory = packageDirectory;
    result->directoryExists = true;
    result->contents = std::move(packageJson);
    packagejson::InfoCacheEntryPtr stored = cache.set(packageDirectory, result);
    return stored->withPackageDirectory(stored, packageDirectory);
  }
  if (directoryExists && tracer_ != nullptr) {
    tracer_->write(diagnostics::File_0_does_not_exist, {packageJsonFileName.asString()});
  }
  auto entry = std::make_shared<packagejson::InfoCacheEntry>();
  entry->packageDirectory = packageDirectory;
  entry->directoryExists = directoryExists;
  cache.set(packageDirectory, entry);
  return nullptr;
}

packagejson::PackageDirectory ResolutionState::packageDirectory(const tspath::RootedDirectoryPath& directory) {
  return resolver_.data()->packageJsonInfoCache->packageDirectory(directory);
}

PackageId ResolutionState::getPackageId(const tspath::RootedFilePath& resolvedFileName,
                                        const packagejson::InfoCacheEntryPtr& packageInfo) {
  if (packagejson::exists(packageInfo)) {
    const packagejson::Fields& packageJsonContent = packageInfo->contents->fields;
    if (const std::string* name = packageJsonContent.name.getValue()) {
      if (const std::string* version = packageJsonContent.version.getValue()) {
        std::string subModuleName;
        if (tspath::RelativePath relative;
            resolvedFileName.relativeTo(packageInfo->packageDirectory.asDirectoryPath(), relative)) {
          subModuleName = relative.asString();
        }
        return PackageId{.name = *name,
                         .subModuleName = subModuleName,
                         .version = *version,
                         .peerDependencies = readPackageJsonPeerDependencies(packageInfo)};
      }
    }
  }
  return PackageId{};
}

std::string ResolutionState::readPackageJsonPeerDependencies(const packagejson::InfoCacheEntryPtr& packageJsonInfo) {
  const auto& peerDependencies = packageJsonInfo->contents->fields.peerDependencies;
  bool ok = validatePackageJSONField("peerDependencies", peerDependencies);
  if (!ok || peerDependencies.value.empty()) {
    return "";
  }
  if (tracer_ != nullptr) {
    tracer_->write(diagnostics::X_package_json_has_a_peerDependencies_field);
  }
  tspath::RootedFilePath packageDirectoryPath =
      realPath(tspath::rootedFilePathFromPath(packageJsonInfo->packageDirectory.asDirectoryPath().asPath()));
  tspath::RootedDirectoryPath before;
  tspath::RootedDirectoryPath nodeModules;
  if (!packageDirectoryPath.splitAtLastComponent("node_modules", before, nodeModules)) {
    return "";
  }
  // std::map keeps the names sorted, as Go's slices.Sort does.
  std::string builder;
  for (const auto& [name, unused] : peerDependencies.value) {
    packagejson::InfoCacheEntryPtr peerPackageJson = getPackageJsonInfo(
        packageDirectory(nodeModules.resolveDirectory(pathForDynamicResolution(nodeModules, name, true))));
    if (packagejson::exists(peerPackageJson)) {
      const std::string& version = peerPackageJson->contents->fields.version.value;
      builder += "+" + name + "@" + version;
      if (tracer_ != nullptr) {
        tracer_->write(diagnostics::Found_peerDependency_0_with_1_version, {name, version});
      }
    } else if (tracer_ != nullptr) {
      tracer_->write(diagnostics::Failed_to_find_peerDependency_0, {name});
    }
  }
  return builder;
}

tspath::RootedFilePath ResolutionState::realPath(const tspath::RootedFilePath& path) {
  tspath::RootedPath rp = resolver_.fs().realpath(path.asPath());
  if (tracer_ != nullptr) {
    tracer_->write(diagnostics::Resolving_real_path_for_0_result_1, {path.asString(), rp.asString()});
  }
  return tspath::rootedFilePathFromPath(rp);
}

template <class T>
bool validateField(Tracer* tracer, std::string_view fieldName, const packagejson::Expected<T>& field,
                   std::string_view expectedJSONType) {
  if (field.isPresent()) {
    if (field.isValid()) {
      return true;
    }
    if (tracer != nullptr) {
      tracer->write(diagnostics::Expected_type_of_0_field_in_package_json_to_be_1_got_2,
                    {std::string(fieldName), std::string(expectedJSONType), field.actualJSONType});
    }
  }
  if (tracer != nullptr) {
    tracer->write(diagnostics::X_package_json_does_not_have_a_0_field, {std::string(fieldName)});
  }
  return false;
}

bool ResolutionState::validatePackageJSONField(std::string_view fieldName,
                                               const packagejson::Expected<std::string>& field) {
  return validateField(tracer_, fieldName, field, "string");
}

bool ResolutionState::validatePackageJSONField(std::string_view fieldName,
                                               const packagejson::Expected<std::map<std::string, std::string>>& field) {
  return validateField(tracer_, fieldName, field, "object");
}

bool ResolutionState::getPackageJSONPathField(std::string_view fieldName,
                                              const packagejson::Expected<std::string>& field,
                                              const tspath::RootedDirectoryPath& directory,
                                              ResolutionCandidate& result) {
  if (!validatePackageJSONField(fieldName, field)) {
    return false;
  }
  if (field.value.empty()) {
    if (tracer_ != nullptr) {
      tracer_->write(diagnostics::X_package_json_had_a_falsy_0_field, {std::string(fieldName)});
    }
    return false;
  }
  ResolutionCandidate path = resolutionCandidateFromDirectoryPath(directory, field.value);
  if (tracer_ != nullptr) {
    tracer_->write(diagnostics::X_package_json_has_0_field_1_that_references_2,
                   {std::string(fieldName), field.value, path.asString()});
  }
  result = path;
  return true;
}

bool ResolutionState::conditionMatches(std::string_view condition) {
  if (condition == "default" || std::find(conditions_.begin(), conditions_.end(), condition) != conditions_.end()) {
    return true;
  }
  if (std::find(conditions_.begin(), conditions_.end(), "types") == conditions_.end()) {
    return false;  // only apply versioned types conditions if the types condition is applied
  }
  return isApplicableVersionedTypesKey(condition);
}

packagejson::TraceFunc ResolutionState::getTraceFunc() {
  if (tracer_ != nullptr) {
    return [this](const diagnostics::Message& message, std::vector<std::string> args) {
      tracer_->write(message, std::move(args));
    };
  }
  return nullptr;
}

}  // namespace

std::vector<std::string> getConditions(const core::CompilerOptions& options, core::ModuleKind resolutionMode) {
  core::ModuleResolutionKind moduleResolution = core::getModuleResolutionKind(options);
  if (resolutionMode == core::ModuleKind::None && moduleResolution == core::ModuleResolutionKind::Bundler) {
    resolutionMode = core::ModuleKind::ESNext;
  }
  std::vector<std::string> conditions;
  conditions.reserve(3 + options.customConditions.size());
  if (resolutionMode == core::ModuleKind::ESNext) {
    conditions.emplace_back("import");
  } else {
    conditions.emplace_back("require");
  }
  if (options.noDtsResolution != core::Tristate::True) {
    conditions.emplace_back("types");
  }
  if (moduleResolution != core::ModuleResolutionKind::Bundler) {
    conditions.emplace_back("node");
  }
  for (const std::string& condition : options.customConditions) {
    conditions.push_back(condition);
  }
  return conditions;
}

bool matchesAnyPath(const std::shared_ptr<PathsMap>& paths, std::string_view candidate) {
  return matchPatternOrExact(*tryParsePatterns(paths), candidate).isValid();
}
namespace {
NodeResolutionFeatures getNodeResolutionFeatures(const core::CompilerOptions& options) {
  NodeResolutionFeatures features = NodeResolutionFeatures::None;
  switch (core::getModuleResolutionKind(options)) {
    case core::ModuleResolutionKind::Node16:
      features = NodeResolutionFeatures::Node16Default;
      break;
    case core::ModuleResolutionKind::NodeNext:
      features = NodeResolutionFeatures::NodeNextDefault;
      break;
    case core::ModuleResolutionKind::Bundler:
      features = NodeResolutionFeatures::BundlerDefault;
      break;
    default:
      break;
  }
  if (options.resolvePackageJsonExports == core::Tristate::True) {
    features |= NodeResolutionFeatures::Exports;
  } else if (options.resolvePackageJsonExports == core::Tristate::False) {
    features = features & ~NodeResolutionFeatures::Exports;
  }
  if (options.resolvePackageJsonImports == core::Tristate::True) {
    features |= NodeResolutionFeatures::Imports;
  } else if (options.resolvePackageJsonImports == core::Tristate::False) {
    features = features & ~NodeResolutionFeatures::Imports;
  }
  return features;
}

std::shared_ptr<ParsedPatterns> tryParsePatterns(const std::shared_ptr<PathsMap>& pathMappings) {
  auto result = std::make_shared<ParsedPatterns>();
  if (pathMappings == nullptr) {
    return result;
  }
  for (const std::string& path : pathMappings->keys()) {
    if (core::Pattern pattern = core::tryParsePattern(path); pattern.isValid()) {
      if (pattern.starIndex == -1) {
        result->matchableStringSet.insert(path);
      } else {
        result->patterns.push_back(pattern);
      }
    }
  }
  return result;
}

core::Pattern matchPatternOrExact(const ParsedPatterns& patterns, std::string_view candidate) {
  if (patterns.matchableStringSet.contains(std::string(candidate))) {
    return core::Pattern{candidate, -1};
  }
  if (patterns.patterns.empty()) {
    return core::Pattern{};
  }
  return core::findBestPatternMatch(patterns.patterns, candidate);
}

// If you import from "." inside a containing directory "/foo", the result of `tspath.NormalizePath` would be "/foo",
// but this loses the information that `foo` is a directory and we intended to look inside of it. The Node CommonJS
// resolution algorithm doesn't call this out (https://nodejs.org/api/modules.html#all-together), but it seems that
// module paths ending in `.` are actually normalized to `./` before proceeding with the resolution algorithm.
ResolutionCandidate normalizePathForCJSResolution(const tspath::RootedDirectoryPath& containingDirectory,
                                                  std::string_view moduleName) {
  std::string_view trimmedModuleName = moduleName;
  while (!trimmedModuleName.empty() && tspath::isAnyDirectorySeparator(trimmedModuleName.back())) {
    trimmedModuleName.remove_suffix(1);
  }
  size_t lastSeparator = trimmedModuleName.find_last_of("/\\");
  std::string_view lastPart =
      lastSeparator == std::string_view::npos ? trimmedModuleName : trimmedModuleName.substr(lastSeparator + 1);
  ResolutionCandidate candidate = resolutionCandidateFromDirectoryPath(containingDirectory, moduleName);
  bool directoryOnly = trimmedModuleName.size() != moduleName.size() || lastPart == "." || lastPart == ".." ||
                       tspath::hasTrailingDirectorySeparator(candidate.path.asString());
  candidate.directoryOnly = directoryOnly;
  return candidate;
}

bool matchesPatternWithTrailer(std::string_view target, std::string_view name) {
  if (target.ends_with("*")) {
    return false;
  }
  size_t star = target.find('*');
  if (star == std::string_view::npos) {
    return false;
  }
  return name.starts_with(target.substr(0, star)) && name.ends_with(target.substr(star + 1));
}

// True if `extension` is one of the supported `extensions`.
bool extensionIsOk(Extensions extensions, std::string_view extension) {
  return (core::hasFlag(extensions, Extensions::JavaScript) &&
          (extension == tspath::extensionJs || extension == tspath::extensionJsx || extension == tspath::extensionMjs ||
           extension == tspath::extensionCjs)) ||
         (core::hasFlag(extensions, Extensions::TypeScript) &&
          (extension == tspath::extensionTs || extension == tspath::extensionTsx || extension == tspath::extensionMts ||
           extension == tspath::extensionCts)) ||
         (core::hasFlag(extensions, Extensions::Declaration) &&
          (extension == tspath::extensionDts || extension == tspath::extensionDmts ||
           extension == tspath::extensionDcts)) ||
         (core::hasFlag(extensions, Extensions::Json) && extension == tspath::extensionJson);
}

class FileSystemResolutionHost final : public ResolutionHost {
 public:
  FileSystemResolutionHost(vfs::FS& fs, tspath::RootedDirectoryPath currentDirectory)
      : fs_(fs), currentDirectory_(std::move(currentDirectory)) {}
  vfs::FS& fs() override { return fs_; }
  tspath::RootedDirectoryPath getCurrentDirectory() override { return currentDirectory_; }

 private:
  vfs::FS& fs_;
  tspath::RootedDirectoryPath currentDirectory_;
};

}  // namespace

std::shared_ptr<ResolvedModule> resolveConfig(std::string_view moduleName, const tspath::RootedFilePath& containingFile,
                                              vfs::FS& fs) {
  FileSystemResolutionHost host(fs, containingFile.directory());
  auto options = std::make_shared<core::CompilerOptions>();
  options->moduleResolution = core::ModuleResolutionKind::NodeNext;
  ResolverOptions resolverOptions;
  resolverOptions.host = &host;
  resolverOptions.compilerOptions = std::move(options);
  std::shared_ptr<DefaultResolver> resolver = newResolver(resolverOptions);
  return resolver->resolveConfig(moduleName, containingFile);
}

std::vector<std::string> getAutomaticTypeDirectiveNames(const core::CompilerOptions& options,
                                                        const tspath::RootedDirectoryPath& baseDirectory, vfs::FS& fs) {
  if (!core::usesWildcardTypes(options)) {
    return std::vector<std::string>(options.types.begin(), options.types.end());
  }

  // Walk the primary type lookup locations
  std::vector<std::string> wildcardMatches;
  auto [typeRoots, fromConfig] = core::getEffectiveTypeRoots(options, baseDirectory);
  for (const tspath::RootedDirectoryPath& root : typeRoots) {
    if (fs.directoryExists(root)) {
      vfs::EntriesPtr entries = fs.getAccessibleEntries(root);
      for (const std::string& typeDirectivePath : entries->directories) {
        tspath::RootedDirectoryPath typeDirectiveDirectory = root.resolveDirectory(typeDirectivePath);
        tspath::RootedFilePath packageJsonPath = typeDirectiveDirectory.resolveFile("package.json");
        bool isNotNeededPackage = false;
        if (fs.fileExists(packageJsonPath)) {
          std::optional<std::string> contents = fs.readFile(packageJsonPath);
          packagejson::Fields packageJsonContent;
          packagejson::parse(contents.value_or(""), packageJsonContent);
          // `types-publisher` sometimes creates packages with `"typings": null` for packages that don't provide
          // their own types. See `createNotNeededPackageJSON` in the types-publisher` repo.
          isNotNeededPackage = packageJsonContent.typings.null;
        }
        if (!isNotNeededPackage) {
          std::string baseFileName(typeDirectiveDirectory.asPath().baseName());
          if (!baseFileName.starts_with(".")) {
            wildcardMatches.push_back(std::move(baseFileName));
          }
        }
      }
    }
  }

  // Order potentially matters in program construction, so substitute
  // in the wildcard in the position it was specified in the types array
  std::vector<std::string> result;
  for (const std::string& t : options.types) {
    if (t == "*") {
      result.insert(result.end(), wildcardMatches.begin(), wildcardMatches.end());
    } else {
      result.push_back(t);
    }
  }
  // Go core.Deduplicate: keep the first occurrence of each name.
  std::vector<std::string> deduplicated;
  std::unordered_set<std::string> seen;
  for (std::string& name : result) {
    if (seen.insert(name).second) {
      deduplicated.push_back(std::move(name));
    }
  }
  return deduplicated;
}

}  // namespace tspp::module
