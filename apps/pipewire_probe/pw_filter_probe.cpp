// SPDX-License-Identifier: GPL-3.0-or-later

#include <pipewire/pipewire.h>
#include <pipewire/filter.h>

#include <spa/node/io.h>

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

struct Port {};

struct AppData {
    pw_main_loop* loop = nullptr;
    pw_filter* filter = nullptr;

    Port* input_port = nullptr;
    Port* output_port = nullptr;

    // Set by on_state_changed() on PW_FILTER_STATE_ERROR.
    // Written and read only on the main loop thread.
    bool had_error = false;
};

// Real-time processing callback.
// No allocation, locks, file I/O or blocking operations.
static void on_process(
    void* userdata,
    spa_io_position* position)
{
    auto* data = static_cast<AppData*>(userdata);

    if (data == nullptr || position == nullptr)
        return;

    // PipeWire provides duration as uint64_t, whereas
    // pw_filter_get_dsp_buffer accepts a uint32_t sample count.
    const std::uint64_t duration = position->clock.duration;

    if (duration == 0 ||
        duration > std::numeric_limits<std::uint32_t>::max()) {
        return;
    }

    const auto n_samples = static_cast<std::uint32_t>(duration);

    // Obtain output first so that we can always produce silence
    // when an input buffer is unavailable.
    float* output = static_cast<float*>(
        pw_filter_get_dsp_buffer(data->output_port, n_samples)
    );

    if (output == nullptr)
        return;

    float* input = static_cast<float*>(
        pw_filter_get_dsp_buffer(data->input_port, n_samples)
    );

    if (input == nullptr) {
        // Never leave stale audio in the output buffer.
        std::memset(
            output,
            0,
            static_cast<std::size_t>(n_samples) * sizeof(float)
        );
        return;
    }

    // Passthrough: output samples = input samples.
    std::memcpy(
        output,
        input,
        static_cast<std::size_t>(n_samples) * sizeof(float)
    );
}

// Called when the PipeWire filter changes state.
// This callback runs on the main loop, not the RT process callback.
static void on_state_changed(
    void* userdata,
    [[maybe_unused]] enum pw_filter_state old_state,
    enum pw_filter_state state,
    const char* error)
{
    auto* data = static_cast<AppData*>(userdata);

    if (state == PW_FILTER_STATE_ERROR) {
        std::fprintf(
            stderr,
            "[CiAYN] PipeWire filter error: %s\n",
            error != nullptr ? error : "Unknown error"
        );

        // A filter in the error state will not recover on its own:
        // stop the main loop so main() can clean up and exit non-zero.
        data->had_error = true;
        pw_main_loop_quit(data->loop);
        return;
    }

    std::printf(
        "[CiAYN] PipeWire filter state: %s\n",
        pw_filter_state_as_string(state)
    );
}

// PipeWire filter events.
// Value-initialise every member (unused callbacks become nullptr),
// then set only the ones we handle. Evaluated at compile time.
static constexpr pw_filter_events make_filter_events()
{
    pw_filter_events events{};
    events.version = PW_VERSION_FILTER_EVENTS;
    events.state_changed = on_state_changed;
    events.process = on_process;
    return events;
}

static constexpr pw_filter_events filter_events = make_filter_events();

// Handle Ctrl+C and termination signals.
static void on_signal(void* userdata, int signal_number)
{
    auto* data = static_cast<AppData*>(userdata);

    std::printf(
        "\n[CiAYN] Received signal %d. Shutting down.\n",
        signal_number
    );

    pw_main_loop_quit(data->loop);
}

int main(int argc, char* argv[])
{
    AppData data;

    pw_init(&argc, &argv);

    data.loop = pw_main_loop_new(nullptr);

    if (data.loop == nullptr) {
        std::fprintf(
            stderr,
            "Failed to create PipeWire main loop.\n"
        );
        pw_deinit();
        return 1;
    }

    pw_loop_add_signal(
        pw_main_loop_get_loop(data.loop),
        SIGINT,
        on_signal,
        &data
    );

    pw_loop_add_signal(
        pw_main_loop_get_loop(data.loop),
        SIGTERM,
        on_signal,
        &data
    );

    data.filter = pw_filter_new_simple(
        pw_main_loop_get_loop(data.loop),
        "ciayn-filter",
        pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, "Filter",
            PW_KEY_MEDIA_ROLE, "DSP",
            PW_KEY_NODE_DESCRIPTION,
            "CiAYN Audio - Passthrough Probe",
            nullptr
        ),
        &filter_events,
        &data
    );

    if (data.filter == nullptr) {
        std::fprintf(
            stderr,
            "Failed to create PipeWire filter.\n"
        );
        pw_main_loop_destroy(data.loop);
        pw_deinit();
        return 1;
    }

    data.input_port = static_cast<Port*>(
        pw_filter_add_port(
            data.filter,
            PW_DIRECTION_INPUT,
            PW_FILTER_PORT_FLAG_MAP_BUFFERS,
            sizeof(Port),
            pw_properties_new(
                PW_KEY_FORMAT_DSP, "32 bit float mono audio",
                PW_KEY_PORT_NAME, "input",
                nullptr
            ),
            nullptr,
            0
        )
    );

    data.output_port = static_cast<Port*>(
        pw_filter_add_port(
            data.filter,
            PW_DIRECTION_OUTPUT,
            PW_FILTER_PORT_FLAG_MAP_BUFFERS,
            sizeof(Port),
            pw_properties_new(
                PW_KEY_FORMAT_DSP, "32 bit float mono audio",
                PW_KEY_PORT_NAME, "output",
                nullptr
            ),
            nullptr,
            0
        )
    );

    if (data.input_port == nullptr ||
        data.output_port == nullptr) {

        std::fprintf(
            stderr,
            "Failed to create filter ports.\n"
        );

        pw_filter_destroy(data.filter);
        pw_main_loop_destroy(data.loop);
        pw_deinit();

        return 1;
    }

    if (pw_filter_connect(
            data.filter,
            PW_FILTER_FLAG_RT_PROCESS,
            nullptr,
            0
        ) < 0) {

        std::fprintf(
            stderr,
            "Failed to connect PipeWire filter.\n"
        );

        pw_filter_destroy(data.filter);
        pw_main_loop_destroy(data.loop);
        pw_deinit();

        return 1;
    }

    std::printf("\n========================================\n");
    std::printf("       CiAYN Audio - Filter Probe\n");
    std::printf("========================================\n");
    std::printf("Filter name: ciayn-filter\n");
    std::printf("Input port:  input (mono float32)\n");
    std::printf("Output port: output (mono float32)\n");
    std::printf("Processing:  passthrough\n");
    std::printf("Waiting for PipeWire state...\n");
    std::printf("\nPress Ctrl+C to stop.\n");

    pw_main_loop_run(data.loop);

    pw_filter_destroy(data.filter);
    pw_main_loop_destroy(data.loop);

    pw_deinit();

    if (data.had_error) {
        std::fprintf(
            stderr,
            "[CiAYN] Exiting after PipeWire filter error.\n"
        );
        return 1;
    }

    return 0;
}
