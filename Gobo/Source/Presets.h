#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <functional>
#include <vector>

/**
    Factory + user presets. A preset is a set of plain parameter values; any
    parameter not listed takes its default. User presets are XML files in
    <user app data>/Szunio/GOBO/Presets.

    What a preset does not own: Bypass, Ref offset (a measured calibration of the session's
    routing, never stored or moved) and the measured part of Lookahead (a preset may lengthen
    the lookahead, never shorten it). Hold is stored as Track: it freezes this session's learned
    path, which a preset cannot bring along.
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

    /** Which preset is loaded, by identity. A position in the list goes stale as soon as the user
        presets change (a save or delete here or in another instance), so sessions and A/B slots
        keep this instead and resolve it against the list when they are restored. */
    struct Selection
    {
        juce::String name;      // empty: no preset chosen ("Default")
        bool factory = true;
        juce::File file;        // user presets: the file it came from (not stored in sessions)
    };

    explicit PresetManager (juce::AudioProcessorValueTreeState& state);

    int getNumPresets() const noexcept                     { return (int) presets.size(); }
    const Preset& getPreset (int index) const              { return presets[(size_t) juce::jlimit (0, (int) presets.size() - 1, index)]; }
    int getNumFactoryPresets() const noexcept              { return numFactory; }
    int getCurrentIndex() const noexcept                   { return current; }
    juce::String getCurrentName() const;

    /** True if a parameter that belongs to a sound differs from the current preset (or, with no
        preset chosen, from its default). Uses the same rules as load(), so a preset that was just
        loaded never shows as edited. */
    bool isCurrentModified() const;

    /** Applies a preset (one undo transaction). */
    void load (int index);
    void next();
    void previous();

    /** Saves the current parameter values as a user preset (overwrites the file of the same name). */
    bool saveUser (const juce::String& name);
    /** Name of the user preset that saveUser (name) would overwrite, unless that is the preset that is
        loaded (re-saving it updates it). Empty if the save overwrites nothing. */
    juce::String getPresetReplacedBySaving (const juce::String& name) const;
    bool deleteUser (int index);
    void rescanUserPresets();

    static juce::File getUserPresetFolder();
    /** The file a user preset called `name` is saved to. */
    static juce::File getUserPresetFile (const juce::String& name);
    /** Tests only: keeps the suite away from the user's own presets (an empty File restores the default). */
    static void setUserPresetFolderForTesting (const juce::File& folder);

    Selection getSelection() const;
    /** Selects a preset by identity without applying it; one that is gone selects "Default". */
    void setSelection (const Selection& selection);
    static void writeSelection (juce::XmlElement& xml, const Selection& selection);
    Selection readSelection (const juce::XmlElement& xml) const;

    /** Called on the message thread after a preset was loaded or the list changed. */
    std::function<void()> onChange;

    /** Set by the processor: true while there is a learned path that Hold can freeze. */
    std::function<bool()> hasLearnedPath;

private:
    void addFactoryPresets();
    int indexOf (const Selection& selection) const;
    float targetFor (const Preset& preset, const juce::RangedAudioParameter& param) const;   // normalised

    juce::AudioProcessorValueTreeState& apvts;
    std::vector<juce::RangedAudioParameter*> params;
    std::vector<Preset> presets;
    int numFactory = 0;
    int current = -1;   // -1: no preset chosen yet; the header shows "Default" (a fresh instance is not 'edited')
};
