#pragma once

// Port of tsc/internal/printer/printer.go: prints nodes as source text. The parts ported so far print what the node
// builder makes: types, type members, signatures, binding patterns and the names and literals in them. A node of a
// kind outside that set is not printed; the printer notes it instead (unported()), and its caller records the result
// unported rather than use the text.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "ast/node.hpp"
#include "ast/precedence.hpp"
#include "ast/sourcefile.hpp"
#include "core/flags.hpp"
#include "core/options.gen.hpp"
#include "printer/emitcontext.hpp"
#include "printer/emittextwriter.hpp"
#include "printer/utilities.hpp"

namespace tspp::printer {

struct PrinterOptions {
  bool removeComments = false;
  bool omitTrailingSemicolon = false;
  core::ScriptTarget target = core::ScriptTarget::None;
  bool neverAsciiEscape = false;
};

enum class ListFormat : uint32_t {
  None = 0,

  // Line separators
  SingleLine = 0,           // Prints the list on a single line (default).
  MultiLine = 1u << 0,      // Prints the list on multiple lines.
  PreserveLines = 1u << 1,  // Prints the list using line preservation if possible.
  LinesMask = SingleLine | MultiLine | PreserveLines,

  // Delimiters
  NotDelimited = 0,              // There is no delimiter between list items (default).
  BarDelimited = 1u << 2,        // Each list item is space-and-bar (" |") delimited.
  AmpersandDelimited = 1u << 3,  // Each list item is space-and-ampersand (" &") delimited.
  CommaDelimited = 1u << 4,      // Each list item is comma (",") delimited.
  AsteriskDelimited = 1u << 5,   // Each list item is asterisk ("\n *") delimited, used with JSDoc.
  DelimitersMask = BarDelimited | AmpersandDelimited | CommaDelimited | AsteriskDelimited,

  AllowTrailingComma = 1u << 6,  // Write a trailing comma (",") if present.

  // Whitespace
  Indented = 1u << 7,              // The list should be indented.
  SpaceBetweenBraces = 1u << 8,    // Inserts a space after the opening brace and before the closing brace.
  SpaceBetweenSiblings = 1u << 9,  // Inserts a space between each sibling node.

  // Brackets/Braces
  Braces = 1u << 10,          // The list is surrounded by "{" and "}".
  Parenthesis = 1u << 11,     // The list is surrounded by "(" and ")".
  AngleBrackets = 1u << 12,   // The list is surrounded by "<" and ">".
  SquareBrackets = 1u << 13,  // The list is surrounded by "[" and "]".
  BracketsMask = Braces | Parenthesis | AngleBrackets | SquareBrackets,

  OptionalIfNil = 1u << 14,    // Do not emit brackets if the list is nil.
  OptionalIfEmpty = 1u << 15,  // Do not emit brackets if the list is empty.
  Optional = OptionalIfNil | OptionalIfEmpty,

  // Other
  PreferNewLine = 1u << 16,          // Prefer adding a LineTerminator between synthesized nodes.
  NoTrailingNewLine = 1u << 17,      // Do not emit a trailing NewLine for a MultiLine list.
  NoInterveningComments = 1u << 18,  // Do not emit comments between each node
  NoSpaceIfEmpty = 1u << 19,         // If the literal is empty, do not add spaces between braces.
  SingleElement = 1u << 20,
  SpaceAfterList = 1u << 21,  // Add space after list

  // Precomputed Formats
  Modifiers = SingleLine | SpaceBetweenSiblings | NoInterveningComments | SpaceAfterList,
  SingleLineTypeLiteralMembers = SingleLine | SpaceBetweenBraces | SpaceBetweenSiblings,
  MultiLineTypeLiteralMembers = MultiLine | Indented | OptionalIfEmpty,
  SingleLineTupleTypeElements = CommaDelimited | SpaceBetweenSiblings | SingleLine,
  MultiLineTupleTypeElements = CommaDelimited | Indented | SpaceBetweenSiblings | MultiLine,
  UnionTypeConstituents = BarDelimited | SpaceBetweenSiblings | SingleLine,
  IntersectionTypeConstituents = AmpersandDelimited | SpaceBetweenSiblings | SingleLine,
  ObjectBindingPatternElements =
      SingleLine | AllowTrailingComma | SpaceBetweenBraces | CommaDelimited | SpaceBetweenSiblings | NoSpaceIfEmpty,
  ArrayBindingPatternElements =
      SingleLine | AllowTrailingComma | CommaDelimited | SpaceBetweenSiblings | NoSpaceIfEmpty,
  ImportAttributes =
      PreserveLines | CommaDelimited | SpaceBetweenSiblings | SpaceBetweenBraces | Indented | Braces | NoSpaceIfEmpty,
  TemplateExpressionSpans = SingleLine | NoInterveningComments,
  TypeArguments = CommaDelimited | SpaceBetweenSiblings | SingleLine | AngleBrackets | Optional,
  TypeParameters = CommaDelimited | SpaceBetweenSiblings | SingleLine | AngleBrackets | Optional,
  Parameters = CommaDelimited | SpaceBetweenSiblings | SingleLine | Parenthesis,
  IndexSignatureParameters = CommaDelimited | SpaceBetweenSiblings | SingleLine | Indented | SquareBrackets,
};
TSPP_BITMASK(ListFormat)

enum class WriteKind : uint8_t {
  None,
  Keyword,
  Operator,
  Punctuation,
  StringLiteral,
  Parameter,
  Property,
  Comment,
  Literal,
};

class Printer {
 public:
  Printer(PrinterOptions options, EmitContext* emitContext);

  void write(ast::Node* node, ast::SourceFile* sourceFile, EmitTextWriter* writer);

  // The first node kind the printer met but has not ported, or empty.
  const std::string& unported() const { return unported_; }

 private:
  using EmitFn = void (Printer::*)(ast::Node*);

  struct CommentState {
    bool active = false;
    EmitFlags emitFlags = EmitFlags::None;
  };

  void markUnported(std::string_view what);

  std::string getLiteralTextOfNode(ast::Node* node, ast::SourceFile* sourceFile, GetLiteralTextFlags flags);
  std::string getTextOfNode(ast::Node* node, bool includeTrivia);

  // Low-level writing
  void writeAs(std::string_view text, WriteKind writeKind);
  void write(std::string_view text);
  void writeSymbol(std::string_view text, ast::Symbol* optSymbol);
  void writeLiteral(std::string_view text);
  void writePunctuation(std::string_view text);
  void writeOperator(std::string_view text);
  void writeKeyword(std::string_view text);
  void writeProperty(std::string_view text);
  void writeParameter(std::string_view text);
  void writeComment(std::string_view text);
  void writeSpace();
  void writeLine();
  void writeLineRepeat(int count);
  void writeTrailingSemicolon();
  void increaseIndent();
  void decreaseIndent();
  void increaseIndentIf(bool indentRequested);
  void decreaseIndentIf(bool indentRequested);
  int getLinesBetweenNodes(ast::Node* parent, ast::Node* node1, ast::Node* node2);
  int getLeadingLineTerminatorCount(ast::Node* parentNode, ast::Node* firstChild, ListFormat format);
  int getSeparatingLineTerminatorCount(ast::Node* previousNode, ast::Node* nextNode, ListFormat format);
  int getClosingLineTerminatorCount(ast::Node* parentNode, ast::Node* lastChild, ListFormat format,
                                    core::TextRange childrenTextRange);
  bool shouldEmitComments(ast::Node* node);
  bool shouldEmitIndented(ast::Node* node);
  bool shouldElideIndentation(ast::Node* node);
  bool shouldEmitOnSingleLine(ast::Node* node);
  bool shouldEmitOnMultipleLines(ast::Node* node);
  bool shouldEmitOnNewLine(ast::Node* node, ListFormat format);
  bool shouldEmitLeadingComments(ast::Node* node);
  bool shouldEmitTrailingComments(ast::Node* node);

  // Tokens/Keywords
  int32_t writeTokenText(ast::Kind token, WriteKind writeKind, int32_t pos);
  int32_t emitToken(ast::Kind token, int32_t pos, WriteKind writeKind, ast::Node* contextNode);
  void emitKeywordNode(ast::Node* node);
  void emitPunctuationNode(ast::Node* node);
  void emitTokenNode(ast::Node* node);

  // Literals
  void emitLiteral(ast::Node* node, GetLiteralTextFlags flags);
  void emitNumericLiteral(ast::Node* node);
  void emitBigIntLiteral(ast::Node* node);
  void emitStringLiteral(ast::Node* node);
  void emitNoSubstitutionTemplateLiteral(ast::Node* node);

  // Pseudo-literals
  void emitTemplateHead(ast::Node* node);
  void emitTemplateMiddle(ast::Node* node);
  void emitTemplateTail(ast::Node* node);
  void emitTemplateMiddleTail(ast::Node* node);

  // Names
  void emitIdentifierText(ast::Node* node);
  void emitIdentifierName(ast::Node* node);
  void emitIdentifierReference(ast::Node* node);
  void emitBindingIdentifier(ast::Node* node);
  void emitPrivateIdentifier(ast::Node* node);
  void emitQualifiedName(ast::Node* node);
  void emitComputedPropertyName(ast::Node* node);
  void emitEntityName(ast::Node* node);
  void emitBindingName(ast::Node* node);
  void emitPropertyName(ast::Node* node);
  void emitMemberName(ast::Node* node);
  void emitImportAttributeName(ast::Node* node);

  // Signature elements
  int32_t emitModifierList(ast::Node* parentNode, ast::ModifierList* modifiers, bool allowDecorators);
  void emitTypeParameter(ast::Node* node);
  void emitParameterName(ast::Node* node);
  void emitParameter(ast::Node* node);
  void emitTypeParameters(ast::Node* parentNode, ast::NodeList* nodes);
  void emitSignatureTypeArgumentsOrParameters(ast::Node* node);
  void emitTypeAnnotation(ast::Node* node);
  void emitInitializer(ast::Node* node, int32_t equalTokenPos, ast::Node* contextNode);
  void emitParameters(ast::Node* parentNode, ast::NodeList* parameters);
  void emitParametersForIndexSignature(ast::Node* parentNode, ast::NodeList* parameters);
  void emitSignature(ast::Node* node);
  void emitFunctionBodyNode(ast::Node* node);

  // Type Members
  void emitPropertySignature(ast::Node* node);
  void emitMethodSignature(ast::Node* node);
  void emitAccessorDeclaration(ast::Kind token, ast::Node* node);
  void emitCallSignature(ast::Node* node);
  void emitConstructSignature(ast::Node* node);
  void emitIndexSignature(ast::Node* node);
  void emitTypeElement(ast::Node* node);

  // Types
  void emitKeywordTypeNode(ast::Node* node);
  void emitTypePredicateParameterName(ast::Node* node);
  void emitTypePredicate(ast::Node* node);
  void emitTypeArgument(ast::Node* node);
  void emitTypeArguments(ast::Node* parentNode, ast::NodeList* nodes);
  void emitDisplayTypeArguments(ast::Node* parentNode, ast::NodeList* nodes);
  void emitDisplayTypeArgument(ast::Node* node);
  void emitTypeReference(ast::Node* node);
  void emitReturnType(ast::Node* node);
  void emitFunctionType(ast::Node* node);
  void emitConstructorType(ast::Node* node);
  void emitTypeQuery(ast::Node* node);
  void emitTypeLiteral(ast::Node* node);
  void emitArrayType(ast::Node* node);
  void emitPostfixTypeOperand(ast::Node* operand, ast::Node* parent);
  void emitTupleElementType(ast::Node* node);
  void emitTupleType(ast::Node* node);
  void emitRestType(ast::Node* node);
  void emitOptionalType(ast::Node* node);
  void emitNamedTupleMember(ast::Node* node);
  void emitUnionTypeConstituent(ast::Node* node);
  void emitUnionType(ast::Node* node);
  void emitIntersectionTypeConstituent(ast::Node* node);
  void emitIntersectionType(ast::Node* node);
  void emitConditionalType(ast::Node* node);
  void emitInferTypeParameter(ast::Node* node);
  void emitInferType(ast::Node* node);
  void emitParenthesizedType(ast::Node* node);
  void emitThisType(ast::Node* node);
  void emitTypeOperator(ast::Node* node);
  void emitIndexedAccessType(ast::Node* node);
  void emitMappedTypeParameter(ast::Node* node);
  void emitMappedType(ast::Node* node);
  void emitLiteralType(ast::Node* node);
  void emitTemplateTypeSpan(ast::Node* node);
  void emitTemplateType(ast::Node* node);
  void emitImportTypeNodeAttributes(ast::Node* node);
  void emitImportTypeNode(ast::Node* node);
  void emitTypeNodeInExtends(ast::Node* node);
  void emitTypeNodeOutsideExtends(ast::Node* node);
  void emitTypeNodePreservingExtends(ast::Node* node, ast::TypePrecedence precedence);
  void emitTypeNode(ast::Node* node, ast::TypePrecedence precedence);

  // Binding patterns
  void emitObjectBindingPattern(ast::Node* node);
  void emitArrayBindingPattern(ast::Node* node);
  void emitBindingElement(ast::Node* node);

  void emitJSDocAllType(ast::Node* node);
  void emitJSDocNonNullableType(ast::Node* node);
  void emitJSDocNullableType(ast::Node* node);
  void emitJSDocOptionalType(ast::Node* node);
  void emitJSDocVariadicType(ast::Node* node);

  // Expressions
  void emitKeywordExpression(ast::Node* node);
  bool mayNeedDotDotForPropertyAccess(ast::Node* expression);
  void emitPropertyAccessExpression(ast::Node* node);
  void emitElementAccessExpression(ast::Node* node);
  void emitParenthesizedExpression(ast::Node* node);
  void emitPrefixUnaryExpression(ast::Node* node);
  void emitExpression(ast::Node* node, ast::OperatorPrecedence precedence);

  void emitNotEmittedTypeElement(ast::Node* node);
  void emitImportAttribute(ast::Node* node);

  // Lists
  void emitList(EmitFn emit, ast::Node* parentNode, ast::NodeList* children, ListFormat format);
  void emitListRange(EmitFn emit, ast::Node* parentNode, ast::NodeList* children, ListFormat format);
  bool hasTrailingComma(ast::Node* parentNode, ast::NodeList* children);
  void writeDelimiter(ListFormat format);
  void emitListItems(EmitFn emit, ast::Node* parentNode, std::span<ast::Node* const> children, ListFormat format,
                     bool hasTrailingComma, core::TextRange childrenTextRange);

  // Comments
  CommentState emitCommentsBeforeNode(ast::Node* node);
  void emitCommentsAfterNode(ast::Node* node, CommentState state);
  void emitLeadingSyntheticCommentsOfNode(ast::Node* node);
  void emitLeadingSynthesizedComment(const SynthesizedComment& comment);
  void emitTrailingSyntheticCommentsOfNode(ast::Node* node);
  void emitTrailingSynthesizedComment(const SynthesizedComment& comment);
  void writeSynthesizedComment(const SynthesizedComment& comment);
  void emitLeadingComments(int32_t pos);
  void emitTrailingComments(int32_t pos);
  void emitTrailingCommentsOfPosition(int32_t pos);

  CommentState enterNode(ast::Node* node);
  void exitNode(ast::Node* node, CommentState state);

  PrinterOptions options_;
  EmitContext* emitContext_;
  ast::SourceFile* currentSourceFile_ = nullptr;
  int32_t nextListElementPos_ = 0;
  EmitTextWriter* writer_ = nullptr;
  WriteKind writeKind_ = WriteKind::None;
  bool commentsDisabled_ = false;
  bool inExtends_ = false;  // whether we are emitting the `extends` clause of a ConditionalTypeNode or InferTypeNode
  std::string unported_;
};

}  // namespace tspp::printer
