// Go checker/nodebuilderimpl.go, part 3: property names and the members of written object types.

#include <algorithm>
#include <string>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"
#include "jsnum/string.hpp"
#include "scanner/utilities.hpp"

namespace tspp::checker {

PropertyNameNodeKind classifyPropertyName(std::string_view name, bool stringNamed, bool isMethod) {
  if (isMethod && name == "new") {
    return PropertyNameNodeKind::StringLiteral;
  }
  if (scanner::isIdentifierText(name, core::LanguageVariant::Standard)) {
    return PropertyNameNodeKind::Identifier;
  }
  return !stringNamed && jsnum::isNumericLiteralName(name) && jsnum::fromString(name).value >= 0
             ? PropertyNameNodeKind::NumericLiteral
             : PropertyNameNodeKind::StringLiteral;
}

ast::Node* NodeBuilderImpl::createPropertyNameNodeForIdentifierOrLiteral(std::string_view name, bool singleQuote,
                                                                         bool stringNamed, bool isMethod,
                                                                         ast::Symbol* symbol) {
  switch (classifyPropertyName(name, stringNamed, isMethod)) {
    case PropertyNameNodeKind::Identifier:
      return newIdentifier(name, symbol);
    case PropertyNameNodeKind::NumericLiteral:
      return f->newNumericLiteral(name, ast::TokenFlags::None);
    default:
      return f->newStringLiteral(name, singleQuote ? ast::TokenFlags::SingleQuote : ast::TokenFlags::None);
  }
}

bool NodeBuilderImpl::isStringNamed(ast::Node* d) {
  ast::Node* name = ast::getNameOfDeclaration(d);
  if (name == nullptr) {
    return false;
  }
  if (ast::isComputedPropertyName(name)) {
    return core::hasFlag(ch->checkExpression(name->expression())->flags, TypeFlags::StringLike);
  }
  if (ast::isElementAccessExpression(name)) {
    return core::hasFlag(ch->checkExpression(name->asElementAccessExpression()->argumentExpression)->flags,
                         TypeFlags::StringLike);
  }
  return ast::isStringLiteral(name);
}

bool NodeBuilderImpl::isSingleQuotedStringNamed(ast::Node* d) {
  ast::Node* name = ast::getNameOfDeclaration(d);
  return name != nullptr && ast::isStringLiteral(name) &&
         core::hasFlag(name->asStringLiteral()->tokenFlags, ast::TokenFlags::SingleQuote);
}

ast::Node* NodeBuilderImpl::getPropertyNameNodeForSymbol(ast::Symbol* symbol, ast::Node* enclosingDeclaration) {
  // A hash-private name is copied from its declaration.
  if (symbol->valueDeclaration() != nullptr) {
    ast::Node* declName = symbol->valueDeclaration()->name();
    if (declName != nullptr && ast::isPrivateIdentifier(declName)) {
      return f->deepCloneNode(declName);
    }
  }
  bool stringNamed = !symbol->declarations().empty() &&
                     std::ranges::all_of(symbol->declarations(), [&](ast::Node* d) { return isStringNamed(d); });
  bool singleQuote = !symbol->declarations().empty() && std::ranges::all_of(symbol->declarations(), [&](ast::Node* d) {
    return isSingleQuotedStringNamed(d);
  });
  bool isMethod = core::hasFlag(symbol->flags(), ast::SymbolFlags::Method);
  if (ast::Node* fromNameType =
          getPropertyNameNodeForSymbolFromNameType(symbol, enclosingDeclaration, singleQuote, stringNamed, isMethod);
      fromNameType != nullptr) {
    return fromNameType;
  }
  std::string name(symbol->name());
  std::string privateNamePrefix = std::string(ast::internalSymbolNamePrefix) + "#";
  if (name.starts_with(privateNamePrefix)) {
    // Symbol IDs are unstable, so #nnn# becomes #private#.
    name = name.substr(privateNamePrefix.size());
    size_t digits = 0;
    while (digits < name.size() && name[digits] >= '0' && name[digits] <= '9') {
      ++digits;
    }
    name = "__#private" + name.substr(digits);
  }
  return createPropertyNameNodeForIdentifierOrLiteral(name, singleQuote, stringNamed, isMethod, symbol);
}

// See getNameOfSymbolFromNameType for the string equivalent.
ast::Node* NodeBuilderImpl::getPropertyNameNodeForSymbolFromNameType(ast::Symbol* symbol,
                                                                     ast::Node* enclosingDeclaration, bool singleQuote,
                                                                     bool stringNamed, bool isMethod) {
  ValueSymbolLinks* links = ch->valueSymbolLinks_.tryGet(symbol);
  if (links == nullptr) {
    return nullptr;
  }
  Type* nameType = links->getNameType();
  if (nameType == nullptr) {
    return nullptr;
  }
  ast::Node* enumEnclosingDeclaration = enclosingDeclaration;
  if (enumEnclosingDeclaration == nullptr && ctx->enclosingFile != nullptr) {
    enumEnclosingDeclaration = ctx->enclosingFile;
  }
  if (core::hasFlag(nameType->flags, TypeFlags::EnumLiteral)) {
    ast::Symbol* enumSymbol = nameType->symbol->parent() != nullptr ? nameType->symbol->parent() : nameType->symbol;
    if (enumEnclosingDeclaration != nullptr &&
        ch->isSymbolAccessibleByFlags(enumSymbol, enumEnclosingDeclaration, ast::SymbolFlags::Value)) {
      ast::Node* saveEnclosingDeclaration = ctx->enclosingDeclaration;
      ctx->enclosingDeclaration = enumEnclosingDeclaration;
      ast::Node* result = f->newComputedPropertyName(symbolToExpression(nameType->symbol, ast::SymbolFlags::Value));
      ctx->enclosingDeclaration = saveEnclosingDeclaration;
      return result;
    }
  }
  if (core::hasFlag(nameType->flags, TypeFlags::StringOrNumberLiteral)) {
    std::string name;
    const LiteralValue& value = nameType->asLiteralType()->value;
    if (const auto* num = std::get_if<jsnum::Number>(&value)) {
      name = num->toString();
    } else if (const auto* str = std::get_if<std::string_view>(&value)) {
      name = std::string(*str);
    }
    if (!scanner::isIdentifierText(name, core::LanguageVariant::Standard) &&
        (stringNamed || !jsnum::isNumericLiteralName(name))) {
      return f->newStringLiteral(name, singleQuote ? ast::TokenFlags::SingleQuote : ast::TokenFlags::None);
    }
    if (jsnum::isNumericLiteralName(name) && name[0] == '-') {
      return f->newComputedPropertyName(f->newPrefixUnaryExpression(
          ast::Kind::MinusToken, f->newNumericLiteral(name.substr(1), ast::TokenFlags::None)));
    }
    return createPropertyNameNodeForIdentifierOrLiteral(name, singleQuote, stringNamed, isMethod, symbol);
  }
  if (core::hasFlag(nameType->flags, TypeFlags::UniqueESSymbol)) {
    // trackComputedName tracked the reference in the destination scope; spelling it in the source scope must not
    // paint that scope's declarations visible.
    return f->newComputedPropertyName(symbolToExpressionWorker(nameType->symbol, ast::SymbolFlags::Value));
  }
  return nullptr;
}

void NodeBuilderImpl::addPropertyToElementList(ast::Symbol* propertySymbol, std::vector<ast::Node*>& typeElements) {
  bool propertyIsReverseMapped = core::hasFlag(propertySymbol->checkFlags(), ast::CheckFlags::ReverseMapped);
  Type* propertyType =
      shouldUsePlaceholderForProperty(propertySymbol) ? ch->anyType_ : ch->getNonMissingTypeOfSymbol(propertySymbol);
  ast::Node* saveEnclosingDeclaration = ctx->enclosingDeclaration;
  ctx->enclosingDeclaration = nullptr;
  if (isLateBoundName(propertySymbol->name())) {
    if (!propertySymbol->declarations().empty()) {
      ast::Node* decl = propertySymbol->declarations()[0];
      if (ch->hasLateBindableName(decl)) {
        if (ast::isBinaryExpression(decl)) {
          ast::Node* name = ast::getNameOfDeclaration(decl);
          if (name != nullptr && ast::isElementAccessExpression(name) &&
              ast::isPropertyAccessEntityNameExpression(name->asElementAccessExpression()->argumentExpression,
                                                        false /*allowJs*/)) {
            trackComputedName(name->asElementAccessExpression()->argumentExpression, saveEnclosingDeclaration);
          }
        } else {
          trackComputedName(decl->name()->expression(), saveEnclosingDeclaration);
        }
      }
    } else {
      ctx->tracker->reportNonSerializableProperty(ch->symbolToString(propertySymbol));
    }
  }
  if (propertySymbol->valueDeclaration() != nullptr) {
    ctx->enclosingDeclaration = propertySymbol->valueDeclaration();
  } else if (!propertySymbol->declarations().empty() && propertySymbol->declarations()[0] != nullptr) {
    ctx->enclosingDeclaration = propertySymbol->declarations()[0];
  } else {
    ctx->enclosingDeclaration = saveEnclosingDeclaration;
  }
  ast::Node* propertyName = getPropertyNameNodeForSymbol(propertySymbol, saveEnclosingDeclaration);
  ctx->enclosingDeclaration = saveEnclosingDeclaration;
  ctx->approximateLength += static_cast<int>(ast::symbolName(propertySymbol).size()) + 1;

  if (core::hasFlag(propertySymbol->flags(), ast::SymbolFlags::Accessor)) {
    Type* writeType = ch->getWriteTypeOfSymbol(propertySymbol);
    if (!ch->isErrorType(propertyType) && !ch->isErrorType(writeType)) {
      ast::Node* propDeclaration = ast::getDeclarationOfKind(propertySymbol, ast::Kind::PropertyDeclaration);
      bool inClass = propertySymbol->parent() != nullptr &&
                     core::hasFlag(propertySymbol->parent()->flags(), ast::SymbolFlags::Class);
      if (propertyType != writeType || (inClass && propDeclaration == nullptr)) {
        ValueSymbolLinks* links = ch->valueSymbolLinks_.tryGet(propertySymbol);
        TypeMapper* symbolMapper = links != nullptr ? links->mapper : nullptr;
        SignatureToSignatureDeclarationOptions options;
        options.name = propertyName;
        if (ast::Node* getterDeclaration = ast::getDeclarationOfKind(propertySymbol, ast::Kind::GetAccessor);
            getterDeclaration != nullptr) {
          Signature* getterSignature = ch->getSignatureFromDeclaration(getterDeclaration);
          if (symbolMapper != nullptr) {
            getterSignature = ch->instantiateSignature(getterSignature, symbolMapper);
          }
          typeElements.push_back(
              signatureToSignatureDeclarationHelper(getterSignature, ast::Kind::GetAccessor, &options));
        }
        if (ast::Node* setterDeclaration = ast::getDeclarationOfKind(propertySymbol, ast::Kind::SetAccessor);
            setterDeclaration != nullptr) {
          Signature* setterSignature = ch->getSignatureFromDeclaration(setterDeclaration);
          if (symbolMapper != nullptr) {
            setterSignature = ch->instantiateSignature(setterSignature, symbolMapper);
          }
          typeElements.push_back(
              signatureToSignatureDeclarationHelper(setterSignature, ast::Kind::SetAccessor, &options));
        }
        return;
      }
      if (inClass && propDeclaration != nullptr &&
          std::ranges::any_of(propDeclaration->modifierNodes(),
                              [](ast::Node* m) { return m->kind == ast::Kind::AccessorKeyword; })) {
        SignatureToSignatureDeclarationOptions options;
        options.name = propertyName;
        Signature* fakeGetterSignature =
            ch->newSignature(SignatureFlags::None, nullptr, {}, nullptr, {}, propertyType, nullptr, 0);
        typeElements.push_back(
            signatureToSignatureDeclarationHelper(fakeGetterSignature, ast::Kind::GetAccessor, &options));
        ast::Symbol* setterParam = ch->newSymbol(ast::SymbolFlags::FunctionScopedVariable, "arg");
        ch->valueSymbolLinks_.get(setterParam)->resolvedType = writeType;
        ast::Symbol* setterParams[] = {setterParam};
        Signature* fakeSetterSignature =
            ch->newSignature(SignatureFlags::None, nullptr, {}, nullptr,
                             ch->arena_.copyArray<ast::Symbol*>(setterParams), ch->voidType_, nullptr, 0);
        typeElements.push_back(
            signatureToSignatureDeclarationHelper(fakeSetterSignature, ast::Kind::SetAccessor, &options));
        return;
      }
    }
  }

  ast::Node* optionalToken = core::hasFlag(propertySymbol->flags(), ast::SymbolFlags::Optional)
                                 ? f->newToken(ast::Kind::QuestionToken)
                                 : nullptr;
  if (core::hasFlag(propertySymbol->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::Method) &&
      ch->getPropertiesOfObjectType(propertyType).empty() && !ch->isReadonlySymbol(propertySymbol)) {
    std::span<Signature* const> signatures = ch->getSignaturesOfType(
        ch->filterType(propertyType, [](Type* t) { return !core::hasFlag(t->flags, TypeFlags::Undefined); }),
        SignatureKind::Call);
    SignatureToSignatureDeclarationOptions options;
    options.name = propertyName;
    options.questionToken = optionalToken;
    for (Signature* signature : signatures) {
      typeElements.push_back(signatureToSignatureDeclarationHelper(signature, ast::Kind::MethodSignature, &options));
    }
    if (!signatures.empty() || optionalToken == nullptr) {
      return;
    }
  }
  ast::Node* propertyTypeNode = nullptr;
  if (shouldUsePlaceholderForProperty(propertySymbol)) {
    propertyTypeNode = createElidedInformationPlaceholder();
  } else {
    if (propertyIsReverseMapped) {
      ctx->reverseMappedStack.push_back(propertySymbol);
    }
    propertyTypeNode = propertyType != nullptr
                           ? serializeTypeForDeclaration(nullptr, propertyType, propertySymbol, true)
                           : f->newKeywordTypeNode(ast::Kind::AnyKeyword);
    if (propertyIsReverseMapped) {
      ctx->reverseMappedStack.pop_back();
    }
  }
  ast::ModifierList* modifiers = nullptr;
  if (ch->isReadonlySymbol(propertySymbol)) {
    ast::Node* readonlyModifier[] = {f->newModifier(ast::Kind::ReadonlyKeyword)};
    modifiers = f->newModifierList(readonlyModifier);
    ctx->approximateLength += 9;
  }
  typeElements.push_back(
      f->newPropertySignatureDeclaration(modifiers, propertyName, optionalToken, propertyTypeNode, nullptr));
}

ast::NodeList* NodeBuilderImpl::createTypeNodesFromResolvedType(Type* resolvedType) {
  StructuredType* resolved = resolvedType->asStructuredType();
  if (checkTruncationLength()) {
    if (core::hasFlag(ctx->flags, nodebuilder::Flags::NoTruncation)) {
      ast::Node* elements[] = {emitContext->addSyntheticTrailingComment(
          f->newNotEmittedTypeElement(), ast::Kind::MultiLineCommentTrivia, "elided", false /*hasTrailingNewLine*/)};
      return f->newNodeList(elements);
    }
    ast::Node* elements[] = {
        f->newPropertySignatureDeclaration(nullptr, f->newIdentifier("..."), nullptr, nullptr, nullptr)};
    return f->newNodeList(elements);
  }
  std::vector<ast::Node*> typeElements;
  for (Signature* signature : ch->structuredCallSignatures(resolved)) {
    typeElements.push_back(signatureToSignatureDeclarationHelper(signature, ast::Kind::CallSignature, nullptr));
  }
  for (Signature* signature : ch->structuredConstructSignatures(resolved)) {
    if (core::hasFlag(signature->flags, SignatureFlags::Abstract)) {
      continue;
    }
    typeElements.push_back(signatureToSignatureDeclarationHelper(signature, ast::Kind::ConstructSignature, nullptr));
  }
  for (IndexInfo* info : ch->structuredIndexInfos(resolved)) {
    ast::Node* typeNode = nullptr;
    if (core::hasFlag(resolvedType->objectFlags, ObjectFlags::ReverseMapped) &&
        core::hasFlag(ctx->flags, nodebuilder::Flags::AllowAnonymousIdentifier)) {
      typeNode = createElidedInformationPlaceholder();
    }
    for (ast::Node* element : indexInfoToObjectComputedNamesOrSignatureDeclaration(info, typeNode)) {
      typeElements.push_back(element);
    }
  }
  std::span<ast::Symbol* const> properties = ch->structuredGetProperties(resolved);
  if (properties.empty()) {
    return f->newNodeList(typeElements);
  }
  size_t i = 0;
  for (ast::Symbol* propertySymbol : properties) {
    if (isExpanding(ctx) && core::hasFlag(propertySymbol->flags(), ast::SymbolFlags::Prototype)) {
      continue;
    }
    ++i;
    if (core::hasFlag(ctx->flags, nodebuilder::Flags::WriteClassExpressionAsTypeLiteral)) {
      if (core::hasFlag(propertySymbol->flags(), ast::SymbolFlags::Prototype)) {
        continue;
      }
      if (core::hasFlag(getDeclarationModifierFlagsFromSymbol(propertySymbol),
                        ast::ModifierFlags::Private | ast::ModifierFlags::Protected)) {
        ctx->tracker->reportPrivateInBaseOfClassExpression(propertySymbol->name());
      }
      if (propertySymbol->name().starts_with(std::string(ast::internalSymbolNamePrefix) + "#")) {
        ctx->tracker->reportPrivateInBaseOfClassExpression(ast::symbolName(propertySymbol));
      }
    }
    if (checkTruncationLength() && (i + 2 < properties.size() - 1)) {
      if (core::hasFlag(ctx->flags, nodebuilder::Flags::NoTruncation)) {
        typeElements.back() = emitContext->addSyntheticTrailingComment(
            typeElements.back(), ast::Kind::MultiLineCommentTrivia,
            "... " + std::to_string(properties.size() - i) + " more elided ...", false /*hasTrailingNewLine*/);
      } else {
        typeElements.push_back(f->newPropertySignatureDeclaration(
            nullptr, f->newIdentifier("... " + std::to_string(properties.size() - i) + " more ..."), nullptr, nullptr,
            nullptr));
      }
      addPropertyToElementList(properties.back(), typeElements);
      break;
    }
    addPropertyToElementList(propertySymbol, typeElements);
  }
  return typeElements.empty() ? nullptr : f->newNodeList(typeElements);
}

ast::Node* NodeBuilderImpl::createTypeNodeFromObjectType(Type* t) {
  if (ch->isGenericMappedType(t) ||
      (core::hasFlag(t->objectFlags, ObjectFlags::Mapped) && ch->mappedContainsError(t->asMappedType()))) {
    return createMappedTypeNodeFromType(t);
  }
  StructuredType* resolved = ch->resolveStructuredTypeMembers(t);
  std::span<Signature* const> callSigs = ch->structuredCallSignatures(resolved);
  std::span<Signature* const> ctorSigs = ch->structuredConstructSignatures(resolved);
  if (ch->structuredGetProperties(resolved).empty() && ch->structuredIndexInfos(resolved).empty()) {
    if (callSigs.empty() && ctorSigs.empty()) {
      ctx->approximateLength += 2;
      ast::Node* result = f->newTypeLiteralNode(f->newNodeList({}));
      emitContext->setEmitFlags(result, printer::EmitFlags::SingleLine);
      return result;
    }
    if (callSigs.size() == 1 && ctorSigs.empty()) {
      return signatureToSignatureDeclarationHelper(callSigs[0], ast::Kind::FunctionType, nullptr);
    }
    if (ctorSigs.size() == 1 && callSigs.empty()) {
      return signatureToSignatureDeclarationHelper(ctorSigs[0], ast::Kind::ConstructorType, nullptr);
    }
  }
  std::vector<Signature*> abstractSignatures;
  for (Signature* signature : ctorSigs) {
    if (core::hasFlag(signature->flags, SignatureFlags::Abstract)) {
      abstractSignatures.push_back(signature);
    }
  }
  if (!abstractSignatures.empty()) {
    std::vector<Type*> types;
    for (Signature* s : abstractSignatures) {
      types.push_back(ch->getOrCreateTypeFromSignature(s));
    }
    // The type elements other than abstract constructors.
    size_t propertyCount = ch->structuredGetProperties(resolved).size();
    if (core::hasFlag(ctx->flags, nodebuilder::Flags::WriteClassExpressionAsTypeLiteral)) {
      propertyCount =
          static_cast<size_t>(std::ranges::count_if(ch->structuredGetProperties(resolved), [](ast::Symbol* p) {
            return !core::hasFlag(p->flags(), ast::SymbolFlags::Prototype);
          }));
    }
    size_t typeElementCount = callSigs.size() + (ctorSigs.size() - abstractSignatures.size()) +
                              ch->structuredIndexInfos(resolved).size() + propertyCount;
    // An empty object literal is left out when nothing else is on the static side: `abstract class C { }` is
    // `abstract new () => {}`, not `(abstract new () => {}) & {}`.
    if (typeElementCount != 0) {
      types.push_back(getResolvedTypeWithoutAbstractConstructSignatures(t));
    }
    return typeToTypeNode(ch->getIntersectionType(types));
  }
  std::function<void()> restoreFlags = saveRestoreFlags();
  ctx->flags |= nodebuilder::Flags::InObjectTypeLiteral;
  ast::NodeList* members = createTypeNodesFromResolvedType(t);
  restoreFlags();
  ast::Node* typeLiteralNode = f->newTypeLiteralNode(members);
  ctx->approximateLength += 2;
  emitContext->setEmitFlags(typeLiteralNode, core::hasFlag(ctx->flags, nodebuilder::Flags::MultilineObjectLiterals)
                                                 ? printer::EmitFlags::None
                                                 : printer::EmitFlags::SingleLine);
  return typeLiteralNode;
}

ast::Symbol* getTypeAliasForTypeLiteral(Checker* c, Type* t) {
  if (t->symbol != nullptr && core::hasFlag(t->symbol->flags(), ast::SymbolFlags::TypeLiteral) &&
      !t->symbol->declarations().empty()) {
    ast::Node* node = ast::walkUpParenthesizedTypes(t->symbol->declarations()[0]->parent);
    if (ast::isTypeAliasDeclaration(node)) {
      return c->getSymbolOfDeclaration(node);
    }
  }
  return nullptr;
}

std::pair<bool, ast::Symbol*> NodeBuilderImpl::shouldWriteTypeOfFunctionSymbol(ast::Symbol* symbol, TypeId typeId) {
  // `typeof C.name` can only be written when the member name is a valid identifier.
  bool isStaticMethodSymbol =
      core::hasFlag(symbol->flags(), ast::SymbolFlags::Method) &&
      scanner::isIdentifierText(symbol->name(), core::LanguageVariant::Standard) &&
      std::ranges::any_of(symbol->declarations(), [&](ast::Node* declaration) {
        return ast::isStatic(declaration) && !ch->isLateBindableIndexSignature(ast::getNameOfDeclaration(declaration));
      });
  bool isNonLocalFunctionSymbol = false;
  bool isFunctionExpressionSymbol = false;
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Function)) {
    if (symbol->parent() != nullptr) {
      isNonLocalFunctionSymbol = true;
    } else {
      for (ast::Node* declaration : symbol->declarations()) {
        if (declaration->parent->kind == ast::Kind::SourceFile || declaration->parent->kind == ast::Kind::ModuleBlock) {
          isNonLocalFunctionSymbol = true;
          break;
        }
        if (ast::isFunctionExpressionOrArrowFunction(declaration) && ast::isVariableDeclaration(declaration->parent) &&
            ast::isVariableDeclarationList(declaration->parent->parent) &&
            ast::isVariableStatement(declaration->parent->parent->parent) &&
            declaration->parent->parent->parent->parent != nullptr &&
            (declaration->parent->parent->parent->parent->kind == ast::Kind::SourceFile ||
             declaration->parent->parent->parent->parent->kind == ast::Kind::ModuleBlock)) {
          isNonLocalFunctionSymbol = true;
          isFunctionExpressionSymbol = true;
          break;
        }
      }
    }
  }
  if (isStaticMethodSymbol || isNonLocalFunctionSymbol) {
    if (isFunctionExpressionSymbol && symbol->valueDeclaration() != nullptr &&
        symbol->valueDeclaration()->parent != nullptr &&
        symbol->valueDeclaration()->parent != ctx->enclosingDeclaration) {
      symbol = ch->getMergedSymbol(ast::nodeSymbol(symbol->valueDeclaration()->parent));
    }
    // typeof is written only for static or non-local functions: those the type itself refers to recursively, and
    // those that name without a visibility error unless structural fallback is off.
    return {(core::hasFlag(ctx->flags, nodebuilder::Flags::UseTypeOfFunction) || ctx->visitedTypes.contains(typeId)) &&
                (!core::hasFlag(ctx->flags, nodebuilder::Flags::UseStructuralFallback) ||
                 ch->isValueSymbolAccessible(symbol, ctx->enclosingDeclaration)),
            symbol};
  }
  return {false, symbol};
}

ast::Node* NodeBuilderImpl::createAnonymousTypeNode(Type* t) { return createAnonymousTypeNodeEx(t, false, false); }

std::pair<bool, ast::Symbol*> NodeBuilderImpl::shouldEmitTypeOfSymbol(bool forceExpansion, bool forceClassExpansion,
                                                                      ast::SymbolFlags isInstanceType,
                                                                      ast::Symbol* symbol, TypeId typeId) {
  if (forceExpansion) {
    return {false, symbol};
  }
  bool nonFunctionResult =
      (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class) && !forceClassExpansion &&
       ch->getBaseTypeVariableOfClass(symbol) == nullptr &&
       !(symbol->valueDeclaration() != nullptr && ast::isClassLike(symbol->valueDeclaration()) &&
         core::hasFlag(ctx->flags, nodebuilder::Flags::WriteClassExpressionAsTypeLiteral) &&
         (!ast::isClassDeclaration(symbol->valueDeclaration()) ||
          ch->isSymbolAccessible(symbol, ctx->enclosingDeclaration, isInstanceType, false).accessibility !=
              printer::SymbolAccessibility::Accessible))) ||
      core::hasFlag(symbol->flags(), ast::SymbolFlags::Enum | ast::SymbolFlags::ValueModule);
  if (nonFunctionResult) {
    return {true, symbol};
  }
  return shouldWriteTypeOfFunctionSymbol(symbol, typeId);
}

ast::Node* NodeBuilderImpl::createAnonymousTypeNodeEx(Type* t, bool forceClassExpansion, bool forceExpansion) {
  TypeId typeId = t->id;
  ast::Symbol* symbol = t->symbol;
  if (symbol != nullptr) {
    if (core::hasFlag(t->objectFlags, ObjectFlags::InstantiationExpressionType)) {
      ast::Node* existing = t->asInstantiationExpressionType()->node;
      // The node is unreliable for constituents of unions and intersections: with
      // `declare const Err: typeof ErrImpl & (<T>() => T); type ErrAlias<U> = typeof Err<U>;`, each constituent of
      // ErrAlias<number> is associated with `typeof Err<number>`.
      if (ast::isTypeQueryNode(existing) && getTypeFromTypeNode(existing, false) == t) {
        // Reusing the node may fail and fall back to this very type; marking it visited ends that recursion.
        if (ctx->visitedTypes.contains(typeId)) {
          return createElidedInformationPlaceholder();
        }
        ctx->visitedTypes.insert(typeId);
        ast::Node* typeNode = tryReuseExistingNonParameterTypeNode(existing, t, nullptr, nullptr);
        ctx->visitedTypes.erase(typeId);
        if (typeNode != nullptr) {
          return typeNode;
        }
      }
      if (ctx->visitedTypes.contains(typeId)) {
        return createElidedInformationPlaceholder();
      }
      return visitAndTransformType(t, &NodeBuilderImpl::createTypeNodeFromObjectType);
    }
    ast::SymbolFlags isInstanceType = isClassInstanceSide(ch, t) ? ast::SymbolFlags::Type : ast::SymbolFlags::Value;
    // Go: the JS constructor case is still to do.
    if (auto [ok, emitSymbol] =
            shouldEmitTypeOfSymbol(forceExpansion, forceClassExpansion, isInstanceType, symbol, typeId);
        ok) {
      if (shouldExpandType(t, false /*isAlias*/)) {
        ctx->depth++;
      } else {
        return symbolToTypeNode(emitSymbol, isInstanceType, nullptr);
      }
    }
    if (ctx->visitedTypes.contains(typeId)) {
      // An anonymous type literal in a type alias declaration is written as the alias's name.
      if (ast::Symbol* typeAlias = getTypeAliasForTypeLiteral(ch, t); typeAlias != nullptr) {
        return symbolToTypeNode(typeAlias, ast::SymbolFlags::Type, nullptr);
      }
      return createElidedInformationPlaceholder();
    }
    return visitAndTransformType(t, &NodeBuilderImpl::createTypeNodeFromObjectType);
  }
  if (core::hasFlag(t->objectFlags, ObjectFlags::ReverseMapped) &&
      !core::hasFlag(ctx->flags, nodebuilder::Flags::AllowAnonymousIdentifier)) {
    if (ctx->visitedTypes.contains(typeId)) {
      return createElidedInformationPlaceholder();
    }
    return visitAndTransformType(t, &NodeBuilderImpl::createTypeNodeFromObjectType);
  }
  // Reverse mapped types use property and index signature placeholders for display.
  return createTypeNodeFromObjectType(t);
}

Type* NodeBuilderImpl::getTypeFromTypeNode(ast::Node* node, bool noMappedTypes) {
  if (node->parent == nullptr) {
    return ch->errorType_;
  }
  Type* t = ch->getTypeFromTypeNode(node);
  if (ctx->mapper == nullptr) {
    return t;
  }
  Type* instantiated = ch->instantiateType(t, ctx->mapper);
  if (noMappedTypes && instantiated != t) {
    return nullptr;
  }
  return instantiated;
}

ast::Node* NodeBuilderImpl::typeToTypeNodeOrCircularityElision(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    if (ctx->visitedTypes.contains(t->id)) {
      if (!core::hasFlag(ctx->flags, nodebuilder::Flags::AllowAnonymousIdentifier)) {
        ctx->encounteredError = true;
        ctx->tracker->reportCyclicStructureError();
      }
      return createElidedInformationPlaceholder();
    }
    return visitAndTransformType(t, &NodeBuilderImpl::typeToTypeNode);
  }
  return typeToTypeNode(t);
}

}  // namespace tspp::checker
