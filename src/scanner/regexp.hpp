#pragma once

// Port of tsc/internal/scanner/regexp.go: checks the syntax of regular expression literals.

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "diagnostics/diagnostics.hpp"
#include "gostd/rune.hpp"

namespace tspp::scanner {

class Scanner;

// Go regularExpressionFlags.
inline constexpr int32_t regularExpressionFlagsNone = 0;
inline constexpr int32_t regularExpressionFlagsHasIndices = 1 << 0;   // d
inline constexpr int32_t regularExpressionFlagsGlobal = 1 << 1;       // g
inline constexpr int32_t regularExpressionFlagsIgnoreCase = 1 << 2;   // i
inline constexpr int32_t regularExpressionFlagsMultiline = 1 << 3;    // m
inline constexpr int32_t regularExpressionFlagsDotAll = 1 << 4;       // s
inline constexpr int32_t regularExpressionFlagsUnicode = 1 << 5;      // u
inline constexpr int32_t regularExpressionFlagsUnicodeSets = 1 << 6;  // v
inline constexpr int32_t regularExpressionFlagsSticky = 1 << 7;       // y
inline constexpr int32_t regularExpressionFlagsAnyUnicodeMode =
    regularExpressionFlagsUnicode | regularExpressionFlagsUnicodeSets;
inline constexpr int32_t regularExpressionFlagsModifiers =
    regularExpressionFlagsIgnoreCase | regularExpressionFlagsMultiline | regularExpressionFlagsDotAll;

// Go charCodeToRegExpFlag[ch], or 0 if ch is not a flag.
int32_t charCodeToRegExpFlag(Rune ch);

class RegExpParser {
 public:
  RegExpParser(Scanner& scanner, int32_t end, int32_t regExpFlags, bool namedCaptureGroups);
  void run();

 private:
  enum class ClassSetExpressionType {
    Unknown,
    ClassUnion,
    ClassIntersection,
    ClassSubtraction,
  };

  struct GroupNameReference {
    int32_t pos;
    int32_t end;
    std::string name;
  };

  struct DecimalEscapeValue {
    int32_t pos;
    int32_t end;
    int64_t value;
  };

  int32_t pos() const;
  void setPos(int32_t v);
  void incPos(int32_t n);
  Rune ch() const;
  Rune charAt(int32_t pos) const;
  void error(const diagnostics::Message& msg, int32_t pos, int32_t length);
  void error(const diagnostics::Message& msg, int32_t pos, int32_t length, std::string arg);
  std::string_view text() const;

  void scanDisjunction(bool isInGroup);
  void scanAlternative(bool isInGroup);
  int32_t scanPatternModifiers(int32_t currFlags);
  void scanAtomEscape();
  bool scanDecimalEscape();
  std::string scanCharacterEscape(bool atomEscape);
  void scanGroupName(bool isReference);
  bool namedCapturingGroupsContains(std::string_view name) const;
  bool isClassContentExit(Rune ch) const;
  void scanClassRanges();
  void scanClassSetExpression();
  void scanClassSetSubExpression(ClassSetExpressionType expressionType);
  std::string scanClassSetOperand();
  void scanClassStringDisjunctionContents();
  std::string scanClassSetCharacter();
  std::string scanClassAtom();
  bool scanCharacterClassEscape();
  std::string scanWordCharacters();
  std::string scanSourceCharacter();
  void scanExpectedChar(Rune ch);
  void scanDigits();

  Scanner& scanner_;
  int32_t end_;
  bool anyUnicodeMode_;
  bool unicodeSetsMode_;
  bool annexB_ = true;
  bool anyUnicodeModeOrNonAnnexB_ = false;
  bool namedCaptureGroups_;
  // See scanClassSetExpression.
  bool mayContainStrings_ = false;
  // The number of all (named and unnamed) capturing groups defined in the regex.
  int32_t numberOfCapturingGroups_ = 0;
  // All named capturing groups defined in the regex.
  std::set<std::string, std::less<>> groupSpecifiers_;
  // All references to named capturing groups in the regex.
  std::vector<GroupNameReference> groupNameReferences_;
  // All numeric backreferences within the regex.
  std::vector<DecimalEscapeValue> decimalEscapes_;
  // A stack of scopes for named capturing groups. See scanGroupName.
  std::vector<std::set<std::string, std::less<>>> namedCapturingGroups_;
  // The low surrogate to emit on the next scanSourceCharacter call when a non-BMP rune is split into UTF-16
  // surrogate code units in non-unicode mode.
  Rune pendingLowSurrogate_ = 0;
};

}  // namespace tspp::scanner
