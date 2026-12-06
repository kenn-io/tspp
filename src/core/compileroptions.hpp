#pragma once

// Port of tsc/internal/core/compileroptions.go: CompilerOptions' methods, as free functions taking the options (the
// struct itself is generated in options.gen.hpp). The functions ported so far.

#include "core/options.gen.hpp"

namespace tspp::core {

ScriptTarget getEmitScriptTarget(const CompilerOptions& options);
ModuleKind getEmitModuleKind(const CompilerOptions& options);
ModuleResolutionKind getModuleResolutionKind(const CompilerOptions& options);
ModuleDetectionKind getEmitModuleDetectionKind(const CompilerOptions& options);
bool getResolvePackageJsonExports(const CompilerOptions& options);
bool getResolvePackageJsonImports(const CompilerOptions& options);
bool getAllowImportingTsExtensions(const CompilerOptions& options);
bool getResolveJsonModule(const CompilerOptions& options);
bool shouldPreserveConstEnums(const CompilerOptions& options);
bool getAllowJS(const CompilerOptions& options);
bool getIsolatedModules(const CompilerOptions& options);
bool isIncremental(const CompilerOptions& options);
bool getUseDefineForClassFields(const CompilerOptions& options);
bool getEmitDeclarations(const CompilerOptions& options);
bool getAreDeclarationMapsEnabled(const CompilerOptions& options);
const Slice<tspath::RootedDirectoryPath>& getEffectiveRootDirs(const CompilerOptions& options);
tspath::RootedDirectoryPath getPathsBasePath(const CompilerOptions& options,
                                             const tspath::RootedDirectoryPath& currentDirectory);

}  // namespace tspp::core
