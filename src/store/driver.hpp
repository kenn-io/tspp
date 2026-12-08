#pragma once

// Runs a program's files as tasks on oneTBB, commits after each file, rechecks discarded files, and checks the files
// that wait for the last round serially in program order.

#include <cstdint>
#include <functional>

#include "store/commit.hpp"
#include "store/program.hpp"
#include "store/task.hpp"

namespace tspp::store {

enum class FileOutcome {
  // The file is checked; its task commits.
  Done,
  // Discard this attempt and check the file again, on any thread.
  Recheck,
  // Discard this attempt; the file waits for the last round.
  LastRound,
};

// Checks one file with a fresh task. It calls task.beginFile(file) first. In the last round (task.lastRound()) it
// must return Done.
using FileChecker = std::function<FileOutcome(Task&, FileId)>;

struct DriverStats {
  uint64_t commits = 0;
  uint64_t rejected = 0;
  uint64_t rechecks = 0;
  uint64_t lastRoundFiles = 0;
  double lockWaitSeconds = 0;
  double discardedSeconds = 0;  // thread CPU time of discarded attempts
  double lastRoundSeconds = 0;
  uint64_t hiddenMisses = 0;  // Task::hiddenMisses over every attempt
};

// Checks every file of `program` on `threads` threads. `weight` orders the first attempts, heaviest first; without
// it files start in program order.
DriverStats runProgram(Program& program, int threads, const FileChecker& checker, const Validator& validator = {},
                       const std::function<uint64_t(FileId)>& weight = {});

}  // namespace tspp::store
