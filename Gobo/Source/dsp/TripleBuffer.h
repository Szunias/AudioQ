#pragma once

#include <atomic>
#include <cstdint>

/**
    Wait-free single-producer / single-consumer "latest value" exchange.

    The audio thread writes a complete snapshot into back(), then publish().
    The UI thread calls acquire() and, if it returns true, reads front().
    Neither side ever blocks or allocates, and the reader always sees a
    snapshot that was fully written (never a torn mix of two frames).
*/
template <typename T>
class TripleBuffer
{
public:
    /** Producer: the slot to fill. */
    T& back() noexcept { return slots[backIndex]; }

    /** Producer: make the filled slot visible to the consumer. */
    void publish() noexcept
    {
        const int prev = middle.exchange (backIndex | kDirty, std::memory_order_acq_rel);
        backIndex = prev & kIndexMask;
    }

    /** Consumer: true if a new snapshot arrived since the last call. */
    bool acquire() noexcept
    {
        if ((middle.load (std::memory_order_relaxed) & kDirty) == 0)
            return false;

        const int prev = middle.exchange (frontIndex, std::memory_order_acq_rel);
        frontIndex = prev & kIndexMask;
        return true;
    }

    /** Consumer: the most recently acquired snapshot. */
    const T& front() const noexcept { return slots[frontIndex]; }

    /** Setup only (no concurrent access): direct slot access for preallocation. */
    T& slot (int i) noexcept { return slots[i]; }

private:
    static constexpr int kDirty     = 4;
    static constexpr int kIndexMask = 3;

    T slots[3] {};
    std::atomic<int> middle { 1 };
    int backIndex  = 0;
    int frontIndex = 2;
};
