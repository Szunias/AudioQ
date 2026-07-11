cmake_minimum_required(VERSION 3.22)
project(AudioQ VERSION 1.0.0)

# Use the JUCE found on this system
set(JUCE_DIR "C:/MS/Build/_deps/juce-src")
add_subdirectory(${JUCE_DIR} ${CMAKE_BINARY_DIR}/juce)

juce_add_plugin(AudioQ
    COMPANY_NAME "Szunio LLC"
    PLUGIN_MANUFACTURER_CODE Szun
    PLUGIN_CODE AudQ
    FORMATS VST3 Standalone
    PRODUCT_NAME "AudioQ"
    IS_SYNTH TRUE
    NEEDS_MIDI_INPUT TRUE
)

juce_generate_juce_header(AudioQ)

target_sources(AudioQ
    PRIVATE
        Source/PluginProcessor.cpp
        Source/PluginEditor.cpp
        Source/AudioFilePlayer.cpp
        Source/ColorizedOfflineWaveComponent.cpp
        Source/CustomDynamicWaveComponent.cpp
        Source/DragDropOfflineWave.cpp
)

target_compile_definitions(AudioQ
    PUBLIC
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_VST3_CAN_REPLACE_VST2=0
        JUCE_STRICT_REFCOUNTEDPOINTER=1
)

target_link_libraries(AudioQ
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_devices
        juce::juce_audio_formats
        juce::juce_audio_plugin_client
        juce::juce_audio_processors
        juce::juce_audio_utils
        juce::juce_core
        juce::juce_data_structures
        juce::juce_dsp
        juce::juce_events
        juce::juce_graphics
        juce::juce_gui_basics
        juce::juce_gui_extra
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
