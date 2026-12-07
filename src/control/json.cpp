// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/control/json.hpp>

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace ciayn::control::json {

const Value* Value::find(std::string_view key) const noexcept
{
    if (type_ != Type::object)
        return nullptr;
    for (const auto& m : object_)
        if (m.first == key)
            return &m.second;
    return nullptr;
}

Value& Value::push(Value v)
{
    type_ = Type::array;
    array_.push_back(std::move(v));
    return array_.back();
}

Value& Value::set(std::string key, Value v)
{
    type_ = Type::object;
    for (auto& m : object_) {
        if (m.first == key) {
            m.second = std::move(v);
            return m.second;
        }
    }
    object_.emplace_back(std::move(key), std::move(v));
    return object_.back().second;
}

void write_string(std::string& out, std::string_view s)
{
    static constexpr char hex[] = "0123456789abcdef";
    out.push_back('"');
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        default:
            if (u < 0x20 || u == 0x7F) {
                out += "\\u00";
                out.push_back(hex[u >> 4]);
                out.push_back(hex[u & 0xF]);
            } else {
                out.push_back(c);
            }
        }
    }
    out.push_back('"');
}

void write_number(std::string& out, double d)
{
    if (!std::isfinite(d)) {
        out += "null";
        return;
    }
    if (d == 0.0) {   // also normalises -0
        out.push_back('0');
        return;
    }
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof(buf), d);
    out.append(buf, r.ptr);
}

void Value::dump_to(std::string& out) const
{
    switch (type_) {
    case Type::null:    out += "null"; break;
    case Type::boolean: out += bool_ ? "true" : "false"; break;
    case Type::number:  write_number(out, number_); break;
    case Type::string:  write_string(out, string_); break;
    case Type::array:
        out.push_back('[');
        for (std::size_t i = 0; i < array_.size(); ++i) {
            if (i != 0)
                out.push_back(',');
            array_[i].dump_to(out);
        }
        out.push_back(']');
        break;
    case Type::object:
        out.push_back('{');
        for (std::size_t i = 0; i < object_.size(); ++i) {
            if (i != 0)
                out.push_back(',');
            write_string(out, object_[i].first);
            out.push_back(':');
            object_[i].second.dump_to(out);
        }
        out.push_back('}');
        break;
    }
}

std::string Value::dump() const
{
    std::string out;
    dump_to(out);
    return out;
}

bool valid_utf8(std::string_view s) noexcept
{
    std::size_t i = 0;
    const std::size_t n = s.size();
    while (i < n) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        std::size_t len = 0;
        std::uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else return false;
        if (i + len > n)
            return false;
        for (std::size_t k = 1; k < len; ++k) {
            const auto cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80)
                return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000))
            return false;   // overlong
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
        i += len;
    }
    return true;
}

namespace {

class Parser {
public:
    Parser(std::string_view text, const Limits& limits) : s_(text), limits_(limits) {}

    bool run(Value& out, ParseError& error)
    {
        if (!valid_utf8(s_))
            return fail("invalid UTF-8", 0, error);
        skip_ws();
        if (!parse_value(out, 0))
            return fail(msg_, pos_, error);
        skip_ws();
        if (pos_ != s_.size())
            return fail("trailing data", pos_, error);
        return true;
    }

private:
    static bool fail(const char* m, std::size_t at, ParseError& e)
    {
        e.message = m;
        e.offset = at;
        return false;
    }

    bool err(const char* m)
    {
        msg_ = m;
        return false;
    }

    void skip_ws() noexcept
    {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
                ++pos_;
            else
                break;
        }
    }

    bool literal(const char* word)
    {
        const std::size_t len = std::strlen(word);
        if (s_.substr(pos_, len) != word)
            return err("invalid literal");
        pos_ += len;
        return true;
    }

    bool parse_value(Value& out, std::size_t depth)
    {
        if (++values_ > limits_.max_total_values)
            return err("too many values");
        if (pos_ >= s_.size())
            return err("unexpected end of input");
        const char c = s_[pos_];
        switch (c) {
        case 'n': if (!literal("null")) return false; out = Value(nullptr); return true;
        case 't': if (!literal("true")) return false; out = Value(true); return true;
        case 'f': if (!literal("false")) return false; out = Value(false); return true;
        case '"': {
            std::string str;
            if (!parse_string(str))
                return false;
            out = Value(std::move(str));
            return true;
        }
        case '[': return parse_array(out, depth + 1);
        case '{': return parse_object(out, depth + 1);
        default:
            if (c == '-' || (c >= '0' && c <= '9'))
                return parse_number(out);
            return err("unexpected character");
        }
    }

    bool parse_number(Value& out)
    {
        const std::size_t start = pos_;
        if (s_[pos_] == '-')
            ++pos_;
        if (pos_ >= s_.size())
            return err("invalid number");
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9')
                ++pos_;
        } else {
            return err("invalid number");
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            const std::size_t digits = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9')
                ++pos_;
            if (pos_ == digits)
                return err("invalid number");
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-'))
                ++pos_;
            const std::size_t digits = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9')
                ++pos_;
            if (pos_ == digits)
                return err("invalid number");
        }
        if (pos_ - start > 64)
            return err("number too long");
        double d = 0.0;
        const auto r = std::from_chars(s_.data() + start, s_.data() + pos_, d);
        if (r.ec != std::errc{} || r.ptr != s_.data() + pos_ || !std::isfinite(d))
            return err("number out of range");
        out = Value(d);
        return true;
    }

    bool hex4(std::uint32_t& v)
    {
        if (pos_ + 4 > s_.size())
            return err("invalid escape");
        v = 0;
        for (int k = 0; k < 4; ++k) {
            const char h = s_[pos_++];
            v <<= 4;
            if (h >= '0' && h <= '9') v |= static_cast<std::uint32_t>(h - '0');
            else if (h >= 'a' && h <= 'f') v |= static_cast<std::uint32_t>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') v |= static_cast<std::uint32_t>(h - 'A' + 10);
            else return err("invalid escape");
        }
        return true;
    }

    static void put_utf8(std::string& out, std::uint32_t cp)
    {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_string(std::string& out)
    {
        ++pos_;   // opening quote
        while (true) {
            if (pos_ >= s_.size())
                return err("unterminated string");
            if (out.size() > limits_.max_string_bytes)
                return err("string too long");
            const char c = s_[pos_];
            const auto u = static_cast<unsigned char>(c);
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (u < 0x20)
                return err("control character in string");
            if (c != '\\') {
                out.push_back(c);
                ++pos_;
                continue;
            }
            ++pos_;
            if (pos_ >= s_.size())
                return err("invalid escape");
            const char e = s_[pos_++];
            switch (e) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                std::uint32_t cp = 0;
                if (!hex4(cp))
                    return false;
                if (cp >= 0xDC00 && cp <= 0xDFFF)
                    return err("unpaired surrogate");
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u')
                        return err("unpaired surrogate");
                    pos_ += 2;
                    std::uint32_t lo = 0;
                    if (!hex4(lo))
                        return false;
                    if (lo < 0xDC00 || lo > 0xDFFF)
                        return err("unpaired surrogate");
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                if (cp == 0)
                    return err("NUL character in string");
                put_utf8(out, cp);
                break;
            }
            default:
                return err("invalid escape");
            }
        }
    }

    bool parse_array(Value& out, std::size_t depth)
    {
        if (depth > limits_.max_depth)
            return err("nesting too deep");
        ++pos_;
        out = Value::array();
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        std::size_t count = 0;
        while (true) {
            if (++count > limits_.max_members)
                return err("too many array elements");
            skip_ws();
            Value item;
            if (!parse_value(item, depth))
                return false;
            out.push(std::move(item));
            skip_ws();
            if (pos_ >= s_.size())
                return err("unterminated array");
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return err("expected ',' or ']'");
        }
    }

    bool parse_object(Value& out, std::size_t depth)
    {
        if (depth > limits_.max_depth)
            return err("nesting too deep");
        ++pos_;
        out = Value::object();
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        std::size_t count = 0;
        while (true) {
            if (++count > limits_.max_members)
                return err("too many object members");
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != '"')
                return err("expected member name");
            std::string key;
            if (!parse_string(key))
                return false;
            if (out.find(key) != nullptr)
                return err("duplicate member name");
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':')
                return err("expected ':'");
            ++pos_;
            skip_ws();
            Value item;
            if (!parse_value(item, depth))
                return false;
            out.set(std::move(key), std::move(item));
            skip_ws();
            if (pos_ >= s_.size())
                return err("unterminated object");
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return err("expected ',' or '}'");
        }
    }

    std::string_view s_;
    const Limits& limits_;
    std::size_t pos_{0};
    std::size_t values_{0};
    const char* msg_{"invalid JSON"};
};

} // namespace

bool parse(std::string_view text, Value& out, ParseError& error, const Limits& limits)
{
    Parser p(text, limits);
    out = Value();
    return p.run(out, error);
}

} // namespace ciayn::control::json
