#pragma once

// Port of tsc/internal/parser (parser.go, jsdoc.go, reparser.go, references.go, types.go, utilities.go).
//
// The Parser class keeps Go's method names and order. Its method declarations live in parser_methods.inc, which
// is kept in sync with the definitions in parser_*.cpp, jsdoc.cpp and reparser.cpp.

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ast/ast.hpp"
#include "core/scriptkind.gen.hpp"
#include "diagnostics/diagnostics.hpp"
#include "scanner/scanner.hpp"

namespace tspp::parser {

using ast::Kind;
using ast::Node;
using ast::NodeFlags;
using ast::NodeList;
using ast::OperatorPrecedence;

enum ParsingContext : int32_t {
  PCSourceElements,            // Elements in source file
  PCBlockStatements,           // Statements in block
  PCSwitchClauses,             // Clauses in switch statement
  PCSwitchClauseStatements,    // Statements in switch clause
  PCTypeMembers,               // Members in interface or type literal
  PCClassMembers,              // Members in class declaration
  PCEnumMembers,               // Members in enum declaration
  PCHeritageClauseElement,     // Elements in a heritage clause
  PCVariableDeclarations,      // Variable declarations in variable statement
  PCObjectBindingElements,     // Binding elements in object binding list
  PCArrayBindingElements,      // Binding elements in array binding list
  PCArgumentExpressions,       // Expressions in argument list
  PCObjectLiteralMembers,      // Members in object literal
  PCJsxAttributes,             // Attributes in jsx element
  PCJsxChildren,               // Things between opening and closing JSX tags
  PCArrayLiteralMembers,       // Members in array literal
  PCParameters,                // Parameters in parameter list
  PCJSDocParameters,           // JSDoc parameters in parameter list of JSDoc function type
  PCRestProperties,            // Property names in a rest type list
  PCTypeParameters,            // Type parameters in type parameter list
  PCTypeArguments,             // Type arguments in type argument list
  PCTupleElementTypes,         // Element types in tuple element type list
  PCHeritageClauses,           // Heritage clauses for a class or interface declaration.
  PCImportOrExportSpecifiers,  // Named import clause's import specifier list
  PCImportAttributes,          // Import attributes
  PCJSDocComment,              // Parsing via JSDocParser
  PCCount,                     // Number of parsing contexts
};

using ParsingContexts = int32_t;

// Go's func(p *Parser) *ast.Node and func(p *Parser, index int) *ast.Node element parsers.
using ParseElement = core::FunctionRef<Node*()>;
using ParseElementIndex = core::FunctionRef<Node*(int32_t)>;

// Port of types.go.
enum class ParseFlags : uint32_t {
  None = 0,
  Yield = 1 << 0,
  Await = 1 << 1,
  Type = 1 << 2,
  IgnoreMissingOpenBrace = 1 << 4,
  JSDoc = 1 << 5,
};
TSPP_BITMASK(ParseFlags)

struct JSDocInfo {
  Node* parent;
  std::span<Node* const> jsDocs;
};

using JsdocScannerInfo = uint8_t;
inline constexpr JsdocScannerInfo jsdocScannerInfoHasJSDoc = 1 << 0;
inline constexpr JsdocScannerInfo jsdocScannerInfoHasDeprecated = 1 << 1;
inline constexpr JsdocScannerInfo jsdocScannerInfoHasSeeOrLink = 1 << 2;

// jsdoc.go
enum JsdocState : int32_t {
  jsdocStateBeginningOfLine,
  jsdocStateSawAsterisk,
  jsdocStateSavingComments,
  jsdocStateSavingBackticks,
};

enum PropertyLikeParse : int32_t {
  propertyLikeParseProperty = 1 << 0,
  propertyLikeParseParameter = 1 << 1,
  propertyLikeParseCallbackParameter = 1 << 2,
};

// Go's parseImportOrExportSpecifier returns (isTypeOnly, propertyName, name).
struct ImportOrExportSpecifierParts {
  bool isTypeOnly;
  Node* propertyName;
  Node* name;
};

struct ParserState {
  scanner::ScannerState scannerState;
  ast::NodeFlags contextFlags;
  size_t diagnosticsLen;
  size_t jsDiagnosticsLen;
  size_t jsdocInfosLen;
  size_t reparsedClonesLen;
  bool statementHasAwaitIdentifier;
  bool hasParseError;
  Node* commonJSModuleIndicator;
  bool jsdocHasCommonJSConstruct;
};

// The elements of a list being parsed. Go builds each list in a slice that usually stays on the goroutine's stack.
// The port keeps every list under construction on one parser-owned stack instead: a nested list's elements sit above
// its parent's and are popped before the parent's next element is pushed, so a list costs no heap allocation.
class NodeListBuilder {
 public:
  explicit NodeListBuilder(std::vector<Node*>& stack) : stack_(stack), base_(stack.size()) {}
  NodeListBuilder(const NodeListBuilder&) = delete;
  NodeListBuilder& operator=(const NodeListBuilder&) = delete;
  ~NodeListBuilder() { stack_.resize(base_); }

  void push_back(Node* node) { stack_.push_back(node); }
  size_t size() const { return stack_.size() - base_; }
  bool empty() const { return stack_.size() == base_; }
  // Valid until the next push onto the stack.
  std::span<Node* const> nodes() const { return {stack_.data() + base_, size()}; }

 private:
  std::vector<Node*>& stack_;
  size_t base_;
};

using ast::stringifyArg;

class Parser {
 public:
  Parser();

#include "parser/parser_methods.inc"

  // Go's variadic `args ...any` diagnostics helpers.
  template <class... A>
  ast::DiagnosticPtr parseErrorAt(int32_t pos, int32_t end, const diagnostics::Message& message, A&&... args) {
    return parseErrorAtRange(core::newTextRange(pos, end), message, {stringifyArg(std::forward<A>(args))...});
  }
  template <class... A>
  ast::DiagnosticPtr parseErrorAtCurrentToken(const diagnostics::Message& message, A&&... args) {
    return parseErrorAtRange(scanner->tokenRange(), message, {stringifyArg(std::forward<A>(args))...});
  }

  template <class... A>
  void jsErrorAtRange(core::TextRange loc, const diagnostics::Message& message, A&&... args) {
    jsDiagnostics.push_back(
        ast::newDiagnostic(nullptr, core::newTextRange(scanner::skipTrivia(sourceText, loc.pos()), loc.end()), message,
                           {stringifyArg(std::forward<A>(args))...}));
  }

  template <class F>
  auto doInContext(ast::NodeFlags flags, bool value, F&& f) {
    ast::NodeFlags saveContextFlags = contextFlags;
    setContextFlags(flags, value);
    auto result = f();
    contextFlags = saveContextFlags;
    return result;
  }

  template <class F>
  auto lookAhead(F&& callback) {
    ParserState state = mark();
    auto result = callback();
    rewind(std::move(state));
    return result;
  }
  // lookAhead(&Parser::nextTokenIsOpenParen), like Go's p.lookAhead((*Parser).nextTokenIsOpenParen).
  template <class R>
  R lookAhead(R (Parser::*method)()) {
    return lookAhead([this, method] { return (this->*method)(); });
  }

  std::unique_ptr<scanner::Scanner> scanner;
  std::unique_ptr<ast::NodeFactory> factory;

  ast::SourceFileParseOptions opts;
  std::string_view sourceText;

  core::ScriptKind scriptKind = core::ScriptKind::Unknown;
  core::LanguageVariant languageVariant = core::LanguageVariant::Standard;
  std::vector<ast::DiagnosticPtr> diagnostics;
  std::vector<ast::DiagnosticPtr> jsDiagnostics;
  std::vector<ast::DiagnosticPtr> jsdocDiagnostics;

  Kind token = Kind::Unknown;
  ast::NodeFlags sourceFlags = ast::NodeFlags::None;
  ast::NodeFlags contextFlags = ast::NodeFlags::None;
  ParsingContexts parsingContexts = 0;
  bool statementHasAwaitIdentifier = false;
  bool hasDeprecatedTag = false;
  bool hasParseError = false;

  int32_t identifierCount = 0;
  std::unordered_set<int32_t> notParenthesizedArrow;
  std::vector<JSDocInfo> jsdocInfos;
  std::vector<int32_t> possibleAwaitSpans;
  std::vector<std::string> jsdocCommentsSpace;
  std::vector<ast::CommentRange> jsdocCommentRangesSpace;
  std::vector<std::string> jsdocTagCommentsSpace;
  std::vector<Node*> jsdocTagCommentsPartsSpace;
  std::vector<Node*> reparseList;
  std::vector<Node*> listStack;  // see NodeListBuilder

  Node* currentParent = nullptr;
  std::vector<Node*> reparsedClones;

  Node* commonJSModuleIndicator = nullptr;
  bool jsdocHasCommonJSConstruct = false;
};

// Parses a whole file. The returned SourceFile owns its nodes.
std::unique_ptr<ast::SourceFile> parseSourceFile(const ast::SourceFileParseOptions& opts, std::string_view sourceText,
                                                 core::ScriptKind scriptKind);

// Go ParseIsolatedEntityName, for callers that only check whether text is an entity name (Go returns the name).
bool parseIsolatedEntityName(std::string_view text);
// Go ParseIsolatedEntityName: the parsed name, cloned into factory with synthetic positions, or nullptr.
ast::Node* parseIsolatedEntityName(std::string_view text, ast::NodeFactory& factory);

}  // namespace tspp::parser
