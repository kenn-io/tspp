#pragma once

// Port of tsc/internal/printer/textwriter.go.

#include <memory>
#include <string>
#include <string_view>

#include "printer/emittextwriter.hpp"

namespace tspp::printer {

class TextWriter final : public EmitTextWriter {
 public:
  TextWriter(std::string newLine, int indentSize);

  void clear() override;
  void decreaseIndent() override { indent_--; }
  std::string string() const override { return builder_; }
  bool hasTrailingComment() const override { return hasTrailingCommentState_; }
  bool hasTrailingWhitespace() const override;
  void increaseIndent() override { indent_++; }
  bool isAtStartOfLine() const override { return lineStart_; }
  void write(std::string_view s) override;
  void writeComment(std::string_view text) override;
  void writeKeyword(std::string_view text) override { write(text); }
  void writeLine() override;
  void writeLiteral(std::string_view s) override { write(s); }
  void writeOperator(std::string_view text) override { write(text); }
  void writeParameter(std::string_view text) override { write(text); }
  void writeProperty(std::string_view text) override { write(text); }
  void writePunctuation(std::string_view text) override { write(text); }
  void writeSpace(std::string_view text) override { write(text); }
  void writeStringLiteral(std::string_view text) override { write(text); }
  void writeSymbol(std::string_view text, ast::Symbol* /*symbol*/) override { write(text); }
  void writeTrailingSemicolon(std::string_view text) override { write(text); }

 private:
  void updateLineCountAndPosFor(std::string_view s);
  void writeText(std::string_view s);
  void writeLineRaw();

  std::string newLine_;
  int indentSize_ = 4;
  std::string builder_;
  std::string lastWritten_;
  int indent_ = 0;
  bool lineStart_ = true;
  int lineCount_ = 0;
  size_t linePos_ = 0;
  bool hasTrailingCommentState_ = false;
};

}  // namespace tspp::printer
