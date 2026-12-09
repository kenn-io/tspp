#pragma once

// Port of tsc/internal/scanner/scanner.go (everything that does not need AST nodes).
//
// Positions are UTF-8 byte offsets into the text, as in Go. The scanner does not own its text: the caller keeps it
// alive while the scanner is in use.

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ast/ast_types.hpp"
#include "ast/kind.gen.hpp"
#include "ast/tokenflags.hpp"
#include "core/function_ref.hpp"
#include "core/languagevariant.hpp"
#include "core/options.gen.hpp"
#include "core/text.hpp"
#include "diagnostics/diagnostics.hpp"
#include "gostd/rune.hpp"

namespace tspp::ast {
struct Node;
struct SourceFile;
}  // namespace tspp::ast

namespace tspp::scanner {

enum class IdentifierVariant : int32_t {
  Standard,
  JSX,
  RegExpGroupName,
};

enum class EscapeSequenceScanningFlags : int32_t {
  None = 0,
  String = 1 << 0,
  ReportErrors = 1 << 1,
  RegularExpression = 1 << 2,
  AnnexB = 1 << 3,
  AnyUnicodeMode = 1 << 4,
  AtomEscape = 1 << 5,
  ReportInvalidEscapeErrors = RegularExpression | ReportErrors,
  AllowExtendedUnicodeEscape = String | AnyUnicodeMode,
};
TSPP_BITMASK(EscapeSequenceScanningFlags)

// Receives scan errors. Arguments are already formatted as strings (Go passes ...any and stringifies later).
using ErrorCallback = std::function<void(const diagnostics::Message& message, int32_t start, int32_t length,
                                         std::span<const std::string> args)>;

// A token's value: either a slice of the scanned text, when the value is the token's own text (most identifiers), or
// an owned string, when the scanner had to cook it (escapes, numbers, strings). Go slices its string without copying;
// a slice here keeps that, so identifier text reaches the AST as a view of the source instead of two copies. A slice
// stays valid as long as the scanned text, so copies of the state (mark and rewind) stay valid too.
class TokenValue {
 public:
  TokenValue() = default;
  // The parser copies the scanner state at every lookahead (mark), so a copy of a slice copies only the slice.
  TokenValue(const TokenValue& other) : slice_(other.slice_), isSlice_(other.isSlice_) {
    if (!isSlice_) {
      owned_ = other.owned_;
    }
  }
  TokenValue& operator=(const TokenValue& other) {
    if (this != &other) {
      slice_ = other.slice_;
      isSlice_ = other.isSlice_;
      if (isSlice_) {
        owned_.clear();
      } else {
        owned_ = other.owned_;
      }
    }
    return *this;
  }
  TokenValue(TokenValue&&) noexcept = default;
  TokenValue& operator=(TokenValue&&) noexcept = default;

  // Points at text, which must outlive every copy of this value.
  void setSlice(std::string_view text) {
    slice_ = text;
    isSlice_ = true;
    owned_.clear();  // keeps the capacity for the next owned value
  }
  TokenValue& operator=(std::string value) {
    owned_ = std::move(value);
    isSlice_ = false;
    return *this;
  }
  TokenValue& operator+=(std::string_view more) {
    materialize();
    owned_ += more;
    return *this;
  }
  void clear() { *this = std::string(); }
  std::string_view view() const { return isSlice_ ? slice_ : std::string_view(owned_); }
  operator std::string_view() const { return view(); }  // NOLINT(google-explicit-constructor)
  std::string str() const { return std::string(view()); }

 private:
  void materialize() {
    if (isSlice_) {
      owned_.assign(slice_);
      isSlice_ = false;
    }
  }

  std::string owned_;
  std::string_view slice_;
  bool isSlice_ = false;
};

// The part of the scanner that mark() saves and rewind() restores.
struct ScannerState {
  int32_t pos = 0;           // Current position in text (and ending position of current token)
  int32_t fullStartPos = 0;  // Starting position of current token including preceding whitespace
  int32_t tokenStart = 0;    // Starting position of non-whitespace part of current token
  ast::Kind token = ast::Kind::Unknown;
  TokenValue tokenValue;  // Parsed value of current token
  ast::TokenFlags tokenFlags = ast::TokenFlags::None;
  // Go keeps the directives slice in the state. Here the state holds the slice's window into one shared vector:
  // setText starts a new window past the old one, so a rewind across setText (JSDoc parsing) finds its own window
  // intact, as Go's rewind finds its old slice.
  size_t commentDirectiveStart = 0;
  size_t commentDirectiveCount = 0;
  int32_t skipJSDocLeadingAsterisks = 0;  // Leading asterisks to skip when scanning types inside JSDoc
};

class RegExpParser;

class Scanner {
 public:
  Scanner() = default;

  void reset();

  std::string_view text() const { return text_; }
  ast::Kind token() const { return state_.token; }
  ast::TokenFlags tokenFlags() const { return state_.tokenFlags; }
  int32_t tokenFullStart() const { return state_.fullStartPos; }
  int32_t tokenStart() const { return state_.tokenStart; }
  int32_t tokenEnd() const { return state_.pos; }
  std::string_view tokenText() const {
    return text_.substr(static_cast<size_t>(state_.tokenStart), static_cast<size_t>(state_.pos - state_.tokenStart));
  }
  // Valid until the next scan, or as long as the scanned text when it is a slice of it.
  std::string_view tokenValue() const { return state_.tokenValue.view(); }
  core::TextRange tokenRange() const { return {state_.tokenStart, state_.pos}; }
  std::span<const ast::CommentDirective> commentDirectives() const {
    return std::span(commentDirectives_).subspan(state_.commentDirectiveStart, state_.commentDirectiveCount);
  }

  ScannerState mark() const { return state_; }
  void rewind(ScannerState&& state);
  void resetPos(int32_t pos);
  void resetTokenState(int32_t pos);
  void setSkipJSDocLeadingAsterisks(bool skip);
  void setSkipTrivia(bool skip) { skipTrivia_ = skip; }

  bool hasUnicodeEscape() const;
  bool hasExtendedUnicodeEscape() const;
  bool hasPrecedingLineBreak() const;
  bool hasPrecedingJSDocComment() const;
  bool hasPrecedingJSDocLeadingAsterisks() const;
  bool hasPrecedingJSDocWithDeprecatedTag() const;
  bool hasPrecedingJSDocWithSeeOrLink() const;

  void setText(std::string_view text);
  void setOnError(ErrorCallback errorCallback) { onError_ = std::move(errorCallback); }
  void setLanguageVariant(core::LanguageVariant languageVariant) { languageVariant_ = languageVariant; }
  void setScriptTarget(core::ScriptTarget scriptTarget) { scriptTarget_ = scriptTarget; }

  ast::Kind scan();
  ast::Kind reScanLessThanToken();
  ast::Kind reScanGreaterThanToken();
  ast::Kind reScanTemplateToken(bool isTaggedTemplate);
  ast::Kind reScanAsteriskEqualsToken();
  ast::Kind reScanSlashToken(bool reportErrors = false);
  ast::Kind reScanJsxToken(bool allowMultilineJsxText);
  ast::Kind reScanHashToken();
  ast::Kind reScanQuestionToken();
  ast::Kind scanJsxToken();
  ast::Kind scanJsxTokenEx(bool allowMultilineJsxText);
  ast::Kind scanJsxIdentifier();
  ast::Kind scanJsxAttributeValue();
  ast::Kind reScanJsxAttributeValue();
  ast::Kind scanJSDocCommentTextToken(bool inBackticks);
  bool canFollowJSDocAt() const;
  ast::Kind scanJSDocToken();

 private:
  friend class RegExpParser;
  friend int32_t getStringLiteralSourceOffset(std::string_view contents, int32_t valueOffset, bool isTemplate);

  std::unique_ptr<Scanner> getScannerForSourceFile(ast::SourceFile* sourceFile, int32_t pos);
  ast::Kind scanTokenAtPosition(ast::SourceFile* sourceFile, int32_t pos);
  core::TextRange getRangeOfTokenAtPosition(ast::SourceFile* sourceFile, int32_t pos);
  core::TextRange getErrorRangeForNode(ast::SourceFile* sourceFile, ast::Node* node);
  int32_t computeLineOfPosition(std::span<const core::TextPos> lineStarts, int32_t pos);
  std::span<const core::TextPos> getECMALineStarts(ast::SourceFile* sourceFile);
  int32_t getECMALineOfPosition(ast::SourceFile* sourceFile, int32_t pos);
  int32_t getECMAEndLinePosition(ast::SourceFile* sourceFile, int32_t line);

  // Go returns an iter.Seq[ast.CommentRange]; here the callback is the loop body and returns false to stop.
  using CommentRangeCallback = core::FunctionRef<bool(const ast::CommentRange&)>;
  void getLeadingCommentRanges(std::string_view text, int32_t pos, CommentRangeCallback yield);
  void getTrailingCommentRanges(std::string_view text, int32_t pos, CommentRangeCallback yield);
  void iterateCommentRanges(std::string_view text, int32_t pos, bool trailing, CommentRangeCallback yield);
  friend int32_t scanConflictMarkerTrivia(std::string_view text, int32_t pos, Scanner* reporter);

  void scanJSDocCommentForTags(std::string_view commentText);
  core::ScriptTarget languageVersion() const;
  void error(const diagnostics::Message& diagnostic);
  void errorAt(const diagnostics::Message& diagnostic, int32_t pos, int32_t length,
               std::span<const std::string> args = {});
  void errorAt(const diagnostics::Message& diagnostic, int32_t pos, int32_t length, std::string arg);
  Rune charAt(int32_t offset) const;
  Rune ch() const { return charAt(0); }
  struct RuneAndSize {
    Rune rune;
    int32_t size;
  };
  RuneAndSize charAndSize() const;
  template <typename Pred>
  void scanASCIIWhile(Pred pred);
  template <unsigned char... Stops>
  void scanASCIIUntil();
  void scanASCIIIdentifierParts();
  void processCommentDirective(int32_t start, int32_t end, bool multiline);
  void reScanGreaterThanTokenInner();
  bool scanIdentifier(int32_t prefixLength, IdentifierVariant variant);
  std::string scanIdentifierParts(IdentifierVariant variant);
  template <typename IsValid>
  bool scanIdentifierEscape(IsValid isValid, bool allowSurrogatePairEscape, Rune& escaped);
  std::string scanString(bool jsxAttributeString);
  ast::Kind scanTemplateAndSetTokenValue(bool shouldEmitInvalidEscapeError);
  std::string scanEscapeSequence(EscapeSequenceScanningFlags flags);
  Rune scanUnicodeEscape(bool shouldEmitInvalidEscapeError);
  bool scanLowSurrogateEscape(Rune high, Rune& combined);
  Rune peekUnicodeEscape();
  ast::Kind scanNumber();
  std::string scanNumberFragment();
  std::string_view scanDigits(bool& isOctal);
  std::string scanHexDigits(int32_t minCount, bool scanAsManyAsPossible, bool canHaveSeparators);
  std::string scanBinaryOrOctalDigits(int32_t base);
  ast::Kind scanBigIntSuffix();
  void scanInvalidCharacter();
  void checkRegularExpressionFlagAvailability(int32_t flag, int32_t pos, int32_t size);

  std::string_view text_;
  int32_t end_ = 0;
  core::LanguageVariant languageVariant_ = core::LanguageVariant::Standard;
  core::ScriptTarget scriptTarget_ = core::ScriptTarget::None;
  ErrorCallback onError_;
  bool skipTrivia_ = true;
  ScannerState state_;
  std::vector<ast::CommentDirective> commentDirectives_;
};

ast::Kind getIdentifierToken(std::string_view str);
bool isValidIdentifier(std::string_view s);
bool isIdentifierStart(Rune ch);
bool isIdentifierPart(Rune ch);
bool isIdentifierPartEx(Rune ch, core::LanguageVariant languageVariant);
std::string_view tokenToString(ast::Kind token);
ast::Kind stringToToken(std::string_view s);
std::vector<std::string> getViableKeywordSuggestions();

struct SkipTriviaOptions {
  bool stopAfterLineBreak = false;
  bool stopAtComments = false;
  bool inJSDoc = false;
};

int32_t skipTrivia(std::string_view text, int32_t pos);
int32_t skipTriviaEx(std::string_view text, int32_t pos, const SkipTriviaOptions* options);
std::string_view getShebang(std::string_view text);

// Conflict markers (<<<<<<<, |||||||, =======, >>>>>>>) at the start of a line. scanConflictMarkerTrivia reports
// Merge_conflict_marker_encountered through reporter when it is not null.
bool isConflictMarkerTrivia(std::string_view text, int32_t pos);
int32_t scanConflictMarkerTrivia(std::string_view text, int32_t pos, Scanner* reporter);
int32_t getStringLiteralSourceOffset(std::string_view contents, int32_t valueOffset, bool isTemplate);

std::unique_ptr<Scanner> getScannerForSourceFile(ast::SourceFile* sourceFile, int32_t pos);
ast::Kind scanTokenAtPosition(ast::SourceFile* sourceFile, int32_t pos);
core::TextRange getRangeOfTokenAtPosition(ast::SourceFile* sourceFile, int32_t pos);
core::TextRange getErrorRangeForNode(ast::SourceFile* sourceFile, ast::Node* node);
int32_t getTokenPosOfNode(ast::Node* node, ast::SourceFile* sourceFile, bool includeJSDoc);
int32_t computeLineOfPosition(std::span<const core::TextPos> lineStarts, int32_t pos);
std::span<const core::TextPos> getECMALineStarts(ast::SourceFile* sourceFile);
int32_t getECMALineOfPosition(ast::SourceFile* sourceFile, int32_t pos);
int32_t getECMAEndLinePosition(ast::SourceFile* sourceFile, int32_t line);

// Go returns an iter.Seq[ast.CommentRange]; here the callback is the loop body and returns false to stop.
using CommentRangeCallback = core::FunctionRef<bool(const ast::CommentRange&)>;
void getLeadingCommentRanges(std::string_view text, int32_t pos, CommentRangeCallback yield);
void getTrailingCommentRanges(std::string_view text, int32_t pos, CommentRangeCallback yield);
void iterateCommentRanges(std::string_view text, int32_t pos, bool trailing, CommentRangeCallback yield);

}  // namespace tspp::scanner
