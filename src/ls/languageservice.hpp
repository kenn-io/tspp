#pragma once

// Port of tsc/internal/ls: the language service requests the test runner's editorfirst check order makes (hover,
// signature help and inlay hints), with the parts of languageservice.go, utilities.go, jsdoc.go, definition.go,
// format.go and displaypartswriter.go they use.
//
// Requests take byte offsets in a source file and return plain results. Not ported: LSP conversion (lsconv, lsproto)
// and content mapping, since the only client passes the offsets of nodes and reads nothing back; Visual Studio's
// classified text runs, which only clients that announce the capability receive; and every other request.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ast/ast.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "lsutil/userpreferences.hpp"

namespace tspp::compiler {
class Program;
}

namespace tspp::ls {

struct Hover {
  std::string contents;  // markdown
};

struct SignatureHelpParameter {
  std::string label;
  bool isRest = false;
  bool isOptional = false;
};

struct SignatureInformation {
  std::string label;
  std::optional<std::string> documentation;
  std::vector<SignatureHelpParameter> parameters;
  bool isVariadic = false;
};

struct SignatureHelp {
  std::vector<SignatureInformation> signatures;
  uint32_t activeSignature = 0;
  std::optional<uint32_t> activeParameter;
};

struct InlayHint {
  std::string label;
  int32_t position = 0;
};

class LanguageService {
 public:
  LanguageService(compiler::Program* program, lsutil::UserPreferences preferences);

  const lsutil::UserPreferences& userPreferences() const { return preferences_; }

  // hover.go
  std::optional<Hover> provideHover(ast::SourceFile* file, int32_t position);
  // signaturehelp.go
  std::optional<SignatureHelp> provideSignatureHelp(ast::SourceFile* file, int32_t position);
  std::optional<SignatureHelp> getSignatureHelpItems(int32_t position, ast::SourceFile* sourceFile);
  // inlay_hints.go
  std::vector<InlayHint> provideInlayHint(ast::SourceFile* file);

 private:
  compiler::Program* program_;
  lsutil::UserPreferences preferences_;
};

// displaypartswriter.go: the text of a quick info or signature label. Only the plain string is ported; the
// classified runs serve Visual Studio alone.
class DisplayPartsWriter {
 public:
  void write(std::string_view s) { builder_ += s; }
  void writeKeyword(std::string_view s) { builder_ += s; }
  void writePunctuation(std::string_view s) { builder_ += s; }
  void writeOperator(std::string_view s) { builder_ += s; }
  void writeComment(std::string_view s) { builder_ += s; }
  void writeLiteral(std::string_view s) { builder_ += s; }
  void writeClassified(std::string_view s) { builder_ += s; }
  void writeSymbol(std::string_view s, ast::Symbol* /*symbol*/) { builder_ += s; }
  void writeFrom(const DisplayPartsWriter& other) { builder_ += other.builder_; }
  const std::string& string() const { return builder_; }

 private:
  std::string builder_;
};

// utilities.go
bool isInString(ast::SourceFile* sourceFile, int32_t position, ast::Node* previousToken);
std::optional<ast::CommentRange> isInComment(ast::SourceFile* file, int32_t position, ast::Node* tokenAtPosition);
struct PossibleTypeArgumentInfo {
  ast::Node* called = nullptr;
  int nTypeArguments = 0;
};
std::optional<PossibleTypeArgumentInfo> getPossibleTypeArgumentsInfo(ast::Node* tokenIn, ast::SourceFile* sourceFile);
bool isNamespaceReference(ast::Node* node);
bool isQualifiedNameNamespaceReference(ast::Node* node);
bool isPropertyAccessNamespaceReference(ast::Node* node);
bool isTypeReference(ast::Node* node);
bool isInRightSideOfInternalImportEqualsDeclaration(ast::Node* node);
core::TextRange createRangeFromNode(ast::Node* node, ast::SourceFile* file);
ast::Node* getContainerNode(ast::Node* node);
ast::Node* getAdjustedLocation(ast::Node* node, bool forRename, ast::SourceFile* sourceFile);
ast::Node* getAdjustedLocationForDeclaration(ast::Node* node, bool forRename, ast::SourceFile* sourceFile);
ast::Node* getAdjustedLocationForImportDeclaration(ast::Node* node, bool forRename);
ast::Node* getAdjustedLocationForExportDeclaration(ast::Node* node, bool forRename);
ast::SemanticMeaning getMeaningFromLocation(ast::Node* node);
ast::SemanticMeaning getMeaningFromDeclaration(ast::Node* node);
bool rangeContainsRange(core::TextRange r1, core::TextRange r2);
bool startEndContainsRange(int32_t start, int32_t end, core::TextRange textRange);
std::vector<checker::Signature*> getPossibleGenericSignatures(ast::Node* called, int typeArgumentCount,
                                                              checker::Checker* c);
checker::Type* removeOptionality(checker::Type* t, bool isOptionalExpression, bool isOptionalChain,
                                 checker::Checker* c);
bool isNoSubstitutionTemplateLiteral(ast::Node* node);
bool isTaggedTemplateExpression(ast::Node* node);
bool isInsideTemplateLiteral(ast::Node* node, int32_t position, ast::SourceFile* sourceFile);
bool isTemplateHead(ast::Node* node);
bool isTemplateTail(ast::Node* node);
ast::Node* findPrecedingMatchingToken(ast::Node* token, ast::Kind matchingTokenKind, ast::SourceFile* sourceFile);
ast::NodeList* findContainingList(ast::Node* node, ast::SourceFile* file);
std::vector<ast::CommentRange> getLeadingCommentRangesOfNode(ast::Node* node, ast::SourceFile* file);
std::vector<ast::Node*> getChildrenFromNonJSDocNode(ast::Node* node, ast::SourceFile* sourceFile);
ast::Node* getContainingObjectLiteralElement(ast::Node* node);
ast::Node* getContainingObjectLiteralElementWorker(ast::Node* node);
bool isObjectLiteralOrJsxElement(ast::Node* node);

// format.go
std::optional<ast::CommentRange> getRangeOfEnclosingComment(ast::SourceFile* file, int32_t position,
                                                            ast::Node* precedingToken, ast::Node* tokenAtPosition);

// definition.go
ast::Node* getDeclarationNameForKeyword(ast::Node* node);
std::vector<ast::Node*> getDeclarationsFromLocation(checker::Checker* c, ast::Node* node);
std::vector<ast::Node*> getDeclarationsFromObjectLiteralElement(checker::Checker* c, ast::Node* node);

// jsdoc.go
ast::Node* getJSDoc(ast::Node* node);
ast::Node* getJSDocOrTag(checker::Checker* c, ast::Node* node, ankerl::unordered_dense::set<ast::Symbol*>& seenSymbols);
ast::Node* getMatchingJSDocTag(checker::Checker* c, ast::Node* node, std::string_view name,
                               bool (*match)(ast::Node*, std::string_view),
                               ankerl::unordered_dense::set<ast::Symbol*>& seenSymbols);
ast::Node* getJSDocParameterTagByPosition(checker::Checker* c, ast::Node* param);
bool isMatchingParameterTag(ast::Node* tag, std::string_view name);
bool isMatchingTemplateTag(ast::Node* tag, std::string_view name);
bool isNodeWithName(ast::Node* node, std::string_view name);

// hover.go
enum class MarkupKind { PlainText, Markdown };
std::string getDocumentationForSymbol(checker::Checker* c, ast::Symbol* symbol, ast::Node* node, ast::Node* declaration,
                                      MarkupKind contentFormat, bool commentOnly);
std::string getDocumentationFromDeclaration(checker::Checker* c, ast::Symbol* symbol, ast::Node* declaration,
                                            ast::Node* location, MarkupKind contentFormat, bool commentOnly);
ast::Node* getCallOrNewExpression(ast::Node* node);

// signaturehelp.go, used by inlay_hints.go
int getRequiredTupleElementCount(checker::TupleType* tupleType);

}  // namespace tspp::ls
