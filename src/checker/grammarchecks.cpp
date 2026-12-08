// Port of tsc/internal/checker/grammarchecks.go (functions used so far, in Go order).

#include <algorithm>
#include <string>

#include "binder/binder.hpp"
#include "checker/checker.hpp"
#include "diagnostics/messages.gen.hpp"
#include "jsnum/string.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/util.hpp"

namespace tspp::checker {

namespace {

bool isInitializerStringOrNumberLiteralExpression(ast::Node* expr) {
  return ast::isStringOrNumericLiteralLike(expr) ||
         (expr->kind == ast::Kind::PrefixUnaryExpression &&
          expr->asPrefixUnaryExpression()->operator_ == ast::Kind::MinusToken &&
          expr->asPrefixUnaryExpression()->operand->kind == ast::Kind::NumericLiteral);
}

bool isInitializerBigIntLiteralExpression(ast::Node* expr) {
  if (expr->kind == ast::Kind::BigIntLiteral) {
    return true;
  }
  if (expr->kind == ast::Kind::PrefixUnaryExpression) {
    ast::PrefixUnaryExpression* unaryExpr = expr->asPrefixUnaryExpression();
    return unaryExpr->operator_ == ast::Kind::MinusToken && unaryExpr->operand->kind == ast::Kind::BigIntLiteral;
  }
  return false;
}

}  // namespace

bool Checker::grammarErrorOnFirstToken(ast::Node* node, const diagnostics::Message& message,
                                       std::vector<std::string> args) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  if (!hasParseDiagnostics(sourceFile)) {
    core::TextRange span = scanner::getRangeOfTokenAtPosition(sourceFile, node->pos());
    addDiagnostic(ast::newDiagnostic(sourceFile, span, message, std::move(args)));
    return true;
  }
  return false;
}

bool Checker::grammarErrorAtPos(ast::Node* nodeForSourceFile, int32_t start, int32_t length,
                                const diagnostics::Message& message, std::vector<std::string> args) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(nodeForSourceFile);
  if (!hasParseDiagnostics(sourceFile)) {
    addDiagnostic(ast::newDiagnostic(sourceFile, core::TextRange(start, start + length), message, std::move(args)));
    return true;
  }
  return false;
}

bool Checker::grammarErrorOnNode(ast::Node* node, const diagnostics::Message& message, std::vector<std::string> args) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  if (!hasParseDiagnostics(sourceFile)) {
    error(node, message, std::move(args));
    return true;
  }
  return false;
}

bool Checker::grammarErrorOnNodeSkippedOnNoEmit(ast::Node* node, const diagnostics::Message& message,
                                                std::vector<std::string> args) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  if (!hasParseDiagnostics(sourceFile)) {
    ast::DiagnosticPtr d = newDiagnosticForNode(node, message, std::move(args));
    d->setSkippedOnNoEmit();
    addDiagnostic(std::move(d));
    return true;
  }
  return false;
}

ast::Node* getLastIdentifierOfEntityName(ast::Node* name) {
  if (ast::isQualifiedName(name)) {
    return name->asQualifiedName()->right;
  }
  return name;
}

ast::Node* getIdentifierFromEntityNameExpression(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::Identifier:
      return node;
    case ast::Kind::PropertyAccessExpression:
      return node->asPropertyAccessExpression()->name();
    default:
      return nullptr;
  }
}

bool Checker::checkGrammarRegularExpressionLiteral(ast::RegularExpressionLiteral* node) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  if (!hasParseDiagnostics(sourceFile)) {
    ast::DiagnosticPtr lastError;
    if (regExpScanner_ == nullptr) {
      regExpScanner_ = std::make_unique<scanner::Scanner>();
    }
    regExpScanner_->setScriptTarget(languageVersion_);
    regExpScanner_->setLanguageVariant(sourceFile->languageVariant);
    regExpScanner_->setOnError(
        [&](const diagnostics::Message& message, int32_t start, int32_t length, std::span<const std::string> args) {
          std::vector<std::string> copiedArgs(args.begin(), args.end());
          if (message.category == diagnostics::Category::Message && lastError != nullptr && start == lastError->pos() &&
              length == lastError->len()) {
            lastError->addRelatedInfo(
                ast::newDiagnostic(nullptr, core::TextRange(start, start + length), message, std::move(copiedArgs)));
          } else if (lastError == nullptr || start != lastError->pos()) {
            lastError =
                ast::newDiagnostic(sourceFile, core::TextRange(start, start + length), message, std::move(copiedArgs));
            lastError = addDiagnostic(lastError);
          }
        });
    regExpScanner_->setText(sourceFile->text);
    regExpScanner_->resetTokenState(node->pos());
    regExpScanner_->scan();
    bool tokenIsRegularExpressionLiteral =
        regExpScanner_->reScanSlashToken(true) == ast::Kind::RegularExpressionLiteral;
    regExpScanner_->setText("");
    regExpScanner_->setOnError(nullptr);
    TSPP_ASSERT(tokenIsRegularExpressionLiteral, "Expected RegularExpressionLiteral from reScanSlashToken");
    return lastError != nullptr;
  }
  return false;
}

bool Checker::checkGrammarPrivateIdentifierExpression(ast::Node* privId) {
  if (ast::getContainingClass(privId) == nullptr) {
    return grammarErrorOnNode(privId, diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies);
  }
  if (!ast::isForInStatement(privId->parent)) {
    if (!ast::isExpressionNode(privId)) {
      return grammarErrorOnNode(
          privId,
          diagnostics::
              Private_identifiers_are_only_allowed_in_class_bodies_and_may_only_be_used_as_part_of_a_class_member_declaration_property_access_or_on_the_left_hand_side_of_an_in_expression);
    }
    bool isInOperation = ast::isBinaryExpression(privId->parent) &&
                         privId->parent->asBinaryExpression()->operatorToken->kind == ast::Kind::InKeyword;
    if (getSymbolForPrivateIdentifierExpression(privId) == nullptr && !isInOperation) {
      return grammarErrorOnNode(privId, diagnostics::Cannot_find_name_0, {std::string(privId->text())});
    }
  }
  return false;
}

bool Checker::checkGrammarMappedType(ast::MappedTypeNode* node) {
  if (node->members != nullptr && !node->members->nodes.empty()) {
    return grammarErrorOnNode(node->members->nodes[0],
                              diagnostics::A_mapped_type_may_not_declare_properties_or_methods);
  }
  return false;
}

bool Checker::checkGrammarDecorator(ast::Decorator* decorator) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(decorator);
  if (!hasParseDiagnostics(sourceFile)) {
    ast::Node* node = decorator->expression;
    // DecoratorParenthesizedExpression :
    //   `(` Expression `)`
    if (ast::isParenthesizedExpression(node)) {
      return false;
    }
    bool canHaveCallExpression = true;
    ast::Node* errorNode = nullptr;
    while (true) {
      // Allow TS syntax such as non-null assertions and instantiation expressions
      if (ast::isExpressionWithTypeArguments(node) || ast::isNonNullExpression(node)) {
        node = node->expression();
        continue;
      }
      // DecoratorCallExpression :
      //   DecoratorMemberExpression Arguments
      if (ast::isCallExpression(node)) {
        ast::CallExpression* callExpr = node->asCallExpression();
        if (!canHaveCallExpression) {
          errorNode = node;
        }
        if (callExpr->questionDotToken != nullptr) {
          // Even if we already have an error node, error at the `?.` token since it appears earlier.
          errorNode = callExpr->questionDotToken;
        }
        node = callExpr->expression;
        canHaveCallExpression = false;
        continue;
      }
      // DecoratorMemberExpression :
      //   IdentifierReference
      //   DecoratorMemberExpression `.` IdentifierName
      //   DecoratorMemberExpression `.` PrivateIdentifier
      if (ast::isPropertyAccessExpression(node)) {
        ast::PropertyAccessExpression* propertyAccessExpr = node->asPropertyAccessExpression();
        if (propertyAccessExpr->questionDotToken != nullptr) {
          // Even if we already have an error node, error at the `?.` token since it appears earlier.
          errorNode = propertyAccessExpr->questionDotToken;
        }
        node = propertyAccessExpr->expression;
        canHaveCallExpression = false;
        continue;
      }
      if (!ast::isIdentifier(node)) {
        // Even if we already have an error node, error at this node since it appears earlier.
        errorNode = node;
      }
      break;
    }
    if (errorNode != nullptr) {
      ast::DiagnosticPtr err = error(decorator->expression,
                                     diagnostics::Expression_must_be_enclosed_in_parentheses_to_be_used_as_a_decorator);
      err->addRelatedInfo(newDiagnosticForNode(errorNode, diagnostics::Invalid_syntax_in_decorator));
      return true;
    }
  }
  return false;
}

bool Checker::checkGrammarModifiers(ast::Node* node) {
  if (node->modifiers() == nullptr) {
    return false;
  }
  if (reportObviousDecoratorErrors(node) || reportObviousModifierErrors(node)) {
    return true;
  }
  if (node->kind == ast::Kind::Parameter && node->name() != nullptr && ast::isIdentifier(node->name()) &&
      node->name()->text() == "this") {
    return grammarErrorOnFirstToken(node,
                                    diagnostics::Neither_decorators_nor_modifiers_may_be_applied_to_this_parameters);
  }
  ast::NodeFlags blockScopeKind = ast::NodeFlags::None;
  if (ast::isVariableStatement(node)) {
    blockScopeKind = node->asVariableStatement()->declarationList->flags & ast::NodeFlags::BlockScoped;
  }
  ast::Node* lastStatic = nullptr;
  ast::Node* lastDeclare = nullptr;
  ast::Node* lastAsync = nullptr;
  ast::Node* lastOverride = nullptr;
  ast::Node* firstDecorator = nullptr;
  ast::ModifierFlags flags = ast::ModifierFlags::None;
  bool sawExportBeforeDecorators = false;
  bool hasLeadingDecorators = false;
  for (ast::Node* modifier : node->modifierNodes()) {
    if (ast::isDecorator(modifier)) {
      if (!ast::nodeCanBeDecorated(legacyDecorators_, node, node->parent, node->parent->parent)) {
        if (node->kind == ast::Kind::MethodDeclaration && !ast::nodeIsPresent(node->body())) {
          return grammarErrorOnFirstToken(
              node, diagnostics::A_decorator_can_only_decorate_a_method_implementation_not_an_overload);
        }
        return grammarErrorOnFirstToken(node, diagnostics::Decorators_are_not_valid_here);
      }
      if (legacyDecorators_ && (node->kind == ast::Kind::GetAccessor || node->kind == ast::Kind::SetAccessor)) {
        ast::AllAccessorDeclarations accessors =
            ast::getAllAccessorDeclarationsForDeclaration(node, getSymbolOfDeclaration(node)->declarations());
        if (ast::hasDecorators(accessors.firstAccessor) && node == accessors.secondAccessor) {
          return grammarErrorOnFirstToken(
              node, diagnostics::Decorators_cannot_be_applied_to_multiple_get_Slashset_accessors_of_the_same_name);
        }
      }
      // if we've seen any modifiers aside from `export`, `default`, or another decorator, then this is an invalid
      // position
      if (core::hasFlag(flags, ~(ast::ModifierFlags::ExportDefault | ast::ModifierFlags::Decorator))) {
        return grammarErrorOnNode(modifier, diagnostics::Decorators_are_not_valid_here);
      }
      // if we've already seen leading decorators and leading modifiers, then trailing decorators are an invalid
      // position
      if (hasLeadingDecorators && core::hasFlag(flags, ast::ModifierFlags::Modifier)) {
        TSPP_ASSERT(firstDecorator != nullptr, "Expected firstDecorator to be set");
        ast::SourceFile* sourceFile = ast::getSourceFileOfNode(modifier);
        if (!hasParseDiagnostics(sourceFile)) {
          ast::DiagnosticPtr err = error(
              modifier,
              diagnostics::Decorators_may_not_appear_after_export_or_export_default_if_they_also_appear_before_export);
          err->addRelatedInfo(newDiagnosticForNode(firstDecorator, diagnostics::Decorator_used_before_export_here));
          return true;
        }
        return false;
      }
      flags |= ast::ModifierFlags::Decorator;
      // if we have not yet seen a modifier, then these are leading decorators
      if (!core::hasFlag(flags, ast::ModifierFlags::Modifier)) {
        hasLeadingDecorators = true;
      } else if (core::hasFlag(flags, ast::ModifierFlags::Export)) {
        sawExportBeforeDecorators = true;
      }
      if (firstDecorator == nullptr) {
        firstDecorator = modifier;
      }
      continue;
    }
    if (modifier->kind != ast::Kind::ReadonlyKeyword) {
      if (node->kind == ast::Kind::PropertySignature || node->kind == ast::Kind::MethodSignature) {
        return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_a_type_member,
                                  {std::string(scanner::tokenToString(modifier->kind))});
      }
      if (node->kind == ast::Kind::IndexSignature &&
          (modifier->kind != ast::Kind::StaticKeyword || !ast::isClassLike(node->parent))) {
        return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_an_index_signature,
                                  {std::string(scanner::tokenToString(modifier->kind))});
      }
    }
    if (modifier->kind != ast::Kind::InKeyword && modifier->kind != ast::Kind::OutKeyword &&
        modifier->kind != ast::Kind::ConstKeyword) {
      if (node->kind == ast::Kind::TypeParameter) {
        return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_a_type_parameter,
                                  {std::string(scanner::tokenToString(modifier->kind))});
      }
    }
    switch (modifier->kind) {
      case ast::Kind::ConstKeyword:
        if (node->kind != ast::Kind::EnumDeclaration && node->kind != ast::Kind::TypeParameter) {
          return grammarErrorOnNode(node, diagnostics::A_class_member_cannot_have_the_0_keyword,
                                    {std::string(scanner::tokenToString(ast::Kind::ConstKeyword))});
        }
        if (node->kind == ast::Kind::TypeParameter) {
          ast::Node* parent = node->parent;
          if (!(ast::isFunctionLikeDeclaration(parent) || ast::isClassLike(parent) || ast::isFunctionTypeNode(parent) ||
                ast::isConstructorTypeNode(parent) || ast::isCallSignatureDeclaration(parent) ||
                ast::isConstructSignatureDeclaration(parent) || ast::isMethodSignatureDeclaration(parent))) {
            return grammarErrorOnNode(
                modifier, diagnostics::X_0_modifier_can_only_appear_on_a_type_parameter_of_a_function_method_or_class,
                {std::string(scanner::tokenToString(modifier->kind))});
          }
        }
        break;
      case ast::Kind::OverrideKeyword:
        if (core::hasFlag(flags, ast::ModifierFlags::Override)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_already_seen, {"override"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Ambient)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_1_modifier,
                                    {"override", "declare"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Readonly) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier,
                                    {"override", "readonly"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Accessor) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier,
                                    {"override", "accessor"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Async) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {"override", "async"});
        }
        flags |= ast::ModifierFlags::Override;
        lastOverride = modifier;
        break;
      case ast::Kind::PublicKeyword:
      case ast::Kind::ProtectedKeyword:
      case ast::Kind::PrivateKeyword: {
        std::string text(visibilityToString(ast::modifierToFlag(modifier->kind)));
        if (core::hasFlag(flags, ast::ModifierFlags::AccessibilityModifier)) {
          return grammarErrorOnNode(modifier, diagnostics::Accessibility_modifier_already_seen);
        } else if (core::hasFlag(flags, ast::ModifierFlags::Override) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {text, "override"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Static) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {text, "static"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Accessor) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {text, "accessor"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Readonly) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {text, "readonly"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Async) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {text, "async"});
        } else if (node->parent->kind == ast::Kind::ModuleBlock || node->parent->kind == ast::Kind::SourceFile) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_a_module_or_namespace_element,
                                    {text});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Abstract)) {
          if (modifier->kind == ast::Kind::PrivateKeyword) {
            return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_1_modifier,
                                      {text, "abstract"});
          } else if (!core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
            return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {text, "abstract"});
          }
        } else if (ast::isPrivateIdentifierClassElementDeclaration(node)) {
          return grammarErrorOnNode(modifier,
                                    diagnostics::An_accessibility_modifier_cannot_be_used_with_a_private_identifier);
        }
        flags |= ast::modifierToFlag(modifier->kind);
        break;
      }
      case ast::Kind::StaticKeyword:
        if (core::hasFlag(flags, ast::ModifierFlags::Static)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_already_seen, {"static"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Readonly) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier,
                                    {"static", "readonly"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Async) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {"static", "async"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Accessor) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier,
                                    {"static", "accessor"});
        } else if (node->parent->kind == ast::Kind::ModuleBlock || node->parent->kind == ast::Kind::SourceFile) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_a_module_or_namespace_element,
                                    {"static"});
        } else if (node->kind == ast::Kind::Parameter) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_a_parameter, {"static"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Abstract)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_1_modifier,
                                    {"static", "abstract"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Override) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier,
                                    {"static", "override"});
        }
        flags |= ast::ModifierFlags::Static;
        lastStatic = modifier;
        break;
      case ast::Kind::AccessorKeyword:
        if (core::hasFlag(flags, ast::ModifierFlags::Accessor)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_already_seen, {"accessor"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Readonly)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_1_modifier,
                                    {"accessor", "readonly"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Ambient)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_1_modifier,
                                    {"accessor", "declare"});
        } else if (node->kind != ast::Kind::PropertyDeclaration) {
          return grammarErrorOnNode(modifier,
                                    diagnostics::X_accessor_modifier_can_only_appear_on_a_property_declaration);
        }
        flags |= ast::ModifierFlags::Accessor;
        break;
      case ast::Kind::ReadonlyKeyword:
        if (core::hasFlag(flags, ast::ModifierFlags::Readonly)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_already_seen, {"readonly"});
        } else if (node->kind != ast::Kind::PropertyDeclaration && node->kind != ast::Kind::PropertySignature &&
                   node->kind != ast::Kind::IndexSignature && node->kind != ast::Kind::Parameter) {
          return grammarErrorOnNode(
              modifier, diagnostics::X_readonly_modifier_can_only_appear_on_a_property_declaration_or_index_signature);
        } else if (core::hasFlag(flags, ast::ModifierFlags::Accessor)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_1_modifier,
                                    {"readonly", "accessor"});
        }
        flags |= ast::ModifierFlags::Readonly;
        break;
      case ast::Kind::ExportKeyword:
        if (compilerOptions_.verbatimModuleSyntax == core::Tristate::True &&
            !core::hasFlag(node->flags, ast::NodeFlags::Ambient) && node->kind != ast::Kind::TypeAliasDeclaration &&
            node->kind != ast::Kind::InterfaceDeclaration && node->kind != ast::Kind::ModuleDeclaration &&
            node->parent->kind == ast::Kind::SourceFile &&
            program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) == core::ModuleKind::CommonJS) {
          return grammarErrorOnNode(
              modifier,
              diagnostics::
                  A_top_level_export_modifier_cannot_be_used_on_value_declarations_in_a_CommonJS_module_when_verbatimModuleSyntax_is_enabled);
        }
        if (core::hasFlag(flags, ast::ModifierFlags::Export)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_already_seen, {"export"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Ambient) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {"export", "declare"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Abstract) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier,
                                    {"export", "abstract"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Async) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {"export", "async"});
        } else if (ast::isClassLike(node->parent) && !ast::isJSTypeAliasDeclaration(node)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_class_elements_of_this_kind,
                                    {"export"});
        } else if (node->kind == ast::Kind::Parameter) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_a_parameter, {"export"});
        } else if (blockScopeKind == ast::NodeFlags::Using) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_a_using_declaration,
                                    {"export"});
        } else if (blockScopeKind == ast::NodeFlags::AwaitUsing) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_an_await_using_declaration,
                                    {"export"});
        }
        flags |= ast::ModifierFlags::Export;
        break;
      case ast::Kind::DefaultKeyword: {
        ast::Node* container = node->parent->kind == ast::Kind::SourceFile ? node->parent : node->parent->parent;
        if (container->kind == ast::Kind::ModuleDeclaration && !ast::isAmbientModule(container)) {
          return grammarErrorOnNode(modifier,
                                    diagnostics::A_default_export_can_only_be_used_in_an_ECMAScript_style_module);
        } else if (blockScopeKind == ast::NodeFlags::Using) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_a_using_declaration,
                                    {"default"});
        } else if (blockScopeKind == ast::NodeFlags::AwaitUsing) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_an_await_using_declaration,
                                    {"default"});
        } else if (!core::hasFlag(flags, ast::ModifierFlags::Export) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {"export", "default"});
        } else if (sawExportBeforeDecorators) {
          return grammarErrorOnNode(firstDecorator, diagnostics::Decorators_are_not_valid_here);
        }
        flags |= ast::ModifierFlags::Default;
        break;
      }
      case ast::Kind::DeclareKeyword:
        if (core::hasFlag(flags, ast::ModifierFlags::Ambient)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_already_seen, {"declare"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Abstract) &&
                   !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier,
                                    {"declare", "abstract"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Async)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_in_an_ambient_context,
                                    {"async"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Override)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_in_an_ambient_context,
                                    {"override"});
        } else if (ast::isClassLike(node->parent) && !ast::isPropertyDeclaration(node)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_class_elements_of_this_kind,
                                    {"declare"});
        } else if (node->kind == ast::Kind::Parameter) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_a_parameter, {"declare"});
        } else if (blockScopeKind == ast::NodeFlags::Using) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_a_using_declaration,
                                    {"declare"});
        } else if (blockScopeKind == ast::NodeFlags::AwaitUsing) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_an_await_using_declaration,
                                    {"declare"});
        } else if (core::hasFlag(node->parent->flags, ast::NodeFlags::Ambient) &&
                   node->parent->kind == ast::Kind::ModuleBlock) {
          return grammarErrorOnNode(modifier,
                                    diagnostics::A_declare_modifier_cannot_be_used_in_an_already_ambient_context);
        } else if (ast::isPrivateIdentifierClassElementDeclaration(node)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_a_private_identifier,
                                    {"declare"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Accessor)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_1_modifier,
                                    {"declare", "accessor"});
        }
        flags |= ast::ModifierFlags::Ambient;
        lastDeclare = modifier;
        break;
      case ast::Kind::AbstractKeyword:
        if (core::hasFlag(flags, ast::ModifierFlags::Abstract)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_already_seen, {"abstract"});
        }
        if (node->kind != ast::Kind::ClassDeclaration && node->kind != ast::Kind::ConstructorType) {
          if (node->kind != ast::Kind::MethodDeclaration && node->kind != ast::Kind::PropertyDeclaration &&
              node->kind != ast::Kind::GetAccessor && node->kind != ast::Kind::SetAccessor) {
            return grammarErrorOnNode(
                modifier, diagnostics::X_abstract_modifier_can_only_appear_on_a_class_method_or_property_declaration);
          }
          if (!(node->parent->kind == ast::Kind::ClassDeclaration &&
                ast::hasSyntacticModifier(node->parent, ast::ModifierFlags::Abstract))) {
            return grammarErrorOnNode(modifier,
                                      node->kind == ast::Kind::PropertyDeclaration
                                          ? diagnostics::Abstract_properties_can_only_appear_within_an_abstract_class
                                          : diagnostics::Abstract_methods_can_only_appear_within_an_abstract_class);
          }
          if (core::hasFlag(flags, ast::ModifierFlags::Static)) {
            return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_1_modifier,
                                      {"static", "abstract"});
          }
          if (core::hasFlag(flags, ast::ModifierFlags::Private)) {
            return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_1_modifier,
                                      {"private", "abstract"});
          }
          if (core::hasFlag(flags, ast::ModifierFlags::Async) && lastAsync != nullptr) {
            return grammarErrorOnNode(lastAsync, diagnostics::X_0_modifier_cannot_be_used_with_1_modifier,
                                      {"async", "abstract"});
          }
          if (core::hasFlag(flags, ast::ModifierFlags::Override) &&
              !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
            return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier,
                                      {"abstract", "override"});
          }
          if (core::hasFlag(flags, ast::ModifierFlags::Accessor) &&
              !core::hasFlag(modifier->flags, ast::NodeFlags::Reparsed)) {
            return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier,
                                      {"abstract", "accessor"});
          }
        }
        if (ast::Node* name = node->name(); name != nullptr && name->kind == ast::Kind::PrivateIdentifier) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_a_private_identifier,
                                    {"abstract"});
        }
        flags |= ast::ModifierFlags::Abstract;
        break;
      case ast::Kind::AsyncKeyword:
        if (core::hasFlag(flags, ast::ModifierFlags::Async)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_already_seen, {"async"});
        } else if (core::hasFlag(flags, ast::ModifierFlags::Ambient) ||
                   core::hasFlag(node->parent->flags, ast::NodeFlags::Ambient)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_in_an_ambient_context,
                                    {"async"});
        } else if (node->kind == ast::Kind::Parameter) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_appear_on_a_parameter, {"async"});
        }
        if (core::hasFlag(flags, ast::ModifierFlags::Abstract)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_cannot_be_used_with_1_modifier,
                                    {"async", "abstract"});
        }
        flags |= ast::ModifierFlags::Async;
        lastAsync = modifier;
        break;
      case ast::Kind::InKeyword:
      case ast::Kind::OutKeyword: {
        ast::ModifierFlags inOutFlag =
            modifier->kind == ast::Kind::InKeyword ? ast::ModifierFlags::In : ast::ModifierFlags::Out;
        std::string inOutText = modifier->kind == ast::Kind::InKeyword ? "in" : "out";
        ast::Node* parent = node->parent;
        if (node->kind != ast::Kind::TypeParameter ||
            (parent != nullptr && !(ast::isInterfaceDeclaration(parent) || ast::isClassLike(parent) ||
                                    ast::isTypeOrJSTypeAliasDeclaration(parent)))) {
          return grammarErrorOnNode(
              modifier,
              diagnostics::X_0_modifier_can_only_appear_on_a_type_parameter_of_a_class_interface_or_type_alias,
              {inOutText});
        }
        if (core::hasFlag(flags, inOutFlag)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_already_seen, {inOutText});
        }
        if (core::hasFlag(inOutFlag, ast::ModifierFlags::In) && core::hasFlag(flags, ast::ModifierFlags::Out)) {
          return grammarErrorOnNode(modifier, diagnostics::X_0_modifier_must_precede_1_modifier, {"in", "out"});
        }
        flags |= inOutFlag;
        break;
      }
      default:
        break;
    }
  }

  if (node->kind == ast::Kind::Constructor) {
    if (core::hasFlag(flags, ast::ModifierFlags::Static)) {
      return grammarErrorOnNode(lastStatic, diagnostics::X_0_modifier_cannot_appear_on_a_constructor_declaration,
                                {"static"});
    }
    if (core::hasFlag(flags, ast::ModifierFlags::Override)) {
      return grammarErrorOnNode(lastOverride, diagnostics::X_0_modifier_cannot_appear_on_a_constructor_declaration,
                                {"override"});
    }
    if (core::hasFlag(flags, ast::ModifierFlags::Async)) {
      return grammarErrorOnNode(lastAsync, diagnostics::X_0_modifier_cannot_appear_on_a_constructor_declaration,
                                {"async"});
    }
    return false;
  } else if ((node->kind == ast::Kind::ImportDeclaration || node->kind == ast::Kind::JSImportDeclaration ||
              node->kind == ast::Kind::ImportEqualsDeclaration) &&
             core::hasFlag(flags, ast::ModifierFlags::Ambient)) {
    return grammarErrorOnNode(lastDeclare, diagnostics::A_0_modifier_cannot_be_used_with_an_import_declaration,
                              {"declare"});
  } else if (node->kind == ast::Kind::Parameter &&
             core::hasFlag(flags, ast::ModifierFlags::ParameterPropertyModifier) &&
             ast::isBindingPattern(node->name())) {
    return grammarErrorOnNode(node, diagnostics::A_parameter_property_may_not_be_declared_using_a_binding_pattern);
  } else if (node->kind == ast::Kind::Parameter &&
             core::hasFlag(flags, ast::ModifierFlags::ParameterPropertyModifier) &&
             node->asParameterDeclaration()->dotDotDotToken != nullptr) {
    return grammarErrorOnNode(node, diagnostics::A_parameter_property_cannot_be_declared_using_a_rest_parameter);
  }
  if (core::hasFlag(flags, ast::ModifierFlags::Async)) {
    return checkGrammarAsyncModifier(node, lastAsync);
  }
  return false;
}

bool Checker::reportObviousModifierErrors(ast::Node* node) {
  ast::Node* modifier = findFirstIllegalModifier(node);
  if (modifier == nullptr) {
    return false;
  }
  return grammarErrorOnFirstToken(modifier, diagnostics::Modifiers_cannot_appear_here);
}

ast::Node* Checker::findFirstModifierExcept(ast::Node* node, ast::Kind allowedModifier) {
  for (ast::Node* m : node->modifierNodes()) {
    if (ast::isModifier(m)) {
      return m->kind != allowedModifier ? m : nullptr;
    }
  }
  return nullptr;
}

ast::Node* Checker::findFirstIllegalModifier(ast::Node* node) {
  auto findFirstModifier = [](ast::Node* n) -> ast::Node* {
    for (ast::Node* m : n->modifierNodes()) {
      if (ast::isModifier(m)) {
        return m;
      }
    }
    return nullptr;
  };
  switch (node->kind) {
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
    case ast::Kind::Constructor:
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
    case ast::Kind::MethodDeclaration:
    case ast::Kind::MethodSignature:
    case ast::Kind::IndexSignature:
    case ast::Kind::ModuleDeclaration:
    case ast::Kind::ImportDeclaration:
    case ast::Kind::JSImportDeclaration:
    case ast::Kind::ImportEqualsDeclaration:
    case ast::Kind::ExportDeclaration:
    case ast::Kind::ExportAssignment:
    case ast::Kind::FunctionExpression:
    case ast::Kind::ArrowFunction:
    case ast::Kind::Parameter:
    case ast::Kind::TypeParameter:
    case ast::Kind::JSTypeAliasDeclaration:
      return nullptr;
    case ast::Kind::ClassStaticBlockDeclaration:
    case ast::Kind::PropertyAssignment:
    case ast::Kind::ShorthandPropertyAssignment:
    case ast::Kind::NamespaceExportDeclaration:
    case ast::Kind::MissingDeclaration:
      return findFirstModifier(node);
    default:
      if (node->parent->kind == ast::Kind::ModuleBlock || node->parent->kind == ast::Kind::SourceFile) {
        return nullptr;
      }
      switch (node->kind) {
        case ast::Kind::FunctionDeclaration:
          return findFirstModifierExcept(node, ast::Kind::AsyncKeyword);
        case ast::Kind::ClassDeclaration:
        case ast::Kind::ConstructorType:
          return findFirstModifierExcept(node, ast::Kind::AbstractKeyword);
        case ast::Kind::ClassExpression:
        case ast::Kind::InterfaceDeclaration:
        case ast::Kind::TypeAliasDeclaration:
          return findFirstModifier(node);
        case ast::Kind::VariableStatement:
          if (core::hasFlag(node->asVariableStatement()->declarationList->flags, ast::NodeFlags::Using)) {
            return findFirstModifierExcept(node, ast::Kind::AwaitKeyword);
          }
          return findFirstModifier(node);
        case ast::Kind::EnumDeclaration:
          return findFirstModifierExcept(node, ast::Kind::ConstKeyword);
        default:
          core::fatal("Unhandled case in findFirstIllegalModifier");
      }
  }
}

bool Checker::reportObviousDecoratorErrors(ast::Node* node) {
  ast::Node* decorator = findFirstIllegalDecorator(node);
  if (decorator == nullptr) {
    return false;
  }
  return grammarErrorOnFirstToken(decorator, diagnostics::Decorators_are_not_valid_here);
}

ast::Node* Checker::findFirstIllegalDecorator(ast::Node* node) {
  if (ast::canHaveIllegalDecorators(node)) {
    for (ast::Node* m : node->modifierNodes()) {
      if (ast::isDecorator(m)) {
        return m;
      }
    }
  }
  return nullptr;
}

bool Checker::checkGrammarAsyncModifier(ast::Node* node, ast::Node* asyncModifier) {
  switch (node->kind) {
    case ast::Kind::MethodDeclaration:
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::FunctionExpression:
    case ast::Kind::ArrowFunction:
      return false;
    default:
      return grammarErrorOnNode(asyncModifier, diagnostics::X_0_modifier_cannot_be_used_here, {"async"});
  }
}

bool Checker::checkGrammarForDisallowedTrailingComma(ast::NodeList* list, const diagnostics::Message& diag) {
  if (list != nullptr && list->hasTrailingComma()) {
    return grammarErrorAtPos(list->nodes[0], list->end() - 1, 1, diag);
  }
  return false;
}

bool Checker::checkGrammarForAtLeastOneTypeArgument(ast::Node* node, ast::NodeList* typeArguments) {
  if (typeArguments != nullptr && typeArguments->nodes.empty()) {
    ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
    int32_t start = typeArguments->pos() - 1;
    int32_t end = scanner::skipTrivia(sourceFile->text, typeArguments->end()) + 1;
    return grammarErrorAtPos(sourceFile, start, end - start, diagnostics::Type_argument_list_cannot_be_empty);
  }
  return false;
}

bool Checker::checkGrammarTaggedTemplateChain(ast::Node* node) {
  if (node->asTaggedTemplateExpression()->questionDotToken != nullptr ||
      core::hasFlag(node->flags, ast::NodeFlags::OptionalChain)) {
    return grammarErrorOnNode(node->asTaggedTemplateExpression()->template_,
                              diagnostics::Tagged_template_expressions_are_not_permitted_in_an_optional_chain);
  }
  return false;
}

bool Checker::checkGrammarTypeArguments(ast::Node* node, ast::NodeList* typeArguments) {
  return checkGrammarForDisallowedTrailingComma(typeArguments, diagnostics::Trailing_comma_not_allowed) ||
         checkGrammarForAtLeastOneTypeArgument(node, typeArguments);
}

bool Checker::isInitializerSimpleLiteralEnumReference(ast::Node* expr) {
  if (ast::isPropertyAccessExpression(expr)) {
    return core::hasFlag(checkExpressionCached(expr)->flags, TypeFlags::EnumLike);
  }
  if (ast::isElementAccessExpression(expr)) {
    auto* elementAccess = expr->asElementAccessExpression();
    return isInitializerStringOrNumberLiteralExpression(elementAccess->argumentExpression) &&
           ast::isEntityNameExpression(elementAccess->expression) &&
           core::hasFlag(checkExpressionCached(expr)->flags, TypeFlags::EnumLike);
  }
  return false;
}

bool Checker::checkGrammarTopLevelElementForRequiredDeclareModifier(ast::Node* node) {
  if (node->kind == ast::Kind::InterfaceDeclaration || node->kind == ast::Kind::TypeAliasDeclaration ||
      node->kind == ast::Kind::ImportDeclaration || node->kind == ast::Kind::JSImportDeclaration ||
      node->kind == ast::Kind::ImportEqualsDeclaration || node->kind == ast::Kind::ExportDeclaration ||
      node->kind == ast::Kind::ExportAssignment || node->kind == ast::Kind::NamespaceExportDeclaration ||
      ast::hasSyntacticModifier(
          node, ast::ModifierFlags::Ambient | ast::ModifierFlags::Export | ast::ModifierFlags::Default)) {
    return false;
  }
  return grammarErrorOnFirstToken(
      node, diagnostics::Top_level_declarations_in_d_ts_files_must_start_with_either_a_declare_or_export_modifier);
}

bool Checker::checkGrammarTopLevelElementsForRequiredDeclareModifier(ast::SourceFile* file) {
  if (file->statements == nullptr) {
    return false;
  }
  for (ast::Node* decl : file->statements->nodes) {
    if (ast::isDeclarationNode(decl) || decl->kind == ast::Kind::VariableStatement) {
      if (checkGrammarTopLevelElementForRequiredDeclareModifier(decl)) {
        return true;
      }
    }
  }
  return false;
}

bool Checker::checkGrammarSourceFile(ast::SourceFile* node) {
  return core::hasFlag(node->flags, ast::NodeFlags::Ambient) &&
         checkGrammarTopLevelElementsForRequiredDeclareModifier(node);
}

bool Checker::checkGrammarBindingElement(ast::Node* node) {
  ast::BindingElement* element = node->asBindingElement();
  if (element->dotDotDotToken != nullptr) {
    ast::NodeList* elements = node->parent->elementList();
    if (node != elements->nodes.back()) {
      return grammarErrorOnNode(node, diagnostics::A_rest_element_must_be_last_in_a_destructuring_pattern);
    }
    checkGrammarForDisallowedTrailingComma(
        elements, diagnostics::A_rest_parameter_or_binding_pattern_may_not_have_a_trailing_comma);
    if (element->propertyName != nullptr) {
      return grammarErrorOnNode(node->name(), diagnostics::A_rest_element_cannot_have_a_property_name);
    }
  }
  if (element->dotDotDotToken != nullptr && element->initializer != nullptr) {
    // Error on equals token which immediately precedes the initializer
    return grammarErrorAtPos(node, element->initializer->pos() - 1, 1,
                             diagnostics::A_rest_element_cannot_have_an_initializer);
  }
  return false;
}

bool Checker::checkGrammarVariableDeclaration(ast::VariableDeclaration* node) {
  ast::NodeFlags nodeFlags = getCombinedNodeFlagsCached(node);
  ast::NodeFlags blockScopeKind = nodeFlags & ast::NodeFlags::BlockScoped;
  if (ast::isBindingPattern(node->name())) {
    if (blockScopeKind == ast::NodeFlags::AwaitUsing) {
      return grammarErrorOnNode(node, diagnostics::X_0_declarations_may_not_have_binding_patterns, {"await using"});
    }
    if (blockScopeKind == ast::NodeFlags::Using) {
      return grammarErrorOnNode(node, diagnostics::X_0_declarations_may_not_have_binding_patterns, {"using"});
    }
  }

  if (node->parent->parent->kind != ast::Kind::ForInStatement &&
      node->parent->parent->kind != ast::Kind::ForOfStatement) {
    if (core::hasFlag(nodeFlags, ast::NodeFlags::Ambient)) {
      checkAmbientInitializer(node);
    } else if (node->initializer == nullptr) {
      if (ast::isBindingPattern(node->name()) && !ast::isBindingPattern(node->parent)) {
        return grammarErrorOnNode(node, diagnostics::A_destructuring_declaration_must_have_an_initializer);
      }
      if (blockScopeKind == ast::NodeFlags::AwaitUsing) {
        return grammarErrorOnNode(node, diagnostics::X_0_declarations_must_be_initialized, {"await using"});
      }
      if (blockScopeKind == ast::NodeFlags::Using) {
        return grammarErrorOnNode(node, diagnostics::X_0_declarations_must_be_initialized, {"using"});
      }
      if (blockScopeKind == ast::NodeFlags::Const) {
        return grammarErrorOnNode(node, diagnostics::X_0_declarations_must_be_initialized, {"const"});
      }
    }
  }

  if (node->exclamationToken != nullptr &&
      (node->parent->parent->kind != ast::Kind::VariableStatement || node->type == nullptr ||
       node->initializer != nullptr || core::hasFlag(nodeFlags, ast::NodeFlags::Ambient))) {
    const diagnostics::Message* message =
        &diagnostics::A_definite_assignment_assertion_is_not_permitted_in_this_context;
    if (node->initializer != nullptr) {
      message = &diagnostics::Declarations_with_initializers_cannot_also_have_definite_assignment_assertions;
    } else if (node->type == nullptr) {
      message = &diagnostics::Declarations_with_definite_assignment_assertions_must_also_have_type_annotations;
    }
    return grammarErrorOnNode(node->exclamationToken, *message);
  }

  if (program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) < core::ModuleKind::System &&
      !core::hasFlag(node->parent->parent->flags, ast::NodeFlags::Ambient) &&
      ast::hasSyntacticModifier(node->parent->parent, ast::ModifierFlags::Export)) {
    checkGrammarForEsModuleMarkerInBindingName(node->name());
  }

  return blockScopeKind != ast::NodeFlags::None && checkGrammarNameInLetOrConstDeclarations(node->name());
}

bool Checker::checkGrammarForEsModuleMarkerInBindingName(ast::Node* name) {
  if (ast::isIdentifier(name)) {
    if (name->text() == "__esModule") {
      return grammarErrorOnNodeSkippedOnNoEmit(
          name,
          diagnostics::
              Identifier_expected_esModule_is_reserved_as_an_exported_marker_when_transforming_ECMAScript_modules);
    }
  } else {
    for (ast::Node* element : name->elements()) {
      if (element->name() != nullptr) {
        return checkGrammarForEsModuleMarkerInBindingName(element->name());
      }
    }
  }
  return false;
}

bool Checker::checkGrammarNameInLetOrConstDeclarations(ast::Node* name) {
  if (name->kind == ast::Kind::Identifier) {
    if (name->text() == "let") {
      return grammarErrorOnNode(name,
                                diagnostics::X_let_is_not_allowed_to_be_used_as_a_name_in_let_or_const_declarations);
    }
  } else {
    for (ast::Node* element : name->elements()) {
      ast::BindingElement* bindingElement = element->asBindingElement();
      if (bindingElement->name() != nullptr) {
        checkGrammarNameInLetOrConstDeclarations(bindingElement->name());
      }
    }
  }
  return false;
}

bool Checker::checkGrammarVariableDeclarationList(ast::VariableDeclarationList* declarationList) {
  ast::NodeList* declarations = declarationList->declarations;
  if (checkGrammarForDisallowedTrailingComma(declarations, diagnostics::Trailing_comma_not_allowed)) {
    return true;
  }

  if (declarations->nodes.empty()) {
    return grammarErrorAtPos(declarationList, declarations->pos(), declarations->end() - declarations->pos(),
                             diagnostics::Variable_declaration_list_cannot_be_empty);
  }

  ast::NodeFlags blockScopeFlags = declarationList->flags & ast::NodeFlags::BlockScoped;
  if (blockScopeFlags == ast::NodeFlags::Using || blockScopeFlags == ast::NodeFlags::AwaitUsing) {
    if (ast::isForInStatement(declarationList->parent)) {
      return grammarErrorOnNode(
          declarationList,
          blockScopeFlags == ast::NodeFlags::Using
              ? diagnostics::The_left_hand_side_of_a_for_in_statement_cannot_be_a_using_declaration
              : diagnostics::The_left_hand_side_of_a_for_in_statement_cannot_be_an_await_using_declaration);
    }
    if (core::hasFlag(declarationList->flags, ast::NodeFlags::Ambient)) {
      return grammarErrorOnNode(declarationList,
                                blockScopeFlags == ast::NodeFlags::Using
                                    ? diagnostics::X_using_declarations_are_not_allowed_in_ambient_contexts
                                    : diagnostics::X_await_using_declarations_are_not_allowed_in_ambient_contexts);
    }
    if (ast::isVariableStatement(declarationList->parent) &&
        (ast::isCaseClause(declarationList->parent->parent) || ast::isDefaultClause(declarationList->parent->parent))) {
      return grammarErrorOnNode(
          declarationList,
          blockScopeFlags == ast::NodeFlags::Using
              ? diagnostics::
                    X_using_declarations_are_not_allowed_in_case_or_default_clauses_unless_contained_within_a_block
              : diagnostics::
                    X_await_using_declarations_are_not_allowed_in_case_or_default_clauses_unless_contained_within_a_block);
    }
  }

  if (blockScopeFlags == ast::NodeFlags::AwaitUsing) {
    return checkGrammarAwaitOrAwaitUsing(declarationList);
  }

  return false;
}

// The module/target part of Go checkGrammarAwaitOrAwaitUsing and checkGrammarForInOrForOfStatement: a top-level
// await needs a module kind that supports it and ES2017 or later. CommonJS files under the node module kinds get
// their own error.
void Checker::reportTopLevelAwaitModuleOrTarget(ast::SourceFile* sourceFile,
                                                core::FunctionRef<core::TextRange()> getSpan,
                                                const diagnostics::Message& message, bool useNodeRange,
                                                ast::Node* node) {
  auto report = [&](const diagnostics::Message& m) {
    if (useNodeRange) {
      addDiagnostic(newDiagnosticForNode(node, m));
    } else {
      addDiagnostic(ast::newDiagnostic(sourceFile, getSpan(), m));
    }
  };
  switch (moduleKind_) {
    case core::ModuleKind::Node16:
    case core::ModuleKind::Node18:
    case core::ModuleKind::Node20:
    case core::ModuleKind::NodeNext: {
      const ast::SourceFileMetaData& meta = program_.getSourceFileMetaData(sourceFile->parseOptions.pathKey);
      if (meta.impliedNodeFormat == core::ModuleKind::CommonJS) {
        report(diagnostics::The_current_file_is_a_CommonJS_module_and_cannot_use_await_at_the_top_level);
        return;
      }
      [[fallthrough]];
    }
    case core::ModuleKind::ES2022:
    case core::ModuleKind::ESNext:
    case core::ModuleKind::Preserve:
    case core::ModuleKind::System:
      if (languageVersion_ >= core::ScriptTarget::ES2017) {
        return;
      }
      [[fallthrough]];
    default:
      report(message);
  }
}

bool Checker::checkGrammarAwaitOrAwaitUsing(ast::Node* node) {
  // Grammar checking
  bool hasError = false;
  ast::Node* container = getContainingFunctionOrClassStaticBlock(node);
  if (container != nullptr && ast::isClassStaticBlockDeclaration(container)) {
    // NOTE: We report this regardless as to whether there are parse diagnostics.
    error(node, ast::isAwaitExpression(node)
                    ? diagnostics::X_await_expression_cannot_be_used_inside_a_class_static_block
                    : diagnostics::X_await_using_statements_cannot_be_used_inside_a_class_static_block);
    hasError = true;
  } else if (!core::hasFlag(node->flags, ast::NodeFlags::AwaitContext)) {
    if (ast::isInTopLevelContext(node)) {
      ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
      if (!hasParseDiagnostics(sourceFile)) {
        auto span = [&]() { return scanner::getRangeOfTokenAtPosition(sourceFile, node->pos()); };
        if (!ast::isEffectiveExternalModule(sourceFile, compilerOptions_)) {
          addDiagnostic(ast::newDiagnostic(
              sourceFile, span(),
              ast::isAwaitExpression(node)
                  ? diagnostics::
                        X_await_expressions_are_only_allowed_at_the_top_level_of_a_file_when_that_file_is_a_module_but_this_file_has_no_imports_or_exports_Consider_adding_an_empty_export_to_make_this_file_a_module
                  : diagnostics::
                        X_await_using_statements_are_only_allowed_at_the_top_level_of_a_file_when_that_file_is_a_module_but_this_file_has_no_imports_or_exports_Consider_adding_an_empty_export_to_make_this_file_a_module));
          hasError = true;
        }
        const ast::SourceFileMetaData& meta = program_.getSourceFileMetaData(sourceFile->parseOptions.pathKey);
        bool commonJS = (moduleKind_ == core::ModuleKind::Node16 || moduleKind_ == core::ModuleKind::Node18 ||
                         moduleKind_ == core::ModuleKind::Node20 || moduleKind_ == core::ModuleKind::NodeNext) &&
                        meta.impliedNodeFormat == core::ModuleKind::CommonJS;
        bool supported = !commonJS &&
                         (moduleKind_ == core::ModuleKind::Node16 || moduleKind_ == core::ModuleKind::Node18 ||
                          moduleKind_ == core::ModuleKind::Node20 || moduleKind_ == core::ModuleKind::NodeNext ||
                          moduleKind_ == core::ModuleKind::ES2022 || moduleKind_ == core::ModuleKind::ESNext ||
                          moduleKind_ == core::ModuleKind::Preserve || moduleKind_ == core::ModuleKind::System) &&
                         languageVersion_ >= core::ScriptTarget::ES2017;
        if (commonJS) {
          addDiagnostic(ast::newDiagnostic(
              sourceFile, span(),
              diagnostics::The_current_file_is_a_CommonJS_module_and_cannot_use_await_at_the_top_level));
          hasError = true;
        } else if (!supported) {
          addDiagnostic(ast::newDiagnostic(
              sourceFile, span(),
              ast::isAwaitExpression(node)
                  ? diagnostics::
                        Top_level_await_expressions_are_only_allowed_when_the_module_option_is_set_to_es2022_esnext_system_node16_node18_node20_nodenext_or_preserve_and_the_target_option_is_set_to_es2017_or_higher
                  : diagnostics::
                        Top_level_await_using_statements_are_only_allowed_when_the_module_option_is_set_to_es2022_esnext_system_node16_node18_node20_nodenext_or_preserve_and_the_target_option_is_set_to_es2017_or_higher));
          hasError = true;
        }
      }
    } else {
      // use of 'await' in non-async function
      ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
      if (!hasParseDiagnostics(sourceFile)) {
        core::TextRange span = scanner::getRangeOfTokenAtPosition(sourceFile, node->pos());
        ast::DiagnosticPtr diagnostic = ast::newDiagnostic(
            sourceFile, span,
            ast::isAwaitExpression(node)
                ? diagnostics::
                      X_await_expressions_are_only_allowed_within_async_functions_and_at_the_top_levels_of_modules
                : diagnostics::
                      X_await_using_statements_are_only_allowed_within_async_functions_and_at_the_top_levels_of_modules);
        if (container != nullptr && container->kind != ast::Kind::Constructor &&
            !ast::hasSyntacticModifier(container, ast::ModifierFlags::Async)) {
          diagnostic->addRelatedInfo(
              newDiagnosticForNode(container, diagnostics::Did_you_mean_to_mark_this_function_as_async));
        }
        addDiagnostic(std::move(diagnostic));
        hasError = true;
      }
    }
  }
  if (ast::isAwaitExpression(node) && isInParameterInitializerBeforeContainingFunction(node)) {
    // NOTE: We report this regardless as to whether there are parse diagnostics.
    error(node, diagnostics::X_await_expressions_cannot_be_used_in_a_parameter_initializer);
    hasError = true;
  }
  return hasError;
}

bool Checker::checkGrammarYieldExpression(ast::Node* node) {
  bool hasError = false;
  if (!core::hasFlag(node->flags, ast::NodeFlags::YieldContext)) {
    grammarErrorOnFirstToken(node, diagnostics::A_yield_expression_is_only_allowed_in_a_generator_body);
    hasError = true;
  }
  if (isInParameterInitializerBeforeContainingFunction(node)) {
    error(node, diagnostics::X_yield_expressions_cannot_be_used_in_a_parameter_initializer);
    hasError = true;
  }
  return hasError;
}

bool Checker::checkGrammarForDisallowedBlockScopedVariableStatement(ast::VariableStatement* node) {
  if (!containerAllowsBlockScopedVariable(node->parent)) {
    ast::NodeFlags blockScopeKind = getCombinedNodeFlagsCached(node->declarationList) & ast::NodeFlags::BlockScoped;
    if (blockScopeKind != ast::NodeFlags::None) {
      std::string keyword;
      if (blockScopeKind == ast::NodeFlags::Let) {
        keyword = "let";
      } else if (blockScopeKind == ast::NodeFlags::Const) {
        keyword = "const";
      } else if (blockScopeKind == ast::NodeFlags::Using) {
        keyword = "using";
      } else if (blockScopeKind == ast::NodeFlags::AwaitUsing) {
        keyword = "await using";
      } else {
        core::fatal("Unknown BlockScope flag");
      }
      error(node, diagnostics::X_0_declarations_can_only_be_declared_inside_a_block, {std::move(keyword)});
    }
  }
  return false;
}

bool Checker::containerAllowsBlockScopedVariable(ast::Node* parent) {
  switch (parent->kind) {
    case ast::Kind::IfStatement:
    case ast::Kind::DoStatement:
    case ast::Kind::WhileStatement:
    case ast::Kind::WithStatement:
    case ast::Kind::ForStatement:
    case ast::Kind::ForInStatement:
    case ast::Kind::ForOfStatement:
      return false;
    case ast::Kind::LabeledStatement:
      return containerAllowsBlockScopedVariable(parent->parent);
    default:
      return true;
  }
}

bool Checker::checkAmbientInitializer(ast::Node* node) {
  ast::Node* initializer = nullptr;
  ast::Node* typeNode = nullptr;
  switch (node->kind) {
    case ast::Kind::VariableDeclaration: {
      ast::VariableDeclaration* varDecl = node->asVariableDeclaration();
      initializer = varDecl->initializer;
      typeNode = varDecl->type;
      break;
    }
    case ast::Kind::PropertyDeclaration: {
      ast::PropertyDeclaration* propDecl = node->asPropertyDeclaration();
      initializer = propDecl->initializer;
      typeNode = propDecl->type;
      break;
    }
    case ast::Kind::PropertySignature: {
      ast::PropertySignatureDeclaration* propSig = node->asPropertySignatureDeclaration();
      initializer = propSig->initializer;
      typeNode = propSig->type;
      break;
    }
    default:
      core::fatal("Unexpected node kind in checkAmbientInitializer");
  }

  if (initializer != nullptr) {
    bool isEnumRef = isInitializerSimpleLiteralEnumReference(initializer);
    bool isInvalidInitializer =
        !(isInitializerStringOrNumberLiteralExpression(initializer) || isEnumRef ||
          initializer->kind == ast::Kind::TrueKeyword || initializer->kind == ast::Kind::FalseKeyword ||
          isInitializerBigIntLiteralExpression(initializer));
    bool isConstOrReadonly = isDeclarationReadonly(node) || (ast::isVariableDeclaration(node) && isVarConstLike(node));
    if (isConstOrReadonly && typeNode == nullptr) {
      if (isInvalidInitializer) {
        return grammarErrorOnNode(
            initializer,
            diagnostics::
                A_const_initializer_in_an_ambient_context_must_be_a_string_or_numeric_literal_or_literal_enum_reference);
      }
    } else {
      return grammarErrorOnNode(initializer, diagnostics::Initializers_are_not_allowed_in_ambient_contexts);
    }
  }
  return false;
}

bool Checker::checkGrammarStatementInAmbientContext(ast::Node* node) {
  if (core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
    NodeLinks* links = nodeLinks_.get(node);
    if (!links->hasReportedStatementInAmbientContext &&
        (ast::isFunctionLike(node->parent) || ast::isAccessor(node->parent))) {
      links->hasReportedStatementInAmbientContext =
          grammarErrorOnFirstToken(node, diagnostics::An_implementation_cannot_be_declared_in_ambient_contexts);
      return links->hasReportedStatementInAmbientContext;
    }
    if (node->parent->kind == ast::Kind::Block || node->parent->kind == ast::Kind::ModuleBlock ||
        node->parent->kind == ast::Kind::SourceFile) {
      NodeLinks* parentLinks = nodeLinks_.get(node->parent);
      if (!parentLinks->hasReportedStatementInAmbientContext) {
        parentLinks->hasReportedStatementInAmbientContext =
            grammarErrorOnFirstToken(node, diagnostics::Statements_are_not_allowed_in_ambient_contexts);
        return parentLinks->hasReportedStatementInAmbientContext;
      }
    }
  }
  return false;
}

void Checker::checkGrammarNumericLiteral(ast::NumericLiteral* node) {
  std::string nodeText = scanner::getTextOfNode(node);
  bool isFractional = nodeText.find('.') != std::string::npos;
  bool isScientific = core::hasFlag(node->tokenFlags, ast::TokenFlags::Scientific);
  if (isFractional || isScientific) {
    return;
  }
  jsnum::Number value = jsnum::fromString(node->text);
  if (value.value <= jsnum::maxSafeInteger.value) {
    return;
  }
  addErrorOrSuggestion(
      false,
      newDiagnosticForNode(
          node,
          diagnostics::
              Numeric_literals_with_absolute_values_equal_to_2_53_or_greater_are_too_large_to_be_represented_accurately_as_integers));
}

bool Checker::checkGrammarBigIntLiteral(ast::BigIntLiteral* node) {
  bool literalType = ast::isLiteralTypeNode(node->parent) ||
                     (ast::isPrefixUnaryExpression(node->parent) && ast::isLiteralTypeNode(node->parent->parent));
  if (!literalType) {
    if (!core::hasFlag(node->flags, ast::NodeFlags::Ambient) && languageVersion_ < core::ScriptTarget::ES2020) {
      if (grammarErrorOnNode(node, diagnostics::BigInt_literals_are_not_available_when_targeting_lower_than_ES2020)) {
        return true;
      }
    }
  }
  return false;
}

bool Checker::checkGrammarTypeParameterList(ast::NodeList* typeParameters, ast::SourceFile* file) {
  if (typeParameters != nullptr && typeParameters->nodes.empty()) {
    int32_t start = typeParameters->pos() - 1;                                 // len("<")
    int32_t end = scanner::skipTrivia(file->text, typeParameters->end()) + 1;  // len(">")
    return grammarErrorAtPos(file, start, end - start, diagnostics::Type_parameter_list_cannot_be_empty);
  }
  return false;
}

bool Checker::checkGrammarParameterList(ast::NodeList* parameters) {
  if (parameters == nullptr) {
    return false;
  }
  bool seenOptionalParameter = false;
  size_t parameterCount = parameters->nodes.size();
  for (size_t i = 0; i < parameterCount; ++i) {
    ast::ParameterDeclaration* parameter = parameters->nodes[i]->asParameterDeclaration();
    if (parameter->dotDotDotToken != nullptr) {
      if (i + 1 != parameterCount) {
        return grammarErrorOnNode(parameter->dotDotDotToken,
                                  diagnostics::A_rest_parameter_must_be_last_in_a_parameter_list);
      }
      if (!core::hasFlag(parameter->flags, ast::NodeFlags::Ambient)) {
        checkGrammarForDisallowedTrailingComma(
            parameters, diagnostics::A_rest_parameter_or_binding_pattern_may_not_have_a_trailing_comma);
      }
      if (parameter->questionToken != nullptr) {
        return grammarErrorOnNode(parameter->questionToken, diagnostics::A_rest_parameter_cannot_be_optional);
      }
      if (parameter->initializer != nullptr) {
        return grammarErrorOnNode(parameter->name(), diagnostics::A_rest_parameter_cannot_have_an_initializer);
      }
    } else if (isOptionalDeclaration(parameter)) {
      seenOptionalParameter = true;
      if (parameter->questionToken != nullptr &&
          !core::hasFlag(parameter->questionToken->flags, ast::NodeFlags::Reparsed) &&
          parameter->initializer != nullptr) {
        return grammarErrorOnNode(parameter->name(), diagnostics::Parameter_cannot_have_question_mark_and_initializer);
      }
    } else if (seenOptionalParameter && parameter->initializer == nullptr) {
      return grammarErrorOnNode(parameter->name(),
                                diagnostics::A_required_parameter_cannot_follow_an_optional_parameter);
    }
  }
  return false;
}

bool Checker::checkGrammarForUseStrictSimpleParameterList(ast::Node* node) {
  if (languageVersion_ >= core::ScriptTarget::ES2016) {
    ast::Node* body = node->body();
    ast::Node* useStrictDirective = nullptr;
    if (body != nullptr && ast::isBlock(body)) {
      useStrictDirective = binder::findUseStrictPrologue(ast::getSourceFileOfNode(node), body->statements());
    }
    if (useStrictDirective != nullptr) {
      std::vector<ast::Node*> nonSimpleParameters;
      for (ast::Node* n : node->parameters()) {
        ast::ParameterDeclaration* param = n->asParameterDeclaration();
        if (param->initializer != nullptr || ast::isBindingPattern(param->name()) || isRestParameter(param)) {
          nonSimpleParameters.push_back(n);
        }
      }
      if (!nonSimpleParameters.empty()) {
        for (ast::Node* parameter : nonSimpleParameters) {
          ast::DiagnosticPtr err =
              error(parameter, diagnostics::This_parameter_is_not_allowed_with_use_strict_directive);
          err->addRelatedInfo(newDiagnosticForNode(useStrictDirective, diagnostics::X_use_strict_directive_used_here));
        }
        ast::DiagnosticPtr err = error(
            useStrictDirective, diagnostics::X_use_strict_directive_cannot_be_used_with_non_simple_parameter_list);
        for (size_t index = 0; index < nonSimpleParameters.size(); ++index) {
          const diagnostics::Message& relatedMessage =
              index == 0 ? diagnostics::Non_simple_parameter_declared_here : diagnostics::X_and_here;
          err->addRelatedInfo(newDiagnosticForNode(nonSimpleParameters[index], relatedMessage));
        }
        return true;
      }
    }
  }
  return false;
}

bool Checker::checkGrammarFunctionLikeDeclaration(ast::Node* node) {
  ast::SourceFile* file = ast::getSourceFileOfNode(node);
  ast::FunctionLikeBase* funcData = node->functionLikeData();
  return checkGrammarModifiers(node) ||
         (funcData != nullptr && checkGrammarTypeParameterList(funcData->typeParameters, file)) ||
         (funcData != nullptr && checkGrammarParameterList(funcData->parameters)) ||
         checkGrammarArrowFunction(node, file) ||
         (ast::isFunctionLikeDeclaration(node) && checkGrammarForUseStrictSimpleParameterList(node));
}

bool Checker::checkGrammarArrowFunction(ast::Node* node, ast::SourceFile* file) {
  if (!ast::isArrowFunction(node)) {
    return false;
  }
  ast::ArrowFunction* arrowFunc = node->asArrowFunction();
  if (ast::NodeList* typeParameters = arrowFunc->typeParameters; typeParameters != nullptr) {
    std::span<ast::Node* const> typeParamNodes = typeParameters->nodes;
    bool hasConstraint =
        !typeParamNodes.empty() && typeParamNodes[0]->asTypeParameterDeclaration()->constraint != nullptr;
    if (!(typeParamNodes.size() > 1 || typeParameters->hasTrailingComma() || hasConstraint)) {
      if (file->fileName().extensionIsOneOf(std::array{tspath::extensionMts, tspath::extensionCts})) {
        // TODO(danielr): should we return early here?
        grammarErrorOnNode(
            typeParameters->nodes[0],
            diagnostics::
                This_syntax_is_reserved_in_files_with_the_mts_or_cts_extension_Add_a_trailing_comma_or_explicit_constraint);
      }
    }
  }
  ast::Node* equalsGreaterThanToken = arrowFunc->equalsGreaterThanToken;
  if (equalsGreaterThanToken != nullptr && equalsGreaterThanToken->pos() >= 0 &&
      equalsGreaterThanToken->end() <= static_cast<int32_t>(file->text.size())) {
    std::string_view arrowFullText =
        file->text.substr(static_cast<size_t>(equalsGreaterThanToken->pos()),
                          static_cast<size_t>(equalsGreaterThanToken->end() - equalsGreaterThanToken->pos()));
    for (size_t i = 0; i < arrowFullText.size();) {
      auto [ch, sz] = gostd::utf8::decodeRuneInString(arrowFullText.substr(i));
      if (stringutil::isLineBreak(ch)) {
        return grammarErrorOnNode(equalsGreaterThanToken, diagnostics::Line_terminator_not_permitted_before_arrow);
      }
      i += static_cast<size_t>(sz);
    }
  }
  return false;
}

bool Checker::checkGrammarIndexSignatureParameters(ast::IndexSignatureDeclaration* node) {
  std::span<ast::Node* const> paramNodes =
      node->parameters != nullptr ? node->parameters->nodes : std::span<ast::Node* const>{};
  if (paramNodes.empty()) {
    return grammarErrorOnNode(node, diagnostics::An_index_signature_must_have_exactly_one_parameter);
  }
  ast::ParameterDeclaration* parameter = paramNodes[0]->asParameterDeclaration();
  if (paramNodes.size() != 1) {
    return grammarErrorOnNode(parameter->name(), diagnostics::An_index_signature_must_have_exactly_one_parameter);
  }
  checkGrammarForDisallowedTrailingComma(node->parameters,
                                         diagnostics::An_index_signature_cannot_have_a_trailing_comma);
  if (parameter->dotDotDotToken != nullptr) {
    return grammarErrorOnNode(parameter->dotDotDotToken, diagnostics::An_index_signature_cannot_have_a_rest_parameter);
  }
  if (!parameter->modifierNodes().empty()) {
    return grammarErrorOnNode(parameter->name(),
                              diagnostics::An_index_signature_parameter_cannot_have_an_accessibility_modifier);
  }
  if (parameter->questionToken != nullptr) {
    return grammarErrorOnNode(parameter->questionToken,
                              diagnostics::An_index_signature_parameter_cannot_have_a_question_mark);
  }
  if (parameter->initializer != nullptr) {
    return grammarErrorOnNode(parameter->name(), diagnostics::An_index_signature_parameter_cannot_have_an_initializer);
  }
  ast::Node* typeNode = parameter->type;
  if (typeNode == nullptr) {
    return grammarErrorOnNode(parameter->name(), diagnostics::An_index_signature_parameter_must_have_a_type_annotation);
  }
  Type* t = getTypeFromTypeNode(typeNode);
  if (someType(t, [](Type* sub) { return core::hasFlag(sub->flags, TypeFlags::StringOrNumberLiteralOrUnique); }) ||
      isGenericIndexType(t)) {
    return grammarErrorOnNode(
        parameter->name(),
        diagnostics::
            An_index_signature_parameter_type_cannot_be_a_literal_type_or_generic_type_Consider_using_a_mapped_object_type_instead);
  }
  if (!everyType(t, [this](Type* sub) { return isValidIndexKeyType(sub); })) {
    return grammarErrorOnNode(
        parameter->name(),
        diagnostics::An_index_signature_parameter_type_must_be_string_number_symbol_or_a_template_literal_type);
  }
  return false;
}

bool Checker::checkGrammarIndexSignature(ast::IndexSignatureDeclaration* node) {
  return checkGrammarModifiers(node) || checkGrammarIndexSignatureParameters(node);
}

bool Checker::checkGrammarHeritageClause(ast::HeritageClause* node) {
  ast::NodeList* types = node->types;
  if (checkGrammarForDisallowedTrailingComma(types, diagnostics::Trailing_comma_not_allowed)) {
    return true;
  }
  if (types != nullptr && types->nodes.empty()) {
    std::string listType(scanner::tokenToString(node->token));
    return grammarErrorAtPos(node, types->pos(), 0, diagnostics::X_0_list_cannot_be_empty, {std::move(listType)});
  }
  if (types != nullptr) {
    for (ast::Node* typeNode : types->nodes) {
      if (checkGrammarExpressionWithTypeArguments(typeNode)) {
        return true;
      }
    }
  }
  return false;
}

bool Checker::checkGrammarExpressionWithTypeArguments(ast::Node* node) {
  if (ast::isExpressionWithTypeArguments(node) && node->expression()->kind == ast::Kind::ImportKeyword &&
      node->typeArgumentList() != nullptr) {
    return grammarErrorOnNode(
        node,
        diagnostics::
            This_use_of_import_is_invalid_import_calls_can_be_written_but_they_must_have_parentheses_and_cannot_have_type_arguments);
  }
  return checkGrammarTypeArguments(node, node->typeArgumentList());
}

bool Checker::checkGrammarClassLikeDeclaration(ast::Node* node) {
  ast::SourceFile* file = ast::getSourceFileOfNode(node);
  return checkGrammarClassDeclarationHeritageClauses(node) ||
         checkGrammarTypeParameterList(node->typeParameterList(), file);
}

bool Checker::checkGrammarClassDeclarationHeritageClauses(ast::Node* node) {
  bool seenExtendsClause = false;
  bool seenImplementsClause = false;
  ast::NodeList* heritageClauses = node->classLikeData()->heritageClauses;
  if (!checkGrammarModifiers(node) && heritageClauses != nullptr) {
    for (ast::Node* heritageClauseNode : heritageClauses->nodes) {
      ast::HeritageClause* heritageClause = heritageClauseNode->asHeritageClause();
      if (heritageClause->token == ast::Kind::ExtendsKeyword) {
        if (seenExtendsClause) {
          return grammarErrorOnFirstToken(heritageClauseNode, diagnostics::X_extends_clause_already_seen);
        }
        if (seenImplementsClause) {
          return grammarErrorOnFirstToken(heritageClauseNode,
                                          diagnostics::X_extends_clause_must_precede_implements_clause);
        }
        std::span<ast::Node* const> typeNodes = heritageClause->types->nodes;
        if (typeNodes.size() > 1) {
          return grammarErrorOnFirstToken(typeNodes[1], diagnostics::Classes_can_only_extend_a_single_class);
        }
        seenExtendsClause = true;
      } else {
        TSPP_ASSERT(heritageClause->token == ast::Kind::ImplementsKeyword, "Unexpected heritage clause token");
        if (seenImplementsClause) {
          return grammarErrorOnFirstToken(heritageClauseNode, diagnostics::X_implements_clause_already_seen);
        }
        seenImplementsClause = true;
      }
      // Grammar checking heritageClause inside class declaration
      checkGrammarHeritageClause(heritageClause);
    }
  }
  return false;
}

bool Checker::checkGrammarInterfaceDeclaration(ast::InterfaceDeclaration* node) {
  if (node->heritageClauses != nullptr) {
    bool seenExtendsClause = false;
    for (ast::Node* heritageClauseNode : node->heritageClauses->nodes) {
      ast::HeritageClause* heritageClause = heritageClauseNode->asHeritageClause();
      switch (heritageClause->token) {
        case ast::Kind::ExtendsKeyword:
          if (seenExtendsClause) {
            return grammarErrorOnFirstToken(heritageClauseNode, diagnostics::X_extends_clause_already_seen);
          }
          seenExtendsClause = true;
          break;
        case ast::Kind::ImplementsKeyword:
          return grammarErrorOnFirstToken(heritageClauseNode,
                                          diagnostics::Interface_declaration_cannot_have_implements_clause);
        default:
          core::fatal("Unexpected token in interface heritage clause");
      }
      checkGrammarHeritageClause(heritageClause);
    }
  }
  return false;
}

bool Checker::checkGrammarComputedPropertyName(ast::Node* node) {
  if (node == nullptr || node->kind != ast::Kind::ComputedPropertyName) {
    return false;
  }
  ast::ComputedPropertyName* computedPropertyName = node->asComputedPropertyName();
  if (computedPropertyName->expression->kind == ast::Kind::BinaryExpression &&
      computedPropertyName->expression->asBinaryExpression()->operatorToken->kind == ast::Kind::CommaToken) {
    return grammarErrorOnNode(computedPropertyName->expression,
                              diagnostics::A_comma_expression_is_not_allowed_in_a_computed_property_name);
  }
  return false;
}

bool Checker::checkGrammarForGenerator(ast::Node* node) {
  ast::BodyBase* bodyData = node->bodyData();
  if (bodyData != nullptr && bodyData->asteriskToken != nullptr) {
    if (core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
      return grammarErrorOnNode(bodyData->asteriskToken, diagnostics::Generators_are_not_allowed_in_an_ambient_context);
    }
    if (bodyData->body == nullptr) {
      return grammarErrorOnNode(bodyData->asteriskToken,
                                diagnostics::An_overload_signature_cannot_be_declared_as_a_generator);
    }
  }
  return false;
}

bool Checker::checkGrammarForInvalidQuestionMark(ast::Node* postfixToken, const diagnostics::Message& message) {
  return postfixToken != nullptr && postfixToken->kind == ast::Kind::QuestionToken &&
         grammarErrorOnNode(postfixToken, message);
}

bool Checker::checkGrammarForInvalidExclamationToken(ast::Node* postfixToken, const diagnostics::Message& message) {
  return postfixToken != nullptr && postfixToken->kind == ast::Kind::ExclamationToken &&
         grammarErrorOnNode(postfixToken, message);
}

std::optional<std::string> Checker::getEffectivePropertyNameForPropertyNameNode(ast::Node* name) {
  std::string text;
  if (ast::tryGetTextOfPropertyName(name, text)) {
    return text;
  }
  if (ast::isComputedPropertyName(name)) {
    // This is cached so `getTypeOfExpression` isn't constantly reinvoked for every property name lookup
    ComputedNameNodeLinks* links = computedNameLinks_.get(name);
    if (links->hasName != core::Tristate::Unknown) {
      if (links->hasName == core::Tristate::True) {
        return std::string(links->name);
      }
      return std::nullopt;
    }
    std::optional<std::string> result = tryGetNameFromType(getTypeOfExpression(name->expression()));
    links->name = result.has_value() ? arena_.copyString(*result) : std::string_view{};
    links->hasName = result.has_value() ? core::Tristate::True : core::Tristate::False;
    return result;
  }
  return std::nullopt;
}

std::optional<std::string> Checker::tryGetNameFromType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::UniqueESSymbol)) {
    return std::string(t->asUniqueESSymbolType()->name);
  }
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
    return std::string(getStringLiteralValue(t));
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral)) {
    return getNumberLiteralValue(t).toString();
  }
  return std::nullopt;
}

bool Checker::checkGrammarObjectLiteralExpression(ast::ObjectLiteralExpression* node, bool inDestructuring) {
  ankerl::unordered_dense::map<std::string, DeclarationMeaning> seen;
  std::span<ast::Node* const> properties =
      node->properties != nullptr ? node->properties->nodes : std::span<ast::Node* const>{};
  for (ast::Node* prop : properties) {
    if (prop->kind == ast::Kind::SpreadAssignment) {
      if (inDestructuring) {
        ast::Node* expression = ast::skipParentheses(prop->asSpreadAssignment()->expression);
        if (ast::isArrayLiteralExpression(expression) || ast::isObjectLiteralExpression(expression)) {
          return grammarErrorOnNode(prop->asSpreadAssignment()->expression,
                                    diagnostics::A_rest_element_cannot_contain_a_binding_pattern);
        }
      }
      continue;
    }
    ast::Node* name = prop->name();
    if (name != nullptr && name->kind == ast::Kind::ComputedPropertyName) {
      checkGrammarComputedPropertyName(name);
    }
    if (prop->kind == ast::Kind::ShorthandPropertyAssignment && !inDestructuring) {
      ast::ShorthandPropertyAssignment* shorthandProp = prop->asShorthandPropertyAssignment();
      if (shorthandProp->objectAssignmentInitializer != nullptr) {
        ast::Node* lastNodeBeforeInitializer = nullptr;
        prop->forEachChild([&](ast::Node* child) {
          if (child != shorthandProp->objectAssignmentInitializer) {
            lastNodeBeforeInitializer = child;
            return false;
          }
          return true;
        });
        grammarErrorOnFirstToken(
            lastNodeBeforeInitializer,
            diagnostics::
                Did_you_mean_to_use_a_Colon_An_can_only_follow_a_property_name_when_the_containing_object_literal_is_part_of_a_destructuring_pattern);
      }
    }
    if (name != nullptr && name->kind == ast::Kind::PrivateIdentifier) {
      grammarErrorOnNode(name, diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies);
    }
    auto modifiers = prop->modifierNodes();
    if (!modifiers.empty()) {
      if (ast::canHaveModifiers(prop)) {
        for (ast::Node* mod : modifiers) {
          if (ast::isModifier(mod) &&
              (mod->kind != ast::Kind::AsyncKeyword || prop->kind != ast::Kind::MethodDeclaration)) {
            grammarErrorOnNode(mod, diagnostics::X_0_modifier_cannot_be_used_here, {scanner::getTextOfNode(mod)});
          }
        }
      } else if (ast::canHaveIllegalModifiers(prop)) {
        for (ast::Node* mod : modifiers) {
          if (ast::isModifier(mod)) {
            grammarErrorOnNode(mod, diagnostics::X_0_modifier_cannot_be_used_here, {scanner::getTextOfNode(mod)});
          }
        }
      }
    }

    DeclarationMeaning currentKind = DeclarationMeaning::None;
    switch (prop->kind) {
      case ast::Kind::ShorthandPropertyAssignment:
      case ast::Kind::PropertyAssignment: {
        ast::Node* postfixToken = prop->postfixToken();
        checkGrammarForInvalidExclamationToken(
            postfixToken, diagnostics::A_definite_assignment_assertion_is_not_permitted_in_this_context);
        checkGrammarForInvalidQuestionMark(postfixToken, diagnostics::An_object_member_cannot_be_declared_optional);
        if (name->kind == ast::Kind::NumericLiteral) {
          checkGrammarNumericLiteral(name->asNumericLiteral());
        }
        if (name->kind == ast::Kind::BigIntLiteral) {
          addErrorOrSuggestion(
              true, newDiagnosticForNode(name, diagnostics::A_bigint_literal_cannot_be_used_as_a_property_name));
        }
        currentKind = DeclarationMeaning::PropertyAssignment;
        break;
      }
      case ast::Kind::MethodDeclaration:
        currentKind = DeclarationMeaning::Method;
        break;
      case ast::Kind::GetAccessor:
        currentKind = DeclarationMeaning::GetAccessor;
        break;
      case ast::Kind::SetAccessor:
        currentKind = DeclarationMeaning::SetAccessor;
        break;
      default:
        core::fatal("Unexpected object literal element kind");
    }

    if (!inDestructuring) {
      std::optional<std::string> effectiveName = getEffectivePropertyNameForPropertyNameNode(name);
      if (!effectiveName.has_value()) {
        continue;
      }
      DeclarationMeaning& existingKind = seen[*effectiveName];
      if (existingKind == DeclarationMeaning::None) {
        existingKind = currentKind;
      } else {
        if (core::hasFlag(currentKind, DeclarationMeaning::Method) &&
            core::hasFlag(existingKind, DeclarationMeaning::Method)) {
          grammarErrorOnNode(name, diagnostics::Duplicate_identifier_0, {scanner::getTextOfNode(name)});
        } else if (core::hasFlag(currentKind, DeclarationMeaning::PropertyAssignment) &&
                   core::hasFlag(existingKind, DeclarationMeaning::PropertyAssignment)) {
          grammarErrorOnNode(name, diagnostics::An_object_literal_cannot_have_multiple_properties_with_the_same_name,
                             {scanner::getTextOfNode(name)});
        } else if (core::hasFlag(currentKind, DeclarationMeaning::GetOrSetAccessor) &&
                   core::hasFlag(existingKind, DeclarationMeaning::GetOrSetAccessor)) {
          if (existingKind != DeclarationMeaning::GetOrSetAccessor && currentKind != existingKind) {
            existingKind = currentKind | existingKind;
          } else {
            return grammarErrorOnNode(
                name, diagnostics::An_object_literal_cannot_have_multiple_get_Slashset_accessors_with_the_same_name);
          }
        } else {
          return grammarErrorOnNode(
              name, diagnostics::An_object_literal_cannot_have_property_and_accessor_with_the_same_name);
        }
      }
    }
  }
  return false;
}

bool Checker::checkGrammarJsxElement(ast::Node* node) {
  checkGrammarJsxName(node->tagName());
  checkGrammarTypeArguments(node, node->typeArgumentList());
  ankerl::unordered_dense::set<std::string> seen;
  for (ast::Node* attrNode : node->attributes()->properties()) {
    if (attrNode->kind == ast::Kind::JsxSpreadAttribute) {
      continue;
    }
    ast::Node* name = attrNode->name();
    ast::Node* initializer = attrNode->asJsxAttribute()->initializer;
    if (!seen.insert(name->textString()).second) {
      return grammarErrorOnNode(name, diagnostics::JSX_elements_cannot_have_multiple_attributes_with_the_same_name);
    }
    if (initializer != nullptr && initializer->kind == ast::Kind::JsxExpression &&
        initializer->expression() == nullptr) {
      return grammarErrorOnNode(initializer, diagnostics::JSX_attributes_must_only_be_assigned_a_non_empty_expression);
    }
  }
  return false;
}

bool Checker::checkGrammarJsxName(ast::Node* node) {
  if (ast::isPropertyAccessExpression(node) && ast::isJsxNamespacedName(node->expression())) {
    return grammarErrorOnNode(node->expression(),
                              diagnostics::JSX_property_access_expressions_cannot_include_JSX_namespace_names);
  }
  if (ast::isJsxNamespacedName(node) && core::getJSXTransformEnabled(compilerOptions_) &&
      !scanner::isIntrinsicJsxName(node->asJsxNamespacedName()->namespace_->text())) {
    return grammarErrorOnNode(node, diagnostics::React_components_cannot_include_JSX_namespace_names);
  }
  return false;
}

bool Checker::checkGrammarJsxExpression(ast::Node* node) {
  ast::Node* expression = node->asJsxExpression()->expression;
  if (expression != nullptr && ast::isCommaSequence(expression)) {
    return grammarErrorOnNode(
        expression, diagnostics::JSX_expressions_may_not_use_the_comma_operator_Did_you_mean_to_write_an_array);
  }
  return false;
}

bool Checker::checkGrammarForInOrForOfStatement(ast::ForInOrOfStatement* forInOrOfStatement) {
  ast::Node* asNode = forInOrOfStatement;
  if (checkGrammarStatementInAmbientContext(asNode)) {
    return true;
  }
  if (asNode->kind == ast::Kind::ForOfStatement && forInOrOfStatement->awaitModifier != nullptr) {
    if (!core::hasFlag(asNode->flags, ast::NodeFlags::AwaitContext)) {
      ast::SourceFile* sourceFile = ast::getSourceFileOfNode(asNode);
      ast::Node* awaitModifier = forInOrOfStatement->awaitModifier;
      if (ast::isInTopLevelContext(asNode)) {
        if (!hasParseDiagnostics(sourceFile)) {
          if (!ast::isEffectiveExternalModule(sourceFile, compilerOptions_)) {
            addDiagnostic(newDiagnosticForNode(
                awaitModifier,
                diagnostics::
                    X_for_await_loops_are_only_allowed_at_the_top_level_of_a_file_when_that_file_is_a_module_but_this_file_has_no_imports_or_exports_Consider_adding_an_empty_export_to_make_this_file_a_module));
          }
          reportTopLevelAwaitModuleOrTarget(
              sourceFile, [&]() { return awaitModifier->loc; },
              diagnostics::
                  Top_level_for_await_loops_are_only_allowed_when_the_module_option_is_set_to_es2022_esnext_system_node16_node18_node20_nodenext_or_preserve_and_the_target_option_is_set_to_es2017_or_higher,
              true /*useNodeRange*/, awaitModifier);
        }
      } else {
        // use of 'for-await-of' in non-async function
        if (!hasParseDiagnostics(sourceFile)) {
          ast::DiagnosticPtr diagnostic = newDiagnosticForNode(
              awaitModifier,
              diagnostics::X_for_await_loops_are_only_allowed_within_async_functions_and_at_the_top_levels_of_modules);
          ast::Node* containingFunc = ast::getContainingFunction(asNode);
          if (containingFunc != nullptr && containingFunc->kind != ast::Kind::Constructor) {
            TSPP_ASSERT(!core::hasFlag(ast::getFunctionFlags(containingFunc), ast::FunctionFlags::Async),
                        "Enclosing function should never be an async function.");
            diagnostic->addRelatedInfo(
                newDiagnosticForNode(containingFunc, diagnostics::Did_you_mean_to_mark_this_function_as_async));
          }
          addDiagnostic(std::move(diagnostic));
          return true;
        }
      }
    }
  }
  if (ast::isForOfStatement(asNode) && !core::hasFlag(asNode->flags, ast::NodeFlags::AwaitContext) &&
      ast::isIdentifier(forInOrOfStatement->initializer) && forInOrOfStatement->initializer->text() == "async") {
    grammarErrorOnNode(forInOrOfStatement->initializer,
                       diagnostics::The_left_hand_side_of_a_for_of_statement_may_not_be_async);
    return false;
  }
  if (forInOrOfStatement->initializer->kind == ast::Kind::VariableDeclarationList) {
    ast::VariableDeclarationList* variableList = forInOrOfStatement->initializer->asVariableDeclarationList();
    if (!checkGrammarVariableDeclarationList(variableList)) {
      std::span<ast::Node* const> declarations = variableList->declarations->nodes;
      // declarations.length can be zero if there is an error in variable declaration in for-of or for-in
      // See http://www.ecma-international.org/ecma-262/6.0/#sec-for-in-and-for-of-statements for details
      // For example:
      //      var let = 10;
      //      for (let of [1,2,3]) {} // this is invalid ES6 syntax
      //      for (let in [1,2,3]) {} // this is invalid ES6 syntax
      // We will then want to skip on grammar checking on variableList declaration
      if (declarations.empty()) {
        return false;
      }
      bool isForIn = asNode->kind == ast::Kind::ForInStatement;
      if (declarations.size() > 1) {
        return grammarErrorOnFirstToken(
            declarations[1], isForIn
                                 ? diagnostics::Only_a_single_variable_declaration_is_allowed_in_a_for_in_statement
                                 : diagnostics::Only_a_single_variable_declaration_is_allowed_in_a_for_of_statement);
      }
      ast::Node* firstVariableDeclaration = declarations[0];
      if (firstVariableDeclaration->initializer() != nullptr) {
        return grammarErrorOnNode(
            firstVariableDeclaration->name(),
            isForIn ? diagnostics::The_variable_declaration_of_a_for_in_statement_cannot_have_an_initializer
                    : diagnostics::The_variable_declaration_of_a_for_of_statement_cannot_have_an_initializer);
      }
      if (firstVariableDeclaration->type() != nullptr) {
        return grammarErrorOnNode(
            firstVariableDeclaration,
            isForIn ? diagnostics::The_left_hand_side_of_a_for_in_statement_cannot_use_a_type_annotation
                    : diagnostics::The_left_hand_side_of_a_for_of_statement_cannot_use_a_type_annotation);
      }
    }
  }
  return false;
}

bool Checker::checkGrammarAccessor(ast::Node* accessor) {
  ast::Node* body = accessor->body();
  if (!core::hasFlag(accessor->flags, ast::NodeFlags::Ambient) && accessor->parent->kind != ast::Kind::TypeLiteral &&
      accessor->parent->kind != ast::Kind::InterfaceDeclaration) {
    if (body == nullptr && !ast::hasSyntacticModifier(accessor, ast::ModifierFlags::Abstract)) {
      return grammarErrorAtPos(accessor, accessor->end() - 1, 1, diagnostics::X_0_expected, {"{"});
    }
  }
  if (body != nullptr) {
    if (ast::hasSyntacticModifier(accessor, ast::ModifierFlags::Abstract)) {
      return grammarErrorOnNode(accessor, diagnostics::An_abstract_accessor_cannot_have_an_implementation);
    }
    if (accessor->parent->kind == ast::Kind::TypeLiteral || accessor->parent->kind == ast::Kind::InterfaceDeclaration) {
      return grammarErrorOnNode(body, diagnostics::An_implementation_cannot_be_declared_in_ambient_contexts);
    }
  }
  ast::FunctionLikeBase* funcData = accessor->functionLikeData();
  ast::NodeList* typeParameters = funcData != nullptr ? funcData->typeParameters : nullptr;
  if (typeParameters != nullptr) {
    return grammarErrorOnNode(accessor->name(), diagnostics::An_accessor_cannot_have_type_parameters);
  }
  if (!doesAccessorHaveCorrectParameterCount(accessor)) {
    return grammarErrorOnNode(accessor->name(), accessor->kind == ast::Kind::GetAccessor
                                                    ? diagnostics::A_get_accessor_cannot_have_parameters
                                                    : diagnostics::A_set_accessor_must_have_exactly_one_parameter);
  }
  if (accessor->kind == ast::Kind::SetAccessor) {
    if (funcData->type != nullptr) {
      return grammarErrorOnNode(accessor->name(), diagnostics::A_set_accessor_cannot_have_a_return_type_annotation);
    }
    ast::Node* parameterNode = getSetAccessorValueParameter(accessor);
    TSPP_ASSERT(parameterNode != nullptr, "Return value does not match parameter count assertion.");
    ast::ParameterDeclaration* parameter = parameterNode->asParameterDeclaration();
    if (parameter->dotDotDotToken != nullptr) {
      return grammarErrorOnNode(parameter->dotDotDotToken, diagnostics::A_set_accessor_cannot_have_rest_parameter);
    }
    if (parameter->questionToken != nullptr) {
      return grammarErrorOnNode(parameter->questionToken,
                                diagnostics::A_set_accessor_cannot_have_an_optional_parameter);
    }
    if (parameter->initializer != nullptr) {
      return grammarErrorOnNode(accessor->name(), diagnostics::A_set_accessor_parameter_cannot_have_an_initializer);
    }
  }
  return false;
}

bool Checker::doesAccessorHaveCorrectParameterCount(ast::Node* accessor) {
  // `getAccessorThisParameter` returns `nil` if the accessor's arity is incorrect,
  // even if there is a `this` parameter declared.
  return getAccessorThisParameter(accessor) != nullptr ||
         accessor->parameters().size() == (accessor->kind == ast::Kind::GetAccessor ? 0U : 1U);
}

bool Checker::checkGrammarTypeOperatorNode(ast::Node* node) {
  ast::TypeOperatorNode* op = node->asTypeOperatorNode();
  if (op->operator_ == ast::Kind::UniqueKeyword) {
    ast::Node* innerType = op->type;
    if (innerType->kind != ast::Kind::SymbolKeyword) {
      return grammarErrorOnNode(innerType, diagnostics::X_0_expected,
                                {std::string(scanner::tokenToString(ast::Kind::SymbolKeyword))});
    }
    ast::Node* parent = ast::walkUpParenthesizedTypes(node->parent);
    switch (parent->kind) {
      case ast::Kind::VariableDeclaration:
        if (parent->name()->kind != ast::Kind::Identifier) {
          return grammarErrorOnNode(
              node, diagnostics::X_unique_symbol_types_may_not_be_used_on_a_variable_declaration_with_a_binding_name);
        }
        if (!isVariableDeclarationInVariableStatement(parent)) {
          return grammarErrorOnNode(
              node, diagnostics::X_unique_symbol_types_are_only_allowed_on_variables_in_a_variable_statement);
        }
        if (!core::hasFlag(parent->parent->flags, ast::NodeFlags::Const)) {
          return grammarErrorOnNode(parent->name(),
                                    diagnostics::A_variable_whose_type_is_a_unique_symbol_type_must_be_const);
        }
        break;
      case ast::Kind::PropertyDeclaration:
        if (!ast::isStatic(parent) || !hasReadonlyModifier(parent)) {
          return grammarErrorOnNode(
              parent->name(),
              diagnostics::A_property_of_a_class_whose_type_is_a_unique_symbol_type_must_be_both_static_and_readonly);
        }
        break;
      case ast::Kind::PropertySignature:
        if (!ast::hasSyntacticModifier(parent, ast::ModifierFlags::Readonly)) {
          return grammarErrorOnNode(
              parent->name(),
              diagnostics::
                  A_property_of_an_interface_or_type_literal_whose_type_is_a_unique_symbol_type_must_be_readonly);
        }
        break;
      default:
        return grammarErrorOnNode(node, diagnostics::X_unique_symbol_types_are_not_allowed_here);
    }
  } else if (op->operator_ == ast::Kind::ReadonlyKeyword) {
    ast::Node* innerType = op->type;
    if (innerType->kind != ast::Kind::ArrayType && innerType->kind != ast::Kind::TupleType) {
      return grammarErrorOnFirstToken(
          node, diagnostics::X_readonly_type_modifier_is_only_permitted_on_array_and_tuple_literal_types,
          {std::string(scanner::tokenToString(ast::Kind::SymbolKeyword))});
    }
  }
  return false;
}

bool Checker::checkGrammarForInvalidDynamicName(ast::Node* node, const diagnostics::Message& message) {
  if (!isNonBindableDynamicName(node)) {
    return false;
  }
  ast::Node* expression = ast::isElementAccessExpression(node)
                              ? ast::skipParentheses(node->asElementAccessExpression()->argumentExpression)
                              : node->expression();
  if (!ast::isEntityNameExpression(expression)) {
    return grammarErrorOnNode(node, message);
  }
  return false;
}

bool Checker::checkGrammarMethod(ast::Node* node) {
  if (checkGrammarFunctionLikeDeclaration(node)) {
    return true;
  }
  if (node->kind == ast::Kind::MethodDeclaration) {
    if (node->parent != nullptr && node->parent->kind == ast::Kind::ObjectLiteralExpression) {
      auto modifiers = node->modifierNodes();
      if (!modifiers.empty() && !(modifiers.size() == 1 && modifiers[0]->kind == ast::Kind::AsyncKeyword)) {
        return grammarErrorOnFirstToken(node, diagnostics::Modifiers_cannot_appear_here);
      }
      ast::Node* postfixToken = node->postfixToken();
      if (checkGrammarForInvalidQuestionMark(postfixToken, diagnostics::An_object_member_cannot_be_declared_optional)) {
        return true;
      }
      if (checkGrammarForInvalidExclamationToken(
              postfixToken, diagnostics::A_definite_assignment_assertion_is_not_permitted_in_this_context)) {
        return true;
      }
      if (node->body() == nullptr) {
        return grammarErrorAtPos(node, node->end() - 1, 1, diagnostics::X_0_expected, {"{"});
      }
    }
    if (checkGrammarForGenerator(node)) {
      return true;
    }
  }
  if (ast::isClassLike(node->parent)) {
    // Technically, computed properties in ambient contexts is disallowed
    // for property declarations and accessors too, not just methods.
    // However, property declarations disallow computed names in general,
    // and accessors are not allowed in ambient contexts in general,
    // so this error only really matters for methods.
    if (core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
      return checkGrammarForInvalidDynamicName(
          node->name(),
          diagnostics::
              A_computed_property_name_in_an_ambient_context_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type);
    }
    if (node->kind == ast::Kind::MethodDeclaration && node->body() == nullptr) {
      return checkGrammarForInvalidDynamicName(
          node->name(),
          diagnostics::
              A_computed_property_name_in_a_method_overload_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type);
    }
  } else if (node->parent->kind == ast::Kind::InterfaceDeclaration) {
    return checkGrammarForInvalidDynamicName(
        node->name(),
        diagnostics::
            A_computed_property_name_in_an_interface_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type);
  } else if (node->parent->kind == ast::Kind::TypeLiteral) {
    return checkGrammarForInvalidDynamicName(
        node->name(),
        diagnostics::
            A_computed_property_name_in_a_type_literal_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type);
  }
  return false;
}

bool Checker::checkGrammarBreakOrContinueStatement(ast::Node* node) {
  ast::Node* targetLabel = node->label();
  for (ast::Node* current = node; current != nullptr; current = current->parent) {
    if (ast::isFunctionLikeOrClassStaticBlockDeclaration(current)) {
      return grammarErrorOnNode(node, diagnostics::Jump_target_cannot_cross_function_boundary);
    }
    switch (current->kind) {
      case ast::Kind::LabeledStatement:
        if (targetLabel != nullptr && current->label()->text() == targetLabel->text()) {
          bool isMisplacedContinueLabel =
              node->kind == ast::Kind::ContinueStatement &&
              !ast::isIterationStatement(current->statement(), true /*lookInLabeledStatements*/);
          if (isMisplacedContinueLabel) {
            return grammarErrorOnNode(
                node, diagnostics::A_continue_statement_can_only_jump_to_a_label_of_an_enclosing_iteration_statement);
          }
          return false;
        }
        break;
      case ast::Kind::SwitchStatement:
        if (node->kind == ast::Kind::BreakStatement && targetLabel == nullptr) {
          return false;
        }
        break;
      default:
        if (ast::isIterationStatement(current, false /*lookInLabeledStatements*/) && targetLabel == nullptr) {
          return false;
        }
        break;
    }
  }
  if (targetLabel != nullptr) {
    const diagnostics::Message& message =
        node->kind == ast::Kind::BreakStatement
            ? diagnostics::A_break_statement_can_only_jump_to_a_label_of_an_enclosing_statement
            : diagnostics::A_continue_statement_can_only_jump_to_a_label_of_an_enclosing_iteration_statement;
    return grammarErrorOnNode(node, message);
  }
  const diagnostics::Message& message =
      node->kind == ast::Kind::BreakStatement
          ? diagnostics::A_break_statement_can_only_be_used_within_an_enclosing_iteration_or_switch_statement
          : diagnostics::A_continue_statement_can_only_be_used_within_an_enclosing_iteration_statement;
  return grammarErrorOnNode(node, message);
}

bool Checker::checkGrammarConstructorTypeParameters(ast::Node* node) {
  ast::NodeList* range = node->asConstructorDeclaration()->typeParameters;
  if (range != nullptr) {
    int32_t pos = 0;
    if (range->pos() == range->end()) {
      pos = range->pos();
    } else {
      pos = scanner::skipTrivia(ast::getSourceFileOfNode(node)->text, range->pos());
    }
    return grammarErrorAtPos(node, pos, range->end() - pos,
                             diagnostics::Type_parameters_cannot_appear_on_a_constructor_declaration);
  }
  return false;
}

bool Checker::checkGrammarConstructorTypeAnnotation(ast::Node* node) {
  ast::Node* t = node->asConstructorDeclaration()->type;
  if (t != nullptr) {
    return grammarErrorOnNode(t, diagnostics::Type_annotation_cannot_appear_on_a_constructor_declaration);
  }
  return false;
}

bool Checker::checkGrammarProperty(ast::Node* node) {
  ast::Node* propertyName = node->name();
  if (propertyName != nullptr && ast::isComputedPropertyName(propertyName) &&
      ast::isBinaryExpression(propertyName->expression()) &&
      propertyName->expression()->asBinaryExpression()->operatorToken->kind == ast::Kind::InKeyword) {
    return grammarErrorOnNode(node->parent->members()[0],
                              diagnostics::A_mapped_type_may_not_declare_properties_or_methods);
  }
  if (ast::isClassLike(node->parent)) {
    if (propertyName != nullptr && ast::isStringLiteral(propertyName) && propertyName->text() == "constructor") {
      return grammarErrorOnNode(propertyName, diagnostics::Classes_may_not_have_a_field_named_constructor);
    }
    if (checkGrammarForInvalidDynamicName(
            propertyName,
            diagnostics::
                A_computed_property_name_in_a_class_property_declaration_must_have_a_simple_literal_type_or_a_unique_symbol_type)) {
      return true;
    }
    if (ast::isAutoAccessorPropertyDeclaration(node) &&
        checkGrammarForInvalidQuestionMark(node->postfixToken(),
                                           diagnostics::An_accessor_property_cannot_be_declared_optional)) {
      return true;
    }
  } else if (ast::isInterfaceDeclaration(node->parent)) {
    if (checkGrammarForInvalidDynamicName(
            propertyName,
            diagnostics::
                A_computed_property_name_in_an_interface_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type)) {
      return true;
    }
    if (node->initializer() != nullptr) {
      return grammarErrorOnNode(node->initializer(), diagnostics::An_interface_property_cannot_have_an_initializer);
    }
  } else if (ast::isTypeLiteralNode(node->parent)) {
    if (checkGrammarForInvalidDynamicName(
            node->name(),
            diagnostics::
                A_computed_property_name_in_a_type_literal_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type)) {
      return true;
    }
    if (node->initializer() != nullptr) {
      return grammarErrorOnNode(node->initializer(), diagnostics::A_type_literal_property_cannot_have_an_initializer);
    }
  }
  if (core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
    checkAmbientInitializer(node);
  }
  if (ast::isPropertyDeclaration(node)) {
    ast::PropertyDeclaration* propDecl = node->asPropertyDeclaration();
    ast::Node* postfixToken = propDecl->postfixToken;
    if (postfixToken != nullptr && postfixToken->kind == ast::Kind::ExclamationToken) {
      if (propDecl->initializer != nullptr) {
        return grammarErrorOnNode(
            postfixToken, diagnostics::Declarations_with_initializers_cannot_also_have_definite_assignment_assertions);
      }
      if (propDecl->type == nullptr) {
        return grammarErrorOnNode(
            postfixToken,
            diagnostics::Declarations_with_definite_assignment_assertions_must_also_have_type_annotations);
      }
      if (!ast::isClassLike(node->parent) || core::hasFlag(node->flags, ast::NodeFlags::Ambient) ||
          ast::isStatic(node) || ast::hasAbstractModifier(node)) {
        return grammarErrorOnNode(postfixToken,
                                  diagnostics::A_definite_assignment_assertion_is_not_permitted_in_this_context);
      }
    }
  }
  return false;
}

bool Checker::checkGrammarExportDeclaration(ast::ExportDeclaration* node) {
  if (node->isTypeOnly && node->exportClause != nullptr && node->exportClause->kind == ast::Kind::NamedExports) {
    return checkGrammarTypeOnlyNamedImportsOrExports(node->exportClause);
  }
  return false;
}

bool Checker::checkGrammarModuleElementContext(ast::Node* node, const diagnostics::Message& errorMessage) {
  bool isInAppropriateContext = node->parent != nullptr && (node->parent->kind == ast::Kind::SourceFile ||
                                                            node->parent->kind == ast::Kind::ModuleBlock ||
                                                            node->parent->kind == ast::Kind::ModuleDeclaration);
  if (!isInAppropriateContext) {
    grammarErrorOnFirstToken(node, errorMessage);
  }
  return !isInAppropriateContext;
}

bool Checker::checkGrammarImportClause(ast::ImportClause* node) {
  switch (node->phaseModifier) {
    case ast::Kind::TypeKeyword:
      if (!core::hasFlag(node->flags, ast::NodeFlags::JSDoc) && node->name() != nullptr &&
          node->namedBindings != nullptr) {
        return grammarErrorOnNode(
            node, diagnostics::A_type_only_import_can_specify_a_default_import_or_named_bindings_but_not_both);
      }
      if (node->namedBindings != nullptr && node->namedBindings->kind == ast::Kind::NamedImports) {
        return checkGrammarTypeOnlyNamedImportsOrExports(node->namedBindings);
      }
      break;
    case ast::Kind::DeferKeyword:
      if (node->name() != nullptr) {
        return grammarErrorOnNode(node, diagnostics::Default_imports_are_not_allowed_in_a_deferred_import);
      }
      if (node->namedBindings == nullptr) {
        return grammarErrorOnNode(node, diagnostics::A_deferred_import_must_specify_a_namespace_binding);
      }
      if (node->namedBindings->kind == ast::Kind::NamedImports) {
        return grammarErrorOnNode(node, diagnostics::Named_imports_are_not_allowed_in_a_deferred_import);
      }
      if (core::supportsDeferredImports(moduleKind_)) {
        break;
      }
      return grammarErrorOnNode(
          node, diagnostics::Deferred_imports_are_only_supported_when_the_module_flag_is_set_to_esnext_or_preserve);
    case ast::Kind::SourceKeyword:
      if (node->namedBindings != nullptr) {
        return grammarErrorOnNode(node,
                                  diagnostics::Named_and_namespace_imports_are_not_allowed_in_a_source_phase_import);
      }
      if (node->name() == nullptr) {
        return grammarErrorOnNode(node, diagnostics::A_source_phase_import_must_specify_a_local_binding);
      }
      if (core::supportsSourcePhaseImports(moduleKind_)) {
        ast::Node* moduleSpecifier = getModuleSpecifierFromNode(node->parent);
        if (getEmitSyntaxForModuleSpecifierExpression(moduleSpecifier) == core::ModuleKind::CommonJS) {
          return grammarErrorOnNode(
              node,
              diagnostics::Source_phase_imports_are_not_allowed_on_statements_that_compile_to_CommonJS_require_calls);
        }
        break;
      }
      return grammarErrorOnNode(
          node,
          diagnostics::
              Source_phase_imports_are_only_supported_when_the_module_option_is_set_to_esnext_nodenext_or_preserve);
    default:
      break;
  }
  return false;
}

bool Checker::checkGrammarImportAttributeValues(ast::ImportAttributes* node) {
  bool hasError = false;
  if (node->attributes != nullptr) {
    for (ast::Node* attribute : node->attributes->nodes) {
      ast::Node* value = attribute->asImportAttribute()->value;
      if (ast::isStringLiteral(value)) {
        continue;
      }
      hasError = true;
      error(value, diagnostics::Import_attribute_values_must_be_string_literal_expressions);
    }
  }
  return hasError;
}

bool Checker::checkGrammarTypeOnlyNamedImportsOrExports(ast::Node* namedBindings) {
  ast::NodeList* nodeList = namedBindings->elementList();
  if (nodeList == nullptr) {
    return false;
  }
  for (ast::Node* specifier : nodeList->nodes) {
    bool specifierIsTypeOnly = false;
    const diagnostics::Message* message = nullptr;
    if (specifier->kind == ast::Kind::ImportSpecifier) {
      specifierIsTypeOnly = specifier->asImportSpecifier()->isTypeOnly;
      message = &diagnostics::
                    The_type_modifier_cannot_be_used_on_a_named_import_when_import_type_is_used_on_its_import_statement;
    } else {
      specifierIsTypeOnly = specifier->asExportSpecifier()->isTypeOnly;
      message = &diagnostics::
                    The_type_modifier_cannot_be_used_on_a_named_export_when_export_type_is_used_on_its_export_statement;
    }
    if (specifierIsTypeOnly) {
      return grammarErrorOnFirstToken(specifier, *message);
    }
  }
  return false;
}

bool Checker::checkGrammarImportAttributesType(ast::TypeLiteralNode* attributes) {
  ast::NodeList* members = attributes->members;
  if (members == nullptr) {
    return false;
  }
  for (ast::Node* member : members->nodes) {
    if (member->kind != ast::Kind::PropertySignature) {
      return grammarErrorOnNode(member, diagnostics::An_import_attributes_type_may_only_contain_property_signatures);
    }
    auto* propertySignature = member->asPropertySignatureDeclaration();
    if (ast::NodeList* modifiers = propertySignature->modifiers(); modifiers != nullptr) {
      for (ast::Node* modifier : modifiers->nodes) {
        if (modifier->kind == ast::Kind::ReadonlyKeyword) {
          return grammarErrorOnNode(modifier,
                                    diagnostics::An_import_attributes_property_cannot_have_a_readonly_modifier);
        }
      }
    }
    if (propertySignature->type == nullptr) {
      return grammarErrorOnNode(member, diagnostics::An_import_attributes_property_must_have_a_type_annotation);
    }
    if (propertySignature->questionToken() != nullptr) {
      return grammarErrorOnNode(member, diagnostics::An_import_attributes_property_cannot_be_optional);
    }
    ast::Node* name = propertySignature->name();
    if (!(ast::isStringLiteralLike(name) || ast::isIdentifier(name))) {
      return grammarErrorOnNode(
          name, diagnostics::An_import_attributes_property_must_have_a_string_literal_or_identifier_name);
    }
    if (name->text() == "resolution-mode") {
      return grammarErrorOnNode(name, diagnostics::X_0_is_not_a_valid_key_for_an_import_attributes_type,
                                {std::string(name->text())});
    }
    ast::Node* typeNode = propertySignature->type;
    if (!ast::isLiteralTypeNode(typeNode) || !ast::isStringLiteral(typeNode->asLiteralTypeNode()->literal)) {
      return grammarErrorOnNode(typeNode,
                                diagnostics::An_import_attributes_property_must_have_a_string_literal_type_annotation);
    }
  }
  return false;
}

bool Checker::checkGrammarMetaProperty(ast::Node* node) {
  ast::Node* nodeName = node->name();
  std::string nameText(nodeName->text());
  ast::Kind keywordToken = node->asMetaProperty()->keywordToken;
  if (keywordToken == ast::Kind::NewKeyword) {
    if (nameText != "target") {
      return grammarErrorOnNode(nodeName, diagnostics::X_0_is_not_a_valid_meta_property_for_keyword_1_Did_you_mean_2,
                                {nameText, std::string(scanner::tokenToString(keywordToken)), "target"});
    }
  } else if (keywordToken == ast::Kind::ImportKeyword) {
    if (nameText != "meta") {
      bool isCallee = ast::isCallExpression(node->parent) && node->parent->expression() == node;
      if (ast::isImportPhaseMetaProperty(node)) {
        if (!isCallee) {
          return grammarErrorAtPos(node, node->end(), 0, diagnostics::X_0_expected, {"("});
        }
      } else {
        if (isCallee) {
          return grammarErrorOnNode(
              nodeName,
              diagnostics::X_0_is_not_a_valid_meta_property_for_keyword_import_Did_you_mean_meta_defer_or_source,
              {nameText});
        }
        return grammarErrorOnNode(nodeName, diagnostics::X_0_is_not_a_valid_meta_property_for_keyword_1_Did_you_mean_2,
                                  {nameText, std::string(scanner::tokenToString(keywordToken)), "meta"});
      }
    }
  }
  return false;
}

bool Checker::checkGrammarImportCallExpression(ast::Node* node) {
  if (compilerOptions_.verbatimModuleSyntax == core::Tristate::True && moduleKind_ == core::ModuleKind::CommonJS) {
    return grammarErrorOnNode(node, getVerbatimModuleSyntaxErrorMessage(node));
  }
  if (ast::isImportSourceMetaProperty(node->expression())) {
    if (!core::supportsSourcePhaseImports(moduleKind_)) {
      return grammarErrorOnNode(
          node,
          diagnostics::
              Source_phase_imports_are_only_supported_when_the_module_option_is_set_to_esnext_nodenext_or_preserve);
    }
  } else if (ast::isImportDeferMetaProperty(node->expression())) {
    if (!core::supportsDeferredImports(moduleKind_)) {
      return grammarErrorOnNode(
          node, diagnostics::Deferred_imports_are_only_supported_when_the_module_flag_is_set_to_esnext_or_preserve);
    }
  } else if (moduleKind_ == core::ModuleKind::ES2015) {
    return grammarErrorOnNode(
        node,
        diagnostics::
            Dynamic_imports_are_only_supported_when_the_module_flag_is_set_to_es2020_es2022_esnext_commonjs_amd_system_umd_node16_node18_node20_or_nodenext);
  }
  ast::CallExpression* nodeAsCall = node->asCallExpression();
  if (ast::isSourcePhaseImportCall(node) && nodeAsCall->questionDotToken != nullptr) {
    return grammarErrorOnNode(nodeAsCall->questionDotToken,
                              diagnostics::Optional_chaining_cannot_be_used_with_import_source);
  }
  if (nodeAsCall->typeArguments != nullptr) {
    return grammarErrorOnNode(
        node,
        diagnostics::
            This_use_of_import_is_invalid_import_calls_can_be_written_but_they_must_have_parentheses_and_cannot_have_type_arguments);
  }
  ast::NodeList* nodeArguments = nodeAsCall->arguments;
  std::span<ast::Node* const> argumentNodes = nodeArguments->nodes;
  if (!(core::ModuleKind::Node16 <= moduleKind_ && moduleKind_ <= core::ModuleKind::NodeNext) &&
      moduleKind_ != core::ModuleKind::ESNext && moduleKind_ != core::ModuleKind::Preserve) {
    // We are allowed trailing comma after proposal-import-assertions.
    checkGrammarForDisallowedTrailingComma(nodeArguments, diagnostics::Trailing_comma_not_allowed);
    if (argumentNodes.size() > 1) {
      ast::Node* importAttributesArgument = argumentNodes[1];
      return grammarErrorOnNode(
          importAttributesArgument,
          diagnostics::
              Dynamic_imports_only_support_a_second_argument_when_the_module_option_is_set_to_esnext_node16_node18_node20_nodenext_or_preserve);
    }
  }
  if (argumentNodes.empty() || argumentNodes.size() > 2) {
    return grammarErrorOnNode(
        node,
        diagnostics::Dynamic_imports_can_only_accept_a_module_specifier_and_an_optional_set_of_attributes_as_arguments);
  }
  // see: parseArgumentOrArrayLiteralElement...we use this function which parse arguments of callExpression to parse
  // specifier for dynamic import. parseArgumentOrArrayLiteralElement allows spread element to be in an argument list
  // which is not allowed as specifier in dynamic import.
  for (ast::Node* arg : argumentNodes) {
    if (ast::isSpreadElement(arg)) {
      return grammarErrorOnNode(arg, diagnostics::Argument_of_dynamic_import_cannot_be_spread_element);
    }
  }
  return false;
}

}  // namespace tspp::checker
