// SPDX-License-Identifier: GPL-3.0-or-later
// ciayn_render (test only, never installed): renders a stereo f32 file
// through the effect chain, offline. Uses only API that exists unchanged
// in CiAYN 1.0.0, so the same source builds against the v1.0.0 tree and
// this one; tests/tools/v10_render_compare.py compares the outputs bit
// for bit.
//
//   ciayn_render --preset neutral|demo [--values JSON] [--rate HZ]
//                [--block N] IN.f32 OUT.f32
//
// IN / OUT: interleaved stereo float32, native endianness.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/param_json.hpp>
#include <ciayn/control/parameters.hpp>
#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/effect_chain.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

int usage()
{
    std::fprintf(stderr, "usage: ciayn_render --preset neutral|demo [--values JSON] [--rate HZ] [--block N] IN.f32 OUT.f32\n");
    return 2;
}

} // namespace

int main(int argc, char** argv)
{
    using namespace ciayn;
    backend::Preset preset = backend::Preset::neutral;
    std::string values;
    unsigned long rate = 48000;
    unsigned long block = 256;
    std::vector<const char*> files;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--preset") == 0 && i + 1 < argc) {
            if (!backend::parse_preset(argv[++i], preset))
                return usage();
        } else if (std::strcmp(argv[i], "--values") == 0 && i + 1 < argc) {
            values = argv[++i];
        } else if (std::strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
            rate = std::strtoul(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--block") == 0 && i + 1 < argc) {
            block = std::strtoul(argv[++i], nullptr, 10);
        } else {
            files.push_back(argv[i]);
        }
    }
    if (files.size() != 2 || rate < 8000 || block == 0 || block > 8192)
        return usage();

    dsp::EffectChain chain;
    if (!backend::apply_preset(chain, preset)) {
        std::fprintf(stderr, "preset rejected\n");
        return 1;
    }
    if (!values.empty()) {
        control::json::Value obj;
        control::json::ParseError perr;
        if (!control::json::parse(values, obj, perr) || !obj.is_object())
            return usage();
        control::ChainConfig cfg = control::ChainConfig::from(chain);
        if (auto e = control::parse_parameter_set(obj, false, cfg)) {
            std::fprintf(stderr, "invalid --values: %s\n", e->message.c_str());
            return 2;
        }
        if (const std::string why = control::check_config(cfg, static_cast<std::uint32_t>(rate)); !why.empty()) {
            std::fprintf(stderr, "invalid --values: %s\n", why.c_str());
            return 2;
        }
        if (const char* stage = cfg.store(chain); stage != nullptr) {
            std::fprintf(stderr, "rejected by %s\n", stage);
            return 1;
        }
    }
    const auto fs = static_cast<std::uint32_t>(rate);
    const auto n = static_cast<std::uint32_t>(block);
    if (!chain.prepare(fs, n)) {
        std::fprintf(stderr, "prepare failed\n");
        return 1;
    }

    std::ifstream in(files[0], std::ios::binary);
    const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::size_t frames = raw.size() / (2 * sizeof(float));
    std::vector<float> inter(frames * 2);
    std::memcpy(inter.data(), raw.data(), frames * 2 * sizeof(float));
    std::vector<float> l(n), r(n);
    for (std::size_t pos = 0; pos < frames; pos += n) {
        const auto count = static_cast<std::uint32_t>(std::min<std::size_t>(n, frames - pos));
        for (std::uint32_t i = 0; i < count; ++i) {
            l[i] = inter[2 * (pos + i)];
            r[i] = inter[2 * (pos + i) + 1];
        }
        chain.process(dsp::AudioBlock{l.data(), r.data(), count, fs});
        for (std::uint32_t i = 0; i < count; ++i) {
            inter[2 * (pos + i)] = l[i];
            inter[2 * (pos + i) + 1] = r[i];
        }
    }
    std::ofstream out(files[1], std::ios::binary);
    out.write(reinterpret_cast<const char*>(inter.data()), static_cast<std::streamsize>(inter.size() * sizeof(float)));
    std::printf("rendered %zu frames, latency %u samples\n", frames, chain.latency_samples());
    return out ? 0 : 1;
}
