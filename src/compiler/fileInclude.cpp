// Port of tsc/internal/compiler/fileInclude.go (the include reasons; explaining them in diagnostics is not ported).

#include "compiler/compiler.hpp"

namespace tspp::compiler {

FileIncludeReasonPtr newReferencedFileIncludeReason(FileIncludeKind kind, const tspath::PathKey& file, int index,
                                                    SyntheticImportKind synthetic) {
  auto reason = std::make_shared<FileIncludeReason>();
  reason->kind = kind;
  reason->referencedFile = ReferencedFileData{.file = file, .index = index, .synthetic = synthetic};
  return reason;
}

}  // namespace tspp::compiler
