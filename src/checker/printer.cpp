// Port of tsc/internal/checker/printer.go (and Slice 3 formatting until full nodebuilder is ported).

#include <cstdio>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/util.hpp"

namespace tspp::checker {

namespace {

constexpr int32_t kMaxSerializationLevel = 2;
constexpr size_t kDefaultMaximumTruncationLength = 160;
constexpr size_t kNoTruncationMaximumTruncationLength = 1'000'000;

void appendUtf16EscapeSequence(std::string& out, uint32_t charCode) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  out.append("\\u");
  out.push_back(kHex[(charCode >> 12) & 0xF]);
  out.push_back(kHex[(charCode >> 8) & 0xF]);
  out.push_back(kHex[(charCode >> 4) & 0xF]);
  out.push_back(kHex[charCode & 0xF]);
}

// Port of printer.escapeStringWorker with EFNoAsciiEscaping (matching nodebuilder).
void escapeQuotedString(std::string_view s, char quoteChar, std::string& out) {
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
      case '\\':
      case 0x2028:
      case 0x2029:
      case 0x0085:
      case '\r':
      case '\n':
        escape = true;
        break;
      default:
        if (ch <= 0x001F) {
          escape = true;
        }
        break;
    }
    if (escape) {
      if (pos < i) {
        out.append(s.substr(pos, i - pos));
      }
      if (ch > 0xFFFF) {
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

enum class PropertyNameNodeKind : uint8_t {
  Identifier,
  NumericLiteral,
  StringLiteral,
};

PropertyNameNodeKind classifyPropertyName(std::string_view name, bool stringNamed, bool isMethod) {
  if (isMethod && name == "new") {
    return PropertyNameNodeKind::StringLiteral;
  }
  if (scanner::isIdentifierText(name, core::LanguageVariant::Standard)) {
    return PropertyNameNodeKind::Identifier;
  }
  if (!stringNamed && jsnum::isNumericLiteralName(name) && jsnum::fromString(name).value >= 0.0) {
    return PropertyNameNodeKind::NumericLiteral;
  }
  return PropertyNameNodeKind::StringLiteral;
}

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

bool isTopLevelOrSourceFileParent(ast::Symbol* symbol) {
  if (symbol == nullptr) {
    return true;
  }
  ast::Symbol* parent = symbol->parent();
  if (parent == nullptr) {
    return true;
  }
  return parent->valueDeclaration() != nullptr && ast::isSourceFile(parent->valueDeclaration());
}

}  // namespace

enum class PrintedKind : uint8_t {
  Atomic,
  Union,
  Intersection,
  Function,
  Constructor,
  TypeOperator,
};

struct PrintedType {
  std::string text;
  PrintedKind kind = PrintedKind::Atomic;
};

struct TypePrinter {
  Checker* c = nullptr;
  TypeFormatFlags flags = TypeFormatFlags::None;
  bool noTruncation = false;
  ankerl::unordered_dense::set<TypeId> visitedTypes;

  std::string formatSymbolTypeName(ast::Symbol* sym) {
    if (sym == nullptr) {
      return "?";
    }
    if (isReservedMemberName(sym->name()) && !core::hasFlag(sym->flags(), ast::SymbolFlags::Class)) {
      return {};
    }
    if (core::hasFlag(flags, TypeFormatFlags::UseFullyQualifiedType) && !isTopLevelOrSourceFileParent(sym)) {
      c->recordNotPorted("typeToString.useFullyQualifiedType");
    }
    return c->symbolToString(sym);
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
    out.append(formatType(paramType, false /*inTypeAlias*/).text);
    return out;
  }

  std::string formatSignature(Signature* sig, bool arrowStyle, bool isConstructor, std::string_view methodName = {},
                              bool isOptionalMethod = false) {
    if (!sig->typeParameters().empty()) {
      c->recordNotPorted("signatureToString.typeParameters");
    }
    if (sig->declaration != nullptr && sig->declaration->type() != nullptr &&
        ast::isTypePredicateNode(sig->declaration->type())) {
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
    out.push_back('(');
    bool first = true;
    if (!core::hasFlag(flags, TypeFormatFlags::OmitThisParameter) && sig->thisParameter() != nullptr) {
      out.append("this: ");
      out.append(formatType(c->getTypeOfSymbol(sig->thisParameter()), false /*inTypeAlias*/).text);
      first = false;
    }
    for (ast::Symbol* param : sig->parameters) {
      if (!first) {
        out.append(", ");
      }
      first = false;
      out.append(formatParameter(param));
    }
    out.push_back(')');
    out.append(arrowStyle ? " => " : ": ");
    Type* returnType = c->getReturnTypeOfSignature(sig);
    out.append(formatType(returnType, false /*inTypeAlias*/).text);
    return out;
  }

  void appendPropertyElements(ast::Symbol* prop, std::vector<std::string>& elements) {
    if (core::hasFlag(prop->flags(), ast::SymbolFlags::Accessor)) {
      c->recordNotPorted("typeToString.accessor");
    }
    Type* propType = c->getNonMissingTypeOfSymbol(prop);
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
    elem.append(formatType(propType, false /*inTypeAlias*/).text);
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

  bool isNonLocalFunctionSymbol(ast::Symbol* sym) const {
    if (sym == nullptr || !core::hasFlag(sym->flags(), ast::SymbolFlags::Function)) {
      return false;
    }
    if (sym->parent() != nullptr) {
      return true;
    }
    for (ast::Node* decl : sym->declarations()) {
      if (decl->parent != nullptr &&
          (decl->parent->kind == ast::Kind::SourceFile || decl->parent->kind == ast::Kind::ModuleBlock)) {
        return true;
      }
    }
    return false;
  }

  PrintedType formatAnonymousObject(Type* ty) {
    if (ty->symbol != nullptr && visitedTypes.contains(ty->id)) {
      if (isNonLocalFunctionSymbol(ty->symbol)) {
        return {"typeof " + c->symbolToString(ty->symbol), PrintedKind::Atomic};
      }
      if (ast::Symbol* aliasSym = getTypeAliasForTypeLiteral(ty); aliasSym != nullptr) {
        return {formatSymbolTypeName(aliasSym), PrintedKind::Atomic};
      }
      return {noTruncation ? "/*elided*/ any" : "...", PrintedKind::Atomic};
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

  PrintedType formatType(Type* ty, bool inTypeAlias) {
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
        return {formatSymbolTypeName(ty->alias->symbol), PrintedKind::Atomic};
      }
      if (ty == c->unresolvedType_) {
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
    if (core::hasFlag(ty->flags, TypeFlags::EnumLike)) {
      c->recordNotPorted("typeToString.enum");
      return {ty->symbol != nullptr ? std::string(ty->symbol->name()) : "?", PrintedKind::Atomic};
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
      if (!core::hasFlag(flags, TypeFormatFlags::AllowUniqueESSymbolType)) {
        c->recordNotPorted("typeToString.uniqueSymbol");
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
    if (!inTypeAlias && ty->alias != nullptr &&
        core::hasFlag(flags, TypeFormatFlags::UseAliasDefinedOutsideCurrentScope)) {
      if (!ty->alias->typeArguments.empty()) {
        c->recordNotPorted("typeToString.genericAlias");
      }
      return {formatSymbolTypeName(ty->alias->symbol), PrintedKind::Atomic};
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
        if (ty->target() == c->globalReadonlyArrayType_) {
          return {"readonly " + arr, PrintedKind::TypeOperator};
        }
        return {std::move(arr), PrintedKind::Atomic};
      }
      if (isTupleType(ty)) {
        c->recordNotPorted("typeToString.tuple");
        return {"?", PrintedKind::Atomic};
      }
      if (!c->getTypeArguments(ty).empty()) {
        c->recordNotPorted("typeToString.genericReference");
      }
      if (ty->symbol != nullptr) {
        return {formatSymbolTypeName(ty->symbol), PrintedKind::Atomic};
      }
    }

    if (core::hasFlag(ty->objectFlags, ObjectFlags::ClassOrInterface)) {
      if (!ty->asInterfaceType()->typeParameters().empty()) {
        c->recordNotPorted("typeToString.genericInterface");
      }
      if (ty->symbol != nullptr) {
        return {formatSymbolTypeName(ty->symbol), PrintedKind::Atomic};
      }
    }

    if (core::hasFlag(ty->flags, TypeFlags::Union) && ty->asUnionType()->origin != nullptr) {
      ty = ty->asUnionType()->origin;
    }
    if (core::hasFlag(ty->flags, TypeFlags::Union)) {
      std::vector<Type*> formatted = c->formatUnionTypes(ty->types(), false /*expandingEnum*/);
      if (formatted.size() == 1) {
        return formatType(formatted[0], false /*inTypeAlias*/);
      }
      std::string out;
      for (size_t i = 0; i < formatted.size(); ++i) {
        if (i > 0) {
          out.append(" | ");
        }
        PrintedType member = formatType(formatted[i], false /*inTypeAlias*/);
        if (member.kind == PrintedKind::Function || member.kind == PrintedKind::Constructor) {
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
      for (size_t i = 0; i < members.size(); ++i) {
        if (i > 0) {
          out.append(" & ");
        }
        PrintedType member = formatType(members[i], false /*inTypeAlias*/);
        if (member.kind == PrintedKind::Union || member.kind == PrintedKind::Function ||
            member.kind == PrintedKind::Constructor || member.kind == PrintedKind::TypeOperator) {
          out.push_back('(');
          out.append(member.text);
          out.push_back(')');
        } else {
          out.append(member.text);
        }
      }
      return {std::move(out), PrintedKind::Intersection};
    }

    if (ty == c->emptyObjectType_ || ty == c->emptyTypeLiteralType_ || ty == c->unknownEmptyObjectType_) {
      return {"{}", PrintedKind::Atomic};
    }
    if (core::hasFlag(ty->objectFlags, ObjectFlags::Anonymous)) {
      return formatAnonymousObject(ty);
    }

    c->recordNotPorted("typeToString");
    return {ty->symbol != nullptr ? std::string(ty->symbol->name()) : "?", PrintedKind::Atomic};
  }
};

std::string Checker::typeToString(Type* t, ast::Node* enclosingDeclaration) {
  return typeToStringEx(t, enclosingDeclaration,
                        TypeFormatFlags::AllowUniqueESSymbolType | TypeFormatFlags::UseAliasDefinedOutsideCurrentScope);
}

std::string Checker::typeToStringEx(Type* t, ast::Node* /*enclosingDeclaration*/, TypeFormatFlags flags) {
  if (serializationLevel_ >= kMaxSerializationLevel) {
    return "?";
  }
  bool noTruncation =
      compilerOptions_.noErrorTruncation == core::Tristate::True || core::hasFlag(flags, TypeFormatFlags::NoTruncation);
  ++serializationLevel_;

  TypePrinter printer{this, flags, noTruncation, {}};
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
  TypePrinter printer{this, TypeFormatFlags::None, noTruncation, {}};
  bool isConstructor = core::hasFlag(s->flags, SignatureFlags::Construct);
  std::string result = printer.formatSignature(s, false /*arrowStyle*/, isConstructor);
  --serializationLevel_;
  return result;
}

std::string Checker::symbolToString(ast::Symbol* symbol) {
  if (symbol == nullptr) {
    return {};
  }
  if (isLateBoundName(symbol->name()) || ast::isAmbientModuleSymbolName(symbol->name())) {
    recordNotPorted("symbolToString");
    return std::string(symbol->name());
  }
  if (symbol->name() == ast::internalSymbolNameDefault && symbol->declarations().empty()) {
    return "default";
  }
  for (ast::Node* decl : symbol->declarations()) {
    if (ast::Node* name = ast::getNameOfDeclaration(decl); name != nullptr) {
      if (ast::isComputedPropertyName(name)) {
        if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Late)) {
          recordNotPorted("symbolToString.computed");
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
  return std::string(symbol->name());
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
        Type* baseType = nullptr;
        if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral)) {
          baseType = booleanType_;
        } else {
          recordNotPorted("getBaseTypeOfEnumLikeType");
          baseType = t;
        }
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
