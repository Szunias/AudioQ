#include "PluginEditor.h"

GoboAudioProcessorEditor::GoboAudioProcessorEditor (GoboAudioProcessor& p)
    : AudioProcessorEditor (&p),
      processor (p),
      header (p),
      spectrumView (p.getAPVTS()),
      modelPanel (p),
      controlStrip (p)
{
    setLookAndFeel (&lnf);
    tooltips.setLookAndFeel (&lnf);

    addAndMakeVisible (canvas);
    for (auto* c : std::initializer_list<juce::Component*> { &header, &pathView, &spectrumView, &timelineView,
                                                            &modelPanel, &controlStrip })
        canvas.addAndMakeVisible (c);
    canvas.addChildComponent (routingOverlay);

    pathView.onFindOffset = [this] { processor.startOffsetSearch(); };

    canvas.setBounds (0, 0, kDesignWidth, kDesignHeight);
    header.setBounds         (0,   0,   1000, 44);
    pathView.setBounds       (12,  52,  640,  180);
    spectrumView.setBounds   (12,  240, 640,  140);
    timelineView.setBounds   (12,  388, 640,  74);
    modelPanel.setBounds     (664, 52,  324,  410);
    controlStrip.setBounds   (12,  472, 976,  136);
    routingOverlay.setBounds (12,  52,  640,  328);

    setResizable (true, true);
    setResizeLimits (750, 465, 2000, 1240);
    if (auto* c = getConstrainer())
        c->setFixedAspectRatio ((double) kDesignWidth / (double) kDesignHeight);

    setWantsKeyboardFocus (true);

    const float scale = p.getUiScale();
    setSize (juce::roundToInt (kDesignWidth * scale), juce::roundToInt (kDesignHeight * scale));

    refreshFromProcessor();
    startTimerHz (30);
}

GoboAudioProcessorEditor::~GoboAudioProcessorEditor()
{
    stopTimer();
    tooltips.setLookAndFeel (nullptr);
    setLookAndFeel (nullptr);
}

void GoboAudioProcessorEditor::paint (juce::Graphics& g)
{
    g.fillAll (theme::bg);
}

void GoboAudioProcessorEditor::resized()
{
    const float scale = (float) getWidth() / (float) kDesignWidth;
    canvas.setTransform (juce::AffineTransform::scale (scale));
    processor.setUiScale (scale);
}

bool GoboAudioProcessorEditor::keyPressed (const juce::KeyPress& key)
{
    auto& um = processor.getUndoManager();
    const auto mods = key.getModifiers();
    if (key.getKeyCode() == 'Z' && mods.isCommandDown())
    {
        if (mods.isShiftDown()) um.redo(); else um.undo();
        return true;
    }
    if (key.getKeyCode() == 'Y' && mods.isCommandDown())
    {
        um.redo();
        return true;
    }
    return false;
}

void GoboAudioProcessorEditor::refreshFromProcessor()
{
    auto& tb = processor.getTelemetry();
    tb.acquire();
    const auto& t = tb.front();

    header.setTelemetry (t);
    pathView.setTelemetry (t);
    spectrumView.setTelemetry (t);
    timelineView.pushFrame (t);
    modelPanel.setTelemetry (t);
    controlStrip.setTelemetry (t);

    auto& pb = processor.getPathSnapshot();
    if (pb.acquire() || pb.front().serial != lastPathSerial)
    {
        const auto& snap = pb.front();
        if (snap.serial != lastPathSerial)
        {
            lastPathSerial = snap.serial;
            pathView.setPath (snap);
            modelPanel.setPathAnalysis (pathView.getAnalysis());
        }
    }

    const bool showOverlay = ! t.refConnected && ! processor.isSidechainConnected();
    if (showOverlay != overlayShown)
    {
        overlayShown = showOverlay;
        routingOverlay.setVisible (showOverlay);
        if (showOverlay) routingOverlay.toFront (false);
    }
}
