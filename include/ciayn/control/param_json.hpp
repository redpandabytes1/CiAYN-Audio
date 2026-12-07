// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// JSON form of parameter values and complete parameter sets (M17), shared
// by the protocol (set_parameters, load_config, get_parameters), preset
// files (ciayn_presets) and ciayn-preset-info --values. One parser, one
// set of messages. Control thread / tools only (allocates).

#include <ciayn/control/json.hpp>
#include <ciayn/control/parameters.hpp>

#include <optional>
#include <string>
#include <vector>

namespace ciayn::control {

// A rejected value or set: protocol error code, message, parameters named.
struct ParamError {
    std::string code;       // invalid_value | out_of_range | unknown_parameter | bad_request
    std::string message;
    std::vector<std::string> params;
};

// Parses one value according to the parameter's type (numbers, integers,
// band lists). Type errors only; ranges are check_value()'s job.
[[nodiscard]]
std::optional<ParamError> parse_value(ParamId id, const json::Value& v, ParamValue& out);

// The JSON form of one value (a number, or an array of band objects).
[[nodiscard]]
json::Value value_json(ParamId id, const ParamValue& v);

// Every non-read-only parameter of `c`, in registry order:
// {"equalizer.bands": [...], "equalizer.kaiser_beta": 8, ...}.
[[nodiscard]]
json::Value config_json(const ChainConfig& c);

// Applies a parameter object onto `cfg`: every member must be a known
// parameter (unknown ids are reported together, never ignored), parse and
// pass check_value(). With `complete`, every non-read-only parameter must
// be present (missing ids are reported together). Does NOT run
// check_config(): callers check the whole configuration at their rate.
// On error `cfg` may be partially modified; pass a copy.
[[nodiscard]]
std::optional<ParamError> parse_parameter_set(const json::Value& obj, bool complete, ChainConfig& cfg);

// Parameters whose values differ (exact comparison), in registry order.
[[nodiscard]]
std::vector<ParamId> differing_parameters(const ChainConfig& a, const ChainConfig& b);

[[nodiscard]]
inline bool same_config(const ChainConfig& a, const ChainConfig& b)
{
    return differing_parameters(a, b).empty();
}

} // namespace ciayn::control
