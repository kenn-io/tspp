// Not in tsgo. A conditional type that picks one member of a union by its tag, such as
//
//   type BodyOf<M, Tag extends string> = M extends Message<Tag, infer Body> ? Body : never;
//
// is typically instantiated for every tag, and each instantiation is distributed over every member: n * n inferences
// and comparisons. All but n of them end at two different string literals, and what they do before that does not depend
// on the tag. So a checker evaluates each member that does not match twice, not n times.
//
// The idea, and counting the instantiations of a skipped member, come from Bun's checker
// (src/sema/check/tag_filter.rs).

#include <algorithm>
#include <optional>
#include <vector>

#include "checker/checker.hpp"

namespace tspp::checker {

namespace {

// Skipped members add to instantiationCount_ what they added before. In rare cases they would add slightly more or less
// now (15 in a million on a large project), so past this count every member is evaluated and the limit of 5,000,000 is
// reached by real instantiations.
constexpr uint32_t kMostInstantiations = 4'500'000;

}  // namespace

// The filter that root is under mapper. Resolves nothing, so it may miss one until an evaluation has.
//
// Two instantiations of one generic type are compared by the variances of its parameters. If those decide alone (no
// structural fallback), a tag that is not independent decides the comparison: no two string literals are related.
std::optional<Checker::TagFilter> Checker::getTagFilter(ConditionalRoot* root, TypeMapper* mapper) {
  if (isBuildingPrelude_ || !varianceStack_.empty() ||
      ast::skipTypeParentheses(root->node->asConditionalTypeNode()->falseType)->kind != ast::Kind::NeverKeyword) {
    return std::nullopt;
  }
  Type* extendsType = root->extendsType;
  if (!core::hasFlag(extendsType->flags, TypeFlags::Object) ||
      !core::hasFlag(extendsType->objectFlags, ObjectFlags::Reference) || extendsType->alias != nullptr ||
      isTupleType(extendsType) || isArrayType(extendsType)) {
    return std::nullopt;
  }
  if (extendsType->asTypeReference()->node != nullptr &&
      resolvedTypeArguments(extendsType->asTypeReference()).empty()) {
    return std::nullopt;
  }
  Type* target = extendsType->target();
  const VarianceLinks* links = varianceLinks_.tryGet(target->symbol);
  if (links == nullptr) {
    return std::nullopt;
  }
  // Another store-mode task may still be computing them.
  if (shareInstantiationMaps_ && links->state.load(std::memory_order_acquire) != VarianceLinks::kComplete) {
    return std::nullopt;
  }
  if (!links->computed || links->variances.empty()) {
    return std::nullopt;
  }
  std::span<VarianceFlags const> variances = links->variances;
  std::span<Type* const> arguments = getTypeArguments(extendsType);
  if (arguments.size() < variances.size() || std::ranges::any_of(variances, [](VarianceFlags v) {
        return core::hasFlag(v, VarianceFlags::AllowsStructuralFallback);
      })) {
    return std::nullopt;
  }

  std::optional<TagFilter> filter;
  std::vector<Type*> inferred;
  // Whether a type argument other than the tag stays the same under every mapper: only the member decides what is
  // inferred for it. Nor may it become void, which permits a structural comparison (see hasCovariantVoidArgument): a
  // parameter that occurs once does so where the member's argument is void, or where its constraint is and the argument
  // does not satisfy it.
  auto isIndependentOfMapper = [&](auto& self, Type* t) -> bool {
    if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
      if (std::ranges::find(root->inferTypeParameters, t) == root->inferTypeParameters.end() ||
          std::ranges::find(inferred, t) != inferred.end()) {
        return false;
      }
      inferred.push_back(t);
      Type* constraint = typeParameterConstraint(t->asTypeParameter());
      return constraint != nullptr && !core::hasFlag(constraint->flags, TypeFlags::Void) &&
             !couldContainTypeVariables(constraint);
    }
    if (!couldContainTypeVariables(t)) {
      return !core::hasFlag(t->flags, TypeFlags::Void);
    }
    return core::hasFlag(t->flags, TypeFlags::Object) && core::hasFlag(t->objectFlags, ObjectFlags::Reference) &&
           t->asTypeReference()->node == nullptr &&
           std::ranges::all_of(getTypeArguments(t), [&](Type* argument) { return self(self, argument); });
  };
  for (size_t i = 0; i < variances.size(); i++) {
    Type* argument = arguments[i];
    if (!filter.has_value() && core::hasFlag(argument->flags, TypeFlags::TypeParameter) &&
        std::ranges::find(root->outerTypeParameters, argument) != root->outerTypeParameters.end() &&
        (variances[i] & VarianceFlags::VarianceMask) != VarianceFlags::Independent) {
      if (Type* tag = mapper->map(*this, argument); tag->flags == TypeFlags::StringLiteral) {
        filter = TagFilter{root, target, i, getRegularTypeOfLiteralType(tag)};
        continue;
      }
    }
    if (!isIndependentOfMapper(isIndependentOfMapper, argument)) {
      return std::nullopt;
    }
  }
  return filter;
}

// Returns evaluate(member), which is the conditional type for one member of the union.
Type* Checker::filterByTag(const TagFilter& filter, Type* member, core::FunctionRef<Type*(Type*)> evaluate) {
  // The depth and the active mappers decide what is cached already, and whether an evaluation reaches the depth limit.
  FilteredMemberKey key{.root = filter.root,
                        .member = member,
                        .depth = static_cast<uint32_t>(instantiationStack_.size()),
                        .activeMappers = static_cast<uint32_t>(activeMappers_.size())};
  auto known = membersFilteredByTag_.find(key);
  bool seen = known != membersFilteredByTag_.end();
  if (seen && known->second.instantiations != 0 && known->second.tag != filter.tag &&
      instantiationCount_ + known->second.instantiations < kMostInstantiations) {
    instantiationCount_ += known->second.instantiations;
    totalInstantiationCount_ += known->second.instantiations;
    if (known->second.clearsMapperCaches) {
      clearActiveMapperCaches();
    }
    return neverType_;
  }
  uint32_t before = instantiationCount_;
  uint32_t clearsBefore = activeMapperCacheClears_;
  Type* result = evaluate(member);
  if (result != neverType_ || instantiationCount_ <= before || !core::hasFlag(member->flags, TypeFlags::Object) ||
      !core::hasFlag(member->objectFlags, ObjectFlags::Reference) || member->target() != filter.target) {
    return result;
  }
  std::span<Type* const> arguments = getTypeArguments(member);
  Type* tag = arguments[filter.position];
  if (tag->flags != TypeFlags::StringLiteral || getRegularTypeOfLiteralType(tag) == filter.tag ||
      std::ranges::any_of(arguments, [](Type* t) { return core::hasFlag(t->flags, TypeFlags::Void); })) {
    return result;
  }
  membersFilteredByTag_[key] = FilteredMember{.tag = getRegularTypeOfLiteralType(tag),
                                              .instantiations = seen ? instantiationCount_ - before : 0,
                                              .clearsMapperCaches = activeMapperCacheClears_ != clearsBefore};
  return result;
}

}  // namespace tspp::checker
