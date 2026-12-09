#pragma once

// Port of the parts of tsc/internal/execute/tsc.go that tspp runs so far: parsing the command line, finding and
// parsing the config, --showConfig, --listFilesOnly, and non-incremental --noEmit checking.

#include <chrono>
#include <functional>
#include <span>
#include <string>

#include "tsoptions/tsoptions.hpp"
#include "vfs/vfs.hpp"

namespace tspp::driver {

enum class ExitStatus {
  Success = 0,
  DiagnosticsPresentOutputsSkipped = 1,
  DiagnosticsPresentOutputsGenerated = 2,
  InvalidProject = 3,
  ProjectReferenceCycleOutputsSkipped = 4,
  NotImplemented = 5,
};

struct System {
  vfs::FS& fs;
  tspath::RootedDirectoryPath currentDirectory;
  // Where the lib .d.ts files are (bundled:///libs).
  tspath::RootedDirectoryPath defaultLibraryPath;
  // Receives each diagnostic tsc would print.
  std::function<void(const ast::DiagnosticPtr&)> reportDiagnostic;
  // What --version prints.
  std::string versionBanner;
  // Receives text tsc writes to its output.
  std::function<void(std::string_view)> write;
  // When the process started, for the total time --diagnostics reports.
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  // Leave the program allocated when the compilation returns, for a process that exits right after it, as tsgo's tsc
  // does. Freeing a large program object by object takes a noticeable share of a parallel run.
  bool disableFree = false;
};

// Go tscCompilation for the command lines tspp handles.
ExitStatus tscCompilation(System& sys, std::span<const std::string> commandLineArgs);

}  // namespace tspp::driver
