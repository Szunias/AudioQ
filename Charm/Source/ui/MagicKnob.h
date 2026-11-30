#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <array>
#include <memory>

/**
    MAGIC: the hero control (428 x 362 design units), drawn as a hardware knob.

      - a printed scale (major ticks and numerals 0..10);
      - a ring of 41 LED segments that light up to the value in the lamp colour (the last segment lights
        partly, so the ring moves smoothly);
      - a plain matte cap with a knurled skirt and an off-white pointer line;
      - under the dial, a recessed readout window (MAGIC value | flavour) and the flavour's signal chain.

    Nothing on it animates by itself: it changes only when the value or the flavour changes.

    Interaction: drag the centre up/down (or left/right), or grab the ring and turn it.
    Shift/Ctrl/Cmd = fine. Wheel, arrow keys / Page Up/Down / Home/End when focused,
    double-click = default. Every edit is a proper host gesture and one undo step.

    The editor calls syncFlavour() at 60 Hz so the flavour name follows the parameter. The static plate
    (scale, LED wells, cap, legends) is cached at the physical pixel scale.
*/
class MagicKnob : public juce::Component,
                  public juce::SettableTooltipClient,
                  private juce::Timer
{
public:
    explicit MagicKnob (juce::AudioProcessorValueTreeState&);
    ~MagicKnob() override;

    /** Picks up a flavour change (repaints only when it changed). */
    void syncFlavour();

    /** Current MAGIC value 0..1 as the knob shows it (test hook). */
    float getValue() const noexcept { return value; }

    static constexpr int kWidth = 428, kHeight = 362;

    //==============================================================================
    void paint (juce::Graphics&) override;
    void resized() override;
    bool hitTest (int x, int y) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseDoubleClick (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    bool keyPressed (const juce::KeyPress&) override;
    void focusGained (FocusChangeType) override;
    void focusLost (FocusChangeType) override;
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override;

private:
    class ValueInterface;

    // parameter plumbing
    void parameterChanged (float newValue);
    void beginEdit();
    void applyEdit (float newValue);
    void endEdit();
    void nudge (float delta, bool absolute = false);   // wheel / keys: a coalesced gesture
    void setValueFromAccessibility (float newValue);
    void timerCallback() override;
    float defaultValue() const;
    float fineFactor (const juce::ModifierKeys&) const noexcept;

    // geometry helpers (design units, component-local)
    juce::Point<float> pointOnCircle (float radius, float angle) const noexcept;
    float angleOf (juce::Point<float>) const noexcept;
    juce::Rectangle<float> squareAround (float radius) const noexcept;

    // visuals
    void rebuildText();
    void renderPlateBase (float scale);
    void composePlate (float scale);
    void drawCached (juce::Graphics&, const juce::Image&, juce::Rectangle<float> area) const;
    void repaintKnob (float radius);

    //==============================================================================
    juce::AudioProcessorValueTreeState& apvts;
    juce::RangedAudioParameter* magicParam = nullptr;
    std::atomic<float>* flavourValue = nullptr;
    std::unique_ptr<juce::ParameterAttachment> attachment;

    float value = 0.4f;            // parameter value as displayed (0..1)
    int shownNumber = -1, shownFlavour = -1;

    // interaction state
    enum class DragMode { none, linear, circular };
    DragMode dragMode = DragMode::none;
    bool gestureActive = false, transientGesture = false, showFocusRing = false;
    float dragValue = 0.0f, lastAngle = 0.0f;
    juce::Point<float> lastScreenPos;

    // geometry
    juce::Point<float> centre { 214.0f, 181.0f };
    static constexpr int kSegments = 41;   // LED ring: one segment per 2.5 %
    std::array<juce::Path, kSegments> segments;

    // fonts + text (rebuilt only when the number or flavour changes)
    juce::Font numberFont { juce::FontOptions {} }, captionFont { juce::FontOptions {} },
               nameFont { juce::FontOptions {} }, chainFont { juce::FontOptions {} };
    juce::GlyphArrangement numberText, captionText, nameText, chainText;

    // cache at physical scale
    float cacheScale = 0.0f;
    juce::Image plateBase, plateImage;   // scale + wells + cap; plateImage adds the static text
    juce::Rectangle<float> plateArea, window;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MagicKnob)
};
