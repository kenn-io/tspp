// Ports of tsc/internal/ast/symbol_test.go that apply to C++, plus symbol table behavior.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "ast/ast.hpp"

namespace tspp::ast {
namespace {

TEST(Symbol, Accessors) {
  core::Arena arena;
  Symbol* symbol = newSymbol(arena);
  EXPECT_EQ(symbol->flags(), SymbolFlags::None);
  EXPECT_EQ(symbol->name(), "");
  EXPECT_TRUE(symbol->declarations().empty());
  EXPECT_EQ(symbol->members(), nullptr);
  EXPECT_EQ(symbol->exports(), nullptr);
  EXPECT_EQ(symbol->exportSymbol(), nullptr);

  NodeFactory f;
  Node* declaration = f.newIdentifier("C");
  Symbol* member = newSymbol(arena);
  Symbol* exportSymbol = newSymbol(arena);
  Node* declarations[] = {declaration};
  symbol->setFlags(SymbolFlags::Class | SymbolFlags::Transient);
  symbol->setName("C");
  symbol->setDeclarations(arena, declarations);
  symbol->setValueDeclaration(declaration);
  symbol->setMembers(symbolTableOf(arena, "member", member), arena);
  symbol->setExportSymbol(exportSymbol, arena);
  EXPECT_EQ(symbol->flags(), SymbolFlags::Class | SymbolFlags::Transient);
  EXPECT_EQ(symbol->name(), "C");
  EXPECT_EQ(symbol->declarations()[0], declaration);
  EXPECT_EQ(symbol->members()->get("member"), member);
  EXPECT_EQ(symbol->exportSymbol(), exportSymbol);

  symbol->setMembers(nullptr, arena);
  symbol->setExportSymbol(nullptr, arena);
  EXPECT_EQ(symbol->members(), nullptr);
  EXPECT_EQ(symbol->exportSymbol(), nullptr);
}

TEST(Symbol, TableInitialization) {
  core::Arena arena;
  Symbol* symbol = newSymbol(arena);
  Symbol* member = newSymbol(arena);
  getMembers(symbol, arena)->set(arena, "member", member);
  EXPECT_EQ(symbol->members()->get("member"), member);
  EXPECT_EQ(getMembers(symbol, arena)->get("member"), member);
  symbol->setMembers(nullptr, arena);
  EXPECT_NE(getMembers(symbol, arena), nullptr);
  EXPECT_EQ(symbol->members()->size(), 0u);
}

TEST(Symbol, SharedData) {
  core::Arena arena;
  Symbol* symbol = newSymbol(arena);
  Symbol* alias = newSymbol(arena);
  alias->setSymbolData(symbol);
  Symbol* member = newSymbol(arena);
  alias->setMembers(symbolTableOf(arena, "member", member), arena);
  EXPECT_EQ(symbol->members()->get("member"), member);
  symbol->setMembers(nullptr, arena);
  EXPECT_EQ(alias->members(), nullptr);
}

TEST(Symbol, AppendDeclarationGrows) {
  core::Arena arena;
  NodeFactory f;
  Symbol* symbol = newSymbol(arena);
  std::vector<Node*> nodes;
  for (int i = 0; i < 10; i++) {
    nodes.push_back(f.newIdentifier("x"));
    symbol->appendDeclaration(arena, nodes.back());
  }
  ASSERT_EQ(symbol->declarations().size(), nodes.size());
  for (size_t i = 0; i < nodes.size(); i++) {
    EXPECT_EQ(symbol->declarations()[i], nodes[i]);
  }
}

Symbol* named(core::Arena& arena, std::string_view name) {
  Symbol* s = newSymbol(arena);
  s->setName(arena.copyString(name));
  return s;
}

TEST(SymbolTable, KeepsInsertionOrderAcrossTheHashIndex) {
  core::Arena arena;
  SymbolTable* table = newSymbolTable(arena);
  std::vector<Symbol*> symbols;
  // More entries than linearMax, so lookups go through the hash index.
  for (int i = 0; i < 40; i++) {
    symbols.push_back(named(arena, "s" + std::to_string(i)));
    table->set(arena, symbols.back()->name(), symbols.back());
  }
  ASSERT_EQ(table->size(), symbols.size());
  for (size_t i = 0; i < symbols.size(); i++) {
    EXPECT_EQ(table->keyAt(i), symbols[i]->name());
    EXPECT_EQ(table->get(symbols[i]->name()), symbols[i]);
  }
  EXPECT_EQ(table->get("missing"), nullptr);

  // Replacing keeps the position; erasing shifts later entries down and keeps lookups working.
  Symbol* replacement = named(arena, "s3");
  table->set(arena, "s3", replacement);
  EXPECT_EQ(table->symbolAt(3), replacement);
  table->erase("s1");
  EXPECT_EQ(table->size(), symbols.size() - 1);
  EXPECT_EQ(table->keyAt(1), "s2");
  EXPECT_EQ(table->get("s1"), nullptr);
  EXPECT_EQ(table->get("s39"), symbols[39]);
}

TEST(SymbolTable, ReusesClearedTableWithoutChangingEarlierClones) {
  core::Arena arena;
  SymbolTable* table = newSymbolTable(arena);
  auto fill = [&](std::string_view prefix, size_t count) {
    for (size_t i = 0; i < count; ++i) {
      Symbol* sym = named(arena, std::string(prefix) + std::to_string(i));
      ASSERT_TRUE(table->addIfAbsent(arena, sym->name(), sym));
    }
  };
  fill("old", 64);
  SymbolTable* large = table->clone(arena);
  table->clear();
  fill("small", 2);
  EXPECT_EQ(table->get("old1"), nullptr);
  table->reserve(arena, 64);
  EXPECT_EQ(table->get("small1"), table->symbolAt(1));
  fill("new", 17);
  SymbolTable* reserved = table->clone(arena);
  table->clear();
  fill("again", 40);
  EXPECT_EQ(table->get("small1"), nullptr);
  EXPECT_EQ(table->get("new0"), nullptr);
  EXPECT_EQ(reserved->get("old1"), nullptr);
  EXPECT_EQ(large->get("again0"), nullptr);
  for (const SymbolTable* snapshot : {large, reserved, table}) {
    for (size_t i = 0; i < snapshot->size(); ++i) {
      EXPECT_EQ(snapshot->get(snapshot->keyAt(i)), snapshot->symbolAt(i));
    }
  }
  EXPECT_EQ(large->keyAt(63), "old63");
  EXPECT_EQ(reserved->keyAt(18), "new16");
  EXPECT_EQ(table->keyAt(39), "again39");
}

TEST(SymbolTable, StoresAProxyWhenTheKeyIsNotTheName) {
  core::Arena arena;
  SymbolTable* table = newSymbolTable(arena);
  Symbol* symbol = named(arena, "original");
  EXPECT_TRUE(table->addIfAbsent(arena, "alias", symbol));
  EXPECT_FALSE(table->addIfAbsent(arena, "alias", named(arena, "other")));
  EXPECT_EQ(table->keyAt(0), "alias");
  EXPECT_EQ(table->symbolAt(0), symbol);
  EXPECT_EQ(table->get("alias"), symbol);
  EXPECT_EQ(table->get("original"), nullptr);
}

TEST(SymbolTable, AProxyKeepsItsKeyWhenTheCallersStringChanges) {
  core::Arena arena;
  SymbolTable* table = newSymbolTable(arena);
  Symbol* symbol = named(arena, "original");
  std::string key = "alias";
  table->set(arena, key, symbol);
  key[1] = 'x';
  EXPECT_EQ(table->keyAt(0), "alias");
  EXPECT_EQ(table->get("alias"), symbol);
  EXPECT_EQ(table->get("axias"), nullptr);
}

TEST(SymbolTable, SmallTablesFindEveryKeyAndNothingElse) {
  core::Arena arena;
  SymbolTable* table = newSymbolTable(arena);
  // Keys with the same length and the same first and last bytes, so a filter built from those collides on them.
  std::vector<Symbol*> symbols;
  for (const char* name : {"aXz", "aYz", "aZz", "", "a", "length", "__proto__"}) {
    symbols.push_back(named(arena, name));
    table->set(arena, name, symbols.back());
  }
  ASSERT_LE(table->size(), SymbolTable::linearMax);
  for (Symbol* symbol : symbols) {
    EXPECT_EQ(table->get(symbol->name()), symbol) << symbol->name();
  }
  for (const char* missing : {"aWz", "b", "lengths", "__proto_", "az"}) {
    EXPECT_EQ(table->get(missing), nullptr) << missing;
  }

  table->erase("aYz");
  EXPECT_EQ(table->get("aYz"), nullptr);
  EXPECT_EQ(table->get("aZz"), symbols[2]);

  SymbolTable* copy = table->clone(arena);
  EXPECT_EQ(copy->get("length"), symbols[5]);
  EXPECT_EQ(copy->get("aYz"), nullptr);

  table->clear();
  EXPECT_EQ(table->get("aXz"), nullptr);
  Symbol* again = named(arena, "aXz");
  table->set(arena, "aXz", again);
  EXPECT_EQ(table->get("aXz"), again);
  EXPECT_EQ(table->get("aZz"), nullptr);
  EXPECT_EQ(copy->get("aZz"), symbols[2]);
}

}  // namespace
}  // namespace tspp::ast
