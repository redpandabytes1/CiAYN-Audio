cmake_minimum_required(VERSION 3.24)

project(CiAYN_Audio
    VERSION 0.1.0
    DESCRIPTION "Independent, real-time audio enhancement application"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)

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

# Preset description tool (offline EffectChain -> JSON); no dependencies,
# used by tools/ciayn-routing `preset-info` and the GUI's effect pages.
add_executable(ciayn-preset-info
    apps/preset_info/main.cpp
)

target_link_libraries(ciayn-preset-info
    PRIVATE
        ciayn_backend
)

ciayn_enable_warnings(ciayn-preset-info)

set_target_properties(ciayn-preset-info PROPERTIES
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
        apps/ciayn_pipewire/instance_lock.cpp
    )

    target_link_libraries(ciayn-audio
        PRIVATE
            ciayn_backend
            PkgConfig::PIPEWIRE
    )

    ciayn_enable_warnings(ciayn-audio)

    set_target_properties(ciayn-audio PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
endif()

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

    ciayn_add_unit_test(ciayn_stereo_bridge_test
        tests/unit/stereo_bridge_test.cpp
    )

    target_link_libraries(ciayn_stereo_bridge_test
        PRIVATE
            ciayn_backend
    )

    # Routing control tool (install/uninstall in a fake HOME, graph checks).
    find_package(Python3 COMPONENTS Interpreter)

    if(Python3_Interpreter_FOUND)
        add_test(
            NAME ciayn_routing_tool_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/ciayn_routing_test.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/ciayn-routing
        )

        add_test(
            NAME ciayn_preset_info_test
            COMMAND Python3::Interpreter -I
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/preset_info_test.py
                $<TARGET_FILE:ciayn-preset-info>
        )
    endif()
endif()
