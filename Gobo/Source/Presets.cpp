#include "Presets.h"
#include "PluginProcessor.h"
#include "UndoStep.h"

namespace
{
    struct Row
    {
        const char* name;
        float red, res, floorDb;
        int adapt;          // 0 track, 1 learn, 2 hold
        float learn, speed, path;
        int la;             // lookahead index: 0, 1, 3, 10 ms -> 0..3
        int refMode;        // 0 auto, 1 mono sum, 2 dual
        int source;         // 0 playback, 1 close mic
        float prox, fLo, fHi;
        const char* note;
    };

    // Spec section 7. -60 dB reduction == "Full".
    const Row factory[] = {
        { "Beat over Monitors (Vocal)",          -60.0f, 0.60f, -20.0f, 0, 8.0f,  0.45f, 120.0f, 2, 0, 0,  0.0f,   20.0f, 20000.0f, "Hero preset: the beat played on speakers into the vocal mic." },
        { "Headphone Click Bleed",               -60.0f, 0.40f, -24.0f, 0, 6.0f,  0.30f,  30.0f, 1, 1, 0,  0.0f,  400.0f, 20000.0f, "Click leaking out of headphones into a quiet take." },
        { "Wedge Spill (Live Vocal)",            -60.0f, 0.70f, -18.0f, 0, 8.0f,  0.65f, 150.0f, 2, 0, 0,  0.0f,   80.0f, 16000.0f, "Monitor wedge feed in a live vocal mic." },
        { "Podcast Crosstalk",                   -60.0f, 0.50f, -18.0f, 0, 8.0f,  0.60f,  60.0f, 3, 1, 1,  0.0f,   80.0f, 12000.0f, "The other talker's mic as reference. Second-tier mode." },
        { "Gentle Rebalance -9 dB",               -9.0f, 0.00f, -20.0f, 0, 8.0f,  0.50f,  80.0f, 2, 0, 0,  0.0f,   20.0f, 20000.0f, "Exact linear rebalance: turn the bleed down 9 dB." },
        { "Learn & Hold (Static Room)",          -60.0f, 0.60f, -20.0f, 1, 10.0f, 0.50f, 200.0f, 2, 0, 0,  0.0f,   20.0f, 20000.0f, "Learn during the intro, then lock the path." },
        { "Hat out of Snare (Acoustic, partial)", -12.0f, 0.30f, -12.0f, 0, 8.0f,  0.55f,  20.0f, 2, 1, 1, -3.0f, 2000.0f, 20000.0f, "Acoustic cross-bleed: expect partial reduction." },
        { "Analyze Only (Path Meter)",             0.0f, 0.00f, -20.0f, 0, 8.0f,  0.50f, 120.0f, 3, 0, 0,  0.0f,   20.0f, 20000.0f, "Output = input. Shows path, delay, polarity and RT60." },
    };

    // Not part of a sound: Bypass, and Ref offset, a measured calibration of this session's routing.
    // A preset neither stores nor moves them (moving Ref offset would erase the learned path).
    bool isSessionOnly (const juce::String& id) { return id == ids::bypass || id == ids::refOffset; }

    juce::File& userFolderOverride()
    {
        static juce::File folder;   // message thread only (tests)
        return folder;
    }

    juce::String sanitisedName (const juce::String& raw) { return raw.trim().replaceCharacters ("/\\:*?\"<>|", "_________"); }

    // juce::File compares paths the way the platform's file system does: "bravo" and "Bravo" are one file
    // on macOS and Windows, but two different presets on Linux. Folding case everywhere would let a Save
    // of one of them silently overwrite the other there.
    bool sameFile (const juce::File& a, const juce::File& b)
    {
        return a != juce::File() && b != juce::File() && a == b;
    }
}

PresetManager::PresetManager (juce::AudioProcessorValueTreeState& state) : apvts (state)
{
    for (auto* p : apvts.processor.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (p))
            params.push_back (ranged);

    addFactoryPresets();
    rescanUserPresets();
}

void PresetManager::addFactoryPresets()
{
    for (const auto& r : factory)
    {
        Preset p;
        p.name = r.name;
        p.note = r.note;
        p.factory = true;
        p.values = {
            { "REDUCTION", r.red }, { "RESIDUAL", r.res }, { "FLOOR", r.floorDb }, { "ADAPT_MODE", (float) r.adapt },
            { "LEARN_TIME", r.learn }, { "SPEED", r.speed }, { "PATH_LENGTH", r.path }, { "LOOKAHEAD", (float) r.la },
            { "REF_MODE", (float) r.refMode }, { "SOURCE_TYPE", (float) r.source }, { "PROXIMITY_BOUND", r.prox },
            { "FOCUS_LOW", r.fLo }, { "FOCUS_HIGH", r.fHi },
        };
        presets.push_back (std::move (p));
    }
    numFactory = (int) presets.size();
}

juce::File PresetManager::getUserPresetFolder()
{
    if (userFolderOverride() != juce::File())
        return userFolderOverride();

    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
               .getChildFile ("Szunio").getChildFile ("GOBO").getChildFile ("Presets");
}

juce::File PresetManager::getUserPresetFile (const juce::String& name)
{
    const auto clean = sanitisedName (name);
    return clean.isEmpty() ? juce::File() : getUserPresetFolder().getChildFile (clean + ".goboPreset");
}

void PresetManager::setUserPresetFolderForTesting (const juce::File& folder)
{
    userFolderOverride() = folder;
}

void PresetManager::rescanUserPresets()
{
    // The list is rebuilt (and re-sorted), so the current preset is found again by identity
    const auto selected = getSelection();

    presets.resize ((size_t) numFactory);
    const auto folder = getUserPresetFolder();
    if (folder.isDirectory())
    {
        auto files = folder.findChildFiles (juce::File::findFiles, false, "*.goboPreset");
        files.sort();
        for (const auto& f : files)
        {
            auto xml = juce::XmlDocument::parse (f);
            if (xml == nullptr || ! xml->hasTagName ("GOBO_PRESET"))
                continue;
            Preset p;
            p.name = xml->getStringAttribute ("name", f.getFileNameWithoutExtension());
            p.factory = false;
            p.file = f;
            for (auto* e : xml->getChildWithTagNameIterator ("PARAM"))
                p.values.push_back ({ e->getStringAttribute ("id"), (float) e->getDoubleAttribute ("value") });
            presets.push_back (std::move (p));
        }
    }
    current = indexOf (selected);
    if (onChange) onChange();
}

juce::String PresetManager::getCurrentName() const
{
    if (presets.empty()) return {};
    if (current < 0) return "Default";
    return presets[(size_t) juce::jlimit (0, (int) presets.size() - 1, current)].name;
}

//==============================================================================
PresetManager::Selection PresetManager::getSelection() const
{
    if (current < 0 || current >= (int) presets.size())
        return {};
    const auto& p = presets[(size_t) current];
    return { p.name, p.factory, p.file };
}

int PresetManager::indexOf (const Selection& s) const
{
    if (s.name.isEmpty())
        return -1;

    if (s.factory)
    {
        for (int i = 0; i < numFactory; ++i)
            if (presets[(size_t) i].name == s.name)
                return i;
        return -1;
    }

    // A user preset: by its file while this instance knows it (two files may carry the same name),
    // by name when it comes from a session
    for (int i = numFactory; i < (int) presets.size(); ++i)
        if (s.file != juce::File() ? sameFile (presets[(size_t) i].file, s.file) : presets[(size_t) i].name == s.name)
            return i;
    return -1;
}

void PresetManager::setSelection (const Selection& selection)
{
    current = indexOf (selection);
    if (onChange) onChange();
}

void PresetManager::writeSelection (juce::XmlElement& xml, const Selection& s)
{
    xml.setAttribute ("presetName", s.name);
    xml.setAttribute ("presetFactory", s.factory);
}

PresetManager::Selection PresetManager::readSelection (const juce::XmlElement& xml) const
{
    Selection s;
    if (xml.hasAttribute ("presetName"))
    {
        s.name = xml.getStringAttribute ("presetName");
        s.factory = xml.getBoolAttribute ("presetFactory", true);
    }
    else
    {
        // Sessions saved before identities stored a position in [factory..., user presets sorted by file].
        // The factory part is fixed; a position among user presets may name a different preset by now.
        const int legacy = xml.getIntAttribute ("preset", -1);
        if (legacy >= 0 && legacy < numFactory)
            s.name = presets[(size_t) legacy].name;
    }
    return s;
}

//==============================================================================
float PresetManager::targetFor (const Preset& preset, const juce::RangedAudioParameter& param) const
{
    // Everything a preset does not list sits at its default
    for (const auto& [id, value] : preset.values)
        if (id == param.getParameterID())
            return param.convertTo0to1 (value);
    return param.getDefaultValue();
}

bool PresetManager::isCurrentModified() const
{
    if (presets.empty())
        return false;

    static const Preset defaults;   // "Default": no preset chosen, every parameter compared with its default
    const auto& preset = current < 0 ? defaults : presets[(size_t) juce::jlimit (0, (int) presets.size() - 1, current)];
    for (auto* param : params)
    {
        const auto& id = param->getParameterID();
        // Adapt mode is not compared: Learn locks into Hold on its own, and a Hold preset starts in
        // Track when there is no learned path
        if (isSessionOnly (id) || id == ids::adaptMode)
            continue;

        const float target = targetFor (preset, *param), value = param->getValue();
        // Lookahead: the preset sets a minimum (load() never shortens a measured alignment)
        if (id == ids::lookahead ? value < target - 1.0e-3f : std::abs (value - target) > 1.0e-3f)
            return true;
    }
    return false;
}

void PresetManager::load (int index)
{
    if (presets.empty()) return;
    index = juce::jlimit (0, (int) presets.size() - 1, index);
    const auto& p = presets[(size_t) index];

    // Hold freezes this session's learned path. With none (a new song, a fresh instance) it would freeze
    // an empty path and remove nothing until someone noticed, so such a preset starts in Track.
    const bool canHold = hasLearnedPath != nullptr && hasLearnedPath();

    performAsUndoStep (apvts, "Load preset " + p.name, [&]
    {
        for (auto* param : params)
        {
            const auto& id = param->getParameterID();
            if (isSessionOnly (id))
                continue;

            float target = targetFor (p, *param);
            if (id == ids::lookahead)
            {
                // Apply offset puts a measured alignment here when the bleed arrives before the reference.
                // A preset may lengthen the lookahead but never shorten it: the direct path would start
                // before the model window and cancellation would collapse.
                target = juce::jmax (target, param->getValue());
            }
            else if (id == ids::adaptMode && ! canHold
                     && juce::roundToInt (param->convertFrom0to1 (target)) == GoboParams::hold)
            {
                target = param->convertTo0to1 ((float) GoboParams::track);
            }

            param->beginChangeGesture();
            param->setValueNotifyingHost (target);
            param->endChangeGesture();
        }
    });

    current = index;
    if (onChange) onChange();
}

void PresetManager::next()     { load (current < 0 ? 0 : (current + 1) % juce::jmax (1, (int) presets.size())); }
void PresetManager::previous() { load (current < 0 ? (int) presets.size() - 1 : (current - 1 + (int) presets.size()) % juce::jmax (1, (int) presets.size())); }

bool PresetManager::saveUser (const juce::String& rawName)
{
    const auto name = sanitisedName (rawName);
    const auto file = getUserPresetFile (name);
    if (name.isEmpty() || file == juce::File()) return false;

    juce::XmlElement xml ("GOBO_PRESET");
    xml.setAttribute ("name", name);
    for (auto* param : params)
    {
        const auto& id = param->getParameterID();
        if (isSessionOnly (id))
            continue;

        float value = param->convertFrom0to1 (param->getValue());
        // Hold acts on this session's learned path, it is not part of a sound: a preset saved after Learn
        // locked would freeze an empty path in the next session. (A preset that should learn stores Learn.)
        if (id == ids::adaptMode && juce::roundToInt (value) == GoboParams::hold)
            value = (float) GoboParams::track;

        auto* e = xml.createNewChildElement ("PARAM");
        e->setAttribute ("id", id);
        e->setAttribute ("value", value);
    }

    if (! getUserPresetFolder().createDirectory()) return false;
    if (! xml.writeTo (file)) return false;

    rescanUserPresets();
    for (int i = numFactory; i < (int) presets.size(); ++i)
        if (sameFile (presets[(size_t) i].file, file))
            current = i;
    if (onChange) onChange();
    return true;
}

juce::String PresetManager::getPresetReplacedBySaving (const juce::String& name) const
{
    const auto target = getUserPresetFile (name);
    if (target == juce::File())
        return {};

    // Re-saving the preset that is loaded updates it; any other file of that name is somebody's preset
    if (current >= numFactory && current < (int) presets.size() && sameFile (presets[(size_t) current].file, target))
        return {};

    for (int i = numFactory; i < (int) presets.size(); ++i)
        if (sameFile (presets[(size_t) i].file, target))
            return presets[(size_t) i].name;

    // Saved by another instance after this list was read
    return target.existsAsFile() ? target.getFileNameWithoutExtension() : juce::String();
}

bool PresetManager::deleteUser (int index)
{
    if (index < numFactory || index >= (int) presets.size()) return false;
    const bool ok = presets[(size_t) index].file.deleteFile();
    rescanUserPresets();   // a deleted current preset leaves "Default" selected, not its neighbour
    return ok;
}
