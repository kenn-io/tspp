#include "diagnostics/diagnostics.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "diagnostics/messages.gen.hpp"

namespace tspp::diagnostics {
namespace {

TEST(Messages, CarryGoCodesKeysAndText) {
  EXPECT_EQ(X_0_expected.code, 1005);
  EXPECT_EQ(X_0_expected.category, Category::Error);
  EXPECT_EQ(X_0_expected.key, "_0_expected_1005");
  EXPECT_EQ(X_0_expected.text, "'{0}' expected.");
  EXPECT_EQ(Unterminated_string_literal.code, 1002);
}

TEST(Messages, FlagsComeFromTheJsonSource) {
  EXPECT_TRUE(X_0_is_declared_but_its_value_is_never_read.reportsUnnecessary);
  EXPECT_FALSE(X_0_expected.reportsUnnecessary);
}

TEST(Format, ReplacesPlaceholders) {
  EXPECT_EQ(diagnostics::format("'{0}' expected.", std::vector<std::string>{";"}), "';' expected.");
  EXPECT_EQ(diagnostics::format("{1} then {0} then {1}", std::vector<std::string>{"a", "b"}), "b then a then b");
  EXPECT_EQ(diagnostics::format("no args {0}", std::vector<std::string>{}), "no args {0}");
}

TEST(Format, ReplacesInvalidUtf8InArguments) {
  // A lone surrogate is stored as three bytes that are not valid UTF-8; Go replaces the run with one U+FFFD.
  EXPECT_EQ(diagnostics::format("[{0}]", std::vector<std::string>{"a\xED\xA0\x80z"}), "[a\xEF\xBF\xBDz]");
}

TEST(Category, NamesAreLowercase) {
  EXPECT_EQ(categoryName(Category::Error), "error");
  EXPECT_EQ(categoryName(Category::Message), "message");
}

}  // namespace
}  // namespace tspp::diagnostics
