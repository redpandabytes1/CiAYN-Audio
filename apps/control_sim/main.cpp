// SPDX-License-Identifier: GPL-3.0-or-later
// ciayn-control-sim: the complete M15 control stack (socket server,
// protocol, LiveController, FIR design worker, StereoBridge + EffectChain)
// driven by a simulated audio thread instead of PipeWire. Used by
// tests/tools/ciayn_ctl_test.py and for development without a sound server.
//
//   ciayn-control-sim --socket /abs/dir/name.sock [--preset neutral|demo|startup|custom:ID]
//                     [--preset-dir DIR]
//                     [--rate 48000] [--quantum 256] [--suspended]
//                     [--no-eq-worker]
//
// The socket path follows the manual --control-socket rules of ciayn-audio
// (existing user-only directory; exit 2 = invalid/insecure path, exit 3 =
// in use). Prints "READY <path>" on stdout once listening.
//
// Simulator-only protocol commands (test hooks):
//   sim_suspend / sim_resume          stop / restart the audio callbacks
//   sim_fail_next_prepare {"count":n} the next n chain prepares fail
//   sim_fail_next_design {"mode":"fail"|"bad_alloc"|"wrong_length"|"slow"}
//   sim_set_rate {"rate":n}           change the simulated graph rate

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/control_server.hpp>
#include <ciayn/control/event_loop.hpp>
#include <ciayn/control/live_controller.hpp>
#include <ciayn/control/protocol.hpp>
#include <ciayn/control/secure_dir.hpp>
#include <ciayn/presets/probe.hpp>
#include <ciayn/presets/startup.hpp>

#include <fcntl.h>
#include <memory>

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace ciayn::control;
using ciayn::backend::PortBuffer;
using ciayn::backend::StereoBridge;

volatile std::sig_atomic_t g_stop = 0;

void on_signal(int)
{
    g_stop = 1;
}

struct SimAudio {
    StereoBridge& bridge;
    std::atomic<bool> run{true};
    std::atomic<bool> suspended{false};
    std::atomic<std::uint32_t> rate{48000};
    std::uint32_t quantum{256};
    std::thread thread;

    explicit SimAudio(StereoBridge& b) : bridge(b) {}

    void start()
    {
        thread = std::thread([this] {
            std::vector<float> l(quantum), r(quantum), ol(quantum), orr(quantum);
            std::uint64_t phase = 0;
            auto next = std::chrono::steady_clock::now();
            while (run.load(std::memory_order_acquire)) {
                const std::uint32_t fs = rate.load(std::memory_order_relaxed);
                next += std::chrono::nanoseconds(static_cast<std::int64_t>(1e9 * quantum / fs));
                if (!suspended.load(std::memory_order_acquire)) {
                    for (std::uint32_t i = 0; i < quantum; ++i) {
                        const double t = static_cast<double>(phase++) / fs;
                        l[i] = 0.25F * static_cast<float>(std::sin(2.0 * 3.141592653589793 * 440.0 * t));
                        r[i] = 0.25F * static_cast<float>(std::sin(2.0 * 3.141592653589793 * 660.0 * t));
                    }
                    static_cast<void>(bridge.process(PortBuffer{l.data(), quantum}, PortBuffer{r.data(), quantum},
                                                     PortBuffer{ol.data(), quantum},
                                                     PortBuffer{orr.data(), quantum}, quantum, 1, fs));
                }
                std::this_thread::sleep_until(next);
                if (std::chrono::steady_clock::now() > next + std::chrono::milliseconds(100))
                    next = std::chrono::steady_clock::now();   // resynchronise after a stall
            }
        });
    }

    void stop()
    {
        run.store(false, std::memory_order_release);
        if (thread.joinable())
            thread.join();
    }
};

int usage()
{
    std::cerr << "usage: ciayn-control-sim --socket /abs/dir/name.sock "
                 "[--preset neutral|demo|startup|custom:ID] [--preset-dir /abs/dir] "
                 "[--rate N] [--quantum N] [--suspended] [--no-eq-worker]\n";
    return 2;
}

} // namespace

int main(int argc, char** argv)
{
    std::string socket_path;
    std::string preset_request = "neutral";
    std::string preset_dir;
    std::uint32_t rate = 48000;
    std::uint32_t quantum = 256;
    bool start_suspended = false;
    bool no_worker = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (a == "--socket") {
            const char* v = next();
            if (v == nullptr)
                return usage();
            socket_path = v;
        } else if (a == "--preset") {
            const char* v = next();
            if (v == nullptr || !ciayn::presets::valid_preset_request(v))
                return usage();
            preset_request = v;
        } else if (a == "--preset-dir") {
            const char* v = next();
            if (v == nullptr || v[0] != '/')
                return usage();
            preset_dir = v;
        } else if (a == "--rate") {
            const char* v = next();
            if (v == nullptr || (rate = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10))) == 0)
                return usage();
        } else if (a == "--quantum") {
            const char* v = next();
            if (v == nullptr || (quantum = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10))) == 0
                || quantum > 8192)
                return usage();
        } else if (a == "--suspended") {
            start_suspended = true;
        } else if (a == "--no-eq-worker") {
            no_worker = true;
        } else {
            return usage();
        }
    }
    if (socket_path.empty())
        return usage();

    // Endpoint first: path errors exit before anything else starts.
    ControlEndpoint endpoint;
    std::string message;
    const EndpointError err = endpoint.open(socket_path, false, Identity::current(), message);
    if (err != EndpointError::none) {
        std::cerr << "ciayn-control-sim: control socket " << socket_path << ": " << message << '\n';
        return err == EndpointError::in_use ? 3 : 2;
    }

    struct sigaction sa {};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    // Start-up configuration (M17): like the engine with --smart, a preset
    // that cannot be loaded falls back to neutral (reported in get_status).
    ciayn::presets::StartupLoad start = ciayn::presets::load_startup(preset_request, preset_dir);
    if (start.failed())
        std::cerr << "ciayn-control-sim: startup preset '" << preset_request
                  << "' could not be loaded: " << start.report.error << "; starting with neutral\n";
    StereoBridge bridge;
    if (const char* stage = start.config.store(bridge.chain()); stage != nullptr) {
        std::cerr << "ciayn-control-sim: preset rejected (" << stage << ")\n";
        return 1;
    }
    ControllerOptions copt;
    copt.mode = "simulator";
    copt.inject_worker_start_failure = no_worker;
    LiveController controller(bridge, start.identity, copt);
    controller.set_startup_report(start.report);
    if (auto probe = ciayn::presets::make_store_probe(start.preset_dir, start.dir))
        controller.set_preset_probe(std::move(probe));
    controller.set_preset_dir(std::move(start.preset_dir));

    SimAudio audio(bridge);
    audio.rate = rate;
    audio.quantum = quantum;
    audio.suspended = start_suspended;

    ProtocolOptions popt;
    popt.socket_path = socket_path;
    popt.extra_commands = {"sim_suspend", "sim_resume", "sim_fail_next_prepare", "sim_fail_next_design",
                           "sim_set_rate"};
    popt.extra = [&](const std::string& cmd, const json::Value& req) -> std::optional<ProtocolOptions::Extra> {
        ProtocolOptions::Extra e;
        e.result = json::Value::object();
        if (cmd == "sim_suspend") {
            audio.suspended = true;
        } else if (cmd == "sim_resume") {
            audio.suspended = false;
        } else if (cmd == "sim_fail_next_prepare") {
            const json::Value* c = req.find("count");
            const int n = c != nullptr && c->is_number() ? static_cast<int>(c->as_number()) : 1;
            bridge.inject_prepare_failures(n);
        } else if (cmd == "sim_fail_next_design") {
            const json::Value* m = req.find("mode");
            const std::string mode = m != nullptr && m->is_string() ? m->as_string() : "fail";
            EqDesigner::Injection inj = EqDesigner::Injection::fail;
            if (mode == "bad_alloc")
                inj = EqDesigner::Injection::throw_bad_alloc;
            else if (mode == "wrong_length")
                inj = EqDesigner::Injection::wrong_length;
            else if (mode == "slow")
                inj = EqDesigner::Injection::slow;
            else if (mode != "fail") {
                e.ok = false;
                e.code = "invalid_value";
                e.message = "mode: fail | bad_alloc | wrong_length | slow";
                return e;
            }
            controller.designer().inject(inj);
        } else if (cmd == "sim_set_rate") {
            const json::Value* r = req.find("rate");
            if (r == nullptr || !r->is_number() || r->as_number() < 8000 || r->as_number() > 384000) {
                e.ok = false;
                e.code = "invalid_value";
                e.message = "rate must be in [8000, 384000]";
                return e;
            }
            audio.rate = static_cast<std::uint32_t>(r->as_number());
        } else {
            return std::nullopt;
        }
        e.result.set("done", cmd);
        return e;
    };
    Protocol protocol(controller, popt);

    PollLoop loop;
    ControlServer server(loop, protocol);
    protocol.set_completer([&server](ClientId c, const std::string& line) { server.complete(c, line); });
    server.start(std::move(endpoint), Identity::current().euid);
    audio.start();

    std::cout << "READY " << socket_path << std::endl;

    auto last_slow = Clock::now();
    while (g_stop == 0) {
        const bool fast = controller.busy() || protocol.waiting();
        loop.run_once(fast ? 5 : 50);
        const auto now = Clock::now();
        if (fast || now - last_slow >= std::chrono::milliseconds(50)) {
            static_cast<void>(controller.tick(now));
            protocol.tick(now);
            server.tick(now);
            last_slow = now;
        }
    }

    // Shutdown order: cancel tickets and answer waiters, close the server
    // (socket removed, lock released, lock file kept), stop the worker,
    // then the audio side.
    controller.shutdown();
    protocol.flush_waiters();
    server.stop();
    while (!bridge.stop())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    audio.stop();
    std::cerr << "ciayn-control-sim: stopped\n";
    return 0;
}
