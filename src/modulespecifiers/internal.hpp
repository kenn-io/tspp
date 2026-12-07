#pragma once

#include <algorithm>
#include "ast/ast.hpp"
#include "modulespecifiers/specifiers.hpp"

namespace tspp::modulespecifiers {

struct NodeModulePathParts {
  tspath::RootedDirectoryPath topLevelNodeModulesSearchRoot, topLevelNodeModulesDirectory, packageRootDirectory;
  std::string packageName;
  tspath::RelativePath packageRelativePath;
  bool hasNestedNodeModules = false;
  bool isDirectNodeModulesFile = false;
};
struct ModuleSpecifierPreferences {
  RelativePreferenceKind relativePreference;
  std::function<std::vector<ModuleSpecifierEnding>(core::ResolutionMode)> getAllowedEndingsInPreferredOrder;
};
ModuleSpecifierPreferences getModuleSpecifierPreferences(UserPreferences prefs, ModuleSpecifierGenerationHost& host,
                                                         const core::CompilerOptions& options,
                                                         ast::SourceFile* importingFile);
int countPathComponents(std::string_view path);
int comparePathsByRedirect(const ModulePath& a, const ModulePath& b, tspath::CaseSensitivity sensitivity);
bool pathIsBareSpecifier(const tspath::ModuleSpecifier& path);
std::string getJSExtensionForDeclarationFileExtension(std::string_view ext);
std::string tryGetRealFileNameForNonJSDeclarationFileName(std::string_view fileName);
std::string getJSExtensionForFile(std::string_view name, const core::CompilerOptions& options);
bool tryGetAnyFileFromPath(ModuleSpecifierGenerationHost& host, const tspath::RootedFilePath& path);
std::vector<tspath::RelativePath> getPathsRelativeToRootDirs(const tspath::RootedFilePath& path,
                                                             const core::Slice<tspath::RootedDirectoryPath>& roots,
                                                             tspath::CaseSensitivity sensitivity);
std::string resolvePathPatternIfInSameVolume(std::string_view path, const tspath::RootedDirectoryPath& directory,
                                             tspath::CaseSensitivity sensitivity);
bool packageJsonPathsAreEqual(const tspath::RootedDirectoryPath& a, const tspath::RootedDirectoryPath& b,
                              tspath::CaseSensitivity sensitivity);
bool prefersTsExtension(const std::vector<ModuleSpecifierEnding>& endings);
std::string replaceFirstStar(std::string_view s, std::string_view replacement);
std::optional<NodeModulePathParts> getNodeModulePathParts(const tspath::RootedFilePath& fileName);
bool containsIgnoredPath(const tspath::RootedFilePath& path);
std::vector<ModulePath> getEachFileNameOfModule(const tspath::RootedFilePath& importingFile,
                                                const tspath::RootedFilePath& importedFile,
                                                ModuleSpecifierGenerationHost& host, bool preferSymlinks);
tspath::ModuleSpecifier processEnding(const tspath::ModuleSpecifier& specifier,
                                      const tspath::RootedFilePath& sourceFileName,
                                      const std::vector<ModuleSpecifierEnding>& endings,
                                      const core::CompilerOptions& options, ModuleSpecifierGenerationHost& host);
bool isPackageMainFile(const tspath::RootedFilePath& file, const tspath::RootedDirectoryPath& packageRoot,
                       std::string_view mainFileRelative, std::string_view packageType,
                       tspath::CaseSensitivity sensitivity);
std::string tryGetModuleNameFromExportsOrImports(
    const core::CompilerOptions& options, ModuleSpecifierGenerationHost& host, const tspath::RootedFilePath& target,
    const tspath::RootedDirectoryPath& directory, std::string_view name, const packagejson::ExportsOrImports& exports,
    const std::vector<std::string>& conditions, MatchingMode mode, bool isImports, bool preferTsExtension);
}  // namespace tspp::modulespecifiers
