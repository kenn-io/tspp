// Port of tsc/internal/core/compileroptions.go (the functions ported so far).

#include "core/compileroptions.hpp"

#include <algorithm>
#include <array>

#include "core/assert.hpp"
#include "core/tristate.hpp"

namespace tspp::core {

ScriptTarget getEmitScriptTarget(const CompilerOptions& options) {
  if (options.target != ScriptTarget::None) {
    return options.target;
  }
  return ScriptTarget::LatestStandard;
}

ModuleKind getEmitModuleKind(const CompilerOptions& options) {
  if (options.module != ModuleKind::None) {
    return options.module;
  }
  ScriptTarget target = getEmitScriptTarget(options);
  if (target == ScriptTarget::ESNext) {
    return ModuleKind::ESNext;
  }
  if (target >= ScriptTarget::ES2022) {
    return ModuleKind::ES2022;
  }
  if (target >= ScriptTarget::ES2020) {
    return ModuleKind::ES2020;
  }
  if (target >= ScriptTarget::ES2015) {
    return ModuleKind::ES2015;
  }
  return ModuleKind::CommonJS;
}

ModuleResolutionKind getModuleResolutionKind(const CompilerOptions& options) {
  switch (options.moduleResolution) {
    case ModuleResolutionKind::Unknown:
    case ModuleResolutionKind::Classic:
    case ModuleResolutionKind::Node10:
      switch (getEmitModuleKind(options)) {
        case ModuleKind::Node16:
        case ModuleKind::Node18:
        case ModuleKind::Node20:
          return ModuleResolutionKind::Node16;
        case ModuleKind::NodeNext:
          return ModuleResolutionKind::NodeNext;
        default:
          return ModuleResolutionKind::Bundler;
      }
    default:
      return options.moduleResolution;
  }
}

ModuleDetectionKind getEmitModuleDetectionKind(const CompilerOptions& options) {
  if (options.moduleDetection != ModuleDetectionKind::None) {
    return options.moduleDetection;
  }
  ModuleKind moduleKind = getEmitModuleKind(options);
  if (ModuleKind::Node16 <= moduleKind && moduleKind <= ModuleKind::NodeNext) {
    return ModuleDetectionKind::Force;
  }
  return ModuleDetectionKind::Auto;
}

bool getResolvePackageJsonExports(const CompilerOptions& options) {
  return isTrueOrUnknown(options.resolvePackageJsonExports);
}

bool getResolvePackageJsonImports(const CompilerOptions& options) {
  return isTrueOrUnknown(options.resolvePackageJsonImports);
}

bool getAllowImportingTsExtensions(const CompilerOptions& options) {
  return isTrue(options.allowImportingTsExtensions) || isTrue(options.rewriteRelativeImportExtensions);
}

bool allowImportingTsExtensionsFrom(const CompilerOptions& options, const tspath::RootedFilePath& fileName) {
  return getAllowImportingTsExtensions(options) || fileName.isDeclarationFile();
}

bool getResolveJsonModule(const CompilerOptions& options) {
  if (options.resolveJsonModule != Tristate::Unknown) {
    return options.resolveJsonModule == Tristate::True;
  }
  switch (getEmitModuleKind(options)) {
    // TODO in 6.0: add Node16/Node18
    case ModuleKind::Node20:
    case ModuleKind::NodeNext:
      return true;
    default:
      break;
  }
  return getModuleResolutionKind(options) == ModuleResolutionKind::Bundler;
}

bool shouldPreserveConstEnums(const CompilerOptions& options) {
  return options.preserveConstEnums == Tristate::True || getIsolatedModules(options);
}

bool getAllowJS(const CompilerOptions& options) {
  if (options.allowJs != Tristate::Unknown) {
    return options.allowJs == Tristate::True;
  }
  return options.checkJs == Tristate::True;
}

bool getJSXTransformEnabled(const CompilerOptions& options) {
  JsxEmit jsx = options.jsx;
  return jsx == JsxEmit::React || jsx == JsxEmit::ReactJSX || jsx == JsxEmit::ReactJSXDev;
}

bool getStrictOptionValue(const CompilerOptions& options, Tristate value) {
  if (value != Tristate::Unknown) {
    return value == Tristate::True;
  }
  return options.strict != Tristate::False;
}

std::pair<std::vector<tspath::RootedDirectoryPath>, bool> getEffectiveTypeRoots(
    const CompilerOptions& options, const tspath::RootedDirectoryPath& currentDirectory) {
  if (!options.typeRoots.isNil()) {
    return {std::vector<tspath::RootedDirectoryPath>(options.typeRoots.begin(), options.typeRoots.end()), true};
  }
  tspath::RootedDirectoryPath baseDir;
  if (!options.configFilePath.empty()) {
    baseDir = options.configFilePath.directory();
  } else {
    baseDir = currentDirectory;
    TSPP_ASSERT(!baseDir.empty(), "cannot get effective type roots without a config file path or current directory");
  }
  std::vector<tspath::RootedDirectoryPath> typeRoots;
  baseDir.forEachAncestorDirectory([&](const tspath::RootedDirectoryPath& dir) {
    typeRoots.push_back(dir.resolveDirectory("node_modules/@types"));
    return false;
  });
  return {std::move(typeRoots), false};
}

bool usesWildcardTypes(const CompilerOptions& options) {
  return std::find(options.types.begin(), options.types.end(), "*") != options.types.end();
}

bool getIsolatedModules(const CompilerOptions& options) {
  return options.isolatedModules == Tristate::True || options.verbatimModuleSyntax == Tristate::True;
}

bool isIncremental(const CompilerOptions& options) { return isTrue(options.incremental) || isTrue(options.composite); }

bool getEmitStandardClassFields(const CompilerOptions& options) {
  return options.useDefineForClassFields != Tristate::False && getEmitScriptTarget(options) >= ScriptTarget::ES2022;
}

bool getUseDefineForClassFields(const CompilerOptions& options) {
  if (options.useDefineForClassFields == Tristate::Unknown) {
    return getEmitScriptTarget(options) >= ScriptTarget::ES2022;
  }
  return options.useDefineForClassFields == Tristate::True;
}

bool getEmitDeclarations(const CompilerOptions& options) {
  return isTrue(options.declaration) || isTrue(options.composite);
}

bool getAreDeclarationMapsEnabled(const CompilerOptions& options) {
  return options.declarationMap == Tristate::True && getEmitDeclarations(options);
}

const Slice<tspath::RootedDirectoryPath>& getEffectiveRootDirs(const CompilerOptions& options) {
  return options.rootDirs;
}

tspath::RootedDirectoryPath getPathsBasePath(const CompilerOptions& options,
                                             const tspath::RootedDirectoryPath& currentDirectory) {
  if (options.paths == nullptr || options.paths->size() == 0) {
    return {};
  }
  if (!options.pathsBasePath.empty()) {
    return options.pathsBasePath;
  }
  return currentDirectory;
}

bool isNonNodeESM(ModuleKind moduleKind) {
  return moduleKind >= ModuleKind::ES2015 && moduleKind <= ModuleKind::ESNext;
}

bool supportsImportAttributes(ModuleKind moduleKind) {
  return (ModuleKind::Node18 <= moduleKind && moduleKind <= ModuleKind::NodeNext) ||
         moduleKind == ModuleKind::Preserve || moduleKind == ModuleKind::ESNext;
}

bool supportsDeferredImports(ModuleKind moduleKind) {
  return moduleKind == ModuleKind::ESNext || moduleKind == ModuleKind::Preserve;
}

bool supportsSourcePhaseImports(ModuleKind moduleKind) {
  return moduleKind == ModuleKind::ESNext || moduleKind == ModuleKind::NodeNext || moduleKind == ModuleKind::Preserve;
}

bool isNodeCoreModule(std::string_view moduleName) {
  if (moduleName.starts_with("node:")) {
    if (moduleName == "node:quic" || moduleName == "node:sea" || moduleName == "node:sqlite" ||
        moduleName == "node:test" || moduleName == "node:test/reporters") {
      return true;
    }
    moduleName.remove_prefix(5);
  }
  static constexpr std::string_view kUnprefixed[] = {
      "assert",
      "assert/strict",
      "async_hooks",
      "buffer",
      "child_process",
      "cluster",
      "console",
      "constants",
      "crypto",
      "dgram",
      "diagnostics_channel",
      "dns",
      "dns/promises",
      "domain",
      "events",
      "fs",
      "fs/promises",
      "http",
      "http2",
      "https",
      "inspector",
      "inspector/promises",
      "module",
      "net",
      "os",
      "path",
      "path/posix",
      "path/win32",
      "perf_hooks",
      "process",
      "punycode",
      "querystring",
      "readline",
      "readline/promises",
      "repl",
      "stream",
      "stream/consumers",
      "stream/promises",
      "stream/web",
      "string_decoder",
      "sys",
      "timers",
      "timers/promises",
      "tls",
      "trace_events",
      "tty",
      "url",
      "util",
      "util/types",
      "v8",
      "vm",
      "wasi",
      "worker_threads",
      "zlib",
  };
  for (std::string_view entry : kUnprefixed) {
    if (entry == moduleName) {
      return true;
    }
  }
  return false;
}

std::string toString(ModuleKind value) {
  switch (value) {
    case ModuleKind::None:
      return "None";
    case ModuleKind::CommonJS:
      return "CommonJS";
    case ModuleKind::AMD:
      return "AMD";
    case ModuleKind::UMD:
      return "UMD";
    case ModuleKind::System:
      return "System";
    case ModuleKind::ES2015:
      return "ES2015";
    case ModuleKind::ES2020:
      return "ES2020";
    case ModuleKind::ES2022:
      return "ES2022";
    case ModuleKind::ESNext:
      return "ESNext";
    case ModuleKind::Node16:
      return "Node16";
    case ModuleKind::Node18:
      return "Node18";
    case ModuleKind::Node20:
      return "Node20";
    case ModuleKind::NodeNext:
      return "NodeNext";
    case ModuleKind::Preserve:
      return "Preserve";
  }
  return "ModuleKind(" + std::to_string(static_cast<int32_t>(value)) + ")";
}

std::string toString(ScriptTarget value) {
  static constexpr std::array<std::string_view, 14> names{"None",   "ES5",    "ES2015", "ES2016", "ES2017",
                                                          "ES2018", "ES2019", "ES2020", "ES2021", "ES2022",
                                                          "ES2023", "ES2024", "ES2025", "ES2026"};
  auto i = static_cast<int32_t>(value);
  if (i >= 0 && i < static_cast<int32_t>(names.size())) {
    return std::string(names[static_cast<size_t>(i)]);
  }
  if (value == ScriptTarget::ESNext) {
    return "ESNext";
  }
  if (value == ScriptTarget::JSON) {
    return "JSON";
  }
  return "ScriptTarget(" + std::to_string(i) + ")";
}

std::string_view toString(ModuleResolutionKind value) {
  switch (value) {
    case ModuleResolutionKind::Unknown:
      break;
    case ModuleResolutionKind::Classic:
      return "Classic";
    case ModuleResolutionKind::Node10:
      return "Node10";
    case ModuleResolutionKind::Node16:
      return "Node16";
    case ModuleResolutionKind::NodeNext:
      return "NodeNext";
    case ModuleResolutionKind::Bundler:
      return "Bundler";
  }
  fatal("should not use zero value of ModuleResolutionKind");
}

std::string_view toString(JsxEmit value) {
  switch (value) {
    case JsxEmit::None:
      break;
    case JsxEmit::Preserve:
      return "preserve";
    case JsxEmit::React:
      return "react";
    case JsxEmit::ReactNative:
      return "react-native";
    case JsxEmit::ReactJSX:
      return "react-jsx";
    case JsxEmit::ReactJSXDev:
      return "react-jsxdev";
  }
  fatal("should not use zero value of JsxEmit");
}

std::optional<ModuleResolutionKind> moduleKindToModuleResolutionKind(ModuleKind kind) {
  if (kind == ModuleKind::Node16) {
    return ModuleResolutionKind::Node16;
  }
  if (kind == ModuleKind::NodeNext) {
    return ModuleResolutionKind::NodeNext;
  }
  return std::nullopt;
}

}  // namespace tspp::core
