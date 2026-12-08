cmake_minimum_required(VERSION 3.22)

project(Vernier VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set_property(GLOBAL PROPERTY USE_FOLDERS YES)

option(VERNIER_BUILD_TESTS "Build the unit tests, the processor tests and the host validator" ON)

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

set(VERNIER_FORMATS VST3 Standalone)
if(APPLE)
    list(APPEND VERNIER_FORMATS AU)
endif()

juce_add_plugin(Vernier
    PRODUCT_NAME                "VERNIER"
    COMPANY_NAME                "Szunio"
    COMPANY_WEBSITE             "https://igorszuniewicz.com"
    BUNDLE_ID                   com.szunio.vernier
    PLUGIN_MANUFACTURER_CODE    Szun
    PLUGIN_CODE                 Vrnr
    DESCRIPTION                 "Precision 24-band equaliser with dynamic, linear and natural phase modes"
    FORMATS                     ${VERNIER_FORMATS}
    IS_SYNTH                    FALSE
    NEEDS_MIDI_INPUT            FALSE
    NEEDS_MIDI_OUTPUT           FALSE
    IS_MIDI_EFFECT              FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS TRUE
    VST3_CATEGORIES             Fx EQ
    AU_MAIN_TYPE                kAudioUnitType_Effect
    COPY_PLUGIN_AFTER_BUILD     FALSE)

file(GLOB VERNIER_UI_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Source/ui/*.cpp)

set(VERNIER_SOURCES
    Source/PluginProcessor.cpp
    Source/Params.cpp
    Source/PluginEditor.cpp
    Source/Presets.cpp
    ${VERNIER_UI_SOURCES})

target_sources(Vernier PRIVATE ${VERNIER_SOURCES})
target_include_directories(Vernier PRIVATE Source Source/dsp)

set(VERNIER_DEFINITIONS
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0
    JUCE_DISPLAY_SPLASH_SCREEN=0
    VERNIER_VERSION_STRING="${PROJECT_VERSION}")

target_compile_definitions(Vernier PUBLIC ${VERNIER_DEFINITIONS})

# Embedded legend faces (Inter subset with tabular figures, SIL OFL 1.1: Resources/fonts/OFL.txt)
juce_add_binary_data(VernierFonts
    HEADER_NAME VernierFonts.h
    NAMESPACE VernierFonts
    SOURCES Resources/fonts/Inter-Regular.otf Resources/fonts/Inter-SemiBold.otf)
set_target_properties(VernierFonts PROPERTIES POSITION_INDEPENDENT_CODE ON)

set(VERNIER_MODULES
    VernierFonts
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

target_link_libraries(Vernier
    PRIVATE
        ${VERNIER_MODULES}
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags)

if(VERNIER_BUILD_TESTS)
    enable_testing()

    # Pure C++ DSP unit tests (no JUCE)
    file(GLOB VERNIER_UNIT_TESTS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Tests/unit/*_test.cpp)
    find_package(Threads REQUIRED)
    foreach(src ${VERNIER_UNIT_TESTS})
        get_filename_component(name ${src} NAME_WE)
        add_executable(vernier_${name} ${src})
        target_include_directories(vernier_${name} PRIVATE Source/dsp Tests/unit)
        target_link_libraries(vernier_${name} PRIVATE Threads::Threads)
        add_test(NAME unit_${name} COMMAND vernier_${name})
    endforeach()

    juce_add_console_app(VernierTests PRODUCT_NAME "VernierTests")
    target_sources(VernierTests PRIVATE Tests/VernierTests.cpp ${VERNIER_SOURCES})
    target_include_directories(VernierTests PRIVATE Source Source/dsp Tests Tests/unit)
    target_compile_definitions(VernierTests PRIVATE ${VERNIER_DEFINITIONS} JUCE_MODAL_LOOPS_PERMITTED=1)
    target_link_libraries(VernierTests
        PRIVATE ${VERNIER_MODULES}
        PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

    juce_add_console_app(VernierHostValidator PRODUCT_NAME "VernierHostValidator")
    target_sources(VernierHostValidator PRIVATE Tests/HostValidator.cpp)
    target_compile_definitions(VernierHostValidator PRIVATE
        JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_LADSPA=0 JUCE_MODAL_LOOPS_PERMITTED=1)
    target_link_libraries(VernierHostValidator
        PRIVATE juce::juce_audio_processors juce::juce_audio_utils juce::juce_gui_basics
        PUBLIC juce::juce_recommended_config_flags)
    add_dependencies(VernierHostValidator Vernier_VST3)

    add_test(NAME processor COMMAND VernierTests)
    add_test(NAME host_validation
             COMMAND VernierHostValidator "$<TARGET_FILE_DIR:Vernier_VST3>/../../../VERNIER.vst3" --no-gui)
endif()
