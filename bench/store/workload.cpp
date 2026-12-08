#include "workload.hpp"

#include <algorithm>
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
    else if (name == "importSkew")
      p.importSkew = std::stod(value);
    else if (name == "importLocality")
      p.importLocality = std::stod(value);
    else if (name == "neighborWindow")
      p.neighborWindow = static_cast<uint32_t>(std::stoul(value));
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
  std::vector<Key> sharedKeys;
  Key next = 0;
  for (uint32_t f = 0; f < n; f++) {
    firstKey[f] = next;
    for (uint32_t i = 0; i < sharedCount[f]; i++) {
      sharedKeys.push_back(next + i);
    }
    next += sharedCount[f] + localCount[f];
  }

  // Each file imports a set of shared keys, favoring popular ones by importSkew, so a shared key has
  // readersPerSharedKey readers on average.
  auto importsPerFile = std::max<uint32_t>(
      1, static_cast<uint32_t>(std::lround(p.sharedKeys * p.readersPerSharedKey / static_cast<double>(n))));
  std::vector<std::vector<Key>> imports(n);
  for (uint32_t f = 0; f < n; f++) {
    for (uint32_t i = 0; i < importsPerFile; i++) {
      // A neighbor's result: one declared in the neighborWindow files before this one.
      uint32_t lo = f > p.neighborWindow ? f - p.neighborWindow : 0;
      Key from = firstKey[lo], to = firstKey[f] + sharedCount[f];
      size_t first =
          static_cast<size_t>(std::lower_bound(sharedKeys.begin(), sharedKeys.end(), from) - sharedKeys.begin());
      size_t last =
          static_cast<size_t>(std::lower_bound(sharedKeys.begin(), sharedKeys.end(), to) - sharedKeys.begin());
      if (last > first && unit(rng) < p.importLocality) {
        imports[f].push_back(sharedKeys[first + pick(last - first)]);
        continue;
      }
      // Shared keys are in declaration order, library files first, which is also their popularity order.
      auto index = static_cast<size_t>(static_cast<double>(sharedKeys.size()) * std::pow(unit(rng), p.importSkew));
      imports[f].push_back(sharedKeys[std::min(index, sharedKeys.size() - 1)]);
    }
  }

  // Pass 2: create the keys in order. A shared key depends on earlier shared keys; a local key on its file's imports.
  Workload w;
  w.workPerComputation = p.workPerComputation;
  size_t sharedSoFar = 0;
  std::vector<Key> recordKeys;  // the Record keys created so far
  for (uint32_t f = 0; f < n; f++) {
    FileId file = w.addFile();
    for (uint32_t i = 0; i < sharedCount[f]; i++, sharedSoFar++) {
      double u = unit(rng);
      KeyKind kind = u < p.orderedFraction                      ? KeyKind::Ordered
                     : u < p.orderedFraction + p.recordFraction ? KeyKind::Record
                                                                : KeyKind::Plain;
      std::vector<Key> deps;
      if (sharedSoFar > 0) {
        // Like imports, a result mostly depends on results declared nearby, and otherwise on the popular core.
        uint32_t lo = f > p.neighborWindow ? f - p.neighborWindow : 0;
        size_t nearby = static_cast<size_t>(
            std::lower_bound(sharedKeys.begin(), sharedKeys.begin() + static_cast<std::ptrdiff_t>(sharedSoFar),
                             firstKey[lo]) -
            sharedKeys.begin());
        for (size_t d = pick(p.dependencyDepth + 1); d > 0; d--) {
          if (sharedSoFar > nearby && unit(rng) < p.importLocality) {
            deps.push_back(sharedKeys[nearby + pick(sharedSoFar - nearby)]);
          } else {
            auto index = static_cast<size_t>(static_cast<double>(sharedSoFar) * std::pow(unit(rng), p.importSkew));
            deps.push_back(sharedKeys[std::min(index, sharedSoFar - 1)]);
          }
        }
      }
      // Half of the record share asks for a property of a recently interned record instead, cached by the record.
      if (kind == KeyKind::Record && !recordKeys.empty() && u >= p.orderedFraction + p.recordFraction / 2) {
        size_t recent = std::min<size_t>(recordKeys.size(), 64);
        w.addKey(file, KeyKind::RecordProperty, {recordKeys[recordKeys.size() - 1 - pick(recent)]});
        continue;
      }
      Key key = w.addKey(file, kind, std::move(deps), unit(rng) < p.diagnosticFraction);
      if (kind == KeyKind::Record) {
        recordKeys.push_back(key);
      }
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
