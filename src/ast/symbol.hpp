#pragma once

// Port of tsc/internal/ast/symbol.go: symbols and insertion-ordered symbol tables.
//
// Symbols, their data and their tables live in the arena of the file that binds them, so every type here is
// trivially destructible. A table grows by copying into a larger arena array; the old array stays in the arena
// until the file is released, as Go's old backing arrays stay until collected.

#include <atomic>
#include <cstdint>
#include <span>
#include <string_view>

#include "ast/checkflags.gen.hpp"
#include "ast/node.hpp"
#include "ast/symbolflags.gen.hpp"
#include "core/arena.hpp"
#include "core/function_ref.hpp"

namespace tspp::ast {

class SymbolTable;

struct SymbolExtra {
  SymbolTable* members = nullptr;
  SymbolTable* exports = nullptr;
  Symbol* exportSymbol = nullptr;
};

// Every symbol references a SymbolData that may be shared with other symbols.
struct SymbolData {
  std::string_view name;
  // Go's []*Node, appended to as declarations merge: count used slots out of capacity.
  Node** declarations = nullptr;
  uint32_t declarationCount = 0;
  uint32_t declarationCapacity = 0;
  Node* valueDeclaration = nullptr;
  Symbol* parent = nullptr;
  SymbolExtra* extra = nullptr;
};

// Symbol stores flags, checkFlags, and id uniquely for every symbol instance, but may share SymbolData with other
// symbols, so that instantiated symbols in the checker can all share the same underlying data.
struct Symbol {
  SymbolFlags flags_ = SymbolFlags::None;
  CheckFlags checkFlags_ = CheckFlags::None;  // Non-zero only in transient symbols created by Checker
  std::atomic<uint64_t> id{0};
  SymbolData* data = nullptr;

  SymbolFlags flags() const { return flags_; }
  // Store-mode tasks on several threads may add flags to a shared transient symbol (orCheckFlags) while others read.
  CheckFlags checkFlags() const {
    return std::atomic_ref(const_cast<CheckFlags&>(checkFlags_)).load(std::memory_order_relaxed);
  }
  std::string_view name() const { return data->name; }
  std::span<Node* const> declarations() const { return {data->declarations, data->declarationCount}; }
  Node* valueDeclaration() const { return data->valueDeclaration; }
  Symbol* parent() const { return data->parent; }
  SymbolTable* members() const { return data->extra == nullptr ? nullptr : data->extra->members; }
  SymbolTable* exports() const { return data->extra == nullptr ? nullptr : data->extra->exports; }
  Symbol* exportSymbol() const { return data->extra == nullptr ? nullptr : data->extra->exportSymbol; }

  void setFlags(SymbolFlags value) { flags_ = value; }
  void setCheckFlags(CheckFlags value) { checkFlags_ = value; }
  // Adds flags in one atomic step, publishing what the caller computed before.
  void orCheckFlags(CheckFlags value) {
    std::atomic_ref ref(checkFlags_);
    CheckFlags old = ref.load(std::memory_order_relaxed);
    while (!ref.compare_exchange_weak(old, old | value, std::memory_order_release, std::memory_order_relaxed)) {
    }
  }
  void setName(std::string_view value) { data->name = value; }
  void setDeclarations(core::Arena& arena, std::span<Node* const> value);
  // Go's SetDeclarations(append(Declarations(), node)).
  void appendDeclaration(core::Arena& arena, Node* node);
  void setValueDeclaration(Node* value) { data->valueDeclaration = value; }
  void setParent(Symbol* value) { data->parent = value; }
  SymbolExtra* ensureExtra(core::Arena& arena);
  void setMembers(SymbolTable* value, core::Arena& arena);
  void setExports(SymbolTable* value, core::Arena& arena);
  void setExportSymbol(Symbol* value, core::Arena& arena);
  // Initializes this symbol's data with the data of another symbol, so the two share it.
  void setSymbolData(Symbol* other) { data = other->data; }

  bool isExternalModule() const;
  bool isStatic() const;
  // See comment on `declareModuleMember` in `binder.go`.
  SymbolFlags combinedLocalAndExportSymbolFlags() const;
};

static_assert(sizeof(Symbol) == 24, "ast::Symbol must remain 24 bytes");

// Go's NewSymbol: a symbol with its own data.
Symbol* newSymbol(core::Arena& arena);

SourceFile* getSourceFileOfSymbol(Symbol* symbol);

// A SymbolTable maps names to symbols and iterates in insertion order, like Strada's Map, so that iterating a table
// is deterministic and visits symbols in the order the binder and checker added them. A null SymbolTable* is an
// empty table that can be read and iterated but not written, like a nil map.
//
// The entries are kept in insertion order in one array. Most tables are small, so a table is searched linearly
// until it has more than symbolTableLinearMax entries, and only then gets a hash index of entry positions. An entry
// does not store its key as the key is almost always the symbol's own name. In the rare cases when a symbol has a
// different name, the table stores a proxy symbol with the new name and a reference to the original symbol in the
// parent field.
//
// A table must not be changed with set or erase while it is being iterated.
class SymbolTable {
 public:
  static constexpr size_t linearMax = 16;

  std::string_view keyAt(size_t i) const { return entries_[i]->name(); }
  Symbol* symbolAt(size_t i) const;
  // Entries in insertion order, including name proxies. Use symbolAt to unwrap aliases.
  std::span<Symbol* const> rawEntries() const { return {entries_, size_}; }
  // The entry's index, or -1.
  int32_t find(std::string_view key) const;
  size_t size() const { return size_; }
  Symbol* get(std::string_view key) const;
  // Replaces the symbol of an existing key in place, keeping its position, or adds the key at the end.
  void set(core::Arena& arena, std::string_view key, Symbol* symbol);
  // Adds the symbol only if the key is not already present and returns true if the symbol was added.
  bool addIfAbsent(core::Arena& arena, std::string_view key, Symbol* symbol);
  void erase(std::string_view key);
  void clear();
  SymbolTable* clone(core::Arena& arena) const;
  void reserve(core::Arena& arena, size_t capacity);

 private:
  bool setOrAdd(core::Arena& arena, std::string_view key, Symbol* symbol, bool replace);
  void insertIndex(std::string_view key, size_t i);
  void buildIndex(core::Arena& arena, size_t indexLen);

  Symbol** entries_ = nullptr;
  uint32_t size_ = 0;
  uint32_t capacity_ = 0;
  int32_t* index_ = nullptr;  // open addressing table of entry positions plus one (0 is empty), only past linearMax
  uint32_t indexSize_ = 0;
  uint32_t indexCapacity_ = 0;
  // A Bloom filter of the keys of a table without an index, two bits per key. Most lookups in small tables miss (a
  // property lookup walks the apparent type's tables down to Object's), and the filter answers most misses without
  // reading the entries, each of which is two dependent loads away from its name.
  uint64_t filter_ = 0;
};

SymbolTable* newSymbolTable(core::Arena& arena);
SymbolTable* newSymbolTableWithCapacity(core::Arena& arena, size_t capacity);
SymbolTable* symbolTableOf(core::Arena& arena, std::string_view name, Symbol* symbol);

// Size and find are null-safe, as Go's methods on a nil *SymbolMap are.
inline size_t symbolTableSize(const SymbolTable* table) { return table == nullptr ? 0 : table->size(); }
inline Symbol* symbolTableGet(const SymbolTable* table, std::string_view key) {
  return table == nullptr ? nullptr : table->get(key);
}

// "\xFE" is an invalid UTF-8 sequence, so it never occurs in an IdentifierName.
inline constexpr std::string_view internalSymbolNamePrefix = "\xFE";
// Go EscapeInternalSymbolName: an internal name's prefix becomes `__`.
inline std::string escapeInternalSymbolName(std::string_view name) {
  if (name.starts_with(internalSymbolNamePrefix)) {
    return "__" + std::string(name.substr(internalSymbolNamePrefix.size()));
  }
  return std::string(name);
}
inline constexpr std::string_view internalSymbolNameCall =
    "\xFE"
    "call";  // Call signatures
inline constexpr std::string_view internalSymbolNameConstructor =
    "\xFE"
    "constructor";  // Constructor implementations
inline constexpr std::string_view internalSymbolNameNew =
    "\xFE"
    "new";  // Constructor signatures
inline constexpr std::string_view internalSymbolNameIndex =
    "\xFE"
    "index";  // Index signatures
inline constexpr std::string_view internalSymbolNameExportStar =
    "\xFE"
    "export";  // Module export * declarations
inline constexpr std::string_view internalSymbolNameGlobal =
    "\xFE"
    "global";  // Global self-reference
inline constexpr std::string_view internalSymbolNameMissing =
    "\xFE"
    "missing";  // Indicates missing symbol
inline constexpr std::string_view internalSymbolNameType =
    "\xFE"
    "type";  // Anonymous type literal symbol
inline constexpr std::string_view internalSymbolNameObject =
    "\xFE"
    "object";  // Anonymous object literal declaration
inline constexpr std::string_view internalSymbolNameJSXAttributes =
    "\xFE"
    "jsxAttributes";
inline constexpr std::string_view internalSymbolNameClass =
    "\xFE"
    "class";  // Unnamed class expression
inline constexpr std::string_view internalSymbolNameFunction =
    "\xFE"
    "function";  // Unnamed function expression
inline constexpr std::string_view internalSymbolNameComputed =
    "\xFE"
    "computed";  // Computed name with dynamic name
inline constexpr std::string_view internalSymbolNameAssignmentDeclaration =
    "\xFE"
    "assignment";
inline constexpr std::string_view internalSymbolNameInstantiationExpression =
    "\xFE"
    "instantiationExpression";
inline constexpr std::string_view internalSymbolNameImportAttributes =
    "\xFE"
    "importAttributes";
inline constexpr std::string_view internalSymbolNameExportEquals = "export=";  // Export assignment symbol
inline constexpr std::string_view internalSymbolNameDefault = "default";       // Default export symbol
inline constexpr std::string_view internalSymbolNameThis = "this";
inline constexpr std::string_view internalSymbolNameModuleExports = "module.exports";

}  // namespace tspp::ast
