// Port of tsc/internal/compiler/program.go (the functions ported so far).

#include <algorithm>

#include "compiler/loader.hpp"
#include "core/assert.hpp"
#include "core/compileroptions.hpp"
#include "core/tristate.hpp"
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
  p->processed_ = processAllProgramFiles(p->opts_, p->singleThreaded(), p->resolutionData_);
  // Go creates the checker pool here; tspp's checker is not ported yet. Content mapper option diagnostics never
  // arise, since tspp runs no content mappers.
  p->verifyCompilerOptions();
  return p;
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

module::ResolvedModulePtr Program::getResolvedModule(const tspath::PathKey& file, const std::string& moduleReference,
                                                     core::ModuleKind mode) const {
  if (auto resolutions = processed_.resolvedModules.find(file); resolutions != processed_.resolvedModules.end()) {
    if (auto resolved = resolutions->second.find(module::ModeAwareCacheKey{.name = moduleReference, .mode = mode});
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
  return getResolvedModule(file->parseOptions.pathKey, std::string(moduleSpecifier->text()), mode);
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

std::vector<ast::DiagnosticPtr> Program::getProgramDiagnostics() {
  // Go also adds content mapper and content mapper option diagnostics, which tspp never has.
  std::vector<ast::DiagnosticPtr> result = programDiagnostics_;
  std::vector<ast::DiagnosticPtr> global = includeProcessor_.getDiagnostics(*this).getGlobalDiagnostics();
  result.insert(result.end(), global.begin(), global.end());
  return sortAndDeduplicateDiagnostics(std::move(result));
}

namespace {

bool hasZeroOrOneAsteriskCharacter(std::string_view str);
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

std::vector<ast::DiagnosticPtr> sortAndDeduplicateDiagnostics(std::vector<ast::DiagnosticPtr> diagnostics) {
  // Go slices.SortFunc is not stable; equal diagnostics are merged below, so their order does not matter.
  std::stable_sort(
      diagnostics.begin(), diagnostics.end(),
      [](const ast::DiagnosticPtr& a, const ast::DiagnosticPtr& b) { return ast::compareDiagnostics(*a, *b) < 0; });
  return compactAndMergeRelatedInfos(std::move(diagnostics));
}

ast::SourceFileMetaData Program::getSourceFileMetaData(const tspath::PathKey& path) const {
  auto it = processed_.sourceFileMetaDatas.find(path);
  return it == processed_.sourceFileMetaDatas.end() ? ast::SourceFileMetaData{} : it->second;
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

}  // namespace tspp::compiler
