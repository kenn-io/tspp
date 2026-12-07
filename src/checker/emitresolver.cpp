// Port of tsc/internal/checker/emitresolver.go. The parts ported so far.

#include "checker/emitresolver.hpp"

#include <functional>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "scanner/utilities.hpp"

namespace tspp::checker {

namespace {

bool isCommonJSModuleExports(ast::Node* node) {
  if (ast::isBinaryExpression(node) && ast::isExpressionStatement(node->parent) &&
      ast::isSourceFile(node->parent->parent) &&
      node->parent->parent->asSourceFile()->commonJSModuleIndicator != nullptr) {
    switch (ast::getAssignmentDeclarationKind(node)) {
      case ast::JSDeclarationKind::ModuleExports:
      case ast::JSDeclarationKind::ExportsProperty:
        return true;
      default:
        break;
    }
  }
  return false;
}

}  // namespace

bool EmitResolver::isOptionalParameter(ast::Node* node) { return checker_->isOptionalParameter(node); }

bool EmitResolver::isLateBound(ast::Node* node) {
  if (node == nullptr || core::hasFlag(node->flags, ast::NodeFlags::Synthesized)) {
    return false;
  }
  ast::Symbol* symbol = checker_->getSymbolOfDeclaration(node);
  if (symbol == nullptr) {
    return false;
  }
  return core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Late);
}

bool EmitResolver::isDeclarationVisible(ast::Node* node) { return checker_->isDeclarationVisible(node); }

void EmitResolver::precalculateDeclarationEmitVisibility(ast::SourceFile* file) {
  DeclarationFileLinks* links = checker_->declarationFileLinks_.get(file);
  if (links->aliasesMarked) {
    return;
  }
  links->aliasesMarked = true;
  file->forEachChild([this](ast::Node* n) { return aliasMarkingVisitor(n); });
}

bool EmitResolver::aliasMarkingVisitor(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::BinaryExpression:
      if (isCommonJSModuleExports(node) && ast::isIdentifier(node->asBinaryExpression()->right)) {
        markLinkedAliases(node->asBinaryExpression()->right);
      }
      break;
    case ast::Kind::ExportAssignment:
      if (node->expression()->kind == ast::Kind::Identifier) {
        markLinkedAliases(node->expression());
      }
      break;
    case ast::Kind::ExportSpecifier:
      markLinkedAliases(node->propertyNameOrName());
      break;
    default:
      break;
  }
  return node->forEachChild([this](ast::Node* n) { return aliasMarkingVisitor(n); });
}

// Sets the isVisible link on statements the Identifier or ExportName node points at
// Follows chains of import d = a.b.c
void EmitResolver::markLinkedAliases(ast::Node* node) {
  constexpr ast::SymbolFlags all =
      ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace | ast::SymbolFlags::Alias;
  ast::Symbol* exportSymbol = nullptr;
  if (node->kind != ast::Kind::StringLiteral && node->parent != nullptr &&
      (ast::isExportAssignment(node->parent) || isCommonJSModuleExports(node->parent))) {
    exportSymbol = checker_->resolveName(node, node->text(), all, nullptr, false /*isUse*/, false);
  } else if (node->parent->kind == ast::Kind::ExportSpecifier) {
    exportSymbol = checker_->getTargetOfExportSpecifier(node->parent, all, false);
  }
  ankerl::unordered_dense::set<ast::Symbol*> visited;  // guard against circular imports
  while (exportSymbol != nullptr) {
    if (!visited.insert(exportSymbol).second) {
      break;
    }
    ast::Symbol* nextSymbol = nullptr;
    for (ast::Node* declaration : exportSymbol->declarations()) {
      checker_->declarationLinks_.get(declaration)->isVisible = core::Tristate::True;
      if (ast::isInternalModuleImportEqualsDeclaration(declaration)) {
        // Add the referenced top container visible
        ast::Node* internalModuleReference = declaration->asImportEqualsDeclaration()->moduleReference;
        ast::Node* firstIdentifier = ast::getFirstIdentifier(internalModuleReference);
        nextSymbol = checker_->resolveName(declaration, firstIdentifier->text(), all, nullptr, false /*isUse*/, false);
      }
    }
    exportSymbol = nextSymbol;
  }
}

printer::SymbolAccessibilityResult EmitResolver::isEntityNameVisible(ast::Node* entityName,
                                                                     ast::Node* enclosingDeclaration) {
  return checker_->isEntityNameVisible(entityName, enclosingDeclaration, true);
}

bool EmitResolver::isImplementationOfOverload(ast::Node* node) {
  if (core::hasFlag(node->flags, ast::NodeFlags::Synthesized)) {
    return false;
  }
  if (ast::nodeIsPresent(node->body())) {
    if (ast::isGetAccessorDeclaration(node) || ast::isSetAccessorDeclaration(node)) {
      return false;  // Get or set accessors can never be overload implementations, but can have up to 2 signatures
    }
    ast::Symbol* symbol = checker_->getSymbolOfDeclaration(node);
    std::span<Signature* const> signaturesOfSymbol = checker_->getSignaturesOfSymbol(symbol);
    // If this function body corresponds to function with multiple signature, it is implementation of overload
    // e.g.: function foo(a: string): string;
    //       function foo(a: number): number;
    //       function foo(a: any) { // This is implementation of the overloads
    //           return a;
    //       }
    if (signaturesOfSymbol.size() > 1) {
      return true;
    }
    // If there is single signature for the symbol, it is overload if that signature isn't coming from the node
    // e.g.: function foo(a: string): string;
    //       function foo(a: any) { // This is implementation of the overloads
    //           return a;
    //       }
    if (signaturesOfSymbol.size() == 1) {
      Signature* signature = signaturesOfSymbol[0];
      if (signature == checker_->getSignatureOfFullSignatureType(node)) {
        return false;
      }
      ast::Node* declaration = signature->declaration;
      if (declaration != node && !core::hasFlag(declaration->flags, ast::NodeFlags::JSDoc)) {
        return true;
      }
    }
  }
  return false;
}

bool EmitResolver::isLiteralConstDeclaration(ast::Node* node) {
  if (core::hasFlag(node->flags, ast::NodeFlags::Synthesized)) {
    return false;
  }
  if (isDeclarationReadonly(node) ||
      (ast::isVariableDeclaration(node) &&
       (ast::getCombinedNodeFlags(node) & ast::NodeFlags::BlockScoped) == ast::NodeFlags::Const)) {
    ast::Symbol* s = checker_->getSymbolOfDeclaration(node);
    if (s == nullptr) {
      return false;
    }
    return isFreshLiteralType(checker_->getTypeOfSymbol(s));
  }
  return false;
}

printer::SymbolAccessibilityResult EmitResolver::isSymbolAccessible(ast::Symbol* symbol,
                                                                    ast::Node* enclosingDeclaration,
                                                                    ast::SymbolFlags meaning,
                                                                    bool shouldComputeAliasToMarkVisible) {
  return checker_->isSymbolAccessible(symbol, enclosingDeclaration, meaning, shouldComputeAliasToMarkVisible);
}

ast::ModifierFlags EmitResolver::getEffectiveDeclarationFlags(ast::Node* node, ast::ModifierFlags flags) {
  return checker_->getEffectiveDeclarationFlags(node, flags);
}

bool EmitResolver::requiresAddingImplicitUndefined(ast::Node* node, ast::Symbol* symbol,
                                                   ast::Node* enclosingDeclaration) {
  return checker_->requiresAddingImplicitUndefined(node, symbol, enclosingDeclaration);
}

void EmitResolver::recordNotPorted(std::string_view fn) { checker_->recordNotPorted(fn); }

std::string EmitResolver::getElementAccessExpressionName(ast::Node* expression) {
  return checker_->tryGetElementAccessExpressionName(expression).value_or(std::string());
}

// Go referenceResolver.GetReferencedValueDeclaration. A name written as a string literal resolves where the literal
// is, as Go resolves the identifier it makes from it.
ast::Node* EmitResolver::getReferencedValueDeclaration(ast::Node* node) {
  ast::Symbol* symbol = ast::isIdentifier(node) ? checker_->getResolvedSymbolOrNil(node) : nullptr;
  if (symbol == nullptr) {
    symbol = checker_->resolveName(node, node->text(),
                                   ast::SymbolFlags::ExportValue | ast::SymbolFlags::Value | ast::SymbolFlags::Alias,
                                   nullptr /*nameNotFoundMessage*/, false /*isUse*/, false /*excludeGlobals*/);
  }
  if (symbol == nullptr) {
    return nullptr;
  }
  return checker_->getExportSymbolOfValueSymbolIfExported(symbol)->valueDeclaration();
}

ast::Node* EmitResolver::getReferencedMemberValueDeclaration(ast::Node* node) {
  // member references are `this.something` or `this[something]`, so should always simply have a resolved symbol
  ast::Symbol* s = checker_->getResolvedSymbolOrNil(node);
  if (s == nullptr && ast::nodeSymbol(node) != nullptr) {
    // might be a declaration instead of a ref, get the merged declaration symbol
    s = checker_->getMergedSymbol(ast::nodeSymbol(node));
  }
  if (s == nullptr) {
    return nullptr;
  }
  return checker_->getExportSymbolOfValueSymbolIfExported(s)->valueDeclaration();
}

std::vector<ast::Node*> EmitResolver::createTypeOfDeclaration(ast::Node* declaration, ast::Node* enclosingDeclaration) {
  checker_->serializationAliasesToMakeVisible_.clear();
  checker_->serializationLengthEstimate_ = 0;
  checker_->serializationCosts_.clear();
  checker_->serializationActive_.clear();
  if (!checker_->typeOfDeclarationSerializesSilently(declaration, enclosingDeclaration)) {
    recordNotPorted("createTypeOfDeclaration");
  }
  return std::move(checker_->serializationAliasesToMakeVisible_);
}

std::vector<ast::Node*> EmitResolver::createReturnTypeOfSignatureDeclaration(ast::Node* signatureDeclaration,
                                                                             ast::Node* enclosingDeclaration) {
  checker_->serializationAliasesToMakeVisible_.clear();
  checker_->serializationLengthEstimate_ = 0;
  checker_->serializationCosts_.clear();
  checker_->serializationActive_.clear();
  if (!checker_->returnTypeOfSignatureSerializesSilently(signatureDeclaration, enclosingDeclaration)) {
    recordNotPorted("createReturnTypeOfSignatureDeclaration");
  }
  return std::move(checker_->serializationAliasesToMakeVisible_);
}

// Go CreateTypeOfExpression: the builder writes the widened type of an expression, such as a class's extends
// expression.
std::vector<ast::Node*> EmitResolver::createTypeOfExpression(ast::Node* expression, ast::Node* enclosingDeclaration) {
  Checker& c = *checker_;
  c.serializationAliasesToMakeVisible_.clear();
  c.serializationLengthEstimate_ = 0;
  c.serializationCosts_.clear();
  c.serializationActive_.clear();
  ankerl::unordered_dense::set<Type*> visited;
  if (!c.typeSerializesSilently(c.getWidenedType(c.getRegularTypeOfExpression(expression)), enclosingDeclaration,
                                visited)) {
    recordNotPorted("createTypeOfExpression");
  }
  return std::move(c.serializationAliasesToMakeVisible_);
}

// Go CreateLateBoundIndexSignatures: the index signatures a class's late-bound members imply, which the builder
// writes. A component member whose computed name is an accessible entity name is written as a property instead.
std::vector<ast::Node*> EmitResolver::createLateBoundIndexSignatures(ast::Node* container,
                                                                     ast::Node* enclosingDeclaration) {
  Checker& c = *checker_;
  c.serializationAliasesToMakeVisible_.clear();
  c.serializationLengthEstimate_ = 0;
  c.serializationCosts_.clear();
  ast::Symbol* sym = ast::nodeSymbol(container);
  std::vector<IndexInfo*> staticInfos;
  for (IndexInfo* info : c.getIndexInfosOfType(c.getTypeOfSymbol(sym))) {
    staticInfos.push_back(info);
  }
  std::vector<IndexInfo*> instanceInfos;
  if (ast::Symbol* instanceIndexSymbol = c.getIndexSymbol(sym); instanceIndexSymbol != nullptr) {
    std::vector<ast::Symbol*> siblingSymbols;
    if (ast::SymbolTable* members = c.getMembersOfSymbol(sym); members != nullptr) {
      for (size_t i = 0; i < members->size(); ++i) {
        siblingSymbols.push_back(members->symbolAt(i));
      }
    }
    for (IndexInfo* info : c.getIndexInfosOfIndexSymbol(instanceIndexSymbol, siblingSymbols)) {
      instanceInfos.push_back(info);
    }
  }
  bool silent = true;
  for (const std::vector<IndexInfo*>* infoList : {&staticInfos, &instanceInfos}) {
    for (IndexInfo* info : *infoList) {
      if (info->declaration != nullptr || info == c.anyBaseTypeIndexInfo_) {
        continue;
      }
      if (!info->components.empty()) {
        bool allComponentComputedNamesSerializable =
            enclosingDeclaration != nullptr && std::ranges::all_of(info->components, [&](ast::Node* comp) {
              return comp->name() != nullptr && ast::isComputedPropertyName(comp->name()) &&
                     ast::isEntityNameExpression(comp->name()->expression()) &&
                     c.isEntityNameVisible(comp->name()->expression(), enclosingDeclaration, false).accessibility ==
                         printer::SymbolAccessibility::Accessible;
            });
        if (allComponentComputedNamesSerializable) {
          for (ast::Node* comp : info->components) {
            if (c.hasLateBindableName(comp)) {
              continue;  // preserved via other means
            }
            ast::Node* firstIdentifier = ast::getFirstIdentifier(comp->name()->expression());
            ast::Symbol* name = c.resolveName(
                firstIdentifier, firstIdentifier->text(), ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue,
                nullptr /*nameNotFoundMessage*/, true /*isUse*/, false /*excludeGlobals*/);
            if (name != nullptr && !c.symbolNamesSilently(name, enclosingDeclaration, ast::SymbolFlags::Value)) {
              silent = false;
            }
            ankerl::unordered_dense::set<Type*> visited;
            if (!c.typeSerializesSilently(c.getTypeOfSymbol(ast::nodeSymbol(comp)), enclosingDeclaration, visited)) {
              silent = false;
            }
          }
          continue;
        }
      }
      ankerl::unordered_dense::set<Type*> visited;
      if (!c.typeSerializesSilently(info->keyType, enclosingDeclaration, visited) ||
          !c.typeSerializesSilently(info->valueType, enclosingDeclaration, visited)) {
        silent = false;
      }
    }
  }
  if (!silent) {
    recordNotPorted("declarations:createLateBoundIndexSignatures");
  }
  return std::move(c.serializationAliasesToMakeVisible_);
}

// Go CreateLiteralConstValue: a literal const declaration is written with its value; an enum member value is
// written by name, which the tracker checks.
std::vector<ast::Node*> EmitResolver::createLiteralConstValue(ast::Node* node) {
  Checker& c = *checker_;
  c.serializationAliasesToMakeVisible_.clear();
  Type* t = c.getTypeOfSymbol(c.getSymbolOfDeclaration(node));
  if (t != nullptr && core::hasFlag(t->flags, TypeFlags::EnumLike) &&
      (t->symbol == nullptr || !c.symbolNamesSilently(t->symbol, node, ast::SymbolFlags::Value))) {
    recordNotPorted("declarations:createLiteralConstValue");
  }
  return std::move(c.serializationAliasesToMakeVisible_);
}

// IsThisPropertyAssignmentDeclarationRedundant reports whether a JS `this.<name> = ...` expando assignment should be
// omitted from declaration emit because the member it would synthesize is already provided by an `extends` base type.
bool EmitResolver::isThisPropertyAssignmentDeclarationRedundant(ast::Node* node) {
  if (node == nullptr) {
    return false;
  }
  ast::Symbol* s = checker_->getSymbolOfDeclaration(node);
  if (s == nullptr || s->parent() == nullptr) {
    return false;
  }
  Type* parentType = checker_->getDeclaredTypeOfSymbol(s->parent());
  if (parentType == nullptr) {
    return false;
  }
  for (Type* base : checker_->getBaseTypes(parentType)) {
    ast::Symbol* baseProp = checker_->getPropertyOfType(base, s->name());
    if (baseProp == nullptr) {
      continue;
    }
    if (core::hasFlag(baseProp->flags(),
                      ast::SymbolFlags::Accessor | ast::SymbolFlags::Method | ast::SymbolFlags::Function)) {
      return true;
    }
    if (checker_->isReadonlySymbol(baseProp) == checker_->isReadonlySymbol(s) &&
        core::hasFlag(s->flags(), ast::SymbolFlags::Optional) ==
            core::hasFlag(baseProp->flags(), ast::SymbolFlags::Optional) &&
        checker_->isTypeIdenticalTo(checker_->getTypeOfSymbol(s), checker_->getTypeOfSymbol(baseProp))) {
      return true;
    }
  }
  return false;
}

// The checks behind createTypeOfDeclaration and createReturnTypeOfSignatureDeclaration. Go serializes the type with
// the node builder, which reports through the symbol tracker each symbol it names and each type it cannot write.
// These walk every type and symbol the builder could reach and accept the type only when each symbol is accessible
// from enclosingDeclaration without an alias whose late painting could itself report, and nothing the builder
// reports on (this types, unique symbols, class expressions, cyclic or very large anonymous types, mapped and
// conditional types, typeof queries it would copy) is involved. A type they cannot accept is recorded unported.
namespace {

constexpr size_t kMaxSerializationWalk = 400;
// Go reports TS7056 when a declaration's type takes more than a million characters to write. The walk gives up
// well before that, counting members, so it never accepts a type the builder would refuse.
constexpr size_t kMaxSerializationLength = 100000;

bool isPrimitiveLiteralValue(ast::Node* node, bool includeBigInt) {
  switch (node->kind) {
    case ast::Kind::TrueKeyword:
    case ast::Kind::FalseKeyword:
    case ast::Kind::NumericLiteral:
    case ast::Kind::StringLiteral:
    case ast::Kind::NoSubstitutionTemplateLiteral:
      return true;
    case ast::Kind::BigIntLiteral:
      return includeBigInt;
    case ast::Kind::PrefixUnaryExpression: {
      auto* prefix = node->asPrefixUnaryExpression();
      if (prefix->operator_ == ast::Kind::MinusToken) {
        return ast::isNumericLiteral(prefix->operand) || (includeBigInt && ast::isBigIntLiteral(prefix->operand));
      }
      if (prefix->operator_ == ast::Kind::PlusToken) {
        return ast::isNumericLiteral(prefix->operand);
      }
      return false;
    }
    default:
      return false;
  }
}

// Go pseudochecker isConstContextPropagatingKind and IsInConstContext.
bool isConstContextPropagatingKind(ast::Kind kind) {
  switch (kind) {
    case ast::Kind::ArrayLiteralExpression:
    case ast::Kind::ObjectLiteralExpression:
    case ast::Kind::ParenthesizedExpression:
    case ast::Kind::SpreadElement:
    case ast::Kind::PropertyAssignment:
    case ast::Kind::ShorthandPropertyAssignment:
    case ast::Kind::TemplateSpan:
    case ast::Kind::PrefixUnaryExpression:
      return true;
    default:
      return false;
  }
}

bool isInPseudoConstContext(ast::Node* node) {
  ast::Node* maybeAssertion = ast::findAncestor(node->parent, [](ast::Node* n) {
    return ast::isAssertionExpression(n) || !isConstContextPropagatingKind(n->kind);
  });
  return maybeAssertion != nullptr && ast::isConstAssertion(maybeAssertion);
}

// Go pseudochecker isContextuallyTyped: calls and annotated ancestors make local inference unreliable.
bool isPseudoContextuallyTyped(ast::Node* node) {
  return ast::findAncestor(node->parent, [](ast::Node* n) {
           if (ast::isCallExpression(n) || ast::isSatisfiesExpression(n)) {
             return true;
           }
           bool isVariableParameterOrProperty = ast::isVariableDeclaration(n) || ast::isParameterDeclaration(n) ||
                                                ast::isPropertySignatureDeclaration(n) || ast::isPropertyDeclaration(n);
           if ((isVariableParameterOrProperty || ast::isAssertionExpression(n)) && n->type() != nullptr &&
               !ast::isConstAssertion(n)) {
             return true;
           }
           return ast::isJsxElement(n) || ast::isJsxExpression(n);
         }) != nullptr;
}

}  // namespace

// Go's trackExistingEntityName: the builder copies a name when it means the same symbol where the copy is written and
// that symbol is accessible there, tracking the symbol so its aliases are painted. Otherwise it writes the symbol it
// resolves where the name was written (serializeTypeName), or, when that is inaccessible too, gives up copying the
// node and serializes its type, which the type walk checks.
Checker::CopiedName Checker::copyEntityName(ast::Node* typeNode, ast::Node* enclosingDeclaration,
                                            std::vector<ast::Node*>& aliases) {
  bool isTypeOf = ast::isTypeQueryNode(typeNode);
  ast::Node* node = isTypeOf ? typeNode->asTypeQueryNode()->exprName : typeNode->asTypeReferenceNode()->typeName;
  ast::Node* leftmost = ast::getFirstIdentifier(node);
  ast::SymbolFlags meaning = getMeaningOfEntityNameReference(node);
  if (ast::isThisIdentifier(leftmost)) {
    ast::Symbol* sym = getSymbolOfDeclaration(ast::getThisContainer(leftmost, false, false));
    return sym != nullptr && isSymbolAccessible(sym, leftmost, meaning, false).accessibility ==
                                 printer::SymbolAccessibility::Accessible
               ? CopiedName::Reused
               : CopiedName::Unknown;
  }
  bool introducesError = false;
  ast::Symbol* sym = resolveEntityName(leftmost, meaning, true /*ignoreErrors*/, true /*dontResolveAlias*/, nullptr);
  if (enclosingDeclaration != nullptr &&
      !(sym != nullptr && core::hasFlag(sym->flags(), ast::SymbolFlags::TypeParameter))) {
    sym = getExportSymbolOfValueSymbolIfExported(sym);
    ast::Symbol* symAtLocation =
        resolveEntityName(leftmost, meaning, true /*ignoreErrors*/, true /*dontResolveAlias*/, enclosingDeclaration);
    if (symAtLocation == unknownSymbol_ || (symAtLocation == nullptr && sym != nullptr) ||
        (symAtLocation != nullptr && sym != nullptr &&
         getSymbolIfSameReference(getExportSymbolOfValueSymbolIfExported(symAtLocation), sym) == nullptr)) {
      introducesError = true;
    } else {
      sym = symAtLocation;
    }
  }
  if (!introducesError && sym != nullptr) {
    if (core::hasFlag(sym->flags(), ast::SymbolFlags::FunctionScopedVariable) && sym->valueDeclaration() != nullptr &&
        ast::isPartOfParameterDeclaration(sym->valueDeclaration())) {
      return CopiedName::Reused;
    }
    if (core::hasFlag(sym->flags(), ast::SymbolFlags::TypeParameter)) {
      return CopiedName::Reused;
    }
    printer::SymbolAccessibilityResult result = isSymbolAccessible(sym, enclosingDeclaration, meaning, true);
    if (result.accessibility == printer::SymbolAccessibility::Accessible) {
      aliases.insert(aliases.end(), result.aliasesToMakeVisible.begin(), result.aliasesToMakeVisible.end());
      return CopiedName::Reused;
    }
    introducesError = true;
  }
  if (!introducesError) {
    return CopiedName::Reused;
  }
  // Go serializeTypeName.
  ast::SymbolFlags nameMeaning = isTypeOf ? ast::SymbolFlags::Value : ast::SymbolFlags::Type;
  ast::Symbol* symbol = resolveEntityName(node, nameMeaning, true /*ignoreErrors*/, false /*dontResolveAlias*/, node);
  if (symbol == nullptr || isSymbolAccessible(symbol, enclosingDeclaration, nameMeaning, false).accessibility !=
                               printer::SymbolAccessibility::Accessible) {
    return CopiedName::Fallback;
  }
  ast::Symbol* resolvedSymbol = core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias) ? resolveAlias(symbol) : symbol;
  return symbolNamesSilently(resolvedSymbol, enclosingDeclaration, nameMeaning) ? CopiedName::Reused
                                                                                : CopiedName::Unknown;
}

bool Checker::typeSyntaxSerializesSilently(ast::Node* node, ast::Node* enclosingDeclaration) {
  std::vector<ast::Node*> aliases;
  CopiedName outcome = CopiedName::Reused;
  std::function<bool(ast::Node*)> visit = [&](ast::Node* n) -> bool {
    switch (n->kind) {
      case ast::Kind::TypeQuery:
      case ast::Kind::TypeReference:
        switch (copyEntityName(n, enclosingDeclaration, aliases)) {
          case CopiedName::Reused:
            break;
          case CopiedName::Fallback:
            // Go's copier recovers at the type node that failed: it serializes that node's type, which the type
            // walk checks, and keeps what its siblings tracked.
            return false;
          case CopiedName::Unknown:
            outcome = CopiedName::Unknown;
            return true;
        }
        break;
      case ast::Kind::ImportType:
      case ast::Kind::ThisType:
        outcome = CopiedName::Unknown;
        return true;
      default:
        break;
    }
    return n->forEachChild(visit);
  };
  visit(node);
  if (outcome == CopiedName::Unknown) {
    return false;
  }
  for (ast::Node* alias : aliases) {
    if (std::ranges::find(serializationAliasesToMakeVisible_, alias) == serializationAliasesToMakeVisible_.end()) {
      serializationAliasesToMakeVisible_.push_back(alias);
    }
  }
  return true;
}

// The functions below follow Go's pseudochecker, which decides the syntax the declaration builder copies into an
// inferred type: assertion types, function expression signatures, and the members of object and const array
// literals. The rest of an expression is implementation, and its syntax never reaches the declaration file.

bool Checker::expressionSyntaxSerializesSilently(ast::Node* node, ast::Node* enclosingDeclaration) {
  switch (node->kind) {
    case ast::Kind::ParenthesizedExpression:
      return expressionSyntaxSerializesSilently(node->expression(), enclosingDeclaration);
    case ast::Kind::ArrowFunction:
    case ast::Kind::FunctionExpression:
      return functionSyntaxSerializesSilently(node, enclosingDeclaration);
    case ast::Kind::TypeAssertionExpression:
    case ast::Kind::AsExpression:
      if (ast::isConstTypeReference(node->type())) {
        return expressionSyntaxSerializesSilently(node->expression(), enclosingDeclaration);
      }
      return typeSyntaxSerializesSilently(node->type(), enclosingDeclaration);
    case ast::Kind::ArrayLiteralExpression: {
      if (!isInPseudoConstContext(node)) {
        return true;
      }
      std::span<ast::Node* const> elements = node->elements();
      if (std::ranges::any_of(elements, [](ast::Node* e) { return ast::isSpreadElement(e); })) {
        return true;
      }
      return std::ranges::all_of(
          elements, [&](ast::Node* e) { return expressionSyntaxSerializesSilently(e, enclosingDeclaration); });
    }
    case ast::Kind::ObjectLiteralExpression: {
      std::span<ast::Node* const> properties = node->properties();
      bool inferred = std::ranges::any_of(properties, [](ast::Node* e) {
        if (core::hasFlag(e->flags, ast::NodeFlags::ThisNodeHasError) || ast::isShorthandPropertyAssignment(e) ||
            ast::isSpreadAssignment(e)) {
          return true;
        }
        ast::Node* name = e->name();
        return core::hasFlag(name->flags, ast::NodeFlags::ThisNodeHasError) || ast::isPrivateIdentifier(name) ||
               (ast::isComputedPropertyName(name) && !isPrimitiveLiteralValue(name->expression(), false));
      });
      if (inferred) {
        return true;
      }
      for (ast::Node* e : properties) {
        switch (e->kind) {
          case ast::Kind::MethodDeclaration:
            if (!functionSyntaxSerializesSilently(e, enclosingDeclaration)) {
              return false;
            }
            break;
          case ast::Kind::PropertyAssignment:
            if (!expressionSyntaxSerializesSilently(e->initializer(), enclosingDeclaration)) {
              return false;
            }
            break;
          case ast::Kind::GetAccessor:
          case ast::Kind::SetAccessor: {
            ast::Node* typeNode = ast::isGetAccessorDeclaration(e) ? e->type()
                                  : e->parameters().empty()        ? nullptr
                                                                   : e->parameters()[0]->type();
            if (typeNode != nullptr && !typeSyntaxSerializesSilently(typeNode, enclosingDeclaration)) {
              return false;
            }
            break;
          }
          default:
            break;
        }
      }
      return true;
    }
    default:
      return true;
  }
}

bool Checker::functionSyntaxSerializesSilently(ast::Node* fn, ast::Node* enclosingDeclaration, Signature* signature) {
  // The builder copies an annotation of an instantiated signature only while it still describes the instantiated
  // type (Go pseudoTypeEquivalentToType). The walk does not model that comparison, so an instantiated signature
  // whose annotations name anything is left to the builder.
  if (signature != nullptr && signature->mapper != nullptr) {
    return !typeSyntaxNamesAnything(fn);
  }
  if (ast::Node* fullSignature = fn->functionLikeData()->fullSignature; fullSignature != nullptr) {
    return typeSyntaxSerializesSilently(fullSignature, enclosingDeclaration);
  }
  for (ast::Node* tp : fn->typeParameters()) {
    if (!typeSyntaxSerializesSilently(tp, enclosingDeclaration)) {
      return false;
    }
  }
  for (ast::Node* param : fn->parameters()) {
    if (param->type() != nullptr) {
      if (!typeSyntaxSerializesSilently(param->type(), enclosingDeclaration)) {
        return false;
      }
    } else if (param->initializer() != nullptr && ast::isIdentifier(param->name()) &&
               !isPseudoContextuallyTyped(param) &&
               !expressionSyntaxSerializesSilently(param->initializer(), enclosingDeclaration)) {
      return false;
    }
  }
  return returnSyntaxSerializesSilently(fn, enclosingDeclaration);
}

// Whether any syntax of a declaration the builder could copy (annotations, parameter initializers, returned
// expressions) names something the builder could have to paint or report: names of type parameters and of default
// library declarations never need either.
bool Checker::typeSyntaxNamesAnything(ast::Node* declaration) {
  std::function<bool(ast::Node*)> names = [&](ast::Node* n) -> bool {
    if (ast::isImportTypeNode(n) || ast::isThisTypeNode(n)) {
      return true;
    }
    if (ast::isTypeQueryNode(n) || ast::isTypeReferenceNode(n)) {
      ast::Node* name = ast::isTypeQueryNode(n) ? n->asTypeQueryNode()->exprName : n->asTypeReferenceNode()->typeName;
      ast::Node* leftmost = ast::getFirstIdentifier(name);
      ast::Symbol* symbol = ast::isThisIdentifier(leftmost)
                                ? nullptr
                                : resolveEntityName(leftmost, getMeaningOfEntityNameReference(name),
                                                    true /*ignoreErrors*/, true /*dontResolveAlias*/, nullptr);
      bool harmless =
          symbol != nullptr &&
          (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeParameter) ||
           (!symbol->declarations().empty() && std::ranges::all_of(symbol->declarations(), [&](ast::Node* d) {
             return program_.isSourceFileDefaultLibrary(ast::getSourceFileOfNode(d)->parseOptions.pathKey);
           })));
      if (!harmless) {
        return true;
      }
    }
    return n->forEachChild(names);
  };
  // A function's copyable syntax also includes its parameter initializers and returned expressions, so all of it is
  // considered.
  return names(declaration);
}

bool Checker::returnSyntaxSerializesSilently(ast::Node* fn, ast::Node* enclosingDeclaration) {
  if (fn->type() != nullptr) {
    return typeSyntaxSerializesSilently(fn->type(), enclosingDeclaration);
  }
  bool isValueSignatureDeclaration = ast::isFunctionExpression(fn) || ast::isArrowFunction(fn) ||
                                     ast::isMethodDeclaration(fn) || ast::isAccessor(fn) ||
                                     ast::isFunctionDeclaration(fn) || ast::isConstructorDeclaration(fn);
  ast::Node* body = fn->body();
  if (!isValueSignatureDeclaration || body == nullptr ||
      core::hasFlag(ast::getFunctionFlags(fn), ast::FunctionFlags::AsyncGenerator)) {
    return true;
  }
  // Only a function with a single top-level return statement has its returned expression's syntax copied.
  ast::Node* candidate = nullptr;
  if (ast::isBlock(body)) {
    ast::forEachReturnStatement(body, [&](ast::Node* stmt) {
      if (stmt->parent != body || candidate != nullptr) {
        candidate = nullptr;
        return true;
      }
      candidate = stmt->expression();
      return candidate == nullptr;
    });
  } else {
    candidate = body;
  }
  if (candidate == nullptr) {
    return true;
  }
  if (isPseudoContextuallyTyped(candidate)) {
    if (ast::isAssertionExpression(candidate) && !ast::isSatisfiesExpression(candidate) &&
        !ast::isConstTypeReference(candidate->type())) {
      return typeSyntaxSerializesSilently(candidate->type(), enclosingDeclaration);
    }
    return true;
  }
  return expressionSyntaxSerializesSilently(candidate, enclosingDeclaration);
}

bool Checker::symbolNamesSilently(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning) {
  // The written name counts toward the length estimate at every occurrence, with every container that may qualify
  // it (an over-estimate when the name is written unqualified).
  for (ast::Symbol* s = symbol; s != nullptr; s = s->parent()) {
    serializationLengthEstimate_ += s->name().size() + 1;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeParameter)) {
    return true;
  }
  // The builder names the symbols of the type it writes, so the tracker paints their aliases late, as Go's does.
  printer::SymbolAccessibilityResult result = isSymbolAccessible(symbol, enclosingDeclaration, meaning, true);
  if (result.accessibility != printer::SymbolAccessibility::Accessible) {
    return false;
  }
  for (ast::Node* alias : result.aliasesToMakeVisible) {
    if (std::ranges::find(serializationAliasesToMakeVisible_, alias) == serializationAliasesToMakeVisible_.end()) {
      serializationAliasesToMakeVisible_.push_back(alias);
    }
  }
  // A symbol reached only through a module the file does not import is written as an import type, whose module
  // specifier the builder may report as not portable.
  return symbolNameableWithoutImportType(symbol, enclosingDeclaration, meaning, 0);
}

bool Checker::symbolNameableWithoutImportType(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                              ast::SymbolFlags meaning, int depth) {
  if (depth > 8) {
    return false;
  }
  // The accessible chain may run through import aliases, whose spelling is what the builder writes.
  if (auto chain = getAccessibleSymbolChain(symbol, enclosingDeclaration, meaning, false); !chain.empty()) {
    for (ast::Symbol* s : chain) {
      serializationLengthEstimate_ += s->name().size() + 1;
    }
    return true;
  }
  ast::SymbolFlags leftMeaning =
      meaning == ast::SymbolFlags::Value ? ast::SymbolFlags::Value : ast::SymbolFlags::Namespace;
  for (ast::Symbol* container : getContainersOfSymbol(symbol, enclosingDeclaration, meaning)) {
    bool isModule = std::ranges::any_of(container->declarations(), [](ast::Node* d) {
      return ast::isModuleWithStringLiteralName(d) ||
             (d->kind == ast::Kind::SourceFile && ast::isExternalOrCommonJSModule(d->asSourceFile()));
    });
    if (isModule) {
      // The builder writes an import type. Its specifier is portable for a module of this program outside
      // node_modules, and for an ambient module, whose name is the specifier.
      bool portable = std::ranges::all_of(container->declarations(), [this](ast::Node* d) {
        if (ast::isModuleWithStringLiteralName(d)) {
          return true;
        }
        if (!ast::isSourceFile(d)) {
          return false;
        }
        auto* file = d->asSourceFile();
        return !program_.isSourceFileFromExternalLibrary(file) &&
               file->parseOptions.fileName.asString().find("/node_modules/") == std::string::npos;
      });
      if (portable) {
        return true;
      }
      continue;
    }
    if (symbolNameableWithoutImportType(container, enclosingDeclaration, leftMeaning, depth + 1)) {
      return true;
    }
  }
  return false;
}

// A type written again is written in full again, so each type's share of the length estimate is remembered and
// charged at every later occurrence.
bool Checker::typeSerializesSilently(Type* t, ast::Node* enclosingDeclaration,
                                     ankerl::unordered_dense::set<Type*>& visited) {
  if (t == nullptr) {
    return true;
  }
  bool first = !visited.contains(t);
  if (!first) {
    if (auto it = serializationCosts_.find(t); it != serializationCosts_.end()) {
      serializationLengthEstimate_ += it->second;
      if (serializationLengthEstimate_ > kMaxSerializationLength) {
        return false;
      }
    }
  }
  size_t before = serializationLengthEstimate_;
  if (first) {
    serializationActive_.insert(t);
  }
  bool result = typeSerializesSilentlyWorker(t, enclosingDeclaration, visited) &&
                serializationLengthEstimate_ <= kMaxSerializationLength;
  if (first) {
    serializationActive_.erase(t);
    serializationCosts_[t] = serializationLengthEstimate_ - before;
  }
  return result;
}

bool Checker::typeSerializesSilentlyWorker(Type* t, ast::Node* enclosingDeclaration,
                                           ankerl::unordered_dense::set<Type*>& visited) {
  // Every visit is charged, so repeated output (a long tuple of one element type) counts too, and so is the text
  // of a string, bigint or template literal type. A number literal prints in at most a few dozen characters, which
  // the per-visit charge covers.
  serializationLengthEstimate_ += 4;
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
    if (const auto* text = std::get_if<std::string_view>(&t->asLiteralType()->value)) {
      serializationLengthEstimate_ += text->size();
    }
  } else if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral)) {
    if (const auto* value = std::get_if<BigIntValue>(&t->asLiteralType()->value)) {
      serializationLengthEstimate_ += value->base10Value.size() + 2;  // sign and `n` suffix
    }
  } else if (core::hasFlag(t->flags, TypeFlags::TemplateLiteral)) {
    for (std::string_view text : t->asTemplateLiteralType()->texts) {
      serializationLengthEstimate_ += text.size();
    }
  }
  if (visited.size() > kMaxSerializationWalk || serializationLengthEstimate_ > kMaxSerializationLength) {
    return false;
  }
  if (!visited.insert(t).second) {
    // A type met again may print as a reference to itself; an anonymous one is expanded, and so is cyclic. A
    // mapped type is expanded too, but only one met again inside its own expansion is cyclic.
    return !(core::hasFlag(t->flags, TypeFlags::Object) &&
             (core::hasFlag(t->objectFlags, ObjectFlags::Anonymous) ||
              (core::hasFlag(t->objectFlags, ObjectFlags::Mapped) && serializationActive_.contains(t))));
  }
  if (t->alias != nullptr) {
    if (!symbolNamesSilently(t->alias->symbol, enclosingDeclaration, ast::SymbolFlags::Type)) {
      return false;
    }
    for (Type* arg : t->alias->typeArguments) {
      if (!typeSerializesSilently(arg, enclosingDeclaration, visited)) {
        return false;
      }
    }
    // The builder writes a reference to the accessible alias and does not expand what it names.
    return true;
  }
  TypeFlags flags = t->flags;
  if (core::hasFlag(flags, TypeFlags::UniqueESSymbol)) {
    // Go typeToTypeNode: `unique symbol` for the declaration's own symbol, otherwise `typeof s` when s is
    // accessible; an inaccessible unique symbol is reported.
    if (allowUniqueESSymbolType_) {
      return true;
    }
    return t->symbol != nullptr && isValueSymbolAccessible(t->symbol, enclosingDeclaration) &&
           symbolNamesSilently(t->symbol, enclosingDeclaration, ast::SymbolFlags::Value);
  }
  if (core::hasFlag(flags, TypeFlags::EnumLiteral) || core::hasFlag(flags, TypeFlags::Enum)) {
    if (t->symbol == nullptr) {
      return false;
    }
    ast::Symbol* enumSymbol =
        core::hasFlag(t->symbol->flags(), ast::SymbolFlags::EnumMember) ? t->symbol->parent() : t->symbol;
    if (enumSymbol == nullptr || !symbolNamesSilently(enumSymbol, enclosingDeclaration, ast::SymbolFlags::Value) ||
        !symbolNamesSilently(enumSymbol, enclosingDeclaration, ast::SymbolFlags::Type)) {
      return false;
    }
    if (core::hasFlag(flags, TypeFlags::Union)) {
      for (Type* member : t->types()) {
        if (!typeSerializesSilently(member, enclosingDeclaration, visited)) {
          return false;
        }
      }
    }
    return true;
  }
  if (core::hasFlag(flags, TypeFlags::Any | TypeFlags::Unknown | TypeFlags::String | TypeFlags::Number |
                               TypeFlags::BigInt | TypeFlags::Boolean | TypeFlags::ESSymbol | TypeFlags::Void |
                               TypeFlags::Undefined | TypeFlags::Null | TypeFlags::Never | TypeFlags::NonPrimitive |
                               TypeFlags::StringLiteral | TypeFlags::NumberLiteral | TypeFlags::BigIntLiteral |
                               TypeFlags::BooleanLiteral)) {
    return true;
  }
  if (core::hasFlag(flags, TypeFlags::TypeParameter)) {
    if (t->symbol != nullptr) {
      serializationLengthEstimate_ += t->symbol->name().size();
    }
    // The builder reports a `this` type it cannot name.
    return !isThisTypeParameter(t);
  }
  if (core::hasFlag(flags, TypeFlags::UnionOrIntersection)) {
    if (core::hasFlag(flags, TypeFlags::Union) && t->asUnionType()->origin != nullptr &&
        !typeSerializesSilently(t->asUnionType()->origin, enclosingDeclaration, visited)) {
      return false;
    }
    for (Type* member : t->types()) {
      serializationLengthEstimate_ += 3;
      if (!typeSerializesSilently(member, enclosingDeclaration, visited)) {
        return false;
      }
    }
    return true;
  }
  if (core::hasFlag(flags, TypeFlags::Index)) {
    return typeSerializesSilently(t->asIndexType()->target, enclosingDeclaration, visited);
  }
  if (core::hasFlag(flags, TypeFlags::IndexedAccess)) {
    return typeSerializesSilently(t->asIndexedAccessType()->objectType, enclosingDeclaration, visited) &&
           typeSerializesSilently(t->asIndexedAccessType()->indexType, enclosingDeclaration, visited);
  }
  if (core::hasFlag(flags, TypeFlags::TemplateLiteral)) {
    for (Type* part : t->asTemplateLiteralType()->types) {
      if (!typeSerializesSilently(part, enclosingDeclaration, visited)) {
        return false;
      }
    }
    return true;
  }
  if (core::hasFlag(flags, TypeFlags::StringMapping)) {
    return t->symbol != nullptr && symbolNamesSilently(t->symbol, enclosingDeclaration, ast::SymbolFlags::Type) &&
           typeSerializesSilently(t->asStringMappingType()->target, enclosingDeclaration, visited);
  }
  if (!core::hasFlag(flags, TypeFlags::Object)) {
    // Conditional and substitution types, and anything else, are left to the node builder.
    return false;
  }
  ObjectFlags objectFlags = t->objectFlags;
  if (core::hasFlag(objectFlags, ObjectFlags::Reference)) {
    Type* target = t->target();
    if (!isArrayType(t) && !isTupleType(t)) {
      if (target->symbol == nullptr ||
          !symbolNamesSilently(target->symbol, enclosingDeclaration, ast::SymbolFlags::Type)) {
        return false;
      }
    }
    for (Type* arg : getTypeArguments(t)) {
      if (!typeSerializesSilently(arg, enclosingDeclaration, visited)) {
        return false;
      }
    }
    return true;
  }
  if (core::hasFlag(objectFlags, ObjectFlags::ClassOrInterface)) {
    return t->symbol != nullptr && symbolNamesSilently(t->symbol, enclosingDeclaration, ast::SymbolFlags::Type);
  }
  if (core::hasFlag(objectFlags, ObjectFlags::Mapped) && (isGenericMappedType(t) || t->asMappedType()->containsError)) {
    // The builder writes a generic mapped type from its parts, or copies its declaration; an instantiated
    // declaration may no longer describe it (see functionSyntaxSerializesSilently). It writes the members of any
    // other mapped type.
    if (Type* nameType = getNameTypeFromMappedType(t);
        nameType != nullptr && !typeSerializesSilently(nameType, enclosingDeclaration, visited)) {
      return false;
    }
    ast::Node* declaration = t->asMappedType()->declaration;
    bool declarationSilent =
        declaration == nullptr ||
        (t->asMappedType()->mapper != nullptr ? !typeSyntaxNamesAnything(declaration)
                                              : typeSyntaxSerializesSilently(declaration, enclosingDeclaration));
    return typeSerializesSilently(getConstraintTypeFromMappedType(t), enclosingDeclaration, visited) &&
           typeSerializesSilently(getTemplateTypeFromMappedType(t), enclosingDeclaration, visited) && declarationSilent;
  }
  if (!core::hasFlag(objectFlags, ObjectFlags::Anonymous | ObjectFlags::Mapped) ||
      core::hasFlag(objectFlags, ObjectFlags::InstantiationExpressionType)) {
    // Reverse mapped and evolving array types.
    return false;
  }
  ast::Symbol* symbol = t->symbol;
  if (symbol != nullptr) {
    if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class)) {
      // The static side of a class prints as `typeof C` when the class is accessible; otherwise, and for a class
      // expression, the class is written out and may report on its private members.
      if (symbol->valueDeclaration() == nullptr || ast::isClassExpression(symbol->valueDeclaration()) ||
          isSymbolAccessible(symbol, enclosingDeclaration, ast::SymbolFlags::Value, false).accessibility !=
              printer::SymbolAccessibility::Accessible) {
        return false;
      }
      return symbolNamesSilently(symbol, enclosingDeclaration, ast::SymbolFlags::Value);
    }
    if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Enum | ast::SymbolFlags::ValueModule)) {
      return symbolNamesSilently(symbol, enclosingDeclaration, ast::SymbolFlags::Value);
    }
    if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::Method)) {
      // Go shouldWriteTypeOfFunctionSymbol: a static method or a non-local function prints as `typeof f` when f is
      // accessible as a value, and is written out structurally otherwise.
      // `typeof C.name` can only be written when the member name is a valid identifier.
      bool isStaticMethodSymbol =
          core::hasFlag(symbol->flags(), ast::SymbolFlags::Method) &&
          scanner::isIdentifierText(symbol->name(), core::LanguageVariant::Standard) &&
          std::ranges::any_of(symbol->declarations(), [this](ast::Node* d) {
            return ast::isStatic(d) && !isLateBindableIndexSignature(ast::getNameOfDeclaration(d));
          });
      bool isNonLocalFunctionSymbol = false;
      ast::Symbol* typeofSymbol = symbol;
      if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Function)) {
        if (symbol->parent() != nullptr) {
          isNonLocalFunctionSymbol = true;
        } else {
          for (ast::Node* d : symbol->declarations()) {
            ast::Node* p = d->parent;
            if (p->kind == ast::Kind::SourceFile || p->kind == ast::Kind::ModuleBlock) {
              isNonLocalFunctionSymbol = true;
              break;
            }
            if (ast::isFunctionExpressionOrArrowFunction(d) && ast::isVariableDeclaration(p) &&
                ast::isVariableDeclarationList(p->parent) && ast::isVariableStatement(p->parent->parent) &&
                p->parent->parent->parent != nullptr &&
                (p->parent->parent->parent->kind == ast::Kind::SourceFile ||
                 p->parent->parent->parent->kind == ast::Kind::ModuleBlock)) {
              isNonLocalFunctionSymbol = true;
              if (symbol->valueDeclaration() != nullptr && symbol->valueDeclaration()->parent != nullptr &&
                  symbol->valueDeclaration()->parent != enclosingDeclaration) {
                typeofSymbol = getMergedSymbol(ast::nodeSymbol(symbol->valueDeclaration()->parent));
              }
              break;
            }
          }
        }
      }
      if ((isStaticMethodSymbol || isNonLocalFunctionSymbol) && typeofSymbol != nullptr &&
          isValueSymbolAccessible(typeofSymbol, enclosingDeclaration)) {
        return symbolNamesSilently(typeofSymbol, enclosingDeclaration, ast::SymbolFlags::Value);
      }
    }
  }
  StructuredType* resolved = resolveStructuredTypeMembers(t);
  for (ast::Symbol* prop : getPropertiesOfType(t)) {
    serializationLengthEstimate_ += prop->name().size() + 4;
    if (isLateBoundName(prop->name()) && !lateBoundNameSerializesSilently(prop, enclosingDeclaration)) {
      return false;
    }
    for (ast::Node* d : prop->declarations()) {
      // An accessor's annotation is its getter's return type or its setter's parameter type.
      if (ast::Node* typeNode = ast::isAccessor(d) ? getAnnotatedAccessorTypeNode(d) : d->type(); typeNode != nullptr) {
        // An instantiated member's annotation may no longer describe its type (see functionSyntaxSerializesSilently).
        if (core::hasFlag(prop->checkFlags(), ast::CheckFlags::Instantiated | ast::CheckFlags::Mapped)
                ? typeSyntaxNamesAnything(d)
                : !typeSyntaxSerializesSilently(typeNode, enclosingDeclaration)) {
          return false;
        }
      } else if ((ast::isPropertyAssignment(d) || ast::isPropertyDeclaration(d)) && d->initializer() != nullptr) {
        // The builder may copy type syntax from an unannotated member's initializer, as for a variable. It copies
        // an instantiated member's initializer only while the instantiation leaves the member's type unchanged.
        bool copied = !core::hasFlag(prop->checkFlags(), ast::CheckFlags::Instantiated | ast::CheckFlags::Mapped);
        if (!copied) {
          ast::Symbol* declared = getSymbolOfDeclaration(d);
          copied = declared != nullptr && getTypeOfSymbol(declared) == getTypeOfSymbol(prop);
        }
        if (copied && !expressionSyntaxSerializesSilently(d->initializer(), enclosingDeclaration)) {
          return false;
        }
      }
      if (ast::hasSyntacticModifier(d, ast::ModifierFlags::Private | ast::ModifierFlags::Protected) ||
          (d->name() != nullptr && ast::isPrivateIdentifier(d->name()))) {
        return false;
      }
    }
    if (!typeSerializesSilently(getTypeOfSymbol(prop), enclosingDeclaration, visited)) {
      return false;
    }
    // A setter whose type differs from its getter's is written separately.
    if (Type* writeType = getWriteTypeOfSymbol(prop);
        writeType != getTypeOfSymbol(prop) && !typeSerializesSilently(writeType, enclosingDeclaration, visited)) {
      return false;
    }
  }
  for (SignatureKind kind : {SignatureKind::Call, SignatureKind::Construct}) {
    for (Signature* sig : getSignaturesOfType(t, kind)) {
      if (!signatureSerializesSilently(sig, enclosingDeclaration, visited)) {
        return false;
      }
    }
  }
  for (IndexInfo* info : resolved->getIndexInfos()) {
    if (!typeSerializesSilently(info->keyType, enclosingDeclaration, visited) ||
        !typeSerializesSilently(info->valueType, enclosingDeclaration, visited)) {
      return false;
    }
  }
  return true;
}

// Go addPropertyToElementList: a late-bound property is written `[s]`, after the builder tracks the first name of its
// computed key where the type is written. A late-bound property without a declaration cannot be written.
bool Checker::lateBoundNameSerializesSilently(ast::Symbol* prop, ast::Node* enclosingDeclaration) {
  if (prop->declarations().empty()) {
    return false;
  }
  ast::Node* decl = prop->declarations()[0];
  if (!hasLateBindableName(decl)) {
    return true;
  }
  ast::Node* accessExpression = nullptr;
  if (ast::isBinaryExpression(decl)) {
    ast::Node* name = ast::getNameOfDeclaration(decl);
    if (name != nullptr && ast::isElementAccessExpression(name) &&
        ast::isPropertyAccessEntityNameExpression(name->asElementAccessExpression()->argumentExpression,
                                                  false /*allowJS*/)) {
      accessExpression = name->asElementAccessExpression()->argumentExpression;
    }
  } else {
    accessExpression = decl->name()->expression();
  }
  if (accessExpression == nullptr) {
    return true;
  }
  ast::Node* firstIdentifier = ast::getFirstIdentifier(accessExpression);
  ast::SymbolFlags meaning = ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue;
  ast::Symbol* name = resolveName(enclosingDeclaration, firstIdentifier->text(), meaning,
                                  nullptr /*nameNotFoundMessage*/, true /*isUse*/, false /*excludeGlobals*/);
  if (name == nullptr) {
    // Name does not resolve at target location, track symbol at dest location (should be inaccessible)
    name = resolveName(firstIdentifier, firstIdentifier->text(), meaning, nullptr /*nameNotFoundMessage*/,
                       true /*isUse*/, false /*excludeGlobals*/);
  }
  return name == nullptr || symbolNamesSilently(name, enclosingDeclaration, ast::SymbolFlags::Value);
}

bool Checker::signatureSerializesSilently(Signature* sig, ast::Node* enclosingDeclaration,
                                          ankerl::unordered_dense::set<Type*>& visited) {
  if (sig->declaration != nullptr && ast::isFunctionLike(sig->declaration) &&
      !functionSyntaxSerializesSilently(sig->declaration, enclosingDeclaration, sig)) {
    return false;
  }
  for (Type* tp : sig->typeParameters()) {
    if (!typeSerializesSilently(getConstraintOfTypeParameter(tp), enclosingDeclaration, visited) ||
        !typeSerializesSilently(getDefaultFromTypeParameter(tp), enclosingDeclaration, visited)) {
      return false;
    }
  }
  if (sig->thisParameter() != nullptr &&
      !typeSerializesSilently(getTypeOfSymbol(sig->thisParameter()), enclosingDeclaration, visited)) {
    return false;
  }
  for (ast::Symbol* param : sig->parameters) {
    if (!typeSerializesSilently(getTypeOfSymbol(param), enclosingDeclaration, visited)) {
      return false;
    }
  }
  if (TypePredicate* predicate = getTypePredicateOfSignature(sig); predicate != nullptr) {
    return false;
  }
  return typeSerializesSilently(getReturnTypeOfSignature(sig), enclosingDeclaration, visited);
}

bool Checker::typeOfDeclarationSerializesSilently(ast::Node* declaration, ast::Node* enclosingDeclaration) {
  // Go serializeTypeForDeclaration: a declaration without a symbol, such as a variable named by a binding pattern,
  // has the type its declaration implies.
  ast::Symbol* symbol = getSymbolOfDeclaration(declaration);
  Type* t = nullptr;
  if (symbol != nullptr) {
    t = getTypeOfSymbol(symbol);
  } else if (ast::isVariableLike(declaration)) {
    t = getTypeForVariableLikeDeclaration(declaration, false /*includeOptionality*/, CheckMode::Normal);
  }
  if (t == nullptr) {
    return false;
  }
  // The builder may copy type syntax from the initializer.
  ast::Node* initializer = nullptr;
  switch (declaration->kind) {
    case ast::Kind::VariableDeclaration:
    case ast::Kind::Parameter:
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
    case ast::Kind::BindingElement:
    case ast::Kind::PropertyAssignment:
      initializer = declaration->initializer();
      break;
    case ast::Kind::ExportAssignment:
      initializer = declaration->expression();
      break;
    case ast::Kind::PropertyAccessExpression:
    case ast::Kind::ElementAccessExpression:
    case ast::Kind::BinaryExpression:
      // Go pseudochecker typeFromExpandoProperty: only a declared type is copied.
      break;
    default:
      return false;
  }
  // An annotated declaration (a parameter that needs `| undefined` added, say) reuses its annotation, never its
  // initializer.
  if (ast::Node* typeNode = declaration->kind == ast::Kind::ExportAssignment ? nullptr : declaration->type();
      typeNode != nullptr) {
    if (!typeSyntaxSerializesSilently(typeNode, enclosingDeclaration)) {
      return false;
    }
  } else if (initializer != nullptr && !expressionSyntaxSerializesSilently(initializer, enclosingDeclaration)) {
    return false;
  }
  // Go serializeTypeForDeclaration allows `unique symbol` for the declaration's own symbol declared in this file.
  bool saveAllowUniqueESSymbolType = allowUniqueESSymbolType_;
  ast::SourceFile* enclosingFile =
      enclosingDeclaration != nullptr ? ast::getSourceFileOfNode(enclosingDeclaration) : nullptr;
  if (core::hasFlag(t->flags, TypeFlags::UniqueESSymbol) && symbol != nullptr && t->symbol == symbol &&
      (enclosingDeclaration == nullptr || std::ranges::any_of(symbol->declarations(), [&](ast::Node* d) {
         return ast::getSourceFileOfNode(d) == enclosingFile;
       }))) {
    allowUniqueESSymbolType_ = true;
  }
  ankerl::unordered_dense::set<Type*> visited;
  bool result = typeSerializesSilently(t, enclosingDeclaration, visited);
  allowUniqueESSymbolType_ = saveAllowUniqueESSymbolType;
  return result;
}

bool Checker::returnTypeOfSignatureSerializesSilently(ast::Node* signatureDeclaration,
                                                      ast::Node* enclosingDeclaration) {
  if (!returnSyntaxSerializesSilently(signatureDeclaration, enclosingDeclaration)) {
    return false;
  }
  Signature* signature = getSignatureFromDeclaration(signatureDeclaration);
  if (getTypePredicateOfSignature(signature) != nullptr) {
    return false;
  }
  ankerl::unordered_dense::set<Type*> visited;
  return typeSerializesSilently(getReturnTypeOfSignature(signature), enclosingDeclaration, visited);
}

}  // namespace tspp::checker
