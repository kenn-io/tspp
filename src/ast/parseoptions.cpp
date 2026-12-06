// Port of tsc/internal/ast/parseoptions.go (external module detection; option computation arrives with the
// program).

#include "ast/parseoptions.hpp"

#include "ast/ast.hpp"

namespace tspp::ast {

namespace {

bool isAnExternalModuleIndicatorNode(Node* node) {
  return hasSyntacticModifier(node, ModifierFlags::Export) ||
         (isImportEqualsDeclaration(node) &&
          isExternalModuleReference(node->asImportEqualsDeclaration()->moduleReference)) ||
         isImportDeclaration(node) || isExportAssignment(node) || isExportDeclaration(node);
}

Node* findChildNode(Node* root, core::FunctionRef<bool(Node*)> check) {
  Node* result = nullptr;
  auto visit = [&](auto& self, Node* node) -> bool {
    if (check(node)) {
      result = node;
      return true;
    }
    return node->forEachChild([&self](Node* child) { return self(self, child); });
  };
  visit(visit, root);
  return result;
}

Node* getImportMetaIfNecessary(SourceFile* sourceFile) {
  if (core::hasFlag(sourceFile->flags, NodeFlags::PossiblyContainsImportMeta)) {
    return findChildNode(sourceFile, [](Node* node) { return isImportMeta(node); });
  }
  return nullptr;
}

Node* isFileProbablyExternalModule(SourceFile* sourceFile) {
  for (Node* statement : sourceFile->statements->nodes) {
    if (isAnExternalModuleIndicatorNode(statement)) {
      return statement;
    }
  }
  return getImportMetaIfNecessary(sourceFile);
}

// This is a somewhat unavoidable full tree walk to locate a JSX tag. Go skips subtrees whose SubtreeFacts lack
// SubtreeContainsJsx; that only prunes the walk, so walking everything finds the same tag.
Node* walkTreeForJSXTags(Node* node) {
  Node* found = nullptr;
  auto visitor = [&](auto& self, Node* n) -> bool {
    if (found != nullptr) {
      return true;
    }
    if (isJsxOpeningLikeElement(n) || isJsxFragment(n)) {
      found = n;
      return true;
    }
    return n->forEachChild([&self](Node* child) { return self(self, child); });
  };
  visitor(visitor, node);
  return found;
}

Node* isFileModuleFromUsingJSXTag(SourceFile* file) { return walkTreeForJSXTags(file); }

Node* getExternalModuleIndicator(SourceFile* file, const ExternalModuleIndicatorOptions& opts) {
  if (file->scriptKind == core::ScriptKind::JSON) {
    return nullptr;
  }
  if (Node* node = isFileProbablyExternalModule(file); node != nullptr) {
    return node;
  }
  if (file->isDeclarationFile) {
    return nullptr;
  }
  if (opts.jsx) {
    if (Node* node = isFileModuleFromUsingJSXTag(file); node != nullptr) {
      return node;
    }
  }
  if (opts.force) {
    return file;
  }
  return nullptr;
}

}  // namespace

void setExternalModuleIndicator(SourceFile* file, const ExternalModuleIndicatorOptions& opts) {
  file->externalModuleIndicator = getExternalModuleIndicator(file, opts);
}

}  // namespace tspp::ast
