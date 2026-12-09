// Port of tsc/internal/transformers/declarations/transform.go, tracker.go and util.go: the declaration transformer's
// walk and the diagnostics it reports. See transform.hpp.

#include "declarations/transform.hpp"

#include <algorithm>
#include <functional>
#include <string>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

namespace tspp::declarations {

namespace {

constexpr nodebuilder::Flags kDeclarationEmitNodeBuilderFlags =
    nodebuilder::Flags::MultilineObjectLiterals | nodebuilder::Flags::WriteClassExpressionAsTypeLiteral |
    nodebuilder::Flags::UseTypeOfFunction | nodebuilder::Flags::UseStructuralFallback |
    nodebuilder::Flags::AllowEmptyTuple | nodebuilder::Flags::GenerateNamesForShadowedTypeParams |
    nodebuilder::Flags::NoTruncation;

constexpr nodebuilder::InternalFlags kDeclarationEmitInternalNodeBuilderFlags =
    nodebuilder::InternalFlags::AllowUnresolvedNames | nodebuilder::InternalFlags::RewriteModuleSpecifiers;

}  // namespace

namespace {

// util.go

bool canHaveLiteralInitializer(checker::EmitResolver& resolver, ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
      return resolver.getEffectiveDeclarationFlags(node, ast::ModifierFlags::Private) == ast::ModifierFlags::None;
    case ast::Kind::Parameter:
    case ast::Kind::VariableDeclaration:
      return true;
    default:
      return false;
  }
}

bool canProduceDiagnostics(ast::Node* node) {
  return ast::isVariableDeclaration(node) || ast::isPropertyDeclaration(node) ||
         ast::isPropertySignatureDeclaration(node) || ast::isBindingElement(node) ||
         ast::isSetAccessorDeclaration(node) || ast::isGetAccessorDeclaration(node) ||
         ast::isConstructSignatureDeclaration(node) || ast::isCallSignatureDeclaration(node) ||
         ast::isMethodDeclaration(node) || ast::isMethodSignatureDeclaration(node) ||
         ast::isFunctionDeclaration(node) || ast::isParameterDeclaration(node) ||
         ast::isTypeParameterDeclaration(node) || ast::isExpressionWithTypeArguments(node) ||
         (ast::isTypeReferenceNode(node) && ast::isHeritageClause(node->parent) &&
          !ast::isClassExpression(node->parent->parent)) ||
         ast::isImportEqualsDeclaration(node) || ast::isTypeAliasDeclaration(node) ||
         ast::isJSTypeAliasDeclaration(node) || ast::isConstructorDeclaration(node) ||
         ast::isIndexSignatureDeclaration(node) || ast::isPropertyAccessExpression(node) ||
         ast::isElementAccessExpression(node) || ast::isBinaryExpression(node) || ast::isCallExpression(node);
}

bool getBindingNameVisible(checker::EmitResolver& resolver, ast::Node* elem) {
  if (ast::isOmittedExpression(elem)) {
    return false;
  }
  if (elem->name() == nullptr) {
    return false;
  }
  if (ast::isBindingPattern(elem->name())) {
    return std::ranges::any_of(elem->name()->elements(),
                               [&](ast::Node* e) { return getBindingNameVisible(resolver, e); });
  }
  return resolver.isDeclarationVisible(elem);
}

bool isDeclarationAndNotVisible(checker::EmitResolver& resolver, ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::ModuleDeclaration:
    case ast::Kind::InterfaceDeclaration:
    case ast::Kind::ClassDeclaration:
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
    case ast::Kind::EnumDeclaration:
      return !resolver.isDeclarationVisible(node);
    case ast::Kind::VariableDeclaration:
      return !getBindingNameVisible(resolver, node);
    case ast::Kind::ImportEqualsDeclaration:
    case ast::Kind::ImportDeclaration:
    case ast::Kind::JSImportDeclaration:
    case ast::Kind::ExportDeclaration:
    case ast::Kind::ExportAssignment:
      return false;
    case ast::Kind::ClassStaticBlockDeclaration:
      return true;
    default:
      return false;
  }
}

bool isEnclosingDeclaration(ast::Node* node) {
  return ast::isSourceFile(node) || ast::isTypeAliasDeclaration(node) || ast::isJSTypeAliasDeclaration(node) ||
         ast::isModuleDeclaration(node) || ast::isClassDeclaration(node) || ast::isInterfaceDeclaration(node) ||
         ast::isFunctionLike(node) || ast::isIndexSignatureDeclaration(node) || ast::isMappedTypeNode(node) ||
         ast::isVariableDeclaration(node);
}

ast::Node* unwrapParenthesizedExpression(ast::Node* o) {
  while (o->kind == ast::Kind::ParenthesizedExpression) {
    o = o->expression();
  }
  return o;
}

bool isPrivateMethodTypeParameter(checker::EmitResolver& resolver, ast::Node* node) {
  return node->parent->kind == ast::Kind::MethodDeclaration &&
         resolver.getEffectiveDeclarationFlags(node->parent, ast::ModifierFlags::Private) != ast::ModifierFlags::None;
}

}  // namespace

std::vector<ast::DiagnosticPtr> getDeclarationDiagnostics(checker::EmitResolver& resolver,
                                                          const core::CompilerOptions& options, ast::SourceFile* file) {
  DeclarationTransformer transform(resolver, options);
  transform.transformSourceFile(file);
  return std::move(transform.getDiagnostics());
}

DeclarationTransformer::DeclarationTransformer(checker::EmitResolver& resolver, const core::CompilerOptions& options)
    : resolver_(&resolver),
      options_(&options),
      isolatedDeclarations_(options.isolatedDeclarations == core::Tristate::True),
      getIsolatedDeclarationError_(createGetIsolatedDeclarationErrors(resolver)) {}

// Go's reportExpandoFunctionErrors closure, set in NewDeclarationTransformer.
void DeclarationTransformer::reportExpandoFunctionErrors(ast::Node* node) {
  if (!isolatedDeclarations_) {
    return;
  }
  for (ast::Symbol* p : resolver_->getPropertiesOfContainerFunction(node)) {
    if (ast::isExpandoPropertyDeclaration(p->valueDeclaration())) {
      ast::Node* errorTarget = p->valueDeclaration();
      if (ast::isBinaryExpression(errorTarget)) {
        errorTarget = errorTarget->asBinaryExpression()->left;
      }
      addDiagnostic(checker::newDiagnosticForNode(
          errorTarget,
          diagnostics::
              Assigning_properties_to_functions_without_declaring_them_is_not_supported_with_isolatedDeclarations_Add_an_explicit_declaration_for_the_properties_assigned_to_this_function));
    }
  }
}

// tracker.go

void DeclarationTransformer::popErrorFallbackNode() { fallbackStack_.pop_back(); }

void DeclarationTransformer::pushErrorFallbackNode(ast::Node* node) { fallbackStack_.push_back(node); }

void DeclarationTransformer::reportCyclicStructureError() {
  if (ast::Node* location = errorLocation(); location != nullptr) {
    addDiagnostic(checker::newDiagnosticForNode(
        location,
        diagnostics::
            The_inferred_type_of_0_references_a_type_with_a_cyclic_structure_which_cannot_be_trivially_serialized_A_type_annotation_is_necessary,
        {errorDeclarationNameWithFallback()}));
  }
}

void DeclarationTransformer::reportInaccessibleThisError() {
  if (ast::Node* location = errorLocation(); location != nullptr) {
    addDiagnostic(checker::newDiagnosticForNode(
        location, diagnostics::The_inferred_type_of_0_references_an_inaccessible_1_type_A_type_annotation_is_necessary,
        {errorDeclarationNameWithFallback(), "this"}));
  }
}

void DeclarationTransformer::reportInaccessibleUniqueSymbolError() {
  if (ast::Node* location = errorLocation(); location != nullptr) {
    addDiagnostic(checker::newDiagnosticForNode(
        location, diagnostics::The_inferred_type_of_0_references_an_inaccessible_1_type_A_type_annotation_is_necessary,
        {errorDeclarationNameWithFallback(), "unique symbol"}));
  }
}

bool DeclarationTransformer::isBoundExpando(ast::Node* node) {
  if (!(ast::isExpandoPropertyDeclaration(node) && ast::isPropertyAccessExpression(node->asBinaryExpression()->left))) {
    return false;
  }
  // Match transformExpandoAssignment: only an assignment rooted at an identifier (`f.x = ...`) can bind an expando
  // property; `this.x = ...`, `super.x = ...`, `f().x = ...` and the like have no referenced declaration.
  ast::Node* ns = ast::getLeftmostAccessExpression(node->asBinaryExpression()->left);
  if (!ast::isIdentifier(ns)) {
    return false;
  }
  ast::Node* ref = resolver_->getReferencedValueDeclaration(ns);
  if (ref == nullptr) {
    return false;
  }
  return resolver_->isExpandoFunctionDeclaration(ref);
}

bool DeclarationTransformer::isChildOfBoundExpando(ast::Node* node) {
  return ast::findAncestorOrQuit(node, [this](ast::Node* n) {
           if (ast::isSourceFile(n) || ast::isBlock(n)) {
             return ast::FindAncestorResult::Quit;
           }
           return isBoundExpando(n) ? ast::FindAncestorResult::True : ast::FindAncestorResult::False;
         }) != nullptr;
}

void DeclarationTransformer::reportInferenceFallback(ast::Node* node) {
  if (!isolatedDeclarations_) {
    return;
  }
  if (ast::getSourceFileOfNode(node) != currentSourceFile_) {
    return;  // Nested error on a declaration in another file - ignore, will be reemitted if file is in the output file
             // set
  }
  if (resolver_->isExpandoFunctionDeclaration(node)) {
    reportExpandoFunctionErrors(node);
  }
  // expando props get an error when their host is visited by the above, this prevents a follow-on error on a
  // non-inferrable expression
  if (!isChildOfBoundExpando(node)) {
    addDiagnostic(getIsolatedDeclarationError_(node));
  }
}

void DeclarationTransformer::reportLikelyUnsafeImportRequiredError(std::string_view specifier,
                                                                   std::string_view symbolName) {
  if (ast::Node* location = errorLocation(); location != nullptr) {
    if (!symbolName.empty()) {
      addDiagnostic(checker::newDiagnosticForNode(
          location,
          diagnostics::
              The_inferred_type_of_0_cannot_be_named_without_a_reference_to_2_from_1_This_is_likely_not_portable_A_type_annotation_is_necessary,
          {errorDeclarationNameWithFallback(), std::string(specifier), std::string(symbolName)}));
    } else {
      addDiagnostic(checker::newDiagnosticForNode(
          location,
          diagnostics::
              The_inferred_type_of_0_cannot_be_named_without_a_reference_to_1_This_is_likely_not_portable_A_type_annotation_is_necessary,
          {errorDeclarationNameWithFallback(), std::string(specifier)}));
    }
  }
}

void DeclarationTransformer::reportNonSerializableProperty(std::string_view propertyName) {
  if (ast::Node* location = errorLocation(); location != nullptr) {
    addDiagnostic(checker::newDiagnosticForNode(
        location, diagnostics::The_type_of_this_node_cannot_be_serialized_because_its_property_0_cannot_be_serialized,
        {std::string(propertyName)}));
  }
}

void DeclarationTransformer::reportNonlocalAugmentation(ast::SourceFile* containingFile, ast::Symbol* parentSymbol,
                                                        ast::Symbol* augmentingSymbol) {
  ast::Node* primaryDeclaration = nullptr;
  for (ast::Node* d : parentSymbol->declarations()) {
    if (ast::getSourceFileOfNode(d) == containingFile) {
      primaryDeclaration = d;
      break;
    }
  }
  if (primaryDeclaration == nullptr) {
    return;
  }
  for (ast::Node* augmentation : augmentingSymbol->declarations()) {
    if (ast::getSourceFileOfNode(augmentation) == containingFile) {
      continue;
    }
    ast::DiagnosticPtr diag = checker::newDiagnosticForNode(
        augmentation, diagnostics::Declaration_augments_declaration_in_another_file_This_cannot_be_serialized, {});
    diag->addRelatedInfo(checker::newDiagnosticForNode(
        primaryDeclaration,
        diagnostics::
            This_is_the_declaration_being_augmented_Consider_moving_the_augmenting_declaration_into_the_same_file,
        {}));
    addDiagnostic(std::move(diag));
  }
}

void DeclarationTransformer::reportPrivateInBaseOfClassExpression(std::string_view propertyName) {
  if (ast::Node* location = errorLocation(); location != nullptr) {
    ast::DiagnosticPtr diag = checker::newDiagnosticForNode(
        location, diagnostics::Property_0_of_exported_anonymous_class_type_may_not_be_private_or_protected,
        {std::string(propertyName)});
    if (ast::isVariableDeclaration(location->parent)) {
      diag->addRelatedInfo(checker::newDiagnosticForNode(location, diagnostics::Add_a_type_annotation_to_the_variable_0,
                                                         {errorDeclarationNameWithFallback()}));
    }
    addDiagnostic(std::move(diag));
  }
}

void DeclarationTransformer::reportTruncationError() {
  if (ast::Node* location = errorLocation(); location != nullptr) {
    addDiagnostic(checker::newDiagnosticForNode(
        location,
        diagnostics::
            The_inferred_type_of_this_node_exceeds_the_maximum_length_the_compiler_will_serialize_An_explicit_type_annotation_is_needed,
        {}));
  }
}

ast::Node* DeclarationTransformer::errorFallbackNode() {
  return fallbackStack_.empty() ? nullptr : fallbackStack_.back();
}

ast::Node* DeclarationTransformer::errorLocation() {
  return errorNameNode_ != nullptr ? errorNameNode_ : errorFallbackNode();
}

std::string DeclarationTransformer::errorDeclarationNameWithFallback() {
  if (errorNameNode_ != nullptr) {
    return scanner::declarationNameToString(errorNameNode_);
  }
  if (ast::Node* fallback = errorFallbackNode(); fallback != nullptr) {
    if (ast::Node* name = ast::getNameOfDeclaration(fallback); name != nullptr) {
      return scanner::declarationNameToString(name);
    }
    if (ast::isExportAssignment(fallback)) {
      return fallback->asExportAssignment()->isExportEquals ? "export=" : "default";
    }
  }
  return "(Missing)";  // the fallback declarationNameToString uses for a zero-width (nameless) node
}

bool DeclarationTransformer::trackSymbol(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                         ast::SymbolFlags meaning) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeParameter)) {
    return false;
  }
  // When watching for a class expression symbol, record its usage without reporting accessibility errors — the
  // caller will handle visibility by wrapping the class in a namespace.
  if (watchedClassSymbol_ != nullptr && symbol == watchedClassSymbol_) {
    classSymbolTracked_ = true;
    return false;
  }
  return handleSymbolAccessibilityError(
      resolver_->isSymbolAccessible(symbol, enclosingDeclaration, meaning, true /*shouldComputeAliasToMarkVisible*/));
}

bool DeclarationTransformer::handleSymbolAccessibilityError(
    const printer::SymbolAccessibilityResult& symbolAccessibilityResult) {
  if (symbolAccessibilityResult.accessibility == printer::SymbolAccessibility::Accessible) {
    // Add aliases back onto the possible imports list if they're not there so we can try them again with updated
    // visibility info
    for (ast::Node* ref : symbolAccessibilityResult.aliasesToMakeVisible) {
      if (std::ranges::find(lateMarkedStatements_, ref) == lateMarkedStatements_.end()) {
        lateMarkedStatements_.push_back(ref);
      }
    }
    // The checker should issue errors on unresolvable names, skip the declaration emit error for using a
    // private/unreachable name for those
  } else if (symbolAccessibilityResult.accessibility != printer::SymbolAccessibility::NotResolved) {
    // Report error
    std::optional<SymbolAccessibilityDiagnostic> errorInfo =
        diagnosticContext_.getDiagnostic(symbolAccessibilityResult);
    if (errorInfo.has_value()) {
      ast::Node* diagNode =
          symbolAccessibilityResult.errorNode != nullptr ? symbolAccessibilityResult.errorNode : errorInfo->errorNode;
      if (errorInfo->typeName != nullptr) {
        addDiagnostic(checker::newDiagnosticForNode(
            diagNode, *errorInfo->diagnosticMessage,
            {scanner::getTextOfNode(errorInfo->typeName), symbolAccessibilityResult.errorSymbolName,
             symbolAccessibilityResult.errorModuleName}));
      } else {
        addDiagnostic(checker::newDiagnosticForNode(
            diagNode, *errorInfo->diagnosticMessage,
            {symbolAccessibilityResult.errorSymbolName, symbolAccessibilityResult.errorModuleName}));
      }
      return true;
    }
  }
  return false;
}

// transform.go

bool DeclarationTransformer::shouldStripInternal(ast::Node* node) {
  return options_->stripInternal == core::Tristate::True && node != nullptr &&
         isInternalDeclaration(node, currentSourceFile_);
}

namespace {

bool hasInternalAnnotation(const ast::CommentRange& commentRange, ast::SourceFile* sourceFile) {
  std::string_view comment = sourceFile->text.substr(static_cast<size_t>(commentRange.pos()),
                                                     static_cast<size_t>(commentRange.end() - commentRange.pos()));
  return comment.find("@internal") != std::string_view::npos;
}

}  // namespace

bool DeclarationTransformer::isInternalDeclaration(ast::Node* node, ast::SourceFile* sourceFile) {
  if (node == nullptr || core::hasFlag(node->flags, ast::NodeFlags::Synthesized)) {
    return false;
  }
  std::string_view text = sourceFile->text;
  std::vector<ast::CommentRange> commentRanges;
  auto append = [&](const ast::CommentRange& comment) {
    commentRanges.push_back(comment);
    return true;
  };
  if (node->kind == ast::Kind::Parameter) {
    std::span<ast::Node* const> params = node->parent->parameters();
    auto it = std::ranges::find(params, node);
    ast::Node* previousSibling = it != params.end() && it != params.begin() ? *(it - 1) : nullptr;
    scanner::SkipTriviaOptions options{.stopAtComments = true};
    if (previousSibling != nullptr) {
      // to handle
      // ... parameters, /** @internal */
      // public param: string
      int32_t trailingPos = scanner::skipTriviaEx(text, previousSibling->end() + 1, &options);
      scanner::getTrailingCommentRanges(text, trailingPos, append);
      scanner::getLeadingCommentRanges(text, node->pos(), append);
    } else {
      int32_t trailingPos = scanner::skipTriviaEx(text, node->pos(), &options);
      scanner::getTrailingCommentRanges(text, trailingPos, append);
    }
    return !commentRanges.empty() && hasInternalAnnotation(commentRanges.back(), sourceFile);
  }
  if (node->kind == ast::Kind::JsxText) {
    return false;
  }
  scanner::getLeadingCommentRanges(text, node->pos(), append);
  return std::ranges::any_of(commentRanges,
                             [&](const ast::CommentRange& c) { return hasInternalAnnotation(c, sourceFile); });
}

bool DeclarationTransformer::visit(ast::Node* node) {
  if (node == nullptr) {
    return false;
  }
  switch (node->kind) {
    case ast::Kind::SourceFile:
      return visitSourceFile(node->asSourceFile());
    // statements we keep but do something to
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::ModuleDeclaration:
    case ast::Kind::ImportEqualsDeclaration:
    case ast::Kind::InterfaceDeclaration:
    case ast::Kind::ClassDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::EnumDeclaration:
    case ast::Kind::VariableStatement:
    case ast::Kind::ImportDeclaration:
    case ast::Kind::JSImportDeclaration:
    case ast::Kind::ExportDeclaration:
    case ast::Kind::ExportAssignment:
      return visitDeclarationStatements(node);
    // statements we elide
    case ast::Kind::BreakStatement:
    case ast::Kind::ContinueStatement:
    case ast::Kind::DebuggerStatement:
    case ast::Kind::DoStatement:
    case ast::Kind::EmptyStatement:
    case ast::Kind::ForInStatement:
    case ast::Kind::ForOfStatement:
    case ast::Kind::ForStatement:
    case ast::Kind::IfStatement:
    case ast::Kind::LabeledStatement:
    case ast::Kind::ReturnStatement:
    case ast::Kind::SwitchStatement:
    case ast::Kind::ThrowStatement:
    case ast::Kind::TryStatement:
    case ast::Kind::WhileStatement:
    case ast::Kind::WithStatement:
    case ast::Kind::NotEmittedStatement:
    case ast::Kind::Block:
    case ast::Kind::MissingDeclaration:
    case ast::Kind::ExpressionStatement:
      return false;
    // parts of things, things we just visit children of
    default:
      return visitDeclarationSubtree(node);
  }
}

void DeclarationTransformer::visitNodes(std::span<ast::Node* const> nodes) {
  for (ast::Node* n : nodes) {
    visit(n);
  }
}

void DeclarationTransformer::visitEachChild(ast::Node* node) {
  node->forEachChild([this](ast::Node* child) {
    visit(child);
    return false;
  });
}

void DeclarationTransformer::transformSourceFile(ast::SourceFile* file) {
  if (file->isDeclarationFile) {
    return;
  }
  visit(file);
}

bool DeclarationTransformer::visitSourceFile(ast::SourceFile* node) {
  if (node->isDeclarationFile) {
    return true;
  }
  needsDeclare_ = true;
  enclosingDeclaration_ = node;
  diagnosticContext_ = SymbolAccessibilityDiagnosticContext{};
  suppressNewDiagnosticContexts_ = false;
  lateMarkedStatements_.clear();
  lateStatementReplacementMap_.clear();
  currentSourceFile_ = node;
  resolver_->precalculateDeclarationEmitVisibility(node);
  transformSourceFileStatements(node);
  currentSourceFile_ = nullptr;
  return true;
}

void DeclarationTransformer::transformSourceFileStatements(ast::SourceFile* node) {
  witnessedCjsExports_.clear();
  expandoHosts_.clear();
  deferredExpandoAssignments_.clear();
  if (node->commonJSModuleIndicator != nullptr) {
    visitCJSExportAssignments(node);  // collect nested module.exports= assignments
  }
  visitNestedExpressions(node);  // collect expando members (requires any export assignment be located in advance)
  visitNodes(node->statements->nodes);
  transformAndReplaceLatePaintedStatements();
  if (ast::isExternalOrCommonJSModule(node) && ast::isInJSFile(node)) {
    if (ast::SymbolTable* exports = ast::nodeSymbol(node)->exports(); exports != nullptr) {
      if (ast::Symbol* exportEquals = ast::symbolTableGet(exports, ast::internalSymbolNameExportEquals);
          exportEquals != nullptr && exportEquals->declarations().size() > 1) {
        for (ast::Node* d : exportEquals->declarations()) {
          addDiagnostic(checker::newDiagnosticForNode(
              d, diagnostics::Multiple_module_exports_assignments_cannot_be_serialized_for_declaration_emit, {}));
        }
      }
    }
  }
}

// Go visitCJSExportAssignments.
bool DeclarationTransformer::visitCJSExportAssignments(ast::Node* expression) {
  bool canProduceDiagnostic = false;
  SavedDiagnosticContext saved = setupDiagnosticContext(expression, canProduceDiagnostic);
  if (ast::getAssignmentDeclarationKind(expression) == ast::JSDeclarationKind::ModuleExports) {
    transformExportAssignment(expression->parent, expression, expression->asBinaryExpression()->right,
                              true /*isExportEquals*/);
  }
  restoreDiagnosticContext(saved);
  expression->forEachChild([this](ast::Node* child) {
    visitCJSExportAssignments(child);
    return false;
  });
  return false;
}

// Go visitNestedExpression: property assignments to functions (expandos) and CommonJS exports.
bool DeclarationTransformer::visitNestedExpressions(ast::Node* expression) {
  bool canProduceDiagnostic = false;
  SavedDiagnosticContext saved = setupDiagnosticContext(expression, canProduceDiagnostic);
  switch (ast::getAssignmentDeclarationKind(expression)) {
    case ast::JSDeclarationKind::Property:
      transformExpandoAssignment(expression);
      break;
    case ast::JSDeclarationKind::ExportsProperty:
      if (currentSourceFile_->commonJSModuleIndicator != nullptr) {
        transformCommonJSExport(expression,
                                ast::getElementOrPropertyAccessName(expression->asBinaryExpression()->left));
      }
      break;
    case ast::JSDeclarationKind::ObjectDefinePropertyExports:
      if (currentSourceFile_->commonJSModuleIndicator != nullptr) {
        transformCommonJSExport(expression, expression->arguments()[1]);
      }
      break;
    default:
      break;
  }
  restoreDiagnosticContext(saved);
  expression->forEachChild([this](ast::Node* child) {
    visitNestedExpressions(child);
    return false;
  });
  return false;
}

namespace {

// Go shouldEmitFunctionProperties.
bool shouldEmitFunctionProperties(ast::Node* input) {
  if (input->body() != nullptr) {
    return true;
  }
  return !std::ranges::all_of(ast::nodeSymbol(input)->declarations(), [](ast::Node* decl) {
    return !ast::isFunctionDeclaration(decl) || decl->body() == nullptr;
  });
}

// Go getExpandoHostId: the statement that declares the host.
ast::Node* getExpandoHostRoot(ast::Node* declaration) {
  return ast::isVariableDeclaration(declaration) ? declaration->parent->parent : declaration;
}

}  // namespace

// Go transformExpandoAssignment: a property assigned to a function declares a member of a namespace merged with it.
void DeclarationTransformer::transformExpandoAssignment(ast::Node* node) {
  ast::Node* left = node->asBinaryExpression()->left;
  ast::Symbol* symbol = ast::nodeSymbol(node);
  if (symbol == nullptr || !core::hasFlag(symbol->flags(), ast::SymbolFlags::Assignment)) {
    return;
  }
  ast::Node* ns = ast::getLeftmostAccessExpression(left);
  if (ns == nullptr || ns->kind != ast::Kind::Identifier) {
    return;
  }
  ast::Node* declaration = resolver_->getReferencedValueDeclaration(ns);
  if (declaration == nullptr || shouldStripInternal(declaration)) {
    return;
  }
  if (ast::isVariableDeclaration(declaration) && declaration->type() != nullptr) {
    return;
  }
  if (ast::isFunctionDeclaration(declaration) && declaration->functionLikeData()->fullSignature != nullptr) {
    return;
  }
  if (ast::isVariableDeclaration(declaration) &&
      (declaration->initializer() == nullptr || !ast::isFunctionLike(declaration->initializer()))) {
    return;  // We're going to add a type, no need to dupe members with a namespace
  }
  if (ast::nodeSymbol(declaration) == nullptr) {
    return;
  }
  std::string property;
  if (ast::isElementAccessExpression(left)) {
    property = resolver_->getElementAccessExpressionName(left);
  } else if (ast::isPropertyAccessExpression(left)) {
    property = std::string(left->name()->text());
  }
  if (property.empty() || !scanner::isIdentifierText(property, core::LanguageVariant::Standard)) {
    return;
  }
  ast::Node* hostRoot = getExpandoHostRoot(declaration);
  if (ast::isDeclaration(declaration) && isDeclarationAndNotVisible(*resolver_, declaration)) {
    // The host isn't visible (yet); printing a visible declaration may still late-mark it as visible.
    deferredExpandoAssignments_[hostRoot].push_back(node);
    return;
  }
  if (ast::isFunctionDeclaration(declaration) && !shouldEmitFunctionProperties(declaration)) {
    return;
  }
  transformExpandoHost(declaration);
  bool canProduceDiagnostic = false;
  SavedDiagnosticContext saved = setupDiagnosticContext(node, canProduceDiagnostic);
  if (ast::isIdentifier(node->asBinaryExpression()->right)) {
    // alias-like, emit an `export {name}` or `export {name as alias}`
    handleSymbolAccessibilityError(
        resolver_->isEntityNameVisible(node->asBinaryExpression()->right, enclosingDeclaration_));
  } else {
    // Go types the member inside a namespace it synthesizes beside the host; names resolve as from its parent.
    ensureType(node, false);
  }
  restoreDiagnosticContext(saved);
}

// Go transformExpandoHost: the host function is written as a declaration, which reports on its signature.
void DeclarationTransformer::transformExpandoHost(ast::Node* declaration) {
  ast::Node* root = getExpandoHostRoot(declaration);
  if (expandoHosts_.contains(root)) {
    return;
  }
  bool canProduceDiagnostic = false;
  SavedDiagnosticContext saved = setupDiagnosticContext(declaration, canProduceDiagnostic);
  if (ast::isFunctionDeclaration(declaration)) {
    ensureTypeParams(declaration, declaration->typeParameterList());
    updateParamList(declaration, declaration->parameterList());
    ensureType(declaration, false);
  } else if (ast::isVariableDeclaration(declaration) &&
             ast::isFunctionExpressionOrArrowFunction(declaration->initializer())) {
    ast::Node* fn = declaration->initializer();
    ensureTypeParams(fn, fn->typeParameterList());
    updateParamList(fn, fn->parameterList());
    ensureType(fn, false);
  } else {
    transformTopLevelDeclaration(declaration);
    expandoHosts_.insert(root);
    restoreDiagnosticContext(saved);
    return;
  }
  reportExpandoFunctionErrors(declaration);
  expandoHosts_.insert(root);
  if (lateStatementReplacementMap_.contains(root)) {
    createFullExpandoBlock(root);
  }
  restoreDiagnosticContext(saved);
}

// Go createFullExpandoBlock: expando assignments deferred until the host became visible are processed now.
void DeclarationTransformer::createFullExpandoBlock(ast::Node* root) {
  auto it = deferredExpandoAssignments_.find(root);
  if (it == deferredExpandoAssignments_.end()) {
    return;
  }
  std::vector<ast::Node*> deferred = std::move(it->second);
  deferredExpandoAssignments_.erase(it);
  for (ast::Node* assignment : deferred) {
    transformExpandoAssignment(assignment);
  }
}

// Go transformCommonJSExportWorker. nameExpr is the property name as written; Go prefers an identifier for a string
// that is identifier text (getNameExpressionPreferringIdentifier) and keeps other keywords as strings.
void DeclarationTransformer::transformCommonJSExport(ast::Node* input, ast::Node* nameExpr) {
  std::string nameText;
  bool isIdentifierName = ast::isIdentifier(nameExpr);
  if (isIdentifierName || ast::isStringLiteral(nameExpr) || ast::isNumericLiteral(nameExpr)) {
    nameText = std::string(nameExpr->text());
  }
  if (!isIdentifierName && ast::isStringLiteralLike(nameExpr) &&
      scanner::isIdentifierText(nameText, core::LanguageVariant::Standard)) {
    ast::Kind keyword = scanner::stringToToken(nameText);
    isIdentifierName = !ast::isKeyword(keyword) || keyword == ast::Kind::DefaultKeyword;
  }
  if (ast::isNumericLiteral(nameExpr)) {
    nameText.clear();  // Go's string literal made from a number is neither an identifier nor a string literal name
  }
  if (!nameText.empty() && witnessedCjsExports_.contains(nameText)) {
    return;  // Already emitted this export name
  }
  witnessedCjsExports_.insert(nameText);
  // only transform cjs exports to shorthand at the top-level of a source file
  if (ast::isBinaryExpression(input) && ast::isIdentifier(input->asBinaryExpression()->right) &&
      ast::nodeSymbol(input) != nullptr && ast::nodeSymbol(input)->declarations().size() == 1 &&
      ast::isExpressionStatement(input->parent) && ast::isSourceFile(input->parent->parent)) {
    // export { name }: track the alias target so referenced declarations are included in the output
    handleSymbolAccessibilityError(
        resolver_->isEntityNameVisible(input->asBinaryExpression()->right, enclosingDeclaration_));
    return;
  }
  if (ast::isBinaryExpression(input)) {
    if (ast::Node* rhs = unwrapParenthesizedExpression(input->asBinaryExpression()->right);
        ast::isClassExpression(rhs)) {
      // Emitted as a class declaration instead of a typed variable.
      ast::Node* classExprName = rhs->name();
      if (classExprName != nullptr && !classExprName->text().empty()) {
        // Watch for the class expression's own symbol during member type serialization: Go wraps a class that
        // references itself in a namespace rather than reporting it.
        watchedClassSymbol_ = ast::nodeSymbol(rhs);
        classSymbolTracked_ = false;
        transformClassExpressionToDeclaration(rhs);
        watchedClassSymbol_ = nullptr;
        classSymbolTracked_ = false;
        return;
      }
      transformClassExpressionToDeclaration(rhs);
      return;
    }
  }
  auto defaultExportContext = [input](const printer::SymbolAccessibilityResult&) {
    return std::optional<SymbolAccessibilityDiagnostic>(SymbolAccessibilityDiagnostic{
        input, &diagnostics::Default_export_of_the_module_has_or_is_using_private_name_0, nullptr});
  };
  if (isIdentifierName && nameText != "default") {
    if (ast::Node* referenced = resolver_->getReferencedValueDeclaration(nameExpr);
        referenced == input || referenced == nullptr) {
      fallbackStack_.push_back(input);
      ensureType(input, false);
      fallbackStack_.pop_back();
      return;
    }
  }
  // `default`, or a name that resolves elsewhere: const _exported: Type; export {_exported as "name"};
  diagnosticContext_ = customDiagnosticContext(defaultExportContext);
  fallbackStack_.push_back(input);
  ensureType(input, false);
  fallbackStack_.pop_back();
}

void DeclarationTransformer::transformAndReplaceLatePaintedStatements() {
  // This is a `while` loop because `handleSymbolAccessibilityError` can see additional import aliases marked as
  // visible during error handling which must now be included in the output and themselves checked for errors.
  while (!lateMarkedStatements_.empty()) {
    ast::Node* next = lateMarkedStatements_.front();
    lateMarkedStatements_.erase(lateMarkedStatements_.begin());
    bool saveNeedsDeclare = needsDeclare_;
    needsDeclare_ = next->parent != nullptr && ast::isSourceFile(next->parent);
    bool result = transformTopLevelDeclaration(next);
    needsDeclare_ = saveNeedsDeclare;
    lateStatementReplacementMap_[next] = result;
  }
}

DeclarationTransformer::SavedDiagnosticContext DeclarationTransformer::setupDiagnosticContext(
    ast::Node* input, bool& canProduceDiagnostic) {
  canProduceDiagnostic = canProduceDiagnostics(input);
  SavedDiagnosticContext saved{diagnosticContext_, errorNameNode_, suppressNewDiagnosticContexts_};
  bool shouldEnterSuppressNewDiagnosticsContextContext =
      (input->kind == ast::Kind::TypeLiteral || input->kind == ast::Kind::MappedType) &&
      !(input->parent->kind == ast::Kind::TypeAliasDeclaration ||
        input->parent->kind == ast::Kind::JSTypeAliasDeclaration);
  if (canProduceDiagnostic && !suppressNewDiagnosticContexts_) {
    diagnosticContext_ = diagnosticContextForNode(input);
  }
  if (shouldEnterSuppressNewDiagnosticsContextContext) {
    suppressNewDiagnosticContexts_ = true;
  }
  return saved;
}

void DeclarationTransformer::restoreDiagnosticContext(const SavedDiagnosticContext& saved) {
  diagnosticContext_ = saved.diagnosticContext;
  errorNameNode_ = saved.errorNameNode;
  suppressNewDiagnosticContexts_ = saved.suppressNewDiagnosticContexts;
}

bool DeclarationTransformer::visitDeclarationSubtree(ast::Node* input) {
  if (shouldStripInternal(input)) {
    return false;
  }
  if (ast::isDeclaration(input)) {
    if (isDeclarationAndNotVisible(*resolver_, input)) {
      return false;
    }
    if (ast::hasDynamicName(input)) {
      if (isolatedDeclarations_) {
        // Classes and object literals usually elide properties with computed names that are not of a literal type
        // In isolated declarations TSC needs to error on these as we don't know the type in a DTE.
        if (!resolver_->isDefinitelyReferenceToGlobalSymbolObject(input->name()->expression())) {
          if (ast::isClassDeclaration(input->parent) || ast::isObjectLiteralExpression(input->parent)) {
            addDiagnostic(checker::newDiagnosticForNode(
                input,
                diagnostics::
                    Computed_property_names_on_class_or_object_literals_cannot_be_inferred_with_isolatedDeclarations));
            return false;
          }
          if ((ast::isInterfaceDeclaration(input->parent) || ast::isTypeLiteralNode(input->parent)) &&
              !ast::isEntityNameExpression(input->name()->expression())) {
            // Type declarations just need to double-check that the input computed name is an entity name expression
            addDiagnostic(checker::newDiagnosticForNode(
                input,
                diagnostics::
                    Computed_properties_must_be_number_or_string_literals_variables_or_dotted_expressions_with_isolatedDeclarations));
            return false;
          }
        }
      } else if (!resolver_->isLateBound(input) || !ast::isEntityNameExpression(input->name()->expression())) {
        return false;
      }
    }
  }
  // Elide implementation signatures from overload sets
  if (ast::isFunctionLike(input) && resolver_->isImplementationOfOverload(input)) {
    return false;
  }
  if (input->kind == ast::Kind::SemicolonClassElement) {
    return false;
  }
  if (ast::isHeritageClause(input)) {
    std::span<ast::Node* const> types = input->asHeritageClause()->types->nodes;
    if (types.empty() || (types.size() == 1 && ast::nodeIsMissing(types[0]))) {
      return false;
    }
  }
  ast::Node* previousEnclosingDeclaration = enclosingDeclaration_;
  if (isEnclosingDeclaration(input)) {
    enclosingDeclaration_ = input;
  }
  bool canProduceDiagnostic = false;
  SavedDiagnosticContext savedDiag = setupDiagnosticContext(input, canProduceDiagnostic);
  bool result = true;
  switch (input->kind) {
    case ast::Kind::MappedType: {
      auto* mapped = input->asMappedTypeNode();
      visit(mapped->typeParameter);
      visit(mapped->nameType);
      visit(mapped->type);
      break;
    }
    case ast::Kind::HeritageClause:
      result = transformHeritageClause(input);
      break;
    case ast::Kind::MethodSignature:
    case ast::Kind::MethodDeclaration:
      result = transformMethodLike(input);
      break;
    case ast::Kind::ConstructSignature:
      ensureTypeParams(input, input->typeParameterList());
      updateParamList(input, input->parameterList());
      ensureType(input, false);
      break;
    case ast::Kind::Constructor:
      updateParamList(input, input->parameterList());
      break;
    case ast::Kind::GetAccessor:
      if (ast::isPrivateIdentifier(input->name())) {
        result = false;
        break;
      }
      updateAccessorParamList(input, resolver_->getEffectiveDeclarationFlags(input, ast::ModifierFlags::Private) !=
                                         ast::ModifierFlags::None);
      ensureType(input, false);
      break;
    case ast::Kind::SetAccessor:
      if (ast::isPrivateIdentifier(input->name())) {
        result = false;
        break;
      }
      updateAccessorParamList(input, resolver_->getEffectiveDeclarationFlags(input, ast::ModifierFlags::Private) !=
                                         ast::ModifierFlags::None);
      break;
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
      result = transformPropertyOrSignature(input);
      break;
    case ast::Kind::CallSignature:
      ensureTypeParams(input, input->typeParameterList());
      updateParamList(input, input->parameterList());
      ensureType(input, false);
      break;
    case ast::Kind::IndexSignature:
      visit(input->type());
      updateParamList(input, input->parameterList());
      break;
    case ast::Kind::VariableDeclaration:
      result = transformVariableDeclaration(input);
      break;
    case ast::Kind::TypeParameter:
      if (isPrivateMethodTypeParameter(*resolver_, input) &&
          (input->asTypeParameterDeclaration()->defaultType != nullptr ||
           input->asTypeParameterDeclaration()->constraint != nullptr)) {
        break;
      }
      visitEachChild(input);
      break;
    case ast::Kind::ExpressionWithTypeArguments:
      if (ast::isEntityName(input->expression()) || ast::isEntityNameExpression(input->expression())) {
        checkEntityNameVisibility(input->expression(), enclosingDeclaration_);
      }
      visitEachChild(input);
      break;
    case ast::Kind::TypeReference:
      checkEntityNameVisibility(input->asTypeReferenceNode()->typeName, enclosingDeclaration_);
      visitEachChild(input);
      break;
    case ast::Kind::ConditionalType:
      result = transformConditionalTypeNode(input);
      break;
    case ast::Kind::FunctionType:
    case ast::Kind::ConstructorType:
      visitNodes(input->typeParameters());
      updateParamList(input, input->parameterList());
      visit(input->type());
      break;
    case ast::Kind::ImportType:
      if (ast::isLiteralImportTypeNode(input)) {
        visitNodes(input->typeArguments());
      }
      break;
    case ast::Kind::TypeQuery:
      checkEntityNameVisibility(input->asTypeQueryNode()->exprName, enclosingDeclaration_);
      visitEachChild(input);
      break;
    case ast::Kind::QualifiedName:
      if (input->asQualifiedName()->right->kind == ast::Kind::PrivateIdentifier) {
        addDiagnostic(checker::newDiagnosticForNode(
            input,
            diagnostics::
                Declaration_emit_elides_private_members_but_0_refers_to_a_private_member_Write_an_explicit_type_here,
            {std::string(input->asQualifiedName()->right->text())}));
      }
      visitEachChild(input);
      break;
    // Go transformJSDoc*: JSDoc types are rewritten to the TypeScript types they stand for, visiting the same parts.
    case ast::Kind::JSDocTypeExpression:
    case ast::Kind::JSDocNullableType:
    case ast::Kind::JSDocNonNullableType:
    case ast::Kind::JSDocOptionalType:
    case ast::Kind::JSDocVariadicType:
      visit(input->type());
      break;
    case ast::Kind::JSDocTypeLiteral:
      visitNodes(input->asJSDocTypeLiteral()->jsDocPropertyTags);
      break;
    case ast::Kind::JSDocPropertyTag:
      visit(input->asJSDocParameterOrPropertyTag()->tagName);
      visit(input->asJSDocParameterOrPropertyTag()->typeExpression);
      break;
    case ast::Kind::JSDocAllType:
      break;
    default:
      visitEachChild(input);
      break;
  }
  if (result && canProduceDiagnostic && ast::hasDynamicName(input)) {
    checkName(input);
  }
  enclosingDeclaration_ = previousEnclosingDeclaration;
  restoreDiagnosticContext(savedDiag);
  return result;
}

void DeclarationTransformer::checkName(ast::Node* node) {
  SymbolAccessibilityDiagnosticContext oldDiag = diagnosticContext_;
  if (!suppressNewDiagnosticContexts_) {
    diagnosticContext_ = diagnosticContextForNodeName(node);
  }
  errorNameNode_ = node->name();
  ast::Node* entityName = node->name()->expression();
  checkEntityNameVisibility(entityName, enclosingDeclaration_);
  if (!suppressNewDiagnosticContexts_) {
    diagnosticContext_ = oldDiag;
  }
  errorNameNode_ = nullptr;
}

bool DeclarationTransformer::transformHeritageClause(ast::Node* clause) {
  auto* heritage = clause->asHeritageClause();
  std::vector<ast::Node*> retainedClauses;
  for (ast::Node* t : heritage->types->nodes) {
    ast::Node* name = ast::getHeritageClauseElementName(t);
    if (ast::isEntityName(name) || ast::isEntityNameExpression(name) ||
        (heritage->token == ast::Kind::ExtendsKeyword && ast::isExpressionWithTypeArguments(t) &&
         t->expression()->kind == ast::Kind::NullKeyword)) {
      retainedClauses.push_back(t);
    }
  }
  if (retainedClauses.empty()) {
    return false;  // elide empty clause
  }
  visitNodes(retainedClauses);
  return true;
}

bool DeclarationTransformer::transformConditionalTypeNode(ast::Node* input) {
  auto* conditional = input->asConditionalTypeNode();
  visit(conditional->checkType);
  visit(conditional->extendsType);
  ast::Node* oldEnclosingDecl = enclosingDeclaration_;
  enclosingDeclaration_ = conditional->trueType;
  visit(conditional->trueType);
  enclosingDeclaration_ = oldEnclosingDecl;
  visit(conditional->falseType);
  return true;
}

bool DeclarationTransformer::transformVariableDeclaration(ast::Node* input) {
  if (currentSourceFile_->commonJSModuleIndicator != nullptr && ast::isVariableDeclarationInitializedToRequire(input)) {
    // A require becomes an import. Dynamic, nested and rest bindings are declared with their types.
    auto isCjsRequireImportableBinding = [](ast::Node* elem) {
      ast::Node* propertyName = elem->propertyName();
      return ast::isIdentifier(elem->name()) && elem->asBindingElement()->dotDotDotToken == nullptr &&
             (propertyName == nullptr || !ast::isDynamicName(propertyName));
    };
    if (!ast::isObjectBindingPattern(input->name()) ||
        std::ranges::all_of(input->name()->elements(), isCjsRequireImportableBinding)) {
      return true;
    }
    std::vector<ast::Node*> declared;
    for (ast::Node* elem : input->name()->elements()) {
      if (!isCjsRequireImportableBinding(elem)) {
        declared.push_back(elem);
      }
    }
    return recreateBindingElements(declared);
  }
  if (ast::isBindingPattern(input->name())) {
    bool hasAnyBindingInitializers = false;
    std::function<bool(ast::Node*)> anyInitializer = [&](ast::Node* pattern) {
      for (ast::Node* elem : pattern->elements()) {
        if (!ast::isBindingElement(elem)) {
          continue;
        }
        if (elem->initializer() != nullptr ||
            (elem->name() != nullptr && ast::isBindingPattern(elem->name()) && anyInitializer(elem->name()))) {
          return true;
        }
      }
      return false;
    };
    hasAnyBindingInitializers = anyInitializer(input->name());
    if (hasAnyBindingInitializers) {
      return recreateBindingElements(input->name()->elements());
    }
  }
  // Variable declaration types also suppress new diagnostic contexts, provided the contexts wouldn't be made for
  // binding pattern types
  suppressNewDiagnosticContexts_ = true;
  visitBindingName(input->name());
  ensureType(input, false);
  ensureNoInitializer(input);
  return true;
}

bool DeclarationTransformer::recreateBindingElements(std::span<ast::Node* const> elements) {
  bool any = false;
  for (ast::Node* elem : elements) {
    any = recreateBindingElement(elem) || any;
  }
  return any;
}

bool DeclarationTransformer::recreateBindingElement(ast::Node* e) {
  if (e->name() == nullptr) {
    return false;
  }
  if (!getBindingNameVisible(*resolver_, e)) {
    return false;
  }
  if (ast::isBindingPattern(e->name())) {
    return recreateBindingElements(e->name()->elements());
  }
  ensureType(e, false);
  return true;
}

bool DeclarationTransformer::transformPropertyOrSignature(ast::Node* input) {
  if (ast::isPrivateIdentifier(input->name())) {
    return false;
  }
  ensureType(input, false);
  ensureNoInitializer(input);
  return true;
}

void DeclarationTransformer::updateAccessorParamList(ast::Node* input, bool isPrivate) {
  bool hasThis = false;
  if (!isPrivate) {
    if (ast::Node* thisParam = ast::getThisParameter(input); thisParam != nullptr) {
      ensureParameter(thisParam);
      hasThis = true;
    }
  }
  if (ast::isSetAccessorDeclaration(input) && !isPrivate) {
    std::span<ast::Node* const> params = input->parameters();
    if (hasThis && params.size() >= 2) {
      ensureParameter(params[1]);
    } else if (!hasThis && !params.empty()) {
      ensureParameter(params[0]);
    }
  }
}

bool DeclarationTransformer::transformMethodLike(ast::Node* input) {
  if (resolver_->getEffectiveDeclarationFlags(input, ast::ModifierFlags::Private) != ast::ModifierFlags::None) {
    // Go omitPrivateMethodType: a private method becomes a property with no type.
    ast::Symbol* symbol = ast::nodeSymbol(input);
    return !(symbol != nullptr && !symbol->declarations().empty() && symbol->declarations()[0] != input);
  }
  if (ast::isPrivateIdentifier(input->name())) {
    return false;
  }
  ensureTypeParams(input, input->typeParameterList());
  updateParamList(input, input->parameterList());
  ensureType(input, false);
  return true;
}

bool DeclarationTransformer::visitDeclarationStatements(ast::Node* input) {
  if (shouldStripInternal(input)) {
    return false;
  }
  switch (input->kind) {
    case ast::Kind::ExportDeclaration:
      return true;
    case ast::Kind::ExportAssignment:
      return transformExportAssignment(input, input, input->expression(), input->asExportAssignment()->isExportEquals);
    default: {
      // Go stores the replacement and transforms again when the stored replacement is nil.
      auto it = lateStatementReplacementMap_.find(input);
      if (it == lateStatementReplacementMap_.end() || !it->second) {
        lateStatementReplacementMap_[input] = transformTopLevelDeclaration(input);
      }
      return true;
    }
  }
}

bool DeclarationTransformer::transformExportAssignment(ast::Node* input, ast::Node* assignment, ast::Node* expression,
                                                       bool /*isExportEquals*/) {
  if (ast::isIdentifier(expression) && (ast::isSourceFile(input->parent) || ast::isModuleBlock(input->parent))) {
    return true;
  }
  diagnosticContext_ = customDiagnosticContext(
      [input](const printer::SymbolAccessibilityResult&) -> std::optional<SymbolAccessibilityDiagnostic> {
        return SymbolAccessibilityDiagnostic{
            input, &diagnostics::Default_export_of_the_module_has_or_is_using_private_name_0, nullptr};
      });
  fallbackStack_.push_back(assignment);
  ast::Node* unwrapped = ast::skipOuterExpressions(expression, ast::OuterExpressionKinds::ExpressionTypePassthrough);
  if (ast::isClassExpression(unwrapped)) {
    transformClassExpressionToDeclaration(unwrapped);
    fallbackStack_.pop_back();
    return true;
  }
  if (ast::isFunctionLike(unwrapped)) {
    ast::Node* sig = unwrapped->functionLikeData()->fullSignature;
    if (sig == nullptr) {
      sig = assignment->type();
    }
    if (sig == nullptr) {
      ensureTypeParams(unwrapped, unwrapped->typeParameterList());
      updateParamList(unwrapped, unwrapped->parameterList());
      ensureType(unwrapped, false);
    } else {
      visit(sig);
    }
    fallbackStack_.pop_back();
    return true;
  }
  bool hasInitializer = false;
  if (ast::isPrimitiveLiteralValue(unwrapParenthesizedExpression(expression), true)) {
    hasInitializer = resolver_->createLiteralConstValue(assignment, this) != nullptr;
  }
  if (!hasInitializer) {
    ensureType(assignment, false);
  }
  fallbackStack_.pop_back();
  return true;
}

void DeclarationTransformer::ensureType(ast::Node* node, bool ignorePrivate) {
  if (!ignorePrivate &&
      resolver_->getEffectiveDeclarationFlags(node, ast::ModifierFlags::Private) != ast::ModifierFlags::None) {
    // Private nodes emit no types (except private parameter properties, whose parameter types are actually visible)
    return;
  }
  if (shouldPrintWithInitializer(node)) {
    // Literal const declarations will have an initializer ensured rather than a type
    return;
  }
  if (!ast::isExportAssignment(node) && !ast::isBindingElement(node) && node->type() != nullptr &&
      (!ast::isParameterDeclaration(node) ||
       !resolver_->requiresAddingImplicitUndefined(node, nullptr, enclosingDeclaration_))) {
    if (ast::isSourceFileJS(currentSourceFile_)) {
      // JS types have a heap of constructs we can't directly emit into .d.ts files; the node builder contains logic
      // to remap those where possible, so we invoke it here
      nodebuilder::Flags jsFlags = kDeclarationEmitNodeBuilderFlags;
      if (inClassExpressionDeclaration_) {
        jsFlags &= ~nodebuilder::Flags::WriteClassExpressionAsTypeLiteral;
      }
      if (resolver_->tryJSTypeNodeToTypeNode(node->type(), enclosingDeclaration_, jsFlags,
                                             kDeclarationEmitInternalNodeBuilderFlags, this) != nullptr) {
        return;
      }
      // otherwise, fall back to full serialization
    } else {
      visit(node->type());
      return;
    }
  }
  ast::Node* oldErrorNameNode = errorNameNode_;
  errorNameNode_ = node->name();
  SymbolAccessibilityDiagnosticContext oldDiag;
  if (!suppressNewDiagnosticContexts_) {
    oldDiag = diagnosticContext_;
    if (canProduceDiagnostics(node)) {
      diagnosticContext_ = diagnosticContextForNode(node);
    }
  }
  nodebuilder::Flags flags = kDeclarationEmitNodeBuilderFlags;
  if (inClassExpressionDeclaration_) {
    flags &= ~nodebuilder::Flags::WriteClassExpressionAsTypeLiteral;
  }
  if (ast::hasInferredType(node)) {
    resolver_->createTypeOfDeclaration(node, enclosingDeclaration_, flags, kDeclarationEmitInternalNodeBuilderFlags,
                                       this);
  } else if (ast::isFunctionLike(node)) {
    resolver_->createReturnTypeOfSignatureDeclaration(node, enclosingDeclaration_, flags,
                                                      kDeclarationEmitInternalNodeBuilderFlags, this);
  } else {
    core::fatal("ensureType: unexpected node");
  }
  errorNameNode_ = oldErrorNameNode;
  if (!suppressNewDiagnosticContexts_) {
    diagnosticContext_ = oldDiag;
  }
}

bool DeclarationTransformer::shouldPrintWithInitializer(ast::Node* node) {
  return canHaveLiteralInitializer(*resolver_, node) && node->initializer() != nullptr &&
         resolver_->isLiteralConstDeclaration(node);
}

void DeclarationTransformer::checkEntityNameVisibility(ast::Node* entityName, ast::Node* enclosingDeclaration) {
  printer::SymbolAccessibilityResult visibilityResult =
      resolver_->isEntityNameVisible(entityName, enclosingDeclaration);
  handleSymbolAccessibilityError(visibilityResult);
}

// Transforms the direct child of a source file into zero or more replacement statements
bool DeclarationTransformer::transformTopLevelDeclaration(ast::Node* input) {
  if (!lateMarkedStatements_.empty()) {
    std::erase(lateMarkedStatements_, input);
  }
  if (shouldStripInternal(input)) {
    return false;
  }
  if (input->kind == ast::Kind::ImportEqualsDeclaration) {
    return transformImportEqualsDeclaration(input);
  }
  if (input->kind == ast::Kind::ImportDeclaration || input->kind == ast::Kind::JSImportDeclaration) {
    return transformImportDeclaration(input);
  }
  if (ast::isDeclaration(input) && isDeclarationAndNotVisible(*resolver_, input)) {
    return false;
  }
  if (ast::isFunctionLike(input) && resolver_->isImplementationOfOverload(input)) {
    return false;
  }
  if (expandoHosts_.contains(input) || deferredExpandoAssignments_.contains(input)) {
    createFullExpandoBlock(input);
    return true;
  }
  ast::Node* previousEnclosingDeclaration = enclosingDeclaration_;
  if (isEnclosingDeclaration(input)) {
    enclosingDeclaration_ = input;
  }
  bool canProduceDiagnostic = canProduceDiagnostics(input);
  SymbolAccessibilityDiagnosticContext oldDiag = diagnosticContext_;
  ast::Node* oldName = errorNameNode_;
  if (canProduceDiagnostic) {
    diagnosticContext_ = diagnosticContextForNode(input);
  }
  bool saveNeedsDeclare = needsDeclare_;
  bool result = true;
  switch (input->kind) {
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
      needsDeclare_ = false;
      visit(input->type());
      visitNodes(input->typeParameters());
      break;
    case ast::Kind::InterfaceDeclaration:
      visitNodes(input->typeParameters());
      if (ast::NodeList* heritage = input->asInterfaceDeclaration()->heritageClauses; heritage != nullptr) {
        visitNodes(heritage->nodes);
      }
      visitNodes(input->members());
      break;
    case ast::Kind::FunctionDeclaration:
      if (resolver_->isExpandoFunctionDeclaration(input)) {
        reportExpandoFunctionErrors(input);
      }
      ensureTypeParams(input, input->typeParameterList());
      updateParamList(input, input->parameterList());
      ensureType(input, false);
      break;
    case ast::Kind::ModuleDeclaration:
      result = transformModuleDeclaration(input);
      break;
    case ast::Kind::ClassDeclaration:
      result = transformClassDeclaration(input);
      break;
    case ast::Kind::VariableStatement:
      result = transformVariableStatement(input);
      break;
    case ast::Kind::EnumDeclaration:
      // Go transformEnumDeclaration: each member is written with its value.
      for (ast::Node* m : input->members()) {
        if (shouldStripInternal(m)) {
          continue;
        }
        evaluator::Result enumValue = resolver_->getEnumMemberValue(m);
        if (isolatedDeclarations_ && m->initializer() != nullptr && enumValue.hasExternalReferences &&
            // This will be its own compiler error instead, so don't report.
            !ast::isComputedPropertyName(m->name())) {
          addDiagnostic(checker::newDiagnosticForNode(
              m,
              diagnostics::
                  Enum_member_initializers_must_be_computable_without_references_to_external_symbols_with_isolatedDeclarations));
        }
      }
      break;
    default:
      core::fatal("Unhandled top-level node in declaration emit");
  }
  enclosingDeclaration_ = previousEnclosingDeclaration;
  diagnosticContext_ = oldDiag;
  needsDeclare_ = saveNeedsDeclare;
  errorNameNode_ = oldName;
  return result;
}

bool DeclarationTransformer::transformModuleDeclaration(ast::Node* input) {
  bool saveNeedsDeclare = needsDeclare_;
  needsDeclare_ = false;
  ast::Node* inner = input->body();
  visit(input->asModuleDeclaration()->attributes);
  if (inner != nullptr && inner->kind == ast::Kind::ModuleBlock) {
    visitNodes(inner->statements());
    transformAndReplaceLatePaintedStatements();
    needsDeclare_ = saveNeedsDeclare;
    return true;
  }
  if (inner != nullptr) {
    visit(inner);
    lateStatementReplacementMap_.erase(inner);
  }
  return true;
}

void DeclarationTransformer::buildClassMembers(ast::Node* classNode) {
  if (ast::Node* ctor = ast::getFirstConstructorWithBody(classNode); ctor != nullptr) {
    SymbolAccessibilityDiagnosticContext oldDiag = diagnosticContext_;
    for (ast::Node* param : ctor->parameters()) {
      if (!ast::hasSyntacticModifier(param, ast::ModifierFlags::ParameterPropertyModifier) ||
          shouldStripInternal(param)) {
        continue;
      }
      diagnosticContext_ = diagnosticContextForNode(param);
      if (param->name()->kind == ast::Kind::Identifier) {
        ensureType(param, false);
        ensureNoInitializer(param);
      } else {
        walkBindingPattern(param->name(), param);
      }
    }
    diagnosticContext_ = oldDiag;
  }
  resolver_->createLateBoundIndexSignatures(classNode, enclosingDeclaration_, kDeclarationEmitNodeBuilderFlags,
                                            kDeclarationEmitInternalNodeBuilderFlags, this);
  visitNodes(classNode->members());
}

namespace {

// Go isClassExtendingNull.
bool isClassExtendingNull(ast::Node* node) {
  ast::Node* extendsClause = ast::getHeritageClause(node, ast::Kind::ExtendsKeyword);
  if (extendsClause == nullptr) {
    return false;
  }
  ast::NodeList* types = extendsClause->asHeritageClause()->types;
  if (types == nullptr || types->nodes.size() != 1) {
    return false;
  }
  ast::Node* expr = types->nodes[0]->expression();
  return expr != nullptr && expr->kind == ast::Kind::NullKeyword;
}

// Go transformers.IsSimpleInlineableExpression.
bool isSimpleInlineableExpression(ast::Node* expression) {
  return !ast::isIdentifier(expression) && (ast::isStringLiteralLike(expression) || ast::isNumericLiteral(expression) ||
                                            ast::isKeyword(expression->kind));
}

}  // namespace

// Go getThisPropertyAssignmentKey: a member is named by its text when it has one, and by its node otherwise.
DeclarationTransformer::ThisPropertyAssignmentKey DeclarationTransformer::getThisPropertyAssignmentKey(ast::Node* name,
                                                                                                       ast::Node* node,
                                                                                                       bool isStatic) {
  bool isPrivate = name != nullptr && ast::isPrivateIdentifier(name);
  if (name != nullptr && !ast::isDynamicName(name)) {
    if (std::string nameText; ast::tryGetTextOfPropertyName(name, nameText)) {
      return {std::move(nameText), nullptr, isStatic, isPrivate};
    }
  }
  return {{}, node, isStatic, isPrivate};
}

// Go visitThisPropertyAssignments: an assignment to `this` in the class's own bodies declares a property, whose
// type is serialized.
bool DeclarationTransformer::visitThisPropertyAssignments(ast::Node* node) {
  ast::Node* thisContainer = ast::getThisContainer(node, false, false);
  ast::Node* thisTarget = thisContainer->parent;
  if (thisTarget == nullptr) {
    return false;  // thisContainer was source file, can't have expando-this
  }
  bool isStatic = ast::hasStaticModifier(thisContainer) || ast::isClassStaticBlockDeclaration(thisContainer);
  if (thisTarget != enclosingDeclaration_) {
    return false;  // stop searching within new `this` contexts
  }
  [&] {
    if (ast::getAssignmentDeclarationKind(node) != ast::JSDeclarationKind::ThisProperty) {
      return;
    }
    ast::Node* name = ast::getNameOfDeclaration(node);
    ast::Node* base = resolver_->getReferencedMemberValueDeclaration(node);
    ThisPropertyAssignmentKey key = getThisPropertyAssignmentKey(name, node, isStatic);
    if (base == nullptr || !seenProperties_.insert(std::move(key)).second) {
      return;
    }
    // A property the base type provides is skipped; see checkKindsOfPropertyMemberOverrides.
    if (ast::NodeList* heritage = thisTarget->classLikeData()->heritageClauses;
        heritage != nullptr && !heritage->nodes.empty() && !isClassExtendingNull(thisTarget)) {
      // Add an isolated declarations error on this class - we can't know how to transform this prop into an
      // assignment without referring to type information
      reportInferenceFallback(thisTarget);
      if (resolver_->isThisPropertyAssignmentDeclarationRedundant(node)) {
        return;
      }
    }
    if (ast::hasDynamicName(node)) {
      if (!isSimpleInlineableExpression(name)) {
        return;  // Member either becomes an index signature or is a reassignment
      }
      checkName(node);
    }
    if (ast::getTextOfPropertyName(name) == "constructor") {
      return;  // `constructor` is a builtin class member, not allowed to redeclare it
    }
    ensureType(node, false);
  }();
  return node->forEachChild([this](ast::Node* child) { return visitThisPropertyAssignments(child); });
}

// Go collectThisPropertyAssignments.
void DeclarationTransformer::collectThisPropertyAssignments(ast::Node* classNode) {
  seenProperties_.clear();
  for (ast::Node* member : classNode->members()) {
    if (member->name() != nullptr) {
      seenProperties_.insert(getThisPropertyAssignmentKey(member->name(), member, ast::isStatic(member)));
    }
  }
  for (ast::Node* member : classNode->members()) {
    member->forEachChild([this](ast::Node* child) { return visitThisPropertyAssignments(child); });
  }
  seenProperties_.clear();
}

// Go transformClassExpressionToDeclaration: a class expression exported by assignment is written as a class
// declaration.
void DeclarationTransformer::transformClassExpressionToDeclaration(ast::Node* classExpr) {
  ast::Node* previousEnclosingDeclaration = enclosingDeclaration_;
  enclosingDeclaration_ = classExpr;
  bool previousInClassExpressionDeclaration = inClassExpressionDeclaration_;
  inClassExpressionDeclaration_ = true;
  if (ast::isInJSFile(classExpr)) {
    collectThisPropertyAssignments(classExpr);
  }
  buildClassMembers(classExpr);
  ensureTypeParams(classExpr, classExpr->typeParameterList());
  if (ast::NodeList* heritage = classExpr->classLikeData()->heritageClauses; heritage != nullptr) {
    visitNodes(heritage->nodes);
  }
  enclosingDeclaration_ = previousEnclosingDeclaration;
  inClassExpressionDeclaration_ = previousInClassExpressionDeclaration;
}

bool DeclarationTransformer::transformClassDeclaration(ast::Node* input) {
  ast::Node* previousEnclosingDeclaration = enclosingDeclaration_;
  enclosingDeclaration_ = input;
  errorNameNode_ = input->name();
  fallbackStack_.push_back(input);
  ensureTypeParams(input, input->typeParameterList());
  if (ast::isInJSFile(input)) {
    collectThisPropertyAssignments(input);
  }
  buildClassMembers(input);
  ast::Node* extendsClause = ast::getClassExtendsHeritageElement(input);
  if (extendsClause != nullptr && !ast::isEntityNameExpression(extendsClause->expression()) &&
      extendsClause->expression()->kind != ast::Kind::NullKeyword) {
    // Add an isolated declarations error on this extends clause
    reportInferenceFallback(extendsClause->expression());
    // Go writes `const C_base: <type of the extends expression>` and extends C_base.
    diagnosticContext_ = customDiagnosticContext(
        [extendsClause,
         input](const printer::SymbolAccessibilityResult&) -> std::optional<SymbolAccessibilityDiagnostic> {
          return SymbolAccessibilityDiagnostic{
              extendsClause, &diagnostics::X_extends_clause_of_exported_class_0_has_or_is_using_private_name_1,
              input->name()};
        });
    resolver_->createTypeOfExpression(extendsClause->expression(), input, kDeclarationEmitNodeBuilderFlags,
                                      kDeclarationEmitInternalNodeBuilderFlags, this);
    visitNodes(extendsClause->typeArguments());
    for (ast::Node* clause : input->asClassDeclaration()->heritageClauses->nodes) {
      if (clause->asHeritageClause()->token != ast::Kind::ExtendsKeyword) {
        visit(clause);  // should just be `implements`
      }
    }
  } else if (ast::NodeList* heritage = input->asClassDeclaration()->heritageClauses; heritage != nullptr) {
    visitNodes(heritage->nodes);
  }
  fallbackStack_.pop_back();
  enclosingDeclaration_ = previousEnclosingDeclaration;
  return true;
}

void DeclarationTransformer::walkBindingPattern(ast::Node* pattern, ast::Node* param) {
  for (ast::Node* elem : pattern->elements()) {
    if (ast::isOmittedExpression(elem)) {
      continue;
    }
    if (ast::isBindingPattern(elem->name())) {
      walkBindingPattern(elem->name(), param);
      continue;
    }
    ensureType(elem, false);
  }
}

bool DeclarationTransformer::transformVariableStatement(ast::Node* input) {
  std::span<ast::Node* const> declarations =
      input->asVariableStatement()->declarationList->asVariableDeclarationList()->declarations->nodes;
  bool visible =
      std::ranges::any_of(declarations, [&](ast::Node* decl) { return getBindingNameVisible(*resolver_, decl); });
  if (!visible) {
    return false;
  }
  bool any = false;
  for (ast::Node* decl : declarations) {
    any = visit(decl) || any;
  }
  return any;
}

void DeclarationTransformer::ensureTypeParams(ast::Node* node, ast::NodeList* params) {
  if (resolver_->getEffectiveDeclarationFlags(node, ast::ModifierFlags::Private) != ast::ModifierFlags::None) {
    return;
  }
  if (params != nullptr) {
    visitNodes(params->nodes);
    // Go uses the visited list when it is non-nil.
    return;
  }
  ast::Node* oldErrorNameNode = errorNameNode_;
  errorNameNode_ = node->name();
  SymbolAccessibilityDiagnosticContext oldDiag;
  if (!suppressNewDiagnosticContexts_) {
    oldDiag = diagnosticContext_;
    if (canProduceDiagnostics(node)) {
      diagnosticContext_ = diagnosticContextForNode(node);
    }
  }
  if (node->functionLikeData() != nullptr && node->functionLikeData()->fullSignature != nullptr) {
    resolver_->createTypeParametersOfSignatureDeclaration(node, enclosingDeclaration_, kDeclarationEmitNodeBuilderFlags,
                                                          kDeclarationEmitInternalNodeBuilderFlags, this);
  }
  errorNameNode_ = oldErrorNameNode;
  if (!suppressNewDiagnosticContexts_) {
    diagnosticContext_ = oldDiag;
  }
}

void DeclarationTransformer::updateParamList(ast::Node* node, ast::NodeList* params) {
  if (resolver_->getEffectiveDeclarationFlags(node, ast::ModifierFlags::Private) != ast::ModifierFlags::None ||
      params == nullptr || params->nodes.empty()) {
    return;
  }
  for (ast::Node* p : params->nodes) {
    ensureParameter(p);
  }
}

void DeclarationTransformer::ensureParameter(ast::Node* p) {
  SymbolAccessibilityDiagnosticContext oldDiag = diagnosticContext_;
  if (!suppressNewDiagnosticContexts_) {
    diagnosticContext_ = diagnosticContextForNode(p);
  }
  resolver_->isOptionalParameter(p);
  visitBindingName(p->name());
  ensureType(p, true);
  ensureNoInitializer(p);
  diagnosticContext_ = oldDiag;
}

void DeclarationTransformer::ensureNoInitializer(ast::Node* node) {
  if (shouldPrintWithInitializer(node)) {
    ast::Node* unwrappedInitializer = unwrapParenthesizedExpression(node->initializer());
    if (!ast::isPrimitiveLiteralValue(unwrappedInitializer, true)) {
      reportInferenceFallback(node);
    }
    resolver_->createLiteralConstValue(node, this);
  }
}

void DeclarationTransformer::visitBindingName(ast::Node* node) {
  if (node == nullptr) {
    return;
  }
  switch (node->kind) {
    case ast::Kind::ArrayBindingPattern:
    case ast::Kind::ObjectBindingPattern:
      for (ast::Node* e : node->elements()) {
        visitBindingName(e);
      }
      break;
    case ast::Kind::BindingElement:
      if (ast::Node* propertyName = node->asBindingElement()->propertyName;
          propertyName != nullptr && ast::isComputedPropertyName(propertyName) &&
          ast::isEntityNameExpression(propertyName->expression())) {
        checkEntityNameVisibility(propertyName->expression(), enclosingDeclaration_);
      }
      visitBindingName(node->name());
      break;
    default:
      break;
  }
}

// Go transformImportDeclaration: whether the import is kept, with the bindings that are visible.
bool DeclarationTransformer::transformImportDeclaration(ast::Node* decl) {
  ast::Node* importClause = decl->importClause();
  if (importClause == nullptr) {
    // import "mod" - possibly needed for side effects? (global interface patches, module augmentations, etc)
    return true;
  }
  // The `importClause` visibility corresponds to the default's visibility.
  bool visibleDefaultBinding = importClause->name() != nullptr && resolver_->isDeclarationVisible(importClause);
  ast::Node* namedBindings = importClause->asImportClause()->namedBindings;
  if (namedBindings == nullptr) {
    // No named bindings (either namespace or list), meaning the import is just default or should be elided
    return visibleDefaultBinding;
  }
  if (namedBindings->kind == ast::Kind::NamespaceImport) {
    // Namespace import (optionally with visible default)
    return resolver_->isDeclarationVisible(namedBindings) || visibleDefaultBinding;
  }
  // Named imports (optionally with visible default)
  bool anyBindingVisible = false;
  for (ast::Node* b : namedBindings->elements()) {
    if (resolver_->isDeclarationVisible(b)) {
      anyBindingVisible = true;
    }
  }
  if (anyBindingVisible || visibleDefaultBinding) {
    return true;
  }
  // Augmentation of export depends on import
  if (resolver_->isImportRequiredByAugmentation(decl)) {
    if (isolatedDeclarations_) {
      addDiagnostic(checker::newDiagnosticForNode(
          decl,
          diagnostics::
              Declaration_emit_for_this_file_requires_preserving_this_import_for_augmentations_This_is_not_supported_with_isolatedDeclarations));
    }
    return true;
  }
  // Nothing visible
  return false;
}

bool DeclarationTransformer::transformImportEqualsDeclaration(ast::Node* decl) {
  if (!resolver_->isDeclarationVisible(decl)) {
    return false;
  }
  ast::Node* moduleReference = decl->asImportEqualsDeclaration()->moduleReference;
  if (moduleReference->kind != ast::Kind::ExternalModuleReference) {
    SymbolAccessibilityDiagnosticContext oldDiag = diagnosticContext_;
    diagnosticContext_ = diagnosticContextForNode(decl);
    checkEntityNameVisibility(moduleReference, enclosingDeclaration_);
    diagnosticContext_ = oldDiag;
  }
  return true;
}

}  // namespace tspp::declarations
