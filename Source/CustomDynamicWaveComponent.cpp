#include "CustomDynamicWaveComponent.h"
/**
 * CustomDynamicWaveComponent
 *
 * A JUCE component for dynamically displaying an audio waveform:
 *  - Updates in real-time with incoming audio data.
 *  - Displays the waveform with a color gradient based on amplitude.
 *  - Fades out when no new data is received for a period of time.
 *  - Uses a circular buffer to store and display recent audio samples.
 *
 * Customizable appearance with a subtle gradient background and dynamic color changes
 * based on the waveform's amplitude. Periodic updates are handled using a timer.
 */

CustomDynamicWaveComponent::CustomDynamicWaveComponent()
{
    amplitudeBuffer.resize(bufferSize, 0.0f);
    startTimerHz(30);
}

CustomDynamicWaveComponent::~CustomDynamicWaveComponent()
{
    stopTimer();
}

void CustomDynamicWaveComponent::pushBuffer(const juce::AudioBuffer<float>& sourceBuffer)
{
    const int numSamples = sourceBuffer.getNumSamples();
    const int numChannels = sourceBuffer.getNumChannels();

    juce::ScopedLock sl(bufferLock);

    // Update last data arrival time (inside lock for thread safety)
    lastDataArrivalTime = juce::Time::getMillisecondCounter();

    for (int i = 0; i < numSamples; ++i)
    {
        float maxSample = 0.0f;
        for (int ch = 0; ch < numChannels; ++ch)
        {
            float val = std::abs(sourceBuffer.getReadPointer(ch)[i]);
            if (val > maxSample)
                maxSample = val;
        }

        amplitudeBuffer[writePos] = maxSample;
        writePos = (writePos + 1) % bufferSize;
    }
}

void CustomDynamicWaveComponent::timerCallback()
{
    auto nowMs = juce::Time::getMillisecondCounter();

    // Read lastDataArrivalTime and fade under the same lock to avoid data race
    {
        juce::ScopedLock sl(bufferLock);
        auto delta = nowMs - lastDataArrivalTime;

        if (delta > (juce::uint64)minFadeOutMs)
        {
            for (auto& amp : amplitudeBuffer)
                amp *= fadeFactor;
        }
    }

    repaint();
}

void CustomDynamicWaveComponent::paint(juce::Graphics& g)
{
    auto r = getLocalBounds().toFloat();
    juce::ColourGradient backgroundGrad(juce::Colour(0xFF151A20), r.getCentreX(), r.getY(),
                                        juce::Colour(0xFF0C1014), r.getCentreX(), r.getBottom(),
                                        false);
    g.setGradientFill(backgroundGrad);
    g.fillRoundedRectangle(r, 8.0f);

    juce::ScopedLock sl(bufferLock);

    float w = r.getWidth();
    float h = r.getHeight();
    int envSize = (int)amplitudeBuffer.size();

    // Check if there's actual audio data flowing
    bool hasAudioData = false;
    if (!amplitudeBuffer.empty())
    {
        for (auto& amp : amplitudeBuffer)
        {
            if (amp > 0.001f)
            {
                hasAudioData = true;
                break;
            }
        }
    }

    // Empty state: dashed center line + italic text
    if (amplitudeBuffer.empty() || !hasAudioData)
    {
        float midY = r.getY() + h * 0.5f;

        // Dashed center line
        g.setColour(juce::Colour(0xFF39424C));
        float dashLen = 6.0f;
        float gapLen = 4.0f;
        float xPos = r.getX() + 10.0f;
        while (xPos < r.getRight() - 10.0f)
        {
            float dashEnd = juce::jmin(xPos + dashLen, r.getRight() - 10.0f);
            g.drawHorizontalLine((int)midY, xPos, dashEnd);
            xPos = dashEnd + gapLen;
        }

        // Italic "Waiting for audio signal..." text
        g.setColour(juce::Colour(0xFF6D7680));
        g.setFont(juce::Font(12.0f, juce::Font::italic));
        g.drawText("Waiting for audio signal...", r, juce::Justification::centred, true);

        // Border
        g.setColour(juce::Colour(0xFF313A44));
        g.drawRoundedRectangle(r.reduced(0.5f), 8.0f, 1.0f);
        return;
    }

    // Grid lines
    g.setColour(juce::Colour(0x10FFFFFF));
    for (int i = 1; i < 10; ++i)
    {
        float x = r.getX() + r.getWidth() * ((float)i / 10.0f);
        g.drawVerticalLine((int)x, r.getY() + 10.0f, r.getBottom() - 10.0f);
    }

    // Draw waveform as filled path with gradient
    {
        float halfH = h * 0.5f;
        float midY = r.getY() + halfH;

        juce::Path upperPath, lowerPath;
        upperPath.startNewSubPath(r.getX(), midY);
        lowerPath.startNewSubPath(r.getX(), midY);

        for (int i = 0; i < envSize; ++i)
        {
            float x = r.getX() + (float)i / (float)envSize * w;
            float amp = amplitudeBuffer[(writePos + i) % envSize];
            float mag = amp * halfH;

            upperPath.lineTo(x, midY - mag);
            lowerPath.lineTo(x, midY + mag);
        }

        upperPath.lineTo(r.getRight(), midY);
        upperPath.closeSubPath();
        lowerPath.lineTo(r.getRight(), midY);
        lowerPath.closeSubPath();

        // Gradient fill: amber at peaks, dark brown at center
        {
            juce::ColourGradient upperGrad(juce::Colour(0xFFFFB347), r.getCentreX(), r.getY(),
                                           juce::Colour(0xFF3A2818), r.getCentreX(), midY,
                                           false);
            g.setGradientFill(upperGrad);
            g.fillPath(upperPath);
        }
        {
            juce::ColourGradient lowerGrad(juce::Colour(0xFF3A2818), r.getCentreX(), midY,
                                           juce::Colour(0xFFFFB347), r.getCentreX(), r.getBottom(),
                                           false);
            g.setGradientFill(lowerGrad);
            g.fillPath(lowerPath);
        }

        // Edge stroke for crispness
        g.setColour(juce::Colour(0x99FFB347));
        g.strokePath(upperPath, juce::PathStrokeType(0.8f));
        g.strokePath(lowerPath, juce::PathStrokeType(0.8f));
    }

    // Active center-line glow when audio is flowing
    {
        float midY = r.getY() + h * 0.5f;
        auto nowMs = juce::Time::getMillisecondCounter();
        auto delta = nowMs - lastDataArrivalTime;
        bool audioActive = (delta < (juce::uint64)minFadeOutMs);

        if (audioActive)
        {
            // Amber glow band
            juce::ColourGradient glowBand(juce::Colour(0x20FFB347), r.getCentreX(), midY - 5.0f,
                                          juce::Colours::transparentBlack, r.getCentreX(), midY + 10.0f,
                                          false);
            g.setGradientFill(glowBand);
            g.fillRect(r.getX(), midY - 5.0f, w, 15.0f);

            g.setColour(juce::Colour(0xFFFFB347).withAlpha(0.35f));
        }
        else
        {
            g.setColour(juce::Colour(0xFF39424C));
        }

        g.drawHorizontalLine((int)midY, r.getX(), r.getRight());
    }

    // Border
    g.setColour(juce::Colour(0xFF313A44));
    g.drawRoundedRectangle(r.reduced(0.5f), 8.0f, 1.0f);
}

void CustomDynamicWaveComponent::resized()
{
    // nothing special
}
