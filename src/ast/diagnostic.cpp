#include "ast/diagnostic.hpp"

#include <utility>

namespace tspp::ast {

Diagnostic::Diagnostic(SourceFile* file, core::TextRange loc, const diagnostics::Message& message,
                       std::vector<std::string> args)
    : file_(file),
      loc_(loc),
      code_(message.code),
      category_(message.category),
      message_(&message),
      messageKey_(message.key),
      messageArgs_(std::move(args)),
      reportsUnnecessary_(message.reportsUnnecessary),
      reportsDeprecated_(message.reportsDeprecated) {}

Diagnostic& Diagnostic::setMessageChain(std::vector<DiagnosticPtr> messageChain) {
  messageChain_ = std::move(messageChain);
  return *this;
}

Diagnostic& Diagnostic::addMessageChain(DiagnosticPtr messageChain) {
  if (messageChain != nullptr) {
    messageChain_.push_back(std::move(messageChain));
  }
  return *this;
}

Diagnostic& Diagnostic::setRelatedInfo(std::vector<DiagnosticPtr> relatedInformation) {
  relatedInformation_ = std::move(relatedInformation);
  return *this;
}

Diagnostic& Diagnostic::addRelatedInfo(DiagnosticPtr relatedInformation) {
  if (relatedInformation != nullptr) {
    relatedInformation_.push_back(std::move(relatedInformation));
  }
  return *this;
}

std::string Diagnostic::toString() const { return diagnostics::format(message_->text, messageArgs_); }

DiagnosticPtr newDiagnostic(SourceFile* file, core::TextRange loc, const diagnostics::Message& message,
                            std::vector<std::string> args) {
  return std::make_shared<Diagnostic>(file, loc, message, std::move(args));
}

DiagnosticPtr newCompilerDiagnostic(const diagnostics::Message& message, std::vector<std::string> args) {
  return newDiagnostic(nullptr, core::undefinedTextRange(), message, std::move(args));
}

}  // namespace tspp::ast
