// Port of the parts of tsc/internal/execute/tsc.go that tspp runs so far (see tsc.hpp).

#include "driver/tsc.hpp"

#include "core/tristate.hpp"
#include "diagnostics/messages.gen.hpp"
#include "driver/extendedconfigcache.hpp"

namespace tspp::driver {

namespace {

tspath::RootedFilePath findConfigFile(const tspath::RootedDirectoryPath& searchPath, vfs::FS& fs,
                                      std::string_view configName) {
  tspath::RootedDirectoryPath ancestor = searchPath;
  for (;;) {
    tspath::RootedFilePath fullConfigName = ancestor.resolveFile(configName);
    if (fs.fileExists(fullConfigName)) {
      return fullConfigName;
    }
    tspath::RootedDirectoryPath parent(tspath::getDirectoryPathFromNormalized(ancestor.asString()));
    if (parent == ancestor) {
      return {};
    }
    ancestor = std::move(parent);
  }
}

void showConfig(System& sys, const tsoptions::ParsedCommandLine& config, const tspath::RootedFilePath& configFileName) {
  tsoptions::TSConfig tsConfig = tsoptions::convertToTSConfig(config, configFileName);
  sys.write(tsoptions::marshalTSConfig(tsConfig));
}

}  // namespace

ExitStatus tscCompilation(System& sys, std::span<const std::string> commandLineArgs) {
  tsoptions::ParsedCommandLinePtr commandLine =
      tsoptions::parseCommandLine(commandLineArgs, &sys.fs, sys.currentDirectory);
  tspath::RootedFilePath configFileName;
  // Go tsc.CreateDiagnosticReporter: --quiet reports nothing.
  bool quiet = core::isTrue(commandLine->compilerOptions()->quiet);
  auto reportDiagnostic = [&sys, quiet](const ast::DiagnosticPtr& d) {
    if (!quiet) {
      sys.reportDiagnostic(d);
    }
  };
  if (!commandLine->errors.empty()) {
    for (const ast::DiagnosticPtr& e : commandLine->errors) {
      reportDiagnostic(e);
    }
    return ExitStatus::DiagnosticsPresentOutputsSkipped;
  }
  const core::CompilerOptions& options = *commandLine->compilerOptions();
  if (core::isTrue(options.version)) {
    sys.write(sys.versionBanner);
    return ExitStatus::Success;
  }
  if (core::isTrue(options.watch) && core::isTrue(options.listFilesOnly)) {
    reportDiagnostic(
        ast::newCompilerDiagnostic(diagnostics::Options_0_and_1_cannot_be_combined, {"watch", "listFilesOnly"}));
    return ExitStatus::DiagnosticsPresentOutputsSkipped;
  }
  if (!options.project.empty()) {
    if (!commandLine->fileNames().empty()) {
      reportDiagnostic(
          ast::newCompilerDiagnostic(diagnostics::Option_project_cannot_be_mixed_with_source_files_on_a_command_line));
      return ExitStatus::DiagnosticsPresentOutputsSkipped;
    }
    const tspath::RootedPath& fileOrDirectory = options.project;
    tspath::RootedDirectoryPath directory = tspath::rootedDirectoryPathFromPath(fileOrDirectory);
    if (sys.fs.directoryExists(directory)) {
      configFileName = directory.resolveFile("tsconfig.json");
      if (!sys.fs.fileExists(configFileName)) {
        reportDiagnostic(
            ast::newCompilerDiagnostic(diagnostics::Cannot_find_a_tsconfig_json_file_at_the_current_directory_Colon_0,
                                       {configFileName.asString()}));
        return ExitStatus::DiagnosticsPresentOutputsSkipped;
      }
    } else {
      configFileName = tspath::rootedFilePathFromPath(fileOrDirectory);
      if (!sys.fs.fileExists(configFileName)) {
        reportDiagnostic(ast::newCompilerDiagnostic(diagnostics::The_specified_path_does_not_exist_Colon_0,
                                                    {fileOrDirectory.asString()}));
        return ExitStatus::DiagnosticsPresentOutputsSkipped;
      }
    }
  } else if (!core::isTrue(options.ignoreConfig) || commandLine->fileNames().empty()) {
    if (tspath::RootedFilePath found = findConfigFile(sys.currentDirectory, sys.fs, "tsconfig.json"); !found.empty()) {
      configFileName = std::move(found);
    }
    if (!commandLine->fileNames().empty()) {
      if (!configFileName.empty()) {
        // Error to not specify config file
        reportDiagnostic(ast::newCompilerDiagnostic(
            diagnostics::
                X_tsconfig_json_is_present_but_will_not_be_loaded_if_files_are_specified_on_commandline_Use_ignoreConfig_to_skip_this_error));
        return ExitStatus::DiagnosticsPresentOutputsSkipped;
      }
    } else if (configFileName.empty()) {
      if (core::isTrue(options.showConfig)) {
        reportDiagnostic(
            ast::newCompilerDiagnostic(diagnostics::Cannot_find_a_tsconfig_json_file_at_the_current_directory_Colon_0,
                                       {sys.currentDirectory.asString()}));
        return ExitStatus::DiagnosticsPresentOutputsSkipped;
      }
      sys.write("tspp: printing help is not implemented\n");
      return ExitStatus::NotImplemented;
    }
  }

  // !!! convert to options with absolute paths is usually done here, but for ease of implementation, it's done in
  // `tsoptions.ParseCommandLine()`
  std::shared_ptr<core::CompilerOptions> compilerOptionsFromCommandLine = commandLine->compilerOptions();
  tsoptions::ParsedCommandLinePtr configForCompilation = commandLine;
  ExtendedConfigCache extendedConfigCache;
  if (!configFileName.empty()) {
    tsoptions::AnyMapPtr commandLineRaw;
    if (const tsoptions::AnyMapPtr* raw = commandLine->raw.asMap()) {
      // Wrap command line options in a "compilerOptions" key to match tsconfig.json structure
      commandLineRaw = std::make_shared<tsoptions::AnyMap>();
      commandLineRaw->set("compilerOptions", tsoptions::Any(*raw));
    }
    tspath::PathKey path = sys.fs.caseSensitivity().pathKey(configFileName.asPath());
    tsoptions::DefaultParseConfigHost host(sys.fs);
    auto [configParseResult, errors] = tsoptions::getParsedCommandLineOfConfigFilePath(
        configFileName, path, compilerOptionsFromCommandLine.get(), commandLineRaw, host, &extendedConfigCache);
    if (!errors.empty()) {
      // these are unrecoverable errors--exit to report them as diagnostics
      for (const ast::DiagnosticPtr& e : errors) {
        reportDiagnostic(e);
      }
      return ExitStatus::DiagnosticsPresentOutputsGenerated;
    }
    configForCompilation = configParseResult;
  }

  if (core::isTrue(compilerOptionsFromCommandLine->showConfig)) {
    if (!configForCompilation->errors.empty()) {
      for (const ast::DiagnosticPtr& e : configForCompilation->errors) {
        reportDiagnostic(e);
      }
      return ExitStatus::DiagnosticsPresentOutputsSkipped;
    }
    showConfig(sys, *configForCompilation, configFileName);
    return ExitStatus::Success;
  }
  sys.write("tspp: only --showConfig is implemented so far\n");
  return ExitStatus::NotImplemented;
}

}  // namespace tspp::driver
