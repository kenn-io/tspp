// Port of tsc/internal/tsoptions/showconfig.go, and the JSON encoding of its TSConfig that execute/tsc.go's
// showConfig writes with json.MarshalIndentWrite(w, tsConfig, "", "    ").

#include <functional>

#include "core/compileroptions.hpp"
#include "gostd/json.hpp"
#include "tsoptions/tsoptions.hpp"

namespace tspp::tsoptions {

namespace {

// Go core.Map(patterns, tspath.PathPattern.AsString). Validated spec lists are nil or non-empty.
core::Slice<std::string> patternStrings(const std::vector<tspath::PathPattern>& patterns) {
  core::Slice<std::string> result;
  for (const tspath::PathPattern& pattern : patterns) {
    result.push_back(pattern.asString());
  }
  return result;
}

// impliedOption describes a compiler option whose effective value can be derived from other options. This mirrors
// TypeScript's computedOptions concept used in convertToTSConfig.
struct ImpliedOption {
  // name is the Go struct field name of the CompilerOptions field (e.g., "Module").
  std::string_view name;
  // dependencies lists the Go struct field names that this option depends on.
  std::vector<std::string_view> dependencies;
  // compute returns the effective value of this option given compiler options.
  std::function<Any(const core::CompilerOptions&)> compute;
};

// impliedOptions lists the compiler options that may be implied by other options, mirroring TypeScript's
// computedOptions used in convertToTSConfig. Each compute function delegates directly to an existing
// core.CompilerOptions getter.
const std::vector<ImpliedOption>& impliedOptions() {
  static const std::vector<ImpliedOption> options = {
      {"Module", {"Target"}, [](const auto& o) { return Any(core::getEmitModuleKind(o)); }},
      {"ModuleResolution", {"Module", "Target"}, [](const auto& o) { return Any(core::getModuleResolutionKind(o)); }},
      {"ModuleDetection", {"Module", "Target"}, [](const auto& o) { return Any(core::getEmitModuleDetectionKind(o)); }},
      {"IsolatedModules", {"VerbatimModuleSyntax"}, [](const auto& o) { return Any(core::getIsolatedModules(o)); }},
      {"PreserveConstEnums",
       {"IsolatedModules", "VerbatimModuleSyntax"},
       [](const auto& o) { return Any(core::shouldPreserveConstEnums(o)); }},
      {"Declaration", {"Composite"}, [](const auto& o) { return Any(core::getEmitDeclarations(o)); }},
      {"DeclarationMap",
       {"Declaration", "Composite"},
       [](const auto& o) { return Any(core::getAreDeclarationMapsEnabled(o)); }},
      {"Incremental", {"Composite"}, [](const auto& o) { return Any(core::isIncremental(o)); }},
      {"UseDefineForClassFields",
       {"Target", "Module"},
       [](const auto& o) { return Any(core::getUseDefineForClassFields(o)); }},
      {"ResolvePackageJsonExports",
       {"ModuleResolution", "Module", "Target"},
       [](const auto& o) { return Any(core::getResolvePackageJsonExports(o)); }},
      {"ResolvePackageJsonImports",
       {"ModuleResolution", "ResolvePackageJsonExports", "Module", "Target"},
       [](const auto& o) { return Any(core::getResolvePackageJsonImports(o)); }},
      {"ResolveJsonModule",
       {"ModuleResolution", "Module", "Target"},
       [](const auto& o) { return Any(core::getResolveJsonModule(o)); }},
      {"AllowJs", {"CheckJs"}, [](const auto& o) { return Any(core::getAllowJS(o)); }},
      {"AllowImportingTsExtensions",
       {"RewriteRelativeImportExtensions"},
       [](const auto& o) { return Any(core::getAllowImportingTsExtensions(o)); }},
  };
  return options;
}

// filterSameAsDefaultInclude returns nil if specs is the default include spec ["**/*"]
core::Slice<std::string> filterSameAsDefaultInclude(core::Slice<std::string> specs) {
  if (specs.empty()) {
    return {};
  }
  if (specs.size() == 1 && specs[0] == "**/*") {
    return {};
  }
  return specs;
}

void addImpliedOptions(AnyMap& optionMap, const core::CompilerOptions& options);

}  // namespace

TSConfig convertToTSConfig(const ParsedCommandLine& configParseResult, tspath::RootedFilePath configFileName) {
  if (configFileName.empty()) {
    configFileName = configParseResult.baseDirectory().resolveFile("tsconfig.json");
  }
  tspath::CaseSensitivity caseSensitivity = configParseResult.caseSensitivity();

  // Build the list of all resolved files as relative paths from the config file.
  core::Slice<std::string> files;
  for (const tspath::RootedFilePath& f : configParseResult.fileNames()) {
    if (tspath::RelativePath relativePath; caseSensitivity.relativePathFromFile(configFileName, f, relativePath)) {
      files.push_back(relativePath.asModuleSpecifier().asString());
    } else {
      files.push_back(f.asString());
    }
  }

  // Serialize compiler options
  AnyMapPtr optionMap = serializeCompilerOptions(*configParseResult.compilerOptions(), configFileName, caseSensitivity);
  for (const char* name : {"showConfig", "configFile", "configFilePath", "help", "init", "listFilesOnly",
                           "listEmittedFiles", "project", "build", "version"}) {
    optionMap->erase(name);
  }

  // Add implied compiler options (options that are derived from explicitly set options, such as moduleResolution
  // implied by module, or useDefineForClassFields implied by target). This mirrors TypeScript's convertToTSConfig
  // computedOptions logic.
  addImpliedOptions(*optionMap, *configParseResult.compilerOptions());

  TSConfig config;
  config.compilerOptions = optionMap;

  // Add references
  if (const auto& refs = configParseResult.projectReferences(); !refs.empty()) {
    core::Slice<Any> references;
    for (const auto& r : refs) {
      AnyMapPtr ref = std::make_shared<AnyMap>();
      ref->set("path", Any(r->originalPath));
      if (r->circular) {
        ref->set("circular", Any(true));
      }
      references.push_back(Any(ref));
    }
    config.references = std::move(references);
  }

  // Add files
  if (!files.empty()) {
    config.files = std::move(files);
  }

  // Add include/exclude from configFileSpecs
  if (const ConfigFileSpecs* specs = configParseResult.getConfigFileSpecs()) {
    core::Slice<std::string> include = filterSameAsDefaultInclude(patternStrings(specs->validatedIncludeSpecs));
    if (!include.empty()) {
      config.include = std::move(include);
    }
    config.exclude = patternStrings(specs->validatedExcludeSpecs);
  }

  // Add compileOnSave
  if (configParseResult.compileOnSave.has_value() && *configParseResult.compileOnSave) {
    config.compileOnSave = true;
  }
  return config;
}

namespace {

// getNameOfCompilerOptionValue returns the string key for a given enum value by searching the option's enum map.
std::string getNameOfCompilerOptionValue(const Any& value, const AnyMap& enumMap) {
  for (const std::string& k : enumMap.keys()) {
    if (enumMap.valueAt(k) == value) {
      return k;
    }
  }
  return "";
}

}  // namespace

std::string serializeCompilerOptionPath(const tspath::RootedPath& value, const tspath::RootedFilePath& configFilePath,
                                        tspath::CaseSensitivity caseSensitivity) {
  if (tspath::RelativePath relativePath;
      caseSensitivity.relativePathFromFileToPath(configFilePath, value, relativePath)) {
    return relativePath.asModuleSpecifier().asString();
  }
  return value.asString();
}

core::Slice<std::string> serializeCompilerOptionEnumList(const core::Slice<std::string>& values,
                                                         const AnyMap& enumMap) {
  auto result = core::Slice<std::string>::make(values.size());
  for (size_t i = 0; i < values.size(); ++i) {
    if (std::string name = getNameOfCompilerOptionValue(Any(values[i]), enumMap); !name.empty()) {
      result[i] = std::move(name);
    } else {
      result[i] = values[i];
    }
  }
  return result;
}

namespace {

// anyDependencyProvided returns true if any of the given dependency names (using Go field names like "Target")
// corresponds to an option in the provided set.
bool anyDependencyProvided(const std::vector<std::string_view>& dependencies,
                           const std::unordered_set<std::string>& provided) {
  for (std::string_view dep : dependencies) {
    const CommandLineOption* depDecl = commandLineCompilerOptionsMap().get(dep);
    if (depDecl != nullptr && provided.contains(std::string(depDecl->name))) {
      return true;
    }
  }
  return false;
}

// serializeImpliedOptionValue converts a computed implied option value to its serializable form. For enum options, it
// converts numeric values to their string names. For boolean options, it returns the bool directly.
Any serializeImpliedOptionValue(const CommandLineOption* optionDecl, const Any& value) {
  if (value.isNil()) {
    return Any();
  }
  if (optionDecl->enumMap() != nullptr) {
    std::string s = serializeCompilerOptionEnum(value);
    if (!s.empty()) {
      return Any(std::move(s));
    }
    return Any();
  }
  if (const bool* v = value.asBool()) {
    return Any(*v);
  }
  if (const core::Tristate* v = value.asTristate()) {
    if (core::isTrue(*v)) {
      return Any(true);
    }
    if (core::isFalse(*v)) {
      return Any(false);
    }
    return Any();
  }
  return value;
}

// addImpliedOptions adds compiler options that are implied by other explicitly-set options, mirroring TypeScript's
// convertToTSConfig behavior for computedOptions. For example, when module: nodenext is set, moduleResolution:
// nodenext is implied.
void addImpliedOptions(AnyMap& optionMap, const core::CompilerOptions& options) {
  // Build the set of explicitly provided option JSON names (e.g., "module", "target").
  std::unordered_set<std::string> provided(optionMap.keys().begin(), optionMap.keys().end());
  core::CompilerOptions defaultOpts;
  for (const ImpliedOption& entry : impliedOptions()) {
    // Get the option declaration for this implied option (using case-insensitive lookup).
    const CommandLineOption* optionDecl = commandLineCompilerOptionsMap().get(entry.name);
    if (optionDecl == nullptr) {
      continue;
    }
    // Skip if this option is already explicitly provided.
    if (provided.contains(std::string(optionDecl->name))) {
      continue;
    }
    // Check if any direct dependency is in the provided set. This mirrors TypeScript's optionDependsOn check.
    if (!anyDependencyProvided(entry.dependencies, provided)) {
      continue;
    }
    // Compute the effective value with current options and the default value with empty options.
    Any implied = entry.compute(options);
    Any defaultVal = entry.compute(defaultOpts);
    // If the implied value equals the default, this option doesn't add useful information.
    if (implied == defaultVal) {
      continue;
    }
    // Serialize the implied value and add it to the option map.
    Any serialized = serializeImpliedOptionValue(optionDecl, implied);
    if (serialized.isNil()) {
      continue;
    }
    optionMap.set(std::string(optionDecl->name), std::move(serialized));
  }
}

void marshalStrings(gostd::json::Encoder& encoder, const core::Slice<std::string>& values) {
  encoder.beginArray();
  for (const std::string& value : values) {
    encoder.string(value);
  }
  encoder.endArray();
}

}  // namespace

std::string marshalTSConfig(const TSConfig& config) {
  std::string out;
  gostd::json::Encoder encoder(out, "    ");
  encoder.beginObject();
  encoder.name("compilerOptions");
  marshalAny(encoder, Any(config.compilerOptions));
  // omitzero: a nil slice or pointer is left out; an empty non-nil slice is written.
  if (!config.references.isNil()) {
    encoder.name("references");
    marshalAny(encoder, Any(config.references));
  }
  if (!config.files.isNil()) {
    encoder.name("files");
    marshalStrings(encoder, config.files);
  }
  if (!config.include.isNil()) {
    encoder.name("include");
    marshalStrings(encoder, config.include);
  }
  if (!config.exclude.isNil()) {
    encoder.name("exclude");
    marshalStrings(encoder, config.exclude);
  }
  if (config.compileOnSave.has_value()) {
    encoder.name("compileOnSave");
    encoder.boolean(*config.compileOnSave);
  }
  encoder.endObject();
  return out;
}

}  // namespace tspp::tsoptions
