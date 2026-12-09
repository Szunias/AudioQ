#pragma once

#include "BandModel.h"

/**
    The band table: every used band in one list (sorted by frequency), every setting editable in place.
    Click a row to select the band; drag a number up / down (Shift fine) or double-click it to type a value;
    click Shape / Slope / Place for a menu; click On / Dyn to toggle. The LIVE column shows a dynamic band's
    current gain change.
*/
class BandTable : public juce::Component, private juce::ChangeListener
{
public:
    BandTable (BandModel&, EditorState&);
    ~BandTable() override;

    void refresh();
    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseDoubleClick (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;

private:
    enum Col { cNum, cOn, cShape, cFreq, cGain, cQ, cSlope, cPlace, cDyn, cThresh, cRange, cRatio, cAttack, cRelease, cLive, numCols };
    void changeListenerCallback (juce::ChangeBroadcaster*) override { repaint(); }
    juce::Rectangle<float> cell (int row, int col) const;
    bool hit (juce::Point<float>, int& row, int& col) const;
    juce::RangedAudioParameter* paramFor (int band, int col) const;
    void rebuildRows();
    void clampScroll();
    void commit();   // the typed value (Return or focus loss), once
    void anchorDrag (juce::RangedAudioParameter&, const juce::MouseEvent&);

    BandModel& model;
    EditorState& state;
    std::vector<int> rows;                 // band indices, sorted by frequency
    std::array<float, numCols> colX {}, colW {};
    std::array<BandModel::Band, vparams::kNumBands> shown {};
    std::array<float, vparams::kNumBands> liveShown {};
    float scroll = 0.0f;

    // editing
    int dragBand = -1, dragCol = -1;
    float dragStartValue = 0.0f, dragStartY = 0.0f;
    bool dragging = false, dragFine = false;
    juce::TextEditor editor;
    int editBand = -1, editCol = -1;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (BandTable)
};
