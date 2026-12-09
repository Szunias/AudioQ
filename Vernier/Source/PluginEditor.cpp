#include "PluginEditor.h"

namespace
{
    // the analyser menu's choices (a saved speed is snapped to one of them)
    constexpr int kAnalyserRanges[] = { 60, 90, 120 };
    constexpr double kDecays[] = { 10.0, 30.0, 60.0, 120.0 };
    const char* const kDecayNames[] = { "Slow", "Medium", "Fast", "Very fast" };
    constexpr int kFftOrders[] = { 12, 13, 14, 15 };
    constexpr double kTilts[] = { 0.0, 3.0, 4.5, 6.0 };
}

//==============================================================================
/** The row above the display: range, analyser and the tool keys. */
class VernierAudioProcessorEditor::Toolbar : public juce::Component
{
public:
    explicit Toolbar (VernierAudioProcessorEditor& e) : owner (e)
    {
        for (juce::Component* c : std::initializer_list<juce::Component*> { &rangeKeys, &preKey, &postKey, &scKey, &freezeKey, &settingsKey,
                                                                            &tableKey, &matchKey, &collideKey, &sketchKey })
            addAndMakeVisible (c);
        rangeKeys.setTitle ("Display range");
        rangeKeys.onChange = [this] (int i) { static const float r[] = { 3, 6, 12, 30 }; owner.display.setRangeDb (r[i]); owner.saveUiState(); };
        auto toggleView = [this] (vctl::LedKey& k, bool EqDisplay::AnalyzerView::* member)
        {
            k.onToggle = [this, &k, member]
            {
                auto v = owner.display.getAnalyzerView();
                v.*member = ! (v.*member);
                owner.display.setAnalyzerView (v);
                k.setToggleState (v.*member, juce::dontSendNotification);
                owner.saveUiState();
            };
        };
        toggleView (preKey, &EqDisplay::AnalyzerView::pre);
        toggleView (postKey, &EqDisplay::AnalyzerView::post);
        toggleView (scKey, &EqDisplay::AnalyzerView::sidechain);
        toggleView (freezeKey, &EqDisplay::AnalyzerView::freeze);
        settingsKey.onClick = [this] { owner.showAnalyzerMenu (settingsKey); };
        tableKey.onToggle = [this]
        {
            owner.tableShown = ! owner.tableShown;
            tableKey.setToggleState (owner.tableShown, juce::dontSendNotification);
            owner.layoutCanvas();
            owner.saveUiState();
        };
        matchKey.onToggle = [this] { setTool (owner.tools.getTool() == ToolsPanel::Tool::match ? ToolsPanel::Tool::none : ToolsPanel::Tool::match); };
        collideKey.onToggle = [this] { setTool (owner.tools.getTool() == ToolsPanel::Tool::collisions ? ToolsPanel::Tool::none : ToolsPanel::Tool::collisions); };
        sketchKey.onToggle = [this] { owner.display.setSketchMode (! owner.display.isSketchMode()); };
        // the key follows the mode, whoever changes it (this key, Escape on the display, an applied sketch)
        owner.display.onSketchModeChanged = [this] (bool active) { sketchKey.setToggleState (active, juce::dontSendNotification); };
        owner.display.onSketchApplied = [this] { owner.display.setSketchMode (false); };

        preKey.setTooltip ("Analyser: the input (before the EQ), filled");
        postKey.setTooltip ("Analyser: the output (after the EQ), line");
        scKey.setTooltip ("Analyser: the side-chain input (when the host feeds one)");
        freezeKey.setTooltip ("Freeze the analyser");
        settingsKey.setTooltip ("Analyser speed, resolution, tilt, range, resonance markers");
        tableKey.setTooltip ("Band table: every band and setting in one list");
        matchKey.setTooltip ("EQ match: make this track's spectrum follow a reference");
        collideKey.setTooltip ("Collisions: where this track and another masks each other");
        sketchKey.setTooltip ("Sketch: draw a curve, VERNIER fits bands to it");
    }

    void setTool (ToolsPanel::Tool t)
    {
        owner.tools.setTool (t);
        matchKey.setToggleState (t == ToolsPanel::Tool::match, juce::dontSendNotification);
        collideKey.setToggleState (t == ToolsPanel::Tool::collisions, juce::dontSendNotification);
        owner.layoutCanvas();
    }

    void sync()
    {
        const auto v = owner.display.getAnalyzerView();
        preKey.setToggleState (v.pre, juce::dontSendNotification);
        postKey.setToggleState (v.post, juce::dontSendNotification);
        scKey.setToggleState (v.sidechain, juce::dontSendNotification);
        freezeKey.setToggleState (v.freeze, juce::dontSendNotification);
        const float r = owner.display.getRangeDb();
        rangeKeys.setSelected (r <= 3.0f ? 0 : r <= 6.0f ? 1 : r <= 12.0f ? 2 : 3);
        tableKey.setToggleState (owner.tableShown, juce::dontSendNotification);
    }

    void resized() override
    {
        rangeKeys.setBounds (58, 3, 150, 22);
        preKey.setBounds (290, 3, 58, 22);
        postKey.setBounds (352, 3, 64, 22);
        scKey.setBounds (420, 3, 50, 22);
        freezeKey.setBounds (474, 3, 76, 22);
        settingsKey.setBounds (554, 3, 30, 22);
        tableKey.setBounds (getWidth() - 404, 3, 82, 22);
        matchKey.setBounds (getWidth() - 318, 3, 82, 22);
        collideKey.setBounds (getWidth() - 232, 3, 118, 22);
        sketchKey.setBounds (getWidth() - 110, 3, 98, 22);
    }

    void paint (juce::Graphics& g) override
    {
        g.setFont (Theme::caps (9.0f, 0.08f));
        g.setColour (Theme::textDim);
        g.drawText ("RANGE", juce::Rectangle<float> (12.0f, 3.0f, 44.0f, 22.0f), juce::Justification::centredLeft, false);
        g.drawText ("dB", juce::Rectangle<float> (212.0f, 3.0f, 20.0f, 22.0f), juce::Justification::centredLeft, false);
        g.drawText ("ANALYSER", juce::Rectangle<float> (230.0f, 3.0f, 58.0f, 22.0f), juce::Justification::centredLeft, false);
    }

private:
    VernierAudioProcessorEditor& owner;
    vctl::ChoiceKeys rangeKeys { juce::StringArray { "3", "6", "12", "30" } };
    vctl::LedKey preKey { "PRE" }, postKey { "POST" }, scKey { "SC" }, freezeKey { "FREEZE" };
    vctl::TextKey settingsKey { "..." };
    vctl::LedKey tableKey { "TABLE" }, matchKey { "MATCH" }, collideKey { "COLLISIONS" }, sketchKey { "SKETCH" };
};

//==============================================================================
VernierAudioProcessorEditor::VernierAudioProcessorEditor (VernierAudioProcessor& p)
    : AudioProcessorEditor (&p), proc (p), model (p), header (model), display (model, state), table (model, state),
      tools (model, state, display), bandEditor (model, state), output (model)
{
    setLookAndFeel (&lnf);
    setOpaque (true);
    setWantsKeyboardFocus (false);
    addAndMakeVisible (canvas);
    canvas.setInterceptsMouseClicks (false, true);
    toolbar = std::make_unique<Toolbar> (*this);
    for (juce::Component* c : std::initializer_list<juce::Component*> { &header, toolbar.get(), &display, &bandEditor, &output })
        canvas.addAndMakeVisible (c);
    canvas.addChildComponent (table);
    canvas.addChildComponent (tools);
    header.onScaleChosen = [this] (float s) { setScale (s); };

    loadUiState();
    toolbar->sync();

    constrainer = std::make_unique<juce::ComponentBoundsConstrainer>();
    constrainer->setFixedAspectRatio ((double) kDesignW / (double) kDesignH);
    constrainer->setSizeLimits (kDesignW * 3 / 4, kDesignH * 3 / 4, kDesignW * 2, kDesignH * 2);
    setConstrainer (constrainer.get());
    setResizable (true, true);

    const float s = (float) (double) proc.getUiProperty ("scale", 1.0);
    setSize (juce::roundToInt (kDesignW * juce::jlimit (0.75f, 2.0f, s)), juce::roundToInt (kDesignH * juce::jlimit (0.75f, 2.0f, s)));
    layoutCanvas();
    proc.setEditorIsOpen (true);
    lastFrameMs = juce::Time::getMillisecondCounterHiRes();
    frame();
    startTimerHz (60);
}

VernierAudioProcessorEditor::~VernierAudioProcessorEditor()
{
    stopTimer();
    saveUiState();
    proc.setEditorIsOpen (false);
    proc.setSoloBand (-1);   // an audition ends with the window it was started from
    juce::PopupMenu::dismissAllActiveMenus();   // an open menu draws with lnf, which goes with this editor
    setLookAndFeel (nullptr);
}

void VernierAudioProcessorEditor::setScale (float s)
{
    s = juce::jlimit (0.75f, 2.0f, s);
    setSize (juce::roundToInt (kDesignW * s), juce::roundToInt (kDesignH * s));
}

void VernierAudioProcessorEditor::resized()
{
    const float s = (float) getWidth() / (float) kDesignW;
    canvas.setBounds (0, 0, kDesignW, kDesignH);
    canvas.setTransform (juce::AffineTransform::scale (s));
    proc.setUiProperty ("scale", s);
}

void VernierAudioProcessorEditor::showTable (bool shown)
{
    tableShown = shown;
    toolbar->sync();
    layoutCanvas();
}

void VernierAudioProcessorEditor::showTool (ToolsPanel::Tool t) { toolbar->setTool (t); }

void VernierAudioProcessorEditor::layoutCanvas()
{
    header.setBounds (0, 0, kDesignW, 48);
    toolbar->setBounds (0, 50, kDesignW, 28);
    const juce::Rectangle<int> graph (12, 80, kDesignW - 24, 420);
    // the tools sheet keeps the graph's full height (its MATCH rows need it); the table and the display share the rest
    tools.setBounds (graph.withTrimmedLeft (graph.getWidth() - 300));
    auto area = tools.isVisible() ? graph.withTrimmedRight (306) : graph;
    table.setVisible (tableShown);
    if (tableShown)
    {
        table.setBounds (area.removeFromBottom (190));
        area.removeFromBottom (6);
    }
    display.setBounds (area);
    bandEditor.setBounds (12, 508, 810, 180);
    output.setBounds (830, 508, kDesignW - 842, 180);
}

void VernierAudioProcessorEditor::paint (juce::Graphics& g)
{
    g.fillAll (Theme::bg0);
}

void VernierAudioProcessorEditor::frame()
{
    const double now = juce::Time::getMillisecondCounterHiRes();
    const double dt = juce::jlimit (0.001, 0.25, (now - lastFrameMs) * 0.001);
    lastFrameMs = now;
    proc.updateAnalysis (dt);
    display.refresh();
    bandEditor.refresh();
    output.refresh();
    tools.refresh();
    if (tableShown) table.refresh();
    if (++frameCounter % 6 == 0) header.refresh();
}

//==============================================================================
void VernierAudioProcessorEditor::showAnalyzerMenu (juce::Component& target)
{
    // item ids: 1, 2 the toggles; then one block of 100 per submenu, base + the choice's index
    enum { rangeIds = 100, speedIds = 200, resolutionIds = 300, tiltIds = 400 };
    auto v = display.getAnalyzerView();
    juce::PopupMenu m, ranges;
    for (int i = 0; i < (int) std::size (kAnalyserRanges); ++i)
        ranges.addItem (rangeIds + i, juce::String (kAnalyserRanges[i]) + " dB", true, (int) v.rangeDb == kAnalyserRanges[i]);
    m.addSubMenu ("Analyser range", ranges);
    m.addItem (1, "Resonance markers", true, v.resonances);
    m.addSeparator();
    const auto settings = proc.getAnalysis().getSettings();
    juce::PopupMenu speed, res, tilt;
    for (int i = 0; i < (int) std::size (kDecays); ++i)
        speed.addItem (speedIds + i, kDecayNames[i], true, std::abs (settings.decayDbPerSec - kDecays[i]) < 0.5);
    for (int i = 0; i < (int) std::size (kFftOrders); ++i)
        res.addItem (resolutionIds + i, juce::String (1 << kFftOrders[i]) + " points", true, settings.fftOrder == kFftOrders[i]);
    for (int i = 0; i < (int) std::size (kTilts); ++i)
        tilt.addItem (tiltIds + i, juce::String (kTilts[i], 1) + " dB/oct", true, std::abs (settings.tiltDbPerOct - kTilts[i]) < 0.01);
    m.addSubMenu ("Speed", speed);
    m.addSubMenu ("Resolution", res);
    m.addSubMenu ("Tilt", tilt);
    m.addItem (2, "Peak hold", true, settings.peakHold);
    m.setLookAndFeel (&getLookAndFeel());

    juce::Component::SafePointer<VernierAudioProcessorEditor> safe (this);
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (target), [safe] (int r)
    {
        if (safe == nullptr || r == 0) return;
        auto view = safe->display.getAnalyzerView();
        auto& hub = safe->proc.getAnalysis();
        auto apply = [&hub] (auto change)
        {
            auto st = hub.getSettings();
            change (st);
            hub.setSettings (st);
        };
        // the index of r in the block starting at `base` holding `choices`, or -1
        auto choice = [r] (int base, const auto& choices) { return r >= base && r - base < (int) std::size (choices) ? r - base : -1; };
        if (r == 1) view.resonances = ! view.resonances;
        else if (r == 2) apply ([] (vernier::dsp::AnalyzerSettings& st) { st.peakHold = ! st.peakHold; });
        else if (const int ri = choice (rangeIds, kAnalyserRanges); ri >= 0) view.rangeDb = (float) kAnalyserRanges[ri];
        else if (const int di = choice (speedIds, kDecays); di >= 0) apply ([di] (vernier::dsp::AnalyzerSettings& st) { st.decayDbPerSec = kDecays[di]; });
        else if (const int oi = choice (resolutionIds, kFftOrders); oi >= 0) apply ([oi] (vernier::dsp::AnalyzerSettings& st) { st.fftOrder = kFftOrders[oi]; });
        else if (const int ti = choice (tiltIds, kTilts); ti >= 0) apply ([ti] (vernier::dsp::AnalyzerSettings& st) { st.tiltDbPerOct = kTilts[ti]; });
        safe->display.setAnalyzerView (view);
        safe->saveUiState();
    });
}

void VernierAudioProcessorEditor::saveUiState()
{
    const auto v = display.getAnalyzerView();
    proc.setUiProperty ("range", display.getRangeDb());
    proc.setUiProperty ("aPre", v.pre);
    proc.setUiProperty ("aPost", v.post);
    proc.setUiProperty ("aSc", v.sidechain);
    proc.setUiProperty ("aRange", v.rangeDb);
    proc.setUiProperty ("aRes", v.resonances);
    proc.setUiProperty ("table", tableShown);
    const auto st = proc.getAnalysis().getSettings();
    proc.setUiProperty ("aOrder", st.fftOrder);
    proc.setUiProperty ("aTilt", st.tiltDbPerOct);
    proc.setUiProperty ("aDecay", st.decayDbPerSec);
    proc.setUiProperty ("aHold", st.peakHold);
}

void VernierAudioProcessorEditor::loadUiState()
{
    display.setRangeDb ((float) (double) proc.getUiProperty ("range", 12.0));
    EqDisplay::AnalyzerView v;
    v.pre = proc.getUiProperty ("aPre", true);
    v.post = proc.getUiProperty ("aPost", true);
    v.sidechain = proc.getUiProperty ("aSc", true);
    v.rangeDb = (float) (double) proc.getUiProperty ("aRange", 90.0);
    v.resonances = proc.getUiProperty ("aRes", true);
    display.setAnalyzerView (v);
    tableShown = proc.getUiProperty ("table", false);
    vernier::dsp::AnalyzerSettings st;
    st.fftOrder = juce::jlimit (12, 15, (int) proc.getUiProperty ("aOrder", 13));
    st.tiltDbPerOct = (double) proc.getUiProperty ("aTilt", 4.5);
    // one of the menu's speeds (sessions saved by the overlapping menu ids hold garbage here)
    const auto decay = (double) proc.getUiProperty ("aDecay", 30.0);
    st.decayDbPerSec = 30.0;
    for (const double d : kDecays) if (std::abs (decay - d) < 0.5) st.decayDbPerSec = d;
    st.peakHold = proc.getUiProperty ("aHold", false);
    proc.getAnalysis().setSettings (st);
}

//==============================================================================
juce::AudioProcessorEditor* VernierAudioProcessor::createEditor()
{
    return new VernierAudioProcessorEditor (*this);
}
