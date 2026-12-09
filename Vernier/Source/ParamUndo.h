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
      - node drags, band creation / deletion, EQ match and preset loads are wrapped in beginCompound()/endCompound(name), so the
        whole edit is one step with that name;
      - a quick run of wheel turns or arrow presses on the display: each is a compound edit of its own, recorded
        at once, which continues the run's step while that is still the last one (endCompound's continueLast).
        No compound stays open between two events, so nothing else can be folded into it.

    Host automation sets values without gestures on the plugin side, so it is never recorded. Message
    thread only (gestures from other threads are ignored).
*/
class ParamUndo : private juce::AudioProcessorParameter::Listener
{
public:
    ParamUndo (juce::AudioProcessor& processor, juce::UndoManager& um, const juce::StringArray& excludedIDs)
        : manager (um)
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

    /** Starts an edit of several parameters that undoes as one step (nestable). A knob gesture still open at
        this moment (a drag, or a wheel/key gesture held open for a few hundred ms) is first recorded up to here
        as its own step, and its remainder becomes a new step after the compound, so undoing everything always
        gets back to the state before the gesture. */
    void beginCompound()
    {
        if (compoundDepth++ == 0)
        {
            flushOpenGestures (true);
            for (auto& t : tracked) t.before = t.param->getValue();
        }
    }

    /** Ends the edit; records one step named `name` if anything changed.

        continueLast: the edit is folded into the last step instead, when that step was made by an edit of the
        same name and nothing has been recorded, undone or redone since. A quick run of wheel turns or arrow
        presses undoes as one step this way, while each one is still recorded at once: an edit made anywhere
        between two of them stays a step of its own, and the run goes on as a new step after it. The caller
        decides where a run ends (it passes false for the run's first edit). */
    void endCompound (const juce::String& name, bool continueLast = false)
    {
        if (compoundDepth == 0 || --compoundDepth > 0) return;
        std::vector<Change> changes;
        for (auto& t : tracked)
        {
            const float now = t.param->getValue();
            if (std::abs (now - t.before) > 1.0e-6f) changes.push_back ({ t.param, t.before, now });
            if (t.inGesture) t.gestureBefore = now;   // the rest of an open gesture starts from here
        }
        const bool continues = continueLast && continuableSerial == serial && continuableName == name;
        const bool recorded = ! changes.empty();
        record (std::move (changes), name, continues);
        // the step this edit made or continued can be continued in turn, while it stays the last one
        if (recorded || continues) { continuableSerial = serial; continuableName = name; }
        else continuableSerial = -1;
    }

    /** Undo / redo for the UI: an open gesture is recorded (and closed) first, so the click undoes it. */
    void undo() { flushOpenGestures (false); if (um().canUndo()) um().undo(); }
    void redo() { flushOpenGestures (false); if (um().canRedo()) um().redo(); }

    /** Changes whenever the recorded history or the position in it changes (record, undo, redo). */
    int getSerial() const noexcept { return serial; }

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

        /** The next edit of a run (endCompound's continueLast; the manager asks only then, as no new transaction
            was opened for it): one action, each parameter from where the run found it to where the edit left it. */
        juce::UndoableAction* createCoalescedAction (juce::UndoableAction* next) override
        {
            auto* n = dynamic_cast<Action*> (next);
            if (n == nullptr || &n->owner != &owner) return nullptr;
            auto merged = changes;
            for (const auto& c : n->changes)
            {
                auto it = std::find_if (merged.begin(), merged.end(), [&c] (const Change& m) { return m.param == c.param; });
                if (it != merged.end()) it->to = c.to;
                else merged.push_back (c);
            }
            auto* a = new Action (owner, std::move (merged));
            a->firstPerform = false;   // it joins the history as it is (never performed): its next perform is a redo
            return a;
        }

    private:
        ParamUndo& owner;
        std::vector<Change> changes;
        bool firstPerform = true;
    };

    juce::UndoManager& um() noexcept { return manager; }

    /** Records every open gesture's change so far as its own step. keepOpen: the gesture continues (its rest is
        a new step, see endCompound); otherwise it is closed and its eventual end records nothing. */
    void flushOpenGestures (bool keepOpen)
    {
        for (auto& t : tracked)
            if (t.inGesture)
            {
                const float now = t.param->getValue();
                if (std::abs (now - t.gestureBefore) > 1.0e-6f)
                    record ({ { t.param, t.gestureBefore, now } }, "Change " + t.param->getName (32));
                t.gestureBefore = now;
                t.inGesture = keepOpen;
            }
    }

    /** continuesLast: endCompound found the last step is this run's (nothing recorded, undone or redone since):
        no new transaction, so the manager folds the action into that step's (Action::createCoalescedAction). */
    void record (std::vector<Change> changes, const juce::String& name, bool continuesLast = false)
    {
        if (changes.empty()) return;
        ++serial;
        continuableSerial = -1;   // (endCompound sets it again for its own step)
        if (continuesLast)
        {
            manager.perform (new Action (*this, std::move (changes)), name);
            return;
        }
        // perform (action, name) only renames the current transaction: open a new one so every edit is its own step
        manager.beginNewTransaction (name);
        manager.perform (new Action (*this, std::move (changes)));
    }

    void apply (const std::vector<Change>& changes, bool forward)
    {
        ++serial;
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

    juce::UndoManager& manager;
    std::vector<Tracked> tracked;
    int compoundDepth = 0, serial = 0;
    bool applying = false;
    // the last step, when endCompound made it and it is still the last (serial unchanged): a run may continue it
    int continuableSerial = -1;
    juce::String continuableName;

    JUCE_DECLARE_NON_COPYABLE (ParamUndo)
};
