#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <vector>

class VernierAudioProcessor;

/**
    Factory and user presets. A preset is the sound only (bands, gain scale, auto gain, polarity): the mode,
    the output level / pan, delta and bypass belong to the session. User presets are XML files
    (".vernierPreset") in the user's application-data folder; the list is rescanned whenever it is shown, so
    presets saved in another instance appear. Loading is one undo step. Message thread only.
*/
class PresetManager
{
public:
    struct Entry { juce::String name, category; bool factory = true; juce::File file; };

    explicit PresetManager (VernierAudioProcessor&);

    const std::vector<Entry>& getList() const noexcept { return entries; }
    void rescan();
    void load (int index);
    bool saveUser (const juce::String& name);
    void next();
    void previous();

    juce::String getCurrentName() const { return currentName; }
    int getCurrentIndex() const noexcept { return currentIndex; }
    void restoreName (const juce::String& name);
    /** True when the sound differs from the preset as loaded. */
    bool isModified() const;

    static juce::File userFolder();
    /** Tests point the user folder somewhere else (empty = the real one). */
    static void setUserFolderOverride (const juce::File&);

private:
    void markLoaded (int index);

    VernierAudioProcessor& proc;
    std::vector<Entry> entries;
    juce::String currentName { "Default" };
    int currentIndex = 0;
    juce::ValueTree loadedSound;
};
