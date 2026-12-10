// Port of tsc/internal/ls/inlay_hints.go: type, parameter name and enum value hints across a file.
//
// A hint's label is the printed type node. Go builds label parts from the same node, each name part pointing at its
// declaration (getInlayHintLabelParts, getNodeDisplayPart and getLiteralText); that rendering reads the node alone
// and is not ported.

#include <algorithm>
#include <string>

#include "ast/ast.hpp"
#include "ast/utilities.hpp"
#include "astnav/tokens.hpp"
#include "compiler/compiler.hpp"
#include "gostd/strings.hpp"
#include "gostd/unicode.hpp"
#include "ls/languageservice.hpp"
#include "printer/emitcontext.hpp"
#include "printer/printer.hpp"
#include "printer/singlelinestringwriter.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/compare.hpp"

namespace tspp::ls {

using ast::Kind;
using ast::Node;
using checker::Signature;
using checker::Type;
using lsutil::IncludeInlayParameterNameHints;

namespace {

bool isAnyInlayHintEnabled(const lsutil::InlayHintsPreferences& preferences);
bool shouldShowParameterNameHints(const lsutil::InlayHintsPreferences& preferences);
bool shouldShowLiteralParameterNameHintsOnly(const lsutil::InlayHintsPreferences& preferences);
bool isSignatureSupportingReturnAnnotation(Node* node);
bool isHintableDeclaration(Node* node);
bool isHintableLiteral(Node* node);
bool isModuleReferenceType(Type* t);
Node* getParameterDeclarationIdentifier(ast::Symbol* symbol);
bool identifierOrAccessExpressionPostfixMatchesParameterName(Node* expr, std::string_view parameterName);

struct ParameterInfo {
  Node* parameter = nullptr;
  std::string name;
  bool isRestParameter = false;
};

class InlayHintState {
 public:
  InlayHintState(core::TextRange span, const lsutil::InlayHintsPreferences& preferences, ast::SourceFile* file,
                 checker::Checker* c)
      : span_(span), preferences_(preferences), file_(file), checker_(c) {}

  bool visit(Node* node);
  std::vector<InlayHint> result;

 private:
  void visitFunctionDeclarationLikeForReturnType(Node* decl);
  void visitCallOrNewExpression(Node* expr);
  void visitEnumMember(Node* member);
  void visitVariableLikeDeclaration(Node* decl);
  void visitFunctionLikeForParameterType(Node* node);
  void addParameterTypeHint(Node* node, ast::Symbol* symbol);
  std::optional<std::string> getParameterDeclarationTypeHints(ast::Symbol* symbol);
  std::string typeToInlayHintParts(Type* t);
  std::string typePredicateToInlayHintParts(checker::TypePredicate* typePredicate);
  void addTypeHints(const std::string& hint, int32_t position);
  void addEnumMemberValueHints(const std::string& text, int32_t position);
  void addParameterHints(std::string_view text, int32_t position, bool isFirstVariadicArgument);
  std::optional<ParameterInfo> getParameterIdentifierInfoAtPosition(Signature* signature, int pos, int argumentCount,
                                                                    int offsetFromEnd, bool uncertainTupleSpread);
  bool leadingCommentsContainsParameterName(Node* node, std::string_view name);
  int32_t getTypeAnnotationPosition(Node* decl);
  std::string printTypeNode(Node* typeNode, printer::EmitContext& emitContext);

  core::TextRange span_;
  const lsutil::InlayHintsPreferences& preferences_;
  ast::SourceFile* file_;
  checker::Checker* checker_;
};

}  // namespace

std::vector<InlayHint> LanguageService::provideInlayHint(ast::SourceFile* file) {
  const lsutil::InlayHintsPreferences& inlayHintPreferences = userPreferences().inlayHintsPreferences;
  if (!isAnyInlayHintEnabled(inlayHintPreferences)) {
    return {};
  }
  // The request's range is the whole file.
  InlayHintState state(core::TextRange(0, static_cast<int32_t>(file->text.size())), inlayHintPreferences, file,
                       &program_->getTypeCheckerForFile(file));
  state.visit(file);
  return std::move(state.result);
}

namespace {

bool InlayHintState::visit(Node* node) {
  if (node == nullptr || node->end() - node->pos() == 0 || core::hasFlag(node->flags, ast::NodeFlags::Reparsed)) {
    return false;
  }

  // Go checks for cancellation at declarations here; requests are not cancelled.

  // Go's span.Intersects(node.Loc), which treats touching ranges as intersecting.
  if (std::max(span_.pos(), node->pos()) > std::min(span_.end(), node->end())) {
    return false;
  }

  if (ast::isTypeNode(node)) {
    return false;
  }

  if (core::isTrue(preferences_.includeInlayVariableTypeHints) && ast::isVariableDeclaration(node)) {
    visitVariableLikeDeclaration(node);
  } else if (core::isTrue(preferences_.includeInlayPropertyDeclarationTypeHints) && ast::isPropertyDeclaration(node)) {
    visitVariableLikeDeclaration(node);
  } else if (core::isTrue(preferences_.includeInlayEnumMemberValueHints) && ast::isEnumMember(node)) {
    visitEnumMember(node);
  } else if (shouldShowParameterNameHints(preferences_) &&
             (ast::isCallExpression(node) || ast::isNewExpression(node))) {
    visitCallOrNewExpression(node);
  } else {
    if (core::isTrue(preferences_.includeInlayFunctionParameterTypeHints) && ast::isFunctionLikeDeclaration(node) &&
        ast::hasContextSensitiveParameters(node)) {
      visitFunctionLikeForParameterType(node);
    }
    if (core::isTrue(preferences_.includeInlayFunctionLikeReturnTypeHints) &&
        isSignatureSupportingReturnAnnotation(node)) {
      visitFunctionDeclarationLikeForReturnType(node);
    }
  }
  return node->forEachChild([this](Node* child) { return visit(child); });
}

// FunctionDeclaration | MethodDeclaration | GetAccessor | FunctionExpression | ArrowFunction
void InlayHintState::visitFunctionDeclarationLikeForReturnType(Node* decl) {
  if (ast::isArrowFunction(decl)) {
    if (astnav::findChildOfKind(decl, Kind::OpenParenToken, file_) == nullptr) {
      return;
    }
  }

  Node* typeAnnotation = decl->type();
  if (typeAnnotation != nullptr || decl->body() == nullptr) {
    return;
  }

  Signature* signature = checker_->getSignatureFromDeclaration(decl);
  if (signature == nullptr) {
    return;
  }

  checker::TypePredicate* typePredicate = checker_->getTypePredicateOfSignature(signature);

  if (typePredicate != nullptr && typePredicate->t != nullptr) {
    std::string hintParts = typePredicateToInlayHintParts(typePredicate);
    addTypeHints(hintParts, getTypeAnnotationPosition(decl));
    return;
  }

  Type* returnType = checker_->getReturnTypeOfSignature(signature);
  if (isModuleReferenceType(returnType)) {
    return;
  }

  std::string hintParts = typeToInlayHintParts(returnType);
  addTypeHints(hintParts, getTypeAnnotationPosition(decl));
}

void InlayHintState::visitCallOrNewExpression(Node* expr) {
  std::span<Node* const> args = expr->arguments();
  if (args.empty()) {
    return;
  }

  Signature* signature = checker_->getResolvedSignature(expr, nullptr, checker::CheckMode::Normal);
  if (signature == nullptr) {
    return;
  }

  // A spread makes the effective argument count unknown, but explicit arguments after the last spread still have a
  // known offset from the end.
  int argumentCount = static_cast<int>(args.size());
  int lastSpreadIndex = -1;
  for (size_t i = 0; i < args.size(); i++) {
    if (ast::isSpreadElement(ast::skipParentheses(args[i]))) {
      argumentCount = -1;
      lastSpreadIndex = static_cast<int>(i);
    }
  }
  int signatureParamPos = 0;
  bool hasUncertainTupleSpread = false;
  for (size_t i = 0; i < args.size(); i++) {
    Node* originalArg = args[i];
    Node* arg = ast::skipParentheses(originalArg);
    int spreadArgs = 0;
    bool skipSpreadHint = false;
    if (ast::isSpreadElement(arg)) {
      Type* spreadType = checker_->getTypeAtLocation(arg->expression());
      if (checker::isTupleType(spreadType)) {
        checker::TupleType* tupleType = spreadType->target()->asTupleType();
        spreadArgs = getRequiredTupleElementCount(tupleType);
        // Optional or variable tuple elements make subsequent positional hints ambiguous.
        hasUncertainTupleSpread =
            hasUncertainTupleSpread || spreadArgs < static_cast<int>(tupleType->elementInfos.size());
        skipSpreadHint = tupleType->fixedLength == 0;
      }
    }
    if (shouldShowLiteralParameterNameHintsOnly(preferences_) && !isHintableLiteral(arg)) {
      signatureParamPos++;
      continue;
    }
    if (skipSpreadHint) {
      continue;
    }

    int offsetFromEnd = -1;
    if (lastSpreadIndex >= 0 && static_cast<int>(i) > lastSpreadIndex) {
      offsetFromEnd = static_cast<int>(args.size() - i);
    }
    std::optional<ParameterInfo> identifierInfo =
        getParameterIdentifierInfoAtPosition(signature, signatureParamPos, argumentCount, offsetFromEnd,
                                             hasUncertainTupleSpread && !ast::isSpreadElement(arg));
    signatureParamPos = signatureParamPos + (spreadArgs > 0 ? spreadArgs : 1);
    if (!identifierInfo) {
      continue;
    }

    const std::string& parameterName = identifierInfo->name;
    bool isFirstVariadicArgument = identifierInfo->isRestParameter;
    bool parameterNameNotSameAsArgument =
        core::isTrue(preferences_.includeInlayParameterNameHintsWhenArgumentMatchesName) ||
        !identifierOrAccessExpressionPostfixMatchesParameterName(arg, parameterName);
    if (!parameterNameNotSameAsArgument && !isFirstVariadicArgument) {
      continue;
    }

    if (leadingCommentsContainsParameterName(arg, parameterName)) {
      continue;
    }

    addParameterHints(parameterName, astnav::getStartOfNode(originalArg, file_, false /*includeJSDoc*/),
                      isFirstVariadicArgument);
  }
}

void InlayHintState::visitEnumMember(Node* member) {
  if (member->initializer() != nullptr) {
    return;
  }

  evaluator::Value enumValue = checker_->getConstantValue(member);
  if (!std::holds_alternative<std::monostate>(enumValue)) {
    addEnumMemberValueHints(checker_->valueToString(enumValue), member->end());
  }
}

void InlayHintState::visitVariableLikeDeclaration(Node* decl) {
  if ((decl->initializer() == nullptr &&
       !(ast::isPropertyDeclaration(decl) &&
         !core::hasFlag(checker_->getTypeAtLocation(decl)->flags, checker::TypeFlags::Any))) ||
      ast::isBindingPattern(decl->name()) || (ast::isVariableDeclaration(decl) && !isHintableDeclaration(decl))) {
    return;
  }

  Node* typeAnnotation = decl->type();
  if (typeAnnotation != nullptr) {
    return;
  }

  Type* declarationType = checker_->getTypeAtLocation(decl);
  if (isModuleReferenceType(declarationType)) {
    return;
  }

  std::string hintText = typeToInlayHintParts(declarationType);
  if (!core::isTrue(preferences_.includeInlayVariableTypeHintsWhenTypeMatchesName) &&
      !ast::isComputedPropertyName(decl->name()) &&
      stringutil::equateStringCaseInsensitive(decl->name()->text(), hintText)) {
    return;
  }
  addTypeHints(hintText, decl->name()->end());
}

void InlayHintState::visitFunctionLikeForParameterType(Node* node) {
  Signature* signature = checker_->getSignatureFromDeclaration(node);
  if (signature == nullptr) {
    return;
  }

  size_t pos = 0;
  for (Node* param : node->parameters()) {
    if (isHintableDeclaration(param)) {
      ast::Symbol* symbol =
          ast::isThisParameter(param) ? checker_->signatureThisParameter(signature) : signature->parameters[pos];
      addParameterTypeHint(param, symbol);
    }
    if (ast::isThisParameter(param)) {
      continue;
    }
    pos++;
  }
}

void InlayHintState::addParameterTypeHint(Node* node, ast::Symbol* symbol) {
  Node* typeAnnotation = node->type();
  if (typeAnnotation != nullptr || symbol == nullptr) {
    return;
  }
  std::optional<std::string> typeHints = getParameterDeclarationTypeHints(symbol);
  if (!typeHints) {
    return;
  }
  int32_t pos = node->questionToken() != nullptr ? node->questionToken()->end() : node->name()->end();
  addTypeHints(*typeHints, pos);
}

std::optional<std::string> InlayHintState::getParameterDeclarationTypeHints(ast::Symbol* symbol) {
  Node* valueDeclaration = symbol->valueDeclaration();
  if (valueDeclaration == nullptr || !ast::isParameterDeclaration(valueDeclaration)) {
    return std::nullopt;
  }

  Type* signatureParamType = checker_->getTypeOfSymbolAtLocation(symbol, valueDeclaration);
  if (isModuleReferenceType(signatureParamType)) {
    return std::nullopt;
  }

  return typeToInlayHintParts(signatureParamType);
}

std::string InlayHintState::printTypeNode(Node* typeNode, printer::EmitContext& emitContext) {
  printer::Printer p(printer::PrinterOptions{}, &emitContext);
  printer::SingleLineStringWriter writer;
  p.write(typeNode, file_, &writer);
  return writer.string();
}

std::string InlayHintState::typeToInlayHintParts(Type* t) {
  nodebuilder::Flags flags = nodebuilder::Flags::IgnoreErrors | nodebuilder::Flags::AllowUniqueESSymbolType |
                             nodebuilder::Flags::UseAliasDefinedOutsideCurrentScope;
  printer::EmitContext emitContext;
  Node* typeNode = checker_->typeToTypeNode(t, nullptr /*enclosingDeclaration*/, flags, emitContext);
  TSPP_ASSERT(typeNode != nullptr, "should always get typenode");
  return printTypeNode(typeNode, emitContext);
}

std::string InlayHintState::typePredicateToInlayHintParts(checker::TypePredicate* typePredicate) {
  nodebuilder::Flags flags = nodebuilder::Flags::IgnoreErrors | nodebuilder::Flags::AllowUniqueESSymbolType |
                             nodebuilder::Flags::UseAliasDefinedOutsideCurrentScope;
  printer::EmitContext emitContext;
  Node* typeNode =
      checker_->typePredicateToTypePredicateNode(typePredicate, nullptr /*enclosingDeclaration*/, flags, emitContext);
  TSPP_ASSERT(typeNode != nullptr, "should always get typePredicateNode");
  return printTypeNode(typeNode, emitContext);
}

void InlayHintState::addTypeHints(const std::string& hint, int32_t position) {
  result.push_back(InlayHint{.label = ": " + hint, .position = position});
}

void InlayHintState::addEnumMemberValueHints(const std::string& text, int32_t position) {
  result.push_back(InlayHint{.label = "= " + text, .position = position});
}

void InlayHintState::addParameterHints(std::string_view text, int32_t position, bool isFirstVariadicArgument) {
  std::string hintText = (isFirstVariadicArgument ? "..." : "") + std::string(text);
  result.push_back(InlayHint{.label = hintText + ":", .position = position});
}

bool isAnyInlayHintEnabled(const lsutil::InlayHintsPreferences& preferences) {
  return preferences.includeInlayParameterNameHints != IncludeInlayParameterNameHints::None ||
         core::isTrue(preferences.includeInlayFunctionParameterTypeHints) ||
         core::isTrue(preferences.includeInlayVariableTypeHints) ||
         core::isTrue(preferences.includeInlayPropertyDeclarationTypeHints) ||
         core::isTrue(preferences.includeInlayFunctionLikeReturnTypeHints) ||
         core::isTrue(preferences.includeInlayEnumMemberValueHints);
}

bool shouldShowParameterNameHints(const lsutil::InlayHintsPreferences& preferences) {
  return preferences.includeInlayParameterNameHints == IncludeInlayParameterNameHints::Literals ||
         preferences.includeInlayParameterNameHints == IncludeInlayParameterNameHints::All;
}

bool shouldShowLiteralParameterNameHintsOnly(const lsutil::InlayHintsPreferences& preferences) {
  return preferences.includeInlayParameterNameHints == IncludeInlayParameterNameHints::Literals;
}

// node is FunctionDeclaration | ArrowFunction | FunctionExpression | MethodDeclaration | GetAccessor
bool isSignatureSupportingReturnAnnotation(Node* node) {
  return ast::isArrowFunction(node) || ast::isFunctionExpression(node) || ast::isFunctionDeclaration(node) ||
         ast::isMethodDeclaration(node) || ast::isGetAccessorDeclaration(node);
}

bool isHintableDeclaration(Node* node) {
  if ((ast::isPartOfParameterDeclaration(node) || (ast::isVariableDeclaration(node) && ast::isVarConst(node))) &&
      node->initializer() != nullptr) {
    Node* initializer = ast::skipParentheses(node->initializer());
    return !(isHintableLiteral(initializer) || ast::isNewExpression(initializer) ||
             ast::isObjectLiteralExpression(initializer) || ast::isAssertionExpression(initializer));
  }
  return true;
}

bool isHintableLiteral(Node* node) {
  switch (node->kind) {
    case Kind::PrefixUnaryExpression: {
      Node* operand = node->asPrefixUnaryExpression()->operand;
      return ast::isLiteralExpression(operand) ||
             (ast::isIdentifier(operand) && ast::isInfinityOrNaNString(operand->text()));
    }
    case Kind::TrueKeyword:
    case Kind::FalseKeyword:
    case Kind::NullKeyword:
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::TemplateExpression:
      return true;
    case Kind::Identifier: {
      std::string_view name = node->text();
      return name == "undefined" || ast::isInfinityOrNaNString(name);
    }
    default:
      return ast::isLiteralExpression(node);
  }
}

bool isModuleReferenceType(Type* t) {
  ast::Symbol* symbol = t->symbol;
  return symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::Module);
}

std::optional<ParameterInfo> InlayHintState::getParameterIdentifierInfoAtPosition(Signature* signature, int pos,
                                                                                  int argumentCount, int offsetFromEnd,
                                                                                  bool uncertainTupleSpread) {
  std::span<ast::Symbol* const> parameters = signature->parameters;
  int paramCount = static_cast<int>(parameters.size()) - (signature->hasRestParameter() ? 1 : 0);
  if (pos < paramCount) {
    // In g(a, b?, ...rest), g(...x, "end") can't assign "end" to b when x is [number, number?].
    if (uncertainTupleSpread) {
      return std::nullopt;
    }
    ast::Symbol* param = parameters[pos];
    Node* paramId = getParameterDeclarationIdentifier(param);
    if (paramId == nullptr) {
      return std::nullopt;
    }
    return ParameterInfo{.parameter = paramId, .name = std::string(paramId->text()), .isRestParameter = false};
  }

  ast::Symbol* restParameter = nullptr;
  Node* restId = nullptr;
  if (paramCount < static_cast<int>(parameters.size())) {
    restParameter = parameters[paramCount];
    restId = getParameterDeclarationIdentifier(restParameter);
  }
  if (restId == nullptr) {
    return std::nullopt;
  }

  Type* restType = checker_->getTypeOfSymbol(restParameter);
  if (checker::isTupleType(restType)) {
    checker::TupleType* tupleType = restType->target()->asTupleType();
    int elementCount = static_cast<int>(tupleType->elementInfos.size());
    int index = pos - paramCount;
    int restArgumentCount = argumentCount - paramCount;
    int firstVariableIndex = tupleType->fixedLength;
    int trailingFixedCount = checker::getEndElementCount(tupleType, checker::ElementFlags::Fixed);
    // Optional trailing elements may be omitted, so only required ones can be aligned from the end.
    int requiredTrailingCount = checker::getEndElementCount(tupleType, checker::ElementFlags::Required);
    // With [...head: T, first?: number], optional<T>(...x, 1) might consume 1 in T.
    if (uncertainTupleSpread && (offsetFromEnd <= 0 || offsetFromEnd > requiredTrailingCount)) {
      return std::nullopt;
    }
    int variableCount = elementCount - firstVariableIndex - trailingFixedCount;
    if (trailingFixedCount > 0 && variableCount > 0) {
      if (offsetFromEnd > 0 && offsetFromEnd <= requiredTrailingCount) {
        // In [...middle: string[], last: string], f(...xs, "end") has a known last argument.
        index = elementCount - offsetFromEnd;
      } else if (offsetFromEnd > trailingFixedCount) {
        // In f(...xs, "middle", "end"), "middle" cannot be the trailing last element.
        return std::nullopt;
      } else if (argumentCount >= 0 && restArgumentCount >= firstVariableIndex + trailingFixedCount) {
        // With no spread, [...middle: string[], last: string] assigns the last argument to last.
        int trailingStart = restArgumentCount - trailingFixedCount;
        if (index >= trailingStart) {
          // fn(true, 1, "a", "b", "end") associates "end" with last, not middle.
          index = elementCount - (restArgumentCount - index);
        } else if (index >= firstVariableIndex && (variableCount > 1 || index > firstVariableIndex)) {
          // In [...middle: string[], last: string], only the first middle argument gets a hint; with multiple
          // variadics, none can be assigned to a particular rest element.
          return std::nullopt;
        }
      }
    }
    if (index < elementCount) {
      if (Node* associatedName = tupleType->elementInfos[index].labeledDeclaration; associatedName != nullptr) {
        TSPP_ASSERT(ast::isIdentifier(associatedName->name()), "inlay hints: a tuple label that is not a name");
        bool isRestTupleElement = ast::isNamedTupleMember(associatedName)
                                      ? associatedName->asNamedTupleMember()->dotDotDotToken != nullptr
                                      : associatedName->asParameterDeclaration()->dotDotDotToken != nullptr;
        return ParameterInfo{.parameter = associatedName->name(),
                             .name = std::string(associatedName->name()->text()),
                             .isRestParameter = isRestTupleElement};
      }
    }

    return std::nullopt;
  }

  // In g(...x, "end") with x: [number, number?], the rest position of "end" is uncertain.
  if (uncertainTupleSpread) {
    return std::nullopt;
  }
  if (pos == paramCount) {
    return ParameterInfo{.parameter = restId, .name = std::string(restParameter->name()), .isRestParameter = true};
  }
  return std::nullopt;
}

Node* getParameterDeclarationIdentifier(ast::Symbol* symbol) {
  if (symbol->valueDeclaration() != nullptr && ast::isParameterDeclaration(symbol->valueDeclaration()) &&
      ast::isIdentifier(symbol->valueDeclaration()->name())) {
    return symbol->valueDeclaration()->name();
  }
  return nullptr;
}

bool identifierOrAccessExpressionPostfixMatchesParameterName(Node* expr, std::string_view parameterName) {
  if (ast::isIdentifier(expr)) {
    return expr->text() == parameterName;
  }
  if (ast::isPropertyAccessExpression(expr)) {
    return expr->name()->text() == parameterName;
  }
  return false;
}

bool InlayHintState::leadingCommentsContainsParameterName(Node* node, std::string_view name) {
  if (!scanner::isIdentifierText(name, file_->languageVariant)) {
    return false;
  }

  std::string_view fileText = file_->text;
  for (const ast::CommentRange& r : getLeadingCommentRangesOfNode(node, file_)) {
    std::string_view commentText = gostd::strings::trimFunc(fileText.substr(r.pos(), r.end() - r.pos()), [](Rune ch) {
      return gostd::unicode::isSpace(ch) || ch == '/' || ch == '*';
    });
    if (commentText == name) {
      return true;
    }
  }

  return false;
}

int32_t InlayHintState::getTypeAnnotationPosition(Node* decl) {
  if (Node* closeParenToken = astnav::findChildOfKind(decl, Kind::CloseParenToken, file_); closeParenToken != nullptr) {
    return closeParenToken->end();
  }
  return decl->parameterList()->end();
}

}  // namespace

}  // namespace tspp::ls
