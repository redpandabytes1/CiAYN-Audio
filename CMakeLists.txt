# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.24)

project(CiAYN_Audio
    VERSION 1.2.0
    DESCRIPTION "Independent, real-time audio enhancement application"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)
include(GNUInstallDirs)

# ------------------------------------------
# Build options
# ------------------------------------------

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(CIAYN_BUILD_PIPEWIRE_DEFAULT ON)
else()
    set(CIAYN_BUILD_PIPEWIRE_DEFAULT OFF)
endif()

option(CIAYN_BUILD_PIPEWIRE
    "Build the native PipeWire backend prototypes (Linux only)"
    ${CIAYN_BUILD_PIPEWIRE_DEFAULT}
)

message(STATUS "CiAYN: PipeWire backend: ${CIAYN_BUILD_PIPEWIRE}")

option(CIAYN_BUILD_GUI
    "Build the Qt6/QML desktop GUI (ciayn-audio-gui); requires Qt 6.5+"
    OFF
)

message(STATUS "CiAYN: Qt GUI: ${CIAYN_BUILD_GUI}")

# Fault injection for the live safety tests (M19): CIAYN_TEST_FAULT in the
# engine. Never for installed builds (ciayn-install refuses them).
option(CIAYN_TEST_HOOKS
    "Build test-only fault injection into ciayn-audio (never install)"
    OFF
)

message(STATUS "CiAYN: test hooks: ${CIAYN_TEST_HOOKS}")

set(CIAYN_SANITIZE "" CACHE STRING
    "Sanitizer build: empty, 'address' (ASan+UBSan) or 'thread' (TSan)")

if(CIAYN_SANITIZE STREQUAL "address")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
                        -fno-sanitize-recover=all)
    add_link_options(-fsanitize=address,undefined)
elseif(CIAYN_SANITIZE STREQUAL "thread")
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
elseif(NOT CIAYN_SANITIZE STREQUAL "")
    message(FATAL_ERROR "CIAYN_SANITIZE must be empty, 'address' or 'thread'")
endif()

message(STATUS "CiAYN: sanitizer: '${CIAYN_SANITIZE}'")

# ------------------------------------------
# Common compiler warnings
# ------------------------------------------

function(ciayn_enable_warnings target)
    if(MSVC)
        target_compile_options(${target}
            PRIVATE
                /W4
                /permissive-
        )
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target}
            PRIVATE
                -Wall
                -Wextra
                -Wpedantic
        )
    endif()
endfunction()

# ------------------------------------------
# Independent DSP core
# ------------------------------------------

add_library(ciayn_dsp_core STATIC
    src/dsp/fir_design.cpp
    src/dsp/fir_equalizer.cpp
    src/dsp/master_limiter.cpp
    src/dsp/differential_surround.cpp
    src/dsp/reverb_analysis.cpp
    src/dsp/stereo_reverb.cpp
    src/dsp/clarity_enhancer.cpp
    src/dsp/audio_processor_chain.cpp
    src/dsp/effect_chain.cpp
)

target_include_directories(ciayn_dsp_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_features(ciayn_dsp_core
    PUBLIC
        cxx_std_20
)

ciayn_enable_warnings(ciayn_dsp_core)

# ------------------------------------------
# PipeWire backend prototypes (optional)
# ------------------------------------------

# ------------------------------------------
# PipeWire-independent backend bridge
# (built in every configuration so it is unit-tested everywhere)
# ------------------------------------------

add_library(ciayn_backend STATIC
    src/backend/stereo_bridge.cpp
)

target_link_libraries(ciayn_backend
    PUBLIC
        ciayn_dsp_core
)

ciayn_enable_warnings(ciayn_backend)

# ------------------------------------------
# Runtime control API (M15): POSIX + C++ standard library only, no Qt,
# no PipeWire. Built in every configuration so it is unit-tested everywhere.
# ------------------------------------------

add_library(ciayn_control STATIC
    src/control/json.cpp
    src/control/secure_dir.cpp
    src/control/safe_file.cpp
    src/control/event_loop.cpp
    src/control/control_server.cpp
    src/control/parameters.cpp
    src/control/param_json.cpp
    src/control/eq_designer.cpp
    src/control/live_controller.cpp
    src/control/protocol.cpp
)

find_package(Threads REQUIRED)

target_link_libraries(ciayn_control
    PUBLIC
        ciayn_backend
        Threads::Threads
)

target_compile_definitions(ciayn_control PRIVATE CIAYN_ENGINE_VERSION="${PROJECT_VERSION}")

ciayn_enable_warnings(ciayn_control)

# User presets (M17): file format, storage, startup resolution. Qt-free;
# used by the engine (startup), the tools and the GUI.
add_library(ciayn_presets STATIC
    src/presets/backup.cpp
    src/presets/digest.cpp
    src/presets/preset_file.cpp
    src/presets/preset_store.cpp
    src/presets/probe.cpp
    src/presets/restore.cpp
    src/presets/startup.cpp
    src/presets/transfer.cpp
)

target_link_libraries(ciayn_presets
    PUBLIC
        ciayn_control
)

target_compile_definitions(ciayn_presets PRIVATE CIAYN_ENGINE_VERSION="${PROJECT_VERSION}")

ciayn_enable_warnings(ciayn_presets)

# The engine libraries must never depend on Qt.
foreach(_ciayn_engine_lib ciayn_dsp_core ciayn_backend ciayn_control ciayn_presets)
    get_target_property(_ciayn_libs ${_ciayn_engine_lib} LINK_LIBRARIES)
    if(_ciayn_libs AND _ciayn_libs MATCHES "Qt[0-9]*::")
        message(FATAL_ERROR "${_ciayn_engine_lib} must not link Qt (${_ciayn_libs})")
    endif()
endforeach()

# Preset description tool (offline EffectChain -> JSON); engine libraries
# only (no Qt, no PipeWire), used by tools/ciayn-routing `preset-info` and
# the GUI's effect pages. --values uses the runtime-control registry.
add_executable(ciayn-preset-info
    apps/preset_info/main.cpp
)

target_link_libraries(ciayn-preset-info
    PRIVATE
        ciayn_control
)

ciayn_enable_warnings(ciayn-preset-info)
target_compile_definitions(ciayn-preset-info PRIVATE CIAYN_VERSION="${PROJECT_VERSION}")

set_target_properties(ciayn-preset-info PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# User preset manager (M17): list / show / validate / save / update /
# rename / duplicate / delete / startup. Engine libraries only (no Qt, no
# PipeWire); used by tools/ciayn-ctl and on its own.
add_executable(ciayn-presets
    apps/presets_cli/main.cpp
)

target_link_libraries(ciayn-presets
    PRIVATE
        ciayn_presets
)

ciayn_enable_warnings(ciayn-presets)
target_compile_definitions(ciayn-presets PRIVATE CIAYN_VERSION="${PROJECT_VERSION}")

set_target_properties(ciayn-presets PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# Control simulator (M15): the full control stack with a simulated audio
# thread instead of PipeWire; used by the ciayn-ctl tests.
add_executable(ciayn-control-sim
    apps/control_sim/main.cpp
)

target_link_libraries(ciayn-control-sim
    PRIVATE
        ciayn_presets
)

ciayn_enable_warnings(ciayn-control-sim)

set_target_properties(ciayn-control-sim PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# Qt6/QML desktop GUI (optional; DSP-only builds never need Qt)
if(CIAYN_BUILD_GUI)
    add_subdirectory(apps/gui)
endif()

if(CIAYN_BUILD_PIPEWIRE)
    find_package(PkgConfig REQUIRED)

    pkg_check_modules(PIPEWIRE
        REQUIRED
        IMPORTED_TARGET
        libpipewire-0.3
    )

    # Original PipeWire version probe

    add_executable(ciayn_pipewire_probe
        apps/pipewire_probe/main.cpp
    )

    target_link_libraries(ciayn_pipewire_probe
        PRIVATE
            PkgConfig::PIPEWIRE
    )

    ciayn_enable_warnings(ciayn_pipewire_probe)

    set_target_properties(ciayn_pipewire_probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )

    # Native PipeWire filter

    add_executable(ciayn_pw_filter
        apps/pipewire_probe/pw_filter_probe.cpp
    )

    target_link_libraries(ciayn_pw_filter
        PRIVATE
            PkgConfig::PIPEWIRE
    )

    ciayn_enable_warnings(ciayn_pw_filter)

    set_target_properties(ciayn_pw_filter PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )

    # CiAYN Audio application: native stereo pw_filter + EffectChain

    add_executable(ciayn-audio
        apps/ciayn_pipewire/main.cpp
        apps/ciayn_pipewire/smart_filter.cpp
        apps/ciayn_pipewire/gate.cpp
        apps/ciayn_pipewire/gate_model.cpp
        apps/ciayn_pipewire/readiness.cpp
        apps/ciayn_pipewire/sd_notify.cpp
        apps/ciayn_pipewire/instance_lock.cpp
        apps/ciayn_pipewire/control_host.cpp
    )

    target_link_libraries(ciayn-audio
        PRIVATE
            ciayn_presets
            PkgConfig::PIPEWIRE
    )

    ciayn_enable_warnings(ciayn-audio)
    target_compile_definitions(ciayn-audio PRIVATE CIAYN_VERSION="${PROJECT_VERSION}")

    if(CIAYN_TEST_HOOKS)
        target_compile_definitions(ciayn-audio PRIVATE CIAYN_TEST_HOOKS=1)
    endif()

    set_target_properties(ciayn-audio PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
endif()

# ------------------------------------------
# Installation (M19): production targets only. Normally run through
# tools/ciayn-install, which installs into a versioned user-local tree
# (~/.local/lib/ciayn/versions/<id>) and refuses CIAYN_TEST_HOOKS builds.
# Test executables, probes and ciayn-control-sim are never installed.
# ------------------------------------------

foreach(flag CIAYN_TEST_HOOKS CIAYN_BUILD_GUI CIAYN_BUILD_PIPEWIRE)
    if(${flag})
        set(${flag}_JSON true)
    else()
        set(${flag}_JSON false)
    endif()
endforeach()
configure_file(packaging/build-info.json.in
    ${CMAKE_BINARY_DIR}/ciayn-build-info.json @ONLY)

install(TARGETS ciayn-presets ciayn-preset-info
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(CIAYN_BUILD_PIPEWIRE)
    install(TARGETS ciayn-audio RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
install(PROGRAMS tools/ciayn-routing tools/ciayn-ctl tools/ciayn-doctor tools/ciayn-install
    DESTINATION ${CMAKE_INSTALL_BINDIR})

# The build tree mirrors the install layout for the routing helper, so that
# build/bin/ciayn-audio-gui finds bin/ciayn-routing next to itself (as in the
# install tree) and the helper finds its gate guard files and build info under
# share/ciayn-audio. No absolute source path is compiled into any binary.
# Qt's rcc also records file modification times of the (generated) QML
# resources; with SOURCE_DATE_EPOCH set in the build environment (as
# scripts/make-release.sh does) builds of the same commit in different
# directories are byte-identical. Without it only ciayn-audio-gui differs.
configure_file(tools/ciayn-routing ${CMAKE_BINARY_DIR}/bin/ciayn-routing COPYONLY)
configure_file(packaging/wireplumber/90-ciayn-gate-guard.conf
    ${CMAKE_BINARY_DIR}/share/ciayn-audio/wireplumber/90-ciayn-gate-guard.conf COPYONLY)
configure_file(packaging/wireplumber/ciayn/gate-guard.lua
    ${CMAKE_BINARY_DIR}/share/ciayn-audio/wireplumber/ciayn/gate-guard.lua COPYONLY)
configure_file(${CMAKE_BINARY_DIR}/ciayn-build-info.json
    ${CMAKE_BINARY_DIR}/share/ciayn-audio/build-info.json COPYONLY)
install(FILES packaging/wireplumber/90-ciayn-gate-guard.conf
    DESTINATION ${CMAKE_INSTALL_DATADIR}/ciayn-audio/wireplumber)
install(FILES packaging/wireplumber/ciayn/gate-guard.lua
    DESTINATION ${CMAKE_INSTALL_DATADIR}/ciayn-audio/wireplumber/ciayn)
install(FILES ${CMAKE_BINARY_DIR}/ciayn-build-info.json
    DESTINATION ${CMAKE_INSTALL_DATADIR}/ciayn-audio
    RENAME build-info.json)
install(FILES packaging/desktop/ciayn-audio.desktop.in
    DESTINATION ${CMAKE_INSTALL_DATADIR}/ciayn-audio)
install(FILES packaging/icons/ciayn-audio.svg
    DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)

# ------------------------------------------
# DSP core tests
# ------------------------------------------

if(BUILD_TESTING)
    function(ciayn_add_unit_test name source)
        add_executable(${name}
            ${source}
        )

        target_link_libraries(${name}
            PRIVATE
                ciayn_dsp_core
        )

        ciayn_enable_warnings(${name})

        set_target_properties(${name} PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        )

        add_test(
            NAME ${name}
            COMMAND ${name}
        )
    endfunction()

    ciayn_add_unit_test(ciayn_dsp_core_test
        tests/unit/dsp_core_test.cpp
    )

    ciayn_add_unit_test(ciayn_linear_smoother_test
        tests/unit/linear_smoother_test.cpp
    )

    ciayn_add_unit_test(ciayn_gain_processor_test
        tests/unit/gain_processor_test.cpp
    )

    ciayn_add_unit_test(ciayn_fir_design_test
        tests/unit/fir_design_test.cpp
    )

    ciayn_add_unit_test(ciayn_fir_equalizer_test
        tests/unit/fir_equalizer_test.cpp
    )

    ciayn_add_unit_test(ciayn_master_limiter_test
        tests/unit/master_limiter_test.cpp
    )

    ciayn_add_unit_test(ciayn_differential_surround_test
        tests/unit/differential_surround_test.cpp
    )

    ciayn_add_unit_test(ciayn_stereo_reverb_test
        tests/unit/stereo_reverb_test.cpp
    )

    ciayn_add_unit_test(ciayn_clarity_enhancer_test
        tests/unit/clarity_enhancer_test.cpp
    )

    ciayn_add_unit_test(ciayn_audio_processor_chain_test
        tests/unit/audio_processor_chain_test.cpp
    )

    ciayn_add_unit_test(ciayn_effect_chain_test
        tests/unit/effect_chain_test.cpp
    )

    # v1.1 effect switches (live stage ON/OFF).
    ciayn_add_unit_test(ciayn_stage_switch_test tests/unit/stage_switch_test.cpp)
    target_link_libraries(ciayn_stage_switch_test PRIVATE ciayn_backend)

    ciayn_add_unit_test(ciayn_stereo_bridge_test
        tests/unit/stereo_bridge_test.cpp
    )

    target_link_libraries(ciayn_stereo_bridge_test
        PRIVATE
            ciayn_backend
    )

    # Output latch / readiness R4 (M19).
    ciayn_add_unit_test(ciayn_output_latch_test tests/unit/output_latch_test.cpp)
    target_link_libraries(ciayn_output_latch_test PRIVATE ciayn_backend)

    # ---- runtime control (M15) ----
    function(ciayn_add_control_test name source)
        ciayn_add_unit_test(${name} ${source})
        target_link_libraries(${name} PRIVATE ciayn_control)
    endfunction()

    ciayn_add_control_test(ciayn_spsc_queue_test tests/unit/spsc_queue_test.cpp)
    ciayn_add_control_test(ciayn_json_test tests/unit/json_test.cpp)
    ciayn_add_control_test(ciayn_secure_dir_test tests/unit/secure_dir_test.cpp)
    ciayn_add_control_test(ciayn_control_server_test tests/unit/control_server_test.cpp)
    ciayn_add_unit_test(ciayn_live_update_test tests/unit/live_update_test.cpp)
    ciayn_add_control_test(ciayn_ticket_lifecycle_test tests/unit/ticket_lifecycle_test.cpp)
    ciayn_add_control_test(ciayn_fir_slot_test tests/unit/fir_slot_test.cpp)
    ciayn_add_control_test(ciayn_parameter_registry_test tests/unit/parameter_registry_test.cpp)
    ciayn_add_control_test(ciayn_protocol_test tests/unit/protocol_test.cpp)
    ciayn_add_control_test(ciayn_effect_controls_test tests/unit/effect_controls_test.cpp)
    ciayn_add_control_test(ciayn_combination_matrix_test tests/unit/combination_matrix_test.cpp)
    ciayn_add_control_test(ciayn_v12_ranges_test tests/unit/v12_ranges_test.cpp)   # 1.2: dry 0-2, width 0-5
    ciayn_add_control_test(ciayn_protection_switch_test tests/unit/protection_switch_test.cpp)   # 1.2: limiter fades last
    ciayn_add_control_test(ciayn_control_stress_test tests/unit/control_stress_test.cpp)
    ciayn_add_control_test(ciayn_load_config_test tests/unit/load_config_test.cpp)
    target_link_libraries(ciayn_load_config_test PRIVATE ciayn_presets)   # M18 probe tests

    # ---- gate model (M19) ----
    ciayn_add_unit_test(ciayn_gate_model_test tests/unit/gate_model_test.cpp)
    target_sources(ciayn_gate_model_test PRIVATE apps/ciayn_pipewire/gate_model.cpp)
    ciayn_add_unit_test(ciayn_readiness_test tests/unit/readiness_test.cpp)
    target_sources(ciayn_readiness_test PRIVATE apps/ciayn_pipewire/readiness.cpp apps/ciayn_pipewire/gate_model.cpp)
    ciayn_add_unit_test(ciayn_sd_notify_test tests/unit/sd_notify_test.cpp)
    target_sources(ciayn_sd_notify_test PRIVATE apps/ciayn_pipewire/sd_notify.cpp)

    # ---- user presets (M17) ----
    function(ciayn_add_presets_test name source)
        ciayn_add_unit_test(${name} ${source})
        target_link_libraries(${name} PRIVATE ciayn_presets)
    endfunction()

    ciayn_add_presets_test(ciayn_backup_test tests/unit/backup_test.cpp)
    ciayn_add_presets_test(ciayn_digest_test tests/unit/digest_test.cpp)
    ciayn_add_presets_test(ciayn_preset_file_test tests/unit/preset_file_test.cpp)
    ciayn_add_presets_test(ciayn_restore_test tests/unit/restore_test.cpp)
    ciayn_add_presets_test(ciayn_transfer_test tests/unit/transfer_test.cpp)
    ciayn_add_presets_test(ciayn_preset_store_test tests/unit/preset_store_test.cpp)

    # Routing control tool (install/uninstall in a fake HOME, graph checks).
    find_package(Python3 COMPONENTS Interpreter)

    if(Python3_Interpreter_FOUND)
        add_test(
            NAME ciayn_routing_tool_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/ciayn_routing_test.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/ciayn-routing
        )

        # Gate guard files (M19): install / upgrade / replace / uninstall.
        add_test(
            NAME ciayn_guard_lifecycle_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/guard_lifecycle_test.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/ciayn-routing
                ${CMAKE_CURRENT_SOURCE_DIR}/packaging/wireplumber
        )

        # Installer (M19): versioned user-local install, upgrade, rollback,
        # uninstall in a temporary HOME (uses this build's cmake --install).
        # Only PipeWire builds are installable (the installer refuses a build
        # without the engine), so the test needs one.
        if(CIAYN_BUILD_PIPEWIRE)
            add_test(
                NAME ciayn_install_test
                COMMAND Python3::Interpreter -I
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/ciayn_install_test.py
                    ${CMAKE_CURRENT_SOURCE_DIR}/tools/ciayn-install
                    ${CMAKE_BINARY_DIR}
            )
        endif()

        # Reproducible binaries (1.0.0): no installed executable may embed the
        # source or build directory (two builds of one commit must be equal).
        # Checked for the build types without debug info (Release, the type
        # the release script and the installation use, MinSizeRel, none):
        # Debug / RelWithDebInfo binaries carry absolute source paths in their
        # DWARF data by design, so that debuggers find the sources.
        if(NOT CMAKE_BUILD_TYPE MATCHES "^(Debug|RelWithDebInfo)$")
        set(ciayn_installed_binaries $<TARGET_FILE:ciayn-presets> $<TARGET_FILE:ciayn-preset-info>)
        if(CIAYN_BUILD_PIPEWIRE)
            list(APPEND ciayn_installed_binaries $<TARGET_FILE:ciayn-audio>)
        endif()
        if(CIAYN_BUILD_GUI)
            list(APPEND ciayn_installed_binaries $<TARGET_FILE:ciayn-audio-gui>)
        endif()
        add_test(
            NAME ciayn_no_build_paths_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/no_build_paths_test.py
                ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_BINARY_DIR}
                ${ciayn_installed_binaries}
        )
        endif()

        # Doctor (M19): read-only diagnosis.
        add_test(
            NAME ciayn_doctor_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/ciayn_doctor_test.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools
                ${CMAKE_CURRENT_SOURCE_DIR}/packaging/wireplumber
        )

        add_test(
            NAME ciayn_preset_info_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/preset_info_test.py
                $<TARGET_FILE:ciayn-preset-info>
        )

        # User presets (M17): ciayn-presets and simulator start-up.
        add_test(
            NAME ciayn_presets_tool_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/ciayn_presets_test.py
                $<TARGET_FILE:ciayn-presets>
                $<TARGET_FILE:ciayn-control-sim>
        )

        # Bit-exact comparison with CiAYN 1.0.0 (test only, never installed):
        # ciayn_render renders through the effect chain; the same source
        # builds against the v1.0.0 tree (CIAYN_V100_RENDER).
        add_executable(ciayn_render tests/tools/ciayn_render.cpp)
        target_link_libraries(ciayn_render PRIVATE ciayn_control)
        set_target_properties(ciayn_render PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
        # CPU measurement (test only, never installed; not a CTest).
        add_executable(ciayn_bench tests/tools/ciayn_bench.cpp)
        target_link_libraries(ciayn_bench PRIVATE ciayn_control)
        set_target_properties(ciayn_bench PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
        set(CIAYN_V100_RENDER "" CACHE FILEPATH "ciayn_render built from CiAYN 1.0.0, for the bit-exact comparison")
        add_test(
            NAME ciayn_v10_render_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/v10_render_compare.py
                $<TARGET_FILE:ciayn_render>
                "${CIAYN_V100_RENDER}"
        )
        set_tests_properties(ciayn_v10_render_test PROPERTIES TIMEOUT 600)

        # v1.1 against real CiAYN 1.0.0 preset files (tests/fixtures/v1.0);
        # with CIAYN_V100_PRESETS_TOOL (a ciayn-presets 1.0.0 binary) also
        # the rollback case: 1.0.0 against a schema-2 library.
        set(CIAYN_V100_PRESETS_TOOL "" CACHE FILEPATH "ciayn-presets 1.0.0, for the rollback compatibility test")
        add_test(
            NAME ciayn_v10_compat_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/v10_compat_test.py
                $<TARGET_FILE:ciayn-presets>
                "${CIAYN_V100_PRESETS_TOOL}"
        )

        # v1.2 against CiAYN 1.1.0 (only reverb.dry and surround.width ranges
        # widened): every v1.1 configuration renders byte-identically
        # (CIAYN_V110_RENDER: ciayn_render built from the v1.1.0 tree), and
        # real 1.1.0 preset files (tests/fixtures/v1.1) keep their values;
        # with CIAYN_V110_PRESETS_TOOL also the rollback case (1.1.0 against
        # a schema-3 library).
        set(CIAYN_V110_RENDER "" CACHE FILEPATH "ciayn_render built from CiAYN 1.1.0, for the bit-exact comparison")
        add_test(
            NAME ciayn_v11_render_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/v11_render_compare.py
                $<TARGET_FILE:ciayn_render>
                "${CIAYN_V110_RENDER}"
        )
        set_tests_properties(ciayn_v11_render_test PROPERTIES TIMEOUT 600)
        set(CIAYN_V110_PRESETS_TOOL "" CACHE FILEPATH "ciayn-presets 1.1.0, for the rollback compatibility test")
        add_test(
            NAME ciayn_v11_compat_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/v11_compat_test.py
                $<TARGET_FILE:ciayn-presets>
                "${CIAYN_V110_PRESETS_TOOL}"
        )

        # Protocol v1 + ciayn-ctl against the control simulator (no PipeWire).
        add_test(
            NAME ciayn_ctl_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/ciayn_ctl_test.py
                $<TARGET_FILE:ciayn-control-sim>
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/ciayn-ctl
                $<TARGET_FILE:ciayn-presets>
        )

        # M20 real-device tools: approval gate, sink allow-list, rate rule,
        # data-tree diffs, preflight blockers (no PipeWire, nothing real).
        add_test(
            NAME ciayn_m20_tools_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/m20_tools_test.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/real
        )
    endif()
endif()
