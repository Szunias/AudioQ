#include "PluginEditor.h"

namespace
{
    juce::Colour mixAccent (float pos, bool second)
    {
        const int a = juce::jlimit (0, 5, (int) std::floor (pos));
        const int b = juce::jlimit (0, 5, a + 1);
        const float t = pos - (float) a;
        const auto ca = second ? Theme::accent2 (a) : Theme::accent (a);
        const auto cb = second ? Theme::accent2 (b) : Theme::accent (b);
        return ca.interpolatedWith (cb, t);
    }
}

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

    visWet.assign (1024, 0.0f);
    visDry.assign (1024, 0.0f);
    accentPos = (float) (int) std::lround (p.getAPVTS().getRawParameterValue (ParamIDs::flavour)->load());

    constrainer = std::make_unique<juce::ComponentBoundsConstrainer>();
    constrainer->setFixedAspectRatio ((double) kDesignW / (double) kDesignH);
    constrainer->setSizeLimits (kDesignW * 3 / 4, kDesignH * 3 / 4, kDesignW * 2, kDesignH * 2);
    setConstrainer (constrainer.get());
    setResizable (true, true);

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
    composite = {};
}

void CharmAudioProcessorEditor::paint (juce::Graphics& g)
{
    const auto accent = mixAccent (accentPos, false);

    if (backdrop.isNull())
    {
        // Base colour + vignette + grain, rendered once per size into an opaque image (a plain blit to draw).
        const int w = juce::jmax (1, getWidth()), h = juce::jmax (1, getHeight());
        backdrop = juce::Image (juce::Image::RGB, w, h, false);
        juce::Graphics bg (backdrop);
        bg.fillAll (Theme::bg0);
        juce::ColourGradient vig (juce::Colours::transparentBlack, (float) w * 0.5f, (float) h * 0.42f,
                                  juce::Colours::black.withAlpha (0.55f), 0.0f, 0.0f, true);
        bg.setGradientFill (vig);
        bg.fillAll();
        juce::Random rng (7);
        for (int i = 0; i < w * h / 60; ++i)
        {
            bg.setColour (juce::Colours::white.withAlpha (rng.nextFloat() * 0.025f));
            bg.fillRect (rng.nextInt (w), rng.nextInt (h), 1, 1);
        }
    }

    // A wide, very soft accent bloom behind the knob takes the flavour's colour. It is a smooth radial
    // gradient, so it is rendered into a small image (1/8 of the design size) and drawn scaled up:
    // a full-window gradient fill costs ~10 ms at 2x in the software renderer, the scaled image < 1 ms.
    if (bloom.isNull() || bloomColour != accent)
    {
        bloomColour = accent;
        constexpr int bw = kDesignW / 8, bh = kDesignH / 8;
        if (bloom.isNull()) bloom = juce::Image (juce::Image::ARGB, bw, bh, true);
        bloom.clear (bloom.getBounds());
        juce::Graphics bg (bloom);
        const float cx = (226.0f + 214.0f) / 8.0f, cy = (60.0f + 181.0f) / 8.0f;
        juce::ColourGradient grad (accent.withAlpha (0.11f), cx, cy, accent.withAlpha (0.0f), cx + 360.0f / 8.0f, cy, true);
        bg.setGradientFill (grad);
        bg.fillAll();
    }
    if (composite.isNull() || compositeColour != accent)
    {
        // backdrop + bloom composited once per accent (only during a flavour cross-fade); steady-state
        // painting is then a single opaque blit
        compositeColour = accent;
        composite = backdrop.createCopy();
        juce::Graphics cg (composite);
        cg.setImageResamplingQuality (juce::Graphics::mediumResamplingQuality);
        cg.drawImage (bloom, composite.getBounds().toFloat());
    }
    g.drawImageAt (composite, 0, 0);
}

void CharmAudioProcessorEditor::refreshFromProcessor()
{
    // While bypassed, or when the host stops calling process, no frames arrive: hand the views an idle
    // frame instead of the last one, so meters, the duck meter and the aura fall away instead of freezing.
    // (300 ms: frames only come once per host callback, and 8192-sample buffers are ~190 ms apart.)
    const double now = juce::Time::getMillisecondCounterHiRes();
    if (proc.pullTelemetry (telemetry)) lastFrameMs = now;
    const bool bypassOn = proc.getAPVTS().getRawParameterValue (ParamIDs::bypass)->load() > 0.5f;
    const bool stale = bypassOn || now - lastFrameMs > 300.0;
    if (stale)
    {
        std::fill (visDry.begin(), visDry.end(), 0.0f);
        std::fill (visWet.begin(), visWet.end(), 0.0f);
    }
    else
        proc.getVisTap().read (visDry.data(), visWet.data(), (int) visWet.size());

    charm::CharmTelemetry shown = telemetry;
    if (stale)
    {
        shown.inDb = shown.outDb = shown.wetDb = -100.0f;
        shown.inLufs = shown.outLufs = -70.0f;
        shown.autoGainDb = shown.duckDb = 0.0f;
        shown.drive = shown.echo = shown.space = shown.motion = shown.width = shown.throwAmount = 0.0f;
    }

    // flavour accent cross-fade (~150 ms); follows the parameter so it also works with audio stopped
    const float target = (float) juce::jlimit (0, 5, (int) std::lround (proc.getAPVTS().getRawParameterValue (ParamIDs::flavour)->load()));
    const float prevPos = accentPos;
    accentPos += (target - accentPos) * 0.18f;
    if (std::abs (target - accentPos) < 0.002f) accentPos = target;
    const auto a = mixAccent (accentPos, false), b = mixAccent (accentPos, true);

    magic.setAccent (a, b);
    flavours.setAccent (a);
    controls.setAccent (a);
    header.setAccent (a);
    listen.setAccent (a);
    bottom.setAccent (a);

    magic.setVisuals (shown, visWet.data(), visDry.data(), (int) visWet.size());
    controls.setTelemetry (shown);
    bottom.setTelemetry (shown);
    listen.setInputLevel (shown.inDb);
    listen.refresh();
    header.refresh();

    if (std::abs (prevPos - accentPos) > 1.0e-4f) repaint();
}
