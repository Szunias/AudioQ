#include "ColorizedOfflineWaveComponent.h"

/**
 * ColorizedOfflineWaveComponent.cpp
 *
 * Implementation of an offline buffer waveform display. It shows:
 *  - A colorized waveform (colors vary with amplitude),
 *  - A draggable region selection,
 *  - A playhead line.
 */

ColorizedOfflineWaveComponent::ColorizedOfflineWaveComponent()
{
    setMouseCursor(juce::MouseCursor::PointingHandCursor);
}

ColorizedOfflineWaveComponent::~ColorizedOfflineWaveComponent() {}

void ColorizedOfflineWaveComponent::setOfflineBuffer(const juce::AudioBuffer<float>& buf)
{
    {
        juce::ScopedLock sl(bufferLock);
        offlineBuffer.makeCopyOf(buf, true);
        rebuildEnvelope();
    }
    repaint();
}

void ColorizedOfflineWaveComponent::setPlayheadPosition(double pos)
{
    {
        juce::ScopedLock sl(bufferLock);
        playheadPos = juce::jlimit(0.0, 1.0, pos);
    }
    repaint();
}

void ColorizedOfflineWaveComponent::rebuildEnvelope()
{
    envelope.clear();

    int numSamples = offlineBuffer.getNumSamples();
    int numCh = offlineBuffer.getNumChannels();
    if (numSamples < 1 || numCh < 1)
        return;

    // We'll create a 1024-point envelope
    const int envResolution = 1024;
    envelope.resize((size_t)envResolution, 0.0f);

    for (int i = 0; i < envResolution; ++i)
    {
        int start = (int)((int64_t)i * numSamples / envResolution);
        int end = (int)((int64_t)(i + 1) * numSamples / envResolution);
        if (end > numSamples)
            end = numSamples;

        float peak = 0.0f;
        for (int ch = 0; ch < numCh; ++ch)
        {
            const float* data = offlineBuffer.getReadPointer(ch);
            for (int s = start; s < end; ++s)
            {
                float a = std::abs(data[s]);
                if (a > peak)
                    peak = a;
            }
        }
        envelope[(size_t)i] = juce::jlimit(0.0f, 1.0f, peak);
    }
}

void ColorizedOfflineWaveComponent::paint(juce::Graphics& g)
{
    auto bounds = getLocalBounds().toFloat();

    juce::ColourGradient bg(juce::Colour(0xFF171C23), bounds.getCentreX(), bounds.getY(),
                            juce::Colour(0xFF0F1318), bounds.getCentreX(), bounds.getBottom(),
                            false);
    g.setGradientFill(bg);
    g.fillRoundedRectangle(bounds, 8.0f);

    // Copy data locally for thread safety
    std::vector<float> localEnv;
    double localPlayhead = 0.0;
    double selStart = 0.0, selEnd = 0.0;
    juce::Colour localRegionColour, localPlayheadColour;

    {
        juce::ScopedLock sl(bufferLock);
        localEnv = envelope;
        localPlayhead = playheadPos;
        selStart = std::min(regionStartNorm, regionEndNorm);
        selEnd = std::max(regionStartNorm, regionEndNorm);
        localRegionColour = regionSelectionColour;
        localPlayheadColour = playheadColour;
    }

    if (localEnv.empty())
    {
        g.setColour(juce::Colour(0xFF8892A0));
        g.drawFittedText("No file loaded or empty buffer!",
            getLocalBounds(),
            juce::Justification::centred,
            1);
        return;
    }

    float w = bounds.getWidth();
    float h = bounds.getHeight();
    int envSz = (int)localEnv.size();

    g.setColour(juce::Colour(0x14FFFFFF));
    for (int i = 1; i < 8; ++i)
    {
        float x = bounds.getX() + bounds.getWidth() * ((float)i / 8.0f);
        g.drawVerticalLine((int)x, bounds.getY() + 10.0f, bounds.getBottom() - 10.0f);
    }

    // Draw region highlight with gradient-faded edges
    if (selEnd > selStart + 0.000001)
    {
        float rx1 = bounds.getX() + (float)selStart * w;
        float rx2 = bounds.getX() + (float)selEnd * w;
        float regionW = rx2 - rx1;
        float feather = juce::jmin(10.0f, regionW * 0.3f);

        // Main fill
        g.setColour(localRegionColour);
        g.fillRect(rx1 + feather, bounds.getY(), regionW - feather * 2.0f, bounds.getHeight());

        // Left feather
        {
            juce::ColourGradient leftFade(localRegionColour.withAlpha(0.0f), rx1, bounds.getCentreY(),
                                          localRegionColour, rx1 + feather, bounds.getCentreY(), false);
            g.setGradientFill(leftFade);
            g.fillRect(rx1, bounds.getY(), feather, bounds.getHeight());
        }

        // Right feather
        {
            juce::ColourGradient rightFade(localRegionColour, rx2 - feather, bounds.getCentreY(),
                                           localRegionColour.withAlpha(0.0f), rx2, bounds.getCentreY(), false);
            g.setGradientFill(rightFade);
            g.fillRect(rx2 - feather, bounds.getY(), feather, bounds.getHeight());
        }

        // Bright boundary lines
        g.setColour(localRegionColour.withAlpha(0.6f));
        g.drawVerticalLine((int)rx1, bounds.getY(), bounds.getBottom());
        g.drawVerticalLine((int)rx2, bounds.getY(), bounds.getBottom());
    }

    // Draw waveform as filled path with gradient
    {
        float halfH = h * 0.5f;
        float midY = bounds.getY() + halfH;

        juce::Path upperPath, lowerPath;
        upperPath.startNewSubPath(bounds.getX(), midY);
        lowerPath.startNewSubPath(bounds.getX(), midY);

        for (int i = 0; i < envSz; ++i)
        {
            float x = bounds.getX() + (float)i / (float)envSz * w;
            float amp = localEnv[(size_t)i];
            float mag = amp * halfH;

            upperPath.lineTo(x, midY - mag);
            lowerPath.lineTo(x, midY + mag);
        }

        upperPath.lineTo(bounds.getRight(), midY);
        upperPath.closeSubPath();
        lowerPath.lineTo(bounds.getRight(), midY);
        lowerPath.closeSubPath();

        // Gradient fill: amber at peaks, dark brown at center
        {
            juce::ColourGradient upperGrad(juce::Colour(0xFFFFB347), bounds.getCentreX(), bounds.getY(),
                                           juce::Colour(0xFF3A2A18), bounds.getCentreX(), midY,
                                           false);
            g.setGradientFill(upperGrad);
            g.fillPath(upperPath);
        }
        {
            juce::ColourGradient lowerGrad(juce::Colour(0xFF3A2A18), bounds.getCentreX(), midY,
                                           juce::Colour(0xFFFFB347), bounds.getCentreX(), bounds.getBottom(),
                                           false);
            g.setGradientFill(lowerGrad);
            g.fillPath(lowerPath);
        }

        // Edge stroke lines for crispness
        g.setColour(juce::Colour(0xAAFFB347));
        g.strokePath(upperPath, juce::PathStrokeType(0.8f));
        g.strokePath(lowerPath, juce::PathStrokeType(0.8f));
    }

    // Subtle amber glow band at center line (reflection glow)
    {
        float midY = bounds.getY() + h * 0.5f;
        juce::ColourGradient centerGlow(juce::Colour(0x18FFB347), bounds.getCentreX(), midY - 4.0f,
                                        juce::Colours::transparentBlack, bounds.getCentreX(), midY + 8.0f,
                                        false);
        g.setGradientFill(centerGlow);
        g.fillRect(bounds.getX(), midY - 4.0f, w, 12.0f);
    }

    // Center line
    g.setColour(juce::Colour(0xFF39424C));
    g.drawHorizontalLine((int)(bounds.getY() + h * 0.5f), bounds.getX(), bounds.getRight());

    // Border
    g.setColour(juce::Colour(0xFF313A44));
    g.drawRoundedRectangle(bounds.reduced(0.5f), 8.0f, 1.0f);

    // Draw the playhead with shadow, glow, solid line, and triangle indicator
    if (localPlayhead >= 0.0 && localPlayhead <= 1.0)
    {
        float px = bounds.getX() + (float)localPlayhead * w;

        // Shadow line (offset)
        g.setColour(juce::Colours::black.withAlpha(0.4f));
        g.drawLine(px + 1.5f, bounds.getY() + 1.0f, px + 1.5f, bounds.getBottom() - 1.0f, 2.0f);

        // Wider glow line
        g.setColour(localPlayheadColour.withAlpha(0.18f));
        g.drawLine(px, bounds.getY() + 1.0f, px, bounds.getBottom() - 1.0f, 6.0f);

        // Solid line
        g.setColour(localPlayheadColour);
        g.drawLine(px, bounds.getY() + 1.0f, px, bounds.getBottom() - 1.0f, 1.5f);

        // Triangle indicator at top (replacing circle)
        {
            juce::Path tri;
            tri.addTriangle(px - 5.0f, bounds.getY() + 2.0f,
                            px + 5.0f, bounds.getY() + 2.0f,
                            px, bounds.getY() + 10.0f);

            // Glow halo behind triangle
            g.setColour(localPlayheadColour.withAlpha(0.25f));
            g.fillEllipse(px - 7.0f, bounds.getY(), 14.0f, 14.0f);

            g.setColour(localPlayheadColour);
            g.fillPath(tri);
        }
    }
}

void ColorizedOfflineWaveComponent::resized()
{
    // No sub-components to arrange
}

void ColorizedOfflineWaveComponent::mouseDown(const juce::MouseEvent& event)
{
    mouseDownX = (float)event.getMouseDownX();
    mouseMoved = false;

    float x = (float)event.getPosition().x;
    float w = (float)getWidth();
    float norm = juce::jlimit(0.0f, 1.0f, x / w);

    {
        juce::ScopedLock sl(bufferLock);
        regionStartNorm = norm;
        regionEndNorm = norm;
        isSelectingRegion = false;
    }
}

void ColorizedOfflineWaveComponent::mouseDrag(const juce::MouseEvent& event)
{
    float distX = std::abs((float)event.getDistanceFromDragStartX());
    if (distX > dragThreshold)
        mouseMoved = true;

    float x = (float)event.getPosition().x;
    float w = (float)getWidth();
    float norm = juce::jlimit(0.0f, 1.0f, x / w);

    if (mouseMoved)
    {
        juce::ScopedLock sl(bufferLock);
        isSelectingRegion = true;
        regionEndNorm = norm;
    }

    repaint();
}

void ColorizedOfflineWaveComponent::mouseUp(const juce::MouseEvent& event)
{
    float x = (float)event.getPosition().x;
    float w = (float)getWidth();
    float norm = juce::jlimit(0.0f, 1.0f, x / w);

    double startVal = 0.0, endVal = 0.0;
    bool wasSelecting = false;

    {
        juce::ScopedLock sl(bufferLock);
        if (isSelectingRegion)
        {
            regionEndNorm = norm;
            wasSelecting = true;
            startVal = std::min(regionStartNorm, regionEndNorm);
            endVal = std::max(regionStartNorm, regionEndNorm);
        }
        else
        {
            // Single click => set playhead
            playheadPos = norm;
        }
    }

    repaint();

    if (!wasSelecting)
    {
        // Single-click callback
        if (onPlayheadDragged)
            onPlayheadDragged(norm);
    }
    else
    {
        // Region-selected callback
        if (onRegionSelected && endVal > startVal + 0.000001)
            onRegionSelected(startVal, endVal);
    }
}

void ColorizedOfflineWaveComponent::setRegionColor(juce::Colour c)
{
    juce::ScopedLock sl(bufferLock);
    regionSelectionColour = c;
}

void ColorizedOfflineWaveComponent::setPlayheadColor(juce::Colour c)
{
    juce::ScopedLock sl(bufferLock);
    playheadColour = c;
}

void ColorizedOfflineWaveComponent::setRegionSelectionNormalized(double startNorm, double endNorm)
{
    // Use SafePointer to avoid use-after-free if the component is destroyed before callback
    auto safeThis = juce::Component::SafePointer<ColorizedOfflineWaveComponent>(this);
    juce::MessageManager::callAsync([safeThis, startNorm, endNorm]()
        {
            if (safeThis == nullptr)
                return;
            juce::ScopedLock sl(safeThis->bufferLock);
            safeThis->regionStartNorm = juce::jlimit(0.0, 1.0, startNorm);
            safeThis->regionEndNorm = juce::jlimit(0.0, 1.0, endNorm);
            safeThis->isSelectingRegion = true;
            safeThis->repaint();
        });
}
