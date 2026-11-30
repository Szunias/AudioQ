#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <functional>
#include <vector>

/**
    Factory + user presets. A preset is a set of plain parameter values; any
    parameter not listed takes its default. User presets are XML files in
    <user app data>/Szunio/CHARM/Presets. Loading is one undo step.
*/
class PresetManager
{
public:
    struct Preset
    {
        juce::String name;
        juce::String note;
        juce::String category;
        std::vector<std::pair<juce::String, float>> values;   // plain values
        bool factory = true;
        juce::File file;
    };

    explicit PresetManager (juce::AudioProcessorValueTreeState& state);

    int getNumPresets() const noexcept            { return (int) presets.size(); }
    const Preset& getPreset (int index) const     { return presets[(size_t) juce::jlimit (0, (int) presets.size() - 1, index)]; }
    int getNumFactoryPresets() const noexcept     { return numFactory; }
    int getCurrentIndex() const noexcept          { return current; }
    juce::String getCurrentName() const;

    void load (int index);
    void next();
    void previous();

    bool saveUser (const juce::String& name);
    bool deleteUser (int index);
    void rescanUserPresets();
    static juce::File getUserPresetFolder();

    std::function<void()> onChange;
    void setCurrentIndexFromState (int index) noexcept { current = index; }

private:
    void addFactoryPresets();

    juce::AudioProcessorValueTreeState& apvts;
    std::vector<Preset> presets;
    int numFactory = 0;
    int current = 0;
};
