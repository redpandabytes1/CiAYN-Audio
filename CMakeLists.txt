cmake_minimum_required(VERSION 3.24)

project(CiAYN_Audio
    VERSION 0.1.0
    DESCRIPTION "Independent, real-time audio enhancement application"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)

pkg_check_modules(PIPEWIRE
    REQUIRED
    IMPORTED_TARGET
    libpipewire-0.3
)

add_executable(ciayn_pipewire_probe
    apps/pipewire_probe/main.cpp
)

add_executable(ciayn_pw_filter
    apps/pipewire_probe/pw_filter_probe.cpp
)

target_link_libraries(ciayn_pw_filter
    PRIVATE
        PkgConfig::PIPEWIRE
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ciayn_pw_filter
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
    )
endif()

target_link_libraries(ciayn_pipewire_probe
    PRIVATE
        PkgConfig::PIPEWIRE
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ciayn_pipewire_probe
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
    )
endif()

set_target_properties(ciayn_pipewire_probe PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

set_target_properties(ciayn_pw_filter PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
