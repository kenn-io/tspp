// Port of tsc/internal/compiler/processingDiagnostic.go.

#include <algorithm>
#include <unordered_set>

#include "compiler/compiler.hpp"
#include "core/core.hpp"
#include "diagnostics/messages.gen.hpp"

namespace tspp::compiler {

namespace {

ast::DiagnosticPtr createDiagnosticExplainingFile(const ProcessingDiagnostic& d, Program& program);

}  // namespace

ast::DiagnosticPtr toDiagnostic(const ProcessingDiagnostic& d, Program& program) {
  switch (d.kind) {
    case ProcessingDiagnosticKind::UnknownReference: {
      const FileIncludeReasonPtr& ref = d.reason;
      std::shared_ptr<const ReferenceFileLocation> loc = getReferencedLocation(*ref, program);
      switch (ref->kind) {
        case FileIncludeKind::TypeReferenceDirective:
          return loc->diagnosticAt(diagnostics::Cannot_find_type_definition_file_for_0, {loc->ref->fileName});
        case FileIncludeKind::LibReferenceDirective: {
          std::string libName = tspath::toFileNameLowerCase(loc->ref->fileName);
          std::string_view unqualifiedLibName = libName;
          if (unqualifiedLibName.starts_with("lib.")) {
            unqualifiedLibName.remove_prefix(4);
          }
          if (unqualifiedLibName.ends_with(".d.ts")) {
            unqualifiedLibName.remove_suffix(5);
          }
          std::string suggestion = core::getSpellingSuggestionForStrings(unqualifiedLibName, tsoptions::libs());
          return loc->diagnosticAt(!suggestion.empty() ? diagnostics::Cannot_find_lib_definition_for_0_Did_you_mean_1
                                                       : diagnostics::Cannot_find_lib_definition_for_0,
                                   {libName, suggestion});
        }
        default:
          core::fatal("unknown include kind");
      }
    }
    case ProcessingDiagnosticKind::ExplainingFileInclude:
      return createDiagnosticExplainingFile(d, program);
  }
  core::fatal("unknown processingDiagnosticKind");
}

namespace {

ast::DiagnosticPtr createDiagnosticExplainingFile(const ProcessingDiagnostic& d, Program& program) {
  const IncludeExplainingDiagnostic& diag = *d.explanation;
  std::optional<std::vector<ast::DiagnosticPtr>> includeDetails;
  std::vector<ast::DiagnosticPtr> relatedInfo;
  std::vector<ast::DiagnosticPtr> redirectInfo;
  FileIncludeReasonPtr preferredLocation;
  std::unordered_set<const FileIncludeReason*> seenReasons;
  IncludeProcessor& includeProcessor = program.includeProcessor();
  auto isNonSyntheticReference = [&](const FileIncludeReasonPtr& reason) {
    return reason != nullptr && reason->isReferencedFile() &&
           !includeProcessor.getReferenceLocation(reason, program)->isSynthetic;
  };
  if (isNonSyntheticReference(diag.diagnosticReason)) {
    preferredLocation = diag.diagnosticReason;
  }

  auto processRelatedInfo = [&](const FileIncludeReasonPtr& includeReason) {
    if (preferredLocation == nullptr && isNonSyntheticReference(includeReason)) {
      preferredLocation = includeReason;
    } else if (preferredLocation != includeReason) {
      if (ast::DiagnosticPtr info = includeProcessor.getRelatedInfo(includeReason, program)) {
        relatedInfo.push_back(std::move(info));
      }
    }
  };
  auto processInclude = [&](const FileIncludeReasonPtr& includeReason) {
    if (!seenReasons.insert(includeReason.get()).second) {
      return;
    }
    if (!includeDetails.has_value()) {
      includeDetails.emplace();
    }
    includeDetails->push_back(toDiagnostic(includeReason, program, false, tspath::RootedDirectoryPath()));
    processRelatedInfo(includeReason);
  };

  // !!! todo sheetal caching

  if (!diag.file.empty()) {
    const auto& reasons = program.processedFiles().fileIncludeData.fileIncludeReasons;
    includeDetails.emplace();
    if (auto it = reasons.find(diag.file); it != reasons.end()) {
      for (const FileIncludeReasonPtr& reason : it->second) {
        processInclude(reason);
      }
    }
    redirectInfo = includeProcessor.explainRedirectAndImpliedFormat(
        program, diag.file, [](const tspath::RootedFilePath& fileName) { return fileName.asString(); });
  }
  if (diag.diagnosticReason != nullptr) {
    processInclude(diag.diagnosticReason);
  }
  std::vector<ast::DiagnosticPtr> chain;
  bool hasChain = false;
  if (includeDetails.has_value() && (preferredLocation == nullptr || seenReasons.size() != 1)) {
    ast::DiagnosticPtr fileReason = ast::newCompilerDiagnostic(diagnostics::The_file_is_in_the_program_because_Colon);
    fileReason->setMessageChain(std::move(*includeDetails));
    chain.push_back(std::move(fileReason));
    hasChain = true;
  }
  if (!redirectInfo.empty()) {
    chain.insert(chain.end(), redirectInfo.begin(), redirectInfo.end());
    hasChain = true;
  }

  ast::DiagnosticPtr result;
  if (preferredLocation != nullptr) {
    result = includeProcessor.getReferenceLocation(preferredLocation, program)->diagnosticAt(*diag.message, diag.args);
  }
  if (result == nullptr) {
    result = ast::newCompilerDiagnostic(*diag.message, diag.args);
  }
  if (hasChain) {
    result->setMessageChain(std::move(chain));
  }
  if (!relatedInfo.empty()) {
    result->setRelatedInfo(std::move(relatedInfo));
  }
  return result;
}

}  // namespace

}  // namespace tspp::compiler
