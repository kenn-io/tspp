// Go checker/nodebuilderimpl.go, part 1: context helpers, symbol names and chains, module specifiers and type
// parameters.

#include <algorithm>
#include <map>
#include <string>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"
#include "jsnum/string.hpp"
#include "modulespecifiers/internal.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/util.hpp"
#include "tspath/path.hpp"

namespace tspp::checker {

namespace {

constexpr int defaultMaximumTruncationLength = 160;
constexpr int noTruncationMaximumTruncationLength = 1'000'000;

}  // namespace

NodeBuilderImpl::NodeBuilderImpl(Checker* checker, printer::EmitContext* emitContext_)
    : ch(checker), f(&emitContext_->factory()), emitContext(emitContext_), pc(&checker->pseudoChecker()) {}

std::function<void()> NodeBuilderImpl::saveRestoreFlags() {
  nodebuilder::Flags flags = ctx->flags;
  nodebuilder::InternalFlags internalFlags = ctx->internalFlags;
  int depth = ctx->depth;
  NodeBuilderContext* context = ctx;
  return [context, flags, internalFlags, depth] {
    context->flags = flags;
    context->internalFlags = internalFlags;
    context->depth = depth;
  };
}

bool NodeBuilderImpl::checkTruncationLength() {
  if (ctx->truncating) {
    return ctx->truncating;
  }
  int maxLength = 0;
  if (core::hasFlag(ctx->flags, nodebuilder::Flags::NoTruncation)) {
    maxLength = noTruncationMaximumTruncationLength;
  } else if (ctx->maxTruncationLength > 0) {
    maxLength = ctx->maxTruncationLength;
  } else {
    maxLength = defaultMaximumTruncationLength;
  }
  ctx->truncating = ctx->approximateLength > maxLength;
  return ctx->truncating;
}

// Reports whether t has a named representation that could be inlined as its structural form during hover expansion.
// Filters out lib types. When isAlias is true, checks whether t's alias symbol is from user code (not lib).
bool NodeBuilderImpl::isExpandableType(Type* t, bool isAlias) {
  if (isAlias) {
    return !ch->isLibSymbolForHoverVerbosity(t->alias->symbol);
  }
  if (ch->isLibTypeForHoverVerbosity(t)) {
    return false;
  }
  ObjectFlags objectFlags = t->objectFlags;
  if (core::hasFlag(t->flags, TypeFlags::EnumLike) || core::hasFlag(objectFlags, ObjectFlags::Reference) ||
      core::hasFlag(objectFlags, ObjectFlags::ClassOrInterface)) {
    return true;
  }
  if (core::hasFlag(objectFlags, ObjectFlags::Anonymous) && t->symbol != nullptr &&
      core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Class | ast::SymbolFlags::Enum |
                                            ast::SymbolFlags::ValueModule | ast::SymbolFlags::Function |
                                            ast::SymbolFlags::Method)) {
    return true;
  }
  return false;
}

// Reports whether t is already being processed in the current expansion, excluding the last element (which is the
// type currently being serialized by typeToTypeNode).
bool NodeBuilderImpl::isTypeOnStack(Type* t) {
  for (size_t i = 0; i + 1 < ctx->typeStack.size(); i++) {
    if (ctx->typeStack[i] == t) {
      return true;
    }
  }
  return false;
}

// Decides whether to expand this type at the current depth. Returns true when depth < maxExpansionDepth (expand
// now). At the boundary (depth == maxExpansionDepth), sets canIncreaseExpansionDepth to signal that a higher
// verbosity level would reveal more detail. Returns false when expansion is disabled (maxExpansionDepth < 0), the
// type is not expandable, or the type is cyclic.
bool NodeBuilderImpl::shouldExpandType(Type* t, bool isAlias) {
  if (ctx->maxExpansionDepth < 0) {
    return false;
  }
  if (!isExpandableType(t, isAlias)) {
    return false;
  }
  if (isTypeOnStack(t)) {
    return false;
  }
  if (ctx->depth < ctx->maxExpansionDepth) {
    return true;
  }
  ctx->canIncreaseExpansionDepth = true;
  return false;
}

// Reports whether the current depth is below maxExpansionDepth, meaning type-node reuse should be skipped so
// typeToTypeNode can expand named types.
bool NodeBuilderImpl::isActivelyExpanding() {
  return ctx->maxExpansionDepth > 0 && ctx->depth < ctx->maxExpansionDepth;
}

// Probes whether a type (or its type arguments) could be expanded, for use after type-node reuse where
// shouldExpandType was never called. Delegates to shouldExpandType for the actual check, then recurses into type
// arguments of reference types (e.g., Apple inside Promise<Apple>).
void NodeBuilderImpl::checkTypeExpandability(Type* t) {
  if (ctx->maxExpansionDepth < 0 || t == nullptr || ctx->canIncreaseExpansionDepth) {
    return;
  }
  // Push t onto the type stack so shouldExpandType's cycle detection works correctly.
  ctx->typeStack.push_back(t);
  struct Pop {
    NodeBuilderContext* c;
    ~Pop() { c->typeStack.pop_back(); }
  } pop{ctx};
  // If t is an ancestor in the current expansion, return early to avoid unbounded recursion.
  if (isTypeOnStack(t)) {
    return;
  }
  if (t->alias != nullptr) {
    shouldExpandType(t, true);
  }
  if (!ctx->canIncreaseExpansionDepth) {
    shouldExpandType(t, false);
  }
  if (ctx->canIncreaseExpansionDepth) {
    return;
  }
  // Recurse into type arguments (e.g., check Apple in Promise<Apple>).
  if (core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
    for (Type* arg : ch->getTypeArguments(t)) {
      checkTypeExpandability(arg);
      if (ctx->canIncreaseExpansionDepth) {
        return;
      }
    }
  }
}

namespace {

ast::Node* getLastIdentifier(ast::Node* name) {
  if (ast::isQualifiedName(name)) {
    return name->asQualifiedName()->right;
  }
  return name;
}

std::vector<ast::Node*> getAccessStack(ast::Node* ref) {
  ast::Node* state = ref->asTypeReferenceNode()->typeName;
  std::vector<ast::Node*> ids;
  while (!ast::isIdentifier(state)) {
    auto* entity = state->asQualifiedName();
    ids.insert(ids.begin(), entity->right);
    state = entity->left;
  }
  ids.insert(ids.begin(), state);
  return ids;
}

}  // namespace

ast::Node* NodeBuilderImpl::appendReferenceToType(ast::Node* root, ast::Node* ref) {
  if (ast::isImportTypeNode(root)) {
    auto* imprt = root->asImportTypeNode();
    ast::Node* qualifier = imprt->qualifier;
    for (ast::Node* id : getAccessStack(ref)) {
      qualifier = qualifier != nullptr ? f->newQualifiedName(qualifier, id) : id;
    }
    return f->newImportTypeNode(imprt->isTypeOf, imprt->argument, imprt->attributes, qualifier,
                                ref->typeArgumentList());
  }
  if (ast::isTypeReferenceNode(root)) {
    auto* typeRef = root->asTypeReferenceNode();
    ast::Node* typeName = typeRef->typeName;
    if (core::hasFlag(ctx->flags, nodebuilder::Flags::UseInstantiationExpressions) &&
        typeRef->typeArguments != nullptr && !typeRef->typeArguments->nodes.empty()) {
      // The root's type arguments belong to its last name, ahead of the appended names.
      emitContext->setDisplayTypeArguments(getLastIdentifier(typeName), typeRef->typeArguments);
    }
    for (ast::Node* id : getAccessStack(ref)) {
      typeName = f->newQualifiedName(typeName, id);
    }
    return f->newTypeReferenceNode(typeName, ref->typeArgumentList());
  }
  core::fatal("appendReferenceToType: unexpected root kind");
}

bool isClassInstanceSide(Checker* c, Type* t) {
  return t->symbol != nullptr && core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Class) &&
         (t == c->getDeclaredTypeOfClassOrInterface(t->symbol) ||
          (core::hasFlag(t->flags, TypeFlags::Object) &&
           core::hasFlag(t->objectFlags, ObjectFlags::IsClassInstanceClone)));
}

ast::Node* NodeBuilderImpl::createElidedInformationPlaceholder() {
  ctx->approximateLength += 3;
  if (!core::hasFlag(ctx->flags, nodebuilder::Flags::NoTruncation)) {
    return f->newTypeReferenceNode(f->newIdentifier("..."), nullptr);
  }
  return emitContext->addSyntheticLeadingComment(f->newKeywordTypeNode(ast::Kind::AnyKeyword),
                                                 ast::Kind::MultiLineCommentTrivia, "elided",
                                                 false /*hasTrailingNewLine*/);
}

namespace {

bool isIdentifierTypeReference(ast::Node* node) {
  return ast::isTypeReferenceNode(node) && ast::isIdentifier(node->asTypeReferenceNode()->typeName);
}

bool typesAreSameReference(Type* a, Type* b) {
  return a == b || (a->symbol != nullptr && a->symbol == b->symbol) || (a->alias != nullptr && a->alias == b->alias);
}

}  // namespace

ast::NodeList* NodeBuilderImpl::mapToTypeNodes(std::span<Type* const> list, bool isBareList) {
  if (list.empty()) {
    return nullptr;
  }
  if (checkTruncationLength()) {
    if (!isBareList) {
      ast::Node* node = core::hasFlag(ctx->flags, nodebuilder::Flags::NoTruncation)
                            ? emitContext->addSyntheticLeadingComment(f->newKeywordTypeNode(ast::Kind::AnyKeyword),
                                                                      ast::Kind::MultiLineCommentTrivia, "elided",
                                                                      false /*hasTrailingNewLine*/)
                            : f->newTypeReferenceNode(f->newIdentifier("..."), nullptr);
      ast::Node* nodes[] = {node};
      return f->newNodeList(nodes);
    }
    if (list.size() > 2) {
      ast::Node* nodes[3] = {typeToTypeNode(list[0]), nullptr, typeToTypeNode(list.back())};
      if (core::hasFlag(ctx->flags, nodebuilder::Flags::NoTruncation)) {
        nodes[1] = emitContext->addSyntheticLeadingComment(
            f->newKeywordTypeNode(ast::Kind::AnyKeyword), ast::Kind::MultiLineCommentTrivia,
            "... " + std::to_string(list.size() - 2) + " more elided ...", false /*hasTrailingNewLine*/);
      } else {
        nodes[1] =
            f->newTypeReferenceNode(f->newIdentifier("... " + std::to_string(list.size() - 2) + " more ..."), nullptr);
      }
      return f->newNodeList(nodes);
    }
  }

  bool mayHaveNameCollisions = !core::hasFlag(ctx->flags, nodebuilder::Flags::UseFullyQualifiedType);
  struct SeenName {
    Type* t;
    size_t i;
  };
  // Go MultiMap keeps names in insertion order of first occurrence.
  std::vector<std::pair<std::string, std::vector<SeenName>>> seenNames;
  std::vector<ast::Node*> result;
  result.reserve(list.size());
  for (size_t i = 0; i < list.size(); ++i) {
    size_t displayIndex = i + 1;
    if (checkTruncationLength() && (displayIndex + 2 < list.size() - 1)) {
      if (core::hasFlag(ctx->flags, nodebuilder::Flags::NoTruncation)) {
        result.push_back(emitContext->addSyntheticLeadingComment(
            f->newKeywordTypeNode(ast::Kind::AnyKeyword), ast::Kind::MultiLineCommentTrivia,
            "... " + std::to_string(list.size() - displayIndex) + " more elided ...", false /*hasTrailingNewLine*/));
      } else {
        result.push_back(f->newTypeReferenceNode(
            f->newIdentifier("... " + std::to_string(list.size() - displayIndex) + " more ..."), nullptr));
      }
      if (ast::Node* typeNode = typeToTypeNode(list.back()); typeNode != nullptr) {
        result.push_back(typeNode);
      }
      break;
    }
    ctx->approximateLength += 2;  // whitespace and separator
    ast::Node* typeNode = typeToTypeNode(list[i]);
    if (typeNode != nullptr) {
      result.push_back(typeNode);
      if (mayHaveNameCollisions && isIdentifierTypeReference(typeNode)) {
        std::string name(typeNode->asTypeReferenceNode()->typeName->text());
        auto it = std::ranges::find_if(seenNames, [&](const auto& entry) { return entry.first == name; });
        if (it == seenNames.end()) {
          seenNames.push_back({name, {}});
          it = seenNames.end() - 1;
        }
        it->second.push_back(SeenName{list[i], result.size() - 1});
      }
    }
  }
  if (mayHaveNameCollisions) {
    // Names written more than once for different types are written fully qualified, so `[Foo, Foo]` from two
    // namespaces does not read as one type.
    std::function<void()> restoreFlags = saveRestoreFlags();
    ctx->flags |= nodebuilder::Flags::UseFullyQualifiedType;
    for (const auto& [name, types] : seenNames) {
      bool homogeneous =
          std::ranges::all_of(types, [&](const SeenName& seen) { return typesAreSameReference(types[0].t, seen.t); });
      if (!homogeneous) {
        for (const SeenName& seen : types) {
          result[seen.i] = typeToTypeNode(seen.t);
        }
      }
    }
    restoreFlags();
  }
  return f->newNodeList(result);
}

ast::Node* NodeBuilderImpl::serializeTypeName(ast::Node* node, bool isTypeOf, ast::NodeList* typeArguments) {
  ast::SymbolFlags meaning = isTypeOf ? ast::SymbolFlags::Value : ast::SymbolFlags::Type;
  ast::Symbol* symbol = ch->resolveEntityName(node, meaning, true, false, node);
  if (symbol == nullptr) {
    return nullptr;
  }
  ast::Symbol* resolvedSymbol = symbol;
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
    resolvedSymbol = ch->resolveAlias(symbol);
  }
  if (ch->isSymbolAccessible(symbol, ctx->enclosingDeclaration, meaning, false).accessibility !=
      printer::SymbolAccessibility::Accessible) {
    return nullptr;
  }
  return symbolToTypeNode(resolvedSymbol, meaning, typeArguments);
}

void NodeBuilderImpl::setCommentRange(ast::Node* node, ast::Node* range) {
  if (range != nullptr && ctx->enclosingFile != nullptr && ctx->enclosingFile == ast::getSourceFileOfNode(range)) {
    // Copy comments to node for declaration emit
    emitContext->assignCommentRange(node, range);
  }
}

bool NodeBuilderImpl::typeNodeIsEquivalentToType(ast::Node* annotatedDeclaration, Type* t, Type* typeFromTypeNode) {
  if (typeFromTypeNode == t) {
    return true;
  }
  if (annotatedDeclaration == nullptr) {
    return false;
  }
  // Go: this used to be hasEffectiveQuestionToken for JSDoc.
  if (isOptionalDeclaration(annotatedDeclaration)) {
    return ch->getTypeWithFacts(t, TypeFacts::NEUndefined) == typeFromTypeNode;
  }
  return false;
}

bool NodeBuilderImpl::canReuseExistingJSTypeNode(ast::Node* existing, Type* t) {
  return ch->getIntendedTypeFromJSDocTypeReference(existing) == nullptr &&
         existingTypeNodeIsNotReferenceOrIsReferenceWithCompatibleTypeArgumentCount(existing, t);
}

ast::Symbol* NodeBuilderImpl::tryGetResolvedSymbolFromTypeNode(ast::Node* node) {
  if (node == nullptr || node->parent == nullptr) {
    return nullptr;
  }
  ch->getTypeFromTypeNode(node);  // resolves the symbol
  SymbolNodeLinks* links = ch->symbolNodeLinks_.tryGet(node);
  return links == nullptr ? nullptr : links->resolvedSymbol;
}

bool NodeBuilderImpl::existingTypeNodeIsNotReferenceOrIsReferenceWithCompatibleTypeArgumentCount(ast::Node* existing,
                                                                                                 Type* t) {
  // In JS, `Foo` can mean `Foo<any>`; that original `Foo` is not kept.
  if (!core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
    return true;
  }
  if (!ast::isTypeReferenceNode(existing)) {
    return true;
  }
  ast::Symbol* symbol = tryGetResolvedSymbolFromTypeNode(existing);
  if (symbol == nullptr) {
    return true;
  }
  // The reference and the type must have the same target before their type argument counts are compared.
  Type* existingTarget = ch->getDeclaredTypeOfSymbol(symbol);
  if (existingTarget == nullptr || existingTarget != t->target()) {
    return true;
  }
  return existing->typeArguments().size() >=
         static_cast<size_t>(ch->getMinTypeArgumentCount(t->target()->asInterfaceType()->typeParameters()));
}

ast::Node* NodeBuilderImpl::tryReuseExistingNonParameterTypeNode(ast::Node* existing, Type* t, ast::Node* host,
                                                                 Type* annotationType) {
  if (host == nullptr) {
    host = ctx->enclosingDeclaration;
  }
  if (annotationType == nullptr) {
    annotationType = getTypeFromTypeNode(existing, true);
  }
  if (annotationType != nullptr && typeNodeIsEquivalentToType(host, t, annotationType) &&
      canReuseExistingJSTypeNode(existing, t)) {
    if (ast::Node* result = tryReuseExistingNodeHelper(existing); result != nullptr) {
      return result;
    }
  }
  return nullptr;
}

Type* NodeBuilderImpl::getResolvedTypeWithoutAbstractConstructSignatures(Type* t) {
  StructuredType* structured = t->asStructuredType();
  auto existingConstructSigs = ch->structuredConstructSignatures(structured);
  if (existingConstructSigs.empty()) {
    return t;
  }
  if (const StructuredTypeExtra* extra = ch->structuredExtra(structured);
      extra != nullptr && extra->objectTypeWithoutAbstractConstructSignatures != nullptr) {
    return extra->objectTypeWithoutAbstractConstructSignatures;
  }
  std::vector<Signature*> constructSignatures;
  for (Signature* signature : existingConstructSigs) {
    if (!core::hasFlag(signature->flags, SignatureFlags::Abstract)) {
      constructSignatures.push_back(signature);
    }
  }
  if (constructSignatures.size() == existingConstructSigs.size()) {
    ch->ensureStructuredExtra(structured)->objectTypeWithoutAbstractConstructSignatures = t;
    return t;
  }
  Type* typeCopy =
      ch->newAnonymousType(t->symbol, ch->structuredGetMembers(structured), ch->structuredCallSignatures(structured),
                           ch->arena_.copyArray<Signature*>(constructSignatures), ch->structuredIndexInfos(structured));
  ch->ensureStructuredExtra(structured)->objectTypeWithoutAbstractConstructSignatures = typeCopy;
  ch->ensureStructuredExtra(typeCopy->asStructuredType())->objectTypeWithoutAbstractConstructSignatures = typeCopy;
  return typeCopy;
}

ast::Node* NodeBuilderImpl::symbolToNode(ast::Symbol* symbol, ast::SymbolFlags meaning) {
  if (core::hasFlag(ctx->internalFlags, nodebuilder::InternalFlags::WriteComputedProps)) {
    if (symbol->valueDeclaration() != nullptr) {
      ast::Node* name = ast::getNameOfDeclaration(symbol->valueDeclaration());
      if (name != nullptr && ast::isComputedPropertyName(name)) {
        return name;
      }
    }
    if (ValueSymbolLinks* links = ch->valueSymbolLinks_.tryGet(symbol); links != nullptr) {
      Type* nameType = links->getNameType();
      if (nameType != nullptr && core::hasFlag(nameType->flags, TypeFlags::EnumLiteral | TypeFlags::UniqueESSymbol)) {
        ast::Node* oldEnclosing = ctx->enclosingDeclaration;
        ctx->enclosingDeclaration = nameType->symbol->valueDeclaration();
        ast::Node* result = f->newComputedPropertyName(symbolToExpressionWorker(nameType->symbol, meaning));
        ctx->enclosingDeclaration = oldEnclosing;
        return result;
      }
    }
  }
  return symbolToExpression(symbol, meaning);
}

ast::Node* NodeBuilderImpl::symbolToName(ast::Symbol* symbol, ast::SymbolFlags meaning, bool expectsIdentifier) {
  std::vector<ast::Symbol*> chain = lookupSymbolChain(symbol, meaning, false);
  if (expectsIdentifier && chain.size() != 1 && !ctx->encounteredError &&
      core::hasFlag(ctx->flags, nodebuilder::Flags::AllowQualifiedNameInPlaceOfIdentifier)) {
    ctx->encounteredError = true;
  }
  return createEntityNameFromSymbolChain(chain, static_cast<int>(chain.size()) - 1);
}

ast::Node* NodeBuilderImpl::createEntityNameFromSymbolChain(std::span<ast::Symbol* const> chain, int index) {
  ast::Symbol* symbol = chain[static_cast<size_t>(index)];
  if (index == 0) {
    ctx->flags |= nodebuilder::Flags::InInitialEntityName;
  }
  std::string symbolName = getNameOfSymbolAsWritten(symbol);
  if (index == 0) {
    ctx->flags ^= nodebuilder::Flags::InInitialEntityName;
  }
  ast::Node* identifier = newIdentifier(symbolName, symbol);
  emitContext->addEmitFlags(identifier, printer::EmitFlags::NoAsciiEscaping);
  if (index > 0) {
    return f->newQualifiedName(createEntityNameFromSymbolChain(chain, index - 1), identifier);
  }
  return identifier;
}

ast::Node* NodeBuilderImpl::symbolToEntityNameNode(ast::Symbol* symbol) {
  ast::Node* identifier = newIdentifier(symbol->name(), symbol);
  if (symbol->parent() != nullptr) {
    return f->newQualifiedName(symbolToEntityNameNode(symbol->parent()), identifier);
  }
  return identifier;
}

namespace {

ast::Node* getTopmostIndexedAccessType(ast::Node* node) {
  if (ast::isIndexedAccessTypeNode(node->asIndexedAccessTypeNode()->objectType)) {
    return getTopmostIndexedAccessType(node->asIndexedAccessTypeNode()->objectType);
  }
  return node;
}

}  // namespace

ast::Node* NodeBuilderImpl::symbolToTypeNode(ast::Symbol* symbol, ast::SymbolFlags mask, ast::NodeList* typeArguments) {
  // With aliases defined outside the current scope, the module is not needed.
  std::vector<ast::Symbol*> chain = lookupSymbolChain(
      symbol, mask, !core::hasFlag(ctx->flags, nodebuilder::Flags::UseAliasDefinedOutsideCurrentScope));
  if (chain.empty()) {
    return nullptr;
  }
  bool isTypeOf = mask == ast::SymbolFlags::Value;
  if (std::ranges::any_of(chain[0]->declarations(), hasNonGlobalAugmentationExternalModuleSymbol)) {
    // The module is the root, so the name is an import type.
    ast::Node* nonRootParts = nullptr;
    if (chain.size() > 1) {
      nonRootParts = createAccessFromSymbolChain(chain, static_cast<int>(chain.size()) - 1, 1, typeArguments);
    }
    ast::NodeList* typeParameterNodes = typeArguments;
    if (typeParameterNodes == nullptr) {
      typeParameterNodes = lookupTypeParameterNodes(chain, 0);
    }
    ast::SourceFile* contextFile = ast::getSourceFileOfNode(emitContext->mostOriginal(ctx->enclosingDeclaration));
    ast::SourceFile* targetFile = ast::getSourceFileOfModule(chain[0]);
    ModuleSpecifierResult specifierResult;
    core::ResolutionMode importModeOverride = core::resolutionModeNone;
    core::ModuleResolutionKind resolution = core::getModuleResolutionKind(ch->compilerOptions_);
    if (resolution == core::ModuleResolutionKind::Node16 || resolution == core::ModuleResolutionKind::NodeNext) {
      // An import type of an ESM file resolves only in ESM mode, so it gets the ESM mode assertion.
      if (targetFile != nullptr && contextFile != nullptr &&
          ch->program_.getEmitModuleFormatOfFile(targetFile) == core::ModuleKind::ESNext &&
          ch->program_.getEmitModuleFormatOfFile(targetFile) != ch->program_.getEmitModuleFormatOfFile(contextFile)) {
        specifierResult = getSpecifierForModuleSymbol(chain[0], core::ModuleKind::ESNext);
        importModeOverride = core::ModuleKind::ESNext;
      }
    }
    if (specifierResult.specifier.empty()) {
      specifierResult = getSpecifierForModuleSymbol(chain[0], core::resolutionModeNone);
    }
    if (!core::hasFlag(ctx->flags, nodebuilder::Flags::AllowNodeModulesRelativePaths) &&
        specifierResult.specifier.find("/node_modules/") != std::string::npos) {
      ModuleSpecifierResult oldSpecifierResult = specifierResult;
      if (resolution == core::ModuleResolutionKind::Node16 || resolution == core::ModuleResolutionKind::NodeNext) {
        // A different resolution mode may name the module portably.
        core::ResolutionMode swappedMode =
            ch->program_.getEmitModuleFormatOfFile(contextFile) == core::ModuleKind::ESNext ? core::ModuleKind::CommonJS
                                                                                            : core::ModuleKind::ESNext;
        specifierResult = getSpecifierForModuleSymbol(chain[0], swappedMode);
        if (specifierResult.specifier.find("/node_modules/") != std::string::npos) {
          specifierResult = oldSpecifierResult;
        } else {
          importModeOverride = swappedMode;
        }
      }
      if (importModeOverride == core::resolutionModeNone) {
        // A name that only a path into node_modules can reach is likely to break once published.
        ctx->encounteredError = true;
        ctx->tracker->reportLikelyUnsafeImportRequiredError(oldSpecifierResult.specifier, symbol->name());
      }
    }
    ast::Node* attributes = createImportAttributesForModuleSpecifier(specifierResult, importModeOverride);
    ast::Node* lit = f->newLiteralTypeNode(newStringLiteral(specifierResult.specifier));
    ctx->approximateLength += static_cast<int>(specifierResult.specifier.size()) + 10;  // import("")
    if (nonRootParts == nullptr || ast::isEntityName(nonRootParts)) {
      return f->newImportTypeNode(isTypeOf, lit, attributes, nonRootParts, typeParameterNodes);
    }
    ast::Node* splitNode = getTopmostIndexedAccessType(nonRootParts);
    ast::Node* qualifier = splitNode->asIndexedAccessTypeNode()->objectType->asTypeReferenceNode()->typeName;
    return f->newIndexedAccessTypeNode(f->newImportTypeNode(isTypeOf, lit, attributes, qualifier, typeParameterNodes),
                                       splitNode->asIndexedAccessTypeNode()->indexType);
  }

  ast::Node* entityName = createAccessFromSymbolChain(chain, static_cast<int>(chain.size()) - 1, 0, typeArguments);
  if (ast::isIndexedAccessTypeNode(entityName)) {
    return entityName;  // an indexed access is never `typeof`
  }
  TSPP_ASSERT(ast::isEntityName(entityName), "symbolToTypeNode: expected an entity name");
  if (isTypeOf) {
    return f->newTypeQueryNode(entityName, typeArguments);
  }
  return f->newTypeReferenceNode(entityName, typeArguments);
}

ast::Node* NodeBuilderImpl::createAccessFromSymbolChain(std::span<ast::Symbol* const> chain, int index, int stopper,
                                                        ast::NodeList* overrideTypeArguments) {
  ast::NodeList* typeParameterNodes = overrideTypeArguments;
  if (index != static_cast<int>(chain.size()) - 1) {
    typeParameterNodes = lookupTypeParameterNodes(chain, index);
  }
  ast::Symbol* symbol = chain[static_cast<size_t>(index)];
  ast::Symbol* parent = index > 0 ? chain[static_cast<size_t>(index) - 1] : nullptr;
  std::string symbolName;
  if (index == 0) {
    ctx->flags |= nodebuilder::Flags::InInitialEntityName;
    symbolName = getNameOfSymbolAsWritten(symbol);
    ctx->approximateLength += static_cast<int>(symbolName.size()) + 1;
    ctx->flags ^= nodebuilder::Flags::InInitialEntityName;
  } else if (parent != nullptr) {
    // A reference to the symbol within its parent handles export aliases.
    if (ast::SymbolTable* exports = ch->getExportsOfSymbol(parent); exports != nullptr) {
      ast::Symbol* res = ast::symbolTableGet(exports, symbol->name());
      if (symbol->name() != ast::internalSymbolNameExportEquals && !isLateBoundName(symbol->name()) && res != nullptr &&
          ch->getSymbolIfSameReference(res, symbol) != nullptr) {
        symbolName = std::string(symbol->name());
      } else {
        // Every match is collected and the first in symbol order wins, as exports iterate in no fixed order in Go.
        std::vector<std::pair<ast::Symbol*, std::string>> results;
        for (size_t i = 0; i < exports->size(); ++i) {
          ast::Symbol* ex = exports->symbolAt(i);
          std::string_view name = exports->keyAt(i);
          if (ch->getSymbolIfSameReference(ex, symbol) != nullptr && !isLateBoundName(name) &&
              name != ast::internalSymbolNameExportEquals) {
            if (std::ranges::none_of(results, [&](const auto& r) { return r.first == ex; })) {
              results.emplace_back(ex, std::string(name));
            }
          }
        }
        if (!results.empty()) {
          std::ranges::sort(results,
                            [&](const auto& a, const auto& b) { return ch->compareSymbols(a.first, b.first) < 0; });
          symbolName = results[0].second;
        }
      }
    }
  }

  if (symbolName.empty()) {
    ast::Node* name = nullptr;
    for (ast::Node* d : symbol->declarations()) {
      name = ast::getNameOfDeclaration(d);
      if (name != nullptr) {
        break;
      }
    }
    if (name != nullptr && ast::isComputedPropertyName(name) && ast::isEntityName(name->expression())) {
      ast::Node* lhs = createAccessFromSymbolChain(chain, index - 1, stopper, overrideTypeArguments);
      if (ast::isEntityName(lhs)) {
        return f->newIndexedAccessTypeNode(f->newParenthesizedTypeNode(f->newTypeQueryNode(lhs, nullptr)),
                                           f->newTypeQueryNode(name->expression(), nullptr));
      }
      return lhs;
    }
    symbolName = getNameOfSymbolAsWritten(symbol);
  }
  ctx->approximateLength += static_cast<int>(symbolName.size()) + 1;

  if (!core::hasFlag(ctx->flags, nodebuilder::Flags::ForbidIndexedAccessSymbolReferences) && parent != nullptr) {
    ast::SymbolTable* members = ch->getMembersOfSymbol(parent);
    ast::Symbol* member = members != nullptr ? ast::symbolTableGet(members, symbol->name()) : nullptr;
    if (member != nullptr && ch->getSymbolIfSameReference(member, symbol) != nullptr) {
      // An indexed access.
      ast::Node* lhs = createAccessFromSymbolChain(chain, index - 1, stopper, overrideTypeArguments);
      if (ast::isIndexedAccessTypeNode(lhs)) {
        return f->newIndexedAccessTypeNode(lhs, f->newLiteralTypeNode(newStringLiteral(symbolName)));
      }
      return f->newIndexedAccessTypeNode(f->newTypeReferenceNode(lhs, referenceTypeArguments(lhs, typeParameterNodes)),
                                         f->newLiteralTypeNode(newStringLiteral(symbolName)));
    }
  }

  ast::Node* identifier = newIdentifier(symbolName, symbol);
  emitContext->addEmitFlags(identifier, printer::EmitFlags::NoAsciiEscaping);
  if (index > stopper) {
    ast::Node* lhs = createAccessFromSymbolChain(chain, index - 1, stopper, overrideTypeArguments);
    if (core::hasFlag(ctx->flags, nodebuilder::Flags::UseInstantiationExpressions) &&
        index < static_cast<int>(chain.size()) - 1 && typeParameterNodes != nullptr &&
        !typeParameterNodes->nodes.empty()) {
      emitContext->setDisplayTypeArguments(identifier, typeParameterNodes);
    }
    return f->newQualifiedName(lhs, identifier);
  }
  return identifier;
}

ast::Node* NodeBuilderImpl::symbolToExpression(ast::Symbol* symbol, ast::SymbolFlags mask) {
  ctx->tracker->trackSymbol(symbol, ctx->enclosingDeclaration, mask);
  return symbolToExpressionWorker(symbol, mask);
}

ast::Node* NodeBuilderImpl::symbolToExpressionWorker(ast::Symbol* symbol, ast::SymbolFlags mask) {
  std::vector<ast::Symbol*> chain = lookupSymbolChainWorker(symbol, mask, false);
  return createExpressionFromSymbolChain(chain, static_cast<int>(chain.size()) - 1);
}

namespace {

bool canUsePropertyAccess(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  // Go: Strada checked only the first character with isIdentifierStart; this checks the whole name.
  if (name.starts_with('#')) {
    return name.size() > 1 && scanner::isIdentifierText(name.substr(1), core::LanguageVariant::Standard);
  }
  return scanner::isIdentifierText(name, core::LanguageVariant::Standard);
}

bool startsWithSingleOrDoubleQuote(std::string_view str) { return str.starts_with('\'') || str.starts_with('"'); }

bool startsWithSquareBracket(std::string_view str) { return str.starts_with('['); }

bool isDefaultBindingContext(ast::Node* location) {
  return location->kind == ast::Kind::SourceFile || ast::isAmbientModule(location);
}

}  // namespace

ast::Node* NodeBuilderImpl::createExpressionFromSymbolChain(std::span<ast::Symbol* const> chain, int index) {
  ast::NodeList* typeParameterNodes = lookupExpressionChainTypeArgumentNodes(chain, index);
  ast::Symbol* symbol = chain[static_cast<size_t>(index)];
  if (index == 0) {
    ctx->flags |= nodebuilder::Flags::InInitialEntityName;
  }
  std::string symbolName = getNameOfSymbolAsWritten(symbol);
  if (index == 0) {
    ctx->flags ^= nodebuilder::Flags::InInitialEntityName;
  }
  if (startsWithSingleOrDoubleQuote(symbolName) &&
      std::ranges::any_of(symbol->declarations(), hasNonGlobalAugmentationExternalModuleSymbol)) {
    ModuleSpecifierResult specifierResult = getSpecifierForModuleSymbol(symbol, core::resolutionModeNone);
    ctx->approximateLength += 2 + static_cast<int>(specifierResult.specifier.size());
    return newStringLiteral(specifierResult.specifier);
  }
  if (index == 0 || canUsePropertyAccess(symbolName)) {
    ast::Node* identifier = newIdentifier(symbolName, symbol);
    emitContext->addEmitFlags(identifier, printer::EmitFlags::NoAsciiEscaping);
    ctx->approximateLength += 1 + static_cast<int>(symbolName.size());
    setDisplayTypeArgumentsIfAny(identifier, typeParameterNodes);
    if (index > 0) {
      ast::Node* result = f->newPropertyAccessExpression(createExpressionFromSymbolChain(chain, index - 1), nullptr,
                                                         identifier, ast::NodeFlags::None);
      emitContext->addEmitFlags(result, printer::EmitFlags::NoIndentation);
      return result;
    }
    return identifier;
  }
  if (startsWithSquareBracket(symbolName)) {
    symbolName = symbolName.substr(1, symbolName.size() - 2);
  }
  ast::Node* expression = nullptr;
  if (startsWithSingleOrDoubleQuote(symbolName) && !core::hasFlag(symbol->flags(), ast::SymbolFlags::EnumMember)) {
    std::string literalText = stringutil::unquoteString(symbolName);
    ctx->approximateLength += static_cast<int>(literalText.size()) + 2;
    expression = newStringLiteralEx(literalText, symbolName[0] == '\'');
  } else if (jsnum::isNumericLiteralName(symbolName)) {
    ctx->approximateLength += static_cast<int>(symbolName.size());
    expression = f->newNumericLiteral(symbolName, ast::TokenFlags::None);
  }
  if (expression == nullptr) {
    ctx->approximateLength += static_cast<int>(symbolName.size());
    expression = newIdentifier(symbolName, symbol);
    emitContext->addEmitFlags(expression, printer::EmitFlags::NoAsciiEscaping);
    setDisplayTypeArgumentsIfAny(expression, typeParameterNodes);
  }
  ctx->approximateLength += 2;  // []
  return f->newElementAccessExpression(createExpressionFromSymbolChain(chain, index - 1), nullptr, expression,
                                       ast::NodeFlags::None);
}

std::string NodeBuilderImpl::getNameOfSymbolFromNameType(ast::Symbol* symbol) {
  if (ValueSymbolLinks* links = ch->valueSymbolLinks_.tryGet(symbol); links != nullptr) {
    Type* nameType = links->getNameType();
    if (nameType == nullptr) {
      return {};
    }
    if (core::hasFlag(nameType->flags, TypeFlags::StringOrNumberLiteral)) {
      const LiteralValue& value = nameType->asLiteralType()->value;
      std::string name;
      evaluator::Value asValue;
      if (const auto* str = std::get_if<std::string_view>(&value)) {
        name = std::string(*str);
        asValue = name;
      } else if (const auto* num = std::get_if<jsnum::Number>(&value)) {
        name = num->toString();
        asValue = *num;
      }
      if (!scanner::isIdentifierText(name, core::LanguageVariant::Standard) && !jsnum::isNumericLiteralName(name)) {
        return ch->valueToString(asValue);
      }
      if (jsnum::isNumericLiteralName(name) && name.starts_with('-')) {
        return "[" + name + "]";
      }
      return name;
    }
    if (core::hasFlag(nameType->flags, TypeFlags::UniqueESSymbol)) {
      return "[" + getNameOfSymbolAsWritten(nameType->symbol) + "]";
    }
  }
  return {};
}

std::string NodeBuilderImpl::getNameOfSymbolAsWritten(ast::Symbol* symbol) {
  if (auto it = ctx->remappedSymbolReferences.find(symbol); it != ctx->remappedSymbolReferences.end()) {
    symbol = it->second;
  }
  if (symbol->name() == ast::internalSymbolNameDefault &&
      !core::hasFlag(ctx->flags, nodebuilder::Flags::UseAliasDefinedOutsideCurrentScope) &&
      // Not the first part of an entity name, a synthesized symbol, or one from another binding context prints as
      // `default`.
      (!core::hasFlag(ctx->flags, nodebuilder::Flags::InInitialEntityName) || symbol->declarations().empty() ||
       (ctx->enclosingDeclaration != nullptr &&
        ast::findAncestor(symbol->declarations()[0], [](ast::Node* n) { return isDefaultBindingContext(n); }) !=
            ast::findAncestor(ctx->enclosingDeclaration, [](ast::Node* n) { return isDefaultBindingContext(n); })))) {
    return "default";
  }
  if (!symbol->declarations().empty()) {
    ast::Node* name = nullptr;
    for (ast::Node* d : symbol->declarations()) {
      if ((name = ast::getNameOfDeclaration(d)) != nullptr) {
        break;
      }
    }
    if (name != nullptr) {
      if (ast::isComputedPropertyName(name) && !core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Late)) {
        if (ValueSymbolLinks* links = ch->valueSymbolLinks_.tryGet(symbol);
            links != nullptr && links->getNameType() != nullptr &&
            core::hasFlag(links->getNameType()->flags, TypeFlags::StringOrNumberLiteral)) {
          if (std::string result = getNameOfSymbolFromNameType(symbol); !result.empty()) {
            return result;
          }
        }
      }
      return scanner::declarationNameToString(name);
    }
    ast::Node* declaration = symbol->declarations()[0];  // may be nameless
    if (declaration->parent != nullptr && declaration->parent->kind == ast::Kind::VariableDeclaration) {
      return scanner::declarationNameToString(declaration->parent->name());
    }
    if (ast::isClassExpression(declaration) || ast::isFunctionExpression(declaration) ||
        ast::isArrowFunction(declaration)) {
      if (!ctx->encounteredError && !core::hasFlag(ctx->flags, nodebuilder::Flags::AllowAnonymousIdentifier)) {
        ctx->encounteredError = true;
      }
      return ast::isClassExpression(declaration) ? "(Anonymous class)" : "(Anonymous function)";
    }
  }
  if (std::string name = getNameOfSymbolFromNameType(symbol); !name.empty()) {
    return name;
  }
  return ast::escapeInternalSymbolName(symbol->name());
}

// A generic class or interface's type parameters are its outer type parameters and its own.
std::vector<Type*> NodeBuilderImpl::getTypeParametersOfClassOrInterface(ast::Symbol* symbol) {
  std::vector<Type*> result;
  for (Type* t : ch->getOuterTypeParametersOfClassOrInterface(symbol)) {
    result.push_back(t);
  }
  for (Type* t : ch->getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(symbol)) {
    result.push_back(t);
  }
  return result;
}

ast::NodeList* NodeBuilderImpl::lookupTypeParameterNodes(std::span<ast::Symbol* const> chain, int index) {
  TSPP_ASSERT(0 <= index && static_cast<size_t>(index) < chain.size(), "lookupTypeParameterNodes: bad index");
  ast::Symbol* symbol = chain[static_cast<size_t>(index)];
  if (!ctx->typeParameterSymbolList.insert(symbol).second) {
    return nullptr;
  }
  if (core::hasFlag(ctx->flags, nodebuilder::Flags::WriteTypeParametersInQualifiedName) &&
      index < static_cast<int>(chain.size()) - 1) {
    if (ast::NodeList* typeArgumentNodes = lookupInstantiatedTypeArgumentNodes(chain, index);
        typeArgumentNodes != nullptr) {
      return typeArgumentNodes;
    }
    std::vector<ast::Node*> typeParameterNodes = typeParametersToTypeParameterDeclarations(symbol);
    return typeParameterNodes.empty() ? nullptr : f->newNodeList(typeParameterNodes);
  }
  return nullptr;
}

std::vector<ast::Symbol*> NodeBuilderImpl::lookupSymbolChain(ast::Symbol* symbol, ast::SymbolFlags meaning,
                                                             bool yieldModuleSymbol) {
  ctx->tracker->trackSymbol(symbol, ctx->enclosingDeclaration, meaning);
  return lookupSymbolChainWorker(symbol, meaning, yieldModuleSymbol);
}

std::vector<ast::Symbol*> NodeBuilderImpl::lookupSymbolChainWorker(ast::Symbol* symbol, ast::SymbolFlags meaning,
                                                                   bool yieldModuleSymbol) {
  // A qualified name, unless the symbol is a type parameter or there is no enclosing declaration.
  bool isTypeParameter = core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeParameter);
  if (!isTypeParameter &&
      (ctx->enclosingDeclaration != nullptr || core::hasFlag(ctx->flags, nodebuilder::Flags::UseFullyQualifiedType)) &&
      !core::hasFlag(ctx->internalFlags, nodebuilder::InternalFlags::DoNotIncludeSymbolChain)) {
    std::vector<ast::Symbol*> chain = getSymbolChain(symbol, meaning, true /*endOfChain*/, yieldModuleSymbol);
    TSPP_ASSERT(!chain.empty(), "lookupSymbolChainWorker: empty chain");
    return chain;
  }
  return {symbol};
}

// endOfChain is false for recursive calls; non-recursive calls always produce something.
std::vector<ast::Symbol*> NodeBuilderImpl::getSymbolChain(ast::Symbol* symbol, ast::SymbolFlags meaning,
                                                          bool endOfChain, bool yieldModuleSymbol) {
  std::vector<ast::Symbol*> accessibleSymbolChain =
      ch->getAccessibleSymbolChain(symbol, ctx->enclosingDeclaration, meaning,
                                   core::hasFlag(ctx->flags, nodebuilder::Flags::UseOnlyExternalAliasing));
  ast::SymbolFlags qualifierMeaning = meaning;
  if (accessibleSymbolChain.size() > 1) {
    qualifierMeaning = getQualifiedLeftMeaning(meaning);
  }
  if (accessibleSymbolChain.empty() ||
      ch->needsQualification(accessibleSymbolChain[0], ctx->enclosingDeclaration, qualifierMeaning)) {
    // Go up and add the parent.
    ast::Symbol* root = accessibleSymbolChain.empty() ? symbol : accessibleSymbolChain[0];
    std::vector<ast::Symbol*> parents = ch->getContainersOfSymbol(root, ctx->enclosingDeclaration, meaning);
    if (!parents.empty()) {
      struct SortedSymbolNamePair {
        ast::Symbol* sym;
        std::string name;
      };
      std::vector<SortedSymbolNamePair> parentSpecifiers;
      for (ast::Symbol* parent : parents) {
        if (std::ranges::any_of(parent->declarations(), hasNonGlobalAugmentationExternalModuleSymbol)) {
          parentSpecifiers.push_back({parent, getSpecifierForModuleSymbol(parent, core::resolutionModeNone).specifier});
        } else {
          parentSpecifiers.push_back({parent, ""});
        }
      }
      // Go sortByBestName.
      std::ranges::stable_sort(parentSpecifiers, [&](const SortedSymbolNamePair& a, const SortedSymbolNamePair& b) {
        int c = 0;
        if (!a.name.empty() && !b.name.empty()) {
          bool isBRelative = tspath::pathIsRelative(b.name);
          if (tspath::pathIsRelative(a.name) == isBRelative) {
            // Both relative or both non-relative: fewer path components first.
            c = modulespecifiers::countPathComponents(a.name) - modulespecifiers::countPathComponents(b.name);
          } else {
            c = isBRelative ? -1 : 1;  // prefer the non-relative one
          }
        } else {
          c = ch->compareSymbols(a.sym, b.sym);  // for a stable order
        }
        return c < 0;
      });
      for (const SortedSymbolNamePair& pair : parentSpecifiers) {
        ast::Symbol* parent = pair.sym;
        std::vector<ast::Symbol*> parentChain =
            getSymbolChain(parent, getQualifiedLeftMeaning(meaning), false, yieldModuleSymbol);
        if (!parentChain.empty()) {
          if (parent->exports() != nullptr) {
            ast::Symbol* exported = ast::symbolTableGet(parent->exports(), ast::internalSymbolNameExportEquals);
            if (exported != nullptr && ch->getSymbolIfSameReference(exported, symbol) != nullptr) {
              // The symbol is its module's `export =`, so the parent chain names it.
              accessibleSymbolChain = std::move(parentChain);
              break;
            }
          }
          std::vector<ast::Symbol*> nextSyms = accessibleSymbolChain;
          if (nextSyms.empty()) {
            ast::Symbol* fallback = ch->getAliasForSymbolInContainer(parent, symbol);
            nextSyms.push_back(fallback != nullptr ? fallback : symbol);
          }
          parentChain.insert(parentChain.end(), nextSyms.begin(), nextSyms.end());
          accessibleSymbolChain = std::move(parentChain);
          break;
        }
      }
    }
  }
  if (!accessibleSymbolChain.empty()) {
    return accessibleSymbolChain;
  }
  // The last part of the name is always written; a parent that is an anonymous type is not.
  if (endOfChain || !core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeLiteral | ast::SymbolFlags::ObjectLiteral)) {
    // A parent that is an external module is not written either: `x` rather than `"foo/bar".x`.
    if (!endOfChain && !yieldModuleSymbol &&
        std::ranges::any_of(symbol->declarations(), hasNonGlobalAugmentationExternalModuleSymbol)) {
      return {};
    }
    return {symbol};
  }
  return {};
}

// Go getSpecifierForModuleSymbol. The checker's port, which typeToString uses, takes the enclosing declaration the
// builder's context holds.
ModuleSpecifierResult NodeBuilderImpl::getSpecifierForModuleSymbol(ast::Symbol* symbol,
                                                                   core::ResolutionMode overrideImportMode) {
  Checker::ModuleSpecifierResult result =
      ch->getSpecifierForModuleSymbol(symbol, emitContext->mostOriginal(ctx->enclosingDeclaration), overrideImportMode);
  return ModuleSpecifierResult{std::string(result.specifier.asString()), result.importAttributesType};
}

ast::Node* NodeBuilderImpl::createImportAttributesForModuleSpecifier(const ModuleSpecifierResult& result,
                                                                     core::ResolutionMode importModeOverride) {
  bool isEmptyAttributesType =
      result.importAttributesType == nullptr || ch->isEmptyObjectType(result.importAttributesType);
  if (isEmptyAttributesType && importModeOverride == core::resolutionModeNone) {
    return nullptr;
  }
  std::vector<ast::Symbol*> properties;
  if (!isEmptyAttributesType) {
    for (ast::Symbol* p : ch->getPropertiesOfType(result.importAttributesType)) {
      properties.push_back(p);
    }
  }
  std::ranges::sort(properties, [](ast::Symbol* a, ast::Symbol* b) { return a->name() < b->name(); });
  std::vector<ast::Node*> attributes;
  if (importModeOverride != core::resolutionModeNone) {
    std::string_view resolutionMode = importModeOverride == core::resolutionModeESM ? "import" : "require";
    attributes.push_back(f->newImportAttribute(newStringLiteral("resolution-mode"), newStringLiteral(resolutionMode)));
    ctx->approximateLength += static_cast<int>(std::string_view("resolution-mode").size() + resolutionMode.size()) + 6;
  }
  for (ast::Symbol* property : properties) {
    std::string_view name = property->name();
    Type* propertyType = ch->getTypeOfSymbol(property);
    if (!core::hasFlag(propertyType->flags, TypeFlags::StringLiteral)) {
      continue;
    }
    std::string value(getStringLiteralValue(propertyType));
    ast::Node* nameNode = nullptr;
    if (scanner::isIdentifierText(name, core::LanguageVariant::Standard)) {
      nameNode = f->newIdentifier(name);
    } else {
      nameNode = newStringLiteral(name);
      ctx->approximateLength += 2;
    }
    attributes.push_back(f->newImportAttribute(nameNode, newStringLiteral(value)));
    ctx->approximateLength += static_cast<int>(name.size() + value.size()) + 4;
  }
  if (attributes.empty()) {
    return nullptr;
  }
  ctx->approximateLength += 16 + 2 * (static_cast<int>(attributes.size()) - 1);
  return f->newImportAttributes(ast::Kind::WithKeyword, f->newNodeList(attributes), false);
}

ast::Node* NodeBuilderImpl::typeParameterToDeclarationWithConstraint(Type* typeParameter, ast::Node* constraintNode) {
  std::function<void()> restoreFlags = saveRestoreFlags();
  // Avoids a potential infinite loop when building for a claimspace with a generic.
  ctx->flags &= ~nodebuilder::Flags::WriteTypeParametersInQualifiedName;
  std::vector<ast::Node*> modifiers;
  ast::ModifierFlags modifierFlags = ch->getTypeParameterModifiers(typeParameter);
  for (auto [flag, kind] : {std::pair{ast::ModifierFlags::Const, ast::Kind::ConstKeyword},
                            std::pair{ast::ModifierFlags::In, ast::Kind::InKeyword},
                            std::pair{ast::ModifierFlags::Out, ast::Kind::OutKeyword}}) {
    if (core::hasFlag(modifierFlags, flag)) {
      modifiers.push_back(f->newModifier(kind));
    }
  }
  ast::ModifierList* modifiersList = modifiers.empty() ? nullptr : f->newModifierList(modifiers);
  ast::Node* name = typeParameterToName(typeParameter);
  Type* defaultParameter = ch->getDefaultFromTypeParameter(typeParameter);
  ast::Node* defaultParameterDeclarationNode = defaultParameter != nullptr ? typeToTypeNode(defaultParameter) : nullptr;
  restoreFlags();
  return f->newTypeParameterDeclaration(modifiersList, name, constraintNode, nullptr, defaultParameterDeclarationNode);
}

// Go setTextRange: copies a node that is synthesized or from another file so it has no position, and records its
// original. Positions only matter to printing; the original is kept.
ast::Node* NodeBuilderImpl::setTextRange(ast::Node* range, ast::Node* location) {
  if (range == nullptr) {
    return range;
  }
  if (!ast::nodeIsSynthesized(range) || !core::hasFlag(range->flags, ast::NodeFlags::Synthesized) ||
      ctx->enclosingFile == nullptr ||
      ctx->enclosingFile != ast::getSourceFileOfNode(emitContext->mostOriginal(range))) {
    // if `range` is synthesized or originates in another file, copy it so it definitely has synthetic positions
    range = range->clone(*f);
    range->loc = core::TextRange(-1, -1);
  }
  if (range == location || location == nullptr) {
    return range;
  }
  // Don't overwrite the original node if `range` has an `original` node that points either directly or indirectly to
  // `location`
  ast::Node* original = emitContext->original(range);
  while (original != nullptr && original != location) {
    original = emitContext->original(original);
  }
  if (original == nullptr) {
    emitContext->setOriginalEx(range, location, true);
  }
  // only set positions if range comes from the same file since copying text across files isn't supported by the
  // emitter
  if (ctx->enclosingFile != nullptr &&
      ctx->enclosingFile == ast::getSourceFileOfNode(emitContext->mostOriginal(location))) {
    range->loc = location->loc;
    return range;
  }
  range->loc = core::TextRange(-1, -1);
  return range;
}

bool NodeBuilderImpl::typeParameterShadowsOtherTypeParameterInScope(std::string_view name, Type* typeParameter) {
  ast::Symbol* result = ch->resolveName(ctx->enclosingDeclaration, name, ast::SymbolFlags::Type, nullptr, false, false);
  if (result != nullptr && core::hasFlag(result->flags(), ast::SymbolFlags::TypeParameter)) {
    return result != typeParameter->symbol;
  }
  return false;
}

ast::Node* NodeBuilderImpl::typeParameterToName(Type* typeParameter) {
  if (core::hasFlag(ctx->flags, nodebuilder::Flags::GenerateNamesForShadowedTypeParams)) {
    if (auto it = ctx->typeParameterNames.find(typeParameter->id); it != ctx->typeParameterNames.end()) {
      return it->second;
    }
  }
  ast::Node* result = symbolToName(typeParameter->symbol, ast::SymbolFlags::Type, true /*expectsIdentifier*/);
  if (!ast::isIdentifier(result)) {
    return f->newIdentifier("(Missing type parameter)");
  }
  if (typeParameter->symbol != nullptr && !typeParameter->symbol->declarations().empty()) {
    ast::Node* decl = typeParameter->symbol->declarations()[0];
    if (decl != nullptr && ast::isTypeParameterDeclaration(decl)) {
      result = setTextRange(result, decl->name());
    }
  }
  if (core::hasFlag(ctx->flags, nodebuilder::Flags::GenerateNamesForShadowedTypeParams)) {
    std::string rawText(result->text());
    int i = 0;
    if (auto it = ctx->typeParameterNamesByTextNextNameCount.find(rawText);
        it != ctx->typeParameterNamesByTextNextNameCount.end()) {
      i = it->second;
    }
    std::string text = rawText;
    while (ctx->typeParameterNamesByText.contains(text) ||
           typeParameterShadowsOtherTypeParameterInScope(text, typeParameter)) {
      ++i;
      text = rawText + "_" + std::to_string(i);
    }
    if (text != rawText) {
      result = newIdentifier(text, typeParameter->symbol);
    }
    // The largest count used so far is kept, so later searches start there.
    ctx->typeParameterNamesByTextNextNameCount[rawText] = i;
    ctx->typeParameterNames[typeParameter->id] = result;
    ctx->typeParameterNamesByText.insert(text);
  }
  return result;
}

}  // namespace tspp::checker
