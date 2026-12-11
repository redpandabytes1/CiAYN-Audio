// SPDX-License-Identifier: GPL-3.0-or-later
// User preset file format (M17): round trips, validation, compatibility.

#include <ciayn/control/param_json.hpp>
#include <ciayn/presets/preset_file.hpp>

#include "test_check.hpp"

#include <cmath>
#include <limits>
#include <string>

namespace {

namespace json = ciayn::control::json;
using ciayn::control::ChainConfig;
using ciayn::control::ParamId;
using ciayn::presets::AddedParameter;
using ciayn::presets::ParseResult;
using ciayn::presets::Preset;
using ciayn::presets::Status;
using ciayn::test::check;

Preset sample()
{
    Preset p;
    p.id = ciayn::presets::new_id();
    p.name = "Late night";
    p.description = "Softer limiter";
    p.created = p.modified = ciayn::presets::now_utc();
    p.revision = 1;
    p.source = {"factory", "demo", "", ""};
    p.created_rate = 48000;
    p.config = *ciayn::presets::factory_config("demo");
    return p;
}

// Edits the serialised document of `p` with `f` and re-parses it.
template <typename F>
ParseResult reparse(const Preset& p, F f, Preset& out, std::string expected_id = {})
{
    json::Value doc;
    json::ParseError e;
    static_cast<void>(json::parse(ciayn::presets::serialize(p), doc, e));
    f(doc);
    return ciayn::presets::parse_preset(doc.dump(), expected_id.empty() ? p.id : expected_id, out);
}

const json::Value& params_of(const json::Value& doc)
{
    return *doc.find("parameters");
}

void set_param(json::Value& doc, const char* key, json::Value v)
{
    json::Value p = params_of(doc);
    p.set(key, std::move(v));
    doc.set("parameters", std::move(p));
}

void round_trips()
{
    Preset p = sample();
    Preset back;
    ParseResult r = ciayn::presets::parse_preset(ciayn::presets::serialize(p), p.id, back);
    check(r.status == Status::ok && ciayn::control::same_config(back.config, p.config) && back.name == p.name
              && back.description == p.description && back.revision == 1 && back.source.kind == "factory"
              && back.source.preset == "demo" && back.created_rate == 48000,
          "round trip: demo configuration, metadata and source");

    // 32 bands with awkward doubles, extreme parameter values: bit-exact.
    p.config.equalizer.bands.clear();
    for (int i = 0; i < 32; ++i)
        p.config.equalizer.bands.push_back({20.0 * std::pow(1.2345678901234567, i), -12.0 + 0.1 * i / 3.0,
                                            0.1 + i * 0.0123456789});
    p.config.equalizer.kaiser_beta = 0.1 + 0.2;   // 0.30000000000000004
    p.config.limiter.ceiling_db = -12.0;
    p.config.reverb.decay_time_seconds = 12.0;
    p.config.clarity.release_ms = 1000.0;
    r = ciayn::presets::parse_preset(ciayn::presets::serialize(p), p.id, back);
    bool exact = r.status == Status::ok && back.config.equalizer.bands.size() == 32;
    for (std::size_t i = 0; exact && i < 32; ++i)
        exact = back.config.equalizer.bands[i].frequency_hz == p.config.equalizer.bands[i].frequency_hz
            && back.config.equalizer.bands[i].gain_db == p.config.equalizer.bands[i].gain_db
            && back.config.equalizer.bands[i].bandwidth_octaves == p.config.equalizer.bands[i].bandwidth_octaves;
    check(exact && ciayn::control::same_config(back.config, p.config),
          "round trip: 32 bands and extreme values, bit-exact");
    p.config.equalizer.bands.clear();
    r = ciayn::presets::parse_preset(ciayn::presets::serialize(p), p.id, back);
    check(r.status == Status::ok && back.config.equalizer.bands.empty(), "round trip: 0 bands");
    check(ciayn::presets::serialize(p).size() < 16 * 1024, "a preset with all parameters is small");
}

void unknown_members_preserved()
{
    const Preset p = sample();
    Preset back;
    ParseResult r = reparse(p, [](json::Value& d) {
        json::Value x = json::Value::object();
        x.set("theme", "blue");
        d.set("x_future", std::move(x));
    }, back);
    check(r.status == Status::ok, "unknown top-level member: accepted");
    back.revision = 2;
    back.config.limiter.ceiling_db = -3.0;
    Preset again;
    r = ciayn::presets::parse_preset(ciayn::presets::serialize(back), back.id, again);
    const json::Value* fut = again.raw.find("x_future");
    check(r.status == Status::ok && fut != nullptr && fut->find("theme") != nullptr
              && fut->find("theme")->as_string() == "blue" && again.config.limiter.ceiling_db == -3.0,
          "unknown top-level member preserved through a rewrite");
}

void compatibility()
{
    const Preset p = sample();
    Preset back;
    ParseResult r = reparse(p, [](json::Value& d) { set_param(d, "equalizer.foo", 1.0); }, back);
    check(r.status == Status::incompatible && r.error.find("equalizer.foo") != std::string::npos,
          "unknown parameter: incompatible, named (never dropped)");
    r = reparse(p, [](json::Value& d) { d.set("schema_version", ciayn::presets::schema_version + 1); }, back);
    check(r.status == Status::incompatible && r.error.find("newer") != std::string::npos,
          "schema_version above the current one (v1.1: 3): incompatible");
    r = reparse(p, [](json::Value& d) {
        json::Value np = json::Value::object();
        for (const auto& [k, v] : params_of(d).members())
            if (k != "limiter.release_ms")
                np.set(k, v);
        d.set("parameters", std::move(np));
    }, back);
    check(r.status == Status::invalid && r.error.find("limiter.release_ms") != std::string::npos,
          "missing parameter in the current schema: invalid, named");

    // A synthetic later parameter: files of the current schema get its
    // default once it is added in the next one.
    static const AddedParameter added[] = {{"limiter.release_ms", ciayn::presets::schema_version + 1}};
    json::Value doc;
    json::ParseError e;
    static_cast<void>(json::parse(ciayn::presets::serialize(p), doc, e));
    json::Value np = json::Value::object();
    for (const auto& [k, v] : params_of(doc).members())
        if (k != "limiter.release_ms")
            np.set(k, v);
    doc.set("parameters", std::move(np));
    r = ciayn::presets::parse_preset(doc.dump(), p.id, back, added);
    check(r.status == Status::upgraded && back.upgraded
              && back.config.limiter.release_ms
                  == ciayn::control::default_value(ParamId::limiter_release).number,
          "added-in table: missing later parameter filled with its default, marked upgraded");
}

void invalid_documents()
{
    const Preset p = sample();
    Preset back;
    const auto status = [&](auto f) { return reparse(p, f, back).status; };
    check(status([](json::Value& d) { d.set("format", "something"); }) == Status::invalid, "wrong format: invalid");
    check(reparse(p, [](json::Value&) {}, back, ciayn::presets::new_id()).status == Status::invalid,
          "id not matching the file name: invalid");
    check(status([](json::Value& d) { d.set("id", "../../etc/passwd"); }) == Status::invalid, "path-like id: invalid");
    check(status([](json::Value& d) { d.set("revision", 0); }) == Status::invalid, "revision 0: invalid");
    check(status([](json::Value& d) { d.set("created", "yesterday"); }) == Status::invalid, "bad timestamp: invalid");
    check(status([](json::Value& d) { set_param(d, "limiter.ceiling_db", 3.0); }) == Status::invalid,
          "out-of-range value: invalid");
    check(status([](json::Value& d) { set_param(d, "equalizer.tap_count", 1024); }) == Status::invalid,
          "even tap count: invalid");
    check(status([](json::Value& d) { set_param(d, "surround.width", "wide"); }) == Status::invalid,
          "wrong type: invalid");
    check(status([](json::Value& d) { d.set("description", std::string(513, 'x')); }) == Status::invalid,
          "description over 512 bytes: invalid");

    check(ciayn::presets::parse_preset("{\"a\":1,\"a\":2}", "", back).status == Status::invalid,
          "duplicate keys: invalid");
    check(ciayn::presets::parse_preset("{\"x\": NaN}", "", back).status == Status::invalid, "NaN: invalid");
    check(ciayn::presets::parse_preset("{\"name\": \"\xff\xfe\"}", "", back).status == Status::invalid,
          "invalid UTF-8: invalid");
    check(ciayn::presets::parse_preset(std::string(64 * 1024 + 1, ' '), "", back).status == Status::invalid,
          "64 KiB + 1 byte: invalid");
    check(ciayn::presets::parse_preset("", "", back).status == Status::invalid, "empty file: invalid");
}

void names()
{
    using ciayn::presets::validate_name;
    check(validate_name("Late night").empty() && validate_name("Ünïcødé ✓").empty(), "valid names accepted");
    check(!validate_name("").empty(), "empty name refused");
    check(validate_name(std::string(64, 'a')).empty() && !validate_name(std::string(65, 'a')).empty(),
          "64 characters accepted, 65 refused");
    check(validate_name(std::string(64, 'a') /*ascii*/).empty()
              && validate_name("ééééééééééééééééééééééééééééééééééééééééééééééééééééééééééééééé").empty(),
          "length counts characters, not bytes");
    check(!validate_name("tab\there").empty() && !validate_name("nl\nx").empty(), "control characters refused");
    check(!validate_name(" padded").empty(), "untrimmed name refused");
    check(!validate_name("Neutral").empty() && !validate_name("DEMO").empty() && !validate_name("unsaved").empty(),
          "reserved names refused (any case)");
    check(ciayn::presets::same_name("Late Night", "late night") && !ciayn::presets::same_name("a", "b"),
          "duplicate detection is case-insensitive");
    check(ciayn::presets::trim("  x y \t") == "x y", "names are trimmed");
}

void rate_warnings()
{
    ChainConfig c = *ciayn::presets::factory_config("neutral");
    c.reverb.damping_frequency_hz = 20000.0;
    const auto w = ciayn::presets::rate_warnings(c);
    check(w.size() == 1 && w[0].find("44100") != std::string::npos,
          "damping 20 kHz: valid at 48/96 kHz, warning at 44.1 kHz");
    check(ciayn::presets::rate_warnings(*ciayn::presets::factory_config("demo")).empty(),
          "demo: no rate warnings");
}

void selections()
{
    using ciayn::presets::parse_selection;
    const std::string id = ciayn::presets::new_id();
    check(parse_selection("neutral") && parse_selection("demo") && parse_selection("custom:" + id)
              && !parse_selection("custom:../x") && !parse_selection("custom:") && !parse_selection("loud"),
          "startup selections: neutral, demo, custom:<id> only");
    ciayn::presets::Selection s;
    check(ciayn::presets::parse_startup(ciayn::presets::serialize_startup(*parse_selection("custom:" + id)), s).empty()
              && s.kind == "custom" && s.name == id,
          "startup.json round trip");
    check(!ciayn::presets::parse_startup("{\"format\":\"ciayn-startup\",\"schema_version\":1,\"preset\":\"x\"}", s)
               .empty(),
          "startup.json with an invalid selection refused");
}

void factory()
{
    check(ciayn::presets::factory_config("neutral") && ciayn::presets::factory_config("demo")
              && !ciayn::presets::factory_config("Demo"),
          "factory configurations: neutral and demo");
    ChainConfig fresh;
    fresh.reverb.wet = 0.0;
    check(ciayn::control::same_config(*ciayn::presets::factory_config("neutral"), fresh),
          "neutral factory configuration = EffectChain defaults");
}

} // namespace

// 1.2: schema 3, reverb.dry up to 2.0 and surround.width up to 5.0.
void v12_ranges()
{
    Preset p = sample();
    p.config.reverb.dry = 2.0;
    p.config.surround.width = 5.0;
    const std::string text = ciayn::presets::serialize(p);
    json::Value doc;
    json::ParseError e;
    static_cast<void>(json::parse(text, doc, e));
    check(doc.find("schema_version")->as_number() == 3 && ciayn::presets::schema_version == 3,
          "1.2 writes preset schema 3");
    Preset back;
    ParseResult r = ciayn::presets::parse_preset(text, p.id, back);
    check(r.status == Status::ok && back.config.reverb.dry == 2.0 && back.config.surround.width == 5.0
              && ciayn::control::same_config(back.config, p.config),
          "dry 2.0 and width 5.0: saved and loaded bit-exact");

    const auto status = [&](auto f) { return reparse(p, f, back).status; };
    check(status([](json::Value& d) { set_param(d, "reverb.dry", std::nextafter(2.0, 3.0)); }) == Status::invalid
              && status([](json::Value& d) { set_param(d, "reverb.dry", 2.01); }) == Status::invalid
              && status([](json::Value& d) { set_param(d, "surround.width", std::nextafter(5.0, 6.0)); }) == Status::invalid
              && status([](json::Value& d) { set_param(d, "surround.width", 5.01); }) == Status::invalid
              && status([](json::Value& d) { set_param(d, "reverb.wet", 1.5); }) == Status::invalid,
          "dry above 2.0, width above 5.0 (next double, +0.01) and wet 1.5 in a file: invalid");

    // A v1.1 (schema 2) file loads as "ok" with every value unchanged.
    Preset v11 = sample();
    v11.config.reverb.dry = 0.8;
    v11.config.reverb.wet = 0.35;
    v11.config.surround.width = 1.7;
    v11.config.surround.mix = 0.6;
    Preset got;
    r = reparse(v11, [](json::Value& d) { d.set("schema_version", 2); }, got);
    check(r.status == Status::ok && ciayn::control::same_config(got.config, v11.config) && got.config.reverb.dry == 0.8
              && got.config.surround.width == 1.7,
          "schema 2 (v1.1) file: status ok, every value unchanged (dry 0.8, width 1.7)");
    r = reparse(v11, [](json::Value& d) {
        d.set("schema_version", 2);
        set_param(d, "reverb.dry", 1.0);
        set_param(d, "surround.width", 2.0);
    }, got);
    check(r.status == Status::ok && got.config.reverb.dry == 1.0 && got.config.surround.width == 2.0,
          "schema 2 file at the old maxima (dry 1.0, width 2.0): ok, unchanged");
}

int main()
{
    round_trips();
    unknown_members_preserved();
    compatibility();
    invalid_documents();
    names();
    rate_warnings();
    selections();
    factory();
    v12_ranges();
    return ciayn::test::finish("preset file");
}
