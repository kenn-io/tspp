// Port of tsc/internal/module/util.go (the functions ported so far).

#include "ast/ast.hpp"
#include "core/compileroptions.hpp"
#include "core/tristate.hpp"
#include "core/version.hpp"
#include "diagnostics/messages.gen.hpp"
#include "module/module.hpp"
#include "semver/semver.hpp"

namespace tspp::module {

namespace {

int moveToNextDirectorySeparatorIfAvailable(std::string_view path, int prevSeparatorIndex, bool isFolder);

tspath::RootedDirectoryPath parseNodeModulePackageRoot(std::string_view path, bool isDirectory) {
  size_t idx = path.rfind("/node_modules/");
  if (idx == std::string_view::npos) {
    return {};
  }
  auto indexAfterNodeModules = static_cast<int>(idx + std::string_view("/node_modules/").size());
  int indexAfterPackageName = moveToNextDirectorySeparatorIfAvailable(path, indexAfterNodeModules, isDirectory);
  if (path[static_cast<size_t>(indexAfterNodeModules)] == '@') {
    indexAfterPackageName = moveToNextDirectorySeparatorIfAvailable(path, indexAfterPackageName, isDirectory);
  }
  return tspath::rootedDirectoryPathFromAbsolute(path.substr(0, static_cast<size_t>(indexAfterPackageName)));
}

// resolver.go's moveToNextDirectorySeparatorIfAvailable.
int moveToNextDirectorySeparatorIfAvailable(std::string_view path, int prevSeparatorIndex, bool isFolder) {
  int offset = prevSeparatorIndex + 1;
  int nextSeparatorIndex = -1;
  if (offset <= static_cast<int>(path.size())) {
    size_t found = path.substr(static_cast<size_t>(offset)).find('/');
    nextSeparatorIndex = found == std::string_view::npos ? -1 : static_cast<int>(found);
  }
  if (nextSeparatorIndex == -1) {
    if (isFolder) {
      return static_cast<int>(path.size());
    }
    return prevSeparatorIndex;
  }
  return nextSeparatorIndex + offset;
}

}  // namespace

bool isApplicableVersionedTypesKey(std::string_view key) {
  static const semver::Version typeScriptVersion = semver::mustParse(core::version());
  if (!key.starts_with("types@")) {
    return false;
  }
  semver::VersionRange range;
  if (!semver::tryParseVersionRange(key.substr(std::string_view("types@").size()), range)) {
    return false;
  }
  return range.test(typeScriptVersion);
}

tspath::RootedDirectoryPath nodeModulePackageRootForFile(const tspath::RootedFilePath& resolved) {
  return parseNodeModulePackageRoot(resolved.asString(), false /*isDirectory*/);
}

std::pair<std::string, std::string> parsePackageName(std::string_view moduleName) {
  size_t idx = moduleName.find('/');
  if (!moduleName.empty() && moduleName[0] == '@') {
    // Go: offset := idx + 1, which is 0 when there is no '/'.
    size_t offset = idx == std::string_view::npos ? 0 : idx + 1;
    size_t next = moduleName.substr(offset).find('/');
    idx = next == std::string_view::npos ? std::string_view::npos : next + offset;
  }
  if (idx == std::string_view::npos) {
    return {std::string(moduleName), ""};
  }
  return {std::string(moduleName.substr(0, idx)), std::string(moduleName.substr(idx + 1))};
}

std::string mangleScopedPackageName(std::string_view packageName) {
  if (!packageName.empty() && packageName[0] == '@') {
    size_t idx = packageName.find('/');
    if (idx == std::string_view::npos) {
      return std::string(packageName);
    }
    return std::string(packageName.substr(1, idx - 1)) + "__" + std::string(packageName.substr(idx + 1));
  }
  return std::string(packageName);
}

std::string getPackageNameFromTypesPackageName(std::string_view name) {
  if (!name.starts_with("@types/")) return std::string(name);
  name.remove_prefix(7);
  auto separator = name.find("__");
  if (separator == name.npos) return std::string(name);
  return "@" + std::string(name.substr(0, separator)) + "/" + std::string(name.substr(separator + 2));
}

int comparePatternKeys(std::string_view a, std::string_view b) {
  size_t aPatternIndex = a.find('*');
  size_t bPatternIndex = b.find('*');
  size_t baseLenA = aPatternIndex == std::string_view::npos ? a.size() : aPatternIndex + 1;
  size_t baseLenB = bPatternIndex == std::string_view::npos ? b.size() : bPatternIndex + 1;
  if (baseLenA > baseLenB) {
    return -1;
  }
  if (baseLenB > baseLenA) {
    return 1;
  }
  if (aPatternIndex == std::string_view::npos) {
    return 1;
  }
  if (bPatternIndex == std::string_view::npos) {
    return -1;
  }
  if (a.size() > b.size()) {
    return -1;
  }
  if (b.size() > a.size()) {
    return 1;
  }
  return 0;
}

const diagnostics::Message* getResolutionDiagnostic(const core::CompilerOptions& options,
                                                    const ResolvedModule& resolvedModule, const ast::SourceFile& file) {
  auto needJsx = [&]() -> const diagnostics::Message* {
    if (options.jsx != core::JsxEmit::None) {
      return nullptr;
    }
    return &diagnostics::Module_0_was_resolved_to_1_but_jsx_is_not_set;
  };
  auto needAllowJs = [&]() -> const diagnostics::Message* {
    if (core::getAllowJS(options) || !core::isTrue(core::defaultIfUnknown(options.noImplicitAny, options.strict))) {
      return nullptr;
    }
    return &diagnostics::Could_not_find_a_declaration_file_for_module_0_1_implicitly_has_an_any_type;
  };
  auto needResolveJsonModule = [&]() -> const diagnostics::Message* {
    if (core::getResolveJsonModule(options)) {
      return nullptr;
    }
    return &diagnostics::Module_0_was_resolved_to_1_but_resolveJsonModule_is_not_used;
  };
  auto needAllowArbitraryExtensions = [&]() -> const diagnostics::Message* {
    if (file.isDeclarationFile || core::isTrue(options.allowArbitraryExtensions)) {
      return nullptr;
    }
    return &diagnostics::Module_0_was_resolved_to_1_but_allowArbitraryExtensions_is_not_set;
  };

  if (resolvedModule.resolvedUsingExtraExtensions) {
    return nullptr;
  }

  const std::string& extension = resolvedModule.extension;
  if (extension == tspath::extensionTs || extension == tspath::extensionDts || extension == tspath::extensionMts ||
      extension == tspath::extensionDmts || extension == tspath::extensionCts || extension == tspath::extensionDcts) {
    // These are always allowed.
    return nullptr;
  }
  if (extension == tspath::extensionTsx) {
    return needJsx();
  }
  if (extension == tspath::extensionJsx) {
    if (const diagnostics::Message* message = needJsx(); message != nullptr) {
      return message;
    }
    return needAllowJs();
  }
  if (extension == tspath::extensionJs || extension == tspath::extensionMjs || extension == tspath::extensionCjs) {
    return needAllowJs();
  }
  if (extension == tspath::extensionJson) {
    return needResolveJsonModule();
  }
  return needAllowArbitraryExtensions();
}

std::string_view tryGetJSExtensionForFile(std::string_view name, const core::CompilerOptions& options) {
  auto ext = tspath::tryGetExtensionFromPath(name);
  if (ext == ".ts" || ext == ".d.ts") return ".js";
  if (ext == ".tsx") return options.jsx == core::JsxEmit::Preserve ? ".jsx" : ".js";
  if (ext == ".js" || ext == ".jsx" || ext == ".json") return ext;
  if (ext == ".mts" || ext == ".mjs" || ext == ".d.mts") return ".mjs";
  if (ext == ".cts" || ext == ".cjs" || ext == ".d.cts") return ".cjs";
  return {};
}

}  // namespace tspp::module
