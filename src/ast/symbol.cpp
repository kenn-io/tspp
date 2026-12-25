// Port of tsc/internal/ast/symbol.go.

#include "ast/symbol.hpp"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <cstring>
#include <functional>

#include "ast/ast.hpp"
#include "core/assert.hpp"

namespace tspp::ast {

void Symbol::setDeclarations(core::Arena& arena, std::span<Node* const> value) {
  std::span<Node*> copy = arena.makeArray<Node*>(value.size());
  std::copy(value.begin(), value.end(), copy.begin());
  data->declarations = copy.data();
  data->declarationCount = static_cast<uint32_t>(value.size());
  data->declarationCapacity = static_cast<uint32_t>(value.size());
}

void Symbol::appendDeclaration(core::Arena& arena, Node* node) {
  if (data->declarationCount == data->declarationCapacity) {
    uint32_t capacity = std::max<uint32_t>(2, data->declarationCapacity * 2);
    std::span<Node*> grown = arena.makeArray<Node*>(capacity);
    std::copy(data->declarations, data->declarations + data->declarationCount, grown.begin());
    data->declarations = grown.data();
    data->declarationCapacity = capacity;
  }
  data->declarations[data->declarationCount++] = node;
}

SymbolExtra* Symbol::ensureExtra(core::Arena& arena) {
  if (data->extra == nullptr) {
    data->extra = arena.make<SymbolExtra>();
  }
  return data->extra;
}

void Symbol::setMembers(SymbolTable* value, core::Arena& arena) {
  if (value != nullptr || data->extra != nullptr) {
    ensureExtra(arena)->members = value;
  }
}

void Symbol::setExports(SymbolTable* value, core::Arena& arena) {
  if (value != nullptr || data->extra != nullptr) {
    ensureExtra(arena)->exports = value;
  }
}

void Symbol::setExportSymbol(Symbol* value, core::Arena& arena) {
  if (value != nullptr || data->extra != nullptr) {
    ensureExtra(arena)->exportSymbol = value;
  }
}

Symbol* newSymbol(core::Arena& arena) {
  Symbol* symbol = arena.make<Symbol>();
  symbol->data = arena.make<SymbolData>();
  return symbol;
}

// Returns the owning file of a published binder symbol, or nullptr for a non-file-owned symbol, even if it borrows
// declarations from a file. Ownership recovery walks only the first declaration's AST parents.
SourceFile* getSourceFileOfSymbol(Symbol* symbol) {
  TSPP_ASSERT(symbol != nullptr, "Expected a symbol");
  if (core::hasFlag(symbol->flags(), SymbolFlags::Transient)) {
    return nullptr;
  }
  if (symbol->declarations().empty()) {
    // A class's implicit prototype has no declaration of its own.
    TSPP_ASSERT(core::hasFlag(symbol->flags(), SymbolFlags::Prototype), "File-bound symbol has no declarations");
    TSPP_ASSERT(symbol->parent() != nullptr && core::hasFlag(symbol->parent()->flags(), SymbolFlags::Class),
                "Prototype has no declaring class");
    symbol = symbol->parent();
    TSPP_ASSERT(!core::hasFlag(symbol->flags(), SymbolFlags::Transient), "Prototype parent is not file-bound");
    TSPP_ASSERT(!symbol->declarations().empty(), "Prototype parent has no declarations");
  }
  SourceFile* file = getSourceFileOfNode(symbol->declarations()[0]);
  TSPP_ASSERT(file != nullptr, "File-bound declaration has no source file");
  return file;
}

bool Symbol::isExternalModule() const {
  return core::hasFlag(flags(), SymbolFlags::Module) && isAmbientModuleSymbolName(name());
}

bool Symbol::isStatic() const {
  if (valueDeclaration() == nullptr) {
    return false;
  }
  return core::hasFlag(valueDeclaration()->modifierFlags(), ModifierFlags::Static);
}

SymbolFlags Symbol::combinedLocalAndExportSymbolFlags() const {
  if (exportSymbol() != nullptr) {
    return flags() | exportSymbol()->flags();
  }
  return flags();
}

// SymbolTable

namespace {

uint64_t hashKey(std::string_view key) { return ankerl::unordered_dense::hash<std::string_view>{}(key); }

// Two filter bits from the key's length and its first and last bytes, cheaper than hashing the whole key.
uint64_t filterBits(std::string_view key) {
  uint32_t h = static_cast<uint32_t>(key.size()) * 0x9E3779B1u;
  if (!key.empty()) {
    h ^= static_cast<uint8_t>(key.front()) * 0x85EBCA6Bu;
    h ^= static_cast<uint8_t>(key.back()) * 0xC2B2AE35u;
  }
  h ^= h >> 15;
  h *= 0x2C1B3C6Du;
  return (uint64_t{1} << (h >> 26)) | (uint64_t{1} << ((h >> 20) & 63));
}

Symbol* makeEntry(core::Arena& arena, std::string_view key, Symbol* symbol) {
  if (key == symbol->name()) {
    return symbol;
  }
  Symbol* proxy = newSymbol(arena);
  proxy->flags_ = SymbolFlags::NameProxy;
  // The key can be a caller's temporary string, and the table outlives it.
  proxy->data->name = arena.copyString(key);
  proxy->data->parent = symbol;
  return proxy;
}

size_t indexSizeFor(size_t n) {
  size_t size = 32;
  while (size * 3 < n * 4) {
    size *= 2;
  }
  return size;
}

}  // namespace

SymbolTable* newSymbolTable(core::Arena& arena) { return arena.make<SymbolTable>(); }

SymbolTable* newSymbolTableWithCapacity(core::Arena& arena, size_t capacity) {
  SymbolTable* table = newSymbolTable(arena);
  table->reserve(arena, capacity);
  return table;
}

SymbolTable* symbolTableOf(core::Arena& arena, std::string_view name, Symbol* symbol) {
  SymbolTable* table = newSymbolTable(arena);
  table->set(arena, name, symbol);
  return table;
}

Symbol* SymbolTable::symbolAt(size_t i) const {
  Symbol* symbol = entries_[i];
  if (symbol->flags_ == SymbolFlags::NameProxy) {
    symbol = symbol->data->parent;
  }
  return symbol;
}

int32_t SymbolTable::find(std::string_view key) const {
  if (indexSize_ == 0) {
    uint64_t bits = filterBits(key);
    if ((filter_ & bits) != bits) {
      return -1;
    }
  } else {
    uint64_t mask = indexSize_ - 1;
    for (uint64_t slot = hashKey(key) & mask;; slot = (slot + 1) & mask) {
      int32_t p = index_[slot];
      if (p == 0) {
        return -1;
      }
      if (keyAt(static_cast<size_t>(p - 1)) == key) {
        return p - 1;
      }
    }
  }
  for (size_t i = 0; i < size_; i++) {
    if (keyAt(i) == key) {
      return static_cast<int32_t>(i);
    }
  }
  return -1;
}

Symbol* SymbolTable::get(std::string_view key) const {
  int32_t i = find(key);
  return i >= 0 ? symbolAt(static_cast<size_t>(i)) : nullptr;
}

void SymbolTable::set(core::Arena& arena, std::string_view key, Symbol* symbol) { setOrAdd(arena, key, symbol, true); }

bool SymbolTable::addIfAbsent(core::Arena& arena, std::string_view key, Symbol* symbol) {
  return setOrAdd(arena, key, symbol, false);
}

bool SymbolTable::setOrAdd(core::Arena& arena, std::string_view key, Symbol* symbol, bool replace) {
  if (int32_t i = find(key); i >= 0) {
    if (replace) {
      entries_[i] = makeEntry(arena, key, symbol);
    }
    return replace;
  }
  size_t i = size_;
  if (size_ == capacity_) {
    // Most tables hold one or two entries, so start with room for two rather than growing from one.
    size_t capacity = capacity_ == 0 ? 2 : capacity_ * 2;
    std::span<Symbol*> grown = arena.makeArray<Symbol*>(capacity);
    std::copy(entries_, entries_ + size_, grown.begin());
    entries_ = grown.data();
    capacity_ = static_cast<uint32_t>(capacity);
  }
  entries_[size_++] = makeEntry(arena, key, symbol);
  filter_ |= filterBits(key);
  if (indexSize_ != 0 && size_ * 4 <= indexSize_ * 3) {
    insertIndex(key, i);
  } else if (size_ > linearMax) {
    buildIndex(arena, indexSizeFor(size_));
  }
  return true;
}

void SymbolTable::insertIndex(std::string_view key, size_t i) {
  uint64_t mask = indexSize_ - 1;
  uint64_t slot = hashKey(key) & mask;
  while (index_[slot] != 0) {
    slot = (slot + 1) & mask;
  }
  index_[slot] = static_cast<int32_t>(i + 1);
}

void SymbolTable::buildIndex(core::Arena& arena, size_t indexLen) {
  if (indexCapacity_ < indexLen) {
    index_ = arena.makeArray<int32_t>(indexLen).data();
    indexCapacity_ = static_cast<uint32_t>(indexLen);
  } else {
    std::fill_n(index_, indexLen, 0);
  }
  indexSize_ = static_cast<uint32_t>(indexLen);
  for (size_t i = 0; i < size_; i++) {
    insertIndex(keyAt(i), i);
  }
}

void SymbolTable::erase(std::string_view key) {
  int32_t d = find(key);
  if (d < 0) {
    return;
  }
  std::copy(entries_ + d + 1, entries_ + size_, entries_ + d);
  size_--;
  if (indexSize_ != 0) {
    std::fill(index_, index_ + indexSize_, 0);
    for (size_t i = 0; i < size_; i++) {
      insertIndex(keyAt(i), i);
    }
  }
}

void SymbolTable::clear() {
  // A large table can be reused for many small layouts. Rebuild only the active part of its index
  // when the next table crosses linearMax. No entry past size_ is visible.
  size_ = 0;
  indexSize_ = 0;
  filter_ = 0;
}

SymbolTable* SymbolTable::clone(core::Arena& arena) const {
  SymbolTable* copy = newSymbolTable(arena);
  if (size_ != 0) {
    std::span<Symbol*> entries = arena.makeArray<Symbol*>(size_);
    std::copy(entries_, entries_ + size_, entries.begin());
    copy->entries_ = entries.data();
    copy->size_ = size_;
    copy->capacity_ = size_;
    copy->filter_ = filter_;
  }
  if (size_ > linearMax) {
    size_t indexLen = indexSizeFor(size_);
    if (indexLen == indexSize_) {
      copy->index_ = arena.copyArray<int32_t>({index_, indexLen}).data();
      copy->indexCapacity_ = copy->indexSize_ = indexSize_;
    } else {
      copy->buildIndex(arena, indexLen);
    }
  }
  return copy;
}

void SymbolTable::reserve(core::Arena& arena, size_t capacity) {
  if (capacity > capacity_) {
    std::span<Symbol*> grown = arena.makeArray<Symbol*>(capacity);
    std::copy(entries_, entries_ + size_, grown.begin());
    entries_ = grown.data();
    capacity_ = static_cast<uint32_t>(capacity);
  }
  if (capacity > linearMax) {
    size_t indexLen = indexSizeFor(capacity);
    if (indexSize_ < indexLen) {
      buildIndex(arena, indexLen);
    }
  }
}

}  // namespace tspp::ast
