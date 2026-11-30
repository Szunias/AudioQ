#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <atomic>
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
    /** Called around load() so the owner can record the whole load as one undo step. */
    std::function<void()> onBeginLoad;
    std::function<void (const juce::String& presetName)> onEndLoad;

    /** Restores the selection saved with a session: by name and kind (the list order can change between
        sessions as user presets are added). If that preset is not on this machine, nothing is selected
        ("detached": the header shows the session's name, Save never assumes an existing file). An old session
        without a name is trusted by index only inside the factory list. */
    void restoreCurrent (const juce::String& name, bool factory, int legacyIndex);

    /** Detached state, read consistently (restoreCurrent may run on a host thread while the UI polls). */
    struct Detached { bool on = false, factory = false; juce::String name; };   // name "" = old session, index only
    Detached getDetached() const;
    bool isDetached() const                         { return getDetached().on; }
    void setCurrentIndexFromState (int index) noexcept { current = juce::jlimit (0, juce::jmax (0, (int) presets.size() - 1), index); }
    /** True if a user preset file with this (sanitised) name already exists. */
    static bool userPresetExists (const juce::String& name);
    /** The file saveUser (name) writes. */
    static juce::File userPresetFileFor (const juce::String& name);

private:
    void addFactoryPresets();

    juce::AudioProcessorValueTreeState& apvts;
    std::vector<Preset> presets;
    int numFactory = 0;
    std::atomic<int> current { 0 };   // written by restoreCurrent (possibly a host thread), read by the UI
    void setDetached (Detached d);
    mutable juce::SpinLock detachedLock;
    Detached detached;
};
