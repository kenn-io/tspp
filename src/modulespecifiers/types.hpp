#pragma once

// Port of tsc/internal/modulespecifiers/types.go, for compiler and declaration builder clients.
#include "core/compileroptions.hpp"
#include "module/module.hpp"
#include "outputpaths/outputpaths.hpp"
#include "symlinks/knownsymlinks.hpp"

namespace tspp::ast {
struct Symbol;
struct Node;
}  // namespace tspp::ast
namespace tspp::tsoptions {
struct SourceOutputAndProjectReference;
}
namespace tspp::modulespecifiers {

struct CheckerShape {
  std::function<ast::Symbol*(ast::Node*)> getSymbolAtLocation;
  std::function<ast::Symbol*(ast::Symbol*)> getAliasedSymbol;
};
enum class ResultKind { None, NodeModules, Paths, Redirect, Relative, Ambient };
struct ModuleSpecifiersResult {
  std::vector<tspath::ModuleSpecifier> specifiers;
  ResultKind kind = ResultKind::None;
  ast::Symbol* ambientModuleSymbol = nullptr;
};
struct ModulePath {
  tspath::RootedFilePath fileName;
  bool isInNodeModules = false;
  bool isRedirect = false;
};

class ModuleSpecifierGenerationHost : public outputpaths::OutputPathsHost {
 public:
  virtual const symlinks::KnownSymlinks& getSymlinkCache() = 0;
  virtual tspath::RootedDirectoryPath getGlobalTypingsCacheLocation() const = 0;
  virtual tspath::RootedDirectoryPath baseDirectory() const = 0;
  virtual tsoptions::SourceOutputAndProjectReference* getProjectReferenceFromSource(const tspath::PathKey&) const = 0;
  virtual std::span<const tspath::RootedFilePath> getRedirectTargets(const tspath::PathKey&) const = 0;
  virtual tspath::RootedFilePath getSourceOfProjectReferenceIfOutputIncluded(const tspath::RootedFilePath&,
                                                                             const tspath::PathKey&) const = 0;
  virtual bool fileExists(const tspath::RootedFilePath&) const = 0;
  virtual tspath::RootedDirectoryPath getNearestAncestorDirectoryWithPackageJson(
      const tspath::RootedDirectoryPath&) const = 0;
  virtual packagejson::InfoCacheEntryPtr getPackageJsonInfo(const tspath::RootedFilePath&) const = 0;
  virtual core::ResolutionMode getDefaultResolutionModeForFile(ast::SourceFile*) const = 0;
  virtual module::ResolvedModulePtr getResolvedModuleFromModuleSpecifier(ast::SourceFile*, ast::Node*) const = 0;
  virtual core::ResolutionMode getModeForUsageLocation(ast::SourceFile*, ast::Node*) const = 0;
};

enum class ImportModuleSpecifierPreference { Shortest, ProjectRelative, Relative, NonRelative };
enum class ImportModuleSpecifierEndingPreference { None, Minimal, Index, Js };
struct UserPreferences {
  ImportModuleSpecifierPreference importModuleSpecifierPreference = ImportModuleSpecifierPreference::Shortest;
  ImportModuleSpecifierEndingPreference importModuleSpecifierEnding = ImportModuleSpecifierEndingPreference::None;
};
struct ModuleSpecifierOptions {
  core::ResolutionMode overrideImportMode = core::resolutionModeNone;
};
enum class RelativePreferenceKind { Relative, NonRelative, Shortest, ExternalNonRelative };
enum class ModuleSpecifierEnding { Minimal, Index, JsExtension, TsExtension };
enum class MatchingMode { Exact, Directory, Pattern };
}  // namespace tspp::modulespecifiers
