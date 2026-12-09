#pragma once

// Not in tsgo. M4 step 0 (docs/superpowers/specs/2026-12-08-m4-parallel-checker-design.md): counts, per checked file,
// the events whose result depends on the order in which a checker computes things. A parallel checker cannot trust
// such a result unless every earlier file is final, so these counts decide how much of a check the serial last
// round would take. Compiled in only when TSPP_CENSUS is defined; otherwise every hook is empty.
//
// With TSPP_CENSUS_OUT set to a path, the process writes one line per file that had an event or was checked:
// the file name, its check time in microseconds, and the count of each event, as tab-separated values. Events
// outside a file's check (checker construction, global diagnostics, emit) are reported under <none>.
// tools/census/summarize.py turns the report into the shares the research doc gives.

#include <ankerl/unordered_dense.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <string_view>

namespace tspp::ast {
struct Node;
struct SourceFile;
struct Symbol;
}  // namespace tspp::ast

namespace tspp::checker::census {

enum class Event : uint8_t {
  TypeIdTieBreak,          // compareTypes ordered two distinct types by creation id, at least one made while checking
  StartupTypeIdTieBreak,   // the same, between two types the checker made before checking any file
  SymbolIdTieBreak,        // compareSymbols ordered two distinct symbols by symbol id
  NestingIdTest,           // isDeeplyNestedType saw enough matches that its id test decided the result
  InstantiationLimit,      // instantiation depth 100, 5M instantiations in a statement, or 1000 conditional tail calls
  ConditionalDepth,        // conditional constraint depth 100
  TypeTooLarge,            // a union, cross product, template literal or tuple too large to represent
  RelationComplexity,      // a relation gave up for complexity
  RelationOverflowReplay,  // a relation reused a cached result that had overflowed
  RelationDepth,           // a relation stopped at 100 levels of nesting
  FlowDepth,               // flow analysis stopped at depth 2000
  ResolutionCycle,         // findResolutionCycleStartIndex found a cycle, from any caller
  DefaultTypeCycle,        // a type parameter's default refers to itself
  SignatureReentry,        // getResolvedSignature kept an inner resolution's result over its own
  VarianceRestart,         // a variance measurement was found in progress (circular)
  CrossFileDeferral,       // checkNodeDeferred added a node of another file than the one being checked
  CheckOnceCrossFile,      // a check-once guard ran while checking a file other than the first declaring file
  EarlierFileDiagnostic,   // a diagnostic was reported on a file earlier in program order than the file being checked
  SerializationDrop,       // a diagnostic was dropped because serializationLevel_ >= maxSerializationLevel
  RelationCutShort,        // a relation returned Maybe because both stacks were deeply nested (expandingFlags == Both)
  RelationUnreliable,      // a relation cached a result carrying ReportsUnmeasurable or ReportsUnreliable
  ContentOrderIdFallback,  // with TSPP_CONTENT_ORDER=1, compareTypes still fell back to creation id after rank +
                           // content
  Count,
};

// The column names of the report, in Event order.
inline constexpr const char* kEventNames[] = {
    "type_id_tie",
    "startup_type_id_tie",
    "symbol_id_tie",
    "nesting_id_test",
    "instantiation_limit",
    "conditional_depth",
    "type_too_large",
    "relation_complexity",
    "relation_overflow_replay",
    "relation_depth",
    "flow_depth",
    "resolution_cycle",
    "default_type_cycle",
    "signature_reentry",
    "variance_restart",
    "cross_file_deferral",
    "check_once_cross_file",
    "earlier_file_diagnostic",
    "serialization_drop",
    "relation_cut_short",
    "relation_unreliable",
    "content_order_id_fallback",
};
static_assert(std::size(kEventNames) == static_cast<size_t>(Event::Count));

enum class Table : uint8_t {
  // Node- and symbol-keyed memo tables (track unique AST pointers + transient/synthetic split).
  ValueSymbol,
  DeclaredType,
  TypeAlias,
  TypeNode,
  ExprType,
  ResolvedSignature,
  ResolvedSymbol,
  AliasTarget,
  MembersAndExports,
  Variance,
  // Type-, instantiation-, and relation-keyed tables (track per-checker counts for 1x vs Nx ratio).
  StructuredMembers,
  TypeReference,
  ObjectInstantiation,
  TypeAliasInstantiation,
  ConditionalInstantiation,
  UnionType,
  IntersectionType,
  CachedType,
  Relation,
  SignatureInstantiation,
  Count,
};

inline constexpr size_t kFirstTypeTable = static_cast<size_t>(Table::StructuredMembers);

inline constexpr const char* kTableNames[] = {
    "value_symbol",
    "declared_type",
    "type_alias",
    "type_node",
    "expr_type",
    "resolved_signature",
    "resolved_symbol",
    "alias_target",
    "members_and_exports",
    "variance",
    "structured_members",
    "type_reference",
    "object_instantiation",
    "type_alias_instantiation",
    "conditional_instantiation",
    "union_type",
    "intersection_type",
    "cached_type",
    "relation",
    "signature_instantiation",
};
static_assert(std::size(kTableNames) == static_cast<size_t>(Table::Count));

#ifdef TSPP_CENSUS
struct TableMissCounts {
  int64_t totalMisses = 0;
  int64_t transientMisses = 0;
  ankerl::unordered_dense::set<uintptr_t> astKeys;
};

struct CheckerDupStats {
  std::array<TableMissCounts, static_cast<size_t>(Table::Count)> tables{};
  std::function<void(CheckerDupStats&)> snapshotMaps;

  void recordKeyedMiss(Table table, uintptr_t key, bool isTransient) {
    auto& t = tables[static_cast<size_t>(table)];
    t.totalMisses++;
    if (isTransient) {
      t.transientMisses++;
    } else if (key != 0) {
      t.astKeys.insert(key);
    }
  }

  void recordTypeMiss(Table table) { tables[static_cast<size_t>(table)].totalMisses++; }
};

bool dupEnabled();
uint64_t nextProgramId();
void registerDupStats(CheckerDupStats* stats);
void unregisterDupStats(CheckerDupStats* stats);
void record(Event event, uint64_t programId, const ast::SourceFile* file);
void recordCheckTime(uint64_t programId, const ast::SourceFile* file, int64_t microseconds);
// Writes the reports to TSPP_CENSUS_OUT and TSPP_CENSUS_DUP_OUT, if set. Called once at exit.
void writeReport();
// Test helper: counts distinct (programId, file) rows recorded for a filename.
size_t countRowsForFileForTest(std::string_view fileName);
// With TSPP_ID_TIE_SEED=<n> (n > 0), compareTypes and compareSymbols break ties by a hash of the id and n instead of
// by the id: an experiment that shows how much output depends on the order of tie-breaks.
uint64_t idTieSeed();
uint64_t seededTieKey(uint64_t id);
// With TSPP_CONTENT_ORDER=1, compareTypes breaks ties by structural rank (height, last syntax, content hash) instead
// of creation id, as Bun's content_order does.
bool useContentOrder();
// With TSPP_NESTING_ORDER=1, isDeeplyNestedType compares type height and relation-stack push order instead of
// creation id, as Bun's nesting_order / is_at_least_as_new does.
bool useNestingOrder();
#define TSPP_CENSUS_RECORD(event) \
  ::tspp::checker::census::record(::tspp::checker::census::Event::event, program_.censusProgramId(), censusFile_)
#define TSPP_CENSUS_SYMBOL_MISS(table, sym)                                                                   \
  do {                                                                                                        \
    if (::tspp::checker::census::dupEnabled() && (sym) != nullptr) {                                          \
      censusDup_.recordKeyedMiss(::tspp::checker::census::Table::table, reinterpret_cast<uintptr_t>(sym),     \
                                 ::tspp::core::hasFlag((sym)->flags(), ::tspp::ast::SymbolFlags::Transient)); \
    }                                                                                                         \
  } while (false)
#define TSPP_CENSUS_NODE_MISS(table, node)                                                                 \
  do {                                                                                                     \
    if (::tspp::checker::census::dupEnabled() && (node) != nullptr) {                                      \
      censusDup_.recordKeyedMiss(                                                                          \
          ::tspp::checker::census::Table::table, reinterpret_cast<uintptr_t>(node),                        \
          ::tspp::core::hasFlag((node)->flags, ::tspp::ast::NodeFlags::Synthesized) || (node)->pos() < 0); \
    }                                                                                                      \
  } while (false)
#define TSPP_CENSUS_TYPE_MISS(table)                                    \
  do {                                                                  \
    if (::tspp::checker::census::dupEnabled()) {                        \
      censusDup_.recordTypeMiss(::tspp::checker::census::Table::table); \
    }                                                                   \
  } while (false)
#else
#define TSPP_CENSUS_RECORD(event) ((void)0)
#define TSPP_CENSUS_SYMBOL_MISS(table, sym) ((void)0)
#define TSPP_CENSUS_NODE_MISS(table, node) ((void)0)
#define TSPP_CENSUS_TYPE_MISS(table) ((void)0)
#endif

}  // namespace tspp::checker::census
