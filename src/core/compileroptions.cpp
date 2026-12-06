// Port of tsc/internal/core/compileroptions.go (the functions ported so far).

#include "core/compileroptions.hpp"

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

bool getIsolatedModules(const CompilerOptions& options) {
  return options.isolatedModules == Tristate::True || options.verbatimModuleSyntax == Tristate::True;
}

bool isIncremental(const CompilerOptions& options) { return isTrue(options.incremental) || isTrue(options.composite); }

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

}  // namespace tspp::core
