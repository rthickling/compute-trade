/// @file
/// @brief Small RAII adapter for configuration and diagnostic JSON.

#pragma once

#include <json-c/json.h>
#include <concepts>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace compute_trade {

/// @brief Reference-counted json-c value with strict typed access.
/// @details Copies share the underlying object. Mutating an object or array is
/// visible through its other owners. A null pointer represents JSON null.
class Json {
  json_object *value_{};

  /// @brief Adopts an existing json-c reference.
  explicit Json(json_object *value) : value_(value) {}

  /// @brief Rejects values that have a different JSON type from the accessor's contract.
  void expect(json_type type) const {
    if (!json_object_is_type(value_, type))
      throw std::invalid_argument("unexpected JSON value type");
  }

public:
  /// @brief Constructs a JSON null value.
  Json() = default;
  /// @brief Wraps a JSON Boolean.
  Json(bool value) : value_(json_object_new_boolean(value)) {}
  /// @brief Creates a signed JSON integer without a floating-point conversion.
  template <std::signed_integral T>
  Json(T value) : value_(json_object_new_int64(value)) {}
  /// @brief Creates an unsigned JSON integer without a floating-point conversion.
  template <std::unsigned_integral T>
  Json(T value) : value_(json_object_new_uint64(value)) {}
  /// @brief Copies a string including its explicit byte length.
  Json(std::string_view value)
      : value_(json_object_new_string_len(value.data(), static_cast<int>(value.size()))) {}
  /// @brief Copies a standard string into a JSON string.
  Json(const std::string &value) : Json(std::string_view(value)) {}
  /// @brief Copies a NUL-terminated string into a JSON string.
  Json(const char *value) : Json(std::string_view(value)) {}
  /// @brief Acquires another reference to the same value.
  Json(const Json &other) : value_(json_object_get(other.value_)) {}
  /// @brief Transfers the owned reference, leaving the source null.
  Json(Json &&other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
  /// @brief Releases this value's reference.
  ~Json() { json_object_put(value_); }

  /// @brief Replaces the owned reference, using copy or move construction of the argument.
  Json &operator=(Json other) noexcept {
    std::swap(value_, other.value_);
    return *this;
  }

  /// @return An empty JSON object.
  static Json object() { return Json(json_object_new_object()); }
  /// @return An empty JSON array.
  static Json array() { return Json(json_object_new_array()); }

  /// @brief Parses an entire JSON value in strict mode with UTF-8 validation.
  static Json parse(std::string_view input) {
    if (input.size() >= static_cast<std::size_t>(std::numeric_limits<int>::max()))
      throw std::invalid_argument("JSON is too large");
    auto *parser = json_tokener_new();
    if (!parser)
      throw std::bad_alloc();
    json_tokener_set_flags(parser, JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    const std::string text(input);
    Json parsed(json_tokener_parse_ex(parser, text.c_str(), static_cast<int>(text.size() + 1)));
    const auto error = json_tokener_get_error(parser);
    json_tokener_free(parser);
    if (error != json_tokener_success)
      throw std::invalid_argument(json_tokener_error_desc(error));
    return parsed;
  }

  /// @return Whether the represented value is null.
  bool is_null() const { return !value_; }

  /// @brief Tests whether an object contains the key, including explicit null members.
  bool has(const char *name) const {
    expect(json_type_object);
    return json_object_object_get_ex(value_, name, nullptr);
  }

  /// @return A retained object member, or null for an absent key.
  Json get(const char *name) const {
    expect(json_type_object);
    return Json(json_object_get(json_object_object_get(value_, name)));
  }

  /// @return A retained array element at a checked index.
  Json at(std::size_t index) const {
    expect(json_type_array);
    if (index >= size())
      throw std::out_of_range("JSON array index");
    return Json(json_object_get(json_object_array_get_idx(value_, index)));
  }

  /// @return The number of elements in an array.
  std::size_t size() const {
    expect(json_type_array);
    return json_object_array_length(value_);
  }

  /// @return A nonnegative JSON integer. Other numeric types and negatives are rejected.
  std::uint64_t number() const {
    expect(json_type_int);
    if (json_object_get_int64(value_) < 0)
      throw std::invalid_argument("expected an unsigned JSON integer");
    return json_object_get_uint64(value_);
  }

  /// @return The value of a JSON Boolean.
  bool boolean() const {
    expect(json_type_boolean);
    return json_object_get_boolean(value_);
  }

  /// @return A borrowed view valid while the underlying JSON string remains alive.
  std::string_view string() const {
    expect(json_type_string);
    return {json_object_get_string(value_), static_cast<std::size_t>(json_object_get_string_len(value_))};
  }

  /// @brief Replaces an object member, transferring its reference to the object.
  /// @return This object for chained writes.
  Json &set(const char *name, Json member) {
    expect(json_type_object);
    if (json_object_object_add(value_, name, member.value_) != 0)
      throw std::bad_alloc();
    member.value_ = nullptr;
    return *this;
  }

  /// @brief Appends a member, transferring its reference to the array.
  void push(Json member) {
    expect(json_type_array);
    if (json_object_array_add(value_, member.value_) != 0)
      throw std::bad_alloc();
    member.value_ = nullptr;
  }

  /// @brief Tests an object for exact JSON equality at each named field in the filter.
  bool includes(const Json &fields) const {
    fields.expect(json_type_object);
    json_object_object_foreach(fields.value_, name, member) {
      json_object *actual{};
      if (!json_object_object_get_ex(value_, name, &actual) ||
          !json_object_equal(actual, member))
        return false;
    }
    return true;
  }

  /// @return An owned, compact JSON representation.
  std::string dump() const {
    return value_ ? json_object_to_json_string_ext(value_, JSON_C_TO_STRING_PLAIN) : "null";
  }
};

} // namespace compute_trade
