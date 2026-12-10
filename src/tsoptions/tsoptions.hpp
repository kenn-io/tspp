#pragma once

// Port of tsc/internal/tsoptions: command line and tsconfig.json parsing (the parts ported so far). The generated Go
// files come from tools/gen/options.ts as declarations.gen.cpp and options.gen.cpp.
//
// Go shares *CompilerOptions, *ParsedCommandLine, *TsConfigSourceFile and the raw *OrderedMap values between
// owners, and code relies on that sharing (a config's raw map is updated in place after extends are applied), so
// they are held by shared_ptr here.

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ast/ast.hpp"
#include "ast/diagnostic.hpp"
#include "contentmapper/contentmapper.hpp"
#include "core/options.gen.hpp"
#include "core/projectreference.hpp"
#include "core/slice.hpp"
#include "diagnostics/diagnostics.hpp"
#include "module/module.hpp"
#include "outputpaths/outputpaths.hpp"
#include "tsoptions/any.hpp"
#include "tspath/path.hpp"
#include "vfs/vfs.hpp"

namespace tspp::tsoptions {

using ast::DiagnosticPtr;
using Diagnostics = std::vector<DiagnosticPtr>;

// commandlineoption.go

enum class CommandLineOptionKind : uint8_t { String, Number, Boolean, Object, List, ListOrElement, Enum };

// Go string(kind): "string", "number", "boolean", "object", "list", "listOrElement" or "enum".
std::string_view kindName(CommandLineOptionKind kind);

enum class CommandLineOptionPathKind : uint8_t {
  None,
  File,
  Directory,
  FileOrDirectory,
  SourceMapLocation,
  FileSpec,
  PathPattern,
  ResolvedPathPattern,
  ConfigLocator,
};

bool isRooted(CommandLineOptionPathKind k);
bool isFileSystemPath(CommandLineOptionPathKind k);

enum class ExtraValidation : uint8_t { None, Locale };

class CommandLineOptionNameMap;

struct CommandLineOption {
  std::string_view name;
  std::string_view shortName;
  CommandLineOptionKind kind = CommandLineOptionKind::String;

  // used in parsing
  CommandLineOptionPathKind pathKind = CommandLineOptionPathKind::None;
  bool isFilePath = false;
  bool isTSConfigOnly = false;
  bool isCommandLineOnly = false;

  // used in output
  const diagnostics::Message* description = nullptr;
  bool showInSimplifiedHelpView = false;

  // used in output in serializing and generate tsconfig
  const diagnostics::Message* category = nullptr;

  // What kind of extra validation `validateJsonOptionValue` should do
  ExtraValidation extraValidation = ExtraValidation::None;

  // checks that option with number type has value >= minValue
  int minValue = 0;

  // used for CommandLineOptionTypeList
  bool listPreserveFalsyValues = false;
  // used for compilerOptionsDeclaration; Go's ElementOptions map, built on first use
  const CommandLineOptionNameMap* (*elementOptionsFn)() = nullptr;

  const CommandLineOptionNameMap* elementOptions() const {
    return elementOptionsFn == nullptr ? nullptr : elementOptionsFn();
  }
  const std::unordered_set<std::string_view>* deprecatedKeys() const;
  const AnyMap* enumMap() const;
  const CommandLineOption* elements() const;
  bool disallowNullOrUndefined() const { return name == "extends"; }
};

// tsconfigparsing.go: Go's CommandLineOptionNameMap, keyed by each option's name and its lowercase form.
class CommandLineOptionNameMap {
 public:
  void set(std::string key, const CommandLineOption* option) { map_.insert_or_assign(std::move(key), option); }
  const CommandLineOption* get(std::string_view name) const;
  const CommandLineOption* getSpellingSuggestion(std::string_view name) const;

 private:
  std::unordered_map<std::string, const CommandLineOption*> map_;
};

CommandLineOptionNameMap commandLineOptionsToMap(const std::vector<const CommandLineOption*>& compilerOptions);
const CommandLineOptionNameMap& commandLineCompilerOptionsMap();

// declarations.gen.cpp
const std::vector<const CommandLineOption*>& optionsDeclarations();
const std::vector<const CommandLineOption*>& buildOpts();
const std::vector<const CommandLineOption*>& optionsForCompilerDeclarations();  // Go optionsForCompiler
const CommandLineOption* commandLineOptionElements(std::string_view name);
extern const CommandLineOption tscBuildOption;
extern const CommandLineOption compilerOptionsDeclaration;
extern const CommandLineOption typeAcquisitionDeclaration;
extern const CommandLineOption extendsOptionDeclaration;
extern const CommandLineOption compileOnSaveCommandLineOption;
extern const CommandLineOption tsconfigRootOptionsMap;
const AnyMapPtr& libMap();
const std::vector<std::string>& libs();  // enummaps.go Libs: the lib names in load order
const AnyMap* commandLineOptionEnumMap(std::string_view name);
const std::unordered_set<std::string_view>* commandLineOptionDeprecated(std::string_view name);
const std::vector<std::pair<core::ScriptTarget, std::string_view>>& targetToLibMap();

// enummaps.go
std::optional<std::string> getLibFileName(std::string_view libName);
std::string getDefaultLibFileName(const core::CompilerOptions& options);

// parsinghelpers.go

using UnresolvedCompilerOptionPaths = std::unordered_map<std::string, Any>;

// Go *parsedCompilerOptions: compiler options plus the path options holding ${configDir}, resolved once the
// config's directory is known.
struct ParsedCompilerOptions {
  std::shared_ptr<core::CompilerOptions> compilerOptions;
  std::shared_ptr<UnresolvedCompilerOptionPaths> unresolvedPaths;

  void parseOption(std::string_view key, const Any& value);
};
using ParsedCompilerOptionsPtr = std::shared_ptr<ParsedCompilerOptions>;

core::Tristate parseTristate(const Any& value);
core::Slice<std::string> parseStringArray(const Any& value);
StringListMapPtr parseStringMap(const Any& value);
std::string parseString(const Any& value);
tspath::RootedFilePath parseFileName(const Any& value);
tspath::RootedDirectoryPath parseDirectoryName(const Any& value);
tspath::RootedPath parseFileOrDirectoryName(const Any& value);
core::Slice<tspath::RootedDirectoryPath> parseDirectoryNames(const Any& value);
std::optional<int64_t> parseNumber(const Any& value);

struct ProjectReferenceParseResult {
  core::ProjectReference reference;
  std::string path;
  bool hasPath = false;
  bool pathValid = false;
  bool hasCircular = false;
  bool circularValid = false;
};
std::optional<ProjectReferenceParseResult> parseProjectReference(const Any& json);

std::pair<std::shared_ptr<contentmapper::Mapper>, Diagnostics> parseContentMapper(const Any& value);
AnyMapPtr parseJsonToStringKey(const Any& json);
bool compilerOptionContainsConfigDirTemplate(std::string_view key, const Any& value);
void parseCompilerOptions(std::string_view key, const Any& value, core::CompilerOptions* allOptions);

// Go floatOrInt32ToFlag.
template <class T>
T floatOrInt32ToFlag(const Any& value) {
  if (std::optional<T> v = value.asEnum<T>()) {
    return *v;
  }
  return static_cast<T>(static_cast<int32_t>(*value.asFloat64()));
}

core::CompilerOptions& mergeCompilerOptions(core::CompilerOptions& targetOptions,
                                            const core::CompilerOptions* sourceOptions, const Any& rawSource);
ParsedCompilerOptionsPtr mergeParsedCompilerOptions(ParsedCompilerOptionsPtr targetOptions,
                                                    const ParsedCompilerOptions* sourceOptions, const Any& rawSource);
AnyMapPtr convertToOptionsWithAbsolutePaths(AnyMapPtr optionsBase, const CommandLineOptionNameMap& optionMap,
                                            const tspath::RootedDirectoryPath& cwd);
bool convertOptionToAbsolutePath(std::string_view o, const Any& v, const CommandLineOptionNameMap& optionMap,
                                 const tspath::RootedDirectoryPath& cwd, Any& result);
// Resolves the ${configDir} paths parseOption set aside (the tail of the generated
// handleOptionConfigDirTemplateSubstitution).
void substituteUnresolvedPaths(ParsedCompilerOptions& compilerOptions, const tspath::RootedDirectoryPath& basePath);

// options.gen.cpp
bool parseCompilerOptions_(std::string_view key, const Any& value, core::CompilerOptions& allOptions);
ParsedCompilerOptionsPtr getDefaultCompilerOptions(const tspath::RootedFilePath& configFileName);
std::shared_ptr<core::TypeAcquisition> getDefaultTypeAcquisition(const tspath::RootedFilePath& configFileName);
void parseTypeAcquisition(std::string_view key, const Any& value, core::TypeAcquisition* allOptions);
void mergeCompilerOptionFields(core::CompilerOptions& targetOptions, const core::CompilerOptions& sourceOptions,
                               const std::unordered_set<std::string>& explicitNullFields);
void handleOptionConfigDirTemplateSubstitution(ParsedCompilerOptions* compilerOptions,
                                               const tspath::RootedDirectoryPath& basePath);
AnyMapPtr serializeCompilerOptions(const core::CompilerOptions& options, const tspath::RootedFilePath& configFilePath,
                                   tspath::CaseSensitivity caseSensitivity);
std::string serializeCompilerOptionEnum(const Any& value);

// showconfig.go
std::string serializeCompilerOptionPath(const tspath::RootedPath& value, const tspath::RootedFilePath& configFilePath,
                                        tspath::CaseSensitivity caseSensitivity);
core::Slice<std::string> serializeCompilerOptionEnumList(const core::Slice<std::string>& values, const AnyMap& enumMap);

// namemap.go

class NameMap {
 public:
  explicit NameMap(const std::vector<const CommandLineOption*>& optDecls);
  const CommandLineOption* get(std::string_view name) const;
  const CommandLineOption* getFromShort(std::string_view shortName) const;
  const CommandLineOption* getOptionDeclarationFromName(std::string_view optionName, bool allowShort) const;

 private:
  std::unordered_map<std::string, const CommandLineOption*> optionsNames_;
  std::unordered_map<std::string, std::string> shortOptionNames_;
};

const NameMap& compilerNameMap();
const NameMap& buildNameMap();

// diagnostics.go

struct AlternateModeDiagnostics {
  const diagnostics::Message* diagnostic;
  const NameMap* optionsNameMap;
};

struct DidYouMeanOptionsDiagnostics {
  const AlternateModeDiagnostics* alternateMode;
  const std::vector<const CommandLineOption*>* optionDeclarations;
  const diagnostics::Message* unknownOptionDiagnostic;
  const diagnostics::Message* unknownDidYouMeanDiagnostic;
};

struct ParseCommandLineWorkerDiagnostics {
  DidYouMeanOptionsDiagnostics didYouMean;
  const diagnostics::Message* optionTypeMismatchDiagnostic;
};

const ParseCommandLineWorkerDiagnostics& compilerOptionsDidYouMeanDiagnostics();

// errors.go

DiagnosticPtr createDiagnosticForInvalidEnumType(const CommandLineOption* opt, ast::SourceFile* sourceFile,
                                                 ast::Node* node);
std::string getCompilerOptionValueTypeString(const CommandLineOption* option);
DiagnosticPtr createUnknownOptionError(std::string_view unknownOption,
                                       const diagnostics::Message* unknownOptionDiagnostic,
                                       std::string_view unknownOptionErrorText, ast::Node* node,
                                       ast::SourceFile* sourceFile, const AlternateModeDiagnostics* alternateMode,
                                       const diagnostics::Message* unknownDidYouMeanDiagnostic,
                                       const CommandLineOptionNameMap* optionsNameMap);
DiagnosticPtr createDiagnosticForNodeInSourceFile(ast::SourceFile* sourceFile, ast::Node* node,
                                                  const diagnostics::Message& message,
                                                  std::vector<std::string> args = {});
DiagnosticPtr createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(ast::SourceFile* sourceFile, ast::Node* node,
                                                                      const diagnostics::Message& message,
                                                                      std::vector<std::string> args = {});
const diagnostics::Message* extraKeyDiagnostics(std::string_view s);
const diagnostics::Message* extraKeyDidYouMeanDiagnostics(std::string_view s);

// tsconfigparsing.go

class ParsedCommandLine;

inline ast::Node* getTsConfigObjectLiteralExpression(ast::SourceFile* tsConfigSourceFile) {
  if (tsConfigSourceFile != nullptr && tsConfigSourceFile->statements != nullptr &&
      !tsConfigSourceFile->statements->nodes.empty()) {
    ast::Node* expression = tsConfigSourceFile->statements->nodes[0]->expression();
    if (expression != nullptr && expression->kind == ast::Kind::ObjectLiteralExpression) {
      return expression;
    }
  }
  return nullptr;
}

// Go ForEachPropertyAssignment: callback's result for the first property assignment of objectLiteral named key (or
// key2, when given), else a null result.
template <class F>
auto forEachPropertyAssignment(ast::Node* objectLiteral, std::string_view key, F&& callback,
                               std::optional<std::string_view> key2 = std::nullopt) -> decltype(callback(nullptr)) {
  if (objectLiteral != nullptr) {
    for (ast::Node* property : objectLiteral->asObjectLiteralExpression()->properties->nodes) {
      if (property->kind != ast::Kind::PropertyAssignment) {
        continue;
      }
      if (std::string propName; ast::tryGetTextOfPropertyName(property->name(), propName) &&
                                (propName == key || (key2.has_value() && *key2 == propName))) {
        return callback(property);
      }
    }
  }
  return {};
}

template <class F>
auto forEachTsConfigPropArray(ast::SourceFile* tsConfigSourceFile, std::string_view propKey, F&& callback)
    -> decltype(callback(nullptr)) {
  if (tsConfigSourceFile != nullptr) {
    return forEachPropertyAssignment(getTsConfigObjectLiteralExpression(tsConfigSourceFile), propKey,
                                     std::forward<F>(callback));
  }
  return {};
}

ast::Node* getTsConfigPropArrayElementValue(ast::SourceFile* tsConfigSourceFile, std::string_view propKey,
                                            std::string_view elementValue);
DiagnosticPtr createDiagnosticAtReferenceSyntax(const ParsedCommandLine& config, size_t index,
                                                const diagnostics::Message& message, std::vector<std::string> args);
std::function<ast::Node*(ast::Node*)> getCallbackForFindingPropertyAssignmentByValue(std::string value);
ast::Node* getOptionsSyntaxByArrayElementValue(ast::Node* objectLiteral, std::string_view propKey,
                                               std::string_view elementValue);

const tspath::ExtensionGroups& getSupportedExtensions(const core::CompilerOptions& compilerOptions);
const tspath::ExtensionGroups& getSupportedExtensionsWithJsonIfResolveJsonModule(
    const core::CompilerOptions* compilerOptions, const tspath::ExtensionGroups& supportedExtensions);

struct ConfigFileSpecs {
  Any filesSpecs;
  // Present to report errors (user specified specs), validatedIncludeSpecs are used for file name matching
  Any includeSpecs;
  // Present to report errors (user specified specs), validatedExcludeSpecs are used for file name matching
  Any excludeSpecs;
  std::vector<tspath::FileSpec> validatedFilesSpec;
  std::vector<tspath::RootedFilePath> validatedFileNames;
  std::unordered_map<tspath::PathKey, tspath::FileSpec> fileSpecByPath;
  std::vector<tspath::PathPattern> validatedIncludeSpecs;
  std::vector<tspath::PathPattern> validatedExcludeSpecs;
  std::vector<tspath::FileSpec> validatedFilesSpecBeforeSubstitution;
  std::vector<tspath::PathPattern> validatedIncludeSpecsBeforeSubstitution;
  bool isDefaultIncludeSpec = false;
};

// Go *TsConfigSourceFile. The parsed JSON file's text is kept here, since ast::SourceFile does not own its text.
struct ExtendedConfigCacheEntry;
struct TsConfigSourceFile {
  std::vector<tspath::RootedFilePath> extendedSourceFiles;
  std::shared_ptr<ConfigFileSpecs> configFileSpecs;
  std::shared_ptr<const std::string> text;
  std::unique_ptr<ast::SourceFile> sourceFile;
  // Extended configs this config's diagnostics may point into: those with errors, and every one parsed outside the
  // cache (a cycle, or no cache), which nothing else keeps alive. A diagnostic points at its file without owning it,
  // and later validation (of inherited content mappers, say) can report against an extended file.
  std::vector<std::shared_ptr<ExtendedConfigCacheEntry>> retainedExtendedConfigs;
};
using TsConfigSourceFilePtr = std::shared_ptr<TsConfigSourceFile>;

struct ParsedTsconfig;

struct ExtendedConfigCacheEntry {
  TsConfigSourceFilePtr extendedResult;
  std::shared_ptr<ParsedTsconfig> extendedConfig;
  Diagnostics errors;

  std::vector<tspath::RootedFilePath> extendedFileNames() const;
};

class ExtendedConfigCache {
 public:
  virtual ~ExtendedConfigCache() = default;
  virtual std::shared_ptr<ExtendedConfigCacheEntry> getExtendedConfig(const tspath::RootedFilePath& fileName,
                                                                      const tspath::PathKey& path,
                                                                      std::span<const tspath::PathKey> resolutionStack,
                                                                      vfs::FS& fs) = 0;
};

class ParseConfigHost {
 public:
  virtual ~ParseConfigHost() = default;
  virtual vfs::FS& fs() = 0;
};

// Go NewDefaultParseConfigHost.
class DefaultParseConfigHost final : public ParseConfigHost {
 public:
  explicit DefaultParseConfigHost(vfs::FS& fs) : fs_(fs) {}
  vfs::FS& fs() override { return fs_; }

 private:
  vfs::FS& fs_;
};

class ParsedCommandLine;
using ParsedCommandLinePtr = std::shared_ptr<ParsedCommandLine>;

TsConfigSourceFilePtr newTsconfigSourceFileFromFilePath(const tspath::RootedFilePath& configFileName,
                                                        const tspath::PathKey& configPath,
                                                        std::shared_ptr<const std::string> configSourceText);
ParsedCommandLinePtr parseJsonSourceFileConfigFileContent(
    const TsConfigSourceFilePtr& sourceFile, ParseConfigHost& host, const tspath::RootedDirectoryPath& basePath,
    const core::CompilerOptions* existingOptions, const AnyMapPtr& existingOptionsRaw,
    std::vector<tspath::PathKey> resolutionStack, ExtendedConfigCache* extendedConfigCache);
std::shared_ptr<ExtendedConfigCacheEntry> parseExtendedConfig(const tspath::RootedFilePath& fileName,
                                                              const tspath::PathKey& path,
                                                              std::span<const tspath::PathKey> resolutionStack,
                                                              vfs::FS& fs, ExtendedConfigCache* extendedConfigCache);
std::pair<ParsedCommandLinePtr, Diagnostics> getParsedCommandLineOfConfigFilePath(
    const tspath::RootedFilePath& configFileName, const tspath::PathKey& path, const core::CompilerOptions* options,
    const AnyMapPtr& optionsRaw, ParseConfigHost& host, ExtendedConfigCache* extendedConfigCache);
std::pair<Any, Diagnostics> validateJsonOptionValue(const CommandLineOption* opt, Any val, ast::Node* valueExpression,
                                                    ast::SourceFile* sourceFile);
bool startsWithConfigDirTemplate(std::string_view value);
bool isNetworkPathValue(std::string_view value, const tspath::RootedDirectoryPath& basePath);
std::string getSubstitutedPathWithConfigDirTemplate(std::string_view value,
                                                    const tspath::RootedDirectoryPath& basePath);
// Go getSubstitutedStringArrayWithConfigDirTemplate: the list with ${configDir} substituted, or nil if no element
// uses it.
template <class T>
core::Slice<T> getSubstitutedStringArrayWithConfigDirTemplate(const core::Slice<T>& list,
                                                              const tspath::RootedDirectoryPath& basePath) {
  core::Slice<T> result;
  for (size_t i = 0; i < list.size(); ++i) {
    const std::string& element = list[i].asString();
    if (startsWithConfigDirTemplate(element)) {
      if (result.isNil()) {
        result = list;
      }
      result[i] = T(getSubstitutedPathWithConfigDirTemplate(element, basePath));
    }
  }
  return result;
}
inline core::Slice<std::string> getSubstitutedStringArrayWithConfigDirTemplate(
    const core::Slice<std::string>& list, const tspath::RootedDirectoryPath& basePath) {
  core::Slice<std::string> result;
  for (size_t i = 0; i < list.size(); ++i) {
    if (startsWithConfigDirTemplate(list[i])) {
      if (result.isNil()) {
        result = list;
      }
      result[i] = getSubstitutedPathWithConfigDirTemplate(list[i], basePath);
    }
  }
  return result;
}
std::pair<std::string, Diagnostics> tryReadFile(const tspath::RootedFilePath& fileName, vfs::FS* fs,
                                                Diagnostics errors);

// parsedoptions.go

struct ParsedOptions {
  std::shared_ptr<core::CompilerOptions> compilerOptions;
  std::shared_ptr<core::TypeAcquisition> typeAcquisition;
  std::vector<tspath::RootedFilePath> fileNames;
  core::Slice<std::shared_ptr<core::ProjectReference>> projectReferences;
};

// parsedcommandline.go

struct SourceOutputAndProjectReference {
  tspath::RootedFilePath source;
  tspath::PathKey sourcePath;
  tspath::RootedFilePath outputDts;
  tspath::PathKey outputDtsPath;
  // The command line these maps belong to; whoever holds the maps keeps it alive (a program's project reference
  // mapper holds every referenced command line).
  ParsedCommandLine* resolved = nullptr;
};
using SourceOutputAndProjectReferenceMap =
    std::unordered_map<tspath::PathKey, std::shared_ptr<SourceOutputAndProjectReference>>;

class ParsedCommandLine final : public module::ResolvedProjectReference, public outputpaths::OutputPathsHost {
 public:
  std::shared_ptr<ParsedOptions> parsedConfig;
  TsConfigSourceFilePtr configFile;
  Diagnostics errors;
  Any raw;
  std::optional<bool> compileOnSave;  // Go *bool

  std::shared_ptr<ConfigFileSpecs> configFileSpecs_;
  tspath::RootedDirectoryPath baseDirectory_;
  tspath::CaseSensitivity caseSensitivity_;
  int literalFileNamesLen_ = 0;
  std::vector<std::string> rootFileNamesForDiagnostics_;

  const ConfigFileSpecs* getConfigFileSpecs() const;
  tspath::RootedFilePath configName() const override;
  const std::unordered_map<tspath::PathKey, std::shared_ptr<SourceOutputAndProjectReference>>&
  sourceToProjectReference() const {
    return sourceToProjectReference_;
  }
  const SourceOutputAndProjectReferenceMap& outputDtsToProjectReference() const { return outputDtsToProjectReference_; }
  void parseInputOutputNames();
  tspath::RootedDirectoryPath commonSourceDirectory() override;
  const std::shared_ptr<core::CompilerOptions>& compilerOptions() const override {
    return parsedConfig->compilerOptions;
  }
  const std::vector<tspath::RootedFilePath>& fileNames() const { return parsedConfig->fileNames; }
  const core::Slice<std::shared_ptr<core::ProjectReference>>& projectReferences() const {
    return parsedConfig->projectReferences;
  }
  const tspath::RootedDirectoryPath& baseDirectory() const { return baseDirectory_; }
  tspath::CaseSensitivity caseSensitivity() const override { return caseSensitivity_; }
  std::string rootFileNameForDiagnostic(size_t index) const;
  tspath::RootedFilePath getBuildInfoFileName() const;
  // Go GetMatchedFileSpec: the "files" entry naming fileName, or empty.
  std::string getMatchedFileSpec(const tspath::RootedFilePath& fileName) const;
  // Go GetMatchedIncludeSpec: the "include" pattern matching fileName (or empty), and whether it is the default one.
  std::pair<std::string, bool> getMatchedIncludeSpec(const tspath::RootedFilePath& fileName) const;
  const std::vector<tspath::RootedFilePath>& resolvedProjectReferencePaths();

 private:
  std::once_flag sourceAndOutputMapsOnce_;
  SourceOutputAndProjectReferenceMap sourceToProjectReference_;
  SourceOutputAndProjectReferenceMap outputDtsToProjectReference_;
  std::once_flag commonSourceDirectoryOnce_;
  tspath::RootedDirectoryPath commonSourceDirectory_;
  std::once_flag resolvedProjectReferencePathsOnce_;
  std::vector<tspath::RootedFilePath> resolvedProjectReferencePaths_;
};

ParsedCommandLinePtr newParsedCommandLine(std::shared_ptr<core::CompilerOptions> compilerOptions,
                                          std::vector<tspath::RootedFilePath> rootFileNames,
                                          core::Slice<std::shared_ptr<core::ProjectReference>> projectReferences,
                                          tspath::RootedDirectoryPath baseDirectory,
                                          tspath::CaseSensitivity caseSensitivity);

// commandlineparser.go

std::pair<core::Slice<Any>, Diagnostics> parseListTypeOption(const CommandLineOption* opt, std::string_view value);
ParsedCommandLinePtr parseCommandLine(std::span<const std::string> commandLine, vfs::FS* fs,
                                      const tspath::RootedDirectoryPath& currentDirectory,
                                      const std::function<bool(std::string_view)>& extraFlag = {});
std::pair<Any, Diagnostics> convertJsonOptionOfEnumType(const CommandLineOption* opt, std::string_view value,
                                                        ast::Node* valueExpression, ast::SourceFile* sourceFile);

// showconfig.go

// Go TSConfig: the --showConfig output.
struct TSConfig {
  AnyMapPtr compilerOptions;
  core::Slice<Any> references;
  core::Slice<std::string> files;
  core::Slice<std::string> include;
  core::Slice<std::string> exclude;
  std::optional<bool> compileOnSave;
};

TSConfig convertToTSConfig(const ParsedCommandLine& configParseResult, tspath::RootedFilePath configFileName);
// Go json.MarshalIndentWrite(w, tsConfig, "", "    ").
std::string marshalTSConfig(const TSConfig& config);

}  // namespace tspp::tsoptions
