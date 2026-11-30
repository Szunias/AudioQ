#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "UndoStep.h"
#include <juce_audio_formats/juce_audio_formats.h>

namespace
{
    juce::String dbText (float v, int) { return juce::String (v, 1) + " dB"; }

    juce::NormalisableRange<float> logRange (float lo, float hi)
    {
        return { lo, hi,
                 [] (float start, float end, float t) { return start * std::pow (end / start, t); },
                 [] (float start, float end, float v) { return std::log (v / start) / std::log (end / start); },
                 [] (float start, float end, float v) { return juce::jlimit (start, end, v); } };
    }

    juce::NormalisableRange<float> skewedAround (float lo, float hi, float centre, float step)
    {
        juce::NormalisableRange<float> r (lo, hi, step);
        r.setSkewForCentre (centre);
        return r;
    }

    juce::String hzText (float v, int)
    {
        return v >= 1000.0f ? juce::String (v / 1000.0f, v >= 10000.0f ? 1 : 2) + " kHz"
                            : juce::String (juce::roundToInt (v)) + " Hz";
    }

    float hzFromText (const juce::String& t)
    {
        const auto s = t.trim().toLowerCase();
        const float v = s.getFloatValue();
        return s.contains ("k") ? v * 1000.0f : v;
    }
}

/** Runs OffsetFinder::analyse() off the audio thread when a capture completes. */
struct GoboAnalysisThread final : juce::Thread
{
    explicit GoboAnalysisThread (OffsetFinder& f) : juce::Thread ("GOBO offset finder"), finder (f) {}
    void run() override
    {
        while (! threadShouldExit())
        {
            if (finder.needsAnalysis())
                finder.analyse();
            wait (100);
        }
    }
    OffsetFinder& finder;
};

//==============================================================================
juce::AudioProcessorValueTreeState::ParameterLayout GoboAudioProcessor::createLayout()
{
    using namespace juce;
    AudioProcessorValueTreeState::ParameterLayout l;

    auto pct = [] (float v, int) { return String (roundToInt (v * 100.0f)) + " %"; };
    auto pctIn = [] (const String& t) { return t.getFloatValue() / 100.0f; };

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::reduction, 1 }, "Reduction",
        skewedAround (GoboParams::kFullReductionDb, 0.0f, -12.0f, 0.1f), GoboParams::kFullReductionDb,
        AudioParameterFloatAttributes().withLabel ("dB")
            .withStringFromValueFunction ([] (float v, int) { return v <= GoboParams::kFullReductionDb + 0.1f ? String ("Full") : String (v, 1) + " dB"; })
            .withValueFromStringFunction ([] (const String& t) { return t.trim().equalsIgnoreCase ("full") ? GoboParams::kFullReductionDb : t.getFloatValue(); })));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::residual, 1 }, "Residual",
        NormalisableRange<float> (0.0f, 2.0f, 0.01f), 0.6f,
        AudioParameterFloatAttributes().withLabel ("%").withStringFromValueFunction (pct).withValueFromStringFunction (pctIn)));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::floor, 1 }, "Floor",
        NormalisableRange<float> (-40.0f, 0.0f, 0.1f), -20.0f,
        AudioParameterFloatAttributes().withLabel ("dB").withStringFromValueFunction (dbText)));

    l.add (std::make_unique<AudioParameterChoice> (ParameterID { ids::adaptMode, 1 }, "Adapt",
        StringArray { "Track", "Learn", "Hold" }, 0));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::learnTime, 1 }, "Learn Cap",
        NormalisableRange<float> (2.0f, 30.0f, 0.1f), 8.0f,
        AudioParameterFloatAttributes().withLabel ("s").withStringFromValueFunction ([] (float v, int) { return String (v, 1) + " s"; })));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::speed, 1 }, "Speed",
        NormalisableRange<float> (0.0f, 1.0f, 0.01f), 0.5f,
        AudioParameterFloatAttributes().withLabel ("%").withStringFromValueFunction (pct).withValueFromStringFunction (pctIn)));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::pathLength, 1 }, "Path Length",
        skewedAround (10.0f, GoboEngine::kMaxPathMs, 60.0f, 1.0f), 80.0f,
        AudioParameterFloatAttributes().withLabel ("ms").withStringFromValueFunction ([] (float v, int) { return String (roundToInt (v)) + " ms"; })));

    l.add (std::make_unique<AudioParameterChoice> (ParameterID { ids::lookahead, 1 }, "Lookahead",
        StringArray { "0 ms", "1 ms", "3 ms", "10 ms" }, 2,
        AudioParameterChoiceAttributes().withAutomatable (false)));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::refOffset, 1 }, "Ref Offset",
        NormalisableRange<float> (0.0f, GoboEngine::kMaxRefOffsetMs, 0.01f), 0.0f,
        AudioParameterFloatAttributes().withLabel ("ms").withAutomatable (false)
            .withStringFromValueFunction ([] (float v, int) { return String (v, 2) + " ms"; })));

    l.add (std::make_unique<AudioParameterChoice> (ParameterID { ids::refMode, 1 }, "Reference",
        StringArray { "Auto", "Mono Sum", "Dual" }, 0));

    l.add (std::make_unique<AudioParameterChoice> (ParameterID { ids::sourceType, 1 }, "Source",
        StringArray { "Playback", "Close Mic" }, 0));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::proximity, 1 }, "Proximity",
        NormalisableRange<float> (-12.0f, 6.0f, 0.1f), 0.0f,
        AudioParameterFloatAttributes().withLabel ("dB").withStringFromValueFunction (dbText)));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::focusLow, 1 }, "Focus Low",
        logRange (20.0f, 20000.0f), 20.0f,
        AudioParameterFloatAttributes().withLabel ("Hz").withStringFromValueFunction (hzText).withValueFromStringFunction (hzFromText)));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::focusHigh, 1 }, "Focus High",
        logRange (20.0f, 20000.0f), 20000.0f,
        AudioParameterFloatAttributes().withLabel ("Hz").withStringFromValueFunction (hzText).withValueFromStringFunction (hzFromText)));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::refGate, 1 }, "Ref Gate",
        NormalisableRange<float> (-90.0f, -30.0f, 0.5f), -70.0f,
        AudioParameterFloatAttributes().withLabel ("dBFS").withStringFromValueFunction ([] (float v, int) { return String (v, 1) + " dBFS"; })));

    l.add (std::make_unique<AudioParameterChoice> (ParameterID { ids::listen, 1 }, "Listen",
        StringArray { "Output", "Removed", "Model", "Input" }, 0));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::mix, 1 }, "Mix",
        NormalisableRange<float> (0.0f, 1.0f, 0.01f), 1.0f,
        AudioParameterFloatAttributes().withLabel ("%").withStringFromValueFunction (pct).withValueFromStringFunction (pctIn)));

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { ids::outputGain, 1 }, "Output",
        NormalisableRange<float> (-24.0f, 12.0f, 0.1f), 0.0f,
        AudioParameterFloatAttributes().withLabel ("dB").withStringFromValueFunction (dbText)));

    l.add (std::make_unique<AudioParameterBool> (ParameterID { ids::bypass, 1 }, "Bypass", false));

    return l;
}

//==============================================================================
GoboAudioProcessor::GoboAudioProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput  ("Input",     juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output",    juce::AudioChannelSet::stereo(), true)
                          .withInput  ("Reference", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, &undoManager, "GOBO", createLayout()),
      presets (apvts)
{
    raw.reduction  = apvts.getRawParameterValue (ids::reduction);
    raw.residual   = apvts.getRawParameterValue (ids::residual);
    raw.floor      = apvts.getRawParameterValue (ids::floor);
    raw.adaptMode  = apvts.getRawParameterValue (ids::adaptMode);
    raw.learnTime  = apvts.getRawParameterValue (ids::learnTime);
    raw.speed      = apvts.getRawParameterValue (ids::speed);
    raw.pathLength = apvts.getRawParameterValue (ids::pathLength);
    raw.lookahead  = apvts.getRawParameterValue (ids::lookahead);
    raw.refOffset  = apvts.getRawParameterValue (ids::refOffset);
    raw.refMode    = apvts.getRawParameterValue (ids::refMode);
    raw.sourceType = apvts.getRawParameterValue (ids::sourceType);
    raw.proximity  = apvts.getRawParameterValue (ids::proximity);
    raw.focusLow   = apvts.getRawParameterValue (ids::focusLow);
    raw.focusHigh  = apvts.getRawParameterValue (ids::focusHigh);
    raw.refGate    = apvts.getRawParameterValue (ids::refGate);
    raw.listen     = apvts.getRawParameterValue (ids::listen);
    raw.mix        = apvts.getRawParameterValue (ids::mix);
    raw.outputGain = apvts.getRawParameterValue (ids::outputGain);
    raw.bypass     = apvts.getRawParameterValue (ids::bypass);

    // Latency only depends on the sample rate; report a sensible value before prepareToPlay.
    setLatencySamples (GoboEngine::latencyFor (48000.0));

    offsetFinder.prepare (48000.0);
    engine.setOffsetFinder (&offsetFinder);

    presets.hasLearnedPath = [this] { return hasLearnedPath(); };

    startTimerHz (10);
}

GoboAudioProcessor::~GoboAudioProcessor()
{
    stopTimer();
    if (analysisThread != nullptr)
        analysisThread->stopThread (2000);
}

//==============================================================================
bool GoboAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto in  = layouts.getMainInputChannelSet();
    const auto out = layouts.getMainOutputChannelSet();

    if (out != juce::AudioChannelSet::mono() && out != juce::AudioChannelSet::stereo())
        return false;
    if (in != out)
        return false;

    if (layouts.inputBuses.size() > 1)
    {
        const auto sc = layouts.getChannelSet (true, 1);
        if (! sc.isDisabled() && sc != juce::AudioChannelSet::mono() && sc != juce::AudioChannelSet::stereo())
            return false;
    }
    return true;
}

//==============================================================================
void GoboAudioProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    const juce::ScopedLock sl (modelBlobLock);

    // Keep the learned path across re-prepares (hosts re-prepare often); a path learned at
    // another rate is converted below instead of being dropped.
    if (prepared && ! engine.hasPendingModel())
    {
        juce::MemoryOutputStream mos;
        if (engine.saveModel (mos))
            pendingModel = mos.getMemoryBlock();
    }
    adaptModelToRate (sampleRate);

    offsetFinder.prepare (sampleRate);

    const int mainCh = juce::jmax (1, getMainBusNumInputChannels());
    engine.prepare (sampleRate, juce::jmax (1, samplesPerBlock), mainCh);

    GoboParams p;
    readParams (p);
    engine.setParams (p);

    if (pendingModel.getSize() > 0)
    {
        engine.queueModel (pendingModel);
        engine.applyPendingModelNow();
    }

    prepared = true;
    preparedRate = sampleRate;
    setLatencySamples (engine.getLatencySamples());
}

void GoboAudioProcessor::releaseResources() {}

void GoboAudioProcessor::reset()
{
    if (prepared)
        engine.clearBuffers();
}

//==============================================================================
void GoboAudioProcessor::readParams (GoboParams& p) const noexcept
{
    p.reductionDb  = raw.reduction->load();
    p.residual     = raw.residual->load();
    p.floorDb      = raw.floor->load();
    p.mode         = juce::roundToInt (raw.adaptMode->load());
    p.learnTimeSec = raw.learnTime->load();
    p.speed        = raw.speed->load();
    p.pathMs       = raw.pathLength->load();
    p.lookaheadIdx = juce::roundToInt (raw.lookahead->load());
    p.refOffsetMs  = raw.refOffset->load();
    p.refMode      = juce::roundToInt (raw.refMode->load());
    p.source       = juce::roundToInt (raw.sourceType->load());
    p.proximityDb  = raw.proximity->load();
    p.focusLowHz   = raw.focusLow->load();
    p.focusHighHz  = raw.focusHigh->load();
    p.refGateDb    = raw.refGate->load();
    p.listen       = juce::roundToInt (raw.listen->load());
    p.mix          = raw.mix->load();
    p.outputDb     = raw.outputGain->load();
    p.bypass       = raw.bypass->load() > 0.5f;
}

void GoboAudioProcessor::runEngine (juce::AudioBuffer<float>& buffer, bool forceBypass)
{
    juce::ScopedNoDenormals noDenormals;

    const int n = buffer.getNumSamples();
    auto mainIn = getBusBuffer (buffer, true, 0);
    const int mainCh = juce::jmin (2, mainIn.getNumChannels());

    for (int ch = getTotalNumInputChannels(); ch < getTotalNumOutputChannels(); ++ch)
        buffer.clear (ch, 0, n);

    if (n == 0 || mainCh == 0)
        return;

    int scCh = 0;
    const float* sc[2] = { nullptr, nullptr };
    if (getBusCount (true) > 1)
    {
        auto* bus = getBus (true, 1);
        if (bus != nullptr && bus->isEnabled())
        {
            auto scBuf = getBusBuffer (buffer, true, 1);
            scCh = juce::jmin (2, scBuf.getNumChannels());
            for (int c = 0; c < scCh; ++c)
                sc[c] = scBuf.getReadPointer (c);
        }
    }
    sidechainConnected.store (scCh > 0);

    GoboParams p;
    readParams (p);
    if (forceBypass) p.bypass = true;
    engine.setParams (p);

    float* io[2] = { mainIn.getWritePointer (0), mainCh > 1 ? mainIn.getWritePointer (1) : nullptr };
    engine.process (io, mainCh, scCh > 0 ? sc : nullptr, scCh, n);
}

void GoboAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    runEngine (buffer, false);
}

void GoboAudioProcessor::processBlockBypassed (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    // Same path with the bypass crossfade forced on, so latency stays compensated.
    runEngine (buffer, true);
}

juce::AudioProcessorParameter* GoboAudioProcessor::getBypassParameter() const
{
    return apvts.getParameter (ids::bypass);
}

//==============================================================================
// Presets live in GOBO's own browser; the host sees a single program so a host
// program change can never overwrite a session's settings behind the user's back.
int GoboAudioProcessor::getNumPrograms()                        { return 1; }
int GoboAudioProcessor::getCurrentProgram()                     { return 0; }
void GoboAudioProcessor::setCurrentProgram (int)                {}
const juce::String GoboAudioProcessor::getProgramName (int)     { return "GOBO"; }

//==============================================================================
void GoboAudioProcessor::setParamValue (const juce::String& id, float plainValue)
{
    if (auto* p = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (id)))
    {
        p->beginChangeGesture();
        p->setValueNotifyingHost (p->convertTo0to1 (plainValue));
        p->endChangeGesture();
    }
}

void GoboAudioProcessor::setParamValueOutsideUndo (const juce::String& id, float plainValue)
{
    setParamValue (id, plainValue);

    // Write the tree now, without the undo manager. The APVTS timer then finds it up to date and records
    // nothing, so the change neither joins the user's last undo step nor becomes one of its own.
    if (auto* p = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (id)))
    {
        const juce::ScopedLock sl (stateTreeLock);   // APVTS's own lock is private; hosts may save state on another thread
        auto child = apvts.state.getChildWithProperty ("id", id);
        if (child.isValid() && child.hasType ("PARAM"))
            child.setProperty ("value", p->convertFrom0to1 (p->getValue()), nullptr);
    }
}

void GoboAudioProcessor::startLearn()
{
    performAsUndoStep (apvts, "Learn", [this] { setParamValue (ids::adaptMode, (float) GoboParams::learn); });
    engine.requestLearn();
}

void GoboAudioProcessor::resetPath()
{
    const juce::ScopedLock sl (modelBlobLock);   // ordered against setStateInformation's queueModel
    pendingModel.reset();
    engine.requestResetPath();
}

void GoboAudioProcessor::setHold (bool shouldHold)
{
    performAsUndoStep (apvts, shouldHold ? "Hold" : "Hold off", [this, shouldHold]
    {
        setParamValue (ids::adaptMode, (float) (shouldHold ? GoboParams::hold : GoboParams::track));
    });
}

bool GoboAudioProcessor::hasLearnedPath()
{
    const juce::ScopedLock sl (modelBlobLock);
    if (! prepared)
        return pendingModel.getSize() > 0;   // a restored path, adopted in prepareToPlay
    return engine.hasPendingModel() || engine.hasTrustedPath();
}

bool GoboAudioProcessor::getImpulseResponse (int mainChannel, int reference, std::vector<float>& ir)
{
    return engine.copyLatestImpulseResponse (mainChannel, reference, ir);
}

PathAnalysis GoboAudioProcessor::analysePath (int reference)
{
    std::vector<float> ir;
    if (! engine.copyLatestImpulseResponse (0, reference, ir) || ir.empty())
        return {};

    const double sr = engine.isPrepared() ? engine.getSampleRate() : 48000.0;
    const int la = juce::roundToInt (GoboParams::lookaheadMs (juce::roundToInt (raw.lookahead->load())) * 0.001 * sr);
    auto a = PathAnalysis::analyse (ir.data(), (int) ir.size(), 1, sr, la);
    a.delayMs += raw.refOffset->load();
    a.distanceM = juce::jmax (0.0, a.delayMs) * 0.343;
    return a;
}

juce::String GoboAudioProcessor::makePathReport()
{
    const auto a = analysePath (0);
    if (! a.valid)
        return "GOBO path: not learned yet";

    const double sr = engine.isPrepared() ? engine.getSampleRate() : 48000.0;
    juce::String s;
    s << "GOBO path - delay " << juce::String (a.delayMs, 2) << " ms ("
      << juce::roundToInt (a.delayMs * 0.001 * sr) << " smp @" << juce::roundToInt (sr / 1000.0) << "k)"
      << " - " << juce::String (a.distanceM, 2) << " m"
      << " - polarity " << (a.inverted ? "-" : "+")
      << " - peak " << juce::String (a.peakDb, 1) << " dB"
      << " - energy " << juce::String (a.gainDb, 1) << " dB"
      << " - RT60 " << (a.rt60 > 0.0 ? juce::String (a.rt60, 2) + " s" : juce::String ("n/a"))
      << " - offset " << juce::String (raw.refOffset->load(), 2) << " ms"
      << " - lookahead " << GoboParams::lookaheadMs (juce::roundToInt (raw.lookahead->load())) << " ms";
    return s;
}

bool GoboAudioProcessor::exportImpulseResponse (const juce::File& file)
{
    std::vector<std::vector<float>> irs;
    for (int r = 0; r < 2; ++r)
    {
        std::vector<float> ir;
        if (engine.copyLatestImpulseResponse (0, r, ir) && ! ir.empty())
            irs.push_back (std::move (ir));
    }
    if (irs.empty())
        return false;

    // The learned taps are indexed in model time, which starts `lookahead` before the reference and is
    // shifted by the reference offset. A WAV impulse response has to start at the moment the reference
    // sounds, so a convolver reproduces the bleed with its real delay - the same zero the path readout
    // uses. Taps before that zero (a reference arriving late) have no causal meaning and are dropped.
    const double sr = engine.isPrepared() ? engine.getSampleRate() : 48000.0;
    const int la    = juce::roundToInt (GoboParams::lookaheadMs (juce::roundToInt (raw.lookahead->load())) * 0.001 * sr);
    const int shift = la - juce::roundToInt (raw.refOffset->load() * 0.001 * sr);   // > 0: drop, < 0: pad
    const int srcLen = (int) irs[0].size();
    const int length = srcLen - shift;
    if (length <= 0)
        return false;

    juce::AudioBuffer<float> buf ((int) irs.size(), length);
    buf.clear();
    for (int c = 0; c < (int) irs.size(); ++c)
    {
        const auto& ir = irs[(size_t) c];
        const int from = juce::jmax (0, shift), to = juce::jmax (0, -shift);
        const int count = juce::jmin ((int) ir.size() - from, length - to);
        if (count > 0)
            buf.copyFrom (c, to, ir.data() + from, count);
    }

    file.deleteFile();
    std::unique_ptr<juce::OutputStream> os (file.createOutputStream());
    if (os == nullptr)
        return false;

    juce::WavAudioFormat wav;
    const auto options = juce::AudioFormatWriterOptions{}.withSampleRate (sr)
                                                         .withNumChannels (buf.getNumChannels())
                                                         .withBitsPerSample (32)
                                                         .withSampleFormat (juce::AudioFormatWriterOptions::SampleFormat::floatingPoint);
    auto writer = wav.createWriterFor (os, options);   // takes ownership of the stream on success
    if (writer == nullptr)
        return false;
    return writer->writeFromAudioSampleBuffer (buf, 0, buf.getNumSamples());
}

//==============================================================================
void GoboAudioProcessor::startOffsetSearch()
{
    autoSearchActive = false;
    if (analysisThread == nullptr)
    {
        analysisThread = std::make_unique<GoboAnalysisThread> (offsetFinder);
        analysisThread->startThread (juce::Thread::Priority::low);
    }
    offsetFinder.arm();
}

void GoboAudioProcessor::cancelOffsetSearch()
{
    offsetFinder.cancel();
}

OffsetFinder::Status GoboAudioProcessor::getOffsetStatus() const
{
    return offsetFinder.getStatus();
}

void GoboAudioProcessor::applyFoundOffset()
{
    const auto st = offsetFinder.getStatus();
    if (st.stage != OffsetFinder::Stage::found)
        return;

    performAsUndoStep (apvts, "Apply offset", [this, lag = st.lagMs]
    {
        // Leave 2 ms of the path inside the model window
        if (lag >= 2.0)
        {
            setParamValue (ids::refOffset, (float) juce::jlimit (0.0, (double) GoboEngine::kMaxRefOffsetMs, lag - 2.0));
        }
        else
        {
            setParamValue (ids::refOffset, 0.0f);
            const double need = 2.0 - lag;
            int idx = 3;
            for (int i = 0; i < 4; ++i)
                if (GoboParams::lookaheadMs (i) >= need) { idx = i; break; }
            setParamValue (ids::lookahead, (float) idx);
        }
    });
}

//==============================================================================
void GoboAudioProcessor::selectAbSlot (int slot)
{
    slot = juce::jlimit (0, 1, slot);
    if (slot == abSlot)
        return;

    abStates[(size_t) abSlot] = apvts.copyState();
    abPresets[(size_t) abSlot] = presets.getSelection();
    abSlot = slot;
    if (abStates[(size_t) slot].isValid())
    {
        // The measured alignment belongs to the session, not to a slot: switching A/B must not
        // move (and so erase) the learned path.
        auto incoming = abStates[(size_t) slot].createCopy();
        for (const auto& id : { ids::refOffset, ids::lookahead })
            if (auto* prm = apvts.getParameter (id))
                for (auto child : incoming)
                    if (child.hasType ("PARAM") && child.getProperty ("id").toString() == id)
                        child.setProperty ("value", prm->convertFrom0to1 (prm->getValue()), nullptr);
        apvts.replaceState (incoming);
        presets.setSelection (abPresets[(size_t) slot]);   // the header names the preset these settings came from
    }
}

void GoboAudioProcessor::copyAbSlotToOther()
{
    abStates[(size_t) (1 - abSlot)] = apvts.copyState();
    abPresets[(size_t) (1 - abSlot)] = presets.getSelection();
}

//==============================================================================
void GoboAudioProcessor::timerCallback()
{
    housekeepingTick();
}

void GoboAudioProcessor::housekeepingTick()
{
    // When a Learn pass finishes, lock the path by switching to Hold.
    // React to the lock event, not to the completion level: a Learn entered from a preset, A/B,
    // a restored state or the host UI must not be closed by the previous pass's completion.
    // A path converted to (or dropped at) a new sample rate must re-converge: leave Hold / Learn.
    // These are GOBO's own moves, not the user's: they stay out of the undo history (an Undo after a
    // lock reverts the user's last action, not the lock merged into it).
    const bool rejected = engine.consumeModelRejected();
    if ((forceTrackPending.exchange (false) || rejected) && juce::roundToInt (raw.adaptMode->load()) != GoboParams::track)
        setParamValueOutsideUndo (ids::adaptMode, (float) GoboParams::track);

    const auto locks = engine.getLearnLockCount();
    if (locks != seenLearnLocks)
    {
        seenLearnLocks = locks;
        if (engine.isLearnComplete() && juce::roundToInt (raw.adaptMode->load()) == GoboParams::learn)
            setParamValueOutsideUndo (ids::adaptMode, (float) GoboParams::hold);
    }

    // Misalignment watchdog: the reference plays, yet after several seconds there is still no
    // clear direct path and almost nothing is removed. That is the signature of a DAW record
    // offset (or a reference arriving late), so measure it once in the background and let the
    // Model panel offer the correction. Nothing is changed without the user pressing Apply.
    if (! prepared || autoOffsetTried || ! sidechainConnected.load())
        return;

    if (engine.isReferenceActive() && engine.getErleEstimate() < 6.0f)
    {
        if (++poorPathTicks % 20 == 0 && poorPathTicks >= 60)   // check every 2 s after 6 s
        {
            const auto a = analysePath (0);
            if (! a.valid || a.unclear || a.startsBeforeWindow)
            {
                autoOffsetTried = true;
                startOffsetSearch();
                autoSearchActive = true;
            }
        }
    }
    else
    {
        poorPathTicks = 0;
    }
}

//==============================================================================
void GoboAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    juce::ValueTree state;
    {
        const juce::ScopedLock sl (stateTreeLock);
        state = apvts.copyState();
    }
    auto xml = state.createXml();
    if (xml == nullptr)
        return;

    xml->setAttribute ("pluginVersion", GOBO_VERSION_STRING);
    xml->setAttribute ("uiScale", (double) uiScale.load());
    PresetManager::writeSelection (*xml, presets.getSelection());

    // A/B slots (spec 4). Stored as children that are removed again before replaceState.
    {
        auto* ab = xml->createNewChildElement ("AB");
        ab->setAttribute ("slot", abSlot);
        for (int i = 0; i < 2; ++i)
            if (abStates[(size_t) i].isValid())
                if (auto st = abStates[(size_t) i].createXml())
                {
                    auto* slotEl = ab->createNewChildElement ("SLOT");
                    slotEl->setAttribute ("index", i);
                    PresetManager::writeSelection (*slotEl, abPresets[(size_t) i]);
                    slotEl->addChildElement (st.release());
                }
    }

    juce::MemoryBlock model;
    {
        const juce::ScopedLock sl (modelBlobLock);
        juce::MemoryOutputStream mos;
        if (prepared && ! engine.hasPendingModel() && engine.saveModel (mos))
            model = mos.getMemoryBlock();
        else if (pendingModel.getSize() > 0)
            model = pendingModel;   // not adopted / re-published by the audio thread yet
        // (no copy of an empty block: MemoryBlock's copy assignment would memcpy from a null pointer)
    }

    if (model.getSize() > 0)
        xml->createNewChildElement ("MODEL")->addTextElement (model.toBase64Encoding());

    copyXmlToBinary (*xml, destData);
}

void GoboAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (data == nullptr || sizeInBytes <= 0)
        return;

    auto xml = getXmlFromBinary (data, sizeInBytes);
    if (xml == nullptr || ! xml->hasTagName (apvts.state.getType()))
        return;

    juce::MemoryBlock model;
    if (auto* m = xml->getChildByName ("MODEL"))
    {
        if (! model.fromBase64Encoding (m->getAllSubText()))
            model.reset();
        xml->removeChildElement (m, true);
    }

    abStates = {};
    abPresets = {};
    abSlot = 0;
    if (auto* ab = xml->getChildByName ("AB"))
    {
        abSlot = juce::jlimit (0, 1, ab->getIntAttribute ("slot", 0));
        for (auto* slotEl : ab->getChildWithTagNameIterator ("SLOT"))
            if (auto* st = slotEl->getFirstChildElement())
                if (st->hasTagName (apvts.state.getType()))
                {
                    const int i = slotEl->getIntAttribute ("index", -1);
                    if (i == 0 || i == 1)
                    {
                        abStates[(size_t) i] = juce::ValueTree::fromXml (*st);
                        abPresets[(size_t) i] = presets.readSelection (*slotEl);
                    }
                }
        xml->removeChildElement (ab, true);
    }

    setUiScale ((float) xml->getDoubleAttribute ("uiScale", 1.0));
    presets.setSelection (presets.readSelection (*xml));
    for (auto* attribute : { "preset", "presetName", "presetFactory" })
        xml->removeAttribute (attribute);   // session data, not parameters

    {
        const juce::ScopedLock sl (stateTreeLock);
        apvts.replaceState (juce::ValueTree::fromXml (*xml));
    }
    undoManager.clearUndoHistory();

    const juce::ScopedLock sl (modelBlobLock);
    pendingModel = std::move (model);   // a move: copying an empty block would memcpy from a null pointer
    if (prepared)
    {
        adaptModelToRate (preparedRate);
        if (pendingModel.getSize() > 0)
            engine.queueModel (pendingModel);
        else
            engine.requestResetPath();   // a session without a learned path must not inherit the old one
    }
}

void GoboAudioProcessor::adaptModelToRate (double rate)
{
    // modelBlobLock is held by the caller
    double blobRate = 0.0;
    int hop = 0, parts = 0;
    if (pendingModel.getSize() == 0 || ! GoboEngine::readModelHeader (pendingModel, hop, parts, blobRate))
        return;
    if (std::abs (blobRate - rate) < 0.5)
        return;

    juce::MemoryBlock converted;
    if (GoboEngine::convertModelBlob (pendingModel, rate, converted))
        pendingModel = std::move (converted);
    else
        pendingModel.reset();
    forceTrackPending.store (true);   // spec 5.12: re-converge at the new rate in Track
}

//==============================================================================
juce::AudioProcessorEditor* GoboAudioProcessor::createEditor()
{
    return new GoboAudioProcessorEditor (*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new GoboAudioProcessor();
}
