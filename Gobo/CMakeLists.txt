cmake_minimum_required(VERSION 3.22)

project(Gobo VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set_property(GLOBAL PROPERTY USE_FOLDERS YES)

option(GOBO_BUILD_TESTS "Build the DSP test suite and the VST3 host validator" ON)

# ---------------------------------------------------------------------------
# JUCE: pass -DJUCE_DIR=/path/to/JUCE to use a local checkout, otherwise fetch it
# ---------------------------------------------------------------------------
if(DEFINED JUCE_DIR AND EXISTS "${JUCE_DIR}/CMakeLists.txt")
    add_subdirectory(${JUCE_DIR} ${CMAKE_BINARY_DIR}/juce)
else()
    include(FetchContent)
    FetchContent_Declare(juce
        GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
        GIT_TAG        8.0.10
        GIT_SHALLOW    TRUE)
    FetchContent_MakeAvailable(juce)
endif()

set(GOBO_FORMATS VST3 Standalone)
if(APPLE)
    list(APPEND GOBO_FORMATS AU)
endif()

juce_add_plugin(Gobo
    PRODUCT_NAME                "GOBO"
    COMPANY_NAME                "Szunio"
    COMPANY_WEBSITE             "https://igorszuniewicz.com"
    BUNDLE_ID                   com.szunio.gobo
    PLUGIN_MANUFACTURER_CODE    Szun
    PLUGIN_CODE                 Gobo
    DESCRIPTION                 "Reference-based real-time bleed canceller"
    FORMATS                     ${GOBO_FORMATS}
    IS_SYNTH                    FALSE
    NEEDS_MIDI_INPUT            FALSE
    NEEDS_MIDI_OUTPUT           FALSE
    IS_MIDI_EFFECT              FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS FALSE
    VST3_CATEGORIES             Fx Restoration
    AU_MAIN_TYPE                kAudioUnitType_Effect
    COPY_PLUGIN_AFTER_BUILD     FALSE)

file(GLOB GOBO_UI_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Source/ui/*.cpp)

set(GOBO_SOURCES
    Source/PluginProcessor.cpp
    Source/PluginEditor.cpp
    Source/Presets.cpp
    ${GOBO_UI_SOURCES})

target_sources(Gobo PRIVATE ${GOBO_SOURCES})
target_include_directories(Gobo PRIVATE Source)

set(GOBO_DEFINITIONS
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0
    JUCE_DISPLAY_SPLASH_SCREEN=0
    GOBO_VERSION_STRING="${PROJECT_VERSION}")

target_compile_definitions(Gobo PUBLIC ${GOBO_DEFINITIONS})

set(GOBO_MODULES
    juce::juce_audio_basics
    juce::juce_audio_devices
    juce::juce_audio_formats
    juce::juce_audio_processors
    juce::juce_audio_utils
    juce::juce_core
    juce::juce_data_structures
    juce::juce_dsp
    juce::juce_events
    juce::juce_graphics
    juce::juce_gui_basics
    juce::juce_gui_extra)

target_link_libraries(Gobo
    PRIVATE
        ${GOBO_MODULES}
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags)

# ---------------------------------------------------------------------------
# Tests: engine/processor measurements + a VST3 host validator
# ---------------------------------------------------------------------------
if(GOBO_BUILD_TESTS)
    enable_testing()

    juce_add_console_app(GoboTests PRODUCT_NAME "GoboTests")
    target_sources(GoboTests PRIVATE Tests/GoboTests.cpp ${GOBO_SOURCES})
    target_include_directories(GoboTests PRIVATE Source Tests)
    target_compile_definitions(GoboTests PRIVATE ${GOBO_DEFINITIONS} JUCE_MODAL_LOOPS_PERMITTED=1)
    target_link_libraries(GoboTests
        PRIVATE ${GOBO_MODULES}
        PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

    juce_add_console_app(GoboHostValidator PRODUCT_NAME "GoboHostValidator")
    target_sources(GoboHostValidator PRIVATE Tests/HostValidator.cpp)
    target_compile_definitions(GoboHostValidator PRIVATE
        JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_LADSPA=0 JUCE_MODAL_LOOPS_PERMITTED=1)
    target_link_libraries(GoboHostValidator
        PRIVATE juce::juce_audio_processors juce::juce_audio_utils juce::juce_gui_basics
        PUBLIC juce::juce_recommended_config_flags)

    add_dependencies(GoboHostValidator Gobo_VST3)

    juce_add_console_app(GoboRender PRODUCT_NAME "gobo_render")
    target_sources(GoboRender PRIVATE Tools/gobo_render.cpp ${GOBO_SOURCES})
    target_include_directories(GoboRender PRIVATE Source Tests)
    target_compile_definitions(GoboRender PRIVATE ${GOBO_DEFINITIONS} JUCE_MODAL_LOOPS_PERMITTED=1)
    target_link_libraries(GoboRender
        PRIVATE ${GOBO_MODULES}
        PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

    add_test(NAME engine COMMAND GoboTests)
    add_test(NAME host_validation
             COMMAND GoboHostValidator "$<TARGET_FILE_DIR:Gobo_VST3>/../../../GOBO.vst3" --no-gui)

    # The validator's realtime gate must honour AUDIOQ_CPU_GATE_SCALE like the suite's CPU gates (20x / scale),
    # or a shared runner fails it at random. At scale 4 it must apply, and print, a 5x gate.
    add_test(NAME host_validation_gate_scale
             COMMAND GoboHostValidator "$<TARGET_FILE_DIR:Gobo_VST3>/../../../GOBO.vst3" --no-gui)
    set_tests_properties(host_validation_gate_scale PROPERTIES
        ENVIRONMENT "AUDIOQ_CPU_GATE_SCALE=4"
        PASS_REGULAR_EXPRESSION "gate 5\\.0x realtime"
        FAIL_REGULAR_EXPRESSION "FAIL")
endif()
