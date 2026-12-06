// Port of tsc/internal/compiler/host.go, without content mappers.

#include "compiler/compiler.hpp"
#include "core/core.hpp"
#include "parser/parser.hpp"
#include "vfs/cachedvfs/cachedvfs.hpp"

namespace tspp::compiler {

namespace {

class DefaultCompilerHost final : public CompilerHost {
 public:
  DefaultCompilerHost(std::unique_ptr<vfs::FS> ownedFS, vfs::FS& fs, tspath::RootedDirectoryPath defaultLibraryPath,
                      tsoptions::ExtendedConfigCache* extendedConfigCache, TraceFunc trace)
      : ownedFS_(std::move(ownedFS)),
        fs_(fs),
        defaultLibraryPath_(std::move(defaultLibraryPath)),
        extendedConfigCache_(extendedConfigCache),
        trace_(std::move(trace)) {}

  vfs::FS& fs() override { return fs_; }

  tspath::RootedDirectoryPath defaultLibraryPath() override { return defaultLibraryPath_; }

  void trace(const diagnostics::Message& message, std::span<const std::string> args) override {
    if (trace_) {
      trace_(message, args);
    }
  }

  std::unique_ptr<ast::SourceFile> getSourceFile(const ast::SourceFileParseOptions& opts) override {
    std::optional<std::string> text = fs().readFile(opts.fileName);
    if (!text.has_value()) {
      return nullptr;
    }
    auto storage = std::make_shared<const std::string>(std::move(*text));
    std::unique_ptr<ast::SourceFile> file =
        parser::parseSourceFile(opts, *storage, core::ensureScriptKindFromFileName(opts.fileName.asString()));
    file->textStorage = std::move(storage);
    return file;
  }

  tsoptions::ParsedCommandLinePtr getResolvedProjectReference(const tspath::RootedFilePath& fileName,
                                                              const tspath::PathKey& path) override {
    tsoptions::DefaultParseConfigHost host(fs_);
    auto [commandLine, errors] = tsoptions::getParsedCommandLineOfConfigFilePath(
        fileName, path, nullptr, nullptr /*optionsRaw*/, host, extendedConfigCache_);
    return commandLine;
  }

 private:
  std::unique_ptr<vfs::FS> ownedFS_;
  vfs::FS& fs_;
  tspath::RootedDirectoryPath defaultLibraryPath_;
  tsoptions::ExtendedConfigCache* extendedConfigCache_;
  TraceFunc trace_;
};

}  // namespace

std::unique_ptr<CompilerHost> newCachedFSCompilerHost(vfs::FS& fs, tspath::RootedDirectoryPath defaultLibraryPath,
                                                      tsoptions::ExtendedConfigCache* extendedConfigCache,
                                                      TraceFunc trace) {
  auto cached = std::make_unique<vfs::cachedvfs::CachedFS>(fs);
  vfs::FS& cachedRef = *cached;
  return std::make_unique<DefaultCompilerHost>(std::move(cached), cachedRef, std::move(defaultLibraryPath),
                                               extendedConfigCache, std::move(trace));
}

std::unique_ptr<CompilerHost> newCompilerHost(vfs::FS& fs, tspath::RootedDirectoryPath defaultLibraryPath,
                                              tsoptions::ExtendedConfigCache* extendedConfigCache, TraceFunc trace) {
  return std::make_unique<DefaultCompilerHost>(nullptr, fs, std::move(defaultLibraryPath), extendedConfigCache,
                                               std::move(trace));
}

}  // namespace tspp::compiler
