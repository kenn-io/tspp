#include "checker/prelude.hpp"

#include "checker/checker.hpp"
#include "core/assert.hpp"

namespace tspp::checker {
namespace {

void hashMix(uint64_t& h, uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); }

void hashPtr(uint64_t& h, const void* p) { hashMix(h, reinterpret_cast<uintptr_t>(p)); }

void materializeMemberLayout(core::Arena& arena, MemberLayout* layout) {
  if (layout != nullptr && layout->layoutProperties.empty() && ast::symbolTableSize(layout->members) != 0) {
    size_t n = layout->members->size();
    std::span<ast::Symbol*> arr = arena.makeArray<ast::Symbol*>(n);
    for (size_t i = 0; i < n; ++i) {
      arr[i] = layout->members->symbolAt(i);
    }
    layout->layoutProperties = arr;
  }
}

}  // namespace

std::unique_ptr<CheckerPrelude> CheckerPrelude::build(CheckerHost& host) {
  auto prelude = std::unique_ptr<CheckerPrelude>(new CheckerPrelude());
  prelude->checker_ = Checker::createPrelude(host, prelude->types_, prelude->signatures_);
  if (!prelude->checker_->inferenceContextStorage_.empty() || !prelude->checker_->inferenceInfoStorage_.empty()) {
    return nullptr;
  }
  prelude->freeze();
  return prelude;
}

CheckerPrelude::~CheckerPrelude() = default;

uint32_t CheckerPrelude::preludeUid() const { return checker_->localUid_; }
uint32_t CheckerPrelude::typeCount() const { return checker_->typeCount_; }
uint32_t CheckerPrelude::signatureCount() const { return checker_->signatureCount_; }

void CheckerPrelude::freeze() {
  // In store mode every task shares the prelude's lazy fields as it shares every other type's, so they are written in
  // place rather than into per-checker overlays.
  bool shared = checker_->program_.storeSharesPrelude();
  shared_ = shared;
  TSPP_ASSERT(types_.size() == static_cast<size_t>(checker_->typeCount_), "prelude type tracking mismatch");
  TSPP_ASSERT(signatures_.size() == static_cast<size_t>(checker_->signatureCount_),
              "prelude signature tracking mismatch");
  TSPP_ASSERT(checker_->deferredDiagnosticCallbacks_.empty(), "prelude deferred diagnostics must be materialized");
  TSPP_ASSERT(checker_->inferenceContextStorage_.empty(), "prelude must not contain live inference contexts");
  TSPP_ASSERT(checker_->inferenceInfoStorage_.empty(), "prelude must not contain live inference infos");

  if (checker_->enumNumberIndexInfo_ != nullptr) {
    indexInfos_.insert(checker_->enumNumberIndexInfo_);
  }
  if (checker_->anyBaseTypeIndexInfo_ != nullptr) {
    indexInfos_.insert(checker_->anyBaseTypeIndexInfo_);
  }
  objectFlags_.assign(static_cast<size_t>(checker_->typeCount_) + 1, ObjectFlags::None);
  for (Type* t : types_) {
    TSPP_ASSERT(t != nullptr && t->id <= checker_->typeCount_, "prelude type id out of range");
    t->overlayBits = shared ? 0 : Type::kPreludeOverlay;
    objectFlags_[t->id] = t->allObjectFlags();
    if (auto* s = t->asStructuredType(); s != nullptr && s->extra != nullptr) {
      for (const IndexInfo* info : s->extra->indexInfos) {
        if (info != nullptr) {
          indexInfos_.insert(info);
        }
      }
    }
    if (auto* r = t->asTypeReference(); r != nullptr && r->lazy != nullptr) {
      materializeMemberLayout(checker_->arena_, r->lazy->layout);
    }
    if (auto* iface = t->asInterfaceType(); iface != nullptr) {
      for (const IndexInfo* info : iface->declaredIndexInfos) {
        if (info != nullptr) {
          indexInfos_.insert(info);
        }
      }
    }
    if (t->kind == TypeKind::Conditional) {
      if (const ConditionalRoot* root = t->asConditionalType()->root; root != nullptr) {
        conditionalRoots_.insert(root);
      }
    }
  }
  for (Signature* s : signatures_) {
    TSPP_ASSERT(s != nullptr && s->id <= checker_->signatureCount_, "prelude signature id out of range");
    if (!shared) {
      s->flags |= SignatureFlags::Prelude;
    }
  }
  checker_->interns_->memberLayoutCache_.forEach(
      [&](const CacheHashKey&, MemberLayout* layout) { materializeMemberLayout(checker_->arena_, layout); });
}

uint64_t CheckerPrelude::snapshotHash() const {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (Type* t : types_) {
    hashMix(h, static_cast<uint64_t>(t->flags));
    hashMix(h, static_cast<uint64_t>(t->allObjectFlags()));
    hashMix(h, t->id);
    hashMix(h, static_cast<uint64_t>(t->kind));
    hashPtr(h, t->symbol);
    hashPtr(h, t->alias);
    if (t->kind == TypeKind::Literal) {
      auto* lit = t->asLiteralType();
      hashPtr(h, lit->freshType);
      hashPtr(h, lit->regularType);
    }
    if (auto* c = t->asConstrainedType(); c != nullptr) {
      hashPtr(h, c->resolvedBaseConstraint);
    }
    if (auto* s = t->asStructuredType(); s != nullptr) {
      hashPtr(h, s->members);
      hashPtr(h, s->properties.data());
      hashMix(h, s->properties.size());
      for (ast::Symbol* prop : s->properties) {
        hashPtr(h, prop);
      }
      hashPtr(h, s->extra);
      if (s->extra != nullptr) {
        hashPtr(h, s->extra->signatures.data());
        hashMix(h, s->extra->signatures.size());
        hashMix(h, static_cast<uint64_t>(s->extra->callSignatureCount));
        hashPtr(h, s->extra->indexInfos.data());
        hashMix(h, s->extra->indexInfos.size());
        hashPtr(h, s->extra->objectTypeWithoutAbstractConstructSignatures);
      }
    }
    if (auto* o = t->asObjectType(); o != nullptr) {
      hashPtr(h, o->instantiations);
      if (o->instantiations != nullptr) {
        hashMix(h, o->instantiations->size());
      }
    }
    if (auto* r = t->asTypeReference(); r != nullptr) {
      hashPtr(h, r->resolvedTypeArguments.data());
      hashMix(h, r->resolvedTypeArguments.size());
      hashPtr(h, r->lazy);
      if (r->lazy != nullptr) {
        hashPtr(h, r->lazy->layout);
        if (r->lazy->layout != nullptr) {
          hashPtr(h, r->lazy->layout->layoutProperties.data());
          hashMix(h, r->lazy->layout->layoutProperties.size());
        }
        hashMix(h, static_cast<uint64_t>(r->lazy->propertiesResolved));
      }
    }
    if (auto* iface = t->asInterfaceType(); iface != nullptr) {
      hashPtr(h, iface->thisType);
      hashMix(h, static_cast<uint64_t>(iface->baseTypesResolved));
      hashMix(h, static_cast<uint64_t>(iface->declaredMembersResolved));
      hashPtr(h, iface->resolvedBaseConstructorType);
      hashPtr(h, iface->resolvedBaseTypes.data());
      hashMix(h, iface->resolvedBaseTypes.size());
      hashPtr(h, iface->declaredMembers);
      hashMix(h, iface->declaredCallSignatures.size());
      hashMix(h, iface->declaredConstructSignatures.size());
      hashMix(h, iface->declaredIndexInfos.size());
    }
    if (auto* uo = t->asUnionOrIntersectionType(); uo != nullptr) {
      hashPtr(h, uo->propertyCache);
      if (uo->propertyCache != nullptr) {
        hashMix(h, uo->propertyCache->size());
      }
      hashPtr(h, uo->propertyCacheWithoutFunctionPropertyAugment);
      if (uo->propertyCacheWithoutFunctionPropertyAugment != nullptr) {
        hashMix(h, uo->propertyCacheWithoutFunctionPropertyAugment->size());
      }
      hashPtr(h, uo->resolvedProperties.data());
      hashMix(h, uo->resolvedProperties.size());
    }
    if (t->kind == TypeKind::Union) {
      auto* u = t->asUnionType();
      hashPtr(h, u->resolvedReducedType);
      hashPtr(h, u->regularType);
      hashMix(h, u->keyPropertyName.size());
      hashPtr(h, u->constituentMap);
      if (u->constituentMap != nullptr) {
        hashMix(h, u->constituentMap->size());
      }
    } else if (t->kind == TypeKind::Intersection) {
      auto* inter = t->asIntersectionType();
      hashPtr(h, inter->resolvedApparentType);
      hashPtr(h, inter->uniqueLiteralFilledInstantiation);
    } else if (t->kind == TypeKind::TypeParameter) {
      auto* tp = t->asTypeParameter();
      hashPtr(h, tp->constraint);
      hashPtr(h, tp->resolvedDefaultType);
      hashPtr(h, tp->distributedType);
    } else if (t->kind == TypeKind::Mapped) {
      auto* m = t->asMappedType();
      hashPtr(h, m->typeParameter);
      hashPtr(h, m->constraintType);
      hashPtr(h, m->nameType);
      hashPtr(h, m->templateType);
      hashPtr(h, m->modifiersType);
      hashPtr(h, m->resolvedApparentType);
      hashMix(h, static_cast<uint64_t>(m->containsError));
    } else if (t->kind == TypeKind::IndexedAccess) {
      hashPtr(h, t->asIndexedAccessType()->resolvedConstraint);
    } else if (t->kind == TypeKind::Conditional) {
      auto* cond = t->asConditionalType();
      hashPtr(h, cond->resolvedTrueType);
      hashPtr(h, cond->resolvedFalseType);
      hashPtr(h, cond->resolvedInferredTrueType);
      hashPtr(h, cond->resolvedDefaultConstraint);
      hashPtr(h, cond->resolvedConstraintOfDistributive);
      hashPtr(h, cond->combinedMapper);
      if (cond->root != nullptr && cond->root->instantiations != nullptr) {
        hashMix(h, cond->root->instantiations->size());
      }
    } else if (t->kind == TypeKind::EvolvingArray) {
      hashPtr(h, t->asEvolvingArrayType()->finalArrayType);
    }
  }
  for (Signature* s : signatures_) {
    hashMix(h, s->id);
    hashMix(h, static_cast<uint64_t>(s->flags));
    hashMix(h, static_cast<uint64_t>(s->resolvedMinArgumentCount));
    hashPtr(h, s->resolvedReturnType);
    hashPtr(h, s->extra);
    if (s->extra != nullptr) {
      hashPtr(h, s->extra->typeParameters.data());
      hashMix(h, s->extra->typeParameters.size());
      hashPtr(h, s->extra->thisParameter);
      hashPtr(h, s->extra->resolvedTypePredicate);
      hashPtr(h, s->extra->isolatedSignatureType);
      hashPtr(h, s->extra->composite);
    }
  }
  for (const IndexInfo* info : indexInfos_) {
    hashPtr(h, info);
    hashPtr(h, info->indexSymbol);
  }
  checker_->interns_->memberLayoutCache_.forEach([&](const CacheHashKey&, const MemberLayout* layout) {
    hashPtr(h, layout);
    if (layout != nullptr) {
      hashPtr(h, layout->layoutProperties.data());
      hashMix(h, layout->layoutProperties.size());
    }
  });
  if (checker_->globals_ != nullptr) {
    hashMix(h, checker_->globals_->size());
    for (size_t i = 0; i < checker_->globals_->size(); ++i) {
      const ast::Symbol* sym = checker_->globals_->symbolAt(i);
      hashPtr(h, sym);
      if (sym != nullptr) {
        hashMix(h, static_cast<uint64_t>(sym->flags()));
        hashMix(h, static_cast<uint64_t>(sym->checkFlags()));
        hashPtr(h, sym->parent());
        hashPtr(h, sym->valueDeclaration());
        hashMix(h, sym->declarations().size());
        hashMix(h, ast::symbolTableSize(sym->members()));
        hashMix(h, ast::symbolTableSize(sym->exports()));
      }
    }
  }
  return h;
}

}  // namespace tspp::checker
