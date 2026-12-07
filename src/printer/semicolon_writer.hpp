#pragma once

// Port of tsc/internal/printer/semicolon_writer.go.

#include <string>
#include <string_view>

#include "printer/emittextwriter.hpp"

namespace tspp::printer {

// Go getTrailingSemicolonDeferringWriter: holds back a trailing semicolon until something else is written, so the
// last one is never written.
class TrailingSemicolonDeferringWriter final : public EmitTextWriter {
 public:
  explicit TrailingSemicolonDeferringWriter(EmitTextWriter* inner) : inner_(inner) {}

  void write(std::string_view s) override;
  void writeTrailingSemicolon(std::string_view text) override;
  void writeComment(std::string_view text) override;
  void writeKeyword(std::string_view text) override;
  void writeOperator(std::string_view text) override;
  void writePunctuation(std::string_view text) override;
  void writeSpace(std::string_view text) override;
  void writeStringLiteral(std::string_view text) override;
  void writeParameter(std::string_view text) override;
  void writeProperty(std::string_view text) override;
  void writeSymbol(std::string_view text, ast::Symbol* symbol) override;
  void writeLine() override;
  void increaseIndent() override;
  void decreaseIndent() override;
  void clear() override;
  std::string string() const override { return inner_->string(); }
  void writeLiteral(std::string_view s) override;
  bool isAtStartOfLine() const override { return inner_->isAtStartOfLine(); }
  bool hasTrailingComment() const override { return inner_->hasTrailingComment(); }
  bool hasTrailingWhitespace() const override { return inner_->hasTrailingWhitespace(); }

 private:
  void commitSemicolon();

  EmitTextWriter* inner_;
  bool hasPendingSemicolon_ = false;
};

}  // namespace tspp::printer
