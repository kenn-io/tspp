// Port of tsc/internal/printer/textwriter.go.

#include "printer/textwriter.hpp"

#include "core/core.hpp"
#include "gostd/utf8.hpp"
#include "stringutil/util.hpp"

namespace tspp::printer {

TextWriter::TextWriter(std::string newLine, int indentSize)
    : newLine_(std::move(newLine)), indentSize_(indentSize <= 0 ? 4 : indentSize) {
  clear();
}

void TextWriter::clear() {
  builder_.clear();
  lastWritten_.clear();
  indent_ = 0;
  lineStart_ = true;
  lineCount_ = 0;
  linePos_ = 0;
  hasTrailingCommentState_ = false;
}

bool TextWriter::hasTrailingWhitespace() const {
  if (builder_.empty()) {
    return false;
  }
  gostd::utf8::DecodedRune last = gostd::utf8::decodeLastRuneInString(lastWritten_);
  if (last.rune == gostd::utf8::runeError) {
    return false;
  }
  return stringutil::isWhiteSpaceLike(last.rune);
}

void TextWriter::updateLineCountAndPosFor(std::string_view s) {
  core::ECMALineStarts lineStarts = core::computeECMALineStarts(s);
  if (lineStarts.size() > 1) {
    lineCount_ += static_cast<int>(lineStarts.size()) - 1;
    size_t curLen = builder_.size();
    linePos_ = curLen - s.size() + static_cast<size_t>(lineStarts.back());
    lineStart_ = linePos_ == curLen;
    return;
  }
  lineStart_ = false;
}

void TextWriter::writeText(std::string_view s) {
  if (!s.empty()) {
    if (lineStart_) {
      builder_.append(static_cast<size_t>(indent_ * indentSize_), ' ');
      lineStart_ = false;
    }
    builder_.append(s);
    lastWritten_ = s;
    updateLineCountAndPosFor(s);
  }
}

void TextWriter::write(std::string_view s) {
  if (!s.empty()) {
    hasTrailingCommentState_ = false;
  }
  writeText(s);
}

void TextWriter::writeComment(std::string_view text) {
  if (!text.empty()) {
    hasTrailingCommentState_ = true;
  }
  writeText(text);
}

void TextWriter::writeLineRaw() {
  builder_.append(newLine_);
  lastWritten_ = newLine_;
  lineCount_++;
  linePos_ = builder_.size();
  lineStart_ = true;
  hasTrailingCommentState_ = false;
}

void TextWriter::writeLine() {
  if (!lineStart_) {
    writeLineRaw();
  }
}

}  // namespace tspp::printer
