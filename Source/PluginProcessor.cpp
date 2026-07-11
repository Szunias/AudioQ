#include "PluginProcessor.h"
#include "PluginEditor.h"

/**
 * NewProjectAudioProcessor.cpp
 *
 * The core audio-processing logic, including:
 *  - Loading / playing audio via AudioFilePlayer,
 *  - Applying filters & compression,
 *  - Handling tempo-based resampling,
 *  - Granular (small random loops),
 *  - A manual tremolo (simple LFO),
 *  - Bitcrusher (bit depth + downsample),
 *  - Stutter (capture & repeat a chunk),
 *  - Reverse (chunk-based reversal),
 *  - Dry/Wet mix,
 *  - Visualizer updates for the processed signal.
 */

NewProjectAudioProcessor::NewProjectAudioProcessor()
#ifndef JucePlugin_PreferredChannelConfigurations
    : AudioProcessor(BusesProperties()
        .withInput("Input", juce::AudioChannelSet::stereo(), true)
        .withOutput("Output", juce::AudioChannelSet::stereo(), true)
    ),
    apvts(*this, nullptr, "PARAMETERS", createParameters())
#endif
{
    // Configure our two StateVariable filters
    lpf.setType(juce::dsp::StateVariableTPTFilterType::lowpass);
    hpf.setType(juce::dsp::StateVariableTPTFilterType::highpass);
}

NewProjectAudioProcessor::~NewProjectAudioProcessor()
{
}

//==============================================================================
const juce::String NewProjectAudioProcessor::getName() const
{
    return "DragDropTimeStretchPlugin";
}

bool NewProjectAudioProcessor::acceptsMidi()  const { return false; }
bool NewProjectAudioProcessor::producesMidi() const { return false; }
bool NewProjectAudioProcessor::isMidiEffect() const { return false; }
double NewProjectAudioProcessor::getTailLengthSeconds() const { return 0.0; }

int  NewProjectAudioProcessor::getNumPrograms() { return 1; }
int  NewProjectAudioProcessor::getCurrentProgram() { return 0; }
void NewProjectAudioProcessor::setCurrentProgram(int) {}
const juce::String NewProjectAudioProcessor::getProgramName(int) { return {}; }
void NewProjectAudioProcessor::changeProgramName(int, const juce::String&) {}

//==============================================================================
#ifndef JucePlugin_PreferredChannelConfigurations
bool NewProjectAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    // Only support stereo output
    if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo())
        return false;
    return true;
}
#endif

//==============================================================================
void NewProjectAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    // Prepare our audio file player
    audioFilePlayer.prepareToPlay(samplesPerBlock, sampleRate);

    // Setup DSP chain
    juce::dsp::ProcessSpec spec;
    spec.sampleRate = sampleRate;
    spec.maximumBlockSize = (juce::uint32)samplesPerBlock;
    spec.numChannels = 2;

    // Prepare filters
    lpf.prepare(spec);
    hpf.prepare(spec);
    lpf.reset();
    hpf.reset();

    // Prepare compressor
    compressor.prepare(spec);
    compressor.reset();

    // Visualization buffer
    visualizerBuffer.setSize(2, samplesPerBlock);
    visualizerBuffer.clear();

    // Tremolo
    currentSR = sampleRate;
    tremoloPhase = 0.0f;

    // Reset bitcrusher state
    crushHeldSample[0] = 0.0f;
    crushHeldSample[1] = 0.0f;
    crushHoldCounter = 0;

    // Reset stutter state
    stutterCaptured = false;
    stutterReadPos = 0;
    stutterLength = 0;

    // Initialize stutter history buffer (~1 second of audio for meaningful captures)
    stutterHistorySize = (int)sampleRate;
    stutterHistory.setSize(2, stutterHistorySize);
    stutterHistory.clear();
    stutterHistoryWritePos = 0;

    // Pre-allocate stutter buffer to max possible size (sampleRate/2 for min rate 2Hz)
    stutterBuffer.setSize(2, juce::jmax(1, (int)(sampleRate / 2.0)));

    // Pre-allocate dry buffer for dry/wet mixing (avoids audio-thread heap allocation)
    dryBuffer.setSize(2, samplesPerBlock);
    dryBuffer.clear();

    // Reverse chunk playback state
    reverseLength = juce::jmax(1, (int)(sampleRate * 0.18));
    reverseBuffer.setSize(2, reverseLength);
    reverseBuffer.clear();
    reverseReadPos = 0;
    reverseChunkReady.store(false);
}

void NewProjectAudioProcessor::releaseResources()
{
    // Cleanup
    audioFilePlayer.releaseResources();
}

//==============================================================================
void NewProjectAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer,
    juce::MidiBuffer& midiMessages)
{
    juce::ignoreUnused(midiMessages);
    juce::ScopedNoDenormals noDenormals;

    // Grab parameter values from APVTS
    float gainValue = *apvts.getRawParameterValue("GAIN");
    float tempoValue = *apvts.getRawParameterValue("TEMPO");
    float lpfCutoff = *apvts.getRawParameterValue("LPF");
    float hpfCutoff = *apvts.getRawParameterValue("HPF");

    float cThresh = *apvts.getRawParameterValue("COMPTHRESH");
    float cRatio = *apvts.getRawParameterValue("COMPRATIO");
    float cAttack = *apvts.getRawParameterValue("COMPATTACK");
    float cRelease = *apvts.getRawParameterValue("COMPRELEASE");

    float grainSize = *apvts.getRawParameterValue("GRAIN_SIZE");
    float grainDensity = *apvts.getRawParameterValue("GRAIN_DENSITY");

    float tremRate = *apvts.getRawParameterValue("TREM_RATE");
    float tremDepth = *apvts.getRawParameterValue("TREM_DEPTH");

    float crushBits = *apvts.getRawParameterValue("CRUSH_BITS");
    float crushDownsample = *apvts.getRawParameterValue("CRUSH_DOWNSAMPLE");
    float stutterRate = *apvts.getRawParameterValue("STUTTER_RATE");
    float dryWet = *apvts.getRawParameterValue("DRY_WET");

    // Adjust file player speed from tempo
    double ratio = (double)tempoValue / 120.0;
    audioFilePlayer.setResamplingRatio(ratio);

    // Granular
    audioFilePlayer.setGrainSize(grainSize);
    audioFilePlayer.setGrainDensity(grainDensity);

    // Fetch audio from the file player
    juce::AudioSourceChannelInfo info(buffer);
    audioFilePlayer.getNextAudioBlock(info);

    // ---- Save dry copy before effects (into pre-allocated buffer, no heap allocation) ----
    bool hasDryCopy = false;
    if (dryWet < 1.0f)
    {
        int numCh = juce::jmin(dryBuffer.getNumChannels(), buffer.getNumChannels());
        int numSmp = juce::jmin(buffer.getNumSamples(), dryBuffer.getNumSamples());
        for (int ch = 0; ch < numCh; ++ch)
            dryBuffer.copyFrom(ch, 0, buffer, ch, 0, numSmp);
        hasDryCopy = true;
    }

    // ---- DSP context (shared by filters and compressor) ----
    juce::dsp::AudioBlock<float> dspBlock(buffer);
    juce::dsp::ProcessContextReplacing<float> ctx(dspBlock);

    // ---- Filters ----
    if (filtersOn.load())
    {
        lpf.setCutoffFrequency(lpfCutoff);
        hpf.setCutoffFrequency(hpfCutoff);
        lpf.process(ctx);
        hpf.process(ctx);
    }

    // ---- Compressor ----
    if (compressorOn.load())
    {
        compressor.setThreshold(cThresh);
        compressor.setRatio(cRatio);
        compressor.setAttack(cAttack);
        compressor.setRelease(cRelease);
        compressor.process(ctx);

        // Auto make-up gain keeps compressor moves clearly audible.
        float makeupDb = juce::jlimit(0.0f, 18.0f, (-cThresh) * (1.0f - (1.0f / juce::jmax(1.0f, cRatio))) * 0.35f);
        buffer.applyGain(juce::Decibels::decibelsToGain(makeupDb));
    }

    // ---- Tremolo ----
    if (tremoloOn && tremDepth > 0.0f)
    {
        int numSamples = buffer.getNumSamples();
        int numChannels = buffer.getNumChannels();

        float phaseInc = (float)(2.0 * juce::MathConstants<double>::pi * tremRate / currentSR);

        for (int sample = 0; sample < numSamples; ++sample)
        {
            float lfoVal = 0.5f + 0.5f * std::sin(tremoloPhase);
            float shapedLfo = lfoVal * lfoVal;
            float minGain = juce::jmax(0.0f, 1.0f - (tremDepth * 2.0f));
            float amplitude = juce::jmap(shapedLfo, 0.0f, 1.0f, minGain, 1.0f);

            for (int ch = 0; ch < numChannels; ++ch)
            {
                float* writePtr = buffer.getWritePointer(ch);
                writePtr[sample] *= amplitude;
            }

            tremoloPhase += phaseInc;
            if (tremoloPhase > juce::MathConstants<float>::twoPi)
                tremoloPhase -= juce::MathConstants<float>::twoPi;
        }
    }

    // ---- Bitcrusher ----
    if (crushBits < 15.5f || crushDownsample > 1.5f)
    {
        float levels = std::pow(2.0f, crushBits);
        int dsRate = juce::jmax(1, (int)crushDownsample);
        int numSamples = buffer.getNumSamples();
        int numChannels = juce::jmin(2, buffer.getNumChannels());

        for (int s = 0; s < numSamples; ++s)
        {
            for (int ch = 0; ch < numChannels; ++ch)
            {
                float* data = buffer.getWritePointer(ch);
                if (crushHoldCounter == 0)
                {
                    // Bit depth reduction: quantize to fewer levels
                    crushHeldSample[ch] = std::round(data[s] * levels) / levels;
                }
                data[s] = crushHeldSample[ch];
            }
            crushHoldCounter = (crushHoldCounter + 1) % dsRate;
        }
    }

    // ---- Continuously record into stutter history buffer ----
    {
        int numSamples = buffer.getNumSamples();
        int numChannels = juce::jmin(2, buffer.getNumChannels());
        if (stutterHistorySize > 0)
        {
            for (int s = 0; s < numSamples; ++s)
            {
                for (int ch = 0; ch < numChannels; ++ch)
                    stutterHistory.getWritePointer(ch)[stutterHistoryWritePos] = buffer.getReadPointer(ch)[s];
                stutterHistoryWritePos = (stutterHistoryWritePos + 1) % stutterHistorySize;
            }
        }
    }

    // ---- Stutter ----
    if (stutterOn)
    {
        int targetLen = juce::jmax(64, (int)(currentSR / (double)stutterRate));
        int numSamples = buffer.getNumSamples();
        int numChannels = juce::jmin(2, buffer.getNumChannels());

        // Capture a new stutter chunk from history when first enabled or rate changes
        if (!stutterCaptured || stutterLength != targetLen)
        {
            stutterLength = juce::jmin(targetLen, stutterBuffer.getNumSamples());

            // Copy from the history buffer (most recent audio) instead of tiling current block
            if (stutterHistorySize > 0)
            {
                for (int ch = 0; ch < numChannels; ++ch)
                {
                    const float* hist = stutterHistory.getReadPointer(ch);
                    float* dst = stutterBuffer.getWritePointer(ch);
                    for (int s = 0; s < stutterLength; ++s)
                    {
                        int histIdx = (stutterHistoryWritePos - stutterLength + s + stutterHistorySize) % stutterHistorySize;
                        dst[s] = hist[histIdx];
                    }
                }
            }
            stutterReadPos = 0;
            stutterCaptured = true;
        }

        // Replace audio with repeated stutter chunk
        for (int s = 0; s < numSamples; ++s)
        {
            for (int ch = 0; ch < numChannels; ++ch)
            {
                buffer.getWritePointer(ch)[s] =
                    stutterBuffer.getReadPointer(juce::jmin(ch, stutterBuffer.getNumChannels() - 1))[stutterReadPos];
            }
            stutterReadPos = (stutterReadPos + 1) % stutterLength;
        }
    }

    // ---- Reverse (chunk-based glitch) ----
    if (reverseOn)
    {
        const int targetLen = juce::jlimit(512, juce::jmax(512, stutterHistorySize), juce::jmax(1, (int)(currentSR * 0.18)));
        int numSamples = buffer.getNumSamples();
        int numChannels = juce::jmin(2, buffer.getNumChannels());

        if (reverseLength != targetLen)
        {
            reverseLength = juce::jmin(targetLen, reverseBuffer.getNumSamples());
            reverseChunkReady.store(false);
        }

        auto refillReverseChunk = [this, numChannels]()
            {
                if (stutterHistorySize <= 0)
                    return;

                for (int ch = 0; ch < numChannels; ++ch)
                {
                    const float* hist = stutterHistory.getReadPointer(ch);
                    float* dst = reverseBuffer.getWritePointer(ch);
                    for (int s = 0; s < reverseLength; ++s)
                    {
                        int histIdx = (stutterHistoryWritePos - 1 - s + stutterHistorySize) % stutterHistorySize;
                        dst[s] = hist[histIdx];
                    }
                }

                reverseReadPos = 0;
                reverseChunkReady.store(true);
            };

        if (!reverseChunkReady.load())
            refillReverseChunk();

        for (int s = 0; s < numSamples; ++s)
        {
            if (reverseReadPos >= reverseLength)
                refillReverseChunk();

            for (int ch = 0; ch < numChannels; ++ch)
            {
                float* data = buffer.getWritePointer(ch);
                data[s] = reverseBuffer.getReadPointer(ch)[reverseReadPos];
            }

            ++reverseReadPos;
        }
    }

    // ---- Dry/Wet mix ----
    if (dryWet < 1.0f && hasDryCopy)
    {
        int numCh = juce::jmin(dryBuffer.getNumChannels(), buffer.getNumChannels());
        int numSamples = juce::jmin(buffer.getNumSamples(), dryBuffer.getNumSamples());
        for (int ch = 0; ch < numCh; ++ch)
        {
            float* wet = buffer.getWritePointer(ch);
            const float* dry = dryBuffer.getReadPointer(ch);
            for (int s = 0; s < numSamples; ++s)
            {
                wet[s] = dry[s] * (1.0f - dryWet) + wet[s] * dryWet;
            }
        }
    }

    // ---- Final overall gain ----
    buffer.applyGain(gainValue);

    // ---- Volume Safety ----
    {
        float peakLevel = 0.0f;
        for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
            peakLevel = juce::jmax(peakLevel, buffer.getMagnitude(ch, 0, buffer.getNumSamples()));
        if (peakLevel > 4.0f)
        {
            dangerousVolumeDetected.store(true);
            buffer.clear();
            return;
        }
        dangerousVolumeDetected.store(false);
    }

    // ---- Copy to visualizer (no heap allocation) ----
    {
        const juce::ScopedLock sl(bufferLock);
        int vizSamples = juce::jmin(buffer.getNumSamples(), visualizerBuffer.getNumSamples());
        int vizChannels = juce::jmin(buffer.getNumChannels(), visualizerBuffer.getNumChannels());
        for (int ch = 0; ch < vizChannels; ++ch)
            visualizerBuffer.copyFrom(ch, 0, buffer, ch, 0, vizSamples);
    }
}

bool NewProjectAudioProcessor::hasEditor() const
{
    return true;
}

juce::AudioProcessorEditor* NewProjectAudioProcessor::createEditor()
{
    // Our custom editor
    return new NewProjectAudioProcessorEditor(*this);
}

//==============================================================================
void NewProjectAudioProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    // Save APVTS
    juce::MemoryOutputStream mos(destData, true);
    apvts.state.writeToStream(mos);
}

void NewProjectAudioProcessor::setStateInformation(const void* data, int sizeInBytes)
{
#if JucePlugin_Build_Standalone
    juce::ignoreUnused(data, sizeInBytes);
    return;
#else
    // Restore APVTS
    auto tree = juce::ValueTree::readFromData(data, (size_t)sizeInBytes);
    if (tree.isValid())
        apvts.replaceState(tree);
#endif
}

juce::AudioProcessorValueTreeState::ParameterLayout NewProjectAudioProcessor::createParameters()
{
    std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

    // Gain (0..3.1623 => ~ +10 dB)
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "GAIN", "Gain", 0.0f, 3.1623f, 1.0f
    ));

    // Tempo
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "TEMPO", "Tempo (BPM)", 20.0f, 300.0f, 120.0f
    ));

    // LPF, HPF (logarithmic skew so lower frequencies get more knob range)
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "LPF", "LPF (Hz)",
        juce::NormalisableRange<float>(20.0f, 20000.0f, 1.0f, 0.3f),
        20000.0f
    ));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "HPF", "HPF (Hz)",
        juce::NormalisableRange<float>(20.0f, 20000.0f, 1.0f, 0.3f),
        20.0f
    ));

    // Compressor
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "COMPTHRESH", "Threshold (dB)", -60.0f, 0.0f, -30.0f
    ));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "COMPRATIO", "Ratio", 1.0f, 20.0f, 6.0f
    ));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "COMPATTACK", "Attack (ms)", 1.0f, 200.0f, 5.0f
    ));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "COMPRELEASE", "Release (ms)", 5.0f, 1000.0f, 150.0f
    ));

    // Granular
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "GRAIN_SIZE", "Grain Size", 0.05f, 0.5f, 0.1f
    ));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "GRAIN_DENSITY", "Grain Density", 0.1f, 1.0f, 0.5f
    ));

    // Tremolo
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "TREM_RATE", "Tremolo Rate (Hz)", 0.1f, 10.0f, 5.0f
    ));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "TREM_DEPTH", "Tremolo Depth", 0.0f, 1.0f, 0.85f
    ));

    // Bitcrusher
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "CRUSH_BITS", "Crush Bits", 1.0f, 16.0f, 16.0f
    ));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "CRUSH_DOWNSAMPLE", "Crush Downsample", 1.0f, 40.0f, 1.0f
    ));

    // Stutter
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "STUTTER_RATE", "Stutter Rate (Hz)", 2.0f, 32.0f, 8.0f
    ));

    // Dry/Wet
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "DRY_WET", "Dry/Wet", 0.0f, 1.0f, 1.0f
    ));

    return { params.begin(), params.end() };
}

void NewProjectAudioProcessor::getVisualizerBuffer(juce::AudioBuffer<float>& outBuffer)
{
    // Copy the internal buffer used for visualization
    const juce::ScopedLock sl(bufferLock);
    outBuffer.makeCopyOf(visualizerBuffer);
}

juce::AudioProcessor* createPluginFilter()
{
    return new NewProjectAudioProcessor();
}
