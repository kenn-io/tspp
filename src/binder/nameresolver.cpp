// Port of tsc/internal/binder/nameresolver.go.

#include "binder/nameresolver.hpp"

#include <algorithm>
#include <utility>

#include "ast/utilities.hpp"
#include "core/assert.hpp"
#include "core/compileroptions.hpp"
#include "diagnostics/messages.gen.hpp"

namespace tspp::binder {

namespace {

bool isExportDefaultSymbol(ast::Symbol* symbol) {
  return symbol != nullptr && !symbol->declarations().empty() &&
         ast::hasSyntacticModifier(symbol->declarations()[0], ast::ModifierFlags::Default);
}

bool getIsDeferredContext(ast::Node* location, ast::Node* lastLocation) {
  if (location->kind != ast::Kind::ArrowFunction && location->kind != ast::Kind::FunctionExpression) {
    return ast::isTypeQueryNode(location) ||
           ((ast::isFunctionLikeDeclaration(location) ||
             (location->kind == ast::Kind::PropertyDeclaration && !ast::isStatic(location))) &&
            (lastLocation == nullptr || lastLocation != location->name()));
  }
  if (lastLocation != nullptr && lastLocation == location->name()) {
    return false;
  }
  if (location->bodyData()->asteriskToken != nullptr ||
      ast::hasSyntacticModifier(location, ast::ModifierFlags::Async)) {
    return true;
  }
  return ast::getImmediatelyInvokedFunctionExpression(location) == nullptr;
}

bool isTypeParameterSymbolDeclaredInContainer(ast::Symbol* symbol, ast::Node* container) {
  for (ast::Node* decl : symbol->declarations()) {
    if (decl->kind == ast::Kind::TypeParameter && decl->parent == container) {
      return true;
    }
  }
  return false;
}

bool isSelfReferenceLocation(ast::Node* node, ast::Node* lastLocation) {
  switch (node->kind) {
    case ast::Kind::Parameter:
      return lastLocation != nullptr && lastLocation == node->name();
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::ClassDeclaration:
    case ast::Kind::InterfaceDeclaration:
    case ast::Kind::EnumDeclaration:
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
    case ast::Kind::ModuleDeclaration:  // For `namespace N { N; }`
      return true;
    default:
      return false;
  }
}

}  // namespace

ast::Symbol* NameResolver::resolve(ast::Node* location, std::string_view name, ast::SymbolFlags meaning,
                                   const diagnostics::Message* nameNotFoundMessage, bool isUse, bool excludeGlobals) {
  ast::Symbol* result = nullptr;
  ast::Node* lastLocation = nullptr;
  ast::Node* lastSelfReferenceLocation = nullptr;
  ast::Node* propertyWithInvalidInitializer = nullptr;
  ast::Node* associatedDeclarationForContainingInitializerOrBindingName = nullptr;
  bool withinDeferredContext = false;
  ast::Node* grandparent = nullptr;
  ast::Node* originalLocation = location;
  bool nameIsConst = name == "const";

  while (location != nullptr) {
    if (nameIsConst && ast::isConstAssertion(location)) {
      return nullptr;
    }
    if (ast::isModuleOrEnumDeclaration(location) && lastLocation != nullptr && location->name() == lastLocation) {
      lastLocation = location;
      location = location->parent;
    }
    bool isModuleAttributes = ast::isModuleDeclaration(location) &&
                              location->asModuleDeclaration()->attributes != nullptr &&
                              lastLocation == location->asModuleDeclaration()->attributes;
    ast::SymbolTable* locals = ast::nodeLocals(location);
    // Locals of a source file are not in scope (because they get merged into the global symbol table).
    if (locals != nullptr && !ast::isGlobalSourceFile(location)) {
      result = lookup(locals, name, meaning);
      if (result != nullptr) {
        bool useResult = true;
        if (isModuleAttributes) {
          useResult = false;
        } else if (ast::isFunctionLike(location) && lastLocation != nullptr && lastLocation != location->body()) {
          if (core::hasFlag(meaning & result->flags(), ast::SymbolFlags::Type) &&
              lastLocation->kind != ast::Kind::JSDoc) {
            useResult =
                core::hasFlag(result->flags(), ast::SymbolFlags::TypeParameter) &&
                (core::hasFlag(lastLocation->flags, ast::NodeFlags::Synthesized) || lastLocation == location->type() ||
                 lastLocation->kind == ast::Kind::Parameter || lastLocation->kind == ast::Kind::JSDocParameterTag ||
                 lastLocation->kind == ast::Kind::JSDocReturnTag || lastLocation->kind == ast::Kind::TypeParameter);
          }
          if (core::hasFlag(meaning & result->flags(), ast::SymbolFlags::Variable | ast::SymbolFlags::Function)) {
            if (useOuterVariableScopeInParameter(result, location, lastLocation)) {
              useResult = false;
            } else if (core::hasFlag(result->flags(), ast::SymbolFlags::FunctionScopedVariable)) {
              useResult =
                  lastLocation->kind == ast::Kind::Parameter ||
                  core::hasFlag(lastLocation->flags, ast::NodeFlags::Synthesized) ||
                  (lastLocation == location->type() && ast::findAncestor(result->valueDeclaration(), [](ast::Node* n) {
                                                         return ast::isParameterDeclaration(n);
                                                       }) != nullptr);
            }
          }
        } else if (location->kind == ast::Kind::ConditionalType) {
          useResult = lastLocation == location->asConditionalTypeNode()->trueType;
        }
        if (useResult) {
          break;
        }
        result = nullptr;
      }
    }
    withinDeferredContext = withinDeferredContext || getIsDeferredContext(location, lastLocation);
    bool found = false;
    switch (location->kind) {
      case ast::Kind::SourceFile:
        if (!ast::isExternalOrCommonJSModule(location->asSourceFile())) {
          break;
        }
        [[fallthrough]];
      case ast::Kind::ModuleDeclaration: {
        if (isModuleAttributes) {
          break;
        }
        ast::Symbol* moduleSymbol = getSymbolOfDeclaration(location);
        if (moduleSymbol == nullptr) {
          break;
        }
        ast::SymbolTable* moduleExports = moduleSymbol->exports();
        if (ast::isSourceFile(location) ||
            (ast::isModuleDeclaration(location) && core::hasFlag(location->flags, ast::NodeFlags::Ambient) &&
             !ast::isGlobalScopeAugmentation(location))) {
          result = ast::symbolTableGet(moduleExports, ast::internalSymbolNameDefault);
          if (result != nullptr) {
            ast::Symbol* localSymbol = getLocalSymbolForExportDefault(result);
            if (localSymbol != nullptr && core::hasFlag(result->flags(), meaning) && localSymbol->name() == name) {
              found = true;
              break;
            }
            result = nullptr;
          }
          ast::Symbol* moduleExport = ast::symbolTableGet(moduleExports, name);
          if (moduleExport != nullptr && moduleExport->flags() == ast::SymbolFlags::Alias &&
              (ast::getDeclarationOfKind(moduleExport, ast::Kind::ExportSpecifier) != nullptr ||
               ast::getDeclarationOfKind(moduleExport, ast::Kind::NamespaceExport) != nullptr)) {
            break;
          }
        }
        if (name != ast::internalSymbolNameDefault) {
          if (result = lookup(moduleExports, name, meaning & ast::SymbolFlags::ModuleMember); result != nullptr) {
            if (ast::isSourceFile(location) && location->asSourceFile()->commonJSModuleIndicator != nullptr &&
                !core::hasFlag(result->flags(), ast::SymbolFlags::Type)) {
              result = nullptr;
            } else {
              found = true;
              break;
            }
          }
        }
        break;
      }
      case ast::Kind::EnumDeclaration: {
        ast::Symbol* enumSymbol = getSymbolOfDeclaration(location);
        if (enumSymbol == nullptr) {
          break;
        }
        result = lookup(enumSymbol->exports(), name, meaning & ast::SymbolFlags::EnumMember);
        if (result != nullptr) {
          if (nameNotFoundMessage != nullptr && compilerOptions != nullptr &&
              core::getIsolatedModules(*compilerOptions) && !core::hasFlag(location->flags, ast::NodeFlags::Ambient) &&
              ast::getSourceFileOfNode(location) != ast::getSourceFileOfNode(result->valueDeclaration())) {
            std::string_view isolatedModulesLikeFlagName = compilerOptions->verbatimModuleSyntax == core::Tristate::True
                                                               ? "verbatimModuleSyntax"
                                                               : "isolatedModules";
            error(originalLocation,
                  diagnostics::Cannot_access_0_from_another_file_without_qualification_when_1_is_enabled_Use_2_instead,
                  {std::string(name), std::string(isolatedModulesLikeFlagName),
                   std::string(enumSymbol->name()) + "." + std::string(name)});
          }
          found = true;
        }
        break;
      }
      case ast::Kind::PropertyDeclaration:
        if (!ast::isStatic(location)) {
          ast::Node* ctor = ast::findConstructorDeclaration(location->parent);
          if (ctor != nullptr && ast::nodeLocals(ctor) != nullptr) {
            if (lookup(ast::nodeLocals(ctor), name, meaning & ast::SymbolFlags::Value) != nullptr) {
              propertyWithInvalidInitializer = location;
            }
          }
        }
        break;
      case ast::Kind::ClassDeclaration:
      case ast::Kind::ClassExpression:
      case ast::Kind::InterfaceDeclaration: {
        ast::Symbol* declSym = getSymbolOfDeclaration(location);
        result = declSym != nullptr ? lookup(declSym->members(), name, meaning & ast::SymbolFlags::Type) : nullptr;
        if (result != nullptr) {
          if (!isTypeParameterSymbolDeclaredInContainer(result, location)) {
            result = nullptr;
            break;
          }
          if (lastLocation != nullptr && ast::isStatic(lastLocation)) {
            if (nameNotFoundMessage != nullptr) {
              error(originalLocation, diagnostics::Static_members_cannot_reference_class_type_parameters);
            }
            return nullptr;
          }
          found = true;
          break;
        }
        if (ast::isClassExpression(location) && core::hasFlag(meaning, ast::SymbolFlags::Class)) {
          ast::Node* className = location->name();
          if (className != nullptr && name == className->text()) {
            result = ast::nodeSymbol(location);
            found = true;
            break;
          }
        }
        break;
      }
      case ast::Kind::ExpressionWithTypeArguments:
        if (lastLocation == location->expression() && ast::isHeritageClause(location->parent) &&
            location->parent->asHeritageClause()->token == ast::Kind::ExtendsKeyword) {
          ast::Node* container = location->parent->parent;
          if (ast::isClassLike(container)) {
            ast::Symbol* containerSym = getSymbolOfDeclaration(container);
            result = containerSym != nullptr ? lookup(containerSym->members(), name, meaning & ast::SymbolFlags::Type)
                                             : nullptr;
            if (result != nullptr) {
              if (nameNotFoundMessage != nullptr) {
                error(originalLocation, diagnostics::Base_class_expressions_cannot_reference_class_type_parameters);
              }
              return nullptr;
            }
          }
        }
        break;
      case ast::Kind::ComputedPropertyName:
        grandparent = location->parent->parent;
        if (ast::isClassLike(grandparent) || ast::isInterfaceDeclaration(grandparent)) {
          ast::Symbol* gpSym = getSymbolOfDeclaration(grandparent);
          result = gpSym != nullptr ? lookup(gpSym->members(), name, meaning & ast::SymbolFlags::Type) : nullptr;
          if (result != nullptr) {
            if (nameNotFoundMessage != nullptr) {
              error(originalLocation,
                    diagnostics::A_computed_property_name_cannot_reference_a_type_parameter_from_its_containing_type);
            }
            return nullptr;
          }
        }
        break;
      case ast::Kind::MethodDeclaration:
      case ast::Kind::Constructor:
      case ast::Kind::GetAccessor:
      case ast::Kind::SetAccessor:
      case ast::Kind::FunctionDeclaration:
        if (core::hasFlag(meaning, ast::SymbolFlags::Variable) && name == "arguments") {
          result = getArgumentsSymbol();
          found = true;
        }
        break;
      case ast::Kind::FunctionExpression:
        if (core::hasFlag(meaning, ast::SymbolFlags::Variable) && name == "arguments") {
          result = getArgumentsSymbol();
          found = true;
          break;
        }
        if (core::hasFlag(meaning, ast::SymbolFlags::Function)) {
          ast::Node* functionName = location->asFunctionExpression()->name();
          if (functionName != nullptr && name == functionName->text()) {
            result = ast::nodeSymbol(location);
            found = true;
          }
        }
        break;
      case ast::Kind::Decorator:
        if (location->parent != nullptr && location->parent->kind == ast::Kind::Parameter) {
          location = location->parent;
        }
        if (location->parent != nullptr &&
            (ast::isClassElement(location->parent) || location->parent->kind == ast::Kind::ClassDeclaration)) {
          location = location->parent;
        }
        break;
      case ast::Kind::Parameter: {
        ast::ParameterDeclaration* parameterDeclaration = location->asParameterDeclaration();
        if (lastLocation != nullptr &&
            (lastLocation == parameterDeclaration->initializer ||
             (lastLocation == parameterDeclaration->name() && ast::isBindingPattern(lastLocation)))) {
          if (associatedDeclarationForContainingInitializerOrBindingName == nullptr) {
            associatedDeclarationForContainingInitializerOrBindingName = location;
          }
        }
        break;
      }
      case ast::Kind::BindingElement: {
        ast::BindingElement* bindingElement = location->asBindingElement();
        if (lastLocation != nullptr &&
            (lastLocation == bindingElement->initializer ||
             (lastLocation == bindingElement->name() && ast::isBindingPattern(lastLocation)))) {
          if (ast::isPartOfParameterDeclaration(location) &&
              associatedDeclarationForContainingInitializerOrBindingName == nullptr) {
            associatedDeclarationForContainingInitializerOrBindingName = location;
          }
        }
        break;
      }
      case ast::Kind::InferType:
        if (core::hasFlag(meaning, ast::SymbolFlags::TypeParameter)) {
          ast::Node* parameterName = location->asInferTypeNode()->typeParameter->asTypeParameterDeclaration()->name();
          if (parameterName != nullptr && name == parameterName->text()) {
            result = ast::nodeSymbol(location->asInferTypeNode()->typeParameter);
            found = true;
          }
        }
        break;
      case ast::Kind::ExportSpecifier: {
        ast::ExportSpecifier* exportSpecifier = location->asExportSpecifier();
        if (lastLocation != nullptr && lastLocation == exportSpecifier->propertyName &&
            location->parent->parent->moduleSpecifier() != nullptr) {
          location = location->parent->parent->parent;
        }
        break;
      }
      default:
        break;
    }
    if (found) {
      break;
    }
    if (isSelfReferenceLocation(location, lastLocation)) {
      lastSelfReferenceLocation = location;
    }
    lastLocation = location;
    location = location->parent;
  }

  if (isUse && result != nullptr &&
      (lastSelfReferenceLocation == nullptr || result != ast::nodeSymbol(lastSelfReferenceLocation))) {
    if (symbolReferencedFn) {
      symbolReferencedFn(result, meaning);
    }
  }
  if (result == nullptr && !excludeGlobals) {
    result = lookup(globals, name, meaning | ast::SymbolFlags::GlobalLookup);
  }
  if (result == nullptr) {
    if (originalLocation != nullptr && ast::isInJSFile(originalLocation) && originalLocation->parent != nullptr) {
      if (ast::isRequireCall(originalLocation->parent, false /*requireStringLiteralLikeArgument*/)) {
        return requireSymbol;
      }
    }
  }
  if (nameNotFoundMessage != nullptr) {
    if (propertyWithInvalidInitializer != nullptr && onPropertyWithInvalidInitializerFn &&
        onPropertyWithInvalidInitializerFn(originalLocation, name, propertyWithInvalidInitializer, result)) {
      return nullptr;
    }
    if (result == nullptr) {
      if (onFailedToResolveSymbolFn) {
        onFailedToResolveSymbolFn(originalLocation, name, meaning, nameNotFoundMessage);
      }
    } else {
      if (onSuccessfullyResolvedSymbolFn) {
        onSuccessfullyResolvedSymbolFn(originalLocation, result, meaning, lastLocation,
                                       associatedDeclarationForContainingInitializerOrBindingName,
                                       withinDeferredContext);
      }
    }
  }
  return result;
}

bool NameResolver::useOuterVariableScopeInParameter(ast::Symbol* result, ast::Node* location, ast::Node* lastLocation) {
  if (ast::isParameterDeclaration(lastLocation)) {
    ast::Node* body = location->body();
    if (body != nullptr && result->valueDeclaration() != nullptr && result->valueDeclaration()->pos() >= body->pos() &&
        result->valueDeclaration()->end() <= body->end()) {
      ast::Node* functionLocation = location;
      core::Tristate declarationRequiresScopeChange = core::Tristate::Unknown;
      if (getRequiresScopeChangeCacheFn) {
        declarationRequiresScopeChange = getRequiresScopeChangeCacheFn(functionLocation);
      }
      if (declarationRequiresScopeChange == core::Tristate::Unknown) {
        bool anyRequires = std::ranges::any_of(functionLocation->parameters(),
                                               [this](ast::Node* p) { return requiresScopeChange(p); });
        declarationRequiresScopeChange = anyRequires ? core::Tristate::True : core::Tristate::False;
        if (setRequiresScopeChangeCacheFn) {
          setRequiresScopeChangeCacheFn(functionLocation, declarationRequiresScopeChange);
        }
      }
      return declarationRequiresScopeChange != core::Tristate::True;
    }
  }
  return false;
}

bool NameResolver::requiresScopeChange(ast::Node* node) {
  ast::ParameterDeclaration* d = node->asParameterDeclaration();
  return requiresScopeChangeWorker(d->name()) ||
         (d->initializer != nullptr && requiresScopeChangeWorker(d->initializer));
}

bool NameResolver::requiresScopeChangeWorker(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ArrowFunction:
    case ast::Kind::FunctionExpression:
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::Constructor:
      return false;
    case ast::Kind::MethodDeclaration:
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
    case ast::Kind::PropertyAssignment:
      return requiresScopeChangeWorker(node->name());
    case ast::Kind::PropertyDeclaration:
      if (ast::hasStaticModifier(node)) {
        return compilerOptions == nullptr || !core::getEmitStandardClassFields(*compilerOptions);
      }
      return requiresScopeChangeWorker(node->asPropertyDeclaration()->name());
    default:
      if (ast::isNullishCoalesce(node) || ast::isOptionalChain(node)) {
        return compilerOptions != nullptr && core::getEmitScriptTarget(*compilerOptions) < core::ScriptTarget::ES2020;
      }
      if (ast::isBindingElement(node) && node->asBindingElement()->dotDotDotToken != nullptr &&
          ast::isObjectBindingPattern(node->parent)) {
        return compilerOptions != nullptr && core::getEmitScriptTarget(*compilerOptions) < core::ScriptTarget::ES2017;
      }
      if (ast::isTypeNode(node)) {
        return false;
      }
      return node->forEachChild([this](ast::Node* child) { return requiresScopeChangeWorker(child); });
  }
}

void NameResolver::error(ast::Node* location, const diagnostics::Message& message, std::vector<std::string> args) {
  if (errorFn) {
    errorFn(location, message, std::move(args));
  }
}

ast::Symbol* NameResolver::getSymbolOfDeclaration(ast::Node* node) {
  if (getSymbolOfDeclarationFn) {
    return getSymbolOfDeclarationFn(node);
  }
  return ast::nodeSymbol(node);
}

ast::Symbol* NameResolver::lookup(const ast::SymbolTable* symbols, std::string_view name, ast::SymbolFlags meaning) {
  if (lookupFn) {
    return lookupFn(symbols, name, meaning);
  }
  if (meaning != ast::SymbolFlags::None) {
    ast::Symbol* symbol = ast::symbolTableGet(symbols, name);
    if (symbol != nullptr && core::hasFlag(symbol->flags(), meaning)) {
      return symbol;
    }
  }
  return nullptr;
}

ast::Symbol* NameResolver::getArgumentsSymbol() {
  if (argumentsSymbol == nullptr) {
    TSPP_ASSERT(arena != nullptr, "NameResolver requires either argumentsSymbol or arena");
    argumentsSymbol = ast::newSymbol(*arena);
    argumentsSymbol->setName("arguments");
    argumentsSymbol->setFlags(ast::SymbolFlags::Property | ast::SymbolFlags::Transient);
  }
  return argumentsSymbol;
}

ast::Symbol* getLocalSymbolForExportDefault(ast::Symbol* symbol) {
  if (!isExportDefaultSymbol(symbol) || symbol->declarations().empty()) {
    return nullptr;
  }
  for (ast::Node* decl : symbol->declarations()) {
    ast::Symbol* localSymbol = ast::nodeLocalSymbol(decl);
    if (localSymbol != nullptr) {
      return localSymbol;
    }
  }
  return nullptr;
}

}  // namespace tspp::binder
