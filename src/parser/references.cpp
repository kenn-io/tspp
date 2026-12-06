// Port of tsc/internal/parser/references.go: collects a file's module references (imports, ambient module names
// and module augmentations).

#include "core/nodemodules.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "tspath/path.hpp"

namespace tspp::parser {

using ast::NodeFlags;

void collectExternalModuleReferences(ast::SourceFile* file) {
  for (Node* node : file->statements->nodes) {
    collectModuleReferences(file, node, false /*inAmbientModule*/);
  }
  if (core::hasFlag(file->flags, NodeFlags::PossiblyContainsDynamicImport) || ast::isInJSFile(file)) {
    ast::forEachDynamicImportOrRequireCall(file, true /*includeTypeSpaceImports*/,
                                           true /*requireStringLiteralLikeArgument*/,
                                           [file](Node* /*node*/, Node* moduleSpecifier) {
                                             file->imports.push_back(moduleSpecifier);
                                             return false;
                                           });
  }
}

void collectModuleReferences(ast::SourceFile* file, Node* node, bool inAmbientModule) {
  if (ast::isAnyImportOrReExport(node)) {
    Node* moduleNameExpr = ast::getExternalModuleName(node);
    // TypeScript 1.0 spec (April 2014): 12.1.6
    // An ExternalImportDeclaration in an AmbientExternalModuleDeclaration may reference other external modules only
    // through top - level external module names. Relative external module names are not permitted.
    if (moduleNameExpr != nullptr && ast::isStringLiteral(moduleNameExpr)) {
      std::string_view moduleName = moduleNameExpr->text();
      if (!moduleName.empty() && (!inAmbientModule || !tspath::isExternalModuleNameRelative(moduleName))) {
        file->imports.push_back(moduleNameExpr);
        // !!! removed `&& p.currentNodeModulesDepth == 0`
        if (file->usesUriStyleNodeCoreModules != core::Tristate::True && !file->isDeclarationFile) {
          if (moduleName.starts_with("node:") && !core::isExclusivelyPrefixedNodeCoreModule(moduleName)) {
            // Presence of `node:` prefix takes precedence over unprefixed node core modules
            file->usesUriStyleNodeCoreModules = core::Tristate::True;
          } else if (file->usesUriStyleNodeCoreModules == core::Tristate::Unknown &&
                     core::isUnprefixedNodeCoreModule(moduleName)) {
            // Avoid `unprefixedNodeCoreModules.has` for every import
            file->usesUriStyleNodeCoreModules = core::Tristate::False;
          }
        }
      }
    }
    return;
  }
  if (ast::isModuleDeclaration(node) && ast::isAmbientModule(node) &&
      (inAmbientModule || ast::hasSyntacticModifier(node, ast::ModifierFlags::Ambient) || file->isDeclarationFile)) {
    std::string_view nameText = node->asModuleDeclaration()->name()->text();
    // Ambient module declarations can be interpreted as augmentations for some existing external modules. This will
    // happen in two cases:
    // - if current file is external module then module augmentation is a ambient module declaration defined in the
    //   top level scope
    // - if current file is not external module then module augmentation is an ambient module declaration with
    //   non-relative module name immediately nested in top level ambient module declaration .
    if (ast::isExternalModule(file) || (inAmbientModule && !tspath::isExternalModuleNameRelative(nameText))) {
      file->moduleAugmentations.push_back(node->asModuleDeclaration()->name());
    } else if (!inAmbientModule) {
      file->ambientModuleNames.emplace_back(nameText);
      // An AmbientExternalModuleDeclaration declares an external module. This type of declaration is permitted only
      // in the global module. The StringLiteral must specify a top - level external module name. Relative external
      // module names are not permitted
      // NOTE: body of ambient module is always a module block, if it exists
      if (node->body() != nullptr) {
        for (Node* statement : node->body()->statements()) {
          collectModuleReferences(file, statement, true /*inAmbientModule*/);
        }
      }
    }
  }
}

}  // namespace tspp::parser
