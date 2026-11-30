#include "PluginProcessor.h"
#include "PluginEditor.h"

namespace
{
    constexpr double kListenSeconds = 6.0;    // fresh material Listen waits for when the history is empty / silent

    juce::String percent (float v, int) { return juce::String (juce::roundToInt (v * 100.0f)) + " %"; }

    // Text -> value parsers matching the display formatters (hosts call these for typed values)
    float firstNumber (const juce::String& text)
    {
        const auto s = text.trim().replaceCharacter (',', '.');
        const int i = s.indexOfAnyOf ("0123456789.-+");
        return i < 0 ? 0.0f : s.substring (i).getFloatValue();
    }
    float percentFromText (const juce::String& t) { return juce::jlimit (0.0f, 1.0f, firstNumber (t) / 100.0f); }
    float toneFromText (const juce::String& text)
    {
        const auto s = text.trim().toLowerCase();
        if (s.isEmpty() || s.startsWith ("neutral")) return 0.0f;
        const float v = std::abs (firstNumber (s)) / 100.0f;
        if (s.startsWith ("dark"))   return -juce::jlimit (0.0f, 1.0f, v);
        if (s.startsWith ("bright")) return  juce::jlimit (0.0f, 1.0f, v);
        return juce::jlimit (-1.0f, 1.0f, firstNumber (s) / 100.0f);   // a plain signed percentage
    }
    float variationFromText (const juce::String& text)
    {
        const auto s = text.trim().toLowerCase();
        if (s.isEmpty() || s.startsWith ("orig")) return 0.0f;
        return juce::jlimit (0.0f, 1.0f, (float) juce::roundToInt (firstNumber (s.removeCharacters ("#"))) / 999.0f);
    }
    juce::String variationText (float v, int)
    {
        const int idx = juce::roundToInt (v * 999.0f);
        return idx <= 0 ? juce::String ("Original") : "#" + juce::String (idx);
    }

    /** Session state from a host or a file is untrusted: non-finite or out-of-range values are replaced. */
    void sanitiseParamValues (juce::XmlElement& xml, juce::AudioProcessorValueTreeState& apvts)
    {
        for (auto* e : xml.getChildWithTagNameIterator ("PARAM"))
            if (auto* p = apvts.getParameter (e->getStringAttribute ("id")))
            {
                const double v = e->getDoubleAttribute ("value", std::numeric_limits<double>::quiet_NaN());
                const float safe = std::isfinite (v) ? p->getNormalisableRange().snapToLegalValue ((float) v)
                                                     : p->convertFrom0to1 (p->getDefaultValue());
                e->setAttribute ("value", (double) safe);
            }
    }

    juce::String describeResult (const charm::Analyzer::Report& r, const charm::Analyzer::Suggestion& s)
    {
        juce::String msg;
        msg << "Heard " << juce::String (charm::Analyzer::className (r.sourceClass)).toLowerCase();
        if (r.bpmConfidence >= 0.35f) msg << " at " << juce::String (juce::roundToInt (r.bpm)) << " BPM";   // (String (x, 0) would print full precision)
        msg << ". " << s.reason;
        return msg;
    }
}

//==============================================================================
/** Runs Analyzer::analyse() off the audio thread while a Listen request is active. */
class CharmAudioProcessor::ListenThread : public juce::Thread
{
public:
    explicit ListenThread (CharmAudioProcessor& p) : juce::Thread ("CHARM Listen"), owner (p) {}

    void run() override
    {
        while (! threadShouldExit())
        {
            wait (owner.listenState.load() == ListenState::listening ? 250 : -1);   // sleep until Listen is pressed
            if (threadShouldExit()) return;
            if (owner.listenState.load() != ListenState::listening) continue;

            // 1) Try the history first: if the last seconds already held music, answer at once.
            // 2) Otherwise wait for fresh audio and retry every 250 ms.
            const double needed = kListenSeconds * owner.currentSampleRate;
            const double have = owner.samplesSinceListen.load();
            owner.listenProgress.store ((float) juce::jlimit (0.0, 1.0, have / needed));

            charm::Analyzer::Report r {};
            bool ok = false;
            {
                const juce::ScopedLock sl (owner.analyzerLock);   // prepareToPlay may re-prepare the analyser
                ok = owner.analyzer.analyse (r);
            }
            const bool usable = ok && ! r.silent;
            if (usable && (attemptsOnHistory++ == 0 || have >= needed * 0.5))
            {
                const auto s = charm::Analyzer::suggest (r);
                const auto msg = describeResult (r, s);   // built here: published together with the report
                {
                    const juce::SpinLock::ScopedLockType sl (owner.resultLock);
                    owner.lastReport = r;
                    owner.pendingSuggestion = s;
                    owner.suggestionPending = true;
                    owner.listenMessage = msg;
                }
                owner.listenProgress.store (1.0f);
                owner.listenState.store (ListenState::done);
                owner.triggerAsyncUpdate();
                attemptsOnHistory = 0;
            }
            else if (have >= needed * 2.0)
            {
                {
                    const juce::SpinLock::ScopedLockType sl (owner.resultLock);
                    owner.listenMessage = "I could not hear anything yet. Play the part you want to treat, then press Listen again.";
                }
                owner.listenState.store (ListenState::failed);
                owner.triggerAsyncUpdate();
                attemptsOnHistory = 0;
            }
        }
    }

    void resetAttempts() noexcept { attemptsOnHistory = 0; }

private:
    CharmAudioProcessor& owner;
    int attemptsOnHistory = 0;
};

//==============================================================================
juce::AudioProcessorValueTreeState::ParameterLayout CharmAudioProcessor::createLayout()
{
    using namespace juce;
    AudioProcessorValueTreeState::ParameterLayout layout;
    const auto pct = AudioParameterFloatAttributes().withStringFromValueFunction (percent)
                                                    .withValueFromStringFunction (percentFromText);

    layout.add (std::make_unique<AudioParameterFloat> (ParameterID { ParamIDs::magic, 1 }, "Magic",
                                                       NormalisableRange<float> (0.0f, 1.0f), 0.4f, pct));

    StringArray flavours;
    for (int i = 0; i < charm::numFlavours; ++i) flavours.add (charm::flavourName (i));
    layout.add (std::make_unique<AudioParameterChoice> (ParameterID { ParamIDs::flavour, 1 }, "Flavour", flavours, 0));

    layout.add (std::make_unique<AudioParameterFloat> (ParameterID { ParamIDs::tone, 1 }, "Tone",
        NormalisableRange<float> (-1.0f, 1.0f), 0.0f,
        AudioParameterFloatAttributes().withStringFromValueFunction ([] (float v, int)
        {
            const int p = roundToInt (v * 100.0f);
            return p == 0 ? String ("Neutral") : (p < 0 ? "Dark " + String (-p) : "Bright " + String (p));
        }).withValueFromStringFunction (toneFromText)));

    layout.add (std::make_unique<AudioParameterFloat> (ParameterID { ParamIDs::mix, 1 }, "Mix",
                                                       NormalisableRange<float> (0.0f, 1.0f), 1.0f, pct));
    layout.add (std::make_unique<AudioParameterFloat> (ParameterID { ParamIDs::duck, 1 }, "Mix-Ready",
                                                       NormalisableRange<float> (0.0f, 1.0f), 0.5f, pct));
    // Variation is a seed: stepped, so one displayed number is one sound and hosts treat it as discrete
    layout.add (std::make_unique<AudioParameterFloat> (ParameterID { ParamIDs::variation, 1 }, "Variation",
                                                       NormalisableRange<float> (0.0f, 1.0f, 1.0f / 999.0f), 0.0f,
        AudioParameterFloatAttributes().withStringFromValueFunction (variationText)
                                       .withValueFromStringFunction (variationFromText)));
    layout.add (std::make_unique<AudioParameterBool> (ParameterID { ParamIDs::autoGain, 1 }, "Auto Gain", true));
    layout.add (std::make_unique<AudioParameterFloat> (ParameterID { ParamIDs::output, 1 }, "Output",
        NormalisableRange<float> (-24.0f, 24.0f, 0.1f), 0.0f,
        AudioParameterFloatAttributes().withLabel ("dB").withStringFromValueFunction ([] (float v, int)
        {
            return (v > 0.05f ? "+" : "") + String (v, 1) + " dB";
        }).withValueFromStringFunction ([] (const String& t) { return jlimit (-24.0f, 24.0f, firstNumber (t)); })));
    layout.add (std::make_unique<AudioParameterBool> (ParameterID { ParamIDs::sync, 1 }, "Host Tempo", true));
    layout.add (std::make_unique<AudioParameterFloat> (ParameterID { ParamIDs::bpm, 1 }, "Tempo",
        NormalisableRange<float> (40.0f, 240.0f, 0.1f), 120.0f,
        AudioParameterFloatAttributes().withLabel ("BPM").withStringFromValueFunction ([] (float v, int)
        {
            return String (v, 1) + " BPM";
        }).withValueFromStringFunction ([] (const String& t) { return jlimit (40.0f, 240.0f, firstNumber (t)); })));
    layout.add (std::make_unique<AudioParameterBool> (ParameterID { ParamIDs::throwFx, 1 }, "Throw", false));
    layout.add (std::make_unique<AudioParameterBool> (ParameterID { ParamIDs::bypass, 1 }, "Bypass", false));
    return layout;
}

CharmAudioProcessor::CharmAudioProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput ("Input", juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "CHARM", createLayout())   // undo is recorded by ParamUndo (user edits only)
{
    pMagic     = apvts.getRawParameterValue (ParamIDs::magic);
    pFlavour   = apvts.getRawParameterValue (ParamIDs::flavour);
    pTone      = apvts.getRawParameterValue (ParamIDs::tone);
    pMix       = apvts.getRawParameterValue (ParamIDs::mix);
    pDuck      = apvts.getRawParameterValue (ParamIDs::duck);
    pVariation = apvts.getRawParameterValue (ParamIDs::variation);
    pAutoGain  = apvts.getRawParameterValue (ParamIDs::autoGain);
    pOutput    = apvts.getRawParameterValue (ParamIDs::output);
    pSync      = apvts.getRawParameterValue (ParamIDs::sync);
    pBpm       = apvts.getRawParameterValue (ParamIDs::bpm);
    pThrow     = apvts.getRawParameterValue (ParamIDs::throwFx);
    bypassParam = dynamic_cast<juce::AudioParameterBool*> (apvts.getParameter (ParamIDs::bypass));

    paramUndo = std::make_unique<ParamUndo> (*this, undoManager, juce::StringArray { ParamIDs::throwFx, ParamIDs::bypass });
    presets = std::make_unique<PresetManager> (apvts);
    presets->onBeginLoad = [this] { paramUndo->beginCompound(); };
    presets->onEndLoad = [this] (const juce::String& name) { paramUndo->endCompound ("Load preset " + name); };
    analyzer.prepare (48000.0);
    listenThread = std::make_unique<ListenThread> (*this);
    listenThread->startThread (juce::Thread::Priority::low);
}

CharmAudioProcessor::~CharmAudioProcessor()
{
    cancelPendingUpdate();
    listenThread->signalThreadShouldExit();
    listenThread->notify();
    listenThread->stopThread (2000);
}

juce::AudioProcessorParameter* CharmAudioProcessor::getBypassParameter() const { return bypassParam; }

bool CharmAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto out = layouts.getMainOutputChannelSet();
    const auto in = layouts.getMainInputChannelSet();
    if (out != juce::AudioChannelSet::mono() && out != juce::AudioChannelSet::stereo()) return false;
    if (in != juce::AudioChannelSet::mono() && in != juce::AudioChannelSet::stereo()) return false;
    return in.size() <= out.size();   // mono->mono, mono->stereo, stereo->stereo
}

void CharmAudioProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    currentSampleRate = sampleRate;
    const int block = juce::jmax (32, samplesPerBlock);
    engine.prepare (sampleRate, block);
    {
        const juce::ScopedLock sl (analyzerLock);
        analyzer.prepare (sampleRate);
    }
    bypassDry.setSize (2, block, false, true, false);
    bypassMix = bypassParam != nullptr && bypassParam->get() ? 1.0f : 0.0f;
    wasFullyBypassed = bypassMix >= 1.0f;
    throwEnv = 0.0f;
    setLatencySamples (0);
}

void CharmAudioProcessor::releaseResources() {}

void CharmAudioProcessor::reset()
{
    // Host flush (VST3 setProcessing (false), AU Reset): stop all tails. Wrappers hold the callback lock
    // around processBlock, so the engine is never cleared under the audio thread's feet.
    const juce::ScopedLock sl (getCallbackLock());
    engine.reset();
    throwEnv = 0.0f;
    bypassMix = bypassParam != nullptr && bypassParam->get() ? 1.0f : 0.0f;
    wasFullyBypassed = bypassMix >= 1.0f;
}

void CharmAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;
    midi.clear();

    const int n = buffer.getNumSamples();
    const int numIn = getTotalNumInputChannels();
    const int numOut = getTotalNumOutputChannels();
    for (int c = numIn; c < numOut; ++c)
        buffer.copyFrom (c, 0, buffer, 0, 0, n);   // mono in -> stereo out: feed both sides
    if (n == 0 || numOut == 0) return;

    float* L = buffer.getWritePointer (0);
    float* R = numOut > 1 ? buffer.getWritePointer (1) : L;

    // host tempo + transport
    charm::CharmEngine::Settings s;
    s.bpm = pBpm->load();
    if (pSync->load() > 0.5f)
        if (auto* ph = getPlayHead())
            if (auto pos = ph->getPosition())
            {
                if (auto bpm = pos->getBpm()) { s.bpm = (float) *bpm; s.hostTempo = true; }
                s.playing = pos->getIsPlaying();
                if (auto ppq = pos->getPpqPosition()) s.ppq = *ppq; else s.playing = false;
            }

    s.flavour   = juce::jlimit (0, (int) charm::numFlavours - 1, (int) std::lround (pFlavour->load()));
    s.magic     = pMagic->load();
    s.tone      = pTone->load();
    s.mix       = pMix->load();
    s.duck      = pDuck->load();
    s.variation = pVariation->load();
    s.autoGain  = pAutoGain->load() > 0.5f;
    s.outputDb  = pOutput->load();

    // Throw: fast attack, quick release of the send (block rate; the engine ramps it over 20 ms on top). The
    // tail rings out through the echo's open return; a slow send release would throw the next phrase as well.
    const float throwTarget = pThrow->load() > 0.5f ? 1.0f : 0.0f;
    const float blockSec = (float) n / (float) currentSampleRate;
    const float tc = throwTarget > throwEnv ? 0.01f : 0.06f;
    throwEnv += (throwTarget - throwEnv) * (1.0f - std::exp (-blockSec / tc));
    s.throwAmount = throwEnv;

    // Listen assistant: always feed the analyser (wait-free, cheap: it decimates internally)
    analyzer.push (L, R, n);
    if (listenState.load (std::memory_order_relaxed) == ListenState::listening)
        samplesSinceListen.store (samplesSinceListen.load (std::memory_order_relaxed) + n, std::memory_order_relaxed);

    // Bypass crossfade (20 ms). While fully bypassed the engine idles: its state is dropped once (cheap) and
    // the delay memory (up to ~6 MB at 192 kHz) is zeroed in bounded slices over the following bypassed
    // blocks, so engaging bypass never costs a large burst of work inside one audio callback.
    const float bypassTarget = bypassParam != nullptr && bypassParam->get() ? 1.0f : 0.0f;
    if (bypassTarget >= 1.0f && bypassMix >= 1.0f)
    {
        if (! wasFullyBypassed) { engine.resetDeferred(); wasFullyBypassed = true; }
        else if (engine.clearPending()) engine.clearSome (kClearSlice + 64 * (size_t) n);
        return;   // dry passes through untouched
    }
    if (bypassMix >= 1.0f && engine.clearPending())
    {
        // bypass released before the engine's memory was fully zeroed: keep passing the dry signal and finish the
        // clear in slices sized so the rest takes ~5 ms of audio (never the whole remainder in one small callback,
        // never a long wait), then fade in
        const double blocksIn5ms = std::max (1.0, 0.005 * currentSampleRate / (double) n);
        engine.clearSome (std::max (kClearSlice + 64 * (size_t) n, (size_t) std::ceil ((double) engine.clearRemaining() / blocksIn5ms)));
        return;
    }
    wasFullyBypassed = false;

    bool fading = std::abs (bypassTarget - bypassMix) > 0.0f;
    if (fading && n > bypassDry.getNumSamples())
    {
        bypassMix = bypassTarget;   // oversized host block (never in practice): switch without the fade
        fading = false;
        if (bypassTarget >= 1.0f) return;
    }
    float* dryL = bypassDry.getWritePointer (0);
    float* dryR = bypassDry.getWritePointer (1);
    if (fading)
    {
        std::copy (L, L + n, dryL);
        std::copy (R, R + n, dryR);
    }

    engine.process (L, R, n, s);

    if (fading)
    {
        const float step = 1.0f / (0.02f * (float) currentSampleRate);
        for (int i = 0; i < n; ++i)
        {
            if (bypassTarget > bypassMix)      bypassMix = juce::jmin (bypassTarget, bypassMix + step);
            else if (bypassTarget < bypassMix) bypassMix = juce::jmax (bypassTarget, bypassMix - step);
            const float g = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::pi * bypassMix);
            L[i] += (dryL[i] - L[i]) * g;
            if (R != L) R[i] += (dryR[i] - R[i]) * g;
        }
    }
}

//==============================================================================
void CharmAudioProcessor::startListening()
{
    samplesSinceListen.store (0.0);
    listenProgress.store (0.0f);
    listenThread->resetAttempts();
    listenState.store (ListenState::listening);
    listenThread->notify();
}

void CharmAudioProcessor::cancelListening()
{
    if (listenState.load() == ListenState::listening)
        listenState.store (ListenState::idle);
}

juce::String CharmAudioProcessor::getListenMessage() const
{
    const juce::SpinLock::ScopedLockType sl (resultLock);
    return listenMessage;
}

charm::Analyzer::Report CharmAudioProcessor::getLastReport() const
{
    const juce::SpinLock::ScopedLockType sl (resultLock);
    return lastReport;
}

void CharmAudioProcessor::handleAsyncUpdate()
{
    charm::Analyzer::Report r {};
    charm::Analyzer::Suggestion s {};
    bool apply = false;
    {
        const juce::SpinLock::ScopedLockType sl (resultLock);
        if (suggestionPending) { r = lastReport; s = pendingSuggestion; apply = true; suggestionPending = false; }
    }
    if (apply) applySuggestion (r, s);
}

void CharmAudioProcessor::setParam (const char* id, float plainValue)
{
    if (auto* p = apvts.getParameter (id))
    {
        p->beginChangeGesture();
        p->setValueNotifyingHost (p->convertTo0to1 (plainValue));
        p->endChangeGesture();
    }
}

void CharmAudioProcessor::applySuggestion (const charm::Analyzer::Report& r, const charm::Analyzer::Suggestion& s)
{
    const ParamUndo::Scope step (*paramUndo, "Listen");
    setParam (ParamIDs::flavour, (float) s.flavour);
    setParam (ParamIDs::magic, s.magic);
    setParam (ParamIDs::tone, s.tone);
    setParam (ParamIDs::duck, s.duck);
    setParam (ParamIDs::variation, 0.0f);

    // Without a host tempo (standalone, or tempo sync off) adopt the detected tempo when it is reliable
    const bool hostTempoInUse = pSync->load() > 0.5f && wrapperType != wrapperType_Standalone;
    if (! hostTempoInUse && r.bpmConfidence >= 0.35f && r.bpm >= 40.0f && r.bpm <= 240.0f)
        setParam (ParamIDs::bpm, r.bpm);
}

void CharmAudioProcessor::surprise (bool changeFlavour)
{
    auto& rng = juce::Random::getSystemRandom();
    const ParamUndo::Scope step (*paramUndo, "Surprise");
    const float current = pVariation->load();
    int idx = rng.nextInt ({ 1, 1000 });   // an exact variation index #1..#999, never the current one
    if (idx == juce::roundToInt (current * 999.0f)) idx = idx % 999 + 1;
    setParam (ParamIDs::variation, (float) idx / 999.0f);
    if (changeFlavour)
    {
        const int currentFlavour = (int) std::lround (pFlavour->load());
        int f = rng.nextInt (charm::numFlavours - 1);
        if (f >= currentFlavour) ++f;
        setParam (ParamIDs::flavour, (float) f);
    }
}

//==============================================================================
void CharmAudioProcessor::getStateInformation (juce::MemoryBlock& dest)
{
    auto state = apvts.copyState();
    std::unique_ptr<juce::XmlElement> xml (state.createXml());
    xml->setAttribute ("uiScale", (double) uiScale);
    const auto& current = presets->getPreset (presets->getCurrentIndex());
    const auto detached = presets->getDetached();
    // by identity (the list order can change); a detached session keeps the name it came with, and its legacy
    // index is -1 so a later restore can never mistake the placeholder selection for a real one
    xml->setAttribute ("presetName", detached.on ? detached.name : current.name);
    xml->setAttribute ("presetFactory", detached.on ? detached.factory : current.factory);
    xml->setAttribute ("preset", detached.on ? -1 : presets->getCurrentIndex());   // legacy
    xml->setAttribute ("version", CHARM_VERSION_STRING);
    copyXmlToBinary (*xml, dest);
}

void CharmAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    std::unique_ptr<juce::XmlElement> xml (getXmlFromBinary (data, sizeInBytes));
    if (xml == nullptr || ! xml->hasTagName (apvts.state.getType())) return;
    const double scale = xml->getDoubleAttribute ("uiScale", 1.0);
    uiScale = (float) juce::jlimit (0.75, 2.0, std::isfinite (scale) ? scale : 1.0);
    presets->restoreCurrent (xml->getStringAttribute ("presetName"), xml->getBoolAttribute ("presetFactory", true),
                             xml->getIntAttribute ("preset", 0));
    sanitiseParamValues (*xml, apvts);
    apvts.replaceState (juce::ValueTree::fromXml (*xml));
    if (juce::MessageManager::existsAndIsCurrentThread()) undoManager.clearUndoHistory();   // a new session
}

juce::AudioProcessorEditor* CharmAudioProcessor::createEditor() { return new CharmAudioProcessorEditor (*this); }

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new CharmAudioProcessor(); }
