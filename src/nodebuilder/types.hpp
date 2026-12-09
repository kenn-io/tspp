#pragma once

// Go nodebuilder/types.go: the interfaces and flags of the node builder. The builder itself lives in the checker;
// declaration emit and the printer's emit resolver use these.

#include <cstdint>
#include <string_view>

#include "ast/node.hpp"
#include "ast/sourcefile.hpp"
#include "ast/symbol.hpp"
#include "core/flags.hpp"

namespace tspp::nodebuilder {

// Go: every method was optional in Strada; all are required here.
class SymbolTracker {
 public:
  virtual ~SymbolTracker() = default;
  virtual bool trackSymbol(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning) = 0;
  virtual void reportInaccessibleThisError() = 0;
  virtual void reportPrivateInBaseOfClassExpression(std::string_view propertyName) = 0;
  virtual void reportInaccessibleUniqueSymbolError() = 0;
  virtual void reportCyclicStructureError() = 0;
  virtual void reportLikelyUnsafeImportRequiredError(std::string_view specifier, std::string_view symbolName) = 0;
  virtual void reportTruncationError() = 0;
  virtual void reportNonlocalAugmentation(ast::SourceFile* containingFile, ast::Symbol* parentSymbol,
                                          ast::Symbol* augmentingSymbol) = 0;
  virtual void reportNonSerializableProperty(std::string_view propertyName) = 0;

  virtual void reportInferenceFallback(ast::Node* node) = 0;
  virtual void pushErrorFallbackNode(ast::Node* node) = 0;
  virtual void popErrorFallbackNode() = 0;
};

// When modifying this enum, modify the checker's TypeFormatFlags too.
enum class Flags : uint32_t {
  None = 0,
  // Options
  NoTruncation = 1u << 0,
  WriteArrayAsGenericType = 1u << 1,
  GenerateNamesForShadowedTypeParams = 1u << 2,
  UseStructuralFallback = 1u << 3,
  ForbidIndexedAccessSymbolReferences = 1u << 4,
  WriteTypeArgumentsOfSignature = 1u << 5,
  UseFullyQualifiedType = 1u << 6,
  UseOnlyExternalAliasing = 1u << 7,
  SuppressAnyReturnType = 1u << 8,
  WriteTypeParametersInQualifiedName = 1u << 9,
  MultilineObjectLiterals = 1u << 10,
  WriteClassExpressionAsTypeLiteral = 1u << 11,
  UseTypeOfFunction = 1u << 12,
  OmitParameterModifiers = 1u << 13,
  UseAliasDefinedOutsideCurrentScope = 1u << 14,
  UseSingleQuotesForStringLiteralType = 1u << 28,
  NoTypeReduction = 1u << 29,
  UseInstantiationExpressions = 1u << 30,
  OmitThisParameter = 1u << 25,
  WriteCallStyleSignature = 1u << 27,
  // Error handling
  AllowThisInObjectLiteral = 1u << 15,
  AllowQualifiedNameInPlaceOfIdentifier = 1u << 16,
  AllowAnonymousIdentifier = 1u << 17,
  AllowEmptyUnionOrIntersection = 1u << 18,
  AllowEmptyTuple = 1u << 19,
  AllowUniqueESSymbolType = 1u << 20,
  AllowEmptyIndexInfoType = 1u << 21,
  // Errors (cont.)
  AllowNodeModulesRelativePaths = 1u << 26,
  IgnoreErrors = AllowThisInObjectLiteral | AllowQualifiedNameInPlaceOfIdentifier | AllowAnonymousIdentifier |
                 AllowEmptyUnionOrIntersection | AllowEmptyTuple | AllowEmptyIndexInfoType |
                 AllowNodeModulesRelativePaths,
  // State
  InObjectTypeLiteral = 1u << 22,
  InTypeAlias = 1u << 23,
  InInitialEntityName = 1u << 24,
};
TSPP_BITMASK(Flags)

enum class InternalFlags : int32_t {
  None = 0,
  WriteComputedProps = 1 << 0,
  NoSyntacticPrinter = 1 << 1,
  DoNotIncludeSymbolChain = 1 << 2,
  AllowUnresolvedNames = 1 << 3,
  RewriteModuleSpecifiers = 1 << 4,
};
TSPP_BITMASK(InternalFlags)

}  // namespace tspp::nodebuilder
