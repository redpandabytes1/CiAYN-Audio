// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/presets/preset_file.hpp>

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/param_json.hpp>
#include <ciayn/control/safe_file.hpp>
#include <ciayn/dsp/effect_chain.hpp>

#include <array>
#include <cmath>
#include <ctime>

#ifndef CIAYN_ENGINE_VERSION
#define CIAYN_ENGINE_VERSION "unknown"
#endif

namespace ciayn::presets {

namespace json = control::json;

const char* to_string(Status s) noexcept
{
    switch (s) {
    case Status::ok:           return "ok";
    case Status::upgraded:     return "upgraded";
    case Status::invalid:      return "invalid";
    case Status::incompatible: return "incompatible";
    }
    return "unknown";
}

std::span<const AddedParameter> added_parameters() noexcept
{
    // A parameter introduced after schema 1 is listed here as
    // {"effect.name", N}: a file of an older schema gets its default (chosen
    // so the older preset sounds exactly as before) and loads as "upgraded".
    static constexpr std::array<AddedParameter, 11> added{{
        {"equalizer.enabled", 2},
        {"clarity.enabled", 2},
        {"surround.enabled", 2},
        {"reverb.enabled", 2},
        {"limiter.enabled", 2},
        {"limiter.output_gain_db", 2},
        {"limiter.output_pan", 2},
        {"surround.delay_ms", 2},
        {"surround.reverse", 2},
        {"surround.mix", 2},
        {"surround.lp_cutoff_hz", 2},
    }};
    return added;
}

namespace {

ParseResult invalid(std::string why)
{
    return ParseResult{Status::invalid, std::move(why)};
}

const json::Value* member(const json::Value& o, const char* key, json::Value::Type type)
{
    const json::Value* v = o.find(key);
    return v != nullptr && v->type() == type ? v : nullptr;
}

bool is_timestamp(const std::string& s)
{
    // YYYY-MM-DDTHH:MM:SSZ
    if (s.size() != 20 || s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':'
        || s[19] != 'Z')
        return false;
    for (std::size_t i : {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18})
        if (s[i] < '0' || s[i] > '9')
            return false;
    return true;
}

bool whole_number(double v) noexcept
{
    return std::isfinite(v) && v >= 0.0 && v == std::floor(v) && v < 9007199254740992.0;
}

std::size_t code_points(std::string_view s) noexcept
{
    std::size_t n = 0;
    for (unsigned char c : s)
        n += (c & 0xC0U) != 0x80U;
    return n;
}

} // namespace

std::string trim(std::string_view s)
{
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    std::size_t a = 0;
    std::size_t b = s.size();
    while (a < b && space(s[a]))
        ++a;
    while (b > a && space(s[b - 1]))
        --b;
    return std::string(s.substr(a, b - a));
}

bool same_name(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char x = a[i];
        char y = b[i];
        if (x >= 'A' && x <= 'Z')
            x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z')
            y = static_cast<char>(y - 'A' + 'a');
        if (x != y)
            return false;
    }
    return true;
}

std::string validate_name(std::string_view name)
{
    if (name.empty())
        return "the name is empty";
    if (trim(name) != name)
        return "the name has leading or trailing spaces";
    if (!json::valid_utf8(name))
        return "the name is not valid UTF-8";
    if (code_points(name) > max_name_chars)
        return "the name is longer than " + std::to_string(max_name_chars) + " characters";
    for (unsigned char c : name)
        if (c < 0x20U || c == 0x7FU)
            return "the name contains control characters";
    for (const char* reserved : {"neutral", "demo", "unsaved"})
        if (same_name(name, reserved))
            return "'" + std::string(name) + "' is reserved";
    return {};
}

bool valid_id(std::string_view id) noexcept
{
    if (id.size() != 32)
        return false;
    for (char c : id)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    return true;
}

std::string new_id()
{
    return control::random_hex(16);
}

std::string now_utc()
{
    const std::time_t t = std::time(nullptr);
    std::tm tm {};
    ::gmtime_r(&t, &tm);
    std::array<char, 32> buf {};
    const std::size_t n = std::strftime(buf.data(), buf.size(), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf.data(), n);
}

std::vector<std::string> rate_warnings(const control::ChainConfig& c)
{
    std::vector<std::string> out;
    for (std::uint32_t rate : {44100U, 48000U, 96000U})
        if (std::string why = control::check_config(c, rate); !why.empty())
            out.push_back("not valid at " + std::to_string(rate) + " Hz: " + why);
    return out;
}

bool is_factory(std::string_view name) noexcept
{
    return name == "neutral" || name == "demo";
}

std::optional<control::ChainConfig> factory_config(std::string_view name)
{
    backend::Preset p {};
    const std::string s(name);
    if (!is_factory(name) || !backend::parse_preset(s.c_str(), p))
        return std::nullopt;
    dsp::EffectChain scratch;
    if (!backend::apply_preset(scratch, p))
        return std::nullopt;
    return control::ChainConfig::from(scratch);
}

ParseResult parse_preset(std::string_view text, std::string_view expected_id, Preset& out,
                         std::span<const AddedParameter> added)
{
    out = Preset {};
    if (text.size() > max_file_bytes)
        return invalid("larger than " + std::to_string(max_file_bytes) + " bytes");
    json::Value doc;
    json::ParseError perr;
    if (!json::parse(text, doc, perr))
        return invalid("not valid JSON (" + perr.message + " at byte " + std::to_string(perr.offset) + ")");
    if (!doc.is_object())
        return invalid("not a JSON object");
    const json::Value* fmt = member(doc, "format", json::Value::Type::string);
    if (fmt == nullptr || fmt->as_string() != format_name)
        return invalid("not a CiAYN preset (format must be \"ciayn-preset\")");
    const json::Value* ver = member(doc, "schema_version", json::Value::Type::number);
    if (ver == nullptr || !whole_number(ver->as_number()) || ver->as_number() < 1)
        return invalid("schema_version must be a positive integer");
    const int file_schema = static_cast<int>(ver->as_number());
    if (file_schema > schema_version)
        return ParseResult{Status::incompatible,
                           "written by a newer CiAYN (schema " + std::to_string(file_schema) + ", this version reads "
                               + std::to_string(schema_version) + ")"};

    const json::Value* id = member(doc, "id", json::Value::Type::string);
    if (id == nullptr || !valid_id(id->as_string()))
        return invalid("id must be 32 lowercase hexadecimal characters");
    if (!expected_id.empty() && id->as_string() != expected_id)
        return invalid("id " + id->as_string() + " does not match the file name");
    out.id = id->as_string();

    const json::Value* name = member(doc, "name", json::Value::Type::string);
    if (name == nullptr)
        return invalid("name is missing");
    if (std::string why = validate_name(name->as_string()); !why.empty())
        return invalid(why);
    out.name = name->as_string();

    if (const json::Value* d = doc.find("description"); d != nullptr && !d->is_null()) {
        if (!d->is_string() || !json::valid_utf8(d->as_string()))
            return invalid("description must be a string");
        if (d->as_string().size() > max_description_bytes)
            return invalid("description is longer than " + std::to_string(max_description_bytes) + " bytes");
        out.description = d->as_string();
    }
    for (const char* key : {"created", "modified"}) {
        const json::Value* t = member(doc, key, json::Value::Type::string);
        if (t == nullptr || !is_timestamp(t->as_string()))
            return invalid(std::string(key) + " must be a UTC time (YYYY-MM-DDTHH:MM:SSZ)");
        (std::string_view(key) == "created" ? out.created : out.modified) = t->as_string();
    }
    const json::Value* rev = member(doc, "revision", json::Value::Type::number);
    if (rev == nullptr || !whole_number(rev->as_number()) || rev->as_number() < 1)
        return invalid("revision must be a positive integer");
    out.revision = static_cast<std::uint64_t>(rev->as_number());

    if (const json::Value* s = doc.find("source"); s != nullptr && !s->is_null()) {
        const json::Value* kind = s->is_object() ? member(*s, "kind", json::Value::Type::string) : nullptr;
        if (kind == nullptr)
            return invalid("source must be null or {\"kind\": ...}");
        out.source.kind = kind->as_string();
        if (out.source.kind == "factory") {
            const json::Value* p = member(*s, "preset", json::Value::Type::string);
            if (p == nullptr)
                return invalid("source.preset is missing");
            out.source.preset = p->as_string();
        } else if (out.source.kind == "custom") {
            const json::Value* sid = member(*s, "id", json::Value::Type::string);
            const json::Value* sname = member(*s, "name", json::Value::Type::string);
            if (sid == nullptr || !valid_id(sid->as_string()))
                return invalid("source.id must be a preset id");
            out.source.id = sid->as_string();
            out.source.name = sname != nullptr ? sname->as_string() : std::string{};
        } else {
            return invalid("source.kind must be \"factory\" or \"custom\"");
        }
    }
    if (const json::Value* cw = doc.find("created_with"); cw != nullptr && cw->is_object())
        if (const json::Value* r = member(*cw, "sample_rate", json::Value::Type::number);
            r != nullptr && whole_number(r->as_number()) && r->as_number() <= 1e6)
            out.created_rate = static_cast<std::uint32_t>(r->as_number());

    const json::Value* params = member(doc, "parameters", json::Value::Type::object);
    if (params == nullptr)
        return invalid("parameters must be an object");
    // Unknown parameters: incompatible (a newer CiAYN wrote them), never dropped.
    {
        std::vector<std::string> unknown;
        for (const auto& [k, v] : params->members()) {
            static_cast<void>(v);
            if (!control::find_parameter(k))
                unknown.push_back(k);
        }
        if (!unknown.empty()) {
            std::string list;
            for (std::size_t i = 0; i < unknown.size(); ++i)
                list += (i ? ", " : "") + unknown[i];
            return ParseResult{Status::incompatible,
                               "contains parameters unknown to this version: " + list};
        }
    }
    // Parameters added after the file's schema get their defaults.
    json::Value filled = *params;
    for (const AddedParameter& a : added) {
        const auto pid = control::find_parameter(a.id);
        if (pid && file_schema < a.since_schema && filled.find(a.id) == nullptr) {
            filled.set(a.id, control::value_json(*pid, control::default_value(*pid)));
            out.upgraded = true;
        }
    }
    control::ChainConfig cfg;
    if (auto e = control::parse_parameter_set(filled, true, cfg))
        return invalid(e->message);
    if (std::string why = control::check_config(cfg, 0); !why.empty())
        return invalid(why);
    out.config = cfg;
    out.warnings = rate_warnings(cfg);
    out.raw = std::move(doc);
    return ParseResult{out.upgraded ? Status::upgraded : Status::ok, {}};
}

std::string serialize(const Preset& p)
{
    json::Value doc = p.raw.is_object() ? p.raw : json::Value::object();
    doc.set("format", format_name);
    doc.set("schema_version", schema_version);
    doc.set("id", p.id);
    doc.set("name", p.name);
    doc.set("description", p.description);
    doc.set("created", p.created);
    doc.set("modified", p.modified);
    doc.set("revision", static_cast<std::uint64_t>(p.revision));
    if (p.source.kind == "factory") {
        json::Value s = json::Value::object();
        s.set("kind", "factory");
        s.set("preset", p.source.preset);
        doc.set("source", std::move(s));
    } else if (p.source.kind == "custom") {
        json::Value s = json::Value::object();
        s.set("kind", "custom");
        s.set("id", p.source.id);
        s.set("name", p.source.name);
        doc.set("source", std::move(s));
    } else {
        doc.set("source", nullptr);
    }
    json::Value cw = json::Value::object();
    if (const json::Value* old = doc.find("created_with"); old != nullptr && old->is_object())
        cw = *old;
    cw.set("app", "ciayn-audio");
    cw.set("version", CIAYN_ENGINE_VERSION);
    if (p.created_rate != 0)
        cw.set("sample_rate", static_cast<unsigned>(p.created_rate));
    doc.set("created_with", std::move(cw));
    doc.set("parameters", control::config_json(p.config));
    std::string out = doc.dump();
    out += '\n';
    return out;
}

std::optional<Selection> parse_selection(std::string_view text)
{
    if (is_factory(text))
        return Selection{"factory", std::string(text)};
    constexpr std::string_view prefix = "custom:";
    if (text.substr(0, prefix.size()) == prefix && valid_id(text.substr(prefix.size())))
        return Selection{"custom", std::string(text.substr(prefix.size()))};
    return std::nullopt;
}

std::string serialize_startup(const Selection& s)
{
    json::Value doc = json::Value::object();
    doc.set("format", startup_format_name);
    doc.set("schema_version", 1);
    doc.set("preset", s.text());
    doc.set("modified", now_utc());
    std::string out = doc.dump();
    out += '\n';
    return out;
}

std::string parse_startup(std::string_view text, Selection& out)
{
    json::Value doc;
    json::ParseError perr;
    if (!json::parse(text, doc, perr) || !doc.is_object())
        return "startup.json is not a valid JSON object";
    const json::Value* fmt = member(doc, "format", json::Value::Type::string);
    if (fmt == nullptr || fmt->as_string() != startup_format_name)
        return "startup.json: format must be \"ciayn-startup\"";
    const json::Value* ver = member(doc, "schema_version", json::Value::Type::number);
    if (ver == nullptr || ver->as_number() != 1)
        return "startup.json: unsupported schema_version";
    const json::Value* p = member(doc, "preset", json::Value::Type::string);
    if (p == nullptr)
        return "startup.json: preset is missing";
    const auto sel = parse_selection(p->as_string());
    if (!sel)
        return "startup.json: invalid preset selection '" + p->as_string() + "'";
    out = *sel;
    return {};
}

} // namespace ciayn::presets
