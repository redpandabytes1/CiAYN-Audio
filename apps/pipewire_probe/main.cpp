// SPDX-License-Identifier: GPL-3.0-or-later
#include <pipewire/pipewire.h>

#include <cstdio>

int main(int argc, char* argv[])
{
    pw_init(&argc, &argv);

    std::printf("========================================\n");
    std::printf("       CiAYN Audio - System Probe\n");
    std::printf("========================================\n");

    std::printf("PipeWire header version:  %s\n",
                pw_get_headers_version());

    std::printf("PipeWire library version: %s\n",
                pw_get_library_version());

    std::printf("========================================\n");
    std::printf("PipeWire integration probe completed.\n");

    pw_deinit();

    return 0;
}
