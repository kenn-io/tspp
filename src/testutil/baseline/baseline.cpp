#include "testutil/baseline/baseline.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>

#include "core/assert.hpp"
#include "repo/repo.hpp"

namespace tspp::testutil::baseline {

namespace {

const std::filesystem::path& referenceRoot() {
  static const std::filesystem::path root = std::filesystem::path(repo::testDataPath()) / "baselines" / "reference";
  return root;
}

bool writeFile(const std::filesystem::path& path, std::string_view content, std::string& error) {
  std::ofstream out(path, std::ios::binary);
  out << content;
  if (!out) {
    error = "failed to write the local baseline file " + path.string();
    return false;
  }
  return true;
}

std::string writeComparison(std::string_view actualContent, const std::filesystem::path& local,
                            const std::filesystem::path& reference) {
  if (actualContent.empty()) {
    core::fatal(R"(the generated content was "". Return 'baseline.NoContent' if no baselining is required.)");
  }
  std::string error;
  if (!local.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(local.parent_path(), ec);
    if (ec) {
      return "failed to create directories for the local baseline file " + local.string() + ": " + ec.message();
    }
    std::filesystem::remove(local, ec);
    std::filesystem::remove(local.string() + ".delete", ec);
  }

  std::string expected(noContent);
  bool foundExpected = false;
  if (std::ifstream in(reference, std::ios::binary); in) {
    std::ostringstream content;
    content << in.rdbuf();
    expected = std::move(content).str();
    foundExpected = true;
  }
  if (expected == actualContent && !(actualContent == noContent && foundExpected)) {
    return "";
  }
  if (actualContent == noContent) {
    if (!local.empty() && !writeFile(local.string() + ".delete", "", error)) {
      return error;
    }
    return "the baseline file " + reference.string() + " should be deleted.";
  }
  if (!local.empty() && !writeFile(local, actualContent, error)) {
    return error;
  }
  if (!foundExpected) {
    return "new baseline created at " + local.string() + ".";
  }
  return "the baseline file " + reference.string() + " has changed.";
}

}  // namespace

std::string run(std::string_view fileName, std::string_view actual, const Options& opts) {
  std::filesystem::path local;
  if (!opts.localRoot.empty()) {
    local = std::filesystem::path(opts.localRoot) / opts.subfolder / fileName;
  }
  return writeComparison(actual, local, referenceRoot() / opts.subfolder / fileName);
}

}  // namespace tspp::testutil::baseline
