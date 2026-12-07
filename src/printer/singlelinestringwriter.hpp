#pragma once

// Port of tsc/internal/printer/singlelinestringwriter.go: a writer that writes a line break as a space and ignores
// indentation.

#include <string>
#include <string_view>

#include "gostd/utf8.hpp"
#include "printer/emittextwriter.hpp"
#include "stringutil/util.hpp"

namespace tspp::printer {

class SingleLineStringWriter final : public EmitTextWriter {
 public:
  void clear() override {
    lastWritten_.clear();
    builder_.clear();
  }
  void decreaseIndent() override {}  // Do Nothing
  std::string string() const override { return builder_; }
  bool hasTrailingComment() const override { return false; }
  bool hasTrailingWhitespace() const override {
    if (builder_.empty()) {
      return false;
    }
    gostd::utf8::DecodedRune last = gostd::utf8::decodeLastRuneInString(lastWritten_);
    if (last.rune == gostd::utf8::runeError) {
      return false;
    }
    return stringutil::isWhiteSpaceLike(last.rune);
  }
  void increaseIndent() override {}  // Do Nothing
  bool isAtStartOfLine() const override { return false; }
  void write(std::string_view s) override { append(s); }
  void writeComment(std::string_view text) override { append(text); }
  void writeKeyword(std::string_view text) override { append(text); }
  void writeLine() override { append(" "); }
  void writeLiteral(std::string_view s) override { append(s); }
  void writeOperator(std::string_view text) override { append(text); }
  void writeParameter(std::string_view text) override { append(text); }
  void writeProperty(std::string_view text) override { append(text); }
  void writePunctuation(std::string_view text) override { append(text); }
  void writeSpace(std::string_view text) override { append(text); }
  void writeStringLiteral(std::string_view text) override { append(text); }
  void writeSymbol(std::string_view text, ast::Symbol* /*symbol*/) override { append(text); }
  void writeTrailingSemicolon(std::string_view text) override { append(text); }

 private:
  void append(std::string_view s) {
    lastWritten_ = s;
    builder_.append(s);
  }

  std::string builder_;
  std::string lastWritten_;
};

}  // namespace tspp::printer
