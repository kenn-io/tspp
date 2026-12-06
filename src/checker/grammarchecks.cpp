// Port of tsc/internal/checker/grammarchecks.go (functions used so far, in Go order).

#include <algorithm>
#include <string>

#include "checker/checker.hpp"
#include "diagnostics/messages.gen.hpp"
#include "jsnum/string.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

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
      recordNotPorted("checkGrammarModifiers:decorator");
      if (firstDecorator == nullptr) {
        firstDecorator = modifier;
      }
      flags |= ast::ModifierFlags::Decorator;
      if (!core::hasFlag(flags, ast::ModifierFlags::Modifier)) {
        hasLeadingDecorators = true;
      } else if (core::hasFlag(flags, ast::ModifierFlags::Export)) {
        sawExportBeforeDecorators = true;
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
  (void)hasLeadingDecorators;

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

bool Checker::checkGrammarTypeArguments(ast::Node* node, ast::NodeList* typeArguments) {
  return checkGrammarForDisallowedTrailingComma(typeArguments, diagnostics::Trailing_comma_not_allowed) ||
         checkGrammarForAtLeastOneTypeArgument(node, typeArguments);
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
    recordNotPorted("checkGrammarAwaitOrAwaitUsing");
  }

  return false;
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
    bool isEnumRef = false;
    if (ast::isPropertyAccessExpression(initializer) || ast::isElementAccessExpression(initializer)) {
      recordNotPorted("isInitializerSimpleLiteralEnumReference");
    }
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

}  // namespace tspp::checker
