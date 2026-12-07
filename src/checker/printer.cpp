// Port of tsc/internal/checker/printer.go (and Slice 3 formatting until full nodebuilder is ported).

#include <algorithm>
#include <cstdio>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"
#include "jsnum/string.hpp"
#include "modulespecifiers/specifiers.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/util.hpp"

namespace tspp::checker {

namespace {

constexpr int32_t kMaxSerializationLevel = 2;
constexpr size_t kDefaultMaximumTruncationLength = 160;
constexpr size_t kMaxReverseMappedNestingInspectionDepth = 3;
constexpr size_t kNoTruncationMaximumTruncationLength = 1'000'000;

void appendUtf16EscapeSequence(std::string& out, uint32_t charCode) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  out.append("\\u");
  out.push_back(kHex[(charCode >> 12) & 0xF]);
  out.push_back(kHex[(charCode >> 8) & 0xF]);
  out.push_back(kHex[(charCode >> 4) & 0xF]);
  out.push_back(kHex[charCode & 0xF]);
}

// Port of printer.escapeStringWorker, by default with EFNoAsciiEscaping (matching nodebuilder).
void escapeQuotedString(std::string_view s, char quoteChar, std::string& out, bool neverAsciiEscape = true) {
  size_t pos = 0;
  size_t i = 0;
  while (i < s.size()) {
    auto [ch, size] = stringutil::decodeJSStringRune(s.substr(i));
    bool escape = false;
    if ((ch >= 0xD800 && ch <= 0xDFFF) || (ch == gostd::utf8::runeError && size == 1)) {
      escape = true;
    }
    if (ch == static_cast<Rune>(quoteChar)) {
      escape = true;
    }
    switch (ch) {
      case '$':
        if (quoteChar == '`' && i + 1 < s.size() && s[i + 1] == '{') {
          escape = true;
        }
        break;
      case '\\':
      case 0x2028:
      case 0x2029:
      case 0x0085:
      case '\r':
        escape = true;
        break;
      case '\n':
        // Template strings preserve simple LF newlines, still encode CRLF (or CR).
        if (quoteChar != '`') {
          escape = true;
        }
        break;
      default:
        if (ch <= 0x001F || (!neverAsciiEscape && ch > 0x007F)) {
          escape = true;
        }
        break;
    }
    if (escape) {
      if (pos < i) {
        out.append(s.substr(pos, i - pos));
      }
      if (ch == '\r' && quoteChar == '`' && i + 1 < s.size() && s[i + 1] == '\n') {
        // Template strings preserve simple LF newlines, but still must escape CRLF.
        size++;
        out.append("\\r\\n");
      } else if (ch > 0xFFFF) {
        uint32_t cp = static_cast<uint32_t>(ch - 0x10000);
        appendUtf16EscapeSequence(out, ((cp >> 10) & 0x3FF) + 0xD800);
        appendUtf16EscapeSequence(out, (cp & 0x3FF) + 0xDC00);
      } else if (ch >= 0xD800 && ch <= 0xDFFF) {
        appendUtf16EscapeSequence(out, static_cast<uint32_t>(ch));
      } else if (ch == 0) {
        if (i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '9') {
          out.append("\\x00");
        } else {
          out.append("\\0");
        }
      } else {
        switch (ch) {
          case '\t':
            out.append("\\t");
            break;
          case '\v':
            out.append("\\v");
            break;
          case '\f':
            out.append("\\f");
            break;
          case '\b':
            out.append("\\b");
            break;
          case '\r':
            out.append("\\r");
            break;
          case '\n':
            out.append("\\n");
            break;
          case '\\':
            out.append("\\\\");
            break;
          case '"':
            out.append("\\\"");
            break;
          case '\'':
            out.append("\\'");
            break;
          case '`':
            out.append("\\`");
            break;
          case '$':
            out.append("\\$");
            break;
          case 0x2028:
            out.append("\\u2028");
            break;
          case 0x2029:
            out.append("\\u2029");
            break;
          case 0x0085:
            out.append("\\u0085");
            break;
          default:
            appendUtf16EscapeSequence(out, static_cast<uint32_t>(ch));
            break;
        }
      }
      pos = i + static_cast<size_t>(size);
    }
    i += static_cast<size_t>(size);
  }
  if (pos < i) {
    out.append(s.substr(pos, i - pos));
  }
}

void escapeDoubleQuotedString(std::string_view s, std::string& out) { escapeQuotedString(s, '"', out); }

bool isStringNamedDecl(ast::Node* d) {
  ast::Node* name = ast::getNameOfDeclaration(d);
  if (name == nullptr) {
    return false;
  }
  return ast::isStringLiteral(name);
}

bool isSingleQuotedStringNamedDecl(ast::Node* d) {
  ast::Node* name = ast::getNameOfDeclaration(d);
  return name != nullptr && ast::isStringLiteral(name) &&
         core::hasFlag(name->asStringLiteral()->tokenFlags, ast::TokenFlags::SingleQuote);
}

ast::Node* getEffectiveParameterDeclaration(ast::Symbol* parameterSymbol) {
  if (parameterSymbol == nullptr) {
    return nullptr;
  }
  if (parameterSymbol->valueDeclaration() != nullptr &&
      ast::isParameterDeclaration(parameterSymbol->valueDeclaration())) {
    return parameterSymbol->valueDeclaration();
  }
  for (ast::Node* decl : parameterSymbol->declarations()) {
    if (ast::isParameterDeclaration(decl)) {
      return decl;
    }
  }
  return parameterSymbol->valueDeclaration();
}

bool hasNonGlobalAugmentationExternalModuleSymbol(ast::Node* decl) {
  return ast::isSourceFile(decl) || (ast::isAmbientModule(decl) && !ast::isGlobalScopeAugmentation(decl));
}

bool isExternalModuleSymbol(ast::Symbol* sym) {
  if (sym == nullptr) {
    return false;
  }
  for (ast::Node* d : sym->declarations()) {
    if (hasNonGlobalAugmentationExternalModuleSymbol(d)) {
      return true;
    }
  }
  return false;
}

std::string getModuleSpecifierTextNoEnclosing(ast::Symbol* sym) {
  ast::Node* file = ast::getDeclarationOfKind(sym, ast::Kind::SourceFile);
  if (file == nullptr) {
    for (ast::Node* d : sym->declarations()) {
      if (ast::isModuleWithStringLiteralName(d)) {
        return std::string(d->name()->text());
      }
    }
    if (auto ambientName = ast::tryGetAmbientModuleNameFromSymbolName(sym->name()); ambientName.has_value()) {
      return std::string(*ambientName);
    }
  }
  if (auto ambientName = ast::tryGetAmbientModuleNameFromSymbolName(sym->name()); ambientName.has_value()) {
    return std::string(*ambientName);
  }
  if (ast::SourceFile* sf = ast::getSourceFileOfModule(sym); sf != nullptr) {
    return std::string(sf->fileName().asString());
  }
  return std::string(sym->name());
}

std::string quoteDoubleString(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  escapeDoubleQuotedString(s, out);
  out.push_back('"');
  return out;
}

}  // namespace

// Writes a type annotation as tsgo's printer emits a reused existing type node: the node's own spelling (literal
// tokens keep their source text, for example quote style) with the printer's single-line spacing. Node kinds it does
// not handle mark the output unported.
class TypeNodeWriter {
 public:
  // typeFormatter prints a type where the builder serializes a node it cannot reuse.
  TypeNodeWriter(Checker* checker, std::function<std::string(Type*)> typeFormatter)
      : c(checker), formatType(std::move(typeFormatter)) {}
  // Whether an annotation names a type or value through an import alias. tsgo keeps a reused name only when it is
  // accessible where the type is printed; for names reached through an import it printed the type instead (for
  // example `number` for an imported `T` in an arrow function parameter).
  static bool referencesAlias(Checker* c, ast::Node* typeNode) {
    bool found = false;
    std::function<bool(ast::Node*)> visit = [&](ast::Node* node) -> bool {
      ast::Node* name = nullptr;
      ast::SymbolFlags meaning = ast::SymbolFlags::Type;
      if (ast::isTypeReferenceNode(node)) {
        name = node->asTypeReferenceNode()->typeName;
      } else if (ast::isTypeQueryNode(node)) {
        name = node->asTypeQueryNode()->exprName;
        meaning = ast::SymbolFlags::Value;
      }
      if (name != nullptr) {
        while (ast::isQualifiedName(name)) {
          name = name->asQualifiedName()->left;
        }
        if (ast::isIdentifier(name)) {
          ast::Symbol* symbol = c->resolveEntityName(name, meaning | ast::SymbolFlags::Namespace, true /*ignoreErrors*/,
                                                     true /*dontResolveAlias*/, nullptr);
          if (symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
            found = true;
            return true;
          }
        }
      }
      return node->forEachChild(visit);
    };
    visit(typeNode);
    return found;
  }

  std::string write(ast::Node* node) {
    out.clear();
    writeType(node);
    return out;
  }

 private:
  Checker* c;
  std::function<std::string(Type*)> formatType;
  std::string out;

  void unsupported() { c->recordNotPorted("typeToString:reuseExistingTypeNode"); }

  // Go canReuseExistingJSTypeNode: a JSDoc name the checker remaps (`Object`, `promise`) or a reference that relies
  // on implicit type arguments (`Array` in JavaScript) is serialized from its type.
  bool canReuseTypeReference(ast::Node* node) {
    if (c->getIntendedTypeFromJSDocTypeReference(node) != nullptr) {
      return false;
    }
    Type* t = c->getTypeFromTypeNode(node);
    if (!core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
      return true;
    }
    ast::Symbol* symbol = c->symbolNodeLinks_.get(node)->resolvedSymbol;
    if (symbol == nullptr) {
      return true;
    }
    Type* existingTarget = c->getDeclaredTypeOfSymbol(symbol);
    if (existingTarget == nullptr || existingTarget != t->asTypeReference()->target) {
      return true;
    }
    return std::cmp_greater_equal(
        node->typeArguments().size(),
        c->getMinTypeArgumentCount(t->asTypeReference()->target->asInterfaceType()->typeParameters()));
  }

  void writeList(std::span<ast::Node* const> nodes, std::string_view separator,
                 void (TypeNodeWriter::*fn)(ast::Node*)) {
    for (size_t i = 0; i < nodes.size(); ++i) {
      if (i > 0) {
        out.append(separator);
      }
      (this->*fn)(nodes[i]);
    }
  }

  void writeTypeArguments(std::span<ast::Node* const> typeArguments) {
    if (!typeArguments.empty()) {
      out.push_back('<');
      writeList(typeArguments, ", ", &TypeNodeWriter::writeType);
      out.push_back('>');
    }
  }

  void writeEntityName(ast::Node* node) {
    if (ast::isIdentifier(node)) {
      out.append(node->text());
    } else if (ast::isQualifiedName(node)) {
      writeEntityName(node->asQualifiedName()->left);
      out.push_back('.');
      writeEntityName(node->asQualifiedName()->right);
    } else {
      unsupported();
    }
  }

  void writePropertyName(ast::Node* name) {
    switch (name->kind) {
      case ast::Kind::Identifier:
      case ast::Kind::PrivateIdentifier:
        out.append(name->text());
        break;
      case ast::Kind::StringLiteral:
      case ast::Kind::NumericLiteral:
      case ast::Kind::BigIntLiteral:
      case ast::Kind::NoSubstitutionTemplateLiteral:
        out.append(scanner::getTextOfNode(name));
        break;
      default:
        unsupported();
        break;
    }
  }

  void writeTypeParameter(ast::Node* node) {
    auto* tp = node->asTypeParameterDeclaration();
    writeModifiers(node);
    out.append(node->name()->text());
    if (tp->constraint != nullptr) {
      out.append(" extends ");
      writeType(tp->constraint);
    }
    if (tp->defaultType != nullptr) {
      out.append(" = ");
      writeType(tp->defaultType);
    }
  }

  void writeTypeParameters(std::span<ast::Node* const> typeParameters) {
    if (!typeParameters.empty()) {
      out.push_back('<');
      writeList(typeParameters, ", ", &TypeNodeWriter::writeTypeParameter);
      out.push_back('>');
    }
  }

  void writeModifiers(ast::Node* node) {
    for (ast::Node* modifier : node->modifierNodes()) {
      if (ast::isDecorator(modifier)) {
        unsupported();
        continue;
      }
      out.append(scanner::tokenToString(modifier->kind));
      out.push_back(' ');
    }
  }

  void writeParameter(ast::Node* node) {
    auto* p = node->asParameterDeclaration();
    writeModifiers(node);
    if (p->dotDotDotToken != nullptr) {
      out.append("...");
    }
    if (ast::isIdentifier(node->name())) {
      out.append(node->name()->text());
    } else {
      unsupported();
    }
    if (p->questionToken != nullptr) {
      out.push_back('?');
    }
    if (p->type != nullptr) {
      out.append(": ");
      writeType(p->type);
    }
    if (p->initializer != nullptr) {
      unsupported();
    }
  }

  void writeSignatureParts(ast::Node* node, std::string_view returnSeparator) {
    writeTypeParameters(node->typeParameters());
    out.push_back('(');
    writeList(node->parameters(), ", ", &TypeNodeWriter::writeParameter);
    out.push_back(')');
    if (node->type() != nullptr) {
      out.append(returnSeparator);
      writeType(node->type());
    }
  }

  void writeTypeElement(ast::Node* node) {
    switch (node->kind) {
      case ast::Kind::PropertySignature:
        writeModifiers(node);
        writePropertyName(node->name());
        if (node->postfixToken() != nullptr) {
          out.push_back('?');
        }
        if (node->type() != nullptr) {
          out.append(": ");
          writeType(node->type());
        }
        break;
      case ast::Kind::MethodSignature:
        writeModifiers(node);
        writePropertyName(node->name());
        if (node->postfixToken() != nullptr) {
          out.push_back('?');
        }
        writeSignatureParts(node, ": ");
        break;
      case ast::Kind::CallSignature:
        writeSignatureParts(node, ": ");
        break;
      case ast::Kind::ConstructSignature:
        out.append("new ");
        writeSignatureParts(node, ": ");
        break;
      case ast::Kind::IndexSignature:
        writeModifiers(node);
        out.push_back('[');
        writeList(node->parameters(), ", ", &TypeNodeWriter::writeParameter);
        out.push_back(']');
        if (node->type() != nullptr) {
          out.append(": ");
          writeType(node->type());
        }
        break;
      default:
        unsupported();
        break;
    }
    out.push_back(';');
  }

  void writeType(ast::Node* node) {
    switch (node->kind) {
      case ast::Kind::AnyKeyword:
      case ast::Kind::UnknownKeyword:
      case ast::Kind::NumberKeyword:
      case ast::Kind::BigIntKeyword:
      case ast::Kind::ObjectKeyword:
      case ast::Kind::BooleanKeyword:
      case ast::Kind::StringKeyword:
      case ast::Kind::SymbolKeyword:
      case ast::Kind::VoidKeyword:
      case ast::Kind::UndefinedKeyword:
      case ast::Kind::NeverKeyword:
      case ast::Kind::IntrinsicKeyword:
        out.append(scanner::tokenToString(node->kind));
        return;
      case ast::Kind::ThisType:
        out.append("this");
        return;
      case ast::Kind::TypeReference:
        if (!canReuseTypeReference(node)) {
          out.append(formatType(c->getTypeFromTypeNode(node)));
          return;
        }
        writeEntityName(node->asTypeReferenceNode()->typeName);
        writeTypeArguments(node->typeArguments());
        return;
      case ast::Kind::ArrayType:
        writeType(node->asArrayTypeNode()->elementType);
        out.append("[]");
        return;
      case ast::Kind::TupleType:
        out.push_back('[');
        writeList(node->elements(), ", ", &TypeNodeWriter::writeType);
        out.push_back(']');
        return;
      case ast::Kind::NamedTupleMember: {
        auto* m = node->asNamedTupleMember();
        if (m->dotDotDotToken != nullptr) {
          out.append("...");
        }
        out.append(m->name()->text());
        if (m->questionToken != nullptr) {
          out.push_back('?');
        }
        out.append(": ");
        writeType(m->type);
        return;
      }
      case ast::Kind::OptionalType:
        writeType(node->type());
        out.push_back('?');
        return;
      case ast::Kind::RestType:
        out.append("...");
        writeType(node->type());
        return;
      case ast::Kind::UnionType:
        writeList(node->asUnionTypeNode()->types->nodes, " | ", &TypeNodeWriter::writeType);
        return;
      case ast::Kind::IntersectionType:
        writeList(node->asIntersectionTypeNode()->types->nodes, " & ", &TypeNodeWriter::writeType);
        return;
      case ast::Kind::ParenthesizedType:
        out.push_back('(');
        writeType(node->type());
        out.push_back(')');
        return;
      case ast::Kind::LiteralType: {
        ast::Node* literal = node->asLiteralTypeNode()->literal;
        switch (literal->kind) {
          case ast::Kind::NullKeyword:
          case ast::Kind::TrueKeyword:
          case ast::Kind::FalseKeyword:
            out.append(scanner::tokenToString(literal->kind));
            return;
          case ast::Kind::StringLiteral:
          case ast::Kind::NumericLiteral:
          case ast::Kind::BigIntLiteral:
          case ast::Kind::NoSubstitutionTemplateLiteral:
            out.append(scanner::getTextOfNode(literal));
            return;
          case ast::Kind::PrefixUnaryExpression: {
            auto* prefix = literal->asPrefixUnaryExpression();
            out.append(scanner::tokenToString(prefix->operator_));
            out.append(scanner::getTextOfNode(prefix->operand));
            return;
          }
          default:
            unsupported();
            return;
        }
      }
      case ast::Kind::TypeOperator:
        out.append(scanner::tokenToString(node->asTypeOperatorNode()->operator_));
        out.push_back(' ');
        writeType(node->type());
        return;
      case ast::Kind::IndexedAccessType:
        writeType(node->asIndexedAccessTypeNode()->objectType);
        out.push_back('[');
        writeType(node->asIndexedAccessTypeNode()->indexType);
        out.push_back(']');
        return;
      case ast::Kind::TypeQuery:
        out.append("typeof ");
        writeEntityName(node->asTypeQueryNode()->exprName);
        writeTypeArguments(node->typeArguments());
        return;
      case ast::Kind::FunctionType:
        writeSignatureParts(node, " => ");
        return;
      case ast::Kind::ConstructorType:
        if (ast::hasSyntacticModifier(node, ast::ModifierFlags::Abstract)) {
          out.append("abstract ");
        }
        out.append("new ");
        writeSignatureParts(node, " => ");
        return;
      case ast::Kind::TypeLiteral: {
        auto members = node->members();
        if (members.empty()) {
          out.append("{}");
          return;
        }
        out.append("{ ");
        for (ast::Node* member : members) {
          writeTypeElement(member);
          out.push_back(' ');
        }
        out.push_back('}');
        return;
      }
      case ast::Kind::ConditionalType: {
        auto* ct = node->asConditionalTypeNode();
        writeType(ct->checkType);
        out.append(" extends ");
        writeType(ct->extendsType);
        out.append(" ? ");
        writeType(ct->trueType);
        out.append(" : ");
        writeType(ct->falseType);
        return;
      }
      case ast::Kind::InferType:
        out.append("infer ");
        writeTypeParameter(node->asInferTypeNode()->typeParameter);
        return;
      case ast::Kind::TypePredicate: {
        auto* tp = node->asTypePredicateNode();
        if (tp->assertsModifier != nullptr) {
          out.append("asserts ");
        }
        if (ast::isIdentifier(tp->parameterName)) {
          out.append(tp->parameterName->text());
        } else {
          out.append("this");
        }
        if (tp->type != nullptr) {
          out.append(" is ");
          writeType(tp->type);
        }
        return;
      }
      default:
        unsupported();
        return;
    }
  }
};

enum class PrintedKind : uint8_t {
  Atomic,
  Union,
  Intersection,
  Function,
  Constructor,
  TypeOperator,
  Conditional,
};

struct PrintedType {
  std::string text;
  PrintedKind kind = PrintedKind::Atomic;
};

struct TypePrinter {
  Checker* c = nullptr;
  ast::Node* enclosingDeclaration = nullptr;
  TypeFormatFlags flags = TypeFormatFlags::None;
  bool noTruncation = false;
  ankerl::unordered_dense::set<TypeId> visitedTypes;
  std::vector<ast::Symbol*> reverseMappedStack;
  std::span<Type* const> inferTypeParameters;
  ankerl::unordered_dense::map<const ast::Node*, int32_t> nodeDepth;

  std::string formatImportAttributesSuffix(ast::Symbol* sym) {
    Type* attrsType = c->getTypeOfModuleImportAttributes(sym);
    if (attrsType == nullptr || c->isEmptyObjectType(attrsType)) {
      return {};
    }
    auto propsSpan = c->getPropertiesOfType(attrsType);
    std::vector<ast::Symbol*> props(propsSpan.begin(), propsSpan.end());
    std::ranges::sort(props, [](ast::Symbol* a, ast::Symbol* b) { return a->name() < b->name(); });
    std::vector<std::string> entries;
    for (ast::Symbol* prop : props) {
      Type* propType = c->getTypeOfSymbol(prop);
      if (!core::hasFlag(propType->flags, TypeFlags::StringLiteral)) {
        continue;
      }
      std::string_view propName = prop->name();
      std::string key = scanner::isIdentifierText(propName, core::LanguageVariant::Standard)
                            ? std::string(propName)
                            : quoteDoubleString(propName);
      entries.push_back(key + ": " + quoteDoubleString(getStringLiteralValue(propType)));
    }
    if (entries.empty()) {
      return {};
    }
    std::string out = ", { with: { ";
    for (size_t i = 0; i < entries.size(); ++i) {
      if (i > 0) {
        out.append(", ");
      }
      out.append(entries[i]);
    }
    out.append(" } }");
    return out;
  }

  std::string formatSymbolTypeName(ast::Symbol* sym, bool isTypeOf = false) {
    if (sym == nullptr) {
      return "?";
    }
    if (isExternalModuleSymbol(sym)) {
      if (enclosingDeclaration != nullptr) {
        c->recordNotPorted("typeToString.importTypeWithEnclosing");
      }
      std::string spec = quoteDoubleString(getModuleSpecifierTextNoEnclosing(sym));
      return (isTypeOf ? "typeof import(" : "import(") + spec + formatImportAttributesSuffix(sym) + ")";
    }
    if (isReservedMemberName(sym->name()) && !core::hasFlag(sym->flags(), ast::SymbolFlags::Class)) {
      return {};
    }
    if (core::hasFlag(flags, TypeFormatFlags::UseFullyQualifiedType)) {
      std::vector<ast::Symbol*> chain;
      for (ast::Symbol* cur = sym; cur != nullptr; cur = cur->parent()) {
        // A `declare global` block contributes no qualifier: its members are global.
        if (!cur->declarations().empty() &&
            std::ranges::all_of(cur->declarations(), [](ast::Node* d) { return ast::isGlobalScopeAugmentation(d); })) {
          break;
        }
        if (isExternalModuleSymbol(cur)) {
          if (enclosingDeclaration != nullptr) {
            c->recordNotPorted("typeToString.importTypeWithEnclosing");
          }
          std::string prefix = (isTypeOf ? "typeof import(" : "import(") +
                               quoteDoubleString(getModuleSpecifierTextNoEnclosing(cur)) +
                               formatImportAttributesSuffix(cur) + ")";
          ast::Symbol* parent = cur;
          for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            prefix.push_back('.');
            prefix.append(exportedNameInParent(parent, *it));
            parent = *it;
          }
          return prefix;
        }
        chain.push_back(cur);
      }
      std::string out;
      if (isTypeOf) {
        out.append("typeof ");
      }
      for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        if (it != chain.rbegin()) {
          out.push_back('.');
        }
        out.append(c->symbolToString(*it));
      }
      return out;
    }
    std::string base = c->symbolToString(sym);
    return isTypeOf ? ("typeof " + base) : base;
  }

  // Go's node builder names each symbol after the first in an access chain by the name its parent exports it under,
  // e.g. `default` for `export default class X`.
  std::string exportedNameInParent(ast::Symbol* parent, ast::Symbol* symbol) {
    if (ast::SymbolTable* exports = c->getExportsOfSymbol(parent); exports != nullptr) {
      // avoid exhaustive iteration in the common case
      std::string_view name = symbol->name();
      ast::Symbol* res = exports->get(name);
      if (name != ast::internalSymbolNameExportEquals && !isLateBoundName(name) && res != nullptr &&
          c->getSymbolIfSameReference(res, symbol) != nullptr) {
        return std::string(name);
      }
      std::vector<std::pair<ast::Symbol*, std::string_view>> results;
      for (size_t i = 0; i < exports->size(); ++i) {
        ast::Symbol* ex = exports->symbolAt(i);
        std::string_view key = exports->keyAt(i);
        if (c->getSymbolIfSameReference(ex, symbol) != nullptr && !isLateBoundName(key) &&
            key != ast::internalSymbolNameExportEquals &&
            std::ranges::find(results, ex, &std::pair<ast::Symbol*, std::string_view>::first) == results.end()) {
          results.emplace_back(ex, key);
        }
      }
      if (!results.empty()) {
        std::ranges::sort(results,
                          [this](const auto& a, const auto& b) { return c->compareSymbols(a.first, b.first) < 0; });
        return std::string(results[0].second);
      }
    }
    return c->symbolToString(symbol);
  }

  std::string formatPropertyName(ast::Symbol* sym, bool isMethod) {
    if (sym == nullptr) {
      return {};
    }
    if (sym->valueDeclaration() != nullptr) {
      ast::Node* declName = sym->valueDeclaration()->name();
      if (declName != nullptr && ast::isPrivateIdentifier(declName)) {
        return std::string(declName->text());
      }
      if (declName != nullptr && ast::isComputedPropertyName(declName)) {
        c->recordNotPorted("typeToString.computedPropertyName");
      }
    }
    auto decls = sym->declarations();
    bool stringNamed = !decls.empty();
    bool singleQuote = !decls.empty();
    for (ast::Node* d : decls) {
      if (!isStringNamedDecl(d)) {
        stringNamed = false;
      }
      if (!isSingleQuotedStringNamedDecl(d)) {
        singleQuote = false;
      }
    }
    std::string_view name = sym->name();
    if (isLateBoundName(name)) {
      c->recordNotPorted("typeToString.lateBoundPropertyName");
    }
    switch (classifyPropertyName(name, stringNamed, isMethod)) {
      case PropertyNameNodeKind::Identifier:
      case PropertyNameNodeKind::NumericLiteral:
        return std::string(name);
      case PropertyNameNodeKind::StringLiteral: {
        char q = singleQuote ? '\'' : '"';
        std::string out;
        out.reserve(name.size() + 2);
        out.push_back(q);
        escapeQuotedString(name, q, out);
        out.push_back(q);
        return out;
      }
    }
    return std::string(name);
  }

  // Go cloneBindingName: a binding pattern as the single-line printer writes it, without initializers.
  std::optional<std::string> formatBindingName(ast::Node* n) {
    switch (n->kind) {
      case ast::Kind::Identifier:
        return std::string(n->text());
      case ast::Kind::ObjectBindingPattern:
      case ast::Kind::ArrayBindingPattern: {
        bool isObject = n->kind == ast::Kind::ObjectBindingPattern;
        std::span<ast::Node* const> elements = n->elements();
        std::string out = isObject ? (elements.empty() ? "{" : "{ ") : "[";
        for (size_t i = 0; i < elements.size(); ++i) {
          if (i > 0) {
            out.append(", ");
          }
          ast::Node* element = elements[i];
          // A hole in an array pattern is a binding element without a name.
          if (ast::isOmittedExpression(element) || element->name() == nullptr) {
            continue;
          }
          auto* be = element->asBindingElement();
          if (be->dotDotDotToken != nullptr) {
            out.append("...");
          }
          if (ast::Node* propertyName = be->propertyName; propertyName != nullptr) {
            if (ast::isComputedPropertyName(propertyName)) {
              if (!ast::isIdentifier(propertyName->expression()) &&
                  !ast::isStringOrNumericLiteralLike(propertyName->expression())) {
                return std::nullopt;
              }
              out.append("[").append(scanner::getTextOfNode(propertyName->expression())).append("]");
            } else if (ast::isIdentifier(propertyName) || ast::isStringOrNumericLiteralLike(propertyName)) {
              out.append(scanner::getTextOfNode(propertyName));
            } else {
              return std::nullopt;
            }
            out.append(": ");
          }
          std::optional<std::string> inner = formatBindingName(element->name());
          if (!inner.has_value()) {
            return std::nullopt;
          }
          out.append(*inner);
        }
        if (!isObject && !elements.empty() &&
            (ast::isOmittedExpression(elements.back()) || elements.back()->name() == nullptr)) {
          out.append(",");
        }
        out.append(isObject ? (elements.empty() ? "}" : " }") : "]");
        return out;
      }
      default:
        return std::nullopt;
    }
  }

  std::string formatParameter(ast::Symbol* param) {
    ast::Node* paramDecl = getEffectiveParameterDeclaration(param);
    bool isRest = (paramDecl != nullptr && isRestParameter(paramDecl)) ||
                  core::hasFlag(param->checkFlags(), ast::CheckFlags::RestParameter);
    bool isOptional = (paramDecl != nullptr && c->isOptionalParameter(paramDecl)) ||
                      core::hasFlag(param->checkFlags(), ast::CheckFlags::OptionalParameter);
    std::string name;
    if (paramDecl != nullptr && paramDecl->name() != nullptr) {
      ast::Node* n = paramDecl->name();
      if (ast::isIdentifier(n)) {
        name = std::string(n->text());
      } else if (ast::isQualifiedName(n)) {
        name = std::string(n->asQualifiedName()->right->text());
      } else if (std::optional<std::string> pattern = formatBindingName(n); pattern.has_value()) {
        name = std::move(*pattern);
      } else {
        c->recordNotPorted("signatureToString.bindingPatternParam");
        name = std::string(param->name());
      }
    } else {
      name = std::string(param->name());
    }
    Type* paramType = c->getTypeOfSymbol(param);
    if (paramDecl != nullptr && ast::isParameterDeclaration(paramDecl) && c->strictNullChecks_ && !isOptional &&
        paramDecl->initializer() != nullptr) {
      bool declaredHasUndefined = false;
      if (paramDecl->type() != nullptr) {
        Type* ann = c->getTypeFromTypeNode(paramDecl->type());
        declaredHasUndefined = c->isErrorType(ann) || c->containsUndefinedType(ann);
      }
      if (!declaredHasUndefined) {
        paramType = c->getOptionalType(paramType, false /*isProperty*/);
      }
    }
    std::string out;
    if (isRest) {
      out.append("...");
    }
    out.append(name);
    if (isOptional) {
      out.push_back('?');
    }
    out.append(": ");
    if (paramDecl != nullptr && isReusableAnnotation(paramDecl->type(), paramDecl->parent, c->getTypeOfSymbol(param))) {
      // tsgo's node builder reuses a function expression's parameter type annotation as written.
      out.append(TypeNodeWriter(c, formatTypeText()).write(paramDecl->type()));
      return out;
    }
    out.append(formatType(paramType, false /*inTypeAlias*/).text);
    return out;
  }

  // Whether tsgo's node builder reuses the type annotation of an arrow function's or function expression's parameter
  // or return type: the annotation exists and still describes the (uninstantiated) type being printed.
  bool isReusableAnnotation(ast::Node* typeNode, ast::Node* function, Type* t) {
    if (typeNode == nullptr || function == nullptr ||
        !(ast::isArrowFunction(function) || ast::isFunctionExpression(function))) {
      return false;
    }
    Type* annotated = c->getTypeFromTypeNode(typeNode);
    return (t == annotated || (c->strictNullChecks_ && t == c->getOptionalType(annotated, false /*isProperty*/))) &&
           !TypeNodeWriter::referencesAlias(c, typeNode);
  }

  static bool typeNodeTextContainsQuote(ast::Node* typeNode) {
    ast::SourceFile* file = ast::getSourceFileOfNode(typeNode);
    return file != nullptr && typeNode->pos() >= 0 &&
           file->text
                   .substr(static_cast<size_t>(typeNode->pos()), static_cast<size_t>(typeNode->end() - typeNode->pos()))
                   .find('\'') != std::string_view::npos;
  }

  // Go typeParameterToDeclaration: modifiers, the name, the constraint, and the default.
  std::string formatTypeParameterDeclaration(Type* typeParameter) {
    std::string out;
    ast::ModifierFlags modifiers = c->getTypeParameterModifiers(typeParameter);
    if (core::hasFlag(modifiers, ast::ModifierFlags::Const)) {
      out.append("const ");
    }
    if (core::hasFlag(modifiers, ast::ModifierFlags::In)) {
      out.append("in ");
    }
    if (core::hasFlag(modifiers, ast::ModifierFlags::Out)) {
      out.append("out ");
    }
    out.append(typeParameter->symbol != nullptr ? std::string(typeParameter->symbol->name()) : "?");
    if (Type* constraint = c->getConstraintOfTypeParameter(typeParameter); constraint != nullptr) {
      out.append(" extends ");
      // Go typeToTypeNodeHelperWithPossibleReusableTypeNode: the constraint is reused as written when it still
      // describes the constraint type.
      if (ast::Node* constraintNode = c->getConstraintDeclaration(typeParameter);
          constraintNode != nullptr && c->getTypeFromTypeNode(constraintNode) == constraint) {
        if (typeNodeTextContainsQuote(constraintNode)) {
          c->recordNotPorted("typeToString:reuseExistingTypeNode");
        }
        out.append(TypeNodeWriter(c, formatTypeText()).write(constraintNode));
      } else {
        out.append(formatType(constraint, false /*inTypeAlias*/).text);
      }
    }
    if (Type* defaultType = c->getDefaultFromTypeParameter(typeParameter); defaultType != nullptr) {
      out.append(" = ");
      out.append(formatType(defaultType, false /*inTypeAlias*/).text);
    }
    return out;
  }

  std::string formatSignature(Signature* sig, bool arrowStyle, bool isConstructor, std::string_view methodName = {},
                              bool isOptionalMethod = false) {
    // Go serializeReturnTypeForSignature reuses a predicate annotation only through the pseudochecker, which needs an
    // enclosing declaration; without one, the predicate is written from the signature.
    TypePredicate* predicate = c->getTypePredicateOfSignature(sig);
    if (predicate != nullptr && enclosingDeclaration != nullptr) {
      c->recordNotPorted("signatureToString.typePredicate");
    }
    std::string out;
    if (!methodName.empty()) {
      out.append(methodName);
      if (isOptionalMethod) {
        out.push_back('?');
      }
    } else if (isConstructor) {
      if (arrowStyle && core::hasFlag(sig->flags, SignatureFlags::Abstract)) {
        out.append("abstract ");
      }
      out.append("new ");
    }
    if (!sig->typeParameters().empty()) {
      out.push_back('<');
      bool firstTypeParameter = true;
      for (Type* typeParameter : sig->typeParameters()) {
        if (!firstTypeParameter) {
          out.append(", ");
        }
        firstTypeParameter = false;
        out.append(formatTypeParameterDeclaration(typeParameter));
      }
      out.push_back('>');
    }
    out.push_back('(');
    bool first = true;
    if (!core::hasFlag(flags, TypeFormatFlags::OmitThisParameter) && sig->thisParameter() != nullptr) {
      out.append("this: ");
      out.append(formatType(c->getTypeOfSymbol(sig->thisParameter()), false /*inTypeAlias*/).text);
      first = false;
    }
    for (ast::Symbol* param : c->getExpandedParameters(sig)) {
      if (!first) {
        out.append(", ");
      }
      first = false;
      out.append(formatParameter(param));
    }
    out.push_back(')');
    out.append(arrowStyle ? " => " : ": ");
    if (predicate != nullptr) {
      out.append(formatTypePredicate(predicate));
      return out;
    }
    Type* returnType = c->getReturnTypeOfSignature(sig);
    if (sig->declaration != nullptr && isReusableAnnotation(sig->declaration->type(), sig->declaration, returnType)) {
      out.append(TypeNodeWriter(c, formatTypeText()).write(sig->declaration->type()));
      return out;
    }
    out.append(formatType(returnType, false /*inTypeAlias*/).text);
    return out;
  }

  // Go typePredicateToTypePredicateNodeHelper, as printed.
  std::string formatTypePredicate(TypePredicate* predicate) {
    std::string out;
    if (predicate->kind == TypePredicateKind::AssertsThis || predicate->kind == TypePredicateKind::AssertsIdentifier) {
      out.append("asserts ");
    }
    if (predicate->kind == TypePredicateKind::Identifier || predicate->kind == TypePredicateKind::AssertsIdentifier) {
      out.append(predicate->parameterName);
    } else {
      out.append("this");
    }
    if (predicate->t != nullptr) {
      out.append(" is ");
      out.append(formatType(predicate->t, false /*inTypeAlias*/).text);
    }
    return out;
  }

  // Go shouldUsePlaceholderForProperty.
  bool shouldUsePlaceholderForProperty(ast::Symbol* propertySymbol) {
    // Use placeholders for reverse mapped types we've either
    // (1) already descended into, or
    // (2) are nested reverse mappings within a mapping over a non-anonymous type, or
    // (3) are deeply nested properties that originate from the same mapped type.
    if (!core::hasFlag(propertySymbol->checkFlags(), ast::CheckFlags::ReverseMapped)) {
      return false;
    }
    // (1)
    if (std::ranges::find(reverseMappedStack, propertySymbol) != reverseMappedStack.end()) {
      return true;
    }
    // (2)
    if (!reverseMappedStack.empty()) {
      ast::Symbol* last = reverseMappedStack.back();
      if (ReverseMappedSymbolLinks* links = c->reverseMappedSymbolLinks_.tryGet(last); links != nullptr) {
        Type* propertyType = links->propertyType;
        if (propertyType != nullptr && !core::hasFlag(propertyType->objectFlags, ObjectFlags::Anonymous)) {
          return true;
        }
      }
    }
    // (3) - we only inspect the last kMaxReverseMappedNestingInspectionDepth elements of the
    // stack for approximate matches to catch tight infinite loops
    if (reverseMappedStack.size() < kMaxReverseMappedNestingInspectionDepth) {
      return false;
    }
    ReverseMappedSymbolLinks* propertyLinks = c->reverseMappedSymbolLinks_.tryGet(propertySymbol);
    if (propertyLinks == nullptr) {
      return false;
    }
    Type* propMappedType = propertyLinks->mappedType;
    if (propMappedType == nullptr || propMappedType->symbol == nullptr) {
      return false;
    }
    for (size_t i = 0; i < reverseMappedStack.size(); ++i) {
      if (i > kMaxReverseMappedNestingInspectionDepth) {
        break;
      }
      ast::Symbol* prop = reverseMappedStack[reverseMappedStack.size() - 1 - i];
      if (ReverseMappedSymbolLinks* links = c->reverseMappedSymbolLinks_.tryGet(prop); links != nullptr) {
        Type* mappedType = links->mappedType;
        if (mappedType != nullptr && mappedType->symbol == propMappedType->symbol) {
          return true;
        }
      }
    }
    return false;
  }

  void appendPropertyElements(ast::Symbol* prop, std::vector<std::string>& elements) {
    if (core::hasFlag(prop->flags(), ast::SymbolFlags::Accessor)) {
      c->recordNotPorted("typeToString.accessor");
    }
    bool propertyIsReverseMapped = core::hasFlag(prop->checkFlags(), ast::CheckFlags::ReverseMapped);
    bool usePlaceholder = shouldUsePlaceholderForProperty(prop);
    Type* propType = usePlaceholder ? c->anyType_ : c->getNonMissingTypeOfSymbol(prop);
    if (!usePlaceholder && c->isErrorType(propType) && prop->declarations().size() > 1) {
      // Go serializeTypeForDeclaration treats an error type as equivalent to the pseudo type of the property's first
      // declaration and prints that instead; tspp has no pseudochecker.
      c->recordNotPorted("typeToString:pseudoTypeOfDeclaration");
    }
    bool isOptional = core::hasFlag(prop->flags(), ast::SymbolFlags::Optional);
    bool isMethod = core::hasFlag(prop->flags(), ast::SymbolFlags::Method);
    std::string propName = formatPropertyName(prop, isMethod);

    if (core::hasFlag(prop->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::Method) &&
        c->getPropertiesOfObjectType(propType).empty() && !c->isReadonlySymbol(prop)) {
      Type* nonUndef = c->filterType(propType, [](Type* t) { return !core::hasFlag(t->flags, TypeFlags::Undefined); });
      auto sigs = c->getSignaturesOfType(nonUndef, SignatureKind::Call);
      for (Signature* s : sigs) {
        elements.push_back(formatSignature(s, false /*arrowStyle*/, false /*isConstructor*/, propName, isOptional) +
                           ";");
      }
      if (!sigs.empty() || !isOptional) {
        return;
      }
    }

    std::string elem;
    if (c->isReadonlySymbol(prop)) {
      elem.append("readonly ");
    }
    elem.append(propName);
    if (isOptional) {
      elem.push_back('?');
    }
    elem.append(": ");
    if (usePlaceholder) {
      elem.append(noTruncation ? "any" : "...");
    } else {
      if (propertyIsReverseMapped) {
        reverseMappedStack.push_back(prop);
      }
      elem.append(formatType(propType, false /*inTypeAlias*/).text);
      if (propertyIsReverseMapped) {
        reverseMappedStack.pop_back();
      }
    }
    elem.push_back(';');
    elements.push_back(std::move(elem));
  }

  ast::Symbol* getTypeAliasForTypeLiteral(Type* t) {
    if (t->symbol != nullptr && core::hasFlag(t->symbol->flags(), ast::SymbolFlags::TypeLiteral) &&
        !t->symbol->declarations().empty()) {
      ast::Node* node = ast::walkUpParenthesizedTypes(t->symbol->declarations()[0]->parent);
      if (node != nullptr && ast::isTypeAliasDeclaration(node)) {
        return c->getSymbolOfDeclaration(node);
      }
    }
    return nullptr;
  }

  // Go shouldWriteTypeOfFunctionSymbol for a type that uses itself recursively: the symbol to write as `typeof`, or
  // null when the type must be printed structurally.
  ast::Symbol* typeOfFunctionSymbol(ast::Symbol* sym) const {
    if (sym == nullptr) {
      return nullptr;
    }
    // `typeof C.name` can only be written when the member name is a valid identifier
    bool isStaticMethodSymbol =
        core::hasFlag(sym->flags(), ast::SymbolFlags::Method) &&
        scanner::isIdentifierText(sym->name(), core::LanguageVariant::Standard) &&
        std::ranges::any_of(sym->declarations(), [this](ast::Node* declaration) {
          return ast::isStatic(declaration) && !c->isLateBindableIndexSignature(ast::getNameOfDeclaration(declaration));
        });
    bool isNonLocalFunctionSymbol = false;
    bool isFunctionExpressionSymbol = false;
    if (core::hasFlag(sym->flags(), ast::SymbolFlags::Function)) {
      if (sym->parent() != nullptr) {
        isNonLocalFunctionSymbol = true;
      } else {
        for (ast::Node* declaration : sym->declarations()) {
          if (declaration->parent->kind == ast::Kind::SourceFile ||
              declaration->parent->kind == ast::Kind::ModuleBlock) {
            isNonLocalFunctionSymbol = true;
            break;
          }
          if (ast::isFunctionExpressionOrArrowFunction(declaration) &&
              ast::isVariableDeclaration(declaration->parent) &&
              ast::isVariableDeclarationList(declaration->parent->parent) &&
              ast::isVariableStatement(declaration->parent->parent->parent) &&
              declaration->parent->parent->parent->parent != nullptr &&
              (declaration->parent->parent->parent->parent->kind == ast::Kind::SourceFile ||
               declaration->parent->parent->parent->parent->kind == ast::Kind::ModuleBlock)) {
            isNonLocalFunctionSymbol = true;
            isFunctionExpressionSymbol = true;
            break;
          }
        }
      }
    }
    if (!isStaticMethodSymbol && !isNonLocalFunctionSymbol) {
      return nullptr;
    }
    if (isFunctionExpressionSymbol && sym->valueDeclaration() != nullptr &&
        sym->valueDeclaration()->parent != nullptr && sym->valueDeclaration()->parent != enclosingDeclaration) {
      sym = c->getMergedSymbol(ast::nodeSymbol(sym->valueDeclaration()->parent));
    }
    return sym;
  }

  // Go createMappedTypeNodeFromType as typeToString emits it (single line, without
  // GenerateNamesForShadowedTypeParams).
  // Go conditionalTypeToTypeNode as typeToString emits it (without GenerateNamesForShadowedTypeParams).
  PrintedType formatConditionalType(Type* ty) {
    ConditionalType* t = ty->asConditionalType();
    if (visitedTypes.contains(ty->id)) {
      return {noTruncation ? "any" : "...", PrintedKind::Atomic};
    }
    visitedTypes.insert(ty->id);
    PrintedType checkType = formatType(t->checkType, false /*inTypeAlias*/);
    std::span<Type* const> saveInferTypeParameters = inferTypeParameters;
    inferTypeParameters = t->root->inferTypeParameters;
    PrintedType extendsType = formatType(t->extendsType, false /*inTypeAlias*/);
    inferTypeParameters = saveInferTypeParameters;
    PrintedType trueType = formatType(c->getTrueTypeFromConditionalType(ty), false /*inTypeAlias*/);
    PrintedType falseType = formatType(c->getFalseTypeFromConditionalType(ty), false /*inTypeAlias*/);
    visitedTypes.erase(ty->id);
    // The check type prints at Union precedence; in the `extends` clause a conditional type is parenthesized.
    bool wrapCheck = checkType.kind == PrintedKind::Conditional || checkType.kind == PrintedKind::Function ||
                     checkType.kind == PrintedKind::Constructor;
    bool wrapExtends = extendsType.kind == PrintedKind::Conditional;
    std::string text = wrapCheck ? "(" + checkType.text + ")" : checkType.text;
    text.append(" extends ");
    text.append(wrapExtends ? "(" + extendsType.text + ")" : extendsType.text);
    text.append(" ? ");
    text.append(trueType.text);
    text.append(" : ");
    text.append(falseType.text);
    return {std::move(text), PrintedKind::Conditional};
  }

  PrintedType formatMappedType(Type* ty) {
    ast::MappedTypeNode* declaration = ty->asMappedType()->declaration->asMappedTypeNode();
    auto modifierToken = [](ast::Node* token, std::string_view text) -> std::string {
      if (token == nullptr) {
        return "";
      }
      if (token->kind == ast::Kind::PlusToken) {
        return "+" + std::string(text);
      }
      if (token->kind == ast::Kind::MinusToken) {
        return "-" + std::string(text);
      }
      return std::string(text);
    };
    std::string constraint;
    if (c->isMappedTypeWithKeyofConstraintDeclaration(ty)) {
      PrintedType target = formatType(c->getModifiersTypeFromMappedType(ty), false /*inTypeAlias*/);
      bool wrap = target.kind == PrintedKind::Union || target.kind == PrintedKind::Intersection ||
                  target.kind == PrintedKind::Function || target.kind == PrintedKind::Constructor ||
                  target.kind == PrintedKind::Conditional;
      constraint = "keyof " + (wrap ? "(" + target.text + ")" : target.text);
    } else {
      constraint = formatType(c->getConstraintTypeFromMappedType(ty), false /*inTypeAlias*/).text;
    }
    Type* typeParameter = c->getTypeParameterFromMappedType(ty);
    std::string text = "{ ";
    if (declaration->readonlyToken != nullptr) {
      text.append(modifierToken(declaration->readonlyToken, "readonly"));
      text.push_back(' ');
    }
    text.push_back('[');
    text.append(typeParameter->symbol->name());
    text.append(" in ");
    text.append(constraint);
    if (declaration->nameType != nullptr) {
      text.append(" as ");
      text.append(formatType(c->getNameTypeFromMappedType(ty), false /*inTypeAlias*/).text);
    }
    text.push_back(']');
    text.append(modifierToken(declaration->questionToken, "?"));
    text.append(": ");
    Type* templateType =
        c->removeMissingType(c->getTemplateTypeFromMappedType(ty),
                             core::hasFlag(getMappedTypeModifiers(ty), MappedTypeModifiers::IncludeOptional));
    text.append(formatType(templateType, false /*inTypeAlias*/).text);
    text.append("; }");
    return {std::move(text), PrintedKind::Atomic};
  }

  PrintedType formatAnonymousObject(Type* ty) {
    if (core::hasFlag(ty->objectFlags, ObjectFlags::InstantiationExpressionType)) {
      // Go reuses the instantiation expression's `typeof f<T>` node when it still describes the type.
      c->recordNotPorted("typeToString.instantiationExpression");
    }
    // Go shouldEmitTypeOfSymbol (non-function case): the static side of a class without a base type variable, an
    // enum, or a namespace prints as `typeof Name`. typeToString never sets WriteClassExpressionAsTypeLiteral.
    if (ty->symbol != nullptr &&
        ((core::hasFlag(ty->symbol->flags(), ast::SymbolFlags::Class) &&
          c->getBaseTypeVariableOfClass(ty->symbol) == nullptr) ||
         core::hasFlag(ty->symbol->flags(), ast::SymbolFlags::Enum | ast::SymbolFlags::ValueModule))) {
      return {formatSymbolTypeName(ty->symbol, true /*isTypeOf*/), PrintedKind::Atomic};
    }
    if (ty->symbol != nullptr && visitedTypes.contains(ty->id)) {
      if (ast::Symbol* typeOfSymbol = typeOfFunctionSymbol(ty->symbol); typeOfSymbol != nullptr) {
        return {"typeof " + c->symbolToString(typeOfSymbol), PrintedKind::Atomic};
      }
      if (ast::Symbol* aliasSym = getTypeAliasForTypeLiteral(ty); aliasSym != nullptr) {
        return {formatSymbolTypeName(aliasSym), PrintedKind::Atomic};
      }
      return {noTruncation ? "any" : "...", PrintedKind::Atomic};
    }

    bool inserted = false;
    if (ty->symbol != nullptr) {
      inserted = visitedTypes.insert(ty->id).second;
    }
    auto cleanup = [&]() {
      if (inserted) {
        visitedTypes.erase(ty->id);
      }
    };

    if (c->isGenericMappedType(ty) ||
        (core::hasFlag(ty->objectFlags, ObjectFlags::Mapped) && ty->asMappedType()->containsError)) {
      PrintedType mapped = formatMappedType(ty);
      cleanup();
      return mapped;
    }
    StructuredType* resolved = c->resolveStructuredTypeMembers(ty);
    auto callSigs = resolved->callSignatures();
    auto ctorSigs = resolved->constructSignatures();
    auto indexInfos = resolved->getIndexInfos();
    auto props = c->getPropertiesOfObjectType(ty);

    if (props.empty() && indexInfos.empty()) {
      if (callSigs.empty() && ctorSigs.empty()) {
        cleanup();
        return {"{}", PrintedKind::Atomic};
      }
      if (callSigs.size() == 1 && ctorSigs.empty()) {
        std::string s = formatSignature(callSigs[0], true /*arrowStyle*/, false /*isConstructor*/);
        cleanup();
        return {std::move(s), PrintedKind::Function};
      }
      if (ctorSigs.size() == 1 && callSigs.empty()) {
        std::string s = formatSignature(ctorSigs[0], true /*arrowStyle*/, true /*isConstructor*/);
        cleanup();
        return {std::move(s), PrintedKind::Constructor};
      }
    }

    for (Signature* s : ctorSigs) {
      if (core::hasFlag(s->flags, SignatureFlags::Abstract)) {
        c->recordNotPorted("typeToString.abstractConstructSignature");
      }
    }

    std::vector<std::string> elements;
    for (Signature* s : callSigs) {
      elements.push_back(formatSignature(s, false /*arrowStyle*/, false /*isConstructor*/) + ";");
    }
    for (Signature* s : ctorSigs) {
      if (!core::hasFlag(s->flags, SignatureFlags::Abstract)) {
        elements.push_back(formatSignature(s, false /*arrowStyle*/, true /*isConstructor*/) + ";");
      }
    }
    for (IndexInfo* info : indexInfos) {
      std::string elem;
      if (info->isReadonly) {
        elem.append("readonly ");
      }
      elem.push_back('[');
      elem.append(getNameFromIndexInfo(info));
      elem.append(": ");
      elem.append(formatType(info->keyType, false /*inTypeAlias*/).text);
      elem.append("]: ");
      elem.append(formatType(info->valueType, false /*inTypeAlias*/).text);
      elem.push_back(';');
      elements.push_back(std::move(elem));
    }
    for (ast::Symbol* prop : props) {
      appendPropertyElements(prop, elements);
    }

    cleanup();

    if (elements.empty()) {
      return {"{}", PrintedKind::Atomic};
    }
    std::string out = "{ ";
    for (size_t i = 0; i < elements.size(); ++i) {
      if (i > 0) {
        out.push_back(' ');
      }
      out.append(elements[i]);
    }
    out.append(" }");
    if (!noTruncation && out.size() > kDefaultMaximumTruncationLength && elements.size() > 1) {
      c->recordNotPorted("typeToString.objectTruncation");
    }
    return {std::move(out), PrintedKind::Atomic};
  }

  // Go visitAndTransformType bounds nesting through a deferred type reference's node or a conditional type's root
  // node: past depth 10 the type prints as an elided placeholder.
  // The name of a printed type that Go would build as a type reference node with an identifier name, or empty.
  static std::string_view identifierTypeReferenceName(const PrintedType& printed) {
    if (printed.kind != PrintedKind::Atomic) {
      return {};
    }
    std::string_view text = printed.text;
    size_t lt = text.find('<');
    if (lt != std::string_view::npos && !text.ends_with('>')) {
      return {};
    }
    std::string_view name = text.substr(0, lt);
    static constexpr std::string_view keywords[] = {"any",    "unknown", "string", "number",    "bigint", "boolean",
                                                    "symbol", "object",  "void",   "undefined", "null",   "never",
                                                    "this",   "true",    "false",  "intrinsic"};
    if (!scanner::isIdentifierText(name, core::LanguageVariant::Standard) ||
        std::ranges::find(keywords, name) != std::end(keywords)) {
      return {};
    }
    return name;
  }

  static bool typesAreSameReference(Type* a, Type* b) {
    return a == b || (a->symbol != nullptr && a->symbol == b->symbol) || (a->alias != nullptr && a->alias == b->alias);
  }

  // Go mapToTypeNodes: prints each type, then reprints with fully qualified names every group of identifier type
  // references that share a name but refer to different types (so `[Foo, Foo]` becomes `[A.Foo, B.Foo]`).
  std::vector<PrintedType> formatTypeList(std::span<Type* const> list) {
    std::vector<PrintedType> result;
    result.reserve(list.size());
    for (Type* t : list) {
      result.push_back(formatType(t, false /*inTypeAlias*/));
    }
    if (core::hasFlag(flags, TypeFormatFlags::UseFullyQualifiedType)) {
      return result;
    }
    std::vector<std::pair<std::string, std::vector<size_t>>> seenNames;
    for (size_t i = 0; i < result.size(); ++i) {
      std::string_view name = identifierTypeReferenceName(result[i]);
      if (name.empty()) {
        continue;
      }
      auto it = std::ranges::find(seenNames, name, [](const auto& entry) { return std::string_view(entry.first); });
      if (it == seenNames.end()) {
        seenNames.emplace_back(std::string(name), std::vector<size_t>{i});
      } else {
        it->second.push_back(i);
      }
    }
    TypeFormatFlags savedFlags = flags;
    flags = flags | TypeFormatFlags::UseFullyQualifiedType;
    for (const auto& [name, indices] : seenNames) {
      bool homogeneous =
          std::ranges::all_of(indices, [&](size_t i) { return typesAreSameReference(list[indices[0]], list[i]); });
      if (!homogeneous) {
        for (size_t i : indices) {
          result[i] = formatType(list[i], false /*inTypeAlias*/);
        }
      }
    }
    flags = savedFlags;
    return result;
  }

  std::function<std::string(Type*)> formatTypeText() {
    return [this](Type* t) { return formatType(t, false /*inTypeAlias*/).text; };
  }

  PrintedType formatType(Type* ty, bool inTypeAlias) {
    const ast::Node* identity = nullptr;
    if (ty != nullptr && core::hasFlag(ty->objectFlags, ObjectFlags::Reference) &&
        ty->asTypeReference()->node != nullptr) {
      identity = ty->asTypeReference()->node;
    } else if (ty != nullptr && core::hasFlag(ty->flags, TypeFlags::Conditional)) {
      identity = ty->asConditionalType()->root->node;
    }
    if (identity == nullptr) {
      return formatTypeWorker(ty, inTypeAlias);
    }
    int32_t& depth = nodeDepth[identity];
    if (depth > 10) {
      return {noTruncation ? "any" : "...", PrintedKind::Atomic};
    }
    int32_t saved = depth;
    depth = saved + 1;
    PrintedType result = formatTypeWorker(ty, inTypeAlias);
    nodeDepth[identity] = saved;
    return result;
  }

  PrintedType formatTypeWorker(Type* ty, bool inTypeAlias) {
    if (ty == nullptr) {
      return {"any", PrintedKind::Atomic};
    }
    ty = getNonDistributedTypeParameter(ty);
    if (!core::hasFlag(flags, TypeFormatFlags::NoTypeReduction)) {
      ty = c->getReducedType(ty);
    }
    if (core::hasFlag(ty->flags, TypeFlags::Any)) {
      if (ty->alias != nullptr) {
        if (!ty->alias->typeArguments.empty()) {
          c->recordNotPorted("typeToString.genericAlias");
        }
        ast::Symbol* sym = ty->alias->symbol;
        if (core::hasFlag(sym->checkFlags(), ast::CheckFlags::Unresolved)) {
          // An unresolved name is in no symbol table, so Go's symbol chain is its whole chain of unresolved parents.
          std::string text(sym->name());
          for (ast::Symbol* parent = sym->parent(); parent != nullptr; parent = parent->parent()) {
            text = std::string(parent->name()) + "." + text;
          }
          return {std::move(text), PrintedKind::Atomic};
        }
        return {formatSymbolTypeName(sym), PrintedKind::Atomic};
      }
      if (ty == c->unresolvedType_) {
        // tsgo reaches an unresolved type through a type annotation, which its node builder reuses as written (for
        // example `T` from a static member); no reference baseline prints the placeholder itself.
        c->recordNotPorted("typeToString:reuseExistingTypeNode");
        return {"/*unresolved*/ any", PrintedKind::Atomic};
      }
      return {ty == c->intrinsicMarkerType_ ? "intrinsic" : "any", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::Unknown)) {
      return {"unknown", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::String)) {
      return {"string", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::Number)) {
      return {"number", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::BigInt)) {
      return {"bigint", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::Boolean) && ty->alias == nullptr) {
      return {"boolean", PrintedKind::Atomic};
    }
    bool expandingEnum = false;
    if (core::hasFlag(ty->flags, TypeFlags::EnumLike)) {
      if (ty->symbol != nullptr && core::hasFlag(ty->symbol->flags(), ast::SymbolFlags::EnumMember)) {
        ast::Symbol* parentSymbol = c->getParentOfSymbol(ty->symbol);
        std::string parentName = formatSymbolTypeName(parentSymbol);
        if (c->getDeclaredTypeOfSymbol(parentSymbol) == ty) {
          return {std::move(parentName), PrintedKind::Atomic};
        }
        std::string_view memberName = ast::symbolName(ty->symbol);
        if (scanner::isIdentifierText(memberName, core::LanguageVariant::Standard)) {
          return {parentName + "." + std::string(memberName), PrintedKind::Atomic};
        }
        if (parentName.starts_with("import(")) {
          return {"typeof " + parentName + "[" + quoteDoubleString(memberName) + "]", PrintedKind::Atomic};
        }
        return {"(typeof " + parentName + ")[" + quoteDoubleString(memberName) + "]", PrintedKind::Atomic};
      }
      if (!core::hasFlag(ty->flags, TypeFlags::Union) || !inTypeAlias) {
        return {formatSymbolTypeName(ty->symbol), PrintedKind::Atomic};
      }
      expandingEnum = true;
    }
    if (core::hasFlag(ty->flags, TypeFlags::StringLiteral)) {
      std::string out;
      std::string_view val = getStringLiteralValue(ty);
      out.reserve(val.size() + 2);
      out.push_back('"');
      escapeDoubleQuotedString(val, out);
      out.push_back('"');
      return {std::move(out), PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::NumberLiteral)) {
      return {getNumberLiteralValue(ty).toString(), PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::BigIntLiteral)) {
      return {getBigIntLiteralValue(ty).toPseudoBigInt().toString() + "n", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::BooleanLiteral)) {
      return {getBooleanLiteralValue(ty) ? "true" : "false", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::UniqueESSymbol)) {
      // A unique symbol the caller does not allow is written as a query of its value, when accessible. The
      // inaccessible case reports through the symbol tracker, which typeToString does not have.
      if (!core::hasFlag(flags, TypeFormatFlags::AllowUniqueESSymbolType) &&
          c->isValueSymbolAccessible(ty->symbol, enclosingDeclaration)) {
        // A member of an interface or type literal is named through a variable of that type (`Symbol.iterator`),
        // which needs the builder's accessible-chain lookup.
        ast::Symbol* parent = ty->symbol->parent();
        if (parent != nullptr &&
            core::hasFlag(parent->flags(), ast::SymbolFlags::Interface | ast::SymbolFlags::TypeLiteral)) {
          c->recordNotPorted("typeToString.uniqueSymbol");
        }
        return {formatSymbolTypeName(ty->symbol, true /*isTypeOf*/), PrintedKind::Atomic};
      }
      return {"unique symbol", PrintedKind::TypeOperator};
    }
    if (core::hasFlag(ty->flags, TypeFlags::Void)) {
      return {"void", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::Undefined)) {
      return {"undefined", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::Null)) {
      return {"null", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::Never)) {
      return {"never", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::ESSymbol)) {
      return {"symbol", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::NonPrimitive)) {
      return {"object", PrintedKind::Atomic};
    }
    if (isThisTypeParameter(ty)) {
      return {"this", PrintedKind::Atomic};
    }
    // Go: UseAliasDefinedOutsideCurrentScope, or the alias is accessible from the enclosing declaration (always, when
    // there is none).
    bool aliasUsable = false;
    if (!inTypeAlias && ty->alias != nullptr) {
      aliasUsable =
          core::hasFlag(flags, TypeFormatFlags::UseAliasDefinedOutsideCurrentScope) || enclosingDeclaration == nullptr;
      if (!aliasUsable) {
        c->recordNotPorted("typeToString:isTypeSymbolAccessible");
      }
    }
    if (aliasUsable) {
      ast::Symbol* sym = ty->alias->symbol;
      if (isReservedMemberName(sym->name()) && !core::hasFlag(sym->flags(), ast::SymbolFlags::Class)) {
        c->recordNotPorted("typeToString.reservedAliasName");
      }
      std::string text = formatSymbolTypeName(sym);
      if (!ty->alias->typeArguments.empty()) {
        if (ty->alias->typeArguments.size() == 1 && c->globalArrayType_ != nullptr &&
            sym == c->globalArrayType_->symbol) {
          c->recordNotPorted("typeToString.arrayAlias");
        }
        text.push_back('<');
        std::vector<PrintedType> args = formatTypeList(ty->alias->typeArguments);
        for (size_t k = 0; k < args.size(); ++k) {
          if (k > 0) {
            text.append(", ");
          }
          text.append(args[k].text);
        }
        text.push_back('>');
      }
      return {std::move(text), PrintedKind::Atomic};
    }

    if (core::hasFlag(ty->objectFlags, ObjectFlags::Reference)) {
      if (ty->target() == c->globalArrayType_ || ty->target() == c->globalReadonlyArrayType_) {
        auto args = c->getTypeArguments(ty);
        Type* elem = !args.empty() ? args[0] : c->anyType_;
        if (core::hasFlag(flags, TypeFormatFlags::WriteArrayAsGenericType)) {
          std::string name = ty->target() == c->globalArrayType_ ? "Array" : "ReadonlyArray";
          return {name + "<" + formatType(elem, false).text + ">", PrintedKind::Atomic};
        }
        PrintedType elemStr = formatType(elem, false);
        bool wrap = elemStr.kind != PrintedKind::Atomic;
        std::string arr = wrap ? "(" + elemStr.text + ")[]" : elemStr.text + "[]";
        if (ty->target() == c->globalArrayType_) {
          return {std::move(arr), PrintedKind::Atomic};
        }
        return {"readonly " + arr, PrintedKind::TypeOperator};
      }
      if (isTupleType(ty)) {
        // Go arrayOrTupleTypeToNode.
        TupleType* target = ty->target()->asTupleType();
        auto typeArguments = c->getTypeArguments(ty);
        size_t arity = static_cast<size_t>(c->getTypeReferenceArity(ty));
        std::string text = "[";
        std::vector<Type*> elementTypes;
        for (size_t k = 0; k < arity && k < typeArguments.size(); ++k) {
          elementTypes.push_back(c->removeMissingType(
              typeArguments[k], core::hasFlag(target->elementInfos[k].flags, ElementFlags::Optional)));
        }
        std::vector<PrintedType> elements = formatTypeList(elementTypes);
        for (size_t k = 0; k < arity && k < typeArguments.size(); ++k) {
          ElementFlags elementFlags = target->elementInfos[k].flags;
          PrintedType element = std::move(elements[k]);
          if (core::hasFlag(elementFlags, ElementFlags::Rest) ||
              (target->elementInfos[k].labeledDeclaration == nullptr &&
               core::hasFlag(elementFlags, ElementFlags::Optional))) {
            // Array element types and optional types are postfix operands.
            if (element.kind != PrintedKind::Atomic) {
              element.text = "(" + element.text + ")";
            }
            if (core::hasFlag(elementFlags, ElementFlags::Rest)) {
              element.text += "[]";
            }
          }
          if (k > 0) {
            text.append(", ");
          }
          if (ast::Node* labeled = target->elementInfos[k].labeledDeclaration; labeled != nullptr) {
            if (core::hasFlag(elementFlags, ElementFlags::Variable)) {
              text.append("...");
            }
            text.append(c->getTupleElementLabel(target->elementInfos[k], nullptr, static_cast<int32_t>(k)));
            if (core::hasFlag(elementFlags, ElementFlags::Optional)) {
              text.push_back('?');
            }
            text.append(": ");
            text.append(element.text);
          } else if (core::hasFlag(elementFlags, ElementFlags::Variable)) {
            text.append("...");
            text.append(element.text);
          } else if (core::hasFlag(elementFlags, ElementFlags::Optional)) {
            text.append(element.text);
            text.push_back('?');
          } else {
            text.append(element.text);
          }
        }
        text.push_back(']');
        if (target->readonly) {
          return {"readonly " + text, PrintedKind::TypeOperator};
        }
        return {std::move(text), PrintedKind::Atomic};
      }
      // Go typeReferenceToTypeNode. A reference's `this` type argument is never printed.
      if (ty->symbol != nullptr) {
        InterfaceType* target = ty->target()->asInterfaceType();
        auto typeArguments = c->getTypeArguments(ty);
        auto outerTypeParameters = target->outerTypeParameters();
        size_t i = 0;
        if (!outerTypeParameters.empty()) {
          // Groups of outer type arguments print only when they differ from the outer type parameters.
          size_t n = std::min(outerTypeParameters.size(), typeArguments.size());
          if (!std::ranges::equal(outerTypeParameters.subspan(0, n), typeArguments.subspan(0, n))) {
            c->recordNotPorted("typeToString.outerTypeArguments");
          }
          i = outerTypeParameters.size();
        }
        std::string text = formatSymbolTypeName(ty->symbol);
        if (!typeArguments.empty()) {
          auto typeParams = target->typeParameters();
          size_t typeParameterCount = std::min(typeParams.size(), typeArguments.size());
          // Maybe we should do this for more types, but for now we only elide type arguments that are identical to
          // their associated type parameters' defaults for `Iterable`, `IterableIterator`, `AsyncIterable`, and
          // `AsyncIterableIterator` to provide backwards-compatible .d.ts emit due to each now having three type
          // parameters instead of only one.
          if (c->isReferenceToType(ty, c->getGlobalTypeCached("Iterable", 3, false /*reportErrors*/)) ||
              c->isReferenceToType(ty, c->getGlobalTypeCached("IterableIterator", 3, false /*reportErrors*/)) ||
              c->isReferenceToType(ty, c->getGlobalTypeCached("AsyncIterable", 3, false /*reportErrors*/)) ||
              c->isReferenceToType(ty, c->getGlobalTypeCached("AsyncIterableIterator", 3, false /*reportErrors*/))) {
            ast::Node* refNode = ty->asTypeReference()->node;
            if (refNode == nullptr || !ast::isTypeReferenceNode(refNode) ||
                refNode->typeArguments().size() < typeParameterCount) {
              while (typeParameterCount > 0) {
                Type* typeArgument = typeArguments[typeParameterCount - 1];
                Type* defaultType = c->getDefaultFromTypeParameter(typeParams[typeParameterCount - 1]);
                if (defaultType == nullptr || !c->isTypeIdenticalTo(typeArgument, defaultType)) {
                  break;
                }
                --typeParameterCount;
              }
            }
          }
          if (i < typeParameterCount) {
            text.push_back('<');
            std::vector<PrintedType> args = formatTypeList(typeArguments.subspan(i, typeParameterCount - i));
            for (size_t k = 0; k < args.size(); ++k) {
              if (k > 0) {
                text.append(", ");
              }
              text.append(args[k].text);
            }
            text.push_back('>');
          }
        }
        return {std::move(text), PrintedKind::Atomic};
      }
    }

    if (core::hasFlag(ty->flags, TypeFlags::TypeParameter) &&
        std::ranges::find(inferTypeParameters, ty) != inferTypeParameters.end()) {
      std::string text = "infer " + std::string(ty->symbol->name());
      if (Type* constraint = c->getConstraintOfTypeParameter(ty); constraint != nullptr) {
        // If the infer type has a constraint that is not the same as the constraint
        // we would have normally inferred based on b, we emit the constraint
        // using `infer T extends ?`. We omit inferred constraints from type references
        // as they may be elided.
        Type* inferredConstraint = c->getInferredTypeParameterConstraint(ty, true /*omitTypeReferences*/);
        if (!(inferredConstraint != nullptr && c->isTypeIdenticalTo(constraint, inferredConstraint))) {
          PrintedType constraintText = formatType(constraint, false /*inTypeAlias*/);
          bool wrap = constraintText.kind == PrintedKind::Conditional;
          text.append(" extends ");
          text.append(wrap ? "(" + constraintText.text + ")" : constraintText.text);
          return {std::move(text), PrintedKind::Function};
        }
      }
      return {std::move(text), PrintedKind::TypeOperator};
    }
    if (core::hasFlag(ty->flags, TypeFlags::TypeParameter) ||
        core::hasFlag(ty->objectFlags, ObjectFlags::ClassOrInterface)) {
      if (core::hasFlag(ty->objectFlags, ObjectFlags::ClassOrInterface) &&
          !ty->asInterfaceType()->typeParameters().empty()) {
        c->recordNotPorted("typeToString.genericInterface");
      }
      // Ignore constraint/default when creating a usage (as opposed to declaration) of a type parameter.
      if (ty->symbol != nullptr) {
        if (core::hasFlag(ty->flags, TypeFlags::TypeParameter)) {
          return {std::string(ty->symbol->name()), PrintedKind::Atomic};
        }
        return {formatSymbolTypeName(ty->symbol), PrintedKind::Atomic};
      }
      if ((ty == c->markerSuperTypeForCheck_ || ty == c->markerSubTypeForCheck_) &&
          c->varianceTypeParameter_ != nullptr && c->varianceTypeParameter_->symbol != nullptr) {
        return {std::string(ty == c->markerSubTypeForCheck_ ? "sub-" : "super-") +
                    std::string(ast::symbolName(c->varianceTypeParameter_->symbol)),
                PrintedKind::Atomic};
      }
      return {"?", PrintedKind::Atomic};
    }

    if (core::hasFlag(ty->flags, TypeFlags::Union) && ty->asUnionType()->origin != nullptr) {
      ty = ty->asUnionType()->origin;
    }
    if (core::hasFlag(ty->flags, TypeFlags::Union)) {
      std::vector<Type*> formatted = c->formatUnionTypes(ty->types(), expandingEnum);
      if (formatted.size() == 1) {
        return formatType(formatted[0], false /*inTypeAlias*/);
      }
      std::string out;
      std::vector<PrintedType> members = formatTypeList(formatted);
      for (size_t i = 0; i < formatted.size(); ++i) {
        if (i > 0) {
          out.append(" | ");
        }
        PrintedType& member = members[i];
        // Go emitUnionTypeConstituent: constituents print at TypeOperator precedence.
        if (member.kind == PrintedKind::Function || member.kind == PrintedKind::Constructor ||
            member.kind == PrintedKind::Union || member.kind == PrintedKind::Intersection ||
            member.kind == PrintedKind::Conditional) {
          out.push_back('(');
          out.append(member.text);
          out.push_back(')');
        } else {
          out.append(member.text);
        }
      }
      if (!noTruncation && out.size() > kDefaultMaximumTruncationLength && formatted.size() > 2) {
        c->recordNotPorted("typeToString.unionTruncation");
      }
      return {std::move(out), PrintedKind::Union};
    }
    if (core::hasFlag(ty->flags, TypeFlags::Intersection)) {
      auto members = ty->types();
      if (members.size() == 1) {
        return formatType(members[0], false /*inTypeAlias*/);
      }
      std::string out;
      std::vector<PrintedType> printedMembers = formatTypeList(members);
      for (size_t i = 0; i < members.size(); ++i) {
        if (i > 0) {
          out.append(" & ");
        }
        PrintedType& member = printedMembers[i];
        // Go emitIntersectionTypeConstituent: constituents print at TypeOperator precedence.
        if (member.kind == PrintedKind::Union || member.kind == PrintedKind::Intersection ||
            member.kind == PrintedKind::Function || member.kind == PrintedKind::Constructor ||
            member.kind == PrintedKind::Conditional) {
          out.push_back('(');
          out.append(member.text);
          out.push_back(')');
        } else {
          out.append(member.text);
        }
      }
      return {std::move(out), PrintedKind::Intersection};
    }

    if (core::hasFlag(ty->flags, TypeFlags::Index)) {
      PrintedType operand = formatType(ty->asIndexType()->target, false /*inTypeAlias*/);
      bool wrap = operand.kind == PrintedKind::Union || operand.kind == PrintedKind::Intersection ||
                  operand.kind == PrintedKind::Function || operand.kind == PrintedKind::Constructor ||
                  operand.kind == PrintedKind::Conditional;
      return {"keyof " + (wrap ? "(" + operand.text + ")" : operand.text), PrintedKind::TypeOperator};
    }
    if (core::hasFlag(ty->flags, TypeFlags::TemplateLiteral)) {
      // Go builds template head, middle, and tail nodes with no raw text, so the emitter escapes each text for a
      // template literal.
      TemplateLiteralType* tl = ty->asTemplateLiteralType();
      std::string out = "`";
      escapeQuotedString(tl->texts[0], '`', out);
      for (size_t i = 0; i < tl->types.size(); ++i) {
        out.append("${");
        out.append(formatType(tl->types[i], false /*inTypeAlias*/).text);
        out.push_back('}');
        escapeQuotedString(tl->texts[i + 1], '`', out);
      }
      out.push_back('`');
      return {std::move(out), PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::StringMapping)) {
      PrintedType target = formatType(ty->asStringMappingType()->target, false /*inTypeAlias*/);
      return {formatSymbolTypeName(ty->symbol) + "<" + target.text + ">", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::IndexedAccess)) {
      PrintedType objectType = formatType(ty->asIndexedAccessType()->objectType, false /*inTypeAlias*/);
      PrintedType indexType = formatType(ty->asIndexedAccessType()->indexType, false /*inTypeAlias*/);
      bool wrap = objectType.kind != PrintedKind::Atomic;
      return {(wrap ? "(" + objectType.text + ")" : objectType.text) + "[" + indexType.text + "]", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->flags, TypeFlags::Conditional)) {
      return formatConditionalType(ty);
    }
    if (core::hasFlag(ty->flags, TypeFlags::Substitution)) {
      PrintedType base = formatType(ty->asSubstitutionType()->baseType, false /*inTypeAlias*/);
      if (!c->isNoInferType(ty)) {
        return base;
      }
      if (ast::Symbol* noInferSymbol = c->getGlobalTypeAliasSymbol("NoInfer", 1, false); noInferSymbol != nullptr) {
        return {formatSymbolTypeName(noInferSymbol) + "<" + base.text + ">", PrintedKind::Atomic};
      }
      return base;
    }
    if (ty == c->emptyObjectType_ || ty == c->emptyTypeLiteralType_ || ty == c->unknownEmptyObjectType_) {
      return {"{}", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->objectFlags, ObjectFlags::Anonymous | ObjectFlags::Mapped)) {
      return formatAnonymousObject(ty);
    }

    c->recordNotPorted("typeToString");
    return {ty->symbol != nullptr ? std::string(ty->symbol->name()) : "?", PrintedKind::Atomic};
  }
};

// Go getExpandedParameters with skipUnionExpanding: a rest parameter of a tuple type prints as one parameter per
// tuple element.
std::vector<ast::Symbol*> Checker::getExpandedParameters(Signature* sig) {
  std::vector<ast::Symbol*> result(sig->parameters.begin(), sig->parameters.end());
  if (!signatureHasRestParameter(sig)) {
    return result;
  }
  size_t restIndex = sig->parameters.size() - 1;
  ast::Symbol* restSymbol = sig->parameters[restIndex];
  Type* restType = getTypeOfSymbol(restSymbol);
  if (!isTupleType(restType)) {
    return result;
  }
  std::span<TupleElementInfo const> elementInfos = restType->target()->asTupleType()->elementInfos;
  std::vector<std::string> names;
  names.reserve(elementInfos.size());
  for (size_t i = 0; i < elementInfos.size(); ++i) {
    names.push_back(getTupleElementLabel(elementInfos[i], restSymbol, static_cast<int32_t>(i)));
  }
  if (!names.empty()) {
    std::vector<size_t> duplicates;
    ankerl::unordered_dense::set<std::string> uniqueNames;
    for (size_t i = 0; i < names.size(); ++i) {
      if (!uniqueNames.insert(names[i]).second) {
        duplicates.push_back(i);
      }
    }
    ankerl::unordered_dense::map<std::string, int> counters;
    for (size_t i : duplicates) {
      auto it = counters.find(names[i]);
      int counter = it == counters.end() ? 1 : it->second;
      std::string name;
      for (;;) {
        name = names[i] + "_" + std::to_string(counter);
        if (uniqueNames.contains(name)) {
          counter++;
          continue;
        }
        uniqueNames.insert(name);
        break;
      }
      names[i] = name;
      counters[names[i]] = counter + 1;
    }
  }
  std::span<Type* const> elementTypes = getTypeArguments(restType);
  result.resize(restIndex);
  for (size_t i = 0; i < elementTypes.size(); ++i) {
    ElementFlags flags = elementInfos[i].flags;
    ast::CheckFlags checkFlags = ast::CheckFlags::None;
    if (core::hasFlag(flags, ElementFlags::Variable)) {
      checkFlags = ast::CheckFlags::RestParameter;
    } else if (core::hasFlag(flags, ElementFlags::Optional)) {
      checkFlags = ast::CheckFlags::OptionalParameter;
    }
    ast::Symbol* symbol = newSymbolEx(ast::SymbolFlags::FunctionScopedVariable, names[i], checkFlags);
    valueSymbolLinks_.get(symbol)->resolvedType =
        core::hasFlag(flags, ElementFlags::Rest) ? createArrayType(elementTypes[i]) : elementTypes[i];
    result.push_back(symbol);
  }
  return result;
}

std::string Checker::typeToString(Type* t, ast::Node* enclosingDeclaration) {
  return typeToStringEx(t, enclosingDeclaration,
                        TypeFormatFlags::AllowUniqueESSymbolType | TypeFormatFlags::UseAliasDefinedOutsideCurrentScope);
}

std::string Checker::typeToStringEx(Type* t, ast::Node* enclosingDeclaration, TypeFormatFlags flags) {
  if (serializationLevel_ >= kMaxSerializationLevel) {
    return "?";
  }
  bool noTruncation =
      compilerOptions_.noErrorTruncation == core::Tristate::True || core::hasFlag(flags, TypeFormatFlags::NoTruncation);
  ++serializationLevel_;

  TypePrinter printer{this, enclosingDeclaration, flags, noTruncation, {}, {}, {}, {}};
  std::string result = printer.formatType(t, core::hasFlag(flags, TypeFormatFlags::InTypeAlias)).text;

  --serializationLevel_;

  size_t maxLength = noTruncation ? kNoTruncationMaximumTruncationLength * 2 : kDefaultMaximumTruncationLength * 2;
  if (maxLength > 0 && !result.empty() && result.size() >= maxLength) {
    return result.substr(0, maxLength - 3) + "...";
  }
  return result;
}

std::string Checker::signatureToString(Signature* s) {
  if (s == nullptr) {
    return {};
  }
  if (serializationLevel_ >= kMaxSerializationLevel) {
    return "?";
  }
  bool noTruncation = compilerOptions_.noErrorTruncation == core::Tristate::True;
  ++serializationLevel_;
  TypePrinter printer{this, nullptr /*enclosingDeclaration*/, TypeFormatFlags::None, noTruncation, {}, {}, {}, {}};
  bool isConstructor = core::hasFlag(s->flags, SignatureFlags::Construct);
  std::string result = printer.formatSignature(s, false /*arrowStyle*/, isConstructor);
  --serializationLevel_;
  return result;
}

std::string Checker::typePredicateToString(TypePredicate* typePredicate) {
  if (serializationLevel_ >= kMaxSerializationLevel) {
    return "?";
  }
  bool noTruncation = compilerOptions_.noErrorTruncation == core::Tristate::True;
  ++serializationLevel_;
  TypePrinter printer{this,
                      nullptr /*enclosingDeclaration*/,
                      TypeFormatFlags::UseAliasDefinedOutsideCurrentScope,
                      noTruncation,
                      {},
                      {},
                      {},
                      {}};
  std::string result = printer.formatTypePredicate(typePredicate);
  --serializationLevel_;
  return result;
}

std::string Checker::symbolToString(ast::Symbol* symbol) {
  return symbolToStringWithLocation(symbol, nullptr /*enclosingDeclaration*/);
}

std::string Checker::symbolToStringWithLocation(ast::Symbol* symbol, ast::Node* enclosingDeclaration) {
  if (symbol == nullptr) {
    return {};
  }
  // Go createExpressionFromSymbolChain writes a module specifier only for a name written with quotes, so the
  // CommonJS `module.exports` property, declared by its file, keeps its name.
  if ((isExternalModuleSymbol(symbol) && (symbol->name().starts_with('"') || symbol->name().starts_with('\''))) ||
      ast::isAmbientModuleSymbolName(symbol->name())) {
    return quoteDoubleString(getSpecifierForModuleSymbol(symbol, enclosingDeclaration).specifier.asString());
  }
  if (symbol->name() == ast::internalSymbolNameDefault && symbol->declarations().empty()) {
    return "default";
  }
  for (ast::Node* decl : symbol->declarations()) {
    if (ast::Node* name = ast::getNameOfDeclaration(decl); name != nullptr) {
      if (ast::isComputedPropertyName(name) && !core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Late)) {
        if (ValueSymbolLinks* links = valueSymbolLinks_.tryGet(symbol);
            links != nullptr && links->getNameType() != nullptr &&
            core::hasFlag(links->getNameType()->flags, TypeFlags::StringOrNumberLiteral)) {
          if (std::string result = getNameOfSymbolFromNameType(symbol); !result.empty()) {
            return result;
          }
        }
      }
      return scanner::declarationNameToString(name);
    }
  }
  if (!symbol->declarations().empty()) {
    ast::Node* decl = symbol->declarations()[0];
    if (decl->parent != nullptr && ast::isVariableDeclaration(decl->parent)) {
      return scanner::declarationNameToString(decl->parent->asVariableDeclaration()->name());
    }
    if (ast::isClassExpression(decl)) {
      return "(Anonymous class)";
    }
    if (ast::isFunctionExpression(decl) || ast::isArrowFunction(decl)) {
      return "(Anonymous function)";
    }
  }
  if (std::string name = getNameOfSymbolFromNameType(symbol); !name.empty()) {
    return name;
  }
  return std::string(symbol->name());
}

namespace {

// Go's printer, for the names symbolToStringEx builds: entity names and the property and element accesses of
// symbolToExpression, written on one line. Returns false for a node kind it does not write.
bool writeSymbolName(ast::Node* node, bool neverAsciiEscape, std::string& out) {
  switch (node->kind) {
    case ast::Kind::Identifier:
    case ast::Kind::PrivateIdentifier:
      out.append(node->text());
      return true;
    case ast::Kind::QualifiedName:
      if (!writeSymbolName(node->asQualifiedName()->left, neverAsciiEscape, out)) {
        return false;
      }
      out.push_back('.');
      return writeSymbolName(node->asQualifiedName()->right, neverAsciiEscape, out);
    case ast::Kind::PropertyAccessExpression:
      if (!writeSymbolName(node->expression(), neverAsciiEscape, out)) {
        return false;
      }
      out.append(node->questionDotToken() != nullptr ? "?." : ".");
      return writeSymbolName(node->name(), neverAsciiEscape, out);
    case ast::Kind::ElementAccessExpression:
      if (!writeSymbolName(node->expression(), neverAsciiEscape, out)) {
        return false;
      }
      out.append(node->questionDotToken() != nullptr ? "?.[" : "[");
      if (!writeSymbolName(node->asElementAccessExpression()->argumentExpression, neverAsciiEscape, out)) {
        return false;
      }
      out.push_back(']');
      return true;
    case ast::Kind::ComputedPropertyName:
      out.push_back('[');
      if (!writeSymbolName(node->expression(), neverAsciiEscape, out)) {
        return false;
      }
      out.push_back(']');
      return true;
    case ast::Kind::StringLiteral: {
      char quote = core::hasFlag(node->asStringLiteral()->tokenFlags, ast::TokenFlags::SingleQuote) ? '\'' : '"';
      out.push_back(quote);
      escapeQuotedString(node->text(), quote, out, neverAsciiEscape);
      out.push_back(quote);
      return true;
    }
    case ast::Kind::NumericLiteral:
      out.append(node->text());
      return true;
    default:
      return false;
  }
}

}  // namespace

std::string Checker::symbolToStringEx(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning,
                                      SymbolFormatFlags flags) {
  nodebuilder::Flags nodeFlags = nodebuilder::Flags::IgnoreErrors;
  nodebuilder::InternalFlags internalNodeFlags = nodebuilder::InternalFlags::None;
  if (core::hasFlag(flags, SymbolFormatFlags::UseOnlyExternalAliasing)) {
    nodeFlags |= nodebuilder::Flags::UseOnlyExternalAliasing;
  }
  if (core::hasFlag(flags, SymbolFormatFlags::WriteTypeParametersOrArguments)) {
    // The builder writes type arguments on identifiers through the emit context, which this printer does not read.
    recordNotPorted("symbolToStringEx:typeArguments");
    nodeFlags |= nodebuilder::Flags::WriteTypeParametersInQualifiedName;
  }
  if (core::hasFlag(flags, SymbolFormatFlags::UseAliasDefinedOutsideCurrentScope)) {
    nodeFlags |= nodebuilder::Flags::UseAliasDefinedOutsideCurrentScope;
  }
  if (core::hasFlag(flags, SymbolFormatFlags::DoNotIncludeSymbolChain)) {
    internalNodeFlags |= nodebuilder::InternalFlags::DoNotIncludeSymbolChain;
  }
  if (core::hasFlag(flags, SymbolFormatFlags::WriteComputedProps)) {
    internalNodeFlags |= nodebuilder::InternalFlags::WriteComputedProps;
  }
  NodeBuilder& nodeBuilder = getNodeBuilder();
  // add neverAsciiEscape for GH#39027
  bool neverAsciiEscape = enclosingDeclaration != nullptr && enclosingDeclaration->kind == ast::Kind::SourceFile;
  ast::Node* entity =
      core::hasFlag(flags, SymbolFormatFlags::AllowAnyNodeKind)
          ? nodeBuilder.symbolToNode(symbol, meaning, enclosingDeclaration, nodeFlags, internalNodeFlags, nullptr)
          : nodeBuilder.symbolToEntityName(symbol, meaning, enclosingDeclaration, nodeFlags, internalNodeFlags,
                                           nullptr);
  std::string result;
  if (entity != nullptr && !writeSymbolName(entity, neverAsciiEscape, result)) {
    recordNotPorted("symbolToStringEx:nodeKind");
  }
  return result;
}

Checker::ModuleSpecifierResult Checker::getSpecifierForModuleSymbol(ast::Symbol* symbol,
                                                                    ast::Node* enclosingDeclaration,
                                                                    core::ModuleKind overrideImportMode) {
  ast::Node* original = nullptr;
  if (enclosingDeclaration) {
    switch (enclosingDeclaration->kind) {
      case ast::Kind::VariableDeclaration:
      case ast::Kind::BindingElement: {
        auto* call = ast::findAncestor(enclosingDeclaration->initializer(), [](ast::Node* n) {
          return ast::isRequireCall(n, true) || ast::isImportCall(n);
        });
        if (call && !call->arguments().empty()) original = call->arguments()[0];
        break;
      }
      case ast::Kind::ImportDeclaration:
      case ast::Kind::ExportDeclaration:
        original = enclosingDeclaration->moduleSpecifier();
        break;
      case ast::Kind::ImportEqualsDeclaration:
      case ast::Kind::ImportClause:
      case ast::Kind::NamespaceExport:
      case ast::Kind::NamespaceImport:
      case ast::Kind::ExportSpecifier:
      case ast::Kind::ImportSpecifier:
        original = getModuleSpecifierForImportOrExport(enclosingDeclaration);
        break;
      case ast::Kind::ImportType:
        if (ast::isLiteralImportTypeNode(enclosingDeclaration))
          original = enclosingDeclaration->asImportTypeNode()->argument->asLiteralTypeNode()->literal;
        break;
      default:
        break;
    }
  }
  if (original && !ast::isStringLiteral(original)) original = nullptr;
  auto* originalAttributes = original ? getImportAttributesTypeForModuleSpecifier(original) : nullptr;
  auto resultForSymbol = [&](ModuleSpecifierResult result) {
    if (originalAttributes) {
      auto* resolved = resolveExternalModule(enclosingDeclaration, result.specifier.asString(), nullptr, nullptr, false,
                                             originalAttributes);
      if (resolved && getMergedSymbol(resolved) == getMergedSymbol(symbol))
        result.importAttributesType = originalAttributes;
    }
    return result;
  };
  ast::Node* fileNode = ast::getDeclarationOfKind(symbol, ast::Kind::SourceFile);
  if (fileNode == nullptr) {
    for (ast::Node* d : symbol->declarations()) {
      ast::Node* containerNode = ast::findAncestor(d, [](ast::Node* n) {
        return (ast::isSourceFile(n) && ast::isExternalOrCommonJSModule(n->asSourceFile())) || ast::isAmbientModule(n);
      });
      ast::Symbol* fileSym = containerNode != nullptr ? getSymbolOfDeclaration(containerNode) : nullptr;
      if (fileSym != nullptr && fileSym->exports() != nullptr) {
        ast::Symbol* exported = ast::symbolTableGet(fileSym->exports(), ast::internalSymbolNameExportEquals);
        if (exported != nullptr && getSymbolIfSameReference(exported, symbol) != nullptr) {
          fileNode = ast::getDeclarationOfKind(fileSym, ast::Kind::SourceFile);
          break;
        }
      }
    }
  }
  if (!fileNode) {
    for (auto* d : symbol->declarations()) {
      if (ast::isModuleWithStringLiteralName(d))
        return resultForSymbol({tspath::ModuleSpecifier(d->name()->text()), getTypeOfModuleImportAttributes(symbol)});
    }
    if (auto ambient = ast::tryGetAmbientModuleNameFromSymbolName(symbol->name()))
      return {tspath::ModuleSpecifier(*ambient)};
  }
  auto* contextFile = enclosingDeclaration ? ast::getSourceFileOfNode(enclosingDeclaration) : nullptr;
  if (!contextFile) return {tspath::ModuleSpecifier(getModuleSpecifierTextNoEnclosing(symbol))};
  auto mode = overrideImportMode;
  if (mode == core::resolutionModeNone)
    mode = original ? program_.getModeForUsageLocation(contextFile, original)
                    : program_.getDefaultResolutionModeForFile(contextFile);
  module::ModeAwareCacheKey key{contextFile->parseOptions.pathKey.asString(), mode};
  if (auto found = specifierCache_.find(symbol); found != specifierCache_.end()) {
    if (auto it = found->second.find(key); it != found->second.end()) return resultForSymbol(it->second);
  }
  modulespecifiers::UserPreferences prefs{modulespecifiers::ImportModuleSpecifierPreference::ProjectRelative};
  if (mode == core::resolutionModeESM)
    prefs.importModuleSpecifierEnding = modulespecifiers::ImportModuleSpecifierEndingPreference::Js;
  auto names = modulespecifiers::getModuleSpecifiers(
      symbol,
      {[this](ast::Node* n) { return getTargetOfAliasLikeExpression(n); },
       [this](ast::Symbol* s) { return resolveAlias(s); }},
      compilerOptions_, contextFile, program_.moduleSpecifierGenerationHost(), prefs, {overrideImportMode});
  TSPP_ASSERT(!names.specifiers.empty(), "expected module specifier");
  ModuleSpecifierResult result{
      names.specifiers.front(),
      names.ambientModuleSymbol ? getTypeOfModuleImportAttributes(names.ambientModuleSymbol) : nullptr};
  specifierCache_[symbol][key] = result;
  return resultForSymbol(result);
}

// Go getNameOfSymbolFromNameType: a property named by a literal or unique symbol type, as written.
std::string Checker::getNameOfSymbolFromNameType(ast::Symbol* symbol) {
  ValueSymbolLinks* links = valueSymbolLinks_.tryGet(symbol);
  if (links == nullptr || links->getNameType() == nullptr) {
    return {};
  }
  Type* nameType = links->getNameType();
  if (core::hasFlag(nameType->flags, TypeFlags::StringOrNumberLiteral)) {
    const LiteralValue& value = nameType->asLiteralType()->value;
    std::string name;
    evaluator::Value asValue;
    if (const auto* str = std::get_if<std::string_view>(&value)) {
      name = std::string(*str);
      asValue = name;
    } else if (const auto* num = std::get_if<jsnum::Number>(&value)) {
      name = num->toString();
      asValue = *num;
    }
    if (!scanner::isIdentifierText(name, core::LanguageVariant::Standard) && !jsnum::isNumericLiteralName(name)) {
      return valueToString(asValue);
    }
    if (jsnum::isNumericLiteralName(name) && name.starts_with("-")) {
      return "[" + name + "]";
    }
    return name;
  }
  if (core::hasFlag(nameType->flags, TypeFlags::UniqueESSymbol)) {
    return "[" + symbolToStringWithLocation(nameType->symbol, nullptr) + "]";
  }
  return {};
}

std::string Checker::valueToString(const evaluator::Value& value) {
  if (const auto* s = std::get_if<std::string>(&value)) {
    return quoteDoubleString(*s);
  }
  if (const auto* n = std::get_if<jsnum::Number>(&value)) {
    return n->toString();
  }
  if (const auto* b = std::get_if<bool>(&value)) {
    return *b ? "true" : "false";
  }
  if (const auto* bi = std::get_if<jsnum::PseudoBigInt>(&value)) {
    return bi->toString() + "n";
  }
  core::fatal("unhandled value type in valueToString");
}

std::vector<Type*> Checker::formatUnionTypes(std::span<Type* const> types, bool expandingEnum) {
  std::vector<Type*> result;
  result.reserve(types.size());
  TypeFlags flags = TypeFlags::None;
  for (size_t i = 0; i < types.size(); ++i) {
    Type* t = types[i];
    flags |= t->flags;
    if (!core::hasFlag(t->flags, TypeFlags::Nullable)) {
      if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral) ||
          (!expandingEnum && core::hasFlag(t->flags, TypeFlags::EnumLike))) {
        Type* baseType =
            core::hasFlag(t->flags, TypeFlags::BooleanLiteral) ? booleanType_ : getBaseTypeOfEnumLikeType(t);
        if (core::hasFlag(baseType->flags, TypeFlags::Union)) {
          auto baseTypes = baseType->types();
          size_t count = baseTypes.size();
          if (i + count <= types.size() &&
              getRegularTypeOfLiteralType(types[i + count - 1]) == getRegularTypeOfLiteralType(baseTypes[count - 1])) {
            result.push_back(baseType);
            i += count - 1;
            continue;
          }
        }
      }
      result.push_back(t);
    }
  }
  if (core::hasFlag(flags, TypeFlags::Null)) {
    result.push_back(nullType_);
  }
  if (core::hasFlag(flags, TypeFlags::Undefined)) {
    result.push_back(undefinedType_);
  }
  return result;
}

}  // namespace tspp::checker
