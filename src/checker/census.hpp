#pragma once

// Not in tsgo. M4 step 0 (docs/superpowers/specs/2026-12-08-m4-parallel-checker-design.md): counts, per checked file,
// the events whose result depends on the order in which a checker computes things. A parallel checker cannot trust
// such a result unless every earlier file is final, so these counts decide how much of a check the serial last
// round would take. Compiled in only when TSPP_CENSUS is defined; otherwise every hook is empty.
//
// With TSPP_CENSUS_OUT set to a path, the process writes one line per file that had an event or was checked:
// the file name, its check time in microseconds, and the count of each event, as tab-separated values.

#include <cstdint>

namespace tspp::ast {
struct SourceFile;
}

namespace tspp::checker::census {

enum class Event : uint8_t {
  TypeIdTieBreak,      // compareTypes ordered two distinct types by creation id
  SymbolIdTieBreak,    // compareSymbols ordered two distinct symbols by symbol id
  NestingIdTest,       // isDeeplyNestedType skipped a matching type because its id was older
  InstantiationLimit,  // instantiation depth 100 or 5M instantiations in a statement
  ConditionalDepth,    // conditional constraint depth 100
  UnionTooComplex,     // a union or cross product too large to represent
  RelationComplexity,  // a relation gave up for complexity or overflow
  RelationDepth,       // a relation stopped at 100 levels of nesting
  FlowDepth,           // flow analysis stopped at depth 2000
  ResolutionCycle,     // pushTypeResolution found a cycle
  VarianceRestart,     // a variance measurement was found in progress (circular)
  CrossFileDeferral,   // checkNodeDeferred added a node of another file than the one being checked
  Count,
};

#ifdef TSPP_CENSUS
void record(Event event, const ast::SourceFile* file);
void recordCheckTime(const ast::SourceFile* file, int64_t microseconds);
// Writes the report to TSPP_CENSUS_OUT, if set. Called once at exit.
void writeReport();
// With TSPP_REVERSE_ID_TIES set, compareTypes and compareSymbols break ties by reverse creation order: an experiment
// that shows how much output depends on creation order.
bool reverseIdTies();
#define TSPP_CENSUS_RECORD(event) ::tspp::checker::census::record(::tspp::checker::census::Event::event, censusFile_)
#else
#define TSPP_CENSUS_RECORD(event) ((void)0)
#endif

}  // namespace tspp::checker::census
