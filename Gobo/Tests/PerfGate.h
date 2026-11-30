#pragma once

#include <juce_core/juce_core.h>
#include <algorithm>
#include <cstdlib>
#if ! JUCE_WINDOWS
 #include <time.h>
#endif

/**
    Timing gates shared by GoboTests and the host validator.

    A gate set a few percent above a quiet machine's reading only stays green if the measurement
    does not pick up other processes. So the gates measure the CPU time of the thread doing the
    work (wall time also counts every moment it waited for a core behind a build or another job)
    and keep the best of several segments (a spike in one segment cannot fail the gate), and they
    honour AUDIOQ_CPU_GATE_SCALE, the headroom CI grants shared runners.
*/
namespace perf
{
/** CPU gates are specified for a quiet machine; shared CI runners set AUDIOQ_CPU_GATE_SCALE (1..4) for headroom. */
inline double gateScale()
{
    if (const char* e = std::getenv ("AUDIOQ_CPU_GATE_SCALE"))
    {
        const double v = std::atof (e);
        if (v >= 1.0 && v <= 4.0) return v;
    }
    return 1.0;
}

inline juce::String gateNote()
{
    return gateScale() > 1.0 ? " (gate x" + juce::String (gateScale(), 1) + " on a shared runner)" : juce::String();
}

/** True where cpuMs() reads the calling thread's CPU time. On Windows thread times advance in 15.6 ms
    ticks, too coarse for these spans, so it measures wall time there (best of several segments still applies). */
constexpr bool hasThreadCpuClock() noexcept
{
   #if JUCE_WINDOWS
    return false;
   #else
    return true;
   #endif
}

/** Milliseconds of CPU time used by the calling thread so far (wall time on Windows, see above). */
inline double cpuMs()
{
   #if ! JUCE_WINDOWS
    timespec ts {};
    if (clock_gettime (CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
        return (double) ts.tv_sec * 1000.0 + (double) ts.tv_nsec * 1.0e-6;
   #endif
    return juce::Time::getMillisecondCounterHiRes();
}

/** Runs segment (0 .. numSegments - 1) in order and returns the lowest CPU cost of one segment, in ms. */
template <typename Segment>
double bestSegmentMs (int numSegments, Segment&& segment)
{
    double best = 1.0e300;
    for (int i = 0; i < numSegments; ++i)
    {
        const double t0 = cpuMs();
        segment (i);
        best = std::min (best, cpuMs() - t0);
    }
    return best;
}
} // namespace perf
