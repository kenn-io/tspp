// Port of tsc/internal/tsoptions/tsconfigparsing.go (the functions ported so far). tsc parses a config from its source
// file, so the JSON-object entry points (ParseJsonConfigFileContent and its helpers) are not ported. Content mappers
// are not supported: a config that declares any stops with a message. A bare package name in "extends" needs module
// resolution, which arrives with the program loader; until then it stops with a message as well.

#include <algorithm>
#include <functional>
#include <set>

#include "ast/utilities.hpp"
#include "core/assert.hpp"
#include "core/compileroptions.hpp"
#include "diagnostics/messages.gen.hpp"
#include "gostd/json.hpp"
#include "gostd/strings.hpp"
#include "jsnum/string.hpp"
#include "module/module.hpp"
#include "parser/parser.hpp"
#include "scanner/scanner.hpp"
#include "tsoptions/tsoptions.hpp"
#include "vfs/vfsmatch/vfsmatch.hpp"

namespace tspp::tsoptions {

namespace {

void append(Diagnostics& to, const Diagnostics& from) { to.insert(to.end(), from.begin(), from.end()); }

std::string joinPathKeys(std::span<const tspath::PathKey> keys, std::string_view separator) {
  std::string result;
  for (size_t i = 0; i < keys.size(); ++i) {
    if (i > 0) {
      result += separator;
    }
    result += keys[i].asString();
  }
  return result;
}

}  // namespace

struct ExtendsResult {
  ParsedCompilerOptionsPtr options;
  core::Slice<Any> include;
  core::Slice<Any> exclude;
  core::Slice<Any> files;
  core::Slice<Any> contentMappers;
  TsConfigSourceFilePtr contentMapperSourceFile;
  bool compileOnSave = false;
  std::set<tspath::RootedFilePath> extendedSourceFiles;  // Go collections.Set: only membership is used
};

std::vector<tspath::RootedFilePath> ExtendedConfigCacheEntry::extendedFileNames() const {
  if (extendedResult != nullptr) {
    return extendedResult->extendedSourceFiles;
  }
  return {};
}

struct ParsedTsconfig {
  Any raw;
  // The config file that declared the content mappers this config has (its own, or an extended config's).
  TsConfigSourceFilePtr contentMapperSourceFile;
  ParsedCompilerOptionsPtr options;
  std::shared_ptr<core::TypeAcquisition> typeAcquisition;
  std::vector<tspath::RootedFilePath> extendedConfigPaths;
};

namespace {

struct JsonConversionNotifier {
  const CommandLineOption* rootOptions;
  std::function<std::pair<Any, Diagnostics>(const std::string& keyText, Any value, ast::Node* propertyAssignment,
                                            const CommandLineOption* parentOption, const CommandLineOption* option)>
      onPropertySet;
};

std::pair<Any, Diagnostics> convertConfigFileToObject(ast::SourceFile* sourceFile,
                                                      const JsonConversionNotifier* jsonConversionNotifier);
std::pair<Any, Diagnostics> convertJsonOption(const CommandLineOption* opt, Any value,
                                              const tspath::RootedDirectoryPath& basePath,
                                              ast::Node* propertyAssignment, ast::Node* valueExpression,
                                              ast::SourceFile* sourceFile);
std::pair<std::vector<tspath::RootedFilePath>, Diagnostics> getExtendsConfigPathOrArray(
    const Any& value, vfs::FS& fs, const tspath::RootedDirectoryPath& basePath,
    const tspath::RootedFilePath& configFileName, ast::Node* propertyAssignment, ast::Node* valueExpression,
    ast::SourceFile* sourceFile);
std::pair<Any, Diagnostics> convertToJson(ast::SourceFile* sourceFile, ast::Node* rootExpression, bool returnValue,
                                          const JsonConversionNotifier* jsonConversionNotifier);
DiagnosticPtr createDiagnosticForSpec(ast::SourceFile* jsonSourceFile, std::string_view specKey,
                                      const diagnostics::Message& message, const std::string& spec);

ast::Node* propertyName(ast::Node* propertyAssignment) { return propertyAssignment->name(); }
ast::Node* propertyInitializer(ast::Node* propertyAssignment) {
  return propertyAssignment->asPropertyAssignment()->initializer;
}

std::pair<ParsedTsconfig, Diagnostics> parseOwnConfigOfJsonSourceFile(ast::SourceFile* sourceFile, vfs::FS& fs,
                                                                      const tspath::RootedDirectoryPath& basePath,
                                                                      const tspath::RootedFilePath& configFileName) {
  ParsedCompilerOptionsPtr compilerOptions = getDefaultCompilerOptions(configFileName);
  std::shared_ptr<core::TypeAcquisition> typeAcquisition = getDefaultTypeAcquisition(configFileName);
  std::vector<tspath::RootedFilePath> extendedConfigPaths;
  std::vector<ast::Node*> rootCompilerOptions;
  Diagnostics errors;
  auto onPropertySet = [&](const std::string& keyText, Any value, ast::Node* propertyAssignment,
                           const CommandLineOption* parentOption,  // TsConfigOnlyOption
                           const CommandLineOption* option) -> std::pair<Any, Diagnostics> {
    // Ensure value is verified except for extends which is handled in its own way for error reporting
    Diagnostics propertySetErrors;
    if (option != nullptr && option != &extendsOptionDeclaration) {
      std::tie(value, propertySetErrors) = convertJsonOption(option, std::move(value), basePath, propertyAssignment,
                                                             propertyInitializer(propertyAssignment), sourceFile);
    }
    if (parentOption != nullptr && parentOption->name != "undefined" && !value.isNil()) {
      if (option != nullptr && !option->name.empty()) {
        if (parentOption->name == "compilerOptions") {
          compilerOptions->parseOption(option->name, value);
        } else if (parentOption->name == "typeAcquisition") {
          parseTypeAcquisition(option->name, value, typeAcquisition.get());
        }
      } else if (!keyText.empty() && extraKeyDiagnostics(parentOption->name) != nullptr) {
        const diagnostics::Message* unknownNameDiag = extraKeyDiagnostics(parentOption->name);
        if (const CommandLineOptionNameMap* elementOptions = parentOption->elementOptions()) {
          const CommandLineOption* possibleOption = elementOptions->get(keyText);
          if (possibleOption == nullptr) {
            possibleOption = elementOptions->getSpellingSuggestion(keyText);
          }
          if (possibleOption != nullptr && possibleOption->name != keyText) {
            propertySetErrors.push_back(createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(
                sourceFile, propertyName(propertyAssignment), *extraKeyDidYouMeanDiagnostics(parentOption->name),
                {keyText, std::string(possibleOption->name)}));
          } else {
            propertySetErrors.push_back(createUnknownOptionError(
                keyText, unknownNameDiag, "" /*unknownOptionErrorText*/, propertyName(propertyAssignment), sourceFile,
                nullptr /*alternateMode*/, nullptr /*unknownDidYouMeanDiagnostic*/, nullptr /*optionsNameMap*/));
          }
        }
      }
    } else if (parentOption == &tsconfigRootOptionsMap) {
      if (option == &extendsOptionDeclaration) {
        auto [configPath, err] = getExtendsConfigPathOrArray(value, fs, basePath, configFileName, propertyAssignment,
                                                             propertyInitializer(propertyAssignment), sourceFile);
        extendedConfigPaths = std::move(configPath);
        append(propertySetErrors, err);
      } else if (option == nullptr) {
        if (keyText == "excludes") {
          propertySetErrors.push_back(createDiagnosticForNodeInSourceFile(
              sourceFile, propertyName(propertyAssignment), diagnostics::Unknown_option_excludes_Did_you_mean_exclude));
        }
        const auto& forCompiler = optionsForCompilerDeclarations();
        if (std::any_of(forCompiler.begin(), forCompiler.end(),
                        [&](const CommandLineOption* o) { return o->name == keyText; })) {
          rootCompilerOptions.push_back(propertyName(propertyAssignment));
        }
      }
    }
    return {std::move(value), std::move(propertySetErrors)};
  };

  JsonConversionNotifier notifier{&tsconfigRootOptionsMap, onPropertySet};
  auto [json, err] = convertConfigFileToObject(sourceFile, &notifier);
  append(errors, err);
  if (const AnyMapPtr* jsonObject = json.asMap();
      !rootCompilerOptions.empty() && jsonObject != nullptr && !(*jsonObject)->has("compilerOptions")) {
    errors.push_back(createDiagnosticForNodeInSourceFile(
        sourceFile, rootCompilerOptions[0],
        diagnostics::X_0_should_be_set_inside_the_compilerOptions_object_of_the_config_json_file,
        {ast::getTextOfPropertyName(rootCompilerOptions[0])}));
  }
  return {ParsedTsconfig{.raw = std::move(json),
                         .options = std::move(compilerOptions),
                         .typeAcquisition = std::move(typeAcquisition),
                         .extendedConfigPaths = std::move(extendedConfigPaths)},
          std::move(errors)};
}

ast::SourceFile* tsconfigToSourceFile(const TsConfigSourceFilePtr& tsconfigSourceFile) {
  if (tsconfigSourceFile == nullptr) {
    return nullptr;
  }
  return tsconfigSourceFile->sourceFile.get();
}

}  // namespace

TsConfigSourceFilePtr newTsconfigSourceFileFromFilePath(const tspath::RootedFilePath& configFileName,
                                                        const tspath::PathKey& configPath,
                                                        std::shared_ptr<const std::string> configSourceText) {
  auto result = std::make_shared<TsConfigSourceFile>();
  result->text = std::move(configSourceText);
  result->sourceFile =
      parser::parseSourceFile(ast::SourceFileParseOptions{.fileName = configFileName, .pathKey = configPath},
                              *result->text, core::ScriptKind::JSON);
  return result;
}

namespace {

std::pair<Any, Diagnostics> convertConfigFileToObject(ast::SourceFile* sourceFile,
                                                      const JsonConversionNotifier* jsonConversionNotifier) {
  ast::Node* rootExpression = nullptr;
  if (!sourceFile->statements->nodes.empty()) {
    rootExpression = sourceFile->statements->nodes[0]->expression();
  }
  if (rootExpression != nullptr && rootExpression->kind != ast::Kind::ObjectLiteralExpression) {
    std::string baseFileName = "tsconfig.json";
    if (sourceFile->fileName().baseName() == "jsconfig.json") {
      baseFileName = "jsconfig.json";
    }
    Diagnostics errors{createDiagnosticForNodeInSourceFile(
        sourceFile, rootExpression, diagnostics::The_root_value_of_a_0_file_must_be_an_object, {baseFileName})};
    // Last-ditch error recovery. Somewhat useful because the JSON parser will recover from some parse errors by
    // synthesizing a top-level array literal expression. There's a reasonable chance the first element of that array
    // is a well-formed configuration object, made into an array element by stray characters.
    if (ast::isArrayLiteralExpression(rootExpression)) {
      for (ast::Node* element : rootExpression->elements()) {
        if (ast::isObjectLiteralExpression(element)) {
          return convertToJson(sourceFile, element, true /*returnValue*/, jsonConversionNotifier);
        }
      }
    }
    return {Any(std::make_shared<AnyMap>()), std::move(errors)};
  }
  return convertToJson(sourceFile, rootExpression, true, jsonConversionNotifier);
}

bool isCompilerOptionsValue(const CommandLineOption* option, const Any& value) {
  if (option != nullptr) {
    if (value.isNil()) {
      return !option->disallowNullOrUndefined();
    }
    switch (option->kind) {
      case CommandLineOptionKind::List:
        return value.isSliceKind();
      case CommandLineOptionKind::ListOrElement:
        if (value.isSliceKind()) {
          return true;
        }
        return isCompilerOptionsValue(option->elements(), value);
      case CommandLineOptionKind::String:
        return value.kind() == Any::Kind::String;
      case CommandLineOptionKind::Boolean:
        return value.kind() == Any::Kind::Bool;
      case CommandLineOptionKind::Number:
        return value.kind() == Any::Kind::Float64;
      case CommandLineOptionKind::Object:
        return value.kind() == Any::Kind::Map;
      case CommandLineOptionKind::Enum:
        return value.kind() == Any::Kind::String;
    }
  }
  return false;
}

}  // namespace

// validateJsonOptionValue: locale validation (the only extra validation) needs tsgo's locale package, which is not
// ported; no option that declares it is read from a config tspp accepts yet, so it aborts if reached.
std::pair<Any, Diagnostics> validateJsonOptionValue(const CommandLineOption* opt, Any val, ast::Node* valueExpression,
                                                    ast::SourceFile* sourceFile) {
  (void)valueExpression;
  (void)sourceFile;
  if (val.isNil()) {
    return {Any(), {}};
  }
  if (opt->extraValidation == ExtraValidation::Locale) {
    core::fatal("tspp: --locale is not supported");
  }
  return {std::move(val), {}};
}

namespace {

std::pair<core::Slice<Any>, Diagnostics> convertJsonOptionOfListType(const CommandLineOption* option, const Any& values,
                                                                     const tspath::RootedDirectoryPath& basePath,
                                                                     ast::Node* propertyAssignment,
                                                                     ast::Node* valueExpression,
                                                                     ast::SourceFile* sourceFile) {
  ast::Node* expression = nullptr;
  Diagnostics errors;
  if (const core::Slice<Any>* list = values.asSlice()) {
    core::Slice<Any> mappedValues;
    if (!list->isNil()) {
      mappedValues = core::Slice<Any>::make();
      for (size_t index = 0; index < list->size(); ++index) {
        if (valueExpression != nullptr) {
          expression = valueExpression->elements()[index];
        }
        auto [result, err] =
            convertJsonOption(option->elements(), (*list)[index], basePath, propertyAssignment, expression, sourceFile);
        append(errors, err);
        mappedValues.push_back(std::move(result));
      }
    }
    if (!option->listPreserveFalsyValues) {
      // Go core.Filter: the same slice when every element is kept, else a new non-nil slice.
      auto keep = [](const Any& v) {
        return !v.isNil() && !(v == Any(false)) && !(v == Any(0.0)) && !(v == Any(std::string()));
      };
      if (!std::all_of(mappedValues.begin(), mappedValues.end(), keep)) {
        core::Slice<Any> filtered = core::Slice<Any>::make();
        for (Any& v : mappedValues) {
          if (keep(v)) {
            filtered.push_back(std::move(v));
          }
        }
        mappedValues = std::move(filtered);
      }
    }
    return {std::move(mappedValues), std::move(errors)};
  }
  return {core::Slice<Any>(), std::move(errors)};
}

constexpr std::string_view configDirTemplate = "${configDir}";

}  // namespace

bool startsWithConfigDirTemplate(std::string_view value) {
  return gostd::strings::toLower(value).starts_with(gostd::strings::toLower(configDirTemplate));
}

namespace {

Any normalizeNonListOptionValue(const CommandLineOption* option, const tspath::RootedDirectoryPath& basePath,
                                Any value) {
  if (isRooted(option->pathKind)) {
    std::string path = tspath::normalizeSlashes(*value.asString());
    if (!startsWithConfigDirTemplate(path)) {
      path = tspath::getNormalizedAbsolutePath(path, basePath);
    }
    if (path.empty()) {
      path = ".";
    }
    return Any(std::move(path));
  }
  return value;
}

}  // namespace

// isNetworkPathValue reports whether a path written in a config file refers to a network location once resolved
// against basePath. Checking the resolved path matches what the file system refuses to access, since normalization can
// add or remove a `/??/` prefix.
bool isNetworkPathValue(std::string_view value, const tspath::RootedDirectoryPath& basePath) {
  std::string path = tspath::getNormalizedAbsolutePath(value, basePath);
  if (path.size() < 2 || !tspath::isAnyDirectorySeparator(path[0])) {
    return false;
  }
  if (tspath::isAnyDirectorySeparator(path[1])) {
    return true;
  }
  return path.size() >= 3 && path[1] == '?' && path[2] == '?' &&
         (path.size() == 3 || tspath::isAnyDirectorySeparator(path[3]));
}

namespace {

std::pair<Any, Diagnostics> convertJsonOption(const CommandLineOption* opt, Any value,
                                              const tspath::RootedDirectoryPath& basePath,
                                              ast::Node* propertyAssignment, ast::Node* valueExpression,
                                              ast::SourceFile* sourceFile) {
  if (opt->isCommandLineOnly) {
    ast::Node* nodeValue = nullptr;
    if (propertyAssignment != nullptr) {
      nodeValue = propertyName(propertyAssignment);
    }
    if (sourceFile == nullptr && nodeValue == nullptr) {
      return {Any(),
              {ast::newCompilerDiagnostic(diagnostics::Option_0_can_only_be_specified_on_command_line,
                                          {std::string(opt->name)})}};
    }
    return {Any(),
            {createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(
                sourceFile, nodeValue, diagnostics::Option_0_can_only_be_specified_on_command_line,
                {std::string(opt->name)})}};
  }
  if (isCompilerOptionsValue(opt, value)) {
    switch (opt->kind) {
      case CommandLineOptionKind::List: {
        auto [list, errors] =
            convertJsonOptionOfListType(opt, value, basePath, propertyAssignment, valueExpression, sourceFile);
        return {Any(std::move(list)), std::move(errors)};
      }
      case CommandLineOptionKind::ListOrElement:
        if (value.isSliceKind()) {
          auto [list, errors] =
              convertJsonOptionOfListType(opt, value, basePath, propertyAssignment, valueExpression, sourceFile);
          return {Any(std::move(list)), std::move(errors)};
        }
        return convertJsonOption(opt->elements(), std::move(value), basePath, propertyAssignment, valueExpression,
                                 sourceFile);
      case CommandLineOptionKind::Enum:
        if (value.isNil()) {
          return {Any(), {}};
        }
        return convertJsonOptionOfEnumType(opt, *value.asString(), valueExpression, sourceFile);
      default:
        break;
    }
    auto [validatedValue, errors] = validateJsonOptionValue(opt, std::move(value), valueExpression, sourceFile);
    if (!errors.empty() || validatedValue.isNil()) {
      return {std::move(validatedValue), std::move(errors)};
    }
    if (const std::string* path = validatedValue.asString();
        path != nullptr && isRooted(opt->pathKind) && isNetworkPathValue(*path, basePath)) {
      return {Any(),
              {createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(
                  sourceFile, valueExpression, diagnostics::Network_path_0_is_not_supported, {*path})}};
    }
    return {normalizeNonListOptionValue(opt, basePath, std::move(validatedValue)), std::move(errors)};
  }
  return {Any(),
          {createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(
              sourceFile, valueExpression, diagnostics::Compiler_option_0_requires_a_value_of_type_1,
              {std::string(opt->name), getCompilerOptionValueTypeString(opt)})}};
}

std::pair<tspath::RootedFilePath, Diagnostics> getExtendsConfigPath(std::string extendedConfig, vfs::FS& fs,
                                                                    const tspath::RootedDirectoryPath& basePath,
                                                                    ast::Node* valueExpression,
                                                                    ast::SourceFile* sourceFile);

std::pair<std::vector<tspath::RootedFilePath>, Diagnostics> getExtendsConfigPathOrArray(
    const Any& value, vfs::FS& fs, const tspath::RootedDirectoryPath& basePath,
    const tspath::RootedFilePath& configFileName, ast::Node* propertyAssignment, ast::Node* valueExpression,
    ast::SourceFile* sourceFile) {
  std::vector<tspath::RootedFilePath> extendedConfigPathArray;
  tspath::RootedDirectoryPath newBase = basePath;
  if (!configFileName.empty()) {
    newBase = configFileName.directory();
  }
  if (value.isNil()) {
    auto [unused, errors] =
        convertJsonOption(&extendsOptionDeclaration, value, basePath, propertyAssignment, valueExpression, sourceFile);
    return {std::move(extendedConfigPathArray), std::move(errors)};
  }
  if (const std::string* str = value.asString()) {
    auto [val, err] = getExtendsConfigPath(*str, fs, newBase, valueExpression, sourceFile);
    if (!val.empty()) {
      extendedConfigPathArray.push_back(std::move(val));
    }
    return {std::move(extendedConfigPathArray), std::move(err)};
  }
  Diagnostics errors;
  if (const core::Slice<Any>* list = value.asSlice()) {
    for (size_t index = 0; index < list->size(); ++index) {
      const Any& fileName = (*list)[index];
      ast::Node* expression = nullptr;
      if (valueExpression != nullptr) {
        expression = valueExpression->elements()[index];
      }
      if (const std::string* str = fileName.asString()) {
        auto [val, err] = getExtendsConfigPath(*str, fs, newBase, expression, sourceFile);
        if (!val.empty()) {
          extendedConfigPathArray.push_back(std::move(val));
        }
        append(errors, err);
      } else {
        auto [unused, err] = convertJsonOption(extendsOptionDeclaration.elements(), fileName, basePath,
                                               propertyAssignment, expression, sourceFile);
        append(errors, err);
      }
    }
  } else {
    std::tie(std::ignore, errors) =
        convertJsonOption(&extendsOptionDeclaration, value, basePath, propertyAssignment, valueExpression, sourceFile);
  }
  return {std::move(extendedConfigPathArray), std::move(errors)};
}

std::pair<tspath::RootedFilePath, Diagnostics> getExtendsConfigPath(std::string extendedConfig, vfs::FS& fs,
                                                                    const tspath::RootedDirectoryPath& basePath,
                                                                    ast::Node* valueExpression,
                                                                    ast::SourceFile* sourceFile) {
  extendedConfig = tspath::normalizeSlashes(extendedConfig);
  Diagnostics errors;
  ast::SourceFile* errorFile = sourceFile;
  if (isNetworkPathValue(extendedConfig, basePath)) {
    errors.push_back(createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(
        errorFile, valueExpression, diagnostics::Network_path_0_is_not_supported, {extendedConfig}));
    return {tspath::RootedFilePath(), std::move(errors)};
  }
  if (tspath::isRootedDiskPath(extendedConfig) || extendedConfig.starts_with("./") ||
      extendedConfig.starts_with("../")) {
    tspath::RootedFilePath extendedConfigPath = tspath::toRootedFilePath(extendedConfig, basePath);
    if (!fs.fileExists(extendedConfigPath) && !extendedConfigPath.extensionIs(tspath::extensionJson)) {
      extendedConfigPath = extendedConfigPath.appendSuffix(tspath::extensionJson);
      if (!fs.fileExists(extendedConfigPath)) {
        errors.push_back(createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(
            errorFile, valueExpression, diagnostics::File_0_not_found, {extendedConfig}));
        return {tspath::RootedFilePath(), std::move(errors)};
      }
    }
    return {std::move(extendedConfigPath), std::move(errors)};
  }
  // If the path isn't a rooted or relative path, resolve like a module
  if (std::shared_ptr<module::ResolvedModule> resolved =
          module::resolveConfig(extendedConfig, basePath.resolveFile("tsconfig.json"), fs);
      resolved->isResolved()) {
    return {resolved->resolvedFileName, std::move(errors)};
  }
  if (!extendedConfig.empty()) {
    errors.push_back(createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(
        errorFile, valueExpression, diagnostics::File_0_not_found, {extendedConfig}));
    return {tspath::RootedFilePath(), std::move(errors)};
  }
  errors.push_back(createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(
      errorFile, valueExpression, diagnostics::Compiler_option_0_cannot_be_given_an_empty_string, {"extends"}));
  return {tspath::RootedFilePath(), std::move(errors)};
}

}  // namespace

const CommandLineOption* CommandLineOptionNameMap::get(std::string_view name) const {
  if (auto it = map_.find(std::string(name)); it != map_.end()) {
    return it->second;
  }
  if (auto it = map_.find(gostd::strings::toLower(name)); it != map_.end()) {
    return it->second;
  }
  return nullptr;
}

const CommandLineOption* CommandLineOptionNameMap::getSpellingSuggestion(std::string_view name) const {
  std::vector<const CommandLineOption*> values;
  values.reserve(map_.size());
  for (const auto& [key, option] : map_) {
    values.push_back(option);
  }
  return core::getSpellingSuggestion(
      name, values, [](const CommandLineOption* option) { return option->name; },
      [](const CommandLineOption* a, const CommandLineOption* b) { return a->name.compare(b->name); });
}

CommandLineOptionNameMap commandLineOptionsToMap(const std::vector<const CommandLineOption*>& compilerOptions) {
  CommandLineOptionNameMap result;
  for (const CommandLineOption* option : compilerOptions) {
    result.set(std::string(option->name), option);
    result.set(gostd::strings::toLower(option->name), option);
  }
  return result;
}

const CommandLineOptionNameMap& commandLineCompilerOptionsMap() {
  static const CommandLineOptionNameMap map = commandLineOptionsToMap(optionsDeclarations());
  return map;
}

namespace {

std::pair<Any, Diagnostics> convertPropertyValueToJson(ast::SourceFile* sourceFile, ast::Node* valueExpression,
                                                       const CommandLineOption* option, bool returnValue,
                                                       const JsonConversionNotifier* jsonConversionNotifier);

std::pair<Any, Diagnostics> convertArrayLiteralExpressionToJson(ast::SourceFile* sourceFile,
                                                                std::span<ast::Node* const> elements,
                                                                const CommandLineOption* elementOption,
                                                                bool returnValue) {
  if (!returnValue) {
    for (ast::Node* element : elements) {
      convertPropertyValueToJson(sourceFile, element, elementOption, returnValue, nullptr);
    }
    return {Any(), {}};
  }
  // Filter out invalid values
  if (elements.empty()) {
    // Always return an empty array, even if elements is nil. The parser will produce nil slices instead of allocating
    // empty ones.
    return {Any(core::Slice<Any>::make()), {}};
  }
  Diagnostics errors;
  core::Slice<Any> value;
  for (ast::Node* element : elements) {
    auto [convertedValue, err] = convertPropertyValueToJson(sourceFile, element, elementOption, returnValue, nullptr);
    append(errors, err);
    if (!convertedValue.isNil()) {
      value.push_back(std::move(convertedValue));
    }
  }
  return {Any(std::move(value)), std::move(errors)};
}

std::pair<AnyMapPtr, Diagnostics> convertObjectLiteralExpressionToJson(
    ast::SourceFile* sourceFile, bool returnValue, ast::Node* node, const CommandLineOption* objectOption,
    const JsonConversionNotifier* jsonConversionNotifier) {
  AnyMapPtr result;
  if (returnValue) {
    result = std::make_shared<AnyMap>();
  }
  Diagnostics errors;
  for (ast::Node* element : node->asObjectLiteralExpression()->properties->nodes) {
    if (element->kind != ast::Kind::PropertyAssignment) {
      errors.push_back(ast::newDiagnostic(sourceFile, element->loc, diagnostics::Property_assignment_expected));
      continue;
    }
    if (ast::Node* token = element->questionToken()) {
      errors.push_back(ast::newDiagnostic(sourceFile, token->loc,
                                          diagnostics::The_0_modifier_can_only_be_used_in_TypeScript_files, {"?"}));
    }
    std::string textOfKey;
    if (!ast::isComputedNonLiteralName(element->name())) {
      ast::tryGetTextOfPropertyName(element->name(), textOfKey);
    }
    const std::string& keyText = textOfKey;
    const CommandLineOption* option = nullptr;
    if (!keyText.empty() && objectOption != nullptr) {
      if (const CommandLineOptionNameMap* elementOptions = objectOption->elementOptions()) {
        option = elementOptions->get(keyText);
        if (option != nullptr && option->name != keyText) {
          option = nullptr;
        }
      }
    }
    auto [value, err] = convertPropertyValueToJson(sourceFile, propertyInitializer(element), option, returnValue,
                                                   jsonConversionNotifier);
    append(errors, err);
    if (!keyText.empty()) {
      if (returnValue) {
        result->set(keyText, value);
      }
      // Notify key value set, if user asked for it
      if (jsonConversionNotifier != nullptr) {
        auto [unused, setErrors] = jsonConversionNotifier->onPropertySet(keyText, value, element, objectOption, option);
        append(errors, setErrors);
      }
    }
  }
  return {std::move(result), std::move(errors)};
}

// convertToJson converts the json syntax tree into the json value and report errors. This returns the json value
// (apart from checking errors) only if returnValue provided is true. Otherwise it just checks the errors and returns
// undefined
std::pair<Any, Diagnostics> convertToJson(ast::SourceFile* sourceFile, ast::Node* rootExpression, bool returnValue,
                                          const JsonConversionNotifier* jsonConversionNotifier) {
  if (rootExpression == nullptr) {
    if (returnValue) {
      return {Any(EmptyStruct{}), {}};
    }
    return {Any(), {}};
  }
  const CommandLineOption* rootOptions = nullptr;
  if (jsonConversionNotifier != nullptr) {
    rootOptions = jsonConversionNotifier->rootOptions;
  }
  return convertPropertyValueToJson(sourceFile, rootExpression, rootOptions, returnValue, jsonConversionNotifier);
}

std::pair<Any, Diagnostics> convertPropertyValueToJson(ast::SourceFile* sourceFile, ast::Node* valueExpression,
                                                       const CommandLineOption* option, bool returnValue,
                                                       const JsonConversionNotifier* jsonConversionNotifier) {
  switch (valueExpression->kind) {
    case ast::Kind::TrueKeyword:
      return {Any(true), {}};
    case ast::Kind::FalseKeyword:
      return {Any(false), {}};
    case ast::Kind::NullKeyword:  // todo: how to manage null
      return {Any(), {}};
    case ast::Kind::StringLiteral:
      return {Any(std::string(valueExpression->text())), {}};
    case ast::Kind::NumericLiteral:
      return {Any(jsnum::fromString(valueExpression->text()).value), {}};
    case ast::Kind::PrefixUnaryExpression: {
      auto* prefix = valueExpression->asPrefixUnaryExpression();
      if (prefix->operator_ != ast::Kind::MinusToken || prefix->operand->kind != ast::Kind::NumericLiteral) {
        break;  // not valid JSON syntax
      }
      return {Any(-jsnum::fromString(prefix->operand->text()).value), {}};
    }
    case ast::Kind::ObjectLiteralExpression: {
      // Currently having element option declaration in the tsconfig with type "object" determines if it needs
      // onSetValidOptionKeyValueInParent callback or not At moment there are only "compilerOptions",
      // "typeAcquisition" and "typingOptions" that satisfies it and need it to modify options set in them (for
      // normalizing file paths) vs what we set in the json If need arises, we can modify this interface and callbacks
      // as needed
      auto [result, errors] = convertObjectLiteralExpressionToJson(sourceFile, returnValue, valueExpression, option,
                                                                   jsonConversionNotifier);
      return {Any(std::move(result)), std::move(errors)};
    }
    case ast::Kind::ArrayLiteralExpression:
      return convertArrayLiteralExpressionToJson(sourceFile, valueExpression->elements(), option, returnValue);
    default:
      break;
  }
  // Not in expected format
  Diagnostics errors;
  if (option != nullptr) {
    errors.push_back(ast::newDiagnostic(sourceFile, valueExpression->loc,
                                        diagnostics::Compiler_option_0_requires_a_value_of_type_1,
                                        {std::string(option->name), getCompilerOptionValueTypeString(option)}));
  } else {
    errors.push_back(ast::newDiagnostic(
        sourceFile, valueExpression->loc,
        diagnostics::
            Property_value_can_only_be_string_literal_numeric_literal_true_false_null_object_literal_or_array_literal));
  }
  return {Any(), std::move(errors)};
}

// convertToObject converts the json syntax tree into the json value
std::pair<Any, Diagnostics> convertToObject(ast::SourceFile* sourceFile) {
  ast::Node* rootExpression = nullptr;
  if (!sourceFile->statements->nodes.empty()) {
    rootExpression = sourceFile->statements->nodes[0]->expression();
  }
  return convertToJson(sourceFile, rootExpression, true /*returnValue*/, nullptr /*jsonConversionNotifier*/);
}

std::pair<TsConfigSourceFilePtr, Diagnostics> readJsonConfigFile(const tspath::RootedFilePath& fileName,
                                                                 const tspath::PathKey& path, vfs::FS& fs) {
  auto [text, diagnostic] = tryReadFile(fileName, &fs, {});
  auto file = std::make_shared<TsConfigSourceFile>();
  if (!text.empty()) {
    file->text = std::make_shared<const std::string>(std::move(text));
    file->sourceFile = parser::parseSourceFile(ast::SourceFileParseOptions{.fileName = fileName, .pathKey = path},
                                               *file->text, core::ScriptKind::JSON);
    return {std::move(file), std::move(diagnostic)};
  }
  // Go builds an empty SourceFile here with a node factory; parsing the empty text gives the same file.
  file->text = std::make_shared<const std::string>();
  file->sourceFile = parser::parseSourceFile(ast::SourceFileParseOptions{.fileName = fileName, .pathKey = path},
                                             *file->text, core::ScriptKind::JSON);
  file->sourceFile->diagnostics = diagnostic;
  return {std::move(file), std::move(diagnostic)};
}

std::pair<std::shared_ptr<ParsedTsconfig>, Diagnostics> parseConfig(const TsConfigSourceFilePtr& sourceFile,
                                                                    vfs::FS& fs,
                                                                    const tspath::RootedDirectoryPath& basePath,
                                                                    const tspath::RootedFilePath& configFileName,
                                                                    std::vector<tspath::PathKey> resolutionStack,
                                                                    ExtendedConfigCache* extendedConfigCache);

std::pair<std::shared_ptr<ParsedTsconfig>, Diagnostics> getExtendedConfig(
    const TsConfigSourceFilePtr& sourceFile, const tspath::RootedFilePath& extendedConfigFileName, vfs::FS& fs,
    std::span<const tspath::PathKey> resolutionStack, ExtendedConfigCache* extendedConfigCache, ExtendsResult& result) {
  Diagnostics errors;
  tspath::PathKey extendedConfigPath = fs.caseSensitivity().pathKey(extendedConfigFileName.asPath());
  std::shared_ptr<ExtendedConfigCacheEntry> cacheEntry;
  bool cached = false;
  // Bypass the cache when we detect a cycle in the resolution stack. The cache locks entries during parsing, and a
  // cycle would cause the same goroutine to re-lock the same entry, resulting in a deadlock. Let parseConfig handle
  // the circularity error via its own resolution stack check.
  if (extendedConfigCache != nullptr &&
      std::find(resolutionStack.begin(), resolutionStack.end(), extendedConfigPath) == resolutionStack.end()) {
    cacheEntry =
        extendedConfigCache->getExtendedConfig(extendedConfigFileName, extendedConfigPath, resolutionStack, fs);
    cached = true;
  } else {
    cacheEntry =
        parseExtendedConfig(extendedConfigFileName, extendedConfigPath, resolutionStack, fs, extendedConfigCache);
  }
  if (!cacheEntry->errors.empty()) {
    append(errors, cacheEntry->errors);
  }
  if (sourceFile != nullptr && (!cached || !cacheEntry->errors.empty())) {
    sourceFile->retainedExtendedConfigs.push_back(cacheEntry);
  }
  if (cacheEntry->extendedResult != nullptr) {
    if (sourceFile != nullptr) {
      result.extendedSourceFiles.insert(cacheEntry->extendedResult->sourceFile->fileName());
      for (const tspath::RootedFilePath& extendedSourceFile : cacheEntry->extendedResult->extendedSourceFiles) {
        result.extendedSourceFiles.insert(extendedSourceFile);
      }
    }
  }
  return {cacheEntry->extendedConfig, std::move(errors)};
}

}  // namespace

std::shared_ptr<ExtendedConfigCacheEntry> parseExtendedConfig(const tspath::RootedFilePath& fileName,
                                                              const tspath::PathKey& path,
                                                              std::span<const tspath::PathKey> resolutionStack,
                                                              vfs::FS& fs, ExtendedConfigCache* extendedConfigCache) {
  auto [extendedResult, readErrors] = readJsonConfigFile(fileName, path, fs);
  auto entry = std::make_shared<ExtendedConfigCacheEntry>();
  entry->extendedResult = extendedResult;
  if (!readErrors.empty()) {
    entry->errors = std::move(readErrors);
    return entry;
  }
  if (const Diagnostics& parseDiagnostics = extendedResult->sourceFile->diagnostics; !parseDiagnostics.empty()) {
    entry->errors = parseDiagnostics;
    return entry;
  }
  auto [extendedConfig, parseErrors] =
      parseConfig(extendedResult, fs, fileName.directory(), fileName,
                  std::vector<tspath::PathKey>(resolutionStack.begin(), resolutionStack.end()), extendedConfigCache);
  entry->extendedConfig = std::move(extendedConfig);
  entry->errors = std::move(parseErrors);
  return entry;
}

namespace {

// parseConfig just extracts options/include/exclude/files out of a config file. It does not resolve the included
// files.
std::pair<std::shared_ptr<ParsedTsconfig>, Diagnostics> parseConfig(const TsConfigSourceFilePtr& sourceFile,
                                                                    vfs::FS& fs,
                                                                    const tspath::RootedDirectoryPath& basePath,
                                                                    const tspath::RootedFilePath& configFileName,
                                                                    std::vector<tspath::PathKey> resolutionStack,
                                                                    ExtendedConfigCache* extendedConfigCache) {
  tspath::CaseSensitivity caseSensitivity = fs.caseSensitivity();
  tspath::PathKey resolvedPath = caseSensitivity.pathKey(basePath.asPath());
  if (!configFileName.empty()) {
    resolvedPath = caseSensitivity.pathKey(configFileName.asPath());
  }
  Diagnostics errors;
  if (auto it = std::find(resolutionStack.begin(), resolutionStack.end(), resolvedPath); it != resolutionStack.end()) {
    std::vector<tspath::PathKey> cycle(it, resolutionStack.end());
    cycle.push_back(resolvedPath);
    errors.push_back(ast::newCompilerDiagnostic(diagnostics::Circularity_detected_while_resolving_configuration_Colon_0,
                                                {joinPathKeys(cycle, " -> ")}));
    auto [rawResult, err] = convertToObject(tsconfigToSourceFile(sourceFile));
    append(errors, err);
    auto result = std::make_shared<ParsedTsconfig>();
    result->raw = std::move(rawResult);
    return {std::move(result), std::move(errors)};
  }

  auto [ownConfigValue, err] =
      parseOwnConfigOfJsonSourceFile(tsconfigToSourceFile(sourceFile), fs, basePath, configFileName);
  auto ownConfig = std::make_shared<ParsedTsconfig>(std::move(ownConfigValue));
  append(errors, err);
  ownConfig->contentMapperSourceFile = sourceFile;
  if (ownConfig->options != nullptr && ownConfig->options->compilerOptions->paths != nullptr) {
    // If we end up needing to resolve relative paths from 'paths' relative to the config file location, we'll need to
    // know where that config file was. Since 'paths' can be inherited from an extended config in another directory,
    // we wouldn't know which directory to use unless we store it here.
    ownConfig->options->compilerOptions->pathsBasePath = basePath;
  }

  auto applyExtendedConfig = [&](ExtendsResult& result, const tspath::RootedFilePath& extendedConfigPath) {
    auto [extendedConfig, extendedErrors] =
        getExtendedConfig(sourceFile, extendedConfigPath, fs, resolutionStack, extendedConfigCache, result);
    append(errors, extendedErrors);
    if (extendedConfig != nullptr && extendedConfig->options != nullptr) {
      const Any& extendsRaw = extendedConfig->raw;
      std::string relativeDifference;
      auto rebaseExtendedSpecs = [&](const core::Slice<Any>& specs) {
        core::Slice<Any> rebased = core::Slice<Any>::make();
        for (const Any& value : specs) {
          const std::string* spec = value.asString();
          if (spec == nullptr || startsWithConfigDirTemplate(*spec) || tspath::isRootedDiskPath(*spec)) {
            rebased.push_back(value);
            continue;
          }
          if (relativeDifference.empty()) {
            relativeDifference =
                tspath::convertToRelativePath(extendedConfigPath.directory().asString(), basePath, caseSensitivity);
          }
          rebased.push_back(Any(tspath::combinePaths(relativeDifference, *spec)));
        }
        return rebased;
      };
      auto setPropertyValue = [&](const std::string& propertyName) {
        if (const AnyMapPtr* rawMap = ownConfig->raw.asMap(); rawMap != nullptr && (*rawMap)->has(propertyName)) {
          return;
        }
        if (const AnyMapPtr* rawMap = extendsRaw.asMap(); rawMap != nullptr && (*rawMap)->has(propertyName)) {
          Any property = (*rawMap)->getOrZero(propertyName);
          if (const core::Slice<Any>* slice = property.asSlice(); slice != nullptr && !slice->isNil()) {
            core::Slice<Any> value = rebaseExtendedSpecs(*slice);
            if (propertyName == "include") {
              result.include = std::move(value);
            } else if (propertyName == "exclude") {
              result.exclude = std::move(value);
            } else if (propertyName == "files") {
              result.files = std::move(value);
            }
          }
        }
      };
      setPropertyValue("include");
      setPropertyValue("exclude");
      setPropertyValue("files");
      if (const AnyMapPtr* extendedRawMap = extendsRaw.asMap();
          extendedRawMap != nullptr && (*extendedRawMap)->has("contentMappers")) {
        result.contentMapperSourceFile = extendedConfig->contentMapperSourceFile;
        result.contentMappers = core::Slice<Any>();
        if (const Any* mappersValue = (*extendedRawMap)->get("contentMappers");
            const core::Slice<Any>* mappers = mappersValue->asSlice()) {
          result.contentMappers = *mappers;
        }
        // Go core.Map: each mapper object with an include array gets a copy with the include rebased.
        for (Any& value : result.contentMappers) {
          const AnyMapPtr* mapper = value.asMap();
          if (mapper == nullptr || *mapper == nullptr) {
            continue;
          }
          const Any* includeValue = (*mapper)->get("include");
          const core::Slice<Any>* include = includeValue == nullptr ? nullptr : includeValue->asSlice();
          if (include == nullptr) {
            continue;
          }
          AnyMapPtr copy = (*mapper)->clone();
          copy->set("include", Any(rebaseExtendedSpecs(*include)));
          value = Any(copy);
        }
      }
      if (const AnyMapPtr* extendedRawMap = extendsRaw.asMap();
          extendedRawMap != nullptr && (*extendedRawMap)->has("compileOnSave")) {
        if (const bool* compileOnSave = (*extendedRawMap)->get("compileOnSave")->asBool()) {
          result.compileOnSave = *compileOnSave;
        }
      }
      mergeParsedCompilerOptions(result.options, extendedConfig->options.get(), extendsRaw);
    }
  };

  if (!ownConfig->extendedConfigPaths.empty()) {
    // copy the resolution stack so it is never reused between branches in potential diamond-problem scenarios.
    resolutionStack.push_back(resolvedPath);
    ExtendsResult result;
    result.options = std::make_shared<ParsedCompilerOptions>();
    result.options->compilerOptions = std::make_shared<core::CompilerOptions>();
    result.options->unresolvedPaths = std::make_shared<UnresolvedCompilerOptionPaths>();
    for (const tspath::RootedFilePath& extendedConfigPath : ownConfig->extendedConfigPaths) {
      applyExtendedConfig(result, extendedConfigPath);
    }
    AnyMap& raw = **ownConfig->raw.asMap();
    if (!result.include.isNil()) {
      raw.set("include", Any(result.include));
    }
    if (!result.exclude.isNil()) {
      raw.set("exclude", Any(result.exclude));
    }
    if (!result.files.isNil()) {
      raw.set("files", Any(result.files));
    }
    if (!result.contentMappers.isNil() && !raw.has("contentMappers")) {
      raw.set("contentMappers", Any(result.contentMappers));
      ownConfig->contentMapperSourceFile = result.contentMapperSourceFile;
    }
    if (result.compileOnSave && !raw.has("compileOnSave")) {
      raw.set("compileOnSave", Any(result.compileOnSave));
    }
    if (sourceFile != nullptr) {
      for (const tspath::RootedFilePath& extendedSourceFile : result.extendedSourceFiles) {
        if (caseSensitivity.pathKey(extendedSourceFile.asPath()) != resolvedPath) {
          auto& files = sourceFile->extendedSourceFiles;
          // Go core.InsertSorted: insert after any equal elements.
          files.insert(std::upper_bound(files.begin(), files.end(), extendedSourceFile), extendedSourceFile);
        }
      }
    }
    ownConfig->options = mergeParsedCompilerOptions(result.options, ownConfig->options.get(), ownConfig->raw);
  }
  return {std::move(ownConfig), std::move(errors)};
}

constexpr std::string_view defaultIncludeSpec = "**/*";

struct PropOfRaw {
  core::Slice<Any> sliceValue;
  std::string wrongValue;
};

bool isStringValue(const Any& value) { return value.kind() == Any::Kind::String; }

bool shouldReportNoInputFiles(const std::vector<tspath::RootedFilePath>& fileNames, bool canJsonReportNoInputFiles,
                              std::span<const tspath::PathKey> resolutionStack) {
  return fileNames.empty() && canJsonReportNoInputFiles && resolutionStack.empty();
}

bool canJsonReportNoInputFiles(const AnyMap& rawConfig) {
  bool filesExists = rawConfig.has("files");
  bool referencesExists = rawConfig.has("references");
  return !filesExists && !referencesExists;
}

std::pair<std::vector<tspath::PathPattern>, Diagnostics> validateSpecs(const core::Slice<Any>& specs,
                                                                       bool disallowTrailingRecursion,
                                                                       const tspath::RootedDirectoryPath& basePath,
                                                                       ast::SourceFile* jsonSourceFile,
                                                                       std::string_view specKey);

std::pair<std::vector<tspath::RootedFilePath>, int> getFileNamesFromConfigSpecs(
    const ConfigFileSpecs& configFileSpecs, const tspath::RootedDirectoryPath& basePath,
    const core::CompilerOptions& options, vfs::FS& host);

DiagnosticPtr createDiagnosticAtProjectReferenceProperty(const TsConfigSourceFilePtr& sourceFile, size_t index,
                                                         std::string_view propertyName,
                                                         const diagnostics::Message& message,
                                                         std::vector<std::string> args);

ast::Node* getContentMapperSyntax(ast::SourceFile* sourceFile, size_t index, std::string_view subKey);
ast::Node* getContentMappersKeySyntax(ast::SourceFile* sourceFile);
ast::Node* getContentMapperExtensionSyntax(ast::SourceFile* sourceFile, size_t index, std::string_view ext);
DiagnosticPtr setContentMapperDiagnosticLocation(DiagnosticPtr diagnostic, ast::SourceFile* sourceFile,
                                                 ast::Node* node);
using contentmapper::hasReservedSourceExtension;
using ContentMapper = contentmapper::Mapper;
bool isValidContentMapperExtension(std::string_view extension) { return contentmapper::isValidExtension(extension); }

const diagnostics::Message* specToDiagnostic(std::string_view spec, bool disallowTrailingRecursion,
                                             const tspath::RootedDirectoryPath& basePath);

std::string stringifySpecs(const Any& specs) {
  // Go core.StringifyJson(specs, "", ""): compact json/v2.
  std::string out;
  gostd::json::Encoder encoder(out, "");
  marshalAny(encoder, specs);
  return out;
}

}  // namespace

std::string getSubstitutedPathWithConfigDirTemplate(std::string_view value,
                                                    const tspath::RootedDirectoryPath& basePath) {
  // TODO: Match the case-insensitive prefix check; Replace currently only substitutes "${configDir}" with this exact
  // casing.
  std::string replaced(value);
  if (size_t at = replaced.find(configDirTemplate); at != std::string::npos) {
    replaced.replace(at, configDirTemplate.size(), "./");
  }
  return tspath::getNormalizedAbsolutePath(replaced, basePath);
}

namespace {

// parseJsonConfigFileContentWorker parses the contents of a config file from json source file (tsconfig.json).
// sourceFile: sourceFile corresponding to the Json
// host: Instance of ParseConfigHost used to enumerate files in folder.
// basePath: A root directory to resolve relative path entries in the config file to. e.g. outDir
// resolutionStack: Only present for backwards-compatibility. Should be empty.
ParsedCommandLinePtr parseJsonConfigFileContentWorker(const TsConfigSourceFilePtr& sourceFile, ParseConfigHost& host,
                                                      const tspath::RootedDirectoryPath& basePath,
                                                      const core::CompilerOptions* existingOptions,
                                                      const AnyMapPtr& existingOptionsRaw,
                                                      const tspath::RootedFilePath& configFileName,
                                                      std::vector<tspath::PathKey> resolutionStack,
                                                      ExtendedConfigCache* extendedConfigCache) {
  vfs::FS& fs = host.fs();
  TSPP_ASSERT(sourceFile != nullptr, "parseJsonConfigFileContentWorker needs a source file");

  const tspath::RootedDirectoryPath& baseDirectory = basePath;
  tspath::RootedDirectoryPath basePathForFileNames =
      !configFileName.empty() ? configFileName.directory() : baseDirectory;

  auto parsed = parseConfig(sourceFile, fs, baseDirectory, configFileName, resolutionStack, extendedConfigCache);
  std::shared_ptr<ParsedTsconfig>& parsedConfig = parsed.first;
  Diagnostics& errors = parsed.second;
  // Go merges &parsedCompilerOptions{CompilerOptions: existingOptions}; nil options merge no fields.
  ParsedCompilerOptions existing;
  if (existingOptions != nullptr) {
    existing.compilerOptions = std::make_shared<core::CompilerOptions>(*existingOptions);
  }
  mergeParsedCompilerOptions(parsedConfig->options, &existing, Any(existingOptionsRaw));
  handleOptionConfigDirTemplateSubstitution(parsedConfig->options.get(), basePathForFileNames);
  AnyMapPtr rawConfig = parseJsonToStringKey(parsedConfig->raw);
  if (!configFileName.empty() && parsedConfig->options != nullptr) {
    parsedConfig->options->compilerOptions->configFilePath = configFileName;
  }
  auto getPropFromRaw = [&](const std::string& prop, auto validateElement, std::string_view elementTypeName) {
    const Any* value = rawConfig->get(prop);
    if (value != nullptr && !value->isNil()) {
      if (value->isSliceKind()) {
        // A raw config value is []any (Go's []string never reaches the raw map).
        const core::Slice<Any>& result = *value->asSlice();
        (void)validateElement;
        (void)elementTypeName;
        return PropOfRaw{.sliceValue = result};
      }
      // sourceFile != nil: a non-array value is reported where it is parsed.
    }
    return PropOfRaw{.wrongValue = "no-prop"};
  };
  auto isObject = [](const Any& element) { return element.kind() == Any::Kind::Map; };
  PropOfRaw referencesOfRaw = getPropFromRaw("references", isObject, "object");
  PropOfRaw fileSpecs = getPropFromRaw("files", isStringValue, "string");
  if (!fileSpecs.sliceValue.isNil() || fileSpecs.wrongValue.empty()) {
    bool hasZeroOrNoReferences = false;
    if (referencesOfRaw.wrongValue == "no-prop" || referencesOfRaw.wrongValue == "not-array" ||
        referencesOfRaw.sliceValue.empty()) {
      hasZeroOrNoReferences = true;
    }
    Any hasExtends = rawConfig->getOrZero("extends");
    if (!fileSpecs.sliceValue.isNil() && fileSpecs.sliceValue.empty() && hasZeroOrNoReferences && hasExtends.isNil()) {
      std::string fileName = !configFileName.empty() ? configFileName.asString() : "tsconfig.json";
      ast::Node* nodeValue = nullptr;
      if (ast::SourceFile* file = sourceFile->sourceFile.get()) {
        if (file->statements != nullptr && !file->statements->nodes.empty()) {
          ast::Node* expression = file->statements->nodes[0]->expression();
          if (expression != nullptr && ast::isObjectLiteralExpression(expression)) {
            for (ast::Node* property : expression->asObjectLiteralExpression()->properties->nodes) {
              std::string name;
              if (ast::isPropertyAssignment(property) && ast::tryGetTextOfPropertyName(property->name(), name) &&
                  name == "files") {
                nodeValue = propertyInitializer(property);
                break;
              }
            }
          }
        }
      }
      errors.push_back(createDiagnosticForNodeInSourceFile(
          sourceFile->sourceFile.get(), nodeValue, diagnostics::The_files_list_in_config_file_0_is_empty, {fileName}));
    }
  }
  PropOfRaw includeSpecs = getPropFromRaw("include", isStringValue, "string");
  PropOfRaw excludeSpecs = getPropFromRaw("exclude", isStringValue, "string");
  bool isDefaultIncludeSpec = false;
  if (excludeSpecs.wrongValue == "no-prop" && parsedConfig->options != nullptr) {
    const tspath::RootedDirectoryPath& outDir = parsedConfig->options->compilerOptions->outDir;
    const tspath::RootedDirectoryPath& declarationDir = parsedConfig->options->compilerOptions->declarationDir;
    if (!outDir.empty() || !declarationDir.empty()) {
      core::Slice<Any> values;
      if (!outDir.empty()) {
        values.push_back(Any(outDir.asString()));
      }
      if (!declarationDir.empty()) {
        values.push_back(Any(declarationDir.asString()));
      }
      excludeSpecs = PropOfRaw{.sliceValue = std::move(values)};
    }
  }
  if (fileSpecs.sliceValue.isNil() && includeSpecs.sliceValue.isNil()) {
    includeSpecs = PropOfRaw{.sliceValue = core::Slice<Any>{Any(defaultIncludeSpec)}};
    isDefaultIncludeSpec = true;
  }
  std::vector<tspath::PathPattern> validatedIncludeSpecs;
  std::vector<tspath::PathPattern> validatedIncludeSpecsBeforeSubstitution;
  std::vector<tspath::PathPattern> validatedExcludeSpecs;
  std::vector<tspath::FileSpec> validatedFilesSpec;
  std::vector<tspath::FileSpec> validatedFilesSpecBeforeSubstitution;
  // The exclude spec list is converted into a regular expression, which allows us to quickly test whether a file or
  // directory should be excluded before recursively traversing the file system.
  auto substituted = [&](const auto& specs) {
    using T = typename std::decay_t<decltype(specs)>::value_type;
    core::Slice<T> list(specs);
    return getSubstitutedStringArrayWithConfigDirTemplate(list, basePathForFileNames);
  };
  if (!includeSpecs.sliceValue.isNil()) {
    Diagnostics err;
    std::tie(validatedIncludeSpecsBeforeSubstitution, err) =
        validateSpecs(includeSpecs.sliceValue, true /*disallowTrailingRecursion*/, basePathForFileNames,
                      tsconfigToSourceFile(sourceFile), "include");
    append(errors, err);
    if (auto list = substituted(validatedIncludeSpecsBeforeSubstitution); !list.isNil()) {
      validatedIncludeSpecs = std::move(list.items());
    } else {
      validatedIncludeSpecs = validatedIncludeSpecsBeforeSubstitution;
    }
  }
  if (!excludeSpecs.sliceValue.isNil()) {
    Diagnostics err;
    std::tie(validatedExcludeSpecs, err) =
        validateSpecs(excludeSpecs.sliceValue, false /*disallowTrailingRecursion*/, basePathForFileNames,
                      tsconfigToSourceFile(sourceFile), "exclude");
    append(errors, err);
    if (auto list = substituted(validatedExcludeSpecs); !list.isNil()) {
      validatedExcludeSpecs = std::move(list.items());
    }
  }
  if (!fileSpecs.sliceValue.isNil()) {
    for (const Any& value : fileSpecs.sliceValue) {
      const std::string* spec = value.asString();
      if (spec == nullptr) {
        continue;
      }
      if (isNetworkPathValue(*spec, basePathForFileNames)) {
        errors.push_back(createDiagnosticForSpec(tsconfigToSourceFile(sourceFile), "files",
                                                 diagnostics::Network_path_0_is_not_supported, *spec));
        continue;
      }
      validatedFilesSpecBeforeSubstitution.emplace_back(*spec);
    }
    if (auto list = substituted(validatedFilesSpecBeforeSubstitution); !list.isNil()) {
      validatedFilesSpec = std::move(list.items());
    } else {
      validatedFilesSpec = validatedFilesSpecBeforeSubstitution;
    }
  }
  tspath::CaseSensitivity caseSensitivity = fs.caseSensitivity();
  std::vector<tspath::RootedFilePath> validatedFileNames(validatedFilesSpec.size());
  std::unordered_map<tspath::PathKey, tspath::FileSpec> fileSpecByPath;
  for (size_t i = 0; i < validatedFilesSpec.size(); ++i) {
    const tspath::FileSpec& spec = validatedFilesSpec[i];
    tspath::RootedFilePath fileName;
    if (spec.empty()) {
      fileName = tspath::rootedFilePathFromPath(basePathForFileNames.asPath());
    } else {
      fileName = tspath::toRootedFilePath(spec.asString(), basePathForFileNames);
    }
    validatedFileNames[i] = fileName;
    fileSpecByPath.try_emplace(caseSensitivity.pathKey(fileName.asPath()), validatedFilesSpecBeforeSubstitution[i]);
  }
  auto configFileSpecs = std::make_shared<ConfigFileSpecs>(ConfigFileSpecs{
      .filesSpecs = Any(fileSpecs.sliceValue),
      .includeSpecs = Any(includeSpecs.sliceValue),
      .excludeSpecs = Any(excludeSpecs.sliceValue),
      .validatedFilesSpec = std::move(validatedFilesSpec),
      .validatedFileNames = std::move(validatedFileNames),
      .fileSpecByPath = std::move(fileSpecByPath),
      .validatedIncludeSpecs = std::move(validatedIncludeSpecs),
      .validatedExcludeSpecs = std::move(validatedExcludeSpecs),
      .validatedFilesSpecBeforeSubstitution = std::move(validatedFilesSpecBeforeSubstitution),
      .validatedIncludeSpecsBeforeSubstitution = std::move(validatedIncludeSpecsBeforeSubstitution),
      .isDefaultIncludeSpec = isDefaultIncludeSpec,
  });
  sourceFile->configFileSpecs = configFileSpecs;

  // Content mappers. tspp does not run them: with --runExternalCode, resolving a mapper's package stops with a
  // message; without it, the mappers are validated and then dropped with an error, as tsgo does.
  ast::SourceFile* contentMapperSourceFile = tsconfigToSourceFile(parsedConfig->contentMapperSourceFile);
  std::vector<std::shared_ptr<ContentMapper>> contentMappers;
  std::unordered_map<const ContentMapper*, size_t> contentMapperIndices;
  PropOfRaw contentMappersOfRaw = getPropFromRaw("contentMappers", isObject, "object");
  for (size_t i = 0; i < contentMappersOfRaw.sliceValue.size(); ++i) {
    const Any& element = contentMappersOfRaw.sliceValue[i];
    auto [mapper, mapperErrors] = parseContentMapper(element);
    for (const DiagnosticPtr& mapperError : mapperErrors) {
      errors.push_back(setContentMapperDiagnosticLocation(mapperError, contentMapperSourceFile,
                                                          getContentMapperSyntax(contentMapperSourceFile, i, "")));
    }
    if (mapper != nullptr) {
      if (parsedConfig->options != nullptr && core::isTrue(parsedConfig->options->compilerOptions->runExternalCode)) {
        core::fatal("tspp: content mappers (--runExternalCode) are not supported");
      }
      for (const std::string& spec : mapper->include) {
        if (const diagnostics::Message* diagnostic = specToDiagnostic(spec, true, basePathForFileNames)) {
          errors.push_back(setContentMapperDiagnosticLocation(
              ast::newCompilerDiagnostic(*diagnostic, {spec}), contentMapperSourceFile,
              getContentMapperSyntax(contentMapperSourceFile, i, "include")));
        }
      }
      if (auto substitutedInclude =
              getSubstitutedStringArrayWithConfigDirTemplate(mapper->include, basePathForFileNames);
          !substitutedInclude.isNil()) {
        mapper->include = std::move(substitutedInclude);
      }
      contentMapperIndices[mapper.get()] = i;
      contentMappers.push_back(std::move(mapper));
    }
  }
  std::unordered_set<std::string> seenContentMapperExtensions;
  auto canonicalExtension = [&](std::string_view extension) { return fs.caseSensitivity().canonicalize(extension); };
  for (const auto& mapper : contentMappers) {
    size_t index = contentMapperIndices[mapper.get()];
    const AnyMap& rawMapper = **contentMappersOfRaw.sliceValue[index].asMap();
    core::Slice<std::string> validExtensions = core::Slice<std::string>::make();
    std::unordered_set<std::string> seenMapperExtensions;
    for (const std::string& ext : mapper->extensions) {
      ast::Node* extNode = getContentMapperExtensionSyntax(contentMapperSourceFile, index, ext);
      if (!rawMapper.has("extensions")) {
        extNode = getContentMapperSyntax(contentMapperSourceFile, index, "package");
      }
      std::string canonicalExt = canonicalExtension(ext);
      if (!ext.starts_with(".")) {
        errors.push_back(setContentMapperDiagnosticLocation(
            ast::newCompilerDiagnostic(diagnostics::Content_mapper_file_extension_0_must_begin_with_a, {ext}),
            contentMapperSourceFile, extNode));
      } else if (ext.find_first_of("/\\") != std::string::npos) {
        errors.push_back(setContentMapperDiagnosticLocation(
            ast::newCompilerDiagnostic(diagnostics::Content_mapper_extension_0_must_not_contain_path_separators, {ext}),
            contentMapperSourceFile, extNode));
      } else if (hasReservedSourceExtension(ext)) {
        errors.push_back(setContentMapperDiagnosticLocation(
            ast::newCompilerDiagnostic(
                diagnostics::
                    Content_mapper_file_extension_0_cannot_be_registered_because_it_ends_in_a_built_in_extension,
                {ext}),
            contentMapperSourceFile, extNode));
      } else {
        bool seenByMapper = seenMapperExtensions.contains(canonicalExt);
        bool seenByFallback = seenContentMapperExtensions.contains(canonicalExt);
        if (seenByMapper || (seenByFallback && mapper->include.isNil())) {
          errors.push_back(setContentMapperDiagnosticLocation(
              ast::newCompilerDiagnostic(
                  diagnostics::Content_mapper_file_extension_0_is_registered_by_more_than_one_content_mapper, {ext}),
              contentMapperSourceFile, extNode));
        } else {
          seenMapperExtensions.insert(canonicalExt);
          if (mapper->include.isNil()) {
            seenContentMapperExtensions.insert(canonicalExt);
          }
          validExtensions.push_back(ext);
        }
      }
    }
    mapper->extensions = validExtensions;
    // std::map iterates the output extensions in sorted order, as Go's slices.Sorted(maps.Keys(...)) does.
    for (const auto& [sourceExtension, outputExtension] : mapper->outputExtensions) {
      ast::Node* outputExtensionsNode = getContentMapperSyntax(contentMapperSourceFile, index, "outputExtensions");
      if (sourceExtension.find_first_of("/\\") != std::string::npos) {
        errors.push_back(setContentMapperDiagnosticLocation(
            ast::newCompilerDiagnostic(diagnostics::Content_mapper_extension_0_must_not_contain_path_separators,
                                       {sourceExtension}),
            contentMapperSourceFile, outputExtensionsNode));
      } else if (!isValidContentMapperExtension(sourceExtension)) {
        errors.push_back(setContentMapperDiagnosticLocation(
            ast::newCompilerDiagnostic(
                diagnostics::Content_mapper_output_extension_0_must_be_non_empty_and_begin_with_a, {sourceExtension}),
            contentMapperSourceFile, outputExtensionsNode));
      }
      if (outputExtension.find_first_of("/\\") != std::string::npos) {
        errors.push_back(setContentMapperDiagnosticLocation(
            ast::newCompilerDiagnostic(diagnostics::Content_mapper_extension_0_must_not_contain_path_separators,
                                       {outputExtension}),
            contentMapperSourceFile, outputExtensionsNode));
      } else if (!isValidContentMapperExtension(outputExtension)) {
        errors.push_back(setContentMapperDiagnosticLocation(
            ast::newCompilerDiagnostic(
                diagnostics::Content_mapper_output_extension_0_must_be_non_empty_and_begin_with_a, {outputExtension}),
            contentMapperSourceFile, outputExtensionsNode));
      }
      if (rawMapper.has("outputExtensions") &&
          std::none_of(validExtensions.begin(), validExtensions.end(), [&](const std::string& extension) {
            return canonicalExtension(extension) == canonicalExtension(sourceExtension);
          })) {
        errors.push_back(setContentMapperDiagnosticLocation(
            ast::newCompilerDiagnostic(
                diagnostics::Content_mapper_output_extension_mapping_source_0_is_not_registered_by_this_content_mapper,
                {sourceExtension}),
            contentMapperSourceFile, outputExtensionsNode));
      }
    }
  }
  if (!contentMappers.empty()) {
    // Without the flag the mappers are not trusted to run, so drop them entirely: their extensions are not
    // registered and their files are not intercepted (they are treated as unknown foreign files).
    errors.push_back(setContentMapperDiagnosticLocation(
        ast::newCompilerDiagnostic(
            diagnostics::Content_mappers_require_the_runExternalCode_command_line_flag_to_be_enabled),
        contentMapperSourceFile, getContentMappersKeySyntax(contentMapperSourceFile)));
  }

  auto getFileNames = [&](const tspath::RootedDirectoryPath& basePathForFiles) {
    auto [fileNames, literalFileNamesLen] =
        getFileNamesFromConfigSpecs(*configFileSpecs, basePathForFiles, *parsedConfig->options->compilerOptions, fs);
    if (shouldReportNoInputFiles(fileNames, canJsonReportNoInputFiles(*rawConfig), resolutionStack)) {
      errors.push_back(ast::newCompilerDiagnostic(
          diagnostics::No_inputs_were_found_in_config_file_0_Specified_include_paths_were_1_and_exclude_paths_were_2,
          {configFileName.asString(), stringifySpecs(configFileSpecs->includeSpecs),
           stringifySpecs(configFileSpecs->excludeSpecs)}));
    }
    return std::pair(std::move(fileNames), literalFileNamesLen);
  };

  auto getProjectReferences = [&](const tspath::RootedDirectoryPath& basePathForReferences) {
    core::Slice<std::shared_ptr<core::ProjectReference>> projectReferences;
    PropOfRaw newReferencesOfRaw = getPropFromRaw("references", isObject, "object");
    if (!newReferencesOfRaw.sliceValue.isNil()) {
      projectReferences = core::Slice<std::shared_ptr<core::ProjectReference>>::make();
      for (size_t index = 0; index < newReferencesOfRaw.sliceValue.size(); ++index) {
        std::optional<ProjectReferenceParseResult> ref = parseProjectReference(newReferencesOfRaw.sliceValue[index]);
        if (!ref.has_value()) {
          continue;
        }
        if (!ref->hasPath || !ref->pathValid) {
          errors.push_back(createDiagnosticAtProjectReferenceProperty(
              sourceFile, index, "path", diagnostics::Compiler_option_0_requires_a_value_of_type_1,
              {"reference.path", "string"}));
          continue;
        }
        if (ref->path.empty()) {
          errors.push_back(createDiagnosticAtProjectReferenceProperty(
              sourceFile, index, "path", diagnostics::Compiler_option_0_cannot_be_given_an_empty_string,
              {"reference.path"}));
          continue;
        }
        if (isNetworkPathValue(ref->path, basePathForReferences)) {
          errors.push_back(createDiagnosticAtProjectReferenceProperty(
              sourceFile, index, "path", diagnostics::Network_path_0_is_not_supported, {ref->path}));
          continue;
        }
        if (ref->hasCircular && !ref->circularValid) {
          errors.push_back(createDiagnosticAtProjectReferenceProperty(
              sourceFile, index, "circular", diagnostics::Compiler_option_0_requires_a_value_of_type_1,
              {"reference.circular", "boolean"}));
        }
        projectReferences.push_back(std::make_shared<core::ProjectReference>(core::ProjectReference{
            .path = tspath::toRootedPath(ref->path, basePathForReferences),
            .originalPath = ref->path,
            .circular = ref->reference.circular,
        }));
      }
    }
    return projectReferences;
  };

  auto [fileNames, literalFileNamesLen] = getFileNames(basePathForFileNames);
  std::optional<bool> compileOnSave = false;
  if (const AnyMapPtr* raw = parsedConfig->raw.asMap()) {
    if (const Any* compileOnSaveValue = (*raw)->get("compileOnSave");
        const bool* value = compileOnSaveValue == nullptr ? nullptr : compileOnSaveValue->asBool()) {
      compileOnSave = *value;
    }
  }
  auto parsedOptions = std::make_shared<ParsedOptions>();
  parsedOptions->compilerOptions = parsedConfig->options->compilerOptions;
  parsedOptions->typeAcquisition = parsedConfig->typeAcquisition;
  parsedOptions->fileNames = std::move(fileNames);
  parsedOptions->projectReferences = getProjectReferences(basePathForFileNames);
  auto result = std::make_shared<ParsedCommandLine>();
  result->parsedConfig = std::move(parsedOptions);
  result->configFile = sourceFile;
  result->raw = parsedConfig->raw;
  result->errors = std::move(errors);
  result->compileOnSave = compileOnSave;
  result->configFileSpecs_ = std::move(configFileSpecs);
  result->baseDirectory_ = basePathForFileNames;
  result->caseSensitivity_ = fs.caseSensitivity();
  result->literalFileNamesLen_ = literalFileNamesLen;
  return result;
}

const diagnostics::Message* specToDiagnostic(std::string_view spec, bool disallowTrailingRecursion,
                                             const tspath::RootedDirectoryPath& basePath);

std::pair<std::vector<tspath::PathPattern>, Diagnostics> validateSpecs(const core::Slice<Any>& specs,
                                                                       bool disallowTrailingRecursion,
                                                                       const tspath::RootedDirectoryPath& basePath,
                                                                       ast::SourceFile* jsonSourceFile,
                                                                       std::string_view specKey) {
  Diagnostics errors;
  std::vector<tspath::PathPattern> finalSpecs;
  for (const Any& value : specs) {
    const std::string* spec = value.asString();
    if (spec == nullptr) {
      continue;
    }
    if (const diagnostics::Message* diag = specToDiagnostic(*spec, disallowTrailingRecursion, basePath)) {
      errors.push_back(createDiagnosticForSpec(jsonSourceFile, specKey, *diag, *spec));
    } else {
      finalSpecs.emplace_back(*spec);
    }
  }
  return {std::move(finalSpecs), std::move(errors)};
}

bool invalidTrailingRecursion(std::string_view spec);
bool invalidDotDotAfterRecursiveWildcard(std::string_view s);

const diagnostics::Message* specToDiagnostic(std::string_view spec, bool disallowTrailingRecursion,
                                             const tspath::RootedDirectoryPath& basePath) {
  // `?` is a wildcard in specs, so only UNC and device roots can name a network path; a `/??/` spec matches local
  // directories.
  if (tspath::getNormalizedAbsolutePath(spec, basePath).starts_with("//")) {
    return &diagnostics::Network_path_0_is_not_supported;
  }
  if (disallowTrailingRecursion && invalidTrailingRecursion(spec)) {
    return &diagnostics::File_specification_cannot_end_in_a_recursive_directory_wildcard_Asterisk_Asterisk_Colon_0;
  }
  if (invalidDotDotAfterRecursiveWildcard(spec)) {
    return &diagnostics::
        File_specification_cannot_contain_a_parent_directory_that_appears_after_a_recursive_directory_wildcard_Asterisk_Asterisk_Colon_0;
  }
  return nullptr;
}

bool invalidTrailingRecursion(std::string_view spec) {
  // Matches **, /**, **/, and /**/, but not a**b. Strip optional trailing slash, then check if it ends with /** or is
  // just **
  std::string_view s = spec;
  if (s.ends_with('/')) {
    s.remove_suffix(1);
  }
  return s == "**" || s.ends_with("/**");
}

bool invalidDotDotAfterRecursiveWildcard(std::string_view s) {
  // We used to use the regex /(^|\/)\*\*\/(.*\/)?\.\.($|\/)/ to check for this case, but in v8, that has polynomial
  // performance because the recursive wildcard match - **/ - can be matched in many arbitrary positions when multiple
  // are present, resulting in bad backtracking (and we don't care which is matched - just that some /.. segment comes
  // after some **/ segment).
  int64_t wildcardIndex;
  if (s.starts_with("**/")) {
    wildcardIndex = 0;
  } else {
    size_t at = s.find("/**/");
    wildcardIndex = at == std::string_view::npos ? -1 : static_cast<int64_t>(at);
  }
  if (wildcardIndex == -1) {
    return false;
  }
  int64_t lastDotIndex;
  if (s.ends_with("/..")) {
    lastDotIndex = static_cast<int64_t>(s.size());
  } else {
    size_t at = s.rfind("/../");
    lastDotIndex = at == std::string_view::npos ? -1 : static_cast<int64_t>(at);
  }
  return lastDotIndex > wildcardIndex;
}

}  // namespace

ast::Node* getTsConfigPropArrayElementValue(ast::SourceFile* tsConfigSourceFile, std::string_view propKey,
                                            std::string_view elementValue) {
  return forEachTsConfigPropArray(tsConfigSourceFile, propKey,
                                  getCallbackForFindingPropertyAssignmentByValue(std::string(elementValue)));
}

DiagnosticPtr createDiagnosticAtReferenceSyntax(const ParsedCommandLine& config, size_t index,
                                                const diagnostics::Message& message, std::vector<std::string> args) {
  if (config.configFile == nullptr) {
    return nullptr;
  }
  return forEachTsConfigPropArray(config.configFile->sourceFile.get(), "references", [&](ast::Node* property) {
    ast::Node* initializer = property->asPropertyAssignment()->initializer;
    if (ast::isArrayLiteralExpression(initializer)) {
      std::span<ast::Node* const> value = initializer->elements();
      if (value.size() > index) {
        return createDiagnosticForNodeInSourceFile(config.configFile->sourceFile.get(), value[index], message,
                                                   std::move(args));
      }
    }
    return DiagnosticPtr();
  });
}

namespace {

DiagnosticPtr createDiagnosticForSpec(ast::SourceFile* jsonSourceFile, std::string_view specKey,
                                      const diagnostics::Message& message, const std::string& spec) {
  ast::Node* node = getTsConfigPropArrayElementValue(jsonSourceFile, specKey, spec);
  return createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(jsonSourceFile, node, message, {spec});
}

DiagnosticPtr createDiagnosticAtProjectReferenceProperty(const TsConfigSourceFilePtr& sourceFile, size_t index,
                                                         std::string_view propertyName,
                                                         const diagnostics::Message& message,
                                                         std::vector<std::string> args) {
  ast::Node* node = nullptr;
  if (sourceFile != nullptr) {
    node = forEachTsConfigPropArray(sourceFile->sourceFile.get(), "references", [&](ast::Node* property) -> ast::Node* {
      ast::Node* initializer = propertyInitializer(property);
      if (ast::isArrayLiteralExpression(initializer)) {
        std::span<ast::Node* const> elements = initializer->elements();
        if (elements.size() > index && ast::isObjectLiteralExpression(elements[index])) {
          for (ast::Node* element : elements[index]->asObjectLiteralExpression()->properties->nodes) {
            if (!ast::isPropertyAssignment(element)) {
              continue;
            }
            if (std::string name; ast::tryGetTextOfPropertyName(element->name(), name) && name == propertyName) {
              if (ast::Node* propertyNode = propertyInitializer(element)) {
                return propertyNode;
              }
              break;
            }
          }
          return elements[index];
        }
      }
      return nullptr;
    });
  }
  return createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(tsconfigToSourceFile(sourceFile), node, message,
                                                                 std::move(args));
}

}  // namespace

std::function<ast::Node*(ast::Node*)> getCallbackForFindingPropertyAssignmentByValue(std::string value) {
  return [value = std::move(value)](ast::Node* property) -> ast::Node* {
    ast::Node* initializer = property->asPropertyAssignment()->initializer;
    if (ast::isArrayLiteralExpression(initializer)) {
      for (ast::Node* element : initializer->elements()) {
        if (ast::isStringLiteral(element) && element->text() == value) {
          return element;
        }
      }
    }
    return nullptr;
  };
}

ast::Node* getOptionsSyntaxByArrayElementValue(ast::Node* objectLiteral, std::string_view propKey,
                                               std::string_view elementValue) {
  return forEachPropertyAssignment(objectLiteral, propKey,
                                   getCallbackForFindingPropertyAssignmentByValue(std::string(elementValue)));
}

namespace {

// getContentMapperSyntax returns the tsconfig JSON node to attribute a diagnostic about the content mapper at index to:
// the value of subKey within that mapper's object (when subKey is non-empty), falling back to the mapper element, then
// to the "contentMappers" array. An index outside the array yields the array itself. Returns nil when there is no
// source file (JSON API).
ast::Node* getContentMapperSyntax(ast::SourceFile* sourceFile, size_t index, std::string_view subKey) {
  if (sourceFile == nullptr) {
    return nullptr;
  }
  return forEachTsConfigPropArray(sourceFile, "contentMappers", [&](ast::Node* property) -> ast::Node* {
    ast::Node* initializer = propertyInitializer(property);
    if (!ast::isArrayLiteralExpression(initializer)) {
      return initializer;
    }
    std::span<ast::Node* const> elements = initializer->elements();
    if (index >= elements.size()) {
      return initializer;
    }
    ast::Node* element = elements[index];
    if (!subKey.empty() && ast::isObjectLiteralExpression(element)) {
      for (ast::Node* member : element->asObjectLiteralExpression()->properties->nodes) {
        if (!ast::isPropertyAssignment(member)) {
          continue;
        }
        if (std::string name; ast::tryGetTextOfPropertyName(member->name(), name) && name == subKey) {
          if (ast::Node* node = propertyInitializer(member)) {
            return node;
          }
          break;
        }
      }
    }
    return element;
  });
}

// getContentMappersKeySyntax returns the "contentMappers" property key node, used to attribute a diagnostic about the
// setting as a whole rather than a specific mapper.
ast::Node* getContentMappersKeySyntax(ast::SourceFile* sourceFile) {
  if (sourceFile == nullptr) {
    return nullptr;
  }
  return forEachTsConfigPropArray(sourceFile, "contentMappers",
                                  [](ast::Node* property) -> ast::Node* { return propertyName(property); });
}

// getContentMapperExtensionSyntax returns the node for a specific extension string within the content mapper at index,
// falling back to the "extensions" array or the mapper element.
ast::Node* getContentMapperExtensionSyntax(ast::SourceFile* sourceFile, size_t index, std::string_view ext) {
  ast::Node* node = getContentMapperSyntax(sourceFile, index, "extensions");
  if (node != nullptr && ast::isArrayLiteralExpression(node)) {
    for (ast::Node* element : node->elements()) {
      if (ast::isStringLiteral(element) && element->text() == ext) {
        return element;
      }
    }
  }
  return node;
}

// setContentMapperDiagnosticLocation attaches a source location to a content mapper diagnostic when a tsconfig source
// file and node are available (the jsonSourceFile API), leaving it as a location-less compiler diagnostic otherwise
// (the JSON API).
DiagnosticPtr setContentMapperDiagnosticLocation(DiagnosticPtr diagnostic, ast::SourceFile* sourceFile,
                                                 ast::Node* node) {
  if (sourceFile != nullptr && node != nullptr) {
    diagnostic->setFile(sourceFile);
    diagnostic->setLocation(core::TextRange(scanner::skipTrivia(sourceFile->text, node->pos()), node->end()));
  }
  return diagnostic;
}

// extensionSiblings computes keys of files that differ from file only by extension.
struct ExtensionSiblings {
  tspath::RootedFilePath file;
  tspath::PathKey key;
  std::string ext;
  // keyMapper is set when sibling keys cannot be derived from the file's key.
  std::function<tspath::PathKey(const tspath::RootedFilePath&)> keyMapper;

  tspath::PathKey siblingKey(std::string_view newExt) const {
    if (keyMapper) {
      return keyMapper(file.changeExtension(newExt));
    }
    // Go PathKey.ReplaceCanonicalExtension.
    const std::string& p = key.asString();
    TSPP_ASSERT(p.ends_with(ext) && ext.size() != p.size(), "path key must end with the extension being replaced");
    return tspath::PathKey(p.substr(0, p.size() - ext.size()) + std::string(newExt));
  }
};

ExtensionSiblings newExtensionSiblings(const tspath::RootedFilePath& file, const tspath::PathKey& key,
                                       std::function<tspath::PathKey(const tspath::RootedFilePath&)> keyMapper) {
  std::string_view ext = file.extension();
  if (ext.empty() || tspath::isEncodedDynamicFileName(file.asString()) || !key.asString().ends_with(ext)) {
    return {.file = file, .keyMapper = std::move(keyMapper)};
  }
  return {.file = file, .key = key, .ext = std::string(ext)};
}

// hasFileWithHigherPriorityExtension determines whether a literal or wildcard file has already been included that has
// a higher extension priority.
template <class HasFile>
bool hasFileWithHigherPriorityExtension(const ExtensionSiblings& siblings, const tspath::ExtensionGroups& extensions,
                                        HasFile&& hasFile) {
  const tspath::RootedFilePath& file = siblings.file;
  for (const auto& group : extensions) {
    if (!file.extensionIsOneOf(group)) {
      continue;
    }
    for (std::string_view ext : group) {
      // d.ts files match with .ts extension and with case sensitive sorting the file order for same files with ts tsx
      // and dts extension is d.ts, .ts, .tsx in that order so we need to handle tsx and dts of same same name case
      // here and in remove files with same extensions So dont match .d.ts files with .ts extension
      if (file.extensionIs(ext) && (ext != tspath::extensionTs || !file.extensionIs(tspath::extensionDts))) {
        return false;
      }
      if (hasFile(siblings.siblingKey(ext))) {
        if (ext == tspath::extensionDts &&
            (file.extensionIs(tspath::extensionJs) || file.extensionIs(tspath::extensionJsx))) {
          // LEGACY BEHAVIOR: An off-by-one bug somewhere in the extension priority system for wildcard module loading
          // allowed declaration files to be loaded alongside their js(x) counterparts. We regard this as generally
          // undesirable, but retain the behavior to prevent breakage.
          continue;
        }
        return true;
      }
    }
  }
  return false;
}

using FileMap = collections::OrderedMap<tspath::PathKey, tspath::RootedFilePath>;

// Removes files included via wildcard expansion with a lower extension priority that have already been included.
void removeWildcardFilesWithLowerPriorityExtension(const ExtensionSiblings& siblings, FileMap& wildcardFiles,
                                                   const tspath::ExtensionGroups& extensions) {
  const tspath::RootedFilePath& file = siblings.file;
  for (auto group = extensions.rbegin(); group != extensions.rend(); ++group) {
    if (!file.extensionIsOneOf(*group)) {
      continue;
    }
    for (auto ext = group->rbegin(); ext != group->rend(); ++ext) {
      if (file.extensionIs(*ext)) {
        return;
      }
      wildcardFiles.erase(siblings.siblingKey(*ext));
    }
  }
}

// getFileNamesFromConfigSpecs gets the file names from the provided config file specs that contain, files, include,
// exclude and other properties needed to resolve the file names
std::pair<std::vector<tspath::RootedFilePath>, int> getFileNamesFromConfigSpecs(
    const ConfigFileSpecs& configFileSpecs, const tspath::RootedDirectoryPath& basePath,
    const core::CompilerOptions& options, vfs::FS& host) {
  auto keyMapper = [&host](const tspath::RootedFilePath& fileName) {
    return host.caseSensitivity().pathKey(fileName.asPath());
  };
  // Literal file names (provided via the "files" array in tsconfig.json) are stored in a file map with a possibly case
  // insensitive key. We use this map later when when including wildcard paths.
  FileMap literalFileMap;
  // Wildcard paths (provided via the "includes" array in tsconfig.json) are stored in a file map with a possibly case
  // insensitive key. We use this map to store paths matched via wildcard, and to handle extension priority.
  FileMap wildcardFileMap;
  // Wildcard paths of json files (provided via the "includes" array in tsconfig.json) are stored in a file map with a
  // possibly case insensitive key. We use this map to store paths matched via wildcard of *.json kind
  FileMap wildCardJsonFileMap;
  const auto& validatedFilesSpec = configFileSpecs.validatedFilesSpec;
  const auto& validatedFileNames = configFileSpecs.validatedFileNames;
  const auto& validatedIncludeSpecs = configFileSpecs.validatedIncludeSpecs;
  const auto& validatedExcludeSpecs = configFileSpecs.validatedExcludeSpecs;
  // Rather than re-query this for each file and filespec, we query the supported extensions once and store it on the
  // expansion context.
  const tspath::ExtensionGroups& supportedExtensions = getSupportedExtensions(options);
  const tspath::ExtensionGroups& supportedExtensionsWithJsonIfResolveJsonModule =
      getSupportedExtensionsWithJsonIfResolveJsonModule(&options, supportedExtensions);
  // Literal files are always included verbatim. An "include" or "exclude" specification cannot remove a literal file.
  for (size_t i = 0; i < validatedFilesSpec.size(); ++i) {
    literalFileMap.set(keyMapper(validatedFileNames[i]), validatedFileNames[i]);
  }
  auto hasFile = [&](const tspath::PathKey& key) { return literalFileMap.has(key) || wildcardFileMap.has(key); };
  std::unique_ptr<vfs::vfsmatch::SpecMatcher> jsonOnlyIncludeMatchers;
  bool jsonOnlyIncludeMatchersComputed = false;
  if (!validatedIncludeSpecs.empty()) {
    std::vector<std::string_view> extensions;
    for (const auto& group : supportedExtensionsWithJsonIfResolveJsonModule) {
      extensions.insert(extensions.end(), group.begin(), group.end());
    }
    std::vector<std::string> excludes;
    for (const tspath::PathPattern& exclude : validatedExcludeSpecs) {
      excludes.push_back(exclude.asString());
    }
    std::vector<std::string> includes;
    for (const tspath::PathPattern& include : validatedIncludeSpecs) {
      includes.push_back(include.asString());
    }
    std::vector<tspath::RootedFilePath> files =
        vfs::vfsmatch::readDirectory(host, basePath, extensions, excludes, includes, vfs::vfsmatch::unlimitedDepth,
                                     core::isTrue(options.singleThreaded));
    for (const tspath::RootedFilePath& file : files) {
      if (file.extensionIs(tspath::extensionJson)) {
        if (!jsonOnlyIncludeMatchersComputed) {
          jsonOnlyIncludeMatchersComputed = true;
          std::vector<std::string> jsonIncludes;
          for (const tspath::PathPattern& include : validatedIncludeSpecs) {
            if (include.asString().ends_with(tspath::extensionJson)) {
              jsonIncludes.push_back(include.asString());
            }
          }
          jsonOnlyIncludeMatchers = vfs::vfsmatch::newSpecMatcher(jsonIncludes, basePath, vfs::vfsmatch::Usage::Files,
                                                                  host.caseSensitivity());
        }
        int includeIndex = -1;
        if (jsonOnlyIncludeMatchers != nullptr) {
          includeIndex = jsonOnlyIncludeMatchers->matchFileNameIndex(file);
        }
        if (includeIndex != -1) {
          tspath::PathKey key = keyMapper(file);
          if (!literalFileMap.has(key) && !wildCardJsonFileMap.has(key)) {
            wildCardJsonFileMap.set(key, file);
          }
        }
        continue;
      }
      // If we have already included a literal or wildcard path with a higher priority extension, we should skip this
      // file.
      //
      // This handles cases where we may encounter both <file>.ts and <file>.d.ts (or <file>.js if "allowJs" is
      // enabled) in the same directory when they are compilation outputs.
      tspath::PathKey key = keyMapper(file);
      ExtensionSiblings siblings = newExtensionSiblings(file, key, keyMapper);
      if (hasFileWithHigherPriorityExtension(siblings, supportedExtensions, hasFile)) {
        continue;
      }
      // We may have included a wildcard path with a lower priority extension due to the user-defined order of entries
      // in the "include" array. If there is a lower priority extension in the same directory, we should remove it.
      removeWildcardFilesWithLowerPriorityExtension(siblings, wildcardFileMap, supportedExtensions);
      if (!literalFileMap.has(key) && !wildcardFileMap.has(key)) {
        wildcardFileMap.set(key, file);
      }
    }
  }
  std::vector<tspath::RootedFilePath> files;
  files.reserve(literalFileMap.size() + wildcardFileMap.size() + wildCardJsonFileMap.size());
  for (const FileMap* map : {&literalFileMap, &wildcardFileMap, &wildCardJsonFileMap}) {
    for (const tspath::PathKey& key : map->keys()) {
      files.push_back(map->valueAt(key));
    }
  }
  return {std::move(files), static_cast<int>(literalFileMap.size())};
}

}  // namespace

const tspath::ExtensionGroups& getSupportedExtensions(const core::CompilerOptions& compilerOptions) {
  bool needJSExtensions = core::getAllowJS(compilerOptions);
  if (needJSExtensions) {
    return tspath::allSupportedExtensions;
  }
  return tspath::supportedTSExtensions;
}

const tspath::ExtensionGroups& getSupportedExtensionsWithJsonIfResolveJsonModule(
    const core::CompilerOptions* compilerOptions, const tspath::ExtensionGroups& supportedExtensions) {
  if (compilerOptions == nullptr || !core::getResolveJsonModule(*compilerOptions)) {
    return supportedExtensions;
  }
  if (&supportedExtensions == &tspath::allSupportedExtensions) {
    return tspath::allSupportedExtensionsWithJson;
  }
  if (&supportedExtensions == &tspath::supportedTSExtensions) {
    return tspath::supportedTSExtensionsWithJson;
  }
  core::fatal("tspp: extra supported extensions arrive with content mappers");
}

ParsedCommandLinePtr parseJsonSourceFileConfigFileContent(
    const TsConfigSourceFilePtr& sourceFile, ParseConfigHost& host, const tspath::RootedDirectoryPath& basePath,
    const core::CompilerOptions* existingOptions, const AnyMapPtr& existingOptionsRaw,
    std::vector<tspath::PathKey> resolutionStack, ExtendedConfigCache* extendedConfigCache) {
  return parseJsonConfigFileContentWorker(sourceFile, host, basePath, existingOptions, existingOptionsRaw,
                                          sourceFile->sourceFile->fileName(), std::move(resolutionStack),
                                          extendedConfigCache);
}

std::pair<ParsedCommandLinePtr, Diagnostics> getParsedCommandLineOfConfigFilePath(
    const tspath::RootedFilePath& configFileName, const tspath::PathKey& path, const core::CompilerOptions* options,
    const AnyMapPtr& optionsRaw, ParseConfigHost& host, ExtendedConfigCache* extendedConfigCache) {
  auto [configFileText, errors] = tryReadFile(configFileName, &host.fs(), {});
  if (!errors.empty()) {
    // these are unrecoverable errors--exit to report them as diagnostics
    return {nullptr, std::move(errors)};
  }
  TsConfigSourceFilePtr tsConfigSourceFile = newTsconfigSourceFileFromFilePath(
      configFileName, path, std::make_shared<const std::string>(std::move(configFileText)));
  return {parseJsonSourceFileConfigFileContent(tsConfigSourceFile, host, configFileName.directory(), options,
                                               optionsRaw, {}, extendedConfigCache),
          {}};
}

}  // namespace tspp::tsoptions
