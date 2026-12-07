// SPDX-License-Identifier: GPL-3.0-or-later
// CiAYN Audio - native PipeWire stereo filter (v1).
//
// A pw_filter with stereo DSP ports (FL/FR in, FL/FR out) that runs every
// graph cycle through the five-effect EffectChain via StereoBridge.
//
// Real-time thread: on_process() only (PW_FILTER_FLAG_RT_PROCESS). It never
// allocates, locks, logs, or calls prepare().
// Main loop: state changes, signals, and a 50 ms timer that runs
// StereoBridge::service() (re-preparation at the observed graph rate) and
// publishes SPA_PARAM_ProcessLatency. With runtime control (M15) the main
// loop also serves the control socket; the timer then runs the
// LiveController (which calls service()) at 5 ms while requests are open.
//
// Routing is manual (pw-link). The filter has no media.class and does not
// autoconnect, so it never becomes a default sink.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/presets/startup.hpp>

#include "control_host.hpp"
#include "gate.hpp"
#include "instance_lock.hpp"
#include "smart_filter.hpp"

#include <pipewire/filter.h>
#include <pipewire/pipewire.h>

#include <spa/node/io.h>
#include <spa/param/latency-utils.h>
#include <spa/pod/builder.h>

#include <algorithm>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <optional>
#include <string>

#ifndef CIAYN_VERSION
#define CIAYN_VERSION "unknown"
#endif

namespace {

using ciayn::backend::CallbackStatus;
using ciayn::backend::PortBuffer;
using ciayn::backend::ServiceResult;
using ciayn::backend::StereoBridge;

struct Port {};

struct App {
    pw_main_loop* loop{nullptr};
    pw_filter* filter{nullptr};
    spa_source* timer{nullptr};

    Port* in_left{nullptr};
    Port* in_right{nullptr};
    Port* out_left{nullptr};
    Port* out_right{nullptr};

    StereoBridge* bridge{nullptr};

    // Main-loop only.
    bool had_error{false};
    ServiceResult last_service{ServiceResult::idle};
    ciayn::app::ControlHost* control{nullptr};   // runtime control (M15), optional
    bool timer_fast{false};
};

// ---------------------------------------------------------------------------
// Real-time side
// ---------------------------------------------------------------------------

struct Held {
    pw_buffer* buffer{nullptr};
    PortBuffer view{};
};

// Dequeues an input buffer and exposes its valid samples
// (chunk offset/size, clamped to maxsize).
Held take_input(Port* port) noexcept
{
    Held held;
    held.buffer = pw_filter_dequeue_buffer(port);
    if (held.buffer == nullptr)
        return held;

    spa_buffer* buf = held.buffer->buffer;
    if (buf == nullptr || buf->n_datas < 1 || buf->datas[0].data == nullptr
        || buf->datas[0].chunk == nullptr)
        return held;

    const spa_data& d = buf->datas[0];
    const std::uint32_t offset = std::min(d.chunk->offset, d.maxsize);
    const std::uint32_t bytes = std::min(d.chunk->size, d.maxsize - offset);
    held.view.data = reinterpret_cast<float*>(static_cast<std::uint8_t*>(d.data) + offset);
    held.view.frames = bytes / static_cast<std::uint32_t>(sizeof(float));
    return held;
}

// Dequeues an output buffer and exposes its full capacity (maxsize).
Held take_output(Port* port) noexcept
{
    Held held;
    held.buffer = pw_filter_dequeue_buffer(port);
    if (held.buffer == nullptr)
        return held;

    spa_buffer* buf = held.buffer->buffer;
    if (buf == nullptr || buf->n_datas < 1 || buf->datas[0].data == nullptr
        || buf->datas[0].chunk == nullptr)
        return held;

    held.view.data = static_cast<float*>(buf->datas[0].data);
    held.view.frames = buf->datas[0].maxsize / static_cast<std::uint32_t>(sizeof(float));
    return held;
}

void give_back(Port* port, Held& held) noexcept
{
    if (held.buffer != nullptr)
        pw_filter_queue_buffer(port, held.buffer);
}

// Marks the written region of an output buffer.
void finish_output(Held& held, std::uint64_t n, CallbackStatus status) noexcept
{
    if (held.buffer == nullptr || held.view.data == nullptr)
        return;

    spa_chunk* chunk = held.buffer->buffer->datas[0].chunk;
    const std::uint64_t frames = status == CallbackStatus::invalid_duration
        ? 0U
        : std::min<std::uint64_t>(n, held.view.frames);
    chunk->offset = 0;
    chunk->size = static_cast<std::uint32_t>(frames * sizeof(float));
    chunk->stride = static_cast<std::int32_t>(sizeof(float));
    chunk->flags = 0;
}

void on_process(void* userdata, spa_io_position* position)
{
    auto* app = static_cast<App*>(userdata);
    if (app == nullptr || position == nullptr)
        return;

    const std::uint64_t n = position->clock.duration;
    const spa_fraction rate = position->clock.rate;

    Held in_left = take_input(app->in_left);
    Held in_right = take_input(app->in_right);
    Held out_left = take_output(app->out_left);
    Held out_right = take_output(app->out_right);

    const CallbackStatus status = app->bridge->process(
        in_left.view, in_right.view, out_left.view, out_right.view, n, rate.num, rate.denom);

    finish_output(out_left, n, status);
    finish_output(out_right, n, status);

    give_back(app->in_left, in_left);
    give_back(app->in_right, in_right);
    give_back(app->out_left, out_left);
    give_back(app->out_right, out_right);
}

// ---------------------------------------------------------------------------
// Main loop side
// ---------------------------------------------------------------------------

void publish_latency(App& app)
{
    const std::uint32_t samples = app.bridge->latency_samples();

    std::uint8_t storage[256];
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, storage, sizeof(storage));

    spa_process_latency_info info{};
    info.quantum = 0.0F;
    info.rate = static_cast<std::int32_t>(samples);
    info.ns = 0;

    const spa_pod* params[1] = {
        spa_process_latency_build(&builder, SPA_PARAM_ProcessLatency, &info)};

    if (params[0] == nullptr
        || pw_filter_update_params(app.filter, nullptr, params, 1) < 0) {
        std::fprintf(stderr, "[CiAYN] Failed to publish ProcessLatency.\n");
        return;
    }

    const std::uint32_t rate = app.bridge->prepared_rate();
    std::printf("[CiAYN] Reported ProcessLatency: %u samples (%.3f ms at %u Hz)\n", samples,
                static_cast<double>(ciayn::backend::latency_ns(samples, rate)) / 1.0e6, rate);
}

void on_timer(void* userdata, std::uint64_t /*expirations*/)
{
    auto* app = static_cast<App*>(userdata);
    ServiceResult result = ServiceResult::idle;
    bool reconfigured = false;
    if (app->control != nullptr) {
        const auto report = app->control->tick();   // runs service() itself
        result = report.service;
        reconfigured = report.prepared && result != ServiceResult::prepared;
        ciayn::app::set_timer_rate(pw_main_loop_get_loop(app->loop), app->timer, app->control->fast(),
                                   app->timer_fast);
    } else {
        result = app->bridge->service();
    }
    if (reconfigured && app->bridge->prepared_rate() != 0) {
        std::printf("[CiAYN] Effect chain reconfigured at %u Hz (control request).\n",
                    app->bridge->prepared_rate());
        publish_latency(*app);
    } else if (reconfigured) {
        std::fprintf(stderr, "[CiAYN] Reconfiguration and rollback failed; output stays silent "
                             "until the next successful prepare.\n");
    }

    switch (result) {
    case ServiceResult::idle:
        break;
    case ServiceResult::waiting_for_quiescence:
        if (app->last_service != result)
            std::printf("[CiAYN] Graph rate %u Hz observed; waiting for the current cycle "
                        "to finish before preparing.\n", app->bridge->observed_rate());
        break;
    case ServiceResult::prepared:
        std::printf("[CiAYN] Effect chain prepared at %u Hz (max %u frames per block); "
                    "processing enabled.\n", app->bridge->prepared_rate(), StereoBridge::max_frames);
        publish_latency(*app);
        break;
    case ServiceResult::prepare_failed: {
        const auto& chain = app->bridge->chain();
        const auto stage = chain.failed_stage();
        std::fprintf(stderr,
                     "[CiAYN] Cannot prepare the effect chain at %u Hz: %s reported '%s'. "
                     "Output stays silent.\n",
                     app->bridge->failed_rate(), ciayn::dsp::to_string(stage),
                     chain.status(stage).error);
        break;
    }
    }
    app->last_service = result;
}

void on_state_changed(void* userdata, pw_filter_state /*old_state*/, pw_filter_state state,
                      const char* error)
{
    auto* app = static_cast<App*>(userdata);

    if (state == PW_FILTER_STATE_ERROR) {
        std::fprintf(stderr, "[CiAYN] PipeWire filter error: %s\n",
                     error != nullptr ? error : "unknown error");
        app->had_error = true;
        pw_main_loop_quit(app->loop);
        return;
    }

    std::printf("[CiAYN] Filter state: %s\n", pw_filter_state_as_string(state));
}

constexpr pw_filter_events make_filter_events()
{
    pw_filter_events events{};
    events.version = PW_VERSION_FILTER_EVENTS;
    events.state_changed = on_state_changed;
    events.process = on_process;
    return events;
}

constexpr pw_filter_events filter_events = make_filter_events();

void on_signal(void* userdata, int signal_number)
{
    auto* app = static_cast<App*>(userdata);
    std::printf("\n[CiAYN] Received signal %d. Shutting down.\n", signal_number);
    pw_main_loop_quit(app->loop);
}

Port* add_port(pw_filter* filter, pw_direction direction, const char* name, const char* channel)
{
    return static_cast<Port*>(pw_filter_add_port(
        filter, direction, PW_FILTER_PORT_FLAG_MAP_BUFFERS, sizeof(Port),
        pw_properties_new(PW_KEY_FORMAT_DSP, "32 bit float mono audio",
                          PW_KEY_PORT_NAME, name,
                          PW_KEY_AUDIO_CHANNEL, channel,
                          nullptr),
        nullptr, 0));
}

void print_counters(const StereoBridge& bridge)
{
    const auto& c = bridge.counters();
    const auto get = [](const std::atomic<std::uint64_t>& v) {
        return static_cast<unsigned long long>(v.load(std::memory_order_relaxed));
    };
    std::printf("[CiAYN] Cycles: %llu total, %llu processed, %llu silent (not ready), "
                "%llu silent (rate mismatch), %llu invalid\n",
                get(c.callbacks), get(c.processed), get(c.not_ready), get(c.rate_mismatch),
                get(c.invalid_duration));
    std::printf("[CiAYN] Buffers: %llu missing input, %llu short input, %llu missing output, "
                "%llu small output, %llu chunked cycles; largest cycle %u frames\n",
                get(c.missing_input), get(c.short_input), get(c.missing_output),
                get(c.small_output), get(c.chunked), bridge.max_observed_frames());
}

void print_usage(const char* program)
{
    std::printf("Usage: %s [--preset neutral|demo|startup|custom:ID] [--preset-dir DIR]\n"
                "          [--smart [--smart-target JSON]] [--control-socket PATH|none]\n"
                "       %s --gate ensure|remove|status [--smart-target JSON]\n"
                "\n"
                "  --preset neutral  Transparent processing: flat FIR (511-sample delay at\n"
                "                    1023 taps), clarity/surround/reverb off, limiter at\n"
                "                    -1 dBFS. This is the default.\n"
                "  --preset demo     Moderate settings that activate all five effects.\n"
                "  --preset startup  The startup selection of the preset directory\n"
                "                    (startup.json; neutral when there is none).\n"
                "  --preset custom:ID\n"
                "                    A saved user preset (see tools/ciayn-presets). With\n"
                "                    --smart, a preset that cannot be loaded falls back to\n"
                "                    neutral (reported in get_status); without, exit 2.\n"
                "  --preset-dir DIR  Absolute preset directory. Default:\n"
                "                    $XDG_CONFIG_HOME/CiAYN/presets (~/.config/CiAYN/presets).\n"
                "  --smart           Run as a WirePlumber smart filter (system-wide routing):\n"
                "                    applications without an explicit target are processed\n"
                "                    and sent to the default output. Without --smart, the\n"
                "                    manually routed M12 filter is created.\n"
                "  --smart-target J  (testing) Restrict the smart filter to the sink matching\n"
                "                    the JSON object J, e.g. '{ \"node.name\": \"my-sink\" }'.\n"
                "  --control-socket PATH\n"
                "                    Runtime control socket (protocol v1, see tools/ciayn-ctl).\n"
                "                    Default: $XDG_RUNTIME_DIR/ciayn-audio/control.sock. A PATH\n"
                "                    must be absolute, in an existing directory owned by you\n"
                "                    with mode 0700 (exit 2 otherwise, 3 if in use).\n"
                "                    'none' disables runtime control.\n"
                "  --gate CMD        The gate (M19): the lingering ciayn-audio-sink node\n"
                "                    applications are routed into. ensure: create or reuse\n"
                "                    exactly one; remove: remove every gate; status: list.\n"
                "                    Prints one JSON object. Exit 1 when PipeWire is\n"
                "                    unavailable or the operation failed.\n"
                "  --help            Show this help.\n"
                "  --version         Print the version and exit.\n"
                "\n"
                "System-wide routing is normally controlled with tools/ciayn-routing.\n",
                program, program);
}

} // namespace

int main(int argc, char* argv[])
{
    // Line-buffered status output, also when redirected to a file or pipe.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    App app;
    std::string preset_request = "neutral";
    std::string preset_dir;
    bool smart = false;
    const char* smart_target = nullptr;
    std::string gate_command;
    ciayn::app::ControlOption control_option;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--smart") == 0) {
            smart = true;
            continue;
        }
        if (std::strcmp(argv[i], "--gate") == 0 && i + 1 < argc) {
            gate_command = argv[++i];
            continue;
        }
        if (std::strcmp(argv[i], "--smart-target") == 0 && i + 1 < argc && argv[i + 1][0] == '{') {
            smart_target = argv[++i];
            continue;
        }
        if (std::strcmp(argv[i], "--control-socket") == 0 && i + 1 < argc) {
            const char* v = argv[++i];
            if (std::strcmp(v, "none") == 0) {
                control_option.kind = ciayn::app::ControlOption::Kind::none;
            } else if (v[0] == '/') {
                control_option.kind = ciayn::app::ControlOption::Kind::manual;
                control_option.path = v;
            } else {
                std::fprintf(stderr, "--control-socket needs an absolute path or 'none'\n\n");
                print_usage(argv[0]);
                return 2;
            }
            continue;
        }
        if (std::strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        if (std::strcmp(argv[i], "--version") == 0) {
            std::printf("ciayn-audio %s\n", CIAYN_VERSION);
            return 0;
        }
        if (std::strcmp(argv[i], "--preset") == 0 && i + 1 < argc
            && ciayn::presets::valid_preset_request(argv[i + 1])) {
            preset_request = argv[++i];
            continue;
        }
        if (std::strcmp(argv[i], "--preset-dir") == 0 && i + 1 < argc && argv[i + 1][0] == '/') {
            preset_dir = argv[++i];
            continue;
        }
        std::fprintf(stderr, "Invalid argument: %s\n\n", argv[i]);
        print_usage(argv[0]);
        return 2;
    }

    if (!gate_command.empty()) {
        // `--gate ensure|remove|status [--smart-target J]`: nothing else.
        if (smart || preset_request != "neutral" || !preset_dir.empty()
            || control_option.kind != ciayn::app::ControlOption::Kind::default_path) {
            std::fprintf(stderr, "--gate takes only --smart-target\n\n");
            print_usage(argv[0]);
            return 2;
        }
        pw_init(&argc, &argv);
        const int status = ciayn::app::gate::run_gate_command(
            gate_command, smart_target != nullptr ? std::optional<std::string>(smart_target) : std::nullopt);
        pw_deinit();
        return status;
    }

    if (smart_target != nullptr && !smart) {
        std::fprintf(stderr, "--smart-target requires --smart\n\n");
        print_usage(argv[0]);
        return 2;
    }

    // Start-up configuration (M17), resolved before any audio exists.
    ciayn::presets::StartupLoad start = ciayn::presets::load_startup(preset_request, preset_dir);
    if (start.failed()) {
        if (!smart && preset_request.rfind("custom:", 0) == 0) {
            std::fprintf(stderr, "[CiAYN] Preset %s cannot be loaded: %s\n", preset_request.c_str(),
                         start.report.error.c_str());
            return 2;
        }
        std::fprintf(stderr, "[CiAYN] Startup preset '%s' could not be loaded: %s. Starting with neutral.\n",
                     preset_request.c_str(), start.report.error.c_str());
    }

    if (smart) {
        // Single instance: a second smart filter would make routing undefined.
        ciayn::app::InstanceLock lock;
        switch (lock.acquire()) {
        case ciayn::app::InstanceLock::Result::acquired:
            break;
        case ciayn::app::InstanceLock::Result::held_elsewhere:
            std::fprintf(stderr,
                         "[CiAYN] Another ciayn-audio --smart instance is already running "
                         "(lock %s). Not starting a second one.\n",
                         lock.path().c_str());
            return ciayn::app::InstanceLock::kAlreadyRunningExitCode;
        case ciayn::app::InstanceLock::Result::error:
            std::fprintf(stderr, "[CiAYN] Cannot open the instance lock %s.\n",
                         lock.path().c_str());
            return 1;
        }
        // Control endpoint before any node exists (a manual path that
        // fails exits here).
        ciayn::control::ControlEndpoint endpoint;
        std::string control_path;
        if (const int rc = ciayn::app::open_control_endpoint(control_option, endpoint, control_path); rc != 0)
            return rc;
        pw_init(&argc, &argv);
        const int status = ciayn::app::run_smart_filter(std::move(start), smart_target, std::move(endpoint),
                                                        std::move(control_path));
        pw_deinit();
        return status;
    }

    ciayn::control::ControlEndpoint endpoint;
    std::string control_path;
    if (const int rc = ciayn::app::open_control_endpoint(control_option, endpoint, control_path); rc != 0)
        return rc;

    // All DSP memory is allocated here, before any audio callback.
    StereoBridge bridge;
    app.bridge = &bridge;
    if (const char* stage = start.config.store(bridge.chain()); stage != nullptr) {
        std::fprintf(stderr, "[CiAYN] Preset '%s' was rejected (%s).\n", start.identity.name.c_str(), stage);
        return 1;
    }
    const std::string preset_text = ciayn::presets::describe_start(start);

    pw_init(&argc, &argv);

    app.loop = pw_main_loop_new(nullptr);
    if (app.loop == nullptr) {
        std::fprintf(stderr, "[CiAYN] Failed to create PipeWire main loop.\n");
        pw_deinit();
        return 1;
    }
    pw_loop* loop = pw_main_loop_get_loop(app.loop);
    pw_loop_add_signal(loop, SIGINT, on_signal, &app);
    pw_loop_add_signal(loop, SIGTERM, on_signal, &app);

    app.filter = pw_filter_new_simple(
        loop, "ciayn-audio",
        pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio",
                          PW_KEY_MEDIA_CATEGORY, "Filter",
                          PW_KEY_MEDIA_ROLE, "DSP",
                          PW_KEY_NODE_NAME, "ciayn-audio",
                          PW_KEY_NODE_DESCRIPTION, "CiAYN Audio Enhancer",
                          PW_KEY_NODE_AUTOCONNECT, "false",
                          nullptr),
        &filter_events, &app);
    if (app.filter == nullptr) {
        std::fprintf(stderr, "[CiAYN] Failed to create PipeWire filter.\n");
        pw_main_loop_destroy(app.loop);
        pw_deinit();
        return 1;
    }

    app.in_left = add_port(app.filter, PW_DIRECTION_INPUT, "input_FL", "FL");
    app.in_right = add_port(app.filter, PW_DIRECTION_INPUT, "input_FR", "FR");
    app.out_left = add_port(app.filter, PW_DIRECTION_OUTPUT, "output_FL", "FL");
    app.out_right = add_port(app.filter, PW_DIRECTION_OUTPUT, "output_FR", "FR");

    if (app.in_left == nullptr || app.in_right == nullptr || app.out_left == nullptr
        || app.out_right == nullptr
        || pw_filter_connect(app.filter, PW_FILTER_FLAG_RT_PROCESS, nullptr, 0) < 0) {
        std::fprintf(stderr, "[CiAYN] Failed to create ports or connect the filter.\n");
        pw_filter_destroy(app.filter);
        pw_main_loop_destroy(app.loop);
        pw_deinit();
        return 1;
    }

    app.timer = pw_loop_add_timer(loop, on_timer, &app);
    timespec interval{};
    interval.tv_nsec = 50'000'000;   // 50 ms
    if (app.timer == nullptr || pw_loop_update_timer(loop, app.timer, &interval, &interval, false) < 0) {
        std::fprintf(stderr, "[CiAYN] Failed to start the service timer.\n");
        pw_filter_destroy(app.filter);
        pw_main_loop_destroy(app.loop);
        pw_deinit();
        return 1;
    }

    std::optional<ciayn::app::ControlHost> control;
    if (endpoint.is_open()) {
        control.emplace(loop, bridge, start.identity, start.report, std::move(start.preset_dir), start.dir, "manual",
                        std::move(endpoint), control_path);
        app.control = &*control;
    }

    std::printf("CiAYN Audio Enhancer (native PipeWire filter)\n"
                "  node:    ciayn-audio\n"
                "  inputs:  input_FL, input_FR   (32-bit float)\n"
                "  outputs: output_FL, output_FR (32-bit float)\n"
                "  preset:  %s\n"
                "  routing: manual only (pw-link); not a default sink\n"
                "Press Ctrl+C to stop.\n",
                preset_text.c_str());

    pw_main_loop_run(app.loop);

    // Shutdown: control first (open tickets cancelled, design worker joined,
    // socket removed), then disable processing, then destroy the filter
    // (which removes it from the real-time loop) before the bridge goes out
    // of scope.
    if (control) {
        control->shutdown();
        app.control = nullptr;
    }
    const bool quiet_now = bridge.stop();
    pw_filter_destroy(app.filter);
    app.filter = nullptr;
    print_counters(bridge);
    std::printf("[CiAYN] Shutdown complete (callbacks in flight at stop: %s, after "
                "filter destruction: %u).\n",
                quiet_now ? "none" : "one", bridge.in_flight());

    control.reset();   // its loop sources go before the loop
    pw_main_loop_destroy(app.loop);
    pw_deinit();
    return app.had_error ? 1 : 0;
}
