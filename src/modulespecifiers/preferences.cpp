// Port of tsc/internal/modulespecifiers/preferences.go.
#include "core/assert.hpp"
#include "modulespecifiers/internal.hpp"

namespace tspp::modulespecifiers {
namespace {
using Ending = ModuleSpecifierEnding;
using EndingPref = ImportModuleSpecifierEndingPreference;
bool usesExtensionsOnImports(ast::SourceFile* file) {
  for (auto* ref : file->imports) {
    auto text = ref->text();
    if (tspath::pathIsRelative(text) &&
        !tspath::fileExtensionIsOneOf(text, tspath::extensionsNotSupportingExtensionlessResolution)) {
      return tspath::hasTSFileExtension(text) || tspath::hasJSFileExtension(text);
    }
  }
  return false;
}

Ending inferPreference(core::ResolutionMode mode, ast::SourceFile* sourceFile, bool nodeNext) {
  bool usesJsExtensions = false;
  for (auto* ref : sourceFile->imports) {
    auto path = ref->text();
    if (!tspath::pathIsRelative(path) || (nodeNext && mode == core::resolutionModeCommonJS) ||
        tspath::fileExtensionIsOneOf(path, tspath::extensionsNotSupportingExtensionlessResolution)) {
      continue;
    }
    if (tspath::hasTSFileExtension(path)) {
      return Ending::TsExtension;
    }
    if (tspath::hasJSFileExtension(path)) {
      usesJsExtensions = true;
    }
  }
  return usesJsExtensions ? Ending::JsExtension : Ending::Minimal;
}

Ending getModuleSpecifierEndingPreference(EndingPref pref, core::ResolutionMode mode,
                                          const core::CompilerOptions& options, ast::SourceFile* sourceFile) {
  const auto resolution = core::getModuleResolutionKind(options);
  const bool nodeNext =
      core::ModuleResolutionKind::Node16 <= resolution && resolution <= core::ModuleResolutionKind::NodeNext;
  if (pref == EndingPref::Js || (mode == core::resolutionModeESM && nodeNext)) {
    if (core::getAllowImportingTsExtensions(options) &&
        inferPreference(mode, sourceFile, nodeNext) != Ending::JsExtension) {
      return Ending::TsExtension;
    }
    return Ending::JsExtension;
  }
  if (pref == EndingPref::Minimal) {
    return Ending::Minimal;
  }
  if (pref == EndingPref::Index) {
    return Ending::Index;
  }
  if (!core::getAllowImportingTsExtensions(options)) {
    return usesExtensionsOnImports(sourceFile) ? Ending::JsExtension : Ending::Minimal;
  }
  return inferPreference(mode, sourceFile, nodeNext);
}

std::vector<Ending> getAllowedEndingsInPreferredOrder(UserPreferences prefs, ModuleSpecifierGenerationHost& host,
                                                      const core::CompilerOptions& options, ast::SourceFile* file,
                                                      core::ResolutionMode syntaxMode) {
  auto mode = syntaxMode != core::resolutionModeNone ? syntaxMode : host.getDefaultResolutionModeForFile(file);
  auto preferred = getModuleSpecifierEndingPreference(prefs.importModuleSpecifierEnding, mode, options, file);
  auto resolution = core::getModuleResolutionKind(options);
  bool allowTs = core::allowImportingTsExtensionsFrom(options, file->fileName());
  if (mode == core::resolutionModeESM && resolution >= core::ModuleResolutionKind::Node16 &&
      resolution <= core::ModuleResolutionKind::NodeNext) {
    if (allowTs) {
      return {Ending::TsExtension, Ending::JsExtension};
    }
    return {Ending::JsExtension};
  }
  switch (preferred) {
    case Ending::JsExtension:
      if (allowTs) {
        return {preferred, Ending::TsExtension, Ending::Minimal, Ending::Index};
      }
      return {preferred, Ending::Minimal, Ending::Index};
    case Ending::TsExtension:
      return {preferred, Ending::Minimal, Ending::JsExtension, Ending::Index};
    case Ending::Index:
      if (allowTs) {
        return {preferred, Ending::Minimal, Ending::TsExtension, Ending::JsExtension};
      }
      return {preferred, Ending::Minimal, Ending::JsExtension};
    case Ending::Minimal:
      if (allowTs) {
        return {preferred, Ending::Index, Ending::TsExtension, Ending::JsExtension};
      }
      return {preferred, Ending::Index, Ending::JsExtension};
  }
  core::fatal("invalid module specifier ending");
}
}  // namespace
ModuleSpecifierPreferences getModuleSpecifierPreferences(UserPreferences prefs, ModuleSpecifierGenerationHost& host,
                                                         const core::CompilerOptions& options, ast::SourceFile* file) {
  RelativePreferenceKind relativePreference = RelativePreferenceKind::Shortest;
  switch (prefs.importModuleSpecifierPreference) {
    case ImportModuleSpecifierPreference::Relative:
      relativePreference = RelativePreferenceKind::Relative;
      break;
    case ImportModuleSpecifierPreference::NonRelative:
      relativePreference = RelativePreferenceKind::NonRelative;
      break;
    case ImportModuleSpecifierPreference::ProjectRelative:
      relativePreference = RelativePreferenceKind::ExternalNonRelative;
      break;
    case ImportModuleSpecifierPreference::Shortest:
      break;
  }
  return {relativePreference, [prefs, &host, &options, file](core::ResolutionMode mode) {
            return getAllowedEndingsInPreferredOrder(prefs, host, options, file, mode);
          }};
}
}  // namespace tspp::modulespecifiers
