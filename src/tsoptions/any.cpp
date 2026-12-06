// Go interface equality for tsoptions::Any.

#include "tsoptions/any.hpp"

#include "core/assert.hpp"

namespace tspp::tsoptions {

bool operator==(const Any& a, const Any& b) {
  if (a.value_.index() != b.value_.index()) {
    return false;
  }
  switch (a.kind()) {
    case Any::Kind::Slice:
    case Any::Kind::StringSlice:
      core::fatal("runtime error: comparing uncomparable type");
    default:
      return a.value_ == b.value_;
  }
}

void marshalAny(gostd::json::Encoder& encoder, const Any& value) {
  switch (value.kind()) {
    case Any::Kind::Nil:
      encoder.null();
      return;
    case Any::Kind::Bool:
      encoder.boolean(*value.asBool());
      return;
    case Any::Kind::Float64:
      encoder.number(*value.asFloat64());
      return;
    case Any::Kind::Int:
      encoder.integer(*value.asInt());
      return;
    case Any::Kind::String:
      encoder.string(*value.asString());
      return;
    case Any::Kind::Tristate:
      switch (*value.asTristate()) {
        case core::Tristate::True:
          encoder.boolean(true);
          return;
        case core::Tristate::False:
          encoder.boolean(false);
          return;
        default:
          encoder.null();
          return;
      }
    case Any::Kind::Enum:
      encoder.integer(value.asEnumValue()->value);
      return;
    case Any::Kind::Slice:
      encoder.beginArray();
      for (const Any& element : *value.asSlice()) {
        marshalAny(encoder, element);
      }
      encoder.endArray();
      return;
    case Any::Kind::StringSlice:
      encoder.beginArray();
      for (const std::string& element : *value.asStringSlice()) {
        encoder.string(element);
      }
      encoder.endArray();
      return;
    case Any::Kind::Map: {
      const AnyMapPtr& map = *value.asMap();
      if (map == nullptr) {
        encoder.null();
        return;
      }
      encoder.beginObject();
      for (size_t i = 0; i < map->size(); ++i) {
        const std::string& key = map->keys()[i];
        encoder.name(key);
        marshalAny(encoder, map->valueAt(key));
      }
      encoder.endObject();
      return;
    }
    case Any::Kind::StringSliceMap: {
      const StringListMapPtr& map = *value.asStringListMap();
      if (map == nullptr) {
        encoder.null();
        return;
      }
      encoder.beginObject();
      for (size_t i = 0; i < map->size(); ++i) {
        const std::string& key = map->keys()[i];
        encoder.name(key);
        encoder.beginArray();
        for (const std::string& element : map->valueAt(key)) {
          encoder.string(element);
        }
        encoder.endArray();
      }
      encoder.endObject();
      return;
    }
    case Any::Kind::EmptyStruct:
      encoder.beginObject();
      encoder.endObject();
      return;
  }
}

}  // namespace tspp::tsoptions
