#pragma once

#include "BandModel.h"
#include "Controls.h"
#include "EqDisplay.h"

/**
    Side sheet over the display, one of two tools:

    EQ MATCH - learn this track's spectrum and a reference (the side-chain, or another VERNIER instance's
    track), preview the difference on the display, and apply it as bands (one undo step). Amount, band count
    and smoothing are chosen before applying.

    COLLISIONS - the other VERNIER instances in this session; pick one and the display marks where the two
    tracks mask each other (both loud, close in level). CARVE drops a gentle cut where the masking is worst.
*/
class ToolsPanel : public juce::Component
{
public:
    enum class Tool { none, match, collisions };

    ToolsPanel (BandModel&, EditorState&, EqDisplay&);
    void setTool (Tool);
    Tool getTool() const noexcept { return tool; }
    void refresh();   // ~60 Hz

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    void learnFrame();
    void applyMatch();
    void carve();
    void pickInstance (bool forMatch);
    void updateReferenceKey();
    std::vector<vernier::dsp::InstanceRegistry::Entry> others() const;

    BandModel& model;
    EditorState& state;
    EqDisplay& display;
    VernierAudioProcessor& proc;
    Tool tool = Tool::none;

    // match
    vctl::ChoiceKeys sourceKeys { juce::StringArray { "SIDE-CHAIN", "INSTANCE" } };
    vctl::MenuKey instanceKey { "REFERENCE" };
    vctl::LedKey learnKey { "LEARN" };
    vctl::ChoiceKeys amountKeys { juce::StringArray { "25%", "50%", "75%", "100%" } };
    vctl::ChoiceKeys bandsKeys { juce::StringArray { "6", "9", "12", "16" } };
    vctl::ChoiceKeys smoothKeys { juce::StringArray { "1/6", "1/3", "1 OCT" } };
    vctl::TextKey applyKey { "APPLY AS BANDS" }, resetKey { "RESET" };
    bool learning = false;
    double learnedSeconds = 0.0;
    int framesCur = 0, framesRef = 0;
    std::array<double, vernier::dsp::kRegistryBins> sumCur {}, sumRef {};
    int matchInstance = -1;
    juce::String matchInstanceName;

    // collisions
    vctl::MenuKey otherKey { "OTHER TRACK" };
    vctl::TextKey carveKey { "CARVE" };
    int collideWith = -1;
    juce::String collideName;
    std::vector<float> severity;
    int frame = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ToolsPanel)
};
