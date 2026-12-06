#pragma once

// Port of tsc/internal/core/compileroptions.go: CompilerOptions' methods, as free functions taking the options (the
// struct itself is generated in options.gen.hpp). The functions ported so far.

#include <utility>
#include <vector>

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
// Go GetEffectiveTypeRoots: the type roots and whether they came from the typeRoots option.
std::pair<std::vector<tspath::RootedDirectoryPath>, bool> getEffectiveTypeRoots(
    const CompilerOptions& options, const tspath::RootedDirectoryPath& currentDirectory);
bool usesWildcardTypes(const CompilerOptions& options);
bool getIsolatedModules(const CompilerOptions& options);
bool isIncremental(const CompilerOptions& options);
bool getUseDefineForClassFields(const CompilerOptions& options);
bool getEmitDeclarations(const CompilerOptions& options);
bool getAreDeclarationMapsEnabled(const CompilerOptions& options);
const Slice<tspath::RootedDirectoryPath>& getEffectiveRootDirs(const CompilerOptions& options);
tspath::RootedDirectoryPath getPathsBasePath(const CompilerOptions& options,
                                             const tspath::RootedDirectoryPath& currentDirectory);

// Go ResolutionMode: ModuleKind::None, CommonJS or ESNext.
using ResolutionMode = ModuleKind;
inline constexpr ResolutionMode resolutionModeNone = ModuleKind::None;
inline constexpr ResolutionMode resolutionModeCommonJS = ModuleKind::CommonJS;
inline constexpr ResolutionMode resolutionModeESM = ModuleKind::ESNext;

// Go ModuleKind.IsNonNodeESM.
bool isNonNodeESM(ModuleKind moduleKind);

}  // namespace tspp::core
