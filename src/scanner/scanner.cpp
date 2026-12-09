#include "scanner/scanner.hpp"

#include <bit>
#include <cstring>

#include "ast/ast.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include "core/assert.hpp"
#include "core/flags.hpp"
#include "diagnostics/messages.gen.hpp"
#include "gostd/unicode.hpp"
#include "gostd/utf8.hpp"
#include "jsnum/pseudobigint.hpp"
#include "jsnum/string.hpp"
#include "scanner/regexp.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/identifier.hpp"
#include "stringutil/util.hpp"

namespace tspp::scanner {

using ast::Kind;
using ast::TokenFlags;
using core::hasFlag;
namespace utf8 = gostd::utf8;
namespace diag = diagnostics;

namespace {

struct TextKind {
  std::string_view text;
  Kind kind;
};

constexpr TextKind textToKeywordEntries[] = {
    {"abstract", ast::Kind::AbstractKeyword},
    {"accessor", ast::Kind::AccessorKeyword},
    {"any", ast::Kind::AnyKeyword},
    {"as", ast::Kind::AsKeyword},
    {"asserts", ast::Kind::AssertsKeyword},
    {"assert", ast::Kind::AssertKeyword},
    {"bigint", ast::Kind::BigIntKeyword},
    {"boolean", ast::Kind::BooleanKeyword},
    {"break", ast::Kind::BreakKeyword},
    {"case", ast::Kind::CaseKeyword},
    {"catch", ast::Kind::CatchKeyword},
    {"class", ast::Kind::ClassKeyword},
    {"continue", ast::Kind::ContinueKeyword},
    {"const", ast::Kind::ConstKeyword},
    {"constructor", ast::Kind::ConstructorKeyword},
    {"debugger", ast::Kind::DebuggerKeyword},
    {"declare", ast::Kind::DeclareKeyword},
    {"default", ast::Kind::DefaultKeyword},
    {"defer", ast::Kind::DeferKeyword},
    {"delete", ast::Kind::DeleteKeyword},
    {"do", ast::Kind::DoKeyword},
    {"else", ast::Kind::ElseKeyword},
    {"enum", ast::Kind::EnumKeyword},
    {"export", ast::Kind::ExportKeyword},
    {"extends", ast::Kind::ExtendsKeyword},
    {"false", ast::Kind::FalseKeyword},
    {"finally", ast::Kind::FinallyKeyword},
    {"for", ast::Kind::ForKeyword},
    {"from", ast::Kind::FromKeyword},
    {"function", ast::Kind::FunctionKeyword},
    {"get", ast::Kind::GetKeyword},
    {"if", ast::Kind::IfKeyword},
    {"implements", ast::Kind::ImplementsKeyword},
    {"import", ast::Kind::ImportKeyword},
    {"in", ast::Kind::InKeyword},
    {"infer", ast::Kind::InferKeyword},
    {"instanceof", ast::Kind::InstanceOfKeyword},
    {"interface", ast::Kind::InterfaceKeyword},
    {"intrinsic", ast::Kind::IntrinsicKeyword},
    {"is", ast::Kind::IsKeyword},
    {"keyof", ast::Kind::KeyOfKeyword},
    {"let", ast::Kind::LetKeyword},
    {"module", ast::Kind::ModuleKeyword},
    {"namespace", ast::Kind::NamespaceKeyword},
    {"never", ast::Kind::NeverKeyword},
    {"new", ast::Kind::NewKeyword},
    {"null", ast::Kind::NullKeyword},
    {"number", ast::Kind::NumberKeyword},
    {"object", ast::Kind::ObjectKeyword},
    {"package", ast::Kind::PackageKeyword},
    {"private", ast::Kind::PrivateKeyword},
    {"protected", ast::Kind::ProtectedKeyword},
    {"public", ast::Kind::PublicKeyword},
    {"override", ast::Kind::OverrideKeyword},
    {"out", ast::Kind::OutKeyword},
    {"readonly", ast::Kind::ReadonlyKeyword},
    {"require", ast::Kind::RequireKeyword},
    {"global", ast::Kind::GlobalKeyword},
    {"return", ast::Kind::ReturnKeyword},
    {"satisfies", ast::Kind::SatisfiesKeyword},
    {"set", ast::Kind::SetKeyword},
    {"source", ast::Kind::SourceKeyword},
    {"static", ast::Kind::StaticKeyword},
    {"string", ast::Kind::StringKeyword},
    {"super", ast::Kind::SuperKeyword},
    {"switch", ast::Kind::SwitchKeyword},
    {"symbol", ast::Kind::SymbolKeyword},
    {"this", ast::Kind::ThisKeyword},
    {"throw", ast::Kind::ThrowKeyword},
    {"true", ast::Kind::TrueKeyword},
    {"try", ast::Kind::TryKeyword},
    {"type", ast::Kind::TypeKeyword},
    {"typeof", ast::Kind::TypeOfKeyword},
    {"undefined", ast::Kind::UndefinedKeyword},
    {"unique", ast::Kind::UniqueKeyword},
    {"unknown", ast::Kind::UnknownKeyword},
    {"using", ast::Kind::UsingKeyword},
    {"var", ast::Kind::VarKeyword},
    {"void", ast::Kind::VoidKeyword},
    {"while", ast::Kind::WhileKeyword},
    {"with", ast::Kind::WithKeyword},
    {"yield", ast::Kind::YieldKeyword},
    {"async", ast::Kind::AsyncKeyword},
    {"await", ast::Kind::AwaitKeyword},
    {"of", ast::Kind::OfKeyword},
};
constexpr TextKind textToTokenEntries[] = {
    {"{", ast::Kind::OpenBraceToken},
    {"}", ast::Kind::CloseBraceToken},
    {"(", ast::Kind::OpenParenToken},
    {")", ast::Kind::CloseParenToken},
    {"[", ast::Kind::OpenBracketToken},
    {"]", ast::Kind::CloseBracketToken},
    {".", ast::Kind::DotToken},
    {"...", ast::Kind::DotDotDotToken},
    {";", ast::Kind::SemicolonToken},
    {",", ast::Kind::CommaToken},
    {"<", ast::Kind::LessThanToken},
    {">", ast::Kind::GreaterThanToken},
    {"<=", ast::Kind::LessThanEqualsToken},
    {">=", ast::Kind::GreaterThanEqualsToken},
    {"==", ast::Kind::EqualsEqualsToken},
    {"!=", ast::Kind::ExclamationEqualsToken},
    {"===", ast::Kind::EqualsEqualsEqualsToken},
    {"!==", ast::Kind::ExclamationEqualsEqualsToken},
    {"=>", ast::Kind::EqualsGreaterThanToken},
    {"+", ast::Kind::PlusToken},
    {"-", ast::Kind::MinusToken},
    {"**", ast::Kind::AsteriskAsteriskToken},
    {"*", ast::Kind::AsteriskToken},
    {"/", ast::Kind::SlashToken},
    {"%", ast::Kind::PercentToken},
    {"++", ast::Kind::PlusPlusToken},
    {"--", ast::Kind::MinusMinusToken},
    {"<<", ast::Kind::LessThanLessThanToken},
    {"</", ast::Kind::LessThanSlashToken},
    {">>", ast::Kind::GreaterThanGreaterThanToken},
    {">>>", ast::Kind::GreaterThanGreaterThanGreaterThanToken},
    {"&", ast::Kind::AmpersandToken},
    {"|", ast::Kind::BarToken},
    {"^", ast::Kind::CaretToken},
    {"!", ast::Kind::ExclamationToken},
    {"~", ast::Kind::TildeToken},
    {"&&", ast::Kind::AmpersandAmpersandToken},
    {"||", ast::Kind::BarBarToken},
    {"?", ast::Kind::QuestionToken},
    {"??", ast::Kind::QuestionQuestionToken},
    {"?.", ast::Kind::QuestionDotToken},
    {":", ast::Kind::ColonToken},
    {"=", ast::Kind::EqualsToken},
    {"+=", ast::Kind::PlusEqualsToken},
    {"-=", ast::Kind::MinusEqualsToken},
    {"*=", ast::Kind::AsteriskEqualsToken},
    {"**=", ast::Kind::AsteriskAsteriskEqualsToken},
    {"/=", ast::Kind::SlashEqualsToken},
    {"%=", ast::Kind::PercentEqualsToken},
    {"<<=", ast::Kind::LessThanLessThanEqualsToken},
    {">>=", ast::Kind::GreaterThanGreaterThanEqualsToken},
    {">>>=", ast::Kind::GreaterThanGreaterThanGreaterThanEqualsToken},
    {"&=", ast::Kind::AmpersandEqualsToken},
    {"|=", ast::Kind::BarEqualsToken},
    {"^=", ast::Kind::CaretEqualsToken},
    {"||=", ast::Kind::BarBarEqualsToken},
    {"&&=", ast::Kind::AmpersandAmpersandEqualsToken},
    {"?\?=", ast::Kind::QuestionQuestionEqualsToken},
    {"@", ast::Kind::AtToken},
    {"#", ast::Kind::HashToken},
    {"`", ast::Kind::BacktickToken},
};

constexpr size_t minKeywordLength = 2;
constexpr size_t maxKeywordLength = 11;

// keywordHashMultiplier gives keywordHash no collisions over textToKeyword. If the keyword set changes,
// search odd multipliers upwards from 0x9E3779B1 for a new one.
constexpr uint32_t keywordHashMultiplier = 0x9E6867BF;

// keywordHash requires s.size() >= 2.
constexpr uint8_t keywordHash(std::string_view s, uint32_t multiplier) {
  uint32_t x = static_cast<uint32_t>(s.size()) | static_cast<uint32_t>(static_cast<uint8_t>(s[0])) << 8 |
               static_cast<uint32_t>(static_cast<uint8_t>(s[1])) << 16 |
               static_cast<uint32_t>(static_cast<uint8_t>(s[s.size() - 1])) << 24;
  return static_cast<uint8_t>((x * multiplier) >> 24);
}

// keywordTable is a perfect hash of textToKeyword, indexed by keywordHash, so a lookup is one hash plus one
// comparison.
constexpr std::array<TextKind, 256> keywordTable = [] {
  std::array<TextKind, 256> table{};
  for (const TextKind& entry : textToKeywordEntries) {
    TextKind& slot = table[keywordHash(entry.text, keywordHashMultiplier)];
    if (!slot.text.empty()) {
      throw "keywordHashMultiplier collides";  // compile-time failure
    }
    slot = entry;
  }
  return table;
}();

Kind lookupKeyword(std::string_view str) {
  if (str.size() >= minKeywordLength && str.size() <= maxKeywordLength && str[0] >= 'a' && str[0] <= 'z') {
    if (const TextKind& entry = keywordTable[keywordHash(str, keywordHashMultiplier)]; entry.text == str) {
      return entry.kind;
    }
  }
  return Kind::Unknown;
}

// isASCIIIdentifierPart reports whether a byte is [A-Za-z0-9_$], with one load instead of a chain of range checks.
constexpr std::array<bool, 256> isASCIIIdentifierPart = [] {
  std::array<bool, 256> table{};
  for (int b = 0; b < 256; ++b) {
    table[static_cast<size_t>(b)] =
        (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == '_' || b == '$';
  }
  return table;
}();

bool hasJSDocTag(std::string_view text, std::initializer_list<std::string_view> tags) {
  for (std::string_view tag : tags) {
    if (!text.starts_with(tag)) {
      continue;
    }
    if (text.size() == tag.size()) {
      return true;
    }
    char c = text[tag.size()];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '}' || c == '*') {
      return true;
    }
  }
  return false;
}

// Go string(rune): the UTF-8 encoding of r, or U+FFFD if r is not a valid rune.
std::string runeString(Rune r) {
  std::string s;
  utf8::appendRune(s, r);
  return s;
}

// Go strconv.ParseInt(s, base, bitSize) ignoring the error: out-of-range values saturate.
int64_t parseIntSaturating(std::string_view s, int base, int bitSize) {
  int64_t limit = bitSize == 64 ? INT64_MAX : (int64_t{1} << (bitSize - 1)) - 1;
  int64_t value = 0;
  for (char c : s) {
    int digit;
    if (c >= '0' && c <= '9') {
      digit = c - '0';
    } else if (c >= 'a' && c <= 'z') {
      digit = c - 'a' + 10;
    } else if (c >= 'A' && c <= 'Z') {
      digit = c - 'A' + 10;
    } else {
      return 0;  // syntax error: Go returns 0
    }
    if (digit >= base) {
      return 0;
    }
    if (value > (limit - digit) / base) {
      return limit;
    }
    value = value * base + digit;
  }
  return value;
}

std::string formatInt(int64_t value, int base) {
  std::array<char, 72> buf{};
  auto [end, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), value, base);
  return std::string(buf.data(), end);
}

// All conflict markers consist of the same character repeated seven times.  If it is
// a <<<<<<< or >>>>>>> marker then it is also followed by a space.
constexpr int32_t mergeConflictMarkerLength = 7;
constexpr unsigned char maxAsciiCharacter = 127;

int32_t len(std::string_view s) { return static_cast<int32_t>(s.size()); }
unsigned char byteAt(std::string_view s, int32_t i) { return static_cast<unsigned char>(s[static_cast<size_t>(i)]); }
std::string_view from(std::string_view s, int32_t i) { return s.substr(static_cast<size_t>(i)); }
std::string_view slice(std::string_view s, int32_t start, int32_t end) {
  return s.substr(static_cast<size_t>(start), static_cast<size_t>(end - start));
}

}  // namespace

void Scanner::reset() { *this = Scanner(); }

void Scanner::rewind(ScannerState&& state) { state_ = std::move(state); }

void Scanner::resetPos(int32_t pos) {
  TSPP_ASSERT(pos >= 0, "Cannot reset token state to negative position");
  state_.pos = pos;
  state_.fullStartPos = pos;
  state_.tokenStart = pos;
}

void Scanner::resetTokenState(int32_t pos) {
  resetPos(pos);
  state_.token = Kind::Unknown;
  state_.tokenValue.clear();
  state_.tokenFlags = TokenFlags::None;
}

void Scanner::setSkipJSDocLeadingAsterisks(bool skip) { state_.skipJSDocLeadingAsterisks += skip ? 1 : -1; }

bool Scanner::hasUnicodeEscape() const { return hasFlag(state_.tokenFlags, TokenFlags::UnicodeEscape); }
bool Scanner::hasExtendedUnicodeEscape() const { return hasFlag(state_.tokenFlags, TokenFlags::ExtendedUnicodeEscape); }
bool Scanner::hasPrecedingLineBreak() const { return hasFlag(state_.tokenFlags, TokenFlags::PrecedingLineBreak); }
bool Scanner::hasPrecedingJSDocComment() const { return hasFlag(state_.tokenFlags, TokenFlags::PrecedingJSDocComment); }
bool Scanner::hasPrecedingJSDocLeadingAsterisks() const {
  return hasFlag(state_.tokenFlags, TokenFlags::PrecedingJSDocLeadingAsterisks);
}
bool Scanner::hasPrecedingJSDocWithDeprecatedTag() const {
  return hasFlag(state_.tokenFlags, TokenFlags::PrecedingJSDocWithDeprecated);
}
bool Scanner::hasPrecedingJSDocWithSeeOrLink() const {
  return hasFlag(state_.tokenFlags, TokenFlags::PrecedingJSDocWithSeeOrLink);
}

// scanJSDocCommentForTags scans a JSDoc comment for @deprecated, @see, and @link tags,
// setting the appropriate token flags. Called during scanning when a JSDoc comment is detected.
void Scanner::scanJSDocCommentForTags(std::string_view commentText) {
  for (;;) {
    size_t i = commentText.find('@');
    if (i == std::string_view::npos) {
      return;
    }
    commentText = commentText.substr(i + 1);
    if (!hasFlag(state_.tokenFlags, TokenFlags::PrecedingJSDocWithDeprecated) &&
        hasJSDocTag(commentText, {"deprecated"})) {
      state_.tokenFlags |= TokenFlags::PrecedingJSDocWithDeprecated;
    }
    if (!hasFlag(state_.tokenFlags, TokenFlags::PrecedingJSDocWithSeeOrLink) &&
        hasJSDocTag(commentText, {"see", "link", "linkcode", "linkplain"})) {
      state_.tokenFlags |= TokenFlags::PrecedingJSDocWithSeeOrLink;
    }
    if (core::hasAllFlags(state_.tokenFlags,
                          TokenFlags::PrecedingJSDocWithDeprecated | TokenFlags::PrecedingJSDocWithSeeOrLink)) {
      return;
    }
  }
}

void Scanner::setText(std::string_view text) {
  text_ = text;
  end_ = len(text);
  state_ = ScannerState{};
  state_.commentDirectiveStart = commentDirectives_.size();
}

core::ScriptTarget Scanner::languageVersion() const {
  if (scriptTarget_ == core::ScriptTarget::None) {
    return core::ScriptTarget::Latest;
  }
  return scriptTarget_;
}

void Scanner::error(const diag::Message& diagnostic) { errorAt(diagnostic, state_.pos, 0); }

void Scanner::errorAt(const diag::Message& diagnostic, int32_t pos, int32_t length, std::span<const std::string> args) {
  if (onError_) {
    onError_(diagnostic, pos, length, args);
  }
}

void Scanner::errorAt(const diag::Message& diagnostic, int32_t pos, int32_t length, std::string arg) {
  errorAt(diagnostic, pos, length, std::span<const std::string>(&arg, 1));
}

// NOTE: even though this returns a rune, it only decodes the byte at the offset.
// It must be checked against utf8::runeSelf to verify that a call to charAndSize is not needed.
Rune Scanner::charAt(int32_t offset) const {
  if (state_.pos + offset < end_) {
    return byteAt(text_, state_.pos + offset);
  }
  return -1;
}

Scanner::RuneAndSize Scanner::charAndSize() const {
  // Fast path: a single ASCII byte.
  if (state_.pos < end_) {
    if (unsigned char b = byteAt(text_, state_.pos); b < utf8::runeSelf) {
      return {b, 1};
    }
  }
  auto [r, size] = utf8::decodeRuneInString(from(text_, state_.pos));
  return {r, size};
}

namespace {

constexpr uint64_t kOnes = 0x0101010101010101ULL;
constexpr uint64_t kHighBits = 0x8080808080808080ULL;

// The bytes of v that are zero, as the high bit of each byte; exact up to the first zero byte, which is all the
// callers use.
constexpr uint64_t zeroBytes(uint64_t v) { return (v - kOnes) & ~v & kHighBits; }

// scanASCIIUntil finds the first matching byte as the lowest set bit of a word loaded from memory.
static_assert(std::endian::native == std::endian::little, "scanASCIIUntil assumes a little-endian load");

}  // namespace

// Advances pos to the first byte at or after it that is non-ASCII or one of the given stop bytes, or to end-of-text,
// eight bytes at a time. Comments are long runs that stop at few bytes.
template <unsigned char... Stops>
void Scanner::scanASCIIUntil() {
  int32_t i = state_.pos;
  const char* data = text_.data();
  while (end_ - i >= 8) {
    uint64_t word;
    std::memcpy(&word, data + i, 8);
    uint64_t hits = (word & kHighBits) | (zeroBytes(word ^ (kOnes * Stops)) | ...);
    if (hits != 0) {
      state_.pos = i + std::countr_zero(hits) / 8;
      return;
    }
    i += 8;
  }
  while (i < end_) {
    auto b = static_cast<unsigned char>(data[i]);
    if (b >= utf8::runeSelf || ((b == Stops) || ...)) {
      break;
    }
    i++;
  }
  state_.pos = i;
}

// Advances pos over ASCII identifier parts. isASCIIIdentifierPart is false for every non-ASCII byte.
void Scanner::scanASCIIIdentifierParts() {
  int32_t i = state_.pos;
  const auto* data = reinterpret_cast<const unsigned char*>(text_.data());
  while (i < end_ && isASCIIIdentifierPart[data[i]]) {
    i++;
  }
  state_.pos = i;
}

// scanASCIIWhile advances pos over the longest run of ASCII bytes for which pred returns true. It stops at
// end-of-text, the first non-ASCII byte, or the first byte where pred is false.
template <typename Pred>
void Scanner::scanASCIIWhile(Pred pred) {
  int32_t i = state_.pos;
  while (i < end_) {
    unsigned char b = byteAt(text_, i);
    if (b >= utf8::runeSelf || !pred(b)) {
      break;
    }
    i++;
  }
  state_.pos = i;
}

Kind Scanner::scan() {
  ScannerState& s = state_;
  s.fullStartPos = s.pos;
  s.tokenFlags = TokenFlags::None;
  for (;;) {
    Rune c = ch();
    s.tokenStart = s.pos;

    switch (c) {
      case '\t':
      case '\v':
      case '\f':
      case ' ':
        s.pos++;
        if (skipTrivia_) {
          continue;
        }
        for (;;) {
          auto [ch1, size] = charAndSize();
          if (!stringutil::isWhiteSpaceSingleLine(ch1)) {
            break;
          }
          s.pos += size;
        }
        s.token = Kind::WhitespaceTrivia;
        break;
      case '\n':
      case '\r':
        s.tokenFlags |= TokenFlags::PrecedingLineBreak;
        if (skipTrivia_) {
          s.pos++;
          scanASCIIWhile([](unsigned char b) { return b == ' ' || (b >= '\t' && b <= '\r'); });
          continue;
        }
        if (c == '\r' && charAt(1) == '\n') {
          s.pos += 2;
        } else {
          s.pos++;
        }
        s.token = Kind::NewLineTrivia;
        break;
      case '!':
        if (charAt(1) == '=') {
          if (charAt(2) == '=') {
            s.pos += 3;
            s.token = Kind::ExclamationEqualsEqualsToken;
          } else {
            s.pos += 2;
            s.token = Kind::ExclamationEqualsToken;
          }
        } else {
          s.pos++;
          s.token = Kind::ExclamationToken;
        }
        break;
      case '"':
      case '\'':
        s.tokenValue = scanString(false /*jsxAttributeString*/);
        s.token = Kind::StringLiteral;
        break;
      case '`':
        s.token = scanTemplateAndSetTokenValue(false /*shouldEmitInvalidEscapeError*/);
        break;
      case '%':
        if (charAt(1) == '=') {
          s.pos += 2;
          s.token = Kind::PercentEqualsToken;
        } else {
          s.pos++;
          s.token = Kind::PercentToken;
        }
        break;
      case '&': {
        Rune next = charAt(1);
        if (next == '&') {
          if (charAt(2) == '=') {
            s.pos += 3;
            s.token = Kind::AmpersandAmpersandEqualsToken;
          } else {
            s.pos += 2;
            s.token = Kind::AmpersandAmpersandToken;
          }
        } else if (next == '=') {
          s.pos += 2;
          s.token = Kind::AmpersandEqualsToken;
        } else {
          s.pos++;
          s.token = Kind::AmpersandToken;
        }
        break;
      }
      case '(':
        s.pos++;
        s.token = Kind::OpenParenToken;
        break;
      case ')':
        s.pos++;
        s.token = Kind::CloseParenToken;
        break;
      case '*': {
        Rune next = charAt(1);
        if (next == '=') {
          s.pos += 2;
          s.token = Kind::AsteriskEqualsToken;
        } else if (next == '*') {
          if (charAt(2) == '=') {
            s.pos += 3;
            s.token = Kind::AsteriskAsteriskEqualsToken;
          } else {
            s.pos += 2;
            s.token = Kind::AsteriskAsteriskToken;
          }
        } else {
          s.pos++;
          if (s.skipJSDocLeadingAsterisks != 0 && !hasFlag(s.tokenFlags, TokenFlags::PrecedingJSDocLeadingAsterisks) &&
              hasFlag(s.tokenFlags, TokenFlags::PrecedingLineBreak)) {
            s.tokenFlags |= TokenFlags::PrecedingJSDocLeadingAsterisks;
            continue;
          }
          s.token = Kind::AsteriskToken;
        }
        break;
      }
      case '+': {
        Rune next = charAt(1);
        if (next == '=') {
          s.pos += 2;
          s.token = Kind::PlusEqualsToken;
        } else if (next == '+') {
          s.pos += 2;
          s.token = Kind::PlusPlusToken;
        } else {
          s.pos++;
          s.token = Kind::PlusToken;
        }
        break;
      }
      case ',':
        s.pos++;
        s.token = Kind::CommaToken;
        break;
      case '-': {
        Rune next = charAt(1);
        if (next == '=') {
          s.pos += 2;
          s.token = Kind::MinusEqualsToken;
        } else if (next == '-') {
          s.pos += 2;
          s.token = Kind::MinusMinusToken;
        } else {
          s.pos++;
          s.token = Kind::MinusToken;
        }
        break;
      }
      case '.': {
        Rune next = charAt(1);
        if (stringutil::isDigit(next)) {
          s.token = scanNumber();
        } else if (next == '.' && charAt(2) == '.') {
          s.pos += 3;
          s.token = Kind::DotDotDotToken;
        } else {
          s.pos++;
          s.token = Kind::DotToken;
        }
        break;
      }
      case '/':
        // Single-line comment
        if (charAt(1) == '/') {
          s.pos += 2;
          for (;;) {
            scanASCIIUntil<'\n', '\r'>();
            auto [ch1, size] = charAndSize();
            if (size == 0 || stringutil::isLineBreak(ch1)) {
              break;
            }
            s.pos += size;
          }
          processCommentDirective(s.tokenStart, s.pos, false);
          if (skipTrivia_) {
            continue;
          }
          s.token = Kind::SingleLineCommentTrivia;
          return s.token;
        }
        // Multi-line comment
        if (charAt(1) == '*') {
          s.pos += 2;
          bool isJSDoc = ch() == '*' && charAt(1) != '/';
          bool commentClosed = false;
          int32_t lastLineStart = s.tokenStart;
          for (;;) {
            scanASCIIUntil<'*', '\n', '\r'>();
            auto [ch1, size] = charAndSize();
            if (size == 0) {
              break;
            }
            if (ch1 == '*' && charAt(1) == '/') {
              s.pos += 2;
              commentClosed = true;
              break;
            }
            s.pos += size;
            if (stringutil::isLineBreak(ch1)) {
              lastLineStart = s.pos;
              s.tokenFlags |= TokenFlags::PrecedingLineBreak;
            }
          }
          if (isJSDoc) {
            s.tokenFlags |= TokenFlags::PrecedingJSDocComment;
            scanJSDocCommentForTags(slice(text_, s.tokenStart, s.pos));
          }
          processCommentDirective(lastLineStart, s.pos, true);
          if (!commentClosed) {
            error(diag::Asterisk_Slash_expected);
          }
          if (skipTrivia_) {
            continue;
          }
          if (!commentClosed) {
            s.tokenFlags |= TokenFlags::Unterminated;
          }
          s.token = Kind::MultiLineCommentTrivia;
          return s.token;
        }
        if (charAt(1) == '=') {
          s.pos += 2;
          s.token = Kind::SlashEqualsToken;
        } else {
          s.pos++;
          s.token = Kind::SlashToken;
        }
        break;
      case '0':
        if (charAt(1) == 'X' || charAt(1) == 'x') {
          int32_t start = s.pos;
          s.pos += 2;
          std::string digits = scanHexDigits(1, true, true);
          if (digits.empty()) {
            error(diag::Hexadecimal_digit_expected);
            digits = "0";
          }
          std::string_view rawText = slice(text_, start, s.pos);
          if (rawText.starts_with("0x") && rawText.substr(2) == digits) {
            s.tokenValue = std::string(rawText);
          } else {
            s.tokenValue = "0x" + digits;
          }
          s.tokenFlags |= TokenFlags::HexSpecifier;
          s.token = scanBigIntSuffix();
          break;
        }
        if (charAt(1) == 'B' || charAt(1) == 'b') {
          s.pos += 2;
          std::string digits = scanBinaryOrOctalDigits(2);
          if (digits.empty()) {
            error(diag::Binary_digit_expected);
            digits = "0";
          }
          s.tokenValue = "0b" + digits;
          s.tokenFlags |= TokenFlags::BinarySpecifier;
          s.token = scanBigIntSuffix();
          break;
        }
        if (charAt(1) == 'O' || charAt(1) == 'o') {
          s.pos += 2;
          std::string digits = scanBinaryOrOctalDigits(8);
          if (digits.empty()) {
            error(diag::Octal_digit_expected);
            digits = "0";
          }
          s.tokenValue = "0o" + digits;
          s.tokenFlags |= TokenFlags::OctalSpecifier;
          s.token = scanBigIntSuffix();
          break;
        }
        [[fallthrough]];
      case '1':
      case '2':
      case '3':
      case '4':
      case '5':
      case '6':
      case '7':
      case '8':
      case '9':
        s.token = scanNumber();
        break;
      case ':':
        s.pos++;
        s.token = Kind::ColonToken;
        break;
      case ';':
        s.pos++;
        s.token = Kind::SemicolonToken;
        break;
      case '<':
        if (charAt(1) == '<' && isConflictMarkerTrivia(text_, s.pos)) {
          s.pos = scanConflictMarkerTrivia(text_, s.pos, this);
          if (skipTrivia_) {
            continue;
          }
          s.token = Kind::ConflictMarkerTrivia;
          return s.token;
        }
        if (charAt(1) == '<') {
          if (charAt(2) == '=') {
            s.pos += 3;
            s.token = Kind::LessThanLessThanEqualsToken;
          } else {
            s.pos += 2;
            s.token = Kind::LessThanLessThanToken;
          }
        } else if (charAt(1) == '=') {
          s.pos += 2;
          s.token = Kind::LessThanEqualsToken;
        } else if (languageVariant_ == core::LanguageVariant::JSX && charAt(1) == '/' && charAt(2) != '*') {
          s.pos += 2;
          s.token = Kind::LessThanSlashToken;
        } else {
          s.pos++;
          s.token = Kind::LessThanToken;
        }
        break;
      case '=':
        if (charAt(1) == '=' && isConflictMarkerTrivia(text_, s.pos)) {
          s.pos = scanConflictMarkerTrivia(text_, s.pos, this);
          if (skipTrivia_) {
            continue;
          }
          s.token = Kind::ConflictMarkerTrivia;
          return s.token;
        }
        if (charAt(1) == '=') {
          if (charAt(2) == '=') {
            s.pos += 3;
            s.token = Kind::EqualsEqualsEqualsToken;
          } else {
            s.pos += 2;
            s.token = Kind::EqualsEqualsToken;
          }
        } else if (charAt(1) == '>') {
          s.pos += 2;
          s.token = Kind::EqualsGreaterThanToken;
        } else {
          s.pos++;
          s.token = Kind::EqualsToken;
        }
        break;
      case '>':
        if (charAt(1) == '>' && isConflictMarkerTrivia(text_, s.pos)) {
          s.pos = scanConflictMarkerTrivia(text_, s.pos, this);
          if (skipTrivia_) {
            continue;
          }
          s.token = Kind::ConflictMarkerTrivia;
          return s.token;
        }
        s.pos++;
        s.token = Kind::GreaterThanToken;
        break;
      case '?':
        if (charAt(1) == '.' && !stringutil::isDigit(charAt(2))) {
          s.pos += 2;
          s.token = Kind::QuestionDotToken;
        } else if (charAt(1) == '?') {
          if (charAt(2) == '=') {
            s.pos += 3;
            s.token = Kind::QuestionQuestionEqualsToken;
          } else {
            s.pos += 2;
            s.token = Kind::QuestionQuestionToken;
          }
        } else {
          s.pos++;
          s.token = Kind::QuestionToken;
        }
        break;
      case '[':
        s.pos++;
        s.token = Kind::OpenBracketToken;
        break;
      case ']':
        s.pos++;
        s.token = Kind::CloseBracketToken;
        break;
      case '^':
        if (charAt(1) == '=') {
          s.pos += 2;
          s.token = Kind::CaretEqualsToken;
        } else {
          s.pos++;
          s.token = Kind::CaretToken;
        }
        break;
      case '{':
        s.pos++;
        s.token = Kind::OpenBraceToken;
        break;
      case '|':
        if (charAt(1) == '|' && isConflictMarkerTrivia(text_, s.pos)) {
          s.pos = scanConflictMarkerTrivia(text_, s.pos, this);
          if (skipTrivia_) {
            continue;
          }
          s.token = Kind::ConflictMarkerTrivia;
          return s.token;
        }
        if (charAt(1) == '|') {
          if (charAt(2) == '=') {
            s.pos += 3;
            s.token = Kind::BarBarEqualsToken;
          } else {
            s.pos += 2;
            s.token = Kind::BarBarToken;
          }
        } else if (charAt(1) == '=') {
          s.pos += 2;
          s.token = Kind::BarEqualsToken;
        } else {
          s.pos++;
          s.token = Kind::BarToken;
        }
        break;
      case '}':
        s.pos++;
        s.token = Kind::CloseBraceToken;
        break;
      case '~':
        s.pos++;
        s.token = Kind::TildeToken;
        break;
      case '@':
        s.pos++;
        s.token = Kind::AtToken;
        break;
      case '\\':
        if (scanIdentifier(0, IdentifierVariant::Standard)) {
          s.token = getIdentifierToken(s.tokenValue);
        } else {
          scanInvalidCharacter();
        }
        break;
      case '#':
        if (charAt(1) == '!') {
          if (s.pos == 0) {
            s.pos += 2;
            for (;;) {
              auto [ch1, size] = charAndSize();
              if (size <= 0 || stringutil::isLineBreak(ch1)) {
                break;
              }
              s.pos += size;
            }
            continue;
          }
          errorAt(diag::X_can_only_be_used_at_the_start_of_a_file, s.pos, 2);
          s.pos += 2;
          s.token = Kind::Unknown;
          break;
        }
        if (!scanIdentifier(1, IdentifierVariant::Standard)) {
          errorAt(diag::Invalid_character, s.pos - 1, 1);
          s.tokenValue = "#";
        }
        s.token = Kind::PrivateIdentifier;
        break;
      default: {
        if (c < 0) {
          s.token = Kind::EndOfFile;
          break;
        }
        if (scanIdentifier(0, IdentifierVariant::Standard)) {
          s.token = getIdentifierToken(s.tokenValue);
          break;
        }
        auto [ch1, size] = charAndSize();
        if (ch1 == utf8::runeError) {
          errorAt(diag::File_appears_to_be_binary, 0, 0);
          s.pos = len(text_);
          s.token = Kind::NonTextFileMarkerTrivia;
          break;
        }
        if (stringutil::isWhiteSpaceSingleLine(ch1)) {
          s.pos += size;
          // If we get here and it's not 0x0085 (nextLine), then we're handling non-ASCII whitespace.
          // Handle skipTrivia like we do in the space case above.
          if (ch1 == 0x0085 || skipTrivia_) {
            continue;
          }
          for (;;) {
            auto next = charAndSize();
            if (!stringutil::isWhiteSpaceSingleLine(next.rune)) {
              break;
            }
            s.pos += next.size;
          }
          s.token = Kind::WhitespaceTrivia;
          return s.token;
        }
        if (stringutil::isLineBreak(ch1)) {
          s.tokenFlags |= TokenFlags::PrecedingLineBreak;
          s.pos += size;
          continue;
        }
        scanInvalidCharacter();
        break;
      }
    }
    return s.token;
  }
}

void Scanner::processCommentDirective(int32_t start, int32_t end, bool multiline) {
  // Skip starting slashes and whitespace
  int32_t pos = start;
  if (multiline) {
    // Skip whitespace
    while (pos < end && (byteAt(text_, pos) == ' ' || byteAt(text_, pos) == '\t')) {
      pos++;
    }
    // Skip combinations of / and *
    while (pos < end && (byteAt(text_, pos) == '/' || byteAt(text_, pos) == '*')) {
      pos++;
    }
  } else {
    // Skip opening //
    pos += 2;
    // Skip another / if present
    while (pos < end && byteAt(text_, pos) == '/') {
      pos++;
    }
  }
  // Skip whitespace
  while (pos < end && (byteAt(text_, pos) == ' ' || byteAt(text_, pos) == '\t')) {
    pos++;
  }
  // Directive must start with '@'
  if (!(pos < end && byteAt(text_, pos) == '@')) {
    return;
  }
  pos++;
  ast::CommentDirectiveKind kind;
  std::string_view rest = from(text_, pos);
  if (rest.starts_with("ts-expect-error")) {
    kind = ast::CommentDirectiveKind::ExpectError;
  } else if (rest.starts_with("ts-ignore")) {
    kind = ast::CommentDirectiveKind::Ignore;
  } else {
    return;
  }
  commentDirectives_.resize(state_.commentDirectiveStart + state_.commentDirectiveCount);
  commentDirectives_.push_back(ast::CommentDirective{core::newTextRange(start, end), kind});
  state_.commentDirectiveCount++;
}

Kind Scanner::reScanLessThanToken() {
  if (state_.token == Kind::LessThanLessThanToken) {
    state_.pos = state_.tokenStart + 1;
    state_.token = Kind::LessThanToken;
  }
  return state_.token;
}

Kind Scanner::reScanGreaterThanToken() {
  if (state_.token == Kind::GreaterThanToken) {
    reScanGreaterThanTokenInner();
  }
  return state_.token;
}

void Scanner::reScanGreaterThanTokenInner() {
  ScannerState& s = state_;
  s.pos = s.tokenStart + 1;
  if (ch() == '>') {
    if (charAt(1) == '>') {
      if (charAt(2) == '=') {
        s.pos += 3;
        s.token = Kind::GreaterThanGreaterThanGreaterThanEqualsToken;
      } else {
        s.pos += 2;
        s.token = Kind::GreaterThanGreaterThanGreaterThanToken;
      }
    } else if (charAt(1) == '=') {
      s.pos += 2;
      s.token = Kind::GreaterThanGreaterThanEqualsToken;
    } else {
      s.pos++;
      s.token = Kind::GreaterThanGreaterThanToken;
    }
  } else if (ch() == '=') {
    s.pos++;
    s.token = Kind::GreaterThanEqualsToken;
  }
}

Kind Scanner::reScanTemplateToken(bool isTaggedTemplate) {
  state_.pos = state_.tokenStart;
  state_.token = scanTemplateAndSetTokenValue(!isTaggedTemplate);
  return state_.token;
}

Kind Scanner::reScanAsteriskEqualsToken() {
  TSPP_ASSERT(state_.token == Kind::AsteriskEqualsToken, "'ReScanAsteriskEqualsToken' should only be called on a '*='");
  state_.pos = state_.tokenStart + 1;
  state_.token = Kind::EqualsToken;
  return state_.token;
}

Kind Scanner::reScanSlashToken(bool reportErrors) {
  ScannerState& s = state_;
  bool shouldReportErrors = reportErrors;
  if (s.token == Kind::SlashToken || s.token == Kind::SlashEqualsToken) {
    // Quickly get to the end of regex such that we know the flags
    int32_t startOfRegExpBody = s.tokenStart + 1;
    int32_t p = startOfRegExpBody;
    bool inEscape = false;
    bool namedCaptureGroups = false;
    // Although nested character classes are allowed in Unicode Sets mode, an unescaped slash is nevertheless
    // invalid even in a character class in any Unicode mode (Section 12.9.5), so nested character classes are
    // not handled in the first pass.
    bool inCharacterClass = false;
    for (;;) {
      // If we reach the end of a file, or hit a newline, then this is an unterminated
      // regex. Report error and return what we have so far.
      if (p >= end_) {
        s.tokenFlags |= TokenFlags::Unterminated;
        break;
      }
      Rune c = byteAt(text_, p);
      if (stringutil::isLineBreak(c)) {
        s.tokenFlags |= TokenFlags::Unterminated;
        break;
      } else if (inEscape) {
        // Parsing an escape character; reset the flag and just advance to the next char.
        inEscape = false;
      } else if (c == '/' && !inCharacterClass) {
        // A slash within a character class is permissible, but in general it signals the end of the regexp literal.
        break;
      } else if (c == '[') {
        inCharacterClass = true;
      } else if (c == '\\') {
        inEscape = true;
      } else if (c == ']') {
        inCharacterClass = false;
      } else if (!inCharacterClass && c == '(' && p + 1 < end_ && byteAt(text_, p + 1) == '?' && p + 2 < end_ &&
                 byteAt(text_, p + 2) == '<' &&
                 (p + 3 >= end_ || (byteAt(text_, p + 3) != '=' && byteAt(text_, p + 3) != '!'))) {
        namedCaptureGroups = true;
      }
      p++;
    }

    int32_t endOfRegExpBody = p;
    if (hasFlag(s.tokenFlags, TokenFlags::Unterminated)) {
      // Search for the nearest unbalanced bracket for better recovery. Since the expression is
      // invalid anyways, we take nested square brackets into consideration for the best guess.
      p = startOfRegExpBody;
      inEscape = false;
      int characterClassDepth = 0;
      bool inDecimalQuantifier = false;
      int groupDepth = 0;
      while (p < endOfRegExpBody) {
        Rune c = byteAt(text_, p);
        if (inEscape) {
          inEscape = false;
        } else if (c == '\\') {
          inEscape = true;
        } else if (c == '[') {
          characterClassDepth++;
        } else if (c == ']' && characterClassDepth != 0) {
          characterClassDepth--;
        } else if (characterClassDepth == 0) {
          if (c == '{') {
            inDecimalQuantifier = true;
          } else if (c == '}' && inDecimalQuantifier) {
            inDecimalQuantifier = false;
          } else if (!inDecimalQuantifier) {
            if (c == '(') {
              groupDepth++;
            } else if (c == ')' && groupDepth != 0) {
              groupDepth--;
            } else if (c == ')' || c == ']' || c == '}') {
              // We encountered an unbalanced bracket outside a character class. Treat this position as the end of
              // regex.
              break;
            }
          }
        }
        p++;
      }
      // Whitespaces and semicolons at the end are not likely to be part of the regex
      while (p > startOfRegExpBody) {
        auto [c, size] = utf8::decodeLastRuneInString(text_.substr(0, static_cast<size_t>(p)));
        if (stringutil::isWhiteSpaceLike(c) || c == ';') {
          p -= size;
        } else {
          break;
        }
      }
      errorAt(diag::Unterminated_regular_expression_literal, s.tokenStart, p - s.tokenStart);
    } else {
      // Consume the slash character
      p++;
      int32_t regExpFlags = 0;
      while (p < end_) {
        auto [c, size] = utf8::decodeRuneInString(from(text_, p));
        if (c == utf8::runeError || !isIdentifierPart(c)) {
          break;
        }
        if (shouldReportErrors) {
          int32_t flag = charCodeToRegExpFlag(c);
          if (flag == 0) {
            errorAt(diag::Unknown_regular_expression_flag, p, size);
          } else if ((regExpFlags & flag) != 0) {
            errorAt(diag::Duplicate_regular_expression_flag, p, size);
          } else if (((regExpFlags | flag) & regularExpressionFlagsAnyUnicodeMode) ==
                     regularExpressionFlagsAnyUnicodeMode) {
            errorAt(diag::The_Unicode_u_flag_and_the_Unicode_Sets_v_flag_cannot_be_set_simultaneously, p, size);
          } else {
            regExpFlags |= flag;
            checkRegularExpressionFlagAvailability(flag, p, size);
          }
        }
        p += size;
      }
      if (shouldReportErrors) {
        s.pos = startOfRegExpBody;
        int32_t saveEnd = end_;
        int32_t saveTokenPos = s.tokenStart;
        TokenFlags saveTokenFlags = s.tokenFlags;
        end_ = endOfRegExpBody;
        RegExpParser parser(*this, endOfRegExpBody, regExpFlags, namedCaptureGroups);
        parser.run();
        end_ = saveEnd;
        s.pos = p;
        s.tokenStart = saveTokenPos;
        s.tokenFlags = saveTokenFlags;
      } else {
        s.pos = p;
      }
    }

    s.pos = p;
    s.tokenValue.setSlice(slice(text_, s.tokenStart, s.pos));
    s.token = Kind::RegularExpressionLiteral;
  }
  return s.token;
}

Kind Scanner::reScanJsxToken(bool allowMultilineJsxText) {
  state_.pos = state_.fullStartPos;
  state_.tokenStart = state_.fullStartPos;
  state_.token = scanJsxTokenEx(allowMultilineJsxText);
  return state_.token;
}

Kind Scanner::reScanHashToken() {
  if (state_.token == Kind::PrivateIdentifier) {
    state_.pos = state_.tokenStart + 1;
    state_.token = Kind::HashToken;
  }
  return state_.token;
}

Kind Scanner::reScanQuestionToken() {
  TSPP_ASSERT(state_.token == Kind::QuestionQuestionToken, "'reScanQuestionToken' should only be called on a '?\?'");
  state_.pos = state_.tokenStart + 1;
  state_.token = Kind::QuestionToken;
  return state_.token;
}

Kind Scanner::scanJsxToken() { return scanJsxTokenEx(true /*allowMultilineJsxText*/); }

Kind Scanner::scanJsxTokenEx(bool allowMultilineJsxText) {
  ScannerState& s = state_;
  s.fullStartPos = s.pos;
  s.tokenStart = s.pos;
  Rune c = ch();
  if (c < 0) {
    s.token = Kind::EndOfFile;
  } else if (c == '<') {
    if (charAt(1) == '/') {
      s.pos += 2;
      s.token = Kind::LessThanSlashToken;
    } else {
      s.pos++;
      s.token = Kind::LessThanToken;
    }
  } else if (c == '{') {
    s.pos++;
    s.token = Kind::OpenBraceToken;
  } else {
    // First non-whitespace character on this line.
    int32_t firstNonWhitespace = 0;
    // These initial values are special because the first line is:
    // firstNonWhitespace = 0 to indicate that we want leading whitespace
    for (;;) {
      auto [ch1, size] = charAndSize();
      if (size == 0 || ch1 == '{') {
        break;
      }
      if (ch1 == '<') {
        if (isConflictMarkerTrivia(text_, s.pos)) {
          s.pos = scanConflictMarkerTrivia(text_, s.pos, this);
          s.token = Kind::ConflictMarkerTrivia;
          return s.token;
        }
        break;
      }
      if (ch1 == '>') {
        errorAt(diag::Unexpected_token_Did_you_mean_or_gt, s.pos, 1);
      } else if (ch1 == '}') {
        errorAt(diag::Unexpected_token_Did_you_mean_or_rbrace, s.pos, 1);
      }
      // If firstNonWhitespace is 0, we have only seen whitespace so far. If we see a line break, we want to
      // ignore that whitespace.
      if (stringutil::isLineBreak(ch1) && firstNonWhitespace == 0) {
        firstNonWhitespace = -1;
      } else if (!allowMultilineJsxText && stringutil::isLineBreak(ch1) && firstNonWhitespace > 0) {
        // Stop JsxText on each line during formatting. This allows the formatter to indent each line correctly.
        break;
      } else if (!stringutil::isWhiteSpaceLike(ch1)) {
        firstNonWhitespace = s.pos;
      }
      s.pos += size;
    }
    s.tokenValue.setSlice(slice(text_, s.fullStartPos, s.pos));
    s.token = Kind::JsxText;
    if (firstNonWhitespace == -1) {
      s.token = Kind::JsxTextAllWhiteSpaces;
    }
  }
  return s.token;
}

// Scans a JSX identifier; these differ from normal identifiers in that they allow dashes
Kind Scanner::scanJsxIdentifier() {
  // '#' is not a valid JSX identifier character, so a private identifier is left for the parser to report.
  if (state_.token != Kind::PrivateIdentifier && tokenIsIdentifierOrKeyword(state_.token)) {
    // An identifier or keyword has already been parsed - check for a `-` or a single instance of `:` and then
    // append it and everything after it to the token. This mutates the visible token without advancing to a new
    // token; scanIdentifierParts is reused to ensure Unicode escapes are handled.
    state_.tokenValue += scanIdentifierParts(IdentifierVariant::JSX);
    state_.token = getIdentifierToken(state_.tokenValue);
  }
  return state_.token;
}

Kind Scanner::scanJsxAttributeValue() {
  ScannerState& s = state_;
  s.fullStartPos = s.pos;
  // Skip whitespace between '=' and the value so tokenStart lands on the opening quote, not on trivia.
  for (;;) {
    auto [ch1, size] = charAndSize();
    if (size <= 0 || !stringutil::isWhiteSpaceLike(ch1)) {
      break;
    }
    s.pos += size;
  }
  s.tokenStart = s.pos;
  switch (ch()) {
    case '"':
    case '\'':
      s.tokenValue = scanString(true /*jsxAttributeString*/);
      s.token = Kind::StringLiteral;
      return s.token;
    default:
      // If this scans anything other than `{`, it's a parse error.
      return scan();
  }
}

Kind Scanner::reScanJsxAttributeValue() {
  state_.pos = state_.fullStartPos;
  state_.tokenStart = state_.fullStartPos;
  return scanJsxAttributeValue();
}

// In addition to the usual JSDoc kinds, can also return Kind::JSDocCommentTextToken
Kind Scanner::scanJSDocCommentTextToken(bool inBackticks) {
  ScannerState& s = state_;
  s.fullStartPos = s.pos;
  s.tokenFlags = TokenFlags::None;
  if (s.pos >= len(text_)) {
    s.token = Kind::EndOfFile;
    return s.token;
  }
  s.tokenStart = s.pos;
  for (;;) {
    auto [ch1, size] = charAndSize();
    if (!(s.pos < len(text_) && !stringutil::isLineBreak(ch1) && ch1 != '`')) {
      break;
    }
    if (!inBackticks) {
      if (ch1 == '{') {
        break;
      } else if (ch1 == '@' && s.pos >= 0) {
        // @ doesn't start a new tag inside ``, and elsewhere, only after whitespace and before identifier
        Rune previous = utf8::decodeLastRuneInString(text_.substr(0, static_cast<size_t>(s.pos))).rune;
        if (stringutil::isWhiteSpaceSingleLine(previous)) {
          Rune next = utf8::decodeRuneInString(from(text_, s.pos + size)).rune;
          if (isIdentifierStart(next)) {
            break;
          }
        }
      }
    }
    s.pos += size;
  }
  if (s.pos == s.tokenStart) {
    return scanJSDocToken();
  }
  s.tokenValue.setSlice(slice(text_, s.tokenStart, s.pos));
  s.token = Kind::JSDocCommentTextToken;
  return s.token;
}

// Peek at the character at the current scanner position (expected to be right after '@') and return true if a
// JSDoc tag can follow. Identifier starts indicate a tag name. Whitespace, newlines, and EOF are also accepted to
// support incomplete tags for code completion.
bool Scanner::canFollowJSDocAt() const {
  if (state_.pos >= len(text_)) {
    return true;
  }
  Rune c = utf8::decodeRuneInString(from(text_, state_.pos)).rune;
  return isIdentifierStart(c) || stringutil::isWhiteSpaceSingleLine(c) || stringutil::isLineBreak(c);
}

Kind Scanner::scanJSDocToken() {
  ScannerState& s = state_;
  s.fullStartPos = s.pos;
  s.tokenFlags = TokenFlags::None;
  if (s.pos >= len(text_)) {
    s.token = Kind::EndOfFile;
    return s.token;
  }

  s.tokenStart = s.pos;
  auto [c, size] = charAndSize();
  s.pos += size;
  switch (c) {
    case '\t':
    case '\v':
    case '\f':
    case ' ':
      for (;;) {
        auto [ch2, size2] = charAndSize();
        if (size2 <= 0 || !stringutil::isWhiteSpaceSingleLine(ch2)) {
          break;
        }
        s.pos += size2;
      }
      s.token = Kind::WhitespaceTrivia;
      return s.token;
    case '@':
      s.token = Kind::AtToken;
      return s.token;
    case '\r':
      if (ch() == '\n') {
        s.pos++;
      }
      [[fallthrough]];
    case '\n':
      s.tokenFlags |= TokenFlags::PrecedingLineBreak;
      s.token = Kind::NewLineTrivia;
      return s.token;
    case '*':
      s.token = Kind::AsteriskToken;
      return s.token;
    case '{':
      s.token = Kind::OpenBraceToken;
      return s.token;
    case '}':
      s.token = Kind::CloseBraceToken;
      return s.token;
    case '[':
      s.token = Kind::OpenBracketToken;
      return s.token;
    case ']':
      s.token = Kind::CloseBracketToken;
      return s.token;
    case '(':
      s.token = Kind::OpenParenToken;
      return s.token;
    case ')':
      s.token = Kind::CloseParenToken;
      return s.token;
    case '<':
      s.token = Kind::LessThanToken;
      return s.token;
    case '>':
      s.token = Kind::GreaterThanToken;
      return s.token;
    case '=':
      s.token = Kind::EqualsToken;
      return s.token;
    case ',':
      s.token = Kind::CommaToken;
      return s.token;
    case '.':
      s.token = Kind::DotToken;
      return s.token;
    case '`':
      s.token = Kind::BacktickToken;
      return s.token;
    case '#':
      s.token = Kind::HashToken;
      return s.token;
    default:
      break;
  }

  s.pos = s.tokenStart;
  if (scanIdentifier(0, IdentifierVariant::JSX)) {
    s.token = getIdentifierToken(s.tokenValue);
    return s.token;
  }
  s.pos = s.tokenStart + size;
  s.token = Kind::Unknown;
  return s.token;
}

bool Scanner::scanIdentifier(int32_t prefixLength, IdentifierVariant variant) {
  ScannerState& s = state_;
  int32_t start = s.pos;
  s.pos += prefixLength;
  int32_t identifierStart = s.pos;
  Rune c = ch();
  // Fast path for simple ASCII identifiers
  if (variant != IdentifierVariant::JSX && (stringutil::isASCIILetter(c) || c == '_' || c == '$')) {
    s.pos++;
    scanASCIIIdentifierParts();
    c = ch();
    if (c < utf8::runeSelf && c != '\\') {
      s.tokenValue.setSlice(slice(text_, start, s.pos));
      return true;
    }
    s.pos = identifierStart;
  }
  auto [ch1, size] = charAndSize();
  if (isIdentifierStart(ch1)) {
    core::LanguageVariant languageVariant =
        variant == IdentifierVariant::JSX ? core::LanguageVariant::JSX : core::LanguageVariant::Standard;
    for (;;) {
      s.pos += size;
      RuneAndSize next = charAndSize();
      ch1 = next.rune;
      size = next.size;
      if (!isIdentifierPartEx(ch1, languageVariant)) {
        break;
      }
    }
    s.tokenValue.setSlice(slice(text_, start, s.pos));
    if (ch1 == '\\') {
      s.tokenValue += scanIdentifierParts(variant);
    }
    return true;
  }
  if (ch1 == '\\') {
    Rune escaped = 0;
    if (scanIdentifierEscape(isIdentifierStart, variant == IdentifierVariant::RegExpGroupName, escaped)) {
      std::string value(slice(text_, start, identifierStart));
      utf8::appendRune(value, escaped);
      value += scanIdentifierParts(variant);
      s.tokenValue = std::move(value);
      return true;
    }
  }
  return false;
}

std::string Scanner::scanIdentifierParts(IdentifierVariant variant) {
  ScannerState& s = state_;
  std::string sb;
  int32_t start = s.pos;
  core::LanguageVariant languageVariant =
      variant == IdentifierVariant::JSX ? core::LanguageVariant::JSX : core::LanguageVariant::Standard;
  for (;;) {
    auto [ch1, size] = charAndSize();
    if (isIdentifierPartEx(ch1, languageVariant)) {
      s.pos += size;
      continue;
    }
    if (ch1 == '\\') {
      int32_t escapeStart = s.pos;
      Rune escaped = 0;
      if (scanIdentifierEscape([languageVariant](Rune r) { return isIdentifierPartEx(r, languageVariant); },
                               variant == IdentifierVariant::RegExpGroupName, escaped)) {
        sb.append(slice(text_, start, escapeStart));
        utf8::appendRune(sb, escaped);
        start = s.pos;
        continue;
      }
    }
    break;
  }
  sb.append(slice(text_, start, s.pos));
  return sb;
}

template <typename IsValid>
bool Scanner::scanIdentifierEscape(IsValid isValid, bool allowSurrogatePairEscape, Rune& escaped) {
  Rune peeked = peekUnicodeEscape();
  if (peeked >= 0 && isValid(peeked)) {
    escaped = scanUnicodeEscape(true);
    return true;
  }
  if (allowSurrogatePairEscape && charAt(2) != '{' && stringutil::isHighSurrogate(peeked)) {
    // Unlike normal identifiers, group names in regular expressions, whether in Unicode mode or not,
    // accept \u HexLeadSurrogate \u HexTrailSurrogate as part of RegExpIdentifierName.
    // See https://github.com/tc39/ecma262/pull/1869 for the change.
    int32_t savedPos = state_.pos;
    TokenFlags savedTokenFlags = state_.tokenFlags;
    scanUnicodeEscape(false);
    // scanLowSurrogateEscape also accepts the braced form used in string literals,
    // but RegExpIdentifierName does not allow it.
    if (charAt(2) != '{') {
      Rune codePoint = 0;
      if (scanLowSurrogateEscape(peeked, codePoint) && isValid(codePoint)) {
        escaped = codePoint;
        return true;
      }
    }
    state_.pos = savedPos;
    state_.tokenFlags = savedTokenFlags;
  }
  return false;
}

std::string Scanner::scanString(bool jsxAttributeString) {
  ScannerState& s = state_;
  Rune quote = ch();
  if (quote == '\'') {
    s.tokenFlags |= TokenFlags::SingleQuote;
  }
  s.pos++;
  // Fast path for simple strings without escape sequences.
  std::string_view rest = from(text_, s.pos);
  size_t strLen = rest.find(static_cast<char>(quote));
  if (strLen == 0) {
    s.pos++;
    return "";
  }
  if (strLen != std::string_view::npos) {
    std::string_view str = rest.substr(0, strLen);
    if (jsxAttributeString || (str.find('\\') == std::string_view::npos && str.find('\r') == std::string_view::npos &&
                               str.find('\n') == std::string_view::npos)) {
      s.pos += static_cast<int32_t>(strLen) + 1;
      return std::string(str);
    }
  }
  std::string sb;
  int32_t start = s.pos;
  for (;;) {
    Rune c = ch();
    if (c < 0) {
      sb.append(slice(text_, start, s.pos));
      s.tokenFlags |= TokenFlags::Unterminated;
      error(diag::Unterminated_string_literal);
      break;
    }
    if (c == quote) {
      sb.append(slice(text_, start, s.pos));
      s.pos++;
      break;
    }
    if (c == '\\' && !jsxAttributeString) {
      sb.append(slice(text_, start, s.pos));
      sb.append(scanEscapeSequence(EscapeSequenceScanningFlags::String | EscapeSequenceScanningFlags::ReportErrors));
      start = s.pos;
      continue;
    }
    if ((c == '\n' || c == '\r') && !jsxAttributeString) {
      sb.append(slice(text_, start, s.pos));
      s.tokenFlags |= TokenFlags::Unterminated;
      error(diag::Unterminated_string_literal);
      break;
    }
    s.pos++;
  }
  return sb;
}

Kind Scanner::scanTemplateAndSetTokenValue(bool shouldEmitInvalidEscapeError) {
  ScannerState& s = state_;
  bool startedWithBacktick = ch() == '`';
  s.pos++;
  int32_t start = s.pos;
  std::string value;
  Kind token;
  for (;;) {
    scanASCIIWhile([](unsigned char b) { return b != '`' && b != '$' && b != '\\' && b != '\r'; });
    Rune c = ch();
    if (c < 0 || c == '`') {
      value.append(slice(text_, start, s.pos));
      if (c == '`') {
        s.pos++;
      } else {
        s.tokenFlags |= TokenFlags::Unterminated;
        error(diag::Unterminated_template_literal);
      }
      token = startedWithBacktick ? Kind::NoSubstitutionTemplateLiteral : Kind::TemplateTail;
      break;
    }
    if (c == '$' && charAt(1) == '{') {
      value.append(slice(text_, start, s.pos));
      s.pos += 2;
      token = startedWithBacktick ? Kind::TemplateHead : Kind::TemplateMiddle;
      break;
    }
    if (c == '\\') {
      value.append(slice(text_, start, s.pos));
      value.append(scanEscapeSequence(EscapeSequenceScanningFlags::String |
                                      (shouldEmitInvalidEscapeError ? EscapeSequenceScanningFlags::ReportErrors
                                                                    : EscapeSequenceScanningFlags::None)));
      start = s.pos;
      continue;
    }
    // Speculated ECMAScript 6 Spec 11.8.6.1:
    // <CR><LF> and <CR> LineTerminatorSequences are normalized to <LF> for Template Values
    if (c == '\r') {
      value.append(slice(text_, start, s.pos));
      s.pos++;
      if (ch() == '\n') {
        s.pos++;
      }
      value.append("\n");
      start = s.pos;
      continue;
    }
    s.pos++;
  }
  s.tokenValue = std::move(value);
  return token;
}

std::string Scanner::scanEscapeSequence(EscapeSequenceScanningFlags flags) {
  using F = EscapeSequenceScanningFlags;
  ScannerState& s = state_;
  int32_t start = s.pos;
  s.pos++;
  Rune c = ch();
  if (c < 0) {
    error(diag::Unexpected_end_of_text);
    return "";
  }
  s.pos++;
  switch (c) {
    case '0':
      // Although '0' preceding any digit is treated as LegacyOctalEscapeSequence,
      // '\08' should separately be interpreted as '\0' + '8'.
      if (!stringutil::isDigit(ch())) {
        return std::string(1, '\0');
      }
      // '\01', '\011'
      [[fallthrough]];
    case '1':
    case '2':
    case '3':
      // '\1', '\17', '\177'
      if (stringutil::isOctalDigit(ch())) {
        s.pos++;
      }
      // '\17', '\177'
      [[fallthrough]];
    case '4':
    case '5':
    case '6':
    case '7': {
      // '\4', '\47' but not '\477'
      if (stringutil::isOctalDigit(ch())) {
        s.pos++;
      }
      // '\47'
      s.tokenFlags |= TokenFlags::ContainsInvalidEscape;
      if (hasFlag(flags, F::ReportInvalidEscapeErrors)) {
        auto code = static_cast<Rune>(parseIntSaturating(slice(text_, start + 1, s.pos), 8, 32));
        std::array<char, 8> hex{};
        std::snprintf(hex.data(), hex.size(), "\\x%02x", static_cast<unsigned>(code));
        if (hasFlag(flags, F::RegularExpression) && !hasFlag(flags, F::AtomEscape) && c != '0') {
          errorAt(
              diag::
                  Octal_escape_sequences_and_backreferences_are_not_allowed_in_a_character_class_If_this_was_intended_as_an_escape_sequence_use_the_syntax_0_instead,
              start, s.pos - start, std::string(hex.data()));
        } else {
          errorAt(diag::Octal_escape_sequences_are_not_allowed_Use_the_syntax_0, start, s.pos - start,
                  std::string(hex.data()));
        }
        return runeString(code);
      }
      return std::string(slice(text_, start, s.pos));
    }
    case '8':
    case '9':
      // the invalid '\8' and '\9'
      s.tokenFlags |= TokenFlags::ContainsInvalidEscape;
      if (hasFlag(flags, F::ReportInvalidEscapeErrors)) {
        if (hasFlag(flags, F::RegularExpression) && !hasFlag(flags, F::AtomEscape)) {
          errorAt(diag::Decimal_escape_sequences_and_backreferences_are_not_allowed_in_a_character_class, start,
                  s.pos - start);
        } else {
          errorAt(diag::Escape_sequence_0_is_not_allowed, start, s.pos - start,
                  std::string(slice(text_, start, s.pos)));
        }
        return runeString(c);
      }
      return std::string(slice(text_, start, s.pos));
    case 'b':
      return "\b";
    case 't':
      return "\t";
    case 'n':
      return "\n";
    case 'v':
      return "\v";
    case 'f':
      return "\f";
    case 'r':
      return "\r";
    case '\'':
      return "'";
    case '"':
      return "\"";
    case 'u': {
      // '\uDDDD' and '\u{DDDDDD}'
      bool extended = ch() == '{';
      s.pos -= 2;
      Rune codePoint = scanUnicodeEscape(hasFlag(flags, F::ReportInvalidEscapeErrors));
      if (extended) {
        if (!hasFlag(flags, F::AllowExtendedUnicodeEscape)) {
          s.tokenFlags |= TokenFlags::ContainsInvalidEscape;
          if (hasFlag(flags, F::ReportInvalidEscapeErrors)) {
            errorAt(
                diag::
                    Unicode_escape_sequences_are_only_available_when_the_Unicode_u_flag_or_the_Unicode_Sets_v_flag_is_set,
                start, s.pos - start);
          }
        }
        if (codePoint < 0) {
          return std::string(slice(text_, start, s.pos));
        }
        // In string literals, a high surrogate \u{...} followed by a low surrogate escape forms a single code point,
        // exactly as adjacent UTF-16 code units would in a JavaScript string.
        if (!hasFlag(flags, F::RegularExpression) && stringutil::isHighSurrogate(codePoint)) {
          Rune combined = 0;
          if (scanLowSurrogateEscape(codePoint, combined)) {
            return runeString(combined);
          }
        }
        std::string out;
        stringutil::encodeJSStringRune(out, codePoint);
        return out;
      }
      if (codePoint < 0) {
        return std::string(slice(text_, start, s.pos));
      } else if (stringutil::isHighSurrogate(codePoint)) {
        if (!hasFlag(flags, F::RegularExpression)) {
          // Combine \uHigh followed by any low surrogate escape (\uLow or \u{Low}) into a single code point in string
          // literals, matching how adjacent UTF-16 code units pair in a JavaScript string.
          Rune combined = 0;
          if (scanLowSurrogateEscape(codePoint, combined)) {
            return runeString(combined);
          }
        } else if (hasFlag(flags, F::AnyUnicodeMode) && ch() == '\\' && charAt(1) == 'u' && charAt(2) != '{') {
          // In regex AnyUnicodeMode, combine \uHigh\uLow so scanClassRanges can compare the pair numerically. In
          // non-unicode regex mode they are separate atoms, and extended \u{...} escapes never combine.
          int32_t savedPos = s.pos;
          Rune nextCodePoint = scanUnicodeEscape(hasFlag(flags, F::ReportInvalidEscapeErrors));
          if (stringutil::isLowSurrogate(nextCodePoint)) {
            return runeString(stringutil::surrogatePairToCodePoint(codePoint, nextCodePoint));
          }
          s.pos = savedPos;
        }
      }
      // Lone surrogate: encode as CESU-8 so it survives losslessly. In a non-unicode regex this also lets
      // scanClassRanges compare it numerically.
      std::string out;
      stringutil::encodeJSStringRune(out, codePoint);
      return out;
    }
    case 'x': {
      // '\xDD'
      for (; s.pos < start + 4; s.pos++) {
        if (!stringutil::isHexDigit(ch())) {
          s.tokenFlags |= TokenFlags::ContainsInvalidEscape;
          if (hasFlag(flags, F::ReportInvalidEscapeErrors)) {
            error(diag::Hexadecimal_digit_expected);
          }
          return std::string(slice(text_, start, s.pos));
        }
      }
      s.tokenFlags |= TokenFlags::HexEscape;
      auto escapedValue = static_cast<Rune>(parseIntSaturating(slice(text_, start + 2, s.pos), 16, 32));
      return runeString(escapedValue);
    }
    case '\r':
      // when encountering a LineContinuation (i.e. a backslash and a line terminator sequence),
      // the line terminator is interpreted to be "the empty code unit sequence".
      if (ch() == '\n') {
        s.pos++;
      }
      [[fallthrough]];
    case '\n':
      return "";
    default: {
      // c was read as a single byte; for multi-byte UTF-8 characters, decode the full rune and advance past all
      // its bytes.
      if (c >= utf8::runeSelf) {
        s.pos--;  // back up past the single-byte advance
        auto decoded = utf8::decodeRuneInString(from(text_, s.pos));
        c = decoded.rune;
        s.pos += decoded.size;
      }
      // LineContinuation: a backslash followed by a line terminator is "the empty code unit sequence".
      if (c == 0x2028 || c == 0x2029) {
        return "";
      }
      if (hasFlag(flags, F::AnyUnicodeMode) ||
          (hasFlag(flags, F::RegularExpression) && !hasFlag(flags, F::AnnexB) && isIdentifierPart(c))) {
        errorAt(diag::This_character_cannot_be_escaped_in_a_regular_expression, start, s.pos - start);
      }
      return runeString(c);
    }
  }
}

// Known to be at \u
Rune Scanner::scanUnicodeEscape(bool shouldEmitInvalidEscapeError) {
  ScannerState& s = state_;
  s.pos += 2;
  int32_t start = s.pos;
  bool extended = ch() == '{';
  std::string hexDigits;
  if (extended) {
    s.pos++;
    hexDigits = scanHexDigits(1, true, false);
  } else {
    s.tokenFlags |= TokenFlags::UnicodeEscape;
    hexDigits = scanHexDigits(4, false, false);
  }
  if (hexDigits.empty()) {
    s.tokenFlags |= TokenFlags::ContainsInvalidEscape;
    if (shouldEmitInvalidEscapeError) {
      error(diag::Hexadecimal_digit_expected);
    }
    return -1;
  }
  int64_t hexValue = parseIntSaturating(hexDigits, 16, 32);
  if (extended) {
    bool isInvalidExtendedEscape = false;
    if (hexValue > 0x10FFFF) {
      if (shouldEmitInvalidEscapeError) {
        errorAt(diag::An_extended_Unicode_escape_value_must_be_between_0x0_and_0x10FFFF_inclusive, start + 1,
                s.pos - start - 1);
      }
      isInvalidExtendedEscape = true;
    }
    if (s.pos >= end_) {
      if (shouldEmitInvalidEscapeError) {
        error(diag::Unexpected_end_of_text);
      }
      isInvalidExtendedEscape = true;
    } else if (ch() == '}') {
      s.pos++;
    } else {
      if (shouldEmitInvalidEscapeError) {
        error(diag::Unterminated_Unicode_escape_sequence);
      }
      isInvalidExtendedEscape = true;
    }
    if (isInvalidExtendedEscape) {
      s.tokenFlags |= TokenFlags::ContainsInvalidEscape;
      return -1;
    }
    s.tokenFlags |= TokenFlags::ExtendedUnicodeEscape;
  }
  return static_cast<Rune>(hexValue);
}

// scanLowSurrogateEscape attempts to consume a low-surrogate Unicode escape ('\uLow' or '\u{Low}') immediately
// following an already-scanned high surrogate and combine them into a single supplementary code point. On failure
// it restores the scanner position and returns false.
bool Scanner::scanLowSurrogateEscape(Rune high, Rune& combined) {
  if (ch() != '\\' || charAt(1) != 'u') {
    return false;
  }
  int32_t savedPos = state_.pos;
  TokenFlags savedTokenFlags = state_.tokenFlags;
  // Speculatively scan the escape with diagnostics suppressed: if it isn't a low surrogate we rewind below, and the
  // caller re-scans the same escape and reports any error then.
  Rune low = scanUnicodeEscape(false);
  if (stringutil::isLowSurrogate(low)) {
    combined = stringutil::surrogatePairToCodePoint(high, low);
    return true;
  }
  state_.pos = savedPos;
  state_.tokenFlags = savedTokenFlags;
  return false;
}

// Current character is known to be a backslash. Check for Unicode escape of the form '\uXXXX' or '\u{XXXXXX}' and
// return code point value if valid Unicode escape is found. Otherwise return -1.
Rune Scanner::peekUnicodeEscape() {
  if (charAt(1) == 'u') {
    int32_t savePos = state_.pos;
    TokenFlags saveTokenFlags = state_.tokenFlags;
    Rune codePoint = scanUnicodeEscape(false);
    state_.pos = savePos;
    state_.tokenFlags = saveTokenFlags;
    return codePoint;
  }
  return -1;
}

Kind Scanner::scanNumber() {
  ScannerState& s = state_;
  int32_t start = s.pos;
  std::string fixedPart;
  if (ch() == '0') {
    s.pos++;
    if (ch() == '_') {
      s.tokenFlags |= TokenFlags::ContainsSeparator | TokenFlags::ContainsInvalidSeparator;
      errorAt(diag::Numeric_separators_are_not_allowed_here, s.pos, 1);
      s.pos = start;
      fixedPart = scanNumberFragment();
    } else {
      bool isOctal = false;
      std::string_view digits = scanDigits(isOctal);
      if (digits.empty()) {
        fixedPart = "0";
      } else if (!isOctal) {
        s.tokenFlags |= TokenFlags::ContainsLeadingZero;
        fixedPart = std::string(digits);
      } else {
        int64_t val = parseIntSaturating(digits, 8, 64);
        s.tokenValue = formatInt(val, 10);
        s.tokenFlags |= TokenFlags::Octal;
        bool withMinus = s.token == Kind::MinusToken;
        std::string literal = std::string(withMinus ? "-" : "") + "0o" + formatInt(val, 8);
        if (withMinus) {
          start--;
        }
        errorAt(diag::Octal_literals_are_not_allowed_Use_the_syntax_0, start, s.pos - start, literal);
        return Kind::NumericLiteral;
      }
    }
  } else {
    fixedPart = scanNumberFragment();
  }
  int32_t fixedPartEnd = s.pos;
  std::string fractionalPart;
  std::string exponentPreamble;
  std::string exponentPart;
  if (ch() == '.') {
    s.pos++;
    fractionalPart = scanNumberFragment();
  }
  int32_t end = s.pos;
  if (ch() == 'E' || ch() == 'e') {
    s.pos++;
    s.tokenFlags |= TokenFlags::Scientific;
    if (ch() == '+' || ch() == '-') {
      s.pos++;
    }
    int32_t startNumericPart = s.pos;
    exponentPart = scanNumberFragment();
    if (exponentPart.empty()) {
      error(diag::Digit_expected);
    } else {
      exponentPreamble = std::string(slice(text_, end, startNumericPart));
      end = s.pos;
    }
  }
  if (hasFlag(s.tokenFlags, TokenFlags::ContainsSeparator)) {
    s.tokenValue = fixedPart;
    if (!fractionalPart.empty()) {
      s.tokenValue += "." + fractionalPart;
    }
    if (!exponentPart.empty()) {
      s.tokenValue += exponentPreamble + exponentPart;
    }
  } else {
    s.tokenValue.setSlice(slice(text_, start, end));
  }
  if (hasFlag(s.tokenFlags, TokenFlags::ContainsLeadingZero)) {
    errorAt(diag::Decimals_with_leading_zeros_are_not_allowed, start, s.pos - start);
    s.tokenValue = jsnum::fromString(s.tokenValue).toString();
    return Kind::NumericLiteral;
  }
  Kind result;
  if (fixedPartEnd == s.pos) {
    result = scanBigIntSuffix();
  } else {
    s.tokenValue = jsnum::fromString(s.tokenValue).toString();
    result = Kind::NumericLiteral;
  }
  if (isIdentifierStart(charAndSize().rune)) {
    int32_t idStart = s.pos;
    std::string id = scanIdentifierParts(IdentifierVariant::Standard);
    if (result != Kind::BigIntLiteral && id.size() == 1 && byteAt(text_, idStart) == 'n') {
      if (hasFlag(s.tokenFlags, TokenFlags::Scientific)) {
        errorAt(diag::A_bigint_literal_cannot_use_exponential_notation, start, s.pos - start);
        return result;
      }
      if (fixedPartEnd < idStart) {
        errorAt(diag::A_bigint_literal_must_be_an_integer, start, s.pos - start);
        return result;
      }
    }
    errorAt(diag::An_identifier_or_keyword_cannot_immediately_follow_a_numeric_literal, idStart, s.pos - idStart);
    s.pos = idStart;
  }
  return result;
}

std::string Scanner::scanNumberFragment() {
  ScannerState& s = state_;
  int32_t start = s.pos;
  bool allowSeparator = false;
  bool isPreviousTokenSeparator = false;
  std::string result;
  for (;;) {
    int32_t before = s.pos;
    scanASCIIWhile([](unsigned char b) { return b >= '0' && b <= '9'; });
    if (s.pos > before) {
      allowSeparator = true;
      isPreviousTokenSeparator = false;
    }
    if (ch() == '_') {
      s.tokenFlags |= TokenFlags::ContainsSeparator;
      if (allowSeparator) {
        allowSeparator = false;
        isPreviousTokenSeparator = true;
        result.append(slice(text_, start, s.pos));
      } else {
        s.tokenFlags |= TokenFlags::ContainsInvalidSeparator;
        if (isPreviousTokenSeparator) {
          errorAt(diag::Multiple_consecutive_numeric_separators_are_not_permitted, s.pos, 1);
        } else {
          errorAt(diag::Numeric_separators_are_not_allowed_here, s.pos, 1);
        }
      }
      s.pos++;
      start = s.pos;
      continue;
    }
    break;
  }
  if (isPreviousTokenSeparator) {
    s.tokenFlags |= TokenFlags::ContainsInvalidSeparator;
    errorAt(diag::Numeric_separators_are_not_allowed_here, s.pos - 1, 1);
  }
  if (result.empty()) {
    return std::string(slice(text_, start, s.pos));
  }
  result.append(slice(text_, start, s.pos));
  return result;
}

std::string_view Scanner::scanDigits(bool& isOctal) {
  int32_t start = state_.pos;
  isOctal = true;
  while (stringutil::isDigit(ch())) {
    if (!stringutil::isOctalDigit(ch())) {
      isOctal = false;
    }
    state_.pos++;
  }
  return slice(text_, start, state_.pos);
}

std::string Scanner::scanHexDigits(int32_t minCount, bool scanAsManyAsPossible, bool canHaveSeparators) {
  ScannerState& s = state_;
  int32_t digitCount = 0;
  int32_t start = s.pos;
  bool allowSeparator = false;
  bool isPreviousTokenSeparator = false;
  while (digitCount < minCount || scanAsManyAsPossible) {
    Rune c = ch();
    if (stringutil::isHexDigit(c)) {
      allowSeparator = canHaveSeparators;
      isPreviousTokenSeparator = false;
      digitCount++;
    } else if (canHaveSeparators && c == '_') {
      s.tokenFlags |= TokenFlags::ContainsSeparator;
      if (allowSeparator) {
        allowSeparator = false;
        isPreviousTokenSeparator = true;
      } else if (isPreviousTokenSeparator) {
        errorAt(diag::Multiple_consecutive_numeric_separators_are_not_permitted, s.pos, 1);
      } else {
        errorAt(diag::Numeric_separators_are_not_allowed_here, s.pos, 1);
      }
    } else {
      break;
    }
    s.pos++;
  }
  if (isPreviousTokenSeparator) {
    errorAt(diag::Numeric_separators_are_not_allowed_here, s.pos - 1, 1);
  }
  if (digitCount < minCount) {
    return "";
  }
  std::string digits;
  digits.reserve(static_cast<size_t>(s.pos - start));
  bool dropSeparators = hasFlag(s.tokenFlags, TokenFlags::ContainsSeparator);
  for (char c : slice(text_, start, s.pos)) {
    if (dropSeparators && c == '_') {
      continue;
    }
    // standardize hex literals to lowercase
    digits.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
  }
  return digits;
}

std::string Scanner::scanBinaryOrOctalDigits(int32_t base) {
  ScannerState& s = state_;
  std::string sb;
  bool allowSeparator = false;
  bool isPreviousTokenSeparator = false;
  for (;;) {
    Rune c = ch();
    if (stringutil::isDigit(c) && c - '0' < base) {
      sb.push_back(static_cast<char>(c));
      allowSeparator = true;
      isPreviousTokenSeparator = false;
    } else if (c == '_') {
      s.tokenFlags |= TokenFlags::ContainsSeparator;
      if (allowSeparator) {
        allowSeparator = false;
        isPreviousTokenSeparator = true;
      } else if (isPreviousTokenSeparator) {
        errorAt(diag::Multiple_consecutive_numeric_separators_are_not_permitted, s.pos, 1);
      } else {
        errorAt(diag::Numeric_separators_are_not_allowed_here, s.pos, 1);
      }
    } else {
      break;
    }
    s.pos++;
  }
  if (isPreviousTokenSeparator) {
    errorAt(diag::Numeric_separators_are_not_allowed_here, s.pos - 1, 1);
  }
  return sb;
}

Kind Scanner::scanBigIntSuffix() {
  ScannerState& s = state_;
  if (ch() == 'n') {
    s.tokenValue += "n";
    if (hasFlag(s.tokenFlags, TokenFlags::BinaryOrOctalSpecifier)) {
      s.tokenValue = jsnum::parsePseudoBigInt(s.tokenValue) + "n";
    }
    s.pos++;
    return Kind::BigIntLiteral;
  }
  s.tokenValue = jsnum::fromString(s.tokenValue).toString();
  return Kind::NumericLiteral;
}

void Scanner::scanInvalidCharacter() {
  int32_t size = charAndSize().size;
  errorAt(diag::Invalid_character, state_.pos, size);
  state_.pos += size;
  state_.token = Kind::Unknown;
}

Kind getIdentifierToken(std::string_view str) {
  if (Kind keyword = lookupKeyword(str); keyword != Kind::Unknown) {
    return keyword;
  }
  return Kind::Identifier;
}

bool isValidIdentifier(std::string_view s) {
  if (s.empty()) {
    return false;
  }
  for (int32_t i = 0; i < len(s);) {
    auto [c, size] = utf8::decodeRuneInString(from(s, i));
    if ((i == 0 && !isIdentifierStart(c)) || (i != 0 && !isIdentifierPart(c))) {
      return false;
    }
    i += size;
  }
  return true;
}

namespace {

// Section 6.1.4
bool isWordCharacter(Rune c) { return stringutil::isASCIILetter(c) || stringutil::isDigit(c) || c == '_'; }

constexpr std::array<std::string_view, static_cast<size_t>(Kind::Count)> tokenToText = [] {
  std::array<std::string_view, static_cast<size_t>(Kind::Count)> result{};
  for (const TextKind& entry : textToTokenEntries) {
    result[static_cast<size_t>(entry.kind)] = entry.text;
  }
  for (const TextKind& entry : textToKeywordEntries) {
    result[static_cast<size_t>(entry.kind)] = entry.text;
  }
  return result;
}();

}  // namespace

bool isIdentifierStart(Rune c) {
  return stringutil::isASCIILetter(c) || c == '_' || c == '$' ||
         (c >= utf8::runeSelf && stringutil::isUnicodeIdentifierStart(c));
}

bool isIdentifierPart(Rune c) { return isIdentifierPartEx(c, core::LanguageVariant::Standard); }

bool isIdentifierPartEx(Rune c, core::LanguageVariant languageVariant) {
  return isWordCharacter(c) || c == '$' || (c >= utf8::runeSelf && stringutil::isUnicodeIdentifierPart(c)) ||
         // ":" is part of JSXNamespacedName, but not JSXIdentifier.
         (languageVariant == core::LanguageVariant::JSX && c == '-');
}

std::string_view tokenToString(Kind token) { return tokenToText[static_cast<size_t>(token)]; }

Kind stringToToken(std::string_view s) {
  for (const TextKind& entry : textToTokenEntries) {
    if (entry.text == s) {
      return entry.kind;
    }
  }
  return lookupKeyword(s);
}

std::vector<std::string> getViableKeywordSuggestions() {
  std::vector<std::string> result;
  for (const TextKind& entry : textToKeywordEntries) {
    if (entry.text.size() > 2) {
      result.emplace_back(entry.text);
    }
  }
  return result;
}

namespace {

[[maybe_unused]] bool couldStartTrivia(std::string_view text, int32_t pos) {
  // Keep in sync with skipTrivia
  unsigned char c = byteAt(text, pos);
  switch (c) {
    // Characters that could start normal trivia
    case '\r':
    case '\n':
    case '\t':
    case '\v':
    case '\f':
    case ' ':
    case '/':
    // Characters that could start conflict marker trivia
    case '<':
    case '|':
    case '=':
    case '>':
      return true;
    case '#':
      // Only if its the beginning can we have #! trivia
      return pos == 0;
    default:
      return c > maxAsciiCharacter;
  }
}

bool isShebangTrivia(std::string_view text, int32_t pos) {
  if (text.size() < 2) {
    return false;
  }
  TSPP_ASSERT(pos == 0, "Shebangs check must only be done at the start of the file");
  return text[0] == '#' && text[1] == '!';
}

int32_t scanShebangTrivia(std::string_view text, int32_t pos) {
  pos += 2;
  while (pos < len(text)) {
    auto [c, size] = utf8::decodeRuneInString(from(text, pos));
    if (stringutil::isLineBreak(c)) {
      break;
    }
    pos += size;
  }
  return pos;
}

}  // namespace

int32_t skipTrivia(std::string_view text, int32_t pos) { return skipTriviaEx(text, pos, nullptr); }

int32_t skipTriviaEx(std::string_view text, int32_t pos, const SkipTriviaOptions* options) {
  if (ast::positionIsSynthesized(pos)) {
    return pos;
  }
  SkipTriviaOptions defaults;
  if (options == nullptr) {
    options = &defaults;
  }
  int32_t textLen = len(text);
  bool canConsumeStar = false;
  // Keep in sync with couldStartTrivia
  for (;;) {
    if (pos >= textLen) {
      return pos;
    }
    auto [c, size] = utf8::decodeRuneInString(from(text, pos));
    switch (c) {
      case '\r':
        if (pos + 1 < textLen && text[static_cast<size_t>(pos + 1)] == '\n') {
          pos++;
        }
        [[fallthrough]];
      case '\n':
        pos++;
        if (options->stopAfterLineBreak) {
          return pos;
        }
        canConsumeStar = options->inJSDoc;
        continue;
      case '\t':
      case '\v':
      case '\f':
      case ' ':
        pos++;
        continue;
      case '/':
        if (options->stopAtComments) {
          break;
        }
        if (pos + 1 < textLen) {
          if (text[static_cast<size_t>(pos + 1)] == '/') {
            pos += 2;
            while (pos < textLen) {
              auto next = utf8::decodeRuneInString(from(text, pos));
              if (stringutil::isLineBreak(next.rune)) {
                break;
              }
              pos += next.size;
            }
            canConsumeStar = false;
            continue;
          }
          if (text[static_cast<size_t>(pos + 1)] == '*') {
            pos += 2;
            while (pos < textLen) {
              if (text[static_cast<size_t>(pos)] == '*' && (pos + 1 < textLen) &&
                  text[static_cast<size_t>(pos + 1)] == '/') {
                pos += 2;
                break;
              }
              pos += utf8::decodeRuneInString(from(text, pos)).size;
            }
            canConsumeStar = false;
            continue;
          }
        }
        break;
      case '<':
      case '|':
      case '=':
      case '>':
        if (isConflictMarkerTrivia(text, pos)) {
          pos = scanConflictMarkerTrivia(text, pos, nullptr);
          canConsumeStar = false;
          continue;
        }
        break;
      case '#':
        if (pos == 0 && isShebangTrivia(text, pos)) {
          pos = scanShebangTrivia(text, pos);
          canConsumeStar = false;
          continue;
        }
        break;
      case '*':
        if (canConsumeStar) {
          pos++;
          canConsumeStar = false;
          continue;
        }
        break;
      default:
        if (c > static_cast<Rune>(maxAsciiCharacter) && stringutil::isWhiteSpaceLike(c)) {
          pos += size;
          continue;
        }
        break;
    }
    return pos;
  }
}

bool isConflictMarkerTrivia(std::string_view text, int32_t pos) {
  TSPP_ASSERT(pos >= 0, "pos < 0");
  // Fast reject: a conflict marker is the same byte repeated seven times. If the second byte differs, it cannot be
  // a marker, so skip the line-start check entirely.
  if (pos + 1 >= len(text) || byteAt(text, pos + 1) != byteAt(text, pos)) {
    return false;
  }
  // Conflict markers must be at the start of a line.
  bool atLineStart = pos == 0 || stringutil::isLineBreak(byteAt(text, pos - 1));
  if (!atLineStart && byteAt(text, pos - 1) > maxAsciiCharacter) {
    Rune prev = utf8::decodeLastRuneInString(text.substr(0, static_cast<size_t>(pos))).rune;
    atLineStart = stringutil::isLineBreak(prev);
  }
  if (atLineStart) {
    unsigned char c = byteAt(text, pos);
    if (pos + mergeConflictMarkerLength < len(text)) {
      for (int32_t i = 0; i < mergeConflictMarkerLength; ++i) {
        if (byteAt(text, pos + i) != c) {
          return false;
        }
      }
      return c == '=' || byteAt(text, pos + mergeConflictMarkerLength) == ' ';
    }
  }
  return false;
}

int32_t scanConflictMarkerTrivia(std::string_view text, int32_t pos, Scanner* reporter) {
  if (reporter != nullptr) {
    reporter->errorAt(diag::Merge_conflict_marker_encountered, pos, mergeConflictMarkerLength);
  }
  auto [c, size] = utf8::decodeRuneInString(from(text, pos));
  int32_t length = len(text);
  if (c == '<' || c == '>') {
    while (pos < length && !stringutil::isLineBreak(c)) {
      pos += size;
      auto next = utf8::decodeRuneInString(from(text, pos));
      c = next.rune;
      size = next.size;
    }
  } else {
    TSPP_ASSERT(c == '|' || c == '=', "Assertion failed: ch must be either '|' or '='");
    // Consume everything from the start of a ||||||| or ======= marker to the start
    // of the next ======= or >>>>>>> marker.
    while (pos < length) {
      unsigned char currentChar = byteAt(text, pos);
      if ((currentChar == '=' || currentChar == '>') && static_cast<Rune>(currentChar) != c &&
          isConflictMarkerTrivia(text, pos)) {
        break;
      }
      pos++;
    }
  }
  return pos;
}

std::string_view getShebang(std::string_view text) {
  if (!isShebangTrivia(text, 0)) {
    return {};
  }
  int32_t end = scanShebangTrivia(text, 0);
  return text.substr(0, static_cast<size_t>(end));
}

// The offset in contents, the source text between the delimiters of a string or no-substitution template literal,
// at which the first valueOffset bytes of the literal's value end, or -1 if that point is inside an escape sequence
// or past the end of the value.
int32_t getStringLiteralSourceOffset(std::string_view contents, int32_t valueOffset, bool isTemplate) {
  Scanner s;
  s.setText(contents);
  int32_t value = 0;
  while (value < valueOffset && s.state_.pos < len(contents)) {
    if (byteAt(contents, s.state_.pos) == '\\') {
      value += static_cast<int32_t>(
          s.scanEscapeSequence(EscapeSequenceScanningFlags::String | EscapeSequenceScanningFlags::ReportErrors).size());
    } else if (isTemplate && byteAt(contents, s.state_.pos) == '\r') {
      // Template values normalize CR and CRLF to LF.
      s.state_.pos++;
      if (s.ch() == '\n') {
        s.state_.pos++;
      }
      value++;
    } else {
      s.state_.pos++;
      value++;
    }
  }
  if (value != valueOffset) {
    return -1;
  }
  return s.state_.pos;
}

std::unique_ptr<Scanner> getScannerForSourceFile(ast::SourceFile* sourceFile, int32_t pos) {
  auto s = std::make_unique<Scanner>();
  s->setText(sourceFile->text);
  s->resetPos(pos);
  s->setLanguageVariant(sourceFile->languageVariant);
  s->scan();
  return s;
}

Kind scanTokenAtPosition(ast::SourceFile* sourceFile, int32_t pos) {
  return getScannerForSourceFile(sourceFile, pos)->token();
}

core::TextRange getRangeOfTokenAtPosition(ast::SourceFile* sourceFile, int32_t pos) {
  std::unique_ptr<Scanner> s = getScannerForSourceFile(sourceFile, pos);
  return core::newTextRange(s->tokenStart(), s->tokenEnd());
}

namespace {

core::TextRange getErrorRangeForArrowFunction(ast::SourceFile* sourceFile, ast::Node* node) {
  int32_t pos = skipTrivia(sourceFile->text, node->pos());
  ast::Node* body = node->body();
  if (body != nullptr && body->kind == Kind::Block) {
    int32_t startLine = getECMALineOfPosition(sourceFile, body->pos());
    int32_t endLine = getECMALineOfPosition(sourceFile, body->end());
    if (startLine < endLine) {
      // The arrow function spans multiple lines, make the error span be the first line, inclusive.
      return core::newTextRange(pos, getECMAEndLinePosition(sourceFile, startLine) + 1);
    }
  }
  return core::newTextRange(pos, node->end());
}

ast::Node* findOriginatingJSDocSatisfiesTag(ast::SourceFile* sourceFile, ast::Node* node) {
  ast::Node* targetType = node->asSatisfiesExpression()->type;
  if (!core::hasFlag(targetType->flags, ast::NodeFlags::Reparsed)) {
    return nullptr;
  }
  for (ast::Node* current = node->parent; current != nullptr; current = current->parent) {
    if (!core::hasFlag(current->flags, ast::NodeFlags::HasJSDoc)) {
      continue;
    }
    ast::Node* firstSatisfiesTag = nullptr;
    for (ast::Node* jsDoc : current->eagerJSDoc(sourceFile)) {
      if (ast::NodeList* tags = jsDoc->asJSDoc()->tags; tags != nullptr) {
        for (ast::Node* tag : tags->nodes) {
          if (!ast::isJSDocSatisfiesTag(tag)) {
            continue;
          }
          if (firstSatisfiesTag == nullptr) {
            firstSatisfiesTag = tag;
          }
          if (ast::Node* typeExpr = tag->asJSDocSatisfiesTag()->typeExpression; typeExpr != nullptr) {
            if (ast::Node* t = typeExpr->type(); t != nullptr && t->loc == targetType->loc) {
              return tag;
            }
          }
        }
      }
    }
    return firstSatisfiesTag;
  }
  return nullptr;
}

}  // namespace

core::TextRange getErrorRangeForNode(ast::SourceFile* sourceFile, ast::Node* node) {
  ast::Node* errorNode = node;
  switch (node->kind) {
    case Kind::SourceFile: {
      int32_t pos = skipTrivia(sourceFile->text, 0);
      if (pos == len(sourceFile->text)) {
        return core::newTextRange(0, 0);
      }
      return getRangeOfTokenAtPosition(sourceFile, pos);
    }
    // This list is a work in progress. Add missing node kinds to improve their error spans
    case Kind::FunctionDeclaration:
    case Kind::MethodDeclaration:
      if (core::hasFlag(node->flags, ast::NodeFlags::Reparsed)) {
        errorNode = node;
        break;
      }
      [[fallthrough]];
    case Kind::VariableDeclaration:
    case Kind::BindingElement:
    case Kind::ClassDeclaration:
    case Kind::InterfaceDeclaration:
    case Kind::ModuleDeclaration:
    case Kind::EnumDeclaration:
    case Kind::EnumMember:
    case Kind::FunctionExpression:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::TypeAliasDeclaration:
    case Kind::JSTypeAliasDeclaration:
    case Kind::PropertyDeclaration:
    case Kind::PropertySignature:
    case Kind::NamespaceImport:
      errorNode = ast::getNameOfDeclaration(node);
      break;
    case Kind::ClassExpression:
      errorNode = node->name();
      break;
    case Kind::ArrowFunction:
      return getErrorRangeForArrowFunction(sourceFile, node);
    case Kind::CaseClause:
    case Kind::DefaultClause: {
      int32_t start = skipTrivia(sourceFile->text, node->pos());
      int32_t end = node->end();
      std::span<ast::Node* const> statements = node->statements();
      if (!statements.empty()) {
        end = statements[0]->pos();
      }
      return core::newTextRange(start, end);
    }
    case Kind::ReturnStatement:
    case Kind::YieldExpression: {
      int32_t pos = skipTrivia(sourceFile->text, node->pos());
      return getRangeOfTokenAtPosition(sourceFile, pos);
    }
    case Kind::SatisfiesExpression: {
      if (ast::Node* jsDocSatisfiesTag = findOriginatingJSDocSatisfiesTag(sourceFile, node);
          jsDocSatisfiesTag != nullptr) {
        int32_t pos = skipTrivia(sourceFile->text, jsDocSatisfiesTag->tagName()->pos());
        return getRangeOfTokenAtPosition(sourceFile, pos);
      }
      int32_t pos = skipTrivia(sourceFile->text, node->asSatisfiesExpression()->expression->end());
      return getRangeOfTokenAtPosition(sourceFile, pos);
    }
    case Kind::Constructor: {
      if (core::hasFlag(node->flags, ast::NodeFlags::Reparsed)) {
        errorNode = node;
        break;
      }
      std::unique_ptr<Scanner> s = getScannerForSourceFile(sourceFile, node->pos());
      int32_t start = s->tokenStart();
      while (s->token() != Kind::ConstructorKeyword && s->token() != Kind::StringLiteral &&
             s->token() != Kind::EndOfFile) {
        s->scan();
      }
      return core::newTextRange(start, s->tokenEnd());
    }
    default:
      break;
  }
  if (errorNode == nullptr) {
    // If we don't have a better node, then just set the error on the first token of construct.
    return getRangeOfTokenAtPosition(sourceFile, node->pos());
  }
  int32_t pos = errorNode->pos();
  if (!ast::nodeIsMissing(errorNode) && !ast::isJsxText(errorNode)) {
    pos = skipTrivia(sourceFile->text, pos);
  }
  return core::newTextRange(pos, errorNode->end());
}

int32_t getTokenPosOfNode(ast::Node* node, ast::SourceFile* sourceFile, bool includeJSDoc) {
  if (ast::nodeIsMissing(node)) {
    return node->pos();
  }
  if ((node->kind >= ast::FirstJSDocNode && node->kind <= ast::LastJSDocNode) || node->kind == Kind::JsxText) {
    SkipTriviaOptions opts{.stopAtComments = true};
    return skipTriviaEx(sourceFile->text, node->pos(), &opts);
  }
  if (includeJSDoc) {
    std::span<ast::Node* const> jsdocs = node->jsDoc(sourceFile);
    if (!jsdocs.empty()) {
      return getTokenPosOfNode(jsdocs[0], sourceFile, false /*includeJSDoc*/);
    }
  }
  SkipTriviaOptions opts{.inJSDoc = core::hasFlag(node->flags, ast::NodeFlags::JSDoc)};
  return skipTriviaEx(sourceFile->text, node->pos(), &opts);
}

int32_t computeLineOfPosition(std::span<const core::TextPos> lineStarts, int32_t pos) {
  int32_t low = 0;
  auto high = static_cast<int32_t>(lineStarts.size()) - 1;
  while (low <= high) {
    int32_t middle = low + ((high - low) >> 1);
    int32_t value = lineStarts[middle];
    if (value < pos) {
      low = middle + 1;
    } else if (value > pos) {
      high = middle - 1;
    } else {
      return middle;
    }
  }
  return low - 1;
}

std::span<const core::TextPos> getECMALineStarts(ast::SourceFile* sourceFile) { return sourceFile->ecmaLineMap(); }

int32_t getECMALineOfPosition(ast::SourceFile* sourceFile, int32_t pos) {
  return computeLineOfPosition(getECMALineStarts(sourceFile), pos);
}

int32_t getECMAEndLinePosition(ast::SourceFile* sourceFile, int32_t line) {
  int32_t pos = getECMALineStarts(sourceFile)[line];
  for (;;) {
    auto [ch, size] = gostd::utf8::decodeRuneInString(sourceFile->text.substr(pos));
    if (size == 0 || stringutil::isLineBreak(ch)) {
      return pos - 1;
    }
    pos += size;
  }
}

void getLeadingCommentRanges(std::string_view text, int32_t pos, CommentRangeCallback yield) {
  iterateCommentRanges(text, pos, false, yield);
}

void getTrailingCommentRanges(std::string_view text, int32_t pos, CommentRangeCallback yield) {
  iterateCommentRanges(text, pos, true, yield);
}

// Calls yield with each comment range following the provided position, until yield returns false. Single-line
// comment ranges include the leading double-slash characters but not the ending line break. Multi-line comment
// ranges include the leading slash-asterisk and trailing asterisk-slash characters.
void iterateCommentRanges(std::string_view text, int32_t pos, bool trailing, CommentRangeCallback yield) {
  int32_t pendingPos = 0;
  int32_t pendingEnd = 0;
  Kind pendingKind = Kind::Unknown;
  bool pendingHasTrailingNewLine = false;
  bool hasPendingCommentRange = false;
  bool collecting = trailing;
  auto newCommentRange = [](Kind kind, int32_t start, int32_t end, bool hasTrailingNewLine) {
    ast::CommentRange range;
    static_cast<core::TextRange&>(range) = core::newTextRange(start, end);
    range.kind = kind;
    range.hasTrailingNewLine = hasTrailingNewLine;
    return range;
  };
  if (pos == 0) {
    collecting = true;
    if (isShebangTrivia(text, pos)) {
      pos = scanShebangTrivia(text, pos);
    }
  }
  bool scanning = true;
  while (scanning && pos >= 0 && pos < len(text)) {
    auto [ch, size] = gostd::utf8::decodeRuneInString(text.substr(pos));
    switch (ch) {
      case '\r':
        if (pos + 1 < len(text) && text[pos + 1] == '\n') {
          pos++;
        }
        [[fallthrough]];
      case '\n':
        pos++;
        if (trailing) {
          scanning = false;
          break;
        }
        collecting = true;
        if (hasPendingCommentRange) {
          pendingHasTrailingNewLine = true;
        }
        break;
      case '\t':
      case '\v':
      case '\f':
      case ' ':
        pos++;
        break;
      case '/': {
        char nextChar = 0;
        if (pos + 1 < len(text)) {
          nextChar = text[pos + 1];
        }
        bool hasTrailingNewLine = false;
        if (nextChar == '/' || nextChar == '*') {
          Kind kind = nextChar == '/' ? Kind::SingleLineCommentTrivia : Kind::MultiLineCommentTrivia;
          int32_t startPos = pos;
          pos += 2;
          if (nextChar == '/') {
            while (pos < len(text)) {
              auto [c, s] = gostd::utf8::decodeRuneInString(text.substr(pos));
              if (stringutil::isLineBreak(c)) {
                hasTrailingNewLine = true;
                break;
              }
              pos += s;
            }
          } else {
            size_t i = text.find("*/", static_cast<size_t>(pos));
            if (i != std::string_view::npos) {
              pos = static_cast<int32_t>(i) + 2;
            } else {
              pos = len(text);
            }
          }
          if (collecting) {
            if (hasPendingCommentRange) {
              if (!yield(newCommentRange(pendingKind, pendingPos, pendingEnd, pendingHasTrailingNewLine))) {
                return;
              }
            }
            pendingPos = startPos;
            pendingEnd = pos;
            pendingKind = kind;
            pendingHasTrailingNewLine = hasTrailingNewLine;
            hasPendingCommentRange = true;
          }
          break;
        }
        scanning = false;
        break;
      }
      default:
        if (ch > 0x7F && stringutil::isWhiteSpaceLike(ch)) {
          if (hasPendingCommentRange && stringutil::isLineBreak(ch)) {
            pendingHasTrailingNewLine = true;
          }
          pos += size;
          break;
        }
        scanning = false;
        break;
    }
  }
  if (hasPendingCommentRange) {
    yield(newCommentRange(pendingKind, pendingPos, pendingEnd, pendingHasTrailingNewLine));
  }
}

}  // namespace tspp::scanner
