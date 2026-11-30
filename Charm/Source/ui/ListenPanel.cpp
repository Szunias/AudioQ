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

    juce::String dash() { return juce::String (juce::CharPointer_UTF8 ("\xe2\x80\x94")); }

    /** Wraps `text` into `layout` at `width`, shrinking the font (down to 10 units) until it fits `maxHeight`. */
    void layoutWrapped (juce::TextLayout& layout, const juce::String& text, float width, float maxHeight, juce::Colour colour)
    {
        for (float size = 11.5f; ; size -= 0.5f)
        {
            juce::AttributedString as;
            as.setJustification (juce::Justification::topLeft);
            as.setWordWrap (juce::AttributedString::byWord);
            as.setLineSpacing (1.5f);
            as.append (text, Theme::font (size), colour);
            layout.createLayout (as, width);
            if (layout.getHeight() <= maxHeight || size <= 10.0f)
                return;
        }
    }

    // source LEDs, left to right, and the analyser class each one shows
    constexpr int kNumSources = 6;
    const char* const kSourceNames[kNumSources] = { "VOX", "DRUM", "BASS", "KEYS", "GTR", "MIX" };
    constexpr int kSourceClass[kNumSources] = { charm::Analyzer::kVocal, charm::Analyzer::kDrums, charm::Analyzer::kBass,
                                                charm::Analyzer::kKeysPad, charm::Analyzer::kGuitar, charm::Analyzer::kFullMix };
}

//======================================================================================================
/** The LISTEN key: a hardware-style push button with a status LED and a state legend; while listening, a segment
    meter of the audio heard so far. Nothing on it animates while it is idle. */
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

    /** The status legend's details: the result was undone; why the last attempt failed. */
    void setDetails (bool isUndone, CharmAudioProcessor::ListenFailure why)
    {
        if (isUndone == undone && why == failure) return;
        undone = isUndone;
        failure = why;
        repaint();
    }

    void setMode (State s)
    {
        mode = s;
        modeSince = juce::Time::getMillisecondCounterHiRes() * 0.001;
        switch (mode)
        {
            case State::listening:
                setTooltip ("Listening. Keep the track playing; click to cancel.");
                setDescription ("Listening. Press to cancel.");
                break;
            case State::done:
            case State::failed:
            case State::idle:
                setTooltip ("Play your track, then click: CHARM analyses a few seconds of the input and sets the flavour, "
                            "MAGIC, tone and Mix-Ready, resets the variation to the original, and sets the tempo when there "
                            "is no host tempo and the detected one is reliable. One undo step reverts it.");
                setDescription ("Press to analyse the input and set CHARM up for it.");
                break;
        }
        repaint();
    }

    /** Animation step (60 Hz): the progress segments, the waiting legend, and the green LED going out after done. */
    void tick (float progress, bool signal, double nowSeconds)
    {
        const int lit = mode == State::listening ? juce::roundToInt (juce::jlimit (0.0f, 1.0f, progress) * (float) kSegments) : 0;
        const bool waiting = mode == State::listening && ! signal && lit == 0;
        const bool doneLit = mode == State::done && nowSeconds - modeSince < kDoneLedSeconds;
        if (lit != litSegments || waiting != showWaiting || doneLit != doneLedOn)
        {
            litSegments = lit;
            showWaiting = waiting;
            doneLedOn = doneLit;
            repaint();
        }
    }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const bool listening = mode == State::listening;
        const auto r = Theme::key (g, getLocalBounds().toFloat(), over, down, 6.0f);

        // status LED: lit while listening, green for a moment when done, red when nothing could be read
        const auto ledC = juce::Point<float> (r.getX() + 17.0f, r.getY() + 17.0f);
        const auto ledColour = mode == State::failed ? Theme::warn : (mode == State::done ? Theme::good : accent);
        const bool isLit = listening || mode == State::failed || (mode == State::done && doneLedOn);
        Theme::led (g, ledC, 8.0f, ledColour, isLit ? 1.0f : 0.0f);

        // legend (left) and state (right)
        const float textX = r.getX() + 31.0f;
        const auto textRow = juce::Rectangle<float> (textX, ledC.y - 8.0f, r.getRight() - 12.0f - textX, 16.0f);
        g.setFont (Theme::caps (12.5f, 0.2f));
        g.setColour (over || listening ? Theme::text : Theme::text.withAlpha (0.9f));
        g.drawText ("LISTEN", textRow, juce::Justification::centredLeft, false);

        juce::String right;
        switch (mode)
        {
            case State::idle:      break;
            case State::listening: right = showWaiting ? juce::String ("WAITING")
                                                       : juce::String (juce::roundToInt (100.0f * (float) litSegments / (float) kSegments)) + " %"; break;
            case State::done:      right = undone ? "UNDONE" : "DONE"; break;
            case State::failed:    right = failure == CharmAudioProcessor::ListenFailure::noSignal ? "NO SIGNAL" : "NOT ENOUGH"; break;
        }
        g.setFont (Theme::caps (9.0f, 0.06f));
        g.setColour (mode == State::failed ? Theme::warn : Theme::textDim);
        g.drawText (right, textRow, juce::Justification::centredRight, false);

        // progress strip: part of the key in every state, lit only while listening
        const auto meter = juce::Rectangle<float> (r.getX() + 12.0f, r.getBottom() - 14.0f, r.getWidth() - 24.0f, 5.0f);
        Theme::segmentRow (g, meter, kSegments, listening ? (float) litSegments : 0.0f, accent);
    }

private:
    static constexpr int kSegments = 20;
    static constexpr double kDoneLedSeconds = 3.0;
    State mode = State::idle;
    juce::Colour accent { 0xffe9a93b };
    double modeSince = 0.0;
    int litSegments = 0;
    bool showWaiting = false, doneLedOn = false, undone = false;
    CharmAudioProcessor::ListenFailure failure = CharmAudioProcessor::ListenFailure::noSignal;
};

//======================================================================================================
/** Small text key (CANCEL, UNDO / REDO). */
class ListenPanel::TextPill : public juce::Button
{
public:
    explicit TextPill (const juce::String& caption) : juce::Button (caption)
    {
        setTitle (caption);
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
    }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const bool enabled = isEnabled();
        const auto r = Theme::key (g, getLocalBounds().toFloat(), over, down, Theme::keyRadius, enabled);
        g.setFont (Theme::caps (10.0f, 0.1f));
        g.setColour (! enabled ? Theme::textFaint : (over ? Theme::text : Theme::text.withAlpha (0.88f)));
        g.drawText (getButtonText().toUpperCase(), r, juce::Justification::centred, false);
    }
};

//======================================================================================================
ListenPanel::ListenPanel (CharmAudioProcessor& p) : proc (p)
{
    setTitle ("Auto set-up");

    listenButton = std::make_unique<ListenButton>();
    undoButton   = std::make_unique<TextPill> ("Undo");

    listenButton->onClick = [this] { listenClicked(); };
    undoButton->onClick   = [this]
    {
        if (state == State::listening) listenClicked();   // CANCEL
        else undoClicked();
    };

    addAndMakeVisible (*listenButton);
    addAndMakeVisible (*undoButton);

    state = proc.getListenState();
    stateChanged();
}

ListenPanel::~ListenPanel() = default;

void ListenPanel::resized()
{
    listenButton->setBounds (14, 34, 172, 50);
    display     = { 14.0f, 94.0f, 172.0f, 278.0f };
    const auto inner = display.reduced (12.0f, 10.0f);
    sourceArea  = inner.withHeight (44.0f);
    inputArea   = { inner.getX(), sourceArea.getBottom() + 10.0f, inner.getWidth(), 14.0f };
    readoutArea = { inner.getX(), inputArea.getBottom() + 10.0f, inner.getWidth(), 16.0f + (float) kNumRows * 18.0f };
    messageArea = { inner.getX(), readoutArea.getBottom() + 8.0f, inner.getWidth(), inner.getBottom() - readoutArea.getBottom() - 8.0f };
    undoButton->setBounds (14, 382, 172, 26);
    rebuildMessageLayout();
}

void ListenPanel::setAccent (juce::Colour c)
{
    if (! colourMoved (c, accent)) return;
    accent = c;
    listenButton->setAccent (c);
    repaint();
}

//======================================================================================================
void ListenPanel::setInputPeak (float peak)
{
    // peak readout: instant rise, ~40 dB/s fall at the 60 Hz UI rate. The LED uses Listen's own signal threshold
    // (a sample above -60 dBFS) and holds for 250 ms after each one.
    const double now = juce::Time::getMillisecondCounterHiRes() * 0.001;
    const float p = std::isfinite (peak) ? peak : 0.0f;
    const float db = p > 1.0e-5f ? juce::jlimit (-100.0f, 12.0f, juce::Decibels::gainToDecibels (p)) : -100.0f;
    inputShown = juce::jmax (db, inputShown - 0.66f);
    if (p > 0.001f) signalUntil = now + 0.25;
    const bool sig = now < signalUntil;
    if (juce::roundToInt (inputShown) != juce::roundToInt (inputDrawn) || sig != signalShown)
    {
        inputDrawn = inputShown;
        signalShown = sig;
        repaint (inputArea.expanded (4.0f).getSmallestIntegerContainer());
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

    listenButton->tick (proc.getListenProgress(), signalShown, juce::Time::getMillisecondCounterHiRes() * 0.001);

    if (++pollCounter >= 6)   // ~10 Hz: texts and the readout, which can change while a state lasts
    {
        pollCounter = 0;
        if (state == State::done || state == State::failed)
            pollMessage();
        if (state == State::done)
            updateUndoButton();
        pollReadout();
    }
}

void ListenPanel::stateChanged()
{
    listenButton->setMode (state);

    switch (state)
    {
        case State::idle:
            if (haveResult) updateUndoButton();
            else disableUndoKey();
            break;

        case State::listening:
            haveResult = false;   // a new analysis: the display clears until it answers
            message = {};
            undoButton->setButtonText ("Cancel");
            undoButton->setTitle ("Cancel listening");
            undoButton->setTooltip ("Stop listening and keep your current settings.");
            undoButton->setEnabled (true);
            break;

        case State::done:
        {
            pillUndid = false;   // a new result: the key starts by offering to undo it
            haveResult = true;
            report = proc.getLastReport();
            applied = proc.getLastSuggestion();
            const int tone = juce::roundToInt (applied.tone * 100.0f);
            rowValues = { charm::flavourName (applied.flavour),
                          juce::String (juce::roundToInt (applied.magic * 100.0f)),
                          tone == 0 ? juce::String ("Neutral") : (tone < 0 ? "Dark " + juce::String (-tone) : "Bright " + juce::String (tone)),
                          juce::String (juce::roundToInt (applied.duck * 100.0f)) + " %",
                          dash() };
            rowChanged.fill (false);
            const float conf = juce::jlimit (0.0f, 1.0f, report.classConfidence);
            sourceTip = conf >= charm::Analyzer::kSureEnough
                          ? juce::String ("Detected: ") + charm::Analyzer::className (report.sourceClass)
                                + " (" + juce::String (juce::roundToInt (conf * 100.0f)) + " % match)"
                          : juce::String ("No clear source (best match ") + juce::String (juce::roundToInt (conf * 100.0f)) + " %)";
            undoShowsRedo = false;
            message = {};
            pollMessage();
            pollReadout();
            updateUndoButton();
            break;
        }

        case State::failed:
            haveResult = false;
            disableUndoKey();
            listenButton->setDetails (false, proc.getListenFailure());
            message = {};
            pollMessage();
            break;
    }
    rebuildMessageLayout();
    repaint();
}

void ListenPanel::pollMessage()
{
    auto m = proc.getListenMessage().trim();
    if (m == message) return;
    message = m;
    rebuildMessageLayout();
    repaint (messageArea.getSmallestIntegerContainer());
}

void ListenPanel::pollReadout()
{
    // The tempo row and the "changed since" marks need the result to have been applied (it is, on the message
    // thread, just after "done").
    if (haveResult && proc.isListenResultApplied())
    {
        const auto mode = proc.getListenTempo();
        const float bpmSet = proc.getListenTempoBpm();
        juce::String tempo;
        switch (mode)
        {
            case CharmAudioProcessor::ListenTempo::adopted: tempo = juce::String (juce::roundToInt (bpmSet)) + " BPM"; break;
            case CharmAudioProcessor::ListenTempo::host:    tempo = "Host"; break;
            case CharmAudioProcessor::ListenTempo::none:    tempo = "Not found"; break;
        }

        auto& apvts = proc.getAPVTS();
        const auto now = [&apvts] (const char* id) { return apvts.getRawParameterValue (id)->load(); };
        const std::array<bool, kNumRows> changed {
            juce::roundToInt (now (ParamIDs::flavour)) != applied.flavour,
            std::abs (now (ParamIDs::magic) - applied.magic) > 0.005f,
            std::abs (now (ParamIDs::tone) - applied.tone) > 0.005f,
            std::abs (now (ParamIDs::duck) - applied.duck) > 0.005f,
            mode == CharmAudioProcessor::ListenTempo::adopted && std::abs (now (ParamIDs::bpm) - bpmSet) > 0.05f };

        if (tempo != rowValues[kNumRows - 1] || changed != rowChanged || mode != tempoMode)
        {
            rowValues[kNumRows - 1] = tempo;
            rowChanged = changed;
            tempoMode = mode;
            repaint (readoutArea.expanded (2.0f).getSmallestIntegerContainer());
        }
    }

    juce::String d;   // screen readers get the readout and the explanation too
    if (haveResult)
    {
        d << sourceTip << ".";
        for (int i = 0; i < kNumRows; ++i)
            d << " " << juce::String (kRows[i]).toLowerCase() << " " << rowValues[(size_t) i]
              << (rowChanged[(size_t) i] ? " (changed since)" : "") << ".";
        if (undoShowsRedo) d << " Undone.";
    }
    d << " " << message;
    if (d.trim() != getDescription())
        setDescription (d.trim());
}

void ListenPanel::rebuildMessageLayout()
{
    if (messageArea.isEmpty()) return;
    layoutWrapped (messageLayout, message, messageArea.getWidth(), messageArea.getHeight(), Theme::textDim);
}

void ListenPanel::updateUndoButton()
{
    // Enabled only while the most recent undo (or redo) step is the Listen result itself. After the key has
    // undone a Listen it offers Redo of that same step (even when the step below is an earlier Listen), until the
    // history changes some other way (header undo/redo, a knob edit, a new Listen).
    auto& um = proc.getUndoManager();
    const bool topIsListen = um.canUndo() && um.getUndoDescription() == "Listen";
    const bool redoIsListen = um.canRedo() && um.getRedoDescription() == "Listen";
    if (pillUndid && proc.getParamUndo().getSerial() != serialAfterPill) pillUndid = false;
    const bool wasRedo = undoShowsRedo;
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
    listenButton->setDetails (undoShowsRedo, proc.getListenFailure());
    if (wasRedo != undoShowsRedo)
        repaint (display.getSmallestIntegerContainer());   // the readout dims ("UNDONE") or comes back
}

void ListenPanel::disableUndoKey()
{
    undoButton->setButtonText ("Undo");
    undoButton->setTitle ("Undo Listen");
    undoButton->setTooltip ("Undoes a Listen result. Nothing to undo yet.");
    undoButton->setEnabled (false);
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
    Theme::panel (g, getLocalBounds().toFloat());

    g.setFont (Theme::label());
    g.setColour (Theme::textDim);
    g.drawText ("AUTO SET-UP", juce::Rectangle<float> (16.0f, 14.0f, 168.0f, 14.0f), juce::Justification::centredLeft, false);

    // the display: a recessed window
    g.setColour (Theme::bg0.withAlpha (0.6f));
    g.fillRoundedRectangle (display, 6.0f);
    g.setColour (Theme::line);
    g.drawRoundedRectangle (display.reduced (0.5f), 6.0f, 1.0f);
    g.fillRect (juce::Rectangle<float> (display.getX() + 12.0f, inputArea.getY() - 5.0f, display.getWidth() - 24.0f, 1.0f));
    g.fillRect (juce::Rectangle<float> (display.getX() + 12.0f, readoutArea.getY() - 5.0f, display.getWidth() - 24.0f, 1.0f));

    drawSource (g);
    drawInputMeter (g);
    drawReadout (g);
    if (message.isNotEmpty())
        messageLayout.draw (g, messageArea);
    else if (! haveResult && state != State::listening)
    {
        g.setFont (Theme::font (11.0f));
        g.setColour (Theme::textDim);
        g.drawFittedText ("Play the part you want to treat, then press LISTEN.", messageArea.toNearestInt(),
                          juce::Justification::topLeft, 3, 1.0f);
    }
}

/** SOURCE: one LED per class. Lit = detected; dim = no sure answer, only the closest guess (never bass or vocal on
    an unsure read: those are the guesses the analyser is most often wrong about on dense material). */
void ListenPanel::drawSource (juce::Graphics& g)
{
    g.setFont (Theme::caps (9.0f, 0.08f));
    g.setColour (Theme::textDim);
    g.drawText ("SOURCE", sourceArea.withHeight (11.0f), juce::Justification::centredLeft, false);

    int litIndex = -1;
    float lit = 0.0f;
    if (haveResult)
    {
        const bool sure = report.classConfidence >= charm::Analyzer::kSureEnough;
        const int cls = sure ? report.sourceClass
                             : ((report.bestGuess == charm::Analyzer::kDrums || report.bestGuess == charm::Analyzer::kKeysPad
                                 || report.bestGuess == charm::Analyzer::kGuitar) ? report.bestGuess : (int) charm::Analyzer::kFullMix);
        for (int i = 0; i < kNumSources; ++i)
            if (kSourceClass[i] == cls) litIndex = i;
        lit = sure ? 1.0f : 0.35f;
    }

    const float colW = sourceArea.getWidth() / (float) kNumSources;
    for (int i = 0; i < kNumSources; ++i)
    {
        const float cx = sourceArea.getX() + colW * ((float) i + 0.5f);
        Theme::led (g, { cx, sourceArea.getY() + 22.0f }, 6.0f, accent, i == litIndex ? lit : 0.0f);
        g.setFont (Theme::caps (8.5f, 0.02f));
        g.setColour (i == litIndex && lit >= 1.0f ? Theme::text : Theme::textDim);
        g.drawText (kSourceNames[i], juce::Rectangle<float> (cx - colW * 0.5f, sourceArea.getY() + 30.0f, colW, 12.0f),
                    juce::Justification::centred, false);
    }
}

/** INPUT: a signal LED (Listen's own threshold) and the sample peak. One row, so the panel has a single input meter
    (IN, in the bottom strip); this one answers "does audio reach CHARM", even while it is bypassed. */
void ListenPanel::drawInputMeter (juce::Graphics& g)
{
    const auto area = inputArea;
    Theme::led (g, { area.getX() + 3.0f, area.getCentreY() }, 6.0f, Theme::good, signalShown ? 1.0f : 0.0f);
    g.setFont (Theme::caps (9.0f, 0.08f));
    g.setColour (Theme::textDim);
    g.drawText ("INPUT", area.withTrimmedLeft (12.0f), juce::Justification::centredLeft, false);
    g.setFont (Theme::font (11.0f));
    g.setColour (inputShown > -90.0f ? Theme::text : Theme::textDim);
    g.drawText (inputShown > -90.0f ? juce::String (juce::roundToInt (inputShown)) + " dBFS peak" : juce::String ("no signal"),
                area, juce::Justification::centredRight, false);
}

/** SET BY LISTEN: the rows it set. A row whose control has moved since dims; after the Listen step is undone the
    whole set dims and says so. */
void ListenPanel::drawReadout (juce::Graphics& g)
{
    const auto head = readoutArea.withHeight (12.0f);
    g.setFont (Theme::caps (9.0f, 0.08f));
    g.setColour (Theme::textDim);
    g.drawText ("SET BY LISTEN", head, juce::Justification::centredLeft, false);
    if (haveResult && undoShowsRedo)
        g.drawText ("UNDONE", head, juce::Justification::centredRight, false);

    float y = readoutArea.getY() + 16.0f;
    for (int i = 0; i < kNumRows; ++i)
    {
        const auto r = juce::Rectangle<float> (readoutArea.getX(), y, readoutArea.getWidth(), 18.0f);
        g.setFont (Theme::caps (9.0f, 0.06f));
        g.setColour (Theme::textDim);
        g.drawText (kRows[i], r, juce::Justification::centredLeft, false);

        const bool current = haveResult && ! undoShowsRedo && ! rowChanged[(size_t) i];
        g.setFont (Theme::font (11.5f));
        g.setColour (current ? Theme::text : Theme::textFaint);
        g.drawText (haveResult ? rowValues[(size_t) i] : dash(), r, juce::Justification::centredRight, false);
        y += 18.0f;
    }
}
