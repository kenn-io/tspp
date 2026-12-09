#pragma once

// Ids for the shared store (docs/superpowers/specs/2026-12-07-m4a-store-prototype-design.md).

#include <cstdint>

namespace tspp::store {

// A node or symbol, as a dense index: each file gets a base, and its nodes or symbols count up from it.
using Key = uint32_t;
// A file, by its index in program order.
using FileId = uint32_t;
// A hash-consed record. Published records count up from kFirstRecordId in one shared space; a record a task keeps to
// itself has kLocalBit set and counts from 0 within the task.
using RecordId = uint32_t;
// The number of a commit. Commits are numbered from 1; 0 means "set before tasks start".
using CommitNumber = uint32_t;

inline constexpr RecordId kLocalBit = 1u << 31;
// Published record ids start here. A table of record ids can use the values below as sentinels (a placeholder, or
// "computed, empty" as distinct from 0, "not computed").
inline constexpr RecordId kFirstRecordId = 16;

constexpr bool isLocal(RecordId id) { return (id & kLocalBit) != 0; }

}  // namespace tspp::store
