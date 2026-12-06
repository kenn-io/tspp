#include "ast/kind.gen.hpp"

#include <gtest/gtest.h>

#include "ast/tokenflags.hpp"
#include "core/flags.hpp"

namespace tspp::ast {
namespace {

TEST(Kind, NamesMatchGoStringer) {
  EXPECT_EQ(kindName(Kind::Identifier), "KindIdentifier");
  EXPECT_EQ(kindName(Kind::Unknown), "KindUnknown");
  EXPECT_EQ(kindName(Kind::NotEmittedTypeElement), "KindNotEmittedTypeElement");
  EXPECT_EQ(kindName(static_cast<Kind>(-1)), "Kind(-1)");
}

TEST(Kind, ValuesFollowSchemaOrder) {
  EXPECT_EQ(static_cast<int>(Kind::Unknown), 0);
  EXPECT_EQ(static_cast<int>(Kind::EndOfFile), 1);
  EXPECT_EQ(static_cast<int>(Kind::Count), 351);
}

TEST(Kind, MarkersBracketTheirRanges) {
  EXPECT_LE(FirstKeyword, Kind::TypeKeyword);
  EXPECT_LE(Kind::TypeKeyword, LastKeyword);
  EXPECT_EQ(LastKeyword, Kind::SourceKeyword);
  EXPECT_EQ(LastToken, LastKeyword);
  EXPECT_EQ(FirstPunctuation, Kind::OpenBraceToken);
  EXPECT_GT(Kind::Identifier, LastPunctuation);
}

TEST(TokenFlags, CombineLikeGoFlags) {
  TokenFlags flags = TokenFlags::PrecedingLineBreak | TokenFlags::Unterminated;
  EXPECT_TRUE(core::hasFlag(flags, TokenFlags::Unterminated));
  EXPECT_FALSE(core::hasFlag(flags, TokenFlags::Scientific));
}

}  // namespace
}  // namespace tspp::ast
