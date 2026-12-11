// Several threads adding links to one owner's stores at once, as store-mode tasks on threads do. Built under
// ThreadSanitizer by the gate's tsan preset.

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "ast/ast.hpp"
#include "binder/binder.hpp"
#include "checker/links.hpp"
#include "core/arena.hpp"
#include "parser/parser.hpp"

namespace tspp::checker {
namespace {

struct Link {
  uint64_t tag = 0;
  void* extra[3] = {};
};

using Store = SymbolLinkStore<Link, core::LinkPages::Pointers, core::LinkPages::Pointers>;

constexpr size_t kTasks = 4;
// More than one fixed segment of local pages (1024 pages of 64 links each).
constexpr uint32_t kOwnerLocalSymbols = 70000;
constexpr uint32_t kTaskLocalSymbols = 3000;
constexpr uint32_t kFallbackSymbols = 2000;

struct Tasks {
  std::array<uint32_t, kTasks + 1> uids{};
  std::array<Store*, kTasks + 1> stores{};

  static Store* lookup(const void* context, uint32_t uid) {
    const auto* self = static_cast<const Tasks*>(context);
    for (size_t i = 0; i < self->uids.size(); i++) {
      if (self->uids[i] == uid) {
        return self->stores[i];
      }
    }
    return nullptr;
  }
};

ast::SourceFileParseOptions parseOptions(std::string_view name) {
  ast::SourceFileParseOptions opts;
  opts.fileName = tspath::rootedFilePathFromNormalized(name);
  return opts;
}

TEST(DenseLinkStoreConcurrency, TasksAddingTheSameLinksAgreeOnOneRecordEach) {
  std::string source;
  for (int i = 0; i < 300; i++) {
    source += "export const v" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
  }
  auto file = parser::parseSourceFile(parseOptions("/.src/a.ts"), source, core::ScriptKind::TS);
  binder::bindSourceFile(file.get());
  std::array<ast::SourceFile*, 1> files = {file.get()};
  DenseLayout layout = DenseLayout::build(files);

  // Store 0 is the program owner: it holds the AST's links and its own local symbols. Stores 1..kTasks are the
  // other tasks; each forwards AST keys to the owner and another task's local keys to that task.
  Tasks tasks;
  std::vector<std::unique_ptr<core::Arena>> arenas;
  std::vector<std::unique_ptr<Store>> stores;
  for (size_t i = 0; i <= kTasks; i++) {
    tasks.uids[i] = ast::nextFileUid();
    arenas.push_back(std::make_unique<core::Arena>());
    stores.push_back(std::make_unique<Store>(*arenas.back(), &layout, tasks.uids[i]));
    tasks.stores[i] = stores.back().get();
  }
  for (size_t i = 0; i <= kTasks; i++) {
    stores[i]->setShared();
    stores[i]->setOwnerLookup(&Tasks::lookup, &tasks);
    stores[i]->setProgramOwner(stores[0].get());
  }

  std::vector<ast::Symbol*> keys;
  ast::SymbolTable* exports = file->symbol->exports();
  for (size_t i = 0; i < exports->size(); i++) {
    keys.push_back(exports->symbolAt(i));
  }
  ASSERT_GE(keys.size(), 300U);
  core::Arena symbolArena;
  auto addSymbols = [&](uint32_t uid, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
      ast::Symbol* s = ast::newSymbol(symbolArena);
      s->id.store(ast::makeDenseKey(uid, i), std::memory_order_relaxed);
      keys.push_back(s);
    }
  };
  addSymbols(tasks.uids[0], kOwnerLocalSymbols);
  addSymbols(tasks.uids[1], kTaskLocalSymbols);
  for (uint32_t i = 0; i < kFallbackSymbols; i++) {
    keys.push_back(ast::newSymbol(symbolArena));  // no dense key: the owner's keyed fallback
  }

  // Every task thread asks for every key, all starting together.
  std::vector<std::vector<Link*>> got(kTasks, std::vector<Link*>(keys.size()));
  std::atomic<size_t> ready{0};
  std::vector<std::thread> threads;
  for (size_t t = 0; t < kTasks; t++) {
    threads.emplace_back([&, t] {
      ready.fetch_add(1);
      while (ready.load() < kTasks) {
      }
      size_t n = keys.size();
      for (size_t k = 0; k < n; k++) {
        // Every thread walks the keys in the same order, so they compete for each record at about the same time.
        size_t i = k;
        got[t][i] = stores[t + 1]->get(keys[i]);
      }
    });
  }
  for (std::thread& th : threads) {
    th.join();
  }

  for (size_t i = 0; i < keys.size(); i++) {
    Link* first = got[0][i];
    ASSERT_NE(first, nullptr) << i;
    for (size_t t = 1; t < kTasks; t++) {
      ASSERT_EQ(got[t][i], first) << "key " << i;
    }
    // The record lives with the key's owner, so the program owner, which no thread used, finds the same one.
    ASSERT_EQ(stores[0]->tryGet(keys[i]), first) << "key " << i;
  }
}

}  // namespace
}  // namespace tspp::checker
