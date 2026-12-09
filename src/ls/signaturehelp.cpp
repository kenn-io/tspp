// Port of tsc/internal/ls/signaturehelp.go: the signatures of the call, type argument list or contextually typed
// function around a position.
//
// Requests carry no trigger context (Go's nil SignatureHelpContext) and clients announce no capabilities, so the
// active parameter goes on the result and documentation is plain text.

#include <algorithm>
#include <string>

#include "ast/ast.hpp"
#include "ast/utilities.hpp"
#include "astnav/tokens.hpp"
#include "checker/nodebuilder.hpp"
#include "compiler/compiler.hpp"
#include "ls/languageservice.hpp"
#include "printer/emitcontext.hpp"
#include "printer/printer.hpp"
#include "printer/singlelinestringwriter.hpp"
#include "scanner/scanner.hpp"

namespace tspp::ls {

using ast::Kind;
using ast::Node;
using checker::Checker;
using checker::Signature;
using checker::Type;

namespace {

constexpr nodebuilder::Flags signatureHelpNodeBuilderFlags = nodebuilder::Flags::OmitParameterModifiers |
                                                             nodebuilder::Flags::IgnoreErrors |
                                                             nodebuilder::Flags::UseAliasDefinedOutsideCurrentScope;

// Go's invocation: exactly one of a call, a type argument list or a contextually typed function.
struct Invocation {
  enum class Kind { Call, TypeArgs, Contextual } kind = Kind::Call;
  Node* node = nullptr;            // the call (Call) or the starting token (Contextual)
  Node* called = nullptr;          // TypeArgs: the identifier being called
  Signature* signature = nullptr;  // Contextual
  ast::Symbol* symbol = nullptr;   // Contextual
};

struct ArgumentListInfo {
  bool isTypeParameterList = false;
  Invocation invocation;
  core::TextRange argumentsSpan;
  int argumentIndex = 0;
  // argumentCount is the *apparent* number of arguments.
  int argumentCount = 0;
};

struct SignatureHelpParameterInfo {
  std::string label;
  bool isRest = false;
  bool isOptional = false;
};

struct SignatureInfo {
  std::string label;
  std::optional<std::string> documentation;
  std::vector<SignatureHelpParameterInfo> parameters;
  bool isVariadic = false;
};

struct SignatureHelpItemInfo {
  bool isVariadic = false;
  std::vector<SignatureHelpParameterInfo> parameters;
  DisplayPartsWriter writer;
};

struct CandidateOrTypeInfo {
  bool isCandidateInfo = false;
  std::vector<Signature*> candidates;
  Signature* resolvedSignature = nullptr;
  ast::Symbol* typeInfo = nullptr;
};

std::string printNode(printer::Printer& p, Node* node, ast::SourceFile* sourceFile) {
  printer::SingleLineStringWriter writer;
  p.write(node, sourceFile, &writer);
  return writer.string();
}

std::optional<SignatureHelp> createTypeHelpItems(ast::Symbol* symbol, const ArgumentListInfo& argumentInfo,
                                                 ast::SourceFile* sourceFile, Checker* c);
SignatureInfo getTypeHelpItem(ast::Symbol* symbol, std::span<Type* const> typeParameter, Node* enclosingDeclaration,
                              ast::SourceFile* sourceFile, Checker* c);
std::optional<SignatureHelp> createJSSignatureHelpItems(const ArgumentListInfo& argumentInfo,
                                                        compiler::Program* program, Checker* c);
std::optional<SignatureHelp> findSignatureHelpFromNamedDeclarations(ast::SourceFile* sourceFile, std::string_view name,
                                                                    const ArgumentListInfo& argumentInfo, Checker* c);
std::optional<SignatureHelp> createSignatureHelpItems(std::span<Signature* const> candidates,
                                                      Signature* resolvedSignature,
                                                      const ArgumentListInfo& argumentInfo, ast::SourceFile* sourceFile,
                                                      Checker* c, bool useFullPrefix);
std::optional<uint32_t> computeActiveParameter(const SignatureInfo& sig, int argumentIndex);
std::vector<SignatureInfo> getSignatureHelpItem(Signature* candidate, bool isTypeParameterList,
                                                const std::string& callTargetSymbol, Node* enclosingDeclaration,
                                                ast::SourceFile* sourceFile, Checker* c);
DisplayPartsWriter returnTypeToDisplayParts(Signature* candidateSignature, Checker* c, Node* enclosingDeclaration,
                                            ast::SourceFile* sourceFile, printer::EmitContext& emitContext);
std::vector<SignatureHelpItemInfo> itemInfoForTypeParameters(Signature* candidateSignature, Checker* c,
                                                             Node* enclosingDeclaration, ast::SourceFile* sourceFile,
                                                             printer::EmitContext& emitContext);
std::vector<SignatureHelpItemInfo> itemInfoForParameters(Signature* candidateSignature, Checker* c,
                                                         Node* enclosingDeclaration, ast::SourceFile* sourceFile,
                                                         printer::EmitContext& emitContext);
SignatureHelpParameterInfo createSignatureHelpParameterFromLabel(ast::Symbol* parameter, std::string label, Checker* c);
SignatureHelpParameterInfo createSignatureHelpParameterForParameter(ast::Symbol* parameter, Node* enclosingDeclaration,
                                                                    checker::NodeBuilder& builder, printer::Printer& p,
                                                                    ast::SourceFile* sourceFile, Checker* c);
SignatureHelpParameterInfo createSignatureHelpParameterForTypeParameter(Type* t, ast::SourceFile* sourceFile,
                                                                        Node* enclosingDeclaration,
                                                                        checker::NodeBuilder& builder,
                                                                        printer::Printer& p);
Node* getEnclosingDeclarationFromInvocation(const Invocation& invocation);
Node* getExpressionFromInvocation(const ArgumentListInfo& argumentInfo);
std::optional<CandidateOrTypeInfo> getCandidateOrTypeInfo(const ArgumentListInfo& info, Checker* c,
                                                          ast::SourceFile* sourceFile, Node* startingToken,
                                                          bool onlyUseSyntacticOwners);
bool isSyntacticOwner(Node* startingToken, Node* node, ast::SourceFile* sourceFile);
bool containsPrecedingToken(Node* startingToken, ast::SourceFile* sourceFile, Node* container);
std::optional<ArgumentListInfo> getContainingArgumentInfo(Node* node, ast::SourceFile* sourceFile, Checker* c,
                                                          bool isManuallyInvoked, int32_t position);
std::optional<ArgumentListInfo> getImmediatelyContainingArgumentOrContextualParameterInfo(Node* node, int32_t position,
                                                                                          ast::SourceFile* sourceFile,
                                                                                          Checker* c);
std::optional<ArgumentListInfo> getImmediatelyContainingArgumentInfo(Node* node, int32_t position,
                                                                     ast::SourceFile* sourceFile, Checker* c);
int getArgumentIndexForTemplatePiece(int spanIndex, Node* node, int32_t position, ast::SourceFile* sourceFile);
Node* getAdjustedNode(Node* node);
int getSpreadElementCount(Node* node, Checker* c);
int getArgumentIndex(Node* node, ast::NodeList* arguments, ast::SourceFile* sourceFile, Checker* c);
int getArgumentCount(Node* node, ast::NodeList* arguments, ast::SourceFile* sourceFile, Checker* c);
int getArgumentIndexOrCount(std::span<Node* const> arguments, Node* node, Checker* c);
struct ArgumentOrParameterListInfo {
  ast::NodeList* list = nullptr;
  int argumentIndex = 0;
  int argumentCount = 0;
  core::TextRange argumentsSpan;
};
std::optional<ArgumentOrParameterListInfo> getArgumentOrParameterListInfo(Node* node, ast::SourceFile* sourceFile,
                                                                          Checker* c);
core::TextRange getApplicableSpanForArguments(ast::NodeList* argumentList, Node* node, ast::SourceFile* sourceFile);
int32_t ensureMinimumSpanSize(int32_t start, int32_t end);
struct ArgumentOrParameterListAndIndex {
  ast::NodeList* list = nullptr;
  int argumentIndex = 0;
};
std::optional<ArgumentOrParameterListAndIndex> getArgumentOrParameterListAndIndex(Node* node,
                                                                                  ast::SourceFile* sourceFile,
                                                                                  Checker* c);
ast::NodeList* getChildListThatStartsWithOpenerToken(Node* parent, Node* openerToken);
std::optional<ArgumentListInfo> tryGetParameterInfo(Node* startingToken, ast::SourceFile* sourceFile, Checker* c);
ast::Symbol* chooseBetterSymbol(ast::Symbol* s);
struct ContextualSignatureLocationInfo {
  Type* contextualType = nullptr;
  int argumentIndex = 0;
  int argumentCount = 0;
  core::TextRange argumentsSpan;
};
std::optional<ContextualSignatureLocationInfo> getContextualSignatureLocationInfo(Node* node,
                                                                                  ast::SourceFile* sourceFile,
                                                                                  Checker* c);
Node* getHighestBinary(Node* b);
int countBinaryExpressionParameters(Node* b);
std::vector<Node*> getTokenFromNodeList(ast::NodeList* nodeList, Node* nodeListParent, ast::SourceFile* sourceFile);
ArgumentListInfo getArgumentListInfoForTemplate(Node* tagExpression, int argumentIndex, ast::SourceFile* sourceFile);
core::TextRange getApplicableRangeForTaggedTemplate(Node* taggedTemplate, ast::SourceFile* sourceFile);

SignatureHelp toSignatureHelp(std::vector<SignatureInfo> items, uint32_t activeSignature,
                              std::optional<uint32_t> activeParameter) {
  SignatureHelp help;
  for (SignatureInfo& item : items) {
    SignatureInformation info;
    info.label = std::move(item.label);
    info.documentation = std::move(item.documentation);
    info.isVariadic = item.isVariadic;
    for (SignatureHelpParameterInfo& p : item.parameters) {
      info.parameters.push_back({std::move(p.label), p.isRest, p.isOptional});
    }
    help.signatures.push_back(std::move(info));
  }
  help.activeSignature = activeSignature;
  help.activeParameter = activeParameter;
  return help;
}

}  // namespace

std::optional<SignatureHelp> LanguageService::provideSignatureHelp(ast::SourceFile* file, int32_t position) {
  return getSignatureHelpItems(position, file);
}

std::optional<SignatureHelp> LanguageService::getSignatureHelpItems(int32_t position, ast::SourceFile* sourceFile) {
  Checker* typeChecker = &program_->getTypeCheckerForFile(sourceFile);

  // Decide whether to show signature help
  Node* startingToken = astnav::findPrecedingToken(sourceFile, position);
  if (startingToken == nullptr) {
    // We are at the beginning of the file
    return std::nullopt;
  }

  // Go emulates VS Code's toTsTriggerReason from the request's context. Requests here carry none, which Go maps to
  // no trigger reason: neither typed (so owners need not be syntactic) nor manually invoked.
  bool onlyUseSyntacticOwners = false;
  bool isManuallyInvoked = false;

  // Bail out quickly in the middle of a string or comment, don't provide signature help unless the user explicitly
  // requested it.
  if (onlyUseSyntacticOwners && (isInString(sourceFile, position, startingToken) ||
                                 isInComment(sourceFile, position, startingToken).has_value())) {
    return std::nullopt;
  }

  std::optional<ArgumentListInfo> argumentInfo =
      getContainingArgumentInfo(startingToken, sourceFile, typeChecker, isManuallyInvoked, position);
  if (!argumentInfo) {
    return std::nullopt;
  }

  // Extra syntactic and semantic filtering of signature help
  std::optional<CandidateOrTypeInfo> candidateInfo =
      getCandidateOrTypeInfo(*argumentInfo, typeChecker, sourceFile, startingToken, onlyUseSyntacticOwners);

  if (!candidateInfo) {
    // For JS files, try a fallback that searches all source files for declarations with matching names that have
    // call signatures. This is a heuristic for untyped JS code.
    if (ast::isSourceFileJS(sourceFile)) {
      return createJSSignatureHelpItems(*argumentInfo, program_, typeChecker);
    }
    return std::nullopt;
  }

  if (candidateInfo->isCandidateInfo) {
    return createSignatureHelpItems(candidateInfo->candidates, candidateInfo->resolvedSignature, *argumentInfo,
                                    sourceFile, typeChecker, onlyUseSyntacticOwners);
  }
  return createTypeHelpItems(candidateInfo->typeInfo, *argumentInfo, sourceFile, typeChecker);
}

namespace {

std::optional<SignatureHelp> createTypeHelpItems(ast::Symbol* symbol, const ArgumentListInfo& argumentInfo,
                                                 ast::SourceFile* sourceFile, Checker* c) {
  std::vector<Type*> typeParameters = c->getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(symbol);
  if (typeParameters.empty()) {
    return std::nullopt;
  }
  SignatureInfo item = getTypeHelpItem(symbol, typeParameters,
                                       getEnclosingDeclarationFromInvocation(argumentInfo.invocation), sourceFile, c);

  // Clients without per-signature active parameter support get it on the result.
  std::optional<uint32_t> activeParameter;
  if (!item.parameters.empty()) {
    activeParameter = static_cast<uint32_t>(argumentInfo.argumentIndex);
  }
  item.documentation.reset();
  std::vector<SignatureInfo> items;
  items.push_back(std::move(item));
  return toSignatureHelp(std::move(items), 0, activeParameter);
}

SignatureInfo getTypeHelpItem(ast::Symbol* symbol, std::span<Type* const> typeParameter, Node* enclosingDeclaration,
                              ast::SourceFile* sourceFile, Checker* c) {
  printer::EmitContext emitContext;
  checker::NodeBuilder builder(c, &emitContext);
  printer::Printer p(printer::PrinterOptions{}, &emitContext);

  std::vector<SignatureHelpParameterInfo> parameters;
  for (Type* typeParam : typeParameter) {
    parameters.push_back(
        createSignatureHelpParameterForTypeParameter(typeParam, sourceFile, enclosingDeclaration, builder, p));
  }

  // Creating display label
  std::string displayParts = c->symbolToString(symbol);
  if (!parameters.empty()) {
    displayParts += scanner::tokenToString(Kind::LessThanToken);
    for (size_t i = 0; i < parameters.size(); i++) {
      if (i > 0) {
        displayParts += ", ";
      }
      displayParts += parameters[i].label;
    }
    displayParts += scanner::tokenToString(Kind::GreaterThanToken);
  }

  return SignatureInfo{.label = std::move(displayParts), .parameters = std::move(parameters), .isVariadic = false};
}

// A fallback for JavaScript files when normal signature help doesn't produce results. It searches all source files
// for declarations with matching names that have call signatures.
std::optional<SignatureHelp> createJSSignatureHelpItems(const ArgumentListInfo& argumentInfo,
                                                        compiler::Program* program, Checker* c) {
  if (argumentInfo.invocation.kind == Invocation::Kind::Contextual) {
    return std::nullopt;
  }
  // See if we can find some symbol with the call expression name that has call signatures.
  Node* expression = getExpressionFromInvocation(argumentInfo);
  if (!ast::isPropertyAccessExpression(expression)) {
    return std::nullopt;
  }
  std::string_view name = expression->asPropertyAccessExpression()->name()->text();
  if (name.empty()) {
    return std::nullopt;
  }

  for (ast::SourceFile* sf : program->getSourceFiles()) {
    if (std::optional<SignatureHelp> result = findSignatureHelpFromNamedDeclarations(sf, name, argumentInfo, c)) {
      return result;
    }
  }
  return std::nullopt;
}

std::optional<SignatureHelp> findSignatureHelpFromNamedDeclarations(ast::SourceFile* sourceFile, std::string_view name,
                                                                    const ArgumentListInfo& argumentInfo, Checker* c) {
  std::optional<SignatureHelp> result;
  std::function<bool(Node*)> visit = [&](Node* node) -> bool {
    if (result) {
      return true;
    }
    if (ast::getDeclarationName(node) == name) {
      if (ast::Symbol* symbol = ast::nodeSymbol(node); symbol != nullptr) {
        if (Type* t = c->getTypeOfSymbolAtLocation(symbol, node); t != nullptr) {
          if (std::span<Signature* const> callSignatures = c->getCallSignatures(t); !callSignatures.empty()) {
            result = createSignatureHelpItems(callSignatures, callSignatures[0], argumentInfo, sourceFile, c,
                                              true /*useFullPrefix*/);
            if (result) {
              return true;
            }
          }
        }
      }
    }
    node->forEachChild([&](Node* child) { return visit(child); });
    return result.has_value();
  };
  visit(sourceFile);
  return result;
}

std::optional<SignatureHelp> createSignatureHelpItems(std::span<Signature* const> candidates,
                                                      Signature* resolvedSignature,
                                                      const ArgumentListInfo& argumentInfo, ast::SourceFile* sourceFile,
                                                      Checker* c, bool useFullPrefix) {
  Node* enclosingDeclaration = getEnclosingDeclarationFromInvocation(argumentInfo.invocation);
  if (enclosingDeclaration == nullptr) {
    return std::nullopt;
  }
  ast::Symbol* callTargetSymbol = nullptr;
  if (argumentInfo.invocation.kind == Invocation::Kind::Contextual) {
    callTargetSymbol = argumentInfo.invocation.symbol;
  } else {
    callTargetSymbol = c->getSymbolAtLocation(getExpressionFromInvocation(argumentInfo));
    if (callTargetSymbol == nullptr && useFullPrefix && resolvedSignature->declaration != nullptr) {
      callTargetSymbol = ast::nodeSymbol(resolvedSignature->declaration);
    }
  }

  std::string callTargetDisplayParts;
  // A contextual signature for an anonymous inline function type (e.g. a callback argument) has a synthetic symbol
  // whose name is an internal marker such as "\xFEtype". There is no meaningful name to show, so render the
  // signature with no prefix (as we already do when there is no call target symbol) rather than leaking the internal
  // name.
  if (callTargetSymbol != nullptr && !callTargetSymbol->name().starts_with(ast::internalSymbolNamePrefix)) {
    if (useFullPrefix) {
      callTargetDisplayParts = c->symbolToStringEx(callTargetSymbol, sourceFile, ast::SymbolFlags::None,
                                                   checker::SymbolFormatFlags::UseAliasDefinedOutsideCurrentScope);
    } else {
      callTargetDisplayParts = c->symbolToString(callTargetSymbol);
    }
  }
  std::vector<std::vector<SignatureInfo>> items;
  for (Signature* candidateSignature : candidates) {
    items.push_back(getSignatureHelpItem(candidateSignature, argumentInfo.isTypeParameterList, callTargetDisplayParts,
                                         enclosingDeclaration, sourceFile, c));
  }

  int selectedItemIndex = 0;
  int itemSeen = 0;
  for (size_t i = 0; i < items.size(); i++) {
    const std::vector<SignatureInfo>& item = items[i];
    if (candidates[i] == resolvedSignature) {
      selectedItemIndex = itemSeen;
      if (item.size() > 1) {
        int count = 0;
        for (const SignatureInfo& j : item) {
          if (j.isVariadic || static_cast<int>(j.parameters.size()) >= argumentInfo.argumentCount) {
            selectedItemIndex = itemSeen + count;
            break;
          }
          count++;
        }
      }
    }
    itemSeen = itemSeen + static_cast<int>(item.size());
  }

  TSPP_ASSERT(selectedItemIndex != -1, "signature help: no selected item");
  std::vector<SignatureInfo> flattenedSignatures;
  for (std::vector<SignatureInfo>& item : items) {
    for (SignatureInfo& info : item) {
      flattenedSignatures.push_back(std::move(info));
    }
  }
  if (flattenedSignatures.empty()) {
    return std::nullopt;
  }

  // The client doesn't support per-signature active parameters, so it goes on the result.
  std::optional<uint32_t> activeParameter =
      computeActiveParameter(flattenedSignatures[selectedItemIndex], argumentInfo.argumentIndex);
  return toSignatureHelp(std::move(flattenedSignatures), static_cast<uint32_t>(selectedItemIndex), activeParameter);
}

// Calculates the active parameter index for a signature, handling variadic signatures. The client doesn't support
// null, so a rest parameter in the middle gets an out-of-range index.
std::optional<uint32_t> computeActiveParameter(const SignatureInfo& sig, int argumentIndex) {
  size_t paramCount = sig.parameters.size();
  if (paramCount == 0) {
    // No parameters, return nil (omit the field)
    return std::nullopt;
  }

  uint32_t activeParam = static_cast<uint32_t>(argumentIndex);

  if (sig.isVariadic) {
    auto firstRest = std::ranges::find_if(sig.parameters, [](const SignatureHelpParameterInfo& p) { return p.isRest; });
    if (firstRest != sig.parameters.end() && static_cast<size_t>(firstRest - sig.parameters.begin()) < paramCount - 1) {
      // Middle rest parameter - we can't accurately highlight. The client doesn't support null, so use an
      // out-of-range index (defaults to 0 per LSP spec)
      return static_cast<uint32_t>(paramCount);
    }
    // Clamp to last parameter for trailing rest parameters
    if (activeParam > static_cast<uint32_t>(paramCount - 1)) {
      activeParam = static_cast<uint32_t>(paramCount - 1);
    }
  }

  return activeParam;
}

std::vector<SignatureInfo> getSignatureHelpItem(Signature* candidate, bool isTypeParameterList,
                                                const std::string& callTargetSymbol, Node* enclosingDeclaration,
                                                ast::SourceFile* sourceFile, Checker* c) {
  printer::EmitContext emitContext;
  std::vector<SignatureHelpItemInfo> infos =
      isTypeParameterList ? itemInfoForTypeParameters(candidate, c, enclosingDeclaration, sourceFile, emitContext)
                          : itemInfoForParameters(candidate, c, enclosingDeclaration, sourceFile, emitContext);

  DisplayPartsWriter suffixDpw = returnTypeToDisplayParts(candidate, c, enclosingDeclaration, sourceFile, emitContext);

  // Generate documentation from the signature's declaration
  std::optional<std::string> documentation;
  if (Node* declaration = candidate->declaration; declaration != nullptr) {
    std::string doc =
        getDocumentationFromDeclaration(c, nullptr, declaration, nullptr, MarkupKind::PlainText, true /*commentOnly*/);
    if (!doc.empty()) {
      documentation = std::move(doc);
    }
  }

  std::vector<SignatureInfo> result;
  for (SignatureHelpItemInfo& info : infos) {
    DisplayPartsWriter labelDpw;
    if (!callTargetSymbol.empty()) {
      labelDpw.writeSymbol(callTargetSymbol, nullptr);
    }
    labelDpw.writeFrom(info.writer);
    labelDpw.writeFrom(suffixDpw);

    result.push_back(SignatureInfo{.label = labelDpw.string(),
                                   .documentation = documentation,
                                   .parameters = std::move(info.parameters),
                                   .isVariadic = info.isVariadic});
  }
  return result;
}

DisplayPartsWriter returnTypeToDisplayParts(Signature* candidateSignature, Checker* c, Node* enclosingDeclaration,
                                            ast::SourceFile* sourceFile, printer::EmitContext& emitContext) {
  DisplayPartsWriter dpw;

  // Add ": " prefix
  dpw.writePunctuation(": ");

  if (checker::TypePredicate* predicate = c->getTypePredicateOfSignature(candidateSignature); predicate != nullptr) {
    dpw.write(c->typePredicateToString(predicate));
  } else {
    Type* returnType = c->getReturnTypeOfSignature(candidateSignature);
    // Go's TypeToTypeNode builds in a fresh emit context of its own.
    printer::EmitContext typeNodeContext;
    Node* typeNode =
        c->typeToTypeNode(returnType, enclosingDeclaration, signatureHelpNodeBuilderFlags, typeNodeContext);
    if (typeNode != nullptr) {
      printer::Printer p(printer::PrinterOptions{}, &emitContext);
      dpw.write(printNode(p, typeNode, sourceFile));
    } else {
      dpw.write(c->typeToString(returnType));
    }
  }
  return dpw;
}

std::vector<SignatureHelpItemInfo> itemInfoForTypeParameters(Signature* candidateSignature, Checker* c,
                                                             Node* enclosingDeclaration, ast::SourceFile* sourceFile,
                                                             printer::EmitContext& emitContext) {
  checker::NodeBuilder builder(c, &emitContext);
  printer::Printer p(printer::PrinterOptions{}, &emitContext);

  std::span<Type* const> typeParameters = candidateSignature->target != nullptr
                                              ? candidateSignature->target->typeParameters()
                                              : candidateSignature->typeParameters();
  std::vector<SignatureHelpParameterInfo> signatureHelpTypeParameters;
  for (Type* typeParameter : typeParameters) {
    signatureHelpTypeParameters.push_back(
        createSignatureHelpParameterForTypeParameter(typeParameter, sourceFile, enclosingDeclaration, builder, p));
  }

  std::vector<SignatureHelpParameterInfo> thisParameter;
  if (candidateSignature->thisParameter() != nullptr) {
    thisParameter.push_back(createSignatureHelpParameterForParameter(candidateSignature->thisParameter(),
                                                                     enclosingDeclaration, builder, p, sourceFile, c));
  }

  // Creating type parameter display label
  DisplayPartsWriter dpw;

  dpw.writePunctuation(scanner::tokenToString(Kind::LessThanToken));
  for (size_t i = 0; i < signatureHelpTypeParameters.size(); i++) {
    if (i > 0) {
      dpw.writePunctuation(", ");
    }
    dpw.writeClassified(signatureHelpTypeParameters[i].label);
  }
  dpw.writePunctuation(scanner::tokenToString(Kind::GreaterThanToken));

  // Creating display label for parameters like, (a: string, b: number)
  std::vector<std::vector<ast::Symbol*>> lists = c->getExpandedParameters(candidateSignature, false);
  if (!lists.empty()) {
    dpw.writePunctuation(scanner::tokenToString(Kind::OpenParenToken));
  }

  std::vector<SignatureHelpItemInfo> result;
  for (const std::vector<ast::Symbol*>& parameterList : lists) {
    DisplayPartsWriter paramDpw;
    paramDpw.writeFrom(dpw);

    std::vector<SignatureHelpParameterInfo> parameters = thisParameter;
    for (size_t j = 0; j < parameterList.size(); j++) {
      ast::Symbol* param = parameterList[j];
      Node* paramNode = builder.symbolToParameterDeclaration(param, enclosingDeclaration, signatureHelpNodeBuilderFlags,
                                                             nodebuilder::InternalFlags::None, nullptr);

      if (j > 0) {
        paramDpw.writePunctuation(", ");
      }
      std::string paramLabel = printNode(p, paramNode, sourceFile);
      paramDpw.write(paramLabel);

      parameters.push_back(createSignatureHelpParameterFromLabel(param, std::move(paramLabel), c));
    }
    paramDpw.writePunctuation(scanner::tokenToString(Kind::CloseParenToken));

    // Go's result also uses the type parameters as the item's parameters.
    (void)parameters;
    result.push_back(SignatureHelpItemInfo{
        .isVariadic = false, .parameters = signatureHelpTypeParameters, .writer = std::move(paramDpw)});
  }
  return result;
}

std::vector<SignatureHelpItemInfo> itemInfoForParameters(Signature* candidateSignature, Checker* c,
                                                         Node* enclosingDeclaration, ast::SourceFile* sourceFile,
                                                         printer::EmitContext& emitContext) {
  checker::NodeBuilder builder(c, &emitContext);
  printer::Printer p(printer::PrinterOptions{}, &emitContext);

  std::vector<SignatureHelpParameterInfo> signatureHelpTypeParameters;
  for (Type* typeParameter : candidateSignature->typeParameters()) {
    signatureHelpTypeParameters.push_back(
        createSignatureHelpParameterForTypeParameter(typeParameter, sourceFile, enclosingDeclaration, builder, p));
  }

  // Creating display label for type parameters like, <T, U>
  DisplayPartsWriter dpw;

  if (!signatureHelpTypeParameters.empty()) {
    dpw.writePunctuation(scanner::tokenToString(Kind::LessThanToken));
    for (size_t i = 0; i < signatureHelpTypeParameters.size(); i++) {
      if (i > 0) {
        dpw.writePunctuation(", ");
      }
      dpw.writeClassified(signatureHelpTypeParameters[i].label);
    }
    dpw.writePunctuation(scanner::tokenToString(Kind::GreaterThanToken));
  }

  // Creating display parts for parameters. For example, (a: string, b: number)
  std::vector<std::vector<ast::Symbol*>> lists = c->getExpandedParameters(candidateSignature, false);
  if (!lists.empty()) {
    dpw.writePunctuation(scanner::tokenToString(Kind::OpenParenToken));
  }

  auto isVariadic = [&](const std::vector<ast::Symbol*>& parameterList) {
    if (!c->hasEffectiveRestParameter(candidateSignature)) {
      return false;
    }
    if (lists.size() == 1) {
      return true;
    }
    return !parameterList.empty() && parameterList.back() != nullptr &&
           core::hasFlag(parameterList.back()->checkFlags(), ast::CheckFlags::RestParameter);
  };

  std::vector<SignatureHelpItemInfo> result;
  for (const std::vector<ast::Symbol*>& parameterList : lists) {
    std::vector<SignatureHelpParameterInfo> parameters;
    DisplayPartsWriter paramDpw;
    paramDpw.writeFrom(dpw);

    for (size_t j = 0; j < parameterList.size(); j++) {
      ast::Symbol* param = parameterList[j];
      Node* paramNode = builder.symbolToParameterDeclaration(param, enclosingDeclaration, signatureHelpNodeBuilderFlags,
                                                             nodebuilder::InternalFlags::None, nullptr);

      if (j > 0) {
        paramDpw.writePunctuation(", ");
      }
      std::string paramLabel = printNode(p, paramNode, sourceFile);
      paramDpw.write(paramLabel);

      parameters.push_back(createSignatureHelpParameterFromLabel(param, std::move(paramLabel), c));
    }
    paramDpw.writePunctuation(scanner::tokenToString(Kind::CloseParenToken));

    result.push_back(SignatureHelpItemInfo{
        .isVariadic = isVariadic(parameterList), .parameters = std::move(parameters), .writer = std::move(paramDpw)});
  }
  return result;
}

// Creates a signatureHelpParameter from a pre-computed label string.
SignatureHelpParameterInfo createSignatureHelpParameterFromLabel(ast::Symbol* parameter, std::string label,
                                                                 Checker* c) {
  bool isOptional = core::hasFlag(parameter->checkFlags(), ast::CheckFlags::OptionalParameter);
  bool isRest = core::hasFlag(parameter->checkFlags(), ast::CheckFlags::RestParameter);
  if (parameter->valueDeclaration() != nullptr) {
    // Go keeps the parameter's documentation; only its checker queries matter here.
    getDocumentationFromDeclaration(c, nullptr, parameter->valueDeclaration(), nullptr, MarkupKind::PlainText,
                                    true /*commentOnly*/);
  }
  return SignatureHelpParameterInfo{.label = std::move(label), .isRest = isRest, .isOptional = isOptional};
}

SignatureHelpParameterInfo createSignatureHelpParameterForParameter(ast::Symbol* parameter, Node* enclosingDeclaration,
                                                                    checker::NodeBuilder& builder, printer::Printer& p,
                                                                    ast::SourceFile* sourceFile, Checker* c) {
  std::string display =
      printNode(p,
                builder.symbolToParameterDeclaration(parameter, enclosingDeclaration, signatureHelpNodeBuilderFlags,
                                                     nodebuilder::InternalFlags::None, nullptr),
                sourceFile);
  return createSignatureHelpParameterFromLabel(parameter, std::move(display), c);
}

SignatureHelpParameterInfo createSignatureHelpParameterForTypeParameter(Type* t, ast::SourceFile* sourceFile,
                                                                        Node* enclosingDeclaration,
                                                                        checker::NodeBuilder& builder,
                                                                        printer::Printer& p) {
  std::string display =
      printNode(p,
                builder.typeParameterToDeclaration(t, enclosingDeclaration, signatureHelpNodeBuilderFlags,
                                                   nodebuilder::InternalFlags::None, nullptr),
                sourceFile);
  return SignatureHelpParameterInfo{.label = std::move(display), .isRest = false, .isOptional = false};
}

Node* getEnclosingDeclarationFromInvocation(const Invocation& invocation) {
  switch (invocation.kind) {
    case Invocation::Kind::Call:
      return invocation.node;
    case Invocation::Kind::TypeArgs:
      return invocation.called;
    case Invocation::Kind::Contextual:
      return invocation.node;
  }
  return nullptr;
}

Node* getExpressionFromInvocation(const ArgumentListInfo& argumentInfo) {
  if (argumentInfo.invocation.kind == Invocation::Kind::Call) {
    return ast::getInvokedExpression(argumentInfo.invocation.node);
  }
  return argumentInfo.invocation.called;
}

std::optional<CandidateOrTypeInfo> getCandidateOrTypeInfo(const ArgumentListInfo& info, Checker* c,
                                                          ast::SourceFile* sourceFile, Node* startingToken,
                                                          bool onlyUseSyntacticOwners) {
  switch (info.invocation.kind) {
    case Invocation::Kind::Call: {
      if (onlyUseSyntacticOwners && !isSyntacticOwner(startingToken, info.invocation.node, sourceFile)) {
        return std::nullopt;
      }

      auto [resolvedSignature, candidates] =
          c->getResolvedSignatureForSignatureHelp(info.invocation.node, info.argumentCount);
      if (candidates.empty()) {
        return std::nullopt;
      }

      return CandidateOrTypeInfo{
          .isCandidateInfo = true, .candidates = std::move(candidates), .resolvedSignature = resolvedSignature};
    }
    case Invocation::Kind::TypeArgs: {
      Node* called = info.invocation.called;
      Node* container = ast::isIdentifier(called) ? called->parent : called;

      if (onlyUseSyntacticOwners && !containsPrecedingToken(startingToken, sourceFile, container)) {
        return std::nullopt;
      }

      std::vector<Signature*> candidates = getPossibleGenericSignatures(called, info.argumentCount, c);
      if (!candidates.empty()) {
        Signature* first = candidates[0];
        return CandidateOrTypeInfo{
            .isCandidateInfo = true, .candidates = std::move(candidates), .resolvedSignature = first};
      }

      if (ast::Symbol* symbol = c->getSymbolAtLocation(called); symbol != nullptr) {
        return CandidateOrTypeInfo{.isCandidateInfo = false, .typeInfo = symbol};
      }

      // This can happen in the case of an unresolved symbol.
      return std::nullopt;
    }
    case Invocation::Kind::Contextual:
      return CandidateOrTypeInfo{.isCandidateInfo = true,
                                 .candidates = {info.invocation.signature},
                                 .resolvedSignature = info.invocation.signature};
  }
  return std::nullopt;
}

bool isSyntacticOwner(Node* startingToken, Node* node, ast::SourceFile* sourceFile) {
  if (!ast::isCallOrNewExpression(node)) {
    return false;
  }
  std::vector<Node*> invocationChildren = getChildrenFromNonJSDocNode(node, sourceFile);
  switch (startingToken->kind) {
    case Kind::OpenParenToken:
    case Kind::CommaToken:
      return std::ranges::find(invocationChildren, startingToken) != invocationChildren.end();
    case Kind::LessThanToken:
      return containsPrecedingToken(startingToken, sourceFile, node->expression());
    default:
      return false;
  }
}

bool containsPrecedingToken(Node* startingToken, ast::SourceFile* sourceFile, Node* container) {
  int32_t pos = startingToken->pos();
  // There's a possibility that `startingToken.parent` contains only `startingToken` and missing nodes, none of which
  // are valid to be returned by `findPrecedingToken`. In that case, the preceding token we want is actually higher up
  // the tree—almost definitely the next parent, but theoretically the situation with missing nodes might be
  // happening on multiple nested levels.
  for (Node* currentParent = startingToken->parent; currentParent != nullptr; currentParent = currentParent->parent) {
    Node* precedingToken = astnav::findPrecedingTokenEx(sourceFile, pos, currentParent, true /*excludeJSDoc*/);
    if (precedingToken != nullptr) {
      return rangeContainsRange(container->loc, precedingToken->loc);
    }
  }
  return false;
}

std::optional<ArgumentListInfo> getContainingArgumentInfo(Node* node, ast::SourceFile* sourceFile, Checker* c,
                                                          bool isManuallyInvoked, int32_t position) {
  std::optional<ArgumentListInfo> firstArgumentInfo;
  for (Node* n = node; !ast::isSourceFile(n) && (isManuallyInvoked || !ast::isBlock(n)); n = n->parent) {
    // If the node is not a subspan of its parent, this is a big problem. There have been crashes that might be
    // caused by this violation.
    TSPP_ASSERT(rangeContainsRange(n->parent->loc, n->loc), "Not a subspan.");
    std::optional<ArgumentListInfo> argumentInfo =
        getImmediatelyContainingArgumentOrContextualParameterInfo(n, position, sourceFile, c);
    if (argumentInfo) {
      // For contextual invocations (e.g., arrow functions with contextual types), always return immediately without
      // checking the position. This ensures that when inside a callback's parameter list, we show the callback's
      // signature, not the outer call's signature.
      if (argumentInfo->invocation.kind == Invocation::Kind::Contextual) {
        return argumentInfo;
      }

      // Remember the first (innermost) argument info we find
      if (!firstArgumentInfo) {
        firstArgumentInfo = argumentInfo;
      }

      // If the position is at the end boundary of an argument list, keep the innermost call. This covers cases like
      // foo(bar("x"|)) where the cursor is still inside the inner invocation, just before its closing paren.
      if (argumentInfo->argumentsSpan.end() == position) {
        return argumentInfo;
      }

      // If any call's span contains the position, return it. We walk from inner to outer, so this naturally prefers
      // the innermost call when multiple calls contain the position.
      if (argumentInfo->argumentsSpan.contains(position)) {
        return argumentInfo;
      }
    }
  }

  // No call's span contains the position. Fall back to the innermost call we found. This covers boundary positions
  // that are still syntactically associated with that invocation, such as being at the end of the argument list or
  // on the close paren.
  return firstArgumentInfo;
}

std::optional<ArgumentListInfo> getImmediatelyContainingArgumentOrContextualParameterInfo(Node* node, int32_t position,
                                                                                          ast::SourceFile* sourceFile,
                                                                                          Checker* c) {
  std::optional<ArgumentListInfo> result = tryGetParameterInfo(node, sourceFile, c);
  if (!result) {
    return getImmediatelyContainingArgumentInfo(node, position, sourceFile, c);
  }
  return result;
}

// Returns relevant information for the argument list and the current argument if we are in the argument of an
// invocation; returns undefined otherwise.
std::optional<ArgumentListInfo> getImmediatelyContainingArgumentInfo(Node* node, int32_t position,
                                                                     ast::SourceFile* sourceFile, Checker* c) {
  Node* parent = node->parent;
  if (ast::isCallOrNewExpression(parent)) {
    // There are 3 cases to handle:
    //   1. The token introduces a list, and should begin a signature help session
    //   2. The token is either not associated with a list, or ends a list, so the session should end
    //   3. The token is buried inside a list, and should give signature help
    // Find out if 'node' is an argument, a type argument, or neither
    std::optional<ArgumentOrParameterListInfo> info = getArgumentOrParameterListInfo(node, sourceFile, c);
    if (!info) {
      return std::nullopt;
    }
    bool isTypeParameterList = false;
    if (ast::NodeList* parentTypeArgumentList = parent->typeArgumentList(); parentTypeArgumentList != nullptr) {
      if (parentTypeArgumentList->pos() == info->list->pos()) {
        isTypeParameterList = true;
      }
    }
    return ArgumentListInfo{.isTypeParameterList = isTypeParameterList,
                            .invocation = Invocation{.kind = Invocation::Kind::Call, .node = parent},
                            .argumentsSpan = info->argumentsSpan,
                            .argumentIndex = info->argumentIndex,
                            .argumentCount = info->argumentCount};
  }
  if (isNoSubstitutionTemplateLiteral(node) && isTaggedTemplateExpression(parent)) {
    // Check if we're actually inside the template; otherwise we'll fall out and return undefined.
    if (isInsideTemplateLiteral(node, position, sourceFile)) {
      return getArgumentListInfoForTemplate(parent, 0, sourceFile);
    }
    return std::nullopt;
  }
  if (isTemplateHead(node) && parent->parent->kind == Kind::TaggedTemplateExpression) {
    Node* tagExpression = parent->parent;

    int argumentIndex = isInsideTemplateLiteral(node, position, sourceFile) ? 0 : 1;
    return getArgumentListInfoForTemplate(tagExpression, argumentIndex, sourceFile);
  }
  if (ast::isTemplateSpan(parent) && isTaggedTemplateExpression(parent->parent->parent)) {
    Node* templateSpan = parent;
    Node* tagExpression = parent->parent->parent;

    // If we're just after a template tail, don't show signature help.
    if (isTemplateTail(node) && !isInsideTemplateLiteral(node, position, sourceFile)) {
      return std::nullopt;
    }

    int spanIndex = ast::indexOfNode(templateSpan->parent->asTemplateExpression()->templateSpans->nodes, templateSpan);
    int argumentIndex = getArgumentIndexForTemplatePiece(spanIndex, node, position, sourceFile);

    return getArgumentListInfoForTemplate(tagExpression, argumentIndex, sourceFile);
  }
  if (ast::isJsxOpeningLikeElement(parent)) {
    // Provide a signature help for JSX opening element or JSX self-closing element. This is not guarantee that
    // JSX tag-name is resolved into stateless function component. (that is done in "getSignatureHelpItems")
    int32_t attributeSpanStart = parent->attributes()->loc.pos();
    int32_t attributeSpanEnd = scanner::skipTrivia(sourceFile->text, parent->attributes()->end());
    return ArgumentListInfo{.isTypeParameterList = false,
                            .invocation = Invocation{.kind = Invocation::Kind::Call, .node = parent},
                            .argumentsSpan = core::TextRange(attributeSpanStart, attributeSpanEnd - attributeSpanStart),
                            .argumentIndex = 0,
                            .argumentCount = 1};
  }
  if (std::optional<PossibleTypeArgumentInfo> typeArgInfo = getPossibleTypeArgumentsInfo(node, sourceFile)) {
    Node* called = typeArgInfo->called;
    int nTypeArguments = typeArgInfo->nTypeArguments;
    core::TextRange argumentRange(called->loc.pos(), node->end());
    return ArgumentListInfo{.isTypeParameterList = true,
                            .invocation = Invocation{.kind = Invocation::Kind::TypeArgs, .called = called},
                            .argumentsSpan = argumentRange,
                            .argumentIndex = nTypeArguments,
                            .argumentCount = nTypeArguments + 1};
  }
  return std::nullopt;
}

// spanIndex is either the index for a given template span. This does not give appropriate results for a
// NoSubstitutionTemplateLiteral
int getArgumentIndexForTemplatePiece(int spanIndex, Node* node, int32_t position, ast::SourceFile* sourceFile) {
  // Because the TemplateStringsArray is the first argument, we have to offset each substitution expression by 1.
  // There are three cases we can encounter:
  //      1. We are precisely in the template literal (argIndex = 0).
  //      2. We are in or to the right of the substitution expression (argIndex = spanIndex + 1).
  //      3. We are directly to the right of the template literal, but because we look for the token on the left, not
  //          enough to put us in the substitution expression; we should consider ourselves part of the *next* span's
  //          expression by offsetting the index (argIndex = (spanIndex + 1) + 1).
  TSPP_ASSERT(position >= node->loc.pos(), "Assumed 'position' could not occur before node.");
  if (ast::isTemplateLiteralToken(node)) {
    if (isInsideTemplateLiteral(node, position, sourceFile)) {
      return 0;
    }
    return spanIndex + 2;
  }
  return spanIndex + 1;
}

Node* getAdjustedNode(Node* node) {
  switch (node->kind) {
    case Kind::OpenParenToken:
    case Kind::CommaToken:
      return node;
    default:
      return ast::findAncestor(node->parent, [](Node* n) {
        if (ast::isParameterDeclaration(n)) {
          return true;
        }
        return false;
      });
  }
}

int getSpreadElementCount(Node* node, Checker* c) {
  Type* spreadType = c->getTypeAtLocation(node->expression());
  if (checker::isTupleType(spreadType)) {
    checker::TupleType* tupleType = spreadType->target()->asTupleType();
    if (tupleType == nullptr) {
      return 0;
    }
    return getRequiredTupleElementCount(tupleType);
  }
  return 0;
}

}  // namespace

int getRequiredTupleElementCount(checker::TupleType* tupleType) {
  int fixedLength = tupleType->fixedLength;
  for (int i = 0; i < fixedLength; i++) {
    if (!core::hasFlag(tupleType->elementInfos[i].flags, checker::ElementFlags::Required)) {
      return i;
    }
  }
  return fixedLength;
}

namespace {

int getArgumentIndex(Node* node, ast::NodeList* arguments, ast::SourceFile* sourceFile, Checker* c) {
  return getArgumentIndexOrCount(getTokenFromNodeList(arguments, node->parent, sourceFile), node, c);
}

int getArgumentCount(Node* node, ast::NodeList* arguments, ast::SourceFile* sourceFile, Checker* c) {
  return getArgumentIndexOrCount(getTokenFromNodeList(arguments, node->parent, sourceFile), nullptr, c);
}

int getArgumentIndexOrCount(std::span<Node* const> arguments, Node* node, Checker* c) {
  int argumentIndex = 0;
  bool skipComma = false;
  for (Node* arg : arguments) {
    if (node != nullptr && arg == node) {
      if (!skipComma && arg->kind == Kind::CommaToken) {
        argumentIndex++;
      }
      return argumentIndex;
    }
    if (ast::isSpreadElement(arg)) {
      argumentIndex += getSpreadElementCount(arg, c);
      skipComma = true;
      continue;
    }
    if (arg->kind != Kind::CommaToken) {
      argumentIndex++;
      skipComma = true;
      continue;
    }
    if (skipComma) {
      skipComma = false;
      continue;
    }
    argumentIndex++;
  }
  if (node != nullptr) {
    return argumentIndex;
  }
  // The argument count for a list is normally the number of non-comma children it has. For example, if you have
  // "Foo(a,b)" then there will be three children of the arg list 'a' '<comma>' 'b'. So, in this case the arg count
  // will be 2. However, there is a small subtlety. If you have "Foo(a,)", then the child list will just have 'a'
  // '<comma>'. So, in the case where the last child is a comma, we increase the arg count by one to compensate.
  int argumentCount = argumentIndex;
  if (!arguments.empty() && arguments.back()->kind == Kind::CommaToken) {
    argumentCount = argumentIndex + 1;
  }
  return argumentCount;
}

std::optional<ArgumentOrParameterListInfo> getArgumentOrParameterListInfo(Node* node, ast::SourceFile* sourceFile,
                                                                          Checker* c) {
  std::optional<ArgumentOrParameterListAndIndex> info = getArgumentOrParameterListAndIndex(node, sourceFile, c);
  if (!info) {
    return std::nullopt;
  }
  ast::NodeList* list = info->list;
  int argumentIndex = info->argumentIndex;
  int argumentCount = getArgumentCount(node, list, sourceFile, c);
  core::TextRange argumentsSpan = getApplicableSpanForArguments(list, node, sourceFile);
  return ArgumentOrParameterListInfo{
      .list = list, .argumentIndex = argumentIndex, .argumentCount = argumentCount, .argumentsSpan = argumentsSpan};
}

core::TextRange getApplicableSpanForArguments(ast::NodeList* argumentList, Node* node, ast::SourceFile* sourceFile) {
  // We use full start and skip trivia on the end because we want to include trivia on both sides. For example,
  //
  //    foo(   /*comment */     a, b, c      /*comment*/     )
  //        |                                               |
  //
  // The applicable span is from the first bar to the second bar (inclusive, but not including parentheses).
  if (argumentList == nullptr && node != nullptr) {
    // If the user has just opened a list, and there are no arguments. For example, foo(    )
    //                                                                                  |  |
    // The span should include positions inside the parentheses.
    int32_t spanStart = node->end();
    int32_t spanEnd = scanner::skipTrivia(sourceFile->text, node->end());
    spanEnd = ensureMinimumSpanSize(spanStart, spanEnd);
    return core::TextRange(spanStart, spanEnd);
  }
  int32_t applicableSpanStart = argumentList->pos();
  int32_t applicableSpanEnd = scanner::skipTrivia(sourceFile->text, argumentList->end());

  // If the argument list is empty (Pos == End), extend the span to include at least one position. This handles
  // foo(|) where the cursor is right after the opening paren.
  applicableSpanEnd = ensureMinimumSpanSize(applicableSpanStart, applicableSpanEnd);

  return core::TextRange(applicableSpanStart, applicableSpanEnd);
}

// Ensures that a span includes at least one position. TextRange.Contains uses a half-open interval, so an empty span
// would not contain the cursor immediately after typing an opening paren in a call like foo(bar(|)).
int32_t ensureMinimumSpanSize(int32_t start, int32_t end) {
  if (end <= start) {
    return start + 1;
  }
  return end;
}

std::optional<ArgumentOrParameterListAndIndex> getArgumentOrParameterListAndIndex(Node* node,
                                                                                  ast::SourceFile* sourceFile,
                                                                                  Checker* c) {
  if (node->kind == Kind::LessThanToken || node->kind == Kind::OpenParenToken) {
    // Find the list that starts right *after* the < or ( token. If the user has just opened a list, consider this
    // item 0.
    ast::NodeList* list = getChildListThatStartsWithOpenerToken(node->parent, node);
    return ArgumentOrParameterListAndIndex{.list = list, .argumentIndex = 0};
  }
  // findListItemInfo can return undefined if we are not in parent's argument list or type argument list. This
  // includes cases where the cursor is:
  //   - To the right of the closing parenthesis, non-substitution template, or template tail.
  //   - Between the type arguments and the arguments (greater than token)
  //   - On the target of the call (parent.func)
  //   - On the 'new' keyword in a 'new' expression
  ast::NodeList* list = findContainingList(node, sourceFile);
  if (list == nullptr) {
    return std::nullopt;
  }
  // Find the index of the argument that contains the node.
  return ArgumentOrParameterListAndIndex{.list = list, .argumentIndex = getArgumentIndex(node, list, sourceFile, c)};
}

ast::NodeList* getChildListThatStartsWithOpenerToken(Node* parent, Node* openerToken) {
  if (ast::isCallExpression(parent)) {
    ast::CallExpression* parentCallExpression = parent->asCallExpression();
    if (openerToken->kind == Kind::LessThanToken) {
      return parentCallExpression->typeArguments;
    }
    return parentCallExpression->arguments;
  }
  if (ast::isNewExpression(parent)) {
    ast::NewExpression* parentNewExpression = parent->asNewExpression();
    if (openerToken->kind == Kind::LessThanToken) {
      return parentNewExpression->typeArguments;
    }
    return parentNewExpression->arguments;
  }
  return nullptr;
}

std::optional<ArgumentListInfo> tryGetParameterInfo(Node* startingToken, ast::SourceFile* sourceFile, Checker* c) {
  Node* node = getAdjustedNode(startingToken);
  if (node == nullptr) {
    return std::nullopt;
  }
  std::optional<ContextualSignatureLocationInfo> info = getContextualSignatureLocationInfo(node, sourceFile, c);
  if (!info) {
    return std::nullopt;
  }

  // for optional function condition
  Type* nonNullableContextualType = c->getNonNullableType(info->contextualType);
  if (nonNullableContextualType == nullptr) {
    return std::nullopt;
  }

  ast::Symbol* symbol = nonNullableContextualType->symbol;
  if (symbol == nullptr) {
    return std::nullopt;
  }

  std::span<Signature* const> signatures =
      c->getSignaturesOfType(nonNullableContextualType, checker::SignatureKind::Call);
  if (signatures.empty()) {
    return std::nullopt;
  }
  Signature* signature = signatures.back();

  return ArgumentListInfo{
      .isTypeParameterList = false,
      .invocation = Invocation{.kind = Invocation::Kind::Contextual,
                               .node = startingToken,
                               .signature = signature,
                               .symbol = chooseBetterSymbol(symbol)},
      .argumentsSpan = info->argumentsSpan,
      .argumentIndex = info->argumentIndex,
      .argumentCount = info->argumentCount,
  };
}

ast::Symbol* chooseBetterSymbol(ast::Symbol* s) {
  if (s->name() == ast::internalSymbolNameType) {
    for (Node* d : s->declarations()) {
      if (ast::isFunctionTypeNode(d) && ast::canHaveSymbol(d->parent)) {
        return ast::nodeSymbol(d->parent);
      }
    }
  }
  return s;
}

std::optional<ContextualSignatureLocationInfo> getContextualSignatureLocationInfo(Node* node,
                                                                                  ast::SourceFile* sourceFile,
                                                                                  Checker* c) {
  Node* parent = node->parent;
  switch (parent->kind) {
    case Kind::ParenthesizedExpression:
    case Kind::MethodDeclaration:
    case Kind::FunctionExpression:
    case Kind::ArrowFunction: {
      std::optional<ArgumentOrParameterListInfo> info = getArgumentOrParameterListInfo(node, sourceFile, c);
      if (!info) {
        return std::nullopt;
      }
      Type* contextualType = ast::isMethodDeclaration(parent)
                                 ? c->getContextualTypeForObjectLiteralElement(parent, checker::ContextFlags::None)
                                 : c->getContextualTypeExported(parent, checker::ContextFlags::None);
      if (contextualType != nullptr) {
        return ContextualSignatureLocationInfo{.contextualType = contextualType,
                                               .argumentIndex = info->argumentIndex,
                                               .argumentCount = info->argumentCount,
                                               .argumentsSpan = info->argumentsSpan};
      }
      return std::nullopt;
    }
    case Kind::BinaryExpression: {
      Node* highestBinary = getHighestBinary(parent);
      Type* contextualType = c->getContextualTypeExported(highestBinary, checker::ContextFlags::None);
      if (node->kind != Kind::OpenParenToken) {
        int argumentIndex = countBinaryExpressionParameters(parent) - 1;
        int argumentCount = countBinaryExpressionParameters(highestBinary);
        if (contextualType != nullptr) {
          return ContextualSignatureLocationInfo{.contextualType = contextualType,
                                                 .argumentIndex = argumentIndex,
                                                 .argumentCount = argumentCount,
                                                 .argumentsSpan = core::TextRange(parent->pos(), parent->end())};
        }
        return std::nullopt;
      }
      return std::nullopt;
    }
    default:
      return std::nullopt;
  }
}

Node* getHighestBinary(Node* b) {
  if (ast::isBinaryExpression(b->parent)) {
    return getHighestBinary(b->parent);
  }
  return b;
}

int countBinaryExpressionParameters(Node* b) {
  if (ast::isBinaryExpression(b->asBinaryExpression()->left)) {
    return countBinaryExpressionParameters(b->asBinaryExpression()->left) + 1;
  }
  return 2;
}

std::vector<Node*> getTokenFromNodeList(ast::NodeList* nodeList, Node* nodeListParent, ast::SourceFile* sourceFile) {
  if (nodeList == nullptr || nodeListParent == nullptr) {
    return {};
  }
  int32_t left = nodeList->pos();
  size_t nodeListIndex = 0;
  std::vector<Node*> tokens;
  while (left < nodeList->end()) {
    if (nodeList->nodes.size() > nodeListIndex && left == nodeList->nodes[nodeListIndex]->pos()) {
      tokens.push_back(nodeList->nodes[nodeListIndex]);
      left = nodeList->nodes[nodeListIndex]->end();
      nodeListIndex++;
    } else {
      std::unique_ptr<scanner::Scanner> s = scanner::getScannerForSourceFile(sourceFile, left);
      Kind token = s->token();
      int32_t tokenFullStart = s->tokenFullStart();
      int32_t tokenEnd = s->tokenEnd();
      tokens.push_back(sourceFile->getOrCreateToken(token, tokenFullStart, tokenEnd, nodeListParent, s->tokenFlags()));
      left = tokenEnd;
    }
  }
  return tokens;
}

ArgumentListInfo getArgumentListInfoForTemplate(Node* tagExpression, int argumentIndex, ast::SourceFile* sourceFile) {
  // argumentCount is either 1 or (numSpans + 1) to account for the template strings array argument.
  Node* templateNode = tagExpression->asTaggedTemplateExpression()->template_;
  int argumentCount = 1;
  if (!isNoSubstitutionTemplateLiteral(templateNode)) {
    argumentCount = static_cast<int>(templateNode->asTemplateExpression()->templateSpans->nodes.size()) + 1;
  }
  if (argumentIndex != 0) {
    TSPP_ASSERT(argumentIndex < argumentCount, "signature help: template argument index out of range");
  }
  return ArgumentListInfo{.isTypeParameterList = false,
                          .invocation = Invocation{.kind = Invocation::Kind::Call, .node = tagExpression},
                          .argumentsSpan = getApplicableRangeForTaggedTemplate(tagExpression, sourceFile),
                          .argumentIndex = argumentIndex,
                          .argumentCount = argumentCount};
}

core::TextRange getApplicableRangeForTaggedTemplate(Node* taggedTemplate, ast::SourceFile* sourceFile) {
  Node* templateNode = taggedTemplate->asTaggedTemplateExpression()->template_;
  int32_t applicableSpanStart = scanner::getTokenPosOfNode(templateNode, sourceFile, false);
  int32_t applicableSpanEnd = templateNode->end();

  // We need to adjust the end position for the case where the template does not have a tail. Otherwise, we will not
  // show signature help past the expression. For example,
  //
  //      ` ${ 1 + 1 foo(10)
  //       |       |
  // This is because a Missing node has no width. However, what we actually want is to include trivia leading up to
  // the next token in case the user is about to type in a TemplateMiddle or TemplateTail.
  if (templateNode->kind == Kind::TemplateExpression) {
    ast::NodeList* templateSpans = templateNode->asTemplateExpression()->templateSpans;
    Node* lastSpan = templateSpans->nodes.back();
    if (lastSpan->asTemplateSpan()->literal->end() - lastSpan->asTemplateSpan()->literal->pos() == 0) {
      applicableSpanEnd = scanner::skipTrivia(sourceFile->text, applicableSpanEnd);
    }
  }

  return core::TextRange(applicableSpanStart, applicableSpanEnd - applicableSpanStart);
}

}  // namespace

}  // namespace tspp::ls
