#include "ControlStrip.h"
#include "../PluginProcessor.h"

namespace
{
    juce::StringArray listenLabels()
    {
        juce::StringArray labels { "Output", "Removed", "Model" };
        labels.add (juce::String (juce::CharPointer_UTF8 ("Input\xe2\x89\x88")));   // Input≈ (level-matched)
        return labels;
    }

    // Layout at 1x. Knobs share one caption line and one value line.
    constexpr int kKnobTop  = 22;     // caption line of every knob and of the first segmented row
    constexpr int kKnobH    = 108;    // caption 14 + knob area 78 + value 16
    constexpr int kHeroBox  = 76;     // Reduction
    constexpr int kKnobBox  = 58;     // standard knobs (52 px arc)
    constexpr int kSmallBox = 46;     // Ref gate (40 px arc)
    constexpr int kCaptionH = 12;
    constexpr int kSegH     = 21;
    constexpr int kRowGap   = 4;      // between stacked segmented rows
    constexpr int kGap      = 10;     // between knob runs and segmented columns
    constexpr int kSegColW  = 112;
    constexpr int kListenW  = 194;
}

//==============================================================================
ControlStrip::ControlStrip (GoboAudioProcessor& p)
    : state (p.getAPVTS()),
      reduction  (state, ids::reduction, "Reduction",
                  "How far the modelled bleed is turned down. Full = complete subtraction; partial values are exact linear rebalancing.",
                  theme::amber),
      residual   (state, ids::residual, "Residual",
                  "Cleans up what the linear model leaves behind. 0 % is strictly linear; more removes more, at some risk to the wanted sound."),
      floorKnob  (state, ids::floor, "Floor",
                  "The deepest cut the residual clean-up may make in any band. Keeps the wanted source natural."),
      speed      (state, ids::speed, "Speed",
                  "How quickly the model follows changes in the room or mic position. Slower is steadier and deeper; faster follows movement."),
      pathLength (state, ids::pathLength, "Path length",
                  "How much of the room's echo tail the model covers. Longer reaches more reverb; shorter settles faster."),
      proximity  (state, ids::proximity, "Proximity",
                  "Close mic only: caps how strong the learned path may get, so GOBO never cancels the wanted source itself."),
      refGate    (state, ids::refGate, "Ref gate",
                  "Below this sidechain level GOBO stops learning and keeps the path. The tick on the arc shows the live reference level."),
      mix        (state, ids::mix, "Mix",
                  "Blend between the latency-matched input (0 %) and GOBO's output (100 %)."),
      output     (state, ids::outputGain, "Output",
                  "Output level after processing."),
      lookahead  (state, ids::lookahead, { "0", "1", "3", "10" },
                  "Lets the model start before the reference, for a reference that arrives late. Latency never changes."),
      source     (state, ids::sourceType, { "Playback", "Close mic" },
                  "What is bleeding in. Playback: a recorded or electrical feed (beat, click, wedge). Close mic: another live mic (enables Proximity)."),
      reference  (state, ids::refMode, { "Auto", "Mono", "Dual" },
                  "How a stereo sidechain is modelled. Auto moves between Mono (L+R summed) and Dual (L and R separately); a mono sidechain is always Mono."),
      listen     (state, ids::listen, listenLabels(),
                  "What you hear: the cleaned Output, only what is Removed, the Model of the bleed, or the latency-matched Input.")
{
    // Reduction runs from 0 dB down to Full (-60 dB). Show it the way it is felt: more
    // reduction turns further clockwise with a longer amber arc, so "Full" ends the arc.
    // Only the slider's own mapping is mirrored; the attachment still exchanges plain dB.
    if (auto* param = state.getParameter (ids::reduction))
    {
        const auto range = param->getNormalisableRange();
        reduction.getSlider().setNormalisableRange ({ (double) range.start, (double) range.end,
            [range] (double, double, double proportion) { return (double) range.convertFrom0to1 ((float) (1.0 - proportion)); },
            [range] (double, double, double value)      { return 1.0 - (double) range.convertTo0to1 ((float) value); },
            [range] (double, double, double value)      { return (double) range.snapToLegalValue ((float) value); } });
    }

    reductionValue = state.getRawParameterValue (ids::reduction);
    residualValue  = state.getRawParameterValue (ids::residual);
    sourceValue    = state.getRawParameterValue (ids::sourceType);
    listenValue    = state.getRawParameterValue (ids::listen);
    gateParam      = dynamic_cast<juce::RangedAudioParameter*> (state.getParameter (ids::refGate));

    groups = { Group { "Remove", {} }, Group { "Model", {} }, Group { "Output", {} } };
    captions[0] = { "Lookahead", "ms", {} };
    captions[1] = { "Source", {}, {} };
    captions[2] = { "Reference", {}, {} };
    captions[3] = { "Listen", {}, {} };

    // Tab walks the strip left to right, the stacked segmented controls top to bottom
    int order = 1;
    for (auto* c : std::initializer_list<juce::Component*> { &reduction, &residual, &floorKnob, &speed, &pathLength,
                                                            &lookahead, &source, &reference, &proximity, &refGate,
                                                            &listen, &mix, &output })
    {
        addAndMakeVisible (c);
        c->setExplicitFocusOrder (order++);
    }

    setTitle ("Controls");
    updateListen (juce::roundToInt (listenValue->load()));
}

ControlStrip::~ControlStrip() = default;

//==============================================================================
void ControlStrip::placeKnob (ArcKnob& knob, juce::Rectangle<int> slot, int knobBox)
{
    // The slot is wide enough for the value text; the knob itself is a centred square.
    knob.setBounds (slot);
    auto& s = knob.getSlider();
    s.setBounds (s.getBounds().withSizeKeepingCentre (juce::jmin (knobBox, s.getWidth()), juce::jmin (knobBox, s.getHeight())));
}

void ControlStrip::resized()
{
    // Slot widths come from the value text they must hold ("-20.0 dB", "-70.0 dBFS");
    // whatever is left over becomes equal padding inside each group.
    struct Item { ArcKnob* knob; int width; int box; };   // knob == nullptr: a segmented column
    const std::array<std::vector<Item>, 3> runs {{
        { { &reduction, 84, kHeroBox }, { &residual, 58, kKnobBox }, { &floorKnob, 62, kKnobBox } },
        { { &speed, 58, kKnobBox }, { &pathLength, 58, kKnobBox }, { nullptr, kSegColW, 0 },
          { &proximity, 62, kKnobBox }, { &refGate, 72, kSmallBox } },
        { { nullptr, kListenW, 0 }, { &mix, 58, kKnobBox }, { &output, 62, kKnobBox } },
    }};

    // segmented columns get a gap on both sides; knobs sit flush (their slots carry the air)
    int fixed = 0, gaps = 0;
    for (const auto& run : runs)
        for (size_t i = 0; i < run.size(); ++i)
        {
            fixed += run[i].width;
            if (run[i].knob == nullptr)
                gaps += (i > 0 ? 1 : 0) + (i + 1 < run.size() ? 1 : 0);
        }
    const int pad = juce::jmax (4, (getWidth() - fixed - gaps * kGap) / 6);

    int x = 0;
    for (size_t g = 0; g < runs.size(); ++g)
    {
        const int groupX = x;
        x += pad;
        for (size_t i = 0; i < runs[g].size(); ++i)
        {
            const auto& item = runs[g][i];
            if (item.knob != nullptr)
            {
                placeKnob (*item.knob, { x, kKnobTop, item.width, kKnobH }, item.box);
                x += item.width;
                continue;
            }

            if (i > 0) x += kGap;
            if (g == 1)
            {
                // Lookahead / Source / Reference, caption above each
                int y = kKnobTop;
                Segmented* segs[] = { &lookahead, &source, &reference };
                for (int row = 0; row < 3; ++row)
                {
                    captions[(size_t) row].area = { x, y, item.width, kCaptionH };
                    segs[row]->setBounds (x, y + kCaptionH + 1, item.width, kSegH);
                    y += kCaptionH + 1 + kSegH + kRowGap;
                }
            }
            else
            {
                captions[3].area = { x, kKnobTop, item.width, kCaptionH };
                listen.setBounds (x, kKnobTop + kCaptionH + 1, item.width, kSegH);
                listenHintArea = { x, listen.getBottom() + 6, item.width, 30 };
            }
            x += item.width;
            if (i + 1 < runs[g].size()) x += kGap;
        }
        x += pad;
        groups[g].area = { groupX, 0, (g + 1 == runs.size() ? getWidth() : x) - groupX, getHeight() };
    }

    // Where the Ref gate knob's arc is, for the live reference tick (mirrors drawRotarySlider)
    auto& s = refGate.getSlider();
    const auto sb = getLocalArea (&s, s.getLocalBounds()).toFloat();
    gateCentre = sb.getCentre();
    gateRadius = (juce::jmin (sb.getWidth(), sb.getHeight()) - 6.0f) * 0.5f;
    const auto rotary = s.getRotaryParameters();
    gateStartAngle = rotary.startAngleRadians;
    gateEndAngle   = rotary.endAngleRadians;
}

//==============================================================================
void ControlStrip::paint (juce::Graphics& g)
{
    theme::drawPanel (g, getLocalBounds().toFloat());

    for (size_t i = 0; i < groups.size(); ++i)
    {
        const auto& group = groups[i];
        if (i > 0)
        {
            g.setColour (theme::hairline);
            g.fillRect (group.area.getX(), 10, 1, getHeight() - 20);
        }
        theme::drawSectionLabel (g, group.label, { group.area.getX() + 12, 6, 120, 12 });
    }

    const auto captionFont = theme::ui (11.0f);
    g.setFont (captionFont);
    for (const auto& c : captions)
    {
        g.setColour (theme::textDim);
        g.drawText (c.text, c.area, juce::Justification::centredLeft, false);
        if (c.unit.isNotEmpty())
        {
            const float w = juce::GlyphArrangement::getStringWidth (captionFont, c.text + " ");
            g.setColour (theme::textFaint);
            g.drawText (c.unit, c.area.withTrimmedLeft ((int) std::ceil (w)), juce::Justification::centredLeft, false);
        }
    }

    g.setColour (theme::textDim);
    g.setFont (theme::ui (10.5f));
    g.drawFittedText (listenHint, listenHintArea, juce::Justification::topLeft, 2, 1.0f);
}

void ControlStrip::paintOverChildren (juce::Graphics& g)
{
    if (gateMarker < 0.0f)
        return;

    // A short radial tick just outside the Ref gate arc: amber while the reference is
    // above the gate, faint below it.
    const float a = gateStartAngle + gateMarker * (gateEndAngle - gateStartAngle);
    const juce::Point<float> dir (std::sin (a), -std::cos (a));
    juce::Path tick;
    tick.startNewSubPath (gateCentre + dir * (gateRadius + 3.0f));
    tick.lineTo (gateCentre + dir * (gateRadius + 6.5f));
    g.setColour (gateMarkerActive ? theme::amber : theme::textFaint);
    g.strokePath (tick, juce::PathStrokeType (1.8f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
}

juce::Rectangle<int> ControlStrip::gateMarkerBounds() const
{
    return juce::Rectangle<float> (2.0f * (gateRadius + 9.0f), 2.0f * (gateRadius + 9.0f))
               .withCentre (gateCentre).getSmallestIntegerContainer();
}

//==============================================================================
void ControlStrip::updateListen (int index)
{
    index = juce::jlimit (0, 3, index);
    if (index == listenIndex)
        return;
    listenIndex = index;

    // The selected segment carries the colour of what you hear: cyan = clean output,
    // amber = bleed (removed / model), grey = the raw input.
    static const char* const hints[] = {
        "Hearing the cleaned mic.",
        "Hearing only what GOBO takes out. Switch back to Output before you bounce.",
        "Hearing GOBO's estimate of the bleed. Switch back to Output before you bounce.",
        "Hearing the input, latency- and level-matched, for a fair A/B.",
    };
    listenHint = hints[index];
    listen.setAccent (index == GoboParams::output ? theme::cyan
                    : index == GoboParams::input  ? theme::micLine
                                                  : theme::amber);
    repaint (listenHintArea);
}

void ControlStrip::setTelemetry (const GoboTelemetry& t)
{
    // Dim what currently has no effect (still adjustable; the tooltip says why)
    proximity.setDimmed (juce::roundToInt (sourceValue->load()) != GoboParams::closeMic);
    const bool removes = reductionValue->load() < -0.05f;          // 0 dB = analyse only
    residual.setDimmed (! removes);
    floorKnob.setDimmed (! removes || residualValue->load() <= 0.005f);

    updateListen (juce::roundToInt (listenValue->load()));

    // Reference level tick on the Ref gate arc, with meter ballistics (instant rise, ~24 dB/s fall)
    float marker = -1.0f;
    if (t.refConnected && gateParam != nullptr)
    {
        const float level = std::isfinite (t.refLevelDb) ? t.refLevelDb : -120.0f;
        gateLevelDb = level > gateLevelDb ? level : juce::jmax (level, gateLevelDb - 0.8f);
        const auto& range = gateParam->getNormalisableRange();
        marker = std::round (range.convertTo0to1 (juce::jlimit (range.start, range.end, gateLevelDb)) * 240.0f) / 240.0f;
    }
    else
    {
        gateLevelDb = -120.0f;
    }

    if (! juce::exactlyEqual (marker, gateMarker) || t.refActive != gateMarkerActive)
    {
        gateMarker = marker;
        gateMarkerActive = t.refActive;
        repaint (gateMarkerBounds());
    }
}
