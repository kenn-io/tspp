#include "scanner/regexp.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <string>
#include <vector>

#include "core/assert.hpp"
#include "core/core.hpp"
#include "diagnostics/messages.gen.hpp"
#include "gostd/unicode.hpp"
#include "gostd/utf8.hpp"
#include "scanner/scanner.hpp"
#include "scanner/unicodeproperties.hpp"
#include "stringutil/util.hpp"

namespace tspp::scanner {

namespace diag = diagnostics;
namespace utf8 = gostd::utf8;

namespace {

core::ScriptTarget availableFromForFlag(int32_t flag) {
  switch (flag) {
    case regularExpressionFlagsHasIndices:
      return core::ScriptTarget::ES2022;
    case regularExpressionFlagsDotAll:
      return core::ScriptTarget::ES2018;
    case regularExpressionFlagsUnicodeSets:
      return core::ScriptTarget::ES2024;
    default:
      return core::ScriptTarget::None;
  }
}

// strings.ToLower(target.String()) for the targets that appear in regular expression diagnostics.
std::string lowerTargetName(core::ScriptTarget target) {
  switch (target) {
    case core::ScriptTarget::ES2018:
      return "es2018";
    case core::ScriptTarget::ES2022:
      return "es2022";
    case core::ScriptTarget::ES2024:
      return "es2024";
    case core::ScriptTarget::ES2025:
      return "es2025";
    default:
      core::fatal("unexpected script target in a regular expression diagnostic");
  }
}

int compareDecimalStrings(std::string_view a, std::string_view b) {
  auto trim = [](std::string_view s) {
    size_t i = s.find_first_not_of('0');
    return i == std::string_view::npos ? std::string_view("0") : s.substr(i);
  };
  a = trim(a);
  b = trim(b);
  if (a.size() != b.size()) {
    return a.size() < b.size() ? -1 : 1;
  }
  int c = a.compare(b);
  return (c > 0) - (c < 0);
}

// Section 6.1.4
bool isWordCharacter(Rune c) { return stringutil::isASCIILetter(c) || stringutil::isDigit(c) || c == '_'; }

std::string runeString(Rune r) {
  std::string s;
  utf8::appendRune(s, r);
  return s;
}

std::string jsStringRune(Rune r) {
  std::string s;
  stringutil::encodeJSStringRune(s, r);
  return s;
}

}  // namespace

int32_t charCodeToRegExpFlag(Rune ch) {
  switch (ch) {
    case 'd':
      return regularExpressionFlagsHasIndices;
    case 'g':
      return regularExpressionFlagsGlobal;
    case 'i':
      return regularExpressionFlagsIgnoreCase;
    case 'm':
      return regularExpressionFlagsMultiline;
    case 's':
      return regularExpressionFlagsDotAll;
    case 'u':
      return regularExpressionFlagsUnicode;
    case 'v':
      return regularExpressionFlagsUnicodeSets;
    case 'y':
      return regularExpressionFlagsSticky;
    default:
      return 0;
  }
}

void Scanner::checkRegularExpressionFlagAvailability(int32_t flag, int32_t pos, int32_t size) {
  core::ScriptTarget availableFrom = availableFromForFlag(flag);
  if (availableFrom != core::ScriptTarget::None && languageVersion() < availableFrom) {
    errorAt(diag::This_regular_expression_flag_is_only_available_when_targeting_0_or_later, pos, size,
            lowerTargetName(availableFrom));
  }
}

RegExpParser::RegExpParser(Scanner& scanner, int32_t end, int32_t regExpFlags, bool namedCaptureGroups)
    : scanner_(scanner),
      end_(end),
      anyUnicodeMode_((regExpFlags & regularExpressionFlagsAnyUnicodeMode) != 0),
      unicodeSetsMode_((regExpFlags & regularExpressionFlagsUnicodeSets) != 0),
      namedCaptureGroups_(namedCaptureGroups) {}

int32_t RegExpParser::pos() const { return scanner_.state_.pos; }
void RegExpParser::setPos(int32_t v) { scanner_.state_.pos = v; }
void RegExpParser::incPos(int32_t n) { scanner_.state_.pos += n; }
Rune RegExpParser::ch() const { return scanner_.ch(); }
Rune RegExpParser::charAt(int32_t position) const { return scanner_.charAt(position - pos()); }
void RegExpParser::error(const diag::Message& msg, int32_t position, int32_t length) {
  scanner_.errorAt(msg, position, length);
}
void RegExpParser::error(const diag::Message& msg, int32_t position, int32_t length, std::string arg) {
  scanner_.errorAt(msg, position, length, std::move(arg));
}
std::string_view RegExpParser::text() const { return scanner_.text_; }

// Disjunction ::= Alternative ('|' Alternative)*
void RegExpParser::scanDisjunction(bool isInGroup) {
  // Names defined by any of this disjunction's alternatives. Since exactly one alternative is chosen at runtime,
  // these names are unioned together and, when this disjunction is nested inside a group, bubbled up into the
  // enclosing alternative's scope once the group closes.
  std::set<std::string, std::less<>> disjunctionNames;
  for (;;) {
    namedCapturingGroups_.emplace_back();
    scanAlternative(isInGroup);
    std::set<std::string, std::less<>> alternativeNames = std::move(namedCapturingGroups_.back());
    namedCapturingGroups_.pop_back();
    disjunctionNames.insert(alternativeNames.begin(), alternativeNames.end());
    if (ch() != '|') {
      break;
    }
    incPos(1);
  }
  if (isInGroup && !namedCapturingGroups_.empty()) {
    namedCapturingGroups_.back().insert(disjunctionNames.begin(), disjunctionNames.end());
  }
}

// Alternative ::= Term*; see regexp.go for the grammar of Term, Assertion, Quantifier and Atom.
void RegExpParser::scanAlternative(bool isInGroup) {
  bool isPreviousTermQuantifiable = false;
  while (pos() < end_) {
    int32_t start = pos();
    Rune c = ch();
    switch (c) {
      case '^':
      case '$':
        incPos(1);
        isPreviousTermQuantifiable = false;
        break;
      case '\\':
        incPos(1);
        switch (ch()) {
          case 'b':
          case 'B':
            incPos(1);
            isPreviousTermQuantifiable = false;
            break;
          default:
            scanAtomEscape();
            isPreviousTermQuantifiable = true;
            break;
        }
        break;
      case '(':
        incPos(1);
        if (ch() == '?') {
          incPos(1);
          switch (ch()) {
            case '=':
            case '!':
              incPos(1);
              // In Annex B, `(?=Disjunction)` and `(?!Disjunction)` are quantifiable
              isPreviousTermQuantifiable = !anyUnicodeModeOrNonAnnexB_;
              break;
            case '<': {
              int32_t groupNameStart = pos();
              incPos(1);
              switch (ch()) {
                case '=':
                case '!':
                  incPos(1);
                  isPreviousTermQuantifiable = false;
                  break;
                default:
                  scanGroupName(false /*isReference*/);
                  scanExpectedChar('>');
                  if (scanner_.languageVersion() < core::ScriptTarget::ES2018) {
                    error(diag::Named_capturing_groups_are_only_available_when_targeting_ES2018_or_later,
                          groupNameStart, pos() - groupNameStart);
                  }
                  numberOfCapturingGroups_++;
                  isPreviousTermQuantifiable = true;
                  break;
              }
              break;
            }
            default: {
              int32_t flagsStart = pos();
              int32_t setFlags = scanPatternModifiers(regularExpressionFlagsNone);
              if (ch() == '-') {
                incPos(1);
                scanPatternModifiers(setFlags);
                if (pos() == flagsStart + 1) {
                  error(diag::Subpattern_flags_must_be_present_when_there_is_a_minus_sign, flagsStart,
                        pos() - flagsStart);
                }
              }
              // Modifier characters were consumed, so this is `(?flags:` rather than a plain `(?:` group.
              if (pos() != flagsStart && scanner_.languageVersion() < core::ScriptTarget::ES2025) {
                error(diag::Regular_expression_pattern_modifiers_are_only_available_when_targeting_0_or_later,
                      flagsStart, pos() - flagsStart, lowerTargetName(core::ScriptTarget::ES2025));
              }
              scanExpectedChar(':');
              isPreviousTermQuantifiable = true;
              break;
            }
          }
        } else {
          numberOfCapturingGroups_++;
          isPreviousTermQuantifiable = true;
        }
        scanDisjunction(true /*isInGroup*/);
        scanExpectedChar(')');
        break;
      case '{': {
        incPos(1);
        int32_t digitsStart = pos();
        scanDigits();
        std::string minStr = scanner_.state_.tokenValue.str();
        if (!anyUnicodeModeOrNonAnnexB_ && minStr.empty()) {
          isPreviousTermQuantifiable = true;
          continue;
        }
        if (ch() == ',') {
          incPos(1);
          scanDigits();
          std::string maxStr = scanner_.state_.tokenValue.str();
          if (minStr.empty()) {
            if (!maxStr.empty() || ch() == '}') {
              error(diag::Incomplete_quantifier_Digit_expected, digitsStart, 0);
            } else {
              error(diag::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, start, 1, runeString(c));
              isPreviousTermQuantifiable = true;
              continue;
            }
          } else if (!maxStr.empty()) {
            if (compareDecimalStrings(minStr, maxStr) > 0 && (anyUnicodeModeOrNonAnnexB_ || ch() == '}')) {
              error(diag::Numbers_out_of_order_in_quantifier, digitsStart, pos() - digitsStart);
            }
          }
        } else if (minStr.empty()) {
          if (anyUnicodeModeOrNonAnnexB_) {
            error(diag::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, start, 1, runeString(c));
          }
          isPreviousTermQuantifiable = true;
          continue;
        }
        if (ch() != '}') {
          if (anyUnicodeModeOrNonAnnexB_) {
            error(diag::X_0_expected, pos(), 0, "}");
            incPos(-1);
          } else {
            isPreviousTermQuantifiable = true;
            continue;
          }
        }
        [[fallthrough]];
      }
      case '*':
      case '+':
      case '?':
        incPos(1);
        if (ch() == '?') {
          // Non-greedy
          incPos(1);
        }
        if (!isPreviousTermQuantifiable) {
          error(diag::There_is_nothing_available_for_repetition, start, pos() - start);
        }
        isPreviousTermQuantifiable = false;
        break;
      case '.':
        incPos(1);
        isPreviousTermQuantifiable = true;
        break;
      case '[':
        incPos(1);
        if (unicodeSetsMode_) {
          scanClassSetExpression();
        } else {
          scanClassRanges();
          pendingLowSurrogate_ = 0;
        }
        scanExpectedChar(']');
        isPreviousTermQuantifiable = true;
        break;
      case ')':
        if (isInGroup) {
          return;
        }
        [[fallthrough]];
      case ']':
      case '}':
        if (anyUnicodeModeOrNonAnnexB_ || c == ')') {
          error(diag::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, pos(), 1, runeString(c));
        }
        incPos(1);
        isPreviousTermQuantifiable = true;
        break;
      case '/':
      case '|':
        return;
      default:
        scanSourceCharacter();
        isPreviousTermQuantifiable = true;
        break;
    }
  }
}

int32_t RegExpParser::scanPatternModifiers(int32_t currFlags) {
  while (pos() < end_) {
    auto [c, size] = utf8::decodeRuneInString(text().substr(static_cast<size_t>(pos())));
    if (c == utf8::runeError || !isIdentifierPart(c)) {
      break;
    }
    int32_t flag = charCodeToRegExpFlag(c);
    if (flag == 0) {
      error(diag::Unknown_regular_expression_flag, pos(), size);
    } else if ((currFlags & flag) != 0) {
      error(diag::Duplicate_regular_expression_flag, pos(), size);
    } else if ((flag & regularExpressionFlagsModifiers) == 0) {
      error(diag::This_regular_expression_flag_cannot_be_toggled_within_a_subpattern, pos(), size);
    } else {
      // Modifier syntax itself requires ES2025, which is later than any flag that can appear here, so the group's
      // own diagnostic already covers availability.
      currFlags |= flag;
    }
    incPos(size);
  }
  return currFlags;
}

// AtomEscape ::= DecimalEscape | CharacterClassEscape | CharacterEscape | 'k<' RegExpIdentifierName '>'
void RegExpParser::scanAtomEscape() {
  TSPP_ASSERT(pos() > 0 && text()[static_cast<size_t>(pos() - 1)] == '\\', "expected a backslash");
  switch (ch()) {
    case 'k':
      incPos(1);
      if (ch() == '<') {
        incPos(1);
        scanGroupName(true /*isReference*/);
        scanExpectedChar('>');
      } else if (anyUnicodeModeOrNonAnnexB_ || namedCaptureGroups_) {
        error(diag::X_k_must_be_followed_by_a_capturing_group_name_enclosed_in_angle_brackets, pos() - 2, 2);
      }
      break;
    case 'q':
      if (unicodeSetsMode_) {
        incPos(1);
        error(diag::X_q_is_only_available_inside_character_class, pos() - 2, 2);
        return;
      }
      [[fallthrough]];
    default:
      if (!scanCharacterClassEscape() && !scanDecimalEscape()) {
        // Regex literals cannot contain line breaks here, so a character escape must consume something.
        std::string escaped = scanCharacterEscape(true /*atomEscape*/);
        TSPP_ASSERT(!escaped.empty(), "a character escape must consume something");
      }
      break;
  }
}

// DecimalEscape ::= [1-9] [0-9]*
bool RegExpParser::scanDecimalEscape() {
  TSPP_ASSERT(pos() > 0 && text()[static_cast<size_t>(pos() - 1)] == '\\', "expected a backslash");
  Rune c = ch();
  if (c >= '1' && c <= '9') {
    int32_t start = pos();
    scanDigits();
    std::string digits = scanner_.state_.tokenValue.str();
    int64_t value = 0;
    auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
    if (ec != std::errc() || ptr != digits.data() + digits.size()) {
      value = std::numeric_limits<int64_t>::max();
    }
    decimalEscapes_.push_back(DecimalEscapeValue{start, pos(), value});
    return true;
  }
  return false;
}

// CharacterEscape ::= `c` ControlLetter | IdentityEscape | (other sequences handled by scanEscapeSequence)
std::string RegExpParser::scanCharacterEscape(bool atomEscape) {
  TSPP_ASSERT(pos() > 0 && text()[static_cast<size_t>(pos() - 1)] == '\\', "expected a backslash");
  Rune c = ch();
  switch (c) {
    case -1:
      error(diag::Undetermined_character_escape, pos() - 1, 1);
      return "\\";
    case 'c':
      incPos(1);
      c = ch();
      if (stringutil::isASCIILetter(c)) {
        incPos(1);
        return runeString(c & 0x1f);
      }
      if (anyUnicodeModeOrNonAnnexB_) {
        error(diag::X_c_must_be_followed_by_an_ASCII_letter, pos() - 2, 2);
      } else if (atomEscape) {
        incPos(-1);
        return "\\";
      }
      return runeString(c);
    case '^':
    case '$':
    case '/':
    case '\\':
    case '.':
    case '*':
    case '+':
    case '?':
    case '(':
    case ')':
    case '[':
    case ']':
    case '{':
    case '}':
    case '|':
      incPos(1);
      return runeString(c);
    default: {
      incPos(-1);  // back up to include the backslash for scanEscapeSequence
      EscapeSequenceScanningFlags flags = EscapeSequenceScanningFlags::RegularExpression;
      if (annexB_) {
        flags |= EscapeSequenceScanningFlags::AnnexB;
      }
      if (anyUnicodeMode_) {
        flags |= EscapeSequenceScanningFlags::AnyUnicodeMode;
      }
      if (atomEscape) {
        flags |= EscapeSequenceScanningFlags::AtomEscape;
      }
      return scanner_.scanEscapeSequence(flags);
    }
  }
}

void RegExpParser::scanGroupName(bool isReference) {
  TSPP_ASSERT(pos() > 0 && text()[static_cast<size_t>(pos() - 1)] == '<', "expected '<'");
  ScannerState& s = scanner_.state_;
  s.tokenStart = pos();
  if (!scanner_.scanIdentifier(0, IdentifierVariant::RegExpGroupName)) {
    error(diag::Expected_a_capturing_group_name, pos(), 0);
  } else if (isReference) {
    groupNameReferences_.push_back(GroupNameReference{s.tokenStart, pos(), s.tokenValue.str()});
  } else if (namedCapturingGroupsContains(s.tokenValue.view())) {
    error(diag::Named_capturing_groups_with_the_same_name_must_be_mutually_exclusive_to_each_other, s.tokenStart,
          pos() - s.tokenStart);
  } else {
    // A previous definition can only have come from a mutually exclusive alternative.
    // Below ES2018 the group itself is already reported, so don't stack a second error on it.
    if (groupSpecifiers_.contains(s.tokenValue.view()) && scanner_.languageVersion() >= core::ScriptTarget::ES2018 &&
        scanner_.languageVersion() < core::ScriptTarget::ES2025) {
      error(diag::Duplicate_named_capturing_groups_are_only_available_when_targeting_0_or_later, s.tokenStart,
            pos() - s.tokenStart, lowerTargetName(core::ScriptTarget::ES2025));
    }
    if (!namedCapturingGroups_.empty()) {
      namedCapturingGroups_.back().insert(s.tokenValue.str());
    }
    groupSpecifiers_.insert(s.tokenValue.str());
  }
}

bool RegExpParser::namedCapturingGroupsContains(std::string_view name) const {
  return std::any_of(namedCapturingGroups_.begin(), namedCapturingGroups_.end(),
                     [name](const auto& group) { return group.contains(name); });
}

bool RegExpParser::isClassContentExit(Rune c) const { return c == ']' || pos() >= end_; }

// ClassRanges ::= '^'? (ClassAtom ('-' ClassAtom)?)*
void RegExpParser::scanClassRanges() {
  TSPP_ASSERT(pos() > 0 && text()[static_cast<size_t>(pos() - 1)] == '[', "expected '['");
  pendingLowSurrogate_ = 0;
  if (ch() == '^') {
    incPos(1);
  }
  while (pos() < end_) {
    Rune c = ch();
    if (isClassContentExit(c)) {
      return;
    }
    int32_t minStart = pos();
    std::string minCharacter = scanClassAtom();
    if (ch() == '-') {
      incPos(1);
      c = ch();
      if (isClassContentExit(c)) {
        return;
      }
      if (minCharacter.empty() && anyUnicodeModeOrNonAnnexB_) {
        error(diag::A_character_class_range_must_not_be_bounded_by_another_character_class, minStart,
              pos() - 1 - minStart);
      }
      int32_t maxStart = pos();
      std::string maxCharacter = scanClassAtom();
      if (maxCharacter.empty() && anyUnicodeModeOrNonAnnexB_) {
        error(diag::A_character_class_range_must_not_be_bounded_by_another_character_class, maxStart, pos() - maxStart);
        continue;
      }
      if (minCharacter.empty()) {
        continue;
      }
      auto [minCharacterValue, minSize] = stringutil::decodeJSStringRune(minCharacter);
      auto [maxCharacterValue, maxSize] = stringutil::decodeJSStringRune(maxCharacter);
      if (static_cast<int32_t>(minCharacter.size()) == minSize &&
          static_cast<int32_t>(maxCharacter.size()) == maxSize && minCharacterValue > maxCharacterValue) {
        error(diag::Range_out_of_order_in_character_class, minStart, pos() - minStart);
      }
    }
  }
}

// ClassSetExpression ::= '^'? (ClassUnion | ClassIntersection | ClassSubtraction); see regexp.go for the
// MayContainStrings static semantics.
void RegExpParser::scanClassSetExpression() {
  TSPP_ASSERT(pos() > 0 && text()[static_cast<size_t>(pos() - 1)] == '[', "expected '['");
  bool isCharacterComplement = false;
  if (ch() == '^') {
    incPos(1);
    isCharacterComplement = true;
  }
  bool expressionMayContainStrings = false;
  Rune c = ch();
  if (isClassContentExit(c)) {
    return;
  }
  int32_t start = pos();
  std::string operand;
  std::string_view twoChars;
  if (pos() + 1 < end_) {
    twoChars = text().substr(static_cast<size_t>(pos()), 2);
  }
  if (twoChars == "--" || twoChars == "&&") {
    error(diag::Expected_a_class_set_operand, pos(), 0);
    mayContainStrings_ = false;
  } else {
    operand = scanClassSetOperand();
  }
  switch (ch()) {
    case '-':
      if (pos() + 1 < end_ && charAt(pos() + 1) == '-') {
        if (isCharacterComplement && mayContainStrings_) {
          error(
              diag::
                  Anything_that_would_possibly_match_more_than_a_single_character_is_invalid_inside_a_negated_character_class,
              start, pos() - start);
        }
        expressionMayContainStrings = mayContainStrings_;
        scanClassSetSubExpression(ClassSetExpressionType::ClassSubtraction);
        mayContainStrings_ = !isCharacterComplement && expressionMayContainStrings;
        return;
      }
      break;
    case '&':
      if (pos() + 1 < end_ && charAt(pos() + 1) == '&') {
        scanClassSetSubExpression(ClassSetExpressionType::ClassIntersection);
        if (isCharacterComplement && mayContainStrings_) {
          error(
              diag::
                  Anything_that_would_possibly_match_more_than_a_single_character_is_invalid_inside_a_negated_character_class,
              start, pos() - start);
        }
        expressionMayContainStrings = mayContainStrings_;
        mayContainStrings_ = !isCharacterComplement && expressionMayContainStrings;
        return;
      }
      break;
    default:
      if (isCharacterComplement && mayContainStrings_) {
        error(
            diag::
                Anything_that_would_possibly_match_more_than_a_single_character_is_invalid_inside_a_negated_character_class,
            start, pos() - start);
      }
      expressionMayContainStrings = mayContainStrings_;
      break;
  }
  while (pos() < end_) {
    c = ch();
    bool handled = false;
    switch (c) {
      case '-':
        incPos(1);
        c = ch();
        if (isClassContentExit(c)) {
          mayContainStrings_ = !isCharacterComplement && expressionMayContainStrings;
          return;
        }
        if (c == '-') {
          incPos(1);
          error(diag::Operators_must_not_be_mixed_within_a_character_class_Wrap_it_in_a_nested_class_instead, pos() - 2,
                2);
          start = pos() - 2;
          operand = std::string(text().substr(static_cast<size_t>(start), static_cast<size_t>(pos() - start)));
          handled = true;  // Go: continue
        } else {
          if (operand.empty()) {
            error(diag::A_character_class_range_must_not_be_bounded_by_another_character_class, start,
                  pos() - 1 - start);
          }
          int32_t secondStart = pos();
          std::string secondOperand = scanClassSetOperand();
          if (isCharacterComplement && mayContainStrings_) {
            error(
                diag::
                    Anything_that_would_possibly_match_more_than_a_single_character_is_invalid_inside_a_negated_character_class,
                secondStart, pos() - secondStart);
          }
          expressionMayContainStrings = expressionMayContainStrings || mayContainStrings_;
          if (secondOperand.empty()) {
            error(diag::A_character_class_range_must_not_be_bounded_by_another_character_class, secondStart,
                  pos() - secondStart);
          } else if (!operand.empty()) {
            auto [minCharacterValue, minSize] = stringutil::decodeJSStringRune(operand);
            auto [maxCharacterValue, maxSize] = stringutil::decodeJSStringRune(secondOperand);
            if (static_cast<int32_t>(operand.size()) == minSize &&
                static_cast<int32_t>(secondOperand.size()) == maxSize && minCharacterValue > maxCharacterValue) {
              error(diag::Range_out_of_order_in_character_class, start, pos() - start);
            }
          }
        }
        break;
      case '&':
        if (pos() + 1 < end_ && charAt(pos() + 1) == '&') {
          start = pos();
          incPos(2);
          error(diag::Operators_must_not_be_mixed_within_a_character_class_Wrap_it_in_a_nested_class_instead, pos() - 2,
                2);
          if (ch() == '&') {
            error(diag::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, pos(), 1, runeString(c));
            incPos(1);
          }
          operand = std::string(text().substr(static_cast<size_t>(start), static_cast<size_t>(pos() - start)));
          handled = true;  // Go: continue
        }
        break;
      default:
        break;
    }
    if (handled) {
      continue;
    }
    if (isClassContentExit(ch())) {
      break;
    }
    start = pos();
    twoChars = {};
    if (pos() + 1 < end_) {
      twoChars = text().substr(static_cast<size_t>(pos()), 2);
    }
    if (twoChars == "--" || twoChars == "&&") {
      error(diag::Operators_must_not_be_mixed_within_a_character_class_Wrap_it_in_a_nested_class_instead, pos(), 2);
      incPos(2);
      operand = std::string(text().substr(static_cast<size_t>(start), static_cast<size_t>(pos() - start)));
    } else {
      operand = scanClassSetOperand();
      if (isCharacterComplement && mayContainStrings_) {
        error(
            diag::
                Anything_that_would_possibly_match_more_than_a_single_character_is_invalid_inside_a_negated_character_class,
            start, pos() - start);
      }
      expressionMayContainStrings = expressionMayContainStrings || mayContainStrings_;
    }
  }
  mayContainStrings_ = !isCharacterComplement && expressionMayContainStrings;
}

void RegExpParser::scanClassSetSubExpression(ClassSetExpressionType expressionType) {
  bool expressionMayContainStrings = mayContainStrings_;
  while (pos() < end_) {
    Rune c = ch();
    if (isClassContentExit(c)) {
      break;
    }
    switch (c) {
      case '-':
        incPos(1);
        if (ch() == '-') {
          incPos(1);
          if (expressionType != ClassSetExpressionType::ClassSubtraction) {
            error(diag::Operators_must_not_be_mixed_within_a_character_class_Wrap_it_in_a_nested_class_instead,
                  pos() - 2, 2);
          }
        } else {
          error(diag::Operators_must_not_be_mixed_within_a_character_class_Wrap_it_in_a_nested_class_instead, pos() - 1,
                1);
        }
        break;
      case '&':
        incPos(1);
        if (ch() == '&') {
          incPos(1);
          if (expressionType != ClassSetExpressionType::ClassIntersection) {
            error(diag::Operators_must_not_be_mixed_within_a_character_class_Wrap_it_in_a_nested_class_instead,
                  pos() - 2, 2);
          }
          if (ch() == '&') {
            error(diag::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, pos(), 1, runeString(c));
            incPos(1);
          }
        } else {
          error(diag::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, pos() - 1, 1, runeString(c));
        }
        break;
      default:
        switch (expressionType) {
          case ClassSetExpressionType::ClassSubtraction:
            error(diag::X_0_expected, pos(), 0, "--");
            break;
          case ClassSetExpressionType::ClassIntersection:
            error(diag::X_0_expected, pos(), 0, "&&");
            break;
          default:
            break;
        }
        break;
    }
    c = ch();
    if (isClassContentExit(c)) {
      error(diag::Expected_a_class_set_operand, pos(), 0);
      break;
    }
    scanClassSetOperand();
    if (expressionType == ClassSetExpressionType::ClassIntersection) {
      expressionMayContainStrings = expressionMayContainStrings && mayContainStrings_;
    }
  }
  mayContainStrings_ = expressionMayContainStrings;
}

// ClassSetOperand ::= '[' ClassSetExpression ']' | '\' CharacterClassEscape | '\q{' ClassStringDisjunctionContents '}'
//   | ClassSetCharacter
std::string RegExpParser::scanClassSetOperand() {
  mayContainStrings_ = false;
  switch (ch()) {
    case '[':
      incPos(1);
      scanClassSetExpression();
      scanExpectedChar(']');
      return "";
    case '\\':
      incPos(1);
      if (scanCharacterClassEscape()) {
        return "";
      } else if (ch() == 'q') {
        incPos(1);
        if (ch() == '{') {
          incPos(1);
          scanClassStringDisjunctionContents();
          scanExpectedChar('}');
          return "";
        }
        error(diag::X_q_must_be_followed_by_string_alternatives_enclosed_in_braces, pos() - 2, 2);
        return "q";
      }
      incPos(-1);
      [[fallthrough]];
    default:
      return scanClassSetCharacter();
  }
}

// ClassStringDisjunctionContents ::= ClassSetCharacter* ('|' ClassSetCharacter*)*
void RegExpParser::scanClassStringDisjunctionContents() {
  TSPP_ASSERT(pos() > 0 && text()[static_cast<size_t>(pos() - 1)] == '{', "expected '{'");
  int characterCount = 0;
  while (pos() < end_) {
    Rune c = ch();
    switch (c) {
      case '}':
        if (characterCount != 1) {
          mayContainStrings_ = true;
        }
        return;
      case '|':
        if (characterCount != 1) {
          mayContainStrings_ = true;
        }
        incPos(1);
        characterCount = 0;
        break;
      default:
        scanClassSetCharacter();
        characterCount++;
        break;
    }
  }
}

// ClassSetCharacter ::= SourceCharacter -- ClassSetSyntaxCharacter -- ClassSetReservedDoublePunctuator
//   | '\' (CharacterEscape | ClassSetReservedPunctuator | 'b')
std::string RegExpParser::scanClassSetCharacter() {
  Rune c = ch();
  if (c == '\\') {
    incPos(1);
    Rune innerCh = ch();
    switch (innerCh) {
      case 'b':
        incPos(1);
        return "\b";
      case '&':
      case '-':
      case '!':
      case '#':
      case '%':
      case ',':
      case ':':
      case ';':
      case '<':
      case '=':
      case '>':
      case '@':
      case '`':
      case '~':
        incPos(1);
        return runeString(innerCh);
      default:
        return scanCharacterEscape(false /*atomEscape*/);
    }
  } else if (pos() + 1 < end_ && c == charAt(pos() + 1)) {
    switch (c) {
      case '&':
      case '!':
      case '#':
      case '%':
      case '*':
      case '+':
      case ',':
      case '.':
      case ':':
      case ';':
      case '<':
      case '=':
      case '>':
      case '?':
      case '@':
      case '`':
      case '~':
        error(
            diag::
                A_character_class_must_not_contain_a_reserved_double_punctuator_Did_you_mean_to_escape_it_with_backslash,
            pos(), 2);
        incPos(2);
        return std::string(text().substr(static_cast<size_t>(pos() - 2), 2));
      default:
        break;
    }
  }
  switch (c) {
    case '/':
    case '(':
    case ')':
    case '[':
    case ']':
    case '{':
    case '}':
    case '-':
    case '|':
      error(diag::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, pos(), 1, runeString(c));
      incPos(1);
      return runeString(c);
    default:
      return scanSourceCharacter();
  }
}

// ClassAtom ::= SourceCharacter but not one of '\' or ']' | '\' ClassEscape
// ClassEscape ::= 'b' | '-' | CharacterClassEscape | CharacterEscape
std::string RegExpParser::scanClassAtom() {
  if (ch() == '\\') {
    incPos(1);
    Rune c = ch();
    switch (c) {
      case 'b':
        incPos(1);
        return "\b";
      case '-':
        incPos(1);
        return runeString(c);
      default:
        if (scanCharacterClassEscape()) {
          return "";
        }
        return scanCharacterEscape(false /*atomEscape*/);
    }
  }
  return scanSourceCharacter();
}

// CharacterClassEscape ::= 'd' | 'D' | 's' | 'S' | 'w' | 'W'
//   | [+AnyUnicodeMode] ('P' | 'p') '{' UnicodePropertyValueExpression '}'
bool RegExpParser::scanCharacterClassEscape() {
  TSPP_ASSERT(pos() > 0 && text()[static_cast<size_t>(pos() - 1)] == '\\', "expected a backslash");
  bool isCharacterComplement = false;
  int32_t start = pos() - 1;
  Rune c = ch();
  switch (c) {
    case 'd':
    case 'D':
    case 's':
    case 'S':
    case 'w':
    case 'W':
      incPos(1);
      return true;
    case 'P':
      isCharacterComplement = true;
      [[fallthrough]];
    case 'p':
      incPos(1);
      if (ch() == '{') {
        incPos(1);
        int32_t propertyNameOrValueStart = pos();
        std::string propertyNameOrValue = scanWordCharacters();
        if (ch() == '=') {
          std::string_view propertyName = canonicalNonBinaryUnicodeProperty(propertyNameOrValue);
          if (pos() == propertyNameOrValueStart) {
            error(diag::Expected_a_Unicode_property_name, pos(), 0);
          } else if (propertyName.empty()) {
            error(diag::Unknown_Unicode_property_name, propertyNameOrValueStart, pos() - propertyNameOrValueStart);
            std::vector<std::string_view> names;
            for (const UnicodePropertyAlias& entry : nonBinaryUnicodeProperties) {
              names.push_back(entry.alias);
            }
            std::string suggestion = core::getSpellingSuggestionForStrings(propertyNameOrValue, names);
            if (!suggestion.empty()) {
              error(diag::Did_you_mean_0, propertyNameOrValueStart, pos() - propertyNameOrValueStart, suggestion);
            }
          }
          incPos(1);
          int32_t propertyValueStart = pos();
          std::string propertyValue = scanWordCharacters();
          if (pos() == propertyValueStart) {
            error(diag::Expected_a_Unicode_property_value, pos(), 0);
          } else if (!propertyName.empty()) {
            const SortedStrings* values = valuesOfNonBinaryUnicodeProperty(propertyName);
            if (values != nullptr && !values->has(propertyValue)) {
              error(diag::Unknown_Unicode_property_value, propertyValueStart, pos() - propertyValueStart);
              std::string suggestion = core::getSpellingSuggestionForStrings(propertyValue, values->keys());
              if (!suggestion.empty()) {
                error(diag::Did_you_mean_0, propertyValueStart, pos() - propertyValueStart, suggestion);
              }
            }
          }
        } else {
          if (pos() == propertyNameOrValueStart) {
            error(diag::Expected_a_Unicode_property_name_or_value, pos(), 0);
          } else if (binaryUnicodePropertiesOfStrings.has(propertyNameOrValue)) {
            if (!unicodeSetsMode_) {
              error(
                  diag::
                      Any_Unicode_property_that_would_possibly_match_more_than_a_single_character_is_only_available_when_the_Unicode_Sets_v_flag_is_set,
                  propertyNameOrValueStart, pos() - propertyNameOrValueStart);
            } else if (isCharacterComplement) {
              error(
                  diag::
                      Anything_that_would_possibly_match_more_than_a_single_character_is_invalid_inside_a_negated_character_class,
                  propertyNameOrValueStart, pos() - propertyNameOrValueStart);
            } else {
              mayContainStrings_ = true;
            }
          } else if (!generalCategoryValues.has(propertyNameOrValue) &&
                     !binaryUnicodeProperties.has(propertyNameOrValue)) {
            error(diag::Unknown_Unicode_property_name_or_value, propertyNameOrValueStart,
                  pos() - propertyNameOrValueStart);
            std::vector<std::string_view> candidates;
            for (auto keys : {generalCategoryValues.keys(), binaryUnicodeProperties.keys(),
                              binaryUnicodePropertiesOfStrings.keys()}) {
              candidates.insert(candidates.end(), keys.begin(), keys.end());
            }
            std::string suggestion = core::getSpellingSuggestionForStrings(propertyNameOrValue, candidates);
            if (!suggestion.empty()) {
              error(diag::Did_you_mean_0, propertyNameOrValueStart, pos() - propertyNameOrValueStart, suggestion);
            }
          }
        }
        scanExpectedChar('}');
        if (!anyUnicodeMode_) {
          error(
              diag::
                  Unicode_property_value_expressions_are_only_available_when_the_Unicode_u_flag_or_the_Unicode_Sets_v_flag_is_set,
              start, pos() - start);
        }
      } else if (anyUnicodeModeOrNonAnnexB_) {
        error(diag::X_0_must_be_followed_by_a_Unicode_property_value_expression_enclosed_in_braces, pos() - 2, 2,
              runeString(c));
      } else {
        incPos(-1);
        return false;
      }
      return true;
    default:
      return false;
  }
}

std::string RegExpParser::scanWordCharacters() {
  int32_t start = pos();
  while (pos() < end_) {
    if (!isWordCharacter(ch())) {
      break;
    }
    incPos(1);
  }
  return std::string(text().substr(static_cast<size_t>(start), static_cast<size_t>(pos() - start)));
}

std::string RegExpParser::scanSourceCharacter() {
  if (pos() >= end_) {
    return "";
  }
  std::string_view rest = text().substr(static_cast<size_t>(pos()));
  if (!anyUnicodeMode_) {
    if (pendingLowSurrogate_ != 0) {
      // Second of two surrogate code units for the same non-BMP character. Now advance past the full UTF-8
      // sequence (the high surrogate call did not advance).
      incPos(utf8::decodeRuneInString(rest).size);
      Rune low = pendingLowSurrogate_;
      pendingLowSurrogate_ = 0;
      return jsStringRune(low);
    }
    auto [c, size] = utf8::decodeRuneInString(rest);
    // runeError with size 1 means the input byte was not valid UTF-8; a real U+FFFD decodes with size 3.
    if (size == 0) {
      return "";
    }
    if (c == utf8::runeError && size == 1) {
      // Not a valid rune; consume one raw byte. Go's string(byte) encodes the byte's value as a rune.
      incPos(1);
      return runeString(static_cast<unsigned char>(text()[static_cast<size_t>(pos() - 1)]));
    }
    if (gostd::utf16::runeLen(c) == 2) {
      // Non-BMP character: emit the high surrogate first WITHOUT advancing.
      // The low surrogate will be emitted on the next call, which also advances.
      auto [high, low] = stringutil::codePointToSurrogatePair(c);
      pendingLowSurrogate_ = low;
      return jsStringRune(high);
    }
    incPos(size);
    return runeString(c);
  }
  auto [c, size] = utf8::decodeRuneInString(rest);
  if (size == 0) {
    return "";
  }
  if (c == utf8::runeError && size == 1) {
    // Invalid UTF-8; consume the byte to avoid infinite loops.
    incPos(1);
    return "";
  }
  incPos(size);
  return runeString(c);
}

void RegExpParser::scanExpectedChar(Rune c) {
  if (ch() == c) {
    incPos(1);
  } else {
    error(diag::X_0_expected, pos(), 0, runeString(c));
  }
}

void RegExpParser::scanDigits() {
  int32_t start = pos();
  while (pos() < end_ && stringutil::isDigit(ch())) {
    incPos(1);
  }
  scanner_.state_.tokenValue =
      std::string(text().substr(static_cast<size_t>(start), static_cast<size_t>(pos() - start)));
}

void RegExpParser::run() {
  // Regular expressions are checked more strictly when either in 'u' or 'v' mode, or when not using the looser
  // interpretation of the syntax from ECMA-262 Annex B.
  anyUnicodeModeOrNonAnnexB_ = anyUnicodeMode_ || !annexB_;

  scanDisjunction(false /*isInGroup*/);

  for (const GroupNameReference& reference : groupNameReferences_) {
    if (!groupSpecifiers_.contains(reference.name)) {
      error(diag::There_is_no_capturing_group_named_0_in_this_regular_expression, reference.pos,
            reference.end - reference.pos, reference.name);
      if (!groupSpecifiers_.empty()) {
        std::string suggestion = core::getSpellingSuggestionForStrings(reference.name, groupSpecifiers_);
        if (!suggestion.empty()) {
          error(diag::Did_you_mean_0, reference.pos, reference.end - reference.pos, suggestion);
        }
      }
    }
  }
  for (const DecimalEscapeValue& escape : decimalEscapes_) {
    // Although a DecimalEscape with a value greater than the number of capturing groups is treated as either a
    // LegacyOctalEscapeSequence or an IdentityEscape in Annex B, an error is nevertheless reported since it's most
    // likely a mistake.
    if (escape.value > numberOfCapturingGroups_) {
      if (numberOfCapturingGroups_ > 0) {
        error(
            diag::
                This_backreference_refers_to_a_group_that_does_not_exist_There_are_only_0_capturing_groups_in_this_regular_expression,
            escape.pos, escape.end - escape.pos, std::to_string(numberOfCapturingGroups_));
      } else {
        error(
            diag::
                This_backreference_refers_to_a_group_that_does_not_exist_There_are_no_capturing_groups_in_this_regular_expression,
            escape.pos, escape.end - escape.pos);
      }
    }
  }
}

}  // namespace tspp::scanner
