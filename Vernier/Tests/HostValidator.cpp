/*
    HostValidator — loads the built VST3 the way a DAW does and hammers it.

    Modelled on the checks pluginval performs, plus a few stricter ones:
      1. scan + instantiate, report metadata, bus layouts, latency
      2. every sample rate x block size combination: output finite (no sample dropped to 0) and bounded
      3. randomly varying block sizes (incl. 1 sample and 0 samples)
      4. parameter fuzzing every block + automation from a second thread
      5. state round trip: identical parameters AND bit-identical audio
      6. bypass + reset + release/prepare cycles, latency stays consistent
      7. sidechain bus enable/disable
      8. editor open/close/resize cycles (run under a display, e.g. xvfb-run)
      9. realtime-factor benchmark

    Usage: HostValidator <path-to-plugin.vst3> [--no-gui] [--seconds N]
    Exit code 0 = all passed.
*/

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <atomic>
#include <cstdio>
#include <thread>

namespace
{
int failures = 0;
int checks   = 0;

void expect (bool ok, const juce::String& what)
{
    ++checks;
    if (! ok)
    {
        ++failures;
        std::printf ("  FAIL: %s\n", what.toRawUTF8());
    }
}

void section (const char* name) { std::printf ("\n[%s]\n", name); }

struct BufferStats
{
    bool finite = true;
    float peak = 0.0f;
};

BufferStats stats (const juce::AudioBuffer<float>& b, int numCh, int n)
{
    BufferStats s;
    for (int ch = 0; ch < juce::jmin (numCh, b.getNumChannels()); ++ch)
    {
        auto* d = b.getReadPointer (ch);
        for (int i = 0; i < n; ++i)
        {
            if (! std::isfinite (d[i])) s.finite = false;
            else s.peak = juce::jmax (s.peak, std::abs (d[i]));
        }
    }
    return s;
}

/** Output samples that are exactly 0 where the input was not, from block offset `from` on. VERNIER's output stage
    turns a NaN / inf into 0, so "finite" alone cannot see a module that diverged; with noise in, a 0 out happens
    only through that repair once the latency (linear-phase modes) has passed - callers skip the reported latency
    plus 10 ms. */
int zeroedSamples (const juce::AudioBuffer<float>& in, const juce::AudioBuffer<float>& out, int numCh, int from, int n)
{
    int z = 0;
    for (int ch = 0; ch < juce::jmin (numCh, in.getNumChannels(), out.getNumChannels()); ++ch)
        for (int i = juce::jmax (0, from); i < n; ++i)
            z += (out.getSample (ch, i) == 0.0f && in.getSample (ch, i) != 0.0f) ? 1 : 0;
    return z;
}

void fillNoise (juce::AudioBuffer<float>& b, juce::Random& r, float level, int n)
{
    for (int ch = 0; ch < b.getNumChannels(); ++ch)
    {
        auto* d = b.getWritePointer (ch);
        for (int i = 0; i < n; ++i)
            d[i] = (r.nextFloat() * 2.0f - 1.0f) * level;
    }
}

/** Parameter id -> value pairs inside a hosted plugin's state (JUCE APVTS layout). */
juce::StringPairArray paramsInState (const juce::MemoryBlock& hostState)
{
    juce::StringPairArray out;
    auto outer = juce::AudioProcessor::getXmlFromBinary (hostState.getData(), (int) hostState.getSize());
    if (outer == nullptr) return out;
    for (auto* c : outer->getChildIterator())
    {
        if (! c->hasTagName ("IComponent")) continue;
        juce::MemoryBlock inner;
        inner.fromBase64Encoding (c->getAllSubText());
        if (auto px = juce::AudioProcessor::getXmlFromBinary (inner.getData(), (int) inner.getSize()))
            for (auto* e : px->getChildWithTagNameIterator ("PARAM"))
                out.set (e->getStringAttribute ("id"), e->getStringAttribute ("value"));
    }
    return out;
}

std::unique_ptr<juce::AudioPluginInstance> load (juce::AudioPluginFormatManager& fm,
                                                 const juce::PluginDescription& desc,
                                                 double sr, int bs)
{
    juce::String err;
    auto inst = fm.createPluginInstance (desc, sr, bs, err);
    if (inst == nullptr)
        std::printf ("  could not instantiate: %s\n", err.toRawUTF8());
    return inst;
}

int totalChannels (juce::AudioProcessor& p)
{
    return juce::jmax (p.getTotalNumInputChannels(), p.getTotalNumOutputChannels());
}

/** Renders `seconds` of deterministic noise (main + sidechain) and returns the output. */
juce::AudioBuffer<float> renderDeterministic (juce::AudioPluginInstance& p, double sr, int bs, double seconds, int seed)
{
    p.setRateAndBufferSizeDetails (sr, bs);
    p.prepareToPlay (sr, bs);

    const int total = (int) (sr * seconds);
    const int nch = totalChannels (p);
    juce::AudioBuffer<float> out (juce::jmax (1, p.getTotalNumOutputChannels()), total);
    juce::AudioBuffer<float> io (nch, bs);
    juce::MidiBuffer midi;
    juce::Random r (seed);

    for (int pos = 0; pos < total; pos += bs)
    {
        const int n = juce::jmin (bs, total - pos);
        io.setSize (nch, n, false, false, true);
        for (int ch = 0; ch < nch; ++ch)
        {
            auto* d = io.getWritePointer (ch);
            for (int i = 0; i < n; ++i)
            {
                const double t = (pos + i) / sr;
                d[i] = 0.3f * (r.nextFloat() * 2.0f - 1.0f)
                     + 0.2f * (float) std::sin (2.0 * juce::MathConstants<double>::pi * (220.0 * (ch + 1)) * t);
            }
        }
        p.processBlock (io, midi);
        for (int ch = 0; ch < out.getNumChannels(); ++ch)
            out.copyFrom (ch, pos, io, ch, 0, n);
    }
    p.releaseResources();
    return out;
}

} // namespace

int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI juceInit;

    if (argc < 2)
    {
        std::printf ("usage: HostValidator <plugin.vst3> [--no-gui] [--seconds N]\n");
        return 2;
    }

    const juce::String path = juce::File::getCurrentWorkingDirectory().getChildFile (argv[1]).getFullPathName();
    bool withGui = true;
    bool withDesktop = false;
    double seconds = 2.0;
    for (int i = 2; i < argc; ++i)
    {
        juce::String a (argv[i]);
        if (a == "--no-gui") withGui = false;
        if (a == "--desktop") withDesktop = true;
        if (a == "--seconds" && i + 1 < argc) seconds = juce::String (argv[++i]).getDoubleValue();
    }

    juce::AudioPluginFormatManager fm;
    fm.addFormat (new juce::VST3PluginFormat());

    juce::OwnedArray<juce::PluginDescription> types;
    juce::VST3PluginFormat vst3;
    vst3.findAllTypesForFile (types, path);

    section ("scan");
    expect (types.size() == 1, "exactly one plugin type in bundle (found " + juce::String (types.size()) + ")");
    if (types.isEmpty())
    {
        std::printf ("\nRESULT: %d/%d checks failed\n", failures + 1, checks);
        return 1;
    }

    const auto desc = *types[0];
    std::printf ("  %s by %s, version %s, category %s, uid %08x\n",
                 desc.name.toRawUTF8(), desc.manufacturerName.toRawUTF8(), desc.version.toRawUTF8(),
                 desc.category.toRawUTF8(), (unsigned) desc.uniqueId);
    expect (! desc.isInstrument, "registered as an effect");

    auto plugin = load (fm, desc, 48000.0, 512);
    expect (plugin != nullptr, "instantiates");
    if (plugin == nullptr)
    {
        std::printf ("\nRESULT: %d/%d checks failed\n", failures, checks);
        return 1;
    }

    {
        section ("metadata");
        auto& params = plugin->getParameters();
        std::printf ("  %d parameters, %d input buses, %d output buses, latency %d, tail %.3f s\n",
                     params.size(), plugin->getBusCount (true), plugin->getBusCount (false),
                     plugin->getLatencySamples(), plugin->getTailLengthSeconds());
        expect (params.size() > 0, "exposes parameters");

        juce::StringArray names;
        for (auto* p : params)
        {
            const auto name = p->getName (64);
            expect (name.isNotEmpty(), "parameter has a name");
            expect (! names.contains (name), "parameter names are unique: " + name);
            names.add (name);

            const float def = p->getDefaultValue();
            expect (def >= 0.0f && def <= 1.0f, "default in [0,1]: " + name);

            // text <-> value round trip
            for (float v : { 0.0f, 0.25f, 0.5f, 1.0f })
            {
                const auto text = p->getText (v, 64);
                expect (text.isNotEmpty(), "getText non-empty: " + name);
                const float back = p->getValueForText (text);
                expect (std::isfinite (back) && back >= 0.0f && back <= 1.0f, "getValueForText in range: " + name + " '" + text + "'");
                // a typed value must land on the displayed setting (stepped/choice params may quantise)
                expect (std::abs (back - v) < 0.01f || p->getText (back, 64) == text,
                        "getValueForText round-trips: " + name + " '" + text + "' -> " + juce::String (back, 3));
            }
        }

        for (int i = 0; i < plugin->getBusCount (true); ++i)
            if (auto* bus = plugin->getBus (true, i))
                std::printf ("  in  bus %d '%s' %s enabled=%d\n", i, bus->getName().toRawUTF8(),
                             bus->getCurrentLayout().getDescription().toRawUTF8(), (int) bus->isEnabled());
        for (int i = 0; i < plugin->getBusCount (false); ++i)
            if (auto* bus = plugin->getBus (false, i))
                std::printf ("  out bus %d '%s' %s\n", i, bus->getName().toRawUTF8(),
                             bus->getCurrentLayout().getDescription().toRawUTF8());
    }

    {
        section ("sample rates x block sizes");
        juce::Random r (42);
        int combos = 0;
        for (double sr : { 8000.0, 11025.0, 44100.0, 48000.0, 88200.0, 96000.0, 192000.0 })   // (8 / 11.025 kHz: voice, games)
            for (int bs : { 1, 16, 64, 100, 256, 512, 1024, 4096 })
            {
                plugin->setRateAndBufferSizeDetails (sr, bs);
                plugin->prepareToPlay (sr, bs);
                juce::AudioBuffer<float> io (totalChannels (*plugin), bs), in (totalChannels (*plugin), bs);
                juce::MidiBuffer midi;
                bool finite = true;
                float peak = 0.0f;
                int zeroed = 0;
                const int settle = (int) (0.01 * sr) + plugin->getLatencySamples();
                const int blocks = juce::jmax (4, (int) (sr * 0.25 / bs));
                for (int b = 0; b < blocks; ++b)
                {
                    fillNoise (io, r, 0.5f, bs);
                    in.makeCopyOf (io, true);
                    plugin->processBlock (io, midi);
                    auto s = stats (io, plugin->getTotalNumOutputChannels(), bs);
                    finite &= s.finite;
                    peak = juce::jmax (peak, s.peak);
                    zeroed += zeroedSamples (in, io, plugin->getTotalNumOutputChannels(), settle - b * bs, bs);
                }
                plugin->releaseResources();
                expect (finite && zeroed == 0, "finite output (" + juce::String (zeroed) + " samples zeroed) at " + juce::String (sr) + " Hz / " + juce::String (bs));
                expect (peak < 8.0f, "bounded output at " + juce::String (sr) + " Hz / " + juce::String (bs) + " peak " + juce::String (peak));
                ++combos;
            }
        std::printf ("  %d combinations\n", combos);
    }

    {
        section ("variable block sizes");
        juce::Random r (7);
        const int maxBs = 1024;
        plugin->setRateAndBufferSizeDetails (48000.0, maxBs);
        plugin->prepareToPlay (48000.0, maxBs);
        juce::AudioBuffer<float> io (totalChannels (*plugin), maxBs), in (totalChannels (*plugin), maxBs);
        juce::MidiBuffer midi;
        bool finite = true;
        int zeroed = 0, pos = 0;
        for (int b = 0; b < 2000; ++b)
        {
            const int n = r.nextInt (6) == 0 ? r.nextInt (3) : 1 + r.nextInt (maxBs);  // includes 0 and 1
            io.setSize (io.getNumChannels(), n, false, false, true);
            fillNoise (io, r, 0.5f, n);
            in.makeCopyOf (io, true);
            plugin->processBlock (io, midi);
            finite &= stats (io, plugin->getTotalNumOutputChannels(), n).finite;
            zeroed += zeroedSamples (in, io, plugin->getTotalNumOutputChannels(), 480 + plugin->getLatencySamples() - pos, n);   // (after latency + 10 ms)
            pos = juce::jmin (pos + n, 1 << 20);
        }
        plugin->releaseResources();
        expect (finite && zeroed == 0, "finite output with random block sizes (" + juce::String (zeroed) + " samples zeroed)");
    }

    {
        section ("parameter fuzz + concurrent automation");
        juce::Random r (99);
        auto& params = plugin->getParameters();
        plugin->setRateAndBufferSizeDetails (48000.0, 256);
        plugin->prepareToPlay (48000.0, 256);

        std::atomic<bool> stop { false };
        std::thread automator ([&]
        {
            juce::Random tr (1234);
            while (! stop.load())
            {
                auto* p = params[tr.nextInt (params.size())];
                p->setValueNotifyingHost (tr.nextFloat());
                std::this_thread::yield();
            }
        });

        juce::AudioBuffer<float> io (totalChannels (*plugin), 256);
        juce::MidiBuffer midi;
        bool finite = true;
        float peak = 0.0f;
        for (int b = 0; b < 3000; ++b)
        {
            if (b % 8 == 0)
                for (auto* p : params)
                    if (r.nextInt (3) == 0)
                        p->setValue (r.nextFloat());
            fillNoise (io, r, 0.7f, 256);
            plugin->processBlock (io, midi);
            auto s = stats (io, plugin->getTotalNumOutputChannels(), 256);
            finite &= s.finite;
            peak = juce::jmax (peak, s.peak);
        }
        stop = true;
        automator.join();
        plugin->releaseResources();
        expect (finite, "finite output under parameter fuzzing");
        std::printf ("  peak under fuzz %.3f (%.1f dBFS)\n", peak, juce::Decibels::gainToDecibels (peak));
        // Random settings stack up to 24 bands of +30 dB with output gain on top, so a loud but correct
        // result reaches tens of dBFS; what this catches is a filter that diverges (it would run away to
        // 1e5 within a few blocks). VernierTests V8 holds every block to the bound its settings allow.
        expect (peak < 1.0e5f, "no runaway output under parameter fuzzing (peak below 100 dBFS)");

        for (auto* p : params)
            p->setValueNotifyingHost (p->getDefaultValue());
        for (int k = 0; k < 25; ++k)   // let the host deliver everything the automation thread queued
            juce::MessageManager::getInstance()->runDispatchLoopUntil (20);
    }

    {
        section ("state round trip");
        juce::Random r (5);
        // A fresh instance: the fuzzed one can still receive values queued by the concurrent-automation thread
        // through the host's parameter dispatcher at an unpredictable moment, which made this check flaky.
        auto original = load (fm, desc, 48000.0, 512);
        expect (original != nullptr, "fresh instance for the state test");
        auto* subject = original != nullptr ? original.get() : plugin.get();
        auto& params = subject->getParameters();
        // As in a host: change parameters while the processor is active; a VST3 processor
        // receives them inside process().
        {
            subject->setRateAndBufferSizeDetails (48000.0, 512);
            subject->prepareToPlay (48000.0, 512);
            // (THROW is a momentary performance control: a session restores it released, so it is not part of
            // the state a restored instance has to reproduce)
            for (auto* p : params)
                if (p != subject->getBypassParameter() && p->getName (32) != "Throw")
                    p->setValueNotifyingHost (r.nextFloat());
            juce::AudioBuffer<float> io (totalChannels (*subject), 512);
            juce::MidiBuffer midi;
            for (int b = 0; b < 8; ++b) { io.clear(); subject->processBlock (io, midi); }
            subject->releaseResources();
        }
        for (int k = 0; k < 10; ++k)
            juce::MessageManager::getInstance()->runDispatchLoopUntil (20);

        juce::MemoryBlock state;
        subject->getStateInformation (state);
        expect (state.getSize() > 0, "state not empty");
        if (std::getenv ("HV_DEBUG"))
        {
            std::printf ("  state %d bytes; first param host value %.4f\n", (int) state.getSize(), params[0]->getValue());
            auto xml = juce::AudioProcessor::getXmlFromBinary (state.getData(), (int) state.getSize());
            if (xml != nullptr) std::printf ("  outer xml tag %s, %d children\n", xml->getTagName().toRawUTF8(), xml->getNumChildElements());
            if (xml != nullptr) for (auto* c : xml->getChildIterator())
            {
                std::printf ("    child %s (%d chars)\n", c->getTagName().toRawUTF8(), c->getAllSubText().length());
                juce::MemoryBlock inner;
                inner.fromBase64Encoding (c->getAllSubText());
                std::printf ("    inner %d bytes, starts: %s\n", (int) inner.getSize(), juce::String::toHexString (inner.getData(), juce::jmin (16, (int) inner.getSize())).toRawUTF8());
                if (auto px = juce::AudioProcessor::getXmlFromBinary (inner.getData(), (int) inner.getSize()))
                {
                    int shown = 0;
                    for (auto* e : px->getChildIterator()) if (shown++ < 4) std::printf ("      %s id=%s value=%s\n", e->getTagName().toRawUTF8(), e->getStringAttribute ("id").toRawUTF8(), e->getStringAttribute ("value").toRawUTF8());
                }
                else std::printf ("    inner is not JUCE xml-binary\n");
            }
        }

        auto second = load (fm, desc, 48000.0, 512);
        expect (second != nullptr, "second instance");
        if (second != nullptr)
        {
            second->setStateInformation (state.getData(), (int) state.getSize());
            // let the wrapper deliver its parameter updates the way a host's message loop would
            for (int k = 0; k < 10; ++k)
                juce::MessageManager::getInstance()->runDispatchLoopUntil (20);
            auto& p2 = second->getParameters();
            expect (p2.size() == params.size(), "same parameter count");

            // Compare what the plugin itself saved with what the restored plugin saves back
            juce::MemoryBlock state2;
            second->getStateInformation (state2);
            const auto v1 = paramsInState (state), v2 = paramsInState (state2);
            expect (v1.size() > 0, "plugin state carries its parameters");
            for (auto& key : v1.getAllKeys())
                if (key != "BYPASS")
                    expect (std::abs (v1[key].getDoubleValue() - v2[key].getDoubleValue()) < 1.0e-4 * juce::jmax (1.0, std::abs (v1[key].getDoubleValue())),   // relative: float round trip of skewed ranges
                            "parameter restored: " + key + " (" + v1[key] + " vs " + v2[key] + ")");
            std::printf ("  %d parameters compared through the saved state\n", v1.size());

            juce::StringArray before;
            for (int k = 0; k < params.size(); ++k)
                before.add (params[k]->getName (16) + " " + juce::String (params[k]->getValue(), 4) + "/" + juce::String (p2[k]->getValue(), 4));
            auto a = renderDeterministic (*subject, 48000.0, 512, 1.0, 11);
            auto b = renderDeterministic (*second, 48000.0, 512, 1.0, 11);
            double maxDiff = 0.0;
            int firstDiff = -1;
            for (int ch = 0; ch < a.getNumChannels(); ++ch)
                for (int i = 0; i < a.getNumSamples(); ++i)
                {
                    const double d = std::abs (a.getSample (ch, i) - b.getSample (ch, i));
                    if (! (d <= 1.0e-6) && (firstDiff < 0 || i < firstDiff)) firstDiff = i;
                    maxDiff = std::isfinite (d) ? juce::jmax (maxDiff, d) : HUGE_VAL;   // (jmax keeps maxDiff over a NaN)
                }
            std::printf ("  restored instance max sample difference %.3g\n", maxDiff);
            if (maxDiff >= 1.0e-6)
            {
                std::printf ("    first differing sample %d; host-side values (original/restored) before rendering: %s\n",
                             firstDiff, before.joinIntoString (", ").toRawUTF8());
                juce::StringArray sv;
                for (auto& key : v1.getAllKeys()) sv.add (key + " " + v1[key] + "/" + v2[key]);
                std::printf ("    saved state values (original/restored): %s\n", sv.joinIntoString (", ").toRawUTF8());
            }
            expect (maxDiff < 1.0e-6, "restored instance renders identically");

            // garbage state must not crash
            juce::MemoryBlock junk (1000);
            juce::Random jr (3);
            for (size_t i = 0; i < junk.getSize(); ++i) junk[i] = (char) jr.nextInt (256);
            second->setStateInformation (junk.getData(), (int) junk.getSize());
            second->setStateInformation (nullptr, 0);
            expect (true, "survives junk state");
        }

        for (auto* p : params)
            p->setValueNotifyingHost (p->getDefaultValue());
    }

    {
        // Adaptive plugins may legitimately keep learned state across prepareToPlay, so
        // determinism is checked between two fresh instances with identical settings.
        section ("determinism (two fresh instances)");
        auto a = load (fm, desc, 44100.0, 333);
        auto b = load (fm, desc, 44100.0, 333);
        if (a != nullptr && b != nullptr)
        {
            auto ra = renderDeterministic (*a, 44100.0, 333, 1.0, 21);
            auto rb = renderDeterministic (*b, 44100.0, 333, 1.0, 21);
            double maxDiff = 0.0;
            for (int ch = 0; ch < ra.getNumChannels(); ++ch)
                for (int i = 0; i < ra.getNumSamples(); ++i)
                {
                    const double d = std::abs ((double) ra.getSample (ch, i) - (double) rb.getSample (ch, i));
                    maxDiff = std::isfinite (d) ? juce::jmax (maxDiff, d) : HUGE_VAL;   // (jmax keeps maxDiff over a NaN)
                }
            std::printf ("  fresh-instance render max difference %.3g\n", maxDiff);
            expect (maxDiff < 1.0e-6, "two fresh instances render identically");
            a->reset();
            auto rc = renderDeterministic (*a, 44100.0, 333, 0.25, 22);
            expect (stats (rc, rc.getNumChannels(), rc.getNumSamples()).finite, "finite after reset() + re-prepare");
        }
        else expect (false, "two instances");
    }

    {
        section ("bypass + latency consistency");
        plugin->setRateAndBufferSizeDetails (48000.0, 512);
        plugin->prepareToPlay (48000.0, 512);
        const int latency = plugin->getLatencySamples();
        std::printf ("  latency at 48k: %d samples (%.2f ms)\n", latency, latency / 48.0);

        // An impulse through processBlockBypassed must come out exactly `latency` samples later.
        // Plugins may crossfade into bypass (click-free soft bypass), so the check is made on the
        // steady bypassed state: a few bypassed blocks of silence first.
        const int total = latency + 4096;
        juce::AudioBuffer<float> io (totalChannels (*plugin), 512);
        juce::MidiBuffer midi;
        for (int w = 0; w < 8; ++w) { io.clear(); plugin->processBlockBypassed (io, midi); }
        int foundAt = -1;
        float foundVal = 0.0f;
        for (int pos = 0; pos < total; pos += 512)
        {
            io.clear();
            if (pos == 0) io.setSample (0, 100, 1.0f);
            plugin->processBlockBypassed (io, midi);
            for (int i = 0; i < 512; ++i)
                if (foundAt < 0 && std::abs (io.getSample (0, i)) > 0.5f)
                {
                    foundAt = pos + i;
                    foundVal = io.getSample (0, i);
                }
        }
        std::printf ("  bypassed impulse at %d (expected %d), value %.4f\n", foundAt, 100 + latency, foundVal);
        expect (foundAt == 100 + latency, "bypass is latency compensated");
        plugin->releaseResources();
    }

    if (plugin->getBusCount (true) > 1)
    {
        section ("sidechain bus");
        auto layout = plugin->getBusesLayout();
        auto withSc = layout;
        withSc.inputBuses.getReference (1) = juce::AudioChannelSet::stereo();
        expect (plugin->checkBusesLayoutSupported (withSc), "stereo sidechain supported");
        auto noSc = layout;
        noSc.inputBuses.getReference (1) = juce::AudioChannelSet::disabled();
        expect (plugin->checkBusesLayoutSupported (noSc), "disabled sidechain supported");

        for (auto l : { withSc, noSc })
        {
            if (! plugin->setBusesLayout (l))
            {
                expect (false, "setBusesLayout accepted");
                continue;
            }
            auto out = renderDeterministic (*plugin, 48000.0, 256, 0.5, 3);
            expect (stats (out, out.getNumChannels(), out.getNumSamples()).finite, "finite with sidechain layout " + juce::String (l.inputBuses.size()));
        }
        plugin->setBusesLayout (layout);
    }

    {
        section ("realtime factor");
        const double sr = 48000.0;
        const int bs = 128;
        plugin->setRateAndBufferSizeDetails (sr, bs);
        plugin->prepareToPlay (sr, bs);
        juce::AudioBuffer<float> io (totalChannels (*plugin), bs);
        juce::MidiBuffer midi;
        juce::Random r (1);
        const int blocks = (int) (sr * 10.0 / bs);
        const auto t0 = juce::Time::getMillisecondCounterHiRes();
        for (int b = 0; b < blocks; ++b)
        {
            fillNoise (io, r, 0.5f, bs);
            plugin->processBlock (io, midi);
        }
        const double ms = juce::Time::getMillisecondCounterHiRes() - t0;
        plugin->releaseResources();
        std::printf ("  10 s of stereo audio (+sidechain) in %.1f ms -> %.0fx realtime, %.2f%% of one core\n",
                     ms, 10000.0 / ms, ms / 100.0);
        expect (10000.0 / ms > 20.0, "at least 20x realtime on one core");
    }

    if (withGui)
    {
        section ("editor");
        expect (plugin->hasEditor(), "has editor");
        for (int i = 0; i < 5; ++i)
        {
            std::unique_ptr<juce::AudioProcessorEditor> ed (plugin->createEditorIfNeeded());
            expect (ed != nullptr, "editor created");
            if (ed == nullptr) break;
            ed->setVisible (true);
            if (withDesktop)
                ed->addToDesktop (0);
            for (int k = 0; k < 10; ++k)
                juce::MessageManager::getInstance()->runDispatchLoopUntil (20);
            if (ed->isResizable())
            {
                auto w = ed->getWidth(), h = ed->getHeight();
                ed->setSize ((int) (w * 1.3), (int) (h * 1.3));
                juce::MessageManager::getInstance()->runDispatchLoopUntil (30);
                ed->setSize (w, h);
            }
            auto img = ed->createComponentSnapshot (ed->getLocalBounds());
            expect (img.isValid(), "editor paints");
            plugin->editorBeingDeleted (ed.get());
        }
    }

    plugin = nullptr;

    std::printf ("\nRESULT: %d failures in %d checks -> %s\n", failures, checks, failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
