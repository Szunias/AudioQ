#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "Presets.h"

namespace
{
    constexpr int kFadeInSamples = 256;   // after an engine swap (mode change)

    /** Parameters that belong to the session, not to the sound: presets and A/B leave them alone. */
    bool isSessionParam (const juce::String& id)
    {
        return id == vparams::ids::bypass || id == vparams::ids::mode || id == vparams::ids::outGain
            || id == vparams::ids::outPan || id == vparams::ids::delta;
    }
}

//==============================================================================
VernierAudioProcessor::VernierAudioProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput ("Input", juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)
                          .withInput ("Sidechain", juce::AudioChannelSet::stereo(), false)),
      apvts (*this, nullptr, "VERNIER", vparams::createLayout())
{
    ptrs.attach (apvts);
    paramUndo = std::make_unique<ParamUndo> (*this, undoManager,
                                             juce::StringArray { vparams::ids::bypass, vparams::ids::delta });
    presets = std::make_unique<PresetManager> (*this);
    registryId = vernier::dsp::InstanceRegistry::instance().add ("VERNIER");
    hub.name = "VERNIER";
    prepareAnalysers (currentSampleRate);
    abStates[0] = captureSound();
    abStates[1] = abStates[0].createCopy();
    startTimerHz (10);
}

VernierAudioProcessor::~VernierAudioProcessor()
{
    stopTimer();
    cancelPendingUpdate();
    vernier::dsp::InstanceRegistry::instance().remove (registryId);
    delete pendingEngine.exchange (nullptr);
    delete retiredEngine.exchange (nullptr);
}

//==============================================================================
bool VernierAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto in = layouts.getMainInputChannelSet(), out = layouts.getMainOutputChannelSet();
    if (in != out) return false;
    if (in != juce::AudioChannelSet::mono() && in != juce::AudioChannelSet::stereo()) return false;
    if (layouts.inputBuses.size() > 1)
    {
        const auto sc = layouts.getChannelSet (true, 1);
        if (! sc.isDisabled() && sc != juce::AudioChannelSet::mono() && sc != juce::AudioChannelSet::stereo()) return false;
    }
    return true;
}

void VernierAudioProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    currentSampleRate = sampleRate > 0.0 ? sampleRate : 48000.0;
    currentBlockSize = std::max (1, samplesPerBlock);

    delete pendingEngine.exchange (nullptr);
    delete retiredEngine.exchange (nullptr);
    rebuildRequested.store (false);

    const int ch = std::max (1, std::min (2, getMainBusNumInputChannels()));
    auto e = std::make_unique<vernier::EqEngine>();
    e->setSynchronousRefine (isNonRealtime());   // offline: refined designs in place (deterministic render)
    e->prepare (currentSampleRate, currentBlockSize, ch, ptrs.mode_());
    engineMode.store ((int) e->mode());
    engineLatency.store (e->latencySamples());
    engine = std::move (e);
    setLatencySamples (engineLatency.load());
    fadeInRemaining = 0;

    tapScratch.assign ((size_t) currentBlockSize, 0.0f);
    for (auto& t : taps) t.fifo.reset();
    analysisRate.store (currentSampleRate);   // the analysers follow on the message thread (updateAnalysis)
}

void VernierAudioProcessor::releaseResources() {}

void VernierAudioProcessor::reset()
{
    if (engine) engine->reset();
}

double VernierAudioProcessor::getTailLengthSeconds() const
{
    // the longest ringing: a 96 dB/oct cut at 10 Hz rings for well under a second; plus the FIR latency
    return 1.0 + (double) engineLatency.load() / std::max (1.0, currentSampleRate);
}

juce::AudioProcessorParameter* VernierAudioProcessor::getBypassParameter() const
{
    return apvts.getParameter (vparams::ids::bypass);
}

//==============================================================================
void VernierAudioProcessor::pickUpPendingEngine() noexcept
{
    if (auto* next = pendingEngine.exchange (nullptr))
    {
        // the old engine goes back to the message thread for deletion (never freed here). The slot is empty: the
        // message thread builds a new engine only once both the pending and the retired slot are empty.
        retiredEngine.store (engine.release());
        engine.reset (next);
        engineMode.store ((int) engine->mode());
        engineLatency.store (engine->latencySamples());
        fadeInRemaining = kFadeInSamples;
        triggerAsyncUpdate();   // the host must learn the new latency (message thread)
    }
}

void VernierAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    pickUpPendingEngine();
    if (engine == nullptr) return;

    const int n = buffer.getNumSamples();
    auto main = getBusBuffer (buffer, true, 0);
    const int ch = std::min (main.getNumChannels(), 2);

    const float* sc[2] = { nullptr, nullptr };
    int numSc = 0;
    if (getBusCount (true) > 1 && getBus (true, 1) != nullptr && getBus (true, 1)->isEnabled())
    {
        auto side = getBusBuffer (buffer, true, 1);
        numSc = std::min (2, side.getNumChannels());
        for (int c = 0; c < numSc; ++c) sc[c] = side.getReadPointer (c);
    }
    sidechainActive.store (numSc > 0, std::memory_order_relaxed);

    ptrs.snapshot (engineParams);
    engineParams.soloBand = soloBand.load (std::memory_order_relaxed);
    if ((int) ptrs.mode_() != engineMode.load (std::memory_order_relaxed) && ! rebuildRequested.exchange (true))
        triggerAsyncUpdate();

    pushTap (taps[AnalysisHub::pre], main.getArrayOfReadPointers(), ch, n);
    if (numSc > 0) pushTap (taps[AnalysisHub::sidechain], sc, numSc, n);

    // the engine handles up to its prepared block size: split longer host blocks
    float* io[2] = { main.getWritePointer (0), ch > 1 ? main.getWritePointer (1) : nullptr };
    const int maxBlock = std::max (1, currentBlockSize);
    for (int pos = 0; pos < n; pos += maxBlock)
    {
        const int len = std::min (maxBlock, n - pos);
        float* chunk[2] = { io[0] + pos, io[1] != nullptr ? io[1] + pos : nullptr };
        const float* scChunk[2] = { sc[0] != nullptr ? sc[0] + pos : nullptr, sc[1] != nullptr ? sc[1] + pos : nullptr };
        engine->process (chunk, ch, numSc > 0 ? scChunk : nullptr, numSc, len, engineParams);
    }

    // telemetry for the UI (the engine itself belongs to the audio thread)
    for (int b = 0; b < vernier::kNumBands; ++b)
    {
        telemetry.offset[(size_t) b].store (engine->bandOffsetDb (b), std::memory_order_relaxed);
        telemetry.level[(size_t) b].store (engine->bandLevelDb (b), std::memory_order_relaxed);
    }
    telemetry.autoGain.store (engine->autoGainDb(), std::memory_order_relaxed);

    if (fadeInRemaining > 0)
    {
        for (int i = 0; i < n && fadeInRemaining > 0; ++i, --fadeInRemaining)
        {
            const float g = 1.0f - (float) fadeInRemaining / (float) kFadeInSamples;
            for (int c = 0; c < ch; ++c) main.getWritePointer (c)[i] *= g;
        }
    }

    pushTap (taps[AnalysisHub::post], main.getArrayOfReadPointers(), ch, n);
    for (int c = 0; c < 2; ++c)
    {
        const float m = main.getMagnitude (std::min (c, ch - 1), 0, n);
        if (m > outPeak[(size_t) c].load (std::memory_order_relaxed)) outPeak[(size_t) c].store (m, std::memory_order_relaxed);
    }

    for (int c = getTotalNumInputChannels(); c < getTotalNumOutputChannels(); ++c)
        buffer.clear (c, 0, n);
}

void VernierAudioProcessor::pushTap (Tap& t, const float* const* chans, int numCh, int n) noexcept
{
    if (numCh <= 0 || n <= 0) return;
    float peak = t.peak.load (std::memory_order_relaxed);
    int pos = 0;
    while (pos < n)
    {
        const int len = std::min (n - pos, (int) tapScratch.size());
        if (len <= 0) break;
        for (int i = 0; i < len; ++i)
        {
            float s = 0.0f;
            for (int c = 0; c < numCh; ++c) s += chans[c][pos + i];
            s /= (float) numCh;
            tapScratch[(size_t) i] = std::isfinite (s) ? s : 0.0f;
            peak = std::max (peak, std::abs (tapScratch[(size_t) i]));
        }
        int s1, n1, s2, n2;
        t.fifo.prepareToWrite (len, s1, n1, s2, n2);   // a full FIFO (no reader) drops the newest samples
        if (n1 > 0) std::copy (tapScratch.begin(), tapScratch.begin() + n1, t.buffer.begin() + s1);
        if (n2 > 0) std::copy (tapScratch.begin() + n1, tapScratch.begin() + n1 + n2, t.buffer.begin() + s2);
        t.fifo.finishedWrite (n1 + n2);
        pos += len;
    }
    t.peak.store (peak, std::memory_order_relaxed);
}

//==============================================================================
void VernierAudioProcessor::handleAsyncUpdate()
{
    delete retiredEngine.exchange (nullptr);
    rebuildEngineIfNeeded();
    const int lat = engineLatency.load();
    if (lat != getLatencySamples()) setLatencySamples (lat);
}

void VernierAudioProcessor::rebuildEngineIfNeeded()
{
    const auto want = ptrs.mode_();
    if ((int) want == engineMode.load() || pendingEngine.load() != nullptr || retiredEngine.load() != nullptr)
    {
        rebuildRequested.store (false);
        return;
    }
    auto* e = new vernier::EqEngine();
    e->setSynchronousRefine (isNonRealtime());
    e->prepare (currentSampleRate, currentBlockSize, std::max (1, std::min (2, getMainBusNumInputChannels())), want);
    if (! isSuspended() && getSampleRate() > 0.0)
        pendingEngine.store (e);
    else
    {
        // not running: swap directly (no audio thread to race with)
        engine.reset (e);
        engineMode.store ((int) want);
        engineLatency.store (e->latencySamples());
        setLatencySamples (e->latencySamples());
    }
    rebuildRequested.store (false);
}

void VernierAudioProcessor::timerCallback()
{
    // collect a retired engine, catch a mode change while the audio thread is idle, keep the hub alive
    handleAsyncUpdate();
    if (! editorOpen)
        updateAnalysis (0.1);
}

void VernierAudioProcessor::prepareAnalysers (double rate)
{
    for (auto& a : hub.analyzers)
    {
        a.prepare (rate, 15);
        a.setSettings (hub.settings);
    }
    hub.preparedRate = rate;
}

bool VernierAudioProcessor::updateAnalysis (double elapsedSeconds)
{
    if (const double rate = analysisRate.load(); ! vernier::dsp::same (rate, hub.preparedRate))
        prepareAnalysers (rate);
    bool any = false;
    auto& buf = hubScratch;
    for (int s = 0; s < AnalysisHub::numSources; ++s)
    {
        auto& t = taps[(size_t) s];
        int ready = t.fifo.getNumReady();
        auto& silent = hub.silentFor[(size_t) s];
        silent = t.peak.exchange (0.0f) > 1.0e-5f ? 0.0 : std::min (1.0e9, silent + std::max (0.0, elapsedSeconds));
        while (ready > 0)
        {
            const int len = std::min (ready, (int) buf.size());
            int s1, n1, s2, n2;
            t.fifo.prepareToRead (len, s1, n1, s2, n2);
            if (n1 > 0) std::copy (t.buffer.begin() + s1, t.buffer.begin() + s1 + n1, buf.begin());
            if (n2 > 0) std::copy (t.buffer.begin() + s2, t.buffer.begin() + s2 + n2, buf.begin() + n1);
            t.fifo.finishedRead (n1 + n2);
            hub.analyzers[(size_t) s].push (buf.data(), n1 + n2);
            ready -= n1 + n2;
        }
        any = hub.analyzers[(size_t) s].update (elapsedSeconds) || any;
    }

    // publish this instance's spectra for the collision views of the others (<= 10 Hz)
    const double now = juce::Time::getMillisecondCounterHiRes() * 0.001;
    if (now - lastPublish >= 0.1)
    {
        lastPublish = now;
        std::array<double, vernier::dsp::kRegistryBins> f {};
        std::array<float, vernier::dsp::kRegistryBins> post {}, pre {};
        for (int i = 0; i < vernier::dsp::kRegistryBins; ++i) f[(size_t) i] = vernier::dsp::binFrequency (i);
        hub.analyzers[AnalysisHub::post].renderRaw (f.data(), vernier::dsp::kRegistryBins, post.data());
        hub.analyzers[AnalysisHub::pre].renderRaw (f.data(), vernier::dsp::kRegistryBins, pre.data());
        vernier::dsp::InstanceRegistry::instance().publish (registryId, post.data(), pre.data(), now);
    }
    return any;
}

//==============================================================================
float VernierAudioProcessor::getBandOffsetDb (int band) const noexcept
{
    return band >= 0 && band < vernier::kNumBands ? telemetry.offset[(size_t) band].load (std::memory_order_relaxed) : 0.0f;
}
float VernierAudioProcessor::getBandLevelDb (int band) const noexcept
{
    return band >= 0 && band < vernier::kNumBands ? telemetry.level[(size_t) band].load (std::memory_order_relaxed) : -120.0f;
}
float VernierAudioProcessor::getAutoGainDb() const noexcept { return telemetry.autoGain.load (std::memory_order_relaxed); }

void VernierAudioProcessor::undo() { paramUndo->undo(); }
void VernierAudioProcessor::redo() { paramUndo->redo(); }

void VernierAudioProcessor::updateTrackProperties (const TrackProperties& p)
{
    juce::String name = p.name.has_value() ? *p.name : juce::String();
    {
        const juce::ScopedLock sl (nameLock);
        trackName = name;
    }
    vernier::dsp::InstanceRegistry::instance().rename (registryId, (name.isNotEmpty() ? name : juce::String ("VERNIER")).toStdString());
}

juce::ValueTree VernierAudioProcessor::getUiState()
{
    auto ui = apvts.state.getOrCreateChildWithName ("UI", nullptr);
    return ui;
}

//==============================================================================
juce::ValueTree VernierAudioProcessor::captureSound() const
{
    juce::ValueTree t ("SOUND");
    for (auto* p : getParameters())
        if (auto* r = dynamic_cast<juce::RangedAudioParameter*> (p))
            if (! isSessionParam (r->getParameterID()))
                t.setProperty (r->getParameterID(), r->getValue(), nullptr);
    return t;
}

void VernierAudioProcessor::restoreSound (const juce::ValueTree& t, const juce::String& undoName)
{
    if (! t.isValid()) return;
    const ParamUndo::Scope step (*paramUndo, undoName);
    for (auto* p : getParameters())
        if (auto* r = dynamic_cast<juce::RangedAudioParameter*> (p))
        {
            const auto id = r->getParameterID();
            if (isSessionParam (id)) continue;
            const float v = t.hasProperty (id) ? (float) t.getProperty (id) : r->getDefaultValue();
            if (std::abs (v - r->getValue()) > 1.0e-7f)
            {
                r->beginChangeGesture();
                r->setValueNotifyingHost (juce::jlimit (0.0f, 1.0f, std::isfinite (v) ? v : r->getDefaultValue()));
                r->endChangeGesture();
            }
        }
}

void VernierAudioProcessor::selectAB (int slot)
{
    slot = juce::jlimit (0, 1, slot);
    if (slot == abSlot) return;
    abStates[(size_t) abSlot] = captureSound();
    abSlot = slot;
    restoreSound (abStates[(size_t) abSlot], slot == 0 ? "Switch to A" : "Switch to B");
}

void VernierAudioProcessor::copyCurrentToOtherAB()
{
    abStates[(size_t) (1 - abSlot)] = captureSound();
}

//==============================================================================
void VernierAudioProcessor::getStateInformation (juce::MemoryBlock& dest)
{
    abStates[(size_t) abSlot] = captureSound();
    auto state = apvts.copyState();
    // exact recall: the plain values in the state go through a float round trip of the (skewed) normalised
    // ranges on restore, which moves a 26 kHz band by a few hundredths of a hertz. The normalised value the
    // host sees and the plain value the DSP reads are stored too (both exact in a double) and restored as is.
    for (int i = 0; i < state.getNumChildren(); ++i)
    {
        auto c = state.getChild (i);
        if (c.hasType ("PARAM"))
        {
            const auto id = c.getProperty ("id").toString();
            if (auto* p = apvts.getParameter (id))
                c.setProperty ("norm", (double) p->getValue(), nullptr);
            if (auto* raw = apvts.getRawParameterValue (id))
                c.setProperty ("raw", (double) raw->load(), nullptr);
        }
    }
    auto ab = state.getOrCreateChildWithName ("AB", nullptr);
    ab.removeAllChildren (nullptr);
    ab.setProperty ("slot", abSlot, nullptr);
    ab.appendChild (abStates[0].createCopy(), nullptr);
    ab.appendChild (abStates[1].createCopy(), nullptr);
    if (presets) state.setProperty ("preset", presets->getCurrentName(), nullptr);
    if (auto xml = state.createXml())
        copyXmlToBinary (*xml, dest);
}

// The plain value of a skewed range does not survive the float round trip through its normalised value,
// and the APVTS ignores changes within a float epsilon, so after replaceState() a parameter can sit an ulp or
// two away from where it was saved (a 26 kHz band a few hundredths of a hertz). A state this plugin wrote
// carries the exact normalised value the host saw and the exact plain value the DSP read; both are put back
// as they were. Each only when it matches the plain "value" to within those few ulps: anything further is a
// hand edit or a foreign state, and the plain value (already in place) stands.
void VernierAudioProcessor::restoreExactly (const juce::ValueTree& c)
{
    if (! c.hasType ("PARAM") || ! c.hasProperty ("value")) return;
    const auto id = c.getProperty ("id").toString();
    auto* p = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (id));
    auto* raw = apvts.getRawParameterValue (id);
    if (p == nullptr || raw == nullptr) return;
    const auto& range = p->getNormalisableRange();
    const double v = c.getProperty ("value");
    const double tol = 16.0 * (double) std::numeric_limits<float>::epsilon()
                     * std::max (std::abs (v), 1.0e-6 * (double) (range.end - range.start));
    const auto agrees = [&] (double x) { return std::isfinite (x) && std::abs (x - v) <= tol; };

    if (c.hasProperty ("norm"))
    {
        const double n = c.getProperty ("norm");
        const float target = (float) n;
        if (std::isfinite (n) && n >= 0.0 && n <= 1.0 && agrees (p->convertFrom0to1 (target))
            && ! juce::exactlyEqual (p->getValue(), target))
        {
            // setValue (x) keeps convertFrom0to1 (x) and getValue() reports convertTo0to1 of that: look for an
            // x near n whose round trip lands exactly on n (n itself almost always does), else the nearest
            const auto miss = [&] (float x) { return std::abs (p->convertTo0to1 (p->convertFrom0to1 (x)) - target); };
            float best = target, bestMiss = miss (target), up = target, down = target;
            for (int k = 0; k < 64 && bestMiss > 0.0f; ++k)
            {
                up = std::nextafter (up, 1.0f);
                down = std::nextafter (down, 0.0f);
                for (const float x : { up, down })
                    if (const float m = miss (x); m < bestMiss) { best = x; bestMiss = m; }
            }
            p->setValueNotifyingHost (best);
        }
    }

    if (c.hasProperty ("raw"))
    {
        // only where the adapter's own invariant holds (the raw value is convertFrom0to1 (getValue()) up to its
        // epsilon gate), and never over a value that host automation wrote meanwhile: compare-exchange against
        // what the restore itself left there
        const double r = c.getProperty ("raw");
        float expected = raw->load();
        if (agrees (r) && r >= (double) range.start && r <= (double) range.end
            && juce::approximatelyEqual ((float) r, p->convertFrom0to1 (p->getValue())))
            raw->compare_exchange_strong (expected, (float) r);
    }
}

void VernierAudioProcessor::setStateInformation (const void* data, int size)
{
    auto xml = getXmlFromBinary (data, size);
    if (xml == nullptr || ! xml->hasTagName (apvts.state.getType())) return;
    auto tree = juce::ValueTree::fromXml (*xml);
    // sanitise: non-finite values fall back to defaults (a corrupt session must not reach the DSP)
    for (int i = 0; i < tree.getNumChildren(); ++i)
    {
        auto c = tree.getChild (i);
        if (c.hasType ("PARAM") && c.hasProperty ("value"))
        {
            const double v = c.getProperty ("value");
            if (! std::isfinite (v)) c.removeProperty ("value", nullptr);
        }
    }
    apvts.replaceState (tree);
    for (int i = 0; i < tree.getNumChildren(); ++i)
        restoreExactly (tree.getChild (i));
    auto ab = apvts.state.getChildWithName ("AB");
    if (ab.isValid() && ab.getNumChildren() == 2)
    {
        abSlot = juce::jlimit (0, 1, (int) ab.getProperty ("slot", 0));
        abStates[0] = ab.getChild (0).createCopy();
        abStates[1] = ab.getChild (1).createCopy();
    }
    else
    {
        abSlot = 0;
        abStates[0] = captureSound();
        abStates[1] = abStates[0].createCopy();
    }
    if (presets) presets->restoreName (apvts.state.getProperty ("preset").toString());
    undoManager.clearUndoHistory();
    triggerAsyncUpdate();   // the mode may have changed
}

//==============================================================================
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new VernierAudioProcessor();
}
