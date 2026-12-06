// Port of tsc/internal/testutil/tsbaseline/util.go.

#include <array>
#include <utility>

#include "testutil/tsbaseline/tsbaseline.hpp"
#include "tspath/path.hpp"

namespace tspp::testutil::tsbaseline {

namespace {

constexpr std::string_view libFolder = "built/local/";
constexpr std::string_view builtFolder = "/.ts";

using Replacements = std::array<std::pair<std::string_view, std::string_view>, 7>;

constexpr Replacements testPathPrefixReplacer = {{
    {"/.ts/", ""},
    {"/.lib/", ""},
    {"/.src/", ""},
    {"bundled:///libs/", ""},
    {"file:///./ts/", "file:///"},
    {"file:///./lib/", "file:///"},
    {"file:///./src/", "file:///"},
}};

constexpr Replacements testPathTrailingReplacerTrailingSeparator = {{
    {"/.ts/", "/"},
    {"/.lib/", "/"},
    {"/.src/", "/"},
    {"bundled:///libs/", "/"},
    {"file:///./ts/", "file:///"},
    {"file:///./lib/", "file:///"},
    {"file:///./src/", "file:///"},
}};

// Go strings.Replacer.Replace: left to right without overlapping matches; at each position the first old string in
// argument order that matches wins.
std::string replace(std::string_view text, const Replacements& replacements) {
  std::string result;
  result.reserve(text.size());
  size_t i = 0;
  while (i < text.size()) {
    bool replaced = false;
    for (const auto& [oldText, newText] : replacements) {
      if (text.substr(i).starts_with(oldText)) {
        result += newText;
        i += oldText.size();
        replaced = true;
        break;
      }
    }
    if (!replaced) {
      result += text[i++];
    }
  }
  return result;
}

}  // namespace

std::string removeTestPathPrefixes(std::string_view text, bool retainTrailingDirectorySeparator) {
  return replace(text, retainTrailingDirectorySeparator ? testPathTrailingReplacerTrailingSeparator
                                                        : testPathPrefixReplacer);
}

bool isDefaultLibraryFile(std::string_view filePath) {
  std::string fileName = tspath::getBaseFileName(filePath);
  return fileName.starts_with("lib.") && fileName.ends_with(tspath::extensionDts);
}

bool isBuiltFile(std::string_view filePath) {
  return filePath.starts_with(libFolder) || filePath.starts_with(tspath::ensureTrailingDirectorySeparator(builtFolder));
}

bool isTsConfigFile(std::string_view path) {
  // !!! fix to check for just prefixes/suffixes
  return path.find("tsconfig") != std::string_view::npos && path.find("json") != std::string_view::npos;
}

}  // namespace tspp::testutil::tsbaseline
