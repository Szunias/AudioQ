#include "ModelPanel.h"
#include "Theme.h"
#include "../PluginProcessor.h"

#include <cmath>

namespace
{
    using State = GoboTelemetry::State;
    using Stage = OffsetFinder::Stage;

    constexpr int    kNumStates     = 7;
    constexpr double kFadeMs        = 150.0;    // state lamp cross-fade
    constexpr double kResetArmMs    = 3000.0;   // RESET waits this long for the confirm click
    constexpr double kFeedbackMs    = 1600.0;   // "Copied" / "Exported" on the button
    constexpr int    kTimerMs       = 100;
    constexpr float  kRemovedSeenDb = 0.05f;    // REMOVED shows a number once more than this was removed

    // Layout at 1x (324 x 410)
    constexpr int   kPadX = 14, kPadTop = 12, kGap = 8;
    constexpr int   kRemovedH = 64, kLampH = 30, kConfidenceH = 22;
    constexpr int   kLearnW = 120, kButtonH = 40;
    constexpr int   kCardPad = 10, kCardHeaderH = 22, kCardRowH = 17, kCardColumnGap = 12;
    constexpr int   kFindW = 92, kApplyW = 56, kOffsetRowH = 24, kBottomRowH = 26;
    constexpr float kCardCorner = 5.0f, kButtonCorner = 4.0f;
    constexpr float kLampDot = 10.0f, kLampTextIndent = 16.0f;

    //==============================================================================
    juce::String glyph (juce::juce_wchar c) { return juce::String::charToString (c); }
    const juce::String& minusSign() { static const juce::String s = glyph (0x2212); return s; }
    const juce::String& emDash()    { static const juce::String s = glyph (0x2014); return s; }
    const juce::String& ellipsis()  { static const juce::String s = glyph (0x2026); return s; }
    const juce::String& separator() { static const juce::String s = " " + glyph (0x00b7) + " "; return s; }
    const juce::String& atLeast()   { static const juce::String s = glyph (0x2265); return s; }
    const juce::String& atMost()    { static const juce::String s = glyph (0x2264); return s; }

    const juce::String& copyText()   { static const juce::String s ("Copy path report"); return s; }
    const juce::String& exportText() { static const juce::String s = "Export IR" + ellipsis(); return s; }

    float finiteOr (float v, float fallback) noexcept { return std::isfinite (v) ? v : fallback; }

    /** Tenths of a dB as an int (display precision). */
    int tenths (float db) noexcept
    {
        return juce::roundToInt (juce::jlimit (-999.0f, 999.0f, finiteOr (db, 0.0f)) * 10.0f);
    }

    /** Fixed decimals with a typographic minus; plus adds an explicit "+" to positive values. */
    juce::String fixed (double v, int decimals, bool plus = false)
    {
        if (! std::isfinite (v))
            return emDash();

        const double scale = std::pow (10.0, (double) decimals);
        const double r = std::round (v * scale) / scale;
        const auto magnitude = decimals > 0 ? juce::String (std::abs (r), decimals)
                                            : juce::String (juce::roundToInt (std::abs (r)));
        if (r < 0.0)
            return minusSign() + magnitude;

        return (plus && r > 0.0 ? "+" : "") + magnitude;
    }

    /** One decimal, without a trailing ".0": 8 s, 8.5 s. */
    juce::String compact (double v)
    {
        auto s = juce::String (v, 1);
        return s.endsWith (".0") ? s.dropLastCharacters (2) : s;
    }

    //==============================================================================
    const char* stateName (int s) noexcept
    {
        switch ((State) s)
        {
            case State::noReference: return "NO REFERENCE";
            case State::guard:       return "GUARD";
            case State::listening:   return "LISTENING";
            case State::learning:    return "LEARNING";
            case State::hold:        return "HOLD";
            case State::localSource: return "LOCAL SOURCE";
            case State::tracking:    return "TRACKING";
        }
        return "";
    }

    const char* stateExplanation (int s) noexcept
    {
        switch ((State) s)
        {
            case State::noReference: return "No sidechain: send the bleed source to it";
            case State::guard:       return "Output got louder: rolled back to a safe path";
            case State::listening:   return "Reference below the gate: nothing to learn";
            case State::learning:    return "Learning: let only the bleed play";
            case State::hold:        return "Path locked: steady removal, no adaptation";
            case State::localSource: return "Wanted source dominant: adaptation paused";
            case State::tracking:    return "Following the path as it changes";
        }
        return "";
    }

    const char* stateTooltip (int s) noexcept
    {
        switch ((State) s)
        {
            case State::noReference: return "GOBO needs the bleed source (beat, click, other mic) on its sidechain input, "
                                            "unprocessed and exactly as played.";
            case State::guard:       return "Never-worse protection: the output got louder than the input, so GOBO rolled "
                                            "back to the last good path. The state clears after 2 s.";
            case State::listening:   return "The reference is below REF GATE, so adaptation pauses. Subtraction continues.";
            case State::learning:    return "A Learn pass adapts fast and locks into HOLD as soon as the path is stable "
                                            "(or when the Learn cap is reached).";
            case State::hold:        return "The path is frozen and removal continues with it. Press HOLD to return to "
                                            "continuous tracking.";
            case State::localSource: return "The wanted source (singer, instrument) dominates the mic, so adaptation "
                                            "slows down to protect the model.";
            case State::tracking:    return "Continuous adaptation: the model follows small changes in the acoustic path.";
        }
        return "";
    }

    juce::Colour lampColour (int s) noexcept
    {
        switch ((State) s)
        {
            case State::noReference: return theme::warn;
            case State::guard:       return theme::warn;
            case State::listening:   return theme::textFaint;
            case State::learning:    return theme::amber;
            case State::hold:        return theme::cyan;
            case State::localSource: return theme::textDim;
            case State::tracking:    return theme::cyan;
        }
        return theme::textFaint;
    }

    const char* cellLabel (int cell) noexcept
    {
        static constexpr const char* labels[] = { "Delay", "Distance", "Polarity", "Peak gain", "Energy gain",
                                                  "RT60", "Bleed/source", "Reference", "L/R coherence" };
        return juce::isPositiveAndBelow (cell, (int) std::size (labels)) ? labels[cell] : "";
    }

    const char* cellTooltip (int cell) noexcept
    {
        static constexpr const char* tips[] = {
            "Arrival of the direct bleed path relative to the reference (Ref Offset included), in ms and samples.",
            "Delay x speed of sound: the acoustic distance plus any system latency in the reference path.",
            "Sign of the direct path. Inverted usually means a polarity flip in the wiring, the speaker or the mic.",
            "Level of the direct-path tap: how loud the bleed arrives relative to the reference.",
            "Broadband gain of the whole path, direct sound plus room.",
            "Room decay time estimated from the learned tail (Schroeder backward integration).",
            "Modelled bleed against the wanted source at the mic, over 3 s. Positive: the bleed is louder.",
            "Reference mode in effect: Mono (mono sidechain or L+R sum) or Dual (separate L and R paths).",
            "C_LR: coherence between the sidechain channels. Auto switches to Dual when it stays below 0.90, "
            "or when the channels are mostly out of phase (their mono sum would cancel)."
        };
        return juce::isPositiveAndBelow (cell, (int) std::size (tips)) ? tips[cell] : "";
    }

    //==============================================================================
    float baselineIn (juce::Rectangle<float> row, const juce::Font& f) noexcept
    {
        return row.getY() + (row.getHeight() - f.getHeight()) * 0.5f + f.getAscent();
    }

    /** Draws text from x on a baseline; returns the x where it ends. */
    float drawRun (juce::Graphics& g, const juce::String& text, const juce::Font& font, juce::Colour colour,
                   float x, float baseline)
    {
        g.setColour (colour);
        juce::GlyphArrangement ga;
        ga.addLineOfText (font, text, x, baseline);
        ga.draw (g);
        return x + juce::GlyphArrangement::getStringWidth (font, text);
    }

    /** A line of prose with numerals in the tabular face. */
    struct Run { juce::String text; bool numeric = false; };

    void drawLine (juce::Graphics& g, juce::Rectangle<float> row, std::initializer_list<Run> runs,
                   float size, juce::Colour colour)
    {
        const auto prose = theme::ui (size), digits = theme::mono (size - 0.5f);
        const float baseline = baselineIn (row, prose);
        float x = row.getX();
        for (const auto& run : runs)
            x = drawRun (g, run.text, run.numeric ? digits : prose, colour, x, baseline);
    }

    juce::Rectangle<float> confidenceBarIn (juce::Rectangle<int> area) noexcept
    {
        return { (float) area.getX(), (float) area.getY() + 16.0f, (float) area.getWidth(), 4.0f };
    }

    juce::Rectangle<float> cardHeaderIn (juce::Rectangle<int> card) noexcept
    {
        return card.reduced (kCardPad, 0).withHeight (kCardHeaderH).toFloat().withTrimmedTop (2.0f);
    }
}

//==============================================================================
/** LEARN: 120 x 40, a progress ring on the left (amber arc = learnProgress), caption below the label. */
class ModelPanel::LearnButton final : public juce::Button
{
public:
    LearnButton() : juce::Button ("Learn") {}

    void setState (bool isActive, float progress, const juce::String& captionText)
    {
        const int permille = juce::roundToInt (juce::jlimit (0.0f, 1.0f, finiteOr (progress, 0.0f)) * 1000.0f);
        if (isActive == active && permille == progressPermille && captionText == caption)
            return;

        active = isActive;
        progressPermille = permille;
        caption = captionText;
        repaint();
    }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const bool enabled = isEnabled();
        const float alpha = enabled ? 1.0f : 0.45f;
        const auto r = getLocalBounds().toFloat().reduced (0.5f);

        auto fill = theme::raised;
        if (over && enabled) fill = fill.brighter (0.06f);
        if (down)            fill = fill.darker (0.12f);
        if (active)          fill = fill.interpolatedWith (theme::amber, 0.08f);
        g.setColour (fill.withMultipliedAlpha (alpha));
        g.fillRoundedRectangle (r, kButtonCorner);
        g.setColour (theme::amber.withAlpha ((active ? 0.9f : 0.5f) * alpha));
        g.drawRoundedRectangle (r, kButtonCorner, 1.0f);

        // Ring: track, then the amber arc clockwise from 12 o'clock; idle shows a centre dot instead
        const juce::Point<float> centre (r.getX() + 21.0f, r.getCentreY());
        constexpr float radius = 8.0f, stroke = 2.0f;
        constexpr float twoPi = juce::MathConstants<float>::twoPi;

        juce::Path ring;
        ring.addCentredArc (centre.x, centre.y, radius, radius, 0.0f, 0.0f, twoPi, true);
        g.setColour (theme::lineStrong.withMultipliedAlpha (alpha));
        g.strokePath (ring, juce::PathStrokeType (stroke));

        g.setColour (theme::amber.withMultipliedAlpha (alpha));
        if (! active)
        {
            g.fillEllipse (juce::Rectangle<float> (5.0f, 5.0f).withCentre (centre));
        }
        else if (progressPermille > 0)
        {
            juce::Path arc;
            arc.addCentredArc (centre.x, centre.y, radius, radius, 0.0f, 0.0f, twoPi * (float) progressPermille / 1000.0f, true);
            g.strokePath (arc, juce::PathStrokeType (stroke, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }

        // Label and caption
        const auto textArea = r.withTrimmedLeft (38.0f).withTrimmedRight (6.0f);
        g.setColour (theme::text.withMultipliedAlpha (alpha));
        g.setFont (theme::ui (13.0f, true).withExtraKerningFactor (0.06f));
        g.drawText ("LEARN", textArea.withY (r.getY() + 5.0f).withHeight (17.0f), juce::Justification::centredLeft, false);

        const auto captionRow = textArea.withY (r.getY() + 22.0f).withHeight (12.0f);
        g.setColour ((active ? theme::amber : theme::textDim).withMultipliedAlpha (alpha));
        g.setFont (active ? theme::mono (10.5f) : theme::ui (10.5f));
        g.drawText (caption, captionRow, juce::Justification::centredLeft, false);

        if (hasKeyboardFocus (true))
        {
            g.setColour (theme::amber.withAlpha (0.7f));
            g.drawRoundedRectangle (r.reduced (1.5f), kButtonCorner, 1.0f);
        }
    }

private:
    bool active = false;
    int progressPermille = 0;
    juce::String caption;
};

//==============================================================================
bool ModelPanel::OffsetView::operator== (const OffsetView& o) const noexcept
{
    return stage == o.stage && requested == o.requested && automatic == o.automatic && applied == o.applied
        && captured == o.captured && lag == o.lag && psr == o.psr && refOffset == o.refOffset && lookahead == o.lookahead;
}

//==============================================================================
ModelPanel::ModelPanel (GoboAudioProcessor& p)
    : processor (p),
      learnButton (std::make_unique<LearnButton>())
{
    auto& apvts = processor.getAPVTS();
    learnTimeParam = apvts.getRawParameterValue (ids::learnTime);
    refOffsetParam = apvts.getRawParameterValue (ids::refOffset);
    lookaheadParam = apvts.getRawParameterValue (ids::lookahead);

    const auto setUp = [this] (juce::Button& b, const juce::String& text, const juce::String& title, const juce::String& description)
    {
        b.setButtonText (text);
        b.setTitle (title);
        b.setDescription (description);
        b.setTooltip (description);
        b.setMouseClickGrabsKeyboardFocus (false);
        b.getProperties().set ("corner", (double) kButtonCorner);   // read by the LookAndFeel
        addAndMakeVisible (b);
    };

    setUp (*learnButton, "LEARN", "Learn",
           "Learn the bleed path fast. Press while only the bleed plays (count-in, intro); GOBO locks the path "
           "into HOLD once it is stable. Press again to restart.");
    learnButton->onClick = [this] { processor.startLearn(); };

    holdButton.setToggleable (true);
    // engaged: a lit key (dim cyan face, cyan legend) rather than a solid slab; the state lamp above says HOLD too
    holdButton.setColour (juce::TextButton::buttonOnColourId, theme::cyan.interpolatedWith (theme::raised, 0.8f));
    holdButton.setColour (juce::TextButton::textColourOnId, theme::cyan);
    setUp (holdButton, "HOLD", "Hold", "Freeze the learned path: steady removal, no adaptation. Off returns to continuous tracking.");
    holdButton.onClick = [this] { processor.setHold (! holdEngaged); };

    setUp (resetButton, "RESET", "Reset path", "Forget the learned path. Click again within 3 s to confirm.");
    resetButton.onClick = [this]
    {
        if (! resetArmed)
        {
            armReset (true);
            return;
        }

        armReset (false);
        processor.resetPath();
        removedSeen = false;
        shownValues.removedValid = false;
        repaint (removedArea);
    };

    setUp (findButton, "Find offset", "Find offset",
           "Measure a gross offset between the reference and the bleed (DAW record offset, late routing), up to 500 ms. "
           "Needs about 6 s of the reference playing.");
    findButton.onClick = [this]
    {
        const auto stage = processor.getOffsetStatus().stage;
        if (offsetRequested || stage == Stage::capturing || stage == Stage::analysing)
        {
            processor.cancelOffsetSearch();
            offsetRequested = false;
        }
        else
        {
            processor.startOffsetSearch();
            offsetRequested = true;
            offsetApplied = false;
        }
        pollOffsetStatus();
    };

    applyButton.setColour (juce::TextButton::buttonColourId, theme::amber);
    applyButton.setColour (juce::TextButton::textColourOffId, theme::plotBg);
    setUp (applyButton, "Apply", "Apply offset", "Apply the found offset to Ref Offset (or Lookahead when the reference arrives late).");
    applyButton.setVisible (false);
    applyButton.onClick = [this]
    {
        processor.applyFoundOffset();
        offsetApplied = true;
        pollOffsetStatus();
    };

    setUp (copyButton, copyText(), "Copy path report", "Copy a one-line report of the learned path to the clipboard.");
    copyButton.onClick = [this] { copyReport(); };

    setUp (exportButton, exportText(), "Export impulse response",
           "Save the learned path as a 32-bit float WAV impulse response (one channel per reference).");
    exportButton.onClick = [this] { chooseExportFile(); };

    if (auto* mode = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (ids::adaptMode)))
    {
        modeAttachment = std::make_unique<juce::ParameterAttachment> (*mode,
            [this] (float v) { adaptModeChanged (juce::roundToInt (v)); }, nullptr);
        modeAttachment->sendInitialUpdate();
    }

    setTitle ("Model");
    setDescription ("How much bleed GOBO removes, the engine state, the learned path and its tools.");

    learnButton->setState (false, 0.0f, "up to " + compact (learnTimeParam != nullptr ? learnTimeParam->load() : 8.0f) + " s");
    pollOffsetStatus();
    updateEnablement();
}

ModelPanel::~ModelPanel()
{
    stopTimer();
}

//==============================================================================
// Data in

void ModelPanel::setTelemetry (const GoboTelemetry& t)
{
    Readouts n;
    n.published    = t.frameCounter != 0;
    n.refConnected = t.refConnected;

    if (! n.published || ! n.refConnected)
        removedSeen = false;
    else if (finiteOr (t.removedTotalDb, 0.0f) > kRemovedSeenDb)
        removedSeen = true;

    n.removedValid  = removedSeen;
    n.removed       = tenths (t.removedTotalDb);
    n.linear        = tenths (t.removedLinearDb);
    n.residual      = tenths (t.removedResidualDb);
    n.state         = juce::jlimit (0, kNumStates - 1, (int) t.state);
    n.bypassed      = t.bypassed;
    n.rollbacks     = juce::jmax (0, t.guardCount);
    n.confidence    = n.published && n.refConnected
                        ? juce::roundToInt (juce::jlimit (0.0f, 1.0f, finiteOr (t.confidence, 0.0f)) * 100.0f) : -1;
    n.bleedToSource = tenths (t.bleedToSourceDb);
    n.refMode       = t.refModeInEffect == 1 ? 1 : 0;
    n.coherence     = juce::roundToInt (juce::jlimit (0.0f, 1.0f, finiteOr (t.refCoherence, 1.0f)) * 100.0f);
    n.sampleRate    = std::isfinite (t.sampleRate) && t.sampleRate > 1000.0 ? juce::roundToInt (t.sampleRate) : 48000;

    const auto& o = shownValues;
    const double now = juce::Time::getMillisecondCounterHiRes();

    if (n.removedValid != o.removedValid || n.removed != o.removed || n.linear != o.linear
        || n.residual != o.residual || n.bypassed != o.bypassed)
        repaint (removedArea);

    if (n.state != o.state)
    {
        lampFrom = o.state;
        lampChangedMs = now;
    }

    // During the fade the lamp repaints every tick; one extra tick lands exactly on the final colour
    if (n.state != o.state || n.bypassed != o.bypassed || n.rollbacks != o.rollbacks
        || now - lampChangedMs < kFadeMs + 40.0)
        repaint (lampArea);

    if (n.confidence != o.confidence)
        repaint (confidenceArea);

    if (n.published != o.published || n.refConnected != o.refConnected || n.bleedToSource != o.bleedToSource
        || n.refMode != o.refMode || n.coherence != o.coherence || n.sampleRate != o.sampleRate)
        repaint (cardArea);

    shownValues = n;

    updateLearnButton (t);
    updateEnablement();
    pollOffsetStatus();
}

void ModelPanel::setPathAnalysis (const PathAnalysis& a)
{
    // Compare at display precision: the editor hands over every new snapshot
    const auto signature = [] (const PathAnalysis& x)
    {
        return std::array<int, 10> { x.valid ? 1 : 0, juce::roundToInt (x.delayMs * 100.0), juce::roundToInt (x.distanceM * 100.0),
                                     x.inverted ? 1 : 0, juce::roundToInt (x.peakDb * 10.0), juce::roundToInt (x.gainDb * 10.0),
                                     juce::roundToInt (x.rt60 * 100.0), x.startsBeforeWindow ? 1 : 0, x.unclear ? 1 : 0,
                                     juce::roundToInt (x.clarityDb) };
    };

    const bool changed = signature (a) != signature (path);
    path = a;

    if (changed)
    {
        repaint (cardArea);
        updateEnablement();
    }
}

void ModelPanel::adaptModeChanged (int mode)
{
    adaptMode = mode;
    holdEngaged = mode == GoboParams::hold;
    holdButton.setToggleState (holdEngaged, juce::dontSendNotification);
}

void ModelPanel::updateLearnButton (const GoboTelemetry& t)
{
    const bool active = adaptMode == GoboParams::learn || t.state == State::learning;
    const float progress = finiteOr (t.learnProgress, 0.0f);

    const auto caption = active ? juce::String (juce::roundToInt (juce::jlimit (0.0f, 1.0f, progress) * 100.0f)) + " %"
                                : "up to " + compact (learnTimeParam != nullptr ? learnTimeParam->load() : 8.0f) + " s";
    learnButton->setState (active, progress, caption);
}

void ModelPanel::updateEnablement()
{
    const bool reference = shownValues.refConnected || processor.isSidechainConnected();
    const bool searching = offsetRequested || offsetView.stage == Stage::capturing || offsetView.stage == Stage::analysing;

    learnButton->setEnabled (reference);
    findButton.setEnabled (reference || searching);
    copyButton.setEnabled (path.valid);
    exportButton.setEnabled (path.valid);
}

//==============================================================================
// Offset finder

void ModelPanel::pollOffsetStatus()
{
    const auto st = processor.getOffsetStatus();

    if (st.stage == Stage::capturing || st.stage == Stage::analysing)
        offsetRequested = false;    // the audio thread picked the request up
    if (st.stage != Stage::found)
        offsetApplied = false;

    OffsetView v;
    v.stage     = st.stage;
    v.requested = offsetRequested;
    v.automatic = processor.wasOffsetSearchAutomatic();
    v.applied   = offsetApplied;
    v.captured  = juce::roundToInt (juce::jlimit (0.0, 1.0, (double) finiteOr (st.progress, 0.0f)) * OffsetFinder::kCaptureSeconds * 10.0);
    v.lag       = std::isfinite (st.lagMs) ? juce::roundToInt (juce::jlimit (-1000.0, 1000.0, st.lagMs) * 100.0) : 0;
    v.psr       = std::isfinite (st.psrDb) ? juce::roundToInt (juce::jlimit (-200.0, 200.0, st.psrDb)) : 0;

    if (v.applied)
    {
        v.refOffset = refOffsetParam != nullptr ? juce::roundToInt (refOffsetParam->load() * 100.0f) : 0;
        v.lookahead = lookaheadParam != nullptr ? juce::roundToInt (lookaheadParam->load()) : 0;
    }

    if (v == offsetView)
        return;

    offsetView = v;
    updateOffsetControls();
    repaint (offsetStatusArea);
}

void ModelPanel::updateOffsetControls()
{
    const bool searching = offsetView.requested || offsetView.stage == Stage::capturing || offsetView.stage == Stage::analysing;
    findButton.setButtonText (searching ? "Cancel" : "Find offset");
    findButton.setTitle (searching ? "Cancel offset search" : "Find offset");
    applyButton.setVisible (offsetView.stage == Stage::found && ! offsetView.applied && ! offsetView.requested);
    updateEnablement();
}

//==============================================================================
// Buttons with feedback

void ModelPanel::armReset (bool shouldArm)
{
    resetArmed = shouldArm;

    if (shouldArm)
    {
        resetButton.setButtonText ("Confirm?");
        resetButton.setTitle ("Confirm reset");
        resetButton.setColour (juce::TextButton::buttonColourId, theme::text);
        resetButton.setColour (juce::TextButton::textColourOffId, theme::plotBg);
        resetDeadlineMs = juce::Time::getMillisecondCounterHiRes() + kResetArmMs;
        startTimer (kTimerMs);
    }
    else
    {
        resetButton.setButtonText ("RESET");
        resetButton.setTitle ("Reset path");
        resetButton.removeColour (juce::TextButton::buttonColourId);
        resetButton.removeColour (juce::TextButton::textColourOffId);
    }
}

void ModelPanel::copyReport()
{
    juce::SystemClipboard::copyTextToClipboard (processor.makePathReport());
    copyButton.setButtonText ("Copied");
    copyDeadlineMs = juce::Time::getMillisecondCounterHiRes() + kFeedbackMs;
    startTimer (kTimerMs);
}

void ModelPanel::chooseExportFile()
{
    const auto start = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("GOBO path.wav");
    chooser = std::make_unique<juce::FileChooser> ("Export the learned path as a WAV impulse response", start, "*.wav");

    const int chooserFlags = juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles
                           | juce::FileBrowserComponent::warnAboutOverwriting;

    chooser->launchAsync (chooserFlags, [safe = juce::Component::SafePointer<ModelPanel> (this)] (const juce::FileChooser& fc)
    {
        auto file = fc.getResult();
        if (safe == nullptr || file.getFullPathName().isEmpty())
            return;

        if (! file.hasFileExtension ("wav"))
            file = file.withFileExtension ("wav");

        safe->showExportResult (safe->processor.exportImpulseResponse (file));
    });
}

void ModelPanel::showExportResult (bool ok)
{
    exportButton.setButtonText (ok ? "Exported" : "Export failed");
    exportDeadlineMs = juce::Time::getMillisecondCounterHiRes() + kFeedbackMs;
    startTimer (kTimerMs);
}

void ModelPanel::timerCallback()
{
    const double now = juce::Time::getMillisecondCounterHiRes();

    if (resetArmed && now >= resetDeadlineMs)
        armReset (false);

    if (copyDeadlineMs > 0.0 && now >= copyDeadlineMs)
    {
        copyDeadlineMs = 0.0;
        copyButton.setButtonText (copyText());
    }

    if (exportDeadlineMs > 0.0 && now >= exportDeadlineMs)
    {
        exportDeadlineMs = 0.0;
        exportButton.setButtonText (exportText());
    }

    if (! resetArmed && copyDeadlineMs <= 0.0 && exportDeadlineMs <= 0.0)
        stopTimer();
}

//==============================================================================
// Layout

void ModelPanel::resized()
{
    auto r = getLocalBounds().reduced (kPadX, 0);
    r.removeFromTop (kPadTop);

    removedArea = r.removeFromTop (kRemovedH);
    separatorY1 = r.getY() + 7;
    r.removeFromTop (14);
    lampArea = r.removeFromTop (kLampH);
    r.removeFromTop (6);
    confidenceArea = r.removeFromTop (kConfidenceH);
    separatorY2 = r.getY() + 9;
    r.removeFromTop (18);

    auto buttons = r.removeFromTop (kButtonH);
    learnButton->setBounds (buttons.removeFromLeft (kLearnW));
    buttons.removeFromLeft (kGap);
    holdButton.setBounds (buttons.removeFromLeft ((buttons.getWidth() - kGap) / 2));
    buttons.removeFromLeft (kGap);
    resetButton.setBounds (buttons);

    r.removeFromTop (10);
    cardArea = r.removeFromTop (kCardHeaderH + 5 * kCardRowH + 6);
    {
        auto inner = cardArea.reduced (kCardPad, 0);
        inner.removeFromTop (kCardHeaderH);
        const int half = (inner.getWidth() - kCardColumnGap) / 2;

        cellAreas[(size_t) delayCell] = inner.removeFromTop (kCardRowH);
        for (size_t row = 0; row < 4; ++row)
        {
            auto line = inner.removeFromTop (kCardRowH);
            cellAreas[1 + row * 2] = line.removeFromLeft (half);
            cellAreas[2 + row * 2] = line.removeFromRight (half);
        }
    }

    r.removeFromTop (kGap);
    auto offsetRow = r.removeFromTop (kOffsetRowH);
    findButton.setBounds (offsetRow.removeFromLeft (kFindW));
    offsetRow.removeFromLeft (kGap);
    applyButton.setBounds (offsetRow.getRight() - kApplyW, offsetRow.getY(), kApplyW, offsetRow.getHeight());
    offsetStatusArea = offsetRow;

    r.removeFromTop (10);
    auto bottom = r.removeFromTop (kBottomRowH);
    copyButton.setBounds (bottom.removeFromLeft ((bottom.getWidth() - kGap) / 2));
    bottom.removeFromLeft (kGap);
    exportButton.setBounds (bottom);

    background = {};
}

//==============================================================================
// Drawing

void ModelPanel::rebuildBackground (float scale)
{
    const int w = juce::jmax (1, juce::roundToInt ((float) getWidth() * scale));
    const int h = juce::jmax (1, juce::roundToInt ((float) getHeight() * scale));

    background = juce::Image (juce::Image::ARGB, w, h, true);
    backgroundScale = scale;

    juce::Graphics g (background);
    g.addTransform (juce::AffineTransform::scale ((float) w / (float) getWidth(), (float) h / (float) getHeight()));
    renderBackground (g, scale);
}

void ModelPanel::renderBackground (juce::Graphics& g, float scale) const
{
    const auto snap = [scale] (float v) { return std::round (v * scale) / scale; };
    const float px = juce::jmax (1.0f, std::round (scale)) / scale;

    theme::drawPanel (g, getLocalBounds().toFloat());
    theme::drawSectionLabel (g, "Removed", removedArea.withHeight (14));

    g.setColour (theme::hairline);
    for (const int y : { separatorY1, separatorY2 })
        g.fillRect (juce::Rectangle<float> ((float) kPadX, snap ((float) y), (float) (getWidth() - 2 * kPadX), px));

    // Confidence label and bar track
    g.setColour (theme::textDim);
    g.setFont (theme::ui (11.0f));
    g.drawText ("Confidence", confidenceArea.withHeight (12), juce::Justification::centredLeft, false);
    g.setColour (theme::hairline);
    g.fillRoundedRectangle (confidenceBarIn (confidenceArea), 2.0f);

    // Path card: frame, header, cell labels
    const auto card = cardArea.toFloat();
    g.setColour (theme::raised);
    g.fillRoundedRectangle (card, kCardCorner);
    g.setColour (theme::hairline);
    g.drawRoundedRectangle (card.reduced (0.5f), kCardCorner, 1.0f);
    theme::drawSectionLabel (g, "Learned path", cardHeaderIn (cardArea).toNearestInt());

    g.setColour (theme::textDim);
    g.setFont (theme::ui (11.0f));
    for (size_t i = 0; i < cellAreas.size(); ++i)
        g.drawText (cellLabel ((int) i), cellAreas[i], juce::Justification::centredLeft, false);
}

void ModelPanel::drawRemoved (juce::Graphics& g) const
{
    const auto area = removedArea.toFloat();
    const auto readoutRow = area.withTrimmedTop (14.0f).withHeight (36.0f);
    const auto subRow = area.withTrimmedTop (50.0f).withHeight (14.0f);
    const auto& v = shownValues;

    // Hero readout: removal shown as attenuation, "−27.4 dB"
    const auto big = theme::mono (34.0f);
    const float baseline = baselineIn (readoutRow, big);
    if (v.removedValid)
    {
        const float x = drawRun (g, fixed (-v.removed / 10.0, 1), big, v.bypassed ? theme::textDim : theme::text,
                                 area.getX(), baseline);
        drawRun (g, "dB", theme::ui (15.0f), theme::textDim, x + 5.0f, baseline);
    }
    else
    {
        drawRun (g, emDash(), big, theme::textFaint, area.getX(), baseline);
    }

    // Split: linear canceller and residual stage
    const auto label = theme::ui (11.0f), digits = theme::mono (11.0f);
    const float sub = baselineIn (subRow, digits);
    const auto value = [&] (int t, float x)
    {
        if (! v.removedValid)
            return drawRun (g, emDash(), digits, theme::textFaint, x, sub);

        return drawRun (g, " dB", label, theme::textDim, drawRun (g, fixed (t / 10.0, 1), digits, theme::text, x, sub), sub);
    };

    float x = drawRun (g, "linear ", label, theme::textDim, subRow.getX(), sub);
    x = value (v.linear, x);
    x = drawRun (g, separator(), label, theme::textFaint, x, sub);
    x = drawRun (g, "residual ", label, theme::textDim, x, sub);
    value (v.residual, x);
}

float ModelPanel::lampFade() const noexcept
{
    return (float) juce::jlimit (0.0, 1.0, (juce::Time::getMillisecondCounterHiRes() - lampChangedMs) / kFadeMs);
}

void ModelPanel::drawLamp (juce::Graphics& g) const
{
    const auto area = lampArea.toFloat();
    const auto top = area.withHeight (15.0f);
    const auto bottom = area.withTrimmedTop (15.0f);
    const auto& v = shownValues;
    const float k = lampFade();

    g.setColour (lampColour (lampFrom).interpolatedWith (lampColour (v.state), k));
    g.fillEllipse (top.getX(), top.getCentreY() - kLampDot * 0.5f, kLampDot, kLampDot);

    const float textX = top.getX() + kLampTextIndent;
    g.setColour (theme::text.withAlpha (0.35f + 0.65f * k));
    g.setFont (theme::ui (12.0f, true).withExtraKerningFactor (0.06f));
    g.drawText (stateName (v.state), top.withLeft (textX), juce::Justification::centredLeft, false);

    // Guard rollbacks since load, right-aligned
    if (v.rollbacks > 0)
    {
        const auto digits = theme::mono (10.5f), prose = theme::ui (10.5f);
        const juce::String count (v.rollbacks), word (v.rollbacks == 1 ? " rollback" : " rollbacks");
        const float w = juce::GlyphArrangement::getStringWidth (digits, count) + juce::GlyphArrangement::getStringWidth (prose, word);
        const float baseline = baselineIn (top, prose);
        const float x = drawRun (g, count, digits, theme::textDim, top.getRight() - w, baseline);
        drawRun (g, word, prose, theme::textDim, x, baseline);
    }

    g.setColour (theme::textDim);
    g.setFont (theme::ui (11.0f));
    g.drawText (v.bypassed ? "Bypassed: the output is the dry input" : stateExplanation (v.state),
                bottom.withLeft (textX), juce::Justification::centredLeft, true);
}

void ModelPanel::drawConfidence (juce::Graphics& g) const
{
    const int c = shownValues.confidence;
    const auto row = confidenceArea.withHeight (12).toFloat();

    g.setColour (c >= 0 ? theme::text : theme::textFaint);
    g.setFont (theme::mono (12.0f));
    g.drawText (c >= 0 ? juce::String (c) + " %" : emDash(), row, juce::Justification::centredRight, false);

    if (c > 0)
    {
        const auto bar = confidenceBarIn (confidenceArea);
        g.setColour (theme::amber);
        g.fillRoundedRectangle (bar.withWidth (juce::jmax (bar.getHeight(), bar.getWidth() * (float) c / 100.0f)), 2.0f);
    }
}

juce::String ModelPanel::cellValue (Cell cell) const
{
    const bool havePath = path.valid;
    const bool haveRef = shownValues.published && shownValues.refConnected;

    switch (cell)
    {
        case delayCell:
            return havePath ? fixed (path.delayMs, 2) + " ms" + separator()
                                + fixed (path.delayMs * 0.001 * shownValues.sampleRate, 0) + " smp"
                            : emDash();
        case distanceCell:  return havePath ? fixed (path.distanceM, path.distanceM >= 10.0 ? 1 : 2) + " m" : emDash();
        case polarityCell:  return havePath ? (path.inverted ? minusSign() + " inverted" : juce::String ("+ normal")) : emDash();
        case peakCell:      return havePath ? fixed (path.peakDb, 1) + " dB" : emDash();
        case energyCell:    return havePath ? fixed (path.gainDb, 1) + " dB" : emDash();
        case rt60Cell:      return havePath && path.rt60 > 0.0 ? fixed (path.rt60, 2) + " s" : emDash();
        case ratioCell:
            if (! (havePath && haveRef))
                return emDash();
            // the engine clamps the ratio to +-60 dB: at the clamp it only says "at least"
            if (std::abs (shownValues.bleedToSource) >= 600)
                return (shownValues.bleedToSource > 0 ? atLeast() + " 60" : atMost() + " " + minusSign() + "60") + " dB";
            return fixed (shownValues.bleedToSource / 10.0, 1, true) + " dB";
        case refModeCell:   return haveRef ? juce::String (shownValues.refMode == 1 ? "Dual" : "Mono") : emDash();
        case coherenceCell: return haveRef ? fixed (shownValues.coherence / 100.0, 2) : emDash();
        case numCells:      break;
    }
    return {};
}

void ModelPanel::drawCard (juce::Graphics& g) const
{
    // Header status, right-aligned
    const auto header = cardHeaderIn (cardArea);
    const auto prose = theme::ui (10.5f);
    const float baseline = baselineIn (header, prose);

    if (path.valid && ! path.startsBeforeWindow && ! path.unclear)
    {
        const auto digits = theme::mono (10.0f);
        const juce::String word ("clarity "), value (fixed (path.clarityDb, 0)), unit (" dB");
        const float w = juce::GlyphArrangement::getStringWidth (prose, word) + juce::GlyphArrangement::getStringWidth (digits, value)
                      + juce::GlyphArrangement::getStringWidth (prose, unit);
        float x = drawRun (g, word, prose, theme::textDim, header.getRight() - w, baseline);
        x = drawRun (g, value, digits, theme::textDim, x, baseline);
        drawRun (g, unit, prose, theme::textDim, x, baseline);
    }
    else
    {
        const juce::String status (! path.valid ? "not learned yet"
                                   : path.startsBeforeWindow ? "reference arrives late" : "no clear direct path");
        g.setColour (path.valid ? theme::textDim : theme::textFaint);
        g.setFont (prose);
        g.drawText (status, header, juce::Justification::centredRight, false);
    }

    // Values
    const auto font = theme::mono (13.0f);
    g.setFont (font);
    for (size_t i = 0; i < cellAreas.size(); ++i)
    {
        const auto text = cellValue ((Cell) i);
        g.setColour (text == emDash() ? theme::textFaint : theme::text);
        g.drawText (text, cellAreas[i], juce::Justification::centredRight, false);
    }
}

void ModelPanel::drawOffsetStatus (juce::Graphics& g) const
{
    auto area = offsetStatusArea.toFloat();
    if (applyButton.isVisible())
        area.setRight ((float) applyButton.getX() - 6.0f);

    juce::Graphics::ScopedSaveState saved (g);
    g.reduceClipRegion (area.getSmallestIntegerContainer());

    const auto line1 = area.withHeight (area.getHeight() * 0.5f + 1.0f);
    const auto line2 = area.withTrimmedTop (area.getHeight() * 0.5f);
    const auto main = [&] (std::initializer_list<Run> runs) { drawLine (g, line1, runs, 11.5f, theme::text); };
    const auto note = [&] (std::initializer_list<Run> runs) { drawLine (g, line2, runs, 10.5f, theme::textDim); };
    const auto& o = offsetView;

    if (o.requested)
    {
        main ({ { "Starting" + ellipsis() } });
        note ({ { "Waits for the audio to run" } });
        return;
    }

    switch (o.stage)
    {
        case Stage::idle:
            main ({ { "Reference alignment" } });
            note ({ { "Finds offsets up to " }, { "500", true }, { " ms" } });
            break;

        case Stage::capturing:
            main ({ { "Capturing " }, { fixed (o.captured / 10.0, 1) + "/" + fixed (OffsetFinder::kCaptureSeconds, 1), true }, { " s" } });
            note ({ { o.automatic ? "Auto-check: path looks misaligned" : "Keep the reference playing" } });
            break;

        case Stage::analysing:
            main ({ { "Analysing" + ellipsis() } });
            note ({ { "Correlating mic and reference" } });
            break;

        case Stage::found:
            if (o.applied)
            {
                main ({ { "Ref offset " }, { fixed (o.refOffset / 100.0, 2), true }, { " ms" } });
                note ({ { "Applied" + separator() + "lookahead " }, { fixed (GoboParams::lookaheadMs (o.lookahead), 0), true }, { " ms" } });
            }
            else
            {
                main ({ { "Found " }, { fixed (o.lag / 100.0, 2, true), true }, { " ms" } });
                note ({ { "PSR " }, { juce::String (o.psr), true }, { " dB" + (o.automatic ? separator() + "auto-check" : juce::String()) } });
            }
            break;

        case Stage::notFound:
            main ({ { "No clear offset" } });
            note ({ { "Is the reference what was played?" } });
            break;
    }
}

void ModelPanel::paint (juce::Graphics& g)
{
    if (getWidth() <= 0 || getHeight() <= 0)
        return;

    // The editor scales the whole UI with a transform: render the static layer at the physical scale
    const float scale = juce::jlimit (0.5f, 8.0f, g.getInternalContext().getPhysicalPixelScaleFactor());
    if (background.isNull() || ! juce::approximatelyEqual (scale, backgroundScale))
        rebuildBackground (scale);

    g.drawImageTransformed (background, juce::AffineTransform::scale ((float) getWidth()  / (float) background.getWidth(),
                                                                      (float) getHeight() / (float) background.getHeight()));

    if (g.clipRegionIntersects (removedArea))      drawRemoved (g);
    if (g.clipRegionIntersects (lampArea))         drawLamp (g);
    if (g.clipRegionIntersects (confidenceArea))   drawConfidence (g);
    if (g.clipRegionIntersects (cardArea))         drawCard (g);
    if (g.clipRegionIntersects (offsetStatusArea)) drawOffsetStatus (g);
}

//==============================================================================
// Tooltips and accessibility

juce::String ModelPanel::getTooltip()
{
    const auto p = getMouseXYRelative();

    if (removedArea.contains (p))
        return "How much bleed GOBO removes right now, measured while the bleed dominates the mic. "
               "Linear: the adaptive filter. Residual: the spectral clean-up stage on top.";

    if (lampArea.contains (p))
        return stateTooltip (shownValues.state);

    if (confidenceArea.contains (p))
        return "How well the model predicts the bleed, from the measured cancellation. "
               "The residual stage engages as confidence rises.";

    for (size_t i = 0; i < cellAreas.size(); ++i)
        if (cellAreas[i].contains (p))
            return cellTooltip ((int) i);

    if (offsetStatusArea.contains (p))
        return "Find offset cross-correlates mic and reference (GCC-PHAT) to find gross misalignment such as a DAW "
               "record offset. PSR: peak-to-sidelobe ratio, how distinct the match is.";

    return {};
}

juce::String ModelPanel::describe() const
{
    const auto& v = shownValues;
    juce::String s;
    s << "Removed " << (v.removedValid ? fixed (v.removed / 10.0, 1) + " dB" : juce::String ("no data yet")) << ". "
      << juce::String (stateName (v.state)).toLowerCase() << ": "
      << (v.bypassed ? "Bypassed: the output is the dry input" : stateExplanation (v.state)) << ". ";

    if (v.confidence >= 0)
        s << "Confidence " << v.confidence << " %. ";

    if (path.valid)
        s << "Delay " << cellValue (delayCell) << ", distance " << cellValue (distanceCell)
          << ", polarity " << (path.inverted ? "inverted" : "normal") << ".";
    else
        s << "Path not learned yet.";

    return s;
}

std::unique_ptr<juce::AccessibilityHandler> ModelPanel::createAccessibilityHandler()
{
    struct Summary final : juce::AccessibilityTextValueInterface
    {
        explicit Summary (const ModelPanel& p) : owner (p) {}
        bool isReadOnly() const override                      { return true; }
        juce::String getCurrentValueAsString() const override { return owner.describe(); }
        void setValueAsString (const juce::String&) override  {}
        const ModelPanel& owner;
    };

    return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::group, juce::AccessibilityActions(),
                                                         juce::AccessibilityHandler::Interfaces { std::make_unique<Summary> (*this) });
}
