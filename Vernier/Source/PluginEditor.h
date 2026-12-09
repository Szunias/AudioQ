#pragma once

#include "PluginProcessor.h"
#include "ui/LookAndFeel.h"
#include "ui/BandModel.h"
#include "ui/EqDisplay.h"
#include "ui/BandEditor.h"
#include "ui/OutputPanel.h"
#include "ui/HeaderBar.h"
#include "ui/BandTable.h"
#include "ui/ToolsPanel.h"

/**
    VERNIER editor: a 1100 x 700 design canvas scaled as a whole (75 - 200 %).

        header        presets, A/B, undo, mode, bypass
        toolbar       display range, analyser sources / freeze / settings, TABLE, MATCH, COLLISIONS, SKETCH
        display       the EQ graph (the band table takes its lower part when shown; MATCH / COLLISIONS slide in
                      from the right)
        band | output the selected band's controls and the output section

    A 60 Hz timer drives the analysis hub and the views. The display settings and the editor size are saved in
    the processor's UI state.
*/
class VernierAudioProcessorEditor : public juce::AudioProcessorEditor,
                                    private juce::Timer
{
public:
    static constexpr int kDesignW = 1100, kDesignH = 700;

    explicit VernierAudioProcessorEditor (VernierAudioProcessor&);
    ~VernierAudioProcessorEditor() override;

    void paint (juce::Graphics&) override;
    void resized() override;

    /** One UI frame (tests call it directly). */
    void frame();

    /** View switches, as the toolbar keys do them (tests and snapshots). */
    void selectBand (int band) { state.select (band); }
    void showTable (bool shown);
    void showTool (ToolsPanel::Tool t);

private:
    class Toolbar;
    void timerCallback() override { frame(); }
    void setScale (float s);
    void layoutCanvas();
    void saveUiState();
    void loadUiState();
    void showAnalyzerMenu (juce::Component& target);

    VernierAudioProcessor& proc;
    VernierLookAndFeel lnf;
    BandModel model;
    EditorState state;

    juce::Component canvas;
    HeaderBar header;
    std::unique_ptr<Toolbar> toolbar;
    EqDisplay display;
    BandTable table;
    ToolsPanel tools;
    BandEditor bandEditor;
    OutputPanel output;

    bool tableShown = false;
    double lastFrameMs = 0.0;
    int frameCounter = 0;
    juce::TooltipWindow tooltipWindow { this, 600 };
    std::unique_ptr<juce::ComponentBoundsConstrainer> constrainer;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (VernierAudioProcessorEditor)
};
