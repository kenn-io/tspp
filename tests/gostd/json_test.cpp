// Expected encodings come from tsgo's internal/json (encoding/json/v2) at the pin.

#include "gostd/json.hpp"

#include <gtest/gtest.h>

namespace tspp::gostd::json {
namespace {

TEST(JsonTest, IndentedLayoutAndEscaping) {
  std::string out;
  Encoder encoder(out, "    ");
  encoder.beginObject();
  encoder.name("s");
  encoder.string("a<b>&\"\\\x01 \xff");
  encoder.name("n");
  encoder.beginArray();
  encoder.number(1e21);
  encoder.number(1e-7);
  encoder.number(0.1);
  encoder.number(100);
  encoder.number(0);
  encoder.endArray();
  encoder.name("e");
  encoder.beginArray();
  encoder.endArray();
  encoder.name("o");
  encoder.beginObject();
  encoder.endObject();
  encoder.endObject();
  EXPECT_EQ(
      out,
      "{\n    \"s\": \"a<b>&\\\"\\\\\\u0001 \xEF\xBF\xBD\",\n    \"n\": [\n        1e+21,\n        1e-7,\n        0.1,"
      "\n        100,\n        0\n    ],\n    \"e\": [],\n    \"o\": {}\n}");
}

TEST(JsonTest, Compact) {
  std::string out;
  Encoder encoder(out, "");
  encoder.beginArray();
  encoder.string("**/*");
  encoder.null();
  encoder.endArray();
  EXPECT_EQ(out, "[\"**/*\",null]");
}

TEST(JsonTest, ParseIsStrict) {
  Value v;
  EXPECT_TRUE(parse(" {\"a\": [1, -2.5e3, true, null, \"\\u00e9\\ud83d\\ude00\"]} ", false, v));
  EXPECT_EQ(v.members[0].value.elements[4].string, "\xC3\xA9\xF0\x9F\x98\x80");
  EXPECT_FALSE(parse("[1,]", false, v));
  EXPECT_FALSE(parse("{\"a\": 1} x", false, v));
  EXPECT_FALSE(parse("\"\\ud800\"", false, v));  // a lone surrogate escape
  EXPECT_FALSE(parse("\"\xff\"", false, v));     // invalid UTF-8
  EXPECT_FALSE(parse("\"a\tb\"", false, v));     // a raw control character
  EXPECT_FALSE(parse("01", false, v));
  EXPECT_FALSE(parse("{\"a\": 1, \"a\": 2}", false, v));
  EXPECT_TRUE(parse("{\"a\": 1, \"a\": 2}", true, v));
  EXPECT_TRUE(hasDuplicateNames(v));
}

}  // namespace
}  // namespace tspp::gostd::json
