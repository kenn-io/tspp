#include "stringutil/js_case.hpp"

#include <gtest/gtest.h>

#include <string>

#include "stringutil/util.hpp"

namespace tspp::stringutil {
namespace {

std::string lone(Rune surrogate) {
  std::string out;
  encodeJSStringRune(out, surrogate);
  return out;
}

// The cases of Go's TestJSCasing.
TEST(JSCasing, MatchesStringPrototypeCasing) {
  struct Case {
    const char* name;
    std::string got;
    std::string want;
  };
  const Case cases[] = {
      {"ascii lowercase", toLowerJS("HELLO"), "hello"},
      {"ascii uppercase", toUpperJS("hello"), "HELLO"},
      {"lowercase dotted i", toLowerJS("İSPANYOL"), "i̇spanyol"},
      {"lowercase lone sigma", toLowerJS("Σ"), "σ"},
      {"lowercase final sigma", toLowerJS("ΟΣ"), "ος"},
      {"lowercase non-sigma greek", toLowerJS("Ω"), "ω"},
      {"uppercase sharp s", toUpperJS("ßfoo"), "SSFOO"},
      {"uppercase non-ascii simple mapping", toUpperJS("ω"), "Ω"},
      {"uppercase ligature", toUpperJS("ﬁoo"), "FIOO"},
      {"capitalize-style uppercase", toUpperJS("ß") + "foo", "SSfoo"},
      {"uncapitalize-style lowercase", toLowerJS("İ") + "foo", "i̇foo"},
      {"lowercase final sigma after lowercase letter without uppercase mapping", toLowerJS("ʕΣ"), "ʕς"},
      {"lowercase sigma after modifier letter", toLowerJS("ʰΣ"), "ʰσ"},
      {"lowercase sigma after case ignorable ypogegrammeni", toLowerJS("ͅΣ"), "ͅσ"},
      {"lowercase final sigma after feminine ordinal indicator", toLowerJS("ªΣ"), "ªς"},
      {"lowercase final sigma after masculine ordinal indicator", toLowerJS("ºΣ"), "ºς"},
      {"lowercase final sigma after roman numeral", toLowerJS("ⅠΣ"), "ⅰς"},
      {"lowercase sigma after uppercase property added after unicode 15", toLowerJS("\u1C89Σ"), "\u1C89σ"},
      {"lowercase sigma after uppercase property skewed from local v8 unicode data", toLowerJS("\uA7CBΣ"), "\uA7CBσ"},
      {"lowercase sigma before immediate latin letter", toLowerJS("ΣA"), "σa"},
      {"lowercase sigma before immediate roman numeral letter", toLowerJS("ΣⅠ"), "σⅰ"},
      {"lowercase sigma before case ignorable then latin letter", toLowerJS("ΣͅA"), "σͅa"},
      {"uppercase lone surrogate", toUpperJS(lone(0xD800)), lone(0xD800)},
      {"lowercase lone surrogate", toLowerJS("A" + lone(0xD800) + "B"), "a" + lone(0xD800) + "b"},
      {"uppercase lone low surrogate with text", toUpperJS(lone(0xDC00) + "x"), lone(0xDC00) + "X"},
      {"lowercase lone surrogate before sigma", toLowerJS(lone(0xD800) + "Σ"), lone(0xD800) + "σ"},
  };
  for (const Case& c : cases) {
    EXPECT_EQ(c.got, c.want) << c.name;
  }
}

// Invalid UTF-8 is not a code point and has no mapping; it is written as Go's WriteRune writes U+FFFD.
// A sigma after a cased letter is final only if no cased letter follows, skipping case-ignorable ones.
TEST(JSCasing, SigmaInsideAWordIsNotFinal) {
  EXPECT_EQ(toLowerJS("AΣA"), "aσa");
  EXPECT_EQ(toLowerJS("AΣⅠ"), "aσⅰ");
  EXPECT_EQ(toLowerJS("AΣ\u0345A"), "aσ\u0345a");
  EXPECT_EQ(toLowerJS("AΣ\u0345"), "aς\u0345");
}

TEST(JSCasing, InvalidBytesBecomeReplacementCharacter) {
  EXPECT_EQ(toUpperJS("a\xFF"), "A�");
  EXPECT_EQ(toLowerJS("AΣ\xFF"), "aς�");
}

}  // namespace
}  // namespace tspp::stringutil
