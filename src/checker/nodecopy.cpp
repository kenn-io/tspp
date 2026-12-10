// Go checker/nodecopy.go: reusing existing type syntax in written types, under a recovery boundary that discards a
// reuse whose names would need reporting and falls back to serializing the type.

#include <algorithm>
#include <string>

#include "ast/casts.gen.hpp"
#include "ast/factory.hpp"
#include "ast/utilities.hpp"
#include "ast/visitor.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"

namespace tspp::checker {

ast::Node* NodeBuilderImpl::reuseNode(ast::Node* node) {
  if (node == nullptr) {
    return node;
  }
  return tryReuseExistingNodeHelper(node);
}

ast::Node* NodeBuilderImpl::tryJSTypeNodeToTypeNode(ast::Node* node) { return reuseNode(node); }

ast::Node* NodeBuilderImpl::reuseName(ast::Node* node, bool isMethod) {
  ast::Node* res = reuseNode(node);
  if (res == nullptr) {
    return res;
  }
  std::string text;
  if (!ast::tryGetTextOfPropertyName(res, text)) {
    return res;
  }
  PropertyNameNodeKind kind = classifyPropertyName(text, ast::isStringLiteral(res), isMethod);
  if ((ast::isIdentifier(res) && kind == PropertyNameNodeKind::Identifier) ||
      (ast::isStringLiteral(res) && kind == PropertyNameNodeKind::StringLiteral)) {
    return res;
  }
  ast::Node* renamed = nullptr;
  switch (kind) {
    case PropertyNameNodeKind::Identifier:
      renamed = newIdentifier(text, nullptr);
      break;
    case PropertyNameNodeKind::StringLiteral:
      renamed = f->newStringLiteral(text, ast::TokenFlags::None);
      break;
    default:
      return res;
  }
  emitContext->setOriginal(renamed, res);
  return setTextRange(renamed, res);
}

ast::Node* NodeBuilderImpl::reuseTypeNode(ast::Node* node) {
  if (node == nullptr) {
    return node;
  }
  if (ast::Node* r = reuseNode(node); r != nullptr) {
    return r;
  }
  ctx->tracker->reportInferenceFallback(node);
  return typeToTypeNode(getTypeFromTypeNode(node, false));
}

namespace {

struct RecoveryBoundary {
  NodeBuilderContext* ctx;
  bool hadError = false;
  std::vector<std::function<void()>> deferredReports;
  nodebuilder::SymbolTracker* oldTracker;
  std::unique_ptr<SymbolTrackerImpl> oldOwnedTracker;
  std::vector<TrackedSymbolArgs> oldTrackedSymbols;
  std::vector<TrackedSymbolArgs> trackedSymbols;
  bool oldEncounteredError;
  int oldApproximateLength;

  void markError(std::function<void()> f) {
    hadError = true;
    if (f) {
      deferredReports.push_back(std::move(f));
    }
  }

  struct State {
    size_t trackedSymbolsTop;
    size_t unreportedErrorsTop;
    bool hadError;
  };

  State startRecoveryScope() const { return State{ctx->trackedSymbols.size(), deferredReports.size(), hadError}; }

  void endRecoveryScope(const State& state) {
    hadError = state.hadError;
    ctx->trackedSymbols.resize(state.trackedSymbolsTop);
    deferredReports.resize(state.unreportedErrorsTop);
  }
};

// Go wrappingTracker: defers the reports a reuse would make until the boundary knows the reuse stands.
class WrappingTracker final : public nodebuilder::SymbolTracker {
 public:
  WrappingTracker(nodebuilder::SymbolTracker* wrapped, RecoveryBoundary* bound) : wrapped_(wrapped), bound_(bound) {}

  void popErrorFallbackNode() override { wrapped_->popErrorFallbackNode(); }
  void pushErrorFallbackNode(ast::Node* node) override { wrapped_->pushErrorFallbackNode(node); }
  void reportCyclicStructureError() override {
    bound_->markError([w = wrapped_] { w->reportCyclicStructureError(); });
  }
  void reportInaccessibleThisError() override {
    bound_->markError([w = wrapped_] { w->reportInaccessibleThisError(); });
  }
  void reportInaccessibleUniqueSymbolError() override {
    bound_->markError([w = wrapped_] { w->reportInaccessibleUniqueSymbolError(); });
  }
  // Go asks whether this should also be deferred.
  void reportInferenceFallback(ast::Node* node) override { wrapped_->reportInferenceFallback(node); }
  void reportLikelyUnsafeImportRequiredError(std::string_view specifier, std::string_view symbolName) override {
    bound_->markError([w = wrapped_, s = std::string(specifier), n = std::string(symbolName)] {
      w->reportLikelyUnsafeImportRequiredError(s, n);
    });
  }
  void reportNonSerializableProperty(std::string_view propertyName) override {
    bound_->markError([w = wrapped_, p = std::string(propertyName)] { w->reportNonSerializableProperty(p); });
  }
  void reportNonlocalAugmentation(ast::SourceFile* containingFile, ast::Symbol* parentSymbol,
                                  ast::Symbol* augmentingSymbol) override {
    wrapped_->reportNonlocalAugmentation(containingFile, parentSymbol, augmentingSymbol);
  }
  void reportPrivateInBaseOfClassExpression(std::string_view propertyName) override {
    bound_->markError([w = wrapped_, p = std::string(propertyName)] { w->reportPrivateInBaseOfClassExpression(p); });
  }
  void reportTruncationError() override { wrapped_->reportTruncationError(); }
  bool trackSymbol(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning) override {
    bound_->trackedSymbols.push_back(TrackedSymbolArgs{symbol, enclosingDeclaration, meaning});
    return false;
  }

 private:
  nodebuilder::SymbolTracker* wrapped_;
  RecoveryBoundary* bound_;
};

}  // namespace

// Go createRecoveryBoundary, visitExistingNodeTreeSymbols and finalizeBoundary, which share the boundary's state.
ast::Node* NodeBuilderImpl::tryReuseExistingNodeHelper(ast::Node* existing) {
  RecoveryBoundary bound{ctx,
                         false,
                         {},
                         ctx->tracker,
                         nullptr,
                         std::move(ctx->trackedSymbols),
                         {},
                         ctx->encounteredError,
                         ctx->approximateLength};
  WrappingTracker wrapping(ctx->tracker, &bound);
  SymbolTrackerImpl newTracker(ctx, &wrapping);
  ctx->tracker = &newTracker;
  ctx->trackedSymbols.clear();

  ast::NodeVisitor* visitor = nullptr;

  // Also renames type parameters renamed within the current context.
  auto attachSymbolToLeftmostIdentifier = [this](ast::Node* leftmost, ast::Node* node, ast::Symbol* sym) {
    std::function<ast::Node*(ast::Node*)> visitorFunc;
    ast::NodeVisitor vis([&](ast::Node* n) { return visitorFunc(n); }, f, {});
    visitorFunc = [&](ast::Node* n) -> ast::Node* {
      if (n == leftmost) {
        ast::Node* name = nullptr;
        if (sym != nullptr && core::hasFlag(sym->flags(), ast::SymbolFlags::TypeParameter)) {
          name = typeParameterToName(ch->getDeclaredTypeOfSymbol(sym));
        }
        if (name == nullptr) {
          name = newIdentifier(n->text(), sym);
        }
        name = setTextRange(name, n);
        emitContext->addEmitFlags(name, printer::EmitFlags::NoAsciiEscaping);
        return name;
      }
      return setTextRange(vis.visitEachChild(n), n);
    };
    return visitorFunc(node);
  };

  struct TrackedName {
    bool introducesError;
    ast::Node* node;
    ast::Symbol* symbol;
  };
  auto trackExistingEntityName = [&](ast::Node* node, ast::Node* overrideEnclosing) -> TrackedName {
    ast::Node* enclosingDeclaration = overrideEnclosing != nullptr ? overrideEnclosing : ctx->enclosingDeclaration;
    ast::Node* leftmost = ast::getFirstIdentifier(node);
    if (ast::isInJSFile(node) &&
        (ast::isExportsIdentifier(leftmost) || ast::isModuleExportsAccessExpression(leftmost->parent) ||
         (ast::isQualifiedName(leftmost->parent) &&
          ast::isModuleIdentifier(leftmost->parent->asQualifiedName()->left) &&
          ast::isExportsIdentifier(leftmost->parent->asQualifiedName()->right)))) {
      return {true, setTextRange(f->deepCloneNode(node), node), nullptr};
    }
    ast::SymbolFlags meaning = getMeaningOfEntityNameReference(node);
    if (ast::isThisIdentifier(leftmost)) {
      // `this` is not bindable: its symbol is found directly, without a scope search.
      ast::Symbol* sym = ch->getSymbolOfDeclaration(ast::getThisContainer(leftmost, false, false));
      bool introducesError = false;
      if (ch->isSymbolAccessible(sym, leftmost, meaning, false).accessibility !=
          printer::SymbolAccessibility::Accessible) {
        introducesError = true;
        ctx->tracker->reportInaccessibleThisError();
      }
      return {introducesError, attachSymbolToLeftmostIdentifier(leftmost, node, sym), nullptr};
    }
    ast::Symbol* sym = ch->resolveEntityName(leftmost, meaning, true, true, nullptr);
    if (ctx->enclosingDeclaration != nullptr &&
        !(sym != nullptr && core::hasFlag(sym->flags(), ast::SymbolFlags::TypeParameter))) {
      sym = ch->getExportSymbolOfValueSymbolIfExported(sym);
      // A transplanted declaration must keep its name's meaning. The unknown symbol marks fake-scope parameters
      // that are unusable (an expanded rest parameter, say).
      ast::Symbol* symAtLocation = ch->resolveEntityName(leftmost, meaning, true, true, ctx->enclosingDeclaration);
      if (symAtLocation == ch->unknownSymbol_ || (symAtLocation == nullptr && sym != nullptr) ||
          (symAtLocation != nullptr && sym != nullptr &&
           ch->getSymbolIfSameReference(ch->getExportSymbolOfValueSymbolIfExported(symAtLocation), sym) == nullptr)) {
        // isolatedDeclarations does no rest parameter expansion, so these need no report there.
        if (symAtLocation != ch->unknownSymbol_) {
          ctx->tracker->reportInferenceFallback(node);
        }
        return {true, setTextRange(f->deepCloneNode(node), node), sym};
      }
      sym = symAtLocation;
    }
    if (sym != nullptr) {
      // A parameter that resolves here is visible here.
      if (core::hasFlag(sym->flags(), ast::SymbolFlags::FunctionScopedVariable) && sym->valueDeclaration() != nullptr &&
          (ast::isPartOfParameterDeclaration(sym->valueDeclaration()) ||
           ast::isJSDocParameterTag(sym->valueDeclaration()))) {
        return {false, attachSymbolToLeftmostIdentifier(leftmost, node, sym), nullptr};
      }
      bool introducesError = false;
      // A type parameter that resolves here is visible here.
      if (!core::hasFlag(sym->flags(), ast::SymbolFlags::TypeParameter) && !ast::isDeclarationName(node) &&
          ch->isSymbolAccessible(sym, enclosingDeclaration, meaning, false).accessibility !=
              printer::SymbolAccessibility::Accessible) {
        ctx->tracker->reportInferenceFallback(node);
        introducesError = true;
      } else {
        ctx->tracker->trackSymbol(sym, enclosingDeclaration, meaning);
      }
      return {introducesError, attachSymbolToLeftmostIdentifier(leftmost, node, sym), nullptr};
    }
    return {false, setTextRange(f->deepCloneNode(node), node), nullptr};
  };

  std::function<ast::Node*(ast::Node*)> tryVisitSimpleTypeNode;
  auto tryVisitIndexedAccess = [&](ast::Node* node) -> ast::Node* {
    auto* indexed = node->asIndexedAccessTypeNode();
    ast::Node* resultObjectType = tryVisitSimpleTypeNode(indexed->objectType);
    if (resultObjectType == nullptr) {
      return nullptr;
    }
    return setTextRange(
        f->updateIndexedAccessTypeNode(indexed, resultObjectType, visitor->visitNode(indexed->indexType)), node);
  };
  auto tryVisitKeyOf = [&](ast::Node* node) -> ast::Node* {
    auto* to = node->asTypeOperatorNode();
    ast::Node* t = tryVisitSimpleTypeNode(to->type);
    if (t == nullptr) {
      return nullptr;
    }
    return setTextRange(f->updateTypeOperatorNode(to, to->operator_, t), node);
  };
  auto tryVisitTypeQuery = [&](ast::Node* node) -> ast::Node* {
    auto* query = node->asTypeQueryNode();
    TrackedName tracked = trackExistingEntityName(query->exprName, nullptr);
    if (!tracked.introducesError) {
      return setTextRange(f->updateTypeQueryNode(query, tracked.node, visitor->visitNodes(query->typeArguments)), node);
    }
    if (ast::Node* serializedName = serializeTypeName(query->exprName, true, visitor->visitNodes(query->typeArguments));
        serializedName != nullptr) {
      return setTextRange(serializedName, query->exprName);
    }
    return nullptr;
  };
  auto tryVisitTypeReference = [&](ast::Node* node) -> ast::Node* {
    if (ast::isConstTypeReference(node)) {
      return nullptr;
    }
    ast::Symbol* s = tryGetResolvedSymbolFromTypeNode(node);
    if (s == nullptr) {
      return nullptr;
    }
    if (core::hasFlag(s->flags(), ast::SymbolFlags::TypeParameter)) {
      Type* declaredType = ch->getDeclaredTypeOfSymbol(s);
      if (ctx->mapper != nullptr && getMappedType(*ch, declaredType, ctx->mapper) != declaredType) {
        return nullptr;  // a type parameter the context remaps
      }
    }
    if (!canReuseExistingJSTypeNode(node, getTypeFromTypeNode(node, false))) {
      // A JSDoc type with too few type arguments, or one the checker remaps in JSDoc only, is serialized.
      return nullptr;
    }
    auto* ref = node->asTypeReferenceNode();
    TrackedName tracked = trackExistingEntityName(ref->typeName, nullptr);
    if (!tracked.introducesError) {
      return setTextRange(f->updateTypeReferenceNode(ref, tracked.node, visitor->visitNodes(ref->typeArguments)), node);
    }
    if (ast::Node* serializedName = serializeTypeName(ref->typeName, false, visitor->visitNodes(ref->typeArguments));
        serializedName != nullptr) {
      return setTextRange(serializedName, ref->typeName);
    }
    return nullptr;
  };
  tryVisitSimpleTypeNode = [&](ast::Node* node) -> ast::Node* {
    ast::Node* innerNode = ast::skipParentheses(node);
    switch (innerNode->kind) {
      case ast::Kind::TypeReference:
        return tryVisitTypeReference(innerNode);
      case ast::Kind::TypeQuery:
        return tryVisitTypeQuery(innerNode);
      case ast::Kind::IndexedAccessType:
        return tryVisitIndexedAccess(innerNode);
      case ast::Kind::TypeOperator:
        if (innerNode->asTypeOperatorNode()->operator_ == ast::Kind::KeyOfKeyword) {
          return tryVisitKeyOf(innerNode);
        }
        break;
      default:
        break;
    }
    return visitor->visitNode(node);
  };

  auto visitExistingNodeTreeSymbolsWorker = [&](ast::Node* node) -> ast::Node* {
    // JSDoc kinds. Go notes the reparser should make these redundant; what can be ported is kept.
    if (node->kind == ast::Kind::JSDocTypeExpression) {
      return visitor->visitNode(node->type());
    }
    if (node->kind == ast::Kind::JSDocAllType) {
      return f->newKeywordTypeNode(ast::Kind::AnyKeyword);
    }
    if (node->kind == ast::Kind::JSDocNullableType) {
      ast::Node* members[] = {visitor->visitNode(node->type()),
                              f->newLiteralTypeNode(f->newKeywordExpression(ast::Kind::NullKeyword))};
      return f->newUnionTypeNode(f->newNodeList(members));
    }
    if (node->kind == ast::Kind::JSDocOptionalType) {
      ast::Node* members[] = {visitor->visitNode(node->type()), f->newKeywordTypeNode(ast::Kind::UndefinedKeyword)};
      return f->newUnionTypeNode(f->newNodeList(members));
    }
    if (node->kind == ast::Kind::JSDocNonNullableType) {
      return visitor->visitNode(node->type());
    }
    if (node->kind == ast::Kind::JSDocVariadicType) {
      return f->newArrayTypeNode(visitor->visitNode(node->type()));
    }
    if (node->kind == ast::Kind::JSDocTypeLiteral) {
      std::vector<ast::Node*> members;
      for (ast::Node* t : node->asJSDocTypeLiteral()->jsDocPropertyTags) {
        if (t->kind != ast::Kind::JSDocPropertyTag && t->kind != ast::Kind::JSDocParameterTag) {
          continue;
        }
        ast::Node* n = t->name();
        ast::Node* targetName = ast::isIdentifier(n) ? n : n->asQualifiedName()->right;
        ast::Node* name = visitor->visitNode(targetName);
        auto* tag = t->asJSDocParameterOrPropertyTag();
        bool shouldBeOptional = tag->isBracketed || (tag->typeExpression != nullptr &&
                                                     tag->typeExpression->kind == ast::Kind::JSDocOptionalType);
        ast::Node* question = shouldBeOptional ? f->newToken(ast::Kind::QuestionToken) : nullptr;
        ast::Node* ty = visitor->visitNode(tag->typeExpression);
        members.push_back(f->newPropertySignatureDeclaration(nullptr, name, question, ty, nullptr));
      }
      return f->newTypeLiteralNode(f->newNodeList(members));
    }

    if (ast::isTypeReferenceNode(node) && ast::isIdentifier(node->asTypeReferenceNode()->typeName) &&
        node->asTypeReferenceNode()->typeName->text().empty()) {
      ast::Node* replacement = f->newKeywordTypeNode(ast::Kind::AnyKeyword);
      emitContext->setOriginal(replacement, node);
      return replacement;
    }
    if (ast::isThisTypeNode(node)) {
      // Go: Strada never marks `this` type nodes as an error, although the `this` contexts may differ.
      return node;
    }
    if (ast::isTypeParameterDeclaration(node)) {
      auto* tp = node->asTypeParameterDeclaration();
      TrackedName tracked = trackExistingEntityName(node->name(), nullptr);
      return f->updateTypeParameterDeclaration(tp, visitor->visitModifiers(node->modifiers()), tracked.node,
                                               visitor->visitNode(tp->constraint), visitor->visitNode(tp->expression),
                                               visitor->visitNode(tp->defaultType));
    }
    if (ast::isIndexedAccessTypeNode(node)) {
      if (ast::Node* result = tryVisitIndexedAccess(node); result != nullptr) {
        return result;
      }
      bound.markError(nullptr);
      return node;
    }
    if (ast::isTypeReferenceNode(node)) {
      if (ast::Node* result = tryVisitTypeReference(node); result != nullptr) {
        return result;
      }
      bound.markError(nullptr);
      return node;
    }
    if (ast::isTypeQueryNode(node)) {
      if (ast::Node* result = tryVisitTypeQuery(node); result != nullptr) {
        return result;
      }
      bound.markError(nullptr);
      return node;
    }
    if (ast::isTypeOperatorNode(node)) {
      auto* to = node->asTypeOperatorNode();
      if (to->operator_ == ast::Kind::UniqueKeyword && to->type->kind == ast::Kind::SymbolKeyword) {
        ast::Node* nonFakeEnclosing = getEnclosingDeclarationIgnoringFakeScope();
        if (ast::findAncestor(node, [&](ast::Node* a) { return a == nonFakeEnclosing; }) == nullptr) {
          bound.markError(nullptr);
          return node;
        }
      } else if (to->operator_ == ast::Kind::KeyOfKeyword) {
        if (ast::Node* result = tryVisitKeyOf(node); result != nullptr) {
          return result;
        }
        bound.markError(nullptr);
        return node;
      }
    }
    if (ast::isLiteralImportTypeNode(node)) {
      auto* importType = node->asImportTypeNode();
      // The deprecated `assert` keyword in import attributes is never reused.
      if (importType->attributes != nullptr &&
          importType->attributes->asImportAttributes()->token == ast::Kind::AssertKeyword) {
        bound.markError(nullptr);
        return node;
      }
      if (getTypeFromTypeNode(node, true) == nullptr) {
        bound.markError(nullptr);
        return node;
      }
      ast::Node* originalSpec = importType->argument->asLiteralTypeNode()->literal;
      ast::Node* specifier = rewriteModuleSpecifier(node, originalSpec);
      if (originalSpec == specifier) {
        specifier = visitor->visitNode(specifier);
      }
      ast::Node* arg = importType->argument;
      if (specifier != originalSpec) {
        arg = f->newLiteralTypeNode(specifier);
      }
      return f->updateImportTypeNode(importType, importType->isTypeOf, arg, visitor->visitNode(importType->attributes),
                                     visitor->visitNode(importType->qualifier),
                                     visitor->visitNodes(importType->typeArguments));
    }
    if (node->name() != nullptr && node->name()->kind == ast::Kind::ComputedPropertyName &&
        !ch->hasLateBindableName(node)) {
      if (!ast::hasDynamicName(node)) {
        // Go: this matches Strada, though `["field"]` would still need its `: any`.
        return visitor->visitEachChild(node);
      }
      bool shouldRemoveDeclaration =
          !(core::hasFlag(ctx->internalFlags, nodebuilder::InternalFlags::AllowUnresolvedNames) &&
            ast::isEntityNameExpression(node->name()->expression()) &&
            core::hasFlag(ch->checkComputedPropertyName(node->name())->flags, TypeFlags::Any));
      if (shouldRemoveDeclaration) {
        return nullptr;
      }
    }
    if ((ast::isFunctionLike(node) && node->type() == nullptr) ||
        (ast::isPropertyDeclaration(node) && node->type() == nullptr && node->initializer() == nullptr) ||
        (ast::isPropertySignatureDeclaration(node) && node->type() == nullptr && node->initializer() == nullptr) ||
        (ast::isParameterDeclaration(node) && node->type() == nullptr && node->initializer() == nullptr)) {
      // An unannotated member or signature gets `any`. The nodes are not printed, so the visited node stands for the
      // rewritten one.
      return visitor->visitEachChild(node);
    }
    if (ast::isComputedPropertyName(node) && ast::isEntityNameExpression(node->expression())) {
      TrackedName tracked = trackExistingEntityName(node->expression(), nullptr);
      if (!tracked.introducesError) {
        return f->updateComputedPropertyName(node->asComputedPropertyName(), tracked.node);
      }
      // Go: Strada rewrote the name from the evaluator's result; marking the error is simpler to justify.
      bound.markError(nullptr);
      return visitor->visitEachChild(node);
    }
    if (ast::isTypePredicateNode(node)) {
      auto* predicate = node->asTypePredicateNode();
      ast::Node* parameterName = nullptr;
      if (ast::isIdentifier(predicate->parameterName)) {
        // Normally the name resolves; a JSDoc type annotation with its own parameter may not:
        // `/** @type {(v: unknown) => v is undefined} */ const isUndef = v => v === undefined;`
        TrackedName tracked = trackExistingEntityName(predicate->parameterName, nullptr);
        if (tracked.introducesError) {
          bound.markError(nullptr);
        }
        parameterName = tracked.node;
      } else {
        parameterName = f->deepCloneNode(predicate->parameterName);
      }
      return f->updateTypePredicateNode(predicate, visitor->visitNode(predicate->assertsModifier), parameterName,
                                        visitor->visitNode(predicate->type));
    }
    if (ast::isConditionalTypeNode(node)) {
      auto* conditional = node->asConditionalTypeNode();
      ast::Node* checkType = visitor->visitNode(conditional->checkType);
      std::vector<Type*> inferTypeParameters = ch->getInferTypeParameters(node);
      std::function<void()> dispose = enterNewScope(node, {}, inferTypeParameters, {}, nullptr);
      ast::Node* extendsType = visitor->visitNode(conditional->extendsType);
      ast::Node* trueType = visitor->visitNode(conditional->trueType);
      dispose();
      ast::Node* falseType = visitor->visitNode(conditional->falseType);
      return f->updateConditionalTypeNode(conditional, checkType, extendsType, trueType, falseType);
    }

    // style applications
    if (ast::isTupleTypeNode(node) ||
        (!core::hasFlag(ctx->flags, nodebuilder::Flags::MultilineObjectLiterals) && ast::isTypeLiteralNode(node)) ||
        ast::isMappedTypeNode(node)) {
      // make tuples/types/mappedtypes single line
      ast::Node* res = visitor->visitEachChild(node);
      if (res == node) {
        res = res->clone(*f);
        res = setTextRange(res, node);
      }
      emitContext->addEmitFlags(res, printer::EmitFlags::SingleLine);
      return res;
    }

    if (ast::isStringLiteralLike(node)) {
      // Preserve the original characters of the literal (e.g. emojis) in declaration emit rather than escaping them
      // as ASCII Unicode escapes.
      ast::Node* c = node->clone(*f);
      if (ast::isStringLiteral(node) &&
          core::hasFlag(ctx->flags, nodebuilder::Flags::UseSingleQuotesForStringLiteralType) &&
          !core::hasFlag(node->asStringLiteral()->tokenFlags, ast::TokenFlags::SingleQuote)) {
        // set single quote on string literals
        c->asStringLiteral()->tokenFlags ^= ast::TokenFlags::SingleQuote;
      }
      emitContext->addEmitFlags(c, printer::EmitFlags::NoAsciiEscaping);
      return c;
    }

    return visitor->visitEachChild(node);
  };

  ast::NodeVisitor existingNodeVisitor(
      [&](ast::Node* node) -> ast::Node* {
        // After an error in a sibling the result is discarded anyway.
        if (bound.hadError) {
          return node;
        }
        RecoveryBoundary::State recover = bound.startRecoveryScope();
        std::function<void()> exit;
        if (ast::isFunctionLike(node) || ast::isMappedTypeNode(node)) {
          std::vector<ast::Symbol*> params;
          std::vector<Type*> typeParams;
          if (ast::isFunctionLike(node)) {
            Signature* sig = ch->getSignatureFromDeclaration(node);
            params.assign(sig->parameters.begin(), sig->parameters.end());
            std::span<Type* const> sigTypeParams = ch->signatureTypeParameters(sig);
            typeParams.assign(sigTypeParams.begin(), sigTypeParams.end());
          } else {
            typeParams.push_back(ch->getDeclaredTypeOfTypeParameter(
                ch->getSymbolOfDeclaration(node->asMappedTypeNode()->typeParameter)));
          }
          exit = enterNewScope(node, params, typeParams, {}, nullptr);
        }
        ast::Node* result = visitExistingNodeTreeSymbolsWorker(node);
        if (exit) {
          exit();
        }
        if (result == node && result != nullptr && !ast::nodeIsSynthesized(node)) {
          result = f->deepCloneNode(node);  // always a new node
        }
        result = setTextRange(result, node);
        if (bound.hadError) {
          if (ast::isTypeNode(node) && !ast::isTypePredicateNode(node)) {
            bound.endRecoveryScope(recover);
            // Go: this matches Strada, without checking that the node's type is the one expected here.
            return typeToTypeNode(getTypeFromTypeNode(node, false));
          }
          return setTextRange(f->deepCloneNode(node), node);
        }
        return result;
      },
      f, {});
  visitor = &existingNodeVisitor;
  ast::Node* transformed = visitor->visitNode(existing);

  // Go finalizeBoundary.
  ctx->tracker = bound.oldTracker;
  ctx->trackedSymbols = std::move(bound.oldTrackedSymbols);
  ctx->encounteredError = bound.oldEncounteredError;
  ctx->approximateLength = bound.oldApproximateLength;
  for (const std::function<void()>& report : bound.deferredReports) {
    report();
  }
  if (bound.hadError) {
    return nullptr;
  }
  for (const TrackedSymbolArgs& a : bound.trackedSymbols) {
    ctx->tracker->trackSymbol(a.symbol, a.enclosingDeclaration, a.meaning);
  }
  ctx->approximateLength += existing->end() - existing->pos();
  return transformed;
}

std::string NodeBuilderImpl::getModuleSpecifierOverride(ast::Node* parent, ast::Node* lit) {
  if (ctx->enclosingFile == ast::getSourceFileOfNode(lit)) {
    return {};
  }
  auto* importType = parent->asImportTypeNode();
  core::ResolutionMode mode = core::resolutionModeNone;
  if (importType->attributes != nullptr) {
    mode = ch->getResolutionModeOverride(importType->attributes, false);
  }
  std::string name(lit->text());
  std::string originalName = name;
  ast::Symbol* nodeSymbol = tryGetResolvedSymbolFromTypeNode(parent);
  ast::SymbolFlags meaning = importType->isTypeOf ? ast::SymbolFlags::Value : ast::SymbolFlags::Type;
  ast::Symbol* parentSymbol = nullptr;
  if (nodeSymbol != nullptr &&
      ch->isSymbolAccessible(nodeSymbol, ctx->enclosingDeclaration, meaning, false).accessibility ==
          printer::SymbolAccessibility::Accessible) {
    parentSymbol = lookupSymbolChain(nodeSymbol, meaning, true)[0];
  }
  if (parentSymbol != nullptr && parentSymbol->isExternalModule()) {
    name = getSpecifierForModuleSymbol(parentSymbol, mode).specifier;
  } else if (ast::SourceFile* targetFile = ch->getExternalModuleFileFromDeclaration(parent); targetFile != nullptr) {
    name = getSpecifierForModuleSymbol(targetFile->symbol, mode).specifier;
  }
  if (!name.empty() && name.find("/node_modules/") != std::string::npos) {
    ctx->encounteredError = true;
    ctx->tracker->reportLikelyUnsafeImportRequiredError(name, "");
  }
  if (name != originalName) {
    return name;
  }
  return {};
}

// Go also rewrites content-mapped specifiers; tspp drops content mappers, as tsgo does without --runExternalCode.
ast::Node* NodeBuilderImpl::rewriteModuleSpecifier(ast::Node* parent, ast::Node* lit) {
  std::string newName = getModuleSpecifierOverride(parent, lit);
  if (newName.empty()) {
    return lit;
  }
  ast::Node* res = f->newStringLiteral(newName, ast::TokenFlags::None);
  emitContext->setOriginal(res, lit);
  return res;
}

ast::Node* NodeBuilderImpl::getEnclosingDeclarationIgnoringFakeScope() {
  ast::Node* enc = ctx->enclosingDeclaration;
  while (enc != nullptr) {
    auto it = links_.find(enc);
    if (it == links_.end() || it->second.fakeScopeForSignatureDeclaration == nullptr) {
      break;
    }
    enc = enc->parent;
  }
  return enc;
}

}  // namespace tspp::checker
