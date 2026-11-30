#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

/**
    Runs `change` (parameter writes on the message thread) as one undo step of its own.

    APVTS records parameter changes into its undoable tree from a timer, into whichever
    transaction is open at that moment. Without care a button press (HOLD, LEARN, Apply offset,
    a typed value, a preset) lands in the user's previous knob gesture, and one Undo reverts both.
    So: what the timer has not written yet is flushed first (it stays in its own, earlier step),
    the change gets a named transaction and is flushed at once (a gesture that starts right after
    cannot absorb it), and the transaction is closed again so nothing that follows merges into it.
*/
template <typename Change>
void performAsUndoStep (juce::AudioProcessorValueTreeState& state, const juce::String& name, Change&& change)
{
    auto* um = state.undoManager;
    juce::ignoreUnused (state.copyState());   // copyState() flushes pending parameter values into the tree
    if (um != nullptr)
        um->beginNewTransaction (name);

    change();

    juce::ignoreUnused (state.copyState());
    if (um != nullptr)
        um->beginNewTransaction();
}
