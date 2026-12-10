// Go checker/pseudotypenodebuilder.go: writing the pseudochecker's pseudo-types as nodes, and deciding when a
// pseudo-type describes the checker's type.

#include <algorithm>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"

namespace tspp::checker {

using pseudochecker::PseudoObjectElementKind;
using pseudochecker::PseudoType;
using pseudochecker::PseudoTypeKind;

// Like pseudoTypeToNode, but an inferred pseudo-type at the top reports its error nodes and is written from the
// checker's type, which avoids deriving it from the original declaration in an instantiated context.
ast::Node* NodeBuilderImpl::pseudoTypeToNodeWithCheckerFallback(PseudoType* t, Type* checkerType) {
  if (t->kind == PseudoTypeKind::Inferred) {
    if (!ctx->suppressReportInferenceFallback) {
      if (std::span<ast::Node* const> errorNodes = t->asPseudoTypeInferred()->errorNodes; !errorNodes.empty()) {
        for (ast::Node* n : errorNodes) {
          ctx->tracker->reportInferenceFallback(n);
        }
      } else {
        ctx->tracker->reportInferenceFallback(t->asPseudoTypeInferred()->expression);
      }
    }
    bool oldSuppress = ctx->suppressReportInferenceFallback;
    ctx->suppressReportInferenceFallback = true;
    ast::Node* result = typeToTypeNode(checkerType);
    ctx->suppressReportInferenceFallback = oldSuppress;
    return result;
  }
  if (t->kind == PseudoTypeKind::Direct) {
    ast::Node* existing = t->asPseudoTypeDirect()->typeNode;
    if (!canReuseExistingJSTypeNode(existing, checkerType)) {
      if (!ctx->suppressReportInferenceFallback) {
        ctx->tracker->reportInferenceFallback(existing);
      }
      bool oldSuppress = ctx->suppressReportInferenceFallback;
      ctx->suppressReportInferenceFallback = true;
      ast::Node* result = typeToTypeNode(checkerType);
      ctx->suppressReportInferenceFallback = oldSuppress;
      return result;
    }
  }
  return pseudoTypeToNode(t);
}

// Writes a pseudo-type as nodes, reporting the inference fallbacks its structure implies.
ast::Node* NodeBuilderImpl::pseudoTypeToNode(PseudoType* t) {
  TSPP_ASSERT(t != nullptr, "Attempted to serialize nil pseudotype");
  switch (t->kind) {
    case PseudoTypeKind::Direct:
      return reuseTypeNode(t->asPseudoTypeDirect()->typeNode);
    case PseudoTypeKind::Inferred: {
      auto* inferred = t->asPseudoTypeInferred();
      ast::Node* node = inferred->expression;
      if (!inferred->errorNodes.empty()) {
        for (ast::Node* n : inferred->errorNodes) {
          ctx->tracker->reportInferenceFallback(n);
        }
      } else if (ast::isEntityNameExpression(node) && ast::isDeclaration(node->parent)) {
        ctx->tracker->reportInferenceFallback(node->parent);
      } else {
        ctx->tracker->reportInferenceFallback(node);
      }
      if (inferred->isSignatureReturn) {
        return serializeReturnTypeForSignature(ch->getSignatureFromDeclaration(node), false);
      }
      // The parent declaration's symbol type widens the expression as the checker does.
      if (ast::isReturnStatement(node->parent)) {
        ast::Node* enclosing = ast::getContainingFunction(node);
        if (ast::isAccessor(enclosing)) {
          return serializeTypeForDeclaration(enclosing, nullptr, nullptr, false);
        }
        return serializeReturnTypeForSignature(ch->getSignatureFromDeclaration(enclosing), false);
      }
      if (ast::isArrowFunction(node->parent) && node->parent->body() == node) {
        return serializeReturnTypeForSignature(ch->getSignatureFromDeclaration(node->parent), false);
      }
      if (ast::isDeclaration(node->parent)) {
        return serializeTypeForDeclaration(node->parent, nullptr, nullptr, false);
      }
      // Go: possibly unreachable; other expressions may need more widening rules here.
      return typeToTypeNode(ch->getTypeOfExpression(node));
    }
    case PseudoTypeKind::NoResult: {
      ast::Node* node = t->asPseudoTypeNoResult()->declaration;
      ctx->tracker->reportInferenceFallback(node);
      if (ast::isFunctionLike(node) && !ast::isAccessor(node)) {
        return serializeReturnTypeForSignature(ch->getSignatureFromDeclaration(node), false);
      }
      return serializeTypeForDeclaration(node, nullptr, nullptr, false);
    }
    case PseudoTypeKind::MaybeConstLocation: {
      auto* d = t->asPseudoTypeMaybeConstLocation();
      // Emulates the literal widening of checkExpressionWithContextualType.
      bool isInConstContext = ch->isConstContext(d->node);
      if (!isInConstContext && pseudochecker::isInConstContext(d->node)) {
        // The contextual type is consulted only when the syntax also puts the node in a const context: at printing
        // time it holds inference results the initial check may not have had.
        Type* contextualType = ch->getContextualType(d->node, ContextFlags::None);
        Type* constType = pseudoTypeToType(d->constType);
        if (constType != nullptr &&
            ch->isLiteralOfContextualType(constType,
                                          ch->instantiateContextualType(contextualType, d->node, ContextFlags::None))) {
          isInConstContext = true;
        }
      }
      return pseudoTypeToNode(isInConstContext ? d->constType : d->regularType);
    }
    case PseudoTypeKind::Union: {
      std::vector<ast::Node*> res;
      bool hasElidedType = false;
      bool hasUndefined = false;
      std::function<void(ast::Node*)> appendTypeNode = [&](ast::Node* node) {
        if (ast::isUnionTypeNode(node)) {
          for (ast::Node* member : node->asUnionTypeNode()->types->nodes) {
            appendTypeNode(member);
          }
          return;
        }
        if (node->kind == ast::Kind::UndefinedKeyword) {
          if (hasUndefined) {
            return;
          }
          hasUndefined = true;
        }
        res.push_back(node);
      };
      for (PseudoType* m : t->asPseudoTypeUnion()->types) {
        if (!ch->strictNullChecks_ && (m->kind == PseudoTypeKind::Undefined || m->kind == PseudoTypeKind::Null)) {
          hasElidedType = true;
          continue;
        }
        appendTypeNode(pseudoTypeToNode(m));
      }
      if (res.size() == 1) {
        return res[0];
      }
      if (res.empty()) {
        return f->newKeywordTypeNode(hasElidedType ? ast::Kind::AnyKeyword : ast::Kind::NeverKeyword);
      }
      return f->newUnionTypeNode(f->newNodeList(res));
    }
    case PseudoTypeKind::Undefined:
      return f->newKeywordTypeNode(ch->strictNullChecks_ ? ast::Kind::UndefinedKeyword : ast::Kind::AnyKeyword);
    case PseudoTypeKind::Null:
      if (!ch->strictNullChecks_) {
        return f->newKeywordTypeNode(ast::Kind::AnyKeyword);
      }
      return f->newLiteralTypeNode(f->newKeywordExpression(ast::Kind::NullKeyword));
    case PseudoTypeKind::Any:
      return f->newKeywordTypeNode(ast::Kind::AnyKeyword);
    case PseudoTypeKind::String:
      return f->newKeywordTypeNode(ast::Kind::StringKeyword);
    case PseudoTypeKind::Number:
      return f->newKeywordTypeNode(ast::Kind::NumberKeyword);
    case PseudoTypeKind::BigInt:
      return f->newKeywordTypeNode(ast::Kind::BigIntKeyword);
    case PseudoTypeKind::Boolean:
      return f->newKeywordTypeNode(ast::Kind::BooleanKeyword);
    case PseudoTypeKind::False:
      return f->newLiteralTypeNode(f->newKeywordExpression(ast::Kind::FalseKeyword));
    case PseudoTypeKind::True:
      return f->newLiteralTypeNode(f->newKeywordExpression(ast::Kind::TrueKeyword));
    case PseudoTypeKind::SingleCallSignature: {
      auto* d = t->asPseudoTypeSingleCallSignature();
      Signature* signature = ch->getSignatureFromDeclaration(d->signature);
      std::vector<ast::Symbol*> expandedParams = ch->getExpandedParameters(signature, true /*skipUnionExpanding*/)[0];
      std::function<void()> cleanup =
          enterNewScope(d->signature, expandedParams, ch->signatureTypeParameters(signature), signature->parameters,
                        signature->mapper);
      ast::NodeList* typeParams = nullptr;
      if (!d->typeParameters.empty()) {
        std::vector<ast::Node*> res;
        for (ast::Node* tp : d->typeParameters) {
          res.push_back(reuseNode(tp));
        }
        typeParams = f->newNodeList(res);
      }
      ast::NodeList* params = pseudoParametersToNodeList(d->parameters);
      ast::Node* returnType = pseudoTypeToNode(d->returnType);
      ast::Node* result = f->newFunctionTypeNode(typeParams, params, returnType);
      cleanup();
      return result;
    }
    case PseudoTypeKind::Tuple: {
      std::vector<ast::Node*> res;
      for (PseudoType* e : t->asPseudoTypeTuple()->elements) {
        res.push_back(pseudoTypeToNode(e));
      }
      // Pseudo-tuples come from `as const`, so they are readonly.
      ast::Node* result = f->newTupleTypeNode(f->newNodeList(res));
      emitContext->addEmitFlags(result, printer::EmitFlags::SingleLine);
      return f->newTypeOperatorNode(ast::Kind::ReadonlyKeyword, result);
    }
    case PseudoTypeKind::ObjectLiteral: {
      std::span<pseudochecker::PseudoObjectElement* const> elements = t->asPseudoTypeObjectLiteral()->elements;
      if (elements.empty()) {
        ast::Node* result = f->newTypeLiteralNode(f->newNodeList({}));
        emitContext->addEmitFlags(result, printer::EmitFlags::SingleLine);
        return result;
      }
      // The checker's isConstContext, unlike the pseudochecker's, also marks objects contextually typed by const
      // type parameters readonly, which a syntactic emitter could not know.
      bool isConst = ch->isConstContext(elements[0]->name->parent->parent);
      std::vector<ast::Node*> newElements;
      // Members are written inside an object type literal, so an inaccessible `this` in them is reported.
      std::function<void()> restoreObjectLiteralFlags = saveRestoreFlags();
      ctx->flags |= nodebuilder::Flags::InObjectTypeLiteral;
      for (pseudochecker::PseudoObjectElement* e : elements) {
        ast::ModifierList* modifiers = nullptr;
        if (isConst ||
            (e->kind == PseudoObjectElementKind::PropertyAssignment && e->asPseudoPropertyAssignment()->readonly)) {
          ast::Node* readonlyModifier[] = {f->newModifier(ast::Kind::ReadonlyKeyword)};
          modifiers = f->newModifierList(readonlyModifier);
        }
        std::function<void()> cleanup;
        if (e->kind != PseudoObjectElementKind::PropertyAssignment) {
          Signature* signature = ch->getSignatureFromDeclaration(e->signature());
          std::vector<ast::Symbol*> expandedParams =
              ch->getExpandedParameters(signature, true /*skipUnionExpanding*/)[0];
          cleanup = enterNewScope(e->signature(), expandedParams, ch->signatureTypeParameters(signature),
                                  signature->parameters, signature->mapper);
        }
        ast::Node* newProp = nullptr;
        switch (e->kind) {
          case PseudoObjectElementKind::Method: {
            auto* d = e->asPseudoObjectMethod();
            ast::NodeList* typeParams = nullptr;
            if (!d->typeParameters.empty()) {
              std::vector<ast::Node*> res;
              for (ast::Node* tp : d->typeParameters) {
                res.push_back(reuseNode(tp));
              }
              typeParams = f->newNodeList(res);
            }
            if (isConst) {
              newProp = f->newPropertySignatureDeclaration(
                  modifiers, reuseName(e->name, false), nullptr,
                  f->newFunctionTypeNode(typeParams, pseudoParametersToNodeList(d->parameters),
                                         pseudoTypeToNode(d->returnType)),
                  nullptr);
              break;
            }
            newProp = f->newMethodSignatureDeclaration(modifiers, reuseName(e->name, true), nullptr, typeParams,
                                                       pseudoParametersToNodeList(d->parameters),
                                                       pseudoTypeToNode(d->returnType));
            break;
          }
          case PseudoObjectElementKind::PropertyAssignment:
            newProp =
                f->newPropertySignatureDeclaration(modifiers, reuseName(e->name, false), nullptr,
                                                   pseudoTypeToNode(e->asPseudoPropertyAssignment()->type), nullptr);
            break;
          case PseudoObjectElementKind::SetAccessor: {
            ast::Node* parameters[] = {pseudoParameterToNode(e->asPseudoSetAccessor()->parameter)};
            newProp = f->newSetAccessorDeclaration(nullptr, reuseName(e->name, false), nullptr,
                                                   f->newNodeList(parameters), nullptr, nullptr, nullptr);
            break;
          }
          case PseudoObjectElementKind::GetAccessor:
            newProp = f->newGetAccessorDeclaration(nullptr, reuseName(e->name, false), nullptr, nullptr,
                                                   pseudoTypeToNode(e->asPseudoGetAccessor()->type), nullptr, nullptr);
            break;
        }
        if (ctx->enclosingFile == ast::getSourceFileOfNode(e->name)) {
          emitContext->setCommentRange(newProp, e->name->parent->loc);
        }
        newElements.push_back(newProp);
        if (cleanup) {
          cleanup();
        }
      }
      restoreObjectLiteralFlags();
      ast::Node* result = f->newTypeLiteralNode(f->newNodeList(newElements));
      if (!core::hasFlag(ctx->flags, nodebuilder::Flags::MultilineObjectLiterals)) {
        emitContext->addEmitFlags(result, printer::EmitFlags::SingleLine);
      }
      return result;
    }
    case PseudoTypeKind::StringLiteral:
    case PseudoTypeKind::NumericLiteral:
    case PseudoTypeKind::BigIntLiteral:
      return f->newLiteralTypeNode(reuseNode(t->asPseudoTypeLiteral()->node));
  }
  core::fatal("Unhandled pseudotype kind in pseudotype node construction");
}

ast::NodeList* NodeBuilderImpl::pseudoParametersToNodeList(std::span<pseudochecker::PseudoParameter* const> params) {
  std::vector<ast::Node*> res;
  res.reserve(params.size());
  for (pseudochecker::PseudoParameter* p : params) {
    res.push_back(pseudoParameterToNode(p));
  }
  return f->newNodeList(res);
}

ast::Node* NodeBuilderImpl::pseudoParameterToNode(pseudochecker::PseudoParameter* p) {
  ast::Node* dotDotDot = p->rest ? f->newToken(ast::Kind::DotDotDotToken) : nullptr;
  ast::Node* questionMark = p->optional ? f->newToken(ast::Kind::QuestionToken) : nullptr;
  // Parameter names are always written afresh, as in Strada.
  return f->newParameterDeclaration(
      nullptr, dotDotDot, parameterToParameterDeclarationName(ast::nodeSymbol(p->name->parent), p->name->parent),
      questionMark, pseudoTypeToNode(p->type), nullptr);
}

// Strada's typeNodeIsEquivalentToType, applied more broadly. Strada used it only through canReuseTypeNodeAnnotation,
// leaving other reuse to the isolatedDeclarations engine's over-invalidation.
bool NodeBuilderImpl::pseudoTypeEquivalentToType(PseudoType* t, Type* type, bool isOptionalAnnotated,
                                                 bool reportErrors) {
  // An error type is charitably assumed equal, as checking may be single-file.
  if (type != nullptr && ch->isErrorType(type)) {
    return true;
  }
  // Types are compared directly when possible; object types cannot be converted and are validated separately.
  Type* typeFromPseudo = pseudoTypeToType(t);
  if (typeFromPseudo == type) {
    return true;
  }
  Type* undefinedStripped = type;
  if (isOptionalAnnotated) {
    undefinedStripped = ch->getTypeWithFacts(type, TypeFacts::NEUndefined);
  }
  if (typeFromPseudo != nullptr && type != nullptr) {
    if (isOptionalAnnotated) {
      if (undefinedStripped == typeFromPseudo) {
        return true;
      }
      // Unions may differ in identity through aliasing.
      if (core::hasFlag(typeFromPseudo->flags, TypeFlags::Union) &&
          core::hasFlag(undefinedStripped->flags, TypeFlags::Union) &&
          ch->compareTypesIdentical(typeFromPseudo, undefinedStripped) == Ternary::True) {
        return true;
      }
    }
    // Freshness may differ (fresh `true` against regular `true` under `as const`).
    if (ch->getRegularTypeOfLiteralType(typeFromPseudo) == ch->getRegularTypeOfLiteralType(type)) {
      return true;
    }
    if (core::hasFlag(typeFromPseudo->flags, TypeFlags::Union) && core::hasFlag(type->flags, TypeFlags::Union) &&
        ch->compareTypesIdentical(typeFromPseudo, type) == Ternary::True) {
      return true;
    }
  }
  // Otherwise the pseudo-type and the type are compared structurally.
  switch (t->kind) {
    case PseudoTypeKind::Inferred: {
      // Error nodes are the specific children to report; the parent then falls back to the checker's type.
      if (std::span<ast::Node* const> errorNodes = t->asPseudoTypeInferred()->errorNodes; !errorNodes.empty()) {
        if (reportErrors) {
          for (ast::Node* n : errorNodes) {
            ctx->tracker->reportInferenceFallback(n);
          }
        }
        return false;
      }
      if (reportErrors) {
        ctx->tracker->reportInferenceFallback(t->asPseudoTypeInferred()->expression);
      }
      return false;
    }
    case PseudoTypeKind::ObjectLiteral: {
      auto* pt = t->asPseudoTypeObjectLiteral();
      if (type == nullptr) {
        return false;
      }
      std::span<ast::Symbol* const> targetProps = ch->getPropertiesOfType(undefinedStripped);
      // A getter and setter pair is two elements but one symbol, so declarations are counted.
      size_t targetDeclCount = 0;
      for (ast::Symbol* prop : targetProps) {
        targetDeclCount += prop->declarations().size();
      }
      if (pt->elements.size() != targetDeclCount) {
        return false;
      }
      for (pseudochecker::PseudoObjectElement* e : pt->elements) {
        ast::Symbol* targetProp = nullptr;
        if (ast::Symbol* elemSymbol = ast::nodeSymbol(e->name->parent); elemSymbol != nullptr) {
          targetProp = ch->getPropertyOfType(undefinedStripped, elemSymbol->name());
        }
        if (targetProp == nullptr) {
          // A property whose declaration's name is this element's name.
          for (ast::Symbol* prop : targetProps) {
            if (prop->valueDeclaration() != nullptr && prop->valueDeclaration()->name() == e->name) {
              targetProp = prop;
              break;
            }
          }
          if (targetProp == nullptr) {
            if (reportErrors) {
              ctx->tracker->reportInferenceFallback(e->name->parent);
            }
            return false;
          }
        }
        bool targetIsOptional = core::hasFlag(targetProp->flags(), ast::SymbolFlags::Optional);
        if (e->optional != targetIsOptional) {
          if (reportErrors) {
            ctx->tracker->reportInferenceFallback(e->name->parent);
          }
          return false;
        }
        Type* propType = ch->removeMissingType(ch->getTypeOfSymbol(targetProp), targetIsOptional);
        switch (e->kind) {
          case PseudoObjectElementKind::PropertyAssignment: {
            auto* d = e->asPseudoPropertyAssignment();
            if (!pseudoTypeEquivalentToType(d->type, propType, e->optional, false)) {
              if (reportErrors) {
                if (d->type->kind == PseudoTypeKind::Inferred && !d->type->asPseudoTypeInferred()->errorNodes.empty()) {
                  // The recursive call reported nothing; its error nodes are reported here.
                  for (ast::Node* n : d->type->asPseudoTypeInferred()->errorNodes) {
                    ctx->tracker->reportInferenceFallback(n);
                  }
                } else if (!isStructuralPseudoType(d->type)) {
                  ctx->tracker->reportInferenceFallback(e->name->parent);
                }
              }
              return false;
            }
            break;
          }
          case PseudoObjectElementKind::Method: {
            auto* d = e->asPseudoObjectMethod();
            Signature* targetSig = ch->getSingleCallSignature(propType);
            if (targetSig == nullptr) {
              continue;  // without a single call signature the method cannot be validated
            }
            if (!pseudoParametersEquivalentToParameters(d->parameters, targetSig, reportErrors, e->name->parent)) {
              return false;
            }
            if (TypePredicate* targetPredicate = ch->getTypePredicateOfSignature(targetSig);
                targetPredicate != nullptr) {
              if (!pseudoReturnTypeMatchesPredicate(d->returnType, targetPredicate)) {
                if (reportErrors) {
                  ctx->tracker->reportInferenceFallback(e->name->parent);
                }
                return false;
              }
            } else if (!pseudoTypeEquivalentToType(d->returnType, ch->getReturnTypeOfSignature(targetSig), false,
                                                   false)) {
              if (reportErrors) {
                ctx->tracker->reportInferenceFallback(e->name->parent);
              }
              return false;
            }
            break;
          }
          case PseudoObjectElementKind::GetAccessor:
            if (!pseudoTypeEquivalentToType(e->asPseudoGetAccessor()->type, propType, false, false)) {
              if (reportErrors) {
                ctx->tracker->reportInferenceFallback(e->name->parent);
              }
              return false;
            }
            break;
          case PseudoObjectElementKind::SetAccessor:
            if (!pseudoTypeEquivalentToType(e->asPseudoSetAccessor()->parameter->type,
                                            ch->getWriteTypeOfSymbol(targetProp), false, false)) {
              if (reportErrors) {
                ctx->tracker->reportInferenceFallback(e->name->parent);
              }
              return false;
            }
            break;
        }
      }
      return true;
    }
    case PseudoTypeKind::Tuple: {
      auto* pt = t->asPseudoTypeTuple();
      if (undefinedStripped == nullptr || !isTupleType(undefinedStripped)) {
        return false;
      }
      // Pseudo-tuples come from `as const` array literals, so their elements are all required.
      if (core::hasFlag(undefinedStripped->target()->asTupleType()->combinedFlags, ElementFlags::NonRequired)) {
        return false;
      }
      std::span<Type* const> elementTypes = ch->getTypeArguments(undefinedStripped);
      if (pt->elements.size() != elementTypes.size()) {
        return false;
      }
      for (size_t i = 0; i < pt->elements.size(); ++i) {
        if (!pseudoTypeEquivalentToType(pt->elements[i], elementTypes[i], false, reportErrors)) {
          return false;
        }
      }
      return true;
    }
    case PseudoTypeKind::SingleCallSignature: {
      Signature* targetSig = ch->getSingleCallSignature(undefinedStripped);
      if (targetSig == nullptr) {
        return false;
      }
      auto* pt = t->asPseudoTypeSingleCallSignature();
      if (ch->signatureTypeParameters(targetSig).size() != pt->typeParameters.size()) {
        if (reportErrors) {
          ctx->tracker->reportInferenceFallback(pt->signature);
        }
        return false;
      }
      if (!pseudoParametersEquivalentToParameters(pt->parameters, targetSig, reportErrors, pt->signature)) {
        return false;
      }
      if (TypePredicate* targetPredicate = ch->getTypePredicateOfSignature(targetSig); targetPredicate != nullptr) {
        if (!pseudoReturnTypeMatchesPredicate(pt->returnType, targetPredicate)) {
          if (reportErrors) {
            ctx->tracker->reportInferenceFallback(pt->signature);
          }
          return false;
        }
      } else if (!pseudoTypeEquivalentToType(pt->returnType, ch->getReturnTypeOfSignature(targetSig), false,
                                             reportErrors)) {
        return false;  // reported within the return type
      }
      return true;
    }
    case PseudoTypeKind::NoResult:
      if (reportErrors) {
        ctx->tracker->reportInferenceFallback(t->asPseudoTypeNoResult()->declaration);
      }
      return false;
    default:
      return false;
  }
}

bool NodeBuilderImpl::pseudoParametersEquivalentToParameters(std::span<pseudochecker::PseudoParameter* const> params,
                                                             Signature* targetSig, bool reportErrors,
                                                             ast::Node* nonParamErrorLocation) {
  ast::Symbol* targetThisParam = ch->signatureThisParameter(targetSig);
  if (targetThisParam != nullptr && params.empty()) {
    if (reportErrors) {
      ctx->tracker->reportInferenceFallback(nonParamErrorLocation);  // a missing `this` parameter
    }
    return false;
  }
  if (targetThisParam != nullptr && ast::isThisIdentifier(params[0]->name)) {
    Type* paramType = ch->getTypeOfParameter(targetThisParam);
    if (!pseudoTypeEquivalentToType(params[0]->type, paramType, params[0]->optional, false)) {
      if (reportErrors) {
        ctx->tracker->reportInferenceFallback(params[0]->name->parent);
      }
      return false;
    }
    params = params.subspan(1);
  } else if (targetThisParam != nullptr) {
    if (reportErrors) {
      ctx->tracker->reportInferenceFallback(nonParamErrorLocation);
    }
    return false;
  }
  if (targetSig->parameters.size() != params.size()) {
    if (reportErrors) {
      ctx->tracker->reportInferenceFallback(nonParamErrorLocation);
    }
    return false;  // Go: spread tuple parameters may confuse this check
  }
  for (size_t i = 0; i < params.size(); ++i) {
    pseudochecker::PseudoParameter* p = params[i];
    ast::Symbol* targetParam = targetSig->parameters[i];
    if (p->optional != ch->isOptionalParameter(targetParam->valueDeclaration())) {
      if (reportErrors) {
        ctx->tracker->reportInferenceFallback(p->name->parent);
      }
      return false;
    }
    if (!pseudoTypeEquivalentToType(p->type, ch->getTypeOfParameter(targetParam), p->optional, false)) {
      if (reportErrors) {
        ctx->tracker->reportInferenceFallback(p->name->parent);
      }
      return false;
    }
  }
  return true;
}

bool isStructuralPseudoType(PseudoType* t) {
  switch (t->kind) {
    case PseudoTypeKind::ObjectLiteral:
    case PseudoTypeKind::Tuple:
    case PseudoTypeKind::SingleCallSignature:
      return true;
    case PseudoTypeKind::MaybeConstLocation: {
      auto* d = t->asPseudoTypeMaybeConstLocation();
      return isStructuralPseudoType(d->constType) || isStructuralPseudoType(d->regularType);
    }
    default:
      return false;
  }
}

// Whether a pseudo return type, a Direct type wrapping a type predicate, matches the checker's predicate.
bool NodeBuilderImpl::pseudoReturnTypeMatchesPredicate(PseudoType* rt, TypePredicate* predicate) {
  if (rt->kind != PseudoTypeKind::Direct) {
    return false;
  }
  ast::Node* node = rt->asPseudoTypeDirect()->typeNode;
  if (!ast::isTypePredicateNode(node)) {
    return false;
  }
  auto* tp = node->asTypePredicateNode();
  bool isAsserts = tp->assertsModifier != nullptr;
  bool predicateIsAsserts =
      predicate->kind == TypePredicateKind::AssertsThis || predicate->kind == TypePredicateKind::AssertsIdentifier;
  if (isAsserts != predicateIsAsserts) {
    return false;
  }
  bool isThis = ast::isThisTypeNode(tp->parameterName);
  bool predicateIsThis =
      predicate->kind == TypePredicateKind::This || predicate->kind == TypePredicateKind::AssertsThis;
  if (isThis != predicateIsThis) {
    return false;
  }
  if (!isThis && tp->parameterName->text() != predicate->parameterName) {
    return false;
  }
  if (predicate->t != nullptr) {
    if (tp->type == nullptr) {
      return false;
    }
    Type* predicateTypeFromNode = ch->getTypeFromTypeNode(tp->type);
    if (predicateTypeFromNode != predicate->t &&
        ch->compareTypesIdentical(predicateTypeFromNode, predicate->t) != Ternary::True) {
      return false;
    }
  } else if (tp->type != nullptr) {
    return false;
  }
  return true;
}

// Go: only literal types and simple pseudo-types are mapped, as this only decides whether literal contextual typing
// applies; structural pseudo-types have no mapping.
Type* NodeBuilderImpl::pseudoTypeToType(PseudoType* t) {
  TSPP_ASSERT(t != nullptr, "Attempted to realize nil pseudotype");
  switch (t->kind) {
    case PseudoTypeKind::Direct:
      return ch->getTypeFromTypeNode(t->asPseudoTypeDirect()->typeNode);
    case PseudoTypeKind::Inferred: {
      ast::Node* node = t->asPseudoTypeInferred()->expression;
      if (t->asPseudoTypeInferred()->isSignatureReturn) {
        return ch->getReturnTypeOfSignature(ch->getSignatureFromDeclaration(node));
      }
      return ch->getWidenedType(ch->getRegularTypeOfExpression(node));
    }
    case PseudoTypeKind::NoResult:
      return nullptr;
    case PseudoTypeKind::MaybeConstLocation: {
      auto* d = t->asPseudoTypeMaybeConstLocation();
      return pseudoTypeToType(ch->isConstContext(d->node) ? d->constType : d->regularType);
    }
    case PseudoTypeKind::Union: {
      std::vector<Type*> res;
      bool hasElidedType = false;
      for (PseudoType* m : t->asPseudoTypeUnion()->types) {
        if (!ch->strictNullChecks_ && (m->kind == PseudoTypeKind::Undefined || m->kind == PseudoTypeKind::Null)) {
          hasElidedType = true;
          continue;
        }
        Type* member = pseudoTypeToType(m);
        if (member == nullptr) {
          return nullptr;
        }
        res.push_back(member);
      }
      if (res.size() == 1) {
        return res[0];
      }
      if (res.empty()) {
        return hasElidedType ? ch->anyType_ : ch->neverType_;
      }
      return ch->getUnionType(res);
    }
    case PseudoTypeKind::Undefined:
      return ch->undefinedWideningType_;
    case PseudoTypeKind::Null:
      return ch->nullWideningType_;
    case PseudoTypeKind::Any:
      return ch->anyType_;
    case PseudoTypeKind::String:
      return ch->stringType_;
    case PseudoTypeKind::Number:
      return ch->numberType_;
    case PseudoTypeKind::BigInt:
      return ch->bigintType_;
    case PseudoTypeKind::Boolean:
      return ch->booleanType_;
    case PseudoTypeKind::False:
      return ch->falseType_;
    case PseudoTypeKind::True:
      return ch->trueType_;
    case PseudoTypeKind::StringLiteral:
    case PseudoTypeKind::NumericLiteral:
    case PseudoTypeKind::BigIntLiteral:
      // Uses cached expression types where possible.
      return ch->getRegularTypeOfExpression(t->asPseudoTypeLiteral()->node);
    case PseudoTypeKind::ObjectLiteral:
    case PseudoTypeKind::SingleCallSignature:
    case PseudoTypeKind::Tuple:
      return nullptr;
  }
  core::fatal("Unhandled pseudochecker.PseudoTypeKind in pseudoTypeToType");
}

}  // namespace tspp::checker
