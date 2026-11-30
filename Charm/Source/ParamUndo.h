#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <vector>

/**
    Undo history for the user's own edits only.

    The APVTS is built without an undo manager: it would record every change that reaches the value
    tree (host automation, THROW, host bypass), which opens unnamed transactions, wipes Redo and leaves
    Undo stepping through automation. Instead:

      - a UI gesture (begin/endChangeGesture from a knob drag, a click, a typed value) on a tracked
        parameter becomes one step, "Change <name>";
      - Listen, Surprise and preset loads are wrapped in beginCompound()/endCompound(name), so the
        whole edit is one step with that name.

    Host automation sets values without gestures on the plugin side, so it is never recorded. Message
    thread only (gestures from other threads are ignored).
*/
class ParamUndo : private juce::AudioProcessorParameter::Listener
{
public:
    ParamUndo (juce::AudioProcessor& processor, juce::UndoManager& um, const juce::StringArray& excludedIDs)
        : undo (um)
    {
        for (auto* prm : processor.getParameters())
            if (auto* r = dynamic_cast<juce::RangedAudioParameter*> (prm))
                if (! excludedIDs.contains (r->getParameterID()))
                {
                    tracked.push_back ({ r, r->getValue(), r->getValue(), false });
                    r->addListener (this);
                }
    }

    ~ParamUndo() override
    {
        for (auto& t : tracked) t.param->removeListener (this);
    }

    /** Starts an edit of several parameters that undoes as one step (nestable). */
    void beginCompound()
    {
        if (compoundDepth++ == 0)
            for (auto& t : tracked) t.before = t.param->getValue();
    }

    /** Ends the edit; records one step named `name` if anything changed. */
    void endCompound (const juce::String& name)
    {
        if (compoundDepth == 0 || --compoundDepth > 0) return;
        std::vector<Change> changes;
        for (auto& t : tracked)
        {
            const float now = t.param->getValue();
            if (std::abs (now - t.before) > 1.0e-6f) changes.push_back ({ t.param, t.before, now });
        }
        record (std::move (changes), name);
    }

    /** RAII helper for a compound edit. */
    struct Scope
    {
        Scope (ParamUndo& u, juce::String n) : owner (u), name (std::move (n)) { owner.beginCompound(); }
        ~Scope() { owner.endCompound (name); }
        ParamUndo& owner;
        juce::String name;
        JUCE_DECLARE_NON_COPYABLE (Scope)
    };

private:
    // `before`: snapshot for a compound edit; `gestureBefore`: start of the user's own gesture. Kept apart so a
    // Listen/Surprise/preset load landing in the middle of a knob drag cannot erase where the drag started.
    struct Tracked { juce::RangedAudioParameter* param; float before, gestureBefore; bool inGesture; };
    struct Change  { juce::RangedAudioParameter* param; float from, to; };

    class Action : public juce::UndoableAction
    {
    public:
        Action (ParamUndo& o, std::vector<Change> c) : owner (o), changes (std::move (c)) {}
        bool perform() override
        {
            if (firstPerform) { firstPerform = false; return true; }   // the values are already in place
            owner.apply (changes, true);
            return true;
        }
        bool undo() override { owner.apply (changes, false); return true; }
        int getSizeInUnits() override { return 16 + 12 * (int) changes.size(); }

    private:
        ParamUndo& owner;
        std::vector<Change> changes;
        bool firstPerform = true;
    };

    void record (std::vector<Change> changes, const juce::String& name)
    {
        if (changes.empty()) return;
        // perform (action, name) only renames the current transaction: open a new one so every edit is its own step
        undo.beginNewTransaction (name);
        undo.perform (new Action (*this, std::move (changes)));
    }

    void apply (const std::vector<Change>& changes, bool forward)
    {
        const juce::ScopedValueSetter<bool> guard (applying, true);
        for (const auto& c : changes)
        {
            c.param->beginChangeGesture();
            c.param->setValueNotifyingHost (forward ? c.to : c.from);
            c.param->endChangeGesture();
        }
    }

    Tracked* find (int index) noexcept
    {
        for (auto& t : tracked)
            if (t.param->getParameterIndex() == index) return &t;
        return nullptr;
    }

    void parameterValueChanged (int, float) override {}

    void parameterGestureChanged (int index, bool starting) override
    {
        if (applying || compoundDepth > 0) return;
        if (! juce::MessageManager::existsAndIsCurrentThread()) return;
        auto* t = find (index);
        if (t == nullptr) return;
        if (starting)
        {
            t->gestureBefore = t->param->getValue();
            t->inGesture = true;
            return;
        }
        if (! t->inGesture) return;
        t->inGesture = false;
        const float now = t->param->getValue();
        if (std::abs (now - t->gestureBefore) > 1.0e-6f)
            record ({ { t->param, t->gestureBefore, now } }, "Change " + t->param->getName (32));
    }

    juce::UndoManager& undo;
    std::vector<Tracked> tracked;
    int compoundDepth = 0;
    bool applying = false;

    JUCE_DECLARE_NON_COPYABLE (ParamUndo)
};
