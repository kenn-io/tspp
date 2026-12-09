#pragma once

// Port of tsc/internal/printer/emittextwriter.go: the interface the printer writes through. The parts ported so far.

#include <string>
#include <string_view>

#include "ast/symbol.hpp"

namespace tspp::printer {

// Externally opaque interface for printing text
class EmitTextWriter {
 public:
  virtual ~EmitTextWriter() = default;
  virtual void write(std::string_view s) = 0;
  virtual void writeTrailingSemicolon(std::string_view text) = 0;
  virtual void writeComment(std::string_view text) = 0;
  virtual void writeKeyword(std::string_view text) = 0;
  virtual void writeOperator(std::string_view text) = 0;
  virtual void writePunctuation(std::string_view text) = 0;
  virtual void writeSpace(std::string_view text) = 0;
  virtual void writeStringLiteral(std::string_view text) = 0;
  virtual void writeParameter(std::string_view text) = 0;
  virtual void writeProperty(std::string_view text) = 0;
  virtual void writeSymbol(std::string_view text, ast::Symbol* symbol) = 0;
  virtual void writeLine() = 0;
  virtual void increaseIndent() = 0;
  virtual void decreaseIndent() = 0;
  virtual void clear() = 0;
  virtual std::string string() const = 0;
  virtual void writeLiteral(std::string_view s) = 0;
  virtual bool isAtStartOfLine() const = 0;
  virtual bool hasTrailingComment() const = 0;
  virtual bool hasTrailingWhitespace() const = 0;
};

}  // namespace tspp::printer
