// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Small, bounded JSON value, parser and writer for the control protocol.
// Control thread only (allocates). No exceptions are thrown for bad input:
// parse() reports the first error and its byte offset.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ciayn::control::json {

struct Limits {
    std::size_t max_depth{16};
    std::size_t max_members{256};       // per object / array
    std::size_t max_string_bytes{8192};
    std::size_t max_total_values{4096};
};

class Value {
public:
    enum class Type { null, boolean, number, string, array, object };

    using Array = std::vector<Value>;
    using Member = std::pair<std::string, Value>;
    using Object = std::vector<Member>;

    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool b) : type_(Type::boolean), bool_(b) {}
    Value(double d) : type_(Type::number), number_(d) {}
    Value(int i) : type_(Type::number), number_(i) {}
    Value(std::int64_t i) : type_(Type::number), number_(static_cast<double>(i)) {}
    Value(std::uint64_t i) : type_(Type::number), number_(static_cast<double>(i)) {}
    Value(unsigned i) : type_(Type::number), number_(i) {}
    Value(const char* s) : type_(Type::string), string_(s) {}
    Value(std::string s) : type_(Type::string), string_(std::move(s)) {}
    Value(std::string_view s) : type_(Type::string), string_(s) {}

    static Value array() { Value v; v.type_ = Type::array; return v; }
    static Value object() { Value v; v.type_ = Type::object; return v; }

    [[nodiscard]] Type type() const noexcept { return type_; }
    [[nodiscard]] bool is_null() const noexcept { return type_ == Type::null; }
    [[nodiscard]] bool is_bool() const noexcept { return type_ == Type::boolean; }
    [[nodiscard]] bool is_number() const noexcept { return type_ == Type::number; }
    [[nodiscard]] bool is_string() const noexcept { return type_ == Type::string; }
    [[nodiscard]] bool is_array() const noexcept { return type_ == Type::array; }
    [[nodiscard]] bool is_object() const noexcept { return type_ == Type::object; }

    [[nodiscard]] bool as_bool() const noexcept { return bool_; }
    [[nodiscard]] double as_number() const noexcept { return number_; }
    [[nodiscard]] const std::string& as_string() const noexcept { return string_; }
    [[nodiscard]] const Array& items() const noexcept { return array_; }
    [[nodiscard]] const Object& members() const noexcept { return object_; }

    // Object lookup (first match); nullptr if absent or not an object.
    [[nodiscard]] const Value* find(std::string_view key) const noexcept;

    // Builders.
    Value& push(Value v);                              // array
    Value& set(std::string key, Value v);              // object (replaces)

    [[nodiscard]] std::string dump() const;
    void dump_to(std::string& out) const;

private:
    Type type_{Type::null};
    bool bool_{false};
    double number_{0.0};
    std::string string_;
    Array array_;
    Object object_;
};

struct ParseError {
    std::string message;
    std::size_t offset{0};
};

// Parses exactly one JSON value (surrounding whitespace allowed).
// Rejects: invalid UTF-8, unpaired surrogates, control characters in
// strings, duplicate object keys, NaN/Infinity, numbers out of double range,
// trailing data, and anything over the limits.
[[nodiscard]]
bool parse(std::string_view text, Value& out, ParseError& error, const Limits& limits = {});

// Appends `s` as a JSON string literal (escaping as needed).
void write_string(std::string& out, std::string_view s);

// Appends a number; finite values use the shortest round-trip form,
// non-finite values are written as null.
void write_number(std::string& out, double d);

// True if `s` is valid UTF-8 (no overlongs, no surrogates, <= U+10FFFF).
[[nodiscard]]
bool valid_utf8(std::string_view s) noexcept;

} // namespace ciayn::control::json
