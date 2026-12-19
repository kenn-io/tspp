---
type: Explanation
title: M4 inventory of tspp's checker state against the shared store
description: Inventory of checker state and its migration to the shared store.
generated: { by: claude-code/claude-opus-5.5, at: "2026-12-09T03:02:13Z" }
---

# M4 inventory: tspp's checker state against the shared store

Read-only research for M4, at tspp `main` `129d478` and Bun (github.com/oven-sh/bun) at `f5e8f628`. File and line
references are to those trees; `bun/` prefixes a path in Bun's repository. "Verified" means I read the code. "Inferred" means I
reasoned from code without running anything. Nothing here was built or run.

## Summary

**What has to move.** tspp's `Checker` (`src/checker/checker.hpp:3032-3362`) has about 286 data members. They fall
into these groups:

| Group | Count | Policy |
| --- | ---: | --- |
| Configuration and option flags | ~22 | frozen |
| Prelude: intrinsic types, signatures, mappers and global symbols made in the constructor and `initializeChecker` | ~100 | frozen, built once per program |
| Link stores | 30 | per field: shared, task-local or "doesn't fit" (accumulators, check-once flags) |
| Interning and memo maps | ~57, plus 5 `Relation` maps | |
| Recursion, limit and resolution stacks | ~25 | task-local, and order-dependent |
| Flow-analysis state | ~12 | task-local |
| Diagnostics and deferral state | 4 | travel with entries |
| Counters and id generators | 12 | |
| Scratch pools and printers | ~15 | per worker |

State outside `Checker` also has to move:
- About 50 lazily written fields on `Type`, `Signature` and `IndexInfo` (`src/checker/types.hpp:797-1131`).
- Lazily set `objectFlags` bits (72 write sites).
- Transient `ast::Symbol`s that the checker creates and mutates after creation.
- Mutable `SymbolTable`s.
- The process-global atomic node and symbol id counters (`src/ast/utilities.cpp:955-1020`).

There are about 194 direct writes to link fields and about 300 `LinkStore::get` calls. `get` allocates an entry even
when the caller only reads, so every read path has to change before tasks share anything.

**Largest and hottest.** Measured on VS Code with one checker (`docs/research/rust-ports-and-cpp.md` "Checker pool
with PGO and BOLT"), the checker arena holds 1.38 GB:
- 2.54M types.
- `valueSymbolLinks_`: 137 MB.
- Symbol arrays: 144 MB.
- Object types: 101 MB.

By write sites, the hot tables are:
- `valueSymbolLinks_.resolvedType`: 63 writes of `links->resolvedType` across stores, and 78 `get` calls.
- `symbolNodeLinks_`, `typeNodeLinks_` and `nodeLinks_`.
- `cachedTypes_`: 63 uses, 25 kinds.
- The relation maps.
- The intern maps: unions, intersections, instantiations and literals.

Access frequencies have not been measured. Step 0 below measures them.

**What blocks sharing types.** tspp's objects form a pointer graph whose identity is creation order:
- `Type::id` comes from a per-checker `typeCount_` (`src/checker/checker_4.cpp:1566`).
- Lazy fields are written into shared objects in place.
- Mappers are not interned, and an `InferenceTypeMapper` points at live inference state.
- Interning keys are 128-bit hashes over ids (`KeyBuilder`, `src/checker/types.cpp:300-360`).

Before a type made by one task can be published to another:
1. Every lazy field moves into a type-keyed table.
2. Every intern map becomes a shared find-or-add table, keyed only by published ids.
3. Transient symbols and the symbol tables they live in become publishable records, or are built whole inside one
   memoized computation.
4. Types live in program-lifetime arenas.

Bun avoided all of this by redesigning the data model:
- Hash-consed `TypeId`, `SigId` and `MapperId`, with a `LOCAL` bit.
- Transient symbols synthesized at bind time.
- Properties as records.
- 75 buffered tables and 2 file-local ones (`bun/src/sema/check/mod.rs:164-210`).

**Where type ids reach tspp's output.** The gate is byte-identical output, so this is the hardest question for M4.
Ids reach output in three places:
- The final tie-break of `compareTypes` (`src/checker/utilities.cpp:378`), which orders union members in printed
  messages.
- The increasing-id rule in `isDeeplyNestedType` (`src/checker/relater.cpp:1331`).
- `compareSymbols`' symbol-id tie-break (`utilities.cpp:155`), on lazily assigned global ids.

Bun replaced id order with `content_order` and `nesting_order` (`bun/src/sema/types.rs:4102,4216`). That is not
tsgo's order. tspp would need either the same substitution, proven never to change output on the corpus, or a rule
that distrusts a task whenever the id tie-break compares types made by different tasks. The second rule sends the
file to the serial last round. I recommend measuring first (Step 0).

**Order-dependent state** (section 1.5) falls into these kinds:
- Recursion and instantiation limits: depth 100, 5M instantiations per statement, flow depth 2000, relation
  complexity, and union size.
- Resolution cycles (`typeResolutions_`).
- Provisional placeholders: `resolvingSignature_`, `circularConstraintType_`, and variances that are computed but
  empty.
- Variance measurement.
- Relation entries that overflowed.
- Check-once flags whose diagnostics belong to whichever file runs them first.
- Diagnostics reported into an earlier file. Serial tspp drops them, because a file's diagnostics are collected right
  after it is checked (`src/compiler/program.cpp:188-191`).
- Deferred nodes pushed into another file.
- Accumulators such as `NodeCheckFlags` and `referenced`.

Bun has a rule for each of these (section 3). The store prototype has rank-ordered tables, provisional writes and a
last round, but no cycle, limit, accumulator or diagnostic-ownership machinery yet.

**Proposed order** (section 4). Each step keeps `scripts/check.sh --full --asan` green.

| Step | What | No behavior change? | Measured after it |
| --- | --- | --- | --- |
| 0 | A census: per file, the events Bun would distrust, and per table, the misses duplicated across pool checkers | yes, uncommitted | share of check time a last round would take, and which tables carry the duplicate work |
| 1 | Dense keys for nodes and symbols, id registries with a `LOCAL` bit, link reads that don't allocate, accessors for every lazy field | yes | single-thread time and RSS. Link memory should drop. |
| 2 | The prelude: intrinsic and global state built once and frozen. Pool checkers read it, with an overlay for lazy fields of prelude types. | yes, and the pool still matches tsgo at N checkers | per-checker RSS and the cost of the frozen-then-overlay read |
| 3 | Store mode with one task: the checker runs on `store::Task` in program order and commits per file | yes, and matches `--singleThreaded` | the real checker's single-thread store overhead, the goal M4a left inconclusive |
| 4 | Multi-task store mode with conservative trust: any order-dependent event sends the file to the last round | output must equal `--singleThreaded` at 1, 4, 16 and 64 threads | wall time, CPU, last-round share, discarded CPU |
| 5+ | Bun's finer rules, one at a time: cycles, limits, variance claims, commits within a file, early publish | | |

---

## 1. Mutable state inventory

### 1.1 Policies used below

- **Frozen.** Written before tasks start, then never again. The front end or the prelude fills it.
- **Shared.** Node- or symbol-keyed (`store::SharedTable`, stamped and snapshot-read), or record-keyed
  (`store::RecordTable`, stored in log order without stamps). A task writes its own part, and a commit publishes it,
  first writer wins.
- **Intern.** Identity-defining find-or-add, published when interned, not at commit (`store::RecordStore::intern`).
- **Task-local.** Only the writing task reads it (`store::TaskLocalTable`). This covers pure caches of published
  data and transient recursion state.
- **Ordered.** The serial answer depends on which file in program order reaches it first
  (`store::OrderedTable`, `src/store/ordered.hpp:15`). Trusted only if every earlier file is final.
- **Doesn't fit.** None of the store's write-once cells fit. Accumulators need an OR-merge. Check-once flags need
  ownership by file. Some values are mutated incrementally.

### 1.2 Counts

`checker.hpp:3032-3362`, counted by declaration. Seven or eight members declared over several lines are included by
hand.

| Kind | Count |
| --- | ---: |
| Link stores (`core::LinkStore`, `NodeLinkStore`, `SymbolLinkStore`) | 30 |
| `ankerl::unordered_dense` maps and sets | ~57 (46 in the "Intern & cache tables" block, `checker.hpp:3166-3257`) |
| `Relation` maps (identity, subtype, strict subtype, assignable, comparable) | 5 (`checker.hpp:3155-3159`) |
| Built-in `Type*` | 58, plus 7 `Signature*`, `IndexInfo*` and `TypePredicate*` (`checker.hpp:3258-3323`) |
| Global types and symbols from `initializeChecker` | 25 (`checker.hpp:3325-3350`) |
| Stacks and vectors | ~30 |
| `bool` flags | 21 |
| Integer counters | 12 |
| Lazily written fields on Type, Signature and IndexInfo objects | ~50 (section 1.3 D) |
| Direct writes of link fields (`links->x =` or `|=`) | 194 |
| `LinkStore` `get`, `tryGet` and `has` calls | ~300 `get`, 12 `tryGet` or `has` |

### 1.3 The groups

#### A. Configuration: frozen

These are written in the constructor (`src/checker/checker_1.cpp:144-207`) and never again:
- `program_`, `compilerOptions_`, `files_` and `fileIndexMap_` (`checker.hpp:3040-3044`).
- `languageVersion_` through `canCollectSymbolAliasAccessibilityData_` (`checker.hpp:3073-3087`).

They belong in one program-level object. Each pool checker currently copies them.

`id_` (`checker.hpp:3039`) comes from a process-global `nextCheckerId` (`checker_1.cpp:145`). Bun has no equivalent
and nothing in output reads it. Inferred: it only distinguishes checkers.

#### B. Prelude: frozen, built once per program

Each tsgo checker builds this identically, and tspp does too, per pool checker. It is created in a fixed order, so
its type ids (1..K) are the same in every checker.

- **Intrinsic and marker types.** 58 `Type*` (`checker.hpp:3259-3323`), made in the constructor
  (`checker_1.cpp:207-330`). This includes literal types made through the intern maps: `emptyStringType_`,
  `zeroType_`, and `typeofType_`, which is a union. So the prelude also writes entries in `stringLiteralTypes_`,
  `numberLiteralTypes_`, `bigintLiteralTypes_`, `unionTypes_` and `templateLiteralTypes_`.
- **Built-in signatures, index infos and the no-type-predicate sentinel** (`checker_1.cpp:296-320`).
- **Function mappers.** `reportUnreliableMapper_`, `uniqueLiteralMapper_`, `reportUnmeasurableMapper_`,
  `restrictiveMapper_` and `permissiveMapper_` (`checker_1.cpp:300-304`). They are `FunctionTypeMapper`s over
  `Checker` member functions (`src/checker/mapper.hpp`). Frozen, but they dispatch into the calling task's checker,
  and two of them set `reliabilityFlags_`, which is task state.
- **Global symbols.** `globals_`, `undefinedSymbol_`, `argumentsSymbol_`, `requireSymbol_`, `unknownSymbol_`,
  `globalThisSymbol_` and `primitiveTypeAliasSuggestions_` (`checker.hpp:3089-3106`). Built in
  `checker_1.cpp:207-225`.
- **Global merges in `initializeChecker`** (`checker_1.cpp:494-590`): `mergeGlobalSymbol`, global augmentations,
  pattern ambient modules (`patternAmbientModules_`, `checker.hpp:3326`), non-global module augmentations, and the
  `mergedSymbols_` link store (`checker.hpp:3113`, written by `recordMergedSymbol`, `checker_3.cpp:1016`). The merge
  calls `error(...)`, for duplicate declarations and for a `globalThis` conflict (`checker_1.cpp:500-507`). Each
  checker reports these again and the pool deduplicates them.
- **Global types** (`checker.hpp:3327-3350`), from `getGlobalType` (`checker_1.cpp:544-575`). Resolving them writes
  `declaredTypeLinks_` and `typeAliasLinks_` entries for lib symbols, `globalTypeCache_`, and `valueSymbolLinks_` for
  `undefined`, `arguments`, `unknown` and `globalThis` (`checker_1.cpp:540-543`). It can also report "Cannot find
  global type", which is a global diagnostic.

**Policy.** Frozen, but only if the lazy fields of prelude types live outside the objects (D below). Array's members,
for example, are resolved later by whichever file asks first. A frozen prelude has to come with record-keyed
overlays.

**Caveat.** `mergeSymbol` can still run during checking, through `combineSymbolTables` (`checker_3.cpp:649-660`). It
clones symbols and writes `mergedSymbols_`. So `mergedSymbols_` is frozen plus task-local writes, and a clone is a
transient symbol whose identity depends on its creator.

#### C. Link stores: 30, per field

The storage is in `src/core/linkstore.hpp` and `src/checker/links.hpp`:
- `NodeLinkStore` and `SymbolLinkStore` look entries up by a lazily assigned block id in a 3-level radix tree of
  `V*`.
- `core::LinkStore<K,V>` is a hash map from pointer to `V*`.
- `get` creates the entry. Reads through `get` therefore mutate the store, which is a data race once tasks share it.

"Writers" names the tsgo functions, which tspp ports one for one. "Bun" names the equivalent table in
`bun/src/sema/check/mod.rs:273-607`.

| Store (`checker.hpp`) | Key | Fields | Main writers (tspp) | Policy | Bun |
| --- | --- | --- | --- | --- | --- |
| `mergedSymbols_` 3113 | binder symbol | merged target | `recordMergedSymbol` `checker_3.cpp:1016`, from init and `combineSymbolTables` | frozen, plus task-local for lazy merges | merges done in the binder or loader |
| `symbolReferenceLinks_` 3114 | symbol | `referenceKinds` (OR-accumulated) | name resolution with `isUse` | **doesn't fit**: OR-merge, or task-local for own-file symbols | `symbol_reference_links` (unit set), `properties_referenced_before` (a union, written directly) |
| `nodeLinks_` 3115 (hash map) | node | `NodeCheckFlags` (OR), `declarationRequiresScopeChange`, `hasReportedStatementInAmbientContext` | ~22 `get` sites. Flags such as `TypeChecked`, `ContextChecked`, `InitializerIsUndefined(Computed)`, `InCheckIdentifier` (transient), capture flags. | split: transient and own-file flags task-local. `InitializerIsUndefined` shared (cycle via `TypeSystemPropertyName::InitializerIsUndefined`). `ContextChecked` shared with its signature. | `node_check_flags` (per checker), `context_checked`, `initializer_is_undefined` |
| `signatureLinks_` 3116 | call or decorator node | `resolvedSignature`, `effectsSignature`, `decoratorSignature` | `getResolvedSignature` `checker_2.cpp:2171-2200`: writes the `resolvingSignature_` placeholder, may keep an inner result, and does **not cache** when `flowLoopStack_` is non-empty. `checker_4.cpp:5271-5282` saves and restores it. `runWithoutResolvedSignatureCaching` (`services.cpp:47-70`, language service only) clears it. | expression-keyed: task-local for the visited file, shared otherwise. Placeholder = `writeProvisional`. The resolveCall diagnostics travel with it. | `calls` and `call_return_types` (of expressions), `call_diagnostics`, `diagnostics_of_re_resolved_calls`, `effects_signatures` |
| `symbolNodeLinks_` 3117 | identifier or declaration node | `resolvedSymbol` | `getResolvedSymbol`, `lateBindMember` `checker_3.cpp:565-607` | shared. The value is a binder symbol (frozen key) or a late-bound transient symbol (needs a record). | (resolution is in the binder or HIR) |
| `typeNodeLinks_` 3118 | type node | `resolvedType`, `outerTypeParameters` + `outerTypeParametersComputed` | `getTypeFromTypeNode` `checker_4.cpp:40`, `getOuterTypeParameters` | shared. "Computed, empty" encoding. | `type_node_types`, `outer_type_params` |
| `valueSymbolLinks_` 3119 | symbol (binder or transient) | `resolvedType`; `target` and `mapper` (set when a symbol is instantiated); `extra{writeType, nameType, containingType}` | the `getTypeOfSymbol` family `checker_3.cpp:2976+` (63 `resolvedType` writes across stores), late binding (`nameType`), union and intersection properties (`containingType`) | `resolvedType`: shared, symbol-keyed, with a "came from a resolution cycle" bit. `target`, `mapper`, `nameType` and `containingType`: content of the transient symbol's record. `writeType`: shared, with a cycle bit. **Largest store: 137 MB.** | `symbol_types`, `pat_types`, `circular_write_types` |
| `aliasSymbolLinks_` 3120 | alias symbol | `immediateTarget`, `aliasTarget`, `referenced` (OR), `typeOnlyDeclaration` | `resolveAlias` `checker_3.cpp:2726` (cycle: `AliasTarget` resolution), `markAliasReferenced` `checker_4.cpp:6814` | targets: shared, and ordered when circular. `referenced`: **doesn't fit** (OR-merge). | `circular_alias_targets` |
| `lateBoundLinks_` 3121 | member symbol | `lateSymbol` | `addDeclarationToLateBoundSymbol` `checker_3.cpp:614-646`, which also mutates the late symbol's flags and declarations | shared, published only with the whole late-bound table (`membersAndExportsLinks_`) | `late_bound` (per checker) |
| `typeAliasLinks_` 3122 | alias symbol | `declaredType`, `typeParameters`, `instantiations` (heap map), `isConstructorDeclaredProperty` | `getDeclaredTypeOfTypeAlias` (cycle: `DeclaredType`), `getTypeAliasInstantiation` `checker_4.cpp:946` | declared type and parameters: shared, with a cycle bit. `instantiations`: an **intern** table keyed by (symbol, argument list). | `declared_types`, `instantiations` |
| `declaredTypeLinks_` 3123 | class, interface or enum symbol | `declaredType`; `interfaceChecked`, `indexSignaturesChecked`, `typeParametersChecked`, `enumChecked` | `getDeclaredTypeOfSymbol` `checker_3.cpp:4122`. Flags at `checker_1.cpp:3709,4321,5435,5545,6672`. | `declaredType`: shared (a record value). Flags: **check-once**. Make the first declaring file in program order run the check, task-local (1.5 #10). | `declared_types`. Check-once results are file-owned diagnostics plus `View::hides`. |
| `spreadLinks_` 3124 | transient spread symbol | `leftSpread`, `rightSpread` | `checker_2.cpp:6151` | record content | properties are records |
| `membersAndExportsLinks_` 3125 | symbol | late-bound `tables[2]` | `getMembersOrExportsOfSymbol` | shared. The value is a frozen `SymbolTable` in program-lifetime storage. Duplicate-identifier diagnostics travel with it. | `late_bound` |
| `deferredSymbolLinks_` 3126 | transient symbol | `parent`, `constituents`, `writeConstituents` | deferred union or intersection properties | record content | `union_properties` |
| `mappedSymbolLinks_` 3127 | transient symbol | `keyType`, `syntheticOrigin` | `resolveMappedTypeMembers` | record content | `mapped_prop_types` (TypeId, Atom) |
| `reverseMappedSymbolLinks_` 3128 | transient symbol | `propertyType`, `mappedType`, `constraintType` | `resolveReverseMappedTypeMembers` | record content | `reverse_mapped_cache` |
| `moduleSymbolLinks_` 3129 | module symbol | `resolvedExports`, `typeOnlyExportStarMap` (heap map), `exportsChecked` | `getExportsOfModule` (export-star conflicts report diagnostics), `checker_1.cpp:6290-6333` | exports: shared, or frozen if computed after binding. `exportsChecked`: check-once. | the loader (`program.rs`) |
| `exportTypeLinks_` 3130 | symbol | `target`, `originatingImport` | `typeof import` | shared | |
| `enumMemberLinks_` 3131 | enum member node | `evaluator::Result value` | enum evaluation (also read by the emit resolver, `emitresolver.cpp:64-67`) | shared | `enum_values` |
| `assertionLinks_` 3132 | assertion node | `exprType` | `checkAssertion` | expression-keyed: task-local for the visited file | `expr_types` |
| `arrayLiteralLinks_` 3133 | array literal | `indicesComputed`, spread indices | syntax only | pure cache: task-local, or frozen at bind | `spread_indices_of_many` (per checker) |
| `computedNameLinks_` 3134 | computed name node | `hasName`, `name` | `grammarchecks.cpp:1598` | pure cache: task-local | |
| `sourceFileLinks_` 3135 | source file | `typeChecked`, `unusedChecked`, `externalHelpersModule`, `requestedExternalEmitHelpers` (OR), `deferredNodes` + set, `identifierCheckNodes`, local JSX names and factories, `jsxFragmentType` | `checkSourceFile` `checker_1.cpp:1436`. `checkNodeDeferred` `checker_1.cpp:1867` (**any task, any file**). | mostly task-local for the visited file. Deferred nodes pushed from another file's task: ordered (1.5 #12). `jsxFragmentType`: shared. | `deferred_nodes`, `jsx_fragment_types` |
| `varianceLinks_` 3136 | generic symbol | `variances`, `computed` | `getVariancesWorker` `relater.cpp:1897-1960`. A restart and the circular marker (computed with an empty list) make it order-dependent. | **ordered**, with claims (1.5 #8) | `variances`, `Claims` |
| `markedAssignmentSymbolLinks_` 3137 | symbol | `lastAssignmentPos`, `hasDefiniteAssignment` | `markNodeAssignments` `flow.cpp:2766-2793` | pure syntax and binding: frozen at bind, or a task-local pure cache | |
| `switchStatementLinks_` 3138, with `switchClauseTypeOfWitnesses_` 3211 | switch node | `exhaustiveState`, switch types; witnesses | flow narrowing | expression-keyed: task-local | |
| `jsxElementLinks_` 3139 | JSX node | flags, attribute type, namespace, implicit import container, `firstJSXTagInFile` | `jsx.cpp` | task-local for the visited file | `jsx_attributes_types` (file-local) |
| `containingSymbolLinks_` 3140 | symbol | accessibility-chain caches (heap maps) | symbol accessibility, used when printing | pure cache: task-local | |
| `declarationLinks_` 3141 and `declarationFileLinks_` 3145 | node or file | `isVisible`, `aliasesMarked` | the emit resolver (`emitsupport.cpp:43,202`, `emitresolver.cpp:73,121`) | task-local, used for declaration emit only | |

Two more symbol-keyed maps sit beside the link stores. `thisExpandos_` (3142) is a memo, task-local or shared.
`symbolTableAliasCache_` (3147) is a pure cache keyed by `SymbolTableID`, which is made of node and symbol ids
(`symbolaccessibility.cpp:41-52`).

#### D. Lazily written fields on objects

These turn a published type mutable. Each needs a record-keyed table, or must be computed before the object is
published. Definitions are in `src/checker/types.hpp`. The numbers in brackets count assignment sites found by grep;
setter helpers are not counted.

- **`ConstrainedType::resolvedBaseConstraint`** (882) [1, through an accessor]. Written by `getResolvedBaseConstraint`
  (`checker_4.cpp:3007`). Cycles use `circularConstraintType_`. Order-dependent when the constraint is cut short.
  Bun: `constraints`, `constraints_of_this_task`.
- **`StructuredType::members`, `properties` and `extra{signatures, indexInfos, objectTypeWithoutAbstractConstructSignatures}`**
  (886-904). Written by `setStructuredTypeMembers` (`checker_4.cpp:1683`) and `resolveObjectTypeMembers`
  (`checker_3.cpp:6808`), and marked by `ObjectFlags::MembersResolved`. Bun: `shapes`, `members`, `call_signatures`,
  `construct_signatures`.
- **`ObjectType::instantiations`** (909), a heap map owned through `instantiationMaps_` (3051). An intern table keyed
  by (target, argument list). Bun: `instantiations`.
- **`TypeReference::resolvedTypeArguments`** and **`lazy`** (`LazyState`, 919-924; tspp-only member layouts with
  `propertiesResolved`). Cycle: `ResolvedTypeArguments`. Bun: `resolved_type_arguments`. The tspp-only
  `MemberLayout` cache (`memberLayoutCache_`, 3243, `checker_3.cpp:6902-6934`) mutates `layout->layoutProperties`
  lazily (`checker_3.cpp:5248-5257`).
- **`InterfaceType`** (932-960): `thisType`, `baseTypesResolved`, `resolvedBaseTypes` (cycle: `ResolvedBaseTypes`),
  `resolvedBaseConstructorType` (cycle), `declaredMembersResolved`, `declaredMembers`, `declaredCall/ConstructSignatures`,
  `declaredIndexInfos`. Bun: `base_types`, `base_constructor_types`, `circular_base_types`.
- **`MappedType`** (979-988): `typeParameter`, `constraintType`, `nameType`, `templateType`, `modifiersType`,
  `resolvedApparentType`, `containsError` are all lazy. Bun: `mapped_targets`, `mapped_param_constraints`,
  `circular_mapped_constraints`, `mapped_types_with_errors`.
- **`LiteralType::freshType` and `regularType`** (871-875): the fresh type is made lazily by
  `getFreshTypeOfLiteralType` (`checker_4.cpp:1800`). Make both at intern time.
- **`EvolvingArrayType::finalArrayType`** (996): task-local in practice, since evolving arrays belong to flow.
- **`UnionOrIntersectionType`** (1001-1006): `propertyCache` and `propertyCacheWithoutFunctionPropertyAugment` are
  **mutable `SymbolTable`s filled per name**, plus `resolvedProperties`. This becomes a (type, name) table and needs
  interned names. Bun: `union_properties`, `intersected_props`, `union_objects`, `intersection_objects`.
- **`UnionType`** (1008-1014): `resolvedReducedType`, `regularType`, `keyPropertyName`, `constituentMap` (heap map,
  `constituentMaps_` 3052). Bun: `key_properties`.
- **`IntersectionType`**: `resolvedApparentType`, `uniqueLiteralFilledInstantiation`.
- **`TypeParameter`** (1021-1029): `constraint`, which `getConstraintOfTypeParameter` (`checker_2.cpp:5182`) resolves
  lazily, `resolvedDefaultType` (cycle, `resolvingDefaultType_`), `distributedType`. Bun:
  `type_param_constraints`, `type_param_defaults`, `circular_type_param_defaults`.
- **`IndexedAccessType::resolvedConstraint`**.
- **`ConditionalRoot::instantiations`** (1063, intern) and **`ConditionalType`** `resolvedTrueType`,
  `resolvedFalseType`, `resolvedInferredTrueType`, `resolvedDefaultConstraint`, `resolvedConstraintOfDistributive`,
  `combinedMapper` (1068-1079). Bun: `conditionals`.
- **`Signature`** (1103-1114): `resolvedReturnType` (cycle: `ResolvedReturnType`), `resolvedMinArgumentCount`;
  `SignatureExtra::resolvedTypePredicate` and `isolatedSignatureType`. Bun: `resolved_return_types`,
  `type_predicates_from_body`, `sig_params`.
- **Lazily computed bits in `Type::objectFlags`**: 72 write sites, for example `CouldContainTypeVariablesComputed`
  (`checker_5.cpp:344`), `IsGenericTypeComputed` (`checker_3.cpp:4535`), `IsNeverIntersectionComputed`
  (`checker_3.cpp:9183`), `IsUnknownLikeUnionComputed` (`checker_4.cpp:4100`) and `MembersResolved`
  (`checker_4.cpp:1686`). Bits that are pure, idempotent functions of a type's content can be computed eagerly at
  creation, or set with an atomic `fetch_or`. `IsNeverIntersection` resolves properties, so it is not pure.
- **Transient `ast::Symbol`s.** They are created by `newSymbol` and `newSymbolEx` (`checker_3.cpp:424-462`). Their
  flags, declarations, parent and value declaration change after creation: `lateBindMember` and
  `addDeclarationToLateBoundSymbol` (`checker_3.cpp:560-646`), `cloneSymbol` and `mergeSymbol` (`checker_3.cpp:869-1001`).
  `SymbolTable`s are mutable maps.

#### E. Intern tables: identity-defining

These decide `Type*` identity. Many code paths compare with `==`, and ids order unions. Every one must be a shared
find-or-add, with first winner at intern time and keys made of published ids only, or the store produces two objects
where serial tsgo has one.

- **Literals:** `stringLiteralTypes_` 3167, `numberLiteralTypes_` 3168, `nanType_`, `bigintLiteralTypes_`,
  `enumLiteralTypes_`, `enumNaNLiteralTypes_`, `uniqueESSymbolTypes_` 3254 (its name contains a symbol id,
  `checker_4.cpp:712`).
- **Structural:**
  - `unionTypes_` 3187, keyed by a hash of the member type ids, origin and alias.
  - `intersectionTypes_` 3229, `unionOfUnionTypes_` 3228, `tupleTypes_`, `templateLiteralTypes_`,
    `stringMappingTypes_`, `indexedAccessTypes_` 3202, `substitutionTypes_`, `errorTypes_` (`checker_4.cpp:888`).
  - Instantiation maps on types, aliases and conditional roots (D above).
  - `signatureInstantiations_` 3250, `cachedSignatures_` (erased, canonical and base signatures).
- **`cachedTypes_` 3230.** 25 `CachedTypeKind`s (`types.hpp:700-726`) keyed by type id: widened, regular object
  literal, apparent, permissive or restrictive instantiation, awaited, and others. These derive types, so their
  identity is first-wins too.
- **`memberLayoutCache_` 3243** (tspp-only).
- **`propertiesTypes_`, `reverseMappedCache_`, `reverseHomomorphicMappedCache_`, `instantiationExpressionTypes_`,
  `moduleImportAttributesTypes_`.**

The key encoding exists already. `KeyBuilder` writes type ids and `getSymbolId`/`getNodeId` values into a 128-bit
`CacheHashKey` (`types.cpp:328-333`). Those node and symbol ids are process-global atomics assigned on first use
(`src/ast/utilities.cpp:955-1020`). They stay consistent across threads, but their values depend on timing.

**Interning with a creator-dependent payload.** The key does not determine everything the winner carries. Inferred:
- `getObjectTypeInstantiation` (`checker_5.cpp:469`) keeps the first creator's mapper object in `ObjectType::mapper`.
  Later member resolution and `compareTypeMappers` read it.
- A union keyed with an alias keeps the first alias.
- `patternForType_` (3200) records a binding pattern for a type at creation (`checker_2.cpp:5866`).

These are fine when the serial run's first creator would build equal content. Content-equal is not the same as
pointer-equal for mappers.

#### F. Memo caches: task-local candidates

These are pure caches, or caches whose values are types, so they are safe in a task as long as they hold no
diagnostics and no order-dependent results:
- Expression- and flow-keyed:
  - `contextFreeTypes_` 3193.
  - `flowTypeCache_` 3232, used only when `flowInvocationCount_` changed (`checker_2.cpp:1020-1024`).
  - `flowLoopCache_` 3206.
  - `flowNodeReachable_` and `flowNodePostSuper_` 3237-3238, with `lastFlowNode_`.
  - `narrowedTypes_` (`flow.cpp:1852`), `assignmentReducedTypes_` (`flow.cpp:3035`), `discriminatedContextualTypes_`
    (`jsx.cpp:244`), `cachedArgumentsReferenced_` (`checker_3.cpp:6293`).
  - The tspp flow-run index: `flowRuns_`, `flowRunOf_` and `sharedFlows_` (3055-3058). They are pure functions of the
    flow graph and could be frozen at bind time.
- `iterationTypesCache_` 3227 (`IterationTypes` holds three types and may report diagnostics: check this).
- `globalTypeCache_` and `globalTypeAliasCache_` (string keys, `checker_1.cpp:441-490`). These can report global
  diagnostics. Pre-resolve them in the prelude where the prelude already asks.
- `undefinedProperties_` (`checker_3.cpp:5063`, makes transient symbols), `unresolvedSymbols_` 3231
  (`checker_4.cpp:795`, string to transient symbol), `classExpressionNameTables_`, `symbolTableAliasCache_`,
  `specifierCache_`, `externalModuleContainers_` (a lazy index, could be frozen), `jsxNamespace_` and
  `jsxFactoryEntity_` (program-wide lazies, could be frozen).

Bun keeps a cache task-local (`FileLocal`) only when it is "a function of published entries" (mod.rs:200-203).
Anything tsgo stores on a node, symbol or signature is buffered, so a task sees an outer result together with
everything evaluated inside it.

#### G. Relations and variance

- `identityRelation_` … `comparableRelation_` (3155-3159): `CacheHashKey` (`getRelationKey`, `relater.cpp:194`; an
  identity key swaps by id, `relater.cpp:196`) maps to `RelationComparisonResult`. A result can carry `Failed`,
  `ReportsUnmeasurable`/`Unreliable` and `ComplexityOverflow` (`types.hpp:649-659`). Shared for clean results.
  Order-dependent for overflow and depth-limited results. Bun: `relations`, `relations_of_this_task`,
  `relations_cut_short`.
- `enumRelation_` (`relater.cpp:812-828`) caches failures and reports while computing.
- `reliabilityFlags_` (3160), `varianceStack_` (3233) and `markerTypes_` (3234) are task-local state for variance
  measurement.
- `Relater` objects (`relater.cpp:39-60`: `maybeKeys_`, `sourceStack_`, `targetStack_`, `expandingFlags_`,
  `overflow_`, `relationCount_`) come from `relaterPool_` and are scratch per worker.

#### H. Recursion, resolution and limit state: task-local, order-dependent

- `typeResolutions_` and `resolutionStart_` (3163-3164): `pushTypeResolution`, `popTypeResolution` and
  `findResolutionCycleStartIndex` (`checker_3.cpp:9674-9705`). `typeResolutionHasProperty` (9705-9730) reads ten
  kinds of link or field (`TypeSystemPropertyName`, `types.hpp:596-604`). These ten kinds are the natural query
  frames.
- `instantiationStack_`, `instantiationCount_` (reset per statement in `checkSourceElement` and per deferred node and checked expression, `checker_1.cpp:1476,1763`, `checker_2.cpp:1241`),
  `totalInstantiationCount_`. The limits are at `checker_5.cpp:202` (depth 100 or 5M), with errors at `currentNode_`.
- `activeMappers_` and `activeTypeMappersCaches_` (3068-3069).
- `conditionalConstraintDepth_` (`checker_4.cpp:3119`).
- `awaitedTypeStack_`, `reverseMappedSourceStack_`, `reverseMappedTargetStack_`, `reverseExpandingFlags_`
  (3223-3226).
- `resolvingObjectTypeStack_`, `contextualInfos_`, `inferenceContextInfos_`, `callResolutionStack_` (3245-3248).
- `resolvingExplicitTypeOfSymbol_` (`flow.cpp:2562`), an in-progress set.
- `serializationLevel_` (`maxSerializationLevel` = 2; errors are dropped past it, `checker_3.cpp:336`,
  `printer.cpp:154`).
- `inferenceInfoStorage_` and `inferenceContextStorage_` (3032-3033). Inference contexts are live mutable state that
  `InferenceTypeMapper`s point to.

#### I. Flow-walk state: task-local

- `flowLoopStack_`, `antecedentTypes_`, `flowInvocationCount_`.
- `flowAnalysisDisabled_`: set at depth 2000 (`flow.cpp:146-147`) and restored per function body
  (`checker_1.cpp:2963-2965`).
- `inlineLevel_`: limit 5 (`flow.cpp:1361`).
- `flowStatePool_` and `freeFlowState_`.
- `currentNode_`, `withinUnreachableCode_`, the combined-flags memos, `contextualBindingPatterns_` and
  `renamedBindingElementsInTypes_` (3352-3361).

#### J. Diagnostics, deferral, check-once and accumulators

- `diagnostics_` and `suggestionDiagnostics_` (3109-3110). `addDiagnostic` drops errors past the serialization level
  (`checker_3.cpp:333-339`). `getDiagnosticsImpl` checks a file and returns that file's diagnostics from the
  collection (`checker_3.cpp:309-316`).
- `deferredDiagnosticCallbacks_` (3362) is flushed by `produceDeferredDiagnostics` at the end of every
  `checkSourceFile` and in `getGlobalDiagnostics` (`checker_3.cpp:319-330`).
- `reportedUnreachableNodes_`, cleared per file.
- Check-once sets:
  - `mergedExportsChecked_` (`checker_2.cpp:533`), `constructorOrFunctionChecked_` (`checker_1.cpp:2648`).
  - The `DeclaredTypeLinks` and `ModuleSymbolLinks` flags (C above).
  - `nonExistentProperties_` (`checker_2.cpp:5677`, a reported-once guard).
- Accumulators: `NodeCheckFlags`, `referenceKinds`, `referenced`, `requestedExternalEmitHelpers`,
  `identifierCheckNodes`.

#### K. Counters and id generators

- `typeCount_` (`checker_4.cpp:1567`) gives `Type::id`. `signatureCount_` (`checker_4.cpp:1771`) gives
  `Signature::id`. `symbolCount_` (`checker_3.cpp:425,451`) counts statistics only. `memberLayoutCount_` gives the
  layout id.
- `nextCheckerId` and the process-global `nextNodeId`, `nextSymbolId` and block-id atomics
  (`src/ast/utilities.cpp:955-958`), used by `getNodeId`, `getSymbolId` and the `NodeIdGenerator`/`SymbolIdGenerator`
  behind the link stores.
- The `--extendedDiagnostics` counts (types, instantiations, symbols) will no longer equal tsgo's under sharing.
  They are not part of the gate.

#### L. Scratch and services: per worker

`arena_` (3046; every checker type, symbol and list lives here), `factory_` (synthesized AST nodes, which get node
links and need `LOCAL` node keys), `relaterPool_`, `flowStatePool_`, `regExpScanner_`, `evaluator_`,
`nameResolver_` and the suggestion resolver, `pseudoChecker_`, the printer `EmitContext`s and `printerNodeBuilder_`,
`unportedSet_`, and the language-service-only `apparentArgumentCount_`, `isInferencePartiallyBlocked_` and
`skipDirectInferenceNodes_`.

### 1.4 Largest and hottest

| Table | Evidence | Note |
| --- | --- | --- |
| Type objects (2.54M on VS Code; 101 MB object types) | measured (research doc) | publishing them is the core of M4 |
| `valueSymbolLinks_` (137 MB) | measured | 78 `get` calls. Symbol-keyed, and the main cross-file memo (`getTypeOfSymbol`). Also keyed by transient symbols. |
| Symbol arrays (144 MB) | measured | `properties` spans of resolved members (D) |
| `cachedTypes_` | 63 uses, 25 kinds | type-keyed derived types |
| Relation maps | not measured | probably the largest hash maps on t3code, where Effect generics dominate |
| Instantiation maps | 3.38M instantiations on VS Code | tsrs attributes 54% of an extra checker's types on t3code to Effect generics: the duplication M4 targets |
| `symbolNodeLinks_`, `typeNodeLinks_`, `nodeLinks_` | 26, 26 and 22 `get` calls | node-keyed, many entries |

Step 0 measures access counts and duplicated misses per table. Nobody has them: M4a's census hooked only some caches
and undercounted (research doc "Store prototype (M4a)").

### 1.5 Order-dependent state and how Bun treats it

| # | State (tspp) | Why it depends on order | Bun |
| --- | --- | --- | --- |
| 1 | `compareTypes` id tie-break `utilities.cpp:378` | ids are creation order. Union member order shows in printed types. | `compare_types` falls back to `content_order` (`unions.rs:3209-3243`, `types.rs:4212-4216`: height, last syntax, hash). This **differs from tsgo**. |
| 2 | `isDeeplyNestedType` `relater.cpp:1331`: only counts `s->id >= lastTypeId` | newer id is a proxy for "made by recursion" | `nesting_order` by height plus push order (`types.rs:4097-4102`, `relate.rs:5114-5160`) |
| 3 | `compareSymbols` symbol-id tie-break `utilities.cpp:155`; unique-symbol names `__@x@<id>` `checker_4.cpp:712` | lazily assigned global ids, so timing decides them under threads | dense `Sym` = (file, id). No `.errors.txt` baseline in `ts-ref/tsc/testdata/baselines/reference` contains `__@name@<digits>` (grep), so dense keys should not change output. Verify. |
| 4 | Instantiation depth and count `checker_5.cpp:202`, conditional constraint depth `checker_4.cpp:3119`, union size and cross product `checker_4.cpp:2398,3603`, relation depth and complexity `relater.cpp:899,3491,3517`, flow depth `flow.cpp:146`, serialization level | how far a computation starts from a limit depends on what was cached earlier, and the error lands at `currentNode_` | `note_gave_up` (`mod.rs:5210-5222`): the task is discarded and the file waits for the last round. `note_limit_for_every_caller` (`mod.rs:4545-4560`): trusted if first in order. Results cut short never leave the task: `constraints_of_this_task`, `relations_of_this_task`, `relations_cut_short`, `instantiations_up_to_a_limit` (`mod.rs:1895+` fields). |
| 5 | Resolution cycles `checker_3.cpp:9674-9705` | the cycle's entry point decides which member gets `errorType`/`anyType` and where the circularity error goes | `close_ring_from` (`mod.rs:3458`), `Task::close_cycle` (`task.rs:391`): trusted only if every earlier file is final. Cycle commits are announced (`commit.rs:375-388`) and checked against what tasks logged (`commit.rs:907-955`). A recheck happens once the cycle is resolved (`commit.rs:787`, driver `lib.rs:5594-5655`). |
| 6 | Placeholders: `resolvingSignature_`, `circularConstraintType_`, `resolvingDefaultType_`, the alias resolving marker, the variance computed-empty marker; and `getResolvedSignature` not caching under `flowLoopStack_` (`checker_2.cpp:2196-2199`) | a recursive read sees the placeholder | `store::Task::writeProvisional` covers it (porting pattern 1). The "not cached in a flow loop" case is never logged. Bun: `Provisional` (`mod.rs:138-160`), `hold_back` (`task.rs:584`). |
| 7 | Saves and restores of links (`checker_4.cpp:5271-5282`); the inner result wins (`checker_2.cpp:2189-2193`) | a link is written more than once | store `write` asserts once per task (`src/store/task.cpp:68`). These need provisional writes, or one final write. |
| 8 | Variances `relater.cpp:1897-1960` | a restarted measurement; `Unmeasurable`/`Unreliable` depend on the path | `Claims`: one thread measures and others wait (`commit.rs:613-660`, `claim_variances` 689, `share_variances` 719). A commit with conflicting variances is invalid (`Program::is_invalid` `commit.rs:807-818`) and the file is rechecked at once. |
| 9 | Relation entries with overflow or reports | depend on depth | kept in the task (as in #4) |
| 10 | Check-once flags (C and J above) | the first checking file reports, possibly into declarations in other files | Bun: "the first task in program order that gets to an error decides" (`commit.rs` header). `is_left_to_an_earlier_file`; `View::hides` (`commit.rs:547-575`). For tspp, inferred: these checks run only while walking a declaration, so "run only in the first declaring file in program order" reproduces serial order by construction. |
| 11 | Diagnostics in an earlier file | serial tspp collects a file's diagnostics right after checking it (`program.cpp:188-191`), so later errors in it are lost | `is_reported_too_late` (`sink.rs:1002`); a task reports only in its file and later ones |
| 12 | `checkNodeDeferred` into another file `checker_1.cpp:1867` | changes the deferred-node order of a later file | `deferred_nodes` buffered table (`mod.rs` "links.deferredNodes for a file that the task wasn't checking") |
| 13 | Accumulators (J) | union over all files; partial sets differ by task | `properties_referenced_before` is a union written directly; `symbol_reference_links` |
| 14 | Lazy merges and clones (`combineSymbolTables` `checker_3.cpp:649`, `unresolvedSymbols_`, late-bound symbols) | identity of the created symbol | merges in the loader; transient symbols synthesized at bind (`program.rs:88-93`); `late_bound` per checker |
| 15 | First-wins interning with a creator-dependent payload (E) | the winner's mapper and alias persist | records contain only content (`types.rs:1-4`) |
| 16 | A task's own cache reads shape what it computes (`hiddenMisses`, discussed in M4a) | a task that finds an entry skips the work, and the types, that serial order made | snapshots per file (`View::snapshot_of` `commit.rs:471`); a task moves forward in program order only (`lib.rs:5836`) |

---

## 2. References between objects, and what publishing a type requires

### 2.1 tspp today

- **`Type`** is a 32-byte header (`types.hpp:797-861`): flags, `objectFlags`, a 32-bit `TypeId id` from the checker's
  `typeCount_`, kind, `ast::Symbol* symbol` and `TypeAlias* alias`. Subclasses hold `Type*`, `TypeMapper*`,
  `Signature*`, spans of `Type*` and `Symbol*` into the checker arena, `SymbolTable*`, and heap maps reached through
  deques (`instantiationMaps_`, `constituentMaps_`).
- **`Signature`** (1103) has its own `SignatureId` and points to a declaration node, parameter symbols, its target and
  mapper, and an `extra`.
- **Mappers** (`mapper.hpp`) are arena objects without ids, never interned. `InferenceTypeMapper` points to a live
  `InferenceContext`. `FunctionTypeMapper` calls back into a `Checker`. `DeferredTypeMapper` is lazy through a
  reference node.
- **Symbols.** Binder symbols live in frozen file arenas. Transient symbols live in the checker arena and are mutated.
  Links are keyed by symbol pointer through lazily assigned ids.
- **Identity** is the pointer. Ids serve as hash-key material and in the two output-visible orderings (1.5 #1-#2).

### 2.2 Bun

- `TypeId`, `SigId`, `MapperId` and `ComponentsId` are `u32`, hash-consed so equal content gives equal ids
  (`bun/src/sema/types.rs:1-40`). A `LOCAL` bit marks a task's unpublished records (`crate::local`).
- An object type records its origin (declaration, node, mapper). Members resolve on demand into a table: `shapes`,
  `members`, `call_signatures` and the rest (mod.rs:273-607).
- `Sym` = (`FileId`, `SymbolId`) (`program.rs:81-86`). Transient symbols are synthesized at bind time and stored after
  the binder's (`program.rs:88-93`). Properties of synthesized types are `Prop` records (`types.rs:728-817`), not
  symbols.
- Policies: 75 `Buffered` tables (`mod.rs:164-183`), 2 `FileLocal` tables (`mod.rs:204-210`), and 28 record-keyed
  tables published early when safe (`task.rs:729-783`).

### 2.3 What publishing a tspp Type requires

1. **An id space with a `LOCAL` bit** for types, signatures, mappers, index infos, type predicates and transient
   symbols, plus id-to-pointer registries (one `store::CellArray` of pointers per kind, release-stored at publish).
   Store cells hold 32-bit values (`src/store/cells.hpp:17`), so table values become ids. Wider values (spans,
   `SymbolTable*`, `IterationTypes`, variance arrays, strings) are indexes into program-lifetime storage. M4a's design
   allows that but has no API for it yet.
2. **Program-lifetime storage.** A published type is referenced by pointer from other tasks' objects, so it cannot be
   copied on publish without fixing up pointers. Allocate checker objects in per-worker arenas that live as long as
   the program, as Bun does: "stored once, as one exactly sized block in the arena of the thread that built it"
   (`types.rs:28-29`). A discarded task's unpublished objects are garbage. Free them only if no published object can
   point into them.
3. **Transitive closure.** A type may be published only if every type, signature, mapper, symbol and index info it
   references is published. Otherwise it gets a `LOCAL` id. This is M4a's `refersToLocal` rule, `task.hpp:47-49`.
4. **Immutability after publish.** Every field in 1.3 D moves to a record-keyed table, or is filled before the type
   is published. Pure, idempotent `objectFlags` bits are computed at creation or set with an atomic `fetch_or`.
   Literal fresh and regular pairs are interned together.
5. **Interning at intern time.** The ~25 maps in 1.3 E become sharded find-or-add tables keyed by the existing
   `CacheHashKey`, only for keys made of published ids. Keys with a local id use a task-local map. The M4a
   `RecordStore` hash-conses word arrays and compares them exactly (`records.cpp:31-46`). tspp already treats
   128-bit hash equality as identity, so a sharded `CacheHashKey -> id` map with the same shard and lock design fits
   better than encoding C++ types as words.
6. **Mappers.**
   - Publish `Simple`, `Array`, `ArrayToSingle`, `Merged`, `Composite` and `Deferred` mappers as content records.
   - Never publish `Inference` or `Function` mappers.
   - A type whose `mapper` field is an inference mapper stays local. Inferred: these are usually instantiation
     results that the cache keys by type arguments, so the published result can be made with a content mapper
     instead, but this has to be checked per call site.
7. **Transient symbols** become records:
   - Flags, name, declarations, parent, and the link fields that are really content (`target`, `mapper`, `nameType`,
     `containingType`, the deferred, mapped and reverse-mapped links, spread links).
   - A symbol that is mutated after creation is published only as part of the one memoized result that finishes
     mutating it. Late-bound members are published as a whole table in `membersAndExportsLinks_`.
   - A union property cache becomes a (type, name) table. That needs interned names (atoms).
8. **Diagnostics.** A published lazy result carries the diagnostics its computation reported (store `write(...,
   diagnostics)`, `task.hpp:37`). tspp has no query-frame stack to attribute a diagnostic to the entry being
   computed. The ten `pushTypeResolution` kinds, `checkExpressionCached` and `resolveCall` are the natural frames.
   Bun's frames are the `Query` enum (`mod.rs:1289-1342`), which maps almost one to one onto those sites.
9. **Order-dependent results stay in the task.** Results cut short by a limit, or computed inside a cycle, are not
   published (1.5).
10. **Node keys for synthesized nodes.** `factory_` nodes get `LOCAL` node keys. Results keyed by them never leave
    the task.

---

## 3. Bun's protocol in brief

All references are to `bun/src/sema`.

**Tasks.**
- A task checks files on one thread with one `Checker` and writes only its own stores (`check/task.rs:1-9`). It owns
  its unpublished records (`LOCAL`), the task-local parts of the buffered tables, the file-local tables and its
  diagnostics. There is no thread-local state.
- The driver's `run_task` (`driver/lib.rs:5674`) starts a checker, calls `begin_task` (`check_source_file.rs:56`) and
  `see_commits`, and checks files from the worker's run.
- A task moves forward in program order only (`lib.rs:5833-5838`). It is replaced after a cost budget (`task_cost`,
  `lib.rs:5446`), because its private tables grow.

**Commits.**
- `Checker::commit_after_file` (`check/commit.rs:1148`) calls `Checker::commit` (`commit.rs:1162-1258`), which runs
  in these steps:
  1. It takes the task's diagnostics and logs.
  2. It withholds entries under files the task has not finished (`withhold_until_the_file_ends`, `commit.rs:1261`).
  3. It prepares without the lock (`Commits::prepare`, `commit.rs:351`).
  4. Under the mutex, it validates variances (`is_invalid`, `commit.rs:807`) and takes the number.
  5. It announces cycles (`commit.rs:375`).
  6. It drops losing diagnostics.
  7. It stores record-keyed entries in log order, then the stamped node entries, then announces `stored`
     (`Commits::store`, `commit.rs:393-411`, the `Numbers` struct at 148).
- Within a file, a task commits when idle: between statements or deferred nodes with an empty stack, no contextual or
  inference state, and no variance measurement in progress (`idle_between_statements`, `commit.rs:862`; `on_idle`,
  884). It commits once it has logged at least `KEYS_PER_COMMIT` = 1024 keys (`commit.rs:434`). That number changes
  timing, never the result.

**Snapshots.**
- `View` (`commit.rs:438-611`) takes a file's snapshot on its first lookup (`snapshot_of`, 471). It forgets snapshots
  at idle moments (`forget`, 500) and pins the visited file for the whole visit (`pin`, 529).
- Record-keyed entries have no snapshot, which is why cycle commits are special (`commit.rs` header, "A cycle is seen
  whole or not at all").

**Trust rules for order-dependent results.** These are described in the `commit.rs` header (lines 1-100):
- An invalid commit: variances contradict an earlier commit. The task is discarded and the file rechecked at once.
- A limit (`note_gave_up`, `mod.rs:5218`): the task is discarded and the file waits for the last round. A limit
  every caller reaches: trusted if first (`note_limit_for_every_caller`, `mod.rs:4552`).
- A cycle is trusted only if every earlier file is final (`Task::close_cycle`, `task.rs:391`), or only importers can
  reach it (`is_reachable_only_by_importers`, `mod.rs:3546`). Otherwise the task is discarded and the file rechecked
  once the cycle is resolved (`Program::is_cycle_resolved`, `commit.rs:787`). A task that missed a member of a
  committed cycle is discarded (`commit.rs:907-955`).
- An error found while printing a message is trusted only if the task is first (`discard_task_unless_first`,
  `sink.rs:630`).
- Expression results about the visited file never leave the task (`KEEPS_VISITED_FILE_LOCAL`, `table.rs:440-462`,
  `table.rs:1024`).
- Record-keyed results may be published before the commit when nothing they depend on is held back
  (`may_write_immediately`, `task.rs:275`; `hold_back`, 584). This stops while a discard is possible
  (`stop_writing_immediately`).

**Discarded tasks and the last round.**
- Discarded files go to `lost` (`lib.rs:5317`), with a `Visit` record (`lib.rs:5329-5354`).
  `take_file_to_recheck` (`lib.rs:5594-5655`) picks the first lost file worth rechecking now: its commit was invalid,
  a commit resolved its cycle, all earlier files are done, or its imports are final. Each file gets limited early
  rechecks, and termination is argued in the comment at 5587-5590.
- When no worker is active, the first unchecked file is taken (`take_first_unchecked_file`, `lib.rs:5972`).
- After round 0, round 1 is the last round. It checks what remains, sorted, on one worker, trusted, committing once at
  the end (`run_all_rounds`, `lib.rs:6202-6218`; `is_commit_due`, `commit.rs:877`).

**Diagnostics** (`check/sink.rs:1-31`):
- A diagnostic belongs to the task (the file's own walk) or to the innermost query.
- A query's diagnostics settle into the task when the result is final, and are dropped if the result depends on a
  cycle, a trial or a rejected query.
- The first task to commit a diagnostic under a query reports it (`publish_reported`, `sink.rs:332`). A loser's
  diagnostics are dropped (`drop_diagnostics_of_losers`, `sink.rs:372`).
- A diagnostic stays even if the task is later discarded, because the recheck hits the cached entry.
- Diagnostics in earlier files are dropped (`is_reported_too_late`, `sink.rs:1002`).

**Scheduler** (`driver/lib.rs:5407-5412` and the worker at 6005):
- Heavy files go first, largest first (`heavy_cost`, 5460). Files that heavy JavaScript files import go ahead of them.
- Then the light files are taken in program order, as runs (`take_run`, 5526).
- A worker with an empty queue steals the second half of the longest unstarted run (`steal_run`, 5952-5965).
- Idle workers wait on a condition variable while a lost file may become recheckable (`Activity`, 5557-5577).
- Once something is lost, the first worker to see it moves to the program's first unchecked files and stays there, so
  cycles that everything uses are resolved early (5990-6003).
- The M4a driver (`src/store/driver.cpp:36-129`) is much simpler: one atomic index over the files, heaviest first, a
  retry queue, `kMaxDiscards` = 3, then a serial last round.

**Gaps in M4a's store relative to this.**
- None of these exist yet: cycle machinery; limit trust; variance claims; commits within a file; early publish;
  accumulators; diagnostic ownership by query; withheld node entries.
- Store diagnostics are `(file, statement, code, payload)` (`commit.hpp:19-29`). The checker needs owned
  `DiagnosticPtr`s with chains and related information, printed when reported.
- `Task::write` is once per key per task (`task.cpp:68`). Checker patterns that write twice must use
  `writeProvisional`.

---

## 4. Proposed incremental order

Four principles:
1. Every step keeps `scripts/check.sh --full --asan` green.
2. Store mode gets a flag of its own and is gated against `tsgo --singleThreaded`.
3. The `--checkers N` pool stays as the parity mode with tsgo's `--checkers N`, which `tools/oracle/run-check.sh`
   already gates. tsgo's multi-checker output differs from single-threaded: 12 more diagnostics on VS Code, per the
   research doc. So store mode must not reuse `--checkers`.
4. Every performance claim is backed by a release-preset benchmark recorded in the research doc.

### Step 0: census of order dependence and duplication (no commit to `main`, or behind a compile-time flag)

Add counters at these points:
- (a) Every limit site in 1.5 #4.
- (b) `pushTypeResolution` returning false, with the file that entered the cycle.
- (c) Variance restarts, and circular reads where `links->computed` is true and the list is empty.
- (d) `compareTypes` reaching the id tie-break for two distinct types, split by whether both types were created
  while checking the same file. Same for `compareSymbols`.
- (e) `isDeeplyNestedType` decisions where the id test excluded a match.
- (f) Check-once flags set by a file other than the first declaring file.
- (g) Diagnostics reported into an earlier file.
- (h) Cross-file `checkNodeDeferred`.
- (i) Serialization-level drops.

Separately, in the pool at 16 checkers, count each table's misses whose stable key (node or symbol as (file, pos),
type by `CacheHashKey`) another checker also missed. Run on t3code `apps/server`, VS Code `src` and the conformance
corpus, under `systemd-run --user --scope -p CPUQuota=...`.

**Decides:**
- How much check time a conservative last round would take: files with any event, weighted by check time.
- Whether the id tie-break (#1-#2) is common enough to need Bun's content order, or rare enough to distrust.
- Which tables carry the duplicated work. This picks the tables Step 4 shares first.

The results go in the research doc.

### Step 1: dense keys, id registries, accessors (no behavior change)

1. **Node and symbol keys.** The parser numbers nodes per file and the binder numbers symbols per file, in creation
   order. `store::FileLayout` comes from program order (`src/store/program.hpp:21-24`). The 30 link stores become
   per-field dense tables (task-local flat arrays at first).
   - Checker-created nodes (`factory_`) and transient symbols get `LOCAL` keys from a per-checker counter.
   - Replace `getNodeId`/`getSymbolId` in `KeyBuilder`, `compareSymbols`, the unique-symbol name and
     `SymbolTableID` with the dense key.
   - The grep in 1.5 #3 suggests output does not change. The gate confirms it.
2. **Reads that don't allocate.** Replace the ~300 `get` calls on read paths with a lookup, and keep creation for
   writes. This removes the race before any sharing exists.
3. **Accessors for every lazy field in 1.3 D**, as some already are (`resolvedBaseConstraint(...)`,
   `resolvedTypeArguments(...)`, `getSignatureResolvedTypePredicate`, `checker_1.cpp:358-392`). Every `objectFlags`
   lazy bit goes through one helper.
4. **Id registries.** `Type::id` and `Signature::id` index program-wide pointer arrays. Add ids to transient symbols,
   mappers and index infos. Values remain pointers in task-local tables for now.

**Tables first:** `valueSymbolLinks_` (largest, 137 MB), `symbolNodeLinks_`, `typeNodeLinks_`, `nodeLinks_`,
`declaredTypeLinks_` and `typeAliasLinks_`. These are Bun's `symbol_types`, `type_node_types` and `declared_types`:
the cross-file memos that Step 4 shares first. The small stores follow mechanically.

**Measure:**
- Single-thread wall time, CPU and RSS on VS Code and t3code: release preset and the PGO plus BOLT build, alternated.
- Link-store memory (dense per-field arrays against radix pages of `V*` and pointer-keyed maps).
- The share of link traffic on `LOCAL`-keyed transient symbols. This bounds what sharing can reach before
  transient symbols become records.

**Gate:** unchanged and byte-identical, including `run-check.sh` at 1, 4 and 16 checkers.

### Step 2: a frozen prelude shared by pool checkers (no behavior change)

1. Split the constructor and `initializeChecker` (`checker_1.cpp:144-590`) into a program-level `Prelude`, built once
   by one checker before the pool starts. It covers groups A and B: intrinsics, built-in signatures, function
   mappers, globals and merges, pattern ambient modules, module augmentations, global types, and the link entries
   and intern-map entries that init writes. Freeze it.
2. Each pool checker reads the frozen layer, then its own. Lazy fields of prelude types, such as `Array`'s members
   resolved later, go to the checker's own record-keyed overlay through the Step 1 accessors. This is the first real
   use of "a published type is immutable and its lazy fields are in tables."
3. Init diagnostics are reported once, as global or file diagnostics. Today they are deduplicated across checkers.

**Why this is safe for the pool's tsgo parity:** every tsgo checker runs the same deterministic init, so ids 1..K
and the prelude's state are identical to what each checker would have built. Verify with `run-check.sh`.

**Measure:**
- Per-checker RSS at 4 and 16 checkers. Today peak RSS grows from 5.3 to 6.9 GB between 1 and 16 checkers on VS Code.
- Checker construction time.
- The cost at one checker of the frozen-then-overlay read on the hottest prelude types (`globalArrayType_` and
  others).

**Gate:** byte-identical at single, 4 and 16 checkers; ASan.

### Step 3: store mode with one task at a time (no behavior change against `--singleThreaded`)

1. Run the checker on `store::Task` and `store::Program`. One task checks files in program order, commits after each
   file (or one task per file), and calls `endStatement` at top-level statement and deferred-node boundaries
   (`checkSourceElements` of the file, `checkDeferredNodes`, `checker_1.cpp:1436-1460,1757`).
2. Policies:
   - The Step 1 tables become `SharedTable`s.
   - Type-keyed lazy-field tables become `RecordTable`s.
   - Intern maps go through the shared intern path.
   - Everything else stays task-local.
   - Keep expression-keyed tables **shared**, not "kept in the visited file" as Bun does. With one task, sharing them
     reproduces serial caching, and so serial type creation order and ids.
3. Write the provisional patterns (1.5 #6-#7) with `writeProvisional`.
4. Add a query-frame stack around the ten `pushTypeResolution` kinds, `checkExpressionCached` and `resolveCall`, so
   diagnostics attach to the entry. With one task every entry wins, so this only exercises the bookkeeping.

**Measure:**
- The real checker's single-thread overhead of task reads, writes and commits against Step 2 at one checker. M4a's
  goal 3 was inconclusive on the synthetic workload, and its per-operation costs (shared read 4.4 ns, task write
  40 ns, commit 31 ns per entry) say the real checker's density will decide.
- Entries logged per file, commit sizes, log memory, and the time to build tables for every node and symbol of the
  program.

**Gate:**
- Byte-identical to `tsgo --singleThreaded` on the bench projects.
- The conformance ratchet run through store mode.
- TSan on the store tests.

### Step 4: multiple tasks with conservative trust

1. Workers run tasks per file with the M4a driver and its last round. Interned types, signatures and mappers
   publish at intern time. Record-keyed lazy fields and node and symbol tables publish at commit.
2. **Any** event from the Step 0 list makes `needsLastRound()` true. The id tie-break counts as such an event only
   when it compares types from different creating tasks.
3. A validator rejects commits whose variances conflict with earlier ones, as Bun's `is_invalid` does.
4. Diagnostics follow M4a's rules, plus:
   - Drop diagnostics in earlier files (1.5 #11).
   - Run check-once checks only in the first declaring file (1.5 #10).
   - Make deferred-node pushes into another file a table, so the later file walks them in serial order.

**Measure:**
- Wall time, CPU and RSS at 1, 2, 4, 8, 16, 32 and 64 threads against the pool and against Bun.
- The last-round share, discarded CPU, commit lock wait, and duplicated computations (M4a's in-flight metric).

**Gate:**
- Byte-identical to `tsgo --singleThreaded` at 1, 4, 16 and 64 threads on every gate project.
- TSan on the parallel run.
- A seeded forced-commit-order mode, as in M4a's determinism tests, on the conformance corpus.

### Step 5 and on: relax, one rule at a time

Add each rule only when Step 4's last-round share shows it matters:
- Bun's cycle trust and announced cycle commits.
- Limit trust for limits every caller reaches.
- Variance claims.
- Commits within a file when idle, and withholding entries of unfinished files.
- Early publish of record-keyed results (M4a found that most in-flight duplication was two tasks computing the same
  thing before either published).
- Keeping expression results local to the visited file, if the id tie-break question is settled.
- A scheduler with heavy files first and stealing half a run.

Each rule gets a unit test that reproduces the order it guards, and the gate.

### Risks to settle early

- **Ids in output (1.5 #1-#2).** If Step 0 shows the cross-creator tie-break is common on real projects, distrusting
  it sends many files to the last round. Bun's content order would then have to be proven, on the whole corpus, never
  to change tsgo's output. That is a big ask, and the decision gates Step 4's design.
- **Transient symbols and mutable symbol tables** (2.3 #7). This is the largest change to tsgo's code shape. Bun
  rebuilt it entirely. tspp can keep the shape only by publishing symbols as part of the memo entry that finishes
  them.
- **Diagnostic ownership** needs a query-frame stack that tsgo does not have (2.3 #8). Its placement decides whether
  a hit on a cached entry reports exactly what serial order would.
- **Memory.** Program-lifetime per-worker arenas plus published tables must stay under the pool's growth. M4a's
  goal 5 failed at 1.43x on the synthetic workload.
