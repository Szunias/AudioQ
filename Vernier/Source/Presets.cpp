#include "Presets.h"
#include "PluginProcessor.h"

namespace
{
    using vparams::bandId;
    namespace ids = vparams::ids;

    struct FactoryBand
    {
        int shape;            // index into vparams::shapeNames()
        float freq, gain, q;
        int slope = 1;        // index into vparams::slopeNames(): 1 = 12 dB/oct
        int place = 0;        // Stereo
        bool dynamic = false;
        float range = -6.0f, thresh = -24.0f, ratio = 4.0f, attack = 10.0f, release = 150.0f;
    };
    struct FactoryPreset { const char* name; const char* category; std::vector<FactoryBand> bands; float gainScale = 100.0f; bool autoGain = false; };

    enum { bell, lowShelf, highShelf, lowCut, highCut, notch, bandPass, tiltShelf, flatTilt };
    enum { s6, s12, s18, s24, s30, s36, s48, s72, s96, brick };
    enum { stereo, left, right, mid, side };

    const std::vector<FactoryPreset>& factory()
    {
        static const std::vector<FactoryPreset> p {
            { "Default", "Start", {} },
            { "Vocal Clarity", "Vocal", { { lowCut, 85, 0, 0.71f, s24 }, { bell, 280, -2.5f, 1.2f }, { bell, 3200, 2.0f, 0.8f },
                                          { highShelf, 11000, 2.5f, 0.7f } } },
            { "Vocal De-Harsh (dynamic)", "Vocal", { { lowCut, 80, 0, 0.71f, s24 },
                                          { bell, 3400, 0, 3.0f, s12, stereo, true, -6, -30, 4, 3, 80 },
                                          { bell, 7200, 0, 4.0f, s12, stereo, true, -8, -34, 6, 1, 60 } } },
            { "Kick Punch", "Drums", { { lowCut, 28, 0, 0.71f, s48 }, { bell, 62, 3.0f, 1.4f }, { bell, 380, -4.0f, 2.0f },
                                       { bell, 4200, 3.0f, 1.2f } } },
            { "Snare Body and Crack", "Drums", { { lowCut, 70, 0, 0.71f, s24 }, { bell, 200, 2.5f, 1.5f }, { bell, 900, -2.0f, 2.5f },
                                                 { highShelf, 6500, 3.0f, 0.8f } } },
            { "Bass Tight", "Bass", { { lowCut, 32, 0, 0.71f, s36 }, { bell, 90, 1.5f, 1.0f }, { bell, 250, -3.0f, 1.6f },
                                      { bell, 1000, 2.0f, 1.5f } } },
            { "Bass Even Lows (dynamic)", "Bass", { { lowCut, 28, 0, 0.71f, s24 },
                                                    { bell, 70, 0, 1.6f, s12, stereo, true, -5, -18, 4, 15, 160 } } },
            { "Acoustic Guitar", "Instruments", { { lowCut, 90, 0, 0.71f, s18 }, { bell, 220, -3.0f, 1.0f }, { bell, 2500, 1.5f, 1.0f },
                                                  { highShelf, 9000, 2.0f, 0.7f } } },
            { "Piano Open", "Instruments", { { lowShelf, 120, -1.5f, 0.7f }, { bell, 600, -1.5f, 0.9f }, { highShelf, 7000, 2.0f, 0.7f } } },
            { "Mix Rumble Cleanup", "Mix", { { lowCut, 25, 0, 0.71f, s48 }, { lowCut, 120, 0, 0.71f, s12, side } } },
            { "Master Gentle Air", "Master", { { lowShelf, 45, 0.8f, 0.7f }, { highShelf, 12000, 1.5f, 0.6f } }, 100.0f, true },
            { "Master Wider Top (mid/side)", "Master", { { lowCut, 140, 0, 0.71f, s12, side }, { highShelf, 6000, 2.0f, 0.7f, s12, side },
                                                         { bell, 250, -1.0f, 0.8f, s12, mid } } },
            { "Master Tilt Brighter", "Master", { { flatTilt, 1000, 3.0f, 1.0f } } },
            { "Sibilance Control (dynamic)", "Repair", { { bell, 6800, 0, 3.5f, s12, stereo, true, -9, -36, 8, 0.5f, 50 } } },
            { "Hum Removal 50 Hz", "Repair", { { notch, 50, 0, 12, s12 }, { notch, 100, 0, 12, s12 }, { notch, 150, 0, 12, s12 },
                                               { notch, 200, 0, 12, s12 } } },
            { "Hum Removal 60 Hz", "Repair", { { notch, 60, 0, 12, s12 }, { notch, 120, 0, 12, s12 }, { notch, 180, 0, 12, s12 },
                                               { notch, 240, 0, 12, s12 } } },
            { "Telephone", "Creative", { { bandPass, 1300, 0, 0.6f, s24 }, { bell, 2200, 4.0f, 1.5f } } },
        };
        return p;
    }

    juce::File& folderOverride() { static juce::File f; return f; }

    /** Puts a plain value into a SOUND tree as the parameter's normalised value. */
    void setParam (juce::ValueTree& sound, juce::AudioProcessorValueTreeState& s, const juce::String& id, float plain)
    {
        if (auto* p = s.getParameter (id))
            sound.setProperty (id, p->convertTo0to1 (plain), nullptr);
    }
}

//==============================================================================
PresetManager::PresetManager (VernierAudioProcessor& p) : proc (p)
{
    rescan();
    loadedSound = proc.captureSound();
}

juce::File PresetManager::userFolder()
{
    if (folderOverride() != juce::File()) return folderOverride();
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
        .getChildFile ("Szunio").getChildFile ("VERNIER").getChildFile ("Presets");
}

void PresetManager::setUserFolderOverride (const juce::File& f) { folderOverride() = f; }

void PresetManager::rescan()
{
    entries.clear();
    for (const auto& f : factory())
        entries.push_back ({ f.name, f.category, true, {} });
    auto folder = userFolder();
    if (folder.isDirectory())
    {
        auto files = folder.findChildFiles (juce::File::findFiles, false, "*.vernierPreset");
        std::sort (files.begin(), files.end(), [] (const juce::File& a, const juce::File& b)
                   { return a.getFileNameWithoutExtension().compareNatural (b.getFileNameWithoutExtension()) < 0; });
        for (const auto& f : files)
            entries.push_back ({ f.getFileNameWithoutExtension(), "User", false, f });
    }
    // keep the selection by name (the list order can change)
    const auto name = getCurrentName();
    for (int i = 0; i < (int) entries.size(); ++i)
        if (entries[(size_t) i].name == name) { currentIndex = i; return; }
}

void PresetManager::load (int index)
{
    rescan();
    if (index < 0 || index >= (int) entries.size()) return;
    const auto& e = entries[(size_t) index];
    auto& s = proc.getAPVTS();

    if (e.factory)
    {
        // the whole target sound (every parameter the preset does not set at its default), written in one go:
        // only what changes is written, bands turning off first and bands turning on last (restoreSound)
        const auto& f = factory()[(size_t) index];
        juce::ValueTree sound ("SOUND");
        for (int b = 0; b < (int) f.bands.size() && b < vparams::kNumBands; ++b)
        {
            const auto& fb = f.bands[(size_t) b];
            setParam (sound, s, bandId (b, ids::used), 1.0f);
            setParam (sound, s, bandId (b, ids::on), 1.0f);
            setParam (sound, s, bandId (b, ids::shape), (float) fb.shape);
            setParam (sound, s, bandId (b, ids::freq), fb.freq);
            setParam (sound, s, bandId (b, ids::gain), fb.gain);
            setParam (sound, s, bandId (b, ids::q), fb.q);
            setParam (sound, s, bandId (b, ids::slope), (float) fb.slope);
            setParam (sound, s, bandId (b, ids::place), (float) fb.place);
            setParam (sound, s, bandId (b, ids::dyn), fb.dynamic ? 1.0f : 0.0f);
            setParam (sound, s, bandId (b, ids::range), fb.range);
            setParam (sound, s, bandId (b, ids::thresh), fb.thresh);
            setParam (sound, s, bandId (b, ids::ratio), fb.ratio);
            setParam (sound, s, bandId (b, ids::attack), fb.attack);
            setParam (sound, s, bandId (b, ids::release), fb.release);
        }
        setParam (sound, s, ids::gainScale, f.gainScale);
        setParam (sound, s, ids::autoGain, f.autoGain ? 1.0f : 0.0f);
        proc.restoreSound (sound, "Load preset " + juce::String (f.name));
    }
    else
    {
        auto xml = juce::XmlDocument::parse (e.file);
        if (xml == nullptr) return;
        proc.restoreSound (juce::ValueTree::fromXml (*xml), "Load preset " + e.name);
    }
    markLoaded (index);
}

void PresetManager::markLoaded (int index)
{
    const auto sound = proc.captureSound();
    const juce::ScopedLock sl (lock);
    currentIndex = index;
    currentName = entries[(size_t) index].name;
    loadedSound = sound;
}

juce::String PresetManager::getCurrentName() const
{
    const juce::ScopedLock sl (lock);
    return currentName;
}

std::pair<juce::String, juce::ValueTree> PresetManager::getLoadedInfo() const
{
    const juce::ScopedLock sl (lock);
    return { currentName, loadedSound.createCopy() };
}

bool PresetManager::saveUser (const juce::String& rawName)
{
    const auto name = juce::File::createLegalFileName (rawName.trim());
    if (name.isEmpty()) return false;
    auto folder = userFolder();
    if (! folder.isDirectory() && ! folder.createDirectory()) return false;
    auto file = folder.getChildFile (name + ".vernierPreset");
    auto xml = proc.captureSound().createXml();
    if (xml == nullptr || ! xml->writeTo (file)) return false;
    rescan();
    for (int i = 0; i < (int) entries.size(); ++i)
        if (! entries[(size_t) i].factory && entries[(size_t) i].name == name) { markLoaded (i); break; }
    return true;
}

void PresetManager::next()
{
    rescan();
    if (! entries.empty()) load ((currentIndex + 1) % (int) entries.size());
}

void PresetManager::previous()
{
    rescan();
    if (! entries.empty()) load ((currentIndex - 1 + (int) entries.size()) % (int) entries.size());
}

void PresetManager::restoreName (const juce::String& name, const juce::ValueTree& soundAsLoaded)
{
    // a session saved before the sound was stored with the name counts as unmodified
    const auto sound = soundAsLoaded.isValid() && soundAsLoaded.hasType ("SOUND") ? soundAsLoaded : proc.captureSound();
    {
        const juce::ScopedLock sl (lock);
        currentName = name.isNotEmpty() ? name : juce::String ("Default");
        loadedSound = sound;
    }
    rescan();
}

bool PresetManager::isModified() const
{
    const auto now = proc.captureSound();
    juce::ValueTree loaded;
    {
        const juce::ScopedLock sl (lock);
        loaded = loadedSound;
    }
    for (int i = 0; i < now.getNumProperties(); ++i)
    {
        const auto id = now.getPropertyName (i);
        const float a = (float) now.getProperty (id), b = (float) loaded.getProperty (id, a);
        if (std::abs (a - b) > 1.0e-5f) return true;
    }
    return false;
}
