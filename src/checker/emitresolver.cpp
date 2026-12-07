// Port of tsc/internal/checker/emitresolver.go. The parts ported so far.

#include "checker/emitresolver.hpp"

#include <functional>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"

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

std::vector<ast::Node*> EmitResolver::createTypeOfDeclaration(ast::Node* declaration, ast::Node* enclosingDeclaration) {
  checker_->serializationAliasesToMakeVisible_.clear();
  if (!checker_->typeOfDeclarationSerializesSilently(declaration, enclosingDeclaration)) {
    recordNotPorted("createTypeOfDeclaration");
  }
  return std::move(checker_->serializationAliasesToMakeVisible_);
}

std::vector<ast::Node*> EmitResolver::createReturnTypeOfSignatureDeclaration(ast::Node* signatureDeclaration,
                                                                             ast::Node* enclosingDeclaration) {
  checker_->serializationAliasesToMakeVisible_.clear();
  if (!checker_->returnTypeOfSignatureSerializesSilently(signatureDeclaration, enclosingDeclaration)) {
    recordNotPorted("createReturnTypeOfSignatureDeclaration");
  }
  return std::move(checker_->serializationAliasesToMakeVisible_);
}

// The checks behind createTypeOfDeclaration and createReturnTypeOfSignatureDeclaration. Go serializes the type with
// the node builder, which reports through the symbol tracker each symbol it names and each type it cannot write.
// These walk every type and symbol the builder could reach and accept the type only when each symbol is accessible
// from enclosingDeclaration without an alias whose late painting could itself report, and nothing the builder
// reports on (this types, unique symbols, class expressions, cyclic or very large anonymous types, mapped and
// conditional types, typeof queries it would copy) is involved. A type they cannot accept is recorded unported.
namespace {

constexpr size_t kMaxSerializationWalk = 400;

}  // namespace

// Type syntax the builder may copy into the declaration: a typeof query is accepted when its name is visible as
// the builder checks it, and import types, conditional and mapped types, type predicates and this types are not.
// A name in type syntax the builder copies: the tracker checks it as the declaration transformer does.
// A name in type syntax the builder copies: the tracker checks it as the declaration transformer does, and paints
// the aliases it needs late.
bool Checker::entityNameVisibleSilently(ast::Node* entityName, ast::Node* enclosingDeclaration) {
  printer::SymbolAccessibilityResult result = isEntityNameVisible(entityName, enclosingDeclaration, true);
  if (result.accessibility == printer::SymbolAccessibility::NotResolved) {
    return true;
  }
  if (result.accessibility != printer::SymbolAccessibility::Accessible) {
    return false;
  }
  for (ast::Node* alias : result.aliasesToMakeVisible) {
    if (std::ranges::find(serializationAliasesToMakeVisible_, alias) == serializationAliasesToMakeVisible_.end()) {
      serializationAliasesToMakeVisible_.push_back(alias);
    }
  }
  return true;
}

bool Checker::typeSyntaxSerializesSilently(ast::Node* node, ast::Node* enclosingDeclaration) {
  bool silent = true;
  std::function<bool(ast::Node*)> visit = [&](ast::Node* n) -> bool {
    switch (n->kind) {
      case ast::Kind::TypeQuery: {
        if (!entityNameVisibleSilently(n->asTypeQueryNode()->exprName, enclosingDeclaration)) {
          silent = false;
          return true;
        }
        return n->forEachChild(visit);
      }
      case ast::Kind::ImportType:
      case ast::Kind::ThisType:
        silent = false;
        return true;
      default:
        break;
    }
    // A function's body is implementation: the builder may copy syntax from its returned expressions only.
    ast::Node* body = ast::isFunctionLike(n) ? n->body() : nullptr;
    if (body == nullptr || !ast::isBlock(body)) {
      return n->forEachChild(visit);
    }
    if (n->forEachChild([&](ast::Node* child) { return child != body && visit(child); })) {
      return true;
    }
    std::function<bool(ast::Node*)> visitReturns = [&](ast::Node* m) -> bool {
      if (ast::isFunctionLike(m) || ast::isClassLike(m)) {
        return false;
      }
      if (ast::isReturnStatement(m)) {
        return m->expression() != nullptr && visit(m->expression());
      }
      return m->forEachChild(visitReturns);
    };
    return body->forEachChild(visitReturns);
  };
  visit(node);
  return silent;
}

bool Checker::symbolNamesSilently(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning) {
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
  if (!getAccessibleSymbolChain(symbol, enclosingDeclaration, meaning, false).empty()) {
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

bool Checker::typeSerializesSilently(Type* t, ast::Node* enclosingDeclaration,
                                     ankerl::unordered_dense::set<Type*>& visited) {
  if (t == nullptr) {
    return true;
  }
  if (visited.size() > kMaxSerializationWalk) {
    return false;
  }
  if (!visited.insert(t).second) {
    // A type met again may print as a reference to itself; an anonymous one is expanded, and so is cyclic.
    return !(core::hasFlag(t->flags, TypeFlags::Object) && core::hasFlag(t->objectFlags, ObjectFlags::Anonymous));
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
    return false;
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
    // The builder reports a `this` type it cannot name.
    return !isThisTypeParameter(t);
  }
  if (core::hasFlag(flags, TypeFlags::UnionOrIntersection)) {
    if (core::hasFlag(flags, TypeFlags::Union) && t->asUnionType()->origin != nullptr &&
        !typeSerializesSilently(t->asUnionType()->origin, enclosingDeclaration, visited)) {
      return false;
    }
    for (Type* member : t->types()) {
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
  if (core::hasFlag(objectFlags, ObjectFlags::Mapped)) {
    // The builder writes the mapped type from its parts, or copies its declaration.
    if (Type* nameType = getNameTypeFromMappedType(t);
        nameType != nullptr && !typeSerializesSilently(nameType, enclosingDeclaration, visited)) {
      return false;
    }
    ast::Node* declaration = t->asMappedType()->declaration;
    return typeSerializesSilently(getConstraintTypeFromMappedType(t), enclosingDeclaration, visited) &&
           typeSerializesSilently(getTemplateTypeFromMappedType(t), enclosingDeclaration, visited) &&
           (declaration == nullptr || typeSyntaxSerializesSilently(declaration, enclosingDeclaration));
  }
  if (!core::hasFlag(objectFlags, ObjectFlags::Anonymous) ||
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
      bool isStaticMethodSymbol =
          core::hasFlag(symbol->flags(), ast::SymbolFlags::Method) &&
          std::ranges::any_of(symbol->declarations(), [](ast::Node* d) { return ast::isStatic(d); });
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
    if (ast::Symbol* variable = getVariableDeclarationOfObjectLiteral(symbol, ast::SymbolFlags::Value);
        variable != nullptr && !symbolNamesSilently(variable, enclosingDeclaration, ast::SymbolFlags::Value)) {
      return false;
    }
  }
  StructuredType* resolved = resolveStructuredTypeMembers(t);
  for (ast::Symbol* prop : getPropertiesOfType(t)) {
    if (isLateBoundName(prop->name()) || core::hasFlag(prop->checkFlags(), ast::CheckFlags::Late)) {
      return false;
    }
    for (ast::Node* d : prop->declarations()) {
      if (ast::Node* name = ast::getNameOfDeclaration(d); name != nullptr && ast::isComputedPropertyName(name)) {
        return false;
      }
      if (ast::Node* typeNode = d->type();
          typeNode != nullptr && !typeSyntaxSerializesSilently(typeNode, enclosingDeclaration)) {
        return false;
      }
      if (ast::hasSyntacticModifier(d, ast::ModifierFlags::Private | ast::ModifierFlags::Protected) ||
          (d->name() != nullptr && ast::isPrivateIdentifier(d->name()))) {
        return false;
      }
    }
    if (!typeSerializesSilently(getTypeOfSymbol(prop), enclosingDeclaration, visited)) {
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

bool Checker::signatureSerializesSilently(Signature* sig, ast::Node* enclosingDeclaration,
                                          ankerl::unordered_dense::set<Type*>& visited) {
  if (sig->declaration != nullptr && !typeSyntaxSerializesSilently(sig->declaration, enclosingDeclaration)) {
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
  ast::Symbol* symbol = getSymbolOfDeclaration(declaration);
  if (symbol == nullptr) {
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
    default:
      return false;
  }
  if (initializer != nullptr && !typeSyntaxSerializesSilently(initializer, enclosingDeclaration)) {
    return false;
  }
  ankerl::unordered_dense::set<Type*> visited;
  return typeSerializesSilently(getTypeOfSymbol(symbol), enclosingDeclaration, visited);
}

bool Checker::returnTypeOfSignatureSerializesSilently(ast::Node* signatureDeclaration,
                                                      ast::Node* enclosingDeclaration) {
  // The builder may copy type syntax from the returned expressions, never from the rest of the body.
  if (ast::Node* body = signatureDeclaration->body(); body != nullptr) {
    if (!ast::isBlock(body)) {
      if (!typeSyntaxSerializesSilently(body, enclosingDeclaration)) {
        return false;
      }
    } else {
      bool silent = true;
      std::function<bool(ast::Node*)> visit = [&](ast::Node* n) -> bool {
        if (ast::isFunctionLike(n) || ast::isClassLike(n)) {
          return false;
        }
        if (ast::isReturnStatement(n)) {
          if (n->expression() != nullptr && !typeSyntaxSerializesSilently(n->expression(), enclosingDeclaration)) {
            silent = false;
            return true;
          }
          return false;
        }
        return n->forEachChild(visit);
      };
      body->forEachChild(visit);
      if (!silent) {
        return false;
      }
    }
  }
  Signature* signature = getSignatureFromDeclaration(signatureDeclaration);
  if (getTypePredicateOfSignature(signature) != nullptr) {
    return false;
  }
  ankerl::unordered_dense::set<Type*> visited;
  return typeSerializesSilently(getReturnTypeOfSignature(signature), enclosingDeclaration, visited);
}

}  // namespace tspp::checker
