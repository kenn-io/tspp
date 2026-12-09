#pragma once

// Port of tsc/internal/core/compileroptions.go: CompilerOptions' methods, as free functions taking the options (the
// struct itself is generated in options.gen.hpp). The functions ported so far.

#include <optional>
#include <string>
#include <string_view>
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
bool allowImportingTsExtensionsFrom(const CompilerOptions& options, const tspath::RootedFilePath& fileName);
bool getResolveJsonModule(const CompilerOptions& options);
bool shouldPreserveConstEnums(const CompilerOptions& options);
bool getAllowJS(const CompilerOptions& options);
bool getJSXTransformEnabled(const CompilerOptions& options);
bool getStrictOptionValue(const CompilerOptions& options, Tristate value);
// Go GetEffectiveTypeRoots: the type roots and whether they came from the typeRoots option.
std::pair<std::vector<tspath::RootedDirectoryPath>, bool> getEffectiveTypeRoots(
    const CompilerOptions& options, const tspath::RootedDirectoryPath& currentDirectory);
bool usesWildcardTypes(const CompilerOptions& options);
bool getIsolatedModules(const CompilerOptions& options);
bool isIncremental(const CompilerOptions& options);
bool getEmitStandardClassFields(const CompilerOptions& options);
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

// Go's String methods: ModuleKind's and ScriptTarget's from stringer (the constant names), ModuleResolutionKind's and
// JsxEmit's from options_generated.go (which panic on the zero value; these stop with core::fatal).
std::string toString(ModuleKind value);
std::string toString(ScriptTarget value);
std::string_view toString(ModuleResolutionKind value);
std::string_view toString(JsxEmit value);
// Go ModuleKindToModuleResolutionKind.
std::optional<ModuleResolutionKind> moduleKindToModuleResolutionKind(ModuleKind kind);

// Go ModuleKind.IsNonNodeESM / Supports* / NodeCoreModules.
bool isNonNodeESM(ModuleKind moduleKind);
bool supportsImportAttributes(ModuleKind moduleKind);
bool supportsDeferredImports(ModuleKind moduleKind);
bool supportsSourcePhaseImports(ModuleKind moduleKind);
bool isNodeCoreModule(std::string_view moduleName);

}  // namespace tspp::core
