#include "store/driver.hpp"

#include <oneapi/tbb/concurrent_queue.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/task_arena.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <numeric>
#include <thread>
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

  // Workers take files in `order` through one atomic index, so files start in that order on any number of threads
  // (a task group would run the most recently spawned first). Resubmitted files come first.
  std::atomic<size_t> nextIndex{0};
  std::atomic<size_t> outstanding{order.size()};  // files neither committed nor held for the last round
  tbb::concurrent_queue<FileId> retry;
  // Checks `file` once. Returns true when the file is settled: committed, or held for the last round.
  auto attempt = [&](FileId file) {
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
        return true;
      }
      rejected.fetch_add(1, std::memory_order_relaxed);
      outcome = rejections[file].fetch_add(1) + 1 >= kMaxRejections ? FileOutcome::LastRound : FileOutcome::Recheck;
    }
    discardedNanos.fetch_add(static_cast<uint64_t>(secondsSince(start) * 1e9), std::memory_order_relaxed);
    if (outcome == FileOutcome::Recheck) {
      rechecks.fetch_add(1, std::memory_order_relaxed);
      retry.push(file);
      return false;
    }
    std::lock_guard lock(heldMutex);
    held.push_back(file);
    return true;
  };
  tbb::task_arena arena(threads);
  arena.execute([&] {
    tbb::parallel_for(0, threads, [&](int) {
      while (outstanding.load(std::memory_order_acquire) > 0) {
        FileId file;
        if (!retry.try_pop(file)) {
          size_t i = nextIndex.load(std::memory_order_relaxed) < order.size() ? nextIndex.fetch_add(1) : order.size();
          if (i >= order.size()) {
            std::this_thread::yield();  // another worker's attempt may still resubmit its file
            continue;
          }
          file = order[i];
        }
        if (attempt(file)) {
          outstanding.fetch_sub(1, std::memory_order_release);
        }
      }
    });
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
