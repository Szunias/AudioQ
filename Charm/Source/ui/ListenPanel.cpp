#include "ListenPanel.h"
#include "Theme.h"

namespace
{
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
}

//======================================================================================================
/** The Listen key: a hardware-style push button with a status LED (off / blinking while listening / lit when
    done / amber when nothing was heard) and, while listening, a segmented LED progress meter. No decoration that
    does not carry information, and nothing animates while it is idle. */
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

    /** Animation step (60 Hz). Only the listening state changes over time; it repaints on visible changes. */
    void tick (float progress, double nowSeconds)
    {
        if (mode != State::listening) { litSegments = 0; return; }
        const bool on = std::fmod (nowSeconds, 0.6) < 0.3;   // LED blinks at ~1.7 Hz
        const int lit = juce::roundToInt (juce::jlimit (0.0f, 1.0f, progress) * (float) kSegments);
        if (on != ledOn || lit != litSegments)
        {
            ledOn = on;
            litSegments = lit;
            repaint();
        }
    }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const bool listening = mode == State::listening;
        const auto r = Theme::key (g, getLocalBounds().toFloat(), over, down, false, 6.0f);

        // status LED
        const auto ledC = juce::Point<float> (r.getX() + 17.0f, listening ? r.getY() + 17.0f : r.getCentreY());
        const bool isLit = mode == State::done || mode == State::failed || (listening && ledOn);
        Theme::led (g, ledC, 8.0f, mode == State::failed ? Theme::warn : accent, isLit ? 1.0f : 0.0f);

        // caption (left) and state (right)
        const float textX = r.getX() + 31.0f;
        const auto textRow = juce::Rectangle<float> (textX, ledC.y - 8.0f, r.getRight() - 12.0f - textX, 16.0f);
        g.setFont (caps (12.5f, 0.2f));
        g.setColour (over || listening ? Theme::text : Theme::text.withAlpha (0.9f));
        g.drawText (listening ? "LISTENING" : "LISTEN", textRow, juce::Justification::centredLeft, false);

        juce::String right;
        switch (mode)
        {
            case State::idle:      right = "AUTO SET-UP"; break;
            case State::listening: right = juce::String (juce::roundToInt (100.0f * (float) litSegments / (float) kSegments)) + " %"; break;
            case State::done:      right = "DONE"; break;
            case State::failed:    right = "NO SIGNAL"; break;
        }
        g.setFont (caps (8.5f, 0.12f));
        g.setColour (mode == State::failed ? Theme::warn : Theme::textFaint);
        g.drawText (right, textRow, juce::Justification::centredRight, false);

        // segmented LED progress meter while listening
        if (listening)
        {
            const auto meter = juce::Rectangle<float> (r.getX() + 12.0f, r.getBottom() - 15.0f, r.getWidth() - 24.0f, 5.0f);
            Theme::segmentRow (g, meter, kSegments, (float) litSegments, accent);
        }
    }

private:
    static constexpr int kSegments = 20;
    State mode = State::idle;
    juce::Colour accent { 0xffe9a93b };
    bool ledOn = false;
    int litSegments = 0;
};

//======================================================================================================
/** Small text key ("Listen again", "Cancel", "Undo"). */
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
        const bool enabled = isEnabled();
        const auto r = Theme::key (g, getLocalBounds().toFloat(), over, down, false, Theme::keyRadius, enabled);
        g.setFont (Theme::font (11.5f, primary));
        g.setColour (! enabled ? Theme::textFaint : (primary || over ? Theme::text : Theme::textDim));
        g.drawText (getButtonText(), r, juce::Justification::centred, false);
    }

private:
    const bool primary;
    juce::Colour accent { 0xffe9a93b };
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
    listenButton->setBounds (14, 74, 172, 52);
    hintArea = { 14.0f, 132.0f, 172.0f, 14.0f };
    updateCardArea();
    againButton->setBounds (14, 382, 104, 24);
    undoButton->setBounds (124, 382, 62, 24);
    rebuildMessageLayout();
}

void ListenPanel::updateCardArea()
{
    // no buttons under the card while idle: the guide uses the full height
    const float top = 154.0f, bottom = state == State::idle ? 406.0f : 372.0f;
    cardArea = { 14.0f, top, 172.0f, bottom - top };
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
void ListenPanel::setInputLevel (float dbfs)
{
    // peak meter ballistics: instant rise, ~40 dB/s fall at the 60 Hz UI rate
    const float db = std::isfinite (dbfs) ? juce::jlimit (-100.0f, 6.0f, dbfs) : -100.0f;
    inputShown = juce::jmax (db, inputShown - 0.66f);
    const auto area = inputMeterArea();
    if (! area.isEmpty() && std::abs (inputShown - inputDrawn) > 0.4f)
    {
        inputDrawn = inputShown;
        repaint (area.expanded (2.0f).getSmallestIntegerContainer());
    }
}

juce::Rectangle<float> ListenPanel::inputMeterArea() const
{
    const auto inner = cardArea.reduced (12.0f, 11.0f);
    switch (state)
    {
        case State::listening: return { inner.getX(), inner.getY() + 76.0f, inner.getWidth(), 26.0f };
        case State::failed:    return { inner.getX(), inner.getBottom() - 26.0f, inner.getWidth(), 26.0f };
        case State::idle:
        case State::done:      break;
    }
    return {};
}

/** INPUT  -18 dBFS / a 24-segment LED meter from -60 to 0 dBFS (the top segments in the warning colour). */
void ListenPanel::drawInputMeter (juce::Graphics& g, juce::Rectangle<float> area)
{
    const float db = inputShown;
    g.setFont (caps (8.5f, 0.12f));
    g.setColour (Theme::textFaint);
    g.drawText ("INPUT", area.withHeight (11.0f), juce::Justification::centredLeft, false);
    g.setFont (Theme::font (10.5f));
    g.setColour (db > -90.0f ? Theme::textDim : Theme::textFaint);
    g.drawText (db > -90.0f ? juce::String (juce::roundToInt (db)) + " dBFS" : juce::String ("no signal"),
                area.withHeight (11.0f), juce::Justification::centredRight, false);

    constexpr int segments = 24;
    const auto bar = juce::Rectangle<float> (area.getX(), area.getY() + 17.0f, area.getWidth(), 6.0f);
    const float gap = 2.0f, segW = (bar.getWidth() - gap * (float) (segments - 1)) / (float) segments;
    const int lit = juce::jlimit (0, segments, (int) std::floor ((db + 60.0f) / 60.0f * (float) segments + 0.5f));
    for (int i = 0; i < segments; ++i)
    {
        const bool hot = i >= segments - 2;   // above -5 dBFS
        g.setColour (i < lit ? (hot ? Theme::warn : accent) : Theme::bg0.withAlpha (0.8f));
        g.fillRect (juce::Rectangle<float> (bar.getX() + (float) i * (segW + gap), bar.getY(), segW, bar.getHeight()));
    }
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
                break;   // progress is shown by the Listen key's LED meter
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
            const auto sug = proc.getLastSuggestion();
            const float conf = juce::jlimit (0.0f, 1.0f, report.classConfidence);
            const bool sure = conf >= charm::Analyzer::kSureEnough;
            classText = sure ? juce::String (charm::Analyzer::className (report.sourceClass)) : juce::String ("Unclear");
            confidenceText = sure ? juce::String (juce::roundToInt (conf * 100.0f)) + " % MATCH" : juce::String ("LOW MATCH");
            const int tone = juce::roundToInt (sug.tone * 100.0f);
            rowValues = { charm::flavourName (sug.flavour),
                          juce::String (juce::roundToInt (sug.magic * 100.0f)),
                          tone == 0 ? juce::String ("Neutral") : (tone < 0 ? "Dark " + juce::String (-tone) : "Bright " + juce::String (tone)),
                          juce::String (juce::roundToInt (sug.duck * 100.0f)) + " %",
                          report.bpmConfidence >= 0.35f ? juce::String (juce::roundToInt (report.bpm)) + " BPM"
                                                        : juce::String (juce::CharPointer_UTF8 ("\xe2\x80\x94")) };
            hintText = "Settings applied. Undo reverts.";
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
            hintText = "Check that the track is playing";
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
    juce::String readout;   // screen readers get the readout and the explanation too
    if (state == State::done)
    {
        readout << "Source: " << classText << ", " << confidenceText.toLowerCase() << ".";
        for (size_t i = 0; i < rowValues.size(); ++i)
            readout << " " << juce::String (kRows[i]).toLowerCase() << " " << rowValues[i] << ".";
    }
    setDescription (hintText + " " + readout + " " + message);
    rebuildMessageLayout();
    repaint (cardArea.getSmallestIntegerContainer());
}

void ListenPanel::rebuildMessageLayout()
{
    if (cardArea.isEmpty()) return;
    const float w = cardArea.getWidth() - 24.0f;
    if (state == State::failed)
        layoutWrapped (messageLayout, message, w, cardArea.getHeight() - 46.0f - 36.0f, Theme::textDim);   // room for the input meter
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
    // What Listen will set, as an empty readout: the same rows fill in with its choices (shown in the controls).
    const auto inner = card.reduced (12.0f, 11.0f);
    g.setFont (caps (9.0f));
    g.setColour (Theme::textFaint);
    g.drawText ("SETS UP", inner.withHeight (12.0f), juce::Justification::centredLeft, false);

    float y = inner.getY() + 22.0f;
    for (const auto* name : kRows)
    {
        const auto row = juce::Rectangle<float> (inner.getX(), y, inner.getWidth(), 26.0f);
        g.setColour (Theme::line);
        g.fillRect (row.withHeight (1.0f));
        g.setFont (caps (9.0f, 0.1f));
        g.setColour (Theme::textDim);
        g.drawText (name, row.translated (0.0f, 1.0f), juce::Justification::centredLeft, false);
        g.setFont (Theme::font (12.0f));
        g.setColour (Theme::textFaint);
        g.drawText (juce::String (juce::CharPointer_UTF8 ("\xe2\x80\x94")), row.translated (0.0f, 1.0f), juce::Justification::centredRight, false);
        y += 26.0f;
    }
    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (inner.getX(), y, inner.getWidth(), 1.0f));

    g.setFont (Theme::font (10.5f));
    g.setColour (Theme::textFaint);
    g.drawFittedText ("Reads vocals, drums, bass, keys and pads, guitars and full mixes. Undo reverts the set-up.",
                      juce::Rectangle<float> (inner.getX(), y + 10.0f, inner.getWidth(), 58.0f).toNearestInt(),
                      juce::Justification::topLeft, 4, 1.0f);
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

    drawInputMeter (g, inputMeterArea());

    const float tipY = inputMeterArea().getBottom() + 12.0f;
    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (inner.getX(), tipY, inner.getWidth(), 1.0f));
    g.setFont (Theme::font (10.5f));
    g.setColour (Theme::textFaint);
    g.drawFittedText ("Tip: loop the busiest part of the song for the best read.",
                      juce::Rectangle<float> (inner.getX(), tipY + 8.0f, inner.getWidth(), 30.0f).toNearestInt(),
                      juce::Justification::topLeft, 2, 1.0f);
}

void ListenPanel::paintResult (juce::Graphics& g, juce::Rectangle<float> card)
{
    const auto inner = card.reduced (12.0f, 11.0f);

    // Vocal ........ 84 % MATCH
    //                [=====-----]
    const float conf = juce::jlimit (0.0f, 1.0f, report.classConfidence);
    const auto row = inner.withHeight (22.0f);
    const auto bar = juce::Rectangle<float> (row.getRight() - 50.0f, row.getBottom() - 5.0f, 50.0f, 4.0f);
    g.setFont (Theme::font (15.0f, true));
    g.setColour (Theme::text);
    g.drawFittedText (classText, row.withRight (bar.getX() - 6.0f).toNearestInt(), juce::Justification::centredLeft, 1, 0.8f);
    g.setFont (caps (8.0f, 0.08f));
    g.setColour (Theme::textFaint);
    g.drawText (confidenceText, juce::Rectangle<float> (bar.getX() - 30.0f, row.getY() + 1.0f, bar.getWidth() + 30.0f, 10.0f),
                juce::Justification::centredRight, false);
    Theme::segmentRow (g, bar, 10, conf * 10.0f, conf >= charm::Analyzer::kSureEnough ? accent : Theme::textFaint, 1.0f);

    // what Listen set: the guide's rows, filled in
    float y = inner.getY() + 28.0f;
    for (size_t i = 0; i < rowValues.size(); ++i)
    {
        const auto r = juce::Rectangle<float> (inner.getX(), y, inner.getWidth(), kRowH);
        g.setColour (Theme::line);
        g.fillRect (r.withHeight (1.0f));
        g.setFont (caps (8.5f, 0.08f));
        g.setColour (Theme::textDim);
        g.drawText (kRows[i], r.translated (0.0f, 1.0f), juce::Justification::centredLeft, false);
        g.setFont (Theme::font (11.5f));
        g.setColour (Theme::text);
        g.drawText (rowValues[i], r.translated (0.0f, 1.0f), juce::Justification::centredRight, false);
        y += kRowH;
    }
    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (inner.getX(), y, inner.getWidth(), 1.0f));

    if (message.isNotEmpty())
        messageLayout.draw (g, inner.withTrimmedTop (kResultTextTop));
}

void ListenPanel::paintFailed (juce::Graphics& g, juce::Rectangle<float> card)
{
    const auto inner = card.reduced (12.0f, 11.0f);
    g.setFont (caps (9.0f));
    g.setColour (Theme::warn);
    g.drawText ("NO SIGNAL", inner.withHeight (12.0f), juce::Justification::centredLeft, false);
    if (message.isNotEmpty())
        messageLayout.draw (g, inner.withTrimmedTop (22.0f));
    drawInputMeter (g, inputMeterArea());   // shows at once whether audio reaches CHARM at all
}
