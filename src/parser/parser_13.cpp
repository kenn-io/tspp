// Port of tsc/internal/parser/parser.go, part 13: comment pragmas, reference directives and JavaScript syntax
// checks.

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "gostd/strings.hpp"
#include "gostd/utf8.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"
#include "stringutil/util.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

namespace {

bool match(std::string_view text, int32_t pos, std::string_view s) { return text.substr(pos).starts_with(s); }

int32_t skipBlanks(std::string_view text, int32_t pos) {
  auto n = static_cast<int32_t>(text.size());
  while (pos < n && (text[pos] == ' ' || text[pos] == '\t')) {
    pos++;
  }
  return pos;
}

int32_t skipNonBlanks(std::string_view text, int32_t pos) {
  auto n = static_cast<int32_t>(text.size());
  while (pos < n && (text[pos] != ' ' && text[pos] != '\t' && text[pos] != '\r' && text[pos] != '\n')) {
    pos++;
  }
  return pos;
}

int32_t skipTo(std::string_view text, int32_t pos, std::string_view s) {
  if (pos >= static_cast<int32_t>(text.size())) {
    return -1;
  }
  size_t i = text.find(s, static_cast<size_t>(pos));
  if (i == std::string_view::npos) {
    return -1;
  }
  return static_cast<int32_t>(i);
}

int32_t lineEndPos(std::string_view text, int32_t pos) {
  auto n = static_cast<int32_t>(text.size());
  while (pos < n) {
    auto [ch, size] = gostd::utf8::decodeRuneInString(text.substr(pos));
    if (stringutil::isLineBreak(ch)) {
      return pos;
    }
    pos += size;
  }
  return n;
}

std::string extractName(std::string_view text, int32_t pos) {
  int32_t start = pos;
  auto n = static_cast<int32_t>(text.size());
  while (pos < n &&
         ((text[pos] >= 'A' && text[pos] <= 'Z') || (text[pos] >= 'a' && text[pos] <= 'z') || text[pos] == '-')) {
    pos++;
  }
  return gostd::strings::toLower(text.substr(start, pos - start));
}

// Go returns (string, bool); an empty optional is the false case.
std::optional<std::string_view> extractQuotedString(std::string_view text, int32_t pos) {
  auto n = static_cast<int32_t>(text.size());
  if (pos == n) {
    return std::nullopt;
  }
  char quote = text[pos];
  if (quote != '\'' && quote != '"') {
    return std::nullopt;
  }
  pos++;
  int32_t start = pos;
  while (pos < n && text[pos] != quote) {
    pos++;
  }
  if (pos == n) {
    return std::nullopt;
  }
  return text.substr(start, pos - start);
}

}  // namespace

std::vector<ast::Pragma> getCommentPragmas(std::string_view sourceText) {
  std::vector<ast::Pragma> pragmas;
  scanner::getLeadingCommentRanges(sourceText, 0, [&](const ast::CommentRange& commentRange) {
    std::string_view comment = sourceText.substr(commentRange.pos(), commentRange.len());
    std::vector<ast::Pragma> extracted = extractPragmas(commentRange, comment);
    for (ast::Pragma& pragma : extracted) {
      pragmas.push_back(std::move(pragma));
    }
    return true;
  });
  return pragmas;
}

std::vector<ast::Pragma> extractPragmas(const ast::CommentRange& commentRange, std::string_view text) {
  if (commentRange.kind == Kind::SingleLineCommentTrivia) {
    int32_t pos = 2;
    bool tripleSlash = match(text, pos, "/");
    if (tripleSlash) {
      pos++;
    }
    pos = skipBlanks(text, pos);
    if (tripleSlash && match(text, pos, "<")) {
      std::string tagName = extractName(text, pos + 1);
      if (tagName != "reference") {
        return {};
      }
      pos += 10;
      ast::Pragma pragma;
      static_cast<ast::CommentRange&>(pragma) = commentRange;
      pragma.name = "reference";
      for (;;) {
        pos = skipBlanks(text, pos);
        if (match(text, pos, "/>")) {
          break;
        }
        std::string argName = extractName(text, pos);
        if (argName.empty()) {
          break;
        }
        pos = skipBlanks(text, pos + static_cast<int32_t>(argName.size()));
        if (!match(text, pos, "=")) {
          break;
        }
        pos = skipBlanks(text, pos + 1);
        std::optional<std::string_view> value = extractQuotedString(text, pos);
        if (!value) {
          break;
        }
        auto valueLen = static_cast<int32_t>(value->size());
        ast::PragmaArgument arg;
        static_cast<core::TextRange&>(arg) =
            core::newTextRange(commentRange.pos() + pos + 1, commentRange.pos() + pos + 1 + valueLen);
        arg.name = argName;
        arg.value = std::string(*value);
        pragma.args.insert_or_assign(argName, std::move(arg));
        pos += valueLen + 2;
      }
      std::vector<ast::Pragma> result;
      result.push_back(std::move(pragma));
      return result;
    }
    if (match(text, pos, "@")) {
      pos++;
      std::string pragmaName = extractName(text, pos);
      if (!(pragmaName == "ts-check" || pragmaName == "ts-nocheck")) {
        return {};
      }
      ast::Pragma pragma;
      static_cast<ast::CommentRange&>(pragma) = commentRange;
      pragma.name = pragmaName;
      std::vector<ast::Pragma> result;
      result.push_back(std::move(pragma));
      return result;
    }
  }
  if (commentRange.kind == Kind::MultiLineCommentTrivia) {
    if (text.ends_with("*/")) {
      text.remove_suffix(2);
    }
    int32_t pos = 2;
    std::vector<ast::Pragma> pragmas;
    for (;;) {
      if (pos = skipTo(text, pos, "@"); pos < 0) {
        break;
      }
      // Mirrors the /@(\S+)(\s+(?:\S.*)?)?$/gm pragma regex used by TypeScript: the '@' must be immediately
      // followed by a non-whitespace pragma name, and the remainder of the line is consumed as that pragma's
      // arguments. As a consequence, only the first '@'-token on a line is considered, so an unrelated '@token'
      // earlier on the line (e.g. an email address) prevents a later '@jsx' on the same line from being treated as a
      // pragma.
      int32_t namePos = pos + 1;
      int32_t nameEnd = skipNonBlanks(text, namePos);
      if (nameEnd == namePos) {
        pos++;
        continue;
      }
      int32_t lineEnd = lineEndPos(text, pos);
      std::string pragmaName = gostd::strings::toLower(text.substr(namePos, nameEnd - namePos));
      if (pragmaName == "jsx" || pragmaName == "jsxfrag" || pragmaName == "jsximportsource" ||
          pragmaName == "jsxruntime") {
        int32_t start = skipBlanks(text, nameEnd);
        int32_t argEnd = skipNonBlanks(text, start);
        if (argEnd != start) {
          ast::PragmaArgument arg;
          static_cast<core::TextRange&>(arg) =
              core::newTextRange(commentRange.pos() + start, commentRange.pos() + argEnd);
          arg.name = "factory";
          arg.value = std::string(text.substr(start, argEnd - start));
          ast::Pragma pragma;
          static_cast<ast::CommentRange&>(pragma) = commentRange;
          pragma.name = pragmaName;
          pragma.args.insert_or_assign("factory", std::move(arg));
          pragmas.push_back(std::move(pragma));
        }
      }
      pos = lineEnd;
    }
    return pragmas;
  }
  return {};
}

void Parser::processPragmasIntoFields(ast::SourceFile* context) {
  context->checkJsDirective.reset();
  context->referencedFiles.clear();
  context->typeReferenceDirectives.clear();
  context->libReferenceDirectives.clear();
  for (const ast::Pragma& pragma : context->pragmas) {
    if (pragma.name == "reference") {
      auto find = [&](std::string_view name) -> const ast::PragmaArgument* {
        auto it = pragma.args.find(name);
        return it == pragma.args.end() ? nullptr : &it->second;
      };
      const ast::PragmaArgument* types = find("types");
      const ast::PragmaArgument* lib = find("lib");
      const ast::PragmaArgument* path = find("path");
      const ast::PragmaArgument* resolutionMode = find("resolution-mode");
      const ast::PragmaArgument* preserve = find("preserve");
      const ast::PragmaArgument* noDefaultLib = find("no-default-lib");
      bool preserveValue = preserve != nullptr && preserve->value == "true";
      if (noDefaultLib != nullptr && noDefaultLib->value == "true") {
        // Ignored.
      } else if (types != nullptr) {
        core::ModuleKind parsed = core::ModuleKind::None;
        if (resolutionMode != nullptr) {
          parsed = parseResolutionMode(resolutionMode->value, resolutionMode->pos(), resolutionMode->end());
        }
        ast::FileReference ref;
        static_cast<core::TextRange&>(ref) = *types;
        ref.fileName = types->value;
        ref.resolutionMode = parsed;
        ref.preserve = preserveValue;
        context->typeReferenceDirectives.push_back(std::move(ref));
      } else if (lib != nullptr) {
        ast::FileReference ref;
        static_cast<core::TextRange&>(ref) = *lib;
        ref.fileName = lib->value;
        ref.preserve = preserveValue;
        context->libReferenceDirectives.push_back(std::move(ref));
      } else if (path != nullptr) {
        ast::FileReference ref;
        static_cast<core::TextRange&>(ref) = *path;
        ref.fileName = path->value;
        ref.preserve = preserveValue;
        context->referencedFiles.push_back(std::move(ref));
      } else {
        parseErrorAtRange(pragma, diag::Invalid_reference_directive_syntax, {});
      }
    } else if (pragma.name == "ts-check" || pragma.name == "ts-nocheck") {
      // _last_ of either nocheck or check in a file is the "winner"
      if (!context->checkJsDirective || pragma.pos() > context->checkJsDirective->range.pos()) {
        context->checkJsDirective = ast::CheckJsDirective{pragma.name == "ts-check", pragma};
      }
    } else if (pragma.name == "jsx" || pragma.name == "jsxfrag" || pragma.name == "jsximportsource" ||
               pragma.name == "jsxruntime") {
      // Nothing to do here
    } else {
      core::fatal("Unhandled pragma kind: " + pragma.name);
    }
  }
}

core::ModuleKind Parser::parseResolutionMode(std::string_view mode, int32_t pos, int32_t end) {
  if (mode == "import") {
    return core::ModuleKind::ESNext;
  }
  if (mode == "require") {
    return core::ModuleKind::CommonJS;
  }
  parseErrorAt(pos, end, diag::X_resolution_mode_should_be_either_require_or_import);
  return core::ModuleKind::None;
}

// jsErrorAtRange is a template in parser.hpp.

void Parser::checkJSDecoratorSyntax(Node* node) {
  std::span<Node* const> modifiers = node->modifierNodes();
  if (modifiers.empty()) {
    return;
  }
  if (ast::canHaveIllegalDecorators(node)) {
    for (Node* modifier : modifiers) {
      if (ast::isDecorator(modifier)) {
        jsErrorAtRange(modifier->loc, diag::Decorators_are_not_valid_here);
        break;
      }
    }
  } else if (ast::canHaveDecorators(node)) {
    auto findIndex = [&](auto&& predicate) -> int32_t {
      auto it = std::find_if(modifiers.begin(), modifiers.end(), predicate);
      return it == modifiers.end() ? -1 : static_cast<int32_t>(it - modifiers.begin());
    };
    int32_t decoratorIndex = findIndex([](Node* m) { return ast::isDecorator(m); });
    if (decoratorIndex >= 0) {
      if (ast::isClassDeclaration(node)) {
        int32_t exportIndex = findIndex([](Node* m) { return isExportModifier(m); });
        if (exportIndex >= 0) {
          int32_t defaultIndex = findIndex([](Node* m) { return m->kind == Kind::DefaultKeyword; });
          if (decoratorIndex > exportIndex && defaultIndex >= 0 && decoratorIndex < defaultIndex) {
            // Decorator between `export` and `default`
            jsErrorAtRange(modifiers[decoratorIndex]->loc, diag::Decorators_are_not_valid_here);
          } else if (decoratorIndex < exportIndex) {
            // Find a trailing decorator after the export keyword
            int32_t trailingDecoratorIndex = -1;
            for (auto i = static_cast<size_t>(exportIndex); i < modifiers.size(); i++) {
              if (ast::isDecorator(modifiers[i])) {
                trailingDecoratorIndex = static_cast<int32_t>(i);
                break;
              }
            }
            if (trailingDecoratorIndex >= 0) {
              Node* trailing = modifiers[trailingDecoratorIndex];
              Node* leading = modifiers[decoratorIndex];
              ast::DiagnosticPtr d = ast::newDiagnostic(
                  nullptr, core::newTextRange(scanner::skipTrivia(sourceText, trailing->pos()), trailing->end()),
                  diag::Decorators_may_not_appear_after_export_or_export_default_if_they_also_appear_before_export);
              d->addRelatedInfo(ast::newDiagnostic(
                  nullptr, core::newTextRange(scanner::skipTrivia(sourceText, leading->pos()), leading->end()),
                  diag::Decorator_used_before_export_here));
              jsDiagnostics.push_back(std::move(d));
            }
          }
        }
      }
    }
  }
}

Node* Parser::checkJSSyntax(Node* node) {
  if (!core::hasFlag(node->flags, NodeFlags::JavaScriptFile) ||
      core::hasFlag(node->flags, NodeFlags::JSDoc | NodeFlags::Reparsed)) {
    return node;
  }
  auto notReparsed = [](Node* n) { return !core::hasFlag(n->flags, NodeFlags::Reparsed); };
  switch (node->kind) {
    case Kind::Parameter:
    case Kind::PropertyDeclaration:
    case Kind::MethodDeclaration:
      if (Node* questionToken = node->questionToken();
          questionToken != nullptr && notReparsed(questionToken) && ast::isQuestionToken(questionToken)) {
        jsErrorAtRange(questionToken->loc, diag::The_0_modifier_can_only_be_used_in_TypeScript_files, "?");
      }
      [[fallthrough]];
    case Kind::MethodSignature:
    case Kind::Constructor:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::FunctionExpression:
    case Kind::FunctionDeclaration:
    case Kind::ArrowFunction:
    case Kind::VariableDeclaration:
    case Kind::IndexSignature:
      if (ast::isFunctionLike(node) && node->body() == nullptr) {
        jsErrorAtRange(node->loc, diag::Signature_declarations_can_only_be_used_in_TypeScript_files);
      } else if (Node* t = node->type(); t != nullptr && notReparsed(t)) {
        jsErrorAtRange(t->loc, diag::Type_annotations_can_only_be_used_in_TypeScript_files);
      }
      break;
    case Kind::ImportDeclaration:
      if (Node* clause = node->importClause(); clause != nullptr && clause->isTypeOnly()) {
        jsErrorAtRange(node->loc, diag::X_0_declarations_can_only_be_used_in_TypeScript_files, "import type");
      }
      break;
    case Kind::ExportDeclaration:
      if (node->isTypeOnly()) {
        jsErrorAtRange(node->loc, diag::X_0_declarations_can_only_be_used_in_TypeScript_files, "export type");
      }
      break;
    case Kind::ImportSpecifier:
      if (node->isTypeOnly()) {
        jsErrorAtRange(node->loc, diag::X_0_declarations_can_only_be_used_in_TypeScript_files, "import...type");
      }
      break;
    case Kind::ExportSpecifier:
      if (node->isTypeOnly()) {
        jsErrorAtRange(node->loc, diag::X_0_declarations_can_only_be_used_in_TypeScript_files, "export...type");
      }
      break;
    case Kind::ImportEqualsDeclaration:
      jsErrorAtRange(node->loc, diag::X_import_can_only_be_used_in_TypeScript_files);
      break;
    case Kind::ExportAssignment:
      if (node->asExportAssignment()->isExportEquals) {
        jsErrorAtRange(node->loc, diag::X_export_can_only_be_used_in_TypeScript_files);
      }
      break;
    case Kind::HeritageClause:
      if (node->asHeritageClause()->token == Kind::ImplementsKeyword) {
        jsErrorAtRange(node->loc, diag::X_implements_clauses_can_only_be_used_in_TypeScript_files);
      }
      break;
    case Kind::InterfaceDeclaration:
      jsErrorAtRange(node->name()->loc, diag::X_0_declarations_can_only_be_used_in_TypeScript_files, "interface");
      break;
    case Kind::ModuleDeclaration:
      jsErrorAtRange(node->name()->loc, diag::X_0_declarations_can_only_be_used_in_TypeScript_files,
                     scanner::tokenToString(node->asModuleDeclaration()->keyword));
      break;
    case Kind::TypeAliasDeclaration:
      jsErrorAtRange(node->name()->loc, diag::Type_aliases_can_only_be_used_in_TypeScript_files);
      break;
    case Kind::EnumDeclaration:
      jsErrorAtRange(node->name()->loc, diag::X_0_declarations_can_only_be_used_in_TypeScript_files, "enum");
      break;
    case Kind::NonNullExpression:
      jsErrorAtRange(node->loc, diag::Non_null_assertions_can_only_be_used_in_TypeScript_files);
      break;
    case Kind::AsExpression:
      jsErrorAtRange(node->type()->loc, diag::Type_assertion_expressions_can_only_be_used_in_TypeScript_files);
      break;
    case Kind::SatisfiesExpression:
      jsErrorAtRange(node->type()->loc, diag::Type_satisfaction_expressions_can_only_be_used_in_TypeScript_files);
      break;
    default:
      break;
  }
  // Check decorator placement in JS files
  checkJSDecoratorSyntax(node);
  // Check absence of type parameters, type arguments and non-JavaScript modifiers
  switch (node->kind) {
    case Kind::ClassDeclaration:
    case Kind::ClassExpression:
    case Kind::MethodDeclaration:
    case Kind::Constructor:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::FunctionExpression:
    case Kind::FunctionDeclaration:
    case Kind::ArrowFunction:
      if (NodeList* list = node->typeParameterList();
          list != nullptr && std::any_of(list->nodes.begin(), list->nodes.end(), notReparsed)) {
        jsErrorAtRange(list->loc, diag::Type_parameter_declarations_can_only_be_used_in_TypeScript_files);
      }
      [[fallthrough]];
    case Kind::VariableStatement:
    case Kind::PropertyDeclaration:
      for (Node* modifier : node->modifierNodes()) {
        if (notReparsed(modifier) && modifier->kind != Kind::Decorator &&
            !core::hasFlag(ast::modifierToFlag(modifier->kind), ast::ModifierFlags::JavaScript)) {
          jsErrorAtRange(modifier->loc, diag::The_0_modifier_can_only_be_used_in_TypeScript_files,
                         scanner::tokenToString(modifier->kind));
        }
      }
      break;
    case Kind::Parameter: {
      std::span<Node* const> modifiers = node->modifierNodes();
      if (std::any_of(modifiers.begin(), modifiers.end(), [](Node* m) { return ast::isModifier(m); })) {
        jsErrorAtRange(node->modifiers()->loc, diag::Parameter_modifiers_can_only_be_used_in_TypeScript_files);
      }
      break;
    }
    case Kind::CallExpression:
    case Kind::NewExpression:
    case Kind::ExpressionWithTypeArguments:
    case Kind::JsxSelfClosingElement:
    case Kind::JsxOpeningElement:
    case Kind::TaggedTemplateExpression:
      if (NodeList* list = node->typeArgumentList();
          list != nullptr && std::any_of(list->nodes.begin(), list->nodes.end(), notReparsed)) {
        jsErrorAtRange(list->loc, diag::Type_arguments_can_only_be_used_in_TypeScript_files);
      }
      break;
    default:
      break;
  }
  return node;
}

}  // namespace tspp::parser
