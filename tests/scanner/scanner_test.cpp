#include "scanner/scanner.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "diagnostics/messages.gen.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/util.hpp"

namespace tspp::scanner {
namespace {

using ast::Kind;

struct ScannedToken {
  Kind kind;
  std::string value;
  friend bool operator==(const ScannedToken&, const ScannedToken&) = default;
};

struct ReportedError {
  int32_t code;
  int32_t start;
  int32_t length;
  friend bool operator==(const ReportedError&, const ReportedError&) = default;
};

struct Scanned {
  std::vector<ScannedToken> tokens;
  std::vector<ReportedError> errors;
};

Scanned scanAll(std::string_view text) {
  Scanned out;
  Scanner s;
  s.setText(text);
  s.setOnError([&out](const diagnostics::Message& m, int32_t start, int32_t length, std::span<const std::string>) {
    out.errors.push_back({m.code, start, length});
  });
  for (;;) {
    Kind kind = s.scan();
    out.tokens.push_back({kind, std::string(s.tokenValue())});
    if (kind == Kind::EndOfFile) {
      break;
    }
  }
  return out;
}

std::string encodeJS(Rune r) {
  std::string s;
  stringutil::encodeJSStringRune(s, r);
  return s;
}

// A token value is a slice of the text when it is the token's own text, and owned when the scanner cooks it. Either
// kind survives mark and rewind across later tokens of the other kind.
TEST(Scanner, TokenValuesSurviveMarkAndRewind) {
  Scanner s;
  s.setText("foo f\\u006fo 0x1F bar");
  EXPECT_EQ(s.scan(), Kind::Identifier);
  EXPECT_EQ(s.tokenValue(), "foo");
  EXPECT_EQ(s.tokenValue().data(), s.text().data());  // a slice, not a copy
  ScannerState plain = s.mark();
  EXPECT_EQ(s.scan(), Kind::Identifier);
  EXPECT_EQ(s.tokenValue(), "foo");  // cooked from the escape
  ScannerState escaped = s.mark();
  EXPECT_EQ(s.scan(), Kind::NumericLiteral);
  EXPECT_EQ(s.tokenValue(), "31");
  EXPECT_EQ(s.scan(), Kind::Identifier);
  EXPECT_EQ(s.tokenValue(), "bar");
  s.rewind(std::move(escaped));
  EXPECT_EQ(s.tokenValue(), "foo");
  s.rewind(std::move(plain));
  EXPECT_EQ(s.tokenValue(), "foo");
  EXPECT_EQ(s.scan(), Kind::Identifier);
  EXPECT_EQ(s.tokenValue(), "foo");
}

// Comments are scanned eight bytes at a time; the stop byte, a non-ASCII byte or the end of the text can fall at any
// position within a word.
TEST(Scanner, CommentsEndWhereverTheStopByteFalls) {
  for (int n = 0; n < 24; n++) {
    std::string run(static_cast<size_t>(n), 'a');
    for (std::string_view tail : {"\nx", "\r\nx", "", "\xc3\xa9\nx"}) {
      Scanner s;
      s.setSkipTrivia(false);
      std::string text = "//" + run + std::string(tail);
      s.setText(text);
      ASSERT_EQ(s.scan(), Kind::SingleLineCommentTrivia) << n;
      int32_t expected = 2 + n + (tail.starts_with("\xc3") ? 2 : 0);
      EXPECT_EQ(s.tokenEnd(), expected) << n << " " << tail;
    }
    for (std::string_view tail : {"*/x", "\n*/x", "\xc3\xa9*/x", "* */x"}) {
      Scanner s;
      s.setSkipTrivia(false);
      std::string text = "/*" + run + std::string(tail);
      s.setText(text);
      ASSERT_EQ(s.scan(), Kind::MultiLineCommentTrivia) << n;
      EXPECT_EQ(s.tokenEnd(), static_cast<int32_t>(text.size()) - 1) << n << " " << tail;
    }
    Scanner s;
    s.setSkipTrivia(false);
    std::string unterminated = "/*" + run;
    s.setText(unterminated);
    EXPECT_EQ(s.scan(), Kind::MultiLineCommentTrivia) << n;
    EXPECT_EQ(s.tokenEnd(), static_cast<int32_t>(unterminated.size())) << n;
  }
}

// A non-ASCII stop changes where a comment ends only for U+2028 and U+2029; after any other non-ASCII character the
// eight-byte scan resumes at an odd offset.
TEST(Scanner, CommentsHandleNonASCIIAndLineBreaks) {
  for (int n = 0; n < 20; n++) {
    std::string run(static_cast<size_t>(n), 'a');
    Scanner s;
    s.setSkipTrivia(false);
    std::string lineSeparator = "//" + run + "\xe2\x80\xa8x";
    s.setText(lineSeparator);
    ASSERT_EQ(s.scan(), Kind::SingleLineCommentTrivia) << n;
    EXPECT_EQ(s.tokenEnd(), 2 + n) << n;

    std::string resumed = "//\xc3\xa9" + run + "\nx";
    s.setText(resumed);
    ASSERT_EQ(s.scan(), Kind::SingleLineCommentTrivia) << n;
    EXPECT_EQ(s.tokenEnd(), 4 + n) << n;

    std::string multiline = "/*" + run + "\n*/x";
    s.setText(multiline);
    ASSERT_EQ(s.scan(), Kind::MultiLineCommentTrivia) << n;
    EXPECT_TRUE(core::hasFlag(s.tokenFlags(), ast::TokenFlags::PrecedingLineBreak)) << n;
    std::string oneLine = "/*" + run + "*/x";
    s.setText(oneLine);
    ASSERT_EQ(s.scan(), Kind::MultiLineCommentTrivia) << n;
    EXPECT_FALSE(core::hasFlag(s.tokenFlags(), ast::TokenFlags::PrecedingLineBreak)) << n;
  }
}

TEST(Scanner, IdentifiersEndAtTheFirstNonIdentifierByte) {
  for (int n = 1; n < 20; n++) {
    std::string name(static_cast<size_t>(n), 'x');
    for (std::string_view tail : {"", " ", "\xc3\xa9", "-"}) {
      Scanner s;
      std::string text = name + std::string(tail);
      s.setText(text);
      ASSERT_EQ(s.scan(), Kind::Identifier) << n;
      std::string expected = name + (tail.starts_with("\xc3") ? std::string(tail) : "");
      EXPECT_EQ(s.tokenValue(), expected) << n << " " << tail;
    }
  }
}

TEST(Scanner, ScansAndNormalizesAHexLiteral) {
  Scanned scanned = scanAll("let x = 0x1F;");
  std::vector<Kind> kinds;
  for (const auto& t : scanned.tokens) {
    kinds.push_back(t.kind);
  }
  EXPECT_EQ(kinds, (std::vector<Kind>{Kind::LetKeyword, Kind::Identifier, Kind::EqualsToken, Kind::NumericLiteral,
                                      Kind::SemicolonToken, Kind::EndOfFile}));
  EXPECT_EQ(scanned.tokens[1].value, "x");
  EXPECT_EQ(scanned.tokens[3].value, "31");
  EXPECT_TRUE(scanned.errors.empty());
}

TEST(Scanner, ScanStringPreservesLoneSurrogates) {
  Scanner s;
  s.setText(R"("🦀\ud7ff\ud800\ud801\uD83E\uDD80")");
  EXPECT_EQ(s.scan(), Kind::StringLiteral);
  EXPECT_EQ(s.tokenValue(), "🦀" + encodeJS(0xD7FF) + encodeJS(0xD800) + encodeJS(0xD801) + "🦀");
}

TEST(Scanner, ReportsUnterminatedString) {
  Scanned scanned = scanAll("'abc\nx");
  ASSERT_FALSE(scanned.errors.empty());
  EXPECT_EQ(scanned.errors[0], (ReportedError{diagnostics::Unterminated_string_literal.code, 4, 0}));
  EXPECT_EQ(scanned.tokens[0], (ScannedToken{Kind::StringLiteral, "abc"}));
}

TEST(Scanner, NumericSeparatorsAndBigInts) {
  Scanned scanned = scanAll("1_000 0b1010n 0o17n 1e3 .5");
  EXPECT_EQ(scanned.tokens[0], (ScannedToken{Kind::NumericLiteral, "1000"}));
  EXPECT_EQ(scanned.tokens[1], (ScannedToken{Kind::BigIntLiteral, "10n"}));
  EXPECT_EQ(scanned.tokens[2], (ScannedToken{Kind::BigIntLiteral, "15n"}));
  EXPECT_EQ(scanned.tokens[3], (ScannedToken{Kind::NumericLiteral, "1000"}));
  EXPECT_EQ(scanned.tokens[4], (ScannedToken{Kind::NumericLiteral, "0.5"}));
}

TEST(Scanner, InvalidUtf8IsBinaryFileMarker) {
  Scanned scanned = scanAll("a \xff b");
  EXPECT_EQ(scanned.tokens[1].kind, Kind::NonTextFileMarkerTrivia);
  EXPECT_EQ(scanned.errors[0], (ReportedError{diagnostics::File_appears_to_be_binary.code, 0, 0}));
}

TEST(Scanner, RecordsCommentDirectives) {
  Scanner s;
  s.setText("// @ts-expect-error\nx; /* @ts-ignore */ y;");
  while (s.scan() != Kind::EndOfFile) {
  }
  ASSERT_EQ(s.commentDirectives().size(), 2u);
  EXPECT_EQ(s.commentDirectives()[0].kind, ast::CommentDirectiveKind::ExpectError);
  EXPECT_EQ(s.commentDirectives()[1].kind, ast::CommentDirectiveKind::Ignore);
}

TEST(Scanner, RewindDropsDirectivesScannedAfterMark) {
  Scanner s;
  s.setText("a // @ts-ignore\nb");
  s.scan();
  ScannerState saved = s.mark();
  s.scan();
  EXPECT_EQ(s.commentDirectives().size(), 1u);
  s.rewind(std::move(saved));
  EXPECT_EQ(s.commentDirectives().size(), 0u);
}

TEST(Scanner, ReScanSlashTokenValidatesRegularExpressions) {
  Scanned scanned;
  Scanner s;
  s.setText("/(?<alpha>x)\\k<alpah>/gg");
  s.setOnError([&scanned](const diagnostics::Message& m, int32_t start, int32_t length, std::span<const std::string>) {
    scanned.errors.push_back({m.code, start, length});
  });
  EXPECT_EQ(s.scan(), Kind::SlashToken);
  EXPECT_EQ(s.reScanSlashToken(true), Kind::RegularExpressionLiteral);
  EXPECT_EQ(s.tokenValue(), "/(?<alpha>x)\\k<alpah>/gg");
  std::vector<int32_t> codes;
  for (const auto& e : scanned.errors) {
    codes.push_back(e.code);
  }
  EXPECT_EQ(codes,
            (std::vector<int32_t>{diagnostics::Duplicate_regular_expression_flag.code,
                                  diagnostics::There_is_no_capturing_group_named_0_in_this_regular_expression.code,
                                  diagnostics::Did_you_mean_0.code}));
}

TEST(Scanner, TemplateNormalizesCarriageReturns) {
  Scanned scanned = scanAll("`a\r\nb${");
  EXPECT_EQ(scanned.tokens[0], (ScannedToken{Kind::TemplateHead, "a\nb"}));
}

TEST(Utilities, NormalizeJSDocTypeSourceText) {
  EXPECT_EQ(normalizeJSDocTypeSourceText(" \t* \tFoo"), "Foo");
  EXPECT_EQ(normalizeJSDocTypeSourceText("Foo\r\n * Bar\r\t* Baz\xE2\x80\xA8 * Qux\xE2\x80\xA9* Quux"),
            "Foo\nBar\nBaz\nQux\nQuux");
  EXPECT_EQ(normalizeJSDocTypeSourceText("Foo\r\n *\r\n"), "Foo\n\n");
  EXPECT_EQ(normalizeJSDocTypeSourceText("Foo\n  Bar"), "Foo\nBar");
  EXPECT_EQ(normalizeJSDocTypeSourceText("**Foo"), "*Foo");
}

TEST(Utilities, SkipTriviaSkipsCommentsAndConflictMarkers) {
  EXPECT_EQ(skipTrivia("  /* c */ // d\n x", 0), 16);
  EXPECT_EQ(skipTrivia("<<<<<<< HEAD\nx", 0), 13);
  EXPECT_EQ(skipTrivia("abc", -1), -1);
}

}  // namespace
}  // namespace tspp::scanner
