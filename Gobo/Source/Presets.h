#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <functional>
#include <vector>

/**
    Factory + user presets. A preset is a set of plain parameter values; any
    parameter not listed takes its default. User presets are XML files in
    <user app data>/Szunio/GOBO/Presets.
*/
class PresetManager
{
public:
    struct Preset
    {
        juce::String name;
        juce::String note;
        std::vector<std::pair<juce::String, float>> values;   // plain values
        bool factory = true;
        juce::File file;
    };

    explicit PresetManager (juce::AudioProcessorValueTreeState& state);

    int getNumPresets() const noexcept                     { return (int) presets.size(); }
    const Preset& getPreset (int index) const              { return presets[(size_t) juce::jlimit (0, (int) presets.size() - 1, index)]; }
    int getNumFactoryPresets() const noexcept              { return numFactory; }
    int getCurrentIndex() const noexcept                   { return current; }
    juce::String getCurrentName() const;

    /** Applies a preset (one undo transaction). */
    void load (int index);
    void next();
    void previous();

    /** Saves the current parameter values as a user preset (overwrites same name). */
    bool saveUser (const juce::String& name);
    bool deleteUser (int index);
    void rescanUserPresets();

    static juce::File getUserPresetFolder();

    /** Called on the message thread after a preset was loaded or the list changed. */
    std::function<void()> onChange;

    /** Restores the 'current preset' index from saved state (-1: no preset chosen, "Default"). */
    void setCurrentIndexFromState (int index) noexcept { current = juce::jlimit (-1, (int) presets.size() - 1, index); }

private:
    void addFactoryPresets();

    juce::AudioProcessorValueTreeState& apvts;
    std::vector<Preset> presets;
    int numFactory = 0;
    int current = -1;   // -1: no preset chosen yet; the header shows "Default" (a fresh instance is not 'edited')
};
