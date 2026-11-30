#include "ControlPanel.h"
#include "Theme.h"

namespace
{
    // Mirrors ParamIDs in PluginProcessor.h (kept literal so this file compiles without the DSP headers).
    constexpr const char* kTone     = "TONE";
    constexpr const char* kMix      = "MIX";
    constexpr const char* kDuck     = "DUCK";
    constexpr const char* kOutput   = "OUTPUT";
    constexpr const char* kAutoGain = "AUTO_GAIN";
    constexpr const char* kSync     = "SYNC";
    constexpr const char* kBpm      = "BPM";
    constexpr const char* kThrow    = "THROW";

    constexpr float kPi = juce::MathConstants<float>::pi;
    constexpr float kArcStart = -0.75f * kPi;   // 7:30
    constexpr float kArcEnd   =  0.75f * kPi;   // 4:30

    juce::RangedAudioParameter& param (juce::AudioProcessorValueTreeState& s, const char* id)
    {
        auto* p = s.getParameter (id);
        jassert (p != nullptr);   // the layout must define every ID above
        return *p;
    }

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


    bool isFine (const juce::ModifierKeys& m) noexcept { return m.isShiftDown() || m.isCtrlDown() || m.isCommandDown(); }

    /** Wheel delta as a signed amount, honouring horizontal wheels and reversed directions. */
    float wheelAmount (const juce::MouseWheelDetails& w) noexcept
    {
        const float d = std::abs (w.deltaX) > std::abs (w.deltaY) ? -w.deltaX : w.deltaY;
        return w.isReversed ? -d : d;
    }

    juce::Point<float> onCircle (juce::Point<float> c, float r, float angle) noexcept
    {
        return { c.x + r * std::sin (angle), c.y - r * std::cos (angle) };
    }

    /** Value interface shared by the custom drag controls (screen readers read the parameter text). */
    struct ParamValueInterface : juce::AccessibilityValueInterface
    {
        ParamValueInterface (juce::RangedAudioParameter& p, juce::ParameterAttachment& a) : prm (p), att (a) {}
        bool isReadOnly() const override                         { return false; }
        double getCurrentValue() const override                  { return prm.convertFrom0to1 (prm.getValue()); }
        void setValue (double v) override                        { att.setValueAsCompleteGesture ((float) v); }
        juce::String getCurrentValueAsString() const override    { return prm.getCurrentValueAsText(); }
        void setValueAsString (const juce::String& s) override   { setValue (prm.convertFrom0to1 (prm.getValueForText (s))); }
        AccessibleValueRange getRange() const override
        {
            const auto& r = prm.getNormalisableRange();
            const double step = r.interval > 0.0f ? (double) r.interval : (double) (r.end - r.start) / 100.0;
            return { { (double) r.start, (double) r.end }, step };
        }
        juce::RangedAudioParameter& prm;
        juce::ParameterAttachment& att;
    };
}

//======================================================================================================
/** Small arc knob with caps label, value text and an optional tiny meter underneath. */
class ControlPanel::ArcKnob : public juce::Component,
                              public juce::SettableTooltipClient,
                              private juce::Timer
{
public:
    ArcKnob (juce::RangedAudioParameter& p, juce::UndoManager* um, const juce::String& caption, bool isBipolar)
        : prm (p), labelText (caption), bipolar (isBipolar),
          attachment (p, [this] (float v) { parameterChanged (v); }, um)
    {
        setTitle (caption.substring (0, 1) + caption.substring (1).toLowerCase());
        setRepaintsOnMouseActivity (true);
        setWantsKeyboardFocus (true);   // Tab reaches it; arrows / Page / Home / End change it (see keyPressed)
        setMouseClickGrabsKeyboardFocus (false);   // a click must not take the host's keys (Space, arrows) away
        attachment.sendInitialUpdate();
    }

    ~ArcKnob() override
    {
        endWheelGesture();
        if (gestureActive) attachment.endGesture();
    }

    void setAccent (juce::Colour c) { accent = c; repaint(); }

    void setShowsMeter (bool shouldShow) { showsMeter = shouldShow; repaint(); }

    /** 0..1 meter fill; repaints only the meter strip, and only when the number of lit segments changes. */
    void setMeter (float v)
    {
        v = juce::jlimit (0.0f, 1.0f, v);
        if (juce::roundToInt (v * (float) kSegments) != juce::roundToInt (meter * (float) kSegments))
        {
            meter = v;
            repaint (meterArea().toNearestInt().expanded (1));
        }
    }

    //==================================================================================================
    void paint (juce::Graphics& g) override
    {
        const float cx = (float) getWidth() * 0.5f;
        const juce::Point<float> c { cx, kKnobCentreY };
        const bool hot = isMouseOverOrDragging() || gestureActive || wheelGesture;

        // track
        track.clear();
        track.addCentredArc (c.x, c.y, kArcR, kArcR, 0.0f, kArcStart, kArcEnd, true);
        g.setColour (hot ? Theme::bg3.brighter (0.12f) : Theme::bg3);
        g.strokePath (track, juce::PathStrokeType (kArcW, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        // value arc (bipolar ones grow from 12 o'clock)
        const float angle = kArcStart + norm * (kArcEnd - kArcStart);
        const float from = bipolar ? 0.0f : kArcStart;
        if (std::abs (angle - from) > 0.02f)
        {
            fill.clear();
            fill.addCentredArc (c.x, c.y, kArcR, kArcR, 0.0f, juce::jmin (from, angle), juce::jmax (from, angle), true);
            g.setColour (accent);
            g.strokePath (fill, juce::PathStrokeType (kArcW, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }

        if (bipolar)   // neutral mark at 12 o'clock
        {
            g.setColour (Theme::textFaint);
            g.fillEllipse (juce::Rectangle<float> (2.0f, 2.0f).withCentre (onCircle (c, kArcR + 5.5f, 0.0f)));
        }

        if (showFocusRing)   // reached with Tab: where the arrow keys will act
        {
            g.setColour (accent.withAlpha (0.7f));
            g.drawEllipse (juce::Rectangle<float> (2.0f * (kArcR + 8.0f), 2.0f * (kArcR + 8.0f)).withCentre (c), 1.0f);
        }

        // cap
        const auto cap = juce::Rectangle<float> (kCapR * 2.0f, kCapR * 2.0f).withCentre (c);
        g.setGradientFill (juce::ColourGradient::vertical (Theme::bg3, cap.getY(), Theme::bg2.darker (0.15f), cap.getBottom()));
        g.fillEllipse (cap);
        g.setGradientFill (juce::ColourGradient::vertical (juce::Colours::white.withAlpha (0.10f), cap.getY(),
                                                           juce::Colours::white.withAlpha (0.0f), cap.getCentreY()));
        g.drawEllipse (cap.reduced (0.5f), 1.0f);

        // pointer
        const auto p0 = onCircle (c, kCapR * 0.30f, angle);
        const auto p1 = onCircle (c, kCapR * 0.82f, angle);
        g.setColour (Theme::text);
        g.drawLine ({ p0, p1 }, 2.2f);

        // caption + value
        g.setFont (Theme::label());
        g.setColour (Theme::textDim);
        g.drawText (labelText, juce::Rectangle<float> (0.0f, kLabelY, (float) getWidth(), 12.0f), juce::Justification::centred, false);

        g.setFont (Theme::value());
        g.setColour (hot ? Theme::text : Theme::text.withAlpha (0.86f));
        g.drawText (valueText, juce::Rectangle<float> (0.0f, kValueY, (float) getWidth(), 14.0f), juce::Justification::centred, false);

        if (showsMeter)   // segmented gain-reduction meter: 10 steps of 1.2 dB
        {
            const auto m = meterArea();
            const float segW = (m.getWidth() - (float) (kSegments - 1)) / (float) kSegments;
            const int lit = juce::roundToInt (meter * (float) kSegments);
            for (int i = 0; i < kSegments; ++i)
            {
                g.setColour (i < lit ? accent.withAlpha (0.55f + 0.45f * (float) (i + 1) / (float) kSegments) : Theme::bg3);
                g.fillRect (juce::Rectangle<float> (m.getX() + (float) i * (segW + 1.0f), m.getY(), segW, m.getHeight()));
            }
        }
    }

    //==================================================================================================
    void mouseDown (const juce::MouseEvent& e) override
    {
        endWheelGesture();
        dragging = ! e.mods.isRightButtonDown();
        if (e.mods.isAltDown()) { resetToDefault(); dragging = false; return; }
        dragNorm = prm.getValue();
        lastPos = e.position;
    }

    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (! dragging) return;
        const auto d = e.position - lastPos;
        lastPos = e.position;
        const float perUnit = isFine (e.mods) ? 1.0f / 1500.0f : 1.0f / 170.0f;
        const float next = juce::jlimit (0.0f, 1.0f, dragNorm + (d.x - d.y) * perUnit);
        if (std::abs (next - dragNorm) < 1.0e-7f) return;
        dragNorm = next;
        if (! gestureActive) { attachment.beginGesture(); gestureActive = true; }
        attachment.setValueAsPartOfGesture (prm.convertFrom0to1 (dragNorm));
    }

    void mouseUp (const juce::MouseEvent&) override
    {
        if (gestureActive) { attachment.endGesture(); gestureActive = false; }
        dragging = false;
        repaint();
    }

    void mouseDoubleClick (const juce::MouseEvent&) override
    {
        if (gestureActive) { attachment.endGesture(); gestureActive = false; }
        dragging = false;
        resetToDefault();
    }

    void mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override
    {
        if (dragging) return;
        const float amount = wheelAmount (w);
        if (std::abs (amount) < 1.0e-6f) return;
        nudge (amount * (isFine (e.mods) ? 0.02f : 0.2f));
    }

    /** Keyboard (as MagicKnob): arrows 1 % (0.2 % with Shift / Ctrl / Cmd), Page Up / Down 10 %, Home / End the
        ends of the range, Delete / Backspace the default. A key burst is one gesture and one undo step. */
    bool keyPressed (const juce::KeyPress& key) override
    {
        const int code = key.getKeyCode();
        const float step = isFine (key.getModifiers()) ? 0.002f : 0.01f;
        if (code == juce::KeyPress::upKey || code == juce::KeyPress::rightKey)          nudge (step);
        else if (code == juce::KeyPress::downKey || code == juce::KeyPress::leftKey)    nudge (-step);
        else if (code == juce::KeyPress::pageUpKey)                                     nudge (0.1f);
        else if (code == juce::KeyPress::pageDownKey)                                   nudge (-0.1f);
        else if (code == juce::KeyPress::homeKey)                                       nudge (0.0f, true);
        else if (code == juce::KeyPress::endKey)                                        nudge (1.0f, true);
        else if (code == juce::KeyPress::deleteKey || code == juce::KeyPress::backspaceKey) { endWheelGesture(); resetToDefault(); }
        else return false;
        return true;
    }

    void focusGained (FocusChangeType cause) override { showFocusRing = cause == focusChangedByTabKey; repaint(); }
    void focusLost (FocusChangeType) override         { showFocusRing = false; endWheelGesture(); repaint(); }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::slider, juce::AccessibilityActions{},
                                                             juce::AccessibilityHandler::Interfaces { std::make_unique<ParamValueInterface> (prm, attachment) });
    }

private:
    /** Wheel and keys: a burst becomes one gesture (one undo step) that ends after a short pause. */
    void nudge (float amount, bool absolute = false)
    {
        if (dragging) return;
        if (! wheelGesture) { attachment.beginGesture(); wheelGesture = true; wheelNorm = prm.getValue(); }
        wheelNorm = juce::jlimit (0.0f, 1.0f, absolute ? amount : wheelNorm + amount);
        attachment.setValueAsPartOfGesture (prm.convertFrom0to1 (wheelNorm));
        startTimer (450);
    }

    static constexpr float kKnobCentreY = 32.0f, kArcR = 25.0f, kArcW = 3.5f, kCapR = 18.0f;
    static constexpr float kLabelY = 65.0f, kValueY = 78.0f, kMeterY = 95.0f, kMeterW = 39.0f;
    static constexpr int kSegments = 10;

    juce::Rectangle<float> meterArea() const
    {
        return { ((float) getWidth() - kMeterW) * 0.5f, kMeterY, kMeterW, 3.0f };
    }

    void parameterChanged (float plain)
    {
        norm = prm.convertTo0to1 (plain);
        valueText = prm.getText (norm, 32);
        repaint();
        if (auto* h = getAccessibilityHandler())
            h->notifyAccessibilityEvent (juce::AccessibilityEvent::valueChanged);
    }

    void resetToDefault()
    {
        attachment.setValueAsCompleteGesture (prm.convertFrom0to1 (prm.getDefaultValue()));
    }

    void timerCallback() override { endWheelGesture(); }

    void endWheelGesture()
    {
        stopTimer();
        if (wheelGesture) { attachment.endGesture(); wheelGesture = false; repaint(); }
    }

    juce::RangedAudioParameter& prm;
    const juce::String labelText;
    const bool bipolar;
    juce::Colour accent { 0xffe9a93b };
    juce::String valueText;
    float norm = 0.0f, dragNorm = 0.0f, wheelNorm = 0.0f, meter = 0.0f;
    juce::Point<float> lastPos;
    bool dragging = false, gestureActive = false, wheelGesture = false, showsMeter = false, showFocusRing = false;
    juce::Path track, fill;
    juce::ParameterAttachment attachment;   // last: its callback touches the members above

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ArcKnob)
};

//======================================================================================================
/** Latching key with a status LED (bound with a ButtonParameterAttachment). */
class ControlPanel::Pill : public juce::Button
{
public:
    Pill (const juce::String& caption, const juce::String& accessibleTitle, const juce::String& tip)
        : juce::Button (caption)
    {
        setClickingTogglesState (true);
        setTitle (accessibleTitle);
        setTooltip (tip);
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
    }

    void setAccent (juce::Colour c) { accent = c; if (getToggleState()) repaint(); }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const bool on = getToggleState();
        const auto r = Theme::key (g, getLocalBounds().toFloat(), over, down);

        Theme::led (g, { r.getX() + 11.0f, r.getCentreY() }, 6.0f, accent, on ? 1.0f : 0.0f);

        g.setColour (on || over ? Theme::text : Theme::textDim);
        g.setFont (Theme::caps (10.0f, 0.08f));
        g.drawText (getButtonText(), r.withTrimmedLeft (21.0f).withTrimmedRight (4.0f), juce::Justification::centredLeft, false);
    }

private:
    juce::Colour accent { 0xffe9a93b };
};

//======================================================================================================
/** Tempo readout: host tempo (read-only) or a draggable, scrollable, typeable BPM value. */
class ControlPanel::TempoField : public juce::Component,
                                 public juce::SettableTooltipClient,
                                 private juce::Timer
{
public:
    TempoField (juce::RangedAudioParameter& p, juce::UndoManager* um)
        : prm (p), attachment (p, [this] (float v) { parameterChanged (v); }, um)
    {
        setTitle ("Tempo");
        setRepaintsOnMouseActivity (true);
        setWantsKeyboardFocus (true);   // arrows / Page / Home / End change it, Return types a value
        setMouseClickGrabsKeyboardFocus (false);   // (keyboard focus by Tab only, as for the knobs)

        addChildComponent (editor);
        editor.setJustification (juce::Justification::centred);
        editor.setInputRestrictions (6, "0123456789.,");
        editor.setSelectAllWhenFocused (true);
        editor.setFont (Theme::font (13.0f));
        editor.setTitle ("Tempo in BPM");
        editor.onReturnKey = [this] { commitEdit(); };
        editor.onEscapeKey = [this] { editor.setVisible (false); };
        editor.onFocusLost = [this] { commitEdit(); };

        attachment.sendInitialUpdate();
        updateTooltip();
    }

    ~TempoField() override
    {
        endWheelGesture();
        if (gestureActive) attachment.endGesture();
    }

    void setAccent (juce::Colour c) { accent = c; repaint(); }

    void setHost (bool hostTempo, float hostBpm)
    {
        const int shownTenths = juce::roundToInt (hostBpm * 10.0f);
        if (hostTempo == host && (! host || shownTenths == hostTenths)) return;
        host = hostTempo;
        hostTenths = shownTenths;
        hostText = juce::String ((float) shownTenths / 10.0f, 1);
        if (host) { editor.setVisible (false); endWheelGesture(); }
        updateTooltip();
        repaint();
        if (auto* h = getAccessibilityHandler())   // a screen reader reads (and may not set) the tempo in use
            h->notifyAccessibilityEvent (juce::AccessibilityEvent::valueChanged);
    }

    /** Beat LED: lit for the first ~70 ms of every beat of the tempo the echoes use. */
    void setBeatPhase (float phase, float bpm)
    {
        const float beatSeconds = 60.0f / juce::jlimit (20.0f, 999.0f, bpm);
        const bool on = phase >= 0.0f && phase * beatSeconds < 0.07f;
        if (on != beatOn)
        {
            beatOn = on;
            repaint (beatLedArea().expanded (3.0f).getSmallestIntegerContainer());
        }
    }

    void resized() override { editor.setBounds (getLocalBounds()); }

    void paint (juce::Graphics& g) override
    {
        const auto r = getLocalBounds().toFloat().reduced (0.5f);
        const bool hot = ! host && (isMouseOverOrDragging() || gestureActive || wheelGesture);

        g.setColour (Theme::bg0.withAlpha (0.55f));
        g.fillRoundedRectangle (r, Theme::keyRadius);
        g.setColour (gestureActive || wheelGesture || showFocusRing ? accent.withAlpha (0.6f) : Theme::line.brighter (hot ? 0.35f : 0.0f));
        g.drawRoundedRectangle (r, Theme::keyRadius, 1.0f);

        Theme::led (g, beatLedArea().getCentre(), 5.0f, accent, beatOn ? 1.0f : 0.0f);

        const auto numberFont = Theme::font (host ? 12.5f : 13.0f);
        const auto unitFont = Theme::caps (9.0f, 0.08f);
        const auto hostFont = Theme::caps (8.5f, 0.08f);
        const auto& number = host ? hostText : valueText;
        const auto content = r.withTrimmedLeft (17.0f);
        const float wNum = juce::GlyphArrangement::getStringWidth (numberFont, number);
        const float wUnit = juce::GlyphArrangement::getStringWidth (unitFont, "BPM");
        const float wHost = host ? juce::GlyphArrangement::getStringWidth (hostFont, "HOST") + 1.0f : 0.0f;
        float total = (host ? wHost + 5.0f : 0.0f) + wNum + 4.0f + wUnit;
        const bool showUnit = total <= content.getWidth() - 4.0f;
        if (! showUnit) total -= 4.0f + wUnit;
        float x = content.getCentreX() - total * 0.5f;

        if (host)
        {
            g.setColour (Theme::textFaint);
            g.setFont (hostFont);
            g.drawText ("HOST", juce::Rectangle<float> (x, r.getY() + 0.5f, wHost + 1.0f, r.getHeight()), juce::Justification::centredLeft, false);
            x += wHost + 5.0f;
        }

        g.setFont (numberFont);
        g.setColour (host ? Theme::textDim : Theme::text);
        g.drawText (number, juce::Rectangle<float> (x, r.getY(), wNum + 2.0f, r.getHeight()), juce::Justification::centredLeft, false);
        if (showUnit)
        {
            g.setFont (unitFont);
            g.setColour (Theme::textFaint);
            g.drawText ("BPM", juce::Rectangle<float> (x + wNum + 4.0f, r.getY() + 0.5f, wUnit + 2.0f, r.getHeight()), juce::Justification::centredLeft, false);
        }
    }

    juce::Rectangle<float> beatLedArea() const { return juce::Rectangle<float> (5.0f, 5.0f).withCentre ({ 10.0f, (float) getHeight() * 0.5f }); }

    void mouseDown (const juce::MouseEvent& e) override
    {
        endWheelGesture();
        dragging = ! host && ! e.mods.isRightButtonDown();
        if (dragging && e.mods.isAltDown()) { dragging = false; resetToDefault(); return; }
        dragPlain = prm.convertFrom0to1 (prm.getValue());
        lastPos = e.position;
    }

    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (! dragging) return;
        const auto d = e.position - lastPos;
        lastPos = e.position;
        const auto& range = prm.getNormalisableRange();
        const float perUnit = isFine (e.mods) ? 0.05f : 0.5f;   // BPM per design unit
        const float next = juce::jlimit (range.start, range.end, dragPlain + (d.x - d.y) * perUnit);
        if (std::abs (next - dragPlain) < 1.0e-6f) return;
        dragPlain = next;
        if (! gestureActive) { attachment.beginGesture(); gestureActive = true; }
        attachment.setValueAsPartOfGesture (dragPlain);
    }

    void mouseUp (const juce::MouseEvent&) override
    {
        if (gestureActive) { attachment.endGesture(); gestureActive = false; }
        dragging = false;
        repaint();
    }

    void mouseDoubleClick (const juce::MouseEvent&) override
    {
        if (gestureActive) { attachment.endGesture(); gestureActive = false; }
        dragging = false;
        openEditor();
    }

    void mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override
    {
        if (host || dragging) return;
        const float amount = wheelAmount (w);
        if (std::abs (amount) < 1.0e-6f) return;
        const float step = isFine (e.mods) ? 0.1f : 1.0f;
        nudge (w.isSmooth ? amount * 40.0f * step : (amount > 0.0f ? step : -step));
    }

    /** Keyboard: arrows 1 BPM (0.1 with Shift / Ctrl / Cmd), Page Up / Down 10 BPM, Home / End the range ends,
        Return types a value. Nothing while the host's tempo is in use (the field is a read-out then). */
    bool keyPressed (const juce::KeyPress& key) override
    {
        if (host) return false;
        const auto& range = prm.getNormalisableRange();
        const int code = key.getKeyCode();
        const float step = isFine (key.getModifiers()) ? 0.1f : 1.0f;
        if (code == juce::KeyPress::upKey || code == juce::KeyPress::rightKey)          nudge (step);
        else if (code == juce::KeyPress::downKey || code == juce::KeyPress::leftKey)    nudge (-step);
        else if (code == juce::KeyPress::pageUpKey)                                     nudge (10.0f);
        else if (code == juce::KeyPress::pageDownKey)                                   nudge (-10.0f);
        else if (code == juce::KeyPress::homeKey)                                       nudge (range.start, true);
        else if (code == juce::KeyPress::endKey)                                        nudge (range.end, true);
        else if (code == juce::KeyPress::returnKey)                                     openEditor();
        else return false;
        return true;
    }

    void focusGained (FocusChangeType cause) override { showFocusRing = cause == focusChangedByTabKey; repaint(); }
    void focusLost (FocusChangeType) override         { showFocusRing = false; endWheelGesture(); repaint(); }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::slider, juce::AccessibilityActions{},
                                                             juce::AccessibilityHandler::Interfaces { std::make_unique<TempoValue> (*this) });
    }

private:
    /** What a screen reader gets: the tempo in use. Under host sync that is the host's (read-only), not the
        unused manual BPM parameter the field would otherwise expose. */
    struct TempoValue : juce::AccessibilityValueInterface
    {
        explicit TempoValue (TempoField& f) : field (f) {}
        bool isReadOnly() const override { return field.host; }
        double getCurrentValue() const override
        {
            return field.host ? (double) field.hostTenths / 10.0 : (double) field.prm.convertFrom0to1 (field.prm.getValue());
        }
        void setValue (double v) override { if (! field.host) field.attachment.setValueAsCompleteGesture ((float) v); }
        juce::String getCurrentValueAsString() const override
        {
            return field.host ? "Host " + field.hostText + " BPM" : field.prm.getCurrentValueAsText();
        }
        void setValueAsString (const juce::String& s) override { setValue (field.prm.convertFrom0to1 (field.prm.getValueForText (s))); }
        AccessibleValueRange getRange() const override
        {
            const auto& r = field.prm.getNormalisableRange();
            return { { (double) r.start, (double) r.end }, 0.1 };
        }
        TempoField& field;
    };

    /** Wheel and keys: a burst becomes one gesture (one undo step) that ends after a short pause. */
    void nudge (float amount, bool absolute = false)
    {
        if (host || dragging) return;
        const auto& range = prm.getNormalisableRange();
        if (! wheelGesture) { attachment.beginGesture(); wheelGesture = true; wheelPlain = prm.convertFrom0to1 (prm.getValue()); }
        wheelPlain = juce::jlimit (range.start, range.end, absolute ? amount : wheelPlain + amount);
        attachment.setValueAsPartOfGesture (wheelPlain);
        startTimer (450);
    }

    void openEditor()
    {
        if (host) return;
        endWheelGesture();
        editor.setText (valueText, juce::dontSendNotification);
        editor.setVisible (true);
        editor.grabKeyboardFocus();
        editor.selectAll();
    }

    void parameterChanged (float plain)
    {
        valueText = juce::String (plain, 1);
        if (! host) repaint();
        if (auto* h = getAccessibilityHandler())
            h->notifyAccessibilityEvent (juce::AccessibilityEvent::valueChanged);
    }

    void updateTooltip()
    {
        setTooltip (host ? juce::String ("Following your host's tempo. Turn Sync off to set your own tempo for the echoes and motion.")
                         : juce::String ("Tempo for the echoes and motion. Drag or scroll to change (hold Shift for fine steps), "
                                         "double-click to type a value."));
    }

    void commitEdit()
    {
        if (! editor.isVisible()) return;
        const auto txt = editor.getText().replaceCharacter (',', '.').trim();
        editor.setVisible (false);
        if (txt.isEmpty()) return;
        const auto& range = prm.getNormalisableRange();
        attachment.setValueAsCompleteGesture (juce::jlimit (range.start, range.end, (float) txt.getDoubleValue()));
    }

    void resetToDefault() { attachment.setValueAsCompleteGesture (prm.convertFrom0to1 (prm.getDefaultValue())); }

    void timerCallback() override { endWheelGesture(); }

    void endWheelGesture()
    {
        stopTimer();
        if (wheelGesture) { attachment.endGesture(); wheelGesture = false; repaint(); }
    }

    juce::RangedAudioParameter& prm;
    juce::TextEditor editor;
    bool beatOn = false;
    juce::Colour accent { 0xffe9a93b };
    juce::String valueText, hostText;
    float dragPlain = 0.0f, wheelPlain = 0.0f;
    juce::Point<float> lastPos;
    int hostTenths = -1;
    bool host = false, dragging = false, gestureActive = false, wheelGesture = false, showFocusRing = false;
    juce::ParameterAttachment attachment;   // last: its callback touches the members above

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (TempoField)
};

//======================================================================================================
/** Momentary THROW pad: press = THROW on (gesture begins), release = off (gesture ends). */
class ControlPanel::ThrowPad : public juce::Component,
                               public juce::SettableTooltipClient,
                               private juce::Timer
{
public:
    explicit ThrowPad (juce::RangedAudioParameter& p)
        // No undo manager: a throw is a performance gesture and must not create undo steps.
        : attachment (p, [this] (float v) { held = v > 0.5f; repaint(); }, nullptr)
    {
        setTitle ("Throw");
        setDescription ("Hold to throw the current phrase into the echoes.");
        setTooltip ("Hold to throw the current phrase into the echoes (dub-style). Release and the tail rings out.");
        setRepaintsOnMouseActivity (true);
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
        setWantsKeyboardFocus (true);   // Space / Return held = THROW held, once reached with Tab
        setMouseClickGrabsKeyboardFocus (false);   // never by a click: Space after clicking THROW belongs to the host's transport
        attachment.sendInitialUpdate();
    }

    ~ThrowPad() override { release(); }

    void setAccent (juce::Colour c) { accent = c; repaint(); }

    void setLevel (float throwAmount)
    {
        throwAmount = juce::jlimit (0.0f, 1.0f, throwAmount);
        if (std::abs (throwAmount - level) > 0.008f || (throwAmount <= 0.0f && level > 0.0f))
        {
            level = throwAmount;
            repaint();
        }
    }

    void paint (juce::Graphics& g) override
    {
        const bool active = pressed || held;
        const auto r = Theme::key (g, padArea(), isMouseOver(), active, false, 6.0f);

        if (showFocusRing)
        {
            g.setColour (accent.withAlpha (0.7f));
            g.drawRoundedRectangle (r.expanded (3.0f), 8.0f, 1.0f);
        }

        // LED (lit while THROW is on, then following the send as the tail rings out), legend and state
        const juce::Point<float> ledC { r.getX() + 17.0f, r.getY() + 21.0f };
        Theme::led (g, ledC, 8.0f, accent, juce::jmax (active ? 1.0f : 0.0f, level));

        const auto textRow = juce::Rectangle<float> (r.getX() + 31.0f, ledC.y - 8.0f, r.getWidth() - 43.0f, 16.0f);
        g.setFont (Theme::caps (13.0f, 0.2f));
        g.setColour (active || isMouseOver() ? Theme::text : Theme::text.withAlpha (0.9f));
        g.drawText ("THROW", textRow, juce::Justification::centredLeft, false);
        g.setFont (Theme::caps (8.5f, 0.1f));
        g.setColour (active ? accent : Theme::textFaint);
        g.drawText (active ? "THROWING" : "HOLD", textRow, juce::Justification::centredRight, false);

        // send level as a segment meter: shows the throw and its tail
        const auto meter = juce::Rectangle<float> (r.getX() + 12.0f, r.getBottom() - 18.0f, r.getWidth() - 24.0f, 5.0f);
        Theme::segmentRow (g, meter, kSegments, level * (float) kSegments, accent);
    }

    /** The component is larger than the pad so its focus ring is not clipped; only the pad is clickable. */
    static constexpr float kGlowMargin = 8.0f;
    juce::Rectangle<float> padArea() const { return getLocalBounds().toFloat().reduced (kGlowMargin + 0.5f); }
    bool hitTest (int x, int y) override { return padArea().contains ((float) x, (float) y); }

    void mouseDown (const juce::MouseEvent& e) override
    {
        if (e.mods.isRightButtonDown()) return;
        press();
    }

    void mouseUp (const juce::MouseEvent&) override { release(); }

    /** Momentary from the keyboard too: Space or Return throws while held (key repeats just keep it held). */
    bool keyPressed (const juce::KeyPress& key) override
    {
        if (key != juce::KeyPress::spaceKey && key != juce::KeyPress::returnKey) return false;
        if (! pressed) { press(); byKey = true; }
        return true;
    }

    bool keyStateChanged (bool) override
    {
        if (byKey && ! juce::KeyPress::isKeyCurrentlyDown (juce::KeyPress::spaceKey)
                  && ! juce::KeyPress::isKeyCurrentlyDown (juce::KeyPress::returnKey))
        {
            release();
            return true;
        }
        return false;
    }

    void focusGained (FocusChangeType cause) override { showFocusRing = cause == focusChangedByTabKey; repaint(); }
    void focusLost (FocusChangeType) override         { showFocusRing = false; if (byKey) release(); else repaint(); }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        // A screen-reader "press" throws for a moment.
        return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::button,
            juce::AccessibilityActions().addAction (juce::AccessibilityActionType::press, [this] { press(); startTimer (1200); }));
    }

private:
    void press()
    {
        if (pressed) return;
        pressed = true;
        attachment.beginGesture();
        attachment.setValueAsPartOfGesture (1.0f);
        repaint();
    }

    void release()
    {
        stopTimer();
        byKey = false;
        if (! pressed) return;
        attachment.setValueAsPartOfGesture (0.0f);
        attachment.endGesture();
        pressed = false;
        repaint();
    }

    void timerCallback() override { release(); }

    static constexpr int kSegments = 16;
    juce::Colour accent { 0xffe9a93b };
    float level = 0.0f;
    bool pressed = false, held = false, byKey = false, showFocusRing = false;
    juce::ParameterAttachment attachment;   // last: its callback touches the members above

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ThrowPad)
};

//======================================================================================================
ControlPanel::ControlPanel (juce::AudioProcessorValueTreeState& s) : apvts (s)
{
    auto* um = apvts.undoManager;

    toneKnob   = std::make_unique<ArcKnob> (param (apvts, kTone),   um, "TONE", true);
    mixKnob    = std::make_unique<ArcKnob> (param (apvts, kMix),    um, "MIX", false);
    duckKnob   = std::make_unique<ArcKnob> (param (apvts, kDuck),   um, "MIX-READY", false);
    outputKnob = std::make_unique<ArcKnob> (param (apvts, kOutput), um, "OUTPUT", true);

    toneKnob->setTooltip ("Tone: darker to the left, brighter to the right. Colours the echoes, the space and the drive. "
                          "Double-click for neutral.");
    mixKnob->setTooltip ("Mix: how much of the effect you hear. 100 % is the full CHARM sound (double-click to get back there).");
    duckKnob->setTooltip ("Mix-Ready: tucks the effect out of the way wherever your sound needs the space, so echoes and "
                          "reverb never muddy it. The little meter shows how much it is ducking right now (up to 12 dB).");
    outputKnob->setTooltip ("Output: final level trim (double-click for 0 dB).");
    duckKnob->setTitle ("Mix-Ready");
    duckKnob->setShowsMeter (true);

    autoGainPill = std::make_unique<Pill> ("AUTO GAIN", "Auto gain",
        "Auto Gain keeps the loudness steady while you turn MAGIC, so you judge the sound and not the volume. "
        "The readout shows the correction it is applying.");
    syncPill = std::make_unique<Pill> ("SYNC", "Sync to host tempo",
        "Sync: follow the host's tempo. Turn it off to set your own BPM.");
    autoGainAttachment = std::make_unique<juce::ButtonParameterAttachment> (param (apvts, kAutoGain), *autoGainPill, um);
    syncAttachment     = std::make_unique<juce::ButtonParameterAttachment> (param (apvts, kSync), *syncPill, um);
    autoGainPill->onStateChange = [this] { repaint (gainTextArea); };

    tempoField = std::make_unique<TempoField> (param (apvts, kBpm), um);
    throwPad   = std::make_unique<ThrowPad> (param (apvts, kThrow));

    for (juce::Component* c : std::initializer_list<juce::Component*> { toneKnob.get(), mixKnob.get(), duckKnob.get(), outputKnob.get(),
                                                                        autoGainPill.get(), syncPill.get(), tempoField.get(), throwPad.get() })
        addAndMakeVisible (c);

    setAccent (Theme::lamp);
}

ControlPanel::~ControlPanel()
{
    // attachments first: they reference the buttons
    autoGainAttachment.reset();
    syncAttachment.reset();
}

void ControlPanel::resized()
{
    // fixed design layout (200 x 420)
    constexpr int cellW = 84, cellH = 100, x0 = 16, y0 = 36;
    toneKnob->setBounds   (x0,         y0,             cellW, cellH);
    mixKnob->setBounds    (x0 + cellW, y0,             cellW, cellH);
    duckKnob->setBounds   (x0,         y0 + cellH + 4, cellW, cellH);
    outputKnob->setBounds (x0 + cellW, y0 + cellH + 4, cellW, cellH);

    autoGainPill->setBounds (16, 262, 96, 24);
    gainTextArea = { 116, 262, 68, 24 };
    tempoField->setBounds (16, 294, 104, 26);
    syncPill->setBounds (124, 295, 60, 24);
    const int m = (int) ThrowPad::kGlowMargin;
    throwPad->setBounds (16 - m, 336 - m, 168 + 2 * m, 68 + 2 * m);   // pad 168 x 68, focus-ring margin around it
}

void ControlPanel::paint (juce::Graphics& g)
{
    const auto b = getLocalBounds().toFloat();
    drawPanel (g, b);

    g.setFont (Theme::label());
    g.setColour (Theme::textDim);
    g.drawText ("FINE TUNE", juce::Rectangle<float> (16.0f, 14.0f, 120.0f, 14.0f), juce::Justification::centredLeft, false);

    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (16.0f, 250.5f, b.getWidth() - 32.0f, 1.0f));

    if (gainText.isNotEmpty() && autoGainPill->getToggleState())
    {
        g.setFont (Theme::font (12.0f));
        g.setColour (Theme::text.withAlpha (0.9f));
        g.drawText (gainText, gainTextArea.toFloat(), juce::Justification::centredRight, false);
    }
}

void ControlPanel::setAccent (juce::Colour c)
{
    if (! colourMoved (c, accent)) return;
    accent = c;
    toneKnob->setAccent (c);
    mixKnob->setAccent (c);
    duckKnob->setAccent (c);
    outputKnob->setAccent (c);
    autoGainPill->setAccent (c);
    syncPill->setAccent (c);
    tempoField->setAccent (c);
    throwPad->setAccent (c);
}

void ControlPanel::setTelemetry (const charm::CharmTelemetry& t)
{
    // Mix-Ready ducking meter: fast attack, gentle release, 0 .. -12 dB
    const float duckTarget = juce::jlimit (0.0f, 1.0f, -t.duckDb / 12.0f);
    duckShown += (duckTarget - duckShown) * (duckTarget > duckShown ? 0.55f : 0.12f);
    if (duckShown < 0.004f) duckShown = 0.0f;
    duckKnob->setMeter (duckShown);

    if (++frameCounter >= 6)   // text readouts at 10 Hz: readable, no flicker
    {
        frameCounter = 0;
        updateGainText (t);
    }

    tempoField->setHost (t.hostTempo, t.bpm);
    tempoField->setBeatPhase (t.motionPhase, t.bpm);
    throwPad->setLevel (t.throwAmount);
}

void ControlPanel::updateGainText (const charm::CharmTelemetry& t)
{
    juce::String txt;
    if (autoGainPill->getToggleState())
    {
        const float db = std::round (t.autoGainDb * 10.0f) / 10.0f;
        txt = (db > 0.0f ? "+" : "") + juce::String (std::abs (db) < 0.05f ? 0.0f : db, 1) + " dB";
    }
    if (txt != gainText)
    {
        gainText = txt;
        repaint (gainTextArea);
    }
}
