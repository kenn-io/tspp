// Port of tsc/internal/checker/relater.go.

#include <algorithm>
#include <bit>
#include <ranges>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "binder/binder.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"
#include "core/core.hpp"
#include "diagnostics/messages.gen.hpp"
#include "jsnum/string.hpp"
#include "stringutil/util.hpp"

namespace tspp::checker {

struct ErrorChain {
  ErrorChain* next = nullptr;
  const diagnostics::Message* message = nullptr;
  std::vector<std::string> args;
};

int32_t chainDepth(const ErrorChain* chain) {
  int32_t depth = 0;
  while (chain != nullptr) {
    depth++;
    chain = chain->next;
  }
  return depth;
}

struct RelaterErrorState {
  ErrorChain* errorChain = nullptr;
  size_t relatedInfoSize = 0;
};

class Relater {
 public:
  explicit Relater(Checker* c) : c_(c) {}

  void reset() {
    relation_ = nullptr;
    errorNode_ = nullptr;
    errorChain_ = nullptr;
    errorNodes_.clear();
    relatedInfo_.clear();
    maybeKeys_.clear();
    maybeKeysSet_.clear();
    sourceStack_.clear();
    targetStack_.clear();
    expansion_ = {};
    overflow_ = false;
    relationCount_ = 0;
  }

  RelaterErrorState getErrorState() const { return {errorChain_, relatedInfo_.size()}; }

  void restoreErrorState(RelaterErrorState e) {
    errorChain_ = e.errorChain;
    relatedInfo_.resize(e.relatedInfoSize);
  }

  Ternary isRelatedToSimple(Type* source, Type* target) {
    return isRelatedToEx(source, target, RecursionFlags::Both, false /*reportErrors*/, nullptr /*headMessage*/,
                         IntersectionState::None);
  }

  Ternary isRelatedToWorker(Type* source, Type* target, bool reportErrors) {
    return isRelatedToEx(source, target, RecursionFlags::Both, reportErrors, nullptr /*headMessage*/,
                         IntersectionState::None);
  }

  Ternary isRelatedTo(Type* source, Type* target, RecursionFlags recursionFlags, bool reportErrors) {
    return isRelatedToEx(source, target, recursionFlags, reportErrors, nullptr /*headMessage*/,
                         IntersectionState::None);
  }

  Ternary isRelatedToEx(Type* originalSource, Type* originalTarget, RecursionFlags recursionFlags, bool reportErrors,
                        const diagnostics::Message* headMessage, IntersectionState intersectionState);
  bool hasExcessProperties(Type* source, Type* target, bool reportErrors);

  Ternary unionOrIntersectionRelatedTo(Type* source, Type* target, bool reportErrors,
                                       IntersectionState intersectionState);
  Ternary someTypeRelatedToType(Type* source, Type* target, bool reportErrors, IntersectionState intersectionState);
  Ternary eachTypeRelatedToType(Type* source, Type* target, bool reportErrors, IntersectionState intersectionState);
  Type* getUndefinedStrippedTargetIfNeeded(Type* source, Type* target);
  Ternary typeRelatedToSomeType(Type* source, Type* target, bool reportErrors, IntersectionState intersectionState);
  Ternary typeRelatedToEachType(Type* source, Type* target, bool reportErrors, IntersectionState intersectionState);
  Ternary eachTypeRelatedToSomeType(Type* source, Type* target);
  Ternary recursiveTypeRelatedTo(Type* source, Type* target, bool reportErrors, IntersectionState intersectionState,
                                 RecursionFlags recursionFlags);
  Ternary structuredTypeRelatedTo(Type* source, Type* target, bool reportErrors, IntersectionState intersectionState);
  Ternary structuredTypeRelatedToWorker(Type* source, Type* target, bool reportErrors,
                                        IntersectionState intersectionState);
  bool isSourceIntersectionNeedingExtraCheck(Type* source, Type* target);
  std::pair<Ternary, bool> relateVariances(std::span<Type* const> sourceTypeArguments,
                                           std::span<Type* const> targetTypeArguments, const VarianceLinks& links,
                                           bool reportErrors, IntersectionState intersectionState,
                                           RelaterErrorState saveErrorState, bool& varianceCheckFailed,
                                           ErrorChain*& originalErrorChain);
  Ternary typeArgumentsRelatedTo(std::span<Type* const> sources, std::span<Type* const> targets,
                                 std::span<VarianceFlags const> variances, bool reportErrors,
                                 IntersectionState intersectionState);
  Ternary mappedTypeRelatedTo(Type* source, Type* target, bool reportErrors);
  Ternary propertiesRelatedTo(Type* source, Type* target, bool reportErrors,
                              std::span<const std::string_view> excludedProperties, bool optionalsOnly,
                              IntersectionState intersectionState);
  Ternary propertyRelatedTo(Type* source, Type* target, ast::Symbol* sourceProp, ast::Symbol* targetProp,
                            core::FunctionRef<Type*(ast::Symbol*)> getTypeOfSourceProperty, bool reportErrors,
                            IntersectionState intersectionState, bool skipOptional);
  Ternary isPropertySymbolTypeRelated(ast::Symbol* sourceProp, ast::Symbol* targetProp,
                                      core::FunctionRef<Type*(ast::Symbol*)> getTypeOfSourceProperty, bool reportErrors,
                                      IntersectionState intersectionState);
  bool tryElaborateArrayLikeErrors(Type* source, Type* target, bool reportErrors);
  void reportUnmatchedProperty(Type* source, Type* target, ast::Symbol* unmatchedProperty,
                               bool requireOptionalProperties);
  Ternary propertiesIdenticalTo(Type* source, Type* target, std::span<const std::string_view> excludedProperties);
  Ternary typeRelatedToDiscriminatedType(Type* source, Type* target);
  Ternary signaturesRelatedTo(Type* source, Type* target, SignatureKind kind, bool reportErrors,
                              IntersectionState intersectionState);
  bool constructorVisibilitiesAreCompatible(Signature* sourceSignature, Signature* targetSignature, bool reportErrors);
  Ternary signatureRelatedTo(Signature* source, Signature* target, bool erase, bool reportErrors,
                             IntersectionState intersectionState);
  Ternary signaturesIdenticalTo(Type* source, Type* target, SignatureKind kind);
  Ternary indexSignaturesRelatedTo(Type* source, Type* target, bool sourceIsPrimitive, bool reportErrors,
                                   IntersectionState intersectionState);
  Ternary typeRelatedToIndexInfo(Type* source, IndexInfo* targetInfo, bool reportErrors,
                                 IntersectionState intersectionState);
  Ternary membersRelatedToIndexInfo(Type* source, IndexInfo* targetInfo, bool reportErrors,
                                    IntersectionState intersectionState);
  Ternary indexInfoRelatedTo(IndexInfo* sourceInfo, IndexInfo* targetInfo, bool reportErrors,
                             IntersectionState intersectionState);
  Ternary indexSignaturesIdenticalTo(Type* source, Type* target);

  void reportErrorResults(Type* originalSource, Type* originalTarget, Type* source, Type* target,
                          const diagnostics::Message* headMessage);
  void tryElaborateErrorsForPrimitivesAndObjects(Type* source, Type* target);
  void reportRelationError(const diagnostics::Message* message, Type* source, Type* target);
  void reportError(const diagnostics::Message* message, std::vector<std::string> args = {});
  const diagnostics::Message* getChainMessage(size_t index) const;
  bool chainArgsMatch(std::initializer_list<std::optional<std::string_view>> expected) const;

  Checker* c_ = nullptr;
  Relation* relation_ = nullptr;
  ast::Node* errorNode_ = nullptr;
  ErrorChain* errorChain_ = nullptr;
  std::deque<ErrorChain> errorNodes_;
  std::vector<ast::DiagnosticPtr> relatedInfo_;
  std::vector<CacheHashKey> maybeKeys_;
  ankerl::unordered_dense::set<CacheHashKey, CacheHashKeyHash> maybeKeysSet_;
  std::vector<Type*> sourceStack_;
  std::vector<Type*> targetStack_;
  struct Expansion {
    ExpandingFlags actual = ExpandingFlags::None;
    ExpandingFlags possible = ExpandingFlags::None;
    bool variable = false;
  } expansion_;
  bool overflow_ = false;
  int64_t relationCount_ = 0;
  Relater* next_ = nullptr;
};

void RelaterDeleter::operator()(Relater* r) const { delete r; }

Checker::~Checker() {
#ifdef TSPP_CENSUS
  if (!isBuildingPrelude_) {
    census::unregisterDupStats(&censusDup_);
  }
#endif
}

namespace {

ast::DiagnosticPtr createDiagnosticChainFromErrorChain(const ErrorChain* chain, ast::Node* errorNode,
                                                       const std::vector<ast::DiagnosticPtr>& relatedInfo) {
  while (chain != nullptr && chain->message->elidedInCompatibilityPyramid) {
    chain = chain->next;
  }
  if (chain == nullptr) {
    return nullptr;
  }
  ast::DiagnosticPtr next = createDiagnosticChainFromErrorChain(chain->next, errorNode, relatedInfo);
  if (next == nullptr) {
    ast::DiagnosticPtr diag = newDiagnosticForNode(errorNode, *chain->message, chain->args);
    if (!relatedInfo.empty()) {
      diag->setRelatedInfo(relatedInfo);
    }
    return diag;
  }
  ast::DiagnosticPtr diag = ast::newDiagnostic(next->file(), next->loc(), *chain->message, chain->args);
  diag->addMessageChain(next);
  if (!next->relatedInformation().empty()) {
    diag->setRelatedInfo(
        std::vector<ast::DiagnosticPtr>(next->relatedInformation().begin(), next->relatedInformation().end()));
  }
  return diag;
}

}  // namespace

std::pair<CacheHashKey, bool> Checker::getRelationKey(Type* source, Type* target, IntersectionState intersectionState,
                                                      bool isIdentity, bool ignoreConstraints) {
  if (isIdentity && source->id > target->id) {
    std::swap(source, target);
  }
  KeyBuilder b;
  bool constrained = false;
  if (isTypeReferenceWithGenericArguments(source) && isTypeReferenceWithGenericArguments(target)) {
    b.writeByte('g');
    constrained = writeGenericTypeReferences(b, source, target, ignoreConstraints);
  } else {
    b.writeByte('s');
    b.writeType(source);
    b.writeType(target);
  }
  b.writeUint32(static_cast<uint32_t>(intersectionState));
  return {b.hash(), constrained};
}

bool Checker::writeGenericTypeReferences(KeyBuilder& b, Type* source, Type* target, bool ignoreConstraints) {
  bool constrained = false;
  std::vector<Type*> typeParameters;
  std::function<void(Type*, int)> writeTypeReference = [&](Type* ref, int depth) {
    b.writeType(ref->target());
    for (Type* t : resolvedTypeArguments(ref->asTypeReference())) {
      if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
        if (ignoreConstraints || getConstraintOfTypeParameter(t) == nullptr) {
          auto it = std::ranges::find(typeParameters, t);
          size_t index = static_cast<size_t>(it - typeParameters.begin());
          if (it == typeParameters.end()) {
            typeParameters.push_back(t);
          }
          b.writeByte('=');
          b.writeInt(static_cast<int64_t>(index));
          continue;
        }
        constrained = true;
      } else if (depth < 4 && isTypeReferenceWithGenericArguments(t)) {
        b.writeByte('<');
        writeTypeReference(t, depth + 1);
        b.writeByte('>');
        continue;
      }
      b.writeByte('-');
      b.writeType(t);
    }
  };
  writeTypeReference(source, 0);
  b.writeByte(',');
  writeTypeReference(target, 0);
  return constrained;
}

bool Checker::isTypeReferenceWithGenericArguments(Type* t) {
  // Go isNonDeferredTypeReference: a reference without a node.
  if (!core::hasFlag(t->objectFlags, ObjectFlags::Reference) || t->asTypeReference()->node != nullptr) {
    return false;
  }
  return std::ranges::any_of(getTypeArguments(t), [this](Type* a) {
    return core::hasFlag(a->flags, TypeFlags::TypeParameter) || isTypeReferenceWithGenericArguments(a);
  });
}

namespace {

bool shouldCheckAsExcessProperty(ast::Symbol* prop, ast::Symbol* container) {
  return prop != nullptr && container != nullptr && prop->valueDeclaration() != nullptr &&
         container->valueDeclaration() != nullptr && prop->valueDeclaration()->parent == container->valueDeclaration();
}

bool isIgnoredJsxProperty(Type* source, ast::Symbol* sourceProp) {
  return core::hasFlag(source->objectFlags, ObjectFlags::JsxAttributes) && isHyphenatedJsxName(sourceProp->name());
}

bool isNonPrimitiveType(Type* t) { return !core::hasFlag(t->flags, TypeFlags::Primitive); }

std::string getPropertyNameArg(std::string_view s) {
  if (!s.empty() && (s[0] == '"' || s[0] == '\'' || s[0] == '`')) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('[');
    out.append(s);
    out.push_back(']');
    return out;
  }
  return std::string(s);
}

std::string addToDottedName(std::string_view headView, std::string_view tail) {
  std::string head(headView);
  if (head.starts_with("new ")) {
    head = "(" + head + ")";
  }
  size_t pos = 0;
  for (;;) {
    if (tail.substr(pos).starts_with("(")) {
      ++pos;
    } else if (tail.substr(pos).starts_with("new ")) {
      pos += 4;
    } else {
      break;
    }
  }
  std::string_view prefix = tail.substr(0, pos);
  std::string_view suffix = tail.substr(pos);
  if (suffix.starts_with("[")) {
    return std::string(prefix) + head + std::string(suffix);
  }
  return std::string(prefix) + head + "." + std::string(suffix);
}

bool isConversionOrInterfaceImplementationMessage(const diagnostics::Message* message) {
  return message == &diagnostics::Class_0_incorrectly_implements_interface_1 ||
         message ==
             &diagnostics::
                 Class_0_incorrectly_implements_class_1_Did_you_mean_to_extend_1_and_inherit_its_members_as_a_subclass ||
         message ==
             &diagnostics::
                 Conversion_of_type_0_to_type_1_may_be_a_mistake_because_neither_type_sufficiently_overlaps_with_the_other_If_this_was_intentional_convert_the_expression_to_unknown_first ||
         message == &diagnostics::Its_instance_type_0_is_not_a_valid_JSX_element ||
         message == &diagnostics::Its_return_type_0_is_not_a_valid_JSX_element ||
         message == &diagnostics::Its_element_type_0_is_not_a_valid_JSX_element;
}

bool isOrHasGenericConditional(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Conditional)) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    for (Type* m : t->types()) {
      if (isOrHasGenericConditional(m)) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

bool Checker::isTypeIdenticalTo(Type* source, Type* target) {
  return isTypeRelatedTo(source, target, &identityRelation_);
}

Type* Checker::getEffectiveConstraintOfIntersection(std::span<Type* const> types, bool targetIsUnion) {
  std::vector<Type*> constraints;
  bool hasDisjointDomainType = false;
  for (Type* t : types) {
    if (core::hasFlag(t->flags, TypeFlags::Instantiable)) {
      // We keep following constraints as long as we have an instantiable type that is known
      // not to be circular or infinite (hence we stop on index access types).
      Type* constraint = getConstraintOfType(t);
      while (constraint != nullptr &&
             core::hasFlag(constraint->flags, TypeFlags::TypeParameter | TypeFlags::Index | TypeFlags::Conditional)) {
        constraint = getConstraintOfType(constraint);
      }
      if (constraint != nullptr) {
        constraints.push_back(constraint);
        if (targetIsUnion) {
          constraints.push_back(t);
        }
      }
    } else if (core::hasFlag(t->flags, TypeFlags::DisjointDomains) || isEmptyAnonymousObjectType(t)) {
      hasDisjointDomainType = true;
    }
  }
  // If the target is a union type or if we are intersecting with types belonging to one of the
  // disjoint domains, we may end up producing a constraint that hasn't been examined before.
  if (!constraints.empty() && (targetIsUnion || hasDisjointDomainType)) {
    if (hasDisjointDomainType) {
      // We add any types belong to one of the disjoint domains because they might cause the final
      // intersection operation to reduce the union constraints.
      for (Type* t : types) {
        if (core::hasFlag(t->flags, TypeFlags::DisjointDomains) || isEmptyAnonymousObjectType(t)) {
          constraints.push_back(t);
        }
      }
    }
    // The source types were normalized; ensure the result is normalized too.
    return getNormalizedType(getIntersectionTypeEx(constraints, IntersectionFlags::NoConstraintReduction, nullptr),
                             false /*writing*/);
  }
  return nullptr;
}

bool Checker::templateLiteralTypesDefinitelyUnrelated(TemplateLiteralType* source, TemplateLiteralType* target) {
  // Two template literal types with differences in their starting or ending text spans are definitely unrelated.
  std::string_view sourceStart = source->texts.front();
  std::string_view targetStart = target->texts.front();
  std::string_view sourceEnd = source->texts.back();
  std::string_view targetEnd = target->texts.back();
  size_t startLen = std::min(sourceStart.size(), targetStart.size());
  size_t endLen = std::min(sourceEnd.size(), targetEnd.size());
  return sourceStart.substr(0, startLen) != targetStart.substr(0, startLen) ||
         sourceEnd.substr(sourceEnd.size() - endLen) != targetEnd.substr(targetEnd.size() - endLen);
}

// isDefinitelyNotRelatedToTemplateLiteral reports whether source cannot be related to the
// template literal type target, using only the literal text spans of both types. It must
// return true only when isTypeMatchedByTemplateLiteralType(source, target) would return false
// and no other branch of the relation could succeed.
bool Checker::isDefinitelyNotRelatedToTemplateLiteral(Type* source, TemplateLiteralType* target, Relation* relation) {
  std::span<std::string_view const> targetTexts = target->texts;
  size_t last = targetTexts.size() - 1;
  std::string_view targetStart = targetTexts[0];
  std::string_view targetEnd = targetTexts[last];
  if (core::hasFlag(source->flags, TypeFlags::StringLiteral)) {
    std::string_view value = getStringLiteralValue(source);
    if (value.size() < targetStart.size() + targetEnd.size() || !value.starts_with(targetStart) ||
        !value.ends_with(targetEnd)) {
      return true;
    }
    // Each non-empty middle text span of the target must occur, in order, in the
    // remaining source text.
    std::string_view middle = value.substr(targetStart.size(), value.size() - targetStart.size() - targetEnd.size());
    size_t pos = 0;
    for (size_t k = 1; k < last; ++k) {
      std::string_view delim = targetTexts[k];
      if (!delim.empty()) {
        size_t d = middle.substr(pos).find(delim);
        if (d == std::string_view::npos) {
          return true;
        }
        pos += d + delim.size();
      }
    }
    return false;
  }
  if (core::hasFlag(source->flags, TypeFlags::TemplateLiteral)) {
    TemplateLiteralType* s = source->asTemplateLiteralType();
    if (relation == &comparableRelation_) {
      return templateLiteralTypesDefinitelyUnrelated(s, target);
    }
    std::string_view sourceStart = s->texts.front();
    std::string_view sourceEnd = s->texts.back();
    if (sourceStart.starts_with(targetStart) && sourceEnd.ends_with(targetEnd)) {
      return false;
    }
    // Only reject concrete sources; placeholders that are type variables or other
    // instantiable types can relate through other paths.
    return std::ranges::all_of(s->types, [](Type* t) {
      return core::hasFlag(t->flags, TypeFlags::Primitive) && !core::hasFlag(t->flags, TypeFlags::Instantiable);
    });
  }
  return false;
}

bool Checker::isTypeMatchedByTemplateLiteralType(Type* source, TemplateLiteralType* target,
                                                 const TypeComparer& compareTypes) {
  std::optional<std::vector<Type*>> inferences = inferTypesFromTemplateLiteralType(source, target, compareTypes);
  if (inferences.has_value()) {
    for (size_t i = 0; i < inferences->size(); ++i) {
      if (!isValidTypeForTemplateLiteralPlaceholder((*inferences)[i], target->types[i], compareTypes)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

std::optional<std::vector<Type*>> Checker::inferTypesFromTemplateLiteralType(Type* source, TemplateLiteralType* target,
                                                                             const TypeComparer& compareTypes) {
  if (core::hasFlag(source->flags, TypeFlags::StringLiteral)) {
    std::array<std::string_view, 1> texts{getStringLiteralValue(source)};
    return inferFromLiteralPartsToTemplateLiteral(texts, {}, target);
  }
  if (core::hasFlag(source->flags, TypeFlags::TemplateLiteral)) {
    TemplateLiteralType* s = source->asTemplateLiteralType();
    if (std::ranges::equal(s->texts, target->texts)) {
      std::vector<Type*> result;
      for (size_t i = 0; i < s->types.size(); ++i) {
        Type* st = s->types[i];
        if (compareTypes(getBaseConstraintOrType(st), getBaseConstraintOrType(target->types[i]), false) !=
            Ternary::False) {
          result.push_back(st);
        } else {
          result.push_back(getStringLikeTypeForType(st));
        }
      }
      return result;
    }
    return inferFromLiteralPartsToTemplateLiteral(s->texts, s->types, target);
  }
  return std::nullopt;
}

// This function infers from the text parts and type parts of a source literal to a target template literal. The
// number of text parts is always one more than the number of type parts, and a source string literal is treated as a
// source with one text part and zero type parts. The function returns an array of inferred string or template
// literal types corresponding to the placeholders in the target template literal, or nothing if the source doesn't
// match the target.
std::optional<std::vector<Type*>> Checker::inferFromLiteralPartsToTemplateLiteral(
    std::span<std::string_view const> sourceTexts, std::span<Type* const> sourceTypes, TemplateLiteralType* target) {
  size_t lastSourceIndex = sourceTexts.size() - 1;
  std::string_view sourceStartText = sourceTexts[0];
  std::string_view sourceEndText = sourceTexts[lastSourceIndex];
  std::span<std::string_view const> targetTexts = target->texts;
  size_t lastTargetIndex = targetTexts.size() - 1;
  std::string_view targetStartText = targetTexts[0];
  std::string_view targetEndText = targetTexts[lastTargetIndex];
  if ((lastSourceIndex == 0 && sourceStartText.size() < targetStartText.size() + targetEndText.size()) ||
      !sourceStartText.starts_with(targetStartText) || !sourceEndText.ends_with(targetEndText)) {
    return std::nullopt;
  }
  std::string_view remainingEndText = sourceEndText.substr(0, sourceEndText.size() - targetEndText.size());
  size_t seg = 0;
  size_t pos = targetStartText.size();
  std::vector<Type*> matches;
  auto getSourceText = [&](size_t index) -> std::string_view {
    return index < lastSourceIndex ? sourceTexts[index] : remainingEndText;
  };
  auto addMatch = [&](size_t s, size_t p) {
    Type* matchType = nullptr;
    if (s == seg) {
      matchType = getStringLiteralType(stringutil::combineSurrogatePairs(getSourceText(s).substr(pos, p - pos)));
    } else {
      std::vector<std::string_view> matchTexts(s - seg + 1);
      matchTexts[0] = sourceTexts[seg].substr(pos);
      for (size_t k = seg + 1; k < s; ++k) {
        matchTexts[k - seg] = sourceTexts[k];
      }
      matchTexts[s - seg] = getSourceText(s).substr(0, p);
      matchType = getTemplateLiteralType(matchTexts, sourceTypes.subspan(seg, s - seg));
    }
    matches.push_back(matchType);
    seg = s;
    pos = p;
  };
  for (size_t i = 1; i < lastTargetIndex; ++i) {
    std::string_view delim = targetTexts[i];
    if (!delim.empty()) {
      size_t s = seg;
      size_t p = pos;
      while (true) {
        size_t d = getSourceText(s).substr(p).find(delim);
        if (d != std::string_view::npos) {
          p += d;
          break;
        }
        s++;
        if (s == sourceTexts.size()) {
          return std::nullopt;
        }
        p = 0;
      }
      addMatch(s, p);
      pos += delim.size();
    } else if (std::string_view sourceText = getSourceText(seg); pos < sourceText.size()) {
      // Consume one code point at a time, matching the string iterator.
      size_t size = static_cast<size_t>(stringutil::decodeJSStringRune(sourceText.substr(pos)).size);
      addMatch(seg, pos + size);
    } else if (seg < lastSourceIndex) {
      addMatch(seg + 1, 0);
    } else {
      return std::nullopt;
    }
  }
  addMatch(lastSourceIndex, getSourceText(lastSourceIndex).size());
  return matches;
}

Type* Checker::getStringLikeTypeForType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Any | TypeFlags::StringLike)) {
    return t;
  }
  std::array<std::string_view, 2> texts{"", ""};
  std::array<Type*, 1> types{t};
  return getTemplateLiteralType(texts, types);
}

bool Checker::isValidTypeForTemplateLiteralPlaceholder(Type* source, Type* target, const TypeComparer& compareTypes) {
  if (core::hasFlag(target->flags, TypeFlags::Intersection)) {
    return std::ranges::all_of(target->types(), [&](Type* t) {
      return t == emptyTypeLiteralType_ || isValidTypeForTemplateLiteralPlaceholder(source, t, compareTypes);
    });
  }
  if (core::hasFlag(target->flags, TypeFlags::String) || compareTypes(source, target, false) != Ternary::False) {
    return true;
  }
  if (core::hasFlag(source->flags, TypeFlags::StringLiteral)) {
    std::string_view value = getStringLiteralValue(source);
    return (core::hasFlag(target->flags, TypeFlags::Number) && isValidNumberString(value, false /*roundTripOnly*/)) ||
           (core::hasFlag(target->flags, TypeFlags::BigInt) && isValidBigIntString(value, false /*roundTripOnly*/)) ||
           (core::hasFlag(target->flags, TypeFlags::BooleanLiteral | TypeFlags::Nullable) &&
            value == target->asIntrinsicType()->intrinsicName) ||
           (core::hasFlag(target->flags, TypeFlags::StringMapping) && isMemberOfStringMapping(source, target)) ||
           (core::hasFlag(target->flags, TypeFlags::TemplateLiteral) &&
            isTypeMatchedByTemplateLiteralType(source, target->asTemplateLiteralType(), compareTypes));
  }
  if (core::hasFlag(source->flags, TypeFlags::TemplateLiteral)) {
    std::span<std::string_view const> texts = source->asTemplateLiteralType()->texts;
    return texts.size() == 2 && texts[0].empty() && texts[1].empty() &&
           compareTypes(source->asTemplateLiteralType()->types[0], target, false) != Ternary::False;
  }
  return false;
}

bool Checker::isMemberOfStringMapping(Type* source, Type* target) {
  if (core::hasFlag(target->flags, TypeFlags::Any)) {
    return true;
  }
  if (core::hasFlag(target->flags, TypeFlags::String | TypeFlags::TemplateLiteral)) {
    return isTypeAssignableTo(source, target);
  }
  if (core::hasFlag(target->flags, TypeFlags::StringMapping)) {
    // We need to see whether applying the same mappings of the target
    // onto the source would produce an identical type *and* that
    // it's compatible with the inner-most non-string-mapped type.
    auto [mapped, inner] = applyTargetStringMappingToSource(source, target);
    return mapped == source && isMemberOfStringMapping(source, inner);
  }
  return false;
}

std::pair<Type*, Type*> Checker::applyTargetStringMappingToSource(Type* source, Type* target) {
  Type* inner = target->asStringMappingType()->target;
  if (core::hasFlag(inner->flags, TypeFlags::StringMapping)) {
    std::tie(source, inner) = applyTargetStringMappingToSource(source, inner);
  }
  return {getStringMappingType(target->symbol, source), inner};
}

Ternary Checker::compareTypesIdentical(Type* source, Type* target) {
  return isTypeRelatedTo(source, target, &identityRelation_) ? Ternary::True : Ternary::False;
}

Ternary Checker::compareTypesSubtypeOf(Type* source, Type* target) {
  return isTypeRelatedTo(source, target, &subtypeRelation_) ? Ternary::True : Ternary::False;
}

Ternary Checker::compareTypesAssignable(Type* source, Type* target, bool /*reportErrors*/) {
  return isTypeRelatedTo(source, target, &assignableRelation_) ? Ternary::True : Ternary::False;
}

bool Checker::isTypeAssignableTo(Type* source, Type* target) {
  return isTypeRelatedTo(source, target, &assignableRelation_);
}

bool Checker::isTypeSubtypeOf(Type* source, Type* target) { return isTypeRelatedTo(source, target, &subtypeRelation_); }

bool Checker::isTypeStrictSubtypeOf(Type* source, Type* target) {
  return isTypeRelatedTo(source, target, &strictSubtypeRelation_);
}

bool Checker::isTypeComparableTo(Type* source, Type* target) {
  return isTypeRelatedTo(source, target, &comparableRelation_);
}

bool Checker::areTypesComparable(Type* type1, Type* type2) {
  return isTypeComparableTo(type1, type2) || isTypeComparableTo(type2, type1);
}

bool Checker::isTypeRelatedTo(Type* source, Type* target, Relation* relation) {
  if (isFreshLiteralType(source)) {
    source = source->asLiteralType()->regularType;
  }
  if (isFreshLiteralType(target)) {
    target = target->asLiteralType()->regularType;
  }
  if (source == target) {
    return true;
  }
  if (relation != &identityRelation_) {
    if ((relation == &comparableRelation_ && !core::hasFlag(target->flags, TypeFlags::Never) &&
         isSimpleTypeRelatedTo(target, source, relation)) ||
        isSimpleTypeRelatedTo(source, target, relation)) {
      return true;
    }
  } else if (!core::hasFlag(source->flags | target->flags, TypeFlags::UnionOrIntersection | TypeFlags::IndexedAccess |
                                                               TypeFlags::Conditional | TypeFlags::Substitution)) {
    if (source->flags != target->flags) {
      return false;
    }
    if (core::hasFlag(source->flags, TypeFlags::Singleton)) {
      return true;
    }
  }
  if (core::hasFlag(source->flags, TypeFlags::Object) && core::hasFlag(target->flags, TypeFlags::Object)) {
    CacheHashKey id =
        getRelationKey(source, target, IntersectionState::None, relation == &identityRelation_, false).first;
    RelationComparisonResult related = relation->get(id);
    if (related != RelationComparisonResult::None) {
      reliabilityFlags_ |=
          related & (RelationComparisonResult::ReportsUnmeasurable | RelationComparisonResult::ReportsUnreliable);
      return core::hasFlag(related, RelationComparisonResult::Succeeded);
    }
  }
  if (core::hasFlag(source->flags, TypeFlags::StructuredOrInstantiable) ||
      core::hasFlag(target->flags, TypeFlags::StructuredOrInstantiable)) {
    return checkTypeRelatedTo(source, target, relation, nullptr /*errorNode*/);
  }
  return false;
}

bool Checker::isSimpleTypeRelatedTo(Type* source, Type* target, Relation* relation,
                                    const ErrorReporter& errorReporter) {
  if ((source->flags & ~TypeFlags::StructuredOrInstantiable) == TypeFlags::None &&
      (target->flags & ~(TypeFlags::StructuredOrInstantiable & ~TypeFlags::Union)) == TypeFlags::None) {
    return false;
  }
  return isSimpleTypeRelatedToWorker(source, target, relation, errorReporter);
}

bool Checker::isSimpleTypeRelatedToWorker(Type* source, Type* target, Relation* relation,
                                          const ErrorReporter& errorReporter) {
  TypeFlags s = source->flags;
  TypeFlags t = target->flags;
  if (s == t && (s == (TypeFlags::NumberLiteral | TypeFlags::EnumLiteral) ||
                 s == (TypeFlags::StringLiteral | TypeFlags::EnumLiteral))) {
    return source->asLiteralType()->value == target->asLiteralType()->value &&
           isEnumTypeRelatedTo(source->symbol, target->symbol, errorReporter);
  }
  if (((s | t) & ~TypeFlags::StructuredOrInstantiable) == TypeFlags::None) {
    return core::hasFlag(t, TypeFlags::Union) &&
           (relation == &assignableRelation_ || relation == &comparableRelation_) && isUnknownLikeUnionType(target);
  }
  if (core::hasFlag(t, TypeFlags::Any) || core::hasFlag(s, TypeFlags::Never) || source == wildcardType_) {
    return true;
  }
  if (core::hasFlag(t, TypeFlags::Unknown) &&
      !(relation == &strictSubtypeRelation_ && core::hasFlag(s, TypeFlags::Any))) {
    return true;
  }
  if (core::hasFlag(t, TypeFlags::Never)) {
    return false;
  }
  if (core::hasFlag(s, TypeFlags::StringLike) && core::hasFlag(t, TypeFlags::String)) {
    return true;
  }
  if (core::hasFlag(s, TypeFlags::StringLiteral) && core::hasFlag(s, TypeFlags::EnumLiteral) &&
      core::hasFlag(t, TypeFlags::StringLiteral) && !core::hasFlag(t, TypeFlags::EnumLiteral) &&
      source->asLiteralType()->value == target->asLiteralType()->value) {
    return true;
  }
  if (core::hasFlag(s, TypeFlags::NumberLike) && core::hasFlag(t, TypeFlags::Number)) {
    return true;
  }
  if (core::hasFlag(s, TypeFlags::NumberLiteral) && core::hasFlag(s, TypeFlags::EnumLiteral) &&
      core::hasFlag(t, TypeFlags::NumberLiteral) && !core::hasFlag(t, TypeFlags::EnumLiteral) &&
      source->asLiteralType()->value == target->asLiteralType()->value) {
    return true;
  }
  if (core::hasFlag(s, TypeFlags::BigIntLike) && core::hasFlag(t, TypeFlags::BigInt)) {
    return true;
  }
  if (core::hasFlag(s, TypeFlags::BooleanLike) && core::hasFlag(t, TypeFlags::Boolean)) {
    return true;
  }
  if (core::hasFlag(s, TypeFlags::ESSymbolLike) && core::hasFlag(t, TypeFlags::ESSymbol)) {
    return true;
  }
  if (core::hasFlag(s, TypeFlags::Enum) && core::hasFlag(t, TypeFlags::Enum) &&
      source->symbol->name() == target->symbol->name() &&
      isEnumTypeRelatedTo(source->symbol, target->symbol, errorReporter)) {
    return true;
  }
  if (core::hasFlag(s, TypeFlags::EnumLiteral) && core::hasFlag(t, TypeFlags::EnumLiteral)) {
    if (core::hasFlag(s, TypeFlags::Union) && core::hasFlag(t, TypeFlags::Union) &&
        isEnumTypeRelatedTo(source->symbol, target->symbol, errorReporter)) {
      return true;
    }
    if (core::hasFlag(s, TypeFlags::Literal) && core::hasFlag(t, TypeFlags::Literal) &&
        source->asLiteralType()->value == target->asLiteralType()->value &&
        isEnumTypeRelatedTo(source->symbol, target->symbol, errorReporter)) {
      return true;
    }
  }
  if (core::hasFlag(s, TypeFlags::Undefined) &&
      ((!strictNullChecks_ && !core::hasFlag(t, TypeFlags::UnionOrIntersection)) ||
       core::hasFlag(t, TypeFlags::Undefined | TypeFlags::Void))) {
    return true;
  }
  if (core::hasFlag(s, TypeFlags::Null) && ((!strictNullChecks_ && !core::hasFlag(t, TypeFlags::UnionOrIntersection)) ||
                                            core::hasFlag(t, TypeFlags::Null))) {
    return true;
  }
  if (core::hasFlag(s, TypeFlags::Object) && core::hasFlag(t, TypeFlags::NonPrimitive) &&
      !(relation == &strictSubtypeRelation_ && isEmptyAnonymousObjectType(source) &&
        !core::hasFlag(source->objectFlags, ObjectFlags::FreshLiteral))) {
    return true;
  }
  if (relation == &assignableRelation_ || relation == &comparableRelation_) {
    if (core::hasFlag(s, TypeFlags::Any)) {
      return true;
    }
    if (core::hasFlag(s, TypeFlags::Number) &&
        (core::hasFlag(t, TypeFlags::Enum) ||
         (core::hasFlag(t, TypeFlags::NumberLiteral) && core::hasFlag(t, TypeFlags::EnumLiteral)))) {
      return true;
    }
    if (core::hasFlag(s, TypeFlags::NumberLiteral) && !core::hasFlag(s, TypeFlags::EnumLiteral) &&
        (core::hasFlag(t, TypeFlags::Enum) ||
         (core::hasFlag(t, TypeFlags::NumberLiteral) && core::hasFlag(t, TypeFlags::EnumLiteral) &&
          source->asLiteralType()->value == target->asLiteralType()->value))) {
      return true;
    }
    if (isUnknownLikeUnionType(target)) {
      return true;
    }
  }
  return false;
}

bool Checker::isEnumTypeRelatedTo(ast::Symbol* source, ast::Symbol* target, const ErrorReporter& errorReporter) {
  ast::Symbol* sourceSymbol =
      core::hasFlag(source->flags(), ast::SymbolFlags::EnumMember) ? getParentOfSymbol(source) : source;
  ast::Symbol* targetSymbol =
      core::hasFlag(target->flags(), ast::SymbolFlags::EnumMember) ? getParentOfSymbol(target) : target;
  if (sourceSymbol == targetSymbol) {
    return true;
  }
  if (sourceSymbol->name() != targetSymbol->name() ||
      !core::hasFlag(sourceSymbol->flags(), ast::SymbolFlags::RegularEnum) ||
      !core::hasFlag(targetSymbol->flags(), ast::SymbolFlags::RegularEnum)) {
    return false;
  }
  EnumRelationKey key{sourceSymbol, targetSymbol};
  if (auto it = enumRelation_.find(key);
      it != enumRelation_.end() && it->second != RelationComparisonResult::None &&
      !(core::hasFlag(it->second, RelationComparisonResult::Failed) && errorReporter)) {
    return core::hasFlag(it->second, RelationComparisonResult::Succeeded);
  }
  Type* targetEnumType = getTypeOfSymbol(targetSymbol);
  for (ast::Symbol* sourceProperty : getPropertiesOfType(getTypeOfSymbol(sourceSymbol))) {
    if (core::hasFlag(sourceProperty->flags(), ast::SymbolFlags::EnumMember)) {
      ast::Symbol* targetProperty = getPropertyOfType(targetEnumType, sourceProperty->name());
      if (targetProperty == nullptr || !core::hasFlag(targetProperty->flags(), ast::SymbolFlags::EnumMember)) {
        if (errorReporter) {
          errorReporter(&diagnostics::Property_0_is_missing_in_type_1,
                        {symbolToString(sourceProperty),
                         typeToStringEx(getDeclaredTypeOfSymbol(targetSymbol), nullptr /*enclosingDeclaration*/,
                                        TypeFormatFlags::UseFullyQualifiedType)});
        }
        enumRelation_[key] = RelationComparisonResult::Failed;
        return false;
      }
      evaluator::Value sourceValue =
          getEnumMemberValue(ast::getDeclarationOfKind(sourceProperty, ast::Kind::EnumMember)).value;
      evaluator::Value targetValue =
          getEnumMemberValue(ast::getDeclarationOfKind(targetProperty, ast::Kind::EnumMember)).value;
      if (sourceValue != targetValue) {
        if (!evaluator::isNilValue(sourceValue) && !evaluator::isNilValue(targetValue)) {
          if (errorReporter) {
            errorReporter(
                &diagnostics::Each_declaration_of_0_1_differs_in_its_value_where_2_was_expected_but_3_was_given,
                {symbolToString(targetSymbol), symbolToString(targetProperty), valueToString(targetValue),
                 valueToString(sourceValue)});
          }
          enumRelation_[key] = RelationComparisonResult::Failed;
          return false;
        }
        bool sourceIsString = std::holds_alternative<std::string>(sourceValue);
        bool targetIsString = std::holds_alternative<std::string>(targetValue);
        if (sourceIsString || targetIsString) {
          if (errorReporter) {
            const evaluator::Value& knownStringValue = sourceIsString ? sourceValue : targetValue;
            errorReporter(
                &diagnostics::One_value_of_0_1_is_the_string_2_and_the_other_is_assumed_to_be_an_unknown_numeric_value,
                {symbolToString(targetSymbol), symbolToString(targetProperty), valueToString(knownStringValue)});
          }
          enumRelation_[key] = RelationComparisonResult::Failed;
          return false;
        }
      }
    }
  }
  enumRelation_[key] = RelationComparisonResult::Succeeded;
  return true;
}

bool Checker::checkTypeAssignableTo(Type* source, Type* target, ast::Node* errorNode,
                                    const diagnostics::Message* headMessage) {
  return checkTypeRelatedToEx(source, target, &assignableRelation_, errorNode, headMessage, nullptr);
}

bool Checker::checkTypeAssignableToEx(Type* source, Type* target, ast::Node* errorNode,
                                      const diagnostics::Message* headMessage,
                                      std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  return checkTypeRelatedToEx(source, target, &assignableRelation_, errorNode, headMessage, diagnosticOutput);
}

bool Checker::checkTypeComparableTo(Type* source, Type* target, ast::Node* errorNode,
                                    const diagnostics::Message* headMessage) {
  return checkTypeRelatedToEx(source, target, &comparableRelation_, errorNode, headMessage, nullptr);
}

bool Checker::checkTypeRelatedTo(Type* source, Type* target, Relation* relation, ast::Node* errorNode) {
  return checkTypeRelatedToEx(source, target, relation, errorNode, nullptr, nullptr);
}

bool Checker::checkTypeRelatedToEx(Type* source, Type* target, Relation* relation, ast::Node* errorNode,
                                   const diagnostics::Message* headMessage,
                                   std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  Relater* r = getRelater();
  r->relation_ = relation;
  r->errorNode_ = errorNode;
  uint64_t before = orderSensitiveComparisons_;
  r->relationCount_ = (16'000'000 - static_cast<int64_t>(relation->size())) / 8;
  Ternary result = r->isRelatedToEx(source, target, RecursionFlags::Both, errorNode != nullptr /*reportErrors*/,
                                    headMessage, IntersectionState::None);
  if (r->overflow_) {
    CacheHashKey id =
        getRelationKey(source, target, IntersectionState::None, relation == &identityRelation_, false).first;
    relation->set(id, RelationComparisonResult::Failed | RelationComparisonResult::ComplexityOverflow);
    TSPP_CENSUS_RECORD(RelationComplexity);
    noteOrderDependence();
    ast::Node* node = errorNode != nullptr ? errorNode : currentNode_;
    reportDiagnostic(newDiagnosticForNode(node, diagnostics::Excessive_complexity_comparing_types_0_and_1,
                                          {typeToString(source), typeToString(target)}),
                     diagnosticOutput);
  } else if (r->errorChain_ != nullptr) {
    // Count nested comparisons too. Stopping at a different depth can change the explanation
    // even when both checks fail.
    if (orderSensitiveComparisons_ != before) {
      noteOrderDependence();
    }
    if (headMessage != nullptr && errorNode != nullptr && result == Ternary::False && source->symbol != nullptr) {
      if (const ExportTypeLinks* links = exportTypeLinks_.tryGet(source->symbol);
          links != nullptr && links->originatingImport != nullptr && !ast::isImportCall(links->originatingImport)) {
        if (checkTypeRelatedTo(getTypeOfSymbol(links->target), target, relation, nullptr /*errorNode*/)) {
          r->relatedInfo_.push_back(newDiagnosticForNode(
              links->originatingImport,
              diagnostics::
                  Type_originates_at_this_import_A_namespace_style_import_cannot_be_called_or_constructed_and_will_cause_a_failure_at_runtime_Consider_using_a_default_import_or_import_require_here_instead));
        }
      }
    }
    reportDiagnostic(createDiagnosticChainFromErrorChain(r->errorChain_, r->errorNode_, r->relatedInfo_),
                     diagnosticOutput);
  }
  putRelater(r);
  return result != Ternary::False;
}

void Checker::reportDiagnostic(ast::DiagnosticPtr diagnostic, std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  if (diagnostic != nullptr) {
    if (diagnosticOutput != nullptr) {
      diagnosticOutput->push_back(std::move(diagnostic));
    } else {
      addDiagnostic(std::move(diagnostic));
    }
  }
}

bool Checker::checkTypeAssignableToAndOptionallyElaborate(Type* source, Type* target, ast::Node* errorNode,
                                                          ast::Node* expr, const diagnostics::Message* headMessage,
                                                          std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  return checkTypeRelatedToAndOptionallyElaborate(source, target, &assignableRelation_, errorNode, expr, headMessage,
                                                  diagnosticOutput);
}

bool Checker::checkTypeRelatedToAndOptionallyElaborate(Type* source, Type* target, Relation* relation,
                                                       ast::Node* errorNode, ast::Node* expr,
                                                       const diagnostics::Message* headMessage,
                                                       std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  if (isTypeRelatedTo(source, target, relation)) {
    return true;
  }
  if (errorNode != nullptr && !elaborateError(expr, source, target, relation, headMessage, diagnosticOutput)) {
    return checkTypeRelatedToEx(source, target, relation, errorNode, headMessage, diagnosticOutput);
  }
  return false;
}

bool Checker::elaborateError(ast::Node* node, Type* source, Type* target, Relation* relation,
                             const diagnostics::Message* headMessage,
                             std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  if (node == nullptr || isOrHasGenericConditional(target)) {
    return false;
  }
  if (compilerOptions_.noCheck == core::Tristate::True) {
    return false;
  }
  if (elaborateDidYouMeanToCallOrConstruct(node, source, target, relation, SignatureKind::Construct, headMessage,
                                           diagnosticOutput) ||
      elaborateDidYouMeanToCallOrConstruct(node, source, target, relation, SignatureKind::Call, headMessage,
                                           diagnosticOutput)) {
    return true;
  }
  switch (node->kind) {
    case ast::Kind::AsExpression:
      if (!ast::isConstAssertion(node)) {
        break;
      }
      [[fallthrough]];
    case ast::Kind::JsxExpression:
    case ast::Kind::ParenthesizedExpression:
      return elaborateError(node->expression(), source, target, relation, headMessage, diagnosticOutput);
    case ast::Kind::BinaryExpression: {
      ast::Kind op = node->asBinaryExpression()->operatorToken->kind;
      if (op == ast::Kind::EqualsToken || op == ast::Kind::CommaToken) {
        return elaborateError(node->asBinaryExpression()->right, source, target, relation, headMessage,
                              diagnosticOutput);
      }
      break;
    }
    case ast::Kind::ObjectLiteralExpression:
      return elaborateObjectLiteral(node, source, target, relation, diagnosticOutput);
    case ast::Kind::ArrayLiteralExpression:
      return elaborateArrayLiteral(node, source, target, relation, diagnosticOutput);
    case ast::Kind::ArrowFunction:
      return elaborateArrowFunction(node, source, target, relation, diagnosticOutput);
    case ast::Kind::JsxAttributes:
      return elaborateJsxComponents(node, source, target, relation, diagnosticOutput);
    default:
      break;
  }
  return false;
}

bool Checker::elaborateDidYouMeanToCallOrConstruct(ast::Node* node, Type* source, Type* target, Relation* relation,
                                                   SignatureKind kind, const diagnostics::Message* headMessage,
                                                   std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  auto sigs = getSignaturesOfType(source, kind);
  bool matchesReturn = false;
  for (Signature* s : sigs) {
    Type* returnType = getReturnTypeOfSignature(s);
    if (!core::hasFlag(returnType->flags, TypeFlags::Any | TypeFlags::Never) &&
        checkTypeRelatedTo(returnType, target, relation, nullptr /*errorNode*/)) {
      matchesReturn = true;
      break;
    }
  }
  if (matchesReturn) {
    std::vector<ast::DiagnosticPtr> diags;
    if (!checkTypeRelatedToEx(source, target, relation, node, headMessage, &diags) && !diags.empty()) {
      ast::DiagnosticPtr diagnostic = std::move(diags[0]);
      const diagnostics::Message& message = kind == SignatureKind::Construct
                                                ? diagnostics::Did_you_mean_to_use_new_with_this_expression
                                                : diagnostics::Did_you_mean_to_call_this_expression;
      diagnostic->addRelatedInfo(newDiagnosticForNode(node, message));
      reportDiagnostic(std::move(diagnostic), diagnosticOutput);
      return true;
    }
  }
  return false;
}

bool Checker::elaborateObjectLiteral(ast::Node* node, Type* source, Type* target, Relation* relation,
                                     std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  if (core::hasFlag(target->flags, TypeFlags::Primitive | TypeFlags::Never)) {
    return false;
  }
  bool reportedError = false;
  for (ast::Node* prop : node->properties()) {
    if (ast::isSpreadAssignment(prop)) {
      continue;
    }
    Type* nameType = getLiteralTypeFromProperty(getSymbolOfDeclaration(prop), TypeFlags::StringOrNumberLiteralOrUnique,
                                                false /*includeNumericName*/);
    if (nameType == nullptr || core::hasFlag(nameType->flags, TypeFlags::Never)) {
      continue;
    }
    switch (prop->kind) {
      case ast::Kind::SetAccessor:
      case ast::Kind::GetAccessor:
      case ast::Kind::MethodDeclaration:
      case ast::Kind::ShorthandPropertyAssignment:
        reportedError = elaborateElement(source, target, relation, prop->name(), nullptr, nameType, nullptr, {},
                                         diagnosticOutput) ||
                        reportedError;
        break;
      case ast::Kind::PropertyAssignment: {
        const diagnostics::Message* message =
            ast::isComputedNonLiteralName(prop->name())
                ? &diagnostics::Type_of_computed_property_s_value_is_0_which_is_not_assignable_to_type_1
                : nullptr;
        reportedError = elaborateElement(source, target, relation, prop->name(), prop->initializer(), nameType, message,
                                         {}, diagnosticOutput) ||
                        reportedError;
        break;
      }
      default:
        break;
    }
  }
  return reportedError;
}

bool Checker::elaborateArrayLiteral(ast::Node* node, Type* source, Type* target, Relation* relation,
                                    std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  if (core::hasFlag(target->flags, TypeFlags::Primitive | TypeFlags::Never)) {
    return false;
  }
  if (!isTupleLikeType(source)) {
    pushContextualType(node, target, false /*isCache*/);
    source = checkArrayLiteral(node, CheckMode::Contextual | CheckMode::ForceTuple);
    popContextualType();
    if (!isTupleLikeType(source)) {
      return false;
    }
  }
  bool reportedError = false;
  std::span<ast::Node* const> elements = node->elements();
  for (size_t i = 0; i < elements.size(); ++i) {
    ast::Node* element = elements[i];
    if (ast::isOmittedExpression(element) ||
        (isTupleLikeType(target) &&
         getPropertyOfType(target, jsnum::Number(static_cast<double>(i)).toString()) == nullptr)) {
      continue;
    }
    Type* nameType = getNumberLiteralType(jsnum::Number(static_cast<double>(i)));
    ast::Node* checkNode = getEffectiveCheckNode(element);
    reportedError =
        elaborateElement(source, target, relation, checkNode, checkNode, nameType, nullptr, {}, diagnosticOutput) ||
        reportedError;
  }
  return reportedError;
}

bool Checker::elaborateElement(Type* source, Type* target, Relation* relation, ast::Node* prop, ast::Node* next,
                               Type* nameType, const diagnostics::Message* errorMessage,
                               const std::function<ast::DiagnosticPtr(ast::Node*)>& diagnosticFactory,
                               std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  Type* targetPropType = getBestMatchIndexedAccessTypeOrUndefined(source, target, nameType);
  if (targetPropType == nullptr || core::hasFlag(targetPropType->flags, TypeFlags::IndexedAccess)) {
    return false;
  }
  Type* sourcePropType = getIndexedAccessTypeOrUndefined(source, nameType, AccessFlags::None, nullptr, nullptr);
  if (sourcePropType == nullptr || checkTypeRelatedTo(sourcePropType, targetPropType, relation, nullptr)) {
    return false;
  }
  if (next != nullptr &&
      elaborateError(next, sourcePropType, targetPropType, relation, nullptr /*headMessage*/, diagnosticOutput)) {
    return true;
  }
  std::vector<ast::DiagnosticPtr> diags;
  Type* specificSource = sourcePropType;
  if (next != nullptr) {
    specificSource = checkExpressionForMutableLocationWithContextualType(next, sourcePropType);
  }
  if (diagnosticFactory) {
    // Use the custom diagnostic factory if provided (e.g., for JSX text children with dynamic error messages)
    diags.push_back(diagnosticFactory(prop));
  } else if (exactOptionalPropertyTypes_ && isExactOptionalPropertyMismatch(specificSource, targetPropType)) {
    diags.push_back(newDiagnosticForNode(
        prop,
        diagnostics::
            Type_0_is_not_assignable_to_type_1_with_exactOptionalPropertyTypes_Colon_true_Consider_adding_undefined_to_the_type_of_the_target,
        {typeToString(specificSource), typeToString(targetPropType)}));
  } else {
    std::string propName = getPropertyNameFromIndex(nameType, nullptr /*accessNode*/);
    ast::Symbol* targetPropSym = getPropertyOfType(target, propName);
    ast::Symbol* sourcePropSym = getPropertyOfType(source, propName);
    bool targetIsOptional =
        targetPropSym != nullptr && core::hasFlag(targetPropSym->flags(), ast::SymbolFlags::Optional);
    bool sourceIsOptional =
        sourcePropSym != nullptr && core::hasFlag(sourcePropSym->flags(), ast::SymbolFlags::Optional);
    targetPropType = removeMissingType(targetPropType, targetIsOptional);
    sourcePropType = removeMissingType(sourcePropType, targetIsOptional && sourceIsOptional);
    bool result = checkTypeRelatedToEx(specificSource, targetPropType, relation, prop, errorMessage, &diags);
    if (result && specificSource != sourcePropType) {
      checkTypeRelatedToEx(sourcePropType, targetPropType, relation, prop, errorMessage, &diags);
    }
  }
  if (diags.empty()) {
    return false;
  }
  ast::DiagnosticPtr diagnostic = std::move(diags[0]);
  std::string propertyName;
  ast::Symbol* targetProp = nullptr;
  if (isTypeUsableAsPropertyName(nameType)) {
    propertyName = getPropertyNameFromType(nameType);
    targetProp = getPropertyOfType(target, propertyName);
  }
  bool issuedElaboration = false;
  if (targetProp == nullptr) {
    IndexInfo* indexInfo = getApplicableIndexInfo(target, nameType);
    if (indexInfo != nullptr && indexInfo->declaration != nullptr &&
        !program_.isSourceFileDefaultLibrary(ast::getSourceFileOfNode(indexInfo->declaration)->parseOptions.pathKey)) {
      issuedElaboration = true;
      diagnostic->addRelatedInfo(
          newDiagnosticForNode(indexInfo->declaration, diagnostics::The_expected_type_comes_from_this_index_signature));
    }
  }
  if (!issuedElaboration && ((targetProp != nullptr && !targetProp->declarations().empty()) ||
                             (target->symbol != nullptr && !target->symbol->declarations().empty()))) {
    ast::Node* targetNode = (targetProp != nullptr && !targetProp->declarations().empty())
                                ? targetProp->declarations()[0]
                                : target->symbol->declarations()[0];
    if (propertyName.empty() || core::hasFlag(nameType->flags, TypeFlags::UniqueESSymbol)) {
      propertyName = typeToString(nameType);
    }
    if (!program_.isSourceFileDefaultLibrary(ast::getSourceFileOfNode(targetNode)->parseOptions.pathKey)) {
      diagnostic->addRelatedInfo(newDiagnosticForNode(
          targetNode, diagnostics::The_expected_type_comes_from_property_0_which_is_declared_here_on_type_1,
          {propertyName, typeToString(target)}));
    }
  }
  reportDiagnostic(std::move(diagnostic), diagnosticOutput);
  return true;
}

Type* Checker::getBestMatchIndexedAccessTypeOrUndefined(Type* source, Type* target, Type* nameType) {
  Type* idx = getIndexedAccessTypeOrUndefined(target, nameType, AccessFlags::None, nullptr, nullptr);
  if (idx != nullptr) {
    return idx;
  }
  if (core::hasFlag(target->flags, TypeFlags::Union)) {
    Type* best =
        getBestMatchingType(source, target, [this](Type* s, Type* t) { return compareTypesAssignable(s, t, false); });
    if (best != nullptr) {
      return getIndexedAccessTypeOrUndefined(best, nameType, AccessFlags::None, nullptr, nullptr);
    }
  }
  return nullptr;
}

Type* Checker::checkExpressionForMutableLocationWithContextualType(ast::Node* next, Type* sourcePropType) {
  pushContextualType(next, sourcePropType, false /*isCache*/);
  Type* result = checkExpressionForMutableLocation(next, CheckMode::Contextual);
  popContextualType();
  return result;
}

bool Checker::elaborateArrowFunction(ast::Node* node, Type* source, Type* target, Relation* relation,
                                     std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  if (ast::isBlock(node->body())) {
    return false;
  }
  for (ast::Node* p : node->parameters()) {
    if (hasType(p)) {
      return false;
    }
  }
  Signature* sourceSig = getSingleCallSignature(source);
  if (sourceSig == nullptr) {
    return false;
  }
  auto targetSignatures = getSignaturesOfType(target, SignatureKind::Call);
  if (targetSignatures.empty()) {
    return false;
  }
  ast::Node* returnExpression = node->body();
  Type* sourceReturn = getReturnTypeOfSignature(sourceSig);
  std::vector<Type*> targetReturnTypes;
  targetReturnTypes.reserve(targetSignatures.size());
  for (Signature* s : targetSignatures) {
    targetReturnTypes.push_back(getReturnTypeOfSignature(s));
  }
  Type* targetReturn = getUnionType(targetReturnTypes);
  if (checkTypeRelatedTo(sourceReturn, targetReturn, relation, nullptr /*errorNode*/)) {
    return false;
  }
  if (returnExpression != nullptr && elaborateError(returnExpression, sourceReturn, targetReturn, relation,
                                                    nullptr /*headMessage*/, diagnosticOutput)) {
    return true;
  }
  std::vector<ast::DiagnosticPtr> diags;
  checkTypeRelatedToEx(sourceReturn, targetReturn, relation, returnExpression, nullptr /*headMessage*/, &diags);
  if (!diags.empty()) {
    ast::DiagnosticPtr diagnostic = std::move(diags[0]);
    if (target->symbol != nullptr && !target->symbol->declarations().empty()) {
      diagnostic->addRelatedInfo(
          newDiagnosticForNode(target->symbol->declarations()[0],
                               diagnostics::The_expected_type_comes_from_the_return_type_of_this_signature));
    }
    if (!core::hasFlag(ast::getFunctionFlags(node), ast::FunctionFlags::Async) &&
        getTypeOfPropertyOfType(sourceReturn, "then") == nullptr &&
        checkTypeRelatedTo(createPromiseType(sourceReturn), targetReturn, relation, nullptr /*errorNode*/)) {
      diagnostic->addRelatedInfo(newDiagnosticForNode(node, diagnostics::Did_you_mean_to_mark_this_function_as_async));
    }
    reportDiagnostic(std::move(diagnostic), diagnosticOutput);
    return true;
  }
  return false;
}

bool Checker::isWeakType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Object)) {
    StructuredType* resolved = resolveStructuredTypeMembers(t);
    const StructuredTypeExtra* extra = structuredExtra(resolved);
    if ((extra != nullptr && (!extra->signatures.empty() || !extra->indexInfos.empty())) ||
        getPropertyCountOfType(t) == 0) {
      return false;
    }
    for (ast::Symbol* p : getLayoutPropertiesOfType(t)) {
      if (!core::hasFlag(p->flags(), ast::SymbolFlags::Optional)) {
        return false;
      }
    }
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::Substitution)) {
    return isWeakType(t->asSubstitutionType()->baseType);
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    for (Type* m : t->types()) {
      if (!isWeakType(m)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

bool Checker::hasCommonProperties(Type* source, Type* target, bool isComparingJsxAttributes) {
  for (ast::Symbol* prop : getPropertiesOfType(source)) {
    if (isKnownProperty(target, prop->name(), isComparingJsxAttributes)) {
      return true;
    }
  }
  return false;
}

bool Checker::isKnownProperty(Type* targetType, std::string_view name, bool isComparingJsxAttributes) {
  if (core::hasFlag(targetType->flags, TypeFlags::Object)) {
    if (getPropertyOfObjectType(targetType, name) != nullptr ||
        getApplicableIndexInfoForName(targetType, name) != nullptr ||
        (isLateBoundName(name) && getIndexInfoOfType(targetType, stringType_) != nullptr) ||
        (isComparingJsxAttributes && isHyphenatedJsxName(name))) {
      return true;
    }
  }
  if (core::hasFlag(targetType->flags, TypeFlags::Substitution)) {
    return isKnownProperty(targetType->asSubstitutionType()->baseType, name, isComparingJsxAttributes);
  }
  if (core::hasFlag(targetType->flags, TypeFlags::UnionOrIntersection) && isExcessPropertyCheckTarget(targetType)) {
    for (Type* t : targetType->types()) {
      if (isKnownProperty(t, name, isComparingJsxAttributes)) {
        return true;
      }
    }
  }
  return false;
}

namespace {

bool isInstantiatedMethodType(Type* t) {
  return t->kind == TypeKind::Object && t->asObjectType()->mapper != nullptr && t->symbol != nullptr &&
         core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Method);
}

bool isInstantiatedFunctionType(Type* t) {
  if (t->kind != TypeKind::Object || t->asObjectType()->mapper == nullptr || t->symbol == nullptr) {
    return false;
  }
  return core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Method) ||
         (core::hasFlag(t->symbol->flags(), ast::SymbolFlags::TypeLiteral) && t->symbol->declarations().size() == 1 &&
          ast::isFunctionTypeNode(t->symbol->declarations().front()));
}

}  // namespace

// tsgo counts a repeated type only if it is at least as new as the previous one. A task
// knows the creation order within this file. Treat types it picked up from elsewhere as
// already available. Comparing ids across tasks would depend on who reserved a block first.
bool Checker::isNewerInStore(Type* t, Type* last, bool inferring) {
  if (last == nullptr || t == last) {
    return true;
  }
  bool here = madeInCurrentFile(t);
  bool previousHere = madeInCurrentFile(last);
  if (here || previousHere) {
    return here && (!previousHere || t->id >= last->id);
  }
  // A type is made after its parts, so a taller type is usually newer. Methods are usually
  // instantiated when reached, but an earlier loop may already have resolved [Symbol.iterator].
  if (typeRank(t).height >= typeRank(last).height) {
    return true;
  }
  if (!isInstantiatedMethodType(t)) {
    return false;
  }
  if (inferring && isLateBoundName(t->symbol->name()) && varianceStack_.empty()) {
    noteOrderDependence();
  }
  return true;
}

struct Checker::ComparisonNesting {
  bool possible = false;
  bool variable = false;
  Type* mustFollow = nullptr;
};

bool Checker::isDeeplyNestedType(Type* t, std::span<Type* const> stack, size_t maxDepth, Type** previous,
                                 ComparisonNesting* comparison) {
  if (stack.size() >= maxDepth) {
    Type* target = getRecursionIdentityTarget(t);
    if (core::hasFlag(target->flags, TypeFlags::Intersection)) {
      for (Type* member : target->types()) {
        if (isDeeplyNestedType(member, stack, maxDepth, previous, comparison)) {
          return true;
        }
      }
    } else {
      RecursionId identity = getRecursionIdentityFromTarget(target);
      size_t count = 0;
      if (shareInstantiationMaps_) {
        size_t matches = 0;
        Type* last = nullptr;
        bool compare = comparison != nullptr && varianceStack_.empty();
        bool reference =
            compare && target->kind == TypeKind::TypeReference && target->asTypeReference()->node == nullptr;
        bool generic =
            compare && !isArrayOrTupleType(target) &&
            (reference ||
             (target->symbol != nullptr && core::hasFlag(target->symbol->flags(), ast::SymbolFlags::TypeLiteral)) ||
             (target->alias != nullptr && !target->alias->typeArguments.empty()));
        size_t occurrences = 0;
        size_t possible = 0;
        Type* prior = nullptr;
        bool variable = false;
        bool otherReference = false;
        auto sameGeneric = [&](Type* r) { return r->target() == target->target(); };
        for (Type* s : stack) {
          bool match = hasMatchingRecursionIdentity(s, identity);
          // An annotation and an implicit instantiation share a cache key.
          // If the annotation got there first, its reference has a private
          // recursion identity. Count it too when considering another order.
          bool instance = reference && anyRecursionReference(s, sameGeneric);
          if (compare && (match || instance)) {
            ++occurrences;
            // A class's this type shares its symbol. Seeing that symbol
            // again need not mean we compared two generic applications.
            otherReference |= instance && s != stack.back();
            if (prior == nullptr || prior == s || !generic) {
              ++possible;
            } else if (!knownBefore(s, prior)) {
              // The step can count. Only an unknown order can reverse it.
              ++possible;
              variable |= !knownBefore(prior, s);
            }
            if (possible >= maxDepth) {
              comparison->possible = true;
              comparison->variable |= variable && (!reference || otherReference);
              // With exactly enough matches the last step must count.
              if (reference && target == stack.back() && s == target) {
                comparison->mustFollow = occurrences == maxDepth ? prior : nullptr;
              }
            }
            prior = s;
          }
          if (!match) {
            continue;
          }
          if (++matches == maxDepth && comparison == nullptr && varianceStack_.empty()) {
            ++orderSensitiveComparisons_;
          }
          bool track = previous != nullptr && last != nullptr && s != last && varianceStack_.empty();
          bool newer;
          if (track && isInstantiatedFunctionType(s) && isInstantiatedFunctionType(last)) {
            // A file-specific query runs alone before the workers start. Otherwise
            // an earlier file can instantiate a method through an alias or a
            // cached comparison without ever looking up the method's symbol.
            if (activeTask_ != nullptr && store_->isFirstFile(activeTask_->visitedFile())) {
              newer = s->id >= last->id;
            } else {
              // Inspect one more level for candidates that depend on this
              // cutoff. A further repeat is itself an uncertain stop.
              *previous = last;
              newer = matches > maxDepth;
            }
          } else {
            // Compare the whole intersection even if only one member repeats. The
            // first two matches can descend and the third can still be newer.
            if (track && s == stack.back()) {
              *previous = last;
            }
            newer = isNewerInStore(s, last, maxDepth == 2 /*inference*/);
          }
          if (newer && ++count >= maxDepth) {
            return true;
          }
          last = s;
        }
      } else {
        TypeId lastTypeId = 0;
#ifdef TSPP_CENSUS
        size_t censusMatches = 0;
        bool censusRecorded = false;
#endif
        for (Type* s : stack) {
          if (hasMatchingRecursionIdentity(s, identity)) {
#ifdef TSPP_CENSUS
            // Once the matches alone reach maxDepth, the id test decides the result.
            if (++censusMatches >= maxDepth && !censusRecorded) {
              TSPP_CENSUS_RECORD(NestingIdTest);
              censusRecorded = true;
            }
#endif
            // We only count occurrences with a higher type id than the previous occurrence, since higher
            // type ids are an indicator of newer instantiations caused by recursion.
            if (s->id >= lastTypeId) {
              ++count;
              if (count >= maxDepth) {
                return true;
              }
            }
            lastTypeId = s->id;
          }
        }
      }
    }
  }
  return false;
}

bool Checker::hasMatchingRecursionIdentity(Type* t, RecursionId identity) {
  Type* target = getRecursionIdentityTarget(t);
  if (core::hasFlag(target->flags, TypeFlags::Intersection)) {
    for (Type* member : target->types()) {
      if (hasMatchingRecursionIdentity(member, identity)) {
        return true;
      }
    }
    return false;
  }
  return getRecursionIdentityFromTarget(target) == identity;
}

RecursionId Checker::getRecursionIdentity(Type* t) {
  return getRecursionIdentityFromTarget(getRecursionIdentityTarget(t));
}

// Get the recursion identity target type from a type. Recursively (a) obtain the target object type of an
// indexed access (i.e. the T in T[K]), and (b) unwrap nested homomorphic mapped types and return the deepest
// target type that has a symbol. The unwrapping better preserves unique type identities for mapped types applied
// to explicitly written object literals. For example in `Mapped<{ x: Mapped<{ x: Mapped<{ x: string }>}>}>`,
// each of the mapped type applications will have a unique recursion identity (that of their target object type
// literal) and thus avoid appearing deeply nested.
Type* Checker::getRecursionIdentityTarget(Type* t, bool cachedOnly) {
  if (core::hasFlag(t->flags, TypeFlags::IndexedAccess)) {
    return getRecursionIdentityTarget(t->asIndexedAccessType()->objectType, cachedOnly);
  }
  if ((t->objectFlags & ObjectFlags::InstantiatedMapped) == ObjectFlags::InstantiatedMapped) {
    Type* target = cachedOnly ? mappedModifiersType(t->asMappedType()) : getModifiersTypeFromMappedType(t);
    if (target != nullptr && (target->symbol != nullptr ||
                              (core::hasFlag(target->flags, TypeFlags::Intersection) &&
                               std::ranges::any_of(target->types(), [](Type* m) { return m->symbol != nullptr; })))) {
      return getRecursionIdentityTarget(target, cachedOnly);
    }
  }
  return t;
}

// The recursion identity of a type is an object identity that is shared among multiple instantiations of the type.
// We track recursion identities in order to identify deeply nested and possibly infinite type instantiations with
// the same origin. For example, when type parameters are in scope in an object type such as { x: T }, all
// instantiations of that type have the same recursion identity. The default recursion identity is the object
// identity of the type, meaning that every type is unique. Generally, types with constituents that could circularly
// reference the type have a recursion identity that differs from the object identity.
RecursionId Checker::getRecursionIdentityFromTarget(Type* t) {
  // Object and array literals are known not to contain recursive references and don't need a recursion identity.
  if (core::hasFlag(t->flags, TypeFlags::Object) && !isObjectOrArrayLiteralType(t)) {
    if (core::hasFlag(t->objectFlags, ObjectFlags::Reference) && t->asTypeReference()->node != nullptr) {
      // Deferred type references are tracked through their associated AST node. This gives us finer
      // granularity than using their associated target because each manifest type reference has a
      // unique AST node.
      return t->asTypeReference()->node;
    }
    if (t->symbol != nullptr &&
        !(core::hasFlag(t->objectFlags, ObjectFlags::Anonymous) &&
          core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Class)) &&
        !core::hasFlag(t->objectFlags, ObjectFlags::FromTypeNode)) {
      // We track object types that have a symbol by that symbol (representing the origin of the type), but
      // exclude the static sides of classes (since they share their symbols with the instance sides) and type
      // references that originate in resolution of AST type nodes (since such type nodes cannot be the source
      // of generative recursion without first being instantiated).
      return t->symbol;
    }
    if (isTupleType(t) && !core::hasFlag(t->objectFlags, ObjectFlags::FromTypeNode)) {
      return t->target();
    }
  }
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter) && t->symbol != nullptr) {
    // We use the symbol of the type parameter such that all "fresh" instantiations of that type parameter
    // have the same recursion identity.
    return t->symbol;
  }
  if (core::hasFlag(t->flags, TypeFlags::Conditional)) {
    // The root object represents the origin of the conditional type
    return t->asConditionalType()->root;
  }
  return t;
}

Type* Checker::getBestMatchingType(Type* source, Type* target, const SimpleTypeComparer& isRelatedTo) {
  if (Type* t = findMatchingDiscriminantType(source, target, isRelatedTo); t != nullptr) {
    return t;
  }
  if (Type* t = findMatchingTypeReferenceOrTypeAliasReference(source, target); t != nullptr) {
    return t;
  }
  if (Type* t = findBestTypeForObjectLiteral(source, target); t != nullptr) {
    return t;
  }
  if (Type* t = findBestTypeForInvokable(source, target, SignatureKind::Call); t != nullptr) {
    return t;
  }
  if (Type* t = findBestTypeForInvokable(source, target, SignatureKind::Construct); t != nullptr) {
    return t;
  }
  return findMostOverlappyType(source, target);
}

Type* Checker::findMatchingTypeReferenceOrTypeAliasReference(Type* source, Type* unionTarget) {
  ObjectFlags sourceObjectFlags = source->objectFlags;
  if (core::hasFlag(sourceObjectFlags, ObjectFlags::Reference | ObjectFlags::Anonymous) &&
      core::hasFlag(unionTarget->flags, TypeFlags::Union)) {
    for (Type* target : unionTarget->types()) {
      if (core::hasFlag(target->flags, TypeFlags::Object)) {
        ObjectFlags overlapObjFlags = sourceObjectFlags & target->objectFlags;
        if (core::hasFlag(overlapObjFlags, ObjectFlags::Reference) && source->target() == target->target()) {
          return target;
        }
        if (core::hasFlag(overlapObjFlags, ObjectFlags::Anonymous) && source->alias != nullptr &&
            target->alias != nullptr && source->alias->symbol == target->alias->symbol) {
          return target;
        }
      }
    }
  }
  return nullptr;
}

Type* Checker::findBestTypeForInvokable(Type* source, Type* unionTarget, SignatureKind kind) {
  if (!getSignaturesOfType(source, kind).empty()) {
    for (Type* t : unionTarget->types()) {
      if (!getSignaturesOfType(t, kind).empty()) {
        return t;
      }
    }
  }
  return nullptr;
}

Type* Checker::findMostOverlappyType(Type* source, Type* unionTarget) {
  Type* bestMatch = nullptr;
  if (!core::hasFlag(source->flags, TypeFlags::Primitive | TypeFlags::InstantiablePrimitive)) {
    size_t matchingCount = 0;
    for (Type* target : unionTarget->types()) {
      if (!core::hasFlag(target->flags, TypeFlags::Primitive | TypeFlags::InstantiablePrimitive)) {
        std::array<Type*, 2> keys{getIndexType(source), getIndexType(target)};
        Type* overlap = getIntersectionType(keys);
        if (core::hasFlag(overlap->flags, TypeFlags::Index)) {
          // perfect overlap of keys
          return target;
        }
        if (isUnitType(overlap) || core::hasFlag(overlap->flags, TypeFlags::Union)) {
          // We only want to account for literal types otherwise.
          // If we have a union of index types, it seems likely that we
          // needed to elaborate between two generic mapped types anyway.
          size_t length = 1;
          if (core::hasFlag(overlap->flags, TypeFlags::Union)) {
            length =
                static_cast<size_t>(std::ranges::count_if(overlap->types(), [](Type* t) { return isUnitType(t); }));
          }
          if (length >= matchingCount) {
            bestMatch = target;
            matchingCount = length;
          }
        }
      }
    }
  }
  return bestMatch;
}

Type* Checker::findBestTypeForObjectLiteral(Type* source, Type* unionTarget) {
  if (core::hasFlag(source->objectFlags, ObjectFlags::ObjectLiteral) &&
      someType(unionTarget, [this](Type* t) { return isArrayLikeType(t); })) {
    for (Type* t : unionTarget->types()) {
      if (!isArrayLikeType(t)) {
        return t;
      }
    }
  }
  return nullptr;
}

bool Checker::shouldReportUnmatchedPropertyError(Type* source, Type* target) {
  auto typeCallSignatures = getSignaturesOfStructuredType(source, SignatureKind::Call);
  auto typeConstructSignatures = getSignaturesOfStructuredType(source, SignatureKind::Construct);
  auto typeProperties = getPropertiesOfObjectType(source);
  if ((!typeCallSignatures.empty() || !typeConstructSignatures.empty()) && typeProperties.empty()) {
    if ((!getSignaturesOfType(target, SignatureKind::Call).empty() && !typeCallSignatures.empty()) ||
        (!getSignaturesOfType(target, SignatureKind::Construct).empty() && !typeConstructSignatures.empty())) {
      return true;
    }
    return false;
  }
  return true;
}

ast::Symbol* Checker::getUnmatchedProperty(Type* source, Type* target, bool requireOptionalProperties,
                                           bool matchDiscriminantProperties) {
  return getUnmatchedPropertiesWorker(source, target, requireOptionalProperties, matchDiscriminantProperties, nullptr);
}

std::vector<ast::Symbol*> Checker::getUnmatchedProperties(Type* source, Type* target, bool requireOptionalProperties,
                                                          bool matchDiscriminantProperties) {
  std::vector<ast::Symbol*> props;
  getUnmatchedPropertiesWorker(source, target, requireOptionalProperties, matchDiscriminantProperties, &props);
  return props;
}

ast::Symbol* Checker::getUnmatchedPropertiesWorker(Type* source, Type* target, bool requireOptionalProperties,
                                                   bool matchDiscriminantProperties,
                                                   std::vector<ast::Symbol*>* propsOut) {
  for (ast::Symbol* targetProp : getLayoutPropertiesOfType(target)) {
    if (isStaticPrivateIdentifierProperty(targetProp)) {
      continue;
    }
    if (requireOptionalProperties || (!core::hasFlag(targetProp->flags(), ast::SymbolFlags::Optional) &&
                                      !core::hasFlag(targetProp->checkFlags(), ast::CheckFlags::Partial))) {
      ast::Symbol* sourceProp = getPropertyOfType(source, targetProp->name());
      if (sourceProp == nullptr || matchDiscriminantProperties) {
        targetProp = getPropertyOfType(target, targetProp->name());
      }
      if (sourceProp == nullptr) {
        if (propsOut == nullptr) {
          return targetProp;
        }
        propsOut->push_back(targetProp);
      } else if (matchDiscriminantProperties) {
        Type* targetType = getTypeOfSymbol(targetProp);
        if (core::hasFlag(targetType->flags, TypeFlags::Unit)) {
          Type* sourceType = getTypeOfSymbol(sourceProp);
          if (!(core::hasFlag(sourceType->flags, TypeFlags::Any) ||
                getRegularTypeOfLiteralType(sourceType) == getRegularTypeOfLiteralType(targetType))) {
            if (propsOut == nullptr) {
              return targetProp;
            }
            propsOut->push_back(targetProp);
          }
        }
      }
    }
  }
  return nullptr;
}

Type* Checker::getKnownKeysOfTupleType(Type* t) {
  int32_t fixedLength = t->targetTupleType()->fixedLength;
  std::vector<Type*> keys(static_cast<size_t>(fixedLength) + 1);
  for (int32_t i = 0; i < fixedLength; ++i) {
    keys[i] = getStringLiteralType(std::to_string(i));
  }
  keys[fixedLength] = getIndexType(t->targetTupleType()->readonly ? globalReadonlyArrayType_ : globalArrayType_);
  return getUnionType(keys);
}

std::span<ast::Symbol* const> excludeProperties(core::Arena& arena, std::span<ast::Symbol* const> properties,
                                                std::span<const std::string_view> excludedProperties) {
  if (excludedProperties.empty() || properties.empty()) {
    return properties;
  }
  std::vector<ast::Symbol*> reduced;
  bool excluded = false;
  for (size_t i = 0; i < properties.size(); ++i) {
    ast::Symbol* prop = properties[i];
    if (std::ranges::find(excludedProperties, prop->name()) == excludedProperties.end()) {
      if (excluded) {
        reduced.push_back(prop);
      }
    } else if (!excluded) {
      reduced.assign(properties.begin(), properties.begin() + static_cast<ptrdiff_t>(i));
      excluded = true;
    }
  }
  if (excluded) {
    return arena.copyArray<ast::Symbol*>(reduced);
  }
  return properties;
}

class TypeDiscriminator final : public Discriminator {
 public:
  TypeDiscriminator(Checker* c, std::span<ast::Symbol* const> props, const SimpleTypeComparer& isRelatedTo)
      : c_(c), props_(props), isRelatedTo_(isRelatedTo) {}
  size_t len() const override { return props_.size(); }
  std::string_view name(size_t index) const override { return props_[index]->name(); }
  bool matches(size_t index, Type* t) const override {
    Type* propType = c_->getTypeOfSymbol(props_[index]);
    Type* singleSlot = nullptr;
    for (Type* s : propType->distributed(singleSlot)) {
      if (isRelatedTo_(s, t) != Ternary::False) {
        return true;
      }
    }
    return false;
  }

 private:
  Checker* c_;
  std::span<ast::Symbol* const> props_;
  const SimpleTypeComparer& isRelatedTo_;
};

// Keep this up-to-date with the same logic within `getApparentTypeOfContextualType`, since they should behave
// similarly
Type* Checker::findMatchingDiscriminantType(Type* source, Type* target, const SimpleTypeComparer& isRelatedTo) {
  if (core::hasFlag(target->flags, TypeFlags::Union) &&
      core::hasFlag(source->flags, TypeFlags::Intersection | TypeFlags::Object)) {
    if (Type* match = getMatchingUnionConstituentForType(target, source); match != nullptr) {
      return match;
    }
    std::vector<ast::Symbol*> discriminantProperties = findDiscriminantProperties(getPropertiesOfType(source), target);
    if (!discriminantProperties.empty()) {
      TypeDiscriminator discriminator(this, discriminantProperties, isRelatedTo);
      if (Type* discriminated = discriminateTypeByDiscriminableItems(target, discriminator); discriminated != target) {
        return discriminated;
      }
    }
  }
  return nullptr;
}

std::vector<ast::Symbol*> Checker::findDiscriminantProperties(std::span<ast::Symbol* const> sourceProperties,
                                                              Type* target) {
  std::vector<ast::Symbol*> result;
  for (ast::Symbol* sourceProperty : sourceProperties) {
    if (isDiscriminantProperty(target, sourceProperty->name())) {
      result.push_back(sourceProperty);
    }
  }
  return result;
}

bool Checker::isDiscriminantProperty(Type* t, std::string_view name) {
  if (t != nullptr && core::hasFlag(t->flags, TypeFlags::Union)) {
    ast::Symbol* prop = getUnionOrIntersectionProperty(t, name, false /*skipObjectFunctionPropertyAugment*/);
    if (prop != nullptr && core::hasFlag(prop->checkFlags(), ast::CheckFlags::SyntheticProperty)) {
      if (!core::hasFlag(prop->checkFlags(), ast::CheckFlags::IsDiscriminantComputed)) {
        if (isPreludeSymbol(prop)) {
          return (prop->checkFlags() & ast::CheckFlags::NonUniformAndLiteral) ==
                     ast::CheckFlags::NonUniformAndLiteral &&
                 !isGenericType(getTypeOfSymbol(prop));
        }
        if (shareInstantiationMaps_) {
          // IsDiscriminantComputed set first stops recursion, but another task would read it as "not a
          // discriminant". This task's stack stops its recursion; the symbol gets both flags at once when done.
          if (std::ranges::find(computingDiscriminants_, prop) != computingDiscriminants_.end()) {
            return false;
          }
          computingDiscriminants_.push_back(prop);
          bool discriminant =
              (prop->checkFlags() & ast::CheckFlags::NonUniformAndLiteral) == ast::CheckFlags::NonUniformAndLiteral &&
              !isGenericType(getTypeOfSymbol(prop));
          computingDiscriminants_.pop_back();
          prop->orCheckFlags(discriminant ? ast::CheckFlags::IsDiscriminantComputed | ast::CheckFlags::IsDiscriminant
                                          : ast::CheckFlags::IsDiscriminantComputed);
          return discriminant;
        }
        prop->setCheckFlags(prop->checkFlags() | ast::CheckFlags::IsDiscriminantComputed);
        if ((prop->checkFlags() & ast::CheckFlags::NonUniformAndLiteral) == ast::CheckFlags::NonUniformAndLiteral &&
            !isGenericType(getTypeOfSymbol(prop))) {
          prop->setCheckFlags(prop->checkFlags() | ast::CheckFlags::IsDiscriminant);
        }
      }
      return core::hasFlag(prop->checkFlags(), ast::CheckFlags::IsDiscriminant);
    }
  }
  return false;
}

// Return the name of a discriminant property for which it was possible and feasible to construct a map of
// constituent types keyed by the literal types of the property by that name in each constituent type. Return
// an empty string if no such discriminant property exists.
Type* Checker::getMatchingUnionConstituentForType(Type* unionType, Type* t) {
  std::string_view keyPropertyName = getKeyPropertyName(unionType);
  if (keyPropertyName.empty()) {
    return nullptr;
  }
  Type* propType = getTypeOfPropertyOfType(t, keyPropertyName);
  if (propType == nullptr) {
    return nullptr;
  }
  return getConstituentTypeForKeyType(unionType, propType);
}

std::string_view Checker::getKeyPropertyName(Type* t) {
  UnionType* u = t->asUnionType();
  auto compute = [&] {
    if (unionKeyPropertyName(u).empty()) {
      computeKeyPropertyNameAndMap(t);
    }
  };
  if (usesOverlay(t)) {
    compute();
  } else {
    // The key property name and constituent map are one group, claimed like a type's members.
    // If waiting would never end, this task computes them into an overlay of its own.
    resolveTypeGroup(t, reinterpret_cast<const char*>(t) + 1, Type::kKeyPropertyClaimedBit,
                     Type::kKeyPropertyCompleteBit, compute, [&] {
                       PreludeTypeOverlay* ov = privatizeType(t);
                       ov->keyPropertyName = {};
                       ov->constituentMap = nullptr;
                       compute();
                     });
  }
  std::string_view keyName = unionKeyPropertyName(u);
  if (keyName == ast::internalSymbolNameMissing) {
    return {};
  }
  return keyName;
}

// Given a union type for which getKeyPropertyName returned a non-empty string, return the constituent
// that corresponds to the given key type for that property name.
Type* Checker::getConstituentTypeForKeyType(Type* t, Type* keyType) {
  const ConstituentMap* constituentMap = unionConstituentMap(t->asUnionType());
  Type* result = nullptr;
  if (constituentMap != nullptr) {
    if (auto it = constituentMap->find(getRegularTypeOfLiteralType(keyType)); it != constituentMap->end()) {
      result = it->second;
    }
  }
  if (result != unknownType_) {
    return result;
  }
  return nullptr;
}

// Go returns the key property name and constituent map; they are stored on the union type here.
void Checker::computeKeyPropertyNameAndMap(Type* t) {
  UnionType* u = t->asUnionType();
  std::span<Type* const> types = t->types();
  setUnionKeyPropertyName(u, ast::internalSymbolNameMissing);
  if (types.size() < 10 || core::hasFlag(t->objectFlags, ObjectFlags::PrimitiveUnion) ||
      std::ranges::count_if(types, isObjectOrInstantiableNonPrimitive) < 10) {
    return;
  }
  std::string_view keyPropertyName = getKeyPropertyCandidateName(types);
  if (keyPropertyName.empty()) {
    return;
  }
  ConstituentMap* mapByKeyProperty = mapTypesByKeyProperty(types, keyPropertyName);
  if (mapByKeyProperty == nullptr) {
    return;
  }
  setUnionKeyPropertyName(u, keyPropertyName);
  setUnionConstituentMap(u, mapByKeyProperty);
}

bool isObjectOrInstantiableNonPrimitive(Type* t) {
  return core::hasFlag(t->flags, TypeFlags::Object | TypeFlags::InstantiableNonPrimitive);
}

std::string_view Checker::getKeyPropertyCandidateName(std::span<Type* const> types) {
  for (Type* t : types) {
    if (core::hasFlag(t->flags, TypeFlags::Object | TypeFlags::InstantiableNonPrimitive)) {
      for (ast::Symbol* p : getPropertiesOfType(t)) {
        if (isUnitType(getTypeOfSymbol(p))) {
          return p->name();
        }
      }
    }
  }
  return {};
}

// Given a set of constituent types and a property name, create and return a map keyed by the literal
// types of the property by that name in each constituent type. No map is returned if some key property
// has a non-literal type or if less than 10 or less than 50% of the constituents have a unique key.
// Entries with duplicate keys have unknownType as the value.
ConstituentMap* Checker::mapTypesByKeyProperty(std::span<Type* const> types, std::string_view keyPropertyName) {
  ConstituentMap typesByKey;
  size_t count = 0;
  for (Type* t : types) {
    if (core::hasFlag(t->flags, TypeFlags::Object | TypeFlags::Intersection | TypeFlags::InstantiableNonPrimitive)) {
      Type* discriminant = getTypeOfPropertyOfType(t, keyPropertyName);
      if (discriminant == nullptr || !isLiteralType(discriminant)) {
        return nullptr;
      }
      bool duplicate = false;
      Type* slot = nullptr;
      for (Type* d : discriminant->distributed(slot)) {
        Type* key = getRegularTypeOfLiteralType(d);
        auto [it, inserted] = typesByKey.try_emplace(key, t);
        if (!inserted && it->second != unknownType_) {
          it->second = unknownType_;
          duplicate = true;
        }
      }
      if (!duplicate) {
        count++;
      }
    }
  }
  if (count >= 10 && count * 2 >= types.size()) {
    return &constituentMaps_.emplace_back(std::move(typesByKey));
  }
  return nullptr;
}

Type* Checker::discriminateTypeByDiscriminableItems(Type* target, const Discriminator& discriminator) {
  std::span<Type* const> types = target->types();
  std::vector<Ternary> include(types.size(), Ternary::False);
  for (size_t i = 0; i < types.size(); ++i) {
    if (!core::hasFlag(types[i]->flags, TypeFlags::Primitive) &&
        !core::hasFlag(getReducedType(types[i])->flags, TypeFlags::Never)) {
      include[i] = Ternary::True;
    }
  }
  for (size_t n = 0; n < discriminator.len(); ++n) {
    // If the remaining target types include at least one with a matching discriminant, eliminate those that
    // have non-matching discriminants. This ensures that we ignore erroneous discriminators and gradually
    // refine the target set without eliminating every constituent (which would lead to `never`).
    bool matched = false;
    for (size_t i = 0; i < types.size(); ++i) {
      if (include[i] != Ternary::False) {
        Type* targetType = getTypeOfPropertyOrIndexSignatureOfType(types[i], discriminator.name(n));
        if (targetType != nullptr) {
          if (discriminator.matches(n, targetType)) {
            matched = true;
          } else {
            include[i] = Ternary::Maybe;
          }
        }
      }
    }
    // Turn each Ternary.Maybe into Ternary.False if there was a match. Otherwise, revert to Ternary.True.
    for (size_t i = 0; i < types.size(); ++i) {
      if (include[i] == Ternary::Maybe) {
        include[i] = matched ? Ternary::False : Ternary::True;
      }
    }
  }
  if (std::ranges::find(include, Ternary::False) != include.end()) {
    std::vector<Type*> filteredTypes;
    for (size_t i = 0; i < types.size(); ++i) {
      if (include[i] == Ternary::True) {
        filteredTypes.push_back(types[i]);
      }
    }
    Type* filtered = getUnionTypeEx(filteredTypes, UnionReduction::None, nullptr, nullptr);
    if (!core::hasFlag(filtered->flags, TypeFlags::Never)) {
      return filtered;
    }
  }
  return target;
}

Type* Checker::filterPrimitivesIfContainsNonPrimitive(Type* unionType) {
  if (maybeTypeOfKind(unionType, TypeFlags::NonPrimitive)) {
    Type* result = filterType(unionType, isNonPrimitiveType);
    if (!core::hasFlag(result->flags, TypeFlags::Never)) {
      return result;
    }
  }
  return unionType;
}

std::pair<std::string, std::string> Checker::getTypeNamesForErrorDisplay(Type* left, Type* right) {
  std::string leftStr = symbolValueDeclarationIsContextSensitive(left->symbol)
                            ? typeToString(left, left->symbol->valueDeclaration())
                            : typeToString(left);
  std::string rightStr = symbolValueDeclarationIsContextSensitive(right->symbol)
                             ? typeToString(right, right->symbol->valueDeclaration())
                             : typeToString(right);
  if (leftStr == rightStr) {
    leftStr = getTypeNameForErrorDisplay(left);
    rightStr = getTypeNameForErrorDisplay(right);
  }
  return {std::move(leftStr), std::move(rightStr)};
}

std::string Checker::getTypeNameForErrorDisplay(Type* t) {
  return typeToStringEx(t, nullptr /*enclosingDeclaration*/, TypeFormatFlags::UseFullyQualifiedType);
}

bool Checker::symbolValueDeclarationIsContextSensitive(ast::Symbol* symbol) {
  return symbol != nullptr && symbol->valueDeclaration() != nullptr && ast::isExpression(symbol->valueDeclaration()) &&
         !isContextSensitive(symbol->valueDeclaration());
}

const VarianceLinks& Checker::getVariances(Type* t, bool forInference) {
  // Arrays and tuples are known to be covariant, no need to spend time computing this.
  static constexpr std::array<VarianceFlags, 1> arrayVariances = {VarianceFlags::Covariant};
  static constexpr VarianceLinks arrays{arrayVariances, true};
  if (t == globalArrayType_ || t == globalReadonlyArrayType_ || core::hasFlag(t->objectFlags, ObjectFlags::Tuple)) {
    return arrays;
  }
  VarianceLinks& links = getVariancesWorker(t->symbol, t->asInterfaceType()->typeParameters());
  links.compared |= !forInference;
  return links;
}

const VarianceLinks& Checker::getAliasVariances(ast::Symbol* symbol, bool forInference) {
  VarianceLinks& result = getVariancesWorker(symbol, cachedTypeAliasParameters(symbol));
  result.compared |= !forInference;
  return result;
}

// Return an array containing the variance of each type parameter. The variance is effectively
// a digest of the type comparisons that occur for each type argument when instantiations of the
// generic type are structurally compared. We infer the variance information by comparing
// instantiations of the generic type for type arguments with known relations. The function
// returns an empty slice when invoked recursively for the given generic type.
VarianceLinks& Checker::getVariancesWorker(ast::Symbol* symbol, std::span<Type* const> typeParameters) {
  // Overlapping cycles can give different answers depending on the first symbol measured. Each task
  // follows its own variance stack so that another task's cached answer cannot hide a disagreement.
  VarianceLinks* links = varianceLinks_.get(symbol);
  if (!links->computed) {
    int stackIndex = getVarianceStackIndex(symbol);
    if (stackIndex < 0) {
      TSPP_CENSUS_SYMBOL_MISS(Variance, symbol);
      size_t saveResolutionStart = resolutionStart_;
      if (varianceStack_.empty()) {
        resolutionStart_ = typeResolutions_.size();
      }
      varianceStack_.push_back(VarianceStackEntry{symbol, typeParameters});
      std::span<VarianceFlags> variances = arena_.makeArray<VarianceFlags>(typeParameters.size());
      for (size_t i = 0; i < typeParameters.size(); ++i) {
        Type* tp = typeParameters[i];
        ast::ModifierFlags modifiers = getTypeParameterModifiers(tp);
        VarianceFlags variance = VarianceFlags::Invariant;
        if (core::hasFlag(modifiers, ast::ModifierFlags::Out)) {
          variance =
              core::hasFlag(modifiers, ast::ModifierFlags::In) ? VarianceFlags::Invariant : VarianceFlags::Covariant;
        } else if (core::hasFlag(modifiers, ast::ModifierFlags::In)) {
          variance = VarianceFlags::Contravariant;
        } else {
          RelationComparisonResult saveReliabilityFlags = reliabilityFlags_;
          reliabilityFlags_ = RelationComparisonResult::None;
          // We first compare instantiations where the type parameter is replaced with
          // marker types that have a known subtype relationship. From this we can infer
          // invariance, covariance, contravariance or bivariance.
          Type* typeWithSuper = createMarkerType(symbol, tp, markerSuperType_);
          Type* typeWithSub = createMarkerType(symbol, tp, markerSubType_);
          // The first comparison can cache a recursive measurement needed by the second.
          // Go evaluates the calls left to right. C++ leaves the operands of | unordered.
          if (isTypeAssignableTo(typeWithSub, typeWithSuper)) {
            variance |= VarianceFlags::Covariant;
          }
          if (isTypeAssignableTo(typeWithSuper, typeWithSub)) {
            variance |= VarianceFlags::Contravariant;
          }
          // If the instantiations appear to be related bivariantly it may be because the
          // type parameter is independent (i.e. it isn't witnessed anywhere in the generic
          // type). To determine this we compare instantiations where the type parameter is
          // replaced with marker types that are known to be unrelated.
          if (variance == VarianceFlags::Bivariant &&
              isTypeAssignableTo(createMarkerType(symbol, tp, markerOtherType_), typeWithSuper)) {
            variance = VarianceFlags::Independent;
          }
          if (core::hasFlag(reliabilityFlags_, RelationComparisonResult::ReportsUnmeasurable)) {
            variance |= VarianceFlags::Unmeasurable;
          }
          if (core::hasFlag(reliabilityFlags_, RelationComparisonResult::ReportsUnreliable)) {
            variance |= VarianceFlags::Unreliable;
          }
          reliabilityFlags_ = saveReliabilityFlags;
        }
        // If variance computation was restarted due to a circularity we may have already
        // computed variances for this generic type. If so, we exit early.
        if (links->computed && !links->variances.empty()) {
          break;
        }
        variances[i] = variance;
      }
      // Store the results unless a restarted computation has already stored them.
      if (!links->computed || links->variances.empty()) {
        links->variances = variances;
        links->computed = true;
        links->recursive = varianceStack_.back().recursive;
      }
      varianceStack_.pop_back();
      if (varianceStack_.empty()) {
        resolutionStart_ = saveResolutionStart;
      }
    } else {
      TSPP_CENSUS_RECORD(VarianceRestart);
      // We've detected a circularity. Since we may compute different variances depending on where
      // we enter a circularity, we find the generic type with the "smallest" symbol in the circular
      // region of the variance stack and restart the computation from there if necessary.
      size_t minIndex = static_cast<size_t>(stackIndex);
      for (size_t i = minIndex + 1; i < varianceStack_.size(); ++i) {
        if (compareSymbols(varianceStack_[i].symbol, varianceStack_[minIndex].symbol) < 0) {
          minIndex = i;
        }
      }
      if (minIndex > static_cast<size_t>(stackIndex)) {
        std::vector<VarianceStackEntry> saveVarianceStack = std::move(varianceStack_);
        varianceStack_.clear();
        getVariancesWorker(saveVarianceStack[minIndex].symbol, saveVarianceStack[minIndex].typeParameters);
        varianceStack_ = std::move(saveVarianceStack);
      }
      // Store an empty slice to mark that we can't compute variances for this type. We treat type
      // parameters as co-variant in this case.
      if (!links->computed) {
        links->variances = {};
        links->computed = true;
      }
    }
  }
  if (!varianceStack_.empty() && (links->variances.empty() || links->recursive)) {
    varianceStack_.back().recursive = true;
  }
  return *links;
}

int Checker::getVarianceStackIndex(ast::Symbol* symbol) {
  for (size_t i = 0; i < varianceStack_.size(); ++i) {
    if (varianceStack_[i].symbol == symbol) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

Type* Checker::createMarkerType(ast::Symbol* symbol, Type* source, Type* target) {
  TypeMapper* mapper = newSimpleTypeMapper(arena_, source, target);
  Type* t = getDeclaredTypeOfSymbol(symbol);
  if (isErrorType(t)) {
    return t;
  }
  Type* result = nullptr;
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeAlias)) {
    std::span<Type* const> params = cachedTypeAliasParameters(symbol);
    result = getTypeAliasInstantiation(symbol, instantiateTypes(params, mapper), nullptr);
  } else {
    result = createTypeReference(t, instantiateTypes(t->asInterfaceType()->typeParameters(), mapper));
  }
  interns_->markerTypes_.insert(result, result);
  return result;
}

bool Checker::isMarkerType(Type* t) { return interns_->markerTypes_.find(t) != nullptr; }

ast::ModifierFlags Checker::getTypeParameterModifiers(Type* tp) {
  ast::ModifierFlags flags = ast::ModifierFlags::None;
  if (tp->symbol != nullptr) {
    for (ast::Node* d : tp->symbol->declarations()) {
      flags |= d->modifierFlags();
    }
  }
  return flags & (ast::ModifierFlags::In | ast::ModifierFlags::Out | ast::ModifierFlags::Const);
}

Type* Checker::getRestTypeAtPosition(Signature* source, int32_t pos, bool readonly) {
  int32_t parameterCount = getParameterCount(source);
  int32_t minArgumentCount = getMinArgumentCount(source);
  Type* restType = getEffectiveRestType(source);
  if (restType != nullptr && pos >= parameterCount - 1) {
    if (pos == parameterCount - 1) {
      return restType;
    }
    return createArrayType(getIndexedAccessType(restType, numberType_));
  }
  int32_t length = parameterCount - pos;
  if (length <= 0) {
    return createTupleTypeEx({}, {}, readonly);
  }
  std::vector<Type*> types(static_cast<size_t>(length));
  std::vector<TupleElementInfo> infos(static_cast<size_t>(length));
  for (int32_t i = 0; i < length; ++i) {
    ElementFlags flags = ElementFlags::None;
    if (restType == nullptr || i < length - 1) {
      types[static_cast<size_t>(i)] = getTypeAtPosition(source, i + pos);
      flags = i + pos < minArgumentCount ? ElementFlags::Required : ElementFlags::Optional;
    } else {
      types[static_cast<size_t>(i)] = restType;
      flags = ElementFlags::Variadic;
    }
    infos[static_cast<size_t>(i)] = TupleElementInfo{flags, getNameableDeclarationAtPosition(source, i + pos)};
  }
  return createTupleTypeEx(types, infos, readonly);
}

ast::Node* Checker::getNameableDeclarationAtPosition(Signature* signature, int32_t pos) {
  int32_t paramCount =
      static_cast<int32_t>(signature->parameters.size()) - (signatureHasRestParameter(signature) ? 1 : 0);
  if (pos < paramCount) {
    ast::Node* decl = signature->parameters[static_cast<size_t>(pos)]->valueDeclaration();
    if (decl != nullptr && isValidDeclarationForTupleLabel(decl)) {
      return decl;
    }
    return nullptr;
  }
  if (signatureHasRestParameter(signature)) {
    ast::Symbol* restParameter = signature->parameters[static_cast<size_t>(paramCount)];
    Type* restType = getTypeOfSymbol(restParameter);
    if (isTupleType(restType)) {
      std::span<TupleElementInfo const> elementInfos = restType->target()->asTupleType()->elementInfos;
      size_t index = static_cast<size_t>(pos - paramCount);
      if (index < elementInfos.size()) {
        return elementInfos[index].labeledDeclaration;
      }
      return nullptr;
    }
    if (restParameter->valueDeclaration() != nullptr &&
        isValidDeclarationForTupleLabel(restParameter->valueDeclaration())) {
      return restParameter->valueDeclaration();
    }
  }
  return nullptr;
}

bool Checker::isValidDeclarationForTupleLabel(ast::Node* d) {
  return ast::isNamedTupleMember(d) ||
         (ast::isParameterDeclaration(d) && d->name() != nullptr && ast::isIdentifier(d->name()));
}

Type* Checker::getNonArrayRestType(Signature* signature) {
  Type* restType = getEffectiveRestType(signature);
  if (restType != nullptr && !isArrayType(restType) && !isTypeAny(restType)) {
    return restType;
  }
  return nullptr;
}

Type* Checker::getEffectiveRestType(Signature* signature) {
  if (signatureHasRestParameter(signature)) {
    Type* restType = getTypeOfSymbol(signature->parameters.back());
    if (!isTupleType(restType)) {
      if (isTypeAny(restType)) {
        return anyArrayType_;
      }
      return restType;
    }
    if (core::hasFlag(restType->target()->asTupleType()->combinedFlags, ElementFlags::Variable)) {
      return sliceTupleType(restType, restType->target()->asTupleType()->fixedLength, 0);
    }
  }
  return nullptr;
}

Type* Checker::sliceTupleType(Type* t, int32_t index, int32_t endSkipCount) {
  TupleType* target = t->target()->asTupleType();
  int32_t endIndex = getTypeReferenceArity(t) - std::max(endSkipCount, 0);
  if (index > target->fixedLength) {
    if (Type* restArrayType = getRestArrayTypeOfTupleType(t); restArrayType != nullptr) {
      return restArrayType;
    }
    return createTupleType({});
  }
  if (index >= endIndex) {
    return createTupleType({});
  }
  auto begin = static_cast<size_t>(index);
  auto count = static_cast<size_t>(endIndex - index);
  return createTupleTypeEx(getTypeArguments(t).subspan(begin, count), target->elementInfos.subspan(begin, count),
                           false /*readonly*/);
}

Type* Checker::getRestArrayTypeOfTupleType(Type* t) {
  if (Type* restType = getRestTypeOfTupleType(t); restType != nullptr) {
    return createArrayType(restType);
  }
  return nullptr;
}

// Return true if the given type reference has a 'void' type argument for a covariant type parameter.
// See comment at call in recursiveTypeRelatedTo for when this case matters.
bool Checker::hasCovariantVoidArgument(std::span<Type* const> typeArguments, std::span<VarianceFlags const> variances) {
  for (size_t i = 0; i < variances.size(); ++i) {
    if ((variances[i] & VarianceFlags::VarianceMask) == VarianceFlags::Covariant &&
        core::hasFlag(typeArguments[i]->flags, TypeFlags::Void)) {
      return true;
    }
  }
  return false;
}

bool Checker::isSignatureAssignableTo(Signature* source, Signature* target, bool ignoreReturnTypes) {
  return compareSignaturesRelated(
             source, target, ignoreReturnTypes ? SignatureCheckMode::IgnoreReturnTypes : SignatureCheckMode::None,
             false /*reportErrors*/, {}, [this](Type* s, Type* t, bool r) { return compareTypesAssignable(s, t, r); },
             nullptr /*reportUnreliableMarkers*/) != Ternary::False;
}

Ternary Checker::compareSignaturesRelated(Signature* source, Signature* target, SignatureCheckMode checkMode,
                                          bool reportErrors, const ErrorReporter& errorReporter,
                                          const TypeComparer& compareTypes, TypeMapper* reportUnreliableMarkers) {
  if (source == target) {
    return Ternary::True;
  }
  if (!(core::hasFlag(checkMode, SignatureCheckMode::StrictTopSignature) && isTopSignature(source)) &&
      isTopSignature(target)) {
    return Ternary::True;
  }
  if (core::hasFlag(checkMode, SignatureCheckMode::StrictTopSignature) && isTopSignature(source) &&
      !isTopSignature(target)) {
    return Ternary::False;
  }
  int32_t targetCount = getParameterCount(target);
  bool sourceHasMoreParameters = false;
  if (!hasEffectiveRestParameter(target)) {
    if (core::hasFlag(checkMode, SignatureCheckMode::StrictArity)) {
      sourceHasMoreParameters = hasEffectiveRestParameter(source) || getParameterCount(source) > targetCount;
    } else {
      sourceHasMoreParameters = getMinArgumentCount(source) > targetCount;
    }
  }
  if (sourceHasMoreParameters) {
    if (reportErrors && !core::hasFlag(checkMode, SignatureCheckMode::StrictArity)) {
      errorReporter(&diagnostics::Target_signature_provides_too_few_arguments_Expected_0_or_more_but_got_1,
                    {std::to_string(getMinArgumentCount(source)), std::to_string(targetCount)});
    }
    return Ternary::False;
  }
  std::span<Type* const> sourceTypeParams = signatureTypeParameters(source);
  if (!sourceTypeParams.empty() && !std::ranges::equal(sourceTypeParams, signatureTypeParameters(target))) {
    target = getCanonicalSignature(target);
    source = instantiateSignatureInContextOf(source, target, nullptr /*inferenceContext*/, compareTypes);
  }
  int32_t sourceCount = getParameterCount(source);
  Type* sourceRestType = getNonArrayRestType(source);
  Type* targetRestType = getNonArrayRestType(target);
  if (sourceRestType != nullptr || targetRestType != nullptr) {
    instantiateType(sourceRestType != nullptr ? sourceRestType : targetRestType, reportUnreliableMarkers);
  }
  ast::Kind kind = target->declaration != nullptr ? target->declaration->kind : ast::Kind::Unknown;
  bool strictVariance = !core::hasFlag(checkMode, SignatureCheckMode::Callback) && strictFunctionTypes_ &&
                        kind != ast::Kind::MethodDeclaration && kind != ast::Kind::MethodSignature &&
                        kind != ast::Kind::Constructor;
  Ternary result = Ternary::True;
  Type* sourceThisType = getThisTypeOfSignature(source);
  if (sourceThisType != nullptr && sourceThisType != voidType_) {
    Type* targetThisType = getThisTypeOfSignature(target);
    if (targetThisType != nullptr) {
      Ternary related = Ternary::False;
      if (!strictVariance) {
        related = compareTypes(sourceThisType, targetThisType, false /*reportErrors*/);
      }
      if (related == Ternary::False) {
        related = compareTypes(targetThisType, sourceThisType, reportErrors);
      }
      if (related == Ternary::False) {
        if (reportErrors) {
          errorReporter(&diagnostics::The_this_types_of_each_signature_are_incompatible, {});
        }
        return Ternary::False;
      }
      result &= related;
    }
  }
  bool hasNonArrayRest = sourceRestType != nullptr || targetRestType != nullptr;
  int32_t paramCount = hasNonArrayRest ? std::min(sourceCount, targetCount) : std::max(sourceCount, targetCount);
  int32_t restIndex = hasNonArrayRest ? paramCount - 1 : -1;
  for (int32_t i = 0; i < paramCount; ++i) {
    Type* sourceType = i == restIndex ? getRestOrAnyTypeAtPosition(source, i) : tryGetTypeAtPosition(source, i);
    Type* targetType = i == restIndex ? getRestOrAnyTypeAtPosition(target, i) : tryGetTypeAtPosition(target, i);
    if (sourceType != nullptr && targetType != nullptr &&
        (sourceType != targetType || core::hasFlag(checkMode, SignatureCheckMode::StrictArity))) {
      Signature* sourceSig = nullptr;
      Signature* targetSig = nullptr;
      if (!core::hasFlag(checkMode, SignatureCheckMode::Callback) && !isInstantiatedGenericParameter(source, i)) {
        sourceSig = getSingleCallSignature(getNonNullableType(sourceType));
      }
      if (!core::hasFlag(checkMode, SignatureCheckMode::Callback) && !isInstantiatedGenericParameter(target, i)) {
        targetSig = getSingleCallSignature(getNonNullableType(targetType));
      }
      bool callbacks = sourceSig != nullptr && targetSig != nullptr &&
                       getTypeFacts(sourceType, TypeFacts::IsUndefinedOrNull) ==
                           getTypeFacts(targetType, TypeFacts::IsUndefinedOrNull);
      Ternary related = Ternary::False;
      if (callbacks) {
        SignatureCheckMode cbMode =
            (checkMode & SignatureCheckMode::StrictArity) |
            (strictVariance ? SignatureCheckMode::StrictCallback : SignatureCheckMode::BivariantCallback);
        related = compareSignaturesRelated(targetSig, sourceSig, cbMode, reportErrors, errorReporter, compareTypes,
                                           reportUnreliableMarkers);
      } else {
        if (!core::hasFlag(checkMode, SignatureCheckMode::Callback) && !strictVariance) {
          related = compareTypes(sourceType, targetType, false /*reportErrors*/);
        }
        if (related == Ternary::False) {
          related = compareTypes(targetType, sourceType, reportErrors);
        }
      }
      if (related != Ternary::False && core::hasFlag(checkMode, SignatureCheckMode::StrictArity) &&
          i >= getMinArgumentCount(source) && i < getMinArgumentCount(target) &&
          compareTypes(sourceType, targetType, false /*reportErrors*/) != Ternary::False) {
        related = Ternary::False;
      }
      if (related == Ternary::False) {
        if (reportErrors) {
          errorReporter(&diagnostics::Types_of_parameters_0_and_1_are_incompatible,
                        {getParameterNameAtPosition(source, i), getParameterNameAtPosition(target, i)});
        }
        return Ternary::False;
      }
      result &= related;
    }
  }
  if (!core::hasFlag(checkMode, SignatureCheckMode::IgnoreReturnTypes)) {
    Type* targetReturnType = getNonCircularReturnTypeOfSignature(target);
    if (targetReturnType == voidType_ || targetReturnType == anyType_) {
      return result;
    }
    Type* sourceReturnType = getNonCircularReturnTypeOfSignature(source);
    // The following block preserves behavior forbidding boolean returning functions from being assignable to type guard
    // returning functions
    if (TypePredicate* targetTypePredicate = getTypePredicateOfSignature(target); targetTypePredicate != nullptr) {
      if (TypePredicate* sourceTypePredicate = getTypePredicateOfSignature(source); sourceTypePredicate != nullptr) {
        result &= compareTypePredicateRelatedTo(sourceTypePredicate, targetTypePredicate, reportErrors, errorReporter,
                                                compareTypes);
      } else if (targetTypePredicate->kind == TypePredicateKind::Identifier ||
                 targetTypePredicate->kind == TypePredicateKind::This) {
        if (reportErrors) {
          errorReporter(&diagnostics::Signature_0_must_be_a_type_predicate, {signatureToString(source)});
        }
        return Ternary::False;
      }
    } else {
      // When relating callback signatures, we still need to relate return types bi-variantly as otherwise
      // the containing type wouldn't be co-variant. For example, interface Foo<T> { add(cb: () => T): void }
      // wouldn't be co-variant for T without this rule.
      Ternary related = Ternary::False;
      if (core::hasFlag(checkMode, SignatureCheckMode::BivariantCallback)) {
        related = compareTypes(targetReturnType, sourceReturnType, false /*reportErrors*/);
      }
      if (related == Ternary::False) {
        related = compareTypes(sourceReturnType, targetReturnType, reportErrors);
      }
      result &= related;
      if (result == Ternary::False && reportErrors) {
        // The errors reported here serve as markers that trigger error chain reduction in the (*Relater).reportError
        // method. The markers are elided in the final diagnostic chain and never actually reported.
        const diagnostics::Message* message = nullptr;
        if (source->parameters.empty() && target->parameters.empty()) {
          message = core::hasFlag(source->flags, SignatureFlags::Construct)
                        ? &diagnostics::Construct_signatures_with_no_arguments_have_incompatible_return_types_0_and_1
                        : &diagnostics::Call_signatures_with_no_arguments_have_incompatible_return_types_0_and_1;
        } else {
          message = core::hasFlag(source->flags, SignatureFlags::Construct)
                        ? &diagnostics::Construct_signature_return_types_0_and_1_are_incompatible
                        : &diagnostics::Call_signature_return_types_0_and_1_are_incompatible;
        }
        errorReporter(message, {typeToString(sourceReturnType), typeToString(targetReturnType)});
      }
    }
  }
  return result;
}

Ternary Checker::compareTypePredicateRelatedTo(TypePredicate* source, TypePredicate* target, bool reportErrors,
                                               const ErrorReporter& errorReporter, const TypeComparer& compareTypes) {
  if (source->kind != target->kind) {
    if (reportErrors) {
      errorReporter(&diagnostics::A_this_based_type_guard_is_not_compatible_with_a_parameter_based_type_guard, {});
      errorReporter(&diagnostics::Type_predicate_0_is_not_assignable_to_1,
                    {typePredicateToString(source), typePredicateToString(target)});
    }
    return Ternary::False;
  }
  if (source->kind == TypePredicateKind::Identifier || source->kind == TypePredicateKind::AssertsIdentifier) {
    if (source->parameterIndex != target->parameterIndex) {
      if (reportErrors) {
        errorReporter(&diagnostics::Parameter_0_is_not_in_the_same_position_as_parameter_1,
                      {std::string(source->parameterName), std::string(target->parameterName)});
        errorReporter(&diagnostics::Type_predicate_0_is_not_assignable_to_1,
                      {typePredicateToString(source), typePredicateToString(target)});
      }
      return Ternary::False;
    }
  }
  Ternary related = Ternary::False;
  if (source->t == target->t) {
    related = Ternary::True;
  } else if (source->t != nullptr && target->t != nullptr) {
    related = compareTypes(source->t, target->t, reportErrors);
  }
  if (related == Ternary::False && reportErrors) {
    errorReporter(&diagnostics::Type_predicate_0_is_not_assignable_to_1,
                  {typePredicateToString(source), typePredicateToString(target)});
  }
  return related;
}

bool Checker::isTopSignature(Signature* s) {
  ast::Symbol* thisParam = signatureThisParameter(s);
  if (signatureTypeParameters(s).empty() && (thisParam == nullptr || isTypeAny(getTypeOfParameter(thisParam))) &&
      s->parameters.size() == 1 && signatureHasRestParameter(s)) {
    Type* paramType = getTypeOfParameter(s->parameters[0]);
    Type* restType = paramType;
    if (isArrayType(paramType)) {
      auto args = getTypeArguments(paramType);
      if (!args.empty()) {
        restType = args[0];
      }
    }
    return core::hasFlag(restType->flags, TypeFlags::Any | TypeFlags::Never) &&
           core::hasFlag(getReturnTypeOfSignature(s)->flags, TypeFlags::AnyOrUnknown);
  }
  return false;
}

int32_t Checker::getParameterCount(Signature* signature) {
  int32_t length = static_cast<int32_t>(signature->parameters.size());
  if (signatureHasRestParameter(signature)) {
    Type* restType = getTypeOfSymbol(signature->parameters.back());
    if (isTupleType(restType)) {
      TupleType* tuple = restType->target()->asTupleType();
      return length + tuple->fixedLength - (core::hasFlag(tuple->combinedFlags, ElementFlags::Variable) ? 0 : 1);
    }
  }
  return length;
}

int32_t Checker::getMinArgumentCount(Signature* signature) {
  return getMinArgumentCountEx(signature, MinArgumentCountFlags::None);
}

int32_t Checker::getMinArgumentCountEx(Signature* signature, MinArgumentCountFlags flags) {
  bool strongArityForUntypedJS = core::hasFlag(flags, MinArgumentCountFlags::StrongArityForUntypedJS);
  bool voidIsNonOptional = core::hasFlag(flags, MinArgumentCountFlags::VoidIsNonOptional);
  int32_t cachedMin = signatureResolvedMinArgumentCount(signature);
  if (voidIsNonOptional || cachedMin == -1) {
    int32_t minArgumentCount = -1;
    if (signatureHasRestParameter(signature)) {
      Type* restType = getTypeOfSymbol(signature->parameters.back());
      if (isTupleType(restType)) {
        TupleType* tuple = restType->target()->asTupleType();
        auto it = std::ranges::find_if(tuple->elementInfos, [](const TupleElementInfo& info) {
          return !core::hasFlag(info.flags, ElementFlags::Required);
        });
        int32_t requiredCount = it == tuple->elementInfos.end()
                                    ? tuple->fixedLength
                                    : static_cast<int32_t>(it - tuple->elementInfos.begin());
        if (requiredCount > 0) {
          minArgumentCount = static_cast<int32_t>(signature->parameters.size()) - 1 + requiredCount;
        }
      }
    }
    if (minArgumentCount == -1) {
      if (!strongArityForUntypedJS && core::hasFlag(signature->flags, SignatureFlags::IsUntypedSignatureInJSFile)) {
        return 0;
      }
      minArgumentCount = signature->minArgumentCount;
    }
    if (voidIsNonOptional) {
      return minArgumentCount;
    }
    for (int32_t i = minArgumentCount - 1; i >= 0; --i) {
      Type* t = getTypeAtPosition(signature, i);
      if (!someType(t, [](Type* m) { return core::hasFlag(m->flags, TypeFlags::Void); })) {
        break;
      }
      minArgumentCount = i;
    }
    setSignatureResolvedMinArgumentCount(signature, minArgumentCount);
    cachedMin = minArgumentCount;
  }
  return cachedMin;
}

bool Checker::hasEffectiveRestParameter(Signature* signature) {
  if (signatureHasRestParameter(signature)) {
    Type* restType = getTypeOfSymbol(signature->parameters.back());
    return !isTupleType(restType) ||
           core::hasFlag(restType->target()->asTupleType()->combinedFlags, ElementFlags::Variable);
  }
  return false;
}

Type* Checker::getTypeAtPosition(Signature* signature, int32_t pos) {
  Type* t = tryGetTypeAtPosition(signature, pos);
  return t != nullptr ? t : anyType_;
}

Type* Checker::tryGetTypeAtPosition(Signature* signature, int32_t pos) {
  int32_t paramCount =
      static_cast<int32_t>(signature->parameters.size()) - (signatureHasRestParameter(signature) ? 1 : 0);
  if (pos < paramCount) {
    return getTypeOfParameter(signature->parameters[static_cast<size_t>(pos)]);
  }
  if (signatureHasRestParameter(signature)) {
    // We want to return the value undefined for an out of bounds parameter position,
    // so we need to check bounds here before calling getIndexedAccessType (which
    // otherwise would return the type 'undefined').
    Type* restType = getTypeOfSymbol(signature->parameters[static_cast<size_t>(paramCount)]);
    int32_t index = pos - paramCount;
    if (!isTupleType(restType) ||
        core::hasFlag(restType->target()->asTupleType()->combinedFlags, ElementFlags::Variable) ||
        index < restType->target()->asTupleType()->fixedLength) {
      return getIndexedAccessType(restType, getNumberLiteralType(jsnum::Number(static_cast<double>(index))));
    }
  }
  return nullptr;
}

Type* Checker::getRestOrAnyTypeAtPosition(Signature* source, int32_t pos) {
  Type* restType = getRestTypeAtPosition(source, pos, false);
  if (restType != nullptr) {
    if (Type* elementType = getElementTypeOfArrayType(restType); elementType != nullptr && isTypeAny(elementType)) {
      return anyType_;
    }
  }
  return restType;
}

Type* Checker::getThisTypeOfSignature(Signature* signature) {
  if (ast::Symbol* thisParam = signatureThisParameter(signature); thisParam != nullptr) {
    return getTypeOfSymbol(thisParam);
  }
  return nullptr;
}

bool Checker::isInstantiatedGenericParameter(Signature* signature, int32_t pos) {
  if (signature->target == nullptr) {
    return false;
  }
  Type* t = tryGetTypeAtPosition(signature->target, pos);
  return t != nullptr && isGenericType(t);
}

std::string Checker::getParameterNameAtPosition(Signature* signature, int32_t pos) {
  int32_t paramCount =
      static_cast<int32_t>(signature->parameters.size()) - (signatureHasRestParameter(signature) ? 1 : 0);
  if (pos < paramCount) {
    return std::string(signature->parameters[static_cast<size_t>(pos)]->name());
  }
  ast::Symbol* restParameter = signature->parameters[static_cast<size_t>(paramCount)];
  Type* restType = getTypeOfSymbol(restParameter);
  if (isTupleType(restType)) {
    int32_t index = pos - paramCount;
    std::span<TupleElementInfo const> elementInfos = restType->target()->asTupleType()->elementInfos;
    // tsgo indexes elementInfos without a bounds check and panics past the last stored element.
    TSPP_ASSERT(static_cast<size_t>(index) < elementInfos.size(), "getParameterNameAtPosition: index out of range");
    return getTupleElementLabel(elementInfos[static_cast<size_t>(index)], restParameter, index);
  }
  return std::string(restParameter->name());
}

std::string Checker::getTupleElementLabel(const TupleElementInfo& elementInfo, ast::Symbol* restSymbol, int32_t index) {
  if (elementInfo.labeledDeclaration != nullptr) {
    return std::string(elementInfo.labeledDeclaration->name()->text());
  }
  if (restSymbol != nullptr && restSymbol->valueDeclaration() != nullptr &&
      ast::isParameterDeclaration(restSymbol->valueDeclaration())) {
    return getTupleElementLabelFromBindingElement(restSymbol->valueDeclaration(), index, elementInfo.flags);
  }
  std::string rootName = restSymbol != nullptr ? std::string(restSymbol->name()) : "arg";
  return rootName + "_" + std::to_string(index);
}

std::string Checker::getTupleElementLabelFromBindingElement(ast::Node* node, int32_t index, ElementFlags elementFlags) {
  if (node->name() != nullptr) {
    switch (node->name()->kind) {
      case ast::Kind::Identifier: {
        std::string name(node->name()->text());
        if (hasDotDotDotToken(node)) {
          // given
          //   (...[x, y, ...z]: [number, number, ...number[]]) => ...
          // this produces
          //   (x: number, y: number, ...z: number[]) => ...
          // which preserves rest elements of 'z'

          // given
          //   (...[x, y, ...z]: [number, number, ...[...number[], number]]) => ...
          // this produces
          //   (x: number, y: number, ...z: number[], z_1: number) => ...
          // which preserves rest elements of z but gives distinct numbers to fixed elements of 'z'
          if (core::hasFlag(elementFlags, ElementFlags::Variable)) {
            return name;
          }
          return name + "_" + std::to_string(index);
        }
        // given
        //   (...[x]: [number]) => ...
        // this produces
        //   (x: number) => ...
        // which preserves fixed elements of 'x'

        // given
        //   (...[x]: ...number[]) => ...
        // this produces
        //   (x_0: number) => ...
        // which which numbers fixed elements of 'x' whose tuple element type is variable
        if (core::hasFlag(elementFlags, ElementFlags::Fixed)) {
          return name;
        }
        return name + "_n";
      }
      case ast::Kind::ArrayBindingPattern:
        if (hasDotDotDotToken(node)) {
          std::span<ast::Node* const> elements = node->name()->elements();
          ast::Node* lastElement = elements.empty() ? nullptr : elements.back();
          bool lastElementIsBindingElementRest =
              lastElement != nullptr && ast::isBindingElement(lastElement) && hasDotDotDotToken(lastElement);
          int32_t elementCount = static_cast<int32_t>(elements.size()) - (lastElementIsBindingElementRest ? 1 : 0);
          if (index < elementCount) {
            ast::Node* element = elements[static_cast<size_t>(index)];
            if (ast::isBindingElement(element)) {
              return getTupleElementLabelFromBindingElement(element, index, elementFlags);
            }
          } else if (lastElementIsBindingElementRest) {
            return getTupleElementLabelFromBindingElement(lastElement, index - elementCount, elementFlags);
          }
        }
        break;
      default:
        break;
    }
  }
  return "arg_" + std::to_string(index);
}

TypePredicate* Checker::getTypePredicateOfSignature(Signature* sig) {
  if (getSignatureResolvedTypePredicate(sig) == nullptr) {
    CompositeSignature* composite = signatureComposite(sig);
    if (sig->target != nullptr) {
      if (TypePredicate* targetTypePredicate = getTypePredicateOfSignature(sig->target);
          targetTypePredicate != nullptr) {
        setSignatureResolvedTypePredicate(sig, instantiateTypePredicate(targetTypePredicate, sig->mapper));
      }
    } else if (composite != nullptr) {
      setSignatureResolvedTypePredicate(sig,
                                        getUnionOrIntersectionTypePredicate(composite->signatures, composite->isUnion));
    } else if (sig->declaration != nullptr) {
      if (ast::Node* typeNode = sig->declaration->type(); typeNode != nullptr) {
        if (ast::isTypePredicateNode(typeNode)) {
          setSignatureResolvedTypePredicate(sig, createTypePredicateFromTypePredicateNode(typeNode, sig));
        }
      } else if (ast::isFunctionLikeDeclaration(sig->declaration) &&
                 (signatureResolvedReturnType(sig) == nullptr ||
                  core::hasFlag(signatureResolvedReturnType(sig)->flags, TypeFlags::Boolean)) &&
                 getParameterCount(sig) > 0) {
        if (shareInstantiationMaps_ && !isPreludeSignature(sig)) {
          // The noTypePredicate marker below would read as "no predicate" to another task inferring through the
          // same signature; this task's own stack stops its recursion instead.
          if (std::ranges::find(inferringTypePredicates_, sig) != inferringTypePredicates_.end()) {
            return nullptr;
          }
          inferringTypePredicates_.push_back(sig);
          TypePredicate* inferred = getTypePredicateFromBody(sig->declaration);
          inferringTypePredicates_.pop_back();
          if (inferred != nullptr) {
            setSignatureResolvedTypePredicate(sig, inferred);
          }
        } else {
          setSignatureResolvedTypePredicate(sig, noTypePredicate_);  // avoid infinite loop
          setSignatureResolvedTypePredicate(sig, getTypePredicateFromBody(sig->declaration));
        }
      }
    }
    if (getSignatureResolvedTypePredicate(sig) == nullptr) {
      setSignatureResolvedTypePredicate(sig, noTypePredicate_);
    }
  }
  TypePredicate* predicate = getSignatureResolvedTypePredicate(sig);
  if (predicate == noTypePredicate_) {
    return nullptr;
  }
  return predicate;
}

TypePredicate* Checker::getUnionOrIntersectionTypePredicate(std::span<Signature* const> signatures, bool isUnion) {
  TypePredicate* last = nullptr;
  std::vector<Type*> types;
  for (Signature* sig : signatures) {
    if (TypePredicate* pred = getTypePredicateOfSignature(sig); pred != nullptr) {
      // Constituent type predicates must all have matching kinds. We don't create composite type predicates for
      // assertions.
      if ((pred->kind != TypePredicateKind::This && pred->kind != TypePredicateKind::Identifier) ||
          (last != nullptr && !typePredicateKindsMatch(last, pred))) {
        return nullptr;
      }
      last = pred;
      types.push_back(pred->t);
    } else {
      // In composite union signatures we permit and ignore signatures with a return type `false`.
      Type* returnType = isUnion ? getReturnTypeOfSignature(sig) : nullptr;
      if (returnType != falseType_ && returnType != regularFalseType_) {
        return nullptr;
      }
    }
  }
  if (last == nullptr) {
    return nullptr;
  }
  Type* compositeType = getUnionOrIntersectionType(types, isUnion, UnionReduction::Literal);
  return newTypePredicate(last->kind, last->parameterName, last->parameterIndex, compositeType);
}

bool Checker::typePredicateKindsMatch(TypePredicate* a, TypePredicate* b) {
  return a->kind == b->kind && a->parameterIndex == b->parameterIndex;
}

TypePredicate* Checker::createTypePredicateFromTypePredicateNode(ast::Node* node, Signature* signature) {
  ast::TypePredicateNode* predicateNode = node->asTypePredicateNode();
  Type* t = predicateNode->type != nullptr ? getTypeFromTypeNode(predicateNode->type) : nullptr;
  if (ast::isThisTypeNode(predicateNode->parameterName)) {
    TypePredicateKind kind =
        predicateNode->assertsModifier != nullptr ? TypePredicateKind::AssertsThis : TypePredicateKind::This;
    return newTypePredicate(kind, "" /*parameterName*/, 0 /*parameterIndex*/, t);
  }
  TypePredicateKind kind =
      predicateNode->assertsModifier != nullptr ? TypePredicateKind::AssertsIdentifier : TypePredicateKind::Identifier;
  std::string_view name = predicateNode->parameterName->text();
  auto it = std::ranges::find_if(signature->parameters, [&](ast::Symbol* p) { return p->name() == name; });
  int32_t index = it == signature->parameters.end() ? -1 : static_cast<int32_t>(it - signature->parameters.begin());
  return newTypePredicate(kind, name, index, t);
}

TypePredicate* Checker::instantiateTypePredicate(TypePredicate* predicate, TypeMapper* mapper) {
  Type* t = instantiateType(predicate->t, mapper);
  if (t == predicate->t) {
    return predicate;
  }
  return newTypePredicate(predicate->kind, predicate->parameterName, predicate->parameterIndex, t);
}

TypePredicate* Checker::newTypePredicate(TypePredicateKind kind, std::string_view parameterName, int32_t parameterIndex,
                                         Type* t) {
  TypePredicate* predicate = arena_.make<TypePredicate>();
  predicate->kind = kind;
  predicate->parameterIndex = parameterIndex;
  predicate->parameterName = parameterName;
  predicate->t = t;
  return predicate;
}

bool Checker::isResolvingReturnTypeOfSignature(Signature* signature) {
  if (CompositeSignature* composite = signatureComposite(signature); composite != nullptr) {
    for (Signature* s : composite->signatures) {
      if (isResolvingReturnTypeOfSignature(s)) {
        return true;
      }
    }
  }
  return signatureResolvedReturnType(signature) == nullptr &&
         findResolutionCycleStartIndex(signature, TypeSystemPropertyName::ResolvedReturnType) >= 0;
}

std::vector<Signature*> Checker::findMatchingSignatures(std::span<const std::span<Signature* const>> signatureLists,
                                                        Signature* signature, size_t listIndex) {
  if (!signatureTypeParameters(signature).empty()) {
    // We require an exact match for generic signatures, so we only return signatures from the first
    // signature list and only if they have exact matches in the other signature lists.
    if (listIndex > 0) {
      return {};
    }
    for (size_t i = 1; i < signatureLists.size(); ++i) {
      if (findMatchingSignature(signatureLists[i], signature, false /*partialMatch*/, false /*ignoreThisTypes*/,
                                false /*ignoreReturnTypes*/) == nullptr) {
        return {};
      }
    }
    return {signature};
  }
  std::vector<Signature*> result;
  for (size_t i = 0; i < signatureLists.size(); ++i) {
    // Allow matching non-generic signatures to have excess parameters (as a fallback if exact parameter match is not
    // found) and different return types. Prefer matching this types if possible.
    Signature* match = nullptr;
    if (i == listIndex) {
      match = signature;
    } else {
      match = findMatchingSignature(signatureLists[i], signature, false /*partialMatch*/, false /*ignoreThisTypes*/,
                                    true /*ignoreReturnTypes*/);
      if (match == nullptr) {
        match = findMatchingSignature(signatureLists[i], signature, true /*partialMatch*/, false /*ignoreThisTypes*/,
                                      true /*ignoreReturnTypes*/);
      }
    }
    if (match == nullptr) {
      return {};
    }
    if (std::ranges::find(result, match) == result.end()) {
      result.push_back(match);
    }
  }
  return result;
}

Signature* Checker::findMatchingSignature(std::span<Signature* const> signatureList, Signature* signature,
                                          bool partialMatch, bool ignoreThisTypes, bool ignoreReturnTypes) {
  SimpleTypeComparer compareTypes =
      partialMatch ? SimpleTypeComparer([this](Type* s, Type* t) { return compareTypesSubtypeOf(s, t); })
                   : SimpleTypeComparer([this](Type* s, Type* t) { return compareTypesIdentical(s, t); });
  for (Signature* s : signatureList) {
    if (compareSignaturesIdentical(s, signature, partialMatch, ignoreThisTypes, ignoreReturnTypes, compareTypes) !=
        Ternary::False) {
      return s;
    }
  }
  return nullptr;
}

Ternary Checker::compareSignaturesIdentical(Signature* source, Signature* target, bool partialMatch,
                                            bool ignoreThisTypes, bool ignoreReturnTypes,
                                            const SimpleTypeComparer& compareTypes) {
  if (source == target) {
    return Ternary::True;
  }
  if (!isMatchingSignature(source, target, partialMatch)) {
    return Ternary::False;
  }
  std::span<Type* const> sourceTypeParams = signatureTypeParameters(source);
  std::span<Type* const> targetTypeParams = signatureTypeParameters(target);
  if (sourceTypeParams.size() != targetTypeParams.size()) {
    return Ternary::False;
  }
  // Check that type parameter constraints and defaults match. If they do, instantiate the source
  // signature with the type parameters of the target signature and continue the comparison.
  if (!targetTypeParams.empty()) {
    TypeMapper* mapper = newTypeMapper(arena_, sourceTypeParams, targetTypeParams);
    for (size_t i = 0; i < targetTypeParams.size(); ++i) {
      Type* s = sourceTypeParams[i];
      Type* t = targetTypeParams[i];
      if (!(s == t || (compareTypes(instantiateType(getConstraintOrUnknownFromTypeParameter(s), mapper),
                                    getConstraintOrUnknownFromTypeParameter(t)) != Ternary::False &&
                       compareTypes(instantiateType(getDefaultOrUnknownFromTypeParameter(s), mapper),
                                    getDefaultOrUnknownFromTypeParameter(t)) != Ternary::False))) {
        return Ternary::False;
      }
    }
    source = instantiateSignatureEx(source, mapper, true /*eraseTypeParameters*/);
  }
  Ternary result = Ternary::True;
  if (!ignoreThisTypes) {
    Type* sourceThisType = getThisTypeOfSignature(source);
    if (sourceThisType != nullptr) {
      Type* targetThisType = getThisTypeOfSignature(target);
      if (targetThisType != nullptr) {
        Ternary related = compareTypes(sourceThisType, targetThisType);
        if (related == Ternary::False) {
          return Ternary::False;
        }
        result &= related;
      }
    }
  }
  int32_t targetCount = getParameterCount(target);
  for (int32_t i = 0; i < targetCount; ++i) {
    Type* s = getTypeAtPosition(source, i);
    Type* t = getTypeAtPosition(target, i);
    Ternary related = compareTypes(t, s);
    if (related == Ternary::False) {
      return Ternary::False;
    }
    result &= related;
  }
  if (!ignoreReturnTypes) {
    TypePredicate* sourceTypePredicate = getTypePredicateOfSignature(source);
    TypePredicate* targetTypePredicate = getTypePredicateOfSignature(target);
    if (sourceTypePredicate != nullptr || targetTypePredicate != nullptr) {
      result &= compareTypePredicatesIdentical(sourceTypePredicate, targetTypePredicate, compareTypes);
    } else {
      result &= compareTypes(getReturnTypeOfSignature(source), getReturnTypeOfSignature(target));
    }
  }
  return result;
}

bool Checker::isMatchingSignature(Signature* source, Signature* target, bool partialMatch) {
  int32_t sourceParameterCount = getParameterCount(source);
  int32_t targetParameterCount = getParameterCount(target);
  int32_t sourceMinArgumentCount = getMinArgumentCount(source);
  int32_t targetMinArgumentCount = getMinArgumentCount(target);
  bool sourceHasRestParameter = hasEffectiveRestParameter(source);
  bool targetHasRestParameter = hasEffectiveRestParameter(target);
  if (sourceParameterCount == targetParameterCount && sourceMinArgumentCount == targetMinArgumentCount &&
      sourceHasRestParameter == targetHasRestParameter) {
    return true;
  }
  if (partialMatch && sourceMinArgumentCount <= targetMinArgumentCount) {
    return true;
  }
  return false;
}

bool Checker::compareTypeParametersIdentical(std::span<Type* const> sourceParams, std::span<Type* const> targetParams) {
  if (sourceParams.size() != targetParams.size()) {
    return false;
  }
  TypeMapper* mapper = newTypeMapper(arena_, targetParams, sourceParams);
  for (size_t i = 0; i < sourceParams.size(); ++i) {
    Type* source = sourceParams[i];
    Type* target = targetParams[i];
    if (source == target) {
      continue;
    }
    // We instantiate the target type parameter constraints into the source types so we can recognize
    // `<T, U extends T>` as the same as `<A, B extends A>`
    Type* sourceConstraint = getConstraintFromTypeParameter(source);
    Type* targetConstraint = getConstraintFromTypeParameter(target);
    if (!isTypeIdenticalTo(sourceConstraint != nullptr ? sourceConstraint : unknownType_,
                           instantiateType(targetConstraint != nullptr ? targetConstraint : unknownType_, mapper))) {
      return false;
    }
    // We don't compare defaults - we just use the type parameter defaults from the first signature that seems to
    // match.
  }
  return true;
}

Ternary Checker::compareTypePredicatesIdentical(TypePredicate* source, TypePredicate* target,
                                                const SimpleTypeComparer& compareTypes) {
  if (source == nullptr || target == nullptr || !typePredicateKindsMatch(source, target)) {
    return Ternary::False;
  }
  if (source->t == target->t) {
    return Ternary::True;
  }
  if (source->t != nullptr && target->t != nullptr) {
    return compareTypes(source->t, target->t);
  }
  return Ternary::False;
}

bool Checker::typeCouldHaveTopLevelSingletonTypes(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Boolean)) {
    return false;
  }
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    for (Type* member : t->types()) {
      if (typeCouldHaveTopLevelSingletonTypes(member)) {
        return true;
      }
    }
    return false;
  }
  if (core::hasFlag(t->flags, TypeFlags::Instantiable)) {
    Type* constraint = getConstraintOfType(t);
    if (constraint != nullptr && constraint != t) {
      return typeCouldHaveTopLevelSingletonTypes(constraint);
    }
  }
  return isUnitType(t) || core::hasFlag(t->flags, TypeFlags::TemplateLiteral | TypeFlags::StringMapping);
}

bool Checker::containsMissingType(Type* t) {
  return t == missingType_ || (core::hasFlag(t->flags, TypeFlags::Union) && t->types()[0] == missingType_);
}

std::vector<ast::Symbol*> Checker::getExactOptionalUnassignableProperties(Type* source, Type* target) {
  if (isTupleType(source) && isTupleType(target)) {
    return {};
  }
  std::vector<ast::Symbol*> out;
  for (ast::Symbol* targetProp : getPropertiesOfType(target)) {
    Type* targetType = getTypeOfSymbol(targetProp);
    if (containsMissingType(targetType) &&
        isExactOptionalPropertyMismatch(getTypeOfPropertyOfType(source, targetProp->name()), targetType)) {
      out.push_back(targetProp);
    }
  }
  return out;
}

bool Checker::isExactOptionalPropertyMismatch(Type* source, Type* target) {
  return source != nullptr && target != nullptr && maybeTypeOfKind(source, TypeFlags::Undefined) &&
         containsMissingType(target);
}

std::string Checker::getPropertyNameFromIndex(Type* indexType, ast::Node* accessNode) {
  if (isTypeUsableAsPropertyName(indexType)) {
    return getPropertyNameFromType(indexType);
  }
  if (accessNode != nullptr) {
    if (auto propName = getEffectivePropertyNameForPropertyNameNode(accessNode); propName.has_value()) {
      return *propName;
    }
  }
  return std::string(ast::internalSymbolNameMissing);
}

Type* Checker::getTypeOfPropertyInTypes(std::span<Type* const> types, std::string_view name) {
  std::vector<Type*> propTypes;
  propTypes.reserve(types.size());
  for (Type* t : types) {
    propTypes.push_back(getTypeOfPropertyInType(t, name));
  }
  return getUnionType(propTypes);
}

Type* Checker::getTypeOfPropertyInType(Type* t, std::string_view name) {
  t = getApparentType(t);
  ast::Symbol* prop = nullptr;
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    prop = getPropertyOfUnionOrIntersectionType(t, name, false);
  } else {
    prop = getPropertyOfObjectType(t, name);
  }
  if (prop != nullptr) {
    return getTypeOfSymbol(prop);
  }
  IndexInfo* indexInfo = getApplicableIndexInfoForName(t, name);
  if (indexInfo != nullptr) {
    return indexInfo->valueType;
  }
  return undefinedType_;
}

bool Checker::isTypeSubsetOf(Type* source, Type* target) {
  return source == target || core::hasFlag(source->flags, TypeFlags::Never) ||
         (core::hasFlag(target->flags, TypeFlags::Union) && isTypeSubsetOfUnion(source, target));
}

bool Checker::isTypeSubsetOfUnion(Type* source, Type* target) {
  if (core::hasFlag(source->flags, TypeFlags::Union)) {
    auto sourceTypes = source->types();
    auto targetTypes = target->types();
    if (sourceTypes.size() > targetTypes.size()) {
      return false;
    }
    size_t targetWidth = std::bit_width(targetTypes.size());
    if (sourceTypes.size() * targetWidth * 8 >= targetTypes.size()) {
      for (Type* t : sourceTypes) {
        auto it = std::find(targetTypes.begin(), targetTypes.end(), t);
        if (it == targetTypes.end()) {
          return false;
        }
        targetTypes = targetTypes.subspan(static_cast<size_t>(it - targetTypes.begin()) + 1);
      }
      return true;
    }
    for (Type* t : sourceTypes) {
      auto it = std::lower_bound(targetTypes.begin(), targetTypes.end(), t,
                                 [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
      if (it == targetTypes.end() || *it != t) {
        return false;
      }
      targetTypes = targetTypes.subspan(static_cast<size_t>(it - targetTypes.begin()) + 1);
    }
    return true;
  }
  if (core::hasFlag(source->flags, TypeFlags::EnumLike) && getBaseTypeOfEnumLikeType(source) == target) {
    return true;
  }
  return containsType(target->types(), source);
}

bool Checker::isObjectTypeWithInferableIndex(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    for (Type* m : t->types()) {
      if (!isObjectTypeWithInferableIndex(m)) {
        return false;
      }
    }
    return true;
  }
  if (t->symbol != nullptr &&
      core::hasFlag(t->symbol->flags(), ast::SymbolFlags::ObjectLiteral | ast::SymbolFlags::TypeLiteral |
                                            ast::SymbolFlags::Enum | ast::SymbolFlags::ValueModule) &&
      !core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Class) && !typeHasCallOrConstructSignatures(t)) {
    return true;
  }
  if (core::hasFlag(t->objectFlags, ObjectFlags::JSLiteral | ObjectFlags::ObjectRestType)) {
    return true;
  }
  if (core::hasFlag(t->objectFlags, ObjectFlags::ReverseMapped)) {
    return isObjectTypeWithInferableIndex(t->asReverseMappedType()->source);
  }
  return false;
}

Relater* Checker::getRelater() {
  Relater* r = freeRelater_;
  if (r == nullptr) {
    relaterPool_.emplace_back(new Relater(this));
    return relaterPool_.back().get();
  }
  freeRelater_ = r->next_;
  r->next_ = nullptr;
  return r;
}

void Checker::putRelater(Relater* r) {
  r->reset();
  r->next_ = freeRelater_;
  freeRelater_ = r;
}

Ternary Relater::isRelatedToEx(Type* originalSource, Type* originalTarget, RecursionFlags recursionFlags,
                               bool reportErrors, const diagnostics::Message* headMessage,
                               IntersectionState intersectionState) {
  if (originalSource == originalTarget) {
    return Ternary::True;
  }
  if (core::hasFlag(originalSource->flags, TypeFlags::Object) &&
      core::hasFlag(originalTarget->flags, TypeFlags::Primitive)) {
    ErrorReporter reporter;
    if (reportErrors) {
      reporter = [this](const diagnostics::Message* msg, std::vector<std::string> args) {
        reportError(msg, std::move(args));
      };
    }
    if ((relation_ == &c_->comparableRelation_ && !core::hasFlag(originalTarget->flags, TypeFlags::Never) &&
         c_->isSimpleTypeRelatedTo(originalTarget, originalSource, relation_)) ||
        c_->isSimpleTypeRelatedTo(originalSource, originalTarget, relation_, reporter)) {
      return Ternary::True;
    }
    if (reportErrors) {
      reportErrorResults(originalSource, originalTarget, originalSource, originalTarget, headMessage);
    }
    return Ternary::False;
  }
  if (core::hasFlag(originalTarget->flags, TypeFlags::TemplateLiteral) && relation_ != &c_->identityRelation_ &&
      c_->isDefinitelyNotRelatedToTemplateLiteral(originalSource, originalTarget->asTemplateLiteralType(), relation_)) {
    if (reportErrors) {
      Type* normalizedSource = c_->getNormalizedType(originalSource, false /*writing*/);
      reportErrorResults(originalSource, originalTarget, normalizedSource, originalTarget, headMessage);
    }
    return Ternary::False;
  }

  Type* source = c_->getNormalizedType(originalSource, false /*writing*/);
  Type* target = c_->getNormalizedType(originalTarget, true /*writing*/);
  if (source == target) {
    return Ternary::True;
  }
  if (relation_ == &c_->identityRelation_) {
    if (source->flags != target->flags) {
      return Ternary::False;
    }
    if (core::hasFlag(source->flags, TypeFlags::Singleton)) {
      return Ternary::True;
    }
    return recursiveTypeRelatedTo(source, target, false /*reportErrors*/, IntersectionState::None, recursionFlags);
  }
  // We fastpath comparing a type parameter to exactly its constraint, as this is _super_ common,
  // and otherwise, for type parameters in large unions, causes us to need to compare the union to itself,
  // as we break down the _target_ union first, _then_ get the source constraint - so for every
  // member of the target, we attempt to find a match in the source. This avoids that in cases where
  // the target is exactly the constraint.
  if (core::hasFlag(source->flags, TypeFlags::TypeParameter) && c_->getConstraintOfType(source) == target) {
    return Ternary::True;
  }
  if (core::hasFlag(source->flags, TypeFlags::DefinitelyNonNullable) &&
      core::hasFlag(target->flags, TypeFlags::Union)) {
    auto types = target->types();
    Type* candidate = nullptr;
    if (types.size() == 2 && core::hasFlag(types[0]->flags, TypeFlags::Nullable)) {
      candidate = types[1];
    } else if (types.size() == 3 && core::hasFlag(types[0]->flags, TypeFlags::Nullable) &&
               core::hasFlag(types[1]->flags, TypeFlags::Nullable)) {
      candidate = types[2];
    }
    if (candidate != nullptr && !core::hasFlag(candidate->flags, TypeFlags::Nullable)) {
      target = c_->getNormalizedType(candidate, true /*writing*/);
      if (source == target) {
        return Ternary::True;
      }
    }
  }
  ErrorReporter simpleReporter;
  if (reportErrors) {
    simpleReporter = [this](const diagnostics::Message* msg, std::vector<std::string> args) {
      reportError(msg, std::move(args));
    };
  }
  if ((relation_ == &c_->comparableRelation_ && !core::hasFlag(target->flags, TypeFlags::Never) &&
       c_->isSimpleTypeRelatedTo(target, source, relation_)) ||
      c_->isSimpleTypeRelatedTo(source, target, relation_, simpleReporter)) {
    return Ternary::True;
  }
  if (core::hasFlag(source->flags, TypeFlags::StructuredOrInstantiable) ||
      core::hasFlag(target->flags, TypeFlags::StructuredOrInstantiable)) {
    bool isPerformingExcessPropertyChecks = !core::hasFlag(intersectionState, IntersectionState::Target) &&
                                            isObjectLiteralType(source) &&
                                            core::hasFlag(source->objectFlags, ObjectFlags::FreshLiteral);
    if (isPerformingExcessPropertyChecks) {
      if (hasExcessProperties(source, target, reportErrors)) {
        if (reportErrors) {
          reportRelationError(headMessage, source, originalTarget->alias != nullptr ? originalTarget : target);
        }
        return Ternary::False;
      }
    }
    bool isPerformingCommonPropertyChecks =
        (relation_ != &c_->comparableRelation_ || isUnitType(source)) &&
        !core::hasFlag(intersectionState, IntersectionState::Target) &&
        core::hasFlag(source->flags, TypeFlags::Primitive | TypeFlags::Object | TypeFlags::Intersection) &&
        source != c_->globalObjectType_ && core::hasFlag(target->flags, TypeFlags::Object | TypeFlags::Intersection) &&
        c_->isWeakType(target) &&
        (!c_->getPropertiesOfType(source).empty() || c_->typeHasCallOrConstructSignatures(source));
    bool isComparingJsxAttributes = core::hasFlag(source->objectFlags, ObjectFlags::JsxAttributes);
    if (isPerformingCommonPropertyChecks && !c_->hasCommonProperties(source, target, isComparingJsxAttributes)) {
      if (reportErrors) {
        std::string sourceString = c_->typeToString(originalSource->alias != nullptr ? originalSource : source);
        std::string targetString = c_->typeToString(originalTarget->alias != nullptr ? originalTarget : target);
        auto calls = c_->getSignaturesOfType(source, SignatureKind::Call);
        auto constructs = c_->getSignaturesOfType(source, SignatureKind::Construct);
        if ((!calls.empty() && isRelatedTo(c_->getReturnTypeOfSignature(calls[0]), target, RecursionFlags::Source,
                                           false) != Ternary::False) ||
            (!constructs.empty() && isRelatedTo(c_->getReturnTypeOfSignature(constructs[0]), target,
                                                RecursionFlags::Source, false) != Ternary::False)) {
          reportError(&diagnostics::Value_of_type_0_has_no_properties_in_common_with_type_1_Did_you_mean_to_call_it,
                      {sourceString, targetString});
        } else {
          reportError(&diagnostics::Type_0_has_no_properties_in_common_with_type_1, {sourceString, targetString});
        }
      }
      return Ternary::False;
    }
    bool skipCaching = (core::hasFlag(source->flags, TypeFlags::Union) && source->types().size() < 4 &&
                        !core::hasFlag(target->flags, TypeFlags::Union)) ||
                       (core::hasFlag(target->flags, TypeFlags::Union) && target->types().size() < 4 &&
                        !core::hasFlag(source->flags, TypeFlags::StructuredOrInstantiable));
    Ternary result = skipCaching
                         ? unionOrIntersectionRelatedTo(source, target, reportErrors, intersectionState)
                         : recursiveTypeRelatedTo(source, target, reportErrors, intersectionState, recursionFlags);
    if (result != Ternary::False) {
      return result;
    }
  }
  if (reportErrors) {
    reportErrorResults(originalSource, originalTarget, source, target, headMessage);
  }
  return Ternary::False;
}

bool Relater::hasExcessProperties(Type* source, Type* target, bool reportErrors) {
  if (!isExcessPropertyCheckTarget(target) ||
      (!c_->noImplicitAny_ && core::hasFlag(target->objectFlags, ObjectFlags::JSLiteral))) {
    return false;
  }
  bool isComparingJsxAttributes = core::hasFlag(source->objectFlags, ObjectFlags::JsxAttributes);
  if ((relation_ == &c_->assignableRelation_ || relation_ == &c_->comparableRelation_) &&
      (c_->isTypeSubsetOf(c_->globalObjectType_, target) ||
       (!isComparingJsxAttributes && c_->isEmptyObjectType(target)))) {
    return false;
  }
  Type* reducedTarget = target;
  bool hasCheckTypes = false;
  Type* singleSlot = nullptr;
  std::span<Type* const> checkTypes;
  if (core::hasFlag(target->flags, TypeFlags::Union)) {
    reducedTarget =
        c_->findMatchingDiscriminantType(source, target, [this](Type* s, Type* t) { return isRelatedToSimple(s, t); });
    if (reducedTarget == nullptr) {
      reducedTarget = c_->filterPrimitivesIfContainsNonPrimitive(target);
    }
    checkTypes = reducedTarget->distributed(singleSlot);
    hasCheckTypes = true;
  }
  for (ast::Symbol* prop : c_->getPropertiesOfType(source)) {
    if (shouldCheckAsExcessProperty(prop, source->symbol) && !isIgnoredJsxProperty(source, prop)) {
      if (!c_->isKnownProperty(reducedTarget, prop->name(), isComparingJsxAttributes)) {
        if (reportErrors) {
          Type* errorTarget = c_->filterType(reducedTarget, isExcessPropertyCheckTarget);
          TSPP_ASSERT(errorNode_ != nullptr, "No errorNode in hasExcessProperties");
          if (ast::isJsxAttributes(errorNode_) || ast::isJsxOpeningLikeElement(errorNode_) ||
              (errorNode_->parent != nullptr && ast::isJsxOpeningLikeElement(errorNode_->parent))) {
            // JsxAttributes has an object-literal flag and undergo same type-assignablity check as normal
            // object-literal. However, using an object-literal error message will be very confusing to the users so
            // we give different a message.
            if (prop->valueDeclaration() != nullptr && ast::isJsxAttribute(prop->valueDeclaration()) &&
                ast::getSourceFileOfNode(errorNode_) == ast::getSourceFileOfNode(prop->valueDeclaration()->name())) {
              // Note that extraneous children (as in `<NoChild>extra</NoChild>`) don't pass this check,
              // since `children` is a Kind.PropertySignature instead of a Kind.JsxAttribute.
              errorNode_ = prop->valueDeclaration()->name();
            }
            std::string propName = c_->symbolToString(prop);
            ast::Symbol* suggestionSymbol = c_->getSuggestedSymbolForNonexistentJSXAttribute(propName, errorTarget);
            if (suggestionSymbol != nullptr) {
              reportError(&diagnostics::Property_0_does_not_exist_on_type_1_Did_you_mean_2,
                          {propName, c_->typeToString(errorTarget), c_->symbolToString(suggestionSymbol)});
            } else {
              reportError(&diagnostics::Property_0_does_not_exist_on_type_1, {propName, c_->typeToString(errorTarget)});
            }
          } else {
            ast::Node* objectLiteralDeclaration = (source->symbol != nullptr && !source->symbol->declarations().empty())
                                                      ? source->symbol->declarations()[0]
                                                      : nullptr;
            std::string suggestion;
            if (prop->valueDeclaration() != nullptr && ast::isObjectLiteralElement(prop->valueDeclaration()) &&
                objectLiteralDeclaration != nullptr &&
                ast::findAncestor(prop->valueDeclaration(),
                                  [objectLiteralDeclaration](ast::Node* d) { return d == objectLiteralDeclaration; }) !=
                    nullptr &&
                ast::getSourceFileOfNode(objectLiteralDeclaration) == ast::getSourceFileOfNode(errorNode_)) {
              ast::Node* name = prop->valueDeclaration()->name();
              errorNode_ = name;
              if (name != nullptr && ast::isIdentifier(name)) {
                suggestion = c_->getSuggestionForNonexistentProperty(name->text(), errorTarget);
              }
            }
            if (!suggestion.empty()) {
              reportError(
                  &diagnostics::
                      Object_literal_may_only_specify_known_properties_but_0_does_not_exist_in_type_1_Did_you_mean_to_write_2,
                  {c_->symbolToString(prop), c_->typeToString(errorTarget), suggestion});
            } else {
              reportError(&diagnostics::Object_literal_may_only_specify_known_properties_and_0_does_not_exist_in_type_1,
                          {c_->symbolToString(prop), c_->typeToString(errorTarget)});
            }
          }
        }
        return true;
      }
      if (hasCheckTypes &&
          isRelatedTo(c_->getTypeOfSymbol(prop), c_->getTypeOfPropertyInTypes(checkTypes, prop->name()),
                      RecursionFlags::Both, reportErrors) == Ternary::False) {
        if (reportErrors) {
          reportError(&diagnostics::Types_of_property_0_are_incompatible, {c_->symbolToString(prop)});
        }
        return true;
      }
    }
  }
  return false;
}

Ternary Relater::unionOrIntersectionRelatedTo(Type* source, Type* target, bool reportErrors,
                                              IntersectionState intersectionState) {
  if (core::hasFlag(source->flags, TypeFlags::Union)) {
    if (core::hasFlag(target->flags, TypeFlags::Union)) {
      Type* sourceOrigin = source->asUnionType()->origin;
      if (sourceOrigin != nullptr && core::hasFlag(sourceOrigin->flags, TypeFlags::Intersection) &&
          target->alias != nullptr) {
        auto originTypes = sourceOrigin->types();
        if (std::find(originTypes.begin(), originTypes.end(), target) != originTypes.end()) {
          return Ternary::True;
        }
      }
      Type* targetOrigin = target->asUnionType()->origin;
      if (targetOrigin != nullptr && core::hasFlag(targetOrigin->flags, TypeFlags::Union) && source->alias != nullptr) {
        auto originTypes = targetOrigin->types();
        if (std::find(originTypes.begin(), originTypes.end(), source) != originTypes.end()) {
          return Ternary::True;
        }
      }
    }
    if (relation_ == &c_->comparableRelation_) {
      return someTypeRelatedToType(source, target, reportErrors && !core::hasFlag(source->flags, TypeFlags::Primitive),
                                   intersectionState);
    }
    return eachTypeRelatedToType(source, target, reportErrors && !core::hasFlag(source->flags, TypeFlags::Primitive),
                                 intersectionState);
  }
  if (core::hasFlag(target->flags, TypeFlags::Union)) {
    return typeRelatedToSomeType(c_->getRegularTypeOfObjectLiteral(source), target,
                                 reportErrors && !core::hasFlag(source->flags, TypeFlags::Primitive) &&
                                     !core::hasFlag(target->flags, TypeFlags::Primitive),
                                 intersectionState);
  }
  if (core::hasFlag(target->flags, TypeFlags::Intersection)) {
    return typeRelatedToEachType(source, target, reportErrors, IntersectionState::Target);
  }
  if (relation_ == &c_->comparableRelation_ && core::hasFlag(target->flags, TypeFlags::Primitive)) {
    std::span<Type* const> types = source->types();
    std::vector<Type*> constraints;
    constraints.reserve(types.size());
    bool changed = false;
    for (Type* t : types) {
      Type* m = t;
      if (core::hasFlag(t->flags, TypeFlags::Instantiable)) {
        Type* constraint = c_->getBaseConstraintOfType(t);
        m = constraint != nullptr ? constraint : c_->unknownType_;
      }
      changed = changed || m != t;
      constraints.push_back(m);
    }
    if (changed) {
      source = c_->getIntersectionType(constraints);
      if (core::hasFlag(source->flags, TypeFlags::Never)) {
        return Ternary::False;
      }
      if (!core::hasFlag(source->flags, TypeFlags::Intersection)) {
        Ternary result = isRelatedTo(source, target, RecursionFlags::Source, false /*reportErrors*/);
        if (result != Ternary::False) {
          return result;
        }
        return isRelatedTo(target, source, RecursionFlags::Source, false /*reportErrors*/);
      }
    }
  }
  return someTypeRelatedToType(source, target, false /*reportErrors*/, IntersectionState::Source);
}

Ternary Relater::someTypeRelatedToType(Type* source, Type* target, bool reportErrors,
                                       IntersectionState intersectionState) {
  auto sourceTypes = source->types();
  if (core::hasFlag(source->flags, TypeFlags::Union) && c_->containsType(sourceTypes, target)) {
    return Ternary::True;
  }
  for (size_t i = 0; i < sourceTypes.size(); ++i) {
    Ternary related = isRelatedToEx(sourceTypes[i], target, RecursionFlags::Source,
                                    reportErrors && i + 1 == sourceTypes.size(), nullptr, intersectionState);
    if (related != Ternary::False) {
      return related;
    }
  }
  return Ternary::False;
}

Ternary Relater::eachTypeRelatedToType(Type* source, Type* target, bool reportErrors,
                                       IntersectionState intersectionState) {
  Ternary result = Ternary::True;
  auto sourceTypes = source->types();
  Type* strippedTarget = getUndefinedStrippedTargetIfNeeded(source, target);
  std::span<Type* const> strippedTypes;
  if (core::hasFlag(strippedTarget->flags, TypeFlags::Union)) {
    strippedTypes = strippedTarget->types();
  }
  for (size_t i = 0; i < sourceTypes.size(); ++i) {
    Type* sourceType = sourceTypes[i];
    if (core::hasFlag(strippedTarget->flags, TypeFlags::Union) && sourceTypes.size() >= strippedTypes.size() &&
        !strippedTypes.empty() && sourceTypes.size() % strippedTypes.size() == 0) {
      Ternary related = isRelatedToEx(sourceType, strippedTypes[i % strippedTypes.size()], RecursionFlags::Both,
                                      false /*reportErrors*/, nullptr, intersectionState);
      if (related != Ternary::False) {
        result &= related;
        continue;
      }
    }
    Ternary related =
        isRelatedToEx(sourceType, target, RecursionFlags::Source, reportErrors, nullptr, intersectionState);
    if (related == Ternary::False) {
      return Ternary::False;
    }
    result &= related;
  }
  return result;
}

Type* Relater::getUndefinedStrippedTargetIfNeeded(Type* source, Type* target) {
  if (core::hasFlag(source->flags, TypeFlags::Union) && core::hasFlag(target->flags, TypeFlags::Union) &&
      !core::hasFlag(source->types()[0]->flags, TypeFlags::Undefined) &&
      core::hasFlag(target->types()[0]->flags, TypeFlags::Undefined)) {
    return c_->extractTypesOfKind(target, ~TypeFlags::Undefined);
  }
  return target;
}

Ternary Relater::typeRelatedToSomeType(Type* source, Type* target, bool reportErrors,
                                       IntersectionState intersectionState) {
  auto targetTypes = target->types();
  if (core::hasFlag(target->flags, TypeFlags::Union)) {
    if (c_->containsType(targetTypes, source)) {
      return Ternary::True;
    }
    if (relation_ != &c_->comparableRelation_ && core::hasFlag(target->objectFlags, ObjectFlags::PrimitiveUnion) &&
        !core::hasFlag(source->flags, TypeFlags::EnumLiteral) &&
        (core::hasFlag(source->flags,
                       TypeFlags::StringLiteral | TypeFlags::BooleanLiteral | TypeFlags::BigIntLiteral) ||
         ((relation_ == &c_->subtypeRelation_ || relation_ == &c_->strictSubtypeRelation_) &&
          core::hasFlag(source->flags, TypeFlags::NumberLiteral)))) {
      LiteralType* lit = source->asLiteralType();
      Type* alternateForm = (source == lit->regularType) ? c_->literalFreshType(lit) : lit->regularType;
      Type* primitive = nullptr;
      if (core::hasFlag(source->flags, TypeFlags::StringLiteral)) {
        primitive = c_->stringType_;
      } else if (core::hasFlag(source->flags, TypeFlags::NumberLiteral)) {
        primitive = c_->numberType_;
      } else if (core::hasFlag(source->flags, TypeFlags::BigIntLiteral)) {
        primitive = c_->bigintType_;
      }
      if ((primitive != nullptr && c_->containsType(targetTypes, primitive)) ||
          (alternateForm != nullptr && c_->containsType(targetTypes, alternateForm))) {
        return Ternary::True;
      }
      return Ternary::False;
    }
    Type* match = c_->getMatchingUnionConstituentForType(target, source);
    if (match != nullptr) {
      Ternary related = isRelatedToEx(source, match, RecursionFlags::Target, false /*reportErrors*/,
                                      nullptr /*headMessage*/, intersectionState);
      if (related != Ternary::False) {
        return related;
      }
    }
  }
  for (Type* t : targetTypes) {
    Ternary related =
        isRelatedToEx(source, t, RecursionFlags::Target, false /*reportErrors*/, nullptr, intersectionState);
    if (related != Ternary::False) {
      return related;
    }
  }
  if (reportErrors) {
    // Elaborate only if we can find a best matching type in the target union
    Type* bestMatchingType =
        c_->getBestMatchingType(source, target, [this](Type* s, Type* t) { return isRelatedToSimple(s, t); });
    if (bestMatchingType != nullptr) {
      isRelatedToEx(source, bestMatchingType, RecursionFlags::Target, true /*reportErrors*/, nullptr /*headMessage*/,
                    intersectionState);
    }
  }
  return Ternary::False;
}

Ternary Relater::typeRelatedToEachType(Type* source, Type* target, bool reportErrors,
                                       IntersectionState intersectionState) {
  Ternary result = Ternary::True;
  for (Type* targetType : target->types()) {
    Ternary related =
        isRelatedToEx(source, targetType, RecursionFlags::Target, reportErrors, nullptr, intersectionState);
    if (related == Ternary::False) {
      return Ternary::False;
    }
    result &= related;
  }
  return result;
}

Ternary Relater::eachTypeRelatedToSomeType(Type* source, Type* target) {
  Ternary result = Ternary::True;
  for (Type* sourceType : source->types()) {
    Ternary related = typeRelatedToSomeType(sourceType, target, false /*reportErrors*/, IntersectionState::None);
    if (related == Ternary::False) {
      return Ternary::False;
    }
    result &= related;
  }
  return result;
}

Ternary Relater::recursiveTypeRelatedTo(Type* source, Type* target, bool reportErrors,
                                        IntersectionState intersectionState, RecursionFlags recursionFlags) {
  if (overflow_) {
    // Note that stack depth overflows can cause _any_ relation involving structured types to become false, so it is
    // important to have well-defined behavior even in cases that shouldn't normally occur.
    return Ternary::False;
  }
  auto [id, constrained] = c_->getRelationKey(source, target, intersectionState, relation_ == &c_->identityRelation_,
                                              false /*ignoreConstraints*/);
  if (RelationComparisonResult entry = relation_->get(id); entry != RelationComparisonResult::None) {
    if (reportErrors && core::hasFlag(entry, RelationComparisonResult::Failed) &&
        !core::hasFlag(entry, RelationComparisonResult::Overflow)) {
      // We are elaborating errors and the cached result is a failure not due to a comparison overflow,
      // so we will do the comparison again to generate an error message.
    } else {
      c_->reliabilityFlags_ |=
          entry & (RelationComparisonResult::ReportsUnmeasurable | RelationComparisonResult::ReportsUnreliable);
#ifdef TSPP_CENSUS
      if (core::hasFlag(entry, RelationComparisonResult::Overflow)) {
        ::tspp::checker::census::record(::tspp::checker::census::Event::RelationOverflowReplay, c_->censusProgramId(),
                                        c_->censusFile_);
      }
#endif
      if (reportErrors && core::hasFlag(entry, RelationComparisonResult::Overflow)) {
        reportError(&diagnostics::Excessive_complexity_comparing_types_0_and_1,
                    {c_->typeToString(source), c_->typeToString(target)});
      }
      return core::hasFlag(entry, RelationComparisonResult::Succeeded) ? Ternary::True : Ternary::False;
    }
  }
  if (relationCount_ <= 0) {
    overflow_ = true;
    return Ternary::False;
  }
  // If source and target are already being compared, consider them related with assumptions
  if (maybeKeysSet_.contains(id)) {
    return Ternary::Maybe;
  }
  // A constrained key indicates that we have type references that reference constrained
  // type parameters. For such keys we also check against the key we would have gotten if all type parameters
  // were unconstrained.
  if (constrained) {
    CacheHashKey broadestEquivalentId =
        c_->getRelationKey(source, target, intersectionState, relation_ == &c_->identityRelation_,
                           true /*ignoreConstraints*/)
            .first;
    if (maybeKeysSet_.contains(broadestEquivalentId)) {
      return Ternary::Maybe;
    }
  }
  if (sourceStack_.size() == 100 || targetStack_.size() == 100) {
    c_->noteOrderDependence();
#ifdef TSPP_CENSUS
    ::tspp::checker::census::record(::tspp::checker::census::Event::RelationDepth, c_->censusProgramId(),
                                    c_->censusFile_);
#endif
    // We stop relating if we reach 100 levels of nesting. This is a backstop to catch infinite recursion
    // that wasn't caught by isDeeplyNestedType. It will also stop relating types that truly are over 100
    // levels deep, but those are exceedingly rare.
    return Ternary::Maybe;
  }
  size_t maybeStart = maybeKeys_.size();
  maybeKeys_.push_back(id);
  maybeKeysSet_.insert(id);
  // A different creation order can change the cutoff only if both sides
  // repeat on the same path. They can reach that depth at different steps.
  Expansion saved = expansion_;
  auto descend = [&](Type* t, std::vector<Type*>& stack, ExpandingFlags side) -> Type* {
    stack.push_back(t);
    if (core::hasFlag(expansion_.actual, side)) {
      return nullptr;
    }
    Checker::ComparisonNesting nesting;
    if (c_->isDeeplyNestedType(t, stack, 3, nullptr, &nesting)) {
      expansion_.actual |= side;
    }
    if (nesting.possible) {
      expansion_.possible |= side;
    }
    expansion_.variable |= nesting.variable;
    return nesting.mustFollow;
  };
  Type* sourcePrevious = nullptr;
  Type* targetPrevious = nullptr;
  if (core::hasFlag(recursionFlags, RecursionFlags::Source)) {
    sourcePrevious = descend(source, sourceStack_, ExpandingFlags::Source);
  }
  if (core::hasFlag(recursionFlags, RecursionFlags::Target)) {
    targetPrevious = descend(target, targetStack_, ExpandingFlags::Target);
  }
  if (expansion_.possible == ExpandingFlags::Both && saved.possible != ExpandingFlags::Both) {
    ++c_->orderSensitiveComparisons_;
  }
  RelationComparisonResult saveReliabilityFlags = c_->reliabilityFlags_;
  c_->reliabilityFlags_ = RelationComparisonResult::None;
  Ternary result = Ternary::False;
  if (expansion_.actual == ExpandingFlags::Both) {
#ifdef TSPP_CENSUS
    ::tspp::checker::census::record(::tspp::checker::census::Event::RelationCutShort, c_->censusProgramId(),
                                    c_->censusFile_);
#endif
    result = Ternary::Maybe;
  } else {
    result = structuredTypeRelatedTo(source, target, reportErrors, intersectionState);
  }
  // Stopping here assumes success. Another order could expose an error
  // below the cutoff, or stop before a failure we just found. Overloads
  // and conditional types use the result without requesting an error.
  if (expansion_.variable && expansion_.possible == ExpandingFlags::Both) {
    bool couldHideFailure = result == Ternary::False && (saved.possible != ExpandingFlags::Both || !saved.variable);
    // Two distinct types cannot both have been created before each other.
    bool oppositeOrders = source != target && sourcePrevious == target && targetPrevious == source &&
                          saved.possible == ExpandingFlags::None && expansion_.actual == ExpandingFlags::None;
    if (expansion_.actual == ExpandingFlags::Both || (couldHideFailure && !oppositeOrders)) {
      c_->noteOrderDependence();
    }
  }
  RelationComparisonResult propagatingVarianceFlags = c_->reliabilityFlags_;
  c_->reliabilityFlags_ |= saveReliabilityFlags;
  if (core::hasFlag(recursionFlags, RecursionFlags::Source)) {
    sourceStack_.pop_back();
  }
  if (core::hasFlag(recursionFlags, RecursionFlags::Target)) {
    targetStack_.pop_back();
  }
  expansion_ = saved;

  auto resetMaybeStack = [&](bool markAllAsSucceeded) {
    for (size_t i = maybeStart; i < maybeKeys_.size(); ++i) {
      maybeKeysSet_.erase(maybeKeys_[i]);
      if (markAllAsSucceeded) {
        relation_->set(maybeKeys_[i], RelationComparisonResult::Succeeded | propagatingVarianceFlags);
        --relationCount_;
      }
    }
    maybeKeys_.resize(maybeStart);
  };

  if (result != Ternary::False) {
    if (result == Ternary::True || (sourceStack_.empty() && targetStack_.empty())) {
      // If result is definitely true, record all maybe keys as having succeeded. Also, record Ternary.Maybe
      // results as having succeeded once we reach depth 0, but never record Ternary.Unknown results.
      bool markSucceeded = result == Ternary::True || result == Ternary::Maybe;
#ifdef TSPP_CENSUS
      if (markSucceeded && propagatingVarianceFlags != RelationComparisonResult::None) {
        ::tspp::checker::census::record(::tspp::checker::census::Event::RelationUnreliable, c_->censusProgramId(),
                                        c_->censusFile_);
      }
#endif
      resetMaybeStack(markSucceeded);
    }
    // Note: it's intentional that we don't reset in the else case;
    // we leave them on the stack such that when we hit depth zero
    // above, we can report all of them as successful.
  } else {
    // A false result goes straight into global cache (when something is false under
    // assumptions it will also be false without assumptions)
#ifdef TSPP_CENSUS
    if (propagatingVarianceFlags != RelationComparisonResult::None) {
      ::tspp::checker::census::record(::tspp::checker::census::Event::RelationUnreliable, c_->censusProgramId(),
                                      c_->censusFile_);
    }
#endif
    relation_->set(id, RelationComparisonResult::Failed | propagatingVarianceFlags);
    --relationCount_;
    resetMaybeStack(false);
  }
  return result;
}

Ternary Relater::structuredTypeRelatedTo(Type* source, Type* target, bool reportErrors,
                                         IntersectionState intersectionState) {
  RelaterErrorState saveErrorState = getErrorState();
  Ternary result = structuredTypeRelatedToWorker(source, target, reportErrors, intersectionState);
  if (relation_ != &c_->identityRelation_) {
    if (result == Ternary::False &&
        (core::hasFlag(source->flags, TypeFlags::Intersection) ||
         (core::hasFlag(source->flags, TypeFlags::TypeParameter) && core::hasFlag(target->flags, TypeFlags::Union)))) {
      std::span<Type* const> sourceTypes =
          core::hasFlag(source->flags, TypeFlags::Intersection) ? source->types() : std::span<Type* const>(&source, 1);
      Type* constraint =
          c_->getEffectiveConstraintOfIntersection(sourceTypes, core::hasFlag(target->flags, TypeFlags::Union));
      if (constraint != nullptr && everyType(constraint, [source](Type* t) { return t != source; })) {
        // TODO: Stack errors so we get a pyramid for the "normal" comparison above, _and_ a second for this
        result = isRelatedToEx(constraint, target, RecursionFlags::Source, false /*reportErrors*/,
                               nullptr /*headMessage*/, intersectionState);
      }
    }
    // When the target is an intersection we need an extra property check that eliminates
    // intersections with conflicting properties.
    if (result != Ternary::False && !core::hasFlag(intersectionState, IntersectionState::Target) &&
        core::hasFlag(target->flags, TypeFlags::Intersection) && !c_->isGenericObjectType(target) &&
        core::hasFlag(source->flags, TypeFlags::Object | TypeFlags::Intersection)) {
      result &= propertiesRelatedTo(source, target, reportErrors, {} /*excludedProperties*/, false /*optionalsOnly*/,
                                    IntersectionState::None);
      if (result != Ternary::False && isObjectLiteralType(source) &&
          core::hasFlag(source->objectFlags, ObjectFlags::FreshLiteral)) {
        result &= indexSignaturesRelatedTo(source, target, false /*sourceIsPrimitive*/, reportErrors,
                                           IntersectionState::None);
      }
    } else if (result != Ternary::False && c_->isNonGenericObjectType(target) && !c_->isArrayOrTupleType(target) &&
               isSourceIntersectionNeedingExtraCheck(source, target)) {
      // When the source is an intersection we need an extra check of any optional properties in the target to
      // detect possible mismatched property types.
      result &= propertiesRelatedTo(source, target, reportErrors, {} /*excludedProperties*/, true /*optionalsOnly*/,
                                    intersectionState);
    }
  }
  if (result != Ternary::False) {
    restoreErrorState(saveErrorState);
  }
  return result;
}

Ternary Relater::structuredTypeRelatedToWorker(Type* source, Type* target, bool reportErrors,
                                               IntersectionState intersectionState) {
  Ternary result = Ternary::False;
  bool varianceCheckFailed = false;
  ErrorChain* originalErrorChain = nullptr;
  RelaterErrorState saveErrorState = getErrorState();
  if (relation_ == &c_->identityRelation_) {
    // We've already checked that source.flags and target.flags are identical
    if (core::hasFlag(source->flags, TypeFlags::UnionOrIntersection)) {
      Ternary r = eachTypeRelatedToSomeType(source, target);
      if (r != Ternary::False) {
        r &= eachTypeRelatedToSomeType(target, source);
      }
      return r;
    }
    if (core::hasFlag(source->flags, TypeFlags::TemplateLiteral)) {
      auto* s = source->asTemplateLiteralType();
      auto* t = target->asTemplateLiteralType();
      if (s->texts.size() == t->texts.size() && std::equal(s->texts.begin(), s->texts.end(), t->texts.begin())) {
        Ternary r = Ternary::True;
        for (size_t i = 0; i < s->types.size(); ++i) {
          r &= isRelatedTo(s->types[i], t->types[i], RecursionFlags::Both, false /*reportErrors*/);
          if (r == Ternary::False) {
            return r;
          }
        }
        return r;
      }
    } else if (core::hasFlag(source->flags, TypeFlags::Index)) {
      return isRelatedTo(source->asIndexType()->target, target->asIndexType()->target, RecursionFlags::Both,
                         false /*reportErrors*/);
    } else if (core::hasFlag(source->flags, TypeFlags::IndexedAccess)) {
      result = isRelatedTo(source->asIndexedAccessType()->objectType, target->asIndexedAccessType()->objectType,
                           RecursionFlags::Both, false /*reportErrors*/);
      if (result != Ternary::False) {
        result &= isRelatedTo(source->asIndexedAccessType()->indexType, target->asIndexedAccessType()->indexType,
                              RecursionFlags::Both, false /*reportErrors*/);
        if (result != Ternary::False) {
          return result;
        }
      }
    } else if (core::hasFlag(source->flags, TypeFlags::Conditional)) {
      if (source->asConditionalType()->root->isDistributive == target->asConditionalType()->root->isDistributive) {
        Type* s = c_->getNonDistributedConditionalType(source);
        Type* t = c_->getNonDistributedConditionalType(target);
        result = isRelatedTo(s->asConditionalType()->checkType, t->asConditionalType()->checkType, RecursionFlags::Both,
                             false /*reportErrors*/);
        if (result != Ternary::False) {
          result &= isRelatedTo(s->asConditionalType()->extendsType, t->asConditionalType()->extendsType,
                                RecursionFlags::Both, false /*reportErrors*/);
          if (result != Ternary::False) {
            result &= isRelatedTo(c_->getTrueTypeFromConditionalType(s), c_->getTrueTypeFromConditionalType(t),
                                  RecursionFlags::Both, false /*reportErrors*/);
            if (result != Ternary::False) {
              result &= isRelatedTo(c_->getFalseTypeFromConditionalType(s), c_->getFalseTypeFromConditionalType(t),
                                    RecursionFlags::Both, false /*reportErrors*/);
              if (result != Ternary::False) {
                return result;
              }
            }
          }
        }
      }
    } else if (core::hasFlag(source->flags, TypeFlags::Substitution)) {
      result = isRelatedTo(source->asSubstitutionType()->baseType, target->asSubstitutionType()->baseType,
                           RecursionFlags::Both, false /*reportErrors*/);
      if (result != Ternary::False) {
        result &= isRelatedTo(source->asSubstitutionType()->constraint, target->asSubstitutionType()->constraint,
                              RecursionFlags::Both, false /*reportErrors*/);
        if (result != Ternary::False) {
          return result;
        }
      }
    } else if (core::hasFlag(source->flags, TypeFlags::StringMapping)) {
      if (source->symbol == target->symbol) {
        return isRelatedTo(source->asStringMappingType()->target, target->asStringMappingType()->target,
                           RecursionFlags::Both, false /*reportErrors*/);
      }
    }
    if (!core::hasFlag(source->flags, TypeFlags::Object)) {
      return Ternary::False;
    }
  } else if (core::hasFlag(source->flags, TypeFlags::UnionOrIntersection) ||
             core::hasFlag(target->flags, TypeFlags::UnionOrIntersection)) {
    result = unionOrIntersectionRelatedTo(source, target, reportErrors, intersectionState);
    if (result != Ternary::False) {
      return result;
    }
    // The ordered decomposition above doesn't handle all cases. Specifically, we also need to handle:
    // Source is instantiable (e.g. source has union or intersection constraint).
    // Source is an object, target is a union (e.g. { a, b: boolean } <=> { a, b: true } | { a, b: false }).
    // Source is an intersection, target is an object (e.g. { a } & { b } <=> { a, b }).
    // Source is an intersection, target is a union (e.g. { a } & { b: boolean } <=> { a, b: true } | { a, b: false }).
    // Source is an intersection, target instantiable (e.g. string & { tag } <=> T["a"] constrained to string & { tag
    // }).
    if (!(core::hasFlag(source->flags, TypeFlags::Instantiable) ||
          (core::hasFlag(source->flags, TypeFlags::Object) && core::hasFlag(target->flags, TypeFlags::Union)) ||
          (core::hasFlag(source->flags, TypeFlags::Intersection) &&
           core::hasFlag(target->flags, TypeFlags::Object | TypeFlags::Union | TypeFlags::Instantiable)))) {
      return Ternary::False;
    }
  }
  // We limit alias variance probing to only object and conditional types since their alias behavior
  // is more predictable than other, interned types, which may or may not have an alias depending on
  // the order in which things were checked.
  if (core::hasFlag(source->flags, TypeFlags::Object | TypeFlags::Conditional) && source->alias != nullptr &&
      !source->alias->typeArguments.empty() && target->alias != nullptr &&
      source->alias->symbol == target->alias->symbol && !(c_->isMarkerType(source) || c_->isMarkerType(target))) {
    const VarianceLinks& measured = c_->getAliasVariances(source->alias->symbol);
    if (measured.variances.empty()) {
      return Ternary::Unknown;
    }
    std::span<Type* const> params = c_->cachedTypeAliasParameters(source->alias->symbol);
    int32_t minParams = c_->getMinTypeArgumentCount(params);
    bool nodeIsInJsFile = ast::isInJSFile(source->alias->symbol->valueDeclaration());
    std::vector<Type*> sourceTypes =
        c_->fillMissingTypeArguments(source->alias->typeArguments, params, minParams, nodeIsInJsFile);
    std::vector<Type*> targetTypes =
        c_->fillMissingTypeArguments(target->alias->typeArguments, params, minParams, nodeIsInJsFile);
    auto [varianceResult, ok] = relateVariances(sourceTypes, targetTypes, measured, reportErrors, intersectionState,
                                                saveErrorState, varianceCheckFailed, originalErrorChain);
    if (ok) {
      return varianceResult;
    }
  }
  // For a generic type T and a type U that is assignable to T, [...U] is assignable to T, U is assignable to readonly
  // [...T], and U is assignable to [...T] when U is constrained to a mutable array or tuple type.
  if (isSingleElementGenericTupleType(source) && !source->target()->asTupleType()->readonly) {
    result = isRelatedTo(c_->getTypeArguments(source)[0], target, RecursionFlags::Source, false /*reportErrors*/);
    if (result != Ternary::False) {
      return result;
    }
  }
  if (isSingleElementGenericTupleType(target) &&
      (target->target()->asTupleType()->readonly || c_->isMutableArrayOrTuple(c_->getBaseConstraintOrType(source)))) {
    result = isRelatedTo(source, c_->getTypeArguments(target)[0], RecursionFlags::Target, false /*reportErrors*/);
    if (result != Ternary::False) {
      return result;
    }
  }
  if (core::hasFlag(target->flags, TypeFlags::TypeParameter)) {
    // A source type { [P in Q]: X } is related to a target type T if keyof T is related to Q and X is related to T[Q].
    if (core::hasFlag(source->objectFlags, ObjectFlags::Mapped) &&
        source->asMappedType()->declaration->asMappedTypeNode()->nameType == nullptr &&
        isRelatedTo(c_->getIndexType(target), c_->getConstraintTypeFromMappedType(source), RecursionFlags::Both,
                    false) != Ternary::False) {
      if (!core::hasFlag(getMappedTypeModifiers(source), MappedTypeModifiers::IncludeOptional)) {
        Type* templateType = c_->getTemplateTypeFromMappedType(source);
        Type* indexedAccessType = c_->getIndexedAccessType(target, c_->getTypeParameterFromMappedType(source));
        result = isRelatedTo(templateType, indexedAccessType, RecursionFlags::Both, reportErrors);
        if (result != Ternary::False) {
          return result;
        }
      }
    }
    if (relation_ == &c_->comparableRelation_ && core::hasFlag(source->flags, TypeFlags::TypeParameter)) {
      // This is a carve-out in comparability to essentially forbid comparing a type parameter with another type
      // parameter unless one extends the other. (Remember: comparability is mostly bidirectional!)
      if (Type* constraint = c_->getConstraintOfTypeParameter(source);
          constraint != nullptr &&
          someType(constraint, [](Type* t) { return core::hasFlag(t->flags, TypeFlags::TypeParameter); })) {
        return isRelatedTo(constraint, target, RecursionFlags::Source, false /*reportErrors*/);
      }
      return Ternary::False;
    }
  } else if (core::hasFlag(target->flags, TypeFlags::IndexedAccess)) {
    if (core::hasFlag(source->flags, TypeFlags::IndexedAccess)) {
      // Relate components directly before falling back to constraint relationships
      // A type S[K] is related to a type T[J] if S is related to T and K is related to J.
      result = isRelatedTo(source->asIndexedAccessType()->objectType, target->asIndexedAccessType()->objectType,
                           RecursionFlags::Both, reportErrors);
      if (result != Ternary::False) {
        result &= isRelatedTo(source->asIndexedAccessType()->indexType, target->asIndexedAccessType()->indexType,
                              RecursionFlags::Both, reportErrors);
      }
      if (result != Ternary::False) {
        return result;
      }
      if (reportErrors) {
        originalErrorChain = errorChain_;
      }
    }
    // A type S is related to a type T[K] if S is related to C, where C is the base
    // constraint of T[K] for writing.
    if (relation_ == &c_->assignableRelation_ || relation_ == &c_->comparableRelation_) {
      Type* objectType = target->asIndexedAccessType()->objectType;
      Type* indexType = target->asIndexedAccessType()->indexType;
      Type* baseObjectType = c_->getBaseConstraintOrType(objectType);
      Type* baseIndexType = c_->getBaseConstraintOrType(indexType);
      if (!c_->isGenericObjectType(baseObjectType) && !c_->isGenericIndexType(baseIndexType)) {
        AccessFlags accessFlags =
            AccessFlags::Writing | (baseObjectType != objectType ? AccessFlags::NoIndexSignatures : AccessFlags::None);
        if (Type* constraint =
                c_->getIndexedAccessTypeOrUndefined(baseObjectType, baseIndexType, accessFlags, nullptr, nullptr);
            constraint != nullptr) {
          if (reportErrors && originalErrorChain != nullptr) {
            // create a new chain for the constraint error
            restoreErrorState(saveErrorState);
          }
          result = isRelatedToEx(source, constraint, RecursionFlags::Target, reportErrors, nullptr /*headMessage*/,
                                 intersectionState);
          if (result != Ternary::False) {
            return result;
          }
          // prefer the shorter chain of the constraint comparison chain, and the direct comparison chain
          if (reportErrors && originalErrorChain != nullptr && errorChain_ != nullptr) {
            if (chainDepth(originalErrorChain) <= chainDepth(errorChain_)) {
              errorChain_ = originalErrorChain;
            }
          }
        }
      }
    }
    if (reportErrors) {
      originalErrorChain = nullptr;
    }
  } else if (core::hasFlag(target->flags, TypeFlags::Index)) {
    Type* targetType = target->asIndexType()->target;
    // A keyof S is related to a keyof T if T is related to S.
    if (core::hasFlag(source->flags, TypeFlags::Index)) {
      result = isRelatedTo(targetType, source->asIndexType()->target, RecursionFlags::Both, false /*reportErrors*/);
      if (result != Ternary::False) {
        return result;
      }
    }
    if (isTupleType(targetType)) {
      // An index type can have a tuple type target when the tuple type contains variadic elements.
      // Check if the source is related to the known keys of the tuple type.
      result = isRelatedTo(source, c_->getKnownKeysOfTupleType(targetType), RecursionFlags::Target, reportErrors);
      if (result != Ternary::False) {
        return result;
      }
    } else {
      // A type S is assignable to keyof T if S is assignable to keyof C, where C is the
      // simplified form of T or, if T doesn't simplify, the constraint of T.
      if (Type* constraint = c_->getSimplifiedTypeOrConstraint(targetType); constraint != nullptr) {
        // We require Ternary.True here such that circular constraints don't cause
        // false positives. For example, given 'T extends { [K in keyof T]: string }',
        // 'keyof T' has itself as its constraint and produces a Ternary.Maybe when
        // related to other types.
        if (isRelatedTo(
                source,
                c_->getIndexTypeEx(constraint, target->asIndexType()->indexFlags | IndexFlags::NoReducibleCheck),
                RecursionFlags::Target, reportErrors) == Ternary::True) {
          return Ternary::True;
        }
      } else if (c_->isGenericMappedType(targetType)) {
        // generic mapped types that don't simplify or have a constraint still have a very simple set of keys we can
        // compare against - their nameType or constraintType. In many ways, this comparison is a deferred version of
        // what `getIndexTypeForMappedType` does to actually resolve the keys for _non_-generic types
        Type* nameType = c_->getNameTypeFromMappedType(targetType);
        Type* constraintType = c_->getConstraintTypeFromMappedType(targetType);
        Type* targetKeys = nullptr;
        if (nameType != nullptr && c_->isMappedTypeWithKeyofConstraintDeclaration(targetType)) {
          // we need to get the apparent mappings and union them with the generic mappings, since some properties may
          // be missing from the `constraintType` which will otherwise be mapped in the object
          Type* mappedKeys = c_->getApparentMappedTypeKeys(nameType, targetType);
          // We still need to include the non-apparent (and thus still generic) keys in the target side of the
          // comparison (in case they're in the source side)
          Type* keys[] = {mappedKeys, nameType};
          targetKeys = c_->getUnionType(keys);
        } else if (nameType != nullptr) {
          targetKeys = nameType;
        } else {
          targetKeys = constraintType;
        }
        if (isRelatedTo(source, targetKeys, RecursionFlags::Target, reportErrors) == Ternary::True) {
          return Ternary::True;
        }
      }
    }
  } else if (core::hasFlag(target->flags, TypeFlags::Conditional)) {
    // If we reach 10 levels of nesting for the same conditional type, assume it is an infinitely expanding recursive
    // conditional type and bail out with a Ternary.Maybe result.
    if (c_->isDeeplyNestedType(target, targetStack_, 10)) {
      return Ternary::Maybe;
    }
    ConditionalType* c = target->asConditionalType();
    // We check for a relationship to a conditional type target only when the conditional type has no
    // 'infer' positions, is not distributive or is distributive but doesn't reference the check type
    // parameter in either of the result types, and the source isn't an instantiation of the same
    // conditional type (as happens when computing variance).
    if (c->root->inferTypeParameters.empty() && !c_->isDistributionDependent(c->root) &&
        !(core::hasFlag(source->flags, TypeFlags::Conditional) && source->asConditionalType()->root == c->root)) {
      // Check if the conditional is always true or always false but still deferred for distribution purposes.
      bool skipTrue = !c_->isTypeAssignableTo(c_->getPermissiveInstantiation(c->checkType),
                                              c_->getPermissiveInstantiation(c->extendsType));
      bool skipFalse = !skipTrue && c_->isTypeAssignableTo(c_->getRestrictiveInstantiation(c->checkType),
                                                           c_->getRestrictiveInstantiation(c->extendsType));
      if (skipTrue) {
        result = Ternary::True;
      } else {
        result = isRelatedToEx(source, c_->getTrueTypeFromConditionalType(target), RecursionFlags::Target,
                               false /*reportErrors*/, nullptr /*headMessage*/, intersectionState);
      }
      if (result != Ternary::False) {
        if (skipFalse) {
          result &= Ternary::True;
        } else {
          result &= isRelatedToEx(source, c_->getFalseTypeFromConditionalType(target), RecursionFlags::Target,
                                  false /*reportErrors*/, nullptr /*headMessage*/, intersectionState);
        }
        if (result != Ternary::False) {
          return result;
        }
      }
    }
  } else if (core::hasFlag(target->flags, TypeFlags::TemplateLiteral)) {
    if (core::hasFlag(source->flags, TypeFlags::TemplateLiteral)) {
      if (relation_ == &c_->comparableRelation_) {
        if (c_->templateLiteralTypesDefinitelyUnrelated(source->asTemplateLiteralType(),
                                                        target->asTemplateLiteralType())) {
          return Ternary::False;
        }
        return Ternary::True;
      }
      // Report unreliable variance for type variables referenced in template literal type placeholders.
      // For example, `foo-${number}` is related to `foo-${string}` even though number isn't related to string.
      c_->instantiateType(source, c_->reportUnreliableMapper_);
    }
    if (c_->isTypeMatchedByTemplateLiteralType(
            source, target->asTemplateLiteralType(),
            [this](Type* s, Type* t, bool report) { return isRelatedToWorker(s, t, report); })) {
      return Ternary::True;
    }
  } else if (core::hasFlag(target->flags, TypeFlags::StringMapping)) {
    if (!core::hasFlag(source->flags, TypeFlags::StringMapping)) {
      if (c_->isMemberOfStringMapping(source, target)) {
        return Ternary::True;
      }
    }
  } else if (c_->isGenericMappedType(target) && relation_ != &c_->identityRelation_) {
    // Check if source type `S` is related to target type `{ [P in Q]: T }` or `{ [P in Q as R]: T}`.
    bool keysRemapped = target->asMappedType()->declaration->asMappedTypeNode()->nameType != nullptr;
    Type* templateType = c_->getTemplateTypeFromMappedType(target);
    MappedTypeModifiers modifiers = getMappedTypeModifiers(target);
    if (!core::hasFlag(modifiers, MappedTypeModifiers::ExcludeOptional)) {
      // If the mapped type has shape `{ [P in Q]: T[P] }`,
      // source `S` is related to target if `T` = `S`, i.e. `S` is related to `{ [P in Q]: S[P] }`.
      if (!keysRemapped && core::hasFlag(templateType->flags, TypeFlags::IndexedAccess) &&
          templateType->asIndexedAccessType()->objectType == source &&
          templateType->asIndexedAccessType()->indexType == c_->getTypeParameterFromMappedType(target)) {
        return Ternary::True;
      }
      if (!c_->isGenericMappedType(source)) {
        // If target has shape `{ [P in Q as R]: T}`, then its keys have type `R`.
        // If target has shape `{ [P in Q]: T }`, then its keys have type `Q`.
        Type* targetKeys =
            keysRemapped ? c_->getNameTypeFromMappedType(target) : c_->getConstraintTypeFromMappedType(target);
        // Type of the keys of source type `S`, i.e. `keyof S`.
        Type* sourceKeys = c_->getIndexTypeEx(source, IndexFlags::NoIndexSignatures);
        bool includeOptional = core::hasFlag(modifiers, MappedTypeModifiers::IncludeOptional);
        Type* filteredByApplicability = nullptr;
        if (includeOptional) {
          filteredByApplicability = c_->intersectTypes(targetKeys, sourceKeys);
        }
        // A source type `S` is related to a target type `{ [P in Q]: T }` if `Q` is related to `keyof S` and `S[Q]` is
        // related to `T`. A source type `S` is related to a target type `{ [P in Q as R]: T }` if `R` is related to
        // `keyof S` and `S[R]` is related to `T. A source type `S` is related to a target type `{ [P in Q]?: T }` if
        // some constituent `Q'` of `Q` is related to `keyof S` and `S[Q']` is related to `T`. A source type `S` is
        // related to a target type `{ [P in Q as R]?: T }` if some constituent `R'` of `R` is related to `keyof S` and
        // `S[R']` is related to `T`.
        if ((includeOptional && !core::hasFlag(filteredByApplicability->flags, TypeFlags::Never)) ||
            (!includeOptional && isRelatedTo(targetKeys, sourceKeys, RecursionFlags::Both, false) != Ternary::False)) {
          Type* typeParameter = c_->getTypeParameterFromMappedType(target);
          // Fastpath: When the template type has the form `Obj[P]` where `P` is the mapped type parameter, directly
          // compare source `S` with `Obj` to avoid creating the (potentially very large) number of new intermediate
          // types made by manufacturing `S[P]`.
          Type* nonNullComponent = c_->extractTypesOfKind(templateType, ~TypeFlags::Nullable);
          if (!keysRemapped && core::hasFlag(nonNullComponent->flags, TypeFlags::IndexedAccess) &&
              nonNullComponent->asIndexedAccessType()->indexType == typeParameter) {
            result = isRelatedTo(source, nonNullComponent->asIndexedAccessType()->objectType, RecursionFlags::Target,
                                 reportErrors);
            if (result != Ternary::False) {
              return result;
            }
          } else {
            // We need to compare the type of a property on the source type `S` to the type of the same property on
            // the target type, so we need to construct an indexing type representing a property, and then use
            // indexing type to index the source type for comparison.
            Type* indexingType = typeParameter;
            if (keysRemapped) {
              indexingType = filteredByApplicability != nullptr ? filteredByApplicability : targetKeys;
            } else if (filteredByApplicability != nullptr) {
              Type* types[] = {filteredByApplicability, typeParameter};
              indexingType = c_->getIntersectionType(types);
            }
            Type* indexedAccessType = c_->getIndexedAccessType(source, indexingType);
            // Compare `S[indexingType]` to `T`, where `T` is the type of a property of the target type.
            result = isRelatedTo(indexedAccessType, templateType, RecursionFlags::Both, reportErrors);
            if (result != Ternary::False) {
              return result;
            }
          }
        }
        originalErrorChain = errorChain_;
        restoreErrorState(saveErrorState);
      }
    }
  }
  if (core::hasFlag(source->flags, TypeFlags::TypeVariable)) {
    // IndexedAccess comparisons are handled above in the `target.flags&TypeFlagsIndexedAccess` branch
    if (!core::hasFlag(source->flags, TypeFlags::IndexedAccess) ||
        !core::hasFlag(target->flags, TypeFlags::IndexedAccess)) {
      Type* constraint = c_->getConstraintOfType(source);
      if (constraint == nullptr) {
        constraint = c_->unknownType_;
      }
      // hi-speed no-this-instantiation check (less accurate, but avoids costly `this`-instantiation when the
      // constraint will suffice), see #28231 for report on why this is needed
      result = isRelatedToEx(constraint, target, RecursionFlags::Source, false /*reportErrors*/,
                             nullptr /*headMessage*/, intersectionState);
      if (result != Ternary::False) {
        return result;
      }
      Type* constraintWithThis = c_->getTypeWithThisArgument(constraint, source, false /*needApparentType*/);
      result = isRelatedToEx(constraintWithThis, target, RecursionFlags::Source,
                             reportErrors && constraint != c_->unknownType_ &&
                                 !core::hasFlag(target->flags & source->flags, TypeFlags::TypeParameter),
                             nullptr /*headMessage*/, intersectionState);
      if (result != Ternary::False) {
        return result;
      }
      if (c_->isMappedTypeGenericIndexedAccess(source)) {
        // For an indexed access type { [P in K]: E}[X], above we have already explored an instantiation of E with X
        // substituted for P. We also want to explore type { [P in K]: E }[C], where C is the constraint of X.
        if (Type* indexConstraint = c_->getConstraintOfType(source->asIndexedAccessType()->indexType);
            indexConstraint != nullptr) {
          result = isRelatedTo(c_->getIndexedAccessType(source->asIndexedAccessType()->objectType, indexConstraint),
                               target, RecursionFlags::Source, reportErrors);
          if (result != Ternary::False) {
            return result;
          }
        }
      }
    }
  } else if (core::hasFlag(source->flags, TypeFlags::Index)) {
    bool isDeferredMappedIndex =
        c_->shouldDeferIndexType(source->asIndexType()->target, source->asIndexType()->indexFlags) &&
        core::hasFlag(source->asIndexType()->target->objectFlags, ObjectFlags::Mapped);
    result = isRelatedTo(c_->stringNumberSymbolType_, target, RecursionFlags::Source,
                         reportErrors && !isDeferredMappedIndex);
    if (result != Ternary::False) {
      return result;
    }
    if (isDeferredMappedIndex) {
      Type* mappedType = source->asIndexType()->target;
      Type* nameType = c_->getNameTypeFromMappedType(mappedType);
      // Unlike on the target side, on the source side we do *not* include the generic part of the `nameType`, since
      // that comes from a (potentially anonymous) mapped type local type parameter, so that'd never assign outside
      // the mapped type body, but we still want to allow assignments of index types of identical (or similar enough)
      // mapped types.
      Type* sourceMappedKeys = nullptr;
      if (nameType != nullptr && c_->isMappedTypeWithKeyofConstraintDeclaration(mappedType)) {
        sourceMappedKeys = c_->getApparentMappedTypeKeys(nameType, mappedType);
      } else if (nameType != nullptr) {
        sourceMappedKeys = nameType;
      } else {
        sourceMappedKeys = c_->getConstraintTypeFromMappedType(mappedType);
      }
      result = isRelatedTo(sourceMappedKeys, target, RecursionFlags::Source, reportErrors);
      if (result != Ternary::False) {
        return result;
      }
    }
  } else if (core::hasFlag(source->flags, TypeFlags::Conditional)) {
    // If we reach 10 levels of nesting for the same conditional type, assume it is an infinitely expanding recursive
    // conditional type and bail out with a Ternary.Maybe result.
    if (c_->isDeeplyNestedType(source, sourceStack_, 10)) {
      return Ternary::Maybe;
    }
    if (core::hasFlag(target->flags, TypeFlags::Conditional)) {
      // The constituent types of an uninstantiated distributive conditional type reference the distributed
      // form of the check type parameter. Normalize both sides to their non-distributed form such that the
      // comparison doesn't depend on whether either side has been instantiated.
      Type* s = c_->getNonDistributedConditionalType(source);
      Type* t = c_->getNonDistributedConditionalType(target);
      // Two conditional types 'T1 extends U1 ? X1 : Y1' and 'T2 extends U2 ? X2 : Y2' are related if
      // one of T1 and T2 is related to the other, U1 and U2 are identical types, X1 is related to X2,
      // and Y1 is related to Y2.
      std::span<Type* const> sourceParams = s->asConditionalType()->root->inferTypeParameters;
      Type* sourceExtends = s->asConditionalType()->extendsType;
      TypeMapper* mapper = nullptr;
      ScopedInferenceContext scope(*c_);
      if (!sourceParams.empty()) {
        // If the source has infer type parameters, we instantiate them in the context of the target
        InferenceContext* ctx =
            c_->newInferenceContext(sourceParams, nullptr /*signature*/, InferenceFlags::None,
                                    [this](Type* a, Type* b, bool report) { return isRelatedToWorker(a, b, report); });
        scope.reset(ctx);
        c_->inferTypes(ctx->inferences, t->asConditionalType()->extendsType, sourceExtends,
                       InferencePriorityNoConstraints | InferencePriorityAlwaysStrict, false);
        sourceExtends = c_->instantiateType(sourceExtends, ctx->mapper);
        mapper = ctx->mapper;
      }
      if (c_->isTypeIdenticalTo(sourceExtends, t->asConditionalType()->extendsType) &&
          (isRelatedTo(s->asConditionalType()->checkType, t->asConditionalType()->checkType, RecursionFlags::Both,
                       false) != Ternary::False ||
           isRelatedTo(t->asConditionalType()->checkType, s->asConditionalType()->checkType, RecursionFlags::Both,
                       false) != Ternary::False)) {
        result = isRelatedTo(c_->instantiateType(c_->getTrueTypeFromConditionalType(s), mapper),
                             c_->getTrueTypeFromConditionalType(t), RecursionFlags::Both, reportErrors);
        if (result != Ternary::False) {
          result &= isRelatedTo(c_->getFalseTypeFromConditionalType(s), c_->getFalseTypeFromConditionalType(t),
                                RecursionFlags::Both, reportErrors);
        }
        if (result != Ternary::False) {
          return result;
        }
      }
    }
    // conditionals can be related to one another via normal constraint, as, eg, `A extends B ? O : never` should be
    // assignable to `O` when `O` is a conditional (`never` is trivially assignable to `O`, as is `O`!).
    if (Type* defaultConstraint = c_->getDefaultConstraintOfConditionalType(source); defaultConstraint != nullptr) {
      result = isRelatedTo(defaultConstraint, target, RecursionFlags::Source, reportErrors);
      if (result != Ternary::False) {
        return result;
      }
    }
    // conditionals aren't related to one another via distributive constraint as it is much too inaccurate and allows
    // way more assignments than are desirable (since it maps the source check type to its constraint, it loses
    // information).
    if (!core::hasFlag(target->flags, TypeFlags::Conditional) && c_->hasNonCircularBaseConstraint(source)) {
      if (Type* distributiveConstraint = c_->getConstraintOfDistributiveConditionalType(source);
          distributiveConstraint != nullptr) {
        restoreErrorState(saveErrorState);
        result = isRelatedTo(distributiveConstraint, target, RecursionFlags::Source, reportErrors);
        if (result != Ternary::False) {
          return result;
        }
      }
    }
  } else if (core::hasFlag(source->flags, TypeFlags::TemplateLiteral) &&
             !core::hasFlag(target->flags, TypeFlags::Object)) {
    if (!core::hasFlag(target->flags, TypeFlags::TemplateLiteral)) {
      Type* constraint = c_->getBaseConstraintOfType(source);
      if (constraint != nullptr && constraint != source) {
        result = isRelatedTo(constraint, target, RecursionFlags::Source, reportErrors);
        if (result != Ternary::False) {
          return result;
        }
      }
    }
  } else if (core::hasFlag(source->flags, TypeFlags::StringMapping)) {
    if (core::hasFlag(target->flags, TypeFlags::StringMapping)) {
      if (source->symbol != target->symbol) {
        return Ternary::False;
      }
      result = isRelatedTo(source->asStringMappingType()->target, target->asStringMappingType()->target,
                           RecursionFlags::Both, reportErrors);
      if (result != Ternary::False) {
        return result;
      }
    } else {
      Type* constraint = c_->getBaseConstraintOfType(source);
      if (constraint != nullptr) {
        result = isRelatedTo(constraint, target, RecursionFlags::Source, reportErrors);
        if (result != Ternary::False) {
          return result;
        }
      }
    }
  } else {
    // An empty object type is related to any mapped type that includes a '?' modifier.
    if (relation_ != &c_->subtypeRelation_ && relation_ != &c_->strictSubtypeRelation_ && isPartialMappedType(target) &&
        c_->isEmptyObjectType(source)) {
      return Ternary::True;
    }
    if (c_->isGenericMappedType(target)) {
      if (c_->isGenericMappedType(source)) {
        result = mappedTypeRelatedTo(source, target, reportErrors);
        if (result != Ternary::False) {
          return result;
        }
      }
      return Ternary::False;
    }
    bool sourceIsPrimitive = core::hasFlag(source->flags, TypeFlags::Primitive);
    if (relation_ != &c_->identityRelation_) {
      source = c_->getApparentType(source);
    } else if (c_->isGenericMappedType(source)) {
      return Ternary::False;
    }
    if (core::hasFlag(source->objectFlags, ObjectFlags::Reference) &&
        core::hasFlag(target->objectFlags, ObjectFlags::Reference) && source->target() == target->target() &&
        !isTupleType(source) && !c_->isMarkerType(source) && !c_->isMarkerType(target)) {
      // When strictNullChecks is disabled, the element type of the empty array literal is undefinedWideningType,
      // and an empty array literal wouldn't be assignable to a `never[]` without this check.
      if (c_->isEmptyArrayLiteralType(source)) {
        return Ternary::True;
      }
      // We have type references to the same generic type, and the type references are not marker
      // type references (which are intended by be compared structurally). Obtain the variance
      // information for the type parameters and relate the type arguments accordingly.
      const VarianceLinks& measured = c_->getVariances(source->target());
      // We return Ternary.Maybe for a recursive invocation of getVariances (signaled by emptyArray). This
      // effectively means we measure variance only from type parameter occurrences that aren't nested in
      // recursive instantiations of the generic type.
      if (measured.variances.empty()) {
        return Ternary::Unknown;
      }
      auto [varianceResult, ok] =
          relateVariances(c_->getTypeArguments(source), c_->getTypeArguments(target), measured, reportErrors,
                          intersectionState, saveErrorState, varianceCheckFailed, originalErrorChain);
      if (ok) {
        return varianceResult;
      }
    } else if (c_->isArrayType(target) && ((c_->isReadonlyArrayType(target) &&
                                            everyType(source, [this](Type* t) { return c_->isArrayOrTupleType(t); })) ||
                                           everyType(source, [](Type* t) { return isMutableTupleType(t); }))) {
      if (relation_ != &c_->identityRelation_) {
        return isRelatedTo(c_->getIndexTypeOfTypeEx(source, c_->numberType_, c_->anyType_),
                           c_->getIndexTypeOfTypeEx(target, c_->numberType_, c_->anyType_), RecursionFlags::Both,
                           reportErrors);
      }
      // By flags alone, we know that the `target` is a readonly array while the source is a normal array or tuple
      // or `target` is an array and source is a tuple - in both cases the types cannot be identical, by construction
      return Ternary::False;
    } else if (isGenericTupleType(source) && isTupleType(target) && !isGenericTupleType(target)) {
      if (Type* constraint = c_->getBaseConstraintOrType(source); constraint != source) {
        return isRelatedTo(constraint, target, RecursionFlags::Source, reportErrors);
      }
    } else if ((relation_ == &c_->subtypeRelation_ || relation_ == &c_->strictSubtypeRelation_) &&
               c_->isEmptyObjectType(target) && core::hasFlag(target->objectFlags, ObjectFlags::FreshLiteral) &&
               !c_->isEmptyObjectType(source)) {
      return Ternary::False;
    }
    // Even if relationship doesn't hold for unions, intersections, or generic type references,
    // it may hold in a structural comparison.
    // In a check of the form X = A & B, we will have previously checked if A relates to X or B relates
    // to X. Failing both of those we want to check if the aggregation of A and B's members structurally
    // relates to X. Thus, we include intersection types on the source side here.
    if (core::hasFlag(source->flags, TypeFlags::Object | TypeFlags::Intersection) &&
        core::hasFlag(target->flags, TypeFlags::Object)) {
      // Report structural errors only if we haven't reported any errors yet
      bool reportStructuralErrors = reportErrors && errorChain_ == saveErrorState.errorChain && !sourceIsPrimitive;
      result = propertiesRelatedTo(source, target, reportStructuralErrors, {} /*excludedProperties*/,
                                   false /*optionalsOnly*/, intersectionState);
      if (result != Ternary::False) {
        result &= signaturesRelatedTo(source, target, SignatureKind::Call, reportStructuralErrors, intersectionState);
        if (result != Ternary::False) {
          result &=
              signaturesRelatedTo(source, target, SignatureKind::Construct, reportStructuralErrors, intersectionState);
          if (result != Ternary::False) {
            result &=
                indexSignaturesRelatedTo(source, target, sourceIsPrimitive, reportStructuralErrors, intersectionState);
          }
        }
      }
      if (result != Ternary::False) {
        if (!varianceCheckFailed) {
          return result;
        }
        if (originalErrorChain != nullptr) {
          errorChain_ = originalErrorChain;
        } else if (errorChain_ == nullptr) {
          errorChain_ = saveErrorState.errorChain;
        }
        // Use variance error (there is no structural one) and return false
      }
    }
    // If S is an object type and T is a discriminated union, S may be related to T if
    // there exists a constituent of T for every combination of the discriminants of S
    // with respect to T. We do not report errors here, as we will use the existing
    // error result from checking each constituent of the union.
    if (core::hasFlag(source->flags, TypeFlags::Object | TypeFlags::Intersection) &&
        core::hasFlag(target->flags, TypeFlags::Union)) {
      Type* objectOnlyTarget =
          c_->extractTypesOfKind(target, TypeFlags::Object | TypeFlags::Intersection | TypeFlags::Substitution);
      if (core::hasFlag(objectOnlyTarget->flags, TypeFlags::Union)) {
        Ternary discriminatedResult = typeRelatedToDiscriminatedType(source, objectOnlyTarget);
        if (discriminatedResult != Ternary::False) {
          return discriminatedResult;
        }
      }
    }
  }
  return Ternary::False;
}

bool Relater::isSourceIntersectionNeedingExtraCheck(Type* source, Type* target) {
  return core::hasFlag(source->flags, TypeFlags::Intersection) &&
         core::hasFlag(c_->getApparentType(source)->flags, TypeFlags::StructuredType) &&
         !std::ranges::any_of(source->types(), [target](Type* t) {
           return t == target || core::hasFlag(t->objectFlags, ObjectFlags::NonInferrableType);
         });
}

std::pair<Ternary, bool> Relater::relateVariances(std::span<Type* const> sourceTypeArguments,
                                                  std::span<Type* const> targetTypeArguments,
                                                  const VarianceLinks& links, bool reportErrors,
                                                  IntersectionState intersectionState, RelaterErrorState saveErrorState,
                                                  bool& varianceCheckFailed, ErrorChain*& originalErrorChain) {
  std::span<VarianceFlags const> variances = links.variances;
  if (Ternary result =
          typeArgumentsRelatedTo(sourceTypeArguments, targetTypeArguments, variances, reportErrors, intersectionState);
      result != Ternary::False) {
    return {result, true};
  }
  // Even when tasks agree on the recursive symbol, earlier comparisons of its markers can
  // change the variance of an enclosing type and which property the diagnostic names.
  if (reportErrors && links.recursive) {
    ++c_->orderSensitiveComparisons_;
  }
  if (std::ranges::any_of(variances,
                          [](VarianceFlags v) { return core::hasFlag(v, VarianceFlags::AllowsStructuralFallback); })) {
    // If some type parameter was `Unmeasurable` or `Unreliable`, and we couldn't pass by assuming it was identical,
    // then we have to allow a structural fallback check
    // We elide the variance-based error elaborations, since those might not be too helpful, since we'll potentially
    // be assuming identity of the type parameter.
    originalErrorChain = nullptr;
    restoreErrorState(saveErrorState);
    return {Ternary::False, false};
  }
  bool allowStructuralFallback = c_->hasCovariantVoidArgument(targetTypeArguments, variances);
  varianceCheckFailed = !allowStructuralFallback;
  // The type arguments did not relate appropriately, but it may be because we have no variance
  // information (in which case typeArgumentsRelatedTo defaulted to covariance for all type
  // arguments). It might also be the case that the target type has a 'void' type argument for
  // a covariant type parameter that is only used in return positions within the generic type
  // (in which case any type argument is permitted on the source side). In those cases we proceed
  // with a structural comparison. Otherwise, we know for certain the instantiations aren't
  // related and we can return here.
  if (!variances.empty() && !allowStructuralFallback) {
    // In some cases generic types that are covariant in regular type checking mode become
    // invariant in --strictFunctionTypes mode because one or more type parameters are used in
    // both co- and contravariant positions. In order to make it easier to diagnose *why* such
    // types are invariant, if any of the type parameters are invariant we reset the reported
    // errors and instead force a structural comparison (which will include elaborations that
    // reveal the reason).
    // We can switch on `reportErrors` here, since varianceCheckFailed guarantees we return `False`,
    // we can return `False` early here to skip calculating the structural error message we don't need.
    if (varianceCheckFailed && !(reportErrors && std::ranges::any_of(variances, [](VarianceFlags v) {
                                   return (v & VarianceFlags::VarianceMask) == VarianceFlags::Invariant;
                                 }))) {
      return {Ternary::False, true};
    }
    // We remember the original error information so we can restore it in case the structural
    // comparison unexpectedly succeeds. This can happen when the structural comparison result
    // is a Ternary.Maybe for example caused by the recursion depth limiter.
    originalErrorChain = errorChain_;
    restoreErrorState(saveErrorState);
  }
  return {Ternary::False, false};
}

Ternary Relater::typeArgumentsRelatedTo(std::span<Type* const> sources, std::span<Type* const> targets,
                                        std::span<VarianceFlags const> variances, bool reportErrors,
                                        IntersectionState intersectionState) {
  if (sources.size() != targets.size() && relation_ == &c_->identityRelation_) {
    return Ternary::False;
  }
  size_t length = std::min(sources.size(), targets.size());
  Ternary result = Ternary::True;
  for (size_t i = 0; i < length; ++i) {
    // When variance information isn't available we default to covariance. This happens
    // in the process of computing variance information for recursive types and when
    // comparing 'this' type arguments.
    VarianceFlags varianceFlags = i < variances.size() ? variances[i] : VarianceFlags::Covariant;
    VarianceFlags variance = varianceFlags & VarianceFlags::VarianceMask;
    // We ignore arguments for independent type parameters (because they're never witnessed).
    if (variance != VarianceFlags::Independent) {
      Type* s = sources[i];
      Type* t = targets[i];
      Ternary related = Ternary::True;
      if (core::hasFlag(varianceFlags, VarianceFlags::Unmeasurable)) {
        // Even an `Unmeasurable` variance works out without a structural check if the source and target are
        // _identical_. We can't simply assume invariance, because `Unmeasurable` marks nonlinear relations, for
        // example, a relation tainted by the `-?` modifier in a mapped type (where, no matter how the inputs are
        // related, the outputs still might not be)
        if (relation_ == &c_->identityRelation_) {
          related = isRelatedTo(s, t, RecursionFlags::Both, false /*reportErrors*/);
        } else {
          related = c_->compareTypesIdentical(s, t);
        }
      } else {
        // Propagate unreliable variance flag in variance computations
        if (!c_->varianceStack_.empty() && core::hasFlag(varianceFlags, VarianceFlags::Unreliable)) {
          c_->instantiateType(s, c_->reportUnreliableMapper_);
        }
        if (variance == VarianceFlags::Covariant) {
          related = isRelatedToEx(s, t, RecursionFlags::Both, reportErrors, nullptr /*headMessage*/, intersectionState);
        } else if (variance == VarianceFlags::Contravariant) {
          related = isRelatedToEx(t, s, RecursionFlags::Both, reportErrors, nullptr /*headMessage*/, intersectionState);
        } else if (variance == VarianceFlags::Bivariant) {
          // In the bivariant case we first compare contravariantly without reporting
          // errors. Then, if that doesn't succeed, we compare covariantly with error
          // reporting. Thus, error elaboration will be based on the covariant check,
          // which is generally easier to reason about.
          related = isRelatedTo(t, s, RecursionFlags::Both, false /*reportErrors*/);
          if (related == Ternary::False) {
            related =
                isRelatedToEx(s, t, RecursionFlags::Both, reportErrors, nullptr /*headMessage*/, intersectionState);
          }
        } else {
          // In the invariant case we first compare covariantly, and only when that
          // succeeds do we proceed to compare contravariantly. Thus, error elaboration
          // will typically be based on the covariant check.
          related = isRelatedToEx(s, t, RecursionFlags::Both, reportErrors, nullptr /*headMessage*/, intersectionState);
          if (related != Ternary::False) {
            related &=
                isRelatedToEx(t, s, RecursionFlags::Both, reportErrors, nullptr /*headMessage*/, intersectionState);
          }
        }
      }
      if (related == Ternary::False) {
        return Ternary::False;
      }
      result &= related;
    }
  }
  return result;
}

// A type [P in S]: X is related to a type [Q in T]: Y if T is related to S and X' is
// related to Y, where X' is an instantiation of X in which P is replaced with Q. Notice
// that S and T are contra-variant whereas X and Y are co-variant.
Ternary Relater::mappedTypeRelatedTo(Type* source, Type* target, bool reportErrors) {
  bool modifiersRelated =
      relation_ == &c_->comparableRelation_ ||
      (relation_ == &c_->identityRelation_ && getMappedTypeModifiers(source) == getMappedTypeModifiers(target)) ||
      (relation_ != &c_->identityRelation_ &&
       c_->getCombinedMappedTypeOptionality(source) <= c_->getCombinedMappedTypeOptionality(target));
  if (modifiersRelated) {
    Type* targetConstraint = c_->getConstraintTypeFromMappedType(target);
    Type* sourceConstraint = c_->instantiateType(
        c_->getConstraintTypeFromMappedType(source),
        c_->getCombinedMappedTypeOptionality(source) < 0 ? c_->reportUnmeasurableMapper_ : c_->reportUnreliableMapper_);
    if (Ternary result = isRelatedTo(targetConstraint, sourceConstraint, RecursionFlags::Both, reportErrors);
        result != Ternary::False) {
      TypeMapper* mapper = newSimpleTypeMapper(c_->arena_, c_->getTypeParameterFromMappedType(source),
                                               c_->getTypeParameterFromMappedType(target));
      if (c_->instantiateType(c_->getNameTypeFromMappedType(source), mapper) ==
          c_->instantiateType(c_->getNameTypeFromMappedType(target), mapper)) {
        return result & isRelatedTo(c_->instantiateType(c_->getTemplateTypeFromMappedType(source), mapper),
                                    c_->getTemplateTypeFromMappedType(target), RecursionFlags::Both, reportErrors);
      }
    }
  }
  return Ternary::False;
}

Ternary Relater::typeRelatedToDiscriminatedType(Type* source, Type* target) {
  // 1. Generate the combinations of discriminant properties & types 'source' can satisfy.
  //    a. If the number of combinations is above a set limit, the comparison is too complex.
  // 2. Filter 'target' to the subset of types whose discriminants exist in the matrix.
  //    a. If 'target' does not satisfy all discriminants in the matrix, 'source' is not related.
  // 3. For each type in the filtered 'target', determine if all non-discriminant properties of
  //    'target' are related to a property in 'source'.
  std::span<ast::Symbol* const> sourceProperties = c_->getPropertiesOfType(source);
  std::vector<ast::Symbol*> sourcePropertiesFiltered = c_->findDiscriminantProperties(sourceProperties, target);
  if (sourcePropertiesFiltered.empty()) {
    return Ternary::False;
  }
  // Though we could compute the number of combinations as we generate the matrix, this would incur additional memory
  // overhead due to array allocations. To reduce this overhead, we first compute the number of combinations to ensure
  // we will not surpass our fixed limit before incurring the cost of any allocations:
  int32_t numCombinations = 1;
  for (ast::Symbol* sourceProperty : sourcePropertiesFiltered) {
    numCombinations *= countTypes(c_->getNonMissingTypeOfSymbol(sourceProperty));
    if (numCombinations > 25) {
      return Ternary::False;
    }
    if (numCombinations == 0) {
      return Ternary::False;
    }
  }
  // Compute the set of types for each discriminant property.
  std::vector<std::vector<Type*>> sourceDiscriminantTypes(sourcePropertiesFiltered.size());
  std::vector<std::string_view> excludedProperties;
  for (size_t i = 0; i < sourcePropertiesFiltered.size(); ++i) {
    ast::Symbol* sourceProperty = sourcePropertiesFiltered[i];
    Type* sourcePropertyType = c_->getNonMissingTypeOfSymbol(sourceProperty);
    Type* singleSlot = nullptr;
    std::span<Type* const> distributed = sourcePropertyType->distributed(singleSlot);
    sourceDiscriminantTypes[i].assign(distributed.begin(), distributed.end());
    if (std::ranges::find(excludedProperties, sourceProperty->name()) == excludedProperties.end()) {
      excludedProperties.push_back(sourceProperty->name());
    }
  }
  // Build the cartesian product
  std::vector<std::vector<Type*>> discriminantCombinations(static_cast<size_t>(numCombinations));
  for (int32_t i = 0; i < numCombinations; ++i) {
    std::vector<Type*> combination(sourceDiscriminantTypes.size());
    size_t n = static_cast<size_t>(i);
    for (size_t j = sourceDiscriminantTypes.size(); j-- > 0;) {
      const std::vector<Type*>& sourceTypes = sourceDiscriminantTypes[j];
      size_t length = sourceTypes.size();
      combination[j] = sourceTypes[n % length];
      n = n / length;
    }
    discriminantCombinations[static_cast<size_t>(i)] = std::move(combination);
  }
  // Match each combination of the cartesian product of discriminant properties to one or more
  // constituents of 'target'. If any combination does not have a match then 'source' is not relatable.
  std::vector<Type*> matchingTypes;
  for (const std::vector<Type*>& combination : discriminantCombinations) {
    bool hasMatch = false;
    for (Type* t : target->types()) {
      bool matches = true;
      for (size_t i = 0; i < sourcePropertiesFiltered.size(); ++i) {
        ast::Symbol* sourceProperty = sourcePropertiesFiltered[i];
        ast::Symbol* targetProperty = c_->getPropertyOfType(t, sourceProperty->name());
        if (targetProperty == nullptr) {
          matches = false;
          break;
        }
        if (sourceProperty == targetProperty) {
          continue;
        }
        // We compare the source property to the target in the context of a single discriminant type.
        Type* discriminantType = combination[i];
        Ternary related = propertyRelatedTo(
            source, target, sourceProperty, targetProperty,
            [discriminantType](ast::Symbol*) { return discriminantType; }, false /*reportErrors*/,
            IntersectionState::None, c_->strictNullChecks_ || relation_ == &c_->comparableRelation_ /*skipOptional*/);
        // If the target property could not be found, or if the properties were not related,
        // then this constituent is not a match.
        if (related == Ternary::False) {
          matches = false;
          break;
        }
      }
      if (!matches) {
        continue;
      }
      if (std::ranges::find(matchingTypes, t) == matchingTypes.end()) {
        matchingTypes.push_back(t);
      }
      hasMatch = true;
    }
    if (!hasMatch) {
      // We failed to match any type for this combination.
      return Ternary::False;
    }
  }
  // Compare the remaining non-discriminant properties of each match.
  Ternary result = Ternary::True;
  for (Type* t : matchingTypes) {
    result &= propertiesRelatedTo(source, t, false /*reportErrors*/, excludedProperties, false /*optionalsOnly*/,
                                  IntersectionState::None);
    if (result != Ternary::False) {
      result &= signaturesRelatedTo(source, t, SignatureKind::Call, false /*reportErrors*/, IntersectionState::None);
      if (result != Ternary::False) {
        result &=
            signaturesRelatedTo(source, t, SignatureKind::Construct, false /*reportErrors*/, IntersectionState::None);
        if (result != Ternary::False && !(isTupleType(source) && isTupleType(t))) {
          // Comparing numeric index types when both `source` and `type` are tuples is unnecessary as the
          // element types should be sufficiently covered by `propertiesRelatedTo`. It also causes problems
          // with index type assignability as the types for the excluded discriminants are still included
          // in the index type.
          result &= indexSignaturesRelatedTo(source, t, false /*sourceIsPrimitive*/, false /*reportErrors*/,
                                             IntersectionState::None);
        }
      }
    }
    if (result == Ternary::False) {
      return result;
    }
  }
  return result;
}

Ternary Relater::propertiesRelatedTo(Type* source, Type* target, bool reportErrors,
                                     std::span<const std::string_view> excludedProperties, bool optionalsOnly,
                                     IntersectionState intersectionState) {
  if (relation_ == &c_->identityRelation_) {
    return propertiesIdenticalTo(source, target, excludedProperties);
  }
  Ternary result = Ternary::True;
  if (isTupleType(target)) {
    if (c_->isArrayOrTupleType(source)) {
      TupleType* targetTuple = target->target()->asTupleType();
      TupleType* sourceTuple = isTupleType(source) ? source->target()->asTupleType() : nullptr;
      if (!targetTuple->readonly &&
          (c_->isReadonlyArrayType(source) || (sourceTuple != nullptr && sourceTuple->readonly))) {
        return Ternary::False;
      }
      int32_t sourceArity = c_->getTypeReferenceArity(source);
      int32_t targetArity = c_->getTypeReferenceArity(target);
      bool sourceRest = sourceTuple != nullptr ? core::hasFlag(sourceTuple->combinedFlags, ElementFlags::Rest) : true;
      bool targetHasRestElement = core::hasFlag(targetTuple->combinedFlags, ElementFlags::Rest);
      bool targetHasVariableElement = core::hasFlag(targetTuple->combinedFlags, ElementFlags::Variable);
      int32_t sourceMinLength = sourceTuple != nullptr ? sourceTuple->minLength : 0;
      int32_t targetMinLength = targetTuple->minLength;
      if (!sourceRest && sourceArity < targetMinLength) {
        if (reportErrors) {
          reportError(&diagnostics::Source_has_0_element_s_but_target_requires_1,
                      {std::to_string(sourceArity), std::to_string(targetMinLength)});
        }
        return Ternary::False;
      }
      if (!targetHasVariableElement && targetArity < sourceMinLength) {
        if (reportErrors) {
          reportError(&diagnostics::Source_has_0_element_s_but_target_allows_only_1,
                      {std::to_string(sourceMinLength), std::to_string(targetArity)});
        }
        return Ternary::False;
      }
      if (!targetHasVariableElement && (sourceRest || targetArity < sourceArity)) {
        if (reportErrors) {
          if (sourceMinLength < targetMinLength) {
            reportError(&diagnostics::Target_requires_0_element_s_but_source_may_have_fewer,
                        {std::to_string(targetMinLength)});
          } else {
            reportError(&diagnostics::Target_allows_only_0_element_s_but_source_may_have_more,
                        {std::to_string(targetArity)});
          }
        }
        return Ternary::False;
      }
      std::span<Type* const> sourceTypeArguments = c_->getTypeArguments(source);
      std::span<Type* const> targetTypeArguments = c_->getTypeArguments(target);
      int32_t targetStartCount = getStartElementCount(targetTuple, ElementFlags::NonRest);
      int32_t targetEndCount = getEndElementCount(targetTuple, ElementFlags::NonRest);
      bool canExcludeDiscriminants = !excludedProperties.empty();
      for (int32_t sourcePosition = 0; sourcePosition < sourceArity; ++sourcePosition) {
        ElementFlags sourceFlags = sourceTuple != nullptr
                                       ? sourceTuple->elementInfos[static_cast<size_t>(sourcePosition)].flags
                                       : ElementFlags::Rest;
        int32_t sourcePositionFromEnd = sourceArity - 1 - sourcePosition;
        int32_t targetPosition = 0;
        if (targetHasRestElement && sourcePosition >= targetStartCount) {
          targetPosition = targetArity - 1 - std::min(sourcePositionFromEnd, targetEndCount);
        } else {
          if (sourcePosition >= targetArity) {
            if (reportErrors) {
              reportError(&diagnostics::Target_allows_only_0_element_s_but_source_may_have_more,
                          {std::to_string(targetArity)});
            }
            return Ternary::False;
          }
          targetPosition = sourcePosition;
        }
        ElementFlags targetFlags = ElementFlags::None;
        if (targetPosition >= 0) {
          targetFlags = targetTuple->elementInfos[static_cast<size_t>(targetPosition)].flags;
        }
        if (core::hasFlag(targetFlags, ElementFlags::Variadic) && !core::hasFlag(sourceFlags, ElementFlags::Variadic)) {
          if (reportErrors) {
            reportError(&diagnostics::Source_provides_no_match_for_variadic_element_at_position_0_in_target,
                        {std::to_string(targetPosition)});
          }
          return Ternary::False;
        }
        if (core::hasFlag(sourceFlags, ElementFlags::Variadic) && !core::hasFlag(targetFlags, ElementFlags::Variable)) {
          if (reportErrors) {
            reportError(
                &diagnostics::Variadic_element_at_position_0_in_source_does_not_match_element_at_position_1_in_target,
                {std::to_string(sourcePosition), std::to_string(targetPosition)});
          }
          return Ternary::False;
        }
        if (core::hasFlag(targetFlags, ElementFlags::Required) && !core::hasFlag(sourceFlags, ElementFlags::Required)) {
          if (reportErrors) {
            reportError(&diagnostics::Source_provides_no_match_for_required_element_at_position_0_in_target,
                        {std::to_string(targetPosition)});
          }
          return Ternary::False;
        }
        // We can only exclude discriminant properties if we have not yet encountered a variable-length element.
        if (canExcludeDiscriminants) {
          if (core::hasFlag(sourceFlags, ElementFlags::Variable) ||
              core::hasFlag(targetFlags, ElementFlags::Variable)) {
            canExcludeDiscriminants = false;
          }
          if (canExcludeDiscriminants &&
              std::ranges::find(excludedProperties, std::to_string(sourcePosition)) != excludedProperties.end()) {
            continue;
          }
        }
        Type* sourceType = c_->removeMissingType(sourceTypeArguments[static_cast<size_t>(sourcePosition)],
                                                 core::hasFlag(sourceFlags & targetFlags, ElementFlags::Optional));
        Type* targetType = targetTypeArguments[static_cast<size_t>(targetPosition)];
        Type* targetCheckType =
            core::hasFlag(sourceFlags, ElementFlags::Variadic) && core::hasFlag(targetFlags, ElementFlags::Rest)
                ? c_->createArrayType(targetType)
                : c_->removeMissingType(targetType, core::hasFlag(targetFlags, ElementFlags::Optional));
        Ternary related = isRelatedToEx(sourceType, targetCheckType, RecursionFlags::Both, reportErrors,
                                        nullptr /*headMessage*/, intersectionState);
        if (related == Ternary::False) {
          if (reportErrors && (targetArity > 1 || sourceArity > 1)) {
            if (targetHasRestElement && sourcePosition >= targetStartCount && sourcePositionFromEnd >= targetEndCount &&
                targetStartCount != sourceArity - targetEndCount - 1) {
              reportError(
                  &diagnostics::
                      Type_at_positions_0_through_1_in_source_is_not_compatible_with_type_at_position_2_in_target,
                  {std::to_string(targetStartCount), std::to_string(sourceArity - targetEndCount - 1),
                   std::to_string(targetPosition)});
            } else {
              reportError(
                  &diagnostics::Type_at_position_0_in_source_is_not_compatible_with_type_at_position_1_in_target,
                  {std::to_string(sourcePosition), std::to_string(targetPosition)});
            }
          }
          return Ternary::False;
        }
        result &= related;
      }
      return result;
    }
    if (core::hasFlag(target->target()->asTupleType()->combinedFlags, ElementFlags::Variable)) {
      return Ternary::False;
    }
  }
  bool requireOptionalProperties = (relation_ == &c_->subtypeRelation_ || relation_ == &c_->strictSubtypeRelation_) &&
                                   !isObjectLiteralType(source) && !c_->isEmptyArrayLiteralType(source) &&
                                   !isTupleType(source);
  ast::Symbol* unmatchedProperty =
      c_->getUnmatchedProperty(source, target, requireOptionalProperties, false /*matchDiscriminantProperties*/);
  if (unmatchedProperty != nullptr) {
    if (reportErrors && c_->shouldReportUnmatchedPropertyError(source, target)) {
      reportUnmatchedProperty(source, target, unmatchedProperty, requireOptionalProperties);
    }
    return Ternary::False;
  }
  if (isObjectLiteralType(target)) {
    for (ast::Symbol* sourceProp : excludeProperties(c_->arena_, c_->getPropertiesOfType(source), excludedProperties)) {
      if (c_->getPropertyOfObjectType(target, sourceProp->name()) == nullptr) {
        if (reportErrors) {
          reportError(&diagnostics::Property_0_does_not_exist_on_type_1,
                      {c_->symbolToString(sourceProp), c_->typeToString(target)});
        }
        return Ternary::False;
      }
    }
  }
  auto properties = c_->getPropertiesOfType(target);
  auto getSourcePropType = [this](ast::Symbol* sym) { return c_->getNonMissingTypeOfSymbol(sym); };
  bool numericNamesOnly = isTupleType(source) && isTupleType(target);
  for (ast::Symbol* targetProp : excludeProperties(c_->arena_, properties, excludedProperties)) {
    std::string_view name = targetProp->name();
    if (!core::hasFlag(targetProp->flags(), ast::SymbolFlags::Prototype) &&
        (!numericNamesOnly || jsnum::isNumericLiteralName(name) || name == "length") &&
        (!optionalsOnly || core::hasFlag(targetProp->flags(), ast::SymbolFlags::Optional))) {
      ast::Symbol* sourceProp = c_->getPropertyOfType(source, name);
      if (sourceProp != nullptr && sourceProp != targetProp) {
        Ternary related = propertyRelatedTo(source, target, sourceProp, targetProp, getSourcePropType, reportErrors,
                                            intersectionState, relation_ == &c_->comparableRelation_);
        if (related == Ternary::False) {
          return Ternary::False;
        }
        result &= related;
      }
    }
  }
  return result;
}

Ternary Relater::propertyRelatedTo(Type* source, Type* target, ast::Symbol* sourceProp, ast::Symbol* targetProp,
                                   core::FunctionRef<Type*(ast::Symbol*)> getTypeOfSourceProperty, bool reportErrors,
                                   IntersectionState intersectionState, bool skipOptional) {
  ast::ModifierFlags sourcePropFlags = getDeclarationModifierFlagsFromSymbol(sourceProp);
  ast::ModifierFlags targetPropFlags = getDeclarationModifierFlagsFromSymbol(targetProp);
  if (core::hasFlag(sourcePropFlags, ast::ModifierFlags::Private) ||
      core::hasFlag(targetPropFlags, ast::ModifierFlags::Private)) {
    if (sourceProp->valueDeclaration() != targetProp->valueDeclaration()) {
      if (reportErrors) {
        if (core::hasFlag(sourcePropFlags, ast::ModifierFlags::Private) &&
            core::hasFlag(targetPropFlags, ast::ModifierFlags::Private)) {
          reportError(&diagnostics::Types_have_separate_declarations_of_a_private_property_0,
                      {c_->symbolToString(targetProp)});
        } else {
          Type* privType = core::hasFlag(sourcePropFlags, ast::ModifierFlags::Private) ? source : target;
          Type* nonPrivType = core::hasFlag(sourcePropFlags, ast::ModifierFlags::Private) ? target : source;
          reportError(&diagnostics::Property_0_is_private_in_type_1_but_not_in_type_2,
                      {c_->symbolToString(targetProp), c_->typeToString(privType), c_->typeToString(nonPrivType)});
        }
      }
      return Ternary::False;
    }
  } else if (core::hasFlag(targetPropFlags, ast::ModifierFlags::Protected)) {
    if (!c_->isValidOverrideOf(sourceProp, targetProp)) {
      if (reportErrors) {
        Type* sourceType = c_->getDeclaringClass(sourceProp);
        Type* targetType = c_->getDeclaringClass(targetProp);
        reportError(&diagnostics::Property_0_is_protected_but_type_1_is_not_a_class_derived_from_2,
                    {c_->symbolToString(targetProp), c_->typeToString(sourceType != nullptr ? sourceType : source),
                     c_->typeToString(targetType != nullptr ? targetType : target)});
      }
      return Ternary::False;
    }
  } else if (core::hasFlag(sourcePropFlags, ast::ModifierFlags::Protected)) {
    if (reportErrors) {
      reportError(&diagnostics::Property_0_is_protected_in_type_1_but_public_in_type_2,
                  {c_->symbolToString(targetProp), c_->typeToString(source), c_->typeToString(target)});
    }
    return Ternary::False;
  }

  if (relation_ == &c_->strictSubtypeRelation_ && c_->isReadonlySymbol(sourceProp) &&
      !c_->isReadonlySymbol(targetProp)) {
    return Ternary::False;
  }
  Ternary related =
      isPropertySymbolTypeRelated(sourceProp, targetProp, getTypeOfSourceProperty, reportErrors, intersectionState);
  if (related == Ternary::False) {
    if (reportErrors) {
      reportError(&diagnostics::Types_of_property_0_are_incompatible, {c_->symbolToString(targetProp)});
    }
    return Ternary::False;
  }
  if (!skipOptional && core::hasFlag(sourceProp->flags(), ast::SymbolFlags::Optional) &&
      core::hasFlag(targetProp->flags(), ast::SymbolFlags::ClassMember) &&
      !core::hasFlag(targetProp->flags(), ast::SymbolFlags::Optional)) {
    if (reportErrors) {
      reportError(&diagnostics::Property_0_is_optional_in_type_1_but_required_in_type_2,
                  {c_->symbolToString(targetProp), c_->typeToString(source), c_->typeToString(target)});
    }
    return Ternary::False;
  }
  return related;
}

Ternary Relater::isPropertySymbolTypeRelated(ast::Symbol* sourceProp, ast::Symbol* targetProp,
                                             core::FunctionRef<Type*(ast::Symbol*)> getTypeOfSourceProperty,
                                             bool reportErrors, IntersectionState intersectionState) {
  bool targetIsOptional = c_->strictNullChecks_ && core::hasFlag(targetProp->checkFlags(), ast::CheckFlags::Partial);
  Type* effectiveTarget =
      c_->addOptionalityEx(c_->getNonMissingTypeOfSymbol(targetProp), false /*isProperty*/, targetIsOptional);
  TypeFlags anyMask = relation_ == &c_->strictSubtypeRelation_ ? TypeFlags::Any : TypeFlags::AnyOrUnknown;
  if (core::hasFlag(effectiveTarget->flags, anyMask)) {
    return Ternary::True;
  }
  Type* effectiveSource = getTypeOfSourceProperty(sourceProp);
  return isRelatedToEx(effectiveSource, effectiveTarget, RecursionFlags::Both, reportErrors, nullptr /*headMessage*/,
                       intersectionState);
}

bool Relater::tryElaborateArrayLikeErrors(Type* source, Type* target, bool reportErrors) {
  /**
   * The spec for elaboration is:
   * - If the source is a readonly tuple and the target is a mutable array or tuple, elaborate on mutability and skip
   * property elaborations.
   * - If the source is a tuple then skip property elaborations if the target is an array or tuple.
   * - If the source is a readonly array and the target is a mutable array or tuple, elaborate on mutability and skip
   * property elaborations.
   * - If the source an array then skip property elaborations if the target is a tuple.
   */
  if (isTupleType(source)) {
    if (source->target()->asTupleType()->readonly && c_->isMutableArrayOrTuple(target)) {
      if (reportErrors) {
        reportError(&diagnostics::The_type_0_is_readonly_and_cannot_be_assigned_to_the_mutable_type_1,
                    {c_->typeToString(source), c_->typeToString(target)});
      }
      return false;
    }
    return c_->isArrayOrTupleType(target);
  }
  if (c_->isReadonlyArrayType(source) && c_->isMutableArrayOrTuple(target)) {
    if (reportErrors) {
      reportError(&diagnostics::The_type_0_is_readonly_and_cannot_be_assigned_to_the_mutable_type_1,
                  {c_->typeToString(source), c_->typeToString(target)});
    }
    return false;
  }
  if (isTupleType(target)) {
    return c_->isArrayType(source);
  }
  return true;
}

void Relater::reportUnmatchedProperty(Type* source, Type* target, ast::Symbol* unmatchedProperty,
                                      bool requireOptionalProperties) {
  // give specific error in case where private names have the same description
  if (unmatchedProperty->valueDeclaration() != nullptr && unmatchedProperty->valueDeclaration()->name() != nullptr &&
      ast::isPrivateIdentifier(unmatchedProperty->valueDeclaration()->name()) && source->symbol != nullptr &&
      core::hasFlag(source->symbol->flags(), ast::SymbolFlags::Class)) {
    std::string privateIdentifierDescription(unmatchedProperty->valueDeclaration()->name()->text());
    std::string symbolTableKey =
        binder::getSymbolNameForPrivateIdentifier(source->symbol, privateIdentifierDescription);
    if (c_->getPropertyOfType(source, symbolTableKey) != nullptr) {
      reportError(
          &diagnostics::Property_0_in_type_1_refers_to_a_different_member_that_cannot_be_accessed_from_within_type_2,
          {privateIdentifierDescription, c_->symbolToString(source->symbol), c_->symbolToString(target->symbol)});
      return;
    }
  }
  std::vector<ast::Symbol*> props =
      c_->getUnmatchedProperties(source, target, requireOptionalProperties, false /*matchDiscriminantProperties*/);
  if (props.size() == 1) {
    auto [sourceType, targetType] = c_->getTypeNamesForErrorDisplay(source, target);
    std::string propName = c_->symbolToString(unmatchedProperty);
    reportError(&diagnostics::Property_0_is_missing_in_type_1_but_required_in_type_2,
                {propName, sourceType, targetType});
    if (!unmatchedProperty->declarations().empty()) {
      relatedInfo_.push_back(
          newDiagnosticForNode(unmatchedProperty->declarations()[0], diagnostics::X_0_is_declared_here, {propName}));
    }
  } else if (tryElaborateArrayLikeErrors(source, target, false /*reportErrors*/)) {
    auto [sourceType, targetType] = c_->getTypeNamesForErrorDisplay(source, target);
    if (props.size() > 5) {
      std::string propNames;
      for (size_t i = 0; i < 4; ++i) {
        if (i > 0) {
          propNames.append(", ");
        }
        propNames.append(c_->symbolToString(props[i]));
      }
      reportError(&diagnostics::Type_0_is_missing_the_following_properties_from_type_1_Colon_2_and_3_more,
                  {sourceType, targetType, propNames, std::to_string(props.size() - 4)});
    } else {
      std::string propNames;
      for (size_t i = 0; i < props.size(); ++i) {
        if (i > 0) {
          propNames.append(", ");
        }
        propNames.append(c_->symbolToString(props[i]));
      }
      reportError(&diagnostics::Type_0_is_missing_the_following_properties_from_type_1_Colon_2,
                  {sourceType, targetType, propNames});
    }
  }
}

Ternary Relater::propertiesIdenticalTo(Type* source, Type* target,
                                       std::span<const std::string_view> excludedProperties) {
  if (!core::hasFlag(source->flags, TypeFlags::Object) || !core::hasFlag(target->flags, TypeFlags::Object)) {
    return Ternary::False;
  }
  auto sourceProperties = excludeProperties(c_->arena_, c_->getPropertiesOfObjectType(source), excludedProperties);
  auto targetProperties = excludeProperties(c_->arena_, c_->getPropertiesOfObjectType(target), excludedProperties);
  if (sourceProperties.size() != targetProperties.size()) {
    return Ternary::False;
  }
  Ternary result = Ternary::True;
  auto cmp = [this](Type* s, Type* t) { return isRelatedToSimple(s, t); };
  for (ast::Symbol* sourceProp : sourceProperties) {
    ast::Symbol* targetProp = c_->getPropertyOfObjectType(target, sourceProp->name());
    if (targetProp == nullptr) {
      return Ternary::False;
    }
    Ternary related = c_->compareProperties(sourceProp, targetProp, cmp);
    if (related == Ternary::False) {
      return Ternary::False;
    }
    result &= related;
  }
  return result;
}

Ternary Relater::signaturesRelatedTo(Type* source, Type* target, SignatureKind kind, bool reportErrors,
                                     IntersectionState intersectionState) {
  if (relation_ == &c_->identityRelation_) {
    return signaturesIdenticalTo(source, target, kind);
  }
  if (source == c_->anyFunctionType_) {
    return Ternary::True;
  }
  if (target == c_->anyFunctionType_) {
    return Ternary::False;
  }
  auto sourceSignatures = c_->getSignaturesOfType(source, kind);
  auto targetSignatures = c_->getSignaturesOfType(target, kind);
  if (kind == SignatureKind::Construct && !sourceSignatures.empty() && !targetSignatures.empty()) {
    bool sourceIsAbstract = core::hasFlag(sourceSignatures[0]->flags, SignatureFlags::Abstract);
    bool targetIsAbstract = core::hasFlag(targetSignatures[0]->flags, SignatureFlags::Abstract);
    if (sourceIsAbstract && !targetIsAbstract) {
      if (reportErrors) {
        reportError(&diagnostics::Cannot_assign_an_abstract_constructor_type_to_a_non_abstract_constructor_type);
      }
      return Ternary::False;
    }
    if (!constructorVisibilitiesAreCompatible(sourceSignatures[0], targetSignatures[0], reportErrors)) {
      return Ternary::False;
    }
  }
  Ternary result = Ternary::True;
  // Two references to one interface can have different signature counts: a base type that reduces to never adds none.
  // tsgo panics when the source has fewer than the target; compare every pair then, as for unrelated types.
  if (sourceSignatures.size() >= targetSignatures.size() &&
      ((core::hasFlag(source->objectFlags, ObjectFlags::Instantiated) &&
        core::hasFlag(target->objectFlags, ObjectFlags::Instantiated) && source->symbol == target->symbol) ||
       (core::hasFlag(source->objectFlags, ObjectFlags::Reference) &&
        core::hasFlag(target->objectFlags, ObjectFlags::Reference) && source->target() == target->target()))) {
    for (size_t i = 0; i < targetSignatures.size(); ++i) {
      Ternary related =
          signatureRelatedTo(sourceSignatures[i], targetSignatures[i], true /*erase*/, reportErrors, intersectionState);
      if (related == Ternary::False) {
        return Ternary::False;
      }
      result &= related;
    }
  } else if (sourceSignatures.size() == 1 && targetSignatures.size() == 1) {
    bool eraseGenerics = relation_ == &c_->comparableRelation_;
    result =
        signatureRelatedTo(sourceSignatures[0], targetSignatures[0], eraseGenerics, reportErrors, intersectionState);
  } else {
    for (Signature* t : targetSignatures) {
      RelaterErrorState saveErrorState = getErrorState();
      bool shouldElaborateErrors = reportErrors;
      bool matched = false;
      for (Signature* s : sourceSignatures) {
        Ternary related = signatureRelatedTo(s, t, true /*erase*/, shouldElaborateErrors, intersectionState);
        if (related != Ternary::False) {
          result &= related;
          restoreErrorState(saveErrorState);
          matched = true;
          break;
        }
        shouldElaborateErrors = false;
      }
      if (!matched) {
        if (shouldElaborateErrors) {
          reportError(&diagnostics::Type_0_provides_no_match_for_the_signature_1,
                      {c_->typeToString(source), c_->signatureToString(t)});
        }
        return Ternary::False;
      }
    }
  }
  return result;
}

bool Relater::constructorVisibilitiesAreCompatible(Signature* sourceSignature, Signature* targetSignature,
                                                   bool reportErrors) {
  if (sourceSignature->declaration == nullptr || targetSignature->declaration == nullptr) {
    return true;
  }
  ast::ModifierFlags sourceAccessibility =
      sourceSignature->declaration->modifierFlags() & ast::ModifierFlags::NonPublicAccessibilityModifier;
  ast::ModifierFlags targetAccessibility =
      targetSignature->declaration->modifierFlags() & ast::ModifierFlags::NonPublicAccessibilityModifier;
  // A public, protected and private signature is assignable to a private signature.
  if (targetAccessibility == ast::ModifierFlags::Private) {
    return true;
  }
  // A public and protected signature is assignable to a protected signature.
  if (targetAccessibility == ast::ModifierFlags::Protected && sourceAccessibility != ast::ModifierFlags::Private) {
    return true;
  }
  // Only a public signature is assignable to public signature.
  if (targetAccessibility != ast::ModifierFlags::Protected && sourceAccessibility == ast::ModifierFlags::None) {
    return true;
  }
  if (reportErrors) {
    reportError(
        &diagnostics::Cannot_assign_a_0_constructor_type_to_a_1_constructor_type,
        {std::string(visibilityToString(sourceAccessibility)), std::string(visibilityToString(targetAccessibility))});
  }
  return false;
}

Ternary Relater::signatureRelatedTo(Signature* source, Signature* target, bool erase, bool reportErrors,
                                    IntersectionState intersectionState) {
  SignatureCheckMode checkMode = SignatureCheckMode::None;
  if (relation_ == &c_->subtypeRelation_) {
    checkMode = SignatureCheckMode::StrictTopSignature;
  } else if (relation_ == &c_->strictSubtypeRelation_) {
    checkMode = SignatureCheckMode::StrictTopSignature | SignatureCheckMode::StrictArity;
  }
  if (erase) {
    source = c_->getErasedSignature(source);
    target = c_->getErasedSignature(target);
  }
  auto reporter = [this](const diagnostics::Message* msg, std::vector<std::string> args) {
    reportError(msg, std::move(args));
  };
  auto comparer = [this, intersectionState](Type* s, Type* t, bool rep) {
    return isRelatedToEx(s, t, RecursionFlags::Both, rep, nullptr /*headMessage*/, intersectionState);
  };
  return c_->compareSignaturesRelated(source, target, checkMode, reportErrors, reporter, comparer,
                                      c_->reportUnreliableMapper_);
}

Ternary Relater::signaturesIdenticalTo(Type* source, Type* target, SignatureKind kind) {
  auto sourceSignatures = c_->getSignaturesOfType(source, kind);
  auto targetSignatures = c_->getSignaturesOfType(target, kind);
  if (sourceSignatures.size() != targetSignatures.size()) {
    return Ternary::False;
  }
  Ternary result = Ternary::True;
  auto cmp = [this](Type* s, Type* t) { return isRelatedToSimple(s, t); };
  for (size_t i = 0; i < sourceSignatures.size(); ++i) {
    Ternary related = c_->compareSignaturesIdentical(sourceSignatures[i], targetSignatures[i], false /*partialMatch*/,
                                                     false /*ignoreThisTypes*/, false /*ignoreReturnTypes*/, cmp);
    if (related == Ternary::False) {
      return Ternary::False;
    }
    result &= related;
  }
  return result;
}

Ternary Relater::indexSignaturesRelatedTo(Type* source, Type* target, bool sourceIsPrimitive, bool reportErrors,
                                          IntersectionState intersectionState) {
  if (relation_ == &c_->identityRelation_) {
    return indexSignaturesIdenticalTo(source, target);
  }
  auto indexInfos = c_->getIndexInfosOfType(target);
  bool targetHasStringIndex = false;
  for (IndexInfo* info : indexInfos) {
    if (info->keyType == c_->stringType_) {
      targetHasStringIndex = true;
      break;
    }
  }
  Ternary result = Ternary::True;
  for (IndexInfo* targetInfo : indexInfos) {
    Ternary related = Ternary::False;
    if (relation_ != &c_->strictSubtypeRelation_ && !sourceIsPrimitive && targetHasStringIndex &&
        core::hasFlag(targetInfo->valueType->flags, TypeFlags::Any)) {
      related = Ternary::True;
    } else if (c_->isGenericMappedType(source) && targetHasStringIndex) {
      related = isRelatedTo(c_->getTemplateTypeFromMappedType(source), targetInfo->valueType, RecursionFlags::Both,
                            reportErrors);
    } else {
      related = typeRelatedToIndexInfo(source, targetInfo, reportErrors, intersectionState);
    }
    if (related == Ternary::False) {
      return Ternary::False;
    }
    result &= related;
  }
  return result;
}

Ternary Relater::typeRelatedToIndexInfo(Type* source, IndexInfo* targetInfo, bool reportErrors,
                                        IntersectionState intersectionState) {
  IndexInfo* sourceInfo = c_->getApplicableIndexInfo(source, targetInfo->keyType);
  if (sourceInfo != nullptr) {
    return indexInfoRelatedTo(sourceInfo, targetInfo, reportErrors, intersectionState);
  }
  if (!core::hasFlag(intersectionState, IntersectionState::Source) &&
      (relation_ != &c_->strictSubtypeRelation_ || core::hasFlag(source->objectFlags, ObjectFlags::FreshLiteral)) &&
      c_->isObjectTypeWithInferableIndex(source)) {
    return membersRelatedToIndexInfo(source, targetInfo, reportErrors, intersectionState);
  }
  if (reportErrors) {
    reportError(&diagnostics::Index_signature_for_type_0_is_missing_in_type_1,
                {c_->typeToString(targetInfo->keyType), c_->typeToString(source)});
  }
  return Ternary::False;
}

Ternary Relater::membersRelatedToIndexInfo(Type* source, IndexInfo* targetInfo, bool reportErrors,
                                           IntersectionState intersectionState) {
  Ternary result = Ternary::True;
  Type* keyType = targetInfo->keyType;
  std::span<ast::Symbol* const> props = core::hasFlag(source->flags, TypeFlags::Intersection)
                                            ? c_->getPropertiesOfUnionOrIntersectionType(source)
                                            : c_->getPropertiesOfObjectType(source);
  for (ast::Symbol* prop : props) {
    if (isIgnoredJsxProperty(source, prop)) {
      continue;
    }
    if (c_->isApplicableIndexType(c_->getLiteralTypeFromProperty(prop, TypeFlags::StringOrNumberLiteralOrUnique, false),
                                  keyType)) {
      Type* propType = c_->getNonMissingTypeOfSymbol(prop);
      Type* t = nullptr;
      if (c_->exactOptionalPropertyTypes_ || core::hasFlag(propType->flags, TypeFlags::Undefined) ||
          keyType == c_->numberType_ || !core::hasFlag(prop->flags(), ast::SymbolFlags::Optional)) {
        t = propType;
      } else {
        t = c_->getTypeWithFacts(propType, TypeFacts::NEUndefined);
      }
      Ternary related =
          isRelatedToEx(t, targetInfo->valueType, RecursionFlags::Both, reportErrors, nullptr, intersectionState);
      if (related == Ternary::False) {
        if (reportErrors) {
          reportError(&diagnostics::Property_0_is_incompatible_with_index_signature, {c_->symbolToString(prop)});
        }
        return Ternary::False;
      }
      result &= related;
    }
  }
  for (IndexInfo* info : c_->getIndexInfosOfType(source)) {
    if (c_->isApplicableIndexType(info->keyType, keyType)) {
      Ternary related = indexInfoRelatedTo(info, targetInfo, reportErrors, intersectionState);
      if (related == Ternary::False) {
        return Ternary::False;
      }
      result &= related;
    }
  }
  return result;
}

Ternary Relater::indexInfoRelatedTo(IndexInfo* sourceInfo, IndexInfo* targetInfo, bool reportErrors,
                                    IntersectionState intersectionState) {
  Ternary related = isRelatedToEx(sourceInfo->valueType, targetInfo->valueType, RecursionFlags::Both, reportErrors,
                                  nullptr, intersectionState);
  if (related == Ternary::False && reportErrors) {
    if (sourceInfo->keyType == targetInfo->keyType) {
      reportError(&diagnostics::X_0_index_signatures_are_incompatible, {c_->typeToString(sourceInfo->keyType)});
    } else {
      reportError(&diagnostics::X_0_and_1_index_signatures_are_incompatible,
                  {c_->typeToString(sourceInfo->keyType), c_->typeToString(targetInfo->keyType)});
    }
  }
  return related;
}

Ternary Relater::indexSignaturesIdenticalTo(Type* source, Type* target) {
  auto sourceInfos = c_->getIndexInfosOfType(source);
  auto targetInfos = c_->getIndexInfosOfType(target);
  if (sourceInfos.size() != targetInfos.size()) {
    return Ternary::False;
  }
  for (IndexInfo* targetInfo : targetInfos) {
    IndexInfo* sourceInfo = c_->getIndexInfoOfType(source, targetInfo->keyType);
    if (!(sourceInfo != nullptr &&
          isRelatedTo(sourceInfo->valueType, targetInfo->valueType, RecursionFlags::Both, false) != Ternary::False &&
          sourceInfo->isReadonly == targetInfo->isReadonly)) {
      return Ternary::False;
    }
  }
  return Ternary::True;
}

void Relater::reportErrorResults(Type* originalSource, Type* originalTarget, Type* source, Type* target,
                                 const diagnostics::Message* headMessage) {
  bool sourceHasBase = c_->getSingleBaseForNonAugmentingSubtype(originalSource) != nullptr;
  bool targetHasBase = c_->getSingleBaseForNonAugmentingSubtype(originalTarget) != nullptr;
  if (originalSource->alias != nullptr || sourceHasBase) {
    source = originalSource;
  }
  if (originalTarget->alias != nullptr || targetHasBase) {
    target = originalTarget;
  }
  if (core::hasFlag(source->flags, TypeFlags::Object) && core::hasFlag(target->flags, TypeFlags::Object)) {
    tryElaborateArrayLikeErrors(source, target, true /*reportErrors*/);
  }
  if (core::hasFlag(source->flags, TypeFlags::Object) && core::hasFlag(target->flags, TypeFlags::Primitive)) {
    tryElaborateErrorsForPrimitivesAndObjects(source, target);
  } else if (source->symbol != nullptr && core::hasFlag(source->flags, TypeFlags::Object) &&
             c_->globalObjectType_ == source) {
    reportError(
        &diagnostics::The_Object_type_is_assignable_to_very_few_other_types_Did_you_mean_to_use_the_any_type_instead);
  } else if (core::hasFlag(source->objectFlags, ObjectFlags::JsxAttributes) &&
             core::hasFlag(target->flags, TypeFlags::Intersection)) {
    std::span<Type* const> targetTypes = target->types();
    Type* intrinsicAttributes = c_->getJsxType(JsxNames::IntrinsicAttributes, errorNode_);
    Type* intrinsicClassAttributes = c_->getJsxType(JsxNames::IntrinsicClassAttributes, errorNode_);
    if (!c_->isErrorType(intrinsicAttributes) && !c_->isErrorType(intrinsicClassAttributes) &&
        (std::ranges::find(targetTypes, intrinsicAttributes) != targetTypes.end() ||
         std::ranges::find(targetTypes, intrinsicClassAttributes) != targetTypes.end())) {
      return;
    }
  } else if (core::hasFlag(originalTarget->flags, TypeFlags::Intersection) &&
             core::hasFlag(c_->typeObjectFlags(originalTarget), ObjectFlags::IsNeverIntersection)) {
    const diagnostics::Message* message =
        &diagnostics::
            The_intersection_0_was_reduced_to_never_because_property_1_has_conflicting_types_in_some_constituents;
    std::span<ast::Symbol* const> props = c_->getPropertiesOfUnionOrIntersectionType(originalTarget);
    auto it = std::ranges::find_if(props, [this](ast::Symbol* p) { return c_->isDiscriminantWithNeverType(p); });
    ast::Symbol* prop = it != props.end() ? *it : nullptr;
    if (prop == nullptr) {
      message =
          &diagnostics::
              The_intersection_0_was_reduced_to_never_because_property_1_exists_in_multiple_constituents_and_is_private_in_some;
      auto it2 = std::ranges::find_if(props, [](ast::Symbol* p) { return isConflictingPrivateProperty(p); });
      prop = it2 != props.end() ? *it2 : nullptr;
    }
    if (prop != nullptr) {
      reportError(message, {c_->typeToStringEx(originalTarget, nullptr, TypeFormatFlags::NoTypeReduction),
                            c_->symbolToString(prop)});
    }
  }
  reportRelationError(headMessage, source, target);
  if (core::hasFlag(source->flags, TypeFlags::TypeParameter) && source->symbol != nullptr &&
      !source->symbol->declarations().empty() && c_->getConstraintOfType(source) == nullptr) {
    Type* syntheticParam = c_->cloneTypeParameter(source);
    syntheticParam->asTypeParameter()->constraint =
        c_->instantiateType(target, newSimpleTypeMapper(c_->arena_, source, syntheticParam));
    if (c_->hasNonCircularBaseConstraint(syntheticParam)) {
      std::string targetConstraintString = c_->typeToString(target);
      relatedInfo_.push_back(newDiagnosticForNode(source->symbol->declarations()[0],
                                                  diagnostics::This_type_parameter_might_need_an_extends_0_constraint,
                                                  {std::move(targetConstraintString)}));
    }
  }
}

void Relater::tryElaborateErrorsForPrimitivesAndObjects(Type* source, Type* target) {
  if ((source == c_->globalStringType_ && target == c_->stringType_) ||
      (source == c_->globalNumberType_ && target == c_->numberType_) ||
      (source == c_->globalBooleanType_ && target == c_->booleanType_) ||
      (source == c_->getGlobalESSymbolType() && target == c_->esSymbolType_)) {
    reportError(&diagnostics::X_0_is_a_primitive_but_1_is_a_wrapper_object_Prefer_using_0_when_possible,
                {c_->typeToString(target), c_->typeToString(source)});
  }
}

void Relater::reportRelationError(const diagnostics::Message* message, Type* source, Type* target) {
  auto [sourceType, targetType] = c_->getTypeNamesForErrorDisplay(source, target);
  Type* generalizedSource = source;
  std::string generalizedSourceType = sourceType;
  if (!core::hasFlag(target->flags, TypeFlags::Never) && isLiteralType(source) &&
      !c_->typeCouldHaveTopLevelSingletonTypes(target)) {
    generalizedSource = c_->getBaseTypeOfLiteralType(source);
    generalizedSourceType = c_->getTypeNameForErrorDisplay(generalizedSource);
  }
  // If `target` is of indexed access type (and `source` it is not), we use the object type of `target` for better error
  // reporting
  TypeFlags targetFlags =
      core::hasFlag(target->flags, TypeFlags::IndexedAccess) && !core::hasFlag(source->flags, TypeFlags::IndexedAccess)
          ? target->asIndexedAccessType()->objectType->flags
          : target->flags;
  if (core::hasFlag(targetFlags, TypeFlags::TypeParameter) && target != c_->markerSuperTypeForCheck_ &&
      target != c_->markerSubTypeForCheck_) {
    Type* constraint = c_->getBaseConstraintOfType(target);
    if (core::hasFlag(target->flags, TypeFlags::TypeParameter) && target->asTypeParameter()->isDistributed &&
        c_->isTypeAssignableTo(generalizedSource, c_->typeParameterConstraint(target->asTypeParameter()))) {
      reportError(&diagnostics::X_0_is_only_assignable_to_the_non_distributed_1_but_1_has_been_distributed_here,
                  {generalizedSourceType, targetType});
    } else if (constraint != nullptr && c_->isTypeAssignableTo(generalizedSource, constraint)) {
      reportError(
          &diagnostics::
              X_0_is_assignable_to_the_constraint_of_type_1_but_1_could_be_instantiated_with_a_different_subtype_of_constraint_2,
          {generalizedSourceType, targetType, c_->typeToString(constraint)});
    } else if (constraint != nullptr && c_->isTypeAssignableTo(source, constraint)) {
      reportError(
          &diagnostics::
              X_0_is_assignable_to_the_constraint_of_type_1_but_1_could_be_instantiated_with_a_different_subtype_of_constraint_2,
          {sourceType, targetType, c_->typeToString(constraint)});
    } else {
      errorChain_ = nullptr;  // Only report this error once
      reportError(&diagnostics::X_0_could_be_instantiated_with_an_arbitrary_type_which_could_be_unrelated_to_1,
                  {targetType, generalizedSourceType});
    }
  }
  if (message == nullptr) {
    if (relation_ == &c_->comparableRelation_) {
      message = &diagnostics::Type_0_is_not_comparable_to_type_1;
    } else if (sourceType == targetType) {
      message = &diagnostics::
                    Type_0_is_not_assignable_to_type_1_Two_different_types_with_this_name_exist_but_they_are_unrelated;
    } else if (c_->exactOptionalPropertyTypes_ && !c_->getExactOptionalUnassignableProperties(source, target).empty()) {
      message =
          &diagnostics::
              Type_0_is_not_assignable_to_type_1_with_exactOptionalPropertyTypes_Colon_true_Consider_adding_undefined_to_the_types_of_the_target_s_properties;
    } else {
      if (core::hasFlag(source->flags, TypeFlags::StringLiteral) && core::hasFlag(target->flags, TypeFlags::Union)) {
        std::vector<Type*> candidates;
        for (Type* member : target->types()) {
          if (core::hasFlag(member->flags, TypeFlags::StringLiteral)) {
            candidates.push_back(member);
          }
        }
        if (!candidates.empty() && candidates.size() <= 1000) {
          Type* suggestedType = core::getSpellingSuggestion(
              getStringLiteralValue(source), candidates, [](Type* t) { return getStringLiteralValue(t); },
              [this](Type* a, Type* b) { return c_->compareTypes(a, b); });
          if (suggestedType != nullptr) {
            reportError(&diagnostics::Type_0_is_not_assignable_to_type_1_Did_you_mean_2,
                        {generalizedSourceType, targetType, c_->typeToString(suggestedType)});
            return;
          }
        }
      }
      message = &diagnostics::Type_0_is_not_assignable_to_type_1;
    }
  } else if (message == &diagnostics::Argument_of_type_0_is_not_assignable_to_parameter_of_type_1 &&
             c_->exactOptionalPropertyTypes_ && !c_->getExactOptionalUnassignableProperties(source, target).empty()) {
    message =
        &diagnostics::
            Argument_of_type_0_is_not_assignable_to_parameter_of_type_1_with_exactOptionalPropertyTypes_Colon_true_Consider_adding_undefined_to_the_types_of_the_target_s_properties;
  }
  const diagnostics::Message* top = getChainMessage(0);
  if (top == &diagnostics::Object_literal_may_only_specify_known_properties_and_0_does_not_exist_in_type_1 ||
      top ==
          &diagnostics::
              Object_literal_may_only_specify_known_properties_but_0_does_not_exist_in_type_1_Did_you_mean_to_write_2) {
    return;
  }
  if ((top == &diagnostics::Excessive_complexity_comparing_types_0_and_1 ||
       top == &diagnostics::The_type_0_is_readonly_and_cannot_be_assigned_to_the_mutable_type_1) &&
      chainArgsMatch({generalizedSourceType, targetType})) {
    return;
  }
  if (top == &diagnostics::Property_0_is_missing_in_type_1_but_required_in_type_2 &&
      !isConversionOrInterfaceImplementationMessage(message) &&
      chainArgsMatch({std::nullopt, generalizedSourceType, targetType})) {
    return;
  }
  if ((top == &diagnostics::Type_0_is_missing_the_following_properties_from_type_1_Colon_2_and_3_more ||
       top == &diagnostics::Type_0_is_missing_the_following_properties_from_type_1_Colon_2) &&
      !isConversionOrInterfaceImplementationMessage(message) && chainArgsMatch({generalizedSourceType, targetType})) {
    return;
  }
  reportError(message, {generalizedSourceType, targetType});
}

void Relater::reportError(const diagnostics::Message* message, std::vector<std::string> args) {
  if (message == &diagnostics::Types_of_property_0_are_incompatible) {
    const diagnostics::Message* top = getChainMessage(0);
    if (top == &diagnostics::Object_literal_may_only_specify_known_properties_and_0_does_not_exist_in_type_1 ||
        top ==
            &diagnostics::
                Object_literal_may_only_specify_known_properties_but_0_does_not_exist_in_type_1_Did_you_mean_to_write_2) {
      return;
    }
    const diagnostics::Message* second = getChainMessage(1);
    std::string arg;
    if (second == &diagnostics::Call_signatures_with_no_arguments_have_incompatible_return_types_0_and_1) {
      arg = getPropertyNameArg(args[0]) + "()";
    } else if (second == &diagnostics::Construct_signatures_with_no_arguments_have_incompatible_return_types_0_and_1) {
      arg = "new " + getPropertyNameArg(args[0]) + "()";
    } else if (second == &diagnostics::Call_signature_return_types_0_and_1_are_incompatible) {
      arg = getPropertyNameArg(args[0]) + "(...)";
    } else if (second == &diagnostics::Construct_signature_return_types_0_and_1_are_incompatible) {
      arg = "new " + getPropertyNameArg(args[0]) + "(...)";
    }
    if (!arg.empty()) {
      message = &diagnostics::The_types_returned_by_0_are_incompatible_between_these_types;
      args[0] = std::move(arg);
      errorChain_ = errorChain_->next->next;
    }
    second = getChainMessage(1);
    if (second == &diagnostics::Types_of_property_0_are_incompatible ||
        second == &diagnostics::The_types_of_0_are_incompatible_between_these_types ||
        second == &diagnostics::The_types_returned_by_0_are_incompatible_between_these_types) {
      std::string head = getPropertyNameArg(args[0]);
      std::string tail = getPropertyNameArg(errorChain_->next->args[0]);
      std::string combined = addToDottedName(head, tail);
      errorChain_ = errorChain_->next->next;
      if (message == &diagnostics::Types_of_property_0_are_incompatible) {
        message = &diagnostics::The_types_of_0_are_incompatible_between_these_types;
      }
      reportError(message, {std::move(combined)});
      return;
    }
  }
  ErrorChain& node = errorNodes_.emplace_back();
  node.next = errorChain_;
  node.message = message;
  node.args = std::move(args);
  errorChain_ = &node;
}

const diagnostics::Message* Relater::getChainMessage(size_t index) const {
  const ErrorChain* chain = errorChain_;
  while (chain != nullptr && index > 0) {
    chain = chain->next;
    --index;
  }
  return chain != nullptr ? chain->message : nullptr;
}

bool Relater::chainArgsMatch(std::initializer_list<std::optional<std::string_view>> expected) const {
  if (errorChain_ == nullptr || errorChain_->args.size() < expected.size()) {
    return false;
  }
  size_t i = 0;
  for (const auto& exp : expected) {
    if (exp.has_value() && errorChain_->args[i] != *exp) {
      return false;
    }
    ++i;
  }
  return true;
}

bool Checker::isTypeDerivedFrom(Type* source, Type* target) {
  if (core::hasFlag(source->flags, TypeFlags::Union)) {
    return std::ranges::all_of(source->types(), [&](Type* t) { return isTypeDerivedFrom(t, target); });
  }
  if (core::hasFlag(target->flags, TypeFlags::Union)) {
    return std::ranges::any_of(target->types(), [&](Type* t) { return isTypeDerivedFrom(source, t); });
  }
  if (core::hasFlag(source->flags, TypeFlags::Intersection)) {
    return std::ranges::any_of(source->types(), [&](Type* t) { return isTypeDerivedFrom(t, target); });
  }
  if (core::hasFlag(source->flags, TypeFlags::InstantiableNonPrimitive)) {
    Type* constraint = getBaseConstraintOfType(source);
    if (constraint == nullptr) {
      constraint = unknownType_;
    }
    return isTypeDerivedFrom(constraint, target);
  }
  if (isEmptyAnonymousObjectType(target)) {
    return core::hasFlag(source->flags, TypeFlags::Object | TypeFlags::NonPrimitive);
  }
  if (target == globalObjectType_) {
    return core::hasFlag(source->flags, TypeFlags::Object | TypeFlags::NonPrimitive) &&
           !isEmptyAnonymousObjectType(source);
  }
  if (target == globalFunctionType_) {
    return core::hasFlag(source->flags, TypeFlags::Object) && isFunctionObjectType(source);
  }
  return hasBaseType(source, getTargetType(target)) ||
         (isArrayType(target) && !isReadonlyArrayType(target) && isTypeDerivedFrom(source, globalReadonlyArrayType_));
}

bool Checker::isDistributionDependent(ConditionalRoot* root) {
  return root->isDistributive &&
         (isTypeParameterPossiblyReferenced(root->checkType, root->node->asConditionalTypeNode()->trueType) ||
          isTypeParameterPossiblyReferenced(root->checkType, root->node->asConditionalTypeNode()->falseType));
}

}  // namespace tspp::checker
