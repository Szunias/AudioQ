#include "ListenPanel.h"
#include "Theme.h"

namespace
{
    constexpr float kTwoPi = juce::MathConstants<float>::twoPi;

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

    juce::Point<float> onCircle (juce::Point<float> c, float r, float angle) noexcept
    {
        return { c.x + r * std::sin (angle), c.y - r * std::cos (angle) };
    }

    /** Wraps `text` into `layout` at `width`, shrinking the font until it fits `maxHeight`. */
    void layoutWrapped (juce::TextLayout& layout, const juce::String& text, float width, float maxHeight, juce::Colour colour)
    {
        for (float size = 11.5f; ; size -= 0.5f)
        {
            juce::AttributedString as;
            as.setJustification (juce::Justification::topLeft);
            as.setWordWrap (juce::AttributedString::byWord);
            as.setLineSpacing (2.0f);
            as.append (text, Theme::font (size), colour);
            layout.createLayout (as, width);
            if (layout.getHeight() <= maxHeight || size <= 9.5f)
                return;
        }
    }

    const char* brightnessName (float centroidHz) noexcept
    {
        if (centroidHz < 1500.0f) return "Dark";
        if (centroidHz > 3500.0f) return "Bright";
        return "Balanced";
    }
}

//======================================================================================================
/** The big round Listen button: waveform glyph, breathing ring, progress ring while listening. */
class ListenPanel::ListenButton : public juce::Button
{
public:
    ListenButton() : juce::Button ("Listen")
    {
        setTitle ("Listen");
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
        setMode (State::idle);
    }

    void setAccent (juce::Colour c) { accent = c; repaint(); }

    void setMode (State s)
    {
        mode = s;
        switch (mode)
        {
            case State::listening:
                setTooltip ("Listening to your track. Keep it playing; click to cancel.");
                setDescription ("Listening. Press to cancel.");
                break;
            case State::done:
            case State::failed:
            case State::idle:
                setTooltip ("Play your track, then click: CHARM listens for a few seconds and picks the flavour, "
                            "the amount, tone, ducking and tempo for you. You can undo it.");
                setDescription ("Press to let CHARM listen to your track and set itself up.");
                break;
        }
        repaint();
    }

    /** Animation step (60 Hz). Repaints only when something visible moved. */
    void tick (float progress, double nowSeconds)
    {
        now = nowSeconds;
        if (mode == State::listening)
        {
            progressShown += (juce::jlimit (0.0f, 1.0f, progress) - progressShown) * 0.2f;
            repaint();
            return;
        }
        progressShown = 0.0f;
        const float b = 0.5f + 0.5f * std::sin ((float) std::fmod (now, 4.8) * kTwoPi / 4.8f);   // slow breath
        if (std::abs (b - breathDrawn) > 0.05f)   // a slow breath needs only ~10 repaints per second
        {
            breath = b;
            breathDrawn = b;
            repaint();
        }
    }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const auto bounds = getLocalBounds().toFloat();
        const auto c = bounds.getCentre();
        const float R = kButtonR, ringR = kRingR;
        const bool listening = mode == State::listening;
        const float t = (float) std::fmod (now, 1000.0);
        const float pulse = listening ? 0.5f + 0.5f * std::sin (t * kTwoPi * 1.1f) : 0.0f;

        disc.clear();
        disc.addEllipse (juce::Rectangle<float> (R * 2.0f, R * 2.0f).withCentre (c));

        // outer glow
        const float glowAmount = listening ? 0.55f + 0.4f * pulse : 0.22f + 0.2f * breath + (over ? 0.25f : 0.0f);
        Theme::glow (g, disc, mode == State::failed ? Theme::warn : accent, 2.0f, glowAmount);

        // body: a calm dome, tinted with the accent while listening
        g.setGradientFill (juce::ColourGradient::vertical (Theme::bg3.brighter (0.08f), c.y - R,
                                                           Theme::bg2.darker (0.12f), c.y + R));
        g.fillPath (disc);
        if (listening || over)
        {
            g.setColour (accent.withAlpha (listening ? 0.05f + 0.06f * pulse : 0.04f));
            g.fillPath (disc);
        }

        // rim
        const float rimAlpha = listening ? 0.75f : 0.38f + 0.18f * breath + (over ? 0.25f : 0.0f);
        g.setColour ((mode == State::failed ? Theme::warn : accent).withAlpha (rimAlpha));
        g.strokePath (disc, juce::PathStrokeType (1.5f));

        // outer ring: quiet track, progress while listening, full when done
        ring.clear();
        ring.addEllipse (juce::Rectangle<float> (ringR * 2.0f, ringR * 2.0f).withCentre (c));
        if (listening)
        {
            g.setColour (Theme::bg3);
            g.strokePath (ring, juce::PathStrokeType (3.0f));
            if (progressShown > 0.005f)
            {
                arc.clear();
                arc.addCentredArc (c.x, c.y, ringR, ringR, 0.0f, 0.0f, progressShown * kTwoPi, true);
                Theme::glow (g, arc, accent, 2.0f, 0.6f);
                g.setColour (accent);
                g.strokePath (arc, juce::PathStrokeType (3.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            }
            // a soft comet circling the ring shows it is alive even while progress waits for audio
            const float head = t * kTwoPi * 0.75f;
            for (int i = 0; i < 10; ++i)
            {
                const float a0 = head - (float) i * 0.075f;
                arc.clear();
                arc.addCentredArc (c.x, c.y, ringR, ringR, 0.0f, a0 - 0.08f, a0, true);
                g.setColour (Theme::text.withAlpha (0.55f * (1.0f - (float) i / 10.0f)));
                g.strokePath (arc, juce::PathStrokeType (3.0f, juce::PathStrokeType::curved, juce::PathStrokeType::butt));
            }
        }
        else
        {
            const auto ringColour = mode == State::done   ? accent.withAlpha (0.55f)
                                  : mode == State::failed ? Theme::warn.withAlpha (0.45f)
                                                          : Theme::line.brighter (0.25f + 0.25f * breath);
            g.setColour (ringColour);
            g.strokePath (ring, juce::PathStrokeType (mode == State::idle ? 1.0f : 1.5f));
        }

        // waveform glyph
        static constexpr float profile[] = { 0.30f, 0.56f, 0.84f, 1.0f, 0.70f, 0.48f, 0.28f };
        constexpr int numBars = (int) (sizeof (profile) / sizeof (profile[0]));
        const float barW = 3.6f, step = 7.4f, maxH = 30.0f;
        const float gx = c.x - step * (float) (numBars - 1) * 0.5f;
        const float gy = c.y - 8.0f;
        bars.clear();
        for (int i = 0; i < numBars; ++i)
        {
            float h = profile[i];
            if (listening)
                h *= 0.35f + 0.65f * (0.5f + 0.5f * std::sin (t * 7.0f + (float) i * 1.3f) * std::cos (t * 2.3f - (float) i * 0.7f));
            h = juce::jmax (barW, h * maxH);
            bars.addRoundedRectangle (gx + (float) i * step - barW * 0.5f, gy - h * 0.5f, barW, h, barW * 0.5f);
        }
        g.setColour (mode == State::failed ? Theme::textDim : accent);
        g.fillPath (bars);

        // caption
        if (listening)
        {
            g.setFont (Theme::font (12.5f));
            g.setColour (Theme::text);
            g.drawText ("Listening...", juce::Rectangle<float> (c.x - R, c.y + 14.0f, R * 2.0f, 16.0f), juce::Justification::centred, false);
        }
        else
        {
            g.setFont (caps (11.5f, 0.26f));
            g.setColour (over ? Theme::text : Theme::text.withAlpha (0.88f));
            g.drawText ("LISTEN", juce::Rectangle<float> (c.x - R, c.y + 14.0f, R * 2.0f, 16.0f), juce::Justification::centred, false);
        }

        // status badge on the ring: check when done, "!" when it failed
        if (mode == State::done || mode == State::failed)
        {
            const auto bc = onCircle (c, ringR, 0.125f * kTwoPi);   // 1:30 on the ring
            const auto badge = juce::Rectangle<float> (18.0f, 18.0f).withCentre (bc);
            g.setColour (Theme::bg1);
            g.fillEllipse (badge.expanded (2.5f));
            g.setColour (mode == State::done ? accent : Theme::warn);
            g.fillEllipse (badge);
            g.setColour (Theme::bg0);
            if (mode == State::done)
            {
                glyph.clear();
                glyph.startNewSubPath (bc.x - 4.2f, bc.y + 0.2f);
                glyph.lineTo (bc.x - 1.2f, bc.y + 3.2f);
                glyph.lineTo (bc.x + 4.4f, bc.y - 3.0f);
                g.strokePath (glyph, juce::PathStrokeType (2.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            }
            else
            {
                g.fillRoundedRectangle (juce::Rectangle<float> (2.2f, 6.5f).withCentre ({ bc.x, bc.y - 1.6f }), 1.1f);
                g.fillEllipse (juce::Rectangle<float> (2.4f, 2.4f).withCentre ({ bc.x, bc.y + 4.0f }));
            }
        }

        if (down)
        {
            g.setColour (juce::Colours::black.withAlpha (0.18f));
            g.fillPath (disc);
        }
    }

    static constexpr float kButtonR = 52.0f, kRingR = 61.0f;

private:
    State mode = State::idle;
    juce::Colour accent { 0xffffb547 };
    double now = 0.0;
    float progressShown = 0.0f, breath = 0.5f, breathDrawn = 0.5f;
    juce::Path disc, ring, arc, bars, glyph;
};

//======================================================================================================
/** Small rounded text button ("Listen again", "Undo"). */
class ListenPanel::TextPill : public juce::Button
{
public:
    TextPill (const juce::String& caption, bool isPrimary) : juce::Button (caption), primary (isPrimary)
    {
        setTitle (caption);
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
    }

    void setAccent (juce::Colour c) { accent = c; repaint(); }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const auto r = getLocalBounds().toFloat().reduced (0.5f);
        const float rad = r.getHeight() * 0.5f;
        const bool enabled = isEnabled();
        const float a = enabled ? 1.0f : 0.35f;

        g.setColour ((primary ? accent.withAlpha (over && enabled ? 0.16f : 0.10f) : (over && enabled ? Theme::bg3 : Theme::bg2)).withMultipliedAlpha (a));
        g.fillRoundedRectangle (r, rad);
        g.setColour ((primary ? accent.withAlpha (0.55f) : Theme::line.brighter (over && enabled ? 0.4f : 0.12f)).withMultipliedAlpha (a));
        g.drawRoundedRectangle (r, rad, 1.0f);

        g.setFont (Theme::font (11.5f, true));
        g.setColour ((primary ? Theme::text : (over && enabled ? Theme::text : Theme::textDim)).withMultipliedAlpha (a));
        g.drawText (getButtonText(), r, juce::Justification::centred, false);

        if (down && enabled)
        {
            g.setColour (juce::Colours::black.withAlpha (0.15f));
            g.fillRoundedRectangle (r, rad);
        }
    }

private:
    const bool primary;
    juce::Colour accent { 0xffffb547 };
};

//======================================================================================================
ListenPanel::ListenPanel (CharmAudioProcessor& p) : proc (p)
{
    setTitle ("Listen assistant");

    listenButton = std::make_unique<ListenButton>();
    againButton  = std::make_unique<TextPill> ("Listen again", true);
    undoButton   = std::make_unique<TextPill> ("Undo", false);

    listenButton->onClick = [this] { listenClicked(); };
    againButton->onClick  = [this] { listenClicked(); };
    undoButton->onClick   = [this] { undoClicked(); };

    addAndMakeVisible (*listenButton);
    addChildComponent (*againButton);
    addChildComponent (*undoButton);

    state = proc.getListenState();
    stateChanged();
}

ListenPanel::~ListenPanel() = default;

void ListenPanel::resized()
{
    constexpr int size = 136;
    listenButton->setBounds (100 - size / 2, 133 - size / 2, size, size);
    hintArea = { 14.0f, 199.0f, 172.0f, 14.0f };
    updateCardArea();
    againButton->setBounds (14, 382, 104, 24);
    undoButton->setBounds (124, 382, 62, 24);
    rebuildMessageLayout();
}

void ListenPanel::updateCardArea()
{
    // no buttons under the card while idle: the guide uses the full height
    const float bottom = state == State::idle ? 406.0f : 372.0f;
    cardArea = { 14.0f, 218.0f, 172.0f, bottom - 218.0f };
    progressArea = { cardArea.getX() + 12.0f, cardArea.getY() + 79.0f, cardArea.getWidth() - 24.0f, 16.0f };
}

void ListenPanel::setAccent (juce::Colour c)
{
    if (! colourMoved (c, accent)) return;
    accent = c;
    listenButton->setAccent (c);
    againButton->setAccent (c);
    undoButton->setAccent (c);
    repaint (cardArea.getSmallestIntegerContainer());
}

//======================================================================================================
void ListenPanel::refresh()
{
    const auto s = proc.getListenState();
    if (s != state)
    {
        state = s;
        stateChanged();
    }

    listenButton->tick (proc.getListenProgress(), juce::Time::getMillisecondCounterHiRes() * 0.001);

    if (++pollCounter >= 6)   // ~10 Hz: texts that can change while a state lasts
    {
        pollCounter = 0;
        switch (state)
        {
            case State::listening:
            {
                const float p = juce::jlimit (0.0f, 1.0f, proc.getListenProgress());
                const auto txt = juce::String (juce::roundToInt (p * 100.0f)) + " %";
                if (txt != progressText || std::abs (p - progressShown) > 0.004f)
                {
                    progressText = txt;
                    progressShown = p;
                    repaint (progressArea.expanded (2.0f).getSmallestIntegerContainer());
                }
                break;
            }
            case State::done:
                pollMessage();     // the explanation is filled in on the message thread just after "done"
                updateUndoButton();
                break;
            case State::failed:
                pollMessage();
                break;
            case State::idle:
                break;
        }
    }
}

void ListenPanel::stateChanged()
{
    listenButton->setMode (state);
    updateCardArea();
    progressShown = 0.0f;
    progressText = "0 %";

    switch (state)
    {
        case State::idle:
            hintText = "Press while your track plays";
            setDescription (hintText);
            againButton->setVisible (false);
            undoButton->setVisible (false);
            break;

        case State::listening:
            hintText = "Keep it playing. Click to cancel.";
            setDescription ("Listening to your track.");
            againButton->setButtonText ("Cancel");
            againButton->setTitle ("Cancel listening");
            againButton->setTooltip ("Stop listening and keep your current settings.");
            againButton->setVisible (true);
            undoButton->setVisible (false);
            break;

        case State::done:
        {
            pillUndid = false;   // a new result: the pill starts by offering to undo it
            report = proc.getLastReport();
            classText = charm::Analyzer::className (report.sourceClass);
            tempoText = report.bpmConfidence >= 0.35f ? juce::String (juce::roundToInt (report.bpm)) + " BPM" : juce::String();
            brightnessText = brightnessName (report.brightness);
            confidenceText = juce::String (juce::roundToInt (juce::jlimit (0.0f, 1.0f, report.classConfidence) * 100.0f)) + " % SURE";
            hintText = "Done. Here is what I heard.";
            againButton->setButtonText ("Listen again");
            againButton->setTitle ("Listen again");
            againButton->setTooltip ("Listen again to the part that is playing now and set CHARM up for it.");
            againButton->setVisible (true);
            undoShowsRedo = false;
            undoButton->setVisible (true);
            message = {};
            pollMessage();
            updateUndoButton();
            break;
        }

        case State::failed:
            hintText = "Nothing reached CHARM yet";
            againButton->setButtonText ("Listen again");
            againButton->setTitle ("Listen again");
            againButton->setTooltip ("Start your track, then listen again.");
            againButton->setVisible (true);
            undoButton->setVisible (false);
            message = {};
            pollMessage();
            break;
    }
    repaint();
}

void ListenPanel::pollMessage()
{
    auto m = proc.getListenMessage().trim();
    if (m == message) return;
    message = m;
    setDescription (hintText + " " + message);   // screen readers get the explanation too
    rebuildMessageLayout();
    repaint (cardArea.getSmallestIntegerContainer());
}

void ListenPanel::rebuildMessageLayout()
{
    if (cardArea.isEmpty()) return;
    const float w = cardArea.getWidth() - 24.0f;
    if (state == State::failed)
        layoutWrapped (messageLayout, message, w, cardArea.getHeight() - 46.0f, Theme::textDim);
    else
        layoutWrapped (messageLayout, message, w, cardArea.getHeight() - 22.0f - kResultTextTop, Theme::textDim);
}

void ListenPanel::updateUndoButton()
{
    // Enabled only while the most recent undo (or redo) step is the Listen result itself. After the pill has
    // undone a Listen it offers Redo of that same step (even when the step below is an earlier Listen), until the
    // history changes some other way (header undo/redo, a knob edit, a new Listen).
    auto& um = proc.getUndoManager();
    const bool topIsListen = um.canUndo() && um.getUndoDescription() == "Listen";
    const bool redoIsListen = um.canRedo() && um.getRedoDescription() == "Listen";
    if (pillUndid && proc.getParamUndo().getSerial() != serialAfterPill) pillUndid = false;
    undoShowsRedo = pillUndid ? redoIsListen : (! topIsListen && redoIsListen);
    const bool canUndo = ! undoShowsRedo && topIsListen, canRedo = undoShowsRedo;

    const auto txt = undoShowsRedo ? juce::String ("Redo") : juce::String ("Undo");
    if (undoButton->getButtonText() != txt)
    {
        undoButton->setButtonText (txt);
        undoButton->setTitle (undoShowsRedo ? "Redo Listen" : "Undo Listen");
        undoButton->setTooltip (undoShowsRedo ? "Bring back the settings Listen chose."
                                              : "Go back to the settings you had before Listen.");
    }
    undoButton->setEnabled (canUndo || canRedo);
}

void ListenPanel::listenClicked()
{
    if (proc.getListenState() == State::listening)
        proc.cancelListening();
    else
        proc.startListening();
    refresh();
}

void ListenPanel::undoClicked()
{
    if (undoShowsRedo) { proc.redo(); pillUndid = false; }
    else { proc.undo(); pillUndid = true; serialAfterPill = proc.getParamUndo().getSerial(); }
    updateUndoButton();
}

//======================================================================================================
void ListenPanel::paint (juce::Graphics& g)
{
    drawPanel (g, getLocalBounds().toFloat());

    g.setFont (Theme::label());
    g.setColour (Theme::textDim);
    g.drawText ("LISTEN", juce::Rectangle<float> (16.0f, 14.0f, 120.0f, 14.0f), juce::Justification::centredLeft, false);

    // a small live dot next to the title while listening / after a result
    if (state != State::idle)
    {
        const auto dot = juce::Rectangle<float> (5.0f, 5.0f).withCentre ({ 184.0f - 2.5f, 21.0f });
        g.setColour ((state == State::failed ? Theme::warn : accent).withAlpha (state == State::listening ? 1.0f : 0.8f));
        g.fillEllipse (dot);
    }

    g.setFont (Theme::body());
    g.setColour (Theme::textDim);
    g.drawFittedText ("Play your track. CHARM listens and sets itself up.",
                      juce::Rectangle<int> (16, 32, 168, 32), juce::Justification::topLeft, 2, 1.0f);

    g.setFont (Theme::font (11.0f));
    g.setColour (state == State::failed ? Theme::warn.withAlpha (0.9f) : Theme::textFaint);
    g.drawText (hintText, hintArea, juce::Justification::centred, false);

    // card
    const auto card = cardArea;
    g.setColour (Theme::bg0.withAlpha (0.38f));
    g.fillRoundedRectangle (card, 8.0f);
    g.setColour (Theme::line);
    g.drawRoundedRectangle (card.reduced (0.5f), 8.0f, 1.0f);

    switch (state)
    {
        case State::idle:      paintGuide (g, card);     break;
        case State::listening: paintListening (g, card); break;
        case State::done:      paintResult (g, card);    break;
        case State::failed:    paintFailed (g, card);    break;
    }
}

void ListenPanel::paintGuide (juce::Graphics& g, juce::Rectangle<float> card)
{
    const auto inner = card.reduced (12.0f, 11.0f);
    g.setFont (caps (9.0f));
    g.setColour (Theme::textFaint);
    g.drawText ("WHAT IT SETS UP", inner.withHeight (12.0f), juce::Justification::centredLeft, false);

    static const char* const lines[] = { "Flavour and MAGIC amount", "Tone for your source", "Mix-Ready ducking", "Tempo, when there is no host" };
    g.setFont (Theme::font (11.5f));
    float y = inner.getY() + 22.0f;
    for (const auto* line : lines)
    {
        g.setColour (accent.withAlpha (0.85f));
        g.fillEllipse (juce::Rectangle<float> (4.0f, 4.0f).withCentre ({ inner.getX() + 2.0f, y + 7.0f }));
        g.setColour (Theme::textDim);
        g.drawText (line, juce::Rectangle<float> (inner.getX() + 11.0f, y, inner.getWidth() - 11.0f, 14.0f), juce::Justification::centredLeft, true);
        y += 18.0f;
    }

    juce::ignoreUnused (y);
    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (inner.getX(), inner.getBottom() - 50.0f, inner.getWidth(), 1.0f));
    g.setFont (Theme::font (10.5f));
    g.setColour (Theme::textFaint);
    g.drawFittedText ("Works on vocals, drums, bass, keys, guitars and full mixes. Undo is always one click away.",
                      juce::Rectangle<float> (inner.getX(), inner.getBottom() - 42.0f, inner.getWidth(), 42.0f).toNearestInt(),
                      juce::Justification::topLeft, 3, 1.0f);
}

void ListenPanel::paintListening (juce::Graphics& g, juce::Rectangle<float> card)
{
    const auto inner = card.reduced (12.0f, 11.0f);
    g.setFont (caps (9.0f));
    g.setColour (accent);
    g.drawText ("LISTENING", inner.withHeight (12.0f), juce::Justification::centredLeft, false);

    g.setFont (Theme::font (11.5f));
    g.setColour (Theme::textDim);
    g.drawFittedText ("Keep the music playing. A few seconds of the part you want to treat is all CHARM needs.",
                      inner.withTrimmedTop (20.0f).withHeight (46.0f).toNearestInt(), juce::Justification::topLeft, 3, 1.0f);

    // progress bar
    const auto pa = progressArea;
    const auto track = juce::Rectangle<float> (pa.getX(), pa.getCentreY() - 2.0f, pa.getWidth() - 38.0f, 4.0f);
    g.setColour (Theme::bg3);
    g.fillRoundedRectangle (track, 2.0f);
    if (progressShown > 0.0f)
    {
        g.setColour (accent);
        g.fillRoundedRectangle (track.withWidth (juce::jmax (4.0f, track.getWidth() * progressShown)), 2.0f);
    }
    g.setFont (Theme::font (10.5f));
    g.setColour (Theme::textDim);
    g.drawText (progressText, pa.withLeft (track.getRight() + 4.0f), juce::Justification::centredRight, false);

    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (inner.getX(), inner.getBottom() - 38.0f, inner.getWidth(), 1.0f));
    g.setFont (Theme::font (10.5f));
    g.setColour (Theme::textFaint);
    g.drawFittedText ("Tip: loop the busiest part of the song for the best read.",
                      juce::Rectangle<float> (inner.getX(), inner.getBottom() - 30.0f, inner.getWidth(), 30.0f).toNearestInt(),
                      juce::Justification::topLeft, 2, 1.0f);
}

void ListenPanel::paintResult (juce::Graphics& g, juce::Rectangle<float> card)
{
    const auto inner = card.reduced (12.0f, 11.0f);

    // Vocal ............ 84 % SURE
    //                    [=====---]
    const float conf = juce::jlimit (0.0f, 1.0f, report.classConfidence);
    const auto row = inner.withHeight (24.0f);
    const auto bar = juce::Rectangle<float> (row.getRight() - 46.0f, row.getBottom() - 6.0f, 46.0f, 4.0f);
    g.setFont (Theme::font (17.0f, true));
    g.setColour (Theme::text);
    g.drawFittedText (classText, row.withRight (bar.getX() - 6.0f).toNearestInt(), juce::Justification::centredLeft, 1, 0.8f);
    g.setFont (caps (8.5f, 0.1f));
    g.setColour (Theme::textFaint);
    g.drawText (confidenceText,
                juce::Rectangle<float> (bar.getX() - 30.0f, row.getY() + 1.0f, bar.getWidth() + 30.0f, 10.0f), juce::Justification::centredRight, false);
    g.setColour (Theme::bg3);
    g.fillRoundedRectangle (bar, 2.0f);
    g.setColour (accent);
    g.fillRoundedRectangle (bar.withWidth (juce::jmax (4.0f, bar.getWidth() * conf)), 2.0f);

    // stats
    const float statY = row.getBottom() + 9.0f;
    const float colW = inner.getWidth() * 0.5f;
    int col = 0;
    auto stat = [&] (const char* name, const juce::String& value)
    {
        const float x = inner.getX() + colW * (float) col++;
        g.setFont (caps (8.5f));
        g.setColour (Theme::textFaint);
        g.drawText (name, juce::Rectangle<float> (x, statY, colW, 11.0f), juce::Justification::centredLeft, false);
        g.setFont (Theme::font (13.0f));
        g.setColour (Theme::text);
        g.drawText (value, juce::Rectangle<float> (x, statY + 12.0f, colW, 16.0f), juce::Justification::centredLeft, false);
    };
    if (tempoText.isNotEmpty()) stat ("TEMPO", tempoText);
    stat ("BRIGHTNESS", brightnessText);

    // divider + plain-language explanation
    const float divY = inner.getY() + kResultTextTop - 7.0f;
    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (inner.getX(), divY, inner.getWidth(), 1.0f));
    if (message.isNotEmpty())
        messageLayout.draw (g, inner.withTrimmedTop (kResultTextTop));
}

void ListenPanel::paintFailed (juce::Graphics& g, juce::Rectangle<float> card)
{
    const auto inner = card.reduced (12.0f, 11.0f);
    g.setFont (caps (9.0f));
    g.setColour (Theme::warn);
    g.drawText ("NOTHING HEARD YET", inner.withHeight (12.0f), juce::Justification::centredLeft, false);
    if (message.isNotEmpty())
        messageLayout.draw (g, inner.withTrimmedTop (22.0f));
}
