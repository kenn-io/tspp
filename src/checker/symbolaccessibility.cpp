// Port of tsc/internal/checker/symbolaccessibility.go: whether a symbol can be named from a location, and the chain
// of symbols that names it.

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"

namespace tspp::checker {

bool hasNonGlobalAugmentationExternalModuleSymbol(ast::Node* declaration) {
  return ast::isModuleWithStringLiteralName(declaration) ||
         (declaration->kind == ast::Kind::SourceFile && ast::isExternalOrCommonJSModule(declaration->asSourceFile()));
}

ast::SymbolFlags getQualifiedLeftMeaning(ast::SymbolFlags rightMeaning) {
  // If we are looking in value space, the parent meaning is value, other wise it is namespace
  if (rightMeaning == ast::SymbolFlags::Value) {
    return ast::SymbolFlags::Value;
  }
  return ast::SymbolFlags::Namespace;
}

namespace {

bool hasExternalModuleSymbol(ast::Node* declaration) {
  return ast::isAmbientModule(declaration) ||
         (declaration->kind == ast::Kind::SourceFile && ast::isExternalOrCommonJSModule(declaration->asSourceFile()));
}

constexpr int kSymbolTableKindShift = 61;

SymbolTableID symbolTableIDFromLocals(ast::Node* node) {
  return (SymbolTableID{0} << kSymbolTableKindShift) | ast::getNodeId(node);
}
SymbolTableID symbolTableIDFromExports(ast::Symbol* sym) {
  return (SymbolTableID{1} << kSymbolTableKindShift) | ast::getSymbolId(sym);
}
SymbolTableID symbolTableIDFromMembers(ast::Symbol* sym) {
  return (SymbolTableID{2} << kSymbolTableKindShift) | ast::getSymbolId(sym);
}
SymbolTableID symbolTableIDFromGlobals() { return SymbolTableID{3} << kSymbolTableKindShift; }
// Resolved/derived exports from getExportsOfSymbol, distinct from raw sym.Exports
SymbolTableID symbolTableIDFromResolvedExports(ast::Symbol* sym) {
  return (SymbolTableID{4} << kSymbolTableKindShift) | ast::getSymbolId(sym);
}
uint64_t symbolTableKind(SymbolTableID id) { return id >> kSymbolTableKindShift; }
constexpr uint64_t kKindExports = 1;
constexpr uint64_t kKindMembers = 2;
constexpr uint64_t kKindGlobals = 3;
constexpr uint64_t kKindResolvedExports = 4;

bool isUMDExportSymbol(ast::Symbol* symbol) {
  return symbol != nullptr && !symbol->declarations().empty() && symbol->declarations()[0] != nullptr &&
         ast::isNamespaceExportDeclaration(symbol->declarations()[0]);
}

bool isNamespaceReexportDeclaration(ast::Node* node) {
  return ast::isNamespaceExport(node) && node->parent->moduleSpecifier() != nullptr;
}

bool isPropertyOrMethodDeclarationSymbol(ast::Symbol* symbol) {
  if (symbol->declarations().empty()) {
    return false;
  }
  for (ast::Node* declaration : symbol->declarations()) {
    switch (declaration->kind) {
      case ast::Kind::PropertyDeclaration:
      case ast::Kind::MethodDeclaration:
      case ast::Kind::GetAccessor:
      case ast::Kind::SetAccessor:
        continue;
      default:
        return false;
    }
  }
  return true;
}

}  // namespace

bool Checker::isSymbolAccessibleByFlags(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags flags) {
  // Go: Strada passes allowModules false here, perhaps by mistake.
  return isSymbolAccessibleWorker(symbol, enclosingDeclaration, flags, false /*shouldComputeAliasesToMakeVisible*/,
                                  false /*allowModules*/)
             .accessibility == printer::SymbolAccessibility::Accessible;
}

bool Checker::isTypeSymbolAccessible(ast::Symbol* typeSymbol, ast::Node* enclosingDeclaration) {
  printer::SymbolAccessibilityResult access = isSymbolAccessibleWorker(
      typeSymbol, enclosingDeclaration, ast::SymbolFlags::Type, false /*shouldComputeAliasesToMakeVisible*/, true);
  return access.accessibility == printer::SymbolAccessibility::Accessible;
}

bool Checker::isValueSymbolAccessible(ast::Symbol* symbol, ast::Node* enclosingDeclaration) {
  printer::SymbolAccessibilityResult access = isSymbolAccessibleWorker(
      symbol, enclosingDeclaration, ast::SymbolFlags::Value, false /*shouldComputeAliasesToMakeVisible*/, true);
  return access.accessibility == printer::SymbolAccessibility::Accessible;
}

std::optional<printer::SymbolAccessibilityResult> Checker::isAnySymbolAccessible(
    std::span<ast::Symbol* const> symbols, ast::Node* enclosingDeclaration, ast::Symbol* initialSymbol,
    ast::SymbolFlags meaning, bool shouldComputeAliasesToMakeVisible, bool allowModules) {
  if (symbols.empty()) {
    return std::nullopt;
  }
  ast::Symbol* hadAccessibleChain = nullptr;
  bool earlyModuleBail = false;
  for (ast::Symbol* symbol : symbols) {
    // Symbol is accessible if it by itself is accessible
    std::vector<ast::Symbol*> accessibleSymbolChain =
        getAccessibleSymbolChain(symbol, enclosingDeclaration, meaning, false /*useOnlyExternalAliasing*/);
    if (!accessibleSymbolChain.empty()) {
      hadAccessibleChain = symbol;
      std::optional<printer::SymbolAccessibilityResult> hasAccessibleDeclarations =
          hasVisibleDeclarations(accessibleSymbolChain[0], shouldComputeAliasesToMakeVisible);
      if (hasAccessibleDeclarations.has_value()) {
        return hasAccessibleDeclarations;
      }
    }
    if (allowModules) {
      if (std::ranges::any_of(symbol->declarations(), hasNonGlobalAugmentationExternalModuleSymbol)) {
        if (shouldComputeAliasesToMakeVisible) {
          earlyModuleBail = true;
          // Generally speaking, we want to use the aliases that already exist to refer to a module, if present
          // In order to do so, we need to find those aliases in order to retain them in declaration emit; so
          // if we are in declaration emit, we cannot use the fast path for module visibility until we've exhausted
          // all other visibility options (in order to capture the possible aliases used to reference the module)
          continue;
        }
        // Any meaning of a module symbol is always accessible via an `import` type
        return printer::SymbolAccessibilityResult{};
      }
    }
    // If we haven't got the accessible symbol, it doesn't mean the symbol is actually inaccessible.
    // It could be a qualified symbol and hence verify the path
    // e.g.:
    // module m {
    //     export class c {
    //     }
    // }
    // const x: typeof m.c
    // In the above example when we start with checking if typeof m.c symbol is accessible,
    // we are going to see if c can be accessed in scope directly.
    // But it can't, hence the accessible is going to be undefined, but that doesn't mean m.c is inaccessible
    // It is accessible if the parent m is accessible because then m.c can be accessed through qualification
    std::vector<ast::Symbol*> containers = getContainersOfSymbol(symbol, enclosingDeclaration, meaning);
    ast::SymbolFlags nextMeaning = meaning;
    if (initialSymbol == symbol) {
      nextMeaning = getQualifiedLeftMeaning(meaning);
    }
    std::optional<printer::SymbolAccessibilityResult> parentResult = isAnySymbolAccessible(
        containers, enclosingDeclaration, initialSymbol, nextMeaning, shouldComputeAliasesToMakeVisible, allowModules);
    if (parentResult.has_value()) {
      return parentResult;
    }
  }
  if (earlyModuleBail) {
    return printer::SymbolAccessibilityResult{};
  }
  if (hadAccessibleChain != nullptr) {
    std::string moduleName;
    if (hadAccessibleChain != initialSymbol) {
      moduleName =
          symbolToStringForAccessibility(hadAccessibleChain, enclosingDeclaration, ast::SymbolFlags::Namespace);
    }
    printer::SymbolAccessibilityResult result;
    result.accessibility = printer::SymbolAccessibility::NotAccessible;
    result.errorSymbolName = symbolToStringForAccessibility(initialSymbol, enclosingDeclaration, meaning);
    result.errorModuleName = std::move(moduleName);
    return result;
  }
  return std::nullopt;
}

std::vector<ast::Symbol*> Checker::getWithAlternativeContainers(ast::Symbol* container, ast::Symbol* symbol,
                                                                ast::Node* enclosingDeclaration,
                                                                ast::SymbolFlags meaning) {
  std::vector<ast::Symbol*> additionalContainers;
  for (ast::Node* d : container->declarations()) {
    if (ast::Symbol* s = getFileSymbolIfFileSymbolExportEqualsContainer(d, container); s != nullptr) {
      additionalContainers.push_back(s);
    }
  }
  std::vector<ast::Symbol*> reexportContainers;
  if (enclosingDeclaration != nullptr) {
    reexportContainers = getAlternativeContainingModules(symbol, enclosingDeclaration);
  }
  ast::Symbol* objectLiteralContainer = getVariableDeclarationOfObjectLiteral(container, meaning);
  ast::SymbolFlags leftMeaning = getQualifiedLeftMeaning(meaning);
  if (enclosingDeclaration != nullptr && core::hasFlag(container->flags(), leftMeaning) &&
      !getAccessibleSymbolChain(container, enclosingDeclaration, ast::SymbolFlags::Namespace,
                                false /*useOnlyExternalAliasing*/)
           .empty()) {
    // This order expresses a preference for the real container if it is in scope
    std::vector<ast::Symbol*> res{container};
    res.insert(res.end(), additionalContainers.begin(), additionalContainers.end());
    res.insert(res.end(), reexportContainers.begin(), reexportContainers.end());
    if (objectLiteralContainer != nullptr) {
      res.push_back(objectLiteralContainer);
    }
    return res;
  }
  // we potentially have a symbol which is a member of the instance side of something - look for a variable in scope
  // with the container's type which may be acting like a namespace (eg, `Symbol` acts like a namespace when looking up
  // `Symbol.toStringTag`)
  std::vector<ast::Symbol*> variableMatches;
  if (meaning == ast::SymbolFlags::Value && !core::hasFlag(container->flags(), leftMeaning) &&
      core::hasFlag(container->flags(), ast::SymbolFlags::Type) &&
      core::hasFlag(getDeclaredTypeOfSymbol(container)->flags, TypeFlags::Object)) {
    someSymbolTableInScope(enclosingDeclaration, [&](const ast::SymbolTable* t, SymbolTableID, bool, bool, ast::Node*) {
      bool found = false;
      for (size_t i = 0; i < ast::symbolTableSize(t); ++i) {
        ast::Symbol* s = t->symbolAt(i);
        if (core::hasFlag(s->flags(), leftMeaning) && getTypeOfSymbol(s) == getDeclaredTypeOfSymbol(container)) {
          variableMatches.push_back(s);
          found = true;
        }
      }
      return found;
    });
    std::ranges::sort(variableMatches, [this](ast::Symbol* a, ast::Symbol* b) { return compareSymbols(a, b) < 0; });
  }
  std::vector<ast::Symbol*> res = std::move(variableMatches);
  res.insert(res.end(), additionalContainers.begin(), additionalContainers.end());
  res.push_back(container);
  if (objectLiteralContainer != nullptr) {
    res.push_back(objectLiteralContainer);
  }
  res.insert(res.end(), reexportContainers.begin(), reexportContainers.end());
  return res;
}

std::vector<ast::Symbol*> Checker::getAlternativeContainingModules(ast::Symbol* symbol,
                                                                   ast::Node* enclosingDeclaration) {
  if (enclosingDeclaration == nullptr) {
    return {};
  }
  ast::SourceFile* containingFile = ast::getSourceFileOfNode(enclosingDeclaration);
  ContainingSymbolLinks* links = containingSymbolLinks_.get(symbol);
  if (auto it = links->extendedContainersByFile.find(containingFile);
      it != links->extendedContainersByFile.end() && !it->second.empty()) {
    return it->second;
  }
  std::vector<ast::Symbol*> results;
  if (!containingFile->imports.empty()) {
    // Try to make an import using an import already in the enclosing file, if possible
    for (ast::Node* importRef : containingFile->imports) {
      if (ast::positionIsSynthesized(importRef->pos()) || ast::positionIsSynthesized(importRef->end())) {
        // Synthetic names can't be resolved by `resolveExternalModuleName` - they'll cause a debug assert if they error
        continue;
      }
      ast::Symbol* resolvedModule = resolveExternalModuleName(enclosingDeclaration, importRef, true /*ignoreErrors*/,
                                                              getImportAttributesTypeForModuleSpecifier(importRef));
      if (resolvedModule == nullptr) {
        continue;
      }
      if (getAliasForSymbolInContainer(resolvedModule, symbol) == nullptr) {
        continue;
      }
      results.push_back(resolvedModule);
    }
    if (!results.empty()) {
      links->extendedContainersByFile[containingFile] = results;
      return results;
    }
  }
  if (links->extendedContainers.has_value()) {
    return *links->extendedContainers;
  }
  // No results from files already being imported by this file - expand search (not location-specific, so cached)
  results = getExternalModuleContainers(symbol);
  links->extendedContainers = results;
  return results;
}

std::vector<ast::Symbol*> Checker::getExternalModuleContainers(ast::Symbol* symbol) {
  if (!externalModuleContainers_.has_value()) {
    buildExternalModuleContainerIndex();
  }
  ExternalModuleContainerIndex& index = *externalModuleContainers_;
  if (!index.complete) {
    // Re-entered from an alias resolved while building the index; answer this query without it.
    return scanExternalModuleContainers(symbol);
  }
  std::vector<ast::Symbol*> containers;
  if (auto it = index.containersByTarget.find(getResolvedTarget(symbol)); it != index.containersByTarget.end()) {
    containers = it->second;
  }
  ast::Symbol* parent = getParentOfSymbol(symbol);
  auto parentIt = index.moduleOrder.find(parent);
  if (parentIt == index.moduleOrder.end()) {
    return containers;
  }
  int32_t parentOrder = parentIt->second;
  // The parent module contains the symbol even when the symbol is absent from its exports.
  auto at = std::ranges::lower_bound(containers, parentOrder, {},
                                     [&index](ast::Symbol* container) { return index.moduleOrder[container]; });
  if (at == containers.end() || index.moduleOrder[*at] != parentOrder) {
    containers.insert(at, parent);
  }
  return containers;
}

void Checker::buildExternalModuleContainerIndex() {
  externalModuleContainers_.emplace();
  auto add = [this](ast::Symbol* target, ast::Symbol* container) {
    // Modules are indexed one at a time, so a repeat of this container is always the last entry.
    std::vector<ast::Symbol*>& existing = externalModuleContainers_->containersByTarget[target];
    if (existing.empty() || existing.back() != container) {
      existing.push_back(container);
    }
  };
  for (ast::SourceFile* file : program_.sourceFiles()) {
    if (!ast::isExternalModule(file)) {
      continue;
    }
    ast::Symbol* container = getSymbolOfDeclaration(file);
    auto& moduleOrder = externalModuleContainers_->moduleOrder;
    int32_t order = static_cast<int32_t>(moduleOrder.size());
    moduleOrder[container] = order;
    ast::SymbolTable* exports = getExportsOfSymbol(container);
    for (size_t i = 0; i < ast::symbolTableSize(exports); ++i) {
      add(getResolvedTarget(exports->symbolAt(i)), container);
    }
    if (ast::Symbol* exportEquals = ast::symbolTableGet(container->exports(), ast::internalSymbolNameExportEquals);
        exportEquals != nullptr) {
      add(getResolvedTarget(exportEquals), container);
    }
  }
  externalModuleContainers_->complete = true;
}

std::vector<ast::Symbol*> Checker::scanExternalModuleContainers(ast::Symbol* symbol) {
  std::vector<ast::Symbol*> containers;
  for (ast::SourceFile* file : program_.sourceFiles()) {
    if (!ast::isExternalModule(file)) {
      continue;
    }
    if (ast::Symbol* container = getSymbolOfDeclaration(file);
        getAliasForSymbolInContainer(container, symbol) != nullptr) {
      containers.push_back(container);
    }
  }
  return containers;
}

ast::Symbol* Checker::getVariableDeclarationOfObjectLiteral(ast::Symbol* symbol, ast::SymbolFlags meaning) {
  // If we're trying to reference some object literal in, eg `var a = { x: 1 }`, the symbol for the literal,
  // `__object`, is distinct from the symbol of the declaration it is being assigned to. Since we can use the
  // declaration to refer to the literal, however, we'd like to make that connection here - potentially causing us to
  // paint the declaration's visibility, and therefore the literal.
  if (!core::hasFlag(meaning, ast::SymbolFlags::Value)) {
    return nullptr;
  }
  if (symbol->declarations().empty()) {
    return nullptr;
  }
  ast::Node* firstDecl = symbol->declarations()[0];
  if (firstDecl->parent == nullptr) {
    return nullptr;
  }
  if (!ast::isVariableDeclaration(firstDecl->parent)) {
    return nullptr;
  }
  if ((ast::isObjectLiteralExpression(firstDecl) && firstDecl == firstDecl->parent->initializer()) ||
      (ast::isTypeLiteralNode(firstDecl) && firstDecl == firstDecl->parent->type())) {
    return getSymbolOfDeclaration(firstDecl->parent);
  }
  return nullptr;
}

ast::Symbol* Checker::getExternalModuleContainer(ast::Node* declaration) {
  ast::Node* node = ast::findAncestor(declaration, [](ast::Node* n) { return hasExternalModuleSymbol(n); });
  if (node == nullptr) {
    return nullptr;
  }
  return getSymbolOfDeclaration(node);
}

ast::Symbol* Checker::getFileSymbolIfFileSymbolExportEqualsContainer(ast::Node* d, ast::Symbol* container) {
  ast::Symbol* fileSymbol = getExternalModuleContainer(d);
  if (fileSymbol == nullptr || fileSymbol->exports() == nullptr) {
    return nullptr;
  }
  ast::Symbol* exported = fileSymbol->exports()->get(ast::internalSymbolNameExportEquals);
  if (exported == nullptr) {
    return nullptr;
  }
  if (getSymbolIfSameReference(exported, container) != nullptr) {
    return fileSymbol;
  }
  return nullptr;
}

// Attempts to find the symbol corresponding to the container a symbol is in - usually this is just its' `.parent`, but
// for locals, this value is `undefined`
std::vector<ast::Symbol*> Checker::getContainersOfSymbol(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                         ast::SymbolFlags meaning) {
  ast::Symbol* container = getParentOfSymbol(symbol);
  // Type parameters end up in the `members` lists but are not externally visible
  if (container != nullptr && !core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeParameter)) {
    return getWithAlternativeContainers(container, symbol, enclosingDeclaration, meaning);
  }
  std::vector<ast::Symbol*> candidates;
  auto addCandidate = [&candidates](ast::Symbol* sym) {
    if (sym != nullptr && std::ranges::find(candidates, sym) == candidates.end()) {
      candidates.push_back(sym);
    }
  };
  for (ast::Node* d : symbol->declarations()) {
    if (!ast::isAmbientModule(d) && d->parent != nullptr) {
      // direct children of a module
      if (hasNonGlobalAugmentationExternalModuleSymbol(d->parent)) {
        addCandidate(getSymbolOfDeclaration(d->parent));
        continue;
      }
      // export ='d member of an ambient module
      if (ast::isModuleBlock(d->parent) && d->parent->parent != nullptr &&
          resolveExternalModuleSymbol(getSymbolOfDeclaration(d->parent->parent), false) == symbol) {
        addCandidate(getSymbolOfDeclaration(d->parent->parent));
        continue;
      }
    }
    if (ast::isClassExpression(d) && ast::isBinaryExpression(d->parent) &&
        d->parent->asBinaryExpression()->operatorToken->kind == ast::Kind::EqualsToken &&
        ast::isAccessExpression(d->parent->asBinaryExpression()->left) &&
        ast::isEntityNameExpression(d->parent->asBinaryExpression()->left->expression())) {
      ast::Node* left = d->parent->asBinaryExpression()->left;
      if (ast::isModuleExportsAccessExpression(left) || ast::isExportsIdentifier(left->expression())) {
        addCandidate(getSymbolOfDeclaration(ast::getSourceFileOfNode(d)));
        continue;
      }
      checkExpressionCached(left->expression());
      addCandidate(symbolNodeLinks_.get(left->expression())->resolvedSymbol);
      continue;
    }
  }
  if (candidates.empty()) {
    return {};
  }
  std::vector<ast::Symbol*> bestContainers;
  std::vector<ast::Symbol*> alternativeContainers;
  for (ast::Symbol* candidate : candidates) {
    if (getAliasForSymbolInContainer(candidate, symbol) == nullptr) {
      continue;
    }
    std::vector<ast::Symbol*> allAlts = getWithAlternativeContainers(candidate, symbol, enclosingDeclaration, meaning);
    if (allAlts.empty()) {
      continue;
    }
    bestContainers.push_back(allAlts[0]);
    alternativeContainers.insert(alternativeContainers.end(), allAlts.begin() + 1, allAlts.end());
  }
  bestContainers.insert(bestContainers.end(), alternativeContainers.begin(), alternativeContainers.end());
  return bestContainers;
}

ast::Symbol* Checker::getAliasForSymbolInContainer(ast::Symbol* container, ast::Symbol* symbol) {
  if (container == getParentOfSymbol(symbol)) {
    // fast path, `symbol` is either already the alias or isn't aliased
    return symbol;
  }
  // Check if container is a thing with an `export=` which points directly at `symbol`, and if so, return
  // the container itself as the alias for the symbol
  if (container->exports() != nullptr) {
    ast::Symbol* exportEquals = container->exports()->get(ast::internalSymbolNameExportEquals);
    if (exportEquals != nullptr && getSymbolIfSameReference(exportEquals, symbol) != nullptr) {
      return container;
    }
  }
  ast::SymbolTable* exports = getExportsOfSymbol(container);
  if (ast::Symbol* quick = ast::symbolTableGet(exports, symbol->name());
      quick != nullptr && getSymbolIfSameReference(quick, symbol) != nullptr) {
    return quick;
  }
  std::vector<ast::Symbol*> candidates;
  for (size_t i = 0; i < ast::symbolTableSize(exports); ++i) {
    ast::Symbol* exported = exports->symbolAt(i);
    if (getSymbolIfSameReference(exported, symbol) != nullptr) {
      candidates.push_back(exported);
    }
  }
  if (!candidates.empty()) {
    // _must_ sort exports for stable results - symbol table is randomly iterated
    std::ranges::sort(candidates, [this](ast::Symbol* a, ast::Symbol* b) { return compareSymbols(a, b) < 0; });
    return candidates[0];
  }
  return nullptr;
}

std::vector<ast::Symbol*> Checker::getAccessibleSymbolChain(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                            ast::SymbolFlags meaning, bool useOnlyExternalAliasing) {
  VisitedSymbolTablesMap visited;
  AccessibleSymbolChainContext ctx{symbol, enclosingDeclaration, meaning, useOnlyExternalAliasing, &visited};
  return getAccessibleSymbolChainEx(ctx);
}

std::vector<ast::Symbol*> Checker::getAccessibleSymbolChainEx(const AccessibleSymbolChainContext& ctx) {
  if (ctx.symbol == nullptr) {
    return {};
  }
  if (isPropertyOrMethodDeclarationSymbol(ctx.symbol)) {
    return {};
  }
  // Go from enclosingDeclaration to the first scope we check, so the cache is keyed off the scope and thus shared more
  ast::Node* firstRelevantLocation = nullptr;
  someSymbolTableInScope(ctx.enclosingDeclaration,
                         [&](const ast::SymbolTable*, SymbolTableID, bool, bool, ast::Node* node) {
                           firstRelevantLocation = node;
                           return true;
                         });
  ContainingSymbolLinks* links = containingSymbolLinks_.get(ctx.symbol);
  AccessibleChainCacheKey linkKey{ctx.useOnlyExternalAliasing, firstRelevantLocation, ctx.meaning};
  if (auto it = links->accessibleChainCache.find(linkKey); it != links->accessibleChainCache.end()) {
    return it->second;
  }
  std::vector<ast::Symbol*> result;
  someSymbolTableInScope(ctx.enclosingDeclaration, [&](const ast::SymbolTable* t, SymbolTableID tableId,
                                                       bool ignoreQualification, bool isLocalNameLookup, ast::Node*) {
    std::vector<ast::Symbol*> res =
        getAccessibleSymbolChainFromSymbolTable(ctx, t, tableId, ignoreQualification, isLocalNameLookup);
    if (!res.empty()) {
      result = std::move(res);
      return true;
    }
    return false;
  });
  // The callbacks above may have added entries to the cache; look the slot up again.
  containingSymbolLinks_.get(ctx.symbol)->accessibleChainCache[linkKey] = result;
  return result;
}

// @param {ignoreQualification} boolean Set when a symbol is being looked for through the exports of another symbol
// (meaning we have a route to qualify it already)
std::vector<ast::Symbol*> Checker::getAccessibleSymbolChainFromSymbolTable(const AccessibleSymbolChainContext& ctx,
                                                                           const ast::SymbolTable* t,
                                                                           SymbolTableID tableId,
                                                                           bool ignoreQualification,
                                                                           bool isLocalNameLookup) {
  auto& visitedSymbolTables = (*ctx.visitedSymbolTablesMap)[ctx.symbol];
  if (visitedSymbolTables.contains(tableId)) {
    return {};
  }
  visitedSymbolTables.insert(tableId);
  std::vector<ast::Symbol*> res = trySymbolTable(ctx, t, tableId, ignoreQualification, isLocalNameLookup);
  (*ctx.visitedSymbolTablesMap)[ctx.symbol].erase(tableId);
  return res;
}

// getSymbolTableAliases returns only the alias symbols from a symbol table, caching the result by tableId to avoid
// repeated iteration over large tables. Members tables are skipped entirely since someSymbolTableInScope filters them
// to SymbolFlagsType & ^SymbolFlagsAssignment, which never includes aliases.
std::vector<ast::Symbol*> Checker::getSymbolTableAliases(const ast::SymbolTable* symbols, SymbolTableID tableId) {
  uint64_t kind = symbolTableKind(tableId);
  // Members tables never contain alias symbols; skip entirely.
  if (kind == kKindMembers) {
    return {};
  }
  // Cache globals and exports tables (which are large and revisited often).
  // Locals tables are small and per-scope, so they are filtered but not cached.
  bool cacheable = kind == kKindGlobals || kind == kKindExports || kind == kKindResolvedExports;
  if (cacheable) {
    if (auto it = symbolTableAliasCache_.find(tableId); it != symbolTableAliasCache_.end()) {
      return it->second;
    }
  }
  std::vector<ast::Symbol*> aliases;
  for (size_t i = 0; i < ast::symbolTableSize(symbols); ++i) {
    ast::Symbol* sym = symbols->symbolAt(i);
    if (core::hasFlag(sym->flags(), ast::SymbolFlags::Alias)) {
      aliases.push_back(sym);
    }
  }
  if (cacheable) {
    symbolTableAliasCache_[tableId] = aliases;
  }
  return aliases;
}

std::vector<ast::Symbol*> Checker::trySymbolTable(const AccessibleSymbolChainContext& ctx,
                                                  const ast::SymbolTable* symbols, SymbolTableID tableId,
                                                  bool ignoreQualification, bool isLocalNameLookup) {
  bool isGlobals = tableId == symbolTableIDFromGlobals();
  // If symbol is directly available by its name in the symbol table
  ast::Symbol* res = ast::symbolTableGet(symbols, ctx.symbol->name());
  if (res != nullptr && isAccessible(ctx, res, nullptr /*resolvedAliasSymbol*/, ignoreQualification)) {
    return {ctx.symbol};
  }
  std::vector<std::vector<ast::Symbol*>> candidateChains;
  // Check for ExportSymbol by direct name lookup rather than discovering it during the alias iteration below (where
  // it would never match, since only alias-flagged symbols are iterated).
  if (res != nullptr && res->exportSymbol() != nullptr) {
    if (isAccessible(ctx, getMergedSymbol(res->exportSymbol()), nullptr /*resolvedAliasSymbol*/, ignoreQualification)) {
      candidateChains.push_back({ctx.symbol});
    }
  }
  // Iterate only alias symbols from the table (cached per tableId).
  // This avoids iterating thousands of non-alias symbols in large tables like globals.
  for (ast::Symbol* symbolFromSymbolTable : getSymbolTableAliases(symbols, tableId)) {
    std::span<ast::Node* const> decls = symbolFromSymbolTable->declarations();
    // for every non-default, non-export= alias symbol in scope, check if it refers to or can chain to the target
    // symbol
    if (symbolFromSymbolTable->name() != ast::internalSymbolNameExportEquals &&
        symbolFromSymbolTable->name() != ast::internalSymbolNameDefault &&
        !(isUMDExportSymbol(symbolFromSymbolTable) && ctx.enclosingDeclaration != nullptr &&
          ast::isExternalModule(ast::getSourceFileOfNode(ctx.enclosingDeclaration))) &&
        // If `!useOnlyExternalAliasing`, we can use any type of alias to get the name
        (!ctx.useOnlyExternalAliasing ||
         std::ranges::any_of(decls, [](ast::Node* d) { return ast::isExternalModuleImportEqualsDeclaration(d); })) &&
        // If we're looking up a local name to reference directly, omit namespace reexports, otherwise when we're
        // trawling through an export list to make a dotted name, we can keep it
        ((isLocalNameLookup && !std::ranges::any_of(decls, isNamespaceReexportDeclaration)) || !isLocalNameLookup) &&
        // While exports are generally considered to be in scope, export-specifier declared symbols are _not_
        // See similar comment in `resolveName` for details
        (ignoreQualification ||
         std::ranges::none_of(decls, [](ast::Node* d) { return d->kind == ast::Kind::ExportSpecifier; }))) {
      ast::Symbol* resolvedImportedSymbol = resolveAlias(symbolFromSymbolTable);
      std::vector<ast::Symbol*> candidate =
          getCandidateListForSymbol(ctx, symbolFromSymbolTable, resolvedImportedSymbol, ignoreQualification);
      if (!candidate.empty()) {
        candidateChains.push_back(std::move(candidate));
      }
    }
  }
  if (!candidateChains.empty()) {
    // pick first, shortest
    std::ranges::stable_sort(candidateChains,
                             [this](const std::vector<ast::Symbol*>& a, const std::vector<ast::Symbol*>& b) {
                               return compareSymbolChains(a, b) < 0;
                             });
    return candidateChains[0];
  }
  // If there's no result and we're looking at the global symbol table, treat `globalThis` like an alias and try to
  // lookup thru that
  if (isGlobals) {
    return getCandidateListForSymbol(ctx, globalThisSymbol_, globalThisSymbol_, ignoreQualification);
  }
  return {};
}

int Checker::compareSymbolChains(std::span<ast::Symbol* const> a, std::span<ast::Symbol* const> b) {
  if (a.size() != b.size()) {
    return a.size() < b.size() ? -1 : 1;
  }
  for (size_t idx = 0; idx < a.size(); ++idx) {
    if (int comparison = compareSymbols(a[idx], b[idx]); comparison != 0) {
      return comparison;
    }
  }
  return 0;
}

std::vector<ast::Symbol*> Checker::getCandidateListForSymbol(const AccessibleSymbolChainContext& ctx,
                                                             ast::Symbol* symbolFromSymbolTable,
                                                             ast::Symbol* resolvedImportedSymbol,
                                                             bool ignoreQualification) {
  if (isAccessible(ctx, symbolFromSymbolTable, resolvedImportedSymbol, ignoreQualification)) {
    return {symbolFromSymbolTable};
  }
  // Look in the exported members, if we can find accessibleSymbolChain, symbol is accessible using this chain
  // but only if the symbolFromSymbolTable can be qualified
  ast::SymbolTable* candidateTable = getExportsOfSymbol(resolvedImportedSymbol);
  if (candidateTable == nullptr) {
    return {};
  }
  SymbolTableID candidateTableId = symbolTableIDFromResolvedExports(resolvedImportedSymbol);
  std::vector<ast::Symbol*> accessibleSymbolsFromExports = getAccessibleSymbolChainFromSymbolTable(
      ctx, candidateTable, candidateTableId, true /*ignoreQualification*/, false);
  if (accessibleSymbolsFromExports.empty()) {
    return {};
  }
  if (!canQualifySymbol(ctx, symbolFromSymbolTable, getQualifiedLeftMeaning(ctx.meaning))) {
    return {};
  }
  std::vector<ast::Symbol*> result{symbolFromSymbolTable};
  result.insert(result.end(), accessibleSymbolsFromExports.begin(), accessibleSymbolsFromExports.end());
  return result;
}

bool Checker::isAccessible(const AccessibleSymbolChainContext& ctx, ast::Symbol* symbolFromSymbolTable,
                           ast::Symbol* resolvedAliasSymbol, bool ignoreQualification) {
  bool likeSymbols = ctx.symbol == resolvedAliasSymbol || ctx.symbol == symbolFromSymbolTable;
  ast::Symbol* symbol = getMergedSymbol(ctx.symbol);
  if (symbol == getMergedSymbol(resolvedAliasSymbol) || symbol == getMergedSymbol(symbolFromSymbolTable)) {
    likeSymbols = true;
  }
  if (!likeSymbols && resolvedAliasSymbol != nullptr &&
      core::hasFlag(resolvedAliasSymbol->flags(), ast::SymbolFlags::Alias)) {
    ankerl::unordered_dense::set<ast::Symbol*> seenAliases;
    while (core::hasFlag(resolvedAliasSymbol->flags(), ast::SymbolFlags::Alias) &&
           !seenAliases.contains(resolvedAliasSymbol)) {
      seenAliases.insert(resolvedAliasSymbol);
      resolvedAliasSymbol = getMergedSymbol(resolveAlias(resolvedAliasSymbol));
      if (symbol == resolvedAliasSymbol) {
        likeSymbols = true;
        break;
      }
    }
  }
  if (!likeSymbols) {
    return false;
  }
  // if the symbolFromSymbolTable is not external module (it could be if it was determined as ambient external module
  // and would be in globals table) and if symbolFromSymbolTable or alias resolution matches the symbol, check the
  // symbol can be qualified, it is only then this symbol is accessible
  return std::ranges::none_of(symbolFromSymbolTable->declarations(), hasNonGlobalAugmentationExternalModuleSymbol) &&
         (ignoreQualification || canQualifySymbol(ctx, getMergedSymbol(symbolFromSymbolTable), ctx.meaning));
}

bool Checker::canQualifySymbol(const AccessibleSymbolChainContext& ctx, ast::Symbol* symbolFromSymbolTable,
                               ast::SymbolFlags meaning) {
  // If the symbol is equivalent and doesn't need further qualification, this symbol is accessible
  if (!needsQualification(symbolFromSymbolTable, ctx.enclosingDeclaration, meaning)) {
    return true;
  }
  // If symbol needs qualification, make sure that parent is accessible, if it is then this symbol is accessible too
  AccessibleSymbolChainContext parentCtx{symbolFromSymbolTable->parent(), ctx.enclosingDeclaration,
                                         getQualifiedLeftMeaning(meaning), ctx.useOnlyExternalAliasing,
                                         ctx.visitedSymbolTablesMap};
  return !getAccessibleSymbolChainEx(parentCtx).empty();
}

bool Checker::needsQualification(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning) {
  bool qualify = false;
  someSymbolTableInScope(enclosingDeclaration, [&](const ast::SymbolTable* symbolTable, SymbolTableID, bool, bool,
                                                   ast::Node*) {
    // If symbol of this name is not available in the symbol table we are ok
    ast::Symbol* res = ast::symbolTableGet(symbolTable, symbol->name());
    if (res == nullptr) {
      return false;
    }
    ast::Symbol* symbolFromSymbolTable = getMergedSymbol(res);
    if (symbolFromSymbolTable == nullptr) {
      // Continue to the next symbol table
      return false;
    }
    // If the symbol with this name is present it should refer to the symbol
    if (symbolFromSymbolTable == symbol) {
      // No need to qualify
      return true;
    }
    // Qualify if the symbol from symbol table has same meaning as expected
    bool shouldResolveAlias = core::hasFlag(symbolFromSymbolTable->flags(), ast::SymbolFlags::Alias) &&
                              ast::getDeclarationOfKind(symbolFromSymbolTable, ast::Kind::ExportSpecifier) == nullptr;
    if (shouldResolveAlias) {
      symbolFromSymbolTable = resolveAlias(symbolFromSymbolTable);
    }
    ast::SymbolFlags flags =
        shouldResolveAlias ? getSymbolFlags(symbolFromSymbolTable) : symbolFromSymbolTable->flags();
    if (core::hasFlag(flags, meaning)) {
      qualify = true;
      return true;
    }
    // Continue to the next symbol table
    return false;
  });
  return qualify;
}

bool Checker::someSymbolTableInScope(ast::Node* enclosingDeclaration, const SymbolTableInScopeCallback& callback) {
  for (ast::Node* location = enclosingDeclaration; location != nullptr; location = location->parent) {
    // Locals of a source file are not in scope (because they get merged into the global symbol table)
    if (ast::SymbolTable* locals = ast::nodeLocals(location); locals != nullptr && !ast::isGlobalSourceFile(location)) {
      if (callback(locals, symbolTableIDFromLocals(location), false, true, location)) {
        return true;
      }
    }
    switch (location->kind) {
      case ast::Kind::SourceFile:
      case ast::Kind::ModuleDeclaration: {
        if (ast::isSourceFile(location) && !ast::isExternalOrCommonJSModule(location->asSourceFile())) {
          break;
        }
        // Go maps a JSDoc node to its reparsed clone first; a source file or namespace is never inside JSDoc.
        ast::Symbol* sym = getSymbolOfDeclaration(location);
        if (callback(sym->exports(), symbolTableIDFromExports(sym), false, true, location)) {
          return true;
        }
        break;
      }
      case ast::Kind::ClassDeclaration:
      case ast::Kind::ClassExpression:
      case ast::Kind::InterfaceDeclaration: {
        // Type parameters are bound into `members` lists so they can merge across declarations
        // This is troublesome, since in all other respects, they behave like locals :cries:
        // The below is used to lookup type parameters within a class or interface, as they are added to the
        // class/interface locals. These can never be latebound, so the symbol's raw members are sufficient.
        // `getMembersOfNode` cannot be used, as it would trigger resolving late-bound names, which we may already be
        // in the process of doing while we're here!
        ast::SymbolTable* table = nullptr;
        ast::Symbol* sym = getSymbolOfDeclaration(location);
        ast::SymbolTable* members = sym->members();
        for (size_t i = 0; i < ast::symbolTableSize(members); ++i) {
          ast::Symbol* memberSymbol = members->symbolAt(i);
          if (core::hasFlag(memberSymbol->flags(), ast::SymbolFlags::Type & ~ast::SymbolFlags::Assignment)) {
            if (table == nullptr) {
              table = ast::newSymbolTable(arena_);
            }
            table->set(arena_, members->keyAt(i), memberSymbol);
          }
        }
        if (table != nullptr && callback(table, symbolTableIDFromMembers(sym), false, false, location)) {
          return true;
        }
        // Class expression names (e.g., `B` in `class B {}`) are not stored in any scope table — the binder uses
        // bindAnonymousDeclaration. Expose the name binding here so getAccessibleSymbolChain can resolve
        // self-references. This mirrors the special casing of class expression names in (*NameResolver).Resolve.
        if (ast::isClassExpression(location) && location->name() != nullptr) {
          ast::SymbolTable* nameTable = getClassExpressionNameTable(location);
          if (nameTable != nullptr && callback(nameTable, symbolTableIDFromLocals(location), false, true, location)) {
            return true;
          }
        }
        break;
      }
      default:
        break;
    }
  }
  return callback(globals_, symbolTableIDFromGlobals(), false, true, nullptr);
}

// getClassExpressionNameTable returns a cached symbol table containing the class expression's name binding. Class
// expression names are bound via bindAnonymousDeclaration and aren't stored in any container's locals, so this
// synthesized table lets someSymbolTableInScope expose them during accessibility checks.
ast::SymbolTable* Checker::getClassExpressionNameTable(ast::Node* location) {
  if (auto it = classExpressionNameTables_.find(location); it != classExpressionNameTables_.end()) {
    return it->second;
  }
  ast::Symbol* classSymbol = getSymbolOfDeclaration(location);
  std::string_view nameText = location->name()->text();
  if (nameText.empty() || classSymbol == nullptr) {
    return nullptr;
  }
  ast::SymbolTable* table = ast::symbolTableOf(arena_, nameText, classSymbol);
  classExpressionNameTables_[location] = table;
  return table;
}

// Check if the given symbol in given enclosing declaration is accessible and mark all associated alias to be visible
// if requested
//
// @param symbol a Symbol to check if accessible
// @param enclosingDeclaration a Node containing reference to the symbol
// @param meaning a SymbolFlags to check if such meaning of the symbol is accessible
// @param shouldComputeAliasToMakeVisible a boolean value to indicate whether to return aliases to be mark visible in
// case the symbol is accessible
printer::SymbolAccessibilityResult Checker::isSymbolAccessible(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                               ast::SymbolFlags meaning,
                                                               bool shouldComputeAliasesToMakeVisible) {
  return isSymbolAccessibleWorker(symbol, enclosingDeclaration, meaning, shouldComputeAliasesToMakeVisible,
                                  true /*allowModules*/);
}

printer::SymbolAccessibilityResult Checker::isSymbolAccessibleWorker(ast::Symbol* symbol,
                                                                     ast::Node* enclosingDeclaration,
                                                                     ast::SymbolFlags meaning,
                                                                     bool shouldComputeAliasesToMakeVisible,
                                                                     bool allowModules) {
  if (symbol != nullptr && enclosingDeclaration != nullptr) {
    std::array<ast::Symbol*, 1> one = {symbol};
    std::optional<printer::SymbolAccessibilityResult> result = isAnySymbolAccessible(
        one, enclosingDeclaration, symbol, meaning, shouldComputeAliasesToMakeVisible, allowModules);
    if (result.has_value()) {
      return *result;
    }
    // This could be a symbol that is not exported in the external module
    // or it could be a symbol from different external module that is not aliased and hence cannot be named
    ast::Symbol* symbolExternalModule = nullptr;
    for (ast::Node* d : symbol->declarations()) {
      if ((symbolExternalModule = getExternalModuleContainer(d)) != nullptr) {
        break;
      }
    }
    if (symbolExternalModule != nullptr) {
      ast::Symbol* enclosingExternalModule = getExternalModuleContainer(enclosingDeclaration);
      if (symbolExternalModule != enclosingExternalModule) {
        // name from different external module that is not visible
        printer::SymbolAccessibilityResult r;
        r.accessibility = printer::SymbolAccessibility::CannotBeNamed;
        r.errorSymbolName = symbolToStringForAccessibility(symbol, enclosingDeclaration, meaning);
        r.errorModuleName = symbolToString(symbolExternalModule);
        r.errorNode = ast::isInJSFile(enclosingDeclaration) ? enclosingDeclaration : nullptr;
        return r;
      }
    }
    // Just a local name that is not accessible
    printer::SymbolAccessibilityResult r;
    r.accessibility = printer::SymbolAccessibility::NotAccessible;
    r.errorSymbolName = symbolToStringForAccessibility(symbol, enclosingDeclaration, meaning);
    return r;
  }
  return printer::SymbolAccessibilityResult{};
}

// Go symbolToStringEx(symbol, enclosingDeclaration, meaning, SymbolFormatFlagsAllowAnyNodeKind) for the symbols
// accessibility reports. Go names the symbol by the chain the node builder finds from enclosingDeclaration; a symbol
// with no containers is named by itself, and other chains are not ported.
std::string Checker::symbolToStringForAccessibility(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                    ast::SymbolFlags meaning) {
  if (std::ranges::none_of(symbol->declarations(), hasNonGlobalAugmentationExternalModuleSymbol)) {
    std::vector<ast::Symbol*> chain = getAccessibleSymbolChain(symbol, enclosingDeclaration, meaning, false);
    bool named = chain.empty() ? getContainersOfSymbol(symbol, enclosingDeclaration, meaning).empty()
                               : chain.size() == 1 && chain[0] == symbol;
    if (!named) {
      recordNotPorted("symbolToString:accessibleChain");
    }
  }
  return symbolToStringWithLocation(symbol, enclosingDeclaration);
}

}  // namespace tspp::checker
