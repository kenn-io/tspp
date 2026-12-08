#include "executors.hpp"

#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/task_arena.h>

#include <atomic>
#include <cstdio>
#include <set>
#include <string>
#include <string_view>

#include "store/ordered.hpp"
#include "store/program.hpp"
#include "store/records.hpp"
#include "store/table.hpp"
#include "store/task.hpp"

namespace tspp::store::workload {

namespace {

// A value in 1..2^31-1: non-zero, and never a task-local record id.
uint32_t finish(uint64_t h) { return static_cast<uint32_t>(h % 0x7ffffffeull) + 1; }

uint64_t mix(uint64_t a, uint64_t b) {
  uint64_t x = a ^ (b + 0x9e3779b97f4a7c15ull + (a << 6) + (a >> 2));
  x ^= x >> 31;
  x *= 0xbf58476d1ce4e5b9ull;
  return x ^ (x >> 29);
}

// The calibrated cost of computing a result. Its output feeds the result, so it is not optimized away.
uint64_t work(uint64_t seed, uint64_t iterations) {
  uint64_t x = seed;
  for (uint64_t i = 0; i < iterations; i++) {
    x = x * 6364136223846793005ull + 1442695040888963407ull;
  }
  return x;
}

// Evaluates results through a context that stores them: Serial and Private keep plain per-thread arrays, Store goes
// through a store task. Returns canonical values, which never contain record ids.
template <class Context>
struct Evaluator {
  const Workload& w;
  Context& ctx;

  uint32_t canonical(Key key, uint32_t raw) {
    if (w.keys[key].kind == KeyKind::Record) {
      return finish(hashWords(ctx.contents(raw)));
    }
    return raw;
  }

  uint32_t evaluate(Key key) {
    const KeyInfo& info = w.keys[key];
    if (uint32_t raw = ctx.lookup(key, info); raw != 0) {
      ctx.hit();
      return canonical(key, raw);
    }
    ctx.miss();
    std::vector<uint32_t> deps;
    deps.reserve(info.deps.size() + 1);
    for (Key dep : info.deps) {
      deps.push_back(evaluate(dep));
    }
    uint64_t h = work(mix(key, deps.size()), w.workPerComputation);
    for (uint32_t d : deps) {
      h = mix(h, d);
    }
    uint32_t raw = 0;
    switch (info.kind) {
      case KeyKind::Local:
      case KeyKind::Plain:
        raw = finish(h);
        break;
      case KeyKind::Ordered:
        raw = finish(mix(h, ctx.rank() + 1));
        break;
      case KeyKind::Record: {
        deps.push_back(key);
        raw = ctx.intern(deps);
        break;
      }
    }
    ctx.computed();
    uint32_t value = canonical(key, raw);
    if (info.diagnostic) {
      Diagnostic d{.file = info.file, .statement = 0, .code = key % 997 + 1, .payload = value};
      ctx.store(key, info, raw, std::span(&d, 1));
    } else {
      ctx.store(key, info, raw, {});
    }
    return value;
  }

  // Checks one file: its statements' report lines, and its walk's diagnostics through the context.
  std::vector<std::string> checkFile(FileId file) {
    std::vector<std::string> lines;
    const FileSpec& spec = w.files[file];
    for (uint32_t s = 0; s < spec.statements.size(); s++) {
      const Statement& statement = spec.statements[s];
      std::string line = std::to_string(file) + "." + std::to_string(s) + ":";
      uint64_t h = 0;
      for (Key key : statement.queries) {
        uint32_t value = evaluate(key);
        line += " " + std::to_string(key) + "=" + std::to_string(value);
        h = mix(h, value);
      }
      if (statement.fileDiagnostic) {
        ctx.reportInFile(Diagnostic{.file = file, .statement = s, .code = 1000, .payload = finish(h)});
      }
      lines.push_back(std::move(line));
      ctx.endStatement();
    }
    return lines;
  }
};

// Plain per-thread storage: the serial reference and one private checker.
struct PlainContext {
  const Workload& w;
  std::vector<uint32_t> values;
  ankerl::unordered_dense::map<std::string, RecordId> recordIds;
  std::vector<std::vector<uint32_t>> records;
  std::vector<Diagnostic> diagnostics;
  FileId visited = 0;
  uint64_t hits = 0, misses = 0, computedCount = 0;

  explicit PlainContext(const Workload& workload) : w(workload), values(workload.keys.size(), 0) {}

  uint32_t lookup(Key key, const KeyInfo&) const { return values[key]; }
  void store(Key key, const KeyInfo&, uint32_t raw, std::span<const Diagnostic> d) {
    values[key] = raw;
    diagnostics.insert(diagnostics.end(), d.begin(), d.end());
  }
  RecordId intern(std::span<const uint32_t> words) {
    std::string bytes(reinterpret_cast<const char*>(words.data()), words.size_bytes());
    auto [it, inserted] = recordIds.try_emplace(std::move(bytes), 0);
    if (inserted) {
      it->second = kFirstRecordId + static_cast<RecordId>(records.size());
      records.emplace_back(words.begin(), words.end());
    }
    return it->second;
  }
  std::span<const uint32_t> contents(RecordId id) const { return records[id - kFirstRecordId]; }
  uint32_t rank() const { return visited; }
  void reportInFile(Diagnostic d) { diagnostics.push_back(d); }
  void endStatement() {}
  void hit() { hits++; }
  void miss() { misses++; }
  void computed() { computedCount++; }
};

// One file attempt in the shared store.
struct StoreContext {
  Task& task;
  SharedTable& plain;
  SharedTable& recordResults;
  OrderedTable& ordered;
  TaskLocalTable local;
  FileId visited;
  uint64_t hits = 0, misses = 0, computedCount = 0;

  uint32_t lookup(Key key, const KeyInfo& info) {
    switch (info.kind) {
      case KeyKind::Local:
        return local.get(key);
      case KeyKind::Plain:
        return task.read(plain, info.file, key);
      case KeyKind::Record:
        return task.read(recordResults, info.file, key);
      case KeyKind::Ordered:
        return task.read(ordered, info.file, key);
    }
    return 0;
  }
  void store(Key key, const KeyInfo& info, uint32_t raw, std::span<const Diagnostic> d) {
    switch (info.kind) {
      case KeyKind::Local:
        // Results about the visited file's expressions stay in the task; their diagnostics belong to the file.
        local.set(key, raw);
        for (const Diagnostic& diagnostic : d) {
          task.reportInFile(diagnostic);
        }
        return;
      case KeyKind::Plain:
        task.write(plain, info.file, key, raw, d);
        return;
      case KeyKind::Record:
        task.write(recordResults, info.file, key, raw, d);
        return;
      case KeyKind::Ordered:
        task.write(ordered, info.file, key, raw, d);
        return;
    }
  }
  RecordId intern(std::span<const uint32_t> words) { return task.intern(words, false); }
  std::span<const uint32_t> contents(RecordId id) const { return task.contents(id); }
  uint32_t rank() const { return visited; }
  void reportInFile(Diagnostic d) { task.reportInFile(d); }
  void endStatement() { task.endStatement(); }
  void hit() { hits++; }
  void miss() { misses++; }
  void computed() { computedCount++; }
};

}  // namespace

Report runSerial(const Workload& w, Counters& counters) {
  PlainContext ctx(w);
  Evaluator<PlainContext> evaluator{w, ctx};
  std::vector<std::vector<std::string>> fileLines(w.files.size());
  for (FileId f = 0; f < w.files.size(); f++) {
    ctx.visited = f;
    fileLines[f] = evaluator.checkFile(f);
  }
  counters.computed += ctx.computedCount;
  counters.hits += ctx.hits;
  counters.misses += ctx.misses;
  return makeReport(fileLines, ctx.diagnostics);
}

Report runPrivate(const Workload& w, int threads, Counters& counters) {
  std::vector<std::vector<std::string>> fileLines(w.files.size());
  std::vector<std::vector<Diagnostic>> threadDiagnostics(static_cast<size_t>(threads));
  std::atomic<uint64_t> computed{0}, hits{0}, misses{0};
  // bounds[t]..bounds[t + 1] are thread t's files.
  uint64_t totalWeight = 0;
  for (const FileSpec& file : w.files) {
    totalWeight += file.statements.size();
  }
  std::vector<FileId> bounds(static_cast<size_t>(threads) + 1, static_cast<FileId>(w.files.size()));
  bounds[0] = 0;
  uint64_t weight = 0;
  size_t next = 1;
  for (FileId f = 0; f < w.files.size() && next < static_cast<size_t>(threads); f++) {
    weight += w.files[f].statements.size();
    if (weight * static_cast<uint64_t>(threads) >= totalWeight * next) {
      bounds[next++] = f + 1;
    }
  }
  tbb::task_arena arena(threads);
  arena.execute([&] {
    tbb::parallel_for(0, threads, [&](int t) {
      // A private checker: its own storage, and a contiguous range of files in program order with about a
      // threads-th of the statements, standing in for tsgo's clustering of files that import each other.
      PlainContext ctx(w);
      Evaluator<PlainContext> evaluator{w, ctx};
      for (FileId f = bounds[static_cast<size_t>(t)]; f < bounds[static_cast<size_t>(t) + 1]; f++) {
        ctx.visited = f;
        fileLines[f] = evaluator.checkFile(f);
      }
      threadDiagnostics[static_cast<size_t>(t)] = std::move(ctx.diagnostics);
      computed += ctx.computedCount;
      hits += ctx.hits;
      misses += ctx.misses;
    });
  });
  std::set<Diagnostic> unique;
  for (const auto& diagnostics : threadDiagnostics) {
    unique.insert(diagnostics.begin(), diagnostics.end());
  }
  counters.computed += computed;
  counters.hits += hits;
  counters.misses += misses;
  return makeReport(fileLines, std::vector<Diagnostic>(unique.begin(), unique.end()));
}

Report runStore(const Workload& w, const StoreOptions& options, Counters& counters) {
  std::vector<FileLayout> layout;
  layout.reserve(w.files.size());
  for (const FileSpec& file : w.files) {
    layout.push_back(FileLayout{.firstKey = file.firstKey, .keyCount = file.keyCount});
  }
  Program program(std::move(layout));
  SharedTable plain(program, w.keys.size());
  SharedTable recordResults(program, w.keys.size(), ValueKind::Record);
  OrderedTable ordered(program, w.keys.size());
  std::vector<std::vector<std::string>> fileLines(w.files.size());
  std::atomic<uint64_t> computed{0}, hits{0}, misses{0};

  FileChecker checker = [&](Task& task, FileId file) {
    task.beginFile(file);
    StoreContext ctx{
        .task = task, .plain = plain, .recordResults = recordResults, .ordered = ordered, .local = {}, .visited = file};
    Evaluator<StoreContext> evaluator{w, ctx};
    // Attempts at one file never overlap, so the last attempt's lines, which are the committed one's, stay.
    fileLines[file] = evaluator.checkFile(file);
    computed += ctx.computedCount;
    hits += ctx.hits;
    misses += ctx.misses;
    return FileOutcome::Done;
  };
  counters.driver = runProgram(program, options.threads, checker, options.validator, options.weight);
  counters.computed += computed;
  counters.hits += hits;
  counters.misses += misses;
  return makeReport(fileLines, program.diagnostics());
}

}  // namespace tspp::store::workload
