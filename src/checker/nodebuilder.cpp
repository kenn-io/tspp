// Go checker/nodebuilder.go: the node builder's entry points.

#include "checker/nodebuilder.hpp"

#include "ast/utilities.hpp"
#include "checker/checker.hpp"

namespace tspp::checker {

uint64_t CompositeSymbolIdentityHash::operator()(const CompositeSymbolIdentity& k) const {
  uint64_t h = ankerl::unordered_dense::detail::hash_impl::mix(reinterpret_cast<uintptr_t>(k.symbol),
                                                               reinterpret_cast<uintptr_t>(k.node));
  return ankerl::unordered_dense::detail::hash_impl::mix(h, k.isConstructorNode ? 1 : 2);
}

uint64_t CompositeTypeCacheIdentityHash::operator()(const CompositeTypeCacheIdentity& k) const {
  uint64_t h = ankerl::unordered_dense::detail::hash_impl::mix(
      k.typeId, (uint64_t{static_cast<uint32_t>(k.flags)} << 32) | static_cast<uint32_t>(k.internalFlags));
  return ankerl::unordered_dense::detail::hash_impl::mix(h, k.inferTypeParameters.lo ^ k.inferTypeParameters.hi);
}

NodeBuilder::NodeBuilder(Checker* ch, printer::EmitContext* e) : impl_(ch, e) {}

// Go pools builders and releases their nodes after each use; this one builder is reentrant through its context
// stack, and its nodes live in the checker's builder factory.
NodeBuilder& Checker::getNodeBuilder() {
  if (printerNodeBuilder_ == nullptr) {
    printerEmitContext_ = std::make_unique<printer::EmitContext>();
    printerNodeBuilder_ = std::make_unique<NodeBuilder>(this, printerEmitContext_.get());
  }
  return *printerNodeBuilder_;
}

printer::EmitContext& Checker::declarationEmitContext() {
  if (declarationEmitContext_ == nullptr) {
    declarationEmitContext_ = std::make_unique<printer::EmitContext>();
  }
  return *declarationEmitContext_;
}

// Go releases the builder's arenas after each use, so its nodes can be freed once nothing references them. tspp's
// nodes stay in the emit context's arena while the checker lives: the checker's caches may hold their addresses, such
// as the symbol chains found from a signature's fake scope. The outermost use clears display type arguments, as Go's
// does.
void Checker::releaseNodeBuilder() {
  if (printerNodeBuilder_ != nullptr && printerNodeBuilder_->idle()) {
    printerEmitContext_->clearDisplayTypeArguments();
  }
}

void NodeBuilder::enterContext(ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                               nodebuilder::InternalFlags internalFlags, nodebuilder::SymbolTracker* tracker) {
  int verbosityLevel = -1;
  int maxTruncationLength = 0;
  if (verbosity != nullptr) {
    verbosityLevel = verbosity->level;
    maxTruncationLength = verbosity->maxTruncationLength;
  }
  auto context = std::make_unique<NodeBuilderContext>();
  context->maxExpansionDepth = verbosityLevel;
  context->maxTruncationLength = maxTruncationLength;
  context->flags = flags;
  context->internalFlags = internalFlags;
  context->enclosingDeclaration = enclosingDeclaration;
  context->enclosingFile = enclosingDeclaration != nullptr ? ast::getSourceFileOfNode(enclosingDeclaration) : nullptr;
  context->ownedTracker = std::make_unique<SymbolTrackerImpl>(context.get(), tracker);
  context->tracker = context->ownedTracker.get();
  impl_.ctx = context.get();
  ctxStack_.push_back(std::move(context));
}

void NodeBuilder::propagateVerbosityOut() {
  if (verbosity != nullptr) {
    // Only set to true, never clear: multiple calls share the same VerbosityContext.
    if (impl_.ctx->canIncreaseExpansionDepth) {
      verbosity->canIncreaseVerbosity = true;
    }
    if (impl_.ctx->expansionTruncated) {
      verbosity->truncated = true;
    }
  }
}

void NodeBuilder::popContext() {
  ctxStack_.pop_back();
  impl_.ctx = ctxStack_.empty() ? nullptr : ctxStack_.back().get();
}

ast::Node* NodeBuilder::exitContext(ast::Node* result) {
  propagateVerbosityOut();
  exitContextCheck();
  bool encounteredError = impl_.ctx->encounteredError;
  popContext();
  return encounteredError ? nullptr : result;
}

std::vector<ast::Node*> NodeBuilder::exitContextSlice(std::vector<ast::Node*> result) {
  propagateVerbosityOut();
  exitContextCheck();
  bool encounteredError = impl_.ctx->encounteredError;
  popContext();
  return encounteredError ? std::vector<ast::Node*>{} : std::move(result);
}

void NodeBuilder::exitContextCheck() {
  if (impl_.ctx->truncating && core::hasFlag(impl_.ctx->flags, nodebuilder::Flags::NoTruncation)) {
    impl_.ctx->tracker->reportTruncationError();
  }
}

ast::Node* NodeBuilder::indexInfoToIndexSignatureDeclaration(IndexInfo* info, ast::Node* enclosingDeclaration,
                                                             nodebuilder::Flags flags,
                                                             nodebuilder::InternalFlags internalFlags,
                                                             nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.indexInfoToIndexSignatureDeclarationHelper(info, nullptr));
}

ast::Node* NodeBuilder::serializeReturnTypeForSignature(ast::Node* signatureDeclaration,
                                                        ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                                        nodebuilder::InternalFlags internalFlags,
                                                        nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  Signature* signature = impl_.ch->getSignatureFromDeclaration(signatureDeclaration);
  std::function<void()> cleanup = impl_.enterSignatureScope(signature, nullptr);
  ast::Node* result = impl_.serializeReturnTypeForSignature(signature, true);
  cleanup();
  return exitContext(result);
}

std::vector<ast::Node*> NodeBuilder::serializeTypeParametersForSignature(ast::Node* signatureDeclaration,
                                                                         ast::Node* enclosingDeclaration,
                                                                         nodebuilder::Flags flags,
                                                                         nodebuilder::InternalFlags internalFlags,
                                                                         nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  ast::Symbol* symbol = impl_.ch->getSymbolOfDeclaration(signatureDeclaration);
  std::vector<ast::Node*> typeParams =
      symbolToTypeParameterDeclarations(symbol, enclosingDeclaration, flags, internalFlags, tracker);
  return exitContextSlice(std::move(typeParams));
}

ast::Node* NodeBuilder::serializeTypeForDeclaration(ast::Node* declaration, ast::Symbol* symbol,
                                                    ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                                    nodebuilder::InternalFlags internalFlags,
                                                    nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.serializeTypeForDeclaration(declaration, nullptr, symbol, true));
}

ast::Node* NodeBuilder::serializeTypeForExpression(ast::Node* expr, ast::Node* enclosingDeclaration,
                                                   nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                                   nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.serializeTypeForExpression(expr));
}

ast::Node* NodeBuilder::symbolToEntityName(ast::Symbol* symbol, ast::SymbolFlags meaning,
                                           ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                           nodebuilder::InternalFlags internalFlags,
                                           nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.symbolToName(symbol, meaning, false));
}

ast::Node* NodeBuilder::symbolToExpression(ast::Symbol* symbol, ast::SymbolFlags meaning,
                                           ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                           nodebuilder::InternalFlags internalFlags,
                                           nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.symbolToExpression(symbol, meaning));
}

ast::Node* NodeBuilder::symbolToNode(ast::Symbol* symbol, ast::SymbolFlags meaning, ast::Node* enclosingDeclaration,
                                     nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                     nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.symbolToNode(symbol, meaning));
}

ast::Node* NodeBuilder::symbolToParameterDeclaration(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                     nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                                     nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.symbolToParameterDeclaration(symbol, false));
}

std::vector<ast::Node*> NodeBuilder::symbolToTypeParameterDeclarations(ast::Symbol* symbol,
                                                                       ast::Node* enclosingDeclaration,
                                                                       nodebuilder::Flags flags,
                                                                       nodebuilder::InternalFlags internalFlags,
                                                                       nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContextSlice(impl_.symbolToTypeParameterDeclarations(symbol));
}

ast::Node* NodeBuilder::typeParameterToDeclaration(Type* parameter, ast::Node* enclosingDeclaration,
                                                   nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                                   nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.typeParameterToDeclaration(parameter));
}

ast::Node* NodeBuilder::typeToTypeNode(Type* type, ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                       nodebuilder::InternalFlags internalFlags, nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.typeToTypeNode(type));
}

ast::Node* NodeBuilder::signatureToSignatureDeclaration(Signature* signature, ast::Kind kind,
                                                        ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                                        nodebuilder::InternalFlags internalFlags,
                                                        nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.signatureToSignatureDeclarationHelper(signature, kind, nullptr));
}

ast::Node* NodeBuilder::typePredicateToTypePredicateNode(TypePredicate* predicate, ast::Node* enclosingDeclaration,
                                                         nodebuilder::Flags flags,
                                                         nodebuilder::InternalFlags internalFlags,
                                                         nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.typePredicateToTypePredicateNode(predicate));
}

ast::Node* NodeBuilder::tryJSTypeNodeToTypeNode(ast::Node* node, ast::Node* enclosingDeclaration,
                                                nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                                nodebuilder::SymbolTracker* tracker) {
  enterContext(enclosingDeclaration, flags, internalFlags, tracker);
  return exitContext(impl_.tryJSTypeNodeToTypeNode(node));
}

}  // namespace tspp::checker
