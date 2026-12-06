// Port of tsc/internal/checker/printer.go (and primitive/literal/union formatting until nodebuilder is ported).

#include <cstdio>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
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

// Port of printer.escapeStringWorker with QuoteCharDoubleQuote + EFNoAsciiEscaping (matching nodebuilder).
void escapeDoubleQuotedString(std::string_view s, std::string& out) {
  size_t pos = 0;
  size_t i = 0;
  while (i < s.size()) {
    auto [ch, size] = stringutil::decodeJSStringRune(s.substr(i));
    bool escape = false;
    if ((ch >= 0xD800 && ch <= 0xDFFF) || (ch == gostd::utf8::runeError && size == 1)) {
      escape = true;
    }
    switch (ch) {
      case '\\':
      case '"':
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

bool isTopLevelSimpleSymbol(ast::Symbol* symbol) {
  if (symbol == nullptr || symbol->name().empty() || isReservedMemberName(symbol->name()) ||
      ast::isAmbientModuleSymbolName(symbol->name())) {
    return false;
  }
  ast::Symbol* parent = symbol->parent();
  if (parent == nullptr) {
    return true;
  }
  return parent->valueDeclaration() != nullptr && ast::isSourceFile(parent->valueDeclaration());
}

}  // namespace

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

  auto formatSimple = [this, noTruncation](auto& self, Type* ty) -> std::string {
    if (ty == nullptr) {
      return "any";
    }
    ty = getNonDistributedTypeParameter(ty);
    if (ty->alias != nullptr) {
      recordNotPorted("typeToString.alias");
      return std::string(ty->alias->symbol != nullptr ? ty->alias->symbol->name() : "?");
    }
    if (core::hasFlag(ty->flags, TypeFlags::Any)) {
      if (ty == unresolvedType_) {
        return "/*unresolved*/ any";
      }
      return ty == intrinsicMarkerType_ ? "intrinsic" : "any";
    }
    if (core::hasFlag(ty->flags, TypeFlags::Unknown)) {
      return "unknown";
    }
    if (core::hasFlag(ty->flags, TypeFlags::String)) {
      return "string";
    }
    if (core::hasFlag(ty->flags, TypeFlags::Number)) {
      return "number";
    }
    if (core::hasFlag(ty->flags, TypeFlags::BigInt)) {
      return "bigint";
    }
    if (core::hasFlag(ty->flags, TypeFlags::Boolean)) {
      return "boolean";
    }
    if (core::hasFlag(ty->flags, TypeFlags::EnumLike)) {
      recordNotPorted("typeToString.enum");
      return ty->symbol != nullptr ? std::string(ty->symbol->name()) : "?";
    }
    if (core::hasFlag(ty->flags, TypeFlags::StringLiteral)) {
      std::string out;
      std::string_view val = getStringLiteralValue(ty);
      out.reserve(val.size() + 2);
      out.push_back('"');
      escapeDoubleQuotedString(val, out);
      out.push_back('"');
      return out;
    }
    if (core::hasFlag(ty->flags, TypeFlags::NumberLiteral)) {
      return getNumberLiteralValue(ty).toString();
    }
    if (core::hasFlag(ty->flags, TypeFlags::BigIntLiteral)) {
      BigIntValue v = getBigIntLiteralValue(ty);
      std::string out;
      if (v.negative) {
        out.push_back('-');
      }
      out.append(v.base10Value);
      out.push_back('n');
      return out;
    }
    if (core::hasFlag(ty->flags, TypeFlags::BooleanLiteral)) {
      return getBooleanLiteralValue(ty) ? "true" : "false";
    }
    if (core::hasFlag(ty->flags, TypeFlags::Void)) {
      return "void";
    }
    if (core::hasFlag(ty->flags, TypeFlags::Undefined)) {
      return "undefined";
    }
    if (core::hasFlag(ty->flags, TypeFlags::Null)) {
      return "null";
    }
    if (core::hasFlag(ty->flags, TypeFlags::Never)) {
      return "never";
    }
    if (core::hasFlag(ty->flags, TypeFlags::ESSymbol)) {
      return "symbol";
    }
    if (core::hasFlag(ty->flags, TypeFlags::NonPrimitive)) {
      return "object";
    }
    if (core::hasFlag(ty->flags, TypeFlags::Union)) {
      if (ty->asUnionType()->origin != nullptr) {
        return self(self, ty->asUnionType()->origin);
      }
      std::vector<Type*> formatted = formatUnionTypes(ty->types(), false /*expandingEnum*/);
      if (formatted.size() == 1) {
        return self(self, formatted[0]);
      }
      std::string out;
      for (size_t i = 0; i < formatted.size(); ++i) {
        if (i > 0) {
          out.append(" | ");
        }
        out.append(self(self, formatted[i]));
      }
      if (!noTruncation && out.size() > kDefaultMaximumTruncationLength && formatted.size() > 2) {
        recordNotPorted("typeToString.unionTruncation");
      }
      return out;
    }
    if (core::hasFlag(ty->flags, TypeFlags::Object) && core::hasFlag(ty->objectFlags, ObjectFlags::ClassOrInterface) &&
        isTopLevelSimpleSymbol(ty->symbol) && ty->asInterfaceType()->typeParameters().empty()) {
      return std::string(ty->symbol->name());
    }
    recordNotPorted("typeToString");
    return ty->symbol != nullptr ? std::string(ty->symbol->name()) : "?";
  };

  std::string result = formatSimple(formatSimple, t);
  --serializationLevel_;

  size_t maxLength = noTruncation ? kNoTruncationMaximumTruncationLength * 2 : kDefaultMaximumTruncationLength * 2;
  if (maxLength > 0 && !result.empty() && result.size() >= maxLength) {
    return result.substr(0, maxLength - 3) + "...";
  }
  return result;
}

std::string Checker::symbolToString(ast::Symbol* symbol) {
  if (symbol == nullptr) {
    return {};
  }
  if (!isTopLevelSimpleSymbol(symbol)) {
    recordNotPorted("symbolToString");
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
