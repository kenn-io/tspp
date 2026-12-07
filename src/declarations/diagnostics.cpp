// Port of tsc/internal/transformers/declarations/diagnostics.go.

#include "declarations/diagnostics.hpp"

#include <string>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/emitresolver.hpp"
#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/utilities.hpp"

namespace tspp::declarations {

namespace {

using Selector = const diagnostics::Message* (*)(ast::Node * node, const printer::SymbolAccessibilityResult&);

GetSymbolAccessibilityDiagnostic wrapSimpleDiagnosticSelector(ast::Node* node, Selector selector) {
  return [node,
          selector](const printer::SymbolAccessibilityResult& result) -> std::optional<SymbolAccessibilityDiagnostic> {
    const diagnostics::Message* diagnosticMessage = selector(node, result);
    if (diagnosticMessage == nullptr) {
      return std::nullopt;
    }
    return SymbolAccessibilityDiagnostic{node, diagnosticMessage, ast::getNameOfDeclaration(node)};
  };
}

GetSymbolAccessibilityDiagnostic wrapNamedDiagnosticSelector(ast::Node* node, Selector selector) {
  return [node,
          selector](const printer::SymbolAccessibilityResult& result) -> std::optional<SymbolAccessibilityDiagnostic> {
    const diagnostics::Message* diagnosticMessage = selector(node, result);
    if (diagnosticMessage == nullptr) {
      return std::nullopt;
    }
    ast::Node* name = ast::getNameOfDeclaration(node);
    return SymbolAccessibilityDiagnostic{name, diagnosticMessage, name};
  };
}

GetSymbolAccessibilityDiagnostic wrapFallbackErrorDiagnosticSelector(ast::Node* node, Selector selector) {
  return [node,
          selector](const printer::SymbolAccessibilityResult& result) -> std::optional<SymbolAccessibilityDiagnostic> {
    const diagnostics::Message* diagnosticMessage = selector(node, result);
    if (diagnosticMessage == nullptr) {
      return std::nullopt;
    }
    ast::Node* errorNode = ast::getNameOfDeclaration(node);
    if (errorNode == nullptr) {
      errorNode = node;
    }
    return SymbolAccessibilityDiagnostic{errorNode, diagnosticMessage, nullptr};
  };
}

const diagnostics::Message* selectDiagnosticBasedOnModuleName(const printer::SymbolAccessibilityResult& result,
                                                              const diagnostics::Message& moduleNotNameable,
                                                              const diagnostics::Message& privateModule,
                                                              const diagnostics::Message& nonModule) {
  if (!result.errorModuleName.empty()) {
    if (result.accessibility == printer::SymbolAccessibility::CannotBeNamed) {
      return &moduleNotNameable;
    }
    return &privateModule;
  }
  return &nonModule;
}

const diagnostics::Message* selectDiagnosticBasedOnModuleNameNoNameCheck(
    const printer::SymbolAccessibilityResult& result, const diagnostics::Message& privateModule,
    const diagnostics::Message& nonModule) {
  if (!result.errorModuleName.empty()) {
    return &privateModule;
  }
  return &nonModule;
}

const diagnostics::Message* getAccessorNameVisibilityDiagnosticMessage(
    ast::Node* node, const printer::SymbolAccessibilityResult& result) {
  if (ast::isStatic(node)) {
    return selectDiagnosticBasedOnModuleName(
        result,
        diagnostics::
            Public_static_property_0_of_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
        diagnostics::Public_static_property_0_of_exported_class_has_or_is_using_name_1_from_private_module_2,
        diagnostics::Public_static_property_0_of_exported_class_has_or_is_using_private_name_1);
  }
  if (node->parent->kind == ast::Kind::ClassDeclaration) {
    return selectDiagnosticBasedOnModuleName(
        result,
        diagnostics::
            Public_property_0_of_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
        diagnostics::Public_property_0_of_exported_class_has_or_is_using_name_1_from_private_module_2,
        diagnostics::Public_property_0_of_exported_class_has_or_is_using_private_name_1);
  }
  return selectDiagnosticBasedOnModuleNameNoNameCheck(
      result, diagnostics::Property_0_of_exported_interface_has_or_is_using_name_1_from_private_module_2,
      diagnostics::Property_0_of_exported_interface_has_or_is_using_private_name_1);
}

const diagnostics::Message* getMethodNameVisibilityDiagnosticMessage(ast::Node* node,
                                                                     const printer::SymbolAccessibilityResult& result) {
  if (ast::isStatic(node)) {
    return selectDiagnosticBasedOnModuleName(
        result,
        diagnostics::
            Public_static_method_0_of_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
        diagnostics::Public_static_method_0_of_exported_class_has_or_is_using_name_1_from_private_module_2,
        diagnostics::Public_static_method_0_of_exported_class_has_or_is_using_private_name_1);
  }
  if (node->parent->kind == ast::Kind::ClassDeclaration) {
    return selectDiagnosticBasedOnModuleName(
        result,
        diagnostics::
            Public_method_0_of_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
        diagnostics::Public_method_0_of_exported_class_has_or_is_using_name_1_from_private_module_2,
        diagnostics::Public_method_0_of_exported_class_has_or_is_using_private_name_1);
  }
  return selectDiagnosticBasedOnModuleNameNoNameCheck(
      result, diagnostics::Method_0_of_exported_interface_has_or_is_using_name_1_from_private_module_2,
      diagnostics::Method_0_of_exported_interface_has_or_is_using_private_name_1);
}

const diagnostics::Message* getVariableDeclarationTypeVisibilityDiagnosticMessage(
    ast::Node* node, const printer::SymbolAccessibilityResult& result) {
  if (node->kind == ast::Kind::VariableDeclaration || node->kind == ast::Kind::BindingElement) {
    return selectDiagnosticBasedOnModuleName(
        result, diagnostics::Exported_variable_0_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
        diagnostics::Exported_variable_0_has_or_is_using_name_1_from_private_module_2,
        diagnostics::Exported_variable_0_has_or_is_using_private_name_1);
    // This check is to ensure we don't report error on constructor parameter property as that error would be reported
    // during parameter emit. The only exception here is if the constructor was marked as private. we are not emitting
    // the constructor parameters at all.
  }
  if (node->kind == ast::Kind::PropertyDeclaration || node->kind == ast::Kind::PropertyAccessExpression ||
      node->kind == ast::Kind::ElementAccessExpression || node->kind == ast::Kind::BinaryExpression ||
      node->kind == ast::Kind::PropertySignature ||
      (node->kind == ast::Kind::Parameter && ast::hasSyntacticModifier(node->parent, ast::ModifierFlags::Private))) {
    if (ast::isStatic(node)) {
      return selectDiagnosticBasedOnModuleName(
          result,
          diagnostics::
              Public_static_property_0_of_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
          diagnostics::Public_static_property_0_of_exported_class_has_or_is_using_name_1_from_private_module_2,
          diagnostics::Public_static_property_0_of_exported_class_has_or_is_using_private_name_1);
    }
    if (node->parent->kind == ast::Kind::ClassDeclaration || node->kind == ast::Kind::Parameter) {
      return selectDiagnosticBasedOnModuleName(
          result,
          diagnostics::
              Public_property_0_of_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
          diagnostics::Public_property_0_of_exported_class_has_or_is_using_name_1_from_private_module_2,
          diagnostics::Public_property_0_of_exported_class_has_or_is_using_private_name_1);
    }
    // Interfaces cannot have types that cannot be named
    return selectDiagnosticBasedOnModuleNameNoNameCheck(
        result, diagnostics::Property_0_of_exported_interface_has_or_is_using_name_1_from_private_module_2,
        diagnostics::Property_0_of_exported_interface_has_or_is_using_private_name_1);
  }
  return nullptr;
}

const diagnostics::Message* getAccessorDeclarationTypeVisibilityDiagnosticMessage(
    ast::Node* node, const printer::SymbolAccessibilityResult& result) {
  if (node->kind == ast::Kind::SetAccessor) {
    // Getters can infer the return type from the returned expression, but setters cannot, so the
    // "_from_external_module_1_but_cannot_be_named" case cannot occur.
    if (ast::isStatic(node)) {
      return selectDiagnosticBasedOnModuleNameNoNameCheck(
          result,
          diagnostics::
              Parameter_type_of_public_static_setter_0_from_exported_class_has_or_is_using_name_1_from_private_module_2,
          diagnostics::Parameter_type_of_public_static_setter_0_from_exported_class_has_or_is_using_private_name_1);
    }
    return selectDiagnosticBasedOnModuleNameNoNameCheck(
        result,
        diagnostics::Parameter_type_of_public_setter_0_from_exported_class_has_or_is_using_name_1_from_private_module_2,
        diagnostics::Parameter_type_of_public_setter_0_from_exported_class_has_or_is_using_private_name_1);
  }
  if (ast::isStatic(node)) {
    return selectDiagnosticBasedOnModuleName(
        result,
        diagnostics::
            Return_type_of_public_static_getter_0_from_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
        diagnostics::
            Return_type_of_public_static_getter_0_from_exported_class_has_or_is_using_name_1_from_private_module_2,
        diagnostics::Return_type_of_public_static_getter_0_from_exported_class_has_or_is_using_private_name_1);
  }
  return selectDiagnosticBasedOnModuleName(
      result,
      diagnostics::
          Return_type_of_public_getter_0_from_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
      diagnostics::Return_type_of_public_getter_0_from_exported_class_has_or_is_using_name_1_from_private_module_2,
      diagnostics::Return_type_of_public_getter_0_from_exported_class_has_or_is_using_private_name_1);
}

const diagnostics::Message* getReturnTypeVisibilityDiagnosticMessage(ast::Node* node,
                                                                     const printer::SymbolAccessibilityResult& result) {
  switch (node->kind) {
    case ast::Kind::ConstructSignature:
      // Interfaces cannot have return types that cannot be named
      return selectDiagnosticBasedOnModuleNameNoNameCheck(
          result,
          diagnostics::
              Return_type_of_constructor_signature_from_exported_interface_has_or_is_using_name_0_from_private_module_1,
          diagnostics::Return_type_of_constructor_signature_from_exported_interface_has_or_is_using_private_name_0);
    case ast::Kind::CallSignature:
      // Interfaces cannot have return types that cannot be named
      return selectDiagnosticBasedOnModuleNameNoNameCheck(
          result,
          diagnostics::
              Return_type_of_call_signature_from_exported_interface_has_or_is_using_name_0_from_private_module_1,
          diagnostics::Return_type_of_call_signature_from_exported_interface_has_or_is_using_private_name_0);
    case ast::Kind::IndexSignature:
      // Interfaces cannot have return types that cannot be named
      return selectDiagnosticBasedOnModuleNameNoNameCheck(
          result,
          diagnostics::
              Return_type_of_index_signature_from_exported_interface_has_or_is_using_name_0_from_private_module_1,
          diagnostics::Return_type_of_index_signature_from_exported_interface_has_or_is_using_private_name_0);
    case ast::Kind::MethodDeclaration:
    case ast::Kind::MethodSignature:
      if (ast::isStatic(node)) {
        return selectDiagnosticBasedOnModuleName(
            result,
            diagnostics::
                Return_type_of_public_static_method_from_exported_class_has_or_is_using_name_0_from_external_module_1_but_cannot_be_named,
            diagnostics::
                Return_type_of_public_static_method_from_exported_class_has_or_is_using_name_0_from_private_module_1,
            diagnostics::Return_type_of_public_static_method_from_exported_class_has_or_is_using_private_name_0);
      }
      if (node->parent->kind == ast::Kind::ClassDeclaration) {
        return selectDiagnosticBasedOnModuleName(
            result,
            diagnostics::
                Return_type_of_public_method_from_exported_class_has_or_is_using_name_0_from_external_module_1_but_cannot_be_named,
            diagnostics::Return_type_of_public_method_from_exported_class_has_or_is_using_name_0_from_private_module_1,
            diagnostics::Return_type_of_public_method_from_exported_class_has_or_is_using_private_name_0);
      }
      // Interfaces cannot have return types that cannot be named
      return selectDiagnosticBasedOnModuleNameNoNameCheck(
          result,
          diagnostics::Return_type_of_method_from_exported_interface_has_or_is_using_name_0_from_private_module_1,
          diagnostics::Return_type_of_method_from_exported_interface_has_or_is_using_private_name_0);
    case ast::Kind::FunctionDeclaration:
      return selectDiagnosticBasedOnModuleName(
          result,
          diagnostics::
              Return_type_of_exported_function_has_or_is_using_name_0_from_external_module_1_but_cannot_be_named,
          diagnostics::Return_type_of_exported_function_has_or_is_using_name_0_from_private_module_1,
          diagnostics::Return_type_of_exported_function_has_or_is_using_private_name_0);
    default:
      core::fatal("This is unknown kind for signature");
  }
}

const diagnostics::Message* getParameterDeclarationTypeVisibilityDiagnosticMessage(
    ast::Node* node, const printer::SymbolAccessibilityResult& result) {
  switch (node->parent->kind) {
    case ast::Kind::Constructor:
      return selectDiagnosticBasedOnModuleName(
          result,
          diagnostics::
              Parameter_0_of_constructor_from_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
          diagnostics::Parameter_0_of_constructor_from_exported_class_has_or_is_using_name_1_from_private_module_2,
          diagnostics::Parameter_0_of_constructor_from_exported_class_has_or_is_using_private_name_1);
    case ast::Kind::ConstructSignature:
    case ast::Kind::ConstructorType:
      // Interfaces cannot have parameter types that cannot be named
      return selectDiagnosticBasedOnModuleNameNoNameCheck(
          result,
          diagnostics::
              Parameter_0_of_constructor_signature_from_exported_interface_has_or_is_using_name_1_from_private_module_2,
          diagnostics::Parameter_0_of_constructor_signature_from_exported_interface_has_or_is_using_private_name_1);
    case ast::Kind::CallSignature:
      // Interfaces cannot have parameter types that cannot be named
      return selectDiagnosticBasedOnModuleNameNoNameCheck(
          result,
          diagnostics::
              Parameter_0_of_call_signature_from_exported_interface_has_or_is_using_name_1_from_private_module_2,
          diagnostics::Parameter_0_of_call_signature_from_exported_interface_has_or_is_using_private_name_1);
    case ast::Kind::IndexSignature:
      // Interfaces cannot have parameter types that cannot be named
      return selectDiagnosticBasedOnModuleNameNoNameCheck(
          result,
          diagnostics::
              Parameter_0_of_index_signature_from_exported_interface_has_or_is_using_name_1_from_private_module_2,
          diagnostics::Parameter_0_of_index_signature_from_exported_interface_has_or_is_using_private_name_1);
    case ast::Kind::MethodDeclaration:
    case ast::Kind::MethodSignature:
      if (ast::isStatic(node->parent)) {
        return selectDiagnosticBasedOnModuleName(
            result,
            diagnostics::
                Parameter_0_of_public_static_method_from_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
            diagnostics::
                Parameter_0_of_public_static_method_from_exported_class_has_or_is_using_name_1_from_private_module_2,
            diagnostics::Parameter_0_of_public_static_method_from_exported_class_has_or_is_using_private_name_1);
      }
      if (node->parent->parent->kind == ast::Kind::ClassDeclaration) {
        return selectDiagnosticBasedOnModuleName(
            result,
            diagnostics::
                Parameter_0_of_public_method_from_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
            diagnostics::Parameter_0_of_public_method_from_exported_class_has_or_is_using_name_1_from_private_module_2,
            diagnostics::Parameter_0_of_public_method_from_exported_class_has_or_is_using_private_name_1);
      }
      // Interfaces cannot have parameter types that cannot be named
      return selectDiagnosticBasedOnModuleNameNoNameCheck(
          result,
          diagnostics::Parameter_0_of_method_from_exported_interface_has_or_is_using_name_1_from_private_module_2,
          diagnostics::Parameter_0_of_method_from_exported_interface_has_or_is_using_private_name_1);
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::FunctionType:
    case ast::Kind::ArrowFunction:
    case ast::Kind::FunctionExpression:
      return selectDiagnosticBasedOnModuleName(
          result,
          diagnostics::
              Parameter_0_of_exported_function_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
          diagnostics::Parameter_0_of_exported_function_has_or_is_using_name_1_from_private_module_2,
          diagnostics::Parameter_0_of_exported_function_has_or_is_using_private_name_1);
    case ast::Kind::SetAccessor:
    case ast::Kind::GetAccessor:
      return selectDiagnosticBasedOnModuleName(
          result,
          diagnostics::Parameter_0_of_accessor_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
          diagnostics::Parameter_0_of_accessor_has_or_is_using_name_1_from_private_module_2,
          diagnostics::Parameter_0_of_accessor_has_or_is_using_private_name_1);
    default:
      core::fatal("Unknown parent for parameter");
  }
}

const diagnostics::Message* getTypeParameterConstraintVisibilityDiagnosticMessage(
    ast::Node* node, const printer::SymbolAccessibilityResult& /*result*/) {
  // Type parameter constraints are named by user so we should always be able to name it
  switch (node->parent->kind) {
    case ast::Kind::ClassDeclaration:
      return &diagnostics::Type_parameter_0_of_exported_class_has_or_is_using_private_name_1;
    case ast::Kind::InterfaceDeclaration:
      return &diagnostics::Type_parameter_0_of_exported_interface_has_or_is_using_private_name_1;
    case ast::Kind::MappedType:
      return &diagnostics::Type_parameter_0_of_exported_mapped_object_type_is_using_private_name_1;
    case ast::Kind::ConstructorType:
    case ast::Kind::ConstructSignature:
      return &diagnostics::
          Type_parameter_0_of_constructor_signature_from_exported_interface_has_or_is_using_private_name_1;
    case ast::Kind::CallSignature:
      return &diagnostics::Type_parameter_0_of_call_signature_from_exported_interface_has_or_is_using_private_name_1;
    case ast::Kind::MethodDeclaration:
    case ast::Kind::MethodSignature:
      if (ast::isStatic(node->parent)) {
        return &diagnostics::
            Type_parameter_0_of_public_static_method_from_exported_class_has_or_is_using_private_name_1;
      }
      if (node->parent->parent->kind == ast::Kind::ClassDeclaration) {
        return &diagnostics::Type_parameter_0_of_public_method_from_exported_class_has_or_is_using_private_name_1;
      }
      return &diagnostics::Type_parameter_0_of_method_from_exported_interface_has_or_is_using_private_name_1;
    case ast::Kind::FunctionType:
    case ast::Kind::FunctionDeclaration:
      return &diagnostics::Type_parameter_0_of_exported_function_has_or_is_using_private_name_1;
    case ast::Kind::InferType:
      return &diagnostics::Extends_clause_for_inferred_type_0_has_or_is_using_private_name_1;
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
      return &diagnostics::Type_parameter_0_of_exported_type_alias_has_or_is_using_private_name_1;
    default:
      core::fatal("This is unknown parent for type parameter");
  }
}

const diagnostics::Message* importDeclarationVisibilityDiagnosticMessage(
    ast::Node* /*node*/, const printer::SymbolAccessibilityResult& /*result*/) {
  return &diagnostics::Import_declaration_0_is_using_private_name_1;
}

}  // namespace

GetSymbolAccessibilityDiagnostic createGetSymbolAccessibilityDiagnosticForNodeName(ast::Node* node) {
  if (ast::isSetAccessorDeclaration(node) || ast::isGetAccessorDeclaration(node)) {
    return wrapSimpleDiagnosticSelector(node, getAccessorNameVisibilityDiagnosticMessage);
  }
  if (ast::isMethodDeclaration(node) || ast::isMethodSignatureDeclaration(node)) {
    return wrapSimpleDiagnosticSelector(node, getMethodNameVisibilityDiagnosticMessage);
  }
  return createGetSymbolAccessibilityDiagnosticForNode(node);
}

GetSymbolAccessibilityDiagnostic createGetSymbolAccessibilityDiagnosticForNode(ast::Node* node) {
  if (ast::isVariableDeclaration(node) || ast::isPropertyDeclaration(node) ||
      ast::isPropertySignatureDeclaration(node) || ast::isPropertyAccessExpression(node) ||
      ast::isElementAccessExpression(node) || ast::isBinaryExpression(node) || ast::isBindingElement(node) ||
      ast::isConstructorDeclaration(node)) {
    return wrapSimpleDiagnosticSelector(node, getVariableDeclarationTypeVisibilityDiagnosticMessage);
  }
  if (ast::isSetAccessorDeclaration(node) || ast::isGetAccessorDeclaration(node)) {
    return wrapNamedDiagnosticSelector(node, getAccessorDeclarationTypeVisibilityDiagnosticMessage);
  }
  if (ast::isConstructSignatureDeclaration(node) || ast::isCallSignatureDeclaration(node) ||
      ast::isMethodDeclaration(node) || ast::isMethodSignatureDeclaration(node) || ast::isFunctionDeclaration(node) ||
      ast::isIndexSignatureDeclaration(node)) {
    return wrapFallbackErrorDiagnosticSelector(node, getReturnTypeVisibilityDiagnosticMessage);
  }
  if (ast::isParameterDeclaration(node)) {
    if (ast::isParameterPropertyDeclaration(node, node->parent) &&
        ast::hasSyntacticModifier(node->parent, ast::ModifierFlags::Private)) {
      return wrapSimpleDiagnosticSelector(node, getVariableDeclarationTypeVisibilityDiagnosticMessage);
    }
    return wrapSimpleDiagnosticSelector(node, getParameterDeclarationTypeVisibilityDiagnosticMessage);
  }
  if (ast::isTypeParameterDeclaration(node)) {
    return wrapSimpleDiagnosticSelector(node, getTypeParameterConstraintVisibilityDiagnosticMessage);
  }
  if (ast::isExpressionWithTypeArguments(node) ||
      (ast::isTypeReferenceNode(node) && ast::isHeritageClause(node->parent) &&
       !ast::isClassExpression(node->parent->parent))) {
    // unique node selection behavior, inline closure
    return [node](const printer::SymbolAccessibilityResult&) -> std::optional<SymbolAccessibilityDiagnostic> {
      const diagnostics::Message* diagnosticMessage = nullptr;
      // Heritage clause is written by user so it can always be named
      if (ast::isClassDeclaration(node->parent->parent)) {
        // Class or Interface implemented/extended is inaccessible
        if (ast::isHeritageClause(node->parent) &&
            node->parent->asHeritageClause()->token == ast::Kind::ImplementsKeyword) {
          diagnosticMessage = node->parent->parent->name() != nullptr
                                  ? &diagnostics::Implements_clause_of_exported_class_0_has_or_is_using_private_name_1
                                  : &diagnostics::Default_export_of_the_module_has_or_is_using_private_name_0;
        } else {
          diagnosticMessage = node->parent->parent->name() != nullptr
                                  ? &diagnostics::X_extends_clause_of_exported_class_0_has_or_is_using_private_name_1
                                  : &diagnostics::X_extends_clause_of_exported_class_has_or_is_using_private_name_0;
        }
      } else {
        // interface is inaccessible
        diagnosticMessage = &diagnostics::X_extends_clause_of_exported_interface_0_has_or_is_using_private_name_1;
      }
      return SymbolAccessibilityDiagnostic{node, diagnosticMessage, ast::getNameOfDeclaration(node->parent->parent)};
    };
  }
  if (ast::isImportEqualsDeclaration(node)) {
    return wrapSimpleDiagnosticSelector(node, importDeclarationVisibilityDiagnosticMessage);
  }
  if (ast::isTypeAliasDeclaration(node) || ast::isJSTypeAliasDeclaration(node)) {
    // unique node selection behavior, inline closure
    return [node](const printer::SymbolAccessibilityResult& result) -> std::optional<SymbolAccessibilityDiagnostic> {
      const diagnostics::Message* diagnosticMessage = selectDiagnosticBasedOnModuleNameNoNameCheck(
          result, diagnostics::Exported_type_alias_0_has_or_is_using_private_name_1_from_module_2,
          diagnostics::Exported_type_alias_0_has_or_is_using_private_name_1);
      return SymbolAccessibilityDiagnostic{node->type(), diagnosticMessage, node->name()};
    };
  }
  if (ast::isCallExpression(node)) {
    // JS object.defineProperty call
    // unique node selection behavior, inline closure
    return [node](const printer::SymbolAccessibilityResult& result) -> std::optional<SymbolAccessibilityDiagnostic> {
      const diagnostics::Message* diagnosticMessage = selectDiagnosticBasedOnModuleName(
          result, diagnostics::Exported_variable_0_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
          diagnostics::Exported_variable_0_has_or_is_using_name_1_from_private_module_2,
          diagnostics::Exported_variable_0_has_or_is_using_private_name_1);
      return SymbolAccessibilityDiagnostic{node->arguments()[1], diagnosticMessage, node->arguments()[1]};
    };
  }
  core::fatal("Attempted to set a declaration diagnostic context for unhandled node kind");
}

namespace {

const diagnostics::Message* getRelatedSuggestionByDeclarationKind(ast::Kind kind) {
  switch (kind) {
    case ast::Kind::ArrowFunction:
      return &diagnostics::Add_a_return_type_to_the_function_expression;
    case ast::Kind::FunctionExpression:
      return &diagnostics::Add_a_return_type_to_the_function_expression;
    case ast::Kind::MethodDeclaration:
      return &diagnostics::Add_a_return_type_to_the_method;
    case ast::Kind::GetAccessor:
      return &diagnostics::Add_a_return_type_to_the_get_accessor_declaration;
    case ast::Kind::SetAccessor:
      return &diagnostics::Add_a_type_to_parameter_of_the_set_accessor_declaration;
    case ast::Kind::FunctionDeclaration:
      return &diagnostics::Add_a_return_type_to_the_function_declaration;
    case ast::Kind::ConstructSignature:
      return &diagnostics::Add_a_return_type_to_the_function_declaration;
    case ast::Kind::Parameter:
      return &diagnostics::Add_a_type_annotation_to_the_parameter_0;
    case ast::Kind::VariableDeclaration:
      return &diagnostics::Add_a_type_annotation_to_the_variable_0;
    case ast::Kind::PropertyDeclaration:
      return &diagnostics::Add_a_type_annotation_to_the_property_0;
    case ast::Kind::PropertySignature:
      return &diagnostics::Add_a_type_annotation_to_the_property_0;
    case ast::Kind::ExportAssignment:
      return &diagnostics::Move_the_expression_in_default_export_to_a_variable_and_add_a_type_annotation_to_it;
    default:
      return nullptr;
  }
}

const diagnostics::Message* getErrorByDeclarationKind(ast::Kind kind) {
  switch (kind) {
    case ast::Kind::FunctionExpression:
      return &diagnostics::Function_must_have_an_explicit_return_type_annotation_with_isolatedDeclarations;
    case ast::Kind::FunctionDeclaration:
      return &diagnostics::Function_must_have_an_explicit_return_type_annotation_with_isolatedDeclarations;
    case ast::Kind::ArrowFunction:
      return &diagnostics::Function_must_have_an_explicit_return_type_annotation_with_isolatedDeclarations;
    case ast::Kind::MethodDeclaration:
      return &diagnostics::Method_must_have_an_explicit_return_type_annotation_with_isolatedDeclarations;
    case ast::Kind::ConstructSignature:
      return &diagnostics::Method_must_have_an_explicit_return_type_annotation_with_isolatedDeclarations;
    case ast::Kind::GetAccessor:
      return &diagnostics::At_least_one_accessor_must_have_an_explicit_type_annotation_with_isolatedDeclarations;
    case ast::Kind::SetAccessor:
      return &diagnostics::At_least_one_accessor_must_have_an_explicit_type_annotation_with_isolatedDeclarations;
    case ast::Kind::Parameter:
      return &diagnostics::Parameter_must_have_an_explicit_type_annotation_with_isolatedDeclarations;
    case ast::Kind::VariableDeclaration:
      return &diagnostics::Variable_must_have_an_explicit_type_annotation_with_isolatedDeclarations;
    case ast::Kind::PropertyDeclaration:
      return &diagnostics::Property_must_have_an_explicit_type_annotation_with_isolatedDeclarations;
    case ast::Kind::PropertySignature:
      return &diagnostics::Property_must_have_an_explicit_type_annotation_with_isolatedDeclarations;
    case ast::Kind::ComputedPropertyName:
      return &diagnostics::
          Computed_property_names_on_class_or_object_literals_cannot_be_inferred_with_isolatedDeclarations;
    case ast::Kind::SpreadAssignment:
      return &diagnostics::Objects_that_contain_spread_assignments_can_t_be_inferred_with_isolatedDeclarations;
    case ast::Kind::ShorthandPropertyAssignment:
      return &diagnostics::Objects_that_contain_shorthand_properties_can_t_be_inferred_with_isolatedDeclarations;
    case ast::Kind::ArrayLiteralExpression:
      return &diagnostics::Only_const_arrays_can_be_inferred_with_isolatedDeclarations;
    case ast::Kind::ExportAssignment:
      return &diagnostics::Default_exports_can_t_be_inferred_with_isolatedDeclarations;
    case ast::Kind::SpreadElement:
      return &diagnostics::Arrays_with_spread_elements_can_t_inferred_with_isolatedDeclarations;
    default:
      return nullptr;
  }
}

// Go createDiagnosticForNode with a message the kind tables above may leave nil, which Go would dereference.
ast::DiagnosticPtr createDiagnosticForNode(ast::Node* node, const diagnostics::Message* message,
                                           std::vector<std::string> args = {}) {
  TSPP_ASSERT(message != nullptr, "isolated declarations diagnostic without a message");
  return checker::newDiagnosticForNode(node, *message, std::move(args));
}

bool isDeclarationEnoughForErrors(ast::Node* node) {
  return ast::isExportAssignment(node) || ast::isStatement(node) || ast::isVariableDeclaration(node) ||
         ast::isPropertyDeclaration(node) || ast::isParameterDeclaration(node);
}

bool isFunctionLikeAndNotConstructor(ast::Node* node) {
  return ast::isFunctionLikeDeclaration(node) && !ast::isConstructorDeclaration(node);
}

ast::Node* findNearestDeclaration(ast::Node* node) {
  ast::Node* result = ast::findAncestor(node, [](ast::Node* n) { return isDeclarationEnoughForErrors(n); });
  if (result == nullptr) {
    return nullptr;
  }
  if (ast::isExportAssignment(result)) {
    return result;
  }
  if (ast::isReturnStatement(result)) {
    return ast::findAncestor(result, [](ast::Node* n) { return isFunctionLikeAndNotConstructor(n); });
  }
  if (ast::isStatement(result)) {
    return nullptr;
  }
  return result;
}

void addParentDeclarationRelatedInfo(ast::Node* node, ast::Diagnostic& diag) {
  ast::Node* parentDeclaration = findNearestDeclaration(node);
  if (parentDeclaration == nullptr) {
    return;
  }
  std::string targetStr;
  if (!ast::isExportAssignment(parentDeclaration) && parentDeclaration->name() != nullptr) {
    targetStr = scanner::getTextOfNode(parentDeclaration->name());
  }
  diag.addRelatedInfo(createDiagnosticForNode(
      parentDeclaration, getRelatedSuggestionByDeclarationKind(parentDeclaration->kind), {std::move(targetStr)}));
}

ast::DiagnosticPtr createEntityInTypeNodeError(ast::Node* node) {
  ast::DiagnosticPtr diag = createDiagnosticForNode(
      node, &diagnostics::Type_containing_private_name_0_can_t_be_used_with_isolatedDeclarations,
      {scanner::getTextOfNode(node)});
  addParentDeclarationRelatedInfo(node, *diag);
  return diag;
}

ast::DiagnosticPtr createAccessorTypeError(ast::Node* node) {
  ast::AllAccessorDeclarations allDeclarations =
      ast::getAllAccessorDeclarationsForDeclaration(node, ast::nodeSymbol(node)->declarations());
  ast::Node* getAccessor = allDeclarations.getAccessor;
  ast::Node* setAccessor = allDeclarations.setAccessor;
  ast::Node* targetNode = node;
  if (ast::isSetAccessorDeclaration(node) && !node->parameters().empty()) {
    targetNode = node->parameters()[0];
  }
  ast::DiagnosticPtr diag = createDiagnosticForNode(targetNode, getErrorByDeclarationKind(node->kind));
  if (setAccessor != nullptr) {
    diag->addRelatedInfo(
        createDiagnosticForNode(setAccessor, getRelatedSuggestionByDeclarationKind(setAccessor->kind)));
  }
  if (getAccessor != nullptr) {
    diag->addRelatedInfo(
        createDiagnosticForNode(getAccessor, getRelatedSuggestionByDeclarationKind(getAccessor->kind)));
  }
  return diag;
}

ast::DiagnosticPtr createObjectLiteralError(ast::Node* node) {
  ast::DiagnosticPtr diag = createDiagnosticForNode(node, getErrorByDeclarationKind(node->kind));
  addParentDeclarationRelatedInfo(node, *diag);
  return diag;
}

ast::DiagnosticPtr createArrayLiteralError(ast::Node* node) {
  ast::DiagnosticPtr diag = createDiagnosticForNode(node, getErrorByDeclarationKind(node->kind));
  addParentDeclarationRelatedInfo(node, *diag);
  return diag;
}

ast::DiagnosticPtr createReturnTypeError(ast::Node* node) {
  ast::DiagnosticPtr diag = createDiagnosticForNode(node, getErrorByDeclarationKind(node->kind));
  addParentDeclarationRelatedInfo(node, *diag);
  diag->addRelatedInfo(createDiagnosticForNode(node, getRelatedSuggestionByDeclarationKind(node->kind)));
  return diag;
}

ast::DiagnosticPtr createBindingElementError(ast::Node* node) {
  return createDiagnosticForNode(
      node, &diagnostics::Binding_elements_with_initializers_can_t_be_exported_directly_with_isolatedDeclarations);
}

ast::DiagnosticPtr createVariableOrPropertyError(ast::Node* node) {
  ast::DiagnosticPtr diag = createDiagnosticForNode(node, getErrorByDeclarationKind(node->kind));
  diag->addRelatedInfo(createDiagnosticForNode(node, getRelatedSuggestionByDeclarationKind(node->kind),
                                               {scanner::getTextOfNode(node->name())}));
  return diag;
}

ast::DiagnosticPtr createExpressionErrorEx(ast::Node* node, const diagnostics::Message* diagnosticMessage);

ast::DiagnosticPtr createExpressionError(ast::Node* node) { return createExpressionErrorEx(node, nullptr); }

ast::DiagnosticPtr createClassExpressionError(ast::Node* node) {
  return createExpressionErrorEx(
      node, &diagnostics::Inference_from_class_expressions_is_not_supported_with_isolatedDeclarations);
}

ast::FindAncestorResult isParentForIDDIagnostic(ast::Node* node) {
  if (ast::isExportAssignment(node)) {
    return ast::FindAncestorResult::True;
  }
  if (ast::isStatement(node)) {
    return ast::FindAncestorResult::Quit;
  }
  return !ast::isParenthesizedExpression(node) && !ast::isAssertionExpression(node) ? ast::FindAncestorResult::True
                                                                                    : ast::FindAncestorResult::False;
}

ast::DiagnosticPtr createExpressionErrorEx(ast::Node* node, const diagnostics::Message* diagnosticMessage) {
  ast::Node* parentDeclaration = findNearestDeclaration(node);
  if (parentDeclaration == nullptr) {
    if (diagnosticMessage == nullptr) {
      diagnosticMessage = &diagnostics::Expression_type_can_t_be_inferred_with_isolatedDeclarations;
    }
    return createDiagnosticForNode(node, diagnosticMessage);
  }
  std::string targetStr;
  if (!ast::isExportAssignment(parentDeclaration) && parentDeclaration->name() != nullptr) {
    targetStr = scanner::getTextOfNode(parentDeclaration->name());
  }
  ast::Node* parent = ast::findAncestorOrQuit(node->parent, [](ast::Node* n) { return isParentForIDDIagnostic(n); });
  if (parentDeclaration == parent) {
    if (diagnosticMessage == nullptr) {
      diagnosticMessage = getErrorByDeclarationKind(parentDeclaration->kind);
    }
    ast::DiagnosticPtr diag = createDiagnosticForNode(node, diagnosticMessage);
    diag->addRelatedInfo(createDiagnosticForNode(
        parentDeclaration, getRelatedSuggestionByDeclarationKind(parentDeclaration->kind), {std::move(targetStr)}));
    return diag;
  }
  if (diagnosticMessage == nullptr) {
    diagnosticMessage = &diagnostics::Expression_type_can_t_be_inferred_with_isolatedDeclarations;
  }
  ast::DiagnosticPtr diag = createDiagnosticForNode(node, diagnosticMessage);
  diag->addRelatedInfo(createDiagnosticForNode(
      parentDeclaration, getRelatedSuggestionByDeclarationKind(parentDeclaration->kind), {std::move(targetStr)}));
  diag->addRelatedInfo(createDiagnosticForNode(
      node,
      &diagnostics::Add_satisfies_and_a_type_assertion_to_this_expression_satisfies_T_as_T_to_make_the_type_explicit));
  return diag;
}

}  // namespace

GetIsolatedDeclarationError createGetIsolatedDeclarationErrors(checker::EmitResolver& resolver) {
  auto createParameterError = [&resolver](ast::Node* node) -> ast::DiagnosticPtr {
    if (ast::isSetAccessorDeclaration(node->parent)) {
      return createAccessorTypeError(node->parent);
    }
    // skip checker lock - node builder will already have one
    bool addUndefined = resolver.requiresAddingImplicitUndefined(node, nullptr, nullptr);
    if (!addUndefined && node->initializer() != nullptr) {
      return createExpressionError(node->initializer());
    }
    const diagnostics::Message* message = getErrorByDeclarationKind(node->kind);
    if (addUndefined) {
      message =
          &diagnostics::
              Declaration_emit_for_this_parameter_requires_implicitly_adding_undefined_to_its_type_This_is_not_supported_with_isolatedDeclarations;
    }
    ast::DiagnosticPtr diag = createDiagnosticForNode(node, message);
    std::string targetStr = scanner::getTextOfNode(node->name());
    diag->addRelatedInfo(
        createDiagnosticForNode(node, getRelatedSuggestionByDeclarationKind(node->kind), {std::move(targetStr)}));
    return diag;
  };

  return [createParameterError](ast::Node* node) -> ast::DiagnosticPtr {
    if (ast::findAncestor(node, [](ast::Node* n) { return ast::isHeritageClause(n); }) != nullptr) {
      return createDiagnosticForNode(
          node, &diagnostics::Extends_clause_can_t_contain_an_expression_with_isolatedDeclarations);
    }
    if (ast::isPartOfTypeNode(node) || ast::isTypeQueryNode(node)) {
      return createEntityInTypeNodeError(node);
    }
    if (ast::isEntityName(node) || ast::isEntityNameExpression(node)) {
      return createEntityInTypeNodeError(node);
    }
    switch (node->kind) {
      case ast::Kind::GetAccessor:
      case ast::Kind::SetAccessor:
        return createAccessorTypeError(node);
      case ast::Kind::ComputedPropertyName:
      case ast::Kind::ShorthandPropertyAssignment:
      case ast::Kind::SpreadAssignment:
        return createObjectLiteralError(node);
      case ast::Kind::ArrayLiteralExpression:
      case ast::Kind::SpreadElement:
        return createArrayLiteralError(node);
      case ast::Kind::MethodDeclaration:
      case ast::Kind::ConstructSignature:
      case ast::Kind::FunctionExpression:
      case ast::Kind::ArrowFunction:
      case ast::Kind::FunctionDeclaration:
        return createReturnTypeError(node);
      case ast::Kind::BindingElement:
        return createBindingElementError(node);
      case ast::Kind::PropertyDeclaration:
      case ast::Kind::VariableDeclaration:
        return createVariableOrPropertyError(node);
      case ast::Kind::Parameter:
        return createParameterError(node);
      case ast::Kind::PropertyAssignment:
        return createExpressionError(node->initializer());
      case ast::Kind::ClassExpression:
        return createClassExpressionError(node);
      default:
        return createExpressionError(node);
    }
  };
}

std::optional<SymbolAccessibilityDiagnostic> SymbolAccessibilityDiagnosticContext::getDiagnostic(
    const printer::SymbolAccessibilityResult& symbolAccessibilityResult) const {
  if (custom) {
    return custom(symbolAccessibilityResult);
  }
  if (node == nullptr) {
    core::fatal("Diagnostic emitted without context");
  }
  if (forNodeName) {
    return createGetSymbolAccessibilityDiagnosticForNodeName(node)(symbolAccessibilityResult);
  }
  return createGetSymbolAccessibilityDiagnosticForNode(node)(symbolAccessibilityResult);
}

}  // namespace tspp::declarations
