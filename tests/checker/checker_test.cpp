#include "checker/checker.hpp"

#include <gtest/gtest.h>
#include <tbb/task_arena.h>

#include <array>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ast/ast.hpp"
#include "binder/binder.hpp"
#include "checker/links.hpp"
#include "compiler/checkerpool.hpp"
#include "core/arena.hpp"
#include "core/linkstore.hpp"
#include "core/stack.hpp"
#include "parser/parser.hpp"
#include "testutil/harnessutil/harnessutil.hpp"

namespace tspp::checker {
namespace {

using testutil::harnessutil::CompilationResult;
using testutil::harnessutil::compileFiles;
using testutil::harnessutil::TestConfiguration;

std::string formatChain(const ast::Diagnostic& d, int depth = 0) {
  std::string out(static_cast<size_t>(depth * 2), ' ');
  out += d.toString();
  for (const ast::DiagnosticPtr& child : d.messageChain()) {
    out += "\n";
    out += formatChain(*child, depth + 1);
  }
  return out;
}

std::vector<std::string> formatDiagnosticsWithChains(const CompilationResult& result) {
  std::vector<std::string> out;
  for (const ast::DiagnosticPtr& d : result.diagnostics) {
    std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
    out.push_back(prefix + ":" + std::to_string(d->code()) + ":" + formatChain(*d));
  }
  return out;
}

std::vector<std::string> formatDiagnostics(const CompilationResult& result) {
  std::vector<std::string> out;
  for (const ast::DiagnosticPtr& d : result.diagnostics) {
    std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
    out.push_back(prefix + ":" + std::to_string(d->code()) + ":" + d->toString());
  }
  return out;
}

TEST(LinkStore, TrivialAndNonTrivialLinksPreserveIdentityAndCleanup) {
  core::Arena arena;
  struct TrivialLink {
    int32_t value = 0;
  };
  struct OwningLink {
    std::string label;
    std::vector<int32_t> items;
  };

  core::LinkStore<uint64_t, TrivialLink> trivialStore(arena);
  EXPECT_EQ(trivialStore.tryGet(42), nullptr);
  EXPECT_FALSE(trivialStore.has(42));
  TrivialLink* first = trivialStore.get(42);
  first->value = 7;
  EXPECT_TRUE(trivialStore.has(42));
  EXPECT_EQ(trivialStore.tryGet(42), first);
  EXPECT_EQ(trivialStore.get(42)->value, 7);

  // Pointer stability across many inserts into an owning (non-trivially-destructible) LinkStore.
  core::LinkStore<uint64_t, OwningLink> owningStore(arena);
  OwningLink* pinned = owningStore.get(1);
  pinned->label = "stable";
  pinned->items = {1, 2, 3};
  for (uint64_t k = 2; k < 200; ++k) {
    owningStore.get(k)->label = "entry-" + std::to_string(k);
  }
  EXPECT_EQ(owningStore.tryGet(1), pinned);
  EXPECT_EQ(pinned->label, "stable");
  EXPECT_EQ(pinned->items.size(), 3U);
}

TEST(PagedLinkStore, HandlesSparseHighKeysAcrossRadixLevels) {
  core::Arena arena;
  struct Slot {
    uint64_t tag = 0;
  };
  core::PagedLinkStore<Slot> pages(arena);
  EXPECT_EQ(pages.tryGet(0), nullptr);
  EXPECT_EQ(pages.tryGet(10'000'000), nullptr);

  Slot* low = pages.get(0);
  Slot* mid = pages.get(257);
  Slot* high = pages.get(10'000'000);
  low->tag = 11;
  mid->tag = 22;
  high->tag = 33;

  EXPECT_EQ(pages.tryGet(0), low);
  EXPECT_EQ(pages.tryGet(257), mid);
  EXPECT_EQ(pages.tryGet(10'000'000), high);
  EXPECT_EQ(pages.tryGet(1), nullptr);
  EXPECT_EQ(pages.tryGet(10'000'001), nullptr);
  EXPECT_EQ(pages.tryGet(core::PagedLinkStore<Slot>::maxEntries), nullptr);
}

template <core::LinkPages Layout>
void expectLinksExistOnlyOnceCreated() {
  core::Arena arena;
  struct Link {
    uint64_t tag = 7;
    void* refs[3] = {};
  };
  core::PagedLinkStore<Link, Layout> pages(arena);
  Link* first = pages.get(5);
  EXPECT_EQ(first->tag, 7U);
  first->tag = 1;
  // Neighbors in the same page, and keys in pages created later, exist only once a get creates them.
  EXPECT_EQ(pages.tryGet(4), nullptr);
  EXPECT_FALSE(pages.has(6));
  for (uint64_t k = 300; k < 3000; k += 7) {
    pages.get(k)->tag = k;
  }
  EXPECT_EQ(pages.tryGet(5), first);
  EXPECT_EQ(pages.get(5), first);
  EXPECT_EQ(first->tag, 1U);
  EXPECT_EQ(pages.tryGet(307)->tag, 307U);
  EXPECT_EQ(pages.tryGet(308), nullptr);
  EXPECT_TRUE(pages.has(2995));
}

TEST(PagedLinkStore, InlinePagesCreateLinksOnFirstGet) { expectLinksExistOnlyOnceCreated<core::LinkPages::Inline>(); }

TEST(PagedLinkStore, PointerPagesCreateLinksOnFirstGet) {
  expectLinksExistOnlyOnceCreated<core::LinkPages::Pointers>();
}

TEST(NodeIdGenerator, AssignsContiguousBlocksAndPreservesExistingIds) {
  core::Arena arena;
  ast::NodeIdGenerator gen;

  // Pre-assigned id via global getNodeId is preserved.
  ast::Node* preAssigned = arena.make<ast::Node>();
  uint64_t existingId = ast::getNodeId(preAssigned);
  EXPECT_GT(existingId, 0U);
  EXPECT_LT(existingId, ast::blockIdOffset);
  EXPECT_EQ(gen.getNodeId(preAssigned), existingId);

  // Cross a 256-node block boundary and verify all ids are unique and within the block range.
  std::vector<uint64_t> ids;
  constexpr size_t count = ast::blockIdSize + 10;
  ids.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    ast::Node* n = arena.make<ast::Node>();
    uint64_t id = gen.getNodeId(n);
    EXPECT_GE(id, ast::blockIdOffset);
    EXPECT_EQ(gen.getNodeId(n), id);
    ids.push_back(id);
  }
  std::ranges::sort(ids);
  EXPECT_EQ(std::ranges::unique(ids).begin(), ids.end());
}

ast::SourceFileParseOptions makeParseOptions(std::string_view name) {
  ast::SourceFileParseOptions opts;
  opts.fileName = tspath::rootedFilePathFromNormalized(name);
  return opts;
}

TEST(DenseKeys, ParsedAndBoundFilesAssignImmutablePerFileKeysAndPreserveSequentialIds) {
  auto fileA = parser::parseSourceFile(makeParseOptions("/.src/a.ts"),
                                       "/** @type {Foo} */\nclass A { #x = 1; }\nfunction f(v: Foo) { return v; }\n",
                                       core::ScriptKind::TS);
  auto fileB = parser::parseSourceFile(makeParseOptions("/.src/b.ts"), "class B { #y = 2; }\nconst b = 2;\n",
                                       core::ScriptKind::TS);
  binder::bindSourceFile(fileA.get());
  binder::bindSourceFile(fileB.get());

  ASSERT_NE(fileA->fileUid, 0U);
  ASSERT_NE(fileB->fileUid, 0U);
  EXPECT_NE(fileA->fileUid, fileB->fileUid);
  EXPECT_GT(fileA->denseNodeCounts[static_cast<size_t>(ast::DenseNodeClass::SymbolNodes) - 1], 0U);
  EXPECT_GT(fileA->denseNodeCounts[static_cast<size_t>(ast::DenseNodeClass::Signatures) - 1], 0U);
  EXPECT_GT(fileA->denseNodeCounts[static_cast<size_t>(ast::DenseNodeClass::TypeNodes) - 1], 0U);
  EXPECT_GT(fileA->denseSymbolCount, 0U);

  // Parsed nodes in dense classes carry immutable per-file keys partitioned by DenseNodeClass.
  ast::Node* classA = fileA->statements->nodes[0];
  ast::Node* fnA = fileA->statements->nodes[1];
  ast::Node* fnName = fnA->name();
  ast::Node* paramType = fnA->parameters()[0]->type();
  uint64_t rawFn = fnA->id.load(std::memory_order_relaxed);
  uint64_t rawName = fnName->id.load(std::memory_order_relaxed);
  uint64_t rawType = paramType->id.load(std::memory_order_relaxed);
  ASSERT_TRUE(ast::isDenseKeyOfClass(rawFn, static_cast<uint8_t>(ast::DenseNodeClass::Signatures)));
  ASSERT_TRUE(ast::isDenseKeyOfClass(rawName, static_cast<uint8_t>(ast::DenseNodeClass::SymbolNodes)));
  ASSERT_TRUE(ast::isDenseKeyOfClass(rawType, static_cast<uint8_t>(ast::DenseNodeClass::TypeNodes)));
  EXPECT_EQ(ast::denseKeyFileUid(rawName), fileA->fileUid);
  EXPECT_LT(ast::denseKeyLocalIndex(rawName),
            fileA->denseNodeCounts[static_cast<size_t>(ast::DenseNodeClass::SymbolNodes) - 1]);
  // Structural nodes outside the 3 dense classes keep id == 0 until getNodeId is called.
  EXPECT_FALSE(ast::isDenseKey(classA->id.load(std::memory_order_relaxed)));

  // getNodeId returns a stable sequential id without mutating a node's immutable dense key.
  uint64_t seqName = ast::getNodeId(fnName);
  EXPECT_GT(seqName, 0U);
  EXPECT_LT(seqName, ast::blockIdOffset);
  EXPECT_EQ(ast::getNodeId(fnName), seqName);
  EXPECT_EQ(fnName->id.load(std::memory_order_relaxed), rawName);

  // Bound symbols carry immutable dense keys and getSymbolId stays sequential without mutating Symbol::id.
  ast::Symbol* symA = ast::nodeSymbol(classA);
  ASSERT_NE(symA, nullptr);
  uint64_t rawSymA = symA->id.load(std::memory_order_relaxed);
  ASSERT_TRUE(ast::isDenseKey(rawSymA));
  EXPECT_EQ(ast::denseKeyFileUid(rawSymA), fileA->fileUid);
  EXPECT_LT(ast::denseKeyLocalIndex(rawSymA), fileA->denseSymbolCount);
  uint64_t seqSymA = ast::getSymbolId(symA);
  EXPECT_GT(seqSymA, 0U);
  EXPECT_LT(seqSymA, ast::blockIdOffset);
  EXPECT_EQ(ast::getSymbolId(symA), seqSymA);
  EXPECT_EQ(symA->id.load(std::memory_order_relaxed), rawSymA);

  // Lazily parsed JSDoc nodes do not receive file dense keys even for dense-class kinds (TypeReference, Identifier).
  std::span<ast::Node* const> jsdocs = classA->jsDoc(fileA.get());
  ASSERT_FALSE(jsdocs.empty());
  ast::NodeList* tags = jsdocs[0]->asJSDoc()->tags;
  ASSERT_NE(tags, nullptr);
  ASSERT_FALSE(tags->nodes.empty());
  ast::Node* typeExpr = tags->nodes[0]->asJSDocTypeTag()->typeExpression;
  ASSERT_NE(typeExpr, nullptr);
  ast::Node* typeRef = typeExpr->asJSDocTypeExpression()->type;
  ASSERT_NE(typeRef, nullptr);
  ast::Node* typeName = typeRef->asTypeReferenceNode()->typeName;
  ASSERT_NE(typeName, nullptr);
  ASSERT_EQ(ast::denseNodeClassForKind(typeExpr->kind), ast::DenseNodeClass::TypeNodes);
  ASSERT_EQ(ast::denseNodeClassForKind(typeRef->kind), ast::DenseNodeClass::TypeNodes);
  ASSERT_EQ(ast::denseNodeClassForKind(typeName->kind), ast::DenseNodeClass::SymbolNodes);
  EXPECT_FALSE(ast::isDenseKey(typeExpr->id.load(std::memory_order_relaxed)));
  EXPECT_FALSE(ast::isDenseKey(typeRef->id.load(std::memory_order_relaxed)));
  EXPECT_FALSE(ast::isDenseKey(typeName->id.load(std::memory_order_relaxed)));
}

TEST(DenseKeys, SequentialIdsStayStableAcrossSharedOwnersAndReclaimOnDestruction) {
  uint32_t sharedUid = 0;
  uint64_t expectedNodeId = 0;
  uint64_t expectedSymbolId = 0;
  {
    std::shared_ptr<ast::SourceFile> owner1 =
        parser::parseSourceFile(makeParseOptions("/.src/priv.ts"), "class C { #x = 1; }\n", core::ScriptKind::TS);
    binder::bindSourceFile(owner1.get());
    sharedUid = owner1->fileUid;
    ASSERT_NE(sharedUid, 0U);

    ast::Node* cls = owner1->statements->nodes[0];
    ast::Node* clsName = cls->name();
    ast::Symbol* clsSym = ast::nodeSymbol(cls);
    ASSERT_NE(clsName, nullptr);
    ASSERT_NE(clsSym, nullptr);

    // Binding a class with a private field calls getSymbolId on the class symbol, and getNodeId records the name.
    expectedNodeId = ast::getNodeId(clsName);
    expectedSymbolId = ast::getSymbolId(clsSym);
    EXPECT_GE(ast::denseSequentialIdCount(sharedUid), 2U);

    // Dropping one shared owner preserves stable sequential IDs while another owner holds the SourceFile.
    std::shared_ptr<ast::SourceFile> owner2 = owner1;
    owner1.reset();
    EXPECT_EQ(ast::getNodeId(clsName), expectedNodeId);
    EXPECT_EQ(ast::getSymbolId(clsSym), expectedSymbolId);
    EXPECT_GE(ast::denseSequentialIdCount(sharedUid), 2U);
  }
  EXPECT_EQ(ast::denseSequentialIdCount(sharedUid), 0U);

  // Checker-owned local factories also reclaim both node and symbol sequential IDs on destruction.
  uint32_t localUid = ast::nextFileUid();
  {
    ast::NodeFactory localFactory;
    localFactory.setDenseFileUid(localUid);
    ast::Node* syntheticId = localFactory.newIdentifier("local");
    ast::Symbol* localSym = ast::newSymbol(localFactory.arena());
    localSym->id.store(ast::makeDenseKey(localUid, 0), std::memory_order_relaxed);
    EXPECT_GT(ast::getNodeId(syntheticId), 0U);
    EXPECT_GT(ast::getSymbolId(localSym), 0U);
    EXPECT_EQ(ast::denseSequentialIdCount(localUid), 2U);
  }
  EXPECT_EQ(ast::denseSequentialIdCount(localUid), 0U);
}

TEST(DenseLinkStore, ReadsDoNotAllocateAndHandlesAstLocalAndFallbackKeys) {
  auto fileA =
      parser::parseSourceFile(makeParseOptions("/.src/a.ts"),
                              "/** @type {Foo} */\nexport const x = 1;\nexport const y = 2;\n", core::ScriptKind::TS);
  auto fileB = parser::parseSourceFile(makeParseOptions("/.src/b.ts"), "export const z = 3;\n", core::ScriptKind::TS);
  binder::bindSourceFile(fileA.get());
  binder::bindSourceFile(fileB.get());

  std::array<ast::SourceFile*, 2> files = {fileA.get(), fileB.get()};
  DenseLayout layout = DenseLayout::build(files);
  uint32_t localUid = ast::nextFileUid();

  core::Arena arena;
  struct Link {
    uint64_t tag = 0;
    void* extra[3] = {};
  };
  NodeLinkStore<Link, ast::DenseNodeClass::SymbolNodes> nodeStore(arena, &layout, localUid);
  SymbolLinkStore<Link, core::LinkPages::Pointers, core::LinkPages::Inline> symStore(arena, &layout, localUid);

  ast::Node* idA0 = fileA->statements->nodes[0]
                        ->asVariableStatement()
                        ->declarationList->asVariableDeclarationList()
                        ->declarations->nodes[0]
                        ->name();
  ast::Node* idA1 = fileA->statements->nodes[1]
                        ->asVariableStatement()
                        ->declarationList->asVariableDeclarationList()
                        ->declarations->nodes[0]
                        ->name();
  ast::Node* idB0 = fileB->statements->nodes[0]
                        ->asVariableStatement()
                        ->declarationList->asVariableDeclarationList()
                        ->declarations->nodes[0]
                        ->name();
  ast::Node* lazyDoc = fileA->statements->nodes[0]
                           ->jsDoc(fileA.get())[0]
                           ->asJSDoc()
                           ->tags->nodes[0]
                           ->asJSDocTypeTag()
                           ->typeExpression->asJSDocTypeExpression()
                           ->type->asTypeReferenceNode()
                           ->typeName;
  ASSERT_EQ(ast::denseNodeClassForKind(lazyDoc->kind), ast::DenseNodeClass::SymbolNodes);
  ast::NodeFactory syntheticFactory;
  syntheticFactory.setDenseFileUid(localUid);
  ast::Node* localNode = syntheticFactory.newIdentifier("local");
  ast::NodeFactory externalFactory;
  ast::Node* fallbackNode = externalFactory.newIdentifier("fallback");

  // Non-allocating tryGet leaves untouched stores at zero bytes and does not mutate ids.
  EXPECT_EQ(nodeStore.tryGet(idA0), nullptr);
  EXPECT_EQ(nodeStore.tryGet(localNode), nullptr);
  EXPECT_EQ(nodeStore.tryGet(lazyDoc), nullptr);
  EXPECT_EQ(nodeStore.tryGet(fallbackNode), nullptr);
  EXPECT_EQ(nodeStore.bytesAllocated(), 0U);
  EXPECT_EQ(lazyDoc->id.load(std::memory_order_relaxed), 0U);
  EXPECT_EQ(fallbackNode->id.load(std::memory_order_relaxed), 0U);

  nodeStore.get(idA0)->tag = 10;
  nodeStore.get(idB0)->tag = 20;
  nodeStore.get(localNode)->tag = 30;
  nodeStore.get(lazyDoc)->tag = 40;
  nodeStore.get(fallbackNode)->tag = 50;

  EXPECT_EQ(nodeStore.tryGet(idA0)->tag, 10U);
  EXPECT_EQ(nodeStore.tryGet(idA1), nullptr);  // neighbor in same page still absent
  EXPECT_EQ(nodeStore.tryGet(idB0)->tag, 20U);
  EXPECT_EQ(nodeStore.tryGet(localNode)->tag, 30U);
  EXPECT_EQ(nodeStore.tryGet(lazyDoc)->tag, 40U);
  EXPECT_EQ(nodeStore.tryGet(fallbackNode)->tag, 50U);
  EXPECT_EQ(lazyDoc->id.load(std::memory_order_relaxed), 0U);
  EXPECT_GT(nodeStore.bytesAllocated(), 0U);

  // SymbolLinkStore with Pointer AST pages + Inline local pages + fallback.
  ast::Symbol* symA = fileA->locals->get("x");
  ast::Symbol* symB = fileB->locals->get("z");
  ASSERT_NE(symA, nullptr);
  ASSERT_NE(symB, nullptr);
  ast::Symbol* localSym0 = ast::newSymbol(arena);
  localSym0->id.store(ast::makeDenseKey(localUid, 0), std::memory_order_relaxed);
  ast::Symbol* localSym1 = ast::newSymbol(arena);
  localSym1->id.store(ast::makeDenseKey(localUid, 1), std::memory_order_relaxed);
  ast::Symbol* fallbackSym = ast::newSymbol(arena);

  EXPECT_EQ(symStore.tryGet(symA), nullptr);
  EXPECT_EQ(symStore.tryGet(localSym0), nullptr);
  EXPECT_EQ(symStore.tryGet(fallbackSym), nullptr);
  EXPECT_EQ(symStore.bytesAllocated(), 0U);

  symStore.get(symA)->tag = 101;
  symStore.get(localSym0)->tag = 202;
  symStore.get(fallbackSym)->tag = 303;
  EXPECT_EQ(symStore.tryGet(symA)->tag, 101U);
  EXPECT_EQ(symStore.tryGet(symB), nullptr);
  EXPECT_EQ(symStore.tryGet(localSym0)->tag, 202U);
  EXPECT_EQ(symStore.tryGet(localSym1), nullptr);  // inline local page bitmap keeps uncreated slot absent
  EXPECT_EQ(symStore.tryGet(fallbackSym)->tag, 303U);
  EXPECT_EQ(fallbackSym->id.load(std::memory_order_relaxed), 0U);
}

TEST(DenseLinkStore, SparseLayoutAndSharedSourceFileAcrossConcurrentPrograms) {
  auto sharedLib =
      parser::parseSourceFile(makeParseOptions("/.lib/lib.d.ts"),
                              "declare const libA: number;\ndeclare const libB: string;\n", core::ScriptKind::TS);
  binder::bindSourceFile(sharedLib.get());

  // Force a large fileUid gap (mirroring CachedCompilerHost reusing lib.*.d.ts in later conformance configs).
  for (int i = 0; i < 400; ++i) {
    (void)ast::nextFileUid();
  }
  auto progFile1 = parser::parseSourceFile(makeParseOptions("/.src/p1.ts"), "const p1 = libA;\n", core::ScriptKind::TS);
  auto progFile2 = parser::parseSourceFile(makeParseOptions("/.src/p2.ts"), "const p2 = libB;\n", core::ScriptKind::TS);
  binder::bindSourceFile(progFile1.get());
  binder::bindSourceFile(progFile2.get());

  std::array<ast::SourceFile*, 2> files1 = {sharedLib.get(), progFile1.get()};
  std::array<ast::SourceFile*, 2> files2 = {progFile2.get(), sharedLib.get()};
  DenseLayout layout1 = DenseLayout::build(files1);
  DenseLayout layout2 = DenseLayout::build(files2);
  EXPECT_NE(layout1.symbolPageBase(sharedLib->fileUid), kInvalidPageBase);
  EXPECT_NE(layout2.symbolPageBase(sharedLib->fileUid), kInvalidPageBase);

  ast::Symbol* libA = sharedLib->locals->get("libA");
  ast::Symbol* libB = sharedLib->locals->get("libB");
  ASSERT_NE(libA, nullptr);
  ASSERT_NE(libB, nullptr);
  uint64_t savedLibAId = libA->id.load(std::memory_order_relaxed);
  uint64_t savedLibBId = libB->id.load(std::memory_order_relaxed);

  // Two programs concurrently read/write their own stores backed by the shared lib.d.ts SourceFile.
  auto runProgram = [&](const DenseLayout& layout, uint64_t tagOffset) {
    core::Arena arena;
    SymbolLinkStore<uint64_t> store(arena, &layout, ast::nextFileUid());
    for (int iter = 0; iter < 50; ++iter) {
      *store.get(libA) = tagOffset + 1;
      *store.get(libB) = tagOffset + 2;
      EXPECT_EQ(*store.tryGet(libA), tagOffset + 1);
      EXPECT_EQ(*store.tryGet(libB), tagOffset + 2);
    }
  };
  std::thread t1(runProgram, std::cref(layout1), 1000);
  std::thread t2(runProgram, std::cref(layout2), 2000);
  t1.join();
  t2.join();

  EXPECT_EQ(libA->id.load(std::memory_order_relaxed), savedLibAId);
  EXPECT_EQ(libB->id.load(std::memory_order_relaxed), savedLibBId);
}

TEST(DenseLinkStore, SignatureHelpClearsPreviouslyUncachedAncestorLinks) {
  constexpr std::string_view kSource = R"(
interface Monad<A> { Array: A[] }
type MonadIdentifier = keyof Monad<unknown>;
declare const setBindGeneric: <I extends MonadIdentifier>(
  id: I,
  bind: <A, B>(g: (a: A) => Monad<B>[I]) => (fa: Monad<A>[I]) => Monad<B>[I],
) => void;
setBindGeneric("Array", g => fa => fa.flatMap(g));
)";
  TestConfiguration editorFirstConfig{{"strict", "true"}, {"noemit", "true"}, {"checkorder", "editorfirst"}};
  auto editorFirstResult = compileFiles({{"/.src/a.ts", std::string(kSource)}}, {}, &editorFirstConfig, nullptr,
                                        tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(editorFirstResult->error, "");
  ASSERT_EQ(editorFirstResult->diagnostics.size(), 2U);
  EXPECT_EQ(editorFirstResult->diagnostics[0]->code(), 2719);
  EXPECT_EQ(editorFirstResult->diagnostics[1]->code(), 2345);
}

TEST(CheckerPrelude, DenseLinkStoreCopyFromPreludeIsolatesWorkers) {
  auto fileA = parser::parseSourceFile(makeParseOptions("/.src/a.ts"), "export const a = 1;\n", core::ScriptKind::TS);
  binder::bindSourceFile(fileA.get());
  std::array<ast::SourceFile*, 1> files = {fileA.get()};
  DenseLayout layout = DenseLayout::build(files);

  uint32_t preludeUid = ast::nextFileUid();
  uint32_t worker1Uid = ast::nextFileUid();
  uint32_t worker2Uid = ast::nextFileUid();

  struct Extra {
    int value = 0;
  };
  struct Link {
    int tag = 0;
    Extra* extra = nullptr;
  };

  core::Arena preludeArena;
  ast::Symbol* astSym = ast::nodeSymbol(fileA->statements->nodes[0]
                                            ->asVariableStatement()
                                            ->declarationList->asVariableDeclarationList()
                                            ->declarations->nodes[0]);
  ASSERT_NE(astSym, nullptr);
  ast::Symbol* preludeSym = ast::newSymbol(preludeArena);
  preludeSym->id.store(ast::makeDenseKey(preludeUid, 3), std::memory_order_relaxed);
  ast::Symbol* fallbackSym = ast::newSymbol(preludeArena);

  SymbolLinkStore<Link> preludeStore(preludeArena, &layout, preludeUid);
  preludeStore.get(astSym)->tag = 10;
  preludeStore.get(astSym)->extra = preludeArena.make<Extra>(Extra{100});
  preludeStore.get(preludeSym)->tag = 20;
  preludeStore.get(preludeSym)->extra = preludeArena.make<Extra>(Extra{200});
  preludeStore.get(fallbackSym)->tag = 30;
  preludeStore.get(fallbackSym)->extra = preludeArena.make<Extra>(Extra{300});

  auto cloneInto = [](core::Arena& arena) {
    return [&arena](Link& dst, const Link& src) {
      dst = src;
      if (src.extra != nullptr) {
        dst.extra = arena.make<Extra>(*src.extra);
      }
    };
  };

  core::Arena worker1Arena;
  SymbolLinkStore<Link> worker1(worker1Arena, &layout, worker1Uid, preludeUid);
  worker1.copyFromPrelude(preludeStore, cloneInto(worker1Arena));

  core::Arena worker2Arena;
  SymbolLinkStore<Link> worker2(worker2Arena, &layout, worker2Uid, preludeUid);
  worker2.copyFromPrelude(preludeStore, cloneInto(worker2Arena));

  // Mutate every entry (including nested extra storage) in worker 1.
  for (ast::Symbol* sym : {astSym, preludeSym, fallbackSym}) {
    Link* l1 = worker1.tryGet(sym);
    ASSERT_NE(l1, nullptr);
    ASSERT_NE(l1->extra, nullptr);
    l1->tag += 1;
    l1->extra->value += 1;
  }

  // Prelude and worker 2 remain untouched.
  EXPECT_EQ(preludeStore.tryGet(astSym)->tag, 10);
  EXPECT_EQ(preludeStore.tryGet(astSym)->extra->value, 100);
  EXPECT_EQ(preludeStore.tryGet(preludeSym)->tag, 20);
  EXPECT_EQ(preludeStore.tryGet(preludeSym)->extra->value, 200);
  EXPECT_EQ(preludeStore.tryGet(fallbackSym)->tag, 30);
  EXPECT_EQ(preludeStore.tryGet(fallbackSym)->extra->value, 300);

  EXPECT_EQ(worker2.tryGet(astSym)->tag, 10);
  EXPECT_EQ(worker2.tryGet(astSym)->extra->value, 100);
  EXPECT_EQ(worker2.tryGet(preludeSym)->tag, 20);
  EXPECT_EQ(worker2.tryGet(preludeSym)->extra->value, 200);
  EXPECT_EQ(worker2.tryGet(fallbackSym)->tag, 30);
  EXPECT_EQ(worker2.tryGet(fallbackSym)->extra->value, 300);
}

TEST(CheckerPrelude, RemainsImmutableAcrossConcurrentPoolCheckers) {
  // Exercises prelude globals, cross-file global interface merging, late-bound computed members on merged globals,
  // literal/union/mapped/conditional/index types, and global error diagnostics across 4 concurrent checkers.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/g1.ts", R"(
declare const globalKey: unique symbol;
interface SharedGlobal {
  a: string;
  [globalKey]: boolean;
}
declare namespace SharedGlobal {
  export const version: number;
}
const g1Ok: SharedGlobal = { a: "hi", b: 1, [globalKey]: true };
const g1Bad: number = g1Ok.a;
const arr1: readonly number[] = [1, 2, 3].map(x => x + 1);
const strBad: number = "".toUpperCase();
)"},
      {"/.src/g2.ts", R"(
interface SharedGlobal {
  b: number;
  [k: string]: unknown;
}
declare namespace SharedGlobal {
  export function make(): SharedGlobal;
}
const g2Made = SharedGlobal.make();
const g2Idx: string = g2Made["extra"];
const g2Tag: boolean = typeof g2Made;
const g2Prom: Promise<string> = Promise.resolve(42);
)"},
      {"/.src/m1.ts", R"(
export type Box<T> = { value: T; tags: ReadonlyArray<string> };
export type Mapped<T> = { [K in keyof T]: T[K] extends string ? number : boolean };
export type Disc = { kind: "a"; v: number } | { kind: "b"; v: string };
export function use(d: Disc, box: Box<number>) {
  const m: Mapped<SharedGlobal> = { a: 1, b: true };
  const bad: string = m.a;
  const f = (x: number) => x.toFixed();
  const bound: number = f.bind(null, 1)();
  return { d, box, bad, bound, keys: Object.keys(globalThis) };
}
)"},
      {"/.src/m2.ts", R"(
import { Box, Disc, use } from "./m1";
const b: Box<number> = { value: 1, tags: ["x"] };
const d: Disc = { kind: "a", v: "wrong" };
const out = use(d, b);
const zeroBad: string = 0;
const boolBad: number = true;
const reBad: number = /abc/;
export { out, zeroBad, boolBad, reBad };
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto single = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(single->error, "");
  EXPECT_EQ(single->unported, std::vector<std::string>{});
  std::vector<std::string> expectedDiags = formatDiagnosticsWithChains(*single);
  ASSERT_FALSE(expectedDiags.empty());

  auto opts4 = std::make_shared<core::CompilerOptions>(*single->options);
  opts4->checkers = 4;
  std::vector<tspath::RootedFilePath> rootNames;
  for (const auto& f : files) {
    rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
  }
  tsoptions::ParsedCommandLinePtr cmd4 = tsoptions::newParsedCommandLine(
      opts4, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
  auto prog4 = compiler::Program::newProgram(
      compiler::ProgramOptions{.config = cmd4, .singleThreaded = core::Tristate::False, .host = single->host.get()});
  ASSERT_EQ(prog4->checkerPool().checkerCount(), 4U);

  const CheckerPrelude* prelude = prog4->checkerPrelude();
  ASSERT_NE(prelude, nullptr);
  EXPECT_GT(prelude->typeCount(), 0U);
  EXPECT_GT(prelude->signatureCount(), 0U);
  uint64_t hashBefore = prelude->snapshotHash();

  std::vector<ast::DiagnosticPtr> collected = prog4->getProgramDiagnostics();
  std::ranges::move(prog4->getSyntacticDiagnostics(nullptr), std::back_inserter(collected));
  std::ranges::move(prog4->getGlobalDiagnostics(), std::back_inserter(collected));
  std::ranges::move(prog4->getSemanticDiagnostics(nullptr), std::back_inserter(collected));
  collected = compiler::sortAndDeduplicateDiagnostics(std::move(collected));

  // Frozen prelude Types, Signatures, IndexInfos, and global Symbols must not mutate under concurrent checking.
  EXPECT_EQ(prelude->snapshotHash(), hashBefore);

  std::vector<std::string> gotDiags;
  for (const ast::DiagnosticPtr& d : collected) {
    std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
    gotDiags.push_back(prefix + ":" + std::to_string(d->code()) + ":" + formatChain(*d));
  }
  EXPECT_EQ(gotDiags, expectedDiags);
}

TEST(CheckerPrelude, PreservesDeferredStartupDiagnosticsAcrossPoolCheckers) {
  // mergePatternAmbientModules evaluates module import-attribute types during startup and can queue deferred
  // diagnostics (such as missing-property errors in `typeof obj.missing`). Verify pool checkers report the exact
  // same diagnostics as standalone checking while keeping the frozen prelude immutable.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
declare const obj: {};
declare module "*.x" with { type: typeof obj.missing } {
  export const a: number;
}
)"},
      {"/.src/b.ts", R"(
declare module "*.x" with { type: string } {
  export const b: string;
}
)"},
      {"/.src/c.ts", "export const c: number = 1;\n"},
      {"/.src/d.ts", "export const d: string = \"ok\";\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto single = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(single->error, "");
  EXPECT_EQ(single->unported, std::vector<std::string>{});
  std::vector<std::string> expectedDiags = formatDiagnosticsWithChains(*single);
  ASSERT_FALSE(expectedDiags.empty());
  EXPECT_TRUE(
      std::ranges::any_of(expectedDiags, [](const std::string& d) { return d.find(":2339:") != std::string::npos; }));

  auto opts4 = std::make_shared<core::CompilerOptions>(*single->options);
  opts4->checkers = 4;
  std::vector<tspath::RootedFilePath> rootNames;
  for (const auto& f : files) {
    rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
  }
  tsoptions::ParsedCommandLinePtr cmd4 = tsoptions::newParsedCommandLine(
      opts4, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
  auto prog4 = compiler::Program::newProgram(
      compiler::ProgramOptions{.config = cmd4, .singleThreaded = core::Tristate::False, .host = single->host.get()});
  ASSERT_EQ(prog4->checkerPool().checkerCount(), 4U);

  const CheckerPrelude* prelude = prog4->checkerPrelude();
  ASSERT_NE(prelude, nullptr);
  uint64_t hashBefore = prelude->snapshotHash();

  std::vector<ast::DiagnosticPtr> collected = prog4->getProgramDiagnostics();
  std::ranges::move(prog4->getSyntacticDiagnostics(nullptr), std::back_inserter(collected));
  std::ranges::move(prog4->getGlobalDiagnostics(), std::back_inserter(collected));
  std::ranges::move(prog4->getSemanticDiagnostics(nullptr), std::back_inserter(collected));
  collected = compiler::sortAndDeduplicateDiagnostics(std::move(collected));

  EXPECT_EQ(prelude->snapshotHash(), hashBefore);

  std::vector<std::string> gotDiags;
  for (const ast::DiagnosticPtr& d : collected) {
    std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
    gotDiags.push_back(prefix + ":" + std::to_string(d->code()) + ":" + formatChain(*d));
  }
  EXPECT_EQ(gotDiags, expectedDiags);
}

TEST(CheckerPrelude, SharesUncachedStartupMemberLayoutsAcrossPoolCheckers) {
  // Two wildcard ambient modules referencing structurally identical non-generic interfaces resolve those interfaces
  // during startup with uncached MemberLayouts (no ObjectFlags::Reference). Concurrent weak-type checks in workers
  // must read the same property list without mutating the shared MemberLayout.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
declare const bad: { c: number };
interface WeakA {
  a?: number;
  b?: string;
}
declare module "*.x" with { kind: WeakA } {
  export const a: number;
}
const checkA: WeakA = bad;
)"},
      {"/.src/b.ts", R"(
interface WeakB {
  a?: number;
  b?: string;
}
declare module "*.x" with { kind: WeakB } {
  export const b: string;
}
const checkB: WeakB = bad;
)"},
      {"/.src/c.ts", "const checkC1: WeakA = bad;\nconst checkC2: WeakB = bad;\n"},
      {"/.src/d.ts", "const checkD1: WeakA = bad;\nconst checkD2: WeakB = bad;\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto single = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(single->error, "");
  EXPECT_EQ(single->unported, std::vector<std::string>{});
  std::vector<std::string> expectedDiags = formatDiagnosticsWithChains(*single);
  EXPECT_TRUE(
      std::ranges::any_of(expectedDiags, [](const std::string& d) { return d.find(":2559:") != std::string::npos; }));

  auto opts4 = std::make_shared<core::CompilerOptions>(*single->options);
  opts4->checkers = 4;
  std::vector<tspath::RootedFilePath> rootNames;
  for (const auto& f : files) {
    rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
  }
  tsoptions::ParsedCommandLinePtr cmd4 = tsoptions::newParsedCommandLine(
      opts4, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
  auto prog4 = compiler::Program::newProgram(
      compiler::ProgramOptions{.config = cmd4, .singleThreaded = core::Tristate::False, .host = single->host.get()});
  ASSERT_EQ(prog4->checkerPool().checkerCount(), 4U);

  const CheckerPrelude* prelude = prog4->checkerPrelude();
  ASSERT_NE(prelude, nullptr);
  uint64_t hashBefore = prelude->snapshotHash();

  std::vector<ast::DiagnosticPtr> collected = prog4->getProgramDiagnostics();
  std::ranges::move(prog4->getSyntacticDiagnostics(nullptr), std::back_inserter(collected));
  std::ranges::move(prog4->getGlobalDiagnostics(), std::back_inserter(collected));
  std::ranges::move(prog4->getSemanticDiagnostics(nullptr), std::back_inserter(collected));
  collected = compiler::sortAndDeduplicateDiagnostics(std::move(collected));

  EXPECT_EQ(prelude->snapshotHash(), hashBefore);

  std::vector<std::string> gotDiags;
  for (const ast::DiagnosticPtr& d : collected) {
    std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
    gotDiags.push_back(prefix + ":" + std::to_string(d->code()) + ":" + formatChain(*d));
  }
  EXPECT_EQ(gotDiags, expectedDiags);
}

TEST(CheckerPrelude, HandlesStartupInferenceContextsSafelyAcrossPoolCheckers) {
  // Comparing wildcard ambient-module attributes can materialize a conditional whose infer parameter is erased by a
  // type alias, leaving a live InferenceContext. Concurrent workers resolving that conditional must neither race on
  // shared InferenceInfo entries nor diverge from standalone diagnostics.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
type Ignore<X> = number;
declare function f<T>(x: T extends Ignore<infer U> ? U : never): void;
declare module "*.x" with { type: typeof f } {
  export const a: number;
}
const checkA: typeof f = (x: string) => {};
)"},
      {"/.src/b.ts", R"(
declare module "*.x" with { type: <T>(x: never) => void } {
  export const b: string;
}
const checkB: typeof f = (x: string) => {};
)"},
      {"/.src/c.ts", "const checkC: typeof f = (x: string) => {};\n"},
      {"/.src/d.ts", "const checkD: typeof f = (x: string) => {};\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto single = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(single->error, "");
  EXPECT_EQ(single->unported, std::vector<std::string>{});
  std::vector<std::string> expectedDiags = formatDiagnosticsWithChains(*single);
  ASSERT_FALSE(expectedDiags.empty());

  auto opts4 = std::make_shared<core::CompilerOptions>(*single->options);
  opts4->checkers = 4;
  std::vector<tspath::RootedFilePath> rootNames;
  for (const auto& f : files) {
    rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
  }
  tsoptions::ParsedCommandLinePtr cmd4 = tsoptions::newParsedCommandLine(
      opts4, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
  auto prog4 = compiler::Program::newProgram(
      compiler::ProgramOptions{.config = cmd4, .singleThreaded = core::Tristate::False, .host = single->host.get()});
  ASSERT_EQ(prog4->checkerPool().checkerCount(), 4U);
  EXPECT_EQ(prog4->checkerPrelude(), nullptr);

  std::vector<ast::DiagnosticPtr> collected = prog4->getProgramDiagnostics();
  std::ranges::move(prog4->getSyntacticDiagnostics(nullptr), std::back_inserter(collected));
  std::ranges::move(prog4->getGlobalDiagnostics(), std::back_inserter(collected));
  std::ranges::move(prog4->getSemanticDiagnostics(nullptr), std::back_inserter(collected));
  collected = compiler::sortAndDeduplicateDiagnostics(std::move(collected));

  std::vector<std::string> gotDiags;
  for (const ast::DiagnosticPtr& d : collected) {
    std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
    gotDiags.push_back(prefix + ":" + std::to_string(d->code()) + ":" + formatChain(*d));
  }
  EXPECT_EQ(gotDiags, expectedDiags);
}

TEST(CheckerPrelude, OverlaysContextualSignatureThisAndTypeParametersAcrossPoolCheckers) {
  // Comparing wildcard ambient-module attributes can freeze a function-expression Signature during startup before
  // contextual typing assigns its implicit `this` parameter or contextual type parameters. Workers writing those
  // fields through the signature overlay must also read them through overlay-aware accessors without crashing or
  // mutating the frozen prelude.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
const f: (this: { n: number }) => void = function self(): void {
  this.n;
  declare module "*.x" with { type: typeof self } {}
};
declare module "*.x" with { type: () => void } {}
const g: <T>(x: T) => T = function id(x) {
  declare module "*.y" with { type: typeof id } {}
  return x;
};
declare module "*.y" with { type: (x: any) => any } {}
)"},
      {"/.src/b.ts", "const b1 = g<number>(1);\nconst b2: string = g<number>(1);\n"},
      {"/.src/c.ts", "const c1 = f.call({ n: 1 });\nconst c2 = f.call({});\n"},
      {"/.src/d.ts", "const d1 = g<string>(\"ok\");\nconst d2 = f.call({ n: 2 });\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto single = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(single->error, "");
  EXPECT_EQ(single->unported, std::vector<std::string>{});
  std::vector<std::string> expectedDiags = formatDiagnosticsWithChains(*single);
  ASSERT_FALSE(expectedDiags.empty());

  auto opts4 = std::make_shared<core::CompilerOptions>(*single->options);
  opts4->checkers = 4;
  std::vector<tspath::RootedFilePath> rootNames;
  for (const auto& f : files) {
    rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
  }
  tsoptions::ParsedCommandLinePtr cmd4 = tsoptions::newParsedCommandLine(
      opts4, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
  auto prog4 = compiler::Program::newProgram(
      compiler::ProgramOptions{.config = cmd4, .singleThreaded = core::Tristate::False, .host = single->host.get()});
  ASSERT_EQ(prog4->checkerPool().checkerCount(), 4U);

  const CheckerPrelude* prelude = prog4->checkerPrelude();
  ASSERT_NE(prelude, nullptr);
  uint64_t hashBefore = prelude->snapshotHash();

  std::vector<ast::DiagnosticPtr> collected = prog4->getProgramDiagnostics();
  std::ranges::move(prog4->getSyntacticDiagnostics(nullptr), std::back_inserter(collected));
  std::ranges::move(prog4->getGlobalDiagnostics(), std::back_inserter(collected));
  std::ranges::move(prog4->getSemanticDiagnostics(nullptr), std::back_inserter(collected));
  collected = compiler::sortAndDeduplicateDiagnostics(std::move(collected));

  EXPECT_EQ(prelude->snapshotHash(), hashBefore);

  std::vector<std::string> gotDiags;
  for (const ast::DiagnosticPtr& d : collected) {
    std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
    gotDiags.push_back(prefix + ":" + std::to_string(d->code()) + ":" + formatChain(*d));
  }
  EXPECT_EQ(gotDiags, expectedDiags);
}

TEST(Checker, ReportsGlobalThisAndUndefinedRedeclaration) {
  auto result = compileFiles({{"/.src/g.ts", "var globalThis = 1;\nvar undefined = 2;\n"}}, {}, nullptr, nullptr,
                             tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/g.ts:2397:Declaration name conflicts with built-in global identifier 'globalThis'.",
                "/.src/g.ts:2397:Declaration name conflicts with built-in global identifier 'undefined'.",
            }));
}

TEST(Checker, ReportsCrossFileBlockScopedRedeclarationWithRelatedInfo) {
  auto result = compileFiles({{"/.src/a.ts", "let x = 1;\n"}, {"/.src/b.ts", "let x = 2;\n"}}, {}, nullptr, nullptr,
                             tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(formatDiagnostics(*result), (std::vector<std::string>{
                                            "/.src/a.ts:2451:Cannot redeclare block-scoped variable 'x'.",
                                            "/.src/b.ts:2451:Cannot redeclare block-scoped variable 'x'.",
                                        }));
  ASSERT_EQ(result->diagnostics.size(), 2U);
  EXPECT_EQ(result->diagnostics[0]->relatedInformation().size(), 1U);
  EXPECT_EQ(result->diagnostics[1]->relatedInformation().size(), 1U);
}

TEST(Checker, NamesTransitivelyReachedModuleUsingItsPackageExports) {
  TestConfiguration config{{"module", "preserve"}};
  auto result = compileFiles(
      {{"/.src/main.ts", "import {make} from './bridge'; export const value = make();"}},
      {{"/.src/bridge.ts", "export {make} from 'pkg/public';"},
       {"/.src/node_modules/pkg/package.json", R"({"name":"pkg","exports":{"./public":{"types":"./internal.d.ts"}}})"},
       {"/.src/node_modules/pkg/internal.d.ts",
        "export declare class Token {private brand: void;} export declare function make(): Token;"}},
      &config, nullptr, tspath::RootedDirectoryPath("/.src"), {});
  ASSERT_EQ(result->error, "");
  auto& program = *result->program;
  auto* main = program.getSourceFileByPath(tspath::PathKey("/.src/main.ts"));
  auto* target = program.getSourceFileByPath(tspath::PathKey("/.src/node_modules/pkg/internal.d.ts"));
  ASSERT_NE(main, nullptr);
  ASSERT_NE(target, nullptr);
  program.bindSourceFiles();
  auto* symbol = ast::nodeSymbol(target);
  ASSERT_NE(symbol, nullptr);
  auto specifier = program.getTypeChecker().getSpecifierForModuleSymbol(symbol, main);
  EXPECT_EQ(specifier.specifier.asString(), "pkg/public");
}

TEST(Checker, ReportsMissingGlobalTypesUnderNoLib) {
  TestConfiguration strictCfg = {{"nolib", "true"}, {"strict", "true"}};
  auto strictResult = compileFiles({{"/.src/empty.ts", ";\n"}}, {}, &strictCfg, nullptr,
                                   tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(strictResult->error, "");
  EXPECT_TRUE(strictResult->unported.empty());
  EXPECT_EQ(formatDiagnostics(*strictResult), (std::vector<std::string>{
                                                  "<global>:2318:Cannot find global type 'Array'.",
                                                  "<global>:2318:Cannot find global type 'Boolean'.",
                                                  "<global>:2318:Cannot find global type 'CallableFunction'.",
                                                  "<global>:2318:Cannot find global type 'Function'.",
                                                  "<global>:2318:Cannot find global type 'IArguments'.",
                                                  "<global>:2318:Cannot find global type 'NewableFunction'.",
                                                  "<global>:2318:Cannot find global type 'Number'.",
                                                  "<global>:2318:Cannot find global type 'Object'.",
                                                  "<global>:2318:Cannot find global type 'RegExp'.",
                                                  "<global>:2318:Cannot find global type 'String'.",
                                              }));

  TestConfiguration nonStrictCfg = {{"nolib", "true"}, {"strict", "false"}};
  auto nonStrictResult = compileFiles({{"/.src/empty.ts", ";\n"}}, {}, &nonStrictCfg, nullptr,
                                      tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(nonStrictResult->error, "");
  EXPECT_TRUE(nonStrictResult->unported.empty());
  EXPECT_EQ(formatDiagnostics(*nonStrictResult), (std::vector<std::string>{
                                                     "<global>:2318:Cannot find global type 'Array'.",
                                                     "<global>:2318:Cannot find global type 'Boolean'.",
                                                     "<global>:2318:Cannot find global type 'Function'.",
                                                     "<global>:2318:Cannot find global type 'IArguments'.",
                                                     "<global>:2318:Cannot find global type 'Number'.",
                                                     "<global>:2318:Cannot find global type 'Object'.",
                                                     "<global>:2318:Cannot find global type 'RegExp'.",
                                                     "<global>:2318:Cannot find global type 'String'.",
                                                 }));
}

TEST(Checker, ReportsAmbientStatementGrammarErrorAndRecordsUnportedStatements) {
  auto amb = compileFiles({{"/.src/amb.d.ts", "debugger;\n"}}, {}, nullptr, nullptr,
                          tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(amb->error, "");
  EXPECT_TRUE(amb->unported.empty());
  EXPECT_EQ(formatDiagnostics(*amb),
            (std::vector<std::string>{"/.src/amb.d.ts:1036:Statements are not allowed in ambient contexts."}));

  // A file containing an unported construct records it so the conformance runner never treats it as passing.
  auto unported = compileFiles({{"/.src/v.ts",
                                 "declare function key(): \"a\";\n"
                                 "const fn = (param: string) => undefined;\n"
                                 "fn(({ [key()]: c }) => undefined);\n"}},
                               {}, nullptr, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(unported->error, "");
  EXPECT_FALSE(unported->unported.empty());
}

TEST(Checker, ResolvesNamesWithSpellingSuggestionsLibHintsAndBlockScopeTDZ) {
  auto result = compileFiles({{"/.src/names.ts",
                               "const counter = 1;\n"
                               "const typo = countre;\n"
                               "const missing = completelyUnknownName;\n"
                               "const before = later;\n"
                               "const later = 1;\n"
                               "const val = 1;\n"
                               "let badType: val;\n"}},
                             {}, nullptr, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_TRUE(result->unported.empty());
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/names.ts:2552:Cannot find name 'countre'. Did you mean 'counter'?",
                "/.src/names.ts:2304:Cannot find name 'completelyUnknownName'.",
                "/.src/names.ts:2448:Block-scoped variable 'later' used before its declaration.",
                "/.src/names.ts:2454:Variable 'later' is used before being assigned.",
                "/.src/names.ts:2749:'val' refers to a value, but is being used as a type here. Did you mean 'typeof "
                "val'?",
            }));
  ASSERT_EQ(result->diagnostics.size(), 5U);
  EXPECT_EQ(result->diagnostics[0]->relatedInformation().size(), 1U);
  EXPECT_EQ(result->diagnostics[2]->relatedInformation().size(), 1U);

  // Missing ES2015 global suggests updating --lib when lib is ES5.
  TestConfiguration es5LibCfg = {{"lib", "es5"}};
  auto libHint = compileFiles({{"/.src/lib.ts", "const m = Map;\n"}}, {}, &es5LibCfg, nullptr,
                              tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(libHint->error, "");
  EXPECT_TRUE(libHint->unported.empty());
  EXPECT_EQ(formatDiagnostics(*libHint),
            (std::vector<std::string>{
                "/.src/lib.ts:2583:Cannot find name 'Map'. Do you need to change your target library? Try changing "
                "the 'lib' compiler option to 'es2015' or later.",
            }));
}

TEST(Checker, ChecksVariableDeclarationsModifiersAndRedeclaration) {
  auto result = compileFiles({{"/.src/vars.ts",
                               "const uninit;\n"
                               "declare const amb: number = 1;\n"
                               "let n: number = \"bad\";\n"
                               "var r: number = 1;\n"
                               "var r: string = \"a\";\n"
                               "const c = 1;\n"
                               "c = 2;\n"}},
                             {}, nullptr, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_TRUE(result->unported.empty());
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/vars.ts:1155:'const' declarations must be initialized.",
                "/.src/vars.ts:7005:Variable 'uninit' implicitly has an 'any' type.",
                "/.src/vars.ts:1039:Initializers are not allowed in ambient contexts.",
                "/.src/vars.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/vars.ts:2403:Subsequent variable declarations must have the same type.  Variable 'r' must be "
                "of type 'number', but here has type 'string'.",
                "/.src/vars.ts:2588:Cannot assign to 'c' because it is a constant.",
            }));
  ASSERT_EQ(result->diagnostics.size(), 6U);
  EXPECT_EQ(result->diagnostics[4]->relatedInformation().size(), 1U);
}

TEST(Checker, ChecksDefiniteAssignmentImplicitAnyAndUnionNarrowing) {
  TestConfiguration strictCfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/flow.ts",
                               "let uninit: number;\n"
                               "let readUninit = uninit + 1;\n"
                               "let init: number;\n"
                               "init = 1;\n"
                               "let readInit = init + 1;\n"
                               "let evolving;\n"
                               "evolving = 123;\n"
                               "let badEvolving: string = evolving;\n"
                               "let narrow: string | number;\n"
                               "narrow = 42;\n"
                               "let asNum: number = narrow;\n"}},
                             {}, &strictCfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_TRUE(result->unported.empty());
  EXPECT_EQ(formatDiagnostics(*result), (std::vector<std::string>{
                                            "/.src/flow.ts:2454:Variable 'uninit' is used before being assigned.",
                                            "/.src/flow.ts:2322:Type 'number' is not assignable to type 'string'.",
                                        }));
}

TEST(Checker, ChecksOperatorsLiteralsAndUnionErrorMessages) {
  TestConfiguration strictCfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/ops.ts",
                               "declare let u: \"a\" | \"b\" | number;\n"
                               "let plusUnion = u + 100;\n"
                               "let litTypo: \"hello\" | \"world\" = \"helo\";\n"
                               "let num: number = 1;\n"
                               "let badEq = num === \"a\";\n"
                               "let str: string = \"a\";\n"
                               "let badSub = str - 1;\n"
                               "let bitBool = true & false;\n"
                               "let v: void = undefined;\n"
                               "let badVoid = !v;\n"
                               "let nanCmp = num === NaN;\n"
                               "let escaped: \"a\\\"b\\nc\" = \"x\";\n"}},
                             {}, &strictCfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_TRUE(result->unported.empty());
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/ops.ts:2365:Operator '+' cannot be applied to types 'string | number' and 'number'.",
                "/.src/ops.ts:2820:Type '\"helo\"' is not assignable to type '\"hello\" | \"world\"'. Did you mean "
                "'\"hello\"'?",
                "/.src/ops.ts:2367:This comparison appears to be unintentional because the types 'number' and "
                "'string' have no overlap.",
                "/.src/ops.ts:2362:The left-hand side of an arithmetic operation must be of type 'any', 'number', "
                "'bigint' or an enum type.",
                "/.src/ops.ts:2447:The '&' operator is not allowed for boolean types. Consider using '&&' instead.",
                "/.src/ops.ts:1345:An expression of type 'void' cannot be tested for truthiness.",
                "/.src/ops.ts:2845:This condition will always return 'false'.",
                "/.src/ops.ts:2322:Type '\"x\"' is not assignable to type '\"a\\\"b\\nc\"'.",
            }));
  ASSERT_EQ(result->diagnostics.size(), 8U);
  ASSERT_EQ(result->diagnostics[6]->relatedInformation().size(), 1U);
  EXPECT_EQ(result->diagnostics[6]->relatedInformation()[0]->toString(), "Did you mean 'Number.isNaN(num)'?");
}

TEST(Checker, ReportsBinderUnreachableCodeAndNarrowsLogicalAndFalsyTypes) {
  TestConfiguration unreachableCfg = {{"allowunreachablecode", "false"}};
  auto unreachable = compileFiles({{"/.src/unreach.ts", "throw 0;\nconst x = 1;\nconst y = 2;\n"}}, {}, &unreachableCfg,
                                  nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(unreachable->error, "");
  EXPECT_EQ(formatDiagnostics(*unreachable),
            (std::vector<std::string>{"/.src/unreach.ts:7027:Unreachable code detected."}));

  TestConfiguration strictCfg = {{"strict", "true"}};
  auto logicalAnd = compileFiles({{"/.src/and.ts",
                                   "declare let n: number;\n"
                                   "declare let s: string;\n"
                                   "declare let b: bigint;\n"
                                   "let x: 0 | \"\" = n && \"\";\n"
                                   "let y: \"\" | number = s && 1;\n"
                                   "let z: 0n | boolean = b && true;\n"
                                   "let badBigInt: 1n | true = b && true;\n"}},
                                 {}, &strictCfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(logicalAnd->error, "");
  EXPECT_TRUE(logicalAnd->unported.empty());
  EXPECT_EQ(formatDiagnostics(*logicalAnd),
            (std::vector<std::string>{"/.src/and.ts:2322:Type '0n | true' is not assignable to type '1n | true'."}));

  auto nonNullUnknown = compileFiles({{"/.src/nn.ts",
                                       "declare let x: unknown;\n"
                                       "let y: object = x!;\n"
                                       "let z: string = x!;\n"}},
                                     {}, &strictCfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(nonNullUnknown->error, "");
  EXPECT_TRUE(nonNullUnknown->unported.empty());
  EXPECT_EQ(formatDiagnostics(*nonNullUnknown),
            (std::vector<std::string>{"/.src/nn.ts:2322:Type '{}' is not assignable to type 'string'."}));
}

TEST(Checker, ChecksControlFlowStatementsLabelsAndSwitch) {
  TestConfiguration cfg = {
      {"strict", "true"},
      {"nofallthroughcasesinswitch", "true"},
      {"allowunusedlabels", "false"},
  };
  auto result = compileFiles({{"/.src/ctrl.ts",
                               "declare function fn(): boolean;\n"
                               "if (fn) {}\n"
                               "if (true);\n"
                               "declare let n: number;\n"
                               "switch (n) {\n"
                               "  case \"a\":\n"
                               "    break;\n"
                               "  case 1:\n"
                               "    n = 2;\n"
                               "  case 2:\n"
                               "    break;\n"
                               "}\n"
                               "try {} catch (e: number) {}\n"
                               "unusedLabel: {\n"
                               "  break missingLabel;\n"
                               "}\n"
                               "return 1;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_TRUE(result->unported.empty());
  EXPECT_EQ(
      formatDiagnostics(*result),
      (std::vector<std::string>{
          "/.src/ctrl.ts:2774:This condition will always return true since this function is always defined. Did you "
          "mean to call it instead?",
          "/.src/ctrl.ts:1313:The body of an 'if' statement cannot be the empty statement.",
          "/.src/ctrl.ts:2678:Type 'string' is not comparable to type 'number'.",
          "/.src/ctrl.ts:7029:Fallthrough case in switch.",
          "/.src/ctrl.ts:1196:Catch clause variable type annotation must be 'any' or 'unknown' if specified.",
          "/.src/ctrl.ts:7028:Unused label.",
          "/.src/ctrl.ts:1116:A 'break' statement can only jump to a label of an enclosing statement.",
          "/.src/ctrl.ts:1108:A 'return' statement can only be used within a function body.",
      }));

  auto withResult = compileFiles({{"/.src/with.ts", "declare let obj: { a: number };\nwith (obj) {}\n"}}, {}, nullptr,
                                 nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(withResult->error, "");
  EXPECT_TRUE(withResult->unported.empty());
  EXPECT_EQ(formatDiagnostics(*withResult),
            (std::vector<std::string>{
                "/.src/with.ts:1101:'with' statements are not allowed in strict mode.",
                "/.src/with.ts:2410:The 'with' statement is not supported. All symbols in a 'with' block will have "
                "type 'any'.",
            }));
}

TEST(Checker, ChecksNonGenericFunctionsOverloadsParametersAndFlowCall) {
  TestConfiguration cfg = {{"strict", "true"}, {"noimplicitreturns", "true"}};
  auto result = compileFiles({{"/.src/funcs.ts",
                               "function fail(): never {\n"
                               "  throw \"boom\";\n"
                               "}\n"
                               "function returnsViaNever(flag: boolean): number {\n"
                               "  if (flag) {\n"
                               "    return 1;\n"
                               "  }\n"
                               "  fail();\n"
                               "}\n"
                               "function missingReturn(flag: boolean): number {\n"
                               "  if (flag) {\n"
                               "    return 1;\n"
                               "  }\n"
                               "}\n"
                               "function implicitReturn(flag: boolean) {\n"
                               "  if (flag) {\n"
                               "    return 1;\n"
                               "  }\n"
                               "}\n"
                               "function badParams(a?: number, b: number) {}\n"
                               "declare function badDefault(x: number = 1): void;\n"
                               "function implicitAnyParam(x) { return x; }\n"
                               "function badThisPos(x: number, this: string) {}\n"
                               "function missingImpl(x: number): string;\n"
                               "function badOverload(x: number): number;\n"
                               "function badOverload(x: string): number { return 0; }\n"
                               "const arrow: (x: number) => string = x => x + 1;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnostics(*result),
      (std::vector<std::string>{
          "/.src/funcs.ts:2366:Function lacks ending return statement and return type does not include 'undefined'.",
          "/.src/funcs.ts:7030:Not all code paths return a value.",
          "/.src/funcs.ts:1016:A required parameter cannot follow an optional parameter.",
          "/.src/funcs.ts:2371:A parameter initializer is only allowed in a function or constructor implementation.",
          "/.src/funcs.ts:7006:Parameter 'x' implicitly has an 'any' type.",
          "/.src/funcs.ts:2680:A 'this' parameter must be the first parameter.",
          "/.src/funcs.ts:2391:Function implementation is missing or not immediately following the declaration.",
          "/.src/funcs.ts:2394:This overload signature is not compatible with its implementation signature.",
          "/.src/funcs.ts:2322:Type 'number' is not assignable to type 'string'.",
      }));
}

TEST(Checker, ChecksInterfacesTypeAliasesTypeLiteralsAndIndexSignatures) {
  TestConfiguration cfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/ifaces.ts",
                               "interface Circ extends Circ {}\n"
                               "interface Base { x: number; }\n"
                               "interface Sub extends Base { x: string; }\n"
                               "interface A { k: number; }\n"
                               "interface B { k: string; }\n"
                               "interface Conflict extends A, B {}\n"
                               "interface BadIndex {\n"
                               "  [s: string]: number;\n"
                               "  [n: number]: string;\n"
                               "  badProp: boolean;\n"
                               "  [s2: string]: number;\n"
                               "}\n"
                               "interface NeverIndex {\n"
                               "  [k: never]: string;\n"
                               "}\n"
                               "type CircAlias = CircAlias;\n"
                               "type number = string;\n"
                               "type FnOrStr = ((a: number) => void) | string;\n"
                               "declare let fnOrStr: FnOrStr;\n"
                               "let numVal: number = fnOrStr;\n"
                               "declare let inlineFnOrStr: ((a: number) => void) | string;\n"
                               "let numVal2: number = inlineFnOrStr;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_TRUE(result->unported.empty());
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/ifaces.ts:2310:Type 'Circ' recursively references itself as a base type.",
                "/.src/ifaces.ts:2430:Interface 'Sub' incorrectly extends interface 'Base'.\n"
                "  Types of property 'x' are incompatible.\n"
                "    Type 'string' is not assignable to type 'number'.",
                "/.src/ifaces.ts:2320:Interface 'Conflict' cannot simultaneously extend types 'A' and 'B'.\n"
                "  Named property 'k' of types 'A' and 'B' are not identical.",
                "/.src/ifaces.ts:2374:Duplicate index signature for type 'string'.",
                "/.src/ifaces.ts:2413:'number' index type 'string' is not assignable to 'string' index type 'number'.",
                "/.src/ifaces.ts:2411:Property 'badProp' of type 'boolean' is not assignable to 'string' index type "
                "'number'.",
                "/.src/ifaces.ts:2374:Duplicate index signature for type 'string'.",
                "/.src/ifaces.ts:1268:An index signature parameter type must be 'string', 'number', 'symbol', or a "
                "template literal type.",
                "/.src/ifaces.ts:2456:Type alias 'CircAlias' circularly references itself.",
                "/.src/ifaces.ts:2457:Type alias name cannot be 'number'.",
                "/.src/ifaces.ts:2322:Type 'FnOrStr' is not assignable to type 'number'.\n"
                "  Type 'string' is not assignable to type 'number'.",
                "/.src/ifaces.ts:2322:Type 'string | ((a: number) => void)' is not assignable to type 'number'.\n"
                "  Type 'string' is not assignable to type 'number'.",
            }));
}

TEST(Checker, ChecksObjectLiteralsPropertyAccessElementAccessAndLateBinding) {
  TestConfiguration cfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/objs.ts",
                               "interface Counter { count: number; label: string; }\n"
                               "const c1: Counter = { count: 1, label: \"a\", extra: 3 };\n"
                               "const c2: Counter = { count: 1, label: \"a\", coutn: 2 };\n"
                               "interface Weak { alpha?: number; beta?: string; }\n"
                               "const nonFresh = { gamma: 1 };\n"
                               "const w: Weak = nonFresh;\n"
                               "const ro: { readonly a: number } = { a: 1 };\n"
                               "ro.a = 2;\n"
                               "interface Nested { inner: { count: number }; }\n"
                               "const nested: Nested = { inner: { count: \"bad\" } };\n"
                               "const typoProp = c1.coutn;\n"
                               "const dynObj = { a: 1 };\n"
                               "declare let key: string;\n"
                               "const dynVal = dynObj[key];\n"
                               "const s: string = \"hello\";\n"
                               "const sLen: number = s.length;\n"
                               "const sLenBad: string = s.length;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/objs.ts:2353:Object literal may only specify known properties, and 'extra' does not exist in "
                "type 'Counter'.",
                "/.src/objs.ts:2561:Object literal may only specify known properties, but 'coutn' does not exist in "
                "type 'Counter'. Did you mean to write 'count'?",
                "/.src/objs.ts:2559:Type '{ gamma: number; }' has no properties in common with type 'Weak'.",
                "/.src/objs.ts:2540:Cannot assign to 'a' because it is a read-only property.",
                "/.src/objs.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/objs.ts:2551:Property 'coutn' does not exist on type 'Counter'. Did you mean 'count'?",
                "/.src/objs.ts:7053:Element implicitly has an 'any' type because expression of type 'string' can't be "
                "used to index type '{ a: number; }'.\n"
                "  No index signature with a parameter of type 'string' was found on type '{ a: number; }'.",
                "/.src/objs.ts:2322:Type 'number' is not assignable to type 'string'.",
            }));
}

TEST(Checker, ChecksCallsNewOverloadResolutionAndStructuralRelations) {
  TestConfiguration cfg = {{"strict", "true"}, {"exactoptionalpropertytypes", "true"}};
  auto result = compileFiles({{"/.src/calls.ts",
                               "declare function takeTwo(a: number, b: string): boolean;\n"
                               "takeTwo(1);\n"
                               "takeTwo(1, \"a\", 2);\n"
                               "declare let notCallable: number;\n"
                               "notCallable();\n"
                               "new notCallable();\n"
                               "declare function makeNum(): number;\n"
                               "const forgotCall: number = makeNum;\n"
                               "interface HasThis {\n"
                               "  name: string;\n"
                               "  greet(this: HasThis): void;\n"
                               "}\n"
                               "declare let ht: HasThis;\n"
                               "const detached = ht.greet;\n"
                               "detached();\n"
                               "declare function ov(a: number): number;\n"
                               "declare function ov(a: string): number;\n"
                               "const ov1: number = ov(1);\n"
                               "const ov2: number = ov(\"a\");\n"
                               "ov(true);\n"
                               "interface ExactOpt { a?: number; }\n"
                               "const exactBad: ExactOpt = { a: undefined };\n"
                               "interface NeedTwo { a: number; b: string; }\n"
                               "const missOne: NeedTwo = { a: 1 };\n"
                               "const missBoth: NeedTwo = {};\n"
                               "let cb: (x: number | string) => number = (x: number) => x;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/calls.ts:2554:Expected 2 arguments, but got 1.",
                "/.src/calls.ts:2554:Expected 2 arguments, but got 3.",
                "/.src/calls.ts:2349:This expression is not callable.\n"
                "  Type 'Number' has no call signatures.",
                "/.src/calls.ts:2351:This expression is not constructable.\n"
                "  Type 'Number' has no construct signatures.",
                "/.src/calls.ts:2322:Type '() => number' is not assignable to type 'number'.",
                "/.src/calls.ts:2684:The 'this' context of type 'void' is not assignable to method's 'this' of type "
                "'HasThis'.",
                "/.src/calls.ts:2769:No overload matches this call.\n"
                "  The last overload gave the following error.\n"
                "    Argument of type 'boolean' is not assignable to parameter of type 'string'.",
                "/.src/calls.ts:2375:Type '{ a: undefined; }' is not assignable to type 'ExactOpt' with "
                "'exactOptionalPropertyTypes: true'. Consider adding 'undefined' to the types of the target's "
                "properties.\n"
                "  Types of property 'a' are incompatible.\n"
                "    Type 'undefined' is not assignable to type 'number'.",
                "/.src/calls.ts:2741:Property 'b' is missing in type '{ a: number; }' but required in type 'NeedTwo'.",
                "/.src/calls.ts:2739:Type '{}' is missing the following properties from type 'NeedTwo': a, b",
                "/.src/calls.ts:2322:Type '(x: number) => number' is not assignable to type '(x: string | number) => "
                "number'.\n"
                "  Types of parameters 'x' and 'x' are incompatible.\n"
                "    Type 'string | number' is not assignable to type 'number'.\n"
                "      Type 'string' is not assignable to type 'number'.",
            }));
  // Check related info for did-you-mean-to-call (index 4).
  ASSERT_EQ(result->diagnostics.size(), 11U);
  ASSERT_EQ(result->diagnostics[4]->relatedInformation().size(), 1U);
  EXPECT_EQ(result->diagnostics[4]->relatedInformation()[0]->toString(), "Did you mean to call this expression?");
}

TEST(Checker, ChecksCallbackAssignedNonNullAndUnionIndexInfos) {
  TestConfiguration cfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/regress.ts",
                               "declare function initialize(callback: (cancel: () => void) => void): void;\n"
                               "function start() {\n"
                               "  let cancel;\n"
                               "  initialize(value => {\n"
                               "    cancel = value;\n"
                               "  });\n"
                               "  cancel!();\n"
                               "}\n"
                               "var x = 1;\n"
                               "var badTypeof: number = typeof x;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/regress.ts:2322:Type 'string' is not assignable to type 'number'.\n"
                "  Type 'string' is not assignable to type 'number'.",
            }));
}

TEST(Checker, ResolvesRecursiveComputedMembersDuringObjectResolution) {
  TestConfiguration cfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/rec.ts",
                               "declare const a: A;\n"
                               "declare const b: B;\n"
                               "declare const c: C;\n"
                               "declare const d: D;\n"
                               "const ok: number = a.x;\n"
                               "const bad: string = a.x;\n"
                               "interface A extends B {}\n"
                               "interface B extends C { k: \"x\"; [a.k]: number; }\n"
                               "interface C extends D { m: \"y\"; [b.m]: number; }\n"
                               "interface D extends E { n: \"z\"; [c.n]: number; }\n"
                               "interface E { p: \"w\"; [d.p]: number; }\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/rec.ts:2322:Type 'number' is not assignable to type 'string'.",
            }));
}

TEST(Checker, ChecksEnumsConstEnumsEvaluatorAndEnumRelations) {
  TestConfiguration cfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/enums.ts",
                               "enum Ops {\n"
                               "  A = 1 << 3,\n"
                               "  B = 2 ** 4,\n"
                               "  C = ~0,\n"
                               "  D = -1 >>> 30,\n"
                               "  E = A + B,\n"
                               "  F = 10 % 3,\n"
                               "}\n"
                               "const okA: 8 = Ops.A;\n"
                               "const okB: 16 = Ops.B;\n"
                               "const okC: -1 = Ops.C;\n"
                               "const okD: 3 = Ops.D;\n"
                               "const okE: 24 = Ops.E;\n"
                               "const okF: 1 = Ops.F;\n"
                               "const rev: string = Ops[0];\n"
                               "const badRev: number = Ops[0];\n"
                               "enum Str {\n"
                               "  X = \"hi\",\n"
                               "  Y = `${X}_there`,\n"
                               "}\n"
                               "const okY: \"hi_there\" = Str.Y;\n"
                               "const badY: \"other\" = Str.Y;\n"
                               "enum Merged { A }\n"
                               "enum Merged { B }\n"
                               "const enum CE {\n"
                               "  Ok = 1,\n"
                               "  Bad = Math.random(),\n"
                               "}\n"
                               "declare let k: string;\n"
                               "const ceBad = CE[k];\n"
                               "enum number { A }\n"
                               "namespace N1 { export enum Tag { A = 0, B = 1 } }\n"
                               "namespace N2 { export enum Tag { A = \"0\", B = \"1\" } }\n"
                               "declare let t1: N1.Tag;\n"
                               "declare let t2: N2.Tag;\n"
                               "t1 = t2;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/enums.ts:2322:Type 'string' is not assignable to type 'number'.",
          "/.src/enums.ts:2322:Type 'Str.Y' is not assignable to type '\"other\"'.",
          "/.src/enums.ts:2432:In an enum with multiple declarations, only one declaration can omit an initializer for "
          "its first enum element.",
          "/.src/enums.ts:2474:const enum member initializers must be constant expressions.",
          "/.src/enums.ts:2476:A const enum member can only be accessed using a string literal.",
          "/.src/enums.ts:2431:Enum name cannot be 'number'.",
          "/.src/enums.ts:2322:Type 'N2.Tag' is not assignable to type 'N1.Tag'.\n"
          "  Each declaration of 'Tag.A' differs in its value, where '0' was expected but '\"0\"' was given.",
      }));
}

TEST(Checker, ChecksModulesNamespacesAmbientModulesAndAugmentations) {
  TestConfiguration cfg = {{"strict", "true"}, {"module", "esnext"}, {"moduleresolution", "bundler"}};
  auto result = compileFiles({{"/.src/types.d.ts",
                               "declare module \"*.asset\" with { type: \"custom\" } {\n"
                               "  export const assetData: string;\n"
                               "}\n"},
                              {"/.src/mod.ts", "export const base = 1;\n"},
                              {"/.src/aug.ts",
                               "import \"./mod\";\n"
                               "declare module \"./mod\" {\n"
                               "  export const added: number;\n"
                               "}\n"
                               "declare module \"./missing\" {\n"
                               "  export const nope: number;\n"
                               "}\n"},
                              {"/.src/main.ts",
                               "import { base, added } from \"./mod\";\n"
                               "import * as asset from \"./logo.asset\" with { type: \"custom\" };\n"
                               "namespace Outer.Inner {\n"
                               "  export const val = 42;\n"
                               "}\n"
                               "namespace Outer {\n"
                               "  export const copy: number = Inner.val + base + added;\n"
                               "}\n"
                               "const okAsset: string = asset.assetData;\n"
                               "const badAsset = asset.missingProp;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/aug.ts:2664:Invalid module name in augmentation, module './missing' cannot be found.",
                "/.src/main.ts:2339:Property 'missingProp' does not exist on type 'typeof import(\"*.asset\", { with: "
                "{ type: \"custom\" } })'.",
            }));
}

TEST(Checker, ChecksImportsExportsAliasesTypeOnlyAndReadonlyNamespace) {
  TestConfiguration cfg = {{"strict", "true"}, {"module", "commonjs"}, {"esmoduleinterop", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "export let count = 1;\n"
                               "export function greet(): number { return 1; }\n"},
                              {"/.src/star.ts", "export * from \"./a\";\n"},
                              {"/.src/cjs.d.ts",
                               "declare function cjsFn(): void;\n"
                               "declare namespace cjsFn {}\n"
                               "export = cjsFn;\n"},
                              {"/.src/merge.ts",
                               "function Both(): number { return 1; }\n"
                               "export type Both = string;\n"
                               "export { Both };\n"},
                              {"/.src/main.ts",
                               "import { count, grete } from \"./a\";\n"
                               "import * as ns from \"./star\";\n"
                               "import type { greet as TypeOnlyGreet } from \"./a\";\n"
                               "import * as cjsNs from \"./cjs\";\n"
                               "import { Both } from \"./merge\";\n"
                               "ns.count = 2;\n"
                               "const callTypeOnly = TypeOnlyGreet();\n"
                               "cjsNs();\n"
                               "const okNum: number = Both();\n"
                               "const okStr: Both = \"ok\";\n"
                               "const badStr: Both = 123;\n"
                               "const okCount: number = count;\n"
                               "import CircA = CircB;\n"
                               "import CircB = CircA;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/main.ts:2724:'\"./a\"' has no exported member named 'grete'. Did you mean 'greet'?",
                "/.src/main.ts:2540:Cannot assign to 'count' because it is a read-only property.",
                "/.src/main.ts:1361:'TypeOnlyGreet' cannot be used as a value because it was imported using 'import "
                "type'.",
                "/.src/main.ts:2349:This expression is not callable.\n"
                "  Type '{ default: () => void; }' has no call signatures.",
                "/.src/main.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/main.ts:2303:Circular definition of import alias 'CircA'.",
                "/.src/main.ts:2303:Circular definition of import alias 'CircB'.",
            }));
  ASSERT_EQ(result->diagnostics.size(), 7U);
  ASSERT_EQ(result->diagnostics[0]->relatedInformation().size(), 1U);
  EXPECT_EQ(result->diagnostics[0]->relatedInformation()[0]->code(), 2728);
  ASSERT_EQ(result->diagnostics[3]->relatedInformation().size(), 1U);
  EXPECT_EQ(result->diagnostics[3]->relatedInformation()[0]->code(), 7038);
}

TEST(Checker, ChecksTypeQueriesAssertionsConstAssertionsAndSatisfies) {
  TestConfiguration cfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/queries.ts",
                               "namespace NS {\n"
                               "  export const answer = 42;\n"
                               "}\n"
                               "enum Color { Red = \"red\", Blue = \"blue\" }\n"
                               "const base = { a: 1 } as const;\n"
                               "base.a = 2;\n"
                               "const badLit: 2 = base.a;\n"
                               "declare function make(): number;\n"
                               "const badConst = make() as const;\n"
                               "type TAnswer = typeof NS.answer;\n"
                               "const ansOk: TAnswer = 42;\n"
                               "const ansBad: TAnswer = 99;\n"
                               "type TColor = typeof Color;\n"
                               "const colOk: TColor = Color;\n"
                               "type TMissing = typeof nope;\n"
                               "const okAssert = (\"x\" as string | number) as number;\n"
                               "const badAssert = \"x\" as number;\n"
                               "const angleBad = <number>\"x\";\n"
                               "const sat = { a: 1, b: \"hi\" } satisfies { a: number | string; b: string };\n"
                               "const satNum: number = sat.a;\n"
                               "const satStr: string = sat.a;\n"
                               "const satBad = { a: \"wrong\" } satisfies { a: number };\n"
                               "const satExcess = { a: 1, extra: true } satisfies { a: number };\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/queries.ts:2540:Cannot assign to 'a' because it is a read-only property.",
          "/.src/queries.ts:2322:Type '1' is not assignable to type '2'.",
          "/.src/queries.ts:1355:A 'const' assertion can only be applied to references to enum members, or string, "
          "number, boolean, array, or object literals.",
          "/.src/queries.ts:2322:Type '99' is not assignable to type '42'.",
          "/.src/queries.ts:2304:Cannot find name 'nope'.",
          "/.src/queries.ts:2352:Conversion of type 'string' to type 'number' may be a mistake because neither type "
          "sufficiently overlaps with the other. If this was intentional, convert the expression to 'unknown' first.",
          "/.src/queries.ts:2352:Conversion of type 'string' to type 'number' may be a mistake because neither type "
          "sufficiently overlaps with the other. If this was intentional, convert the expression to 'unknown' first.",
          "/.src/queries.ts:2322:Type 'number' is not assignable to type 'string'.",
          "/.src/queries.ts:2322:Type 'string' is not assignable to type 'number'.",
          "/.src/queries.ts:2353:Object literal may only specify known properties, and 'extra' does not exist in type "
          "'{ a: number; }'.",
      }));
}

// Verified against pinned tsgo (--strict --target es2015).
TEST(Checker, ChecksClassesInheritanceAccessibilityAndInitialization) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2015"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "abstract class Shape {\n"
                               "  abstract area(): number;\n"
                               "  protected name = \"shape\";\n"
                               "  private secret = 1;\n"
                               "  static count = 0;\n"
                               "}\n"
                               "class Square extends Shape {\n"
                               "  side: number;\n"
                               "  area() { return this.side * this.side; }\n"
                               "  describe() { return this.name; }\n"
                               "}\n"
                               "class Circle extends Shape {}\n"
                               "const s = new Square();\n"
                               "s.secret;\n"
                               "s.name;\n"
                               "s.count;\n"
                               "interface HasId { id: number; }\n"
                               "class Thing implements HasId { id = \"x\"; }\n"
                               "class Counter {\n"
                               "  static a = Counter.b;\n"
                               "  static b = 1;\n"
                               "}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/a.ts:2564:Property 'side' has no initializer and is not definitely assigned in the constructor.",
          "/.src/a.ts:2515:Non-abstract class 'Circle' does not implement inherited abstract member area from class "
          "'Shape'.",
          "/.src/a.ts:2341:Property 'secret' is private and only accessible within class 'Shape'.",
          "/.src/a.ts:2445:Property 'name' is protected and only accessible within class 'Shape' and its subclasses.",
          "/.src/a.ts:2576:Property 'count' does not exist on type 'Square'. Did you mean to access the static member "
          "'Square.count' instead?",
          "/.src/a.ts:2416:Property 'id' in type 'Thing' is not assignable to the same property in base type 'HasId'.\n"
          "  Type 'string' is not assignable to type 'number'.",
          "/.src/a.ts:2729:Property 'b' is used before its initialization.",
      }));
}

TEST(Checker, InstantiatesTypeAliasesDeclaredInsideMethods) {
  // A type alias declared in a method is not top-level, so it is instantiated with the method's this type.
  TestConfiguration cfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "class Base { make() { type R = typeof this | null; return null as R; } }\n"
                               "class Derived extends Base { foo = 1; }\n"
                               "new Derived().make()!.foo;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), std::vector<std::string>{});
}

TEST(Checker, ChecksConstructorsSuperAndAccessors) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "class Base {\n"
                               "  protected constructor(public x: number) {}\n"
                               "  greet(): string { return \"hi\"; }\n"
                               "  static make(): Base { return new Base(1); }\n"
                               "}\n"
                               "class Derived extends Base {\n"
                               "  y = 1;\n"
                               "  constructor() {\n"
                               "    this.y = 2;\n"
                               "    super(1);\n"
                               "  }\n"
                               "  greet(): string { return super.greet() + super.missing; }\n"
                               "}\n"
                               "class NoSuper extends Base {\n"
                               "  constructor() {}\n"
                               "}\n"
                               "class Plain {\n"
                               "  constructor() { super(); }\n"
                               "  get value(): number { return 1; }\n"
                               "  set value(v: number) {}\n"
                               "  get noReturn(): string { }\n"
                               "  private get a() { return 1; }\n"
                               "  set a(v) {}\n"
                               "  static {\n"
                               "    const n = 1;\n"
                               "  }\n"
                               "}\n"
                               "const b = new Base(1);\n"
                               "const p = new Plain();\n"
                               "const s: string = p.value;\n"
                               "p.value = \"x\";\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/a.ts:17009:'super' must be called before accessing 'this' in the constructor of a derived class.",
          "/.src/a.ts:2339:Property 'missing' does not exist on type 'Base'.",
          "/.src/a.ts:2377:Constructors for derived classes must contain a 'super' call.",
          "/.src/a.ts:2335:'super' can only be referenced in a derived class.",
          "/.src/a.ts:2378:A 'get' accessor must return a value.",
          "/.src/a.ts:2355:A function whose declared type is neither 'undefined', 'void', nor 'any' must return a "
          "value.",
          "/.src/a.ts:2808:A get accessor must be at least as accessible as the setter",
          "/.src/a.ts:2808:A get accessor must be at least as accessible as the setter",
          "/.src/a.ts:2674:Constructor of class 'Base' is protected and only accessible within the class declaration.",
          "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
      }));
}

TEST(Checker, ChecksThisInUnreachableConstructorParameterInitializer) {
  // `this` in the unreachable right operand of a constructor parameter initializer is post-super for the
  // before-super check, as in tsgo, which reports nothing here.
  TestConfiguration cfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "class A {}\n"
                               "class B extends A { constructor(x = false && this) { super(); } }\n"
                               "new B(false);\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), std::vector<std::string>{});
}

TEST(Checker, ChecksGenericDeclarationsReferencesAndRelations) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "interface Box<T> { value: T; }\n"
                               "interface Pair<A, B = string> { first: A; second: B; }\n"
                               "type Maybe<T> = T | undefined;\n"
                               "class Container<T extends { id: number }> {\n"
                               "  constructor(public item: T) {}\n"
                               "  get(): this { return this; }\n"
                               "}\n"
                               "declare let nums: Box<number>;\n"
                               "declare let strs: Box<string>;\n"
                               "nums = strs;\n"
                               "let p: Pair<number> = { first: 1, second: 2 };\n"
                               "let m: Maybe<string> = 5;\n"
                               "declare let arr: readonly number[];\n"
                               "let mutable: number[] = arr;\n"
                               "let bad: Box = nums;\n"
                               "let c = new Container<{ id: string }>({ id: \"x\" });\n"
                               "declare function first<T>(xs: T[]): T;\n"
                               "declare let xs: number[];\n"
                               "let n: string = first<number>(xs);\n"
                               "function f<T, U extends T>(t: T, u: U) { t = u; u = t; }\n"
                               "let g = (x: Array<number>, y?: 'a' | \"b\") => 1;\n"
                               "let h: number = g;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'Box<string>' is not assignable to type 'Box<number>'.\n"
                "  Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type '5' is not assignable to type 'Maybe<string>'.",
                "/.src/a.ts:4104:The type 'readonly number[]' is 'readonly' and cannot be assigned to the mutable type "
                "'number[]'.",
                "/.src/a.ts:2314:Generic type 'Box<T>' requires 1 type argument(s).",
                "/.src/a.ts:2344:Type '{ id: string; }' does not satisfy the constraint '{ id: number; }'.\n"
                "  Types of property 'id' are incompatible.\n"
                "    Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'T' is not assignable to type 'U'.\n"
                "  'U' could be instantiated with an arbitrary type which could be unrelated to 'T'.",
                "/.src/a.ts:2322:Type '(x: Array<number>, y?: 'a' | \"b\") => number' is not assignable to type "
                "'number'.",
            }));
}

TEST(Checker, RelatesGenericObjectAliasesByVariance) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2015"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "type Box<T> = { value: T };\n"
                               "declare let a: Box<string>;\n"
                               "let b: Box<string | number> = a;\n"
                               "let c: Box<number> = a;\n"
                               "type Opt<T, U = string> = { t: T; u: U };\n"
                               "declare let o: Opt<number>;\n"
                               "let o2: Opt<number, string | boolean> = o;\n"
                               "let o3: Opt<number, number> = o;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'Box<string>' is not assignable to type 'Box<number>'.\n"
                "  Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'Opt<number, string>' is not assignable to type 'Opt<number, number>'.\n"
                "  Type 'string' is not assignable to type 'number'.",
            }));
}

TEST(Checker, InfersTypeArgumentsInCalls) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare function id<T>(x: T): T;\n"
                               "declare function map<T, U>(xs: T[], f: (x: T) => U): U[];\n"
                               "declare function same<T>(a: T, b: T): T;\n"
                               "declare function keyed<T extends { id: number }>(x: T): T;\n"
                               "let s: string = id(42);\n"
                               "declare let strs: string[];\n"
                               "declare let nums: number[];\n"
                               "let lens: string[] = map(strs, x => x.length);\n"
                               "let bad = same(1, \"x\");\n"
                               "let k = keyed({ id: \"no\" });\n"
                               "declare class Base {\n"
                               "  check<TProp extends this>(prop: TProp): boolean;\n"
                               "}\n"
                               "class Test extends Base {\n"
                               "  m() {\n"
                               "    this.check(this);\n"
                               "  }\n"
                               "}\n"
                               "let n: number = map(nums, x => x.toFixed()).length;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'number[]' is not assignable to type 'string[]'.\n"
                "  Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2345:Argument of type '\"x\"' is not assignable to parameter of type '1'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
            }));
}

TEST(Checker, InfersFromConstTypeParametersAndObjectLiteralElements) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result =
      compileFiles({{"/.src/a.ts",
                     "declare function id<const T>(x: T): T;\n"
                     "const v = id({ tag: \"ok\" });\n"
                     "const t: \"ok\" = v.tag;\n"
                     "v.tag = \"bad\";\n"
                     "declare function f<T>(o: { produce: (n: number) => T; consume: (x: T) => void }): void;\n"
                     "f({ produce: n => 0, consume: x => { const y: number = x; } });\n"
                     "f({ produce: n => \"s\", consume: x => x.toUpperCase() });\n"
                     "declare function box<T>(v: { x: T }): { x: T };\n"
                     "const r: { x: \"ok\" } = box({ x: \"ok\" });\n"}},
                   {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2540:Cannot assign to 'tag' because it is a read-only property.",
            }));
}

TEST(Checker, ChecksTupleTypesAndArrayLiterals) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "type P = [string, number];\n"
                               "declare let p: P;\n"
                               "let q: [number, string] = p;\n"
                               "let s: [string] = p;\n"
                               "let v: [x: string, ...rest: boolean[]] = p;\n"
                               "let z: [string, number?, ...boolean[]] = 1;\n"
                               "let a = [1, \"x\"];\n"
                               "let b: number = a;\n"
                               "let e = [[1], [2, 3]];\n"
                               "let f: string = e;\n"
                               "let g: [number, string] = [1, 2];\n"
                               "let h: readonly [number, ...string[]] = [1, \"a\", 3];\n"
                               "let i = [1, 2] as const;\n"
                               "let j: number = i;\n"
                               "let k: [] = [1];\n"
                               "declare function first<T>(t: [T, ...unknown[]]): T;\n"
                               "let l: string = first([1, \"a\"]);\n"
                               "let fn: (...args: [x: number]) => void = (a: string) => {};\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/a.ts:2322:Type 'P' is not assignable to type '[number, string]'.\n"
          "  Type at position 0 in source is not compatible with type at position 0 in target.\n"
          "    Type 'string' is not assignable to type 'number'.",
          "/.src/a.ts:2322:Type 'P' is not assignable to type '[string]'.\n"
          "  Source has 2 element(s) but target allows only 1.",
          "/.src/a.ts:2322:Type 'P' is not assignable to type '[x: string, ...rest: boolean[]]'.\n"
          "  Type at position 1 in source is not compatible with type at position 1 in target.\n"
          "    Type 'number' is not assignable to type 'boolean'.",
          "/.src/a.ts:2322:Type 'number' is not assignable to type '[string, (number | undefined)?, ...boolean[]]'.",
          "/.src/a.ts:2322:Type '(string | number)[]' is not assignable to type 'number'.",
          "/.src/a.ts:2322:Type 'number[][]' is not assignable to type 'string'.",
          "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2322:Type '[number, string, number]' is not assignable to type 'readonly [number, "
          "...string[]]'.\n"
          "  Type at positions 1 through 2 in source is not compatible with type at position 1 in target.\n"
          "    Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2322:Type 'readonly [1, 2]' is not assignable to type 'number'.",
          "/.src/a.ts:2322:Type '[number]' is not assignable to type '[]'.\n"
          "  Source has 1 element(s) but target allows only 0.",
          "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2322:Type '(a: string) => void' is not assignable to type '(x: number) => void'.\n"
          "  Types of parameters 'a' and 'x' are incompatible.\n"
          "    Type 'number' is not assignable to type 'string'.",
      }));
}

TEST(Checker, ChecksComputedNamesAccessorsAndSpreadsInObjectLiterals) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "const o = {\n"
                               "  get a(): number { return 1; },\n"
                               "  set a(v: number) {},\n"
                               "  get b() { return \"x\"; },\n"
                               "};\n"
                               "let n: string = o.a;\n"
                               "o.b = \"y\";\n"
                               "const s = Symbol();\n"
                               "const p = { [s]: 1, [\"lit\"]: true };\n"
                               "let q: string = p[s];\n"
                               "declare const key: string;\n"
                               "const dyn = { [key]: 1, x: \"a\" };\n"
                               "let t: boolean = dyn.foo;\n"
                               "var unassigned: { a: number };\n"
                               "const copied = { ...unassigned };\n"
                               "const base = { x: 1, y: \"s\" };\n"
                               "const over = { x: \"over\", ...base };\n"
                               "const bad = { ...1 };\n"
                               "interface I { [key]: number; }\n"
                               "type K = \"x\" | \"y\";\n"
                               "type T = { [K]: number };\n"
                               "class C {\n"
                               "  [s](x: string): string;\n"
                               "  static [s](x: number): number;\n"
                               "  [s](x: any) { return x; }\n"
                               "}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2540:Cannot assign to 'b' because it is a read-only property.",
          "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2322:Type 'string | number' is not assignable to type 'boolean'.\n"
          "  Type 'string' is not assignable to type 'boolean'.",
          "/.src/a.ts:2454:Variable 'unassigned' is used before being assigned.",
          "/.src/a.ts:2783:'x' is specified more than once, so this usage will be overwritten.",
          "/.src/a.ts:2698:Spread types may only be created from object types.",
          "/.src/a.ts:2690:'K' only refers to a type, but is being used as a value here. Did you mean to use 'P in K'?",
          "/.src/a.ts:2388:Function overload must not be static.",
          "/.src/a.ts:2387:Function overload must be static.",
      }));
}

TEST(Checker, ResolvesIterationTypesForSpreads) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare const nums: number[];\n"
                               "declare const set: Set<string>;\n"
                               "const spread = [...set, 1];\n"
                               "let bad: string = spread;\n"
                               "const fns: ((n: number) => number)[] = [...[(n: number) => n], n => n.toFixed()];\n"
                               "declare function iter(): Iterable<boolean>;\n"
                               "const arr = [...iter()];\n"
                               "let wrong: number[] = arr;\n"
                               "const notIterable = [...(5 as number)];\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type '(string | number)[]' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'boolean[]' is not assignable to type 'number[]'.\n"
                "  Type 'boolean' is not assignable to type 'number'.",
                "/.src/a.ts:2488:Type 'number' must have a '[Symbol.iterator]()' method that returns an iterator.",
            }));
}

TEST(Checker, ChecksIntersectionTypesAndUnionProperties) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "interface A { a: number; shared: string }\n"
                               "interface B { b: string; shared: string }\n"
                               "declare const ab: A & B;\n"
                               "let n: string = ab.a;\n"
                               "let s: number = ab.shared;\n"
                               "const missing: A & B = { a: 1, shared: \"x\" };\n"
                               "type Never = { kind: \"a\" } & { kind: \"b\" };\n"
                               "declare const nv: Never;\n"
                               "let k: string = nv;\n"
                               "declare const u: A | B;\n"
                               "let sh: number = u.shared;\n"
                               "let noA = u.a;\n"
                               "type StrNum = string & number;\n"
                               "declare const sn: StrNum;\n"
                               "let q: boolean = sn;\n"
                               "declare function merge<T, U>(t: T, u: U): T & U;\n"
                               "let m: number = merge({ x: 1 }, { y: \"s\" }).y;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type '{ a: number; shared: string; }' is not assignable to type 'A & B'.\n"
                "  Property 'b' is missing in type '{ a: number; shared: string; }' but required in type 'B'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2339:Property 'a' does not exist on type 'A | B'.\n"
                "  Property 'a' does not exist on type 'B'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
            }));
}

TEST(Checker, IntersectionPropertyLookupSkipsPrototypeAugmentation) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare const x: { a: number } & { toString: number };\n"
                               "x.toString();\n"
                               "declare const y: { toString: number } & { tag: string };\n"
                               "y.toString();\n"
                               "const n: string = x.toString;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2349:This expression is not callable.\n"
                "  Type 'Number' has no call signatures.",
                "/.src/a.ts:2349:This expression is not callable.\n"
                "  Type 'Number' has no call signatures.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
            }));
}

TEST(Checker, NarrowsByConditionsAndTypePredicates) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "type Shape = { kind: \"circle\"; r: number } | { kind: \"square\"; s: number };\n"
                               "function area(s: Shape) {\n"
                               "    if (s.kind === \"circle\") {\n"
                               "        const r: string = s.r;\n"
                               "    } else {\n"
                               "        const n: string = s.s;\n"
                               "    }\n"
                               "}\n"
                               "function f1(x: string | number | undefined) {\n"
                               "    if (typeof x === \"string\") {\n"
                               "        const a: number = x;\n"
                               "    } else if (x !== undefined) {\n"
                               "        const b: string = x;\n"
                               "    }\n"
                               "    if (x) {\n"
                               "        const c: boolean = x;\n"
                               "    }\n"
                               "}\n"
                               "function isString(x: unknown) {\n"
                               "    return typeof x === \"string\";\n"
                               "}\n"
                               "function f3(u: unknown) {\n"
                               "    if (isString(u)) {\n"
                               "        const n: number = u;\n"
                               "    }\n"
                               "}\n"
                               "function f4(v: string | string[], p: string | null) {\n"
                               "    if (Array.isArray(v)) {\n"
                               "        const n: number = v;\n"
                               "    }\n"
                               "    if (p !== null) {\n"
                               "        const g = () => { const q: number = p; };\n"
                               "    }\n"
                               "}\n"
                               "class C {\n"
                               "    private _x: number | string = 0;\n"
                               "    get x(): number { return 0; }\n"
                               "    set x(v: number | string) { this._x = v; }\n"
                               "    m() { this.x += \"1\"; }\n"
                               "}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'string | number' is not assignable to type 'boolean'.\n"
                "  Type 'string' is not assignable to type 'boolean'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'string[]' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
            }));
}

TEST(Checker, NarrowsThroughSwitchesLoopsAndEvolvingArrays) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "type Shape = { kind: \"circle\"; r: number } | { kind: \"square\"; s: number } | { "
                               "kind: \"tri\"; b: number };\n"
                               "function area(s: Shape) {\n"
                               "    switch (s.kind) {\n"
                               "        case \"circle\":\n"
                               "            const a: string = s.r;\n"
                               "            break;\n"
                               "        case \"square\":\n"
                               "        case \"tri\":\n"
                               "            const b: boolean = s;\n"
                               "            break;\n"
                               "    }\n"
                               "}\n"
                               "function kinds(x: string | number | boolean) {\n"
                               "    switch (typeof x) {\n"
                               "        case \"string\":\n"
                               "            const a: number = x;\n"
                               "            break;\n"
                               "        default:\n"
                               "            const b: string = x;\n"
                               "    }\n"
                               "}\n"
                               "function exhaustive(k: \"a\" | \"b\"): number {\n"
                               "    switch (k) {\n"
                               "        case \"a\": return 1;\n"
                               "        case \"b\": return 2;\n"
                               "    }\n"
                               "}\n"
                               "function loop(xs: string[]) {\n"
                               "    let cur: string | undefined = undefined;\n"
                               "    for (const x of xs) {\n"
                               "        if (cur === undefined) {\n"
                               "            cur = x;\n"
                               "        }\n"
                               "        const n: number = cur;\n"
                               "    }\n"
                               "    let i: number | string = 0;\n"
                               "    while (typeof i === \"number\") {\n"
                               "        i = i > 3 ? \"done\" : i + 1;\n"
                               "    }\n"
                               "    const s: boolean = i;\n"
                               "}\n"
                               "function evolve() {\n"
                               "    const arr = [];\n"
                               "    arr.push(1);\n"
                               "    arr.push(\"a\");\n"
                               "    const t: boolean = arr;\n"
                               "}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type '{ kind: \"square\"; s: number; } | { kind: \"tri\"; b: number; }' is not "
                "assignable to type 'boolean'.\n"
                "  Type '{ kind: \"square\"; s: number; }' is not assignable to type 'boolean'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number | boolean' is not assignable to type 'string'.\n"
                "  Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'boolean'.",
                "/.src/a.ts:2322:Type '(string | number)[]' is not assignable to type 'boolean'.",
            }));
}

TEST(Checker, ChecksClassExpressionsDeleteInstanceofInAndTypePredicates) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "interface Foo { method(arg: number): void; }\n"
                               "function getFoo(): Foo {\n"
                               "    return class {\n"
                               "        static method = (arg) => { const s: string = arg; };\n"
                               "    };\n"
                               "}\n"
                               "const C = class { x = 1; };\n"
                               "const c: string = new C();\n"
                               "declare let o: { a?: number; readonly b: number; c: number };\n"
                               "delete o.a;\n"
                               "delete o.b;\n"
                               "delete o.c;\n"
                               "declare let u: unknown;\n"
                               "if (u instanceof Error) {}\n"
                               "if (1 instanceof Error) {}\n"
                               "if (\"a\" in 5) {}\n"
                               "function isNum(x: unknown, ...rest: unknown[]): rest is number[] { return true; }\n"
                               "function isStr(x: number): x is string { return true; }\n"
                               "function bad(x: unknown): y is string { return true; }\n"
                               "declare const A: { [Symbol.hasInstance](value: string): boolean };\n"
                               "declare const B: { [Symbol.hasInstance](value: unknown): number };\n"
                               "declare const P: { [Symbol.hasInstance](value: unknown): value is Date };\n"
                               "declare const v: object;\n"
                               "if (v instanceof A) {}\n"
                               "if (v instanceof B) {}\n"
                               "if (v instanceof P) { const n: number = v; }\n"
                               "declare const D: {};\n"
                               "if (v instanceof D) {}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'C' is not assignable to type 'string'.",
                "/.src/a.ts:2704:The operand of a 'delete' operator cannot be a read-only property.",
                "/.src/a.ts:2790:The operand of a 'delete' operator must be optional.",
                "/.src/a.ts:2358:The left-hand side of an 'instanceof' expression must be of type 'any', an object "
                "type or a type parameter.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'object'.",
                "/.src/a.ts:1229:A type predicate cannot reference a rest parameter.",
                "/.src/a.ts:2677:A type predicate's type must be assignable to its parameter's type.\n"
                "  Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:1225:Cannot find parameter 'y'.",
                "/.src/a.ts:2860:The left-hand side of an 'instanceof' expression must be assignable to the first "
                "argument of the right-hand side's '[Symbol.hasInstance]' method.\n"
                "  Argument of type 'object' is not assignable to parameter of type 'string'.",
                "/.src/a.ts:2861:An object's '[Symbol.hasInstance]' method must return a boolean value for it to be "
                "used on the right-hand side of an 'instanceof' expression.",
                "/.src/a.ts:2322:Type 'Date' is not assignable to type 'number'.",
                "/.src/a.ts:2359:The right-hand side of an 'instanceof' expression must be either of type 'any', a "
                "class, function, or other type assignable to the 'Function' interface type, or an object type with a "
                "'Symbol.hasInstance' method.",
            }));
}

TEST(Checker, ChecksBindingPatternsAndDestructuringAssignments) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "type Action = { kind: \"A\"; payload: number } | { kind: \"B\"; payload: string };\n"
                               "function f({ kind, payload }: Action) {\n"
                               "    if (kind === \"A\") {\n"
                               "        const s: string = payload;\n"
                               "    }\n"
                               "}\n"
                               "const { a, b = 1, ...rest } = { a: \"x\", c: true };\n"
                               "const n: number = a;\n"
                               "const r: string = rest;\n"
                               "const [x, , z = \"q\", ...more] = [1, 2, 3, 4];\n"
                               "const t: string = x;\n"
                               "let p: number, q: string;\n"
                               "[p, q] = [1, 2];\n"
                               "({ p, q } = { p: 1, q: \"s\" });\n"
                               "function g([first, second]: [number, string]) { const w: boolean = second; }\n"
                               "const { missing } = { a: 1 };\n"
                               "function h({ y }) { return y; }\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type '{ c: boolean; }' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'boolean'.",
                "/.src/a.ts:2339:Property 'missing' does not exist on type '{ a: number; }'.",
                "/.src/a.ts:2353:Object literal may only specify known properties, and 'a' does not exist in type '{ "
                "missing: any; }'.",
                "/.src/a.ts:7031:Binding element 'y' implicitly has an 'any' type.",
            }));
}

TEST(Checker, ChecksKeyofIndexedAccessTypesAndForIn) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "interface P { name: string; age: number }\n"
                               "type K = keyof P;\n"
                               "const k: K = \"nme\";\n"
                               "type N = P[\"age\"];\n"
                               "const n: N = \"x\";\n"
                               "function get<T, Key extends keyof T>(o: T, key: Key): T[Key] { return o[key]; }\n"
                               "const a: string = get({ x: 1 }, \"x\");\n"
                               "function bad<T>(o: T, key: string) { return o[key]; }\n"
                               "type Bad = P[\"zzz\"];\n"
                               "for (const prop in { a: 1 }) { const z: number = prop; }\n"
                               "const arr = [1, 2];\n"
                               "for (const i in arr) { const v: string = arr[i]; }\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2820:Type '\"nme\"' is not assignable to type 'keyof P'. Did you mean '\"name\"'?",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:7053:Element implicitly has an 'any' type because expression of type 'string' can't be "
                "used to index type 'unknown'.\n"
                "  No index signature with a parameter of type 'string' was found on type 'unknown'.",
                "/.src/a.ts:2339:Property 'zzz' does not exist on type 'P'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
            }));
}

TEST(Checker, ChecksLegacyDecorators) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"experimentaldecorators", "true"}};
  auto result = compileFiles(
      {{"/.src/a.ts",
        "declare function ClassDec(target: abstract new (...args: any[]) => unknown): void;\n"
        "declare function PropDec(target: object, key: string | symbol): void;\n"
        "declare function NumDec(target: number, key: string): void;\n"
        "declare function ParamDec(target: object, key: string | symbol | undefined, index: number): void;\n"
        "declare function NoArgs(): void;\n"
        "declare function Returns(target: unknown): number;\n"
        "declare const notCallable: number[];\n"
        "@ClassDec\n"
        "class A {\n"
        "  @PropDec p = 1;\n"
        "  @NumDec m() {}\n"
        "  constructor(@ParamDec x: number) {}\n"
        "  @NoArgs q = 2;\n"
        "}\n"
        "@Returns\n"
        "class B {}\n"
        "class C {\n"
        "  @PropDec get a() { return 1; }\n"
        "  @PropDec set a(v) {}\n"
        "  @(PropDec) d: number = 1;\n"
        "  @(notCallable) e = 1;\n"
        "}\n"
        "@ClassDec export @ClassDec class D {}\n"
        "function f(@ParamDec x: number) {}\n"}},
      {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:1241:Unable to resolve signature of method decorator when called as an expression.\n"
                "  Argument of type 'A' is not assignable to parameter of type 'number'.",
                "/.src/a.ts:1329:'NoArgs' accepts too few arguments to be used as a decorator here. Did you mean to "
                "call it first and write '@NoArgs()'?",
                "/.src/a.ts:1270:Decorator function return type 'number' is not assignable to type 'void | typeof B'.",
                "/.src/a.ts:1207:Decorators cannot be applied to multiple get/set accessors of the same name.",
                "/.src/a.ts:1240:Unable to resolve signature of property decorator when called as an expression.\n"
                "  This expression is not callable.\n"
                "    Type 'number[]' has no call signatures.",
                "/.src/a.ts:8038:Decorators may not appear after 'export' or 'export default' if they also appear "
                "before 'export'.",
                "/.src/a.ts:1206:Decorators are not valid here.",
            }));
}

TEST(Checker, ChecksConditionalTypes) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result =
      compileFiles({{"/.src/a.ts",
                     "type IsStr<T> = T extends string ? \"yes\" : \"no\";\n"
                     "const a: IsStr<string> = \"no\";\n"
                     "const b: IsStr<number | string> = \"maybe\";\n"
                     "type El<T> = T extends readonly (infer U)[] ? U : never;\n"
                     "const c: El<number[]> = \"x\";\n"
                     "type NN<T> = T extends null | undefined ? never : T;\n"
                     "const d: NN<string | null> = null;\n"
                     "type Ret<T> = T extends (...args: any[]) => infer R ? R : any;\n"
                     "const e: Ret<() => number> = \"s\";\n"
                     "function f<T>(x: T extends string ? number : boolean, y: T extends (infer V)[] ? V : never) {\n"
                     "  const s1: string = x;\n"
                     "  const s2: [] = y;\n"
                     "}\n"
                     "type Box<T> = { value: T };\n"
                     "type Unbox<T> = T extends Box<infer U extends string> ? U : 0;\n"
                     "const g: Unbox<Box<\"a\">> = \"b\";\n"
                     "const h: Unbox<Box<1>> = 1;\n"
                     "type Bad = infer Q;\n"
                     "declare function pick<T>(x: T): T extends number ? \"n\" : \"o\";\n"
                     "const i: \"o\" = pick(1);\n"
                     "declare function wrap<T, U>(cb: (x: T) => U): (x: T) => U;\n"
                     "declare function combine<A, B, C>(f: (x: A) => B, g: (x: B) => C): (x: A) => C;\n"
                     "declare function identity<T>(x: T): T;\n"
                     "const lengths = [\"a\", \"b\"].map(combine(identity, wrap(s => s.length)));\n"
                     "const lens: string[] = lengths;\n"}},
                   {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/a.ts:2322:Type '\"no\"' is not assignable to type '\"yes\"'.",
          "/.src/a.ts:2322:Type '\"maybe\"' is not assignable to type '\"no\" | \"yes\"'.",
          "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
          "/.src/a.ts:2322:Type 'null' is not assignable to type 'string'.",
          "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
          "/.src/a.ts:2322:Type 'number | boolean' is not assignable to type 'string'.\n"
          "  Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2322:Type 'T extends (infer V)[] ? V : never' is not assignable to type '[]'.\n"
          "  Type 'T extends (infer V)[] ? V : never' is not assignable to type '[]'.\n"
          "    Type 'unknown' is not assignable to type '[]'.",
          "/.src/a.ts:2322:Type '\"b\"' is not assignable to type '\"a\"'.",
          "/.src/a.ts:2322:Type '1' is not assignable to type '0'.",
          "/.src/a.ts:1338:'infer' declarations are only permitted in the 'extends' clause of a conditional type.",
          "/.src/a.ts:2322:Type '\"n\"' is not assignable to type '\"o\"'.",
          "/.src/a.ts:2322:Type 'number[]' is not assignable to type 'string[]'.\n"
          "  Type 'number' is not assignable to type 'string'.",
      }));
}

TEST(Checker, KeepsDeclaredAndInheritedMembersInOrderAcrossInstantiations) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts", R"(
interface Left<T> {
  first: T;
  common: boolean;
  next(): this;
}
interface Right<T> {
  common: boolean;
  last: T;
}
interface One<T> extends Left<T> {
  middle: T[];
}
interface Both<X, Y> extends One<X>, Right<Y> {
  first: X;
  own: Y;
}
declare const a: Both<string, number>;
declare const b: Both<number, string>;
const own: number = a.next().own;
const inherited: string = b.next().last;
const middle: number = b.middle[0];
const copy: Both<string, number> = { ...a };
const shared: boolean = copy.common;
const wrongFirst: number = a.first;
const wrongMiddle: string = b.next().middle[0];
const wrongLast: string = copy.last;
const missing: Pick<Both<number, string>, "common" | "own"> = { common: true };
)"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
          "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
          R"(/.src/a.ts:2741:Property 'own' is missing in type '{ common: true; }' but required in type 'Pick<Both<number, string>, "common" | "own">'.)",
      }));
}

TEST(Checker, KeepsTypeArgumentsForLazyMembersAcrossInstantiations) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts", R"(
interface Pair<K, V> {
  key: K;
  value: V;
  next(): this;
}
interface Entry<K, V> extends Pair<K, V> { extra: V }
type Choose<K, V> = K extends string
  ? { get(): Entry<K, V>; swap(): Pair<V, K> }
  : never;
declare const left: Choose<"left", number>;
declare const right: Choose<"right", boolean>;
const a = left.get();
const b = right.get();
const key: "right" = b.next().key;
const value: number = a.next().extra;
const wrong: boolean = a.next().value;
const swapped: number = right.swap().key;
type Many<T> = [T, T, T, T, T, T, T, T, T, Pair<T, string>];
declare const wide: Many<number>;
const tail: string = wide[9].key;
)"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'boolean'.",
                "/.src/a.ts:2322:Type 'boolean' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
            }));
}

TEST(Checker, KeepsInferredTypesDistinctAcrossDistributedConditionals) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts", R"(
interface EventBox<Tag, Payload> { tag: Tag; data: Payload }
type Inbox = EventBox<"open", number> | EventBox<"close", string> | EventBox<"ready", boolean>;
type Details<T> = T extends EventBox<infer K extends string, infer V>
  ? { kind: K; read: () => V; later: { [P in K]: V } }
  : never;
declare const events: Details<Inbox>;
if (events.kind === "open") {
  const a: number = events.read();
  const b: string = events.later.open;
}
if (events.kind === "close") {
  const c: string = events.read();
  const d: number = events.later.close;
}
type Route<T> = T extends EventBox<infer K, infer V>
  ? V extends string ? [K, V] : () => K
  : never;
const ok: Route<Inbox> = ["close", "done"];
const bad: Route<Inbox> = ["open", "done"];
type Hidden<X> = string;
type Erased<T> = T extends Hidden<infer U> ? U : T;
const erased: never = null as Erased<"x" | "y" | 7>;
)"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type '\"open\"' is not assignable to type '\"close\"'.",
                "/.src/a.ts:2322:Type 'unknown' is not assignable to type 'never'.",
            }));
}

TEST(Checker, InfersDiscriminantsAcrossRepeatedConditionalUnions) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts", R"(
interface Start { kind: "start"; data: number }
interface Stop { kind: "stop"; data: string }
interface Packet<T> { kind: "packet"; data: T }
type Message = Start | Stop | Packet<boolean> | ({ kind: "end" } & { data: null });
declare function read<K extends Message["kind"]>(kind: K): Extract<Message, { kind: K }>;
const first: Message = read("start");
const second: Message = read("stop");
const messages: Message[] = [read("packet"), read("end"), read("start"), read("stop")];
const data: number = first.data;
const bad: number = second.data;
const packet: Packet<boolean> = read("packet");
const wrong: Stop = read("end");

type PickOne<T, K, V> = T extends { kind: K } ? T & { data: V } : never;
declare function listen<K, V>(f: (m: PickOne<Message, K, V>) => void): [K, V];
declare const handle: (m: Start | Stop) => void;
const both = listen(handle);
const badKind: never = both[0];
const badData: never = both[1];
)"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type '{ kind: \"end\"; } & { data: null; }' is not assignable to type 'Stop'.\n"
                "  Types of property 'kind' are incompatible.\n"
                "    Type '\"end\"' is not assignable to type '\"stop\"'.",
                "/.src/a.ts:2322:Type '\"start\"' is not assignable to type 'never'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'never'.",
            }));
}

TEST(Checker, ChecksMappedTypes) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "type Box<T> = { [K in keyof T]: { value: T[K] } };\n"
                               "type Opt<T> = { [K in keyof T]?: T[K] };\n"
                               "type Ro<T> = { readonly [K in keyof T]: T[K] };\n"
                               "interface Point { x: number; y: number }\n"
                               "const p: Opt<Point> = { x: 1, z: 2 };\n"
                               "const r: Ro<Point> = { x: 1, y: 2 };\n"
                               "r.x = 3;\n"
                               "const b: Box<Point> = { x: { value: \"a\" }, y: { value: 1 } };\n"
                               "type Keys = keyof Box<Point>;\n"
                               "const k: Keys = \"z\";\n"
                               "function unbox<T>(b: Box<T>): T { return null!; }\n"
                               "const u = unbox({ a: { value: 1 }, b: { value: \"s\" } });\n"
                               "const un: number = u;\n"
                               "type Tup = Box<[string, number]>;\n"
                               "const t: Tup = [{ value: 1 }, { value: 2 }];\n"
                               "function g<T, K extends keyof T>(o: T, m: { [P in K]: T[P] }) {\n"
                               "  const x: Opt<T> = {};\n"
                               "  const y: T = m;\n"
                               "}\n"
                               "type Bad = { [K in boolean]: K };\n"
                               "type NoTemplate<K extends string> = { [P in K] };\n"
                               "declare const ro: Ro<Record<string, number>>;\n"
                               "ro[\"a\"] = 1;\n"
                               "declare function unwrap<T>(x: { [P in keyof T]: { value: T[P] } }): T;\n"
                               "const unwrapped = unwrap([{ value: 1 }, { value: \"s\" }]);\n"
                               "const u0: string = unwrapped[0];\n"
                               "const u1: number = unwrapped[1];\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2353:Object literal may only specify known properties, and 'z' does not exist in type "
                "'Opt<Point>'.",
                "/.src/a.ts:2540:Cannot assign to 'x' because it is a read-only property.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type '\"z\"' is not assignable to type 'keyof Point'.",
                "/.src/a.ts:2322:Type '{ a: number; b: string; }' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type '{ [P in K]: T[P]; }' is not assignable to type 'T'.\n"
                "  'T' could be instantiated with an arbitrary type which could be unrelated to '{ [P in K]: T[P]; }'.",
                "/.src/a.ts:2322:Type 'boolean' is not assignable to type 'string | number | symbol'.",
                "/.src/a.ts:7039:Mapped object type implicitly has an 'any' template type.",
                "/.src/a.ts:2542:Index signature in type 'Ro<Record<string, number>>' only permits reading.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
            }));
}

TEST(Checker, RemappingNeverCanStillMakeAnIndexSignature) {
  TestConfiguration cfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "type Values<T> = { [K in T as string]: K }[string];\n"
                               "declare const item: Values<never>;\n"
                               "const empty: never = item;\n"
                               "const bad: Values<never> = 1;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{"/.src/a.ts:2322:Type '1' is not assignable to type 'never'."}));
}

TEST(Checker, ArrayMapperKeepsTheFirstMatchAcrossGapsInTypeIds) {
  core::Arena arena;
  std::array<Type, 70> parameters;
  std::array<Type*, 70> sources;
  std::array<Type*, 70> targets;
  for (size_t i = 0; i < sources.size(); ++i) {
    parameters[i].id = static_cast<TypeId>(100 + i);
    sources[i] = &parameters[i];
    targets[i] = &parameters[sources.size() - i - 1];
  }
  // A block change ends the run of consecutive ids. The parameter with id 168
  // now appears twice, and looking up id 168 by offset alone would find it last.
  parameters[64].id = 5000;
  sources[65] = sources[68];
  auto* mapper = static_cast<ArrayTypeMapper*>(newArrayTypeMapper(arena, sources, targets));
  EXPECT_EQ(mapper->map(sources[63]), targets[63]);
  EXPECT_EQ(mapper->map(sources[64]), targets[64]);
  EXPECT_EQ(mapper->map(sources[68]), targets[65]);
  EXPECT_EQ(mapper->map(&parameters[65]), &parameters[65]);
}

TEST(Checker, ChecksNoInferTypes) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare function f<T>(a: T, b: NoInfer<T>): T;\n"
                               "f(\"a\", \"b\");\n"
                               "f(1, \"x\");\n"
                               "const x: NoInfer<string> = 123;\n"
                               "declare function g<T extends string>(vals: T[], d: NoInfer<T>): T;\n"
                               "g([\"a\", \"b\"], \"c\");\n"
                               "g([\"a\", \"b\"], \"a\");\n"
                               "function h<T>(v: NoInfer<T>, w: T) { const z: T = v; return z; }\n"
                               "type N = NoInfer<number[]>;\n"
                               "const y: N = [\"s\"];\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2345:Argument of type '\"b\"' is not assignable to parameter of type '\"a\"'.",
                "/.src/a.ts:2345:Argument of type '\"x\"' is not assignable to parameter of type '1'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2345:Argument of type '\"c\"' is not assignable to parameter of type '\"a\" | \"b\"'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
            }));
}

TEST(Checker, ChecksAsyncFunctionsAndGenerators) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "async function f(): Promise<number> { return \"s\"; }\n"
                               "async function g() { const x = await f(); const y: string = x; return x; }\n"
                               "const pg: Promise<string> = g();\n"
                               "function* gen() { const r: string = yield 1; yield \"a\"; return true; }\n"
                               "const n: number = gen();\n"
                               "async function* ag() { yield 1; yield* [2, 3]; }\n"
                               "const a: string = ag();\n"
                               "async function h(p: Promise<string>, q: Promise<() => void>) {\n"
                               "  p.length;\n"
                               "  const s: number = await p;\n"
                               "  q();\n"
                               "  if (p) {}\n"
                               "  for await (const c of [p]) { const k: number = c; }\n"
                               "}\n"
                               "function notAsync() { await 1; }\n"
                               "function* typed(): Generator<number, string, boolean> {\n"
                               "  const b: boolean = yield 1;\n"
                               "  yield \"x\";\n"
                               "  return 1;\n"
                               "}\n"
                               "declare function take(n: number): void;\n"
                               "async function arg(p: Promise<number>) { take(p); }\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
          "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2322:Type 'Promise<number>' is not assignable to type 'Promise<string>'.\n"
          "  Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2322:Type 'Generator<\"a\" | 1, boolean, string>' is not assignable to type 'number'.",
          "/.src/a.ts:2322:Type 'AsyncGenerator<number, void, unknown>' is not assignable to type 'string'.",
          "/.src/a.ts:2339:Property 'length' does not exist on type 'Promise<string>'.",
          "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
          "/.src/a.ts:2349:This expression is not callable.\n"
          "  Type 'Promise<() => void>' has no call signatures.",
          "/.src/a.ts:2801:This condition will always return true since this 'Promise<string>' is always defined.",
          "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
          "/.src/a.ts:1308:'await' expressions are only allowed within async functions and at the top levels of "
          "modules.",
          "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
          "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2345:Argument of type 'Promise<number>' is not assignable to parameter of type 'number'.",
      }));
}

TEST(Checker, ChecksUnionSignatures) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result =
      compileFiles({{"/.src/a.ts",
                     "declare const f: ((a: string) => number) | ((a: string) => boolean);\n"
                     "const r1: string = f(\"x\");\n"
                     "f(1);\n"
                     "declare const g: ((a: string) => void) | ((a: number) => void);\n"
                     "g(\"x\");\n"
                     "declare const h: ((a: string, b?: number) => string) | ((a: string) => number);\n"
                     "const r2: boolean = h(\"a\", 1);\n"
                     "declare const arr: string[] | number[];\n"
                     "const r3: string = arr.filter(x => true);\n"
                     "arr.forEach(x => { const y: boolean = x; });\n"
                     "declare const C: (new (x: number) => { a: number }) | (new (x: number) => { b: string });\n"
                     "const r4: number = new C(1);\n"
                     "declare const o: { (x: string): string; (x: number): number } | ((x: string) => string);\n"
                     "const r5: number = o(\"s\");\n"
                     "async function k(p: Promise<() => void> | (() => void)) { p(); }\n"}},
                   {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number | boolean' is not assignable to type 'string'.\n"
                "  Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2345:Argument of type 'number' is not assignable to parameter of type 'string'.",
                "/.src/a.ts:2345:Argument of type '\"x\"' is not assignable to parameter of type 'never'.",
                "/.src/a.ts:2322:Type 'string | number' is not assignable to type 'boolean'.\n"
                "  Type 'string' is not assignable to type 'boolean'.",
                "/.src/a.ts:2322:Type '(string | number)[]' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'string | number' is not assignable to type 'boolean'.\n"
                "  Type 'string' is not assignable to type 'boolean'.",
                "/.src/a.ts:2322:Type '{ a: number; } | { b: string; }' is not assignable to type 'number'.\n"
                "  Type '{ a: number; }' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2349:This expression is not callable.\n"
                "  Not all constituents of type 'Promise<() => void> | (() => void)' are callable.\n"
                "    Type 'Promise<() => void>' has no call signatures.",
            }));
}

TEST(Checker, ChecksDiscriminatedUnions) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles(
      {{"/.src/a.ts",
        "type Shape = { kind: \"circle\"; radius: number } | { kind: \"square\"; size: number };\n"
        "const s1: Shape = { kind: \"circle\", radius: 1, size: 2 };\n"
        "const s2: Shape = { kind: \"square\", radius: 1 };\n"
        "const s3: Shape = { kind: \"circle\", radius: \"x\" };\n"
        "type Action = { type: \"a\"; payload: (x: number) => void } | { type: \"b\"; payload: (x: string) => void };\n"
        "const act: Action = { type: \"a\", payload: x => { const s: string = x; } };\n"
        "type AB = { tag: \"a\" | \"b\"; value: number };\n"
        "type Target = { tag: \"a\"; value: number } | { tag: \"b\"; value: number };\n"
        "declare const ab: AB;\n"
        "const t1: Target = ab;\n"
        "type Bad = { tag: \"a\" | \"c\"; value: number };\n"
        "declare const bad: Bad;\n"
        "const t2: Target = bad;\n"
        "namespace Foo { export interface Yep { type: \"foo\" } }\n"
        "namespace Bar { export interface Yep { type: \"bar\" } }\n"
        "const pair: [Foo.Yep, Bar.Yep] = [{ type: \"foo\" }, { type: \"baz\" }];\n"
        "function g<T extends Missing>(t: T) { const n: number = t; }\n"
        "const u: { a: string } | { b: number } = { a: 1 };\n"
        "declare const both: Foo.Yep | Bar.Yep; const z: number = both;\n"}},
      {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2353:Object literal may only specify known properties, and 'size' does not exist in type "
                "'{ kind: \"circle\"; radius: number; }'.",
                "/.src/a.ts:2353:Object literal may only specify known properties, and 'radius' does not exist in type "
                "'{ kind: \"square\"; size: number; }'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'Bad' is not assignable to type 'Target'.\n"
                "  Type 'Bad' is not assignable to type '{ tag: \"a\"; value: number; }'.\n"
                "    Types of property 'tag' are incompatible.\n"
                "      Type '\"a\" | \"c\"' is not assignable to type '\"a\"'.\n"
                "        Type '\"c\"' is not assignable to type '\"a\"'.",
                "/.src/a.ts:2322:Type '\"baz\"' is not assignable to type '\"bar\"'.",
                "/.src/a.ts:2304:Cannot find name 'Missing'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'Foo.Yep | Bar.Yep' is not assignable to type 'number'.\n"
                "  Type 'Yep' is not assignable to type 'number'.",
            }));
}

TEST(Checker, ChecksUsingDeclarations) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "esnext"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare const d: Disposable;\n"
                               "declare const ad: AsyncDisposable;\n"
                               "function f() {\n"
                               "  using a = d;\n"
                               "  using b = null;\n"
                               "  using c = { [Symbol.dispose]() {} };\n"
                               "  const n: number = a;\n"
                               "  using z = 42;\n"
                               "}\n"
                               "async function g() {\n"
                               "  await using a = d;\n"
                               "  await using b = ad;\n"
                               "  await using c = 42;\n"
                               "  await using e = \"s\";\n"
                               "}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'Disposable' is not assignable to type 'number'.",
                "/.src/a.ts:2850:The initializer of a 'using' declaration must be either an object with a "
                "'[Symbol.dispose]()' method, or be 'null' or 'undefined'.",
                "/.src/a.ts:2851:The initializer of an 'await using' declaration must be either an object with a "
                "'[Symbol.asyncDispose]()' or '[Symbol.dispose]()' method, or be 'null' or 'undefined'.",
                "/.src/a.ts:2851:The initializer of an 'await using' declaration must be either an object with a "
                "'[Symbol.asyncDispose]()' or '[Symbol.dispose]()' method, or be 'null' or 'undefined'.",
            }));
}

TEST(Checker, ChecksPrivateNames) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "class A {\n"
                               "  #x = 1;\n"
                               "  #m() { return 1; }\n"
                               "  set #s(v: number) {}\n"
                               "  static #st = \"s\";\n"
                               "  f(other: A, b: B) {\n"
                               "    const s: string = this.#x;\n"
                               "    this.#m = () => 2;\n"
                               "    this.#s;\n"
                               "    other.#x;\n"
                               "    b.#x;\n"
                               "    this.#nope;\n"
                               "    if (#x in other) {}\n"
                               "    const t: number = A.#st;\n"
                               "  }\n"
                               "}\n"
                               "class B {\n"
                               "  #x = \"b\";\n"
                               "  g(a: A) { a.#x; }\n"
                               "}\n"
                               "const a = new A();\n"
                               "a.#x;\n"
                               "function h(o: unknown) {\n"
                               "  class C { #p = 1; test() { if (#p in (o as object)) { const c: C = o as C; } } }\n"
                               "}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2803:Cannot assign to private method '#m'. Private methods are not writable.",
          "/.src/a.ts:2806:Private accessor was defined without a getter.",
          "/.src/a.ts:18013:Property '#x' is not accessible outside class 'B' because it has a private identifier.",
          "/.src/a.ts:2339:Property '#nope' does not exist on type 'A'.",
          "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
          "/.src/a.ts:18013:Property '#x' is not accessible outside class 'A' because it has a private identifier.",
          "/.src/a.ts:18013:Property '#x' is not accessible outside class 'A' because it has a private identifier.",
      }));
}

TEST(Checker, ChecksOptionalChains) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result =
      compileFiles({{"/.src/a.ts",
                     "interface Link { next?: Link; value: number; fn?: (x: number) => string; arr?: number[] }\n"
                     "declare const n: Link | undefined;\n"
                     "const a: number = n?.value;\n"
                     "const b: number = n?.next?.value;\n"
                     "const c: string = n?.fn?.(1);\n"
                     "const d: number = n?.arr?.[0];\n"
                     "const e: string = n!.value;\n"
                     "const f: number = n?.next!.value;\n"
                     "n?.fn?.(\"x\");\n"
                     "function g(x: number | undefined = 1) { const y: number = x; }\n"
                     "function h(x: string | undefined = undefined) { const y: string = x; }\n"}},
                   {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number | undefined' is not assignable to type 'number'.\n"
                "  Type 'undefined' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number | undefined' is not assignable to type 'number'.\n"
                "  Type 'undefined' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'string | undefined' is not assignable to type 'string'.\n"
                "  Type 'undefined' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'number | undefined' is not assignable to type 'number'.\n"
                "  Type 'undefined' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'number | undefined' is not assignable to type 'number'.\n"
                "  Type 'undefined' is not assignable to type 'number'.",
                "/.src/a.ts:2345:Argument of type 'string' is not assignable to parameter of type 'number'.",
                "/.src/a.ts:2322:Type 'string | undefined' is not assignable to type 'string'.\n"
                "  Type 'undefined' is not assignable to type 'string'.",
            }));
}

TEST(Checker, ChecksUnusedIdentifiers) {
  TestConfiguration cfg = {
      {"strict", "true"}, {"target", "es2022"}, {"noUnusedLocals", "true"}, {"noUnusedParameters", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "export {};\n"
                               "function f(a: number, _b: number, c: number) {\n"
                               "  const x = 1;\n"
                               "  let y = 2, z = 3;\n"
                               "  const { p, q } = { p: 1, q: 2 };\n"
                               "  return c;\n"
                               "}\n"
                               "class C {\n"
                               "  private unusedProp = 1;\n"
                               "  private used = 2;\n"
                               "  #priv = 3;\n"
                               "  constructor(private unusedParam: number) {}\n"
                               "  m() { return this.used; }\n"
                               "}\n"
                               "type T<U, V> = string;\n"
                               "interface I<W> { x: number }\n"
                               "function g<X>() {}\n"
                               "type Inf<T> = T extends Array<infer E> ? 1 : 0;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:6133:'f' is declared but its value is never read.",
                "/.src/a.ts:6133:'a' is declared but its value is never read.",
                "/.src/a.ts:6133:'x' is declared but its value is never read.",
                "/.src/a.ts:6199:All variables are unused.",
                "/.src/a.ts:6198:All destructured elements are unused.",
                "/.src/a.ts:6196:'C' is declared but never used.",
                "/.src/a.ts:6133:'unusedProp' is declared but its value is never read.",
                "/.src/a.ts:6133:'#priv' is declared but its value is never read.",
                "/.src/a.ts:6138:Property 'unusedParam' is declared but its value is never read.",
                "/.src/a.ts:6196:'T' is declared but never used.",
                "/.src/a.ts:6205:All type parameters are unused.",
                "/.src/a.ts:6196:'I' is declared but never used.",
                "/.src/a.ts:6196:'W' is declared but never used.",
                "/.src/a.ts:6133:'g' is declared but its value is never read.",
                "/.src/a.ts:6196:'X' is declared but never used.",
                "/.src/a.ts:6196:'Inf' is declared but never used.",
                "/.src/a.ts:6196:'E' is declared but never used.",
            }));
}

TEST(Checker, ChecksTaggedTemplatesAndSpreadArguments) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare function tag(strs: TemplateStringsArray, ...vals: number[]): string;\n"
                               "const a: number = tag`x${1}y${2}`;\n"
                               "tag`x${\"s\"}`;\n"
                               "declare function tag2(strs: TemplateStringsArray, a: string, b: boolean): void;\n"
                               "tag2`${\"a\"}${1}`;\n"
                               "tag2`${\"a\"}`;\n"
                               "declare function f(a: number, b: string, ...rest: boolean[]): void;\n"
                               "declare const tup: [number, string];\n"
                               "f(...tup);\n"
                               "f(...tup, true, \"x\");\n"
                               "declare const arr: number[];\n"
                               "f(...arr);\n"
                               "declare function g<T extends unknown[]>(...args: T): T;\n"
                               "const r: string = g(1, \"a\", ...tup);\n"
                               "function h<T>(value: T | null) {\n"
                               "  const v = value;\n"
                               "  if (v !== null) { const n: number = v; }\n"
                               "}\n"
                               "(function (...xs) { const s: string = xs; })(1, 2);\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2345:Argument of type 'string' is not assignable to parameter of type 'number'.",
                "/.src/a.ts:2345:Argument of type 'number' is not assignable to parameter of type 'boolean'.",
                "/.src/a.ts:2554:Expected 3 arguments, but got 2.",
                "/.src/a.ts:2345:Argument of type 'string' is not assignable to parameter of type 'boolean'.",
                "/.src/a.ts:2556:A spread argument must either have a tuple type or be passed to a rest parameter.",
                "/.src/a.ts:2322:Type '[number, string, number, string]' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'T & ({} | undefined)' is not assignable to type 'number'.\n"
                "  Type 'T & undefined' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type '[number, number]' is not assignable to type 'string'.",
            }));
}

TEST(Checker, ChecksImportCallsAndImportTypes) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"module", "esnext"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare module \"m\" {\n"
                               "  export const x: number;\n"
                               "  export interface I { a: string }\n"
                               "  export namespace N { export type T = boolean }\n"
                               "}\n"
                               "const p: number = import(\"m\");\n"
                               "async function f() {\n"
                               "  const mod = await import(\"m\");\n"
                               "  const s: string = mod.x;\n"
                               "}\n"
                               "const i: import(\"m\").I = { a: 1 };\n"
                               "const t: import(\"m\").N.T = \"no\";\n"
                               "const v: typeof import(\"m\") = 1;\n"
                               "type Bad = import(\"m\").Missing;\n"
                               "const q = import(1);\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'Promise<{ x: number; default: typeof import(\"m\"); }>' is not assignable to "
                "type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'boolean'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'typeof import(\"m\")'.",
                "/.src/a.ts:2694:Namespace '\"m\"' has no exported member 'Missing'.",
                "/.src/a.ts:7036:Dynamic import's specifier must be of type 'string', but here has type '1'.",
            }));
}

TEST(Checker, ChecksTemplateLiteralTypes) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles(
      {{"/.src/a.ts",
        "type Greeting = `hello ${string}`;\n"
        "const g1: Greeting = \"hello world\";\n"
        "const g2: Greeting = \"goodbye\";\n"
        "type Ev = `on${Capitalize<\"click\" | \"focus\">}`;\n"
        "const e: Ev = \"onBlur\";\n"
        "type U = Uppercase<\"abc\">;\n"
        "const u: U = \"abc\";\n"
        "type Id = `id-${number}`;\n"
        "const i1: Id = \"id-42\";\n"
        "const i2: Id = \"id-x\";\n"
        "type Parse<S> = S extends `${infer A}-${infer B}` ? [A, B] : never;\n"
        "const p: Parse<\"a-b\"> = [\"a\", \"c\"];\n"
        "declare function f<T extends string>(x: `prefix-${T}`): T;\n"
        "const r: number = f(\"prefix-abc\");\n"
        "type Num<S> = S extends `${infer N extends number}` ? N : never;\n"
        "const n: string = null! as Num<\"12\">;\n"
        "function g<T extends string>(x: T) { const s: `a${T}` = `a${x}`; const t: Uppercase<T> = x; }\n"}},
      {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type '\"goodbye\"' is not assignable to type '`hello ${string}`'.",
                "/.src/a.ts:2322:Type '\"onBlur\"' is not assignable to type '\"onClick\" | \"onFocus\"'.",
                "/.src/a.ts:2322:Type '\"abc\"' is not assignable to type '\"ABC\"'.",
                "/.src/a.ts:2322:Type '\"id-x\"' is not assignable to type '`id-${number}`'.",
                "/.src/a.ts:2322:Type '\"c\"' is not assignable to type '\"b\"'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'T' is not assignable to type 'Uppercase<T>'.\n"
                "  Type 'string' is not assignable to type 'Uppercase<T>'.",
            }));
}

TEST(Checker, RelatesStringMappingTypesByIdentity) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "function f<T extends string>() {\n"
                               "  var x: Uppercase<T>; var x: Uppercase<T>;\n"
                               "  var y: Uppercase<T>; var y: Lowercase<T>;\n"
                               "  var z: Uppercase<T>; var z: Uppercase<`a${T}`>;\n"
                               "}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2403:Subsequent variable declarations must have the same type.  Variable 'y' must be of "
                "type 'Uppercase<T>', but here has type 'Lowercase<T>'.",
                "/.src/a.ts:2403:Subsequent variable declarations must have the same type.  Variable 'z' must be of "
                "type 'Uppercase<T>', but here has type '`A${Uppercase<T>}`'.",
            }));
}

TEST(Checker, SuggestsConstructorConstraintForTypeParameterBaseClass) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts", "function g<U>(c: U) { class E extends c {} }\n"}}, {}, &cfg, nullptr,
                             tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  ASSERT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{"/.src/a.ts:2507:Type 'U' is not a constructor function type."}));
  ASSERT_EQ(result->diagnostics[0]->relatedInformation().size(), 1U);
  EXPECT_EQ(result->diagnostics[0]->relatedInformation()[0]->toString(),
            "Did you mean for 'U' to be constrained to type 'new (...args: any[]) => unknown'?");
}

TEST(Checker, RequestsSetFunctionNameForClassesWithTransformedStaticElements) {
  TestConfiguration cfg = {
      {"importHelpers", "true"}, {"target", "es2015"}, {"module", "esnext"}, {"moduleResolution", "bundler"}};
  // A decorated class with a name needs __setFunctionName only for a static element it transforms.
  std::string a =
      "export {};\ndeclare function dec(...args: any[]): any;\n@dec class E { m() {} }\n"
      "@dec class C { static x = 1; }\n";
  // An anonymous class expression given a name by its variable needs it for the same elements.
  std::string b = "export {};\nconst F = class { y = 1; };\nconst D = class { static y = 1; };\n";
  // A decorated member of a decorated class transforms the class's static elements.
  std::string c = "export {};\ndeclare function dec(...args: any[]): any;\n@dec class G { @dec m() {} }\n";
  auto result =
      compileFiles({{"/.src/a.ts", a}, {"/.src/b.ts", b}, {"/.src/c.ts", c}},
                   {{"/.src/node_modules/tslib/package.json", "{\"name\":\"tslib\",\"types\":\"index.d.ts\"}"},
                    {"/.src/node_modules/tslib/index.d.ts",
                     "export declare function __esDecorate(...args: any[]): any;\n"
                     "export declare function __runInitializers(...args: any[]): any;\n"}},
                   &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  std::vector<std::string> found;
  for (const ast::DiagnosticPtr& d : result->diagnostics) {
    found.push_back(d->file()->fileName().asString() + ":" + std::to_string(d->code()) + "@" +
                    std::to_string(d->pos()));
  }
  auto at = [](const std::string& text, const char* what) { return std::to_string(text.find(what)); };
  EXPECT_EQ(found, (std::vector<std::string>{"/.src/a.ts:2343@" + at(a, "@dec class C"),
                                             "/.src/b.ts:2343@" + std::to_string(b.find("static y") + 7),
                                             "/.src/c.ts:2343@" + at(c, "@dec class G")}));
}

TEST(Checker, IgnoresExpressionKindsTsgoHasNoCheckFor) {
  // tsgo's checkExpressionWorker gives the import keyword of an instantiation expression the error type.
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts", "import<T>\nconst a = import<string, number>\n"}}, {}, &cfg, nullptr,
                             tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/a.ts:1326:This use of 'import' is invalid. 'import()' calls can be written, but they must have "
                "parentheses and cannot have type arguments.",
                "/.src/a.ts:2304:Cannot find name 'T'.",
                "/.src/a.ts:1326:This use of 'import' is invalid. 'import()' calls can be written, but they must have "
                "parentheses and cannot have type arguments.",
            }));

  // A fragment whose children do not fit React.Fragment defers its opening fragment, which tsgo's checkDeferredNode
  // has no case for.
  TestConfiguration jsxCfg = {{"jsx", "react"},     {"strict", "true"},   {"skipLibCheck", "true"},
                              {"target", "es2017"}, {"module", "esnext"}, {"esModuleInterop", "true"}};
  auto jsx = compileFiles({{"/.src/a.tsx",
                            "/// <reference path=\"/.lib/react18/react18.d.ts\" />\n"
                            "/// <reference path=\"/.lib/react18/global.d.ts\" />\n"
                            "const test = () => \"asd\";\n"
                            "const jsxWithJsxFragment = <>{test}</>;\n"}},
                          {}, &jsxCfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(jsx->error, "");
  EXPECT_EQ(jsx->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnostics(*jsx),
            (std::vector<std::string>{"/.src/a.tsx:2322:Type '{ children: () => string; }' is not assignable to type "
                                      "'{ children?: ReactNode; }'."}));
}

TEST(Checker, DiscardsDiagnosticsReportedWhilePrintingNestedTypes) {
  // Typing `properties` prints its own type into an error while its members are still being widened; tsgo
  // discards the diagnostics reported at that depth.
  TestConfiguration cfg = {
      {"strict", "true"}, {"noEmit", "true"}, {"allowJs", "true"}, {"checkJs", "true"}, {"target", "esnext"}};
  auto result = compileFiles(
      {{"/.src/bubble.js",
        "export class C {\n"
        "  /** @param {any} iScale @param {any} vScale @param {boolean} reset */\n"
        "  updateElements(iScale, vScale, reset) {\n"
        "    const iAxis = iScale.axis;\n"
        "    const vAxis = vScale.axis;\n"
        "    const properties = {};\n"
        "    const iPixel = properties[iAxis] = reset ? iScale.getPixelForDecimal(0.5) : iScale.getPixelForValue(1);\n"
        "    const vPixel = properties[vAxis] = reset ? vScale.getBasePixel() : vScale.getPixelForValue(2);\n"
        "    properties.skip = isNaN(iPixel) || isNaN(vPixel);\n"
        "  }\n"
        "}\n"}},
      {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/bubble.js:7022:'iPixel' implicitly has type 'any' because it does not have a type annotation "
                "and is referenced directly or indirectly in its own initializer.",
                "/.src/bubble.js:7053:Element implicitly has an 'any' type because expression of type 'any' can't be "
                "used to index type '{ skip: any; }'.",
                "/.src/bubble.js:7053:Element implicitly has an 'any' type because expression of type 'any' can't be "
                "used to index type '{ skip: boolean; }'.",
            }));
}

TEST(Checker, ReportsTheDiagnosticsOfTheProgramEmittedBeforeItIsChecked) {
  // Go's harness emits a second program before checking it and reports that program's diagnostics. Import elision
  // marks `x` in `x.foo()` before the class is checked, so the circularity originates there.
  auto result = compileFiles({{"/.src/a.ts",
                               "class A<T extends T> {\n"
                               "  foo() {\n"
                               "    var x!: T;\n"
                               "    var a = x.foo();\n"
                               "  }\n"
                               "}\n"}},
                             {}, nullptr, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  ASSERT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{"/.src/a.ts:2313:Type parameter 'T' has a circular constraint.",
                                      "/.src/a.ts:2339:Property 'foo' does not exist on type 'T'."}));
  ASSERT_EQ(result->diagnostics[0]->relatedInformation().size(), 1U);
  const ast::Diagnostic& origin = *result->diagnostics[0]->relatedInformation()[0];
  EXPECT_EQ(origin.code(), 2751);
  EXPECT_EQ(origin.pos(), static_cast<int32_t>(std::string_view("class A<T extends T> {\n  foo() {\n    var x!: T;\n"
                                                                "    var a = ")
                                                   .size()));
}

// Line and column (1-based) of a byte offset in text.
std::string lineAndColumn(std::string_view text, int32_t pos) {
  int line = 1;
  int column = 1;
  for (int32_t i = 0; i < pos; i++) {
    if (text[static_cast<size_t>(i)] == '\n') {
      line++;
      column = 1;
    } else {
      column++;
    }
  }
  return std::to_string(line) + ":" + std::to_string(column);
}

// A flow walk passes long runs of unrelated declarations without looking at each one. It must still stop at the
// declarations of the reference and of its access chain's roots, here past 40 others: a wrong skip would leave `v`
// and `w` at their declared unions and `o` possibly undefined.
TEST(Checker, FlowWalksFindNarrowingDeclarationsPastLongRuns) {
  TestConfiguration cfg = {{"strict", "true"}};
  std::string unrelated;
  for (int i = 0; i < 20; i++) {
    unrelated += "const a" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
  }
  std::string unrelatedPairs;
  for (int i = 0; i < 20; i++) {
    unrelatedPairs += "const { b" + std::to_string(i) + " } = { b" + std::to_string(i) + ": 1 };\n";
  }
  auto result = compileFiles({{"/.src/a.ts",
                               "let v: string | number = 1;\n"
                               "let { w }: { w: string | number } = { w: 1 };\n"
                               "let o: { p: string } | undefined = { p: \"\" };\n" +
                                   unrelated + unrelatedPairs +
                                   "const s1: string = v;\n"
                                   "const s2: string = w;\n"
                                   "const s3: string = o.p;\n"
                                   "export {};\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  std::vector<std::string> messages;
  for (const ast::DiagnosticPtr& d : result->diagnostics) {
    messages.push_back(std::to_string(d->code()) + " " + d->toString());
  }
  EXPECT_EQ(messages, (std::vector<std::string>{
                          "2322 Type 'number' is not assignable to type 'string'.",
                          "2322 Type 'number' is not assignable to type 'string'.",
                      }));
}

// A long flow walk also passes calls once they are known to have no effect, but must still visit an assertion call,
// and a call whose effects are not computed yet. The first walk computes the effects of the `noop()` calls; the
// second passes them. A wrong skip of the assertion would leave `u` unknown.
TEST(Checker, FlowWalksStopAtCallsThatMayHaveEffects) {
  TestConfiguration cfg = {{"strict", "true"}};
  std::string unrelated;
  for (int i = 0; i < 20; i++) {
    unrelated += "noop();\nconst a" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
  }
  auto result = compileFiles({{"/.src/a.ts",
                               "declare function assertIsString(x: unknown): asserts x is string;\n"
                               "declare function noop(x?: unknown): void;\n"
                               "let u: unknown = 0;\n"
                               "assertIsString(u);\n" +
                                   unrelated +
                                   "{ const u = 1; }\n"
                                   "const t1: string = u;\n"
                                   "const t2: string = u;\n"
                                   "const t3: number = u;\n"
                                   "export {};\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  std::vector<std::string> messages;
  for (const ast::DiagnosticPtr& d : result->diagnostics) {
    messages.push_back(std::to_string(d->code()) + " " + d->toString());
  }
  EXPECT_EQ(messages, (std::vector<std::string>{"2322 Type 'string' is not assignable to type 'number'."}));
}

TEST(Checker, EmptyTypeParameterListLeavesAFunctionContextSensitive) {
  // tsgo's parser gives `<>` no type parameters, so the function is still context sensitive and `x` is contextually
  // typed. tsgo's test runner reports only the empty list (TS1098); a non-contextual `x` would add an implicit any.
  TestConfiguration cfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare function f(cb: (x: number) => void): void;\n"
                               "f(function <>(x) { return x; });\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  std::vector<int32_t> codes;
  for (const ast::DiagnosticPtr& d : result->diagnostics) {
    codes.push_back(d->code());
  }
  EXPECT_EQ(codes, std::vector<int32_t>{1098});
}

// The suggestions tsgo's harness reports for uses of @deprecated declarations, as the pinned Go harness gives them.
TEST(Checker, SuggestsAgainstUsesOfDeprecatedDeclarations) {
  TestConfiguration cfg = {{"strict", "true"},
                           {"target", "es2022"},
                           {"captureSuggestions", "true"},
                           {"module", "esnext"},
                           {"moduleResolution", "bundler"},
                           {"jsx", "preserve"}};
  auto suggestions = [&](std::vector<testutil::harnessutil::TestFile> files) {
    auto result = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
    EXPECT_EQ(result->error, "");
    EXPECT_EQ(result->unported, std::vector<std::string>{});
    std::vector<std::string> out;
    for (const ast::DiagnosticPtr& d : result->diagnostics) {
      std::string_view text = d->file()->text;
      std::string line = d->file()->fileName().asString() + ":" + lineAndColumn(text, d->pos()) + ":" +
                         std::to_string(d->code()) + ":" + d->toString();
      for (const ast::DiagnosticPtr& related : d->relatedInformation()) {
        line += " -> " + lineAndColumn(related->file()->text, related->pos()) + ":" + std::to_string(related->code());
      }
      out.push_back(line);
    }
    return out;
  };
  EXPECT_EQ(suggestions({{"/.src/a.ts",
                          "/** @deprecated */ declare const oldValue: { value: number };\n"
                          "oldValue.value;\n"}}),
            (std::vector<std::string>{"/.src/a.ts:2:1:6385:'oldValue' is deprecated."}));
  EXPECT_EQ(suggestions({{"/.src/a.ts", "/** @deprecated use g */ declare function f(): void;\nf();\nconst r = f;\n"}}),
            (std::vector<std::string>{
                "/.src/a.ts:2:1:6387:The signature '(): void' of 'f' is deprecated. -> 1:5:2798",
                "/.src/a.ts:3:11:6385:'f' is deprecated. -> 1:5:2798",
            }));
  EXPECT_EQ(suggestions({{"/.src/a.ts",
                          "declare function h(x: string): void;\n"
                          "/** @deprecated */ declare function h(x: number): void;\nh(1);\nh(\"a\");\n"}}),
            (std::vector<std::string>{
                "/.src/a.ts:3:1:6387:The signature '(x: number): void' of 'h' is deprecated. -> 2:5:2798"}));
  EXPECT_EQ(suggestions({{"/.src/a.ts", "/** @deprecated */ interface Old {}\nlet x: Old;\n"}}),
            (std::vector<std::string>{"/.src/a.ts:2:8:6385:'Old' is deprecated. -> 1:5:2798"}));
  EXPECT_EQ(suggestions({{"/.src/b.ts", "/** @deprecated */ export const dep = 1; export const ok = 2;\n"},
                         {"/.src/a.ts", "import { dep, ok } from \"./b\"; dep; ok;\n"}}),
            (std::vector<std::string>{"/.src/a.ts:1:10:6385:'dep' is deprecated.",
                                      "/.src/a.ts:1:32:6385:'dep' is deprecated."}));
  EXPECT_EQ(suggestions({{"/.src/a.ts", "declare const idx: { /** @deprecated */ [k: string]: number };\nidx.foo;\n"}}),
            std::vector<std::string>{});
  EXPECT_EQ(suggestions({{"/.src/a.ts",
                          "/** @deprecated */ declare function tag(s: TemplateStringsArray): void;\n"
                          "tag`x`;\n"}}),
            (std::vector<std::string>{"/.src/a.ts:2:1:6387:The signature '(s: TemplateStringsArray): void' of 'tag' "
                                      "is deprecated. -> 1:5:2798"}));
  EXPECT_EQ(suggestions({{"/.src/a.ts", "/** @deprecated */ declare const D: new () => object;\nnew D();\n"}}),
            (std::vector<std::string>{"/.src/a.ts:2:5:6385:'D' is deprecated."}));
  // The cases below were checked against tsgo's test runner, which reports the same suggestions. A re-export of a
  // deprecated declaration is deprecated at the import and at each use.
  EXPECT_EQ(
      suggestions({{"/.src/b.ts", "/** @deprecated */ export const v = 1;\n"},
                   {"/.src/c.ts", "export { v as x } from \"./b\";\n"},
                   {"/.src/a.ts", "import { x } from \"./c\";\nx;\n"}}),
      (std::vector<std::string>{"/.src/a.ts:1:10:6385:'v' is deprecated.", "/.src/a.ts:2:1:6385:'x' is deprecated."}));
  // tsgo reports nothing for deprecated members reached through an element access, a contextually typed object
  // literal, a qualified type name or an uncalled method reference.
  EXPECT_EQ(suggestions({{"/.src/a.ts",
                          "interface Opts { /** @deprecated */ a?: number }\n"
                          "declare function f(o: Opts): void;\nf({ a: 1 });\n"
                          "interface O { /** @deprecated */ dep: number }\ndeclare const o: O;\no[\"dep\"];\n"
                          "namespace NS { /** @deprecated */ export interface Old {} }\nexport let y: NS.Old;\n"
                          "class K { /** @deprecated */ meth() {} }\ndeclare const k: K;\nk.meth;\nk.meth();\n"}}),
            std::vector<std::string>{});
  EXPECT_EQ(
      suggestions({{"/.src/a.ts",
                    "/** @deprecated */ declare function dec(t: any, c: any): void;\n@dec class C {}\nexport {};\n"}}),
      (std::vector<std::string>{
          "/.src/a.ts:2:2:6387:The signature '(t: any, c: any): void' of 'dec' is deprecated. -> 1:5:2798",
          "/.src/a.ts:2:12:6196:'C' is declared but never used."}));
  EXPECT_EQ(
      suggestions({{"/.src/d.tsx",
                    "declare namespace JSX { interface Element {} interface IntrinsicElements { [k: string]: any } }\n"
                    "/** @deprecated */ declare function Comp(p: {}): JSX.Element;\n"
                    "const e = <Comp />;\nconst g = <></>;\n"}}),
      (std::vector<std::string>{
          "/.src/d.tsx:3:12:6387:The signature '(p: {}): Element' of 'Comp' is deprecated. -> 2:5:2798"}));
}

TEST(Checker, ChecksOverridesMetaPropertiesInstantiationExpressionsAndVariance) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"module", "esnext"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "class A { protected x = 1; }\n"
                               "class B { protected x = 1; }\n"
                               "const b: A = new B();\n"
                               "function F() { const t: number = new.target; }\n"
                               "const meta: number = import.meta;\n"
                               "declare function id<T>(x: T): T;\n"
                               "const idNum = id<number>;\n"
                               "const s: string = idNum(1);\n"
                               "const bad = id<number, string>;\n"
                               "interface Covariant<out T> { f(x: T): void }\n"
                               "type Contra<in T> = { get(): T };\n"
                               "abstract class Abs { abstract m(): void }\n"
                               "class Conc { m() {} }\n"
                               "declare const ctor: typeof Abs | typeof Conc;\n"
                               "new ctor();\n"
                               "function g<T extends string | number>(x: T, y: string | number) { const u = [x, y]; "
                               "const n: boolean = u; }\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/a.ts:2322:Type 'B' is not assignable to type 'A'.\n"
          "  Property 'x' is protected but type 'B' is not a class derived from 'A'.",
          "/.src/a.ts:2322:Type '() => void' is not assignable to type 'number'.",
          "/.src/a.ts:2322:Type 'ImportMeta' is not assignable to type 'number'.",
          "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
          "/.src/a.ts:2635:Type '<T>(x: T) => T' has no signatures for which the type argument list is applicable.",
          "/.src/a.ts:2636:Type 'Contra<super-T>' is not assignable to type 'Contra<sub-T>' as implied by variance "
          "annotation.\n"
          "  The types returned by 'get()' are incompatible between these types.\n"
          "    Type 'super-T' is not assignable to type 'sub-T'.",
          "/.src/a.ts:2511:Cannot create an instance of an abstract class.",
          "/.src/a.ts:2322:Type '(string | number)[]' is not assignable to type 'boolean'.",
      }));
}

TEST(Checker, ProtectedPropertyOfIntersectionChecksEachConstituent) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "class A { protected x!: number; }\n"
                               "class B extends A { protected x!: number; b!: string; }\n"
                               "class C extends A { protected x!: number; c!: string; }\n"
                               "interface T extends A { y: number }\n"
                               "declare const v: A & { y: number };\n"
                               "const t: T = v;\n"
                               "interface U extends A { b: string; c: string }\n"
                               "declare const w: B & C;\n"
                               "const u: U = w;\n"
                               "class D { protected x!: number; }\n"
                               "declare const z: D & { y: number };\n"
                               "const t2: T = z;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2612:Property 'x' will overwrite the base property in 'A'. If this is intentional, add an "
                "initializer. Otherwise, add a 'declare' modifier or remove the redundant declaration.",
                "/.src/a.ts:2612:Property 'x' will overwrite the base property in 'A'. If this is intentional, add an "
                "initializer. Otherwise, add a 'declare' modifier or remove the redundant declaration.",
                "/.src/a.ts:2322:Type 'D & { y: number; }' is not assignable to type 'T'.\n"
                "  Property 'x' is protected but type 'D' is not a class derived from 'A'.",
            }));
}

TEST(Checker, InstantiationExpressionKeepsProperties) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "interface F { <T>(x: T): T; tag: number }\n"
                               "declare const f: F;\n"
                               "const g = f<number>;\n"
                               "const n: string = g.tag;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
            }));
}

TEST(Checker, PrintsNestedIntersectionOriginsInParentheses) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "type TP = { e: false } | { e: true, f: () => void };\n"
                               "declare function g<T>(t: T): { a?: 1 } & ({ b?: 2 } & ({ c?: 3 } & T));\n"
                               "declare const tp: TP;\n"
                               "const z: number = g(tp);\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type '{ a?: 1 | undefined; } & { b?: 2 | undefined; } & ({ c?: 3 | undefined; } & "
                "TP)' is not assignable to type 'number'.\n"
                "  Type '{ a?: 1 | undefined; } & { b?: 2 | undefined; } & { c?: 3 | undefined; } & { e: false; }' is "
                "not assignable to type 'number'.",
            }));
}

TEST(Checker, ChecksJsxElementsAttributesChildrenAndIntrinsics) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"jsx", "preserve"}};
  auto result =
      compileFiles({{"/.src/a.tsx",
                     "declare namespace JSX {\n"
                     "  interface Element { kind: \"element\" }\n"
                     "  interface ElementClass { render(): Element }\n"
                     "  interface ElementAttributesProperty { props: {} }\n"
                     "  interface ElementChildrenAttribute { children: {} }\n"
                     "  interface IntrinsicAttributes { key?: string }\n"
                     "  interface IntrinsicElements {\n"
                     "    div: { id?: string; className?: string; children?: Element | Element[] | string };\n"
                     "    span: { title: string };\n"
                     "  }\n"
                     "}\n"
                     "function Greeting(props: { name: string; count?: number }): JSX.Element {\n"
                     "  return <div className={props.name} />;\n"
                     "}\n"
                     "class Panel {\n"
                     "  props!: { label: string; children: JSX.Element };\n"
                     "  render(): JSX.Element { return <div />; }\n"
                     "}\n"
                     "function Single(props: { children: string }) { return <div>{props.children}</div>; }\n"
                     "const ok1 = <div id=\"a\"><span title=\"t\" /></div>;\n"
                     "const bad1 = <span />;\n"
                     "const bad2 = <div id={1} />;\n"
                     "const bad3 = <blink />;\n"
                     "const ok2 = <Greeting name=\"w\" />;\n"
                     "const bad4 = <Greeting name={3} />;\n"
                     "const bad5 = <Greeting nme=\"w\" />;\n"
                     "const spread = { name: \"x\", count: 2 };\n"
                     "const ok3 = <Greeting {...spread} />;\n"
                     "const bad6 = <Panel label=\"l\" />;\n"
                     "const ok4 = <Panel label=\"l\"><div /></Panel>;\n"
                     "const bad7 = <Single>a{\"b\"}</Single>;\n"
                     "const bad8 = <div class=\"x\" />;\n"
                     "const bad9 = <div {...1} />;\n"
                     "const bad10 = <div id=\"a\" id=\"b\" />;\n"
                     "const frag = <><div /></>;\n"
                     "const bad11 = <Greeting name=\"a\" name=\"b\" />;\n"
                     "const bad12 = <Greeting name={x, \"y\"} />;\n"
                     "declare const x: number;\n"}},
                   {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.tsx:2741:Property 'title' is missing in type '{}' but required in type '{ title: string; }'.",
                "/.src/a.tsx:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.tsx:2339:Property 'blink' does not exist on type 'JSX.IntrinsicElements'.",
                "/.src/a.tsx:2322:Type 'number' is not assignable to type 'string'.",
                "/.src/a.tsx:2322:Type '{ nme: string; }' is not assignable to type 'IntrinsicAttributes & { name: "
                "string; count?: number | undefined; }'.\n"
                "  Property 'nme' does not exist on type 'IntrinsicAttributes & { name: string; count?: number | "
                "undefined; }'. Did you mean 'name'?",
                "/.src/a.tsx:2322:Type '{ label: string; }' is not assignable to type 'IntrinsicAttributes & { label: "
                "string; children: Element; }'.\n"
                "  Property 'children' is missing in type '{ label: string; }' but required in type '{ label: string; "
                "children: Element; }'.",
                "/.src/a.tsx:2322:Type '{ children: string[]; }' is not assignable to type 'IntrinsicAttributes & { "
                "children: string; }'.\n"
                "  Type '{ children: string[]; }' is not assignable to type '{ children: string; }'.\n"
                "    Types of property 'children' are incompatible.\n"
                "      Type 'string[]' is not assignable to type 'string'.",
                "/.src/a.tsx:2322:Type '{ class: string; }' is not assignable to type '{ id?: string | undefined; "
                "className?: string | undefined; children?: string | Element[] | Element | undefined; }'.\n"
                "  Property 'class' does not exist on type '{ id?: string | undefined; className?: string | undefined; "
                "children?: string | Element[] | Element | undefined; }'. Did you mean 'className'?",
                "/.src/a.tsx:2559:Type '1' has no properties in common with type '{ id?: string | undefined; "
                "className?: string | undefined; children?: string | Element[] | Element | undefined; }'.",
                "/.src/a.tsx:2698:Spread types may only be created from object types.",
                "/.src/a.tsx:17001:JSX elements cannot have multiple attributes with the same name.",
                "/.src/a.tsx:17001:JSX elements cannot have multiple attributes with the same name.",
                "/.src/a.tsx:2695:Left side of comma operator is unused and has no side effects.",
                "/.src/a.tsx:18007:JSX expressions may not use the comma operator. Did you mean to write an array?",
            }));
}

TEST(Checker, ChecksJSDocParamTagsAndThisAssignmentContext) {
  TestConfiguration cfg = {
      {"strict", "true"}, {"target", "es2022"}, {"allowJs", "true"}, {"checkJs", "true"}, {"noEmit", "true"}};
  auto result = compileFiles({{"/.src/a.js",
                               "/**\n"
                               " * @param {number} xyz.p\n"
                               " * @param {string} missing\n"
                               " */\n"
                               "function g(xyz) {\n"
                               "    return xyz.p;\n"
                               "}\n"
                               "/**\n"
                               " * @param {number} a\n"
                               " * @param {number} rest\n"
                               " */\n"
                               "function h(a) {\n"
                               "    return arguments.length + a;\n"
                               "}\n"
                               "/** @type {{ a(): void; b?(n: number): number; }} */\n"
                               "const o1 = {\n"
                               "    a() {\n"
                               "        this.b = n => n;\n"
                               "    }\n"
                               "};\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.js:8032:Qualified name 'xyz.p' is not allowed without a leading '@param {object} xyz'.",
                "/.src/a.js:8024:JSDoc '@param' tag has name 'missing', but there is no parameter with that name.",
                "/.src/a.js:7006:Parameter 'xyz' implicitly has an 'any' type.",
                "/.src/a.js:8029:JSDoc '@param' tag has name 'rest', but there is no parameter with that name. It "
                "would match 'arguments' if it had an array type.",
                "/.src/a.js:7006:Parameter 'n' implicitly has an 'any' type.",
            }));
}

TEST(Checker, JSDocLinksMarkImportsAsUsed) {
  TestConfiguration cfg = {{"strict", "true"}, {"noUnusedLocals", "true"}};
  auto result = compileFiles({{"/.src/b.ts",
                               "import { unusedButLinked } from \"./c\";\n"
                               "/** See {@link unusedButLinked} and {@link Missing.member}. */\n"
                               "export function f(x: number) { return x; }\n"},
                              {"/.src/c.ts", "export const unusedButLinked = 1;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), std::vector<std::string>{});
}

TEST(Checker, WidensSymbolPropertiesOfGlobalSymbolConstructor) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es6"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "interface SymbolConstructor {\n"
                               "    readonly observer: symbol;\n"
                               "}\n"
                               "interface SymbolConstructor {\n"
                               "    readonly observer: unique symbol;\n"
                               "}\n"
                               "const obj = {\n"
                               "    [Symbol.observer]: 0\n"
                               "};\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, ReportsDeclarationEmitPrivateNameErrors) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/c.ts",
                               "{\n"
                               "    var a = \"\";\n"
                               "}\n"
                               "if (a) {\n"
                               "    var c = 1;\n"
                               "}\n"
                               "export let b: typeof a;\n"
                               "export function f(x: typeof c): typeof a { return a; }\n"
                               "export class K {\n"
                               "    p: typeof a = \"\";\n"
                               "    static s(q: typeof c) {}\n"
                               "    get g(): typeof c { return c; }\n"
                               "}\n"
                               "export interface I {\n"
                               "    m(r: typeof a): typeof c;\n"
                               "}\n"
                               "export type T = typeof a | number;\n"
                               "interface Hidden { h: number }\n"
                               "export const fine: Hidden = { h: 1 };\n"
                               "export let inferred = { n: 1, s: \"\" };\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/c.ts:4025:Exported variable 'b' has or is using private name 'a'.",
          "/.src/c.ts:4078:Parameter 'x' of exported function has or is using private name 'c'.",
          "/.src/c.ts:4060:Return type of exported function has or is using private name 'a'.",
          "/.src/c.ts:4031:Public property 'p' of exported class has or is using private name 'a'.",
          "/.src/c.ts:4070:Parameter 'q' of public static method from exported class has or is using private name 'c'.",
          "/.src/c.ts:4043:Return type of public getter 'g' from exported class has or is using private name 'c'.",
          "/.src/c.ts:4075:Parameter 'r' of method from exported interface has or is using private name 'a'.",
          "/.src/c.ts:4057:Return type of method from exported interface has or is using private name 'c'.",
          "/.src/c.ts:4081:Exported type alias 'T' has or is using private name 'a'.",
      }));
}

TEST(Checker, FilteringAUnionKeepsItsOrigin) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "type O = { a: number, b: number };\n"
                               "type K = keyof O | \"c\";\n"
                               "function ff(k: K) {\n"
                               "    switch (k) {\n"
                               "        case \"c\":\n"
                               "            k = \"a\";\n"
                               "    }\n"
                               "    k === \"c\";\n"
                               "    if (k !== \"c\") { const x: number = k; }\n"
                               "}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2367:This comparison appears to be unintentional because the types 'keyof O' and '\"c\"' "
                "have no overlap.",
                "/.src/a.ts:2367:This comparison appears to be unintentional because the types 'keyof O' and '\"c\"' "
                "have no overlap.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.\n"
                "  Type 'string' is not assignable to type 'number'.",
            }));
}

TEST(Checker, EscapesTemplateLiteralTypeTexts) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "type T = `${string}:\\t${number}\\r\\n`;\n"
                               "declare const t: T;\n"
                               "t.foo;\n"
                               "type U = `a$\\{b}\\`${number}\\n`;\n"
                               "declare const u: U;\n"
                               "u.bar;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2339:Property 'foo' does not exist on type '`${string}:\\t${number}\\r\\n`'.",
                "/.src/a.ts:2339:Property 'bar' does not exist on type '`a\\${b}\\`${number}\n"
                "`'.",
            }));
}

TEST(Checker, DeclarationEmitIgnoresTypeofInImplementationOnlyAnnotations) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/c.ts",
                               "{ var hidden = 1; }\n"
                               "let internal: typeof hidden = 1;\n"
                               "export function f() { let local: typeof internal; return 1; }\n"},
                              {"/.src/d.ts",
                               "{ var hidden = 1; }\n"
                               "let internal: typeof hidden = 1;\n"
                               "export let value = (() => { let local: typeof internal; return 1; })();\n"
                               "export const g = () => { let local: typeof internal; return 1; };\n"
                               "export function h() { return (1 as typeof internal) + 1; }\n"
                               "export let invoked = ((p: typeof internal) => { return 1; })(1);\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, DeclarationEmitPaintsAssertionTypesOfReturnedExpressions) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/e.ts",
                               "{ var hidden = 1; }\n"
                               "let internal: typeof hidden = 1;\n"
                               "export const g = () => 1 as typeof internal;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/e.ts:4025:Exported variable 'internal' has or is using private name 'hidden'.",
            }));
}

TEST(Checker, DeclarationEmitTracksNamesInCopiedTypeSyntax) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/c.ts",
                               "{ var hidden = 1; }\n"
                               "type T = typeof hidden;\n"
                               "export let value = 1 as T;\n"},
                              {"/.src/d.ts", "export class C { #x = 1; m() { return 1 as typeof this.#x; } }\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/c.ts:4081:Exported type alias 'T' has or is using private name 'hidden'.",
            }));
}

TEST(Checker, DeclarationEmitResolvesCopiedNamesWhereTheyWereWritten) {
  // tsgo writes `typeof import("./a").local`, not the unrelated `local` of b.ts.
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.d.ts",
                               "declare const local: number;\n"
                               "export interface I { m(x: typeof local): void; }\n"},
                              {"/.src/b.ts",
                               "import { I } from './a';\n"
                               "declare const i: I;\n"
                               "{ var hidden = 1; }\n"
                               "let local: typeof hidden = 1;\n"
                               "export let f = i.m;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{}));
}

TEST(Checker, DeclarationEmitDoesNotExpandAccessibleAliases) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.d.ts",
                               "declare const local: number;\n"
                               "export type T = { p: typeof local };\n"},
                              {"/.src/b.ts",
                               "import { T } from './a';\n"
                               "{ var hidden = 1; }\n"
                               "let local: typeof hidden = 1;\n"
                               "export function f(x: T) { return x; }\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, InfersPropertyTypesFromConstructorAndStaticBlockAssignments) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "class Base { z: string = \"\"; }\n"
                               "class C extends Base {\n"
                               "    x;\n"
                               "    y;\n"
                               "    z;\n"
                               "    static s;\n"
                               "    static {\n"
                               "        this.s = true;\n"
                               "    }\n"
                               "    constructor() {\n"
                               "        super();\n"
                               "        this.x = 1;\n"
                               "        if (Math.random()) {\n"
                               "            this.x = \"a\";\n"
                               "        }\n"
                               "        this.y = null;\n"
                               "    }\n"
                               "    m() {\n"
                               "        const v: boolean = this.x;\n"
                               "    }\n"
                               "}\n"
                               "const c = new C();\n"
                               "const n: number = c.x;\n"
                               "const b: number = C.s;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:7008:Member 'y' implicitly has an 'any' type.",
                "/.src/a.ts:2612:Property 'z' will overwrite the base property in 'Base'. If this is intentional, add "
                "an initializer. Otherwise, add a 'declare' modifier or remove the redundant declaration.",
                "/.src/a.ts:7008:Member 'z' implicitly has an 'any' type.",
                "/.src/a.ts:2322:Type 'string | number' is not assignable to type 'boolean'.\n"
                "  Type 'string' is not assignable to type 'boolean'.",
                "/.src/a.ts:2322:Type 'string | number' is not assignable to type 'number'.\n"
                "  Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'boolean' is not assignable to type 'number'.",
            }));
}

TEST(Checker, TypesJavaScriptThisPropertyAssignments) {
  TestConfiguration cfg = {
      {"strict", "true"}, {"target", "es2022"}, {"allowJs", "true"}, {"checkJs", "true"}, {"noEmit", "true"}};
  auto result = compileFiles({{"/.src/a.js",
                               "class C {\n"
                               "    constructor() {\n"
                               "        this.x = 1;\n"
                               "        if (Math.random()) {\n"
                               "            this.x = \"s\";\n"
                               "        }\n"
                               "        this.empty = [];\n"
                               "    }\n"
                               "    m() {\n"
                               "        this.y = true;\n"
                               "        /** @type {boolean} */\n"
                               "        const b = this.x;\n"
                               "    }\n"
                               "}\n"
                               "const c = new C();\n"
                               "/** @type {number} */\n"
                               "const n = c.y;\n"
                               "const o = {};\n"
                               "Object.defineProperty(o, \"p\", { value: 1 });\n"
                               "function Color() {\n"
                               "    this.example = true;\n"
                               "}\n"
                               "Color.prototype = {\n"
                               "    toJSON: function () { return this.rgb(); },\n"
                               "};\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.js:7008:Member 'empty' implicitly has an 'any[]' type.",
                "/.src/a.js:2322:Type 'string | number' is not assignable to type 'boolean'.\n"
                "  Type 'string' is not assignable to type 'boolean'.",
                "/.src/a.js:2322:Type 'boolean | undefined' is not assignable to type 'number'.\n"
                "  Type 'undefined' is not assignable to type 'number'.",
                "/.src/a.js:2683:'this' implicitly has type 'any' because it does not have a type annotation.",
                "/.src/a.js:2339:Property 'rgb' does not exist on type '{ toJSON: () => any; }'.",
            }));
}

TEST(Checker, ChecksJSDocIntendedTypeReferences) {
  TestConfiguration cfg = {
      {"strict", "true"}, {"target", "es2022"}, {"allowJs", "true"}, {"checkJs", "true"}, {"noEmit", "true"}};
  auto result = compileFiles({{"/.src/a.js",
                               "/**\n"
                               " * @param {number} a\n"
                               " * @returns { asserts a is 1 }\n"
                               " */\n"
                               "const foo = (a) => {\n"
                               "    return undefined;\n"
                               "};\n"
                               "foo(1);\n"
                               "/** @type {String} */\n"
                               "let s = \"a\";\n"
                               "/** @type {Object.<string, number>} */\n"
                               "let o = { a: 1 };\n"
                               "/** @type {Object} */\n"
                               "let p = 1;\n"
                               "/** @type {Function} */\n"
                               "let f = () => 1;\n"
                               "/** @type {promise} */\n"
                               "let q;\n"
                               "/** @type {Null} */\n"
                               "let n = null;\n"
                               "let t = /** @type {String<number>} */ (\"x\");\n"
                               "/** @param {Array.<Object>} k */\n"
                               "const h = function (k) {};\n"
                               "/** @type {number} */\n"
                               "let z = h;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.js:2775:Assertions require every name in the call target to be declared with an explicit type "
                "annotation.",
                "/.src/a.js:2552:Cannot find name 'promise'. Did you mean 'Promise'?",
                "/.src/a.js:2315:Type 'String' is not generic.",
                "/.src/a.js:2322:Type '(k: Array<Object>) => void' is not assignable to type 'number'.",
            }));
}

TEST(Checker, PrintsReusedJSDocParameterTypes) {
  TestConfiguration cfg = {{"target", "es2022"}, {"allowJs", "true"}, {"checkJs", "true"}, {"noEmit", "true"}};
  auto result = compileFiles({{"/.src/b.js",
                               "/** @param {Array.<Object>} k */\n"
                               "const h = function (k) {};\n"
                               "/** @type {number} */\n"
                               "let z = h;\n"
                               "/** @param {Array} k */\n"
                               "const i = function (k) {};\n"
                               "/** @type {number} */\n"
                               "let y = i;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/b.js:2322:Type '(k: Array<Object>) => void' is not assignable to type 'number'.",
                "/.src/b.js:2314:Generic type 'Array<T>' requires 1 type argument(s).",
                "/.src/b.js:2322:Type '(k: any[]) => void' is not assignable to type 'number'.",
            }));
}

TEST(Checker, PrintsRemappedJSDocTypeArgumentsFromTheirTypes) {
  TestConfiguration cfg = {
      {"strict", "false"}, {"target", "es2022"}, {"allowJs", "true"}, {"checkJs", "true"}, {"noEmit", "true"}};
  auto result = compileFiles({{"/.src/b.js",
                               "/** @param {Array.<Object>} k */\n"
                               "const h = function (k) {};\n"
                               "/** @type {number} */\n"
                               "let z = h;\n"
                               "/** @param {Array} k */\n"
                               "const i = function (k) {};\n"
                               "/** @type {number} */\n"
                               "let y = i;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/b.js:2322:Type '(k: Array<any>) => void' is not assignable to type 'number'.",
                "/.src/b.js:2322:Type '(k: any[]) => void' is not assignable to type 'number'.",
            }));
}

TEST(Checker, ReportsJSDocTypesOutsideComments) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "let a: ?number;\n"
                               "let b: number?;\n"
                               "let c: !number;\n"
                               "let d: *;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/a.ts:17020:'?' at the start of a type is not valid TypeScript syntax. Did you mean to write 'number | "
          "null | undefined'?",
          "/.src/a.ts:17019:'?' at the end of a type is not valid TypeScript syntax. Did you mean to write 'number | "
          "undefined'?",
          "/.src/a.ts:17020:'!' at the start of a type is not valid TypeScript syntax. Did you mean to write 'number'?",
          "/.src/a.ts:8020:JSDoc types can only be used inside documentation comments.",
      }));
}

TEST(Checker, ChecksJSDocAugmentsTagsAgainstExtends) {
  TestConfiguration cfg = {
      {"strict", "true"}, {"target", "es2022"}, {"allowJs", "true"}, {"checkJs", "true"}, {"noEmit", "true"}};
  auto result = compileFiles({{"/.src/b.js",
                               "class A { a = 1; }\n"
                               "class B { b = 1; }\n"
                               "/** @augments {A} */\n"
                               "class C extends B {}\n"
                               "/** @extends {A} */\n"
                               "class D extends A {}\n"
                               "/** @augments {B} */\n"
                               "class E extends (Math.random() ? A : A) {}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/b.js:8023:JSDoc '@augments A' does not match the 'extends B' clause.",
                "/.src/b.js:8023:JSDoc '@augments B' does not match the 'extends (Math.random() ? A : A)' clause.",
            }));
}

TEST(Checker, CollectsDeclarationDiagnosticsOfJavaScriptModules) {
  TestConfiguration cfg = {{"strict", "true"},  {"target", "es2022"},    {"allowJs", "true"},
                           {"checkJs", "true"}, {"declaration", "true"}, {"outDir", "/out"}};
  auto result = compileFiles({{"/.src/c.js",
                               "/** @param {number} x */\n"
                               "export function f(x) { return x; }\n"
                               "export class K {\n"
                               "    /** @param {string} s */\n"
                               "    m(s) { return s; }\n"
                               "}\n"
                               "/** @typedef {{ a: number }} T */\n"
                               "/** @type {T} */\n"
                               "export const t = { a: 1 };\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, SerializesTypesOfBindingPatternVariables) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/b.ts",
                               "const source = { b: 1, c: \"s\" };\n"
                               "export var { b } = source;\n"
                               "export var [c, d] = [1, \"s\"];\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, SerializesUniqueSymbolsAndResolvedMappedTypes) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "export const s = Symbol();\n"
                               "export const holder = { k: s };\n"
                               "export function get() { return s; }\n"
                               "type Keys = \"a\" | \"b\";\n"
                               "declare const hidden: { [K in Keys]: K };\n"
                               "export const mapped = hidden;\n"
                               "declare const t: { k: typeof s };\n"
                               "export const h2 = t;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, PrintsPropertyNamesFromTheirNameTypes) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/b.ts",
                               "const sym = Symbol();\n"
                               "interface I { [sym]: number; [\"a-b\"]: string; [-1]: boolean }\n"
                               "const j: I = {};\n"
                               "const m: { [K in \"x-y\" | \"z\"]: number } = {};\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/b.ts:2739:Type '{}' is missing the following properties from type 'I': [\"a-b\"], [-1], [sym]",
                "/.src/b.ts:2739:Type '{}' is missing the following properties from type '{ \"x-y\": number; z: "
                "number; }': \"x-y\", z",
            }));
}

TEST(Checker, TypesCommonJSModuleAndExportsObjects) {
  TestConfiguration cfg = {{"strict", "true"},  {"target", "es2022"},   {"allowJs", "true"},
                           {"checkJs", "true"}, {"module", "commonjs"}, {"noEmit", "true"}};
  auto result = compileFiles({{"/.src/a.js",
                               "const fs = 1;\n"
                               "module.exports = { fs };\n"
                               "/** @type {number} */\n"
                               "const n = module;\n"
                               "/** @type {string} */\n"
                               "const e = exports;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.js:2322:Type '{ exports: { fs: number; }; }' is not assignable to type 'number'.",
                "/.src/a.js:2322:Type '{ fs: number; }' is not assignable to type 'string'.",
            }));
}

TEST(Checker, ReportsCircularModuleExportsAssignments) {
  TestConfiguration cfg = {{"strict", "true"},  {"target", "es2022"},   {"allowJs", "true"},
                           {"checkJs", "true"}, {"module", "commonjs"}, {"noEmit", "true"}};
  auto result = compileFiles({{"/.src/a.js",
                               "const self = require(\"./a\");\n"
                               "module.exports = { x: self.x };\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.js:7022:'export=' implicitly has type 'any' because it does not have a type annotation and is "
                "referenced directly or indirectly in its own initializer.",
            }));
}

TEST(Checker, DeclarationEmitWritesObjectTypesWithoutNamingTheirHolder) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "{ var hidden = 1; }\n"
                               "let internal: { p: typeof hidden } = { p: 1 };\n"
                               "export let value = internal;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, DeclarationEmitRecoversCopiedSyntaxPerTypeNode) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/b2.ts",
                               "{ var hidden = 1; }\n"
                               "type T = typeof hidden;\n"
                               "export let a = 1 as T | typeof hidden;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/b2.ts:4081:Exported type alias 'T' has or is using private name 'hidden'.",
            }));
}

TEST(Checker, DeclarationEmitReusesAnnotationsOfParametersNeedingUndefined) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/c.ts",
                               "{ var hidden = 1; }\n"
                               "let internal: typeof hidden = 1;\n"
                               "export function f(p: number = 1 as typeof internal, q: number) {}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, DeclaresThisPropertiesOfJavaScriptClasses) {
  TestConfiguration cfg = {{"strict", "true"},  {"target", "es2022"},    {"allowJs", "true"},
                           {"checkJs", "true"}, {"declaration", "true"}, {"outDir", "/out"}};
  auto result = compileFiles({{"/.src/c.js",
                               "class Base { constructor() { this.b = 1; } }\n"
                               "export class C extends Base {\n"
                               "    constructor() {\n"
                               "        super();\n"
                               "        this.x = 1;\n"
                               "        this.b = 2;\n"
                               "        this[\"y\"] = \"s\";\n"
                               "        /** @type {string | undefined} */\n"
                               "        this.z = undefined;\n"
                               "    }\n"
                               "    static {\n"
                               "        this.s = true;\n"
                               "    }\n"
                               "}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, DeclarationEmitWritesStaticMethodsWithoutIdentifierNamesStructurally) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "{ var hidden = 1; }\n"
                               "class C { static \"x-y\"() { return 1; } bad: typeof hidden = 1; }\n"
                               "export const f = C[\"x-y\"];\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, DeclarationEmitPaintsAssertionsInInstantiatedFunctionBodies) {
  // tsgo reports TS4025 for internal, through the assertion the builder copies from the returned expression.
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "{ var hidden = 1; }\n"
                               "let internal: typeof hidden = 1;\n"
                               "function make<T>() { return (p: T) => 1 as typeof internal; }\n"
                               "export let f = make<string>();\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:4025:Exported variable 'internal' has or is using private name 'hidden'.",
            }));
}

TEST(Checker, DeclarationEmitWritesInstantiatedAnnotations) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/b.ts",
                               "{ var hidden = 1; }\n"
                               "let internal: typeof hidden = 1;\n"
                               "declare function make<T>(): (p: T extends string ? string : typeof internal) => void;\n"
                               "export let f = make<string>();\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  // tsgo writes `(p: string) => void`, so typeof internal is never named.
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, DeclarationEmitWritesThisInCommonJSClassExpressionsSilently) {
  // tsgo reports nothing here: the computed member's `this` is reported with no error location, so it is dropped.
  TestConfiguration cfg = {{"strict", "true"},      {"target", "es2022"},   {"allowJs", "true"}, {"checkJs", "true"},
                           {"declaration", "true"}, {"module", "commonjs"}, {"outDir", "/out"}};
  auto result = compileFiles({{"/.src/a.js",
                               "const key = String();\n"
                               "exports.C = class { [key] = { self: this }; };\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), std::vector<std::string>{});
}

TEST(Checker, KeepsUnportedMarkersBuiltWhilePrinting) {
  // The printer does not write call expressions; the marker naming that is built at run time and must outlive it.
  TestConfiguration cfg = {{"strict", "false"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare function key(): \"a\";\n"
                               "const fn = (param: string) => undefined;\n"
                               "fn(({ [key()]: c }) => undefined);\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{"typeToString:printer:expression"});
}

TEST(Checker, IsolatedDeclarationsReportImportsKeptOnlyForAugmentationsAsTsgoDoes) {
  // tsgo reports TS9026 for an import kept only for augmentations when its bindings are named imports, even if a
  // later declaration uses them, and says nothing for default and namespace imports, which it drops before checking.
  TestConfiguration cfg = {{"strict", "true"},      {"target", "es2022"},
                           {"module", "esnext"},    {"moduleResolution", "bundler"},
                           {"declaration", "true"}, {"isolatedDeclarations", "true"}};
  std::string b =
      "export const z = 1;\nexport default 1;\nexport interface B {}\n"
      "declare module \"./a\" { interface A { y: string } }\n";
  auto compile = [&](std::string a) {
    return compileFiles({{"/.src/a.ts", std::move(a)}, {"/.src/b.ts", b}}, {}, &cfg, nullptr,
                        tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  };
  std::string ts9026 =
      "/.src/a.ts:9026:Declaration emit for this file requires preserving this import for "
      "augmentations. This is not supported with --isolatedDeclarations.";
  for (std::string import : {"import b from \"./b\";\n", "import * as b from \"./b\";\n"}) {
    auto result = compile(import + "export interface A { x: number }\n");
    ASSERT_EQ(result->error, "");
    EXPECT_EQ(result->unported, std::vector<std::string>{});
    EXPECT_EQ(formatDiagnosticsWithChains(*result), std::vector<std::string>{}) << import;
  }
  auto named = compile("import { z } from \"./b\";\nexport interface A { x: number }\n");
  EXPECT_EQ(formatDiagnosticsWithChains(*named), std::vector<std::string>{ts9026});
  // A later use of the binding reports TS9026 in the program checked first. The program emitted first reports it
  // during emit, which makes the binding visible, so its declaration diagnostics have none; Go's harness reports the
  // mismatch with TS9026 as the excess.
  auto usedLater =
      compile("import { B } from \"./b\";\nexport interface A { x: number }\nexport const v: B = null!;\n");
  ASSERT_EQ(usedLater->diagnostics.size(), 1u);
  const ast::Diagnostic& mismatch = *usedLater->diagnostics[0];
  EXPECT_EQ(mismatch.code(), -1);
  EXPECT_TRUE(mismatch.toString().starts_with("Pre-emit (1) and post-emit (0) diagnostic counts do not match!"));
  ASSERT_EQ(mismatch.relatedInformation().size(), 2u);
  const ast::Diagnostic& excess = *mismatch.relatedInformation()[1];
  EXPECT_EQ(excess.file()->fileName().asString() + ":" + std::to_string(excess.code()) + ":" + excess.toString(),
            ts9026);
}

TEST(Checker, IsolatedDeclarationsLeaveDefaultExportedClassExpressionsExtendsUnreported) {
  // tsgo reports no inference fallback for an extends expression of a class expression written as a default export.
  TestConfiguration cfg = {
      {"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}, {"isolatedDeclarations", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare function base(): new () => {};\n"
                               "export default (class extends base() {});\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), std::vector<std::string>{});
}

TEST(Checker, CollectsDeclarationDiagnosticsOfCommonJSModules) {
  TestConfiguration cfg = {{"strict", "true"},      {"target", "es2022"},   {"allowJs", "true"}, {"checkJs", "true"},
                           {"declaration", "true"}, {"module", "commonjs"}, {"outDir", "/out"}};
  auto result = compileFiles(
      {{"/.src/m.js",
        "const { a } = require(\"./n\");\n"
        "function f() { return 1; }\n"
        "exports.f = f;\n"
        "exports.g = () => a;\n"
        "exports[\"h\"] = 1;\n"
        "exports.default = a;\n"},
       {"/.src/n.js", "exports.a = 1;\nexports.b = 2;\n"},
       {"/.src/p.js", "if (Math.random()) { module.exports = { x: 1 }; } else { module.exports = { x: 2 }; }\n"}},
      {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/p.js:6424:Multiple 'module.exports' assignments cannot be serialized for declaration emit.",
                "/.src/p.js:6424:Multiple 'module.exports' assignments cannot be serialized for declaration emit.",
            }));
}

TEST(Checker, CollectsDeclarationDiagnosticsOfExpandoMembers) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/c.ts",
                               "{ var hidden = 1; }\n"
                               "type T = { v: typeof hidden };\n"
                               "declare function make(): T[];\n"
                               "export function f() {}\n"
                               "f.x = make();\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/c.ts:4033:Property 'v' of exported interface has or is using private name 'hidden'.",
            }));
}

TEST(Checker, TypesExpandoMembersOfJavaScriptObjectLiterals) {
  TestConfiguration cfg = {
      {"strict", "true"}, {"target", "es2022"}, {"allowJs", "true"}, {"checkJs", "true"}, {"noEmit", "true"}};
  auto result = compileFiles({{"/.src/a.js",
                               "const o = {};\n"
                               "o.x = 1;\n"
                               "o.y = \"s\";\n"
                               "/** @type {string} */\n"
                               "const s = o.x;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.js:2322:Type 'number' is not assignable to type 'string'.",
            }));
}

TEST(Checker, SerializesLateBoundPropertyNames) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/b.ts",
                               "export const s = Symbol();\n"
                               "const t = Symbol();\n"
                               "export const o = { [s]: 1 };\n"
                               "export const p = { [t]: \"x\" };\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, QueriesEveryNodeUnderTheTypesFirstCheckOrder) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"checkOrder", "typesfirst"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "import * as ns from \"./b\";\n"
                               "namespace N { export type T = number; export const v = 1; }\n"
                               "interface I extends ns.Base { x: N.T }\n"
                               "class C implements I { x = N.v; b = \"\"; m(this: C) { return this.x; } }\n"
                               "const o = { a: 1, f(p: string) { return p.length; } };\n"
                               "const [d, e] = [o.a, o.f(\"s\")];\n"
                               "const s: string = new C().m();\n"
                               "export default C;\n"},
                              {"/.src/b.ts", "export interface Base { b: string }\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
            }));
}

TEST(Checker, TypesClassesExtendingTypeVariables) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "type Ctor = new (...args: any[]) => {};\n"
                               "function Mixin<T extends Ctor>(Base: T) {\n"
                               "    return class extends Base {\n"
                               "        m() { return 1; }\n"
                               "    };\n"
                               "}\n"
                               "const X = Mixin(class { a = 1; });\n"
                               "const k: string = new X().m();\n"
                               "const a: number = new X().a;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
            }));
}

TEST(Checker, DeclarationEmitElidesCyclicMappedTypes) {
  // tsgo writes the cycle with an elided member and reports nothing.
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "interface I { self: { [K in \"self\"]: I[\"self\"] } }\n"
                               "declare function make(): { [K in \"self\"]: I[\"self\"] };\n"
                               "export const value = make();\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), std::vector<std::string>{});
}

TEST(Checker, DeclarationEmitWritesResolvedMappedTypesByMember) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result =
      compileFiles({{"/.src/a.ts",
                     "{ var hidden = 1; }\n"
                     "let internal: typeof hidden = 1;\n"
                     "declare function make<T>(): { [K in \"a\"]: T extends string ? string : typeof internal };\n"
                     "export let value = make<string>();\n"}},
                   {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, SerializesLateBoundIndexSignaturesOfClasses) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare const key: string;\n"
                               "declare const sym: symbol;\n"
                               "export class C {\n"
                               "    [key] = 1;\n"
                               "    static [sym] = \"s\";\n"
                               "}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, WritesEnumMemberValuesOfLiteralConstDeclarations) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/b.ts",
                               "export enum E { A = 1, B }\n"
                               "export const a = E.A;\n"
                               "const c = E.B;\n"
                               "export const d = c;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, PrintsBindingPatternParameters) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "function f({ a, b: [c, , d] = [1, 2, 3], ...rest }: { a: number; b?: number[]; e: "
                               "string }, [x, y]: [string, number] = [\"\", 0]) {}\n"
                               "const n: number = f;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type '({ a, b: [c, , d], ...rest }: { a: number; b?: number[] | undefined; e: string; "
                "}, [x, y]?: [string, number]) => void' is not assignable to type 'number'.",
            }));
}

TEST(Checker, PassesTheChainedReceiverAsThisInOptionalChains) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "interface P<A> { pipe<B>(this: A, f: (a: A) => B): B; v: A }\n"
                               "declare const o: { c: P<number> & number } | undefined;\n"
                               "const r = o?.c.pipe((x: number) => x + 1);\n"
                               "const s: string = r;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number | undefined' is not assignable to type 'string'.\n"
                "  Type 'undefined' is not assignable to type 'string'.",
            }));
}

TEST(Checker, UsesBaseConstraintsOfTypeVariables) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result =
      compileFiles({{"/.src/a.ts",
                     "class A { protected p = 1; m<T extends A>(t: T) { return t.p; } }\n"
                     "class B { protected q = 1; }\n"
                     "class C extends B { m<T extends B>(t: T) { return t.q; } }\n"
                     "function tl<T extends string>(t: T): `a${T}` { return `a${t}`; }\n"
                     "const k: 1 = tl(\"x\");\n"
                     "type Asserter = { check(v: unknown): asserts v is string };\n"
                     "declare const asserters: Asserter[];\n"
                     "for (const a of asserters) { const v: unknown = 1; a.check(v); const s: number = v; }\n"
                     "function tup<T extends unknown[]>(t: [...T]) { const n: string = t.length; return t; }\n"}},
                   {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2446:Property 'q' is protected and only accessible through an instance of class 'C'. This "
                "is an instance of class 'B'.",
                "/.src/a.ts:2322:Type '\"ax\"' is not assignable to type '1'.",
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
            }));
}

TEST(Checker, TakesIndexTypesOfNoInferTypes) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "interface Svc { publicLog2(eventName: string, data: unknown): void; level: number }\n"
                               "declare const id: { _brand: Svc };\n"
                               "declare function stub<T>(service: { _brand: T }, obj: Partial<NoInfer<T>>): T;\n"
                               "stub(id, { publicLog2(eventName, data) { const n: number = eventName; } });\n"
                               "type K = keyof NoInfer<Svc>;\n"
                               "const k: K = \"nope\";\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type '\"nope\"' is not assignable to type 'keyof Svc'.",
            }));
}

TEST(Checker, ElidesDefaultTypeArgumentsOfIterables) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "esnext"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "declare function g(): Iterable<number>;\n"
                               "const a: string = g();\n"
                               "function* h() { yield 1; return \"s\"; }\n"
                               "const b: number = h()[Symbol.iterator]();\n"
                               "declare const c: AsyncIterableIterator<string, number>;\n"
                               "const d: number = c;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'Iterable<number>' is not assignable to type 'string'.",
                "/.src/a.ts:2322:Type 'Generator<number, string, unknown>' is not assignable to type 'number'.",
                "/.src/a.ts:2322:Type 'AsyncIterableIterator<string, number>' is not assignable to type 'number'.",
            }));
}

TEST(Checker, ComparesConstructorVisibilities) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "class A { private constructor() {} }\n"
                               "class B { protected constructor() {} }\n"
                               "class C { constructor() {} }\n"
                               "let a: typeof A = C;\n"
                               "let b: typeof B = A;\n"
                               "let c: typeof C = B;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'typeof A' is not assignable to type 'typeof B'.\n"
                "  Cannot assign a 'private' constructor type to a 'protected' constructor type.",
                "/.src/a.ts:2322:Type 'typeof B' is not assignable to type 'typeof C'.\n"
                "  Cannot assign a 'protected' constructor type to a 'public' constructor type.",
            }));
}

TEST(Checker, ChecksDeclarationSpacesOfAliases) {
  // allowImportClausesToMergeWithTypes: an import clause merges with an exported interface of the same name.
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2015"}, {"module", "commonjs"}};
  auto result = compileFiles({{"/.src/b.ts", "export const zzz = 123;\nexport default zzz;\n"},
                              {"/.src/a.ts",
                               "export default interface zzz {\n"
                               "    x: string;\n"
                               "}\n"
                               "import zzz from \"./b\";\n"
                               "const x: zzz = { x: \"\" };\n"
                               "zzz;\n"
                               "export { zzz as default };\n"},
                              {"/.src/index.ts",
                               "import zzz from \"./a\";\n"
                               "const x: zzz = { x: \"\" };\n"
                               "zzz;\n"
                               "import originalZZZ from \"./b\";\n"
                               "originalZZZ;\n"
                               "const y: originalZZZ = x;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/index.ts:2749:'originalZZZ' refers to a value, but is being used as a type here. Did you mean "
                "'typeof originalZZZ'?",
            }));
}

TEST(Checker, InstantiatesContextualThisTypesOfObjectLiterals) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result =
      compileFiles({{"/.src/a.ts",
                     "type Opts<D, M> = { data: D; methods: M & ThisType<D & M> };\n"
                     "declare function make<D, M>(o: Opts<D, M>): D & M;\n"
                     "make({ data: { x: 1 }, methods: { m() { const s: string = this.x; return this.m(); } } });\n"}},
                   {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:7023:'m' implicitly has return type 'any' because it does not have a return type "
                "annotation and is referenced directly or indirectly in one of its return expressions.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'string'.",
            }));
}

TEST(Checker, ReadsReadonlinessOfDefinePropertyDeclarations) {
  TestConfiguration cfg = {
      {"strict", "true"}, {"target", "es2022"}, {"allowJs", "true"}, {"checkJs", "true"}, {"noEmit", "true"}};
  auto result = compileFiles({{"/.src/a.js",
                               "const o = {};\n"
                               "Object.defineProperty(o, \"a\", { value: 1 });\n"
                               "Object.defineProperty(o, \"b\", { value: 1, writable: true });\n"
                               "Object.defineProperty(o, \"c\", { get() { return 1; } });\n"
                               "o.a = 2;\n"
                               "o.b = 2;\n"
                               "o.c = 2;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.js:2540:Cannot assign to 'a' because it is a read-only property.",
                "/.src/a.js:2540:Cannot assign to 'c' because it is a read-only property.",
            }));
}

TEST(Checker, StripsInternalDeclarations) {
  TestConfiguration cfg = {
      {"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}, {"stripInternal", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "{ var hidden = 1; }\n"
                               "/** @internal */\n"
                               "export let a: typeof hidden = 1;\n"
                               "export let b: typeof hidden = 1;\n"
                               "export class C {\n"
                               "    constructor(/** @internal */ public p: typeof hidden, public q: typeof hidden) {}\n"
                               "}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(
      formatDiagnosticsWithChains(*result),
      (std::vector<std::string>{
          "/.src/a.ts:4025:Exported variable 'b' has or is using private name 'hidden'.",
          "/.src/a.ts:4063:Parameter 'p' of constructor from exported class has or is using private name 'hidden'.",
          "/.src/a.ts:4063:Parameter 'q' of constructor from exported class has or is using private name 'hidden'.",
      }));
}

TEST(Checker, ChecksAmbientEnumInitializersAndAsyncSuggestions) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "enum E { A = 1 }\n"
                               "declare const x = E.A;\n"
                               "declare const y = E[\"A\"];\n"
                               "declare const z = Math.PI;\n"
                               "const f: () => Promise<number> = () => 1;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:1254:A 'const' initializer in an ambient context must be a string or numeric literal or "
                "literal enum reference.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type 'Promise<number>'.",
            }));
}

TEST(Checker, SerializesClassExtendsExpressions) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "class B { x = 1; }\n"
                               "interface I { y: number }\n"
                               "function make<T>(t: T) { return B; }\n"
                               "export class C extends make<number>(1) implements I { y = 2; }\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, DeclaresExportedClassExpressions) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/b.ts",
                               "{ var hidden = 1; }\n"
                               "const K = class { p: typeof hidden = 1; };\n"
                               "export default (class { q: typeof hidden = 1; });\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/b.ts:4033:Property 'q' of exported interface has or is using private name 'hidden'.",
            }));
}

TEST(Checker, VisitsJSDocTypesInDeclarationEmit) {
  TestConfiguration cfg = {{"strict", "true"},  {"target", "es2022"},    {"allowJs", "true"},
                           {"checkJs", "true"}, {"declaration", "true"}, {"outDir", "/out"}};
  auto result = compileFiles(
      {{"/.src/a.js",
        "/** @param {?number} a @param {*} b @param {...string} c @param {{ x: number, y?: string }} d */\n"
        "export function f(a, b, d, ...c) { return a; }\n"}},
      {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{

                                                  }));
}

TEST(Checker, ReportsRelativeImportsUnsafeToRewrite) {
  TestConfiguration cfg = {{"strict", "true"},
                           {"target", "es2022"},
                           {"module", "esnext"},
                           {"moduleResolution", "bundler"},
                           {"rewriteRelativeImportExtensions", "true"}};
  auto result = compileFiles({{"/.src/b.ts", "export const x = 1;\n"},
                              {"/.src/dir.ts/index.ts", "export const y = 1;\n"},
                              {"/.src/a.ts",
                               "import { x } from \"./b.ts\";\n"
                               "import { y } from \"./dir.ts\";\n"
                               "export { x, y };\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{"/.src/a.ts:2876:This relative import path is unsafe to rewrite because it looks "
                                      "like a file name, but actually resolves to \"./dir.ts/index.ts\"."}));
}

TEST(Checker, TypesFunctionsFromJSDocTypeTags) {
  TestConfiguration cfg = {
      {"strict", "true"}, {"target", "es2022"}, {"allowJs", "true"}, {"checkJs", "true"}, {"noEmit", "true"}};
  auto result = compileFiles({{"/.src/a.js",
                               "/** @type {(a: string) => number} */\n"
                               "function f(a) { return a; }\n"
                               "/** @type {(a: string) => void} */\n"
                               "function h(a, b) {}\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{"/.src/a.js:2322:Type 'string' is not assignable to type 'number'.",
                                      "/.src/a.js:8030:A JSDoc '@type' tag on a function must have a signature with "
                                      "the correct number of arguments."}));
}

TEST(Checker, DeclarationEmitWritesLongNamesWithinTheLengthLimit) {
  // Twenty occurrences of a 6000-character name stay under the builder's TS7056 limit, so tsgo reports nothing.
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  std::string name(6000, 'N');
  std::string tuple;
  for (int i = 0; i < 20; i++) {
    tuple += (i == 0 ? "" : ", ") + name;
  }
  auto typeParameter =
      compileFiles({{"/.src/a.ts", "declare function make<" + name + ">(): [" + tuple + "];\n" + "export function f<" +
                                       name + ">() { return make<" + name + ">(); }\n"}},
                   {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(typeParameter->error, "");
  EXPECT_EQ(typeParameter->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*typeParameter), std::vector<std::string>{});
  auto alias =
      compileFiles({{"/.src/m.ts", "export interface I { x: number }\n"},
                    {"/.src/a.ts", "import { I as " + name + " } from \"./m\";\n" + "declare function make(): [" +
                                       tuple + "];\n" + "export const value = make();\n"}},
                   {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(alias->error, "");
  EXPECT_EQ(alias->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*alias), std::vector<std::string>{});
}

TEST(Checker, DeclarationEmitPaintsAssertionTypesOfMemberInitializers) {
  // tsgo copies `typeof internal` from p's initializer when it writes obj's type, so internal's annotation is emitted.
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "{ var hidden = 1; }\n"
                               "let internal: typeof hidden = 1;\n"
                               "const obj = { p: 1 as typeof internal };\n"
                               "export let value = obj;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:4025:Exported variable 'internal' has or is using private name 'hidden'."}));
}

TEST(Checker, DeclarationEmitPaintsAssertionTypesOfUnchangedInstantiatedMembers) {
  // Instantiating make leaves p's type unchanged, so tsgo still copies `typeof internal` from its initializer.
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "{ var hidden = [1]; }\n"
                               "let internal: typeof hidden = [1];\n"
                               "function make<T>(q: T) { return { p: [] as typeof internal, q }; }\n"
                               "export let value = make(0);\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:4025:Exported variable 'internal' has or is using private name 'hidden'."}));
}

TEST(Checker, DeclarationEmitPaintsSetterParameterTypes) {
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto result = compileFiles({{"/.src/a.ts",
                               "{ var hidden = \"\"; }\n"
                               "let internal: typeof hidden = \"\";\n"
                               "const obj = { get p(): number { return 1; }, set p(v: typeof internal) {} };\n"
                               "export let value = obj;\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result),
            (std::vector<std::string>{
                "/.src/a.ts:4025:Exported variable 'internal' has or is using private name 'hidden'."}));
}

TEST(Checker, DeclarationEmitChecksExpandoHostsAsTsgoDoes) {
  // tsgo resolves an expando host's annotations from the file scope, and checks only the expando declarator of its
  // variable statement; both verified at the pin.
  TestConfiguration cfg = {{"strict", "true"}, {"target", "es2022"}, {"module", "esnext"}, {"declaration", "true"}};
  auto check = [&](std::string text) {
    auto result = compileFiles({{"/.src/a.ts", std::move(text)}}, {}, &cfg, nullptr,
                               tspath::rootedDirectoryPathFromNormalized("/.src"), {});
    EXPECT_EQ(result->error, "");
    EXPECT_EQ(result->unported, std::vector<std::string>{});
    return formatDiagnosticsWithChains(*result);
  };
  EXPECT_EQ(
      check("{ var hidden = 1; }\ntype T = typeof hidden;\nexport function f<T>(x: T): T { return x; }\nf.p = 1;\n"),
      (std::vector<std::string>{"/.src/a.ts:4081:Exported type alias 'T' has or is using private name 'hidden'."}));
  EXPECT_EQ(check("{ var a = 1; }\nexport function f(a: number, b: typeof a) {}\nf.x = 1;\n"),
            (std::vector<std::string>{
                "/.src/a.ts:4078:Parameter 'b' of exported function has or is using private name 'a'."}));
  EXPECT_EQ(check("{ var hidden = 1; }\nexport const f = () => {}, v: typeof hidden = 1;\nf.x = 1;\n"),
            (std::vector<std::string>{}));
  EXPECT_EQ(check("{ var hidden = 1; }\nclass B { p: typeof hidden = 1; }\nfunction make() { return B; }\n"
                  "export default (class extends make() {});\n"),
            (std::vector<std::string>{}));
  EXPECT_EQ(check("function make() { return class { private p = 1; }; }\nexport default (class extends make() {});\n"),
            (std::vector<std::string>{}));
}

TEST(Checker, DeclarationEmitWritesRemappedJSDocNamesByType) {
  // tsgo writes `@type {String}` as `string` and does not name the local class String (verified at the pin).
  TestConfiguration cfg = {
      {"strict", "true"},  {"target", "es2022"},    {"module", "esnext"},           {"allowJs", "true"},
      {"checkJs", "true"}, {"declaration", "true"}, {"emitDeclarationOnly", "true"}};
  auto result = compileFiles({{"/.src/a.js",
                               "{ var hidden = 1; }\n"
                               "class String { /** @type {typeof hidden} */ p = 1; }\n"
                               "/** @type {String} */\n"
                               "export let s = \"\";\n"}},
                             {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(result->unported, std::vector<std::string>{});
  EXPECT_EQ(formatDiagnosticsWithChains(*result), (std::vector<std::string>{}));
}

TEST(CheckerStore, CrossFileParitySharesTypesKeepsVisitedExprsLocalAndPublishesPayloads) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
import { Box, Mapped, E, aliasVal, makePair, badExport } from "./b";
export const okBox: Box<number> = { value: 42 };
export const okMapped: Mapped<Box<number>> = { value: 7 };
export const okEnum: Extract<E, 1> = E.C;
export const badAssign: string = aliasVal;
export const callResult = makePair(1, "x");
export const badFromB: number = badExport;
)"},
      {"/.src/b.ts", R"(
export interface Box<T> { value: T; }
export type Mapped<T> = { [K in keyof T]: T[K] };
export enum E {
  A = 0,
  B = E.A.valueOf(),
  C = 1,
}
const rawVal = 123;
export { rawVal as aliasVal };
export function makePair<A, B>(a: A, b: B): [A, B] {
  return [a, b];
}
export const badExport: string = 999;
export type BadAlias = MissingType;
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto base = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(base->error, "");
  EXPECT_EQ(base->unported, std::vector<std::string>{});
  std::vector<std::string> expectedDiags = formatDiagnosticsWithChains(*base);
  ASSERT_FALSE(expectedDiags.empty());

  auto opts = std::make_shared<core::CompilerOptions>(*base->options);
  opts->checkers = 4;  // store mode must force single-checker pool until M4 step 4
  std::vector<tspath::RootedFilePath> rootNames;
  for (const auto& f : files) {
    rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
  }
  tsoptions::ParsedCommandLinePtr cmd = tsoptions::newParsedCommandLine(
      opts, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
  auto prog = compiler::Program::newProgram(compiler::ProgramOptions{
      .config = cmd, .singleThreaded = core::Tristate::False, .useStore = true, .host = base->host.get()});
  ASSERT_EQ(prog->checkerPool().checkerCount(), 1U);

  std::vector<ast::DiagnosticPtr> collected = prog->getProgramDiagnostics();
  std::ranges::move(prog->getSyntacticDiagnostics(nullptr), std::back_inserter(collected));
  std::ranges::move(prog->getGlobalDiagnostics(), std::back_inserter(collected));
  std::ranges::move(prog->getSemanticDiagnostics(nullptr), std::back_inserter(collected));
  collected = compiler::sortAndDeduplicateDiagnostics(std::move(collected));

  std::vector<std::string> gotDiags;
  for (const ast::DiagnosticPtr& d : collected) {
    std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
    gotDiags.push_back(prefix + ":" + std::to_string(d->code()) + ":" + formatChain(*d));
  }
  EXPECT_EQ(gotDiags, expectedDiags);

  // Verify ShareAll tables published committed entries for b.ts while KeepVisitedFileLocal kept a.ts's visited-only
  // call/expression entries out of shared storage.
  CheckerStore* store = prog->checkerStore();
  ASSERT_NE(store, nullptr);
  EXPECT_GE(store->stats().commits, 2U);
  EXPECT_GE(store->program().lastStored(), 2U);
  EXPECT_GT(store->program().diagnosticPayloadCount(), 0U);

  ast::SourceFile* fileA =
      prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/a.ts")));
  ast::SourceFile* fileB =
      prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/b.ts")));
  ASSERT_NE(fileA, nullptr);
  ASSERT_NE(fileB, nullptr);

  // b.ts exports Box (interface), Mapped (type alias), E (enum), makePair (function), badExport (value).
  ast::Symbol* symBox = fileB->symbol->exports()->get("Box");
  ast::Symbol* symMapped = fileB->symbol->exports()->get("Mapped");
  ast::Symbol* symEnum = fileB->symbol->exports()->get("E");
  ast::Symbol* symBadExport = fileB->symbol->exports()->get("badExport");
  ast::Symbol* symAliasVal = fileB->symbol->exports()->get("aliasVal");
  ASSERT_NE(symBox, nullptr);
  ASSERT_NE(symMapped, nullptr);
  ASSERT_NE(symEnum, nullptr);
  ASSERT_NE(symBadExport, nullptr);
  ASSERT_NE(symAliasVal, nullptr);

  EXPECT_NE(store::cellValue(store->declaredTypes().load(store->symbolKey(symBox).key)), 0U);
  EXPECT_NE(store::cellValue(store->declaredTypes().load(store->symbolKey(symEnum).key)), 0U);
  EXPECT_NE(store::cellValue(store->typeAliases().load(store->symbolKey(symMapped).key)), 0U);
  EXPECT_NE(store::cellValue(store->valueSymbolTypes().load(store->symbolKey(symBadExport).key)), 0U);
  EXPECT_NE(store::cellValue(store->aliasTargets().load(store->symbolKey(symAliasVal).key)), 0U);

  // a.ts's `makePair(1, "x")` call expression is checked only while visiting a.ts, so resolvedSignatures() stays local.
  ast::Node* callInit = nullptr;
  for (ast::Node* stmt : fileA->statements->nodes) {
    if (stmt->kind == ast::Kind::VariableStatement) {
      ast::Node* decl =
          stmt->asVariableStatement()->declarationList->asVariableDeclarationList()->declarations->nodes[0];
      if (decl->name()->text() == "callResult") {
        callInit = decl->initializer();
      }
    }
  }
  ASSERT_NE(callInit, nullptr);
  StoreKey callKey = store->nodeKey(callInit);
  ASSERT_TRUE(callKey.valid());
  EXPECT_EQ(store::cellValue(store->resolvedSignatures().load(callKey.key)), 0U);
}

TEST(Checker, AwaitingAUnionOfInvalidThenablesReportsInsteadOfCaching) {
  // Each constituent's awaited type is undefined, so the union's is too; that result is reported, not cached.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
declare const x: { kind: "a"; then(): void } | { kind: "b"; then(cb: string): void };
async function f() {
  await x;
  await x;
}
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto result = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  std::vector<std::string> diags = formatDiagnosticsWithChains(*result);
  ASSERT_EQ(diags.size(), 2U);
  for (const std::string& d : diags) {
    EXPECT_NE(d.find(":1320:"), std::string::npos) << d;
  }
}

TEST(CheckerStore, RunsOnThePreludeWithProgramWideIds) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
import { Box } from "./b";
export const box: Box<number> = { value: 1 };
export const bad: string = box.value;
)"},
      {"/.src/b.ts", R"(
export interface Box<T> { value: T; }
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto base = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(base->error, "");
  std::vector<std::string> expectedDiags = formatDiagnosticsWithChains(*base);
  ASSERT_EQ(expectedDiags.size(), 1U);

  std::vector<tspath::RootedFilePath> rootNames;
  for (const auto& f : files) {
    rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
  }
  tsoptions::ParsedCommandLinePtr cmd =
      tsoptions::newParsedCommandLine(std::make_shared<core::CompilerOptions>(*base->options), std::move(rootNames), {},
                                      tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
  auto prog = compiler::Program::newProgram(compiler::ProgramOptions{
      .config = cmd, .singleThreaded = core::Tristate::True, .useStore = true, .host = base->host.get()});
  std::vector<ast::DiagnosticPtr> semantic = prog->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(semantic.size(), 1U);
  EXPECT_EQ(semantic[0]->code(), 2322);

  // Every task starts from the frozen prelude, and the store names each prelude object by its own id.
  const CheckerPrelude* prelude = prog->checkerPrelude();
  ASSERT_NE(prelude, nullptr);
  CheckerStore* store = prog->checkerStore();
  ASSERT_NE(store, nullptr);
  ASSERT_FALSE(prelude->types().empty());
  for (Type* t : prelude->types()) {
    ASSERT_EQ(store->types().get(t->id), t);
  }
  for (Signature* sig : prelude->signatures()) {
    ASSERT_EQ(store->signatures().get(sig->id), sig);
  }

  // A type the task made gets a program-wide id after the prelude's, and the id resolves to it.
  ast::SourceFile* fileB =
      prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/b.ts")));
  ASSERT_NE(fileB, nullptr);
  ast::Symbol* symBox = fileB->symbol->exports()->get("Box");
  ASSERT_NE(symBox, nullptr);
  uint32_t boxId = store::cellValue(store->declaredTypes().load(store->symbolKey(symBox).key));
  ASSERT_NE(boxId, 0U);
  EXPECT_GT(boxId, prelude->typeCount());
  EXPECT_EQ(store->types().get(boxId)->symbol, symBox);
}

// A store-mode program over files compiled once with cfg. Tasks take files in turn or pull from a shared
// queue on separate threads. Zero tasks selects ordinary single-task mode.
struct StoreTaskProgram {
  std::unique_ptr<testutil::harnessutil::CompilationResult> base;
  std::unique_ptr<compiler::Program> program;

  StoreTaskProgram(const std::vector<testutil::harnessutil::TestFile>& files, const TestConfiguration& cfg, int tasks,
                   bool threaded = false, const std::vector<testutil::harnessutil::TestFile>& otherFiles = {}) {
    base = compileFiles(files, otherFiles, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
    std::vector<tspath::RootedFilePath> rootNames;
    for (const auto& f : files) {
      rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
    }
    tsoptions::ParsedCommandLinePtr cmd =
        tsoptions::newParsedCommandLine(std::make_shared<core::CompilerOptions>(*base->options), std::move(rootNames),
                                        {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
    program = compiler::Program::newProgram(compiler::ProgramOptions{.config = cmd,
                                                                     .singleThreaded = core::Tristate::True,
                                                                     .useStore = true,
                                                                     .storeTasks = tasks,
                                                                     .storeTaskThreads = threaded,
                                                                     .host = base->host.get()});
  }

  ast::SourceFile* file(std::string_view name) const {
    return program->getSourceFileByPath(
        program->pathKeyForFileName(tspath::rootedFilePathFromNormalized(std::string("/.src/") + std::string(name))));
  }

  // Run the second worker before the first without changing program order. A
  // file-specific diagnostics query would also change the order of the retry.
  void finishSecondFileFirst() const {
    ASSERT_TRUE(program->getGlobalDiagnostics().empty());
    auto tasks = program->checkerStore()->tasks();
    ASSERT_EQ(tasks.size(), 2U);
    tasks[1].second->checkStoreFile(file("b.ts"));
  }

  std::vector<std::string> semanticDiagnostics() const {
    std::vector<std::string> out;
    for (const ast::DiagnosticPtr& d : program->getSemanticDiagnostics(nullptr)) {
      out.push_back(d->file()->fileName().asString() + ":" + std::to_string(d->pos()) + ":" +
                    std::to_string(d->code()) + ":" + formatChain(*d));
    }
    return out;
  }
};

std::vector<std::string> storeTaskDiagnostics(const std::vector<testutil::harnessutil::TestFile>& files,
                                              const TestConfiguration& cfg, int tasks) {
  return StoreTaskProgram(files, cfg, tasks).semanticDiagnostics();
}

TEST(CheckerStore, RecursiveConditionalKeepsTheOuterResultAfterRechecking) {
  // The innermost Loop<unknown> returns never at the depth limit. The outer
  // call adds string. Both the first use and the next cache hit must see it.
  std::vector<testutil::harnessutil::TestFile> files = {{"/.src/a.ts", R"(
type Loop<T> = [T] extends [string] ? never : Loop<T> | string;
declare const first: Loop<unknown>;
declare const second: Loop<unknown>;
const a: never = first;
const b: number = second;
)"},
                                                        {"/.src/b.ts", "export const other = 1;\n"}};
  TestConfiguration cfg{{"strict", "true"}, {"noEmit", "true"}, {"skipLibCheck", "true"}};
  StoreTaskProgram store(files, cfg, 2, true);
  const std::vector<std::string> expected{"/.src/a.ts:5114:Instantiations of type 'Loop' appear infinitely circular.",
                                          "/.src/a.ts:2322:Type 'string' is not assignable to type 'never'.",
                                          "/.src/a.ts:2322:Type 'string' is not assignable to type 'number'."};
  EXPECT_EQ(formatDiagnosticsWithChains(*store.base), expected);
  std::vector<std::string> rechecked;
  for (const auto& d : store.program->getSemanticDiagnostics(nullptr)) {
    rechecked.push_back(d->file()->fileName().asString() + ":" + std::to_string(d->code()) + ":" + formatChain(*d));
  }
  EXPECT_TRUE(store.program->recheckedWithOneTask());
  EXPECT_EQ(rechecked, expected);
}

// Checks that the one error of a.ts names parts in this order, with one store task and with two.
void expectStoreErrorOrder(const std::string& text, std::initializer_list<std::string_view> parts) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", text},
      {"/.src/b.ts", "export const t: number = 2;\n"},
  };
  TestConfiguration cfg = {{"strict", "true"}, {"noEmit", "true"}, {"noErrorTruncation", "true"}};
  std::vector<std::string> one = storeTaskDiagnostics(files, cfg, 0);
  ASSERT_EQ(one.size(), 1U);
  size_t last = 0;
  for (std::string_view part : parts) {
    size_t at = one[0].find(part);
    ASSERT_NE(at, std::string::npos) << part << " in " << one[0];
    EXPECT_GT(at, last) << part << " in " << one[0];
    last = at;
  }
  EXPECT_EQ(storeTaskDiagnostics(files, cfg, 2), one);
}

TEST(CheckerStore, SpreadUnionsKeepTheOrderTheirTypesWereMadeIn) {
  // The six object types share the literal's symbol, so tsgo's error lists them in the order spreading made them: by
  // the first union's constituents, then the second's.
  expectStoreErrorOrder(
      "declare const u: { k: 'c'; z: number } | { k: 'a'; y: number } | { k: 'b'; x: number };\n"
      "declare const v: { p: number } | { p: string };\n"
      "export const s: null = { ...u, ...v, id: 1 };\n",
      {"z: number; p: number", "z: number; p: string", "y: number; p: number", "y: number; p: string",
       "x: number; p: number", "x: number; p: string"});
}

TEST(CheckerStore, InstantiatedSpreadUnionsKeepTheirOrder) {
  // The constituents nest to different depths, which must not decide the order of their instances.
  expectStoreErrorOrder(
      "interface Box<T> { b: T }\n"
      "function f<T>(u: { k: 'c'; v: Box<T> } | { k: 'a'; v: Box<Box<Box<T>>> } | { k: 'b'; v: T }) {\n"
      "  return { ...u, z: 1 };\n"
      "}\n"
      "export const s: null = f<string>(null!);\n",
      {"k: \"c\"", "k: \"a\"", "k: \"b\""});
}

TEST(CheckerStore, TasksNestMoreClaimsThanOneChunkHolds) {
  // Each call's signature is claimed while its argument is checked, so 5,000 nested calls nest 5,000 claims, more than
  // the first chunk of the claim registry holds.
  std::string nested = "0";
  for (int i = 0; i < 5000; i++) {
    nested = "f(" + nested + ")";
  }
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "declare const f: any;\nexport const x: string = " + nested + ";\nexport const y: string = 1;\n"},
      {"/.src/b.ts", "export const z: number = 2;\n"},
  };
  TestConfiguration cfg = {{"strict", "true"}, {"noEmit", "true"}};
  std::vector<std::string> one;
  std::vector<std::string> two;
  core::callWithStack(core::goMaxStackSize, [&] {
    one = storeTaskDiagnostics(files, cfg, 0);
    two = storeTaskDiagnostics(files, cfg, 2);
  });
  ASSERT_EQ(one.size(), 1U);
  EXPECT_EQ(two, one);
}

TEST(CheckerStore, SeveralTasksShareTypesAndLinksAcrossFiles) {
  // Each file goes to the next task in turn, so every type, alias and instantiated member crosses between tasks.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
export type Level = "debug" | "info" | "warn";
export type Pair<K extends string, V> = Record<K, V>;
export class Box<T> {
  private readonly _hidden = 1;
  constructor(public value: T) {}
  get(): T { return this.value; }
  peek() { return () => this._hidden; }
}
)"},
      {"/.src/b.ts", R"(
import { Level, Pair, Box } from "./a";
export const level: Level = "info";
export const pair: Pair<"a" | "b", number> = { a: 1, b: 2 };
export const text: string = new Box<string>("x").get();
export const peek = new Box(1).peek();
export const bad: number = level;
)"},
      {"/.src/c.ts", R"(
import { Box, Level } from "./a";
export const levels: Level[] = ["debug", "warn"];
export const box = new Box<Level>("warn");
export const wrong: Box<number> = box;
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}, {"nounusedlocals", "true"}};
  std::vector<std::string> oneTask = storeTaskDiagnostics(files, cfg, 0);
  ASSERT_EQ(oneTask.size(), 2U);  // bad: Level is not number; wrong: Box<Level> is not Box<number>
  EXPECT_EQ(storeTaskDiagnostics(files, cfg, 2), oneTask);
  EXPECT_EQ(storeTaskDiagnostics(files, cfg, 3), oneTask);
  StoreTaskProgram threaded(files, cfg, 3, true);
  EXPECT_EQ(threaded.semanticDiagnostics(), oneTask);
  EXPECT_NE(&threaded.program->getTypeCheckerForFile(threaded.file("b.ts")),
            &threaded.program->getTypeCheckerForFile(threaded.file("c.ts")));
}

TEST(CheckerStore, SkippedFilesNeedNoChecker) {
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"skipLibCheck", "true"}, {"noEmit", "true"}};
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/lib.d.ts", "declare const text: string;\n"},
      {"/.src/a.ts", "const n: number = text;\n"},
  };
  for (size_t count : {1U, 2U}) {
    if (count == 2) {
      files.push_back({"/.src/b.ts", "const s: string = text;\n"});
    }
    StoreTaskProgram store(files, cfg, 8, true);
    // The number of available threads can be smaller than the number of tasks.
    tbb::task_arena arena(1);
    auto errors = arena.execute([&] { return store.program->getSemanticDiagnostics(nullptr); });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0]->code(), 2322);
    EXPECT_EQ(errors[0]->file(), store.file("a.ts"));
    ASSERT_NE(store.program->checkerStore(), nullptr);
    EXPECT_EQ(store.program->checkerStore()->taskCount(), count);
  }
}

TEST(CheckerStore, ThreadedTasksKeepDiagnosticsForQueuedFiles) {
  // The first two files supply the shared types. Later files both look up and enumerate the same inherited
  // members and use a type-only re-export as a value, directly and through a namespace.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/types.ts", R"(
export interface Base<T> { value: T }
export interface Box<T> extends Base<T> { next?: Box<T> }
export declare class Item {}
)"},
      {"/.src/alias.ts", R"(
export type * from "./types";
)"},
      {"/.src/lookup.ts", R"(
import { Box } from "./alias";
export declare const box: Box<string>;
export const bad: number = box.value;
)"},
      {"/.src/enumerate.ts", R"(
import { Box, Item } from "./alias";
export const copy = (box: Box<string>) => ({ ...box });
export function reader() { return (box: Box<string>) => box.value; }
export const item = new Item();
)"},
      {"/.src/consumer.ts", R"(
import { box } from "./lookup";
import { copy, reader } from "./enumerate";
export const good: string = reader()(box);
export const wrong: boolean = copy(box).value;
)"},
      {"/.src/tail.ts", R"(
import * as types from "./alias";
export const another = new types.Item();
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"skipLibCheck", "true"}, {"noEmit", "true"}};
  StoreTaskProgram single(files, cfg, 0);
  std::vector<int32_t> codes;
  for (const ast::DiagnosticPtr& d : single.program->getSemanticDiagnostics(nullptr)) {
    codes.push_back(d->code());
  }
  EXPECT_EQ(codes, (std::vector<int32_t>{2322, 1362, 2322, 2339}));
  auto expected = single.semanticDiagnostics();
  StoreTaskProgram threaded(files, cfg, 2, true);
  EXPECT_EQ(threaded.semanticDiagnostics(), expected);
  // A later request for one queued file must still reach the checker that handled it.
  ast::SourceFile* file = threaded.file("enumerate.ts");
  auto diagnostics = threaded.program->getSemanticDiagnostics(file);
  ASSERT_EQ(diagnostics.size(), 1U);
  EXPECT_EQ(diagnostics[0]->file(), file);
  EXPECT_EQ(diagnostics[0]->code(), 1362);
}

TEST(CheckerStore, ThreadedTasksCheckTheRequestedFileFirst) {
  // The first await reports the cycle. Checking the other file reuses the cached awaited type.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
type S = string | Promise<S>;
declare const p: Promise<S>;
async function a() { const x: number = await p; }
)"},
      {"/.src/b.ts", R"(
declare const s: S;
async function b() { const y: number = await s; }
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "esnext"}, {"noEmit", "true"}};
  StoreTaskProgram threaded(files, cfg, 4, true);
  ast::SourceFile* b = threaded.file("b.ts");
  auto first = threaded.program->getSemanticDiagnostics(b);
  ASSERT_EQ(first.size(), 2U);
  EXPECT_EQ(first[0]->code(), 2322);
  EXPECT_EQ(first[1]->code(), 1062);
  EXPECT_EQ(first[1]->file(), b);
  auto second = threaded.program->getSemanticDiagnostics(threaded.file("a.ts"));
  ASSERT_EQ(second.size(), 1U);
  EXPECT_EQ(second[0]->code(), 2322);
}

TEST(CheckerStore, ATypeAnotherTaskPublishedStillHasItsArgumentsChecked) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/types.ts", R"(
interface Constrained<T extends { a: string }> { value: T }
export interface Holder<State> { field: Constrained<State> }
)"},
      {"/.src/user.ts", R"(
import { Holder } from "./types";
declare const holder: Holder<number>;
export const field = holder.field;
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noEmit", "true"}};
  StoreTaskProgram store(files, cfg, 0);
  // Checking user.ts resolves the type of Constrained<State>. Its results are never committed, so checking types.ts
  // next finds what a task finds while another one is still checking user.ts.
  store.program->getTypeChecker().checkSourceFileDiscarded(store.file("user.ts"), false);
  auto diagnostics = store.program->getSemanticDiagnostics(store.file("types.ts"));
  ASSERT_EQ(diagnostics.size(), 1U);
  EXPECT_EQ(diagnostics[0]->code(), 2344);
}

TEST(CheckerStore, MissingPropertyErrorsFollowTheFirstQuery) {
  // If b.ts goes first, printing Obj checks a.ts's arrow and queues another callback.
  // tsgo discards this callback and the cached type prevents checking the arrow twice.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
export const Obj = { Updaters: { Template: { commit: (v: number) => Obj.Updaters.Core.commit(v) } } };
)"},
      {"/.src/b.ts", R"(
import { Obj } from "./a";
export const x = Obj.Updaters.Core.simpleModal;
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noEmit", "true"}};
  for (const char* first : {"a.ts", "b.ts"}) {
    for (int tasks : {0, 2}) {
      StoreTaskProgram store(files, cfg, tasks, true);
      auto initial = store.program->getSemanticDiagnostics(store.file(first));
      ASSERT_EQ(initial.size(), 1U);
      EXPECT_EQ(initial[0]->code(), 2339);
      auto all = store.program->getSemanticDiagnostics(nullptr);
      ASSERT_EQ(all.size(), std::string_view(first) == "b.ts" ? 1U : 2U) << "after " << first;
      EXPECT_EQ(all.back()->file(), store.file("b.ts"));
      EXPECT_EQ(all.back()->code(), 2339);
    }
  }
}

TEST(CheckerStore, NestingFollowsTheCreationOrderWithinEachFile) {
  // Resolving the properties creates the inner array after the outer one. Height alone
  // says it is older. That changes the variance of Data and adds a spurious error.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
type Data<T> = { first: { second: { third: T[] }[] }[] };
declare const x: Data<number>;
const y: Data<boolean> = x;
)"},
      {"/.src/b.ts", "export const other = 0;\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "esnext"}, {"skipLibCheck", "true"}, {"noEmit", "true"}};
  StoreTaskProgram store(files, cfg, 2, true);
  EXPECT_TRUE(store.semanticDiagnostics().empty());
  EXPECT_FALSE(store.program->recheckedWithOneTask());
}

TestConfiguration storeInferenceOptions() {
  return {{"strict", "true"},
          {"target", "esnext"},
          {"moduleDetection", "legacy"},
          {"skipLibCheck", "true"},
          {"noEmit", "true"}};
}

void expectUnknownStoreResult(const std::string& declarations, const std::string& call) {
  std::vector<testutil::harnessutil::TestFile> files = {{"/.src/a.ts", declarations}, {"/.src/b.ts", call}};
  auto cfg = storeInferenceOptions();
  for (bool threaded : {false, true}) {
    StoreTaskProgram store(files, cfg, 2, threaded);
    auto errors = store.program->getSemanticDiagnostics(nullptr);
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0]->file(), store.file("b.ts"));
    EXPECT_EQ(errors[0]->code(), 2571);
  }
}

TEST(CheckerStore, NestedReferencesKeepTheInferenceCutoffAcrossFiles) {
  // Reading the properties first materializes both boxes in a different task. The inner one
  // is newer even though its type is shorter. Inferring past it would incorrectly find label.
  const std::string data = R"(
interface Box<T> { value: T }
type Rows<T> = { rows: Box<T> };
type Cells<T> = { cells: Box<T> };
declare const data: Rows<Cells<{ label: string }>>;
const seen = data.rows.value.cells.value;
)";
  const std::string row = "type Row<T> = { rows: Box<{ cells: Box<T> }> };\n";
  const std::string call = "const p = first(data).label;\n";
  expectUnknownStoreResult(data, row + "declare function first<T>(x: Row<T>): T;\n" + call);
  // If a.ts reads both sides, neither side looks newer to b.ts.
  expectUnknownStoreResult(data + row + "function first<T>(x: Row<T>): T { return x.rows.value.cells.value; }\n", call);
}

TEST(CheckerStore, GenericReferencesCanRepeatAtDifferentDepths) {
  // On the source side Box repeats at cells. On the target side Cell first
  // repeats at entry. Together they stop inference before it reaches T.
  expectUnknownStoreResult(R"(
interface Box<T> { value: T }
interface Cell<T> { value: T }
type Rows<T> = { rows: Box<T> };
type Cells<T> = { cells: Box<T> };
type End<T> = { entry: Box<T> };
declare const data: Rows<Cells<End<{ label: string }>>>;
const seen = data.rows.value.cells.value.entry.value;
)",
                           R"(
type View<T> = { rows: Box<T> };
type Inner<T> = { cells: Cell<T> };
type Entry<T> = { entry: Cell<T> };
declare function first<T>(x: View<Inner<Entry<T>>>): T;
const result = first(data).label;
)");
}

TEST(CheckerStore, OneRepeatedReferenceCanDecideTheCutoff) {
  // Same is its own value. Only the order of the two boxes can change.
  expectUnknownStoreResult(R"(
interface Same { rows: Same; cells: Same; value: Same; label: string }
interface Box<T> { value: T }
type Rows<T> = { rows: Box<T> };
type Cells<T> = { cells: Box<T> };
declare const data: Same;
function first<T>(x: Rows<Cells<T>>): T { return x.rows.value.cells.value; }
)",
                           "const result = first(data).label;\n");
}

TEST(CheckerStore, AMappedTypeCanRepeatAnEarlierReference) {
  expectUnknownStoreResult(R"(
interface Data { rows: Data; cells: Data; value: Data; label: string }
interface Box<T> { value: T }
type Rows<T> = { rows: Readonly<Box<T>> };
type Cells<T> = { cells: { [K in keyof Box<T>]: Box<T>[K] } };
declare const data: Data;
function first<T>(x: Rows<Cells<T>>): T { return x.rows.value.cells.value; }
)",
                           "const result = first(data).label;\n");
}

TEST(CheckerStore, TheFirstReadOfAMethodCanDecideTheCutoff) {
  // Reading the inner get first lets inference reach Item. Reading the
  // outer get first stops at unknown. Both declarations can be methods or
  // properties whose type is a function.
  auto cfg = storeInferenceOptions();
  for (const std::string member : {"get(): T", "get: () => T"}) {
    std::vector<testutil::harnessutil::TestFile> files = {
        {"/.src/a.ts", "interface Holder<T> { " + member + " }\ninterface Other<T> { " + member + R"( }
interface Item { label: string }
declare const data: Holder<Holder<Item>>;
declare function first<T>(x: Other<Other<T>>): T;
declare const peek: Holder<Item>["get"];
)"},
        {"/.src/b.ts", "const label = first(data).label;\n"}};
    for (bool threaded : {false, true}) {
      StoreTaskProgram store(files, cfg, 2, threaded);
      EXPECT_TRUE(store.semanticDiagnostics().empty());
    }
    StoreTaskProgram queried(files, cfg, 2);
    auto errors = queried.program->getSemanticDiagnostics(queried.file("b.ts"));
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0]->code(), 2571);
    EXPECT_FALSE(queried.program->recheckedWithOneTask());
  }
}

TEST(CheckerStore, ACachedAliasCanHideTheFirstReadOfAMethod) {
  auto cfg = storeInferenceOptions();
  for (const std::string member : {"get(): T", "get: () => T"}) {
    for (const std::string alias : {R"(type Peek = Holder<Item>["get"];)",
                                    "type Result<T> = T extends { get(): infer V } ? V : never;\n"
                                    "type Peek = Result<Holder<Item>>;"}) {
      SCOPED_TRACE(member + " " + alias);
      // In program order Peek creates the inner method first. If b.ts
      // finishes first, the call sees the outer method first, then the
      // declaration of y fills the alias cache before a.ts reads it.
      std::vector<testutil::harnessutil::TestFile> files = {
          {"/.src/a.ts", "interface Holder<T> { " + member + " }\ninterface Other<T> { " + member + R"( }
interface Item { label: string }
declare const data: Holder<Holder<Item>>;
declare function first<T>(x: Other<Other<T>>): T;
)" + alias},
          {"/.src/b.ts", "const label = first(data).label;\ndeclare const y: Peek;\n"}};
      auto expected = storeTaskDiagnostics(files, cfg, 1);
      ASSERT_TRUE(expected.empty());
      StoreTaskProgram store(files, cfg, 2);
      store.finishSecondFileFirst();
      EXPECT_EQ(store.semanticDiagnostics(), expected);
    }
  }
}

TEST(CheckerStore, ACachedCallCanHideTheFirstReadOfAMethod) {
  // Reading lookup first checks take(inner). In the opposite order first()
  // has already compared the methods by the time a.ts sees the cached Item.
  std::vector<testutil::harnessutil::TestFile> files = {{"/.src/a.ts", "const x = lookup;\n"}, {"/.src/b.ts", R"(
interface Holder<T> { get(): T }
interface Other<T> { get(): T }
interface Item { label: string }
declare const data: Holder<Holder<Item>>;
declare const inner: Holder<Item>;
declare function first<T>(x: Other<Other<T>>): T;
declare function take<T>(x: Other<T>): T;
const label = first(data).label;
const lookup = take(inner);
)"}};
  auto cfg = storeInferenceOptions();
  auto expected = storeTaskDiagnostics(files, cfg, 1);
  ASSERT_TRUE(expected.empty());
  StoreTaskProgram store(files, cfg, 2);
  store.finishSecondFileFirst();
  EXPECT_EQ(store.semanticDiagnostics(), expected);
}

TEST(CheckerStore, AConditionalCanReadAMethodWithoutReturningIt) {
  // Lookup<Item> creates the inner get before first() reaches the outer get.
  // A hit on the alias cache returns Item, with no record of that method.
  auto cfg = storeInferenceOptions();
  for (const std::string member : {"get(): T", "get: () => T"}) {
    std::vector<testutil::harnessutil::TestFile> files = {
        {"/.src/a.ts", "interface Holder<T> { " + member + " }\ninterface Other<T> { " + member + R"( }
interface Item { label: string }
declare const data: Holder<Holder<Item>>;
declare function first<T>(x: Other<Other<T>>): T;
type Read<V> = V extends unknown ? Holder<V>["get"] : never;
type Lookup<V> = V extends unknown ? Read<V> extends () => unknown ? V : never : never;
type Peek = Lookup<Item>;
)"},
        {"/.src/b.ts", "const label = first(data).label;\n"}};
    for (bool threaded : {false, true}) {
      StoreTaskProgram store(files, cfg, 2, threaded);
      EXPECT_TRUE(store.semanticDiagnostics().empty());
    }
    StoreTaskProgram queried(files, cfg, 2);
    auto errors = queried.program->getSemanticDiagnostics(queried.file("b.ts"));
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0]->code(), 2571);
  }
}

TEST(CheckerStore, AnIntersectionCanRepeatAReference) {
  // View repeats unchanged. On the other side the repeated Box is part of
  // the intersection, even when only the first property has an extra field.
  for (std::string extra : {" & { note?: string }", ""}) {
    expectUnknownStoreResult(R"(
interface Item { label: string }
interface Box<T> { value: T }
type Rows<T> = { rows: Box<T> & { note?: string } };
type Cells<T> = { cells: Box<T>)" +
                                 extra + R"( };
declare const data: Rows<Cells<Item>>;
const seen = data.rows.value.cells.value;
)",
                             R"(
declare const other: Box<Item>;
interface View<T> { rows?: View<T>; cells?: View<T>; value?: View<T>; label?: T }
declare function first<T>(x: View<T>): T;
const x = first(data).toLowerCase();
)");
  }
}

TEST(CheckerStore, AThirdReferenceCanBeTheFirstToExpand) {
  // The first wrap creates the inner box before the outer one. The
  // property read then creates Box<Item>, so only the third box is newer.
  expectUnknownStoreResult(R"(
interface Item { label: string }
interface Box<T> { value: T }
declare function wrap<T>(x: T): Box<T>;
type Cells<T> = { cell: Box<T> };
declare const data: Cells<Item>;
const root = wrap(wrap(data));
const seen = root.value.value.cell.value;
)",
                           R"(
interface View<T> { value?: View<T>; cell?: View<T>; label?: T }
declare function first<T>(x: View<T>): T;
const result = first(root).toLowerCase();
)");
}

TEST(CheckerStore, AnAnnotationCanHideARepeatedReference) {
  // In file order the property read makes both boxes by instantiating Rows and
  // Cells. If b.ts wins, one box instead gets the annotation's recursion identity.
  const std::string data = R"(
interface Box<T> { value: T }
interface Item { label: string }
declare const data: Rows<Cells<Item>>;
const seen = data.rows.value.cells.value;
)";
  const std::string use = R"(
type Row<T> = { rows: Box<{ cells: Box<T> }> };
declare function first<T>(x: Row<T>): T;
const label = first(data).label;
)";
  auto cfg = storeInferenceOptions();
  for (const auto& [box, type] : std::vector<std::pair<std::string, std::string>>{
           {"Box<T>", "Box<Item>"}, {"Box<T>", "Box<Cells<Item>>"}, {"Readonly<Box<T>>", "Box<Item>"}}) {
    const std::string declarations =
        "type Rows<T> = { rows: " + box + " };\ntype Cells<T> = { cells: " + box + " };\n" + data;
    std::vector<testutil::harnessutil::TestFile> files = {{"/.src/a.ts", declarations},
                                                          {"/.src/b.ts", "declare const other: " + type + ";\n" + use}};
    // A file query forces the other order without depending on thread scheduling.
    StoreTaskProgram queried(files, cfg, 2);
    EXPECT_TRUE(queried.program->getSemanticDiagnostics(queried.file("b.ts")).empty());
    EXPECT_TRUE(queried.program->recheckedWithOneTask());

    StoreTaskProgram store(files, cfg, 2, true);
    auto errors = store.program->getSemanticDiagnostics(nullptr);
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0]->file(), store.file("b.ts"));
    EXPECT_EQ(errors[0]->code(), 2571);
  }
}

TEST(CheckerStore, AnInferredExportDependsOnAnEarlierPropertyRead) {
  // b.ts infers the type, but only c.ts reports an error. Rechecking just
  // those two files would miss the property read in a.ts that makes the
  // inner Box newer than the outer one and stops inference at unknown.
  const std::string declarations = R"(
export interface Box<T> { value: T }
export interface Item { label: string }
type Rows<T> = { rows: Box<T> };
type Cells<T> = { cells: Box<T> };
export declare const data: Rows<Cells<Item>>;
)";
  auto cfg = storeInferenceOptions();
  for (bool read : {false, true}) {
    std::vector<testutil::harnessutil::TestFile> files = {
        {"/.src/a.ts", declarations + (read ? "const seen = data.rows.value.cells.value;\n" : "")},
        {"/.src/b.ts", R"(
import { Box, Item, data } from "./a";
declare const other: Box<Item>;
type Row<T> = { rows: Box<{ cells: Box<T> }> };
declare function first<T>(x: Row<T>): T;
export const inferred = first(data);
)"},
        {"/.src/c.ts", "import { inferred } from './b';\nconst label = inferred.label;\n"}};
    for (bool threaded : {false, true}) {
      StoreTaskProgram store(files, cfg, 2, threaded);
      auto errors = store.program->getSemanticDiagnostics(nullptr);
      if (read) {
        ASSERT_EQ(errors.size(), 1U);
        EXPECT_EQ(errors[0]->file(), store.file("c.ts"));
        EXPECT_EQ(errors[0]->code(), 18046);
      } else {
        EXPECT_TRUE(errors.empty());
      }
    }
  }
}

TEST(CheckerStore, AnEarlierImporterCanInstantiateTheOuterReferenceFirst) {
  const std::string check = R"(
interface Box<T> { value: T }
declare function wrap<T>(x: T): Box<T>;
const first = wrap(String(1));
type Fn = () => Box<string>;
declare const fn: Fn;
export const outer = wrap(fn);
declare function select<U>(): <T>(x: Box<() => Box<T>>) => T | U;
select<never>()(outer).toUpperCase();
)";
  auto cfg = storeInferenceOptions();
  // An unrelated earlier file cannot name the local function type. A later
  // re-export alone doesn't change that.
  StoreTaskProgram independent({{"/.src/a.ts", "export const a = 1;\n"},
                                {"/.src/b.ts", check},
                                {"/.src/c.ts", "export { outer } from './b';\n"}},
                               cfg, 3);
  EXPECT_TRUE(independent.program->getSemanticDiagnostics(independent.file("b.ts")).empty());
  EXPECT_FALSE(independent.program->recheckedWithOneTask());

  // A UMD export can expose the same value without an import edge.
  StoreTaskProgram global({{"/.src/a.ts", "const read = Api.outer.value;\n"},
                           {"/.src/b.ts", check},
                           {"/.src/c.d.ts", "export as namespace Api;\nexport { outer } from './b';\n"}},
                          cfg, 3);
  EXPECT_TRUE(global.program->getSemanticDiagnostics(global.file("b.ts")).empty());
  EXPECT_TRUE(global.program->recheckedWithOneTask());

  // With noResolve both files are roots. The import still resolves to b.ts
  // but doesn't appear among the reasons b.ts was included.
  auto explicitRoots = cfg;
  explicitRoots["noResolve"] = "true";
  std::vector<testutil::harnessutil::TestFile> roots = {
      {"/.src/a.ts", "import { outer } from './b'; export const foo = outer.value;\n"}, {"/.src/b.ts", check}};
  auto expected = storeTaskDiagnostics(roots, explicitRoots, 1);
  ASSERT_EQ(expected.size(), 1U);
  EXPECT_NE(expected[0].find(":2571:"), std::string::npos);
  StoreTaskProgram listed(roots, explicitRoots, 2);
  listed.finishSecondFileFirst();
  EXPECT_EQ(listed.semanticDiagnostics(), expected);

  // The earlier file imports a second copy of the same package. Its import
  // reason is on the redirected path, but it reads the first copy's outer.
  const std::string package = R"({"name":"pkg","version":"1.0.0","types":"index.ts"})";
  const std::string index = "import '../../nested/b';\n" + check;
  StoreTaskProgram redirected({{"/.src/a.ts", "import 'pkg';\n"}}, cfg, 2, false,
                              {{"/.src/node_modules/pkg/package.json", package},
                               {"/.src/node_modules/pkg/index.ts", index},
                               {"/.src/nested/b.ts", "import { outer } from 'pkg'; export const foo = outer.value;\n"},
                               {"/.src/nested/node_modules/pkg/package.json", package},
                               {"/.src/nested/node_modules/pkg/index.ts", index}});
  auto* canonical = redirected.file("node_modules/pkg/index.ts");
  ASSERT_NE(canonical, nullptr);
  ASSERT_EQ(redirected.file("nested/node_modules/pkg/index.ts"), canonical);
  ASSERT_TRUE(redirected.program->getGlobalDiagnostics().empty());
  auto tasks = redirected.program->checkerStore()->tasks();
  ASSERT_EQ(tasks.size(), 2U);
  tasks[1].second->checkStoreFile(canonical);
  auto packageErrors = redirected.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(packageErrors.size(), 1U);
  EXPECT_EQ(packageErrors[0]->file(), canonical);
  EXPECT_EQ(packageErrors[0]->code(), 2571);

  // Now the re-export completes an import cycle. The use in b.ts comes before
  // the body of a.ts, so checking a.ts first would lose the unknown error.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "import './b';\n" + check},
      {"/.src/b.ts", "import { outer } from './c'; export const foo = outer.value;\n"},
      {"/.src/c.ts", "export { outer } from './a';\n"}};
  StoreTaskProgram queried(files, cfg, 3);
  EXPECT_TRUE(queried.program->getSemanticDiagnostics(queried.file("a.ts")).empty());
  EXPECT_TRUE(queried.program->recheckedWithOneTask());
  StoreTaskProgram store(files, cfg, 3, true);
  auto errors = store.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_EQ(errors[0]->file(), store.file("a.ts"));
  EXPECT_EQ(errors[0]->code(), 2571);
}

void expectParallelAssignmentError(const std::string& declarations, const std::string& call) {
  std::vector<testutil::harnessutil::TestFile> files = {{"/.src/a.ts", declarations}, {"/.src/b.ts", call}};
  auto cfg = storeInferenceOptions();
  StoreTaskProgram store(files, cfg, 2);
  auto errors = store.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_EQ(errors[0]->file(), store.file("b.ts"));
  EXPECT_EQ(errors[0]->code(), 2322);
  EXPECT_FALSE(store.program->recheckedWithOneTask());
}

TEST(CheckerStore, OneRepeatingSideCannotCutAComparisonShort) {
  // The target repeats three times, but the source reaches a number.
  expectParallelAssignmentError(R"(
interface Link { child: Link }
interface First { child: Second }
interface Second { child: Third }
interface Third { child: number }
declare const input: First;
)",
                                "const output: Link = input;\n");
}

TEST(CheckerStore, RecursiveConditionalConstraintsKeepTheParallelResult) {
  // The two conditional types and the union always lead back to each other.
  expectParallelAssignmentError(R"(
type A<T> = {} extends T ? B<T> : number;
type B<T> = {} extends T ? A<T> : never;
)",
                                "function f<T>(x: A<T>) { const y: never = x; }\n");
}

TEST(CheckerStore, InferredConstraintCanReferDirectlyToItself) {
  // Finding the constraint of U asks for the base constraint of U again
  // while forming U & string. Only the first parameter has a constraint.
  expectParallelAssignmentError(R"(
type Optional<Tag extends number, T> = [T] | (T & string);
type Match<T> = T extends Optional<0, (infer U)> ? U : never;
)",
                                "function f<T>(x: Match<T>) { const y: never = x; }\n");
}

TEST(CheckerStore, AnInferredParameterCanInheritARecursiveConstraint) {
  // Another file can instantiate the alias while the checker is still
  // resolving the constraint of U. The circular result alone can lose TS2344.
  StoreTaskProgram store({{"/.src/a.ts", R"(
type Optional<Tag, T extends [T]> = [T] | (T & string);
type Match<T> = T extends Optional<0, (infer U)> ? U : never;
)"},
                          {"/.src/b.ts", "declare const x: Match<1>;\n"}},
                         storeInferenceOptions(), 2);
  auto errors = store.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_EQ(errors[0]->file(), store.file("a.ts"));
  EXPECT_EQ(errors[0]->code(), 2344);
  EXPECT_TRUE(store.program->recheckedWithOneTask());
}

TEST(CheckerStore, StaticFactoryMethodsKeepTheSubclass) {
  // Each method adds a constructor in front of the same class. Comparing
  // the methods to themselves cannot change which subclass T denotes.
  expectParallelAssignmentError(R"(
declare class Base {
    static first<T extends Base>(this: { new(): T } & typeof Base): T;
    static second<T extends Base>(this: { new(): T } & typeof Base): T;
}
declare class Child extends Base { field: string }
)",
                                "const y: number = Child.first().field;\n");
}

TEST(CheckerStore, AliasCandidateNeedsConfirmationInTheSameDirection) {
  // Calling use measures how Leaf uses its parameter. With just write,
  // the recursive alias and the write member both infer from a parameter.
  // Adding a readable value puts the alias candidate on the other list.
  for (bool readable : {false, true}) {
    std::string declarations = R"(
type Parent<T> = { leaves: Leaf<T>[]; write: (v: T) => void };
type Leaf<T> = Parent<T> & { kind: 1; )";
    if (readable) {
      declarations += "value: T";
    }
    declarations += R"( };
type Branch<T> = Parent<T> & { kind: 2 };
declare function make<T>(): Branch<T>;
declare const leaf: Leaf<1>;
declare function use<T>(v: Leaf<T>): T;
)";
    std::vector<testutil::harnessutil::TestFile> files = {{"/.src/a.ts", declarations}, {"/.src/b.ts", R"(
use(leaf);
function f<X>() {
    let t: Branch<X> | undefined;
    t = make();
    const fail: never = t;
}
)"}};
    StoreTaskProgram store(files, storeInferenceOptions(), 2);
    auto errors = store.program->getSemanticDiagnostics(nullptr);
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0]->code(), 2322);
    EXPECT_EQ(errors[0]->file(), store.file("b.ts"));
    EXPECT_EQ(store.program->recheckedWithOneTask(), readable);
  }
}

TEST(CheckerStore, RepeatedArrayCandidatesKeepTheParallelResult) {
  // Comparing the array methods visits concat's nested ConcatArray<Item> and
  // Item | ConcatArray<Item>. Both lead back to the same map result.
  expectParallelAssignmentError(R"(
interface Item { a: string; b: string; c: string; d: number; e: string; f: string }
declare const items: Item[];
)",
                                R"(
items.concat(items);
const copy = items.map(x => x) as Item[] & { note: string };
const y: number = copy[0].a;
)");
}

TEST(CheckerStore, AnotherMethodCanConfirmTheFirstCandidate) {
  // Even when inference stops at a second get, the inner read supplies
  // the same Item at the same priority. No retry is needed.
  expectParallelAssignmentError(R"(
interface Holder<T> { get(): T; read(): T }
interface Other<T> { get(): T; read(): T }
interface Item { label: string }
declare const data: Holder<Holder<Item>>;
)",
                                R"(
declare function first<T>(x: Other<Other<T>>): T;
const label: number = first(data).label;
)");
}

TEST(CheckerStore, AnotherMemberCanConfirmARecursiveCandidate) {
  // Inside forEach the get method contributes the union without its alias.
  // Comparing get on the table itself supplies the same candidate in the same position.
  expectParallelAssignmentError(R"(
type Item = { a: number } | { a: 0 };
interface Entries<T> {
    forEach(callback: (v: T, m: Entries<T>) => void): void;
    get(): T | undefined;
}
interface Table<T> {
    forEach(callback: (v: T, m: Table<T>) => void): void;
    get(): T | undefined;
}
type Tagged = Table<Item> & { tag: string };
declare const data: Tagged;
const compare = data as {};
)",
                                R"(
declare function first<T>(m: Entries<T>): T;
const x: string = first(data).a;
)");
}

TEST(CheckerStore, ARepeatedCandidateCanChangeTheUnmatchedUnionMembers) {
  // The seed already contributed Item for T. Skipping another inference of
  // Item still matters here. Circularity leaves Cells<Item> in U.
  std::vector<testutil::harnessutil::TestFile> files = {{"/.src/a.ts", R"(
interface Box<T> { value: T }
type Rows<T> = { rows: Box<T> };
type Cells<T> = { cells: Box<T> };
interface Item { label: string }
declare const data: Rows<Cells<Item> | string>;
const row = data.rows.value;
const seen = typeof row === "string" ? undefined : row.cells.value;
)"},
                                                        {"/.src/b.ts", R"(
declare const strings: Box<string>;
const things: Box<unknown> = strings;
type Row<T, U> = { rows: Box<{ cells: Box<T> } | U> };
declare function first<T, U>(y: { seed: T }, x: Row<T, U>): U;
first({ seed: seen! }, data).toUpperCase();
)"}};
  auto cfg = storeInferenceOptions();
  for (bool threaded : {false, true}) {
    StoreTaskProgram store(files, cfg, 2, threaded);
    auto errors = store.program->getSemanticDiagnostics(nullptr);
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0]->file(), store.file("b.ts"));
    EXPECT_EQ(errors[0]->code(), 2339);
    EXPECT_NE(formatChain(*errors[0]).find("Cells<Item>"), std::string::npos);
  }
}

TEST(CheckerStore, NestedAliasesFollowTheFirstPropertyRead) {
  // Visiting the declaration first makes the inner box before the outer one. Reading
  // the property first reverses that order, so tsgo stops inference at unknown.
  const std::string declarations = R"(
type Box<T> = { value: T };
type Other<T> = { value: T };
type Row<T> = { rows: Box<{ cells: Box<T> }> };
declare const data: { rows: Other<{ cells: Other<{ label: string }> }> };
declare function first<T>(arg: Row<T>): T;
)";
  const std::string use = "const label = first(data).label;\n";
  TestConfiguration cfg{{"strict", "true"},
                        {"target", "esnext"},
                        {"moduleDetection", "legacy"},
                        {"skipLibCheck", "true"},
                        {"noEmit", "true"}};
  for (bool threaded : {false, true}) {
    StoreTaskProgram declared({{"/.src/a.ts", declarations}, {"/.src/b.ts", use}}, cfg, 2, threaded);
    EXPECT_TRUE(declared.semanticDiagnostics().empty());
    StoreTaskProgram read(
        {{"/.src/a.ts", "const seen = data.rows.value.cells.value;\n"}, {"/.src/b.ts", declarations + use}}, cfg, 2,
        threaded);
    auto errors = read.program->getSemanticDiagnostics(nullptr);
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0]->file(), read.file("b.ts"));
    EXPECT_EQ(errors[0]->code(), 2571);
  }
}

TEST(CheckerStore, AnExplicitReferencePredatesTheOuterType) {
  // The first task creates Box<string>. The annotation on Fn puts it before outer in
  // the second file too. This time inference must reach string.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
interface Box<T> { value: T }
declare function wrap<T>(x: T): Box<T>;
const earlier = wrap(String(1));
)"},
      {"/.src/b.ts", R"(
type Fn = () => Box<string>;
declare const fn: Fn;
const outer = wrap(fn);
declare function select<U>(): <T>(x: Box<() => Box<T>>) => T | U;
const result: string = select<string>()(outer);
)"},
  };
  TestConfiguration cfg{{"strict", "true"},
                        {"target", "esnext"},
                        {"moduleDetection", "legacy"},
                        {"skipLibCheck", "true"},
                        {"noEmit", "true"}};
  StoreTaskProgram store(files, cfg, 2);
  EXPECT_TRUE(store.semanticDiagnostics().empty());
  EXPECT_FALSE(store.program->recheckedWithOneTask());
}

TEST(CheckerStore, TasksMeasureNestedReferencesWithTheirOwnMarkers) {
  // tsgo stops at the third Box and measures Row as independent. If tasks split the
  // instantiations, they can both count fewer boxes and reject the second assignment.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
interface Box<T> { value: T }
type Row<T> = { a: Box<{ b: Box<{ c: Box<{ d: Box<T> }> }> }> };
declare const data: Row<string>;
const first: Row<unknown> = data;
)"},
      {"/.src/b.ts", "const second: Row<number> = data;\n"},
  };
  TestConfiguration cfg{{"strict", "true"},
                        {"target", "esnext"},
                        {"moduleDetection", "legacy"},
                        {"skipLibCheck", "true"},
                        {"noEmit", "true"}};
  for (bool threaded : {false, true}) {
    StoreTaskProgram store(files, cfg, 2, threaded);
    EXPECT_TRUE(store.semanticDiagnostics().empty());
    EXPECT_FALSE(store.program->recheckedWithOneTask());
  }
}

TEST(CheckerStore, VarianceMarkersKeepTheirCreationOrder) {
  // The first assignment measures Branch. Counting the older marker again when recursion
  // reverses a comparison changes Header's variance and adds an error on the second assignment.
  std::vector<testutil::harnessutil::TestFile> files = {{"/.src/a.ts", R"(
interface Header<K, T> { visit: (x: Branch<K, T>) => void }
interface Cell<K, T> { header: Header<K, T> }
interface Branch<K, T> {
  visit: (x: Branch<K, T>) => void
  accept: (t: T) => void
  children: Branch<K, T[]>
  cell: (x: Cell<K, T[]>) => void
}
declare const branch: Branch<{}, number>;
const bad: Branch<{}, string> = branch;
declare const header: Header<{}, string>;
const ok: Header<{}, unknown> = header;
)"},
                                                        {"/.src/b.ts", "export const other = 0;\n"}};
  TestConfiguration cfg{{"strict", "true"}, {"target", "esnext"}, {"skipLibCheck", "true"}, {"noEmit", "true"}};
  StoreTaskProgram store(files, cfg, 2);
  auto diagnostics = store.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(diagnostics.size(), 1U);
  EXPECT_EQ(diagnostics[0]->code(), 2322);
  EXPECT_NE(diagnostics[0]->toString().find("Branch<{}, number>"), std::string::npos);
}

TEST(CheckerStore, ThreadedTasksKeepTheNestedPropertyInAnError) {
  // The store can stop the relation at cell.accept. In creation order the comparison
  // follows cell.visit one more time before it reaches the incompatible types.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/types.ts", R"(
interface Branch<T> { cell: Cell<T>; next: (x: Branch<T[]>) => void }
interface Header<T> { branch: (x: Branch<T>) => void; cell: Cell<T> }
interface Cell<T> { visit: (x: Header<T>) => void; accept: (t: T) => void }
)"},
      {"/.src/a.ts", "declare const c: Cell<string>; const bad: Cell<unknown> = c;\n"},
  };
  TestConfiguration cfg{{"strict", "true"},       {"target", "esnext"}, {"moduleDetection", "legacy"},
                        {"skipLibCheck", "true"}, {"noEmit", "true"},   {"noErrorTruncation", "true"}};
  StoreTaskProgram threaded(files, cfg, 2, true);
  auto diagnostics = threaded.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(diagnostics.size(), 1U);
  EXPECT_EQ(diagnostics[0]->code(), 2322);
  EXPECT_NE(formatChain(*diagnostics[0]).find("Type 'Branch<string[]>' is not assignable to type 'Branch<unknown[]>'"),
            std::string::npos);
}

TEST(CheckerStore, EarlierReferencesCanChangeWhetherARecursiveAssignmentFails) {
  const std::string declarations = R"(
interface Left<T> { next: Left<[T]>; value: T extends [[[unknown]]] ? 1 : 0 }
interface Right<T> { next: Right<[T]>; value: 0 }
)";
  const std::string read = "declare const warm: Left<[[0]]>; warm.next;\n";
  const std::string assign = "declare const source: Left<0>; const bad: Right<0> = source;\n";
  auto cfg = storeInferenceOptions();
  // The annotation gives Left<[[0]]> its own recursion identity. Checking
  // the assignment first can stop before comparing the incompatible values.
  StoreTaskProgram assignment({{"/.src/a.ts", declarations + read}, {"/.src/b.ts", assign}}, cfg, 2);
  assignment.finishSecondFileFirst();
  auto errors = assignment.semanticDiagnostics();
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_NE(errors[0].find(":2322:"), std::string::npos);
  EXPECT_NE(errors[0].find("next.next.next.next.value"), std::string::npos);
}

TEST(CheckerStore, LaterAnnotationsCanHideBothSidesOfAConditionalComparison) {
  // Compare the values before recursing any further. With the annotations
  // already resolved, neither side stops at the third repetition.
  StoreTaskProgram conditional({{"/.src/a.ts", R"(
interface Left<T> { value: T extends [[[unknown]]] ? 1 : 0; next: Left<[T]> }
interface Right<T> { value: 0; next: Right<[T]> }
const bad: never = null! as (Left<0> extends Right<0> ? 1 : 2);
)"},
                                {"/.src/b.ts", R"(
declare const first: Left<[[[0]]]>, second: Right<[[[0]]]>;
first.next; second.next;
)"}},
                               storeInferenceOptions(), 2);
  conditional.finishSecondFileFirst();
  auto errors = conditional.semanticDiagnostics();
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_NE(errors[0].find("Type '1' is not assignable to type 'never'"), std::string::npos);
}

TEST(CheckerStore, EarlierAliasInstantiationsCanChangeARecursiveComparison) {
  StoreTaskProgram store({{"/.src/a.ts", R"(
type Left<T> = Readonly<{ next: Left<T[]>; value: T extends unknown[][] ? 1 : 0 }>;
type Right<T> = Readonly<{ next: Right<T>; value: 0 }>;
declare const warm: Left<0[]>; warm.next;
)"},
                          {"/.src/b.ts", "declare const source: Left<0>; const bad: Right<0> = source;\n"}},
                         storeInferenceOptions(), 2);
  store.finishSecondFileFirst();
  auto errors = store.semanticDiagnostics();
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_NE(errors[0].find(":2322:"), std::string::npos);
  EXPECT_NE(errors[0].find("next.next.value"), std::string::npos);
}

TEST(CheckerStore, AnIntersectionCanRepeatOneOfItsMembersDuringOverloadSelection) {
  StoreTaskProgram store({{"/.src/a.ts", R"(
type Step<T> = [T] | null;
type Left<T> = (T extends unknown ? { next: Left<Step<T>> } : never)
  & { value: [T] extends [Step<Step<Step<0>>>] ? 1 : 0 };
type Right<T> = (T extends unknown ? { next: Right<Step<T>> } : never) & { value: 0 };
declare const warm: Left<Step<Step<Step<0>>>>;
warm.next;
)"},
                          {"/.src/b.ts", R"(
declare const src: Left<0>;
declare function f(x: Right<0>): 1;
declare function f(x: unknown): 2;
const v: never = f(src);
)"}},
                         storeInferenceOptions(), 2);
  store.finishSecondFileFirst();
  auto errors = store.semanticDiagnostics();
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_NE(errors[0].find("Type '2' is not assignable to type 'never'"), std::string::npos);
}

TEST(CheckerStore, RecursiveComparisonKeepsTheReasonAnAssignmentFailed) {
  // The tasks agree on Factory's variance. The earlier Header assignment still changes
  // how a single checker compares Context, so the error names its factory property.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/types.ts", R"(
interface Cell<K, T> { header: Header<K, T> }
interface Context<K, T> { factory: Factory<K, T> }
interface Factory<K, T> { key: K; visit: (x: Cell<K, T>) => void; accept: (t: T) => void }
interface Header<K, T> { build: (x: Factory<K, T>) => void; key: K }
)"},
      {"/.src/a.ts", "declare const h: Header<{}, string>; const header: Header<{}, unknown> = h;\n"},
      {"/.src/b.ts", "declare const c: Context<{}, number>; const bad: Context<{}, string> = c;\n"},
  };
  TestConfiguration cfg{{"strict", "true"},
                        {"target", "esnext"},
                        {"moduleDetection", "legacy"},
                        {"skipLibCheck", "true"},
                        {"noEmit", "true"}};
  StoreTaskProgram threaded(files, cfg, 3, true);
  auto diagnostics = threaded.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(diagnostics.size(), 1U);
  EXPECT_EQ(diagnostics[0]->file(), threaded.file("b.ts"));
  EXPECT_EQ(diagnostics[0]->code(), 2322);
  EXPECT_NE(formatChain(*diagnostics[0]).find("Types of property 'factory' are incompatible"), std::string::npos);
}

TEST(CheckerStore, OverlappingVarianceCyclesFollowFileOrder) {
  // Measuring Cell first makes Header independent of T. Measuring Header first makes it contravariant.
  // Both answers occur in tsgo, depending on which assignment it checks first.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/types.ts", R"(
interface CellContext<K, T> { cell: Cell<K, T> }
interface Cell<K, T> { x: CellContext<K, T>; value: T; column: Def<K, T> }
interface Header<K, T> { column: Def<K, T> }
interface Def<K, T> { footer: (a: Header<K, T>) => void; cell: (a: CellContext<K, T>) => void }
)"},
      {"/.src/cell.ts", "declare const c: Cell<{}, any>; const cc: Cell<{}, unknown> = c;\n"},
      {"/.src/check.ts", "declare const s: Header<{}, string>; const t: Header<{}, unknown> = s;\n"},
  };
  TestConfiguration cfg{{"strict", "true"},
                        {"target", "esnext"},
                        {"moduleDetection", "legacy"},
                        {"skipLibCheck", "true"},
                        {"noEmit", "true"}};
  StoreTaskProgram cellFirst(files, cfg, 3, true);
  EXPECT_TRUE(cellFirst.semanticDiagnostics().empty());
  std::swap(files[1], files[2]);
  StoreTaskProgram headerFirst(files, cfg, 3, true);
  auto diagnostics = headerFirst.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(diagnostics.size(), 1U);
  EXPECT_EQ(diagnostics[0]->file(), headerFirst.file("check.ts"));
  EXPECT_EQ(diagnostics[0]->code(), 2322);
}

TEST(CheckerStore, RecheckIncludesDeferredWorkAndUnvisitedStatementsAndFiles) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "export const a: number = 'a';\n"},
      {"/.src/b.ts", "export const b: number = 'b';\n"},
      {"/.src/cycle.ts", R"(
export const fn = () => { const n: number = "wrong"; return n; };
export type Circular<T extends T> = T;
export const late: number = "wrong";
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "esnext"}, {"skipLibCheck", "true"}, {"noEmit", "true"}};
  StoreTaskProgram threaded(files, cfg, 2, true);
  // A file query checks cycle.ts before any other file can start.
  auto cycle = threaded.program->getSemanticDiagnostics(threaded.file("cycle.ts"));
  // The circular constraint stops the first pass before the last statement
  // and the deferred function body. The retry reports all three errors once.
  ASSERT_EQ(cycle.size(), 3U);
  EXPECT_EQ(cycle[0]->code(), 2322);
  EXPECT_EQ(cycle[1]->code(), 2313);
  EXPECT_EQ(cycle[2]->code(), 2322);
  ASSERT_TRUE(threaded.program->recheckedWithOneTask());
  auto all = threaded.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(all.size(), 5U);
  EXPECT_EQ(all[0]->file(), threaded.file("a.ts"));
  EXPECT_EQ(all[0]->code(), 2322);
  EXPECT_EQ(all[1]->file(), threaded.file("b.ts"));
  EXPECT_EQ(all[1]->code(), 2322);
}

TEST(CheckerStore, ThreadedTasksRecheckOrderDependentProgramsWithOneTask) {
  std::string recur = R"(
type Dec<N extends number> = N extends 3 ? 2 : N extends 2 ? any : 0;
export type Recur<N extends number, S> = N extends 0 ? S : Recur<Dec<N>, [S]>;
)";
  struct Case {
    const char* what;
    std::vector<testutil::harnessutil::TestFile> files;
    bool rechecked;
  };
  std::vector<Case> cases = {
      // Whichever file awaits first reports the cycle.
      {"awaited cycle",
       {{"/.src/a.ts",
         "type S = string | Promise<S>;\ndeclare const p: Promise<S>;\n"
         "async function a() { const x: number = await p; }\n"},
        {"/.src/b.ts", "declare const s: S;\nasync function b() { const y: number = await s; }\n"}},
       true},
      // Whichever file instantiates Recur first reports the limit.
      {"instantiation limit",
       {{"/.src/lib.ts", recur},
        {"/.src/a.ts", "import { Recur } from \"./lib\";\nexport let a: Recur<3, \"a\">;\n"},
        {"/.src/b.ts", "import { Recur } from \"./lib\";\nexport let b: Recur<3, \"a\">;\n"}},
       true},
      // Checking b.ts finds a cycle between the return types in a.ts. One task has a.ts's diagnostics by then, and so
      // does tsgo, which reports only the error in b.ts.
      {"cycle found after its file was checked",
       {{"/.src/a.ts",
         "export declare class Machine {\n"
         "  transition(): this extends { initial(): infer S } ? [S] : never;\n"
         "  initial(): this extends { transition(): infer S } ? [S] : never;\n"
         "}\n"},
        {"/.src/b.ts",
         "import { Machine } from \"./a\";\ndeclare const m: Machine;\n"
         "export const r = m.transition();\nexport const x: number = \"\";\n"}},
       true},
      // The base constraint of Get<T>["geta"] leads directly back to that indexed access.
      {"indexed access with itself as base constraint",
       {{"/.src/a.ts", R"(
export type Get<T> = { [K in keyof T as `get${K & string}`]: T[K] };
export function read<T extends { a: string }>(value: Get<T>["geta"]) { const y: number = value; return y; }
)"},
        {"/.src/b.ts", R"(
import { Get } from "./a";
declare const x: Get<{ a: string }>;
export const y: number = x.geta;
)"}},
       false},
      {"no order dependence",
       {{"/.src/a.ts", "export const a: number = \"a\";\n"},
        {"/.src/b.ts", "import { a } from \"./a\";\nexport const b: string = a;\n"}},
       false},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "esnext"}, {"skipLibCheck", "true"}, {"noEmit", "true"}};
  for (const Case& c : cases) {
    std::vector<std::string> oneTask = storeTaskDiagnostics(c.files, cfg, 0);
    EXPECT_FALSE(oneTask.empty()) << c.what;
    StoreTaskProgram threaded(c.files, cfg, 3, true);
    EXPECT_EQ(threaded.semanticDiagnostics(), oneTask) << c.what;
    EXPECT_EQ(threaded.program->recheckedWithOneTask(), c.rechecked) << c.what;
    // Asked for in another order, each file reports what one task reports when asked in that order.
    StoreTaskProgram single(c.files, cfg, 0);
    StoreTaskProgram asked(c.files, cfg, 3, true);
    for (auto it = c.files.rbegin(); it != c.files.rend(); ++it) {
      std::string name = it->unitName.substr(std::string("/.src/").size());
      auto want = single.program->getSemanticDiagnostics(single.file(name));
      auto got = asked.program->getSemanticDiagnostics(asked.file(name));
      ASSERT_EQ(got.size(), want.size()) << c.what << " " << name;
      for (size_t i = 0; i < got.size(); i++) {
        EXPECT_EQ(formatChain(*got[i]), formatChain(*want[i])) << c.what << " " << name;
      }
    }
  }
}

TEST(CheckerStore, ExhaustiveSwitchOnOptionalPropertyWithExplicitUndefined) {
  TestConfiguration cfg{{"strict", "true"}, {"exactOptionalPropertyTypes", "true"}, {"noEmit", "true"}};
  std::vector<testutil::harnessutil::TestFile> files = {{"/.src/a.ts", R"(
type RequestState = { status?: "ok" | "failed" | undefined };
function describe(r: RequestState): string {
  switch (r.status) {
    case "ok": return "done";
    case "failed": return "error";
    case undefined: return "waiting";
  }
}
function incomplete(r: RequestState): string {
  switch (r.status) {
    case "ok": return "done";
    case "failed": return "error";
  }
}
)"}};
  StoreTaskProgram p(files, cfg, 0);
  ASSERT_EQ(p.base->error, "");
  auto diagnostics = p.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(diagnostics.size(), 1U);
  EXPECT_EQ(diagnostics[0]->code(), 2366);
  EXPECT_EQ(diagnostics[0]->pos(), static_cast<int32_t>(files[0].content.rfind("string")));
}

TEST(CheckerStore, AnotherTaskSeesTheCallSignatureInferredWithItsCallbacks) {
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noEmit", "true"}};
  std::vector<testutil::harnessutil::TestFile> files = {{"/.src/a.ts", R"(
interface Codec<T, E> { decode: (e: E) => T; encode: (t: T) => E }
declare function create<T, E>(c: Codec<T, E>): Codec<T, E>;
declare function use(c: Codec<NoInfer<number>, NoInfer<string | number>>): void;
use(create({ decode: x => Number(x), encode: v => String(v) }));
)"},
                                                        {"/.src/b.ts", "export const b = 0;"}};
  StoreTaskProgram p(files, cfg, 2);
  ASSERT_EQ(p.base->error, "");
  ASSERT_TRUE(p.semanticDiagnostics().empty());

  // The owner checked create() in its own file, so its table entry stayed local.
  // Replaying inference with already checked callbacks would narrow E to string.
  auto* file = p.file("a.ts");
  auto& other = p.program->getTypeCheckerForFile(p.file("b.ts"));
  ASSERT_NE(&other, &p.program->getTypeCheckerForFile(file));
  auto* use = file->statements->nodes.back()->expression()->asCallExpression();
  auto* signature = other.getResolvedSignature(use->arguments->nodes[0], nullptr, CheckMode::Normal);
  EXPECT_EQ(other.typeToString(other.getReturnTypeOfSignature(signature)), "Codec<number, string | number>");
}

TEST(CheckerStore, CircularConstraintWhileReducingAUnion) {
  TestConfiguration cfg{{"strict", "true"}, {"noEmit", "true"}};
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "type Choice<U extends U & {}> = U & string | [U];"},
      {"/.src/b.ts", "type Use = Choice<string>;"}};
  StoreTaskProgram p(files, cfg, 2);
  ASSERT_TRUE(p.program->getGlobalDiagnostics().empty());
  auto* store = p.program->checkerStore();
  ASSERT_EQ(store->tasks().size(), 2U);
  Checker& first = *store->tasks()[0].second;
  Checker& second = *store->tasks()[1].second;
  auto* decl = p.file("a.ts")->statements->nodes.front();
  auto* constraint = decl->typeParameters()[0]->asTypeParameterDeclaration()->constraint;
  auto* part = decl->type()->asUnionTypeNode()->types->nodes.front();
  auto* u = first.getTypeAtLocation(part->asIntersectionTypeNode()->types->nodes.front());
  ASSERT_EQ(u->flags, TypeFlags::TypeParameter);

  // One task sees the {} part of the constraint while resolving U & string.
  // Let the other resolve the cycle before the first finishes the union.
  auto* provisional = first.getTypeAtLocation(constraint->asIntersectionTypeNode()->types->nodes.back());
  first.setResolvedBaseConstraint(u->asConstrainedType(), provisional);
  auto* intersection = first.getTypeAtLocation(part);
  ASSERT_TRUE(core::hasFlag(intersection->objectFlags, ObjectFlags::IsConstrainedTypeVariable));
  second.setResolvedBaseConstraint(u->asConstrainedType(), nullptr);
  second.getTypeAtLocation(constraint);
  EXPECT_EQ(first.getTypeAtLocation(decl->type())->flags, TypeFlags::Union);

  auto diagnostics = p.program->getSemanticDiagnostics(nullptr);
  EXPECT_TRUE(p.program->recheckedWithOneTask());
  ASSERT_EQ(diagnostics.size(), 1U);
  EXPECT_EQ(diagnostics[0]->code(), 2313);
  EXPECT_EQ(diagnostics[0]->pos(), static_cast<int32_t>(files[0].content.find("U & {}")));
}

TEST(CheckerStore, LargeLiteralUnionsKeepEachMemberOnceInOrder) {
  std::string prefix = "export type Prefix = 0";
  for (int i = 1; i <= 64; ++i) {
    prefix += " | " + std::to_string(i);
  }
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", prefix + ";\n"},
      {"/.src/b.ts",
       "import type { Prefix } from './a';\n"
       "export type Ordered = Prefix | 64 | 65 | 66;\n"
       "export type Unordered = Prefix | 66 | 65 | 64;\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"noEmit", "true"}};
  StoreTaskProgram p(files, cfg, 2);
  ASSERT_TRUE(p.semanticDiagnostics().empty());
  auto* file = p.file("b.ts");
  Checker& checker = p.program->getTypeCheckerForFile(file);
  for (const char* name : {"Ordered", "Unordered"}) {
    Type* t = checker.getDeclaredTypeOfSymbol(file->symbol->exports()->get(name));
    ASSERT_EQ(t->flags, TypeFlags::Union);
    ASSERT_EQ(t->types().size(), 67U);
    for (size_t i = 0; i < t->types().size(); ++i) {
      EXPECT_EQ(getNumberLiteralValue(t->types()[i]).value, static_cast<double>(i));
    }
  }
}

TEST(CheckerStore, TasksRankUnionsFromDifferentTypeIdBlocks) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "export type Color = 'red' | 'green';\n"},
      {"/.src/b.ts", "export type State = 'open' | 'closed';\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"noEmit", "true"}};
  StoreTaskProgram p(files, cfg, 2);
  ASSERT_TRUE(p.semanticDiagnostics().empty());
  Checker& a = p.program->getTypeCheckerForFile(p.file("a.ts"));
  Checker& b = p.program->getTypeCheckerForFile(p.file("b.ts"));
  ASSERT_NE(&a, &b);
  Type* color = a.getDeclaredTypeOfSymbol(p.file("a.ts")->symbol->exports()->get("Color"));
  Type* state = b.getDeclaredTypeOfSymbol(p.file("b.ts")->symbol->exports()->get("State"));

  // Each task ranks its own union first. Looking up the other task's types must use the full program-wide id.
  auto colorRank = a.typeRank(color);
  auto stateRank = b.typeRank(state);
  EXPECT_EQ(colorRank.height, 1U);
  EXPECT_EQ(stateRank.height, 1U);
  EXPECT_NE(colorRank.contentHash, stateRank.contentHash);
  EXPECT_EQ(a.typeRank(state).contentHash, stateRank.contentHash);
  EXPECT_EQ(b.typeRank(color).contentHash, colorRank.contentHash);
}

TEST(CheckerStore, TasksSeeAccessorsMergedByAnotherTask) {
  // use.ts goes to the first task and resolves C's members, merging the named getter with the computed setter; the
  // second task then checks C's declaration and must see that merge.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/use.ts", R"(
declare const c: C;
const v = c.x;
)"},
      {"/.src/c.ts", R"(
const key = "x";
class C {
  private get x() { return 1; }
  set [key](v: number) {}
}
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  std::vector<std::string> oneTask = storeTaskDiagnostics(files, cfg, 0);
  ASSERT_FALSE(oneTask.empty());
  EXPECT_EQ(storeTaskDiagnostics(files, cfg, 2), oneTask);
}

TEST(CheckerStore, TasksRunWhenGlobalDiagnosticsComeFirst) {
  // The command line asks for global diagnostics before semantic ones; the tasks must still check the files.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "export const a: number = 1;\n"},
      {"/.src/b.ts", "export const b: string = 1;\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  StoreTaskProgram p(files, cfg, 2);
  std::vector<ast::DiagnosticPtr> all = compiler::getDiagnosticsOfAnyProgram(*p.program, nullptr, false);
  ASSERT_EQ(all.size(), 1U);
  EXPECT_EQ(all[0]->code(), 2322);
  EXPECT_NE(&p.program->getTypeCheckerForFile(p.file("a.ts")), &p.program->getTypeCheckerForFile(p.file("b.ts")));
}

TEST(CheckerStore, UnportedWorkInATaskIsReported) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "export const a = 1;\n"},
      {"/.src/b.ts", "export const m = import.meta;\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"module", "esnext"}, {"noemit", "true"}};
  StoreTaskProgram p(files, cfg, 2);
  p.program->getSemanticDiagnostics(nullptr);
  ast::SourceFile* fileB = p.file("b.ts");
  ast::Node* meta = fileB->statements->nodes[0]
                        ->asVariableStatement()
                        ->declarationList->asVariableDeclarationList()
                        ->declarations->nodes[0]
                        ->initializer()
                        ->name();
  ASSERT_EQ(p.program->getTypeCheckerForFile(fileB).getSymbolAtLocation(meta), nullptr);
  std::vector<std::string_view> unported = p.program->checkerUnportedFunctions();
  EXPECT_NE(std::ranges::find(unported, std::string_view("getSymbolAtLocation:importMeta")), unported.end());
}

TEST(CheckerStore, TasksWithoutAPreludeMatchOneTask) {
  // Comparing wildcard ambient-module attributes at startup leaves a live inference context, so the program has no
  // prelude and every task starts standalone.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
type Ignore<X> = number;
declare function f<T>(x: T extends Ignore<infer U> ? U : never): void;
declare module "*.x" with { type: typeof f } {
  export const a: number;
}
const checkA: typeof f = (x: string) => {};
)"},
      {"/.src/b.ts", R"(
declare module "*.x" with { type: <T>(x: never) => void } {
  export const b: string;
}
const checkB: typeof f = (x: string) => {};
)"},
      {"/.src/c.ts", "const checkC: typeof f = (x: string) => {};\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  std::vector<std::string> oneTask = storeTaskDiagnostics(files, cfg, 0);
  ASSERT_FALSE(oneTask.empty());
  EXPECT_EQ(storeTaskDiagnostics(files, cfg, 2), oneTask);
}

TEST(CheckerStore, TasksKeepSuggestionsAnotherTaskReported) {
  // Checking a.ts reads value's initializer in b.ts and reports old's deprecation there; b.ts's own task then finds
  // the initializer done and reports nothing.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "const use = value;\n"},
      {"/.src/b.ts", "/** @deprecated */ declare const old: number;\nconst value = old;\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto suggestions = [&](int tasks) {
    StoreTaskProgram p(files, cfg, tasks);
    p.program->getSemanticDiagnostics(nullptr);
    std::vector<std::string> out;
    for (const ast::DiagnosticPtr& d : p.program->getSuggestionDiagnostics(nullptr)) {
      out.push_back(d->file()->fileName().asString() + ":" + std::to_string(d->pos()) + ":" +
                    std::to_string(d->code()));
    }
    return out;
  };
  std::vector<std::string> oneTask = suggestions(0);
  ASSERT_FALSE(oneTask.empty());
  EXPECT_EQ(suggestions(2), oneTask);
}

TEST(CheckerStore, TasksShareInstantiationExpressionTypes) {
  // The first task resolves f<number> while checking a.ts; asking another task for the type of the same expression
  // must give the same object.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "declare function f<T>(x: T): T;\nexport const g = f<number>;\n"},
      {"/.src/b.ts", "import { g } from \"./a\";\nexport const n: number = g(1);\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  StoreTaskProgram p(files, cfg, 2);
  p.program->getSemanticDiagnostics(nullptr);
  ast::SourceFile* fileA = p.file("a.ts");
  ast::Node* expr = fileA->statements->nodes[1]
                        ->asVariableStatement()
                        ->declarationList->asVariableDeclarationList()
                        ->declarations->nodes[0]
                        ->initializer();
  Checker& ownerOfA = p.program->getTypeCheckerForFile(fileA);
  Checker& ownerOfB = p.program->getTypeCheckerForFile(p.file("b.ts"));
  ASSERT_NE(&ownerOfA, &ownerOfB);
  Type* fromA = ownerOfA.getTypeAtLocation(expr);
  ASSERT_NE(fromA, nullptr);
  EXPECT_EQ(ownerOfB.getTypeAtLocation(expr), fromA);
}

TEST(CheckerStore, ProgramCheckerAgreesWithFileOwnersAfterTasks) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "export function f() {}\nexport const g = f;\n"},
      {"/.src/b.ts", "import { g } from \"./a\";\nexport const h = g;\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  StoreTaskProgram p(files, cfg, 2);
  p.program->getSemanticDiagnostics(nullptr);
  ast::SourceFile* fileA = p.file("a.ts");
  ast::Node* fName = fileA->statements->nodes[0]->name();
  Type* fromOwner = p.program->getTypeCheckerForFile(fileA).getTypeAtLocation(fName);
  ASSERT_NE(fromOwner, nullptr);
  EXPECT_EQ(p.program->getTypeChecker().getTypeAtLocation(fName), fromOwner);
}

TEST(CheckerStore, TasksRunChecksAnotherTaskDeferredInTheirFiles) {
  // a.ts goes to the first task and reads C.p, whose type comes from an initializer in b.ts (both are scripts, so a.ts
  // comes first). Checking that initializer
  // defers the arrow's body, and reading C.q defers the check of q's assertion. b.ts's own task reuses both types
  // without checking the initializers again, so it must still run what the first task deferred, with what the first
  // task recorded for it. Otherwise _secret looks unused, and the assertion check finds no expression type.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "const n = new C().p();\nconst q = new C().q.get();\n"},
      {"/.src/b.ts", R"(
declare function derived<T>(f: (r: number) => T): { get(): T };
class C {
  private readonly _secret = 1;
  p = (): number => this._secret + 1;
  q = derived((r: number) => {
    if (r > 0) {
      return undefined;
    }
    return r ? String(<any>this._other) : undefined;
  });
  private readonly _other = 2;
}
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}, {"nounusedlocals", "true"}};
  std::vector<std::string> oneTask = storeTaskDiagnostics(files, cfg, 0);
  ASSERT_EQ(oneTask, std::vector<std::string>{});
  EXPECT_EQ(storeTaskDiagnostics(files, cfg, 2), oneTask);
}

TEST(CheckerStore, CyclesAcrossFilesKeepDiagnosticsInProgramOrder) {
  // Both files can enter the same cycle. Even on a pass the store discards, a task must not read a
  // partial result from the task it would deadlock waiting for. Locations are from tsgo --singleThreaded.
  TestConfiguration cfg{{"strict", "true"},
                        {"target", "esnext"},
                        {"moduleDetection", "legacy"},
                        {"skipLibCheck", "true"},
                        {"noEmit", "true"}};
  struct Expected {
    std::string_view file;
    int column;
    int code;
  };
  auto check = [&](const std::string& a, const std::string& b, std::initializer_list<Expected> expected) {
    SCOPED_TRACE(a);
    StoreTaskProgram threaded({{"/.src/a.ts", a}, {"/.src/b.ts", b}}, cfg, 2, true);
    auto errors = threaded.program->getSemanticDiagnostics(nullptr);
    ASSERT_EQ(errors.size(), expected.size());
    size_t i = 0;
    for (const auto& [file, column, code] : expected) {
      EXPECT_EQ(errors[i]->file(), threaded.file(file));
      EXPECT_EQ(errors[i]->pos(), column - 1);
      EXPECT_EQ(errors[i]->code(), code);
      ++i;
    }
  };
  // Only b.ts reports the missing property. By the time the checker sees it, a.ts is done.
  check("interface A extends B { a: number } declare const m: A; const p: A = n;",
        "interface B extends A { b: number } declare const n: B; const q: B = m;",
        {{"a.ts", 11, 2310}, {"b.ts", 11, 2310}, {"b.ts", 63, 2741}});
  check("const a = () => b(); const x: number = b();", "const b = () => a(); const y: number = a();",
        {{"a.ts", 7, 7023}, {"b.ts", 7, 7023}});
  check("const a: typeof b = 0; const x: never = a;", "const b: typeof a = 0; const y: never = b;",
        {{"a.ts", 7, 2502}, {"a.ts", 30, 2322}, {"b.ts", 7, 2502}, {"b.ts", 30, 2322}});
  check("enum A { X = B.Y, Y = B.X } const x: never = A.Y;", "enum B { X = A.Y, Y = A.X } const y: never = B.Y;",
        {{"a.ts", 35, 2322}, {"b.ts", 35, 2322}});
  check("type A = ReturnType<typeof b>; declare function a(): A; const x: never = b();",
        "type B = ReturnType<typeof a>; declare function b(): B; const y: never = a();",
        {{"a.ts", 6, 2456},
         {"a.ts", 54, 2577},
         {"a.ts", 63, 2322},
         {"b.ts", 6, 2456},
         {"b.ts", 54, 2577},
         {"b.ts", 63, 2322}});
  check("const a = (() => { let x = b(); return () => x; })(); const i: never = a();",
        "const b = (() => { let y = a(); return () => y; })(); const j: never = b();",
        {{"a.ts", 24, 7022},
         {"a.ts", 40, 7024},
         {"a.ts", 61, 2322},
         {"b.ts", 24, 7022},
         {"b.ts", 40, 7024},
         {"b.ts", 61, 2322}});
  check("type A<T> = B<T> | T; declare const a: A<number>; const i: never = b;",
        "type B<T> = A<T> | T; declare const b: B<number>; const j: never = a;",
        {{"a.ts", 6, 2456},
         {"a.ts", 13, 2315},
         {"a.ts", 40, 2315},
         {"a.ts", 57, 2322},
         {"b.ts", 6, 2456},
         {"b.ts", 13, 2315},
         {"b.ts", 40, 2315},
         {"b.ts", 57, 2322}});
  check("function make() { let x: string | number = 0; x = \"s\"; return () => x.toUpperCase(); }",
        "const upper: string = make()(); const wrong: number = make()();", {{"b.ts", 39, 2322}});
}

TEST(CheckerStore, MembersOfAMergedEnumKeepTheirLiteralTypes) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "enum Value { One = 1, Two }\n"},
      {"/.src/b.ts", "enum Value { Three = Value.Two + 1, Six = Three * 2 }\n"},
      {"/.src/c.ts", "const ok: 6 = Value.Six; const bad: 4 = Value.Three;\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "esnext"}, {"moduleDetection", "legacy"}, {"noEmit", "true"}};
  StoreTaskProgram threaded(files, cfg, 3, true);
  auto errors = threaded.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_EQ(errors[0]->file(), threaded.file("c.ts"));
  EXPECT_EQ(errors[0]->code(), 2322);
  EXPECT_EQ(errors[0]->toString(), "Type 'Value.Three' is not assignable to type '4'.");
}

TEST(CheckerStore, ImportAndExportShareTheDeferredAssertion) {
  // Reading the default export can check its assertion at the same time as a.ts.
  // The deferred comparison in a.ts still needs the original expression type.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "export default { a: 1 } as { b: string };\n"},
      {"/.src/b.ts", "import v from './a'; const n: number = v.b;\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "esnext"}, {"module", "esnext"}, {"noEmit", "true"}};
  StoreTaskProgram threaded(files, cfg, 2, true);
  auto errors = threaded.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(errors.size(), 2U);
  EXPECT_EQ(errors[0]->file(), threaded.file("a.ts"));
  EXPECT_EQ(errors[0]->code(), 2352);
  EXPECT_NE(formatChain(*errors[0]).find("Property 'b' is missing in type '{ a: number; }'"), std::string::npos);
  EXPECT_EQ(errors[1]->file(), threaded.file("b.ts"));
  EXPECT_EQ(errors[1]->code(), 2322);
}

TEST(CheckerStore, AnImporterCanInferTheReturnWhileTheBodyIsChecked) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
export const key: unique symbol = Symbol();
export function make() {
  return { [key]: [1, ...["two"], 3] as const, get value() { return 42 as const; } };
}
)"},
      {"/.src/b.ts", R"(
import { key, make } from "./a";
const result = make();
const bad: number = result[key][1];
const good: 42 = result.value;
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "esnext"}, {"module", "esnext"}, {"noEmit", "true"}};
  StoreTaskProgram threaded(files, cfg, 2, true);
  auto errors = threaded.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_EQ(errors[0]->file(), threaded.file("b.ts"));
  EXPECT_EQ(errors[0]->code(), 2322);
  EXPECT_EQ(errors[0]->toString(), "Type 'string' is not assignable to type 'number'.");
}

TEST(CheckerStore, MutuallyImportedDefaultExportsKeepBothCycleErrors) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "import value from './b'; export default { next: value };\n"},
      {"/.src/b.ts", "import value from './a'; export default { next: value };\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "esnext"}, {"module", "esnext"}, {"noEmit", "true"}};
  StoreTaskProgram threaded(files, cfg, 2, true);
  auto errors = threaded.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(errors.size(), 2U);
  EXPECT_EQ(errors[0]->file(), threaded.file("a.ts"));
  EXPECT_EQ(errors[0]->code(), 7022);
  EXPECT_EQ(errors[1]->file(), threaded.file("b.ts"));
  EXPECT_EQ(errors[1]->code(), 7022);
}

TEST(CheckerStore, DifferentJsxTagsShareOneIndexSymbol) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/tags.d.ts",
       "declare namespace JSX { interface Element {} interface IntrinsicElements { [k: string]: {} } }\n"},
      {"/.src/a.tsx", "<first />;\n"},
      {"/.src/b.tsx", "<second />;\n"},
  };
  TestConfiguration cfg{
      {"strict", "true"}, {"jsx", "preserve"}, {"target", "esnext"}, {"skipLibCheck", "true"}, {"noEmit", "true"}};
  StoreTaskProgram threaded(files, cfg, 2, true);
  ASSERT_TRUE(threaded.semanticDiagnostics().empty());
  auto tagSymbol = [&](ast::SourceFile* file) {
    ast::Node* tag = file->statements->nodes[0]->expression()->tagName();
    return threaded.program->getTypeCheckerForFile(file).getSymbolAtLocation(tag);
  };
  ast::Symbol* first = tagSymbol(threaded.file("a.tsx"));
  ASSERT_NE(first, nullptr);
  EXPECT_TRUE(core::hasFlag(first->checkFlags(), ast::CheckFlags::IndexSymbol));
  EXPECT_EQ(tagSymbol(threaded.file("b.tsx")), first);
}

TEST(CheckerStore, ImportsUseTheJsxPragmasOfTheFileTheyCheck) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/globals.d.ts", R"(
declare namespace UI {
  function h(...args: any[]): JSX.Element;
  const Fragment: any;
  namespace JSX { interface Element { ok: true } interface IntrinsicElements { [k: string]: { label: string } } }
}
)"},
      {"/.src/render.tsx", R"(
/** @jsx UI.h */
/** @jsxFrag UI.Fragment */
export function first() { return <><one label="first" /></>; }
export function second() { return <two label={1} />; }
)"},
      {"/.src/a.ts", "import { first } from './render'; const x: true = first().ok;\n"},
      {"/.src/b.ts", "import { second } from './render'; const y: true = second().ok;\n"},
  };
  TestConfiguration cfg{{"strict", "true"},   {"jsx", "react"},         {"module", "esnext"},
                        {"target", "esnext"}, {"skipLibCheck", "true"}, {"noEmit", "true"}};
  StoreTaskProgram threaded(files, cfg, 3, true);
  auto errors = threaded.program->getSemanticDiagnostics(nullptr);
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_EQ(errors[0]->file(), threaded.file("render.tsx"));
  EXPECT_EQ(errors[0]->code(), 2322);
  EXPECT_EQ(errors[0]->toString(), "Type 'number' is not assignable to type 'string'.");
}

TEST(CheckerStore, TasksAgreeOnLateBoundPrivateMembers) {
  // a.ts (first task) resolves C's members, binding its computed members; b.ts's task then checks C. The members it
  // finds unused must be the ones the shared type holds and the reads marked.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", "const r = new C().read() + new C().readIndexed();\n"},
      {"/.src/b.ts", R"(
const key = "x";
const other = "secret";
class C {
  private [key] = 1;
  private [other] = 2;
  read() { return this.x; }
  readIndexed() { return this[other]; }
}
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}, {"nounusedlocals", "true"}};
  std::vector<std::string> oneTask = storeTaskDiagnostics(files, cfg, 0);
  ASSERT_EQ(oneTask, std::vector<std::string>{});
  EXPECT_EQ(storeTaskDiagnostics(files, cfg, 2), oneTask);
}

TEST(CheckerStore, TasksKeepTypeOnlyExportsOutOfValues) {
  // holder.ts's task resolves the barrel namespace's exports; use.ts's task reads a member through that namespace and
  // must still see that x is exported only as a type.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/dep.ts", "export const x = 1;\n"},
      {"/.src/barrel.ts", "export type * from \"./dep\";\n"},
      {"/.src/holder.ts", "import * as ns from \"./barrel\";\nexport const cached = ns;\nexport type T = typeof ns;\n"},
      {"/.src/use.ts", "import { cached } from \"./holder\";\nexport const v = cached.x;\n"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"module", "esnext"}, {"noemit", "true"}};
  std::vector<std::string> oneTask = storeTaskDiagnostics(files, cfg, 0);
  ASSERT_FALSE(oneTask.empty());
  EXPECT_EQ(storeTaskDiagnostics(files, cfg, 2), oneTask);
  EXPECT_EQ(storeTaskDiagnostics(files, cfg, 3), oneTask);
}

TEST(CheckerStore, DiscardAndRecheckLeavesStoreCleanAndMatchesSemanticAndDeclarationDiagnostics) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/dep.ts", R"(
export type Hidden = { secret: number };
export type PublicType = Hidden;
export enum E { A = 0, B = E.A.valueOf(), C = 1 }
)"},
      {"/.src/main.ts", R"(
import { PublicType, E } from "./dep";
export const okEnum: Extract<E, 1> = E.C;
export const fn = (x: PublicType) => x;
export const bad: number = "oops";
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"declaration", "true"}};
  auto base = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(base->error, "");
  EXPECT_EQ(base->unported, std::vector<std::string>{});
  std::vector<std::string> expectedDiags = formatDiagnosticsWithChains(*base);

  auto opts = std::make_shared<core::CompilerOptions>(*base->options);
  std::vector<tspath::RootedFilePath> rootNames;
  for (const auto& f : files) {
    rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
  }
  tsoptions::ParsedCommandLinePtr cmd = tsoptions::newParsedCommandLine(
      opts, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
  auto prog = compiler::Program::newProgram(compiler::ProgramOptions{
      .config = cmd,
      .singleThreaded = core::Tristate::True,
      .useStore = true,
      .storeDiscardAndRecheck = true,
      .host = base->host.get(),
  });

  std::vector<ast::DiagnosticPtr> collected = prog->getProgramDiagnostics();
  std::ranges::move(prog->getSyntacticDiagnostics(nullptr), std::back_inserter(collected));
  std::ranges::move(prog->getGlobalDiagnostics(), std::back_inserter(collected));
  std::ranges::move(prog->getSemanticDiagnostics(nullptr), std::back_inserter(collected));
  std::ranges::move(prog->getDeclarationDiagnostics(nullptr), std::back_inserter(collected));
  collected = compiler::sortAndDeduplicateDiagnostics(std::move(collected));

  CheckerStore* store = prog->checkerStore();
  ASSERT_NE(store, nullptr);
  EXPECT_GE(store->stats().discardedAttempts, 2U);
  EXPECT_GE(store->stats().commits, 2U);

  std::vector<std::string> gotDiags;
  for (const ast::DiagnosticPtr& d : collected) {
    std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
    gotDiags.push_back(prefix + ":" + std::to_string(d->code()) + ":" + formatChain(*d));
  }
  EXPECT_EQ(gotDiags, expectedDiags);
}

TEST(CheckerStore, ConcurrentFirstGetSemanticDiagnosticsWithDiscardAndRecheck) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/dep.ts", R"(
export type Box<T> = { value: T };
export enum E { A = 0, B = E.A.valueOf(), C = 1 }
export const ok: Box<E> = { value: E.C };
)"},
      {"/.src/main.ts", R"(
import { Box, E, ok } from "./dep";
export const check: Box<E> = ok;
export const bad: number = "oops";
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto base = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(base->error, "");
  std::vector<std::string> expectedDiags = formatDiagnosticsWithChains(*base);
  ASSERT_EQ(expectedDiags.size(), 1U);

  auto opts = std::make_shared<core::CompilerOptions>(*base->options);
  std::vector<tspath::RootedFilePath> rootNames;
  for (const auto& f : files) {
    rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
  }
  tsoptions::ParsedCommandLinePtr cmd = tsoptions::newParsedCommandLine(
      opts, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
  auto prog = compiler::Program::newProgram(compiler::ProgramOptions{
      .config = cmd,
      .singleThreaded = core::Tristate::False,
      .useStore = true,
      .storeDiscardAndRecheck = true,
      .host = base->host.get(),
  });

  constexpr size_t kThreads = 4;
  std::mutex startMu;
  std::condition_variable startCv;
  size_t ready = 0;
  bool go = false;
  std::vector<std::vector<std::string>> results(kThreads);
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (size_t i = 0; i < kThreads; ++i) {
    threads.emplace_back([&, i] {
      {
        std::unique_lock lock(startMu);
        ++ready;
        if (ready == kThreads) {
          go = true;
          startCv.notify_all();
        } else {
          startCv.wait(lock, [&] { return go; });
        }
      }
      std::vector<ast::DiagnosticPtr> diags = prog->getSemanticDiagnostics(nullptr);
      for (const ast::DiagnosticPtr& d : diags) {
        std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
        results[i].push_back(prefix + ":" + std::to_string(d->code()) + ":" + formatChain(*d));
      }
    });
  }
  for (std::thread& t : threads) {
    t.join();
  }

  for (size_t i = 0; i < kThreads; ++i) {
    EXPECT_EQ(results[i], expectedDiags);
  }
  CheckerStore* store = prog->checkerStore();
  ASSERT_NE(store, nullptr);
  EXPECT_GE(store->stats().discardedAttempts, 2U);
  EXPECT_GE(store->stats().commits, 2U);
}

TEST(CheckerStore, IgnoreNodeInferencesBypassesCommittedSignaturesAndFunctionTypes) {
  // Put a.ts before b.ts so checking a.ts evaluates b.ts's exported generic calls cross-file and commits their
  // resolved signatures and arrow-function value symbol types into the shared store.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
import { direct, wrapped } from "./b";
export const useDirect = direct;
export const useWrapped = wrapped;
)"},
      {"/.src/b.ts", R"(
export interface Shape { foo: number; bar?: string; }
export function f<T extends Shape>(x: T): T { return x; }
export function outer<T extends Shape>(cb: () => T): T { return cb(); }
export const direct = f({ foo: 1 });
export const wrapped = outer(() => ({ foo: 1 }));
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto base = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(base->error, "");

  auto opts = std::make_shared<core::CompilerOptions>(*base->options);
  std::vector<tspath::RootedFilePath> rootNames;
  for (const auto& f : files) {
    rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
  }
  tsoptions::ParsedCommandLinePtr cmd = tsoptions::newParsedCommandLine(
      opts, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
  auto prog = compiler::Program::newProgram(compiler::ProgramOptions{
      .config = cmd, .singleThreaded = core::Tristate::True, .useStore = true, .host = base->host.get()});
  ast::SourceFile* fileA =
      prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/a.ts")));
  ast::SourceFile* fileB =
      prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/b.ts")));
  ASSERT_NE(fileA, nullptr);
  ASSERT_NE(fileB, nullptr);
  // Check importing file a.ts first so b.ts's generic calls are resolved cross-file and committed to the shared store.
  EXPECT_TRUE(prog->getSemanticDiagnostics(fileA).empty());
  EXPECT_TRUE(prog->getSemanticDiagnostics(fileB).empty());

  ast::Node* directCall = nullptr;
  ast::Node* directObj = nullptr;
  ast::Node* wrappedCall = nullptr;
  ast::Node* wrappedArrow = nullptr;
  ast::Node* wrappedObj = nullptr;
  for (ast::Node* stmt : fileB->statements->nodes) {
    if (stmt->kind != ast::Kind::VariableStatement) {
      continue;
    }
    ast::Node* decl = stmt->asVariableStatement()->declarationList->asVariableDeclarationList()->declarations->nodes[0];
    if (decl->name()->text() == "direct") {
      directCall = decl->initializer();
      directObj = directCall->asCallExpression()->arguments->nodes[0];
    } else if (decl->name()->text() == "wrapped") {
      wrappedCall = decl->initializer();
      wrappedArrow = wrappedCall->asCallExpression()->arguments->nodes[0];
      wrappedObj = wrappedArrow->asArrowFunction()->body->asParenthesizedExpression()->expression;
    }
  }
  ASSERT_NE(directCall, nullptr);
  ASSERT_NE(directObj, nullptr);
  ASSERT_NE(wrappedCall, nullptr);
  ASSERT_NE(wrappedArrow, nullptr);
  ASSERT_NE(wrappedObj, nullptr);

  CheckerStore* store = prog->checkerStore();
  ASSERT_NE(store, nullptr);
  // Both calls and the arrow function must have committed entries in the shared store.
  ASSERT_NE(store::cellValue(store->resolvedSignatures().load(store->nodeKey(directCall).key)), 0U);
  ASSERT_NE(store::cellValue(store->resolvedSignatures().load(store->nodeKey(wrappedCall).key)), 0U);

  auto [checker, lock] = prog->getTypeCheckerForFileExclusive(fileB);
  ASSERT_NE(checker, nullptr);
  ast::Symbol* arrowSym = ast::nodeSymbol(wrappedArrow);
  ASSERT_NE(arrowSym, nullptr);
  ASSERT_NE(store::cellValue(store->valueSymbolTypes().load(store->symbolKey(arrowSym).key)), 0U);

  for (ast::Node* obj : {directObj, wrappedObj}) {
    Type* normalBefore = checker->getContextualTypeExported(obj, ContextFlags::None);
    ASSERT_NE(normalBefore, nullptr);
    EXPECT_NE(checker->getPropertyOfType(normalBefore, "foo"), nullptr);
    EXPECT_EQ(checker->getPropertyOfType(normalBefore, "bar"), nullptr);

    Type* withoutInferences = checker->getContextualTypeExported(obj, ContextFlags::IgnoreNodeInferences);
    ASSERT_NE(withoutInferences, nullptr);
    EXPECT_NE(checker->getPropertyOfType(withoutInferences, "foo"), nullptr);
    EXPECT_NE(checker->getPropertyOfType(withoutInferences, "bar"), nullptr);

    // Original committed cache must remain intact after the uncached query returns.
    Type* normalAfter = checker->getContextualTypeExported(obj, ContextFlags::None);
    ASSERT_NE(normalAfter, nullptr);
    EXPECT_EQ(checker->getPropertyOfType(normalAfter, "bar"), nullptr);
  }
}

TEST(CheckerStore, DeterministicContentAndNestingOrderAreIndependentOfCheckOrder) {
  // Two independent files each instantiate anonymous/spread/mapped object types and unique symbols; checking a.ts
  // before b.ts vs b.ts before a.ts reverses creation TypeIds and ast::getSymbolId order, yet store mode must
  // produce identical union member order, printed diagnostics, and unique symbol names, and satisfy strict total order.
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/shared.ts", R"(
export function spreadUnion(x: { alpha: number } | { beta: string }) {
  return { ...x, tag: 1 };
}
export type Mapped<T> = { [K in keyof T]: T[K] };
)"},
      {"/.src/a.ts", R"(
import { spreadUnion, Mapped } from "./shared";
export const symA: unique symbol = Symbol("a");
export const spreadA = spreadUnion({ alpha: 1 });
export type MappedA = Mapped<{ alpha: number }>;
)"},
      {"/.src/b.ts", R"(
import { spreadUnion, Mapped } from "./shared";
export const symB: unique symbol = Symbol("b");
export const spreadB = spreadUnion({ beta: "x" });
export type MappedB = Mapped<{ beta: string }>;
export interface Recursive<Id> { id: Id; children: readonly Recursive<Id>[]; }
declare function getIds<Id>(items: readonly Recursive<Id>[]): Id[];
const nested = [{ id: "a", children: [{ id: "b", children: [] }] }] as const satisfies readonly Recursive<string>[];
export const inferredIds = getIds(nested);
export interface Expand<T> { next: Expand<Expand<T>>; }
declare const e1: Expand<number>;
export const e2: Expand<string> = e1;
)"},
      {"/.src/c.ts", R"(
import { symA, spreadA, MappedA } from "./a";
import { symB, spreadB, MappedB } from "./b";
export const combined: never = (null as unknown as (typeof spreadA | typeof spreadB | MappedA | MappedB | { [symA]: 1 } | { [symB]: 2 }));
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto base = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(base->error, "");

  auto runInOrder = [&](bool reverseFiles) {
    auto opts = std::make_shared<core::CompilerOptions>(*base->options);
    std::vector<tspath::RootedFilePath> rootNames;
    for (const auto& f : files) {
      rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
    }
    tsoptions::ParsedCommandLinePtr cmd = tsoptions::newParsedCommandLine(
        opts, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
    auto prog = compiler::Program::newProgram(compiler::ProgramOptions{.config = cmd,
                                                                       .singleThreaded = core::Tristate::True,
                                                                       .useStore = true,
                                                                       .storeTasks = 2,
                                                                       .host = base->host.get()});
    ast::SourceFile* fileA =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/a.ts")));
    ast::SourceFile* fileB =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/b.ts")));
    ast::SourceFile* fileC =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/c.ts")));
    // Touch ast::getSymbolId in opposite orders before checking to prove compareSymbols ignores sequential ID timing.
    ast::Symbol* symA = fileA->symbol->exports()->get("symA");
    ast::Symbol* symB = fileB->symbol->exports()->get("symB");
    if (reverseFiles) {
      (void)ast::getSymbolId(symB);
      (void)ast::getSymbolId(symA);
    } else {
      (void)ast::getSymbolId(symA);
      (void)ast::getSymbolId(symB);
    }
    std::vector<ast::DiagnosticPtr> diags;
    auto collect = [&](ast::SourceFile* sf) {
      std::ranges::move(prog->getSemanticDiagnostics(sf), std::back_inserter(diags));
    };
    if (reverseFiles) {
      collect(fileB);
      collect(fileA);
      collect(fileC);
    } else {
      collect(fileA);
      collect(fileB);
      collect(fileC);
    }
    diags = compiler::sortAndDeduplicateDiagnostics(std::move(diags));
    std::vector<std::string> formatted;
    for (const ast::DiagnosticPtr& d : diags) {
      std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
      formatted.push_back(prefix + ":" + std::to_string(d->code()) + ":" + formatChain(*d));
    }

    auto [checker, lock] = prog->getTypeCheckerForFileExclusive(fileC);
    Type* tSymA = checker->getTypeOfSymbol(symA);
    Type* tSymB = checker->getTypeOfSymbol(symB);
    std::string uniqueNameA(tSymA->asUniqueESSymbolType()->name);
    std::string uniqueNameB(tSymB->asUniqueESSymbolType()->name);
    int symCmp = checker->compareSymbols(symA, symB);

    // Verify compareTypes satisfies antisymmetry and transitivity over a diverse set of checked types.
    std::vector<Type*> sample;
    for (ast::SourceFile* sf : {fileA, fileB, fileC}) {
      for (size_t i = 0; i < sf->symbol->exports()->size(); ++i) {
        Type* t = checker->getTypeOfSymbol(sf->symbol->exports()->symbolAt(i));
        sample.push_back(t);
        if (t->isUnion()) {
          for (Type* m : t->types()) {
            sample.push_back(m);
          }
        }
      }
    }
    std::sort(sample.begin(), sample.end());
    sample.erase(std::unique(sample.begin(), sample.end()), sample.end());
    for (size_t i = 0; i < sample.size(); ++i) {
      EXPECT_EQ(checker->compareTypes(sample[i], sample[i]), 0);
      for (size_t j = i + 1; j < sample.size(); ++j) {
        int c = checker->compareTypes(sample[i], sample[j]);
        EXPECT_NE(c, 0);
        EXPECT_EQ(checker->compareTypes(sample[j], sample[i]), -c);
        for (size_t k = j + 1; k < sample.size(); ++k) {
          int c12 = c;
          int c23 = checker->compareTypes(sample[j], sample[k]);
          int c13 = checker->compareTypes(sample[i], sample[k]);
          if (c12 < 0 && c23 < 0) {
            EXPECT_LT(c13, 0);
          } else if (c12 > 0 && c23 > 0) {
            EXPECT_GT(c13, 0);
          }
        }
      }
    }
    EXPECT_GT(prog->checkerStore()->stats().contentOrderTieBreaks, 0U);
    EXPECT_EQ(prog->checkerStore()->stats().creationIdTieBreaks, 0U);
    return std::tuple{formatted, uniqueNameA, uniqueNameB, symCmp};
  };

  auto [diagsFwd, uniqAFwd, uniqBFwd, cmpFwd] = runInOrder(false);
  auto [diagsRev, uniqARev, uniqBRev, cmpRev] = runInOrder(true);
  ASSERT_FALSE(diagsFwd.empty());
  EXPECT_EQ(diagsFwd, diagsRev);
  EXPECT_EQ(uniqAFwd, uniqARev);
  EXPECT_EQ(uniqBFwd, uniqBRev);
  EXPECT_EQ(cmpFwd, cmpRev);
}

TEST(CheckerStore, CyclicFreshTypeParametersHaveOrderIndependentRankAndTerminateCompare) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/a.ts", R"(
export type Fn1<A> = <T, U>(a: T, b: U) => [A, T, U];
export type Fn2<A> = Fn1<A>;
export declare const f1: Fn1<number>;
export declare const f2: Fn2<number>;
export declare const f3: Fn1<string>;
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto base = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(base->error, "");

  struct RunResult {
    Checker::TypeRank rankT1;
    Checker::TypeRank rankU1;
    Checker::TypeRank rankT3;
    Checker::TypeRank rankU3;
  };

  auto runOrder = [&](bool queryUFirst) -> RunResult {
    auto opts = std::make_shared<core::CompilerOptions>(*base->options);
    std::vector<tspath::RootedFilePath> rootNames = {tspath::rootedFilePathFromNormalized("/.src/a.ts")};
    tsoptions::ParsedCommandLinePtr cmd = tsoptions::newParsedCommandLine(
        opts, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
    auto prog = compiler::Program::newProgram(compiler::ProgramOptions{
        .config = cmd, .singleThreaded = core::Tristate::True, .useStore = true, .host = base->host.get()});
    ast::SourceFile* sf =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/a.ts")));
    (void)prog->getSemanticDiagnostics(sf);
    auto [checker, lock] = prog->getTypeCheckerForFileExclusive(sf);

    auto getSigParams = [&](std::string_view exportName) {
      ast::Symbol* sym = sf->symbol->exports()->get(exportName);
      EXPECT_NE(sym, nullptr);
      auto sigs = checker->getSignaturesOfType(checker->getTypeOfSymbol(sym), SignatureKind::Call);
      EXPECT_EQ(sigs.size(), 1U);
      auto params = checker->signatureTypeParameters(sigs[0]);
      EXPECT_EQ(params.size(), 2U);
      return std::pair{params[0], params[1]};
    };
    auto [t1, u1] = getSigParams("f1");
    auto [t2, u2] = getSigParams("f2");
    auto [t3, u3] = getSigParams("f3");

    // f1 and f2 are two distinct instantiateSignatureEx calls with equivalent [A -> number] mappers, so their fresh
    // type parameters are distinct Type* instances with cyclic mappers and equal TypeRanks.
    EXPECT_NE(t1, t2);
    EXPECT_NE(u1, u2);

    RunResult res;
    if (queryUFirst) {
      res.rankU1 = checker->typeRank(u1);
      res.rankT1 = checker->typeRank(t1);
      res.rankU3 = checker->typeRank(u3);
      res.rankT3 = checker->typeRank(t3);
    } else {
      res.rankT1 = checker->typeRank(t1);
      res.rankU1 = checker->typeRank(u1);
      res.rankT3 = checker->typeRank(t3);
      res.rankU3 = checker->typeRank(u3);
    }

    Checker::TypeRank rankT2 = checker->typeRank(t2);
    EXPECT_EQ(res.rankT1.height, rankT2.height);
    EXPECT_EQ(res.rankT1.lastSyntax, rankT2.lastSyntax);
    EXPECT_EQ(res.rankT1.contentHash, rankT2.contentHash);

    // Comparing corresponding fresh parameters from f1 and f2 enters compareTypesStructural with equal ranks and
    // cyclic mappers; it must terminate cleanly and satisfy antisymmetry and transitivity.
    std::vector<Type*> allParams = {t1, u1, t2, u2, t3, u3};
    for (size_t i = 0; i < allParams.size(); ++i) {
      EXPECT_EQ(checker->compareTypes(allParams[i], allParams[i]), 0);
      for (size_t j = i + 1; j < allParams.size(); ++j) {
        int c = checker->compareTypes(allParams[i], allParams[j]);
        EXPECT_NE(c, 0);
        EXPECT_EQ(checker->compareTypes(allParams[j], allParams[i]), -c);
        for (size_t k = j + 1; k < allParams.size(); ++k) {
          int c23 = checker->compareTypes(allParams[j], allParams[k]);
          int c13 = checker->compareTypes(allParams[i], allParams[k]);
          if (c < 0 && c23 < 0) {
            EXPECT_LT(c13, 0);
          } else if (c > 0 && c23 > 0) {
            EXPECT_GT(c13, 0);
          }
        }
      }
    }
    return res;
  };

  RunResult fwd = runOrder(false);
  RunResult rev = runOrder(true);
  EXPECT_EQ(fwd.rankT1.height, rev.rankT1.height);
  EXPECT_EQ(fwd.rankT1.lastSyntax, rev.rankT1.lastSyntax);
  EXPECT_EQ(fwd.rankT1.contentHash, rev.rankT1.contentHash);
  EXPECT_EQ(fwd.rankU1.height, rev.rankU1.height);
  EXPECT_EQ(fwd.rankU1.lastSyntax, rev.rankU1.lastSyntax);
  EXPECT_EQ(fwd.rankU1.contentHash, rev.rankU1.contentHash);
  EXPECT_EQ(fwd.rankT3.height, rev.rankT3.height);
  EXPECT_EQ(fwd.rankT3.lastSyntax, rev.rankT3.lastSyntax);
  EXPECT_EQ(fwd.rankT3.contentHash, rev.rankT3.contentHash);
  EXPECT_EQ(fwd.rankU3.height, rev.rankU3.height);
  EXPECT_EQ(fwd.rankU3.lastSyntax, rev.rankU3.lastSyntax);
  EXPECT_EQ(fwd.rankU3.contentHash, rev.rankU3.contentHash);
}

TEST(CheckerStore, SpreadObjectRankIgnoresLazyPropertyCacheAndLateBoundUniqueSymbolsAreDeterministic) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/shared.ts", R"(
export interface A { alpha: number; }
export interface B { beta: string; }
export interface Box<T> { val: T; }
export declare const sharedKey: unique symbol;
export function spreadIface(x: A | B) {
  return { ...x, tag: 1 };
}
export function spreadGeneric(x: Box<number> | Box<string>) {
  return { ...x, tag: 1 };
}
)"},
      {"/.src/a.ts", R"(
import { A, Box, sharedKey } from "./shared";
export declare const aVal: A;
export const touchA = aVal.alpha;
export declare const boxNum: Box<number>;
export const touchBoxNum = boxNum.val;
const keyA = "x";
export interface IA { readonly [keyA]: unique symbol; }
export const symKeyA: unique symbol = Symbol("sa");
export interface ISA { readonly [symKeyA]: unique symbol; }
declare global {
  interface IM { readonly [sharedKey]: unique symbol; }
}
export type MergedA = IM[typeof sharedKey];
export type StrA = IA["x"];
export type SymA = ISA[typeof symKeyA];
)"},
      {"/.src/b.ts", R"(
import { B, Box, sharedKey } from "./shared";
export declare const bVal: B;
export const touchB = bVal.beta;
export declare const boxStr: Box<string>;
export const touchBoxStr = boxStr.val;
const keyB = "x";
export interface IB { readonly [keyB]: unique symbol; }
export const symKeyB: unique symbol = Symbol("sb");
export interface ISB { readonly [symKeyB]: unique symbol; }
declare global {
  interface IM { readonly [sharedKey]: unique symbol; }
}
export type MergedB = IM[typeof sharedKey];
export type StrB = IB["x"];
export type SymB = ISB[typeof symKeyB];
)"},
      {"/.src/c.ts", R"(
import { spreadIface, spreadGeneric } from "./shared";
export type SpreadIfaceRet = ReturnType<typeof spreadIface>;
export type SpreadGenericRet = ReturnType<typeof spreadGeneric>;
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto base = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(base->error, "");

  struct RunResult {
    std::vector<std::tuple<uint32_t, uint64_t, uint64_t>> ifaceRanks;
    std::vector<std::tuple<uint32_t, uint64_t, uint64_t>> genRanks;
    std::string ifaceStr;
    std::string genStr;
    std::string strA;
    std::string strB;
    std::string symA;
    std::string symB;
    std::string mergedA;
    std::string mergedB;
  };

  auto runOrder = [&](bool touchBFirst) -> RunResult {
    auto opts = std::make_shared<core::CompilerOptions>(*base->options);
    std::vector<tspath::RootedFilePath> rootNames;
    for (const auto& f : files) {
      rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
    }
    tsoptions::ParsedCommandLinePtr cmd = tsoptions::newParsedCommandLine(
        opts, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
    auto prog = compiler::Program::newProgram(compiler::ProgramOptions{
        .config = cmd, .singleThreaded = core::Tristate::True, .useStore = true, .host = base->host.get()});
    ast::SourceFile* fileA =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/a.ts")));
    ast::SourceFile* fileB =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/b.ts")));
    ast::SourceFile* fileC =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/c.ts")));

    // Populate ONLY one side's lazy property caches before checking spreadIface/spreadGeneric in fileC.
    if (touchBFirst) {
      (void)prog->getSemanticDiagnostics(fileB);
      (void)prog->getSemanticDiagnostics(fileC);
      (void)prog->getSemanticDiagnostics(fileA);
    } else {
      (void)prog->getSemanticDiagnostics(fileA);
      (void)prog->getSemanticDiagnostics(fileC);
      (void)prog->getSemanticDiagnostics(fileB);
    }

    auto [checker, lock] = prog->getTypeCheckerForFileExclusive(fileC);
    auto collectRanks = [&](Type* unionType) {
      std::vector<std::tuple<uint32_t, uint64_t, uint64_t>> out;
      EXPECT_TRUE(unionType->isUnion());
      for (Type* m : unionType->types()) {
        Checker::TypeRank r = checker->typeRank(m);
        out.emplace_back(r.height, r.lastSyntax, r.contentHash);
      }
      return out;
    };
    Type* ifaceRet = checker->getDeclaredTypeOfSymbol(fileC->symbol->exports()->get("SpreadIfaceRet"));
    Type* genRet = checker->getDeclaredTypeOfSymbol(fileC->symbol->exports()->get("SpreadGenericRet"));

    auto uniqueNameOfAlias = [&](ast::SourceFile* sf, std::string_view aliasName) {
      Type* t = checker->getDeclaredTypeOfSymbol(sf->symbol->exports()->get(aliasName));
      EXPECT_EQ(t->kind, TypeKind::UniqueESSymbol);
      return std::string(t->asUniqueESSymbolType()->name);
    };

    EXPECT_EQ(prog->checkerStore()->stats().creationIdTieBreaks, 0U);
    return RunResult{
        .ifaceRanks = collectRanks(ifaceRet),
        .genRanks = collectRanks(genRet),
        .ifaceStr = checker->typeToString(ifaceRet),
        .genStr = checker->typeToString(genRet),
        .strA = uniqueNameOfAlias(fileA, "StrA"),
        .strB = uniqueNameOfAlias(fileB, "StrB"),
        .symA = uniqueNameOfAlias(fileA, "SymA"),
        .symB = uniqueNameOfAlias(fileB, "SymB"),
        .mergedA = uniqueNameOfAlias(fileA, "MergedA"),
        .mergedB = uniqueNameOfAlias(fileB, "MergedB"),
    };
  };

  RunResult runA = runOrder(false);
  RunResult runB = runOrder(true);
  EXPECT_EQ(runA.ifaceRanks, runB.ifaceRanks);
  EXPECT_EQ(runA.genRanks, runB.genRanks);
  EXPECT_EQ(runA.ifaceStr, runB.ifaceStr);
  EXPECT_EQ(runA.genStr, runB.genStr);
  EXPECT_EQ(runA.strA, runB.strA);
  EXPECT_EQ(runA.strB, runB.strB);
  EXPECT_EQ(runA.symA, runB.symA);
  EXPECT_EQ(runA.symB, runB.symB);
  EXPECT_EQ(runA.mergedA, runB.mergedA);
  EXPECT_EQ(runA.mergedB, runB.mergedB);
  // Distinct late-bound declarations get distinct names; merged declarations share one name.
  EXPECT_NE(runA.strA, runA.strB);
  EXPECT_NE(runA.symA, runA.symB);
  EXPECT_EQ(runA.mergedA, runA.mergedB);
}

TEST(CheckerStore, SpreadPrimitiveGenericPropertiesAndDecoratorOverridesAreOrderIndependent) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/shared.ts", R"(
export type PrimAlias = number;
export interface Box<T> {
  fixed: number;
  fixedAlias: PrimAlias;
  value: T;
}
export function spreadBox(x: Box<number> | Box<string>) {
  return { ...x, tag: 1 };
}
export declare function dec<C>(value: undefined, ctx: C): void;
)"},
      {"/.src/a.ts", R"(
import { Box, dec } from "./shared";
export declare const boxNum: Box<number>;
export const touchNumFixed = boxNum.fixed;
export const touchNumFixedAlias = boxNum.fixedAlias;
export class CA {
  @dec alpha = 1;
  @dec static beta = 2;
}
)"},
      {"/.src/b.ts", R"(
import { Box, dec } from "./shared";
export declare const boxStr: Box<string>;
export const touchStrFixed = boxStr.fixed;
export const touchStrFixedAlias = boxStr.fixedAlias;
export class CB {
  @dec gamma = 1;
  @dec #delta = 2;
}
)"},
      {"/.src/c.ts", R"(
import { spreadBox } from "./shared";
export type SpreadBoxRet = ReturnType<typeof spreadBox>;
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto base = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(base->error, "");

  struct RunResult {
    std::vector<std::tuple<uint32_t, uint64_t, uint64_t>> spreadRanks;
    std::string spreadStr;
    std::vector<std::tuple<uint32_t, uint64_t, uint64_t>> overrideRanks;
    std::vector<int> overrideCmps;
  };

  // mode 0: touch Box<number>.fixed first; mode 1: touch Box<string>.fixed first; mode 2: touch neither first.
  auto runMode = [&](int mode) -> RunResult {
    auto opts = std::make_shared<core::CompilerOptions>(*base->options);
    std::vector<tspath::RootedFilePath> rootNames;
    for (const auto& f : files) {
      rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
    }
    tsoptions::ParsedCommandLinePtr cmd = tsoptions::newParsedCommandLine(
        opts, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
    auto prog = compiler::Program::newProgram(compiler::ProgramOptions{.config = cmd,
                                                                       .singleThreaded = core::Tristate::True,
                                                                       .useStore = true,
                                                                       .storeTasks = 2,
                                                                       .host = base->host.get()});
    ast::SourceFile* fileA =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/a.ts")));
    ast::SourceFile* fileB =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/b.ts")));
    ast::SourceFile* fileC =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/c.ts")));

    if (mode == 0) {
      (void)prog->getSemanticDiagnostics(fileA);
      (void)prog->getSemanticDiagnostics(fileC);
      (void)prog->getSemanticDiagnostics(fileB);
    } else if (mode == 1) {
      (void)prog->getSemanticDiagnostics(fileB);
      (void)prog->getSemanticDiagnostics(fileC);
      (void)prog->getSemanticDiagnostics(fileA);
    } else {
      (void)prog->getSemanticDiagnostics(fileC);
      (void)prog->getSemanticDiagnostics(fileA);
      (void)prog->getSemanticDiagnostics(fileB);
    }

    auto [checker, lock] = prog->getTypeCheckerForFileExclusive(fileC);
    Type* spreadRet = checker->getDeclaredTypeOfSymbol(fileC->symbol->exports()->get("SpreadBoxRet"));
    EXPECT_TRUE(spreadRet->isUnion());
    RunResult res;
    for (Type* m : spreadRet->types()) {
      Checker::TypeRank r = checker->typeRank(m);
      res.spreadRanks.emplace_back(r.height, r.lastSyntax, r.contentHash);
    }
    res.spreadStr = checker->typeToString(spreadRet);

    // Collect the anonymous decorator context override objects (`{ name, private, static }`) produced while checking
    // CA and CB. They do not have ObjectFlags::ObjectLiteral, yet their eager newProperty types must distinguish them.
    auto collectOverride = [&](ast::SourceFile* sf, size_t memberIdx) -> Type* {
      for (ast::Node* stmt : sf->statements->nodes) {
        if (ast::isClassDeclaration(stmt)) {
          ast::Node* member = stmt->members()[memberIdx];
          ast::Node* decNode = member->modifiers()->nodes[0];
          Signature* sig = checker->getResolvedSignature(decNode, nullptr, CheckMode::Normal);
          EXPECT_NE(sig, nullptr);
          EXPECT_GE(sig->parameters.size(), 2U);
          Type* ctxType = checker->getTypeOfSymbol(sig->parameters[1]);
          EXPECT_TRUE(ctxType->isIntersection());
          EXPECT_EQ(ctxType->types().size(), 2U);
          return ctxType->types()[1];
        }
      }
      return nullptr;
    };
    std::vector<Type*> overrides = {
        collectOverride(fileA, 0),
        collectOverride(fileA, 1),
        collectOverride(fileB, 0),
        collectOverride(fileB, 1),
    };
    for (Type* ov : overrides) {
      EXPECT_NE(ov, nullptr);
      Checker::TypeRank r = checker->typeRank(ov);
      res.overrideRanks.emplace_back(r.height, r.lastSyntax, r.contentHash);
    }
    for (size_t i = 0; i < overrides.size(); ++i) {
      for (size_t j = i + 1; j < overrides.size(); ++j) {
        EXPECT_NE(res.overrideRanks[i], res.overrideRanks[j]);
        int c = checker->compareTypes(overrides[i], overrides[j]);
        EXPECT_NE(c, 0);
        EXPECT_EQ(checker->compareTypes(overrides[j], overrides[i]), -c);
        res.overrideCmps.push_back(c);
      }
    }
    EXPECT_EQ(prog->checkerStore()->stats().creationIdTieBreaks, 0U);
    return res;
  };

  RunResult r0 = runMode(0);
  RunResult r1 = runMode(1);
  RunResult r2 = runMode(2);
  EXPECT_EQ(r0.spreadRanks, r1.spreadRanks);
  EXPECT_EQ(r0.spreadRanks, r2.spreadRanks);
  EXPECT_EQ(r0.spreadStr, r1.spreadStr);
  EXPECT_EQ(r0.spreadStr, r2.spreadStr);
  EXPECT_EQ(r0.overrideRanks, r1.overrideRanks);
  EXPECT_EQ(r0.overrideRanks, r2.overrideRanks);
  EXPECT_EQ(r0.overrideCmps, r1.overrideCmps);
  EXPECT_EQ(r0.overrideCmps, r2.overrideCmps);
}

TEST(CheckerStore, FromTypeNodeAndSyntheticAccessorSignaturesAreOrderIndependent) {
  std::vector<testutil::harnessutil::TestFile> files = {
      {"/.src/shared.ts", R"(
export interface Box<T> { val: T; }
export declare function makeBox<T>(x: T): Box<T>;
export declare function dec<T, C>(target: T, ctx: C): void;
export declare function id<T>(x: T): T;
export declare function captureFn<A, R>(a: A, fn: ((x: A) => A) & R): R;
export function spreadIdx(x: Record<string, number> | Record<string, string>, y: Record<string, boolean>) {
  return { ...x, ...y };
}
)"},
      {"/.src/a.ts", R"(
import { Box, dec, id, captureFn, spreadIdx } from "./shared";
export declare const annotatedBox: Box<number>;
export const wrapAnnotated = { box: annotatedBox };
export const idNum = captureFn(1 as number, id);
export type SpreadIdxRet = ReturnType<typeof spreadIdx>;
export class CA {
  @dec get prop(): number { return 1; }
  @dec set prop(v: number) {}
}
)"},
      {"/.src/b.ts", R"(
import { makeBox, dec, id, captureFn } from "./shared";
export const instantiatedBox = makeBox(1);
export const wrapInstantiated = { box: instantiatedBox };
export const idStr = captureFn("x" as string, id);
export class CB {
  @dec get prop(): string { return "x"; }
  @dec set prop(v: string) {}
}
)"},
  };
  TestConfiguration cfg{{"strict", "true"}, {"target", "es2022"}, {"noemit", "true"}};
  auto base = compileFiles(files, {}, &cfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(base->error, "");

  struct RunResult {
    std::tuple<uint32_t, uint64_t, uint64_t> boxRank;
    std::tuple<uint32_t, uint64_t, uint64_t> wrapAnnotatedRank;
    std::tuple<uint32_t, uint64_t, uint64_t> wrapInstantiatedRank;
    std::vector<std::tuple<uint32_t, uint64_t, uint64_t>> synthRanks;
    std::vector<int> synthCmps;
  };

  auto runOrder = [&](bool checkBFirst) -> RunResult {
    auto opts = std::make_shared<core::CompilerOptions>(*base->options);
    std::vector<tspath::RootedFilePath> rootNames;
    for (const auto& f : files) {
      rootNames.push_back(tspath::rootedFilePathFromNormalized(f.unitName));
    }
    tsoptions::ParsedCommandLinePtr cmd = tsoptions::newParsedCommandLine(
        opts, std::move(rootNames), {}, tspath::rootedDirectoryPathFromNormalized("/.src"), tspath::caseSensitive);
    auto prog = compiler::Program::newProgram(compiler::ProgramOptions{.config = cmd,
                                                                       .singleThreaded = core::Tristate::True,
                                                                       .useStore = true,
                                                                       .storeTasks = 2,
                                                                       .host = base->host.get()});
    ast::SourceFile* fileA =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/a.ts")));
    ast::SourceFile* fileB =
        prog->getSourceFileByPath(prog->pathKeyForFileName(tspath::rootedFilePathFromNormalized("/.src/b.ts")));
    if (checkBFirst) {
      (void)prog->getSemanticDiagnostics(fileB);
      (void)prog->getSemanticDiagnostics(fileA);
    } else {
      (void)prog->getSemanticDiagnostics(fileA);
      (void)prog->getSemanticDiagnostics(fileB);
    }
    auto [checker, lock] = prog->getTypeCheckerForFileExclusive(fileA);
    auto toTuple = [&](Type* t) {
      Checker::TypeRank r = checker->typeRank(t);
      return std::tuple{r.height, r.lastSyntax, r.contentHash};
    };
    Type* boxA = checker->getTypeOfSymbol(fileA->symbol->exports()->get("annotatedBox"));
    Type* boxB = checker->getTypeOfSymbol(fileB->symbol->exports()->get("instantiatedBox"));
    EXPECT_EQ(boxA, boxB);
    // Verify the test actually exercises opposite FromTypeNode provenance on Box<number>.
    EXPECT_EQ(core::hasFlag(boxA->objectFlags, ObjectFlags::FromTypeNode), !checkBFirst);

    Type* wrapA = checker->getTypeOfSymbol(fileA->symbol->exports()->get("wrapAnnotated"));
    Type* wrapB = checker->getTypeOfSymbol(fileB->symbol->exports()->get("wrapInstantiated"));
    Type* spreadIdxRet = checker->getDeclaredTypeOfSymbol(fileA->symbol->exports()->get("SpreadIdxRet"));
    EXPECT_TRUE(spreadIdxRet->isUnion());
    EXPECT_EQ(spreadIdxRet->types().size(), 2U);
    EXPECT_NE(toTuple(spreadIdxRet->types()[0]), toTuple(spreadIdxRet->types()[1]));

    // Extract the synthetic getter (`() => T`) and setter (`(value: T) => void`) target function types passed to @dec.
    auto getTargetType = [&](ast::SourceFile* sf, size_t memberIdx) -> Type* {
      for (ast::Node* stmt : sf->statements->nodes) {
        if (ast::isClassDeclaration(stmt)) {
          ast::Node* member = stmt->members()[memberIdx];
          ast::Node* decNode = member->modifiers()->nodes[0];
          Signature* sig = checker->getResolvedSignature(decNode, nullptr, CheckMode::Normal);
          EXPECT_NE(sig, nullptr);
          EXPECT_GE(sig->parameters.size(), 1U);
          return checker->getTypeOfSymbol(sig->parameters[0]);
        }
      }
      return nullptr;
    };
    Type* idNum = checker->getTypeOfSymbol(fileA->symbol->exports()->get("idNum"));
    Type* idStr = checker->getTypeOfSymbol(fileB->symbol->exports()->get("idStr"));
    EXPECT_NE(idNum, nullptr);
    EXPECT_NE(idStr, nullptr);
    if (idNum != nullptr && idStr != nullptr) {
      EXPECT_TRUE(core::hasFlag(idNum->objectFlags, ObjectFlags::SingleSignatureType));
      EXPECT_TRUE(core::hasFlag(idStr->objectFlags, ObjectFlags::SingleSignatureType));
      EXPECT_NE(idNum->symbol, nullptr);
      EXPECT_EQ(idNum->symbol, idStr->symbol);
    }

    std::vector<Type*> synths = {
        getTargetType(fileA, 0),  // () => number
        getTargetType(fileA, 1),  // (value: number) => void
        getTargetType(fileB, 0),  // () => string
        getTargetType(fileB, 1),  // (value: string) => void
        idNum,                    // contextual instantiation of id<number>
        idStr,                    // contextual instantiation of id<string>
    };
    RunResult res{
        .boxRank = toTuple(boxA),
        .wrapAnnotatedRank = toTuple(wrapA),
        .wrapInstantiatedRank = toTuple(wrapB),
    };
    for (Type* s : synths) {
      EXPECT_NE(s, nullptr);
      res.synthRanks.push_back(toTuple(s));
    }
    for (size_t i = 0; i < synths.size(); ++i) {
      for (size_t j = i + 1; j < synths.size(); ++j) {
        EXPECT_NE(res.synthRanks[i], res.synthRanks[j]);
        int c = checker->compareTypes(synths[i], synths[j]);
        EXPECT_NE(c, 0);
        EXPECT_EQ(checker->compareTypes(synths[j], synths[i]), -c);
        res.synthCmps.push_back(c);
      }
    }
    EXPECT_EQ(prog->checkerStore()->stats().creationIdTieBreaks, 0U);
    return res;
  };

  RunResult fwd = runOrder(false);
  RunResult rev = runOrder(true);
  EXPECT_EQ(fwd.boxRank, rev.boxRank);
  EXPECT_EQ(fwd.wrapAnnotatedRank, rev.wrapAnnotatedRank);
  EXPECT_EQ(fwd.wrapInstantiatedRank, rev.wrapInstantiatedRank);
  EXPECT_EQ(fwd.synthRanks, rev.synthRanks);
  EXPECT_EQ(fwd.synthCmps, rev.synthCmps);
}

// An argument that does not satisfy its infer parameter's constraint is replaced by the constraint. If that is void,
// the types are compared by structure, and then a member can match a tag that is not its own.
TEST(Checker, PickingUnionMembersByTagComparesStructureWhenTheConstraintIsVoid) {
  TestConfiguration config = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts", R"(
interface Handler<in Tag extends string, out Body> {
  accept: (tag: Tag & ("a" | "b" | "c")) => void;
  body: () => Body;
}
type All = Handler<"a", 1> | Handler<"b", 2> | Handler<"c", 3> | Handler<"d", 4> | Handler<"e", 5>
  | Handler<"f", 6> | Handler<"g", 7> | Handler<"h", 8>;
type BodyOf<M, Tag extends string> =
  M extends Handler<Tag, infer Body extends void> ? M extends Handler<any, infer B> ? B : 0 : never;
export const bodies: { [K in "a" | "b" | "c" | "d" | "e"]: [BodyOf<All, K>] } = { a: 0, b: 0, c: 0, d: 0, e: 0 };
)"}},
                             {}, &config, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/a.ts:2322:Type 'number' is not assignable to type '[1]'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type '[2]'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type '[3]'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type '[1 | 2 | 3 | 4 | 5 | 6 | 7 | 8]'.",
                "/.src/a.ts:2322:Type 'number' is not assignable to type '[1 | 2 | 3 | 4 | 5 | 6 | 7 | 8]'.",
            }));
}

// The next three inputs make the checker re-enter code that is still reading a list or a name. The AddressSanitizer
// build fails on them if that data does not outlive the inner call.
TEST(Checker, LooksUpARenamedExportThroughAnIntersectionTwice) {
  TestConfiguration config = {{"strict", "true"}, {"target", "es2022"}, {"module", "esnext"}};
  auto result =
      compileFiles({{"/.src/a.ts", "class foo { n = 1 }\nexport { foo as a_renamed_export_with_a_long_name };\n"},
                    {"/.src/b.ts", R"(
export {};
declare module "./a" { interface a_renamed_export_with_a_long_name { m: string } }
)"},
                    {"/.src/c.ts", R"(
import * as ns from "./a";
type T = typeof ns & { z: 1 };
export let found: T["a_renamed_export_with_a_long_name"];
export let missing: T["a_missing_export_with_a_long_name"];
)"}},
                   {}, &config, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/c.ts:2339:Property 'a_missing_export_with_a_long_name' does not exist on type 'T'."}));
}

TEST(Checker, ChecksTypeofSwitchesWhoseOperandsHaveTypeofSwitches) {
  TestConfiguration config = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts", R"(
declare const x: string | number;
export const r: 1 | 2 | undefined = f0();
function f0() { switch (typeof f1()) { case "undefined": return 1; } }
function f1() { switch (typeof f2()) { case "number": return 2; } }
function f2() { switch (typeof f3()) { case "number": return 2; } }
function f3() { switch (typeof f4()) { case "number": return 2; } }
function f4() { switch (typeof x) { case "number": return 2; } }
export const exhaustive: number = g0();
function g0() { switch (typeof g1()) { case "number": return 1; } }
function g1() { switch (typeof x) { case "number": return 1; case "string": return 2; } }
)"}},
                             {}, &config, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(formatDiagnostics(*result), std::vector<std::string>{});
}

TEST(Checker, InfersAReverseMappedTypeWhileTestingAnotherForNesting) {
  TestConfiguration config = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts", R"(
type Leaf<V> = { w: V };
type Box<U> = { [P in keyof U]: Leaf<U[P]> };
type Outer<T> = { [K in keyof T]: Box<T[K]> };
type Un<T> = T extends Box<infer U> ? U : never;
type Pk<T, K extends keyof Un<T>> = { [P in K]: 1 };
declare function f<T>(x: Outer<T>): T;
f(x);
declare var x: Pk<Leaf<number>[], any>[][];
)"}},
                             {}, &config, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/a.ts:5114:Instantiations of type 'Un' appear infinitely circular.",
                "/.src/a.ts:2345:Argument of type 'Pk<Leaf<number>[], any>[][]' is not assignable to parameter of type "
                "'Leaf<unknown>[][]'.",
            }));
}

// Some<"b"> reduces to never, so WithCall<"b", ...> has one call signature and WithCall<"a", ...> has two. tsgo panics
// on this comparison.
TEST(Checker, ComparesReferencesToOneInterfaceWithDifferentSignatureCounts) {
  TestConfiguration config = {{"strict", "true"}, {"target", "es2022"}};
  auto result = compileFiles({{"/.src/a.ts", R"(
type Some<T> = { k: T } & { k: "a"; (): void };
interface WithCall<T, V> extends Some<T> { (): void; k: any; v: () => V }
declare let one: WithCall<"b", number>;
export let two: WithCall<"a", void> = one;
type Other<T> = { k: T } & { k: "a"; (x: string): number };
interface Overloaded<T, V> extends Other<T> { (): void; k: any; v: () => V }
declare let single: Overloaded<"b", number>;
export let both: Overloaded<"a", void> = single;
)"}},
                             {}, &config, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{"/.src/a.ts:2322:Type 'Overloaded<\"b\", number>' is not assignable to type "
                                      "'Overloaded<\"a\", void>'."}));
}

#ifdef TSPP_CENSUS
TEST(Census, SeparateProgramsWithSameVirtualFilenameProduceDistinctRows) {
  const char* kVirtualPath = "/.src/census_distinct_programs.ts";
  size_t before = census::countRowsForFileForTest(kVirtualPath);
  TestConfiguration cfg1 = {{"strict", "true"}, {"target", "es2022"}};
  TestConfiguration cfg2 = {{"strict", "false"}, {"target", "es2022"}};
  auto r1 = compileFiles({{kVirtualPath, "export const x = 1;\n"}}, {}, &cfg1, nullptr,
                         tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  auto r2 = compileFiles({{kVirtualPath, "export const x = 1;\n"}}, {}, &cfg2, nullptr,
                         tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(r1->error, "");
  ASSERT_EQ(r2->error, "");
  // compileFiles creates both preProgram and program per compilation, each with its own censusProgramId.
  EXPECT_GE(census::countRowsForFileForTest(kVirtualPath) - before, 2U);
}
#endif

}  // namespace
}  // namespace tspp::checker
