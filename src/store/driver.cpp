#include "store/driver.hpp"

#include <oneapi/tbb/task_arena.h>
#include <oneapi/tbb/task_group.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <numeric>
#include <vector>

namespace tspp::store {

namespace {

// A file whose commit the validator rejects this many times waits for the last round.
constexpr int kMaxRejections = 3;

double secondsSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

DriverStats runProgram(Program& program, int threads, const FileChecker& checker, const Validator& validator,
                       const std::function<uint64_t(FileId)>& weight) {
  std::vector<FileId> order(program.fileCount());
  std::iota(order.begin(), order.end(), FileId{0});
  if (weight) {
    std::ranges::stable_sort(order, [&](FileId a, FileId b) { return weight(a) > weight(b); });
  }

  std::atomic<uint64_t> commits{0}, rejected{0}, rechecks{0};
  std::atomic<uint64_t> discardedNanos{0};
  std::mutex heldMutex;
  std::vector<FileId> held;  // files waiting for the last round
  std::vector<std::atomic<int>> rejections(program.fileCount());

  tbb::task_arena arena(threads);
  tbb::task_group group;
  // Checks `file` once; resubmits it or holds it for the last round when the attempt is discarded.
  std::function<void(FileId)> attempt = [&](FileId file) {
    auto start = std::chrono::steady_clock::now();
    Task task(program);
    FileOutcome outcome = checker(task, file);
    if (outcome == FileOutcome::Done && task.needsLastRound()) {
      outcome = FileOutcome::LastRound;
    }
    if (outcome == FileOutcome::Done) {
      if (task.commit(validator) == CommitResult::Committed) {
        commits.fetch_add(1, std::memory_order_relaxed);
        program.markFinal(file);
        return;
      }
      rejected.fetch_add(1, std::memory_order_relaxed);
      outcome = rejections[file].fetch_add(1) + 1 >= kMaxRejections ? FileOutcome::LastRound : FileOutcome::Recheck;
    }
    discardedNanos.fetch_add(static_cast<uint64_t>(secondsSince(start) * 1e9), std::memory_order_relaxed);
    if (outcome == FileOutcome::Recheck) {
      rechecks.fetch_add(1, std::memory_order_relaxed);
      group.run([&attempt, file] { attempt(file); });
      return;
    }
    std::lock_guard lock(heldMutex);
    held.push_back(file);
  };
  arena.execute([&] {
    for (FileId file : order) {
      group.run([&attempt, file] { attempt(file); });
    }
    group.wait();
  });

  // The last round: one trusted task per file, in program order, while nothing else runs.
  auto lastRoundStart = std::chrono::steady_clock::now();
  std::ranges::sort(held);
  for (FileId file : held) {
    Task task(program);
    task.setLastRound();
    checker(task, file);
    task.commit();
    commits.fetch_add(1, std::memory_order_relaxed);
    program.markFinal(file);
  }

  return DriverStats{
      .commits = commits.load(),
      .rejected = rejected.load(),
      .rechecks = rechecks.load(),
      .lastRoundFiles = held.size(),
      .lockWaitSeconds = static_cast<double>(program.lockWaitNanos()) / 1e9,
      .discardedSeconds = static_cast<double>(discardedNanos.load()) / 1e9,
      .lastRoundSeconds = secondsSince(lastRoundStart),
  };
}

}  // namespace tspp::store
