/*
    gobo_render — offline render harness.

    Renders GOBO's golden scenarios through the real AudioProcessor and writes,
    per scenario, WAV files you can listen to plus a metrics JSON:

        <out>/<scenario>/mic.wav        what the mic recorded (wanted source + bleed)
        <out>/<scenario>/reference.wav  the bleed source fed to the sidechain
        <out>/<scenario>/output.wav     GOBO's output (latency compensated)
        <out>/<scenario>/removed.wav    what GOBO took out (mic - output)
        <out>/<scenario>/clean.wav      the wanted source alone (ground truth)
        <out>/<scenario>/metrics.json   ERLE, SDR, path readout, CPU

    Usage: gobo_render [--out DIR] [--scenario NAME] [--fs HZ] [--seconds S]
*/

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "PluginProcessor.h"
#include "TestSignals.h"
#include <cstdio>

using sig::Vec;

namespace
{
struct Scenario
{
    juce::String name, description;
    Vec mic, clean, bleed;
    std::vector<Vec> ref;        // sidechain channels
    std::function<void (GoboAudioProcessor&)> setup;
};

void setParam (GoboAudioProcessor& p, const juce::String& id, float v)
{
    if (auto* prm = dynamic_cast<juce::RangedAudioParameter*> (p.getAPVTS().getParameter (id)))
        prm->setValueNotifyingHost (prm->convertTo0to1 (v));
}

Vec delayBy (const Vec& v, int n)
{
    Vec d (v.size(), 0.0f);
    for (size_t i = (size_t) juce::jmax (0, n); i < v.size(); ++i) d[i] = v[i - (size_t) n];
    return d;
}

std::vector<Scenario> makeScenarios (double sr, double seconds)
{
    const int n = (int) (sr * seconds);
    std::vector<Scenario> list;

    // Beat over monitors: count-in (bleed only) then a vocal, room path, stereo beat
    {
        Scenario s;
        s.name = "beat_over_monitors";
        s.description = "Stereo beat played on speakers into a vocal mic (4.1 ms, RT60 0.35 s). 3 s count-in, then vocal at -3 dB re bleed.";
        auto b = sig::beat (sr, n, 11);
        auto pl = sig::roomPath (sr, 4.1, 0.35, 400.0, -18.0f, 7);
        auto pr = sig::roomPath (sr, 4.9, 0.35, 400.0, -19.0f, 8);
        s.bleed = sig::add (sig::convolve (b.first, pl), sig::convolve (b.second, pr));
        s.clean = sig::voice (sr, n, 12);
        sig::scaleTo (s.clean, s.bleed, -3.0);
        for (int i = 0; i < (int) (3.0 * sr) && i < n; ++i) s.clean[(size_t) i] = 0.0f;
        s.mic = sig::add (s.bleed, s.clean);
        s.ref = { b.first, b.second };
        s.setup = [] (GoboAudioProcessor& p) { setParam (p, ids::pathLength, 150.0f); };
        list.push_back (std::move (s));
    }

    // Headphone click bleed into a quiet acoustic take
    {
        Scenario s;
        s.name = "headphone_click";
        s.description = "Metronome click leaking from headphones into a quiet take (0.4 ms, HP 400 Hz, -35 dB); vocal 20 dB above the bleed after a 3 s count-in.";
        Vec click ((size_t) n, 0.0f);
        const int period = (int) (sr * 60.0 / 100.0);
        for (int i = 0; i < n; ++i)
        {
            const int ph = i % period;
            const bool accent = (i / period) % 4 == 0;
            if (ph < (int) (0.012 * sr))
                click[(size_t) i] = (float) (0.6 * std::sin (2.0 * juce::MathConstants<double>::pi * (accent ? 1500.0 : 1000.0) * ph / sr)
                                             * std::exp (-ph / (0.002 * sr)));
        }
        s.bleed = sig::convolve (click, sig::headphonePath (sr, -35.0f));
        s.clean = sig::voice (sr, n, 21, 180.0);
        sig::scaleTo (s.clean, s.bleed, 20.0);
        for (int i = 0; i < (int) (3.0 * sr) && i < n; ++i) s.clean[(size_t) i] = 0.0f;   // count-in
        s.mic = sig::add (s.bleed, s.clean);
        s.ref = { click };
        s.setup = [] (GoboAudioProcessor& p) { setParam (p, ids::pathLength, 30.0f); setParam (p, ids::lookahead, 1.0f); };
        list.push_back (std::move (s));
    }

    // Podcast crosstalk: the other talker's mic is the reference
    {
        Scenario s;
        s.name = "podcast_crosstalk";
        s.description = "Two talkers in one room; host mic picks up the guest (2.6 ms, -14 dB). Guest mic as reference, Close-mic mode.";
        auto host = sig::voice (sr, n, 31, 120.0);
        auto guest = sig::voice (sr, n, 32, 210.0);
        // alternate turns with some overlap
        for (int i = 0; i < n; ++i)
        {
            const double t = i / sr;
            const bool hostTurn = std::fmod (t, 4.0) < 2.3;
            const bool guestTurn = std::fmod (t + 2.0, 4.0) < 2.3;
            host[(size_t) i] *= hostTurn ? 1.0f : 0.0f;
            guest[(size_t) i] *= guestTurn ? 1.0f : 0.0f;
        }
        Vec a ((size_t) (0.03 * sr), 0.0f), bpath ((size_t) (0.03 * sr), 0.0f);
        sig::addTap (a, sr, 2.6, juce::Decibels::decibelsToGain (-14.0f));
        sig::addTap (a, sr, 7.9, juce::Decibels::decibelsToGain (-24.0f));
        sig::addTap (bpath, sr, 2.7, juce::Decibels::decibelsToGain (-15.0f));
        s.clean = host;
        s.bleed = sig::convolve (guest, a);
        s.mic = sig::add (s.clean, s.bleed);
        s.ref = { sig::add (guest, sig::convolve (host, bpath)) };
        s.setup = [] (GoboAudioProcessor& p) { setParam (p, ids::sourceType, 1.0f); setParam (p, ids::pathLength, 40.0f); setParam (p, ids::refMode, 1.0f); };
        list.push_back (std::move (s));
    }

    // Record offset: the DAW placed the recording 187 ms late relative to the reference
    {
        Scenario s;
        s.name = "record_offset_187ms";
        s.description = "Beat bleed with a 187 ms DAW record offset; GOBO's offset finder measures it and Ref Offset re-aligns.";
        auto b = sig::beat (sr, n, 41);
        auto mono = sig::add (b.first, b.second, 1.0f);
        for (auto& x : mono) x *= 0.5f;
        auto bl = sig::convolve (mono, sig::roomPath (sr, 3.0, 0.25, 200.0, -16.0f, 9));
        s.bleed = delayBy (bl, (int) std::round (0.187 * sr));
        s.clean = sig::voice (sr, n, 42);
        sig::scaleTo (s.clean, s.bleed, -6.0);
        for (int i = 0; i < (int) (4.0 * sr) && i < n; ++i) s.clean[(size_t) i] = 0.0f;
        s.mic = sig::add (s.bleed, s.clean);
        s.ref = { mono };
        s.setup = [] (GoboAudioProcessor& p) { setParam (p, ids::refOffset, 185.0f); setParam (p, ids::pathLength, 80.0f); };
        list.push_back (std::move (s));
    }

    return list;
}

void writeWav (const juce::File& f, const Vec& v, double sr)
{
    f.deleteFile();
    std::unique_ptr<juce::OutputStream> os (f.createOutputStream());
    if (os == nullptr) return;
    juce::WavAudioFormat wav;
    auto w = wav.createWriterFor (os, juce::AudioFormatWriterOptions{}.withSampleRate (sr).withNumChannels (1).withBitsPerSample (24));
    if (w == nullptr) return;   // (on success the writer owns the stream)
    juce::AudioBuffer<float> buf (1, (int) v.size());
    buf.copyFrom (0, 0, v.data(), (int) v.size());
    w->writeFromAudioSampleBuffer (buf, 0, buf.getNumSamples());
}

double ratioDb (double a, double b) { return 10.0 * std::log10 ((a + 1e-30) / (b + 1e-30)); }
} // namespace

int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI juceInit;

    juce::File out = juce::File::getCurrentWorkingDirectory().getChildFile ("gobo_render_out");
    juce::String only;
    double sr = 48000.0, seconds = 16.0;
    bool learnHold = false;
    for (int i = 1; i < argc; ++i)
    {
        const juce::String a (argv[i]);
        if (a == "--out" && i + 1 < argc) out = juce::File::getCurrentWorkingDirectory().getChildFile (argv[++i]);
        else if (a == "--scenario" && i + 1 < argc) only = argv[++i];
        else if (a == "--fs" && i + 1 < argc) sr = juce::String (argv[++i]).getDoubleValue();
        else if (a == "--seconds" && i + 1 < argc) seconds = juce::String (argv[++i]).getDoubleValue();
        else if (a == "--learn-hold") learnHold = true;
    }
    out.createDirectory();

    std::printf ("mode: %s\n", learnHold ? "Learn (2.5 s) -> Hold" : "Track");
    std::printf ("%-22s %8s %8s %8s %10s %10s %8s\n", "scenario", "in SDR", "out SDR", "removed", "path ms", "polarity", "CPU %");
    for (auto& s : makeScenarios (sr, seconds))
    {
        if (only.isNotEmpty() && s.name != only) continue;

        GoboAudioProcessor p;
        juce::AudioProcessor::BusesLayout l;
        l.inputBuses.add (juce::AudioChannelSet::mono());
        l.inputBuses.add (s.ref.size() > 1 ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono());
        l.outputBuses.add (juce::AudioChannelSet::mono());
        p.setBusesLayout (l);
        const int block = 512;
        p.setRateAndBufferSizeDetails (sr, block);
        p.prepareToPlay (sr, block);
        if (s.setup) s.setup (p);
        if (learnHold)
        {
            // the recommended workflow: LEARN during the count-in / intro, then the path is held
            setParam (p, ids::learnTime, 2.5f);
            p.startLearn();
        }

        const int n = (int) s.mic.size();
        const int nsc = (int) s.ref.size();
        Vec outV ((size_t) n, 0.0f);
        juce::AudioBuffer<float> buf (1 + nsc, block);
        juce::MidiBuffer midi;
        const auto t0 = juce::Time::getMillisecondCounterHiRes();
        for (int pos = 0; pos < n; pos += block)
        {
            const int m = juce::jmin (block, n - pos);
            buf.setSize (1 + nsc, m, false, false, true);
            buf.copyFrom (0, 0, s.mic.data() + pos, m);
            for (int c = 0; c < nsc; ++c) buf.copyFrom (1 + c, 0, s.ref[(size_t) c].data() + pos, m);
            p.processBlock (buf, midi);
            std::copy (buf.getReadPointer (0), buf.getReadPointer (0) + m, outV.begin() + pos);
        }
        const double cpu = (juce::Time::getMillisecondCounterHiRes() - t0) / (seconds * 1000.0) * 100.0;

        // latency-compensate the output for listening and metrics
        const int L = p.getLatencySamples();
        Vec aligned ((size_t) n, 0.0f), removed ((size_t) n, 0.0f);
        for (int i = 0; i + L < n; ++i) aligned[(size_t) i] = outV[(size_t) (i + L)];
        for (int i = 0; i < n; ++i) removed[(size_t) i] = s.mic[(size_t) i] - aligned[(size_t) i];

        // metrics over the last half (after learning)
        const int a = n / 2, b = n - L;
        double es = 0, eIn = 0, eOut = 0, eb = 0, eRes = 0;
        for (int i = a; i < b; ++i)
        {
            const double c = s.clean[(size_t) i];
            es += c * c;
            eIn += (s.mic[(size_t) i] - c) * (s.mic[(size_t) i] - c);
            eOut += (aligned[(size_t) i] - c) * (aligned[(size_t) i] - c);
            eb += (double) s.bleed[(size_t) i] * s.bleed[(size_t) i];
            eRes += (aligned[(size_t) i] - c) * (aligned[(size_t) i] - c);
        }
        const double sdrIn = ratioDb (es, eIn), sdrOut = ratioDb (es, eOut), erle = ratioDb (eb, eRes);
        const auto pa = p.analysePath (0);

        auto dir = out.getChildFile (s.name + (learnHold ? "_learn_hold" : ""));
        dir.createDirectory();
        writeWav (dir.getChildFile ("mic.wav"), s.mic, sr);
        writeWav (dir.getChildFile ("reference.wav"), s.ref[0], sr);
        writeWav (dir.getChildFile ("output.wav"), aligned, sr);
        writeWav (dir.getChildFile ("removed.wav"), removed, sr);
        writeWav (dir.getChildFile ("clean.wav"), s.clean, sr);

        juce::DynamicObject::Ptr m = new juce::DynamicObject();
        m->setProperty ("scenario", s.name);
        m->setProperty ("description", s.description);
        m->setProperty ("mode", learnHold ? "learn_hold" : "track");
        m->setProperty ("sampleRate", sr);
        m->setProperty ("latencySamples", L);
        m->setProperty ("sdrInDb", sdrIn);
        m->setProperty ("sdrOutDb", sdrOut);
        m->setProperty ("bleedRemovedDb", erle);
        m->setProperty ("pathDelayMs", pa.valid ? pa.delayMs : 0.0);
        m->setProperty ("pathPolarity", pa.valid ? (pa.inverted ? "-" : "+") : "n/a");
        m->setProperty ("pathRt60s", pa.rt60);
        m->setProperty ("cpuPercentOneCore", cpu);
        dir.getChildFile ("metrics.json").replaceWithText (juce::JSON::toString (juce::var (m.get())));

        std::printf ("%-22s %7.1f %8.1f %8.1f %10.2f %10s %8.2f\n", s.name.toRawUTF8(), sdrIn, sdrOut, erle,
                     pa.valid ? pa.delayMs : 0.0, pa.valid ? (pa.inverted ? "-" : "+") : "n/a", cpu);
    }
    std::printf ("\nWAV files and metrics written to %s\n", out.getFullPathName().toRawUTF8());
    return 0;
}
