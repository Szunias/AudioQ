cmake_minimum_required(VERSION 3.22)

project(Charm VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set_property(GLOBAL PROPERTY USE_FOLDERS YES)

option(CHARM_BUILD_TESTS "Build the unit tests, the processor tests, the host validator and the demo renderer" ON)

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

set(CHARM_FORMATS VST3 Standalone)
if(APPLE)
    list(APPEND CHARM_FORMATS AU)
endif()

juce_add_plugin(Charm
    PRODUCT_NAME                "CHARM"
    COMPANY_NAME                "Szunio"
    COMPANY_WEBSITE             "https://igorszuniewicz.com"
    BUNDLE_ID                   com.szunio.charm
    PLUGIN_MANUFACTURER_CODE    Szun
    PLUGIN_CODE                 Chrm
    DESCRIPTION                 "One-knob creative multi-effect that listens first"
    FORMATS                     ${CHARM_FORMATS}
    IS_SYNTH                    FALSE
    NEEDS_MIDI_INPUT            FALSE
    NEEDS_MIDI_OUTPUT           FALSE
    IS_MIDI_EFFECT              FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS FALSE
    VST3_CATEGORIES             Fx Delay Reverb
    AU_MAIN_TYPE                kAudioUnitType_Effect
    COPY_PLUGIN_AFTER_BUILD     FALSE)

file(GLOB CHARM_UI_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Source/ui/*.cpp)

set(CHARM_SOURCES
    Source/PluginProcessor.cpp
    Source/PluginEditor.cpp
    Source/Presets.cpp
    ${CHARM_UI_SOURCES})

target_sources(Charm PRIVATE ${CHARM_SOURCES})
target_include_directories(Charm PRIVATE Source Source/dsp)

set(CHARM_DEFINITIONS
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0
    JUCE_DISPLAY_SPLASH_SCREEN=0
    CHARM_VERSION_STRING="${PROJECT_VERSION}")

target_compile_definitions(Charm PUBLIC ${CHARM_DEFINITIONS})

# Embedded legend faces (Inter subset with tabular figures, SIL OFL 1.1: Resources/fonts/OFL.txt)
juce_add_binary_data(CharmFonts
    HEADER_NAME CharmFonts.h
    NAMESPACE CharmFonts
    SOURCES Resources/fonts/Inter-Regular.otf Resources/fonts/Inter-SemiBold.otf)
set_target_properties(CharmFonts PROPERTIES POSITION_INDEPENDENT_CODE ON)

set(CHARM_MODULES
    CharmFonts
    juce::juce_audio_basics
    juce::juce_audio_devices
    juce::juce_audio_formats
    juce::juce_audio_processors
    juce::juce_audio_utils
    juce::juce_core
    juce::juce_data_structures
    juce::juce_events
    juce::juce_graphics
    juce::juce_gui_basics
    juce::juce_gui_extra)

target_link_libraries(Charm
    PRIVATE
        ${CHARM_MODULES}
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags)

if(CHARM_BUILD_TESTS)
    enable_testing()

    # Pure C++ DSP unit tests (no JUCE)
    file(GLOB CHARM_UNIT_TESTS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Tests/unit/*_test.cpp)
    find_package(Threads REQUIRED)
    foreach(src ${CHARM_UNIT_TESTS})
        get_filename_component(name ${src} NAME_WE)
        add_executable(charm_${name} ${src})
        target_include_directories(charm_${name} PRIVATE Source/dsp Tests/unit)
        target_link_libraries(charm_${name} PRIVATE Threads::Threads)
        add_test(NAME unit_${name} COMMAND charm_${name})
    endforeach()

    juce_add_console_app(CharmTests PRODUCT_NAME "CharmTests")
    target_sources(CharmTests PRIVATE Tests/CharmTests.cpp ${CHARM_SOURCES})
    target_include_directories(CharmTests PRIVATE Source Source/dsp Tests Tests/unit)
    target_compile_definitions(CharmTests PRIVATE ${CHARM_DEFINITIONS} JUCE_MODAL_LOOPS_PERMITTED=1)
    target_link_libraries(CharmTests
        PRIVATE ${CHARM_MODULES}
        PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

    juce_add_console_app(CharmHostValidator PRODUCT_NAME "CharmHostValidator")
    target_sources(CharmHostValidator PRIVATE Tests/HostValidator.cpp)
    target_compile_definitions(CharmHostValidator PRIVATE
        JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_LADSPA=0 JUCE_MODAL_LOOPS_PERMITTED=1)
    target_link_libraries(CharmHostValidator
        PRIVATE juce::juce_audio_processors juce::juce_audio_utils juce::juce_gui_basics
        PUBLIC juce::juce_recommended_config_flags)
    add_dependencies(CharmHostValidator Charm_VST3)

    juce_add_console_app(CharmRender PRODUCT_NAME "CharmRender")
    target_sources(CharmRender PRIVATE Tools/charm_render.cpp ${CHARM_SOURCES})
    target_include_directories(CharmRender PRIVATE Source Source/dsp Tests Tests/unit)
    target_compile_definitions(CharmRender PRIVATE ${CHARM_DEFINITIONS} JUCE_MODAL_LOOPS_PERMITTED=1)
    target_link_libraries(CharmRender
        PRIVATE ${CHARM_MODULES}
        PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

    add_test(NAME processor COMMAND CharmTests)
    add_test(NAME host_validation
             COMMAND CharmHostValidator "$<TARGET_FILE_DIR:Charm_VST3>/../../../CHARM.vst3" --no-gui)
endif()
