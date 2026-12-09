#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <vector>

class VernierAudioProcessor;

/**
    Factory and user presets. A preset is the sound only (bands, gain scale, auto gain, polarity): the mode,
    the output level / pan, delta and bypass belong to the session. User presets are XML files
    (".vernierPreset") in the user's application-data folder; the list is rescanned whenever it is shown, so
    presets saved in another instance appear. Loading is one undo step. Message thread only, except the two
    getters the processor's getStateInformation uses (getCurrentName, getLoadedInfo).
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

    juce::String getCurrentName() const;
    int getCurrentIndex() const noexcept { return currentIndex; }
    /** The current preset's name and its sound as it was loaded (any thread: the processor saves them). */
    std::pair<juce::String, juce::ValueTree> getLoadedInfo() const;
    /** After a session load: the name, and the sound the preset had when loaded (invalid: take the current one). */
    void restoreName (const juce::String& name, const juce::ValueTree& soundAsLoaded = {});
    /** True when the sound differs from the preset as loaded. */
    bool isModified() const;

    static juce::File userFolder();
    /** Tests point the user folder somewhere else (empty = the real one). */
    static void setUserFolderOverride (const juce::File&);

private:
    void markLoaded (int index);

    VernierAudioProcessor& proc;
    std::vector<Entry> entries;
    juce::CriticalSection lock;          // currentName and loadedSound: read by getStateInformation on any thread
    juce::String currentName { "Default" };
    int currentIndex = 0;
    juce::ValueTree loadedSound;
};
