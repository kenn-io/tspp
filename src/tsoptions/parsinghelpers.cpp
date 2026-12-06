// Port of tsc/internal/tsoptions/parsinghelpers.go (the functions ported so far; content mappers are not ported).

#include <climits>
#include <map>

#include "diagnostics/messages.gen.hpp"
#include "tsoptions/tsoptions.hpp"

namespace tspp::tsoptions {

core::Tristate parseTristate(const Any& value) {
  if (value.isNil()) {
    return core::Tristate::Unknown;
  }
  if (const core::Tristate* v = value.asTristate()) {
    return *v;
  }
  if (value == Any(true)) {
    return core::Tristate::True;
  }
  return core::Tristate::False;
}

core::Slice<std::string> parseStringArray(const Any& value) {
  if (const auto* arr = value.asStringSlice()) {
    return *arr;
  }
  if (const auto* arr = value.asSlice()) {
    if (arr->isNil()) {
      return {};
    }
    auto result = core::Slice<std::string>::make();
    result.reserve(arr->size());
    for (const Any& v : *arr) {
      if (const std::string* str = v.asString()) {
        result.push_back(*str);
      }
    }
    return result;
  }
  return {};
}

StringListMapPtr parseStringMap(const Any& value) {
  if (const StringListMapPtr* m = value.asStringListMap()) {
    return *m;
  }
  if (const AnyMapPtr* m = value.asMap()) {
    if (*m == nullptr) {
      return StringListMap::withSizeHint(0);
    }
    StringListMapPtr result = StringListMap::withSizeHint((*m)->size());
    for (const std::string& k : (*m)->keys()) {
      result->set(k, parseStringArray((*m)->valueAt(k)));
    }
    return result;
  }
  return nullptr;
}

std::string parseString(const Any& value) {
  if (const std::string* str = value.asString()) {
    return *str;
  }
  return "";
}

tspath::RootedFilePath parseFileName(const Any& value) {
  std::string path = parseString(value);
  if (path.empty()) {
    return {};
  }
  return tspath::rootedFilePathFromNormalized(path);
}

tspath::RootedDirectoryPath parseDirectoryName(const Any& value) {
  std::string path = parseString(value);
  if (path.empty()) {
    return {};
  }
  return tspath::rootedDirectoryPathFromNormalized(path);
}

tspath::RootedPath parseFileOrDirectoryName(const Any& value) {
  std::string path = parseString(value);
  if (path.empty()) {
    return {};
  }
  return tspath::rootedPathFromNormalized(path);
}

core::Slice<tspath::RootedDirectoryPath> parseDirectoryNames(const Any& value) {
  core::Slice<std::string> paths = parseStringArray(value);
  if (paths.isNil()) {
    return {};
  }
  auto result = core::Slice<tspath::RootedDirectoryPath>::make();
  result.reserve(paths.size());
  for (const std::string& path : paths) {
    result.push_back(path.empty() ? tspath::RootedDirectoryPath() : tspath::rootedDirectoryPathFromNormalized(path));
  }
  return result;
}

std::optional<int64_t> parseNumber(const Any& value) {
  if (const int64_t* num = value.asInt()) {
    return *num;
  }
  if (const double* num = value.asFloat64()) {
    // Go's int(f) on amd64 (CVTTSD2SQ): out of range and NaN give the minimum int64.
    if (!(*num >= -9223372036854775808.0 && *num < 9223372036854775808.0)) {
      return INT64_MIN;
    }
    return static_cast<int64_t>(*num);
  }
  return std::nullopt;
}

std::optional<ProjectReferenceParseResult> parseProjectReference(const Any& json) {
  const AnyMapPtr* v = json.asMap();
  if (v == nullptr) {
    return std::nullopt;
  }
  ProjectReferenceParseResult result;
  if (*v == nullptr) {
    return result;
  }
  if (const Any* value = (*v)->get("path")) {
    result.hasPath = true;
    if (const std::string* path = value->asString()) {
      result.path = *path;
      result.pathValid = true;
    }
  }
  if (const Any* value = (*v)->get("circular")) {
    result.hasCircular = true;
    if (const bool* circular = value->asBool()) {
      result.reference.circular = *circular;
      result.circularValid = true;
    }
  }
  return result;
}

namespace {

// parseStringStringMapStrict: the object's entries when every value is a string.
bool parseStringStringMapStrict(const Any& value, std::map<std::string, std::string>& result) {
  const AnyMapPtr* object = value.asMap();
  if (object == nullptr || *object == nullptr) {
    return object != nullptr;
  }
  for (const std::string& key : (*object)->keys()) {
    const std::string* str = (*object)->valueAt(key).asString();
    if (str == nullptr) {
      return false;
    }
    result[key] = *str;
  }
  return true;
}

// parseStringArrayStrict returns the string slice and true only if value is an array whose elements are all strings.
// A missing element or wrong element type yields false.
bool parseStringArrayStrict(const Any& value, core::Slice<std::string>& result) {
  const core::Slice<Any>* arr = value.asSlice();
  if (arr == nullptr) {
    return false;
  }
  result = core::Slice<std::string>::make();
  for (const Any& v : *arr) {
    const std::string* str = v.asString();
    if (str == nullptr) {
      return false;
    }
    result.push_back(*str);
  }
  return true;
}

}  // namespace

std::pair<std::shared_ptr<contentmapper::Mapper>, Diagnostics> parseContentMapper(const Any& value) {
  const AnyMapPtr* v = value.asMap();
  if (v == nullptr || *v == nullptr) {
    return {nullptr, {}};
  }
  Diagnostics errors;
  auto mapper = std::make_shared<contentmapper::Mapper>();
  auto typeError = [&](std::string_view name, std::string_view type) {
    errors.push_back(ast::newCompilerDiagnostic(diagnostics::Compiler_option_0_requires_a_value_of_type_1,
                                                {std::string(name), std::string(type)}));
  };
  if (const Any* pkg = (*v)->get("package")) {
    if (const std::string* str = pkg->asString(); str != nullptr && !str->empty()) {
      mapper->package = *str;
    } else {
      typeError("contentMapper.package", "string");
    }
  } else {
    typeError("contentMapper.package", "string");
  }
  if (const Any* extensions = (*v)->get("extensions")) {
    if (core::Slice<std::string> strs; parseStringArrayStrict(*extensions, strs)) {
      mapper->extensions = std::move(strs);
    } else {
      typeError("contentMapper.extensions", "string[]");
    }
  }
  if (const Any* include = (*v)->get("include")) {
    if (core::Slice<std::string> strs; parseStringArrayStrict(*include, strs)) {
      mapper->include = std::move(strs);
    } else {
      typeError("contentMapper.include", "string[]");
    }
  }
  if (const Any* outputExtensions = (*v)->get("outputExtensions");
      outputExtensions != nullptr && !outputExtensions->isNil()) {
    if (std::map<std::string, std::string> values; parseStringStringMapStrict(*outputExtensions, values)) {
      mapper->outputExtensions = std::move(values);
    } else {
      typeError("contentMapper.outputExtensions", "object or null");
    }
  }
  if (const Any* options = (*v)->get("options")) {
    if (options->asMap() == nullptr) {
      typeError("contentMapper.options", "object");
    }
  }
  if (!errors.empty()) {
    return {nullptr, std::move(errors)};
  }
  return {std::move(mapper), std::move(errors)};
}

AnyMapPtr parseJsonToStringKey(const Any& json) {
  AnyMapPtr result = AnyMap::withSizeHint(6);
  if (const AnyMapPtr* mp = json.asMap(); mp != nullptr && *mp != nullptr) {
    const AnyMap& m = **mp;
    for (std::string_view key : {"include", "exclude", "files", "references", "contentMappers"}) {
      if (const Any* v = m.get(std::string(key))) {
        result->set(std::string(key), *v);
      }
    }
    if (const Any* v = m.get("extends")) {
      if (const std::string* str = v->asString()) {
        result->set("extends", Any(core::Slice<Any>{Any(*str)}));
      }
      result->set("extends", *v);
    }
    for (std::string_view key : {"compilerOptions", "excludes", "typeAcquisition"}) {
      if (const Any* v = m.get(std::string(key))) {
        result->set(std::string(key), *v);
      }
    }
  }
  return result;
}

void ParsedCompilerOptions::parseOption(std::string_view key, const Any& value) {
  if (unresolvedPaths != nullptr && compilerOptionContainsConfigDirTemplate(key, value)) {
    unresolvedPaths->insert_or_assign(std::string(key), value);
    return;
  }
  parseCompilerOptions(key, value, compilerOptions.get());
}

bool compilerOptionContainsConfigDirTemplate(std::string_view key, const Any& value) {
  const CommandLineOption* option = commandLineCompilerOptionsMap().get(key);
  if (option == nullptr) {
    return false;
  }
  CommandLineOptionPathKind pathKind = option->pathKind;
  if (option->kind == CommandLineOptionKind::List) {
    const CommandLineOption* element = option->elements();
    if (element == nullptr) {
      return false;
    }
    pathKind = element->pathKind;
  }
  if (!isRooted(pathKind)) {
    return false;
  }
  if (option->kind == CommandLineOptionKind::List) {
    for (const std::string& path : parseStringArray(value)) {
      if (startsWithConfigDirTemplate(path)) {
        return true;
      }
    }
    return false;
  }
  const std::string* path = value.asString();
  return path != nullptr && startsWithConfigDirTemplate(*path);
}

void parseCompilerOptions(std::string_view key, const Any& value, core::CompilerOptions* allOptions) {
  if (value.isNil()) {
    return;
  }
  if (allOptions == nullptr) {
    return;
  }
  parseCompilerOptions_(key, value, *allOptions);
}

core::CompilerOptions& mergeCompilerOptions(core::CompilerOptions& targetOptions,
                                            const core::CompilerOptions* sourceOptions, const Any& rawSource) {
  if (sourceOptions == nullptr) {
    return targetOptions;
  }
  // Collect explicitly null field names from raw JSON
  std::unordered_set<std::string> explicitNullFields;
  if (const AnyMapPtr* rawMap = rawSource.asMap(); rawMap != nullptr && *rawMap != nullptr) {
    // Options are nested under "compilerOptions" in both tsconfig.json and wrapped command line options
    if (const Any* compilerOptionsRaw = (*rawMap)->get("compilerOptions")) {
      if (const AnyMapPtr* compilerOptionsMap = compilerOptionsRaw->asMap();
          compilerOptionsMap != nullptr && *compilerOptionsMap != nullptr) {
        for (const std::string& key : (*compilerOptionsMap)->keys()) {
          if ((*compilerOptionsMap)->valueAt(key).isNil()) {
            explicitNullFields.insert(key);
          }
        }
      }
    }
  }
  mergeCompilerOptionFields(targetOptions, *sourceOptions, explicitNullFields);
  return targetOptions;
}

ParsedCompilerOptionsPtr mergeParsedCompilerOptions(ParsedCompilerOptionsPtr targetOptions,
                                                    const ParsedCompilerOptions* sourceOptions, const Any& rawSource) {
  if (sourceOptions == nullptr) {
    return targetOptions;
  }
  if (targetOptions == nullptr) {
    targetOptions = std::make_shared<ParsedCompilerOptions>();
    targetOptions->compilerOptions = std::make_shared<core::CompilerOptions>();
    targetOptions->unresolvedPaths = std::make_shared<UnresolvedCompilerOptionPaths>();
  }
  mergeCompilerOptions(*targetOptions->compilerOptions, sourceOptions->compilerOptions.get(), rawSource);
  if (const AnyMapPtr* rawMap = rawSource.asMap(); rawMap != nullptr && *rawMap != nullptr) {
    if (const Any* compilerOptionsRaw = (*rawMap)->get("compilerOptions")) {
      if (const AnyMapPtr* compilerOptionsMap = compilerOptionsRaw->asMap();
          compilerOptionsMap != nullptr && *compilerOptionsMap != nullptr &&
          targetOptions->unresolvedPaths != nullptr) {
        for (const std::string& key : (*compilerOptionsMap)->keys()) {
          targetOptions->unresolvedPaths->erase(key);
        }
      }
    }
  }
  if (sourceOptions->unresolvedPaths != nullptr && !sourceOptions->unresolvedPaths->empty()) {
    // Go's maps.Copy into a nil map panics; a target always has its map when the source has entries.
    for (const auto& [key, value] : *sourceOptions->unresolvedPaths) {
      targetOptions->unresolvedPaths->insert_or_assign(key, value);
    }
  }
  return targetOptions;
}

AnyMapPtr convertToOptionsWithAbsolutePaths(AnyMapPtr optionsBase, const CommandLineOptionNameMap& optionMap,
                                            const tspath::RootedDirectoryPath& cwd) {
  // !!! convert to options with absolute paths was previously done with `CompilerOptions` object, but for ease of
  // implementation, we do it pre-conversion.
  // !!! Revisit this choice if/when refactoring when conversion is done in tsconfig parsing
  if (optionsBase == nullptr) {
    return nullptr;
  }
  for (size_t i = 0; i < optionsBase->size(); ++i) {
    const std::string o = optionsBase->keys()[i];
    if (Any result; convertOptionToAbsolutePath(o, optionsBase->valueAt(o), optionMap, cwd, result)) {
      optionsBase->set(o, std::move(result));
    }
  }
  return optionsBase;
}

bool convertOptionToAbsolutePath(std::string_view o, const Any& v, const CommandLineOptionNameMap& optionMap,
                                 const tspath::RootedDirectoryPath& cwd, Any& result) {
  const CommandLineOption* option = optionMap.get(o);
  if (option == nullptr) {
    return false;
  }
  if (option->kind == CommandLineOptionKind::List) {
    if (option->elements()->isFilePath) {
      if (const auto* arr = v.asStringSlice()) {
        core::Slice<std::string> mapped;
        if (!arr->isNil()) {
          mapped = core::Slice<std::string>::make();
          for (const std::string& item : *arr) {
            mapped.push_back(tspath::getNormalizedAbsolutePath(item, cwd));
          }
        }
        result = Any(std::move(mapped));
        return true;
      }
      if (const auto* arr = v.asSlice()) {
        core::Slice<Any> mapped;
        if (!arr->isNil()) {
          mapped = core::Slice<Any>::make();
          for (const Any& item : *arr) {
            if (const std::string* s = item.asString()) {
              mapped.push_back(Any(tspath::getNormalizedAbsolutePath(*s, cwd)));
            } else {
              mapped.push_back(item);
            }
          }
        }
        result = Any(std::move(mapped));
        return true;
      }
    }
  } else if (option->isFilePath) {
    if (const std::string* value = v.asString()) {
      result = Any(tspath::getNormalizedAbsolutePath(*value, cwd));
      return true;
    }
  }
  return false;
}

void substituteUnresolvedPaths(ParsedCompilerOptions& compilerOptions, const tspath::RootedDirectoryPath& basePath) {
  if (compilerOptions.unresolvedPaths == nullptr) {
    return;
  }
  for (const auto& [key, unresolved] : *compilerOptions.unresolvedPaths) {
    const CommandLineOption* option = commandLineCompilerOptionsMap().get(key);
    Any value;
    if (option->kind == CommandLineOptionKind::List) {
      core::Slice<std::string> paths = parseStringArray(unresolved);
      core::Slice<Any> substituted;
      if (!paths.isNil()) {
        substituted = core::Slice<Any>::make();
        for (const std::string& path : paths) {
          substituted.push_back(Any(getSubstitutedPathWithConfigDirTemplate(path, basePath)));
        }
      }
      value = Any(std::move(substituted));
    } else {
      value = Any(getSubstitutedPathWithConfigDirTemplate(parseString(unresolved), basePath));
    }
    parseCompilerOptions(key, value, compilerOptions.compilerOptions.get());
  }
  compilerOptions.unresolvedPaths->clear();
}

}  // namespace tspp::tsoptions
