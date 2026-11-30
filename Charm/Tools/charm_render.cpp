/*
    CharmRender: renders every factory preset over matching synthetic material into WAV files
    (dry and processed) and prints loudness / peak metrics. Used for demos and listening checks.

    Usage: CharmRender [--out DIR] [--seconds N] [--magic-sweep]
      --magic-sweep  additionally renders, per flavour, a 12 s full-mix pass with MAGIC swept 0 -> 1
*/

#include "PluginProcessor.h"
#include "CharmSignals.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <cstdio>

namespace
{
using sig::Vec;

void writeWav (const juce::File& f, const std::vector<Vec>& ch, double sr)
{
    f.deleteFile();
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::OutputStream> os (f.createOutputStream().release());
    if (os == nullptr) return;
    auto w = wav.createWriterFor (os, juce::AudioFormatWriterOptions{}.withSampleRate (sr)
                                                                      .withNumChannels ((int) ch.size())
                                                                      .withBitsPerSample (24));
    if (w == nullptr) return;   // (on success the writer owns the stream)
    juce::AudioBuffer<float> b ((int) ch.size(), (int) ch[0].size());
    for (size_t c = 0; c < ch.size(); ++c) b.copyFrom ((int) c, 0, ch[c].data(), (int) ch[c].size());
    w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples());
}

double rmsDb (const Vec& v)
{
    double e = 0; for (auto x : v) e += (double) x * x;
    return 10.0 * std::log10 (e / (double) std::max<size_t> (1, v.size()) + 1e-20);
}
double peakDb (const Vec& v)
{
    double p = 0; for (auto x : v) p = std::max (p, (double) std::abs (x));
    return 20.0 * std::log10 (p + 1e-20);
}

std::vector<Vec> render (const Vec& in, double sr, const std::function<void (CharmAudioProcessor&, double)>& automate)
{
    CharmAudioProcessor p;
    p.setRateAndBufferSizeDetails (sr, 512);
    p.prepareToPlay (sr, 512);
    std::vector<Vec> out (2, Vec (in.size(), 0.0f));
    juce::AudioBuffer<float> io (2, 512);
    juce::MidiBuffer midi;
    for (size_t pos = 0; pos < in.size(); pos += 512)
    {
        const int n = (int) std::min<size_t> (512, in.size() - pos);
        if (automate) automate (p, (double) pos / sr);
        io.setSize (2, n, false, false, true);
        io.copyFrom (0, 0, in.data() + pos, n);
        io.copyFrom (1, 0, in.data() + pos, n);
        p.processBlock (io, midi);
        for (int c = 0; c < 2; ++c) std::copy (io.getReadPointer (c), io.getReadPointer (c) + n, out[(size_t) c].begin() + (long) pos);
    }
    p.releaseResources();
    return out;
}

void setPlain (CharmAudioProcessor& p, const char* id, float v)
{
    auto* prm = p.getAPVTS().getParameter (id);
    prm->setValueNotifyingHost (prm->convertTo0to1 (v));
}
} // namespace

int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init;
    juce::File outDir = juce::File::getCurrentWorkingDirectory().getChildFile ("charm-demo");
    double seconds = 10.0;
    bool sweep = false;
    for (int i = 1; i < argc; ++i)
    {
        const juce::String a (argv[i]);
        if (a == "--out" && i + 1 < argc) outDir = juce::File::getCurrentWorkingDirectory().getChildFile (argv[++i]);
        else if (a == "--seconds" && i + 1 < argc) seconds = juce::String (argv[++i]).getDoubleValue();
        else if (a == "--magic-sweep") sweep = true;
    }
    outDir.createDirectory();
    const double sr = 48000.0;

    auto material = [&] (const juce::String& category) -> Vec
    {
        if (category == "Vocal") return sig::vocal (sr, seconds, 3);
        if (category == "Keys") return sig::pad (sr, seconds);
        if (category == "Drums") return sig::drums (sr, seconds, 120.0, 2);
        if (category == "Bass") return sig::bass (sr, seconds, 120.0);
        if (category == "Guitar") return sig::guitar (sr, seconds);
        if (category == "FX") return sig::add (sig::vocal (sr, seconds, 8), sig::drums (sr, seconds, 90.0, 5, 0.25f));
        return sig::fullMix (sr, seconds);
    };

    CharmAudioProcessor probe;
    auto& presets = probe.getPresets();
    std::printf ("%-20s %-7s %9s %9s %9s %9s\n", "preset", "source", "in RMS", "out RMS", "out peak", "delta");
    for (int i = 0; i < presets.getNumFactoryPresets(); ++i)
    {
        const auto& pr = presets.getPreset (i);
        const auto in = material (pr.category);
        auto out = render (in, sr, [&] (CharmAudioProcessor& p, double t)
        {
            if (t <= 0.0) p.getPresets().load (i);
        });
        const auto stem = juce::String (i + 1).paddedLeft ('0', 2) + "_" + pr.name.removeCharacters (" -'").toLowerCase();
        writeWav (outDir.getChildFile (stem + "_dry.wav"), { in, in }, sr);
        writeWav (outDir.getChildFile (stem + "_charm.wav"), out, sr);
        std::printf ("%-20s %-7s %8.1f  %8.1f  %8.1f  %+8.2f dB\n", pr.name.toRawUTF8(), pr.category.toRawUTF8(),
                     rmsDb (in), rmsDb (out[0]), peakDb (out[0]), rmsDb (out[0]) - rmsDb (in));
    }

    if (sweep)
    {
        const auto in = sig::fullMix (sr, 12.0);
        for (int f = 0; f < charm::numFlavours; ++f)
        {
            auto out = render (in, sr, [&] (CharmAudioProcessor& p, double t)
            {
                if (t <= 0.0) setPlain (p, ParamIDs::flavour, (float) f);
                setPlain (p, ParamIDs::magic, (float) std::min (1.0, t / 11.0));
            });
            writeWav (outDir.getChildFile ("sweep_" + juce::String (charm::flavourName (f)).removeCharacters (" ").toLowerCase() + ".wav"), out, sr);
        }
        std::printf ("MAGIC sweeps written for %d flavours\n", (int) charm::numFlavours);
    }
    std::printf ("files in %s\n", outDir.getFullPathName().toRawUTF8());
    return 0;
}
