// Port of tsc/internal/printer/printer.go. The parts ported so far print what the node builder makes; see
// printer.hpp.

#include "printer/printer.hpp"

#include "printer/semicolon_writer.hpp"

#include <algorithm>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "core/assert.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

namespace tspp::printer {

namespace {

std::string_view getOpeningBracket(ListFormat format) {
  switch (format & ListFormat::BracketsMask) {
    case ListFormat::Braces:
      return "{";
    case ListFormat::Parenthesis:
      return "(";
    case ListFormat::AngleBrackets:
      return "<";
    case ListFormat::SquareBrackets:
      return "[";
    default:
      core::fatal("Unexpected bracket");
  }
}

std::string_view getClosingBracket(ListFormat format) {
  switch (format & ListFormat::BracketsMask) {
    case ListFormat::Braces:
      return "}";
    case ListFormat::Parenthesis:
      return ")";
    case ListFormat::AngleBrackets:
      return ">";
    case ListFormat::SquareBrackets:
      return "]";
    default:
      core::fatal("Unexpected bracket");
  }
}

bool isArrayHole(ast::Node* node) {
  return ast::isOmittedExpression(node) || (ast::isBindingElement(node) && node->name() == nullptr);
}

}  // namespace

Printer::Printer(PrinterOptions options, EmitContext* emitContext)
    : options_(options), emitContext_(emitContext), commentsDisabled_(options.removeComments) {}

void Printer::markUnported(std::string_view what) {
  if (unported_.empty()) {
    unported_ = what;
  }
}

std::string Printer::getLiteralTextOfNode(ast::Node* node, ast::SourceFile* sourceFile, GetLiteralTextFlags flags) {
  // Go's text source nodes come from transforms tspp does not port.
  if (core::hasFlag(emitContext_->emitFlags(node), EmitFlags::NoAsciiEscaping)) {
    flags |= GetLiteralTextFlags::NeverAsciiEscape;
  }
  if (options_.target >= core::ScriptTarget::ES2021) {
    flags |= GetLiteralTextFlags::AllowNumericSeparator;
  }
  return getLiteralText(node, sourceFile != nullptr ? sourceFile : currentSourceFile_, flags);
}

// `node` must be one of Identifier | PrivateIdentifier | LiteralExpression | JsxNamespacedName
std::string Printer::getTextOfNode(ast::Node* node, bool includeTrivia) {
  bool canUseSourceFile = currentSourceFile_ != nullptr && node->parent != nullptr && !ast::nodeIsSynthesized(node);
  switch (node->kind) {
    case ast::Kind::Identifier:
    case ast::Kind::PrivateIdentifier:
    case ast::Kind::JsxNamespacedName:
      if (!canUseSourceFile || ast::getSourceFileOfNode(node) !=
                                   static_cast<ast::SourceFile*>(emitContext_->mostOriginal(currentSourceFile_))) {
        return std::string(node->text());
      }
      break;
    case ast::Kind::StringLiteral:
    case ast::Kind::NumericLiteral:
    case ast::Kind::BigIntLiteral:
    case ast::Kind::NoSubstitutionTemplateLiteral:
    case ast::Kind::TemplateHead:
    case ast::Kind::TemplateMiddle:
    case ast::Kind::TemplateTail:
      return getLiteralTextOfNode(node, nullptr /*sourceFile*/, GetLiteralTextFlags::None);
    default:
      core::fatal("unexpected node");
  }
  return scanner::getSourceTextOfNodeFromSourceFile(currentSourceFile_, node, includeTrivia);
}

//
// Low-level writing
//

void Printer::writeAs(std::string_view text, WriteKind writeKind) {
  switch (writeKind) {
    case WriteKind::None:
      writer_->write(text);
      break;
    case WriteKind::Parameter:
      writeParameter(text);
      break;
    case WriteKind::Keyword:
      writeKeyword(text);
      break;
    case WriteKind::Operator:
      writeOperator(text);
      break;
    case WriteKind::Property:
      writeProperty(text);
      break;
    case WriteKind::Punctuation:
      writePunctuation(text);
      break;
    case WriteKind::StringLiteral:
      writer_->writeStringLiteral(text);
      break;
    case WriteKind::Comment:
      writeComment(text);
      break;
    case WriteKind::Literal:
      writeLiteral(text);
      break;
  }
}

void Printer::write(std::string_view text) { writeAs(text, writeKind_); }

void Printer::writeSymbol(std::string_view text, ast::Symbol* optSymbol) {
  if (optSymbol == nullptr) {
    write(text);
  } else {
    writer_->writeSymbol(text, optSymbol);
  }
}

void Printer::writeLiteral(std::string_view text) { writer_->writeLiteral(text); }

void Printer::writePunctuation(std::string_view text) { writer_->writePunctuation(text); }

void Printer::writeOperator(std::string_view text) { writer_->writeOperator(text); }

void Printer::writeKeyword(std::string_view text) { writer_->writeKeyword(text); }

void Printer::writeProperty(std::string_view text) { writer_->writeProperty(text); }

void Printer::writeParameter(std::string_view text) { writer_->writeParameter(text); }

void Printer::writeComment(std::string_view text) { writer_->writeComment(text); }

void Printer::writeSpace() { writer_->writeSpace(" "); }

void Printer::writeLine() { writer_->writeLine(); }

void Printer::writeLineRepeat(int count) {
  for (int i = 0; i < count; ++i) {
    writeLine();
  }
}

void Printer::writeTrailingSemicolon() { writer_->writeTrailingSemicolon(";"); }

void Printer::increaseIndent() { writer_->increaseIndent(); }

void Printer::decreaseIndent() { writer_->decreaseIndent(); }

void Printer::increaseIndentIf(bool indentRequested) {
  if (indentRequested) {
    increaseIndent();
  }
}

void Printer::decreaseIndentIf(bool indentRequested) {
  if (indentRequested) {
    decreaseIndent();
  }
}

int Printer::getLinesBetweenNodes(ast::Node* parent, ast::Node* node1, ast::Node* node2) {
  if (shouldElideIndentation(parent)) {
    return 0;
  }
  parent = skipSynthesizedParentheses(parent);
  node1 = skipSynthesizedParentheses(node1);
  node2 = skipSynthesizedParentheses(node2);
  // Always use a newline for synthesized code if the synthesizer desires it.
  if (shouldEmitOnNewLine(node2, ListFormat::None)) {
    return 1;
  }
  if (currentSourceFile_ != nullptr && !ast::nodeIsSynthesized(parent) && !ast::nodeIsSynthesized(node1) &&
      !ast::nodeIsSynthesized(node2)) {
    return rangeEndIsOnSameLineAsRangeStart(node1->loc, node2->loc, currentSourceFile_) ? 0 : 1;
  }
  return 0;
}

int Printer::getLeadingLineTerminatorCount(ast::Node* parentNode, ast::Node* firstChild, ListFormat format) {
  if (core::hasFlag(format, ListFormat::PreserveLines)) {
    if (core::hasFlag(format, ListFormat::PreferNewLine)) {
      return 1;
    }
    if (firstChild == nullptr) {
      return parentNode == nullptr ||
                     (currentSourceFile_ != nullptr && rangeIsOnSingleLine(parentNode->loc, currentSourceFile_))
                 ? 0
                 : 1;
    }
    if (nextListElementPos_ > 0 && firstChild->pos() == nextListElementPos_) {
      // If this child starts at the beginning of a list item in a parent list, its leading line terminators have
      // already been written as the separating line terminators of the parent list.
      return 0;
    }
    if (firstChild->kind == ast::Kind::JsxText) {
      // JsxText will be written with its leading whitespace, so don't add more manually.
      return 0;
    }
    if (currentSourceFile_ != nullptr && parentNode != nullptr && parentNode->pos() >= 0 &&
        !ast::nodeIsSynthesized(firstChild) && firstChild->parent == nullptr) {
      return rangeStartPositionsAreOnSameLine(parentNode->loc, firstChild->loc, currentSourceFile_) ? 0 : 1;
    }
    if (shouldEmitOnNewLine(firstChild, format)) {
      return 1;
    }
  }
  return core::hasFlag(format, ListFormat::MultiLine) ? 1 : 0;
}

int Printer::getSeparatingLineTerminatorCount(ast::Node* previousNode, ast::Node* nextNode, ListFormat format) {
  if (core::hasFlag(format, ListFormat::PreserveLines)) {
    if (previousNode == nullptr || nextNode == nullptr) {
      return 0;
    }
    if (nextNode->kind == ast::Kind::JsxText) {
      // JsxText will be written with its leading whitespace, so don't add more manually.
      return 0;
    }
    if (currentSourceFile_ != nullptr && !ast::nodeIsSynthesized(previousNode) && !ast::nodeIsSynthesized(nextNode)) {
      if (originalNodesHaveSameParent(*emitContext_, previousNode, nextNode)) {
        // Nodes on separate lines within the same parent keep a single line terminator.
        return rangeEndIsOnSameLineAsRangeStart(previousNode->loc, nextNode->loc, currentSourceFile_) ? 0 : 1;
      }
      // If the two nodes are not comparable, add a line terminator based on the format that can indicate whether new
      // lines are preferred or not.
      return core::hasFlag(format, ListFormat::PreferNewLine) ? 1 : 0;
    }
    if (shouldEmitOnNewLine(previousNode, format) || shouldEmitOnNewLine(nextNode, format)) {
      return 1;
    }
  } else if (shouldEmitOnNewLine(nextNode, ListFormat::None)) {
    return 1;
  }
  return core::hasFlag(format, ListFormat::MultiLine) ? 1 : 0;
}

int Printer::getClosingLineTerminatorCount(ast::Node* parentNode, ast::Node* lastChild, ListFormat format,
                                           core::TextRange /*childrenTextRange*/) {
  if (core::hasFlag(format, ListFormat::PreserveLines)) {
    if (core::hasFlag(format, ListFormat::PreferNewLine)) {
      return 1;
    }
    if (lastChild == nullptr) {
      return parentNode == nullptr ||
                     (currentSourceFile_ != nullptr && rangeIsOnSingleLine(parentNode->loc, currentSourceFile_))
                 ? 0
                 : 1;
    }
    if (currentSourceFile_ != nullptr && parentNode != nullptr && parentNode->pos() >= 0 &&
        !ast::nodeIsSynthesized(lastChild) && (lastChild->parent == nullptr || lastChild->parent == parentNode)) {
      return rangeEndPositionsAreOnSameLine(parentNode->loc, lastChild->loc, currentSourceFile_) ? 0 : 1;
    }
    if (shouldEmitOnNewLine(lastChild, format)) {
      return 1;
    }
  }
  if (core::hasFlag(format, ListFormat::MultiLine) && !core::hasFlag(format, ListFormat::NoTrailingNewLine)) {
    return 1;
  }
  return 0;
}

bool Printer::shouldEmitComments(ast::Node* node) { return !commentsDisabled_ && !ast::isSourceFile(node); }

bool Printer::shouldEmitIndented(ast::Node* node) {
  return core::hasFlag(emitContext_->emitFlags(node), EmitFlags::Indented);
}

bool Printer::shouldElideIndentation(ast::Node* node) {
  return core::hasFlag(emitContext_->emitFlags(node), EmitFlags::NoIndentation);
}

bool Printer::shouldEmitOnSingleLine(ast::Node* node) {
  return core::hasFlag(emitContext_->emitFlags(node), EmitFlags::SingleLine);
}

bool Printer::shouldEmitOnMultipleLines(ast::Node* node) {
  return core::hasFlag(emitContext_->emitFlags(node), EmitFlags::MultiLine);
}

bool Printer::shouldEmitOnNewLine(ast::Node* node, ListFormat format) {
  if (core::hasFlag(emitContext_->emitFlags(node), EmitFlags::StartOnNewLine)) {
    return true;
  }
  return core::hasFlag(format, ListFormat::PreferNewLine);
}

bool Printer::shouldEmitLeadingComments(ast::Node* node) {
  return !core::hasFlag(emitContext_->emitFlags(node), EmitFlags::NoLeadingComments);
}

bool Printer::shouldEmitTrailingComments(ast::Node* node) {
  return !core::hasFlag(emitContext_->emitFlags(node), EmitFlags::NoTrailingComments);
}

//
// Tokens/Keywords
//

int32_t Printer::writeTokenText(ast::Kind token, WriteKind writeKind, int32_t pos) {
  std::string_view tokenString = scanner::tokenToString(token);
  writeAs(tokenString, writeKind);
  if (pos < 0) {
    return pos;
  }
  return pos + static_cast<int32_t>(tokenString.size());
}

// Go also emits comments and source maps around the token; tspp's printer writes neither for tokens.
int32_t Printer::emitToken(ast::Kind token, int32_t pos, WriteKind writeKind, ast::Node* /*contextNode*/) {
  if (!commentsDisabled_ && currentSourceFile_ != nullptr && pos >= 0) {
    markUnported("printer:tokenComments");
  }
  return writeTokenText(token, writeKind, pos);
}

void Printer::emitKeywordNode(ast::Node* node) {
  if (node == nullptr) {
    return;
  }
  CommentState state = enterNode(node);
  writeTokenText(node->kind, WriteKind::Keyword, node->pos());
  exitNode(node, state);
}

void Printer::emitPunctuationNode(ast::Node* node) {
  if (node == nullptr) {
    return;
  }
  CommentState state = enterNode(node);
  writeTokenText(node->kind, WriteKind::Punctuation, node->pos());
  exitNode(node, state);
}

void Printer::emitTokenNode(ast::Node* node) {
  if (node == nullptr) {
    return;
  }
  if (ast::isKeywordKind(node->kind)) {
    emitKeywordNode(node);
  } else if (ast::isPunctuationKind(node->kind)) {
    emitPunctuationNode(node);
  } else {
    core::fatal("unexpected TokenNode");
  }
}

//
// Literals
//

void Printer::emitLiteral(ast::Node* node, GetLiteralTextFlags flags) {
  // Add NeverAsciiEscape flag if the printer option is set
  if (options_.neverAsciiEscape) {
    flags |= GetLiteralTextFlags::NeverAsciiEscape;
  }
  std::string text = getLiteralTextOfNode(node, nullptr /*sourceFile*/, flags);
  // Quick info expects all literals to be called with writeStringLiteral, as there's no specific type for
  // numberLiterals
  writer_->writeStringLiteral(text);
}

void Printer::emitNumericLiteral(ast::Node* node) {
  CommentState state = enterNode(node);
  emitLiteral(node, GetLiteralTextFlags::None);
  exitNode(node, state);
}

void Printer::emitBigIntLiteral(ast::Node* node) {
  CommentState state = enterNode(node);
  emitLiteral(node, GetLiteralTextFlags::None);
  exitNode(node, state);
}

void Printer::emitStringLiteral(ast::Node* node) {
  CommentState state = enterNode(node);
  emitLiteral(node, GetLiteralTextFlags::None);
  exitNode(node, state);
}

void Printer::emitNoSubstitutionTemplateLiteral(ast::Node* node) {
  CommentState state = enterNode(node);
  emitLiteral(node, GetLiteralTextFlags::None);
  exitNode(node, state);
}

//
// Pseudo-literals
//

void Printer::emitTemplateHead(ast::Node* node) {
  CommentState state = enterNode(node);
  emitLiteral(node, GetLiteralTextFlags::None);
  exitNode(node, state);
}

void Printer::emitTemplateMiddle(ast::Node* node) {
  CommentState state = enterNode(node);
  emitLiteral(node, GetLiteralTextFlags::None);
  exitNode(node, state);
}

void Printer::emitTemplateTail(ast::Node* node) {
  CommentState state = enterNode(node);
  emitLiteral(node, GetLiteralTextFlags::None);
  exitNode(node, state);
}

void Printer::emitTemplateMiddleTail(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::TemplateMiddle:
      emitTemplateMiddle(node);
      break;
    case ast::Kind::TemplateTail:
      emitTemplateTail(node);
      break;
    default:
      break;
  }
}

//
// Names
//

// Go writes the identifier's symbol for the language service; tspp's writers ignore it.
void Printer::emitIdentifierText(ast::Node* node) {
  std::string text = getTextOfNode(node, false /*includeTrivia*/);
  write(text);
  emitDisplayTypeArguments(node, emitContext_->displayTypeArguments(node));
}

void Printer::emitIdentifierName(ast::Node* node) {
  CommentState state = enterNode(node);
  emitIdentifierText(node);
  exitNode(node, state);
}

// Go substitutes emit helper names, which the node builder never writes.
void Printer::emitIdentifierReference(ast::Node* node) {
  CommentState state = enterNode(node);
  emitIdentifierText(node);
  exitNode(node, state);
}

void Printer::emitBindingIdentifier(ast::Node* node) {
  CommentState state = enterNode(node);
  emitIdentifierText(node);
  exitNode(node, state);
}

void Printer::emitPrivateIdentifier(ast::Node* node) {
  CommentState state = enterNode(node);
  write(getTextOfNode(node, false /*includeTrivia*/));
  exitNode(node, state);
}

void Printer::emitQualifiedName(ast::Node* node) {
  CommentState state = enterNode(node);
  emitEntityName(node->asQualifiedName()->left);
  writePunctuation(".");
  emitMemberName(node->asQualifiedName()->right);
  exitNode(node, state);
}

void Printer::emitComputedPropertyName(ast::Node* node) {
  CommentState state = enterNode(node);
  writePunctuation("[");
  emitExpression(node->expression(), ast::OperatorPrecedence::DisallowComma);
  writePunctuation("]");
  exitNode(node, state);
}

void Printer::emitEntityName(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::Identifier:
      emitIdentifierReference(node);
      break;
    case ast::Kind::QualifiedName:
      emitQualifiedName(node);
      break;
    default:
      core::fatal("unexpected EntityName");
  }
}

void Printer::emitBindingName(ast::Node* node) {
  if (node == nullptr) {
    return;
  }
  switch (node->kind) {
    case ast::Kind::Identifier:
      emitBindingIdentifier(node);
      break;
    case ast::Kind::ObjectBindingPattern:
      emitObjectBindingPattern(node);
      break;
    case ast::Kind::ArrayBindingPattern:
      emitArrayBindingPattern(node);
      break;
    default:
      core::fatal("unexpected BindingName");
  }
}

void Printer::emitPropertyName(ast::Node* node) {
  if (node == nullptr) {
    return;
  }
  WriteKind savedWriteKind = writeKind_;
  writeKind_ = WriteKind::Property;
  switch (node->kind) {
    case ast::Kind::Identifier:
      emitIdentifierName(node);
      break;
    case ast::Kind::PrivateIdentifier:
      emitPrivateIdentifier(node);
      break;
    case ast::Kind::StringLiteral:
      emitStringLiteral(node);
      break;
    case ast::Kind::NoSubstitutionTemplateLiteral:
      emitNoSubstitutionTemplateLiteral(node);
      break;
    case ast::Kind::NumericLiteral:
      emitNumericLiteral(node);
      break;
    case ast::Kind::BigIntLiteral:
      emitBigIntLiteral(node);
      break;
    case ast::Kind::ComputedPropertyName:
      emitComputedPropertyName(node);
      break;
    default:
      core::fatal("unexpected PropertyName");
  }
  writeKind_ = savedWriteKind;
}

void Printer::emitMemberName(ast::Node* node) {
  if (node == nullptr) {
    return;
  }
  switch (node->kind) {
    case ast::Kind::Identifier:
      emitIdentifierName(node);
      break;
    case ast::Kind::PrivateIdentifier:
      emitPrivateIdentifier(node);
      break;
    default:
      core::fatal("unexpected MemberName");
  }
}

void Printer::emitImportAttributeName(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::Identifier:
      emitIdentifierName(node);
      break;
    case ast::Kind::StringLiteral:
      emitStringLiteral(node);
      break;
    default:
      core::fatal("unexpected ImportAttributeName");
  }
}

//
// Signature elements
//

// Go also prints decorators, which the node builder never writes.
int32_t Printer::emitModifierList(ast::Node* parentNode, ast::ModifierList* modifiers, bool /*allowDecorators*/) {
  if (modifiers == nullptr || modifiers->nodes.empty()) {
    return parentNode->pos();
  }
  if (std::ranges::all_of(modifiers->nodes, [](ast::Node* n) { return ast::isModifier(n); })) {
    // if all modifier-likes are `Modifier`, simply emit the list as modifiers.
    emitList(&Printer::emitKeywordNode, parentNode, modifiers, ListFormat::Modifiers);
  } else {
    markUnported("printer:decorators");
  }
  return greatestEnd(parentNode->pos(), modifiers->nodes.back());
}

void Printer::emitTypeParameter(ast::Node* node) {
  CommentState state = enterNode(node);
  emitModifierList(node, node->modifiers(), false /*allowDecorators*/);
  emitBindingIdentifier(node->name());
  auto* tp = node->asTypeParameterDeclaration();
  if (tp->constraint != nullptr) {
    writeSpace();
    writeKeyword("extends");
    writeSpace();
    emitTypeNodeOutsideExtends(tp->constraint);
  }
  if (tp->defaultType != nullptr) {
    writeSpace();
    writeOperator("=");
    writeSpace();
    emitTypeNodeOutsideExtends(tp->defaultType);
  }
  exitNode(node, state);
}

void Printer::emitParameterName(ast::Node* node) {
  WriteKind savedWriteKind = writeKind_;
  writeKind_ = WriteKind::Parameter;
  emitBindingName(node);
  writeKind_ = savedWriteKind;
}

void Printer::emitParameter(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* p = node->asParameterDeclaration();
  emitModifierList(node, node->modifiers(), true /*allowDecorators*/);
  emitTokenNode(p->dotDotDotToken);
  emitParameterName(node->name());
  emitTokenNode(p->questionToken);
  emitTypeAnnotation(p->type);
  // The comment position has to fallback to any present node within the parameter declaration because as it turns
  // out, the parser can make parameter declarations with _just_ an initializer.
  emitInitializer(p->initializer, greatestEnd(node->pos(), p->type, p->questionToken, node->name(), node->modifiers()),
                  node);
  exitNode(node, state);
}

void Printer::emitTypeParameters(ast::Node* parentNode, ast::NodeList* nodes) {
  if (nodes == nullptr) {
    return;
  }
  // TODO: preserve trailing comma after Strada migration
  emitList(&Printer::emitTypeParameter, parentNode, nodes,
           ListFormat::TypeParameters |
               (ast::isArrowFunction(parentNode) ? ListFormat::AllowTrailingComma : ListFormat::None));
}

void Printer::emitSignatureTypeArgumentsOrParameters(ast::Node* node) {
  if (ast::NodeList* arguments = emitContext_->displayTypeArguments(node); arguments != nullptr) {
    emitDisplayTypeArguments(node, arguments);
  } else {
    emitTypeParameters(node, node->functionLikeData()->typeParameters);
  }
}

void Printer::emitTypeAnnotation(ast::Node* node) {
  if (node == nullptr) {
    return;
  }
  writePunctuation(":");
  writeSpace();
  emitTypeNodeOutsideExtends(node);
}

void Printer::emitInitializer(ast::Node* node, int32_t equalTokenPos, ast::Node* contextNode) {
  if (node == nullptr) {
    return;
  }
  writeSpace();
  emitToken(ast::Kind::EqualsToken, equalTokenPos, WriteKind::Operator, contextNode);
  writeSpace();
  emitExpression(node, ast::OperatorPrecedence::DisallowComma);
}

// Go generates names for the parameters first; the node builder writes no generated names.
void Printer::emitParameters(ast::Node* parentNode, ast::NodeList* parameters) {
  // TODO: preserve trailing comma after Strada migration
  emitList(&Printer::emitParameter, parentNode, parameters, ListFormat::Parameters);
}

void Printer::emitParametersForIndexSignature(ast::Node* parentNode, ast::NodeList* parameters) {
  emitList(&Printer::emitParameter, parentNode, parameters, ListFormat::IndexSignatureParameters);
}

void Printer::emitSignature(ast::Node* node) {
  ast::FunctionLikeBase* n = node->functionLikeData();
  emitSignatureTypeArgumentsOrParameters(node);
  emitParameters(node, n->parameters);
  emitTypeAnnotation(n->type);
}

// Go prints a function body, which the node builder never writes.
void Printer::emitFunctionBodyNode(ast::Node* node) {
  if (node == nullptr) {
    writeTrailingSemicolon();
    return;
  }
  markUnported("printer:functionBody");
}

//
// Type Members
//

void Printer::emitPropertySignature(ast::Node* node) {
  CommentState state = enterNode(node);
  emitModifierList(node, node->modifiers(), false /*allowDecorators*/);
  emitPropertyName(node->name());
  emitTokenNode(node->postfixToken());
  emitTypeAnnotation(node->type());
  writeTrailingSemicolon();
  exitNode(node, state);
}

// Go pushes a name generation scope around the signature; the node builder writes no generated names.
void Printer::emitMethodSignature(ast::Node* node) {
  CommentState state = enterNode(node);
  emitModifierList(node, node->modifiers(), false /*allowDecorators*/);
  emitPropertyName(node->name());
  emitTokenNode(node->postfixToken());
  bool indented = shouldEmitIndented(node);
  increaseIndentIf(indented);
  emitSignature(node);
  writeTrailingSemicolon();
  decreaseIndentIf(indented);
  exitNode(node, state);
}

void Printer::emitAccessorDeclaration(ast::Kind token, ast::Node* node) {
  CommentState state = enterNode(node);
  int32_t pos = emitModifierList(node, node->modifiers(), true /*allowDecorators*/);
  emitToken(token, pos, WriteKind::Keyword, node);
  writeSpace();
  emitPropertyName(node->name());
  bool indented = shouldEmitIndented(node);
  increaseIndentIf(indented);
  emitSignature(node);
  emitFunctionBodyNode(node->body());
  decreaseIndentIf(indented);
  exitNode(node, state);
}

void Printer::emitCallSignature(ast::Node* node) {
  CommentState state = enterNode(node);
  bool indented = shouldEmitIndented(node);
  increaseIndentIf(indented);
  emitSignature(node);
  writeTrailingSemicolon();
  decreaseIndentIf(indented);
  exitNode(node, state);
}

void Printer::emitConstructSignature(ast::Node* node) {
  CommentState state = enterNode(node);
  writeKeyword("new");
  writeSpace();
  bool indented = shouldEmitIndented(node);
  increaseIndentIf(indented);
  emitSignature(node);
  writeTrailingSemicolon();
  decreaseIndentIf(indented);
  exitNode(node, state);
}

void Printer::emitIndexSignature(ast::Node* node) {
  CommentState state = enterNode(node);
  emitModifierList(node, node->modifiers(), false /*allowDecorators*/);
  bool indented = shouldEmitIndented(node);
  increaseIndentIf(indented);
  emitParametersForIndexSignature(node, node->parameterList());
  emitTypeAnnotation(node->type());
  writeTrailingSemicolon();
  decreaseIndentIf(indented);
  exitNode(node, state);
}

void Printer::emitTypeElement(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::PropertySignature:
      emitPropertySignature(node);
      break;
    case ast::Kind::MethodSignature:
      emitMethodSignature(node);
      break;
    case ast::Kind::CallSignature:
      emitCallSignature(node);
      break;
    case ast::Kind::ConstructSignature:
      emitConstructSignature(node);
      break;
    case ast::Kind::GetAccessor:
      emitAccessorDeclaration(ast::Kind::GetKeyword, node);
      break;
    case ast::Kind::SetAccessor:
      emitAccessorDeclaration(ast::Kind::SetKeyword, node);
      break;
    case ast::Kind::IndexSignature:
      emitIndexSignature(node);
      break;
    case ast::Kind::NotEmittedTypeElement:
      emitNotEmittedTypeElement(node);
      break;
    default:
      core::fatal("unexpected TypeElement");
  }
}

//
// Types
//

void Printer::emitKeywordTypeNode(ast::Node* node) { emitKeywordNode(node); }

void Printer::emitTypePredicateParameterName(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::Identifier:
      emitIdentifierReference(node);
      break;
    case ast::Kind::ThisType:
      emitThisType(node);
      break;
    default:
      core::fatal("unexpected TypePredicateParameterName");
  }
}

void Printer::emitTypePredicate(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* predicate = node->asTypePredicateNode();
  if (predicate->assertsModifier != nullptr) {
    emitTokenNode(predicate->assertsModifier);
    writeSpace();
  }
  emitTypePredicateParameterName(predicate->parameterName);
  if (predicate->type != nullptr) {
    writeSpace();
    writeKeyword("is");
    writeSpace();
    emitTypeNodeOutsideExtends(predicate->type);
  }
  exitNode(node, state);
}

void Printer::emitTypeArgument(ast::Node* node) { emitTypeNodeOutsideExtends(node); }

void Printer::emitTypeArguments(ast::Node* parentNode, ast::NodeList* nodes) {
  if (nodes == nullptr) {
    return;
  }
  // TODO: preserve trailing comma after Strada migration
  emitList(&Printer::emitTypeArgument, parentNode, nodes, ListFormat::TypeArguments);
}

// emitDisplayTypeArguments prints type arguments recorded for display. They can include type parameter declarations.
void Printer::emitDisplayTypeArguments(ast::Node* parentNode, ast::NodeList* nodes) {
  if (nodes == nullptr) {
    return;
  }
  emitList(&Printer::emitDisplayTypeArgument, parentNode, nodes, ListFormat::TypeArguments);
}

void Printer::emitDisplayTypeArgument(ast::Node* node) {
  if (ast::isTypeParameterDeclaration(node)) {
    emitTypeParameter(node);
  } else {
    emitTypeArgument(node);
  }
}

void Printer::emitTypeReference(ast::Node* node) {
  CommentState state = enterNode(node);
  emitEntityName(node->asTypeReferenceNode()->typeName);
  emitTypeArguments(node, node->typeArgumentList());
  exitNode(node, state);
}

// Emits the return type of a FunctionTypeNode or ConstructorTypeNode, including the arrow (`=>`)
void Printer::emitReturnType(ast::Node* node) {
  if (node == nullptr) {
    return;
  }
  writePunctuation("=>");
  writeSpace();
  if (inExtends_ && node->kind == ast::Kind::InferType &&
      node->asInferTypeNode()->typeParameter->asTypeParameterDeclaration()->constraint != nullptr) {
    // if the parent FunctionTypeNode or ConstructorTypeNode is in the `extends` clause of a ConditionalTypeNode, we
    // must parenthesize `infer ... extends ...` so as not to result in an ambiguous parse.
    emitTypeNodePreservingExtends(node, ast::TypePrecedence::Highest);
  } else {
    emitTypeNodePreservingExtends(node, ast::TypePrecedence::Lowest);
  }
}

void Printer::emitFunctionType(ast::Node* node) {
  CommentState state = enterNode(node);
  bool indented = shouldEmitIndented(node);
  increaseIndentIf(indented);
  emitSignatureTypeArgumentsOrParameters(node);
  emitParameters(node, node->parameterList());
  writeSpace();
  emitReturnType(node->type());
  decreaseIndentIf(indented);
  exitNode(node, state);
}

void Printer::emitConstructorType(ast::Node* node) {
  CommentState state = enterNode(node);
  emitModifierList(node, node->modifiers(), false /*allowDecorators*/);
  writeKeyword("new");
  writeSpace();
  bool indented = shouldEmitIndented(node);
  increaseIndentIf(indented);
  emitSignatureTypeArgumentsOrParameters(node);
  emitParameters(node, node->parameterList());
  writeSpace();
  emitReturnType(node->type());
  decreaseIndentIf(indented);
  exitNode(node, state);
}

void Printer::emitTypeQuery(ast::Node* node) {
  CommentState state = enterNode(node);
  writeKeyword("typeof");
  writeSpace();
  emitEntityName(node->asTypeQueryNode()->exprName);
  emitTypeArguments(node, node->typeArgumentList());
  exitNode(node, state);
}

void Printer::emitTypeLiteral(ast::Node* node) {
  CommentState state = enterNode(node);
  writePunctuation("{");
  ListFormat flags =
      shouldEmitOnSingleLine(node) ? ListFormat::SingleLineTypeLiteralMembers : ListFormat::MultiLineTypeLiteralMembers;
  emitList(&Printer::emitTypeElement, node, node->asTypeLiteralNode()->members, flags | ListFormat::NoSpaceIfEmpty);
  writePunctuation("}");
  exitNode(node, state);
}

void Printer::emitArrayType(ast::Node* node) {
  CommentState state = enterNode(node);
  emitPostfixTypeOperand(node->asArrayTypeNode()->elementType, node);
  writePunctuation("[");
  writePunctuation("]");
  exitNode(node, state);
}

// emitPostfixTypeOperand emits the operand of a postfix type (ArrayType, IndexedAccessType, OptionalType). It is
// equivalent to `emitTypeNode(operand, TypePrecedencePostfix)` except that it preserves a parsed `typeof X` operand
// without adding parentheses.
void Printer::emitPostfixTypeOperand(ast::Node* operand, ast::Node* parent) {
  if (!core::hasFlag(parent->flags, ast::NodeFlags::Synthesized) && operand->kind == ast::Kind::TypeQuery) {
    emitTypeNode(operand, ast::TypePrecedence::TypeOperator);
    return;
  }
  emitTypeNode(operand, ast::TypePrecedence::Postfix);
}

void Printer::emitTupleElementType(ast::Node* node) { emitTypeNodeOutsideExtends(node); }

void Printer::emitTupleType(ast::Node* node) {
  CommentState state = enterNode(node);
  emitToken(ast::Kind::OpenBracketToken, node->pos(), WriteKind::Punctuation, node);
  ListFormat flags =
      shouldEmitOnSingleLine(node) ? ListFormat::SingleLineTupleTypeElements : ListFormat::MultiLineTupleTypeElements;
  ast::NodeList* elements = node->asTupleTypeNode()->elements;
  emitList(&Printer::emitTupleElementType, node, elements, flags | ListFormat::NoSpaceIfEmpty);
  emitToken(ast::Kind::CloseBracketToken, elements->loc.end(), WriteKind::Punctuation, node);
  exitNode(node, state);
}

void Printer::emitRestType(ast::Node* node) {
  CommentState state = enterNode(node);
  writePunctuation("...");
  emitTypeNodeOutsideExtends(node->asRestTypeNode()->type);
  exitNode(node, state);
}

void Printer::emitOptionalType(ast::Node* node) {
  CommentState state = enterNode(node);
  emitPostfixTypeOperand(node->asOptionalTypeNode()->type, node);
  writePunctuation("?");
  exitNode(node, state);
}

void Printer::emitNamedTupleMember(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* member = node->asNamedTupleMember();
  emitPunctuationNode(member->dotDotDotToken);
  emitIdentifierName(node->name());
  emitPunctuationNode(member->questionToken);
  emitToken(ast::Kind::ColonToken, greatestEnd(node->name()->end(), member->questionToken), WriteKind::Punctuation,
            node);
  writeSpace();
  emitTypeNodeOutsideExtends(member->type);
  exitNode(node, state);
}

void Printer::emitUnionTypeConstituent(ast::Node* node) { emitTypeNode(node, ast::TypePrecedence::TypeOperator); }

void Printer::emitUnionType(ast::Node* node) {
  CommentState state = enterNode(node);
  emitList(&Printer::emitUnionTypeConstituent, node, node->asUnionTypeNode()->types, ListFormat::UnionTypeConstituents);
  exitNode(node, state);
}

void Printer::emitIntersectionTypeConstituent(ast::Node* node) {
  emitTypeNode(node, ast::TypePrecedence::TypeOperator);
}

void Printer::emitIntersectionType(ast::Node* node) {
  CommentState state = enterNode(node);
  emitList(&Printer::emitIntersectionTypeConstituent, node, node->asIntersectionTypeNode()->types,
           ListFormat::IntersectionTypeConstituents);
  exitNode(node, state);
}

void Printer::emitConditionalType(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* conditional = node->asConditionalTypeNode();
  emitTypeNode(conditional->checkType, ast::TypePrecedence::Union);
  writeSpace();
  writeKeyword("extends");
  writeSpace();
  emitTypeNodeInExtends(conditional->extendsType);
  writeSpace();
  writePunctuation("?");
  writeSpace();
  emitTypeNodeOutsideExtends(conditional->trueType);
  writeSpace();
  writePunctuation(":");
  writeSpace();
  emitTypeNodeOutsideExtends(conditional->falseType);
  exitNode(node, state);
}

void Printer::emitInferTypeParameter(ast::Node* node) {
  CommentState state = enterNode(node);
  emitBindingIdentifier(node->name());
  if (ast::Node* constraint = node->asTypeParameterDeclaration()->constraint; constraint != nullptr) {
    writeSpace();
    writeKeyword("extends");
    writeSpace();
    emitTypeNodeInExtends(constraint);
  }
  exitNode(node, state);
}

void Printer::emitInferType(ast::Node* node) {
  CommentState state = enterNode(node);
  writeKeyword("infer");
  writeSpace();
  emitInferTypeParameter(node->asInferTypeNode()->typeParameter);
  exitNode(node, state);
}

void Printer::emitParenthesizedType(ast::Node* node) {
  CommentState state = enterNode(node);
  writePunctuation("(");
  emitTypeNodeOutsideExtends(node->asParenthesizedTypeNode()->type);
  writePunctuation(")");
  exitNode(node, state);
}

void Printer::emitThisType(ast::Node* node) {
  CommentState state = enterNode(node);
  writeKeyword("this");
  exitNode(node, state);
}

void Printer::emitTypeOperator(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* op = node->asTypeOperatorNode();
  emitToken(op->operator_, node->pos(), WriteKind::Keyword, node);
  writeSpace();
  emitTypeNode(op->type, op->operator_ == ast::Kind::ReadonlyKeyword ? ast::TypePrecedence::Postfix
                                                                     : ast::TypePrecedence::TypeOperator);
  exitNode(node, state);
}

void Printer::emitIndexedAccessType(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* access = node->asIndexedAccessTypeNode();
  emitPostfixTypeOperand(access->objectType, node);
  writePunctuation("[");
  emitTypeNodeOutsideExtends(access->indexType);
  writePunctuation("]");
  exitNode(node, state);
}

void Printer::emitMappedTypeParameter(ast::Node* node) {
  CommentState state = enterNode(node);
  emitBindingIdentifier(node->name());
  writeSpace();
  writeKeyword("in");
  writeSpace();
  emitTypeNodeOutsideExtends(node->asTypeParameterDeclaration()->constraint);
  exitNode(node, state);
}

void Printer::emitMappedType(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* mapped = node->asMappedTypeNode();
  bool singleLine = shouldEmitOnSingleLine(node);
  writePunctuation("{");
  if (singleLine) {
    writeSpace();
  } else {
    writeLine();
    increaseIndent();
  }
  if (mapped->readonlyToken != nullptr) {
    emitTokenNode(mapped->readonlyToken);
    if (mapped->readonlyToken->kind != ast::Kind::ReadonlyKeyword) {
      writeKeyword("readonly");
    }
    writeSpace();
  }
  writePunctuation("[");
  emitMappedTypeParameter(mapped->typeParameter);
  if (mapped->nameType != nullptr) {
    writeSpace();
    writeKeyword("as");
    writeSpace();
    emitTypeNodeOutsideExtends(mapped->nameType);
  }
  writePunctuation("]");
  if (mapped->questionToken != nullptr) {
    emitPunctuationNode(mapped->questionToken);
    if (mapped->questionToken->kind != ast::Kind::QuestionToken) {
      writePunctuation("?");
    }
  }
  if (mapped->type != nullptr) {
    writePunctuation(":");
    writeSpace();
    emitTypeNodeOutsideExtends(mapped->type);
  }
  writeTrailingSemicolon();
  if (mapped->members != nullptr && !mapped->members->nodes.empty()) {
    if (singleLine) {
      writeSpace();
    } else {
      writeLine();
    }
    emitList(&Printer::emitTypeElement, node, mapped->members, ListFormat::PreserveLines);
  }
  if (singleLine) {
    writeSpace();
  } else {
    writeLine();
    decreaseIndent();
  }
  writePunctuation("}");
  exitNode(node, state);
}

void Printer::emitLiteralType(ast::Node* node) {
  CommentState state = enterNode(node);
  emitExpression(node->asLiteralTypeNode()->literal, ast::OperatorPrecedence::Comma);
  exitNode(node, state);
}

void Printer::emitTemplateTypeSpan(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* span = node->asTemplateLiteralTypeSpan();
  emitTypeNodeOutsideExtends(span->type);
  emitTemplateMiddleTail(span->literal);
  exitNode(node, state);
}

void Printer::emitTemplateType(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* templ = node->asTemplateLiteralTypeNode();
  emitTemplateHead(templ->head);
  emitList(&Printer::emitTemplateTypeSpan, node, templ->templateSpans, ListFormat::TemplateExpressionSpans);
  exitNode(node, state);
}

void Printer::emitImportTypeNodeAttributes(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* attributes = node->asImportAttributes();
  writePunctuation("{");
  writeSpace();
  writeKeyword(attributes->token == ast::Kind::AssertKeyword ? "assert" : "with");
  writePunctuation(":");
  writeSpace();
  emitList(&Printer::emitImportAttribute, node, attributes->attributes, ListFormat::ImportAttributes);
  writeSpace();
  writePunctuation("}");
  exitNode(node, state);
}

void Printer::emitImportTypeNode(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* importType = node->asImportTypeNode();
  if (importType->isTypeOf) {
    writeKeyword("typeof");
    writeSpace();
  }
  writeKeyword("import");
  writePunctuation("(");
  emitTypeNodeOutsideExtends(importType->argument);
  if (importType->attributes != nullptr) {
    writePunctuation(",");
    writeSpace();
    emitImportTypeNodeAttributes(importType->attributes);
  }
  writePunctuation(")");
  if (importType->qualifier != nullptr) {
    writePunctuation(".");
    emitEntityName(importType->qualifier);
  }
  emitTypeArguments(node, node->typeArgumentList());
  exitNode(node, state);
}

// emits a Type node in the `extends` clause of a ConditionalType
void Printer::emitTypeNodeInExtends(ast::Node* node) {
  bool savedInExtends = inExtends_;
  inExtends_ = true;
  emitTypeNodePreservingExtends(node, ast::TypePrecedence::Lowest);
  inExtends_ = savedInExtends;
}

// emits a Type node not in the `extends` clause of a ConditionalType or InferType
void Printer::emitTypeNodeOutsideExtends(ast::Node* node) {
  bool savedInExtends = inExtends_;
  inExtends_ = false;
  emitTypeNodePreservingExtends(node, ast::TypePrecedence::Lowest);
  inExtends_ = savedInExtends;
}

// emits a Type node preserving whether or not we are currently in the `extends` clause of a ConditionalType or
// InferType
void Printer::emitTypeNodePreservingExtends(ast::Node* node, ast::TypePrecedence precedence) {
  emitTypeNode(node, precedence);
}

void Printer::emitTypeNode(ast::Node* node, ast::TypePrecedence precedence) {
  if (inExtends_ && precedence <= ast::TypePrecedence::Conditional) {
    // in the `extends` clause of a ConditionalType or InferType, a ConditionalType must be parenthesized
    precedence = ast::TypePrecedence::Function;
  }
  bool savedInExtends = inExtends_;
  bool parens = ast::getTypeNodePrecedence(node) < precedence;
  if (parens) {
    inExtends_ = false;
    writePunctuation("(");
  }
  switch (node->kind) {
    // Keyword Types
    case ast::Kind::AnyKeyword:
    case ast::Kind::UnknownKeyword:
    case ast::Kind::NumberKeyword:
    case ast::Kind::BigIntKeyword:
    case ast::Kind::ObjectKeyword:
    case ast::Kind::BooleanKeyword:
    case ast::Kind::StringKeyword:
    case ast::Kind::SymbolKeyword:
    case ast::Kind::VoidKeyword:
    case ast::Kind::UndefinedKeyword:
    case ast::Kind::NeverKeyword:
    case ast::Kind::IntrinsicKeyword:
      emitKeywordTypeNode(node);
      break;
    // Types
    case ast::Kind::TypePredicate:
      emitTypePredicate(node);
      break;
    case ast::Kind::TypeReference:
      emitTypeReference(node);
      break;
    case ast::Kind::FunctionType:
      emitFunctionType(node);
      break;
    case ast::Kind::ConstructorType:
      emitConstructorType(node);
      break;
    case ast::Kind::TypeQuery:
      emitTypeQuery(node);
      break;
    case ast::Kind::TypeLiteral:
      emitTypeLiteral(node);
      break;
    case ast::Kind::ArrayType:
      emitArrayType(node);
      break;
    case ast::Kind::TupleType:
      emitTupleType(node);
      break;
    case ast::Kind::OptionalType:
      emitOptionalType(node);
      break;
    case ast::Kind::RestType:
      emitRestType(node);
      break;
    case ast::Kind::UnionType:
      emitUnionType(node);
      break;
    case ast::Kind::IntersectionType:
      emitIntersectionType(node);
      break;
    case ast::Kind::ConditionalType:
      emitConditionalType(node);
      break;
    case ast::Kind::InferType:
      emitInferType(node);
      break;
    case ast::Kind::ParenthesizedType:
      emitParenthesizedType(node);
      break;
    case ast::Kind::ThisType:
      emitThisType(node);
      break;
    case ast::Kind::TypeOperator:
      emitTypeOperator(node);
      break;
    case ast::Kind::IndexedAccessType:
      emitIndexedAccessType(node);
      break;
    case ast::Kind::MappedType:
      emitMappedType(node);
      break;
    case ast::Kind::LiteralType:
      emitLiteralType(node);
      break;
    case ast::Kind::NamedTupleMember:
      emitNamedTupleMember(node);
      break;
    case ast::Kind::TemplateLiteralType:
      emitTemplateType(node);
      break;
    case ast::Kind::TemplateLiteralTypeSpan:
      emitTemplateTypeSpan(node);
      break;
    case ast::Kind::ImportType:
      emitImportTypeNode(node);
      break;
    case ast::Kind::JSDocAllType:
      emitJSDocAllType(node);
      break;
    case ast::Kind::JSDocNonNullableType:
      emitJSDocNonNullableType(node);
      break;
    case ast::Kind::JSDocNullableType:
      emitJSDocNullableType(node);
      break;
    case ast::Kind::JSDocOptionalType:
      emitJSDocOptionalType(node);
      break;
    case ast::Kind::JSDocVariadicType:
      emitJSDocVariadicType(node);
      break;
    default:
      core::fatal("unhandled TypeNode");
  }
  if (parens) {
    writePunctuation(")");
  }
  inExtends_ = savedInExtends;
}

//
// Binding patterns
//

void Printer::emitObjectBindingPattern(ast::Node* node) {
  CommentState state = enterNode(node);
  writePunctuation("{");
  emitList(&Printer::emitBindingElement, node, node->asBindingPattern()->elements,
           ListFormat::ObjectBindingPatternElements);
  writePunctuation("}");
  exitNode(node, state);
}

void Printer::emitArrayBindingPattern(ast::Node* node) {
  CommentState state = enterNode(node);
  writePunctuation("[");
  emitList(&Printer::emitBindingElement, node, node->asBindingPattern()->elements,
           ListFormat::ArrayBindingPatternElements);
  writePunctuation("]");
  exitNode(node, state);
}

void Printer::emitBindingElement(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* element = node->asBindingElement();
  emitTokenNode(element->dotDotDotToken);
  if (element->propertyName != nullptr) {
    emitPropertyName(element->propertyName);
    writePunctuation(":");
    writeSpace();
  }
  // Old parser used `OmittedExpression` as a substitute for `Elision`. New parser uses a `BindingElement` with nil
  // members
  if (ast::Node* name = node->name(); name != nullptr) {
    emitBindingName(name);
    emitInitializer(element->initializer, name->end(), node);
  }
  exitNode(node, state);
}

void Printer::emitJSDocAllType(ast::Node* node) { emitKeywordNode(node); }

void Printer::emitJSDocNonNullableType(ast::Node* node) {
  CommentState state = enterNode(node);
  writePunctuation("!");
  emitTypeNode(node->asJSDocNonNullableType()->type, ast::TypePrecedence::NonArray);
  exitNode(node, state);
}

void Printer::emitJSDocNullableType(ast::Node* node) {
  CommentState state = enterNode(node);
  writePunctuation("?");
  emitTypeNode(node->asJSDocNullableType()->type, ast::TypePrecedence::NonArray);
  exitNode(node, state);
}

void Printer::emitJSDocOptionalType(ast::Node* node) {
  CommentState state = enterNode(node);
  emitTypeNode(node->asJSDocOptionalType()->type, ast::TypePrecedence::JSDoc);
  writePunctuation("=");
  exitNode(node, state);
}

void Printer::emitJSDocVariadicType(ast::Node* node) {
  CommentState state = enterNode(node);
  writePunctuation("...");
  emitTypeNode(node->asJSDocVariadicType()->type, ast::TypePrecedence::JSDoc);
  exitNode(node, state);
}

//
// Expressions
//

void Printer::emitKeywordExpression(ast::Node* node) { emitKeywordNode(node); }

// 1..toString is a valid property access, emit a dot after the literal
bool Printer::mayNeedDotDotForPropertyAccess(ast::Node* expression) {
  expression = ast::skipPartiallyEmittedExpressions(expression);
  if (ast::isNumericLiteral(expression)) {
    // check if numeric literal is a decimal literal that was originally written with a dot
    std::string text = getLiteralTextOfNode(expression, nullptr /*sourceFile*/, GetLiteralTextFlags::NeverAsciiEscape);
    // If the number will be printed verbatim and it doesn't already contain a dot or an exponent indicator, add one
    // if the expression doesn't have any comments that will be emitted.
    return !core::hasFlag(expression->asNumericLiteral()->tokenFlags, ast::TokenFlags::WithSpecifier) &&
           text.find('.') == std::string::npos && text.find('E') == std::string::npos &&
           text.find('e') == std::string::npos;
  }
  return false;
}

void Printer::emitPropertyAccessExpression(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* access = node->asPropertyAccessExpression();
  emitExpression(access->expression,
                 ast::isOptionalChain(node) ? ast::OperatorPrecedence::OptionalChain : ast::OperatorPrecedence::Member);
  ast::Node* token = access->questionDotToken;
  if (token == nullptr) {
    token = emitContext_->factory().newToken(ast::Kind::DotToken);
    token->loc = core::TextRange(access->expression->end(), node->name()->pos());
    emitContext_->addEmitFlags(token, EmitFlags::NoSourceMap);
  }
  int linesBeforeDot = getLinesBetweenNodes(node, access->expression, token);
  writeLineRepeat(linesBeforeDot);
  increaseIndentIf(linesBeforeDot > 0);
  bool shouldEmitDotDot = token->kind != ast::Kind::QuestionDotToken &&
                          mayNeedDotDotForPropertyAccess(access->expression) && !writer_->hasTrailingComment() &&
                          !writer_->hasTrailingWhitespace();
  if (shouldEmitDotDot) {
    writePunctuation(".");
  }
  if (access->questionDotToken != nullptr) {
    emitTokenNode(token);
  } else {
    emitToken(ast::Kind::DotToken, access->expression->end(), WriteKind::Punctuation, node);
  }
  int linesAfterDot = getLinesBetweenNodes(node, token, node->name());
  writeLineRepeat(linesAfterDot);
  increaseIndentIf(linesAfterDot > 0);
  emitMemberName(node->name());
  decreaseIndentIf(linesAfterDot > 0);
  decreaseIndentIf(linesBeforeDot > 0);
  exitNode(node, state);
}

void Printer::emitElementAccessExpression(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* access = node->asElementAccessExpression();
  emitExpression(access->expression,
                 ast::isOptionalChain(node) ? ast::OperatorPrecedence::OptionalChain : ast::OperatorPrecedence::Member);
  emitTokenNode(access->questionDotToken);
  emitToken(ast::Kind::OpenBracketToken, greatestEnd(-1, access->expression, access->questionDotToken),
            WriteKind::Punctuation, node);
  emitExpression(access->argumentExpression, ast::OperatorPrecedence::Comma);
  emitToken(ast::Kind::CloseBracketToken, access->argumentExpression->end(), WriteKind::Punctuation, node);
  exitNode(node, state);
}

// Go also preserves the source's line breaks around the expression, which only PreserveSourceNewlines does.
void Printer::emitParenthesizedExpression(ast::Node* node) {
  CommentState state = enterNode(node);
  int32_t openParenPos = emitToken(ast::Kind::OpenParenToken, node->pos(), WriteKind::Punctuation, node);
  emitExpression(node->expression(), ast::OperatorPrecedence::Comma);
  int32_t closeParenPos = node->expression() != nullptr ? node->expression()->end() : openParenPos;
  emitToken(ast::Kind::CloseParenToken, closeParenPos, WriteKind::Punctuation, node);
  exitNode(node, state);
}

void Printer::emitPrefixUnaryExpression(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* unary = node->asPrefixUnaryExpression();
  ast::Kind op = unary->operator_;
  ast::Node* operand = unary->operand;
  emitToken(op, node->pos(), WriteKind::Operator, node);
  // In some cases, we need to emit a space between the operator and the operand: `+(+1)`, `+(++1)` and their minus
  // counterparts.
  if (operand->kind == ast::Kind::PrefixUnaryExpression) {
    ast::Kind inner = operand->asPrefixUnaryExpression()->operator_;
    if ((op == ast::Kind::PlusToken && (inner == ast::Kind::PlusToken || inner == ast::Kind::PlusPlusToken)) ||
        (op == ast::Kind::MinusToken && (inner == ast::Kind::MinusToken || inner == ast::Kind::MinusMinusToken))) {
      writeSpace();
    }
  }
  emitExpression(operand, ast::OperatorPrecedence::Unary);
  exitNode(node, state);
}

void Printer::emitExpression(ast::Node* node, ast::OperatorPrecedence precedence) {
  bool parens = ast::getExpressionPrecedence(ast::skipPartiallyEmittedExpressions(node)) < precedence;
  if (parens) {
    writePunctuation("(");
  }
  switch (node->kind) {
    // Keywords
    case ast::Kind::TrueKeyword:
    case ast::Kind::FalseKeyword:
    case ast::Kind::NullKeyword:
      emitTokenNode(node);
      break;
    case ast::Kind::ThisKeyword:
    case ast::Kind::SuperKeyword:
    case ast::Kind::ImportKeyword:
      emitKeywordExpression(node);
      break;
    // Literals
    case ast::Kind::NumericLiteral:
      emitNumericLiteral(node);
      break;
    case ast::Kind::BigIntLiteral:
      emitBigIntLiteral(node);
      break;
    case ast::Kind::StringLiteral:
      emitStringLiteral(node);
      break;
    case ast::Kind::NoSubstitutionTemplateLiteral:
      emitNoSubstitutionTemplateLiteral(node);
      break;
    // Identifiers
    case ast::Kind::Identifier:
      emitIdentifierReference(node);
      break;
    case ast::Kind::PrivateIdentifier:
      emitPrivateIdentifier(node);
      break;
    // Expressions
    case ast::Kind::PropertyAccessExpression:
      emitPropertyAccessExpression(node);
      break;
    case ast::Kind::ElementAccessExpression:
      emitElementAccessExpression(node);
      break;
    case ast::Kind::ParenthesizedExpression:
      emitParenthesizedExpression(node);
      break;
    case ast::Kind::PrefixUnaryExpression:
      emitPrefixUnaryExpression(node);
      break;
    default:
      // Go prints any expression; the node builder writes only names and literals.
      markUnported("printer:expression");
      break;
  }
  if (parens) {
    writePunctuation(")");
  }
}

void Printer::emitNotEmittedTypeElement(ast::Node* node) { exitNode(node, enterNode(node)); }

void Printer::emitImportAttribute(ast::Node* node) {
  CommentState state = enterNode(node);
  auto* attribute = node->asImportAttribute();
  emitImportAttributeName(node->name());
  writePunctuation(":");
  writeSpace();
  ast::Node* value = attribute->value;
  if (!core::hasFlag(emitContext_->emitFlags(value), EmitFlags::NoLeadingComments)) {
    emitTrailingComments(emitContext_->commentRange(value).pos());
  }
  emitExpression(value, ast::OperatorPrecedence::DisallowComma);
  exitNode(node, state);
}

void Printer::emitList(EmitFn emit, ast::Node* parentNode, ast::NodeList* children, ListFormat format) {
  if (shouldEmitOnMultipleLines(parentNode)) {
    format |= ListFormat::PreferNewLine | ListFormat::Indented;
  }
  emitListRange(emit, parentNode, children, format);
}

void Printer::emitListRange(EmitFn emit, ast::Node* parentNode, ast::NodeList* children, ListFormat format) {
  bool isNil = children == nullptr;
  size_t length = isNil ? 0 : children->nodes.size();
  if (isNil && core::hasFlag(format, ListFormat::OptionalIfNil)) {
    return;
  }
  bool isEmpty = isNil || length == 0;
  if (isEmpty && core::hasFlag(format, ListFormat::OptionalIfEmpty)) {
    return;
  }
  if ((format & ListFormat::BracketsMask) != ListFormat::None) {
    writePunctuation(getOpeningBracket(format));
    if (isEmpty && !isNil) {
      emitTrailingComments(children->loc.pos());  // Emit comments within empty lists
    }
  }
  if (isEmpty) {
    // Write a line terminator if the parent node was multi-line
    if (core::hasFlag(format, ListFormat::MultiLine)) {
      writeLine();
    } else if (core::hasFlag(format, ListFormat::SpaceBetweenBraces) &&
               !core::hasFlag(format, ListFormat::NoSpaceIfEmpty)) {
      writeSpace();
    }
  } else {
    emitListItems(emit, parentNode, children->nodes, format, hasTrailingComma(parentNode, children), children->loc);
  }
  if ((format & ListFormat::BracketsMask) != ListFormat::None) {
    if (isEmpty && !isNil) {
      emitLeadingComments(children->loc.end());  // Emit comments within empty lists
    }
    writePunctuation(getClosingBracket(format));
  }
}

bool Printer::hasTrailingComma(ast::Node* parentNode, ast::NodeList* children) {
  // NodeList.HasTrailingComma() is unreliable on transformed nodes as some nodes may have been removed. In the event
  // we believe we may need to emit a trailing comma, we must first look to the respective node list on the original
  // node first.
  if (!children->hasTrailingComma()) {
    return false;
  }
  ast::Node* originalParent = emitContext_->mostOriginal(parentNode);
  if (originalParent == parentNode) {
    // if this node is the original node, we can trust the result
    return true;
  }
  if (originalParent->kind != parentNode->kind) {
    // if the original node is some other kind of node, we cannot correlate the list
    return false;
  }
  // find the respective node list on the original parent
  ast::NodeList* originalList = children;
  switch (originalParent->kind) {
    case ast::Kind::FunctionType:
    case ast::Kind::ConstructorType:
    case ast::Kind::CallSignature:
    case ast::Kind::ConstructSignature:
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
    case ast::Kind::MethodDeclaration:
      if (children == parentNode->typeParameterList()) {
        originalList = originalParent->typeParameterList();
      } else if (children == parentNode->parameterList()) {
        originalList = originalParent->parameterList();
      }
      break;
    case ast::Kind::ObjectBindingPattern:
    case ast::Kind::ArrayBindingPattern:
      if (children == parentNode->elementList()) {
        originalList = originalParent->elementList();
      }
      break;
    case ast::Kind::ImportAttributes:
      originalList = originalParent->asImportAttributes()->attributes;
      break;
    default:
      break;
  }
  // if we have the original list, we can use it's result.
  return originalList != nullptr && originalList->hasTrailingComma();
}

void Printer::writeDelimiter(ListFormat format) {
  switch (format & ListFormat::DelimitersMask) {
    case ListFormat::None:
      // no delimiter for this format
      break;
    case ListFormat::CommaDelimited:
      writePunctuation(",");
      break;
    case ListFormat::BarDelimited:
      writeSpace();
      writePunctuation("|");
      break;
    case ListFormat::AsteriskDelimited:
      writeSpace();
      writePunctuation("*");
      writeSpace();
      break;
    case ListFormat::AmpersandDelimited:
      writeSpace();
      writePunctuation("&");
      break;
    default:
      break;
  }
}

// Emits a list without brackets or raising events.
void Printer::emitListItems(EmitFn emit, ast::Node* parentNode, std::span<ast::Node* const> children, ListFormat format,
                            bool hasTrailingComma, core::TextRange childrenTextRange) {
  // Write the opening line terminator or leading whitespace.
  bool mayEmitInterveningComments = !core::hasFlag(format, ListFormat::NoInterveningComments);
  bool shouldEmitInterveningComments = mayEmitInterveningComments;
  int leadingLineTerminatorCount =
      children.empty() ? 0 : getLeadingLineTerminatorCount(parentNode, children[0], format);
  if (leadingLineTerminatorCount > 0) {
    writeLineRepeat(leadingLineTerminatorCount);
    shouldEmitInterveningComments = false;
  } else if (core::hasFlag(format, ListFormat::SpaceBetweenBraces)) {
    writeSpace();
  }
  // Increase the indent, if requested.
  if (core::hasFlag(format, ListFormat::Indented)) {
    increaseIndent();
  }
  int32_t parentEnd = greatestEnd(-1, parentNode);
  // Emit each child.
  ast::Node* previousSibling = nullptr;
  bool shouldDecreaseIndentAfterEmit = false;
  for (ast::Node* child : children) {
    // Write the delimiter if this is not the first node.
    if (core::hasFlag(format, ListFormat::AsteriskDelimited)) {
      // always write JSDoc in the format "\n *"
      writeLine();
      writeDelimiter(format);
    } else if (previousSibling != nullptr) {
      if ((format & ListFormat::DelimitersMask) != ListFormat::None && previousSibling->end() != parentEnd) {
        if (!commentsDisabled_ && shouldEmitTrailingComments(previousSibling)) {
          emitLeadingComments(previousSibling->end());
        }
      }
      writeDelimiter(format);
      // Write either a line terminator or whitespace to separate the elements.
      int separatingLineTerminatorCount = getSeparatingLineTerminatorCount(previousSibling, child, format);
      if (separatingLineTerminatorCount > 0) {
        // If a synthesized node in a single-line list starts on a new line, we should increase the indent.
        if ((format & (ListFormat::LinesMask | ListFormat::Indented)) == ListFormat::SingleLine) {
          increaseIndent();
          shouldDecreaseIndentAfterEmit = true;
        }
        if (shouldEmitInterveningComments && (format & ListFormat::DelimitersMask) != ListFormat::None &&
            child->pos() >= 0 && shouldEmitLeadingComments(child)) {
          emitTrailingCommentsOfPosition(emitContext_->commentRange(child).pos());
        }
        writeLineRepeat(separatingLineTerminatorCount);
        shouldEmitInterveningComments = false;
      } else if (core::hasFlag(format, ListFormat::SpaceBetweenSiblings)) {
        writeSpace();
      }
    }
    // Emit this child.
    if (shouldEmitInterveningComments && shouldEmitLeadingComments(child)) {
      emitTrailingCommentsOfPosition(emitContext_->commentRange(child).pos());
    } else {
      shouldEmitInterveningComments = mayEmitInterveningComments;
    }
    nextListElementPos_ = child->pos();
    (this->*emit)(child);
    if (shouldDecreaseIndentAfterEmit) {
      decreaseIndent();
      shouldDecreaseIndentAfterEmit = false;
    }
    previousSibling = child;
  }
  // Write a trailing comma, if requested.
  bool skipTrailingComments = commentsDisabled_ || !shouldEmitTrailingComments(previousSibling);
  // A trailing hole is only an element if it is followed by a comma.
  bool emitTrailingComma = (hasTrailingComma || (previousSibling != nullptr && isArrayHole(previousSibling))) &&
                           core::hasFlag(format, ListFormat::AllowTrailingComma) &&
                           core::hasFlag(format, ListFormat::CommaDelimited);
  if (emitTrailingComma) {
    if (previousSibling != nullptr && !skipTrailingComments) {
      emitToken(ast::Kind::CommaToken, previousSibling->end(), WriteKind::Punctuation, previousSibling);
    } else {
      writePunctuation(",");
    }
  }
  // Emit any trailing comment of the last element in the list
  if (previousSibling != nullptr && parentEnd != previousSibling->end() &&
      (format & ListFormat::DelimitersMask) != ListFormat::None && !skipTrailingComments) {
    int32_t commentsPos =
        emitTrailingComma && childrenTextRange.end() > 0 ? childrenTextRange.end() : previousSibling->end();
    emitLeadingComments(commentsPos);
  }
  // Decrease the indent, if requested.
  if (core::hasFlag(format, ListFormat::Indented)) {
    decreaseIndent();
  }
  // Write the closing line terminator or closing whitespace.
  int closingLineTerminatorCount = getClosingLineTerminatorCount(
      parentNode, children.empty() ? nullptr : children.back(), format, childrenTextRange);
  if (closingLineTerminatorCount > 0) {
    writeLineRepeat(closingLineTerminatorCount);
  } else if ((format & (ListFormat::SpaceAfterList | ListFormat::SpaceBetweenBraces)) != ListFormat::None) {
    writeSpace();
  }
}

//
// General
//

// Go's Write handles every node kind; the node builder's output reaches only these.
void Printer::write(ast::Node* node, ast::SourceFile* sourceFile, EmitTextWriter* writer) {
  ast::SourceFile* savedCurrentSourceFile = currentSourceFile_;
  EmitTextWriter* savedWriter = writer_;
  currentSourceFile_ = sourceFile;
  TrailingSemicolonDeferringWriter deferringWriter(writer);
  if (options_.omitTrailingSemicolon) {
    writer = &deferringWriter;
  }
  writer_ = writer;
  writer_->clear();
  switch (node->kind) {
    // Pseudo-literals
    case ast::Kind::TemplateHead:
      emitTemplateHead(node);
      break;
    case ast::Kind::TemplateMiddle:
      emitTemplateMiddle(node);
      break;
    case ast::Kind::TemplateTail:
      emitTemplateTail(node);
      break;
    // Identifiers
    case ast::Kind::Identifier:
      emitIdentifierName(node);
      break;
    // PrivateIdentifiers
    case ast::Kind::PrivateIdentifier:
      emitPrivateIdentifier(node);
      break;
    // Names
    case ast::Kind::QualifiedName:
      emitQualifiedName(node);
      break;
    case ast::Kind::ComputedPropertyName:
      emitComputedPropertyName(node);
      break;
    // Signature elements
    case ast::Kind::TypeParameter:
      emitTypeParameter(node);
      break;
    case ast::Kind::Parameter:
      emitParameter(node);
      break;
    // Type members
    case ast::Kind::PropertySignature:
      emitPropertySignature(node);
      break;
    case ast::Kind::MethodSignature:
      emitMethodSignature(node);
      break;
    case ast::Kind::GetAccessor:
      emitAccessorDeclaration(ast::Kind::GetKeyword, node);
      break;
    case ast::Kind::SetAccessor:
      emitAccessorDeclaration(ast::Kind::SetKeyword, node);
      break;
    case ast::Kind::CallSignature:
      emitCallSignature(node);
      break;
    case ast::Kind::ConstructSignature:
      emitConstructSignature(node);
      break;
    case ast::Kind::IndexSignature:
      emitIndexSignature(node);
      break;
    // Binding patterns
    case ast::Kind::ObjectBindingPattern:
      emitObjectBindingPattern(node);
      break;
    case ast::Kind::ArrayBindingPattern:
      emitArrayBindingPattern(node);
      break;
    case ast::Kind::BindingElement:
      emitBindingElement(node);
      break;
    // Transformation nodes
    case ast::Kind::NotEmittedTypeElement:
      emitNotEmittedTypeElement(node);
      break;
    default:
      if (ast::isTypeNode(node)) {
        emitTypeNodeOutsideExtends(node);
      } else if (ast::isExpression(node)) {
        emitExpression(node, ast::OperatorPrecedence::Lowest);
      } else if (ast::isKeywordKind(node->kind)) {
        emitKeywordNode(node);
      } else if (ast::isPunctuationKind(node->kind)) {
        emitPunctuationNode(node);
      } else {
        markUnported("printer:node");
      }
      break;
  }
  // A pending trailing semicolon in the deferring writer is never written.
  currentSourceFile_ = savedCurrentSourceFile;
  writer_ = savedWriter;
}

//
// Comments
//

// Go also emits the node's source comments, which only a printer that keeps comments reaches; tspp's printers keep
// comments only for the unresolved type, a synthesized `any`.
Printer::CommentState Printer::emitCommentsBeforeNode(ast::Node* node) {
  if (!shouldEmitComments(node)) {
    return {};
  }
  EmitFlags emitFlags = emitContext_->emitFlags(node);
  core::TextRange commentRange = emitContext_->commentRange(node);
  if ((commentRange.pos() >= 0 || commentRange.end() >= 0) && commentRange.pos() != commentRange.end()) {
    markUnported("printer:sourceComments");
  }
  emitLeadingSyntheticCommentsOfNode(node);
  if (core::hasFlag(emitFlags, EmitFlags::NoNestedComments)) {
    commentsDisabled_ = true;
  }
  return CommentState{true, emitFlags};
}

void Printer::emitCommentsAfterNode(ast::Node* node, CommentState state) {
  if (!state.active) {
    return;
  }
  // Emit trailing comments
  if (core::hasFlag(state.emitFlags, EmitFlags::NoNestedComments)) {
    commentsDisabled_ = false;
  }
  emitTrailingSyntheticCommentsOfNode(node);
}

void Printer::emitLeadingSyntheticCommentsOfNode(ast::Node* node) {
  if (const std::vector<SynthesizedComment>* synth = emitContext_->getSyntheticLeadingComments(node);
      synth != nullptr) {
    for (const SynthesizedComment& c : *synth) {
      emitLeadingSynthesizedComment(c);
    }
  }
}

void Printer::emitLeadingSynthesizedComment(const SynthesizedComment& comment) {
  if (comment.hasLeadingNewLine || comment.kind == ast::Kind::SingleLineCommentTrivia) {
    writer_->writeLine();
  }
  writeSynthesizedComment(comment);
  if (comment.hasTrailingNewLine || comment.kind == ast::Kind::SingleLineCommentTrivia) {
    writer_->writeLine();
  } else {
    writer_->writeSpace(" ");
  }
}

void Printer::emitTrailingSyntheticCommentsOfNode(ast::Node* node) {
  if (const std::vector<SynthesizedComment>* synth = emitContext_->getSyntheticTrailingComments(node);
      synth != nullptr) {
    for (const SynthesizedComment& c : *synth) {
      emitTrailingSynthesizedComment(c);
    }
  }
}

void Printer::emitTrailingSynthesizedComment(const SynthesizedComment& comment) {
  if (comment.hasLeadingNewLine) {
    writer_->writeLine();
  } else if (!writer_->isAtStartOfLine()) {
    writer_->writeSpace(" ");
  }
  writeSynthesizedComment(comment);
  // A single-line comment must end the line, or it would comment out the code that follows it.
  if (comment.hasTrailingNewLine || comment.kind == ast::Kind::SingleLineCommentTrivia) {
    writer_->writeLine();
  }
}

// Go formatSynthesizedComment and writeCommentRangeWorker; the builder's comments are single-line.
void Printer::writeSynthesizedComment(const SynthesizedComment& comment) {
  std::string text =
      comment.kind == ast::Kind::MultiLineCommentTrivia ? "/*" + comment.text + "*/" : "//" + comment.text;
  if (text.find('\n') != std::string::npos || text.find('\r') != std::string::npos) {
    markUnported("printer:multiLineComment");
  }
  writer_->writeComment(text);
}

void Printer::emitLeadingComments(int32_t pos) {
  if (commentsDisabled_ || currentSourceFile_ == nullptr || pos < 0) {
    return;
  }
  markUnported("printer:sourceComments");
}

void Printer::emitTrailingComments(int32_t pos) {
  if (commentsDisabled_ || currentSourceFile_ == nullptr || pos < 0) {
    return;
  }
  markUnported("printer:sourceComments");
}

void Printer::emitTrailingCommentsOfPosition(int32_t pos) {
  if (commentsDisabled_ || currentSourceFile_ == nullptr || pos < 0) {
    return;
  }
  markUnported("printer:sourceComments");
}

Printer::CommentState Printer::enterNode(ast::Node* node) { return emitCommentsBeforeNode(node); }

void Printer::exitNode(ast::Node* node, CommentState state) { emitCommentsAfterNode(node, state); }

}  // namespace tspp::printer
