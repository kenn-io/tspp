// Port of tsc/internal/ls/hover.go: quick info and documentation at a position.
//
// Clients that announce no capabilities get plain-text documentation, and no Visual Studio content (hovericon.go is
// not ported). Documentation links are written as text: with plain text, Go maps a link's target location only to
// decide whether to write a markdown link, which plain text never does.

#include <algorithm>
#include <string>

#include "ast/ast.hpp"
#include "ast/utilities.hpp"
#include "astnav/tokens.hpp"
#include "checker/nodebuilder.hpp"
#include "compiler/compiler.hpp"
#include "jsnum/jsnum.hpp"
#include "ls/languageservice.hpp"
#include "printer/utilities.hpp"
#include "scanner/utilities.hpp"

namespace tspp::ls {

using ast::Kind;
using ast::Node;
using ast::SymbolFlags;
using checker::Checker;
using checker::Signature;
using checker::SymbolFormatFlags;
using checker::Type;
using checker::TypeFormatFlags;
using checker::VerbosityContext;

namespace {

constexpr SymbolFormatFlags symbolFormatFlags =
    SymbolFormatFlags::WriteTypeParametersOrArguments | SymbolFormatFlags::UseOnlyExternalAliasing |
    SymbolFormatFlags::AllowAnyNodeKind | SymbolFormatFlags::UseAliasDefinedOutsideCurrentScope;
constexpr TypeFormatFlags typeFormatFlags =
    TypeFormatFlags::UseAliasDefinedOutsideCurrentScope | TypeFormatFlags::UseInstantiationExpressions;

struct QuickInfo {
  std::string quickInfo;
  std::string documentation;
};

std::string formatQuickInfo(const std::string& quickInfo);
bool shouldGetType(Node* node);
struct SymbolDisplayInfo {
  DisplayPartsWriter displayParts;
  Node* declaration = nullptr;
};
SymbolDisplayInfo getQuickInfoAndDeclarationAtLocation(Checker* c, ast::Symbol* symbol, Node* node,
                                                       VerbosityContext* vc, ast::SemanticMeaning meaning);
Node* getNodeForQuickInfo(Node* node);
ast::Symbol* getSymbolAtLocationForQuickInfo(Checker* c, Node* node);
std::vector<Signature*> getSignaturesAtLocation(Checker* c, ast::Symbol* symbol, checker::SignatureKind kind,
                                                Node* node);
bool containsTypedefTag(Node* jsdoc);
void writeCode(std::string& b, std::string_view lang, std::string_view code);
void writeComments(std::string& b, Checker* c, std::span<Node* const> comments, bool isMarkdown);
void writeJSDocLink(std::string& b, Checker* c, Node* link, bool quote, bool isMarkdown);
void writeNameLink(std::string& b, Checker* c, Node* name, std::string_view text, bool quote, bool isMarkdown);
std::string_view trimCommentPrefix(std::string_view text);
void writeMarkdownLink(std::string& b, std::string_view text, std::string_view uri, bool quote);
void writeOptionalEntityName(std::string& b, Node* name);
void writeQuotedString(std::string& b, std::string_view str, bool quote);
std::string getEntityNameString(Node* name);
void writeEntityNameParts(std::string& b, Node* node);

std::string_view trimSpaces(std::string_view s) {
  while (!s.empty() && s.front() == ' ') {
    s.remove_prefix(1);
  }
  while (!s.empty() && s.back() == ' ') {
    s.remove_suffix(1);
  }
  return s;
}

QuickInfo getQuickInfoAndDocumentationForSymbol(Checker* c, ast::Symbol* symbol, Node* node, MarkupKind contentFormat,
                                                VerbosityContext* vc) {
  SymbolDisplayInfo info = getQuickInfoAndDeclarationAtLocation(c, symbol, node, vc, getMeaningFromLocation(node));
  std::string quickInfo = info.displayParts.string();
  if (quickInfo.empty()) {
    return {};
  }
  std::string documentation =
      getDocumentationForSymbol(c, symbol, node, info.declaration, contentFormat, false /*commentOnly*/);
  return {std::move(quickInfo), std::move(documentation)};
}

}  // namespace

std::optional<Hover> LanguageService::provideHover(ast::SourceFile* file, int32_t position) {
  MarkupKind contentFormat = MarkupKind::PlainText;
  int verbosityLevel = 0;

  Node* node = astnav::getTouchingPropertyName(file, position);
  if (ast::isSourceFile(node) ||
      (ast::isPropertyAccessOrQualifiedName(node) && !isInComment(file, position, node).has_value())) {
    // Avoid giving quickInfo for the sourceFile as a whole or inside the comment of a/**/.b
    return std::nullopt;
  }
  Checker* c = &program_->getTypeCheckerForFile(file);
  Node* rangeNode = getNodeForQuickInfo(node);
  ast::Symbol* symbol = getSymbolAtLocationForQuickInfo(c, rangeNode);

  // Always create VerbosityContext for hover so that canExpandSymbol can signal canIncreaseVerbosity even at Level 0.
  // The nodebuilder also detects expandable types at Level 0 via shouldExpandType (maxExpansionDepth = 0).
  int maxTruncLen = userPreferences().maximumHoverLength;
  if (maxTruncLen <= 0) {
    maxTruncLen = 500;
  }
  VerbosityContext vc{.level = verbosityLevel, .maxTruncationLength = maxTruncLen};

  QuickInfo info = getQuickInfoAndDocumentationForSymbol(c, symbol, rangeNode, contentFormat, &vc);
  if (info.quickInfo.empty()) {
    return std::nullopt;
  }
  std::string content = contentFormat == MarkupKind::Markdown ? formatQuickInfo(info.quickInfo) + info.documentation
                                                              : info.quickInfo + info.documentation;
  return Hover{std::move(content)};
}

// Tries each documentation source in turn (call-signature documentation, declaration JSDoc, root-symbol JSDoc, alias
// target JSDoc) and returns the first non-empty result, formatted for contentFormat. commentOnly restricts the result
// to the JSDoc summary, excluding the @tag section.
std::string getDocumentationForSymbol(Checker* c, ast::Symbol* symbol, Node* node, Node* declaration,
                                      MarkupKind contentFormat, bool commentOnly);

namespace {

std::string documentationFromSignature(Checker* c, ast::Symbol* symbol, Node* node, Node* location,
                                       MarkupKind contentFormat, bool commentOnly) {
  if (node == nullptr) {
    return "";
  }
  Signature* signature = c->getResolvedSignature(node, nullptr, checker::CheckMode::Normal);
  if (signature == nullptr) {
    return "";
  }
  Node* declaration = signature->declaration;
  if (declaration == nullptr) {
    return "";
  }
  if (ast::isCallSignatureDeclaration(declaration) || ast::isConstructSignatureDeclaration(declaration)) {
    return getDocumentationFromDeclaration(c, symbol, declaration, location, contentFormat, commentOnly);
  }
  return "";
}

std::string documentationFromAlias(Checker* c, ast::Symbol* symbol, Node* node, MarkupKind contentFormat,
                                   bool commentOnly) {
  if (symbol == nullptr || !core::hasFlag(symbol->flags(), SymbolFlags::Alias)) {
    return "";
  }

  ast::Symbol* aliasedSymbol = c->getAliasedSymbol(symbol);
  if (aliasedSymbol == nullptr || aliasedSymbol == c->getUnknownSymbol()) {
    return "";
  }

  std::vector<ast::Symbol*> candidates{aliasedSymbol};
  if (aliasedSymbol->exportSymbol() != nullptr) {
    candidates.push_back(aliasedSymbol->exportSymbol());
  }

  for (ast::Symbol* candidate : candidates) {
    Node* aliasedDeclaration = candidate->valueDeclaration();
    if (aliasedDeclaration == nullptr && !candidate->declarations().empty()) {
      aliasedDeclaration = candidate->declarations()[0];
    }
    if (aliasedDeclaration == nullptr) {
      continue;
    }

    if (std::string documentation =
            getDocumentationFromDeclaration(c, candidate, aliasedDeclaration, node, contentFormat, commentOnly);
        !documentation.empty()) {
      return documentation;
    }
  }

  return "";
}

std::string documentationFromRootSymbols(Checker* c, ast::Symbol* symbol, Node* node, MarkupKind contentFormat,
                                         bool commentOnly) {
  if (symbol == nullptr) {
    return "";
  }

  std::vector<ast::Symbol*> rootSymbols = c->getRootSymbols(symbol);
  if (rootSymbols.size() <= 1) {
    return "";
  }

  std::vector<std::string> docs;
  for (ast::Symbol* rootSymbol : rootSymbols) {
    if (rootSymbol == nullptr) {
      continue;
    }
    std::vector<Node*> declarations(rootSymbol->declarations().begin(), rootSymbol->declarations().end());
    if (declarations.empty() && rootSymbol->valueDeclaration() != nullptr) {
      declarations = {rootSymbol->valueDeclaration()};
    }
    for (Node* declaration : declarations) {
      if (std::string documentation =
              getDocumentationFromDeclaration(c, rootSymbol, declaration, node, contentFormat, commentOnly);
          !documentation.empty() && std::ranges::find(docs, documentation) == docs.end()) {
        docs.push_back(std::move(documentation));
      }
    }
  }
  std::string joined;
  for (size_t i = 0; i < docs.size(); i++) {
    if (i > 0) {
      joined += "\n";
    }
    joined += docs[i];
  }
  return joined;
}

}  // namespace

std::string getDocumentationForSymbol(Checker* c, ast::Symbol* symbol, Node* node, Node* declaration,
                                      MarkupKind contentFormat, bool commentOnly) {
  std::string documentation =
      documentationFromSignature(c, symbol, getCallOrNewExpression(node), node, contentFormat, commentOnly);
  if (!documentation.empty()) {
    return documentation;
  }

  documentation = documentationFromRootSymbols(c, symbol, node, contentFormat, commentOnly);
  if (!documentation.empty()) {
    return documentation;
  }

  documentation = getDocumentationFromDeclaration(c, symbol, declaration, node, contentFormat, commentOnly);
  if (!documentation.empty()) {
    return documentation;
  }

  return documentationFromAlias(c, symbol, node, contentFormat, commentOnly);
}

std::string getDocumentationFromDeclaration(Checker* c, ast::Symbol* /*symbol*/, Node* declaration, Node* /*location*/,
                                            MarkupKind contentFormat, bool commentOnly) {
  if (declaration == nullptr) {
    return "";
  }
  bool isMarkdown = contentFormat == MarkupKind::Markdown;
  std::string b;
  ankerl::unordered_dense::set<ast::Symbol*> seenSymbols;
  if (Node* jsdoc = getJSDocOrTag(c, declaration, seenSymbols);
      jsdoc != nullptr &&
      !(!core::hasFlag(declaration->flags, ast::NodeFlags::Reparsed) && containsTypedefTag(jsdoc))) {
    ast::NodeList* jsdocComments = jsdoc->commentList();
    writeComments(b, c, jsdocComments != nullptr ? jsdocComments->nodes : std::span<Node* const>{}, isMarkdown);
    if (jsdoc->kind == Kind::JSDoc && !commentOnly) {
      if (ast::NodeList* tags = jsdoc->asJSDoc()->tags; tags != nullptr) {
        for (Node* tag : tags->nodes) {
          if (tag->kind == Kind::JSDocTypeTag || tag->kind == Kind::JSDocTypedefTag ||
              tag->kind == Kind::JSDocCallbackTag) {
            continue;
          }
          b += "\n\n";
          if (isMarkdown) {
            b += "*@";
            b += tag->tagName()->text();
            b += "*";
          } else {
            b += "@";
            b += tag->tagName()->text();
          }
          switch (tag->kind) {
            case Kind::JSDocParameterTag:
            case Kind::JSDocPropertyTag:
              writeOptionalEntityName(b, tag->name());
              break;
            case Kind::JSDocAugmentsTag:
              writeOptionalEntityName(b, tag->className()->asTypeReferenceNode()->typeName);
              break;
            case Kind::JSDocTemplateTag: {
              size_t i = 0;
              for (Node* tp : tag->typeParameters()) {
                if (i++ != 0) {
                  b += ",";
                }
                writeOptionalEntityName(b, tp->name());
              }
              break;
            }
            default:
              break;
          }
          ast::NodeList* commentList = tag->commentList();
          std::span<Node* const> comments = commentList != nullptr ? commentList->nodes : std::span<Node* const>{};
          if (tag->kind == Kind::JSDocUnknownTag && tag->tagName()->text() == "example") {
            std::string commentText = scanner::getTextOfJSDocComment(tag->commentList());
            if (commentText.starts_with("<caption>")) {
              if (size_t captionEnd = commentText.find("</caption>");
                  captionEnd != std::string::npos && captionEnd > 0) {
                b += " — ";
                b += commentText.substr(std::string_view("<caption>").size(),
                                        captionEnd - std::string_view("<caption>").size());
                commentText = commentText.substr(captionEnd + std::string_view("</caption>").size());
                // Trim leading blank lines from commentText
                while (true) {
                  size_t s1 = commentText.find_first_not_of(" \t");
                  std::string t1 = s1 == std::string::npos ? "" : commentText.substr(s1);
                  size_t s2 = t1.find_first_not_of("\r\n");
                  std::string t2 = s2 == std::string::npos ? "" : t1.substr(s2);
                  if (t1.size() == t2.size()) {
                    break;
                  }
                  commentText = t2;
                }
              }
            }
            b += "\n";
            if (commentText.size() > 6 && commentText.starts_with("```") && commentText.ends_with("```") &&
                commentText.find('\n') != std::string::npos) {
              b += commentText;
              b += "\n";
            } else {
              writeCode(b, "tsx", commentText);
            }
          } else if (tag->kind == Kind::JSDocSeeTag && tag->asJSDocSeeTag()->nameExpression != nullptr) {
            b += " — ";
            writeNameLink(b, c, tag->asJSDocSeeTag()->nameExpression->name(), "", false /*quote*/, isMarkdown);
            if (!comments.empty()) {
              b += " ";
              writeComments(b, c, comments, isMarkdown);
            }
          } else if (tag->kind == Kind::JSDocThrowsTag && tag->asJSDocThrowsTag()->typeExpression != nullptr) {
            b += " — ";
            b += scanner::getTextOfNode(tag->asJSDocThrowsTag()->typeExpression);
            if (!comments.empty()) {
              b += " ";
              writeComments(b, c, comments, isMarkdown);
            }
          } else if (!comments.empty()) {
            b += " ";
            if (comments[0]->kind != Kind::JSDocText || !comments[0]->textString().starts_with("-")) {
              b += "— ";
            }
            writeComments(b, c, comments, isMarkdown);
          }
        }
      }
    }
  }
  return b;
}

namespace {

std::string formatQuickInfo(const std::string& quickInfo) {
  std::string b;
  writeCode(b, "typescript", quickInfo);
  return b;
}

bool shouldGetType(Node* node) {
  switch (node->kind) {
    case Kind::Identifier:
      // If we're in a JSDoc node with no associated symbol, no binding has taken place for the node and we can't
      // answer questions about types of declaration nodes (such as property declarations).
      return !(core::hasFlag(node->flags, ast::NodeFlags::JSDoc) && ast::isDeclarationName(node)) &&
             !ast::isLabelName(node) && !ast::isTagName(node) && !ast::isConstTypeReference(node->parent);
    case Kind::ThisKeyword:
    case Kind::ThisType:
    case Kind::SuperKeyword:
    case Kind::NamedTupleMember:
      return true;
    case Kind::MetaProperty:
      return ast::isImportMeta(node);
    default:
      return false;
  }
}

std::string literalTypeText(Type* t) {
  // Go's LiteralType.String (ValueToString). An enum member's value is a string or a number.
  const checker::LiteralValue& value = t->asLiteralType()->value;
  if (const std::string_view* s = std::get_if<std::string_view>(&value)) {
    return "\"" + printer::escapeString(*s, printer::QuoteChar::DoubleQuote) + "\"";
  }
  if (const jsnum::Number* n = std::get_if<jsnum::Number>(&value)) {
    return n->toString();
  }
  if (const bool* b = std::get_if<bool>(&value)) {
    return *b ? "true" : "false";
  }
  return "";
}

// Builds the quick info text. Go also builds classified display parts when the client is Visual Studio; that is not
// ported, so every write is the plain-text branch of Go's.
SymbolDisplayInfo getQuickInfoAndDeclarationAtLocation(Checker* c, ast::Symbol* symbol, Node* node,
                                                       VerbosityContext* vc, ast::SemanticMeaning meaning) {
  Node* container = getContainerNode(node);
  VerbosityContext defaultVC;
  if (vc == nullptr) {
    vc = &defaultVC;
  }
  SymbolDisplayInfo result;
  DisplayPartsWriter& dpw = result.displayParts;

  auto writeTypeClassified = [&](Type* t, Node* enclosing, TypeFormatFlags flags) {
    flags |= TypeFormatFlags::MultilineObjectLiterals;
    dpw.write(c->typeToStringEx(t, enclosing, flags, vc));
  };
  auto writeSignatureClassified = [&](Signature* sig, Node* enclosing, TypeFormatFlags flags) {
    flags |= TypeFormatFlags::MultilineObjectLiterals;
    dpw.write(c->signatureToStringEx(sig, enclosing, flags, vc));
  };
  auto writeSymbolClassified = [&](ast::Symbol* s, Node* enclosing, SymbolFlags symbolMeaning,
                                   SymbolFormatFlags flags) {
    dpw.write(c->symbolToStringEx(s, enclosing, symbolMeaning, flags));
  };
  auto writeModuleImportAttributes = [&](ast::Symbol* s) {
    for (Node* declaration : s->declarations()) {
      if (ast::isModuleDeclaration(declaration) && declaration->asModuleDeclaration()->attributes != nullptr) {
        // Go prints the attributes here; the text only extends the quick info, so it is left out.
        dpw.writeKeyword(" with ");
        return;
      }
    }
  };
  if ((node->kind == Kind::ThisKeyword && ast::isInExpressionContext(node)) || ast::isThisInTypeQuery(node)) {
    dpw.writeKeyword("this");
    dpw.writePunctuation(": ");
    writeTypeClassified(c->getTypeAtLocation(node), container, typeFormatFlags);
    return result;
  }
  if (symbol == nullptr) {
    if (shouldGetType(node)) {
      writeTypeClassified(c->getTypeAtLocation(node), container, typeFormatFlags);
    }
    return result;
  }
  ankerl::unordered_dense::set<ast::Symbol*> visitedAliases;
  int aliasLevel = 0;
  Node*& firstDeclaration = result.declaration;
  auto setDeclaration = [&](Node* declaration) {
    if (firstDeclaration == nullptr) {
      firstDeclaration = declaration;
    }
  };
  auto writeNewLine = [&] {
    if (!dpw.string().empty()) {
      dpw.write("\n");
    }
    if (aliasLevel != 0) {
      dpw.writePunctuation("(");
      dpw.write("alias");
      dpw.writePunctuation(") ");
    }
  };
  auto writeSignatures = [&](std::span<Signature* const> signatures, std::string_view prefix, bool parenthesized,
                             ast::Symbol* s) {
    for (size_t i = 0; i < signatures.size(); i++) {
      writeNewLine();
      if (i == 3 && signatures.size() >= 5) {
        dpw.writeComment("// +" + std::to_string(signatures.size() - 3) + " more overloads");
        break;
      }
      if (parenthesized) {
        dpw.writePunctuation("(");
        dpw.write(prefix);
        dpw.writePunctuation(") ");
      } else {
        dpw.writeKeyword(prefix);
      }
      writeSymbolClassified(s, container, SymbolFlags::None, symbolFormatFlags);
      if (core::hasFlag(s->flags(), SymbolFlags::Optional)) {
        dpw.writePunctuation("?");
      }
      writeSignatureClassified(
          signatures[i], container,
          typeFormatFlags | TypeFormatFlags::WriteCallStyleSignature | TypeFormatFlags::WriteTypeArgumentsOfSignature);
    }
  };
  auto writeTypeParams = [&](std::span<Type* const> params) {
    if (!params.empty()) {
      dpw.writePunctuation("<");
      for (size_t i = 0; i < params.size(); i++) {
        Type* tp = params[i];
        if (i != 0) {
          dpw.writePunctuation(", ");
        }
        writeSymbolClassified(tp->symbol, nullptr, SymbolFlags::None, symbolFormatFlags);
        if (Type* cons = c->getConstraintOfTypeParameter(tp); cons != nullptr) {
          dpw.writeKeyword(" extends ");
          writeTypeClassified(cons, nullptr, typeFormatFlags);
        }
        if (Type* def = c->getDefaultFromTypeParameter(tp); def != nullptr) {
          dpw.writeOperator(" = ");
          writeTypeClassified(def, nullptr, typeFormatFlags);
        }
      }
      dpw.writePunctuation(">");
    }
  };
  bool symbolWasExpanded = false;
  auto canExpandSymbol = [&](ast::Symbol* s) {
    // Only offer symbol-level expansion for types that tryExpandSymbol handles: class, interface, enum,
    // namespace/module. For functions/variables/properties, the node builder's probeTypeExpandability detects
    // expandable type components.
    if (!core::hasFlag(s->flags(), SymbolFlags::Class | SymbolFlags::Interface | SymbolFlags::Namespace)) {
      return false;
    }
    Type* t = core::hasFlag(s->flags(), SymbolFlags::Class | SymbolFlags::Interface)
                  ? c->getDeclaredTypeOfSymbol(s)
                  : c->getTypeOfSymbolAtLocation(s, node);
    if (t == nullptr || c->isLibTypeForHoverVerbosity(t)) {
      return false;
    }
    if (vc->level > 0) {
      return true;
    }
    // At level 0, signal that expansion is possible but don't expand
    vc->canIncreaseVerbosity = true;
    return false;
  };
  // Checks if a symbol can be expanded at the current verbosity level. Go then expands it with
  // ExpandSymbolForHover, which is not ported: canExpandSymbol answers true only above level 0, which the language
  // service is never asked for.
  auto tryExpandSymbol = [&](ast::Symbol* s, SymbolFlags /*flags*/) {
    if (symbolWasExpanded) {
      return true;
    }
    if (canExpandSymbol(s)) {
      core::fatal("hover: ExpandSymbolForHover is not ported (verbosity level above 0)");
    }
    return false;
  };
  std::function<void(ast::Symbol*)> writeSymbol = [&](ast::Symbol* s) {
    // Recursively write all meanings of alias
    if (core::hasFlag(s->flags(), SymbolFlags::Alias) && visitedAliases.insert(s).second) {
      if (ast::Symbol* aliasedSymbol = c->getAliasedSymbol(s); aliasedSymbol != c->getUnknownSymbol()) {
        aliasLevel++;
        writeSymbol(aliasedSymbol);
        aliasLevel--;
      }
    }
    SymbolFlags flags;
    switch (meaning) {
      case ast::SemanticMeaning::Value:
        flags = s->flags() & (SymbolFlags::Value | SymbolFlags::Signature);
        break;
      case ast::SemanticMeaning::Type:
        flags = s->flags() & SymbolFlags::Type;
        break;
      case ast::SemanticMeaning::Namespace:
        flags = s->flags() & SymbolFlags::Namespace;
        break;
      default:
        flags = s->flags() & (SymbolFlags::Value | SymbolFlags::Signature | SymbolFlags::Type | SymbolFlags::Namespace);
        break;
    }
    if (flags == SymbolFlags::None) {
      if (aliasLevel != 0 || !dpw.string().empty()) {
        return;
      }
      flags = s->flags() & (SymbolFlags::Value | SymbolFlags::Signature | SymbolFlags::Type | SymbolFlags::Namespace);
      if (flags == SymbolFlags::None) {
        return;
      }
    }
    if (core::hasFlag(flags, SymbolFlags::Property) && s->valueDeclaration() != nullptr &&
        ast::isMethodDeclaration(s->valueDeclaration())) {
      flags = SymbolFlags::Method;
    }
    if (core::hasFlag(flags, SymbolFlags::Variable | SymbolFlags::Property | SymbolFlags::Accessor)) {
      writeNewLine();
      if (core::hasFlag(s->checkFlags(), ast::CheckFlags::IndexSymbol)) {
        dpw.writePunctuation("(");
        dpw.write("index");
        dpw.writePunctuation(") ");
        if (s->parent() != nullptr) {
          writeSymbolClassified(s->parent(), nullptr, SymbolFlags::None, symbolFormatFlags);
        }
        dpw.writePunctuation("[");
        size_t i = 0;
        for (checker::IndexInfo* info : c->getIndexInfosOfIndexSymbol(s)) {
          if (i++ != 0) {
            dpw.writePunctuation(" | ");
          }
          writeTypeClassified(info->keyType, container, typeFormatFlags);
        }
        dpw.writePunctuation("]: ");
      } else {
        if (core::hasFlag(flags, SymbolFlags::Property)) {
          dpw.writePunctuation("(");
          dpw.write("property");
          dpw.writePunctuation(") ");
        } else if (core::hasFlag(flags, SymbolFlags::Accessor)) {
          dpw.writePunctuation("(");
          dpw.write("accessor");
          dpw.writePunctuation(") ");
        } else if (Node* decl = s->valueDeclaration(); decl != nullptr) {
          decl = ast::getRootDeclaration(decl);
          if (ast::isParameterDeclaration(decl)) {
            dpw.writePunctuation("(");
            dpw.write("parameter");
            dpw.writePunctuation(") ");
          } else if (ast::isVarLet(decl)) {
            dpw.writeKeyword("let ");
          } else if (ast::isVarConst(decl)) {
            dpw.writeKeyword("const ");
          } else if (ast::isVarUsing(decl)) {
            dpw.writeKeyword("using ");
          } else if (ast::isVarAwaitUsing(decl)) {
            dpw.writeKeyword("await ");
            dpw.writeKeyword("using ");
          } else {
            dpw.writeKeyword("var ");
          }
        }
        if (s->name() == ast::internalSymbolNameExportEquals && s->parent() != nullptr &&
            core::hasFlag(s->parent()->flags(), SymbolFlags::Module)) {
          dpw.write("exports");
        } else {
          writeSymbolClassified(s, container, SymbolFlags::None, symbolFormatFlags);
        }
        if (core::hasFlag(s->flags(), SymbolFlags::Optional)) {
          dpw.writePunctuation("?");
        }
        dpw.writePunctuation(": ");
      }
      if (Node* callNode = getCallOrNewExpression(node); callNode != nullptr) {
        TypeFormatFlags signatureFlags = typeFormatFlags | TypeFormatFlags::WriteTypeArgumentsOfSignature |
                                         TypeFormatFlags::WriteArrowStyleSignature;
        if (ast::isCallExpression(callNode)) {
          signatureFlags |= TypeFormatFlags::WriteCallStyleSignature;
        }
        writeSignatureClassified(c->getResolvedSignature(callNode, nullptr, checker::CheckMode::Normal), container,
                                 signatureFlags);
      } else {
        Type* t = c->getTypeOfSymbolAtLocation(s, node);
        // If the type is a constrained type parameter, support expansion:
        // Level 0: show just "T", signal canIncreaseVerbosity
        // Level 1+: show "T extends Constraint" with the constraint expanded at level-1
        if (t->symbol != nullptr && core::hasFlag(t->symbol->flags(), SymbolFlags::TypeParameter) &&
            c->getConstraintOfTypeParameter(t) != nullptr) {
          if (vc->level > 0) {
            core::fatal("hover: TypeParameterToStringEx is not ported (verbosity level above 0)");
          }
          writeTypeClassified(t, container, typeFormatFlags);
          vc->canIncreaseVerbosity = true;
        } else {
          writeTypeClassified(t, container, typeFormatFlags);
        }
      }
      Node* declaration = s->valueDeclaration();
      if (declaration == nullptr && !s->declarations().empty()) {
        declaration = s->declarations()[0];
      }
      setDeclaration(declaration);
    }
    if (core::hasFlag(flags, SymbolFlags::EnumMember)) {
      writeNewLine();
      dpw.writePunctuation("(");
      dpw.write("enum member");
      dpw.writePunctuation(") ");
      Type* t = c->getTypeOfSymbol(s);
      writeTypeClassified(t, container, typeFormatFlags);
      if (core::hasFlag(t->flags, checker::TypeFlags::Literal)) {
        dpw.writeOperator(" = ");
        dpw.writeLiteral(literalTypeText(t));
      }
      setDeclaration(s->valueDeclaration());
    }
    if (core::hasFlag(flags, SymbolFlags::Function | SymbolFlags::Method)) {
      bool isMethod = core::hasFlag(flags, SymbolFlags::Method);
      std::string_view prefix = isMethod ? "method" : "function ";
      std::span<Node* const> declarations = s->declarations();
      if (ast::isIdentifier(node) &&
          (ast::isFunctionLikeDeclaration(node->parent) || ast::isMethodSignatureDeclaration(node->parent)) &&
          node->parent->name() == node && std::ranges::find(declarations, node->parent) != declarations.end()) {
        setDeclaration(node->parent);
        Signature* signature = c->getSignatureFromDeclaration(node->parent);
        writeSignatures(std::span<Signature* const>(&signature, 1), prefix, isMethod, s);
      } else {
        std::vector<Signature*> signatures = getSignaturesAtLocation(c, s, checker::SignatureKind::Call, node);
        if (signatures.size() == 1) {
          if (Node* d = signatures[0]->declaration; d != nullptr && !core::hasFlag(d->flags, ast::NodeFlags::JSDoc)) {
            setDeclaration(d);
          }
        }
        writeSignatures(signatures, prefix, isMethod, s);
      }
      setDeclaration(s->valueDeclaration());
    }
    if (core::hasFlag(flags, SymbolFlags::Class | SymbolFlags::Interface)) {
      if (node->kind == Kind::ThisKeyword || ast::isThisInTypeQuery(node)) {
        writeNewLine();
        dpw.writeKeyword("this");
      } else if (node->kind == Kind::ConstructorKeyword &&
                 (ast::isConstructorDeclaration(node->parent) || ast::isConstructSignatureDeclaration(node->parent))) {
        setDeclaration(node->parent);
        Signature* signature = c->getSignatureFromDeclaration(node->parent);
        writeSignatures(std::span<Signature* const>(&signature, 1), "constructor ", false, s);
      } else {
        std::vector<Signature*> signatures;
        if (core::hasFlag(flags, SymbolFlags::Class) && getCallOrNewExpression(node) != nullptr) {
          signatures = getSignaturesAtLocation(c, s, checker::SignatureKind::Construct, node);
        }
        if (signatures.size() == 1) {
          if (Node* d = signatures[0]->declaration; d != nullptr && !core::hasFlag(d->flags, ast::NodeFlags::JSDoc)) {
            setDeclaration(d);
          }
          writeSignatures(signatures, "constructor ", false, s);
        } else {
          writeNewLine();
          if (core::hasFlag(flags, SymbolFlags::Class)) {
            Node* classExpression = ast::getDeclarationOfKind(s, Kind::ClassExpression);
            if (classExpression != nullptr) {
              // Local class expression: show "(local class)" prefix
              dpw.writePunctuation("(");
              dpw.write("local class");
              dpw.writePunctuation(") ");
            }
            if (!tryExpandSymbol(s, flags)) {
              if (classExpression == nullptr) {
                if (std::ranges::any_of(s->declarations(), [](Node* d) {
                      return ast::isClassDeclaration(d) && ast::hasAbstractModifier(d);
                    })) {
                  dpw.writeKeyword("abstract ");
                }
                dpw.writeKeyword("class ");
              }
              writeSymbolClassified(s, container, SymbolFlags::None, symbolFormatFlags);
              writeTypeParams(c->getDeclaredTypeOfSymbol(s)->asInterfaceType()->localTypeParameters());
            }
          } else {
            if (!tryExpandSymbol(s, flags)) {
              dpw.writeKeyword("interface ");
              writeSymbolClassified(s, container, SymbolFlags::None, symbolFormatFlags);
              writeTypeParams(c->getDeclaredTypeOfSymbol(s)->asInterfaceType()->localTypeParameters());
            }
          }
        }
      }
      if (core::hasFlag(flags, SymbolFlags::Class)) {
        setDeclaration(s->valueDeclaration());
      } else {
        Node* found = nullptr;
        for (Node* d : s->declarations()) {
          if (ast::isInterfaceDeclaration(d)) {
            found = d;
            break;
          }
        }
        setDeclaration(found);
      }
    }
    if (core::hasFlag(flags, SymbolFlags::Enum)) {
      writeNewLine();
      if (!tryExpandSymbol(s, flags)) {
        if (std::ranges::any_of(s->declarations(),
                                [](Node* d) { return ast::isEnumDeclaration(d) && ast::isEnumConst(d); })) {
          dpw.writeKeyword("const ");
        }
        dpw.writeKeyword("enum ");
        writeSymbolClassified(s, container, SymbolFlags::None, symbolFormatFlags);
      }
      Node* found = nullptr;
      for (Node* d : s->declarations()) {
        if (ast::isEnumDeclaration(d)) {
          found = d;
          break;
        }
      }
      setDeclaration(found);
    }
    if (core::hasFlag(flags, SymbolFlags::Module)) {
      writeNewLine();
      if (!tryExpandSymbol(s, flags)) {
        bool isModule = s->valueDeclaration() != nullptr &&
                        (ast::isSourceFile(s->valueDeclaration()) || ast::isAmbientModule(s->valueDeclaration()));
        dpw.writeKeyword(isModule ? "module " : "namespace ");
        writeSymbolClassified(s, container, SymbolFlags::None, symbolFormatFlags);
        writeModuleImportAttributes(s);
      }
      Node* found = nullptr;
      for (Node* d : s->declarations()) {
        if (ast::isModuleDeclaration(d)) {
          found = d;
          break;
        }
      }
      setDeclaration(found);
    }
    if (core::hasFlag(flags, SymbolFlags::TypeParameter)) {
      writeNewLine();
      dpw.writePunctuation("(");
      dpw.write("type parameter");
      dpw.writePunctuation(") ");
      if (ast::isIdentifier(node) && ast::isTypeReferenceNode(node->parent) &&
          checker::isDistributedTypeParameter(c->getTypeAtLocation(node->parent))) {
        dpw.writePunctuation("(");
        dpw.write("distributed");
        dpw.writePunctuation(") ");
      }
      Type* tp = c->getDeclaredTypeOfSymbol(s);
      writeSymbolClassified(s, container, SymbolFlags::None, symbolFormatFlags);
      if (Type* cons = c->getConstraintOfTypeParameter(tp); cons != nullptr) {
        dpw.writeKeyword(" extends ");
        writeTypeClassified(cons, container, typeFormatFlags);
      }
      // Show context: "in ClassName<T>" or "in funcName<T>(...)"
      if (s->parent() != nullptr) {
        // Class/Interface type parameter
        dpw.writeKeyword(" in ");
        writeSymbolClassified(s->parent(), container, SymbolFlags::None, symbolFormatFlags);
        if (checker::InterfaceType* parentType = c->getDeclaredTypeOfSymbol(s->parent())->asInterfaceType();
            parentType != nullptr) {
          writeTypeParams(parentType->localTypeParameters());
        }
      } else {
        // Method/function type parameter
        Node* decl = ast::getDeclarationOfKind(s, Kind::TypeParameter);
        if (decl != nullptr && decl->parent != nullptr) {
          Node* declaration = decl->parent;
          if (ast::isFunctionLike(declaration)) {
            dpw.writeKeyword(" in ");
            if (declaration->kind == Kind::ConstructSignature) {
              dpw.writeKeyword("new ");
            } else if (declaration->kind != Kind::CallSignature && declaration->name() != nullptr) {
              writeSymbolClassified(ast::nodeSymbol(declaration), container, SymbolFlags::None, symbolFormatFlags);
            }
            if (Signature* sig = c->getSignatureFromDeclaration(declaration); sig != nullptr) {
              writeSignatureClassified(sig, container,
                                       typeFormatFlags | TypeFormatFlags::WriteTypeArgumentsOfSignature);
            }
          } else if (ast::isTypeAliasDeclaration(declaration)) {
            dpw.writeKeyword(" in ");
            dpw.writeKeyword("type ");
            writeSymbolClassified(ast::nodeSymbol(declaration), container, SymbolFlags::None, symbolFormatFlags);
            if (ast::Symbol* declSymbol = ast::nodeSymbol(declaration); declSymbol != nullptr) {
              writeTypeParams(c->getTypeAliasTypeParameters(declSymbol));
            }
          }
        }
      }
      Node* found = nullptr;
      for (Node* d : s->declarations()) {
        if (ast::isTypeParameterDeclaration(d)) {
          found = d;
          break;
        }
      }
      setDeclaration(found);
    }
    if (core::hasFlag(flags, SymbolFlags::TypeAlias)) {
      writeNewLine();
      dpw.writeKeyword("type ");
      writeSymbolClassified(s, container, SymbolFlags::None, symbolFormatFlags);
      writeTypeParams(c->getTypeAliasTypeParameters(s));
      dpw.writeOperator(" = ");
      Type* typeAliasType = node->parent != nullptr && ast::isConstTypeReference(node->parent)
                                ? c->getTypeAtLocation(node->parent)
                                : c->getDeclaredTypeOfSymbol(s);
      writeTypeClassified(typeAliasType, container, typeFormatFlags | TypeFormatFlags::InTypeAlias);
      Node* found = nullptr;
      for (Node* d : s->declarations()) {
        if (ast::isTypeOrJSTypeAliasDeclaration(d)) {
          found = d;
          break;
        }
      }
      setDeclaration(found);
    }
    if (core::hasFlag(flags, SymbolFlags::Signature)) {
      writeNewLine();
      writeTypeClassified(c->getTypeOfSymbol(s), container, typeFormatFlags);
    }
  };
  writeSymbol(symbol);

  return result;
}

Node* getNodeForQuickInfo(Node* node) {
  if (node->parent == nullptr) {
    return node;
  }
  if (ast::isNewExpression(node->parent) && node->pos() == node->parent->pos()) {
    return node->parent->expression();
  }
  if (ast::isNamedTupleMember(node->parent) && node->pos() == node->parent->pos()) {
    return node->parent;
  }
  if (ast::isImportMeta(node->parent) && node->parent->name() == node) {
    return node->parent;
  }
  if (ast::isJsxNamespacedName(node->parent)) {
    return node->parent;
  }
  return node;
}

ast::Symbol* getSymbolAtLocationForQuickInfo(Checker* c, Node* node) {
  if (Node* objectElement = getContainingObjectLiteralElement(node); objectElement != nullptr) {
    if (Type* contextualType = c->getContextualTypeExported(objectElement->parent, checker::ContextFlags::None);
        contextualType != nullptr) {
      if (std::vector<ast::Symbol*> properties =
              c->getPropertySymbolsFromContextualType(objectElement, contextualType, false /*unionSymbolOk*/);
          properties.size() == 1) {
        return properties[0];
      }
    }
  }
  return c->getSymbolAtLocation(node);
}

std::vector<Signature*> getSignaturesAtLocation(Checker* c, ast::Symbol* symbol, checker::SignatureKind kind,
                                                Node* node) {
  std::span<Signature* const> signatures =
      c->getSignaturesOfType(c->removeMissingOrUndefinedType(c->getTypeOfSymbol(symbol)), kind);
  if (signatures.size() > 1 || (signatures.size() == 1 && !c->signatureTypeParameters(signatures[0]).empty())) {
    if (Node* callNode = getCallOrNewExpression(node); callNode != nullptr) {
      // We have a call or new expression, return the resolved signature
      return {c->getResolvedSignature(callNode, nullptr, checker::CheckMode::Normal)};
    }
  }
  return std::vector<Signature*>(signatures.begin(), signatures.end());
}

}  // namespace

Node* getCallOrNewExpression(Node* node) {
  if (ast::isSourceFile(node)) {
    return nullptr;
  }
  if (ast::isPropertyAccessExpression(node->parent) && node->parent->name() == node) {
    node = node->parent;
  }
  if ((ast::isCallExpression(node->parent) || ast::isNewExpression(node->parent)) &&
      node->parent->expression() == node) {
    return node->parent;
  }
  return nullptr;
}

namespace {

bool containsTypedefTag(Node* jsdoc) {
  if (jsdoc->kind == Kind::JSDoc) {
    if (ast::NodeList* tags = jsdoc->asJSDoc()->tags; tags != nullptr) {
      for (Node* tag : tags->nodes) {
        if (tag->kind == Kind::JSDocTypedefTag || tag->kind == Kind::JSDocCallbackTag) {
          return true;
        }
      }
    }
  }
  return false;
}

void writeCode(std::string& b, std::string_view lang, std::string_view code) {
  if (code.empty()) {
    return;
  }
  size_t ticks = 3;
  while (code.find(std::string(ticks, '`')) != std::string_view::npos) {
    ticks++;
  }
  b.append(ticks, '`');
  b += lang;
  b += '\n';
  b += code;
  b += '\n';
  b.append(ticks, '`');
  b += '\n';
}

void writeComments(std::string& b, Checker* c, std::span<Node* const> comments, bool isMarkdown) {
  for (Node* comment : comments) {
    switch (comment->kind) {
      case Kind::JSDocText:
        b += comment->textString();
        break;
      case Kind::JSDocLink:
      case Kind::JSDocLinkPlain:
        writeJSDocLink(b, c, comment, false /*quote*/, isMarkdown);
        break;
      case Kind::JSDocLinkCode:
        writeJSDocLink(b, c, comment, true /*quote*/, isMarkdown);
        break;
      default:
        break;
    }
  }
}

void writeJSDocLink(std::string& b, Checker* c, Node* link, bool quote, bool isMarkdown) {
  Node* name = link->name();
  std::string linkTextString = link->textString();
  std::string_view text = trimSpaces(linkTextString);
  if (name == nullptr) {
    writeQuotedString(b, text, quote && isMarkdown);
    return;
  }
  if (ast::isIdentifier(name) && (name->text() == "http" || name->text() == "https") && text.starts_with("://")) {
    std::string linkText = std::string(name->text()) + std::string(text);
    std::string linkUri = linkText;
    if (size_t commentPos = linkText.find_first_of(" |"); commentPos != std::string::npos) {
      linkUri = linkText.substr(0, commentPos);
      linkText = std::string(trimCommentPrefix(std::string_view(linkText).substr(commentPos)));
      if (linkText.empty()) {
        linkText = linkUri;
      }
    }
    if (isMarkdown) {
      writeMarkdownLink(b, linkText, linkUri, quote);
    } else {
      writeQuotedString(b, linkText, false);
      if (linkText != linkUri) {
        b += " (";
        b += linkUri;
        b += ")";
      }
    }
    return;
  }
  writeNameLink(b, c, name, text, quote, isMarkdown);
}

void writeNameLink(std::string& b, Checker* c, Node* name, std::string_view text, bool quote, bool isMarkdown) {
  std::vector<Node*> declarations = getDeclarationsFromLocation(c, name);
  if (!declarations.empty()) {
    size_t prefixLen = text.starts_with("()") ? 2 : 0;
    std::string linkText(trimCommentPrefix(text.substr(prefixLen)));
    if (linkText.empty()) {
      linkText = getEntityNameString(name) + std::string(text.substr(0, prefixLen));
    }
    // Go writes a markdown link to the declaration's mapped location when the content is markdown; plain text, the
    // only format ported, writes the text alone.
    (void)isMarkdown;
    writeQuotedString(b, linkText, false);
    return;
  }
  writeQuotedString(b, getEntityNameString(name) + (text.empty() ? "" : " ") + std::string(text), quote && isMarkdown);
}

std::string_view trimCommentPrefix(std::string_view text) {
  while (!text.empty() && text.front() == ' ') {
    text.remove_prefix(1);
  }
  if (text.starts_with("|")) {
    text.remove_prefix(1);
  }
  while (!text.empty() && text.front() == ' ') {
    text.remove_prefix(1);
  }
  return text;
}

void writeMarkdownLink(std::string& b, std::string_view text, std::string_view uri, bool quote) {
  b += "[";
  writeQuotedString(b, text, quote);
  b += "](";
  b += uri;
  b += ")";
}

void writeOptionalEntityName(std::string& b, Node* name) {
  if (name != nullptr) {
    b += " ";
    writeQuotedString(b, getEntityNameString(name), true /*quote*/);
  }
}

void writeQuotedString(std::string& b, std::string_view str, bool quote) {
  if (quote && str.find('`') == std::string_view::npos) {
    b += "`";
    b += str;
    b += "`";
  } else {
    b += str;
  }
}

std::string getEntityNameString(Node* name) {
  std::string b;
  writeEntityNameParts(b, name);
  return b;
}

void writeEntityNameParts(std::string& b, Node* node) {
  switch (node->kind) {
    case Kind::Identifier:
      b += node->text();
      break;
    case Kind::QualifiedName:
      writeEntityNameParts(b, node->asQualifiedName()->left);
      b += '.';
      writeEntityNameParts(b, node->asQualifiedName()->right);
      break;
    case Kind::PropertyAccessExpression:
      writeEntityNameParts(b, node->expression());
      b += '.';
      writeEntityNameParts(b, node->name());
      break;
    case Kind::ParenthesizedExpression:
    case Kind::ExpressionWithTypeArguments:
      writeEntityNameParts(b, node->expression());
      break;
    case Kind::JSDocNameReference:
      writeEntityNameParts(b, node->name());
      break;
    default:
      break;
  }
}

}  // namespace

}  // namespace tspp::ls
