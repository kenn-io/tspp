// Port of tsc/internal/compiler/includeprocessor.go.

#include <algorithm>

#include "compiler/compiler.hpp"
#include "diagnostics/messages.gen.hpp"

namespace tspp::compiler {

size_t IncludeProcessor::ReasonDiagnosticKeyHash::operator()(const ReasonDiagnosticKey& key) const noexcept {
  size_t h = std::hash<const void*>{}(key.reason);
  h ^= std::hash<bool>{}(key.relativeFileName) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  h ^= std::hash<std::string>{}(key.relativeTo.asString()) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h;
}

ast::DiagnosticsCollection& IncludeProcessor::getDiagnostics(Program& p) {
  std::call_once(computedDiagnosticsOnce_, [&] {
    computedDiagnostics_ = std::make_unique<ast::DiagnosticsCollection>();
    // The processing diagnostics vector may grow while they are explained (Go ranges over the slice header it
    // read first), so iterate by index up to the size at the start.
    const std::vector<ProcessingDiagnosticPtr>& processingDiagnostics =
        p.processedFiles().fileIncludeData.processingDiagnostics;
    size_t count = processingDiagnostics.size();
    for (size_t i = 0; i < count; ++i) {
      computedDiagnostics_->add(toDiagnostic(*processingDiagnostics[i], p));
    }
    for (const auto& [path, resolutions] : p.processedFiles().resolvedModules) {
      for (const auto& [key, resolvedModule] : resolutions) {
        for (const ast::DiagnosticPtr& diag : resolvedModule->resolutionDiagnostics) {
          computedDiagnostics_->add(diag);
        }
      }
    }
    for (const auto& [path, typeResolutions] : p.processedFiles().typeResolutionsInFile) {
      for (const auto& [key, resolvedTypeRef] : typeResolutions) {
        for (const ast::DiagnosticPtr& diag : resolvedTypeRef->resolutionDiagnostics) {
          computedDiagnostics_->add(diag);
        }
      }
    }
  });
  return *computedDiagnostics_;
}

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

std::shared_ptr<const ReferenceFileLocation> IncludeProcessor::getReferenceLocation(const FileIncludeReasonPtr& r,
                                                                                    Program& program) {
  if (std::optional<std::shared_ptr<const ReferenceFileLocation>> existing = reasonToReferenceLocation_.load(r.get())) {
    return *existing;
  }
  return reasonToReferenceLocation_.loadOrStore(r.get(), getReferencedLocation(*r, program)).first;
}

ast::Node* IncludeProcessor::getCompilerOptionsObjectLiteralSyntax(Program& program) {
  std::call_once(compilerOptionsSyntaxOnce_, [&] {
    const tsoptions::ParsedCommandLine& config = program.commandLine();
    if (config.configFile != nullptr) {
      ast::Node* compilerOptionsProperty = tsoptions::forEachTsConfigPropArray(
          config.configFile->sourceFile.get(), "compilerOptions", [](ast::Node* property) { return property; });
      if (compilerOptionsProperty != nullptr) {
        ast::Node* initializer = compilerOptionsProperty->asPropertyAssignment()->initializer;
        if (initializer != nullptr && ast::isObjectLiteralExpression(initializer)) {
          compilerOptionsSyntax_ = initializer;
        }
      }
    }
  });
  return compilerOptionsSyntax_;
}

ast::DiagnosticPtr IncludeProcessor::getRelatedInfo(const FileIncludeReasonPtr& r, Program& program) {
  if (std::optional<ast::DiagnosticPtr> existing = includeReasonToRelatedInfo_.load(r.get())) {
    return *existing;
  }
  return includeReasonToRelatedInfo_.loadOrStore(r.get(), toRelatedInfo(r, program)).first;
}

std::vector<ast::DiagnosticPtr> IncludeProcessor::explainRedirectAndImpliedFormat(
    Program& program, const tspath::PathKey& filePath,
    const std::function<std::string(const tspath::RootedFilePath&)>& toFileName) {
  if (std::optional<std::vector<ast::DiagnosticPtr>> existing = redirectAndFileFormat_.load(filePath)) {
    return *existing;
  }
  const ProcessedFiles& processed = program.processedFiles();
  tspath::RootedFilePath fileName;
  ast::SourceFile* sourceFile = nullptr;
  const RedirectsFile* redirectsFile = nullptr;
  if (auto it = processed.redirectFilesByPath.find(filePath); it != processed.redirectFilesByPath.end()) {
    redirectsFile = it->second.get();
    fileName = redirectsFile->fileName;
  } else {
    sourceFile = program.getSourceFileByPath(filePath);
    if (sourceFile == nullptr) {
      return {};
    }
    fileName = sourceFile->fileName();
  }
  std::vector<ast::DiagnosticPtr> result;
  if (tspath::RootedFilePath source = program.getSourceOfProjectReferenceIfOutputIncluded(fileName, filePath);
      source != fileName) {
    result.push_back(
        ast::newCompilerDiagnostic(diagnostics::File_is_output_of_project_reference_source_0, {toFileName(source)}));
  }

  if (redirectsFile != nullptr) {
    ast::SourceFile* targetFile = program.getSourceFileByPath(redirectsFile->target);
    result.push_back(
        ast::newCompilerDiagnostic(diagnostics::File_redirects_to_file_0, {toFileName(targetFile->fileName())}));
  }

  if (sourceFile != nullptr && ast::isExternalOrCommonJSModule(sourceFile)) {
    const ast::SourceFileMetaData& metaData = program.getSourceFileMetaData(filePath);
    switch (program.getImpliedNodeFormatForEmit(fileName, filePath)) {
      case core::ModuleKind::ESNext:
        if (metaData.packageJsonType == "module") {
          result.push_back(ast::newCompilerDiagnostic(
              diagnostics::File_is_ECMAScript_module_because_0_has_field_type_with_value_module,
              {toFileName(metaData.packageJsonDirectory.resolveFile("package.json"))}));
        }
        break;
      case core::ModuleKind::CommonJS:
        if (!metaData.packageJsonType.empty()) {
          result.push_back(ast::newCompilerDiagnostic(
              diagnostics::File_is_CommonJS_module_because_0_has_field_type_whose_value_is_not_module,
              {toFileName(metaData.packageJsonDirectory.resolveFile("package.json"))}));
        } else if (!metaData.packageJsonDirectory.empty()) {
          result.push_back(
              ast::newCompilerDiagnostic(diagnostics::File_is_CommonJS_module_because_0_does_not_have_field_type,
                                         {toFileName(metaData.packageJsonDirectory.resolveFile("package.json"))}));
        } else {
          result.push_back(
              ast::newCompilerDiagnostic(diagnostics::File_is_CommonJS_module_because_package_json_was_not_found));
        }
        break;
      default:
        break;
    }
  }

  return redirectAndFileFormat_.loadOrStore(filePath, std::move(result)).first;
}

}  // namespace tspp::compiler
