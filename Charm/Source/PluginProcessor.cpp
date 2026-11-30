#include "PluginProcessor.h"
#include "PluginEditor.h"

namespace
{
    constexpr double kListenSeconds = 6.0;          // window after which Listen gives up whatever it heard
    constexpr double kFreshSeconds = 3.0;           // audio with signal Listen waits for when the history did not answer
    constexpr double kSilenceGiveUpSeconds = 3.0;   // continuous silence after which Listen gives up
    constexpr double kMinHeardSeconds = 0.5;        // signal needed before a later attempt may answer (no click decides)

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

    /** THROW is a momentary performance control: a session saved (or autosaved) while it is held must not reopen
        with every phrase thrown, so the state never carries it pressed (presets skip it for the same reason). */
    void releaseThrow (juce::XmlElement& xml)
    {
        for (auto* e : xml.getChildWithTagNameIterator ("PARAM"))
            if (e->getStringAttribute ("id") == ParamIDs::throwFx)
                e->setAttribute ("value", 0.0);
    }

    /** The explanation shown under the Listen result (the source, tempo and settings are shown as a readout
        above it, so the text only says why). */
    juce::String describeResult (const charm::Analyzer::Report&, const charm::Analyzer::Suggestion& s)
    {
        return juce::String (s.reason);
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
            const uint32_t request = owner.listenRequest.load();   // the press this attempt answers

            // 1) Try the history first: if the last seconds already held music, answer at once.
            // 2) Otherwise wait for fresh audio and retry every 250 ms.
            const double sr = owner.currentSampleRate;
            const double window = kListenSeconds * sr;
            const double fresh = kFreshSeconds * sr;
            const double have = owner.samplesSinceListen.load();     // time since the press
            const double heard = owner.signalSinceListen.load();     // ... of it with signal
            const double silent = owner.silentRun.load();            // current run of silence
            const double first = owner.firstSignalAt.load();         // when signal first arrived (-1: not yet)
            const double playing = first >= 0.0 ? have - first : 0.0;   // time since then, pauses included
            owner.listenProgress.store ((float) juce::jlimit (0.0, 1.0, juce::jmax (heard, playing) / fresh));

            charm::Analyzer::Report r {};
            bool ok = false;
            {
                const juce::ScopedLock sl (owner.analyzerLock);   // prepareToPlay may re-prepare the analyser
                ok = owner.analyzer.analyse (r);
            }
            // The first attempt (right after the press) may answer from the history alone. Every later one waits
            // until the music has been playing for kFreshSeconds since its first sound (sparse parts and pauses
            // count: a snare on 2 and 4, a phrase and a breath) and at least kMinHeardSeconds of it carried
            // signal, so a click, a bump or a few hundred ms of audio never decide the result.
            const bool usable = ok && ! r.silent;
            const bool firstAttempt = attemptsOnHistory++ == 0;
            const bool enough = heard >= fresh || (playing >= fresh && heard >= kMinHeardSeconds * sr);
            if (usable && (firstAttempt || enough))
            {
                const auto s = charm::Analyzer::suggest (r);
                const auto msg = describeResult (r, s);   // built here: published together with the report
                // The analysis can take a while (a loaded machine preempts this low-priority thread): if the user
                // cancelled (or pressed Listen again) meanwhile, this result answers nothing and is dropped.
                if (publish (request, ListenState::done, msg, &r, &s))
                    owner.triggerAsyncUpdate();
                attemptsOnHistory = 0;
            }
            else if ((silent >= kSilenceGiveUpSeconds * sr && heard < kMinHeardSeconds * sr) || have >= window * 2.0)
            {
                // nothing at all reached the input, or something did but never enough to read (a fragment, or a
                // signal too quiet for the analyser)
                const bool nothing = heard <= 0.0;
                owner.listenFailure.store (nothing ? ListenFailure::noSignal : ListenFailure::notEnough);
                if (publish (request, ListenState::failed,
                             nothing ? "Start playback of the part you want to treat, then press LISTEN again."
                                     : "Too quiet or too short to read. Play the part louder or for longer, then press LISTEN again.",
                             nullptr, nullptr))
                    owner.triggerAsyncUpdate();
                attemptsOnHistory = 0;
            }
        }
    }

    void resetAttempts() noexcept { attemptsOnHistory = 0; }

private:
    /** Publishes an outcome only if `request` is still the current, listening one (atomically with the state
        change, under resultLock, so a Cancel cannot slip in between the check and the publish). */
    bool publish (uint32_t request, ListenState outcome, const juce::String& msg,
                  const charm::Analyzer::Report* r, const charm::Analyzer::Suggestion* s)
    {
        const juce::SpinLock::ScopedLockType sl (owner.resultLock);
        if (owner.listenRequest.load() != request || owner.listenState.load() != ListenState::listening)
            return false;
        if (r != nullptr && s != nullptr)
        {
            owner.lastReport = *r;
            owner.lastSuggestion = *s;
            owner.resultApplied.store (false);
            owner.pendingSuggestion = *s;
            owner.suggestionPending = true;
            owner.pendingRequest = request;
            owner.listenProgress.store (1.0f);
        }
        owner.listenMessage = msg;
        owner.listenState.store (outcome);
        return true;
    }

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
    hostTempoSeen.store (s.hostTempo, std::memory_order_relaxed);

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

    // Input sample peak (before bypass, so the Listen panel's INPUT readout works while bypassed): accumulated
    // until the UI takes it (lock-free max; the UI exchanges it with 0).
    float peak = 0.0f;
    for (int i = 0; i < n; ++i)
        peak = juce::jmax (peak, std::abs (L[i]), std::abs (R[i]));
    if (! std::isfinite (peak)) peak = 0.0f;
    for (float cur = inputPeak.load (std::memory_order_relaxed);
         peak > cur && ! inputPeak.compare_exchange_weak (cur, peak, std::memory_order_relaxed);) {}

    if (listenState.load (std::memory_order_relaxed) == ListenState::listening)
    {
        // progress counts only audio that carries signal (peak above -60 dBFS); a run of silence is counted apart
        const double since = samplesSinceListen.load (std::memory_order_relaxed);
        samplesSinceListen.store (since + n, std::memory_order_relaxed);
        if (peak > 0.001f)
        {
            if (firstSignalAt.load (std::memory_order_relaxed) < 0.0)
                firstSignalAt.store (since, std::memory_order_relaxed);
            signalSinceListen.store (signalSinceListen.load (std::memory_order_relaxed) + n, std::memory_order_relaxed);
            silentRun.store (0.0, std::memory_order_relaxed);
        }
        else
            silentRun.store (silentRun.load (std::memory_order_relaxed) + n, std::memory_order_relaxed);
    }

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
    signalSinceListen.store (0.0);
    silentRun.store (0.0);
    firstSignalAt.store (-1.0);
    listenProgress.store (0.0f);
    listenThread->resetAttempts();
    {
        const juce::SpinLock::ScopedLockType sl (resultLock);
        ++listenRequest;                        // an analysis still running for an earlier press is dropped
        listenState.store (ListenState::listening);
    }
    listenThread->notify();
}

void CharmAudioProcessor::cancelListening()
{
    const juce::SpinLock::ScopedLockType sl (resultLock);
    if (listenState.load() == ListenState::listening)
    {
        ++listenRequest;                        // an analysis in flight must not publish when it returns
        listenState.store (ListenState::idle);
    }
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

charm::Analyzer::Suggestion CharmAudioProcessor::getLastSuggestion() const
{
    const juce::SpinLock::ScopedLockType sl (resultLock);
    return lastSuggestion;
}

void CharmAudioProcessor::handleAsyncUpdate()
{
    if (clearUndoPending.exchange (false)) undoManager.clearUndoHistory();   // a session restored off this thread

    charm::Analyzer::Report r {};
    charm::Analyzer::Suggestion s {};
    bool apply = false;
    {
        const juce::SpinLock::ScopedLockType sl (resultLock);
        // (a Listen pressed again since this result was published supersedes it)
        if (suggestionPending && pendingRequest == listenRequest.load()) { r = lastReport; s = pendingSuggestion; apply = true; }
        suggestionPending = false;
    }
    if (apply)
    {
        applySuggestion (r, s);
        resultApplied.store (true);
    }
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

    // Without a host tempo adopt the detected tempo when it is reliable. "No host tempo" is what the audio thread
    // saw (standalone, SYNC off, no playhead, or a host that sends no BPM: video editors, some VST3 hosts without
    // kTempoValid), not just the SYNC switch: with SYNC on and no host clock the echoes run at the manual BPM.
    const bool hostTempoInUse = pSync->load() > 0.5f && hostTempoSeen.load (std::memory_order_relaxed);
    const bool reliable = r.bpmConfidence >= 0.35f && r.bpm >= 40.0f && r.bpm <= 240.0f;
    if (! hostTempoInUse && reliable)
        setParam (ParamIDs::bpm, r.bpm);
    listenTempoBpm.store (reliable ? (hostTempoInUse ? r.bpm : pBpm->load()) : 0.0f);   // the BPM as stored (0.1 steps)
    listenTempo.store (hostTempoInUse ? ListenTempo::host : (reliable ? ListenTempo::adopted : ListenTempo::none));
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
    releaseThrow (*xml);
    xml->setAttribute ("uiScale", (double) uiScale);
    // by identity (the list order can change); a detached session keeps the name it came with, and its legacy
    // index is -1 so a later restore can never mistake the placeholder selection for a real one
    const auto selection = presets->getSelection();
    xml->setAttribute ("presetName", selection.name);
    xml->setAttribute ("presetFactory", selection.factory);
    xml->setAttribute ("preset", selection.detached ? -1 : selection.index);   // legacy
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
    releaseThrow (*xml);   // (sessions saved before THROW was kept out of the state)
    apvts.replaceState (juce::ValueTree::fromXml (*xml));

    // A new session: the old one's undo steps would write its values into this one. Hosts may restore on
    // another thread; the UndoManager belongs to the message thread, so the clear is posted there.
    if (juce::MessageManager::existsAndIsCurrentThread()) undoManager.clearUndoHistory();
    else { clearUndoPending.store (true); triggerAsyncUpdate(); }
}

juce::AudioProcessorEditor* CharmAudioProcessor::createEditor() { return new CharmAudioProcessorEditor (*this); }

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new CharmAudioProcessor(); }
