// Port of tsc/internal/compiler/program.go (the functions ported so far).

#include <algorithm>

#include "compiler/loader.hpp"
#include "core/tristate.hpp"
#include "diagnostics/messages.gen.hpp"

namespace tspp::compiler {

bool ProgramOptions::canUseProjectReferenceSource() const {
  return useSourceOfProjectReference &&
         !core::isTrue(config->compilerOptions()->disableSourceOfProjectReferenceRedirect);
}

Program::~Program() = default;

std::unique_ptr<Program> Program::newProgram(const ProgramOptions& opts) {
  std::unique_ptr<Program> p(new Program());
  p->opts_ = opts;
  p->caseSensitivity_ = opts.host->fs().caseSensitivity();
  p->processed_ = processAllProgramFiles(p->opts_, p->singleThreaded(), p->resolutionData_);
  // Go then creates the checker pool, verifies the compiler options and collects content mapper diagnostics; tspp
  // has not ported those yet.
  return p;
}

std::vector<ast::DiagnosticPtr> Program::getConfigFileParsingDiagnostics() const {
  // Go ParsedCommandLine.GetConfigFileParsingDiagnostics.
  const tsoptions::ParsedCommandLine& config = *opts_.config;
  std::vector<ast::DiagnosticPtr> result;
  if (config.configFile != nullptr) {
    result = config.configFile->sourceFile->diagnostics;
  }
  result.insert(result.end(), config.errors.begin(), config.errors.end());
  return result;
}

bool Program::singleThreaded() const {
  return core::isTrue(core::defaultIfUnknown(opts_.singleThreaded, options().singleThreaded));
}

std::vector<ast::DiagnosticPtr> Program::collectDiagnostics(
    ast::SourceFile* sourceFile,
    const std::function<std::vector<ast::DiagnosticPtr>(ast::SourceFile*)>& collect) const {
  std::vector<ast::DiagnosticPtr> result;
  if (sourceFile != nullptr) {
    result = collect(sourceFile);
  } else {
    for (ast::SourceFile* file : processed_.files) {
      std::vector<ast::DiagnosticPtr> diagnostics = collect(file);
      result.insert(result.end(), diagnostics.begin(), diagnostics.end());
    }
  }
  // Go filterAndSortDiagnostics also drops unnecessary-code diagnostics that a content mapper's span map hides.
  return sortAndDeduplicateDiagnostics(std::move(result));
}

namespace {

std::vector<ast::DiagnosticPtr> getAdditionalJSSyntacticDiagnostics(ast::SourceFile* file,
                                                                    const core::CompilerOptions& options);

}  // namespace

std::vector<ast::DiagnosticPtr> Program::getSyntacticDiagnostics(ast::SourceFile* sourceFile) const {
  return collectDiagnostics(sourceFile, [this](ast::SourceFile* file) {
    std::vector<ast::DiagnosticPtr> diags = file->diagnostics;
    diags.insert(diags.end(), file->jsDiagnostics.begin(), file->jsDiagnostics.end());
    // Go adds the content mapper module format diagnostic here; tspp runs no content mappers.
    // For JS files that won't be checked by the checker (no checkJs/ts-check), we need
    // program-level syntactic checks that require compiler options. This mirrors Strada's
    // getJSSyntacticDiagnosticsForFile in program.ts.
    if (ast::isSourceFileJS(file) && !ast::isCheckJSEnabledForFile(file, options())) {
      std::vector<ast::DiagnosticPtr> additional = getAdditionalJSSyntacticDiagnostics(file, options());
      diags.insert(diags.end(), additional.begin(), additional.end());
    }
    return diags;
  });
}

namespace {

// getAdditionalJSSyntacticDiagnostics produces option-dependent syntactic diagnostics for JS files
// that aren't covered by the parser or the checker. Go prunes the walk to subtrees containing decorators, which only
// saves time.
std::vector<ast::DiagnosticPtr> getAdditionalJSSyntacticDiagnostics(ast::SourceFile* file,
                                                                    const core::CompilerOptions& options) {
  if (core::isTrue(options.experimentalDecorators)) {
    return {};
  }
  std::vector<ast::DiagnosticPtr> diags;
  // Parameter decorators are only valid with experimentalDecorators. Without it,
  // the checker would report this, but the checker doesn't run on unchecked JS files.
  auto walk = [&](auto& self, ast::Node* node) -> bool {
    if (node->kind == ast::Kind::Parameter && ast::hasSyntacticModifier(node, ast::ModifierFlags::Decorator)) {
      for (ast::Node* modifier : node->modifierNodes()) {
        if (ast::isDecorator(modifier)) {
          diags.push_back(ast::newDiagnostic(file, modifier->loc, diagnostics::Decorators_are_not_valid_here));
          break;
        }
      }
    }
    node->forEachChild([&self](ast::Node* child) { return self(self, child); });
    return false;
  };
  file->forEachChild([&walk](ast::Node* child) { return walk(walk, child); });
  return diags;
}

// Remove duplicate diagnostics and, for sequences of diagnostics that differ only by related information,
// create a single diagnostic with sorted and deduplicated related information.
std::vector<ast::DiagnosticPtr> compactAndMergeRelatedInfos(std::vector<ast::DiagnosticPtr> diagnostics) {
  if (diagnostics.size() < 2) {
    return diagnostics;
  }
  size_t i = 0;
  size_t j = 0;
  while (i < diagnostics.size()) {
    ast::DiagnosticPtr d = diagnostics[i];
    size_t n = 1;
    while (i + n < diagnostics.size() && ast::equalDiagnosticsNoRelatedInfo(*d, *diagnostics[i + n])) {
      n++;
    }
    if (n > 1) {
      std::vector<ast::DiagnosticPtr> relatedInfos;
      bool any = false;
      for (size_t k = 0; k < n; ++k) {
        std::span<const ast::DiagnosticPtr> related = diagnostics[i + k]->relatedInformation();
        any = any || !related.empty();
        relatedInfos.insert(relatedInfos.end(), related.begin(), related.end());
      }
      if (any) {
        std::sort(relatedInfos.begin(), relatedInfos.end(),
                  [](const ast::DiagnosticPtr& a, const ast::DiagnosticPtr& b) {
                    return ast::compareDiagnostics(*a, *b) < 0;
                  });
        relatedInfos.erase(std::unique(relatedInfos.begin(), relatedInfos.end(),
                                       [](const ast::DiagnosticPtr& a, const ast::DiagnosticPtr& b) {
                                         return ast::equalDiagnostics(*a, *b);
                                       }),
                           relatedInfos.end());
        auto clone = std::make_shared<ast::Diagnostic>(*d);
        clone->setRelatedInfo(std::move(relatedInfos));
        d = std::move(clone);
      }
    }
    diagnostics[j] = d;
    i += n;
    j++;
  }
  diagnostics.resize(j);
  return diagnostics;
}

}  // namespace

std::vector<ast::DiagnosticPtr> sortAndDeduplicateDiagnostics(std::vector<ast::DiagnosticPtr> diagnostics) {
  // Go slices.SortFunc is not stable; equal diagnostics are merged below, so their order does not matter.
  std::stable_sort(
      diagnostics.begin(), diagnostics.end(),
      [](const ast::DiagnosticPtr& a, const ast::DiagnosticPtr& b) { return ast::compareDiagnostics(*a, *b) < 0; });
  return compactAndMergeRelatedInfos(std::move(diagnostics));
}

}  // namespace tspp::compiler
