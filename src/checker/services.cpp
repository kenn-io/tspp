// Port of tsc/internal/checker/services.go (the functions ported so far).

#include "ast/utilities.hpp"
#include "checker/checker.hpp"

#include <algorithm>

namespace tspp::checker {

std::span<Signature* const> Checker::getCallSignatures(Type* t) { return getSignaturesOfType(t, SignatureKind::Call); }

Type* Checker::getContextualTypeExported(ast::Node* node, ContextFlags contextFlags) {
  if (core::hasFlag(contextFlags, ContextFlags::IgnoreNodeInferences)) {
    return runWithInferenceBlockedFromSourceNode(node, [&] { return getContextualType(node, contextFlags); });
  }
  return getContextualType(node, contextFlags);
}

template <class F>
std::invoke_result_t<F> Checker::runWithInferenceBlockedFromSourceNode(ast::Node* node, F&& fn) {
  ast::Node* containingCall = ast::findAncestor(node, ast::isCallLikeExpression);
  if (containingCall != nullptr) {
    ast::Node* toMarkSkip = node;
    while (true) {
      skipDirectInferenceNodes_.insert(toMarkSkip);
      toMarkSkip = toMarkSkip->parent;
      if (toMarkSkip == nullptr || toMarkSkip == containingCall) {
        break;
      }
    }
  }

  isInferencePartiallyBlocked_ = true;
  std::invoke_result_t<F> result = runWithoutResolvedSignatureCaching(node, std::forward<F>(fn));
  isInferencePartiallyBlocked_ = false;

  skipDirectInferenceNodes_.clear();
  return result;
}

// Go's free function GetResolvedSignatureForSignatureHelp, a member here for the checker's private state.
std::pair<Signature*, std::vector<Signature*>> Checker::getResolvedSignatureForSignatureHelp(ast::Node* node,
                                                                                             int argumentCount) {
  return runWithoutResolvedSignatureCaching(
      node, [&] { return getResolvedSignatureWorker(node, CheckMode::IsForSignatureHelp, argumentCount); });
}

template <class F>
std::invoke_result_t<F> Checker::runWithoutResolvedSignatureCaching(ast::Node* node, F&& fn) {
  ast::Node* ancestorNode = ast::findAncestor(node, ast::isCallLikeOrFunctionLikeExpression);
  if (ancestorNode != nullptr) {
    std::vector<std::pair<ast::Node*, Signature*>> cachedResolvedSignatures;
    std::vector<std::pair<ast::Symbol*, Type*>> cachedTypes;
    size_t savedBypassSigs = storeBypassResolvedSignatures_.size();
    size_t savedBypassSyms = storeBypassValueSymbolTypes_.size();
    while (ancestorNode != nullptr) {
      Signature* prevSignature = nullptr;
      if (SignatureLinks* signatureLinks = signatureLinks_.tryGet(ancestorNode); signatureLinks != nullptr) {
        prevSignature = signatureLinks->resolvedSignature;
        signatureLinks->resolvedSignature = nullptr;
      }
      cachedResolvedSignatures.emplace_back(ancestorNode, prevSignature);
      if (store_ != nullptr) {
        storeBypassResolvedSignatures_.push_back(ancestorNode);
      }
      if (ast::isFunctionExpressionOrArrowFunction(ancestorNode)) {
        if (ast::Symbol* symbol = getSymbolOfDeclaration(ancestorNode); symbol != nullptr) {
          Type* prevType = nullptr;
          if (ValueSymbolLinks* symbolLinks = valueSymbolLinks_.tryGet(symbol); symbolLinks != nullptr) {
            prevType = symbolLinks->resolvedType;
            symbolLinks->resolvedType = nullptr;
          }
          cachedTypes.emplace_back(symbol, prevType);
          if (store_ != nullptr) {
            storeBypassValueSymbolTypes_.push_back(symbol);
          }
        }
      }
      ancestorNode = ast::findAncestor(ancestorNode->parent, ast::isCallLikeOrFunctionLikeExpression);
    }
    std::invoke_result_t<F> result = fn();
    storeBypassResolvedSignatures_.resize(savedBypassSigs);
    storeBypassValueSymbolTypes_.resize(savedBypassSyms);
    for (auto [sigNode, resolvedSignature] : cachedResolvedSignatures) {
      if (SignatureLinks* signatureLinks = signatureLinks_.tryGet(sigNode); signatureLinks != nullptr) {
        signatureLinks->resolvedSignature = resolvedSignature;
      } else if (resolvedSignature != nullptr) {
        signatureLinks_.get(sigNode)->resolvedSignature = resolvedSignature;
      }
    }
    for (auto [symbol, resolvedType] : cachedTypes) {
      if (ValueSymbolLinks* symbolLinks = valueSymbolLinks_.tryGet(symbol); symbolLinks != nullptr) {
        symbolLinks->resolvedType = resolvedType;
      } else if (resolvedType != nullptr) {
        valueSymbolLinks_.get(symbol)->resolvedType = resolvedType;
      }
    }
    return result;
  }
  return fn();
}

std::vector<ast::Symbol*> Checker::getRootSymbols(ast::Symbol* symbol) {
  std::vector<ast::Symbol*> roots = getImmediateRootSymbols(symbol);
  if (roots.empty()) {
    return {symbol};
  }
  std::vector<ast::Symbol*> result;
  for (ast::Symbol* root : roots) {
    std::vector<ast::Symbol*> rootSymbols = getRootSymbols(root);
    result.insert(result.end(), rootSymbols.begin(), rootSymbols.end());
  }
  return result;
}

std::vector<ast::Symbol*> Checker::getImmediateRootSymbols(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Synthetic)) {
    std::vector<ast::Symbol*> result;
    const ValueSymbolLinks* links = valueSymbolLinks_.tryGet(symbol);
    if (links != nullptr && links->getContainingType() != nullptr) {
      for (Type* t : links->getContainingType()->types()) {
        if (ast::Symbol* prop = getPropertyOfType(t, symbol->name()); prop != nullptr) {
          result.push_back(prop);
        }
      }
    }
    return result;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Transient)) {
    if (const SpreadLinks* links = spreadLinks_.tryGet(symbol); links != nullptr) {
      if (links->leftSpread != nullptr) {
        return {links->leftSpread, links->rightSpread};
      }
    }
    if (const MappedSymbolLinks* links = mappedSymbolLinks_.tryGet(symbol);
        links != nullptr && links->syntheticOrigin != nullptr) {
      return {links->syntheticOrigin};
    }
    if (ast::Symbol* target = tryGetTarget(symbol); target != nullptr) {
      return {target};
    }
  }
  return {};
}

ast::Symbol* Checker::tryGetTarget(ast::Symbol* symbol) {
  ast::Symbol* target = nullptr;
  ast::Symbol* next = symbol;
  while (true) {
    if (const ValueSymbolLinks* valueLinks = valueSymbolLinks_.tryGet(next); valueLinks != nullptr) {
      next = valueLinks->target;
    } else if (const ExportTypeLinks* exportLinks = exportTypeLinks_.tryGet(next); exportLinks != nullptr) {
      next = exportLinks->target;
    } else {
      next = nullptr;
    }
    if (next == nullptr) {
      break;
    }
    target = next;
  }
  return target;
}

bool Checker::isTypeInvalidDueToUnionDiscriminant(Type* contextualType, ast::Node* obj) {
  for (ast::Node* property : obj->properties()) {
    Type* nameType = nullptr;
    if (ast::Node* propertyName = property->name(); propertyName != nullptr) {
      if (ast::isJsxNamespacedName(propertyName)) {
        nameType = getStringLiteralType(propertyName->textString());
      } else {
        nameType = getLiteralTypeFromPropertyName(propertyName);
      }
    }
    std::string name;
    if (nameType != nullptr && isTypeUsableAsPropertyName(nameType)) {
      name = getPropertyNameFromType(nameType);
    }
    Type* expected = nullptr;
    if (!name.empty()) {
      expected = getTypeOfPropertyOfType(contextualType, name);
    }
    if (expected != nullptr && isLiteralType(expected) && !isTypeAssignableTo(getTypeOfNode(property), expected)) {
      return true;
    }
  }
  return false;
}

evaluator::Value Checker::getConstantValue(ast::Node* node) {
  if (node->kind == ast::Kind::EnumMember) {
    return getEnumMemberValue(node).value;
  }
  ast::Symbol* symbol = tryGetCachedResolvedSymbol(node);
  if (symbol == nullptr) {
    checkExpressionCached(node);  // ensure the cached resolved symbol is set
    symbol = tryGetCachedResolvedSymbol(node);
  }
  if (symbol == nullptr && ast::isEntityNameExpression(node)) {
    symbol = resolveEntityName(node, ast::SymbolFlags::Value, true /*ignoreErrors*/, false /*dontResolveAlias*/,
                               nullptr /*location*/);
  }
  if (symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::EnumMember)) {
    // Only property and element accesses of const enums are inlined.
    ast::Node* member = symbol->valueDeclaration();
    if (ast::isEnumConst(member->parent)) {
      return getEnumMemberValue(member).value;
    }
  }
  return {};
}

std::pair<Signature*, std::vector<Signature*>> Checker::getResolvedSignatureWorker(ast::Node* node, CheckMode checkMode,
                                                                                   int argumentCount) {
  apparentArgumentCount_ = argumentCount;
  std::vector<Signature*> candidatesOutArray;
  Signature* res = nullptr;
  if (node != nullptr && ast::isParseTreeNode(node)) {
    res = getResolvedSignature(node, &candidatesOutArray, checkMode);
  }
  apparentArgumentCount_.reset();
  return {res, std::move(candidatesOutArray)};
}

// Gets all symbols for one property. Does not get symbols for every property.
std::vector<ast::Symbol*> Checker::getPropertySymbolsFromContextualType(ast::Node* node, Type* contextualType,
                                                                        bool unionSymbolOk) {
  std::string name = ast::getTextOfPropertyName(node->name());
  if (name.empty()) {
    return {};
  }
  if (!core::hasFlag(contextualType->flags, TypeFlags::Union)) {
    if (ast::Symbol* symbol = getPropertyOfType(contextualType, name); symbol != nullptr) {
      return {symbol};
    }
    return {};
  }
  std::vector<Type*> filteredTypes(contextualType->types().begin(), contextualType->types().end());
  if (ast::isObjectLiteralExpression(node->parent) || ast::isJsxAttributes(node->parent)) {
    std::erase_if(filteredTypes, [&](Type* t) { return isTypeInvalidDueToUnionDiscriminant(t, node->parent); });
  }
  std::vector<ast::Symbol*> discriminatedPropertySymbols;
  for (Type* t : filteredTypes) {
    if (ast::Symbol* prop = getPropertyOfType(t, name); prop != nullptr) {
      discriminatedPropertySymbols.push_back(prop);
    }
  }
  if (unionSymbolOk &&
      (discriminatedPropertySymbols.empty() || discriminatedPropertySymbols.size() == contextualType->types().size())) {
    if (ast::Symbol* symbol = getPropertyOfType(contextualType, name); symbol != nullptr) {
      return {symbol};
    }
  }
  if (filteredTypes.empty() && discriminatedPropertySymbols.empty()) {
    // Bad discriminant -- do again without discriminating
    std::vector<ast::Symbol*> result;
    for (Type* t : contextualType->types()) {
      if (ast::Symbol* prop = getPropertyOfType(t, name); prop != nullptr) {
        result.push_back(prop);
      }
    }
    return result;
  }
  // by eliminating duplicates we might even end up with a single symbol that helps with displaying better quick
  // infos on properties of union types
  std::vector<ast::Symbol*> result;
  for (ast::Symbol* symbol : discriminatedPropertySymbols) {
    if (std::ranges::find(result, symbol) == result.end()) {
      result.push_back(symbol);
    }
  }
  return result;
}

bool Checker::isLibSymbolForHoverVerbosity(ast::Symbol* symbol) {
  if (symbol == nullptr) {
    return false;
  }
  for (ast::Node* decl : symbol->declarations()) {
    ast::SourceFile* sf = ast::getSourceFileOfNode(decl);
    if (sf != nullptr && program_.isSourceFileDefaultLibrary(sf->parseOptions.pathKey)) {
      return true;
    }
  }
  return false;
}

// Returns true if a type is declared in a lib file. Don't expand types like Array or Promise, instead treating them
// as opaque.
bool Checker::isLibTypeForHoverVerbosity(Type* t) {
  ast::Symbol* symbol = core::hasFlag(t->objectFlags, ObjectFlags::Reference) ? t->target()->symbol : t->symbol;
  if (isLibSymbolForHoverVerbosity(symbol)) {
    return true;
  }
  return isTupleType(t);
}

}  // namespace tspp::checker
