#include "BottomStrip.h"
#include "Theme.h"

namespace
{
    constexpr float kMinDb = -60.0f;

    const char* const kBarNames[] = { "DRIVE", "ECHO", "SPACE", "MOTION", "WIDTH" };
    const char* const kBarTips[] = {
        "Drive: how hard CHARM is saturating your sound right now.",
        "Echo: how loud the tape echoes are. The timing shows the note value and delay time.",
        "Space: how much reverb and shimmer is blooming around the sound.",
        "Motion: tempo-locked movement (pan, tremolo, filter, chorus) on the effect.",
        "Width: how much the stereo image is being widened.",
    };

    bool colourMoved (juce::Colour a, juce::Colour b) noexcept
    {
        return std::abs ((int) a.getRed()   - (int) b.getRed())
             + std::abs ((int) a.getGreen() - (int) b.getGreen())
             + std::abs ((int) a.getBlue()  - (int) b.getBlue())
             + std::abs ((int) a.getAlpha() - (int) b.getAlpha()) > 2;
    }

    /** Same look as Theme::panel(), but the top highlight is clipped to the 40 units it covers (~4x cheaper at 2x). */
    void drawPanel (juce::Graphics& g, juce::Rectangle<float> r, float corner = Theme::radius)
    {
        g.setColour (Theme::bg1);
        g.fillRoundedRectangle (r, corner);
        {
            juce::Graphics::ScopedSaveState save (g);
            g.reduceClipRegion (r.withHeight (40.0f).getSmallestIntegerContainer());
            g.setGradientFill (juce::ColourGradient::vertical (juce::Colours::white.withAlpha (0.035f), r.getY(),
                                                               juce::Colours::transparentWhite, r.getY() + 40.0f));
            g.fillRoundedRectangle (r, corner);
        }
        g.setColour (Theme::line);
        g.drawRoundedRectangle (r.reduced (0.5f), corner, 1.0f);
    }

    juce::Font caps (float size, float kerning = 0.12f) { return Theme::font (size, true).withExtraKerningFactor (kerning); }

    /** Musical name of a delay in beats when it lands on a common division (within 1.5 %). */
    const char* divisionName (float beats) noexcept
    {
        struct Division { float beats; const char* name; };
        static const Division table[] = {
            { 4.0f, "1/1" }, { 3.0f, "1/2." }, { 2.0f, "1/2" }, { 1.5f, "1/4." }, { 4.0f / 3.0f, "1/2T" },
            { 1.0f, "1/4" }, { 0.75f, "1/8." }, { 2.0f / 3.0f, "1/4T" }, { 0.5f, "1/8" }, { 0.375f, "1/16." },
            { 1.0f / 3.0f, "1/8T" }, { 0.25f, "1/16" }, { 1.0f / 6.0f, "1/16T" }, { 0.125f, "1/32" },
        };
        for (const auto& d : table)
            if (std::abs (beats / d.beats - 1.0f) < 0.015f)
                return d.name;
        return nullptr;
    }

    juce::String lufsText (float lufs)
    {
        if (lufs <= -69.5f) return "-inf";
        return juce::String (lufs, 1);
    }

    float dbToUnit (float db) noexcept { return juce::jlimit (0.0f, 1.0f, (db - kMinDb) / -kMinDb); }
}

//======================================================================================================
BottomStrip::BottomStrip()
{
    setTitle ("What MAGIC is doing");
    setDescription ("Activity of drive, echo, space, motion and width, input and output levels and loudness.");
    setInterceptsMouseClicks (true, false);   // only for the tooltips
    lastTime = juce::Time::getMillisecondCounterHiRes();
}

BottomStrip::~BottomStrip() = default;

void BottomStrip::resized()
{
    const float w = (float) getWidth();
    leftArea  = { 0.0f, 0.0f, w * 0.605f, (float) getHeight() };
    rightArea = leftArea.withX (leftArea.getRight()).withRight (w);

    // five mini-bars across the left part
    const float x0 = 16.0f, x1 = leftArea.getRight() - 20.0f, gap = 16.0f;
    const float bw = (x1 - x0 - gap * (float) (kNumBars - 1)) / (float) kNumBars;
    for (int i = 0; i < kNumBars; ++i)
    {
        const float x = x0 + (float) i * (bw + gap);
        barHead[(size_t) i]  = { x, 26.0f, bw, 11.0f };
        barTrack[(size_t) i] = { x, 41.0f, bw, 4.0f };
    }

    // meters: [IN] [=====-----] [-18.2 LUFS]   [AUTO chip]
    const float mx = rightArea.getX() + 18.0f;
    const float labelW = 28.0f, readW = 74.0f, chipW = 54.0f;
    const float meterW = w - 16.0f - chipW - 12.0f - readW - 8.0f - (mx + labelW);
    inTrack  = { mx + labelW, 16.0f, meterW, 5.0f };
    outTrack = { mx + labelW, 34.0f, meterW, 5.0f };
    inReadout  = { inTrack.getRight() + 8.0f, 11.0f, readW, 14.0f };
    outReadout = { inTrack.getRight() + 8.0f, 29.0f, readW, 14.0f };
    chipArea = { w - 16.0f - chipW, 11.0f, chipW, 32.0f };
}

//======================================================================================================
void BottomStrip::setAccent (juce::Colour c)
{
    if (! colourMoved (c, accent)) return;
    accent = c;
    repaint();
}

void BottomStrip::stepMeter (Meter& m, float targetDb, float dt, double now) noexcept
{
    targetDb = juce::jlimit (kMinDb - 1.0f, 0.0f, std::isfinite (targetDb) ? targetDb : kMinDb - 1.0f);
    if (targetDb > m.level) m.level += (targetDb - m.level) * 0.6f;            // quick attack
    else                    m.level = juce::jmax (targetDb, m.level - 26.0f * dt); // linear release, 26 dB/s

    if (m.level >= m.peak) { m.peak = m.level; m.holdUntil = now + 1200.0; }
    else if (now > m.holdUntil) m.peak = juce::jmax (m.level, m.peak - 18.0f * dt);
}

void BottomStrip::setTelemetry (const charm::CharmTelemetry& t)
{
    const double now = juce::Time::getMillisecondCounterHiRes();
    const float dt = (float) juce::jlimit (0.0, 0.1, (now - lastTime) * 0.001);
    lastTime = now;

    // activity bars (exponential smoothing, ~80 ms)
    const float targets[kNumBars] = { t.drive, t.echo, t.space, t.motion, t.width };
    const float k = 1.0f - std::exp (-dt / 0.08f);
    for (int i = 0; i < kNumBars; ++i)
    {
        auto& shown = barShown[(size_t) i];
        shown += (juce::jlimit (0.0f, 1.0f, targets[i]) - shown) * k;
        const float units = std::abs (shown - barDrawn[(size_t) i]) * barTrack[(size_t) i].getWidth();
        if (units > 0.35f)
        {
            // the caption above the bar changes colour when the stage starts / stops working (paint(): 0.02)
            const bool captionFlips = (shown > 0.02f) != (barDrawn[(size_t) i] > 0.02f);
            barDrawn[(size_t) i] = shown;
            auto dirty = barTrack[(size_t) i].expanded (4.0f, 6.0f);
            if (captionFlips) dirty = dirty.getUnion (barHead[(size_t) i]);
            repaint (dirty.getSmallestIntegerContainer());
        }
    }

    // meters
    stepMeter (inMeter, t.inDb, dt, now);
    stepMeter (outMeter, t.outDb, dt, now);
    const float unitsPerDb = inTrack.getWidth() / -kMinDb;
    for (auto* m : { &inMeter, &outMeter })
    {
        const bool moved = std::abs (dbToUnit (m->level) - dbToUnit (m->drawn)) * -kMinDb * unitsPerDb > 0.35f
                        || std::abs (dbToUnit (m->peak) - dbToUnit (m->peakDrawn)) * -kMinDb * unitsPerDb > 0.35f;
        if (moved)
        {
            m->drawn = m->level;
            m->peakDrawn = m->peak;
            repaint ((m == &inMeter ? inTrack : outTrack).expanded (3.0f, 3.0f).getSmallestIntegerContainer());
        }
    }

    // numbers at ~8 Hz (readable, no flicker)
    if (++textCounter >= 7)
    {
        textCounter = 0;
        updateTexts (t);
    }
}

void BottomStrip::updateTexts (const charm::CharmTelemetry& t)
{
    juce::String echo;
    if (t.echo > 0.02f && t.echoMsL > 1.0f)
    {
        const float beatMs = 60000.0f / juce::jmax (20.0f, t.bpm);
        if (const char* div = divisionName (t.echoMsL / beatMs))
            echo << div << "  ";
        echo << juce::roundToInt (t.echoMsL) << " ms";
    }
    if (echo != echoText)
    {
        echoText = echo;
        repaint (barHead[1].getSmallestIntegerContainer());
    }

    const auto in = lufsText (t.inLufs), out = lufsText (t.outLufs);
    if (in != inText)   { inText = in;   repaint (inReadout.getSmallestIntegerContainer()); }
    if (out != outText) { outText = out; repaint (outReadout.getSmallestIntegerContainer()); }

    juce::String ag;
    const float db = std::round (t.autoGainDb * 10.0f) / 10.0f;
    if (std::abs (db) >= 0.05f)
        ag << (db > 0.0f ? "+" : "") << juce::String (db, 1) << " dB";
    if (ag != autoText)
    {
        autoText = ag;
        repaint (chipArea.expanded (2.0f).getSmallestIntegerContainer());
    }
}

//======================================================================================================
void BottomStrip::paint (juce::Graphics& g)
{
    const auto b = getLocalBounds().toFloat();
    drawPanel (g, b);

    // ---- left: what MAGIC is doing
    g.setFont (Theme::label());
    g.setColour (Theme::textDim);
    g.drawText ("WHAT MAGIC IS DOING", juce::Rectangle<float> (16.0f, 8.0f, 220.0f, 13.0f), juce::Justification::centredLeft, false);

    const auto nameFont = caps (9.5f, 0.1f);
    const auto smallFont = Theme::font (9.5f);
    for (int i = 0; i < kNumBars; ++i)
    {
        const auto head = barHead[(size_t) i];
        const auto track = barTrack[(size_t) i];
        const float v = barDrawn[(size_t) i];

        g.setFont (nameFont);
        g.setColour (v > 0.02f ? Theme::textDim : Theme::textFaint);
        g.drawText (kBarNames[i], head, juce::Justification::centredLeft, false);

        if (i == 1 && echoText.isNotEmpty())
        {
            g.setFont (smallFont);
            g.setColour (Theme::textDim);
            g.drawText (echoText, head, juce::Justification::centredRight, false);
        }

        g.setColour (Theme::bg3);
        g.fillRoundedRectangle (track, 2.0f);
        if (v > 0.004f)
        {
            const auto lit = track.withWidth (juce::jmax (track.getHeight(), track.getWidth() * v));
            g.setColour (accent.withAlpha (0.16f));
            g.fillRoundedRectangle (lit.expanded (0.0f, 2.0f), 4.0f);
            g.setGradientFill (juce::ColourGradient (accent.withAlpha (0.55f), lit.getX(), 0.0f,
                                                     accent, lit.getRight(), 0.0f, false));
            g.fillRoundedRectangle (lit, 2.0f);
        }
    }

    // divider
    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (rightArea.getX(), 11.0f, 1.0f, b.getHeight() - 22.0f));

    // ---- right: levels + loudness
    g.setFont (caps (9.5f, 0.1f));
    g.setColour (Theme::textDim);
    g.drawText ("IN",  juce::Rectangle<float> (rightArea.getX() + 18.0f, inReadout.getY(), 28.0f, 14.0f), juce::Justification::centredLeft, false);
    g.drawText ("OUT", juce::Rectangle<float> (rightArea.getX() + 18.0f, outReadout.getY(), 28.0f, 14.0f), juce::Justification::centredLeft, false);

    drawMeter (g, inMeter, inTrack, false);
    drawMeter (g, outMeter, outTrack, true);

    const auto numFont = Theme::font (11.5f);
    const auto unitFont = caps (8.5f, 0.08f);
    const float unitW = juce::GlyphArrangement::getStringWidth (unitFont, "LUFS") + 2.0f;
    for (int i = 0; i < 2; ++i)
    {
        const auto r = i == 0 ? inReadout : outReadout;
        g.setFont (numFont);
        g.setColour (i == 0 ? Theme::textDim : Theme::text);
        g.drawText (i == 0 ? inText : outText, r.withTrimmedRight (unitW + 4.0f), juce::Justification::centredRight, false);
        g.setFont (unitFont);
        g.setColour (Theme::textFaint);
        g.drawText ("LUFS", r.withLeft (r.getRight() - unitW).translated (0.0f, 0.5f), juce::Justification::centredRight, false);
    }

    // auto-gain chip
    if (autoText.isNotEmpty())
    {
        const auto chip = chipArea.reduced (0.5f);
        g.setColour (accent.withAlpha (0.10f));
        g.fillRoundedRectangle (chip, 7.0f);
        g.setColour (accent.withAlpha (0.45f));
        g.drawRoundedRectangle (chip, 7.0f, 1.0f);
        g.setFont (caps (8.5f, 0.14f));
        g.setColour (accent);
        g.drawText ("AUTO", chip.withHeight (15.0f).translated (0.0f, 2.0f), juce::Justification::centred, false);
        g.setFont (Theme::font (11.0f));
        g.setColour (Theme::text);
        g.drawText (autoText, chip.withTrimmedTop (14.0f).withTrimmedBottom (2.0f), juce::Justification::centred, false);
    }
}

void BottomStrip::drawMeter (juce::Graphics& g, const Meter& m, juce::Rectangle<float> track, bool isOut)
{
    g.setColour (Theme::bg3);
    g.fillRoundedRectangle (track, 2.5f);

    // faint scale ticks at -48 / -36 / -24 / -12 / -6 dB
    g.setColour (Theme::bg1.withAlpha (0.9f));
    for (float db : { -48.0f, -36.0f, -24.0f, -12.0f, -6.0f })
        g.fillRect (juce::Rectangle<float> (track.getX() + track.getWidth() * dbToUnit (db), track.getY(), 1.0f, track.getHeight()));

    const float u = dbToUnit (m.drawn);
    if (u > 0.002f)
    {
        const auto lit = track.withWidth (juce::jmax (track.getHeight(), track.getWidth() * u));
        const auto base = isOut ? accent : Theme::textDim;
        g.setGradientFill (juce::ColourGradient (base.withAlpha (0.45f), track.getX(), 0.0f, base.withAlpha (0.95f), track.getRight(), 0.0f, false));
        g.fillRoundedRectangle (lit, 2.5f);

        // the top of the scale warms up: -6 .. -1 dB amber, above -1 dB red
        const float warnX = track.getX() + track.getWidth() * dbToUnit (-6.0f);
        const float hotX  = track.getX() + track.getWidth() * dbToUnit (-1.0f);
        if (lit.getRight() > warnX)
        {
            g.setColour (Theme::warn.withAlpha (0.9f));
            g.fillRect (juce::Rectangle<float> (warnX, track.getY(), juce::jmin (lit.getRight(), hotX) - warnX, track.getHeight()));
        }
        if (lit.getRight() > hotX)
        {
            g.setColour (Theme::hot);
            g.fillRoundedRectangle (juce::Rectangle<float> (hotX, track.getY(), lit.getRight() - hotX, track.getHeight()), 1.5f);
        }
    }

    if (m.peakDrawn > kMinDb + 0.5f)
    {
        const float px = track.getX() + track.getWidth() * dbToUnit (m.peakDrawn);
        g.setColour (m.peakDrawn > -1.0f ? Theme::hot : Theme::text.withAlpha (0.85f));
        g.fillRect (juce::Rectangle<float> (juce::jmin (px, track.getRight() - 1.5f), track.getY() - 1.5f, 1.5f, track.getHeight() + 3.0f));
    }
}

juce::String BottomStrip::getTooltip()
{
    const auto p = getMouseXYRelative().toFloat();
    for (int i = 0; i < kNumBars; ++i)
        if (barHead[(size_t) i].getUnion (barTrack[(size_t) i]).expanded (4.0f, 4.0f).contains (p))
            return kBarTips[i];

    if (chipArea.contains (p) && autoText.isNotEmpty())
        return "Auto Gain is correcting the level by this much so the effect does not just sound louder.";
    if (rightArea.contains (p))
        return "Input and output levels (bars, dBFS) and short-term loudness (LUFS). With Auto Gain on, "
               "OUT stays close to IN while you turn MAGIC.";
    return "What MAGIC is doing right now: each bar shows how hard that part of CHARM is working.";
}
