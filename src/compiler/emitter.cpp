// Port of tsc/internal/compiler/emitter.go (the functions ported so far: which source files emit, and the part of
// emitting a file that queries the checker).

#include <functional>

#include "ast/utilities.hpp"
#include "checker/emitresolver.hpp"
#include "compiler/compiler.hpp"
#include "core/compileroptions.hpp"
#include "core/tristate.hpp"
#include "declarations/transform.hpp"
#include "outputpaths/outputpaths.hpp"

namespace tspp::compiler {

namespace {

// Whether tsgo's type eraser removes node from the JavaScript it emits (Go TypeEraserTransformer.visit): types,
// type-only and ambient declarations, overloads, `declare` and abstract members, `this` parameters, `implements`.
// Runtime syntax also drops a const enum unless const enums are preserved.
bool isErasedFromScript(ast::Node* node, const core::CompilerOptions& options) {
  if (ast::isStatement(node) && ast::hasSyntacticModifier(node, ast::ModifierFlags::Ambient)) {
    return true;
  }
  switch (node->kind) {
    case ast::Kind::ArrayType:
    case ast::Kind::TupleType:
    case ast::Kind::OptionalType:
    case ast::Kind::RestType:
    case ast::Kind::TypeLiteral:
    case ast::Kind::TypePredicate:
    case ast::Kind::TypeParameter:
    case ast::Kind::AnyKeyword:
    case ast::Kind::UnknownKeyword:
    case ast::Kind::BooleanKeyword:
    case ast::Kind::StringKeyword:
    case ast::Kind::NumberKeyword:
    case ast::Kind::NeverKeyword:
    case ast::Kind::VoidKeyword:
    case ast::Kind::SymbolKeyword:
    case ast::Kind::ConstructorType:
    case ast::Kind::FunctionType:
    case ast::Kind::TypeQuery:
    case ast::Kind::TypeReference:
    case ast::Kind::UnionType:
    case ast::Kind::IntersectionType:
    case ast::Kind::ConditionalType:
    case ast::Kind::ParenthesizedType:
    case ast::Kind::ThisType:
    case ast::Kind::TypeOperator:
    case ast::Kind::IndexedAccessType:
    case ast::Kind::MappedType:
    case ast::Kind::LiteralType:
    case ast::Kind::ImportType:
    case ast::Kind::JSDocNullableType:
    case ast::Kind::JSDocNonNullableType:
    case ast::Kind::JSDocOptionalType:
    case ast::Kind::JSDocVariadicType:
    case ast::Kind::IndexSignature:
    case ast::Kind::JSImportDeclaration:
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
    case ast::Kind::InterfaceDeclaration:
    case ast::Kind::NamespaceExportDeclaration:
      return true;
    case ast::Kind::ModuleDeclaration:
      return !ast::isInstantiatedModule(node, core::shouldPreserveConstEnums(options)) || node->body() == nullptr;
    case ast::Kind::PropertyDeclaration:
      return ast::hasSyntacticModifier(node, ast::ModifierFlags::Ambient | ast::ModifierFlags::Abstract);
    case ast::Kind::Constructor:
    case ast::Kind::MethodDeclaration:
    case ast::Kind::FunctionDeclaration:
      return node->body() == nullptr;
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
      return node->body() == nullptr;
    case ast::Kind::HeritageClause:
      return node->asHeritageClause()->token == ast::Kind::ImplementsKeyword;
    case ast::Kind::Parameter:
      return ast::isThisParameter(node);
    case ast::Kind::EnumDeclaration:
      return ast::isEnumConst(node) && !core::shouldPreserveConstEnums(options);
    default:
      return false;
  }
}

// The checker queries of the runtime syntax transformer: each emitted enum member's value, in tree order.
void queryEnumMemberValues(checker::EmitResolver& resolver, const core::CompilerOptions& options, ast::Node* root) {
  std::function<bool(ast::Node*)> visit = [&](ast::Node* node) {
    if (isErasedFromScript(node, options)) {
      return false;
    }
    if (ast::isEnumDeclaration(node)) {
      for (ast::Node* member : node->members()) {
        if (member->initializer() != nullptr) {
          member->initializer()->forEachChild(visit);  // the initializer is visited before the member's value
        }
        resolver.getEnumMemberValue(member);
      }
      return false;
    }
    node->forEachChild(visit);
    return false;
  };
  root->forEachChild(visit);
}

// The checker queries of the const enum inliner: the value of each property and element access the script keeps,
// outermost first. An access with a value is replaced, so its children are not visited. An enum member with a
// constant value was replaced by the runtime syntax transformer, so its initializer is not visited.
void queryConstantValues(checker::EmitResolver& resolver, const core::CompilerOptions& options, ast::Node* root) {
  std::function<bool(ast::Node*)> visit = [&](ast::Node* node) {
    if (isErasedFromScript(node, options)) {
      return false;
    }
    // Below ES2022 the class fields transformer turns a private name access into a helper call first.
    bool privateNameAccessLowered = ast::isPropertyAccessExpression(node) && ast::isPrivateIdentifier(node->name()) &&
                                    core::getEmitScriptTarget(options) < core::ScriptTarget::ES2022;
    if ((ast::isPropertyAccessExpression(node) || ast::isElementAccessExpression(node)) && !privateNameAccessLowered) {
      if (!std::holds_alternative<std::monostate>(resolver.getConstantValue(node))) {
        return false;
      }
    } else if (ast::isEnumMember(node) &&
               !std::holds_alternative<std::monostate>(resolver.getEnumMemberValue(node).value)) {
      return false;
    }
    node->forEachChild(visit);
    return false;
  };
  root->forEachChild(visit);
}

}  // namespace

bool sourceFileMayBeEmitted(const ast::SourceFile& sourceFile, const Program& host, bool forceDtsEmit,
                            bool forceJsEmit) {
  const core::CompilerOptions& options = host.options();
  // Js files are emitted only if option is enabled
  if (!forceJsEmit && core::isTrue(options.noEmitForJsFiles) && ast::isSourceFileJS(&sourceFile)) {
    return false;
  }

  // Declaration files are not emitted
  if (sourceFile.isDeclarationFile) {
    return false;
  }

  // Go skips content-mapped files that emit no declarations here; tspp has none.

  // Source file from node_modules are not emitted
  if (host.isSourceFileFromExternalLibrary(&sourceFile)) {
    return false;
  }

  // forcing dts emit => file needs to be emitted
  if (forceDtsEmit || forceJsEmit) {
    return true;
  }

  // Check other conditions for file emit
  // Source files from referenced projects are not emitted
  if (host.getProjectReferenceFromSource(sourceFile.parseOptions.pathKey) != nullptr) {
    return false;
  }

  // Any non json file should be emitted
  if (!ast::isJsonSourceFile(&sourceFile)) {
    return true;
  }

  // Json file is not emitted if outDir is not specified
  if (options.outDir.empty()) {
    return false;
  }

  // Otherwise, if rootDir is specified or a config file exists, we know the common source directory and can check if
  // the file would be emitted in the same location
  if (!options.rootDir.empty() || !options.configFilePath.empty()) {
    tspath::RootedDirectoryPath commonDir = outputpaths::getCommonSourceDirectory(
        options, [] { return std::vector<tspath::RootedFilePath>(); }, host.baseDirectory(), host.caseSensitivity());
    tspath::RootedFilePath outputPath = outputpaths::getSourceFileNameInNewDir(sourceFile.fileName(), options.outDir,
                                                                               commonDir, host.caseSensitivity());
    if (host.caseSensitivity().compareFilePaths(sourceFile.fileName(), outputPath) == 0) {
      return false;
    }
  }

  return true;
}

std::vector<ast::SourceFile*> getSourceFilesToEmit(const Program& host, bool forceDtsEmit, bool forceJsEmit) {
  std::vector<ast::SourceFile*> result;
  for (ast::SourceFile* sourceFile : host.getSourceFiles()) {
    if (sourceFileMayBeEmitted(*sourceFile, host, forceDtsEmit, forceJsEmit)) {
      result.push_back(sourceFile);
    }
  }
  return result;
}

// Go getScriptTransformers and emitter.runScriptTransformers, reduced to what the transformers ask the checker.
// tspp prints no JavaScript, but these queries run before the program is checked when tsgo emits first, and the
// order in which the checker resolves types decides where some errors land. Import elision marks the aliases the
// file references; the runtime syntax transformer computes enum member values; the const enum inliner, without
// isolatedModules, asks for the value of each property and element access.
void runScriptTransformerQueries(checker::EmitResolver& resolver, const core::CompilerOptions& options,
                                 ast::SourceFile* sourceFile) {
  // JavaScript files don't do import elision.
  bool importElisionEnabled = !core::isTrue(options.verbatimModuleSyntax) && !ast::isInJSFile(sourceFile);
  if (importElisionEnabled) {
    resolver.markLinkedReferencesRecursively(sourceFile);
  }
  queryEnumMemberValues(resolver, options, sourceFile);
  if (!core::getIsolatedModules(options)) {
    queryConstantValues(resolver, options, sourceFile);
  }
}

// Go emitter.transform: the JavaScript and declaration transforms of one file, the part of emit that uses the
// checker. Returns whether emit of either output was skipped.
bool emitTransform(Program& program, checker::EmitResolver& resolver, ast::SourceFile* sourceFile) {
  const core::CompilerOptions& options = program.options();
  outputpaths::OutputPaths paths = outputpaths::getOutputPathsFor(*sourceFile, options, program, {});
  bool emitSkipped = false;
  // emitJSFile
  if (!paths.jsFilePath.empty()) {
    if (core::isTrue(options.noEmit) || program.isEmitBlocked(paths.jsFilePath)) {
      emitSkipped = true;
    } else {
      runScriptTransformerQueries(resolver, options, sourceFile);
    }
  }
  // emitDeclarationFile
  if (!paths.declarationFilePath.empty()) {
    std::vector<ast::DiagnosticPtr> diags = declarations::getDeclarationDiagnostics(resolver, options, sourceFile);
    if (core::isTrue(options.noEmit) || program.isEmitBlocked(paths.declarationFilePath) || !diags.empty()) {
      emitSkipped = true;
    }
  }
  return emitSkipped;
}

}  // namespace tspp::compiler
