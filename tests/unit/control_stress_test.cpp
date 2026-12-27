// SPDX-License-Identifier: GPL-3.0-or-later
// Concurrency stress (M15 §6.2): a real audio thread runs
// StereoBridge::process() continuously while the control thread hammers the
// LiveController with live sets, EQ redesigns, reconfigurations (some with
// injected prepare failures), presets, suspend/resume phases (queue
// compaction) and plain configuration reads/writes - for 10 s
// (CIAYN_STRESS_SECONDS overrides).
//
// Pass criteria: clean under ThreadSanitizer (the CIAYN_SANITIZE=thread
// build); zero allocations / frees / mutex or condvar calls on the audio
// thread (non-sanitizer builds, rt_guard.hpp); every ticket reaches a
// terminal state; the prepared chain ends equal to the desired state; no
// slot misuse.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/live_controller.hpp>

#include "rt_guard.hpp"
#include "test_check.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <random>
#include <thread>
#include <vector>

namespace {

using namespace ciayn::control;
using ciayn::backend::PortBuffer;
using ciayn::backend::Preset;
using ciayn::backend::StereoBridge;
using ciayn::test::check;
using namespace std::chrono_literals;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kBlock = 128;

ParamValue num(double x)
{
    ParamValue v;
    v.number = x;
    return v;
}

} // namespace

int main()
{
    double seconds = 10.0;
    if (const char* s = std::getenv("CIAYN_STRESS_SECONDS"))
        seconds = std::max(0.5, std::atof(s));

    StereoBridge bridge;
    static_cast<void>(ciayn::backend::apply_preset(bridge.chain(), Preset::demo));
    LiveController ctl(bridge, Preset::demo);

    std::atomic<bool> run{true};
    std::atomic<bool> paused{false};
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<bool> nonfinite{false};
    std::thread audio([&] {
        std::vector<float> l(kBlock), r(kBlock), ol(kBlock), orr(kBlock);
        std::uint64_t ph = 0;
        while (run.load(std::memory_order_acquire)) {
            if (paused.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(100us);
                continue;
            }
            for (std::uint32_t i = 0; i < kBlock; ++i) {
                const double t = static_cast<double>(ph++) / kRate;
                l[i] = 0.5F * static_cast<float>(std::sin(2.0 * 3.141592653589793 * 220.0 * t));
                r[i] = 0.5F * static_cast<float>(std::sin(2.0 * 3.141592653589793 * 3300.0 * t));
            }
            const auto st = bridge.process(PortBuffer{l.data(), kBlock}, PortBuffer{r.data(), kBlock},
                                           PortBuffer{ol.data(), kBlock}, PortBuffer{orr.data(), kBlock},
                                           kBlock, 1, kRate);
            if (st == ciayn::backend::CallbackStatus::processed) {
                for (std::uint32_t i = 0; i < kBlock; ++i)
                    if (!std::isfinite(ol[i]) || !std::isfinite(orr[i]) || std::fabs(ol[i]) > 1.0F)
                        nonfinite.store(true, std::memory_order_relaxed);
                blocks.fetch_add(1, std::memory_order_relaxed);
            }
            std::this_thread::sleep_for(150us);
        }
    });

    // The stress phase injects prepare failures to exercise the rollback of
    // reconfigurations. Start it only once the first prepare (at the rate the
    // audio thread reports) has succeeded: if the audio thread starts late, an
    // injected failure would otherwise be taken by the first prepare, which by
    // design is not retried at a rejected rate, and nothing would be tested.
    {
        const auto start_deadline = Clock::now() + 5s;
        while ((bridge.prepared_rate() != kRate || blocks.load(std::memory_order_relaxed) == 0)
               && Clock::now() < start_deadline) {
            ctl.tick();
            std::this_thread::sleep_for(1ms);
        }
        check(bridge.prepared_rate() == kRate && blocks.load(std::memory_order_relaxed) > 0,
              "engine prepared and processing before the stress phase");
    }

    std::mt19937 rng(4242);
    auto uni = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
    std::map<std::string, int> refused;
    std::uint64_t accepted = 0, injected = 0;
    const auto end = Clock::now() + std::chrono::duration<double>(seconds);
    std::uint64_t iter = 0;
    while (Clock::now() < end) {
        ++iter;
        const auto op = static_cast<unsigned>(rng() % 100);
        RequestOutcome o;
        if (op < 55) {
            std::vector<Change> c;
            switch (rng() % 8) {
            case 0: c = {{ParamId::limiter_ceiling, num(uni(-12, 0))}}; break;
            case 1: c = {{ParamId::limiter_release, num(uni(10, 500))}}; break;
            case 2: c = {{ParamId::surround_width, num(uni(0, 2))}, {ParamId::surround_depth, num(uni(0, 1))}}; break;
            case 3: c = {{ParamId::clarity_intensity, num(uni(0, 1))}, {ParamId::clarity_attack, num(uni(1, 50))}}; break;
            case 4: c = {{ParamId::reverb_wet, num(rng() % 3 == 0 ? 0.0 : uni(0, 0.5))}}; break;
            case 5: c = {{ParamId::reverb_decay, num(uni(0.3, 6))}, {ParamId::reverb_damping, num(uni(1000, 15000))}}; break;
            case 6: c = {{ParamId::reverb_dry, num(uni(0.2, 1))}, {ParamId::reverb_width, num(uni(0, 2))}}; break;
            default: c = {{ParamId::clarity_presence_boost, num(uni(0, 6))}, {ParamId::clarity_sensitivity, num(uni(0, 1))}}; break;
            }
            o = ctl.set_parameters(c, false);
        } else if (op < 80) {
            ParamValue b;
            const int n = static_cast<int>(rng() % 4);
            for (int i = 0; i < n; ++i)
                b.bands.push_back({uni(60, 12000), uni(-9, 9), uni(0.3, 2)});
            o = ctl.set_parameters({{ParamId::eq_bands, b}}, false);
        } else if (op < 85) {
            if (rng() % 4 == 0) {
                bridge.inject_prepare_failures(1);
                ++injected;
            }
            const auto k = static_cast<unsigned>(rng() % 3);
            o = ctl.set_parameters({{k == 0 ? ParamId::reverb_pre_delay : k == 1 ? ParamId::reverb_room_size
                                                                                : ParamId::limiter_lookahead,
                                     num(k == 0 ? uni(0, 60) : k == 1 ? uni(0.5, 2) : uni(1, 10))}},
                                   true);
        } else if (op < 87) {
            o = ctl.load_preset(rng() % 2 ? Preset::demo : Preset::neutral, true);
        } else if (op < 89) {
            // Suspend phase: callbacks stop; sets queue up (and compact).
            paused.store(true, std::memory_order_release);
            for (int i = 0; i < 400; ++i) {
                static_cast<void>(ctl.set_parameters({{ParamId::surround_width, num(uni(0, 2))}}, false));
                ctl.tick(Clock::now() + 200ms);
            }
            paused.store(false, std::memory_order_release);
        } else {
            // Plain control-thread configuration access while audio runs.
            const ChainConfig c = ChainConfig::from(bridge.chain());
            static_cast<void>(c.store(bridge.chain()));
        }
        if (o.ok)
            ++accepted;
        else if (!o.code.empty())
            ++refused[o.code];
        ctl.tick();
        if (iter % 4 == 0)
            std::this_thread::sleep_for(100us);
    }

    // Drain: audio running, tick until every ticket is terminal.
    const auto drain_end = Clock::now() + 20s;
    while ((ctl.open_tickets() != 0 || ctl.busy()) && Clock::now() < drain_end) {
        ctl.tick();
        std::this_thread::sleep_for(1ms);
    }
    run.store(false, std::memory_order_release);
    audio.join();

    const auto d = ctl.diagnostics();
    check(ctl.open_tickets() == 0, "every ticket reached a terminal state");
    check(!d.engine_failed && bridge.prepared_rate() == kRate, "engine prepared and running at the end");
    check(!nonfinite.load(), "output always finite and within [-1, 1]");
    check(bridge.chain().equalizer().illegal_writes() == 0 && bridge.chain().equalizer().rejected_switches() == 0,
          "FIR slots: no illegal write, no refused switch");
    check(d.reconfigure_failures >= 1 || injected == 0, "injected prepare failures exercised rollback");
    const ChainConfig desired = ctl.desired();
    const ChainConfig stored = ChainConfig::from(bridge.chain());
    bool same = true;
    for (const ParamInfo& p : parameter_table())
        same = same && get_value(desired, p.id) == get_value(stored, p.id);
    check(same, "stored chain configuration equals the desired state");
    if (ciayn::test::rt_guard_active())
        check(ciayn::test::rt_violations() == 0,
              "audio thread: 0 allocations, 0 frees, 0 mutex/condvar calls for the whole run");
    else
        std::cout << "  (RT allocation/lock guard inactive under sanitizers)\n";

    std::cout << "  " << seconds << " s: " << iter << " control ops, " << accepted << " accepted, "
              << blocks.load() << " audio blocks, " << d.reconfigures << " reconfigures (" << d.reconfigure_failures
              << " failed, " << injected << " injected), " << d.eq_publishes << " EQ switches, " << d.compactions
              << " compactions; refused:";
    for (const auto& [k, n] : refused)
        std::cout << ' ' << k << '=' << n;
    std::cout << '\n';
    ctl.shutdown();
    return ciayn::test::finish("control stress");
}
