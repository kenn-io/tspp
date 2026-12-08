#include "workload.hpp"

#include <cmath>
#include <fstream>
#include <random>
#include <sstream>

#include "core/assert.hpp"
#include "core/core.hpp"

namespace tspp::store::workload {

Parameters loadParameters(const std::string& path) {
  std::ifstream in(path);
  if (!in) {
    core::fatal("store-sim: cannot read " + path);
  }
  Parameters p;
  std::string line;
  while (std::getline(in, line)) {
    if (auto hash = line.find('#'); hash != std::string::npos) {
      line.resize(hash);
    }
    auto eq = line.find('=');
    if (eq == std::string::npos) {
      continue;
    }
    std::string name, value;
    std::istringstream(line.substr(0, eq)) >> name;
    std::istringstream(line.substr(eq + 1)) >> value;
    if (name.empty()) {
      continue;
    }
    auto u32 = [&] { return static_cast<uint32_t>(std::stoul(value)); };
    if (name == "files")
      p.files = u32();
    else if (name == "statementsPerFile")
      p.statementsPerFile = u32();
    else if (name == "queriesPerStatement")
      p.queriesPerStatement = u32();
    else if (name == "sharedFraction")
      p.sharedFraction = std::stod(value);
    else if (name == "recordFraction")
      p.recordFraction = std::stod(value);
    else if (name == "orderedFraction")
      p.orderedFraction = std::stod(value);
    else if (name == "diagnosticFraction")
      p.diagnosticFraction = std::stod(value);
    else if (name == "dependencyDepth")
      p.dependencyDepth = u32();
    else if (name == "sharedKeys")
      p.sharedKeys = u32();
    else if (name == "readersPerSharedKey")
      p.readersPerSharedKey = std::stod(value);
    else if (name == "workPerComputation")
      p.workPerComputation = std::stoull(value);
    else if (name == "fileCostSkew")
      p.fileCostSkew = std::stod(value);
    else if (name == "seed")
      p.seed = std::stoull(value);
    else
      core::fatal("store-sim: unknown parameter " + name);
  }
  return p;
}

FileId Workload::addFile() {
  files.push_back(FileSpec{.firstKey = static_cast<Key>(keys.size()), .keyCount = 0, .statements = {}});
  return static_cast<FileId>(files.size() - 1);
}

Key Workload::addKey(FileId file, KeyKind kind, std::vector<Key> deps, bool diagnostic) {
  TSPP_ASSERT(file + 1 == files.size(), "workload: keys are added to the last file");
  keys.push_back(KeyInfo{.file = file, .kind = kind, .diagnostic = diagnostic, .deps = std::move(deps)});
  files[file].keyCount++;
  return static_cast<Key>(keys.size() - 1);
}

Workload generate(const Parameters& p) {
  TSPP_ASSERT(p.files > 0 && p.sharedKeys > 0, "workload: needs files and shared keys");
  std::mt19937_64 rng(p.seed);
  std::uniform_real_distribution<double> unit(0, 1);
  auto pick = [&](size_t n) { return static_cast<size_t>(rng() % n); };
  const uint32_t n = p.files;
  const uint32_t libraryFiles = std::max<uint32_t>(1, n / 10);

  // Pass 1: how many shared keys each file declares (most in library files), how many statements each file has,
  // and which queries are local.
  std::vector<uint32_t> sharedCount(n, 0);
  for (uint32_t i = 0; i < p.sharedKeys; i++) {
    sharedCount[unit(rng) < 0.7 ? pick(libraryFiles) : pick(n)]++;
  }
  std::lognormal_distribution<double> skew(-p.fileCostSkew * p.fileCostSkew / 2, p.fileCostSkew);
  std::vector<std::vector<std::vector<bool>>> isLocal(n);  // [file][statement][query]
  std::vector<uint32_t> localCount(n, 0);
  for (uint32_t f = 0; f < n; f++) {
    double weight = p.fileCostSkew > 0 ? skew(rng) : 1.0;
    auto statements = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(p.statementsPerFile * weight)));
    isLocal[f].resize(statements);
    for (auto& statement : isLocal[f]) {
      for (uint32_t q = 0; q < p.queriesPerStatement; q++) {
        bool local = unit(rng) >= p.sharedFraction;
        statement.push_back(local);
        localCount[f] += local ? 1 : 0;
      }
    }
  }

  // Key numbering: each file's shared keys, then its local keys.
  std::vector<Key> firstKey(n);
  std::vector<Key> sharedKeys, libraryKeys;
  Key next = 0;
  for (uint32_t f = 0; f < n; f++) {
    firstKey[f] = next;
    for (uint32_t i = 0; i < sharedCount[f]; i++) {
      sharedKeys.push_back(next + i);
      if (f < libraryFiles) {
        libraryKeys.push_back(next + i);
      }
    }
    next += sharedCount[f] + localCount[f];
  }

  // Each file imports a set of shared keys, mostly from library files, so a shared key has readersPerSharedKey
  // readers on average.
  auto importsPerFile = std::max<uint32_t>(
      1, static_cast<uint32_t>(std::lround(p.sharedKeys * p.readersPerSharedKey / static_cast<double>(n))));
  std::vector<std::vector<Key>> imports(n);
  for (uint32_t f = 0; f < n; f++) {
    for (uint32_t i = 0; i < importsPerFile; i++) {
      imports[f].push_back(unit(rng) < 0.7 && !libraryKeys.empty() ? libraryKeys[pick(libraryKeys.size())]
                                                                   : sharedKeys[pick(sharedKeys.size())]);
    }
  }

  // Pass 2: create the keys in order. A shared key depends on earlier shared keys; a local key on its file's imports.
  Workload w;
  w.workPerComputation = p.workPerComputation;
  size_t sharedSoFar = 0;
  for (uint32_t f = 0; f < n; f++) {
    FileId file = w.addFile();
    for (uint32_t i = 0; i < sharedCount[f]; i++, sharedSoFar++) {
      double u = unit(rng);
      KeyKind kind = u < p.orderedFraction                      ? KeyKind::Ordered
                     : u < p.orderedFraction + p.recordFraction ? KeyKind::Record
                                                                : KeyKind::Plain;
      std::vector<Key> deps;
      if (sharedSoFar > 0) {
        for (size_t d = pick(p.dependencyDepth + 1); d > 0; d--) {
          deps.push_back(sharedKeys[pick(sharedSoFar)]);
        }
      }
      w.addKey(file, kind, std::move(deps), unit(rng) < p.diagnosticFraction);
    }
    Key nextLocal = static_cast<Key>(w.keys.size());
    for (uint32_t i = 0; i < localCount[f]; i++) {
      std::vector<Key> deps;
      for (size_t d = 1 + pick(3); d > 0; d--) {
        deps.push_back(imports[f][pick(imports[f].size())]);
      }
      w.addKey(file, KeyKind::Local, std::move(deps), unit(rng) < p.diagnosticFraction);
    }
    for (const auto& queries : isLocal[f]) {
      Statement statement;
      for (bool local : queries) {
        statement.queries.push_back(local ? nextLocal++ : imports[f][pick(imports[f].size())]);
      }
      statement.fileDiagnostic = unit(rng) < p.diagnosticFraction;
      w.files[file].statements.push_back(std::move(statement));
    }
    TSPP_ASSERT(w.files[file].firstKey == firstKey[f], "workload: key numbering");
  }
  return w;
}

}  // namespace tspp::store::workload
