// Generates the C++ compiler options from tsgo's options model (ts-ref/tools/scripts/tsc/options.ts), mirroring what
// tsgo's tools/scripts/tsc/generate-options.ts emits in Go:
//
//   src/core/options.gen.hpp              core/options_generated.go: the option enums, CompilerOptions,
//                                         TypeAcquisition and BuildOptions
//   src/tsoptions/declarations.gen.cpp    tsoptions/declarations_generated.go: the option declarations and enum maps
//   src/tsoptions/options.gen.cpp         tsoptions/options_generated.go: parsing, merging, ${configDir}
//                                         substitution and --showConfig serialization
//
// Go field names lose their capital first letter (lowerFirst), as everywhere in tspp. Only the generated Go
// functions tspp calls so far are emitted.
import assert from "node:assert/strict";
import * as path from "node:path";
import { pathToFileURL } from "node:url";
import { lowerFirst } from "./ast-names.ts";
import { tsRef, writeGenerated } from "./common.ts";

const model = await import(pathToFileURL(path.join(tsRef, "tools/scripts/tsc/options-model.ts")).href);
const { options, pluginImportFields } = await import(pathToFileURL(path.join(tsRef, "tools/scripts/tsc/options.ts")).href);
const { fieldName, optionKind } = model;
type CompilerOption = any;
type Declaration = any;

const generator = "options.ts";
const source = "tools/scripts/tsc/options.ts";

const enumNames: string[] = options.enums.map((e: any) => e.name);

// "core.ModuleKindCommonJS" -> "core::ModuleKind::CommonJS"
function cppEnumConstant(goConstant: string): string {
  const name = goConstant.replace(/^core\./, "");
  const type = enumNames.filter(e => name.startsWith(e)).sort((a, b) => b.length - a.length)[0];
  assert(type, `unknown enum constant ${goConstant}`);
  return `core::${type}::${name.slice(type.length)}`;
}

function cppString(s: string): string {
  return JSON.stringify(s);
}

// A GoValue from the model as a C++ expression.
function cppValue(value: any): string {
  if (typeof value === "object") {
    if (value.go.startsWith("diagnostics.")) return `&diagnostics::${value.go.slice("diagnostics.".length)}`;
    return cppEnumConstant(value.go);
  }
  if (typeof value === "string") return cppString(value);
  return String(value);
}

function cppFieldName(option: CompilerOption): string {
  return lowerFirst(fieldName(option));
}

function cppType(option: CompilerOption): string {
  switch (option.pathKind) {
    case "file":
      return "tspath::RootedFilePath";
    case "directory":
      return option.type === "[]string" ? "Slice<tspath::RootedDirectoryPath>" : "tspath::RootedDirectoryPath";
    case "fileOrDirectory":
      return "tspath::RootedPath";
    case "sourceMapLocation":
      return "tspath::SourceMapLocation";
  }
  switch (option.type) {
    case "Tristate":
      return "Tristate";
    case "string":
      return "std::string";
    case "*int":
      return "std::optional<int64_t>";
    case "[]string":
      return "Slice<std::string>";
    case "[]PluginImport":
      return "Slice<PluginImport>";
    case "*collections.OrderedMap[string, []string]":
      return "std::shared_ptr<collections::OrderedMap<std::string, Slice<std::string>>>";
  }
  assert(enumNames.includes(option.type), `unknown option type ${option.type}`);
  return option.type;
}

// The C++ test for a field being nonzero (Go `field != zero`).
function nonZero(option: CompilerOption, field: string): string {
  const type = cppType(option);
  if (type === "Tristate") return `${field} != Tristate::Unknown`;
  if (type === "std::string" || type.startsWith("tspath::")) return `!${field}.empty()`;
  if (type === "std::optional<int64_t>") return `${field}.has_value()`;
  if (type.startsWith("Slice<")) return `!${field}.isNil()`;
  if (type.startsWith("std::shared_ptr<")) return `${field} != nullptr`;
  return `static_cast<int32_t>(${field}) != 0`;
}

function sectionComment(section: string | undefined): string {
  return section ? `\n  // ${section.replaceAll("\n", "\n  // ")}\n\n` : "";
}

// ---- src/core/options.gen.hpp

function coreOptions(): string {
  const enums = options.enums.map((e: any) => {
    const members = e.members.map((m: any) => {
      const comment = m.comment ? `  // ${m.comment.replaceAll("\n", "\n  // ")}\n` : "";
      const value = typeof m.value === "number" ? String(m.value) : m.value;
      const trailing = m.trailingComment ? `  // ${m.trailingComment}` : "";
      return `${comment}  ${m.name} = ${value},${trailing}`;
    });
    return `enum class ${e.name} : int32_t {\n${members.join("\n")}\n};\n`;
  });
  const fields = options.compilerOptions.map((option: CompilerOption) => {
    const comments = [
      ...(option.comment ? [option.comment] : []),
      ...(option.deprecated ? ["Deprecated: Do not use outside of options parsing and validation."] : []),
    ].map((comment: string) => `  // ${comment}\n`).join("");
    const type = cppType(option);
    const init = type === "Tristate" ? " = Tristate::Unknown" : enumNames.includes(type) ? ` = ${type}{}` : "";
    return `${sectionComment(option.section)}${comments}  ${type} ${cppFieldName(option)}${init};`;
  });
  const stored = (name: string, declarations: any[]) =>
    `struct ${name} {\n${
      declarations.map((option: any) => {
        const type = cppType({ name: option.name, type: option.field.type });
        const init = type === "Tristate" ? " = Tristate::Unknown" : "";
        return `${sectionComment(option.field.section)}  ${type} ${lowerFirst(option.field.name)}${init};`;
      }).join("\n")
    }\n};\n`;
  const buildOptions = options.buildOptions.filter((option: any) => option.field);
  const buildOrder: string[] = options.buildOptionFieldOrder;
  const orderedBuild = buildOrder.map(name => buildOptions.find((option: any) => option.name === name));
  return `#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "collections/ordered_map.hpp"
#include "core/slice.hpp"
#include "core/tristate.gen.hpp"
#include "tspath/path.hpp"

namespace tspp::core {

${enums.join("\n")}
struct PluginImport {
${pluginImportFields.map((field: any) => `  ${cppType({ name: field.name, type: field.type })} ${lowerFirst(fieldName(field))};`).join("\n")}
  friend bool operator==(const PluginImport&, const PluginImport&) = default;
};

// CompilerOptions contains the compiler options exposed by the API.
struct CompilerOptions {
${fields.join("\n")}
};

${stored("TypeAcquisition", options.typeAcquisition)}
${stored("BuildOptions", orderedBuild)}
}  // namespace tspp::core
`;
}

// ---- src/tsoptions/declarations.gen.cpp

const declarationFieldOrder = [
  ["shortName", "shortName"],
  ["pathKind", "pathKind"],
  ["isFilePath", "isFilePath"],
  ["isTSConfigOnly", "isTSConfigOnly"],
  ["isCommandLineOnly", "isCommandLineOnly"],
  ["description", "description"],
  ["showInSimplifiedHelpView", "showInSimplifiedHelpView"],
  ["category", "category"],
  ["extraValidation", "extraValidation"],
  ["minValue", "minValue"],
  ["listPreserveFalsyValues", "listPreserveFalsyValues"],
];

function declarationLiteral(declaration: Declaration, elementOptions?: string): string {
  const properties = [`.name = ${cppString(declaration.name)}`];
  const values: Record<string, string> = {};
  for (const [key, value] of Object.entries(declaration)) {
    if (value === undefined) continue;
    switch (key) {
      case "pathKind":
        values[key] = `CommandLineOptionPathKind::${(value as string)[0].toUpperCase() + (value as string).slice(1)}`;
        break;
      case "extraValidation":
        values[key] = "ExtraValidation::Locale";
        break;
      case "shortName":
      case "isFilePath":
      case "isTSConfigOnly":
      case "isCommandLineOnly":
      case "description":
      case "showInSimplifiedHelpView":
      case "category":
      case "minValue":
      case "listPreserveFalsyValues":
        values[key] = cppValue(value);
        break;
    }
  }
  for (const [key, cppName] of declarationFieldOrder) {
    if (key === "pathKind") properties.push(`.kind = CommandLineOptionKind::${declaration.kind}`);
    if (values[key] !== undefined) properties.push(`.${cppName} = ${values[key]}`);
  }
  if (elementOptions) properties.push(`.elementOptionsFn = ${elementOptions}`);
  return `{${properties.join(", ")}}`;
}

function orderByName(items: any[], order: string[]): any[] {
  return order.flatMap(name => items.filter(item => item.name === name));
}

function compilerDeclarations(): any[] {
  return options.compilerOptions.flatMap((option: CompilerOption) => {
    if (!option.declaration) return [];
    const { extraShortNames = [], ...metadata } = option.declaration;
    const declaration = {
      name: option.name,
      kind: optionKind(option),
      pathKind: option.type === "[]string" ? undefined : option.pathKind,
      ...metadata,
    };
    const { description, showInSimplifiedHelpView, ...alias } = declaration;
    return [declaration, ...extraShortNames.map((shortName: string) => ({ ...alias, shortName }))];
  });
}

function goNameToCpp(goName: string): string {
  return lowerFirst(goName);
}

function declarations(): string {
  const all = compilerDeclarations();
  const groups = ["commonOptionsWithBuild", "optionsForCompiler"];
  const arrays: [string, any[]][] = [
    ...groups.map(group => [group, orderByName(all.filter(d => d.group === group), options.declarationOrder[group])] as [string, any[]]),
    ["typeAcquisitionDecls", options.typeAcquisition],
  ];
  const elements = Object.entries(options.elements);
  const rootElementOptions: Record<string, string> = {
    compilerOptions: "&commandLineCompilerOptionsMapPtr",
    typeAcquisition: "&typeAcquisitionOptionsMap",
    extends: "&extendsElementOptionsMap",
  };
  const rootVariables = options.rootOptions.filter((option: any) => option.variable);
  const rootLiterals = options.rootOptions.filter((option: any) => !option.variable);
  const enumMaps = Object.entries(options.enumMaps) as [string, any][];
  const scriptTarget = options.enums.find((e: any) => e.name === "ScriptTarget");
  return `#include "tsoptions/tsoptions.hpp"

#include <unordered_map>

#include "diagnostics/messages.gen.hpp"

namespace tspp::tsoptions {

namespace {

const CommandLineOptionNameMap* commandLineCompilerOptionsMapPtr();
const CommandLineOptionNameMap* typeAcquisitionOptionsMap();
const CommandLineOptionNameMap* extendsElementOptionsMap();
const CommandLineOptionNameMap* tsconfigRootElementOptionsMap();

${arrays.map(([name, values]) => `constinit const CommandLineOption ${name}[] = {\n${values.map(d => `    ${declarationLiteral(d)},`).join("\n")}\n};`).join("\n\n")}

constinit const CommandLineOption commandLineOptionElementsArray[] = {
${elements.map(([, d]) => `    ${declarationLiteral(d)},`).join("\n")}
};

constinit const CommandLineOption optionsForBuildArray[] = {
${options.buildOptions.slice(1).map((d: any) => `    ${declarationLiteral(d)},`).join("\n")}
};

constinit const CommandLineOption extendsElementOption = ${declarationLiteral(options.elements.extends)};

constinit const CommandLineOption rootLiterals[] = {
${rootLiterals.map((d: any) => `    ${declarationLiteral(d)},`).join("\n")}
};

template <size_t N>
std::vector<const CommandLineOption*> pointers(const CommandLineOption (&options)[N]) {
  std::vector<const CommandLineOption*> result;
  result.reserve(N);
  for (const CommandLineOption& option : options) {
    result.push_back(&option);
  }
  return result;
}

const CommandLineOptionNameMap* commandLineCompilerOptionsMapPtr() { return &commandLineCompilerOptionsMap(); }

const CommandLineOptionNameMap* typeAcquisitionOptionsMap() {
  static const CommandLineOptionNameMap map = commandLineOptionsToMap(pointers(typeAcquisitionDecls));
  return &map;
}

const CommandLineOptionNameMap* extendsElementOptionsMap() {
  static const CommandLineOptionNameMap map = commandLineOptionsToMap({&extendsElementOption});
  return &map;
}

}  // namespace

const std::vector<const CommandLineOption*>& optionsDeclarations() {
  static const std::vector<const CommandLineOption*> result = [] {
    std::vector<const CommandLineOption*> all = pointers(commonOptionsWithBuild);
    for (const CommandLineOption* option : pointers(optionsForCompiler)) {
      all.push_back(option);
    }
    return all;
  }();
  return result;
}

const std::vector<const CommandLineOption*>& buildOpts() {
  static const std::vector<const CommandLineOption*> result = [] {
    std::vector<const CommandLineOption*> all = pointers(commonOptionsWithBuild);
    all.push_back(&tscBuildOption);
    for (const CommandLineOption* option : pointers(optionsForBuildArray)) {
      all.push_back(option);
    }
    return all;
  }();
  return result;
}

const std::vector<const CommandLineOption*>& optionsForCompilerDeclarations() {
  static const std::vector<const CommandLineOption*> result = pointers(optionsForCompiler);
  return result;
}

const CommandLineOption* commandLineOptionElements(std::string_view name) {
  static const std::unordered_map<std::string_view, const CommandLineOption*> map = {
${elements.map(([key], i) => `      {${cppString(key)}, &commandLineOptionElementsArray[${i}]},`).join("\n")}
  };
  auto it = map.find(name);
  return it == map.end() ? nullptr : it->second;
}

constinit const CommandLineOption tscBuildOption = ${declarationLiteral(options.buildOptions[0])};

${rootVariables.map((option: any) => `constinit const CommandLineOption ${option.variable} = ${declarationLiteral(option, option.elementOptions ? rootElementOptions[option.elementOptions] : undefined)};`).join("\n\n")}

namespace {

const CommandLineOptionNameMap* tsconfigRootElementOptionsMap() {
  static const CommandLineOptionNameMap map = commandLineOptionsToMap({
${options.rootOptions.map((option: any) => option.variable ? `      &${option.variable},` : `      &rootLiterals[${rootLiterals.indexOf(option)}],`).join("\n")}
  });
  return &map;
}

}  // namespace

constinit const CommandLineOption tsconfigRootOptionsMap = {
    .name = "undefined", .kind = CommandLineOptionKind::Object, .elementOptionsFn = &tsconfigRootElementOptionsMap};

${enumMaps.map(([, map]) => `const AnyMapPtr& ${goNameToCpp(map.goName)}() {
  static const AnyMapPtr map = AnyMap::fromList({
${map.values.map((entry: any) => `      {${cppString(entry.name)}, Any(${cppValue(entry.value)})},`).join("\n")}
  });
  return map;
}`).join("\n\n")}

const AnyMap* commandLineOptionEnumMap(std::string_view name) {
${enumMaps.map(([name, map]) => `  if (name == ${cppString(name)}) {
    return ${goNameToCpp(map.goName)}().get();
  }`).join("\n")}
  return nullptr;
}

const std::unordered_set<std::string_view>* commandLineOptionDeprecated(std::string_view name) {
${enumMaps.filter(([, map]) => map.deprecatedKeys).map(([name, map]) => `  if (name == ${cppString(name)}) {
    static const std::unordered_set<std::string_view> keys = {${map.deprecatedKeys.map(cppString).join(", ")}};
    return &keys;
  }`).join("\n")}
  return nullptr;
}

const std::vector<std::pair<core::ScriptTarget, std::string_view>>& targetToLibMap() {
  static const std::vector<std::pair<core::ScriptTarget, std::string_view>> map = {
${scriptTarget.members.filter((m: any) => m.lib).toReversed().map((m: any) => `      {core::ScriptTarget::${m.name}, ${cppString(m.lib)}},${m.libComment ? `  // ${m.libComment}` : ""}`).join("\n")}
  };
  return map;
}

}  // namespace tspp::tsoptions
`;
}

// ---- src/tsoptions/options.gen.cpp

function parserAssignment(option: CompilerOption): string {
  const target = `allOptions.${cppFieldName(option)}`;
  switch (option.pathKind) {
    case "file":
      return `${target} = parseFileName(value);`;
    case "directory":
      return option.type === "[]string" ? `${target} = parseDirectoryNames(value);` : `${target} = parseDirectoryName(value);`;
    case "fileOrDirectory":
      return `${target} = parseFileOrDirectoryName(value);`;
    case "sourceMapLocation":
      return `${target} = tspath::toSourceMapLocation(parseString(value));`;
  }
  if (option.name === "lib") {
    return `if (const auto* libs = value.asStringSlice()) {
        ${target} = *libs;
      } else {
        ${target} = parseStringArray(value);
      }`;
  }
  if (option.name === "plugins") {
    return `if (const auto* plugins = value.asSlice()) {
        ${target} = core::Slice<core::PluginImport>();
        if (!plugins->isNil()) {
          ${target} = core::Slice<core::PluginImport>::make();
          for (const Any& plugin : *plugins) {
            core::PluginImport import;
            if (const AnyMapPtr* pluginMap = plugin.asMap()) {
              import.name = parseString((*pluginMap)->getOrZero("name"));
            }
            ${target}.push_back(std::move(import));
          }
        }
      }`;
  }
  const functions: Record<string, string> = {
    "Tristate": "parseTristate",
    "string": "parseString",
    "*int": "parseNumber",
    "[]string": "parseStringArray",
    "*collections.OrderedMap[string, []string]": "parseStringMap",
  };
  const parser = functions[option.type] ?? `floatOrInt32ToFlag<core::${option.type}>`;
  return `${target} = ${parser}(value);`;
}

function storedParser(name: string, declarations: any[]): string {
  const cases = declarations.map((option: any) => {
    const stored = { name: option.name, goName: option.field.name, type: option.field.type };
    return `  if (key == ${cppString(option.name)}) {\n    ${parserAssignment(stored)}\n    return;\n  }`;
  });
  return `void parse${name}(std::string_view key, const Any& value, core::${name}* allOptionsPtr) {
  if (value.isNil() || allOptionsPtr == nullptr) {
    return;
  }
  core::${name}& allOptions = *allOptionsPtr;
${cases.join("\n")}
}
`;
}

function serializedOptions(): CompilerOption[] {
  return options.compilerOptions.filter((option: CompilerOption) => {
    const declaration = option.declaration;
    return option.showConfig !== false && declaration && declaration.category?.go !== "diagnostics.Command_line_Options" &&
      declaration.category?.go !== "diagnostics.Output_Formatting";
  });
}

function optionsFile(): string {
  const cases: string[] = [];
  options.compilerOptions.forEach((option: CompilerOption) => {
    cases.push(`    case ${cases.length}:\n      ${parserAssignment(option)}\n      break;`);
  });
  const keyIndex = options.compilerOptions.flatMap((option: CompilerOption, i: number) =>
    [option.name, ...(option.parseAliases ?? [])].map(name => `{${cppString(name)}, ${i}}`)
  );
  const jsconfigDefaults = options.compilerOptions.filter((option: CompilerOption) => option.jsconfigDefault !== undefined).map((option: CompilerOption) => {
    const value = option.jsconfigDefault;
    const expression = typeof value === "boolean" ? `Tristate::${value ? "True" : "False"}` : typeof value === "number" ? `std::optional<int64_t>(${value})` : cppString(value);
    return `    options->${cppFieldName(option)} = ${expression};`;
  });
  const typeAcquisitionDefaults = options.typeAcquisition.filter((option: any) => option.jsconfigDefault !== undefined).map((option: any) => `    result->${lowerFirst(option.field.name)} = Tristate::${option.jsconfigDefault ? "True" : "False"};`);

  const merge = options.compilerOptions.map((option: CompilerOption) => {
    const field = cppFieldName(option);
    const type = cppType(option);
    return `  if (explicitNullFields.contains(${cppString(option.name)})) {
    targetOptions.${field} = ${type}{};
  } else if (${nonZero(option, `sourceOptions.${field}`)}) {
    targetOptions.${field} = sourceOptions.${field};
  }`;
  });

  const substituted = options.compilerOptions.filter((option: CompilerOption) => !option.pathKind && option.declaration?.allowConfigDirTemplateSubstitution).map((option: CompilerOption) => {
    const field = `compilerOptions.compilerOptions->${cppFieldName(option)}`;
    switch (option.type) {
      case "string":
        return `  if (startsWithConfigDirTemplate(${field})) {
    ${field} = getSubstitutedPathWithConfigDirTemplate(${field}, basePath);
  }`;
      case "[]string":
        return `  if (auto substitution = getSubstitutedStringArrayWithConfigDirTemplate(${field}, basePath); !substitution.isNil()) {
    ${field} = std::move(substitution);
  }`;
      case "*collections.OrderedMap[string, []string]":
        return `  if (${field} != nullptr) {
    std::shared_ptr<StringListMap> paths;
    for (size_t i = 0; i < ${field}->size(); ++i) {
      // A copy: replacing the map below would free the original's keys.
      std::string k = ${field}->keys()[i];
      if (auto substitution = getSubstitutedStringArrayWithConfigDirTemplate(${field}->valueAt(k), basePath);
          !substitution.isNil()) {
        if (paths == nullptr) {
          paths = ${field}->clone();
          ${field} = paths;
        }
        paths->set(k, std::move(substitution));
      }
    }
  }`;
    }
    throw new Error(`Unsupported configDir substitution type for ${option.name}: ${option.type}`);
  });

  const serialized = serializedOptions();
  const enumOptions = serialized.filter((option: CompilerOption) => optionKind(option) === "Enum");
  const serialize = serialized.map((option: CompilerOption) => {
    const field = `options.${cppFieldName(option)}`;
    const name = cppString(option.name);
    let condition = nonZero(option, field);
    let value: string;
    switch (optionKind(option)) {
      case "Enum":
        return `  if (${condition}) {
    if (std::string value = serializeCompilerOptionEnum(Any(${field})); !value.empty()) {
      result->set(${name}, Any(std::move(value)));
    }
  }`;
      case "Boolean":
        condition = `${field} == Tristate::True || ${field} == Tristate::False`;
        value = `Any(${field} == Tristate::True)`;
        break;
      case "String":
        if (option.pathKind === "file" || option.pathKind === "directory") {
          value = `Any(serializeCompilerOptionPath(${field}.asPath(), configFilePath, caseSensitivity))`;
        } else if (option.pathKind === "fileOrDirectory") {
          value = `Any(serializeCompilerOptionPath(${field}, configFilePath, caseSensitivity))`;
        } else if (option.pathKind === "sourceMapLocation") {
          value = `Any(${field}.asString())`;
        } else {
          value = `Any(${field})`;
        }
        break;
      case "Number":
        value = `Any::goInt(*${field})`;
        break;
      case "List": {
        const element = options.elements[option.name];
        if (option.pathKind === "directory") {
          value = `Any(mapSlice(${field}, [&](const tspath::RootedDirectoryPath& value) -> std::string {
      if (value.empty()) {
        return "";
      }
      return serializeCompilerOptionPath(value.asPath(), configFilePath, caseSensitivity);
    }))`;
        } else if (element?.kind === "Enum") {
          value = `Any(serializeCompilerOptionEnumList(${field}, *${goNameToCpp(options.enumMaps[option.name].goName)}()))`;
        } else if (option.type === "[]PluginImport") {
          value = `Any(mapSlice(${field}, [](const core::PluginImport& plugin) {
      AnyMapPtr pluginMap = std::make_shared<AnyMap>();
      pluginMap->set("name", Any(plugin.name));
      return Any(pluginMap);
    }))`;
        } else {
          value = `Any(${field})`;
        }
        break;
      }
      case "Object":
        value = `Any(${field})`;
        break;
      default:
        throw new Error(`unexpected option kind for ${option.name}`);
    }
    return `  if (${condition}) {
    result->set(${name}, ${value});
  }`;
  });

  const serializeEnum = enumOptions.map((option: CompilerOption) => {
    const seen = new Set<string>();
    const entries = options.enumMaps[option.name].values.filter((entry: any) => {
      const v = cppValue(entry.value);
      if (seen.has(v)) return false;
      seen.add(v);
      return true;
    });
    return `  if (auto value = any.asEnum<core::${option.type}>()) {
${entries.map((entry: any) => `    if (*value == ${cppValue(entry.value)}) {
      return ${cppString(entry.name)};
    }`).join("\n")}
  }`;
  });

  return `#include "tsoptions/tsoptions.hpp"

#include <unordered_map>

namespace tspp::tsoptions {

using core::PluginImport;
using core::Slice;
using core::Tristate;
${enumNames.map(name => `using core::${name};`).join("\n")}

namespace {

template <class T, class F>
auto mapSlice(const core::Slice<T>& slice, F&& f) {
  using U = decltype(f(slice[0]));
  core::Slice<U> result;
  if (slice.isNil()) {
    return result;
  }
  result = core::Slice<U>::make();
  for (const T& value : slice) {
    result.push_back(f(value));
  }
  return result;
}

}  // namespace

bool parseCompilerOptions_(std::string_view key, const Any& value, core::CompilerOptions& allOptions) {
  if (const CommandLineOption* option = commandLineCompilerOptionsMap().get(key)) {
    key = option->name;
  }
  static const std::unordered_map<std::string_view, int> index = {
${keyIndex.map((entry: string) => `      ${entry},`).join("\n")}
  };
  auto it = index.find(key);
  if (it == index.end()) {
    return false;
  }
  switch (it->second) {
${cases.join("\n")}
    default:
      return false;
  }
  return true;
}

ParsedCompilerOptionsPtr getDefaultCompilerOptions(const tspath::RootedFilePath& configFileName) {
  auto options = std::make_shared<core::CompilerOptions>();
  if (!configFileName.empty() && configFileName.baseName() == "jsconfig.json") {
${jsconfigDefaults.join("\n")}
  }
  auto result = std::make_shared<ParsedCompilerOptions>();
  result->compilerOptions = std::move(options);
  result->unresolvedPaths = std::make_shared<UnresolvedCompilerOptionPaths>();
  return result;
}

std::shared_ptr<core::TypeAcquisition> getDefaultTypeAcquisition(const tspath::RootedFilePath& configFileName) {
  auto result = std::make_shared<core::TypeAcquisition>();
  if (!configFileName.empty() && configFileName.baseName() == "jsconfig.json") {
${typeAcquisitionDefaults.join("\n")}
  }
  return result;
}

${storedParser("TypeAcquisition", options.typeAcquisition)}
void mergeCompilerOptionFields(core::CompilerOptions& targetOptions, const core::CompilerOptions& sourceOptions,
                               const std::unordered_set<std::string>& explicitNullFields) {
${merge.join("\n")}
}

void handleOptionConfigDirTemplateSubstitution(ParsedCompilerOptions* compilerOptionsPtr,
                                               const tspath::RootedDirectoryPath& basePath) {
  if (compilerOptionsPtr == nullptr) {
    return;
  }
  ParsedCompilerOptions& compilerOptions = *compilerOptionsPtr;
${substituted.join("\n")}
  substituteUnresolvedPaths(compilerOptions, basePath);
}

AnyMapPtr serializeCompilerOptions(const core::CompilerOptions& options, const tspath::RootedFilePath& configFilePath,
                                   tspath::CaseSensitivity caseSensitivity) {
  AnyMapPtr result = AnyMap::withSizeHint(32);
${serialize.join("\n")}
  return result;
}

std::string serializeCompilerOptionEnum(const Any& any) {
${serializeEnum.join("\n")}
  return "";
}

}  // namespace tspp::tsoptions
`;
}

writeGenerated("src/core/options.gen.hpp", generator, source, coreOptions());
writeGenerated("src/tsoptions/declarations.gen.cpp", generator, source, declarations());
writeGenerated("src/tsoptions/options.gen.cpp", generator, source, optionsFile());
