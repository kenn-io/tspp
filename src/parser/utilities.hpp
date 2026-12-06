#pragma once

// The parser package's free functions: utilities.go, plus the package-level functions of parser.go, jsdoc.go,
// reparser.go and references.go, in Go's order within each file.

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ast/ast.hpp"
#include "core/languagevariant.hpp"
#include "core/scriptkind.gen.hpp"

namespace tspp::parser {

using ast::Kind;
using ast::Node;
using ast::NodeList;

// utilities.go
core::LanguageVariant getLanguageVariant(core::ScriptKind scriptKind);
inline bool tokenIsIdentifierOrKeyword(Kind token) { return token >= Kind::Identifier; }
inline bool tokenIsIdentifierOrKeywordOrGreaterThan(Kind token) {
  return token == Kind::GreaterThanToken || tokenIsIdentifierOrKeyword(token);
}
// Go appends to commentRanges and filters it in place; the vector is taken and returned so its buffer is reused.
std::vector<ast::CommentRange> getJSDocCommentRanges(std::vector<ast::CommentRange> commentRanges, Node* node,
                                                     std::string_view text);
bool isKeywordOrPunctuation(Kind token);
bool isJSDocLikeText(std::string_view text);

// parser.go
bool isMissingNodeList(const NodeList* list);
core::TextRange getErrorSpanForNode(std::string_view sourceText, Node* node);
bool isDoubleQuotedString(Node* node);
Node* findCommonJSModuleIndicator(Node* node);
bool isCommonJSModuleIndicator(Node* node);
bool isDeclareModifier(Node* modifier);
bool isExportModifier(Node* modifier);
bool isAsyncModifier(Node* modifier);
bool isTypeHeritageClause(bool isInterface, Kind token);
bool isValidHeritageTypeReferenceExpression(Node* node);
bool modifierListHasAsync(ast::ModifierList* modifiers);
std::string getSpaceSuggestion(std::string_view expressionText);
bool isContextualTypePrefixKeyword(Kind token);
bool typeHasArrowFunctionBlockingParseError(Node* node);
bool shouldConsumeBinaryOperator(Kind operator_, ast::OperatorPrecedence operatorPrecedence,
                                 ast::OperatorPrecedence currentPrecedence);
bool isReservedWord(Kind token);
std::vector<ast::DiagnosticPtr> attachFileToDiagnostics(const std::vector<ast::DiagnosticPtr>& diagnostics,
                                                        ast::SourceFile* file);
std::vector<ast::Pragma> getCommentPragmas(std::string_view sourceText);
std::vector<ast::Pragma> extractPragmas(const ast::CommentRange& commentRange, std::string_view text);

// jsdoc.go
void removeLeadingNewlines(std::vector<std::string>& comments);
std::string_view trimEnd(std::string_view s);
void removeTrailingWhitespace(std::vector<std::string>& comments);
bool isJSDocLinkTag(std::string_view kind);
bool isObjectOrObjectArrayTypeReference(Node* node);
bool textsEqual(Node* a, Node* b);

// reparser.go
bool isSameEntityName(Node* expression, Node* name);
ast::ParameterDeclaration* findMatchingParameter(Node* fun, ast::JSDocParameterOrPropertyTag* parameterTag,
                                                 Node* jsDoc);
Node* skipSatisfiesExpressions(Node* node);
Node* getFunctionLikeHost(Node* host);
ast::ClassLikeBase* getClassLikeData(Node* parent);

// references.go
void collectExternalModuleReferences(ast::SourceFile* file);
void collectModuleReferences(ast::SourceFile* file, Node* node, bool inAmbientModule);

}  // namespace tspp::parser
