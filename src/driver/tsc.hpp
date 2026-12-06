#pragma once

// Port of the parts of tsc/internal/execute/tsc.go that tspp runs so far: parsing the command line, finding and
// parsing the config, --showConfig, and building the program for --listFilesOnly.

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
};

// Go tscCompilation, for the command lines tspp handles: --showConfig and --listFilesOnly. Anything else reports that
// it is not implemented. --listFilesOnly does not yet report the program's option and file-inclusion diagnostics.
ExitStatus tscCompilation(System& sys, std::span<const std::string> commandLineArgs);

}  // namespace tspp::driver
