// Port of tsc/internal/checker/jsdoc.go: JSDoc tag checks. The functions ported so far.

#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/utilities.hpp"

namespace tspp::checker {

namespace {

std::span<ast::Node* const> getAllJSDocTags(ast::Node* node) {
  if (!core::hasFlag(node->flags, ast::NodeFlags::JSDoc)) {
    for (ast::Node* current = node; current != nullptr; current = ast::getNextJSDocCommentLocation(current)) {
      std::span<ast::Node* const> jsdocs = current->eagerJSDoc(nullptr);
      if (jsdocs.empty()) {
        continue;
      }
      ast::JSDoc* lastJSDoc = jsdocs.back()->asJSDoc();
      if (lastJSDoc->tags != nullptr) {
        return lastJSDoc->tags->nodes;
      }
    }
  }
  return {};
}

}  // namespace

void Checker::checkUnmatchedJSDocParameters(ast::Node* node) {
  bool isJs = ast::isInJSFile(node);
  // Go reads JSDoc lazily here, which parses a TypeScript file's JSDoc on demand. In a TypeScript file every report
  // below is a suggestion, which tspp does not collect, so only JavaScript files (whose JSDoc is parsed eagerly) are
  // checked.
  if (!isJs) {
    return;
  }
  std::vector<ast::Node*> jsdocParameters;
  for (ast::Node* tag : getAllJSDocTags(node)) {
    if (tag->kind == ast::Kind::JSDocParameterTag) {
      ast::Node* name = tag->asJSDocParameterOrPropertyTag()->name();
      if (ast::isIdentifier(name) && name->text().empty()) {
        continue;
      }
      jsdocParameters.push_back(tag);
    }
  }
  if (jsdocParameters.empty()) {
    return;
  }
  ankerl::unordered_dense::set<std::string_view> parameters;
  ankerl::unordered_dense::set<size_t> excludedParameters;
  std::span<ast::Node* const> params = node->parameters();
  for (size_t i = 0; i < params.size(); ++i) {
    ast::Node* name = params[i]->name();
    if (ast::isIdentifier(name)) {
      parameters.insert(name->text());
    }
    if (ast::isBindingPattern(name)) {
      excludedParameters.insert(i);
    }
  }
  if (containsArgumentsReference(node)) {
    if (isJs) {
      size_t lastJSDocParamIndex = jsdocParameters.size() - 1;
      ast::JSDocParameterOrPropertyTag* lastJSDocParam =
          jsdocParameters[lastJSDocParamIndex]->asJSDocParameterOrPropertyTag();
      if (lastJSDocParam == nullptr || !ast::isIdentifier(lastJSDocParam->name())) {
        return;
      }
      if (excludedParameters.contains(lastJSDocParamIndex) || parameters.contains(lastJSDocParam->name()->text())) {
        return;
      }
      if (lastJSDocParam->typeExpression == nullptr || lastJSDocParam->typeExpression->type() == nullptr) {
        return;
      }
      if (isArrayType(getTypeFromTypeNode(lastJSDocParam->typeExpression->type()))) {
        return;
      }
      error(
          lastJSDocParam->name(),
          diagnostics::
              JSDoc_param_tag_has_name_0_but_there_is_no_parameter_with_that_name_It_would_match_arguments_if_it_had_an_array_type,
          {std::string(lastJSDocParam->name()->text())});
    }
  } else {
    for (size_t index = 0; index < jsdocParameters.size(); ++index) {
      ast::JSDocParameterOrPropertyTag* tag = jsdocParameters[index]->asJSDocParameterOrPropertyTag();
      ast::Node* name = tag->name();
      bool isNameFirst = tag->isNameFirst;
      if (excludedParameters.contains(index) || (ast::isIdentifier(name) && parameters.contains(name->text()))) {
        continue;
      }
      if (ast::isQualifiedName(name)) {
        if (isJs) {
          error(name, diagnostics::Qualified_name_0_is_not_allowed_without_a_leading_param_object_1,
                {entityNameToString(name), entityNameToString(name->asQualifiedName()->left)});
        }
      } else if (!isNameFirst) {
        errorOrSuggestion(isJs, name, diagnostics::JSDoc_param_tag_has_name_0_but_there_is_no_parameter_with_that_name,
                          {std::string(name->text())});
      }
    }
  }
}

void Checker::checkJSDocAugmentsTagMatchesExtends(ast::Node* node, ast::Node* baseTypeNode, Type* baseType) {
  if (!ast::isInJSFile(node)) {
    return;
  }
  ast::SourceFile* file = ast::getSourceFileOfNode(node);
  for (ast::Node* j : node->eagerJSDoc(file)) {
    if (j->asJSDoc()->tags == nullptr) {
      continue;
    }
    for (ast::Node* tag : j->asJSDoc()->tags->nodes) {
      if (tag->kind != ast::Kind::JSDocAugmentsTag) {
        continue;
      }
      ast::Node* sourceTypeNode = tag->className();
      Type* sourceType = getTypeFromTypeNode(sourceTypeNode);
      ast::Node* sourceName = getLastIdentifierOfEntityName(sourceTypeNode->asTypeReferenceNode()->typeName);
      if (ast::isEntityNameExpression(baseTypeNode->expression())) {
        if (isTypeIdenticalTo(sourceType, baseType)) {
          continue;
        }
        ast::Node* targetName = getIdentifierFromEntityNameExpression(baseTypeNode->expression());
        if (targetName != nullptr && sourceName != nullptr) {
          error(
              sourceName, diagnostics::JSDoc_0_1_does_not_match_the_extends_2_clause,
              {std::string(tag->tagName()->text()), std::string(sourceName->text()), std::string(targetName->text())});
        }
      } else if (sourceName != nullptr && !isTypeAssignableTo(baseType, sourceType)) {
        error(sourceName, diagnostics::JSDoc_0_1_does_not_match_the_extends_2_clause,
              {std::string(tag->tagName()->text()), std::string(sourceName->text()),
               std::string(scanner::getTextOfNode(baseTypeNode->expression()))});
      }
    }
  }
}

}  // namespace tspp::checker
