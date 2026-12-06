#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "core/core.hpp"

namespace tspp::core {
namespace {

TEST(GetSpellingSuggestion, PicksClosestCandidate) {
  std::vector<std::string> candidates = {"General_Category", "Script", "Script_Extensions"};
  EXPECT_EQ(getSpellingSuggestionForStrings("Scrpt", candidates), "Script");
  EXPECT_EQ(getSpellingSuggestionForStrings("general_category", candidates), "General_Category");
  EXPECT_EQ(getSpellingSuggestionForStrings("Totally_Different", candidates), "");
}

TEST(GetSpellingSuggestion, SkipsExactMatchesAndShortNamesDifferingBeyondCase) {
  EXPECT_EQ(getSpellingSuggestionForStrings("ab", std::vector<std::string>{"ab", "ac"}), "");
  EXPECT_EQ(getSpellingSuggestionForStrings("AB", std::vector<std::string>{"ab"}), "ab");
}

TEST(GetSpellingSuggestion, BreaksTiesBySmallestString) {
  // "kittel" and "kitted" are both one substitution from "kitten".
  EXPECT_EQ(getSpellingSuggestionForStrings("kitten", std::vector<std::string>{"kittel", "kitted"}), "kitted");
}

}  // namespace
}  // namespace tspp::core
