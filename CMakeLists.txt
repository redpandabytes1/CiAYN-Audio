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

find_package(PkgConfig REQUIRED)

pkg_check_modules(PIPEWIRE
    REQUIRED
    IMPORTED_TARGET
    libpipewire-0.3
)

# ------------------------------------------
# Common compiler warnings
# ------------------------------------------

function(ciayn_enable_warnings target)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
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

add_library(ciayn_dsp_core INTERFACE)

target_include_directories(ciayn_dsp_core
    INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_features(ciayn_dsp_core
    INTERFACE
        cxx_std_20
)

# ------------------------------------------
# Original PipeWire version probe
# ------------------------------------------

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

# ------------------------------------------
# Native PipeWire filter
# ------------------------------------------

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

# ------------------------------------------
# DSP core tests
# ------------------------------------------

if(BUILD_TESTING)
    add_executable(ciayn_dsp_core_test
        tests/unit/dsp_core_test.cpp
    )

    target_link_libraries(ciayn_dsp_core_test
        PRIVATE
            ciayn_dsp_core
    )

    ciayn_enable_warnings(ciayn_dsp_core_test)

    set_target_properties(ciayn_dsp_core_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )

    add_test(
        NAME ciayn_dsp_core_test
        COMMAND ciayn_dsp_core_test
    )
endif()
