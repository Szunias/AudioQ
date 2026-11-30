#include "Presets.h"

namespace
{
    struct Row
    {
        const char* name;
        const char* category;
        int flavour;          // 0 Tape Echo, 1 Dream, 2 Crystal, 3 Grit, 4 Wide, 5 Dub
        float magic, tone, mix, duck;
        const char* note;
    };

    const Row factory[] = {
        { "First Impression",  "Start",  0, 0.40f,  0.00f, 1.0f, 0.50f, "Warm tape echo. Turn MAGIC and listen." },
        { "Vocal Halo",        "Vocal",  1, 0.45f, -0.10f, 1.0f, 0.65f, "Floating space that stays behind the words." },
        { "Slapback Sun",      "Vocal",  0, 0.22f,  0.10f, 1.0f, 0.40f, "Short, bright slap for rock and rockabilly vocals." },
        { "Glass Keys",        "Keys",   2, 0.50f,  0.15f, 1.0f, 0.55f, "Octave shimmer cascades for pianos and plucks." },
        { "Cathedral Choir",   "Keys",   2, 0.85f,  0.00f, 1.0f, 0.60f, "Huge shimmering hall. Pads and choirs." },
        { "Drum Crunch",       "Drums",  3, 0.45f,  0.05f, 1.0f, 0.30f, "Drive and attitude for drum buses." },
        { "Bass Hair",         "Bass",   3, 0.20f, -0.30f, 1.0f, 0.40f, "A little grit so the bass speaks on small speakers." },
        { "Mix Glow",          "Mix",    4, 0.30f,  0.05f, 1.0f, 0.40f, "Width and polish for a mix bus, mono-safe lows." },
        { "Wide Guitars",      "Guitar", 4, 0.60f,  0.00f, 1.0f, 0.45f, "Ensemble width for strummed guitars." },
        { "Dub Throws",        "FX",     5, 0.60f, -0.20f, 1.0f, 0.60f, "Ping-pong echoes. Hold THROW to send a phrase." },
        { "Lo-Fi Memory",      "FX",     0, 0.85f, -0.50f, 1.0f, 0.50f, "Worn tape, wow and dark repeats." },
        { "Ambient Wash",      "FX",     1, 0.90f,  0.00f, 1.0f, 0.80f, "Endless dreamy tail, ducked under the source." },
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
        p.category = r.category;
        p.factory = true;
        p.values = { { "FLAVOUR", (float) r.flavour }, { "MAGIC", r.magic }, { "TONE", r.tone },
                     { "MIX", r.mix }, { "DUCK", r.duck } };
        presets.push_back (std::move (p));
    }
    numFactory = (int) presets.size();
}

juce::File PresetManager::getUserPresetFolder()
{
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
               .getChildFile ("Szunio").getChildFile ("CHARM").getChildFile ("Presets");
}

void PresetManager::rescanUserPresets()
{
    presets.resize ((size_t) numFactory);
    const auto folder = getUserPresetFolder();
    if (folder.isDirectory())
    {
        auto files = folder.findChildFiles (juce::File::findFiles, false, "*.charmPreset");
        files.sort();
        for (const auto& f : files)
        {
            auto xml = juce::XmlDocument::parse (f);
            if (xml == nullptr || ! xml->hasTagName ("CHARM_PRESET"))
                continue;
            Preset p;
            p.name = xml->getStringAttribute ("name", f.getFileNameWithoutExtension());
            p.category = "User";
            p.factory = false;
            p.file = f;
            for (auto* e : xml->getChildWithTagNameIterator ("PARAM"))
            {
                // a missing, malformed or non-finite value falls back to the parameter's default in load()
                const double v = e->getDoubleAttribute ("value", std::numeric_limits<double>::quiet_NaN());
                if (std::isfinite (v))
                    p.values.push_back ({ e->getStringAttribute ("id"), (float) v });
            }
            presets.push_back (std::move (p));
        }
    }
    current = juce::jlimit (0, juce::jmax (0, (int) presets.size() - 1), current);
    if (onChange) onChange();
}

juce::String PresetManager::getCurrentName() const
{
    if (detached) return detachedName.isNotEmpty() ? detachedName : juce::String ("Unsaved");
    if (presets.empty()) return {};
    return presets[(size_t) juce::jlimit (0, (int) presets.size() - 1, current)].name;
}

void PresetManager::load (int index)
{
    if (presets.empty()) return;
    index = juce::jlimit (0, (int) presets.size() - 1, index);
    const auto& p = presets[(size_t) index];

    if (onBeginLoad) onBeginLoad();

    // Tempo settings, output trim and bypass belong to the session, not to the sound
    static const juce::StringArray keep { "BYPASS", "SYNC", "BPM", "OUTPUT", "THROW" };
    for (auto* param : apvts.processor.getParameters())
    {
        auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (param);
        if (ranged == nullptr || keep.contains (ranged->getParameterID()))
            continue;

        float target = ranged->getDefaultValue();
        for (const auto& [id, value] : p.values)
            if (id == ranged->getParameterID() && std::isfinite (value))
                target = ranged->convertTo0to1 (ranged->getNormalisableRange().snapToLegalValue (value));

        ranged->beginChangeGesture();
        ranged->setValueNotifyingHost (target);
        ranged->endChangeGesture();
    }

    current = index;
    detached = false;
    if (onEndLoad) onEndLoad (p.name);
    if (onChange) onChange();
}

void PresetManager::restoreCurrent (const juce::String& name, bool factory, int legacyIndex)
{
    detached = false;
    detachedName = {};
    detachedFactory = false;
    if (name.isNotEmpty())
    {
        int match = -1;
        for (int i = 0; i < (int) presets.size(); ++i)
        {
            const auto& p = presets[(size_t) i];
            if (p.factory != factory || p.name != name) continue;
            // two user files can carry the same name: prefer the one whose file is named after it (what Save writes)
            if (match < 0 || (! p.factory && p.file.getFileNameWithoutExtension() == name)) match = i;
        }
        if (match >= 0) { current = match; return; }
        detached = true;
        detachedName = name;
        detachedFactory = factory;
        current = 0;
        return;   // (no onChange: hosts may restore state off the message thread; the header polls)
    }
    if (legacyIndex >= 0 && legacyIndex < numFactory) { current = legacyIndex; return; }
    detached = true;   // an old session pointing into the user list: that position means nothing here
    current = 0;
}

bool PresetManager::userPresetExists (const juce::String& rawName)
{
    const auto name = rawName.trim().replaceCharacters ("/\\:*?\"<>|", "_________");
    return name.isNotEmpty() && getUserPresetFolder().getChildFile (name + ".charmPreset").existsAsFile();
}

void PresetManager::next()     { load ((current + 1) % juce::jmax (1, (int) presets.size())); }
void PresetManager::previous() { load ((current - 1 + (int) presets.size()) % juce::jmax (1, (int) presets.size())); }

bool PresetManager::saveUser (const juce::String& rawName)
{
    const auto name = rawName.trim().replaceCharacters ("/\\:*?\"<>|", "_________");
    if (name.isEmpty()) return false;

    static const juce::StringArray skip { "BYPASS", "SYNC", "BPM", "OUTPUT", "THROW" };
    juce::XmlElement xml ("CHARM_PRESET");
    xml.setAttribute ("name", name);
    for (auto* param : apvts.processor.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (param))
            if (! skip.contains (ranged->getParameterID()))
            {
                auto* e = xml.createNewChildElement ("PARAM");
                e->setAttribute ("id", ranged->getParameterID());
                e->setAttribute ("value", ranged->convertFrom0to1 (ranged->getValue()));
            }

    const auto folder = getUserPresetFolder();
    if (! folder.createDirectory()) return false;
    if (! xml.writeTo (folder.getChildFile (name + ".charmPreset"))) return false;

    const auto written = folder.getChildFile (name + ".charmPreset");
    rescanUserPresets();
    for (int i = numFactory; i < (int) presets.size(); ++i)
        if (presets[(size_t) i].file == written) current = i;   // by file: names inside files can repeat
    detached = false;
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
