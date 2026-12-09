// Go checker/nodebuilderimpl.go, part 5: typeToTypeNode and the node helpers after it.

#include <algorithm>
#include <string>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"
#include "scanner/utilities.hpp"

namespace tspp::checker {

ast::Node* NodeBuilderImpl::typeToTypeNode(Type* t) {
  bool inTypeAlias = core::hasFlag(ctx->flags, nodebuilder::Flags::InTypeAlias);
  ctx->flags &= ~nodebuilder::Flags::InTypeAlias;

  if (t == nullptr) {
    if (!core::hasFlag(ctx->flags, nodebuilder::Flags::AllowEmptyUnionOrIntersection)) {
      ctx->encounteredError = true;
      return nullptr;
    }
    ctx->approximateLength += 3;
    return f->newKeywordTypeNode(ast::Kind::AnyKeyword);
  }

  t = getNonDistributedTypeParameter(t);

  // Push type onto typeStack for expansion depth tracking
  struct PopTypeStack {
    NodeBuilderContext* c;
    ~PopTypeStack() {
      if (c != nullptr) {
        c->typeStack.pop_back();
      }
    }
  } popTypeStack{nullptr};
  if (ctx->maxExpansionDepth >= 0) {
    ctx->typeStack.push_back(t);
    popTypeStack.c = ctx;
  }

  if (!core::hasFlag(ctx->flags, nodebuilder::Flags::NoTypeReduction)) {
    t = ch->getReducedType(t);
  }

  if (core::hasFlag(t->flags, TypeFlags::Any)) {
    if (t->alias != nullptr) {
      return f->newTypeReferenceNode(symbolToEntityNameNode(t->alias->symbol),
                                     mapToTypeNodes(t->alias->typeArguments, false));
    }
    if (t == ch->unresolvedType_) {
      return emitContext->addSyntheticLeadingComment(f->newKeywordTypeNode(ast::Kind::AnyKeyword),
                                                     ast::Kind::MultiLineCommentTrivia, "unresolved",
                                                     false /*hasTrailingNewLine*/);
    }
    ctx->approximateLength += 3;
    return f->newKeywordTypeNode(t == ch->intrinsicMarkerType_ ? ast::Kind::IntrinsicKeyword : ast::Kind::AnyKeyword);
  }
  if (core::hasFlag(t->flags, TypeFlags::Unknown)) {
    return f->newKeywordTypeNode(ast::Kind::UnknownKeyword);
  }
  if (core::hasFlag(t->flags, TypeFlags::String)) {
    ctx->approximateLength += 6;
    return f->newKeywordTypeNode(ast::Kind::StringKeyword);
  }
  if (core::hasFlag(t->flags, TypeFlags::Number)) {
    ctx->approximateLength += 6;
    return f->newKeywordTypeNode(ast::Kind::NumberKeyword);
  }
  if (core::hasFlag(t->flags, TypeFlags::BigInt)) {
    ctx->approximateLength += 6;
    return f->newKeywordTypeNode(ast::Kind::BigIntKeyword);
  }
  if (core::hasFlag(t->flags, TypeFlags::Boolean) && t->alias == nullptr) {
    ctx->approximateLength += 7;
    return f->newKeywordTypeNode(ast::Kind::BooleanKeyword);
  }
  bool expandingEnum = false;
  if (core::hasFlag(t->flags, TypeFlags::EnumLike)) {
    if (core::hasFlag(t->symbol->flags(), ast::SymbolFlags::EnumMember)) {
      ast::Symbol* parentSymbol = ch->getParentOfSymbol(t->symbol);
      ast::Node* parentName = symbolToTypeNode(parentSymbol, ast::SymbolFlags::Type, nullptr);
      if (ch->getDeclaredTypeOfSymbol(parentSymbol) == t) {
        return parentName;
      }
      std::string memberName(ast::symbolName(t->symbol));
      if (scanner::isIdentifierText(memberName, core::LanguageVariant::Standard)) {
        return appendReferenceToType(parentName, f->newTypeReferenceNode(f->newIdentifier(memberName), nullptr));
      }
      if (ast::isImportTypeNode(parentName)) {
        parentName->asImportTypeNode()->isTypeOf = true;  // the node is freshly made
        return f->newIndexedAccessTypeNode(parentName, f->newLiteralTypeNode(newStringLiteral(memberName)));
      }
      if (ast::isTypeReferenceNode(parentName)) {
        return f->newIndexedAccessTypeNode(f->newTypeQueryNode(parentName->asTypeReferenceNode()->typeName, nullptr),
                                           f->newLiteralTypeNode(newStringLiteral(memberName)));
      }
      core::fatal("Unhandled type node kind returned from `symbolToTypeNode`.");
    }
    if (!core::hasFlag(t->flags, TypeFlags::Union) || !shouldExpandType(t, false /*isAlias*/)) {
      return symbolToTypeNode(t->symbol, ast::SymbolFlags::Type, nullptr);
    }
    expandingEnum = true;
  }
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
    std::string_view value = getStringLiteralValue(t);
    ctx->approximateLength += static_cast<int>(value.size()) + 2;
    ast::Node* lit = newStringLiteral(value);
    emitContext->addEmitFlags(lit, printer::EmitFlags::NoAsciiEscaping);
    return f->newLiteralTypeNode(lit);
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral)) {
    jsnum::Number value = getNumberLiteralValue(t);
    std::string text = value.toString();
    ctx->approximateLength += static_cast<int>(text.size());
    if (value.value < 0) {
      return f->newLiteralTypeNode(f->newPrefixUnaryExpression(
          ast::Kind::MinusToken, f->newNumericLiteral(text.substr(1), ast::TokenFlags::None)));
    }
    return f->newLiteralTypeNode(f->newNumericLiteral(text, ast::TokenFlags::None));
  }
  if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral)) {
    std::string text = getBigIntLiteralValue(t).toPseudoBigInt().toString();
    ctx->approximateLength += static_cast<int>(text.size()) + 1;
    return f->newLiteralTypeNode(f->newBigIntLiteral(text + "n", ast::TokenFlags::None));
  }
  if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral)) {
    if (getBooleanLiteralValue(t)) {
      ctx->approximateLength += 4;
      return f->newLiteralTypeNode(f->newKeywordExpression(ast::Kind::TrueKeyword));
    }
    ctx->approximateLength += 5;
    return f->newLiteralTypeNode(f->newKeywordExpression(ast::Kind::FalseKeyword));
  }
  if (core::hasFlag(t->flags, TypeFlags::UniqueESSymbol)) {
    if (!core::hasFlag(ctx->flags, nodebuilder::Flags::AllowUniqueESSymbolType)) {
      if (ch->isValueSymbolAccessible(t->symbol, ctx->enclosingDeclaration)) {
        ctx->approximateLength += 6;
        return symbolToTypeNode(t->symbol, ast::SymbolFlags::Value, nullptr);
      }
      ctx->tracker->reportInaccessibleUniqueSymbolError();
    }
    ctx->approximateLength += 13;
    return f->newTypeOperatorNode(ast::Kind::UniqueKeyword, f->newKeywordTypeNode(ast::Kind::SymbolKeyword));
  }
  if (core::hasFlag(t->flags, TypeFlags::Void)) {
    ctx->approximateLength += 4;
    return f->newKeywordTypeNode(ast::Kind::VoidKeyword);
  }
  if (core::hasFlag(t->flags, TypeFlags::Undefined)) {
    ctx->approximateLength += 9;
    return f->newKeywordTypeNode(ast::Kind::UndefinedKeyword);
  }
  if (core::hasFlag(t->flags, TypeFlags::Null)) {
    ctx->approximateLength += 4;
    return f->newLiteralTypeNode(f->newKeywordExpression(ast::Kind::NullKeyword));
  }
  if (core::hasFlag(t->flags, TypeFlags::Never)) {
    ctx->approximateLength += 5;
    return f->newKeywordTypeNode(ast::Kind::NeverKeyword);
  }
  if (core::hasFlag(t->flags, TypeFlags::ESSymbol)) {
    ctx->approximateLength += 6;
    return f->newKeywordTypeNode(ast::Kind::SymbolKeyword);
  }
  if (core::hasFlag(t->flags, TypeFlags::NonPrimitive)) {
    ctx->approximateLength += 6;
    return f->newKeywordTypeNode(ast::Kind::ObjectKeyword);
  }
  if (isThisTypeParameter(t)) {
    if (core::hasFlag(ctx->flags, nodebuilder::Flags::InObjectTypeLiteral)) {
      if (!ctx->encounteredError && !core::hasFlag(ctx->flags, nodebuilder::Flags::AllowThisInObjectLiteral)) {
        ctx->encounteredError = true;
      }
      ctx->tracker->reportInaccessibleThisError();
    }
    ctx->approximateLength += 4;
    return f->newThisTypeNode();
  }

  // Go defers the depth decrement of an expanded alias to the function's return.
  struct RestoreDepth {
    NodeBuilderContext* c;
    ~RestoreDepth() {
      if (c != nullptr) {
        c->depth--;
      }
    }
  } aliasDepth{nullptr};
  if (!inTypeAlias && t->alias != nullptr &&
      (core::hasFlag(ctx->flags, nodebuilder::Flags::UseAliasDefinedOutsideCurrentScope) ||
       ch->isTypeSymbolAccessible(t->alias->symbol, ctx->enclosingDeclaration))) {
    // If we should expand this type alias, skip the alias and fall through to expand the underlying type
    if (!shouldExpandType(t, true /*isAlias*/)) {
      ast::Symbol* sym = t->alias->symbol;
      ast::NodeList* typeArgumentNodes = mapToTypeNodes(t->alias->typeArguments, false);
      if (isReservedMemberName(sym->name()) && !core::hasFlag(sym->flags(), ast::SymbolFlags::Class)) {
        return f->newTypeReferenceNode(f->newIdentifier(""), typeArgumentNodes);
      }
      if (typeArgumentNodes != nullptr && typeArgumentNodes->nodes.size() == 1 && sym == ch->globalArrayType_->symbol) {
        return f->newArrayTypeNode(typeArgumentNodes->nodes[0]);
      }
      return symbolToTypeNode(sym, ast::SymbolFlags::Type, typeArgumentNodes);
    }
    // Expanding: increment depth and process the underlying type
    ctx->depth++;
    aliasDepth.c = ctx;
  }

  ObjectFlags objectFlags = t->objectFlags;
  if (core::hasFlag(objectFlags, ObjectFlags::Reference)) {
    TSPP_ASSERT(core::hasFlag(t->flags, TypeFlags::Object), "typeToTypeNode: a reference that is not an object");
    // When expanding, expand type references to their structural form
    if (shouldExpandType(t, false /*isAlias*/)) {
      ctx->depth++;
      ast::Node* result = createAnonymousTypeNodeEx(t, true /*forceClassExpansion*/, true /*forceExpansion*/);
      ctx->depth--;
      return result;
    }
    if (ch->isArrayOrTupleType(t)) {
      return visitAndTransformType(t, &NodeBuilderImpl::arrayOrTupleTypeToNode);
    }
    if (t->asTypeReference()->node != nullptr) {
      return visitAndTransformType(t, &NodeBuilderImpl::typeReferenceToTypeNode);
    }
    return typeReferenceToTypeNode(t);
  }
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter) || core::hasFlag(objectFlags, ObjectFlags::ClassOrInterface)) {
    // When expanding class or interface types, show their structural form
    if (core::hasFlag(objectFlags, ObjectFlags::ClassOrInterface) && shouldExpandType(t, false /*isAlias*/)) {
      ctx->depth++;
      ast::Node* result = createAnonymousTypeNodeEx(t, true /*forceClassExpansion*/, true /*forceExpansion*/);
      ctx->depth--;
      return result;
    }
    if (core::hasFlag(t->flags, TypeFlags::TypeParameter) &&
        std::ranges::find(ctx->inferTypeParameters, t) != ctx->inferTypeParameters.end()) {
      ctx->approximateLength += static_cast<int>(ast::symbolName(t->symbol).size()) + 6;
      ast::Node* constraintNode = nullptr;
      if (Type* constraint = ch->getConstraintOfTypeParameter(t); constraint != nullptr) {
        // A constraint other than the one inferred is written as `infer T extends ?`. Inferred constraints from
        // type references are omitted, as they may be elided.
        Type* inferredConstraint = ch->getInferredTypeParameterConstraint(t, true /*omitTypeReferences*/);
        if (!(inferredConstraint != nullptr && ch->isTypeIdenticalTo(constraint, inferredConstraint))) {
          ctx->approximateLength += 9;
          constraintNode = typeToTypeNode(constraint);
        }
      }
      return f->newInferTypeNode(typeParameterToDeclarationWithConstraint(t, constraintNode));
    }
    if (core::hasFlag(ctx->flags, nodebuilder::Flags::GenerateNamesForShadowedTypeParams) &&
        core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
      ast::Node* name = typeParameterToName(t);
      ctx->approximateLength += static_cast<int>(name->text().size());
      return f->newTypeReferenceNode(newIdentifier(name->text(), t->symbol), nullptr);
    }
    // A usage, unlike a declaration, of a type parameter ignores its constraint and default.
    if (t->symbol != nullptr) {
      return symbolToTypeNode(t->symbol, ast::SymbolFlags::Type, nullptr);
    }
    std::string name = "?";
    if ((t == ch->markerSuperTypeForCheck_ || t == ch->markerSubTypeForCheck_) &&
        ch->varianceTypeParameter_ != nullptr && ch->varianceTypeParameter_->symbol != nullptr) {
      name = std::string(t == ch->markerSubTypeForCheck_ ? "sub-" : "super-") +
             std::string(ast::symbolName(ch->varianceTypeParameter_->symbol));
    }
    return f->newTypeReferenceNode(newIdentifier(name, nullptr), nullptr);
  }
  if (core::hasFlag(t->flags, TypeFlags::Union) && t->asUnionType()->origin != nullptr) {
    t = t->asUnionType()->origin;
  }
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    std::vector<Type*> types;
    if (core::hasFlag(t->flags, TypeFlags::Union)) {
      types = ch->formatUnionTypes(t->types(), expandingEnum);
    } else {
      types.assign(t->types().begin(), t->types().end());
    }
    if (types.size() == 1) {
      return typeToTypeNode(types[0]);
    }
    ast::NodeList* typeNodes = mapToTypeNodes(types, true /*isBareList*/);
    if (typeNodes != nullptr && !typeNodes->nodes.empty()) {
      return core::hasFlag(t->flags, TypeFlags::Union) ? f->newUnionTypeNode(typeNodes)
                                                       : f->newIntersectionTypeNode(typeNodes);
    }
    if (!ctx->encounteredError && !core::hasFlag(ctx->flags, nodebuilder::Flags::AllowEmptyUnionOrIntersection)) {
      ctx->encounteredError = true;
    }
    return nullptr;
  }
  if (core::hasFlag(objectFlags, ObjectFlags::Anonymous | ObjectFlags::Mapped)) {
    TSPP_ASSERT(core::hasFlag(t->flags, TypeFlags::Object), "typeToTypeNode: an anonymous type that is not an object");
    // An object literal type.
    return createAnonymousTypeNode(t);
  }
  if (core::hasFlag(t->flags, TypeFlags::Index)) {
    ctx->approximateLength += 6;
    return f->newTypeOperatorNode(ast::Kind::KeyOfKeyword, typeToTypeNode(t->target()));
  }
  if (core::hasFlag(t->flags, TypeFlags::TemplateLiteral)) {
    TemplateLiteralType* tl = t->asTemplateLiteralType();
    ast::Node* templateHead = f->newTemplateHead(tl->texts[0], "", ast::TokenFlags::None);
    emitContext->addEmitFlags(templateHead, printer::EmitFlags::NoAsciiEscaping);
    std::vector<ast::Node*> spans;
    for (size_t i = 0; i < tl->types.size(); ++i) {
      ast::Node* res = i < tl->types.size() - 1 ? f->newTemplateMiddle(tl->texts[i + 1], "", ast::TokenFlags::None)
                                                : f->newTemplateTail(tl->texts[i + 1], "", ast::TokenFlags::None);
      emitContext->addEmitFlags(res, printer::EmitFlags::NoAsciiEscaping);
      spans.push_back(f->newTemplateLiteralTypeSpan(typeToTypeNode(tl->types[i]), res));
    }
    ctx->approximateLength += 2;
    return f->newTemplateLiteralTypeNode(templateHead, f->newNodeList(spans));
  }
  if (core::hasFlag(t->flags, TypeFlags::StringMapping)) {
    ast::Node* typeNode = typeToTypeNode(t->target());
    ast::Node* nodes[] = {typeNode};
    return symbolToTypeNode(t->asStringMappingType()->symbol, ast::SymbolFlags::Type, f->newNodeList(nodes));
  }
  if (core::hasFlag(t->flags, TypeFlags::IndexedAccess)) {
    ast::Node* objectTypeNode = typeToTypeNode(t->asIndexedAccessType()->objectType);
    ast::Node* indexTypeNode = typeToTypeNode(t->asIndexedAccessType()->indexType);
    ctx->approximateLength += 2;
    return f->newIndexedAccessTypeNode(objectTypeNode, indexTypeNode);
  }
  if (core::hasFlag(t->flags, TypeFlags::Conditional)) {
    return visitAndTransformType(t, &NodeBuilderImpl::conditionalTypeToTypeNode);
  }
  if (core::hasFlag(t->flags, TypeFlags::Substitution)) {
    ast::Node* typeNode = typeToTypeNode(t->asSubstitutionType()->baseType);
    if (!ch->isNoInferType(t)) {
      return typeNode;
    }
    if (ast::Symbol* noInferSymbol = ch->getGlobalTypeAliasSymbol("NoInfer", 1, false); noInferSymbol != nullptr) {
      ast::Node* nodes[] = {typeNode};
      return symbolToTypeNode(noInferSymbol, ast::SymbolFlags::Type, f->newNodeList(nodes));
    }
    return typeNode;
  }
  core::fatal("typeToTypeNode: should be unreachable");
}

ast::Node* NodeBuilderImpl::newStringLiteral(std::string_view text) { return newStringLiteralEx(text, false); }

ast::Node* NodeBuilderImpl::newStringLiteralEx(std::string_view text, bool isSingleQuote) {
  ast::TokenFlags flags = ast::TokenFlags::None;
  if (isSingleQuote || core::hasFlag(ctx->flags, nodebuilder::Flags::UseSingleQuotesForStringLiteralType)) {
    flags |= ast::TokenFlags::SingleQuote;
  }
  return f->newStringLiteral(text, flags);
}

// Go records each identifier's symbol for the language service; tspp has none.
ast::Node* NodeBuilderImpl::newIdentifier(std::string_view text, ast::Symbol* /*symbol*/) {
  return f->newIdentifier(text);
}

void NodeBuilderImpl::setDisplayTypeArgumentsIfAny(ast::Node* node, ast::NodeList* typeArguments) {
  if (typeArguments != nullptr && !typeArguments->nodes.empty()) {
    emitContext->setDisplayTypeArguments(node, typeArguments);
  }
}

// referenceTypeArguments returns typeArguments for a reference to name. A list with type parameter declarations is
// recorded as display type arguments of name's last identifier, and the reference gets no type arguments.
ast::NodeList* NodeBuilderImpl::referenceTypeArguments(ast::Node* name, ast::NodeList* typeArguments) {
  if (typeArguments == nullptr ||
      std::ranges::none_of(typeArguments->nodes, [](ast::Node* n) { return ast::isTypeParameterDeclaration(n); })) {
    return typeArguments;
  }
  emitContext->setDisplayTypeArguments(name->kind == ast::Kind::QualifiedName ? name->asQualifiedName()->right : name,
                                       typeArguments);
  return nullptr;
}

ast::NodeList* NodeBuilderImpl::lookupInstantiatedTypeArgumentNodes(std::span<ast::Symbol* const> chain, int index) {
  if (!shouldWriteTypeParametersInQualifiedName(chain, index)) {
    return nullptr;
  }
  ast::Symbol* symbol = chain[static_cast<size_t>(index)];
  ast::Symbol* nextSymbol = chain[static_cast<size_t>(index) + 1];
  if (!core::hasFlag(nextSymbol->checkFlags(), ast::CheckFlags::Instantiated)) {
    return nullptr;
  }
  ast::Symbol* targetSymbol = symbol;
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias) && !ch->canGetTypeParametersOfClassOrInterface(symbol)) {
    targetSymbol = ch->resolveAlias(symbol);
  }
  if (!ch->canGetTypeParametersOfClassOrInterface(targetSymbol)) {
    return nullptr;
  }
  std::vector<Type*> params = getTypeParametersOfClassOrInterface(targetSymbol);
  ValueSymbolLinks* links = ch->valueSymbolLinks_.tryGet(nextSymbol);
  if (TypeMapper* targetMapper = links != nullptr ? links->mapper : nullptr; targetMapper != nullptr) {
    for (Type*& param : params) {
      param = getMappedType(*ch, param, targetMapper);
    }
  }
  return mapToTypeNodes(params, false);
}

ast::NodeList* NodeBuilderImpl::lookupExpressionChainTypeArgumentNodes(std::span<ast::Symbol* const> chain, int index) {
  if (!shouldWriteTypeParametersInQualifiedName(chain, index)) {
    return nullptr;
  }
  ast::Symbol* symbol = chain[static_cast<size_t>(index)];
  if (!ctx->typeParameterSymbolList.insert(symbol).second) {
    return nullptr;
  }
  if (ast::NodeList* typeArgumentNodes = lookupInstantiatedTypeArgumentNodes(chain, index);
      typeArgumentNodes != nullptr) {
    return typeArgumentNodes;
  }
  std::vector<ast::Node*> typeParameterNodes = typeParametersToTypeParameterDeclarations(symbol);
  return typeParameterNodes.empty() ? nullptr : f->newNodeList(typeParameterNodes);
}

bool NodeBuilderImpl::shouldWriteTypeParametersInQualifiedName(std::span<ast::Symbol* const> chain, int index) {
  return core::hasFlag(ctx->flags, nodebuilder::Flags::WriteTypeParametersInQualifiedName) &&
         index < static_cast<int>(chain.size()) - 1;
}

}  // namespace tspp::checker
