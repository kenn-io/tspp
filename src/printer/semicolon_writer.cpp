// Port of tsc/internal/printer/semicolon_writer.go.

#include "printer/semicolon_writer.hpp"

namespace tspp::printer {

void TrailingSemicolonDeferringWriter::commitSemicolon() {
  if (hasPendingSemicolon_) {
    inner_->writeTrailingSemicolon(";");
    hasPendingSemicolon_ = false;
  }
}

void TrailingSemicolonDeferringWriter::write(std::string_view s) {
  commitSemicolon();
  inner_->write(s);
}

void TrailingSemicolonDeferringWriter::writeTrailingSemicolon(std::string_view /*text*/) {
  hasPendingSemicolon_ = true;
}

void TrailingSemicolonDeferringWriter::writeComment(std::string_view text) {
  commitSemicolon();
  inner_->writeComment(text);
}

void TrailingSemicolonDeferringWriter::writeKeyword(std::string_view text) {
  commitSemicolon();
  inner_->writeKeyword(text);
}

void TrailingSemicolonDeferringWriter::writeOperator(std::string_view text) {
  commitSemicolon();
  inner_->writeOperator(text);
}

void TrailingSemicolonDeferringWriter::writePunctuation(std::string_view text) {
  commitSemicolon();
  inner_->writePunctuation(text);
}

void TrailingSemicolonDeferringWriter::writeSpace(std::string_view text) {
  commitSemicolon();
  inner_->writeSpace(text);
}

void TrailingSemicolonDeferringWriter::writeStringLiteral(std::string_view text) {
  commitSemicolon();
  inner_->writeStringLiteral(text);
}

void TrailingSemicolonDeferringWriter::writeParameter(std::string_view text) {
  commitSemicolon();
  inner_->writeParameter(text);
}

void TrailingSemicolonDeferringWriter::writeProperty(std::string_view text) {
  commitSemicolon();
  inner_->writeProperty(text);
}

void TrailingSemicolonDeferringWriter::writeSymbol(std::string_view text, ast::Symbol* symbol) {
  commitSemicolon();
  inner_->writeSymbol(text, symbol);
}

void TrailingSemicolonDeferringWriter::writeLine() {
  commitSemicolon();
  inner_->writeLine();
}

void TrailingSemicolonDeferringWriter::increaseIndent() {
  commitSemicolon();
  inner_->increaseIndent();
}

void TrailingSemicolonDeferringWriter::decreaseIndent() {
  commitSemicolon();
  inner_->decreaseIndent();
}

void TrailingSemicolonDeferringWriter::clear() {
  hasPendingSemicolon_ = false;
  inner_->clear();
}

void TrailingSemicolonDeferringWriter::writeLiteral(std::string_view s) {
  commitSemicolon();
  inner_->writeLiteral(s);
}

}  // namespace tspp::printer
