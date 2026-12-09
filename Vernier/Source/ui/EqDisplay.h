#pragma once

#include "BandModel.h"
#include "../dsp/CurveFit.h"

/**
    The EQ display: frequency axis 10 Hz - 30 kHz (log), the EQ scale (+-range dB) on the left and the analyser
    scale (dBFS) on the right.

    Draws the analyser (pre: dim fill, post: line, side-chain: line), the collision overlay, resonance markers,
    each band's own curve in its colour, the summed curve (and dashed L / R / M / S curves when bands use those
    placements), dynamic bands' live curves (shaded down to the static curve) and ranges, the band nodes (at the
    gain the engine applies, which tops out at +-30 dB) and, with the piano roll on, a keyboard along the bottom.

    Mouse: double-click empty space adds a band (a cut near the ends of the range); drag a node to move it
    (Shift fine, Alt drags Q, on cuts and notches the vertical drag is Q; with the piano roll, Ctrl+Alt lands on
    semitones); wheel over a node = Q; double-click a node turns it on / off; right-click a node for its menu
    (with several bands selected it edits them all); drag on empty space selects a group (then drag any selected
    node to move them all); click a resonance marker to drop a cut on it (the marker hides while a cut sits on
    it). With Sketch on, draw how the curve should go over a stretch and VERNIER adds bands that bend it there.
    Keys: arrows move the selected band (Shift fine; with the piano roll, Ctrl+Left / Right go to the next
    semitone), Delete removes it, S solos it, Escape deselects. Every edit is one undo step (a run of wheel turns
    or arrow presses too).
*/
class EqDisplay : public juce::Component,
                  public juce::TooltipClient,
                  private juce::ChangeListener,
                  private juce::Timer
{
public:
    EqDisplay (BandModel&, EditorState&);
    ~EqDisplay() override;

    /** Called by the editor every frame (~60 Hz) after the analysis hub has been updated. */
    void refresh();

    // display settings (saved in the UI state by the editor)
    void setRangeDb (float r);
    float getRangeDb() const noexcept { return rangeDb; }
    struct AnalyzerView { bool pre = true, post = true, sidechain = true, freeze = false, resonances = true; float rangeDb = 90.0f; };
    void setAnalyzerView (const AnalyzerView& v) { analyzerView = v; repaint(); }
    const AnalyzerView& getAnalyzerView() const noexcept { return analyzerView; }

    /** Sketch mode on / off (also Escape turns it off); onSketchModeChanged reports every change, for the SKETCH key. */
    void setSketchMode (bool on);
    bool isSketchMode() const noexcept { return sketchMode; }
    std::function<void (bool active)> onSketchModeChanged;
    std::function<void()> onSketchApplied;

    /** Audition while dragging: pressing a node solos its band until the mouse is let go (or Escape), then the solo
        goes back to what it was. onAuditionOnDragChanged reports a change made from the band menu (to be saved). */
    void setAuditionOnDrag (bool on) { auditionOnDrag = on; }
    bool getAuditionOnDrag() const noexcept { return auditionOnDrag; }
    std::function<void (bool on)> onAuditionOnDragChanged;

    /** Piano roll: a keyboard (A0 - C8) along the bottom of the plot; Ctrl+Alt node drags land on semitones and
        Ctrl+Left / Right move the selected bands to the next semitone. */
    void setPianoRoll (bool on) { pianoRoll = on; repaint(); }
    bool getPianoRoll() const noexcept { return pianoRoll; }

    /** What the readout box at the top left shows now: a notice (a sketch short of free slots) for a few seconds,
        else the band or the point under the mouse; empty when it is hidden. */
    juce::String readoutText() const;

    /** Collision overlay: severity 0..1 per registry bin (empty = none) and the other track's name. */
    void setCollisions (std::vector<float> severity, juce::String otherName);

    /** A target curve to preview (EQ match), dB at the given frequencies; empty clears it. */
    void setPreview (std::vector<double> f, std::vector<double> db) { previewFreqs = std::move (f); previewDb = std::move (db); repaint(); }

    /** The summed stereo curve (dB) at arbitrary frequencies (for EQ match / sketch). */
    void currentCurve (const double* freqs, int n, double* outDb) const;

    // geometry helpers (also used by the band table for colours / readouts)
    static juce::String noteName (double hz);

    //==============================================================================
    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseDoubleClick (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    bool keyPressed (const juce::KeyPress&) override;
    void focusLost (FocusChangeType) override;
    juce::String getTooltip() override;

private:
    static constexpr int kPoints = 480;
    static constexpr double kMinHz = 10.0, kMaxHz = 30000.0;

    void changeListenerCallback (juce::ChangeBroadcaster*) override { repaint(); }
    void timerCallback() override { endRun(); }

    // mapping
    float xForFreq (double f) const noexcept;
    double freqForX (float x) const noexcept;
    float yForGain (double db) const noexcept;
    double gainForY (float y) const noexcept;
    float yForLevel (double dbfs) const noexcept;
    double levelForY (float y) const noexcept;

    // model / curves
    void updateCurves (bool force);
    static double curveAt (const float* db, double f) noexcept;
    void dropGoneBands();
    juce::Point<float> nodePosition (int b) const;
    int nodeAt (juce::Point<float>) const;
    bool isCut (double hz) const;
    int resonanceAt (juce::Point<float>) const;
    void startNodeDrag (const juce::MouseEvent&);
    void setDragged (int band, const char* id, float plain);
    void endNodeDrag();
    void endRunEdit (const juce::String& name);
    void endRun();
    void showBandMenu (int b);
    void applyBandMenu (int clicked, const std::vector<int>& bands, int result);
    void deleteSelected();
    void addBandAt (juce::Point<float>);
    void applySketch();
    void showNotice (const juce::String&);
    void nudgeSelected (double freqFactor, double gainDelta, int noteStep = 0);
    void startAudition (int band);
    void endAudition();

    void drawGrid (juce::Graphics&);
    void drawKeyboard (juce::Graphics&);
    void drawAnalyzer (juce::Graphics&);
    void drawCollisions (juce::Graphics&);
    void drawCurves (juce::Graphics&);
    void drawNodes (juce::Graphics&);
    void drawReadout (juce::Graphics&);
    juce::Point<float> curvePoint (const float* db, int i) const;
    juce::Path curvePath (const float* db, bool closeToZero) const;
    juce::Path activePath (const float* db) const;

    BandModel& model;
    EditorState& state;
    VernierAudioProcessor& proc;

    juce::Rectangle<float> plot;
    float rangeDb = 12.0f;
    AnalyzerView analyzerView;

    std::array<double, kPoints> freqs {};
    std::array<BandModel::Band, vparams::kNumBands> bandsShown {};
    std::array<std::array<float, kPoints>, vparams::kNumBands> bandDb {};
    std::array<std::array<float, kPoints>, vparams::kNumBands> liveDb {};
    std::array<float, vparams::kNumBands> liveOffset {};
    std::array<float, kPoints> mainDb {};
    std::array<std::array<float, kPoints>, 5> placeDb {};   // stereo + L / R / M / S partial sums
    std::array<bool, 5> placeUsed {};
    vernier::ProcMode modeShown = vernier::ProcMode::zeroLatency;
    double gainScaleShown = 1.0, srShown = 0.0;
    bool curvesValid = false;

    std::array<float, kPoints> preDb {}, postDb {}, scDb {};
    bool analyzerValid = false;
    std::array<vernier::dsp::SpectrumAnalyzer::Peak, 6> peaks {};
    int numPeaks = 0;
    // output meter (right margin, on the analyser's dBFS scale)
    std::array<float, 2> meterDb { -120.0f, -120.0f }, meterHoldDb { -120.0f, -120.0f };
    std::array<double, 2> meterHoldTime {};
    void updateMeter();
    void drawMeter (juce::Graphics&);
    juce::Rectangle<float> meterBounds() const;

    std::vector<double> previewFreqs, previewDb;
    std::vector<float> collisionSeverity;
    juce::String collisionName;

    // interaction
    enum class Drag { none, node, box, sketch };
    Drag drag = Drag::none;
    juce::Point<float> dragStart, mousePos;
    bool mouseInside = false, dragFine = false, dragQ = false;
    struct Start { int band; float freq, gain, q; };
    std::vector<Start> dragStartValues;
    std::vector<juce::RangedAudioParameter*> dragGestures;   // opened as the drag moves them, held until mouse up
    juce::String pendingEditName;   // an edit opened by a spectrum grab, closed on mouse up
    bool resonanceGrabbed = false;  // the last press cut a resonance: the second press of a double-click is ignored
    juce::String runName;           // the run of wheel turns / arrow presses going on, one undo step ("" = none)
    juce::Rectangle<float> box;
    bool sketchMode = false;
    std::vector<juce::Point<float>> sketchPoints;
    juce::String notice;            // shown in the readout box until noticeUntil (ms counter) or the next click
    double noticeUntil = 0.0;
    bool auditionOnDrag = false, pianoRoll = false;
    int auditioned = -1, soloBeforeAudition = -1;   // the band soloed for the drag going on (-1 = none), and the solo before it

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (EqDisplay)
};
