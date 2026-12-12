// Port of the parts of tsc/internal/execute/tsc.go and execute/tsc/emit.go that tspp runs so far (see tsc.hpp).

#include "driver/tsc.hpp"

#include <algorithm>
#include <iterator>

#include "compiler/compiler.hpp"
#include "core/burypointer.hpp"
#include "core/compileroptions.hpp"
#include "core/tristate.hpp"
#include "diagnostics/messages.gen.hpp"
#include "driver/extendedconfigcache.hpp"
#include "driver/statistics.hpp"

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

// Go performCompilation and tsc.EmitAndReportStatistics/EmitFilesAndReportErrors for runs without emit.
ExitStatus performCompilation(System& sys, const tsoptions::ParsedCommandLinePtr& config,
                              ExtendedConfigCache& extendedConfigCache, CompileTimes& compileTimes, bool useStore,
                              bool storeDiscardAndRecheck,
                              const std::function<void(const ast::DiagnosticPtr&)>& reportDiagnostic) {
  const core::CompilerOptions& options = *config->compilerOptions();
  bool listOnly = core::isTrue(options.listFilesOnly);
  if (!listOnly && !core::isTrue(options.noEmit)) {
    sys.write("tspp: emit is not implemented; use --noEmit or --listFilesOnly\n");
    return ExitStatus::NotImplemented;
  }
  if (!listOnly && core::isIncremental(options)) {
    sys.write("tspp: incremental checking is not implemented\n");
    return ExitStatus::NotImplemented;
  }
  std::unique_ptr<compiler::CompilerHost> host =
      compiler::newCachedFSCompilerHost(sys.fs, sys.defaultLibraryPath, &extendedConfigCache,
                                        [&sys](const diagnostics::Message& message, std::span<const std::string> args) {
                                          sys.write(diagnostics::format(message.text, args) + "\n");
                                        });
  auto parseStart = std::chrono::steady_clock::now();
  std::unique_ptr<compiler::Program> program = compiler::Program::newProgram(compiler::ProgramOptions{
      .config = config,
      .useStore = useStore,
      .storeDiscardAndRecheck = storeDiscardAndRecheck,
      // M4 step 4b test harness; see ProgramOptions::storeTasks.
      .storeTasks = std::getenv("TSPP_STORE_TASKS") != nullptr ? std::atoi(std::getenv("TSPP_STORE_TASKS")) : 0,
      .storeTaskThreads = std::getenv("TSPP_STORE_THREADS") != nullptr,
      .host = host.get(),
  });
  // Declared after the program and its host, so it runs before their destructors on every return.
  struct Bury {
    bool enabled;
    std::unique_ptr<compiler::CompilerHost>& host;
    std::unique_ptr<compiler::Program>& program;
    ~Bury() {
      if (enabled) {
        core::buryPointer(std::move(program));
        core::buryPointer(std::move(host));
      }
    }
  } bury{sys.disableFree, host, program};
  compileTimes.parseTime = std::chrono::steady_clock::now() - parseStart;

  // Go GetDiagnosticsOfAnyProgram. Config parsing errors alone do not suppress the later stages.
  bool missingDeclarationCheck = false;
  std::vector<ast::DiagnosticPtr> allDiagnostics = program->getConfigFileParsingDiagnostics();
  size_t configFileParsingDiagnosticsLength = allDiagnostics.size();
  auto append = [&](std::vector<ast::DiagnosticPtr> diagnostics) {
    std::ranges::move(diagnostics, std::back_inserter(allDiagnostics));
  };
  append(program->getSyntacticDiagnostics(nullptr));
  if (allDiagnostics.size() == configFileParsingDiagnosticsLength) {
    append(program->getProgramDiagnostics());
    auto bindStart = std::chrono::steady_clock::now();
    program->bindSourceFiles();
    compileTimes.bindTime = std::chrono::steady_clock::now() - bindStart;
    if (!listOnly) {
      append(program->getGlobalDiagnostics());
      if (allDiagnostics.size() == configFileParsingDiagnosticsLength) {
        auto checkStart = std::chrono::steady_clock::now();
        append(program->getSemanticDiagnostics(nullptr));
        compileTimes.checkTime = std::chrono::steady_clock::now() - checkStart;
        append(program->getGlobalDiagnostics());
      }
      missingDeclarationCheck = allDiagnostics.size() == configFileParsingDiagnosticsLength &&
                                core::getEmitDeclarations(options) &&
                                std::ranges::any_of(program->getSourceFiles(), [](ast::SourceFile* file) {
                                  return !file->isDeclarationFile && !ast::isJsonSourceFile(file);
                                });
    }
  }

  allDiagnostics = compiler::sortAndDeduplicateDiagnostics(std::move(allDiagnostics));
  for (const ast::DiagnosticPtr& diagnostic : allDiagnostics) {
    reportDiagnostic(diagnostic);
  }

  // Go listFiles. --listEmittedFiles lists nothing, since nothing is emitted.
  if (core::isTrue(options.explainFiles)) {
    program->explainFiles(sys.write, sys.currentDirectory);
  } else if (listOnly || core::isTrue(options.listFiles)) {
    for (ast::SourceFile* file : program->getSourceFiles()) {
      sys.write(file->fileName().asString() + "\n");
    }
  }

  // Go EmitAndReportStatistics.
  compileTimes.totalTime = std::chrono::steady_clock::now() - sys.start;
  if (core::isTrue(options.diagnostics) || core::isTrue(options.extendedDiagnostics)) {
    statisticsFromProgram(*program, compileTimes).report(sys.write);
  }

  if (missingDeclarationCheck || !program->checkerUnportedFunctions().empty()) {
    if (!core::isTrue(options.quiet)) {
      sys.write("tspp: checking reached unported code\n");
    }
    return ExitStatus::NotImplemented;
  }
  if (!allDiagnostics.empty()) {
    // Go HandleNoEmitOptions returns an empty EmitResult for the whole non-incremental program.
    return listOnly ? ExitStatus::DiagnosticsPresentOutputsSkipped : ExitStatus::DiagnosticsPresentOutputsGenerated;
  }
  return ExitStatus::Success;
}

}  // namespace

ExitStatus tscCompilation(System& sys, std::span<const std::string> commandLineArgs) {
  bool useStore = false;
  bool storeDiscardAndRecheck = false;
  tsoptions::ParsedCommandLinePtr commandLine =
      tsoptions::parseCommandLine(commandLineArgs, &sys.fs, sys.currentDirectory, [&](std::string_view arg) {
        if (arg == "--store") {
          useStore = true;
          return true;
        }
        if (arg == "--store-recheck") {
          useStore = true;
          storeDiscardAndRecheck = true;
          return true;
        }
        return false;
      });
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
  CompileTimes compileTimes;
  if (!configFileName.empty()) {
    auto configStart = std::chrono::steady_clock::now();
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
    compileTimes.configTime = std::chrono::steady_clock::now() - configStart;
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
  if (core::isTrue(configForCompilation->compilerOptions()->watch)) {
    sys.write("tspp: --watch is not implemented\n");
    return ExitStatus::NotImplemented;
  }
  // Go takes performIncrementalCompilation for incremental configs; with --listFilesOnly that reads the build info
  // and lists the same program, so both paths run performCompilation here.
  return performCompilation(sys, configForCompilation, extendedConfigCache, compileTimes, useStore,
                            storeDiscardAndRecheck, reportDiagnostic);
}

}  // namespace tspp::driver
