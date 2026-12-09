// Port of tsc/internal/checker/printer.go: types, signatures and symbols written as text, through the node builder
// and the printer.

#include <algorithm>
#include <cstdio>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"
#include "jsnum/string.hpp"
#include "modulespecifiers/specifiers.hpp"
#include "printer/printer.hpp"
#include "printer/singlelinestringwriter.hpp"
#include "printer/textwriter.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/util.hpp"

namespace tspp::checker {

namespace {

constexpr size_t kDefaultMaximumTruncationLength = 160;
constexpr size_t kNoTruncationMaximumTruncationLength = 1'000'000;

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

}  // namespace

std::vector<std::vector<ast::Symbol*>> Checker::getExpandedParameters(Signature* sig, bool skipUnionExpanding) {
  if (signatureHasRestParameter(sig)) {
    size_t restIndex = sig->parameters.size() - 1;
    ast::Symbol* restSymbol = sig->parameters[restIndex];
    Type* restType = getTypeOfSymbol(restSymbol);
    auto getUniqAssociatedNamesFromTupleType = [&](Type* t, ast::Symbol* rest) {
      std::span<TupleElementInfo const> elementInfos = t->target()->asTupleType()->elementInfos;
      std::vector<std::string> names;
      names.reserve(elementInfos.size());
      for (size_t i = 0; i < elementInfos.size(); ++i) {
        names.push_back(getTupleElementLabel(elementInfos[i], rest, static_cast<int32_t>(i)));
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
      return names;
    };
    auto expandSignatureParametersWithTupleMembers = [&](Type* t, size_t index, ast::Symbol* rest) {
      std::span<Type* const> elementTypes = getTypeArguments(t);
      std::vector<std::string> associatedNames = getUniqAssociatedNamesFromTupleType(t, rest);
      std::vector<ast::Symbol*> result(sig->parameters.begin(), sig->parameters.begin() + index);
      for (size_t i = 0; i < elementTypes.size(); ++i) {
        // Lookup the label from the individual tuple passed in before falling back to the signature `rest` parameter
        // name
        ElementFlags flags = t->target()->asTupleType()->elementInfos[i].flags;
        ast::CheckFlags checkFlags = ast::CheckFlags::None;
        if (core::hasFlag(flags, ElementFlags::Variable)) {
          checkFlags = ast::CheckFlags::RestParameter;
        } else if (core::hasFlag(flags, ElementFlags::Optional)) {
          checkFlags = ast::CheckFlags::OptionalParameter;
        }
        ast::Symbol* symbol = newSymbolEx(ast::SymbolFlags::FunctionScopedVariable, associatedNames[i], checkFlags);
        valueSymbolLinks_.get(symbol)->resolvedType =
            core::hasFlag(flags, ElementFlags::Rest) ? createArrayType(elementTypes[i]) : elementTypes[i];
        result.push_back(symbol);
      }
      return result;
    };

    if (isTupleType(restType)) {
      return {expandSignatureParametersWithTupleMembers(restType, restIndex, restSymbol)};
    }
    if (!skipUnionExpanding && core::hasFlag(restType->flags, TypeFlags::Union) &&
        std::ranges::all_of(restType->types(), [](Type* t) { return isTupleType(t); })) {
      std::vector<std::vector<ast::Symbol*>> lists;
      for (Type* t : restType->types()) {
        lists.push_back(expandSignatureParametersWithTupleMembers(t, restIndex, restSymbol));
      }
      return lists;
    }
  }
  return {std::vector<ast::Symbol*>(sig->parameters.begin(), sig->parameters.end())};
}

std::string Checker::typeToString(Type* t, ast::Node* enclosingDeclaration) {
  return typeToStringEx(t, enclosingDeclaration,
                        TypeFormatFlags::AllowUniqueESSymbolType | TypeFormatFlags::UseAliasDefinedOutsideCurrentScope);
}

namespace {

nodebuilder::Flags toNodeBuilderFlags(TypeFormatFlags flags) {
  constexpr TypeFormatFlags nodeBuilderFlagsMask =
      TypeFormatFlags::NoTruncation | TypeFormatFlags::WriteArrayAsGenericType |
      TypeFormatFlags::GenerateNamesForShadowedTypeParams | TypeFormatFlags::UseStructuralFallback |
      TypeFormatFlags::WriteTypeArgumentsOfSignature | TypeFormatFlags::UseFullyQualifiedType |
      TypeFormatFlags::SuppressAnyReturnType | TypeFormatFlags::MultilineObjectLiterals |
      TypeFormatFlags::WriteClassExpressionAsTypeLiteral | TypeFormatFlags::UseTypeOfFunction |
      TypeFormatFlags::OmitParameterModifiers | TypeFormatFlags::UseAliasDefinedOutsideCurrentScope |
      TypeFormatFlags::AllowUniqueESSymbolType | TypeFormatFlags::InTypeAlias |
      TypeFormatFlags::UseInstantiationExpressions | TypeFormatFlags::UseSingleQuotesForStringLiteralType |
      TypeFormatFlags::NoTypeReduction | TypeFormatFlags::OmitThisParameter;
  return static_cast<nodebuilder::Flags>(static_cast<uint32_t>(flags & nodeBuilderFlagsMask));
}

}  // namespace

std::string Checker::typeToStringEx(Type* t, ast::Node* enclosingDeclaration, TypeFormatFlags flags,
                                    VerbosityContext* vc) {
  // Serialization of types can lead to (lazy) resolution of members, which can cause diagnostics that again require
  // serialization of types. This can potentially result in infinite recursion and stack overflows. To prevent that,
  // after a certain number of recursive invocations the function simply returns "?".
  if (serializationLevel_ >= maxSerializationLevel) {
    return "?";
  }
  printer::TextWriter writer(core::hasFlag(flags, TypeFormatFlags::MultilineObjectLiterals) ? "\n" : "", 0);
  bool noTruncation =
      ((vc == nullptr || vc->maxTruncationLength == 0) && compilerOptions_.noErrorTruncation == core::Tristate::True) ||
      core::hasFlag(flags, TypeFormatFlags::NoTruncation);
  nodebuilder::Flags combinedFlags = toNodeBuilderFlags(flags) | nodebuilder::Flags::IgnoreErrors;
  if (noTruncation) {
    combinedFlags |= nodebuilder::Flags::NoTruncation;
  }
  NodeBuilder& nodeBuilder = getNodeBuilder();
  VerbosityContext* oldVerbosity = nodeBuilder.verbosity;
  nodeBuilder.verbosity = vc;
  ++serializationLevel_;
  ast::Node* typeNode =
      nodeBuilder.typeToTypeNode(t, enclosingDeclaration, combinedFlags, nodebuilder::InternalFlags::None, nullptr);
  --serializationLevel_;
  nodeBuilder.verbosity = oldVerbosity;
  TSPP_ASSERT(typeNode != nullptr, "should always get typenode");
  // The unresolved type gets a synthesized comment on `any` to hint to users that it's not a plain `any`. Otherwise,
  // we always strip comments out.
  printer::Printer p(printer::PrinterOptions{.removeComments = t != unresolvedType_}, &nodeBuilder.emitContext());
  ast::SourceFile* sourceFile =
      enclosingDeclaration != nullptr ? ast::getSourceFileOfNode(enclosingDeclaration) : nullptr;
  p.write(typeNode, sourceFile, &writer);
  if (!p.unported().empty()) {
    recordNotPorted("typeToString:" + p.unported());
  }
  std::string result = writer.string();
  releaseNodeBuilder();
  size_t maxLength = kDefaultMaximumTruncationLength * 2;
  if (vc != nullptr && vc->maxTruncationLength > 0) {
    maxLength =
        static_cast<size_t>(vc->maxTruncationLength) * 10;  // hard cutoff matching Strada's absoluteMaximumLength
  }
  if (noTruncation) {
    maxLength = kNoTruncationMaximumTruncationLength * 2;
  }
  if (maxLength > 0 && !result.empty() && result.size() >= maxLength) {
    if (vc != nullptr) {
      vc->truncated = true;
    }
    return result.substr(0, maxLength - 3) + "...";
  }
  return result;
}

std::string Checker::signatureToString(Signature* s) {
  return signatureToStringEx(s, nullptr, TypeFormatFlags::None, nullptr);
}

std::string Checker::signatureToStringEx(Signature* signature, ast::Node* enclosingDeclaration, TypeFormatFlags flags,
                                         VerbosityContext* vc) {
  bool isConstructor = core::hasFlag(signature->flags, SignatureFlags::Construct) &&
                       !core::hasFlag(flags, TypeFormatFlags::WriteCallStyleSignature);
  ast::Kind sigOutput;
  if (core::hasFlag(flags, TypeFormatFlags::WriteArrowStyleSignature)) {
    sigOutput = isConstructor ? ast::Kind::ConstructorType : ast::Kind::FunctionType;
  } else {
    sigOutput = isConstructor ? ast::Kind::ConstructSignature : ast::Kind::CallSignature;
  }
  NodeBuilder& nodeBuilder = getNodeBuilder();
  VerbosityContext* oldVerbosity = nodeBuilder.verbosity;
  nodeBuilder.verbosity = vc;
  nodebuilder::Flags combinedFlags = toNodeBuilderFlags(flags) | nodebuilder::Flags::IgnoreErrors |
                                     nodebuilder::Flags::WriteTypeParametersInQualifiedName;
  ast::Node* sig = nodeBuilder.signatureToSignatureDeclaration(
      signature, sigOutput, enclosingDeclaration, combinedFlags, nodebuilder::InternalFlags::None, nullptr);
  nodeBuilder.verbosity = oldVerbosity;
  printer::Printer p(
      printer::PrinterOptions{.removeComments = true, .omitTrailingSemicolon = true, .neverAsciiEscape = true},
      &nodeBuilder.emitContext());
  ast::SourceFile* sourceFile =
      enclosingDeclaration != nullptr ? ast::getSourceFileOfNode(enclosingDeclaration) : nullptr;
  std::string result;
  if (core::hasFlag(flags, TypeFormatFlags::MultilineObjectLiterals)) {
    printer::TextWriter writer("\n", 0);
    p.write(sig, sourceFile, &writer);
    result = writer.string();
  } else {
    printer::SingleLineStringWriter writer;
    p.write(sig, sourceFile, &writer);
    result = writer.string();
  }
  if (!p.unported().empty()) {
    recordNotPorted("signatureToString:" + p.unported());
  }
  releaseNodeBuilder();
  return result;
}

std::string Checker::typePredicateToString(TypePredicate* typePredicate) {
  return typePredicateToStringEx(typePredicate, nullptr, TypeFormatFlags::UseAliasDefinedOutsideCurrentScope);
}

std::string Checker::typePredicateToStringEx(TypePredicate* typePredicate, ast::Node* enclosingDeclaration,
                                             TypeFormatFlags flags) {
  printer::SingleLineStringWriter writer;
  NodeBuilder& nodeBuilder = getNodeBuilder();
  nodebuilder::Flags combinedFlags = toNodeBuilderFlags(flags) | nodebuilder::Flags::IgnoreErrors |
                                     nodebuilder::Flags::WriteTypeParametersInQualifiedName;
  ast::Node* predicate = nodeBuilder.typePredicateToTypePredicateNode(
      typePredicate, enclosingDeclaration, combinedFlags, nodebuilder::InternalFlags::None, nullptr);
  printer::Printer p(printer::PrinterOptions{.removeComments = true}, &nodeBuilder.emitContext());
  ast::SourceFile* sourceFile =
      enclosingDeclaration != nullptr ? ast::getSourceFileOfNode(enclosingDeclaration) : nullptr;
  p.write(predicate, sourceFile, &writer);
  if (!p.unported().empty()) {
    recordNotPorted("typePredicateToString:" + p.unported());
  }
  std::string result = writer.string();
  releaseNodeBuilder();
  return result;
}

std::string Checker::symbolToString(ast::Symbol* symbol) {
  return symbolToStringEx(symbol, nullptr, ast::SymbolFlags::All, SymbolFormatFlags::AllowAnyNodeKind);
}

std::string Checker::symbolToStringEx(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning,
                                      SymbolFormatFlags flags) {
  printer::SingleLineStringWriter writer;
  nodebuilder::Flags nodeFlags = nodebuilder::Flags::IgnoreErrors;
  nodebuilder::InternalFlags internalNodeFlags = nodebuilder::InternalFlags::None;
  if (core::hasFlag(flags, SymbolFormatFlags::UseOnlyExternalAliasing)) {
    nodeFlags |= nodebuilder::Flags::UseOnlyExternalAliasing;
  }
  if (core::hasFlag(flags, SymbolFormatFlags::WriteTypeParametersOrArguments)) {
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
  ast::SourceFile* sourceFile =
      enclosingDeclaration != nullptr ? ast::getSourceFileOfNode(enclosingDeclaration) : nullptr;
  // add neverAsciiEscape for GH#39027
  printer::Printer p(printer::PrinterOptions{.removeComments = true,
                                             .omitTrailingSemicolon = true,
                                             .neverAsciiEscape = enclosingDeclaration != nullptr &&
                                                                 enclosingDeclaration->kind == ast::Kind::SourceFile},
                     &nodeBuilder.emitContext());
  ast::Node* entity =
      core::hasFlag(flags, SymbolFormatFlags::AllowAnyNodeKind)
          ? nodeBuilder.symbolToNode(symbol, meaning, enclosingDeclaration, nodeFlags, internalNodeFlags, nullptr)
          : nodeBuilder.symbolToEntityName(symbol, meaning, enclosingDeclaration, nodeFlags, internalNodeFlags,
                                           nullptr);
  p.write(entity, sourceFile, &writer);
  if (!p.unported().empty()) {
    recordNotPorted("symbolToString:" + p.unported());
  }
  std::string result = writer.string();
  releaseNodeBuilder();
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

std::string Checker::valueToString(const evaluator::Value& value) {
  if (const auto* s = std::get_if<std::string>(&value)) {
    return "\"" + printer::escapeString(*s, printer::QuoteChar::DoubleQuote) + "\"";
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

namespace {

// Go's hoverOnlyNodeBuilderFlags: flags that affect only printed hover text. These entry points return syntax trees,
// so they clear the flags.
constexpr nodebuilder::Flags hoverOnlyNodeBuilderFlags =
    nodebuilder::Flags::WriteTypeArgumentsOfSignature | nodebuilder::Flags::UseInstantiationExpressions;

}  // namespace

// Go's TypeToTypeNode builds with a node builder of its own in a new emit context; the caller passes that context
// here, so the nodes live while the caller prints them.
ast::Node* Checker::typeToTypeNode(Type* t, ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                   printer::EmitContext& emitContext) {
  flags &= ~hoverOnlyNodeBuilderFlags;
  NodeBuilder nodeBuilder(this, &emitContext);
  return nodeBuilder.typeToTypeNode(t, enclosingDeclaration, flags, nodebuilder::InternalFlags::None, nullptr);
}

// Go's TypePredicateToTypePredicateNode; the caller owns the emit context, as for typeToTypeNode.
ast::Node* Checker::typePredicateToTypePredicateNode(TypePredicate* t, ast::Node* enclosingDeclaration,
                                                     nodebuilder::Flags flags, printer::EmitContext& emitContext) {
  NodeBuilder nodeBuilder(this, &emitContext);
  return nodeBuilder.typePredicateToTypePredicateNode(t, enclosingDeclaration, flags, nodebuilder::InternalFlags::None,
                                                      nullptr);
}

}  // namespace tspp::checker
