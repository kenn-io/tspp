// Port of tsc/internal/tsoptions/errors.go.

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "gostd/strings.hpp"
#include "scanner/scanner.hpp"
#include "tsoptions/tsoptions.hpp"

namespace tspp::tsoptions {

namespace {

std::string formatEnumTypeKeys(const CommandLineOption* opt, std::vector<std::string> keys) {
  if (const auto* deprecated = opt->deprecatedKeys()) {
    std::erase_if(keys, [&](const std::string& key) { return deprecated->contains(key); });
  }
  std::string result = "'";
  for (size_t i = 0; i < keys.size(); ++i) {
    if (i > 0) {
      result += "', '";
    }
    result += keys[i];
  }
  return result + "'";
}

}  // namespace

DiagnosticPtr createDiagnosticForInvalidEnumType(const CommandLineOption* opt, ast::SourceFile* sourceFile,
                                                 ast::Node* node) {
  std::vector<std::string> namesOfType = opt->enumMap()->keys();
  std::string stringNames = formatEnumTypeKeys(opt, std::move(namesOfType));
  std::string optName = "--" + std::string(opt->name);
  return createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(
      sourceFile, node, diagnostics::Argument_for_0_option_must_be_Colon_1, {optName, stringNames});
}

std::string getCompilerOptionValueTypeString(const CommandLineOption* option) {
  switch (option->kind) {
    case CommandLineOptionKind::ListOrElement:
      return getCompilerOptionValueTypeString(option->elements()) + " or Array";
    case CommandLineOptionKind::List:
      return "Array";
    default:
      return std::string(kindName(option->kind));
  }
}

DiagnosticPtr createUnknownOptionError(std::string_view unknownOption,
                                       const diagnostics::Message* unknownOptionDiagnostic,
                                       std::string_view unknownOptionErrorText, ast::Node* node,
                                       ast::SourceFile* sourceFile, const AlternateModeDiagnostics* alternateMode,
                                       const diagnostics::Message* unknownDidYouMeanDiagnostic,
                                       const CommandLineOptionNameMap* optionsNameMap) {
  if (alternateMode != nullptr && alternateMode->optionsNameMap != nullptr) {
    const CommandLineOption* otherOption = alternateMode->optionsNameMap->get(gostd::strings::toLower(unknownOption));
    if (otherOption != nullptr) {
      // tscbuildoption
      const diagnostics::Message* diagnostic = alternateMode->diagnostic;
      if (otherOption->name == "build") {
        diagnostic = &diagnostics::Option_build_must_be_the_first_command_line_argument;
      }
      return createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(sourceFile, node, *diagnostic,
                                                                     {std::string(unknownOption)});
    }
  }
  if (unknownOptionErrorText.empty()) {
    unknownOptionErrorText = unknownOption;
  }
  if (unknownDidYouMeanDiagnostic != nullptr && optionsNameMap != nullptr) {
    if (const CommandLineOption* possibleOption = optionsNameMap->getSpellingSuggestion(unknownOption)) {
      return createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(
          sourceFile, node, *unknownDidYouMeanDiagnostic,
          {std::string(unknownOptionErrorText), std::string(possibleOption->name)});
    }
  }
  return createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(sourceFile, node, *unknownOptionDiagnostic,
                                                                 {std::string(unknownOptionErrorText)});
}

DiagnosticPtr createDiagnosticForNodeInSourceFile(ast::SourceFile* sourceFile, ast::Node* node,
                                                  const diagnostics::Message& message, std::vector<std::string> args) {
  // Go dereferences node unconditionally and panics when it is nil (as for a config like `[{"files": []}]`).
  TSPP_ASSERT(node != nullptr, "createDiagnosticForNodeInSourceFile: nil node");
  return ast::newDiagnostic(sourceFile,
                            core::TextRange(scanner::skipTrivia(sourceFile->text, node->pos()), node->end()), message,
                            std::move(args));
}

DiagnosticPtr createDiagnosticForNodeInSourceFileOrCompilerDiagnostic(ast::SourceFile* sourceFile, ast::Node* node,
                                                                      const diagnostics::Message& message,
                                                                      std::vector<std::string> args) {
  if (sourceFile != nullptr && node != nullptr) {
    return createDiagnosticForNodeInSourceFile(sourceFile, node, message, std::move(args));
  }
  return ast::newCompilerDiagnostic(message, std::move(args));
}

const diagnostics::Message* extraKeyDiagnostics(std::string_view s) {
  if (s == "compilerOptions") {
    return &diagnostics::Unknown_compiler_option_0;
  }
  if (s == "typeAcquisition") {
    return &diagnostics::Unknown_type_acquisition_option_0;
  }
  if (s == "buildOptions") {
    return &diagnostics::Unknown_build_option_0;
  }
  return nullptr;
}

const diagnostics::Message* extraKeyDidYouMeanDiagnostics(std::string_view s) {
  if (s == "compilerOptions") {
    return &diagnostics::Unknown_compiler_option_0_Did_you_mean_1;
  }
  if (s == "typeAcquisition") {
    return &diagnostics::Unknown_type_acquisition_option_0_Did_you_mean_1;
  }
  if (s == "buildOptions") {
    return &diagnostics::Unknown_build_option_0_Did_you_mean_1;
  }
  return nullptr;
}

}  // namespace tspp::tsoptions
