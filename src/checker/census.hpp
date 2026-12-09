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

#include <cstddef>
#include <cstdint>
#include <iterator>

namespace tspp::ast {
struct SourceFile;
}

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
  Count,
};

// The column names of the report, in Event order.
inline constexpr const char* kEventNames[] = {
    "type_id_tie",         "startup_type_id_tie", "symbol_id_tie",
    "nesting_id_test",     "instantiation_limit", "conditional_depth",
    "type_too_large",      "relation_complexity", "relation_overflow_replay",
    "relation_depth",      "flow_depth",          "resolution_cycle",
    "default_type_cycle",  "signature_reentry",   "variance_restart",
    "cross_file_deferral",
};
static_assert(std::size(kEventNames) == static_cast<size_t>(Event::Count));

#ifdef TSPP_CENSUS
void record(Event event, const ast::SourceFile* file);
void recordCheckTime(const ast::SourceFile* file, int64_t microseconds);
// Writes the report to TSPP_CENSUS_OUT, if set. Called once at exit.
void writeReport();
// With TSPP_ID_TIE_SEED=<n> (n > 0), compareTypes and compareSymbols break ties by a hash of the id and n instead of
// by the id: an experiment that shows how much output depends on the order of tie-breaks.
uint64_t idTieSeed();
uint64_t seededTieKey(uint64_t id);
#define TSPP_CENSUS_RECORD(event) ::tspp::checker::census::record(::tspp::checker::census::Event::event, censusFile_)
#else
#define TSPP_CENSUS_RECORD(event) ((void)0)
#endif

}  // namespace tspp::checker::census
