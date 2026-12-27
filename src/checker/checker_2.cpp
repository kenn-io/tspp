// Port of tsc/internal/checker/checker.go, part 2 (lines ~5900..~14260: variables, expressions, operators,
// identifiers).

#include <algorithm>
#include <cmath>
#include <limits>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "binder/binder.hpp"
#include "checker/checker.hpp"
#include "core/compileroptions.hpp"
#include "diagnostics/messages.gen.hpp"
#include "evaluator/evaluator.hpp"
#include "jsnum/pseudobigint.hpp"
#include "jsnum/string.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/util.hpp"
#include "tspath/path.hpp"

namespace tspp::checker {

namespace {

enum class DeclarationSpaces : uint8_t {
  None = 0,
  ExportType = 1 << 0,
  ExportValue = 1 << 1,
  ExportNamespace = 1 << 2,
};
TSPP_BITMASK(DeclarationSpaces)

ast::ModifierFlags getSelectedModifierFlags(ast::Node* node, ast::ModifierFlags flags) {
  return node->modifierFlags() & flags;
}

ast::Node* getErrorNodeForCallNode(ast::Node* node) {
  if (ast::isCallExpression(node)) {
    node = node->expression();
    if (ast::isPropertyAccessExpression(node)) {
      node = node->name();
    }
  }
  return node;
}

bool callLikeExpressionMayHaveTypeArguments(const ast::Node* node) {
  return node->kind == ast::Kind::CallExpression || node->kind == ast::Kind::NewExpression ||
         node->kind == ast::Kind::TaggedTemplateExpression || node->kind == ast::Kind::JsxOpeningElement ||
         node->kind == ast::Kind::JsxSelfClosingElement;
}

std::string_view lookupFeatureLibForProperty(std::string_view typeName, std::string_view prop) {
  struct Entry {
    std::string_view typeName;
    std::string_view lib;
    std::initializer_list<std::string_view> props;
  };
  // Generated from getFeatureMap in tsc/internal/checker/utilities.go, in Go order.
  static const Entry kEntries[] = {
      {"Array", "es2015", {"find", "findIndex", "fill", "copyWithin", "entries", "keys", "values"}},
      {"Array", "es2016", {"includes"}},
      {"Array", "es2019", {"flat", "flatMap"}},
      {"Array", "es2022", {"at"}},
      {"Array", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"Iterator", "es2015", {}},
      {"IteratorConstructor", "es2026", {"concat"}},
      {"RawJSON", "es2026", {}},
      {"JSON", "es2026", {"isRawJSON", "rawJSON"}},
      {"AsyncIterator", "es2015", {}},
      {"ArrayBuffer",
       "es2024",
       {"maxByteLength", "resizable", "resize", "detached", "transfer", "transferToFixedLength"}},
      {"Atomics",
       "es2017",
       {"add", "and", "compareExchange", "exchange", "isLockFree", "load", "or", "store", "sub", "wait", "notify",
        "xor"}},
      {"Atomics", "es2024", {"waitAsync"}},
      {"SharedArrayBuffer", "es2017", {"byteLength", "slice"}},
      {"SharedArrayBuffer", "es2024", {"growable", "maxByteLength", "grow"}},
      {"AsyncIterable", "es2018", {}},
      {"AsyncIterableIterator", "es2018", {}},
      {"AsyncGenerator", "es2018", {}},
      {"AsyncGeneratorFunction", "es2018", {}},
      {"RegExp", "es2015", {"flags", "sticky", "unicode"}},
      {"RegExp", "es2018", {"dotAll"}},
      {"RegExp", "es2024", {"unicodeSets"}},
      {"RegExpConstructor", "es2025", {"escape"}},
      {"Reflect",
       "es2015",
       {"apply", "construct", "defineProperty", "deleteProperty", "get", "getOwnPropertyDescriptor", "getPrototypeOf",
        "has", "isExtensible", "ownKeys", "preventExtensions", "set", "setPrototypeOf"}},
      {"ArrayConstructor", "es2015", {"from", "of"}},
      {"ArrayConstructor", "es2026", {"fromAsync"}},
      {"ObjectConstructor", "es2015", {"assign", "getOwnPropertySymbols", "keys", "is", "setPrototypeOf"}},
      {"ObjectConstructor", "es2017", {"values", "entries", "getOwnPropertyDescriptors"}},
      {"ObjectConstructor", "es2019", {"fromEntries"}},
      {"ObjectConstructor", "es2022", {"hasOwn"}},
      {"ObjectConstructor", "es2024", {"groupBy"}},
      {"NumberConstructor", "es2015", {"isFinite", "isInteger", "isNaN", "isSafeInteger", "parseFloat", "parseInt"}},
      {"Math",
       "es2015",
       {"clz32", "imul", "sign", "log10", "log2", "log1p", "expm1", "cosh", "sinh", "tanh", "acosh", "asinh", "atanh",
        "hypot", "trunc", "fround", "cbrt"}},
      {"Math", "es2025", {"f16round"}},
      {"Math", "es2026", {"sumPrecise"}},
      {"Map", "es2015", {"entries", "keys", "values"}},
      {"Map", "es2026", {"getOrInsert", "getOrInsertComputed"}},
      {"MapConstructor", "es2024", {"groupBy"}},
      {"Set", "es2015", {"entries", "keys", "values"}},
      {"Set",
       "es2025",
       {"union", "intersection", "difference", "symmetricDifference", "isSubsetOf", "isSupersetOf", "isDisjointFrom"}},
      {"PromiseConstructor", "es2015", {"all", "race", "reject", "resolve"}},
      {"PromiseConstructor", "es2020", {"allSettled"}},
      {"PromiseConstructor", "es2021", {"any"}},
      {"PromiseConstructor", "es2024", {"withResolvers"}},
      {"PromiseConstructor", "es2025", {"try"}},
      {"Symbol", "es2015", {"for", "keyFor"}},
      {"Symbol", "es2019", {"description"}},
      {"WeakMap", "es2015", {}},
      {"WeakMap", "es2026", {"getOrInsert", "getOrInsertComputed"}},
      {"WeakSet", "es2015", {}},
      {"String",
       "es2015",
       {"codePointAt", "includes", "endsWith", "normalize", "repeat", "startsWith", "anchor", "big", "blink", "bold",
        "fixed", "fontcolor", "fontsize", "italics", "link", "small", "strike", "sub", "sup"}},
      {"String", "es2017", {"padStart", "padEnd"}},
      {"String", "es2019", {"trimStart", "trimEnd", "trimLeft", "trimRight"}},
      {"String", "es2020", {"matchAll"}},
      {"String", "es2021", {"replaceAll"}},
      {"String", "es2022", {"at"}},
      {"String", "es2024", {"isWellFormed", "toWellFormed"}},
      {"StringConstructor", "es2015", {"fromCodePoint", "raw"}},
      {"DateTimeFormat", "es2017", {"formatToParts"}},
      {"Promise", "es2015", {}},
      {"Promise", "es2018", {"finally"}},
      {"RegExpMatchArray", "es2018", {"groups"}},
      {"RegExpExecArray", "es2018", {"groups"}},
      {"Intl", "es2018", {"PluralRules"}},
      {"Intl", "es2020", {"RelativeTimeFormat", "Locale", "DisplayNames"}},
      {"Intl", "es2021", {"ListFormat", "DateTimeFormat"}},
      {"Intl", "es2022", {"Segmenter"}},
      {"Intl", "es2025", {"DurationFormat"}},
      {"NumberFormat", "es2018", {"formatToParts"}},
      {"SymbolConstructor", "es2020", {"matchAll"}},
      {"SymbolConstructor", "esnext", {"metadata", "dispose", "asyncDispose"}},
      {"DataView", "es2020", {"setBigInt64", "setBigUint64", "getBigInt64", "getBigUint64"}},
      {"DataView", "es2025", {"setFloat16", "getFloat16"}},
      {"BigInt", "es2020", {}},
      {"RelativeTimeFormat", "es2020", {"format", "formatToParts", "resolvedOptions"}},
      {"Int8Array", "es2022", {"at"}},
      {"Int8Array", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"Uint8Array", "es2022", {"at"}},
      {"Uint8Array", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"Uint8Array", "es2026", {"toBase64", "setFromBase64", "toHex", "setFromHex"}},
      {"Uint8ClampedArray", "es2022", {"at"}},
      {"Uint8ClampedArray", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"Int16Array", "es2022", {"at"}},
      {"Int16Array", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"Uint16Array", "es2022", {"at"}},
      {"Uint16Array", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"Int32Array", "es2022", {"at"}},
      {"Int32Array", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"Uint32Array", "es2022", {"at"}},
      {"Uint32Array", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"Float16Array", "es2025", {}},
      {"Float32Array", "es2022", {"at"}},
      {"Float32Array", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"Float64Array", "es2022", {"at"}},
      {"Float64Array", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"BigInt64Array", "es2020", {}},
      {"BigInt64Array", "es2022", {"at"}},
      {"BigInt64Array", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"BigUint64Array", "es2020", {}},
      {"BigUint64Array", "es2022", {"at"}},
      {"BigUint64Array", "es2023", {"findLastIndex", "findLast", "toReversed", "toSorted", "toSpliced", "with"}},
      {"Error", "es2022", {"cause"}},
      {"ErrorConstructor", "es2026", {"isError"}},
      {"Uint8ArrayConstructor", "es2026", {"fromBase64", "fromHex"}},
      {"DisposableStack", "esnext", {}},
      {"AsyncDisposableStack", "esnext", {}},
      {"Date", "esnext", {"toTemporalInstant"}},
  };
  for (const Entry& e : kEntries) {
    if (e.typeName == typeName) {
      for (std::string_view p : e.props) {
        if (p == prop) {
          return e.lib;
        }
      }
    }
  }
  return {};
}

bool isLiteralExpressionOfObject(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ObjectLiteralExpression:
    case ast::Kind::ArrayLiteralExpression:
    case ast::Kind::RegularExpressionLiteral:
    case ast::Kind::FunctionExpression:
    case ast::Kind::ClassExpression:
      return true;
    default:
      return false;
  }
}

bool isTemplateLiteralContextNode(ast::Node* node) {
  ast::Node* parent = node->parent;
  if (parent == nullptr) {
    return false;
  }
  return (ast::isParenthesizedExpression(parent) && isTemplateLiteralContextNode(parent)) ||
         (ast::isElementAccessExpression(parent) && parent->asElementAccessExpression()->argumentExpression == node);
}

}  // namespace

bool Checker::someSignature(std::span<Signature* const> signatures, core::FunctionRef<bool(Signature*)> f) const {
  for (Signature* sig : signatures) {
    CompositeSignature* composite = signatureComposite(sig);
    if ((composite != nullptr && composite->isUnion && std::ranges::any_of(composite->signatures, f)) ||
        (composite == nullptr && f(sig))) {
      return true;
    }
  }
  return false;
}

bool isSpreadArgument(const ast::Node* arg) {
  return ast::isSpreadElement(arg) || (ast::isSyntheticExpression(arg) && arg->asSyntheticExpression()->isSpread);
}

void Checker::checkMissingDeclaration(ast::Node* node) { checkDecorators(node); }

void Checker::checkVariableStatement(ast::Node* node) {
  ast::VariableStatement* varStatement = node->asVariableStatement();
  ast::Node* declarationList = varStatement->declarationList;
  if (!checkGrammarModifiers(node) &&
      !checkGrammarVariableDeclarationList(declarationList->asVariableDeclarationList())) {
    checkGrammarForDisallowedBlockScopedVariableStatement(varStatement);
  }
  checkVariableDeclarationList(declarationList);
}

void Checker::checkVariableDeclarationList(ast::Node* node) {
  ast::NodeFlags blockScopeKind = ast::getCombinedNodeFlags(node) & ast::NodeFlags::BlockScoped;
  if ((blockScopeKind == ast::NodeFlags::Using || blockScopeKind == ast::NodeFlags::AwaitUsing) &&
      languageVersion_ < languageFeatureMinimumTarget.usingAndAwaitUsing) {
    checkExternalEmitHelpers(node, ExternalEmitHelpers::AddDisposableResourceAndDisposeResources);
  }
  checkSourceElements(node->asVariableDeclarationList()->declarations->nodes);
}

void Checker::checkVariableDeclaration(ast::Node* node) {
  checkGrammarVariableDeclaration(node->asVariableDeclaration());
  checkVariableLikeDeclaration(node);
}

void Checker::checkVariableLikeDeclaration(ast::Node* node) {
  checkDecorators(node);
  ast::Node* name = node->name();
  if (name == nullptr) {
    return;
  }
  ast::Node* typeNode = node->type();
  ast::Node* initializer = node->initializer();
  if (!ast::isBindingElement(node)) {
    checkSourceElement(typeNode);
  }
  if (ast::isComputedPropertyName(name)) {
    checkComputedPropertyName(name);
    if (initializer != nullptr) {
      checkExpressionCached(initializer);
    }
  }
  if (ast::isBindingElement(node)) {
    ast::Node* propName = node->propertyName();
    if (propName != nullptr && ast::isPrivateIdentifier(propName)) {
      grammarErrorOnNode(propName, diagnostics::Private_identifiers_cannot_be_used_in_destructuring_patterns);
    }
    if (propName != nullptr && ast::isIdentifier(node->name()) && ast::isPartOfParameterDeclaration(node) &&
        ast::nodeIsMissing(ast::getContainingFunction(node)->body())) {
      // type F = ({a: string}) => void;
      //               ^^^^^^
      // variable renaming in function type notation is confusing,
      // so we forbid it even if noUnusedLocals is not enabled
      renamedBindingElementsInTypes_.push_back(node);
      // Still resolve the type like the end of this function does for every other declaration,
      // so implicit any errors are reported by checking instead of by whatever asks for the type later
      getTypeOfSymbol(getSymbolOfDeclaration(node));
      return;
    }
    if (ast::isObjectBindingPattern(node->parent) && hasDotDotDotToken(node) &&
        languageVersion_ < languageFeatureMinimumTarget.objectSpreadRest) {
      checkExternalEmitHelpers(node, ExternalEmitHelpers::Rest);
    }
    // check computed properties inside property names of binding elements
    if (propName != nullptr && ast::isComputedPropertyName(propName)) {
      checkComputedPropertyName(propName);
    }
    // check private/protected variable access
    ast::Node* parent = node->parent->parent;
    CheckMode parentCheckMode = hasDotDotDotToken(node) ? CheckMode::RestBindingElement : CheckMode::Normal;
    Type* parentType = getTypeForBindingElementParent(parent, parentCheckMode);
    ast::Node* propNameName = node->propertyNameOrName();
    if (parentType != nullptr && !ast::isBindingPattern(propNameName)) {
      Type* exprType = getLiteralTypeFromPropertyName(propNameName);
      if (isTypeUsableAsPropertyName(exprType)) {
        std::string nameText = getPropertyNameFromType(exprType);
        if (ast::Symbol* property = getPropertyOfType(parentType, nameText); property != nullptr) {
          markPropertyAsReferenced(property, nullptr /*nodeForCheckWriteOnly*/, false /*isSelfTypeAccess*/);
          // A destructuring is never a write-only reference.
          checkPropertyAccessibility(
              node, parent->initializer() != nullptr && parent->initializer()->kind == ast::Kind::SuperKeyword,
              false /*writing*/, parentType, property);
        }
      }
    }
  }
  // For a binding pattern, check contained binding elements
  if (ast::isBindingPattern(name)) {
    checkSourceElements(name->elements());
  }
  // For a parameter declaration with an initializer, error and exit if the containing function doesn't have a body
  if (initializer != nullptr && ast::isPartOfParameterDeclaration(node) &&
      ast::nodeIsMissing(ast::getContainingFunction(node)->body())) {
    error(node, diagnostics::A_parameter_initializer_is_only_allowed_in_a_function_or_constructor_implementation);
    return;
  }
  // For a binding pattern, validate the initializer and exit
  if (ast::isBindingPattern(name)) {
    if (isInAmbientOrTypeNode(node)) {
      return;
    }
    bool needCheckInitializer = initializer != nullptr && node->parent->parent->kind != ast::Kind::ForInStatement;
    bool needCheckWidenedType =
        std::ranges::none_of(name->elements(), [](ast::Node* n) { return n->name() != nullptr; });
    if (needCheckInitializer || needCheckWidenedType) {
      // Don't validate for-in initializer as it is already an error
      Type* widenedType = getWidenedTypeForVariableLikeDeclaration(node, false /*reportErrors*/);
      if (needCheckInitializer) {
        Type* initializerType = checkExpressionCached(initializer);
        if (strictNullChecks_ && needCheckWidenedType) {
          checkNonNullNonVoidType(initializerType, node);
        } else {
          checkTypeAssignableToAndOptionallyElaborate(initializerType,
                                                      getWidenedTypeForVariableLikeDeclaration(node, false), node,
                                                      initializer, nullptr, nullptr);
        }
      }
      // check the binding pattern with empty elements
      if (needCheckWidenedType) {
        if (ast::isArrayBindingPattern(name)) {
          checkIteratedTypeOrElementType(IterationUse::Destructuring, widenedType, undefinedType_, node);
        } else if (strictNullChecks_) {
          checkNonNullNonVoidType(widenedType, node);
        }
      }
    }
    return;
  }
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  if (symbol == nullptr) {
    return;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias) && ast::isVariableDeclarationInitializedToRequire(node)) {
    checkAliasSymbol(node);
    return;
  }
  if (ast::isBigIntLiteral(name)) {
    error(name, diagnostics::A_bigint_literal_cannot_be_used_as_a_property_name);
  }
  Type* t = convertAutoToAny(getTypeOfSymbol(symbol));
  if (node == symbol->valueDeclaration()) {
    if (initializer != nullptr &&
        !(node->parent != nullptr && node->parent->parent != nullptr && ast::isForInStatement(node->parent->parent))) {
      Type* initializerType = checkExpressionCached(initializer);
      checkTypeAssignableToAndOptionallyElaborate(initializerType, t, node, initializer, nullptr /*headMessage*/,
                                                  nullptr);
      ast::NodeFlags blockScopeKind = getCombinedNodeFlagsCached(node) & ast::NodeFlags::BlockScoped;
      if (blockScopeKind == ast::NodeFlags::AwaitUsing) {
        Type* globalAsyncDisposableType = getGlobalTypeCached("AsyncDisposable", 0, true);
        Type* globalDisposableType = getGlobalTypeCached("Disposable", 0, true);
        if (globalAsyncDisposableType != emptyObjectType_ && globalDisposableType != emptyObjectType_) {
          std::array<Type*, 4> members{globalAsyncDisposableType, globalDisposableType, nullType_, undefinedType_};
          Type* optionalDisposableType = getUnionType(members);
          checkTypeAssignableTo(
              widenTypeForVariableLikeDeclaration(initializerType, node, false), optionalDisposableType, initializer,
              &diagnostics::
                  The_initializer_of_an_await_using_declaration_must_be_either_an_object_with_a_Symbol_asyncDispose_or_Symbol_dispose_method_or_be_null_or_undefined);
        }
      } else if (blockScopeKind == ast::NodeFlags::Using) {
        Type* globalDisposableType = getGlobalTypeCached("Disposable", 0, true);
        if (globalDisposableType != emptyObjectType_) {
          std::array<Type*, 3> members{globalDisposableType, nullType_, undefinedType_};
          Type* optionalDisposableType = getUnionType(members);
          Type* widenedInitializerType = widenTypeForVariableLikeDeclaration(initializerType, node, false);
          std::vector<ast::DiagnosticPtr> diags;
          if (!checkTypeAssignableToEx(
                  widenedInitializerType, optionalDisposableType, initializer,
                  &diagnostics::
                      The_initializer_of_a_using_declaration_must_be_either_an_object_with_a_Symbol_dispose_method_or_be_null_or_undefined,
                  &diags)) {
            Type* globalAsyncDisposableType = getGlobalTypeCached("AsyncDisposable", 0, true);
            std::array<Type*, 3> asyncMembers{globalAsyncDisposableType, nullType_, undefinedType_};
            Type* optionalAsyncDisposableType = getUnionType(asyncMembers);
            if (globalAsyncDisposableType != emptyObjectType_ &&
                isTypeAssignableTo(widenedInitializerType, optionalAsyncDisposableType)) {
              diags[0]->addMessageChain(ast::newDiagnosticChain(
                  nullptr,
                  diagnostics::This_initializer_has_a_Symbol_asyncDispose_method_Did_you_mean_to_use_await_using));
            }
            addDiagnostic(std::move(diags[0]));
          }
        }
      }
    }
    if (symbol->declarations().size() > 1) {
      for (ast::Node* d : symbol->declarations()) {
        if (d != node && ast::isVariableLike(d) && !areDeclarationFlagsIdentical(d, node)) {
          error(name, diagnostics::All_declarations_of_0_must_have_identical_modifiers,
                {scanner::declarationNameToString(name)});
          break;
        }
      }
    }
  } else {
    Type* declarationType = convertAutoToAny(getWidenedTypeForVariableLikeDeclaration(node, false /*reportErrors*/));
    if (!isErrorType(t) && !isErrorType(declarationType) && !isTypeIdenticalTo(t, declarationType) &&
        !core::hasFlag(symbol->flags(), ast::SymbolFlags::Assignment)) {
      errorNextVariableOrPropertyDeclarationMustHaveSameType(symbol->valueDeclaration(), t, node, declarationType);
    }
    if (initializer != nullptr) {
      checkTypeAssignableToAndOptionallyElaborate(checkExpressionCached(initializer), declarationType, node,
                                                  initializer, nullptr /*headMessage*/, nullptr);
    }
    if (symbol->valueDeclaration() != nullptr && !areDeclarationFlagsIdentical(node, symbol->valueDeclaration())) {
      error(name, diagnostics::All_declarations_of_0_must_have_identical_modifiers,
            {scanner::declarationNameToString(name)});
    }
  }
  if (!ast::isPropertyDeclaration(node) && !ast::isPropertySignatureDeclaration(node)) {
    checkExportsOnMergedDeclarations(node);
    if (ast::isVariableDeclaration(node) || ast::isBindingElement(node)) {
      checkVarDeclaredNamesNotShadowed(node);
    }
    checkCollisionsForDeclarationName(node, node->name());
  }
}

void Checker::errorNextVariableOrPropertyDeclarationMustHaveSameType(ast::Node* firstDeclaration, Type* firstType,
                                                                     ast::Node* nextDeclaration, Type* nextType) {
  ast::Node* nextDeclarationName = ast::getNameOfDeclaration(nextDeclaration);
  const diagnostics::Message& message =
      (ast::isPropertyDeclaration(nextDeclaration) || ast::isPropertySignatureDeclaration(nextDeclaration))
          ? diagnostics::
                Subsequent_property_declarations_must_have_the_same_type_Property_0_must_be_of_type_1_but_here_has_type_2
          : diagnostics::
                Subsequent_variable_declarations_must_have_the_same_type_Variable_0_must_be_of_type_1_but_here_has_type_2;
  std::string declName = scanner::declarationNameToString(nextDeclarationName);
  ast::DiagnosticPtr err =
      error(nextDeclarationName, message, {declName, typeToString(firstType), typeToString(nextType)});
  if (firstDeclaration != nullptr) {
    err->addRelatedInfo(newDiagnosticForNode(firstDeclaration, diagnostics::X_0_was_also_declared_here, {declName}));
  }
}

void Checker::checkVarDeclaredNamesNotShadowed(ast::Node* node) {
  if (core::hasFlag(getCombinedNodeFlagsCached(node), ast::NodeFlags::BlockScoped) ||
      ast::isPartOfParameterDeclaration(node)) {
    return;
  }
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  ast::Node* name = node->name();
  if (symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::FunctionScopedVariable)) {
    TSPP_ASSERT(ast::isIdentifier(name), "Identifier expected");
    ast::Symbol* localDeclarationSymbol =
        resolveName(node, name->text(), ast::SymbolFlags::Variable, nullptr /*nameNotFoundMessage*/, false /*isUse*/,
                    false /*excludeGlobals*/);
    if (localDeclarationSymbol != nullptr && localDeclarationSymbol != symbol &&
        core::hasFlag(localDeclarationSymbol->flags(), ast::SymbolFlags::BlockScopedVariable)) {
      ast::Node* valDecl = localDeclarationSymbol->valueDeclaration();
      ast::NodeFlags valFlags = valDecl != nullptr ? getCombinedNodeFlagsCached(valDecl) : ast::NodeFlags::None;
      if (core::hasFlag(valFlags, ast::NodeFlags::BlockScoped)) {
        ast::Node* varDeclList =
            ast::findAncestor(valDecl, [](ast::Node* n) { return n->kind == ast::Kind::VariableDeclarationList; });
        ast::Node* container = nullptr;
        if (varDeclList != nullptr && varDeclList->parent != nullptr && ast::isVariableStatement(varDeclList->parent) &&
            varDeclList->parent->parent != nullptr) {
          container = varDeclList->parent->parent;
        }
        bool namesShareScope =
            container != nullptr &&
            ((ast::isBlock(container) && container->parent != nullptr && ast::isFunctionLike(container->parent)) ||
             ast::isModuleBlock(container) || ast::isModuleDeclaration(container) || ast::isSourceFile(container));
        if (!namesShareScope) {
          std::string symName = symbolToString(localDeclarationSymbol);
          error(node,
                diagnostics::Cannot_initialize_outer_scoped_variable_0_in_the_same_scope_as_block_scoped_declaration_1,
                {symName, symName});
        }
      }
    }
  }
}

bool Checker::areDeclarationFlagsIdentical(ast::Node* left, ast::Node* right) {
  if ((ast::isParameterDeclaration(left) && ast::isVariableDeclaration(right)) ||
      (ast::isVariableDeclaration(left) && ast::isParameterDeclaration(right))) {
    return true;
  }
  if (isOptionalDeclaration(left) != isOptionalDeclaration(right)) {
    return false;
  }
  ast::ModifierFlags interestingFlags = ast::ModifierFlags::Private | ast::ModifierFlags::Protected |
                                        ast::ModifierFlags::Async | ast::ModifierFlags::Abstract |
                                        ast::ModifierFlags::Readonly | ast::ModifierFlags::Static;
  return getSelectedModifierFlags(left, interestingFlags) == getSelectedModifierFlags(right, interestingFlags);
}

void Checker::checkExportsOnMergedDeclarations(ast::Node* node) {
  ast::Symbol* symbol = ast::nodeLocalSymbol(node);
  if (symbol == nullptr) {
    symbol = getSymbolOfDeclaration(node);
    if (symbol == nullptr || symbol->exportSymbol() == nullptr) {
      return;
    }
  }
  if (symbol->declarations().size() < 2 || !mergedExportsChecked_.insert(symbol).second) {
    return;
  }
#ifdef TSPP_CENSUS
  censusCheckOnceSymbol(symbol);
#endif

  std::function<DeclarationSpaces(ast::Node*)> getDeclarationSpaces = [&](ast::Node* decl) -> DeclarationSpaces {
    switch (decl->kind) {
      case ast::Kind::InterfaceDeclaration:
      case ast::Kind::TypeAliasDeclaration:
      case ast::Kind::JSTypeAliasDeclaration:
      case ast::Kind::JSDocTypedefTag:
      case ast::Kind::JSDocCallbackTag:
        return DeclarationSpaces::ExportType;
      case ast::Kind::ModuleDeclaration:
        if (ast::isAmbientModule(decl) ||
            ast::getModuleInstanceState(decl) != ast::ModuleInstanceState::NonInstantiated) {
          return DeclarationSpaces::ExportNamespace | DeclarationSpaces::ExportValue;
        }
        return DeclarationSpaces::ExportNamespace;
      case ast::Kind::ClassDeclaration:
      case ast::Kind::EnumDeclaration:
      case ast::Kind::EnumMember:
        return DeclarationSpaces::ExportType | DeclarationSpaces::ExportValue;
      case ast::Kind::SourceFile:
        return DeclarationSpaces::ExportType | DeclarationSpaces::ExportValue | DeclarationSpaces::ExportNamespace;
      case ast::Kind::ExportAssignment:
      case ast::Kind::BinaryExpression: {
        ast::Node* expression = ast::isExportAssignment(decl) ? decl->expression() : decl->asBinaryExpression()->right;
        // Export assigned entity name expressions act as aliases and should fall through, otherwise they export
        // values.
        if (!ast::isEntityNameExpression(expression) ||
            !core::hasFlag(getSymbolOfDeclaration(decl)->flags(), ast::SymbolFlags::Alias)) {
          return DeclarationSpaces::ExportValue;
        }
        // The below options all declare an Alias, which is allowed to merge with other values within the importing
        // module.
        [[fallthrough]];
      }
      case ast::Kind::ImportEqualsDeclaration:
      case ast::Kind::NamespaceImport:
      case ast::Kind::ImportClause: {
        DeclarationSpaces result = DeclarationSpaces::None;
        ast::Symbol* target = resolveAlias(getSymbolOfDeclaration(decl));
        for (ast::Node* d : target->declarations()) {
          result |= getDeclarationSpaces(d);
        }
        return result;
      }
      case ast::Kind::VariableDeclaration:
      case ast::Kind::BindingElement:
      case ast::Kind::FunctionDeclaration:
      case ast::Kind::ImportSpecifier:
        return DeclarationSpaces::ExportValue;
      case ast::Kind::MethodSignature:
      case ast::Kind::PropertySignature:
        return DeclarationSpaces::ExportType;
      default:
        core::fatal("Unhandled case in getDeclarationSpaces");
    }
  };

  auto getEffectiveDeclFlags = [this](ast::Node* n, ast::ModifierFlags flagsToCheck) -> ast::ModifierFlags {
    ast::ModifierFlags flags = getCombinedModifierFlagsCached(n);
    if (n->parent != nullptr && !ast::isInterfaceDeclaration(n->parent) && !ast::isClassDeclaration(n->parent) &&
        !ast::isClassExpression(n->parent) && core::hasFlag(n->flags, ast::NodeFlags::Ambient)) {
      ast::Node* container = getEnclosingContainer(n);
      if (container != nullptr && core::hasFlag(container->flags, ast::NodeFlags::ExportContext) &&
          !core::hasFlag(flags, ast::ModifierFlags::Ambient) &&
          !(ast::isModuleBlock(n->parent) && ast::isGlobalScopeAugmentation(n->parent->parent))) {
        flags |= ast::ModifierFlags::Export;
      }
      flags |= ast::ModifierFlags::Ambient;
    }
    return flags & flagsToCheck;
  };

  DeclarationSpaces exportedDeclarationSpaces = DeclarationSpaces::None;
  DeclarationSpaces nonExportedDeclarationSpaces = DeclarationSpaces::None;
  DeclarationSpaces defaultExportedDeclarationSpaces = DeclarationSpaces::None;
  for (ast::Node* d : symbol->declarations()) {
    DeclarationSpaces declarationSpaces = getDeclarationSpaces(d);
    ast::ModifierFlags effectiveDeclarationFlags =
        getEffectiveDeclFlags(d, ast::ModifierFlags::Export | ast::ModifierFlags::Default);
    if (core::hasFlag(effectiveDeclarationFlags, ast::ModifierFlags::Export)) {
      if (core::hasFlag(effectiveDeclarationFlags, ast::ModifierFlags::Default)) {
        defaultExportedDeclarationSpaces |= declarationSpaces;
      } else {
        exportedDeclarationSpaces |= declarationSpaces;
      }
    } else {
      nonExportedDeclarationSpaces |= declarationSpaces;
    }
  }
  DeclarationSpaces nonDefaultExportedDeclarationSpaces = exportedDeclarationSpaces | nonExportedDeclarationSpaces;
  DeclarationSpaces commonForExportsAndLocals = exportedDeclarationSpaces & nonExportedDeclarationSpaces;
  DeclarationSpaces commonForDefaultAndNonDefault =
      defaultExportedDeclarationSpaces & nonDefaultExportedDeclarationSpaces;
  if (commonForExportsAndLocals != DeclarationSpaces::None ||
      commonForDefaultAndNonDefault != DeclarationSpaces::None) {
    for (ast::Node* d : symbol->declarations()) {
      DeclarationSpaces declarationSpaces = getDeclarationSpaces(d);
      ast::Node* declName = ast::getNameOfDeclaration(d);
      if ((declarationSpaces & commonForDefaultAndNonDefault) != DeclarationSpaces::None) {
        error(
            declName,
            diagnostics::
                Merged_declaration_0_cannot_include_a_default_export_declaration_Consider_adding_a_separate_export_default_0_declaration_instead,
            {scanner::declarationNameToString(declName)});
      } else if ((declarationSpaces & commonForExportsAndLocals) != DeclarationSpaces::None) {
        error(declName, diagnostics::Individual_declarations_in_merged_declaration_0_must_be_all_exported_or_all_local,
              {scanner::declarationNameToString(declName)});
      }
    }
  }
}

void Checker::checkUnusedIdentifiers(std::span<ast::Node* const> potentiallyUnusedIdentifiers) {
  for (ast::Node* node : potentiallyUnusedIdentifiers) {
    switch (node->kind) {
      case ast::Kind::ClassDeclaration:
      case ast::Kind::ClassExpression:
        checkUnusedClassMembers(node);
        checkUnusedTypeParameters(node);
        break;
      case ast::Kind::SourceFile:
      case ast::Kind::ModuleDeclaration:
      case ast::Kind::Block:
      case ast::Kind::CaseBlock:
      case ast::Kind::ForStatement:
      case ast::Kind::ForInStatement:
      case ast::Kind::ForOfStatement:
      case ast::Kind::ClassStaticBlockDeclaration:
        checkUnusedLocalsAndParameters(node);
        break;
      case ast::Kind::Constructor:
      case ast::Kind::FunctionExpression:
      case ast::Kind::FunctionDeclaration:
      case ast::Kind::ArrowFunction:
      case ast::Kind::MethodDeclaration:
      case ast::Kind::GetAccessor:
      case ast::Kind::SetAccessor:
        // Only report unused parameters on the implementation, not overloads.
        if (node->body() != nullptr) {
          checkUnusedLocalsAndParameters(node);
        }
        checkUnusedTypeParameters(node);
        break;
      case ast::Kind::MethodSignature:
      case ast::Kind::CallSignature:
      case ast::Kind::ConstructSignature:
      case ast::Kind::FunctionType:
      case ast::Kind::ConstructorType:
      case ast::Kind::TypeAliasDeclaration:
      case ast::Kind::JSTypeAliasDeclaration:
      case ast::Kind::InterfaceDeclaration:
        checkUnusedTypeParameters(node);
        break;
      case ast::Kind::InferType:
        checkUnusedInferTypeParameter(node);
        break;
      default:
        core::fatal("Unhandled case in checkUnusedIdentifiers");
    }
  }
}

bool Checker::isReferenced(ast::Symbol* symbol) {
  const SymbolReferenceLinks* links = symbolReferenceLinks_.tryGet(symbol);
  return links != nullptr && links->referenceKinds != ast::SymbolFlags::None;
}

void Checker::reportUnusedVariable(ast::Node* location, ast::DiagnosticPtr diagnostic) {
  while (ast::isBindingElement(location) || ast::isBindingPattern(location)) {
    location = location->parent;
  }
  reportUnused(location, ast::isParameterDeclaration(location) ? UnusedKind::Parameter : UnusedKind::Local,
               std::move(diagnostic));
}

void Checker::reportUnused(ast::Node* location, UnusedKind kind, ast::DiagnosticPtr diagnostic) {
  if (!core::hasFlag(location->flags, ast::NodeFlags::Ambient | ast::NodeFlags::ThisNodeOrAnySubNodesHasError)) {
    bool isError = unusedIsError(kind);
    if (isError) {
      addDiagnostic(std::move(diagnostic));
    } else {
      auto suggestion = std::make_shared<ast::Diagnostic>(*diagnostic);
      suggestion->setCategory(diagnostics::Category::Suggestion);
      addSuggestionDiagnostic(std::move(suggestion));
    }
  }
}

bool Checker::unusedIsError(UnusedKind kind) {
  switch (kind) {
    case UnusedKind::Local:
      return core::isTrue(compilerOptions_.noUnusedLocals);
    case UnusedKind::Parameter:
      return core::isTrue(compilerOptions_.noUnusedParameters);
  }
  core::fatal("Unhandled case in unusedIsError");
}

void Checker::checkUnusedClassMembers(ast::Node* node) {
  for (ast::Node* member : node->members()) {
    switch (member->kind) {
      case ast::Kind::MethodDeclaration:
      case ast::Kind::PropertyDeclaration:
      case ast::Kind::GetAccessor:
      case ast::Kind::SetAccessor: {
        if (ast::isSetAccessorDeclaration(member) &&
            core::hasFlag(ast::nodeSymbol(member)->flags(), ast::SymbolFlags::GetAccessor)) {
          break;  // Already would have reported an error on the getter.
        }
        ast::Symbol* symbol = getSymbolOfDeclaration(member);
        if (!isReferenced(symbol) &&
            (ast::hasModifier(member, ast::ModifierFlags::Private) ||
             (member->name() != nullptr && ast::isPrivateIdentifier(member->name()))) &&
            !core::hasFlag(member->flags, ast::NodeFlags::Ambient)) {
          reportUnused(member, UnusedKind::Local,
                       newDiagnosticForNode(member->name(), diagnostics::X_0_is_declared_but_its_value_is_never_read,
                                            {symbolToString(symbol)}));
        }
        break;
      }
      case ast::Kind::Constructor:
        for (ast::Node* parameter : member->parameters()) {
          if (!isReferenced(ast::nodeSymbol(parameter)) &&
              ast::hasSyntacticModifier(parameter, ast::ModifierFlags::Private)) {
            reportUnused(
                parameter, UnusedKind::Local,
                newDiagnosticForNode(parameter->name(), diagnostics::Property_0_is_declared_but_its_value_is_never_read,
                                     {std::string(ast::symbolName(ast::nodeSymbol(parameter)))}));
          }
        }
        break;
      case ast::Kind::IndexSignature:
      case ast::Kind::SemicolonClassElement:
      case ast::Kind::ClassStaticBlockDeclaration:
      case ast::Kind::JSTypeAliasDeclaration:
        // Can't be private
        break;
      default:
        core::fatal("Unhandled case in checkUnusedClassMembers");
    }
  }
}

void Checker::checkUnusedLocalsAndParameters(ast::Node* node) {
  std::vector<ast::Node*> variableParents;
  std::vector<std::pair<ast::Node*, std::vector<ast::Node*>>> importClauses;
  ast::SymbolTable* locals = ast::nodeLocals(node);
  if (locals != nullptr) {
    for (size_t localIndex = 0; localIndex < locals->size(); ++localIndex) {
      ast::Symbol* local = locals->symbolAt(localIndex);
      const SymbolReferenceLinks* refLinks = symbolReferenceLinks_.tryGet(local);
      ast::SymbolFlags referenceKinds = refLinks != nullptr ? refLinks->referenceKinds : ast::SymbolFlags::None;
      if ((core::hasFlag(local->flags(), ast::SymbolFlags::TypeParameter) &&
           (!core::hasFlag(local->flags(), ast::SymbolFlags::Variable) ||
            core::hasFlag(referenceKinds, ast::SymbolFlags::Variable))) ||
          (!core::hasFlag(local->flags(), ast::SymbolFlags::TypeParameter) &&
           (referenceKinds != ast::SymbolFlags::None || local->exportSymbol() != nullptr ||
            core::hasFlag(local->flags(), ast::SymbolFlags::ModuleExports)))) {
        continue;
      }
      for (ast::Node* declaration : local->declarations()) {
        if (ast::isVariableDeclaration(declaration) || ast::isParameterDeclaration(declaration) ||
            ast::isBindingElement(declaration)) {
          ast::Node* parent = ast::getRootDeclaration(declaration)->parent;
          if (std::ranges::find(variableParents, parent) == variableParents.end()) {
            variableParents.push_back(parent);
          }
        } else if (ast::isImportClause(declaration) || ast::isImportSpecifier(declaration) ||
                   ast::isNamespaceImport(declaration)) {
          if (!isIdentifierThatStartsWithUnderscore(declaration->name())) {
            ast::Node* importClause = importClauseFromImported(declaration);
            auto it =
                std::ranges::find(importClauses, importClause, &std::pair<ast::Node*, std::vector<ast::Node*>>::first);
            if (it == importClauses.end()) {
              importClauses.emplace_back(importClause, std::vector<ast::Node*>{declaration});
            } else {
              it->second.push_back(declaration);
            }
          }
        } else if (!ast::isTypeParameterDeclaration(declaration) && !ast::isAmbientModule(declaration)) {
          reportUnusedLocal(declaration, ast::symbolName(local));
        }
      }
    }
  }
  for (ast::Node* declaration : variableParents) {
    if (ast::isVariableDeclarationList(declaration)) {
      reportUnusedVariables(declaration);
    } else {
      reportUnusedParameters(declaration);
    }
  }
  for (const auto& [declaration, unuseds] : importClauses) {
    reportUnusedImports(declaration, unuseds);
  }
}

void Checker::reportUnusedLocal(ast::Node* node, std::string_view name) {
  const diagnostics::Message& message = ast::isTypeDeclaration(node)
                                            ? diagnostics::X_0_is_declared_but_never_used
                                            : diagnostics::X_0_is_declared_but_its_value_is_never_read;
  reportUnused(node, UnusedKind::Local,
               newDiagnosticForNode(node->name() != nullptr ? node->name() : node, message, {std::string(name)}));
}

void Checker::reportUnusedVariables(ast::Node* node) {
  std::span<ast::Node* const> declarations = node->asVariableDeclarationList()->declarations->nodes;
  if (declarations.size() > 1 &&
      std::ranges::all_of(declarations, [this](ast::Node* d) { return isUnreferencedVariableDeclaration(d); })) {
    reportUnusedVariable(node, newDiagnosticForNode(node, diagnostics::All_variables_are_unused));
  } else {
    reportUnusedVariableDeclarations(declarations);
  }
}

void Checker::reportUnusedParameters(ast::Node* node) { reportUnusedVariableDeclarations(node->parameters()); }

void Checker::reportUnusedBindingElements(ast::Node* node) {
  std::span<ast::Node* const> declarations = node->elements();
  if (declarations.size() > 1 &&
      std::ranges::all_of(declarations, [this](ast::Node* d) { return isUnreferencedVariableDeclaration(d); })) {
    reportUnusedVariable(node, newDiagnosticForNode(node, diagnostics::All_destructured_elements_are_unused));
  } else {
    reportUnusedVariableDeclarations(declarations);
  }
}

void Checker::reportUnusedVariableDeclarations(std::span<ast::Node* const> declarations) {
  for (ast::Node* declaration : declarations) {
    ast::Node* name = declaration->name();
    if (name != nullptr && !ast::isParameterPropertyDeclaration(declaration, declaration->parent) &&
        !ast::isThisParameter(declaration)) {
      if (ast::isBindingPattern(name)) {
        reportUnusedBindingElements(name);
      } else if (isUnreferencedVariableDeclaration(declaration)) {
        reportUnusedVariable(declaration,
                             newDiagnosticForNode(name, diagnostics::X_0_is_declared_but_its_value_is_never_read,
                                                  {std::string(name->text())}));
      }
    }
  }
}

bool Checker::isUnreferencedVariableDeclaration(ast::Node* node) {
  ast::Node* name = node->name();
  if (name == nullptr) {
    return true;
  }
  if (ast::isBindingPattern(name)) {
    return std::ranges::all_of(name->elements(), [this](ast::Node* e) { return isUnreferencedVariableDeclaration(e); });
  }
  if (const SymbolReferenceLinks* refLinks = symbolReferenceLinks_.tryGet(getSymbolOfDeclaration(node));
      refLinks != nullptr && core::hasFlag(refLinks->referenceKinds, ast::SymbolFlags::Variable)) {
    return false;
  }
  if (ast::isBindingElement(node) && ast::isObjectBindingPattern(node->parent)) {
    // In `{ a, ...b }, `a` is considered used since it removes a property from `b`. `b` may still be unused though.
    std::span<ast::Node* const> elements = node->parent->elements();
    ast::Node* lastElement = elements.empty() ? nullptr : elements.back();
    if (node != lastElement && hasDotDotDotToken(lastElement)) {
      return false;
    }
  }
  if ((ast::isParameterDeclaration(node) ||
       (ast::isVariableDeclaration(node) && (ast::isForInOrOfStatement(node->parent->parent) ||
                                             core::hasFlag(getCombinedNodeFlagsCached(node), ast::NodeFlags::Using))) ||
       (ast::isBindingElement(node) &&
        !(ast::isObjectBindingPattern(node->parent) && node->propertyName() == nullptr))) &&
      isIdentifierThatStartsWithUnderscore(name)) {
    return false;
  }
  return true;
}

void Checker::reportUnusedImports(ast::Node* node, std::span<ast::Node* const> unuseds) {
  size_t declarationCount = node->name() != nullptr ? 1 : 0;
  ast::Node* namedBindings = node->asImportClause()->namedBindings;
  if (namedBindings != nullptr) {
    if (ast::isNamespaceImport(namedBindings)) {
      declarationCount++;
    } else {
      declarationCount += namedBindings->elements().size();
    }
  }
  if (declarationCount > 1 && declarationCount == unuseds.size()) {
    reportUnused(node, UnusedKind::Local,
                 newDiagnosticForNode(node->parent, diagnostics::All_imports_in_import_declaration_are_unused));
  } else {
    for (ast::Node* unused : unuseds) {
      reportUnusedLocal(unused, unused->name()->text());
    }
  }
}

bool isIdentifierThatStartsWithUnderscore(ast::Node* node) {
  return ast::isIdentifier(node) && !node->text().empty() && node->text()[0] == '_';
}

ast::Node* importClauseFromImported(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ImportClause:
      return node;
    case ast::Kind::NamespaceImport:
      return node->parent;
    default:
      return node->parent->parent;
  }
}

void Checker::checkUnusedInferTypeParameter(ast::Node* node) {
  ast::Node* typeParameter = node->asInferTypeNode()->typeParameter;
  if (isUnreferencedTypeParameter(typeParameter)) {
    reportUnused(node, UnusedKind::Parameter,
                 newDiagnosticForNode(typeParameter->name(), diagnostics::X_0_is_declared_but_never_used,
                                      {std::string(typeParameter->name()->text())}));
  }
}

void Checker::checkUnusedTypeParameters(ast::Node* node) {
  if (!allDeclarationsInSameSourceFile(getSymbolOfDeclaration(node))) {
    return;
  }
  ast::NodeList* typeParameterList = node->typeParameterList();
  if (typeParameterList == nullptr) {
    return;
  }
  if (typeParameterList->nodes.size() > 1 && std::ranges::all_of(typeParameterList->nodes, [this](ast::Node* tp) {
        return isUnreferencedTypeParameter(tp);
      })) {
    ast::SourceFile* file = ast::getSourceFileOfNode(node);
    core::TextRange loc = rangeOfTypeParameters(file, typeParameterList);
    reportUnused(node, UnusedKind::Parameter,
                 ast::newDiagnostic(file, loc, diagnostics::All_type_parameters_are_unused));
  } else {
    for (ast::Node* typeParameter : typeParameterList->nodes) {
      if (isUnreferencedTypeParameter(typeParameter)) {
        reportUnused(node, UnusedKind::Parameter,
                     newDiagnosticForNode(typeParameter, diagnostics::X_0_is_declared_but_never_used,
                                          {std::string(typeParameter->name()->text())}));
      }
    }
  }
}

bool Checker::isUnreferencedTypeParameter(ast::Node* typeParameter) {
  const SymbolReferenceLinks* refLinks = symbolReferenceLinks_.tryGet(getMergedSymbol(ast::nodeSymbol(typeParameter)));
  return (refLinks == nullptr || !core::hasFlag(refLinks->referenceKinds, ast::SymbolFlags::TypeParameter)) &&
         !isIdentifierThatStartsWithUnderscore(typeParameter->name());
}

void Checker::checkUnusedRenamedBindingElements() {
  for (ast::Node* node : renamedBindingElementsInTypes_) {
    const SymbolReferenceLinks* refLinks = symbolReferenceLinks_.tryGet(getSymbolOfDeclaration(node));
    if (refLinks == nullptr || refLinks->referenceKinds == ast::SymbolFlags::None) {
      ast::Node* wrappingDeclaration = ast::walkUpBindingElementsAndPatterns(node);
      TSPP_ASSERT(ast::isPartOfParameterDeclaration(wrappingDeclaration),
                  "Only parameter declaration should be checked here");
      ast::DiagnosticPtr diagnostic = newDiagnosticForNode(
          node->name(), diagnostics::X_0_is_an_unused_renaming_of_1_Did_you_intend_to_use_it_as_a_type_annotation,
          {scanner::declarationNameToString(node->name()), scanner::declarationNameToString(node->propertyName())});
      if (wrappingDeclaration->type() == nullptr) {
        // entire parameter does not have type annotation, suggest adding an annotation
        diagnostic->addRelatedInfo(ast::newDiagnostic(
            ast::getSourceFileOfNode(wrappingDeclaration),
            core::TextRange(wrappingDeclaration->end(), wrappingDeclaration->end()),
            diagnostics::We_can_only_write_a_type_for_0_by_adding_a_type_for_the_entire_parameter_here,
            {scanner::declarationNameToString(node->propertyName())}));
      }
      addDiagnostic(std::move(diagnostic));
    }
  }
}

void Checker::checkExpressionStatement(ast::Node* node) {
  checkGrammarStatementInAmbientContext(node);
  checkExpression(node->expression());
}

Type* Checker::getTypeOfExpression(ast::Node* node) {
  Type* quickType = getQuickTypeOfExpression(node);
  if (quickType != nullptr) {
    return quickType;
  }
  auto it = flowTypeCache_.find(node);
  if (it != flowTypeCache_.end()) {
    return it->second;
  }
  uint32_t startInvocationCount = flowInvocationCount_;
  Type* t = checkExpressionEx(node, CheckMode::TypeOnly);
  if (flowInvocationCount_ != startInvocationCount) {
    flowTypeCache_[node] = t;
  }
  return t;
}

Type* Checker::getQuickTypeOfExpression(ast::Node* node) {
  ast::Node* expr = ast::skipParentheses(node);
  if (ast::isAwaitExpression(expr)) {
    Type* t = getQuickTypeOfExpression(expr->expression());
    if (t != nullptr) {
      return getAwaitedType(t);
    }
    return nullptr;
  }
  // Optimize for the common case of a call to a function with a single non-generic call
  // signature where we can just fetch the return type without checking the arguments.
  if (ast::isCallExpression(expr) && expr->expression()->kind != ast::Kind::SuperKeyword &&
      !ast::isRequireCall(expr, true /*requireStringLiteralLikeArgument*/) && !isSymbolOrSymbolForCall(expr) &&
      !ast::isImportCall(expr)) {
    if (isCallChain(expr)) {
      return getReturnTypeOfSingleNonGenericSignatureOfCallChain(expr);
    }
    return getReturnTypeOfSingleNonGenericSignature(checkNonNullExpression(expr->expression()), SignatureKind::Call);
  }
  if (ast::isNewExpression(expr)) {
    return getReturnTypeOfSingleNonGenericSignature(checkNonNullExpression(expr->expression()),
                                                    SignatureKind::Construct);
  }
  if (ast::isAssertionExpression(expr) && !ast::isConstTypeReference(expr->type())) {
    return getTypeFromTypeNode(expr->type());
  }
  if (ast::isLiteralExpression(node) || ast::isBooleanLiteral(node)) {
    return checkExpression(node);
  }
  return nullptr;
}

Type* Checker::getReturnTypeOfSingleNonGenericSignature(Type* funcType, SignatureKind kind) {
  Signature* signature = getSingleSignature(funcType, kind, true /*allowMembers*/);
  if (signature != nullptr && signatureTypeParameters(signature).empty()) {
    return getReturnTypeOfSignature(signature);
  }
  return nullptr;
}

Type* Checker::getReturnTypeOfSingleNonGenericSignatureOfCallChain(ast::Node* expr) {
  Type* funcType = checkExpression(expr->expression());
  Type* nonOptionalType = getOptionalExpressionType(funcType, expr->expression());
  Type* returnType = getReturnTypeOfSingleNonGenericSignature(funcType, SignatureKind::Call);
  if (returnType != nullptr) {
    return propagateOptionalTypeMarker(returnType, expr, nonOptionalType != funcType);
  }
  return nullptr;
}

Type* Checker::checkNonNullExpression(ast::Node* node) { return checkNonNullType(checkExpression(node), node); }

Type* Checker::checkNonNullType(Type* t, ast::Node* node) {
  return checkNonNullTypeWithReporter(t, node, &Checker::reportObjectPossiblyNullOrUndefinedError);
}

Type* Checker::checkNonNullTypeWithReporter(Type* t, ast::Node* node,
                                            void (Checker::*reportError)(ast::Node*, TypeFacts)) {
  if (strictNullChecks_ && core::hasFlag(t->flags, TypeFlags::Unknown)) {
    if (ast::isEntityNameExpression(node)) {
      std::string nodeText = entityNameToString(node);
      if (nodeText.size() < 100) {
        error(node, diagnostics::X_0_is_of_type_unknown, {std::move(nodeText)});
        return errorType_;
      }
    }
    error(node, diagnostics::Object_is_of_type_unknown);
    return errorType_;
  }
  TypeFacts facts = getTypeFacts(t, TypeFacts::IsUndefinedOrNull);
  if (core::hasFlag(facts, TypeFacts::IsUndefinedOrNull)) {
    (this->*reportError)(node, facts);
    Type* nonNullable = getNonNullableType(t);
    if (core::hasFlag(nonNullable->flags, TypeFlags::Nullable | TypeFlags::Never)) {
      return errorType_;
    }
    return nonNullable;
  }
  return t;
}

Type* Checker::checkNonNullNonVoidType(Type* t, ast::Node* node) {
  Type* nonNullType = checkNonNullType(t, node);
  if (core::hasFlag(nonNullType->flags, TypeFlags::Void)) {
    if (ast::isEntityNameExpression(node)) {
      std::string nodeText = entityNameToString(node);
      if (ast::isIdentifier(node) && nodeText == "undefined") {
        error(node, diagnostics::The_value_0_cannot_be_used_here, {std::move(nodeText)});
        return nonNullType;
      }
      if (nodeText.size() < 100) {
        error(node, diagnostics::X_0_is_possibly_undefined, {std::move(nodeText)});
        return nonNullType;
      }
    }
    error(node, diagnostics::Object_is_possibly_undefined);
  }
  return nonNullType;
}

void Checker::reportObjectPossiblyNullOrUndefinedError(ast::Node* node, TypeFacts facts) {
  std::string nodeText;
  if (ast::isEntityNameExpression(node)) {
    nodeText = entityNameToString(node);
  }
  if (node->kind == ast::Kind::NullKeyword) {
    error(node, diagnostics::The_value_0_cannot_be_used_here, {"null"});
    return;
  }
  if (!nodeText.empty() && nodeText.size() < 100) {
    if (ast::isIdentifier(node) && nodeText == "undefined") {
      error(node, diagnostics::The_value_0_cannot_be_used_here, {"undefined"});
      return;
    }
    const diagnostics::Message& msg =
        core::hasFlag(facts, TypeFacts::IsUndefined)
            ? (core::hasFlag(facts, TypeFacts::IsNull) ? diagnostics::X_0_is_possibly_null_or_undefined
                                                       : diagnostics::X_0_is_possibly_undefined)
            : diagnostics::X_0_is_possibly_null;
    error(node, msg, {std::move(nodeText)});
  } else {
    const diagnostics::Message& msg =
        core::hasFlag(facts, TypeFacts::IsUndefined)
            ? (core::hasFlag(facts, TypeFacts::IsNull) ? diagnostics::Object_is_possibly_null_or_undefined
                                                       : diagnostics::Object_is_possibly_undefined)
            : diagnostics::Object_is_possibly_null;
    error(node, msg);
  }
}

void Checker::reportCannotInvokePossiblyNullOrUndefinedError(ast::Node* node, TypeFacts facts) {
  const diagnostics::Message& msg =
      core::hasFlag(facts, TypeFacts::IsUndefined)
          ? (core::hasFlag(facts, TypeFacts::IsNull)
                 ? diagnostics::Cannot_invoke_an_object_which_is_possibly_null_or_undefined
                 : diagnostics::Cannot_invoke_an_object_which_is_possibly_undefined)
          : diagnostics::Cannot_invoke_an_object_which_is_possibly_null;
  error(node, msg);
}

Type* Checker::checkExpressionCached(ast::Node* node) { return checkExpressionCachedEx(node, CheckMode::Normal); }

Type* Checker::checkExpressionCachedEx(ast::Node* node, CheckMode checkMode) {
  if (checkMode != CheckMode::Normal) {
    return checkExpressionEx(node, checkMode);
  }
  StoreKey sk;
  if (activeTask_ != nullptr || hasCommittedToStore_) {
    sk = store_->nodeKey(node);
    if (sk.valid()) {
      if (uint32_t id = readStoreCell(store_->exprTypes(), sk); id != 0) {
        return storeTypeById(id);
      }
    }
  }
  bool inTable = activeTask_ != nullptr && sk.valid();
  TypeNodeLinks* links = inTable && !sharesClaims() ? typeNodeLinks_.tryGet(node) : typeNodeLinks_.get(node);
  if (links != nullptr) {
    if (Type* t = loadPublished(links->resolvedType); t != nullptr) {
      if (inTable) {
        recordLinkedResult(store_->exprTypes(), sk.file, sk.key, t->id);
      }
      return t;
    }
  }
  auto compute = [&] {
    TSPP_CENSUS_NODE_MISS(ExprType, node);
    // Ignore transient flow types when computing a type that will be cached.
    auto saveFlowLoopStack = std::move(flowLoopStack_);
    auto saveFlowTypeCache = std::move(flowTypeCache_);
    flowLoopStack_.clear();
    flowTypeCache_.clear();
    Type* t = checkExpressionEx(node, checkMode);
    flowTypeCache_ = std::move(saveFlowTypeCache);
    flowLoopStack_ = std::move(saveFlowLoopStack);
    return t;
  };
  auto check = [&]() -> Type* {
    if (!inTable) {
      Type* t = compute();
      if (sharesClaims()) {
        return publishOnce(links->resolvedType, t);
      }
      storeField(links->resolvedType, t);
      return t;
    }
    store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
    Type* t = compute();
    if (activeTask_->read(store_->exprTypes(), sk.file, sk.key) == 0) {
      if (sharesClaims()) {
        t = publishOnce(links->resolvedType, t);
      }
      activeTask_->writeWithPayloads(store_->exprTypes(), sk.file, sk.key, t->id, frame.peek());
      frame.commitAndDrop();
    }
    return t;
  };
  if (!sharesClaims()) {
    return check();
  }
  // A file checks an export or return expression directly. An importer can reach
  // the same expression through a symbol or signature. Claim it before checking
  // its children and queuing deferred work. A wait cycle already requires a recheck.
  return withClaimOr(
      links->claim,
      [&] {
        Type* published = loadPublished(links->resolvedType);
        return published != nullptr ? published : check();
      },
      [&] { return errorType_; });
}

Type* Checker::checkExpressionWithContextualType(ast::Node* node, Type* contextualType,
                                                 InferenceContext* inferenceContext, CheckMode checkMode) {
  ast::Node* contextNode = getContextNode(node);
  pushContextualType(contextNode, contextualType, false /*isCache*/);
  pushInferenceContext(contextNode, inferenceContext);
  Type* t = checkExpressionEx(node, checkMode | CheckMode::Contextual |
                                        (inferenceContext != nullptr ? CheckMode::Inferential : CheckMode::Normal));
  // In CheckMode.Inferential we collect intra-expression inference sites to process before fixing any type
  // parameters. This information is no longer needed after the call to checkExpression.
  if (inferenceContext != nullptr && !inferenceContext->intraExpressionInferenceSites.empty()) {
    inferenceContext->intraExpressionInferenceSites.clear();
  }
  // We strip literal freshness when an appropriate contextual type is present such that contextually typed
  // literals always preserve their literal types (otherwise they might widen during type inference). An alternative
  // here would be to not mark contextually typed literals as fresh in the first place.
  if (maybeTypeOfKind(t, TypeFlags::Literal) &&
      isLiteralOfContextualType(t, instantiateContextualType(contextualType, node, ContextFlags::None))) {
    t = getRegularTypeOfLiteralType(t);
  }
  popInferenceContext();
  popContextualType();
  return t;
}

ast::Node* Checker::getContextNode(ast::Node* node) {
  if (ast::isJsxAttributes(node) && !ast::isJsxSelfClosingElement(node->parent)) {
    // Needs to be the root JsxElement, so it encompasses the attributes _and_ the children (which are essentially
    // part of the attributes)
    return node->parent->parent;
  }
  return node;
}

Type* Checker::getContextFreeTypeOfExpression(ast::Node* node) {
  if (auto it = contextFreeTypes_.find(node); it != contextFreeTypes_.end() && it->second != nullptr) {
    return it->second;
  }
  pushContextualType(node, anyType_, false /*isCache*/);
  Type* t = checkExpressionEx(node, CheckMode::SkipContextSensitive);
  contextFreeTypes_[node] = t;
  popContextualType();
  return t;
}

Type* Checker::checkExpression(ast::Node* node) { return checkExpressionEx(node, CheckMode::Normal); }

Type* Checker::checkExpressionEx(ast::Node* node, CheckMode checkMode) {
  ast::Node* saveCurrentNode = currentNode_;
  currentNode_ = node;
  instantiationCount_ = 0;
  Type* uninstantiatedType = checkExpressionWorker(node, checkMode);
  Type* t = instantiateTypeWithSingleGenericCallSignature(node, uninstantiatedType, checkMode);
  if (isConstEnumObjectType(t)) {
    checkConstEnumAccess(node, t);
  }
  currentNode_ = saveCurrentNode;
  return t;
}

void Checker::checkConstEnumAccess(ast::Node* node, Type* t) {
  ast::Node* parent = node->parent;
  bool ok =
      (parent != nullptr && ast::isPropertyAccessExpression(parent) && parent->expression() == node) ||
      (parent != nullptr && ast::isElementAccessExpression(parent) && parent->expression() == node) ||
      (((ast::isIdentifier(node) || ast::isQualifiedName(node)) && isInRightSideOfImportOrExportAssignment(node)) ||
       (parent != nullptr && ast::isTypeQueryNode(parent) && parent->asTypeQueryNode()->exprName == node)) ||
      (parent != nullptr && ast::isExportSpecifier(parent));
  if (!ok) {
    error(
        node,
        diagnostics::
            X_const_enums_can_only_be_used_in_property_or_index_access_expressions_or_the_right_hand_side_of_an_import_declaration_or_export_assignment_or_type_query);
  }
  bool shouldCheckAmbient = core::isTrue(compilerOptions_.isolatedModules);
  if (!shouldCheckAmbient && core::isTrue(compilerOptions_.verbatimModuleSyntax) && ok &&
      (ast::isIdentifier(node) || ast::isQualifiedName(node) || ast::isPropertyAccessExpression(node))) {
    shouldCheckAmbient = resolveName(node, ast::getFirstIdentifier(node)->text(), ast::SymbolFlags::Alias, nullptr,
                                     false, true) == nullptr;
  }
  if (shouldCheckAmbient) {
    TSPP_ASSERT(core::hasFlag(t->symbol->flags(), ast::SymbolFlags::ConstEnum), "Expected const enum symbol");
    ast::Node* constEnumDeclaration = t->symbol->valueDeclaration();
    auto* redirect =
        program_.getProjectReferenceFromOutputDts(ast::getSourceFileOfNode(constEnumDeclaration)->parseOptions.pathKey);
    if (core::hasFlag(constEnumDeclaration->flags, ast::NodeFlags::Ambient) &&
        !ast::isValidTypeOnlyAliasUseSite(node) &&
        (redirect == nullptr || !core::shouldPreserveConstEnums(*redirect->resolved->compilerOptions()))) {
      error(node, diagnostics::Cannot_access_ambient_const_enums_when_0_is_enabled,
            {std::string(getIsolatedModulesLikeFlagName())});
    }
  }
}

Type* Checker::instantiateTypeWithSingleGenericCallSignature(ast::Node* node, Type* t, CheckMode checkMode) {
  if (!core::hasFlag(checkMode, CheckMode::Inferential | CheckMode::SkipGenericFunctions)) {
    return t;
  }
  Signature* callSignature = getSingleSignature(t, SignatureKind::Call, true /*allowMembers*/);
  Signature* constructSignature = getSingleSignature(t, SignatureKind::Construct, true /*allowMembers*/);
  Signature* signature = callSignature != nullptr ? callSignature : constructSignature;
  std::span<Type* const> sigTypeParams =
      signature != nullptr ? signatureTypeParameters(signature) : std::span<Type* const>{};
  if (signature == nullptr || sigTypeParams.empty()) {
    return t;
  }
  Type* contextualType = getApparentTypeOfContextualType(node, ContextFlags::NoConstraints);
  if (contextualType == nullptr) {
    return t;
  }
  Signature* contextualSignature = getSingleSignature(
      getNonNullableType(contextualType), callSignature != nullptr ? SignatureKind::Call : SignatureKind::Construct,
      false /*allowMembers*/);
  if (contextualSignature == nullptr || !signatureTypeParameters(contextualSignature).empty()) {
    return t;
  }
  if (core::hasFlag(checkMode, CheckMode::SkipGenericFunctions)) {
    skippedGenericFunction(node, checkMode);
    return anyFunctionType_;
  }
  InferenceContext* context = getInferenceContext(node);
  // We have an expression that is an argument of a generic function for which we are performing
  // type argument inference. The expression is of a function type with a single generic call
  // signature and a contextual function type with a single non-generic call signature. Now check
  // if the outer function returns a function type with a single non-generic call signature and
  // if some of the outer function type parameters have no inferences so far. If so, we can
  // potentially add inferred type parameters to the outer function return type.
  Signature* returnSignature = nullptr;
  if (context->signature != nullptr) {
    if (Type* returnType = getReturnTypeOfSignature(context->signature); returnType != nullptr) {
      returnSignature = getSingleCallOrConstructSignature(returnType);
    }
  }
  if (returnSignature != nullptr && signatureTypeParameters(returnSignature).empty() &&
      !std::ranges::all_of(context->inferences, [](InferenceInfo* info) { return hasInferenceCandidates(info); })) {
    // Instantiate the signature with its own type parameters as type arguments, possibly
    // renaming the type parameters to ensure they have unique names.
    std::vector<Type*> uniqueTypeParameters = getUniqueTypeParameters(context, sigTypeParams);
    Signature* instantiatedSignature = getSignatureInstantiationWithoutFillingInTypeArguments(
        signature, arena_.copyArray<Type*>(uniqueTypeParameters));
    // Infer from the parameters of the instantiated signature to the parameters of the
    // contextual signature starting with an empty set of inference candidates.
    std::vector<InferenceInfo*> inferences;
    for (InferenceInfo* info : context->inferences) {
      inferences.push_back(newInferenceInfo(info->typeParameter));
    }
    applyToParameterTypes(instantiatedSignature, contextualSignature, [&](Type* source, Type* target) {
      inferTypes(inferences, source, target, InferencePriorityNone, true /*contravariant*/);
    });
    if (std::ranges::any_of(inferences, [](InferenceInfo* info) { return hasInferenceCandidates(info); })) {
      // We have inference candidates, indicating that one or more type parameters are referenced
      // in the parameter types of the contextual signature. Now also infer from the return type.
      applyToReturnTypes(instantiatedSignature, contextualSignature, [&](Type* source, Type* target) {
        inferTypes(inferences, source, target, InferencePriorityNone, false);
      });
      // If the type parameters for which we produced candidates do not have any inferences yet,
      // we adopt the new inference candidates and add the type parameters of the expression type
      // to the set of inferred type parameters for the outer function return type.
      if (!hasOverlappingInferences(context->inferences, inferences)) {
        mergeInferences(context->inferences, inferences);
        context->inferredTypeParameters.insert(context->inferredTypeParameters.end(), uniqueTypeParameters.begin(),
                                               uniqueTypeParameters.end());
        return getOrCreateTypeFromSignature(instantiatedSignature);
      }
    }
  }
  // The signature may reference any outer inference contexts, but we map pop off and then apply new inference
  // contexts, and thus get different inferred types. That this is cached on the *first* such attempt is not
  // currently an issue, since expression types *also* get cached on the first pass.
  return getOrCreateTypeFromSignature(
      instantiateSignatureInContextOf(signature, contextualSignature, context, nullptr));
}

std::vector<Type*> Checker::getUniqueTypeParameters(InferenceContext* context, std::span<Type* const> typeParameters) {
  std::vector<Type*> oldTypeParameters;
  std::vector<Type*> newTypeParameters;
  std::vector<Type*> result;
  result.reserve(typeParameters.size());
  for (Type* tp : typeParameters) {
    std::string_view name = tp->symbol->name();
    if (hasTypeParameterByName(context->inferredTypeParameters, name) || hasTypeParameterByName(result, name)) {
      std::vector<Type*> existing = context->inferredTypeParameters;
      existing.insert(existing.end(), result.begin(), result.end());
      std::string newName = getUniqueTypeParameterName(existing, name);
      ast::Symbol* symbol = newSymbol(ast::SymbolFlags::TypeParameter, newName);
      Type* fresh = newTypeParameter(symbol);
      fresh->asTypeParameter()->target = tp;
      oldTypeParameters.push_back(tp);
      newTypeParameters.push_back(fresh);
      result.push_back(fresh);
    } else {
      result.push_back(tp);
    }
  }
  if (!newTypeParameters.empty()) {
    TypeMapper* mapper = newTypeMapper(arena_, oldTypeParameters, newTypeParameters);
    for (Type* tp : newTypeParameters) {
      tp->asTypeParameter()->mapper = mapper;
    }
  }
  return result;
}

bool hasTypeParameterByName(std::span<Type* const> typeParameters, std::string_view name) {
  return std::ranges::any_of(typeParameters, [&](Type* tp) { return tp->symbol->name() == name; });
}

std::string getUniqueTypeParameterName(std::span<Type* const> typeParameters, std::string_view baseName) {
  while (baseName.size() > 1 && baseName.back() >= '0' && baseName.back() <= '9') {
    baseName.remove_suffix(1);
  }
  for (int index = 1;; ++index) {
    std::string augmentedName = std::string(baseName) + std::to_string(index);
    if (!hasTypeParameterByName(typeParameters, augmentedName)) {
      return augmentedName;
    }
  }
}

Type* Checker::checkExpressionWorker(ast::Node* node, CheckMode checkMode) {
  switch (node->kind) {
    case ast::Kind::Identifier:
      return checkIdentifier(node, checkMode);
    case ast::Kind::NullKeyword:
      return nullWideningType_;
    case ast::Kind::StringLiteral:
    case ast::Kind::NoSubstitutionTemplateLiteral:
      return getFreshTypeOfLiteralType(getStringLiteralType(node->text()));
    case ast::Kind::NumericLiteral:
      checkGrammarNumericLiteral(node->asNumericLiteral());
      return getFreshTypeOfLiteralType(getNumberLiteralType(jsnum::fromString(node->text())));
    case ast::Kind::BigIntLiteral: {
      checkGrammarBigIntLiteral(node->asBigIntLiteral());
      jsnum::PseudoBigInt bi = jsnum::newPseudoBigInt(jsnum::parsePseudoBigInt(node->text()), false /*negative*/);
      return getFreshTypeOfLiteralType(getBigIntLiteralType(BigIntValue{bi.negative, bi.base10Value}));
    }
    case ast::Kind::TrueKeyword:
      return trueType_;
    case ast::Kind::FalseKeyword:
      return falseType_;
    case ast::Kind::TemplateExpression:
      return checkTemplateExpression(node);
    case ast::Kind::RegularExpressionLiteral:
      return checkRegularExpressionLiteral(node);
    case ast::Kind::ParenthesizedExpression:
      return checkParenthesizedExpression(node, checkMode);
    case ast::Kind::TypeOfExpression:
      return checkTypeOfExpression(node);
    case ast::Kind::NonNullExpression:
      return checkNonNullAssertion(node);
    case ast::Kind::VoidExpression:
      return checkVoidExpression(node);
    case ast::Kind::PrefixUnaryExpression:
      return checkPrefixUnaryExpression(node);
    case ast::Kind::PostfixUnaryExpression:
      return checkPostfixUnaryExpression(node);
    case ast::Kind::BinaryExpression:
      return checkBinaryExpression(node, checkMode);
    case ast::Kind::ConditionalExpression:
      return checkConditionalExpression(node, checkMode);
    case ast::Kind::OmittedExpression:
      return undefinedWideningType_;
    case ast::Kind::PrivateIdentifier:
      return checkPrivateIdentifierExpression(node);
    case ast::Kind::ThisKeyword:
      return checkThisExpression(node);
    case ast::Kind::SuperKeyword:
      return checkSuperExpression(node);
    case ast::Kind::ArrayLiteralExpression:
      return checkArrayLiteral(node, checkMode);
    case ast::Kind::ObjectLiteralExpression:
      return checkObjectLiteral(node, checkMode);
    case ast::Kind::PropertyAccessExpression:
      return checkPropertyAccessExpression(node, checkMode, false /*writeOnly*/);
    case ast::Kind::QualifiedName:
      return checkQualifiedName(node, checkMode);
    case ast::Kind::ElementAccessExpression:
      return checkIndexedAccess(node, checkMode);
    case ast::Kind::CallExpression:
      if (ast::isImportCall(node)) {
        return checkImportCallExpression(node);
      }
      return checkCallExpression(node, checkMode);
    case ast::Kind::NewExpression:
      return checkCallExpression(node, checkMode);
    case ast::Kind::TaggedTemplateExpression:
      return checkTaggedTemplateExpression(node);
    case ast::Kind::ClassExpression:
      return checkClassExpression(node);
    case ast::Kind::FunctionExpression:
    case ast::Kind::ArrowFunction:
      return checkFunctionExpressionOrObjectLiteralMethod(node, checkMode);
    case ast::Kind::TypeAssertionExpression:
    case ast::Kind::AsExpression:
      return checkAssertion(node, checkMode);
    case ast::Kind::ExpressionWithTypeArguments:
      return checkExpressionWithTypeArguments(node);
    case ast::Kind::SatisfiesExpression:
      return checkSatisfiesExpression(node);
    case ast::Kind::MetaProperty:
      return checkMetaProperty(node);
    case ast::Kind::DeleteExpression:
      return checkDeleteExpression(node);
    case ast::Kind::AwaitExpression:
      return checkAwaitExpression(node);
    case ast::Kind::SpreadElement:
      return checkSpreadExpression(node, checkMode);
    case ast::Kind::YieldExpression:
      return checkYieldExpression(node);
    case ast::Kind::SyntheticExpression:
      return checkSyntheticExpression(node);
    case ast::Kind::JsxExpression:
      return checkJsxExpression(node, checkMode);
    case ast::Kind::JsxElement:
      return checkJsxElement(node, checkMode);
    case ast::Kind::JsxSelfClosingElement:
      return checkJsxSelfClosingElement(node, checkMode);
    case ast::Kind::JsxFragment:
      return checkJsxFragment(node);
    case ast::Kind::JsxAttributes:
      return checkJsxAttributes(node, checkMode);
    case ast::Kind::JsxOpeningElement:
      core::fatal("Should never directly check a JsxOpeningElement");
    default:
      return errorType_;
  }
}

Type* Checker::checkPrivateIdentifierExpression(ast::Node* node) {
  checkGrammarPrivateIdentifierExpression(node);
  ast::Symbol* symbol = getSymbolForPrivateIdentifierExpression(node);
  if (symbol != nullptr) {
    markPropertyAsReferenced(symbol, nullptr /*nodeForCheckWriteOnly*/, false /*isSelfTypeAccess*/);
  }
  return anyType_;
}

ast::Symbol* Checker::getSymbolForPrivateIdentifierExpression(ast::Node* node) {
  if (sharesClaims()) {
    return cachedResolvedSymbol(node, store_->resolvedSymbols(),
                                [&] { return lookupSymbolForPrivateIdentifierDeclaration(node->text(), node); });
  }
  SymbolNodeLinks* links = symbolNodeLinks_.get(node);
  if (links->resolvedSymbol == nullptr) {
    TSPP_CENSUS_NODE_MISS(ResolvedSymbol, node);
    links->resolvedSymbol = lookupSymbolForPrivateIdentifierDeclaration(node->text(), node);
  }
  return links->resolvedSymbol;
}

Type* Checker::checkSuperExpression(ast::Node* node) {
  bool isCallExpression = ast::isCallExpression(node->parent) && node->parent->expression() == node;
  ast::Node* immediateContainer = getSuperContainer(node, true /*stopOnFunctions*/);
  ast::Node* container = immediateContainer;
  // adjust the container reference in case if super is used inside arrow functions with arbitrarily deep nesting
  if (!isCallExpression) {
    while (container != nullptr && ast::isArrowFunction(container)) {
      container = getSuperContainer(container, true /*stopOnFunctions*/);
    }
  }
  auto isLegalUsageOfSuperExpression = [&]() -> bool {
    if (isCallExpression) {
      // TS 1.0 SPEC (April 2014): 4.8.1
      // Super calls are only permitted in constructors of derived classes
      return ast::isConstructorDeclaration(container);
    }
    // TS 1.0 SPEC (April 2014)
    // 'super' property access is allowed
    // - In a constructor, instance member function, instance member accessor, or instance member variable
    //   initializer where this references a derived class instance
    // - In a static member function or static member accessor

    // topmost container must be something that is directly nested in the class declaration\object literal
    // expression
    if (ast::isClassLike(container->parent) || ast::isObjectLiteralExpression(container->parent)) {
      switch (container->kind) {
        case ast::Kind::MethodDeclaration:
        case ast::Kind::MethodSignature:
        case ast::Kind::GetAccessor:
        case ast::Kind::SetAccessor:
        case ast::Kind::PropertyDeclaration:
          return true;
        case ast::Kind::ClassStaticBlockDeclaration:
          return ast::isStatic(container);
        case ast::Kind::PropertySignature:
        case ast::Kind::Constructor:
          return !ast::isStatic(container);
        default:
          return false;
      }
    }
    return false;
  };
  if (container == nullptr || !isLegalUsageOfSuperExpression()) {
    // issue more specific error if super is used in computed property name
    // class A { foo() { return "1" }}
    // class B {
    //     [super.foo()]() {}
    // }
    ast::Node* current = ast::findAncestorOrQuit(node, [&](ast::Node* n) {
      if (n == container) {
        return ast::FindAncestorResult::Quit;
      }
      if (ast::isComputedPropertyName(n)) {
        return ast::FindAncestorResult::True;
      }
      return ast::FindAncestorResult::False;
    });
    if (current != nullptr && ast::isComputedPropertyName(current)) {
      error(node, diagnostics::X_super_cannot_be_referenced_in_a_computed_property_name);
    } else if (isCallExpression) {
      error(node,
            diagnostics::Super_calls_are_not_permitted_outside_constructors_or_in_nested_functions_inside_constructors);
    } else if (container == nullptr || container->parent == nullptr ||
               !(ast::isClassLike(container->parent) || ast::isObjectLiteralExpression(container->parent))) {
      error(node,
            diagnostics::X_super_can_only_be_referenced_in_members_of_derived_classes_or_object_literal_expressions);
    } else {
      error(
          node,
          diagnostics::
              X_super_property_access_is_permitted_only_in_a_constructor_member_function_or_member_accessor_of_a_derived_class);
    }
    return errorType_;
  }
  if (!isCallExpression && ast::isConstructorDeclaration(immediateContainer)) {
    checkThisBeforeSuper(
        node, container,
        diagnostics::X_super_must_be_called_before_accessing_a_property_of_super_in_the_constructor_of_a_derived_class);
  }
  if (container->parent->kind == ast::Kind::ObjectLiteralExpression) {
    // for object literal assume that type of 'super' is 'any'
    return anyType_;
  }
  // at this point the only legal case for parent is ClassLikeDeclaration
  ast::Node* classLikeDeclaration = container->parent;
  if (ast::getClassExtendsHeritageElement(classLikeDeclaration) == nullptr) {
    error(node, diagnostics::X_super_can_only_be_referenced_in_a_derived_class);
    return errorType_;
  }
  if (classDeclarationExtendsNull(classLikeDeclaration)) {
    if (isCallExpression) {
      return errorType_;
    }
    return nullWideningType_;
  }
  Type* classType = getDeclaredTypeOfSymbol(getSymbolOfDeclaration(classLikeDeclaration));
  Type* baseClassType = nullptr;
  if (classType != nullptr) {
    std::span<Type* const> baseTypes = getBaseTypes(classType);
    if (!baseTypes.empty()) {
      baseClassType = baseTypes[0];
    }
  }
  if (baseClassType == nullptr) {
    return errorType_;
  }
  if (ast::isConstructorDeclaration(container) && isInConstructorArgumentInitializer(node, container)) {
    // issue custom error message for super property access in constructor arguments (to be aligned with old
    // compiler)
    error(node, diagnostics::X_super_cannot_be_referenced_in_constructor_arguments);
    return errorType_;
  }
  if (ast::isStatic(container) || isCallExpression) {
    if (!isCallExpression && languageVersion_ <= core::ScriptTarget::ES2021 &&
        (ast::isPropertyDeclaration(container) || ast::isClassStaticBlockDeclaration(container))) {
      // for `super.x` or `super[x]` in a static initializer, mark all enclosing
      // block scope containers so that we can report potential collisions with
      // `Reflect`.
      for (ast::Node* current = ast::getEnclosingBlockScopeContainer(node->parent); current != nullptr;
           current = ast::getEnclosingBlockScopeContainer(current)) {
        if (!ast::isSourceFile(current) || ast::isExternalOrCommonJSModule(current->asSourceFile())) {
          nodeLinks_.get(current)->flags |= NodeCheckFlags::ContainsSuperPropertyInStaticInitializer;
        }
      }
    }
    return getBaseConstructorTypeOfClass(classType);
  }
  return getTypeWithThisArgument(baseClassType, interfaceThisType(classType->asInterfaceType()), false);
}

bool Checker::isInConstructorArgumentInitializer(ast::Node* node, ast::Node* constructorDecl) {
  return ast::findAncestorOrQuit(node, [&](ast::Node* n) {
           if (ast::isFunctionLikeDeclaration(n)) {
             return ast::FindAncestorResult::Quit;
           }
           if (ast::isParameterDeclaration(n) && n->parent == constructorDecl) {
             return ast::FindAncestorResult::True;
           }
           return ast::FindAncestorResult::False;
         }) != nullptr;
}

Type* Checker::checkTemplateExpression(ast::Node* node) {
  ast::TemplateExpression* expr = node->asTemplateExpression();
  auto spans = expr->templateSpans->nodes;
  std::vector<std::string_view> texts;
  std::vector<Type*> types;
  texts.reserve(spans.size() + 1);
  types.reserve(spans.size());
  texts.push_back(expr->head->text());

  for (ast::Node* span : spans) {
    ast::Node* spanExpr = span->expression();
    Type* t = checkExpression(spanExpr);
    if (maybeTypeOfKindConsideringBaseConstraint(t, TypeFlags::ESSymbolLike)) {
      error(
          spanExpr,
          diagnostics::
              Implicit_conversion_of_a_symbol_to_a_string_will_fail_at_runtime_Consider_wrapping_this_expression_in_String);
    }
    std::string_view litText = span->asTemplateSpan()->literal->text();
    texts.push_back(litText);
    types.push_back(isTypeAssignableTo(t, templateConstraintType_) ? t : stringType_);
  }
  if (node->parent == nullptr || !ast::isTaggedTemplateExpression(node->parent)) {
    evaluator::Result eval = evaluator_(node, node);
    if (const auto* s = std::get_if<std::string>(&eval.value)) {
      std::string_view interned = arena_.copyString(*s);
      return getFreshTypeOfLiteralType(getStringLiteralType(interned));
    }
  }
  Type* ctx = getContextualType(node, ContextFlags::None);
  bool isContextualTemplate = false;
  if (ctx != nullptr) {
    if (core::hasFlag(ctx->flags, TypeFlags::Union)) {
      isContextualTemplate =
          std::ranges::any_of(ctx->types(), [this](Type* m) { return isTemplateLiteralContextualType(m); });
    } else {
      isContextualTemplate = isTemplateLiteralContextualType(ctx);
    }
  }
  if (isConstContext(node) || isTemplateLiteralContextNode(node) || isContextualTemplate) {
    return getTemplateLiteralType(texts, types);
  }
  return stringType_;
}

bool Checker::isTemplateLiteralContextualType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral)) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::InstantiableNonPrimitive)) {
    Type* constraint = getBaseConstraintOfType(t);
    return maybeTypeOfKind(constraint != nullptr ? constraint : unknownType_, TypeFlags::StringLike);
  }
  return false;
}

Type* Checker::checkRegularExpressionLiteral(ast::Node* node) {
  NodeLinks* links = nodeLinks_.get(node);
  if (!core::hasFlag(links->flags, NodeCheckFlags::TypeChecked)) {
    links->flags |= NodeCheckFlags::TypeChecked;
    checkGrammarRegularExpressionLiteral(node->asRegularExpressionLiteral());
  }
  return globalRegExpType_;
}

Type* Checker::checkArrayLiteral(ast::Node* node, CheckMode checkMode) {
  std::span<ast::Node* const> elements = node->elements();
  std::vector<Type*> elementTypes(elements.size());
  std::vector<TupleElementInfo> elementInfos(elements.size());
  pushCachedContextualType(node);
  bool inDestructuringPattern = ast::isAssignmentTarget(node);
  bool inConstContext = isConstContext(node);
  Type* contextualType = getApparentTypeOfContextualType(node, ContextFlags::None);
  bool inTupleContext =
      isSpreadIntoCallOrNew(node) ||
      (contextualType != nullptr && someType(contextualType, [&](Type* t) {
         return isTupleLikeType(t) || (isGenericMappedType(t) && mappedNameType(t->asMappedType()) == nullptr &&
                                       getHomomorphicTypeVariable(t->target() != nullptr ? t->target() : t) != nullptr);
       }));
  bool hasOmittedExpression = false;
  for (size_t i = 0; i < elements.size(); ++i) {
    ast::Node* e = elements[i];
    if (ast::isSpreadElement(e)) {
      Type* spreadType = checkExpressionEx(e->expression(), checkMode);
      if (isArrayLikeType(spreadType)) {
        elementTypes[i] = spreadType;
        elementInfos[i] = TupleElementInfo{ElementFlags::Variadic, nullptr};
      } else if (inDestructuringPattern) {
        // Given the following situation:
        //    var c: {};
        //    [...c] = ["", 0];
        //
        // c is represented in the tree as a spread element in an array literal.
        // But c really functions as a rest element, and its purpose is to provide
        // a contextual type for the right hand side of the assignment. Therefore,
        // instead of calling checkExpression on "...c", which will give an error
        // if c is not iterable/array-like, we need to act as if we are trying to
        // get the contextual element type from it. So we do something similar to
        // getContextualTypeForElementExpression, which will crucially not error
        // if there is no index type / iterated type.
        Type* restElementType = getIndexTypeOfType(spreadType, numberType_);
        if (restElementType == nullptr) {
          restElementType = getIteratedTypeOrElementType(IterationUse::Destructuring, spreadType, undefinedType_,
                                                         nullptr /*errorNode*/, false /*checkAssignability*/);
          if (restElementType == nullptr) {
            restElementType = unknownType_;
          }
        }
        elementTypes[i] = restElementType;
        elementInfos[i] = TupleElementInfo{ElementFlags::Rest, nullptr};
      } else {
        elementTypes[i] =
            checkIteratedTypeOrElementType(IterationUse::Spread, spreadType, undefinedType_, e->expression());
        elementInfos[i] = TupleElementInfo{ElementFlags::Rest, nullptr};
      }
    } else if (exactOptionalPropertyTypes_ && ast::isOmittedExpression(e)) {
      hasOmittedExpression = true;
      elementTypes[i] = undefinedOrMissingType_;
      elementInfos[i] = TupleElementInfo{ElementFlags::Optional, nullptr};
    } else {
      Type* t = checkExpressionForMutableLocation(e, checkMode);
      elementTypes[i] = addOptionalityEx(t, true /*isProperty*/, hasOmittedExpression);
      elementInfos[i] =
          TupleElementInfo{hasOmittedExpression ? ElementFlags::Optional : ElementFlags::Required, nullptr};
      if (inTupleContext && core::hasFlag(checkMode, CheckMode::Inferential) &&
          !core::hasFlag(checkMode, CheckMode::SkipContextSensitive) && isContextSensitive(e)) {
        InferenceContext* inferenceContext = getInferenceContext(node);
        // In CheckMode.Inferential we should always have an inference context
        addIntraExpressionInferenceSite(inferenceContext, e, t);
      }
    }
  }
  popContextualType();
  if (inDestructuringPattern) {
    return createTupleTypeEx(elementTypes, elementInfos, false);
  }
  if (core::hasFlag(checkMode, CheckMode::ForceTuple) || inConstContext || inTupleContext) {
    bool readonly =
        inConstContext &&
        !(contextualType != nullptr && someType(contextualType, [this](Type* t) { return isMutableArrayLikeType(t); }));
    return createArrayLiteralType(createTupleTypeEx(elementTypes, elementInfos, readonly));
  }
  Type* elementType = nullptr;
  if (!elementTypes.empty()) {
    for (size_t i = 0; i < elementTypes.size(); ++i) {
      if (core::hasFlag(elementInfos[i].flags, ElementFlags::Variadic)) {
        Type* indexed =
            getIndexedAccessTypeOrUndefined(elementTypes[i], numberType_, AccessFlags::None, nullptr, nullptr);
        elementTypes[i] = indexed != nullptr ? indexed : anyType_;
      }
    }
    elementType = getUnionTypeEx(elementTypes, UnionReduction::Subtype, nullptr, nullptr);
  } else {
    elementType = strictNullChecks_ ? implicitNeverType_ : undefinedWideningType_;
  }
  return createArrayLiteralType(createArrayTypeEx(elementType, inConstContext));
}

Type* Checker::createArrayLiteralType(Type* t) {
  if (!core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
    return t;
  }
  CachedTypeKey key{CachedTypeKind::ArrayLiteralType, t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* literalType = cloneTypeReference(t);
  literalType->objectFlags |= ObjectFlags::ArrayLiteral | ObjectFlags::ContainsObjectOrArrayLiteral;
  return cacheResult(interns_->cachedTypes_, key, literalType);
}

bool isSpreadIntoCallOrNew(ast::Node* node) {
  ast::Node* parent = ast::walkUpParenthesizedExpressions(node->parent);
  return ast::isSpreadElement(parent) && ast::isCallOrNewExpression(parent->parent);
}

Type* Checker::checkQualifiedName(ast::Node* node, CheckMode checkMode) {
  ast::Node* left = node->asQualifiedName()->left;
  Type* leftType = nullptr;
  if (ast::isPartOfTypeQuery(node) && ast::isThisIdentifier(left)) {
    leftType = checkNonNullType(checkThisExpression(left), left);
  } else {
    leftType = checkNonNullExpression(left);
  }
  return checkPropertyAccessExpressionOrQualifiedName(node, left, leftType, node->asQualifiedName()->right, checkMode,
                                                      false);
}

Type* Checker::checkIndexedAccess(ast::Node* node, CheckMode checkMode) {
  if (core::hasFlag(node->flags, ast::NodeFlags::OptionalChain)) {
    return checkElementAccessChain(node, checkMode);
  }
  return checkElementAccessExpression(node, checkNonNullExpression(node->expression()), checkMode);
}

Type* Checker::checkElementAccessChain(ast::Node* node, CheckMode checkMode) {
  Type* exprType = checkExpression(node->expression());
  Type* nonOptionalType = getOptionalExpressionType(exprType, node->expression());
  return propagateOptionalTypeMarker(
      checkElementAccessExpression(node, checkNonNullType(nonOptionalType, node->expression()), checkMode), node,
      nonOptionalType != exprType);
}

Type* Checker::checkElementAccessExpression(ast::Node* node, Type* exprType, CheckMode checkMode) {
  Type* objectType = exprType;
  if (getAssignmentTargetKind(node) != AssignmentKind::None || isMethodAccessForCall(node)) {
    objectType = getWidenedType(objectType);
  }
  ast::Node* indexExpression = node->asElementAccessExpression()->argumentExpression;
  Type* indexType = checkExpression(indexExpression);
  if (isErrorType(objectType) || objectType == silentNeverType_) {
    return objectType;
  }
  if (isConstEnumObjectType(objectType) && !ast::isStringLiteralLike(indexExpression)) {
    error(indexExpression, diagnostics::A_const_enum_member_can_only_be_accessed_using_a_string_literal);
    return errorType_;
  }
  Type* effectiveIndexType = indexType;
  if (isForInVariableForNumericPropertyNames(indexExpression)) {
    effectiveIndexType = numberType_;
  }
  AssignmentKind assignmentTargetKind = getAssignmentTargetKind(node);
  AccessFlags accessFlags = AccessFlags::None;
  if (assignmentTargetKind == AssignmentKind::None) {
    accessFlags = AccessFlags::ExpressionPosition;
  } else {
    accessFlags =
        AccessFlags::Writing |
        (assignmentTargetKind == AssignmentKind::Compound ? AccessFlags::ExpressionPosition : AccessFlags::None) |
        (core::hasFlag(getGenericObjectFlags(objectType), ObjectFlags::IsGenericObjectType) &&
                 !isThisTypeParameter(objectType)
             ? AccessFlags::NoIndexSignatures
             : AccessFlags::None);
  }
  Type* indexedAccessType = getIndexedAccessTypeOrUndefined(objectType, effectiveIndexType, accessFlags, node, nullptr);
  if (indexedAccessType == nullptr) {
    indexedAccessType = errorType_;
  }
  return checkIndexedAccessIndexType(
      getFlowTypeOfAccessExpression(node, getResolvedSymbolOrNil(node), indexedAccessType, indexExpression, checkMode),
      node);
}

bool Checker::isForInVariableForNumericPropertyNames(ast::Node* expr) {
  ast::Node* e = ast::skipParentheses(expr);
  if (ast::isIdentifier(e)) {
    ast::Symbol* symbol = getResolvedSymbol(e);
    if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Variable)) {
      ast::Node* child = expr;
      ast::Node* node = expr->parent;
      while (node != nullptr) {
        if (ast::isForInStatement(node) && child == node->asForInOrOfStatement()->statement &&
            getForInVariableSymbol(node) == symbol &&
            hasNumericPropertyNames(getTypeOfExpression(node->expression()))) {
          return true;
        }
        child = node;
        node = node->parent;
      }
    }
  }
  return false;
}

// Return the symbol of the for-in variable declared or referenced by the given for-in statement.
ast::Symbol* Checker::getForInVariableSymbol(ast::Node* node) {
  ast::Node* initializer = node->initializer();
  if (ast::isVariableDeclarationList(initializer)) {
    auto declarations = initializer->asVariableDeclarationList()->declarations->nodes;
    if (!declarations.empty()) {
      ast::Node* variable = declarations[0];
      if (variable != nullptr && !ast::isBindingPattern(variable->name())) {
        return getSymbolOfDeclaration(variable);
      }
    }
  } else if (ast::isIdentifier(initializer)) {
    return getResolvedSymbol(initializer);
  }
  return nullptr;
}

// Return true if the given type is considered to have numeric property names.
bool Checker::hasNumericPropertyNames(Type* t) {
  return getIndexInfosOfType(t).size() == 1 && getIndexInfoOfType(t, numberType_) != nullptr;
}

Type* Checker::checkIndexedAccessIndexType(Type* t, ast::Node* accessNode) {
  if (!core::hasFlag(t->flags, TypeFlags::IndexedAccess)) {
    return t;
  }
  // Check if the index type is assignable to 'keyof T' for the object type.
  Type* objectType = t->asIndexedAccessType()->objectType;
  Type* indexType = t->asIndexedAccessType()->indexType;
  bool hasNumberIndexInfo = getIndexInfoOfType(objectType, numberType_) != nullptr;
  if (everyType(indexType, [&](Type* m) {
        return isTypeAssignableTo(m, getIndexTypeEx(objectType, IndexFlags::None)) ||
               (hasNumberIndexInfo && isApplicableIndexType(m, numberType_));
      })) {
    if (accessNode->kind == ast::Kind::ElementAccessExpression && ast::isAssignmentTarget(accessNode) &&
        core::hasFlag(objectType->objectFlags, ObjectFlags::Mapped) &&
        core::hasFlag(getMappedTypeModifiers(objectType), MappedTypeModifiers::IncludeReadonly)) {
      error(accessNode, diagnostics::Index_signature_in_type_0_only_permits_reading, {typeToString(objectType)});
    }
    return t;
  }
  if (isGenericObjectType(objectType)) {
    std::string propertyName = getPropertyNameFromIndex(indexType, accessNode);
    if (propertyName != ast::internalSymbolNameMissing) {
      ast::Symbol* propertySymbol = getConstituentProperty(objectType, propertyName);
      if (propertySymbol != nullptr && core::hasFlag(getDeclarationModifierFlagsFromSymbol(propertySymbol),
                                                     ast::ModifierFlags::NonPublicAccessibilityModifier)) {
        error(accessNode, diagnostics::Private_or_protected_member_0_cannot_be_accessed_on_a_type_parameter,
              {propertyName});
        return errorType_;
      }
    }
  }
  error(accessNode, diagnostics::Type_0_cannot_be_used_to_index_type_1,
        {typeToString(indexType), typeToString(objectType)});
  return errorType_;
}

ast::Symbol* Checker::getConstituentProperty(Type* objectType, std::string_view propertyName) {
  Type* slot = nullptr;
  for (Type* t : getApparentType(objectType)->distributed(slot)) {
    if (ast::Symbol* prop = getPropertyOfType(t, propertyName); prop != nullptr) {
      return prop;
    }
  }
  return nullptr;
}

Type* Checker::checkImportCallExpression(ast::Node* node) {
  // Check grammar of dynamic import
  checkGrammarImportCallExpression(node);
  std::span<ast::Node* const> args = node->arguments();
  if (args.empty()) {
    // No call arguments exist, so there are no child expressions to check.
    return createPromiseReturnType(node, anyType_);
  }
  ast::Node* specifier = args[0];
  if (core::isTrue(compilerOptions_.rewriteRelativeImportExtensions) &&
      !core::isTrue(compilerOptions_.disableDynamicImportExtensionRewriting) && !ast::isStringLiteralLike(specifier)) {
    checkDynamicImportExtensionRewriting(node);
  }
  Type* specifierType = checkExpressionCached(specifier);
  Type* optionsType = nullptr;
  if (args.size() > 1) {
    optionsType = checkExpressionCached(args[1]);
  }
  // Even though multiple arguments is grammatically incorrect, type-check extra arguments for completion
  for (size_t i = 2; i < args.size(); ++i) {
    checkExpressionCached(args[i]);
  }
  if (core::hasFlag(specifierType->flags, TypeFlags::Nullable) || !isTypeAssignableTo(specifierType, stringType_)) {
    error(specifier, diagnostics::Dynamic_import_s_specifier_must_be_of_type_string_but_here_has_type_0,
          {typeToString(specifierType)});
  }
  Type* importAttributesType = nullptr;
  if (optionsType != nullptr) {
    Type* importCallOptionsType = getGlobalTypeCached("ImportCallOptions", 0, true);
    if (importCallOptionsType != emptyObjectType_) {
      checkTypeAssignableTo(optionsType, getNullableType(importCallOptionsType, TypeFlags::Undefined), args[1],
                            nullptr);
    }
    if (ast::isObjectLiteralExpression(args[1])) {
      for (ast::Node* prop : args[1]->properties()) {
        if (ast::isPropertyAssignment(prop) && ast::isIdentifier(prop->name()) && prop->name()->text() == "assert") {
          error(prop->name(),
                diagnostics::Import_assertions_have_been_replaced_by_import_attributes_Use_with_instead_of_assert);
          break;
        }
      }
    }
    importAttributesType = getTypeOfPropertyOfType(optionsType, "with");
  }
  if (ast::isSourcePhaseImportCall(node)) {
    return createPromiseReturnType(node, getGlobalTypeCached("AbstractModuleSource", 0, true));
  }
  // resolveExternalModuleName will return undefined if the moduleReferenceExpression is not a string literal
  ast::Symbol* moduleSymbol = resolveExternalModuleName(node, specifier, false /*ignoreErrors*/, importAttributesType);
  if (moduleSymbol != nullptr) {
    ast::Symbol* esModuleSymbol = resolveExternalModuleSymbol(moduleSymbol, true /*dontResolveAlias*/);
    if (esModuleSymbol != nullptr) {
      Type* syntheticType = getTypeWithSyntheticDefaultOnly(getTypeOfSymbol(esModuleSymbol), esModuleSymbol,
                                                            moduleSymbol, specifier, importAttributesType);
      if (syntheticType == nullptr) {
        syntheticType = getTypeWithSyntheticDefaultImportType(getTypeOfSymbol(esModuleSymbol), esModuleSymbol,
                                                              moduleSymbol, specifier);
      }
      return createPromiseReturnType(node, syntheticType);
    }
  }
  return createPromiseReturnType(node, anyType_);
}

void Checker::checkDynamicImportExtensionRewriting(ast::Node* node) {
  // Go first reports non-literal import paths a content mapper cannot rewrite. tspp drops content mappers, as tsgo
  // does without --runExternalCode, so there are no such rewrites.
  checkExternalEmitHelpers(node, ExternalEmitHelpers::RewriteRelativeImportExtension);
}

Type* Checker::checkCallExpression(ast::Node* node, CheckMode checkMode) {
  if (core::isTrue(compilerOptions_.rewriteRelativeImportExtensions) &&
      !core::isTrue(compilerOptions_.disableDynamicImportExtensionRewriting) && ast::isInJSFile(node) &&
      ast::isRequireCall(node, false /*requireStringLiteralLikeArgument*/) &&
      !ast::isStringLiteralLike(node->arguments()[0])) {
    checkDynamicImportExtensionRewriting(node);
  }
  checkGrammarTypeArguments(node, node->typeArgumentList());
  Signature* signature = getResolvedSignature(node, nullptr /*candidatesOutArray*/, checkMode);
  if (signature == resolvingSignature_) {
    return silentNeverType_;
  }
  checkDeprecatedSignature(signature, node);
  if (node->expression()->kind == ast::Kind::SuperKeyword) {
    return voidType_;
  }
  if (ast::isNewExpression(node)) {
    ast::Node* declaration = signature->declaration;
    if (declaration != nullptr && !ast::isConstructorDeclaration(declaration) &&
        !ast::isConstructSignatureDeclaration(declaration) && !ast::isConstructorTypeNode(declaration)) {
      if (noImplicitAny_) {
        error(node, diagnostics::X_new_expression_whose_target_lacks_a_construct_signature_implicitly_has_an_any_type);
      }
      return anyType_;
    }
  }
  if (ast::isInJSFile(node) && isCommonJSRequire(node)) {
    return resolveExternalModuleTypeByLiteral(node->arguments()[0]);
  }
  Type* returnType = getReturnTypeOfSignature(signature);
  if (core::hasFlag(returnType->flags, TypeFlags::ESSymbolLike) && isSymbolOrSymbolForCall(node)) {
    return getESSymbolLikeTypeForNode(ast::walkUpParenthesizedExpressions(node->parent));
  }
  if (ast::isCallExpression(node) && node->questionDotToken() == nullptr && ast::isExpressionStatement(node->parent) &&
      core::hasFlag(returnType->flags, TypeFlags::Void) && getTypePredicateOfSignature(signature) != nullptr) {
    if (!ast::isDottedName(node->expression())) {
      error(node->expression(), diagnostics::Assertions_require_the_call_target_to_be_an_identifier_or_qualified_name);
    } else if (getEffectsSignature(node) == nullptr) {
      ast::DiagnosticPtr diagnostic =
          error(node->expression(),
                diagnostics::
                    Assertions_require_every_name_in_the_call_target_to_be_declared_with_an_explicit_type_annotation);
      getTypeOfDottedName(node->expression(), diagnostic);
    }
  }
  return returnType;
}

void Checker::checkDeprecatedSignature(Signature* sig, ast::Node* node) {
  if (core::hasFlag(sig->flags, SignatureFlags::IsSignatureCandidateForOverloadFailure)) {
    return;
  }
  if (sig->declaration != nullptr && isDeprecatedDeclaration(sig->declaration)) {
    ast::Node* suggestionNode = getDeprecatedSuggestionNode(node);
    std::string name = tryGetPropertyAccessOrIdentifierToString(ast::getInvokedExpression(node));
    addDeprecatedSuggestionWithSignature(suggestionNode, sig->declaration, name, signatureToString(sig));
  }
}

ast::DiagnosticPtr Checker::addDeprecatedSuggestionWithSignature(ast::Node* location, ast::Node* declaration,
                                                                 std::string_view deprecatedEntity,
                                                                 const std::string& signatureString) {
  const diagnostics::Message& message =
      !deprecatedEntity.empty() ? diagnostics::The_signature_0_of_1_is_deprecated : diagnostics::X_0_is_deprecated;
  ast::DiagnosticPtr diagnostic =
      newDiagnosticForNode(location, message, {signatureString, std::string(deprecatedEntity)});
  std::array<ast::Node*, 1> declarations{declaration};
  return addDeprecatedSuggestionWorker(declarations, std::move(diagnostic));
}

bool Checker::isSymbolOrSymbolForCall(ast::Node* node) {
  if (!ast::isCallExpression(node)) {
    return false;
  }
  ast::Node* left = node->expression();
  if (ast::isPropertyAccessExpression(left) && left->name()->text() == "for") {
    left = left->expression();
  }
  if (!ast::isIdentifier(left) || left->text() != "Symbol") {
    return false;
  }
  // make sure `Symbol` is the global symbol
  ast::Symbol* globalESSymbol = getGlobalESSymbolConstructorSymbolOrNil();
  if (globalESSymbol == nullptr) {
    return false;
  }
  return globalESSymbol ==
         resolveName(left, "Symbol", ast::SymbolFlags::Value, nullptr /*nameNotFoundMessage*/, false /*isUse*/, false);
}

Signature* Checker::getResolvedSignature(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                         CheckMode checkMode) {
  if (shareInstantiationMaps_) {
    // Store tasks share a call's signature links; one resolves the call at a time. If waiting would never end, this
    // task resolves the call itself without touching the shared links; its own set of such calls stands in for the
    // resolvingSignature marker, so a call that reaches itself again sees a cycle as with one checker.
    return withClaimOr(
        signatureLinks_.get(node)->claim,
        [&] { return getResolvedSignatureWorker(node, candidatesOutArray, checkMode); },
        [&]() -> Signature* {
          if (!privatelyResolvingSignatures_.insert(node).second) {
            return resolvingSignature_;
          }
          Signature* result = resolveSignature(node, candidatesOutArray, checkMode);
          privatelyResolvingSignatures_.erase(node);
          return result;
        });
  }
  return getResolvedSignatureWorker(node, candidatesOutArray, checkMode);
}

Signature* Checker::getResolvedSignatureWorker(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                               CheckMode checkMode) {
  if (!isStoreResolvedSignatureBypassed(node)) {
    if (activeTask_ != nullptr) {
      if (StoreKey sk = store_->nodeKey(node); sk.valid()) {
        const SignatureLinks* existingLinks = signatureLinks_.tryGet(node);
        Signature* cached = existingLinks != nullptr ? existingLinks->resolvedSignature : nullptr;
        if (cached != resolvingSignature_ && candidatesOutArray == nullptr) {
          // Reading a local entry with diagnostics holds back enclosing queries, even on a link hit.
          uint32_t id = activeTask_->read(store_->resolvedSignatures(), sk.file, sk.key);
          if (cached != nullptr) {
            return cached;
          }
          if (id != 0) {
            return storeSignatureById(id);
          }
        }
        SignatureLinks* links = signatureLinks_.get(node);
        if (cached == nullptr) {
          TSPP_CENSUS_NODE_MISS(ResolvedSignature, node);
        }
        store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
        size_t saveResolutionStart = resolutionStart_;
        if (cached == nullptr) {
          resolutionStart_ = typeResolutions_.size();
        }
        links->resolvedSignature = resolvingSignature_;
        Signature* result = resolveSignature(node, candidatesOutArray, checkMode);
        resolutionStart_ = saveResolutionStart;
        if (result != resolvingSignature_) {
          uint32_t existing = activeTask_->read(store_->resolvedSignatures(), sk.file, sk.key);
          if (existing != 0) {
            TSPP_CENSUS_RECORD(SignatureReentry);
            result = storeSignatureById(existing);
          } else {
            if (links->resolvedSignature != resolvingSignature_) {
              TSPP_CENSUS_RECORD(SignatureReentry);
              result = links->resolvedSignature;
            }
            if (flowLoopStack_.empty()) {
              activeTask_->writeWithPayloads(store_->resolvedSignatures(), sk.file, sk.key, result->id, frame.peek());
              frame.commitAndDrop();
            }
          }
          // Other tasks can already see the contextual types of the callbacks. Give them the
          // completed signature under the same claim, even when the table entry stays file-local.
          // Replaying inference without visiting the callbacks can infer different type arguments.
          if (flowLoopStack_.empty()) {
            links->resolvedSignature = shareInstantiationMaps_ ? result : nullptr;
          } else {
            links->resolvedSignature = cached;
          }
        }
        return result;
      }
    } else if (hasCommittedToStore_ && candidatesOutArray == nullptr) [[unlikely]] {
      if (const SignatureLinks* sigLinks = signatureLinks_.tryGet(node);
          sigLinks == nullptr || sigLinks->resolvedSignature == nullptr) {
        if (StoreKey sk = store_->nodeKey(node); sk.valid()) {
          if (uint32_t id = store::cellValue(store_->resolvedSignatures().load(sk.key)); id != 0) {
            return storeSignatureById(id);
          }
        }
      }
    }
  }
  SignatureLinks* links = signatureLinks_.get(node);
  Signature* cached = links->resolvedSignature;
  if (cached != nullptr && cached != resolvingSignature_ && candidatesOutArray == nullptr) {
    return cached;
  }
  if (cached == nullptr) {
    TSPP_CENSUS_NODE_MISS(ResolvedSignature, node);
  }
  size_t saveResolutionStart = resolutionStart_;
  if (cached == nullptr) {
    resolutionStart_ = typeResolutions_.size();
  }
  links->resolvedSignature = resolvingSignature_;
  Signature* result = resolveSignature(node, candidatesOutArray, checkMode);
  resolutionStart_ = saveResolutionStart;
  // When CheckMode.SkipGenericFunctions is set we use resolvingSignature to indicate that call
  // resolution should be deferred.
  if (result != resolvingSignature_) {
    // if the signature resolution originated on a node that itself depends on the contextual type
    // then it's possible that the resolved signature might not be the same as the one that would be computed in source
    // order since resolving such signature leads to resolving the potential outer signature, its arguments and thus the
    // very same signature it's possible that this inner resolution sets the resolvedSignature first. In such a case we
    // ignore the local result and reuse the correct one that was cached.
    if (links->resolvedSignature != resolvingSignature_) {
      TSPP_CENSUS_RECORD(SignatureReentry);
      result = links->resolvedSignature;
    }
    // If signature resolution originated in control flow type analysis (for example to compute the
    // assigned type in a flow assignment) we don't cache the result as it may be based on temporary
    // types from the control flow analysis.
    links->resolvedSignature = flowLoopStack_.empty() ? result : cached;
  }
  return result;
}

Signature* Checker::resolveSignature(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                     CheckMode checkMode) {
  switch (node->kind) {
    case ast::Kind::CallExpression:
      return resolveCallExpression(node, candidatesOutArray, checkMode);
    case ast::Kind::NewExpression:
      return resolveNewExpression(node, candidatesOutArray, checkMode);
    case ast::Kind::TaggedTemplateExpression:
      return resolveTaggedTemplateExpression(node, candidatesOutArray, checkMode);
    case ast::Kind::Decorator:
      return resolveDecorator(node, candidatesOutArray, checkMode);
    case ast::Kind::JsxOpeningFragment:
    case ast::Kind::JsxOpeningElement:
    case ast::Kind::JsxSelfClosingElement:
      return resolveJsxOpeningLikeElement(node, candidatesOutArray, checkMode);
    case ast::Kind::BinaryExpression:
      return resolveInstanceofExpression(node, candidatesOutArray, checkMode);
    default:
      core::fatal("Unhandled case in resolveSignature");
  }
}

Signature* Checker::resolveCallExpression(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                          CheckMode checkMode) {
  if (node->expression()->kind == ast::Kind::SuperKeyword) {
    Type* superType = checkSuperExpression(node->expression());
    if (isTypeAny(superType)) {
      for (ast::Node* arg : node->arguments()) {
        // Still visit arguments so they get marked for visibility, etc
        checkExpression(arg);
      }
      return anySignature_;
    }
    if (!isErrorType(superType)) {
      // In super call, the candidate signatures are the matching arity signatures of the base constructor function
      // instantiated with the type arguments specified in the extends clause.
      ast::Node* baseTypeNode = ast::getClassExtendsHeritageElement(ast::getContainingClass(node));
      if (baseTypeNode != nullptr) {
        std::vector<Signature*> baseConstructors =
            getInstantiatedConstructorsForTypeArguments(superType, baseTypeNode->typeArguments(), baseTypeNode);
        return resolveCall(node, baseConstructors, candidatesOutArray, checkMode, SignatureFlags::None, nullptr);
      }
    }
    return resolveUntypedCall(node);
  }
  if (ast::isImportCall(node)) {
    return resolveUntypedCall(node);
  }
  SignatureFlags callChainFlags = SignatureFlags::None;
  Type* funcType = checkExpression(node->expression());
  if (isCallChain(node)) {
    Type* nonOptionalType = getOptionalExpressionType(funcType, node->expression());
    if (nonOptionalType == funcType) {
      callChainFlags = SignatureFlags::None;
    } else if (ast::isOutermostOptionalChain(node)) {
      callChainFlags = SignatureFlags::IsOuterCallChain;
    } else {
      callChainFlags = SignatureFlags::IsInnerCallChain;
    }
    funcType = nonOptionalType;
  }
  funcType = checkNonNullTypeWithReporter(funcType, node->expression(),
                                          &Checker::reportCannotInvokePossiblyNullOrUndefinedError);
  if (funcType == silentNeverType_) {
    return silentNeverSignature_;
  }
  Type* apparentType = getApparentType(funcType);
  if (isErrorType(apparentType)) {
    return resolveErrorCall(node);
  }
  auto callSignatures = getSignaturesOfType(apparentType, SignatureKind::Call);
  size_t numConstructSignatures = getSignaturesOfType(apparentType, SignatureKind::Construct).size();
  if (isUntypedFunctionCall(funcType, apparentType, callSignatures.size(), numConstructSignatures)) {
    if (!isErrorType(funcType) && !node->typeArguments().empty()) {
      error(node, diagnostics::Untyped_function_calls_may_not_accept_type_arguments);
    }
    return resolveUntypedCall(node);
  }
  if (callSignatures.empty()) {
    if (numConstructSignatures != 0) {
      error(node, diagnostics::Value_of_type_0_is_not_callable_Did_you_mean_to_include_new, {typeToString(funcType)});
    } else {
      ast::DiagnosticPtr relatedInfo;
      if (node->arguments().size() == 1) {
        std::string_view text = ast::getSourceFileOfNode(node)->text;
        scanner::SkipTriviaOptions opts;
        opts.stopAfterLineBreak = true;
        int32_t pos = scanner::skipTriviaEx(text, node->expression()->end(), &opts);
        if (pos > 0 && stringutil::isLineBreak(
                           static_cast<Rune>(static_cast<unsigned char>(text[static_cast<size_t>(pos - 1)])))) {
          relatedInfo = newDiagnosticForNode(node->expression(), diagnostics::Are_you_missing_a_semicolon);
        }
      }
      invocationError(node->expression(), apparentType, SignatureKind::Call, std::move(relatedInfo));
    }
    return resolveErrorCall(node);
  }
  // When a call to a generic function is an argument to an outer call to a generic function for which
  // inference is in process, we have a choice to make. If the inner call relies on inferences made from
  // its contextual type to its return type, deferring the inner call processing might be best. Otherwise,
  // processing the inner call immediately might be best. Thus, when CheckMode.SkipGenericFunctions is set
  // and the inner call is a generic function that returns a function type, we choose to defer processing.
  // We use the resolvingSignature singleton to indicate that we deferred processing. This result will be
  // propagated out and eventually turned into silentNeverType (a type that is assignable to anything and
  // from which we never make inferences).
  if (core::hasFlag(checkMode, CheckMode::SkipGenericFunctions) && node->typeArguments().empty() &&
      std::ranges::any_of(callSignatures, [this](Signature* s) { return isGenericFunctionReturningFunction(s); })) {
    skippedGenericFunction(node, checkMode);
    return resolvingSignature_;
  }
  return resolveCall(node, callSignatures, candidatesOutArray, checkMode, callChainFlags, nullptr);
}

Signature* Checker::resolveNewExpression(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                         CheckMode checkMode) {
  Type* expressionType = checkNonNullExpression(node->expression());
  if (expressionType == silentNeverType_) {
    return silentNeverSignature_;
  }
  expressionType = getApparentType(expressionType);
  if (isErrorType(expressionType)) {
    return resolveErrorCall(node);
  }
  if (isTypeAny(expressionType)) {
    if (!node->typeArguments().empty()) {
      error(node, diagnostics::Untyped_function_calls_may_not_accept_type_arguments);
    }
    return resolveUntypedCall(node);
  }
  auto constructSignatures = getSignaturesOfType(expressionType, SignatureKind::Construct);
  if (!constructSignatures.empty()) {
    if (auto accessibilityError = getConstructorAccessibilityError(node, constructSignatures,
                                                                   ast::ModifierFlags::NonPublicAccessibilityModifier);
        accessibilityError.has_value()) {
      if (core::hasFlag(accessibilityError->kind, ast::ModifierFlags::Private)) {
        error(node, diagnostics::Constructor_of_class_0_is_private_and_only_accessible_within_the_class_declaration,
              {typeToString(accessibilityError->declaringClass)});
      }
      if (core::hasFlag(accessibilityError->kind, ast::ModifierFlags::Protected)) {
        error(node, diagnostics::Constructor_of_class_0_is_protected_and_only_accessible_within_the_class_declaration,
              {typeToString(accessibilityError->declaringClass)});
      }
      return resolveErrorCall(node);
    }
    if (someSignature(constructSignatures,
                      [](Signature* sig) { return core::hasFlag(sig->flags, SignatureFlags::Abstract); })) {
      error(node, diagnostics::Cannot_create_an_instance_of_an_abstract_class);
      return resolveErrorCall(node);
    }
    if (expressionType->symbol != nullptr) {
      ast::Node* valueDecl = ast::getClassLikeDeclarationOfSymbol(expressionType->symbol);
      if (valueDecl != nullptr && ast::hasModifier(valueDecl, ast::ModifierFlags::Abstract)) {
        error(node, diagnostics::Cannot_create_an_instance_of_an_abstract_class);
        return resolveErrorCall(node);
      }
    }
    return resolveCall(node, constructSignatures, candidatesOutArray, checkMode, SignatureFlags::None, nullptr);
  }
  auto callSignatures = getSignaturesOfType(expressionType, SignatureKind::Call);
  if (!callSignatures.empty()) {
    Signature* signature =
        resolveCall(node, callSignatures, candidatesOutArray, checkMode, SignatureFlags::None, nullptr);
    if (!noImplicitAny_) {
      if (signature->declaration != nullptr && getReturnTypeOfSignature(signature) != voidType_) {
        error(node, diagnostics::Only_a_void_function_can_be_called_with_the_new_keyword);
      }
      if (getThisTypeOfSignature(signature) == voidType_) {
        error(node, diagnostics::A_function_that_is_called_with_the_new_keyword_cannot_have_a_this_type_that_is_void);
      }
    }
    return signature;
  }
  invocationError(node->expression(), expressionType, SignatureKind::Construct, nullptr);
  return resolveErrorCall(node);
}

Signature* Checker::resolveTaggedTemplateExpression(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                                    CheckMode checkMode) {
  ast::Node* tag = node->asTaggedTemplateExpression()->tag;
  Type* tagType = checkExpression(tag);
  Type* apparentType = getApparentType(tagType);
  if (isErrorType(apparentType)) {
    // Another error has already been reported
    return resolveErrorCall(node);
  }
  auto callSignatures = getSignaturesOfType(apparentType, SignatureKind::Call);
  size_t numConstructSignatures = getSignaturesOfType(apparentType, SignatureKind::Construct).size();
  if (isUntypedFunctionCall(tagType, apparentType, static_cast<int32_t>(callSignatures.size()),
                            static_cast<int32_t>(numConstructSignatures))) {
    return resolveUntypedCall(node);
  }
  if (callSignatures.empty()) {
    if (ast::isArrayLiteralExpression(node->parent)) {
      error(
          tag,
          diagnostics::
              It_is_likely_that_you_are_missing_a_comma_to_separate_these_two_template_expressions_They_form_a_tagged_template_expression_which_cannot_be_invoked);
      return resolveErrorCall(node);
    }
    invocationError(tag, apparentType, SignatureKind::Call, nullptr);
    return resolveErrorCall(node);
  }
  return resolveCall(node, callSignatures, candidatesOutArray, checkMode, SignatureFlags::None, nullptr);
}

Signature* Checker::resolveDecorator(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                     CheckMode checkMode) {
  if (!ast::canHaveDecorators(node->parent)) {
    return resolveErrorCall(node);
  }
  Type* funcType = checkExpression(node->expression());
  Type* apparentType = getApparentType(funcType);
  if (isErrorType(apparentType)) {
    return resolveErrorCall(node);
  }
  std::span<Signature* const> callSignatures = getSignaturesOfType(apparentType, SignatureKind::Call);
  size_t numConstructSignatures = getSignaturesOfType(apparentType, SignatureKind::Construct).size();
  if (isUntypedFunctionCall(funcType, apparentType, callSignatures.size(), numConstructSignatures)) {
    return resolveUntypedCall(node);
  }
  if (isPotentiallyUncalledDecorator(node, callSignatures) && !ast::isParenthesizedExpression(node->expression())) {
    std::string nodeStr = scanner::getTextOfNode(node->expression());
    error(node,
          diagnostics::
              X_0_accepts_too_few_arguments_to_be_used_as_a_decorator_here_Did_you_mean_to_call_it_first_and_write_0,
          {nodeStr});
    return resolveErrorCall(node);
  }
  const diagnostics::Message* headMessage = getDiagnosticHeadMessageForDecoratorResolution(node);
  if (callSignatures.empty()) {
    ast::DiagnosticPtr diag = ast::newDiagnosticChain(
        invocationErrorDetails(node->expression(), apparentType, SignatureKind::Call), *headMessage);
    diag = addDiagnostic(std::move(diag));
    invocationErrorRecovery(apparentType, SignatureKind::Call, diag);
    return resolveErrorCall(node);
  }
  Signature* decoratorSignature = getDecoratorCallSignature(node);
  if (decoratorSignature == nullptr) {
    return resolveErrorCall(node);
  }
  return resolveCall(node, callSignatures, candidatesOutArray, checkMode, SignatureFlags::None, headMessage);
}

// Sometimes, we have a decorator that could accept zero arguments,
// but is receiving too many arguments as part of the decorator invocation.
// In those cases, a user may have meant to *call* the expression before using it as a decorator.
bool Checker::isPotentiallyUncalledDecorator(ast::Node* decorator, std::span<Signature* const> signatures) {
  return !signatures.empty() && std::ranges::all_of(signatures, [&](Signature* sig) {
    return sig->minArgumentCount == 0 && !signatureHasRestParameter(sig) &&
           static_cast<int32_t>(sig->parameters.size()) < getDecoratorArgumentCount(decorator, sig);
  });
}

// Gets the localized diagnostic head message to use for errors when resolving a decorator as a call expression.
const diagnostics::Message* Checker::getDiagnosticHeadMessageForDecoratorResolution(ast::Node* node) {
  switch (node->parent->kind) {
    case ast::Kind::ClassDeclaration:
    case ast::Kind::ClassExpression:
      return &diagnostics::Unable_to_resolve_signature_of_class_decorator_when_called_as_an_expression;
    case ast::Kind::Parameter:
      return &diagnostics::Unable_to_resolve_signature_of_parameter_decorator_when_called_as_an_expression;
    case ast::Kind::PropertyDeclaration:
      return &diagnostics::Unable_to_resolve_signature_of_property_decorator_when_called_as_an_expression;
    case ast::Kind::MethodDeclaration:
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
      return &diagnostics::Unable_to_resolve_signature_of_method_decorator_when_called_as_an_expression;
    default:
      core::fatal("Unhandled case in getDiagnosticHeadMessageForDecoratorResolution");
  }
}

Signature* Checker::resolveInstanceofExpression(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                                CheckMode checkMode) {
  // if rightType is an object type with a custom `[Symbol.hasInstance]` method, then it is potentially
  // valid on the right-hand side of the `instanceof` operator. This allows normal `object` types to
  // participate in `instanceof`, as per Step 2 of https://tc39.es/ecma262/#sec-instanceofoperator.
  ast::Node* right = node->asBinaryExpression()->right;
  Type* rightType = checkExpression(right);
  if (!isTypeAny(rightType)) {
    if (Type* hasInstanceMethodType = getSymbolHasInstanceMethodOfObjectType(rightType);
        hasInstanceMethodType != nullptr) {
      Type* apparentType = getApparentType(hasInstanceMethodType);
      if (isErrorType(apparentType)) {
        return resolveErrorCall(node);
      }
      auto callSignatures = getSignaturesOfType(apparentType, SignatureKind::Call);
      auto constructSignatures = getSignaturesOfType(apparentType, SignatureKind::Construct);
      if (isUntypedFunctionCall(hasInstanceMethodType, apparentType, callSignatures.size(),
                                constructSignatures.size())) {
        return resolveUntypedCall(node);
      }
      if (!callSignatures.empty()) {
        return resolveCall(node, callSignatures, candidatesOutArray, checkMode, SignatureFlags::None, nullptr);
      }
    } else if (!(typeHasCallOrConstructSignatures(rightType) || isTypeSubtypeOf(rightType, globalFunctionType_))) {
      error(
          right,
          diagnostics::
              The_right_hand_side_of_an_instanceof_expression_must_be_either_of_type_any_a_class_function_or_other_type_assignable_to_the_Function_interface_type_or_an_object_type_with_a_Symbol_hasInstance_method);
      return resolveErrorCall(node);
    }
  }
  // fall back to a default signature
  return anySignature_;
}

Signature* Checker::resolveUntypedCall(ast::Node* node) {
  if (callLikeExpressionMayHaveTypeArguments(node)) {
    checkSourceElements(node->typeArguments());
  }
  if (node->kind == ast::Kind::TaggedTemplateExpression) {
    checkExpression(node->asTaggedTemplateExpression()->template_);
  } else if (node->kind == ast::Kind::JsxOpeningElement || node->kind == ast::Kind::JsxSelfClosingElement) {
    checkExpression(node->attributes());
  } else if (node->kind == ast::Kind::BinaryExpression) {
    checkExpression(node->asBinaryExpression()->left);
  } else if (node->kind == ast::Kind::CallExpression || node->kind == ast::Kind::NewExpression) {
    for (ast::Node* argument : node->arguments()) {
      checkExpression(argument);
    }
  }
  return anySignature_;
}

Signature* Checker::resolveErrorCall(ast::Node* node) {
  resolveUntypedCall(node);
  return unknownSignature_;
}

bool Checker::isUntypedFunctionCall(Type* funcType, Type* apparentType, size_t numCallSignatures,
                                    size_t numConstructSignatures) {
  return isTypeAny(funcType) || (isTypeAny(apparentType) && core::hasFlag(funcType->flags, TypeFlags::TypeParameter)) ||
         (numCallSignatures == 0 && numConstructSignatures == 0 &&
          !core::hasFlag(apparentType->flags, TypeFlags::Union) &&
          !core::hasFlag(getReducedType(apparentType)->flags, TypeFlags::Never) &&
          isTypeAssignableTo(funcType, globalFunctionType_));
}

ast::DiagnosticPtr Checker::invocationErrorDetails(ast::Node* errorTarget, Type* apparentType, SignatureKind kind) {
  bool isCall = kind == SignatureKind::Call;
  Type* awaitedType = getAwaitedType(apparentType);
  bool maybeMissingAwait = awaitedType != nullptr && !getSignaturesOfType(awaitedType, kind).empty();
  ast::Node* target = errorTarget;
  if (ast::isPropertyAccessExpression(errorTarget) && errorTarget->parent != nullptr &&
      ast::isCallExpression(errorTarget->parent)) {
    target = errorTarget->name();
  }
  ast::DiagnosticPtr child;
  if (core::hasFlag(apparentType->flags, TypeFlags::Union)) {
    bool hasSignatures = false;
    for (Type* constituent : apparentType->types()) {
      auto sigs = getSignaturesOfType(constituent, kind);
      if (!sigs.empty()) {
        hasSignatures = true;
        if (child != nullptr) {
          break;
        }
      } else {
        if (child == nullptr) {
          ast::DiagnosticPtr leaf = newDiagnosticForNode(
              target,
              isCall ? diagnostics::Type_0_has_no_call_signatures : diagnostics::Type_0_has_no_construct_signatures,
              {typeToString(constituent)});
          child = newDiagnosticForNode(target,
                                       isCall ? diagnostics::Not_all_constituents_of_type_0_are_callable
                                              : diagnostics::Not_all_constituents_of_type_0_are_constructable,
                                       {typeToString(apparentType)});
          child->addMessageChain(std::move(leaf));
        }
        if (hasSignatures) {
          break;
        }
      }
    }
    if (!hasSignatures) {
      child = newDiagnosticForNode(target,
                                   isCall ? diagnostics::No_constituent_of_type_0_is_callable
                                          : diagnostics::No_constituent_of_type_0_is_constructable,
                                   {typeToString(apparentType)});
    }
    if (child == nullptr) {
      child = newDiagnosticForNode(
          target,
          isCall
              ? diagnostics::
                    Each_member_of_the_union_type_0_has_signatures_but_none_of_those_signatures_are_compatible_with_each_other
              : diagnostics::
                    Each_member_of_the_union_type_0_has_construct_signatures_but_none_of_those_signatures_are_compatible_with_each_other,
          {typeToString(apparentType)});
    }
  } else {
    child = newDiagnosticForNode(
        target, isCall ? diagnostics::Type_0_has_no_call_signatures : diagnostics::Type_0_has_no_construct_signatures,
        {typeToString(apparentType)});
  }
  const diagnostics::Message* headMessage =
      isCall ? &diagnostics::This_expression_is_not_callable : &diagnostics::This_expression_is_not_constructable;
  if (errorTarget->parent != nullptr && ast::isCallExpression(errorTarget->parent) &&
      errorTarget->parent->arguments().empty()) {
    ast::Symbol* resolvedSym = getResolvedSymbolOrNil(errorTarget);
    if (resolvedSym != nullptr && core::hasFlag(resolvedSym->flags(), ast::SymbolFlags::GetAccessor)) {
      headMessage =
          &diagnostics::This_expression_is_not_callable_because_it_is_a_get_accessor_Did_you_mean_to_use_it_without;
    }
  }
  ast::DiagnosticPtr diagnostic = newDiagnosticForNode(target, *headMessage);
  if (child != nullptr) {
    diagnostic->addMessageChain(std::move(child));
  }
  if (maybeMissingAwait) {
    diagnostic->addRelatedInfo(newDiagnosticForNode(errorTarget, diagnostics::Did_you_forget_to_use_await));
  }
  return diagnostic;
}

void Checker::invocationError(ast::Node* errorTarget, Type* apparentType, SignatureKind kind,
                              ast::DiagnosticPtr relatedInfo) {
  ast::DiagnosticPtr diagnostic = invocationErrorDetails(errorTarget, apparentType, kind);
  if (relatedInfo != nullptr) {
    diagnostic->addRelatedInfo(std::move(relatedInfo));
  }
  diagnostic = addDiagnostic(std::move(diagnostic));
  invocationErrorRecovery(apparentType, kind, diagnostic);
}

void Checker::invocationErrorRecovery(Type* apparentType, SignatureKind kind, const ast::DiagnosticPtr& diagnostic) {
  if (apparentType->symbol == nullptr) {
    return;
  }
  const ExportTypeLinks* links = exportTypeLinks_.tryGet(apparentType->symbol);
  if (links == nullptr) {
    return;
  }
  ast::Node* importNode = links->originatingImport;
  if (importNode != nullptr && !ast::isImportCall(importNode)) {
    auto sigs = getSignaturesOfType(getTypeOfSymbol(links->target), kind);
    if (sigs.empty()) {
      return;
    }
    diagnostic->addRelatedInfo(newDiagnosticForNode(
        importNode,
        diagnostics::
            Type_originates_at_this_import_A_namespace_style_import_cannot_be_called_or_constructed_and_will_cause_a_failure_at_runtime_Consider_using_a_default_import_or_import_require_here_instead));
  }
}

std::vector<ast::Node*> Checker::getEffectiveCallArguments(ast::Node* node) {
  if (ast::isJsxOpeningFragment(node)) {
    // This attributes Type does not include a children property yet, the same way a fragment created with
    // <React.Fragment> does not at this stage
    return {createSyntheticExpression(node, emptyFreshJsxObjectType_, false, nullptr)};
  }
  if (ast::isBinaryExpression(node)) {
    // Handles instanceof operator
    return {node->asBinaryExpression()->left};
  }
  if (ast::isDecorator(node)) {
    return getEffectiveDecoratorArguments(node);
  }
  if (ast::isTaggedTemplateExpression(node)) {
    ast::Node* templ = node->asTaggedTemplateExpression()->template_;
    ast::Node* firstArg =
        createSyntheticExpression(templ, getGlobalTypeCached("TemplateStringsArray", 0, true), false, nullptr);
    if (!ast::isTemplateExpression(templ)) {
      return {firstArg};
    }
    std::vector<ast::Node*> args{firstArg};
    for (ast::Node* span : templ->asTemplateExpression()->templateSpans->nodes) {
      args.push_back(span->expression());
    }
    return args;
  }
  if (ast::isJsxOpeningLikeElement(node)) {
    if (!node->attributes()->properties().empty() ||
        (ast::isJsxOpeningElement(node) && !node->parent->children()->nodes.empty())) {
      return {node->attributes()};
    }
    return {};
  }
  auto args = node->arguments();
  int32_t spreadIndex = getSpreadArgumentIndex(args);
  if (spreadIndex >= 0) {
    // Create synthetic arguments from spreads of tuple types.
    std::vector<ast::Node*> effectiveArgs(args.begin(), args.begin() + spreadIndex);
    for (size_t i = static_cast<size_t>(spreadIndex); i < args.size(); ++i) {
      ast::Node* arg = args[i];
      Type* spreadType = nullptr;
      // We can call checkExpressionCached because spread expressions never have a contextual type.
      if (ast::isSpreadElement(arg)) {
        spreadType =
            !flowLoopStack_.empty() ? checkExpression(arg->expression()) : checkExpressionCached(arg->expression());
      }
      if (spreadType != nullptr && isTupleType(spreadType)) {
        auto elementTypes = getElementTypes(spreadType);
        auto elementInfos = spreadType->targetTupleType()->elementInfos;
        for (size_t k = 0; k < elementTypes.size(); ++k) {
          ElementFlags flags = elementInfos[k].flags;
          Type* syntheticType =
              core::hasFlag(flags, ElementFlags::Rest) ? createArrayType(elementTypes[k]) : elementTypes[k];
          effectiveArgs.push_back(createSyntheticExpression(
              arg, syntheticType, core::hasFlag(flags, ElementFlags::Variable), elementInfos[k].labeledDeclaration));
        }
      } else {
        effectiveArgs.push_back(arg);
      }
    }
    return effectiveArgs;
  }
  return std::vector<ast::Node*>(args.begin(), args.end());
}

int32_t Checker::getSpreadArgumentIndex(std::span<ast::Node* const> args) {
  for (size_t i = 0; i < args.size(); ++i) {
    if (isSpreadArgument(args[i])) {
      return static_cast<int32_t>(i);
    }
  }
  return -1;
}

ast::Node* Checker::createSyntheticExpression(ast::Node* parent, Type* t, bool isSpread, ast::Node* tupleNameSource) {
  ast::Node* result = factory_->newSyntheticExpression(t, isSpread, tupleNameSource);
  result->loc = parent->loc;
  result->parent = parent;
  return result;
}

// Returns the synthetic argument list for a decorator invocation.
std::vector<ast::Node*> Checker::getEffectiveDecoratorArguments(ast::Node* node) {
  ast::Node* expr = node->expression();
  Signature* signature = getDecoratorCallSignature(node);
  TSPP_ASSERT(signature != nullptr, "Decorator signature not found");
  std::vector<ast::Node*> args;
  args.reserve(signature->parameters.size());
  for (ast::Symbol* param : signature->parameters) {
    args.push_back(createSyntheticExpression(expr, getTypeOfSymbol(param), false, nullptr));
  }
  return args;
}

Signature* Checker::getDecoratorCallSignature(ast::Node* decorator) {
  if (legacyDecorators_) {
    return getLegacyDecoratorCallSignature(decorator);
  }
  return getESDecoratorCallSignature(decorator);
}

Signature* Checker::getLegacyDecoratorCallSignature(ast::Node* decorator) {
  ast::Node* node = decorator->parent;
  SignatureLinks* links = signatureLinks_.get(node);
  if (links->decoratorSignature == nullptr) {
    links->decoratorSignature = anySignature_;
    switch (node->kind) {
      case ast::Kind::ClassDeclaration:
      case ast::Kind::ClassExpression: {
        // For a class decorator, the `target` is the type of the class (e.g. the
        // "static" or "constructor" side of the class).
        Type* targetType = getTypeOfSymbol(getSymbolOfDeclaration(node));
        ast::Symbol* params[] = {newParameter("target", targetType)};
        Type* returnTypes[] = {targetType, voidType_};
        links->decoratorSignature = newCallSignature({}, nullptr, params, getUnionType(returnTypes));
        break;
      }
      case ast::Kind::Parameter: {
        if (!ast::isConstructorDeclaration(node->parent) &&
            !(ast::isMethodDeclaration(node->parent) ||
              (ast::isSetAccessorDeclaration(node->parent) && ast::isClassLike(node->parent->parent)))) {
          break;
        }
        if (ast::getThisParameter(node->parent) == node) {
          break;
        }
        auto parameters = node->parent->parameters();
        int32_t index = static_cast<int32_t>(std::ranges::find(parameters, node) - parameters.begin()) -
                        (ast::getThisParameter(node->parent) != nullptr ? 1 : 0);
        TSPP_ASSERT(index >= 0, "decorated parameter not found in its parent");
        // A parameter declaration decorator will have three arguments (see `ParameterDecorator` in
        // core.d.ts).
        Type* targetType = nullptr;
        Type* keyType = nullptr;
        if (ast::isConstructorDeclaration(node->parent)) {
          targetType = getTypeOfSymbol(getSymbolOfDeclaration(node->parent->parent));
          keyType = undefinedType_;
        } else {
          targetType = getParentTypeOfClassElement(node->parent);
          keyType = getClassElementPropertyKeyType(node->parent);
        }
        Type* indexType = getNumberLiteralType(jsnum::Number(index));
        ast::Symbol* params[] = {newParameter("target", targetType), newParameter("propertyKey", keyType),
                                 newParameter("parameterIndex", indexType)};
        links->decoratorSignature = newCallSignature({}, nullptr, params, voidType_);
        break;
      }
      case ast::Kind::MethodDeclaration:
      case ast::Kind::GetAccessor:
      case ast::Kind::SetAccessor:
      case ast::Kind::PropertyDeclaration: {
        if (!ast::isClassLike(node->parent)) {
          break;
        }
        // A method or accessor declaration decorator will have either two or three arguments (see
        // `PropertyDecorator` and `MethodDecorator` in core.d.ts).
        Type* targetType = getParentTypeOfClassElement(node);
        ast::Symbol* targetParam = newParameter("target", targetType);
        Type* keyType = getClassElementPropertyKeyType(node);
        ast::Symbol* keyParam = newParameter("propertyKey", keyType);
        Type* returnType = voidType_;
        if (!ast::isPropertyDeclaration(node)) {
          returnType = newTypedPropertyDescriptorType(getTypeOfNode(node));
        }
        bool hasPropDesc = !ast::isPropertyDeclaration(node) || ast::hasAccessorModifier(node);
        Type* returnTypes[] = {returnType, voidType_};
        if (hasPropDesc) {
          Type* descriptorType = newTypedPropertyDescriptorType(getTypeOfNode(node));
          ast::Symbol* params[] = {targetParam, keyParam, newParameter("descriptor", descriptorType)};
          links->decoratorSignature = newCallSignature({}, nullptr, params, getUnionType(returnTypes));
        } else {
          ast::Symbol* params[] = {targetParam, keyParam};
          links->decoratorSignature = newCallSignature({}, nullptr, params, getUnionType(returnTypes));
        }
        break;
      }
      default:
        break;
    }
  }
  if (links->decoratorSignature == anySignature_) {
    return nullptr;
  }
  return links->decoratorSignature;
}

// When a decorator is applied, it is passed two arguments: "target", which is a value representing the thing being
// decorated (constructors for classes, functions for methods/accessors, `undefined` for fields, and a `{ get, set }`
// object for auto-accessors), and "context", which is an object that provides reflection information about the
// decorated element, as well as the ability to add additional "extra" initializers. See tsgo's
// getESDecoratorCallSignature for the full description of "current", "input", "output", and "final" types.
Signature* Checker::getESDecoratorCallSignature(ast::Node* decorator) {
  ast::Node* node = decorator->parent;
  SignatureLinks* links = signatureLinks_.get(node);
  if (links->decoratorSignature == nullptr) {
    links->decoratorSignature = anySignature_;
    switch (node->kind) {
      case ast::Kind::ClassDeclaration:
      case ast::Kind::ClassExpression: {
        // Class decorators have a `context` of `ClassDecoratorContext<Class>`, where the `Class` type
        // argument will be the "final type" of the class after all decorators are applied.
        Type* targetType = getTypeOfSymbol(getSymbolOfDeclaration(node));
        Type* contextType = newClassDecoratorContextType(targetType);
        links->decoratorSignature = newESDecoratorCallSignature(targetType, contextType, targetType);
        break;
      }
      case ast::Kind::MethodDeclaration:
      case ast::Kind::GetAccessor:
      case ast::Kind::SetAccessor: {
        if (!ast::isClassLike(node->parent)) {
          break;
        }
        // Method, getter, and setter decorators have a `context` of `ClassMethodDecoratorContext<This, Value>`,
        // `ClassGetterDecoratorContext<This, Value>`, or `ClassSetterDecoratorContext<This, Value>`. The `This`
        // type argument is the "final type" of either the class or instance, depending on whether the member was
        // `static`.
        Type* valueType = ast::isMethodDeclaration(node)
                              ? getOrCreateTypeFromSignature(getSignatureFromDeclaration(node))
                              : getTypeOfNode(node);
        Type* thisType = ast::hasStaticModifier(node) ? getTypeOfSymbol(getSymbolOfDeclaration(node->parent))
                                                      : getDeclaredTypeOfSymbol(getSymbolOfDeclaration(node->parent));
        // We wrap the "input type", if necessary, to match the decoration target. For getters this is
        // something like `() => inputType`, for setters it's `(value: inputType) => void` and for
        // methods it is just the input type.
        Type* targetType = valueType;
        if (ast::isGetAccessorDeclaration(node)) {
          targetType = newGetterFunctionType(valueType);
        } else if (ast::isSetAccessorDeclaration(node)) {
          targetType = newSetterFunctionType(valueType);
        }
        Type* contextType = newClassMemberDecoratorContextTypeForNode(node, thisType, valueType);
        links->decoratorSignature = newESDecoratorCallSignature(targetType, contextType, targetType);
        break;
      }
      case ast::Kind::PropertyDeclaration: {
        if (!ast::isClassLike(node->parent)) {
          break;
        }
        // Field decorators have a `context` of `ClassFieldDecoratorContext<This, Value>` and
        // auto-accessor decorators have a `context` of `ClassAccessorDecoratorContext<This, Value>. In
        // both cases, the `This` type argument is the "final type" of either the class or instance,
        // depending on whether the member was `static`, and the `Value` type argument corresponds to
        // the "final type" of the value stored in the field.
        Type* valueType = getTypeOfNode(node);
        Type* thisType = ast::hasStaticModifier(node) ? getTypeOfSymbol(getSymbolOfDeclaration(node->parent))
                                                      : getDeclaredTypeOfSymbol(getSymbolOfDeclaration(node->parent));
        // The `target` of an auto-accessor decorator is a `{ get, set }` object, representing the
        // runtime-generated getter and setter that are added to the class/prototype. The `target` of a
        // regular field decorator is always `undefined` as it isn't installed until it is initialized.
        Type* targetType =
            ast::hasAccessorModifier(node) ? newClassAccessorDecoratorTargetType(thisType, valueType) : undefinedType_;
        // We wrap the "output type" depending on the declaration. For auto-accessors, we wrap the
        // "output type" in a `ClassAccessorDecoratorResult<This, In, Out>` type, which allows for
        // mutation of the runtime-generated getter and setter, as well as the injection of an
        // initializer mutator. For regular fields, we wrap the "output type" in an initializer mutator.
        Type* returnType = ast::hasAccessorModifier(node)
                               ? newClassAccessorDecoratorResultType(thisType, valueType)
                               : newClassFieldDecoratorInitializerMutatorType(thisType, valueType);
        Type* contextType = newClassMemberDecoratorContextTypeForNode(node, thisType, valueType);
        links->decoratorSignature = newESDecoratorCallSignature(targetType, contextType, returnType);
        break;
      }
      default:
        break;
    }
  }
  if (links->decoratorSignature == anySignature_) {
    return nullptr;
  }
  return links->decoratorSignature;
}

Type* Checker::newClassDecoratorContextType(Type* classType) {
  Type* args[] = {classType};
  return tryCreateTypeReference(getGlobalTypeCached("ClassDecoratorContext", 1, true), args);
}

Type* Checker::newClassMethodDecoratorContextType(Type* classType, Type* valueType) {
  Type* args[] = {classType, valueType};
  return tryCreateTypeReference(getGlobalTypeCached("ClassMethodDecoratorContext", 2, true), args);
}

Type* Checker::newClassGetterDecoratorContextType(Type* classType, Type* valueType) {
  Type* args[] = {classType, valueType};
  return tryCreateTypeReference(getGlobalTypeCached("ClassGetterDecoratorContext", 2, true), args);
}

Type* Checker::newClassSetterDecoratorContextType(Type* classType, Type* valueType) {
  Type* args[] = {classType, valueType};
  return tryCreateTypeReference(getGlobalTypeCached("ClassSetterDecoratorContext", 2, true), args);
}

Type* Checker::newClassAccessorDecoratorContextType(Type* thisType, Type* valueType) {
  Type* args[] = {thisType, valueType};
  return tryCreateTypeReference(getGlobalTypeCached("ClassAccessorDecoratorContext", 2, true), args);
}

Type* Checker::newClassFieldDecoratorContextType(Type* thisType, Type* valueType) {
  Type* args[] = {thisType, valueType};
  return tryCreateTypeReference(getGlobalTypeCached("ClassFieldDecoratorContext", 2, true), args);
}

// Gets a type like `{ name: "foo", private: false, static: true }` that is used to provided member-specific
// details that will be intersected with a decorator context type.
Type* Checker::getClassMemberDecoratorContextOverrideType(Type* nameType, bool isPrivate, bool isStatic) {
  CachedTypeKind kind =
      isPrivate ? (isStatic ? CachedTypeKind::DecoratorContextPrivateStatic : CachedTypeKind::DecoratorContextPrivate)
                : (isStatic ? CachedTypeKind::DecoratorContextStatic : CachedTypeKind::DecoratorContext);
  CachedTypeKey key{kind, nameType->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  members->set(arena_, "name", newProperty("name", nameType));
  members->set(arena_, "private", newProperty("private", isPrivate ? trueType_ : falseType_));
  members->set(arena_, "static", newProperty("static", isStatic ? trueType_ : falseType_));
  Type* overrideType = newAnonymousType(nullptr, members, {}, {}, {});
  return cacheResult(interns_->cachedTypes_, key, overrideType);
}

Type* Checker::newClassMemberDecoratorContextTypeForNode(ast::Node* node, Type* thisType, Type* valueType) {
  bool isStatic = ast::hasStaticModifier(node);
  bool isPrivate = ast::isPrivateIdentifier(node->name());
  Type* nameType =
      isPrivate ? getStringLiteralType(node->name()->text()) : getLiteralTypeFromPropertyName(node->name());
  Type* contextType = nullptr;
  if (ast::isMethodDeclaration(node)) {
    contextType = newClassMethodDecoratorContextType(thisType, valueType);
  } else if (ast::isGetAccessorDeclaration(node)) {
    contextType = newClassGetterDecoratorContextType(thisType, valueType);
  } else if (ast::isSetAccessorDeclaration(node)) {
    contextType = newClassSetterDecoratorContextType(thisType, valueType);
  } else if (ast::isAutoAccessorPropertyDeclaration(node)) {
    contextType = newClassAccessorDecoratorContextType(thisType, valueType);
  } else if (ast::isPropertyDeclaration(node)) {
    contextType = newClassFieldDecoratorContextType(thisType, valueType);
  } else {
    core::fatal("Unhandled case in createClassMemberDecoratorContextTypeForNode");
  }
  Type* overrideType = getClassMemberDecoratorContextOverrideType(nameType, isPrivate, isStatic);
  Type* types[] = {contextType, overrideType};
  return getIntersectionType(types);
}

Type* Checker::newClassAccessorDecoratorTargetType(Type* thisType, Type* valueType) {
  Type* args[] = {thisType, valueType};
  return tryCreateTypeReference(getGlobalTypeCached("ClassAccessorDecoratorTarget", 2, true), args);
}

Type* Checker::newClassAccessorDecoratorResultType(Type* thisType, Type* valueType) {
  Type* args[] = {thisType, valueType};
  return tryCreateTypeReference(getGlobalTypeCached("ClassAccessorDecoratorResult", 2, true), args);
}

Type* Checker::newClassFieldDecoratorInitializerMutatorType(Type* thisType, Type* valueType) {
  ast::Symbol* thisParam = newParameter("this", thisType);
  ast::Symbol* params[] = {newParameter("value", valueType)};
  return newFunctionType({}, thisParam, params, valueType);
}

// Creates a call signature for an ES Decorator. This method is used by the semantics of
// `getESDecoratorCallSignature`, which you should probably be using instead.
Signature* Checker::newESDecoratorCallSignature(Type* targetType, Type* contextType, Type* nonOptionalReturnType) {
  ast::Symbol* params[] = {newParameter("target", targetType), newParameter("context", contextType)};
  Type* returnTypes[] = {nonOptionalReturnType, voidType_};
  return newCallSignature({}, nullptr /*thisParameter*/, params, getUnionType(returnTypes));
}

// Creates a synthetic `FunctionType`
Type* Checker::newFunctionType(std::span<Type* const> typeParameters, ast::Symbol* thisParameter,
                               std::span<ast::Symbol* const> parameters, Type* returnType) {
  Signature* signature = newCallSignature(typeParameters, thisParameter, parameters, returnType);
  return getOrCreateTypeFromSignature(signature);
}

Type* Checker::newGetterFunctionType(Type* t) { return newFunctionType({}, nullptr /*thisParameter*/, {}, t); }

Type* Checker::newSetterFunctionType(Type* t) {
  ast::Symbol* params[] = {newParameter("value", t)};
  return newFunctionType({}, nullptr /*thisParameter*/, params, voidType_);
}

// Creates a synthetic `Signature` corresponding to a call signature.
Signature* Checker::newCallSignature(std::span<Type* const> typeParameters, ast::Symbol* thisParameter,
                                     std::span<ast::Symbol* const> parameters, Type* returnType) {
  ast::Node* decl =
      factory_->newFunctionTypeNode(nullptr, nullptr, factory_->newKeywordTypeNode(ast::Kind::AnyKeyword));
  return newSignature(SignatureFlags::None, decl, typeParameters, thisParameter,
                      arena_.copyArray<ast::Symbol*>(parameters), returnType, nullptr,
                      static_cast<int32_t>(parameters.size()));
}

Type* Checker::newTypedPropertyDescriptorType(Type* propertyType) {
  Type* args[] = {propertyType};
  return createTypeFromGenericGlobalType(getGlobalTypeCached("TypedPropertyDescriptor", 1, true), args);
}

Type* Checker::getParentTypeOfClassElement(ast::Node* node) {
  ast::Symbol* classSymbol = getSymbolOfDeclaration(node->parent);
  if (ast::isStatic(node)) {
    return getTypeOfSymbol(classSymbol);
  }
  return getDeclaredTypeOfSymbol(classSymbol);
}

Type* Checker::getClassElementPropertyKeyType(ast::Node* element) {
  ast::Node* name = element->name();
  switch (name->kind) {
    case ast::Kind::Identifier:
    case ast::Kind::NumericLiteral:
    case ast::Kind::StringLiteral:
      return getStringLiteralType(name->text());
    case ast::Kind::ComputedPropertyName: {
      Type* nameType = checkComputedPropertyName(name);
      if (isTypeAssignableToKind(nameType, TypeFlags::ESSymbolLike)) {
        return nameType;
      }
      return stringType_;
    }
    default:
      return errorType_;
  }
}

Signature* Checker::resolveCall(ast::Node* node, std::span<Signature* const> signatures,
                                std::vector<Signature*>* candidatesOutArray, CheckMode checkMode,
                                SignatureFlags callChainFlags, const diagnostics::Message* headMessage) {
  bool reportErrors = !isInferencePartiallyBlocked_ && candidatesOutArray == nullptr;
  CallState s;
  s.node = node;
  if (!isSuperCall(node) && callLikeExpressionMayHaveTypeArguments(node)) {
    s.typeArguments = node->typeArguments();
    // We already perform checking on the type arguments on the class declaration itself.
    if (ast::isTaggedTemplateExpression(node) || ast::isJsxOpeningLikeElement(node) ||
        node->expression()->kind != ast::Kind::SuperKeyword) {
      checkSourceElements(s.typeArguments);
    }
  }
  s.candidates = reorderCandidates(signatures, callChainFlags);
  if (candidatesOutArray != nullptr) {
    *candidatesOutArray = s.candidates;
  }
  if (s.candidates.empty()) {
    return unknownSignature_;
  }
  s.args = getEffectiveCallArguments(node);
  s.isSingleNonGenericCandidate = s.candidates.size() == 1 && signatureTypeParameters(s.candidates[0]).empty();
  if (!ast::isDecorator(node) && !s.isSingleNonGenericCandidate &&
      std::ranges::any_of(s.args, [this](ast::Node* a) { return isContextSensitive(a); })) {
    s.argCheckMode = CheckMode::SkipContextSensitive;
  } else {
    s.argCheckMode = CheckMode::Normal;
  }
  s.signatureHelpTrailingComma = core::hasFlag(checkMode, CheckMode::IsForSignatureHelp) &&
                                 ast::isCallExpression(node) && node->argumentList() != nullptr &&
                                 node->argumentList()->hasTrailingComma();

  Signature* result = nullptr;
  s.recursiveResolution = std::ranges::find(callResolutionStack_, s.node) != callResolutionStack_.end();
  callResolutionStack_.push_back(s.node);
  if (s.candidates.size() > 1) {
    result = chooseOverload(s, &subtypeRelation_);
  }
  if (result == nullptr) {
    result = chooseOverload(s, &assignableRelation_);
  }
  callResolutionStack_.pop_back();
  if (result != nullptr) {
    return result;
  }
  result = getCandidateForOverloadFailure(s.node, s.candidates, s.args, candidatesOutArray != nullptr, checkMode);
  signatureLinks_.get(node)->resolvedSignature = result;
  if (reportErrors) {
    // If the call expression is a synthetic call to a `[Symbol.hasInstance]` method then we will produce a head
    // message when reporting diagnostics that explains how we got to `right[Symbol.hasInstance](left)` from
    // `left instanceof right`, as it pertains to "Argument" related messages reported for the call.
    if (headMessage == nullptr && ast::isBinaryExpression(node)) {
      headMessage =
          &diagnostics::
              The_left_hand_side_of_an_instanceof_expression_must_be_assignable_to_the_first_argument_of_the_right_hand_side_s_Symbol_hasInstance_method;
    }
    reportCallResolutionErrors(node, s, signatures, headMessage);
  }
  return result;
}

std::vector<Signature*> Checker::reorderCandidates(std::span<Signature* const> signatures,
                                                   SignatureFlags callChainFlags) {
  ast::Node* lastParent = nullptr;
  ast::Symbol* lastSymbol = nullptr;
  size_t index = 0;
  size_t cutoffIndex = 0;
  size_t spliceIndex = 0;
  int32_t specializedIndex = -1;
  std::vector<Signature*> result;
  result.reserve(signatures.size());
  for (Signature* signature : signatures) {
    ast::Symbol* symbol = nullptr;
    ast::Node* parent = nullptr;
    if (signature->declaration != nullptr) {
      symbol = getSymbolOfDeclaration(signature->declaration);
      parent = signature->declaration->parent;
    }
    if (lastSymbol == nullptr || symbol == lastSymbol) {
      if (lastParent != nullptr && parent == lastParent) {
        index++;
      } else {
        lastParent = parent;
        index = cutoffIndex;
      }
    } else {
      index = result.size();
      cutoffIndex = result.size();
      lastParent = parent;
    }
    lastSymbol = symbol;
    if (core::hasFlag(signature->flags, SignatureFlags::HasLiteralTypes)) {
      specializedIndex++;
      spliceIndex = static_cast<size_t>(specializedIndex);
      cutoffIndex++;
    } else {
      spliceIndex = index;
    }
    result.insert(
        result.begin() + static_cast<ptrdiff_t>(spliceIndex),
        callChainFlags != SignatureFlags::None ? getOptionalCallSignature(signature, callChainFlags) : signature);
  }
  return result;
}

Signature* Checker::getOptionalCallSignature(Signature* signature, SignatureFlags callChainFlags) {
  if ((signature->flags & SignatureFlags::CallChainFlags) == callChainFlags) {
    return signature;
  }
  CachedSignatureKey key{signature, callChainFlags == SignatureFlags::IsInnerCallChain ? SignatureKeyKind::Inner
                                                                                       : SignatureKeyKind::Outer};
  if (auto found = interns_->cachedSignatures_.find(key); found != nullptr) {
    return found;
  }
  Signature* result = cloneSignature(signature);
  result->flags |= callChainFlags;
  return cacheResult(interns_->cachedSignatures_, key, result);
}

Signature* Checker::chooseOverload(CallState& s, Relation* relation) {
  s.candidatesForArgumentError.clear();
  s.candidateForArgumentArityError = nullptr;
  s.candidateForTypeArgumentError = nullptr;
  if (s.isSingleNonGenericCandidate) {
    Signature* candidate = s.candidates[0];
    if (!s.typeArguments.empty() || !hasCorrectArity(s.node, s.args, candidate, s.signatureHelpTrailingComma)) {
      return nullptr;
    }
    if (!isSignatureApplicable(s.node, s.args, candidate, relation, CheckMode::Normal, false /*reportErrors*/,
                               nullptr)) {
      s.candidatesForArgumentError.push_back(candidate);
      return nullptr;
    }
    return candidate;
  }
  for (size_t candidateIndex = 0; candidateIndex < s.candidates.size(); ++candidateIndex) {
    Signature* candidate = s.candidates[candidateIndex];
    if (!hasCorrectTypeArgumentArity(candidate, s.typeArguments) ||
        !hasCorrectArity(s.node, s.args, candidate, s.signatureHelpTrailingComma)) {
      continue;
    }
    Signature* checkCandidate = candidate;
    InferenceContext* inferenceContext = nullptr;
    ScopedInferenceContext scope(*this);
    std::span<Type* const> candidateTypeParams = signatureTypeParameters(candidate);
    if (!candidateTypeParams.empty()) {
      std::vector<Type*> typeArgumentTypes;
      if (!s.typeArguments.empty()) {
        std::optional<std::vector<Type*>> checked =
            checkTypeArguments(candidate, s.typeArguments, false /*reportErrors*/, nullptr);
        if (!checked.has_value()) {
          s.candidateForTypeArgumentError = candidate;
          continue;
        }
        typeArgumentTypes = std::move(*checked);
      } else {
        // When we are recursively resolving a call with a single candidate, we skip constraints checks during
        // type inference to avoid circularity errors. For example, see #64192.
        InferenceFlags inferenceFlags =
            (s.recursiveResolution && s.candidates.size() == 1 ? InferenceFlags::NoConstraintChecks
                                                               : InferenceFlags::None) |
            (ast::isInJSFile(s.node) ? InferenceFlags::AnyDefault : InferenceFlags::None);
        inferenceContext = newInferenceContext(candidateTypeParams, candidate, inferenceFlags, nullptr);
        scope.reset(inferenceContext);
        typeArgumentTypes = inferTypeArguments(s.node, candidate, s.args,
                                               s.argCheckMode | CheckMode::SkipGenericFunctions, inferenceContext);
        if (core::hasFlag(inferenceContext->flags, InferenceFlags::SkippedGenericFunction)) {
          s.argCheckMode |= CheckMode::SkipGenericFunctions;
        }
      }
      std::span<Type* const> inferredTypeParameters;
      if (inferenceContext != nullptr) {
        inferredTypeParameters = inferenceContext->inferredTypeParameters;
      }
      checkCandidate = getSignatureInstantiation(candidate, typeArgumentTypes, ast::isInJSFile(candidate->declaration),
                                                 inferredTypeParameters);
      // If the original signature has a generic rest type, instantiation may produce a
      // signature with different arity and we need to perform another arity check.
      if (getNonArrayRestType(candidate) != nullptr &&
          !hasCorrectArity(s.node, s.args, checkCandidate, s.signatureHelpTrailingComma)) {
        s.candidateForArgumentArityError = checkCandidate;
        continue;
      }
    }
    if (!isSignatureApplicable(s.node, s.args, checkCandidate, relation, s.argCheckMode, false /*reportErrors*/,
                               nullptr)) {
      // Give preference to error candidates that have no rest parameters (as they are more specific)
      s.candidatesForArgumentError.push_back(checkCandidate);
      continue;
    }
    if (s.argCheckMode != CheckMode::Normal) {
      // If one or more context sensitive arguments were excluded, we start including
      // them now (and keeping do so for any subsequent candidates) and perform a second
      // round of type inference and applicability checking for this particular candidate.
      s.argCheckMode = CheckMode::Normal;
      if (inferenceContext != nullptr) {
        std::vector<Type*> typeArgumentTypes =
            inferTypeArguments(s.node, candidate, s.args, s.argCheckMode, inferenceContext);
        checkCandidate =
            getSignatureInstantiation(candidate, typeArgumentTypes, ast::isInJSFile(candidate->declaration),
                                      inferenceContext->inferredTypeParameters);
        // If the original signature has a generic rest type, instantiation may produce a
        // signature with different arity and we need to perform another arity check.
        if (getNonArrayRestType(candidate) != nullptr &&
            !hasCorrectArity(s.node, s.args, checkCandidate, s.signatureHelpTrailingComma)) {
          s.candidateForArgumentArityError = checkCandidate;
          continue;
        }
      }
      if (!isSignatureApplicable(s.node, s.args, checkCandidate, relation, s.argCheckMode, false /*reportErrors*/,
                                 nullptr)) {
        // Give preference to error candidates that have no rest parameters (as they are more specific)
        s.candidatesForArgumentError.push_back(checkCandidate);
        continue;
      }
    }
    s.candidates[candidateIndex] = checkCandidate;
    return checkCandidate;
  }
  return nullptr;
}

bool Checker::hasCorrectTypeArgumentArity(Signature* signature, std::span<ast::Node* const> typeArguments) {
  // If the user supplied type arguments, but the number of type arguments does not match
  // the declared number of type parameters, the call has an incorrect arity.
  std::span<Type* const> sigTypeParams = signatureTypeParameters(signature);
  size_t numTypeParameters = sigTypeParams.size();
  size_t minTypeArgumentCount = static_cast<size_t>(getMinTypeArgumentCount(sigTypeParams));
  return typeArguments.empty() ||
         (typeArguments.size() >= minTypeArgumentCount && typeArguments.size() <= numTypeParameters);
}

std::optional<std::vector<Type*>> Checker::checkTypeArguments(Signature* signature,
                                                              std::span<ast::Node* const> typeArgumentNodes,
                                                              bool reportErrors,
                                                              const diagnostics::Message* headMessage) {
  bool isJavaScript = ast::isInJSFile(signature->declaration);
  std::span<Type* const> typeParameters = signatureTypeParameters(signature);
  std::vector<Type*> typeArgumentNodesTypes;
  for (ast::Node* n : typeArgumentNodes) {
    typeArgumentNodesTypes.push_back(getTypeFromTypeNode(n));
  }
  std::vector<Type*> typeArgumentTypes = fillMissingTypeArguments(
      typeArgumentNodesTypes, typeParameters, getMinTypeArgumentCount(typeParameters), isJavaScript);
  TypeMapper* mapper = nullptr;
  for (size_t i = 0; i < typeArgumentNodes.size(); ++i) {
    TSPP_ASSERT(i < typeParameters.size(), "Should not call checkTypeArguments with too many type arguments");
    Type* constraint = getConstraintOfTypeParameter(typeParameters[i]);
    if (constraint != nullptr) {
      const diagnostics::Message* typeArgumentHeadMessage =
          headMessage != nullptr ? headMessage : &diagnostics::Type_0_does_not_satisfy_the_constraint_1;
      if (mapper == nullptr) {
        mapper = newTypeMapper(arena_, typeParameters, typeArgumentTypes);
      }
      Type* typeArgument = typeArgumentTypes[i];
      ast::Node* errorNode = reportErrors ? typeArgumentNodes[i] : nullptr;
      std::vector<ast::DiagnosticPtr> diags;
      Type* instantiatedConstraint = getTypeWithThisArgument(instantiateType(constraint, mapper), typeArgument, false);
      if (!checkTypeAssignableToEx(typeArgument, instantiatedConstraint, errorNode, typeArgumentHeadMessage, &diags)) {
        if (!diags.empty()) {
          ast::DiagnosticPtr diagnostic = diags[0];
          if (headMessage != nullptr) {
            diagnostic = ast::newDiagnosticChain(diagnostic, diagnostics::Type_0_does_not_satisfy_the_constraint_1,
                                                 {typeToString(typeArgument), typeToString(instantiatedConstraint)});
          }
          addDiagnostic(diagnostic);
        }
        return std::nullopt;
      }
    }
  }
  return typeArgumentTypes;
}

bool Checker::hasCorrectArity(ast::Node* node, std::span<ast::Node* const> args, Signature* signature,
                              bool signatureHelpTrailingComma) {
  if (ast::isJsxOpeningFragment(node)) {
    return true;
  }
  int32_t effectiveParameterCount = getParameterCount(signature);
  int32_t effectiveMinimumArguments = getMinArgumentCount(signature);
  int32_t argCount = 0;
  bool callIsIncomplete = false;
  if (ast::isTaggedTemplateExpression(node)) {
    argCount = static_cast<int32_t>(args.size());
    ast::Node* templ = node->asTaggedTemplateExpression()->template_;
    if (ast::isTemplateExpression(templ)) {
      // If a tagged template expression lacks a tail literal, the call is incomplete.
      // Specifically, a template only can end in a TemplateTail or a Missing literal.
      ast::Node* lastSpan = templ->asTemplateExpression()->templateSpans->nodes.back();
      // we should always have at least one span.
      callIsIncomplete = ast::nodeIsMissing(lastSpan->asTemplateSpan()->literal) ||
                         ast::isUnterminatedLiteral(lastSpan->asTemplateSpan()->literal);
    } else {
      // If the template didn't end in a backtick, or its beginning occurred right prior to EOF,
      // then this might actually turn out to be a TemplateHead in the future;
      // so we consider the call to be incomplete.
      callIsIncomplete = ast::isUnterminatedLiteral(templ);
    }
  } else if (ast::isDecorator(node)) {
    argCount = getDecoratorArgumentCount(node, signature);
  } else if (ast::isBinaryExpression(node)) {
    argCount = 1;
  } else if (ast::isJsxOpeningLikeElement(node)) {
    callIsIncomplete = node->attributes()->end() == node->end();
    if (callIsIncomplete) {
      return true;
    }
    argCount = effectiveMinimumArguments == 0 ? static_cast<int32_t>(args.size()) : 1;
    // class may have argumentless ctor functions - still resolve ctor and compare vs props member type
    effectiveParameterCount = args.empty() ? effectiveParameterCount : 1;
    // sfc may specify context argument - handled by framework and not typechecked
    effectiveMinimumArguments = std::min(effectiveMinimumArguments, 1);
  } else if (ast::isNewExpression(node) && node->argumentList() == nullptr) {
    // This only happens when we have something of the form: 'new C'
    return effectiveMinimumArguments == 0;
  } else {
    argCount = static_cast<int32_t>(args.size()) + (signatureHelpTrailingComma ? 1 : 0);
    // If we are missing the close parenthesis, the call is incomplete.
    callIsIncomplete = node->argumentList() != nullptr && node->argumentList()->end() == node->end();
    // If a spread argument is present, check that it corresponds to a rest parameter or at least that it's in the
    // valid range.
    int32_t spreadArgIndex = getSpreadArgumentIndex(args);
    if (spreadArgIndex >= 0) {
      return spreadArgIndex >= getMinArgumentCount(signature) &&
             (hasEffectiveRestParameter(signature) || spreadArgIndex < getParameterCount(signature));
    }
  }
  if (!hasEffectiveRestParameter(signature) && argCount > effectiveParameterCount) {
    return false;
  }
  if (callIsIncomplete || argCount >= effectiveMinimumArguments) {
    return true;
  }
  for (int32_t i = argCount; i < effectiveMinimumArguments; ++i) {
    Type* t = getTypeAtPosition(signature, i);
    if (core::hasFlag(filterType(t, [](Type* m) { return core::hasFlag(m->flags, TypeFlags::Void); })->flags,
                      TypeFlags::Never)) {
      return false;
    }
  }
  return true;
}

int32_t Checker::getDecoratorArgumentCount(ast::Node* node, Signature* signature) {
  if (core::isTrue(compilerOptions_.experimentalDecorators)) {
    return getLegacyDecoratorArgumentCount(node, signature);
  }
  return std::min(std::max(getParameterCount(signature), 1), 2);
}

// Returns the argument count for a decorator node that works like a function invocation.
int32_t Checker::getLegacyDecoratorArgumentCount(ast::Node* node, Signature* signature) {
  switch (node->parent->kind) {
    case ast::Kind::ClassDeclaration:
    case ast::Kind::ClassExpression:
      return 1;
    case ast::Kind::PropertyDeclaration:
      return ast::hasAccessorModifier(node->parent) ? 3 : 2;
    case ast::Kind::MethodDeclaration:
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
      // For decorators with only two parameters we supply only two arguments
      return getParameterCount(signature) <= 2 ? 2 : 3;
    case ast::Kind::Parameter:
      return 3;
    default:
      core::fatal("Unhandled case in getLegacyDecoratorArgumentCount");
  }
}

bool Checker::isSignatureApplicable(ast::Node* node, std::span<ast::Node* const> args, Signature* signature,
                                    Relation* relation, CheckMode checkMode, bool reportErrors,
                                    std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  if (ast::isJsxCallLike(node)) {
    return checkApplicableSignatureForJsxCallLikeElement(node, signature, relation, checkMode, reportErrors,
                                                         diagnosticOutput);
  }
  Type* thisType = getThisTypeOfSignature(signature);
  if (thisType != nullptr && thisType != voidType_ &&
      !(ast::isNewExpression(node) || (ast::isCallExpression(node) && ast::isSuperProperty(node->expression())))) {
    ast::Node* thisArgumentNode = getThisArgumentOfCall(node);
    Type* thisArgumentType = getThisArgumentType(thisArgumentNode);
    ast::Node* errorNode = reportErrors ? (thisArgumentNode != nullptr ? thisArgumentNode : node) : nullptr;
    if (!checkTypeRelatedToEx(thisArgumentType, thisType, relation, errorNode,
                              &diagnostics::The_this_context_of_type_0_is_not_assignable_to_method_s_this_of_type_1,
                              diagnosticOutput)) {
      return false;
    }
  }
  const diagnostics::Message* headMessage = &diagnostics::Argument_of_type_0_is_not_assignable_to_parameter_of_type_1;
  Type* restType = getNonArrayRestType(signature);
  size_t argCount =
      restType != nullptr ? std::min(static_cast<size_t>(getParameterCount(signature) - 1), args.size()) : args.size();
  for (size_t i = 0; i < argCount; ++i) {
    ast::Node* arg = args[i];
    if (!ast::isOmittedExpression(arg)) {
      Type* paramType = getTypeAtPosition(signature, static_cast<int32_t>(i));
      Type* argType = checkExpressionWithContextualType(arg, paramType, nullptr /*inferenceContext*/, checkMode);
      Type* checkArgType =
          core::hasFlag(checkMode, CheckMode::SkipContextSensitive) ? getRegularTypeOfObjectLiteral(argType) : argType;
      ast::Node* effectiveCheckArgumentNode = getEffectiveCheckNode(arg);
      if (!checkTypeRelatedToAndOptionallyElaborate(checkArgType, paramType, relation,
                                                    reportErrors ? effectiveCheckArgumentNode : nullptr,
                                                    effectiveCheckArgumentNode, headMessage, diagnosticOutput)) {
        maybeAddMissingAwaitInfo(arg, checkArgType, paramType, relation, reportErrors, diagnosticOutput);
        return false;
      }
    }
  }
  if (restType != nullptr) {
    Type* spreadType = getSpreadArgumentType(args, argCount, args.size(), restType, nullptr /*context*/, checkMode);
    size_t restArgCount = args.size() - argCount;
    ast::Node* errorNode = nullptr;
    if (reportErrors) {
      if (restArgCount == 0) {
        errorNode = node;
      } else if (restArgCount == 1) {
        errorNode = getEffectiveCheckNode(args[argCount]);
      } else {
        errorNode = createSyntheticExpression(node, spreadType, false, nullptr);
        errorNode->loc = core::TextRange(args[argCount]->pos(), args.back()->end());
      }
    }
    if (!checkTypeRelatedToEx(spreadType, restType, relation, errorNode, headMessage, diagnosticOutput)) {
      maybeAddMissingAwaitInfo(errorNode, spreadType, restType, relation, reportErrors, diagnosticOutput);
      return false;
    }
  }
  return true;
}

void Checker::maybeAddMissingAwaitInfo(ast::Node* errorNode, Type* source, Type* target, Relation* relation,
                                       bool reportErrors, std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  if (errorNode != nullptr && reportErrors && diagnosticOutput != nullptr && !diagnosticOutput->empty()) {
    // Bail if target is Promise-like---something else is wrong
    if (getAwaitedTypeOfPromise(target) != nullptr) {
      return;
    }
    Type* awaitedTypeOfSource = getAwaitedTypeOfPromise(source);
    if (awaitedTypeOfSource != nullptr && isTypeRelatedTo(awaitedTypeOfSource, target, relation)) {
      (*diagnosticOutput)[0]->addRelatedInfo(newDiagnosticForNode(errorNode, diagnostics::Did_you_forget_to_use_await));
    }
  }
}

ast::Node* Checker::getThisArgumentOfCall(ast::Node* node) {
  if (ast::isBinaryExpression(node)) {
    return node->asBinaryExpression()->right;
  }
  ast::Node* expression = nullptr;
  if (ast::isCallExpression(node)) {
    expression = node->expression();
  } else if (ast::isTaggedTemplateExpression(node)) {
    expression = node->asTaggedTemplateExpression()->tag;
  } else if (ast::isDecorator(node) && !legacyDecorators_) {
    expression = node->expression();
  }
  if (expression != nullptr) {
    ast::Node* callee = ast::skipOuterExpressions(expression, ast::OuterExpressionKinds::All);
    if (ast::isAccessExpression(callee)) {
      return callee->expression();
    }
  }
  return nullptr;
}

Type* Checker::getThisArgumentType(ast::Node* node) {
  if (node == nullptr) {
    return voidType_;
  }
  Type* thisArgumentType = checkExpression(node);
  if (ast::isOptionalChainRoot(node->parent)) {
    return getNonNullableType(thisArgumentType);
  }
  if (ast::isOptionalChain(node->parent)) {
    return removeOptionalTypeMarker(thisArgumentType);
  }
  return thisArgumentType;
}

ast::Node* Checker::getEffectiveCheckNode(ast::Node* argument) {
  ast::OuterExpressionKinds flags =
      ast::isInJSFile(argument) ? (ast::OuterExpressionKinds::Parentheses | ast::OuterExpressionKinds::Satisfies |
                                   ast::OuterExpressionKinds::ExcludeJSDocTypeAssertion)
                                : (ast::OuterExpressionKinds::Parentheses | ast::OuterExpressionKinds::Satisfies);
  return ast::skipOuterExpressions(argument, flags);
}

std::vector<Type*> Checker::inferTypeArguments(ast::Node* node, Signature* signature, std::span<ast::Node* const> args,
                                               CheckMode checkMode, InferenceContext* context) {
  if (ast::isJsxOpeningLikeElement(node)) {
    return inferJsxTypeArguments(node, signature, checkMode, context);
  }
  // If a contextual type is available, infer from that type to the return type of the call expression. For
  // example, given a 'function wrap<T, U>(cb: (x: T) => U): (x: T) => U' and a call expression
  // 'let f: (x: string) => number = wrap(s => s.length)', we infer from the declared type of 'f' to the
  // return type of 'wrap'.
  if (!ast::isDecorator(node) && !ast::isBinaryExpression(node)) {
    std::span<Type* const> sigTypeParams = signatureTypeParameters(signature);
    bool skipBindingPatterns =
        std::ranges::all_of(sigTypeParams, [this](Type* p) { return getDefaultFromTypeParameter(p) != nullptr; });
    Type* contextualType =
        getContextualType(node, skipBindingPatterns ? ContextFlags::SkipBindingPatterns : ContextFlags::None);
    if (contextualType != nullptr) {
      Type* inferenceTargetType = getReturnTypeOfSignature(signature);
      if (couldContainTypeVariables(inferenceTargetType)) {
        InferenceContext* outerContext = getInferenceContext(node);
        bool isFromBindingPattern =
            !skipBindingPatterns && getContextualType(node, ContextFlags::SkipBindingPatterns) != contextualType;
        // A return type inference from a binding pattern can be used in instantiating the contextual
        // type of an argument later in inference, but cannot stand on its own as the final return type.
        if (!isFromBindingPattern) {
          // We clone the inference context to avoid disturbing a resolution in progress for an
          // outer call expression. Effectively we just want a snapshot of whatever has been
          // inferred for any outer call expression so far.
          ScopedInferenceContext outerClone(*this, cloneInferenceContext(outerContext, InferenceFlags::NoDefault));
          TypeMapper* outerMapper = getMapperFromContext(outerClone.get());
          Type* instantiatedType = instantiateType(contextualType, outerMapper);
          // If the contextual type is a generic function type with a single call signature, we
          // instantiate the type with its own type parameters and type arguments. This ensures that
          // the type parameters are not erased to type any during type inference such that they can
          // be inferred as actual types from the contextual type.
          Signature* contextualSignature = getSingleCallSignature(instantiatedType);
          Type* inferenceSourceType = nullptr;
          if (contextualSignature != nullptr && !signatureTypeParameters(contextualSignature).empty()) {
            inferenceSourceType = getOrCreateTypeFromSignature(getSignatureInstantiationWithoutFillingInTypeArguments(
                contextualSignature, signatureTypeParameters(contextualSignature)));
          } else {
            inferenceSourceType = instantiatedType;
          }
          // Inferences made from return types have lower priority than all other inferences.
          inferTypes(context->inferences, inferenceSourceType, inferenceTargetType, InferencePriorityReturnType, false);
        }
        // Create a type mapper for instantiating generic contextual types using the inferences made
        // from the return type. We need a separate inference pass here because (a) instantiation of
        // the source type uses the outer context's return mapper (which excludes inferences made from
        // outer arguments), and (b) we don't want any further inferences going into this context.
        InferenceContext* returnContext = newInferenceContext(sigTypeParams, signature, context->flags, nullptr);
        ScopedInferenceContext returnScope(*this, returnContext);
        TypeMapper* outerReturnMapper = outerContext != nullptr ? createOuterReturnMapper(outerContext) : nullptr;
        Type* returnSourceType = instantiateType(contextualType, outerReturnMapper);
        inferTypes(returnContext->inferences, returnSourceType, inferenceTargetType, InferencePriorityReturnType,
                   false);
        if (std::ranges::any_of(returnContext->inferences, hasInferenceCandidates)) {
          setContextMapper(context, &InferenceContext::returnMapper,
                           getMapperFromContext(cloneInferredPartOfContext(returnContext)));
        } else {
          context->returnMapper = nullptr;
        }
      }
    }
  }
  Type* restType = getNonArrayRestType(signature);
  size_t argCount = args.size();
  if (restType != nullptr) {
    argCount = std::min(static_cast<size_t>(getParameterCount(signature) - 1), argCount);
  }
  if (restType != nullptr && core::hasFlag(restType->flags, TypeFlags::TypeParameter)) {
    auto it = std::ranges::find_if(context->inferences,
                                   [&](const InferenceInfo* info) { return info->typeParameter == restType; });
    if (it != context->inferences.end()) {
      if (getSpreadArgumentIndex(args.subspan(argCount)) < 0) {
        (*it)->impliedArity = static_cast<int32_t>(args.size() - argCount);
      }
    }
  }
  Type* thisType = getThisTypeOfSignature(signature);
  if (thisType != nullptr && couldContainTypeVariables(thisType)) {
    ast::Node* thisArgumentNode = getThisArgumentOfCall(node);
    inferTypes(context->inferences, getThisArgumentType(thisArgumentNode), thisType, InferencePriorityNone, false);
  }
  for (size_t i = 0; i < argCount; ++i) {
    ast::Node* arg = args[i];
    if (arg->kind != ast::Kind::OmittedExpression) {
      Type* paramType = getTypeAtPosition(signature, static_cast<int32_t>(i));
      if (couldContainTypeVariables(paramType)) {
        Type* argType = checkExpressionWithContextualType(arg, paramType, context, checkMode);
        inferTypes(context->inferences, argType, paramType, InferencePriorityNone, false);
      }
    }
  }
  if (restType != nullptr && couldContainTypeVariables(restType)) {
    Type* spreadType = getSpreadArgumentType(args, argCount, args.size(), restType, context, checkMode);
    inferTypes(context->inferences, spreadType, restType, InferencePriorityNone, false);
  }
  return getInferredTypes(context);
}

Signature* Checker::getCandidateForOverloadFailure(ast::Node* node, std::span<Signature*> candidates,
                                                   std::span<ast::Node* const> args, bool hasCandidatesOutArray,
                                                   CheckMode checkMode) {
  // Else should not have called this.
  checkNodeDeferred(node);
  // Normally we will combine overloads. Skip this if they have type parameters since that's hard to combine.
  // Don't do this if there is a `candidatesOutArray`,
  // because then we want the chosen best candidate to be one of the overloads, not a combination.
  if (hasCandidatesOutArray || candidates.size() == 1 ||
      std::ranges::any_of(candidates, [this](Signature* s) { return !signatureTypeParameters(s).empty(); })) {
    return pickLongestCandidateSignature(node, candidates, args, checkMode);
  }
  return createUnionOfSignaturesForOverloadFailure(candidates);
}

Signature* Checker::createUnionOfSignaturesForOverloadFailure(std::span<Signature* const> candidates) {
  std::vector<ast::Symbol*> thisParameters;
  for (Signature* s : candidates) {
    if (ast::Symbol* thisParam = signatureThisParameter(s); thisParam != nullptr) {
      thisParameters.push_back(thisParam);
    }
  }
  ast::Symbol* thisParameter = nullptr;
  if (!thisParameters.empty()) {
    std::vector<Type*> thisTypes;
    for (ast::Symbol* p : thisParameters) {
      thisTypes.push_back(getTypeOfParameter(p));
    }
    thisParameter = createCombinedSymbolFromTypes(thisParameters, thisTypes);
  }
  auto getNonRestParameterCount = [](Signature* sig) {
    return static_cast<int32_t>(sig->parameters.size()) - (signatureHasRestParameter(sig) ? 1 : 0);
  };
  int32_t minArgumentCount = 0;
  int32_t maxNonRestParam = 0;
  for (size_t k = 0; k < candidates.size(); ++k) {
    int32_t value = getNonRestParameterCount(candidates[k]);
    if (k == 0) {
      minArgumentCount = value;
      maxNonRestParam = value;
    } else {
      minArgumentCount = std::min(minArgumentCount, value);
      maxNonRestParam = std::max(maxNonRestParam, value);
    }
  }
  std::vector<ast::Symbol*> parameters;
  for (int32_t i = 0; i < maxNonRestParam; ++i) {
    std::vector<ast::Symbol*> symbols;
    std::vector<Type*> types;
    for (Signature* s : candidates) {
      ast::Symbol* symbol = nullptr;
      if (signatureHasRestParameter(s)) {
        symbol = static_cast<size_t>(i) < s->parameters.size() - 1 ? s->parameters[static_cast<size_t>(i)]
                                                                   : s->parameters.back();
      } else if (static_cast<size_t>(i) < s->parameters.size()) {
        symbol = s->parameters[static_cast<size_t>(i)];
      }
      if (symbol != nullptr) {
        symbols.push_back(symbol);
      }
      if (Type* t = tryGetTypeAtPosition(s, i); t != nullptr) {
        types.push_back(t);
      }
    }
    parameters.push_back(createCombinedSymbolFromTypes(symbols, types));
  }
  std::vector<ast::Symbol*> restParameterSymbols;
  for (Signature* s : candidates) {
    if (signatureHasRestParameter(s)) {
      restParameterSymbols.push_back(s->parameters.back());
    }
  }
  SignatureFlags flags = SignatureFlags::IsSignatureCandidateForOverloadFailure;
  if (!restParameterSymbols.empty()) {
    std::vector<Type*> restTypes;
    for (Signature* s : candidates) {
      if (Type* t = tryGetRestTypeOfSignature(s); t != nullptr) {
        restTypes.push_back(t);
      }
    }
    Type* t = createArrayType(getUnionTypeEx(restTypes, UnionReduction::Subtype, nullptr, nullptr));
    parameters.push_back(createCombinedSymbolForOverloadFailure(restParameterSymbols, t));
    flags |= SignatureFlags::HasRestParameter;
  }
  if (std::ranges::any_of(candidates,
                          [](Signature* s) { return core::hasFlag(s->flags, SignatureFlags::HasLiteralTypes); })) {
    flags |= SignatureFlags::HasLiteralTypes;
  }
  std::vector<Type*> returnTypes;
  for (Signature* s : candidates) {
    returnTypes.push_back(getReturnTypeOfSignature(s));
  }
  return newSignature(flags, candidates[0]->declaration, {}, thisParameter, arena_.copyArray<ast::Symbol*>(parameters),
                      getIntersectionType(returnTypes), nullptr, minArgumentCount);
}

ast::Symbol* Checker::createCombinedSymbolFromTypes(std::span<ast::Symbol* const> sources,
                                                    std::span<Type* const> types) {
  return createCombinedSymbolForOverloadFailure(sources,
                                                getUnionTypeEx(types, UnionReduction::Subtype, nullptr, nullptr));
}

ast::Symbol* Checker::createCombinedSymbolForOverloadFailure(std::span<ast::Symbol* const> sources, Type* t) {
  // This function is currently only used for erroneous overloads, so it's good enough to just use the first source.
  return createSymbolWithType(sources.empty() ? nullptr : sources[0], t);
}

Type* Checker::tryGetRestTypeOfSignature(Signature* signature) {
  if (!signatureHasRestParameter(signature)) {
    return nullptr;
  }
  Type* restType = getTypeOfSymbol(signature->parameters.back());
  if (isTupleType(restType)) {
    restType = getRestTypeOfTupleType(restType);
    if (restType == nullptr) {
      return nullptr;
    }
  }
  return getIndexTypeOfType(restType, numberType_);
}

Signature* Checker::pickLongestCandidateSignature(ast::Node* node, std::span<Signature*> candidates,
                                                  std::span<ast::Node* const> args, CheckMode checkMode) {
  // Pick the longest signature. This way we can get a contextual type for cases like:
  //     declare function f(a: { xa: number; xb: number; }, b: number);
  //     f({ |
  // Also, use explicitly-supplied type arguments if they are provided, so we can get a contextual signature in cases
  // like:
  //     declare function f<T>(k: keyof T);
  //     f<Foo>("
  int32_t argCount = static_cast<int32_t>(args.size());
  if (apparentArgumentCount_.has_value()) {
    argCount = *apparentArgumentCount_;
  }
  size_t bestIndex = static_cast<size_t>(getLongestCandidateIndex(candidates, argCount));
  Signature* candidate = candidates[bestIndex];
  std::span<Type* const> typeParameters = signatureTypeParameters(candidate);
  if (typeParameters.empty()) {
    return candidate;
  }
  std::span<ast::Node* const> typeArgumentNodes;
  if (callLikeExpressionMayHaveTypeArguments(node)) {
    typeArgumentNodes = node->typeArguments();
  }
  Signature* instantiated = nullptr;
  if (!typeArgumentNodes.empty()) {
    instantiated =
        createSignatureInstantiation(candidate, getTypeArgumentsFromNodes(typeArgumentNodes, typeParameters));
  } else {
    instantiated = inferSignatureInstantiationForOverloadFailure(node, typeParameters, candidate, args, checkMode);
  }
  candidates[bestIndex] = instantiated;
  return instantiated;
}

int32_t Checker::getLongestCandidateIndex(std::span<Signature* const> candidates, int32_t argsCount) {
  int32_t maxParamsIndex = -1;
  int32_t maxParams = -1;
  for (size_t i = 0; i < candidates.size(); ++i) {
    int32_t paramCount = getParameterCount(candidates[i]);
    if (hasEffectiveRestParameter(candidates[i]) || paramCount >= argsCount) {
      return static_cast<int32_t>(i);
    }
    if (paramCount > maxParams) {
      maxParams = paramCount;
      maxParamsIndex = static_cast<int32_t>(i);
    }
  }
  return maxParamsIndex;
}

Signature* Checker::inferSignatureInstantiationForOverloadFailure(ast::Node* node,
                                                                  std::span<Type* const> typeParameters,
                                                                  Signature* candidate,
                                                                  std::span<ast::Node* const> args,
                                                                  CheckMode checkMode) {
  InferenceContext* inferenceContext = newInferenceContext(
      typeParameters, candidate, ast::isInJSFile(node) ? InferenceFlags::AnyDefault : InferenceFlags::None, nullptr);
  ScopedInferenceContext scope(*this, inferenceContext);
  std::vector<Type*> typeArgumentTypes = inferTypeArguments(
      node, candidate, args, checkMode | CheckMode::SkipContextSensitive | CheckMode::SkipGenericFunctions,
      inferenceContext);
  return createSignatureInstantiation(candidate, typeArgumentTypes);
}

std::vector<Type*> Checker::getTypeArgumentsFromNodes(std::span<ast::Node* const> typeArgumentNodes,
                                                      std::span<Type* const> typeParameters) {
  if (typeArgumentNodes.size() > typeParameters.size()) {
    typeArgumentNodes = typeArgumentNodes.subspan(0, typeParameters.size());
  }
  std::vector<Type*> typeArguments;
  for (ast::Node* n : typeArgumentNodes) {
    typeArguments.push_back(getTypeFromTypeNode(n));
  }
  while (typeArguments.size() < typeParameters.size()) {
    Type* t = getDefaultFromTypeParameter(typeParameters[typeArguments.size()]);
    if (t == nullptr) {
      t = getConstraintOfTypeParameter(typeParameters[typeArguments.size()]);
      if (t == nullptr) {
        t = unknownType_;
      }
    }
    typeArguments.push_back(t);
  }
  return typeArguments;
}

void Checker::reportCallResolutionErrors(ast::Node* node, CallState& s, std::span<Signature* const> signatures,
                                         const diagnostics::Message* headMessage) {
  if (!s.candidatesForArgumentError.empty()) {
    Signature* last = s.candidatesForArgumentError.back();
    std::vector<ast::DiagnosticPtr> diags;
    isSignatureApplicable(s.node, s.args, last, &assignableRelation_, CheckMode::Normal, true /*reportErrors*/, &diags);
    for (ast::DiagnosticPtr& diagnostic : diags) {
      if (s.candidatesForArgumentError.size() > 1) {
        diagnostic = ast::newDiagnosticChain(diagnostic, diagnostics::The_last_overload_gave_the_following_error);
        diagnostic = ast::newDiagnosticChain(diagnostic, diagnostics::No_overload_matches_this_call);
      }
      if (headMessage != nullptr) {
        diagnostic = ast::newDiagnosticChain(diagnostic, *headMessage);
      }
      if (last->declaration != nullptr && s.candidatesForArgumentError.size() > 1) {
        diagnostic->addRelatedInfo(
            newDiagnosticForNode(last->declaration, diagnostics::The_last_overload_is_declared_here));
      }
      addImplementationSuccessElaboration(s, last, diagnostic);
      addDiagnostic(std::move(diagnostic));
    }
  } else if (s.candidateForArgumentArityError != nullptr) {
    std::array<Signature*, 1> one = {s.candidateForArgumentArityError};
    addDiagnostic(getArgumentArityError(s.node, one, s.args, headMessage));
  } else if (s.candidateForTypeArgumentError != nullptr) {
    checkTypeArguments(s.candidateForTypeArgumentError, s.node->typeArguments(), true /*reportErrors*/, headMessage);
  } else if (!ast::isJsxOpeningFragment(node)) {
    std::vector<Signature*> matchingTypeArgArity;
    for (Signature* sig : signatures) {
      if (hasCorrectTypeArgumentArity(sig, s.typeArguments)) {
        matchingTypeArgArity.push_back(sig);
      }
    }
    if (matchingTypeArgArity.empty()) {
      addDiagnostic(getTypeArgumentArityError(s.node, signatures, s.typeArguments, headMessage));
    } else {
      addDiagnostic(getArgumentArityError(s.node, matchingTypeArgArity, s.args, headMessage));
    }
  }
}

void Checker::addImplementationSuccessElaboration(CallState& s, Signature* failed, ast::DiagnosticPtr& diagnostic) {
  if (failed->declaration == nullptr || failed->declaration->declarationData() == nullptr ||
      failed->declaration->declarationData()->symbol == nullptr) {
    return;
  }
  auto declarations = failed->declaration->declarationData()->symbol->declarations();
  if (declarations.size() <= 1) {
    return;
  }
  ast::Node* implementation = nullptr;
  for (ast::Node* d : declarations) {
    if (ast::isFunctionLikeDeclaration(d) && ast::nodeIsPresent(d->body())) {
      implementation = d;
      break;
    }
  }
  if (implementation != nullptr) {
    Signature* candidate = getSignatureFromDeclaration(implementation);
    CallState localState = s;
    localState.candidates = {candidate};
    localState.isSingleNonGenericCandidate = signatureTypeParameters(candidate).empty();
    if (chooseOverload(localState, &assignableRelation_) != nullptr) {
      diagnostic->addRelatedInfo(newDiagnosticForNode(
          implementation,
          diagnostics::
              The_call_would_have_succeeded_against_this_implementation_but_implementation_signatures_of_overloads_are_not_externally_visible));
    }
  }
}

ast::DiagnosticPtr Checker::getArgumentArityError(ast::Node* node, std::span<Signature* const> signatures,
                                                  std::span<ast::Node* const> args,
                                                  const diagnostics::Message* headMessage) {
  for (ast::Node* arg : args) {
    if (isSpreadArgument(arg)) {
      return newDiagnosticForNode(
          arg, diagnostics::A_spread_argument_must_either_have_a_tuple_type_or_be_passed_to_a_rest_parameter);
    }
  }
  int32_t minCount = std::numeric_limits<int32_t>::max();
  int32_t maxCount = std::numeric_limits<int32_t>::min();
  int32_t maxBelow = std::numeric_limits<int32_t>::min();
  int32_t minAbove = std::numeric_limits<int32_t>::max();
  int32_t argCount = static_cast<int32_t>(args.size());
  Signature* closestSignature = nullptr;
  bool hasRest = false;
  for (Signature* sig : signatures) {
    int32_t minParameter = getMinArgumentCount(sig);
    int32_t maxParameter = getParameterCount(sig);
    if (minParameter < minCount) {
      minCount = minParameter;
      closestSignature = sig;
    }
    maxCount = std::max(maxCount, maxParameter);
    if (minParameter < argCount && minParameter > maxBelow) {
      maxBelow = minParameter;
    }
    if (argCount < maxParameter && maxParameter < minAbove) {
      minAbove = maxParameter;
    }
    if (hasEffectiveRestParameter(sig)) {
      hasRest = true;
    }
  }
  std::string parameterRange;
  if (hasRest) {
    parameterRange = std::to_string(minCount);
  } else if (minCount < maxCount) {
    parameterRange = std::to_string(minCount) + "-" + std::to_string(maxCount);
  } else {
    parameterRange = std::to_string(minCount);
  }
  bool isVoidPromiseError = !hasRest && parameterRange == "1" && argCount == 0 && isPromiseResolveArityError(node);
  ast::Node* errorNode = getErrorNodeForCallNode(node);
  if (isVoidPromiseError && ast::isInJSFile(node)) {
    return newDiagnosticForNode(
        errorNode,
        diagnostics::
            Expected_1_argument_but_got_0_new_Promise_needs_a_JSDoc_hint_to_produce_a_resolve_that_can_be_called_without_arguments);
  }
  const diagnostics::Message& message =
      ast::isDecorator(node)
          ? (hasRest ? diagnostics::
                           The_runtime_will_invoke_the_decorator_with_1_arguments_but_the_decorator_expects_at_least_0
                     : diagnostics::The_runtime_will_invoke_the_decorator_with_1_arguments_but_the_decorator_expects_0)
      : hasRest ? diagnostics::Expected_at_least_0_arguments_but_got_1
      : isVoidPromiseError
          ? diagnostics::Expected_0_arguments_but_got_1_Did_you_forget_to_include_void_in_your_type_argument_to_Promise
          : diagnostics::Expected_0_arguments_but_got_1;
  auto wrapHead = [&](ast::DiagnosticPtr d) -> ast::DiagnosticPtr {
    if (headMessage != nullptr) {
      ast::DiagnosticPtr wrapped = ast::newDiagnostic(d->file(), d->loc(), *headMessage);
      wrapped->addMessageChain(std::move(d));
      return wrapped;
    }
    return d;
  };
  if (minCount < argCount && argCount < maxCount) {
    return wrapHead(newDiagnosticForNode(
        errorNode,
        diagnostics::No_overload_expects_0_arguments_but_overloads_do_exist_that_expect_either_1_or_2_arguments,
        {std::to_string(argCount), std::to_string(maxBelow), std::to_string(minAbove)}));
  }
  if (argCount < minCount) {
    ast::DiagnosticPtr diagnostic =
        wrapHead(newDiagnosticForNode(errorNode, message, {parameterRange, std::to_string(argCount)}));
    if (closestSignature != nullptr && closestSignature->declaration != nullptr) {
      auto declParams = closestSignature->declaration->parameters();
      size_t paramIdx = static_cast<size_t>(argCount) + (signatureThisParameter(closestSignature) != nullptr ? 1 : 0);
      if (paramIdx < declParams.size()) {
        ast::Node* parameter = declParams[paramIdx];
        if (ast::isBindingPattern(parameter->name())) {
          diagnostic->addRelatedInfo(
              newDiagnosticForNode(parameter, diagnostics::An_argument_matching_this_binding_pattern_was_not_provided));
        } else if (isRestParameter(parameter)) {
          diagnostic->addRelatedInfo(
              newDiagnosticForNode(parameter, diagnostics::Arguments_for_the_rest_parameter_0_were_not_provided,
                                   {std::string(parameter->name()->text())}));
        } else {
          diagnostic->addRelatedInfo(newDiagnosticForNode(parameter, diagnostics::An_argument_for_0_was_not_provided,
                                                          {std::string(parameter->name()->text())}));
        }
      }
    }
    return diagnostic;
  }
  if (maxCount >= argCount) {
    return wrapHead(newDiagnosticForNode(errorNode, message, {parameterRange, std::to_string(argCount)}));
  }
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  int32_t pos = args[static_cast<size_t>(maxCount)]->pos();
  int32_t end = args.back()->end();
  if (end == pos) {
    end++;
  }
  pos = scanner::skipTrivia(sourceFile->text, pos);
  if (end < pos) {
    end = pos;
  }
  return wrapHead(
      ast::newDiagnostic(sourceFile, core::TextRange(pos, end), message, {parameterRange, std::to_string(argCount)}));
}

bool Checker::isPromiseResolveArityError(ast::Node* node) {
  if (!ast::isCallExpression(node) || !ast::isIdentifier(node->expression())) {
    return false;
  }
  ast::Symbol* symbol = resolveName(node->expression(), node->expression()->text(), ast::SymbolFlags::Value,
                                    nullptr /*nameNotFoundMessage*/, false /*isUse*/, false);
  if (symbol == nullptr) {
    return false;
  }
  ast::Node* decl = symbol->valueDeclaration();
  if (decl == nullptr || !ast::isParameterDeclaration(decl) ||
      !ast::isFunctionExpressionOrArrowFunction(decl->parent) || !ast::isNewExpression(decl->parent->parent) ||
      !ast::isIdentifier(decl->parent->parent->expression())) {
    return false;
  }
  ast::Symbol* globalPromiseSymbol = getGlobalPromiseConstructorSymbolOrNil();
  if (globalPromiseSymbol == nullptr) {
    return false;
  }
  ast::Symbol* constructorSymbol = getResolvedSymbol(decl->parent->parent->expression());
  return constructorSymbol == globalPromiseSymbol;
}

ast::Symbol* Checker::getGlobalPromiseConstructorSymbol() {
  if (!globalPromiseConstructorSymbolCheckedResolved_) {
    globalPromiseConstructorSymbolChecked_ =
        getGlobalSymbol("Promise", ast::SymbolFlags::Value, &diagnostics::Cannot_find_global_value_0);
    globalPromiseConstructorSymbolCheckedResolved_ = true;
  }
  return globalPromiseConstructorSymbolChecked_;
}

ast::Symbol* Checker::getGlobalPromiseConstructorSymbolOrNil() {
  if (!globalPromiseConstructorSymbolResolved_) {
    globalPromiseConstructorSymbol_ = getGlobalSymbol("Promise", ast::SymbolFlags::Value, nullptr);
    globalPromiseConstructorSymbolResolved_ = true;
  }
  return globalPromiseConstructorSymbol_;
}

ast::DiagnosticPtr Checker::getTypeArgumentArityError(ast::Node* node, std::span<Signature* const> signatures,
                                                      std::span<ast::Node* const> typeArguments,
                                                      const diagnostics::Message* headMessage) {
  int32_t argCount = static_cast<int32_t>(typeArguments.size());
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  ast::NodeList* typeArgumentList = node->typeArgumentList();
  core::TextRange loc(scanner::skipTrivia(sourceFile->text, typeArgumentList->loc.pos()), typeArgumentList->loc.end());
  ast::DiagnosticPtr diagnostic;
  if (signatures.size() == 1) {
    // No overloads exist
    Signature* sig = signatures[0];
    std::span<Type* const> sigTypeParams = signatureTypeParameters(sig);
    int32_t minCount = getMinTypeArgumentCount(sigTypeParams);
    int32_t maxCount = static_cast<int32_t>(sigTypeParams.size());
    std::string expected = std::to_string(minCount);
    if (minCount < maxCount) {
      expected += "-" + std::to_string(maxCount);
    }
    diagnostic = ast::newDiagnostic(sourceFile, loc, diagnostics::Expected_0_type_arguments_but_got_1,
                                    {std::move(expected), std::to_string(argCount)});
  } else {
    // Overloads exist
    int32_t belowArgCount = std::numeric_limits<int32_t>::min();
    int32_t aboveArgCount = std::numeric_limits<int32_t>::max();
    for (Signature* sig : signatures) {
      std::span<Type* const> sigTypeParams = signatureTypeParameters(sig);
      int32_t minCount = getMinTypeArgumentCount(sigTypeParams);
      int32_t maxCount = static_cast<int32_t>(sigTypeParams.size());
      if (minCount > argCount) {
        aboveArgCount = std::min(aboveArgCount, minCount);
      } else if (maxCount < argCount) {
        belowArgCount = std::max(belowArgCount, maxCount);
      }
    }
    if (belowArgCount != std::numeric_limits<int32_t>::min() && aboveArgCount != std::numeric_limits<int32_t>::max()) {
      diagnostic = ast::newDiagnostic(
          sourceFile, loc,
          diagnostics::
              No_overload_expects_0_type_arguments_but_overloads_do_exist_that_expect_either_1_or_2_type_arguments,
          {std::to_string(argCount), std::to_string(belowArgCount), std::to_string(aboveArgCount)});
    } else {
      int32_t expected = belowArgCount == std::numeric_limits<int32_t>::min() ? aboveArgCount : belowArgCount;
      diagnostic = ast::newDiagnostic(sourceFile, loc, diagnostics::Expected_0_type_arguments_but_got_1,
                                      {std::to_string(expected), std::to_string(argCount)});
    }
  }
  if (headMessage != nullptr) {
    ast::DiagnosticPtr wrapped = ast::newDiagnostic(diagnostic->file(), diagnostic->loc(), *headMessage);
    wrapped->addMessageChain(std::move(diagnostic));
    return wrapped;
  }
  return diagnostic;
}

Type* Checker::checkTaggedTemplateExpression(ast::Node* node) {
  if (!checkGrammarTaggedTemplateChain(node)) {
    checkGrammarTypeArguments(node, node->typeArgumentList());
  }
  Signature* signature = getResolvedSignature(node, nullptr, CheckMode::Normal);
  checkDeprecatedSignature(signature, node);
  return getReturnTypeOfSignature(signature);
}

Type* Checker::checkClassExpression(ast::Node* node) {
  checkClassLikeDeclaration(node);
  checkNodeDeferred(node);
  checkClassExpressionExternalHelpers(node);
  return getTypeOfSymbol(getSymbolOfDeclaration(node));
}

ast::Node* Checker::getFirstTransformableStaticClassElement(ast::Node* node) {
  bool willTransformStaticElementsOfDecoratedClass =
      !legacyDecorators_ && languageVersion_ < languageFeatureMinimumTarget.classAndClassElementDecorators &&
      ast::classOrConstructorParameterIsDecorated(false, node);
  bool willTransformPrivateElementsOrClassStaticBlocks =
      languageVersion_ < languageFeatureMinimumTarget.privateNamesAndClassStaticBlocks ||
      languageVersion_ < languageFeatureMinimumTarget.classAndClassElementDecorators;
  bool willTransformInitializers = !emitStandardClassFields_;
  if (willTransformStaticElementsOfDecoratedClass || willTransformPrivateElementsOrClassStaticBlocks) {
    for (ast::Node* member : node->members()) {
      if (willTransformStaticElementsOfDecoratedClass &&
          ast::classElementOrClassElementParameterIsDecorated(false, member, node)) {
        for (ast::Node* modifier : node->modifierNodes()) {
          if (ast::isDecorator(modifier)) {
            return modifier;
          }
        }
        return node;
      }
      if (willTransformPrivateElementsOrClassStaticBlocks) {
        if (ast::isClassStaticBlockDeclaration(member)) {
          return member;
        }
        if (ast::isStatic(member) && (ast::isPrivateIdentifierClassElementDeclaration(member) ||
                                      (willTransformInitializers && ast::isInitializedProperty(member)))) {
          return member;
        }
      }
    }
  }
  return nullptr;
}

void Checker::checkClassExpressionExternalHelpers(ast::Node* node) {
  if (node->name() != nullptr) {
    return;
  }
  ast::Node* parent = walkUpOuterExpressions(node);
  if (!ast::isNamedEvaluationSource(parent)) {
    return;
  }
  bool willTransformESDecorators =
      !legacyDecorators_ && languageVersion_ < languageFeatureMinimumTarget.classAndClassElementDecorators;
  ast::Node* location = nullptr;
  if (willTransformESDecorators && ast::classOrConstructorParameterIsDecorated(false, node)) {
    location = node;
    for (ast::Node* modifier : node->modifierNodes()) {
      if (ast::isDecorator(modifier)) {
        location = modifier;
        break;
      }
    }
  } else {
    location = getFirstTransformableStaticClassElement(node);
  }
  if (location != nullptr) {
    checkExternalEmitHelpers(location, ExternalEmitHelpers::SetFunctionName);
    if ((ast::isPropertyAssignment(parent) || ast::isPropertyDeclaration(parent) || ast::isBindingElement(parent)) &&
        ast::isComputedPropertyName(parent->name())) {
      checkExternalEmitHelpers(location, ExternalEmitHelpers::PropKey);
    }
  }
}

void Checker::checkClassExpressionDeferred(ast::Node* node) {
  checkSourceElements(node->members());
  checkConstructorDeclaredProperties(node);
  registerForUnusedIdentifiersCheck(node);
}

Type* Checker::checkFunctionExpressionOrObjectLiteralMethod(ast::Node* node, CheckMode checkMode) {
  checkNodeDeferred(node);
  if (node->functionLikeData() != nullptr && node->functionLikeData()->fullSignature != nullptr) {
    checkSourceElement(node->functionLikeData()->fullSignature);
  }
  if (ast::isFunctionExpression(node)) {
    checkCollisionsForDeclarationName(node, node->name());
  }
  if (core::hasFlag(checkMode, CheckMode::SkipContextSensitive) && isContextSensitive(node)) {
    // Skip parameters, return signature with return type that retains noncontextual parts so inferences can still be
    // drawn in an early stage
    if (node->type() == nullptr && !ast::hasContextSensitiveParameters(node)) {
      // Return plain anyFunctionType if there is no possibility we'll make inferences from the return type
      Signature* contextualSignature = getContextualSignature(node);
      if (contextualSignature != nullptr && couldContainTypeVariables(getReturnTypeOfSignature(contextualSignature))) {
        if (auto it = contextFreeTypes_.find(node); it != contextFreeTypes_.end()) {
          return it->second;
        }
        Type* returnType = getReturnTypeFromBody(node, checkMode);
        Signature* returnOnlySignature =
            newSignature(SignatureFlags::IsNonInferrable, nullptr, {} /*typeParameters*/, nullptr /*thisParameter*/, {},
                         returnType, nullptr /*resolvedTypePredicate*/, 0);
        std::array<Signature*, 1> callSignatures = {returnOnlySignature};
        Type* returnOnlyType = newAnonymousType(ast::nodeSymbol(node), nullptr, callSignatures, {}, {});
        returnOnlyType->objectFlags |= ObjectFlags::NonInferrableType;
        contextFreeTypes_[node] = returnOnlyType;
        return returnOnlyType;
      }
    }
    return anyFunctionType_;
  }
  bool hasGrammarError = checkGrammarFunctionLikeDeclaration(node);
  if (!hasGrammarError && ast::isFunctionExpression(node)) {
    checkGrammarForGenerator(node);
  }
  if (node->functionLikeData() != nullptr && node->functionLikeData()->fullSignature != nullptr) {
    if (getContextualCallSignature(getTypeFromTypeNode(node->functionLikeData()->fullSignature), node) == nullptr) {
      error(node->functionLikeData()->fullSignature,
            diagnostics::A_JSDoc_type_tag_on_a_function_must_have_a_signature_with_the_correct_number_of_arguments);
    }
  }
  auto type = [&] { return getTypeOfSymbol(getSymbolOfDeclaration(node)); };
  auto check = [&] {
    contextuallyCheckFunctionExpressionOrObjectLiteralMethod(node, checkMode);
    return type();
  };
  if (shareInstantiationMaps_) {
    // Checking a return statement and inferring the enclosing function's return type can both reach this
    // callback. ContextChecked is set before its parameters are ready. Wait for the whole check unless that
    // closes a wait cycle, in which case use the function's type as a recursive lookup would.
    return withClaimOr(typeNodeLinks_.get(node)->claim, check, type);
  }
  return check();
}

void Checker::contextuallyCheckFunctionExpressionOrObjectLiteralMethod(ast::Node* node, CheckMode checkMode) {
  NodeLinks* links = nodeLinks_.get(node);
  if (!core::hasFlag(links->flags, NodeCheckFlags::ContextChecked)) {
    Signature* contextualSignature = getContextualSignature(node);
    if (!core::hasFlag(links->flags, NodeCheckFlags::ContextChecked)) {
      links->flags |= NodeCheckFlags::ContextChecked;
      auto sigs = getSignaturesOfType(getTypeOfSymbol(getSymbolOfDeclaration(node)), SignatureKind::Call);
      if (sigs.empty()) {
        return;
      }
      Signature* signature = sigs[0];
      if (isContextSensitive(node)) {
        if (contextualSignature != nullptr) {
          InferenceContext* inferenceContext = getInferenceContext(node);
          Signature* instantiatedContextualSignature = nullptr;
          if (core::hasFlag(checkMode, CheckMode::Inferential)) {
            inferFromAnnotatedParametersAndReturn(signature, contextualSignature, inferenceContext);
            Type* restType = getEffectiveRestType(contextualSignature);
            if (restType != nullptr && core::hasFlag(restType->flags, TypeFlags::TypeParameter)) {
              instantiatedContextualSignature =
                  instantiateSignature(contextualSignature, inferenceContext->nonFixingMapper);
            }
          }
          if (instantiatedContextualSignature == nullptr) {
            instantiatedContextualSignature = inferenceContext != nullptr
                                                  ? instantiateSignature(contextualSignature, inferenceContext->mapper)
                                                  : contextualSignature;
          }
          assignContextualParameterTypes(signature, instantiatedContextualSignature);
        } else {
          // Force resolution of all parameter types such that the absence of a contextual type is consistently
          // reflected.
          assignNonContextualParameterTypes(signature);
        }
      } else if (contextualSignature != nullptr && node->typeParameters().empty() &&
                 contextualSignature->parameters.size() > node->parameters().size()) {
        InferenceContext* inferenceContext = getInferenceContext(node);
        if (core::hasFlag(checkMode, CheckMode::Inferential)) {
          inferFromAnnotatedParametersAndReturn(signature, contextualSignature, inferenceContext);
        }
      }
      if (contextualSignature != nullptr && getReturnTypeFromAnnotation(node) == nullptr &&
          signatureResolvedReturnType(signature) == nullptr) {
        Type* returnType = getReturnTypeFromBody(node, checkMode & ~CheckMode::SkipContextSensitive);
        if (signatureResolvedReturnType(signature) == nullptr) {
          setSignatureResolvedReturnType(signature, returnType);
        }
      }
      checkSignatureDeclaration(node);
    }
  }
}

void Checker::checkFunctionExpressionOrObjectLiteralMethodDeferred(ast::Node* node) {
  ast::FunctionFlags functionFlags = ast::getFunctionFlags(node);
  Type* returnType = getReturnTypeFromAnnotation(node);
  checkAllCodePathsInNonVoidFunctionReturnOrThrow(node, returnType);
  ast::Node* body = node->body();
  if (body != nullptr) {
    if (node->type() == nullptr) {
      getReturnTypeOfSignature(getSignatureFromDeclaration(node));
    }
    if (ast::isBlock(body)) {
      checkSourceElement(body);
    } else {
      Type* exprType = checkExpression(body);
      if (returnType != nullptr) {
        Type* returnOrPromisedType = unwrapReturnType(returnType, functionFlags);
        if (returnOrPromisedType != nullptr) {
          checkReturnExpression(node, returnOrPromisedType, body, body, exprType, false);
        }
      }
    }
  }
}

void Checker::inferFromAnnotatedParametersAndReturn(Signature* sig, Signature* context,
                                                    InferenceContext* inferenceContext) {
  size_t length = sig->parameters.size() - (signatureHasRestParameter(sig) ? 1 : 0);
  for (size_t i = 0; i < length; ++i) {
    ast::Node* declaration = sig->parameters[i]->valueDeclaration();
    ast::Node* typeNode = declaration->type();
    if (typeNode != nullptr) {
      Type* source =
          addOptionalityEx(getTypeFromTypeNode(typeNode), false /*isProperty*/, isOptionalDeclaration(declaration));
      Type* target = getTypeAtPosition(context, static_cast<int32_t>(i));
      inferTypes(inferenceContext->inferences, source, target, InferencePriorityNone, false);
    }
  }
  if (ast::Node* declaration = sig->declaration; declaration != nullptr) {
    if (ast::Node* returnTypeNode = declaration->type(); returnTypeNode != nullptr) {
      Type* source = getTypeFromTypeNode(returnTypeNode);
      Type* target = getReturnTypeOfSignature(context);
      inferTypes(inferenceContext->inferences, source, target, InferencePriorityNone, false);
    }
  }
}

Signature* Checker::getContextualSignature(ast::Node* node) {
  Type* t = getApparentTypeOfContextualType(node, ContextFlags::Signature);
  if (t == nullptr) {
    return nullptr;
  }
  if (!core::hasFlag(t->flags, TypeFlags::Union)) {
    return getContextualCallSignature(t, node);
  }
  std::vector<Signature*> signatureList;
  for (Type* current : t->types()) {
    Signature* signature = getContextualCallSignature(current, node);
    if (signature != nullptr) {
      if (!signatureList.empty() &&
          compareSignaturesIdentical(
              signatureList[0], signature, false /*partialMatch*/, true /*ignoreThisTypes*/, true /*ignoreReturnTypes*/,
              [this](Type* a, Type* b) { return compareTypesIdentical(a, b); }) == Ternary::False) {
        return nullptr;
      }
      signatureList.push_back(signature);
    }
  }
  if (signatureList.empty()) {
    return nullptr;
  }
  if (signatureList.size() == 1) {
    return signatureList[0];
  }
  // Result is union of signatures collected (return type is union of return types of this signature set)
  return createUnionSignature(signatureList[0], signatureList);
}

Signature* Checker::createUnionSignature(Signature* sig, std::span<Signature* const> unionSignatures) {
  Signature* result = cloneSignature(sig);
  CompositeSignature* composite = arena_.make<CompositeSignature>();
  composite->isUnion = true;
  composite->signatures = arena_.copyArray<Signature*>(unionSignatures);
  ensureSignatureExtra(result)->composite = composite;
  result->target = nullptr;
  result->mapper = nullptr;
  return result;
}

Signature* Checker::getContextualCallSignature(Type* t, ast::Node* node) {
  auto signatures = getSignaturesOfType(t, SignatureKind::Call);
  std::vector<Signature*> applicable;
  for (Signature* s : signatures) {
    if (!isAritySmaller(s, node)) {
      applicable.push_back(s);
    }
  }
  if (applicable.size() == 1) {
    return applicable[0];
  }
  return getIntersectedSignatures(applicable);
}

Signature* Checker::getIntersectedSignatures(std::span<Signature* const> signatures) {
  if (!noImplicitAny_) {
    return nullptr;
  }
  Signature* combined = nullptr;
  for (Signature* sig : signatures) {
    if (combined == sig || combined == nullptr) {
      combined = sig;
    } else if (compareTypeParametersIdentical(signatureTypeParameters(combined), signatureTypeParameters(sig))) {
      combined = combineUnionOrIntersectionMemberSignatures(combined, sig, false /*isUnion*/);
    } else {
      return nullptr;
    }
  }
  return combined;
}

bool Checker::isAritySmaller(Signature* signature, ast::Node* target) {
  auto parameters = target->parameters();
  int32_t targetParameterCount = 0;
  while (static_cast<size_t>(targetParameterCount) < parameters.size()) {
    ast::Node* param = parameters[static_cast<size_t>(targetParameterCount)];
    if (param->initializer() != nullptr || param->questionToken() != nullptr || hasDotDotDotToken(param)) {
      break;
    }
    targetParameterCount++;
  }
  if (!parameters.empty() && ast::isThisParameter(parameters[0])) {
    targetParameterCount--;
  }
  return !hasEffectiveRestParameter(signature) && getParameterCount(signature) < targetParameterCount;
}

void Checker::assignContextualParameterTypes(Signature* sig, Signature* context) {
  std::span<Type* const> contextTypeParams = signatureTypeParameters(context);
  if (!contextTypeParams.empty()) {
    if (!signatureTypeParameters(sig).empty()) {
      return;
    }
    setSignatureTypeParameters(sig, contextTypeParams);
  }
  if (ast::Symbol* contextThisParam = signatureThisParameter(context); contextThisParam != nullptr) {
    ast::Symbol* parameter = signatureThisParameter(sig);
    if (parameter == nullptr ||
        (parameter->valueDeclaration() != nullptr && parameter->valueDeclaration()->type() == nullptr)) {
      if (parameter == nullptr) {
        parameter = createSymbolWithType(contextThisParam, nullptr);
        setSignatureThisParameter(sig, parameter);
      }
      assignParameterType(parameter, getTypeOfSymbol(contextThisParam));
    }
  }
  size_t length = sig->parameters.size() - (sig->hasRestParameter() ? 1 : 0);
  for (size_t i = 0; i < length; ++i) {
    ast::Symbol* parameter = sig->parameters[i];
    ast::Node* declaration = parameter->valueDeclaration();
    if (declaration != nullptr && declaration->type() == nullptr) {
      Type* t = tryGetTypeAtPosition(context, static_cast<int32_t>(i));
      if (t != nullptr && declaration->initializer() != nullptr) {
        Type* initializerType = checkDeclarationInitializer(declaration, CheckMode::Normal);
        if (!isTypeAssignableTo(initializerType, t)) {
          initializerType = widenTypeInferredFromInitializer(declaration, initializerType);
          if (isTypeAssignableTo(t, initializerType)) {
            t = initializerType;
          }
        }
      }
      assignParameterType(parameter, t);
    }
  }
  if (sig->hasRestParameter() && !sig->parameters.empty()) {
    ast::Symbol* parameter = sig->parameters.back();
    if ((parameter->valueDeclaration() != nullptr && parameter->valueDeclaration()->type() == nullptr) ||
        (parameter->valueDeclaration() == nullptr &&
         core::hasFlag(parameter->checkFlags(), ast::CheckFlags::DeferredType))) {
      Type* contextualParameterType = getRestTypeAtPosition(context, length, false);
      assignParameterType(parameter, contextualParameterType);
    }
  }
}

void Checker::assignNonContextualParameterTypes(Signature* signature) {
  if (ast::Symbol* thisParam = signatureThisParameter(signature); thisParam != nullptr) {
    assignParameterType(thisParam, nullptr);
  }
  for (ast::Symbol* parameter : signature->parameters) {
    assignParameterType(parameter, nullptr);
  }
}

void Checker::assignParameterType(ast::Symbol* parameter, Type* contextualType) {
  if (activeTask_ != nullptr) {
    if (StoreKey sk = store_->symbolKey(parameter); sk.valid()) {
      if (tryGetCachedValueSymbolType(parameter) != nullptr) {
        return;
      }
      store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
      ast::Node* declaration = parameter->valueDeclaration();
      Type* t = contextualType;
      if (t == nullptr) {
        if (declaration != nullptr) {
          t = getWidenedTypeForVariableLikeDeclaration(declaration, true /*reportErrors*/);
        } else {
          t = getTypeOfSymbol(parameter);
        }
      }
      Type* resolved = addOptionalityEx(
          t, false /*isProperty*/,
          declaration != nullptr && declaration->initializer() == nullptr && isOptionalDeclaration(declaration));
      bool isBinding = declaration != nullptr && !ast::isIdentifier(declaration->name());
      if (isBinding && resolved == unknownType_) {
        resolved = getTypeFromBindingPattern(declaration->name(), false, false);
      }
      if (activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key) == 0) {
        activeTask_->writeWithPayloads(store_->valueSymbolTypes(), sk.file, sk.key, resolved->id, frame.peek());
        frame.commitAndDrop();
      }
      if (isBinding) {
        assignBindingElementTypes(declaration->name(), resolved);
      }
      return;
    }
  }
  ValueSymbolLinks* links = valueSymbolLinks_.get(parameter);
  if (links->resolvedType != nullptr) {
    return;
  }
  ast::Node* declaration = parameter->valueDeclaration();
  Type* t = contextualType;
  if (t == nullptr) {
    if (declaration != nullptr) {
      t = getWidenedTypeForVariableLikeDeclaration(declaration, true /*reportErrors*/);
    } else {
      t = getTypeOfSymbol(parameter);
    }
  }
  links->resolvedType = addOptionalityEx(
      t, false /*isProperty*/,
      declaration != nullptr && declaration->initializer() == nullptr && isOptionalDeclaration(declaration));
  if (declaration != nullptr && !ast::isIdentifier(declaration->name())) {
    // if inference didn't come up with anything but unknown, fall back to the binding pattern if present.
    if (links->resolvedType == unknownType_) {
      links->resolvedType = getTypeFromBindingPattern(declaration->name(), false, false);
    }
    assignBindingElementTypes(declaration->name(), links->resolvedType);
  }
}

void Checker::assignBindingElementTypes(ast::Node* pattern, Type* parentType) {
  for (ast::Node* element : pattern->elements()) {
    if (ast::Node* name = element->name(); name != nullptr) {
      if (ast::isIdentifier(name)) {
        ast::Symbol* elemSym = getSymbolOfDeclaration(element);
        if (activeTask_ != nullptr) {
          if (StoreKey sk = store_->symbolKey(elemSym); sk.valid()) {
            store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
            Type* t = getBindingElementTypeFromParentType(element, parentType, false /*noTupleBoundsCheck*/);
            if (activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key) == 0) {
              activeTask_->writeWithPayloads(store_->valueSymbolTypes(), sk.file, sk.key, t->id, frame.peek());
              frame.commitAndDrop();
            }
            continue;
          }
        }
        Type* t = getBindingElementTypeFromParentType(element, parentType, false /*noTupleBoundsCheck*/);
        valueSymbolLinks_.get(elemSym)->resolvedType = t;
      } else {
        Type* t = getBindingElementTypeFromParentType(element, parentType, false /*noTupleBoundsCheck*/);
        assignBindingElementTypes(name, t);
      }
    }
  }
}

bool Checker::isContextSensitive(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::FunctionExpression:
    case ast::Kind::ArrowFunction:
    case ast::Kind::MethodDeclaration:
    case ast::Kind::FunctionDeclaration: {
      if (ast::hasContextSensitiveParameters(node)) {
        return true;
      }
      if (node->typeParameters().empty() && node->type() == nullptr && node->body() != nullptr) {
        if (!ast::isBlock(node->body())) {
          if (isContextSensitive(node->body())) {
            return true;
          }
        } else {
          bool sensitive = ast::forEachReturnStatement(node->body(), [this](ast::Node* stmt) {
            return stmt->expression() != nullptr && isContextSensitive(stmt->expression());
          });
          if (sensitive) {
            return true;
          }
        }
      }
      // Go hasContextSensitiveYieldExpression
      return core::hasFlag(ast::getFunctionFlags(node), ast::FunctionFlags::Generator) && node->body() != nullptr &&
             forEachYieldExpression(node->body(), [this](ast::Node* expr) { return isContextSensitive(expr); });
    }
    case ast::Kind::ObjectLiteralExpression:
      return std::ranges::any_of(node->properties(), [this](ast::Node* p) { return isContextSensitive(p); });
    case ast::Kind::ArrayLiteralExpression:
      return std::ranges::any_of(node->elements(), [this](ast::Node* e) { return isContextSensitive(e); });
    case ast::Kind::ConditionalExpression: {
      auto* cond = node->asConditionalExpression();
      return isContextSensitive(cond->whenTrue) || isContextSensitive(cond->whenFalse);
    }
    case ast::Kind::BinaryExpression: {
      auto* bin = node->asBinaryExpression();
      ast::Kind op = bin->operatorToken->kind;
      return (op == ast::Kind::BarBarToken || op == ast::Kind::QuestionQuestionToken) &&
             (isContextSensitive(bin->left) || isContextSensitive(bin->right));
    }
    case ast::Kind::PropertyAssignment:
      return isContextSensitive(node->initializer());
    case ast::Kind::ParenthesizedExpression:
      return isContextSensitive(node->expression());
    case ast::Kind::JsxAttributes:
      return std::ranges::any_of(node->properties(), [this](ast::Node* p) { return isContextSensitive(p); }) ||
             (ast::isJsxOpeningElement(node->parent) &&
              std::ranges::any_of(node->parent->parent->children()->nodes,
                                  [this](ast::Node* c) { return isContextSensitive(c); }));
    case ast::Kind::JsxAttribute: {
      // If there is no initializer, JSX attribute has a boolean value of true which is not context sensitive.
      ast::Node* initializer = node->initializer();
      return initializer != nullptr && isContextSensitive(initializer);
    }
    case ast::Kind::JsxExpression: {
      // It is possible to that node.expression is undefined (e.g <div x={} />)
      ast::Node* expression = node->expression();
      return expression != nullptr && isContextSensitive(expression);
    }
    case ast::Kind::YieldExpression: {
      ast::Node* expression = node->expression();
      return expression != nullptr && isContextSensitive(expression);
    }
    default:
      return false;
  }
}

bool Checker::isContextSensitiveFunctionOrObjectLiteralMethod(ast::Node* node) {
  return (ast::isFunctionExpressionOrArrowFunction(node) || ast::isObjectLiteralMethod(node)) &&
         isContextSensitive(node);
}

Type* Checker::checkPropertyAccessExpression(ast::Node* node, CheckMode checkMode, bool writeOnly) {
  if (core::hasFlag(node->flags, ast::NodeFlags::OptionalChain)) {
    return checkPropertyAccessChain(node, checkMode);
  }
  ast::Node* expr = node->expression();
  return checkPropertyAccessExpressionOrQualifiedName(node, expr, checkNonNullExpression(expr),
                                                      node->asPropertyAccessExpression()->name(), checkMode, writeOnly);
}

Type* Checker::checkPropertyAccessChain(ast::Node* node, CheckMode checkMode) {
  Type* leftType = checkExpression(node->expression());
  Type* nonOptionalType = getOptionalExpressionType(leftType, node->expression());
  return propagateOptionalTypeMarker(
      checkPropertyAccessExpressionOrQualifiedName(node, node->expression(),
                                                   checkNonNullType(nonOptionalType, node->expression()), node->name(),
                                                   checkMode, false),
      node, nonOptionalType != leftType);
}

Type* Checker::checkPropertyAccessExpressionOrQualifiedName(ast::Node* node, ast::Node* left, Type* leftType,
                                                            ast::Node* right, CheckMode checkMode, bool writeOnly) {
  ast::Symbol* parentSymbol = getResolvedSymbolOrNil(left);
  AssignmentKind assignmentKind = getAssignmentTargetKind(node);
  Type* widenedType =
      (assignmentKind != AssignmentKind::None || isMethodAccessForCall(node)) ? getWidenedType(leftType) : leftType;
  Type* apparentType = getApparentType(widenedType);
  bool isAnyLike = isTypeAny(apparentType) || apparentType == silentNeverType_;
  ast::Symbol* prop = nullptr;
  if (ast::isPrivateIdentifier(right)) {
    if (languageVersion_ < languageFeatureMinimumTarget.privateNamesAndClassStaticBlocks ||
        languageVersion_ < languageFeatureMinimumTarget.classAndClassElementDecorators ||
        !core::getUseDefineForClassFields(compilerOptions_)) {
      if (assignmentKind != AssignmentKind::None) {
        checkExternalEmitHelpers(node, ExternalEmitHelpers::ClassPrivateFieldSet);
      }
      if (assignmentKind != AssignmentKind::Definite) {
        checkExternalEmitHelpers(node, ExternalEmitHelpers::ClassPrivateFieldGet);
      }
    }
    ast::Symbol* lexicallyScopedSymbol = lookupSymbolForPrivateIdentifierDeclaration(right->text(), right);
    if (assignmentKind != AssignmentKind::None && lexicallyScopedSymbol != nullptr &&
        lexicallyScopedSymbol->valueDeclaration() != nullptr &&
        ast::isMethodDeclaration(lexicallyScopedSymbol->valueDeclaration())) {
      grammarErrorOnNode(right, diagnostics::Cannot_assign_to_private_method_0_Private_methods_are_not_writable,
                         {std::string(right->text())});
    }
    if (isAnyLike) {
      if (lexicallyScopedSymbol != nullptr) {
        return isErrorType(apparentType) ? errorType_ : apparentType;
      }
      if (getContainingClassExcludingClassDecorators(right) == nullptr) {
        grammarErrorOnNode(right, diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies);
        return anyType_;
      }
    }
    if (lexicallyScopedSymbol != nullptr) {
      prop = getPrivateIdentifierPropertyOfType(leftType, lexicallyScopedSymbol);
    }
    if (prop == nullptr) {
      // Check for private-identifier-specific shadowing and lexical-scoping errors.
      if (checkPrivateIdentifierPropertyAccess(leftType, right, lexicallyScopedSymbol)) {
        return errorType_;
      }
      ast::Node* containingClass = getContainingClassExcludingClassDecorators(right);
      if (containingClass != nullptr &&
          ast::isPlainJSFile(ast::getSourceFileOfNode(containingClass), compilerOptions_.checkJs)) {
        grammarErrorOnNode(right, diagnostics::Private_field_0_must_be_declared_in_an_enclosing_class,
                           {std::string(right->text())});
      }
    } else {
      bool isSetonlyAccessor = core::hasFlag(prop->flags(), ast::SymbolFlags::SetAccessor) &&
                               !core::hasFlag(prop->flags(), ast::SymbolFlags::GetAccessor);
      if (isSetonlyAccessor && assignmentKind != AssignmentKind::Definite) {
        error(node, diagnostics::Private_accessor_was_defined_without_a_getter);
      }
    }
  } else {
    if (isAnyLike) {
      if (ast::isIdentifier(left) && parentSymbol != nullptr) {
        markLinkedReferences(node, ReferenceHint::Property, nullptr /*propSymbol*/, leftType);
      }
      return isErrorType(apparentType) ? errorType_ : apparentType;
    }
    prop = getPropertyOfTypeEx(apparentType, right->text(), isConstEnumObjectType(apparentType),
                               node->kind == ast::Kind::QualifiedName);
  }
  markLinkedReferences(node, ReferenceHint::Property, prop, leftType);
  Type* propType = nullptr;
  if (prop == nullptr) {
    IndexInfo* indexInfo = nullptr;
    if (!ast::isPrivateIdentifier(right) &&
        (assignmentKind == AssignmentKind::None ||
         !core::hasFlag(getGenericObjectFlags(leftType), ObjectFlags::IsGenericObjectType) ||
         isThisTypeParameter(leftType))) {
      indexInfo = getApplicableIndexInfoForName(apparentType, right->text());
    }
    if (indexInfo == nullptr) {
      bool isUncheckedJS = isUncheckedJSSuggestion(node, leftType->symbol, true /*excludeClasses*/);
      if (!isUncheckedJS && isJSLiteralType(leftType)) {
        return anyType_;
      }
      if (leftType->symbol == globalThisSymbol_) {
        ast::Symbol* globalSym = ast::symbolTableGet(globalThisSymbol_->exports(), right->text());
        if (globalSym != nullptr && core::hasFlag(globalSym->flags(), ast::SymbolFlags::BlockScoped)) {
          error(right, diagnostics::Property_0_does_not_exist_on_type_1,
                {std::string(right->text()), typeToString(leftType)});
        } else if (noImplicitAny_) {
          error(right, diagnostics::Element_implicitly_has_an_any_type_because_type_0_has_no_index_signature,
                {typeToString(leftType)});
        }
        return anyType_;
      }
      if (!right->text().empty() && !checkAndReportErrorForExtendingInterface(node)) {
        Type* reportedType = isThisTypeParameter(leftType) ? apparentType : leftType;
        // A missing property inside its own object literal may first be checked while another
        // file prints the object in an error. tsgo discards callbacks queued during that print.
        // The task checking the literal itself can get here first and see no discarded callback.
        if (store_ != nullptr && reportedType->symbol != nullptr && !reportedType->symbol->declarations().empty()) {
          ast::Node* decl = reportedType->symbol->declarations().front();
          if (ast::isObjectLiteralExpression(decl) && ast::isNodeDescendantOf(right, decl)) {
            noteOrderDependence();
          }
        }
        deferredDiagnosticCallbacks_.push_back([this, right, reportedType, isUncheckedJS]() {
          reportNonexistentProperty(right, reportedType, isUncheckedJS);
        });
      }
      return errorType_;
    }
    if (indexInfo->isReadonly && (ast::isAssignmentTarget(node) || isDeleteTarget(node))) {
      error(node, diagnostics::Index_signature_in_type_0_only_permits_reading, {typeToString(apparentType)});
    }
    propType = indexInfo->valueType;
    if (core::isTrue(compilerOptions_.noUncheckedIndexedAccess) && assignmentKind != AssignmentKind::Definite) {
      std::array<Type*, 2> parts = {propType, missingType_};
      propType = getUnionType(parts);
    }
    if (core::isTrue(compilerOptions_.noPropertyAccessFromIndexSignature) && ast::isPropertyAccessExpression(node)) {
      error(right, diagnostics::Property_0_comes_from_an_index_signature_so_it_must_be_accessed_with_0,
            {std::string(right->text())});
    }
    if (indexInfo->declaration != nullptr && isDeprecatedDeclaration(indexInfo->declaration)) {
      std::array<ast::Node*, 1> declarations{indexInfo->declaration};
      addDeprecatedSuggestion(right, declarations, right->text());
    }
  } else {
    ast::Symbol* targetPropSymbol = resolveAliasWithDeprecationCheck(prop, right);
    if (isDeprecatedSymbol(targetPropSymbol) && isUncalledFunctionReference(node, targetPropSymbol) &&
        !targetPropSymbol->declarations().empty()) {
      addDeprecatedSuggestion(right, targetPropSymbol->declarations(), right->text());
    }
    checkPropertyNotUsedBeforeDeclaration(prop, node, right);
    markPropertyAsReferenced(prop, node, isSelfTypeAccess(left, parentSymbol));
    SymbolNodeLinks* symLinks = symbolNodeLinks_.get(node);
    if (loadField(symLinks->resolvedSymbol) == nullptr) {
      TSPP_CENSUS_NODE_MISS(ResolvedSymbol, node);
    }
    storeField(symLinks->resolvedSymbol, prop);
    checkPropertyAccessibility(node, left->kind == ast::Kind::SuperKeyword, ast::isWriteAccess(node), apparentType,
                               prop);
    if (isAssignmentToReadonlyEntity(node, prop, assignmentKind)) {
      error(right, diagnostics::Cannot_assign_to_0_because_it_is_a_read_only_property, {std::string(right->text())});
      return errorType_;
    }
    if (isThisPropertyAccessInConstructor(node, prop)) {
      propType = autoType_;
    } else if (writeOnly || ast::isWriteOnlyAccess(node)) {
      propType = getWriteTypeOfSymbol(prop);
    } else {
      propType = getTypeOfSymbol(prop);
    }
  }
  return getFlowTypeOfAccessExpression(node, prop, propType, right, checkMode);
}

bool Checker::isInPropertyInitializerOrClassStaticBlock(ast::Node* node, bool ignoreArrowFunctions) {
  return ast::findAncestorOrQuit(node, [ignoreArrowFunctions](ast::Node* n) {
           switch (n->kind) {
             case ast::Kind::PropertyDeclaration:
             case ast::Kind::ClassStaticBlockDeclaration:
               return ast::FindAncestorResult::True;
             case ast::Kind::TypeQuery:
             case ast::Kind::JsxClosingElement:
               return ast::FindAncestorResult::Quit;
             case ast::Kind::ArrowFunction:
               return ignoreArrowFunctions ? ast::FindAncestorResult::False : ast::FindAncestorResult::Quit;
             case ast::Kind::Block:
               return ast::isFunctionLikeDeclaration(n->parent) && n->parent->kind != ast::Kind::ArrowFunction
                          ? ast::FindAncestorResult::Quit
                          : ast::FindAncestorResult::False;
             default:
               return ast::FindAncestorResult::False;
           }
         }) != nullptr;
}

bool Checker::isUncalledFunctionReference(ast::Node* node, ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::Method)) {
    ast::Node* parent = ast::findAncestor(node->parent, [](ast::Node* n) { return !ast::isAccessExpression(n); });
    if (parent == nullptr) {
      parent = node->parent;
    }
    if (ast::isCallLikeExpression(parent)) {
      return ast::isCallOrNewExpression(parent) && ast::isIdentifier(node) && hasMatchingArgument(parent, node);
    }
    return std::ranges::all_of(symbol->declarations(),
                               [&](ast::Node* d) { return !ast::isFunctionLike(d) || isDeprecatedDeclaration(d); });
  }
  return true;
}

void Checker::checkPropertyNotUsedBeforeDeclaration(ast::Symbol* prop, ast::Node* node, ast::Node* right) {
  ast::Node* valueDeclaration = prop->valueDeclaration();
  if (valueDeclaration == nullptr || ast::getSourceFileOfNode(node)->isDeclarationFile) {
    return;
  }
  ast::DiagnosticPtr diagnostic;
  std::string declarationName(right->text());
  if (isInPropertyInitializerOrClassStaticBlock(node, false /*ignoreArrowFunctions*/) &&
      !isOptionalPropertyDeclaration(valueDeclaration) &&
      !(ast::isAccessExpression(node) && ast::isAccessExpression(node->expression())) &&
      !isBlockScopedNameDeclaredBeforeUse(valueDeclaration, right) &&
      !(ast::isMethodDeclaration(valueDeclaration) &&
        core::hasFlag(getCombinedModifierFlagsCached(valueDeclaration), ast::ModifierFlags::Static)) &&
      (core::getUseDefineForClassFields(compilerOptions_) || !isPropertyDeclaredInAncestorClass(prop))) {
    diagnostic = error(right, diagnostics::Property_0_is_used_before_its_initialization, {declarationName});
  } else if (ast::isClassDeclaration(valueDeclaration) && !ast::isTypeReferenceNode(node->parent) &&
             !core::hasFlag(valueDeclaration->flags, ast::NodeFlags::Ambient) &&
             !isBlockScopedNameDeclaredBeforeUse(valueDeclaration, right)) {
    diagnostic = error(right, diagnostics::Class_0_used_before_its_declaration, {declarationName});
  }
  if (diagnostic != nullptr) {
    diagnostic->addRelatedInfo(
        newDiagnosticForNode(valueDeclaration, diagnostics::X_0_is_declared_here, {declarationName}));
  }
}

bool Checker::isOptionalPropertyDeclaration(ast::Node* node) {
  return ast::isPropertyDeclaration(node) && !ast::hasAccessorModifier(node) && node->postfixToken() != nullptr &&
         node->postfixToken()->kind == ast::Kind::QuestionToken;
}

bool Checker::isPropertyDeclaredInAncestorClass(ast::Symbol* prop) {
  // Go dereferences a nil parent here and panics (for example on `globalThis.x` in a static initializer).
  TSPP_ASSERT(prop->parent() != nullptr, "isPropertyDeclaredInAncestorClass: property has no parent symbol");
  if (core::hasFlag(prop->parent()->flags(), ast::SymbolFlags::Class)) {
    if (auto baseTypes = getBaseTypes(getDeclaredTypeOfSymbol(prop->parent())); !baseTypes.empty()) {
      ast::Symbol* superProperty = getPropertyOfType(baseTypes[0], prop->name());
      return superProperty != nullptr && superProperty->valueDeclaration() != nullptr;
    }
  }
  return false;
}

/**
 * Check whether the requested property access is valid.
 * Returns true if node is a valid property access, and false otherwise.
 * @param node The node to be checked.
 * @param isSuper True if the access is from `super.`.
 * @param type The type of the object whose property is being accessed. (Not the type of the property.)
 * @param prop The symbol for the property being accessed.
 */
bool Checker::checkPropertyAccessibility(ast::Node* node, bool isSuper, bool writing, Type* t, ast::Symbol* prop) {
  return checkPropertyAccessibilityEx(node, isSuper, writing, t, prop, true /*reportError*/);
}

bool Checker::checkPropertyAccessibilityEx(ast::Node* node, bool isSuper, bool writing, Type* t, ast::Symbol* prop,
                                           bool reportError) {
  ast::Node* errorNode = nullptr;
  if (reportError) {
    switch (node->kind) {
      case ast::Kind::PropertyAccessExpression:
        errorNode = node->asPropertyAccessExpression()->name();
        break;
      case ast::Kind::QualifiedName:
        errorNode = node->asQualifiedName()->right;
        break;
      case ast::Kind::ImportType:
        errorNode = node;
        break;
      case ast::Kind::BindingElement:
        errorNode = getBindingElementPropertyName(node);
        break;
      default:
        errorNode = node->name();
        break;
    }
  }
  return checkPropertyAccessibilityAtLocation(node, isSuper, writing, t, prop, errorNode);
}

/**
 * Check whether the requested property can be accessed at the requested location.
 * Returns true if node is a valid property access, and false otherwise.
 * @param location The location node where we want to check if the property is accessible.
 * @param isSuper True if the access is from `super.`.
 * @param writing True if this is a write property access, false if it is a read property access.
 * @param containingType The type of the object whose property is being accessed. (Not the type of the property.)
 * @param prop The symbol for the property being accessed.
 * @param errorNode The node where we should report an invalid property access error, or undefined if we should not
 * report errors.
 */
bool Checker::checkPropertyAccessibilityAtLocation(ast::Node* location, bool isSuper, bool writing,
                                                   Type* containingType, ast::Symbol* prop, ast::Node* errorNode) {
  ast::ModifierFlags flags = getDeclarationModifierFlagsFromSymbolEx(prop, writing);
  if (isSuper) {
    // TS 1.0 spec (April 2014): 4.8.2
    // - In a constructor, instance member function, instance member accessor, or
    //   instance member variable initializer where this references a derived class instance,
    //   a super property access is permitted and must specify a public instance member function of the base class.
    // - In a static member function or static member accessor
    //   where this references the constructor function object of a derived class,
    //   a super property access is permitted and must specify a public static member function of the base class.
    if (core::hasFlag(flags, ast::ModifierFlags::Abstract)) {
      // A method cannot be accessed in a super property access if the method is abstract.
      // This error could mask a private property access error. But, a member
      // cannot simultaneously be private and abstract, so this will trigger an
      // additional error elsewhere.
      if (errorNode != nullptr) {
        error(errorNode, diagnostics::Abstract_method_0_in_class_1_cannot_be_accessed_via_super_expression,
              {symbolToString(prop), typeToString(getDeclaringClass(prop))});
      }
      return false;
    }
    // A class field cannot be accessed via super.* from a derived class.
    // This is true for both [[Set]] (old) and [[Define]] (ES spec) semantics.
    if (!core::hasFlag(flags, ast::ModifierFlags::Static) &&
        std::ranges::any_of(prop->declarations(), isClassInstanceProperty)) {
      if (errorNode != nullptr) {
        error(errorNode,
              diagnostics::Class_field_0_defined_by_the_parent_class_is_not_accessible_in_the_child_class_via_super,
              {symbolToString(prop)});
      }
      return false;
    }
  }
  // Referencing abstract properties within their own constructors is not allowed
  if (core::hasFlag(flags, ast::ModifierFlags::Abstract) && symbolHasNonMethodDeclaration(prop) &&
      (isThisProperty(location) || isThisInitializedObjectBindingExpression(location) ||
       (ast::isObjectBindingPattern(location->parent) && isThisInitializedDeclaration(location->parent->parent)))) {
    ast::Symbol* parentSymbol = getParentOfSymbol(prop);
    if (parentSymbol != nullptr && core::hasFlag(parentSymbol->flags(), ast::SymbolFlags::Class) &&
        isNodeUsedDuringClassInitialization(location)) {
      if (errorNode != nullptr) {
        error(errorNode, diagnostics::Abstract_property_0_in_class_1_cannot_be_accessed_in_the_constructor,
              {symbolToString(prop), symbolToString(parentSymbol)});
      }
      return false;
    }
  }
  // Public properties are otherwise accessible.
  if (!core::hasFlag(flags, ast::ModifierFlags::NonPublicAccessibilityModifier)) {
    return true;
  }
  // Property is known to be private or protected at this point
  // Private property is accessible if the property is within the declaring class
  if (core::hasFlag(flags, ast::ModifierFlags::Private)) {
    ast::Node* declaringClassDeclaration = nullptr;
    if (ast::Symbol* parent = getParentOfSymbol(prop); parent != nullptr) {
      declaringClassDeclaration = ast::getClassLikeDeclarationOfSymbol(parent);
    }
    if (declaringClassDeclaration == nullptr || !isNodeWithinClass(location, declaringClassDeclaration)) {
      if (errorNode != nullptr) {
        Type* declaringClass = getDeclaringClass(prop);
        error(errorNode, diagnostics::Property_0_is_private_and_only_accessible_within_class_1,
              {symbolToString(prop), typeToString(declaringClass != nullptr ? declaringClass : containingType)});
      }
      return false;
    }
    return true;
  }
  // Property is known to be protected at this point
  // All protected properties of a supertype are accessible in a super access
  if (isSuper) {
    return true;
  }
  // Find the first enclosing class that has the declaring classes of the protected constituents
  // of the property as base classes
  Type* enclosingClass = nullptr;
  for (ast::Node* container = ast::getContainingClass(location); container != nullptr;
       container = ast::getContainingClass(container)) {
    Type* klass = getDeclaredTypeOfSymbol(getSymbolOfDeclaration(container));
    if (isClassDerivedFromDeclaringClasses(klass, prop, writing)) {
      enclosingClass = klass;
      break;
    }
  }
  // A protected property is accessible if the property is within the declaring class or classes derived from it
  if (enclosingClass == nullptr) {
    // allow PropertyAccessibility if context is in function with this parameter
    // static member access is disallowed
    Type* klass = getEnclosingClassFromThisParameter(location);
    if (klass != nullptr && isClassDerivedFromDeclaringClasses(klass, prop, writing)) {
      enclosingClass = klass;
    }
    if (core::hasFlag(flags, ast::ModifierFlags::Static) || enclosingClass == nullptr) {
      if (errorNode != nullptr) {
        Type* declaringClass = getDeclaringClass(prop);
        error(errorNode, diagnostics::Property_0_is_protected_and_only_accessible_within_class_1_and_its_subclasses,
              {symbolToString(prop), typeToString(declaringClass != nullptr ? declaringClass : containingType)});
      }
      return false;
    }
  }
  // No further restrictions for static properties
  if (core::hasFlag(flags, ast::ModifierFlags::Static)) {
    return true;
  }
  if (core::hasFlag(containingType->flags, TypeFlags::TypeParameter)) {
    // get the original type -- represented as the type constraint of the 'this' type
    if (containingType->asTypeParameter()->isThisType) {
      containingType = getConstraintOfTypeParameter(containingType);
    } else {
      containingType = getBaseConstraintOfType(containingType);
    }
  }
  if (containingType == nullptr || !hasBaseType(containingType, enclosingClass)) {
    if (errorNode != nullptr && containingType != nullptr) {
      error(
          errorNode,
          diagnostics::
              Property_0_is_protected_and_only_accessible_through_an_instance_of_class_1_This_is_an_instance_of_class_2,
          {symbolToString(prop), typeToString(enclosingClass), typeToString(containingType)});
    }
    return false;
  }
  return true;
}

Type* Checker::getConstraintOfIndexedAccess(Type* t) {
  if (hasNonCircularBaseConstraint(t)) {
    return getConstraintFromIndexedAccess(t);
  }
  return nullptr;
}

Type* Checker::getConstraintFromIndexedAccess(Type* t) {
  IndexedAccessType* d = t->asIndexedAccessType();
  Type* resolved = indexedAccessResolvedConstraint(d);
  if (resolved == nullptr) {
    // The constraint is cached because it can be expensive to compute (e.g. when the index type is constrained
    // to a large union) and type relations may request it many times, such as once per constituent of a target union.
    Type* constraint = computeConstraintFromIndexedAccess(t);
    d = t->asIndexedAccessType();
    resolved = constraint != nullptr ? constraint : noConstraintType_;
    setIndexedAccessResolvedConstraint(d, resolved);
  }
  if (resolved != noConstraintType_) {
    return resolved;
  }
  return nullptr;
}

Type* Checker::computeConstraintFromIndexedAccess(Type* t) {
  IndexedAccessType* d = t->asIndexedAccessType();
  if (isMappedTypeGenericIndexedAccess(t)) {
    // For indexed access types of the form { [P in K]: E }[X], where K is non-generic and X is generic,
    // we substitute an instantiation of E where P is replaced with X.
    return substituteIndexedMappedType(d->objectType, d->indexType);
  }
  Type* indexConstraint = getSimplifiedTypeOrConstraint(d->indexType);
  if (indexConstraint != nullptr && indexConstraint != d->indexType) {
    if (Type* indexedAccess =
            getIndexedAccessTypeOrUndefined(d->objectType, indexConstraint, d->accessFlags, nullptr, nullptr);
        indexedAccess != nullptr) {
      return indexedAccess;
    }
  }
  Type* objectConstraint = getSimplifiedTypeOrConstraint(d->objectType);
  if (objectConstraint != nullptr && objectConstraint != d->objectType) {
    return getIndexedAccessTypeOrUndefined(objectConstraint, d->indexType, d->accessFlags, nullptr, nullptr);
  }
  return nullptr;
}

Type* Checker::getConstraintOfConditionalType(Type* t) {
  if (hasNonCircularBaseConstraint(t)) {
    return getConstraintFromConditionalType(t);
  }
  return nullptr;
}

Type* Checker::getConstraintFromConditionalType(Type* t) {
  if (Type* constraint = getConstraintOfDistributiveConditionalType(t); constraint != nullptr) {
    return constraint;
  }
  return getDefaultConstraintOfConditionalType(t);
}

Type* Checker::getDefaultConstraintOfConditionalType(Type* t) {
  ConditionalType* d = t->asConditionalType();
  Type* resolved = conditionalResolvedDefaultConstraint(d);
  if (resolved == nullptr) {
    // An `any` branch of a conditional type would normally be viral - specifically, without special handling here,
    // a conditional type with a single branch of type `any` would be assignable to anything, since it's constraint
    // would simplify to just `any`. This result is _usually_ unwanted - so instead here we elide an `any` branch
    // from the constraint type, in effect treating `any` like `never` rather than `unknown` in this location.
    Type* trueConstraint = getInferredTrueTypeFromConditionalType(t);
    Type* falseConstraint = getFalseTypeFromConditionalType(t);
    if (isTypeAny(trueConstraint)) {
      resolved = falseConstraint;
    } else if (isTypeAny(falseConstraint)) {
      resolved = trueConstraint;
    } else {
      Type* types[] = {trueConstraint, falseConstraint};
      resolved = getUnionType(types);
    }
    setConditionalResolvedDefaultConstraint(d, resolved);
  }
  return resolved;
}

Type* Checker::getConstraintOfDistributiveConditionalType(Type* t) {
  ConditionalType* d = t->asConditionalType();
  Type* resolved = conditionalResolvedConstraintOfDistributive(d);
  if (resolved == nullptr) {
    // Check if we have a conditional type of the form 'T extends U ? X : Y', where T is a constrained
    // type parameter. If so, create an instantiation of the conditional type where T is replaced
    // with its constraint. We do this because if the constraint is a union type it will be distributed
    // over the conditional type and possibly reduced. For example, 'T extends undefined ? never : T'
    // removes 'undefined' from T.
    // We skip returning a distributive constraint for a restrictive instantiation of a conditional type
    // as the constraint for all type params (check type included) have been replace with `unknown`, which
    // is going to produce even more false positive/negative results than the distribute constraint already does.
    Type* restrictiveType = interns_->cachedTypes_.find(CachedTypeKey{CachedTypeKind::RestrictiveInstantiation, t->id});
    if (d->root->isDistributive && restrictiveType != t) {
      Type* constraint = getSimplifiedType(d->checkType, false /*writing*/);
      if (constraint == d->checkType) {
        constraint = getConstraintOfType(constraint);
      }
      if (constraint != nullptr && constraint != d->checkType) {
        Type* instantiated = getConditionalTypeInstantiation(
            t, prependTypeMapping(arena_, d->root->checkType, constraint, d->mapper), true /*forConstraint*/, nullptr);
        if (!core::hasFlag(instantiated->flags, TypeFlags::Never)) {
          setConditionalResolvedConstraintOfDistributive(d, instantiated);
          return instantiated;
        }
      }
    }
    resolved = noConstraintType_;
    setConditionalResolvedConstraintOfDistributive(d, resolved);
  }
  if (resolved != noConstraintType_) {
    return resolved;
  }
  return nullptr;
}

bool Checker::isMappedTypeGenericIndexedAccess(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::IndexedAccess)) {
    Type* objectType = t->asIndexedAccessType()->objectType;
    return core::hasFlag(objectType->objectFlags, ObjectFlags::Mapped) && !isGenericMappedType(objectType) &&
           isGenericIndexType(t->asIndexedAccessType()->indexType) &&
           !core::hasFlag(getMappedTypeModifiers(objectType), MappedTypeModifiers::ExcludeOptional) &&
           objectType->asMappedType()->declaration->asMappedTypeNode()->nameType == nullptr;
  }
  return false;
}

Type* Checker::getConstraintOfType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    return getConstraintOfTypeParameter(t);
  }
  if (core::hasFlag(t->flags, TypeFlags::IndexedAccess)) {
    return getConstraintOfIndexedAccess(t);
  }
  if (core::hasFlag(t->flags, TypeFlags::Conditional)) {
    return getConstraintOfConditionalType(t);
  }
  return getBaseConstraintOfType(t);
}

Type* Checker::getConstraintOfTypeParameter(Type* typeParameter) {
  if (hasNonCircularBaseConstraint(typeParameter)) {
    return getConstraintFromTypeParameter(typeParameter);
  }
  return nullptr;
}

bool Checker::hasNonCircularBaseConstraint(Type* t) {
  std::vector<BaseConstraintFrame> stack;
  return getResolvedBaseConstraint(t, stack) != circularConstraintType_;
}

// This is a worker function. Use getConstraintOfTypeParameter which guards against circular constraints
Type* Checker::getConstraintFromTypeParameter(Type* t) {
  if (!core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    return nullptr;
  }
  TypeParameter* tp = t->asTypeParameter();
  Type* resolved = typeParameterConstraint(tp);
  if (resolved == nullptr) {
    Type* constraint = nullptr;
    if (tp->target != nullptr) {
      constraint = instantiateType(getConstraintOfTypeParameter(tp->target), tp->mapper);
    } else {
      ast::Node* constraintDeclaration = getConstraintDeclaration(t);
      if (constraintDeclaration != nullptr) {
        constraint = getTypeFromTypeNode(constraintDeclaration);
        if (core::hasFlag(constraint->flags, TypeFlags::Any) && !isErrorType(constraint)) {
          // use stringNumberSymbolType as the base constraint for mapped type key constraints (unknown isn;t
          // assignable to that, but `any` was), use unknown otherwise
          if (ast::isMappedTypeNode(constraintDeclaration->parent->parent)) {
            constraint = stringNumberSymbolType_;
          } else {
            constraint = unknownType_;
          }
        }
      } else {
        constraint = getInferredTypeParameterConstraint(t, false);
      }
    }
    if (constraint == nullptr) {
      constraint = noConstraintType_;
    }
    resolved = constraint;
    setTypeParameterConstraint(tp, resolved);
  }
  if (resolved != noConstraintType_) {
    return resolved;
  }
  return nullptr;
}

Type* Checker::getConstraintOrUnknownFromTypeParameter(Type* t) {
  Type* result = getConstraintFromTypeParameter(t);
  return result != nullptr ? result : unknownType_;
}

Type* Checker::getInferredTypeParameterConstraint(Type* t, bool omitTypeReferences) {
  std::vector<Type*> inferences;
  if (t->symbol != nullptr) {
    for (ast::Node* declaration : t->symbol->declarations()) {
      if (!ast::isInferTypeNode(declaration->parent)) {
        continue;
      }
      // When an 'infer T' declaration is immediately contained in a type reference node
      // (such as 'Foo<infer T>'), T's constraint is inferred from the constraint of the
      // corresponding type parameter in 'Foo'. When multiple 'infer T' declarations are
      // present, we form an intersection of the inferred constraint types.
      ast::Node* child = declaration->parent;
      ast::Node* parent = child->parent;
      while (parent != nullptr && ast::isParenthesizedTypeNode(parent)) {
        child = parent;
        parent = child->parent;
      }
      if (ast::isTypeReferenceNode(parent) && !omitTypeReferences) {
        std::span<Type* const> typeParameters = getTypeParametersForTypeReferenceOrImport(parent);
        if (!typeParameters.empty()) {
          auto typeArguments = parent->typeArguments();
          auto it = std::ranges::find(typeArguments, child);
          size_t index = static_cast<size_t>(it - typeArguments.begin());
          if (it != typeArguments.end() && index < typeParameters.size()) {
            if (Type* declaredConstraint = getConstraintOfTypeParameter(typeParameters[index]);
                declaredConstraint != nullptr) {
              // Type parameter constraints can reference other type parameters so
              // constraints need to be instantiated. If instantiation produces the
              // type parameter itself, we discard that inference. For example, in
              //   type Foo<T extends string, U extends T> = [T, U];
              //   type Bar<T> = T extends Foo<infer X, infer X> ? Foo<X, X> : T;
              // the instantiated constraint for U is X, so we discard that inference.
              TypeMapper* mapper = newDeferredTypeMapper(arena_, typeParameters, parent);
              Type* constraint = instantiateType(declaredConstraint, mapper);
              if (constraint != t) {
                inferences.push_back(constraint);
              }
            }
          }
        }
      } else if ((ast::isParameterDeclaration(parent) && parent->asParameterDeclaration()->dotDotDotToken != nullptr) ||
                 ast::isRestTypeNode(parent) ||
                 (ast::isNamedTupleMember(parent) && parent->asNamedTupleMember()->dotDotDotToken != nullptr)) {
        inferences.push_back(createArrayType(unknownType_));
      } else if (ast::isTemplateLiteralTypeSpan(parent)) {
        inferences.push_back(stringType_);
      } else if (ast::isTypeParameterDeclaration(parent) && ast::isMappedTypeNode(parent->parent)) {
        inferences.push_back(stringNumberSymbolType_);
      } else if (ast::isMappedTypeNode(parent) && parent->asMappedTypeNode()->type != nullptr &&
                 ast::skipParentheses(parent->asMappedTypeNode()->type) == declaration->parent &&
                 ast::isConditionalTypeNode(parent->parent) &&
                 parent->parent->asConditionalTypeNode()->extendsType == parent &&
                 ast::isMappedTypeNode(parent->parent->asConditionalTypeNode()->checkType) &&
                 parent->parent->asConditionalTypeNode()->checkType->asMappedTypeNode()->type != nullptr) {
        ast::Node* checkMappedType = parent->parent->asConditionalTypeNode()->checkType;
        Type* nodeType = getTypeFromTypeNode(checkMappedType->asMappedTypeNode()->type);
        ast::Node* checkMappedTypeParameter = checkMappedType->asMappedTypeNode()->typeParameter;
        ast::Node* constraintNode = checkMappedTypeParameter->asTypeParameterDeclaration()->constraint;
        TypeMapper* mapper = newSimpleTypeMapper(
            arena_, getDeclaredTypeOfSymbol(getSymbolOfDeclaration(checkMappedTypeParameter)),
            constraintNode != nullptr ? getTypeFromTypeNode(constraintNode) : stringNumberSymbolType_);
        inferences.push_back(instantiateType(nodeType, mapper));
      }
    }
  }
  if (!inferences.empty()) {
    return getIntersectionType(inferences);
  }
  return nullptr;
}

Type* Checker::getEffectiveTypeArgumentAtIndex(ast::Node* node, std::span<Type* const> typeParameters, int32_t index) {
  auto typeArguments = node->typeArguments();
  if (static_cast<size_t>(index) < typeArguments.size()) {
    return getTypeFromTypeNode(typeArguments[static_cast<size_t>(index)]);
  }
  return getEffectiveTypeArguments(node, typeParameters)[static_cast<size_t>(index)];
}

std::span<Type* const> Checker::getTypeParametersForTypeReferenceOrImport(ast::Node* node) {
  Type* t = getTypeFromTypeNode(node);
  if (!isErrorType(t)) {
    ast::Symbol* symbol = getResolvedSymbolOrNil(node);
    if (symbol != nullptr) {
      return getTypeParametersForTypeAndSymbol(t, symbol);
    }
  }
  return {};
}

std::span<Type* const> Checker::getTypeParametersForTypeAndSymbol(Type* t, ast::Symbol* symbol) {
  if (!isErrorType(t)) {
    if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeAlias)) {
      if (auto parameters = cachedTypeAliasParameters(symbol); !parameters.empty()) {
        return parameters;
      }
    }
    if (core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
      return t->target()->asInterfaceType()->localTypeParameters();
    }
  }
  return {};
}

bool Checker::symbolHasNonMethodDeclaration(ast::Symbol* symbol) {
  return forEachProperty(symbol,
                         [](ast::Symbol* prop) { return !core::hasFlag(prop->flags(), ast::SymbolFlags::Method); });
}

bool Checker::isNodeUsedDuringClassInitialization(ast::Node* node) {
  return ast::findAncestorOrQuit(node, [](ast::Node* element) {
           if ((ast::isConstructorDeclaration(element) && ast::nodeIsPresent(element->body())) ||
               ast::isPropertyDeclaration(element)) {
             return ast::FindAncestorResult::True;
           }
           if (ast::isClassLike(element) || ast::isFunctionLikeDeclaration(element)) {
             return ast::FindAncestorResult::Quit;
           }
           return ast::FindAncestorResult::False;
         }) != nullptr;
}

bool Checker::isNodeWithinClass(ast::Node* node, ast::Node* classDeclaration) {
  return forEachEnclosingClass(node, [&](ast::Node* n) { return n == classDeclaration; });
}

bool Checker::forEachEnclosingClass(ast::Node* node, core::FunctionRef<bool(ast::Node*)> callback) {
  for (ast::Node* containingClass = ast::getContainingClass(node); containingClass != nullptr;
       containingClass = ast::getContainingClass(containingClass)) {
    if (callback(containingClass)) {
      return true;
    }
  }
  return false;
}

Type* Checker::getDeclaringClass(ast::Symbol* prop) {
  if (prop->parent() != nullptr && core::hasFlag(prop->parent()->flags(), ast::SymbolFlags::Class)) {
    return getDeclaredTypeOfSymbol(getParentOfSymbol(prop));
  }
  return nullptr;
}

bool Checker::isClassDerivedFromDeclaringClasses(Type* checkClass, ast::Symbol* prop, bool writing) {
  return !forEachProperty(prop, [&](ast::Symbol* p) {
    if (core::hasFlag(getDeclarationModifierFlagsFromSymbolEx(p, writing), ast::ModifierFlags::Protected)) {
      return !hasBaseType(checkClass, getDeclaringClass(p));
    }
    return false;
  });
}

Type* Checker::getEnclosingClassFromThisParameter(ast::Node* node) {
  // 'this' type for a node comes from, in priority order...
  // 1. The type of a syntactic 'this' parameter in the enclosing function scope
  ast::Node* thisParameter = getThisParameterFromNodeContext(node);
  Type* thisType = nullptr;
  if (thisParameter != nullptr && thisParameter->type() != nullptr) {
    thisType = getTypeFromTypeNode(thisParameter->type());
  }
  if (thisType != nullptr) {
    // 2. The constraint of a type parameter used for an explicit 'this' parameter
    if (core::hasFlag(thisType->flags, TypeFlags::TypeParameter)) {
      thisType = getConstraintOfTypeParameter(thisType);
    }
  } else {
    // 3. The 'this' parameter of a contextual type
    ast::Node* thisContainer =
        ast::getThisContainer(node, false /*includeArrowFunctions*/, false /*includeClassComputedPropertyName*/);
    if (thisContainer != nullptr && ast::isFunctionLike(thisContainer)) {
      thisType = getContextualThisParameterType(thisContainer);
    }
  }
  if (thisType != nullptr &&
      core::hasFlag(thisType->objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Reference)) {
    return getTargetType(thisType);
  }
  return nullptr;
}

ast::Node* getThisParameterFromNodeContext(ast::Node* node) {
  ast::Node* thisContainer =
      ast::getThisContainer(node, false /*includeArrowFunctions*/, false /*includeClassComputedPropertyName*/);
  if (thisContainer != nullptr && ast::isFunctionLike(thisContainer)) {
    return ast::getThisParameter(thisContainer);
  }
  return nullptr;
}

bool Checker::forEachProperty(ast::Symbol* prop, core::FunctionRef<bool(ast::Symbol*)> callback) {
  if (!core::hasFlag(prop->checkFlags(), ast::CheckFlags::Synthetic)) {
    return callback(prop);
  }
  const ValueSymbolLinks* propLinks = valueSymbolLinks_.tryGet(prop);
  if (propLinks == nullptr || propLinks->getContainingType() == nullptr) {
    return false;
  }
  for (Type* t : propLinks->getContainingType()->types()) {
    ast::Symbol* p = getPropertyOfType(t, prop->name());
    if (p != nullptr && forEachProperty(p, callback)) {
      return true;
    }
  }
  return false;
}

bool Checker::isValidOverrideOf(ast::Symbol* sourceProp, ast::Symbol* targetProp) {
  return !forEachProperty(targetProp, [&](ast::Symbol* tp) {
    if (core::hasFlag(getDeclarationModifierFlagsFromSymbol(tp), ast::ModifierFlags::Protected)) {
      return !isPropertyInClassDerivedFrom(sourceProp, getDeclaringClass(tp));
    }
    return false;
  });
}

bool Checker::isPropertyInClassDerivedFrom(ast::Symbol* prop, Type* baseClass) {
  return forEachProperty(prop, [&](ast::Symbol* sp) {
    Type* sourceClass = getDeclaringClass(sp);
    if (sourceClass != nullptr) {
      return hasBaseType(sourceClass, baseClass);
    }
    return false;
  });
}

bool Checker::isThisPropertyAccessInConstructor(ast::Node* node, ast::Symbol* prop) {
  ast::Node* constructor = nullptr;
  if (auto [kind, location] = isConstructorDeclaredThisProperty(prop);
      kind == ThisAssignmentDeclarationKind::Constructor) {
    constructor = location;
  } else if (isThisProperty(node) && isAutoTypedProperty(prop)) {
    constructor = getDeclaringConstructor(prop);
  }
  return ast::getThisContainer(node, true /*includeArrowFunctions*/, false /*includeClassComputedPropertyName*/) ==
         constructor;
}

bool Checker::isAutoTypedProperty(ast::Symbol* symbol) {
  // A property is auto-typed when its declaration has no type annotation or initializer and we're in
  // noImplicitAny mode or a .js file.
  ast::Node* declaration = symbol->valueDeclaration();
  return declaration != nullptr && ast::isPropertyDeclaration(declaration) && declaration->type() == nullptr &&
         declaration->initializer() == nullptr && noImplicitAny_;
}

ast::Node* Checker::getDeclaringConstructor(ast::Symbol* symbol) {
  for (ast::Node* declaration : symbol->declarations()) {
    ast::Node* container =
        ast::getThisContainer(declaration, false /*includeArrowFunctions*/, false /*includeClassComputedPropertyName*/);
    if (container != nullptr && ast::isConstructorDeclaration(container)) {
      return container;
    }
  }
  return nullptr;
}

void Checker::markPropertyAsReferenced(ast::Symbol* prop, ast::Node* nodeForCheckWriteOnly, bool isSelfTypeAccess) {
  if (!core::hasFlag(prop->flags(), ast::SymbolFlags::ClassMember) || prop->valueDeclaration() == nullptr) {
    return;
  }
  bool hasPrivateModifier = ast::hasSyntacticModifier(prop->valueDeclaration(), ast::ModifierFlags::Private);
  bool hasPrivateIdentifier =
      prop->valueDeclaration()->name() != nullptr && ast::isPrivateIdentifier(prop->valueDeclaration()->name());
  if (!hasPrivateModifier && !hasPrivateIdentifier) {
    return;
  }
  if (nodeForCheckWriteOnly != nullptr && ast::isWriteOnlyAccess(nodeForCheckWriteOnly) &&
      !core::hasFlag(prop->flags(), ast::SymbolFlags::SetAccessor)) {
    return;
  }
  if (isSelfTypeAccess) {
    // Find any FunctionLikeDeclaration because those create a new 'this' binding. But this should only matter for
    // methods (or getters/setters).
    ast::Node* containingMethod =
        ast::findAncestor(nodeForCheckWriteOnly, [](ast::Node* n) { return ast::isFunctionLikeDeclaration(n); });
    if (containingMethod != nullptr && containingMethod->declarationData() != nullptr &&
        containingMethod->declarationData()->symbol == prop) {
      return;
    }
  }
  ast::Symbol* target = prop;
  if (core::hasFlag(prop->checkFlags(), ast::CheckFlags::Instantiated)) {
    const ValueSymbolLinks* propLinks = valueSymbolLinks_.tryGet(prop);
    target = propLinks != nullptr ? propLinks->target : nullptr;
  }
  symbolReferenceLinks_.get(target)->referenceKinds |= ast::SymbolFlags::All;
}

bool Checker::isSelfTypeAccess(ast::Node* name, ast::Symbol* parent) {
  return name->kind == ast::Kind::ThisKeyword || (parent != nullptr && ast::isEntityNameExpression(name) &&
                                                  parent == getResolvedSymbol(ast::getFirstIdentifier(name)));
}

Type* Checker::getFlowTypeOfAccessExpression(ast::Node* node, ast::Symbol* prop, Type* propType, ast::Node* errorNode,
                                             CheckMode checkMode) {
  AssignmentKind assignmentKind = getAssignmentTargetKind(node);
  if (assignmentKind == AssignmentKind::Definite) {
    return removeMissingType(propType, prop != nullptr && core::hasFlag(prop->flags(), ast::SymbolFlags::Optional));
  }
  if (prop != nullptr &&
      !core::hasFlag(prop->flags(),
                     ast::SymbolFlags::Variable | ast::SymbolFlags::Property | ast::SymbolFlags::Accessor) &&
      !(core::hasFlag(prop->flags(), ast::SymbolFlags::Method) && core::hasFlag(propType->flags, TypeFlags::Union))) {
    return propType;
  }
  if (propType == autoType_) {
    return getFlowTypeOfProperty(node, prop);
  }
  propType = getNarrowableTypeForReference(propType, node, checkMode);
  // If strict null checks and strict property initialization checks are enabled, if we have
  // a this.xxx property access, if the property is an instance property without an initializer,
  // and if we are in a constructor of the same class as the property declaration, assume that
  // the property is uninitialized at the top of the control flow.
  bool assumeUninitialized = false;
  if (strictNullChecks_ && prop != nullptr) {
    if (ast::Node* declaration = prop->valueDeclaration(); declaration != nullptr) {
      if (strictPropertyInitialization_ && ast::isAccessExpression(node) &&
          node->expression()->kind == ast::Kind::ThisKeyword) {
        if (isPropertyWithoutInitializer(declaration) && !ast::isStatic(declaration)) {
          ast::Node* flowContainer = getControlFlowContainer(node);
          if (ast::isConstructorDeclaration(flowContainer) && flowContainer->parent == declaration->parent &&
              !core::hasFlag(declaration->flags, ast::NodeFlags::Ambient)) {
            assumeUninitialized = true;
          }
        }
      } else if (ast::isBinaryExpression(declaration) &&
                 ast::isPropertyAccessExpression(declaration->asBinaryExpression()->left) &&
                 getControlFlowContainer(node) == getControlFlowContainer(declaration)) {
        assumeUninitialized = true;
      }
    }
  }
  Type* flowType = getFlowTypeOfReferenceEx(
      node, propType, addOptionalityEx(propType, false /*isProperty*/, assumeUninitialized), nullptr, nullptr);
  if (assumeUninitialized && !containsUndefinedType(propType) && containsUndefinedType(flowType)) {
    error(errorNode, diagnostics::Property_0_is_used_before_being_assigned, {symbolToString(prop)});
    // Return the declared type to reduce follow-on errors
    return propType;
  }
  if (assignmentKind != AssignmentKind::None) {
    return getBaseTypeOfLiteralType(flowType);
  }
  return flowType;
}

Type* Checker::getFlowTypeOfProperty(ast::Node* reference, ast::Symbol* prop) {
  Type* initialType = undefinedType_;
  if (prop != nullptr && prop->valueDeclaration() != nullptr &&
      (!isAutoTypedProperty(prop) ||
       core::hasFlag(prop->valueDeclaration()->modifierFlags(), ast::ModifierFlags::Ambient))) {
    if (Type* baseType = getTypeOfPropertyInBaseClass(prop); baseType != nullptr) {
      initialType = baseType;
    }
  }
  return getFlowTypeOfReferenceEx(reference, autoType_, initialType, nullptr, nullptr);
}

// Return the inherited type of the given property or undefined if property doesn't exist in a base class.
Type* Checker::getTypeOfPropertyInBaseClass(ast::Symbol* property) {
  if (Type* classType = getDeclaringClass(property); classType != nullptr) {
    std::span<Type* const> baseClassTypes = getBaseTypes(classType);
    if (!baseClassTypes.empty()) {
      return getTypeOfPropertyOfType(baseClassTypes[0], property->name());
    }
  }
  return nullptr;
}

bool Checker::isMethodAccessForCall(ast::Node* node) {
  while (node->parent != nullptr && ast::isParenthesizedExpression(node->parent)) {
    node = node->parent;
  }
  return node->parent != nullptr && ast::isCallOrNewExpression(node->parent) && node->parent->expression() == node;
}

ast::Symbol* Checker::lookupSymbolForPrivateIdentifierDeclaration(std::string_view propName, ast::Node* location) {
  for (ast::Node* containingClass = getContainingClassExcludingClassDecorators(location); containingClass != nullptr;
       containingClass = ast::getContainingClass(containingClass)) {
    ast::Symbol* symbol = ast::nodeSymbol(containingClass);
    std::string name = binder::getSymbolNameForPrivateIdentifier(symbol, propName);
    if (symbol->members() != nullptr) {
      if (ast::Symbol* prop = symbol->members()->get(name); prop != nullptr) {
        return prop;
      }
    }
    if (symbol->exports() != nullptr) {
      if (ast::Symbol* prop = symbol->exports()->get(name); prop != nullptr) {
        return prop;
      }
    }
  }
  return nullptr;
}

ast::Symbol* Checker::getPrivateIdentifierPropertyOfType(Type* leftType, ast::Symbol* lexicallyScopedIdentifier) {
  return getPropertyOfType(leftType, lexicallyScopedIdentifier->name());
}

bool Checker::checkPrivateIdentifierPropertyAccess(Type* leftType, ast::Node* right,
                                                   ast::Symbol* lexicallyScopedIdentifier) {
  // Either the identifier could not be looked up in the lexical scope OR the lexically scoped identifier did not
  // exist on the type. Find a private identifier with the same description on the type.
  ast::Symbol* propertyOnType = nullptr;
  for (ast::Symbol* symbol : getPropertiesOfType(leftType)) {
    ast::Node* decl = symbol->valueDeclaration();
    if (decl != nullptr && decl->name() != nullptr && ast::isPrivateIdentifier(decl->name()) &&
        decl->name()->text() == right->text()) {
      propertyOnType = symbol;
      break;
    }
  }
  std::string diagName = scanner::declarationNameToString(right);
  if (propertyOnType != nullptr) {
    ast::Node* typeValueDecl = propertyOnType->valueDeclaration();
    ast::Node* typeClass = ast::getContainingClass(typeValueDecl);
    // We found a private identifier property with the same description.
    // Either:
    // - There is a lexically scoped private identifier AND it shadows the one we found on the type.
    // - It is an attempt to access the private identifier outside of the class.
    if (lexicallyScopedIdentifier != nullptr && lexicallyScopedIdentifier->valueDeclaration() != nullptr) {
      ast::Node* lexicalValueDecl = lexicallyScopedIdentifier->valueDeclaration();
      ast::Node* lexicalClass = ast::getContainingClass(lexicalValueDecl);
      if (ast::findAncestor(lexicalClass, [typeClass](ast::Node* n) { return typeClass == n; }) != nullptr) {
        ast::DiagnosticPtr diagnostic = error(
            right,
            diagnostics::
                The_property_0_cannot_be_accessed_on_type_1_within_this_class_because_it_is_shadowed_by_another_private_identifier_with_the_same_spelling,
            {diagName, typeToString(leftType)});
        diagnostic->addRelatedInfo(newDiagnosticForNode(
            lexicalValueDecl, diagnostics::The_shadowing_declaration_of_0_is_defined_here, {diagName}));
        diagnostic->addRelatedInfo(newDiagnosticForNode(
            typeValueDecl, diagnostics::The_declaration_of_0_that_you_probably_intended_to_use_is_defined_here,
            {diagName}));
        return true;
      }
    }
    error(right, diagnostics::Property_0_is_not_accessible_outside_class_1_because_it_has_a_private_identifier,
          {diagName, symbolToString(ast::nodeSymbol(typeClass))});
    return true;
  }
  return false;
}

void Checker::reportNonexistentProperty(ast::Node* propNode, Type* containingType, bool isUncheckedJS) {
  NonExistentPropertyKey key{propNode, containingType, isUncheckedJS};
  if (!nonExistentProperties_.insert(key).second) {
    return;
  }
#ifdef TSPP_CENSUS
  if (censusFile_ != nullptr) {
    ast::SourceFile* propFile = ast::getSourceFileOfNode(propNode);
    if (propFile != nullptr && propFile != censusFile_) {
      TSPP_CENSUS_RECORD(CheckOnceCrossFile);
    }
  }
#endif
  NodeLinks* links = nodeLinks_.get(propNode);
  if (core::hasFlag(links->flags, NodeCheckFlags::TypeChecked)) {
    return;
  }
  links->flags |= NodeCheckFlags::TypeChecked;
  if (ast::isJSDocNameReferenceContext(propNode)) {
    return;
  }
  ast::DiagnosticPtr diagnostic;
  if (!ast::isPrivateIdentifier(propNode) && core::hasFlag(containingType->flags, TypeFlags::Union) &&
      !core::hasFlag(containingType->flags, TypeFlags::Primitive)) {
    for (Type* subtype : containingType->types()) {
      if (getPropertyOfType(subtype, propNode->text()) == nullptr &&
          getApplicableIndexInfoForName(subtype, propNode->text()) == nullptr) {
        diagnostic = newDiagnosticChainForNode(diagnostic, propNode, diagnostics::Property_0_does_not_exist_on_type_1,
                                               {scanner::declarationNameToString(propNode), typeToString(subtype)});
        break;
      }
    }
  }
  if (typeHasStaticProperty(propNode->text(), containingType)) {
    std::string propName = scanner::declarationNameToString(propNode);
    std::string typeName = typeToString(containingType);
    diagnostic = newDiagnosticChainForNode(
        diagnostic, propNode,
        diagnostics::Property_0_does_not_exist_on_type_1_Did_you_mean_to_access_the_static_member_2_instead,
        {propName, typeName, typeName + "." + propName});
  } else {
    Type* promisedType = getPromisedTypeOfPromise(containingType);
    if (promisedType != nullptr && getPropertyOfType(promisedType, propNode->text()) != nullptr) {
      diagnostic =
          newDiagnosticChainForNode(diagnostic, propNode, diagnostics::Property_0_does_not_exist_on_type_1,
                                    {scanner::declarationNameToString(propNode), typeToString(containingType)});
      diagnostic->addRelatedInfo(newDiagnosticForNode(propNode, diagnostics::Did_you_forget_to_use_await));
    } else {
      std::string missingProperty = scanner::declarationNameToString(propNode);
      std::string container = typeToString(containingType);
      std::string_view libSuggestion = getSuggestedLibForNonExistentProperty(missingProperty, containingType);
      if (!libSuggestion.empty()) {
        diagnostic = newDiagnosticChainForNode(
            diagnostic, propNode,
            diagnostics::
                Property_0_does_not_exist_on_type_1_Do_you_need_to_change_your_target_library_Try_changing_the_lib_compiler_option_to_2_or_later,
            {missingProperty, container, std::string(libSuggestion)});
      } else {
        ast::Symbol* suggestion = getSuggestedSymbolForNonexistentProperty(propNode, containingType);
        if (suggestion != nullptr) {
          std::string suggestedName(ast::symbolName(suggestion));
          const diagnostics::Message& message = isUncheckedJS
                                                    ? diagnostics::Property_0_may_not_exist_on_type_1_Did_you_mean_2
                                                    : diagnostics::Property_0_does_not_exist_on_type_1_Did_you_mean_2;
          diagnostic =
              newDiagnosticChainForNode(diagnostic, propNode, message, {missingProperty, container, suggestedName});
          if (suggestion->valueDeclaration() != nullptr) {
            diagnostic->addRelatedInfo(newDiagnosticForNode(suggestion->valueDeclaration(),
                                                            diagnostics::X_0_is_declared_here, {suggestedName}));
          }
        } else {
          diagnostic = elaborateNeverIntersection(diagnostic, propNode, containingType);
          const diagnostics::Message& message =
              containerSeemsToBeEmptyDomElement(containingType)
                  ? diagnostics::Property_0_does_not_exist_on_type_1_Try_changing_the_lib_compiler_option_to_include_dom
                  : diagnostics::Property_0_does_not_exist_on_type_1;
          diagnostic = newDiagnosticChainForNode(diagnostic, propNode, message, {missingProperty, container});
        }
      }
    }
  }
  bool isError =
      !isUncheckedJS || diagnostic->code() != diagnostics::Property_0_may_not_exist_on_type_1_Did_you_mean_2.code;
  addErrorOrSuggestion(isError, std::move(diagnostic));
}

bool Checker::typeHasStaticProperty(std::string_view propName, Type* containingType) {
  if (containingType->symbol != nullptr) {
    ast::Symbol* prop = getPropertyOfType(getTypeOfSymbol(containingType->symbol), propName);
    return prop != nullptr && prop->valueDeclaration() != nullptr && ast::isStatic(prop->valueDeclaration());
  }
  return false;
}

bool Checker::containerSeemsToBeEmptyDomElement(Type* containingType) {
  bool hasDomLib = std::ranges::find(compilerOptions_.lib, "lib.dom.d.ts") != compilerOptions_.lib.end();
  auto hasCommonDomTypeName = [](Type* t) {
    if (t->symbol == nullptr) {
      return false;
    }
    std::string_view name = t->symbol->name();
    return name == "EventTarget" || name == "Node" || name == "Element" ||
           (name.starts_with("HTML") && name.ends_with("Element"));
  };
  bool everyDom = core::hasFlag(containingType->flags, TypeFlags::UnionOrIntersection)
                      ? std::ranges::all_of(containingType->types(), hasCommonDomTypeName)
                      : hasCommonDomTypeName(containingType);
  return !hasDomLib && everyDom && isEmptyObjectType(containingType);
}

std::string_view Checker::getSuggestedLibForNonExistentProperty(std::string_view missingProperty,
                                                                Type* containingType) {
  ast::Symbol* container = getApparentType(containingType)->symbol;
  if (container != nullptr) {
    return lookupFeatureLibForProperty(container->name(), missingProperty);
  }
  return {};
}

ast::Symbol* Checker::getSuggestedSymbolForNonexistentProperty(ast::Node* name, Type* containingType) {
  auto props = getPropertiesOfType(containingType);
  return getSpellingSuggestionForName(name->text(), props, ast::SymbolFlags::Value);
}

bool Checker::hasDefaultValue(ast::Node* node) {
  return (ast::isBindingElement(node) && node->initializer() != nullptr) ||
         (ast::isPropertyAssignment(node) && hasDefaultValue(node->initializer())) ||
         (ast::isShorthandPropertyAssignment(node) &&
          node->asShorthandPropertyAssignment()->objectAssignmentInitializer != nullptr) ||
         (ast::isBinaryExpression(node) && node->asBinaryExpression()->operatorToken->kind == ast::Kind::EqualsToken);
}

Type* Checker::checkObjectLiteral(ast::Node* node, CheckMode checkMode) {
  ast::Symbol* nodeSym = node->declarationData() == nullptr ? nullptr : node->declarationData()->symbol;
  auto props = node->properties();
  // Expando object literals have empty properties but filled exports
  if (props.empty() && nodeSym != nullptr && ast::symbolTableSize(nodeSym->exports()) != 0) {
    Type* result = newAnonymousType(nodeSym, nodeSym->exports(), {}, {}, {});
    if (ast::isInJSFile(node) && !ast::isJsonSourceFile(ast::getSourceFileOfNode(node))) {
      result->objectFlags |= ObjectFlags::JSLiteral;
    }
    return result;
  }
  SpreadOrder spreadOrder;
  ScopedSpreadOrder numbering(*this, &spreadOrder);
  checkNodeDeferred(node);
  bool inDestructuringPattern = ast::isAssignmentTarget(node);
  // Grammar checking
  checkGrammarObjectLiteralExpression(node->asObjectLiteralExpression(), inDestructuringPattern);
  ast::SymbolTable* allPropertiesTable = strictNullChecks_ ? ast::newSymbolTable(arena_) : nullptr;
  ast::SymbolTable* propertiesTable = ast::newSymbolTable(arena_);
  std::vector<ast::Symbol*> propertiesArray;
  Type* spread = emptyObjectType_;
  pushCachedContextualType(node);
  Type* contextualType = getApparentTypeOfContextualType(node, ContextFlags::None);
  bool contextualTypeHasPattern = false;
  if (contextualType != nullptr) {
    if (ast::Node* pattern = interns_->patternForType_.find(contextualType);
        pattern != nullptr && (ast::isObjectBindingPattern(pattern) || ast::isObjectLiteralExpression(pattern))) {
      contextualTypeHasPattern = true;
    }
  }
  bool inConstContext = isConstContext(node);
  ast::CheckFlags checkFlags = inConstContext ? ast::CheckFlags::Readonly : ast::CheckFlags::None;
  ObjectFlags objectFlags = ObjectFlags::FreshLiteral;
  bool patternWithComputedProperties = false;
  bool hasComputedStringProperty = false;
  bool hasComputedNumberProperty = false;
  bool hasComputedSymbolProperty = false;
  // Spreads may cause an early bail; ensure computed names are always checked (this is cached)
  // As otherwise they may not be checked until exports for the type at this position are retrieved,
  // which may never occur.
  for (ast::Node* elem : props) {
    if (elem->name() != nullptr && ast::isComputedPropertyName(elem->name())) {
      checkComputedPropertyName(elem->name());
    }
  }
  size_t offset = 0;
  auto createObjectLiteralType = [&]() -> Type* {
    std::vector<IndexInfo*> indexInfos;
    bool isReadonly = isConstContext(node);
    std::span<ast::Symbol* const> tail = std::span<ast::Symbol* const>(propertiesArray).subspan(offset);
    if (hasComputedStringProperty) {
      indexInfos.push_back(getObjectLiteralIndexInfo(isReadonly, tail, stringType_));
    }
    if (hasComputedNumberProperty) {
      indexInfos.push_back(getObjectLiteralIndexInfo(isReadonly, tail, numberType_));
    }
    if (hasComputedSymbolProperty) {
      indexInfos.push_back(getObjectLiteralIndexInfo(isReadonly, tail, esSymbolType_));
    }
    Type* result = newAnonymousType(nodeSym, propertiesTable, {}, {}, arena_.copyArray<IndexInfo*>(indexInfos));
    result->objectFlags |= objectFlags | ObjectFlags::ObjectLiteral | ObjectFlags::ContainsObjectOrArrayLiteral;
    if (contextualType == nullptr && ast::isInJSFile(node) && !ast::isJsonSourceFile(ast::getSourceFileOfNode(node))) {
      result->objectFlags |= ObjectFlags::JSLiteral;
    }
    if (patternWithComputedProperties) {
      result->objectFlags |= ObjectFlags::ObjectLiteralPatternWithComputedProperties;
    }
    if (inDestructuringPattern) {
      interns_->patternForType_.insert(result, node);
    }
    return result;
  };
  for (ast::Node* memberDecl : props) {
    ast::Symbol* member = getSymbolOfDeclaration(memberDecl);
    Type* computedNameType = nullptr;
    if (memberDecl->name() != nullptr && ast::isComputedPropertyName(memberDecl->name())) {
      computedNameType = checkComputedPropertyName(memberDecl->name());
    }
    if (ast::isPropertyAssignment(memberDecl) || ast::isShorthandPropertyAssignment(memberDecl) ||
        ast::isObjectLiteralMethod(memberDecl)) {
      Type* t = nullptr;
      switch (memberDecl->kind) {
        case ast::Kind::PropertyAssignment:
          t = checkPropertyAssignment(memberDecl, checkMode);
          break;
        case ast::Kind::ShorthandPropertyAssignment:
          t = checkShorthandPropertyAssignment(memberDecl, inDestructuringPattern, checkMode);
          break;
        default:
          t = checkObjectLiteralMethod(memberDecl, checkMode);
          break;
      }
      objectFlags |= t->objectFlags & ObjectFlags::PropagatingFlags;
      Type* nameType =
          computedNameType != nullptr && isTypeUsableAsPropertyName(computedNameType) ? computedNameType : nullptr;
      ast::Symbol* prop = nameType != nullptr
                              ? newSymbolEx(ast::SymbolFlags::Property | member->flags(),
                                            getPropertyNameFromType(nameType), checkFlags | ast::CheckFlags::Late)
                              : newSymbolEx(ast::SymbolFlags::Property | member->flags(), member->name(), checkFlags);
      ValueSymbolLinks* links = valueSymbolLinks_.get(prop);
      if (nameType != nullptr) {
        setValueSymbolNameType(arena_, links, nameType);
      }
      if (inDestructuringPattern && hasDefaultValue(memberDecl)) {
        // If object literal is an assignment pattern and if the assignment pattern specifies a default value
        // for the property, make the property optional.
        prop->setFlags(prop->flags() | ast::SymbolFlags::Optional);
      } else if (contextualTypeHasPattern &&
                 !core::hasFlag(contextualType->objectFlags, ObjectFlags::ObjectLiteralPatternWithComputedProperties)) {
        // If object literal is contextually typed by the implied type of a binding pattern, and if the
        // binding pattern specifies a default value for the property, make the property optional.
        if (ast::Symbol* impliedProp = getPropertyOfType(contextualType, member->name()); impliedProp != nullptr) {
          prop->setFlags(prop->flags() | (impliedProp->flags() & ast::SymbolFlags::Optional));
        } else if (getIndexInfoOfType(contextualType, stringType_) == nullptr) {
          error(memberDecl->name(),
                diagnostics::Object_literal_may_only_specify_known_properties_and_0_does_not_exist_in_type_1,
                {symbolToString(member), typeToString(contextualType)});
        }
      }
      prop->setDeclarations(arena_, member->declarations());
      prop->setParent(member->parent());
      prop->setValueDeclaration(member->valueDeclaration());
      links->resolvedType = t;
      links->target = member;
      member = prop;
      if (allPropertiesTable != nullptr) {
        allPropertiesTable->set(arena_, prop->name(), prop);
      }
      if (contextualType != nullptr && core::hasFlag(checkMode, CheckMode::Inferential) &&
          !core::hasFlag(checkMode, CheckMode::SkipContextSensitive) &&
          (ast::isPropertyAssignment(memberDecl) || ast::isMethodDeclaration(memberDecl)) &&
          isContextSensitive(memberDecl)) {
        InferenceContext* inferenceContext = getInferenceContext(node);
        // In CheckMode.Inferential we should always have an inference context
        ast::Node* inferenceNode = ast::isPropertyAssignment(memberDecl) ? memberDecl->initializer() : memberDecl;
        addIntraExpressionInferenceSite(inferenceContext, inferenceNode, t);
      }
    } else if (memberDecl->kind == ast::Kind::SpreadAssignment) {
      if (!propertiesArray.empty()) {
        spread = getSpreadType(spread, createObjectLiteralType(), nodeSym, objectFlags, inConstContext);
        propertiesArray.clear();
        propertiesTable = ast::newSymbolTable(arena_);
        hasComputedStringProperty = false;
        hasComputedNumberProperty = false;
        hasComputedSymbolProperty = false;
      }
      Type* t = getReducedType(checkExpressionEx(memberDecl->expression(), checkMode & CheckMode::Inferential));
      if (isValidSpreadType(t)) {
        Type* mergedType = tryMergeUnionOfObjectTypeAndEmptyObject(t, inConstContext);
        if (allPropertiesTable != nullptr) {
          checkSpreadPropOverrides(mergedType, allPropertiesTable, memberDecl);
        }
        offset = propertiesArray.size();
        if (isErrorType(spread)) {
          continue;
        }
        spread = getSpreadType(spread, mergedType, nodeSym, objectFlags, inConstContext);
      } else {
        error(memberDecl, diagnostics::Spread_types_may_only_be_created_from_object_types);
        spread = errorType_;
      }
      continue;
    } else {
      // TypeScript 1.0 spec (April 2014)
      // A get accessor declaration is processed in the same manner as
      // an ordinary function declaration(section 6.1) with no parameters.
      // A set accessor declaration is processed in the same manner
      // as an ordinary function declaration with a single parameter and a Void return type.
      TSPP_ASSERT(memberDecl->kind == ast::Kind::GetAccessor || memberDecl->kind == ast::Kind::SetAccessor,
                  "expected an accessor");
      checkNodeDeferred(memberDecl);
    }
    if (computedNameType != nullptr &&
        !core::hasFlag(computedNameType->flags, TypeFlags::StringOrNumberLiteralOrUnique)) {
      if (isTypeAssignableTo(computedNameType, stringNumberSymbolType_)) {
        if (isTypeAssignableTo(computedNameType, numberType_)) {
          hasComputedNumberProperty = true;
        } else if (isTypeAssignableTo(computedNameType, esSymbolType_)) {
          hasComputedSymbolProperty = true;
        } else {
          hasComputedStringProperty = true;
        }
        if (inDestructuringPattern) {
          patternWithComputedProperties = true;
        }
      }
    } else {
      propertiesTable->set(arena_, member->name(), member);
    }
    propertiesArray.push_back(member);
  }
  popContextualType();
  if (isErrorType(spread)) {
    return errorType_;
  }
  if (spread != emptyObjectType_) {
    if (!propertiesArray.empty()) {
      spread = getSpreadType(spread, createObjectLiteralType(), nodeSym, objectFlags, inConstContext);
      propertiesArray.clear();
      propertiesTable = ast::newSymbolTable(arena_);
      hasComputedStringProperty = false;
      hasComputedNumberProperty = false;
    }
    // remap the raw emptyObjectType fed in at the top into a fresh empty object literal type, unique to this use site
    return mapType(spread, [&](Type* t) -> Type* {
      if (t == emptyObjectType_) {
        return createObjectLiteralType();
      }
      return t;
    });
  }
  return createObjectLiteralType();
}

void Checker::checkContextualDeprecations(ast::Node* node) {
  Type* contextualType = getApparentTypeOfContextualType(node, ContextFlags::None);
  for (ast::Node* property : node->properties()) {
    if (property->name() != nullptr && !ast::isComputedPropertyName(property->name())) {
      checkDeprecatedProperty(property->name(), contextualType);
    }
  }
}

void Checker::checkDeprecatedProperty(ast::Node* name, Type* contextualType) {
  if (contextualType == nullptr) {
    return;
  }
  // A JSX attribute's name may be namespaced (`a:b`), whose text Go builds by concatenation.
  std::string text = name->textString();
  ast::Symbol* prop = getPropertyOfType(contextualType, text);
  if (prop == nullptr || prop->declarations().empty()) {
    return;
  }
  if (isDeprecatedSymbol(prop)) {
    addDeprecatedSuggestion(name, prop->declarations(), text);
  }
}

void Checker::checkSpreadPropOverrides(Type* t, ast::SymbolTable* props, ast::Node* spread) {
  for (ast::Symbol* right : getPropertiesOfType(t)) {
    if (!core::hasFlag(right->flags(), ast::SymbolFlags::Optional) &&
        !core::hasFlag(right->checkFlags(), ast::CheckFlags::Partial)) {
      if (ast::Symbol* left = props->get(right->name()); left != nullptr) {
        ast::DiagnosticPtr diagnostic = error(
            left->valueDeclaration(), diagnostics::X_0_is_specified_more_than_once_so_this_usage_will_be_overwritten,
            {std::string(left->name())});
        diagnostic->addRelatedInfo(
            newDiagnosticForNode(spread, diagnostics::This_spread_always_overwrites_this_property));
      }
    }
  }
}

// Since the source of spread types are object literals, which are not binary,
// this function should be called in a left folding style, with left = previous result of getSpreadType
// and right = the new element to be spread.
Type* Checker::getSpreadType(Type* left, Type* right, ast::Symbol* symbol, ObjectFlags objectFlags, bool readonly) {
  if (core::hasFlag(left->flags, TypeFlags::Any) || core::hasFlag(right->flags, TypeFlags::Any)) {
    return anyType_;
  }
  if (core::hasFlag(left->flags, TypeFlags::Unknown) || core::hasFlag(right->flags, TypeFlags::Unknown)) {
    return unknownType_;
  }
  if (core::hasFlag(left->flags, TypeFlags::Never)) {
    return right;
  }
  if (core::hasFlag(right->flags, TypeFlags::Never)) {
    return left;
  }
  left = tryMergeUnionOfObjectTypeAndEmptyObject(left, readonly);
  if (core::hasFlag(left->flags, TypeFlags::Union)) {
    std::array<Type*, 2> pair = {left, right};
    if (checkCrossProductUnion(pair)) {
      return mapSpreadUnion(left, [&](Type* t) { return getSpreadType(t, right, symbol, objectFlags, readonly); });
    }
    return errorType_;
  }
  right = tryMergeUnionOfObjectTypeAndEmptyObject(right, readonly);
  if (core::hasFlag(right->flags, TypeFlags::Union)) {
    std::array<Type*, 2> pair = {left, right};
    if (checkCrossProductUnion(pair)) {
      return mapSpreadUnion(right, [&](Type* t) { return getSpreadType(left, t, symbol, objectFlags, readonly); });
    }
    return errorType_;
  }
  if (core::hasFlag(right->flags, TypeFlags::BooleanLike | TypeFlags::NumberLike | TypeFlags::BigIntLike |
                                      TypeFlags::StringLike | TypeFlags::EnumLike | TypeFlags::NonPrimitive |
                                      TypeFlags::Index)) {
    return left;
  }
  if (isGenericObjectType(left) || isGenericObjectType(right)) {
    if (isEmptyObjectType(left)) {
      return right;
    }
    // When the left type is an intersection, we may need to merge the last constituent of the
    // intersection with the right type. For example when the left type is 'T & { a: string }'
    // and the right type is '{ b: string }' we produce 'T & { a: string, b: string }'.
    if (core::hasFlag(left->flags, TypeFlags::Intersection)) {
      std::span<Type* const> types = left->types();
      Type* lastLeft = types.back();
      if (isNonGenericObjectType(lastLeft) && isNonGenericObjectType(right)) {
        std::vector<Type*> newTypes(types.begin(), types.end());
        newTypes.back() = getSpreadType(lastLeft, right, symbol, objectFlags, readonly);
        return getIntersectionType(newTypes);
      }
    }
    std::array<Type*, 2> pair = {left, right};
    return getIntersectionType(pair);
  }
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  ankerl::unordered_dense::set<std::string_view> skippedPrivateMembers;
  std::vector<IndexInfo*> indexInfos;
  if (left == emptyObjectType_) {
    auto infos = getIndexInfosOfType(right);
    indexInfos.assign(infos.begin(), infos.end());
  } else {
    std::array<Type*, 2> pair = {left, right};
    auto infos = getUnionIndexInfos(pair);
    indexInfos.assign(infos.begin(), infos.end());
  }
  for (ast::Symbol* rightProp : getPropertiesOfType(right)) {
    if (core::hasFlag(getDeclarationModifierFlagsFromSymbol(rightProp),
                      ast::ModifierFlags::Private | ast::ModifierFlags::Protected)) {
      skippedPrivateMembers.insert(rightProp->name());
    } else if (isSpreadableProperty(rightProp)) {
      members->set(arena_, rightProp->name(), getSpreadSymbol(rightProp, readonly));
    }
  }
  for (ast::Symbol* leftProp : getPropertiesOfType(left)) {
    if (skippedPrivateMembers.contains(leftProp->name()) || !isSpreadableProperty(leftProp)) {
      continue;
    }
    if (ast::Symbol* rightProp = members->get(leftProp->name()); rightProp != nullptr) {
      Type* rightType = getTypeOfSymbol(rightProp);
      if (core::hasFlag(rightProp->flags(), ast::SymbolFlags::Optional)) {
        std::vector<ast::Node*> declarations(leftProp->declarations().begin(), leftProp->declarations().end());
        declarations.insert(declarations.end(), rightProp->declarations().begin(), rightProp->declarations().end());
        ast::SymbolFlags flags = ast::SymbolFlags::Property | (leftProp->flags() & ast::SymbolFlags::Optional);
        ast::Symbol* result = newSymbol(flags, leftProp->name());
        ValueSymbolLinks* links = valueSymbolLinks_.get(result);
        // Optimization: avoid calculating the union type if spreading into the exact same type.
        // This is common, e.g. spreading one options bag into another where the bags have the
        // same type, or have properties which overlap. If the unions are large, it may turn out
        // to be expensive to perform subtype reduction.
        Type* leftType = getTypeOfSymbol(leftProp);
        Type* leftTypeWithoutUndefined = removeMissingOrUndefinedType(leftType);
        Type* rightTypeWithoutUndefined = removeMissingOrUndefinedType(rightType);
        if (leftTypeWithoutUndefined == rightTypeWithoutUndefined) {
          links->resolvedType = leftType;
        } else {
          std::array<Type*, 2> parts = {leftType, rightTypeWithoutUndefined};
          links->resolvedType = getUnionTypeEx(parts, UnionReduction::Subtype, nullptr, nullptr);
        }
        SpreadLinks* spread = spreadLinks_.get(result);
        spread->leftSpread = leftProp;
        spread->rightSpread = rightProp;
        result->setDeclarations(arena_, declarations);
        const ValueSymbolLinks* leftLinks = valueSymbolLinks_.tryGet(leftProp);
        setValueSymbolNameType(arena_, links, leftLinks != nullptr ? leftLinks->getNameType() : nullptr);
        members->set(arena_, leftProp->name(), result);
      }
    } else {
      members->set(arena_, leftProp->name(), getSpreadSymbol(leftProp, readonly));
    }
  }
  std::vector<IndexInfo*> spreadIndexInfos;
  spreadIndexInfos.reserve(indexInfos.size());
  for (IndexInfo* info : indexInfos) {
    spreadIndexInfos.push_back(getIndexInfoWithReadonly(info, readonly));
  }
  Type* result = newAnonymousType(symbol, members, {}, {}, arena_.copyArray<IndexInfo*>(spreadIndexInfos));
  result->objectFlags |= ObjectFlags::ObjectLiteral | ObjectFlags::ContainsObjectOrArrayLiteral |
                         ObjectFlags::ContainsSpread | objectFlags;
  numberSpreadType(result);
  return result;
}

Type* Checker::mapSpreadUnion(Type* unionType, core::FunctionRef<Type*(Type*)> f) {
  if (spreadOrder_ == nullptr) {
    return mapType(unionType, f);
  }
  ++spreadOrder_->unions;
  Type* result = mapType(unionType, f);
  --spreadOrder_->unions;
  return result;
}

void Checker::numberSpreadType(const Type* t) {
  if (orderLayout_ != nullptr && spreadOrder_ != nullptr && spreadOrder_->unions != 0) {
    interns_->spreadOrders_.insert(t, arena_.make<uint32_t>(++spreadOrder_->last));
  }
}

void Checker::copySpreadOrder(const Type* from, const Type* to) {
  if (orderLayout_ != nullptr) {
    if (const uint32_t* order = interns_->spreadOrders_.find(from); order != nullptr) {
      interns_->spreadOrders_.insert(to, order);
    }
  }
}

uint32_t Checker::spreadOrderOf(Type* t) const {
  if (t->kind != TypeKind::Object) {
    return 0;
  }
  // Instantiating a union instantiates its constituents in order, so an instance takes its target's number.
  while (Type* target = t->asObjectType()->target) {
    if (target == t || target->kind != TypeKind::Object) {
      break;
    }
    t = target;
  }
  const uint32_t* order = interns_->spreadOrders_.find(t);
  return order == nullptr ? 0 : *order;
}

IndexInfo* Checker::getIndexInfoWithReadonly(IndexInfo* info, bool readonly) {
  if (info->isReadonly != readonly) {
    return newIndexInfo(info->keyType, info->valueType, readonly, info->declaration, info->components);
  }
  return info;
}

bool Checker::isValidSpreadType(Type* t) {
  Type* s = removeDefinitelyFalsyTypes(mapType(t, [this](Type* m) { return getBaseConstraintOrType(m); }));
  return core::hasFlag(s->flags, TypeFlags::Any | TypeFlags::NonPrimitive | TypeFlags::Object |
                                     TypeFlags::InstantiableNonPrimitive) ||
         (core::hasFlag(s->flags, TypeFlags::UnionOrIntersection) &&
          std::ranges::all_of(s->types(), [this](Type* m) { return isValidSpreadType(m); }));
}

bool Checker::isNonGenericObjectType(Type* t) {
  return core::hasFlag(t->flags, TypeFlags::Object) && !isGenericMappedType(t);
}

Type* Checker::tryMergeUnionOfObjectTypeAndEmptyObject(Type* t, bool readonly) {
  if (!core::hasFlag(t->flags, TypeFlags::Union)) {
    return t;
  }
  auto types = t->types();
  if (std::ranges::all_of(types, [this](Type* m) { return isEmptyObjectTypeOrSpreadsIntoEmptyObject(m); })) {
    auto it = std::ranges::find_if(types, [this](Type* m) { return isEmptyObjectType(m); });
    return it != types.end() ? *it : emptyObjectType_;
  }
  auto first = std::ranges::find_if(types, [this](Type* m) { return !isEmptyObjectTypeOrSpreadsIntoEmptyObject(m); });
  if (first == types.end()) {
    return t;
  }
  Type* firstType = *first;
  bool hasSecond = std::ranges::any_of(
      types, [&](Type* m) { return m != firstType && !isEmptyObjectTypeOrSpreadsIntoEmptyObject(m); });
  if (hasSecond) {
    return t;
  }
  // gets the type as if it had been spread, but where everything in the spread is made optional
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  for (ast::Symbol* prop : getPropertiesOfType(firstType)) {
    if (core::hasFlag(getDeclarationModifierFlagsFromSymbol(prop),
                      ast::ModifierFlags::Private | ast::ModifierFlags::Protected)) {
      // do nothing, skip privates
    } else if (isSpreadableProperty(prop)) {
      bool isSetonlyAccessor = core::hasFlag(prop->flags(), ast::SymbolFlags::SetAccessor) &&
                               !core::hasFlag(prop->flags(), ast::SymbolFlags::GetAccessor);
      ast::SymbolFlags flags = ast::SymbolFlags::Property | ast::SymbolFlags::Optional;
      ast::Symbol* result = newSymbolEx(flags, prop->name(),
                                        (prop->checkFlags() & ast::CheckFlags::Late) |
                                            (readonly ? ast::CheckFlags::Readonly : ast::CheckFlags::None));
      ValueSymbolLinks* links = valueSymbolLinks_.get(result);
      links->resolvedType = isSetonlyAccessor
                                ? undefinedType_
                                : addOptionalityEx(getTypeOfSymbol(prop), true /*isProperty*/, true /*isOptional*/);
      result->setDeclarations(arena_, prop->declarations());
      const ValueSymbolLinks* propLinks = valueSymbolLinks_.tryGet(prop);
      setValueSymbolNameType(arena_, links, propLinks != nullptr ? propLinks->getNameType() : nullptr);
      members->set(arena_, prop->name(), result);
    }
  }
  Type* spread = newAnonymousType(firstType->symbol, members, {}, {}, getIndexInfosOfType(firstType));
  spread->objectFlags |= ObjectFlags::ObjectLiteral | ObjectFlags::ContainsObjectOrArrayLiteral;
  return spread;
}

// We approximate own properties as non-methods plus methods that are inside the object literal
bool Checker::isSpreadableProperty(ast::Symbol* prop) {
  auto declarations = prop->declarations();
  return (!std::ranges::any_of(declarations, ast::isPrivateIdentifierClassElementDeclaration) &&
          !core::hasFlag(prop->flags(),
                         ast::SymbolFlags::Method | ast::SymbolFlags::GetAccessor | ast::SymbolFlags::SetAccessor)) ||
         !std::ranges::any_of(declarations,
                              [](ast::Node* d) { return d->parent != nullptr && ast::isClassLike(d->parent); });
}

ast::Symbol* Checker::getSpreadSymbol(ast::Symbol* prop, bool readonly) {
  bool isSetonlyAccessor = core::hasFlag(prop->flags(), ast::SymbolFlags::SetAccessor) &&
                           !core::hasFlag(prop->flags(), ast::SymbolFlags::GetAccessor);
  if (!isSetonlyAccessor && readonly == isReadonlySymbol(prop)) {
    return prop;
  }
  ast::SymbolFlags flags = ast::SymbolFlags::Property | (prop->flags() & ast::SymbolFlags::Optional);
  ast::Symbol* result = newSymbolEx(
      flags, prop->name(),
      (prop->checkFlags() & ast::CheckFlags::Late) | (readonly ? ast::CheckFlags::Readonly : ast::CheckFlags::None));
  ValueSymbolLinks* links = valueSymbolLinks_.get(result);
  links->resolvedType = isSetonlyAccessor ? undefinedType_ : getTypeOfSymbol(prop);
  result->setDeclarations(arena_, prop->declarations());
  const ValueSymbolLinks* propLinks = valueSymbolLinks_.tryGet(prop);
  setValueSymbolNameType(arena_, links, propLinks != nullptr ? propLinks->getNameType() : nullptr);
  return result;
}

bool Checker::isEmptyObjectTypeOrSpreadsIntoEmptyObject(Type* t) {
  return isEmptyObjectType(t) ||
         core::hasFlag(t->flags, TypeFlags::Null | TypeFlags::Undefined | TypeFlags::BooleanLike |
                                     TypeFlags::NumberLike | TypeFlags::BigIntLike | TypeFlags::StringLike |
                                     TypeFlags::EnumLike | TypeFlags::NonPrimitive | TypeFlags::Index);
}

Type* Checker::checkPropertyAssignment(ast::Node* node, CheckMode checkMode) {
  // Do not use hasDynamicName here, because that returns false for well known symbols.
  // We want to perform checkComputedPropertyName for all computed properties, including
  // well known symbols.
  if (ast::isComputedPropertyName(node->name())) {
    checkComputedPropertyName(node->name());
  }
  Type* initializerType = checkExpressionForMutableLocation(node->initializer(), checkMode);
  if (node->type() != nullptr) {
    Type* t = getTypeFromTypeNode(node->type());
    checkTypeAssignableToAndOptionallyElaborate(initializerType, t, node, node->initializer(), nullptr, nullptr);
    return t;
  }
  return initializerType;
}

Type* Checker::checkShorthandPropertyAssignment(ast::Node* node, bool inDestructuringPattern, CheckMode checkMode) {
  ast::Node* expr = nullptr;
  if (!inDestructuringPattern) {
    expr = node->asShorthandPropertyAssignment()->objectAssignmentInitializer;
  }
  if (expr == nullptr) {
    expr = node->name();
  }
  Type* expressionType = checkExpressionForMutableLocation(expr, checkMode);
  if (node->type() != nullptr) {
    Type* t = getTypeFromTypeNode(node->type());
    checkTypeAssignableToAndOptionallyElaborate(expressionType, t, node, expr, nullptr, nullptr);
    return t;
  }
  return expressionType;
}

Type* Checker::getNarrowedTypeOfSymbol(ast::Symbol* symbol, ast::Node* location) {
  Type* t = getTypeOfSymbol(symbol);
  ast::Node* declaration = symbol->valueDeclaration();
  if (declaration == nullptr) {
    return t;
  }
  // If we have a non-rest binding element with no initializer declared as a const variable or a const-like
  // parameter (a parameter for which there are no assignments in the function body), and if the parent type
  // for the destructuring is a union type, one or more of the binding elements may represent discriminant
  // properties, and we want the effects of conditional checks on such discriminants to affect the types of
  // other binding elements from the same destructuring. We use the binding pattern AST instance as a
  // pseudo-reference and narrow this reference as if it occurred in the specified location. We then recompute the
  // narrowed binding element type by destructuring from the narrowed parent type.
  if (ast::isBindingElement(declaration) && declaration->initializer() == nullptr && !hasDotDotDotToken(declaration) &&
      declaration->parent->elements().size() >= 2) {
    ast::Node* rootDeclaration = ast::getRootDeclaration(declaration);
    ast::Node* rootInitializer = rootDeclaration->initializer();
    // Avoid declaration circularity without blocking binding defaults or nested callbacks.
    if (rootInitializer != nullptr && ast::isNodeDescendantOf(location, rootInitializer) &&
        getControlFlowContainer(declaration) == getControlFlowContainer(location)) {
      return t;
    }
    ast::Node* parent = declaration->parent->parent;
    if ((ast::isVariableDeclaration(rootDeclaration) &&
         core::hasFlag(getCombinedNodeFlagsCached(rootDeclaration), ast::NodeFlags::Constant)) ||
        ast::isParameterDeclaration(rootDeclaration)) {
      NodeLinks* links = nodeLinks_.get(parent);
      if (!core::hasFlag(links->flags, NodeCheckFlags::InCheckIdentifier)) {
        links->flags |= NodeCheckFlags::InCheckIdentifier;
        Type* parentType = getTypeForBindingElementParent(parent, CheckMode::Normal);
        Type* parentTypeConstraint = nullptr;
        if (parentType != nullptr) {
          parentTypeConstraint = mapType(parentType, [this](Type* m) { return getBaseConstraintOrType(m); });
        }
        // Guard parent-type resolution only; flow analysis should allow re-entrant narrowing
        nodeLinks_.get(parent)->flags &= ~NodeCheckFlags::InCheckIdentifier;
        if (parentTypeConstraint != nullptr && core::hasFlag(parentTypeConstraint->flags, TypeFlags::Union) &&
            !(ast::isParameterDeclaration(rootDeclaration) && isSomeSymbolAssigned(rootDeclaration))) {
          ast::Node* pattern = declaration->parent;
          Type* narrowedType = getFlowTypeOfReferenceEx(pattern, parentTypeConstraint, parentTypeConstraint,
                                                        nullptr /*flowContainer*/, getFlowNodeOfNode(location));
          if (core::hasFlag(narrowedType->flags, TypeFlags::Never)) {
            t = neverType_;
          } else {
            // Destructurings are validated against the parent type elsewhere. Here we disable tuple bounds
            // checks because the narrowed type may have lower arity than the full parent type. For example,
            // for the declaration [x, y]: [1, 2] | [3], we may have narrowed the parent type to just [3].
            t = getBindingElementTypeFromParentType(declaration, narrowedType, true /*noTupleBoundsCheck*/);
          }
        }
      }
    }
  } else if (ast::isParameterDeclaration(declaration) && declaration->type() == nullptr &&
             declaration->initializer() == nullptr && !hasDotDotDotToken(declaration)) {
    // If we have a const-like parameter with no type annotation or initializer, and if the parameter is contextually
    // typed by a signature with a single rest parameter of a union of tuple types, one or more of the parameters may
    // represent discriminant tuple elements, and we want the effects of conditional checks on such discriminants to
    // affect the types of other parameters in the same parameter list. We use the function AST node as a
    // pseudo-reference and narrow it as if it occurred in the specified location, then index into the narrowed
    // tuple type.
    ast::Node* fn = declaration->parent;
    if (fn->parameters().size() >= 2 && isContextSensitiveFunctionOrObjectLiteralMethod(fn)) {
      Signature* contextualSignature = getContextualSignature(fn);
      if (contextualSignature != nullptr && contextualSignature->parameters.size() == 1 &&
          signatureHasRestParameter(contextualSignature)) {
        TypeMapper* mapper = nullptr;
        if (InferenceContext* context = getInferenceContext(fn); context != nullptr) {
          mapper = context->nonFixingMapper;
        }
        Type* restType =
            getReducedApparentType(instantiateType(getTypeOfSymbol(contextualSignature->parameters[0]), mapper));
        if (core::hasFlag(restType->flags, TypeFlags::Union) &&
            everyType(restType, [](Type* m) { return isTupleType(m); }) &&
            std::ranges::none_of(fn->parameters(), [this](ast::Node* p) { return isSomeSymbolAssigned(p); })) {
          Type* narrowedType =
              getFlowTypeOfReferenceEx(fn, restType, restType, nullptr /*flowContainer*/, getFlowNodeOfNode(location));
          auto params = fn->parameters();
          int32_t index = static_cast<int32_t>(std::ranges::find(params, declaration) - params.begin()) -
                          (ast::getThisParameter(fn) != nullptr ? 1 : 0);
          t = getIndexedAccessType(narrowedType, getNumberLiteralType(jsnum::Number(index)));
        }
      }
    }
  }
  return t;
}

Type* Checker::checkObjectLiteralMethod(ast::Node* node, CheckMode checkMode) {
  checkGrammarMethod(node);
  // Do not use hasDynamicName here, because that returns false for well known symbols.
  // We want to perform checkComputedPropertyName for all computed properties, including
  // well known symbols.
  if (ast::isComputedPropertyName(node->name())) {
    checkComputedPropertyName(node->name());
  }
  Type* uninstantiatedType = checkFunctionExpressionOrObjectLiteralMethod(node, checkMode);
  return instantiateTypeWithSingleGenericCallSignature(node, uninstantiatedType, checkMode);
}

Type* Checker::checkExpressionForMutableLocation(ast::Node* node, CheckMode checkMode) {
  Type* t = checkExpressionEx(node, checkMode);
  if (isConstContext(node)) {
    return getRegularTypeOfLiteralType(t);
  }
  if (isTypeAssertion(node)) {
    return t;
  }
  return getWidenedLiteralLikeTypeForContextualType(
      t, instantiateContextualType(getContextualType(node, ContextFlags::None), node, ContextFlags::None));
}

bool Checker::isGenericFunctionReturningFunction(Signature* signature) {
  return !signatureTypeParameters(signature).empty() && isFunctionType(getReturnTypeOfSignature(signature));
}

void Checker::skippedGenericFunction(ast::Node* node, CheckMode checkMode) {
  if (core::hasFlag(checkMode, CheckMode::Inferential)) {
    // We have skipped a generic function during inferential typing. Obtain the inference context and
    // indicate this has occurred such that we know a second pass of inference is be needed.
    InferenceContext* context = getInferenceContext(node);
    context->flags |= InferenceFlags::SkippedGenericFunction;
  }
}

Type* Checker::checkParenthesizedExpression(ast::Node* node, CheckMode checkMode) {
  return checkExpressionEx(node->expression(), checkMode);
}

void Checker::checkCollisionsForDeclarationName(ast::Node* node, ast::Node* name) {
  if (name == nullptr) {
    return;
  }
  checkCollisionWithRequireExportsInGeneratedCode(node, name);
  checkCollisionWithGlobalObjectInGeneratedCode(node, name);
  checkCollisionWithGlobalPromiseInGeneratedCode(node, name);
  recordPotentialCollisionWithWeakMapSetInGeneratedCode(node, name);
  recordPotentialCollisionWithReflectInGeneratedCode(node, name);
  if (ast::isClassLike(node)) {
    checkTypeNameIsReserved(name, diagnostics::Class_name_cannot_be_0);
    if (!core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
      checkClassNameCollisionWithObject(name);
    }
  } else if (ast::isEnumDeclaration(node)) {
    checkTypeNameIsReserved(name, diagnostics::Enum_name_cannot_be_0);
  }
}

void Checker::checkCollisionWithRequireExportsInGeneratedCode(ast::Node* node, ast::Node* name) {
  if (program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) >= core::ModuleKind::ES2015) {
    return;
  }
  if (name == nullptr || (!needCollisionCheckForIdentifier(node, name, "require") &&
                          !needCollisionCheckForIdentifier(node, name, "exports"))) {
    return;
  }
  if (ast::isModuleDeclaration(node) && ast::getModuleInstanceState(node) != ast::ModuleInstanceState::Instantiated) {
    return;
  }
  ast::Node* parent = getDeclarationContainer(node);
  if (parent != nullptr && ast::isSourceFile(parent) && ast::isExternalOrCommonJSModule(parent->asSourceFile())) {
    std::string declName = scanner::declarationNameToString(name);
    errorSkippedOnNoEmit(name,
                         diagnostics::Duplicate_identifier_0_Compiler_reserves_name_1_in_top_level_scope_of_a_module,
                         {declName, declName});
  }
}

void Checker::checkCollisionWithGlobalObjectInGeneratedCode(ast::Node* node, ast::Node* name) {
  if (name == nullptr || ast::isClassLike(node) || !needCollisionCheckForIdentifier(node, name, "Object")) {
    return;
  }
  if (ast::isModuleDeclaration(node) && ast::getModuleInstanceState(node) != ast::ModuleInstanceState::Instantiated) {
    return;
  }
  ast::Node* parent = getDeclarationContainer(node);
  if (parent != nullptr && ast::isSourceFile(parent) && ast::isExternalOrCommonJSModule(parent->asSourceFile()) &&
      program_.getEmitModuleFormatOfFile(parent->asSourceFile()) == core::ModuleKind::CommonJS) {
    std::string declName = scanner::declarationNameToString(name);
    errorSkippedOnNoEmit(name,
                         diagnostics::Duplicate_identifier_0_Compiler_reserves_name_1_in_top_level_scope_of_a_module,
                         {declName, declName});
  }
}

void Checker::checkCollisionWithGlobalPromiseInGeneratedCode(ast::Node* node, ast::Node* name) {
  if (name == nullptr || languageVersion_ >= core::ScriptTarget::ES2017 ||
      !needCollisionCheckForIdentifier(node, name, "Promise")) {
    return;
  }
  // Uninstantiated modules shouldn't do this check
  if (ast::isModuleDeclaration(node) && ast::getModuleInstanceState(node) != ast::ModuleInstanceState::Instantiated) {
    return;
  }
  // In case of variable declaration, node.parent is variable statement so look at the variable statement's parent
  ast::Node* parent = getDeclarationContainer(node);
  if (ast::isSourceFile(parent) && ast::isExternalOrCommonJSModule(parent->asSourceFile()) &&
      core::hasFlag(parent->flags, ast::NodeFlags::HasAsyncFunctions)) {
    // If the declaration happens to be in external module, report error that Promise is a reserved identifier.
    std::string declName = scanner::declarationNameToString(name);
    errorSkippedOnNoEmit(
        name,
        diagnostics::
            Duplicate_identifier_0_Compiler_reserves_name_1_in_top_level_scope_of_a_module_containing_async_functions,
        {declName, declName});
  }
}

bool Checker::needCollisionCheckForIdentifier(ast::Node* node, ast::Node* identifier, std::string_view name) {
  if (identifier != nullptr && identifier->text() != name) {
    return false;
  }
  switch (node->kind) {
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
    case ast::Kind::MethodDeclaration:
    case ast::Kind::MethodSignature:
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
    case ast::Kind::PropertyAssignment:
      return false;
    default:
      break;
  }
  if (core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
    return false;
  }
  if (ast::isImportClause(node) || ast::isImportEqualsDeclaration(node) || ast::isImportSpecifier(node)) {
    if (ast::isTypeOnlyImportDeclaration(node)) {
      return false;
    }
  }
  ast::Node* root = ast::getRootDeclaration(node);
  if (root != nullptr && ast::isParameterDeclaration(root) && root->parent != nullptr &&
      ast::nodeIsMissing(root->parent->body())) {
    return false;
  }
  return true;
}

void Checker::setNodeLinksForPrivateIdentifierScope(ast::Node* node) {
  if (ast::Node* name = node->name(); name != nullptr && ast::isPrivateIdentifier(name)) {
    if (languageVersion_ < languageFeatureMinimumTarget.privateNamesAndClassStaticBlocks ||
        languageVersion_ < languageFeatureMinimumTarget.classAndClassElementDecorators ||
        !core::getUseDefineForClassFields(compilerOptions_)) {
      for (ast::Node* lexicalScope = ast::getEnclosingBlockScopeContainer(node); lexicalScope != nullptr;
           lexicalScope = ast::getEnclosingBlockScopeContainer(lexicalScope)) {
        nodeLinks_.get(lexicalScope)->flags |= NodeCheckFlags::ContainsClassWithPrivateIdentifiers;
      }
    }
  }
}

void Checker::recordPotentialCollisionWithWeakMapSetInGeneratedCode(ast::Node* node, ast::Node* name) {
  if (languageVersion_ <= core::ScriptTarget::ES2021 && (needCollisionCheckForIdentifier(node, name, "WeakMap") ||
                                                         needCollisionCheckForIdentifier(node, name, "WeakSet"))) {
    deferredDiagnosticCallbacks_.emplace_back([this, node] { checkWeakMapSetCollision(node); });
  }
}

void Checker::checkWeakMapSetCollision(ast::Node* node) {
  ast::Node* enclosingBlockScope = ast::getEnclosingBlockScopeContainer(node);
  const NodeLinks* scopeLinks = nodeLinks_.tryGet(enclosingBlockScope);
  if (scopeLinks != nullptr && core::hasFlag(scopeLinks->flags, NodeCheckFlags::ContainsClassWithPrivateIdentifiers)) {
    ast::Node* name = node->name();
    if (name != nullptr && ast::isIdentifier(name)) {
      errorSkippedOnNoEmit(node, diagnostics::Compiler_reserves_name_0_when_emitting_private_identifier_downlevel,
                           {std::string(name->text())});
    }
  }
}

void Checker::recordPotentialCollisionWithReflectInGeneratedCode(ast::Node* node, ast::Node* name) {
  if (name != nullptr && languageVersion_ <= core::ScriptTarget::ES2021 &&
      needCollisionCheckForIdentifier(node, name, "Reflect")) {
    deferredDiagnosticCallbacks_.emplace_back([this, node] { checkReflectCollision(node); });
  }
}

void Checker::checkReflectCollision(ast::Node* node) {
  bool hasCollision = false;
  if (ast::isClassExpression(node)) {
    // ClassExpression names don't contribute to their containers, but do matter for any of their block-scoped
    // members.
    for (ast::Node* member : node->members()) {
      const NodeLinks* memberLinks = nodeLinks_.tryGet(member);
      if (memberLinks != nullptr &&
          core::hasFlag(memberLinks->flags, NodeCheckFlags::ContainsSuperPropertyInStaticInitializer)) {
        hasCollision = true;
        break;
      }
    }
  } else if (ast::isFunctionExpression(node)) {
    // FunctionExpression names don't contribute to their containers, but do matter for their contents
    const NodeLinks* fnLinks = nodeLinks_.tryGet(node);
    if (fnLinks != nullptr && core::hasFlag(fnLinks->flags, NodeCheckFlags::ContainsSuperPropertyInStaticInitializer)) {
      hasCollision = true;
    }
  } else {
    ast::Node* container = ast::getEnclosingBlockScopeContainer(node);
    const NodeLinks* containerLinks = container != nullptr ? nodeLinks_.tryGet(container) : nullptr;
    if (containerLinks != nullptr &&
        core::hasFlag(containerLinks->flags, NodeCheckFlags::ContainsSuperPropertyInStaticInitializer)) {
      hasCollision = true;
    }
  }
  if (hasCollision) {
    ast::Node* name = node->name();
    if (name != nullptr && ast::isIdentifier(name)) {
      errorSkippedOnNoEmit(
          node,
          diagnostics::
              Duplicate_identifier_0_Compiler_reserves_name_1_when_emitting_super_references_in_static_initializers,
          {scanner::declarationNameToString(name), "Reflect"});
    }
  }
}

void Checker::checkClassNameCollisionWithObject(ast::Node* name) {
  if (name->text() == "Object" &&
      program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(name)) < core::ModuleKind::ES2015) {
    error(name, diagnostics::Class_name_cannot_be_Object_when_targeting_ES5_and_above_with_module_0,
          {core::toString(moduleKind_)});
  }
}

Type* Checker::checkTypeOfExpression(ast::Node* node) {
  checkExpression(node->expression());
  return typeofType_;
}

Type* Checker::checkNonNullAssertion(ast::Node* node) {
  if (core::hasFlag(node->flags, ast::NodeFlags::OptionalChain)) {
    return checkNonNullChain(node);
  }
  return getNonNullableType(checkExpression(node->expression()));
}

Type* Checker::checkNonNullChain(ast::Node* node) {
  Type* leftType = checkExpression(node->expression());
  Type* nonOptionalType = getOptionalExpressionType(leftType, node->expression());
  return propagateOptionalTypeMarker(getNonNullableType(nonOptionalType), node, nonOptionalType != leftType);
}

Type* Checker::checkMetaProperty(ast::Node* node) {
  checkGrammarMetaProperty(node);
  switch (node->asMetaProperty()->keywordToken) {
    case ast::Kind::NewKeyword:
      return checkNewTargetMetaProperty(node);
    case ast::Kind::ImportKeyword:
      if (ast::isImportPhaseMetaProperty(node)) {
        if (ast::isCallExpression(node->parent)) {
          TSPP_ASSERT(node->parent->expression() != node,
                      "Trying to get the type of a phase import meta-property in its call");
        }
        return errorType_;
      }
      return checkImportMetaProperty(node);
    default:
      core::fatal("Unhandled case in checkMetaProperty");
  }
}

Type* Checker::checkNewTargetMetaProperty(ast::Node* node) {
  ast::Node* container = ast::getNewTargetContainer(node);
  if (container == nullptr) {
    error(node,
          diagnostics::
              Meta_property_0_is_only_allowed_in_the_body_of_a_function_declaration_function_expression_or_constructor,
          {"new.target"});
    return errorType_;
  }
  if (ast::isConstructorDeclaration(container)) {
    return getTypeOfSymbol(getSymbolOfDeclaration(container->parent));
  }
  return getTypeOfSymbol(getSymbolOfDeclaration(container));
}

Type* Checker::checkImportMetaProperty(ast::Node* node) {
  if (core::ModuleKind::Node16 <= moduleKind_ && moduleKind_ <= core::ModuleKind::NodeNext) {
    const ast::SourceFileMetaData& sourceFileMetaData =
        program_.getSourceFileMetaData(ast::getSourceFileOfNode(node)->parseOptions.pathKey);
    if (sourceFileMetaData.impliedNodeFormat != core::ModuleKind::ESNext) {
      error(node,
            diagnostics::The_import_meta_meta_property_is_not_allowed_in_files_which_will_build_into_CommonJS_output);
    }
  } else if (moduleKind_ < core::ModuleKind::ES2020 && moduleKind_ != core::ModuleKind::System) {
    error(
        node,
        diagnostics::
            The_import_meta_meta_property_is_only_allowed_when_the_module_option_is_es2020_es2022_esnext_system_node16_node18_node20_or_nodenext);
  }
  ast::SourceFile* file = ast::getSourceFileOfNode(node);
  TSPP_ASSERT(core::hasFlag(file->flags, ast::NodeFlags::PossiblyContainsImportMeta),
              "Containing file is missing import meta node flag.");
  if (node->name()->text() == "meta") {
    return getGlobalTypeCached("ImportMeta", 0, true);
  }
  return errorType_;
}

Type* Checker::checkMetaPropertyKeyword(ast::Node* /*node*/) {
  // !!! This is effectively a helper for GetSymbolAtLocation and GetTypeAtLocation
  return errorType_;
}

Type* Checker::checkDeleteExpression(ast::Node* node) {
  checkExpression(node->expression());
  ast::Node* expr = ast::skipParentheses(node->expression());
  if (!ast::isAccessExpression(expr)) {
    error(expr, diagnostics::The_operand_of_a_delete_operator_must_be_a_property_reference);
    return booleanType_;
  }
  if (ast::isPropertyAccessExpression(expr) && ast::isPrivateIdentifier(expr->name())) {
    error(expr, diagnostics::The_operand_of_a_delete_operator_cannot_be_a_private_identifier);
  }
  if (ast::Symbol* symbol = getExportSymbolOfValueSymbolIfExported(getResolvedSymbolOrNil(expr)); symbol != nullptr) {
    if (isReadonlySymbol(symbol)) {
      error(expr, diagnostics::The_operand_of_a_delete_operator_cannot_be_a_read_only_property);
    } else {
      checkDeleteExpressionMustBeOptional(expr, symbol);
    }
  }
  return booleanType_;
}

void Checker::checkDeleteExpressionMustBeOptional(ast::Node* expr, ast::Symbol* symbol) {
  Type* t = getTypeOfSymbol(symbol);
  if (strictNullChecks_ && !core::hasFlag(t->flags, TypeFlags::AnyOrUnknown | TypeFlags::Never)) {
    bool isOptional = exactOptionalPropertyTypes_ ? core::hasFlag(symbol->flags(), ast::SymbolFlags::Optional)
                                                  : hasTypeFacts(t, TypeFacts::IsUndefined);
    if (!isOptional) {
      error(expr, diagnostics::The_operand_of_a_delete_operator_must_be_optional);
    }
  }
}

Type* Checker::checkVoidExpression(ast::Node* node) {
  checkNodeDeferred(node);
  return undefinedWideningType_;
}

Type* Checker::checkAwaitExpression(ast::Node* node) {
  checkGrammarAwaitOrAwaitUsing(node);
  Type* operandType = checkExpression(node->expression());
  Type* awaitedType = checkAwaitedType(
      operandType, true /*withAlias*/, node,
      &diagnostics::Type_of_await_operand_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member);
  if (awaitedType == operandType && !isErrorType(awaitedType) &&
      !core::hasFlag(operandType->flags, TypeFlags::AnyOrUnknown)) {
    addErrorOrSuggestion(false,
                         newDiagnosticForNode(node, diagnostics::X_await_has_no_effect_on_the_type_of_this_expression));
  }
  return awaitedType;
}

Type* Checker::checkPrefixUnaryExpression(ast::Node* node) {
  ast::PrefixUnaryExpression* expr = node->asPrefixUnaryExpression();
  Type* operandType = checkExpression(expr->operand);
  if (operandType == silentNeverType_) {
    return silentNeverType_;
  }
  switch (expr->operand->kind) {
    case ast::Kind::NumericLiteral:
      if (expr->operator_ == ast::Kind::MinusToken) {
        return getFreshTypeOfLiteralType(
            getNumberLiteralType(jsnum::Number(-jsnum::fromString(expr->operand->text()).value)));
      }
      if (expr->operator_ == ast::Kind::PlusToken) {
        return getFreshTypeOfLiteralType(getNumberLiteralType(jsnum::fromString(expr->operand->text())));
      }
      break;
    case ast::Kind::BigIntLiteral:
      if (expr->operator_ == ast::Kind::MinusToken) {
        jsnum::PseudoBigInt bi =
            jsnum::newPseudoBigInt(jsnum::parsePseudoBigInt(expr->operand->text()), true /*negative*/);
        return getFreshTypeOfLiteralType(getBigIntLiteralType(BigIntValue{bi.negative, bi.base10Value}));
      }
      break;
    default:
      break;
  }
  switch (expr->operator_) {
    case ast::Kind::PlusToken:
    case ast::Kind::MinusToken:
    case ast::Kind::TildeToken:
      checkNonNullType(operandType, expr->operand);
      if (maybeTypeOfKindConsideringBaseConstraint(operandType, TypeFlags::ESSymbolLike)) {
        error(expr->operand, diagnostics::The_0_operator_cannot_be_applied_to_type_symbol,
              {std::string(scanner::tokenToString(expr->operator_))});
      }
      if (expr->operator_ == ast::Kind::PlusToken) {
        if (maybeTypeOfKindConsideringBaseConstraint(operandType, TypeFlags::BigIntLike)) {
          error(expr->operand, diagnostics::Operator_0_cannot_be_applied_to_type_1,
                {std::string(scanner::tokenToString(expr->operator_)),
                 typeToString(getBaseTypeOfLiteralType(operandType))});
        }
        return numberType_;
      }
      return getUnaryResultType(operandType);
    case ast::Kind::ExclamationToken: {
      checkTruthinessOfType(operandType, expr->operand);
      TypeFacts facts = getTypeFacts(operandType, TypeFacts::Truthy | TypeFacts::Falsy);
      if (facts == TypeFacts::Truthy) {
        return falseType_;
      }
      if (facts == TypeFacts::Falsy) {
        return trueType_;
      }
      return booleanType_;
    }
    case ast::Kind::PlusPlusToken:
    case ast::Kind::MinusMinusToken: {
      bool ok = checkArithmeticOperandType(
          expr->operand, checkNonNullType(operandType, expr->operand),
          diagnostics::An_arithmetic_operand_must_be_of_type_any_number_bigint_or_an_enum_type, false);
      if (ok) {
        checkReferenceExpression(
            expr->operand,
            diagnostics::The_operand_of_an_increment_or_decrement_operator_must_be_a_variable_or_a_property_access,
            diagnostics::The_operand_of_an_increment_or_decrement_operator_may_not_be_an_optional_property_access);
      }
      return getUnaryResultType(operandType);
    }
    default:
      return errorType_;
  }
}

Type* Checker::checkPostfixUnaryExpression(ast::Node* node) {
  ast::PostfixUnaryExpression* expr = node->asPostfixUnaryExpression();
  Type* operandType = checkExpression(expr->operand);
  if (operandType == silentNeverType_) {
    return silentNeverType_;
  }
  bool ok = checkArithmeticOperandType(
      expr->operand, checkNonNullType(operandType, expr->operand),
      diagnostics::An_arithmetic_operand_must_be_of_type_any_number_bigint_or_an_enum_type, false);
  if (ok) {
    checkReferenceExpression(
        expr->operand,
        diagnostics::The_operand_of_an_increment_or_decrement_operator_must_be_a_variable_or_a_property_access,
        diagnostics::The_operand_of_an_increment_or_decrement_operator_may_not_be_an_optional_property_access);
  }
  return getUnaryResultType(operandType);
}

Type* Checker::getUnaryResultType(Type* operandType) {
  if (maybeTypeOfKind(operandType, TypeFlags::BigIntLike)) {
    if (isTypeAssignableToKind(operandType, TypeFlags::AnyOrUnknown) ||
        maybeTypeOfKind(operandType, TypeFlags::NumberLike)) {
      return numberOrBigIntType_;
    }
    return bigintType_;
  }
  return numberType_;
}

Type* Checker::checkConditionalExpression(ast::Node* node, CheckMode checkMode) {
  ast::ConditionalExpression* cond = node->asConditionalExpression();
  Type* t = checkTruthinessExpression(cond->condition, checkMode);
  checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType(cond->condition, t, cond->whenTrue);
  Type* type1 = checkExpressionEx(cond->whenTrue, checkMode);
  Type* type2 = checkExpressionEx(cond->whenFalse, checkMode);
  std::array<Type*, 2> types = {type1, type2};
  return getUnionTypeEx(types, UnionReduction::Subtype, nullptr, nullptr);
}

Type* Checker::checkTruthinessExpression(ast::Node* node, CheckMode checkMode) {
  return checkTruthinessOfType(checkExpressionEx(node, checkMode), node);
}

Type* Checker::checkExpressionWithTypeArguments(ast::Node* node) {
  checkGrammarExpressionWithTypeArguments(node);
  checkSourceElements(node->typeArguments());
  if (ast::isExpressionWithTypeArguments(node)) {
    ast::Node* parent = ast::walkUpParenthesizedExpressions(node->parent);
    if (parent != nullptr && ast::isBinaryExpression(parent) &&
        parent->asBinaryExpression()->operatorToken->kind == ast::Kind::InstanceOfKeyword &&
        ast::isNodeDescendantOf(node, parent->asBinaryExpression()->right)) {
      error(node, diagnostics::The_right_hand_side_of_an_instanceof_expression_must_not_be_an_instantiation_expression);
    }
  }
  Type* exprType = nullptr;
  if (ast::isExpressionWithTypeArguments(node)) {
    exprType = checkExpression(node->expression());
  } else {
    ast::Node* exprName = node->asTypeQueryNode()->exprName;
    if (ast::isThisIdentifier(exprName)) {
      exprType = checkThisExpression(exprName);
    } else {
      exprType = checkExpression(exprName);
    }
  }
  return getInstantiationExpressionType(exprType, node);
}

Type* Checker::getInstantiationExpressionType(Type* exprType, ast::Node* node) {
  ast::NodeList* typeArguments = node->typeArgumentList();
  if (exprType == silentNeverType_ || isErrorType(exprType) || typeArguments == nullptr) {
    return exprType;
  }
  DiscriminatedContextualTypeKey key{node, exprType->id};
  if (Type* found = interns_->instantiationExpressionTypes_.find(key); found != nullptr) {
    return found;
  }
  bool hasSomeApplicableSignature = false;
  Type* nonApplicableType = nullptr;
  auto getInstantiatedSignatures = [&](std::span<Signature* const> signatures) -> std::vector<Signature*> {
    std::vector<Signature*> result;
    for (Signature* sig : signatures) {
      if (!signatureTypeParameters(sig).empty() && hasCorrectTypeArgumentArity(sig, typeArguments->nodes)) {
        std::optional<std::vector<Type*>> typeArgumentTypes =
            checkTypeArguments(sig, typeArguments->nodes, true /*reportErrors*/, nullptr);
        if (typeArgumentTypes.has_value()) {
          result.push_back(getSignatureInstantiation(sig, *typeArgumentTypes, ast::isInJSFile(sig->declaration), {}));
        } else {
          result.push_back(sig);
        }
      }
    }
    return result;
  };
  std::function<Type*(Type*)> getInstantiatedType = [&](Type* t) -> Type* {
    bool hasSignatures = false;
    bool hasApplicableSignature = false;
    std::function<Type*(Type*)> getInstantiatedTypePart = [&](Type* part) -> Type* {
      if (core::hasFlag(part->flags, TypeFlags::Object)) {
        StructuredType* resolved = resolveStructuredTypeMembers(part);
        auto resolvedCallSigs = structuredCallSignatures(resolved);
        auto resolvedConstructSigs = structuredConstructSignatures(resolved);
        std::vector<Signature*> callSignatures = getInstantiatedSignatures(resolvedCallSigs);
        std::vector<Signature*> constructSignatures = getInstantiatedSignatures(resolvedConstructSigs);
        hasSignatures = hasSignatures || !resolvedCallSigs.empty() || !resolvedConstructSigs.empty();
        hasApplicableSignature = hasApplicableSignature || !callSignatures.empty() || !constructSignatures.empty();
        if (!std::ranges::equal(callSignatures, resolvedCallSigs) ||
            !std::ranges::equal(constructSignatures, resolvedConstructSigs)) {
          ast::Symbol* symbol = newSymbol(ast::SymbolFlags::None, ast::internalSymbolNameInstantiationExpression);
          TSPP_ASSERT(part->symbol != nullptr, "Instantiation expression source type must have a symbol");
          symbol->setDeclarations(arena_, part->symbol->declarations());
          Type* result = newObjectType(ObjectFlags::Anonymous | ObjectFlags::InstantiationExpressionType, symbol);
          setStructuredTypeMembers(result, structuredGetMembers(resolved), callSignatures, constructSignatures,
                                   structuredIndexInfos(resolved));
          result->asInstantiationExpressionType()->node = node;
          return result;
        }
      } else if (core::hasFlag(part->flags, TypeFlags::InstantiableNonPrimitive)) {
        Type* constraint = getBaseConstraintOfType(part);
        if (constraint != nullptr) {
          Type* instantiated = getInstantiatedTypePart(constraint);
          if (instantiated != constraint) {
            return instantiated;
          }
        }
      } else if (core::hasFlag(part->flags, TypeFlags::Union)) {
        return mapType(part, getInstantiatedType);
      } else if (core::hasFlag(part->flags, TypeFlags::Intersection)) {
        std::vector<Type*> members;
        bool changed = false;
        for (Type* m : part->types()) {
          Type* mapped = getInstantiatedTypePart(m);
          changed = changed || mapped != m;
          members.push_back(mapped);
        }
        return changed ? getIntersectionType(members) : getIntersectionType(part->types());
      }
      return part;
    };
    Type* result = getInstantiatedTypePart(t);
    hasSomeApplicableSignature = hasSomeApplicableSignature || hasApplicableSignature;
    if (hasSignatures && !hasApplicableSignature) {
      if (nonApplicableType == nullptr) {
        nonApplicableType = t;
      }
    }
    return result;
  };
  Type* result = getInstantiatedType(exprType);
  result = interns_->instantiationExpressionTypes_.insert(key, result);
  Type* errorType = hasSomeApplicableSignature ? nonApplicableType : exprType;
  if (errorType != nullptr) {
    ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
    core::TextRange loc(scanner::skipTrivia(sourceFile->text, typeArguments->pos()), typeArguments->end());
    addDiagnostic(ast::newDiagnostic(
        sourceFile, loc, diagnostics::Type_0_has_no_signatures_for_which_the_type_argument_list_is_applicable,
        {typeToString(errorType)}));
  }
  return result;
}

Type* Checker::checkSatisfiesExpression(ast::Node* node) {
  ast::Node* typeNode = node->type();
  checkSourceElement(typeNode);
  Type* exprType = checkExpression(node->expression());
  Type* targetType = getTypeFromTypeNode(typeNode);
  if (isErrorType(targetType)) {
    return targetType;
  }
  checkTypeAssignableToAndOptionallyElaborate(exprType, targetType, node, node->expression(),
                                              &diagnostics::Type_0_does_not_satisfy_the_expected_type_1, nullptr);
  return exprType;
}

Type* Checker::getContextualThisParameterType(ast::Node* fn) {
  if (ast::isArrowFunction(fn)) {
    return nullptr;
  }
  if (isContextSensitiveFunctionOrObjectLiteralMethod(fn)) {
    Signature* contextualSignature = getContextualSignature(fn);
    if (contextualSignature != nullptr) {
      if (ast::Symbol* thisParameter = signatureThisParameter(contextualSignature); thisParameter != nullptr) {
        return getTypeOfSymbol(thisParameter);
      }
    }
  }
  bool inJs = ast::isInJSFile(fn);
  if (noImplicitThis_ || inJs) {
    ast::Node* containingLiteral = getContainingObjectLiteral(fn);
    if (containingLiteral != nullptr) {
      // We have an object literal method. Check if the containing object literal has a contextual type
      // that includes a ThisType<T>. If so, T is the contextual type for 'this'. We continue looking in
      // any directly enclosing object literals.
      Type* contextualType = getApparentTypeOfContextualType(containingLiteral, ContextFlags::None);
      Type* thisType = getThisTypeOfObjectLiteralFromContextualType(containingLiteral, contextualType);
      if (thisType != nullptr) {
        return instantiateType(thisType, getMapperFromContext(getInferenceContext(containingLiteral)));
      }
      // There was no contextual ThisType<T> for the containing object literal, so the contextual type
      // for 'this' is the non-null form of the contextual type for the containing object literal or
      // the type of the object literal itself.
      if (contextualType != nullptr) {
        thisType = getNonNullableType(contextualType);
      } else {
        thisType = checkExpressionCached(containingLiteral);
      }
      return getWidenedType(thisType);
    }
    // In an assignment of the form 'obj.xxx = function(...)' or 'obj[xxx] = function(...)', the
    // contextual type for 'this' is 'obj'.
    ast::Node* parent = ast::walkUpParenthesizedExpressions(fn->parent);
    if (ast::isAssignmentExpression(parent, false)) {
      ast::Node* target = parent->asBinaryExpression()->left;
      if (ast::isAccessExpression(target)) {
        ast::Node* expression = target->expression();
        // Don't contextually type `this` as `exports` in `exports.Point = function(x, y) { this.x = x; this.y = y; }`
        if (inJs && ast::isIdentifier(expression)) {
          ast::SourceFile* sourceFile = ast::getSourceFileOfNode(parent);
          if (sourceFile->commonJSModuleIndicator != nullptr &&
              core::hasFlag(getResolvedSymbol(expression)->flags(), ast::SymbolFlags::ModuleExports)) {
            return nullptr;
          }
        }
        return getWidenedType(checkExpressionCached(expression));
      }
    }
  }
  return nullptr;
}

Type* Checker::checkThisExpression(ast::Node* node) {
  // Stop at the first arrow function so that we can
  // tell whether 'this' needs to be captured.
  ast::Node* container =
      ast::getThisContainer(node, true /*includeArrowFunctions*/, true /*includeClassComputedPropertyName*/);
  bool capturedByArrowFunction = false;
  bool thisInComputedPropertyName = false;
  if (ast::isConstructorDeclaration(container)) {
    checkThisBeforeSuper(
        node, container,
        diagnostics::X_super_must_be_called_before_accessing_this_in_the_constructor_of_a_derived_class);
  }
  for (;;) {
    // Now skip arrow functions to get the "real" owner of 'this'.
    if (ast::isArrowFunction(container)) {
      container = ast::getThisContainer(container, false /*includeArrowFunctions*/, !thisInComputedPropertyName);
      capturedByArrowFunction = true;
    }
    if (ast::isComputedPropertyName(container)) {
      container =
          ast::getThisContainer(container, !capturedByArrowFunction, false /*includeClassComputedPropertyName*/);
      thisInComputedPropertyName = true;
      continue;
    }
    break;
  }
  checkThisInStaticClassFieldInitializerInDecoratedClass(node, container);
  if (thisInComputedPropertyName) {
    error(node, diagnostics::X_this_cannot_be_referenced_in_a_computed_property_name);
  } else {
    switch (container->kind) {
      case ast::Kind::ModuleDeclaration:
        error(node, diagnostics::X_this_cannot_be_referenced_in_a_module_or_namespace_body);
        // do not return here so in case if lexical this is captured - it will be reflected in flags on NodeLinks
        break;
      case ast::Kind::EnumDeclaration:
        error(node, diagnostics::X_this_cannot_be_referenced_in_current_location);
        // do not return here so in case if lexical this is captured - it will be reflected in flags on NodeLinks
        break;
      default:
        break;
    }
  }
  Type* t = tryGetThisTypeAtEx(node, true /*includeGlobalThis*/, container);
  if (noImplicitThis_) {
    Type* globalThisType = getTypeOfSymbol(globalThisSymbol_);
    if (t == globalThisType && capturedByArrowFunction) {
      error(node, diagnostics::The_containing_arrow_function_captures_the_global_value_of_this);
    } else if (t == nullptr) {
      // With noImplicitThis, functions may not reference 'this' if it has type 'any'
      ast::DiagnosticPtr diag =
          error(node, diagnostics::X_this_implicitly_has_type_any_because_it_does_not_have_a_type_annotation);
      if (!ast::isSourceFile(container)) {
        Type* outsideThis = tryGetThisTypeAt(container);
        if (outsideThis != nullptr && outsideThis != globalThisType) {
          diag->addRelatedInfo(
              newDiagnosticForNode(container, diagnostics::An_outer_value_of_this_is_shadowed_by_this_container, {}));
        }
      }
    }
  }
  if (t == nullptr) {
    return anyType_;
  }
  return t;
}

Type* Checker::tryGetThisTypeAt(ast::Node* node) {
  return tryGetThisTypeAtEx(node, true /*includeGlobalThis*/, nullptr /*container*/);
}

Type* Checker::tryGetThisTypeAtEx(ast::Node* node, bool includeGlobalThis, ast::Node* container) {
  if (container == nullptr) {
    container =
        ast::getThisContainer(node, false /*includeArrowFunctions*/, false /*includeClassComputedPropertyName*/);
  }
  if (ast::isFunctionLike(container) &&
      (!isInParameterInitializerBeforeContainingFunction(node) || ast::getThisParameter(container) != nullptr)) {
    Signature* sig = getSignatureOfFullSignatureType(container);
    if (sig == nullptr) {
      sig = getSignatureFromDeclaration(container);
    }
    Type* thisType = getThisTypeOfSignature(sig);
    // Note: a parameter initializer should refer to class-this unless function-this is explicitly annotated.
    // If this is a function in a JS file, it might be a class method.
    if (thisType == nullptr) {
      thisType = getContextualThisParameterType(container);
    }
    if (thisType != nullptr) {
      return getFlowTypeOfReference(node, thisType);
    }
  }
  if (container->parent != nullptr && ast::isClassLike(container->parent)) {
    ast::Symbol* symbol = getSymbolOfDeclaration(container->parent);
    Type* t = ast::isStatic(container) ? getTypeOfSymbol(symbol)
                                       : interfaceThisType(getDeclaredTypeOfSymbol(symbol)->asInterfaceType());
    return getFlowTypeOfReference(node, t);
  }
  if (ast::isSourceFile(container)) {
    // look up in the source file's locals or exports
    if (container->asSourceFile()->externalModuleIndicator != nullptr) {
      // TODO: Maybe issue a better error than 'object is possibly undefined'
      return undefinedType_;
    }
    if (includeGlobalThis) {
      return getTypeOfSymbol(globalThisSymbol_);
    }
  }
  return nullptr;
}

bool Checker::isInParameterInitializerBeforeContainingFunction(ast::Node* node) {
  bool inBindingInitializer = false;
  while (node->parent != nullptr && !ast::isFunctionLike(node->parent)) {
    if (ast::isParameterDeclaration(node->parent)) {
      if (inBindingInitializer || node->parent->initializer() == node) {
        return true;
      }
    }
    if (ast::isBindingElement(node->parent) && node->parent->initializer() == node) {
      inBindingInitializer = true;
    }
    node = node->parent;
  }
  return false;
}

void Checker::checkThisInStaticClassFieldInitializerInDecoratedClass(ast::Node* thisExpression, ast::Node* container) {
  if (ast::isPropertyDeclaration(container) && ast::hasStaticModifier(container) && legacyDecorators_) {
    ast::Node* initializer = container->initializer();
    if (initializer != nullptr && initializer->loc.containsInclusive(thisExpression->pos()) &&
        ast::hasSyntacticModifier(container->parent, ast::ModifierFlags::Decorator)) {
      error(thisExpression, diagnostics::Cannot_use_this_in_a_static_property_initializer_of_a_decorated_class);
    }
  }
}

void Checker::checkThisBeforeSuper(ast::Node* node, ast::Node* container,
                                   const diagnostics::Message& diagnosticMessage) {
  ast::Node* containingClassDecl = container->parent;
  ast::Node* baseTypeNode = ast::getClassExtendsHeritageElement(containingClassDecl);
  // If a containing class does not have extends clause or the class extends null
  // skip checking whether super statement is called before "this" accessing.
  if (baseTypeNode != nullptr && !classDeclarationExtendsNull(containingClassDecl)) {
    if (node->flowNodeData() != nullptr && !isPostSuperFlowNode(node->flowNodeData()->flowNode, false)) {
      error(node, diagnosticMessage);
    }
  }
}

// Check if the given class-declaration extends null then return true.
// Otherwise, return false
bool Checker::classDeclarationExtendsNull(ast::Node* classDecl) {
  ast::Symbol* classSymbol = getSymbolOfDeclaration(classDecl);
  Type* classInstanceType = getDeclaredTypeOfSymbol(classSymbol);
  Type* baseConstructorType = getBaseConstructorTypeOfClass(classInstanceType);
  return baseConstructorType == nullWideningType_;
}

Type* Checker::checkAssertion(ast::Node* node, CheckMode checkMode) {
  if (node->kind == ast::Kind::TypeAssertionExpression) {
    ast::SourceFile* file = ast::getSourceFileOfNode(node);
    if (file != nullptr && file->fileName().extensionIsOneOf(std::array{tspath::extensionMts, tspath::extensionCts})) {
      grammarErrorOnNode(
          node,
          diagnostics::This_syntax_is_reserved_in_files_with_the_mts_or_cts_extension_Use_an_as_expression_instead);
    }
    if (shouldCheckErasableSyntax(node)) {
      ast::SourceFile* sf = ast::getSourceFileOfNode(node);
      core::TextRange loc{scanner::skipTrivia(sf->text, node->pos()), node->expression()->pos()};
      addDiagnostic(std::make_shared<ast::Diagnostic>(
          sf, loc, diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled,
          std::vector<std::string>{}));
    }
  }
  ast::Node* typeNode = node->type();
  Type* exprType = checkExpressionEx(node->expression(), checkMode);
  checkSourceElement(typeNode);
  if (ast::isConstTypeReference(typeNode)) {
    if (!isValidConstAssertionArgument(node->expression())) {
      error(
          node->expression(),
          diagnostics::
              A_const_assertion_can_only_be_applied_to_references_to_enum_members_or_string_number_boolean_array_or_object_literals);
    }
    return getRegularTypeOfLiteralType(exprType);
  }
  AssertionLinks* links = assertionLinks_.get(node);
  // An importer can check an export's expression concurrently with its own file.
  // The deferred check can read either task's result while the other is publishing.
  storeField(links->exprType, exprType);
  checkNodeDeferred(node);
  return getTypeFromTypeNode(typeNode);
}

void Checker::checkAssertionDeferred(ast::Node* node) {
  ast::Node* typeNode = node->type();
  const AssertionLinks* links = assertionLinks_.tryGet(node);
  Type* exprType =
      getRegularTypeOfObjectLiteral(getBaseTypeOfLiteralType(links != nullptr ? loadField(links->exprType) : nullptr));
  Type* targetType = getTypeFromTypeNode(typeNode);
  if (!isErrorType(targetType)) {
    Type* widenedType = getWidenedType(exprType);
    if (!isTypeComparableTo(targetType, widenedType)) {
      ast::Node* errNode = core::hasFlag(typeNode->flags, ast::NodeFlags::Reparsed) ? typeNode : node;
      checkTypeComparableTo(
          exprType, targetType, errNode,
          &diagnostics::
              Conversion_of_type_0_to_type_1_may_be_a_mistake_because_neither_type_sufficiently_overlaps_with_the_other_If_this_was_intentional_convert_the_expression_to_unknown_first);
    }
  }
}

bool Checker::isValidConstAssertionArgument(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::StringLiteral:
    case ast::Kind::NoSubstitutionTemplateLiteral:
    case ast::Kind::NumericLiteral:
    case ast::Kind::BigIntLiteral:
    case ast::Kind::TrueKeyword:
    case ast::Kind::FalseKeyword:
    case ast::Kind::ArrayLiteralExpression:
    case ast::Kind::ObjectLiteralExpression:
    case ast::Kind::TemplateExpression:
      return true;
    case ast::Kind::ParenthesizedExpression:
      return isValidConstAssertionArgument(node->expression());
    case ast::Kind::PrefixUnaryExpression: {
      ast::Kind op = node->asPrefixUnaryExpression()->operator_;
      ast::Node* arg = node->asPrefixUnaryExpression()->operand;
      return (op == ast::Kind::MinusToken &&
              (arg->kind == ast::Kind::NumericLiteral || arg->kind == ast::Kind::BigIntLiteral)) ||
             (op == ast::Kind::PlusToken && arg->kind == ast::Kind::NumericLiteral);
    }
    case ast::Kind::PropertyAccessExpression:
    case ast::Kind::ElementAccessExpression: {
      ast::Node* expr = ast::skipParentheses(node->expression());
      ast::Symbol* symbol = nullptr;
      if (ast::isEntityNameExpression(expr)) {
        symbol = resolveEntityName(expr, ast::SymbolFlags::Value, true /*ignoreErrors*/, false, nullptr);
      }
      return symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::Enum);
    }
    default:
      return false;
  }
}

Type* Checker::checkSpreadExpression(ast::Node* node, CheckMode checkMode) {
  Type* arrayOrIterableType = checkExpressionEx(node->expression(), checkMode);
  return checkIteratedTypeOrElementType(IterationUse::Spread, arrayOrIterableType, undefinedType_, node->expression());
}

Type* Checker::checkYieldExpression(ast::Node* node) {
  checkGrammarYieldExpression(node);
  // Always check the operand so its identifiers are resolved even when the yield is
  // outside a generator, keeping diagnostics stable regardless of traversal order.
  Type* yieldExpressionType =
      node->expression() != nullptr ? checkExpression(node->expression()) : undefinedWideningType_;
  ast::Node* fn = ast::getContainingFunction(node);
  if (fn == nullptr) {
    return anyType_;
  }
  ast::FunctionFlags functionFlags = ast::getFunctionFlags(fn);
  if (!core::hasFlag(functionFlags, ast::FunctionFlags::Generator)) {
    // If the user's code is syntactically correct, the func should always have a star. After all, we are in a yield
    // context.
    return anyType_;
  }
  bool isAsync = core::hasFlag(functionFlags, ast::FunctionFlags::Async);
  if (node->asYieldExpression()->asteriskToken != nullptr) {
    // Async generator functions prior to ES2018 require the __await, __asyncDelegator,
    // and __asyncValues helpers
    if (isAsync && languageVersion_ < languageFeatureMinimumTarget.asyncGenerators) {
      checkExternalEmitHelpers(node, ExternalEmitHelpers::AsyncDelegatorIncludes);
    }
  }
  // There is no point in doing an assignability check if the function
  // has no explicit return type because the return type is directly computed
  // from the yield expressions.
  Type* returnType = getReturnTypeFromAnnotation(fn);
  if (returnType != nullptr && core::hasFlag(returnType->flags, TypeFlags::Union)) {
    returnType = filterType(returnType, [&](Type* t) {
      return checkGeneratorInstantiationAssignabilityToReturnType(t, functionFlags, nullptr /*errorNode*/);
    });
  }
  IterationTypes iterationTypes;
  if (returnType != nullptr) {
    iterationTypes = getIterationTypesOfGeneratorFunctionReturnType(returnType, isAsync);
  }
  Type* signatureYieldType = iterationTypes.yieldType != nullptr ? iterationTypes.yieldType : anyType_;
  Type* signatureNextType = iterationTypes.nextType != nullptr ? iterationTypes.nextType : anyType_;
  Type* yieldedType = getYieldedTypeOfYieldExpression(node, yieldExpressionType, signatureNextType, isAsync);
  if (returnType != nullptr && yieldedType != nullptr) {
    checkTypeAssignableToAndOptionallyElaborate(yieldedType, signatureYieldType,
                                                node->expression() != nullptr ? node->expression() : node,
                                                node->expression(), nullptr, nullptr);
  }
  if (node->asYieldExpression()->asteriskToken != nullptr) {
    IterationUse use = isAsync ? IterationUse::AsyncYieldStar : IterationUse::YieldStar;
    Type* t = getIterationTypeOfIterable(use, IterationTypeKind::Return, yieldExpressionType, node->expression());
    return t != nullptr ? t : anyType_;
  }
  if (returnType != nullptr) {
    Type* t = getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Next, returnType, isAsync);
    return t != nullptr ? t : anyType_;
  }
  Type* t = getContextualIterationType(IterationTypeKind::Next, fn);
  if (t == nullptr) {
    t = anyType_;
    if (noImplicitAny_ && !expressionResultIsUnused(node)) {
      Type* contextualType = getContextualType(node, ContextFlags::None);
      if (contextualType == nullptr || isTypeAny(contextualType)) {
        error(
            node,
            diagnostics::
                X_yield_expression_implicitly_results_in_an_any_type_because_its_containing_generator_lacks_a_return_type_annotation);
      }
    }
  }
  return t;
}

Type* Checker::getYieldedTypeOfYieldExpression(ast::Node* node, Type* expressionType, Type* sentType, bool isAsync) {
  ast::Node* errorNode = node->expression() != nullptr ? node->expression() : node;
  bool isYieldStar = node->asYieldExpression()->asteriskToken != nullptr;
  // A `yield*` expression effectively yields everything that its operand yields
  Type* yieldedType = expressionType;
  if (isYieldStar) {
    yieldedType = checkIteratedTypeOrElementType(isAsync ? IterationUse::AsyncYieldStar : IterationUse::YieldStar,
                                                 expressionType, sentType, errorNode);
  }
  if (!isAsync) {
    return yieldedType;
  }
  return getAwaitedTypeEx(
      yieldedType, errorNode,
      isYieldStar
          ? &diagnostics::
                Type_of_iterated_elements_of_a_yield_Asterisk_operand_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member
          : &diagnostics::
                Type_of_yield_operand_in_an_async_generator_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member,
      {});
}

Type* Checker::checkSyntheticExpression(ast::Node* node) {
  Type* t = static_cast<Type*>(node->asSyntheticExpression()->type);
  if (node->asSyntheticExpression()->isSpread) {
    return getIndexedAccessType(t, numberType_);
  }
  return t;
}

Type* Checker::checkIdentifier(ast::Node* node, CheckMode checkMode) {
  if (ast::isThisInTypeQuery(node)) {
    return checkThisExpression(node);
  }
  ast::Symbol* symbol = getResolvedSymbol(node);
  if (symbol == unknownSymbol_) {
    return errorType_;
  }
  if (symbol == argumentsSymbol_) {
    if (isInPropertyInitializerOrClassStaticBlock(node, true /*ignoreArrowFunctions*/)) {
      error(
          node,
          diagnostics::X_arguments_cannot_be_referenced_in_property_initializers_or_class_static_initialization_blocks);
      return errorType_;
    }
    return getTypeOfSymbol(symbol);
  }
  if (shouldMarkIdentifierAliasReferenced(node)) {
    markLinkedReferences(node, ReferenceHint::Identifier, nullptr /*propSymbol*/, nullptr /*parentType*/);
  }
  ast::Symbol* localOrExportSymbol = getExportSymbolOfValueSymbolIfExported(symbol);
  ast::Symbol* targetSymbol = resolveAliasWithDeprecationCheck(localOrExportSymbol, node);
  if (!targetSymbol->declarations().empty() && isDeprecatedSymbol(targetSymbol) &&
      isUncalledFunctionReference(node, targetSymbol)) {
    addDeprecatedSuggestion(node, targetSymbol->declarations(), node->text());
  }
  ast::Node* declaration = localOrExportSymbol->valueDeclaration();
  ast::Node* immediateDeclaration = declaration;
  // If the identifier is declared in a binding pattern for which we're currently computing the implied type and the
  // reference occurs with the same binding pattern, return the non-inferrable any type. This for example occurs in
  // 'const [a, b = a + 1] = [2]' when we're computing the contextual type for the array literal '[2]'.
  if (declaration != nullptr && declaration->kind == ast::Kind::BindingElement &&
      std::ranges::find(contextualBindingPatterns_, declaration->parent) != contextualBindingPatterns_.end() &&
      ast::findAncestor(node, [&](ast::Node* parent) { return parent == declaration->parent; }) != nullptr) {
    return nonInferrableAnyType_;
  }
  Type* t = getNarrowedTypeOfSymbol(localOrExportSymbol, node);
  AssignmentKind assignmentKind = getAssignmentTargetKind(node);
  if (assignmentKind != AssignmentKind::None) {
    if (!core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Variable) &&
        !(ast::isInJSFile(node) && core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::ValueModule))) {
      const diagnostics::Message* assignmentError = nullptr;
      if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Enum)) {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_an_enum;
      } else if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Class)) {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_a_class;
      } else if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Module)) {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_a_namespace;
      } else if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Function)) {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_a_function;
      } else if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Alias)) {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_an_import;
      } else {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_not_a_variable;
      }
      error(node, *assignmentError, {symbolToString(symbol)});
      return errorType_;
    }
    if (isReadonlySymbol(localOrExportSymbol)) {
      if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Variable)) {
        error(node, diagnostics::Cannot_assign_to_0_because_it_is_a_constant, {symbolToString(symbol)});
      } else {
        error(node, diagnostics::Cannot_assign_to_0_because_it_is_a_read_only_property, {symbolToString(symbol)});
      }
      return errorType_;
    }
  }
  bool isAlias = core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Alias);
  if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Variable)) {
    if (assignmentKind == AssignmentKind::Definite) {
      if (isInCompoundLikeAssignment(node)) {
        return getBaseTypeOfLiteralType(t);
      }
      return t;
    }
  } else if (isAlias) {
    declaration = getDeclarationOfAliasSymbol(symbol);
  } else {
    return t;
  }
  if (declaration == nullptr) {
    return t;
  }
  t = getNarrowableTypeForReference(t, node, checkMode);
  ast::Node* rootDecl = ast::getRootDeclaration(declaration);
  bool isParameter = rootDecl != nullptr && rootDecl->kind == ast::Kind::Parameter;
  ast::Node* declarationContainer = getControlFlowContainer(declaration);
  ast::Node* flowContainer = getControlFlowContainer(node);
  bool isOuterVariable = flowContainer != declarationContainer;
  bool isSpreadDestructuringAssignmentTarget = node->parent != nullptr && node->parent->parent != nullptr &&
                                               ast::isSpreadAssignment(node->parent) &&
                                               isDestructuringAssignmentTarget(node->parent->parent);
  bool isModuleExports = core::hasFlag(symbol->flags(), ast::SymbolFlags::ModuleExports);
  bool typeIsAutomatic = t == autoType_ || t == autoArrayType_;
  bool isAutomaticTypeInNonNull =
      typeIsAutomatic && node->parent != nullptr && node->parent->kind == ast::Kind::NonNullExpression;

  // When the control flow originates in a function expression, arrow function, method, or accessor, and
  // we are referencing a closed-over const variable or parameter or mutable local variable past its last
  // assignment, we extend the origin of the control flow analysis to include the immediately enclosing
  // control flow container.
  while (
      flowContainer != declarationContainer &&
      (ast::isFunctionExpressionOrArrowFunction(flowContainer) ||
       ast::isObjectLiteralOrClassExpressionMethodOrAccessor(flowContainer)) &&
      ((isConstantVariable(localOrExportSymbol) && t != autoArrayType_) ||
       (isParameterOrMutableLocalVariable(localOrExportSymbol) && isPastLastAssignment(localOrExportSymbol, node)))) {
    flowContainer = getControlFlowContainer(flowContainer);
  }

  // We only look for uninitialized variables in strict null checking mode, and only when we can analyze
  // the entire control flow graph from the variable's declaration (i.e. when the flow container and
  // declaration container are the same).
  bool isNeverInitialized = immediateDeclaration != nullptr && ast::isVariableDeclaration(immediateDeclaration) &&
                            !ast::isForInOrOfStatement(immediateDeclaration->parent->parent) &&
                            immediateDeclaration->initializer() == nullptr &&
                            immediateDeclaration->asVariableDeclaration()->exclamationToken == nullptr &&
                            isMutableLocalVariableDeclaration(immediateDeclaration) &&
                            !isSymbolAssignedDefinitely(symbol);
  bool assumeInitialized =
      isParameter || isAlias || (isOuterVariable && !isNeverInitialized) || isSpreadDestructuringAssignmentTarget ||
      isModuleExports || isSameScopedBindingElement(node, declaration) ||
      (t != autoType_ && t != autoArrayType_ &&
       (!strictNullChecks_ || core::hasFlag(t->flags, TypeFlags::AnyOrUnknown | TypeFlags::Void) ||
        isInTypeQuery(node) || isInAmbientOrTypeNode(node) ||
        (node->parent != nullptr && node->parent->kind == ast::Kind::ExportSpecifier))) ||
      (node->parent != nullptr && ast::isNonNullExpression(node->parent)) ||
      (ast::isVariableDeclaration(declaration) && declaration->asVariableDeclaration()->exclamationToken != nullptr) ||
      core::hasFlag(declaration->flags, ast::NodeFlags::Ambient);

  Type* initialType = nullptr;
  if (isAutomaticTypeInNonNull) {
    initialType = undefinedType_;
  } else if (assumeInitialized && isParameter) {
    initialType = removeOptionalityFromDeclaredType(t, declaration);
  } else if (assumeInitialized) {
    initialType = t;
  } else if (typeIsAutomatic) {
    initialType = undefinedType_;
  } else {
    initialType = getOptionalType(t, false /*isProperty*/);
  }

  Type* flowType = isAutomaticTypeInNonNull
                       ? getNonNullableType(getFlowTypeOfReferenceEx(node, t, initialType, flowContainer, nullptr))
                       : getFlowTypeOfReferenceEx(node, t, initialType, flowContainer, nullptr);
  // A variable is considered uninitialized when it is possible to analyze the entire control flow graph
  // from declaration to use, and when the variable's declared type doesn't include undefined but the
  // control flow based type does include undefined.
  if (!isEvolvingArrayOperationTarget(node) && (t == autoType_ || t == autoArrayType_)) {
    if (flowType == autoType_ || flowType == autoArrayType_) {
      if (noImplicitAny_) {
        error(ast::getNameOfDeclaration(declaration),
              diagnostics::Variable_0_implicitly_has_type_1_in_some_locations_where_its_type_cannot_be_determined,
              {symbolToString(symbol), typeToString(flowType)});
        error(node, diagnostics::Variable_0_implicitly_has_an_1_type, {symbolToString(symbol), typeToString(flowType)});
      }
      return convertAutoToAny(flowType);
    }
  } else if (!assumeInitialized && !containsUndefinedType(t) && containsUndefinedType(flowType)) {
    error(node, diagnostics::Variable_0_is_used_before_being_assigned, {symbolToString(symbol)});
    return t;
  }
  if (assignmentKind != AssignmentKind::None) {
    return getBaseTypeOfLiteralType(flowType);
  }
  return flowType;
}

bool Checker::isSameScopedBindingElement(ast::Node* node, ast::Node* declaration) {
  if (ast::isBindingElement(declaration)) {
    ast::Node* bindingElement = ast::findAncestor(node, [](ast::Node* n) { return ast::isBindingElement(n); });
    return bindingElement != nullptr && ast::getRootDeclaration(bindingElement) == ast::getRootDeclaration(declaration);
  }
  return false;
}

// Remove undefined from the annotated type of a parameter when there is an initializer (that doesn't include undefined)
Type* Checker::removeOptionalityFromDeclaredType(Type* declaredType, ast::Node* declaration) {
  bool removeUndefined = strictNullChecks_ && ast::isParameterDeclaration(declaration) &&
                         declaration->initializer() != nullptr && hasTypeFacts(declaredType, TypeFacts::IsUndefined) &&
                         !parameterInitializerContainsUndefined(declaration);
  if (removeUndefined) {
    return getTypeWithFacts(declaredType, TypeFacts::NEUndefined);
  }
  return declaredType;
}

bool Checker::parameterInitializerContainsUndefined(ast::Node* declaration) {
  NodeLinks* links = nodeLinks_.get(declaration);
  if (!core::hasFlag(links->flags, NodeCheckFlags::InitializerIsUndefinedComputed)) {
    if (!pushTypeResolution(declaration, TypeSystemPropertyName::InitializerIsUndefined)) {
      reportCircularityError(ast::nodeSymbol(declaration));
      return true;
    }
    bool containsUndefined =
        hasTypeFacts(checkDeclarationInitializer(declaration, CheckMode::Normal, nullptr), TypeFacts::IsUndefined);
    if (!popTypeResolution()) {
      reportCircularityError(ast::nodeSymbol(declaration));
      return true;
    }
    if (!core::hasFlag(links->flags, NodeCheckFlags::InitializerIsUndefinedComputed)) {
      links->flags |= NodeCheckFlags::InitializerIsUndefinedComputed |
                      (containsUndefined ? NodeCheckFlags::InitializerIsUndefined : NodeCheckFlags::None);
    }
  }
  return core::hasFlag(links->flags, NodeCheckFlags::InitializerIsUndefined);
}

bool Checker::checkAndReportErrorForExtendingInterface(ast::Node* errorLocation) {
  ast::Node* expression = getEntityNameForExtendingInterface(errorLocation);
  if (expression != nullptr &&
      resolveEntityName(expression, ast::SymbolFlags::Interface, true /*ignoreErrors*/, false, nullptr) != nullptr) {
    error(errorLocation, diagnostics::Cannot_extend_an_interface_0_Did_you_mean_implements,
          {scanner::getTextOfNode(expression)});
    return true;
  }
  return false;
}

ast::Node* Checker::getEntityNameForExtendingInterface(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::Identifier:
    case ast::Kind::QualifiedName:
    case ast::Kind::PropertyAccessExpression:
      if (node->parent != nullptr) {
        return getEntityNameForExtendingInterface(node->parent);
      }
      return nullptr;
    case ast::Kind::TypeReference:
      return node->asTypeReferenceNode()->typeName;
    case ast::Kind::ExpressionWithTypeArguments:
      if (ast::isEntityNameExpression(node->expression())) {
        return node->expression();
      }
      return nullptr;
    default:
      return nullptr;
  }
}

Type* Checker::checkBinaryExpression(ast::Node* node, CheckMode checkMode) {
  ast::BinaryExpression* binary = node->asBinaryExpression();
  return checkBinaryLikeExpression(binary->left, binary->operatorToken, binary->right, checkMode, node);
}

Type* Checker::checkBinaryLikeExpression(ast::Node* left, ast::Node* operatorToken, ast::Node* right,
                                         CheckMode checkMode, ast::Node* errorNode) {
  ast::Kind op = operatorToken->kind;
  if (op == ast::Kind::EqualsToken &&
      (left->kind == ast::Kind::ObjectLiteralExpression || left->kind == ast::Kind::ArrayLiteralExpression)) {
    return checkDestructuringAssignment(left, checkExpressionEx(right, checkMode), checkMode,
                                        right->kind == ast::Kind::ThisKeyword);
  }
  Type* leftType = checkExpressionEx(left, checkMode);
  Type* rightType = checkExpressionEx(right, checkMode);
  if (ast::isLogicalOrCoalescingBinaryOperator(op)) {
    ast::Node* parent = left->parent != nullptr ? left->parent->parent : nullptr;
    while (parent != nullptr &&
           (ast::isParenthesizedExpression(parent) || ast::isLogicalOrCoalescingBinaryExpression(parent))) {
      parent = parent->parent;
    }
    if (op == ast::Kind::AmpersandAmpersandToken || (parent != nullptr && ast::isIfStatement(parent))) {
      ast::Node* body =
          (parent != nullptr && ast::isIfStatement(parent)) ? parent->asIfStatement()->thenStatement : nullptr;
      checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType(left, leftType, body);
    }
    if (ast::isLogicalBinaryOperator(op)) {
      checkTruthinessOfType(leftType, left);
    }
  }
  switch (op) {
    case ast::Kind::AsteriskToken:
    case ast::Kind::AsteriskAsteriskToken:
    case ast::Kind::AsteriskEqualsToken:
    case ast::Kind::AsteriskAsteriskEqualsToken:
    case ast::Kind::SlashToken:
    case ast::Kind::SlashEqualsToken:
    case ast::Kind::PercentToken:
    case ast::Kind::PercentEqualsToken:
    case ast::Kind::MinusToken:
    case ast::Kind::MinusEqualsToken:
    case ast::Kind::LessThanLessThanToken:
    case ast::Kind::LessThanLessThanEqualsToken:
    case ast::Kind::GreaterThanGreaterThanToken:
    case ast::Kind::GreaterThanGreaterThanEqualsToken:
    case ast::Kind::GreaterThanGreaterThanGreaterThanToken:
    case ast::Kind::GreaterThanGreaterThanGreaterThanEqualsToken:
    case ast::Kind::BarToken:
    case ast::Kind::BarEqualsToken:
    case ast::Kind::CaretToken:
    case ast::Kind::CaretEqualsToken:
    case ast::Kind::AmpersandToken:
    case ast::Kind::AmpersandEqualsToken: {
      if (leftType == silentNeverType_ || rightType == silentNeverType_) {
        return silentNeverType_;
      }
      leftType = checkNonNullType(leftType, left);
      rightType = checkNonNullType(rightType, right);
      if (core::hasFlag(leftType->flags, TypeFlags::BooleanLike) &&
          core::hasFlag(rightType->flags, TypeFlags::BooleanLike)) {
        ast::Kind suggestedOperator = getSuggestedBooleanOperator(op);
        if (suggestedOperator != ast::Kind::Unknown) {
          error(operatorToken, diagnostics::The_0_operator_is_not_allowed_for_boolean_types_Consider_using_1_instead,
                {std::string(scanner::tokenToString(operatorToken->kind)),
                 std::string(scanner::tokenToString(suggestedOperator))});
          return numberType_;
        }
      }
      bool leftOk = checkArithmeticOperandType(
          left, leftType,
          diagnostics::The_left_hand_side_of_an_arithmetic_operation_must_be_of_type_any_number_bigint_or_an_enum_type,
          true /*isAwaitValid*/);
      bool rightOk = checkArithmeticOperandType(
          right, rightType,
          diagnostics::The_right_hand_side_of_an_arithmetic_operation_must_be_of_type_any_number_bigint_or_an_enum_type,
          true /*isAwaitValid*/);
      Type* resultType = nullptr;
      if ((isTypeAssignableToKind(leftType, TypeFlags::AnyOrUnknown) &&
           isTypeAssignableToKind(rightType, TypeFlags::AnyOrUnknown)) ||
          (!maybeTypeOfKind(leftType, TypeFlags::BigIntLike) && !maybeTypeOfKind(rightType, TypeFlags::BigIntLike))) {
        resultType = numberType_;
      } else if (bothAreBigIntLike(leftType, rightType)) {
        if (op == ast::Kind::GreaterThanGreaterThanGreaterThanToken ||
            op == ast::Kind::GreaterThanGreaterThanGreaterThanEqualsToken) {
          reportOperatorError(leftType, op, rightType, errorNode, nullptr);
        } else if (op == ast::Kind::AsteriskAsteriskToken || op == ast::Kind::AsteriskAsteriskEqualsToken) {
          if (languageVersion_ < core::ScriptTarget::ES2016) {
            error(
                errorNode,
                diagnostics::
                    Exponentiation_cannot_be_performed_on_bigint_values_unless_the_target_option_is_set_to_es2016_or_later);
          }
        }
        resultType = bigintType_;
      } else {
        reportOperatorError(leftType, op, rightType, errorNode,
                            [this](Type* l, Type* r) { return bothAreBigIntLike(l, r); });
        resultType = errorType_;
      }
      if (leftOk && rightOk) {
        checkAssignmentOperator(left, op, right, leftType, resultType);
        switch (op) {
          case ast::Kind::LessThanLessThanToken:
          case ast::Kind::LessThanLessThanEqualsToken:
          case ast::Kind::GreaterThanGreaterThanToken:
          case ast::Kind::GreaterThanGreaterThanEqualsToken:
          case ast::Kind::GreaterThanGreaterThanGreaterThanToken:
          case ast::Kind::GreaterThanGreaterThanGreaterThanEqualsToken: {
            evaluator::Result rhsEval = evaluator_(right, right);
            if (const auto* numValue = std::get_if<jsnum::Number>(&rhsEval.value);
                numValue != nullptr && numValue->abs().value >= 32.0) {
              ast::Node* enclosing =
                  right->parent != nullptr ? ast::walkUpParenthesizedExpressions(right->parent->parent) : nullptr;
              bool isEnumMem = enclosing != nullptr && ast::isEnumMember(enclosing);
              errorOrSuggestion(isEnumMem, errorNode,
                                diagnostics::This_operation_can_be_simplified_This_shift_is_identical_to_0_1_2,
                                {scanner::getTextOfNode(left), std::string(scanner::tokenToString(op)),
                                 numValue->remainder(jsnum::Number(32.0)).toString()});
            }
            break;
          }
          default:
            break;
        }
      }
      return resultType;
    }
    case ast::Kind::PlusToken:
    case ast::Kind::PlusEqualsToken: {
      if (leftType == silentNeverType_ || rightType == silentNeverType_) {
        return silentNeverType_;
      }
      if (!isTypeAssignableToKind(leftType, TypeFlags::StringLike) &&
          !isTypeAssignableToKind(rightType, TypeFlags::StringLike)) {
        leftType = checkNonNullType(leftType, left);
        rightType = checkNonNullType(rightType, right);
      }
      Type* resultType = nullptr;
      if (isTypeAssignableToKindEx(leftType, TypeFlags::NumberLike, true /*strict*/) &&
          isTypeAssignableToKindEx(rightType, TypeFlags::NumberLike, true /*strict*/)) {
        resultType = numberType_;
      } else if (isTypeAssignableToKindEx(leftType, TypeFlags::BigIntLike, true /*strict*/) &&
                 isTypeAssignableToKindEx(rightType, TypeFlags::BigIntLike, true /*strict*/)) {
        resultType = bigintType_;
      } else if (isTypeAssignableToKindEx(leftType, TypeFlags::StringLike, true /*strict*/) ||
                 isTypeAssignableToKindEx(rightType, TypeFlags::StringLike, true /*strict*/)) {
        resultType = stringType_;
      } else if (isTypeAny(leftType) || isTypeAny(rightType)) {
        resultType = (isErrorType(leftType) || isErrorType(rightType)) ? errorType_ : anyType_;
      }
      if (resultType != nullptr && !checkForDisallowedESSymbolOperand(left, right, leftType, rightType, op)) {
        return resultType;
      }
      if (resultType == nullptr) {
        TypeFlags closeEnoughKind =
            TypeFlags::NumberLike | TypeFlags::BigIntLike | TypeFlags::StringLike | TypeFlags::AnyOrUnknown;
        reportOperatorError(leftType, op, rightType, errorNode, [this, closeEnoughKind](Type* l, Type* r) {
          return isTypeAssignableToKind(l, closeEnoughKind) && isTypeAssignableToKind(r, closeEnoughKind);
        });
        return anyType_;
      }
      if (op == ast::Kind::PlusEqualsToken) {
        checkAssignmentOperator(left, op, right, leftType, resultType);
      }
      return resultType;
    }
    case ast::Kind::LessThanToken:
    case ast::Kind::GreaterThanToken:
    case ast::Kind::LessThanEqualsToken:
    case ast::Kind::GreaterThanEqualsToken: {
      if (checkForDisallowedESSymbolOperand(left, right, leftType, rightType, op)) {
        leftType = getBaseTypeOfLiteralTypeForComparison(checkNonNullType(leftType, left));
        rightType = getBaseTypeOfLiteralTypeForComparison(checkNonNullType(rightType, right));
        reportOperatorErrorUnless(leftType, op, rightType, errorNode, [this](Type* l, Type* r) {
          if (isTypeAny(l) || isTypeAny(r)) {
            return true;
          }
          bool leftAssignableToNumber = isTypeAssignableTo(l, numberOrBigIntType_);
          bool rightAssignableToNumber = isTypeAssignableTo(r, numberOrBigIntType_);
          return (leftAssignableToNumber && rightAssignableToNumber) ||
                 (!leftAssignableToNumber && !rightAssignableToNumber && areTypesComparable(l, r));
        });
      }
      return booleanType_;
    }
    case ast::Kind::EqualsEqualsToken:
    case ast::Kind::ExclamationEqualsToken:
    case ast::Kind::EqualsEqualsEqualsToken:
    case ast::Kind::ExclamationEqualsEqualsToken: {
      if (!core::hasFlag(checkMode, CheckMode::TypeOnly)) {
        if ((isLiteralExpressionOfObject(left) || isLiteralExpressionOfObject(right)) &&
            (!ast::isInJSFile(left) || op == ast::Kind::EqualsEqualsEqualsToken ||
             op == ast::Kind::ExclamationEqualsEqualsToken)) {
          bool eqType = op == ast::Kind::EqualsEqualsToken || op == ast::Kind::EqualsEqualsEqualsToken;
          error(
              errorNode,
              diagnostics::This_condition_will_always_return_0_since_JavaScript_compares_objects_by_reference_not_value,
              {eqType ? "false" : "true"});
        }
        checkNaNEquality(errorNode, op, left, right);
        reportOperatorErrorUnless(leftType, op, rightType, errorNode, [this](Type* l, Type* r) {
          return isTypeEqualityComparableTo(l, r) || isTypeEqualityComparableTo(r, l);
        });
      }
      return booleanType_;
    }
    case ast::Kind::InstanceOfKeyword:
      return checkInstanceOfExpression(left, right, leftType, rightType, checkMode);
    case ast::Kind::InKeyword:
      return checkInExpression(left, right, leftType, rightType);
    case ast::Kind::AmpersandAmpersandToken:
    case ast::Kind::AmpersandAmpersandEqualsToken: {
      Type* resultType = leftType;
      if (hasTypeFacts(leftType, TypeFacts::Truthy)) {
        Type* t = leftType;
        if (!strictNullChecks_) {
          t = getBaseTypeOfLiteralType(rightType);
        }
        std::array<Type*, 2> types = {extractDefinitelyFalsyTypes(t), rightType};
        resultType = getUnionType(types);
      }
      if (op == ast::Kind::AmpersandAmpersandEqualsToken) {
        checkAssignmentOperator(left, op, right, leftType, rightType);
      }
      return resultType;
    }
    case ast::Kind::BarBarToken:
    case ast::Kind::BarBarEqualsToken: {
      Type* resultType = leftType;
      if (hasTypeFacts(leftType, TypeFacts::Falsy)) {
        std::array<Type*, 2> types = {getNonNullableType(removeDefinitelyFalsyTypes(leftType)), rightType};
        resultType = getUnionTypeEx(types, UnionReduction::Subtype, nullptr, nullptr);
      }
      if (op == ast::Kind::BarBarEqualsToken) {
        checkAssignmentOperator(left, op, right, leftType, rightType);
      }
      return resultType;
    }
    case ast::Kind::QuestionQuestionToken:
    case ast::Kind::QuestionQuestionEqualsToken: {
      if (op == ast::Kind::QuestionQuestionToken) {
        // Port of checkNullishCoalesceOperands + checkNullishCoalesceOperandLeft.
        if (left->parent != nullptr && left->parent->parent != nullptr &&
            ast::isBinaryExpression(left->parent->parent)) {
          auto* gpBin = left->parent->parent->asBinaryExpression();
          if (ast::isBinaryExpression(gpBin->left) && gpBin->operatorToken->kind == ast::Kind::BarBarToken) {
            grammarErrorOnNode(gpBin->left, diagnostics::X_0_and_1_operations_cannot_be_mixed_without_parentheses,
                               {std::string(scanner::tokenToString(ast::Kind::QuestionQuestionToken)),
                                std::string(scanner::tokenToString(gpBin->operatorToken->kind))});
          }
        } else if (ast::isBinaryExpression(left)) {
          ast::Kind lop = left->asBinaryExpression()->operatorToken->kind;
          if (lop == ast::Kind::BarBarToken || lop == ast::Kind::AmpersandAmpersandToken) {
            grammarErrorOnNode(left, diagnostics::X_0_and_1_operations_cannot_be_mixed_without_parentheses,
                               {std::string(scanner::tokenToString(lop)),
                                std::string(scanner::tokenToString(ast::Kind::QuestionQuestionToken))});
          }
        } else if (ast::isBinaryExpression(right)) {
          ast::Kind rop = right->asBinaryExpression()->operatorToken->kind;
          if (rop == ast::Kind::AmpersandAmpersandToken) {
            grammarErrorOnNode(right, diagnostics::X_0_and_1_operations_cannot_be_mixed_without_parentheses,
                               {std::string(scanner::tokenToString(ast::Kind::QuestionQuestionToken)),
                                std::string(scanner::tokenToString(rop))});
          }
        }
        auto getNullishSemantics = [this](auto& self, ast::Node* n) -> PredicateSemantics {
          n = ast::skipOuterExpressions(n, ast::OuterExpressionKinds::All);
          switch (n->kind) {
            case ast::Kind::AwaitExpression:
            case ast::Kind::CallExpression:
            case ast::Kind::TaggedTemplateExpression:
            case ast::Kind::ElementAccessExpression:
            case ast::Kind::MetaProperty:
            case ast::Kind::NewExpression:
            case ast::Kind::PropertyAccessExpression:
            case ast::Kind::YieldExpression:
            case ast::Kind::ThisKeyword:
              return PredicateSemantics::Sometimes;
            case ast::Kind::BinaryExpression: {
              auto* b = n->asBinaryExpression();
              switch (b->operatorToken->kind) {
                case ast::Kind::BarBarToken:
                case ast::Kind::BarBarEqualsToken:
                case ast::Kind::AmpersandAmpersandToken:
                case ast::Kind::AmpersandAmpersandEqualsToken:
                  return PredicateSemantics::Sometimes;
                case ast::Kind::CommaToken:
                case ast::Kind::EqualsToken:
                  return self(self, b->right);
                case ast::Kind::QuestionQuestionToken:
                case ast::Kind::QuestionQuestionEqualsToken: {
                  PredicateSemantics leftSem = self(self, b->left);
                  PredicateSemantics res = leftSem & PredicateSemantics::Never;
                  if (core::hasFlag(leftSem, PredicateSemantics::Always)) {
                    res |= self(self, b->right);
                  }
                  return res;
                }
                default:
                  return PredicateSemantics::Never;
              }
            }
            case ast::Kind::ConditionalExpression:
              return self(self, n->asConditionalExpression()->whenTrue) |
                     self(self, n->asConditionalExpression()->whenFalse);
            case ast::Kind::NullKeyword:
              return PredicateSemantics::Always;
            case ast::Kind::Identifier:
              return getResolvedSymbol(n) == undefinedSymbol_ ? PredicateSemantics::Always
                                                              : PredicateSemantics::Sometimes;
            default:
              return PredicateSemantics::Never;
          }
        };
        ast::Node* leftTarget = ast::skipOuterExpressions(left, ast::OuterExpressionKinds::All);
        PredicateSemantics nullishSemantics = getNullishSemantics(getNullishSemantics, leftTarget);
        if (nullishSemantics != PredicateSemantics::Sometimes) {
          if (nullishSemantics == PredicateSemantics::Always) {
            error(leftTarget, diagnostics::This_expression_is_always_nullish);
          } else {
            error(leftTarget, diagnostics::Right_operand_of_is_unreachable_because_the_left_operand_is_never_nullish);
          }
        }
      }
      Type* resultType = leftType;
      if (hasTypeFacts(leftType, TypeFacts::EQUndefinedOrNull)) {
        std::array<Type*, 2> types = {getNonNullableType(leftType), rightType};
        resultType = getUnionTypeEx(types, UnionReduction::Subtype, nullptr, nullptr);
      }
      if (op == ast::Kind::QuestionQuestionEqualsToken) {
        checkAssignmentOperator(left, op, right, leftType, rightType);
      }
      return resultType;
    }
    case ast::Kind::EqualsToken:
      checkAssignmentOperator(left, op, right, leftType, rightType);
      return rightType;
    case ast::Kind::CommaToken: {
      if (compilerOptions_.allowUnreachableCode != core::Tristate::True && isSideEffectFree(left) &&
          !(left->parent != nullptr && isIndirectCall(left->parent))) {
        ast::SourceFile* sf = ast::getSourceFileOfNode(left);
        int32_t start = scanner::skipTrivia(sf->text, left->pos());
        bool isInDiag2657 = false;
        for (const ast::DiagnosticPtr& d : sf->diagnostics) {
          if (d->code() == diagnostics::JSX_expressions_must_have_one_parent_element.code && d->loc().contains(start)) {
            isInDiag2657 = true;
            break;
          }
        }
        if (!isInDiag2657) {
          error(left, diagnostics::Left_side_of_comma_operator_is_unused_and_has_no_side_effects);
        }
      }
      return rightType;
    }
    default:
      core::fatal("Unhandled case in checkBinaryLikeExpression");
  }
}

void Checker::reportOperatorError(Type* leftType, ast::Kind op, Type* rightType, ast::Node* errorNode,
                                  const std::function<bool(Type*, Type*)>& isRelated) {
  bool wouldWorkWithAwait = false;
  if (isRelated) {
    Type* awaitedLeftType = getAwaitedTypeNoAlias(leftType);
    Type* awaitedRightType = getAwaitedTypeNoAlias(rightType);
    wouldWorkWithAwait = !(awaitedLeftType == leftType && awaitedRightType == rightType) &&
                         awaitedLeftType != nullptr && awaitedRightType != nullptr &&
                         isRelated(awaitedLeftType, awaitedRightType);
  }
  Type* effectiveLeft = leftType;
  Type* effectiveRight = rightType;
  if (!wouldWorkWithAwait && isRelated) {
    auto [el, er] = getBaseTypesIfUnrelated(leftType, rightType, isRelated);
    effectiveLeft = el;
    effectiveRight = er;
  }
  auto [leftStr, rightStr] = getTypeNamesForErrorDisplay(effectiveLeft, effectiveRight);
  switch (op) {
    case ast::Kind::EqualsEqualsEqualsToken:
    case ast::Kind::EqualsEqualsToken:
    case ast::Kind::ExclamationEqualsEqualsToken:
    case ast::Kind::ExclamationEqualsToken:
      errorAndMaybeSuggestAwait(
          errorNode, wouldWorkWithAwait,
          diagnostics::This_comparison_appears_to_be_unintentional_because_the_types_0_and_1_have_no_overlap,
          {std::move(leftStr), std::move(rightStr)});
      break;
    default:
      errorAndMaybeSuggestAwait(errorNode, wouldWorkWithAwait,
                                diagnostics::Operator_0_cannot_be_applied_to_types_1_and_2,
                                {std::string(scanner::tokenToString(op)), std::move(leftStr), std::move(rightStr)});
      break;
  }
}

void Checker::reportOperatorErrorUnless(Type* leftType, ast::Kind op, Type* rightType, ast::Node* errorNode,
                                        const std::function<bool(Type*, Type*)>& typesAreCompatible) {
  if (!typesAreCompatible(leftType, rightType)) {
    reportOperatorError(leftType, op, rightType, errorNode, typesAreCompatible);
  }
}

std::pair<Type*, Type*> Checker::getBaseTypesIfUnrelated(Type* leftType, Type* rightType,
                                                         const std::function<bool(Type*, Type*)>& isRelated) {
  Type* leftBase = getBaseTypeOfLiteralType(leftType);
  Type* rightBase = getBaseTypeOfLiteralType(rightType);
  if (!isRelated(leftBase, rightBase)) {
    return {leftBase, rightBase};
  }
  return {leftType, rightType};
}

Type* Checker::checkDestructuringAssignment(ast::Node* node, Type* sourceType, CheckMode checkMode, bool rightIsThis) {
  ast::Node* target = nullptr;
  if (ast::isShorthandPropertyAssignment(node)) {
    if (ast::Node* initializer = node->asShorthandPropertyAssignment()->objectAssignmentInitializer;
        initializer != nullptr) {
      // In strict null checking mode, if a default value of a non-undefined type is specified, remove
      // undefined from the final type.
      if (strictNullChecks_ && !hasTypeFacts(checkExpression(initializer), TypeFacts::IsUndefined)) {
        sourceType = getTypeWithFacts(sourceType, TypeFacts::NEUndefined);
      }
      checkBinaryLikeExpression(node->name(), node->asShorthandPropertyAssignment()->equalsToken, initializer,
                                checkMode, nullptr);
    }
    target = node->name();
  } else {
    target = node;
  }
  if (ast::isBinaryExpression(target) && target->asBinaryExpression()->operatorToken->kind == ast::Kind::EqualsToken) {
    checkBinaryExpression(target, checkMode);
    target = target->asBinaryExpression()->left;
    // A default value is specified, so remove undefined from the final type.
    if (strictNullChecks_) {
      sourceType = getTypeWithFacts(sourceType, TypeFacts::NEUndefined);
    }
  }
  if (ast::isObjectLiteralExpression(target)) {
    return checkObjectLiteralAssignment(target, sourceType, rightIsThis);
  }
  if (ast::isArrayLiteralExpression(target)) {
    return checkArrayLiteralAssignment(target, sourceType, checkMode);
  }
  return checkReferenceAssignment(target, sourceType, checkMode);
}

Type* Checker::checkObjectLiteralAssignment(ast::Node* node, Type* sourceType, bool rightIsThis) {
  ast::NodeList* properties = node->propertyList();
  if (strictNullChecks_ && properties->nodes.empty()) {
    return checkNonNullType(sourceType, node);
  }
  for (size_t i = 0; i < properties->nodes.size(); ++i) {
    checkObjectLiteralDestructuringPropertyAssignment(node, sourceType, i, properties, rightIsThis);
  }
  return sourceType;
}

// Note: If property cannot be a SpreadAssignment, then allProperties does not need to be provided
Type* Checker::checkObjectLiteralDestructuringPropertyAssignment(ast::Node* node, Type* objectLiteralType,
                                                                 size_t propertyIndex, ast::NodeList* allProperties,
                                                                 bool rightIsThis) {
  auto properties = node->properties();
  ast::Node* property = properties[propertyIndex];
  if (ast::isPropertyAssignment(property) || ast::isShorthandPropertyAssignment(property)) {
    ast::Node* name = property->name();
    if (name != nullptr && ast::isPrivateIdentifier(name)) {
      grammarErrorOnNode(name, diagnostics::Private_identifiers_cannot_be_used_in_destructuring_patterns);
    }
    Type* exprType = getLiteralTypeFromPropertyName(name);
    if (isTypeUsableAsPropertyName(exprType)) {
      std::string text = getPropertyNameFromType(exprType);
      if (ast::Symbol* prop = getPropertyOfType(objectLiteralType, text); prop != nullptr) {
        markPropertyAsReferenced(prop, property, rightIsThis);
        checkPropertyAccessibility(property, false /*isSuper*/, true /*writing*/, objectLiteralType, prop);
      }
    }
    Type* elementType = getIndexedAccessTypeEx(
        objectLiteralType, exprType,
        AccessFlags::ExpressionPosition | (hasDefaultValue(property) ? AccessFlags::AllowMissing : AccessFlags::None),
        name, nullptr);
    Type* t = getFlowTypeOfDestructuring(property, elementType);
    ast::Node* expr = ast::isPropertyAssignment(property) ? property->initializer() : property;
    return checkDestructuringAssignment(expr, t, CheckMode::Normal, false);
  }
  if (ast::isSpreadAssignment(property)) {
    if (propertyIndex < properties.size() - 1) {
      error(property, diagnostics::A_rest_element_must_be_last_in_a_destructuring_pattern);
      return nullptr;
    }
    if (languageVersion_ < languageFeatureMinimumTarget.objectSpreadRest) {
      checkExternalEmitHelpers(property, ExternalEmitHelpers::Rest);
    }
    std::vector<ast::Node*> nonRestNames;
    if (allProperties != nullptr) {
      for (ast::Node* otherProperty : allProperties->nodes) {
        if (!ast::isSpreadAssignment(otherProperty)) {
          nonRestNames.push_back(otherProperty->name());
        }
      }
    }
    Type* t = getRestType(objectLiteralType, nonRestNames, objectLiteralType->symbol);
    checkGrammarForDisallowedTrailingComma(
        allProperties, diagnostics::A_rest_parameter_or_binding_pattern_may_not_have_a_trailing_comma);
    return checkDestructuringAssignment(property->expression(), t, CheckMode::Normal, false);
  }
  error(property, diagnostics::Property_assignment_expected);
  return nullptr;
}

Type* Checker::checkArrayLiteralAssignment(ast::Node* node, Type* sourceType, CheckMode checkMode) {
  auto elements = node->elements();
  // This elementType will be used if the specific property corresponding to this index is not
  // present (aka the tuple element property). This call also checks that the parentType is in
  // fact an iterable or array (depending on target language).
  Type* possiblyOutOfBoundsType = checkIteratedTypeOrElementType(
      IterationUse::Destructuring | IterationUse::PossiblyOutOfBounds, sourceType, undefinedType_, node);
  if (possiblyOutOfBoundsType == nullptr) {
    possiblyOutOfBoundsType = errorType_;
  }
  Type* inBoundsType = core::isTrue(compilerOptions_.noUncheckedIndexedAccess) ? nullptr : possiblyOutOfBoundsType;
  for (size_t i = 0; i < elements.size(); ++i) {
    Type* t = possiblyOutOfBoundsType;
    if (elements[i]->kind == ast::Kind::SpreadElement) {
      if (inBoundsType == nullptr) {
        inBoundsType = checkIteratedTypeOrElementType(IterationUse::Destructuring, sourceType, undefinedType_, node);
        if (inBoundsType == nullptr) {
          inBoundsType = errorType_;
        }
      }
      t = inBoundsType;
    }
    checkArrayLiteralDestructuringElementAssignment(node, sourceType, i, t, checkMode);
  }
  return sourceType;
}

Type* Checker::checkArrayLiteralDestructuringElementAssignment(ast::Node* node, Type* sourceType, size_t elementIndex,
                                                               Type* elementType, CheckMode checkMode) {
  ast::NodeList* elements = node->elementList();
  ast::Node* element = elements->nodes[elementIndex];
  if (!ast::isOmittedExpression(element)) {
    if (!ast::isSpreadElement(element)) {
      Type* indexType = getNumberLiteralType(jsnum::Number(static_cast<double>(elementIndex)));
      if (isArrayLikeType(sourceType)) {
        // We create a synthetic expression so that getIndexedAccessType doesn't get confused
        // when the element is a SyntaxKind.ElementAccessExpression.
        AccessFlags accessFlags = AccessFlags::ExpressionPosition |
                                  (hasDefaultValue(element) ? AccessFlags::AllowMissing : AccessFlags::None);
        Type* indexedType = getIndexedAccessTypeOrUndefined(
            sourceType, indexType, accessFlags, createSyntheticExpression(element, indexType, false, nullptr), nullptr);
        Type* assignedElementType = indexedType != nullptr ? indexedType : errorType_;
        Type* assignedType = assignedElementType;
        if (hasDefaultValue(element)) {
          assignedType = getTypeWithFacts(assignedElementType, TypeFacts::NEUndefined);
        }
        Type* t = getFlowTypeOfDestructuring(element, assignedType);
        return checkDestructuringAssignment(element, t, checkMode, false);
      }
      return checkDestructuringAssignment(element, elementType, checkMode, false);
    }
    if (elementIndex < elements->nodes.size() - 1) {
      error(element, diagnostics::A_rest_element_must_be_last_in_a_destructuring_pattern);
    } else {
      ast::Node* restExpression = element->expression();
      if (ast::isBinaryExpression(restExpression) &&
          restExpression->asBinaryExpression()->operatorToken->kind == ast::Kind::EqualsToken) {
        error(restExpression->asBinaryExpression()->operatorToken,
              diagnostics::A_rest_element_cannot_have_an_initializer);
      } else {
        checkGrammarForDisallowedTrailingComma(
            elements, diagnostics::A_rest_parameter_or_binding_pattern_may_not_have_a_trailing_comma);
        Type* t = nullptr;
        if (everyType(sourceType, [](Type* m) { return isTupleType(m); })) {
          int32_t index = static_cast<int32_t>(elementIndex);
          t = mapType(sourceType, [&](Type* m) { return sliceTupleType(m, index, 0); });
        } else {
          t = createArrayType(elementType);
        }
        return checkDestructuringAssignment(restExpression, t, checkMode, false);
      }
    }
  }
  return nullptr;
}

Type* Checker::checkReferenceAssignment(ast::Node* target, Type* sourceType, CheckMode checkMode) {
  Type* targetType = checkExpressionEx(target, checkMode);
  const diagnostics::Message& message =
      ast::isSpreadAssignment(target->parent)
          ? diagnostics::The_target_of_an_object_rest_assignment_must_be_a_variable_or_a_property_access
          : diagnostics::The_left_hand_side_of_an_assignment_expression_must_be_a_variable_or_a_property_access;
  const diagnostics::Message& optionalMessage =
      ast::isSpreadAssignment(target->parent)
          ? diagnostics::The_target_of_an_object_rest_assignment_may_not_be_an_optional_property_access
          : diagnostics::The_left_hand_side_of_an_assignment_expression_may_not_be_an_optional_property_access;
  if (checkReferenceExpression(target, message, optionalMessage)) {
    checkTypeAssignableToAndOptionallyElaborate(sourceType, targetType, target, target, nullptr, nullptr);
  }
  return sourceType;
}

void Checker::checkAssignmentOperator(ast::Node* left, ast::Kind op, ast::Node* right, Type* leftType,
                                      Type* rightType) {
  if (!ast::isAssignmentOperator(op)) {
    return;
  }
  if (left->parent != nullptr && ast::isDeclarationNode(left->parent) &&
      ast::getAssignmentDeclarationKind(left->parent) == ast::JSDeclarationKind::ExportsProperty) {
    ast::Symbol* sym = tryGetCachedResolvedSymbol(left);
    if (sym != nullptr && sym->declarations().size() > 1 && core::hasFlag(rightType->flags, TypeFlags::Undefined)) {
      return;
    }
  }
  // getters can be a subtype of setters, so to check for assignability we use the setter's type instead
  if (ast::isCompoundAssignmentOperator(op) && ast::isPropertyAccessExpression(left)) {
    leftType = checkPropertyAccessExpression(left, CheckMode::Normal, true /*writeOnly*/);
  }
  if (checkReferenceExpression(
          left, diagnostics::The_left_hand_side_of_an_assignment_expression_must_be_a_variable_or_a_property_access,
          diagnostics::The_left_hand_side_of_an_assignment_expression_may_not_be_an_optional_property_access)) {
    const diagnostics::Message* headMessage = nullptr;
    if (exactOptionalPropertyTypes_ && ast::isPropertyAccessExpression(left) &&
        maybeTypeOfKind(rightType, TypeFlags::Undefined)) {
      Type* target = getTypeOfPropertyOfType(getTypeOfExpression(left->expression()), left->name()->text());
      if (isExactOptionalPropertyMismatch(rightType, target)) {
        headMessage =
            &diagnostics::
                Type_0_is_not_assignable_to_type_1_with_exactOptionalPropertyTypes_Colon_true_Consider_adding_undefined_to_the_type_of_the_target;
      }
    }
    checkTypeAssignableToAndOptionallyElaborate(rightType, leftType, left, right, headMessage, nullptr);
  }
}

bool Checker::bothAreBigIntLike(Type* left, Type* right) {
  return isTypeAssignableToKind(left, TypeFlags::BigIntLike) && isTypeAssignableToKind(right, TypeFlags::BigIntLike);
}

Type* Checker::checkInstanceOfExpression(ast::Node* left, ast::Node* right, Type* leftType, Type* rightType,
                                         CheckMode checkMode) {
  if (leftType == silentNeverType_ || rightType == silentNeverType_) {
    return silentNeverType_;
  }
  // TypeScript 1.0 spec (April 2014): 4.15.4
  // The instanceof operator requires the left operand to be of type Any, an object type, or a type parameter type,
  // and the right operand to be of type Any, a subtype of the 'Function' interface type, or have a call or construct
  // signature. The result is always of the Boolean primitive type.
  // NOTE: do not raise error if leftType is unknown as related error was already reported
  if (!isTypeAny(leftType) && allTypesAssignableToKind(leftType, TypeFlags::Primitive)) {
    error(left,
          diagnostics::
              The_left_hand_side_of_an_instanceof_expression_must_be_of_type_any_an_object_type_or_a_type_parameter);
  }
  Signature* signature = getResolvedSignature(left->parent, nullptr /*candidatesOutArray*/, checkMode);
  if (signature == resolvingSignature_) {
    // CheckMode.SkipGenericFunctions is enabled and this is a call to a generic function that
    // returns a function type. We defer checking and return silentNeverType.
    return silentNeverType_;
  }
  // If rightType has a `[Symbol.hasInstance]` method that is not `(value: unknown) => boolean`, we
  // must check the expression as if it were a call to `right[Symbol.hasInstance](left)`. The call to
  // `getResolvedSignature`, below, will check that leftType is assignable to the type of the first
  // parameter.
  Type* returnType = getReturnTypeOfSignature(signature);
  // We also verify that the return type of the `[Symbol.hasInstance]` method is assignable to
  // `boolean`. According to the spec, the runtime will actually perform `ToBoolean` on the result,
  // but this is more type-safe.
  checkTypeAssignableTo(
      returnType, booleanType_, right,
      &diagnostics::
          An_object_s_Symbol_hasInstance_method_must_return_a_boolean_value_for_it_to_be_used_on_the_right_hand_side_of_an_instanceof_expression);
  return booleanType_;
}

Type* Checker::checkInExpression(ast::Node* left, ast::Node* right, Type* leftType, Type* rightType) {
  if (leftType == silentNeverType_ || rightType == silentNeverType_) {
    return silentNeverType_;
  }
  if (ast::isPrivateIdentifier(left)) {
    if (languageVersion_ < languageFeatureMinimumTarget.privateNamesAndClassStaticBlocks ||
        languageVersion_ < languageFeatureMinimumTarget.classAndClassElementDecorators ||
        !core::getUseDefineForClassFields(compilerOptions_)) {
      checkExternalEmitHelpers(left, ExternalEmitHelpers::ClassPrivateFieldIn);
    }
    // Unlike in 'checkPrivateIdentifierExpression' we now have access to the RHS type
    // which provides us with the opportunity to emit more detailed errors
    if (tryGetCachedResolvedSymbol(left) == nullptr && ast::getContainingClass(left) != nullptr) {
      bool isUncheckedJS = isUncheckedJSSuggestion(left, rightType->symbol, true /*excludeClasses*/);
      reportNonexistentProperty(left, rightType, isUncheckedJS);
    }
  } else {
    // The type of the left operand must be assignable to string, number, or symbol.
    checkTypeAssignableTo(checkNonNullType(leftType, left), stringNumberSymbolType_, left, nullptr);
  }
  // The type of the right operand must be assignable to 'object'.
  if (checkTypeAssignableTo(checkNonNullType(rightType, right), nonPrimitiveType_, right, nullptr)) {
    // The {} type is assignable to the object type, yet {} might represent a primitive type. Here we
    // detect and error on {} that results from narrowing the unknown type, as well as intersections
    // that include {} (we know that the other types in such intersections are assignable to object
    // since we already checked for that).
    if (hasEmptyObjectIntersection(rightType)) {
      error(right,
            diagnostics::
                Type_0_may_represent_a_primitive_value_which_is_not_permitted_as_the_right_operand_of_the_in_operator,
            {typeToString(rightType)});
    }
  }
  // The result is always of the Boolean primitive type.
  return booleanType_;
}

bool Checker::hasEmptyObjectIntersection(Type* t) {
  return someType(t, [this](Type* m) {
    return m == unknownEmptyObjectType_ ||
           (core::hasFlag(m->flags, TypeFlags::Intersection) && isEmptyAnonymousObjectType(getBaseConstraintOrType(m)));
  });
}

ast::Kind Checker::getSuggestedBooleanOperator(ast::Kind op) {
  switch (op) {
    case ast::Kind::BarToken:
    case ast::Kind::BarEqualsToken:
      return ast::Kind::BarBarToken;
    case ast::Kind::CaretToken:
    case ast::Kind::CaretEqualsToken:
      return ast::Kind::ExclamationEqualsEqualsToken;
    case ast::Kind::AmpersandToken:
    case ast::Kind::AmpersandEqualsToken:
      return ast::Kind::AmpersandAmpersandToken;
    default:
      return ast::Kind::Unknown;
  }
}

bool Checker::checkArithmeticOperandType(ast::Node* operand, Type* t, const diagnostics::Message& diagnostic,
                                         bool isAwaitValid) {
  if (!isTypeAssignableTo(t, numberOrBigIntType_)) {
    Type* awaitedType = isAwaitValid ? getAwaitedTypeOfPromise(t) : nullptr;
    errorAndMaybeSuggestAwait(operand, awaitedType != nullptr && isTypeAssignableTo(awaitedType, numberOrBigIntType_),
                              diagnostic, {});
    return false;
  }
  return true;
}

bool Checker::checkForDisallowedESSymbolOperand(ast::Node* left, ast::Node* right, Type* leftType, Type* rightType,
                                                ast::Kind op) {
  ast::Node* offendingSymbolOperand = nullptr;
  if (maybeTypeOfKindConsideringBaseConstraint(leftType, TypeFlags::ESSymbolLike)) {
    offendingSymbolOperand = left;
  } else if (maybeTypeOfKindConsideringBaseConstraint(rightType, TypeFlags::ESSymbolLike)) {
    offendingSymbolOperand = right;
  }
  if (offendingSymbolOperand != nullptr) {
    error(offendingSymbolOperand, diagnostics::The_0_operator_cannot_be_applied_to_type_symbol,
          {std::string(scanner::tokenToString(op))});
    return false;
  }
  return true;
}

void Checker::checkNaNEquality(ast::Node* errorNode, ast::Kind op, ast::Node* left, ast::Node* right) {
  bool isLeftNaN = isGlobalNaN(ast::skipParentheses(left));
  bool isRightNaN = isGlobalNaN(ast::skipParentheses(right));
  if (isLeftNaN || isRightNaN) {
    bool isEq = op == ast::Kind::EqualsEqualsEqualsToken || op == ast::Kind::EqualsEqualsToken;
    ast::DiagnosticPtr err =
        error(errorNode, diagnostics::This_condition_will_always_return_0,
              {std::string(scanner::tokenToString(isEq ? ast::Kind::FalseKeyword : ast::Kind::TrueKeyword))});
    if (isLeftNaN && isRightNaN) {
      return;
    }
    std::string_view opStr = (op == ast::Kind::ExclamationEqualsEqualsToken || op == ast::Kind::ExclamationEqualsToken)
                                 ? scanner::tokenToString(ast::Kind::ExclamationToken)
                                 : std::string_view{};
    ast::Node* location = isLeftNaN ? right : left;
    ast::Node* expression = ast::skipParentheses(location);
    std::string entityName = ast::isEntityNameExpression(expression) ? entityNameToString(expression) : "...";
    std::string suggestion = std::string(opStr) + "Number.isNaN(" + entityName + ")";
    err->addRelatedInfo(newDiagnosticForNode(location, diagnostics::Did_you_mean_0, {std::move(suggestion)}));
  }
}

bool Checker::isGlobalNaN(ast::Node* expr) {
  if (ast::isIdentifier(expr) && expr->text() == "NaN") {
    ast::Symbol* globalNaNSymbol = getGlobalNaNSymbolOrNil();
    return globalNaNSymbol != nullptr && globalNaNSymbol == getResolvedSymbol(expr);
  }
  return false;
}

ast::Symbol* Checker::getGlobalNaNSymbolOrNil() {
  if (!globalNaNSymbolResolved_) {
    globalNaNSymbolResolved_ = true;
    globalNaNSymbol_ = getGlobalSymbol("NaN", ast::SymbolFlags::Value, nullptr);
  }
  return globalNaNSymbol_;
}

bool Checker::isTypeEqualityComparableTo(Type* source, Type* target) {
  return core::hasFlag(target->flags, TypeFlags::Nullable) || isTypeComparableTo(source, target);
}

Type* Checker::checkTruthinessOfType(Type* t, ast::Node* node) {
  if (core::hasFlag(t->flags, TypeFlags::Void)) {
    error(node, diagnostics::An_expression_of_type_void_cannot_be_tested_for_truthiness);
    return t;
  }
  PredicateSemantics semantics = getSyntacticTruthySemantics(node);
  if (semantics != PredicateSemantics::Sometimes) {
    error(node, semantics == PredicateSemantics::Always ? diagnostics::This_kind_of_expression_is_always_truthy
                                                        : diagnostics::This_kind_of_expression_is_always_falsy);
  }
  return t;
}

PredicateSemantics Checker::getSyntacticTruthySemantics(ast::Node* node) {
  node = ast::skipOuterExpressions(node, ast::OuterExpressionKinds::All);
  switch (node->kind) {
    case ast::Kind::NumericLiteral:
      if (node->text() == "0" || node->text() == "1") {
        return PredicateSemantics::Sometimes;
      }
      return PredicateSemantics::Always;
    case ast::Kind::ArrayLiteralExpression:
    case ast::Kind::ArrowFunction:
    case ast::Kind::BigIntLiteral:
    case ast::Kind::ClassExpression:
    case ast::Kind::FunctionExpression:
    case ast::Kind::JsxElement:
    case ast::Kind::JsxSelfClosingElement:
    case ast::Kind::ObjectLiteralExpression:
    case ast::Kind::RegularExpressionLiteral:
      return PredicateSemantics::Always;
    case ast::Kind::VoidExpression:
    case ast::Kind::NullKeyword:
      return PredicateSemantics::Never;
    case ast::Kind::NoSubstitutionTemplateLiteral:
    case ast::Kind::StringLiteral:
      return !node->text().empty() ? PredicateSemantics::Always : PredicateSemantics::Never;
    case ast::Kind::ConditionalExpression:
      return getSyntacticTruthySemantics(node->asConditionalExpression()->whenTrue) |
             getSyntacticTruthySemantics(node->asConditionalExpression()->whenFalse);
    case ast::Kind::Identifier:
      if (getResolvedSymbol(node) == undefinedSymbol_) {
        return PredicateSemantics::Never;
      }
      break;
    default:
      break;
  }
  return PredicateSemantics::Sometimes;
}

bool Checker::checkReferenceExpression(ast::Node* expr, const diagnostics::Message& invalidReferenceMessage,
                                       const diagnostics::Message& invalidOptionalChainMessage) {
  ast::Node* node =
      ast::skipOuterExpressions(expr, ast::OuterExpressionKinds::Assertions | ast::OuterExpressionKinds::Parentheses);
  if (node->kind != ast::Kind::Identifier && !ast::isAccessExpression(node)) {
    error(expr, invalidReferenceMessage);
    return false;
  }
  if (core::hasFlag(node->flags, ast::NodeFlags::OptionalChain)) {
    error(expr, invalidOptionalChainMessage);
    return false;
  }
  return true;
}

ast::Symbol* Checker::getResolvedSymbol(ast::Node* node) {
  auto compute = [&] {
    ast::Symbol* symbol = nullptr;
    if (!ast::nodeIsMissing(node)) {
      symbol = resolveName(node, node->text(), ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue,
                           getCannotFindNameDiagnosticForName(node), !ast::isWriteOnlyAccess(node),
                           false /*excludeGlobals*/);
    }
    return symbol != nullptr ? symbol : unknownSymbol_;
  };
  // A lone checker keeps these expression results in its own links across file visits.
  // Only another task needs a published symbol and the diagnostics from resolving it.
  if (sharesClaims()) {
    return cachedResolvedSymbol(node, store_->resolvedSymbols(), compute);
  }
  SymbolNodeLinks* links = symbolNodeLinks_.get(node);
  if (links->resolvedSymbol == nullptr) {
    TSPP_CENSUS_NODE_MISS(ResolvedSymbol, node);
    links->resolvedSymbol = compute();
  }
  return links->resolvedSymbol;
}

ast::Symbol* Checker::getResolvedSymbolOrNil(ast::Node* node) { return tryGetCachedResolvedSymbol(node); }

const diagnostics::Message* Checker::getCannotFindNameDiagnosticForName(ast::Node* node) {
  std::string_view text = node->text();
  if (text == "document" || text == "console") {
    return &diagnostics::
        Cannot_find_name_0_Do_you_need_to_change_your_target_library_Try_changing_the_lib_compiler_option_to_include_dom;
  }
  if (text == "$") {
    return core::usesWildcardTypes(compilerOptions_)
               ? &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_jQuery_Try_npm_i_save_dev_types_Slashjquery
               : &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_jQuery_Try_npm_i_save_dev_types_Slashjquery_and_then_add_jquery_to_the_types_field_in_your_tsconfig;
  }
  if (text == "beforeEach" || text == "describe" || text == "suite" || text == "it" || text == "test") {
    return core::usesWildcardTypes(compilerOptions_)
               ? &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_a_test_runner_Try_npm_i_save_dev_types_Slashjest_or_npm_i_save_dev_types_Slashmocha
               : &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_a_test_runner_Try_npm_i_save_dev_types_Slashjest_or_npm_i_save_dev_types_Slashmocha_and_then_add_jest_or_mocha_to_the_types_field_in_your_tsconfig;
  }
  if (text == "process" || text == "require" || text == "Buffer" || text == "module" || text == "NodeJS") {
    return core::usesWildcardTypes(compilerOptions_)
               ? &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_node_Try_npm_i_save_dev_types_Slashnode
               : &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_node_Try_npm_i_save_dev_types_Slashnode_and_then_add_node_to_the_types_field_in_your_tsconfig;
  }
  if (text == "Bun") {
    return core::usesWildcardTypes(compilerOptions_)
               ? &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_Bun_Try_npm_i_save_dev_types_Slashbun
               : &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_Bun_Try_npm_i_save_dev_types_Slashbun_and_then_add_bun_to_the_types_field_in_your_tsconfig;
  }
  if (text == "Map" || text == "Set" || text == "Promise" || text == "Symbol" || text == "WeakMap" ||
      text == "WeakSet" || text == "Iterator" || text == "AsyncIterator" || text == "SharedArrayBuffer" ||
      text == "Atomics" || text == "AsyncIterable" || text == "AsyncIterableIterator" || text == "AsyncGenerator" ||
      text == "AsyncGeneratorFunction" || text == "BigInt" || text == "Reflect" || text == "BigInt64Array" ||
      text == "BigUint64Array") {
    return &diagnostics::
        Cannot_find_name_0_Do_you_need_to_change_your_target_library_Try_changing_the_lib_compiler_option_to_1_or_later;
  }
  if (text == "await" && node->parent != nullptr && ast::isCallExpression(node->parent)) {
    return &diagnostics::Cannot_find_name_0_Did_you_mean_to_write_this_in_an_async_function;
  }
  if (node->parent != nullptr && node->parent->kind == ast::Kind::ShorthandPropertyAssignment) {
    return &diagnostics::
        No_value_exists_in_scope_for_the_shorthand_property_0_Either_declare_one_or_provide_an_initializer;
  }
  return &diagnostics::Cannot_find_name_0;
}

// Gets the "promised type" of a promise: the type of the "value" parameter of the "onfulfilled" callback.
Type* Checker::getPromisedTypeOfPromise(Type* t) { return getPromisedTypeOfPromiseEx(t, nullptr, nullptr); }

Type* Checker::getPromisedTypeOfPromiseEx(Type* t, ast::Node* errorNode, Type** thisTypeForErrorOut) {
  //  { // type
  //      then( // thenFunction
  //          onfulfilled: ( // onfulfilledParameterType
  //              value: T // valueParameterType
  //          ) => any
  //      ): any;
  //  }
  if (isTypeAny(t)) {
    return nullptr;
  }
  CachedTypeKey key{CachedTypeKind::PromisedTypeOfPromise, t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  if (isReferenceToType(t, getGlobalTypeCached("Promise", 1, false))) {
    Type* result = getTypeArguments(t)[0];
    return cacheResult(interns_->cachedTypes_, key, result);
  }
  // primitives with a `{ then() }` won't be unwrapped/adopted.
  if (allTypesAssignableToKind(getBaseConstraintOrType(t), TypeFlags::Primitive | TypeFlags::Never)) {
    return nullptr;
  }
  Type* thenFunction = getTypeOfPropertyOfType(t, "then");
  if (thenFunction != nullptr && isTypeAny(thenFunction)) {
    return nullptr;
  }
  std::span<Signature* const> thenSignatures;
  if (thenFunction != nullptr) {
    thenSignatures = getSignaturesOfType(thenFunction, SignatureKind::Call);
  }
  if (thenSignatures.empty()) {
    if (errorNode != nullptr) {
      error(errorNode, diagnostics::A_promise_must_have_a_then_method);
    }
    return nullptr;
  }
  Type* thisTypeForError = nullptr;
  std::vector<Signature*> candidates;
  for (Signature* thenSignature : thenSignatures) {
    Type* thisType = getThisTypeOfSignature(thenSignature);
    if (thisType != nullptr && thisType != voidType_ && !isTypeRelatedTo(t, thisType, &subtypeRelation_)) {
      thisTypeForError = thisType;
    } else {
      candidates.push_back(thenSignature);
    }
  }
  if (candidates.empty()) {
    TSPP_ASSERT(thisTypeForError != nullptr, "expected a this type for the error");
    if (thisTypeForErrorOut != nullptr) {
      *thisTypeForErrorOut = thisTypeForError;
    }
    if (errorNode != nullptr) {
      error(errorNode, diagnostics::The_this_context_of_type_0_is_not_assignable_to_method_s_this_of_type_1,
            {typeToString(t), typeToString(thisTypeForError)});
    }
    return nullptr;
  }
  std::vector<Type*> firstParameterTypes;
  for (Signature* candidate : candidates) {
    firstParameterTypes.push_back(getTypeOfFirstParameterOfSignature(candidate));
  }
  Type* onfulfilledParameterType = getTypeWithFacts(getUnionType(firstParameterTypes), TypeFacts::NEUndefinedOrNull);
  if (isTypeAny(onfulfilledParameterType)) {
    return nullptr;
  }
  std::span<Signature* const> onfulfilledParameterSignatures =
      getSignaturesOfType(onfulfilledParameterType, SignatureKind::Call);
  if (onfulfilledParameterSignatures.empty()) {
    if (errorNode != nullptr) {
      error(errorNode, diagnostics::The_first_parameter_of_the_then_method_of_a_promise_must_be_a_callback);
    }
    return nullptr;
  }
  std::vector<Type*> valueTypes;
  for (Signature* s : onfulfilledParameterSignatures) {
    valueTypes.push_back(getTypeOfFirstParameterOfSignature(s));
  }
  Type* result = getUnionTypeEx(valueTypes, UnionReduction::Subtype, nullptr, nullptr);
  return cacheResult(interns_->cachedTypes_, key, result);
}

Type* Checker::getTypeOfFirstParameterOfSignature(Signature* signature) {
  return getTypeOfFirstParameterOfSignatureWithFallback(signature, neverType_);
}

Type* Checker::getTypeOfFirstParameterOfSignatureWithFallback(Signature* signature, Type* fallbackType) {
  if (!signature->parameters.empty()) {
    return getTypeAtPosition(signature, 0);
  }
  return fallbackType;
}

// Gets the "awaited type" of a type, or the error type when it has none. The "awaited type" of an expression is
// its "promised type" if the expression is a Promise-like type; otherwise, it is the type of the expression. This
// is used to reflect the runtime behavior of the `await` keyword.
Type* Checker::checkAwaitedType(Type* t, bool withAlias, ast::Node* errorNode,
                                const diagnostics::Message* diagnosticMessage) {
  Type* awaitedType = withAlias ? getAwaitedTypeEx(t, errorNode, diagnosticMessage, {})
                                : getAwaitedTypeNoAliasEx(t, errorNode, diagnosticMessage, {});
  return awaitedType != nullptr ? awaitedType : errorType_;
}

// Gets the "awaited type" of a type. If the "promised type" is itself a Promise-like, the "promised type" is
// recursively unwrapped until a non-promise type is found.
Type* Checker::getAwaitedType(Type* t) { return getAwaitedTypeEx(t, nullptr, nullptr, {}); }

Type* Checker::getAwaitedTypeEx(Type* t, ast::Node* errorNode, const diagnostics::Message* diagnosticMessage,
                                const std::vector<std::string>& args) {
  Type* awaitedType = getAwaitedTypeNoAliasEx(t, errorNode, diagnosticMessage, args);
  if (awaitedType != nullptr) {
    return createAwaitedTypeIfNeeded(awaitedType);
  }
  return nullptr;
}

// Gets the "awaited type" of a type without introducing an `Awaited<T>` wrapper.
Type* Checker::getAwaitedTypeNoAlias(Type* t) { return getAwaitedTypeNoAliasEx(t, nullptr, nullptr, {}); }

Type* Checker::getAwaitedTypeNoAliasEx(Type* t, ast::Node* errorNode, const diagnostics::Message* diagnosticMessage,
                                       const std::vector<std::string>& args) {
  if (isTypeAny(t)) {
    return t;
  }
  // Go dereferences a nil type here and panics, for example for the missing return type of a sync iterator awaited
  // by `for await`.
  TSPP_ASSERT(t != nullptr, "getAwaitedTypeNoAliasEx of a missing type");
  // If this is already an `Awaited<T>`, just return it. This avoids `Awaited<Awaited<T>>` in higher-order
  if (isAwaitedTypeInstantiation(t)) {
    return t;
  }
  // If we've already cached an awaited type, return a possible `Awaited<T>` for it.
  CachedTypeKey key{CachedTypeKind::AwaitedType, t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  // For a union, get a union of the awaited types of each constituent.
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    if (std::ranges::find(awaitedTypeStack_, t) != awaitedTypeStack_.end()) {
      noteOrderDependence();
      if (errorNode != nullptr) {
        error(
            errorNode,
            diagnostics::Type_is_referenced_directly_or_indirectly_in_the_fulfillment_callback_of_its_own_then_method);
      }
      return nullptr;
    }
    awaitedTypeStack_.push_back(t);
    Type* mapped = mapType(t, [&](Type* m) { return getAwaitedTypeNoAliasEx(m, errorNode, diagnosticMessage, args); });
    awaitedTypeStack_.pop_back();
    // An undefined awaited type is reported by the caller and computed again next time; the lookup above has always
    // treated a cached nullptr as a miss.
    if (mapped != nullptr) {
      mapped = cacheResult(interns_->cachedTypes_, key, mapped);
    }
    return mapped;
  }
  // If `type` is generic and should be wrapped in `Awaited<T>`, return it.
  if (isAwaitedTypeNeeded(t)) {
    return cacheResult(interns_->cachedTypes_, key, t);
  }
  Type* thisTypeForError = nullptr;
  Type* promisedType = getPromisedTypeOfPromiseEx(t, nullptr /*errorNode*/, &thisTypeForError);
  if (promisedType != nullptr) {
    if (t == promisedType || std::ranges::find(awaitedTypeStack_, promisedType) != awaitedTypeStack_.end()) {
      noteOrderDependence();
      // Verify that we don't have a bad actor in the form of a promise whose promised type is the same as the
      // promise type, or a mutually recursive promise. If so, we return undefined as we cannot guess the shape.
      // If this were the actual case in the JavaScript, this Promise would never resolve.
      if (errorNode != nullptr) {
        error(
            errorNode,
            diagnostics::Type_is_referenced_directly_or_indirectly_in_the_fulfillment_callback_of_its_own_then_method);
      }
      return nullptr;
    }
    // Keep track of the type we're about to unwrap to avoid bad recursive promise types.
    awaitedTypeStack_.push_back(t);
    Type* awaitedType = getAwaitedTypeNoAliasEx(promisedType, errorNode, diagnosticMessage, args);
    awaitedTypeStack_.pop_back();
    if (awaitedType == nullptr) {
      return nullptr;
    }
    return cacheResult(interns_->cachedTypes_, key, awaitedType);
  }
  // The type was not a promise, so it could not be unwrapped any further. As long as the type does not have a
  // callable "then" property, it is safe to return the type; otherwise, an error is reported and we return
  // undefined. The "thenable" does not match the minimal definition for a promise; when a Promise/A+-compatible
  // or ES6 promise tries to adopt this value, the promise will never settle.
  if (isThenableType(t)) {
    if (errorNode != nullptr) {
      TSPP_ASSERT(diagnosticMessage != nullptr, "expected a diagnostic for a thenable type");
      ast::DiagnosticPtr diagnostic;
      if (thisTypeForError != nullptr) {
        diagnostic = newDiagnosticForNode(
            errorNode, diagnostics::The_this_context_of_type_0_is_not_assignable_to_method_s_this_of_type_1,
            {typeToString(t), typeToString(thisTypeForError)});
      }
      addDiagnostic(diagnostic != nullptr ? ast::newDiagnosticChain(diagnostic, *diagnosticMessage, args)
                                          : newDiagnosticForNode(errorNode, *diagnosticMessage, args));
    }
    return nullptr;
  }
  return cacheResult(interns_->cachedTypes_, key, t);
}

bool Checker::isAwaitedTypeInstantiation(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Conditional)) {
    ast::Symbol* awaitedSymbol = getGlobalTypeAliasSymbolCached("Awaited", 1, false);
    return awaitedSymbol != nullptr && t->alias != nullptr && t->alias->symbol == awaitedSymbol &&
           t->alias->typeArguments.size() == 1;
  }
  return false;
}

bool Checker::isAwaitedTypeNeeded(Type* t) {
  // If this is already an `Awaited<T>`, we shouldn't wrap it. This helps to avoid `Awaited<Awaited<T>>` in
  // higher-order.
  if (isTypeAny(t) || isAwaitedTypeInstantiation(t)) {
    return false;
  }
  // We only need `Awaited<T>` if `T` contains possibly non-primitive types.
  if (isGenericObjectType(t)) {
    Type* baseConstraint = getBaseConstraintOfType(t);
    // We only need `Awaited<T>` if `T` is a type variable that has no base constraint, or the base constraint of
    // `T` is `any`, `unknown`, `{}`, `object`, or is promise-like.
    if (baseConstraint != nullptr) {
      return core::hasFlag(baseConstraint->flags, TypeFlags::AnyOrUnknown) || isEmptyObjectType(baseConstraint) ||
             someType(baseConstraint, [this](Type* m) { return isThenableType(m); });
    }
    return maybeTypeOfKind(t, TypeFlags::TypeVariable);
  }
  return false;
}

Type* Checker::createAwaitedTypeIfNeeded(Type* t) {
  // We wrap type `T` in `Awaited<T>` based on the following conditions:
  // - `T` is not already an `Awaited<U>`, and
  // - `T` is generic, and
  // - One of the following applies:
  //   - `T` has no base constraint, or
  //   - The base constraint of `T` is `any`, `unknown`, `object`, or `{}`, or
  //   - The base constraint of `T` is an object type with a callable `then` method.
  if (isAwaitedTypeNeeded(t)) {
    if (Type* awaitedType = tryCreateAwaitedType(t); awaitedType != nullptr) {
      return awaitedType;
    }
  }
  return t;
}

Type* Checker::tryCreateAwaitedType(Type* t) {
  // Nothing to do if `Awaited<T>` doesn't exist
  if (ast::Symbol* awaitedSymbol = getGlobalTypeAliasSymbolCached("Awaited", 1, true); awaitedSymbol != nullptr) {
    // Unwrap unions that may contain `Awaited<T>`, otherwise its possible to manufacture an `Awaited<Awaited<T> |
    // U>` where an `Awaited<T | U>` would suffice.
    Type* args[] = {unwrapAwaitedType(t)};
    return getTypeAliasInstantiation(awaitedSymbol, args, nullptr);
  }
  return nullptr;
}

// For a generic `Awaited<T>`, gets `T`.
Type* Checker::unwrapAwaitedType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return mapType(t, [this](Type* m) { return unwrapAwaitedType(m); });
  }
  if (isAwaitedTypeInstantiation(t)) {
    return t->alias->typeArguments[0];
  }
  return t;
}

bool Checker::isThenableType(Type* t) {
  if (allTypesAssignableToKind(getBaseConstraintOrType(t), TypeFlags::Primitive | TypeFlags::Never)) {
    // primitive types cannot be considered "thenable" since they are not objects.
    return false;
  }
  Type* thenFunction = getTypeOfPropertyOfType(t, "then");
  return thenFunction != nullptr &&
         !getSignaturesOfType(getTypeWithFacts(thenFunction, TypeFacts::NEUndefinedOrNull), SignatureKind::Call)
              .empty();
}

Type* Checker::getAwaitedTypeOfPromise(Type* t) { return getAwaitedTypeOfPromiseEx(t, nullptr, nullptr, {}); }

Type* Checker::getAwaitedTypeOfPromiseEx(Type* t, ast::Node* errorNode, const diagnostics::Message* diagnosticMessage,
                                         const std::vector<std::string>& args) {
  if (Type* promisedType = getPromisedTypeOfPromiseEx(t, errorNode, nullptr); promisedType != nullptr) {
    return getAwaitedTypeEx(promisedType, errorNode, diagnosticMessage, args);
  }
  return nullptr;
}

Type* Checker::getNarrowableTypeForReference(Type* t, ast::Node* reference, CheckMode checkMode) {
  if (core::hasFlag(t->flags, TypeFlags::Substitution) &&
      core::hasFlag(t->asSubstitutionType()->constraint->flags, TypeFlags::Unknown)) {
    // Go isNoInferType: a NoInfer<T> type is a substitution type with an unknown constraint.
    t = t->asSubstitutionType()->baseType;
  }
  // When the type of a reference is or contains an instantiable type with a union type constraint, and
  // when the reference is in a constraint position (where it is known we'll obtain the apparent type) or
  // has a contextual type containing no top-level instantiables (meaning constraints will determine
  // assignability), we substitute constraints for all instantiables in the type of the reference to give
  // control flow analysis an opportunity to narrow it further. For example, for a reference of a type
  // parameter type 'T extends string | undefined' with a contextual type 'string', we substitute
  // 'string | undefined' to give control flow analysis the opportunity to narrow to type 'string'.
  bool substituteConstraints = !core::hasFlag(checkMode, CheckMode::Inferential) && someType(t, [this](Type* u) {
    return isGenericTypeWithUnionConstraint(u);
  }) && (isConstraintPosition(t, reference) || hasContextualTypeWithNoGenericTypes(reference, checkMode));
  if (substituteConstraints) {
    return mapType(t, [this](Type* u) { return getBaseConstraintOrType(u); });
  }
  return t;
}

bool Checker::isConstraintPosition(Type* t, ast::Node* node) {
  ast::Node* parent = node->parent;
  // In an element access obj[x], we consider obj to be in a constraint position, except when obj is of
  // a generic type without a nullable constraint and x is a generic type. This is because when both obj
  // and x are of generic types T and K, we want the resulting type to be T[K].
  return ast::isPropertyAccessExpression(parent) || ast::isQualifiedName(parent) ||
         ((ast::isCallExpression(parent) || ast::isNewExpression(parent)) && parent->expression() == node) ||
         (ast::isElementAccessExpression(parent) && parent->expression() == node &&
          !(someType(t, [this](Type* u) { return isGenericTypeWithoutNullableConstraint(u); }) &&
            isGenericIndexType(getTypeOfExpression(parent->asElementAccessExpression()->argumentExpression))));
}

bool Checker::isGenericTypeWithUnionConstraint(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    return std::ranges::any_of(t->types(), [this](Type* u) { return isGenericTypeWithUnionConstraint(u); });
  }
  return core::hasFlag(t->flags, TypeFlags::Instantiable) &&
         core::hasFlag(getBaseConstraintOrType(t)->flags, TypeFlags::Nullable | TypeFlags::Union);
}

bool Checker::isGenericTypeWithoutNullableConstraint(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    return std::ranges::any_of(t->types(), [this](Type* u) { return isGenericTypeWithoutNullableConstraint(u); });
  }
  return core::hasFlag(t->flags, TypeFlags::Instantiable) &&
         !maybeTypeOfKind(getBaseConstraintOrType(t), TypeFlags::Nullable);
}

bool Checker::hasContextualTypeWithNoGenericTypes(ast::Node* node, CheckMode checkMode) {
  // Computing the contextual type for a child of a JSX element involves resolving the type of the
  // element's tag name, so we exclude that here to avoid circularities.
  // If check mode has `CheckMode.RestBindingElement`, we skip binding pattern contextual types,
  // as we want the type of a rest element to be generic when possible.
  if ((ast::isIdentifier(node) || ast::isPropertyAccessExpression(node) || ast::isElementAccessExpression(node)) &&
      !((ast::isJsxOpeningElement(node->parent) || ast::isJsxSelfClosingElement(node->parent)) &&
        node->parent->tagName() == node)) {
    Type* contextualType = getContextualType(node, core::hasFlag(checkMode, CheckMode::RestBindingElement)
                                                       ? ContextFlags::SkipBindingPatterns
                                                       : ContextFlags::None);
    if (contextualType != nullptr) {
      return !isGenericType(contextualType);
    }
  }
  return false;
}

}  // namespace tspp::checker
