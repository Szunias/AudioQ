#include "PluginEditor.h"

CharmAudioProcessorEditor::CharmAudioProcessorEditor (CharmAudioProcessor& p)
    : AudioProcessorEditor (&p), proc (p),
      header (p), listen (p), magic (p.getAPVTS()), flavours (p.getAPVTS()), controls (p.getAPVTS())
{
    setLookAndFeel (&lnf);
    setOpaque (true);
    addAndMakeVisible (canvas);
    canvas.setInterceptsMouseClicks (false, true);
    for (juce::Component* c : std::initializer_list<juce::Component*> { &header, &listen, &magic, &flavours, &controls, &bottom })
        canvas.addAndMakeVisible (c);

    header.setBounds (0, 0, kDesignW, 48);
    listen.setBounds (14, 60, 200, 420);
    magic.setBounds (226, 60, 428, 362);
    flavours.setBounds (226, 430, 428, 50);
    controls.setBounds (666, 60, 200, 420);
    bottom.setBounds (14, 492, 852, 54);
    canvas.setBounds (0, 0, kDesignW, kDesignH);

    header.onScaleChosen = [this] (float s) { setScale (s); };


    constrainer = std::make_unique<juce::ComponentBoundsConstrainer>();
    constrainer->setFixedAspectRatio ((double) kDesignW / (double) kDesignH);
    constrainer->setSizeLimits (kDesignW * 3 / 4, kDesignH * 3 / 4, kDesignW * 2, kDesignH * 2);
    setConstrainer (constrainer.get());
    setResizable (true, true);

    p.clearMeterPeaks();   // peaks gathered while no editor was open are stale
    const float s = p.getUiScale();
    setSize (juce::roundToInt (kDesignW * s), juce::roundToInt (kDesignH * s));
    refreshFromProcessor();
    startTimerHz (60);
}

CharmAudioProcessorEditor::~CharmAudioProcessorEditor()
{
    stopTimer();
    setLookAndFeel (nullptr);
}

void CharmAudioProcessorEditor::setScale (float s)
{
    s = juce::jlimit (0.75f, 2.0f, s);
    setSize (juce::roundToInt (kDesignW * s), juce::roundToInt (kDesignH * s));
}

void CharmAudioProcessorEditor::resized()
{
    const float s = (float) getWidth() / (float) kDesignW;
    canvas.setTransform (juce::AffineTransform::scale (s));
    proc.setUiScale (s);
    backdrop = {};
}

void CharmAudioProcessorEditor::paint (juce::Graphics& g)
{
    if (backdrop.isNull())
    {
        // Base colour + a light vignette + a fine grain (reads as a powder-coated faceplate), rendered once per
        // size into an opaque image: painting it is a single blit.
        const int w = juce::jmax (1, getWidth()), h = juce::jmax (1, getHeight());
        backdrop = juce::Image (juce::Image::RGB, w, h, false);
        juce::Graphics bg (backdrop);
        bg.fillAll (Theme::bg0);
        juce::ColourGradient vig (juce::Colours::transparentBlack, (float) w * 0.5f, (float) h * 0.42f,
                                  juce::Colours::black.withAlpha (0.4f), 0.0f, 0.0f, true);
        bg.setGradientFill (vig);
        bg.fillAll();
        juce::Random rng (7);
        for (int i = 0; i < w * h / 60; ++i)
        {
            bg.setColour (juce::Colours::white.withAlpha (rng.nextFloat() * 0.025f));
            bg.fillRect (rng.nextInt (w), rng.nextInt (h), 1, 1);
        }
    }
    g.drawImageAt (backdrop, 0, 0);
}

void CharmAudioProcessorEditor::refreshFromProcessor()
{
    // While bypassed, or when the host stops calling process, no frames arrive: hand the views an idle
    // frame instead of the last one, so the meters, the duck meter and the activity LEDs fall away instead of freezing.
    // (300 ms: frames only come once per host callback, and 8192-sample buffers are ~190 ms apart.)
    const double now = juce::Time::getMillisecondCounterHiRes();
    if (proc.pullTelemetry (telemetry)) lastFrameMs = now;
    const bool bypassOn = proc.getAPVTS().getRawParameterValue (ParamIDs::bypass)->load() > 0.5f;
    const bool stale = bypassOn || now - lastFrameMs > 300.0;
    charm::CharmTelemetry shown = telemetry;
    if (stale)
    {
        shown.inDb = shown.outDb = shown.wetDb = shown.inPeakDb = shown.outPeakDb = -100.0f;
        shown.inLufs = shown.outLufs = -70.0f;
        shown.autoGainDb = shown.duckDb = 0.0f;
        shown.drive = shown.echo = shown.space = shown.motion = shown.width = shown.throwAmount = 0.0f;
        shown.motionPhase = 0.5f;   // the beat LED rests (it lights only near the start of a beat)
    }

    magic.syncFlavour();
    controls.setTelemetry (shown);
    bottom.setTelemetry (shown);
    listen.setInputPeak (proc.takeInputPeak());   // the processor's own input peak: live while bypassed too
    listen.refresh();
    header.refresh();
}
