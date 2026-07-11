#include "PluginProcessor.h"
#include "PluginEditor.h"

/**
 * NewProjectAudioProcessorEditor.cpp
 *
 * Implementation of the main GUI editor. This file wires up:
 *  - The offline wave + drag-and-drop,
 *  - The bottom wave visualizer,
 *  - Sliders/Buttons for various audio parameters,
 *  - Timers for updating the wave displays,
 *  - A volume warning if the audio gets too loud.
 */

NewProjectAudioProcessorEditor::NewProjectAudioProcessorEditor(NewProjectAudioProcessor& p)
    : AudioProcessorEditor(&p),
    audioProcessor(p),
    // Initialize the DragDropOfflineWave with references
    topWaveDragDrop(audioProcessor.getAudioFilePlayer(), topColorWave)
{
    setLookAndFeel(&myLookAndFeel);
    setSize(1360, 920);

    // Assign our custom LookAndFeel to the relevant sliders
    gainSlider.setLookAndFeel(&myLookAndFeel);
    tempoSlider.setLookAndFeel(&myLookAndFeel);
    lpfSlider.setLookAndFeel(&myLookAndFeel);
    hpfSlider.setLookAndFeel(&myLookAndFeel);

    compThreshSlider.setLookAndFeel(&myLookAndFeel);
    compRatioSlider.setLookAndFeel(&myLookAndFeel);
    compAttackSlider.setLookAndFeel(&myLookAndFeel);
    compReleaseSlider.setLookAndFeel(&myLookAndFeel);

    grainSizeSlider.setLookAndFeel(&myLookAndFeel);
    grainDensitySlider.setLookAndFeel(&myLookAndFeel);

    tremoloRateSlider.setLookAndFeel(&myLookAndFeel);
    tremoloDepthSlider.setLookAndFeel(&myLookAndFeel);

    crushBitsSlider.setLookAndFeel(&myLookAndFeel);
    crushDownsampleSlider.setLookAndFeel(&myLookAndFeel);
    stutterRateSlider.setLookAndFeel(&myLookAndFeel);
    dryWetSlider.setLookAndFeel(&myLookAndFeel);

    //------------------------------------------------------------------------------
    // Setup callbacks for the top offline waveform:
    //  Single click => set the player position,
    //  Drag => define a region loop
    //------------------------------------------------------------------------------
    topColorWave.setPlayheadCallback([this](double normalizedPos)
        {
            auto& player = audioProcessor.getAudioFilePlayer();

            // Only allow setting position if random & granular are both off
            if (!player.isRandomMode() && !player.isGranularMode())
            {
                double lengthSec = player.getLength();
                double newSec = normalizedPos * lengthSec;
                player.setPosition(newSec);
            }
        });

    topColorWave.setRegionSelectedCallback([this](double startNorm, double endNorm)
        {
            auto& player = audioProcessor.getAudioFilePlayer();

            // Only define region looping if random & granular are off
            if (!player.isRandomMode() && !player.isGranularMode())
            {
                double lengthSec = player.getLength();
                double startSec = startNorm * lengthSec;
                double endSec = endNorm * lengthSec;
                player.setRegionLoop(startSec, endSec, true);
            }
        });

    topColorWave.setPlayheadColor(MyLookAndFeel::kAccentAmber);
    topColorWave.setRegionColor(MyLookAndFeel::kAccentAmber.withAlpha(0.14f));

    //------------------------------------------------------------------------------
    // Sliders + Attachments
    //------------------------------------------------------------------------------

    // Gain
    gainSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    gainSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    addAndMakeVisible(gainSlider);
    gainAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "GAIN", gainSlider);

    // Tempo
    tempoSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    tempoSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    addAndMakeVisible(tempoSlider);
    tempoAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "TEMPO", tempoSlider);

    // LPF
    lpfSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    lpfSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    addAndMakeVisible(lpfSlider);
    lpfAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "LPF", lpfSlider);

    // HPF
    hpfSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    hpfSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    addAndMakeVisible(hpfSlider);
    hpfAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "HPF", hpfSlider);

    filterEnableButton.setClickingTogglesState(true);
    filterEnableButton.setButtonText("Filters OFF");
    filterEnableButton.onClick = [this]
        {
            bool on = filterEnableButton.getToggleState();
            audioProcessor.setFiltersEnabled(on);
            filterEnableButton.setButtonText(on ? "Filters ON" : "Filters OFF");
            repaint();
        };
    addAndMakeVisible(filterEnableButton);

    // Compressor Sliders
    compThreshSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    compRatioSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    compAttackSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    compReleaseSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);

    compThreshSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    compRatioSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    compAttackSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    compReleaseSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);

    addAndMakeVisible(compThreshSlider);
    addAndMakeVisible(compRatioSlider);
    addAndMakeVisible(compAttackSlider);
    addAndMakeVisible(compReleaseSlider);

    compEnableButton.setClickingTogglesState(true);
    compEnableButton.setButtonText("Comp OFF");
    compEnableButton.onClick = [this]
        {
            bool on = compEnableButton.getToggleState();
            audioProcessor.setCompressorEnabled(on);
            compEnableButton.setButtonText(on ? "Comp ON" : "Comp OFF");
            repaint();
        };
    addAndMakeVisible(compEnableButton);

    compThreshAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "COMPTHRESH", compThreshSlider);
    compRatioAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "COMPRATIO", compRatioSlider);
    compAttackAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "COMPATTACK", compAttackSlider);
    compReleaseAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "COMPRELEASE", compReleaseSlider);

    // Granular
    grainSizeSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    grainSizeSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    grainSizeSlider.setRange(0.05f, 0.5f, 0.01f);
    addAndMakeVisible(grainSizeSlider);
    grainSizeAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "GRAIN_SIZE", grainSizeSlider);

    grainDensitySlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    grainDensitySlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    grainDensitySlider.setRange(0.1f, 1.0f, 0.01f);
    addAndMakeVisible(grainDensitySlider);
    grainDensityAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "GRAIN_DENSITY", grainDensitySlider);

    // Tremolo
    tremoloRateSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    tremoloRateSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    addAndMakeVisible(tremoloRateSlider);
    tremoloRateAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "TREM_RATE", tremoloRateSlider);

    tremoloDepthSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    tremoloDepthSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    addAndMakeVisible(tremoloDepthSlider);
    tremoloDepthAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "TREM_DEPTH", tremoloDepthSlider);

    tremoloEnableButton.setClickingTogglesState(true);
    tremoloEnableButton.setButtonText("Tremolo OFF");
    tremoloEnableButton.onClick = [this]
        {
            bool on = tremoloEnableButton.getToggleState();
            audioProcessor.setTremoloEnabled(on);
            tremoloEnableButton.setButtonText(on ? "Tremolo ON" : "Tremolo OFF");
            repaint();
        };
    addAndMakeVisible(tremoloEnableButton);

    //------------------------------------------------------------------------------
    // Glitch section controls
    //------------------------------------------------------------------------------
    crushBitsSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    crushBitsSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    addAndMakeVisible(crushBitsSlider);
    crushBitsAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "CRUSH_BITS", crushBitsSlider);

    crushDownsampleSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    crushDownsampleSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    addAndMakeVisible(crushDownsampleSlider);
    crushDownsampleAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "CRUSH_DOWNSAMPLE", crushDownsampleSlider);

    stutterRateSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    stutterRateSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    addAndMakeVisible(stutterRateSlider);
    stutterRateAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "STUTTER_RATE", stutterRateSlider);

    dryWetSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    dryWetSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 54, 18);
    addAndMakeVisible(dryWetSlider);
    dryWetAttachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
        audioProcessor.getAPVTS(), "DRY_WET", dryWetSlider);

    stutterEnableButton.setClickingTogglesState(true);
    stutterEnableButton.setButtonText("Stutter OFF");
    stutterEnableButton.onClick = [this]
        {
            bool on = stutterEnableButton.getToggleState();
            audioProcessor.setStutterEnabled(on);
            stutterEnableButton.setButtonText(on ? "Stutter ON" : "Stutter OFF");
            repaint();
        };
    addAndMakeVisible(stutterEnableButton);

    reverseButton.setClickingTogglesState(true);
    reverseButton.setButtonText("Reverse OFF");
    reverseButton.onClick = [this]
        {
            bool on = reverseButton.getToggleState();
            audioProcessor.setReverseEnabled(on);
            reverseButton.setButtonText(on ? "Reverse ON" : "Reverse OFF");
            repaint();
        };
    addAndMakeVisible(reverseButton);

    //------------------------------------------------------------------------------
    // Labels
    //------------------------------------------------------------------------------
    gainLabel.setText("GAIN", juce::dontSendNotification);
    gainLabel.setJustificationType(juce::Justification::centred);
    gainLabel.attachToComponent(&gainSlider, false);
    addAndMakeVisible(gainLabel);

    tempoLabel.setText("TEMPO", juce::dontSendNotification);
    tempoLabel.setJustificationType(juce::Justification::centred);
    tempoLabel.attachToComponent(&tempoSlider, false);
    addAndMakeVisible(tempoLabel);

    lpfLabel.setText("LPF", juce::dontSendNotification);
    lpfLabel.setJustificationType(juce::Justification::centred);
    lpfLabel.attachToComponent(&lpfSlider, false);
    addAndMakeVisible(lpfLabel);

    hpfLabel.setText("HPF", juce::dontSendNotification);
    hpfLabel.setJustificationType(juce::Justification::centred);
    hpfLabel.attachToComponent(&hpfSlider, false);
    addAndMakeVisible(hpfLabel);

    compThreshLabel.setText("THRESH", juce::dontSendNotification);
    compThreshLabel.setJustificationType(juce::Justification::centred);
    compThreshLabel.attachToComponent(&compThreshSlider, false);
    addAndMakeVisible(compThreshLabel);

    compRatioLabel.setText("RATIO", juce::dontSendNotification);
    compRatioLabel.setJustificationType(juce::Justification::centred);
    compRatioLabel.attachToComponent(&compRatioSlider, false);
    addAndMakeVisible(compRatioLabel);

    compAttackLabel.setText("ATTACK", juce::dontSendNotification);
    compAttackLabel.setJustificationType(juce::Justification::centred);
    compAttackLabel.attachToComponent(&compAttackSlider, false);
    addAndMakeVisible(compAttackLabel);

    compReleaseLabel.setText("RELEASE", juce::dontSendNotification);
    compReleaseLabel.setJustificationType(juce::Justification::centred);
    compReleaseLabel.attachToComponent(&compReleaseSlider, false);
    addAndMakeVisible(compReleaseLabel);

    grainSizeLabel.setText("GRAIN SIZE", juce::dontSendNotification);
    grainSizeLabel.setJustificationType(juce::Justification::centred);
    grainSizeLabel.attachToComponent(&grainSizeSlider, false);
    addAndMakeVisible(grainSizeLabel);

    grainDensityLabel.setText("DENSITY", juce::dontSendNotification);
    grainDensityLabel.setJustificationType(juce::Justification::centred);
    grainDensityLabel.attachToComponent(&grainDensitySlider, false);
    addAndMakeVisible(grainDensityLabel);

    tremoloRateLabel.setText("RATE", juce::dontSendNotification);
    tremoloRateLabel.setJustificationType(juce::Justification::centred);
    tremoloRateLabel.attachToComponent(&tremoloRateSlider, false);
    addAndMakeVisible(tremoloRateLabel);

    tremoloDepthLabel.setText("DEPTH", juce::dontSendNotification);
    tremoloDepthLabel.setJustificationType(juce::Justification::centred);
    tremoloDepthLabel.attachToComponent(&tremoloDepthSlider, false);
    addAndMakeVisible(tremoloDepthLabel);

    crushBitsLabel.setText("CRUSH", juce::dontSendNotification);
    crushBitsLabel.setJustificationType(juce::Justification::centred);
    crushBitsLabel.attachToComponent(&crushBitsSlider, false);
    addAndMakeVisible(crushBitsLabel);

    crushDownsampleLabel.setText("DOWNSMP", juce::dontSendNotification);
    crushDownsampleLabel.setJustificationType(juce::Justification::centred);
    crushDownsampleLabel.attachToComponent(&crushDownsampleSlider, false);
    addAndMakeVisible(crushDownsampleLabel);

    stutterRateLabel.setText("STUTTER", juce::dontSendNotification);
    stutterRateLabel.setJustificationType(juce::Justification::centred);
    stutterRateLabel.attachToComponent(&stutterRateSlider, false);
    addAndMakeVisible(stutterRateLabel);

    dryWetLabel.setText("DRY/WET", juce::dontSendNotification);
    dryWetLabel.setJustificationType(juce::Justification::centred);
    dryWetLabel.attachToComponent(&dryWetSlider, false);
    addAndMakeVisible(dryWetLabel);

    // Style all labels with new theme colors
    auto styleLabel = [](juce::Label& label)
        {
            label.setColour(juce::Label::textColourId, MyLookAndFeel::kTextSecondary);
            label.setFont(juce::Font(11.0f, juce::Font::bold));
        };

    styleLabel(gainLabel);
    styleLabel(tempoLabel);
    styleLabel(lpfLabel);
    styleLabel(hpfLabel);
    styleLabel(compThreshLabel);
    styleLabel(compRatioLabel);
    styleLabel(compAttackLabel);
    styleLabel(compReleaseLabel);
    styleLabel(grainSizeLabel);
    styleLabel(grainDensityLabel);
    styleLabel(tremoloRateLabel);
    styleLabel(tremoloDepthLabel);
    styleLabel(crushBitsLabel);
    styleLabel(crushDownsampleLabel);
    styleLabel(stutterRateLabel);
    styleLabel(dryWetLabel);

    //------------------------------------------------------------------------------
    // Playback control Buttons
    //------------------------------------------------------------------------------
    playButton.onClick = [this] { togglePlay(); };
    playButton.setButtonText("PLAY");
    addAndMakeVisible(playButton);

    loopButton.setClickingTogglesState(true);
    loopButton.onClick = [this] { toggleLoop(); };
    loopButton.setButtonText("LOOP");
    addAndMakeVisible(loopButton);

    //------------------------------------------------------------------------------
    // Waves
    //------------------------------------------------------------------------------
    addAndMakeVisible(topColorWave);
    addAndMakeVisible(topWaveDragDrop);
    addAndMakeVisible(bottomWave);

    //------------------------------------------------------------------------------
    // Volume warning
    //------------------------------------------------------------------------------
    volumeExceededLabel.setText("WARNING: Volume limit exceeded!\nPress 'Continue' to resume audio.",
        juce::dontSendNotification);
    volumeExceededLabel.setJustificationType(juce::Justification::centred);
    volumeExceededLabel.setColour(juce::Label::textColourId, MyLookAndFeel::kDanger);
    volumeExceededLabel.setFont(juce::Font(13.0f, juce::Font::bold));
    volumeExceededLabel.setVisible(false);
    addAndMakeVisible(volumeExceededLabel);

    continueButton.setButtonText("CONTINUE");
    continueButton.setVisible(false);
    continueButton.onClick = [this]
        {
            audioProcessor.setDangerousVolumeDetected(false);
        };
    addAndMakeVisible(continueButton);

    //------------------------------------------------------------------------------
    // Start a timer to update the wave visuals ~25 times per second
    //------------------------------------------------------------------------------
    startTimerHz(25);
}

NewProjectAudioProcessorEditor::~NewProjectAudioProcessorEditor()
{
    stopTimer();

    // Reset attachments before sliders are destroyed (prevent use-after-free)
    gainAttachment.reset();
    tempoAttachment.reset();
    lpfAttachment.reset();
    hpfAttachment.reset();
    compThreshAttachment.reset();
    compRatioAttachment.reset();
    compAttackAttachment.reset();
    compReleaseAttachment.reset();
    grainSizeAttachment.reset();
    grainDensityAttachment.reset();
    tremoloRateAttachment.reset();
    tremoloDepthAttachment.reset();
    crushBitsAttachment.reset();
    crushDownsampleAttachment.reset();
    stutterRateAttachment.reset();
    dryWetAttachment.reset();

    setLookAndFeel(nullptr);

    // Reset custom LookAndFeel to avoid dangling pointers
    gainSlider.setLookAndFeel(nullptr);
    tempoSlider.setLookAndFeel(nullptr);
    lpfSlider.setLookAndFeel(nullptr);
    hpfSlider.setLookAndFeel(nullptr);

    compThreshSlider.setLookAndFeel(nullptr);
    compRatioSlider.setLookAndFeel(nullptr);
    compAttackSlider.setLookAndFeel(nullptr);
    compReleaseSlider.setLookAndFeel(nullptr);

    grainSizeSlider.setLookAndFeel(nullptr);
    grainDensitySlider.setLookAndFeel(nullptr);

    tremoloRateSlider.setLookAndFeel(nullptr);
    tremoloDepthSlider.setLookAndFeel(nullptr);

    crushBitsSlider.setLookAndFeel(nullptr);
    crushDownsampleSlider.setLookAndFeel(nullptr);
    stutterRateSlider.setLookAndFeel(nullptr);
    dryWetSlider.setLookAndFeel(nullptr);
}

void NewProjectAudioProcessorEditor::paint(juce::Graphics& g)
{
    // Background gradient
    myLookAndFeel.drawEditorBackground(g, getWidth(), getHeight());

    // Header bar
    myLookAndFeel.drawHeaderBar(g, getWidth());

    // Display and control surfaces
    myLookAndFeel.drawSectionPanel(g, sourceSection, "Source Display");
    myLookAndFeel.drawSectionPanel(g, modeSection, "File / Playback");
    myLookAndFeel.drawSectionPanel(g, liveSection, "Live Output");
    myLookAndFeel.drawSectionPanel(g, mainSection, "Main");
    myLookAndFeel.drawSectionPanel(g, filterSection, "Filters", filterEnableButton.getToggleState());
    myLookAndFeel.drawSectionPanel(g, compSection, "Compressor", compEnableButton.getToggleState());
    myLookAndFeel.drawSectionPanel(g, granularSection, "Granular");
    myLookAndFeel.drawSectionPanel(g, tremoloSection, "Tremolo", tremoloEnableButton.getToggleState());
    myLookAndFeel.drawSectionPanel(g, glitchSection, "Glitch", stutterEnableButton.getToggleState() || reverseButton.getToggleState());

    // Dotted vertical separator lines between control sections
    auto drawDottedSeparator = [&](float xPos, float top, float bottom)
        {
            g.setColour(MyLookAndFeel::kPanelHairline.withAlpha(0.25f));
            float yPos = top;
            while (yPos < bottom)
            {
                float dotEnd = juce::jmin(yPos + 2.0f, bottom);
                g.drawVerticalLine((int)xPos, yPos, dotEnd);
                yPos = dotEnd + 4.0f;
            }
        };

    // Draw separators between each control section
    float controlsTop = mainSection.getY() + 8.0f;
    float controlsBottom = mainSection.getBottom() - 8.0f;

    if (!mainSection.isEmpty() && !filterSection.isEmpty())
        drawDottedSeparator((mainSection.getRight() + filterSection.getX()) * 0.5f, controlsTop, controlsBottom);
    if (!filterSection.isEmpty() && !compSection.isEmpty())
        drawDottedSeparator((filterSection.getRight() + compSection.getX()) * 0.5f, controlsTop, controlsBottom);
    if (!compSection.isEmpty() && !granularSection.isEmpty())
        drawDottedSeparator((compSection.getRight() + granularSection.getX()) * 0.5f, controlsTop, controlsBottom);
    if (!granularSection.isEmpty() && !tremoloSection.isEmpty())
        drawDottedSeparator((granularSection.getRight() + tremoloSection.getX()) * 0.5f, controlsTop, controlsBottom);
    if (!tremoloSection.isEmpty() && !glitchSection.isEmpty())
        drawDottedSeparator((tremoloSection.getRight() + glitchSection.getX()) * 0.5f, controlsTop, controlsBottom);
}

void NewProjectAudioProcessorEditor::resized()
{
    auto area = getLocalBounds();
    area.removeFromTop(56);

    auto content = area.reduced(18, 16);
    constexpr int gap = 12;

    auto sourceArea = content.removeFromTop(270);
    sourceSection = sourceArea.toFloat();
    topColorWave.setBounds(sourceArea.reduced(12, 14).withTrimmedTop(18));

    content.removeFromTop(gap);

    auto modeArea = content.removeFromTop(90);
    modeSection = modeArea.toFloat();
    topWaveDragDrop.setBounds(modeArea.reduced(10, 4).withTrimmedTop(28));

    content.removeFromTop(gap);

    auto liveArea = content.removeFromTop(170);
    liveSection = liveArea.toFloat();
    bottomWave.setBounds(liveArea.reduced(12, 14).withTrimmedTop(18));

    content.removeFromTop(gap);

    auto warningArea = content.removeFromBottom(56);
    volumeExceededLabel.setBounds(warningArea.removeFromLeft(warningArea.getWidth() - 132).reduced(8, 6));
    continueButton.setBounds(warningArea.reduced(6).withSizeKeepingCentre(120, 28));

    content.removeFromBottom(4);

    // 6 sections + 5 gaps
    auto controlsArea = content;
    int totalGaps = 5 * gap;
    int availW = controlsArea.getWidth() - totalGaps;

    int mainW     = (int)(availW * 0.13f);
    int filterW   = (int)(availW * 0.11f);
    int compW     = (int)(availW * 0.24f);
    int granW     = (int)(availW * 0.12f);
    int tremW     = (int)(availW * 0.15f);
    // glitch gets the rest

    auto layoutSection = [](juce::Rectangle<int> areaToUse)
        {
            auto inner = areaToUse.reduced(10, 10);
            inner.removeFromTop(32);
            return inner;
        };

    auto mainArea = controlsArea.removeFromLeft(mainW);
    mainSection = mainArea.toFloat();
    {
        auto inner = layoutSection(mainArea);
        auto knobRow = inner.removeFromTop(96);
        gainSlider.setBounds(knobRow.removeFromLeft(knobRow.getWidth() / 2).withSizeKeepingCentre(68, 68));
        tempoSlider.setBounds(knobRow.withSizeKeepingCentre(68, 68));

        inner.removeFromTop(4);
        auto btnRow = inner.removeFromTop(34);
        playButton.setBounds(btnRow.removeFromLeft(btnRow.getWidth() / 2).reduced(4, 2));
        loopButton.setBounds(btnRow.reduced(4, 2));
    }

    controlsArea.removeFromLeft(gap);

    auto filterArea = controlsArea.removeFromLeft(filterW);
    filterSection = filterArea.toFloat();
    {
        auto inner = layoutSection(filterArea);
        filterEnableButton.setBounds(inner.removeFromTop(28).reduced(4, 0));
        inner.removeFromTop(4);
        auto knobRow = inner.removeFromTop(96);
        lpfSlider.setBounds(knobRow.removeFromLeft(knobRow.getWidth() / 2).withSizeKeepingCentre(60, 60));
        hpfSlider.setBounds(knobRow.withSizeKeepingCentre(60, 60));
    }

    controlsArea.removeFromLeft(gap);

    auto compArea = controlsArea.removeFromLeft(compW);
    compSection = compArea.toFloat();
    {
        auto inner = layoutSection(compArea);
        compEnableButton.setBounds(inner.removeFromTop(28).reduced(4, 0));
        inner.removeFromTop(4);
        auto knobRow = inner.removeFromTop(96);
        int knobW = knobRow.getWidth() / 4;
        compThreshSlider.setBounds(knobRow.removeFromLeft(knobW).withSizeKeepingCentre(66, 66));
        compRatioSlider.setBounds(knobRow.removeFromLeft(knobW).withSizeKeepingCentre(66, 66));
        compAttackSlider.setBounds(knobRow.removeFromLeft(knobW).withSizeKeepingCentre(66, 66));
        compReleaseSlider.setBounds(knobRow.withSizeKeepingCentre(66, 66));
    }

    controlsArea.removeFromLeft(gap);

    auto granArea = controlsArea.removeFromLeft(granW);
    granularSection = granArea.toFloat();
    {
        auto inner = layoutSection(granArea);
        auto knobRow = inner.removeFromTop(96);
        grainSizeSlider.setBounds(knobRow.removeFromLeft(knobRow.getWidth() / 2).withSizeKeepingCentre(62, 62));
        grainDensitySlider.setBounds(knobRow.withSizeKeepingCentre(62, 62));
    }

    controlsArea.removeFromLeft(gap);

    auto tremArea = controlsArea.removeFromLeft(tremW);
    tremoloSection = tremArea.toFloat();
    {
        auto inner = layoutSection(tremArea);
        tremoloEnableButton.setBounds(inner.removeFromTop(28).reduced(4, 0));
        inner.removeFromTop(4);
        auto knobRow = inner.removeFromTop(96);
        tremoloRateSlider.setBounds(knobRow.removeFromLeft(knobRow.getWidth() / 2).withSizeKeepingCentre(68, 68));
        tremoloDepthSlider.setBounds(knobRow.withSizeKeepingCentre(68, 68));
    }

    controlsArea.removeFromLeft(gap);

    // Glitch section gets remaining width
    auto glitchArea = controlsArea;
    glitchSection = glitchArea.toFloat();
    {
        auto inner = layoutSection(glitchArea);
        // Two buttons on top row
        auto btnRow = inner.removeFromTop(28);
        stutterEnableButton.setBounds(btnRow.removeFromLeft(btnRow.getWidth() / 2).reduced(4, 0));
        reverseButton.setBounds(btnRow.reduced(4, 0));

        inner.removeFromTop(4);
        // Four knobs
        auto knobRow = inner.removeFromTop(96);
        int knobW = knobRow.getWidth() / 4;
        crushBitsSlider.setBounds(knobRow.removeFromLeft(knobW).withSizeKeepingCentre(64, 64));
        crushDownsampleSlider.setBounds(knobRow.removeFromLeft(knobW).withSizeKeepingCentre(64, 64));
        stutterRateSlider.setBounds(knobRow.removeFromLeft(knobW).withSizeKeepingCentre(64, 64));
        dryWetSlider.setBounds(knobRow.withSizeKeepingCentre(64, 64));
    }
}

void NewProjectAudioProcessorEditor::timerCallback()
{
    // 1) Update top wave's playhead
    double currentPos = audioProcessor.getAudioFilePlayer().getPosition();
    double length = audioProcessor.getAudioFilePlayer().getLength();
    double posFraction = (length > 0.0) ? (currentPos / length) : 0.0;
    topColorWave.setPlayheadPosition(posFraction);

    // 2) Update the Play button text
    if (audioProcessor.getAudioFilePlayer().isPlaying())
        playButton.setButtonText("STOP");
    else
        playButton.setButtonText("PLAY");

    // 3) Update the bottom wave visualizer
    updateVisualizer();

    // 4) Check volume warning
    bool isDangerous = audioProcessor.isDangerousVolumeDetected();
    volumeExceededLabel.setVisible(isDangerous);
    continueButton.setVisible(isDangerous);

    // 5) Repaint for animated section glow when effects are active
    if (filterEnableButton.getToggleState() || compEnableButton.getToggleState() ||
        tremoloEnableButton.getToggleState() || stutterEnableButton.getToggleState() ||
        reverseButton.getToggleState())
    {
        repaint();
    }
}

void NewProjectAudioProcessorEditor::updateVisualizer()
{
    juce::AudioBuffer<float> bufferCopy;
    audioProcessor.getVisualizerBuffer(bufferCopy);
    bottomWave.pushBuffer(bufferCopy);
}

void NewProjectAudioProcessorEditor::togglePlay()
{
    auto& player = audioProcessor.getAudioFilePlayer();
    if (player.isPlaying())
        player.stop();
    else
        player.start();
}

void NewProjectAudioProcessorEditor::toggleLoop()
{
    bool loopState = loopButton.getToggleState();
    audioProcessor.getAudioFilePlayer().setLooping(loopState);
}
