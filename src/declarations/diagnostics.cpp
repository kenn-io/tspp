// Port of tsc/internal/transformers/declarations/diagnostics.go. The isolatedDeclarations errors are not ported yet.

#include "declarations/diagnostics.hpp"

#include <string>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"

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
