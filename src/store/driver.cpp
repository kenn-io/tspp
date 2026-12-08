#include "store/driver.hpp"

#include <oneapi/tbb/concurrent_queue.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/task_arena.h>

#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <numeric>
#include <vector>

namespace tspp::store {

namespace {

// A file discarded this many times, by its checker or by the validator, waits for the last round.
constexpr int kMaxDiscards = 3;

double secondsSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// CPU time of the calling thread, so discarded work is measured as work, not as time spent waiting.
uint64_t threadCpuNanos() {
  timespec t{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
  return static_cast<uint64_t>(t.tv_sec) * 1'000'000'000u + static_cast<uint64_t>(t.tv_nsec);
}

}  // namespace

DriverStats runProgram(Program& program, int threads, const FileChecker& checker, const Validator& validator,
                       const std::function<uint64_t(FileId)>& weight) {
  std::vector<FileId> order(program.fileCount());
  std::iota(order.begin(), order.end(), FileId{0});
  if (weight) {
    std::ranges::stable_sort(order, [&](FileId a, FileId b) { return weight(a) > weight(b); });
  }

  std::atomic<uint64_t> commits{0}, rejected{0}, rechecks{0}, hiddenMisses{0};
  std::atomic<uint64_t> discardedNanos{0};
  std::mutex heldMutex;
  std::vector<FileId> held;  // files waiting for the last round
  std::vector<std::atomic<int>> discards(program.fileCount());

  // Workers take files in `order` through one atomic index, so files start in that order on any number of threads
  // (a task group would run the most recently spawned first). Resubmitted files wait behind fresh ones.
  std::atomic<size_t> nextIndex{0};
  tbb::concurrent_queue<FileId> retry;
  // Checks `file` once: it is committed, held for the last round, or resubmitted.
  auto attempt = [&](FileId file) {
    uint64_t cpuStart = threadCpuNanos();
    Task task(program);
    FileOutcome outcome = checker(task, file);
    hiddenMisses.fetch_add(task.hiddenMisses(), std::memory_order_relaxed);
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
      outcome = FileOutcome::Recheck;
    }
    if (outcome == FileOutcome::Recheck && discards[file].fetch_add(1) + 1 >= kMaxDiscards) {
      outcome = FileOutcome::LastRound;
    }
    discardedNanos.fetch_add(threadCpuNanos() - cpuStart, std::memory_order_relaxed);
    if (outcome == FileOutcome::Recheck) {
      rechecks.fetch_add(1, std::memory_order_relaxed);
      retry.push(file);
      return;
    }
    std::lock_guard lock(heldMutex);
    held.push_back(file);
  };
  tbb::task_arena arena(threads);
  arena.execute([&] {
    tbb::parallel_for(0, threads, [&](int) {
      // A worker stops when no fresh file or retry is left, rather than wait for the others: a file is only
      // resubmitted by the worker that just attempted it, which then takes it from the queue itself.
      while (true) {
        // Fresh files come before retries, so a file waiting on another cannot keep it from running.
        FileId file;
        size_t i = nextIndex.load(std::memory_order_relaxed) < order.size() ? nextIndex.fetch_add(1) : order.size();
        if (i < order.size()) {
          file = order[i];
        } else if (!retry.try_pop(file)) {
          return;
        }
        attempt(file);
      }
    });
  });

  // The last round: one trusted task per file, in program order, while nothing else runs.
  auto lastRoundStart = std::chrono::steady_clock::now();
  std::ranges::sort(held);
  for (FileId file : held) {
    Task task(program);
    task.setLastRound();
    // The last round is trusted and never discarded, so its checker must finish the file.
    TSPP_ASSERT(checker(task, file) == FileOutcome::Done, "store: the last round must check its file completely");
    task.commit();
    commits.fetch_add(1, std::memory_order_relaxed);
    program.markFinal(file);
  }
  // Every file was committed, either by a worker or in the last round. A file lost between the queues would leave
  // the program unfinished and its diagnostics missing.
  TSPP_ASSERT(program.finalPrefix() == program.fileCount(), "store: a file was neither committed nor held");

  return DriverStats{
      .commits = commits.load(),
      .rejected = rejected.load(),
      .rechecks = rechecks.load(),
      .lastRoundFiles = held.size(),
      .lockWaitSeconds = static_cast<double>(program.lockWaitNanos()) / 1e9,
      .discardedSeconds = static_cast<double>(discardedNanos.load()) / 1e9,
      .lastRoundSeconds = secondsSince(lastRoundStart),
      .hiddenMisses = hiddenMisses.load(),
  };
}

}  // namespace tspp::store
