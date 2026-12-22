// Port of tsc/internal/compiler/fileloader.go, without content mappers and tracing spans.

#include <algorithm>

#include <tbb/parallel_for.h>

#include "compiler/loader.hpp"
#include "core/compileroptions.hpp"
#include "core/tristate.hpp"
#include "diagnostics/messages.gen.hpp"
#include "vfs/osvfs/os.hpp"

namespace tspp::compiler {

namespace {

ProcessingDiagnosticPtr explainingDiagnostic(FileIncludeReasonPtr reason, const diagnostics::Message& message,
                                             std::vector<std::string> args) {
  auto explanation = std::make_shared<IncludeExplainingDiagnostic>();
  explanation->diagnosticReason = std::move(reason);
  explanation->message = &message;
  explanation->args = std::move(args);
  auto d = std::make_shared<ProcessingDiagnostic>();
  d->kind = ProcessingDiagnosticKind::ExplainingFileInclude;
  d->explanation = std::move(explanation);
  return d;
}

FileIncludeReasonPtr newFileIncludeReason(FileIncludeKind kind, int index = 0, bool isDefaultLib = false) {
  auto reason = std::make_shared<FileIncludeReason>();
  reason->kind = kind;
  reason->index = index;
  reason->isDefaultLib = isDefaultLib;
  return reason;
}

}  // namespace

std::string joinSupportedExtensions(const tspath::ExtensionGroups& extensions) {
  std::string result = "'";
  bool first = true;
  for (const auto& group : extensions) {
    for (std::string_view extension : group) {
      if (!first) {
        result += "', '";
      }
      first = false;
      result += extension;
    }
  }
  return result + "'";
}

FileLoader::FileLoader(const ProgramOptions& programOptions, bool singleThreaded)
    : opts(programOptions),
      host(*programOptions.host),
      defaultLibraryPath(programOptions.host->defaultLibraryPath()),
      caseSensitivity(programOptions.host->fs().caseSensitivity()),
      supportedExtensions(tsoptions::getSupportedExtensions(*programOptions.config->compilerOptions())),
      supportedExtensionsWithJsonIfResolveJsonModule(tsoptions::getSupportedExtensionsWithJsonIfResolveJsonModule(
          programOptions.config->compilerOptions().get(), supportedExtensions)),
      filesParser(singleThreaded, programOptions.config->compilerOptions()->maxNodeModuleJsDepth.value_or(0)),
      factory(std::make_unique<ast::NodeFactory>()) {}

ProcessedFiles processAllProgramFiles(const ProgramOptions& opts, bool singleThreaded,
                                      std::shared_ptr<module::ResolutionData>& resolutionData,
                                      core::BackgroundWork& cleanup) {
  const core::CompilerOptions& compilerOptions = *opts.config->compilerOptions();
  const std::vector<tspath::RootedFilePath>& rootFiles = opts.config->fileNames();
  auto ownedLoader = std::make_unique<FileLoader>(opts, singleThreaded);
  FileLoader& loader = *ownedLoader;
  loader.rootTasks.reserve(rootFiles.size() + compilerOptions.lib.size());
  loader.addProjectReferenceTasks(singleThreaded);
  module::ResolverOptions resolverOptions;
  resolverOptions.host = loader.projectReferences.host;
  resolverOptions.compilerOptions = opts.config->compilerOptions();
  resolverOptions.typingsLocation = opts.typingsLocation;
  resolverOptions.projectName = opts.projectName;
  loader.resolver = module::newResolver(resolverOptions);
  // Go checks that each root file exists on the calling goroutine.
  loader.rootTasks.resize(rootFiles.size());
  auto addRootFileTask = [&](size_t index) {
    loader.rootTasks[index] =
        loader.newRootFileTask(rootFiles[index], opts.config->rootFileNameForDiagnostic(index), nullptr,
                               newFileIncludeReason(FileIncludeKind::RootFile, static_cast<int>(index)));
  };
  if (singleThreaded) {
    for (size_t index = 0; index < rootFiles.size(); ++index) {
      addRootFileTask(index);
    }
  } else {
    tbb::parallel_for(size_t{0}, rootFiles.size(), addRootFileTask);
  }
  if (!rootFiles.empty() && core::isFalseOrUnknown(compilerOptions.noLib)) {
    if (compilerOptions.lib.isNil()) {
      std::string name = tsoptions::getDefaultLibFileName(compilerOptions);
      LibFilePtr libFile = loader.pathForLibFile(name);
      loader.addRootTask(libFile->path, libFile, newFileIncludeReason(FileIncludeKind::LibFile, 0, true));
    } else {
      for (size_t index = 0; index < compilerOptions.lib.size(); ++index) {
        if (std::optional<std::string> name = tsoptions::getLibFileName(compilerOptions.lib[index])) {
          LibFilePtr libFile = loader.pathForLibFile(*name);
          loader.addRootTask(libFile->path, libFile,
                             newFileIncludeReason(FileIncludeKind::LibFile, static_cast<int>(index)));
        }
        // !!! error on unknown name
      }
    }
  }

  if (!rootFiles.empty() && !opts.skipModuleResolution) {
    loader.addAutomaticTypeDirectiveTasks();
  }

  loader.filesParser.parse(loader, loader.rootTasks);

  ProcessedFiles result = loader.filesParser.getProcessedFiles(loader);
  resolutionData = loader.resolver->getResolutionData();
  if (!singleThreaded) {
    cleanup.run([loader = std::shared_ptr<FileLoader>(std::move(ownedLoader))]() mutable { loader.reset(); });
  }
  return result;
}

void FileLoader::addRootTask(const tspath::RootedFilePath& fileName, LibFilePtr libFile,
                             FileIncludeReasonPtr includeReason) {
  if (core::isTrue(opts.config->compilerOptions()->allowNonTsExtensions) || fileName.hasExtension()) {
    auto task = std::make_unique<ParseTask>();
    task->normalizedFilePath = fileName;
    task->path = caseSensitivity.pathKey(fileName.asPath());
    task->libFile = std::move(libFile);
    task->includeReason = std::move(includeReason);
    rootTasks.push_back(std::move(task));
  }
}

std::unique_ptr<ParseTask> FileLoader::newRootFileTask(const tspath::RootedFilePath& fileName,
                                                       const std::string& referenceText, LibFilePtr libFile,
                                                       FileIncludeReasonPtr includeReason) {
  auto rootTask = std::make_unique<ParseTask>();
  std::optional<SourceFileFromReferenceDiagnostic> diagnostic =
      getSourceFileFromReference(fileName, referenceText, rootTask->normalizedFilePath, rootTask->path);
  rootTask->libFile = std::move(libFile);
  rootTask->includeReason = includeReason;
  if (diagnostic.has_value()) {
    rootTask->normalizedFilePath = fileName;
    rootTask->path = caseSensitivity.pathKey(fileName.asPath());
    rootTask->failedLookup = true;
    rootTask->result = std::make_unique<ParseTaskResult>();
    rootTask->result->processingDiagnostics = {
        explainingDiagnostic(includeReason, *diagnostic->message, std::move(diagnostic->args))};
  }
  return rootTask;
}

void FileLoader::addAutomaticTypeDirectiveTasks() {
  tspath::RootedFilePath containingFileName =
      opts.config->baseDirectory().resolveFile(module::inferredTypesContainingFile);
  auto task = std::make_unique<ParseTask>();
  task->normalizedFilePath = containingFileName;
  task->path = caseSensitivity.pathKey(containingFileName.asPath());
  task->isForAutomaticTypeDirective = true;
  rootTasks.push_back(std::move(task));
}

void FileLoader::resolveAutomaticTypeDirectives(const tspath::RootedFilePath& containingFileName, ParseTask& task) {
  std::vector<std::string> automaticTypeDirectiveNames =
      module::getAutomaticTypeDirectiveNames(*opts.config->compilerOptions(), opts.config->baseDirectory(), host.fs());
  ParseTaskResult& result = *task.result;
  for (const std::string& name : automaticTypeDirectiveNames) {
    // Under node16/nodenext module resolution, load `types`/ata include names as cjs resolution results by passing
    // an `undefined` mode. Under bundler module resolution, this also triggers the "import" condition to be used.
    core::ModuleKind resolutionMode = core::resolutionModeNone;
    auto [resolved, trace] = resolver->resolveTypeReferenceDirective(name, containingFileName, resolutionMode, nullptr);
    result.typeResolutionsInFile[module::ModeAwareCacheKey{.name = name, .mode = resolutionMode}] = resolved;
    result.typeResolutionsTrace.insert(result.typeResolutionsTrace.end(), trace.begin(), trace.end());
    if (resolved->isResolved()) {
      auto reason = std::make_shared<FileIncludeReason>();
      reason->kind = FileIncludeKind::AutomaticTypeDirectiveFile;
      reason->automaticTypeDirective = AutomaticTypeDirectiveFileData{name, resolved->packageId};
      task.addSubTask(
          ResolvedRef{
              .fileName = resolved->resolvedFileName,
              .path = resolved->resolvedPath,
              .increaseDepth = resolved->isExternalLibraryImport,
              .elideOnDepth = false,
              .includeReason = std::move(reason),
              .packageId = resolved->packageId.name.empty() ? std::nullopt
                                                            : std::optional<module::PackageId>(resolved->packageId),
          },
          nullptr);
    } else {
      auto reason = std::make_shared<FileIncludeReason>();
      reason->kind = FileIncludeKind::AutomaticTypeDirectiveFile;
      reason->automaticTypeDirective = AutomaticTypeDirectiveFileData{.typeReference = name};
      result.processingDiagnostics.push_back(
          explainingDiagnostic(std::move(reason), diagnostics::Cannot_find_type_definition_file_for_0, {name}));
    }
  }
}

void FileLoader::addProjectReferenceTasks(bool singleThreaded) {
  projectReferences.mapper = std::make_shared<ProjectReferenceFileMapper>();
  projectReferences.mapper->config = opts.config;
  projectReferences.mapper->useSourceOfProjectReference = opts.canUseProjectReferenceSource();
  projectReferences.ownedHost = std::make_unique<CompilerResolutionHost>(host, opts.config->baseDirectory());
  projectReferences.host = projectReferences.ownedHost.get();
  const std::vector<tspath::RootedFilePath>& projectReferencePaths = opts.config->resolvedProjectReferencePaths();
  if (projectReferencePaths.empty()) {
    return;
  }
  parseProjectReferences(*this, singleThreaded, projectReferencePaths);
}

void FileLoader::sortLibs(std::vector<ast::SourceFile*>& libFiles) const {
  std::stable_sort(libFiles.begin(), libFiles.end(), [this](const ast::SourceFile* f1, const ast::SourceFile* f2) {
    return getDefaultLibFilePriority(f1) < getDefaultLibFilePriority(f2);
  });
}

int FileLoader::getDefaultLibFilePriority(const ast::SourceFile* a) const {
  const std::vector<std::string>& libs = tsoptions::libs();
  if (tspath::RelativePath relative; a->fileName().relativeTo(defaultLibraryPath, relative) && !relative.empty()) {
    std::string_view basename = tspath::getBaseFileNameFromNormalized(relative.asString());
    if (basename == "lib.d.ts" || basename == "lib.es6.d.ts") {
      return 0;
    }
    std::string_view name = basename;
    if (name.starts_with("lib.")) {
      name.remove_prefix(4);
    }
    if (name.ends_with(".d.ts")) {
      name.remove_suffix(5);
    }
    if (auto it = std::find(libs.begin(), libs.end(), name); it != libs.end()) {
      return static_cast<int>(it - libs.begin()) + 1;
    }
  }
  return static_cast<int>(libs.size()) + 2;
}

ast::SourceFileMetaData FileLoader::loadSourceFileMetaData(const tspath::RootedFilePath& fileName) {
  if (opts.skipModuleResolution) {
    return ast::SourceFileMetaData{.impliedNodeFormat = ast::getImpliedNodeFormatForFile(fileName, "")};
  }

  // Reuse loader.resolver directly: it already uses projectReferences.host and shared packageJsonInfoCache,
  // avoiding a fresh DefaultResolver (and its 3 sharded SyncMap caches) on every source file.
  packagejson::InfoCacheEntryPtr packageJsonScope = resolver->getPackageScopeForPath(fileName.directory());
  core::ModuleResolutionKind moduleResolutionKind = core::getModuleResolutionKind(*opts.config->compilerOptions());

  std::string packageJsonType;
  tspath::RootedDirectoryPath packageJsonDirectory;
  if (packagejson::exists(packageJsonScope)) {
    packageJsonDirectory = packageJsonScope->packageDirectory.asDirectoryPath();
    if (const std::string* value = packageJsonScope->contents->fields.type.getValue()) {
      static constexpr std::array<std::string_view, 4> formatExtensions{tspath::extensionMts, tspath::extensionCts,
                                                                        tspath::extensionMjs, tspath::extensionCjs};
      if ((!fileName.extensionIsOneOf(formatExtensions) && core::ModuleResolutionKind::Node16 <= moduleResolutionKind &&
           moduleResolutionKind <= core::ModuleResolutionKind::NodeNext) ||
          fileName.containsLowercaseDirectorySequence("/node_modules/")) {
        packageJsonType = *value;
      }
    }
  }

  core::ModuleKind impliedNodeFormat = ast::getImpliedNodeFormatForFile(fileName, packageJsonType);
  return ast::SourceFileMetaData{
      .packageJsonType = packageJsonType,
      .packageJsonDirectory = packageJsonDirectory,
      .impliedNodeFormat = impliedNodeFormat,
  };
}

ast::SourceFile* FileLoader::parseSourceFile(ParseTask& t) {
  const std::shared_ptr<core::CompilerOptions>& options =
      projectReferences.getCompilerOptionsForFile(t.normalizedFilePath, t.path);
  ast::SourceFileParseOptions parseOptions{
      .fileName = t.normalizedFilePath,
      .pathKey = t.path,
      .externalModuleIndicatorOptions =
          ast::getExternalModuleIndicatorOptions(t.normalizedFilePath, *options, t.result->metadata),
  };
  std::shared_ptr<ast::SourceFile> file = host.getSourceFile(parseOptions);
  if (file == nullptr) {
    return nullptr;
  }
  ast::SourceFile* result = file.get();
  std::lock_guard lock(ownedFilesMu);
  ownedFiles.push_back(std::move(file));
  return result;
}

bool FileLoader::isSupportedExtension(const tspath::PathKey& canonicalFileName) const {
  return std::any_of(
      supportedExtensionsWithJsonIfResolveJsonModule.begin(), supportedExtensionsWithJsonIfResolveJsonModule.end(),
      [&](const std::vector<std::string_view>& extensions) { return canonicalFileName.extensionIsOneOf(extensions); });
}

std::optional<SourceFileFromReferenceDiagnostic> FileLoader::getSourceFileFromReference(
    const tspath::RootedFilePath& fileName, const std::string& referenceText, tspath::RootedFilePath& resolvedFile,
    tspath::PathKey& resolvedPath) {
  const core::CompilerOptions& options = *opts.config->compilerOptions();
  bool allowNonTsExtensions = core::isTrue(options.allowNonTsExtensions);
  std::string diagnosticFileName = tspath::normalizeSlashes(referenceText);
  if (vfs::osvfs::isNetworkPath(fileName.asString())) {
    return SourceFileFromReferenceDiagnostic{&diagnostics::Network_path_0_is_not_supported, {diagnosticFileName}};
  }
  if (fileName.hasExtension()) {
    tspath::PathKey canonicalFileName = caseSensitivity.pathKey(fileName.asPath());
    if (!allowNonTsExtensions && !isSupportedExtension(canonicalFileName)) {
      if (canonicalFileName.hasJSFileExtension()) {
        return SourceFileFromReferenceDiagnostic{
            &diagnostics::File_0_is_a_JavaScript_file_Did_you_mean_to_enable_the_allowJs_option, {diagnosticFileName}};
      }
      return SourceFileFromReferenceDiagnostic{
          &diagnostics::File_0_has_an_unsupported_extension_The_only_supported_extensions_are_1,
          {diagnosticFileName, joinSupportedExtensions(supportedExtensions)}};
    }
    if (!host.fs().fileExists(fileName)) {
      return SourceFileFromReferenceDiagnostic{&diagnostics::File_0_not_found, {diagnosticFileName}};
    }
    resolvedFile = fileName;
    resolvedPath = canonicalFileName;
    return std::nullopt;
  }
  if (allowNonTsExtensions && host.fs().fileExists(fileName)) {
    resolvedFile = fileName;
    resolvedPath = caseSensitivity.pathKey(fileName.asPath());
    return std::nullopt;
  }
  if (allowNonTsExtensions) {
    return SourceFileFromReferenceDiagnostic{&diagnostics::File_0_not_found, {diagnosticFileName}};
  }
  for (std::string_view ext : supportedExtensions[0]) {
    tspath::RootedFilePath candidate = fileName.appendSuffix(ext);
    if (host.fs().fileExists(candidate)) {
      resolvedFile = candidate;
      resolvedPath = caseSensitivity.pathKey(candidate.asPath());
      return std::nullopt;
    }
  }
  return SourceFileFromReferenceDiagnostic{&diagnostics::Could_not_resolve_the_path_0_with_the_extensions_Colon_1,
                                           {diagnosticFileName, joinSupportedExtensions(supportedExtensions)}};
}

ProcessingDiagnosticPtr FileLoader::resolveTripleslashPathReference(const std::string& moduleName,
                                                                    const tspath::RootedFilePath& containingFile,
                                                                    int index, ResolvedRef& result) {
  tspath::RootedFilePath normalizedFileName = containingFile.directory().resolveFile(moduleName);
  tspath::PathKey containingPath = caseSensitivity.pathKey(containingFile.asPath());
  FileIncludeReasonPtr includeReason =
      newReferencedFileIncludeReason(FileIncludeKind::ReferenceFile, containingPath, index, SyntheticImportKind::None);
  tspath::RootedFilePath resolvedFileName;
  tspath::PathKey resolvedPath;
  if (std::optional<SourceFileFromReferenceDiagnostic> diagnostic =
          getSourceFileFromReference(normalizedFileName, moduleName, resolvedFileName, resolvedPath)) {
    return explainingDiagnostic(includeReason, *diagnostic->message, std::move(diagnostic->args));
  }
  if (containingPath == resolvedPath) {
    return explainingDiagnostic(includeReason, diagnostics::A_file_cannot_have_a_reference_to_itself, {});
  }
  result = ResolvedRef{.fileName = resolvedFileName, .path = resolvedPath, .includeReason = includeReason};
  return nullptr;
}

namespace {

std::optional<module::PackageId> packageIdRef(const module::PackageId& id) {
  if (id.name.empty()) {
    return std::nullopt;
  }
  return id;
}

core::ModuleKind getModeForTypeReferenceDirectiveInFile(const ast::FileReference& ref, const ast::SourceFile& file,
                                                        const ast::SourceFileMetaData& meta,
                                                        const core::CompilerOptions& options);

}  // namespace

void FileLoader::resolveTypeReferenceDirectives(ParseTask& t) {
  ast::SourceFile* file = t.file;
  if (file->typeReferenceDirectives.empty()) {
    return;
  }
  const ast::SourceFileMetaData& meta = t.result->metadata;
  module::ModeAwareCache<module::ResolvedTypeReferenceDirectivePtr> typeResolutionsInFile;
  std::vector<module::DiagAndArgs> typeResolutionsTrace;
  for (size_t index = 0; index < file->typeReferenceDirectives.size(); ++index) {
    const ast::FileReference& ref = file->typeReferenceDirectives[index];
    auto [redirect, fileName] =
        projectReferences.getRedirectForResolution(file->fileName(), file->parseOptions.pathKey);
    core::ModuleKind resolutionMode = getModeForTypeReferenceDirectiveInFile(
        ref, *file, meta, *module::getCompilerOptionsWithRedirect(opts.config->compilerOptions(), redirect));
    auto [resolved, trace] = resolver->resolveTypeReferenceDirective(ref.fileName, fileName, resolutionMode, redirect);
    typeResolutionsInFile[module::ModeAwareCacheKey{.name = ref.fileName, .mode = resolutionMode}] = resolved;
    FileIncludeReasonPtr includeReason = newReferencedFileIncludeReason(
        FileIncludeKind::TypeReferenceDirective, t.path, static_cast<int>(index), SyntheticImportKind::None);
    typeResolutionsTrace.insert(typeResolutionsTrace.end(), trace.begin(), trace.end());
    if (resolved->isResolved()) {
      t.addSubTask(
          ResolvedRef{
              .fileName = resolved->resolvedFileName,
              .path = resolved->resolvedPath,
              .increaseDepth = resolved->isExternalLibraryImport,
              .elideOnDepth = false,
              .includeReason = includeReason,
              .packageId = packageIdRef(resolved->packageId),
          },
          nullptr);
    } else {
      auto d = std::make_shared<ProcessingDiagnostic>();
      d->kind = ProcessingDiagnosticKind::UnknownReference;
      d->reason = includeReason;
      t.result->processingDiagnostics.push_back(std::move(d));
    }
  }
  t.result->typeResolutionsInFile = std::move(typeResolutionsInFile);
  t.result->typeResolutionsTrace = std::move(typeResolutionsTrace);
}

namespace {

constexpr std::string_view externalHelpersModuleNameText = "tslib";  // TODO(jakebailey): dedupe

tspath::RootedFilePath getModuleFormatFileName(const ast::SourceFile& file) {
  // Go also prefers a content-mapped file's virtual name, which tspp never has.
  return file.fileName();
}

}  // namespace

void FileLoader::resolveImportsAndModuleAugmentations(ParseTask& t) {
  ast::SourceFile* file = t.file;
  const ast::SourceFileMetaData& meta = t.result->metadata;
  std::vector<ast::Node*> moduleNames;
  moduleNames.reserve(file->imports.size() + file->moduleAugmentations.size() + 2);
  bool isJavaScriptFile = ast::isSourceFileJS(file);
  bool isExternalModuleFile = ast::isExternalModule(file);
  auto [redirect, fileName] = projectReferences.getRedirectForResolution(file->fileName(), file->parseOptions.pathKey);
  const core::CompilerOptions& optionsForFile =
      *module::getCompilerOptionsWithRedirect(opts.config->compilerOptions(), redirect);
  if (isJavaScriptFile ||
      (!file->isDeclarationFile && (core::getIsolatedModules(optionsForFile) || isExternalModuleFile))) {
    if (core::isTrue(optionsForFile.importHelpers)) {
      ast::Node* specifier = createSyntheticImport(externalHelpersModuleNameText, file);
      moduleNames.push_back(specifier);
      t.result->importHelpersImportSpecifier = specifier;
    }
  }
  if (isJavaScriptFile || file->scriptKind == core::ScriptKind::TSX) {
    std::string jsxImport =
        ast::getJSXRuntimeImport(ast::getJSXImplicitImportBase(optionsForFile, file), optionsForFile);
    if (!jsxImport.empty()) {
      ast::Node* specifier = createSyntheticImport(jsxImport, file);
      moduleNames.push_back(specifier);
      auto jsx = std::make_shared<JsxRuntimeImportSpecifier>();
      jsx->moduleReference = jsxImport;
      jsx->specifier = specifier;
      t.result->jsxRuntimeImportSpecifier = std::move(jsx);
    }
  }
  int importsStart = static_cast<int>(moduleNames.size());
  moduleNames.insert(moduleNames.end(), file->imports.begin(), file->imports.end());
  for (ast::Node* imp : file->moduleAugmentations) {
    if (imp->kind == ast::Kind::StringLiteral) {
      moduleNames.push_back(imp);
    }
    // Do nothing if it's an Identifier; we don't need to do module resolution for `declare global`.
  }
  if (opts.skipModuleResolution) {
    return;
  }
  if (moduleNames.empty()) {
    return;
  }
  module::ModeAwareCache<module::ResolvedModulePtr> resolutionsInFile;
  std::vector<module::DiagAndArgs> resolutionsTrace;
  for (size_t index = 0; index < moduleNames.size(); ++index) {
    ast::Node* entry = moduleNames[index];
    std::string moduleName(entry->text());
    if (moduleName.empty() || ast::isSourcePhaseImport(entry->parent)) {
      continue;
    }
    core::ModuleKind mode = getModeForUsageLocation(getModuleFormatFileName(*file), meta, entry, &optionsForFile);
    // We know moduleName resolves to an ambient module provided that moduleName:
    // - is in the list of ambient modules locally declared in the current source file.
    if (std::find(file->ambientModuleNames.begin(), file->ambientModuleNames.end(), moduleName) !=
        file->ambientModuleNames.end()) {
      if (core::isTrue(optionsForFile.traceResolution)) {
        resolutionsTrace.push_back(
            module::DiagAndArgs{&diagnostics::Module_0_was_resolved_as_locally_declared_ambient_module_in_file_1,
                                {moduleName, file->fileName().asString()}});
      }
      resolutionsInFile[module::ModeAwareCacheKey{.name = moduleName, .mode = mode}] =
          std::make_shared<module::ResolvedModule>();
      continue;
    }
    auto [resolvedModule, trace] = resolver->resolveModuleName(moduleName, fileName, mode, redirect);
    if (resolvedModule == nullptr) {
      resolvedModule = std::make_shared<module::ResolvedModule>();
    }
    resolutionsInFile[module::ModeAwareCacheKey{.name = moduleName, .mode = mode}] = resolvedModule;
    resolutionsTrace.insert(resolutionsTrace.end(), trace.begin(), trace.end());
    if (!resolvedModule->isResolved()) {
      continue;
    }
    const tspath::RootedFilePath& resolvedFileName = resolvedModule->resolvedFileName;
    bool isFromNodeModulesSearch = resolvedModule->isExternalLibraryImport;
    // Don't treat redirected files as JS files.
    bool isJsFile = !resolvedModule->resolvedUsingExtraExtensions &&
                    !resolvedFileName.extensionIsOneOf(tspath::supportedTSExtensionsWithJsonFlat) &&
                    projectReferences.getRedirectParsedCommandLineForResolution(
                        resolvedFileName, resolvedModule->resolvedPath) == nullptr;
    bool isJsFileFromNodeModules =
        isFromNodeModulesSearch && isJsFile && resolvedFileName.containsLowercaseDirectorySequence("/node_modules/");
    // add file to program only if:
    // - resolution was successful
    // - noResolve is falsy
    // - module name comes from the list of imports
    // - it's not a top level JavaScript module that exceeded the search max
    int importIndex = static_cast<int>(index) - importsStart;
    bool shouldAddFile =
        !moduleName.empty() && module::getResolutionDiagnostic(optionsForFile, *resolvedModule, *file) == nullptr &&
        !core::isTrue(optionsForFile.noResolve) && !(isJsFile && !core::getAllowJS(optionsForFile)) &&
        (importIndex < 0 ||
         (importIndex < static_cast<int>(file->imports.size()) &&
          (ast::isInJSFile(file->imports[static_cast<size_t>(importIndex)]) ||
           !core::hasFlag(file->imports[static_cast<size_t>(importIndex)]->flags, ast::NodeFlags::JSDoc))));
    if (shouldAddFile) {
      SyntheticImportKind synthetic = SyntheticImportKind::None;
      if (importIndex < 0) {
        synthetic = entry == t.result->importHelpersImportSpecifier ? SyntheticImportKind::Helpers
                                                                    : SyntheticImportKind::JSXRuntime;
      }
      t.addSubTask(
          ResolvedRef{
              .fileName = resolvedFileName,
              .path = resolvedModule->resolvedPath,
              .increaseDepth = resolvedModule->isExternalLibraryImport,
              .elideOnDepth = isJsFileFromNodeModules,
              .includeReason = newReferencedFileIncludeReason(FileIncludeKind::Import, t.path, importIndex, synthetic),
              .packageId = packageIdRef(resolvedModule->packageId),
          },
          nullptr);
    }
  }
  t.result->resolutionsInFile = std::move(resolutionsInFile);
  t.result->resolutionsTrace = std::move(resolutionsTrace);
}

ast::Node* FileLoader::createSyntheticImport(std::string_view text, ast::SourceFile* file) {
  std::lock_guard lock(factoryMu);
  // Go newSyntheticImport.
  ast::Node* moduleReference = factory->newStringLiteral(text, ast::TokenFlags::None);
  ast::Node* importDecl = factory->newImportDeclaration(nullptr, nullptr, moduleReference, nullptr);
  moduleReference->parent = importDecl;
  importDecl->parent = file;
  return moduleReference;
}

namespace {

std::string getLibraryNameFromLibFileName(std::string_view libFileName);
tspath::RootedFilePath getInferredLibraryNameResolveFrom(const tspath::RootedDirectoryPath& baseDirectory,
                                                         std::string_view libFileName);

}  // namespace

LibFilePtr FileLoader::pathForLibFile(const std::string& name) {
  if (std::optional<LibFilePtr> cached = pathForLibFileCache.load(name)) {
    return *cached;
  }
  tspath::RootedFilePath path = defaultLibraryPath.resolveFile(name);
  tspath::PathKey pathKey = caseSensitivity.pathKey(path.asPath());
  bool replaced = false;
  if (!opts.skipModuleResolution && core::isTrue(opts.config->compilerOptions()->libReplacement) &&
      name != "lib.d.ts") {
    std::string libraryName = getLibraryNameFromLibFileName(name);
    tspath::RootedFilePath resolveFrom = getInferredLibraryNameResolveFrom(opts.config->baseDirectory(), name);
    auto [resolution, trace] = resolveLibrary(libraryName, resolveFrom);
    if (resolution->isResolved()) {
      path = resolution->resolvedFileName;
      pathKey = resolution->resolvedPath;
      replaced = true;
    }
    auto libResolution = std::make_shared<LibResolution>();
    libResolution->libraryName = libraryName;
    libResolution->resolution = resolution;
    libResolution->trace = std::move(trace);
    pathForLibFileResolutions.loadOrStore(caseSensitivity.pathKey(resolveFrom.asPath()), std::move(libResolution));
  }
  auto libFile = std::make_shared<LibFile>(LibFile{name, path, pathKey, replaced});
  return pathForLibFileCache.loadOrStore(name, std::move(libFile)).first;
}

std::pair<module::ResolvedModulePtr, std::vector<module::DiagAndArgs>> FileLoader::resolveLibrary(
    const std::string& libraryName, const tspath::RootedFilePath& resolveFrom) {
  return resolver->resolveModuleName(libraryName, resolveFrom, core::ModuleKind::CommonJS, nullptr);
}

namespace {

std::string getLibraryNameFromLibFileName(std::string_view libFileName) {
  // Support resolving to lib.dom.d.ts -> @typescript/lib-dom, and
  //                      lib.dom.iterable.d.ts -> @typescript/lib-dom/iterable
  //                      lib.es2015.symbol.wellknown.d.ts -> @typescript/lib-es2015/symbol-wellknown
  std::vector<std::string_view> components;
  size_t start = 0;
  for (;;) {
    size_t dot = libFileName.find('.', start);
    components.push_back(
        libFileName.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start));
    if (dot == std::string_view::npos) {
      break;
    }
    start = dot + 1;
  }
  std::string path = "@typescript/lib-";
  if (components.size() > 1) {
    path += components[1];
  }
  size_t i = 2;
  while (i < components.size() && !components[i].empty() && components[i] != "d") {
    path += i == 2 ? '/' : '-';
    path += components[i];
    i++;
  }
  return path;
}

tspath::RootedFilePath getInferredLibraryNameResolveFrom(const tspath::RootedDirectoryPath& baseDirectory,
                                                         std::string_view libFileName) {
  return baseDirectory.resolveFile("__lib_node_modules_lookup_" + std::string(libFileName) + "__.ts");
}

bool importSyntaxAffectsModuleResolution(const core::CompilerOptions& options);

core::ModuleKind getModeForTypeReferenceDirectiveInFile(const ast::FileReference& ref, const ast::SourceFile& file,
                                                        const ast::SourceFileMetaData& meta,
                                                        const core::CompilerOptions& options) {
  if (ref.resolutionMode != core::resolutionModeNone) {
    return ref.resolutionMode;
  }
  return getDefaultResolutionModeForFile(getModuleFormatFileName(file), meta, options);
}

}  // namespace

core::ModuleKind getDefaultResolutionModeForFile(const tspath::RootedFilePath& fileName,
                                                 const ast::SourceFileMetaData& meta,
                                                 const core::CompilerOptions& options) {
  if (importSyntaxAffectsModuleResolution(options)) {
    return ast::getImpliedNodeFormatForEmitWorker(fileName, core::getEmitModuleKind(options), meta);
  }
  return core::resolutionModeNone;
}

core::ModuleKind getModeForUsageLocation(const tspath::RootedFilePath& fileName, const ast::SourceFileMetaData& meta,
                                         ast::Node* usage, const core::CompilerOptions* options) {
  ast::Node* parent = usage->parent;
  if (ast::isImportDeclaration(parent) || parent->kind == ast::Kind::JSImportDeclaration ||
      ast::isExportDeclaration(parent) || ast::isJSDocImportTag(parent)) {
    bool isTypeOnly = ast::isExclusivelyTypeOnlyImportOrExport(parent);
    if (isTypeOnly) {
      std::optional<core::ModuleKind> override;
      switch (parent->kind) {
        case ast::Kind::ImportDeclaration:
        case ast::Kind::JSImportDeclaration:
          override = ast::getResolutionModeOverride(parent->asImportDeclaration()->attributes);
          break;
        case ast::Kind::ExportDeclaration:
          override = ast::getResolutionModeOverride(parent->asExportDeclaration()->attributes);
          break;
        case ast::Kind::JSDocImportTag:
          override = ast::getResolutionModeOverride(parent->asJSDocImportTag()->attributes);
          break;
        default:
          break;
      }
      if (override.has_value()) {
        return *override;
      }
    }
  }
  if (ast::isLiteralTypeNode(parent) && ast::isImportTypeNode(parent->parent)) {
    if (std::optional<core::ModuleKind> override =
            ast::getResolutionModeOverride(parent->parent->asImportTypeNode()->attributes)) {
      return *override;
    }
  }
  if (options != nullptr && importSyntaxAffectsModuleResolution(*options)) {
    return getEmitSyntaxForUsageLocationWorker(fileName, meta, usage, *options);
  }
  return core::resolutionModeNone;
}

namespace {

bool importSyntaxAffectsModuleResolution(const core::CompilerOptions& options) {
  core::ModuleResolutionKind moduleResolution = core::getModuleResolutionKind(options);
  return (core::ModuleResolutionKind::Node16 <= moduleResolution &&
          moduleResolution <= core::ModuleResolutionKind::NodeNext) ||
         core::getResolvePackageJsonExports(options) || core::getResolvePackageJsonImports(options);
}

}  // namespace

core::ModuleKind getEmitSyntaxForUsageLocationWorker(const tspath::RootedFilePath& fileName,
                                                     const ast::SourceFileMetaData& meta, ast::Node* usage,
                                                     const core::CompilerOptions& options) {
  if (ast::isRequireCall(usage->parent, false /*requireStringLiteralLikeArgument*/) ||
      (ast::isExternalModuleReference(usage->parent) && ast::isImportEqualsDeclaration(usage->parent->parent))) {
    return core::ModuleKind::CommonJS;
  }
  core::ModuleKind fileEmitMode = ast::getEmitModuleFormatOfFileWorker(fileName, options, meta);
  if (ast::Node* call = ast::walkUpParenthesizedExpressions(usage->parent); ast::isImportCall(call)) {
    if (ast::isSourcePhaseImportCall(call)) {
      return core::ModuleKind::ESNext;
    }
    if (ast::shouldTransformImportCall(fileName, options, fileEmitMode)) {
      return core::ModuleKind::CommonJS;
    }
    return core::ModuleKind::ESNext;
  }
  // If we're in --module preserve on an input file, we know that an import
  // is an import. But if this is a declaration file, we'd prefer to use the
  // impliedNodeFormat. Since we want things to be consistent between the two,
  // we need to issue errors when the user writes ESM syntax in a definitely-CJS
  // file, until/unless declaration emit can indicate a true ESM import. On the
  // other hand, writing CJS syntax in a definitely-ESM file is fine, since declaration
  // emit preserves the CJS syntax.
  if (fileEmitMode == core::ModuleKind::CommonJS) {
    return core::ModuleKind::CommonJS;
  }
  if (core::isNonNodeESM(fileEmitMode) || fileEmitMode == core::ModuleKind::Preserve) {
    return core::ModuleKind::ESNext;
  }
  return core::ModuleKind::None;
}

}  // namespace tspp::compiler
