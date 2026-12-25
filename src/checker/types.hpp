#pragma once

// Port of tsc/internal/checker/types.go (plus shared key/flag types from checker.go).
//
// Concrete type structs derive directly from Type (32 bytes, non-virtual) and live in the checker's arena. Every
// concrete Type struct, Signature, IndexInfo, TypePredicate, TypeAlias, and hot Link struct is trivially
// destructible. Unlike Go, Type omits the checker back-pointer so Type stays half a cache line (32 bytes) and has
// no single-checker affinity when M4 shares types across threads.

#include <ankerl/unordered_dense.h>
#include <atomic>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "ast/ast.hpp"
#include "core/assert.hpp"
#include "core/flags.hpp"
#include "core/intern_map.hpp"
#include "core/mutex.hpp"
#include "core/options.gen.hpp"
#include "core/tristate.gen.hpp"
#include "diagnostics/diagnostics.hpp"
#include "jsnum/jsnum.hpp"
#include "jsnum/pseudobigint.hpp"

namespace tspp::checker {

class Checker;
struct Type;
struct TypeBase;
struct IntrinsicType;
struct LiteralType;
struct UniqueESSymbolType;
struct ConstrainedType;
struct StructuredType;
struct StructuredTypeExtra;
struct ObjectType;
struct TypeReference;
struct LazyState;
struct MemberLayout;
struct InterfaceType;
struct TupleType;
struct InstantiationExpressionType;
struct MappedType;
struct ReverseMappedType;
struct EvolvingArrayType;
struct UnionOrIntersectionType;
struct UnionType;
struct IntersectionType;
struct TypeParameter;
struct IndexType;
struct IndexedAccessType;
struct TemplateLiteralType;
struct StringMappingType;
struct SubstitutionType;
struct ConditionalRoot;
struct ConditionalType;
struct Signature;
struct SignatureExtra;
struct CompositeSignature;
struct TypePredicate;
struct IndexInfo;
enum class TypeMapperKind : uint8_t {
  Unknown = 0,
  Simple,
  Array,
  ArrayToSingle,
  Function,
  Merged,
  Composite,
  Inference,
  Deferred,
};

struct TypeMapper {
  TypeMapperKind kind = TypeMapperKind::Unknown;
  // Whether a type, symbol or signature can reach this mapper, so that it outlives the call that made it. Relaxed is
  // enough: a mapper is marked before the object holding it is published.
  std::atomic<bool> kept{false};

  Type* map(Checker& c, Type* t);
  bool mapsThisOnly() const;
};

// Marks m, the mappers it is made of and those of the inference contexts it reads as kept.
void keepTypeMapper(TypeMapper* m);

// A field of a type, symbol or signature that holds a mapper. Every such field uses this type, because
// Checker::releaseInferenceContext reuses a context that no kept mapper reads.
class StoredMapper {
 public:
  StoredMapper() = default;
  StoredMapper& operator=(TypeMapper* m) {
    if (m != nullptr && !m->kept.load(std::memory_order_relaxed)) {
      keepTypeMapper(m);
    }
    mapper_ = m;
    return *this;
  }
  operator TypeMapper*() const { return mapper_; }
  TypeMapper* operator->() const { return mapper_; }

 private:
  TypeMapper* mapper_ = nullptr;
};

// 128-bit cache key for interning type lists, unions, intersections, instantiations, etc. (Go's xxh3.Uint128).
struct CacheHashKey {
  uint64_t lo = 0;
  uint64_t hi = 0;

  bool isZero() const { return lo == 0 && hi == 0; }
  friend bool operator==(CacheHashKey a, CacheHashKey b) = default;
};

struct CacheHashKeyHash {
  using is_avalanching = void;
  uint64_t operator()(CacheHashKey k) const noexcept {
    // Inference and active mapper keys contain raw type IDs, so mix them before bucket selection.
    return ankerl::unordered_dense::hash<uint64_t>{}(k.lo ^ (k.hi * 0x9e3779b97f4a7c15ULL));
  }
};

using InstantiationMap = core::InternMap<CacheHashKey, Type*, CacheHashKeyHash>;
using ConstituentMap = ankerl::unordered_dense::map<Type*, Type*>;

// Ids
using TypeId = uint32_t;
using SignatureId = uint32_t;

// Enums from types.go

enum class SignatureKind : int32_t {
  Call = 0,
  Construct = 1,
};

enum class IndexKind : int32_t {
  String = 0,
  Number = 1,
};

enum class MemberOverrideStatus : int32_t {
  None = 0,
  NeedsOverride = 1,
  HasInvalidOverride = 2,
};

enum class ContextFlags : uint32_t {
  None = 0,
  Signature = 1U << 0,
  NoConstraints = 1U << 1,
  IgnoreNodeInferences = 1U << 2,
  SkipBindingPatterns = 1U << 3,
};
TSPP_BITMASK(ContextFlags)

enum class TypeFormatFlags : uint32_t {
  None = 0,
  NoTruncation = 1U << 0,
  WriteArrayAsGenericType = 1U << 1,
  GenerateNamesForShadowedTypeParams = 1U << 2,
  UseStructuralFallback = 1U << 3,
  WriteTypeArgumentsOfSignature = 1U << 5,
  UseFullyQualifiedType = 1U << 6,
  SuppressAnyReturnType = 1U << 8,
  MultilineObjectLiterals = 1U << 10,
  WriteClassExpressionAsTypeLiteral = 1U << 11,
  UseTypeOfFunction = 1U << 12,
  OmitParameterModifiers = 1U << 13,
  UseAliasDefinedOutsideCurrentScope = 1U << 14,
  AddUndefined = 1U << 17,
  WriteArrowStyleSignature = 1U << 18,
  InArrayType = 1U << 19,
  AllowUniqueESSymbolType = 1U << 20,
  InElementType = 1U << 21,
  InFirstTypeArgument = 1U << 22,
  InTypeAlias = 1U << 23,
  OmitThisParameter = 1U << 25,
  WriteCallStyleSignature = 1U << 27,
  UseSingleQuotesForStringLiteralType = 1U << 28,
  NoTypeReduction = 1U << 29,
  UseInstantiationExpressions = 1U << 30,
};
TSPP_BITMASK(TypeFormatFlags)

enum class SymbolFormatFlags : uint32_t {
  None = 0,
  WriteTypeParametersOrArguments = 1U << 0,
  UseOnlyExternalAliasing = 1U << 1,
  AllowAnyNodeKind = 1U << 2,
  UseAliasDefinedOutsideCurrentScope = 1U << 3,
  WriteComputedProps = 1U << 4,
  DoNotIncludeSymbolChain = 1U << 5,
};
TSPP_BITMASK(SymbolFormatFlags)

enum class ExternalEmitHelpers : uint32_t {
  None = 0,
  Rest = 1U << 0,
  Decorate = 1U << 1,
  Metadata = 1U << 2,
  Param = 1U << 3,
  Awaiter = 1U << 4,
  Await = 1U << 5,
  AsyncGenerator = 1U << 6,
  AsyncDelegator = 1U << 7,
  AsyncValues = 1U << 8,
  ExportStar = 1U << 9,
  ImportStar = 1U << 10,
  ImportDefault = 1U << 11,
  MakeTemplateObject = 1U << 12,
  ClassPrivateFieldGet = 1U << 13,
  ClassPrivateFieldSet = 1U << 14,
  ClassPrivateFieldIn = 1U << 15,
  SetFunctionName = 1U << 16,
  PropKey = 1U << 17,
  AddDisposableResourceAndDisposeResources = 1U << 18,
  RewriteRelativeImportExtension = 1U << 19,
  ESDecorateAndRunInitializers = Decorate,

  FirstEmitHelper = Rest,
  LastEmitHelper = RewriteRelativeImportExtension,

  // Helpers included by ES2017 for..await..of
  ForAwaitOfIncludes = AsyncValues,

  // Helpers included by ES2017 async generators
  AsyncGeneratorIncludes = Await | AsyncGenerator,

  // Helpers included by yield* in ES2017 async generators
  AsyncDelegatorIncludes = Await | AsyncDelegator | AsyncValues,
};
TSPP_BITMASK(ExternalEmitHelpers)

inline constexpr std::string_view externalHelpersModuleNameText = "tslib";

enum class CheckMode : uint32_t {
  Normal = 0,
  Contextual = 1U << 0,
  Inferential = 1U << 1,
  SkipContextSensitive = 1U << 2,
  SkipGenericFunctions = 1U << 3,
  IsForSignatureHelp = 1U << 4,
  RestBindingElement = 1U << 5,
  TypeOnly = 1U << 6,
  ForceTuple = 1U << 7,
};
TSPP_BITMASK(CheckMode)

enum class UnionReduction : int32_t {
  None = 0,
  Literal = 1,
  Subtype = 2,
};

enum class IntersectionFlags : uint32_t {
  None = 0,
  NoSupertypeReduction = 1U << 0,
  NoConstraintReduction = 1U << 1,
};
TSPP_BITMASK(IntersectionFlags)

enum class ExhaustiveState : uint8_t {
  Unknown = 0,
  Computing = 1,
  False = 2,
  True = 3,
};

enum class MembersOrExportsResolutionKind : int32_t {
  ResolvedExports = 0,
  ResolvedMembers = 1,
};

enum class VarianceFlags : uint32_t {
  Invariant = 0,
  Covariant = 1U << 0,
  Contravariant = 1U << 1,
  Bivariant = Covariant | Contravariant,
  Independent = 1U << 2,
  VarianceMask = Invariant | Covariant | Contravariant | Independent,
  Unmeasurable = 1U << 3,
  Unreliable = 1U << 4,
  AllowsStructuralFallback = Unmeasurable | Unreliable,
};
TSPP_BITMASK(VarianceFlags)

enum class AccessFlags : uint32_t {
  None = 0,
  IncludeUndefined = 1U << 0,
  NoIndexSignatures = 1U << 1,
  Writing = 1U << 2,
  CacheSymbol = 1U << 3,
  AllowMissing = 1U << 4,
  ExpressionPosition = 1U << 5,
  ReportDeprecated = 1U << 6,
  SuppressNoImplicitAnyError = 1U << 7,
  Contextual = 1U << 8,
  Persistent = IncludeUndefined,
};
TSPP_BITMASK(AccessFlags)

enum class NodeCheckFlags : uint32_t {
  None = 0,
  TypeChecked = 1U << 0,
  ContextChecked = 1U << 6,
  EnumValuesComputed = 1U << 10,
  AssignmentsMarked = 1U << 17,
  ContainsClassWithPrivateIdentifiers = 1U << 20,
  ContainsSuperPropertyInStaticInitializer = 1U << 21,
  InCheckIdentifier = 1U << 22,
  InitializerIsUndefined = 1U << 24,
  InitializerIsUndefinedComputed = 1U << 25,
};
TSPP_BITMASK(NodeCheckFlags)

// Note: numeric values of TypeFlags determine CompareTypes ordering and union constituent order.
enum class TypeFlags : uint32_t {
  None = 0,
  Any = 1U << 0,
  Unknown = 1U << 1,
  Undefined = 1U << 2,
  Null = 1U << 3,
  Void = 1U << 4,
  String = 1U << 5,
  Number = 1U << 6,
  BigInt = 1U << 7,
  Boolean = 1U << 8,
  ESSymbol = 1U << 9,
  StringLiteral = 1U << 10,
  NumberLiteral = 1U << 11,
  BigIntLiteral = 1U << 12,
  BooleanLiteral = 1U << 13,
  UniqueESSymbol = 1U << 14,
  EnumLiteral = 1U << 15,
  Enum = 1U << 16,
  NonPrimitive = 1U << 17,
  Never = 1U << 18,
  TypeParameter = 1U << 19,
  Object = 1U << 20,
  Index = 1U << 21,
  TemplateLiteral = 1U << 22,
  StringMapping = 1U << 23,
  Substitution = 1U << 24,
  IndexedAccess = 1U << 25,
  Conditional = 1U << 26,
  Union = 1U << 27,
  Intersection = 1U << 28,
  Reserved1 = 1U << 29,
  Reserved2 = 1U << 30,
  Reserved3 = 1U << 31,

  AnyOrUnknown = Any | Unknown,
  Nullable = Undefined | Null,
  Literal = StringLiteral | NumberLiteral | BigIntLiteral | BooleanLiteral,
  Unit = Enum | Literal | UniqueESSymbol | Nullable,
  Freshable = Enum | Literal,
  StringOrNumberLiteral = StringLiteral | NumberLiteral,
  StringOrNumberLiteralOrUnique = StringLiteral | NumberLiteral | UniqueESSymbol,
  DefinitelyFalsy = StringLiteral | NumberLiteral | BigIntLiteral | BooleanLiteral | Void | Undefined | Null,
  PossiblyFalsy = DefinitelyFalsy | String | Number | BigInt | Boolean,
  Intrinsic = Any | Unknown | String | Number | BigInt | ESSymbol | Void | Undefined | Null | Never | NonPrimitive,
  StringLike = String | StringLiteral | TemplateLiteral | StringMapping,
  NumberLike = Number | NumberLiteral | Enum,
  BigIntLike = BigInt | BigIntLiteral,
  BooleanLike = Boolean | BooleanLiteral,
  EnumLike = Enum | EnumLiteral,
  ESSymbolLike = ESSymbol | UniqueESSymbol,
  VoidLike = Void | Undefined,
  Primitive = StringLike | NumberLike | BigIntLike | BooleanLike | EnumLike | ESSymbolLike | VoidLike | Null,
  DefinitelyNonNullable =
      StringLike | NumberLike | BigIntLike | BooleanLike | EnumLike | ESSymbolLike | Object | NonPrimitive,
  DisjointDomains = NonPrimitive | StringLike | NumberLike | BigIntLike | BooleanLike | ESSymbolLike | VoidLike | Null,
  UnionOrIntersection = Union | Intersection,
  StructuredType = Object | Union | Intersection,
  TypeVariable = TypeParameter | IndexedAccess,
  InstantiableNonPrimitive = TypeVariable | Conditional | Substitution,
  InstantiablePrimitive = Index | TemplateLiteral | StringMapping,
  Instantiable = InstantiableNonPrimitive | InstantiablePrimitive,
  StructuredOrInstantiable = StructuredType | Instantiable,
  ObjectFlagsType = Any | Nullable | Never | Object | Union | Intersection,
  Simplifiable = IndexedAccess | Conditional | Index,
  Singleton =
      Any | Unknown | String | Number | Boolean | BigInt | ESSymbol | Void | Undefined | Null | Never | NonPrimitive,
  Narrowable = Any | Unknown | StructuredOrInstantiable | StringLike | NumberLike | BigIntLike | BooleanLike |
               ESSymbol | UniqueESSymbol | NonPrimitive,
  IncludesMask = Any | Unknown | Primitive | Never | Object | Union | Intersection | NonPrimitive | TemplateLiteral |
                 StringMapping,
  IncludesMissingType = TypeParameter,
  IncludesNonWideningType = Index,
  IncludesWildcard = IndexedAccess,
  IncludesEmptyObject = Conditional,
  IncludesInstantiable = Substitution,
  IncludesConstrainedTypeVariable = Reserved1,
  IncludesError = Reserved2,
  NotPrimitiveUnion = Any | Unknown | Void | Never | Object | Intersection | IncludesInstantiable,
};
TSPP_BITMASK(TypeFlags)

enum class ObjectFlags : uint32_t {
  None = 0,
  Class = 1U << 0,
  Interface = 1U << 1,
  Reference = 1U << 2,
  Tuple = 1U << 3,
  Anonymous = 1U << 4,
  Mapped = 1U << 5,
  Instantiated = 1U << 6,
  ObjectLiteral = 1U << 7,
  EvolvingArray = 1U << 8,
  ObjectLiteralPatternWithComputedProperties = 1U << 9,
  ReverseMapped = 1U << 10,
  JsxAttributes = 1U << 11,
  JSLiteral = 1U << 12,
  FreshLiteral = 1U << 13,
  ArrayLiteral = 1U << 14,
  PrimitiveUnion = 1U << 15,
  ContainsWideningType = 1U << 16,
  ContainsObjectOrArrayLiteral = 1U << 17,
  NonInferrableType = 1U << 18,
  CouldContainTypeVariablesComputed = 1U << 19,
  CouldContainTypeVariables = 1U << 20,
  MembersResolved = 1U << 21,

  ClassOrInterface = Class | Interface,
  RequiresWidening = ContainsWideningType | ContainsObjectOrArrayLiteral,
  PropagatingFlags = ContainsWideningType | ContainsObjectOrArrayLiteral | NonInferrableType,
  InstantiatedMapped = Mapped | Instantiated,
  ContainsSpread = 1U << 22,
  ObjectRestType = 1U << 23,
  InstantiationExpressionType = 1U << 24,
  SingleSignatureType = 1U << 25,
  IsClassInstanceClone = 1U << 26,
  ObjectTypeKindMask = ClassOrInterface | Reference | Tuple | Anonymous | Mapped | ReverseMapped | EvolvingArray |
                       InstantiationExpressionType | SingleSignatureType,
  IdenticalBaseTypeCalculated = 1U << 27,
  IdenticalBaseTypeExists = 1U << 28,
  FromTypeNode = 1U << 29,
  IsGenericTypeComputed = 1U << 22,
  IsGenericObjectType = 1U << 23,
  IsGenericIndexType = 1U << 24,
  IsGenericType = IsGenericObjectType | IsGenericIndexType,
  ContainsIntersections = 1U << 25,
  IsUnknownLikeUnionComputed = 1U << 26,
  IsUnknownLikeUnion = 1U << 27,
  IsUniformEnumComputed = 1U << 28,
  IsUniformEnum = 1U << 29,
  IsNeverIntersectionComputed = 1U << 25,
  IsNeverIntersection = 1U << 26,
  IsConstrainedTypeVariable = 1U << 27,
  // tspp, not tsgo: a type's resolved members are claimed by one task, then complete. Other tasks on other threads
  // read them only once complete; MembersResolved, set before the members are filled, means that only to the claimer.
  MembersClaimed = 1U << 30,
  MembersComplete = 1U << 31,
};
TSPP_BITMASK(ObjectFlags)

enum class ElementFlags : uint32_t {
  None = 0,
  Required = 1U << 0,
  Optional = 1U << 1,
  Rest = 1U << 2,
  Variadic = 1U << 3,
  Fixed = Required | Optional,
  Variable = Rest | Variadic,
  NonRequired = Optional | Rest | Variadic,
  NonRest = Required | Optional | Variadic,
};
TSPP_BITMASK(ElementFlags)

enum class IndexFlags : uint32_t {
  None = 0,
  StringsOnly = 1U << 0,
  NoIndexSignatures = 1U << 1,
  NoReducibleCheck = 1U << 2,
};
TSPP_BITMASK(IndexFlags)

enum class SignatureFlags : uint32_t {
  None = 0,
  HasRestParameter = 1U << 0,
  HasLiteralTypes = 1U << 1,
  Construct = 1U << 2,
  Abstract = 1U << 3,
  IsInnerCallChain = 1U << 4,
  IsOuterCallChain = 1U << 5,
  IsUntypedSignatureInJSFile = 1U << 6,
  IsNonInferrable = 1U << 7,
  IsSignatureCandidateForOverloadFailure = 1U << 8,
  NoTypePredicate = 1U << 9,
  Prelude = 1U << 31,
  PropagatingFlags = HasRestParameter | HasLiteralTypes | Construct | Abstract | IsUntypedSignatureInJSFile |
                     IsSignatureCandidateForOverloadFailure,
  CallChainFlags = IsInnerCallChain | IsOuterCallChain,
};
TSPP_BITMASK(SignatureFlags)

enum class TypePredicateKind : int32_t {
  This = 0,
  Identifier = 1,
  AssertsThis = 2,
  AssertsIdentifier = 3,
};

enum class Ternary : int8_t {
  False = 0,
  Unknown = 1,
  Maybe = 3,
  True = -1,
};
TSPP_BITMASK(Ternary)

enum class TypeFacts : uint32_t {
  None = 0,
  TypeofEQString = 1U << 0,
  TypeofEQNumber = 1U << 1,
  TypeofEQBigInt = 1U << 2,
  TypeofEQBoolean = 1U << 3,
  TypeofEQSymbol = 1U << 4,
  TypeofEQObject = 1U << 5,
  TypeofEQFunction = 1U << 6,
  TypeofEQHostObject = 1U << 7,
  TypeofNEString = 1U << 8,
  TypeofNENumber = 1U << 9,
  TypeofNEBigInt = 1U << 10,
  TypeofNEBoolean = 1U << 11,
  TypeofNESymbol = 1U << 12,
  TypeofNEObject = 1U << 13,
  TypeofNEFunction = 1U << 14,
  TypeofNEHostObject = 1U << 15,
  EQUndefined = 1U << 16,
  EQNull = 1U << 17,
  EQUndefinedOrNull = 1U << 18,
  NEUndefined = 1U << 19,
  NENull = 1U << 20,
  NEUndefinedOrNull = 1U << 21,
  Truthy = 1U << 22,
  Falsy = 1U << 23,
  IsUndefined = 1U << 24,
  IsNull = 1U << 25,
  IsUndefinedOrNull = IsUndefined | IsNull,
  All = (1U << 27) - 1,

  BaseStringStrictFacts = TypeofEQString | TypeofNENumber | TypeofNEBigInt | TypeofNEBoolean | TypeofNESymbol |
                          TypeofNEObject | TypeofNEFunction | TypeofNEHostObject | NEUndefined | NENull |
                          NEUndefinedOrNull,
  BaseStringFacts = BaseStringStrictFacts | EQUndefined | EQNull | EQUndefinedOrNull | Falsy,
  StringStrictFacts = BaseStringStrictFacts | Truthy | Falsy,
  StringFacts = BaseStringFacts | Truthy,
  EmptyStringStrictFacts = BaseStringStrictFacts | Falsy,
  EmptyStringFacts = BaseStringFacts,
  NonEmptyStringStrictFacts = BaseStringStrictFacts | Truthy,
  NonEmptyStringFacts = BaseStringFacts | Truthy,

  BaseNumberStrictFacts = TypeofEQNumber | TypeofNEString | TypeofNEBigInt | TypeofNEBoolean | TypeofNESymbol |
                          TypeofNEObject | TypeofNEFunction | TypeofNEHostObject | NEUndefined | NENull |
                          NEUndefinedOrNull,
  BaseNumberFacts = BaseNumberStrictFacts | EQUndefined | EQNull | EQUndefinedOrNull | Falsy,
  NumberStrictFacts = BaseNumberStrictFacts | Truthy | Falsy,
  NumberFacts = BaseNumberFacts | Truthy,
  ZeroNumberStrictFacts = BaseNumberStrictFacts | Falsy,
  ZeroNumberFacts = BaseNumberFacts,
  NonZeroNumberStrictFacts = BaseNumberStrictFacts | Truthy,
  NonZeroNumberFacts = BaseNumberFacts | Truthy,

  BaseBigIntStrictFacts = TypeofEQBigInt | TypeofNEString | TypeofNENumber | TypeofNEBoolean | TypeofNESymbol |
                          TypeofNEObject | TypeofNEFunction | TypeofNEHostObject | NEUndefined | NENull |
                          NEUndefinedOrNull,
  BaseBigIntFacts = BaseBigIntStrictFacts | EQUndefined | EQNull | EQUndefinedOrNull | Falsy,
  BigIntStrictFacts = BaseBigIntStrictFacts | Truthy | Falsy,
  BigIntFacts = BaseBigIntFacts | Truthy,
  ZeroBigIntStrictFacts = BaseBigIntStrictFacts | Falsy,
  ZeroBigIntFacts = BaseBigIntFacts,
  NonZeroBigIntStrictFacts = BaseBigIntStrictFacts | Truthy,
  NonZeroBigIntFacts = BaseBigIntFacts | Truthy,

  BaseBooleanStrictFacts = TypeofEQBoolean | TypeofNEString | TypeofNENumber | TypeofNEBigInt | TypeofNESymbol |
                           TypeofNEObject | TypeofNEFunction | TypeofNEHostObject | NEUndefined | NENull |
                           NEUndefinedOrNull,
  BaseBooleanFacts = BaseBooleanStrictFacts | EQUndefined | EQNull | EQUndefinedOrNull | Falsy,
  BooleanStrictFacts = BaseBooleanStrictFacts | Truthy | Falsy,
  BooleanFacts = BaseBooleanFacts | Truthy,
  FalseStrictFacts = BaseBooleanStrictFacts | Falsy,
  FalseFacts = BaseBooleanFacts,
  TrueStrictFacts = BaseBooleanStrictFacts | Truthy,
  TrueFacts = BaseBooleanFacts | Truthy,

  SymbolStrictFacts = TypeofEQSymbol | TypeofNEString | TypeofNENumber | TypeofNEBigInt | TypeofNEBoolean |
                      TypeofNEObject | TypeofNEFunction | TypeofNEHostObject | NEUndefined | NENull |
                      NEUndefinedOrNull | Truthy,
  SymbolFacts = SymbolStrictFacts | EQUndefined | EQNull | EQUndefinedOrNull | Falsy,
  ObjectStrictFacts = TypeofEQObject | TypeofEQHostObject | TypeofNEString | TypeofNENumber | TypeofNEBigInt |
                      TypeofNEBoolean | TypeofNESymbol | TypeofNEFunction | NEUndefined | NENull | NEUndefinedOrNull |
                      Truthy,
  ObjectFacts = ObjectStrictFacts | EQUndefined | EQNull | EQUndefinedOrNull | Falsy,
  FunctionStrictFacts = TypeofEQFunction | TypeofEQHostObject | TypeofNEString | TypeofNENumber | TypeofNEBigInt |
                        TypeofNEBoolean | TypeofNESymbol | TypeofNEObject | NEUndefined | NENull | NEUndefinedOrNull |
                        Truthy,
  FunctionFacts = FunctionStrictFacts | EQUndefined | EQNull | EQUndefinedOrNull | Falsy,
  VoidFacts = TypeofNEString | TypeofNENumber | TypeofNEBigInt | TypeofNEBoolean | TypeofNESymbol | TypeofNEObject |
              TypeofNEFunction | TypeofNEHostObject | EQUndefined | EQUndefinedOrNull | NENull | Falsy,
  UndefinedFacts = VoidFacts | IsUndefined,
  NullFacts = TypeofEQObject | TypeofNEString | TypeofNENumber | TypeofNEBigInt | TypeofNEBoolean | TypeofNESymbol |
              TypeofNEFunction | TypeofNEHostObject | EQNull | EQUndefinedOrNull | NEUndefined | Falsy | IsNull,
  EmptyObjectStrictFacts = All & ~(EQUndefined | EQNull | EQUndefinedOrNull | IsUndefinedOrNull),
  EmptyObjectFacts = All & ~IsUndefinedOrNull,
  UnknownFacts = All & ~IsUndefinedOrNull,
  AllTypeofNE = TypeofNEString | TypeofNENumber | TypeofNEBigInt | TypeofNEBoolean | TypeofNESymbol | TypeofNEObject |
                TypeofNEFunction | NEUndefined,
  OrFactsMask = TypeofEQFunction | TypeofNEObject,
  AndFactsMask = All & ~OrFactsMask,
};
TSPP_BITMASK(TypeFacts)

enum class WideningKind : int32_t {
  Normal = 0,
  FunctionReturn = 1,
  GeneratorNext = 2,
  GeneratorYield = 3,
};

enum class AssignmentKind : int32_t {
  None = 0,
  Definite = 1,
  Compound = 2,
};

enum class PredicateSemantics : uint32_t {
  None = 0,
  Always = 1U << 0,
  Never = 1U << 1,
  Sometimes = Always | Never,
};
TSPP_BITMASK(PredicateSemantics)

enum class TypeSystemPropertyName : uint8_t {
  Type = 0,
  DeclaredType,
  ResolvedTypeArguments,
  ResolvedBaseTypes,
  ResolvedBaseConstructorType,
  ResolvedReturnType,
  ResolvedBaseConstraint,
  InitializerIsUndefined,
  WriteType,
  AliasTarget,
};

// Go RecursionId: an object identity (a node, symbol, or type) shared among instantiations of a type.
using RecursionId = const void*;

// baseConstraintFrame records a type's recursion identity and type ID on the getResolvedBaseConstraint stack.
struct BaseConstraintFrame {
  RecursionId identity;
  TypeId id;
};

using TypeSystemEntity = std::variant<std::monostate, ast::Symbol*, Type*, Signature*, ast::Node*>;

struct TypeResolution {
  TypeSystemEntity target;
  TypeSystemPropertyName propertyName = TypeSystemPropertyName::Type;
  bool result = true;
};

enum class IntersectionState : uint32_t {
  None = 0,
  Source = 1U << 0,
  Target = 1U << 1,
};
TSPP_BITMASK(IntersectionState)

enum class RecursionFlags : uint32_t {
  None = 0,
  Source = 1U << 0,
  Target = 1U << 1,
  Both = Source | Target,
};
TSPP_BITMASK(RecursionFlags)

enum class ExpandingFlags : uint8_t {
  None = 0,
  Source = 1U << 0,
  Target = 1U << 1,
  Both = Source | Target,
};
TSPP_BITMASK(ExpandingFlags)

enum class RelationComparisonResult : uint32_t {
  None = 0,
  Succeeded = 1U << 0,
  Failed = 1U << 1,
  ReportsUnmeasurable = 1U << 3,
  ReportsUnreliable = 1U << 4,
  ComplexityOverflow = 1U << 5,
  ReportsMask = ReportsUnmeasurable | ReportsUnreliable,
  Overflow = ComplexityOverflow,
};
TSPP_BITMASK(RelationComparisonResult)

struct Relation {
  ankerl::unordered_dense::map<CacheHashKey, RelationComparisonResult, CacheHashKeyHash> results;

  RelationComparisonResult get(CacheHashKey key) const {
    auto it = results.find(key);
    return it == results.end() ? RelationComparisonResult::None : it->second;
  }
  void set(CacheHashKey key, RelationComparisonResult result) { results[key] = result; }
  size_t size() const { return results.size(); }
};

enum class SignatureCheckMode : uint32_t {
  None = 0,
  BivariantCallback = 1U << 0,
  StrictCallback = 1U << 1,
  Callback = BivariantCallback | StrictCallback,
  StrictArity = 1U << 2,
  StrictTopSignature = 1U << 3,
  IgnoreReturnTypes = 1U << 4,
};
TSPP_BITMASK(SignatureCheckMode)

enum class MinArgumentCountFlags : uint32_t {
  None = 0,
  StrongArityForUntypedJS = 1U << 0,
  VoidIsNonOptional = 1U << 1,
};
TSPP_BITMASK(MinArgumentCountFlags)

enum class DeclarationMeaning : uint8_t {
  None = 0,
  GetAccessor = 1U << 0,
  SetAccessor = 1U << 1,
  PropertyAssignment = 1U << 2,
  Method = 1U << 3,
  GetOrSetAccessor = GetAccessor | SetAccessor,
};
TSPP_BITMASK(DeclarationMeaning)

enum class CachedTypeKind : uint8_t {
  Widened = 0,
  LiteralUnionBaseType,
  NonDistributedConditionalType,
  RegularObjectLiteral,
  ApparentType,
  DefaultOnlyType,
  SyntheticType,
  EquivalentBaseType,
  ArrayLiteralType,
  EvolvingArrayType,
  IndexType,
  StringIndexType,
  IndexedAccessForReading,
  IndexedAccessForWriting,
  DecoratorContext,
  DecoratorContextStatic,
  DecoratorContextPrivate,
  DecoratorContextPrivateStatic,
  PermissiveInstantiation,
  RestrictiveInstantiation,
  RestrictiveTypeParameter,
  SimplifiedConditionalTypeForReading,
  SimplifiedConditionalTypeForWriting,
  AwaitedType,
  PromisedTypeOfPromise,
};

struct CachedTypeKey {
  CachedTypeKind kind = CachedTypeKind::Widened;
  TypeId typeId = 0;

  friend bool operator==(CachedTypeKey a, CachedTypeKey b) = default;
};

struct CachedTypeKeyHash {
  using is_avalanching = void;
  uint64_t operator()(CachedTypeKey k) const noexcept {
    return ankerl::unordered_dense::hash<uint64_t>{}((uint64_t{static_cast<uint8_t>(k.kind)} << 32) | k.typeId);
  }
};

enum class TypeKind : uint8_t {
  Intrinsic = 0,
  Literal,
  UniqueESSymbol,
  // ConstrainedType subtypes
  TypeParameter,
  Index,
  IndexedAccess,
  TemplateLiteral,
  StringMapping,
  Substitution,
  Conditional,
  // StructuredType subtypes
  // ObjectType subtypes
  Object,
  TypeReference,
  Interface,
  Tuple,
  InstantiationExpression,
  Mapped,
  ReverseMapped,
  EvolvingArray,
  // UnionOrIntersectionType subtypes
  Union,
  Intersection,
};

// Arena-friendly bigint literal value (mirrors jsnum::PseudoBigInt without std::string heap ownership).
struct BigIntValue {
  bool negative = false;
  std::string_view base10Value;

  int compare(const BigIntValue& other) const;
  jsnum::PseudoBigInt toPseudoBigInt() const { return {negative, std::string(base10Value)}; }
  friend bool operator==(BigIntValue a, BigIntValue b) = default;
};

using LiteralValue = std::variant<std::monostate, std::string_view, jsnum::Number, bool, BigIntValue>;

// TypeAlias

struct TypeAlias {
  ast::Symbol* symbol = nullptr;
  std::span<Type* const> typeArguments;

  ast::Symbol* getSymbol() const { return symbol; }
  std::span<Type* const> getTypeArguments() const { return typeArguments; }
};

inline ast::Symbol* aliasSymbol(const TypeAlias* a) { return a == nullptr ? nullptr : a->symbol; }
inline std::span<Type* const> aliasTypeArguments(const TypeAlias* a) {
  return a == nullptr ? std::span<Type* const>{} : a->typeArguments;
}

// Type header (32 bytes, half a cache line).
struct Type {
  TypeFlags flags = TypeFlags::None;
  ObjectFlags objectFlags = ObjectFlags::None;
  TypeId id = 0;
  TypeKind kind = TypeKind::Intrinsic;
  // Whether checkers read this type's lazy fields from overlays of their own: every checker for a frozen prelude
  // type (kPreludeOverlay, set by CheckerPrelude::freeze()), and the task that resolved some of them privately
  // (kPrivateOverlay, set by that task, which keeps the overlay). Uses a padding byte so sizeof(Type) stays 32.
  uint8_t overlayBits = 0;
  // Object flags set after the type was created (MembersResolved and the "computed" caches, all within bits 19-29),
  // shifted down by kLazyObjectFlagsShift. Store-mode tasks on several threads may set them at once, so they live
  // apart from objectFlags, which is written only before the type is shared. Uses the last padding bytes.
  std::atomic<uint16_t> lazyObjectFlags{0};
  ast::Symbol* symbol = nullptr;
  TypeAlias* alias = nullptr;

  static constexpr uint8_t kPreludeOverlay = 1;
  static constexpr uint8_t kPrivateOverlay = 2;
  uint8_t loadOverlayBits() const {
    return std::atomic_ref(const_cast<uint8_t&>(overlayBits)).load(std::memory_order_relaxed);
  }
  bool isPrelude() const { return (loadOverlayBits() & kPreludeOverlay) != 0; }
  static constexpr unsigned kLazyObjectFlagsShift = 19;
  // Lazy-word bits past the last ObjectFlags bit: a union's key property name and constituent map, claimed by one task
  // and then complete.
  static constexpr uint16_t kKeyPropertyClaimedBit = uint16_t{1} << 13;
  static constexpr uint16_t kKeyPropertyCompleteBit = uint16_t{1} << 14;
  // The same two bits claim other groups on kinds of type that are never unions: a deferred type reference's
  // arguments, and a class or interface's (or tuple's) base types.
  static constexpr uint16_t kTypeArgumentsClaimedBit = kKeyPropertyClaimedBit;
  static constexpr uint16_t kTypeArgumentsCompleteBit = kKeyPropertyCompleteBit;
  static constexpr uint16_t kBaseTypesClaimedBit = kKeyPropertyClaimedBit;
  static constexpr uint16_t kBaseTypesCompleteBit = kKeyPropertyCompleteBit;
  // A union or intersection's resolved property list, published by the first task to finish it.
  static constexpr uint16_t kUnionPropertiesCompleteBit = uint16_t{1} << 15;
  static constexpr ObjectFlags kLazyObjectFlagsMask =
      static_cast<ObjectFlags>(uint32_t{0xffff} << kLazyObjectFlagsShift);
  // Every object flag: those set at creation and those set lazily.
  ObjectFlags allObjectFlags() const {
    return objectFlags |
           static_cast<ObjectFlags>(uint32_t{lazyObjectFlags.load(std::memory_order_relaxed)} << kLazyObjectFlagsShift);
  }

  TypeId getId() const { return id; }
  TypeFlags getFlags() const { return flags; }
  ObjectFlags getObjectFlags() const { return objectFlags; }
  ast::Symbol* getSymbol() const { return symbol; }
  TypeAlias* getAlias() const { return alias; }

  // Concrete casts (assert kind matches).
  IntrinsicType* asIntrinsicType();
  LiteralType* asLiteralType();
  UniqueESSymbolType* asUniqueESSymbolType();
  TupleType* asTupleType();
  InstantiationExpressionType* asInstantiationExpressionType();
  MappedType* asMappedType();
  ReverseMappedType* asReverseMappedType();
  EvolvingArrayType* asEvolvingArrayType();
  TypeParameter* asTypeParameter();
  UnionType* asUnionType();
  IntersectionType* asIntersectionType();
  IndexType* asIndexType();
  IndexedAccessType* asIndexedAccessType();
  TemplateLiteralType* asTemplateLiteralType();
  StringMappingType* asStringMappingType();
  SubstitutionType* asSubstitutionType();
  ConditionalType* asConditionalType();

  // Base-category casts (return nullptr if not in range).
  ConstrainedType* asConstrainedType();
  StructuredType* asStructuredType();
  ObjectType* asObjectType();
  TypeReference* asTypeReference();
  InterfaceType* asInterfaceType();
  UnionOrIntersectionType* asUnionOrIntersectionType();

  // Common accessors matching types.go.
  Type* target();
  TypeMapper* mapper();
  std::span<Type* const> types();
  std::span<Type* const> distributed(Type*& singleSlot);
  InterfaceType* targetInterfaceType();
  TupleType* targetTupleType();

  bool isUnion() const { return core::hasFlag(flags, TypeFlags::Union); }
  bool isString() const { return core::hasFlag(flags, TypeFlags::String); }
  bool isIntersection() const { return core::hasFlag(flags, TypeFlags::Intersection); }
  bool isStringLiteral() const { return core::hasFlag(flags, TypeFlags::StringLiteral); }
  bool isNumberLiteral() const { return core::hasFlag(flags, TypeFlags::NumberLiteral); }
  bool isBigIntLiteral() const { return core::hasFlag(flags, TypeFlags::BigIntLiteral); }
  bool isEnumLiteral() const { return core::hasFlag(flags, TypeFlags::EnumLiteral); }
  bool isBooleanLike() const { return core::hasFlag(flags, TypeFlags::BooleanLike); }
  bool isStringLike() const { return core::hasFlag(flags, TypeFlags::StringLike); }
  bool isClass() const { return core::hasFlag(objectFlags, ObjectFlags::Class); }
  bool isTypeParameter() const { return core::hasFlag(flags, TypeFlags::TypeParameter); }
  bool isIndex() const { return core::hasFlag(flags, TypeFlags::Index); }
};

static_assert(sizeof(Type) == 32, "Type header must stay 32 bytes (half a cache line)");
static_assert(std::is_trivially_destructible_v<Type>);

struct TypeBase : Type {
  Type* asType() { return this; }
};

struct IntrinsicType : TypeBase {
  std::string_view intrinsicName;
};

struct LiteralType : TypeBase {
  LiteralValue value;
  Type* freshType = nullptr;
  Type* regularType = nullptr;
};

struct UniqueESSymbolType : TypeBase {
  std::string_view name;
};

// ConstrainedType: base of types with a lazily computed base constraint (D2: accessed via Checker accessors).
struct ConstrainedType : TypeBase {
  Type* resolvedBaseConstraint = nullptr;
};

struct StructuredTypeExtra {
  std::span<Signature* const> signatures;  // call + construct
  int32_t callSignatureCount = 0;
  std::span<IndexInfo* const> indexInfos;
  Type* objectTypeWithoutAbstractConstructSignatures = nullptr;
};

struct StructuredType : ConstrainedType {
  ast::SymbolTable* members = nullptr;
  std::span<ast::Symbol*> properties;
  StructuredTypeExtra* extra = nullptr;
};

struct ObjectType : StructuredType {
  Type* target = nullptr;
  StoredMapper mapper;
  InstantiationMap* instantiations = nullptr;  // owned by Checker's instantiationMaps_ deque
};

struct MemberLayout {
  uint32_t id = 0;
  uint32_t declaredCount = 0;
  const ast::SymbolTable* members = nullptr;
  std::span<int32_t const> baseIndices;

  // Declared members come first. With a single base all remaining members come from base zero.
  int32_t baseIndex(size_t i) const {
    if (i < declaredCount) {
      return -1;
    }
    return baseIndices.empty() ? 0 : baseIndices[i - declaredCount];
  }

  // Layouts only insert symbols under their own names, so the entries never contain name proxies.
  std::span<ast::Symbol* const> properties() const {
    return members == nullptr ? std::span<ast::Symbol* const>{} : members->rawEntries();
  }
};

struct LazyState {
  MemberLayout* layout = nullptr;
  StoredMapper mapper;
  std::span<Type* const> baseTypes;
  bool propertiesResolved = false;
};

struct TypeReference : ObjectType {
  ast::Node* node = nullptr;
  std::span<Type* const> resolvedTypeArguments;
  LazyState* lazy = nullptr;
};

struct InterfaceType : TypeReference {
  std::span<Type* const> allTypeParameters;  // outer + local + thisType
  int32_t outerTypeParameterCount = 0;
  Type* thisType = nullptr;
  bool baseTypesResolved = false;
  bool declaredMembersResolved = false;
  // Store mode: free, claimed by the task resolving the declared members, or complete. declaredMembersResolved is
  // set before the members are filled, which only the claimer may rely on.
  std::atomic<uint8_t> declaredMembersState{0};
  Type* resolvedBaseConstructorType = nullptr;
  std::span<Type* const> resolvedBaseTypes;
  ast::SymbolTable* declaredMembers = nullptr;
  std::span<Signature* const> declaredCallSignatures;
  std::span<Signature* const> declaredConstructSignatures;
  std::span<IndexInfo* const> declaredIndexInfos;

  std::span<Type* const> outerTypeParameters() const {
    return allTypeParameters.empty() ? std::span<Type* const>{}
                                     : allTypeParameters.subspan(0, static_cast<size_t>(outerTypeParameterCount));
  }
  std::span<Type* const> localTypeParameters() const {
    if (allTypeParameters.empty()) {
      return {};
    }
    return allTypeParameters.subspan(static_cast<size_t>(outerTypeParameterCount),
                                     allTypeParameters.size() - 1 - static_cast<size_t>(outerTypeParameterCount));
  }
  std::span<Type* const> typeParameters() const {
    return allTypeParameters.empty() ? std::span<Type* const>{}
                                     : allTypeParameters.subspan(0, allTypeParameters.size() - 1);
  }
};

struct TupleElementInfo {
  ElementFlags flags = ElementFlags::None;
  ast::Node* labeledDeclaration = nullptr;
};

struct TupleType : InterfaceType {
  std::span<TupleElementInfo const> elementInfos;
  int32_t minLength = 0;
  int32_t fixedLength = 0;
  ElementFlags combinedFlags = ElementFlags::None;
  bool readonly = false;
};

struct InstantiationExpressionType : ObjectType {
  ast::Node* node = nullptr;
};

struct MappedType : ObjectType {
  ast::Node* declaration = nullptr;
  Type* typeParameter = nullptr;
  Type* constraintType = nullptr;
  Type* nameType = nullptr;
  Type* templateType = nullptr;
  Type* modifiersType = nullptr;
  Type* resolvedApparentType = nullptr;
  bool containsError = false;
};

struct ReverseMappedType : ObjectType {
  Type* source = nullptr;
  Type* mappedType = nullptr;
  Type* constraintType = nullptr;
};

struct EvolvingArrayType : ObjectType {
  Type* elementType = nullptr;
  Type* finalArrayType = nullptr;
};

struct UnionOrIntersectionType : StructuredType {
  std::span<Type* const> types;
  ast::SymbolTable* propertyCache = nullptr;
  ast::SymbolTable* propertyCacheWithoutFunctionPropertyAugment = nullptr;
  std::span<ast::Symbol* const> resolvedProperties;
};

struct UnionType : UnionOrIntersectionType {
  Type* resolvedReducedType = nullptr;
  Type* regularType = nullptr;
  Type* origin = nullptr;
  std::string_view keyPropertyName;
  ConstituentMap* constituentMap = nullptr;  // owned by Checker's constituentMaps_ deque
};

struct IntersectionType : UnionOrIntersectionType {
  Type* resolvedApparentType = nullptr;
  Type* uniqueLiteralFilledInstantiation = nullptr;
};

struct TypeParameter : ConstrainedType {
  Type* constraint = nullptr;
  Type* target = nullptr;
  StoredMapper mapper;
  bool isThisType = false;
  bool isDistributed = false;
  Type* resolvedDefaultType = nullptr;
  Type* distributedType = nullptr;
};

struct IndexType : ConstrainedType {
  Type* target = nullptr;
  IndexFlags indexFlags = IndexFlags::None;
};

struct IndexedAccessType : ConstrainedType {
  Type* objectType = nullptr;
  Type* indexType = nullptr;
  AccessFlags accessFlags = AccessFlags::None;
  Type* resolvedConstraint = nullptr;
};

struct TemplateLiteralType : ConstrainedType {
  std::span<std::string_view const> texts;
  std::span<Type* const> types;
};

struct StringMappingType : ConstrainedType {
  Type* target = nullptr;
};

struct SubstitutionType : ConstrainedType {
  Type* baseType = nullptr;
  Type* constraint = nullptr;
};

struct ConditionalRoot {
  ast::Node* node = nullptr;
  Type* checkType = nullptr;
  Type* extendsType = nullptr;
  bool isDistributive = false;
  std::span<Type* const> inferTypeParameters;
  std::span<Type* const> outerTypeParameters;
  InstantiationMap* instantiations = nullptr;
  TypeAlias* alias = nullptr;
};

struct ConditionalType : ConstrainedType {
  ConditionalRoot* root = nullptr;
  Type* checkType = nullptr;
  Type* extendsType = nullptr;
  Type* resolvedTrueType = nullptr;
  Type* resolvedFalseType = nullptr;
  Type* resolvedInferredTrueType = nullptr;
  Type* resolvedDefaultConstraint = nullptr;
  Type* resolvedConstraintOfDistributive = nullptr;
  StoredMapper mapper;
  StoredMapper combinedMapper;
};

// Signature, TypePredicate, IndexInfo

struct CompositeSignature {
  bool isUnion = false;
  std::span<Signature* const> signatures;
};

struct TypePredicate {
  TypePredicateKind kind = TypePredicateKind::This;
  int32_t parameterIndex = 0;
  std::string_view parameterName;
  Type* t = nullptr;
};

struct SignatureExtra {
  std::span<Type* const> typeParameters;
  ast::Symbol* thisParameter = nullptr;
  TypePredicate* resolvedTypePredicate = nullptr;
  Type* isolatedSignatureType = nullptr;
  CompositeSignature* composite = nullptr;
};

struct Signature {
  SignatureId id = 0;
  SignatureFlags flags = SignatureFlags::None;
  int32_t minArgumentCount = 0;
  int32_t resolvedMinArgumentCount = -1;
  ast::Node* declaration = nullptr;
  std::span<ast::Symbol* const> parameters;
  Type* resolvedReturnType = nullptr;
  Signature* target = nullptr;
  StoredMapper mapper;
  SignatureExtra* extra = nullptr;
  // Store mode: free, claimed by the task resolving the return type, or complete once resolvedReturnType is
  // published (see Checker::getReturnTypeOfSignature).
  std::atomic<uint8_t> returnTypeState{0};
  // SignatureFlags::NoTypePredicate for a signature that is not the frozen prelude's: set after the signature is
  // shared, so it lives apart from flags, which other tasks read at the same time.
  std::atomic<bool> noTypePredicate{false};

  SignatureId getId() const { return id; }
  SignatureFlags getFlags() const { return flags & ~(SignatureFlags::NoTypePredicate | SignatureFlags::Prelude); }
  bool hasRestParameter() const { return core::hasFlag(flags, SignatureFlags::HasRestParameter); }
};

struct IndexInfo {
  Type* keyType = nullptr;
  Type* valueType = nullptr;
  bool isReadonly = false;
  ast::Node* declaration = nullptr;
  ast::Symbol* indexSymbol = nullptr;
  std::span<ast::Node* const> components;
};

// Go LanguageFeatureMinimumTarget: the first target that supports each feature natively.
struct LanguageFeatureMinimumTargetMap {
  core::ScriptTarget exponentiation;
  core::ScriptTarget asyncFunctions;
  core::ScriptTarget forAwaitOf;
  core::ScriptTarget asyncGenerators;
  core::ScriptTarget asyncIteration;
  core::ScriptTarget objectSpreadRest;
  core::ScriptTarget regularExpressionFlagsDotAll;
  core::ScriptTarget bindinglessCatch;
  core::ScriptTarget bigInt;
  core::ScriptTarget nullishCoalesce;
  core::ScriptTarget optionalChaining;
  core::ScriptTarget logicalAssignment;
  core::ScriptTarget topLevelAwait;
  core::ScriptTarget classFields;
  core::ScriptTarget privateNamesAndClassStaticBlocks;
  core::ScriptTarget regularExpressionFlagsHasIndices;
  core::ScriptTarget shebangComments;
  core::ScriptTarget usingAndAwaitUsing;
  core::ScriptTarget classAndClassElementDecorators;
  core::ScriptTarget regularExpressionFlagsUnicodeSets;
};

inline constexpr LanguageFeatureMinimumTargetMap languageFeatureMinimumTarget = {
    .exponentiation = core::ScriptTarget::ES2016,
    .asyncFunctions = core::ScriptTarget::ES2017,
    .forAwaitOf = core::ScriptTarget::ES2018,
    .asyncGenerators = core::ScriptTarget::ES2018,
    .asyncIteration = core::ScriptTarget::ES2018,
    .objectSpreadRest = core::ScriptTarget::ES2018,
    .regularExpressionFlagsDotAll = core::ScriptTarget::ES2018,
    .bindinglessCatch = core::ScriptTarget::ES2019,
    .bigInt = core::ScriptTarget::ES2020,
    .nullishCoalesce = core::ScriptTarget::ES2020,
    .optionalChaining = core::ScriptTarget::ES2020,
    .logicalAssignment = core::ScriptTarget::ES2021,
    .topLevelAwait = core::ScriptTarget::ES2022,
    .classFields = core::ScriptTarget::ES2022,
    .privateNamesAndClassStaticBlocks = core::ScriptTarget::ES2022,
    .regularExpressionFlagsHasIndices = core::ScriptTarget::ES2022,
    .shebangComments = core::ScriptTarget::ESNext,
    .usingAndAwaitUsing = core::ScriptTarget::ESNext,
    .classAndClassElementDecorators = core::ScriptTarget::ESNext,
    .regularExpressionFlagsUnicodeSets = core::ScriptTarget::ESNext,
};

// Verify all arena-allocated checker types stay trivially destructible.
static_assert(std::is_trivially_destructible_v<IntrinsicType>);
static_assert(std::is_trivially_destructible_v<LiteralType>);
static_assert(std::is_trivially_destructible_v<UniqueESSymbolType>);
static_assert(std::is_trivially_destructible_v<ConstrainedType>);
static_assert(std::is_trivially_destructible_v<StructuredType>);
static_assert(std::is_trivially_destructible_v<StructuredTypeExtra>);
static_assert(std::is_trivially_destructible_v<ObjectType>);
static_assert(std::is_trivially_destructible_v<TypeReference>);
static_assert(std::is_trivially_destructible_v<InterfaceType>);
static_assert(std::is_trivially_destructible_v<TupleType>);
static_assert(std::is_trivially_destructible_v<InstantiationExpressionType>);
static_assert(std::is_trivially_destructible_v<MappedType>);
static_assert(std::is_trivially_destructible_v<ReverseMappedType>);
static_assert(std::is_trivially_destructible_v<EvolvingArrayType>);
static_assert(std::is_trivially_destructible_v<UnionOrIntersectionType>);
static_assert(std::is_trivially_destructible_v<UnionType>);
static_assert(std::is_trivially_destructible_v<IntersectionType>);
static_assert(std::is_trivially_destructible_v<TypeParameter>);
static_assert(std::is_trivially_destructible_v<IndexType>);
static_assert(std::is_trivially_destructible_v<IndexedAccessType>);
static_assert(std::is_trivially_destructible_v<TemplateLiteralType>);
static_assert(std::is_trivially_destructible_v<StringMappingType>);
static_assert(std::is_trivially_destructible_v<SubstitutionType>);
static_assert(std::is_trivially_destructible_v<ConditionalRoot>);
static_assert(std::is_trivially_destructible_v<ConditionalType>);
static_assert(std::is_trivially_destructible_v<Signature>);
static_assert(std::is_trivially_destructible_v<SignatureExtra>);
static_assert(std::is_trivially_destructible_v<TypePredicate>);
static_assert(std::is_trivially_destructible_v<IndexInfo>);
static_assert(std::is_trivially_destructible_v<TypeAlias>);

// Link structs (types.go)

struct SymbolReferenceLinks {
  // Any task's check may add a mark while another reads them.
  core::RelaxedFlags<ast::SymbolFlags> referenceKinds;
};

struct ValueSymbolExtra {
  Type* writeType = nullptr;
  Type* nameType = nullptr;
  Type* containingType = nullptr;
};

struct ValueSymbolLinks {
  Type* resolvedType = nullptr;
  ast::Symbol* target = nullptr;
  StoredMapper mapper;
  ValueSymbolExtra* extra = nullptr;
  // Store mode: free, claimed by the task computing resolvedType, or complete once it is published here.
  enum : uint8_t { kFree = 0, kClaimed = 1, kComplete = 2 };
  std::atomic<uint8_t> claim{0};

  ValueSymbolLinks() = default;
  ValueSymbolLinks(const ValueSymbolLinks& o)
      : resolvedType(o.resolvedType), target(o.target), mapper(o.mapper), extra(o.extra) {}
  ValueSymbolLinks& operator=(const ValueSymbolLinks& o) {
    resolvedType = o.resolvedType;
    target = o.target;
    mapper = o.mapper;
    extra = o.extra;
    return *this;
  }

  // Store tasks on several threads may install the extra record and set its fields at once (ensureExtra): reads
  // are acquire loads.
  ValueSymbolExtra* loadExtra() const {
    return std::atomic_ref(const_cast<ValueSymbolExtra*&>(extra)).load(std::memory_order_acquire);
  }
  Type* getWriteType() const { return loadExtraField(&ValueSymbolExtra::writeType); }
  Type* getNameType() const { return loadExtraField(&ValueSymbolExtra::nameType); }
  Type* getContainingType() const { return loadExtraField(&ValueSymbolExtra::containingType); }
  // The extra record, installed once: a task that loses the race uses the winner's.
  ValueSymbolExtra* ensureExtra(core::Arena& arena) {
    if (ValueSymbolExtra* e = loadExtra(); e != nullptr) {
      return e;
    }
    ValueSymbolExtra* fresh = arena.make<ValueSymbolExtra>();
    ValueSymbolExtra* expected = nullptr;
    if (std::atomic_ref(extra).compare_exchange_strong(expected, fresh, std::memory_order_acq_rel,
                                                       std::memory_order_acquire)) {
      return fresh;
    }
    return expected;
  }
  void setExtraField(core::Arena& arena, Type* ValueSymbolExtra::* field, Type* t) {
    std::atomic_ref(ensureExtra(arena)->*field).store(t, std::memory_order_release);
  }

 private:
  Type* loadExtraField(Type* ValueSymbolExtra::* field) const {
    ValueSymbolExtra* e = loadExtra();
    return e == nullptr ? nullptr : std::atomic_ref(e->*field).load(std::memory_order_acquire);
  }
};

struct MappedSymbolLinks {
  Type* keyType = nullptr;
  ast::Symbol* syntheticOrigin = nullptr;
};

struct DeferredSymbolLinks {
  Type* parent = nullptr;
  std::span<Type* const> constituents;
  std::span<Type* const> writeConstituents;
};

struct AliasSymbolLinks {
  ast::Symbol* immediateTarget = nullptr;
  ast::Symbol* aliasTarget = nullptr;
  bool referenced = false;
  ast::Node* typeOnlyDeclaration = nullptr;
};

struct ModuleSymbolLinks {
  ast::SymbolTable* resolvedExports = nullptr;
  ankerl::unordered_dense::map<std::string, ast::Node*> typeOnlyExportStarMap;
  bool exportsChecked = false;
  // Store mode: held by the task resolving the exports, which publishes resolvedExports (after
  // typeOnlyExportStarMap) before it lets go.
  std::atomic<uint8_t> claim{0};

  ModuleSymbolLinks() = default;
  ModuleSymbolLinks(const ModuleSymbolLinks& o)
      : resolvedExports(o.resolvedExports),
        typeOnlyExportStarMap(o.typeOnlyExportStarMap),
        exportsChecked(o.exportsChecked) {}
  ModuleSymbolLinks& operator=(const ModuleSymbolLinks& o) {
    resolvedExports = o.resolvedExports;
    typeOnlyExportStarMap = o.typeOnlyExportStarMap;
    exportsChecked = o.exportsChecked;
    return *this;
  }
};

struct ReverseMappedSymbolLinks {
  Type* propertyType = nullptr;
  Type* mappedType = nullptr;
  Type* constraintType = nullptr;
};

struct LateBoundLinks {
  ast::Symbol* lateSymbol = nullptr;
};

struct ExportTypeLinks {
  ast::Symbol* target = nullptr;
  ast::Node* originatingImport = nullptr;
};

struct TypeAliasLinks {
  Type* declaredType = nullptr;
  std::span<Type* const> typeParameters;
  InstantiationMap* instantiations = nullptr;
  bool isConstructorDeclaredProperty = false;
};

struct DeclaredTypeLinks {
  Type* declaredType = nullptr;
  bool interfaceChecked = false;
  bool indexSignaturesChecked = false;
  bool typeParametersChecked = false;
  bool enumChecked = false;
  // Store mode: free, claimed by the task computing the symbol's declared type, or complete. A declared type is
  // published on the links before it is filled in, which only the claimer may rely on.
  std::atomic<uint8_t> declaredState{0};

  DeclaredTypeLinks() = default;
  DeclaredTypeLinks(const DeclaredTypeLinks& o)
      : declaredType(o.declaredType),
        interfaceChecked(o.interfaceChecked),
        indexSignaturesChecked(o.indexSignaturesChecked),
        typeParametersChecked(o.typeParametersChecked),
        enumChecked(o.enumChecked) {}
  DeclaredTypeLinks& operator=(const DeclaredTypeLinks& o) {
    declaredType = o.declaredType;
    interfaceChecked = o.interfaceChecked;
    indexSignaturesChecked = o.indexSignaturesChecked;
    typeParametersChecked = o.typeParametersChecked;
    enumChecked = o.enumChecked;
    return *this;
  }
};

enum class IterationUse : uint32_t {
  None = 0,
  AllowsSyncIterablesFlag = 1U << 0,
  AllowsAsyncIterablesFlag = 1U << 1,
  AllowsStringInputFlag = 1U << 2,
  ForOfFlag = 1U << 3,
  YieldStarFlag = 1U << 4,
  SpreadFlag = 1U << 5,
  DestructuringFlag = 1U << 6,
  PossiblyOutOfBounds = 1U << 7,
  // Spread, Destructuring, Array element assignment
  Element = AllowsSyncIterablesFlag,
  Spread = AllowsSyncIterablesFlag | SpreadFlag,
  Destructuring = AllowsSyncIterablesFlag | DestructuringFlag,
  ForOf = AllowsSyncIterablesFlag | AllowsStringInputFlag | ForOfFlag,
  ForAwaitOf = AllowsSyncIterablesFlag | AllowsAsyncIterablesFlag | AllowsStringInputFlag | ForOfFlag,
  YieldStar = AllowsSyncIterablesFlag | YieldStarFlag,
  AsyncYieldStar = AllowsSyncIterablesFlag | AllowsAsyncIterablesFlag | YieldStarFlag,
  GeneratorReturnType = AllowsSyncIterablesFlag,
  AsyncGeneratorReturnType = AllowsAsyncIterablesFlag,
  CacheFlags = AllowsSyncIterablesFlag | AllowsAsyncIterablesFlag | ForOfFlag,
};
TSPP_BITMASK(IterationUse)

struct IterationTypes {
  Type* yieldType = nullptr;
  Type* returnType = nullptr;
  Type* nextType = nullptr;

  bool hasTypes() const { return yieldType != nullptr || returnType != nullptr || nextType != nullptr; }
};

enum class IterationTypeKind : uint8_t {
  Yield,
  Return,
  Next,
};

// IterationTypesResolver (Go): the global types and diagnostics for sync or async iteration.
struct IterationTypesResolver {
  bool isAsync = false;
  std::string_view iteratorSymbolName;
  std::string_view iteratorTypeName;
  std::string_view iterableTypeName;
  std::string_view iterableIteratorTypeName;
  std::string_view iteratorObjectTypeName;
  std::string_view generatorTypeName;
  std::span<std::string_view const> builtinIteratorTypeNames;
  const diagnostics::Message* mustHaveANextMethodDiagnostic = nullptr;
  const diagnostics::Message* mustBeAMethodDiagnostic = nullptr;
  const diagnostics::Message* mustHaveAValueDiagnostic = nullptr;
};

struct IterationTypesKey {
  TypeId typeId = 0;
  IterationUse use = IterationUse::None;

  friend bool operator==(IterationTypesKey, IterationTypesKey) = default;
};

struct IterationTypesKeyHash {
  using is_avalanching = void;
  uint64_t operator()(IterationTypesKey k) const noexcept {
    return ankerl::unordered_dense::hash<uint64_t>{}((uint64_t{static_cast<uint32_t>(k.use)} << 32) | k.typeId);
  }
};

// Go's switchTypes and witnesses; the typeof witnesses live in Checker::switchClauseTypeOfWitnesses_ so these links
// stay trivially destructible.
struct SwitchStatementLinks {
  ExhaustiveState exhaustiveState = ExhaustiveState::Unknown;
  bool switchTypesComputed = false;
  std::span<Type* const> switchTypes;
};

struct PropertiesTypesKey {
  TypeId typeId = 0;
  TypeFlags include = TypeFlags::None;
  bool includeOrigin = false;

  friend bool operator==(PropertiesTypesKey, PropertiesTypesKey) = default;
};

struct PropertiesTypesKeyHash {
  using is_avalanching = void;
  uint64_t operator()(PropertiesTypesKey k) const noexcept {
    uint64_t bits =
        (uint64_t{k.typeId} << 33) ^ (uint64_t{static_cast<uint32_t>(k.include)} << 1) ^ uint64_t { k.includeOrigin };
    return ankerl::unordered_dense::hash<uint64_t>{}(bits);
  }
};

struct ReverseMappedTypeKey {
  TypeId sourceId = 0;
  TypeId targetId = 0;
  TypeId constraintId = 0;

  friend bool operator==(ReverseMappedTypeKey, ReverseMappedTypeKey) = default;
};

struct ReverseMappedTypeKeyHash {
  using is_avalanching = void;
  uint64_t operator()(ReverseMappedTypeKey k) const noexcept {
    uint64_t bits = (uint64_t{k.sourceId} << 42) ^ (uint64_t{k.targetId} << 21) ^ uint64_t { k.constraintId };
    return ankerl::unordered_dense::hash<uint64_t>{}(bits);
  }
};

struct SubstitutionTypeKey {
  TypeId baseId = 0;
  TypeId constraintId = 0;

  friend bool operator==(SubstitutionTypeKey, SubstitutionTypeKey) = default;
};

struct SubstitutionTypeKeyHash {
  using is_avalanching = void;
  uint64_t operator()(SubstitutionTypeKey k) const noexcept {
    return ankerl::unordered_dense::hash<uint64_t>{}((uint64_t{k.baseId} << 32) ^ uint64_t{k.constraintId});
  }
};

struct NarrowedTypeKey {
  TypeId t = 0;
  TypeId candidate = 0;
  bool assumeTrue = false;
  bool checkDerived = false;

  friend bool operator==(NarrowedTypeKey, NarrowedTypeKey) = default;
};

struct NarrowedTypeKeyHash {
  using is_avalanching = void;
  uint64_t operator()(NarrowedTypeKey k) const noexcept {
    uint64_t bits = (uint64_t{k.t} << 34) ^ (uint64_t{k.candidate} << 2) ^ (uint64_t{k.assumeTrue} << 1) ^
                    uint64_t { k.checkDerived };
    return ankerl::unordered_dense::hash<uint64_t>{}(bits);
  }
};

struct DiscriminatedContextualTypeKey {
  const ast::Node* node = nullptr;
  TypeId typeId = 0;

  friend bool operator==(DiscriminatedContextualTypeKey, DiscriminatedContextualTypeKey) = default;
};

struct DiscriminatedContextualTypeKeyHash {
  using is_avalanching = void;
  uint64_t operator()(DiscriminatedContextualTypeKey k) const noexcept {
    uint64_t bits = reinterpret_cast<uintptr_t>(k.node) ^ (uint64_t{k.typeId} << 40);
    return ankerl::unordered_dense::hash<uint64_t>{}(bits);
  }
};

// Go Discriminator: the discriminant properties of a source, matched against the constituents of a union.
class Discriminator {
 public:
  virtual ~Discriminator() = default;
  // Number of discriminant properties
  virtual size_t len() const = 0;
  // Property name of index-th discriminator
  virtual std::string_view name(size_t index) const = 0;
  // True if index-th discriminator matches the given type
  virtual bool matches(size_t index, Type* t) const = 0;
};

struct ArrayLiteralLinks {
  bool indicesComputed = false;
  int32_t firstSpreadIndex = -1;
  int32_t lastSpreadIndex = -1;
};

struct MembersAndExportsLinks {
  std::array<ast::SymbolTable*, 2> tables = {nullptr, nullptr};
  // Per table: unresolved, claimed by the task resolving it, or complete. A task reads another task's table only once
  // it is complete; the claimer reads its own while resolving, as one checker does.
  enum : uint8_t { kUnresolved = 0, kClaimed = 1, kComplete = 2 };
  std::array<std::atomic<uint8_t>, 2> state = {};

  MembersAndExportsLinks() = default;
  MembersAndExportsLinks(const MembersAndExportsLinks& o) : tables(o.tables) { copyState(o); }
  MembersAndExportsLinks& operator=(const MembersAndExportsLinks& o) {
    tables = o.tables;
    copyState(o);
    return *this;
  }

 private:
  void copyState(const MembersAndExportsLinks& o) {
    for (size_t i = 0; i < state.size(); ++i) {
      state[i].store(o.state[i].load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
  }
};

struct SpreadLinks {
  ast::Symbol* leftSpread = nullptr;
  ast::Symbol* rightSpread = nullptr;
};

// Go InferenceFlags.
enum class InferenceFlags : uint32_t {
  None = 0,                          // No special inference behaviors
  NoDefault = 1U << 0,               // Infer silentNeverType for no inferences (otherwise anyType or unknownType)
  AnyDefault = 1U << 1,              // Infer anyType (in JS files) for no inferences (otherwise unknownType)
  SkippedGenericFunction = 1U << 2,  // A generic function was skipped during inference
  NoConstraintChecks = 1U << 3,
};
TSPP_BITMASK(InferenceFlags)

// Go InferencePriority: an int32 with ordered comparisons and bit operations.
using InferencePriority = int32_t;
inline constexpr InferencePriority InferencePriorityNone = 0;
inline constexpr InferencePriority InferencePriorityNakedTypeVariable =
    1 << 0;  // Naked type variable in union or intersection type
inline constexpr InferencePriority InferencePrioritySpeculativeTuple = 1 << 1;  // Speculative tuple inference
inline constexpr InferencePriority InferencePrioritySubstituteSource =
    1 << 2;  // Source originated within a substitution type's substitute
inline constexpr InferencePriority InferencePriorityHomomorphicMappedType =
    1 << 3;  // Reverse inference for homomorphic mapped type
inline constexpr InferencePriority InferencePriorityPartialHomomorphicMappedType = 1 << 4;
inline constexpr InferencePriority InferencePriorityMappedTypeConstraint = 1 << 5;  // Reverse inference for mapped type
inline constexpr InferencePriority InferencePriorityContravariantConditional =
    1 << 6;  // Conditional type in contravariant position
inline constexpr InferencePriority InferencePriorityReturnType =
    1 << 7;  // Inference made from return type of generic function
inline constexpr InferencePriority InferencePriorityLiteralKeyof =
    1 << 8;  // Inference made from a string literal to a keyof T
inline constexpr InferencePriority InferencePriorityNoConstraints =
    1 << 9;  // Don't infer from constraints of instantiable types
inline constexpr InferencePriority InferencePriorityAlwaysStrict =
    1 << 10;  // Always use strict rules for contravariant inferences
inline constexpr InferencePriority InferencePriorityMaxValue = 1 << 11;  // Seed for inference priority tracking
inline constexpr InferencePriority InferencePriorityCircularity =
    -1;  // Inference circularity (less than all other priorities)
// These priorities imply that the resulting type should be a combination of all candidates
inline constexpr InferencePriority InferencePriorityPriorityImpliesCombination =
    InferencePriorityReturnType | InferencePriorityMappedTypeConstraint | InferencePriorityLiteralKeyof;

struct InferenceInfo {
  Type* typeParameter = nullptr;        // Type parameter for which inferences are being made
  std::vector<Type*> candidates;        // Candidates in covariant positions in decreasing depth order
  std::vector<Type*> contraCandidates;  // Candidates in contravariant positions
  Type* inferredType = nullptr;         // Cache for resolved inferred type
  InferencePriority priority = InferencePriorityMaxValue;  // Priority of current inference set
  bool topLevel = true;                                    // True if all inferences are to top level occurrences
  bool isFixed = false;                                    // True if inferences are fixed
  int32_t impliedArity = -1;                               // Implied arity (or -1)
};

struct IntraExpressionInferenceSite {
  ast::Node* node = nullptr;
  Type* t = nullptr;
};

struct InferenceContext {
  std::vector<InferenceInfo*> inferences;  // Inferences made for each type parameter
  Signature* signature = nullptr;          // Generic signature for which inferences are made (if any)
  InferenceFlags flags = InferenceFlags::None;
  std::function<Ternary(Type*, Type*, bool)> compareTypes;  // Type comparer function
  TypeMapper* mapper = nullptr;                             // Mapper that fixes inferences
  TypeMapper* nonFixingMapper = nullptr;                    // Mapper that doesn't fix inferences
  TypeMapper* returnMapper = nullptr;                       // Type mapper for inferences from return types (if any)
  TypeMapper* outerReturnMapper = nullptr;    // Type mapper for inferences from return types of outer function (if any)
  std::vector<Type*> inferredTypeParameters;  // Inferred type parameters for function result
  std::vector<IntraExpressionInferenceSite> intraExpressionInferenceSites;
};

// Owns a checker's inference contexts and infos. Go's garbage collector frees them; here a released one is used again.
class InferenceStorage {
 public:
  InferenceStorage() = default;
  InferenceStorage(const InferenceStorage&) = delete;
  InferenceStorage& operator=(const InferenceStorage&) = delete;
  ~InferenceStorage();

  InferenceContext* takeContext();
  InferenceInfo* takeInfo();
  void release(InferenceContext* n);
  // Whether no context was ever made.
  bool empty() const { return contexts_.empty() && infos_.empty(); }

 private:
  std::deque<InferenceContext> contexts_;
  std::deque<InferenceInfo> infos_;
  std::vector<InferenceContext*> freeContexts_;
  std::vector<InferenceInfo*> freeInfos_;
};

// Releases a context when the caller is done with it.
class ScopedInferenceContext {
 public:
  explicit ScopedInferenceContext(Checker& c, InferenceContext* n = nullptr) : checker_(c), n_(n) {}
  ScopedInferenceContext(const ScopedInferenceContext&) = delete;
  ScopedInferenceContext& operator=(const ScopedInferenceContext&) = delete;
  ~ScopedInferenceContext();

  InferenceContext* get() const { return n_; }
  // Replaces the context, releasing the one held before.
  void reset(InferenceContext* n);

 private:
  Checker& checker_;
  InferenceContext* n_;
};

struct VarianceLinks {
  // Go distinguishes a nil slice (not computed) from an empty one (circular); computed marks the latter.
  std::span<VarianceFlags const> variances;
  bool computed = false;
  // Store mode: claimed by the task computing the variances, complete once they are published.
  enum : uint8_t { kFree = 0, kClaimed = 1, kComplete = 2 };
  std::atomic<uint8_t> state{kFree};

  VarianceLinks() = default;
  VarianceLinks(const VarianceLinks& o)
      : variances(o.variances), computed(o.computed), state(o.state.load(std::memory_order_relaxed)) {}
  VarianceLinks& operator=(const VarianceLinks& o) {
    variances = o.variances;
    computed = o.computed;
    state.store(o.state.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return *this;
  }
};

struct VarianceStackEntry {
  ast::Symbol* symbol = nullptr;
  std::span<Type* const> typeParameters;
};

struct MarkedAssignmentSymbolLinks {
  int32_t lastAssignmentPos = 0;
  bool hasDefiniteAssignment = false;
};

struct NodeLinks {
  NodeCheckFlags flags = NodeCheckFlags::None;
  core::Tristate declarationRequiresScopeChange = core::Tristate::Unknown;
  bool hasReportedStatementInAmbientContext = false;
};

struct SymbolNodeLinks {
  ast::Symbol* resolvedSymbol = nullptr;
};

struct TypeNodeLinks {
  Type* resolvedType = nullptr;
  std::span<Type* const> outerTypeParameters;
  // Go tells a computed empty list from an unset one by nil.
  bool outerTypeParametersComputed = false;
  // Store mode: held by the task computing resolvedType, which other tasks may reach before that task commits (a
  // deferred type reference names its node), so the result is published here before the claim is let go.
  std::atomic<uint8_t> claim{0};

  TypeNodeLinks() = default;
  TypeNodeLinks(const TypeNodeLinks& o)
      : resolvedType(o.resolvedType),
        outerTypeParameters(o.outerTypeParameters),
        outerTypeParametersComputed(o.outerTypeParametersComputed) {}
  TypeNodeLinks& operator=(const TypeNodeLinks& o) {
    resolvedType = o.resolvedType;
    outerTypeParameters = o.outerTypeParameters;
    outerTypeParametersComputed = o.outerTypeParametersComputed;
    return *this;
  }
};

struct ComputedNameNodeLinks {
  core::Tristate hasName = core::Tristate::Unknown;
  std::string_view name;
};

struct AssertionLinks {
  Type* exprType = nullptr;
};

struct SourceFileLinks {
  bool typeChecked = false;
  bool unusedChecked = false;
  ast::Symbol* externalHelpersModule = nullptr;
  ExternalEmitHelpers requestedExternalEmitHelpers = ExternalEmitHelpers::None;
  // Any task may queue a deferred check or an unused-identifier node in this file while its own task runs the queue,
  // so the queues are used under queueMu.
  core::CopyableMutex queueMu;
  std::vector<ast::Node*> deferredNodes;
  ankerl::unordered_dense::set<ast::Node*> deferredNodesSet;
  std::vector<ast::Node*> identifierCheckNodes;
  std::string localJsxNamespace;
  std::string localJsxFragmentNamespace;
  ast::Node* localJsxFactory = nullptr;
  ast::Node* localJsxFragmentFactory = nullptr;
  Type* jsxFragmentType = nullptr;
};

// jsx.go
enum class JsxFlags : uint32_t {
  None = 0,
  IntrinsicNamedElement = 1U << 0,    // An element from a named property of the JSX.IntrinsicElements interface
  IntrinsicIndexedElement = 1U << 1,  // An element inferred from the string index signature of JSX.IntrinsicElements
  IntrinsicElement = IntrinsicNamedElement | IntrinsicIndexedElement,
};
TSPP_BITMASK(JsxFlags)

enum class JsxReferenceKind : int32_t {
  Component,
  Function,
  Mixed,
};

struct JsxElementLinks {
  JsxFlags jsxFlags = JsxFlags::None;                 // Flags for the JSX element
  Type* resolvedJsxElementAttributesType = nullptr;   // Resolved element attributes type of a JSX opening-like element
  ast::Symbol* jsxNamespace = nullptr;                // Resolved JSX namespace symbol for this node
  ast::Symbol* jsxImplicitImportContainer = nullptr;  // Module symbol the implicit JSX import of this file refers to
  ast::Node* firstJSXTagInFile = nullptr;             // The first JSX tag in the file
};

namespace JsxNames {
inline constexpr std::string_view JSX = "JSX";
inline constexpr std::string_view IntrinsicElements = "IntrinsicElements";
inline constexpr std::string_view ElementClass = "ElementClass";
inline constexpr std::string_view ElementAttributesPropertyNameContainer = "ElementAttributesProperty";
inline constexpr std::string_view ElementChildrenAttributeNameContainer = "ElementChildrenAttribute";
inline constexpr std::string_view Element = "Element";
inline constexpr std::string_view ElementType = "ElementType";
inline constexpr std::string_view IntrinsicAttributes = "IntrinsicAttributes";
inline constexpr std::string_view IntrinsicClassAttributes = "IntrinsicClassAttributes";
inline constexpr std::string_view LibraryManagedAttributes = "LibraryManagedAttributes";
}  // namespace JsxNames

namespace ReactNames {
inline constexpr std::string_view Fragment = "Fragment";
}  // namespace ReactNames

struct SignatureLinks {
  Signature* resolvedSignature = nullptr;
  Signature* effectsSignature = nullptr;
  Signature* decoratorSignature = nullptr;
  // Held by the task resolving resolvedSignature. resolvingSignature marks a resolution in progress, which means a
  // cycle only to that task; others wait for the claim.
  std::atomic<uint8_t> claim{0};

  SignatureLinks() = default;
  SignatureLinks(const SignatureLinks& o)
      : resolvedSignature(o.resolvedSignature),
        effectsSignature(o.effectsSignature),
        decoratorSignature(o.decoratorSignature) {}
  SignatureLinks& operator=(const SignatureLinks& o) {
    resolvedSignature = o.resolvedSignature;
    effectsSignature = o.effectsSignature;
    decoratorSignature = o.decoratorSignature;
    return *this;
  }
};

static_assert(std::is_trivially_destructible_v<SymbolReferenceLinks>);
static_assert(std::is_trivially_destructible_v<ValueSymbolLinks>);
static_assert(std::is_trivially_destructible_v<AliasSymbolLinks>);
static_assert(std::is_trivially_destructible_v<LateBoundLinks>);
static_assert(std::is_trivially_destructible_v<TypeAliasLinks>);
static_assert(std::is_trivially_destructible_v<DeclaredTypeLinks>);
static_assert(std::is_trivially_destructible_v<NodeLinks>);
static_assert(std::is_trivially_destructible_v<SymbolNodeLinks>);
static_assert(std::is_trivially_destructible_v<TypeNodeLinks>);
static_assert(std::is_trivially_destructible_v<SignatureLinks>);

// KeyBuilder: builds 128-bit CacheHashKeys without heap allocation for keys up to 192 bytes.
class KeyBuilder {
 public:
  void writeByte(uint8_t c);
  void writeString(std::string_view s);
  void writeUint32(uint32_t v);
  void writeUint64(uint64_t v);
  void writeInt(int64_t v) { writeUint64(static_cast<uint64_t>(v)); }
  void writeSymbol(ast::Symbol* s);
  void writeType(const Type* t) { writeUint32(t->id); }
  void writeTypes(std::span<Type* const> types);
  void writeAlias(const TypeAlias* alias);
  void writeNode(ast::Node* node);
  CacheHashKey hash() const;

 private:
  void spill();

  size_t inlineLength_ = 0;
  std::vector<uint8_t> overflowBuffer_;
  std::array<uint8_t, 192> inlineBuffer_{};
};

CacheHashKey getTypeListKey(std::span<Type* const> types);
CacheHashKey getAliasKey(const TypeAlias* alias);
CacheHashKey getTupleKey(std::span<TupleElementInfo const> elementInfos, bool readonly);
CacheHashKey getUnionKey(std::span<Type* const> types, Type* origin, const TypeAlias* alias);
CacheHashKey getIntersectionKey(std::span<Type* const> types, IntersectionFlags flags, const TypeAlias* alias);
CacheHashKey getIndexedAccessKey(Type* objectType, Type* indexType, AccessFlags accessFlags, const TypeAlias* alias);
CacheHashKey getTemplateTypeKey(std::span<std::string_view const> texts, std::span<Type* const> types);

// Inline checked casts for Type (matching types.go).

template <class T>
inline T* castType(Type* t, TypeKind kind) {
  TSPP_ASSERT(t != nullptr && t->kind == kind, "Invalid type cast");
  return static_cast<T*>(t);
}

inline IntrinsicType* Type::asIntrinsicType() { return castType<IntrinsicType>(this, TypeKind::Intrinsic); }
inline LiteralType* Type::asLiteralType() { return castType<LiteralType>(this, TypeKind::Literal); }
inline UniqueESSymbolType* Type::asUniqueESSymbolType() {
  return castType<UniqueESSymbolType>(this, TypeKind::UniqueESSymbol);
}
inline TupleType* Type::asTupleType() { return castType<TupleType>(this, TypeKind::Tuple); }
inline InstantiationExpressionType* Type::asInstantiationExpressionType() {
  return castType<InstantiationExpressionType>(this, TypeKind::InstantiationExpression);
}
inline MappedType* Type::asMappedType() { return castType<MappedType>(this, TypeKind::Mapped); }
inline ReverseMappedType* Type::asReverseMappedType() {
  return castType<ReverseMappedType>(this, TypeKind::ReverseMapped);
}
inline EvolvingArrayType* Type::asEvolvingArrayType() {
  return castType<EvolvingArrayType>(this, TypeKind::EvolvingArray);
}
inline TypeParameter* Type::asTypeParameter() { return castType<TypeParameter>(this, TypeKind::TypeParameter); }
inline UnionType* Type::asUnionType() { return castType<UnionType>(this, TypeKind::Union); }
inline IntersectionType* Type::asIntersectionType() { return castType<IntersectionType>(this, TypeKind::Intersection); }
inline IndexType* Type::asIndexType() { return castType<IndexType>(this, TypeKind::Index); }
inline IndexedAccessType* Type::asIndexedAccessType() {
  return castType<IndexedAccessType>(this, TypeKind::IndexedAccess);
}
inline TemplateLiteralType* Type::asTemplateLiteralType() {
  return castType<TemplateLiteralType>(this, TypeKind::TemplateLiteral);
}
inline StringMappingType* Type::asStringMappingType() {
  return castType<StringMappingType>(this, TypeKind::StringMapping);
}
inline SubstitutionType* Type::asSubstitutionType() { return castType<SubstitutionType>(this, TypeKind::Substitution); }
inline ConditionalType* Type::asConditionalType() { return castType<ConditionalType>(this, TypeKind::Conditional); }

inline ConstrainedType* Type::asConstrainedType() {
  if (kind >= TypeKind::TypeParameter && kind <= TypeKind::Intersection) {
    return static_cast<ConstrainedType*>(this);
  }
  return nullptr;
}

inline StructuredType* Type::asStructuredType() {
  if (kind >= TypeKind::Object && kind <= TypeKind::Intersection) {
    return static_cast<StructuredType*>(this);
  }
  return nullptr;
}

inline ObjectType* Type::asObjectType() {
  if (kind >= TypeKind::Object && kind <= TypeKind::EvolvingArray) {
    return static_cast<ObjectType*>(this);
  }
  return nullptr;
}

inline TypeReference* Type::asTypeReference() {
  if (kind >= TypeKind::TypeReference && kind <= TypeKind::Tuple) {
    return static_cast<TypeReference*>(this);
  }
  return nullptr;
}

inline InterfaceType* Type::asInterfaceType() {
  if (kind >= TypeKind::Interface && kind <= TypeKind::Tuple) {
    return static_cast<InterfaceType*>(this);
  }
  return nullptr;
}

inline UnionOrIntersectionType* Type::asUnionOrIntersectionType() {
  if (kind >= TypeKind::Union && kind <= TypeKind::Intersection) {
    return static_cast<UnionOrIntersectionType*>(this);
  }
  return nullptr;
}

inline std::span<Type* const> Type::distributed(Type*& singleSlot) {
  if (core::hasFlag(flags, TypeFlags::Union)) {
    return asUnionType()->types;
  }
  if (core::hasFlag(flags, TypeFlags::Never)) {
    return {};
  }
  singleSlot = this;
  return {&singleSlot, 1};
}

// Utilities from types.go
std::vector<std::string_view> formatTypeFlags(TypeFlags flags);
std::string typeFlagsToString(TypeFlags flags);
std::string varianceFlagsToString(VarianceFlags v);

}  // namespace tspp::checker
