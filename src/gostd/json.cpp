#include "gostd/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>

#include "gostd/utf8.hpp"

namespace tspp::gostd::json {

namespace {

void appendEscapedUTF16(std::string& out, uint16_t x) {
  constexpr std::string_view hex = "0123456789abcdef";
  out += "\\u";
  out.push_back(hex[(x >> 12) & 0xf]);
  out.push_back(hex[(x >> 8) & 0xf]);
  out.push_back(hex[(x >> 4) & 0xf]);
  out.push_back(hex[x & 0xf]);
}

void appendEscapedASCII(std::string& out, char c) {
  switch (c) {
    case '"':
    case '\\':
      out.push_back('\\');
      out.push_back(c);
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      appendEscapedUTF16(out, static_cast<uint16_t>(static_cast<unsigned char>(c)));
  }
}

}  // namespace

void appendQuote(std::string& out, std::string_view s) {
  out.push_back('"');
  size_t i = 0;
  size_t n = 0;
  while (n < s.size()) {
    auto c = static_cast<unsigned char>(s[n]);
    if (c < utf8::runeSelf) {
      ++n;
      if (c < 0x20 || c == '"' || c == '\\') {
        out.append(s.substr(i, n - 1 - i));
        appendEscapedASCII(out, static_cast<char>(c));
        i = n;
      }
      continue;
    }
    auto [r, rn] = utf8::decodeRuneInString(s.substr(n));
    n += static_cast<size_t>(rn);
    if (r == utf8::runeError && rn == 1) {
      out.append(s.substr(i, n - static_cast<size_t>(rn) - i));
      out += "\xEF\xBF\xBD";
      i = n;
    }
  }
  out.append(s.substr(i, n - i));
  out.push_back('"');
}

void appendFloat(std::string& out, double f) {
  double abs = std::fabs(f);
  bool exponent = abs != 0 && (abs < 1e-6 || abs >= 1e21);
  char buffer[64];
  std::to_chars_result result = exponent
                                    ? std::to_chars(buffer, buffer + sizeof buffer, f, std::chars_format::scientific)
                                    : std::to_chars(buffer, buffer + sizeof buffer, f, std::chars_format::fixed);
  std::string text(buffer, result.ptr);
  if (exponent) {
    // Go's strconv writes at least two exponent digits ("1e+21", "1e-07"); C++ writes at least two as well. Clean
    // up e-09 to e-9, as jsonwire does.
    size_t len = text.size();
    if (len >= 4 && text[len - 4] == 'e' && text[len - 3] == '-' && text[len - 2] == '0') {
      text[len - 2] = text[len - 1];
      text.pop_back();
    }
  }
  out += text;
}

void Encoder::newline(size_t depth) {
  out_.push_back('\n');
  for (size_t i = 0; i < depth; ++i) {
    out_ += indent_;
  }
}

void Encoder::beforeValue() {
  if (afterName_) {
    afterName_ = false;
    return;
  }
  if (!counts_.empty()) {
    if (counts_.back() > 0) {
      out_.push_back(',');
    }
    if (!indent_.empty()) {
      newline(counts_.size());
    }
  }
}

void Encoder::afterValue() {
  if (!counts_.empty()) {
    ++counts_.back();
  }
}

void Encoder::beginObject() {
  beforeValue();
  out_.push_back('{');
  counts_.push_back(0);
}

void Encoder::endObject() {
  size_t count = counts_.back();
  counts_.pop_back();
  if (count > 0 && !indent_.empty()) {
    newline(counts_.size());
  }
  out_.push_back('}');
  afterValue();
}

void Encoder::beginArray() {
  beforeValue();
  out_.push_back('[');
  counts_.push_back(0);
}

void Encoder::endArray() {
  size_t count = counts_.back();
  counts_.pop_back();
  if (count > 0 && !indent_.empty()) {
    newline(counts_.size());
  }
  out_.push_back(']');
  afterValue();
}

void Encoder::name(std::string_view key) {
  beforeValue();
  appendQuote(out_, key);
  out_.push_back(':');
  if (!indent_.empty()) {
    out_.push_back(' ');
  }
  afterName_ = true;
}

void Encoder::string(std::string_view s) {
  beforeValue();
  appendQuote(out_, s);
  afterValue();
}

void Encoder::boolean(bool b) {
  beforeValue();
  out_ += b ? "true" : "false";
  afterValue();
}

void Encoder::null() {
  beforeValue();
  out_ += "null";
  afterValue();
}

void Encoder::number(double d) {
  beforeValue();
  appendFloat(out_, d);
  afterValue();
}

void Encoder::integer(int64_t i) {
  beforeValue();
  out_ += std::to_string(i);
  afterValue();
}

}  // namespace tspp::gostd::json

namespace tspp::gostd::json {

namespace {

class Parser {
 public:
  Parser(std::string_view text, bool allowDuplicateNames) : text_(text), allowDuplicateNames_(allowDuplicateNames) {}

  bool parseDocument(Value& out) {
    skipWhitespace();
    if (!parseValue(out, 0)) {
      return false;
    }
    skipWhitespace();
    return pos_ == text_.size();
  }

 private:
  static constexpr int maxDepth = 10000;

  void skipWhitespace() {
    while (pos_ < text_.size() &&
           (text_[pos_] == ' ' || text_[pos_] == '\t' || text_[pos_] == '\n' || text_[pos_] == '\r')) {
      ++pos_;
    }
  }

  bool literal(std::string_view word) {
    if (text_.substr(pos_, word.size()) != word) {
      return false;
    }
    pos_ += word.size();
    return true;
  }

  bool parseValue(Value& out, int depth) {
    if (pos_ >= text_.size() || depth > maxDepth) {
      return false;
    }
    size_t start = pos_;
    bool ok;
    switch (text_[pos_]) {
      case 'n':
        out.kind = Value::Kind::Null;
        ok = literal("null");
        break;
      case 'f':
        out.kind = Value::Kind::False;
        ok = literal("false");
        break;
      case 't':
        out.kind = Value::Kind::True;
        ok = literal("true");
        break;
      case '"':
        out.kind = Value::Kind::String;
        ok = parseString(out.string);
        break;
      case '[':
        out.kind = Value::Kind::Array;
        ok = parseArray(out, depth);
        break;
      case '{':
        out.kind = Value::Kind::Object;
        ok = parseObject(out, depth);
        break;
      default:
        out.kind = Value::Kind::Number;
        ok = parseNumber();
    }
    out.raw = text_.substr(start, pos_ - start);
    return ok;
  }

  bool parseNumber() {
    auto digit = [&] { return pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9'; };
    if (pos_ < text_.size() && text_[pos_] == '-') {
      ++pos_;
    }
    if (!digit()) {
      return false;
    }
    if (text_[pos_] == '0') {
      ++pos_;
    } else {
      while (digit()) {
        ++pos_;
      }
    }
    if (pos_ < text_.size() && text_[pos_] == '.') {
      ++pos_;
      if (!digit()) {
        return false;
      }
      while (digit()) {
        ++pos_;
      }
    }
    if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
      ++pos_;
      if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
        ++pos_;
      }
      if (!digit()) {
        return false;
      }
      while (digit()) {
        ++pos_;
      }
    }
    return true;
  }

  bool hex4(uint32_t& value) {
    if (pos_ + 4 > text_.size()) {
      return false;
    }
    value = 0;
    for (size_t i = 0; i < 4; ++i) {
      char c = text_[pos_ + i];
      value <<= 4;
      if (c >= '0' && c <= '9') {
        value |= static_cast<uint32_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        value |= static_cast<uint32_t>(c - 'a' + 10);
      } else if (c >= 'A' && c <= 'F') {
        value |= static_cast<uint32_t>(c - 'A' + 10);
      } else {
        return false;
      }
    }
    pos_ += 4;
    return true;
  }

  bool parseString(std::string& out) {
    ++pos_;  // opening quote
    out.clear();
    while (pos_ < text_.size()) {
      auto c = static_cast<unsigned char>(text_[pos_]);
      if (c == '"') {
        ++pos_;
        return true;
      }
      if (c < 0x20) {
        return false;
      }
      if (c == '\\') {
        if (pos_ + 1 >= text_.size()) {
          return false;
        }
        char e = text_[pos_ + 1];
        pos_ += 2;
        switch (e) {
          case '"':
          case '\\':
          case '/':
            out.push_back(e);
            break;
          case 'b':
            out.push_back('\b');
            break;
          case 'f':
            out.push_back('\f');
            break;
          case 'n':
            out.push_back('\n');
            break;
          case 'r':
            out.push_back('\r');
            break;
          case 't':
            out.push_back('\t');
            break;
          case 'u': {
            uint32_t v1 = 0;
            if (!hex4(v1)) {
              return false;
            }
            if (v1 >= 0xD800 && v1 < 0xE000) {
              // A surrogate must be the first half of a pair (invalid UTF-16 is an error without AllowInvalidUTF8).
              uint32_t v2 = 0;
              if (v1 >= 0xDC00 || pos_ + 2 > text_.size() || text_[pos_] != '\\' || text_[pos_ + 1] != 'u') {
                return false;
              }
              pos_ += 2;
              if (!hex4(v2) || v2 < 0xDC00 || v2 >= 0xE000) {
                return false;
              }
              utf8::appendRune(out, static_cast<Rune>(0x10000 + ((v1 - 0xD800) << 10) + (v2 - 0xDC00)));
            } else {
              utf8::appendRune(out, static_cast<Rune>(v1));
            }
            break;
          }
          default:
            return false;
        }
        continue;
      }
      if (c < utf8::runeSelf) {
        out.push_back(static_cast<char>(c));
        ++pos_;
        continue;
      }
      auto [r, size] = utf8::decodeRuneInString(text_.substr(pos_));
      if (r == utf8::runeError && size == 1) {
        return false;
      }
      out.append(text_.substr(pos_, static_cast<size_t>(size)));
      pos_ += static_cast<size_t>(size);
    }
    return false;
  }

  bool parseArray(Value& out, int depth) {
    ++pos_;
    skipWhitespace();
    if (pos_ < text_.size() && text_[pos_] == ']') {
      ++pos_;
      return true;
    }
    for (;;) {
      skipWhitespace();
      Value element;
      if (!parseValue(element, depth + 1)) {
        return false;
      }
      out.elements.push_back(std::move(element));
      skipWhitespace();
      if (pos_ >= text_.size()) {
        return false;
      }
      if (text_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (text_[pos_] == ']') {
        ++pos_;
        return true;
      }
      return false;
    }
  }

  bool parseObject(Value& out, int depth) {
    ++pos_;
    skipWhitespace();
    if (pos_ < text_.size() && text_[pos_] == '}') {
      ++pos_;
      return true;
    }
    for (;;) {
      skipWhitespace();
      if (pos_ >= text_.size() || text_[pos_] != '"') {
        return false;
      }
      std::string name;
      if (!parseString(name)) {
        return false;
      }
      if (!allowDuplicateNames_) {
        for (const Member& member : out.members) {
          if (member.name == name) {
            return false;
          }
        }
      }
      skipWhitespace();
      if (pos_ >= text_.size() || text_[pos_] != ':') {
        return false;
      }
      ++pos_;
      skipWhitespace();
      Value value;
      if (!parseValue(value, depth + 1)) {
        return false;
      }
      out.members.push_back(Member{std::move(name), std::move(value)});
      skipWhitespace();
      if (pos_ >= text_.size()) {
        return false;
      }
      if (text_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (text_[pos_] == '}') {
        ++pos_;
        return true;
      }
      return false;
    }
  }

  std::string_view text_;
  bool allowDuplicateNames_;
  size_t pos_ = 0;
};

}  // namespace

bool parse(std::string_view text, bool allowDuplicateNames, Value& out) {
  Parser parser(text, allowDuplicateNames);
  out = Value();
  return parser.parseDocument(out);
}

bool hasDuplicateNames(const Value& value) {
  switch (value.kind) {
    case Value::Kind::Array:
      for (const Value& element : value.elements) {
        if (hasDuplicateNames(element)) {
          return true;
        }
      }
      return false;
    case Value::Kind::Object:
      for (size_t i = 0; i < value.members.size(); ++i) {
        for (size_t j = 0; j < i; ++j) {
          if (value.members[i].name == value.members[j].name) {
            return true;
          }
        }
        if (hasDuplicateNames(value.members[i].value)) {
          return true;
        }
      }
      return false;
    default:
      return false;
  }
}

}  // namespace tspp::gostd::json
