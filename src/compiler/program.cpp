// Port of tsc/internal/compiler/program.go (the functions ported so far).

#include <algorithm>
#include <atomic>
#include <ranges>

#include <tbb/task_arena.h>

#include "binder/binder.hpp"
#include "checker/census.hpp"
#include "checker/emitresolver.hpp"
#include "compiler/checkerpool.hpp"
#include "compiler/loader.hpp"
#include "core/assert.hpp"
#include "core/compileroptions.hpp"
#include "core/tristate.hpp"
#include "core/workgroup.hpp"
#include "declarations/transform.hpp"
#include "diagnostics/messages.gen.hpp"
#include "gostd/json.hpp"
#include "parser/parser.hpp"
#include "scanner/utilities.hpp"
#include "vfs/osvfs/os.hpp"

namespace tspp::compiler {

bool ProgramOptions::canUseProjectReferenceSource() const {
  return useSourceOfProjectReference &&
         !core::isTrue(config->compilerOptions()->disableSourceOfProjectReferenceRedirect);
}

Program::~Program() = default;

std::unique_ptr<Program> Program::newProgram(const ProgramOptions& opts) {
  std::unique_ptr<Program> p(new Program());
  p->opts_ = opts;
  p->caseSensitivity_ = opts.host->fs().caseSensitivity();
  // Resolution traces report which import filled a package.json cache entry.
  // Preserve the single-checker order in the trace. The store can still check
  // the loaded files in parallel.
  bool traceInOrder = p->useStore() && core::isTrue(p->options().traceResolution);
  p->processed_ =
      processAllProgramFiles(p->opts_, p->singleThreaded() || traceInOrder, p->resolutionData_, p->cleanup_);
  // Go creates the checker pool here; tspp's checker is not ported yet. Content mapper option diagnostics never
  // arise, since tspp runs no content mappers.
  p->verifyCompilerOptions();
  return p;
}

tspath::RootedDirectoryPath Program::getNearestAncestorDirectoryWithPackageJson(
    const tspath::RootedDirectoryPath& directory) const {
  auto entry = newResolver()->getPackageScopeForPath(directory);
  return packagejson::exists(entry) ? entry->packageDirectory.asDirectoryPath() : tspath::RootedDirectoryPath{};
}
packagejson::InfoCacheEntryPtr Program::getPackageJsonInfo(const tspath::RootedFilePath& file) const {
  auto directory = file.directory();
  auto entry = newResolver()->getPackageScopeForPath(directory);
  return packagejson::exists(entry) && entry->packageDirectory.asDirectoryPath() == directory ? entry : nullptr;
}
std::shared_ptr<module::DefaultResolver> Program::newResolver() const {
  CompilerResolutionHost resolutionHost(host(), baseDirectory());
  return resolutionData_->newResolver(resolutionHost);
}
std::span<const tspath::RootedFilePath> Program::getRedirectTargets(const tspath::PathKey& path) const {
  auto it = processed_.redirectTargetsMap.find(path);
  if (it == processed_.redirectTargetsMap.end()) return {};
  return it->second;
}

tspath::RootedFilePath Program::getSourceOfProjectReferenceIfOutputIncluded(const tspath::RootedFilePath& fileName,
                                                                            const tspath::PathKey& path) const {
  if (auto it = processed_.outputFileToProjectReferenceSource.find(path);
      it != processed_.outputFileToProjectReferenceSource.end()) {
    return it->second;
  }
  return fileName;
}

tsoptions::SourceOutputAndProjectReference* Program::getProjectReferenceFromSource(const tspath::PathKey& path) const {
  return processed_.projectReferenceFileMapper->getProjectReferenceFromSource(path);
}

tsoptions::SourceOutputAndProjectReference* Program::getProjectReferenceFromOutputDts(
    const tspath::PathKey& path) const {
  return processed_.projectReferenceFileMapper->getProjectReferenceFromOutputDts(path);
}

tsoptions::ParsedCommandLine* Program::getRedirectForResolution(const ast::SourceFile* file) const {
  return processed_.projectReferenceFileMapper->getRedirectForResolution(file->fileName(), file->parseOptions.pathKey)
      .first;
}

ast::SourceFile* Program::getSourceFileForResolvedModule(const module::ResolvedModule& resolved) const {
  if (ast::SourceFile* file = getSourceFileByPath(resolved.resolvedPath); file != nullptr) {
    return file;
  }
  if (auto it = processed_.redirectFilesByPath.find(resolved.resolvedPath);
      it != processed_.redirectFilesByPath.end()) {
    if (ast::SourceFile* target = getSourceFileByPath(it->second->target); target != nullptr) {
      return target;
    }
  }
  auto [redirectName, redirectPath] =
      processed_.projectReferenceFileMapper->getParseFileRedirect(resolved.resolvedFileName, resolved.resolvedPath);
  return redirectName.empty() ? nullptr : getSourceFileByPath(redirectPath);
}

const ankerl::unordered_dense::map<std::string, bool>& Program::getPackagesMap() {
  std::call_once(packagesMapOnce_, [this] {
    for (const auto& [filePath, resolvedModulesInFile] : processed_.resolvedModules) {
      for (const auto& [key, mod] : resolvedModulesInFile) {
        if (mod != nullptr && !mod->packageId.name.empty()) {
          bool& isDts = packagesMap_[mod->packageId.name];
          isDts = isDts || mod->extension == tspath::extensionDts;
        }
      }
    }
  });
  return packagesMap_;
}

bool Program::isSourceFromProjectReference(const tspath::PathKey& path) const {
  return processed_.projectReferenceFileMapper->isSourceFromProjectReference(path);
}

std::vector<ast::DiagnosticPtr> Program::getConfigFileParsingDiagnostics() const {
  // Go ParsedCommandLine.GetConfigFileParsingDiagnostics.
  const tsoptions::ParsedCommandLine& config = *opts_.config;
  std::vector<ast::DiagnosticPtr> result;
  if (config.configFile != nullptr) {
    result = config.configFile->sourceFile->diagnostics;
  }
  result.insert(result.end(), config.errors.begin(), config.errors.end());
  return result;
}

module::ResolvedModulePtr Program::getResolvedModule(const tspath::PathKey& file, std::string_view moduleReference,
                                                     core::ModuleKind mode) const {
  if (auto resolutions = processed_.resolvedModules.find(file); resolutions != processed_.resolvedModules.end()) {
    if (auto resolved = resolutions->second.find(module::ModeAwareCacheKeyView{.name = moduleReference, .mode = mode});
        resolved != resolutions->second.end()) {
      return resolved->second;
    }
  }
  return nullptr;
}

module::ResolvedModulePtr Program::getResolvedModuleFromModuleSpecifier(ast::SourceFile* file,
                                                                        ast::Node* moduleSpecifier) const {
  TSPP_ASSERT(ast::isStringLiteralLike(moduleSpecifier), "moduleSpecifier must be a StringLiteralLike");
  if (ast::isSourcePhaseImport(moduleSpecifier->parent)) {
    return nullptr;
  }
  core::ModuleKind mode = getModeForUsageLocation(file, moduleSpecifier);
  return getResolvedModule(file->parseOptions.pathKey, moduleSpecifier->text(), mode);
}

bool Program::singleThreaded() const {
  return core::isTrue(core::defaultIfUnknown(opts_.singleThreaded, options().singleThreaded));
}

std::vector<ast::DiagnosticPtr> Program::collectDiagnostics(
    ast::SourceFile* sourceFile,
    const std::function<std::vector<ast::DiagnosticPtr>(ast::SourceFile*)>& collect) const {
  std::vector<ast::DiagnosticPtr> result;
  if (sourceFile != nullptr) {
    result = collect(sourceFile);
  } else {
    for (ast::SourceFile* file : processed_.files) {
      std::vector<ast::DiagnosticPtr> diagnostics = collect(file);
      result.insert(result.end(), diagnostics.begin(), diagnostics.end());
    }
  }
  // Go filterAndSortDiagnostics also drops unnecessary-code diagnostics that a content mapper's span map hides.
  return sortAndDeduplicateDiagnostics(std::move(result));
}

std::vector<ast::DiagnosticPtr> Program::collectCheckerDiagnostics(
    ast::SourceFile* sourceFile,
    const std::function<std::vector<ast::DiagnosticPtr>(checker::Checker&, ast::SourceFile*)>& collect) {
  if (sourceFile != nullptr) {
    if (skipTypeChecking(sourceFile, false)) {
      return {};
    }
    auto [c, lock] = getTypeCheckerForFileExclusive(sourceFile);
    return sortAndDeduplicateDiagnostics(collect(*c, sourceFile));
  }
  // Go collectCheckerDiagnosticsFromFiles: one task per checker, each checking its files in program order.
  std::span<ast::SourceFile* const> files = processed_.files;
  if (!storeTaskOwners_.empty()) {
    // storeTasks(): each file's diagnostics come from the task that checked it.
    std::vector<ast::DiagnosticPtr> result;
    for (size_t i = 0; i < files.size(); i++) {
      if (storeTaskOwners_[i] != nullptr) {
        std::ranges::move(collect(*storeTaskOwners_[i], files[i]), std::back_inserter(result));
      }
    }
    return sortAndDeduplicateDiagnostics(std::move(result));
  }
  std::vector<std::vector<ast::DiagnosticPtr>> diagnostics(files.size());
  checkerPool().forEachCheckerGroupDo(
      files, singleThreaded(),
      [&](checker::Checker& c, size_t fileIndex, ast::SourceFile* file) { diagnostics[fileIndex] = collect(c, file); });
  std::vector<ast::DiagnosticPtr> result;
  for (std::vector<ast::DiagnosticPtr>& fileDiagnostics : diagnostics) {
    result.insert(result.end(), std::make_move_iterator(fileDiagnostics.begin()),
                  std::make_move_iterator(fileDiagnostics.end()));
  }
  return sortAndDeduplicateDiagnostics(std::move(result));
}

namespace {

std::vector<ast::DiagnosticPtr> getAdditionalJSSyntacticDiagnostics(ast::SourceFile* file,
                                                                    const core::CompilerOptions& options);

}  // namespace

std::vector<ast::DiagnosticPtr> Program::getSyntacticDiagnostics(ast::SourceFile* sourceFile) const {
  return collectDiagnostics(sourceFile, [this](ast::SourceFile* file) {
    std::vector<ast::DiagnosticPtr> diags = file->diagnostics;
    diags.insert(diags.end(), file->jsDiagnostics.begin(), file->jsDiagnostics.end());
    // Go adds the content mapper module format diagnostic here; tspp runs no content mappers.
    // For JS files that won't be checked by the checker (no checkJs/ts-check), we need
    // program-level syntactic checks that require compiler options. This mirrors Strada's
    // getJSSyntacticDiagnosticsForFile in program.ts.
    if (ast::isSourceFileJS(file) && !ast::isCheckJSEnabledForFile(file, options())) {
      std::vector<ast::DiagnosticPtr> additional = getAdditionalJSSyntacticDiagnostics(file, options());
      diags.insert(diags.end(), additional.begin(), additional.end());
    }
    return diags;
  });
}

namespace {

// getAdditionalJSSyntacticDiagnostics produces option-dependent syntactic diagnostics for JS files
// that aren't covered by the parser or the checker. Go prunes the walk to subtrees containing decorators, which only
// saves time.
std::vector<ast::DiagnosticPtr> getAdditionalJSSyntacticDiagnostics(ast::SourceFile* file,
                                                                    const core::CompilerOptions& options) {
  if (core::isTrue(options.experimentalDecorators)) {
    return {};
  }
  std::vector<ast::DiagnosticPtr> diags;
  // Parameter decorators are only valid with experimentalDecorators. Without it,
  // the checker would report this, but the checker doesn't run on unchecked JS files.
  auto walk = [&](auto& self, ast::Node* node) -> bool {
    if (node->kind == ast::Kind::Parameter && ast::hasSyntacticModifier(node, ast::ModifierFlags::Decorator)) {
      for (ast::Node* modifier : node->modifierNodes()) {
        if (ast::isDecorator(modifier)) {
          diags.push_back(ast::newDiagnostic(file, modifier->loc, diagnostics::Decorators_are_not_valid_here));
          break;
        }
      }
    }
    node->forEachChild([&self](ast::Node* child) { return self(self, child); });
    return false;
  };
  file->forEachChild([&walk](ast::Node* child) { return walk(walk, child); });
  return diags;
}

// Remove duplicate diagnostics and, for sequences of diagnostics that differ only by related information,
// create a single diagnostic with sorted and deduplicated related information.
std::vector<ast::DiagnosticPtr> compactAndMergeRelatedInfos(std::vector<ast::DiagnosticPtr> diagnostics) {
  if (diagnostics.size() < 2) {
    return diagnostics;
  }
  size_t i = 0;
  size_t j = 0;
  while (i < diagnostics.size()) {
    ast::DiagnosticPtr d = diagnostics[i];
    size_t n = 1;
    while (i + n < diagnostics.size() && ast::equalDiagnosticsNoRelatedInfo(*d, *diagnostics[i + n])) {
      n++;
    }
    if (n > 1) {
      std::vector<ast::DiagnosticPtr> relatedInfos;
      bool any = false;
      for (size_t k = 0; k < n; ++k) {
        std::span<const ast::DiagnosticPtr> related = diagnostics[i + k]->relatedInformation();
        any = any || !related.empty();
        relatedInfos.insert(relatedInfos.end(), related.begin(), related.end());
      }
      if (any) {
        std::sort(relatedInfos.begin(), relatedInfos.end(),
                  [](const ast::DiagnosticPtr& a, const ast::DiagnosticPtr& b) {
                    return ast::compareDiagnostics(*a, *b) < 0;
                  });
        relatedInfos.erase(std::unique(relatedInfos.begin(), relatedInfos.end(),
                                       [](const ast::DiagnosticPtr& a, const ast::DiagnosticPtr& b) {
                                         return ast::equalDiagnostics(*a, *b);
                                       }),
                           relatedInfos.end());
        auto clone = std::make_shared<ast::Diagnostic>(*d);
        clone->setRelatedInfo(std::move(relatedInfos));
        d = std::move(clone);
      }
    }
    diagnostics[j] = d;
    i += n;
    j++;
  }
  diagnostics.resize(j);
  return diagnostics;
}

}  // namespace

std::vector<ast::DiagnosticPtr> Program::getSemanticDiagnostics(ast::SourceFile* sourceFile) {
  // The tasks start from a program no checker has worked on; after emit or a type query, the pool's checker has
  // already checked files, and store mode reports as usual.
  if (storeTasks() > 1 && storeTaskOwners_.empty() && !checkerPool().createdCheckers().empty()) {
    storeTasksDeclined_ = true;
  }
  if (storeTasks() > 1 && !storeTasksDeclined_ && createStoreTaskCheckers(storeTasks())) {
    checkWithStoreTasks(sourceFile);
  }
  if (useStore() && storeDiscardAndRecheck()) {
    checker::CheckerStore* store = checkerStore();
    if (store != nullptr) {
      // Serialize the initial store check, discarded pass, and post-discard assertions under the sole checker lock so
      // concurrent first getSemanticDiagnostics calls cannot race a discarded pass against a committing pass.
      auto [poolChecker, lock] = checkerPool().getChecker();
      (void)poolChecker;
      if (store->program().lastStored() == 0) {
        bool checkUnused = core::isTrue(options().noUnusedLocals) || core::isTrue(options().noUnusedParameters);
        // The store's id registries still point at objects the discarded checker made.
        checker::Checker& discardedChecker = *discardedCheckers_.emplace_back(
            std::make_unique<checker::Checker>(*checkerHost_, checker::Checker::StoreRole::Discard));
        if (sourceFile != nullptr) {
          if (!skipTypeChecking(sourceFile, false)) {
            discardedChecker.checkSourceFileDiscarded(sourceFile, checkUnused);
          }
        } else {
          for (ast::SourceFile* file : processed_.files) {
            if (!skipTypeChecking(file, false)) {
              discardedChecker.checkSourceFileDiscarded(file, checkUnused);
            }
          }
        }
        TSPP_ASSERT(store->program().lastStored() == 0, "checker store: discarded pass committed to store");
        TSPP_ASSERT(store->program().diagnosticPayloadCount() == 0,
                    "checker store: discarded pass published diagnostic payloads");
      }
    }
  }
  return collectCheckerDiagnostics(sourceFile, [this](checker::Checker& c, ast::SourceFile* file) {
    return getSemanticDiagnosticsWithChecker(c, file);
  });
}

std::vector<ast::DiagnosticPtr> Program::getDeclarationDiagnostics(ast::SourceFile* sourceFile) {
  // Go collectDiagnostics: every file, whether or not it is type checked.
  if (sourceFile != nullptr || !storeTaskOwners_.empty()) {
    return collectDiagnostics(sourceFile, [this](ast::SourceFile* file) {
      auto [c, lock] = getTypeCheckerForFileExclusive(file);
      return getDeclarationDiagnosticsWithChecker(*c, file);
    });
  }
  // Go queues one task per file. Here each checker takes its files in reverse program order, the order of Go's
  // single-threaded work group (see emit), so that the results do not depend on scheduling.
  std::vector<ast::SourceFile*> files(processed_.files.rbegin(), processed_.files.rend());
  std::vector<std::vector<ast::DiagnosticPtr>> diagnostics(files.size());
  checkerPool().forEachCheckerGroupDo(files, singleThreaded(),
                                      [&](checker::Checker& c, size_t fileIndex, ast::SourceFile* file) {
                                        diagnostics[fileIndex] = getDeclarationDiagnosticsWithChecker(c, file);
                                      });
  std::vector<ast::DiagnosticPtr> result;
  for (std::vector<ast::DiagnosticPtr>& fileDiagnostics : std::views::reverse(diagnostics)) {
    std::ranges::move(fileDiagnostics, std::back_inserter(result));
  }
  return sortAndDeduplicateDiagnostics(std::move(result));
}

std::vector<ast::DiagnosticPtr> Program::getDeclarationDiagnosticsWithChecker(checker::Checker& c,
                                                                              ast::SourceFile* sourceFile) {
  if (sourceFile->isDeclarationFile) {
    return {};
  }
  // Go getDeclarationDiagnostics: only a file declaration emit would write has declaration diagnostics.
  if (!sourceFileMayBeEmitted(*sourceFile, *this, false /*forceDtsEmit*/, false /*forceJsEmit*/) ||
      ast::isJsonSourceFile(sourceFile)) {
    return {};
  }
  checker::EmitResolver resolver(c);
  return declarations::getDeclarationDiagnostics(resolver, options(), sourceFile);
}

EmitResult Program::emit(const std::vector<ast::SourceFile*>* targetSourceFiles) {
  if (std::optional<EmitResult> result = handleNoEmitOptions(*this, targetSourceFiles)) {
    return *std::move(result);
  }
  std::vector<ast::SourceFile*> sourceFiles;
  if (targetSourceFiles == nullptr) {
    sourceFiles = getSourceFilesToEmit(*this, false /*forceDtsEmit*/, false /*forceJsEmit*/);
  } else {
    std::ranges::copy_if(*targetSourceFiles, std::back_inserter(sourceFiles), [&](ast::SourceFile* file) {
      return sourceFileMayBeEmitted(*file, *this, false /*forceDtsEmit*/, false /*forceJsEmit*/);
    });
  }
  EmitResult result;
  // Go transforms the files of one checker in reverse program order: the order in which a single-threaded work
  // group, which runs the most recently queued task first, transforms them. Transforming resolves types, so the order
  // decides where order-dependent errors land.
  for (ast::SourceFile* sourceFile : std::views::reverse(sourceFiles)) {
    auto [c, lock] = getTypeCheckerForFileExclusive(sourceFile);
    checker::EmitResolver resolver(*c);
    result.emitSkipped = emitTransform(*this, resolver, sourceFile) || result.emitSkipped;
  }
  return result;
}

std::vector<ast::DiagnosticPtr> Program::getSuggestionDiagnostics(ast::SourceFile* sourceFile) {
  return collectCheckerDiagnostics(sourceFile, [this](checker::Checker& c, ast::SourceFile* file) {
    return getSuggestionDiagnosticsWithChecker(c, file);
  });
}

namespace {

class ProgramCheckerHost final : public checker::CheckerHost {
 public:
  explicit ProgramCheckerHost(Program& program) : program_(program) {}
  modulespecifiers::ModuleSpecifierGenerationHost& moduleSpecifierGenerationHost() override { return program_; }
  const core::CompilerOptions& options() const override { return program_.options(); }
  std::span<ast::SourceFile* const> sourceFiles() const override { return program_.getSourceFiles(); }
  void bindSourceFiles() override { program_.bindSourceFiles(); }
  const ast::SourceFileMetaData& getSourceFileMetaData(const tspath::PathKey& path) const override {
    return program_.getSourceFileMetaData(path);
  }
  core::ModuleKind getEmitModuleFormatOfFile(const ast::SourceFile* file) const override {
    return ast::getEmitModuleFormatOfFileWorker(file->fileName(), program_.options(),
                                                program_.getSourceFileMetaData(file->parseOptions.pathKey));
  }
  bool isSourceFileDefaultLibrary(const tspath::PathKey& path) const override {
    return program_.isSourceFileDefaultLibrary(path);
  }
  bool isSourceFileFromExternalLibrary(const ast::SourceFile* file) const override {
    return program_.isSourceFileFromExternalLibrary(file);
  }
  module::ResolvedModulePtr getResolvedModule(ast::SourceFile* file, std::string_view moduleReference,
                                              core::ModuleKind mode) const override {
    return program_.getResolvedModule(file->parseOptions.pathKey, moduleReference, mode);
  }
  ast::SourceFile* getSourceFileForResolvedModule(const module::ResolvedModule& resolved) const override {
    return program_.getSourceFileForResolvedModule(resolved);
  }
  core::ModuleKind getModeForUsageLocation(ast::SourceFile* file, ast::Node* location) const override {
    return program_.getModeForUsageLocation(file, location);
  }
  core::ModuleKind getDefaultResolutionModeForFile(ast::SourceFile* file) const override {
    return program_.getDefaultResolutionModeForFile(file);
  }
  core::ModuleKind getEmitSyntaxForUsageLocation(ast::SourceFile* file, ast::Node* location) const override {
    return program_.getEmitSyntaxForUsageLocation(file, location);
  }
  core::ModuleKind getImpliedNodeFormatForEmit(const ast::SourceFile* file) const override {
    return program_.getImpliedNodeFormatForEmit(file->fileName(), file->parseOptions.pathKey);
  }
  bool fileExists(const tspath::RootedFilePath& fileName) const override {
    return program_.host().fs().fileExists(fileName);
  }
  tspath::CaseSensitivity caseSensitivity() const override { return program_.caseSensitivity(); }
  tsoptions::SourceOutputAndProjectReference* getProjectReferenceFromSource(
      const tspath::PathKey& path) const override {
    return program_.getProjectReferenceFromSource(path);
  }
  tsoptions::SourceOutputAndProjectReference* getProjectReferenceFromOutputDts(
      const tspath::PathKey& path) const override {
    return program_.getProjectReferenceFromOutputDts(path);
  }
  tsoptions::ParsedCommandLine* getRedirectForResolution(const ast::SourceFile* file) const override {
    return program_.getRedirectForResolution(file);
  }
  const ankerl::unordered_dense::map<std::string, bool>& getPackagesMap() override { return program_.getPackagesMap(); }
  tspath::RootedDirectoryPath commonSourceDirectory() override { return program_.commonSourceDirectory(); }
  bool sourceFileMayBeEmitted(const ast::SourceFile* file, bool forceDtsEmit) const override {
    return compiler::sourceFileMayBeEmitted(*file, program_, forceDtsEmit, false /*forceJsEmit*/);
  }
  std::pair<std::string_view, ast::Node*> getJSXRuntimeImportSpecifier(const tspath::PathKey& path) const override {
    auto it = program_.processedFiles().jsxRuntimeImportSpecifiers.find(path);
    if (it != program_.processedFiles().jsxRuntimeImportSpecifiers.end() && it->second != nullptr) {
      return {it->second->moduleReference, it->second->specifier};
    }
    return {};
  }
  ast::Node* getImportHelpersImportSpecifier(const tspath::PathKey& path) const override {
    auto it = program_.processedFiles().importHelpersImportSpecifiers.find(path);
    return it != program_.processedFiles().importHelpersImportSpecifiers.end() ? it->second : nullptr;
  }
  const checker::DenseLayout& denseLayout() override { return program_.denseLayout(); }
  const checker::CheckerPrelude* checkerPrelude() override {
    return program_.checkerPool().checkerCount() > 1 || program_.useStore() ? program_.checkerPrelude() : nullptr;
  }
  checker::CheckerStore* checkerStore() override { return program_.checkerStore(); }
  // A declaration local to a module can first be used in an earlier file through
  // an import cycle. Follow importers, including re-exports. Scripts and module
  // augmentations can expose declarations without an import.
  bool onlyImportedByLaterFiles(const ast::SourceFile* file) const override {
    // With noResolve an import can resolve to an explicit root without
    // adding an entry to that file's inclusion reasons.
    if (core::isTrue(options().noResolve)) {
      return false;
    }
    auto* store = program_.checkerStore();
    const store::FileId first = store->fileIdOf(file);
    const auto& reasons = program_.processedFiles().fileIncludeData.fileIncludeReasons;
    std::vector<const ast::SourceFile*> pending{file};
    auto addImporters = [&](const tspath::PathKey& path) {
      auto it = reasons.find(path);
      if (it == reasons.end()) {
        return false;
      }
      for (const auto& reason : it->second) {
        if (reason->kind == FileIncludeKind::RootFile) {
          continue;
        }
        auto* importer = reason->referencedFile ? program_.getSourceFileByPath(reason->referencedFile->file) : nullptr;
        if (importer == nullptr) {
          return false;
        }
        pending.push_back(importer);
      }
      return true;
    };
    ankerl::unordered_dense::set<const ast::SourceFile*> seen;
    while (!pending.empty()) {
      const ast::SourceFile* f = pending.back();
      pending.pop_back();
      if (!seen.insert(f).second) {
        continue;
      }
      if (!ast::isExternalModule(f) || f->globalExports != nullptr || !f->moduleAugmentations.empty() ||
          !f->ambientModuleNames.empty() || store->fileIdOf(f) < first) {
        return false;
      }
      if (!addImporters(f->parseOptions.pathKey)) {
        return false;
      }
      // Copies of the same package share one source file, but the loader
      // records each import against the path that resolved it.
      for (const auto& redirect : program_.getRedirectTargets(f->parseOptions.pathKey)) {
        if (!addImporters(program_.pathKeyForFileName(redirect))) {
          return false;
        }
      }
    }
    return true;
  }
  bool storeSharesPrelude() override { return program_.useStore() && !program_.storeDiscardAndRecheck(); }

 private:
  Program& program_;
};

std::vector<ast::DiagnosticPtr> filterNoEmitSemanticDiagnostics(std::vector<ast::DiagnosticPtr> diagnostics,
                                                                const core::CompilerOptions& options) {
  if (!core::isTrue(options.noEmit)) {
    return diagnostics;
  }
  std::erase_if(diagnostics, [](const ast::DiagnosticPtr& d) { return d->skippedOnNoEmit(); });
  return diagnostics;
}

}  // namespace

void Program::bindSourceFiles() {
  std::call_once(bindOnce_, [this] {
    // Checker constructors call this from parallel tasks. Isolated, a thread waiting for the bind tasks runs only
    // those, never a queued constructor that would enter this call_once again on the same thread and deadlock.
    tbb::this_task_arena::isolate([this] {
      core::WorkGroup wg(singleThreaded());
      for (ast::SourceFile* file : processed_.files) {
        if (!file->isBound()) {
          wg.queue([file] { binder::bindSourceFile(file); });
        }
      }
      wg.runAndWait();
    });
    bound_.store(true, std::memory_order_release);
  });
}

const checker::DenseLayout& Program::denseLayout() {
  bindSourceFiles();
  std::call_once(denseLayoutOnce_, [this] { denseLayout_ = checker::DenseLayout::build(processed_.files); });
  return denseLayout_;
}

const checker::CheckerPrelude* Program::checkerPrelude() {
  denseLayout();
  checkerPool();
  std::call_once(preludeOnce_, [&] { prelude_ = checker::CheckerPrelude::build(*checkerHost_); });
  return prelude_.get();
}

checker::CheckerStore* Program::checkerStore() {
  if (!useStore()) {
    return nullptr;
  }
  bindSourceFiles();
  std::call_once(storeOnce_, [&] { store_ = checker::CheckerStore::build(processed_.files); });
  return store_.get();
}

CheckerPool& Program::checkerPool() {
  std::call_once(checkerPoolOnce_, [this] {
    checkerHost_ = std::make_unique<ProgramCheckerHost>(*this);
    checkerPool_ = std::make_unique<CheckerPool>(*this, *checkerHost_);
  });
  return *checkerPool_;
}

checker::Checker& Program::getTypeChecker() {
  if (checker::Checker* task = storeTaskForQueries(); task != nullptr) {
    return *task;
  }
  return checkerPool().getCheckerNonExclusive();
}

checker::Checker& Program::getTypeCheckerForFile(ast::SourceFile* file) {
  if (checker::Checker* owner = storeTaskOwner(file); owner != nullptr) {
    return *owner;
  }
  if (checker::Checker* task = storeTaskForQueries(); task != nullptr) {
    return *task;
  }
  return checkerPool().getCheckerForFileNonExclusive(file);
}

std::pair<checker::Checker*, std::unique_lock<std::mutex>> Program::getTypeCheckerForFileExclusive(
    ast::SourceFile* file) {
  if (checker::Checker* owner = storeTaskOwner(file); owner != nullptr) {
    return {owner, std::unique_lock<std::mutex>()};
  }
  if (checker::Checker* task = storeTaskForQueries(); task != nullptr) {
    return {task, std::unique_lock<std::mutex>()};
  }
  return checkerPool().getCheckerForFileExclusive(file);
}

checker::Checker* Program::storeTaskForQueries() const {
  // Once the tasks have checked the files, a new pool checker would not see what they committed, so queries about files
  // no task checked go to the first task.
  return !storeTaskOwners_.empty() ? storeTaskCheckers_.front().get() : nullptr;
}

checker::Checker* Program::storeTaskOwner(ast::SourceFile* file) const {
  if (storeTaskOwners_.empty() || file == nullptr) {
    return nullptr;
  }
  std::span<ast::SourceFile* const> files = processed_.files;
  auto it = std::ranges::find(files, file);
  return it != files.end() ? storeTaskOwners_[static_cast<size_t>(it - files.begin())] : nullptr;
}

std::vector<ast::DiagnosticPtr> Program::getGlobalDiagnostics() {
  if (processed_.files.empty()) {
    return {};
  }
  bindSourceFiles();
  // The command line asks for global diagnostics before semantic ones. The tasks answer them, so the pool's checker
  // is not created and the tasks still run.
  if (storeTasks() > 1 && !storeTasksDeclined_ && checkerPool().createdCheckers().empty()) {
    createStoreTaskCheckers(storeTasks());
  }
  std::vector<ast::DiagnosticPtr> result;
  if (storeTaskCheckers_.empty() || !checkerPool().createdCheckers().empty()) {
    result = checkerPool().getGlobalDiagnostics();
  }
  if (storeTaskCheckers_.empty()) {
    return result;
  }
  for (const std::unique_ptr<checker::Checker>& c : storeTaskCheckers_) {
    std::vector<ast::DiagnosticPtr> d = c->getGlobalDiagnostics();
    result.insert(result.end(), std::make_move_iterator(d.begin()), std::make_move_iterator(d.end()));
  }
  return sortAndDeduplicateDiagnostics(std::move(result));
}

std::vector<std::string_view> Program::checkerUnportedFunctions() {
  std::vector<std::string_view> result;
  if (checkerPool_ == nullptr) {
    return result;
  }
  auto add = [&](const auto& checkers) {
    for (const std::unique_ptr<checker::Checker>& c : checkers) {
      for (std::string_view fn : c->unportedFunctions()) {
        if (std::ranges::find(result, fn) == result.end()) {
          result.push_back(fn);
        }
      }
    }
  };
  add(checkerPool_->createdCheckers());
  add(storeTaskCheckers_);
  return result;
}

std::vector<ast::DiagnosticPtr> Program::getProgramDiagnostics() {
  // Go also adds content mapper and content mapper option diagnostics, which tspp never has.
  std::vector<ast::DiagnosticPtr> result = programDiagnostics_;
  std::vector<ast::DiagnosticPtr> global = includeProcessor_.getDiagnostics(*this).getGlobalDiagnostics();
  result.insert(result.end(), global.begin(), global.end());
  return sortAndDeduplicateDiagnostics(std::move(result));
}

std::vector<ast::DiagnosticPtr> Program::getIncludeProcessorDiagnostics(ast::SourceFile* sourceFile) {
  if (skipTypeChecking(sourceFile, false)) {
    return {};
  }
  return getDiagnosticsWithPrecedingDirectives(
             sourceFile, includeProcessor_.getDiagnostics(*this).getDiagnosticsForFile(sourceFile))
      .first;
}

bool Program::skipTypeChecking(const ast::SourceFile* sourceFile, bool ignoreNoCheck) const {
  return (!ignoreNoCheck && core::isTrue(options().noCheck)) ||
         (core::isTrue(options().skipLibCheck) && sourceFile->isDeclarationFile) ||
         (core::isTrue(options().skipDefaultLibCheck) &&
          isSourceFileDefaultLibrary(sourceFile->parseOptions.pathKey)) ||
         isSourceFromProjectReference(sourceFile->parseOptions.pathKey) ||
         !canIncludeBindAndCheckDiagnostics(sourceFile);
}

bool Program::canIncludeBindAndCheckDiagnostics(const ast::SourceFile* sourceFile) const {
  if (sourceFile->checkJsDirective.has_value() && !sourceFile->checkJsDirective->enabled) {
    return false;
  }

  if (sourceFile->scriptKind == core::ScriptKind::TS || sourceFile->scriptKind == core::ScriptKind::TSX) {
    return true;
  }

  bool isJS = sourceFile->scriptKind == core::ScriptKind::JS || sourceFile->scriptKind == core::ScriptKind::JSX;
  bool isCheckJS = isJS && ast::isCheckJSEnabledForFile(sourceFile, options());
  bool isPlainJS = ast::isPlainJSFile(sourceFile, options().checkJs);

  // By default, only type-check .ts, .tsx, plain JS, and checked JS
  // - plain JS: .js files with no // ts-check and checkJs: undefined
  // - check JS: .js files with either // ts-check or checkJs: true
  return isPlainJS || isCheckJS;
}

namespace {

bool hasZeroOrOneAsteriskCharacter(std::string_view str);
bool isCommentOrBlankLine(std::string_view text, size_t pos);
const std::unordered_set<int32_t>& plainJSErrors();
bool moduleResolutionSupportsPackageJsonExportsAndImports(core::ModuleResolutionKind moduleResolution);
bool emitModuleKindIsNonNodeESM(core::ModuleKind moduleKind);

}  // namespace

void Program::verifyCompilerOptions() {
  const core::CompilerOptions& options = this->options();

  ast::SourceFile* sourceFile = nullptr;
  if (opts_.config->configFile != nullptr) {
    sourceFile = opts_.config->configFile->sourceFile.get();
  }
  tspath::RootedFilePath configFilePath = sourceFile != nullptr ? sourceFile->fileName() : tspath::RootedFilePath();

  ast::Node* compilerOptionsPropertySyntax =
      tsoptions::forEachTsConfigPropArray(sourceFile, "compilerOptions", [](ast::Node* property) { return property; });
  ast::Node* compilerOptionsObjectLiteralSyntax = nullptr;
  if (compilerOptionsPropertySyntax != nullptr) {
    ast::Node* initializer = compilerOptionsPropertySyntax->asPropertyAssignment()->initializer;
    if (initializer != nullptr && ast::isObjectLiteralExpression(initializer)) {
      compilerOptionsObjectLiteralSyntax = initializer;
    }
  }

  auto createOptionDiagnosticInObjectLiteralSyntax = [&](ast::Node* objectLiteral, bool onKey, std::string_view key1,
                                                         std::string_view key2, const diagnostics::Message& message,
                                                         const std::vector<std::string>& args) -> ast::DiagnosticPtr {
    ast::DiagnosticPtr diag = tsoptions::forEachPropertyAssignment(
        objectLiteral, key1,
        [&](ast::Node* property) {
          ast::Node* node = onKey ? property->name() : property->asPropertyAssignment()->initializer;
          return tsoptions::createDiagnosticForNodeInSourceFile(sourceFile, node, message, args);
        },
        key2);
    if (diag != nullptr) {
      programDiagnostics_.push_back(diag);
    }
    return diag;
  };

  auto createCompilerOptionsDiagnostic = [&](const diagnostics::Message& message,
                                             const std::vector<std::string>& args) -> ast::DiagnosticPtr {
    ast::DiagnosticPtr diag;
    if (compilerOptionsPropertySyntax != nullptr) {
      diag = tsoptions::createDiagnosticForNodeInSourceFile(sourceFile, compilerOptionsPropertySyntax->name(), message,
                                                            args);
    } else {
      diag = ast::newCompilerDiagnostic(message, args);
    }
    programDiagnostics_.push_back(diag);
    return diag;
  };

  auto createDiagnosticForOption = [&](bool onKey, std::string_view option1, std::string_view option2,
                                       const diagnostics::Message& message,
                                       const std::vector<std::string>& args) -> ast::DiagnosticPtr {
    ast::DiagnosticPtr diag = createOptionDiagnosticInObjectLiteralSyntax(compilerOptionsObjectLiteralSyntax, onKey,
                                                                          option1, option2, message, args);
    if (diag == nullptr) {
      diag = createCompilerOptionsDiagnostic(message, args);
    }
    return diag;
  };

  auto createDiagnosticForOptionName = [&](const diagnostics::Message& message, std::string_view option1,
                                           std::string_view option2, std::vector<std::string> args = {}) {
    std::vector<std::string> newArgs = {std::string(option1), std::string(option2)};
    newArgs.insert(newArgs.end(), args.begin(), args.end());
    createDiagnosticForOption(true /*onKey*/, option1, option2, message, newArgs);
  };

  auto createOptionValueDiagnostic = [&](std::string_view option1, const diagnostics::Message& message,
                                         std::vector<std::string> args = {}) {
    createDiagnosticForOption(false /*onKey*/, option1, "", message, args);
  };

  auto createRemovedOptionDiagnostic = [&](std::string_view name, std::string_view value,
                                           const std::string& useInstead) {
    const diagnostics::Message* message;
    std::vector<std::string> args;
    if (value.empty()) {
      message = &diagnostics::Option_0_has_been_removed_Please_remove_it_from_your_configuration;
      args = {std::string(name)};
    } else {
      message = &diagnostics::Option_0_1_has_been_removed_Please_remove_it_from_your_configuration;
      args = {std::string(name), std::string(value)};
    }
    ast::DiagnosticPtr diag = createDiagnosticForOption(value.empty(), name, "", *message, args);
    if (!useInstead.empty()) {
      diag->addMessageChain(ast::newCompilerDiagnostic(diagnostics::Use_0_instead, {useInstead}));
    }
  };

  // Removed in TS7

  if (!options.baseUrl.empty()) {
    // BaseUrl will have been turned absolute by this point.
    std::string useInstead;
    if (!configFilePath.empty()) {
      std::string relative =
          tspath::getRelativePathFromFile(configFilePath.asString(), options.baseUrl.asString(), caseSensitivity_);
      if (!(relative.starts_with("./") || relative.starts_with("../"))) {
        relative = "./" + relative;
      }
      std::string suggestion = tspath::combinePaths(relative, "*");
      std::string quoted;
      gostd::json::appendQuote(quoted, suggestion);
      useInstead = "\"paths\": {\"*\": [" + quoted + "]}";
    }
    createRemovedOptionDiagnostic("baseUrl", "", useInstead);
  }

  if (!options.outFile.empty()) {
    createRemovedOptionDiagnostic("outFile", "", "");
  }

  if (options.target == core::ScriptTarget::ES5) {
    createRemovedOptionDiagnostic("target", "ES5", "");
  }

  if (options.module == core::ModuleKind::AMD) {
    createRemovedOptionDiagnostic("module", "AMD", "");
  }
  if (options.module == core::ModuleKind::System) {
    createRemovedOptionDiagnostic("module", "System", "");
  }
  if (options.module == core::ModuleKind::UMD) {
    createRemovedOptionDiagnostic("module", "UMD", "");
  }

  if (options.moduleResolution == core::ModuleResolutionKind::Classic) {
    createRemovedOptionDiagnostic("moduleResolution", "Classic", "");
  }

  if (core::isFalse(options.alwaysStrict)) {
    createRemovedOptionDiagnostic("alwaysStrict", "false", "");
  }

  if (core::isFalse(options.esModuleInterop)) {
    createRemovedOptionDiagnostic("esModuleInterop", "false", "");
  }

  if (core::isFalse(options.allowSyntheticDefaultImports)) {
    createRemovedOptionDiagnostic("allowSyntheticDefaultImports", "false", "");
  }

  if (options.moduleResolution == core::ModuleResolutionKind::Node10) {
    createRemovedOptionDiagnostic("moduleResolution", "node10", "");
  }

  if (options.downlevelIteration != core::Tristate::Unknown) {
    createRemovedOptionDiagnostic("downlevelIteration", "", "");
  }

  if (core::isTrue(options.strictPropertyInitialization) &&
      !core::getStrictOptionValue(options, options.strictNullChecks)) {
    createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_without_specifying_option_1,
                                  "strictPropertyInitialization", "strictNullChecks");
  }
  if (core::isTrue(options.exactOptionalPropertyTypes) &&
      !core::getStrictOptionValue(options, options.strictNullChecks)) {
    createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_without_specifying_option_1,
                                  "exactOptionalPropertyTypes", "strictNullChecks");
  }

  if (core::isTrue(options.isolatedDeclarations)) {
    if (core::getAllowJS(options)) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_with_option_1, "allowJs",
                                    "isolatedDeclarations");
    }
    if (!core::getEmitDeclarations(options)) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_without_specifying_option_1_or_option_2,
                                    "isolatedDeclarations", "declaration", {"composite"});
    }
  }

  if (core::isTrue(options.inlineSourceMap)) {
    if (core::isTrue(options.sourceMap)) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_with_option_1, "sourceMap",
                                    "inlineSourceMap");
    }
    if (!options.mapRoot.empty()) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_with_option_1, "mapRoot",
                                    "inlineSourceMap");
    }
  }

  if (core::isTrue(options.composite)) {
    if (core::isFalse(options.declaration)) {
      createDiagnosticForOptionName(diagnostics::Composite_projects_may_not_disable_declaration_emit, "declaration",
                                    "");
    }
    if (core::isFalse(options.incremental)) {
      createDiagnosticForOptionName(diagnostics::Composite_projects_may_not_disable_incremental_compilation,
                                    "declaration", "");
    }
  }

  if (options.tsBuildInfoFile.empty() && core::isTrue(options.incremental) && options.configFilePath.empty()) {
    createCompilerOptionsDiagnostic(
        diagnostics::
            Option_incremental_is_only_valid_with_a_known_configuration_file_like_tsconfig_json_or_when_tsBuildInfoFile_is_explicitly_provided,
        {});
  }

  verifyProjectReferences();

  if (core::isTrue(options.composite)) {
    std::unordered_set<tspath::PathKey> rootPaths;
    for (const tspath::RootedFilePath& fileName : opts_.config->fileNames()) {
      rootPaths.insert(caseSensitivity_.pathKey(fileName.asPath()));
    }
    for (ast::SourceFile* file : processed_.files) {
      // Go uses the canonical source file of a content-mapped supplemental file, which tspp never has.
      const tspath::PathKey& rootPath = file->parseOptions.pathKey;
      if (sourceFileMayBeEmitted(*file, *this, false, false) && !rootPaths.contains(rootPath)) {
        auto explanation = std::make_shared<IncludeExplainingDiagnostic>();
        explanation->file = file->parseOptions.pathKey;
        explanation->message =
            &diagnostics::
                File_0_is_not_listed_within_the_file_list_of_project_1_Projects_must_list_all_files_or_use_an_include_pattern;
        explanation->args = {file->fileName().asString(), configFilePath.asString()};
        auto d = std::make_shared<ProcessingDiagnostic>();
        d->kind = ProcessingDiagnosticKind::ExplainingFileInclude;
        d->explanation = std::move(explanation);
        addProcessingDiagnostic(std::move(d));
      }
    }
  }

  auto forEachOptionPathsSyntax = [&](auto&& callback) -> ast::DiagnosticPtr {
    return tsoptions::forEachPropertyAssignment(compilerOptionsObjectLiteralSyntax, "paths", callback);
  };

  auto createDiagnosticForOptionPaths = [&](bool onKey, const std::string& key, const diagnostics::Message& message,
                                            const std::vector<std::string>& args) -> ast::DiagnosticPtr {
    ast::DiagnosticPtr diag = forEachOptionPathsSyntax([&](ast::Node* pathProp) -> ast::DiagnosticPtr {
      ast::Node* initializer = pathProp->asPropertyAssignment()->initializer;
      if (ast::isObjectLiteralExpression(initializer)) {
        return createOptionDiagnosticInObjectLiteralSyntax(initializer, onKey, key, "", message, args);
      }
      return nullptr;
    });
    if (diag == nullptr) {
      diag = createCompilerOptionsDiagnostic(message, args);
    }
    return diag;
  };

  auto createDiagnosticForOptionPathKeyValue = [&](const std::string& key, size_t valueIndex,
                                                   const diagnostics::Message& message,
                                                   const std::vector<std::string>& args) -> ast::DiagnosticPtr {
    ast::DiagnosticPtr diag = forEachOptionPathsSyntax([&](ast::Node* pathProp) -> ast::DiagnosticPtr {
      ast::Node* pathsInitializer = pathProp->asPropertyAssignment()->initializer;
      if (ast::isObjectLiteralExpression(pathsInitializer)) {
        return tsoptions::forEachPropertyAssignment(
            pathsInitializer, key, [&](ast::Node* keyProps) -> ast::DiagnosticPtr {
              ast::Node* initializer = keyProps->asPropertyAssignment()->initializer;
              if (ast::isArrayLiteralExpression(initializer)) {
                std::span<ast::Node* const> elements = initializer->elements();
                if (elements.size() > valueIndex) {
                  ast::DiagnosticPtr d =
                      tsoptions::createDiagnosticForNodeInSourceFile(sourceFile, elements[valueIndex], message, args);
                  programDiagnostics_.push_back(d);
                  return d;
                }
              }
              return nullptr;
            });
      }
      return nullptr;
    });
    if (diag == nullptr) {
      diag = createCompilerOptionsDiagnostic(message, args);
    }
    return diag;
  };

  if (options.paths != nullptr) {
    for (const std::string& key : options.paths->keys()) {
      const core::Slice<std::string>& value = *options.paths->get(key);
      // !!! This code does not handle cases where where the path mappings have the wrong types,
      // as that information is mostly lost during the parsing process.
      if (!hasZeroOrOneAsteriskCharacter(key)) {
        createDiagnosticForOptionPaths(true /*onKey*/, key,
                                       diagnostics::Pattern_0_can_have_at_most_one_Asterisk_character, {key});
      }
      if (value.isNil()) {
        createDiagnosticForOptionPaths(false /*onKey*/, key,
                                       diagnostics::Substitutions_for_pattern_0_should_be_an_array, {key});
      } else if (value.empty()) {
        createDiagnosticForOptionPaths(false /*onKey*/, key,
                                       diagnostics::Substitutions_for_pattern_0_shouldn_t_be_an_empty_array, {key});
      }
      for (size_t i = 0; i < value.size(); ++i) {
        const std::string& subst = value[i];
        if (!hasZeroOrOneAsteriskCharacter(subst)) {
          createDiagnosticForOptionPathKeyValue(
              key, i, diagnostics::Substitution_0_in_pattern_1_can_have_at_most_one_Asterisk_character, {subst, key});
        }
        if (!tspath::pathIsRelative(subst) && !tspath::pathIsAbsolute(subst)) {
          createDiagnosticForOptionPathKeyValue(
              key, i, diagnostics::Non_relative_paths_are_not_allowed_Did_you_forget_a_leading_Slash, {});
        } else if (vfs::osvfs::isNetworkPath(
                       tspath::getNormalizedAbsolutePath(subst, core::getPathsBasePath(options, baseDirectory())))) {
          createDiagnosticForOptionPathKeyValue(key, i, diagnostics::Network_path_0_is_not_supported, {subst});
        }
      }
    }
  }

  if (core::isFalseOrUnknown(options.sourceMap) && core::isFalseOrUnknown(options.inlineSourceMap)) {
    if (core::isTrue(options.inlineSources)) {
      createDiagnosticForOptionName(
          diagnostics::Option_0_can_only_be_used_when_either_option_inlineSourceMap_or_option_sourceMap_is_provided,
          "inlineSources", "");
    }
    if (!options.sourceRoot.empty()) {
      createDiagnosticForOptionName(
          diagnostics::Option_0_can_only_be_used_when_either_option_inlineSourceMap_or_option_sourceMap_is_provided,
          "sourceRoot", "");
    }
  }

  if (!options.mapRoot.empty() && !(core::isTrue(options.sourceMap) || core::isTrue(options.declarationMap))) {
    // Error to specify --mapRoot without --sourcemap
    createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_without_specifying_option_1_or_option_2,
                                  "mapRoot", "sourceMap", {"declarationMap"});
  }

  if (!options.declarationDir.empty()) {
    if (!core::getEmitDeclarations(options)) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_without_specifying_option_1_or_option_2,
                                    "declarationDir", "declaration", {"composite"});
    }
  }

  if (core::isTrue(options.declarationMap) && !core::getEmitDeclarations(options)) {
    createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_without_specifying_option_1_or_option_2,
                                  "declarationMap", "declaration", {"composite"});
  }

  if (!options.lib.isNil() && core::isTrue(options.noLib)) {
    createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_with_option_1, "lib", "noLib");
  }

  if (core::isTrue(options.isolatedModules) || core::isTrue(options.verbatimModuleSyntax)) {
    if (core::isFalse(options.preserveConstEnums)) {
      createDiagnosticForOptionName(
          diagnostics::Option_preserveConstEnums_cannot_be_disabled_when_0_is_enabled,
          core::isTrue(options.verbatimModuleSyntax) ? "verbatimModuleSyntax" : "isolatedModules",
          "preserveConstEnums");
    }
  }

  if (!options.outDir.empty() || !options.rootDir.empty() || !options.sourceRoot.empty() || !options.mapRoot.empty() ||
      (core::getEmitDeclarations(options) && !options.declarationDir.empty())) {
    // !!! sheetal checkSourceFilesBelongToPath - for root Dir and configFile - explaining why file is in the program
    tspath::RootedDirectoryPath dir = commonSourceDirectory();
    if (!options.outDir.empty() && dir.empty() &&
        std::any_of(processed_.files.begin(), processed_.files.end(),
                    [](ast::SourceFile* f) { return tspath::getRootLength(f->fileName().asString()) > 1; })) {
      createDiagnosticForOptionName(diagnostics::Cannot_find_the_common_subdirectory_path_for_the_input_files, "outDir",
                                    "");
    }
  }

  if (!core::isTrue(options.noEmit) && !core::isTrue(options.composite) && options.rootDir.empty() &&
      !options.configFilePath.empty() &&
      (!options.outDir.empty() || (core::getEmitDeclarations(options) && !options.declarationDir.empty()) ||
       !options.outFile.empty())) {
    // Check if rootDir inferred changed and issue diagnostic
    tspath::RootedDirectoryPath dir = commonSourceDirectory();
    std::vector<tspath::RootedFilePath> emittedFiles;
    for (ast::SourceFile* file : processed_.files) {
      if (!file->isDeclarationFile && sourceFileMayBeEmitted(*file, *this, false, false)) {
        emittedFiles.push_back(file->fileName());
      }
    }
    tspath::RootedDirectoryPath dir59 =
        outputpaths::getComputedCommonSourceDirectory(emittedFiles, baseDirectory(), caseSensitivity_);
    if (!dir59.empty() && caseSensitivity_.comparePaths(dir.asPath(), dir59.asPath()) != 0) {
      // change in layout
      std::string option1;
      if (!options.outFile.empty()) {
        option1 = "outFile";
      } else if (!options.outDir.empty()) {
        option1 = "outDir";
      } else {
        option1 = "declarationDir";
      }
      std::string option2;
      if (options.outFile.empty() && !options.outDir.empty()) {
        option2 = "declarationDir";
      }
      std::string commonSourceDirectoryText = dir59.asString();
      if (tspath::RelativePath relativePath;
          caseSensitivity_.relativePathFromFileToPath(options.configFilePath, dir59.asPath(), relativePath)) {
        commonSourceDirectoryText = relativePath.asModuleSpecifier().asString();
      }
      ast::DiagnosticPtr diag = createDiagnosticForOption(
          true /*onKey*/, option1, option2,
          diagnostics::
              The_common_source_directory_of_0_is_1_The_rootDir_setting_must_be_explicitly_set_to_this_or_another_path_to_adjust_your_output_s_file_layout,
          {std::string(options.configFilePath.baseName()), commonSourceDirectoryText});
      diag->addMessageChain(ast::newCompilerDiagnostic(
          diagnostics::Visit_https_Colon_Slash_Slashaka_ms_Slashts6_for_migration_information));
    }
  }

  if (core::isTrue(options.checkJs) && !core::getAllowJS(options)) {
    createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_without_specifying_option_1, "checkJs",
                                  "allowJs");
  }

  if (core::isTrue(options.emitDeclarationOnly)) {
    if (!core::getEmitDeclarations(options)) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_without_specifying_option_1_or_option_2,
                                    "emitDeclarationOnly", "declaration", {"composite"});
    }
  }

  if (core::isTrue(options.emitDecoratorMetadata) && core::isFalseOrUnknown(options.experimentalDecorators)) {
    createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_without_specifying_option_1,
                                  "emitDecoratorMetadata", "experimentalDecorators");
  }

  bool jsxIsReactJSX = options.jsx == core::JsxEmit::ReactJSX || options.jsx == core::JsxEmit::ReactJSXDev;
  if (!options.jsxFactory.empty()) {
    if (!options.reactNamespace.empty()) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_with_option_1, "reactNamespace",
                                    "jsxFactory");
    }
    if (jsxIsReactJSX) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_when_option_jsx_is_1, "jsxFactory",
                                    std::string(core::toString(options.jsx)));
    }
    if (!parser::parseIsolatedEntityName(options.jsxFactory)) {
      createOptionValueDiagnostic(
          "jsxFactory", diagnostics::Invalid_value_for_jsxFactory_0_is_not_a_valid_identifier_or_qualified_name,
          {options.jsxFactory});
    }
  } else if (!options.reactNamespace.empty() &&
             !scanner::isIdentifierText(options.reactNamespace, core::LanguageVariant::Standard)) {
    createOptionValueDiagnostic("reactNamespace",
                                diagnostics::Invalid_value_for_reactNamespace_0_is_not_a_valid_identifier,
                                {options.reactNamespace});
  }

  if (!options.jsxFragmentFactory.empty()) {
    if (options.jsxFactory.empty()) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_without_specifying_option_1,
                                    "jsxFragmentFactory", "jsxFactory");
    }
    if (jsxIsReactJSX) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_when_option_jsx_is_1,
                                    "jsxFragmentFactory", std::string(core::toString(options.jsx)));
    }
    if (!parser::parseIsolatedEntityName(options.jsxFragmentFactory)) {
      createOptionValueDiagnostic(
          "jsxFragmentFactory",
          diagnostics::Invalid_value_for_jsxFragmentFactory_0_is_not_a_valid_identifier_or_qualified_name,
          {options.jsxFragmentFactory});
    }
  }

  if (!options.reactNamespace.empty()) {
    if (jsxIsReactJSX) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_when_option_jsx_is_1, "reactNamespace",
                                    std::string(core::toString(options.jsx)));
    }
  }

  if (!options.jsxImportSource.empty()) {
    if (options.jsx == core::JsxEmit::React) {
      createDiagnosticForOptionName(diagnostics::Option_0_cannot_be_specified_when_option_jsx_is_1, "jsxImportSource",
                                    std::string(core::toString(options.jsx)));
    }
  }

  core::ModuleKind moduleKind = core::getEmitModuleKind(options);

  if (core::isTrue(options.allowImportingTsExtensions) &&
      !(core::isTrue(options.noEmit) || core::isTrue(options.emitDeclarationOnly) ||
        core::isTrue(options.rewriteRelativeImportExtensions))) {
    createOptionValueDiagnostic(
        "allowImportingTsExtensions",
        diagnostics::
            Option_allowImportingTsExtensions_can_only_be_used_when_one_of_noEmit_emitDeclarationOnly_or_rewriteRelativeImportExtensions_is_set);
  }

  core::ModuleResolutionKind moduleResolution = core::getModuleResolutionKind(options);
  if (core::isTrue(options.resolvePackageJsonExports) &&
      !moduleResolutionSupportsPackageJsonExportsAndImports(moduleResolution)) {
    createDiagnosticForOptionName(
        diagnostics::Option_0_can_only_be_used_when_moduleResolution_is_set_to_node16_nodenext_or_bundler,
        "resolvePackageJsonExports", "");
  }
  if (core::isTrue(options.resolvePackageJsonImports) &&
      !moduleResolutionSupportsPackageJsonExportsAndImports(moduleResolution)) {
    createDiagnosticForOptionName(
        diagnostics::Option_0_can_only_be_used_when_moduleResolution_is_set_to_node16_nodenext_or_bundler,
        "resolvePackageJsonImports", "");
  }
  if (!options.customConditions.isNil() && !moduleResolutionSupportsPackageJsonExportsAndImports(moduleResolution)) {
    createDiagnosticForOptionName(
        diagnostics::Option_0_can_only_be_used_when_moduleResolution_is_set_to_node16_nodenext_or_bundler,
        "customConditions", "");
  }

  if (moduleResolution == core::ModuleResolutionKind::Bundler && !emitModuleKindIsNonNodeESM(moduleKind) &&
      moduleKind != core::ModuleKind::Preserve && moduleKind != core::ModuleKind::CommonJS) {
    createOptionValueDiagnostic(
        "moduleResolution",
        diagnostics::Option_0_can_only_be_used_when_module_is_set_to_preserve_commonjs_or_es2015_or_later, {"bundler"});
  }

  if (core::ModuleKind::Node16 <= moduleKind && moduleKind <= core::ModuleKind::NodeNext &&
      !(core::ModuleResolutionKind::Node16 <= moduleResolution &&
        moduleResolution <= core::ModuleResolutionKind::NodeNext)) {
    std::string moduleKindName = core::toString(moduleKind);
    std::string moduleResolutionName = "Node16";
    if (std::optional<core::ModuleResolutionKind> v = core::moduleKindToModuleResolutionKind(moduleKind)) {
      moduleResolutionName = std::string(core::toString(*v));
    }
    createOptionValueDiagnostic(
        "moduleResolution",
        diagnostics::Option_moduleResolution_must_be_set_to_0_or_left_unspecified_when_option_module_is_set_to_1,
        {moduleResolutionName, moduleKindName});
  } else if (core::ModuleResolutionKind::Node16 <= moduleResolution &&
             moduleResolution <= core::ModuleResolutionKind::NodeNext &&
             !(core::ModuleKind::Node16 <= moduleKind && moduleKind <= core::ModuleKind::NodeNext)) {
    std::string moduleResolutionName(core::toString(moduleResolution));
    createOptionValueDiagnostic("module",
                                diagnostics::Option_module_must_be_set_to_0_when_option_moduleResolution_is_set_to_1,
                                {moduleResolutionName, moduleResolutionName});
  }

  // !!! The below needs filesByName, which is not equivalent to p.filesByPath.

  // If the emit is enabled make sure that every output file is unique and not overwriting any of the input files
  if (!core::isTrue(options.noEmit) && !core::isTrue(options.suppressOutputPathCheck)) {
    std::unordered_set<tspath::PathKey> emitFilesSeen;

    // Verify that all the emit files are unique and don't overwrite input files
    auto verifyEmitFilePath = [&](const tspath::RootedFilePath& emitFileName) {
      if (!emitFileName.empty()) {
        tspath::PathKey emitFilePath = pathKeyForFileName(emitFileName);
        // Report error if the output overwrites input file
        if (processed_.filesByPath.contains(emitFilePath)) {
          ast::DiagnosticPtr diag = ast::newCompilerDiagnostic(
              diagnostics::Cannot_write_file_0_because_it_would_overwrite_input_file, {emitFileName.asString()});
          if (configFilePath.empty()) {
            // The program is from either an inferred project or an external project
            diag->addMessageChain(ast::newCompilerDiagnostic(
                diagnostics::
                    Adding_a_tsconfig_json_file_will_help_organize_projects_that_contain_both_TypeScript_and_JavaScript_files_Learn_more_at_https_Colon_Slash_Slashaka_ms_Slashtsconfig));
          }
          blockEmittingOfFile(emitFileName, diag);
        }

        // Report error if multiple files write into same file
        if (emitFilesSeen.contains(emitFilePath)) {
          // Already seen the same emit file - report error
          blockEmittingOfFile(
              emitFileName,
              ast::newCompilerDiagnostic(
                  diagnostics::Cannot_write_file_0_because_it_would_be_overwritten_by_multiple_input_files,
                  {emitFileName.asString()}));
        } else {
          emitFilesSeen.insert(emitFilePath);
        }
      }
    };

    std::vector<ast::SourceFile*> sourceFilesToEmit = getSourceFilesToEmit(*this, false, false);
    outputpaths::forEachEmittedFile(
        *this, options,
        [&](const outputpaths::OutputPaths& emitFileNames, const ast::SourceFile&) {
          verifyEmitFilePath(emitFileNames.jsFilePath);
          verifyEmitFilePath(emitFileNames.sourceMapFilePath);
          verifyEmitFilePath(emitFileNames.declarationFilePath);
          verifyEmitFilePath(emitFileNames.declarationMapPath);
          return false;
        },
        sourceFilesToEmit, false);
    verifyEmitFilePath(opts_.config->getBuildInfoFileName());
  }
}

void Program::blockEmittingOfFile(const tspath::RootedFilePath& emitFileName, ast::DiagnosticPtr diag) {
  hasEmitBlockingDiagnostics_.insert(pathKeyForFileName(emitFileName));
  programDiagnostics_.push_back(std::move(diag));
}

bool Program::isEmitBlocked(const tspath::RootedFilePath& emitFileName) const {
  return hasEmitBlockingDiagnostics_.contains(pathKeyForFileName(emitFileName));
}

void Program::verifyProjectReferences() {
  tspath::RootedFilePath buildInfoFileName = !core::isTrue(options().suppressOutputPathCheck)
                                                 ? opts_.config->getBuildInfoFileName()
                                                 : tspath::RootedFilePath();
  auto createDiagnosticForReference = [&](const tsoptions::ParsedCommandLine& config, size_t index,
                                          const diagnostics::Message& message, std::vector<std::string> args) {
    ast::DiagnosticPtr diag = tsoptions::createDiagnosticAtReferenceSyntax(config, index, message, args);
    if (diag == nullptr) {
      diag = ast::newCompilerDiagnostic(message, std::move(args));
    }
    programDiagnostics_.push_back(std::move(diag));
  };

  processed_.projectReferenceFileMapper->rangeResolvedProjectReference([&](const tspath::PathKey&,
                                                                           tsoptions::ParsedCommandLine* config,
                                                                           tsoptions::ParsedCommandLine* parent,
                                                                           size_t index) {
    const core::ProjectReference& ref = *parent->projectReferences()[index];
    // !!! Deprecated in 5.0 and removed since 5.5
    // verifyRemovedProjectReference(ref, parent, index);
    if (config == nullptr) {
      createDiagnosticForReference(*parent, index, diagnostics::File_0_not_found, {ref.path.asString()});
      return true;
    }
    const core::CompilerOptions& refOptions = *config->compilerOptions();
    if (!core::isTrue(refOptions.composite) || core::isTrue(refOptions.noEmit)) {
      if (!parent->fileNames().empty()) {
        if (!core::isTrue(refOptions.composite)) {
          createDiagnosticForReference(*parent, index,
                                       diagnostics::Referenced_project_0_must_have_setting_composite_Colon_true,
                                       {ref.path.asString()});
        }
        if (core::isTrue(refOptions.noEmit)) {
          createDiagnosticForReference(*parent, index, diagnostics::Referenced_project_0_may_not_disable_emit,
                                       {ref.path.asString()});
        }
      }
    }
    if (!buildInfoFileName.empty() && buildInfoFileName == config->getBuildInfoFileName()) {
      createDiagnosticForReference(
          *parent, index,
          diagnostics::Cannot_write_file_0_because_it_will_overwrite_tsbuildinfo_file_generated_by_referenced_project_1,
          {buildInfoFileName.asString(), ref.path.asString()});
      hasEmitBlockingDiagnostics_.insert(pathKeyForFileName(buildInfoFileName));
    }
    return true;
  });
}

namespace {

bool hasZeroOrOneAsteriskCharacter(std::string_view str) { return std::count(str.begin(), str.end(), '*') <= 1; }

bool moduleResolutionSupportsPackageJsonExportsAndImports(core::ModuleResolutionKind moduleResolution) {
  return (moduleResolution >= core::ModuleResolutionKind::Node16 &&
          moduleResolution <= core::ModuleResolutionKind::NodeNext) ||
         moduleResolution == core::ModuleResolutionKind::Bundler;
}

bool emitModuleKindIsNonNodeESM(core::ModuleKind moduleKind) {
  return moduleKind >= core::ModuleKind::ES2015 && moduleKind <= core::ModuleKind::ESNext;
}

}  // namespace

std::vector<ast::DiagnosticPtr> Program::getSemanticDiagnosticsWithChecker(checker::Checker& c,
                                                                           ast::SourceFile* sourceFile) {
  std::vector<ast::DiagnosticPtr> result =
      filterNoEmitSemanticDiagnostics(getBindAndCheckDiagnosticsWithChecker(c, sourceFile), options());
  std::vector<ast::DiagnosticPtr> include = getIncludeProcessorDiagnostics(sourceFile);
  result.insert(result.end(), include.begin(), include.end());
  return result;
}

std::vector<ast::DiagnosticPtr> Program::getSuggestionDiagnosticsWithChecker(checker::Checker& c,
                                                                             ast::SourceFile* sourceFile) {
  if (skipTypeChecking(sourceFile, false)) {
    return {};
  }
  std::vector<ast::DiagnosticPtr> result = c.getSuggestionDiagnostics(sourceFile);
  // storeTasks(): another task may have reported a suggestion in this file while checking its own, and suggestions do
  // not travel through the store as diagnostics do.
  for (const std::unique_ptr<checker::Checker>& task : storeTaskCheckers_) {
    if (task.get() != &c) {
      std::ranges::move(task->reportedSuggestions(sourceFile), std::back_inserter(result));
    }
  }
  return result;
}

// Several store-mode checkers share the program's files, so each reads what the others committed. A file's diagnostics
// come from the checker that checked it, after it has taken in every committed diagnostic, as single-task store mode
// reports them.
bool Program::createStoreTaskCheckers(int tasks) {
  if (!storeTaskCheckers_.empty()) {
    return true;
  }
  checkerPool();
  // Without a prelude each task would rerun startup on its own, and startup can leave state behind that depends on
  // which task ran it, so the program runs as one task.
  if (storeTasksDeclined_ || checkerPrelude() == nullptr) {
    storeTasksDeclined_ = true;
    return false;
  }
  // Skipped files (often the entire standard library) need no worker. With at most one
  // eligible file, use the pool's single store task, just as with --store --checkers 1.
  size_t count = 0;
  for (ast::SourceFile* file : processed_.files) {
    if (!skipTypeChecking(file, false) && ++count == static_cast<size_t>(tasks)) {
      break;
    }
  }
  if (count < 2) {
    storeTasksDeclined_ = true;
    return false;
  }
  for (size_t t = 0; t < count; t++) {
    storeTaskCheckers_.push_back(
        std::make_unique<checker::Checker>(*checkerHost_, checker::Checker::StoreRole::Shared));
  }
  return true;
}

void Program::checkWithStoreTasks(ast::SourceFile* firstFile) {
  std::span<ast::SourceFile* const> files = processed_.files;
  if (storeTaskOwners_.empty()) {
    std::vector<checker::Checker*> owners(files.size());
    const size_t tasks = storeTaskCheckers_.size();
    auto check = [&](size_t task, size_t i) {
      checker::Checker* c = storeTaskCheckers_[task].get();
      c->checkStoreFile(files[i]);
      owners[i] = c;
    };
    std::vector<size_t> work;
    checker::CheckerStore* store = checkerStore();
    store->setFirstFile(firstFile);
    for (size_t i = 0; i < files.size(); i++) {
      if (skipTypeChecking(files[i], false)) {
        // Skipped files cannot race a later file to instantiate a type.
        store->program().markFinal(store->fileIdOf(files[i]));
        continue;
      }
      if (files[i] == firstFile) {
        // A file-specific query sets the check order. Finish it before another file can cache the result
        // of a cycle and move its diagnostic. The first tasks can then start the other files.
        check(tasks - 1, i);
      } else {
        work.push_back(i);
      }
    }
    if (opts_.storeTaskThreads) {
      // A worker that sees a retry finishes its current statement or deferred
      // node to release its claims. Don't start another file on that worker.
      // Start each task with a distinct file. After that, take the next file in program order as soon as
      // a checker is free. The cursor only assigns indices. Waiting for the group publishes each file's owner.
      std::atomic<size_t> next{tasks};
      tbb::this_task_arena::isolate([&] {
        core::WorkGroup group(false);
        for (size_t task = 0; task < std::min(tasks, work.size()) && !store->orderDependent(); task++) {
          group.queue([&, task] {
            for (size_t index = task; index < work.size() && !store->orderDependent();
                 index = next.fetch_add(1, std::memory_order_relaxed)) {
              check(task, work[index]);
            }
          });
        }
        group.runAndWait();
      });
    } else {
      for (size_t index = 0; index < work.size() && !store->orderDependent(); index++) {
        check(index % tasks, work[index]);
      }
    }
    if (store->orderDependent() || !checker::Checker::storeVariancesAgree(*store)) {
#ifdef TSPP_CENSUS
      checker::census::record(checker::census::Event::StoreRecheck, 0, nullptr);
#endif
      // Store mode reserved a single checker in the pool, still unused. Let collectCheckerDiagnostics
      // check the files with it in program order (or as queried), without sharing or ranking types.
      // It collects each file's diagnostics before a later file can add an error to an earlier one.
      storeTaskCheckers_.clear();
      store_.reset();
      prelude_.reset();
      recheckedWithOneTask_ = true;
      return;
    }
    storeTaskOwners_ = std::move(owners);
  }
  for (const std::unique_ptr<checker::Checker>& c : storeTaskCheckers_) {
    c->syncStoreDiagnostics();
  }
}

// getBindAndCheckDiagnosticsWithChecker gets semantic diagnostics for a single file, including bind diagnostics,
// checker diagnostics, and handling of @ts-ignore/@ts-expect-error directives.
std::vector<ast::DiagnosticPtr> Program::getBindAndCheckDiagnosticsWithChecker(checker::Checker& fileChecker,
                                                                               ast::SourceFile* sourceFile) {
  const core::CompilerOptions& compilerOptions = options();
  if (skipTypeChecking(sourceFile, false)) {
    return {};
  }

  std::vector<ast::DiagnosticPtr> diags;
  {
    // Checker creation forces binding, so bind diagnostics will be populated.
    diags = sourceFile->bindDiagnostics;
    std::vector<ast::DiagnosticPtr> checkDiags = fileChecker.getDiagnostics(sourceFile);
    diags.insert(diags.end(), std::make_move_iterator(checkDiags.begin()), std::make_move_iterator(checkDiags.end()));
  }

  bool isPlainJS = ast::isPlainJSFile(sourceFile, compilerOptions.checkJs);
  if (isPlainJS) {
    std::erase_if(diags, [](const ast::DiagnosticPtr& d) { return !plainJSErrors().contains(d->code()); });
    return diags;
  }

  bool isJS = sourceFile->scriptKind == core::ScriptKind::JS || sourceFile->scriptKind == core::ScriptKind::JSX;
  bool isCheckJS = isJS && ast::isCheckJSEnabledForFile(sourceFile, compilerOptions);
  if (isCheckJS) {
    diags.insert(diags.end(), sourceFile->jsdocDiagnostics.begin(), sourceFile->jsdocDiagnostics.end());
  }

  auto [filtered, directivesByLine] = getDiagnosticsWithPrecedingDirectives(sourceFile, std::move(diags));
  for (const auto& [line, directive] : directivesByLine) {
    // Above we changed all used directive kinds to @ts-ignore, so any @ts-expect-error directives that
    // remain are unused and thus errors.
    if (directive.kind == ast::CommentDirectiveKind::ExpectError) {
      filtered.push_back(ast::newDiagnostic(sourceFile, directive.loc, diagnostics::Unused_ts_expect_error_directive));
    }
  }
  // Go then applies content mappers' diagnostic directives; tspp runs no content mappers.
  return std::move(filtered);
}

std::pair<std::vector<ast::DiagnosticPtr>, std::map<int32_t, ast::CommentDirective>>
Program::getDiagnosticsWithPrecedingDirectives(ast::SourceFile* sourceFile, std::vector<ast::DiagnosticPtr> diags) {
  if (sourceFile->commentDirectives.empty()) {
    return {std::move(diags), {}};
  }
  // Build map of directives by line number. (Go iterates its map in random order; callers here see line order.)
  std::map<int32_t, ast::CommentDirective> directivesByLine;
  for (const ast::CommentDirective& directive : sourceFile->commentDirectives) {
    int32_t line = scanner::getECMALineOfPosition(sourceFile, directive.loc.pos());
    directivesByLine[line] = directive;
  }
  std::span<const core::TextPos> lineStarts = scanner::getECMALineStarts(sourceFile);
  std::vector<ast::DiagnosticPtr> filtered;
  filtered.reserve(diags.size());
  for (ast::DiagnosticPtr& diagnostic : diags) {
    bool ignoreDiagnostic = false;
    if (diagnostic->file() != sourceFile) {
      filtered.push_back(std::move(diagnostic));
      continue;
    }
    for (int32_t line = scanner::computeLineOfPosition(lineStarts, diagnostic->pos()) - 1; line >= 0; line--) {
      // If line contains a @ts-ignore or @ts-expect-error directive, ignore this diagnostic and change
      // the directive kind to @ts-ignore to indicate it was used.
      if (auto it = directivesByLine.find(line); it != directivesByLine.end()) {
        ignoreDiagnostic = true;
        it->second.kind = ast::CommentDirectiveKind::Ignore;
        break;
      }
      // Stop searching backwards when we encounter a line that isn't blank or a comment.
      if (!isCommentOrBlankLine(sourceFile->text, static_cast<size_t>(lineStarts[static_cast<size_t>(line)]))) {
        break;
      }
    }
    if (!ignoreDiagnostic) {
      filtered.push_back(std::move(diagnostic));
    }
  }
  return {std::move(filtered), std::move(directivesByLine)};
}

namespace {

bool isCommentOrBlankLine(std::string_view text, size_t pos) {
  while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) {
    pos++;
  }
  return pos == text.size() || (pos < text.size() && (text[pos] == '\r' || text[pos] == '\n')) ||
         (pos + 1 < text.size() && text[pos] == '/' && text[pos + 1] == '/');
}

}  // namespace

std::vector<ast::DiagnosticPtr> sortAndDeduplicateDiagnostics(std::vector<ast::DiagnosticPtr> diagnostics) {
  // Go slices.SortFunc is not stable; equal diagnostics are merged below, so their order does not matter.
  std::stable_sort(
      diagnostics.begin(), diagnostics.end(),
      [](const ast::DiagnosticPtr& a, const ast::DiagnosticPtr& b) { return ast::compareDiagnostics(*a, *b) < 0; });
  return compactAndMergeRelatedInfos(std::move(diagnostics));
}

int64_t Program::lineCount() const {
  int64_t count = 0;
  for (ast::SourceFile* file : processed_.files) {
    count += static_cast<int64_t>(file->ecmaLineMap().size());
  }
  return count;
}

int64_t Program::identifierCount() const {
  int64_t count = 0;
  for (ast::SourceFile* file : processed_.files) {
    count += file->identifierCount;
  }
  return count;
}

// Every checker of the program: the store's tasks when they ran, otherwise the pool's.
void Program::forEachChecker(core::FunctionRef<void(checker::Checker& c)> cb) {
  if (storeTaskCheckers_.empty()) {
    checkerPool().forEachCheckerParallel([&](size_t, checker::Checker& c) { cb(c); });
    return;
  }
  for (const std::unique_ptr<checker::Checker>& c : storeTaskCheckers_) {
    cb(*c);
  }
}

// Go creates every checker of the pool and sums their counts.
int64_t Program::symbolCount() {
  std::atomic<int64_t> count = 0;
  // tsgo binds files only in bindSourceFiles, which the driver skips when there are syntactic or option errors; then
  // every file's count is 0. The loader here binds every file early, so count files only once the program has bound.
  if (bound_.load(std::memory_order_acquire)) {
    for (ast::SourceFile* file : processed_.files) {
      count += file->symbolCount;
    }
  }
  forEachChecker([&](checker::Checker& c) { count += c.symbolCount(); });
  return count.load();
}

int64_t Program::typeCount() {
  std::atomic<int64_t> count = 0;
  forEachChecker([&](checker::Checker& c) { count += c.typeCount(); });
  return count.load();
}

int64_t Program::instantiationCount() {
  std::atomic<int64_t> count = 0;
  forEachChecker([&](checker::Checker& c) { count += c.totalInstantiationCount(); });
  return count.load();
}

// Go returns a pointer into the program's table; callers read it many times per file during checking, so copying its
// strings per call is a measurable cost.
const ast::SourceFileMetaData& Program::getSourceFileMetaData(const tspath::PathKey& path) const {
  static const ast::SourceFileMetaData empty;
  auto it = processed_.sourceFileMetaDatas.find(path);
  return it == processed_.sourceFileMetaDatas.end() ? empty : it->second;
}

core::ModuleKind Program::getImpliedNodeFormatForEmit(const tspath::RootedFilePath& fileName,
                                                      const tspath::PathKey& path) const {
  return ast::getImpliedNodeFormatForEmitWorker(
      fileName,
      core::getEmitModuleKind(*processed_.projectReferenceFileMapper->getCompilerOptionsForFile(fileName, path)),
      getSourceFileMetaData(path));
}

core::ModuleKind Program::getModeForUsageLocation(ast::SourceFile* sourceFile, ast::Node* location) const {
  const tspath::PathKey& path = sourceFile->parseOptions.pathKey;
  return compiler::getModeForUsageLocation(
      sourceFile->fileName(), getSourceFileMetaData(path), location,
      processed_.projectReferenceFileMapper->getCompilerOptionsForFile(sourceFile->fileName(), path).get());
}

core::ModuleKind Program::getDefaultResolutionModeForFile(ast::SourceFile* sourceFile) const {
  const tspath::PathKey& path = sourceFile->parseOptions.pathKey;
  return compiler::getDefaultResolutionModeForFile(
      sourceFile->fileName(), getSourceFileMetaData(path),
      *processed_.projectReferenceFileMapper->getCompilerOptionsForFile(sourceFile->fileName(), path));
}

core::ModuleKind Program::getEmitSyntaxForUsageLocation(ast::SourceFile* sourceFile, ast::Node* location) const {
  const tspath::PathKey& path = sourceFile->parseOptions.pathKey;
  return compiler::getEmitSyntaxForUsageLocationWorker(
      sourceFile->fileName(), getSourceFileMetaData(path), location,
      *processed_.projectReferenceFileMapper->getCompilerOptionsForFile(sourceFile->fileName(), path));
}

const symlinks::KnownSymlinks& Program::getSymlinkCache() {
  std::call_once(knownSymlinksOnce_, [this] {
    auto& links = knownSymlinks_.emplace(caseSensitivity_);
    auto addResolutions = [&](const auto& cache) {
      for (const auto& [file, resolutions] : cache)
        for (const auto& [key, resolution] : resolutions)
          if (resolution) links.processResolution(resolution->originalPath, resolution->resolvedFileName);
    };
    addResolutions(processed_.resolvedModules);
    addResolutions(processed_.typeResolutionsInFile);
    auto resolver = newResolver();
    std::unordered_set<tspath::PathKey> seen;
    for (const auto& [path, meta] : processed_.sourceFileMetaDatas) {
      const auto& directory = meta.packageJsonDirectory;
      auto* file = getSourceFileByPath(path);
      if (directory.empty() || !file || !sourceFileMayBeEmitted(*file, *this, false, false) ||
          !seen.insert(caseSensitivity_.pathKey(directory.asPath())).second)
        continue;
      auto manifest = directory.resolveFile("package.json");
      auto info = getPackageJsonInfo(manifest);
      if (!info) continue;
      const auto& fields = info->contents->fields;
      std::unordered_set<std::string> names;
      for (const auto* field : {&fields.dependencies, &fields.peerDependencies, &fields.optionalDependencies}) {
        if (auto* deps = field->getValue())
          for (const auto& dep : *deps) names.insert(dep.first);
      }
      auto known = [&](const std::string& dep) {
        return links.hasDirectory(
            caseSensitivity_.pathKey(directory.resolveDirectory(tspath::combinePaths("node_modules", dep)).asPath()));
      };
      for (const auto& dep : names) {
        if (known(dep) || (!dep.starts_with("@types") && known("@types/" + module::mangleScopedPackageName(dep))))
          continue;
        auto resolution = resolver->resolvePackageDirectory(dep, manifest, core::resolutionModeCommonJS);
        if (resolution && resolution->isResolved() && !resolution->originalPath.empty()) {
          links.processResolution(
              tspath::rootedDirectoryPathFromPath(resolution->originalPath.asPath()).resolveFile("package.json"),
              tspath::rootedDirectoryPathFromPath(resolution->resolvedFileName.asPath()).resolveFile("package.json"));
        }
      }
    }
  });
  return *knownSymlinks_;
}

tspath::RootedDirectoryPath Program::commonSourceDirectory() {
  std::call_once(commonSourceDirectoryOnce_, [this] {
    auto files = [this] {
      std::vector<tspath::RootedFilePath> result;
      for (ast::SourceFile* file : processed_.files) {
        if (sourceFileMayBeEmitted(*file, *this, false /*forceDtsEmit*/, false /*forceJsEmit*/) &&
            !file->isDeclarationFile) {
          result.push_back(file->fileName());
        }
      }
      return result;
    };
    commonSourceDirectory_ = outputpaths::getCommonSourceDirectory(
        options(), files, baseDirectory(), caseSensitivity_,
        [this](std::span<const tspath::RootedFilePath> sourceFiles, const tspath::RootedDirectoryPath& rootDirectory) {
          return checkSourceFilesBelongToPath(sourceFiles, rootDirectory);
        });
  });
  return commonSourceDirectory_;
}

bool Program::checkSourceFilesBelongToPath(std::span<const tspath::RootedFilePath> sourceFiles,
                                           const tspath::RootedDirectoryPath& rootDirectory) {
  bool allFilesBelongToPath = true;
  for (const tspath::RootedFilePath& file : sourceFiles) {
    if (!caseSensitivity_.containsFilePath(rootDirectory, file)) {
      auto explanation = std::make_shared<IncludeExplainingDiagnostic>();
      explanation->file = caseSensitivity_.pathKey(file.asPath());
      explanation->message =
          &diagnostics::File_0_is_not_under_rootDir_1_rootDir_is_expected_to_contain_all_source_files;
      explanation->args = {file.asString(), rootDirectory.asString()};
      auto d = std::make_shared<ProcessingDiagnostic>();
      d->kind = ProcessingDiagnosticKind::ExplainingFileInclude;
      d->explanation = std::move(explanation);
      addProcessingDiagnostic(std::move(d));
      allFilesBelongToPath = false;
    }
  }
  return allFilesBelongToPath;
}

ast::SourceFile* Program::getSourceFileByPath(const tspath::PathKey& path) const {
  auto it = processed_.filesByPath.find(path);
  return it == processed_.filesByPath.end() ? nullptr : it->second;
}

bool Program::isSourceFileFromExternalLibrary(const ast::SourceFile* file) const {
  return processed_.sourceFilesFoundSearchingNodeModules.contains(file->parseOptions.pathKey);
}

void Program::explainFiles(const std::function<void(std::string_view)>& write,
                           const tspath::RootedDirectoryPath& currentDirectory) {
  auto toRelativeFileName = [&](const tspath::RootedFilePath& fileName) {
    if (tspath::RelativePath relativePath;
        caseSensitivity_.relativePathFromDirectory(currentDirectory, fileName, relativePath)) {
      return relativePath.asString();
    }
    return fileName.asString();
  };
  size_t filesExplained = 0;
  auto explainFile = [&](const tspath::RootedFilePath& fileName, const tspath::PathKey& path) {
    write(toRelativeFileName(fileName) + "\n");
    if (auto reasons = processed_.fileIncludeData.fileIncludeReasons.find(path);
        reasons != processed_.fileIncludeData.fileIncludeReasons.end()) {
      for (const FileIncludeReasonPtr& reason : reasons->second) {
        // Go fmt.Fprintln(w, "  ", text) puts a space between its operands.
        write("   " + toDiagnostic(reason, *this, true, currentDirectory)->toString() + "\n");
      }
    }
    for (const ast::DiagnosticPtr& diag :
         includeProcessor_.explainRedirectAndImpliedFormat(*this, path, toRelativeFileName)) {
      write("   " + diag->toString() + "\n");
    }
    filesExplained++;
  };

  std::vector<const RedirectsFile*> redirectFiles;
  for (const auto& [path, file] : processed_.redirectFilesByPath) {
    redirectFiles.push_back(file.get());
  }
  std::sort(redirectFiles.begin(), redirectFiles.end(),
            [](const RedirectsFile* a, const RedirectsFile* b) { return a->index < b->index; });

  std::span<ast::SourceFile* const> files = getSourceFiles();
  size_t sourceFileIndex = 0;
  auto explainSourceFiles = [&](size_t endIndex) {
    while (filesExplained < endIndex) {
      ast::SourceFile* file = files[sourceFileIndex];
      explainFile(file->fileName(), file->parseOptions.pathKey);
      sourceFileIndex++;
    }
  };

  for (const RedirectsFile* redirectFile : redirectFiles) {
    // Explain all sourceFiles till we reach this redirectFile index
    explainSourceFiles(redirectFile->index);
    explainFile(redirectFile->fileName, redirectFile->path);
  }

  // Explain any remaining sourceFiles
  explainSourceFiles(files.size() + redirectFiles.size());
}

namespace {

const std::unordered_set<int32_t>& plainJSErrors() {
  static const std::unordered_set<int32_t> codes = {
      // binder errors
      diagnostics::Cannot_redeclare_block_scoped_variable_0.code,
      diagnostics::A_module_cannot_have_multiple_default_exports.code,
      diagnostics::Another_export_default_is_here.code,
      diagnostics::The_first_export_default_is_here.code,
      diagnostics::Identifier_expected_0_is_a_reserved_word_at_the_top_level_of_a_module.code,
      diagnostics::Identifier_expected_0_is_a_reserved_word_in_strict_mode_Modules_are_automatically_in_strict_mode
          .code,
      diagnostics::Identifier_expected_0_is_a_reserved_word_that_cannot_be_used_here.code,
      diagnostics::X_constructor_is_a_reserved_word.code,
      diagnostics::X_delete_cannot_be_called_on_an_identifier_in_strict_mode.code,
      diagnostics::
          Code_contained_in_a_class_is_evaluated_in_JavaScript_s_strict_mode_which_does_not_allow_this_use_of_0_For_more_information_see_https_Colon_Slash_Slashdeveloper_mozilla_org_Slashen_US_Slashdocs_SlashWeb_SlashJavaScript_SlashReference_SlashStrict_mode
              .code,
      diagnostics::Invalid_use_of_0_Modules_are_automatically_in_strict_mode.code,
      diagnostics::Invalid_use_of_0_in_strict_mode.code,
      diagnostics::A_label_is_not_allowed_here.code,
      diagnostics::X_with_statements_are_not_allowed_in_strict_mode.code,
      // grammar errors
      diagnostics::A_break_statement_can_only_be_used_within_an_enclosing_iteration_or_switch_statement.code,
      diagnostics::A_break_statement_can_only_jump_to_a_label_of_an_enclosing_statement.code,
      diagnostics::A_class_declaration_without_the_default_modifier_must_have_a_name.code,
      diagnostics::A_class_member_cannot_have_the_0_keyword.code,
      diagnostics::A_comma_expression_is_not_allowed_in_a_computed_property_name.code,
      diagnostics::A_continue_statement_can_only_be_used_within_an_enclosing_iteration_statement.code,
      diagnostics::A_continue_statement_can_only_jump_to_a_label_of_an_enclosing_iteration_statement.code,
      diagnostics::A_default_clause_cannot_appear_more_than_once_in_a_switch_statement.code,
      diagnostics::A_default_export_must_be_at_the_top_level_of_a_file_or_module_declaration.code,
      diagnostics::A_deferred_import_must_specify_a_namespace_binding.code,
      diagnostics::A_definite_assignment_assertion_is_not_permitted_in_this_context.code,
      diagnostics::A_destructuring_declaration_must_have_an_initializer.code,
      diagnostics::A_get_accessor_cannot_have_parameters.code,
      diagnostics::A_rest_element_cannot_contain_a_binding_pattern.code,
      diagnostics::A_rest_element_cannot_have_a_property_name.code,
      diagnostics::A_rest_element_cannot_have_an_initializer.code,
      diagnostics::A_rest_element_must_be_last_in_a_destructuring_pattern.code,
      diagnostics::A_rest_parameter_cannot_have_an_initializer.code,
      diagnostics::A_rest_parameter_must_be_last_in_a_parameter_list.code,
      diagnostics::A_rest_parameter_or_binding_pattern_may_not_have_a_trailing_comma.code,
      diagnostics::A_return_statement_cannot_be_used_inside_a_class_static_block.code,
      diagnostics::A_set_accessor_cannot_have_rest_parameter.code,
      diagnostics::A_set_accessor_must_have_exactly_one_parameter.code,
      diagnostics::A_source_phase_import_must_specify_a_local_binding.code,
      diagnostics::An_export_declaration_can_only_be_used_at_the_top_level_of_a_module.code,
      diagnostics::An_export_declaration_cannot_have_modifiers.code,
      diagnostics::An_import_declaration_can_only_be_used_at_the_top_level_of_a_module.code,
      diagnostics::An_import_declaration_cannot_have_modifiers.code,
      diagnostics::An_object_member_cannot_be_declared_optional.code,
      diagnostics::Argument_of_dynamic_import_cannot_be_spread_element.code,
      diagnostics::Cannot_assign_to_private_method_0_Private_methods_are_not_writable.code,
      diagnostics::Cannot_redeclare_identifier_0_in_catch_clause.code,
      diagnostics::Catch_clause_variable_cannot_have_an_initializer.code,
      diagnostics::
          Class_decorators_can_t_be_used_with_static_private_identifier_Consider_removing_the_experimental_decorator
              .code,
      diagnostics::Classes_can_only_extend_a_single_class.code,
      diagnostics::Classes_may_not_have_a_field_named_constructor.code,
      diagnostics::
          Did_you_mean_to_use_a_Colon_An_can_only_follow_a_property_name_when_the_containing_object_literal_is_part_of_a_destructuring_pattern
              .code,
      diagnostics::Duplicate_label_0.code,
      diagnostics::Dynamic_imports_can_only_accept_a_module_specifier_and_an_optional_set_of_attributes_as_arguments
          .code,
      diagnostics::X_for_await_loops_cannot_be_used_inside_a_class_static_block.code,
      diagnostics::JSX_attributes_must_only_be_assigned_a_non_empty_expression.code,
      diagnostics::JSX_elements_cannot_have_multiple_attributes_with_the_same_name.code,
      diagnostics::JSX_expressions_may_not_use_the_comma_operator_Did_you_mean_to_write_an_array.code,
      diagnostics::JSX_property_access_expressions_cannot_include_JSX_namespace_names.code,
      diagnostics::Jump_target_cannot_cross_function_boundary.code,
      diagnostics::Line_terminator_not_permitted_before_arrow.code,
      diagnostics::Modifiers_cannot_appear_here.code,
      diagnostics::Named_and_namespace_imports_are_not_allowed_in_a_source_phase_import.code,
      diagnostics::Only_a_single_variable_declaration_is_allowed_in_a_for_in_statement.code,
      diagnostics::Only_a_single_variable_declaration_is_allowed_in_a_for_of_statement.code,
      diagnostics::Optional_chaining_cannot_be_used_with_import_source.code,
      diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies.code,
      diagnostics::
          Private_identifiers_are_only_allowed_in_class_bodies_and_may_only_be_used_as_part_of_a_class_member_declaration_property_access_or_on_the_left_hand_side_of_an_in_expression
              .code,
      diagnostics::Property_0_is_not_accessible_outside_class_1_because_it_has_a_private_identifier.code,
      diagnostics::Source_phase_imports_are_not_allowed_on_statements_that_compile_to_CommonJS_require_calls.code,
      diagnostics::Source_phase_imports_are_only_supported_when_the_module_option_is_set_to_esnext_nodenext_or_preserve
          .code,
      diagnostics::Tagged_template_expressions_are_not_permitted_in_an_optional_chain.code,
      diagnostics::The_left_hand_side_of_a_for_of_statement_may_not_be_async.code,
      diagnostics::The_variable_declaration_of_a_for_in_statement_cannot_have_an_initializer.code,
      diagnostics::The_variable_declaration_of_a_for_of_statement_cannot_have_an_initializer.code,
      diagnostics::Trailing_comma_not_allowed.code,
      diagnostics::Variable_declaration_list_cannot_be_empty.code,
      diagnostics::X_0_and_1_operations_cannot_be_mixed_without_parentheses.code,
      diagnostics::X_0_expected.code,
      diagnostics::X_0_is_not_a_valid_meta_property_for_keyword_import_Did_you_mean_meta_defer_or_source.code,
      diagnostics::X_0_is_not_a_valid_meta_property_for_keyword_1_Did_you_mean_2.code,
      diagnostics::X_0_list_cannot_be_empty.code,
      diagnostics::X_0_modifier_already_seen.code,
      diagnostics::X_0_modifier_cannot_appear_on_a_constructor_declaration.code,
      diagnostics::X_0_modifier_cannot_appear_on_a_module_or_namespace_element.code,
      diagnostics::X_0_modifier_cannot_appear_on_a_parameter.code,
      diagnostics::X_0_modifier_cannot_appear_on_class_elements_of_this_kind.code,
      diagnostics::X_0_modifier_cannot_be_used_here.code,
      diagnostics::X_0_modifier_must_precede_1_modifier.code,
      diagnostics::X_0_declarations_can_only_be_declared_inside_a_block.code,
      diagnostics::X_0_declarations_must_be_initialized.code,
      diagnostics::X_extends_clause_already_seen.code,
      diagnostics::X_let_is_not_allowed_to_be_used_as_a_name_in_let_or_const_declarations.code,
      diagnostics::Class_constructor_may_not_be_a_generator.code,
      diagnostics::Class_constructor_may_not_be_an_accessor.code,
      diagnostics::X_await_expressions_are_only_allowed_within_async_functions_and_at_the_top_levels_of_modules.code,
      diagnostics::X_await_using_statements_are_only_allowed_within_async_functions_and_at_the_top_levels_of_modules
          .code,
      diagnostics::Private_field_0_must_be_declared_in_an_enclosing_class.code,
      // Type errors
      diagnostics::This_condition_will_always_return_0_since_JavaScript_compares_objects_by_reference_not_value.code,
  };
  return codes;
}

}  // namespace

std::optional<EmitResult> handleNoEmitOptions(Program& program, const std::vector<ast::SourceFile*>* files) {
  const core::CompilerOptions& options = program.options();
  if (!core::isTrue(options.noEmit)) {
    if (!core::isTrue(options.noEmitOnError)) {
      return std::nullopt;  // neither noEmit nor noEmitOnError: emit normally
    }
    std::vector<ast::DiagnosticPtr> diagnostics = getDiagnosticsOfAnyProgram(program, files, true);
    if (diagnostics.empty()) {
      return std::nullopt;  // noEmitOnError, but no errors
    }
    return EmitResult{.emitSkipped = true, .diagnostics = std::move(diagnostics)};
  }
  return EmitResult{.emitSkipped = true, .diagnostics = {}};
}

std::vector<ast::DiagnosticPtr> getDiagnosticsOfAnyProgram(Program& program, const std::vector<ast::SourceFile*>* files,
                                                           bool skipNoEmitCheckForDtsDiagnostics) {
  std::vector<ast::DiagnosticPtr> allDiagnostics = program.getConfigFileParsingDiagnostics();
  size_t configFileParsingDiagnosticsLength = allDiagnostics.size();
  auto appendForAllFiles = [&](std::vector<ast::DiagnosticPtr>& diagnostics, auto getDiagnostics) {
    if (files == nullptr) {
      std::ranges::move(getDiagnostics(nullptr), std::back_inserter(diagnostics));
      return;
    }
    for (ast::SourceFile* file : *files) {
      std::ranges::move(getDiagnostics(file), std::back_inserter(diagnostics));
    }
  };
  appendForAllFiles(allDiagnostics, [&](ast::SourceFile* f) { return program.getSyntacticDiagnostics(f); });
  // Without syntactic errors, also the program (option), global and semantic errors.
  if (allDiagnostics.size() == configFileParsingDiagnosticsLength) {
    std::ranges::move(program.getProgramDiagnostics(), std::back_inserter(allDiagnostics));
    program.bindSourceFiles();
    if (!core::isTrue(program.options().listFilesOnly)) {
      std::ranges::move(program.getGlobalDiagnostics(), std::back_inserter(allDiagnostics));
      if (allDiagnostics.size() == configFileParsingDiagnosticsLength) {
        appendForAllFiles(allDiagnostics, [&](ast::SourceFile* f) { return program.getSemanticDiagnostics(f); });
        std::ranges::move(program.getGlobalDiagnostics(), std::back_inserter(allDiagnostics));
      }
      if ((skipNoEmitCheckForDtsDiagnostics || core::isTrue(program.options().noEmit)) &&
          core::getEmitDeclarations(program.options()) && allDiagnostics.size() == configFileParsingDiagnosticsLength) {
        appendForAllFiles(allDiagnostics, [&](ast::SourceFile* f) { return program.getDeclarationDiagnostics(f); });
      }
    }
  }
  return allDiagnostics;
}

}  // namespace tspp::compiler
