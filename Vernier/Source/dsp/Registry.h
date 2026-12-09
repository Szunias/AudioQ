#pragma once

// VERNIER DSP: the instance registry behind the collision view and EQ match against another instance
// (pure C++17, no JUCE).
//
// Every VERNIER in the process adds itself when it is constructed, publishes its post- and pre-EQ analyser spectra
// (dB per registry bin, about ten times a second, from its message thread), renames itself when the host reports
// the track name and removes itself when it is destroyed. A collision view or an EQ-match source asks for the
// others: the entries other than its own whose last publish is recent. All of this runs on UI threads; one
// std::mutex guards the table and the audio thread never touches it.
//
// Contract:
//   - Ids are positive, handed out in rising order and never reused within a process run (a removed id stays dead:
//     publishing to it or renaming it does nothing). After 2^31 - 1 adds, add() returns -1 (no entry) instead of
//     wrapping; every call with an unknown id, -1 included, is a no-op.
//   - others() returns copies, ordered by id (the order the instances were created), of the entries that have
//     published at least once and whose last publish is within maxAgeSeconds of nowSeconds. Either side counts: a
//     publish stamped a little after the caller read its clock is fresh, a stamp further away than the age limit
//     (a stale entry, or a different clock) is not. A non-finite time, a NaN or a negative limit select nothing;
//     an infinite limit selects every entry that has published.
//   - publish() copies kRegistryBins values of each spectrum. A NaN or anything below kRegistrySilenceDb is stored
//     as kRegistrySilenceDb (the analyser's reading of silence), anything above kRegistryCeilingDb (+inf included)
//     as kRegistryCeilingDb, and a null spectrum as silence. A publish with a non-finite time is ignored.
//
// "Process-wide" means one table per loaded plug-in binary: instance() is an inline function with function-local
// statics, which the one-definition rule makes a single object across all translation units that link into it.
// The table is built in static storage by the first call to instance() and is never destroyed (the "no-destructor"
// singleton, as absl::NoDestructor): a destructor would be registered with atexit at that first call, so it would
// run before the destructors of every static object constructed earlier, such as a host's list of plug-in
// instances that exit() tears down, and their remove() would then reach a freed table. The table needs no clean-up
// at exit (no handles, no threads), and remove() gives its slot storage back when the last instance removes
// itself, so a binary unloaded with no instance alive leaves nothing behind.
//
// Registry bins: 256 cells of equal width on a log axis that tile 20 Hz .. 20 kHz exactly. Bin i spans
// [20 * 1000^(i / 256), 20 * 1000^((i + 1) / 256)] Hz (1 / 25.7 octave) and binFrequency (i) is the geometric mean
// of its edges. These are exactly the cells SpectrumAnalyzer::render / renderRaw read (the largest value over each
// point's cell, half-way to the neighbours on a log axis, mirrored at the ends) when asked for the 256 centres, so
// a published spectrum covers the range without gaps or overlaps.
//
// Collision severity (a heuristic reading of masking: two sounds compete for the ear where both carry energy in
// the same critical band at comparable levels, Zwicker and Fastl, "Psychoacoustics: Facts and Models", ch. 4).
// Per bin, for two calibrated dB spectra m (mine) and o (other):
//     loud_x   = clamp01 (1 - (max_x - x) / windowDb)     1 at the spectrum's own maximum, 0 windowDb below it
//     close    = clamp01 (1 - |m - o| / closeDb)          1 at equal levels, 0 closeDb apart
//     severity = sqrt (loud_m * loud_o) * close
// The geometric mean is symmetric and vanishes where either track is quiet; the closeness factor keeps the bins
// where the two compete at similar levels. Each factor is linear in dB, so the overlay moves smoothly with the
// music, and the whole is invariant to a common level change of both tracks. A bin at or below
// kCollisionAudibleDb is quiet whatever its spectrum's maximum: an idle instance publishes the analyser floor in
// every bin, which would otherwise be "within the window of its own maximum" everywhere.

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace vernier::dsp
{
constexpr int kRegistryBins = 256;                    // log-spaced 20 Hz .. 20 kHz
constexpr double kRegistryLowHz = 20.0;               // lower edge of bin 0
constexpr double kRegistryHighHz = 20000.0;           // upper edge of the last bin
constexpr float kRegistrySilenceDb = -180.0f;         // stored for silence, NaN and anything quieter
constexpr float kRegistryCeilingDb = 100.0f;          // stored for anything louder (+inf included)
constexpr double kCollisionAudibleDb = -120.0;        // collisionSeverity: at or below this a bin is quiet

/** A published reading as the registry stores it: finite, within [kRegistrySilenceDb, kRegistryCeilingDb]. */
inline float registryLevel (float db) noexcept
{
    return db >= kRegistrySilenceDb ? std::min (db, kRegistryCeilingDb) : kRegistrySilenceDb;   // NaN -> silence
}

/** Centre frequency (Hz) of a registry bin: the geometric mean of its edges. A bin outside 0 .. kRegistryBins - 1
    is clamped to the nearest one. */
inline double binFrequency (int bin) noexcept
{
    const int b = std::clamp (bin, 0, kRegistryBins - 1);
    return kRegistryLowHz * std::pow (kRegistryHighHz / kRegistryLowHz, ((double) b + 0.5) / (double) kRegistryBins);
}

struct RegistryTestAccess;   // defined by the unit test only (isolated tables, id exhaustion)

class InstanceRegistry   // process-wide; called from UI threads only (guarded by a mutex)
{
public:
    struct Entry
    {
        int id = 0;
        std::string name;
        std::array<float, kRegistryBins> post {}, pre {};   // dB per registry bin (post-EQ, pre-EQ)
        double updated = 0.0;                               // nowSeconds of the last publish
    };

    static InstanceRegistry& instance()
    {
        // Constructed in place in static storage, never destroyed (see the top of this file). The buffer is
        // zero-initialised at load time and the pointer is initialised once, thread-safe (C++11 [stmt.dcl]/4);
        // neither has a destructor to register.
        alignas (InstanceRegistry) static unsigned char storage[sizeof (InstanceRegistry)];
        static InstanceRegistry* const registry = new (storage) InstanceRegistry();
        return *registry;
    }

    ~InstanceRegistry() = default;   // runs only for the unit test's isolated tables, never for instance()
    InstanceRegistry (const InstanceRegistry&) = delete;
    InstanceRegistry& operator= (const InstanceRegistry&) = delete;

    /** Registers an instance (not listed by others() until its first publish). Returns its id (> 0), or -1 once
        2^31 - 1 ids have been handed out. */
    int add (const std::string& name)
    {
        Slot slot;                        // built outside the lock (the name copy may allocate)
        slot.entry.name = name;
        slot.entry.post.fill (kRegistrySilenceDb);
        slot.entry.pre.fill (kRegistrySilenceDb);

        const std::lock_guard<std::mutex> lock (mutex);
        if (nextId > (long long) std::numeric_limits<int>::max()) return -1;   // exhausted: never wrap, never reuse
        slot.entry.id = (int) nextId;
        slots.push_back (std::move (slot));   // ids rise, so the table stays sorted by id
        ++nextId;                             // consumed only once the entry exists
        return slots.back().entry.id;
    }

    void remove (int id)
    {
        std::vector<Slot> released;   // the storage given back when the table empties, freed outside the lock
        const std::lock_guard<std::mutex> lock (mutex);
        const auto it = find (id);
        if (it == slots.end()) return;
        slots.erase (it);
        if (slots.empty()) released.swap (slots);   // the table is never destroyed: hold no memory while empty
    }

    void rename (int id, const std::string& name)
    {
        std::string copy = name;          // allocate outside the lock; under it only a swap
        const std::lock_guard<std::mutex> lock (mutex);
        const auto it = find (id);
        if (it != slots.end()) it->entry.name.swap (copy);
    }

    /** Stores kRegistryBins dB values of each spectrum (sanitised, see above) stamped with nowSeconds. Unknown ids
        and non-finite times are ignored. Never allocates. */
    void publish (int id, const float* postDbPerBin, const float* preDbPerBin, double nowSeconds)
    {
        if (! std::isfinite (nowSeconds)) return;
        std::array<float, kRegistryBins> post, pre;   // sanitised outside the lock
        sanitise (postDbPerBin, post);
        sanitise (preDbPerBin, pre);

        const std::lock_guard<std::mutex> lock (mutex);
        const auto it = find (id);
        if (it == slots.end()) return;     // removed (or never added): a publish does not resurrect it
        it->entry.post = post;
        it->entry.pre = pre;
        it->entry.updated = nowSeconds;
        it->published = true;
    }

    /** Copies of the fresh entries other than excludeId, ordered by id. */
    std::vector<Entry> others (int excludeId, double nowSeconds, double maxAgeSeconds = 2.0) const
    {
        std::vector<Entry> out;
        if (! std::isfinite (nowSeconds)) return out;
        const std::lock_guard<std::mutex> lock (mutex);
        const auto fresh = [&] (const Slot& s)
        {
            // |age| <= limit; false for NaN anywhere and for a negative limit
            return s.published && s.entry.id != excludeId && std::abs (nowSeconds - s.entry.updated) <= maxAgeSeconds;
        };
        out.reserve ((size_t) std::count_if (slots.begin(), slots.end(), fresh));
        for (const auto& s : slots)
            if (fresh (s)) out.push_back (s.entry);
        return out;
    }

private:
    friend struct RegistryTestAccess;
    InstanceRegistry() = default;

    struct Slot
    {
        Entry entry;
        bool published = false;   // an entry is listed only once it has a spectrum
    };

    std::vector<Slot>::iterator find (int id) noexcept
    {
        const auto it = std::lower_bound (slots.begin(), slots.end(), id,
                                          [] (const Slot& s, int v) { return s.entry.id < v; });
        return it != slots.end() && it->entry.id == id ? it : slots.end();
    }

    static void sanitise (const float* in, std::array<float, kRegistryBins>& out) noexcept
    {
        if (in == nullptr) { out.fill (kRegistrySilenceDb); return; }
        for (int i = 0; i < kRegistryBins; ++i) out[(size_t) i] = registryLevel (in[i]);
    }

    mutable std::mutex mutex;
    std::vector<Slot> slots;   // sorted by id
    long long nextId = 1;      // wider than int, so exhaustion is detected instead of wrapping
};

/** Masking severity per bin (0..1): both spectra loud (within `windowDb` of their own maxima) and close to each
    other (within `closeDb`); 0 where either is quiet. See the formula at the top of this file. Non-finite readings
    are sanitised as by publish(); a NaN window or distance falls back to its default, anything below 0.001 dB is
    raised to it and +inf is allowed (everything audible is loud / close). severityOut may alias either input. */
inline void collisionSeverity (const float* mineDb, const float* otherDb, int n, float* severityOut,
                               double windowDb = 24, double closeDb = 12) noexcept
{
    if (severityOut == nullptr || n <= 0) return;
    if (mineDb == nullptr || otherDb == nullptr) { std::fill (severityOut, severityOut + n, 0.0f); return; }

    const auto limit = [] (double x, double fallback) { return std::isnan (x) ? fallback : std::max (x, 1.0e-3); };
    windowDb = limit (windowDb, 24.0);
    closeDb = limit (closeDb, 12.0);
    const auto clamp01 = [] (double x) { return std::min (1.0, std::max (0.0, x)); };

    // each spectrum's own maximum (when it is not audible, no bin of that spectrum is, and the result is all 0)
    double maxMine = kRegistrySilenceDb, maxOther = kRegistrySilenceDb;
    for (int i = 0; i < n; ++i)
    {
        maxMine = std::max (maxMine, (double) registryLevel (mineDb[i]));
        maxOther = std::max (maxOther, (double) registryLevel (otherDb[i]));
    }

    for (int i = 0; i < n; ++i)
    {
        const double m = registryLevel (mineDb[i]), o = registryLevel (otherDb[i]);   // read both before writing
        if (! (m > kCollisionAudibleDb && o > kCollisionAudibleDb)) { severityOut[i] = 0.0f; continue; }
        const double loudMine = clamp01 (1.0 - (maxMine - m) / windowDb);
        const double loudOther = clamp01 (1.0 - (maxOther - o) / windowDb);
        const double close = clamp01 (1.0 - std::abs (m - o) / closeDb);
        severityOut[i] = (float) (std::sqrt (loudMine * loudOther) * close);
    }
}
} // namespace vernier::dsp
