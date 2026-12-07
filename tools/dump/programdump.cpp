// tspp-dump program: prints the program tspp builds for `tsc -p <config> --listFilesOnly`, in the format
// tools/oracle/program/main.go prints (see that file).

#include "programdump.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "bundled/bundled.hpp"
#include "compiler/compiler.hpp"
#include "core/tristate.hpp"
#include "driver/extendedconfigcache.hpp"
#include "modulespecifiers/specifiers.hpp"
#include "vfs/osvfs/os.hpp"

namespace tspp::dump {

namespace {

// tools/oracle/program's escape: printable ASCII as is, every other byte as \xNN, and "" for an empty string.
std::string escape(std::string_view s) {
  if (s.empty()) {
    return "\"\"";
  }
  std::string out;
  for (char raw : s) {
    auto c = static_cast<unsigned char>(raw);
    if (c > ' ' && c < 0x7f && c != '\\') {
      out.push_back(static_cast<char>(c));
    } else {
      char buf[5];
      std::snprintf(buf, sizeof buf, "\\x%02x", c);
      out.append(buf);
    }
  }
  return out;
}

const char* boolText(bool b) { return b ? "1" : "0"; }

std::string printModule(const module::ResolvedModulePtr& r) {
  if (r == nullptr) {
    return "nil";
  }
  if (!r->isResolved()) {
    return "- alt=" + escape(r->alternateResult.asString()) +
           " diags=" + std::to_string(r->resolutionDiagnostics.size());
  }
  return escape(r->resolvedFileName.asString()) + " path=" + escape(r->resolvedPath.asString()) +
         " orig=" + escape(r->originalPath.asString()) + " ext=" + escape(r->extension) +
         " ts=" + boolText(r->resolvedUsingTsExtension) + " extra=" + boolText(r->resolvedUsingExtraExtensions) +
         " external=" + boolText(r->isExternalLibraryImport) + " pkg=" + escape(r->packageId.toString()) +
         " alt=" + escape(r->alternateResult.asString()) + " diags=" + std::to_string(r->resolutionDiagnostics.size());
}

std::string printTypeRef(const module::ResolvedTypeReferenceDirectivePtr& r) {
  if (r == nullptr) {
    return "nil";
  }
  if (!r->isResolved()) {
    return "- diags=" + std::to_string(r->resolutionDiagnostics.size());
  }
  return escape(r->resolvedFileName.asString()) + " path=" + escape(r->resolvedPath.asString()) +
         " orig=" + escape(r->originalPath.asString()) + " primary=" + boolText(r->primary) +
         " external=" + boolText(r->isExternalLibraryImport) + " pkg=" + escape(r->packageId.toString()) +
         " diags=" + std::to_string(r->resolutionDiagnostics.size());
}

std::string diagnosticText(const ast::Diagnostic& d) {
  std::string file = d.file() == nullptr ? "-" : d.file()->fileName().asString();
  return std::to_string(d.code()) + " " + escape(file) + " " + std::to_string(d.pos()) + " " + std::to_string(d.end()) +
         " " + escape(d.toString());
}

void printChain(std::string& out, std::span<const ast::DiagnosticPtr> chain, int depth) {
  for (const ast::DiagnosticPtr& c : chain) {
    out += "  chain" + std::to_string(depth) + " " + std::to_string(c->code()) + " " + escape(c->toString()) + "\n";
    printChain(out, c->messageChain(), depth + 1);
  }
}

void printDiagnostic(std::string& out, std::string_view prefix, const ast::Diagnostic& d) {
  out += std::string(prefix) + diagnosticText(d) + "\n";
  printChain(out, d.messageChain(), 1);
  for (const ast::DiagnosticPtr& related : d.relatedInformation()) {
    out += "  related " + diagnosticText(*related) + "\n";
    printChain(out, related->messageChain(), 1);
  }
}

template <class Map>
std::vector<tspath::PathKey> sortedKeys(const Map& m) {
  std::vector<tspath::PathKey> keys;
  for (const auto& [k, v] : m) {
    keys.push_back(k);
  }
  std::sort(keys.begin(), keys.end());
  return keys;
}

template <class V>
std::vector<module::ModeAwareCacheKey> sortedCacheKeys(const module::ModeAwareCache<V>& m) {
  std::vector<module::ModeAwareCacheKey> keys;
  for (const auto& [k, v] : m) {
    keys.push_back(k);
  }
  std::sort(keys.begin(), keys.end(), [](const module::ModeAwareCacheKey& a, const module::ModeAwareCacheKey& b) {
    if (a.name != b.name) {
      return a.name < b.name;
    }
    return a.mode < b.mode;
  });
  return keys;
}

void dumpProgram(std::string& out, const std::string& config) {
  std::unique_ptr<vfs::FS> fs = bundled::wrapFS(vfs::osvfs::fs());
  tspath::RootedDirectoryPath currentDirectory =
      tspath::rootedDirectoryPathFromAbsolute(tspath::getDirectoryPath(config));
  std::vector<std::string> args = {"-p", config, "--listFilesOnly"};
  tsoptions::ParsedCommandLinePtr commandLine = tsoptions::parseCommandLine(args, fs.get(), currentDirectory);
  tsoptions::AnyMapPtr commandLineRaw;
  if (const tsoptions::AnyMapPtr* raw = commandLine->raw.asMap()) {
    commandLineRaw = std::make_shared<tsoptions::AnyMap>();
    commandLineRaw->set("compilerOptions", tsoptions::Any(*raw));
  }
  tspath::RootedFilePath configFileName = tspath::rootedFilePathFromPath(commandLine->compilerOptions()->project);
  tspath::PathKey path = fs->caseSensitivity().pathKey(configFileName.asPath());
  driver::ExtendedConfigCache extendedConfigCache;
  tsoptions::DefaultParseConfigHost parseConfigHost(*fs);
  auto [configParseResult, errors] =
      tsoptions::getParsedCommandLineOfConfigFilePath(configFileName, path, commandLine->compilerOptions().get(),
                                                      commandLineRaw, parseConfigHost, &extendedConfigCache);
  if (!errors.empty()) {
    for (const ast::DiagnosticPtr& e : errors) {
      out += "= config-error " + std::to_string(e->code()) + "\n";
    }
    return;
  }
  std::vector<std::string> traces;
  std::unique_ptr<compiler::CompilerHost> host = compiler::newCachedFSCompilerHost(
      *fs, bundled::libPath(), &extendedConfigCache,
      [&traces](const diagnostics::Message& message, std::span<const std::string> messageArgs) {
        traces.push_back(diagnostics::format(message.text, messageArgs));
      });
  // A traced program is built on one thread, as the oracle builds it: which trace says a package.json was cached
  // depends on the order the parse tasks run.
  core::Tristate singleThreaded = core::isTrue(configParseResult->compilerOptions()->traceResolution)
                                      ? core::Tristate::True
                                      : core::Tristate::Unknown;
  std::unique_ptr<compiler::Program> p = compiler::Program::newProgram(
      compiler::ProgramOptions{.config = configParseResult, .singleThreaded = singleThreaded, .host = host.get()});
  for (ast::SourceFile* file : p->getSourceFiles()) {
    out += "file " + escape(file->fileName().asString()) + "\n";
  }
  const compiler::ProcessedFiles& processed = p->processedFiles();
  for (ast::SourceFile* file : p->getSourceFiles()) {
    const tspath::PathKey& key = file->parseOptions.pathKey;
    ast::SourceFileMetaData meta;
    if (auto it = processed.sourceFileMetaDatas.find(key); it != processed.sourceFileMetaDatas.end()) {
      meta = it->second;
    }
    out += "meta " + escape(key.asString()) + " " + std::to_string(static_cast<int>(meta.impliedNodeFormat)) + " " +
           escape(meta.packageJsonType) + " " + escape(meta.packageJsonDirectory.asString()) + "\n";
  }
  for (const tspath::PathKey& file : sortedKeys(processed.resolvedModules)) {
    const auto& cache = processed.resolvedModules.at(file);
    for (const module::ModeAwareCacheKey& key : sortedCacheKeys(cache)) {
      out += "module " + escape(file.asString()) + " " + escape(key.name) + " " +
             std::to_string(static_cast<int>(key.mode)) + " " + printModule(cache.at(key)) + "\n";
    }
  }
  for (const tspath::PathKey& file : sortedKeys(processed.typeResolutionsInFile)) {
    const auto& cache = processed.typeResolutionsInFile.at(file);
    for (const module::ModeAwareCacheKey& key : sortedCacheKeys(cache)) {
      out += "typeref " + escape(file.asString()) + " " + escape(key.name) + " " +
             std::to_string(static_cast<int>(key.mode)) + " " + printTypeRef(cache.at(key)) + "\n";
    }
  }
  for (const ast::DiagnosticPtr& d : p->getSyntacticDiagnostics(nullptr)) {
    std::string file = d->file() == nullptr ? "-" : d->file()->fileName().asString();
    out += "syntactic " + std::to_string(d->code()) + " " + escape(file) + " " + std::to_string(d->pos()) + " " +
           std::to_string(d->end()) + "\n";
  }
  for (const ast::DiagnosticPtr& d : p->getProgramDiagnostics()) {
    printDiagnostic(out, "program ", *d);
  }
  std::string explained;
  p->explainFiles([&explained](std::string_view text) { explained += text; }, currentDirectory);
  for (std::string_view rest = explained; !rest.empty();) {
    size_t newline = rest.find('\n');
    out += "explain " + escape(rest.substr(0, newline)) + "\n";
    rest.remove_prefix(newline == std::string_view::npos ? rest.size() : newline + 1);
  }
  for (const std::string& trace : traces) {
    out += "trace " + escape(trace) + "\n";
  }
  for (auto* from : p->getSourceFiles()) {
    if (from->isDeclarationFile || p->isSourceFileFromExternalLibrary(from)) continue;
    modulespecifiers::UserPreferences prefs{modulespecifiers::ImportModuleSpecifierPreference::ProjectRelative};
    if (p->getDefaultResolutionModeForFile(from) == core::resolutionModeESM)
      prefs.importModuleSpecifierEnding = modulespecifiers::ImportModuleSpecifierEndingPreference::Js;
    for (auto* to : p->getSourceFiles()) {
      if (from == to || p->isSourceFileDefaultLibrary(to->parseOptions.pathKey)) continue;
      auto target = p->getSourceOfProjectReferenceIfOutputIncluded(to->fileName(), to->parseOptions.pathKey);
      auto names = modulespecifiers::getModuleSpecifiersForFileWithInfo(from, target, p->options(), *p, prefs);
      out += "specifiers " + escape(from->fileName().asString()) + " " + escape(to->fileName().asString()) + " " +
             std::to_string(static_cast<int>(names.kind));
      for (const auto& name : names.specifiers) out += " " + escape(name.asString());
      out += "\n";
    }
    break;
  }
}

}  // namespace

int dumpPrograms(const char* listFile) {
  std::ifstream in(listFile);
  if (!in) {
    std::fprintf(stderr, "tspp-dump: cannot read %s\n", listFile);
    return 1;
  }
  std::string out;
  for (std::string config; std::getline(in, config);) {
    if (config.empty()) {
      continue;
    }
    out += "# " + config + "\n";
    dumpProgram(out, config);
    std::fwrite(out.data(), 1, out.size(), stdout);
    out.clear();
  }
  return 0;
}

}  // namespace tspp::dump
