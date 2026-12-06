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
  std::to_chars_result result = exponent ? std::to_chars(buffer, buffer + sizeof buffer, f, std::chars_format::scientific)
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
