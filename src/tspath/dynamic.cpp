// Port of tsc/internal/tspath/dynamic.go (the functions ported so far): encoded paths of dynamic (virtual, URI-named)
// files, which only the language service creates; tsc's paths never take these branches.

#include "gostd/utf8.hpp"
#include "tspath/path.hpp"

namespace tspp::tspath {

namespace {

constexpr std::string_view dynamicURIPathSegmentEscapePrefix = "~ts-uri-escape~";
constexpr std::string_view dynamicURIModuleSpecifierEscapePrefix = "~ts-uri-spec~";
constexpr std::string_view dynamicURINoPathEscapePrefix = "~ts-uri-no-path~";

// Go strings.Cut(s, sep).
bool cut(std::string_view s, std::string_view sep, std::string_view& before, std::string_view& after) {
  size_t at = s.find(sep);
  if (at == std::string_view::npos) {
    before = s;
    after = {};
    return false;
  }
  before = s.substr(0, at);
  after = s.substr(at + sep.size());
  return true;
}

// Go hex.EncodeToString.
std::string hexEncode(std::string_view bytes) {
  constexpr std::string_view digits = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (char c : bytes) {
    auto b = static_cast<unsigned char>(c);
    out.push_back(digits[b >> 4]);
    out.push_back(digits[b & 0xf]);
  }
  return out;
}

// Go hex.DecodeString: false on an odd length or a non-hex digit.
bool hexDecode(std::string_view text, std::string& out) {
  if (text.size() % 2 != 0) {
    return false;
  }
  auto value = [](char c) -> int {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
      return c - 'A' + 10;
    }
    return -1;
  };
  out.clear();
  for (size_t i = 0; i < text.size(); i += 2) {
    int hi = value(text[i]);
    int lo = value(text[i + 1]);
    if (hi < 0 || lo < 0) {
      return false;
    }
    out.push_back(static_cast<char>((hi << 4) | lo));
  }
  return true;
}

// Go utf8.Valid.
bool validUTF8(std::string_view s) {
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeRuneInString(s);
    if (r == gostd::utf8::runeError && size == 1) {
      return false;
    }
    s.remove_prefix(static_cast<size_t>(size));
  }
  return true;
}

std::string forceEncodeDynamicURIPathSegment(std::string_view segment, bool preserveExtension);
std::string encodeDynamicURIPath(std::string_view path, bool preserveFinalExtension);
bool dynamicURIPathNeedsEncoding(std::string_view path);
bool dynamicURIPathSegmentNeedsEncoding(std::string_view segment);
std::string encodeDynamicURIPathSegment(std::string_view segment, bool preserveExtension);

std::string encodeDynamicURIPathRootAware(std::string_view path, bool preserveFinalExtension) {
  std::string encoded = encodeDynamicURIPath(path, preserveFinalExtension);
  if (!pathIsAbsolute(encoded)) {
    return encoded;
  }
  std::string_view first;
  std::string_view rest;
  if (!cut(encoded, "/", first, rest)) {
    return forceEncodeDynamicURIPathSegment(first, preserveFinalExtension);
  }
  return forceEncodeDynamicURIPathSegment(first, false) + "/" + std::string(rest);
}

std::string encodeDynamicRelativeURIPath(std::string_view path, bool preserveFinalExtension) {
  return encodeDynamicURIPathRootAware(path, preserveFinalExtension);
}

std::string encodeDynamicURIPath(std::string_view path, bool preserveFinalExtension) {
  if (!dynamicURIPathNeedsEncoding(path)) {
    return std::string(path);
  }
  std::string result;
  result.reserve(path.size() + dynamicURIPathSegmentEscapePrefix.size());
  for (;;) {
    std::string_view segment;
    std::string_view rest;
    bool found = cut(path, "/", segment, rest);
    result += encodeDynamicURIPathSegment(segment, preserveFinalExtension && !found);
    if (!found) {
      return result;
    }
    result.push_back('/');
    path = rest;
  }
}

std::string encodeDynamicModuleSpecifierSegment(std::string_view segment, bool preserveExtension);

std::string encodeDynamicModuleSpecifier(std::string_view specifier, bool preserveFinalExtension) {
  if (specifier.find(dynamicURIPathSegmentEscapePrefix) == std::string_view::npos &&
      specifier.find(dynamicURIModuleSpecifierEscapePrefix) == std::string_view::npos) {
    return std::string(specifier);
  }
  std::string result;
  result.reserve(specifier.size() + dynamicURIPathSegmentEscapePrefix.size());
  for (;;) {
    size_t separator = specifier.find_first_of("/\\");
    if (separator == std::string_view::npos) {
      result += encodeDynamicModuleSpecifierSegment(specifier, preserveFinalExtension);
      return result;
    }
    result += encodeDynamicModuleSpecifierSegment(specifier.substr(0, separator), false);
    result.push_back(specifier[separator]);
    specifier.remove_prefix(separator + 1);
  }
}

std::string encodeDynamicModuleSpecifierSegment(std::string_view segment, bool preserveExtension) {
  if (segment.starts_with(dynamicURIModuleSpecifierEscapePrefix)) {
    std::string physical = std::string(dynamicURIPathSegmentEscapePrefix) +
                           std::string(segment.substr(dynamicURIModuleSpecifierEscapePrefix.size()));
    if (decodeDynamicURIPathSegment(physical) != physical) {
      return physical;
    }
  }
  if (segment.starts_with(dynamicURIPathSegmentEscapePrefix)) {
    return forceEncodeDynamicURIPathSegment(segment, preserveExtension);
  }
  return std::string(segment);
}

bool dynamicURIPathNeedsEncoding(std::string_view path) {
  for (;;) {
    std::string_view segment;
    std::string_view rest;
    bool found = cut(path, "/", segment, rest);
    if (dynamicURIPathSegmentNeedsEncoding(segment)) {
      return true;
    }
    if (!found) {
      return false;
    }
    path = rest;
  }
}

std::string encodeDynamicURIPathSegment(std::string_view segment, bool preserveExtension) {
  if (dynamicURIPathSegmentNeedsEncoding(segment)) {
    return forceEncodeDynamicURIPathSegment(segment, preserveExtension);
  }
  return std::string(segment);
}

bool dynamicURIPathSegmentNeedsEncoding(std::string_view segment) {
  return segment.empty() || segment == "." || segment == ".." ||
         segment.starts_with(dynamicURIPathSegmentEscapePrefix) ||
         segment.starts_with(dynamicURIModuleSpecifierEscapePrefix) ||
         segment.starts_with(dynamicURINoPathEscapePrefix) || segment.find('\\') != std::string_view::npos;
}

std::pair<std::string_view, std::string> splitDynamicURIFileExtension(std::string_view segment);

std::string forceEncodeDynamicURIPathSegment(std::string_view segment, bool preserveExtension) {
  std::string extension;
  if (preserveExtension && segment != "." && segment != "..") {
    std::tie(segment, extension) = splitDynamicURIFileExtension(segment);
  }
  return std::string(dynamicURIPathSegmentEscapePrefix) + hexEncode(segment) + "~" + extension;
}

std::pair<std::string_view, std::string> splitDynamicURIFileExtension(std::string_view segment) {
  size_t backslash = segment.rfind('\\');
  std::string_view baseName = backslash == std::string_view::npos ? segment : segment.substr(backslash + 1);
  std::string extension = getDeclarationFileExtension(baseName);
  if (extension.empty()) {
    extension = getAnyExtensionFromPath(baseName, {}, caseSensitive);
  }
  if (!extension.empty()) {
    segment = segment.substr(0, segment.size() - extension.size());
  }
  return {segment, std::move(extension)};
}

// Go strings.Split(s, "/").
std::vector<std::string_view> splitSlash(std::string_view s) {
  std::vector<std::string_view> parts;
  for (;;) {
    size_t slash = s.find('/');
    if (slash == std::string_view::npos) {
      parts.push_back(s);
      return parts;
    }
    parts.push_back(s.substr(0, slash));
    s.remove_prefix(slash + 1);
  }
}

}  // namespace

bool isEncodedDynamicFileName(std::string_view path) { return path.starts_with(dynamicURIFileNamePrefix); }

std::string canonicalDynamicURIPath(std::string_view path) {
  if (isEncodedDynamicFileName(path) && getRootLength(path) == static_cast<int32_t>(path.size()) &&
      !hasTrailingDirectorySeparator(path)) {
    return std::string(path) + directorySeparator;
  }
  return std::string(path);
}

std::string encodeDynamicRelativeURIPath(std::string_view path) { return encodeDynamicRelativeURIPath(path, true); }

std::string encodeDynamicRelativeURIDirectoryPath(std::string_view path) {
  return encodeDynamicRelativeURIPath(path, false);
}

std::string encodeDynamicModuleSpecifier(std::string_view specifier) {
  return encodeDynamicModuleSpecifier(specifier, true);
}

std::string encodeDynamicDirectorySpecifier(std::string_view specifier) {
  return encodeDynamicModuleSpecifier(specifier, false);
}

std::string decodeDynamicURIPath(std::string_view path) {
  if (path.find(dynamicURIPathSegmentEscapePrefix) == std::string_view::npos) {
    return std::string(path);
  }
  std::string result;
  bool first = true;
  for (std::string_view segment : splitSlash(path)) {
    if (!first) {
      result.push_back('/');
    }
    first = false;
    result += decodeDynamicURIPathSegment(segment);
  }
  return result;
}

bool decodeDynamicURIPathForDisk(std::string_view path, std::string& result) {
  std::string decoded = decodeDynamicURIPath(path);
  if (pathIsAbsolute(decoded)) {
    return false;
  }
  std::string_view remaining = decoded;
  for (;;) {
    std::string_view segment;
    std::string_view rest;
    bool found = cut(remaining, "/", segment, rest);
    if (segment.empty()) {
      if (!found) {
        result = std::move(decoded);
        return true;
      }
      return false;
    }
    if (segment == "." || segment == ".." || segment.find('\\') != std::string_view::npos) {
      return false;
    }
    if (!found) {
      result = std::move(decoded);
      return true;
    }
    remaining = rest;
  }
}

std::string decodeDynamicURIPathSegment(std::string_view segment) {
  std::string decoded;
  if (!tryDecodeDynamicURIPathSegment(segment, decoded)) {
    return std::string(segment);
  }
  return decoded;
}

bool tryDecodeDynamicURIPathSegment(std::string_view segment, std::string& result) {
  if (!segment.starts_with(dynamicURIPathSegmentEscapePrefix)) {
    if (dynamicURIPathSegmentNeedsEncoding(segment)) {
      return false;
    }
    result = segment;
    return true;
  }
  std::string_view encoded = segment.substr(dynamicURIPathSegmentEscapePrefix.size());
  std::string_view hexPart;
  std::string_view extension;
  if (!cut(encoded, "~", hexPart, extension)) {
    return false;
  }
  std::string decoded;
  if (!hexDecode(hexPart, decoded) || !validUTF8(decoded)) {
    return false;
  }
  std::string_view base;
  std::string_view suffix;
  if (cut(decoded, std::string_view("\0", 1), base, suffix)) {
    result = std::string(base) + std::string(extension) + std::string(suffix);
    return true;
  }
  result = decoded + std::string(extension);
  return true;
}

}  // namespace tspp::tspath
