#pragma once

// Port of the parts of tsc/internal/execute/tsc.go that tspp runs so far: parsing the command line, finding and
// parsing the config, and --showConfig.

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
  // Receives each diagnostic tsc would print.
  std::function<void(const ast::DiagnosticPtr&)> reportDiagnostic;
  // What --version prints.
  std::string versionBanner;
  // Receives text tsc writes to its output.
  std::function<void(std::string_view)> write;
};

// Go tscCompilation, for the command lines tspp handles: --showConfig with a project. Anything else reports that it
// is not implemented.
ExitStatus tscCompilation(System& sys, std::span<const std::string> commandLineArgs);

}  // namespace tspp::driver
