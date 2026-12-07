// SPDX-License-Identifier: GPL-3.0-or-later
// FIR slot pipeline under concurrency (M15 §5): 10 000 rapid EQ requests
// from the control thread while a real audio thread processes continuously.
//
// Checks: no slot is ever written while PUBLISHED/ACTIVE/FADING_OUT
// (FirEqualizer's write instrumentation), the final response equals the
// last request, every ticket ends applied or superseded (superseded_by a
// later EQ ticket), and an EQ ticket is applied only if its coefficient set
// (slot, generation) was the active filter in at least one processed block
// (oracle logged by the audio thread). Also run under ThreadSanitizer.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/live_controller.hpp>
#include <ciayn/dsp/fir_design.hpp>

#include "test_check.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <random>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace ciayn::control;
using ciayn::backend::PortBuffer;
using ciayn::backend::Preset;
using ciayn::backend::StereoBridge;
using ciayn::test::check;
using namespace std::chrono_literals;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kBlock = 256;
constexpr std::size_t kLog = 1U << 20;

struct Audio {
    StereoBridge& bridge;
    std::atomic<bool> run{true};
    std::atomic<bool> paused{false};
    std::vector<std::pair<int, std::uint32_t>> log = std::vector<std::pair<int, std::uint32_t>>(kLog);
    std::atomic<std::size_t> count{0};
    std::thread thread;

    explicit Audio(StereoBridge& b) : bridge(b) {}

    void start()
    {
        thread = std::thread([this] {
            std::vector<float> l(kBlock), r(kBlock), ol(kBlock), orr(kBlock);
            std::uint64_t ph = 0;
            while (run.load(std::memory_order_acquire)) {
                if (paused.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(200us);
                    continue;
                }
                for (std::uint32_t i = 0; i < kBlock; ++i) {
                    const double t = static_cast<double>(ph++) / kRate;
                    l[i] = 0.3F * static_cast<float>(std::sin(2.0 * 3.141592653589793 * 700.0 * t));
                    r[i] = l[i];
                }
                const auto s = bridge.process(PortBuffer{l.data(), kBlock}, PortBuffer{r.data(), kBlock},
                                              PortBuffer{ol.data(), kBlock}, PortBuffer{orr.data(), kBlock},
                                              kBlock, 1, kRate);
                if (s == ciayn::backend::CallbackStatus::processed) {
                    // RT-owned state, read on the audio thread itself.
                    const auto& fir = bridge.chain().equalizer();
                    const std::size_t n = count.load(std::memory_order_relaxed);
                    if (n < kLog) {
                        log[n] = {fir.active_slot(), fir.active_generation()};
                        count.store(n + 1, std::memory_order_release);
                    }
                }
                std::this_thread::sleep_for(300us);
            }
        });
    }

    void stop()
    {
        run.store(false, std::memory_order_release);
        thread.join();
    }
};

ParamValue band_value(double gain, double freq)
{
    ParamValue v;
    v.bands = {{freq, gain, 1.0}};
    return v;
}

} // namespace

int main()
{
    StereoBridge bridge;
    static_cast<void>(ciayn::backend::apply_preset(bridge.chain(), Preset::neutral));
    LiveController ctl(bridge, Preset::neutral);

    Audio audio(bridge);
    audio.start();
    for (int i = 0; i < 2000 && bridge.prepared_rate() == 0; ++i) {
        ctl.tick();
        std::this_thread::sleep_for(1ms);
    }
    check(bridge.prepared_rate() == kRate, "audio thread running, chain prepared");

    std::mt19937 rng(12345);
    std::uniform_real_distribution<double> gain(-12.0, 12.0);
    std::uniform_real_distribution<double> freq(80.0, 12000.0);

    constexpr int kRequests = 10000;
    std::vector<std::uint64_t> ids;
    ids.reserve(kRequests);
    ParamValue last;
    int refused = 0;

    // Tickets are checked as soon as they are terminal (the ring keeps only
    // the most recent 1024). The (slot, generation) oracle is evaluated after
    // the audio thread stopped: its log entry is written after the block
    // that confirms the switch.
    std::size_t checked = 0, applied = 0, superseded = 0;
    bool states_ok = true, superseded_ok = true;
    std::vector<std::pair<int, std::uint32_t>> applied_sets;
    auto scan = [&] {
        while (checked < ids.size()) {
            const std::uint64_t id = ids[checked];
            const Ticket* t = ctl.ticket(id);
            if (t == nullptr) {
                states_ok = false;   // evicted before it was observed terminal
                ++checked;
                continue;
            }
            if (!t->terminal())
                return;
            if (t->state == TicketState::applied) {
                ++applied;
                applied_sets.emplace_back(t->eq_slot, t->eq_generation);
            } else if (t->state == TicketState::superseded) {
                ++superseded;
                if (t->superseded_by.empty())
                    superseded_ok = false;
                for (const std::uint64_t by : t->superseded_by)
                    if (by <= id || std::find(ids.begin(), ids.end(), by) == ids.end())
                        superseded_ok = false;
            } else {
                states_ok = false;
            }
            ++checked;
        }
    };

    for (int i = 0; i < kRequests; ++i) {
        ParamValue v = band_value(std::round(gain(rng) * 10) / 10, std::round(freq(rng)));
        const RequestOutcome o = ctl.set_parameters({{ParamId::eq_bands, v}}, false);
        if (o.ok) {
            ids.push_back(o.ticket);
            last = v;
        } else {
            ++refused;
        }
        ctl.tick();
        scan();
        if (i % 16 == 0)
            std::this_thread::sleep_for(200us);
        if (i % 50 == 0) {   // a pause: the design finishes, is published and crossfades
            for (int k = 0; k < 15; ++k) {
                std::this_thread::sleep_for(1ms);
                ctl.tick();
                scan();
            }
        }
    }
    // Drain: keep ticking until every ticket is terminal.
    const auto end = Clock::now() + 30s;
    while (ctl.open_tickets() != 0 && Clock::now() < end) {
        ctl.tick();
        scan();
        std::this_thread::sleep_for(1ms);
    }
    // Let the last crossfade finish.
    for (int i = 0; i < 50; ++i) {
        ctl.tick();
        std::this_thread::sleep_for(1ms);
    }
    scan();
    audio.stop();

    check(refused == 0 && ids.size() == kRequests, "10 000 EQ requests accepted");
    check(ctl.open_tickets() == 0 && checked == ids.size(), "every EQ ticket reached a terminal state");

    const auto& fir = bridge.chain().equalizer();
    check(fir.illegal_writes() == 0, "no slot written while PUBLISHED / ACTIVE / FADING_OUT");
    check(fir.rejected_switches() == 0, "audio thread never refused a switch (state/generation always valid)");

    std::set<std::pair<int, std::uint32_t>> played;
    const std::size_t n = audio.count.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < n; ++i)
        played.insert(audio.log[i]);
    bool oracle_ok = !applied_sets.empty();
    for (const auto& sg : applied_sets)
        oracle_ok = oracle_ok && sg.first >= 0 && played.count(sg) != 0;

    check(states_ok, "every ticket is applied or superseded (none evicted unobserved)");
    check(superseded_ok, "superseded tickets name a LATER EQ ticket");
    check(oracle_ok, "oracle: every applied ticket's (slot, generation) was the active filter in a processed block");
    check(ctl.ticket(ids.back())->state == TicketState::applied, "the last request is applied");

    {
        ciayn::dsp::FirEqualizerConfig cfg = ctl.desired().equalizer;
        cfg.bands = last.bands;
        std::vector<float> ref;
        static_cast<void>(ciayn::dsp::design_fir_equalizer(cfg, kRate, ref));
        const auto h = fir.coefficients();
        check(h.size() == ref.size() && std::equal(h.begin(), h.end(), ref.begin()) && !fir.crossfading(),
              "final response equals the last request");
    }
    const auto d = ctl.diagnostics();
    check(fir.slot_fills() >= d.eq_publishes && fir.slot_fills() <= d.designs && d.eq_publishes >= 100,
          "slot reuse: >= 100 publications, publications <= fills <= designs");
    int free_or_active = 0;
    for (int k = 0; k < 3; ++k) {
        const auto s = fir.slot_state(k);
        free_or_active += (s == ciayn::dsp::FirEqualizer::SlotState::free
                           || s == ciayn::dsp::FirEqualizer::SlotState::retired
                           || s == ciayn::dsp::FirEqualizer::SlotState::active)
            ? 1 : 0;
    }
    check(free_or_active == 3 && fir.active_slot() >= 0, "at rest: one ACTIVE slot, the others FREE/RETIRED");
    std::cout << "  applied " << applied << ", superseded " << superseded << " (of " << ids.size()
              << "), publications " << d.eq_publishes << ", designs " << d.designs << ", stale "
              << d.stale_designs << ", last design " << d.last_design_ms << " ms, blocks " << n << '\n';

    ctl.shutdown();
    return ciayn::test::finish("FIR slot");
}
