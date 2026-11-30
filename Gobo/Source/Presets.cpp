#include "Presets.h"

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
}

PresetManager::PresetManager (juce::AudioProcessorValueTreeState& state) : apvts (state)
{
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
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
               .getChildFile ("Szunio").getChildFile ("GOBO").getChildFile ("Presets");
}

void PresetManager::rescanUserPresets()
{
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
    current = juce::jlimit (-1, (int) presets.size() - 1, current);
    if (onChange) onChange();
}

juce::String PresetManager::getCurrentName() const
{
    if (presets.empty()) return {};
    if (current < 0) return "Default";
    return presets[(size_t) juce::jlimit (0, (int) presets.size() - 1, current)].name;
}

void PresetManager::load (int index)
{
    if (presets.empty()) return;
    index = juce::jlimit (0, (int) presets.size() - 1, index);
    const auto& p = presets[(size_t) index];

    if (auto* um = apvts.undoManager)
        um->beginNewTransaction ("Load preset " + p.name);

    // Everything not listed goes back to its default
    for (auto* param : apvts.processor.getParameters())
    {
        auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (param);
        // REF_OFFSET is a measured calibration of this session's routing, not part of a sound:
        // a preset must not move (and so erase) the learned path.
        if (ranged == nullptr || ranged->getParameterID() == "BYPASS" || ranged->getParameterID() == "REF_OFFSET")
            continue;

        float target = ranged->getDefaultValue();
        for (const auto& [id, value] : p.values)
            if (id == ranged->getParameterID())
                target = ranged->convertTo0to1 (value);

        ranged->beginChangeGesture();
        ranged->setValueNotifyingHost (target);
        ranged->endChangeGesture();
    }

    // APVTS writes parameter changes into its (undoable) tree from a timer; flush now so the
    // whole preset load lands in the transaction opened above and undoes as one step.
    juce::ignoreUnused (apvts.copyState());

    current = index;
    if (onChange) onChange();
}

void PresetManager::next()     { load (current < 0 ? 0 : (current + 1) % juce::jmax (1, (int) presets.size())); }
void PresetManager::previous() { load (current < 0 ? (int) presets.size() - 1 : (current - 1 + (int) presets.size()) % juce::jmax (1, (int) presets.size())); }

bool PresetManager::saveUser (const juce::String& rawName)
{
    const auto name = rawName.trim().replaceCharacters ("/\\:*?\"<>|", "_________");
    if (name.isEmpty()) return false;

    juce::XmlElement xml ("GOBO_PRESET");
    xml.setAttribute ("name", name);
    for (auto* param : apvts.processor.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (param))
            if (ranged->getParameterID() != "BYPASS" && ranged->getParameterID() != "REF_OFFSET")
            {
                auto* e = xml.createNewChildElement ("PARAM");
                e->setAttribute ("id", ranged->getParameterID());
                e->setAttribute ("value", ranged->convertFrom0to1 (ranged->getValue()));
            }

    const auto folder = getUserPresetFolder();
    if (! folder.createDirectory()) return false;
    const auto file = folder.getChildFile (name + ".goboPreset");
    if (! xml.writeTo (file)) return false;

    rescanUserPresets();
    for (int i = numFactory; i < (int) presets.size(); ++i)
        if (presets[(size_t) i].name == name) current = i;
    if (onChange) onChange();
    return true;
}

bool PresetManager::deleteUser (int index)
{
    if (index < numFactory || index >= (int) presets.size()) return false;
    const bool ok = presets[(size_t) index].file.deleteFile();
    rescanUserPresets();
    return ok;
}
