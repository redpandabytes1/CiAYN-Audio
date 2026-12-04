
#include <pipewire/pipewire.h>
#include <pipewire/filter.h>

#include <spa/node/io.h>

#include <csignal>
#include <cstdio>
#include <cstring>

struct Port {};

struct AppData {
    pw_main_loop* loop = nullptr;
    pw_filter* filter = nullptr;

    Port* input_port = nullptr;
    Port* output_port = nullptr;
};

// Real-time audio processing callback.
// This function performs no allocation, locking or file I/O.
static void on_process(
    void* userdata,
    spa_io_position* position)
{
    auto* data = static_cast<AppData*>(userdata);

    if (data == nullptr || position == nullptr)
        return;

    const uint32_t n_samples = position->clock.duration;

    float* input = static_cast<float*>(
        pw_filter_get_dsp_buffer(data->input_port, n_samples)
    );

    float* output = static_cast<float*>(
        pw_filter_get_dsp_buffer(data->output_port, n_samples)
    );

    if (input == nullptr || output == nullptr)
        return;

    std::memcpy(
        output,
        input,
        n_samples * sizeof(float)
    );
}

// PipeWire filter event configuration.
static const pw_filter_events filter_events = {
    .version = PW_VERSION_FILTER_EVENTS,
    .process = on_process
};

// Handle Ctrl+C and termination signals.
static void on_signal(void* userdata, int signal_number)
{
    auto* data = static_cast<AppData*>(userdata);

    std::printf("\nReceived signal %d. Shutting down.\n",
                signal_number);

    pw_main_loop_quit(data->loop);
}

int main(int argc, char* argv[])
{
    AppData data;

    pw_init(&argc, &argv);

    data.loop = pw_main_loop_new(nullptr);

    if (data.loop == nullptr) {
        std::fprintf(stderr, "Failed to create PipeWire main loop.\n");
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
            PW_KEY_NODE_DESCRIPTION, "CiAYN Audio - Passthrough Probe",
            nullptr
        ),
        &filter_events,
        &data
    );

    if (data.filter == nullptr) {
        std::fprintf(stderr, "Failed to create PipeWire filter.\n");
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

    if (data.input_port == nullptr || data.output_port == nullptr) {
        std::fprintf(stderr, "Failed to create filter ports.\n");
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

        std::fprintf(stderr, "Failed to connect PipeWire filter.\n");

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
    std::printf("Status:      running\n");
    std::printf("\nPress Ctrl+C to stop.\n");

    pw_main_loop_run(data.loop);

    pw_filter_destroy(data.filter);
    pw_main_loop_destroy(data.loop);

    pw_deinit();

    return 0;
}
