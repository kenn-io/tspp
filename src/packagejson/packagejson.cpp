// Port of tsc/internal/packagejson (packagejson.go, expected.go, jsonvalue.go, exportsorimports.go, cache.go).
//
// Go unmarshals package.json with encoding/json/v2: a field typed Expected[T] receives its raw JSON and re-unmarshals
// it with default options (so duplicate names inside it make it invalid), while JSONValue and ExportsOrImports read
// from the outer decoder, which allows duplicate names. A name that appears twice is unmarshaled twice into the same
// field.

#include "packagejson/packagejson.hpp"

#include <charconv>
#include <cmath>
#include <cstdlib>

#include "core/assert.hpp"
#include "core/version.hpp"
#include "diagnostics/messages.gen.hpp"
#include "gostd/json.hpp"
#include "semver/semver.hpp"

namespace tspp::packagejson {

namespace {

using gostd::json::Value;

// Go's actualJSONType: the kind of the first byte of the raw value.
std::string actualJSONTypeOf(const Value& v) {
  switch (v.raw[0]) {
    case '"':
      return "string";
    case 't':
    case 'f':
      return "boolean";
    case '[':
      return "array";
    case '{':
      return "object";
    default:
      return "number";
  }
}

bool convert(const Value& v, std::string& out) {
  if (v.kind == Value::Kind::Null) {
    out.clear();
    return true;
  }
  if (v.kind != Value::Kind::String) {
    return false;
  }
  out = v.string;
  return true;
}

bool convert(const Value& v, std::map<std::string, std::string>& out) {
  if (v.kind != Value::Kind::Object) {
    return false;
  }
  std::map<std::string, std::string> result = out;
  for (const gostd::json::Member& member : v.members) {
    std::string value;
    if (!convert(member.value, value)) {
      return false;
    }
    result[member.name] = std::move(value);
  }
  out = std::move(result);
  return true;
}

// Go Expected[T].UnmarshalJSON.
template <class T>
void unmarshalExpected(Expected<T>& e, const Value& v) {
  if (v.raw == "null") {
    e = Expected<T>{.actualJSONType = "null", .null = true};
    return;
  }
  // json.Unmarshal(data, &e.Value) with default options: duplicate names anywhere in the value fail it.
  if (!gostd::json::hasDuplicateNames(v)) {
    if (T value = e.value; convert(v, value)) {
      e.value = std::move(value);
      e.valid = true;
    }
  }
  e.actualJSONType = actualJSONTypeOf(v);
}

// Go JSONValue.unmarshalJSONValueFrom: false on a value Go cannot decode (a number outside float64).
bool unmarshalJSONValue(JSONValue& out, const Value& v) {
  switch (v.kind) {
    case Value::Kind::Null:
      out.value = std::monostate();
      out.type = JSONValueType::Null;
      return true;
    case Value::Kind::String:
      out.type = JSONValueType::String;
      out.value = v.string;
      return true;
    case Value::Kind::Array: {
      std::vector<JSONValue> elements;
      for (const Value& element : v.elements) {
        JSONValue converted;
        if (!unmarshalJSONValue(converted, element)) {
          return false;
        }
        elements.push_back(std::move(converted));
      }
      out.type = JSONValueType::Array;
      out.value = std::move(elements);
      return true;
    }
    case Value::Kind::Object: {
      auto object = std::make_shared<JSONObject>();
      for (const gostd::json::Member& member : v.members) {
        JSONValue converted;
        if (!unmarshalJSONValue(converted, member.value)) {
          return false;
        }
        object->set(member.name, std::move(converted));
      }
      out.type = JSONValueType::Object;
      out.value = std::move(object);
      return true;
    }
    case Value::Kind::True:
    case Value::Kind::False:
      out.type = JSONValueType::Boolean;
      out.value = v.kind == Value::Kind::True;
      return true;
    case Value::Kind::Number: {
      out.type = JSONValueType::Number;
      std::string text(v.raw);
      char* end = nullptr;
      double number = std::strtod(text.c_str(), &end);
      if (std::isinf(number)) {
        return false;
      }
      out.value = number;
      return true;
    }
  }
  return false;
}

}  // namespace

std::string_view expectedJSONTypeOfString() { return "string"; }

std::string jsonValueTypeString(JSONValueType t) {
  switch (t) {
    case JSONValueType::Null:
      return "null";
    case JSONValueType::String:
      return "string";
    case JSONValueType::Number:
      return "number";
    case JSONValueType::Boolean:
      return "boolean";
    case JSONValueType::Array:
      return "array";
    case JSONValueType::Object:
      return "object";
    default:
      return "unknown(" + std::to_string(static_cast<int>(t)) + ")";
  }
}

bool parse(std::string_view data, Fields& fields) {
  fields = Fields();
  Value document;
  if (!gostd::json::parse(data, true /*allowDuplicateNames*/, document)) {
    return false;
  }
  if (document.kind == Value::Kind::Null) {
    return true;
  }
  if (document.kind != Value::Kind::Object) {
    return false;
  }
  Fields parsed;
  for (const gostd::json::Member& member : document.members) {
    const std::string& name = member.name;
    const Value& v = member.value;
    if (name == "name") {
      unmarshalExpected(parsed.name, v);
    } else if (name == "version") {
      unmarshalExpected(parsed.version, v);
    } else if (name == "type") {
      unmarshalExpected(parsed.type, v);
    } else if (name == "tsconfig") {
      unmarshalExpected(parsed.tsconfig, v);
    } else if (name == "main") {
      unmarshalExpected(parsed.main, v);
    } else if (name == "types") {
      unmarshalExpected(parsed.types, v);
    } else if (name == "typings") {
      unmarshalExpected(parsed.typings, v);
    } else if (name == "typesVersions" || name == "imports" || name == "exports") {
      JSONValue& field = name == "typesVersions" ? parsed.typesVersions
                         : name == "imports"     ? parsed.imports
                                                 : parsed.exports;
      if (!unmarshalJSONValue(field, v)) {
        return false;
      }
    } else if (name == "dependencies") {
      unmarshalExpected(parsed.dependencies, v);
    } else if (name == "devDependencies") {
      unmarshalExpected(parsed.devDependencies, v);
    } else if (name == "peerDependencies") {
      unmarshalExpected(parsed.peerDependencies, v);
    } else if (name == "optionalDependencies") {
      unmarshalExpected(parsed.optionalDependencies, v);
    }
  }
  fields = std::move(parsed);
  return true;
}

bool JSONValue::isFalsy() const {
  switch (type) {
    case JSONValueType::NotPresent:
    case JSONValueType::Null:
      return true;
    case JSONValueType::String:
      return std::get<std::string>(value).empty();
    case JSONValueType::Number:
      return std::get<double>(value) == 0;
    case JSONValueType::Boolean:
      return !std::get<bool>(value);
    default:
      return false;
  }
}

const JSONObject& JSONValue::asObject() const {
  TSPP_ASSERT(type == JSONValueType::Object, "expected object");
  return *std::get<std::shared_ptr<JSONObject>>(value);
}

const std::vector<JSONValue>& JSONValue::asArray() const {
  TSPP_ASSERT(type == JSONValueType::Array, "expected array");
  return std::get<std::vector<JSONValue>>(value);
}

const std::string& JSONValue::asString() const {
  TSPP_ASSERT(type == JSONValueType::String, "expected string");
  return std::get<std::string>(value);
}

namespace {

enum class ObjectKind : int8_t { Unknown, Subpaths, Conditions, Imports, Invalid };

// Go initObjectKind, computed on each call as Go's value receivers do.
ObjectKind objectKindOf(const JSONValue& e) {
  if (e.type != JSONValueType::Object) {
    return ObjectKind::Unknown;
  }
  const JSONObject& obj = e.asObject();
  if (obj.size() > 0) {
    bool seenDot = false;
    bool seenHash = false;
    bool seenOther = false;
    for (const std::string& k : obj.keys()) {
      if (!k.empty()) {
        seenDot = seenDot || k[0] == '.';
        seenHash = seenHash || k[0] == '#';
        seenOther = seenOther || (k[0] != '.' && k[0] != '#');
        if (seenOther && (seenDot || seenHash)) {
          return ObjectKind::Invalid;
        }
      }
    }
    if (seenDot) {
      return ObjectKind::Subpaths;
    }
    if (seenHash) {
      return ObjectKind::Imports;
    }
  }
  return ObjectKind::Conditions;
}

}  // namespace

bool JSONValue::isSubpaths() const { return objectKindOf(*this) == ObjectKind::Subpaths; }
bool JSONValue::isImports() const { return objectKindOf(*this) == ObjectKind::Imports; }
bool JSONValue::isConditions() const { return objectKindOf(*this) == ObjectKind::Conditions; }

const VersionPaths& PackageJson::getVersionPaths(const TraceFunc& trace) {
  std::call_once(once_, [&] {
    static const semver::Version typeScriptVersion = semver::mustParse(core::version());
    if (fields.typesVersions.type == JSONValueType::NotPresent) {
      versionTraces_.push_back({&diagnostics::X_package_json_does_not_have_a_0_field, {"typesVersions"}});
      return;
    }
    if (fields.typesVersions.type != JSONValueType::Object) {
      versionTraces_.push_back({&diagnostics::Expected_type_of_0_field_in_package_json_to_be_1_got_2,
                                {"typesVersions", "object", jsonValueTypeString(fields.typesVersions.type)}});
      return;
    }
    versionTraces_.push_back(
        {&diagnostics::X_package_json_has_a_typesVersions_field_with_version_specific_path_mappings,
         {"typesVersions"}});
    const JSONObject& object = fields.typesVersions.asObject();
    for (const std::string& key : object.keys()) {
      const JSONValue& value = object.valueAt(key);
      semver::VersionRange keyRange;
      if (!semver::tryParseVersionRange(key, keyRange)) {
        versionTraces_.push_back(
            {&diagnostics::X_package_json_has_a_typesVersions_entry_0_that_is_not_a_valid_semver_range, {key}});
        continue;
      }
      if (keyRange.test(typeScriptVersion)) {
        if (value.type != JSONValueType::Object) {
          versionTraces_.push_back({&diagnostics::Expected_type_of_0_field_in_package_json_to_be_1_got_2,
                                    {"typesVersions['" + key + "']", "object", jsonValueTypeString(value.type)}});
          return;
        }
        versionPaths_.version = key;
        versionPaths_.pathsJSON = &value.asObject();
        return;
      }
    }
    versionTraces_.push_back({&diagnostics::X_package_json_does_not_have_a_typesVersions_entry_that_matches_version_0,
                              {std::string(core::versionMajorMinor())}});
  });
  if (trace) {
    for (const DiagnosticAndArgs& msg : versionTraces_) {
      trace(*msg.message, msg.args);
    }
  }
  return versionPaths_;
}

std::shared_ptr<collections::OrderedMap<std::string, core::Slice<std::string>>> VersionPaths::getPaths() const {
  if (!exists()) {
    return nullptr;
  }
  if (paths_ != nullptr) {
    return paths_;
  }
  auto paths = collections::OrderedMap<std::string, core::Slice<std::string>>::withSizeHint(pathsJSON->size());
  for (const std::string& key : pathsJSON->keys()) {
    const JSONValue& value = pathsJSON->valueAt(key);
    if (value.type != JSONValueType::Array) {
      continue;
    }
    auto slice = core::Slice<std::string>::make(value.asArray().size());
    for (size_t i = 0; i < value.asArray().size(); ++i) {
      const JSONValue& path = value.asArray()[i];
      if (path.type != JSONValueType::String) {
        continue;
      }
      slice[i] = path.asString();
    }
    paths->set(key, std::move(slice));
  }
  paths_ = paths;
  return paths_;
}

PackageDirectory newPackageDirectory(const tspath::RootedDirectoryPath& directory,
                                     tspath::CaseSensitivity caseSensitivity) {
  return PackageDirectory(directory, caseSensitivity.pathKey(directory.asPath()));
}

PackageDirectory PackageDirectory::parent() const {
  tspath::RootedDirectoryPath parentName = name_.asPath().directory();
  tspath::PathKey parentKey = key_.parent();
  if (parentName == name_) {
    return *this;
  }
  return PackageDirectory(std::move(parentName), std::move(parentKey));
}

InfoCacheEntryPtr InfoCacheEntry::withPackageDirectory(const InfoCacheEntryPtr& self,
                                                       const PackageDirectory& directory) const {
  if (packageDirectory == directory) {
    return self;
  }
  auto copy = std::make_shared<InfoCacheEntry>();
  copy->packageDirectory = directory;
  copy->directoryExists = directoryExists;
  copy->contents = contents;
  return copy;
}

InfoCacheEntryPtr InfoCache::get(const PackageDirectory& directory) {
  std::lock_guard lock(mutex_);
  auto it = entries_.find(directory.pathKey());
  return it == entries_.end() ? nullptr : it->second;
}

InfoCacheEntryPtr InfoCache::set(const PackageDirectory& directory, InfoCacheEntryPtr info) {
  std::lock_guard lock(mutex_);
  auto [it, inserted] = entries_.try_emplace(directory.pathKey(), std::move(info));
  return it->second;
}

}  // namespace tspp::packagejson
