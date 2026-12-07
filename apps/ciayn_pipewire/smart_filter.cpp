// SPDX-License-Identifier: GPL-3.0-or-later
// CiAYN Audio - WirePlumber smart filter mode (v2, gate topology, M19).
//
// Topology:
//
//   applications ──► [ciayn-audio-sink]    the gate: server-owned (lingering)
//                         │                null audio sink, main node of the
//                         │                smart filter (filter.smart = true,
//                         │                node.link-group = ciayn-audio)
//                         ▼ monitor
//                    [ciayn-audio-capture] capture stream on the gate monitor
//                         ▼  EffectChain via StereoBridge (in the playback process)
//                    [ciayn-audio-output]  playback stream, Stream/Output/Audio,
//                         │                same link group as the gate
//                         ▼  WirePlumber links it to the default sink
//                    physical sink
//
// WirePlumber 0.5 inserts the filter (the gate) between streams without an
// explicit target and the default sink and never makes it the default node.
// The gate is not owned by this process: when the engine stops, crashes or
// restarts, applications stay linked into the gate and are captured into
// silence (fail closed) instead of being linked directly to the output. The
// gate is removed only by an explicit disable (ciayn-routing). The engine
// ensures the gate before it connects (gate.cpp).
//
// Scheduling follows PipeWire's module-loopback (1.6): the playback stream
// is a TRIGGER stream, the capture stream is ASYNC; the capture process()
// triggers the playback, and the playback process() dequeues the capture
// buffer and the playback buffer, runs the bridge, and queues both. Both callbacks run on the data thread
// (RT_PROCESS); neither allocates, locks or logs.

#include "smart_filter.hpp"

#include "control_host.hpp"
#include "gate.hpp"
#include "readiness.hpp"
#include "sd_notify.hpp"

#include <pipewire/pipewire.h>
#include <pipewire/stream.h>

#include <spa/node/io.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/latency-utils.h>
#include <spa/pod/builder.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <optional>
#include <string>
#include <utility>

namespace ciayn::app {

namespace {

using backend::CallbackStatus;
using backend::PortBuffer;
using backend::ServiceResult;
using backend::StereoBridge;

constexpr const char* kLinkGroup = gate::kLinkGroup;
constexpr const char* kCaptureName = "ciayn-audio-capture";

struct Smart {
    pw_main_loop* loop{nullptr};
    pw_context* context{nullptr};
    pw_core* core{nullptr};
    spa_hook core_listener{};
    pw_stream* capture{nullptr};
    pw_stream* playback{nullptr};
    spa_source* timer{nullptr};
    spa_hook capture_listener{};
    spa_hook playback_listener{};

    StereoBridge* bridge{nullptr};

    // Set from io_changed (data or main thread); read in process().
    std::atomic<spa_io_position*> position{nullptr};
    std::atomic<std::uint64_t> trigger_failures{0};

    // Main-loop only.
    bool had_error{false};
    bool server_lost{false};
    ServiceResult last_service{ServiceResult::idle};
    ControlHost* control{nullptr};   // runtime control (M15), optional
    bool timer_fast{false};

    // Readiness (M19): registry view of nodes and links, main loop only.
    pw_registry* registry{nullptr};
    spa_hook registry_listener{};
    readiness::Graph graph;
    std::string readiness_text;
    bool notified_ready{false};
    std::uint64_t watchdog_usec{0};
    std::chrono::steady_clock::time_point last_watchdog{};
    bool fault_block_output{false};   // CIAYN_TEST_HOOKS builds only
    bool fault_no_notify{false};
};

// ---------------------------------------------------------------------------
// Real-time side
// ---------------------------------------------------------------------------

void capture_process(void* userdata)
{
    auto* s = static_cast<Smart*>(userdata);
    if (pw_stream_trigger_process(s->playback) < 0) {
        // Playback not running (e.g. no target yet): recycle capture
        // buffers so the capture side never stalls.
        s->trigger_failures.fetch_add(1, std::memory_order_relaxed);
        while (pw_buffer* b = pw_stream_dequeue_buffer(s->capture))
            pw_stream_queue_buffer(s->capture, b);
    }
}

PortBuffer plane_in(pw_buffer* b, std::uint32_t index) noexcept
{
    if (b == nullptr || b->buffer == nullptr || b->buffer->n_datas <= index)
        return {};
    const spa_data& d = b->buffer->datas[index];
    if (d.data == nullptr || d.chunk == nullptr)
        return {};
    const std::uint32_t offset = std::min(d.chunk->offset, d.maxsize);
    const std::uint32_t bytes = std::min(d.chunk->size, d.maxsize - offset);
    return {reinterpret_cast<float*>(static_cast<std::uint8_t*>(d.data) + offset),
            bytes / static_cast<std::uint32_t>(sizeof(float))};
}

PortBuffer plane_out(pw_buffer* b, std::uint32_t index) noexcept
{
    if (b == nullptr || b->buffer == nullptr || b->buffer->n_datas <= index)
        return {};
    const spa_data& d = b->buffer->datas[index];
    if (d.data == nullptr || d.chunk == nullptr)
        return {};
    return {static_cast<float*>(d.data), d.maxsize / static_cast<std::uint32_t>(sizeof(float))};
}

void finish_plane(pw_buffer* b, std::uint32_t index, PortBuffer view, std::uint64_t n,
                  CallbackStatus status) noexcept
{
    if (view.data == nullptr)
        return;
    spa_chunk* chunk = b->buffer->datas[index].chunk;
    const std::uint64_t frames =
        status == CallbackStatus::invalid_duration ? 0U : std::min<std::uint64_t>(n, view.frames);
    chunk->offset = 0;
    chunk->size = static_cast<std::uint32_t>(frames * sizeof(float));
    chunk->stride = static_cast<std::int32_t>(sizeof(float));
    chunk->flags = 0;
}

void playback_process(void* userdata)
{
    auto* s = static_cast<Smart*>(userdata);

    // Newest capture buffer; older ones (if any) are recycled.
    pw_buffer* in = nullptr;
    while (pw_buffer* b = pw_stream_dequeue_buffer(s->capture)) {
        if (in != nullptr)
            pw_stream_queue_buffer(s->capture, in);
        in = b;
    }
    pw_buffer* out = pw_stream_dequeue_buffer(s->playback);

    std::uint64_t n = 0;
    std::uint32_t rate_num = 0;
    std::uint32_t rate_denom = 0;
    if (const spa_io_position* pos = s->position.load(std::memory_order_acquire)) {
        n = pos->clock.duration;
        rate_num = pos->clock.rate.num;
        rate_denom = pos->clock.rate.denom;
    }
    // n is the cycle duration: the chain is not a resampler, so input and
    // output carry the same number of frames. (`requested` is not used: it
    // can be smaller than the cycle and would drop input.)

    const PortBuffer in_l = plane_in(in, 0);
    const PortBuffer in_r = plane_in(in, 1);
    const PortBuffer out_l = plane_out(out, 0);
    const PortBuffer out_r = plane_out(out, 1);

    const CallbackStatus status =
        s->bridge->process(in_l, in_r, out_l, out_r, n, rate_num, rate_denom);

    if (out != nullptr) {
        finish_plane(out, 0, out_l, n, status);
        finish_plane(out, 1, out_r, n, status);
        pw_stream_queue_buffer(s->playback, out);
    }
    if (in != nullptr)
        pw_stream_queue_buffer(s->capture, in);
}

void io_changed(void* userdata, std::uint32_t id, void* area, std::uint32_t /*size*/)
{
    if (id == SPA_IO_Position)
        static_cast<Smart*>(userdata)->position.store(static_cast<spa_io_position*>(area),
                                                      std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Main loop side
// ---------------------------------------------------------------------------

// Stream state changes are never treated as a lost server. UNCONNECTED (or
// PAUSED) happens transiently while WirePlumber relinks the streams during
// default-device switches, hotplug or bypass; CiAYN must stay alive and be
// linked again. Only a stream ERROR (e.g. failed negotiation) is fatal here.
// Loss of the PipeWire server itself is detected on the core (on_core_error).
void stream_state(const char* which, Smart& s, pw_stream_state state, const char* error)
{
    if (state == PW_STREAM_STATE_ERROR) {
        std::fprintf(stderr, "[CiAYN] %s stream error: %s\n", which,
                     error != nullptr ? error : "unknown error");
        s.had_error = true;
        pw_main_loop_quit(s.loop);
        return;
    }
    std::printf("[CiAYN] %s stream: %s\n", which, pw_stream_state_as_string(state));
}

void capture_state(void* userdata, pw_stream_state, pw_stream_state state, const char* error)
{
    stream_state("Capture (gate monitor)", *static_cast<Smart*>(userdata), state, error);
}

void playback_state(void* userdata, pw_stream_state, pw_stream_state state, const char* error)
{
    stream_state("Playback (output)", *static_cast<Smart*>(userdata), state, error);
}

// Defined after on_timer(): prepares the chain when a stream negotiates its
// format (M20), before the first callback needs it.
void param_changed(void* userdata, std::uint32_t id, const spa_pod* param);

constexpr pw_stream_events make_capture_events()
{
    pw_stream_events e{};
    e.version = PW_VERSION_STREAM_EVENTS;
    e.state_changed = capture_state;
    e.param_changed = param_changed;
    e.process = capture_process;
    return e;
}

constexpr pw_stream_events make_playback_events()
{
    pw_stream_events e{};
    e.version = PW_VERSION_STREAM_EVENTS;
    e.state_changed = playback_state;
    e.param_changed = param_changed;
    e.io_changed = io_changed;
    e.process = playback_process;
    return e;
}

constexpr pw_stream_events capture_events = make_capture_events();
constexpr pw_stream_events playback_events = make_playback_events();

void publish_latency(Smart& s)
{
    const std::uint32_t samples = s.bridge->latency_samples();
    std::uint8_t storage[256];
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, storage, sizeof(storage));

    spa_process_latency_info info{};
    info.rate = static_cast<std::int32_t>(samples);
    const spa_pod* params[1] = {
        spa_process_latency_build(&builder, SPA_PARAM_ProcessLatency, &info)};

    if (params[0] == nullptr || pw_stream_update_params(s.playback, params, 1) < 0) {
        std::fprintf(stderr, "[CiAYN] Failed to publish ProcessLatency.\n");
        return;
    }
    const std::uint32_t rate = s.bridge->prepared_rate();
    std::printf("[CiAYN] Reported ProcessLatency: %u samples (%.3f ms at %u Hz)\n", samples,
                static_cast<double>(backend::latency_ns(samples, rate)) / 1.0e6, rate);
}

// ---- readiness (M19) -------------------------------------------------------

std::uint32_t parse_id(const spa_dict* props, const char* key)
{
    const char* v = props != nullptr ? spa_dict_lookup(props, key) : nullptr;
    return v != nullptr ? static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10)) : readiness::kNoNode;
}

void on_registry_global(void* userdata, std::uint32_t id, std::uint32_t /*permissions*/, const char* type,
                        std::uint32_t /*version*/, const spa_dict* props)
{
    auto* s = static_cast<Smart*>(userdata);
    if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
        const char* name = props != nullptr ? spa_dict_lookup(props, PW_KEY_NODE_NAME) : nullptr;
        const char* cls = props != nullptr ? spa_dict_lookup(props, PW_KEY_MEDIA_CLASS) : nullptr;
        s->graph.nodes[id] = {name != nullptr ? name : "", cls != nullptr ? cls : ""};
    } else if (std::strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
        s->graph.links[id] = {parse_id(props, PW_KEY_LINK_OUTPUT_NODE), parse_id(props, PW_KEY_LINK_INPUT_NODE)};
    }
}

void on_registry_global_remove(void* userdata, std::uint32_t id)
{
    auto* s = static_cast<Smart*>(userdata);
    s->graph.nodes.erase(id);
    s->graph.links.erase(id);
}

constexpr pw_registry_events make_registry_events()
{
    pw_registry_events e{};
    e.version = PW_VERSION_REGISTRY_EVENTS;
    e.global = on_registry_global;
    e.global_remove = on_registry_global_remove;
    return e;
}

constexpr pw_registry_events registry_events = make_registry_events();

// R1/R2 from the graph -> the bridge's output enable; READY=1 once R1, R2
// and R3 hold (or no audio has run yet: ready-idle); STATUS= on changes;
// WATCHDOG=1 at a quarter of the requested interval.
void update_readiness(Smart& s)
{
    StereoBridge& b = *s.bridge;
    readiness::Routes r = readiness::evaluate(s.graph, pw_stream_get_node_id(s.capture),
                                              pw_stream_get_node_id(s.playback));
    if (s.fault_block_output)
        r.output = false;
    b.set_route(r.capture, r.output);

    const bool audio_seen = b.observed_rate() != 0;
    const bool prepared = b.prepared_for_graph();
    std::string text = readiness::describe(r, prepared, audio_seen);
    if (b.latch_state().open)
        text = "processing";
    if (text != s.readiness_text) {
        std::printf("[CiAYN] Readiness: %s\n", text.c_str());
        s.readiness_text = text;
        if (!s.fault_no_notify)
            sd_notify("STATUS=" + text);
    }
    const bool ready = r.capture && r.output && (prepared || !audio_seen);
    if (ready && !s.notified_ready && !s.fault_no_notify) {
        s.notified_ready = true;
        sd_notify("READY=1\nSTATUS=" + text);
        std::printf("[CiAYN] Ready (R1 capture linked to the gate, R2 output linked to a sink%s).\n",
                    audio_seen ? ", R3 prepared" : ", idle");
    }
    if (s.watchdog_usec != 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now - s.last_watchdog >= std::chrono::microseconds(s.watchdog_usec / 4)) {
            s.last_watchdog = now;
            sd_notify("WATCHDOG=1");
        }
    }
}

void on_timer(void* userdata, std::uint64_t)
{
    auto* s = static_cast<Smart*>(userdata);
    ServiceResult result = ServiceResult::idle;
    bool reconfigured = false;
    if (s->control != nullptr) {
        const auto report = s->control->tick();   // runs service() itself
        result = report.service;
        reconfigured = report.prepared && result != ServiceResult::prepared;
        set_timer_rate(pw_main_loop_get_loop(s->loop), s->timer, s->control->fast(), s->timer_fast);
    } else {
        result = s->bridge->service();
    }
    if (reconfigured && s->bridge->prepared_rate() != 0) {
        std::printf("[CiAYN] Effect chain reconfigured at %u Hz (control request).\n",
                    s->bridge->prepared_rate());
        publish_latency(*s);
    } else if (reconfigured) {
        std::fprintf(stderr, "[CiAYN] Reconfiguration and rollback failed; output stays silent "
                             "until the next successful prepare.\n");
    }
    switch (result) {
    case ServiceResult::idle:
        break;
    case ServiceResult::waiting_for_quiescence:
        if (s->last_service != result)
            std::printf("[CiAYN] Graph rate %u Hz observed; waiting for the current cycle.\n",
                        s->bridge->observed_rate());
        break;
    case ServiceResult::prepared:
        std::printf("[CiAYN] Effect chain prepared at %u Hz; processing enabled.\n",
                    s->bridge->prepared_rate());
        publish_latency(*s);
        break;
    case ServiceResult::prepare_failed: {
        const auto& chain = s->bridge->chain();
        const auto stage = chain.failed_stage();
        std::fprintf(stderr,
                     "[CiAYN] Cannot prepare the effect chain at %u Hz: %s reported '%s'. "
                     "Output stays silent.\n",
                     s->bridge->failed_rate(), dsp::to_string(stage), chain.status(stage).error);
        break;
    }
    }
    s->last_service = result;
    update_readiness(*s);
}

void param_changed(void* userdata, std::uint32_t id, const spa_pod* param)
{
    if (id != SPA_PARAM_Format || param == nullptr)
        return;
    // Main loop (stream events other than process), during negotiation and
    // before the stream starts. The streams ask for the graph rate (rate 0
    // in EnumFormat), so the negotiated format may not name it; the graph
    // clock (SPA_IO_Position, set before negotiation) does.
    auto* s = static_cast<Smart*>(userdata);
    spa_audio_info_raw info{};
    std::uint32_t rate = spa_format_audio_raw_parse(param, &info) >= 0 ? info.rate : 0;
    if (rate == 0) {
        if (const spa_io_position* pos = s->position.load(std::memory_order_acquire);
            pos != nullptr && pos->clock.rate.num == 1)
            rate = pos->clock.rate.denom;
    }
    if (rate == 0)
        return;   // unknown: prepared at the first callback, as before
    if (s->bridge->prepared_rate() == rate && s->bridge->is_ready())
        return;   // a resume at the prepared rate: nothing to do (no new generation)
    // If the graph then runs at another rate, the audio thread reports it and
    // the chain is prepared again (rate_mismatch, new generation, R4).
    s->bridge->note_negotiated_rate(rate);
    on_timer(s, 0);   // the regular service path, now instead of at the next tick
}

// The PipeWire server or the transport went away (crash, restart, socket
// closed): the core reports -EPIPE for PW_ID_CORE. Exit with a failure so a
// supervising systemd unit (Restart=on-failure) starts CiAYN again once
// PipeWire is back. WirePlumber routes applications directly meanwhile.
void on_core_error(void* userdata, std::uint32_t id, int /*seq*/, int res, const char* message)
{
    auto* s = static_cast<Smart*>(userdata);
    if (id == PW_ID_CORE && res == -EPIPE) {
        std::fprintf(stderr, "[CiAYN] Lost the connection to the PipeWire server (%s). Exiting "
                             "with failure.\n",
                     message != nullptr ? message : "connection error");
        s->server_lost = true;
        s->had_error = true;
        pw_main_loop_quit(s->loop);
        return;
    }
    std::fprintf(stderr, "[CiAYN] PipeWire error on object %u: %s (%d)\n", id,
                 message != nullptr ? message : "unknown", res);
}

constexpr pw_core_events make_core_events()
{
    pw_core_events e{};
    e.version = PW_VERSION_CORE_EVENTS;
    e.error = on_core_error;
    return e;
}

constexpr pw_core_events core_events = make_core_events();

// Deactivate both streams before destroying either, then destroy capture
// first: its process() triggers the playback stream, so the playback must
// outlive it (same order as PipeWire's module-loopback impl_destroy).
void destroy_streams(Smart& s)
{
    if (s.capture != nullptr)
        pw_stream_set_active(s.capture, false);
    if (s.playback != nullptr)
        pw_stream_set_active(s.playback, false);
    if (s.capture != nullptr)
        pw_stream_destroy(s.capture);
    if (s.playback != nullptr)
        pw_stream_destroy(s.playback);
    s.capture = nullptr;
    s.playback = nullptr;
}

void destroy_connection(Smart& s)
{
    if (s.registry != nullptr) {
        spa_hook_remove(&s.registry_listener);
        pw_proxy_destroy(reinterpret_cast<pw_proxy*>(s.registry));
        s.registry = nullptr;
    }
    if (s.core != nullptr) {
        spa_hook_remove(&s.core_listener);
        pw_core_disconnect(s.core);
        s.core = nullptr;
    }
    if (s.context != nullptr) {
        pw_context_destroy(s.context);
        s.context = nullptr;
    }
    if (s.loop != nullptr) {
        pw_main_loop_destroy(s.loop);
        s.loop = nullptr;
    }
}

void on_signal(void* userdata, int signal_number)
{
    auto* s = static_cast<Smart*>(userdata);
    std::printf("\n[CiAYN] Received signal %d. Shutting down.\n", signal_number);
    pw_main_loop_quit(s->loop);
}

const spa_pod* build_format(spa_pod_builder& builder)
{
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32P;
    info.channels = 2;
    info.rate = 0;   // graph rate: no resampling in the adapter
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    return spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info);
}

void print_counters(const Smart& s)
{
    const auto& c = s.bridge->counters();
    const auto get = [](const std::atomic<std::uint64_t>& v) {
        return static_cast<unsigned long long>(v.load(std::memory_order_relaxed));
    };
    std::printf("[CiAYN] Cycles: %llu total, %llu processed, %llu silent (not ready), "
                "%llu silent (rate mismatch), %llu invalid\n",
                get(c.callbacks), get(c.processed), get(c.not_ready), get(c.rate_mismatch),
                get(c.invalid_duration));
    std::printf("[CiAYN] Buffers: %llu missing input, %llu short input, %llu missing output, "
                "%llu small output, %llu chunked cycles; largest cycle %u frames; "
                "%llu capture cycles without playback\n",
                get(c.missing_input), get(c.short_input), get(c.missing_output),
                get(c.small_output), get(c.chunked), s.bridge->max_observed_frames(),
                get(s.trigger_failures));
}

} // namespace

int run_smart_filter(presets::StartupLoad start, const char* smart_target, control::ControlEndpoint endpoint,
                     std::string control_path)
{
    StereoBridge bridge;   // all DSP memory allocated here
    if (const char* stage = start.config.store(bridge.chain()); stage != nullptr) {
        std::fprintf(stderr, "[CiAYN] Preset '%s' was rejected (%s).\n", start.identity.name.c_str(), stage);
        return 1;
    }
    const std::string preset_text = presets::describe_start(start);

    Smart s;
    s.bridge = &bridge;
    bridge.engage_output_latch();   // silence until R1-R4 (M19)
    s.watchdog_usec = watchdog_usec();
#ifdef CIAYN_TEST_HOOKS
    if (const char* fault = std::getenv("CIAYN_TEST_FAULT"); fault != nullptr) {
        std::printf("[CiAYN] TEST HOOK: fault '%s' injected.\n", fault);
        if (std::strcmp(fault, "prepare-fail") == 0)
            bridge.inject_prepare_failures(1 << 30);
        else if (std::strcmp(fault, "nan-output") == 0)
            bridge.inject_nonfinite_output(0xffffffffU);
        else if (std::strcmp(fault, "block-output") == 0)
            s.fault_block_output = true;
        else if (std::strcmp(fault, "no-notify") == 0)
            s.fault_no_notify = true;
    }
#endif

    s.loop = pw_main_loop_new(nullptr);
    if (s.loop == nullptr) {
        std::fprintf(stderr, "[CiAYN] Failed to create PipeWire main loop.\n");
        return 1;
    }
    pw_loop* loop = pw_main_loop_get_loop(s.loop);
    pw_loop_add_signal(loop, SIGINT, on_signal, &s);
    pw_loop_add_signal(loop, SIGTERM, on_signal, &s);

    // The gate first: without it there is nothing to capture, and the
    // engine must never fall back to another source.
    const gate::EnsureResult gate_state =
        gate::ensure(smart_target != nullptr ? std::optional<std::string>(smart_target) : std::nullopt);
    if (!gate_state.ok) {
        std::fprintf(stderr, "[CiAYN] The gate is not available: %s\n", gate_state.error.c_str());
        pw_main_loop_destroy(s.loop);
        s.loop = nullptr;
        return 1;
    }
    std::printf("[CiAYN] Gate %s (id %u, instance %s).\n", gate_state.created ? "created" : "in place",
                gate_state.id, gate_state.instance.c_str());

    // Capture: the gate's monitor, never anything else (dont-fallback). No
    // link group: it is an ordinary capture stream, not part of the filter.
    pw_properties* capture_props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CLASS, "Stream/Input/Audio",
        PW_KEY_NODE_NAME, kCaptureName,
        PW_KEY_NODE_DESCRIPTION, "CiAYN Audio Enhancer Capture",
        PW_KEY_TARGET_OBJECT, gate::kName,
        PW_KEY_STREAM_CAPTURE_SINK, "true",
        "node.dont-fallback", "true",
        PW_KEY_NODE_PASSIVE, "true",
        // Same scheduling group for both nodes (as module-loopback does), so
        // capture and the triggered playback run in the same graph cycle.
        PW_KEY_NODE_GROUP, kLinkGroup,
        "resample.disable", "true",
        PW_KEY_NODE_VIRTUAL, "true",
        "state.restore-target", "false",
        "state.restore-props", "false",
        "audio.position", "[ FL FR ]",
        nullptr);

    pw_properties* playback_props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CLASS, "Stream/Output/Audio",
        PW_KEY_NODE_NAME, "ciayn-audio-output",
        PW_KEY_NODE_DESCRIPTION, "CiAYN Audio Enhancer Output",
        PW_KEY_NODE_LINK_GROUP, kLinkGroup,
        // Same scheduling group for both nodes (as module-loopback does), so
        // capture and the triggered playback run in the same graph cycle.
        PW_KEY_NODE_GROUP, kLinkGroup,
        "resample.disable", "true",
        PW_KEY_NODE_PASSIVE, "true",
        // No stream.dont-remix: the adapter's channel mixer adapts FL/FR to
        // the output's layout (measured: with dont-remix a MONO device got
        // only FL). For a stereo output the mixer is an identity pass-through.
        // Never restore a remembered target or volume for the output: it
        // must always follow the default sink, at unity gain.
        "state.restore-target", "false",
        "state.restore-props", "false",
        "audio.position", "[ FL FR ]",
        "filter.smart", "true",
        "filter.smart.name", "ciayn-audio",
        nullptr);
    if (smart_target != nullptr)
        pw_properties_set(playback_props, "filter.smart.target", smart_target);

    // An explicit core (instead of pw_stream_new_simple) so that a lost
    // server can be told apart from ordinary stream relinking.
    s.context = pw_context_new(loop, nullptr, 0);
    s.core = s.context != nullptr ? pw_context_connect(s.context, nullptr, 0) : nullptr;
    if (s.core == nullptr) {
        std::fprintf(stderr, "[CiAYN] Cannot connect to the PipeWire server.\n");
        pw_properties_free(capture_props);
        pw_properties_free(playback_props);
        destroy_connection(s);
        return 1;
    }
    pw_core_add_listener(s.core, &s.core_listener, &core_events, &s);
    s.registry = pw_core_get_registry(s.core, PW_VERSION_REGISTRY, 0);
    if (s.registry == nullptr) {
        std::fprintf(stderr, "[CiAYN] Cannot get the PipeWire registry.\n");
        pw_properties_free(capture_props);
        pw_properties_free(playback_props);
        destroy_connection(s);
        return 1;
    }
    pw_registry_add_listener(s.registry, &s.registry_listener, &registry_events, &s);

    s.capture = pw_stream_new(s.core, kCaptureName, capture_props);
    s.playback = pw_stream_new(s.core, "ciayn-audio-output", playback_props);
    if (s.capture == nullptr || s.playback == nullptr) {
        std::fprintf(stderr, "[CiAYN] Failed to create the smart filter streams.\n");
        destroy_streams(s);
        destroy_connection(s);
        return 1;
    }
    pw_stream_add_listener(s.capture, &s.capture_listener, &capture_events, &s);
    pw_stream_add_listener(s.playback, &s.playback_listener, &playback_events, &s);

    std::uint8_t storage[1024];
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, storage, sizeof(storage));
    const spa_pod* capture_params[1] = {build_format(builder)};
    const spa_pod* playback_params[1] = {build_format(builder)};

    const auto flags = static_cast<pw_stream_flags>(
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS);
    // Playback: scheduled only when the capture side triggers it.
    const auto playback_flags = static_cast<pw_stream_flags>(flags | PW_STREAM_FLAG_TRIGGER);
    // Capture: ASYNC, because its buffers are dequeued/queued from the
    // playback process(), not from its own (same scheme as module-loopback).
    // Without ASYNC, capture ran only every other graph cycle (measured).
    const auto capture_flags = static_cast<pw_stream_flags>(flags | PW_STREAM_FLAG_ASYNC);

    // Connect playback first so it is active before capture triggers it.
    if (pw_stream_connect(s.playback, PW_DIRECTION_OUTPUT, PW_ID_ANY, playback_flags,
                          playback_params, 1) < 0
        || pw_stream_connect(s.capture, PW_DIRECTION_INPUT, PW_ID_ANY, capture_flags,
                             capture_params, 1) < 0) {
        std::fprintf(stderr, "[CiAYN] Failed to connect the smart filter streams.\n");
        destroy_streams(s);
        destroy_connection(s);
        return 1;
    }

    s.timer = pw_loop_add_timer(loop, on_timer, &s);
    timespec interval{};
    interval.tv_nsec = 50'000'000;
    if (s.timer == nullptr || pw_loop_update_timer(loop, s.timer, &interval, &interval, false) < 0) {
        std::fprintf(stderr, "[CiAYN] Failed to start the service timer.\n");
        destroy_streams(s);
        destroy_connection(s);
        return 1;
    }

    std::optional<ControlHost> control;
    if (endpoint.is_open()) {
        control.emplace(loop, bridge, start.identity, start.report, std::move(start.preset_dir), start.dir, "smart",
                        std::move(endpoint), std::move(control_path));
        s.control = &*control;
    }

    std::printf("CiAYN Audio Enhancer (WirePlumber smart filter, gate topology)\n"
                "  gate (main node):  ciayn-audio-sink     [Audio/Sink, lingering, FL FR]\n"
                "  capture stream:    ciayn-audio-capture  [gate monitor]\n"
                "  output stream:     ciayn-audio-output   [Stream/Output/Audio]\n"
                "  link group:        %s, filter.smart = true\n"
                "  target:            %s\n"
                "  preset:            %s\n"
                "  The default output device is not changed.\n"
                "Press Ctrl+C to stop; applications then stay in the gate (silent) until\n"
                "routing is disabled (ciayn-routing disable).\n",
                kLinkGroup, smart_target != nullptr ? smart_target : "default output (follows it)",
                preset_text.c_str());

    pw_main_loop_run(s.loop);
    sd_notify("STOPPING=1");

    // Control first (tickets cancelled, design worker joined, socket
    // removed), then processing, then the streams.
    if (control) {
        control->shutdown();
        s.control = nullptr;
    }
    const bool quiet_now = bridge.stop();
    destroy_streams(s);
    print_counters(s);
    std::printf("[CiAYN] Shutdown complete (callbacks in flight at stop: %s, after stream "
                "destruction: %u).\n",
                quiet_now ? "none" : "one", bridge.in_flight());
    if (s.server_lost)
        std::printf("[CiAYN] Exiting with status 1 (PipeWire server lost).\n");
    control.reset();   // its loop sources go before the loop
    destroy_connection(s);
    return s.had_error ? 1 : 0;
}

} // namespace ciayn::app
