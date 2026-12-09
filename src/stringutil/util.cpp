#include "stringutil/util.hpp"

namespace tspp::stringutil {

namespace {

// Byte layout of a code point in U+D000-U+DFFF (lead nibble 0xD); see Go's util.go.
constexpr unsigned char surrogateUTF8Lead = 0xED;
constexpr Rune surrogateUTF8LeadBits = 0xD000;
constexpr unsigned char utf8ContMarker = 0x80;
constexpr unsigned char utf8ContMax = 0xBF;
constexpr unsigned char utf8ContMask = 0x3F;
constexpr unsigned char surrogateUTF8Byte1Min = 0xA0;
constexpr unsigned char surrogateUTF8Byte1Max = 0xBF;

}  // namespace

bool isWhiteSpaceLike(Rune ch) { return isWhiteSpaceSingleLine(ch) || isLineBreak(ch); }

bool isWhiteSpaceSingleLine(Rune ch) {
  // Note: nextLine is in the Zs space, and should be considered to be a whitespace.
  // It is explicitly not a line-break as it isn't in the exact set specified by EcmaScript.
  switch (ch) {
    case ' ':     // space
    case '\t':    // tab
    case '\v':    // verticalTab
    case '\f':    // formFeed
    case 0x0085:  // nextLine
    case 0x00A0:  // nonBreakingSpace
    case 0x1680:  // ogham
    case 0x2000:  // enQuad
    case 0x2001:  // emQuad
    case 0x2002:  // enSpace
    case 0x2003:  // emSpace
    case 0x2004:  // threePerEmSpace
    case 0x2005:  // fourPerEmSpace
    case 0x2006:  // sixPerEmSpace
    case 0x2007:  // figureSpace
    case 0x2008:  // punctuationEmSpace
    case 0x2009:  // thinSpace
    case 0x200A:  // hairSpace
    case 0x200B:  // zeroWidthSpace
    case 0x202F:  // narrowNoBreakSpace
    case 0x205F:  // mathematicalSpace
    case 0x3000:  // ideographicSpace
    case 0xFEFF:  // byteOrderMark
      return true;
    default:
      return false;
  }
}

bool isLineBreak(Rune ch) {
  // ES5 7.3: only LF, CR, LS and PS are line terminators. Other new line or line breaking characters are
  // treated as white space but not as line terminators.
  switch (ch) {
    case '\n':    // lineFeed
    case '\r':    // carriageReturn
    case 0x2028:  // lineSeparator
    case 0x2029:  // paragraphSeparator
      return true;
    default:
      return false;
  }
}

std::string_view stripQuotes(std::string_view name) {
  if (name.size() < 2) {
    return name;
  }
  Rune firstChar = gostd::utf8::decodeRuneInString(name).rune;
  Rune lastChar = gostd::utf8::decodeLastRuneInString(name).rune;
  if (firstChar == lastChar && (firstChar == '\'' || firstChar == '"' || firstChar == '`')) {
    return name.substr(1, name.size() - 2);
  }
  return name;
}

std::string unquoteString(std::string_view str) {
  std::string_view inner = stripQuotes(str);
  // Go's regexp `\\.` matches a backslash and any character but a newline.
  std::string out;
  out.reserve(inner.size());
  for (size_t i = 0; i < inner.size(); ++i) {
    if (inner[i] == '\\' && i + 1 < inner.size() && inner[i + 1] != '\n') {
      gostd::utf8::DecodedRune next = gostd::utf8::decodeRuneInString(inner.substr(i + 1));
      out.append(inner.substr(i + 1, static_cast<size_t>(next.size)));
      i += static_cast<size_t>(next.size);
      continue;
    }
    out.push_back(inner[i]);
  }
  return out;
}

void encodeJSStringRune(std::string& out, Rune ch) {
  if (isSurrogate(ch)) {
    out.push_back(static_cast<char>(surrogateUTF8Lead));
    out.push_back(static_cast<char>(utf8ContMarker | ((ch >> 6) & utf8ContMask)));
    out.push_back(static_cast<char>(utf8ContMarker | (ch & utf8ContMask)));
    return;
  }
  gostd::utf8::appendRune(out, ch);
}

gostd::utf8::DecodedRune decodeJSStringRune(std::string_view s) {
  if (s.size() >= 3) {
    auto b0 = static_cast<unsigned char>(s[0]);
    auto b1 = static_cast<unsigned char>(s[1]);
    auto b2 = static_cast<unsigned char>(s[2]);
    if (b0 == surrogateUTF8Lead && b1 >= surrogateUTF8Byte1Min && b1 <= surrogateUTF8Byte1Max && b2 >= utf8ContMarker &&
        b2 <= utf8ContMax) {
      return {surrogateUTF8LeadBits | (b1 & utf8ContMask) << 6 | (b2 & utf8ContMask), 3};
    }
  }
  return gostd::utf8::decodeRuneInString(s);
}

std::string combineSurrogatePairs(std::string_view s) {
  if (s.find(static_cast<char>(surrogateUTF8Lead)) == std::string_view::npos) {
    return std::string(s);
  }
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    auto [r, size] = decodeJSStringRune(s.substr(i));
    if (isHighSurrogate(r)) {
      auto [low, lowSize] = decodeJSStringRune(s.substr(i + static_cast<size_t>(size)));
      if (isLowSurrogate(low)) {
        gostd::utf8::appendRune(out, surrogatePairToCodePoint(r, low));
        i += static_cast<size_t>(size + lowSize);
        continue;
      }
    }
    out.append(s.substr(i, static_cast<size_t>(size)));
    i += static_cast<size_t>(size);
  }
  return out;
}

}  // namespace tspp::stringutil
