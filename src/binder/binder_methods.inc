// Binder method declarations, spliced into class Binder (binder.hpp). One section per source file, in Go's
// order; keep in sync with the definitions.

// binder_1.cpp
std::string_view intern(std::string_view text);
Symbol* newSymbol(SymbolFlags flags, std::string_view name);
Symbol* declareSymbol(SymbolTable* symbolTable, Symbol* parent, Node* node, SymbolFlags includes, SymbolFlags excludes);
Symbol* declareSymbolEx(SymbolTable* symbolTable, Symbol* parent, Node* node, SymbolFlags includes,
                        SymbolFlags excludes, bool isReplaceableByMethod, bool isComputedName);
std::string_view getDeclarationName(Node* node);
std::string getDisplayName(Node* node);
Symbol* declareModuleMember(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes);
Symbol* declareClassMember(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes);
Symbol* declareSourceFileMember(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes);
Symbol* declareSymbolAndAddToSymbolTable(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes);
FlowNode* newFlowNode(ast::FlowFlags flags);
FlowNode* newFlowNodeEx(ast::FlowFlags flags, Node* node, FlowNode* antecedent);
FlowLabel* createLoopLabel();
FlowLabel* createBranchLabel();
FlowNode* createReduceLabel(FlowLabel* target, FlowList* antecedents, FlowNode* antecedent);
FlowNode* createFlowCondition(ast::FlowFlags flags, FlowNode* antecedent, Node* expression);
FlowNode* createFlowMutation(ast::FlowFlags flags, FlowNode* antecedent, Node* node);
FlowNode* createFlowSwitchClause(FlowNode* antecedent, Node* switchStatement, int32_t clauseStart, int32_t clauseEnd);
FlowNode* createFlowCall(FlowNode* antecedent, Node* node);
FlowList* newFlowList(FlowNode* head, FlowList* tail);
FlowList* combineFlowLists(FlowList* head, FlowList* tail);
void addAntecedent(FlowLabel* label, FlowNode* antecedent);
FlowNode* finishFlowLabel(FlowLabel* label);

// binder_2.cpp
bool bind(Node* node);
void bindPropertyWorker(Node* node);
void bindSourceFileIfExternalModule();
void bindSourceFileAsExternalModule();
void bindModuleDeclaration(Node* node);
ast::ModuleInstanceState declareModuleSymbol(Node* node);
void bindNamespaceExportDeclaration(Node* node);
void bindImportClause(Node* node);
void bindExportDeclaration(Node* node);
void bindExportAssignment(Node* node);
void bindJsxAttributes(Node* node);
void bindJsxAttribute(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes);
void setExportContextFlag(Node* node);
bool hasExportDeclarations(Node* node);
void bindFunctionExpression(Node* node);
void bindCallExpression(Node* node);
bool setCommonJSModuleIndicator(Node* /*node*/);
bool isExternalOrCommonJSModule();
void bindClassLikeDeclaration(Node* node);
void bindPropertyOrMethodOrAccessor(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes);
void bindFunctionOrConstructorType(Node* node);
void addLateBoundAssignmentDeclarationToSymbol(Node* node, Symbol* symbol);
void bindModuleExportsAssignment(Node* node);
void bindExpandoPropertyAssignment(Node* node);
void bindDeferredExpandoAssignments();
void bindCommonJSTypeExports(Symbol* moduleSymbol);
void bindDeferredExpandoAssignment(Node* node);
void bindExportsOrObjectDefineProperty(Node* node);
void bindThisPropertyAssignment(Node* node);
std::pair<Symbol*, SymbolTable*> getThisClassAndSymbolTable();
void bindEnumDeclaration(Node* node);
void bindVariableDeclarationOrBindingElement(Node* node);
void bindParameter(Node* node);
void bindFunctionDeclaration(Node* node);
Node* getInferTypeContainer(Node* node);
void bindAnonymousDeclaration(Node* node, SymbolFlags symbolFlags, std::string_view name);
void bindBlockScopedDeclaration(Node* node, SymbolFlags symbolFlags, SymbolFlags symbolExcludes);
void bindTypeParameter(Node* node);
Symbol* lookupEntity(Node* node, Node* entityContainer);
Symbol* lookupName(std::string_view name, Node* nameContainer);
void checkContextualIdentifier(Node* node);
void checkPrivateIdentifier(Node* node);
const diagnostics::Message& getStrictModeIdentifierMessage(Node* node);

// binder_3.cpp
void checkStrictModeFunctionName(Node* node);
const diagnostics::Message& getStrictModeBlockScopeFunctionDeclarationMessage(Node* node);
void checkStrictModeBinaryExpression(Node* node);
void checkStrictModeCatchClause(Node* node);
void checkStrictModeDeleteExpression(Node* node);
void checkStrictModePostfixUnaryExpression(Node* node);
void checkStrictModePrefixUnaryExpression(Node* node);
void checkStrictModeWithStatement(Node* node);
void checkStrictModeLabeledStatement(Node* node);
void checkStrictModeEvalOrArguments(Node* contextNode, Node* name);
const diagnostics::Message& getStrictModeEvalOrArgumentsMessage(Node* node);
void bindContainer(Node* node, ContainerFlags containerFlags);
void declareCommonJSVariable(std::string_view name);
void bindChildren(Node* node);
void bindEachChild(Node* node);
void bindEach(std::span<Node* const> nodes);
void bindNodeList(NodeList* nodeList);
void bindModifiers(ast::ModifierList* modifiers);
void bindEachStatementFunctionsFirst(NodeList* statements);
FlowLabel* setContinueTarget(Node* node, FlowLabel* target);
void doWithConditionalBranches(core::FunctionRef<bool(Node*)> action, Node* value, FlowLabel* trueTarget,
                               FlowLabel* falseTarget);
void bindCondition(Node* node, FlowLabel* trueTarget, FlowLabel* falseTarget);
void bindIterativeStatement(Node* node, FlowLabel* breakTarget, FlowLabel* continueTarget);
void bindAssignmentTargetFlow(Node* node);
void bindDestructuringTargetFlow(Node* node);
void bindWhileStatement(Node* node);
void bindDoStatement(Node* node);
void bindForStatement(Node* node);
void bindForInOrForOfStatement(Node* node);
void bindIfStatement(Node* node);
void bindReturnStatement(Node* node);
void bindThrowStatement(Node* node);
void bindBreakStatement(Node* node);
void bindContinueStatement(Node* node);
void bindBreakOrContinueStatement(Node* label, FlowNode* currentTarget,
                                  core::FunctionRef<FlowNode*(ActiveLabel*)> getTarget);
ActiveLabel* findActiveLabel(std::string_view name);
void bindBreakOrContinueFlow(FlowLabel* flowLabel);

// binder_4.cpp
void bindTryStatement(Node* node);
void bindSwitchStatement(Node* node);
void bindCaseBlock(Node* node);
void bindCaseOrDefaultClause(Node* node);
void bindExpressionStatement(Node* node);
void maybeBindExpressionFlowIfCall(Node* node);
void bindLabeledStatement(Node* node);
void bindPrefixUnaryExpressionFlow(Node* node);
void bindPostfixUnaryExpressionFlow(Node* node);
void bindDestructuringAssignmentFlow(Node* node);
void bindBinaryExpressionFlow(Node* node);
void bindLogicalLikeExpression(Node* node, FlowLabel* trueTarget, FlowLabel* falseTarget);
void bindDeleteExpressionFlow(Node* node);
void bindConditionalExpressionFlow(Node* node);
void bindVariableDeclarationFlow(Node* node);
void bindInitializedVariableFlow(Node* node);
void bindAccessExpressionFlow(Node* node);
void bindOptionalChainFlow(Node* node);
void bindOptionalChain(Node* node, FlowLabel* trueTarget, FlowLabel* falseTarget);
void bindOptionalExpression(Node* node, FlowLabel* trueTarget, FlowLabel* falseTarget);
bool bindOptionalChainRest(Node* node);
void bindCallExpressionFlow(Node* node);
void bindNonNullExpressionFlow(Node* node);
void bindBindingElementFlow(Node* node);
void bindParameterFlow(Node* node);
void bindInitializer(Node* node);
void addToContainerChain(Node* next);
void addDeclarationToSymbol(Symbol* symbol, Node* node, SymbolFlags symbolFlags);
void errorOnFirstTokenArgs(Node* node, const diagnostics::Message& message, std::vector<std::string> args);
ast::DiagnosticPtr createDiagnosticForNode(Node* node, const diagnostics::Message& message,
                                           std::vector<std::string> args);
void addDiagnostic(ast::DiagnosticPtr diagnostic);
