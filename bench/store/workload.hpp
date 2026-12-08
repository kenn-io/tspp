#pragma once

// A synthetic program shaped like a checker's work: files of statements whose queries request results keyed by
// symbols. Shared results are requested by many files (the duplication private checkers repeat); local results are
// about one file's expressions. See docs/superpowers/specs/2026-12-07-m4a-store-prototype-design.md.

#include <cstdint>
#include <string>
#include <vector>

#include "store/ids.hpp"

namespace tspp::store::workload {

struct Parameters {
  uint32_t files = 100;
  uint32_t statementsPerFile = 20;
  uint32_t queriesPerStatement = 4;
  // Share of queries that request a shared result directly; the rest request a local result that depends on some.
  double sharedFraction = 0.3;
  // Shares of shared results that involve records (half intern one, half ask a property of a recent one), or whose
  // answer depends on program order.
  double recordFraction = 0.3;
  double orderedFraction = 0.01;
  // Share of results, and of statements, that report a diagnostic.
  double diagnosticFraction = 0.02;
  // How many other shared results a shared result depends on, at most.
  uint32_t dependencyDepth = 3;
  uint32_t sharedKeys = 2000;
  // Average number of distinct files that request a shared result.
  double readersPerSharedKey = 4;
  // How strongly a file's imports favor the most popular shared results: an import is the shared key at index
  // floor(sharedKeys * u^importSkew) for uniform u, with library results first. 1 is uniform; larger values make a
  // hot core most files need, as real programs have.
  double importSkew = 1;
  // Share of a file's imports taken from shared results declared in the neighborWindow files before it, as a module
  // imports its neighbors; the rest follow importSkew over all shared results.
  double importLocality = 0;
  uint32_t neighborWindow = 32;
  // Iterations of busy work per computed result.
  uint64_t workPerComputation = 200;
  // Spread of statements per file (log-normal sigma); 0 makes every file the same size.
  double fileCostSkew = 0.5;
  uint64_t seed = 1;
};

// One `name = value` per line; `#` starts a comment.
Parameters loadParameters(const std::string& path);

// Local: about one file's expressions. Plain, Record and Ordered: shared results; a Record result interns a record.
// RecordProperty: a property of the record its one dependency (a Record key) interns, cached by the record, so keys
// that reach the same record share it.
enum class KeyKind : uint8_t { Local, Plain, Record, Ordered, RecordProperty };

struct KeyInfo {
  FileId file;
  KeyKind kind;
  bool diagnostic;
  std::vector<Key> deps;
};

struct Statement {
  std::vector<Key> queries;
  bool fileDiagnostic = false;
};

struct FileSpec {
  Key firstKey;
  Key keyCount;
  std::vector<Statement> statements;
};

struct Workload {
  std::vector<KeyInfo> keys;  // indexed by Key; each file's keys are contiguous
  std::vector<FileSpec> files;
  uint64_t workPerComputation = 0;

  // Appends a key to `file`, which must be the last file added.
  Key addKey(FileId file, KeyKind kind, std::vector<Key> deps, bool diagnostic = false);
  FileId addFile();
};

Workload generate(const Parameters& parameters);

}  // namespace tspp::store::workload
