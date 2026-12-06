// Port of tsc/internal/compiler/fileInclude.go: why a file is in the program, as diagnostics.

#include "compiler/compiler.hpp"
#include "core/assert.hpp"
#include "core/compileroptions.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/scanner.hpp"

namespace tspp::compiler {

FileIncludeReasonPtr newReferencedFileIncludeReason(FileIncludeKind kind, const tspath::PathKey& file, int index,
                                                    SyntheticImportKind synthetic) {
  auto reason = std::make_shared<FileIncludeReason>();
  reason->kind = kind;
  reason->referencedFile = ReferencedFileData{.file = file, .index = index, .synthetic = synthetic};
  return reason;
}

std::string ReferenceFileLocation::text() const {
  if (node != nullptr) {
    if (!ast::positionIsSynthesized(node->pos()) && !ast::positionIsSynthesized(node->end())) {
      int32_t start = scanner::skipTrivia(file->text, node->pos());
      return std::string(file->text.substr(static_cast<size_t>(start), static_cast<size_t>(node->end() - start)));
    }
    return "\"" + std::string(node->text()) + "\"";
  }
  return std::string(file->text.substr(static_cast<size_t>(ref->pos()), static_cast<size_t>(ref->end() - ref->pos())));
}

ast::DiagnosticPtr ReferenceFileLocation::diagnosticAt(const diagnostics::Message& message,
                                                       std::vector<std::string> args) const {
  if (node != nullptr) {
    return tsoptions::createDiagnosticForNodeInSourceFile(file, node, message, std::move(args));
  }
  return ast::newDiagnostic(file, static_cast<const core::TextRange&>(*ref), message, std::move(args));
}

std::shared_ptr<const ReferenceFileLocation> getReferencedLocation(const FileIncludeReason& r, Program& program) {
  const ReferencedFileData& ref = *r.referencedFile;
  ast::SourceFile* file = program.getSourceFileByPath(ref.file);
  auto location = std::make_shared<ReferenceFileLocation>();
  location->file = file;
  switch (r.kind) {
    case FileIncludeKind::Import: {
      ast::Node* specifier = nullptr;
      bool isSynthetic = ref.synthetic != SyntheticImportKind::None;
      const ProcessedFiles& processed = program.processedFiles();
      if (ref.synthetic == SyntheticImportKind::Helpers) {
        auto it = processed.importHelpersImportSpecifiers.find(ref.file);
        TSPP_ASSERT(it != processed.importHelpersImportSpecifiers.end(), "importHelpers reason without its import");
        specifier = it->second;
      } else if (ref.synthetic == SyntheticImportKind::JSXRuntime) {
        auto it = processed.jsxRuntimeImportSpecifiers.find(ref.file);
        TSPP_ASSERT(it != processed.jsxRuntimeImportSpecifiers.end(), "JSX runtime reason without its import");
        specifier = it->second->specifier;
      } else if (static_cast<size_t>(ref.index) < file->imports.size()) {
        specifier = file->imports[static_cast<size_t>(ref.index)];
      } else {
        int augIndex = static_cast<int>(file->imports.size());
        for (ast::Node* imp : file->moduleAugmentations) {
          if (imp->kind == ast::Kind::StringLiteral) {
            if (augIndex == ref.index) {
              specifier = imp;
              break;
            }
            augIndex++;
          }
        }
      }
      module::ResolvedModulePtr resolution = program.getResolvedModuleFromModuleSpecifier(file, specifier);
      location->node = specifier;
      location->packageId = resolution->packageId;
      location->isSynthetic = isSynthetic;
      return location;
    }
    case FileIncludeKind::ReferenceFile:
      location->ref = &file->referencedFiles[static_cast<size_t>(ref.index)];
      return location;
    case FileIncludeKind::TypeReferenceDirective:
      location->ref = &file->typeReferenceDirectives[static_cast<size_t>(ref.index)];
      return location;
    case FileIncludeKind::LibReferenceDirective:
      location->ref = &file->libReferenceDirectives[static_cast<size_t>(ref.index)];
      return location;
    default:
      core::fatal("unknown reason");
  }
}

namespace {

ast::DiagnosticPtr computeDiagnostic(const FileIncludeReasonPtr& r, Program& program,
                                     const std::function<std::string(const tspath::RootedFilePath&)>& toFileName);
ast::DiagnosticPtr computeReferenceFileDiagnostic(
    const FileIncludeReasonPtr& r, Program& program,
    const std::function<std::string(const tspath::RootedFilePath&)>& toFileName);
ast::DiagnosticPtr computeReferenceFileRelatedInfo(const FileIncludeReasonPtr& r, Program& program);

}  // namespace

ast::DiagnosticPtr toDiagnostic(const FileIncludeReasonPtr& r, Program& program, bool relativeFileName,
                                const tspath::RootedDirectoryPath& relativeTo) {
  IncludeProcessor::ReasonDiagnosticKey key{
      .reason = r.get(), .relativeFileName = relativeFileName, .relativeTo = relativeTo};
  if (std::optional<ast::DiagnosticPtr> diagnostic = program.includeProcessor().reasonDiagnostics.load(key)) {
    return *diagnostic;
  }
  ast::DiagnosticPtr diagnostic = computeDiagnostic(r, program, [&](const tspath::RootedFilePath& fileName) {
    if (relativeFileName) {
      if (tspath::RelativePath relativePath;
          program.caseSensitivity().relativePathFromDirectory(relativeTo, fileName, relativePath)) {
        return relativePath.asString();
      }
    }
    return fileName.asString();
  });
  return program.includeProcessor().reasonDiagnostics.loadOrStore(key, diagnostic).first;
}

namespace {

ast::DiagnosticPtr computeDiagnostic(const FileIncludeReasonPtr& r, Program& program,
                                     const std::function<std::string(const tspath::RootedFilePath&)>& toFileName) {
  if (r->isReferencedFile()) {
    return computeReferenceFileDiagnostic(r, program, toFileName);
  }
  const tsoptions::ParsedCommandLine& config = program.commandLine();
  switch (r->kind) {
    case FileIncludeKind::RootFile:
      if (config.configFile != nullptr) {
        const tspath::RootedFilePath& fileName = config.fileNames()[static_cast<size_t>(r->index)];
        if (std::string matchedFileSpec = config.getMatchedFileSpec(fileName); !matchedFileSpec.empty()) {
          return ast::newCompilerDiagnostic(diagnostics::Part_of_files_list_in_tsconfig_json,
                                            {matchedFileSpec, toFileName(fileName)});
        }
        if (auto [matchedIncludeSpec, isDefaultIncludeSpec] = config.getMatchedIncludeSpec(fileName);
            !matchedIncludeSpec.empty()) {
          if (isDefaultIncludeSpec) {
            return ast::newCompilerDiagnostic(
                diagnostics::Matched_by_default_include_pattern_Asterisk_Asterisk_Slash_Asterisk);
          }
          return ast::newCompilerDiagnostic(diagnostics::Matched_by_include_pattern_0_in_1,
                                            {matchedIncludeSpec, toFileName(config.configName())});
        }
      }
      return ast::newCompilerDiagnostic(diagnostics::Root_file_specified_for_compilation);
    case FileIncludeKind::AutomaticTypeDirectiveFile: {
      const AutomaticTypeDirectiveFileData& data = *r->automaticTypeDirective;
      if (!core::usesWildcardTypes(program.options())) {
        if (!data.packageId.name.empty()) {
          return ast::newCompilerDiagnostic(
              diagnostics::Entry_point_of_type_library_0_specified_in_compilerOptions_with_packageId_1,
              {data.typeReference, data.packageId.toString()});
        }
        return ast::newCompilerDiagnostic(diagnostics::Entry_point_of_type_library_0_specified_in_compilerOptions,
                                          {data.typeReference});
      }
      if (!data.packageId.name.empty()) {
        return ast::newCompilerDiagnostic(diagnostics::Entry_point_for_implicit_type_library_0_with_packageId_1,
                                          {data.typeReference, data.packageId.toString()});
      }
      return ast::newCompilerDiagnostic(diagnostics::Entry_point_for_implicit_type_library_0, {data.typeReference});
    }
    case FileIncludeKind::LibFile:
      // Go asLibFileIndex: the index is meaningful unless this is the default lib.
      if (!r->isDefaultLib) {
        return ast::newCompilerDiagnostic(diagnostics::Library_0_specified_in_compilerOptions,
                                          {program.options().lib[static_cast<size_t>(r->index)]});
      }
      // ScriptTarget's String is never empty.
      return ast::newCompilerDiagnostic(diagnostics::Default_library_for_target_0,
                                        {core::toString(core::getEmitScriptTarget(program.options()))});
    default:
      core::fatal("unknown reason");
  }
}

ast::DiagnosticPtr computeReferenceFileDiagnostic(
    const FileIncludeReasonPtr& r, Program& program,
    const std::function<std::string(const tspath::RootedFilePath&)>& toFileName) {
  std::shared_ptr<const ReferenceFileLocation> referenceLocation =
      program.includeProcessor().getReferenceLocation(r, program);
  std::string referenceText = referenceLocation->text();
  std::string fileName = toFileName(referenceLocation->file->fileName());
  const module::PackageId& packageId = referenceLocation->packageId;
  switch (r->kind) {
    case FileIncludeKind::Import:
      if (!referenceLocation->isSynthetic) {
        if (!packageId.name.empty()) {
          return ast::newCompilerDiagnostic(diagnostics::Imported_via_0_from_file_1_with_packageId_2,
                                            {referenceText, fileName, packageId.toString()});
        }
        return ast::newCompilerDiagnostic(diagnostics::Imported_via_0_from_file_1, {referenceText, fileName});
      }
      if (r->referencedFile->synthetic == SyntheticImportKind::Helpers) {
        if (!packageId.name.empty()) {
          return ast::newCompilerDiagnostic(
              diagnostics::
                  Imported_via_0_from_file_1_with_packageId_2_to_import_importHelpers_as_specified_in_compilerOptions,
              {referenceText, fileName, packageId.toString()});
        }
        return ast::newCompilerDiagnostic(
            diagnostics::Imported_via_0_from_file_1_to_import_importHelpers_as_specified_in_compilerOptions,
            {referenceText, fileName});
      }
      if (!packageId.name.empty()) {
        return ast::newCompilerDiagnostic(
            diagnostics::Imported_via_0_from_file_1_with_packageId_2_to_import_jsx_and_jsxs_factory_functions,
            {referenceText, fileName, packageId.toString()});
      }
      return ast::newCompilerDiagnostic(
          diagnostics::Imported_via_0_from_file_1_to_import_jsx_and_jsxs_factory_functions, {referenceText, fileName});
    case FileIncludeKind::ReferenceFile:
      return ast::newCompilerDiagnostic(diagnostics::Referenced_via_0_from_file_1, {referenceText, fileName});
    case FileIncludeKind::TypeReferenceDirective:
      if (!packageId.name.empty()) {
        return ast::newCompilerDiagnostic(diagnostics::Type_library_referenced_via_0_from_file_1_with_packageId_2,
                                          {referenceText, fileName, packageId.toString()});
      }
      return ast::newCompilerDiagnostic(diagnostics::Type_library_referenced_via_0_from_file_1,
                                        {referenceText, fileName});
    case FileIncludeKind::LibReferenceDirective:
      return ast::newCompilerDiagnostic(diagnostics::Library_referenced_via_0_from_file_1, {referenceText, fileName});
    default:
      core::fatal("unknown reason");
  }
}

}  // namespace

ast::DiagnosticPtr toRelatedInfo(const FileIncludeReasonPtr& r, Program& program) {
  if (r->isReferencedFile()) {
    return computeReferenceFileRelatedInfo(r, program);
  }
  const tsoptions::ParsedCommandLine& config = program.commandLine();
  if (config.configFile == nullptr) {
    return nullptr;
  }
  ast::SourceFile* configSourceFile = config.configFile->sourceFile.get();
  switch (r->kind) {
    case FileIncludeKind::RootFile: {
      const tspath::RootedFilePath& fileName = config.fileNames()[static_cast<size_t>(r->index)];
      if (std::string matchedFileSpec = config.getMatchedFileSpec(fileName); !matchedFileSpec.empty()) {
        if (ast::Node* filesNode =
                tsoptions::getTsConfigPropArrayElementValue(configSourceFile, "files", matchedFileSpec)) {
          return tsoptions::createDiagnosticForNodeInSourceFile(
              configSourceFile, filesNode, diagnostics::File_is_matched_by_files_list_specified_here);
        }
      } else if (auto [matchedIncludeSpec, isDefaultIncludeSpec] = config.getMatchedIncludeSpec(fileName);
                 !matchedIncludeSpec.empty() && !isDefaultIncludeSpec) {
        if (ast::Node* includeNode =
                tsoptions::getTsConfigPropArrayElementValue(configSourceFile, "include", matchedIncludeSpec)) {
          return tsoptions::createDiagnosticForNodeInSourceFile(
              configSourceFile, includeNode, diagnostics::File_is_matched_by_include_pattern_specified_here);
        }
      }
      break;
    }
    case FileIncludeKind::AutomaticTypeDirectiveFile:
      if (!core::usesWildcardTypes(program.options())) {
        const AutomaticTypeDirectiveFileData& data = *r->automaticTypeDirective;
        if (ast::Node* typesSyntax = tsoptions::getOptionsSyntaxByArrayElementValue(
                program.includeProcessor().getCompilerOptionsObjectLiteralSyntax(program), "types",
                data.typeReference)) {
          return tsoptions::createDiagnosticForNodeInSourceFile(
              configSourceFile, typesSyntax, diagnostics::File_is_entry_point_of_type_library_specified_here);
        }
      }
      break;
    case FileIncludeKind::LibFile:
      if (!r->isDefaultLib) {
        if (ast::Node* libSyntax = tsoptions::getOptionsSyntaxByArrayElementValue(
                program.includeProcessor().getCompilerOptionsObjectLiteralSyntax(program), "lib",
                program.options().lib[static_cast<size_t>(r->index)])) {
          return tsoptions::createDiagnosticForNodeInSourceFile(configSourceFile, libSyntax,
                                                                diagnostics::File_is_library_specified_here);
        }
      } else {
        std::string target = core::toString(core::getEmitScriptTarget(program.options()));
        if (ast::Node* targetValueSyntax = tsoptions::forEachPropertyAssignment(
                program.includeProcessor().getCompilerOptionsObjectLiteralSyntax(program), "target",
                tsoptions::getCallbackForFindingPropertyAssignmentByValue(target))) {
          return tsoptions::createDiagnosticForNodeInSourceFile(
              configSourceFile, targetValueSyntax, diagnostics::File_is_default_library_for_target_specified_here);
        }
      }
      break;
    case FileIncludeKind::ContentMapperSupplemental:
      return nullptr;
    default:
      core::fatal("unknown reason");
  }
  return nullptr;
}

namespace {

ast::DiagnosticPtr computeReferenceFileRelatedInfo(const FileIncludeReasonPtr& r, Program& program) {
  std::shared_ptr<const ReferenceFileLocation> referenceLocation =
      program.includeProcessor().getReferenceLocation(r, program);
  if (referenceLocation->isSynthetic) {
    return nullptr;
  }
  switch (r->kind) {
    case FileIncludeKind::Import:
      return referenceLocation->diagnosticAt(diagnostics::File_is_included_via_import_here);
    case FileIncludeKind::ReferenceFile:
      return referenceLocation->diagnosticAt(diagnostics::File_is_included_via_reference_here);
    case FileIncludeKind::TypeReferenceDirective:
      return referenceLocation->diagnosticAt(diagnostics::File_is_included_via_type_library_reference_here);
    case FileIncludeKind::LibReferenceDirective:
      return referenceLocation->diagnosticAt(diagnostics::File_is_included_via_library_reference_here);
    default:
      core::fatal("unknown reason");
  }
}

}  // namespace

}  // namespace tspp::compiler
