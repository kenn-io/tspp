// Port of tsc/internal/compiler/includeprocessor.go (recording processing diagnostics; turning them into program
// diagnostics is not ported).

#include <algorithm>

#include "compiler/compiler.hpp"
#include "diagnostics/messages.gen.hpp"

namespace tspp::compiler {

void FileIncludeData::addProcessingDiagnosticsForFileCasing(const tspath::PathKey& file,
                                                            const std::string& existingCasing,
                                                            const std::string& currentCasing,
                                                            const FileIncludeReasonPtr& reason) {
  auto explanation = std::make_shared<IncludeExplainingDiagnostic>();
  explanation->file = file;
  explanation->diagnosticReason = reason;
  bool hasReferencedReason = false;
  if (auto it = fileIncludeReasons.find(file); it != fileIncludeReasons.end()) {
    hasReferencedReason = std::any_of(it->second.begin(), it->second.end(),
                                      [](const FileIncludeReasonPtr& r) { return r->isReferencedFile(); });
  }
  if ((reason == nullptr || !reason->isReferencedFile()) && hasReferencedReason) {
    explanation->message = &diagnostics::Already_included_file_name_0_differs_from_file_name_1_only_in_casing;
    explanation->args = {existingCasing, currentCasing};
  } else {
    explanation->message = &diagnostics::File_name_0_differs_from_already_included_file_name_1_only_in_casing;
    explanation->args = {currentCasing, existingCasing};
  }
  auto d = std::make_shared<ProcessingDiagnostic>();
  d->kind = ProcessingDiagnosticKind::ExplainingFileInclude;
  d->explanation = std::move(explanation);
  addProcessingDiagnostic(std::move(d));
}

}  // namespace tspp::compiler
