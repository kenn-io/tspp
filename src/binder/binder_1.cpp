// Port of tsc/internal/binder/binder.go, part 1: entry point, symbol declaration and flow node construction.

#include <string>

#include "binder/binder.hpp"
#include "core/assert.hpp"
#include "core/pattern.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

namespace tspp::binder {

namespace diag = diagnostics;

void bindSourceFile(ast::SourceFile* file) {
  // This is constructed this way to make the compiler "out-line" the function,
  // avoiding most work in the common case where the file has already been bound.
  if (file->isBound()) {
    return;
  }
  file->bindOnce([&] {
    Binder b;
    b.file = file;
    b.unreachableFlow = b.newFlowNode(ast::FlowFlags::Unreachable);
    b.bind(file);
    b.bindDeferredExpandoAssignments();
    file->symbolCount = b.symbolCount;
    file->denseSymbolCount = file->fileUid != 0 && b.symbolCount > 0
                                 ? std::min<uint32_t>(static_cast<uint32_t>(b.symbolCount), ast::kMaxDenseLocalIndex)
                                 : 0;
  });
}

std::string_view Binder::intern(std::string_view text) { return arena().copyString(text); }

Symbol* Binder::newSymbol(SymbolFlags flags, std::string_view name) {
  uint32_t idx = static_cast<uint32_t>(symbolCount++);
  Symbol* result = ast::newSymbol(arena());
  if (file->fileUid != 0 && idx < ast::kMaxDenseLocalIndex) {
    result->id.store(ast::makeDenseKey(file->fileUid, idx), std::memory_order_relaxed);
  }
  result->setFlags(flags);
  result->setName(name);
  return result;
}

// Declares a Symbol for the node and adds it to symbols. Reports errors for conflicting identifier names.
// @param symbolTable - The symbol table which node will be added to.
// @param parent - node's parent declaration.
// @param node - The declaration to be added to the symbol table
// @param includes - The SymbolFlags that node has in addition to its declaration type (eg: export, ambient, etc.)
// @param excludes - The flags which node cannot be declared alongside in a symbol table. Used to report forbidden
// declarations.
Symbol* Binder::declareSymbol(SymbolTable* symbolTable, Symbol* parent, Node* node, SymbolFlags includes,
                              SymbolFlags excludes) {
  return declareSymbolEx(symbolTable, parent, node, includes, excludes, false /*isReplaceableByMethod*/,
                         false /*isComputedName*/);
}

Symbol* Binder::declareSymbolEx(SymbolTable* symbolTable, Symbol* parent, Node* node, SymbolFlags includes,
                                SymbolFlags excludes, bool isReplaceableByMethod, bool isComputedName) {
  TSPP_ASSERT(isComputedName || !ast::hasDynamicName(node), "declareSymbol on a dynamic name");
  bool isDefaultExport =
      ast::hasSyntacticModifier(node, ast::ModifierFlags::Default) ||
      (ast::isExportSpecifier(node) && ast::moduleExportNameIsDefault(node->asExportSpecifier()->name()));
  // The exported symbol for an export default function/class node is always named "default"
  std::string_view name;
  if (isComputedName) {
    name = ast::internalSymbolNameComputed;
  } else if (isDefaultExport && parent != nullptr) {
    name = ast::internalSymbolNameDefault;
  } else {
    name = getDeclarationName(node);
  }
  Symbol* symbol;
  if (name == ast::internalSymbolNameMissing) {
    symbol = newSymbol(SymbolFlags::None, ast::internalSymbolNameMissing);
  } else {
    // Check and see if the symbol table already has a symbol with this name. If not, create a new symbol with this
    // name and add it to the table. Note that we don't give the new symbol any flags *yet*. This ensures that it
    // will not conflict with the 'excludes' flags we pass in.
    //
    // If we do get an existing symbol, see if it conflicts with the new symbol we're creating. For example, a 'var'
    // symbol and a 'class' symbol will conflict within the same symbol table. If we have a conflict, report the
    // issue on each declaration we have for this symbol, and then create a new symbol for this declaration.
    //
    // Note that when properties declared in Javascript constructors (marked by isReplaceableByMethod) conflict with
    // another symbol, the property loses. Always. This allows the common Javascript pattern of overwriting a
    // prototype method with an bound instance method of the same type: `this.method = this.method.bind(this)`
    //
    // If we created a new symbol, either because we didn't have a symbol with this name in the symbol table, or we
    // conflicted with an existing symbol, then just add this node as the sole declaration of the new symbol.
    //
    // Otherwise, we'll be merging into a compatible existing symbol (for example when you have multiple 'vars' with
    // the same name in the same container). In this case just add this node into the declarations list of the
    // symbol.
    symbol = symbolTable->get(name);
    if (symbol == nullptr) {
      symbol = newSymbol(SymbolFlags::None, name);
      symbolTable->set(arena(), name, symbol);
      if (isReplaceableByMethod) {
        symbol->setFlags(symbol->flags() | SymbolFlags::ReplaceableByMethod);
      }
    } else if (isReplaceableByMethod && !core::hasFlag(symbol->flags(), SymbolFlags::ReplaceableByMethod)) {
      // A symbol already exists, so don't add this as a declaration.
      return symbol;
    } else if (core::hasFlag(symbol->flags(), excludes)) {
      if (core::hasFlag(symbol->flags(), SymbolFlags::ReplaceableByMethod)) {
        // Javascript constructor-declared symbols can be discarded in favor of prototype symbols like methods.
        symbol = newSymbol(SymbolFlags::None, name);
        symbolTable->set(arena(), name, symbol);
      } else if (!((core::hasFlag(includes, SymbolFlags::Variable) &&
                    core::hasFlag(symbol->flags(), SymbolFlags::Assignment)) ||
                   (core::hasFlag(includes, SymbolFlags::Assignment) &&
                    core::hasFlag(symbol->flags(), SymbolFlags::Variable)))) {
        // Assignment declarations are allowed to merge with variables, no matter what other flags they have.
        // Report errors every position with duplicate declaration
        // Report errors on previous encountered declarations
        const diag::Message* message;
        if (core::hasFlag(symbol->flags(), SymbolFlags::BlockScopedVariable)) {
          message = &diag::Cannot_redeclare_block_scoped_variable_0;
        } else {
          message = &diag::Duplicate_identifier_0;
        }
        bool messageNeedsName = true;
        if (core::hasFlag(symbol->flags(), SymbolFlags::Enum) || core::hasFlag(includes, SymbolFlags::Enum)) {
          message = &diag::Enum_declarations_can_only_merge_with_namespace_or_other_enum_declarations;
          messageNeedsName = false;
        }
        bool multipleDefaultExports = false;
        if (!symbol->declarations().empty()) {
          // If the current node is a default export of some sort, then check if there are any other default exports
          // that we need to error on. We'll know whether we have other default exports depending on if `symbol`
          // already has a declaration list set.
          if (isDefaultExport) {
            message = &diag::A_module_cannot_have_multiple_default_exports;
            messageNeedsName = false;
            multipleDefaultExports = true;
          } else {
            // This is to properly report an error in the case "export default { }" is after export default of class
            // declaration or function declaration. Error on multiple export default in the following case:
            // 1. multiple export default of class declaration or function declaration by checking NodeFlags.Default
            // 2. multiple export default of export assignment. This one doesn't have NodeFlags.Default on (as
            //    export default doesn't considered as modifiers)
            if (!symbol->declarations().empty() && ast::isExportAssignment(node) &&
                !node->asExportAssignment()->isExportEquals) {
              message = &diag::A_module_cannot_have_multiple_default_exports;
              messageNeedsName = false;
              multipleDefaultExports = true;
            }
          }
        }
        Node* declarationName = ast::getNameOfDeclaration(node);
        if (declarationName == nullptr) {
          declarationName = node;
        }
        ast::DiagnosticPtr d0;
        if (messageNeedsName) {
          d0 = createDiagnosticForNode(declarationName, *message, {std::string(getDisplayName(node))});
        } else {
          d0 = createDiagnosticForNode(declarationName, *message, {});
        }
        if (ast::isTypeAliasDeclaration(node) && ast::nodeIsMissing(node->type()) &&
            ast::hasSyntacticModifier(node, ast::ModifierFlags::Export) &&
            core::hasFlag(symbol->flags(), SymbolFlags::Alias | SymbolFlags::Type | SymbolFlags::Namespace)) {
          // export type T; - may have meant export type { T }?
          d0->addRelatedInfo(createDiagnosticForNode(
              node, diag::Did_you_mean_0,
              {"export type { " + std::string(node->asTypeAliasDeclaration()->name()->text()) + " }"}));
        }
        std::span<Node* const> declarations = symbol->declarations();
        for (size_t index = 0; index < declarations.size(); index++) {
          Node* declaration = declarations[index];
          Node* decl = ast::getNameOfDeclaration(declaration);
          if (decl == nullptr) {
            decl = declaration;
          }
          ast::DiagnosticPtr d;
          if (messageNeedsName) {
            d = createDiagnosticForNode(decl, *message, {std::string(getDisplayName(declaration))});
          } else {
            d = createDiagnosticForNode(decl, *message, {});
          }
          if (multipleDefaultExports) {
            d->addRelatedInfo(createDiagnosticForNode(
                declarationName, index == 0 ? diag::Another_export_default_is_here : diag::X_and_here, {}));
          }
          addDiagnostic(d);
          if (multipleDefaultExports) {
            d0->addRelatedInfo(createDiagnosticForNode(decl, diag::The_first_export_default_is_here, {}));
          }
        }
        addDiagnostic(d0);
        // When get or set accessor conflicts with a non-accessor or an accessor of a different kind, we mark the
        // symbol as a full accessor such that all subsequent declarations are considered conflicting. This for
        // example ensures that a get accessor followed by a non-accessor followed by a set accessor with the same
        // name are all marked as duplicates.
        if (core::hasFlag(symbol->flags(), SymbolFlags::Accessor) &&
            (symbol->flags() & SymbolFlags::Accessor) != (includes & SymbolFlags::Accessor)) {
          symbol->setFlags(symbol->flags() | SymbolFlags::Accessor);
        }
        symbol = newSymbol(SymbolFlags::None, name);
      }
    }
  }
  addDeclarationToSymbol(symbol, node, includes);
  if (symbol->parent() == nullptr) {
    symbol->setParent(parent);
  } else if (symbol->parent() != parent) {
    core::fatal("Existing symbol parent should match new one");
  }
  return symbol;
}

// Should not be called on a declaration with a computed property name, unless it is a well known Symbol.
std::string_view Binder::getDeclarationName(Node* node) {
  if (ast::isExportAssignment(node)) {
    return node->asExportAssignment()->isExportEquals ? ast::internalSymbolNameExportEquals
                                                      : ast::internalSymbolNameDefault;
  }
  Node* name = ast::getNameOfDeclaration(node);
  if (name != nullptr) {
    if (ast::isAmbientModule(node)) {
      std::string_view moduleName = name->text();
      if (ast::isGlobalScopeAugmentation(node)) {
        return ast::internalSymbolNameGlobal;
      }
      if (core::Pattern pattern = core::tryParsePattern(moduleName); pattern.isValid() && pattern.starIndex >= 0) {
        if (Node* attributes = node->asModuleDeclaration()->attributes; attributes != nullptr) {
          return intern(std::string(ast::internalSymbolNamePrefix) + "\"" + std::string(moduleName) + "\"pattern@" +
                        std::to_string(ast::getNodeId(attributes)));
        }
      }
      return intern("\"" + std::string(moduleName) + "\"");
    }
    if (ast::isPrivateIdentifier(name)) {
      // containingClass exists because private names only allowed inside classes
      Node* containingClass = ast::getContainingClass(node);
      if (containingClass == nullptr) {
        // we can get here in cases where there is already a parse error.
        return ast::internalSymbolNameMissing;
      }
      return intern(getSymbolNameForPrivateIdentifier(containingClass->declarationData()->symbol, name->text()));
    }
    if (ast::isPropertyNameLiteral(name) || ast::isJsxNamespacedName(name)) {
      if (ast::isJsxNamespacedName(name)) {
        return intern(name->textString());
      }
      return name->text();
    }
    if (ast::isComputedPropertyName(name)) {
      Node* nameExpression = name->expression();
      // treat computed property names where expression is string/numeric literal as just string/numeric literal
      if (ast::isStringOrNumericLiteralLike(nameExpression)) {
        return nameExpression->text();
      }
      if (ast::isSignedNumericLiteral(nameExpression)) {
        ast::PrefixUnaryExpression* unaryExpression = nameExpression->asPrefixUnaryExpression();
        return intern(std::string(scanner::tokenToString(unaryExpression->operator_)) +
                      std::string(unaryExpression->operand->text()));
      }
      core::fatal("Only computed properties with literal names have declaration names");
    }
    return ast::internalSymbolNameMissing;
  }
  switch (node->kind) {
    case Kind::Constructor:
      return ast::internalSymbolNameConstructor;
    case Kind::FunctionType:
    case Kind::CallSignature:
      return ast::internalSymbolNameCall;
    case Kind::ConstructorType:
    case Kind::ConstructSignature:
      return ast::internalSymbolNameNew;
    case Kind::IndexSignature:
      return ast::internalSymbolNameIndex;
    case Kind::ExportDeclaration:
      return ast::internalSymbolNameExportStar;
    case Kind::SourceFile:
    case Kind::BinaryExpression:
      return ast::internalSymbolNameExportEquals;
    default:
      return ast::internalSymbolNameMissing;
  }
}

std::string Binder::getDisplayName(Node* node) {
  Node* nameNode = node->name();
  if (nameNode != nullptr) {
    return scanner::declarationNameToString(nameNode);
  }
  std::string_view name = getDeclarationName(node);
  if (name != ast::internalSymbolNameMissing) {
    return std::string(name);
  }
  return "(Missing)";
}

std::string getSymbolNameForPrivateIdentifier(Symbol* containingClassSymbol, std::string_view description) {
  return std::string(ast::internalSymbolNamePrefix) + "#" + std::to_string(ast::getSymbolId(containingClassSymbol)) +
         "@" + std::string(description);
}

Symbol* Binder::declareModuleMember(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes) {
  bool hasExportModifier = core::hasFlag(ast::getCombinedModifierFlags(node), ast::ModifierFlags::Export) ||
                           ast::isImplicitlyExportedJSDocDeclaration(node);
  Symbol* containerSymbol = container->declarationData() == nullptr ? nullptr : container->declarationData()->symbol;
  if (core::hasFlag(symbolFlags, SymbolFlags::Alias)) {
    if (node->kind == Kind::ExportSpecifier || (node->kind == Kind::ImportEqualsDeclaration && hasExportModifier)) {
      return declareSymbol(ast::getExports(containerSymbol, arena()), containerSymbol, node, symbolFlags,
                           symbolExcludes);
    }
    return declareSymbol(ast::getLocals(container, arena()), nullptr /*parent*/, node, symbolFlags, symbolExcludes);
  }
  // Exported module members are given 2 symbols: A local symbol that is classified with an ExportValue flag, and an
  // associated export symbol with all the correct flags set on it. There are 2 main reasons:
  //
  //   1. We treat locals and exports of the same name as mutually exclusive within a container. That means the
  //      binder will issue a Duplicate Identifier error if you mix locals and exports with the same name in the same
  //      container.
  //      TODO: Make this a more specific error and decouple it from the exclusion logic.
  //   2. When we checkIdentifier in the checker, we set its resolved symbol to the local symbol, but return the
  //      export symbol (by calling getExportSymbolOfValueSymbolIfExported). That way when the emitter comes back to
  //      it, it knows not to qualify the name if it was found in a containing scope.
  //
  // NOTE: Nested ambient modules always should go to to 'locals' table to prevent their automatic merge during
  //       global merging in the checker. Why? The only case when ambient module is permitted inside another module
  //       is module augmentation and this case is specially handled. Module augmentations should only be merged with
  //       original module definition and should never be merged directly with other augmentation, and the latter
  //       case would be possible if automatic merge is allowed.
  if (!ast::isAmbientModule(node) && (hasExportModifier || core::hasFlag(container->flags, NodeFlags::ExportContext))) {
    if (!ast::isLocalsContainer(container) || (ast::hasSyntacticModifier(node, ast::ModifierFlags::Default) &&
                                               getDeclarationName(node) == ast::internalSymbolNameMissing)) {
      return declareSymbol(ast::getExports(containerSymbol, arena()), containerSymbol, node, symbolFlags,
                           symbolExcludes);
      // No local symbol for an unnamed default!
    }
    SymbolFlags exportKind = SymbolFlags::None;
    if (core::hasFlag(symbolFlags, SymbolFlags::Value)) {
      exportKind = SymbolFlags::ExportValue;
    }
    Symbol* local =
        declareSymbol(ast::getLocals(container, arena()), nullptr /*parent*/, node, exportKind, symbolExcludes);
    Symbol* exportSymbol =
        declareSymbol(ast::getExports(containerSymbol, arena()), containerSymbol, node, symbolFlags, symbolExcludes);
    local->setExportSymbol(exportSymbol, arena());
    node->exportableData()->localSymbol = local;
    return local;
  }
  return declareSymbol(ast::getLocals(container, arena()), nullptr /*parent*/, node, symbolFlags, symbolExcludes);
}

Symbol* Binder::declareClassMember(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes) {
  Symbol* containerSymbol = container->declarationData()->symbol;
  if (ast::isStatic(node)) {
    return declareSymbol(ast::getExports(containerSymbol, arena()), containerSymbol, node, symbolFlags, symbolExcludes);
  }
  return declareSymbol(ast::getMembers(containerSymbol, arena()), containerSymbol, node, symbolFlags, symbolExcludes);
}

Symbol* Binder::declareSourceFileMember(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes) {
  if (ast::isExternalModule(file)) {
    return declareModuleMember(node, symbolFlags, symbolExcludes);
  }
  return declareSymbol(ast::getLocals(file, arena()), nullptr /*parent*/, node, symbolFlags, symbolExcludes);
}

Symbol* Binder::declareSymbolAndAddToSymbolTable(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes) {
  switch (container->kind) {
    case Kind::ModuleDeclaration:
      return declareModuleMember(node, symbolFlags, symbolExcludes);
    case Kind::SourceFile:
      return declareSourceFileMember(node, symbolFlags, symbolExcludes);
    case Kind::ClassExpression:
    case Kind::ClassDeclaration:
      return declareClassMember(node, symbolFlags, symbolExcludes);
    case Kind::EnumDeclaration: {
      Symbol* containerSymbol = container->declarationData()->symbol;
      return declareSymbol(ast::getExports(containerSymbol, arena()), containerSymbol, node, symbolFlags,
                           symbolExcludes);
    }
    case Kind::TypeLiteral:
    case Kind::ObjectLiteralExpression:
    case Kind::InterfaceDeclaration:
    case Kind::JsxAttributes: {
      Symbol* containerSymbol = container->declarationData()->symbol;
      return declareSymbol(ast::getMembers(containerSymbol, arena()), containerSymbol, node, symbolFlags,
                           symbolExcludes);
    }
    case Kind::FunctionType:
    case Kind::ConstructorType:
    case Kind::CallSignature:
    case Kind::ConstructSignature:
    case Kind::IndexSignature:
    case Kind::MethodDeclaration:
    case Kind::MethodSignature:
    case Kind::Constructor:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::FunctionDeclaration:
    case Kind::FunctionExpression:
    case Kind::ArrowFunction:
    case Kind::ClassStaticBlockDeclaration:
    case Kind::TypeAliasDeclaration:
    case Kind::JSTypeAliasDeclaration:
    case Kind::MappedType:
      return declareSymbol(ast::getLocals(container, arena()), nullptr /*parent*/, node, symbolFlags, symbolExcludes);
    default:
      core::fatal("Unhandled case in declareSymbolAndAddToSymbolTable");
  }
}

FlowNode* Binder::newFlowNode(ast::FlowFlags flags) {
  FlowNode* result = arena().make<FlowNode>();
  result->flags = flags;
  return result;
}

FlowNode* Binder::newFlowNodeEx(ast::FlowFlags flags, Node* node, FlowNode* antecedent) {
  FlowNode* result = newFlowNode(flags);
  result->node = node;
  result->antecedent = antecedent;
  return result;
}

FlowLabel* Binder::createLoopLabel() { return newFlowNode(ast::FlowFlags::LoopLabel); }

FlowLabel* Binder::createBranchLabel() { return newFlowNode(ast::FlowFlags::BranchLabel); }

FlowNode* Binder::createReduceLabel(FlowLabel* target, FlowList* antecedents, FlowNode* antecedent) {
  return newFlowNodeEx(ast::FlowFlags::ReduceLabel, ast::newFlowReduceLabelData(arena(), target, antecedents),
                       antecedent);
}

FlowNode* Binder::createFlowCondition(ast::FlowFlags flags, FlowNode* antecedent, Node* expression) {
  if (core::hasFlag(antecedent->flags, ast::FlowFlags::Unreachable)) {
    return antecedent;
  }
  if (expression == nullptr) {
    if (core::hasFlag(flags, ast::FlowFlags::TrueCondition)) {
      return antecedent;
    }
    return unreachableFlow;
  }
  if (((expression->kind == Kind::TrueKeyword && core::hasFlag(flags, ast::FlowFlags::FalseCondition)) ||
       (expression->kind == Kind::FalseKeyword && core::hasFlag(flags, ast::FlowFlags::TrueCondition))) &&
      !ast::isExpressionOfOptionalChainRoot(expression) && !ast::isNullishCoalesce(expression->parent)) {
    return unreachableFlow;
  }
  if (!isNarrowingExpression(expression)) {
    return antecedent;
  }
  setFlowNodeReferenced(antecedent);
  return newFlowNodeEx(flags, expression, antecedent);
}

FlowNode* Binder::createFlowMutation(ast::FlowFlags flags, FlowNode* antecedent, Node* node) {
  setFlowNodeReferenced(antecedent);
  hasFlowEffects = true;
  FlowNode* result = newFlowNodeEx(flags, node, antecedent);
  if (currentExceptionTarget != nullptr) {
    addAntecedent(currentExceptionTarget, result);
  }
  return result;
}

FlowNode* Binder::createFlowSwitchClause(FlowNode* antecedent, Node* switchStatement, int32_t clauseStart,
                                         int32_t clauseEnd) {
  setFlowNodeReferenced(antecedent);
  return newFlowNodeEx(ast::FlowFlags::SwitchClause,
                       ast::newFlowSwitchClauseData(arena(), switchStatement, clauseStart, clauseEnd), antecedent);
}

FlowNode* Binder::createFlowCall(FlowNode* antecedent, Node* node) {
  setFlowNodeReferenced(antecedent);
  hasFlowEffects = true;
  return newFlowNodeEx(ast::FlowFlags::Call, node, antecedent);
}

FlowList* Binder::newFlowList(FlowNode* head, FlowList* tail) {
  FlowList* result = arena().make<FlowList>();
  result->flow = head;
  result->next = tail;
  return result;
}

FlowList* Binder::combineFlowLists(FlowList* head, FlowList* tail) {
  if (head == nullptr) {
    return tail;
  }
  return newFlowList(head->flow, combineFlowLists(head->next, tail));
}

// Go's newSingleDeclaration returns a one-element slice; Symbol::setDeclarations copies it into the arena.

void setFlowNodeReferenced(FlowNode* flow) {
  // On first reference we set the Referenced flag, thereafter we set the Shared flag
  if (!core::hasFlag(flow->flags, ast::FlowFlags::Referenced)) {
    flow->flags |= ast::FlowFlags::Referenced;
  } else {
    flow->flags |= ast::FlowFlags::Shared;
  }
}

void Binder::addAntecedent(FlowLabel* label, FlowNode* antecedent) {
  if (core::hasFlag(antecedent->flags, ast::FlowFlags::Unreachable)) {
    return;
  }
  // If antecedent isn't already on the Antecedents list, add it to the end of the list
  FlowList* last = nullptr;
  for (FlowList* list = label->antecedents; list != nullptr; list = list->next) {
    if (list->flow == antecedent) {
      return;
    }
    last = list;
  }
  if (last == nullptr) {
    label->antecedents = newFlowList(antecedent, nullptr);
  } else {
    last->next = newFlowList(antecedent, nullptr);
  }
  setFlowNodeReferenced(antecedent);
}

FlowNode* Binder::finishFlowLabel(FlowLabel* label) {
  if (label->antecedents == nullptr) {
    return unreachableFlow;
  }
  if (label->antecedents->next == nullptr) {
    return label->antecedents->flow;
  }
  return label;
}

}  // namespace tspp::binder
