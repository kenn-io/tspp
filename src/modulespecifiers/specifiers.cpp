// Port of tsc/internal/modulespecifiers/specifiers.go, for compiler-generated module specifiers.
#include "modulespecifiers/internal.hpp"

#include "ast/symbol.hpp"
#include "ast/utilities.hpp"
#include "core/assert.hpp"
#include "stringutil/compare.hpp"
#include "tsoptions/tsoptions.hpp"

namespace tspp::modulespecifiers {
using core::CompilerOptions;
using core::ResolutionMode;
using tspath::CaseSensitivity;
using tspath::ModuleSpecifier;
using tspath::RelativePath;
using tspath::RootedDirectoryPath;
using tspath::RootedFilePath;

namespace {
struct Info {
  CaseSensitivity caseSensitivity;
  RootedFilePath importingSourceFileName;
  RootedDirectoryPath sourceDirectory;
};
using PathsMap = collections::OrderedMap<std::string, core::Slice<std::string>>;
using Endings = std::vector<ModuleSpecifierEnding>;
using Host = ModuleSpecifierGenerationHost;
using Ending = ModuleSpecifierEnding;
struct PkgJsonDirAttemptResult {
  RootedFilePath moduleFileToTry;
  RootedDirectoryPath packageRootDirectory;
  bool blockedByExports = false;
  ModuleSpecifier verbatimFromExports;
};
std::pair<ModuleSpecifier, ast::Symbol*> tryGetModuleNameFromAmbientModule(ast::Symbol*, const CheckerShape&);
Info getInfo(const RootedFilePath&, Host&);
std::vector<ModulePath> getAllModulePathsWorker(const Info&, const RootedFilePath&, Host&);
ModuleSpecifiersResult computeModuleSpecifiers(const std::vector<ModulePath>&, const CompilerOptions&, ast::SourceFile*,
                                               Host&, UserPreferences, ModuleSpecifierOptions);
ModuleSpecifier getLocalModuleSpecifier(const RootedFilePath&, const Info&, const CompilerOptions&, Host&,
                                        ResolutionMode, const ModuleSpecifierPreferences&, bool);
ModuleSpecifier tryGetModuleNameFromRootDirs(const core::Slice<RootedDirectoryPath>&, const RootedFilePath&,
                                             const RootedDirectoryPath&, const Endings&, const CompilerOptions&, Host&);
ModuleSpecifier tryGetModuleNameAsNodeModule(const ModulePath&, const Info&, ast::SourceFile*, Host&,
                                             const CompilerOptions&, UserPreferences, ResolutionMode);
PkgJsonDirAttemptResult tryDirectoryWithPackageJson(const RootedDirectoryPath&, const RootedDirectoryPath&,
                                                    std::string_view, const ModulePath&, ast::SourceFile*, Host&,
                                                    ResolutionMode, const CompilerOptions&, const Endings&);
ModuleSpecifier tryGetModuleNameFromExports(const CompilerOptions&, Host&, const RootedFilePath&,
                                            const RootedDirectoryPath&, std::string_view,
                                            const packagejson::ExportsOrImports&, const std::vector<std::string>&);
ModuleSpecifier tryGetModuleNameFromPackageJsonImports(const RootedFilePath&, const RootedDirectoryPath&,
                                                       const CompilerOptions&, Host&, ResolutionMode, bool);
std::string tryGetModuleNameFromPaths(std::string_view, const RootedFilePath&, const PathsMap&, const Endings&,
                                      const RootedDirectoryPath&, Host&, const CompilerOptions&);
}  // namespace

ModuleSpecifiersResult getModuleSpecifiers(ast::Symbol* moduleSymbol, const CheckerShape& checker,
                                           const CompilerOptions& options, ast::SourceFile* importingFile, Host& host,
                                           UserPreferences prefs, ModuleSpecifierOptions specifierOptions) {
  auto [ambient, symbol] = tryGetModuleNameFromAmbientModule(moduleSymbol, checker);
  if (!ambient.empty()) {
    return {{ambient}, ResultKind::Ambient, symbol};
  }
  auto* file = ast::getSourceFileOfModule(moduleSymbol);
  if (!file) {
    return {};
  }
  auto name = host.getSourceOfProjectReferenceIfOutputIncluded(file->fileName(), file->parseOptions.pathKey);
  return getModuleSpecifiersForFileWithInfo(importingFile, name, options, host, prefs, specifierOptions);
}

ModuleSpecifiersResult getModuleSpecifiersForFileWithInfo(ast::SourceFile* importingFile,
                                                          const RootedFilePath& moduleFileName,
                                                          const CompilerOptions& options, Host& host,
                                                          UserPreferences prefs,
                                                          ModuleSpecifierOptions specifierOptions) {
  auto name =
      host.getSourceOfProjectReferenceIfOutputIncluded(importingFile->fileName(), importingFile->parseOptions.pathKey);
  auto paths = getAllModulePathsWorker(getInfo(name, host), moduleFileName, host);
  return computeModuleSpecifiers(paths, options, importingFile, host, prefs, specifierOptions);
}

namespace {
std::pair<ModuleSpecifier, ast::Symbol*> tryGetModuleNameFromAmbientModule(ast::Symbol* moduleSymbol,
                                                                           const CheckerShape& checker) {
  for (auto* decl : moduleSymbol->declarations()) {
    if (ast::isModuleWithStringLiteralName(decl) &&
        (!ast::isModuleAugmentationExternal(decl) || !tspath::isExternalModuleNameRelative(decl->name()->text()))) {
      return {ModuleSpecifier(decl->name()->text()), moduleSymbol};
    }
  }
  // A namespace exported with 'export =' from an ambient module uses the enclosing module's name.
  for (auto* decl : moduleSymbol->declarations()) {
    if (!ast::isModuleDeclaration(decl)) {
      continue;
    }
    auto* container = ast::findAncestor(decl, [](ast::Node* n) { return ast::isModuleWithStringLiteralName(n); });
    if (!container || !container->parent || !ast::isSourceFile(container->parent)) {
      continue;
    }
    auto* symbol = ast::nodeSymbol(container);
    auto* exported = ast::symbolTableGet(symbol->exports(), ast::internalSymbolNameExportEquals);
    if (!exported || !exported->valueDeclaration() || !ast::isExportAssignment(exported->valueDeclaration())) {
      continue;
    }
    auto* target = checker.getSymbolAtLocation(exported->valueDeclaration()->expression());
    if (target && core::hasFlag(target->flags(), ast::SymbolFlags::Alias)) {
      target = checker.getAliasedSymbol(target);
    }
    if (target && target == ast::nodeSymbol(decl)) {
      return {ModuleSpecifier(container->name()->text()), symbol};
    }
  }
  return {};
}

Info getInfo(const RootedFilePath& name, Host& host) { return {host.caseSensitivity(), name, name.directory()}; }

std::vector<ModulePath> getAllModulePathsWorker(const Info& info, const RootedFilePath& imported, Host& host) {
  ankerl::unordered_dense::map<RootedFilePath, ModulePath> paths;
  for (const auto& path : getEachFileNameOfModule(info.importingSourceFileName, imported, host, true)) {
    paths[path.fileName] = path;
  }
  std::vector<ModulePath> sorted;
  auto sortGroup = [&](size_t start) {
    std::sort(sorted.begin() + static_cast<ptrdiff_t>(start), sorted.end(),
              [&](const auto& a, const auto& b) { return comparePathsByRedirect(a, b, info.caseSensitivity) < 0; });
  };
  info.sourceDirectory.forEachAncestorDirectory([&](const RootedDirectoryPath& dir) {
    size_t start = sorted.size();
    for (auto it = paths.begin(); it != paths.end();) {
      std::string_view relative;
      if (info.caseSensitivity.trimContainedPath(dir.asString(), it->first.asString(), relative) && !relative.empty()) {
        sorted.push_back(it->second);
        it = paths.erase(it);
      } else {
        ++it;
      }
    }
    sortGroup(start);
    return paths.empty();
  });
  size_t start = sorted.size();
  for (const auto& entry : paths) {
    sorted.push_back(entry.second);
  }
  sortGroup(start);
  return sorted;
}
}  // namespace
bool containsIgnoredPath(const RootedFilePath& fileName) {
  const auto& p = fileName.asString();
  return p.find("/node_modules/.") != p.npos || p.find("/.git") != p.npos || p.find(".#") != p.npos;
}

bool moduleSpecifierContainsNodeModules(const ModuleSpecifier& s) {
  return s.asString().find("/node_modules/") != std::string::npos;
}

std::vector<ModulePath> getEachFileNameOfModule(const RootedFilePath& importing, const RootedFilePath& imported,
                                                Host& host, bool preferSymlinks) {
  const auto cs = host.caseSensitivity();
  auto importedPath = cs.pathKey(imported.asPath());
  auto* reference = host.getProjectReferenceFromSource(importedPath);
  RootedFilePath redirect = reference ? reference->outputDts : RootedFilePath{};
  std::vector<RootedFilePath> targets;
  if (!redirect.empty()) {
    targets.push_back(redirect);
  }
  targets.push_back(imported);
  auto redirects = host.getRedirectTargets(importedPath);
  targets.insert(targets.end(), redirects.begin(), redirects.end());
  bool filterIgnored = !std::ranges::all_of(targets, containsIgnoredPath);
  std::vector<ModulePath> results;
  auto addTargets = [&] {
    for (const auto& p : targets) {
      if (!filterIgnored || !containsIgnoredPath(p)) {
        results.push_back({p, p.containsLowercaseDirectorySequence("/node_modules/"), p == redirect});
      }
    }
  };
  if (!preferSymlinks) {
    addTargets();
  }
  const auto& links = host.getSymlinkCache().directoriesByRealpath();
  auto globalCache = host.getGlobalTypingsCacheLocation();
  imported.directory().forEachAncestorDirectory([&](const RootedDirectoryPath& dir) {
    if (auto it = links.find(cs.pathKey(dir.asPath())); it != links.end()) {
      if (cs.containsFilePath(dir, importing)) {
        return true;
      }
      for (const auto& p : targets) {
        RelativePath relative;
        if (!cs.relativeFilePathFromDirectory(dir, p, relative)) {
          continue;
        }
        for (const auto& link : it->second) {
          auto option = link.resolveRelativeFile(relative);
          results.push_back({option, option.containsLowercaseDirectorySequence("/node_modules/"), p == redirect});
          filterIgnored = true;
        }
      }
    }
    return dir == globalCache;
  });
  if (preferSymlinks) {
    addTargets();
  }
  return results;
}

namespace {
ModuleSpecifiersResult computeModuleSpecifiers(const std::vector<ModulePath>& paths, const CompilerOptions& options,
                                               ast::SourceFile* importingFile, Host& host, UserPreferences prefs,
                                               ModuleSpecifierOptions specifierOptions) {
  auto info = getInfo(importingFile->fileName(), host);
  auto preferences = getModuleSpecifierPreferences(prefs, host, options, importingFile);
  auto importMode = specifierOptions.overrideImportMode;
  if (importMode == core::resolutionModeNone) {
    importMode = host.getDefaultResolutionModeForFile(importingFile);
  }
  for (const auto& path : paths) {
    auto targetPath = info.caseSensitivity.pathKey(path.fileName.asPath());
    for (auto* spec : importingFile->imports) {
      auto resolved = host.getResolvedModuleFromModuleSpecifier(importingFile, spec);
      if (!resolved || !resolved->isResolved() || resolved->resolvedPath != targetPath) {
        continue;
      }
      if (preferences.relativePreference == RelativePreferenceKind::NonRelative &&
          tspath::pathIsRelative(spec->text())) {
        break;
      }
      auto mode = host.getModeForUsageLocation(importingFile, spec);
      if (mode != importMode && mode != core::resolutionModeNone && importMode != core::resolutionModeNone) {
        break;
      }
      return {{ModuleSpecifier(spec->text())}, ResultKind::None};
    }
  }
  bool inNodeModules = std::ranges::any_of(paths, &ModulePath::isInNodeModules);
  std::vector<ModuleSpecifier> pathsSpecifiers, redirectSpecifiers, nodeModulesSpecifiers, relativeSpecifiers;
  for (const auto& path : paths) {
    ModuleSpecifier specifier;
    if (path.isInNodeModules) {
      specifier = tryGetModuleNameAsNodeModule(path, info, importingFile, host, options, prefs,
                                               specifierOptions.overrideImportMode);
    }
    if (!specifier.empty()) {
      nodeModulesSpecifiers.push_back(specifier);
      if (path.isRedirect) {
        return {std::move(nodeModulesSpecifiers), ResultKind::NodeModules};
      }
    }
    auto local = getLocalModuleSpecifier(path.fileName, info, options, host, importMode, preferences,
                                         path.isRedirect || !specifier.empty());
    if (local.empty()) {
      continue;
    }
    if (path.isRedirect) {
      redirectSpecifiers.push_back(local);
    } else if (pathIsBareSpecifier(local)) {
      if (moduleSpecifierContainsNodeModules(local)) {
        relativeSpecifiers.push_back(local);
      } else {
        pathsSpecifiers.push_back(local);
      }
    } else if (!inNodeModules || path.isInNodeModules) {
      // Keep the sibling node_modules path so the declaration builder can diagnose TS2742.
      relativeSpecifiers.push_back(local);
    }
  }
  if (!pathsSpecifiers.empty()) {
    return {std::move(pathsSpecifiers), ResultKind::Paths};
  }
  if (!redirectSpecifiers.empty()) {
    return {std::move(redirectSpecifiers), ResultKind::Redirect};
  }
  if (!nodeModulesSpecifiers.empty()) {
    return {std::move(nodeModulesSpecifiers), ResultKind::NodeModules};
  }
  return {std::move(relativeSpecifiers), ResultKind::Relative};
}

ModuleSpecifier getLocalModuleSpecifier(const RootedFilePath& file, const Info& info, const CompilerOptions& options,
                                        Host& host, ResolutionMode mode, const ModuleSpecifierPreferences& preferences,
                                        bool pathsOnly) {
  if (pathsOnly && !options.paths) {
    return {};
  }
  const auto& roots = core::getEffectiveRootDirs(options);
  const auto& sourceDir = info.sourceDirectory;
  auto cs = host.caseSensitivity();
  auto endings = preferences.getAllowedEndingsInPreferredOrder(mode);
  ModuleSpecifier relative;
  if (!roots.empty()) {
    relative = tryGetModuleNameFromRootDirs(roots, file, sourceDir, endings, options, host);
  }
  if (relative.empty()) {
    RelativePath fromSource;
    auto specifier = cs.relativePathFromDirectory(sourceDir, file, fromSource) ? fromSource.asModuleSpecifier()
                                                                               : file.asModuleSpecifier();
    relative = processEnding(specifier, file, endings, options, host);
  }
  if ((!options.paths && !core::getResolvePackageJsonImports(options)) ||
      preferences.relativePreference == RelativePreferenceKind::Relative) {
    return pathsOnly ? ModuleSpecifier{} : relative;
  }
  auto base = core::getPathsBasePath(options, host.baseDirectory());
  if (base.empty()) {
    base = host.baseDirectory();
  }
  RelativePath fromBase;
  if (!cs.relativePathFromDirectory(base, file, fromBase) || fromBase.empty()) {
    return pathsOnly ? ModuleSpecifier{} : relative;
  }
  ModuleSpecifier nonRelative;
  if (!pathsOnly) {
    nonRelative =
        tryGetModuleNameFromPackageJsonImports(file, sourceDir, options, host, mode, prefersTsExtension(endings));
  }
  if (nonRelative.empty() && options.paths) {
    nonRelative = ModuleSpecifier(
        tryGetModuleNameFromPaths(fromBase.asString(), file, *options.paths, endings, base, host, options));
  }
  if (pathsOnly) {
    return nonRelative;
  }
  if (nonRelative.empty()) {
    return relative;
  }
  if (!tspath::pathIsRelative(nonRelative.asString())) {
    if (preferences.relativePreference == RelativePreferenceKind::NonRelative) {
      return nonRelative;
    }
    if (preferences.relativePreference == RelativePreferenceKind::ExternalNonRelative) {
      auto project = options.configFilePath.empty() ? host.baseDirectory() : options.configFilePath.directory();
      if (cs.containsPath(project, sourceDir.asPath()) != cs.containsFilePath(project, file)) {
        return nonRelative;
      }
      if (!packageJsonPathsAreEqual(host.getNearestAncestorDirectoryWithPackageJson(file.directory()),
                                    host.getNearestAncestorDirectoryWithPackageJson(sourceDir), cs)) {
        return nonRelative;
      }
      return relative;
    }
  }
  return nonRelative.asString().starts_with("..") ||
                 countPathComponents(relative.asString()) < countPathComponents(nonRelative.asString())
             ? relative
             : nonRelative;
}
}  // namespace

ModuleSpecifier processEnding(const ModuleSpecifier& specifier, const RootedFilePath& file, const Endings& endings,
                              const CompilerOptions& options, Host& host) {
  const auto& name = specifier.asString();
  if (name.ends_with(".json") || name.ends_with(".mjs") || name.ends_with(".cjs")) {
    return specifier;
  }
  auto stem = tspath::removeFileExtension(name);
  if (stem == name) {
    return specifier;
  }
  if ((tspath::fileExtensionIs(name, ".mts") || tspath::fileExtensionIs(name, ".cts")) && prefersTsExtension(endings)) {
    return specifier;
  }
  if (name.ends_with(".d.mts") || name.ends_with(".d.cts")) {
    return ModuleSpecifier(stem + getJSExtensionForDeclarationFileExtension(tspath::getDeclarationFileExtension(name)));
  }
  if (name.ends_with(".mts") || name.ends_with(".cts")) {
    return ModuleSpecifier(stem + getJSExtensionForFile(name, options));
  }
  if (auto real = tryGetRealFileNameForNonJSDeclarationFileName(name); !real.empty()) {
    return ModuleSpecifier(real);
  }
  switch (endings.front()) {
    case Ending::Minimal:
      if (stem.ends_with("/index") &&
          !tryGetAnyFileFromPath(host, tspath::rootedFilePathFromPath(file.directory().asPath()))) {
        stem.resize(stem.size() - 6);
      }
      return ModuleSpecifier(stem);
    case Ending::Index:
      return ModuleSpecifier(stem);
    case Ending::JsExtension:
      return ModuleSpecifier(stem + getJSExtensionForFile(name, options));
    case Ending::TsExtension:
      if (tspath::isDeclarationFileName(name)) {
        auto extensionless =
            std::ranges::find_if(endings, [](auto e) { return e == Ending::Index || e == Ending::Minimal; });
        auto js = std::ranges::find(endings, Ending::JsExtension);
        if (js != endings.end() && extensionless < js) {
          return ModuleSpecifier(stem);
        }
        return ModuleSpecifier(stem + getJSExtensionForFile(name, options));
      }
      return specifier;
  }
  core::fatal("invalid ending");
}

namespace {
ModuleSpecifier tryGetModuleNameFromRootDirs(const core::Slice<RootedDirectoryPath>& roots, const RootedFilePath& file,
                                             const RootedDirectoryPath& source, const Endings& endings,
                                             const CompilerOptions& options, Host& host) {
  auto cs = host.caseSensitivity();
  auto targets = getPathsRelativeToRootDirs(file, roots, cs);
  if (targets.empty()) {
    return {};
  }
  auto sources = getPathsRelativeToRootDirs(tspath::rootedFilePathFromPath(source.asPath()), roots, cs);
  ModuleSpecifier shortest;
  ptrdiff_t shortestCount = 0;
  for (const auto& s : sources) {
    for (const auto& t : targets) {
      auto candidate =
          RelativePath(tspath::relativePathFromNormalizedPaths(s.asString(), t.asString(), cs)).asModuleSpecifier();
      auto count = std::ranges::count(candidate.asString(), '/');
      if (shortest.empty() || count < shortestCount) {
        shortest = candidate;
        shortestCount = count;
      }
    }
  }
  return shortest.empty() ? shortest : processEnding(shortest, file, endings, options, host);
}

ModuleSpecifier tryGetModuleNameAsNodeModule(const ModulePath& path, const Info& info, ast::SourceFile* importingFile,
                                             Host& host, const CompilerOptions& options, UserPreferences prefs,
                                             ResolutionMode mode) {
  auto parts = getNodeModulePathParts(path.fileName);
  if (!parts) {
    return {};
  }
  auto cs = host.caseSensitivity();
  auto cache = host.getGlobalTypingsCacheLocation();
  if (!cs.containsPath(parts->topLevelNodeModulesSearchRoot, info.sourceDirectory.asPath()) ||
      (!cache.empty() && cs.containsPath(parts->topLevelNodeModulesSearchRoot, cache.asPath()))) {
    return {};
  }
  auto endings = getModuleSpecifierPreferences(prefs, host, options, importingFile)
                     .getAllowedEndingsInPreferredOrder(core::resolutionModeNone);
  bool isPackageRootPath = false;
  ModuleSpecifier specifier;
  if (parts->isDirectNodeModulesFile) {
    specifier = processEnding(path.fileName.asModuleSpecifier(), path.fileName, endings, options, host);
  } else {
    RootedFilePath moduleFileName;
    auto root = parts->packageRootDirectory;
    std::string_view relative = parts->packageRelativePath.asString();
    for (;;) {
      RelativePath packagePath;
      if (!root.asPath().relativeTo(parts->topLevelNodeModulesDirectory, packagePath)) {
        return {};
      }
      auto result = tryDirectoryWithPackageJson(root, parts->packageRootDirectory, packagePath.asString(), path,
                                                importingFile, host, mode, options, endings);
      if (result.blockedByExports) {
        return {};
      }
      if (!result.verbatimFromExports.empty()) {
        return result.verbatimFromExports;
      }
      if (!result.packageRootDirectory.empty()) {
        specifier = ModuleSpecifier(result.packageRootDirectory.asString());
        isPackageRootPath = true;
        break;
      }
      if (moduleFileName.empty()) {
        moduleFileName = result.moduleFileToTry;
      }
      auto slash = relative.find('/');
      if (slash == relative.npos) {
        specifier = processEnding(moduleFileName.asModuleSpecifier(), moduleFileName, endings, options, host);
        break;
      }
      root = root.resolveDirectory(relative.substr(0, slash));
      relative.remove_prefix(slash + 1);
    }
  }
  if (path.isRedirect && !isPackageRootPath) {
    return {};
  }
  auto prefix = tspath::ensureTrailingDirectorySeparator(parts->topLevelNodeModulesDirectory.asString());
  if (!specifier.asString().starts_with(prefix)) {
    return {};
  }
  return ModuleSpecifier(
      module::getPackageNameFromTypesPackageName(std::string_view(specifier.asString()).substr(prefix.size())));
}

PkgJsonDirAttemptResult tryDirectoryWithPackageJson(const RootedDirectoryPath& root, const RootedDirectoryPath& base,
                                                    std::string_view packageName, const ModulePath& path,
                                                    ast::SourceFile* importingFile, Host& host, ResolutionMode mode,
                                                    const CompilerOptions& options, const Endings& endings) {
  auto file = path.fileName;
  auto entry = host.getPackageJsonInfo(root.resolveFile("package.json"));
  if (!entry) {
    RelativePath relative;
    TSPP_ASSERT(file.relativeTo(base, relative), "file lies outside package root");
    auto& name = relative.asString();
    if (name == "index.d.ts" || name == "index.js" || name == "index.ts" || name == "index.tsx") {
      return {.moduleFileToTry = file, .packageRootDirectory = root};
    }
    return {.moduleFileToTry = file};
  }
  auto& json = *entry->contents;
  auto& fields = json.fields;
  if (core::getResolvePackageJsonExports(options) && fields.exports.isPresent()) {
    if (mode == core::resolutionModeNone) {
      mode = host.getDefaultResolutionModeForFile(importingFile);
    }
    auto ext = file.extension();
    if (ext == ".cjs" || ext == ".cts" || ext == ".d.cts") {
      mode = core::resolutionModeCommonJS;
    }
    if (ext == ".mjs" || ext == ".mts" || ext == ".d.mts") {
      mode = core::resolutionModeESM;
    }
    auto fromExports =
        tryGetModuleNameFromExports(options, host, file, root, module::getPackageNameFromTypesPackageName(packageName),
                                    fields.exports, module::getConditions(options, mode));
    if (!fromExports.empty()) {
      return {.verbatimFromExports = fromExports};
    }
    return {.moduleFileToTry = file, .blockedByExports = true};
  }
  bool blocked = false;
  std::shared_ptr<PathsMap> paths;
  if (fields.typesVersions.type == packagejson::JSONValueType::Object) {
    paths = json.getVersionPaths(nullptr).getPaths();
  }
  if (paths) {
    RelativePath relative;
    TSPP_ASSERT(file.relativeTo(root, relative), "file lies outside package root");
    auto fromPaths = tryGetModuleNameFromPaths(relative.asString(), file, *paths, endings, root, host, options);
    if (fromPaths.empty()) {
      blocked = true;
    } else {
      file = root.resolveFile(fromPaths);
    }
  }
  std::string_view main = "index.js";
  if (fields.typings.valid) {
    main = fields.typings.value;
  } else if (fields.types.valid) {
    main = fields.types.value;
  } else if (fields.main.valid) {
    main = fields.main.value;
  }
  if (!main.empty() && !(blocked && module::matchesAnyPath(paths, main)) &&
      isPackageMainFile(file, root, main, fields.type.value, host.caseSensitivity())) {
    return {.moduleFileToTry = file, .packageRootDirectory = root};
  }
  return {.moduleFileToTry = file};
}
}  // namespace
bool isPackageMainFile(const RootedFilePath& file, const RootedDirectoryPath& root, std::string_view main,
                       std::string_view type, CaseSensitivity cs) {
  auto target = root.resolveFile(main);
  if (!tspath::hasTrailingDirectorySeparator(main) &&
      cs.comparePaths(tspath::RootedPath(target.removeFileExtension().asString()),
                      tspath::RootedPath(file.removeFileExtension().asString())) == 0) {
    return true;
  }
  return type != "module" && !file.extensionIsOneOf(tspath::extensionsNotSupportingExtensionlessResolution) &&
         cs.comparePaths(file.directory().asPath(), target.asPath()) == 0 &&
         tspath::removeFileExtension(file.baseName()) == "index";
}

namespace {
MatchingMode matchingMode(std::string_view key) {
  if (key.ends_with("/")) {
    return MatchingMode::Directory;
  }
  if (key.find('*') != key.npos) {
    return MatchingMode::Pattern;
  }
  return MatchingMode::Exact;
}

ModuleSpecifier tryGetModuleNameFromExports(const CompilerOptions& options, Host& host, const RootedFilePath& file,
                                            const RootedDirectoryPath& directory, std::string_view name,
                                            const packagejson::ExportsOrImports& exports,
                                            const std::vector<std::string>& conditions) {
  if (exports.isSubpaths()) {
    const auto& object = exports.asObject();
    for (const auto& key : object.keys()) {
      auto subName = tspath::resolvePathWithoutTrailingDirectorySeparator(name, {key});
      auto result = tryGetModuleNameFromExportsOrImports(options, host, file, directory, subName, object.valueAt(key),
                                                         conditions, matchingMode(key), false, false);
      if (!result.empty()) {
        return ModuleSpecifier(result);
      }
    }
  }
  return ModuleSpecifier(tryGetModuleNameFromExportsOrImports(options, host, file, directory, name, exports, conditions,
                                                              MatchingMode::Exact, false, false));
}

ModuleSpecifier tryGetModuleNameFromPackageJsonImports(const RootedFilePath& file, const RootedDirectoryPath& source,
                                                       const CompilerOptions& options, Host& host, ResolutionMode mode,
                                                       bool preferTs) {
  if (!core::getResolvePackageJsonImports(options)) {
    return {};
  }
  auto directory = host.getNearestAncestorDirectoryWithPackageJson(source);
  if (directory.empty()) {
    return {};
  }
  auto info = host.getPackageJsonInfo(directory.resolveFile("package.json"));
  if (!info || info->contents->fields.imports.type != packagejson::JSONValueType::Object) {
    return {};
  }
  const auto& imports = info->contents->fields.imports.asObject();
  auto conditions = module::getConditions(options, mode);
  auto resolution = core::getModuleResolutionKind(options);
  for (const auto& key : imports.keys()) {
    if (key == "#" || key == "#/" || !key.starts_with("#")) {
      continue;
    }
    if (key.starts_with("#/") && resolution != core::ModuleResolutionKind::NodeNext &&
        resolution != core::ModuleResolutionKind::Bundler) {
      continue;
    }
    auto name = tryGetModuleNameFromExportsOrImports(options, host, file, directory, key, imports.valueAt(key),
                                                     conditions, matchingMode(key), true, preferTs);
    if (!name.empty()) {
      return ModuleSpecifier(name);
    }
  }
  return {};
}

struct SpecPair {
  Ending ending;
  ModuleSpecifier value;
};

bool validateEnding(const SpecPair&, std::string_view, const RootedFilePath&, const CompilerOptions&, Host&);
std::string tryGetModuleNameFromPaths(std::string_view relativeToBaseUrl, const RootedFilePath& file,
                                      const PathsMap& paths, const Endings& endings, const RootedDirectoryPath& base,
                                      Host& host, const CompilerOptions& options) {
  auto cs = host.caseSensitivity();
  for (const auto& key : paths.keys()) {
    for (const auto& value : paths.valueAt(key)) {
      auto normalized = tspath::normalizePath(value);
      auto pattern = resolvePathPatternIfInSameVolume(normalized, base, cs);
      if (pattern.empty()) {
        pattern = normalized;
      }
      auto star = pattern.find('*');
      std::vector<SpecPair> candidates;
      for (auto ending : endings) {
        candidates.push_back(
            {ending, processEnding(ModuleSpecifier(relativeToBaseUrl), file, {ending}, options, host)});
      }
      // A mapping that spells an extension can match the unsubstituted file name.
      if (!tspath::tryGetExtensionFromPath(pattern).empty()) {
        candidates.push_back({Ending::JsExtension, ModuleSpecifier(relativeToBaseUrl)});
      }
      for (const auto& candidate : candidates) {
        std::string_view text = candidate.value.asString();
        if (star != pattern.npos) {
          auto prefix = std::string_view(pattern).substr(0, star), suffix = std::string_view(pattern).substr(star + 1);
          if (stringutil::hasPrefixAndSuffixWithoutOverlap(text, prefix, suffix, cs.isCaseSensitive()) &&
              validateEnding(candidate, relativeToBaseUrl, file, options, host)) {
            auto matched = text.substr(star, text.size() - star - suffix.size());
            if (!tspath::pathIsRelative(matched)) {
              return replaceFirstStar(key, matched);
            }
          }
        } else if (pattern == text && validateEnding(candidate, relativeToBaseUrl, file, options, host)) {
          return key;
        }
      }
    }
  }
  return {};
}

bool validateEnding(const SpecPair& c, std::string_view relative, const RootedFilePath& file,
                    const CompilerOptions& options, Host& host) {
  return c.ending != Ending::Minimal ||
         c.value == processEnding(ModuleSpecifier(relative), file, {c.ending}, options, host);
}
}  // namespace

std::string tryGetModuleNameFromExportsOrImports(const CompilerOptions& options, Host& host,
                                                 const RootedFilePath& target, const RootedDirectoryPath& directory,
                                                 std::string_view name, const packagejson::ExportsOrImports& exports,
                                                 const std::vector<std::string>& conditions, MatchingMode mode,
                                                 bool isImports, bool preferTs) {
  using ValueType = packagejson::JSONValueType;
  switch (exports.type) {
    case ValueType::String: {
      const auto& value = exports.asString();
      RootedFilePath output, declaration, swapped;
      if (isImports) {
        output = outputpaths::getOutputJSFileNameWorker(target, options, host);
        declaration = outputpaths::getOutputDeclarationFileNameWorker(target, options, host);
      }
      if (tspath::hasTSFileExtension(target.asString())) {
        swapped =
            target.removeFileExtension().appendSuffix(module::tryGetJSExtensionForFile(target.asString(), options));
      }
      bool canTryTs = preferTs && target.hasImplementationTSFileExtension();
      auto cs = host.caseSensitivity();
      switch (mode) {
        case MatchingMode::Exact: {
          if (tspath::hasTrailingDirectorySeparator(value)) {
            return {};
          }
          auto resolved = directory.resolveFile(value);
          const RootedFilePath* candidates[] = {&swapped, &target, &output, &declaration};
          for (const auto* candidate : candidates) {
            if (!candidate->empty() && cs.compareFilePaths(*candidate, resolved) == 0) {
              return std::string(name);
            }
          }
          break;
        }
        case MatchingMode::Directory: {
          auto resolved = directory.resolveDirectory(tspath::removeTrailingDirectorySeparator(value));
          auto fragmentOf = [&](const RootedFilePath& candidate) {
            RelativePath fragment;
            cs.relativePathFromDirectory(resolved, candidate, fragment);
            return fragment.asString();
          };
          if (canTryTs && cs.containsPath(tspath::rootedDirectoryPathFromPath(target.asPath()), resolved.asPath())) {
            return tspath::resolvePathWithoutTrailingDirectorySeparator(name, {value, fragmentOf(target)});
          }
          if (!swapped.empty() && cs.containsFilePath(resolved, swapped)) {
            return tspath::resolvePathWithoutTrailingDirectorySeparator(name, {value, fragmentOf(swapped)});
          }
          if (!canTryTs && cs.containsFilePath(resolved, target)) {
            return tspath::resolvePathWithoutTrailingDirectorySeparator(name, {value, fragmentOf(target)});
          }
          if (!output.empty() && cs.containsFilePath(resolved, output)) {
            return tspath::combinePaths(name, fragmentOf(output));
          }
          if (!declaration.empty() && cs.containsFilePath(resolved, declaration)) {
            return tspath::combinePaths(
                name, tspath::changeExtension(fragmentOf(declaration),
                                              getJSExtensionForFile(declaration.asString(), options)));
          }
          break;
        }
        case MatchingMode::Pattern: {
          auto pattern = tspath::resolvePath(directory.asString(), {value});
          auto star = pattern.find('*');
          auto prefix = std::string_view(pattern).substr(0, star);
          auto suffix = star == pattern.npos ? std::string_view{} : std::string_view(pattern).substr(star + 1);
          const RootedFilePath* candidates[] = {canTryTs ? &target : nullptr, &swapped, canTryTs ? nullptr : &target,
                                                &output, &declaration};
          for (auto* candidate : candidates) {
            if (!candidate || candidate->empty()) {
              continue;
            }
            std::string_view path = candidate->asString();
            if (!stringutil::hasPrefixAndSuffixWithoutOverlap(path, prefix, suffix, cs.isCaseSensitive())) {
              continue;
            }
            auto result =
                replaceFirstStar(name, path.substr(prefix.size(), path.size() - prefix.size() - suffix.size()));
            if (candidate != &declaration) {
              return result;
            }
            auto ext = module::tryGetJSExtensionForFile(declaration.asString(), options);
            if (!ext.empty()) {
              return tspath::changeFullExtension(result, ext);
            }
          }
          break;
        }
      }
      break;
    }
    case ValueType::Array:
      for (const auto& entry : exports.asArray()) {
        auto result = tryGetModuleNameFromExportsOrImports(options, host, target, directory, name, entry, conditions,
                                                           mode, isImports, preferTs);
        if (!result.empty()) {
          return result;
        }
      }
      break;
    case ValueType::Object: {
      const auto& object = exports.asObject();
      auto hasCondition = [&](const std::string& key) {
        return std::ranges::find(conditions, key) != conditions.end();
      };
      for (const auto& key : object.keys()) {
        if (key == "default" || hasCondition(key) ||
            (hasCondition("types") && module::isApplicableVersionedTypesKey(key))) {
          auto result = tryGetModuleNameFromExportsOrImports(
              options, host, target, directory, name, object.valueAt(key), conditions, mode, isImports, preferTs);
          if (!result.empty()) {
            return result;
          }
        }
      }
      break;
    }
    default:
      break;
  }
  return {};
}
}  // namespace tspp::modulespecifiers
