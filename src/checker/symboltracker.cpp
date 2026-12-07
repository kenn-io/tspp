// Go checker/symboltracker.go: the node builder's own tracker, which wraps the caller's.

#include "checker/nodebuilder.hpp"

namespace tspp::checker {

SymbolTrackerImpl::SymbolTrackerImpl(NodeBuilderContext* context, nodebuilder::SymbolTracker* tracker)
    : context_(context), inner_(tracker) {
  // Go unwraps nested SymbolTrackerImpls to reach the caller's tracker.
  while (auto* wrapped = dynamic_cast<SymbolTrackerImpl*>(inner_)) {
    inner_ = wrapped->inner_;
  }
}

bool SymbolTrackerImpl::trackSymbol(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning) {
  if (!disableTrackSymbol) {
    if (inner_ != nullptr && inner_->trackSymbol(symbol, enclosingDeclaration, meaning)) {
      onDiagnosticReported();
      return true;
    }
    // Type parameters are not recorded, as they never contribute to late painted statements.
    if (!core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeParameter)) {
      context_->trackedSymbols.push_back(TrackedSymbolArgs{symbol, enclosingDeclaration, meaning});
    }
  }
  return false;
}

void SymbolTrackerImpl::reportInaccessibleThisError() {
  onDiagnosticReported();
  if (inner_ != nullptr) {
    inner_->reportInaccessibleThisError();
  }
}

void SymbolTrackerImpl::reportPrivateInBaseOfClassExpression(std::string_view propertyName) {
  onDiagnosticReported();
  if (inner_ != nullptr) {
    inner_->reportPrivateInBaseOfClassExpression(propertyName);
  }
}

void SymbolTrackerImpl::reportInaccessibleUniqueSymbolError() {
  onDiagnosticReported();
  if (inner_ != nullptr) {
    inner_->reportInaccessibleUniqueSymbolError();
  }
}

void SymbolTrackerImpl::reportCyclicStructureError() {
  onDiagnosticReported();
  if (inner_ != nullptr) {
    inner_->reportCyclicStructureError();
  }
}

void SymbolTrackerImpl::reportLikelyUnsafeImportRequiredError(std::string_view specifier,
                                                              std::string_view symbolName) {
  onDiagnosticReported();
  if (inner_ != nullptr) {
    inner_->reportLikelyUnsafeImportRequiredError(specifier, symbolName);
  }
}

void SymbolTrackerImpl::reportTruncationError() {
  onDiagnosticReported();
  if (inner_ != nullptr) {
    inner_->reportTruncationError();
  }
}

void SymbolTrackerImpl::reportNonlocalAugmentation(ast::SourceFile* containingFile, ast::Symbol* parentSymbol,
                                                   ast::Symbol* augmentingSymbol) {
  onDiagnosticReported();
  if (inner_ != nullptr) {
    inner_->reportNonlocalAugmentation(containingFile, parentSymbol, augmentingSymbol);
  }
}

void SymbolTrackerImpl::reportNonSerializableProperty(std::string_view propertyName) {
  onDiagnosticReported();
  if (inner_ != nullptr) {
    inner_->reportNonSerializableProperty(propertyName);
  }
}

void SymbolTrackerImpl::onDiagnosticReported() { context_->reportedDiagnostic = true; }

void SymbolTrackerImpl::reportInferenceFallback(ast::Node* node) {
  if (inner_ != nullptr) {
    inner_->reportInferenceFallback(node);
  }
}

void SymbolTrackerImpl::pushErrorFallbackNode(ast::Node* node) {
  if (inner_ != nullptr) {
    inner_->pushErrorFallbackNode(node);
  }
}

void SymbolTrackerImpl::popErrorFallbackNode() {
  if (inner_ != nullptr) {
    inner_->popErrorFallbackNode();
  }
}

}  // namespace tspp::checker
