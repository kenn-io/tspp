#pragma once

// Go's `any` as tsoptions uses it: configuration values read from JSON (nil, bool, float64, string, []any and
// *OrderedMap[string, any]) and the typed values the option parsers store beside them (int, core.Tristate, the
// option enums, []string and *OrderedMap[string, []string]). Comparison follows Go's interface ==: equal dynamic
// types and equal values, with maps compared by pointer.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

#include "collections/ordered_map.hpp"
#include "core/options.gen.hpp"
#include "core/slice.hpp"
#include "core/tristate.hpp"
#include "gostd/json.hpp"

namespace tspp::tsoptions {

class Any;
using AnyMap = collections::OrderedMap<std::string, Any>;
using AnyMapPtr = std::shared_ptr<AnyMap>;
using StringListMap = collections::OrderedMap<std::string, core::Slice<std::string>>;
using StringListMapPtr = std::shared_ptr<StringListMap>;

// The Go types of the option enums, which an `any` remembers.
enum class EnumType : uint8_t {
  ModuleDetectionKind,
  ModuleKind,
  ModuleResolutionKind,
  NewLineKind,
  ScriptTarget,
  JsxEmit
};

template <class E>
constexpr EnumType enumTypeOf() {
  if constexpr (std::is_same_v<E, core::ModuleDetectionKind>) {
    return EnumType::ModuleDetectionKind;
  } else if constexpr (std::is_same_v<E, core::ModuleKind>) {
    return EnumType::ModuleKind;
  } else if constexpr (std::is_same_v<E, core::ModuleResolutionKind>) {
    return EnumType::ModuleResolutionKind;
  } else if constexpr (std::is_same_v<E, core::NewLineKind>) {
    return EnumType::NewLineKind;
  } else if constexpr (std::is_same_v<E, core::ScriptTarget>) {
    return EnumType::ScriptTarget;
  } else {
    static_assert(std::is_same_v<E, core::JsxEmit>);
    return EnumType::JsxEmit;
  }
}

struct EnumValue {
  EnumType type;
  int32_t value;
  friend bool operator==(const EnumValue&, const EnumValue&) = default;
};

// Go struct{}{}, which convertToJson returns for a file with no root expression.
struct EmptyStruct {
  friend bool operator==(const EmptyStruct&, const EmptyStruct&) = default;
};

class Any {
 public:
  enum class Kind : uint8_t {
    Nil,
    Bool,
    Float64,
    Int,
    String,
    Tristate,
    Enum,
    Slice,
    StringSlice,
    Map,
    StringSliceMap,
    EmptyStruct,
  };

  Any() = default;
  Any(std::nullptr_t) {}                                       // NOLINT(google-explicit-constructor)
  Any(bool value) : value_(value) {}                           // NOLINT(google-explicit-constructor)
  Any(double value) : value_(value) {}                         // NOLINT(google-explicit-constructor)
  Any(std::string value) : value_(std::move(value)) {}         // NOLINT(google-explicit-constructor)
  Any(std::string_view value) : value_(std::string(value)) {}  // NOLINT(google-explicit-constructor)
  Any(const char* value) : value_(std::string(value)) {}       // NOLINT(google-explicit-constructor)
  Any(core::Tristate value) : value_(value) {}                 // NOLINT(google-explicit-constructor)
  template <class E>
    requires std::is_enum_v<E> && (!std::is_same_v<E, core::Tristate>)
  Any(E value) : value_(EnumValue{enumTypeOf<E>(), static_cast<int32_t>(value)}) {}  // NOLINT
  Any(core::Slice<Any> value) : value_(std::move(value)) {}                          // NOLINT
  Any(core::Slice<std::string> value) : value_(std::move(value)) {}                  // NOLINT
  Any(AnyMapPtr value) : value_(std::move(value)) {}                                 // NOLINT
  Any(StringListMapPtr value) : value_(std::move(value)) {}                          // NOLINT
  Any(EmptyStruct value) : value_(value) {}                                          // NOLINT

  // Go int (a number parsed from the command line), 64 bits as on tsgo's platforms.
  static Any goInt(int64_t value) {
    Any result;
    result.value_ = value;
    return result;
  }

  Kind kind() const { return static_cast<Kind>(value_.index()); }
  bool isNil() const { return kind() == Kind::Nil; }

  // Go type assertions: the value when it has that dynamic type, else nullptr.
  const bool* asBool() const& { return std::get_if<bool>(&value_); }
  const double* asFloat64() const& { return std::get_if<double>(&value_); }
  const int64_t* asInt() const& { return std::get_if<int64_t>(&value_); }
  const std::string* asString() const& { return std::get_if<std::string>(&value_); }
  const core::Tristate* asTristate() const& { return std::get_if<core::Tristate>(&value_); }
  const EnumValue* asEnumValue() const& { return std::get_if<EnumValue>(&value_); }
  const core::Slice<Any>* asSlice() const& { return std::get_if<core::Slice<Any>>(&value_); }
  const core::Slice<std::string>* asStringSlice() const& { return std::get_if<core::Slice<std::string>>(&value_); }
  // Go value.(*OrderedMap[string, any]). A nil map pointer in an interface still has the map type, as in Go.
  const AnyMapPtr* asMap() const& { return std::get_if<AnyMapPtr>(&value_); }
  const StringListMapPtr* asStringListMap() const& { return std::get_if<StringListMapPtr>(&value_); }

  // The pointers above point into this Any; asking a temporary for one would leave it dangling.
  void asBool() const&& = delete;
  void asFloat64() const&& = delete;
  void asInt() const&& = delete;
  void asString() const&& = delete;
  void asTristate() const&& = delete;
  void asEnumValue() const&& = delete;
  void asSlice() const&& = delete;
  void asStringSlice() const&& = delete;
  void asMap() const&& = delete;
  void asStringListMap() const&& = delete;

  template <class E>
  std::optional<E> asEnum() const {
    const EnumValue* v = asEnumValue();
    if (v == nullptr || v->type != enumTypeOf<E>()) {
      return std::nullopt;
    }
    return static_cast<E>(v->value);
  }

  // Go reflect.TypeOf(value).Kind() == reflect.Slice.
  bool isSliceKind() const { return kind() == Kind::Slice || kind() == Kind::StringSlice; }

  // Go interface equality. Comparing two slices panics in Go, so it aborts here.
  friend bool operator==(const Any& a, const Any& b);

 private:
  std::variant<std::monostate, bool, double, int64_t, std::string, core::Tristate, EnumValue, core::Slice<Any>,
               core::Slice<std::string>, AnyMapPtr, StringListMapPtr, EmptyStruct>
      value_;
};

// Go json/v2 marshaling of the value: nil slices are [], a nil map pointer is null, Tristate uses its MarshalJSON
// and the option enums are numbers.
void marshalAny(gostd::json::Encoder& encoder, const Any& value);

}  // namespace tspp::tsoptions
