# SPDX-License-Identifier: GPL-3.0-or-later
# CiAYN Audio - Qt6/QML desktop GUI (Milestones 14, 16). Only built with
# -DCIAYN_BUILD_GUI=ON; DSP-only builds never look for Qt.

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Network Qml Quick QuickControls2)

qt_standard_project_setup(REQUIRES 6.5)

# QML files in subdirectories get their own qmldir (Qt >= 6.8 policy).
if(QT_KNOWN_POLICY_QTP0004)
    qt_policy(SET QTP0004 NEW)
endif()

# Controller, settings and QML in one static QML module (CiAYN.Gui); the
# executable links its plugin, the tests link the library.
qt_add_library(ciayn_gui_module STATIC)

set_source_files_properties(qml/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

qt_add_qml_module(ciayn_gui_module
    URI CiAYN.Gui
    VERSION 1.0
    OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/CiAYN/Gui
    SOURCES
        src/helper_process.h src/helper_process.cpp
        src/status_parser.h src/status_parser.cpp
        src/app_settings.h src/app_settings.cpp
        src/ciayn_controller.h src/ciayn_controller.cpp
        src/line_framer.h src/line_framer.cpp
        src/param_validation.h src/param_validation.cpp
        src/runtime_client.h src/runtime_client.cpp
        src/engine_control.h src/engine_control.cpp
        src/preset_manager.h src/preset_manager.cpp
        src/preset_jobs.h src/preset_jobs.cpp
    QML_FILES
        qml/Main.qml
        qml/Theme.qml
        qml/components/Card.qml
        qml/components/StatusPill.qml
        qml/components/ValueRow.qml
        qml/components/SectionHeader.qml
        qml/components/NavButton.qml
        qml/components/ActionButton.qml
        qml/components/ResponsePlot.qml
        qml/components/EffectPageHeader.qml
        qml/components/MeterBar.qml
        qml/components/NumberControl.qml
        qml/components/ParamControl.qml
        qml/components/ParamStateMarker.qml
        qml/components/EqBandEditor.qml
        qml/components/ConnectionPill.qml
        qml/components/ControlNote.qml
        qml/components/PresetList.qml
        qml/components/PresetTransferDialogs.qml
        qml/pages/DashboardPage.qml
        qml/pages/EqualizerPage.qml
        qml/pages/ClarityPage.qml
        qml/pages/SurroundPage.qml
        qml/pages/ReverbPage.qml
        qml/pages/LimiterPage.qml
)

# QML is compiled to bytecode only, not to C++ (qmlcachegen's AOT mode). The
# AOT-generated C++ calls Qt's private QML API (QQmlPrivate::AOTCompiledContext,
# versioned Qt_6.<minor>_PRIVATE_API), which Qt does not keep compatible
# between minor releases: after Fedora's Qt 6.11 -> 6.12 update the installed
# GUI no longer started ("version `Qt_6.11_PRIVATE_API' not found"). Bytecode
# needs no private symbols; a bytecode cache from another Qt version is
# ignored at run time and the embedded QML source is compiled instead.
set_target_properties(ciayn_gui_module PROPERTIES QT_QMLCACHEGEN_ARGUMENTS "--only-bytecode")

# The generated QML type registrations include the headers by file name.
target_include_directories(ciayn_gui_module
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(ciayn_gui_module
    PUBLIC
        ciayn_presets
        Qt6::Core
        Qt6::Gui
        Qt6::Network
        Qt6::Qml
        Qt6::Quick
)

target_compile_definitions(ciayn_gui_module
    PRIVATE
        CIAYN_VERSION="${PROJECT_VERSION}"
)

ciayn_enable_warnings(ciayn_gui_module)

qt_add_executable(ciayn-audio-gui
    main.cpp
    controls_self_test.h controls_self_test.cpp
)

target_link_libraries(ciayn-audio-gui
    PRIVATE
        ciayn_gui_moduleplugin
        ciayn_presets
        Qt6::Quick
        Qt6::QuickControls2
)

target_compile_definitions(ciayn-audio-gui
    PRIVATE
        CIAYN_VERSION="${PROJECT_VERSION}"
)

ciayn_enable_warnings(ciayn-audio-gui)

set_target_properties(ciayn-audio-gui PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

install(TARGETS ciayn-audio-gui RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

if(BUILD_TESTING)
    find_package(Qt6 6.5 REQUIRED COMPONENTS Test)

    qt_add_executable(ciayn_gui_controller_test
        ${PROJECT_SOURCE_DIR}/tests/gui/controller_test.cpp
    )

    target_include_directories(ciayn_gui_controller_test
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
    )

    target_link_libraries(ciayn_gui_controller_test
        PRIVATE
            ciayn_gui_module
            Qt6::Test
    )

    ciayn_enable_warnings(ciayn_gui_controller_test)

    set_target_properties(ciayn_gui_controller_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )

    add_test(NAME ciayn_gui_controller_test COMMAND ciayn_gui_controller_test)
    set_tests_properties(ciayn_gui_controller_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    )

    # Runtime control client (M16): framing, validation, QLocalSocket against
    # a fake server and the real ciayn-control-sim.
    qt_add_executable(ciayn_gui_runtime_client_test
        ${PROJECT_SOURCE_DIR}/tests/gui/runtime_client_test.cpp
    )
    target_include_directories(ciayn_gui_runtime_client_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(ciayn_gui_runtime_client_test PRIVATE ciayn_gui_module Qt6::Test)
    target_compile_definitions(ciayn_gui_runtime_client_test PRIVATE
        CIAYN_CONTROL_SIM="$<TARGET_FILE:ciayn-control-sim>"
    )
    ciayn_enable_warnings(ciayn_gui_runtime_client_test)
    set_target_properties(ciayn_gui_runtime_client_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    add_dependencies(ciayn_gui_runtime_client_test ciayn-control-sim)

    # EngineControl (M16) against the real simulator.
    qt_add_executable(ciayn_gui_engine_control_test
        ${PROJECT_SOURCE_DIR}/tests/gui/engine_control_test.cpp
    )
    target_include_directories(ciayn_gui_engine_control_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(ciayn_gui_engine_control_test PRIVATE ciayn_gui_module Qt6::Test)
    target_compile_definitions(ciayn_gui_engine_control_test PRIVATE
        CIAYN_CONTROL_SIM="$<TARGET_FILE:ciayn-control-sim>"
        CIAYN_PRESET_INFO_TOOL="$<TARGET_FILE:ciayn-preset-info>"
        CIAYN_FAKE_HELPER_RUNNING="${PROJECT_SOURCE_DIR}/tests/gui/fake-ciayn-routing-running"
    )
    ciayn_enable_warnings(ciayn_gui_engine_control_test)
    set_target_properties(ciayn_gui_engine_control_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    add_dependencies(ciayn_gui_engine_control_test ciayn-control-sim ciayn-preset-info)
    add_test(NAME ciayn_gui_engine_control_test COMMAND ciayn_gui_engine_control_test)
    set_tests_properties(ciayn_gui_engine_control_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 300
    )
    qt_add_executable(ciayn_gui_preset_manager_test
        ${PROJECT_SOURCE_DIR}/tests/gui/preset_manager_test.cpp
    )
    target_include_directories(ciayn_gui_preset_manager_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(ciayn_gui_preset_manager_test PRIVATE ciayn_gui_module Qt6::Test)
    target_compile_definitions(ciayn_gui_preset_manager_test PRIVATE
        CIAYN_CONTROL_SIM="$<TARGET_FILE:ciayn-control-sim>"
    )
    ciayn_enable_warnings(ciayn_gui_preset_manager_test)
    set_target_properties(ciayn_gui_preset_manager_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    add_dependencies(ciayn_gui_preset_manager_test ciayn-control-sim)
    add_test(NAME ciayn_gui_preset_manager_test COMMAND ciayn_gui_preset_manager_test)
    set_tests_properties(ciayn_gui_preset_manager_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 120
    )
    add_test(NAME ciayn_gui_runtime_client_test COMMAND ciayn_gui_runtime_client_test)
    set_tests_properties(ciayn_gui_runtime_client_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    )

    # QML startup: load the real UI offscreen with a fake routing helper,
    # visit all six pages, fail on any QML warning.
    add_test(NAME ciayn_gui_qml_startup_test
        COMMAND ciayn-audio-gui --self-test
            --helper ${PROJECT_SOURCE_DIR}/tests/gui/fake-ciayn-routing
    )
    set_tests_properties(ciayn_gui_qml_startup_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;CIAYN_PRESET_INFO=$<TARGET_FILE:ciayn-preset-info>"
    )

    # M19 routing states, Retry / Stop and the guard / first-start dialogs
    # through the real UI against a stateful fake helper.
    add_test(NAME ciayn_gui_qml_states_test
        COMMAND ciayn-audio-gui --self-test-states
            --helper ${PROJECT_SOURCE_DIR}/tests/gui/fake-ciayn-routing-m19
    )
    set_tests_properties(ciayn_gui_qml_states_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;CIAYN_PRESET_INFO=$<TARGET_FILE:ciayn-preset-info>"
    )

    # Missing helper: the UI must show the notice and run nothing.
    add_test(NAME ciayn_gui_missing_helper_test
        COMMAND ciayn-audio-gui --self-test --helper ${CMAKE_CURRENT_BINARY_DIR}/no-such-dir/ciayn-routing
    )
    set_tests_properties(ciayn_gui_missing_helper_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    )

    # Every live control through the real UI against the simulator (M16).
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME ciayn_gui_qml_controls_test
            COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/gui/qml_controls_test.py
                $<TARGET_FILE:ciayn-audio-gui> $<TARGET_FILE:ciayn-control-sim>
                $<TARGET_FILE:ciayn-preset-info>
                ${PROJECT_SOURCE_DIR}/tests/gui/fake-ciayn-routing-running
                ${PROJECT_SOURCE_DIR}/tools/ciayn-ctl
        )
        set_tests_properties(ciayn_gui_qml_controls_test PROPERTIES TIMEOUT 300)

        # User presets through the real UI against the simulator (M17).
        add_test(NAME ciayn_gui_qml_presets_test
            COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/gui/qml_presets_test.py
                $<TARGET_FILE:ciayn-audio-gui> $<TARGET_FILE:ciayn-control-sim>
                $<TARGET_FILE:ciayn-preset-info>
                ${PROJECT_SOURCE_DIR}/tests/gui/fake-ciayn-routing-running
                ${PROJECT_SOURCE_DIR}/tools/ciayn-ctl
        )
        set_tests_properties(ciayn_gui_qml_presets_test PROPERTIES TIMEOUT 300)
    endif()

    # QML lint over every QML file (when qmllint is available).
    if(TARGET Qt6::qmllint)
        add_test(NAME ciayn_gui_qmllint
            COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target ciayn_gui_module_qmllint
        )
        # qmllint may exit 0 with warnings: any warning fails the test.
        set_tests_properties(ciayn_gui_qmllint PROPERTIES
            FAIL_REGULAR_EXPRESSION "Warning:|Error:"
        )
    endif()
endif()
