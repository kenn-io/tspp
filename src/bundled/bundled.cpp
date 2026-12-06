// Port of tsc/internal/bundled/bundled.go and embed.go (the embedded build).

#include "bundled/bundled.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "core/assert.hpp"

namespace tspp::bundled {

namespace {

// embed.go

constexpr std::string_view scheme = "bundled:///";

bool splitPath(std::string_view path, std::string_view& rest) {
  if (!path.starts_with(scheme)) {
    return false;
  }
  rest = path.substr(scheme.size());
  return true;
}

// Go embeddedContents[rest], whose keys are "libs/<name>".
std::optional<std::string_view> embeddedContents(std::string_view rest) {
  constexpr std::string_view libsPrefix = "libs/";
  if (!rest.starts_with(libsPrefix)) {
    return std::nullopt;
  }
  std::string_view name = rest.substr(libsPrefix.size());
  std::span<const EmbeddedLib> libs = embeddedLibs();
  auto it = std::lower_bound(libs.begin(), libs.end(), name,
                             [](const EmbeddedLib& lib, std::string_view n) { return lib.name < n; });
  if (it == libs.end() || it->name != name) {
    return std::nullopt;
  }
  return it->contents;
}

class WrappedFS final : public vfs::FS {
 public:
  explicit WrappedFS(vfs::FS& fs) : fs_(fs) {}

  tspath::CaseSensitivity caseSensitivity() override { return fs_.caseSensitivity(); }

  bool fileExists(const tspath::RootedFilePath& path) override {
    if (std::string_view rest; splitPath(path.asString(), rest)) {
      return embeddedContents(rest).has_value();
    }
    return fs_.fileExists(path);
  }

  std::optional<std::string> readFile(const tspath::RootedFilePath& path) override {
    if (std::string_view rest; splitPath(path.asString(), rest)) {
      if (std::optional<std::string_view> contents = embeddedContents(rest)) {
        return std::string(*contents);
      }
      return std::nullopt;
    }
    return fs_.readFile(path);
  }

  bool directoryExists(const tspath::RootedDirectoryPath& path) override {
    if (std::string_view rest; splitPath(path.asString(), rest)) {
      return rest == "libs";
    }
    return fs_.directoryExists(path);
  }

  vfs::EntriesPtr getAccessibleEntries(const tspath::RootedDirectoryPath& path) override {
    if (std::string_view rest; splitPath(path.asString(), rest)) {
      auto result = std::make_shared<vfs::Entries>();
      if (rest.empty()) {
        result->directories = {"libs"};
      } else if (rest == "libs") {
        for (const EmbeddedLib& lib : embeddedLibs()) {
          result->files.emplace_back(lib.name);
        }
      }
      return result;
    }
    return fs_.getAccessibleEntries(path);
  }

  std::optional<vfs::FileInfo> stat(const tspath::RootedPath& path) override {
    if (std::string_view rest; splitPath(path.asString(), rest)) {
      if (rest.empty() || rest == "libs") {
        return vfs::FileInfo{.isDir = true};
      }
      if (std::optional<std::string_view> lib = embeddedContents(rest)) {
        return vfs::FileInfo{.isRegular = true, .size = static_cast<int64_t>(lib->size())};
      }
      return std::nullopt;
    }
    return fs_.stat(path);
  }

  tspath::RootedPath realpath(const tspath::RootedPath& path) override {
    if (std::string_view rest; splitPath(path.asString(), rest)) {
      return path;
    }
    return fs_.realpath(path);
  }

 private:
  vfs::FS& fs_;
};

}  // namespace

std::unique_ptr<vfs::FS> wrapFS(vfs::FS& fs) { return std::make_unique<WrappedFS>(fs); }

tspath::RootedDirectoryPath libPath() {
  return tspath::rootedDirectoryPathFromNormalized(std::string(scheme) + "libs");
}

bool isBundled(std::string_view path) {
  std::string_view rest;
  return splitPath(path, rest);
}

}  // namespace tspp::bundled
