#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "../dsp/Telemetry.h"
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

/**
    MAGIC: the hero control (428 x 362 design units).

    A large ring knob bound to the "MAGIC" parameter, with a living aura drawn from the wet
    signal around it:

      - track ring + value arc (secondary -> primary accent) with a soft bloom that breathes
        with the wet signal energy, and a bright bead at the arc head;
      - a dark disc holding the value, the "MAGIC" caption and the flavour name + tagline;
      - an aura: a closed radial waveform of the wet signal, smoothed across angle and time so it
        flows rather than jitters; its size follows echo/space activity and MAGIC, and faint
        "repeats" of it ripple outward at the echo time;
      - four orbiting tempo dots locked to the beat (a quarter turn per beat, one turn per bar);
      - THROW lights the whole ring and swells the aura.

    At MAGIC = 0 the knob is calm and neutral (no aura, no bloom, no dots).

    Interaction: drag the centre up/down (or left/right), or grab the ring and turn it.
    Shift/Ctrl/Cmd = fine. Wheel, arrow keys / Page Up/Down / Home/End when focused,
    double-click = default. Every edit is a proper host gesture and one undo step.

    The editor calls setVisuals() and setAccent() at 60 Hz; the component repaints only when
    something visible changed. Static layers (disc, blooms) are cached at the physical pixel scale.
*/
class MagicKnob : public juce::Component,
                  public juce::SettableTooltipClient,
                  private juce::Timer
{
public:
    explicit MagicKnob (juce::AudioProcessorValueTreeState&);
    ~MagicKnob() override;

    /** Called by the editor at ~60 Hz. `wet`/`dry` hold the latest n samples (oldest first, either may be null). */
    void setVisuals (const charm::CharmTelemetry&, const float* wet, const float* dry, int n);

    /** Current (cross-faded) flavour colours. Repaints only when they change noticeably. */
    void setAccent (juce::Colour primary, juce::Colour secondary);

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
    static constexpr int kAuraPoints = 256;
    static constexpr int kHistory = 64;   // aura snapshots kept for the echo ripples (~1 s at 60 Hz)
    static constexpr int kBloomTiles = 18; // bloom split into 15-degree tiles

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
    void updateAura (const charm::CharmTelemetry&, const float* wet, int n, float dt);
    void buildContour (juce::Path&, const float* offsets, float baseRadius, float maxRadius, int step) const;
    void rebuildText();
    void renderDiscBase (float scale);
    void composeDisc (float scale);
    void renderBloomMask (float scale);
    void tintBloom();
    void drawCached (juce::Graphics&, const juce::Image&, juce::Rectangle<float> area, float opacity) const;
    void drawBloomReveal (juce::Graphics&, float opacity);
    void drawValueArc (juce::Graphics&);
    void drawHead (juce::Graphics&);
    void drawOrbit (juce::Graphics&);
    void drawText (juce::Graphics&);
    juce::Colour arcColourAt (float t) const noexcept;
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

    // colours
    juce::Colour primary { 0xffffb547 }, secondary { 0xffff6f61 };

    // geometry
    juce::Point<float> centre { 214.0f, 181.0f };
    juce::Path trackPath, arcPiece, trailPath, auraPath, auraFill, rippleA, rippleB, bloomClip;
    juce::ColourGradient arcGradient, headGlow, trailGradient;

    // fonts + text (rebuilt only when the number or flavour changes)
    juce::Font numberFont { juce::FontOptions {} }, captionFont { juce::FontOptions {} },
               nameFont { juce::FontOptions {} }, taglineFont { juce::FontOptions {} };
    juce::GlyphArrangement numberText, captionText, nameText, taglineText;

    // caches at physical scale
    float cacheScale = 0.0f;
    struct BloomTile
    {
        juce::Image image;
        juce::Rectangle<int> pixels;      // within the bloom plane
        juce::Rectangle<float> area;      // design units
    };
    juce::Image discBase, discImage;   // disc + track; discImage adds the static text
    juce::Rectangle<float> discArea, bloomArea;
    std::array<BloomTile, kBloomTiles> bloomTiles;
    std::vector<uint8_t> bloomMask, bloomPosition, bloomTileIndex;   // per pixel: blurred sweep, position, tile
    int bloomSize = 0;
    bool bloomReady = false, bloomTinted = false;
    juce::Colour bloomPrimary, bloomSecondary;

    // animation state
    double lastFrameMs = 0.0;
    float presence = 0.0f;         // 0 at MAGIC 0 -> 1 when engaged (aura, bloom, dots fade with it)
    float energy = 0.0f;           // smoothed wet RMS mapped to 0..1
    float activity = 0.0f;         // smoothed max (echo, space)
    float echoAmount = 0.0f;       // smoothed echo activity (ripples)
    float auraSize = 0.0f;
    float throwLevel = 0.0f;
    float peakTrack = 1.0e-3f;
    float rotation = 0.0f;         // slow drift of the aura (radians)
    float lastRawPhase = 0.0f, beatsUnwrapped = 0.0f, beatsShown = 0.0f;
    bool phaseInitialised = false;
    float dotsAlpha = 0.0f, bloomLevel = 0.0f;
    float rippleDelayFrames = 22.0f;
    std::array<float, kAuraPoints> auraRaw {}, auraShape {}, auraOffsets {}, scratchA {}, unitX {}, unitY {};
    std::array<std::array<float, kAuraPoints>, kHistory> auraHistory {};
    int historyHead = 0;
    float auraMaxOffset = 0.0f, lastDirtyRadius = 0.0f;
    float rippleAlphaA = 0.0f, rippleAlphaB = 0.0f;

    // last painted state (repaint thresholds)
    float paintedBloom = -1.0f, paintedBeats = -1.0f, paintedThrow = -1.0f, paintedDots = -1.0f;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MagicKnob)
};
