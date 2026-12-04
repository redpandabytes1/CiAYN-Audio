// CiAYN Audio - native PipeWire stereo filter (v1).
//
// A pw_filter with stereo DSP ports (FL/FR in, FL/FR out) that runs every
// graph cycle through the five-effect EffectChain via StereoBridge.
//
// Real-time thread: on_process() only (PW_FILTER_FLAG_RT_PROCESS). It never
// allocates, locks, logs, or calls prepare().
// Main loop: state changes, signals, and a 50 ms timer that runs
// StereoBridge::service() (re-preparation at the observed graph rate) and
// publishes SPA_PARAM_ProcessLatency.
//
// Routing is manual (pw-link). The filter has no media.class and does not
// autoconnect, so it never becomes a default sink.

#include <ciayn/backend/stereo_bridge.hpp>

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

namespace {

using ciayn::backend::CallbackStatus;
using ciayn::backend::PortBuffer;
using ciayn::backend::Preset;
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
    Preset preset{Preset::neutral};

    // Main-loop only.
    bool had_error{false};
    ServiceResult last_service{ServiceResult::idle};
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
    const ServiceResult result = app->bridge->service();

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
    std::printf("Usage: %s [--preset neutral|demo] [--smart [--smart-target JSON]]\n"
                "\n"
                "  --preset neutral  Transparent processing: flat FIR (511-sample delay at\n"
                "                    1023 taps), clarity/surround/reverb off, limiter at\n"
                "                    -1 dBFS. This is the default.\n"
                "  --preset demo     Moderate settings that activate all five effects.\n"
                "  --smart           Run as a WirePlumber smart filter (system-wide routing):\n"
                "                    applications without an explicit target are processed\n"
                "                    and sent to the default output. Without --smart, the\n"
                "                    manually routed M12 filter is created.\n"
                "  --smart-target J  (testing) Restrict the smart filter to the sink matching\n"
                "                    the JSON object J, e.g. '{ \"node.name\": \"my-sink\" }'.\n"
                "  --help            Show this help.\n"
                "\n"
                "System-wide routing is normally controlled with tools/ciayn-routing.\n",
                program);
}

} // namespace

int main(int argc, char* argv[])
{
    // Line-buffered status output, also when redirected to a file or pipe.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    App app;
    bool smart = false;
    const char* smart_target = nullptr;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--smart") == 0) {
            smart = true;
            continue;
        }
        if (std::strcmp(argv[i], "--smart-target") == 0 && i + 1 < argc && argv[i + 1][0] == '{') {
            smart_target = argv[++i];
            continue;
        }
        if (std::strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        if (std::strcmp(argv[i], "--preset") == 0 && i + 1 < argc
            && ciayn::backend::parse_preset(argv[i + 1], app.preset)) {
            ++i;
            continue;
        }
        std::fprintf(stderr, "Invalid argument: %s\n\n", argv[i]);
        print_usage(argv[0]);
        return 2;
    }

    if (smart_target != nullptr && !smart) {
        std::fprintf(stderr, "--smart-target requires --smart\n\n");
        print_usage(argv[0]);
        return 2;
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
        pw_init(&argc, &argv);
        const int status = ciayn::app::run_smart_filter(app.preset, smart_target);
        pw_deinit();
        return status;
    }

    // All DSP memory is allocated here, before any audio callback.
    StereoBridge bridge;
    app.bridge = &bridge;
    if (!ciayn::backend::apply_preset(bridge.chain(), app.preset)) {
        std::fprintf(stderr, "[CiAYN] Preset '%s' was rejected.\n",
                     ciayn::backend::to_string(app.preset));
        return 1;
    }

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

    std::printf("CiAYN Audio Enhancer (native PipeWire filter)\n"
                "  node:    ciayn-audio\n"
                "  inputs:  input_FL, input_FR   (32-bit float)\n"
                "  outputs: output_FL, output_FR (32-bit float)\n"
                "  preset:  %s\n"
                "  routing: manual only (pw-link); not a default sink\n"
                "Press Ctrl+C to stop.\n",
                ciayn::backend::to_string(app.preset));

    pw_main_loop_run(app.loop);

    // Shutdown: disable processing, then destroy the filter (which removes
    // it from the real-time loop) before the bridge goes out of scope.
    const bool quiet_now = bridge.stop();
    pw_filter_destroy(app.filter);
    app.filter = nullptr;
    print_counters(bridge);
    std::printf("[CiAYN] Shutdown complete (callbacks in flight at stop: %s, after "
                "filter destruction: %u).\n",
                quiet_now ? "none" : "one", bridge.in_flight());

    pw_main_loop_destroy(app.loop);
    pw_deinit();
    return app.had_error ? 1 : 0;
}
