#pragma once

// Port of tsc/internal/bundled (bundled.go, embed.go): the lib .d.ts files built into the binary, served under the
// bundled:/// scheme through a wrapping file system.

#include <memory>
#include <span>
#include <string_view>

#include "tspath/path.hpp"
#include "vfs/vfs.hpp"

namespace tspp::bundled {

struct EmbeddedLib {
  std::string_view name;  // e.g. "lib.d.ts"
  std::string_view contents;
};

// Every bundled lib file, sorted by name (Go LibNames with embeddedContents). Generated in libs.gen.cpp.
std::span<const EmbeddedLib> embeddedLibs();

// Go WrapFS: a file system that serves bundled:/// paths from the embedded files and passes the rest to fs.
std::unique_ptr<vfs::FS> wrapFS(vfs::FS& fs);

// Go LibPath: the directory holding the bundled lib files, bundled:///libs.
tspath::RootedDirectoryPath libPath();

bool isBundled(std::string_view path);

}  // namespace tspp::bundled
