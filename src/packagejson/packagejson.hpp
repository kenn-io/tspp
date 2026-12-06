#pragma once

// Port of tsc/internal/packagejson (packagejson.go, expected.go, jsonvalue.go, exportsorimports.go, cache.go): the
// package.json fields module resolution reads, with Go's json/v2 unmarshaling rules. The content-mapper manifest
// fields ("typescript.contentMapper") arrive with content mappers.

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "collections/ordered_map.hpp"
#include "collections/syncmap.hpp"
#include "core/slice.hpp"
#include "diagnostics/diagnostics.hpp"
#include "tspath/path.hpp"

namespace tspp::packagejson {

// expected.go: a field of an expected JSON type, remembering what the JSON had.
template <class T>
struct Expected {
  std::string actualJSONType;
  bool null = false;
  bool valid = false;
  T value{};

  bool isPresent() const { return !actualJSONType.empty(); }
  bool isValid() const { return valid; }
  // Go GetValue: the value and whether it was valid.
  const T* getValue() const { return valid ? &value : nullptr; }
};

std::string_view expectedJSONTypeOfString();

// jsonvalue.go
enum class JSONValueType : int8_t { NotPresent, Null, String, Number, Boolean, Array, Object };
std::string jsonValueTypeString(JSONValueType t);

class JSONValue;
using JSONObject = collections::OrderedMap<std::string, JSONValue>;

class JSONValue {
 public:
  JSONValueType type = JSONValueType::NotPresent;
  std::variant<std::monostate, std::string, double, bool, std::vector<JSONValue>, std::shared_ptr<JSONObject>> value;

  bool isPresent() const { return type != JSONValueType::NotPresent; }
  bool isFalsy() const;
  const JSONObject& asObject() const;
  const std::vector<JSONValue>& asArray() const;
  const std::string& asString() const;

  // exportsorimports.go: what kind of object an exports or imports value is.
  bool isSubpaths() const;
  bool isImports() const;
  bool isConditions() const;
};

// Go's ExportsOrImports is a JSONValue whose children are ExportsOrImports; the C++ JSONValue is both.
using ExportsOrImports = JSONValue;

// packagejson.go
struct HeaderFields {
  Expected<std::string> name;
  Expected<std::string> version;
  Expected<std::string> type;
};

struct PathFields {
  Expected<std::string> tsconfig;
  Expected<std::string> main;
  Expected<std::string> types;
  Expected<std::string> typings;
  JSONValue typesVersions;
  ExportsOrImports imports;
  ExportsOrImports exports;
};

struct DependencyFields {
  Expected<std::map<std::string, std::string>> dependencies;
  Expected<std::map<std::string, std::string>> devDependencies;
  Expected<std::map<std::string, std::string>> peerDependencies;
  Expected<std::map<std::string, std::string>> optionalDependencies;
};

struct Fields : HeaderFields, PathFields, DependencyFields {};

// Go Parse: false on a JSON error (fields are then zero).
bool parse(std::string_view data, Fields& fields);

// cache.go

struct VersionPaths {
  std::string version;
  const JSONObject* pathsJSON = nullptr;

  bool exists() const { return !version.empty() && pathsJSON != nullptr; }
  // The paths mapping, computed once.
  std::shared_ptr<collections::OrderedMap<std::string, core::Slice<std::string>>> getPaths() const;

 private:
  mutable std::shared_ptr<collections::OrderedMap<std::string, core::Slice<std::string>>> paths_;
};

struct DiagnosticAndArgs {
  const diagnostics::Message* message;
  std::vector<std::string> args;
};

using TraceFunc = std::function<void(const diagnostics::Message&, std::vector<std::string>)>;

class PackageJson {
 public:
  Fields fields;
  bool parseable = false;

  // Go GetVersionPaths: computed once; replays the traces to trace when it is set.
  // A copy, as Go returns one: each copy computes its paths map itself, so threads never share that lazy state.
  VersionPaths getVersionPaths(const TraceFunc& trace);

 private:
  std::once_flag once_;
  VersionPaths versionPaths_;
  std::vector<DiagnosticAndArgs> versionTraces_;
};

class PackageDirectory {
 public:
  PackageDirectory() = default;
  PackageDirectory(tspath::RootedDirectoryPath name, tspath::PathKey key)
      : name_(std::move(name)), key_(std::move(key)) {}

  std::string toString() const { return name_.asString(); }
  const tspath::RootedDirectoryPath& asDirectoryPath() const { return name_; }
  const tspath::PathKey& pathKey() const { return key_; }
  PackageDirectory parent() const;
  tspath::RootedFilePath resolveFile(std::string_view path) const { return name_.resolveFile(path); }
  friend bool operator==(const PackageDirectory&, const PackageDirectory&) = default;

 private:
  tspath::RootedDirectoryPath name_;
  tspath::PathKey key_;
};

PackageDirectory newPackageDirectory(const tspath::RootedDirectoryPath& directory,
                                     tspath::CaseSensitivity caseSensitivity);

struct InfoCacheEntry {
  PackageDirectory packageDirectory;
  bool directoryExists = false;
  std::shared_ptr<PackageJson> contents;

  bool exists() const { return contents != nullptr; }
  // Go WithPackageDirectory: an entry whose PackageDirectory is the caller's.
  std::shared_ptr<const InfoCacheEntry> withPackageDirectory(const std::shared_ptr<const InfoCacheEntry>& self,
                                                             const PackageDirectory& packageDirectory) const;
};
using InfoCacheEntryPtr = std::shared_ptr<const InfoCacheEntry>;

// Go's Exists on a possibly-nil *InfoCacheEntry.
inline bool exists(const InfoCacheEntryPtr& entry) { return entry != nullptr && entry->exists(); }

// Go InfoCache: package.json lookups by canonical package directory; the first entry stored wins.
class InfoCache {
 public:
  explicit InfoCache(tspath::CaseSensitivity caseSensitivity) : caseSensitivity_(caseSensitivity) {}

  PackageDirectory packageDirectory(const tspath::RootedDirectoryPath& directory) const {
    return newPackageDirectory(directory, caseSensitivity_);
  }
  tspath::CaseSensitivity caseSensitivity() const { return caseSensitivity_; }
  InfoCacheEntryPtr get(const PackageDirectory& directory);
  InfoCacheEntryPtr set(const PackageDirectory& directory, InfoCacheEntryPtr info);

 private:
  collections::SyncMap<tspath::PathKey, InfoCacheEntryPtr> entries_;
  tspath::CaseSensitivity caseSensitivity_;
};

}  // namespace tspp::packagejson
