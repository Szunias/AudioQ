#include "DragDropOfflineWave.h"

/**
 * DragDropOfflineWave.cpp
 *
 * Implementation of the DragDropOfflineWave component, which:
 *  - Accepts drag & drop of audio files,
 *  - Loads them into the AudioFilePlayer and updates the waveform display,
 *  - Shows two toggle buttons for Random Mode and Granular Mode.
 */

DragDropOfflineWave::DragDropOfflineWave(AudioFilePlayer& p,
    ColorizedOfflineWaveComponent& offlineWaveRef)
    : player(p), offlineWave(offlineWaveRef)
{
    // Random mode button (toggle state managed manually in toggleRandomMode)
    addAndMakeVisible(randomModeButton);
    randomModeButton.setVisible(false); // hidden until a file is dropped
    randomModeButton.onClick = [this] { toggleRandomMode(); };

    // Granular mode button (toggle state managed manually in toggleGranularMode)
    addAndMakeVisible(granularModeButton);
    granularModeButton.setVisible(false); // hidden until a file is dropped
    granularModeButton.onClick = [this] { toggleGranularMode(); };
}

DragDropOfflineWave::~DragDropOfflineWave()
{
    player.onRandomRegionChanged = nullptr;
}

bool DragDropOfflineWave::isInterestedInFileDrag(const juce::StringArray&)
{
    // We accept any file (could restrict to .wav or .aif if you like)
    return true;
}

void DragDropOfflineWave::fileDragEnter(const juce::StringArray&, int, int)
{
    isDraggingOver = true;
    repaint();
}

void DragDropOfflineWave::fileDragExit(const juce::StringArray&)
{
    isDraggingOver = false;
    repaint();
}

void DragDropOfflineWave::filesDropped(const juce::StringArray& files, int, int)
{
    isDraggingOver = false;
    repaint();

    if (files.size() > 0)
    {
        juce::File droppedFile(files[0]);
        if (droppedFile.existsAsFile())
        {
            // 1) Load into the AudioFilePlayer
            player.loadFile(droppedFile);
            // 2) Load to offline buffer for the visual waveform
            bool okOffline = player.loadFileToBuffer(droppedFile);

            if (okOffline)
            {
                // Update the waveform display with the newly loaded offlineBuffer
                offlineWave.setOfflineBuffer(player.getOfflineBuffer());
                offlineWave.setPlayheadPosition(0.0);
                offlineWave.setPlayheadColor(juce::Colour(0xFFFFB347));
                offlineWave.setRegionColor(juce::Colour(0xFFFFB347).withAlpha(0.14f));
                // Clear any region selection
                offlineWave.setRegionSelectionNormalized(0.0, 0.0);
            }

            // Show the 2 toggle buttons (Random / Granular)
            randomModeButton.setVisible(true);
            granularModeButton.setVisible(true);

            // Reset states
            player.setRandomMode(false);
            isRandomModeOn = false;
            randomModeButton.setToggleState(false, juce::dontSendNotification);
            randomModeButton.setButtonText("Enable Random Mode");

            player.setGranularMode(false);
            isGranularModeOn = false;
            granularModeButton.setToggleState(false, juce::dontSendNotification);
            granularModeButton.setButtonText("Enable Granular Mode");
        }
    }
}

void DragDropOfflineWave::paint(juce::Graphics& g)
{
    auto bounds = getLocalBounds().toFloat();
    juce::Colour baseFill = juce::Colour(0xFF171C23);

    if (isDraggingOver)
    {
        // Drag-over: thicker double-border glow
        g.setColour(juce::Colour(0x30FFB347));
        g.fillRoundedRectangle(bounds, 8.0f);

        // Outer glow border
        g.setColour(juce::Colour(0x50FFB347));
        g.drawRoundedRectangle(bounds.reduced(0.5f), 8.0f, 2.0f);

        // Inner glow border
        g.setColour(juce::Colour(0xFFFFB347));
        g.drawRoundedRectangle(bounds.reduced(3.0f), 6.0f, 1.5f);

        // "Release to load file" centered text
        g.setColour(juce::Colour(0xFFF5F1E8));
        g.setFont(juce::Font(14.0f, juce::Font::bold));
        g.drawText("Release to load file", getLocalBounds(), juce::Justification::centred, true);
    }
    else
    {
        juce::ColourGradient panelGrad(baseFill.brighter(0.02f), bounds.getCentreX(), bounds.getY(),
                                       juce::Colour(0xFF12171D), bounds.getCentreX(), bounds.getBottom(),
                                       false);
        g.setGradientFill(panelGrad);
        g.fillRoundedRectangle(bounds, 8.0f);

        if (!randomModeButton.isVisible() && !granularModeButton.isVisible())
        {
            // Empty state: dashed border
            {
                juce::Path sourcePath;
                sourcePath.addRoundedRectangle(bounds.reduced(4.0f), 6.0f);
                juce::Path dashedPath;
                float dashLengths[] = { 6.0f, 4.0f };
                juce::PathStrokeType strokeType(1.0f);
                strokeType.createDashedStroke(dashedPath, sourcePath, dashLengths, 2);
                g.setColour(juce::Colour(0xFF58626D));
                g.fillPath(dashedPath);
            }

            // Down-arrow icon
            {
                float cx = bounds.getCentreX();
                float cy = bounds.getCentreY() - 6.0f;
                juce::Path arrow;
                arrow.addArrow(juce::Line<float>(cx, cy - 10.0f, cx, cy + 6.0f), 2.0f, 8.0f, 6.0f);
                g.setColour(juce::Colour(0xFF6D7680));
                g.fillPath(arrow);
            }

            // Refined text
            g.setColour(juce::Colour(0xFFF5F1E8));
            g.setFont(juce::Font(14.0f, juce::Font::bold));
            g.drawText("DROP SOURCE AUDIO", getLocalBounds().reduced(18, 8),
                       juce::Justification::centredLeft, true);

            g.setColour(juce::Colour(0xFF8D97A2));
            g.setFont(juce::Font(11.5f, juce::Font::plain));
            g.drawText("Drag a WAV or AIFF file here to begin",
                       getLocalBounds().reduced(18, 8).withTrimmedTop(28),
                       juce::Justification::centredLeft, true);
        }
        else
        {
            // Border for file-ready state
            g.setColour(juce::Colour(0xFF313A44));
            g.drawRoundedRectangle(bounds.reduced(1.0f), 8.0f, 1.0f);

            // "FILE READY" state text with refined typography
            g.setColour(juce::Colour(0xFFF5F1E8));
            g.setFont(juce::Font(13.0f, juce::Font::bold));
            g.drawText("FILE READY", getLocalBounds().reduced(18, 8),
                       juce::Justification::centredLeft, true);

            g.setColour(juce::Colour(0xFF8D97A2));
            g.setFont(juce::Font(11.0f, juce::Font::plain));
            g.drawText("Switch playback behavior or sculpt micro-loops from the selected material.",
                       getLocalBounds().reduced(18, 8).withTrimmedTop(24),
                       juce::Justification::centredLeft, true);
        }
    }
}

void DragDropOfflineWave::resized()
{
    auto r = getLocalBounds().reduced(8, 2);
    auto buttons = r.removeFromRight(340);
    randomModeButton.setBounds(buttons.removeFromLeft(buttons.getWidth() / 2).reduced(4, 4));
    granularModeButton.setBounds(buttons.reduced(4, 4));
}

void DragDropOfflineWave::toggleRandomMode()
{
    isRandomModeOn = !isRandomModeOn;
    player.setRandomMode(isRandomModeOn);
    randomModeButton.setToggleState(isRandomModeOn, juce::dontSendNotification);

    if (isRandomModeOn)
    {
        // Turn off Granular if we enable Random
        isGranularModeOn = false;
        player.setGranularMode(false);
        granularModeButton.setToggleState(false, juce::dontSendNotification);
        granularModeButton.setButtonText("Enable Granular Mode");

        // Provide a callback so that each time a random region is chosen, we highlight it
        player.onRandomRegionChanged =
            [this](double startNorm, double endNorm, juce::Colour regionC, juce::Colour playheadC)
            {
                offlineWave.setRegionSelectionNormalized(startNorm, endNorm);
                offlineWave.setRegionColor(regionC);
                offlineWave.setPlayheadColor(playheadC);
            };
    }
    else
    {
        // Remove the callback and reset wave highlight
        player.onRandomRegionChanged = nullptr;
        offlineWave.setRegionSelectionNormalized(0.0, 0.0);
        offlineWave.setPlayheadColor(juce::Colour(0xFFFFB347));
    }

    randomModeButton.setButtonText(isRandomModeOn ? "Disable Random Mode"
        : "Enable Random Mode");
}

void DragDropOfflineWave::toggleGranularMode()
{
    isGranularModeOn = !isGranularModeOn;
    player.setGranularMode(isGranularModeOn);
    granularModeButton.setToggleState(isGranularModeOn, juce::dontSendNotification);

    if (isGranularModeOn)
    {
        // Turn off Random if we enable Granular
        isRandomModeOn = false;
        player.setRandomMode(false);
        randomModeButton.setToggleState(false, juce::dontSendNotification);
        randomModeButton.setButtonText("Enable Random Mode");

        // Provide a callback for new granular regions
        player.onRandomRegionChanged =
            [this](double startNorm, double endNorm, juce::Colour regionC, juce::Colour playheadC)
            {
                // Each small grain region => highlight it
                offlineWave.setRegionSelectionNormalized(startNorm, endNorm);
                offlineWave.setRegionColor(regionC);
                offlineWave.setPlayheadColor(playheadC);
            };
    }
    else
    {
        // Remove the callback and reset wave highlight
        player.onRandomRegionChanged = nullptr;
        offlineWave.setRegionSelectionNormalized(0.0, 0.0);
        offlineWave.setPlayheadColor(juce::Colour(0xFFFFB347));
    }

    granularModeButton.setButtonText(isGranularModeOn ? "Disable Granular Mode"
        : "Enable Granular Mode");
}
