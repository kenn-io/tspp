#pragma once

// Port of tsc/internal/checker/links.go: dense paged link stores keyed by Node* or Symbol*, falling back to a hash
// map for ids outside the dense 16M block range.

#include <cstdint>

#include "ast/ast.hpp"
#include "core/arena.hpp"
#include "core/linkstore.hpp"

namespace tspp::checker {

inline constexpr uint64_t maxPageLinkCount = core::PagedLinkStore<int>::maxEntries;  // 0x100'0000 (16M)

template <class V, core::LinkPages Layout = core::PagedLinkStore<V>::layout>
class NodeLinkStore {
 public:
  explicit NodeLinkStore(core::Arena& arena) : links_(arena), pages_(arena) {}
  NodeLinkStore(const NodeLinkStore&) = delete;
  NodeLinkStore& operator=(const NodeLinkStore&) = delete;

  V* get(ast::Node* node) {
    uint64_t id = gen_.getNodeId(node);
    if (id >= ast::blockIdOffset && id < ast::blockIdOffset + maxPageLinkCount) {
      return pages_.get(id - ast::blockIdOffset);
    }
    return links_.get(id);
  }

  bool has(ast::Node* node) { return tryGet(node) != nullptr; }

  V* tryGet(ast::Node* node) {
    uint64_t id = gen_.getNodeId(node);
    if (id >= ast::blockIdOffset && id < ast::blockIdOffset + maxPageLinkCount) {
      return pages_.tryGet(id - ast::blockIdOffset);
    }
    return links_.tryGet(id);
  }

 private:
  ast::NodeIdGenerator gen_;
  core::LinkStore<uint64_t, V> links_;
  core::PagedLinkStore<V, Layout> pages_;
};

template <class V, core::LinkPages Layout = core::PagedLinkStore<V>::layout>
class SymbolLinkStore {
 public:
  explicit SymbolLinkStore(core::Arena& arena) : links_(arena), pages_(arena) {}
  SymbolLinkStore(const SymbolLinkStore&) = delete;
  SymbolLinkStore& operator=(const SymbolLinkStore&) = delete;

  V* get(ast::Symbol* symbol) {
    uint64_t id = gen_.getSymbolId(symbol);
    if (id >= ast::blockIdOffset && id < ast::blockIdOffset + maxPageLinkCount) {
      return pages_.get(id - ast::blockIdOffset);
    }
    return links_.get(id);
  }

  bool has(ast::Symbol* symbol) { return tryGet(symbol) != nullptr; }

  V* tryGet(ast::Symbol* symbol) {
    uint64_t id = gen_.getSymbolId(symbol);
    if (id >= ast::blockIdOffset && id < ast::blockIdOffset + maxPageLinkCount) {
      return pages_.tryGet(id - ast::blockIdOffset);
    }
    return links_.tryGet(id);
  }

 private:
  ast::SymbolIdGenerator gen_;
  core::LinkStore<uint64_t, V> links_;
  core::PagedLinkStore<V, Layout> pages_;
};

}  // namespace tspp::checker
