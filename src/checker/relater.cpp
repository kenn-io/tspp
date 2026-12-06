// Port of tsc/internal/checker/relater.go (core type relation engine + primitive/literal/union relations).

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "core/core.hpp"
#include "diagnostics/messages.gen.hpp"

namespace tspp::checker {

struct ErrorChain {
  ErrorChain* next = nullptr;
  const diagnostics::Message* message = nullptr;
  std::vector<std::string> args;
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
    expandingFlags_ = ExpandingFlags::None;
    overflow_ = false;
    relationCount_ = 0;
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
  ExpandingFlags expandingFlags_ = ExpandingFlags::None;
  bool overflow_ = false;
  int64_t relationCount_ = 0;
  Relater* next_ = nullptr;
};

void RelaterDeleter::operator()(Relater* r) const { delete r; }

Checker::~Checker() = default;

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

CacheHashKey getSimpleRelationKey(Type* source, Type* target, IntersectionState intersectionState, bool isIdentity) {
  if (isIdentity && source->id > target->id) {
    std::swap(source, target);
  }
  KeyBuilder b;
  b.writeByte('s');
  b.writeType(source);
  b.writeType(target);
  b.writeUint32(static_cast<uint32_t>(intersectionState));
  return b.hash();
}

bool isConversionOrInterfaceImplementationMessage(const diagnostics::Message* message) {
  return message ==
             &diagnostics::
                 Conversion_of_type_0_to_type_1_may_be_a_mistake_because_neither_type_sufficiently_overlaps_with_the_other_If_this_was_intentional_convert_the_expression_to_unknown_first ||
         message == &diagnostics::Class_0_incorrectly_implements_interface_1 ||
         message == &diagnostics::Interface_0_incorrectly_extends_interface_1;
}

}  // namespace

bool Checker::isTypeIdenticalTo(Type* source, Type* target) {
  return isTypeRelatedTo(source, target, &identityRelation_);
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
    CacheHashKey id = getSimpleRelationKey(source, target, IntersectionState::None, relation == &identityRelation_);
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

bool Checker::isSimpleTypeRelatedTo(Type* source, Type* target, Relation* relation) {
  if ((source->flags & ~TypeFlags::StructuredOrInstantiable) == TypeFlags::None &&
      (target->flags & ~(TypeFlags::StructuredOrInstantiable & ~TypeFlags::Union)) == TypeFlags::None) {
    return false;
  }
  return isSimpleTypeRelatedToWorker(source, target, relation);
}

bool Checker::isSimpleTypeRelatedToWorker(Type* source, Type* target, Relation* relation) {
  TypeFlags s = source->flags;
  TypeFlags t = target->flags;
  if (s == t && (s == (TypeFlags::NumberLiteral | TypeFlags::EnumLiteral) ||
                 s == (TypeFlags::StringLiteral | TypeFlags::EnumLiteral))) {
    if (source->asLiteralType()->value != target->asLiteralType()->value) {
      return false;
    }
    if (source->symbol == target->symbol) {
      return true;
    }
    recordNotPorted("isEnumTypeRelatedTo");
    return false;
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
      source->symbol->name() == target->symbol->name()) {
    if (source->symbol == target->symbol) {
      return true;
    }
    recordNotPorted("isEnumTypeRelatedTo");
    return false;
  }
  if (core::hasFlag(s, TypeFlags::EnumLiteral) && core::hasFlag(t, TypeFlags::EnumLiteral)) {
    if (core::hasFlag(s, TypeFlags::Union) && core::hasFlag(t, TypeFlags::Union)) {
      if (source->symbol == target->symbol) {
        return true;
      }
      recordNotPorted("isEnumTypeRelatedTo");
      return false;
    }
    if (core::hasFlag(s, TypeFlags::Literal) && core::hasFlag(t, TypeFlags::Literal) &&
        source->asLiteralType()->value == target->asLiteralType()->value) {
      if (source->symbol == target->symbol) {
        return true;
      }
      recordNotPorted("isEnumTypeRelatedTo");
      return false;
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
  r->relationCount_ = (16'000'000 - static_cast<int64_t>(relation->size())) / 8;
  Ternary result = r->isRelatedToEx(source, target, RecursionFlags::Both, errorNode != nullptr /*reportErrors*/,
                                    headMessage, IntersectionState::None);
  if (r->overflow_) {
    CacheHashKey id = getSimpleRelationKey(source, target, IntersectionState::None, relation == &identityRelation_);
    relation->set(id, RelationComparisonResult::Failed | RelationComparisonResult::ComplexityOverflow);
    ast::Node* node = errorNode != nullptr ? errorNode : currentNode_;
    reportDiagnostic(newDiagnosticForNode(node, diagnostics::Excessive_complexity_comparing_types_0_and_1,
                                          {typeToString(source), typeToString(target)}),
                     diagnosticOutput);
  } else if (r->errorChain_ != nullptr) {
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
  if (node == nullptr || core::hasFlag(target->flags, TypeFlags::Conditional)) {
    return false;
  }
  if (compilerOptions_.noCheck == core::Tristate::True) {
    return false;
  }
  if (source != emptyObjectType_ && source != emptyTypeLiteralType_ && source != unknownEmptyObjectType_ &&
      core::hasFlag(source->flags, TypeFlags::Object | TypeFlags::Intersection | TypeFlags::Instantiable)) {
    recordNotPorted("elaborateDidYouMeanToCallOrConstruct");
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
    case ast::Kind::ArrayLiteralExpression:
    case ast::Kind::ArrowFunction:
    case ast::Kind::JsxAttributes:
      recordNotPorted("elaborateError");
      return false;
    default:
      break;
  }
  return false;
}

std::pair<std::string, std::string> Checker::getTypeNamesForErrorDisplay(Type* left, Type* right) {
  std::string leftStr = typeToString(left);
  std::string rightStr = typeToString(right);
  if (leftStr == rightStr) {
    leftStr = getTypeNameForErrorDisplay(left);
    rightStr = getTypeNameForErrorDisplay(right);
  }
  return {std::move(leftStr), std::move(rightStr)};
}

std::string Checker::getTypeNameForErrorDisplay(Type* t) {
  return typeToStringEx(t, nullptr /*enclosingDeclaration*/, TypeFormatFlags::UseFullyQualifiedType);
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
    recordNotPorted("typeCouldHaveTopLevelSingletonTypes.instantiable");
  }
  return isUnitType(t) || core::hasFlag(t->flags, TypeFlags::TemplateLiteral | TypeFlags::StringMapping);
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
    if ((relation_ == &c_->comparableRelation_ && !core::hasFlag(originalTarget->flags, TypeFlags::Never) &&
         c_->isSimpleTypeRelatedTo(originalTarget, originalSource, relation_)) ||
        c_->isSimpleTypeRelatedTo(originalSource, originalTarget, relation_)) {
      return Ternary::True;
    }
    if (reportErrors) {
      reportErrorResults(originalSource, originalTarget, originalSource, originalTarget, headMessage);
    }
    return Ternary::False;
  }
  if (core::hasFlag(originalTarget->flags, TypeFlags::TemplateLiteral) && relation_ != &c_->identityRelation_) {
    c_->recordNotPorted("isDefinitelyNotRelatedToTemplateLiteral");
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
  if (core::hasFlag(source->flags, TypeFlags::TypeParameter)) {
    c_->recordNotPorted("relater.typeParameter");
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
  if ((relation_ == &c_->comparableRelation_ && !core::hasFlag(target->flags, TypeFlags::Never) &&
       c_->isSimpleTypeRelatedTo(target, source, relation_)) ||
      c_->isSimpleTypeRelatedTo(source, target, relation_)) {
    return Ternary::True;
  }
  if (core::hasFlag(source->flags, TypeFlags::StructuredOrInstantiable) ||
      core::hasFlag(target->flags, TypeFlags::StructuredOrInstantiable)) {
    if (!core::hasFlag(intersectionState, IntersectionState::Target) && isObjectLiteralType(source) &&
        core::hasFlag(source->objectFlags, ObjectFlags::FreshLiteral)) {
      c_->recordNotPorted("hasExcessProperties");
    }
    bool targetIsCanonicalEmptyObject =
        target == c_->emptyObjectType_ || target == c_->emptyTypeLiteralType_ || target == c_->unknownEmptyObjectType_;
    if ((relation_ != &c_->comparableRelation_ || isUnitType(source)) &&
        !core::hasFlag(intersectionState, IntersectionState::Target) &&
        core::hasFlag(source->flags, TypeFlags::Primitive | TypeFlags::Object | TypeFlags::Intersection) &&
        source != c_->globalObjectType_ && core::hasFlag(target->flags, TypeFlags::Object | TypeFlags::Intersection) &&
        !targetIsCanonicalEmptyObject) {
      c_->recordNotPorted("isWeakType");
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
    if (core::hasFlag(source->objectFlags, ObjectFlags::FreshLiteral) && isObjectLiteralType(source)) {
      c_->recordNotPorted("getRegularTypeOfObjectLiteral");
    }
    return typeRelatedToSomeType(source, target,
                                 reportErrors && !core::hasFlag(source->flags, TypeFlags::Primitive) &&
                                     !core::hasFlag(target->flags, TypeFlags::Primitive),
                                 intersectionState);
  }
  if (core::hasFlag(target->flags, TypeFlags::Intersection)) {
    return typeRelatedToEachType(source, target, reportErrors, IntersectionState::Target);
  }
  if (relation_ == &c_->comparableRelation_ && core::hasFlag(target->flags, TypeFlags::Primitive)) {
    for (Type* t : source->types()) {
      if (core::hasFlag(t->flags, TypeFlags::Instantiable)) {
        c_->recordNotPorted("unionOrIntersectionRelatedTo.comparableIntersection");
        break;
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
      Type* alternateForm = (source == lit->regularType) ? lit->freshType : lit->regularType;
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
  }
  for (Type* t : targetTypes) {
    Ternary related =
        isRelatedToEx(source, t, RecursionFlags::Target, false /*reportErrors*/, nullptr, intersectionState);
    if (related != Ternary::False) {
      return related;
    }
  }
  if (reportErrors) {
    if (core::hasFlag(source->flags, TypeFlags::Object)) {
      for (Type* t : targetTypes) {
        if (core::hasFlag(t->flags, TypeFlags::Object)) {
          c_->recordNotPorted("getBestMatchingType");
          break;
        }
      }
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
    return Ternary::False;
  }
  CacheHashKey id = getSimpleRelationKey(source, target, intersectionState, relation_ == &c_->identityRelation_);
  if (RelationComparisonResult entry = relation_->get(id); entry != RelationComparisonResult::None) {
    if (reportErrors && core::hasFlag(entry, RelationComparisonResult::Failed) &&
        !core::hasFlag(entry, RelationComparisonResult::Overflow)) {
      // Re-run to produce error chain.
    } else {
      c_->reliabilityFlags_ |=
          entry & (RelationComparisonResult::ReportsUnmeasurable | RelationComparisonResult::ReportsUnreliable);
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
  if (maybeKeysSet_.contains(id)) {
    return Ternary::Maybe;
  }
  if (sourceStack_.size() == 100 || targetStack_.size() == 100) {
    return Ternary::Maybe;
  }
  size_t maybeStart = maybeKeys_.size();
  maybeKeys_.push_back(id);
  maybeKeysSet_.insert(id);
  ExpandingFlags saveExpandingFlags = expandingFlags_;
  if (core::hasFlag(recursionFlags, RecursionFlags::Source)) {
    sourceStack_.push_back(source);
  }
  if (core::hasFlag(recursionFlags, RecursionFlags::Target)) {
    targetStack_.push_back(target);
  }
  RelationComparisonResult saveReliabilityFlags = c_->reliabilityFlags_;
  c_->reliabilityFlags_ = RelationComparisonResult::None;
  Ternary result = structuredTypeRelatedTo(source, target, reportErrors, intersectionState);
  RelationComparisonResult propagatingVarianceFlags = c_->reliabilityFlags_;
  c_->reliabilityFlags_ |= saveReliabilityFlags;
  if (core::hasFlag(recursionFlags, RecursionFlags::Source)) {
    sourceStack_.pop_back();
  }
  if (core::hasFlag(recursionFlags, RecursionFlags::Target)) {
    targetStack_.pop_back();
  }
  expandingFlags_ = saveExpandingFlags;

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
      resetMaybeStack(result == Ternary::True || result == Ternary::Maybe);
    }
  } else {
    relation_->set(id, RelationComparisonResult::Failed | propagatingVarianceFlags);
    --relationCount_;
    resetMaybeStack(false);
  }
  return result;
}

Ternary Relater::structuredTypeRelatedTo(Type* source, Type* target, bool reportErrors,
                                         IntersectionState intersectionState) {
  if (relation_ == &c_->identityRelation_) {
    if (core::hasFlag(source->flags, TypeFlags::UnionOrIntersection)) {
      Ternary result = eachTypeRelatedToSomeType(source, target);
      if (result != Ternary::False) {
        result &= eachTypeRelatedToSomeType(target, source);
      }
      return result;
    }
    if (core::hasFlag(source->flags, TypeFlags::TemplateLiteral)) {
      auto* s = source->asTemplateLiteralType();
      auto* t = target->asTemplateLiteralType();
      if (s->texts.size() == t->texts.size() && std::equal(s->texts.begin(), s->texts.end(), t->texts.begin())) {
        Ternary result = Ternary::True;
        for (size_t i = 0; i < s->types.size(); ++i) {
          result &= isRelatedTo(s->types[i], t->types[i], RecursionFlags::Both, false /*reportErrors*/);
          if (result == Ternary::False) {
            return Ternary::False;
          }
        }
        return result;
      }
      return Ternary::False;
    }
    if (!core::hasFlag(source->flags, TypeFlags::Object)) {
      c_->recordNotPorted("structuredTypeRelatedTo.identity");
      return Ternary::False;
    }
    bool sourceIsCanonicalEmptyObject =
        source == c_->emptyObjectType_ || source == c_->emptyTypeLiteralType_ || source == c_->unknownEmptyObjectType_;
    bool targetIsCanonicalEmptyObject =
        target == c_->emptyObjectType_ || target == c_->emptyTypeLiteralType_ || target == c_->unknownEmptyObjectType_;
    if (sourceIsCanonicalEmptyObject && targetIsCanonicalEmptyObject) {
      return Ternary::True;
    }
    c_->recordNotPorted("structuredTypeRelatedTo.object");
    return Ternary::False;
  }

  if (core::hasFlag(source->flags, TypeFlags::UnionOrIntersection) ||
      core::hasFlag(target->flags, TypeFlags::UnionOrIntersection)) {
    Ternary result = unionOrIntersectionRelatedTo(source, target, reportErrors, intersectionState);
    if (result != Ternary::False) {
      return result;
    }
    bool sourceIsCanonicalEmptyObject =
        source == c_->emptyObjectType_ || source == c_->emptyTypeLiteralType_ || source == c_->unknownEmptyObjectType_;
    bool needsStructuralFallback =
        core::hasFlag(source->flags, TypeFlags::Instantiable) ||
        (core::hasFlag(source->flags, TypeFlags::Object) && !sourceIsCanonicalEmptyObject &&
         core::hasFlag(target->flags, TypeFlags::Union)) ||
        (core::hasFlag(source->flags, TypeFlags::Intersection) &&
         core::hasFlag(target->flags, TypeFlags::Object | TypeFlags::Union | TypeFlags::Instantiable));
    if (!needsStructuralFallback) {
      return Ternary::False;
    }
  }

  if (target == c_->emptyObjectType_ || target == c_->emptyTypeLiteralType_ || target == c_->unknownEmptyObjectType_) {
    if (core::hasFlag(source->flags, TypeFlags::StringLike | TypeFlags::NumberLike | TypeFlags::BigIntLike |
                                         TypeFlags::BooleanLike | TypeFlags::ESSymbolLike | TypeFlags::NonPrimitive |
                                         TypeFlags::Object)) {
      return Ternary::True;
    }
    if (core::hasFlag(source->flags, TypeFlags::Nullable | TypeFlags::Void | TypeFlags::Unknown)) {
      return Ternary::False;
    }
  }

  c_->recordNotPorted("structuredTypeRelatedTo");
  return Ternary::False;
}

void Relater::reportErrorResults(Type* originalSource, Type* originalTarget, Type* source, Type* target,
                                 const diagnostics::Message* headMessage) {
  if (originalSource->alias != nullptr) {
    source = originalSource;
  }
  if (originalTarget->alias != nullptr) {
    target = originalTarget;
  }
  if (core::hasFlag(source->flags, TypeFlags::Object) && core::hasFlag(target->flags, TypeFlags::Primitive)) {
    tryElaborateErrorsForPrimitivesAndObjects(source, target);
  } else if (source->symbol != nullptr && core::hasFlag(source->flags, TypeFlags::Object) &&
             c_->globalObjectType_ == source) {
    reportError(
        &diagnostics::The_Object_type_is_assignable_to_very_few_other_types_Did_you_mean_to_use_the_any_type_instead);
  }
  reportRelationError(headMessage, source, target);
}

void Relater::tryElaborateErrorsForPrimitivesAndObjects(Type* source, Type* target) {
  if ((source == c_->globalStringType_ && target == c_->stringType_) ||
      (source == c_->globalNumberType_ && target == c_->numberType_) ||
      (source == c_->globalBooleanType_ && target == c_->booleanType_)) {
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
  if (message == nullptr) {
    if (relation_ == &c_->comparableRelation_) {
      message = &diagnostics::Type_0_is_not_comparable_to_type_1;
    } else if (sourceType == targetType) {
      message = &diagnostics::
                    Type_0_is_not_assignable_to_type_1_Two_different_types_with_this_name_exist_but_they_are_unrelated;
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

}  // namespace tspp::checker
