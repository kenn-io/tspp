// Port of tsc/internal/checker/jsx.go: checking JSX elements, fragments, attributes and children, and resolving the
// JSX namespace, factory and intrinsic elements.

#include <algorithm>
#include <climits>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/mapper.hpp"
#include "diagnostics/messages.gen.hpp"
#include "jsnum/jsnum.hpp"
#include "parser/parser.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

namespace tspp::checker {

Type* Checker::checkJsxElement(ast::Node* node, CheckMode /*checkMode*/) {
  checkNodeDeferred(node);
  return getJsxElementTypeAt(node);
}

void Checker::checkJsxElementDeferred(ast::Node* node) {
  ast::JsxElement* jsxElement = node->asJsxElement();
  checkJsxOpeningLikeElementOrOpeningFragment(jsxElement->openingElement);
  // Perform resolution on the closing tag so that rename/go to definition/etc work
  if (isJsxIntrinsicTagName(jsxElement->closingElement->tagName())) {
    getIntrinsicTagSymbol(jsxElement->closingElement);
  } else {
    checkExpression(jsxElement->closingElement->tagName());
  }
  checkJsxChildren(node, CheckMode::Normal);
}

Type* Checker::checkJsxExpression(ast::Node* node, CheckMode checkMode) {
  checkGrammarJsxExpression(node);
  if (node->expression() == nullptr) {
    return errorType_;
  }
  Type* t = checkExpressionEx(node->expression(), checkMode);
  if (node->asJsxExpression()->dotDotDotToken != nullptr && t != anyType_ && !isArrayType(t)) {
    error(node, diagnostics::JSX_spread_child_must_be_an_array_type);
  }
  return t;
}

Type* Checker::checkJsxSelfClosingElement(ast::Node* node, CheckMode /*checkMode*/) {
  checkNodeDeferred(node);
  return getJsxElementTypeAt(node);
}

void Checker::checkJsxSelfClosingElementDeferred(ast::Node* node) { checkJsxOpeningLikeElementOrOpeningFragment(node); }

Type* Checker::checkJsxFragment(ast::Node* node) {
  checkJsxOpeningLikeElementOrOpeningFragment(node->asJsxFragment()->openingFragment);
  // by default, jsx:'react' will use jsxFactory = React.createElement and jsxFragmentFactory = React.Fragment
  // if jsxFactory compiler option is provided, ensure jsxFragmentFactory compiler option or @jsxFrag pragma is
  // provided too
  ast::SourceFile* nodeSourceFile = ast::getSourceFileOfNode(node);
  if (core::getJSXTransformEnabled(compilerOptions_) &&
      (!compilerOptions_.jsxFactory.empty() || ast::getPragmaFromSourceFile(nodeSourceFile, "jsx") != nullptr) &&
      compilerOptions_.jsxFragmentFactory.empty() &&
      ast::getPragmaFromSourceFile(nodeSourceFile, "jsxfrag") == nullptr) {
    const diagnostics::Message& message =
        !compilerOptions_.jsxFactory.empty()
            ? diagnostics::
                  The_jsxFragmentFactory_compiler_option_must_be_provided_to_use_JSX_fragments_with_the_jsxFactory_compiler_option
            : diagnostics::An_jsxFrag_pragma_is_required_when_using_an_jsx_pragma_with_JSX_fragments;
    error(node, message);
  }
  checkJsxChildren(node, CheckMode::Normal);
  Type* t = getJsxElementTypeAt(node);
  return isErrorType(t) ? anyType_ : t;
}

Type* Checker::checkJsxAttributes(ast::Node* node, CheckMode checkMode) {
  checkNodeDeferred(node);
  return createJsxAttributesTypeFromAttributesProperty(node->parent, checkMode);
}

void Checker::checkJsxOpeningLikeElementOrOpeningFragment(ast::Node* node) {
  bool isNodeOpeningLikeElement = ast::isJsxOpeningLikeElement(node);
  if (isNodeOpeningLikeElement) {
    checkGrammarJsxElement(node);
  }
  checkJsxPreconditions(node);
  markJsxAliasReferenced(node);
  Signature* sig = getResolvedSignature(node, nullptr, CheckMode::Normal);
  checkDeprecatedSignature(sig, node);
  if (isNodeOpeningLikeElement) {
    Type* elementTypeConstraint = getJsxElementTypeTypeAt(node);
    if (elementTypeConstraint != nullptr) {
      ast::Node* tagName = node->tagName();
      Type* tagType =
          isJsxIntrinsicTagName(tagName) ? getStringLiteralType(tagName->textString()) : checkExpression(tagName);
      std::vector<ast::DiagnosticPtr> diags;
      if (!checkTypeRelatedToEx(tagType, elementTypeConstraint, &assignableRelation_, tagName,
                                &diagnostics::Its_type_0_is_not_a_valid_JSX_element_type, &diags)) {
        addDiagnostic(ast::newDiagnosticChain(diags[0], diagnostics::X_0_cannot_be_used_as_a_JSX_component,
                                              {scanner::getTextOfNode(tagName)}));
      }
    } else {
      checkJsxReturnAssignableToAppropriateBound(getJsxReferenceKind(node), getReturnTypeOfSignature(sig), node);
    }
  }
}

void Checker::checkJsxPreconditions(ast::Node* errorNode) {
  // Preconditions for using JSX
  if (compilerOptions_.jsx == core::JsxEmit::None) {
    error(errorNode, diagnostics::Cannot_use_JSX_unless_the_jsx_flag_is_provided);
  }
  if (noImplicitAny_ && getJsxElementTypeAt(errorNode) == nullptr) {
    error(errorNode,
          diagnostics::JSX_element_implicitly_has_type_any_because_the_global_type_JSX_Element_does_not_exist);
  }
}

void Checker::checkJsxReturnAssignableToAppropriateBound(JsxReferenceKind refKind, Type* elemInstanceType,
                                                         ast::Node* openingLikeElement) {
  std::vector<ast::DiagnosticPtr> diags;
  switch (refKind) {
    case JsxReferenceKind::Function: {
      Type* sfcReturnConstraint = getJsxStatelessElementTypeAt(openingLikeElement);
      if (sfcReturnConstraint != nullptr) {
        checkTypeRelatedToEx(elemInstanceType, sfcReturnConstraint, &assignableRelation_, openingLikeElement->tagName(),
                             &diagnostics::Its_return_type_0_is_not_a_valid_JSX_element, &diags);
      }
      break;
    }
    case JsxReferenceKind::Component: {
      Type* classConstraint = getJsxElementClassTypeAt(openingLikeElement);
      if (classConstraint != nullptr) {
        // Issue an error if this return type isn't assignable to JSX.ElementClass, failing that
        checkTypeRelatedToEx(elemInstanceType, classConstraint, &assignableRelation_, openingLikeElement->tagName(),
                             &diagnostics::Its_instance_type_0_is_not_a_valid_JSX_element, &diags);
      }
      break;
    }
    default: {
      Type* sfcReturnConstraint = getJsxStatelessElementTypeAt(openingLikeElement);
      Type* classConstraint = getJsxElementClassTypeAt(openingLikeElement);
      if (sfcReturnConstraint == nullptr || classConstraint == nullptr) {
        return;
      }
      std::array<Type*, 2> parts = {sfcReturnConstraint, classConstraint};
      Type* combined = getUnionType(parts);
      checkTypeRelatedToEx(elemInstanceType, combined, &assignableRelation_, openingLikeElement->tagName(),
                           &diagnostics::Its_element_type_0_is_not_a_valid_JSX_element, &diags);
      break;
    }
  }
  if (!diags.empty()) {
    addDiagnostic(ast::newDiagnosticChain(diags[0], diagnostics::X_0_cannot_be_used_as_a_JSX_component,
                                          {scanner::getTextOfNode(openingLikeElement->tagName())}));
  }
}

std::vector<Type*> Checker::inferJsxTypeArguments(ast::Node* node, Signature* signature, CheckMode checkMode,
                                                  InferenceContext* context) {
  Type* paramType = getEffectiveFirstArgumentForJsxSignature(signature, node);
  Type* checkAttrType = checkExpressionWithContextualType(node->attributes(), paramType, context, checkMode);
  inferTypes(context->inferences, checkAttrType, paramType, InferencePriorityNone, false);
  return getInferredTypes(context);
}

Type* Checker::getContextualTypeForJsxExpression(ast::Node* node, ContextFlags contextFlags) {
  if (ast::isJsxAttributeLike(node->parent)) {
    return getContextualType(node, contextFlags);
  }
  if (ast::isJsxElement(node->parent)) {
    return getContextualTypeForChildJsxExpression(node->parent, node, contextFlags);
  }
  return nullptr;
}

Type* Checker::getContextualTypeForJsxAttribute(ast::Node* attribute, ContextFlags contextFlags) {
  // When we trying to resolve JsxOpeningLikeElement as a stateless function element, we will already give its
  // attributes a contextual type which is a type of the parameter of the signature we are trying out.
  // If there is no contextual type (e.g. we are trying to resolve stateful component), get attributes type from
  // resolving element's tagName
  if (ast::isJsxAttribute(attribute)) {
    Type* attributesType = getApparentTypeOfContextualType(attribute->parent, contextFlags);
    if (attributesType == nullptr || isTypeAny(attributesType)) {
      return nullptr;
    }
    return getTypeOfPropertyOfContextualType(attributesType, attribute->name()->textString());
  }
  return getContextualType(attribute->parent, contextFlags);
}

Type* Checker::getContextualJsxElementAttributesType(ast::Node* node, ContextFlags contextFlags) {
  if (ast::isJsxOpeningElement(node) && contextFlags != ContextFlags::IgnoreNodeInferences) {
    int32_t index = findContextualNode(node->parent, contextFlags == ContextFlags::None);
    if (index >= 0) {
      // Contextually applied type is moved from attributes up to the outer jsx attributes so when walking up from
      // the children they get hit. _However_ to hit them from the _attributes_ we must look for them here; otherwise
      // we'll used the declared type (as below) instead!
      return contextualInfos_[static_cast<size_t>(index)].t;
    }
  }
  return getContextualTypeForArgumentAtIndex(node, 0);
}

Type* Checker::getContextualTypeForChildJsxExpression(ast::Node* node, ast::Node* child, ContextFlags contextFlags) {
  Type* attributesType =
      getApparentTypeOfContextualType(node->asJsxElement()->openingElement->attributes(), contextFlags);
  // JSX expression is in children of JSX Element, we will look for an "children" attribute (we get the name from
  // JSX.ElementAttributesProperty)
  std::string_view jsxChildrenPropertyName = getJsxElementChildrenPropertyName(getJsxNamespaceAt(node));
  if (!(attributesType != nullptr && !isTypeAny(attributesType) &&
        jsxChildrenPropertyName != ast::internalSymbolNameMissing && !jsxChildrenPropertyName.empty())) {
    return nullptr;
  }
  std::vector<ast::Node*> realChildren = ast::getSemanticJsxChildren(node->children()->nodes);
  auto it = std::ranges::find(realChildren, child);
  int32_t childIndex = it == realChildren.end() ? -1 : static_cast<int32_t>(it - realChildren.begin());
  Type* childFieldType = getTypeOfPropertyOfContextualType(attributesType, jsxChildrenPropertyName);
  if (childFieldType == nullptr) {
    return nullptr;
  }
  if (realChildren.size() == 1) {
    return childFieldType;
  }
  return mapTypeEx(
      childFieldType,
      [this, childIndex](Type* t) -> Type* {
        if (isArrayLikeType(t)) {
          return getIndexedAccessType(t, getNumberLiteralType(jsnum::Number(static_cast<double>(childIndex))));
        }
        return t;
      },
      true /*noReductions*/);
}

Type* Checker::discriminateContextualTypeByJSXAttributes(ast::Node* node, Type* contextualType) {
  DiscriminatedContextualTypeKey key{node, contextualType->id};
  if (auto it = discriminatedContextualTypes_.find(key);
      it != discriminatedContextualTypes_.end() && it->second != nullptr) {
    return it->second;
  }
  std::string_view jsxChildrenPropertyName = getJsxElementChildrenPropertyName(getJsxNamespaceAt(node));
  std::vector<ast::Node*> discriminantProperties;
  for (ast::Node* p : node->properties()) {
    ast::Symbol* symbol = ast::nodeSymbol(p);
    if (symbol == nullptr || !ast::isJsxAttribute(p)) {
      continue;
    }
    ast::Node* initializer = p->initializer();
    if ((initializer == nullptr || isPossiblyDiscriminantValue(initializer)) &&
        isDiscriminantProperty(contextualType, symbol->name())) {
      discriminantProperties.push_back(p);
    }
  }
  std::vector<ast::Symbol*> discriminantMembers;
  for (ast::Symbol* s : getPropertiesOfType(contextualType)) {
    ast::Symbol* nodeSym = ast::nodeSymbol(node);
    if (!core::hasFlag(s->flags(), ast::SymbolFlags::Optional) || nodeSym == nullptr) {
      continue;
    }
    ast::Node* element = node->parent->parent;
    if (s->name() == jsxChildrenPropertyName && ast::isJsxElement(element) &&
        !ast::getSemanticJsxChildren(element->children()->nodes).empty()) {
      continue;
    }
    ast::SymbolTable* members = nodeSym->members();
    if ((members == nullptr || members->get(s->name()) == nullptr) &&
        isDiscriminantProperty(contextualType, s->name())) {
      discriminantMembers.push_back(s);
    }
  }
  ObjectLiteralDiscriminator discriminator(this, discriminantProperties, discriminantMembers);
  Type* discriminated = discriminateTypeByDiscriminableItems(contextualType, discriminator);
  discriminatedContextualTypes_[key] = discriminated;
  return discriminated;
}

bool Checker::elaborateJsxComponents(ast::Node* node, Type* source, Type* target, Relation* relation,
                                     std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  bool reportedError = false;
  for (ast::Node* prop : node->properties()) {
    if (!ast::isJsxSpreadAttribute(prop)) {
      std::string propName = prop->name()->textString();
      if (!isHyphenatedJsxName(propName)) {
        Type* nameType = getStringLiteralType(propName);
        if (nameType != nullptr && !core::hasFlag(nameType->flags, TypeFlags::Never)) {
          reportedError = elaborateElement(source, target, relation, prop->name(), prop->initializer(), nameType,
                                           nullptr, {}, diagnosticOutput) ||
                          reportedError;
        }
      }
    }
  }
  if (ast::isJsxOpeningElement(node->parent) && ast::isJsxElement(node->parent->parent)) {
    ast::Node* containingElement = node->parent->parent;  // Containing JSXElement
    std::string_view childrenPropName = getJsxElementChildrenPropertyName(getJsxNamespaceAt(node));
    if (childrenPropName == ast::internalSymbolNameMissing) {
      childrenPropName = "children";
    }
    Type* childrenNameType = getStringLiteralType(childrenPropName);
    Type* childrenTargetType = getIndexedAccessType(target, childrenNameType);
    std::vector<ast::Node*> validChildren = ast::getSemanticJsxChildren(containingElement->children()->nodes);
    if (validChildren.empty()) {
      return reportedError;
    }
    bool moreThanOneRealChildren = validChildren.size() > 1;
    Type* arrayLikeTargetParts = nullptr;
    Type* nonArrayLikeTargetParts = nullptr;
    Type* iterableType = getGlobalTypeCached("Iterable", 3 /*arity*/, false /*reportErrors*/);
    if (iterableType != emptyGenericType_) {
      Type* anyIterable = createIterableType(anyType_);
      arrayLikeTargetParts =
          filterType(childrenTargetType, [this, anyIterable](Type* t) { return isTypeAssignableTo(t, anyIterable); });
      nonArrayLikeTargetParts =
          filterType(childrenTargetType, [this, anyIterable](Type* t) { return !isTypeAssignableTo(t, anyIterable); });
    } else {
      arrayLikeTargetParts = filterType(childrenTargetType, [this](Type* t) { return isArrayOrTupleLikeType(t); });
      nonArrayLikeTargetParts = filterType(childrenTargetType, [this](Type* t) { return !isArrayOrTupleLikeType(t); });
    }
    const diagnostics::Message* invalidTextDiagnostic = nullptr;
    std::vector<std::string> invalidTextDiagnosticArgs;
    InvalidTextDiagnostic getInvalidTextualChildDiagnostic =
        [&]() -> std::pair<const diagnostics::Message*, std::vector<std::string>> {
      if (invalidTextDiagnostic == nullptr) {
        std::string tagNameText = scanner::getTextOfNode(node->parent->tagName());
        invalidTextDiagnostic =
            &diagnostics::
                X_0_components_don_t_accept_text_as_child_elements_Text_in_JSX_has_the_type_string_but_the_expected_type_of_1_is_2;
        invalidTextDiagnosticArgs = {tagNameText, std::string(childrenPropName), typeToString(childrenTargetType)};
      }
      return {invalidTextDiagnostic, invalidTextDiagnosticArgs};
    };
    if (moreThanOneRealChildren) {
      if (arrayLikeTargetParts != neverType_) {
        Type* realSource = createTupleType(checkJsxChildren(containingElement, CheckMode::Normal));
        std::vector<JsxElaborationElement> children =
            generateJsxChildren(containingElement, getInvalidTextualChildDiagnostic);
        reportedError = elaborateIterableOrArrayLikeTargetElementwise(children, realSource, arrayLikeTargetParts,
                                                                      relation, diagnosticOutput) ||
                        reportedError;
      } else if (!isTypeRelatedTo(getIndexedAccessType(source, childrenNameType), childrenTargetType, relation)) {
        // arity mismatch
        ast::DiagnosticPtr diag = error(
            containingElement->asJsxElement()->openingElement->tagName(),
            diagnostics::This_JSX_tag_s_0_prop_expects_a_single_child_of_type_1_but_multiple_children_were_provided,
            {std::string(childrenPropName), typeToString(childrenTargetType)});
        reportDiagnostic(diag, diagnosticOutput);
        reportedError = true;
      }
    } else {
      if (nonArrayLikeTargetParts != neverType_) {
        ast::Node* child = validChildren[0];
        JsxElaborationElement e =
            getElaborationElementForJsxChild(child, childrenNameType, getInvalidTextualChildDiagnostic);
        if (e.errorNode != nullptr) {
          reportedError = elaborateElement(source, target, relation, e.errorNode, e.innerExpression, e.nameType,
                                           nullptr, e.createDiagnostic, diagnosticOutput) ||
                          reportedError;
        }
      } else if (!isTypeRelatedTo(getIndexedAccessType(source, childrenNameType), childrenTargetType, relation)) {
        // arity mismatch
        ast::DiagnosticPtr diag = error(
            containingElement->asJsxElement()->openingElement->tagName(),
            diagnostics::
                This_JSX_tag_s_0_prop_expects_type_1_which_requires_multiple_children_but_only_a_single_child_was_provided,
            {std::string(childrenPropName), typeToString(childrenTargetType)});
        reportDiagnostic(diag, diagnosticOutput);
        reportedError = true;
      }
    }
  }
  return reportedError;
}

// Go returns a lazy iterator; its consumer reads every element, so the elements are collected eagerly here.
std::vector<Checker::JsxElaborationElement> Checker::generateJsxChildren(
    ast::Node* node, const InvalidTextDiagnostic& getInvalidTextDiagnostic) {
  std::vector<JsxElaborationElement> result;
  int32_t memberOffset = 0;
  std::span<ast::Node* const> children = node->children()->nodes;
  for (size_t i = 0; i < children.size(); ++i) {
    Type* nameType = getNumberLiteralType(jsnum::Number(static_cast<double>(static_cast<int32_t>(i) - memberOffset)));
    JsxElaborationElement e = getElaborationElementForJsxChild(children[i], nameType, getInvalidTextDiagnostic);
    if (e.errorNode != nullptr) {
      result.push_back(std::move(e));
    } else {
      memberOffset++;
    }
  }
  return result;
}

Checker::JsxElaborationElement Checker::getElaborationElementForJsxChild(
    ast::Node* child, Type* nameType, const InvalidTextDiagnostic& getInvalidTextDiagnostic) {
  switch (child->kind) {
    case ast::Kind::JsxExpression:
      // child is of the type of the expression
      return JsxElaborationElement{child, child->expression(), nameType, {}};
    case ast::Kind::JsxText: {
      if (child->asJsxText()->containsOnlyTriviaWhiteSpaces) {
        // Whitespace only jsx text isn't real jsx text
        return JsxElaborationElement{};
      }
      // child is a string
      return JsxElaborationElement{child, nullptr, nameType, [getInvalidTextDiagnostic](ast::Node* prop) {
                                     auto [errorMessage, errorArgs] = getInvalidTextDiagnostic();
                                     return newDiagnosticForNode(prop, *errorMessage, errorArgs);
                                   }};
    }
    case ast::Kind::JsxElement:
    case ast::Kind::JsxSelfClosingElement:
    case ast::Kind::JsxFragment:
      // child is of type JSX.Element
      return JsxElaborationElement{child, child, nameType, {}};
    default:
      core::fatal("Unhandled case in getElaborationElementForJsxChild");
  }
}

bool Checker::elaborateIterableOrArrayLikeTargetElementwise(std::span<const JsxElaborationElement> iterator,
                                                            Type* source, Type* target, Relation* relation,
                                                            std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  Type* tupleOrArrayLikeTargetParts = filterType(target, [this](Type* t) { return isArrayOrTupleLikeType(t); });
  Type* nonTupleOrArrayLikeTargetParts = filterType(target, [this](Type* t) { return !isArrayOrTupleLikeType(t); });
  // If `nonTupleOrArrayLikeTargetParts` is not `never`, then that should mean `Iterable` is defined.
  Type* iterationType = nullptr;
  if (nonTupleOrArrayLikeTargetParts != neverType_) {
    iterationType = getIterationTypeOfIterable(IterationUse::ForOf, IterationTypeKind::Yield,
                                               nonTupleOrArrayLikeTargetParts, nullptr /*errorNode*/);
  }
  bool reportedError = false;
  for (const JsxElaborationElement& e : iterator) {
    ast::Node* prop = e.errorNode;
    ast::Node* next = e.innerExpression;
    Type* nameType = e.nameType;
    Type* targetPropType = iterationType;
    Type* targetIndexedPropType = nullptr;
    if (tupleOrArrayLikeTargetParts != neverType_) {
      targetIndexedPropType = getBestMatchIndexedAccessTypeOrUndefined(source, tupleOrArrayLikeTargetParts, nameType);
    }
    if (targetIndexedPropType != nullptr && !core::hasFlag(targetIndexedPropType->flags, TypeFlags::IndexedAccess)) {
      if (iterationType != nullptr) {
        std::array<Type*, 2> parts = {iterationType, targetIndexedPropType};
        targetPropType = getUnionType(parts);
      } else {
        targetPropType = targetIndexedPropType;
      }
    }
    if (targetPropType == nullptr) {
      continue;
    }
    Type* sourcePropType = getIndexedAccessTypeOrUndefined(source, nameType, AccessFlags::None, nullptr, nullptr);
    if (sourcePropType == nullptr) {
      continue;
    }
    std::string propName = getPropertyNameFromIndex(nameType, nullptr /*accessNode*/);
    if (!checkTypeRelatedTo(sourcePropType, targetPropType, relation, nullptr /*errorNode*/)) {
      bool elaborated = next != nullptr && elaborateError(next, sourcePropType, targetPropType, relation,
                                                          nullptr /*headMessage*/, diagnosticOutput);
      reportedError = true;
      if (!elaborated) {
        // Issue error on the prop itself, since the prop couldn't elaborate the error. Use the expression type, if
        // available.
        Type* specificSource = sourcePropType;
        if (next != nullptr) {
          specificSource = checkExpressionForMutableLocationWithContextualType(next, sourcePropType);
        }
        if (e.createDiagnostic) {
          // Use the custom diagnostic factory if provided (e.g., for JSX text children with dynamic error messages)
          reportDiagnostic(e.createDiagnostic(prop), diagnosticOutput);
        } else if (exactOptionalPropertyTypes_ && isExactOptionalPropertyMismatch(specificSource, targetPropType)) {
          ast::DiagnosticPtr diag = newDiagnosticForNode(
              prop,
              diagnostics::
                  Type_0_is_not_assignable_to_type_1_with_exactOptionalPropertyTypes_Colon_true_Consider_adding_undefined_to_the_type_of_the_target,
              {typeToString(specificSource), typeToString(targetPropType)});
          reportDiagnostic(diag, diagnosticOutput);
        } else {
          auto isOptionalProp = [this, &propName](Type* t) {
            if (propName == ast::internalSymbolNameMissing) {
              return false;
            }
            ast::Symbol* p = getPropertyOfType(t, propName);
            return core::hasFlag((p != nullptr ? p : unknownSymbol_)->flags(), ast::SymbolFlags::Optional);
          };
          bool targetIsOptional = isOptionalProp(tupleOrArrayLikeTargetParts);
          bool sourceIsOptional = isOptionalProp(source);
          targetPropType = removeMissingType(targetPropType, targetIsOptional);
          sourcePropType = removeMissingType(sourcePropType, targetIsOptional && sourceIsOptional);
          bool result = checkTypeRelatedToEx(specificSource, targetPropType, relation, prop, nullptr, diagnosticOutput);
          if (result && specificSource != sourcePropType) {
            // If for whatever reason the expression type doesn't yield an error, make sure we still issue an error
            // on the sourcePropType
            checkTypeRelatedToEx(sourcePropType, targetPropType, relation, prop, nullptr, diagnosticOutput);
          }
        }
      }
    }
  }
  return reportedError;
}

ast::Symbol* Checker::getSuggestedSymbolForNonexistentJSXAttribute(std::string_view name, Type* containingType) {
  std::span<ast::Symbol* const> properties = getPropertiesOfType(containingType);
  ast::Symbol* jsxSpecific = nullptr;
  auto find = [&](std::string_view wanted) -> ast::Symbol* {
    for (ast::Symbol* x : properties) {
      if (x->name() == wanted) {
        return x;
      }
    }
    return nullptr;
  };
  if (name == "for") {
    jsxSpecific = find("htmlFor");
  } else if (name == "class") {
    jsxSpecific = find("className");
  }
  if (jsxSpecific != nullptr) {
    return jsxSpecific;
  }
  return getSpellingSuggestionForName(name, properties, ast::SymbolFlags::Value);
}

Type* Checker::getJSXFragmentType(ast::Node* node) {
  // An opening fragment is required in order for `getJsxNamespace` to give the fragment factory
  SourceFileLinks* links = sourceFileLinks_.get(ast::getSourceFileOfNode(node));
  if (links->jsxFragmentType != nullptr) {
    return links->jsxFragmentType;
  }
  std::string jsxFragmentFactoryName = getJsxNamespace(node);
  // #38720/60122, allow null as jsxFragmentFactory
  bool shouldResolveFactoryReference =
      (compilerOptions_.jsx == core::JsxEmit::React || !compilerOptions_.jsxFragmentFactory.empty()) &&
      jsxFragmentFactoryName != "null";
  if (!shouldResolveFactoryReference) {
    links->jsxFragmentType = anyType_;
    return links->jsxFragmentType;
  }
  ast::Symbol* jsxFactorySymbol = getJsxNamespaceContainerForImplicitImport(node);
  if (jsxFactorySymbol == nullptr) {
    bool shouldModuleRefErr =
        compilerOptions_.jsx != core::JsxEmit::Preserve && compilerOptions_.jsx != core::JsxEmit::ReactNative;
    ast::SymbolFlags flags = ast::SymbolFlags::Value;
    if (!shouldModuleRefErr) {
      flags &= ~ast::SymbolFlags::Enum;
    }
    jsxFactorySymbol = resolveName(
        node, jsxFragmentFactoryName, flags,
        &diagnostics::Using_JSX_fragments_requires_fragment_factory_0_to_be_in_scope_but_it_could_not_be_found,
        true /*isUse*/, false /*excludeGlobals*/);
  }
  if (jsxFactorySymbol == nullptr) {
    links->jsxFragmentType = errorType_;
    return links->jsxFragmentType;
  }
  if (jsxFactorySymbol->name() == ReactNames::Fragment) {
    links->jsxFragmentType = getTypeOfSymbol(jsxFactorySymbol);
    return links->jsxFragmentType;
  }
  ast::Symbol* resolvedAlias = jsxFactorySymbol;
  if (core::hasFlag(jsxFactorySymbol->flags(), ast::SymbolFlags::Alias)) {
    resolvedAlias = resolveAlias(jsxFactorySymbol);
  }
  ast::SymbolTable* reactExports = getExportsOfSymbol(resolvedAlias);
  ast::Symbol* typeSymbol = getSymbol(reactExports, ReactNames::Fragment, ast::SymbolFlags::BlockScopedVariable);
  if (typeSymbol != nullptr) {
    links->jsxFragmentType = getTypeOfSymbol(typeSymbol);
  } else {
    links->jsxFragmentType = errorType_;
  }
  return links->jsxFragmentType;
}

Signature* Checker::resolveJsxOpeningLikeElement(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                                 CheckMode checkMode) {
  bool isJsxOpenFragment = ast::isJsxOpeningFragment(node);
  Type* exprTypes = nullptr;
  if (!isJsxOpenFragment) {
    if (isJsxIntrinsicTagName(node->tagName())) {
      Type* result = getIntrinsicAttributesTypeFromJsxOpeningLikeElement(node);
      Signature* fakeSignature = createSignatureForJSXIntrinsic(node, result);
      checkTypeAssignableToAndOptionallyElaborate(
          checkExpressionWithContextualType(node->attributes(),
                                            getEffectiveFirstArgumentForJsxSignature(fakeSignature, node),
                                            nullptr /*inferenceContext*/, CheckMode::Normal),
          result, node->tagName(), node->attributes(), nullptr, nullptr);
      std::span<ast::Node* const> typeArguments = node->typeArguments();
      if (!typeArguments.empty()) {
        checkSourceElements(typeArguments);
        ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
        ast::NodeList* typeArgumentList = node->typeArgumentList();
        core::TextRange loc =
            core::newTextRange(scanner::skipTrivia(sourceFile->text, typeArgumentList->pos()), typeArgumentList->end());
        addDiagnostic(ast::newDiagnostic(sourceFile, loc, diagnostics::Expected_0_type_arguments_but_got_1,
                                         {"0", std::to_string(typeArguments.size())}));
      }
      return fakeSignature;
    }
    exprTypes = checkExpression(node->tagName());
  } else {
    exprTypes = getJSXFragmentType(node);
  }
  Type* apparentType = getApparentType(exprTypes);
  if (isErrorType(apparentType)) {
    return resolveErrorCall(node);
  }
  std::vector<Signature*> signatures = getUninstantiatedJsxSignaturesOfType(exprTypes, node);
  if (isUntypedFunctionCall(exprTypes, apparentType, signatures.size(), 0 /*constructSignatures*/)) {
    return resolveUntypedCall(node);
  }
  if (signatures.empty()) {
    // We found no signatures at all, which is an error
    if (isJsxOpenFragment) {
      error(node, diagnostics::JSX_element_type_0_does_not_have_any_construct_or_call_signatures,
            {scanner::getTextOfNode(node)});
    } else {
      error(node->tagName(), diagnostics::JSX_element_type_0_does_not_have_any_construct_or_call_signatures,
            {scanner::getTextOfNode(node->tagName())});
    }
    return resolveErrorCall(node);
  }
  return resolveCall(node, signatures, candidatesOutArray, checkMode, SignatureFlags::None, nullptr);
}

// The part of Go getSymbolAtLocation that a JSX tag name reaches (getSymbolOfNameOrPropertyAccessExpression): an
// identifier resolves as a value without resolving aliases, and a property access has the symbol its check recorded.
ast::Symbol* Checker::getSymbolOfJsxTagName(ast::Node* tagName) {
  if (core::hasFlag(tagName->flags, ast::NodeFlags::InWithStatement) || ast::nodeIsMissing(tagName)) {
    return nullptr;
  }
  if (ast::isIdentifier(tagName)) {
    return resolveEntityName(tagName, ast::SymbolFlags::Value, true /*ignoreErrors*/, true /*dontResolveAlias*/,
                             nullptr);
  }
  if (ast::isPropertyAccessExpression(tagName)) {
    if (ast::Symbol* cached = tryGetCachedResolvedSymbol(tagName); cached != nullptr) {
      return cached;
    }
    checkPropertyAccessExpression(tagName, CheckMode::Normal, false /*writeOnly*/);
    ast::Symbol* resolved = tryGetCachedResolvedSymbol(tagName);
    if (resolved == nullptr && !ast::isPrivateIdentifier(tagName->name())) {
      ast::Symbol* indexSymbol = getApplicableIndexSymbol(checkExpressionCached(tagName->expression()),
                                                          getLiteralTypeFromPropertyName(tagName->name()));
      if (indexSymbol != nullptr) {
        TSPP_CENSUS_NODE_MISS(ResolvedSymbol, tagName);
      }
      symbolNodeLinks_.get(tagName)->resolvedSymbol = indexSymbol;
      resolved = indexSymbol;
    }
    return resolved;
  }
  recordNotPorted("getSymbolAtLocation");
  return nullptr;
}

// Check if the given signature can possibly be a signature called by the JSX opening-like element.
// @param node a JSX opening-like element we are trying to figure its call signature
// @param signature a candidate signature we are trying whether it is a call signature
// @param relation a relationship to check parameter and argument type
bool Checker::checkApplicableSignatureForJsxCallLikeElement(ast::Node* node, Signature* signature, Relation* relation,
                                                            CheckMode checkMode, bool reportErrors,
                                                            std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  // Stateless function components can have maximum of three arguments: "props", "context", and "updater".
  // However "context" and "updater" are implicit and can't be specify by users. Only the first parameter, props,
  // can be specified by users through attributes property.
  Type* paramType = getEffectiveFirstArgumentForJsxSignature(signature, node);
  Type* attributesType = nullptr;
  if (ast::isJsxOpeningFragment(node)) {
    attributesType = createJsxAttributesTypeFromAttributesProperty(node, CheckMode::Normal);
  } else {
    attributesType =
        checkExpressionWithContextualType(node->attributes(), paramType, nullptr /*inferenceContext*/, checkMode);
  }
  auto checkTagNameDoesNotExpectTooManyArguments = [&]() -> bool {
    if (getJsxNamespaceContainerForImplicitImport(node) != nullptr) {
      // factory is implicitly jsx/jsxdev - assume it fits the bill, since we don't strongly look for the
      // jsx/jsxs/jsxDEV factory APIs anywhere else (at least not yet)
      return true;
    }
    // We assume fragments have the correct arity since the node does not have attributes
    Type* tagType = nullptr;
    if ((ast::isJsxOpeningElement(node) || ast::isJsxSelfClosingElement(node)) &&
        !(isJsxIntrinsicTagName(node->tagName()) || ast::isJsxNamespacedName(node->tagName()))) {
      tagType = checkExpression(node->tagName());
    }
    if (tagType == nullptr) {
      return true;
    }
    std::span<Signature* const> tagCallSignatures = getSignaturesOfType(tagType, SignatureKind::Call);
    if (tagCallSignatures.empty()) {
      return true;
    }
    ast::Node* factory = getJsxFactoryEntity(node);
    if (factory == nullptr) {
      return true;
    }
    ast::Symbol* factorySymbol =
        resolveEntityName(factory, ast::SymbolFlags::Value, true /*ignoreErrors*/, false /*dontResolveAlias*/, node);
    if (factorySymbol == nullptr) {
      return true;
    }
    Type* factoryType = getTypeOfSymbol(factorySymbol);
    std::span<Signature* const> callSignatures = getSignaturesOfType(factoryType, SignatureKind::Call);
    if (callSignatures.empty()) {
      return true;
    }
    bool hasFirstParamSignatures = false;
    int32_t maxParamCount = 0;
    // Check that _some_ first parameter expects a FC-like thing, and that some overload of the SFC expects an
    // acceptable number of arguments
    for (Signature* sig : callSignatures) {
      Type* firstparam = getTypeAtPosition(sig, 0);
      std::span<Signature* const> signaturesOfParam = getSignaturesOfType(firstparam, SignatureKind::Call);
      if (signaturesOfParam.empty()) {
        continue;
      }
      for (Signature* paramSig : signaturesOfParam) {
        hasFirstParamSignatures = true;
        if (hasEffectiveRestParameter(paramSig)) {
          // some signature has a rest param, so function components can have an arbitrary number of arguments
          return true;
        }
        int32_t paramCount = getParameterCount(paramSig);
        if (paramCount > maxParamCount) {
          maxParamCount = paramCount;
        }
      }
    }
    if (!hasFirstParamSignatures) {
      // Not a single signature had a first parameter which expected a signature - for back compat, and
      // to guard against generic factories which won't have signatures directly, do not error
      return true;
    }
    int32_t absoluteMinArgCount = INT32_MAX;
    for (Signature* tagSig : tagCallSignatures) {
      int32_t tagRequiredArgCount = getMinArgumentCount(tagSig);
      if (tagRequiredArgCount < absoluteMinArgCount) {
        absoluteMinArgCount = tagRequiredArgCount;
      }
    }
    if (absoluteMinArgCount <= maxParamCount) {
      // some signature accepts the number of arguments the function component provides
      return true;
    }
    if (reportErrors) {
      ast::Node* tagName = node->tagName();
      // We will not report errors in this function for fragments, since we do not check them in this function
      ast::DiagnosticPtr diag = newDiagnosticForNode(
          tagName, diagnostics::Tag_0_expects_at_least_1_arguments_but_the_JSX_factory_2_provides_at_most_3,
          {entityNameToString(tagName), std::to_string(absoluteMinArgCount), entityNameToString(factory),
           std::to_string(maxParamCount)});
      ast::Symbol* tagNameSymbol = getSymbolOfJsxTagName(tagName);
      if (tagNameSymbol != nullptr && tagNameSymbol->valueDeclaration() != nullptr) {
        diag->addRelatedInfo(newDiagnosticForNode(tagNameSymbol->valueDeclaration(), diagnostics::X_0_is_declared_here,
                                                  {entityNameToString(tagName)}));
      }
      reportDiagnostic(diag, diagnosticOutput);
    }
    return false;
  };
  Type* checkAttributesType = core::hasFlag(checkMode, CheckMode::SkipContextSensitive)
                                  ? getRegularTypeOfObjectLiteral(attributesType)
                                  : attributesType;
  if (!checkTagNameDoesNotExpectTooManyArguments()) {
    return false;
  }
  ast::Node* errorNode = nullptr;
  if (reportErrors) {
    errorNode = ast::isJsxOpeningFragment(node) ? node : node->tagName();
  }
  ast::Node* attributes = ast::isJsxOpeningFragment(node) ? nullptr : node->attributes();
  return checkTypeRelatedToAndOptionallyElaborate(checkAttributesType, paramType, relation, errorNode, attributes,
                                                  nullptr, diagnosticOutput);
}

// Get attributes type of the JSX opening-like element. The result is from resolving "attributes" property of the
// opening-like element.
//
// @param openingLikeElement a JSX opening-like element
// @return an anonymous type (similar to the one returned by checkObjectLiteral) in which its properties are attributes
// property.
// @remarks Because this function calls getSpreadType, it needs to use the same checks as checkObjectLiteral,
// which also calls getSpreadType.
Type* Checker::createJsxAttributesTypeFromAttributesProperty(ast::Node* openingLikeElement, CheckMode checkMode) {
  SpreadOrder spreadOrder;
  ScopedSpreadOrder numbering(*this, &spreadOrder);
  ast::SymbolTable* allAttributesTable = strictNullChecks_ ? ast::newSymbolTable(arena_) : nullptr;
  ast::SymbolTable* attributesTable = ast::newSymbolTable(arena_);
  ast::Symbol* attributesSymbol = nullptr;
  ast::Node* attributeParent = openingLikeElement;
  Type* spread = emptyJsxObjectType_;
  bool hasSpreadAnyType = false;
  Type* typeToIntersect = nullptr;
  bool explicitlySpecifyChildrenAttribute = false;
  ObjectFlags objectFlags = ObjectFlags::JsxAttributes;
  auto createJsxAttributesType = [&]() -> Type* {
    objectFlags |= ObjectFlags::FreshLiteral;
    Type* result = newAnonymousType(attributesSymbol, attributesTable, {}, {}, {});
    result->objectFlags |= objectFlags | ObjectFlags::ObjectLiteral | ObjectFlags::ContainsObjectOrArrayLiteral;
    return result;
  };
  std::string_view jsxChildrenPropertyName = getJsxElementChildrenPropertyName(getJsxNamespaceAt(openingLikeElement));
  bool isJsxOpenFragment = ast::isJsxOpeningFragment(openingLikeElement);
  if (!isJsxOpenFragment) {
    ast::Node* attributes = openingLikeElement->attributes();
    attributesSymbol = ast::nodeSymbol(attributes);
    attributeParent = attributes;
    Type* contextualType = getContextualType(attributes, ContextFlags::None);
    // Create anonymous type from given attributes symbol table.
    // @param symbol a symbol of JsxAttributes containing attributes corresponding to attributesTable
    // @param attributesTable a symbol table of attributes property
    for (ast::Node* attributeDecl : attributes->properties()) {
      ast::Symbol* member = ast::nodeSymbol(attributeDecl);
      if (ast::isJsxAttribute(attributeDecl)) {
        Type* exprType = checkJsxAttribute(attributeDecl, checkMode);
        objectFlags |= exprType->objectFlags & ObjectFlags::PropagatingFlags;
        ast::Symbol* attributeSymbol = newSymbol(ast::SymbolFlags::Property | member->flags(), member->name());
        attributeSymbol->setDeclarations(arena_, member->declarations());
        attributeSymbol->setParent(member->parent());
        if (member->valueDeclaration() != nullptr) {
          attributeSymbol->setValueDeclaration(member->valueDeclaration());
        }
        ValueSymbolLinks* links = valueSymbolLinks_.get(attributeSymbol);
        links->resolvedType = exprType;
        links->target = member;
        attributesTable->set(arena_, attributeSymbol->name(), attributeSymbol);
        if (allAttributesTable != nullptr) {
          allAttributesTable->set(arena_, attributeSymbol->name(), attributeSymbol);
        }
        if (attributeDecl->name()->textString() == jsxChildrenPropertyName) {
          explicitlySpecifyChildrenAttribute = true;
        }
        if (contextualType != nullptr && core::hasFlag(checkMode, CheckMode::Inferential) &&
            !core::hasFlag(checkMode, CheckMode::SkipContextSensitive) && isContextSensitive(attributeDecl)) {
          InferenceContext* inferenceContext = getInferenceContext(attributes);
          TSPP_ASSERT(inferenceContext != nullptr,
                      "In CheckMode.Inferential we should always have an inference context");
          ast::Node* inferenceNode = attributeDecl->initializer()->expression();
          addIntraExpressionInferenceSite(inferenceContext, inferenceNode, exprType);
        }
      } else {
        TSPP_ASSERT(attributeDecl->kind == ast::Kind::JsxSpreadAttribute, "expected a JSX spread attribute");
        if (attributesTable->size() != 0) {
          Type* attributesType = createJsxAttributesType();  // first: it adds FreshLiteral to objectFlags
          spread = getSpreadType(spread, attributesType, attributesSymbol, objectFlags, false /*readonly*/);
          attributesTable = ast::newSymbolTable(arena_);
        }
        Type* exprType =
            getReducedType(checkExpressionEx(attributeDecl->expression(), checkMode & CheckMode::Inferential));
        if (isTypeAny(exprType)) {
          hasSpreadAnyType = true;
        }
        if (isValidSpreadType(exprType)) {
          spread = getSpreadType(spread, exprType, attributesSymbol, objectFlags, false /*readonly*/);
          if (allAttributesTable != nullptr) {
            checkSpreadPropOverrides(exprType, allAttributesTable, attributeDecl);
          }
        } else {
          error(attributeDecl->expression(), diagnostics::Spread_types_may_only_be_created_from_object_types);
          if (typeToIntersect != nullptr) {
            std::array<Type*, 2> parts = {typeToIntersect, exprType};
            typeToIntersect = getIntersectionType(parts);
          } else {
            typeToIntersect = exprType;
          }
        }
      }
    }
    if (!hasSpreadAnyType) {
      if (attributesTable->size() != 0) {
        Type* attributesType = createJsxAttributesType();  // first: it adds FreshLiteral to objectFlags
        spread = getSpreadType(spread, attributesType, attributesSymbol, objectFlags, false /*readonly*/);
      }
    }
  }
  auto parentHasSemanticJsxChildren = [](ast::Node* element) -> bool {
    // Handle children attribute
    ast::Node* parent = element->parent;
    if (parent == nullptr) {
      return false;
    }
    std::span<ast::Node* const> children;
    if (ast::isJsxElement(parent)) {
      // We have to check that openingElement of the parent is the one we are visiting as this may not be true for
      // selfClosingElement
      if (parent->asJsxElement()->openingElement == element) {
        children = parent->children()->nodes;
      }
    } else if (ast::isJsxFragment(parent)) {
      if (parent->asJsxFragment()->openingFragment == element) {
        children = parent->children()->nodes;
      }
    }
    return !ast::getSemanticJsxChildren(children).empty();
  };
  if (parentHasSemanticJsxChildren(openingLikeElement)) {
    std::vector<Type*> childTypes = checkJsxChildren(openingLikeElement->parent, checkMode);
    if (!hasSpreadAnyType && jsxChildrenPropertyName != ast::internalSymbolNameMissing &&
        !jsxChildrenPropertyName.empty()) {
      // Error if there is a attribute named "children" explicitly specified and children element.
      // This is because children element will overwrite the value from attributes.
      // Note: we will not warn "children" attribute overwritten if "children" attribute is specified in object spread.
      if (explicitlySpecifyChildrenAttribute) {
        error(attributeParent, diagnostics::X_0_are_specified_twice_The_attribute_named_0_will_be_overwritten,
              {std::string(jsxChildrenPropertyName)});
      }
      Type* childrenContextualType = nullptr;
      if (ast::isJsxOpeningElement(openingLikeElement)) {
        if (Type* contextualType =
                getApparentTypeOfContextualType(openingLikeElement->attributes(), ContextFlags::None);
            contextualType != nullptr) {
          childrenContextualType = getTypeOfPropertyOfContextualType(contextualType, jsxChildrenPropertyName);
        }
      }
      // If there are children in the body of JSX element, create dummy attribute "children" with the union of
      // children types so that it will pass the attribute checking process
      ast::Symbol* childrenPropSymbol = newSymbol(ast::SymbolFlags::Property, jsxChildrenPropertyName);
      ValueSymbolLinks* links = valueSymbolLinks_.get(childrenPropSymbol);
      if (childTypes.size() == 1) {
        links->resolvedType = childTypes[0];
      } else if (childrenContextualType != nullptr &&
                 someType(childrenContextualType, [this](Type* t) { return isTupleLikeType(t); })) {
        links->resolvedType = createTupleType(childTypes);
      } else {
        links->resolvedType = createArrayType(getUnionType(childTypes));
      }
      // Fake up a property declaration for the children
      ast::Node* declaration = factory_->newPropertySignatureDeclaration(
          nullptr, factory_->newIdentifier(jsxChildrenPropertyName), nullptr /*postfixToken*/, nullptr /*type*/,
          nullptr /*initializer*/);
      declaration->parent = attributeParent;
      declaration->asPropertySignatureDeclaration()->symbol = childrenPropSymbol;
      childrenPropSymbol->setValueDeclaration(declaration);
      ast::SymbolTable* childPropMap = ast::newSymbolTable(arena_);
      childPropMap->set(arena_, jsxChildrenPropertyName, childrenPropSymbol);
      spread = getSpreadType(spread, newAnonymousType(attributesSymbol, childPropMap, {}, {}, {}), attributesSymbol,
                             objectFlags | getPropagatingFlagsOfTypes(childTypes, TypeFlags::None), false /*readonly*/);
    }
  }
  if (hasSpreadAnyType) {
    return anyType_;
  }
  if (typeToIntersect != nullptr) {
    if (spread != emptyJsxObjectType_) {
      std::array<Type*, 2> parts = {typeToIntersect, spread};
      return getIntersectionType(parts);
    }
    return typeToIntersect;
  }
  if (spread == emptyJsxObjectType_) {
    return createJsxAttributesType();
  }
  return spread;
}

Type* Checker::checkJsxAttribute(ast::Node* node, CheckMode checkMode) {
  if (node->initializer() != nullptr) {
    return checkExpressionForMutableLocation(node->initializer(), checkMode);
  }
  // <Elem attr /> is sugar for <Elem attr={true} />
  return trueType_;
}

std::vector<Type*> Checker::checkJsxChildren(ast::Node* node, CheckMode checkMode) {
  std::vector<Type*> childTypes;
  for (ast::Node* child : node->children()->nodes) {
    // In React, JSX text that contains only whitespaces will be ignored so we don't want to type-check that
    // because then type of children property will have constituent of string type.
    if (ast::isJsxText(child)) {
      if (!child->asJsxText()->containsOnlyTriviaWhiteSpaces) {
        childTypes.push_back(stringType_);
      }
    } else if (ast::isJsxExpression(child) && child->expression() == nullptr) {
      // empty jsx expressions don't *really* count as present children
      continue;
    } else {
      childTypes.push_back(checkExpressionForMutableLocation(child, checkMode));
    }
  }
  return childTypes;
}

std::vector<Signature*> Checker::getUninstantiatedJsxSignaturesOfType(Type* elementType, ast::Node* caller) {
  if (core::hasFlag(elementType->flags, TypeFlags::String)) {
    return {anySignature_};
  }
  if (core::hasFlag(elementType->flags, TypeFlags::StringLiteral)) {
    Type* intrinsicType = getIntrinsicAttributesTypeFromStringLiteralType(elementType, caller);
    if (intrinsicType == nullptr) {
      error(caller, diagnostics::Property_0_does_not_exist_on_type_1,
            {std::string(getStringLiteralValue(elementType)), "JSX." + std::string(JsxNames::IntrinsicElements)});
      return {};
    }
    Signature* fakeSignature = createSignatureForJSXIntrinsic(caller, intrinsicType);
    return {fakeSignature};
  }
  Type* apparentElemType = getApparentType(elementType);
  // Resolve the signatures, preferring constructor
  std::span<Signature* const> signatures = getSignaturesOfType(apparentElemType, SignatureKind::Construct);
  if (signatures.empty()) {
    // No construct signatures, try call signatures
    signatures = getSignaturesOfType(apparentElemType, SignatureKind::Call);
  }
  if (signatures.empty() && core::hasFlag(apparentElemType->flags, TypeFlags::Union)) {
    // If each member has some combination of new/call signatures; make a union signature list for those
    std::vector<std::vector<Signature*>> lists;
    for (Type* t : apparentElemType->types()) {
      lists.push_back(getUninstantiatedJsxSignaturesOfType(t, caller));
    }
    std::vector<std::span<Signature* const>> spans(lists.begin(), lists.end());
    return getUnionSignatures(spans);
  }
  return {signatures.begin(), signatures.end()};
}

Type* Checker::getEffectiveFirstArgumentForJsxSignature(Signature* signature, ast::Node* node) {
  if (ast::isJsxOpeningFragment(node) || getJsxReferenceKind(node) != JsxReferenceKind::Component) {
    return getJsxPropsTypeFromCallSignature(signature, node);
  }
  return getJsxPropsTypeFromClassType(signature, node);
}

Type* Checker::getJsxPropsTypeFromCallSignature(Signature* sig, ast::Node* context) {
  Type* propsType = getTypeOfFirstParameterOfSignatureWithFallback(sig, unknownType_);
  propsType = getJsxManagedAttributesFromLocatedAttributes(context, getJsxNamespaceAt(context), propsType);
  Type* intrinsicAttribs = getJsxType(JsxNames::IntrinsicAttributes, context);
  if (!isErrorType(intrinsicAttribs)) {
    propsType = intersectTypes(intrinsicAttribs, propsType);
  }
  return propsType;
}

Type* Checker::getJsxPropsTypeFromClassType(Signature* sig, ast::Node* context) {
  ast::Symbol* ns = getJsxNamespaceAt(context);
  std::string_view forcedLookupLocation = getJsxElementPropertiesName(ns);
  Type* attributesType = nullptr;
  if (forcedLookupLocation == ast::internalSymbolNameMissing) {
    attributesType = getTypeOfFirstParameterOfSignatureWithFallback(sig, unknownType_);
  } else if (forcedLookupLocation.empty()) {
    attributesType = getReturnTypeOfSignature(sig);
  } else {
    attributesType = getJsxPropsTypeForSignatureFromMember(sig, forcedLookupLocation);
    if (attributesType == nullptr && !context->attributes()->properties().empty()) {
      // There is no property named 'props' on this instance type
      error(context, diagnostics::JSX_element_class_does_not_support_attributes_because_it_does_not_have_a_0_property,
            {std::string(forcedLookupLocation)});
    }
  }
  if (attributesType == nullptr) {
    return unknownType_;
  }
  attributesType = getJsxManagedAttributesFromLocatedAttributes(context, ns, attributesType);
  if (isTypeAny(attributesType)) {
    // Props is of type 'any' or unknown
    return attributesType;
  }
  // Normal case -- add in IntrinsicClassAttributes<T> and IntrinsicAttributes
  Type* apparentAttributesType = attributesType;
  Type* intrinsicClassAttribs = getJsxType(JsxNames::IntrinsicClassAttributes, context);
  if (!isErrorType(intrinsicClassAttribs)) {
    // Go dereferences the symbol unconditionally and panics when JSX.IntrinsicClassAttributes has none (an alias of
    // any).
    TSPP_ASSERT(intrinsicClassAttribs->symbol != nullptr, "JSX.IntrinsicClassAttributes has no symbol");
    std::vector<Type*> typeParams = getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(intrinsicClassAttribs->symbol);
    Type* hostClassType = getReturnTypeOfSignature(sig);
    Type* libraryManagedAttributeType = nullptr;
    if (!typeParams.empty()) {
      // apply JSX.IntrinsicClassAttributes<hostClassType, ...>
      std::array<Type*, 1> hostArgs = {hostClassType};
      std::vector<Type*> inferredArgs =
          fillMissingTypeArguments(hostArgs, typeParams, getMinTypeArgumentCount(typeParams), ast::isInJSFile(context));
      libraryManagedAttributeType =
          instantiateType(intrinsicClassAttribs, newTypeMapper(arena_, typeParams, inferredArgs));
    } else {
      libraryManagedAttributeType = intrinsicClassAttribs;
    }
    apparentAttributesType = intersectTypes(libraryManagedAttributeType, apparentAttributesType);
  }
  Type* intrinsicAttribs = getJsxType(JsxNames::IntrinsicAttributes, context);
  if (!isErrorType(intrinsicAttribs)) {
    apparentAttributesType = intersectTypes(intrinsicAttribs, apparentAttributesType);
  }
  return apparentAttributesType;
}

Type* Checker::getJsxPropsTypeForSignatureFromMember(Signature* sig, std::string_view forcedLookupLocation) {
  CompositeSignature* composite = signatureComposite(sig);
  if (composite != nullptr) {
    // JSX Elements using the legacy `props`-field based lookup (eg, react class components) need to treat the
    // `props` member as an input instead of an output position when resolving the signature. We need to go back to
    // the input signatures of the composite signature, get the type of `props` on each return type individually, and
    // then _intersect them_, rather than union them (as would normally occur for a union signature). It's an
    // unfortunate quirk of looking in the output of the signature for the type we want to use for the input.
    // The default behavior of `getTypeOfFirstParameterOfSignatureWithFallback` when no `props` member name is defined
    // is much more sane.
    std::vector<Type*> results;
    for (Signature* signature : composite->signatures) {
      Type* instance = getReturnTypeOfSignature(signature);
      if (isTypeAny(instance)) {
        return instance;
      }
      Type* propType = getTypeOfPropertyOfType(instance, forcedLookupLocation);
      if (propType == nullptr) {
        return nullptr;
      }
      results.push_back(propType);
    }
    // Same result for both union and intersection signatures
    return getIntersectionType(results);
  }
  Type* instanceType = getReturnTypeOfSignature(sig);
  if (isTypeAny(instanceType)) {
    return instanceType;
  }
  return getTypeOfPropertyOfType(instanceType, forcedLookupLocation);
}

Type* Checker::getJsxManagedAttributesFromLocatedAttributes(ast::Node* context, ast::Symbol* ns, Type* attributesType) {
  ast::Symbol* managedSym = getJsxLibraryManagedAttributes(ns);
  if (managedSym != nullptr) {
    Type* ctorType = getStaticTypeOfReferencedJsxConstructor(context);
    std::array<Type*, 2> typeArguments = {ctorType, attributesType};
    Type* result = instantiateAliasOrInterfaceWithDefaults(managedSym, typeArguments, ast::isInJSFile(context));
    if (result != nullptr) {
      return result;
    }
  }
  return attributesType;
}

Type* Checker::instantiateAliasOrInterfaceWithDefaults(ast::Symbol* managedSym, std::span<Type* const> typeArguments,
                                                       bool inJavaScript) {
  Type* declaredManagedType = getDeclaredTypeOfSymbol(managedSym);
  // fetches interface type, or initializes symbol links type parameters
  if (core::hasFlag(managedSym->flags(), ast::SymbolFlags::TypeAlias)) {
    const TypeAliasLinks* aliasLinks = typeAliasLinks_.tryGet(managedSym);
    std::span<Type* const> params = aliasLinks != nullptr ? aliasLinks->typeParameters : std::span<Type* const>{};
    if (params.size() >= typeArguments.size()) {
      std::vector<Type*> args =
          fillMissingTypeArguments(typeArguments, params, static_cast<int32_t>(typeArguments.size()), inJavaScript);
      if (args.empty()) {
        return declaredManagedType;
      }
      return getTypeAliasInstantiation(managedSym, args, nullptr);
    }
  }
  if (core::hasFlag(declaredManagedType->objectFlags, ObjectFlags::ClassOrInterface) &&
      declaredManagedType->asInterfaceType()->typeParameters().size() >= typeArguments.size()) {
    std::vector<Type*> args =
        fillMissingTypeArguments(typeArguments, declaredManagedType->asInterfaceType()->typeParameters(),
                                 static_cast<int32_t>(typeArguments.size()), inJavaScript);
    return createTypeReference(declaredManagedType, args);
  }
  return nullptr;
}

ast::Symbol* Checker::getJsxLibraryManagedAttributes(ast::Symbol* jsxNamespace) {
  if (jsxNamespace != nullptr) {
    return getSymbol(jsxNamespace->exports(), JsxNames::LibraryManagedAttributes, ast::SymbolFlags::Type);
  }
  return nullptr;
}

ast::Symbol* Checker::getJsxElementTypeSymbol(ast::Symbol* jsxNamespace) {
  // JSX.ElementType [symbol]
  if (jsxNamespace != nullptr) {
    return getSymbol(jsxNamespace->exports(), JsxNames::ElementType, ast::SymbolFlags::Type);
  }
  return nullptr;
}

// e.g. "props" for React.d.ts,
// or InternalSymbolNameMissing if ElementAttributesProperty doesn't exist (which means all
// non-intrinsic elements' attributes type is 'any'),
// or "" if it has 0 properties (which means every
// non-intrinsic elements' attributes type is the element instance type)
std::string_view Checker::getJsxElementPropertiesName(ast::Symbol* jsxNamespace) {
  return getNameFromJsxElementAttributesContainer(JsxNames::ElementAttributesPropertyNameContainer, jsxNamespace);
}

std::string_view Checker::getJsxElementChildrenPropertyName(ast::Symbol* jsxNamespace) {
  if (compilerOptions_.jsx == core::JsxEmit::ReactJSX || compilerOptions_.jsx == core::JsxEmit::ReactJSXDev) {
    // In these JsxEmit modes the children property is fixed to 'children'
    return "children";
  }
  return getNameFromJsxElementAttributesContainer(JsxNames::ElementChildrenAttributeNameContainer, jsxNamespace);
}

// Look into JSX namespace and then look for container with matching name as nameOfAttribPropContainer.
// Get a single property from that container if existed. Report an error if there are more than one property.
//
// @param nameOfAttribPropContainer a string of value JsxNames.ElementAttributesPropertyNameContainer or
// JsxNames.ElementChildrenAttributeNameContainer if other string is given or the container doesn't exist, return
// undefined.
std::string_view Checker::getNameFromJsxElementAttributesContainer(std::string_view nameOfAttribPropContainer,
                                                                   ast::Symbol* jsxNamespace) {
  // JSX.ElementAttributesProperty | JSX.ElementChildrenAttribute [symbol]
  if (jsxNamespace != nullptr) {
    ast::Symbol* jsxElementAttribPropInterfaceSym =
        getSymbol(jsxNamespace->exports(), nameOfAttribPropContainer, ast::SymbolFlags::Type);
    if (jsxElementAttribPropInterfaceSym != nullptr) {
      Type* jsxElementAttribPropInterfaceType = getDeclaredTypeOfSymbol(jsxElementAttribPropInterfaceSym);
      std::span<ast::Symbol* const> propertiesOfJsxElementAttribPropInterface =
          getPropertiesOfType(jsxElementAttribPropInterfaceType);
      // Element Attributes has zero properties, so the element attributes type will be the class instance type
      if (propertiesOfJsxElementAttribPropInterface.empty()) {
        return "";
      }
      if (propertiesOfJsxElementAttribPropInterface.size() == 1) {
        return propertiesOfJsxElementAttribPropInterface[0]->name();
      }
      if (propertiesOfJsxElementAttribPropInterface.size() > 1 &&
          !jsxElementAttribPropInterfaceSym->declarations().empty()) {
        // More than one property on ElementAttributesProperty is an error
        error(jsxElementAttribPropInterfaceSym->declarations()[0],
              diagnostics::The_global_type_JSX_0_may_not_have_more_than_one_property,
              {std::string(nameOfAttribPropContainer)});
      }
    }
  }
  return ast::internalSymbolNameMissing;
}

Type* Checker::getStaticTypeOfReferencedJsxConstructor(ast::Node* context) {
  if (ast::isJsxOpeningFragment(context)) {
    return getJSXFragmentType(context);
  }
  if (isJsxIntrinsicTagName(context->tagName())) {
    Type* result = getIntrinsicAttributesTypeFromJsxOpeningLikeElement(context);
    Signature* fakeSignature = createSignatureForJSXIntrinsic(context, result);
    return getOrCreateTypeFromSignature(fakeSignature);
  }
  Type* tagType = checkExpressionCached(context->tagName());
  if (core::hasFlag(tagType->flags, TypeFlags::StringLiteral)) {
    Type* result = getIntrinsicAttributesTypeFromStringLiteralType(tagType, context);
    if (result == nullptr) {
      return errorType_;
    }
    Signature* fakeSignature = createSignatureForJSXIntrinsic(context, result);
    return getOrCreateTypeFromSignature(fakeSignature);
  }
  return tagType;
}

Type* Checker::getIntrinsicAttributesTypeFromStringLiteralType(Type* t, ast::Node* location) {
  // If the elemType is a stringLiteral type, we can then provide a check to make sure that the string literal type is
  // one of the Jsx intrinsic element type
  // For example:
  //      var CustomTag: "h1" = "h1";
  //      <CustomTag> Hello World </CustomTag>
  Type* intrinsicElementsType = getJsxType(JsxNames::IntrinsicElements, location);
  if (!isErrorType(intrinsicElementsType)) {
    std::string_view stringLiteralTypeName = getStringLiteralValue(t);
    ast::Symbol* intrinsicProp = getPropertyOfType(intrinsicElementsType, stringLiteralTypeName);
    if (intrinsicProp != nullptr) {
      return getTypeOfSymbol(intrinsicProp);
    }
    Type* indexSignatureType = getIndexTypeOfType(intrinsicElementsType, stringType_);
    if (indexSignatureType != nullptr) {
      return indexSignatureType;
    }
    return nullptr;
  }
  // If we need to report an error, we already done so here. So just return any to prevent any more error downstream
  return anyType_;
}

JsxReferenceKind Checker::getJsxReferenceKind(ast::Node* node) {
  if (isJsxIntrinsicTagName(node->tagName())) {
    return JsxReferenceKind::Mixed;
  }
  Type* tagType = getApparentType(checkExpression(node->tagName()));
  if (!getSignaturesOfType(tagType, SignatureKind::Construct).empty()) {
    return JsxReferenceKind::Component;
  }
  if (!getSignaturesOfType(tagType, SignatureKind::Call).empty()) {
    return JsxReferenceKind::Function;
  }
  return JsxReferenceKind::Mixed;
}

Signature* Checker::createSignatureForJSXIntrinsic(ast::Node* node, Type* result) {
  Type* elementType = errorType_;
  if (ast::Symbol* ns = getJsxNamespaceAt(node); ns != nullptr) {
    if (ast::Symbol* typeSymbol = getSymbol(getExportsOfSymbol(ns), JsxNames::Element, ast::SymbolFlags::Type);
        typeSymbol != nullptr) {
      elementType = getDeclaredTypeOfSymbol(typeSymbol);
    }
  }
  ast::Symbol* parameterSymbol = newSymbol(ast::SymbolFlags::FunctionScopedVariable, "props");
  valueSymbolLinks_.get(parameterSymbol)->resolvedType = result;
  std::array<ast::Symbol*, 1> parameters = {parameterSymbol};
  return newSignature(SignatureFlags::None, nullptr, {}, nullptr, arena_.copyArray<ast::Symbol*>(parameters),
                      elementType, nullptr, 1);
}

// Get attributes type of the given intrinsic opening-like Jsx element by resolving the tag name.
// The function is intended to be called from a function which has checked that the opening element is an intrinsic
// element.
// @param node an intrinsic JSX opening-like element
Type* Checker::getIntrinsicAttributesTypeFromJsxOpeningLikeElement(ast::Node* node) {
  TSPP_ASSERT(isJsxIntrinsicTagName(node->tagName()), "expected an intrinsic JSX tag name");
  JsxElementLinks* links = jsxElementLinks_.get(node);
  if (links->resolvedJsxElementAttributesType != nullptr) {
    return links->resolvedJsxElementAttributesType;
  }
  ast::Symbol* symbol = getIntrinsicTagSymbol(node);
  if (core::hasFlag(links->jsxFlags, JsxFlags::IntrinsicNamedElement)) {
    Type* t = getTypeOfSymbol(symbol);
    links->resolvedJsxElementAttributesType = t != nullptr ? t : errorType_;
    return links->resolvedJsxElementAttributesType;
  }
  if (core::hasFlag(links->jsxFlags, JsxFlags::IntrinsicIndexedElement)) {
    IndexInfo* indexInfo =
        getApplicableIndexInfoForName(getJsxType(JsxNames::IntrinsicElements, node), node->tagName()->textString());
    if (indexInfo != nullptr) {
      links->resolvedJsxElementAttributesType = indexInfo->valueType;
      return links->resolvedJsxElementAttributesType;
    }
  }
  links->resolvedJsxElementAttributesType = errorType_;
  return links->resolvedJsxElementAttributesType;
}

// Looks up an intrinsic tag name and returns a symbol that either points to an intrinsic
// property (in which case nodeLinks.jsxFlags will be IntrinsicNamedElement) or an intrinsic
// string index signature (in which case nodeLinks.jsxFlags will be IntrinsicIndexedElement).
// May also return unknownSymbol if both of these lookups fail.
ast::Symbol* Checker::getIntrinsicTagSymbol(ast::Node* node) {
  SymbolNodeLinks* links = symbolNodeLinks_.get(node);
  if (links->resolvedSymbol != nullptr) {
    return links->resolvedSymbol;
  }
  TSPP_CENSUS_NODE_MISS(ResolvedSymbol, node);
  Type* intrinsicElementsType = getJsxType(JsxNames::IntrinsicElements, node);
  if (!isErrorType(intrinsicElementsType)) {
    // Property case
    ast::Node* tagName = node->tagName();
    if (!ast::isIdentifier(tagName) && !ast::isJsxNamespacedName(tagName)) {
      core::fatal("Invalid tag name");
    }
    std::string propName = tagName->textString();
    ast::Symbol* intrinsicProp = getPropertyOfType(intrinsicElementsType, propName);
    if (intrinsicProp != nullptr) {
      jsxElementLinks_.get(node)->jsxFlags |= JsxFlags::IntrinsicNamedElement;
      links->resolvedSymbol = intrinsicProp;
      return links->resolvedSymbol;
    }
    // Intrinsic string indexer case
    ast::Symbol* indexSymbol = getApplicableIndexSymbol(intrinsicElementsType, getStringLiteralType(propName));
    if (indexSymbol != nullptr) {
      jsxElementLinks_.get(node)->jsxFlags |= JsxFlags::IntrinsicIndexedElement;
      links->resolvedSymbol = indexSymbol;
      return links->resolvedSymbol;
    }
    if (getTypeOfPropertyOrIndexSignatureOfType(intrinsicElementsType, propName) != nullptr) {
      jsxElementLinks_.get(node)->jsxFlags |= JsxFlags::IntrinsicIndexedElement;
      links->resolvedSymbol = intrinsicElementsType->symbol;
      return links->resolvedSymbol;
    }
    // Wasn't found
    error(node, diagnostics::Property_0_does_not_exist_on_type_1,
          {propName, "JSX." + std::string(JsxNames::IntrinsicElements)});
    links->resolvedSymbol = unknownSymbol_;
    return links->resolvedSymbol;
  }
  if (noImplicitAny_) {
    error(node, diagnostics::JSX_element_implicitly_has_type_any_because_no_interface_JSX_0_exists,
          {std::string(JsxNames::IntrinsicElements)});
  }
  links->resolvedSymbol = unknownSymbol_;
  return links->resolvedSymbol;
}

Type* Checker::getJsxStatelessElementTypeAt(ast::Node* location) {
  Type* jsxElementType = getJsxElementTypeAt(location);
  if (jsxElementType == nullptr) {
    return nullptr;
  }
  std::array<Type*, 2> parts = {jsxElementType, nullType_};
  return getUnionType(parts);
}

Type* Checker::getJsxElementClassTypeAt(ast::Node* location) {
  Type* t = getJsxType(JsxNames::ElementClass, location);
  if (isErrorType(t)) {
    return nullptr;
  }
  return t;
}

Type* Checker::getJsxElementTypeAt(ast::Node* location) { return getJsxType(JsxNames::Element, location); }

Type* Checker::getJsxElementTypeTypeAt(ast::Node* location) {
  ast::Symbol* ns = getJsxNamespaceAt(location);
  if (ns == nullptr) {
    return nullptr;
  }
  ast::Symbol* sym = getJsxElementTypeSymbol(ns);
  if (sym == nullptr) {
    return nullptr;
  }
  Type* t = instantiateAliasOrInterfaceWithDefaults(sym, {}, ast::isInJSFile(location));
  if (t == nullptr || isErrorType(t)) {
    return nullptr;
  }
  return t;
}

Type* Checker::getJsxType(std::string_view name, ast::Node* location) {
  if (ast::Symbol* ns = getJsxNamespaceAt(location); ns != nullptr) {
    if (ast::SymbolTable* exports = getExportsOfSymbol(ns); exports != nullptr) {
      if (ast::Symbol* typeSymbol = getSymbol(exports, name, ast::SymbolFlags::Type); typeSymbol != nullptr) {
        return getDeclaredTypeOfSymbol(typeSymbol);
      }
    }
  }
  return errorType_;
}

ast::Symbol* Checker::getJsxNamespaceAt(ast::Node* location) {
  JsxElementLinks* links = location != nullptr ? jsxElementLinks_.get(location) : nullptr;
  if (links != nullptr && links->jsxNamespace != nullptr && links->jsxNamespace != unknownSymbol_) {
    return links->jsxNamespace;
  }
  if (links == nullptr || links->jsxNamespace != unknownSymbol_) {
    ast::Symbol* resolvedNamespace = getJsxNamespaceContainerForImplicitImport(location);
    if (resolvedNamespace == nullptr || resolvedNamespace == unknownSymbol_) {
      std::string namespaceName = getJsxNamespace(location);
      resolvedNamespace = resolveName(location, namespaceName, ast::SymbolFlags::Namespace,
                                      nullptr /*nameNotFoundMessage*/, false /*isUse*/, false /*excludeGlobals*/);
    }
    if (resolvedNamespace != nullptr) {
      ast::Symbol* candidate = resolveSymbol(
          getSymbol(getExportsOfSymbol(resolveSymbol(resolvedNamespace)), JsxNames::JSX, ast::SymbolFlags::Namespace));
      if (candidate != nullptr && candidate != unknownSymbol_) {
        if (links != nullptr) {
          links->jsxNamespace = candidate;
        }
        return candidate;
      }
    }
    if (links != nullptr) {
      links->jsxNamespace = unknownSymbol_;
    }
  }
  // JSX global fallback
  ast::Symbol* s = resolveSymbol(getGlobalSymbol(JsxNames::JSX, ast::SymbolFlags::Namespace, nullptr /*diagnostic*/));
  if (s == unknownSymbol_) {
    return nullptr;
  }
  return s;
}

std::string Checker::getJsxNamespace(ast::Node* location) {
  if (location != nullptr) {
    ast::SourceFile* file = ast::getSourceFileOfNode(location);
    if (file != nullptr) {
      SourceFileLinks* links = sourceFileLinks_.get(file);
      if (ast::isJsxOpeningFragment(location)) {
        if (!links->localJsxFragmentNamespace.empty()) {
          return links->localJsxFragmentNamespace;
        }
        const ast::Pragma* jsxFragmentPragma = ast::getPragmaFromSourceFile(file, "jsxfrag");
        if (jsxFragmentPragma != nullptr) {
          links->localJsxFragmentFactory =
              parseIsolatedEntityName(ast::getPragmaArgument(jsxFragmentPragma, "factory"));
          if (links->localJsxFragmentFactory != nullptr) {
            links->localJsxFragmentNamespace = ast::getFirstIdentifier(links->localJsxFragmentFactory)->text();
            return links->localJsxFragmentNamespace;
          }
        }
        ast::Node* entity = getJsxFragmentFactoryEntity(location);
        if (entity != nullptr) {
          links->localJsxFragmentFactory = entity;
          links->localJsxFragmentNamespace = ast::getFirstIdentifier(entity)->text();
          return links->localJsxFragmentNamespace;
        }
      } else {
        std::string localJsxNamespace = getLocalJsxNamespace(file);
        if (!localJsxNamespace.empty()) {
          links->localJsxNamespace = localJsxNamespace;
          return links->localJsxNamespace;
        }
      }
    }
  }
  if (jsxNamespace_.empty()) {
    jsxNamespace_ = "React";
    if (!compilerOptions_.jsxFactory.empty()) {
      jsxFactoryEntity_ = parseIsolatedEntityName(compilerOptions_.jsxFactory);
      if (jsxFactoryEntity_ != nullptr) {
        jsxNamespace_ = ast::getFirstIdentifier(jsxFactoryEntity_)->text();
      }
    } else if (!compilerOptions_.reactNamespace.empty()) {
      jsxNamespace_ = compilerOptions_.reactNamespace;
    }
  }
  if (jsxFactoryEntity_ == nullptr) {
    jsxFactoryEntity_ =
        factory_->newQualifiedName(factory_->newIdentifier(jsxNamespace_), factory_->newIdentifier("createElement"));
  }
  return jsxNamespace_;
}

std::string Checker::getLocalJsxNamespace(ast::SourceFile* file) {
  if (const SourceFileLinks* existing = sourceFileLinks_.tryGet(file);
      existing != nullptr && !existing->localJsxNamespace.empty()) {
    return existing->localJsxNamespace;
  }
  const ast::Pragma* jsxPragma = ast::getPragmaFromSourceFile(file, "jsx");
  if (jsxPragma != nullptr) {
    SourceFileLinks* links = sourceFileLinks_.get(file);
    links->localJsxFactory = parseIsolatedEntityName(ast::getPragmaArgument(jsxPragma, "factory"));
    if (links->localJsxFactory != nullptr) {
      links->localJsxNamespace = ast::getFirstIdentifier(links->localJsxFactory)->text();
      return links->localJsxNamespace;
    }
  }
  return "";
}

ast::Node* Checker::getJsxFactoryEntity(ast::Node* location) {
  if (location != nullptr) {
    getJsxNamespace(location);
    if (const SourceFileLinks* links = sourceFileLinks_.tryGet(ast::getSourceFileOfNode(location));
        links != nullptr && links->localJsxFactory != nullptr) {
      return links->localJsxFactory;
    }
  }
  return jsxFactoryEntity_;
}

ast::Node* Checker::getJsxFragmentFactoryEntity(ast::Node* location) {
  if (location != nullptr) {
    ast::SourceFile* file = ast::getSourceFileOfNode(location);
    if (file != nullptr) {
      if (const SourceFileLinks* existing = sourceFileLinks_.tryGet(file);
          existing != nullptr && existing->localJsxFragmentFactory != nullptr) {
        return existing->localJsxFragmentFactory;
      }
      const ast::Pragma* jsxFragPragma = ast::getPragmaFromSourceFile(file, "jsxfrag");
      if (jsxFragPragma != nullptr) {
        SourceFileLinks* links = sourceFileLinks_.get(file);
        links->localJsxFragmentFactory = parseIsolatedEntityName(ast::getPragmaArgument(jsxFragPragma, "factory"));
        return links->localJsxFragmentFactory;
      }
    }
  }
  if (!compilerOptions_.jsxFragmentFactory.empty()) {
    return parseIsolatedEntityName(compilerOptions_.jsxFragmentFactory);
  }
  return nullptr;
}

// Go parseIsolatedEntityName and markAsSynthetic: the parsed name lives in the checker's factory with synthetic
// positions.
ast::Node* Checker::parseIsolatedEntityName(std::string_view name) {
  return parser::parseIsolatedEntityName(name, *factory_);
}

ast::Symbol* Checker::getJsxNamespaceContainerForImplicitImport(ast::Node* location) {
  ast::SourceFile* file = ast::getSourceFileOfNode(location);
  JsxElementLinks* links = jsxElementLinks_.get(file);
  if (links->jsxImplicitImportContainer != nullptr) {
    return links->jsxImplicitImportContainer == unknownSymbol_ ? nullptr : links->jsxImplicitImportContainer;
  }
  ast::Node* canonicalErrorTag = links->firstJSXTagInFile;
  if (canonicalErrorTag == nullptr) {
    std::function<bool(ast::Node*)> visit = [&](ast::Node* node) -> bool {
      if (ast::isJsxElement(node) || ast::isJsxSelfClosingElement(node)) {
        links->firstJSXTagInFile = node;
        return true;
      }
      if (ast::isJsxFragment(node)) {
        // to match strada, fragments issue errors on the opening fragment instead of the whole tag
        links->firstJSXTagInFile = node->asJsxFragment()->openingFragment;
        return true;
      }
      return node->forEachChild(visit);
    };
    file->forEachChild(visit);
    canonicalErrorTag = links->firstJSXTagInFile;
  }
  auto [moduleReference, specifier] = getJSXRuntimeImportSpecifier(file);
  if (moduleReference.empty()) {
    return nullptr;
  }
  const diagnostics::Message* errorMessage =
      &diagnostics::
          This_JSX_tag_requires_the_module_path_0_to_exist_but_none_could_be_found_Make_sure_you_have_types_for_the_appropriate_package_installed;
  ast::Symbol* mod = resolveExternalModule(specifier != nullptr ? specifier : canonicalErrorTag, moduleReference,
                                           errorMessage, canonicalErrorTag, false, nullptr /*importAttributesType*/);
  ast::Symbol* result = nullptr;
  if (mod != nullptr && mod != unknownSymbol_) {
    result = getMergedSymbol(resolveSymbol(mod));
  }
  links->jsxImplicitImportContainer = result != nullptr ? result : unknownSymbol_;
  return result;
}

std::pair<std::string_view, ast::Node*> Checker::getJSXRuntimeImportSpecifier(ast::SourceFile* file) {
  return program_.getJSXRuntimeImportSpecifier(file->parseOptions.pathKey);
}

}  // namespace tspp::checker
