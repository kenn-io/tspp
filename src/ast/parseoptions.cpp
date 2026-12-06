// Port of tsc/internal/ast/parseoptions.go.

#include "ast/parseoptions.hpp"

#include <array>

#include "ast/ast.hpp"
#include "core/compileroptions.hpp"

namespace tspp::ast {

namespace {

bool isFileForcedToBeModuleByFormat(const tspath::RootedFilePath& fileName, const core::CompilerOptions& options,
                                    const SourceFileMetaData& metadata);

}  // namespace

ExternalModuleIndicatorOptions getExternalModuleIndicatorOptions(const tspath::RootedFilePath& fileName,
                                                                 const core::CompilerOptions& options,
                                                                 const SourceFileMetaData& metadata) {
  if (fileName.isDeclarationFile()) {
    return {};
  }
  switch (core::getEmitModuleDetectionKind(options)) {
    case core::ModuleDetectionKind::Force:
      // All non-declaration files are modules, declaration files still do the usual isFileProbablyExternalModule
      return {.force = true};
    case core::ModuleDetectionKind::Legacy:
      // Files are modules if they have imports, exports, or import.meta
      return {};
    case core::ModuleDetectionKind::Auto:
      // If module is nodenext or node16, all esm format files are modules
      // If jsx is react-jsx or react-jsxdev then jsx tags force module-ness
      // otherwise, the presence of import or export statments (or import.meta) implies module-ness
      return {.jsx = options.jsx == core::JsxEmit::ReactJSX || options.jsx == core::JsxEmit::ReactJSXDev,
              .force = isFileForcedToBeModuleByFormat(fileName, options, metadata)};
    default:
      return {};
  }
}

namespace {

bool isFileForcedToBeModuleByFormat(const tspath::RootedFilePath& fileName, const core::CompilerOptions& options,
                                    const SourceFileMetaData& metadata) {
  static constexpr std::array<std::string_view, 4> isFileForcedToBeModuleByFormatExtensions{
      tspath::extensionCjs, tspath::extensionCts, tspath::extensionMjs, tspath::extensionMts};
  // Excludes declaration files - they still require an explicit `export {}` or the like
  // for back compat purposes. The only non-declaration files _not_ forced to be a module are `.js` files
  // that aren't esm-mode (meaning not in a `type: module` scope).
  return getImpliedNodeFormatForEmitWorker(fileName, core::getEmitModuleKind(options), metadata) ==
             core::ModuleKind::ESNext ||
         fileName.extensionIsOneOf(isFileForcedToBeModuleByFormatExtensions);
}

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
