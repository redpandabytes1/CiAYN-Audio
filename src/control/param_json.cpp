// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/control/param_json.hpp>

#include <cmath>

namespace ciayn::control {

std::optional<ParamError> parse_value(ParamId id, const json::Value& v, ParamValue& out)
{
    const ParamInfo& p = info(id);
    const std::vector<std::string> who{p.name};
    if (p.type == ParamType::bands) {
        if (!v.is_array())
            return ParamError{"invalid_value", std::string(p.name) + " must be an array of bands", who};
        if (v.items().size() > dsp::FirEqualizerConfig::max_bands)
            return ParamError{"out_of_range", "at most " + std::to_string(dsp::FirEqualizerConfig::max_bands)
                                  + " bands", who};
        for (const json::Value& b : v.items()) {
            if (!b.is_object())
                return ParamError{"invalid_value", "each band must be an object", who};
            const json::Value* f = b.find("frequency_hz");
            const json::Value* g = b.find("gain_db");
            const json::Value* w = b.find("bandwidth_octaves");
            if (b.members().size() != 3 || f == nullptr || g == nullptr || w == nullptr
                || !f->is_number() || !g->is_number() || !w->is_number())
                return ParamError{"invalid_value",
                                  "a band is {frequency_hz, gain_db, bandwidth_octaves} (numbers)", who};
            out.bands.push_back({f->as_number(), g->as_number(), w->as_number()});
        }
        return std::nullopt;
    }
    if (p.type == ParamType::boolean) {
        if (!v.is_bool())
            return ParamError{"invalid_value", std::string(p.name) + " must be true or false", who};
        out.number = v.as_bool() ? 1.0 : 0.0;
        return std::nullopt;
    }
    if (!v.is_number())
        return ParamError{"invalid_value", std::string(p.name) + " must be a number", who};
    out.number = v.as_number();
    if (p.type == ParamType::integer && out.number != std::floor(out.number))
        return ParamError{"invalid_value", std::string(p.name) + " must be an integer", who};
    return std::nullopt;
}

json::Value value_json(ParamId id, const ParamValue& v)
{
    if (info(id).type == ParamType::boolean)
        return v.number != 0.0;
    if (info(id).type != ParamType::bands)
        return v.number;
    json::Value a = json::Value::array();
    for (const auto& b : v.bands) {
        json::Value o = json::Value::object();
        o.set("frequency_hz", b.frequency_hz);
        o.set("gain_db", b.gain_db);
        o.set("bandwidth_octaves", b.bandwidth_octaves);
        a.push(std::move(o));
    }
    return a;
}

json::Value config_json(const ChainConfig& c)
{
    json::Value o = json::Value::object();
    for (const ParamInfo& p : parameter_table()) {
        if (p.cls == ParamClass::read_only)
            continue;
        o.set(p.name, value_json(p.id, get_value(c, p.id)));
    }
    return o;
}

std::optional<ParamError> parse_parameter_set(const json::Value& obj, bool complete, ChainConfig& cfg)
{
    if (!obj.is_object())
        return ParamError{"bad_request", "parameters must be an object of parameter id -> value", {}};
    std::vector<std::string> unknown;
    for (const auto& [name, v] : obj.members()) {
        static_cast<void>(v);
        if (!find_parameter(name))
            unknown.push_back(name);
    }
    if (!unknown.empty()) {
        std::string msg = unknown.size() == 1 ? "unknown parameter: " : "unknown parameters: ";
        for (std::size_t i = 0; i < unknown.size(); ++i)
            msg += (i ? ", " : "") + unknown[i];
        return ParamError{"unknown_parameter", msg, unknown};
    }
    if (complete) {
        std::vector<std::string> missing;
        for (const ParamInfo& p : parameter_table())
            if (p.cls != ParamClass::read_only && obj.find(p.name) == nullptr)
                missing.emplace_back(p.name);
        if (!missing.empty()) {
            std::string msg = "incomplete configuration; missing: ";
            for (std::size_t i = 0; i < missing.size(); ++i)
                msg += (i ? ", " : "") + missing[i];
            return ParamError{"invalid_value", msg, missing};
        }
    }
    for (const auto& [name, v] : obj.members()) {
        const ParamId id = *find_parameter(name);
        if (info(id).cls == ParamClass::read_only)
            return ParamError{"invalid_value", name + " is read-only", {name}};
        ParamValue pv;
        if (auto e = parse_value(id, v, pv))
            return e;
        if (std::string why = check_value(id, pv); !why.empty())
            return ParamError{"out_of_range", why, {name}};
        set_value(cfg, id, pv);
    }
    return std::nullopt;
}

std::vector<ParamId> differing_parameters(const ChainConfig& a, const ChainConfig& b)
{
    std::vector<ParamId> out;
    for (const ParamInfo& p : parameter_table())
        if (!(get_value(a, p.id) == get_value(b, p.id)))
            out.push_back(p.id);
    return out;
}

} // namespace ciayn::control
