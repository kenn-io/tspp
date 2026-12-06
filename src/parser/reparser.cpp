// Port of tsc/internal/parser/reparser.go: turns JSDoc tags in JavaScript files into the TypeScript syntax they
// stand for (type aliases, type annotations, overloads, modifiers and heritage clauses).

#include <algorithm>
#include <string>
#include <vector>

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "gostd/utf8.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

void Parser::finishReparsedNode(Node* node, Node* locationNode) {
  node->flags = contextFlags | NodeFlags::Reparsed;
  node->loc = locationNode->loc;
  overrideParentInImmediateChildren(node);
}

void Parser::finishMutatedNode(Node* node) {
  overrideParentInImmediateChildren(node);
  // Wrapping an assignment's right side can make it a CommonJS export assignment.
  checkCommonJSModuleIndicator(node);
}

// Deep-clone the given node and add the clone to the reparsed clone list. The list is used by
// ast.GetReparsedNodeForNode to locate reparsed clones of JSDoc nodes. Since the binder attaches symbols to reparsed
// nodes and not to JSDoc nodes, we need the mapping when obtaining symbols and types from JSDoc nodes.
Node* Parser::addDeepCloneReparse(Node* node) {
  Node* clone = factory->deepCloneReparse(node);
  if (clone != nullptr) {
    reparsedClones.push_back(clone);
  }
  return clone;
}

Node* Parser::addTransformedReparse(Node* newNode, Node* old) {
  finishReparsedNode(newNode, old);
  newNode->flags |= NodeFlags::ReparserTransformedLiteral;
  reparsedClones.push_back(newNode);
  return newNode;
}

Node* Parser::checkNonIdentifierName(Node* name) {
  // Handles the case of anonymous functions
  if (name == nullptr) {
    return nullptr;
  }
  if (ast::isIdentifier(name) && !scanner::isValidIdentifier(name->asIdentifier()->text)) {
    core::TextRange errLoc = name->loc;
    if (errLoc.len() == 0) {  // missing name, emit error on the character before the missing name node
      errLoc = core::newTextRange(name->loc.pos() - 1, name->loc.pos());
    }
    parseErrorAtRange(errLoc, diag::Identifier_expected, {});
  }
  return name;
}

// Hosted tags find a host and add their children to the correct location under the host. Unhosted tags add synthetic
// nodes to the reparse list.
void Parser::reparseTags(Node* parent, std::span<Node* const> jsDoc) {
  for (Node* j : jsDoc) {
    bool isLast = j == jsDoc.back();
    NodeList* tags = j->asJSDoc()->tags;
    if (tags == nullptr) {
      continue;
    }
    for (Node* tag : tags->nodes) {
      reparseUnhosted(tag, parent, j);
      if (isLast) {
        reparseHosted(tag, parent, j);
      }
    }
  }
}

void Parser::reparseUnhosted(Node* tag, Node* parent, Node* jsDoc) {
  switch (tag->kind) {
    case Kind::JSDocTypedefTag: {
      Node* typeExpression = tag->typeExpression();
      if (typeExpression == nullptr) {
        break;
      }
      Node* fullName = tag->name();
      bool isNamespace = fullName != nullptr && ast::isModuleDeclaration(fullName);
      ast::ModifierList* modifiers = nullptr;
      if (isNamespace) {
        modifiers = createExportModifier(tag);
      }
      Node* name = addDeepCloneReparse(checkNonIdentifierName(getInnermostNameOfJSDocNamespace(fullName)));
      Node* typeAlias = factory->newJSTypeAliasDeclaration(modifiers, name, nullptr, nullptr);
      typeAlias->asTypeAliasDeclaration()->typeParameters = gatherTypeParameters(jsDoc, true /*typedefOrCallback*/);
      Node* t;
      switch (typeExpression->kind) {
        case Kind::JSDocTypeExpression:
          t = addDeepCloneReparse(typeExpression->type());
          break;
        case Kind::JSDocTypeLiteral:
          t = reparseJSDocTypeLiteral(typeExpression);
          break;
        default:
          core::fatal("typedef tag type expression should be a name reference or a type expression");
      }
      typeAlias->asTypeAliasDeclaration()->type = t;
      finishReparsedNode(typeAlias, tag);
      Node* jsDocs[] = {jsDoc};
      jsdocInfos.push_back(JSDocInfo{typeAlias, factory->arena().copyArray<Node*>(jsDocs)});
      typeAlias->flags |= NodeFlags::HasJSDoc;
      Node* result = wrapInJSDocNamespace(fullName, typeAlias, false /*nested*/);
      reparseList.push_back(result);
      break;
    }
    case Kind::JSDocCallbackTag: {
      Node* typeExpression = tag->typeExpression();
      if (typeExpression == nullptr) {
        break;
      }
      Node* fullName = tag->name();
      bool isNamespace = fullName != nullptr && ast::isModuleDeclaration(fullName);
      ast::ModifierList* modifiers = nullptr;
      if (isNamespace) {
        modifiers = createExportModifier(tag);
      }
      Node* functionType = reparseJSDocSignature(typeExpression, tag, jsDoc, tag, nullptr);
      Node* name = addDeepCloneReparse(getInnermostNameOfJSDocNamespace(fullName));
      Node* typeAlias = factory->newJSTypeAliasDeclaration(modifiers, name, nullptr, functionType);
      typeAlias->asTypeAliasDeclaration()->typeParameters = gatherTypeParameters(jsDoc, true /*typedefOrCallback*/);
      finishReparsedNode(typeAlias, tag);
      Node* jsDocs[] = {jsDoc};
      jsdocInfos.push_back(JSDocInfo{typeAlias, factory->arena().copyArray<Node*>(jsDocs)});
      typeAlias->flags |= NodeFlags::HasJSDoc;
      Node* result = wrapInJSDocNamespace(fullName, typeAlias, false /*nested*/);
      reparseList.push_back(result);
      break;
    }
    case Kind::JSDocImportTag: {
      ast::JSDocImportTag* importTag = tag->asJSDocImportTag();
      if (importTag->importClause == nullptr) {
        break;
      }
      Node* importClause = addDeepCloneReparse(importTag->importClause);
      importClause->asImportClause()->phaseModifier = Kind::TypeKeyword;
      ast::ModifierList* modifiers = factory->deepCloneReparseModifiers(importTag->modifiers());
      Node* moduleSpecifier = addDeepCloneReparse(importTag->moduleSpecifier);
      Node* attributes = addDeepCloneReparse(importTag->attributes);
      Node* importDeclaration = factory->newJSImportDeclaration(modifiers, importClause, moduleSpecifier, attributes);
      finishReparsedNode(importDeclaration, tag);
      reparseList.push_back(importDeclaration);
      break;
    }
    case Kind::JSDocOverloadTag:
      // Create overload signatures only for function, method, and constructor declarations outside object literals
      if ((ast::isFunctionDeclaration(parent) || ast::isMethodDeclaration(parent) ||
           ast::isConstructorDeclaration(parent)) &&
          (parsingContexts & (1 << PCObjectLiteralMembers)) == 0) {
        reparseList.push_back(
            reparseJSDocSignature(tag->asJSDocOverloadTag()->typeExpression, parent, jsDoc, tag, parent->modifiers()));
      }
      break;
    default:
      break;
  }
}

Node* Parser::reparseJSDocSignature(Node* jsSignature, Node* fun, Node* jsDoc, Node* tag,
                                    ast::ModifierList* modifiers) {
  Node* signature;
  ast::ModifierList* clonedModifiers = factory->deepCloneReparseModifiers(modifiers);
  switch (fun->kind) {
    case Kind::FunctionDeclaration: {
      Node* name = factory->deepCloneReparse(checkNonIdentifierName(fun->name()));
      signature =
          factory->newFunctionDeclaration(clonedModifiers, nullptr, name, nullptr, nullptr, nullptr, nullptr, nullptr);
      break;
    }
    case Kind::MethodDeclaration: {
      Node* name = factory->deepCloneReparse(checkNonIdentifierName(fun->name()));
      signature = factory->newMethodDeclaration(clonedModifiers, nullptr, name, nullptr, nullptr, nullptr, nullptr,
                                                nullptr, nullptr);
      break;
    }
    case Kind::Constructor:
      signature = factory->newConstructorDeclaration(clonedModifiers, nullptr, nullptr, nullptr, nullptr, nullptr);
      break;
    case Kind::JSDocCallbackTag:
      signature = factory->newFunctionTypeNode(nullptr, nullptr, factory->newKeywordTypeNode(Kind::AnyKeyword));
      break;
    default:
      core::fatal("Unexpected kind in reparseJSDocSignature");
  }

  if (tag->kind != Kind::JSDocCallbackTag) {
    signature->functionLikeData()->typeParameters = gatherTypeParameters(jsDoc, false /*typedefOrCallback*/);
  }
  std::vector<Node*> parameters;
  std::span<Node* const> params = jsSignature->asJSDocSignature()->parameters->nodes;
  for (size_t pi = 0; pi < params.size(); pi++) {
    Node* param = params[pi];
    Node* parameter = nullptr;
    if (param->kind == Kind::JSDocThisTag) {
      ast::JSDocThisTag* thisTag = param->asJSDocThisTag();
      Node* thisIdent = factory->newIdentifier("this");
      thisIdent->loc = thisTag->loc;
      thisIdent->flags = contextFlags | NodeFlags::Reparsed;
      parameter = factory->newParameterDeclaration(nullptr, nullptr, thisIdent, nullptr, nullptr, nullptr);
      if (thisTag->typeExpression != nullptr) {
        parameter->asParameterDeclaration()->type = addDeepCloneReparse(thisTag->typeExpression->type());
      }
    } else if (param->kind == Kind::JSDocParameterTag || param->kind == Kind::JSDocPropertyTag) {
      ast::JSDocParameterOrPropertyTag* jsparam = param->asJSDocParameterOrPropertyTag();
      // Skip sub-property parameters (e.g., @param x.y) - these have QualifiedNames and describe properties of a
      // parent parameter, not standalone parameters.
      if (ast::isQualifiedName(jsparam->name())) {
        continue;
      }
      Node* dotDotDotToken = nullptr;
      Node* paramType = nullptr;
      if (jsparam->typeExpression != nullptr) {
        if (jsparam->typeExpression->type()->kind == Kind::JSDocVariadicType) {
          dotDotDotToken = factory->newToken(Kind::DotDotDotToken);
          dotDotDotToken->loc = jsparam->loc;
          dotDotDotToken->flags = contextFlags | NodeFlags::Reparsed;
          ast::JSDocVariadicType* variadicType = jsparam->typeExpression->type()->asJSDocVariadicType();
          paramType = reparseJSDocTypeLiteral(variadicType->type);
        } else {
          paramType = reparseJSDocTypeLiteral(jsparam->typeExpression->type());
        }
      }
      Node* name = jsparam->name();
      if (ast::isIdentifier(name) && !scanner::isValidIdentifier(name->asIdentifier()->text)) {
        // drop invalid chars for _, if empty, write _0, etc., so we have a valid param name to emit later
        std::string result;
        std::string_view text = name->asIdentifier()->text;
        for (size_t i = 0; i < text.size();) {
          auto [ch, size] = gostd::utf8::decodeRuneInString(text.substr(i));
          if (i == 0) {
            gostd::utf8::appendRune(result, scanner::isIdentifierStart(ch) ? ch : '_');
          } else if (!scanner::isIdentifierPart(ch)) {
            gostd::utf8::appendRune(result, '_');
          } else {
            gostd::utf8::appendRune(result, ch);
          }
          i += static_cast<size_t>(size);
        }
        if (result.empty()) {
          result += '_';
          result += std::to_string(pi);
        }
        name = addTransformedReparse(factory->newIdentifier(result), name);
      } else {
        name = addDeepCloneReparse(name);
      }
      Node* questionToken = makeQuestionIfOptional(jsparam);
      parameter = factory->newParameterDeclaration(nullptr, dotDotDotToken, name, questionToken, paramType, nullptr);
    }
    TSPP_ASSERT(parameter != nullptr, "JSDoc signature parameter must be a this, parameter or property tag");
    finishReparsedNode(parameter, param);
    parameters.push_back(parameter);
    reparseJSDocComment(parameter, param);
  }
  signature->functionLikeData()->parameters = newNodeList(jsSignature->asJSDocSignature()->parameters->loc, parameters);

  if (Node* returnTag = jsSignature->asJSDocSignature()->type;
      returnTag != nullptr && returnTag->typeExpression() != nullptr) {
    signature->functionLikeData()->type = addDeepCloneReparse(returnTag->typeExpression()->type());
  }
  Node* loc = jsSignature;
  if (tag->kind == Kind::JSDocOverloadTag) {
    loc = tag->tagName();
  }
  finishReparsedNode(signature, loc);
  return signature;
}

Node* Parser::reparseJSDocTypeLiteral(Node* t) {
  if (t == nullptr) {
    return nullptr;
  }
  if (t->kind == Kind::JSDocTypeLiteral) {
    ast::JSDocTypeLiteral* jstypeliteral = t->asJSDocTypeLiteral();
    bool isArrayType = jstypeliteral->isArrayType;
    std::vector<Node*> properties;
    for (Node* prop : jstypeliteral->jsDocPropertyTags) {
      if (prop->kind != Kind::JSDocPropertyTag && prop->kind != Kind::JSDocParameterTag) {
        continue;
      }
      ast::JSDocParameterOrPropertyTag* jsprop = prop->asJSDocParameterOrPropertyTag();
      Node* name = prop->name();
      if (name->kind == Kind::QualifiedName) {
        name = name->asQualifiedName()->right;
      }
      if (ast::isIdentifier(name) && !scanner::isValidIdentifier(name->asIdentifier()->text)) {
        name =
            addTransformedReparse(factory->newStringLiteral(name->asIdentifier()->text, ast::TokenFlags::None), name);
      } else {
        name = addDeepCloneReparse(name);
      }
      Node* questionToken = makeQuestionIfOptional(jsprop);
      Node* property = factory->newPropertySignatureDeclaration(nullptr, name, questionToken, nullptr, nullptr);
      if (jsprop->typeExpression != nullptr) {
        property->asPropertySignatureDeclaration()->type = reparseJSDocTypeLiteral(jsprop->typeExpression->type());
      }
      finishReparsedNode(property, prop);
      properties.push_back(property);
      reparseJSDocComment(property, prop);
    }
    t = factory->newTypeLiteralNode(newNodeList(jstypeliteral->loc, properties));
    if (isArrayType) {
      finishReparsedNode(t, jstypeliteral);
      t = factory->newArrayTypeNode(t);
    }
    finishReparsedNode(t, jstypeliteral);
    return t;
  }
  return addDeepCloneReparse(t);
}

void Parser::reparseJSDocComment(Node* node, Node* tag) {
  if (NodeList* comment = tag->commentList(); comment != nullptr) {
    std::vector<Node*> clones;
    clones.reserve(comment->nodes.size());
    for (Node* n : comment->nodes) {
      clones.push_back(factory->deepCloneReparse(n));
    }
    NodeList* newComment = factory->newNodeList(clones);
    newComment->loc = comment->loc;
    Node* propJSDoc = factory->newJSDoc(newComment, nullptr);
    finishReparsedNode(propJSDoc, tag);
    propJSDoc->parent = node;
    Node* jsDocs[] = {propJSDoc};
    jsdocInfos.push_back(JSDocInfo{node, factory->arena().copyArray<Node*>(jsDocs)});
    node->flags |= NodeFlags::HasJSDoc;
  }
}

NodeList* Parser::gatherTypeParameters(Node* j, bool typedefOrCallback) {
  std::vector<Node*> typeParameters;
  int32_t pos = -1;
  int32_t endPos = -1;
  bool firstTemplate = true;
  for (Node* tag : j->asJSDoc()->tags->nodes) {
    // When a JSDoc comment contains an `@typedef` or `@callback` tag, `@template` type parameter declarations apply
    // to the type being defined.
    if (!typedefOrCallback && (ast::isJSDocTypedefTag(tag) || ast::isJSDocCallbackTag(tag))) {
      return nullptr;
    }
    if (!ast::isJSDocTemplateTag(tag)) {
      continue;
    }
    if (firstTemplate) {
      pos = tag->pos();
      firstTemplate = false;
    }
    endPos = tag->end();
    Node* constraint = tag->asJSDocTemplateTag()->constraint;
    bool firstTypeParameter = true;
    for (Node* tp : tag->typeParameters()) {
      Node* reparse;
      if (constraint != nullptr && firstTypeParameter) {
        ast::ModifierList* modifiers = factory->deepCloneReparseModifiers(tp->modifiers());
        Node* name = addDeepCloneReparse(checkNonIdentifierName(tp->name()));
        Node* constraintType = addDeepCloneReparse(constraint->type());
        Node* defaultType = addDeepCloneReparse(tp->asTypeParameterDeclaration()->defaultType);
        reparse =
            factory->newTypeParameterDeclaration(modifiers, name, constraintType, nullptr /*expression*/, defaultType);
        finishReparsedNode(reparse, tp);
      } else {
        reparse = addDeepCloneReparse(tp);
      }
      typeParameters.push_back(reparse);
      firstTypeParameter = false;
    }
  }
  if (typeParameters.empty()) {
    return nullptr;
  }
  return newNodeList(core::newTextRange(pos, endPos), typeParameters);
}

void Parser::reparseHosted(Node* tag, Node* parent, Node* jsDoc) {
  switch (tag->kind) {
    case Kind::JSDocTypeTag: {
      switch (parent->kind) {
        case Kind::VariableStatement:
          if (parent->asVariableStatement()->declarationList != nullptr) {
            for (Node* declaration :
                 parent->asVariableStatement()->declarationList->asVariableDeclarationList()->declarations->nodes) {
              if (declaration->type() == nullptr && tag->typeExpression() != nullptr) {
                declaration->setType(addDeepCloneReparse(tag->typeExpression()->type()));
                finishMutatedNode(declaration);
                return;
              }
            }
          }
          break;
        case Kind::VariableDeclaration:
        case Kind::ExportAssignment:
        case Kind::PropertyDeclaration:
        case Kind::PropertyAssignment:
        case Kind::ShorthandPropertyAssignment:
        case Kind::GetAccessor:
          if (parent->type() == nullptr && tag->typeExpression() != nullptr) {
            parent->setType(addDeepCloneReparse(tag->typeExpression()->type()));
            finishMutatedNode(parent);
            return;
          }
          break;
        case Kind::Parameter:
          if (parent->type() == nullptr && tag->typeExpression() != nullptr) {
            parent->setType(reparseJSDocTypeLiteral(tag->typeExpression()->type()));
            finishMutatedNode(parent);
            return;
          }
          break;
        case Kind::ExpressionStatement:
          if (parent->expression()->kind == Kind::BinaryExpression) {
            ast::BinaryExpression* bin = parent->expression()->asBinaryExpression();
            if (ast::JSDeclarationKind kind = ast::getAssignmentDeclarationKind(bin);
                kind != ast::JSDeclarationKind::None && tag->typeExpression() != nullptr) {
              bin->setType(addDeepCloneReparse(tag->typeExpression()->type()));
              finishMutatedNode(bin);
              return;
            }
          }
          break;
        case Kind::ReturnStatement:
        case Kind::ParenthesizedExpression:
          if (parent->expression() != nullptr && tag->typeExpression() != nullptr) {
            Node* type = addDeepCloneReparse(tag->typeExpression()->type());
            parent->setExpression(makeNewCast(type, parent->expression(), true /*isAssertion*/));
            finishMutatedNode(parent);
            return;
          }
          break;
        default:
          break;
      }
      if (Node* fun = getFunctionLikeHost(parent); fun != nullptr) {
        std::span<Node* const> params = fun->parameters();
        bool noTypedParams =
            std::all_of(params.begin(), params.end(), [](Node* param) { return param->type() == nullptr; });
        if (fun->typeParameterList() == nullptr && fun->type() == nullptr && noTypedParams &&
            tag->typeExpression() != nullptr) {
          fun->functionLikeData()->fullSignature = addDeepCloneReparse(tag->typeExpression()->type());
          finishMutatedNode(fun);
        }
      }
      break;
    }
    case Kind::JSDocSatisfiesTag:
      switch (parent->kind) {
        case Kind::VariableStatement:
          if (parent->asVariableStatement()->declarationList != nullptr) {
            for (Node* declaration :
                 parent->asVariableStatement()->declarationList->asVariableDeclarationList()->declarations->nodes) {
              if (declaration->initializer() != nullptr && tag->typeExpression() != nullptr) {
                Node* type = addDeepCloneReparse(tag->typeExpression()->type());
                declaration->setInitializer(makeNewCast(type, declaration->initializer(), false /*isAssertion*/));
                finishMutatedNode(declaration);
                break;
              }
            }
          }
          break;
        case Kind::VariableDeclaration:
        case Kind::PropertyDeclaration:
        case Kind::PropertyAssignment:
          if (parent->initializer() != nullptr && tag->typeExpression() != nullptr) {
            Node* type = addDeepCloneReparse(tag->typeExpression()->type());
            parent->setInitializer(makeNewCast(type, parent->initializer(), false /*isAssertion*/));
            finishMutatedNode(parent);
          }
          break;
        case Kind::ShorthandPropertyAssignment: {
          ast::ShorthandPropertyAssignment* shorthand = parent->asShorthandPropertyAssignment();
          if (shorthand->objectAssignmentInitializer != nullptr &&
              tag->asJSDocSatisfiesTag()->typeExpression != nullptr) {
            Node* type = addDeepCloneReparse(tag->asJSDocSatisfiesTag()->typeExpression->type());
            shorthand->objectAssignmentInitializer =
                makeNewCast(type, shorthand->objectAssignmentInitializer, false /*isAssertion*/);
            finishMutatedNode(parent);
          }
          break;
        }
        case Kind::ReturnStatement:
        case Kind::ParenthesizedExpression:
        case Kind::ExportAssignment:
          if (parent->expression() != nullptr && tag->typeExpression() != nullptr) {
            Node* type = addDeepCloneReparse(tag->typeExpression()->type());
            parent->setExpression(makeNewCast(type, parent->expression(), false /*isAssertion*/));
            finishMutatedNode(parent);
          }
          break;
        case Kind::ExpressionStatement:
          if (parent->expression()->kind == Kind::BinaryExpression) {
            ast::BinaryExpression* bin = parent->expression()->asBinaryExpression();
            if (ast::JSDeclarationKind kind = ast::getAssignmentDeclarationKind(bin);
                kind != ast::JSDeclarationKind::None && tag->typeExpression() != nullptr) {
              Node* type = addDeepCloneReparse(tag->typeExpression()->type());
              bin->right = makeNewCast(type, bin->right, false /*isAssertion*/);
              finishMutatedNode(bin);
            }
          }
          break;
        default:
          break;
      }
      break;
    case Kind::JSDocTemplateTag:
      if (Node* fun = getFunctionLikeHost(parent); fun != nullptr) {
        // Go's fun.TypeParameters() is nil for an absent list and for a parsed empty one (whose nodes the parser's
        // arena leaves nil), but not for a missing list.
        NodeList* typeParameterList = fun->typeParameterList();
        bool noTypeParameters =
            typeParameterList == nullptr || (typeParameterList->nodes.empty() && !isMissingNodeList(typeParameterList));
        if (noTypeParameters && fun->functionLikeData()->fullSignature == nullptr) {
          fun->functionLikeData()->typeParameters = gatherTypeParameters(jsDoc, false /*typedefOrCallback*/);
          finishMutatedNode(fun);
        }
      } else if (parent->kind == Kind::ClassDeclaration) {
        ast::ClassDeclaration* class_ = parent->asClassDeclaration();
        if (class_->typeParameters == nullptr) {
          class_->typeParameters = gatherTypeParameters(jsDoc, false /*typedefOrCallback*/);
          finishMutatedNode(parent);
        }
      } else if (parent->kind == Kind::ClassExpression) {
        ast::ClassExpression* class_ = parent->asClassExpression();
        if (class_->typeParameters == nullptr) {
          class_->typeParameters = gatherTypeParameters(jsDoc, false /*typedefOrCallback*/);
          finishMutatedNode(parent);
        }
      }
      break;
    case Kind::JSDocParameterTag:
      if (Node* fun = getFunctionLikeHost(parent);
          fun != nullptr && fun->functionLikeData()->fullSignature == nullptr) {
        ast::JSDocParameterOrPropertyTag* parameterTag = tag->asJSDocParameterOrPropertyTag();
        if (ast::ParameterDeclaration* param = findMatchingParameter(fun, parameterTag, jsDoc); param != nullptr) {
          if (param->type == nullptr && parameterTag->typeExpression != nullptr) {
            param->type = reparseJSDocTypeLiteral(parameterTag->typeExpression->type());
          }
          if (param->questionToken == nullptr) {
            if (Node* question = makeQuestionIfOptional(parameterTag); question != nullptr) {
              param->questionToken = question;
            }
          }
          finishMutatedNode(param);
        }
      }
      break;
    case Kind::JSDocThisTag:
      if (Node* fun = getFunctionLikeHost(parent); fun != nullptr) {
        std::span<Node* const> params = fun->parameters();
        if (params.empty() ||
            (params[0]->name()->kind != Kind::ThisKeyword && !ast::isThisIdentifier(params[0]->name()))) {
          Node* thisParam = factory->newParameterDeclaration(
              nullptr /* modifiers */, nullptr /* dotDotDotToken */, factory->newIdentifier("this"),
              nullptr /* questionToken */, nullptr /* type */, nullptr /* initializer */);
          if (tag->asJSDocThisTag()->typeExpression != nullptr) {
            thisParam->asParameterDeclaration()->type =
                addDeepCloneReparse(tag->asJSDocThisTag()->typeExpression->type());
          }
          finishReparsedNode(thisParam, tag->tagName());
          std::vector<Node*> newParams;
          newParams.reserve(params.size() + 1);
          newParams.push_back(thisParam);
          newParams.insert(newParams.end(), params.begin(), params.end());
          fun->functionLikeData()->parameters = newNodeList(fun->parameterList()->loc, newParams);
          finishMutatedNode(fun);
        }
      }
      break;
    case Kind::JSDocReturnTag:
      if (Node* fun = getFunctionLikeHost(parent);
          fun != nullptr && fun->functionLikeData()->fullSignature == nullptr) {
        if (fun->type() == nullptr && tag->typeExpression() != nullptr) {
          fun->functionLikeData()->type = addDeepCloneReparse(tag->typeExpression()->type());
          finishMutatedNode(fun);
        }
      }
      break;
    case Kind::JSDocReadonlyTag:
    case Kind::JSDocPrivateTag:
    case Kind::JSDocPublicTag:
    case Kind::JSDocProtectedTag:
    case Kind::JSDocOverrideTag: {
      if (parent->kind == Kind::ExpressionStatement) {
        parent = parent->expression();
      }
      switch (parent->kind) {
        case Kind::MethodDeclaration:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
          // In object literals these aren't class-like members, so JSDoc modifiers like @override or @readonly aren't
          // real modifiers there; reparsing them produces spurious grammar errors (#4437).
          if ((parsingContexts & (1 << PCObjectLiteralMembers)) != 0) {
            return;
          }
          [[fallthrough]];
        case Kind::PropertyDeclaration:
        case Kind::Constructor:
        case Kind::BinaryExpression: {
          Kind keyword = Kind::Unknown;
          switch (tag->kind) {
            case Kind::JSDocReadonlyTag:
              keyword = Kind::ReadonlyKeyword;
              break;
            case Kind::JSDocPrivateTag:
              keyword = Kind::PrivateKeyword;
              break;
            case Kind::JSDocPublicTag:
              keyword = Kind::PublicKeyword;
              break;
            case Kind::JSDocProtectedTag:
              keyword = Kind::ProtectedKeyword;
              break;
            case Kind::JSDocOverrideTag:
              keyword = Kind::OverrideKeyword;
              break;
            default:
              break;
          }
          Node* modifier = factory->newModifier(keyword);
          modifier->loc = tag->loc;
          modifier->flags = contextFlags | NodeFlags::Reparsed;
          std::vector<Node*> nodes;
          core::TextRange loc;
          if (parent->modifiers() == nullptr) {
            nodes.push_back(modifier);
            loc = tag->loc;
          } else {
            std::span<Node* const> existing = parent->modifierNodes();
            nodes.assign(existing.begin(), existing.end());
            nodes.push_back(modifier);
            loc = parent->modifiers()->loc;
          }
          parent->setModifiers(newModifierList(loc, nodes));
          finishMutatedNode(parent);
          break;
        }
        default:
          break;
      }
      break;
    }
    case Kind::JSDocImplementsTag:
      if (ast::ClassLikeBase* class_ = getClassLikeData(parent); class_ != nullptr) {
        ast::JSDocImplementsTag* implementsTag = tag->asJSDocImplementsTag();
        if (class_->heritageClauses != nullptr) {
          std::span<Node* const> clauses = class_->heritageClauses->nodes;
          auto it = std::find_if(clauses.begin(), clauses.end(),
                                 [](Node* node) { return node->asHeritageClause()->token == Kind::ImplementsKeyword; });
          if (it != clauses.end()) {
            Node* implementsClause = *it;
            NodeList* types = implementsClause->asHeritageClause()->types;
            std::vector<Node*> nodes(types->nodes.begin(), types->nodes.end());
            nodes.push_back(addDeepCloneReparse(implementsTag->className));
            types->nodes = factory->arena().copyArray<Node*>(nodes);
            finishMutatedNode(implementsClause);
            return;
          }
        }
        Node* typeNodes[] = {addDeepCloneReparse(implementsTag->className)};
        NodeList* typesList = newNodeList(implementsTag->className->loc, typeNodes);
        Node* heritageClause = factory->newHeritageClause(Kind::ImplementsKeyword, typesList);
        finishReparsedNode(heritageClause, implementsTag->className);
        if (class_->heritageClauses == nullptr) {
          Node* clauseNodes[] = {heritageClause};
          class_->heritageClauses = newNodeList(implementsTag->className->loc, clauseNodes);
        } else {
          std::vector<Node*> nodes(class_->heritageClauses->nodes.begin(), class_->heritageClauses->nodes.end());
          nodes.push_back(heritageClause);
          class_->heritageClauses->nodes = factory->arena().copyArray<Node*>(nodes);
        }
        finishMutatedNode(parent);
      }
      break;
    case Kind::JSDocAugmentsTag:
      if (ast::ClassLikeBase* class_ = getClassLikeData(parent);
          class_ != nullptr && class_->heritageClauses != nullptr) {
        std::span<Node* const> clauses = class_->heritageClauses->nodes;
        auto it = std::find_if(clauses.begin(), clauses.end(),
                               [](Node* node) { return node->asHeritageClause()->token == Kind::ExtendsKeyword; });
        if (it != clauses.end() && (*it)->asHeritageClause()->types->nodes.size() == 1) {
          ast::ExpressionWithTypeArguments* target =
              (*it)->asHeritageClause()->types->nodes[0]->asExpressionWithTypeArguments();
          ast::TypeReferenceNode* source = tag->className()->asTypeReferenceNode();
          if (target->typeArguments == nullptr && source->typeArguments != nullptr &&
              target->expression->kind != Kind::NullKeyword &&
              (!ast::isEntityNameExpression(target->expression) ||
               isSameEntityName(target->expression, source->typeName))) {
            setReparsedTypeArguments(target, source->typeArguments);
          }
        }
      }
      break;
    default:
      break;
  }
}

// isSameEntityName reports whether an entity name expression, such as a.b, spells the same name as an entity name.
bool isSameEntityName(Node* expression, Node* name) {
  if (ast::isIdentifier(expression) && ast::isIdentifier(name)) {
    return expression->text() == name->text();
  }
  if (ast::isPropertyAccessExpression(expression) && ast::isQualifiedName(name)) {
    return expression->name()->text() == name->asQualifiedName()->right->text() &&
           isSameEntityName(expression->expression(), name->asQualifiedName()->left);
  }
  return false;
}

void Parser::setReparsedTypeArguments(ast::ExpressionWithTypeArguments* target, NodeList* source) {
  std::vector<Node*> typeArguments;
  typeArguments.reserve(source->nodes.size());
  for (Node* typeArgument : source->nodes) {
    typeArguments.push_back(addDeepCloneReparse(typeArgument));
  }
  target->typeArguments = newNodeList(source->loc, typeArguments);
  finishMutatedNode(target);
}

Node* Parser::makeQuestionIfOptional(ast::JSDocParameterOrPropertyTag* parameter) {
  Node* questionToken = nullptr;
  if (parameter->isBracketed ||
      (parameter->typeExpression != nullptr && parameter->typeExpression->type()->kind == Kind::JSDocOptionalType)) {
    questionToken = factory->newToken(Kind::QuestionToken);
    questionToken->loc = parameter->loc;
    questionToken->flags = contextFlags | NodeFlags::Reparsed;
  }
  return questionToken;
}

// Go returns (*ParameterDeclaration, bool); a null pointer is the false case.
ast::ParameterDeclaration* findMatchingParameter(Node* fun, ast::JSDocParameterOrPropertyTag* parameterTag,
                                                 Node* jsDoc) {
  int32_t tagIndex = -1;
  int32_t paramCount = -1;
  for (Node* tag : jsDoc->asJSDoc()->tags->nodes) {
    if (tag->kind == Kind::JSDocParameterTag) {
      paramCount++;
      if (tag->asJSDocParameterOrPropertyTag() == parameterTag) {
        tagIndex = paramCount;
        break;
      }
    }
  }
  std::span<Node* const> parameters = fun->parameters();
  for (size_t i = 0; i < parameters.size(); i++) {
    Node* parameter = parameters[i];
    auto parameterIndex = static_cast<int32_t>(i);
    if (parameter->name()->kind == Kind::Identifier) {
      if (parameterTag->name()->kind == Kind::Identifier &&
          ((parameter->name()->text() == parameterTag->name()->text()) ||
           (parameterIndex == tagIndex && parameterTag->name()->text().empty()))) {
        return parameter->asParameterDeclaration();
      }
    } else if (parameterIndex == tagIndex) {
      return parameter->asParameterDeclaration();
    }
  }
  return nullptr;
}

Node* skipSatisfiesExpressions(Node* node) {
  while (node != nullptr && node->kind == Kind::SatisfiesExpression) {
    node = node->expression();
  }
  return node;
}

Node* getFunctionLikeHost(Node* host) {
  Node* fun = host;
  switch (host->kind) {
    case Kind::VariableStatement: {
      std::span<Node* const> nodes =
          host->asVariableStatement()->declarationList->asVariableDeclarationList()->declarations->nodes;
      if (!nodes.empty()) {
        fun = nodes[0]->initializer();
      }
      break;
    }
    case Kind::PropertyAssignment:
    case Kind::PropertyDeclaration:
      fun = host->initializer();
      break;
    case Kind::ExportAssignment:
    case Kind::ReturnStatement:
      fun = host->expression();
      break;
    case Kind::ExpressionStatement:
      fun = ast::getRightMostAssignedExpression(host->expression());
      break;
    default:
      break;
  }
  fun = skipSatisfiesExpressions(fun);
  if (fun != nullptr && ast::isFunctionLike(fun)) {
    return fun;
  }
  return nullptr;
}

Node* Parser::makeNewCast(Node* t, Node* e, bool isAssertion) {
  Node* assert;
  if (isAssertion) {
    assert = factory->newAsExpression(e, t);
  } else {
    assert = factory->newSatisfiesExpression(e, t);
  }
  finishNodeWithEnd(assert, e->pos(), e->end());
  return assert;
}

ast::ClassLikeBase* getClassLikeData(Node* parent) {
  ast::ClassLikeBase* class_ = nullptr;
  switch (parent->kind) {
    case Kind::ClassDeclaration:
    case Kind::ClassExpression:
      class_ = parent->classLikeData();
      break;
    default:
      break;
  }
  return class_;
}

ast::ModifierList* Parser::createExportModifier(Node* locationNode) {
  Node* exportModifier = factory->newModifier(Kind::ExportKeyword);
  exportModifier->loc = locationNode->loc;
  exportModifier->flags = contextFlags | NodeFlags::Reparsed;
  Node* nodes[] = {exportModifier};
  return newModifierList(locationNode->loc, nodes);
}

// getInnermostNameOfJSDocNamespace returns the innermost identifier from a JSDoc namespace chain
// (ModuleDeclaration). For a simple identifier, it returns the identifier itself. For "A.B.C", it returns the
// identifier "C".
Node* Parser::getInnermostNameOfJSDocNamespace(Node* fullName) {
  if (fullName == nullptr) {
    return nullptr;
  }
  while (fullName->kind == Kind::ModuleDeclaration) {
    Node* body = fullName->asModuleDeclaration()->body;
    if (body == nullptr) {
      return fullName->name();
    }
    fullName = body;
  }
  return fullName;
}

// wrapInJSDocNamespace wraps a statement (typically a type alias) in namespace declarations corresponding to a
// JSDoc dotted name. For example, given name "A.B.C" and a type alias for C, this produces:
//
//	namespace A { namespace B { type C = ... } }
//
// If the name is a simple identifier (not a ModuleDeclaration), it returns the statement as-is.
Node* Parser::wrapInJSDocNamespace(Node* fullName, Node* statement, bool nested) {
  if (fullName == nullptr || !ast::isModuleDeclaration(fullName)) {
    return statement;
  }
  // Recursively wrap from outermost to innermost. Inner namespaces always get an export modifier so members are
  // accessible via dotted access from outside. The outermost namespace is treated as exported only in module files
  // via IsImplicitlyExportedJSDocDeclaration (in the binder), so it does not get an explicit export modifier here.
  Node* wrapped = wrapInJSDocNamespace(fullName->body(), statement, true /*nested*/);
  Node* blockNodes[] = {wrapped};
  Node* block = factory->newModuleBlock(newNodeList(fullName->loc, blockNodes));
  finishReparsedNode(block, fullName);
  ast::ModifierList* modifiers = nullptr;
  if (nested) {
    modifiers = createExportModifier(fullName);
  }
  Node* name = addDeepCloneReparse(fullName->name());
  Node* result = factory->newModuleDeclaration(modifiers, Kind::NamespaceKeyword, name, nullptr, block);
  finishReparsedNode(result, fullName);
  reparsedClones.push_back(result);
  return result;
}

}  // namespace tspp::parser
