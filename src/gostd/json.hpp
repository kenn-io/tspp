#pragma once

// The parts of Go's encoding/json/v2 (jsontext) output that ported code produces: string quoting, float formatting
// and the compact and indented layouts, with tsgo's AllowInvalidUTF8 (invalid bytes become U+FFFD).

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tspp::gostd::json {

// jsonwire.AppendQuote with tsgo's flags: escapes '"', '\\' and control characters; '<', '>', '&', U+2028 and
// U+2029 are written as they are.
void appendQuote(std::string& out, std::string_view s);

// jsonwire.AppendFloat(dst, f, 64): ES6 number formatting.
void appendFloat(std::string& out, double f);

// A jsontext.Encoder over a string. With an empty indent the output is compact; otherwise each value of a non-empty
// object or array goes on its own line. No newline follows the top-level value: json.Marshal and json.MarshalWrite
// set OmitTopLevelNewline.
class Encoder {
 public:
  Encoder(std::string& out, std::string_view indent) : out_(out), indent_(indent) {}

  void beginObject();
  void endObject();
  void beginArray();
  void endArray();
  void name(std::string_view key);
  void string(std::string_view s);
  void boolean(bool b);
  void null();
  void number(double d);
  void integer(int64_t i);

 private:
  void beforeValue();
  void afterValue();
  void newline(size_t depth);

  std::string& out_;
  std::string indent_;
  std::vector<size_t> counts_;  // elements written in each open container
  bool afterName_ = false;
};

struct Member;

// A parsed JSON value, as Go's jsontext decoder reads it. Objects keep their members in order, duplicates included.
struct Value {
  enum class Kind : uint8_t { Null, False, True, Number, String, Array, Object };
  Kind kind = Kind::Null;
  std::string_view raw;  // the value's text in the input
  std::string string;    // the unescaped text of a String
  std::vector<Value> elements;
  std::vector<Member> members;
};

struct Member {
  std::string name;
  Value value;
};

// Go json.Unmarshal's reading of text: exactly one value with optional surrounding whitespace, strict RFC 8259
// syntax, valid UTF-8 (including in escapes) and, unless allowDuplicateNames, unique names within each object.
// Returns false on any error. out's string_views point into text.
bool parse(std::string_view text, bool allowDuplicateNames, Value& out);

// Whether any object within value repeats a name (Go's default rejection of duplicate names).
bool hasDuplicateNames(const Value& value);

}  // namespace tspp::gostd::json
