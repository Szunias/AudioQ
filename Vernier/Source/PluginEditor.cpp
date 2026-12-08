#include "PluginEditor.h"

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
        settingsKey.onClick = [this] { owner.showAnalyzerMenu(); };
        tableKey.onToggle = [this]
        {
            owner.tableShown = ! owner.tableShown;
            tableKey.setToggleState (owner.tableShown, juce::dontSendNotification);
            owner.layoutCanvas();
            owner.saveUiState();
        };
        matchKey.onToggle = [this] { setTool (owner.tools.getTool() == ToolsPanel::Tool::match ? ToolsPanel::Tool::none : ToolsPanel::Tool::match); };
        collideKey.onToggle = [this] { setTool (owner.tools.getTool() == ToolsPanel::Tool::collisions ? ToolsPanel::Tool::none : ToolsPanel::Tool::collisions); };
        sketchKey.onToggle = [this]
        {
            owner.display.setSketchMode (! owner.display.isSketchMode());
            sketchKey.setToggleState (owner.display.isSketchMode(), juce::dontSendNotification);
        };
        owner.display.onSketchApplied = [this] { owner.display.setSketchMode (false); sketchKey.setToggleState (false, juce::dontSendNotification); };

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

    const float s = (float) (double) proc.getUiState().getProperty ("scale", 1.0);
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
    proc.getUiState().setProperty ("scale", s, nullptr);
}

void VernierAudioProcessorEditor::layoutCanvas()
{
    header.setBounds (0, 0, kDesignW, 48);
    toolbar->setBounds (0, 50, kDesignW, 28);
    const juce::Rectangle<int> graph (12, 80, kDesignW - 24, 420);
    auto area = graph;
    table.setVisible (tableShown);
    if (tableShown)
    {
        table.setBounds (area.removeFromBottom (190));
        area.removeFromBottom (6);
    }
    tools.setBounds (graph.getRight() - 300, area.getY(), 300, area.getHeight());
    display.setBounds (tools.isVisible() ? area.withTrimmedRight (306) : area);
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
void VernierAudioProcessorEditor::showAnalyzerMenu()
{
    auto v = display.getAnalyzerView();
    juce::PopupMenu m, ranges;
    for (int r : { 60, 90, 120 })
        ranges.addItem (100 + r, juce::String (r) + " dB", true, (int) v.rangeDb == r);
    m.addSubMenu ("Analyser range", ranges);
    m.addItem (1, "Resonance markers", true, v.resonances);
    m.addSeparator();
    auto settings = proc.getAnalysis().analyzer (VernierAudioProcessor::AnalysisHub::post).getSettings();
    juce::PopupMenu speed, res, tilt;
    static const double decays[] = { 10.0, 30.0, 60.0, 120.0 };
    static const char* const decayNames[] = { "Slow", "Medium", "Fast", "Very fast" };
    for (int i = 0; i < 4; ++i) speed.addItem (200 + i, decayNames[i], true, std::abs (settings.decayDbPerSec - decays[i]) < 0.5);
    for (int o : { 12, 13, 14, 15 }) res.addItem (300 + o, juce::String (1 << o) + " points", true, settings.fftOrder == o);
    for (double t : { 0.0, 3.0, 4.5, 6.0 }) tilt.addItem (400 + (int) (t * 10), juce::String (t, 1) + " dB/oct", true, std::abs (settings.tiltDbPerOct - t) < 0.01);
    m.addSubMenu ("Speed", speed);
    m.addSubMenu ("Resolution", res);
    m.addSubMenu ("Tilt", tilt);
    m.addItem (2, "Peak hold", true, settings.peakHold);

    juce::Component::SafePointer<VernierAudioProcessorEditor> safe (this);
    m.showMenuAsync (juce::PopupMenu::Options(), [safe] (int r)
    {
        if (safe == nullptr || r == 0) return;
        auto view = safe->display.getAnalyzerView();
        auto& hub = safe->proc.getAnalysis();
        auto apply = [&hub] (auto change)
        {
            for (int s = 0; s < VernierAudioProcessor::AnalysisHub::numSources; ++s)
            {
                auto& a = hub.analyzer ((VernierAudioProcessor::AnalysisHub::Source) s);
                auto st = a.getSettings();
                change (st);
                a.setSettings (st);
            }
        };
        if (r == 1) view.resonances = ! view.resonances;
        else if (r == 2) apply ([] (vernier::dsp::AnalyzerSettings& st) { st.peakHold = ! st.peakHold; });
        else if (r >= 400) { const double t = (r - 400) / 10.0; apply ([t] (vernier::dsp::AnalyzerSettings& st) { st.tiltDbPerOct = t; }); }
        else if (r >= 300) { const int o = r - 300; apply ([o] (vernier::dsp::AnalyzerSettings& st) { st.fftOrder = o; }); }
        else if (r >= 200) { static const double d[] = { 10.0, 30.0, 60.0, 120.0 }; const double v = d[r - 200]; apply ([v] (vernier::dsp::AnalyzerSettings& st) { st.decayDbPerSec = v; }); }
        else if (r >= 100) view.rangeDb = (float) (r - 100);
        safe->display.setAnalyzerView (view);
        safe->saveUiState();
    });
}

void VernierAudioProcessorEditor::saveUiState()
{
    auto ui = proc.getUiState();
    const auto v = display.getAnalyzerView();
    ui.setProperty ("range", display.getRangeDb(), nullptr);
    ui.setProperty ("aPre", v.pre, nullptr);
    ui.setProperty ("aPost", v.post, nullptr);
    ui.setProperty ("aSc", v.sidechain, nullptr);
    ui.setProperty ("aRange", v.rangeDb, nullptr);
    ui.setProperty ("aRes", v.resonances, nullptr);
    ui.setProperty ("table", tableShown, nullptr);
    const auto st = proc.getAnalysis().analyzer (VernierAudioProcessor::AnalysisHub::post).getSettings();
    ui.setProperty ("aOrder", st.fftOrder, nullptr);
    ui.setProperty ("aTilt", st.tiltDbPerOct, nullptr);
    ui.setProperty ("aDecay", st.decayDbPerSec, nullptr);
    ui.setProperty ("aHold", st.peakHold, nullptr);
}

void VernierAudioProcessorEditor::loadUiState()
{
    auto ui = proc.getUiState();
    display.setRangeDb ((float) (double) ui.getProperty ("range", 12.0));
    EqDisplay::AnalyzerView v;
    v.pre = ui.getProperty ("aPre", true);
    v.post = ui.getProperty ("aPost", true);
    v.sidechain = ui.getProperty ("aSc", true);
    v.rangeDb = (float) (double) ui.getProperty ("aRange", 90.0);
    v.resonances = ui.getProperty ("aRes", true);
    display.setAnalyzerView (v);
    tableShown = ui.getProperty ("table", false);
    vernier::dsp::AnalyzerSettings st;
    st.fftOrder = juce::jlimit (12, 15, (int) ui.getProperty ("aOrder", 13));
    st.tiltDbPerOct = (double) ui.getProperty ("aTilt", 4.5);
    st.decayDbPerSec = (double) ui.getProperty ("aDecay", 30.0);
    st.peakHold = ui.getProperty ("aHold", false);
    for (int s = 0; s < VernierAudioProcessor::AnalysisHub::numSources; ++s)
        proc.getAnalysis().analyzer ((VernierAudioProcessor::AnalysisHub::Source) s).setSettings (st);
}

//==============================================================================
juce::AudioProcessorEditor* VernierAudioProcessor::createEditor()
{
    return new VernierAudioProcessorEditor (*this);
}
