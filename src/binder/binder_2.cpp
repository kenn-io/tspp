// Port of tsc/internal/binder/binder.go, part 2: the bind walk and declaration binding.

#include <algorithm>
#include <string>

#include "binder/binder.hpp"
#include "core/assert.hpp"
#include "core/pattern.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"
#include "tspath/path.hpp"

namespace tspp::binder {

namespace diag = diagnostics;

bool Binder::bind(Node* node) {
  if (node == nullptr) {
    return false;
  }
  // Even though in the AST the jsdoc @typedef node belongs to the current node, its symbol might be in the same
  // scope with the current node's symbol. Consider:
  //
  //     /** @typedef {string | number} MyType */
  //     function foo();
  //
  // Here the current node is "foo", which is a container, but the scope of "MyType" should not be inside "foo".
  // Therefore we always bind @typedef before bind the parent node, and skip binding this tag later when binding all
  // the other jsdoc tags.

  // First we bind declaration nodes to a symbol if possible. We'll both create a symbol and then potentially add
  // the symbol to an appropriate symbol table. Possible destination symbol tables are:
  //
  //  1) The 'exports' table of the current container's symbol.
  //  2) The 'members' table of the current container's symbol.
  //  3) The 'locals' table of the current container.
  //
  // However, not all symbols will end up in any of these tables. 'Anonymous' symbols (like TypeLiterals for
  // example) will not be put in any table.
  switch (node->kind) {
    case Kind::Identifier:
      node->asIdentifier()->flowNode = currentFlow;
      checkContextualIdentifier(node);
      break;
    case Kind::ThisKeyword:
    case Kind::SuperKeyword:
      if (node->kind == Kind::ThisKeyword) {
        seenThisKeyword = true;
      }
      node->asKeywordExpression()->flowNode = currentFlow;
      break;
    case Kind::QualifiedName:
      if (currentFlow != nullptr && ast::isPartOfTypeQuery(node)) {
        node->asQualifiedName()->flowNode = currentFlow;
      }
      break;
    case Kind::MetaProperty:
      node->asMetaProperty()->flowNode = currentFlow;
      break;
    case Kind::PrivateIdentifier:
      checkPrivateIdentifier(node);
      break;
    case Kind::PropertyAccessExpression:
    case Kind::ElementAccessExpression:
      if (currentFlow != nullptr && isNarrowableReference(node)) {
        setFlowNode(node, currentFlow);
      }
      break;
    case Kind::BinaryExpression:
      switch (ast::getAssignmentDeclarationKind(node)) {
        case ast::JSDeclarationKind::ModuleExports:
          bindModuleExportsAssignment(node);
          break;
        case ast::JSDeclarationKind::ExportsProperty:
          bindExportsOrObjectDefineProperty(node);
          break;
        case ast::JSDeclarationKind::Property:
          bindExpandoPropertyAssignment(node);
          break;
        case ast::JSDeclarationKind::ThisProperty:
          bindThisPropertyAssignment(node);
          break;
        default:
          break;
      }
      checkStrictModeBinaryExpression(node);
      break;
    case Kind::CatchClause:
      checkStrictModeCatchClause(node);
      break;
    case Kind::DeleteExpression:
      checkStrictModeDeleteExpression(node);
      break;
    case Kind::PostfixUnaryExpression:
      checkStrictModePostfixUnaryExpression(node);
      break;
    case Kind::PrefixUnaryExpression:
      checkStrictModePrefixUnaryExpression(node);
      break;
    case Kind::WithStatement:
      checkStrictModeWithStatement(node);
      break;
    case Kind::LabeledStatement:
      checkStrictModeLabeledStatement(node);
      break;
    case Kind::ThisType:
      seenThisKeyword = true;
      break;
    case Kind::TypeParameter:
      bindTypeParameter(node);
      break;
    case Kind::Parameter:
      bindParameter(node);
      break;
    case Kind::VariableDeclaration:
      bindVariableDeclarationOrBindingElement(node);
      break;
    case Kind::BindingElement:
      node->asBindingElement()->flowNode = currentFlow;
      bindVariableDeclarationOrBindingElement(node);
      break;
    case Kind::PropertyDeclaration:
    case Kind::PropertySignature:
      bindPropertyWorker(node);
      break;
    case Kind::PropertyAssignment:
    case Kind::ShorthandPropertyAssignment:
      bindPropertyOrMethodOrAccessor(node, SymbolFlags::Property, SymbolFlags::PropertyExcludes);
      break;
    case Kind::EnumMember:
      bindPropertyOrMethodOrAccessor(node, SymbolFlags::EnumMember, SymbolFlags::EnumMemberExcludes);
      break;
    case Kind::CallSignature:
    case Kind::ConstructSignature:
    case Kind::IndexSignature:
      declareSymbolAndAddToSymbolTable(node, SymbolFlags::Signature, SymbolFlags::None);
      break;
    case Kind::MethodDeclaration:
    case Kind::MethodSignature:
      bindPropertyOrMethodOrAccessor(
          node, SymbolFlags::Method | getOptionalSymbolFlagForNode(node),
          ast::isObjectLiteralMethod(node) ? SymbolFlags::Value : SymbolFlags::MethodExcludes);
      break;
    case Kind::FunctionDeclaration:
      bindFunctionDeclaration(node);
      break;
    case Kind::Constructor:
      declareSymbolAndAddToSymbolTable(node, SymbolFlags::Constructor, SymbolFlags::None);
      break;
    case Kind::GetAccessor:
      bindPropertyOrMethodOrAccessor(node, SymbolFlags::GetAccessor, SymbolFlags::GetAccessorExcludes);
      break;
    case Kind::SetAccessor:
      bindPropertyOrMethodOrAccessor(node, SymbolFlags::SetAccessor, SymbolFlags::SetAccessorExcludes);
      break;
    case Kind::FunctionType:
    case Kind::ConstructorType:
      bindFunctionOrConstructorType(node);
      break;
    case Kind::TypeLiteral:
    case Kind::MappedType:
      bindAnonymousDeclaration(node, SymbolFlags::TypeLiteral, ast::internalSymbolNameType);
      break;
    case Kind::ObjectLiteralExpression:
      bindAnonymousDeclaration(node, SymbolFlags::ObjectLiteral, ast::internalSymbolNameObject);
      break;
    case Kind::FunctionExpression:
    case Kind::ArrowFunction:
      bindFunctionExpression(node);
      break;
    case Kind::ClassExpression:
    case Kind::ClassDeclaration:
      bindClassLikeDeclaration(node);
      break;
    case Kind::InterfaceDeclaration:
      bindBlockScopedDeclaration(node, SymbolFlags::Interface, SymbolFlags::InterfaceExcludes);
      break;
    case Kind::CallExpression:
      switch (ast::getAssignmentDeclarationKind(node)) {
        case ast::JSDeclarationKind::ObjectDefinePropertyValue:
          bindExpandoPropertyAssignment(node);
          break;
        case ast::JSDeclarationKind::ObjectDefinePropertyExports:
          bindExportsOrObjectDefineProperty(node);
          break;
        default:
          break;
      }
      if (ast::isInJSFile(node)) {
        bindCallExpression(node);
      }
      break;
    case Kind::TypeAliasDeclaration:
      bindBlockScopedDeclaration(node, SymbolFlags::TypeAlias, SymbolFlags::TypeAliasExcludes);
      break;
    case Kind::JSTypeAliasDeclaration:
      // Top-level JSTypeAliasDeclaration nodes are processed in bindContainer
      if (!ast::isSourceFile(blockScopeContainer)) {
        bindBlockScopedDeclaration(node, SymbolFlags::TypeAlias, SymbolFlags::TypeAliasExcludes);
      }
      break;
    case Kind::EnumDeclaration:
      bindEnumDeclaration(node);
      break;
    case Kind::ModuleDeclaration:
      bindModuleDeclaration(node);
      break;
    case Kind::ImportEqualsDeclaration:
    case Kind::NamespaceImport:
    case Kind::ImportSpecifier:
    case Kind::ExportSpecifier:
      declareSymbolAndAddToSymbolTable(node, SymbolFlags::Alias, SymbolFlags::AliasExcludes);
      break;
    case Kind::NamespaceExportDeclaration:
      bindNamespaceExportDeclaration(node);
      break;
    case Kind::ImportClause:
      bindImportClause(node);
      break;
    case Kind::ExportDeclaration:
      bindExportDeclaration(node);
      break;
    case Kind::ExportAssignment:
      bindExportAssignment(node);
      break;
    case Kind::SourceFile:
      bindSourceFileIfExternalModule();
      break;
    case Kind::JsxAttributes:
      bindJsxAttributes(node);
      break;
    case Kind::JsxAttribute:
      bindJsxAttribute(node, SymbolFlags::Property, SymbolFlags::PropertyExcludes);
      break;
    default:
      break;
  }
  // Then we recurse into the children of the node to bind them as well. For certain symbols we do specialized work
  // when we recurse. For example, we'll keep track of the current 'container' node when it changes. This helps us
  // know which symbol table a local should go into for example. Since terminal nodes are known not to have
  // children, as an optimization we don't process those.
  bool thisNodeOrAnySubnodesHasError = core::hasFlag(node->flags, NodeFlags::ThisNodeHasError);
  if (node->kind > ast::LastToken) {
    bool saveSeenParseError = seenParseError;
    seenParseError = false;
    ContainerFlags containerFlags = getContainerFlags(node);
    if (containerFlags == ContainerFlags::None) {
      bindChildren(node);
    } else {
      bindContainer(node, containerFlags);
    }
    if (seenParseError) {
      thisNodeOrAnySubnodesHasError = true;
    }
    seenParseError = saveSeenParseError;
  }
  if (thisNodeOrAnySubnodesHasError) {
    node->flags |= NodeFlags::ThisNodeOrAnySubNodesHasError;
    seenParseError = true;
  }
  return false;
}

void Binder::bindPropertyWorker(Node* node) {
  bool isAutoAccessor = ast::isAutoAccessorPropertyDeclaration(node);
  SymbolFlags includes = isAutoAccessor ? SymbolFlags::Accessor : SymbolFlags::Property;
  SymbolFlags excludes = isAutoAccessor ? SymbolFlags::AccessorExcludes : SymbolFlags::PropertyExcludes;
  bindPropertyOrMethodOrAccessor(node, includes | getOptionalSymbolFlagForNode(node), excludes);
}

void Binder::bindSourceFileIfExternalModule() {
  setExportContextFlag(file);
  if (isExternalOrCommonJSModule()) {
    bindSourceFileAsExternalModule();
  } else if (ast::isJsonSourceFile(file)) {
    bindSourceFileAsExternalModule();
    // Create symbol equivalent for the module.exports = {}
    Symbol* originalSymbol = file->symbol;
    declareSymbol(ast::getExports(file->symbol, arena()), file->symbol, file, SymbolFlags::Property,
                  SymbolFlags::All);
    file->symbol = originalSymbol;
  }
}

void Binder::bindSourceFileAsExternalModule() {
  bindAnonymousDeclaration(file, SymbolFlags::ValueModule,
                           intern("\"" + tspath::removeFileExtension(file->fileName()) + "\""));
}

void Binder::bindModuleDeclaration(Node* node) {
  setExportContextFlag(node);
  if (ast::isAmbientModule(node)) {
    if (ast::hasSyntacticModifier(node, ast::ModifierFlags::Export)) {
      errorOnFirstToken(
          node,
          diag::X_export_modifier_cannot_be_applied_to_ambient_modules_and_module_augmentations_since_they_are_always_visible);
    }
    if (ast::isModuleAugmentationExternal(node)) {
      declareModuleSymbol(node);
    } else {
      Node* name = node->asModuleDeclaration()->name();
      Symbol* symbol = declareSymbolAndAddToSymbolTable(node, SymbolFlags::ValueModule, SymbolFlags::ValueModuleExcludes);
      if (ast::isStringLiteral(name)) {
        Node* attributes = node->asModuleDeclaration()->attributes;
        core::Pattern pattern = core::tryParsePattern(name->text());
        if (!pattern.isValid()) {
          // An invalid pattern - must have multiple wildcards.
          errorOnFirstToken(name, diag::Pattern_0_can_have_at_most_one_Asterisk_character, name->text());
        } else if (pattern.starIndex >= 0) {
          file->patternAmbientModules.push_back(ast::PatternAmbientModule{pattern, symbol});
        } else if (attributes != nullptr) {
          errorOnNode(
              name,
              diag::An_ambient_module_declaration_with_import_attributes_must_use_a_pattern_name_with_an_Asterisk_character);
        }
      }
    }
  } else {
    ast::ModuleInstanceState state = declareModuleSymbol(node);
    if (state != ast::ModuleInstanceState::NonInstantiated) {
      Symbol* symbol = node->declarationData()->symbol;
      // if module was already merged with some function, class or non-const enum, treat it as non-const-enum-only
      bool constEnumOnlyModule =
          !core::hasFlag(symbol->flags(), SymbolFlags::Function | SymbolFlags::Class | SymbolFlags::RegularEnum) &&
          // Current must be `const enum` only
          state == ast::ModuleInstanceState::ConstEnumOnly &&
          // Can't have been set to 'false' in a previous merged symbol. ('undefined' OK)
          !notConstEnumOnlyModules.contains(symbol);
      if (constEnumOnlyModule) {
        symbol->setFlags(symbol->flags() | SymbolFlags::ConstEnumOnlyModule);
      } else {
        symbol->setFlags(symbol->flags() & ~SymbolFlags::ConstEnumOnlyModule);
        notConstEnumOnlyModules.insert(symbol);
      }
    }
  }
}

ast::ModuleInstanceState Binder::declareModuleSymbol(Node* node) {
  ast::ModuleInstanceState state = ast::getModuleInstanceState(node);
  bool instantiated = state != ast::ModuleInstanceState::NonInstantiated;
  declareSymbolAndAddToSymbolTable(node, instantiated ? SymbolFlags::ValueModule : SymbolFlags::NamespaceModule,
                                   instantiated ? SymbolFlags::ValueModuleExcludes
                                                : SymbolFlags::NamespaceModuleExcludes);
  return state;
}

void Binder::bindNamespaceExportDeclaration(Node* node) {
  if (node->modifiers() != nullptr) {
    errorOnNode(node, diag::Modifiers_cannot_appear_here);
  }
  if (!ast::isSourceFile(node->parent)) {
    errorOnNode(node, diag::Global_module_exports_may_only_appear_at_top_level);
  } else if (!ast::isExternalModule(node->parent->asSourceFile())) {
    errorOnNode(node, diag::Global_module_exports_may_only_appear_in_module_files);
  } else if (!node->parent->asSourceFile()->isDeclarationFile) {
    errorOnNode(node, diag::Global_module_exports_may_only_appear_in_declaration_files);
  } else {
    declareSymbol(ast::getSymbolTable(file->globalExports, arena()), file->symbol, node, SymbolFlags::Alias,
                  SymbolFlags::AliasExcludes);
  }
}

void Binder::bindImportClause(Node* node) {
  if (node->asImportClause()->name() != nullptr) {
    declareSymbolAndAddToSymbolTable(node, SymbolFlags::Alias, SymbolFlags::AliasExcludes);
  }
}

void Binder::bindExportDeclaration(Node* node) {
  ast::ExportDeclaration* decl = node->asExportDeclaration();
  Symbol* containerSymbol = container->declarationData() == nullptr ? nullptr : container->declarationData()->symbol;
  if (containerSymbol == nullptr) {
    // Export * in some sort of block construct
    bindAnonymousDeclaration(node, SymbolFlags::ExportStar, getDeclarationName(node));
  } else if (decl->exportClause == nullptr) {
    // All export * declarations are collected in an __export symbol
    declareSymbol(ast::getExports(containerSymbol, arena()), containerSymbol, node, SymbolFlags::ExportStar,
                  SymbolFlags::None);
  } else if (ast::isNamespaceExport(decl->exportClause)) {
    declareSymbol(ast::getExports(containerSymbol, arena()), containerSymbol, decl->exportClause, SymbolFlags::Alias,
                  SymbolFlags::AliasExcludes);
  }
}

void Binder::bindExportAssignment(Node* node) {
  Symbol* containerSymbol = container->declarationData() == nullptr ? nullptr : container->declarationData()->symbol;
  if (containerSymbol == nullptr && ast::isExportAssignment(node)) {
    // Incorrect export assignment in some sort of block construct
    bindAnonymousDeclaration(node, SymbolFlags::Value, getDeclarationName(node));
  } else {
    // If there is an `export default x;` alias declaration, can't `export default` anything else. (In contrast, you
    // can still have `export default function f() {}` and `export default interface I {}`.)
    SymbolFlags flags = ast::expressionIsAlias(node->expression()) ? SymbolFlags::Alias : SymbolFlags::Property;
    Symbol* symbol = declareSymbol(ast::getExports(containerSymbol, arena()), containerSymbol, node, flags,
                                   SymbolFlags::All);
    if (node->asExportAssignment()->isExportEquals) {
      // Ensure export assignments have a ValueDeclaration set.
      setValueDeclaration(symbol, node);
    }
  }
}

void Binder::bindJsxAttributes(Node* node) {
  bindAnonymousDeclaration(node, SymbolFlags::ObjectLiteral, ast::internalSymbolNameJSXAttributes);
}

void Binder::bindJsxAttribute(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes) {
  declareSymbolAndAddToSymbolTable(node, symbolFlags, symbolExcludes);
}

void Binder::setExportContextFlag(Node* node) {
  // A declaration source file or ambient module declaration that contains no export declarations (but possibly
  // regular declarations with export modifiers) is an export context in which declarations are implicitly exported.
  if (core::hasFlag(node->flags, NodeFlags::Ambient) && !hasExportDeclarations(node)) {
    node->flags |= NodeFlags::ExportContext;
  } else {
    node->flags &= ~NodeFlags::ExportContext;
  }
}

bool Binder::hasExportDeclarations(Node* node) {
  std::span<Node* const> statements;
  switch (node->kind) {
    case Kind::SourceFile:
      statements = node->statements();
      break;
    case Kind::ModuleDeclaration: {
      Node* body = node->body();
      if (body != nullptr && ast::isModuleBlock(body)) {
        statements = body->statements();
      }
      break;
    }
    default:
      break;
  }
  return std::any_of(statements.begin(), statements.end(),
                     [](Node* s) { return ast::isExportDeclaration(s) || ast::isExportAssignment(s); });
}

void Binder::bindFunctionExpression(Node* node) {
  if (!file->isDeclarationFile && !core::hasFlag(node->flags, NodeFlags::Ambient) && ast::isAsyncFunction(node)) {
    emitFlags |= NodeFlags::HasAsyncFunctions;
  }
  setFlowNode(node, currentFlow);
  std::string_view bindingName = ast::internalSymbolNameFunction;
  if (ast::isFunctionExpression(node) && node->asFunctionExpression()->name() != nullptr) {
    checkStrictModeFunctionName(node);
    bindingName = node->asFunctionExpression()->name()->text();
  }
  bindAnonymousDeclaration(node, SymbolFlags::Function, bindingName);
}

void Binder::bindCallExpression(Node* node) {
  // We're only inspecting call expressions to detect CommonJS modules, so we can skip this check if we've already
  // seen the module indicator
  if (!seenCommonJSModuleIndicator && ast::isRequireCall(node, false /*requireStringLiteralLikeArgument*/)) {
    setCommonJSModuleIndicator(node);
  }
}

// setCommonJSModuleIndicator reports whether node's file is a CommonJS module, which the parser has already
// determined. The file symbol is created at the first CommonJS construct in the walk, rather than up front, to
// preserve symbol creation order.
bool Binder::setCommonJSModuleIndicator(Node* /*node*/) {
  if (file->commonJSModuleIndicator == nullptr) {
    TSPP_ASSERT(file->externalModuleIndicator != nullptr && file->externalModuleIndicator != file,
                "parser missed a CommonJS module indicator");
    return false;
  }
  if (!seenCommonJSModuleIndicator) {
    seenCommonJSModuleIndicator = true;
    if (file->externalModuleIndicator == nullptr) {
      bindSourceFileAsExternalModule();
    }
  }
  return true;
}

// isExternalOrCommonJSModule is like ast.IsExternalOrCommonJSModule, but a CommonJS file only counts as a module once
// the walk has reached its first CommonJS construct.
bool Binder::isExternalOrCommonJSModule() {
  return file->externalModuleIndicator != nullptr || seenCommonJSModuleIndicator;
}

void Binder::bindClassLikeDeclaration(Node* node) {
  Node* name = node->name();
  if (!core::hasFlag(node->flags, NodeFlags::Ambient)) {
    checkStrictModeEvalOrArguments(node, name);
  }
  switch (node->kind) {
    case Kind::ClassDeclaration:
      bindBlockScopedDeclaration(node, SymbolFlags::Class, SymbolFlags::ClassExcludes);
      break;
    case Kind::ClassExpression: {
      std::string_view nameText = ast::internalSymbolNameClass;
      if (name != nullptr) {
        nameText = name->text();
      }
      bindAnonymousDeclaration(node, SymbolFlags::Class, nameText);
      break;
    }
    default:
      break;
  }
  Symbol* symbol = node->declarationData()->symbol;
  // TypeScript 1.0 spec (April 2014): 8.4
  // Every class automatically contains a static property member named 'prototype', the type of which is an
  // instantiation of the class type with type Any supplied as a type argument for each type parameter. It is an
  // error to explicitly declare a static property member with the name 'prototype'.
  //
  // Note: we check for this here because this class may be merging into a module. The module might have an exported
  // variable called 'prototype'. We can't allow that as that would clash with the built-in 'prototype' for the
  // class.
  Symbol* prototypeSymbol = newSymbol(SymbolFlags::Property | SymbolFlags::Prototype, "prototype");
  Symbol* symbolExport = ast::getExports(symbol, arena())->get(prototypeSymbol->name());
  if (symbolExport != nullptr) {
    errorOnNode(symbolExport->declarations()[0], diag::Duplicate_identifier_0, ast::symbolName(prototypeSymbol));
  }
  ast::getExports(symbol, arena())->set(arena(), prototypeSymbol->name(), prototypeSymbol);
  prototypeSymbol->setParent(symbol);
}

void Binder::bindPropertyOrMethodOrAccessor(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes) {
  if (!file->isDeclarationFile && !core::hasFlag(node->flags, NodeFlags::Ambient) && ast::isAsyncFunction(node)) {
    emitFlags |= NodeFlags::HasAsyncFunctions;
  }
  if (currentFlow != nullptr && ast::isObjectLiteralOrClassExpressionMethodOrAccessor(node)) {
    setFlowNode(node, currentFlow);
  }
  if (ast::hasDynamicName(node)) {
    bindAnonymousDeclaration(node, symbolFlags, ast::internalSymbolNameComputed);
  } else {
    declareSymbolAndAddToSymbolTable(node, symbolFlags, symbolExcludes);
  }
}

void Binder::bindFunctionOrConstructorType(Node* node) {
  // For a given function symbol "<...>(...) => T" we want to generate a symbol identical to the one we would get
  // for: { <...>(...): T }
  //
  // We do that by making an anonymous type literal symbol, and then setting the function symbol as its sole member.
  // To the rest of the system, this symbol will be indistinguishable from an actual type literal symbol you would
  // have gotten had you used the long form.
  Symbol* symbol = newSymbol(SymbolFlags::Signature, getDeclarationName(node));
  addDeclarationToSymbol(symbol, node, SymbolFlags::Signature);
  Symbol* typeLiteralSymbol = newSymbol(SymbolFlags::TypeLiteral, ast::internalSymbolNameType);
  addDeclarationToSymbol(typeLiteralSymbol, node, SymbolFlags::TypeLiteral);
  typeLiteralSymbol->setMembers(ast::newSymbolTable(arena()), arena());
  typeLiteralSymbol->members()->set(arena(), symbol->name(), symbol);
}

void Binder::addLateBoundAssignmentDeclarationToSymbol(Node* node, Symbol* symbol) {
  SymbolTable* exports = ast::getExports(symbol, arena());
  Symbol* assignmentSymbol = exports->get(ast::internalSymbolNameAssignmentDeclaration);
  if (assignmentSymbol == nullptr) {
    assignmentSymbol = newSymbol(SymbolFlags::None, ast::internalSymbolNameAssignmentDeclaration);
    exports->set(arena(), ast::internalSymbolNameAssignmentDeclaration, assignmentSymbol);
  }
  assignmentSymbol->appendDeclaration(arena(), node);
}

void Binder::bindModuleExportsAssignment(Node* node) {
  if (setCommonJSModuleIndicator(node)) {
    Node* containerNode = file;
    SymbolFlags flags =
        ast::expressionIsAlias(node->asBinaryExpression()->right) ? SymbolFlags::Alias : SymbolFlags::Property;
    Symbol* containerSymbol = containerNode->declarationData()->symbol;
    Symbol* symbol = declareSymbol(ast::getExports(containerSymbol, arena()), containerSymbol, node, flags,
                                   SymbolFlags::None);
    setValueDeclaration(symbol, node);
  }
}

void Binder::bindExpandoPropertyAssignment(Node* node) {
  expandoAssignments.push_back(ExpandoAssignmentInfo{node, container, blockScopeContainer});
}

void Binder::bindDeferredExpandoAssignments() {
  // Go ranges over the slice header it read once; bindings appended during the loop are not visited.
  size_t count = expandoAssignments.size();
  for (size_t i = 0; i < count; i++) {
    ExpandoAssignmentInfo info = expandoAssignments[i];
    container = info.container;
    blockScopeContainer = info.blockScopeContainer;
    bindDeferredExpandoAssignment(info.node);
  }
}

// If the given module symbol has an export= symbol, promote exports with a type or namespace meaning from the
// module symbol onto the export= symbol and, if any such exports exist, mark the export= symbol as a namespace
// module.
void Binder::bindCommonJSTypeExports(Symbol* moduleSymbol) {
  SymbolTable* moduleExports = moduleSymbol->exports();
  if (Symbol* exportEquals = ast::symbolTableGet(moduleExports, ast::internalSymbolNameExportEquals);
      exportEquals != nullptr) {
    for (size_t i = 0; i < moduleExports->size(); i++) {
      Symbol* symbol = moduleExports->symbolAt(i);
      if (symbol->name() != ast::internalSymbolNameExportEquals &&
          core::hasFlag(symbol->flags(), SymbolFlags::Type | SymbolFlags::Namespace)) {
        ast::getExports(exportEquals, arena())->set(arena(), symbol->name(), symbol);
        exportEquals->setFlags(exportEquals->flags() | SymbolFlags::NamespaceModule);
      }
    }
  }
}

void Binder::bindDeferredExpandoAssignment(Node* node) {
  Node* parent = getParentOfPropertyAssignment(node);
  Symbol* symbol = lookupEntity(parent, blockScopeContainer);
  if (symbol == nullptr) {
    symbol = lookupEntity(parent, container);
  }
  if (symbol = getInitializerSymbol(symbol); symbol != nullptr) {
    if (ast::hasDynamicName(node)) {
      bindAnonymousDeclaration(node, SymbolFlags::Property | SymbolFlags::Assignment, ast::internalSymbolNameComputed);
      addLateBoundAssignmentDeclarationToSymbol(node, symbol);
    } else {
      // We declare expandos only when there are no non-expando declarations for that name.
      SymbolTable* exports = ast::getExports(symbol, arena());
      if (Symbol* existing = exports->get(getDeclarationName(node));
          existing == nullptr || core::hasFlag(existing->flags(), SymbolFlags::Assignment)) {
        declareSymbol(exports, symbol, node, SymbolFlags::Property | SymbolFlags::Assignment,
                      SymbolFlags::PropertyExcludes);
      }
    }
  }
}

Node* getParentOfPropertyAssignment(Node* node) {
  switch (node->kind) {
    case Kind::BinaryExpression:
      return node->asBinaryExpression()->left->expression();
    case Kind::CallExpression:
      return node->arguments()[0];
    default:
      core::fatal("Unhandled case in getParentOfPropertyAssignment");
  }
}

void Binder::bindExportsOrObjectDefineProperty(Node* node) {
  if (setCommonJSModuleIndicator(node)) {
    Node* containerNode = file;
    SymbolFlags flags = ast::isBinaryExpression(node) && ast::expressionIsAlias(node->asBinaryExpression()->right)
                            ? SymbolFlags::Alias
                            : SymbolFlags::FunctionScopedVariable;
    Symbol* containerSymbol = containerNode->declarationData()->symbol;
    declareSymbol(ast::getExports(containerSymbol, arena()), containerSymbol, node, flags,
                  SymbolFlags::FunctionScopedVariableExcludes);
  }
}

Symbol* getInitializerSymbol(Symbol* symbol) {
  if (symbol == nullptr || symbol->valueDeclaration() == nullptr) {
    return nullptr;
  }
  Node* declaration = symbol->valueDeclaration();
  // For an assignment 'fn.xxx = ...', where 'fn' is a previously declared function or a previously declared const
  // variable initialized with a function expression or arrow function, we add expando property declarations to the
  // function's symbol. This also applies to class expressions in JS files, and empty object literals in JS files
  // when the declaration doesn't have a type annotation.
  if (ast::isFunctionDeclaration(declaration) ||
      (ast::isInJSFile(declaration) && ast::isClassDeclaration(declaration))) {
    return symbol;
  }
  if (ast::isVariableDeclaration(declaration) &&
      (core::hasFlag(declaration->parent->flags, NodeFlags::Const) || ast::isInJSFile(declaration))) {
    Node* initializer = declaration->initializer();
    if (ast::isExpandoInitializer(declaration, initializer)) {
      return initializer->declarationData()->symbol;
    }
  } else if (ast::isBinaryExpression(declaration) && ast::isInJSFile(declaration)) {
    Node* initializer = declaration->asBinaryExpression()->right;
    if (ast::isExpandoInitializer(declaration, initializer)) {
      return initializer->declarationData()->symbol;
    }
  }
  return nullptr;
}

void Binder::bindThisPropertyAssignment(Node* node) {
  if (!ast::isInJSFile(node)) {
    return;
  }
  ast::BinaryExpression* bin = node->asBinaryExpression();
  if ((ast::isPropertyAccessExpression(bin->left) &&
       ast::isPrivateIdentifier(bin->left->asPropertyAccessExpression()->name())) ||
      thisContainer == nullptr) {
    return;
  }
  auto [classSymbol, symbolTable] = getThisClassAndSymbolTable();
  if (symbolTable != nullptr) {
    if (ast::hasDynamicName(node)) {
      declareSymbolEx(symbolTable, classSymbol, node, SymbolFlags::Property, SymbolFlags::None,
                      true /*isReplaceableByMethod*/, true /*isComputedName*/);
      addLateBoundAssignmentDeclarationToSymbol(node, classSymbol);
    } else {
      declareSymbolEx(symbolTable, classSymbol, node, SymbolFlags::Property | SymbolFlags::Assignment,
                      SymbolFlags::None, true /*isReplaceableByMethod*/, false /*isComputedName*/);
    }
  } else if (thisContainer->kind != Kind::FunctionDeclaration && thisContainer->kind != Kind::FunctionExpression) {
    // !!! constructor functions
    core::fatal("Unhandled case in bindThisPropertyAssignment");
  }
}

std::pair<Symbol*, SymbolTable*> Binder::getThisClassAndSymbolTable() {
  Symbol* classSymbol = nullptr;
  SymbolTable* symbolTable = nullptr;
  if (thisContainer == nullptr) {
    return {nullptr, nullptr};
  }
  switch (thisContainer->kind) {
    case Kind::FunctionDeclaration:
    case Kind::FunctionExpression:
      // !!! constructor functions
      break;
    case Kind::Constructor:
    case Kind::PropertyDeclaration:
    case Kind::MethodDeclaration:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::ClassStaticBlockDeclaration:
      // this.property assignment in class member -- bind to the containing class
      classSymbol = thisContainer->parent->declarationData()->symbol;
      if (ast::isStatic(thisContainer)) {
        symbolTable = ast::getExports(classSymbol, arena());
      } else {
        symbolTable = ast::getMembers(classSymbol, arena());
      }
      break;
    default:
      break;
  }
  return {classSymbol, symbolTable};
}

void Binder::bindEnumDeclaration(Node* node) {
  if (ast::isEnumConst(node)) {
    bindBlockScopedDeclaration(node, SymbolFlags::ConstEnum, SymbolFlags::ConstEnumExcludes);
  } else {
    bindBlockScopedDeclaration(node, SymbolFlags::RegularEnum, SymbolFlags::RegularEnumExcludes);
  }
}

void Binder::bindVariableDeclarationOrBindingElement(Node* node) {
  checkStrictModeEvalOrArguments(node, node->name());
  if (Node* name = node->name(); name != nullptr && !ast::isBindingPattern(name)) {
    if (ast::isVariableDeclarationInitializedToRequire(node)) {
      declareSymbolAndAddToSymbolTable(node, SymbolFlags::Alias, SymbolFlags::AliasExcludes);
    } else if (ast::isBlockOrCatchScoped(node)) {
      bindBlockScopedDeclaration(node, SymbolFlags::BlockScopedVariable, SymbolFlags::BlockScopedVariableExcludes);
    } else if (ast::isPartOfParameterDeclaration(node)) {
      // It is safe to walk up parent chain to find whether the node is a destructuring parameter declaration because
      // its parent chain has already been set up, since parents are set before descending into children.
      //
      // If node is a binding element in parameter declaration, we need to use ParameterExcludes. Using
      // ParameterExcludes flag allows the compiler to report an error on duplicate identifiers in Parameter
      // Declaration. For example:
      //      function foo([a,a]) {} // Duplicate Identifier error
      //      function bar(a,a) {}   // Duplicate Identifier error, parameter declaration in this case is handled in
      //                             // bindParameter which correctly set excluded symbols
      declareSymbolAndAddToSymbolTable(node, SymbolFlags::FunctionScopedVariable, SymbolFlags::ParameterExcludes);
    } else {
      declareSymbolAndAddToSymbolTable(node, SymbolFlags::FunctionScopedVariable,
                                       SymbolFlags::FunctionScopedVariableExcludes);
    }
  }
}

void Binder::bindParameter(Node* node) {
  ast::ParameterDeclaration* decl = node->asParameterDeclaration();
  if (!core::hasFlag(node->flags, NodeFlags::Ambient)) {
    // It is a SyntaxError if the identifier eval or arguments appears within a FormalParameterList of a strict mode
    // FunctionLikeDeclaration or FunctionExpression(13.1)
    checkStrictModeEvalOrArguments(node, decl->name());
  }
  if (ast::isBindingPattern(decl->name())) {
    std::span<Node* const> parameters = node->parent->parameters();
    auto it = std::find(parameters.begin(), parameters.end(), node);
    int64_t index = it == parameters.end() ? -1 : it - parameters.begin();
    bindAnonymousDeclaration(node, SymbolFlags::FunctionScopedVariable, intern("__" + std::to_string(index)));
  } else {
    declareSymbolAndAddToSymbolTable(node, SymbolFlags::FunctionScopedVariable, SymbolFlags::ParameterExcludes);
  }
  // If this is a property-parameter, then also declare the property symbol into the containing class.
  if (ast::isParameterPropertyDeclaration(node, node->parent)) {
    Node* classDeclaration = node->parent->parent;
    SymbolFlags flags =
        SymbolFlags::Property | (decl->questionToken != nullptr ? SymbolFlags::Optional : SymbolFlags::None);
    Symbol* classSymbol = classDeclaration->declarationData()->symbol;
    declareSymbol(ast::getMembers(classSymbol, arena()), classSymbol, node, flags, SymbolFlags::PropertyExcludes);
  }
}

void Binder::bindFunctionDeclaration(Node* node) {
  if (!file->isDeclarationFile && !core::hasFlag(node->flags, NodeFlags::Ambient) && ast::isAsyncFunction(node)) {
    emitFlags |= NodeFlags::HasAsyncFunctions;
  }
  checkStrictModeFunctionName(node);
  bindBlockScopedDeclaration(node, SymbolFlags::Function, SymbolFlags::FunctionExcludes);
}

Node* Binder::getInferTypeContainer(Node* node) {
  Node* extendsType = ast::findAncestor(node, [](Node* n) {
    Node* parent = n->parent;
    return parent != nullptr && ast::isConditionalTypeNode(parent) &&
           parent->asConditionalTypeNode()->extendsType == n;
  });
  if (extendsType != nullptr) {
    return extendsType->parent;
  }
  return nullptr;
}

void Binder::bindAnonymousDeclaration(Node* node, SymbolFlags symbolFlags, std::string_view name) {
  Symbol* symbol = newSymbol(symbolFlags, name);
  if (core::hasFlag(symbolFlags, SymbolFlags::EnumMember | SymbolFlags::ClassMember)) {
    symbol->setParent(container->declarationData()->symbol);
  }
  addDeclarationToSymbol(symbol, node, symbolFlags);
}

void Binder::bindBlockScopedDeclaration(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes) {
  switch (blockScopeContainer->kind) {
    case Kind::ModuleDeclaration:
      declareModuleMember(node, symbolFlags, symbolExcludes);
      return;
    case Kind::SourceFile:
      if (isExternalOrCommonJSModule()) {
        declareModuleMember(node, symbolFlags, symbolExcludes);
        return;
      }
      [[fallthrough]];
    default:
      declareSymbol(ast::getLocals(blockScopeContainer, arena()), nullptr /*parent*/, node, symbolFlags,
                    symbolExcludes);
  }
}

void Binder::bindTypeParameter(Node* node) {
  if (node->parent->kind == Kind::InferType) {
    Node* inferContainer = getInferTypeContainer(node->parent);
    if (inferContainer != nullptr) {
      declareSymbol(ast::getLocals(inferContainer, arena()), nullptr /*parent*/, node, SymbolFlags::TypeParameter,
                    SymbolFlags::TypeParameterExcludes);
    } else {
      bindAnonymousDeclaration(node, SymbolFlags::TypeParameter, getDeclarationName(node));
    }
  } else {
    declareSymbolAndAddToSymbolTable(node, SymbolFlags::TypeParameter, SymbolFlags::TypeParameterExcludes);
  }
}

Symbol* Binder::lookupEntity(Node* node, Node* entityContainer) {
  if (ast::isIdentifier(node)) {
    return lookupName(node->text(), entityContainer);
  }
  if (node->expression()->kind == Kind::ThisKeyword) {
    if (SymbolTable* symbolTable = getThisClassAndSymbolTable().second; symbolTable != nullptr) {
      if (Node* name = ast::getElementOrPropertyAccessName(node); name != nullptr) {
        return symbolTable->get(name->text());
      }
    }
    return nullptr;
  }
  if (Symbol* symbol = getInitializerSymbol(lookupEntity(node->expression(), entityContainer));
      symbol != nullptr && symbol->exports() != nullptr) {
    if (Node* name = ast::getElementOrPropertyAccessName(node); name != nullptr) {
      return symbol->exports()->get(name->text());
    }
  }
  return nullptr;
}

Symbol* Binder::lookupName(std::string_view name, Node* nameContainer) {
  if (ast::LocalsContainerBase* localsContainer = nameContainer->localsContainerData(); localsContainer != nullptr) {
    if (Symbol* local = ast::symbolTableGet(localsContainer->locals, name); local != nullptr) {
      return local->exportSymbol() != nullptr ? local->exportSymbol() : local;
    }
  }
  if (ast::DeclarationBase* declaration = nameContainer->declarationData();
      declaration != nullptr && declaration->symbol != nullptr) {
    return ast::symbolTableGet(declaration->symbol->exports(), name);
  }
  return nullptr;
}

// The binder visits every node in the syntax tree so it is a convenient place to perform a single localized check
// for reserved words used as identifiers in strict mode code, as well as `yield` or `await` in [Yield] or [Await]
// contexts, respectively.
void Binder::checkContextualIdentifier(Node* node) {
  // Report error only if there are no parse errors in file
  if (file->diagnostics.empty() && !core::hasFlag(node->flags, NodeFlags::Ambient) &&
      !core::hasFlag(node->flags, NodeFlags::JSDoc) && !ast::isIdentifierName(node)) {
    // strict mode identifiers
    Kind originalKeywordKind = scanner::getIdentifierToken(node->text());
    if (originalKeywordKind == Kind::Identifier) {
      return;
    }
    if (originalKeywordKind >= ast::FirstFutureReservedWord && originalKeywordKind <= ast::LastFutureReservedWord) {
      errorOnNode(node, getStrictModeIdentifierMessage(node), scanner::declarationNameToString(node));
    } else if (originalKeywordKind == Kind::AwaitKeyword) {
      if (ast::isExternalModule(file) && ast::isInTopLevelContext(node)) {
        errorOnNode(node, diag::Identifier_expected_0_is_a_reserved_word_at_the_top_level_of_a_module,
                    scanner::declarationNameToString(node));
      } else if (core::hasFlag(node->flags, NodeFlags::AwaitContext)) {
        errorOnNode(node, diag::Identifier_expected_0_is_a_reserved_word_that_cannot_be_used_here,
                    scanner::declarationNameToString(node));
      }
    } else if (originalKeywordKind == Kind::YieldKeyword && core::hasFlag(node->flags, NodeFlags::YieldContext)) {
      errorOnNode(node, diag::Identifier_expected_0_is_a_reserved_word_that_cannot_be_used_here,
                  scanner::declarationNameToString(node));
    }
  }
}

void Binder::checkPrivateIdentifier(Node* node) {
  if (node->text() == "#constructor") {
    // Report error only if there are no parse errors in file
    if (file->diagnostics.empty()) {
      errorOnNode(node, diag::X_constructor_is_a_reserved_word, scanner::declarationNameToString(node));
    }
  }
}

const diag::Message& Binder::getStrictModeIdentifierMessage(Node* node) {
  // Provide specialized messages to help the user understand why we think they're in strict mode.
  if (ast::getContainingClass(node) != nullptr) {
    return diag::
        Identifier_expected_0_is_a_reserved_word_in_strict_mode_Class_definitions_are_automatically_in_strict_mode;
  }
  if (file->externalModuleIndicator != nullptr) {
    return diag::Identifier_expected_0_is_a_reserved_word_in_strict_mode_Modules_are_automatically_in_strict_mode;
  }
  return diag::Identifier_expected_0_is_a_reserved_word_in_strict_mode;
}

}  // namespace tspp::binder
