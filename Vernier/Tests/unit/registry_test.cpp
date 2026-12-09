// InstanceRegistry, collisionSeverity and binFrequency (Registry.h): the registry bins tile 20 Hz .. 20 kHz exactly
// (and match the analyser's cells); one process-wide table; ids positive, rising, unique and never reused (also
// under concurrency, and at exhaustion); unpublished, removed and stale entries are not listed (age limit on both
// sides, boundaries, non-finite times and limits); publish / rename after remove do not resurrect; published
// spectra are copied exactly and sanitised; others() excludes the caller and is ordered by id; several threads
// adding / publishing / renaming / listing / removing see no torn entry (build this test with -fsanitize=thread
// too); collisionSeverity: exactly 1 where both are at their maxima and equal, exactly 0 where either is quiet
// (outside its window, or below the audible floor: an idle instance) or where they are closeDb apart, the formula
// in between, monotonic, symmetric, invariant to a common level change, the worst of two overlapping tracks at
// their crossing, NaN / inf safe, parameters, aliasing, determinism; no allocation in publish / remove /
// collisionSeverity / binFrequency; CPU per call. Teardown: instances that a host destroys from its own static
// destructors at exit (constructed before the table) still find a live table (run in a forked child, so this test
// process's first instance() call can come after the host's list), and the table gives its storage back when the
// last instance leaves. Every check prints the measured value.
#include "TestKit.h"
#include "../../Source/dsp/Common.h"
#include "../../Source/dsp/Registry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

#if defined (__unix__) || defined (__APPLE__)
 #include <sys/wait.h>
 #include <unistd.h>
 #define REGISTRY_TEST_FORK 1
#else
 #define REGISTRY_TEST_FORK 0
#endif

using namespace vernier::dsp;

#if defined (__SANITIZE_THREAD__) || defined (__SANITIZE_ADDRESS__)
 #define REGISTRY_TEST_SANITIZED 1
#elif defined (__has_feature)
 #if __has_feature (thread_sanitizer) || __has_feature (address_sanitizer)
  #define REGISTRY_TEST_SANITIZED 1
 #endif
#endif
#ifndef REGISTRY_TEST_SANITIZED
 #define REGISTRY_TEST_SANITIZED 0
#endif

//======================================================================================================================
// allocation counter (counted only while the main thread alone runs) and a watch on one block: gWatchFreed is set
// when the block at gWatch is deleted (the teardown test watches the table's slot storage)
static std::atomic<long long> gAllocs { 0 };
static std::atomic<bool> gCounting { false };
static std::atomic<void*> gWatch { nullptr };
static std::atomic<bool> gWatchFreed { false };

// malloc / free through opaque pointers so the compiler does not pair the inlined free() with this operator new
static void* (*volatile gMalloc) (std::size_t) = std::malloc;
static void (*volatile gFree) (void*) = std::free;

void* operator new (std::size_t n)
{
    if (gCounting.load (std::memory_order_relaxed)) gAllocs.fetch_add (1, std::memory_order_relaxed);
    if (void* p = gMalloc (n != 0 ? n : 1)) return p;
    throw std::bad_alloc();
}
static void release (void* p) noexcept
{
    if (p != nullptr && p == gWatch.load (std::memory_order_relaxed)) gWatchFreed.store (true, std::memory_order_relaxed);
    gFree (p);
}
void operator delete (void* p) noexcept { release (p); }
void operator delete (void* p, std::size_t) noexcept { release (p); }

//======================================================================================================================
// test access: isolated tables (the singleton is shared by the whole test) and id exhaustion
namespace vernier::dsp
{
struct RegistryTestAccess
{
    static std::unique_ptr<InstanceRegistry> make() { return std::unique_ptr<InstanceRegistry> (new InstanceRegistry()); }
    static void setNextId (InstanceRegistry& r, long long next) { const std::lock_guard<std::mutex> l (r.mutex); r.nextId = next; }
    static size_t size (InstanceRegistry& r) { const std::lock_guard<std::mutex> l (r.mutex); return r.slots.size(); }
    static size_t capacity (InstanceRegistry& r) { const std::lock_guard<std::mutex> l (r.mutex); return r.slots.capacity(); }
    static void* storage (InstanceRegistry& r) { const std::lock_guard<std::mutex> l (r.mutex); return r.slots.data(); }
};
} // namespace vernier::dsp

namespace
{
using Spectrum = std::array<float, kRegistryBins>;
using Entry = InstanceRegistry::Entry;
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr float kNaNf = std::numeric_limits<float>::quiet_NaN();
constexpr float kInff = std::numeric_limits<float>::infinity();

Spectrum flat (float db) { Spectrum s; s.fill (db); return s; }

Spectrum ramp (float start, float step)
{
    Spectrum s;
    for (int i = 0; i < kRegistryBins; ++i) s[(size_t) i] = start + step * (float) i;
    return s;
}

const Entry* findId (const std::vector<Entry>& list, int id)
{
    for (const auto& e : list) if (e.id == id) return &e;
    return nullptr;
}

std::string idList (const std::vector<Entry>& list)
{
    std::string s = "{";
    for (const auto& e : list) s += (s.size() > 1 ? "," : "") + std::to_string (e.id);
    return s + "}";
}

bool sameSpectrum (const Spectrum& a, const Spectrum& b)
{
    for (int i = 0; i < kRegistryBins; ++i) if (! same (a[(size_t) i], b[(size_t) i])) return false;
    return true;
}

Spectrum severityOf (const Spectrum& m, const Spectrum& o, double windowDb = 24, double closeDb = 12)
{
    Spectrum s;
    s.fill (-1.0f);
    collisionSeverity (m.data(), o.data(), kRegistryBins, s.data(), windowDb, closeDb);
    return s;
}

/** A spectrum that is parabolic in dB over log frequency (a smooth "bump" of energy) over a floor. */
Spectrum bump (double centreHz, double peakDb, double dbPerOct2, double floorDb)
{
    Spectrum s;
    for (int i = 0; i < kRegistryBins; ++i)
    {
        const double oct = std::log2 (binFrequency (i) / centreHz);
        s[(size_t) i] = (float) std::max (floorDb, peakDb - dbPerOct2 * oct * oct);
    }
    return s;
}

//======================================================================================================================
// concurrency: each publish stamps a code that ties the spectra to the entry's id and time, so a reader can tell a
// torn entry (spectra from one publish, time or id from another) from a whole one
float code (int id, double t) { return -(float) (((long long) id * 7 + (long long) t) % 170); }

int violations (const std::vector<Entry>& list, int excludeId)
{
    int bad = 0, prev = 0;
    for (const auto& e : list)
    {
        if (e.id <= prev || e.id == excludeId) ++bad;   // ordered by id, caller excluded
        prev = e.id;
        const float v = e.post[0];
        if (! same (v, code (e.id, e.updated))) ++bad;
        for (int i = 0; i < kRegistryBins; ++i)
            if (! same (e.post[(size_t) i], v) || ! same (e.pre[(size_t) i], v - 5.0f)) { ++bad; break; }
        // names: "w<t>" as added, "w<t>-<id>-r<k>" after a rename
        const auto dash = e.name.find ('-');
        const std::string tag = "-" + std::to_string (e.id) + "-";
        if (e.name.empty() || e.name[0] != 'w' || (dash != std::string::npos && e.name.compare (dash, tag.size(), tag) != 0))
            ++bad;
    }
    return bad;
}
} // namespace

//======================================================================================================================
// Teardown order. A host may keep its plug-in instances in a static list that exit() destroys, and that list can be
// constructed before the plug-in's first instance() call (the list exists before the binary is loaded). exit()
// runs destructors in the reverse order of construction (C++17 [basic.start.term]/3), so anything the table
// registered at that first call is torn down before the list, and the instances' remove() must still find a live
// table. The child process of runExitScenario() plays that host: its list is a function-local static built before
// the child's first instance() call, holds three published instances and is destroyed by exit(). Its destructor
// first asks whether the table's slot storage was already freed (the watch above), touches the table only if not
// (otherwise it would be a use after free), then removes the instances and reports through a pipe.
namespace
{
struct ExitReport
{
    bool ran = false;                    // the child reported (fork available, report parsed, clean exit)
    int status = -1;                     // the child's exit status (-1: did not exit normally)
    int freedEarly = -1;                 // 1: the table's storage was freed before the host's instances left
    long before = -1, after = -1, listed = -1;   // entries before / after the removes, entries others() lists after
    int released = -1;                   // 1: the last remove freed the slot storage and left no capacity
};

#if REGISTRY_TEST_FORK
struct ExitTimeHost
{
    int fd = -1;
    std::vector<int> ids;

    ~ExitTimeHost()
    {
        const bool freedEarly = gWatchFreed.load();
        long before = -1, after = -1, listed = -1;
        bool released = false;
        if (! freedEarly)
        {
            auto& reg = InstanceRegistry::instance();
            before = (long) RegistryTestAccess::size (reg);
            for (int id : ids) reg.remove (id);
            after = (long) RegistryTestAccess::size (reg);
            listed = (long) reg.others (-1, 1.0, std::numeric_limits<double>::infinity()).size();
            released = gWatchFreed.load() && RegistryTestAccess::capacity (reg) == 0;
        }
        char line[128];
        const int n = std::snprintf (line, sizeof line, "%d %ld %ld %ld %d\n", freedEarly ? 1 : 0, before, after, listed, released ? 1 : 0);
        if (fd >= 0 && n > 0)
        {
            const ssize_t written = write (fd, line, (size_t) n);
            (void) written;
            close (fd);
        }
    }
};
#endif

/** Must run before this process's first instance() call (the start of main), with no other thread alive. */
ExitReport runExitScenario()
{
    ExitReport report;
#if REGISTRY_TEST_FORK
    int fds[2];
    if (pipe (fds) != 0) return report;
    std::fflush (stdout);
    std::fflush (stderr);
    const pid_t pid = fork();
    if (pid < 0) { close (fds[0]); close (fds[1]); return report; }
    if (pid == 0)
    {
        close (fds[0]);
        static ExitTimeHost host;   // constructed now, before the first instance() call in this process
        host.fd = fds[1];
        auto& reg = InstanceRegistry::instance();
        for (int i = 0; i < 3; ++i)
        {
            host.ids.push_back (reg.add ("exit " + std::to_string (i)));
            reg.publish (host.ids.back(), flat (-20.0f).data(), flat (-30.0f).data(), 1.0);
        }
        gWatch = RegistryTestAccess::storage (reg);
        std::exit (0);   // destroys the statics in reverse order of construction: the host's list last
    }
    close (fds[1]);
    std::string text;
    char buf[256];
    ssize_t got;
    while ((got = read (fds[0], buf, sizeof buf)) > 0) text.append (buf, (size_t) got);
    close (fds[0]);
    int wstatus = 0;
    if (waitpid (pid, &wstatus, 0) == pid && WIFEXITED (wstatus)) report.status = WEXITSTATUS (wstatus);
    report.ran = std::sscanf (text.c_str(), "%d %ld %ld %ld %d", &report.freedEarly, &report.before, &report.after,
                              &report.listed, &report.released) == 5;
#endif
    return report;
}
} // namespace

static void testTeardown (const ExitReport& r)
{
    std::printf ("Teardown: instances removed by a host's static destructors at exit\n");
    if (! REGISTRY_TEST_FORK)
    {
        testkit::check (true, "exit-time teardown (forked host)", "skipped: no fork() on this platform");
    }
    else
    {
        testkit::check (r.ran && r.status == 0 && r.freedEarly == 0 && r.before == 3 && r.after == 0 && r.listed == 0,
                        "a host list built before the table and destroyed by exit() removes its instances from a live table",
                        "child reported %s, exit status %d; table storage freed before the host's teardown: %s; entries %ld -> %ld after 3 removes, %ld listed",
                        r.ran ? "yes" : "no", r.status, r.freedEarly == 1 ? "YES (use after free)" : r.freedEarly == 0 ? "no" : "-",
                        r.before, r.after, r.listed);
        testkit::check (r.ran && r.released == 1, "the last remove at exit gives the table's storage back (nothing left on unload)",
                        "storage freed and capacity 0: %s", r.released == 1 ? "yes" : "no");
    }

    // the same on an isolated table, portable: storage is kept while any entry lives, given back when the last
    // leaves (without allocating), and the table works as before afterwards
    auto t = RegistryTestAccess::make();
    const int a = t->add ("a"), b = t->add ("b"), c = t->add ("c");
    t->remove (b);
    const size_t capWhileUsed = RegistryTestAccess::capacity (*t);
    t->remove (a);
    gAllocs = 0; gCounting = true;
    t->remove (c);
    gCounting = false;
    const long long allocs = gAllocs.load();
    const size_t capEmpty = RegistryTestAccess::capacity (*t);
    t->remove (c); t->remove (-1);
    const int d = t->add ("d");
    t->publish (d, flat (-6.0f).data(), flat (-7.0f).data(), 1.0);
    const auto list = t->others (-1, 1.0);
    testkit::check (capWhileUsed >= 2 && capEmpty == 0 && allocs == 0 && d > c && list.size() == 1 && list[0].id == d && list[0].name == "d",
                    "emptying the table frees its storage without allocating; later adds work (ids keep rising)",
                    "capacity %zu with 2 entries, %zu when empty; %lld allocations in the last remove; new id %d (last %d), %d listed",
                    capWhileUsed, capEmpty, allocs, d, c, (int) list.size());
}

//======================================================================================================================
static void testBins()
{
    std::printf ("Registry bins (binFrequency)\n");
    const double r = binFrequency (1) / binFrequency (0), half = std::sqrt (r);
    const double lo = binFrequency (0) / half, hi = binFrequency (kRegistryBins - 1) * half;
    testkit::check (std::abs (lo / 20.0 - 1.0) < 1e-12 && std::abs (hi / 20000.0 - 1.0) < 1e-12,
                    "bins tile 20 Hz .. 20 kHz exactly (outer cell edges)", "lower edge %.12f Hz, upper edge %.9f Hz", lo, hi);

    double worstSpacing = 0.0, worstEdge = 0.0;
    bool inside = true;
    const double step = std::log2 (1000.0) / kRegistryBins;
    for (int i = 0; i < kRegistryBins; ++i)
    {
        const double f = binFrequency (i);
        inside = inside && f > 20.0 && f < 20000.0;
        if (i + 1 < kRegistryBins)
        {
            worstSpacing = std::max (worstSpacing, std::abs (std::log2 (binFrequency (i + 1) / f) - step));
            // the analyser's cell boundary (log midpoint of neighbouring centres) is the registry's bin edge
            const double edge = 20.0 * std::pow (1000.0, (double) (i + 1) / kRegistryBins);
            worstEdge = std::max (worstEdge, std::abs (std::sqrt (f * binFrequency (i + 1)) / edge - 1.0));
        }
    }
    testkit::check (worstSpacing < 1e-12 && inside, "log-spaced: constant step, centres strictly inside the range",
                    "step %.6f oct (1/%.2f oct), worst deviation %.2e oct; centres %.3f .. %.1f Hz",
                    step, 1.0 / step, worstSpacing, binFrequency (0), binFrequency (kRegistryBins - 1));
    testkit::check (worstEdge < 1e-12, "bin edges = log midpoints of neighbouring centres (analyser cells)",
                    "worst relative error %.2e", worstEdge);
    const bool clamped = same (binFrequency (-1), binFrequency (0)) && same (binFrequency (INT_MIN), binFrequency (0))
                      && same (binFrequency (kRegistryBins), binFrequency (kRegistryBins - 1))
                      && same (binFrequency (INT_MAX), binFrequency (kRegistryBins - 1));
    testkit::check (clamped, "out-of-range bins clamp to the nearest bin", "f(-1) %.3f, f(INT_MIN) %.3f, f(256) %.1f, f(INT_MAX) %.1f Hz",
                    binFrequency (-1), binFrequency (INT_MIN), binFrequency (kRegistryBins), binFrequency (INT_MAX));
}

//======================================================================================================================
static void testSingleton()
{
    std::printf ("Process-wide table\n");
    std::array<InstanceRegistry*, 8> seen {};
    std::vector<std::thread> threads;
    for (size_t t = 0; t < seen.size(); ++t) threads.emplace_back ([&seen, t] { seen[t] = &InstanceRegistry::instance(); });
    for (auto& t : threads) t.join();
    int distinct = 0;
    for (size_t t = 0; t < seen.size(); ++t) distinct += seen[t] != seen[0] ? 1 : 0;
    testkit::check (distinct == 0 && seen[0] == &InstanceRegistry::instance(), "instance(): one table for every thread",
                    "%d of %d threads saw a different address", distinct, (int) seen.size());
    const auto initial = InstanceRegistry::instance().others (-1, 0.0, kInf);
    testkit::check (initial.empty(), "a new process starts with an empty table", "%d entries", (int) initial.size());
}

//======================================================================================================================
static void testLifecycle()
{
    std::printf ("Lifecycle: add, publish, others, rename, remove\n");
    auto& reg = InstanceRegistry::instance();
    const int a = reg.add ("Kick"), b = reg.add ("Bass"), c = reg.add ("Vox");
    testkit::check (a > 0 && b > a && c > b, "ids are positive and rise", "ids %d, %d, %d", a, b, c);

    const auto unpublished = reg.others (-1, 10.0, kInf);
    testkit::check (unpublished.empty(), "an instance is not listed before its first publish (even with no age limit)",
                    "%d listed", (int) unpublished.size());

    const Spectrum postA = ramp (-100.0f, 0.37f), preA = ramp (-20.0f, -0.29f);
    reg.publish (a, postA.data(), preA.data(), 10.0);
    {
        const auto list = reg.others (b, 10.0);
        const Entry* e = findId (list, a);
        float worst = 0.0f;
        if (e != nullptr)
            for (int i = 0; i < kRegistryBins; ++i)
                worst = std::max ({ worst, std::abs (e->post[(size_t) i] - postA[(size_t) i]), std::abs (e->pre[(size_t) i] - preA[(size_t) i]) });
        testkit::check (list.size() == 1 && e != nullptr && sameSpectrum (e->post, postA) && sameSpectrum (e->pre, preA)
                            && e->name == "Kick" && same (e->updated, 10.0),
                        "publish: the entry is listed with its exact spectra, name and time",
                        "%d listed; worst |stored - published| %.1e dB; name '%s', updated %.3f s", (int) list.size(),
                        (double) worst, e != nullptr ? e->name.c_str() : "-", e != nullptr ? e->updated : -1.0);
    }

    reg.publish (b, flat (-30.0f).data(), flat (-31.0f).data(), 10.0);
    reg.publish (c, flat (-40.0f).data(), flat (-41.0f).data(), 10.0);
    {
        const auto ea = reg.others (a, 10.0), eb = reg.others (b, 10.0), all = reg.others (-1, 10.0);
        const bool ok = ea.size() == 2 && ea[0].id == b && ea[1].id == c && eb.size() == 2 && eb[0].id == a && eb[1].id == c
                     && all.size() == 3 && all[0].id == a && all[1].id == b && all[2].id == c;
        testkit::check (ok, "others() excludes only the caller, ordered by id",
                        "others(%d) %s, others(%d) %s, others(none) %s", a, idList (ea).c_str(), b, idList (eb).c_str(), idList (all).c_str());
    }

    reg.rename (b, "Bass DI");
    reg.rename (999999, "ghost");
    {
        const auto all = reg.others (-1, 10.0);
        const Entry* e = findId (all, b);
        testkit::check (e != nullptr && e->name == "Bass DI" && all.size() == 3 && findId (all, 999999) == nullptr,
                        "rename: visible; an unknown id is a no-op", "'%s', %d entries", e != nullptr ? e->name.c_str() : "-", (int) all.size());
    }

    reg.remove (b);
    const auto afterRemove = reg.others (-1, 10.0);
    reg.publish (b, flat (-10.0f).data(), flat (-10.0f).data(), 10.5);
    reg.rename (b, "Bass again");
    reg.remove (b); reg.remove (-1); reg.remove (0); reg.remove (INT_MAX);
    const auto afterZombie = reg.others (-1, 10.5);
    testkit::check (afterRemove.size() == 2 && findId (afterRemove, b) == nullptr && afterZombie.size() == 2 && findId (afterZombie, b) == nullptr,
                    "remove: gone; publish / rename / remove of a removed id do not resurrect it",
                    "after remove %s, after publish + rename + double remove %s", idList (afterRemove).c_str(), idList (afterZombie).c_str());

    const int d = reg.add ("New");
    testkit::check (d > c && d != b, "ids are never reused (an add after a remove gets a new id)", "removed %d, new %d (last %d)", b, d, c);

    reg.remove (a); reg.remove (c); reg.remove (d);
    const auto empty = reg.others (-1, 10.0, kInf);
    testkit::check (empty.empty(), "the table is empty once every instance removed itself", "%d entries", (int) empty.size());
}

//======================================================================================================================
static void testStaleness()
{
    std::printf ("Stale entries (age limit)\n");
    auto& reg = InstanceRegistry::instance();
    const int id = reg.add ("Pad");
    const Spectrum p0 = flat (-20.0f);
    reg.publish (id, p0.data(), p0.data(), 100.0);
    const auto listed = [&] (double now, double maxAge = 2.0) { return findId (reg.others (-1, now, maxAge), id) != nullptr; };

    const bool fresh = listed (100.0) && listed (101.0) && listed (102.0);
    const bool stale = ! listed (102.001) && ! listed (150.0);
    testkit::check (fresh && stale, "default limit 2 s: listed up to and at 2 s of age, not beyond",
                    "age 0 / 1 / 2.000 s: %d %d %d; age 2.001 / 50 s: %d %d", listed (100.0), listed (101.0), listed (102.0),
                    listed (102.001), listed (150.0));
    testkit::check (listed (100.4, 0.5) && ! listed (100.6, 0.5) && listed (100.0, 0.0) && ! listed (100.001, 0.0),
                    "custom limit (0.5 s, and 0 s: only the same instant)", "0.5 s: age 0.4 -> %d, 0.6 -> %d; 0 s: age 0 -> %d, 0.001 -> %d",
                    listed (100.4, 0.5), listed (100.6, 0.5), listed (100.0, 0.0), listed (100.001, 0.0));
    testkit::check (listed (99.0) && ! listed (97.9), "a publish stamped after the caller's clock: fresh within the limit only",
                    "1.0 s ahead %d, 2.1 s ahead %d", listed (99.0), listed (97.9));

    reg.publish (id, p0.data(), p0.data(), 200.0);
    testkit::check (listed (201.0) && ! listed (101.0), "a new publish refreshes the entry", "at 201 s %d, at 101 s %d", listed (201.0), listed (101.0));

    const Spectrum p1 = flat (-60.0f);
    reg.publish (id, p1.data(), p1.data(), kNaN);
    reg.publish (id, p1.data(), p1.data(), kInf);
    reg.publish (id, p1.data(), p1.data(), -kInf);
    {
        const auto list = reg.others (-1, 200.0);
        const Entry* e = findId (list, id);
        testkit::check (e != nullptr && same (e->updated, 200.0) && sameSpectrum (e->post, p0),
                        "a publish with a non-finite time is ignored", "updated %.1f s, post[0] %.1f dB",
                        e != nullptr ? e->updated : -1.0, e != nullptr ? (double) e->post[0] : 0.0);
    }

    const size_t nanNow = reg.others (-1, kNaN, kInf).size(), infNow = reg.others (-1, kInf, kInf).size();
    const size_t nanAge = reg.others (-1, 200.0, kNaN).size(), negAge = reg.others (-1, 200.0, -1.0).size();
    const size_t infAge = reg.others (-1, 1.0e12, kInf).size();
    testkit::check (nanNow == 0 && infNow == 0 && nanAge == 0 && negAge == 0 && infAge == 1,
                    "non-finite time / NaN or negative limit select nothing; +inf limit selects all",
                    "listed: now NaN %d, now inf %d, limit NaN %d, limit -1 %d, limit inf (1e12 s later) %d",
                    (int) nanNow, (int) infNow, (int) nanAge, (int) negAge, (int) infAge);

    const int quiet = reg.add ("Never published");
    testkit::check (findId (reg.others (-1, 200.0, kInf), quiet) == nullptr, "a never-published entry is excluded at any age limit", "id %d", quiet);
    reg.remove (quiet);
    reg.remove (id);
}

//======================================================================================================================
static void testSanitising()
{
    std::printf ("Published spectra are sanitised\n");
    auto& reg = InstanceRegistry::instance();
    const int id = reg.add ("Dirty");
    Spectrum post = flat (-50.25f), pre = flat (-12.5f);
    post[0] = kNaNf; post[1] = kInff; post[2] = -kInff; post[3] = -1000.0f; post[4] = 1000.0f; post[5] = -180.0f; post[6] = 100.0f;
    pre[255] = kNaNf;
    reg.publish (id, post.data(), pre.data(), 5.0);
    const auto list = reg.others (-1, 5.0);
    const Entry* e = findId (list, id);
    bool finite = e != nullptr;
    if (e != nullptr)
        for (int i = 0; i < kRegistryBins; ++i)
            finite = finite && std::isfinite (e->post[(size_t) i]) && std::isfinite (e->pre[(size_t) i])
                  && e->post[(size_t) i] >= kRegistrySilenceDb && e->post[(size_t) i] <= kRegistryCeilingDb;
    const bool mapped = e != nullptr && same (e->post[0], -180.0f) && same (e->post[1], 100.0f) && same (e->post[2], -180.0f)
                     && same (e->post[3], -180.0f) && same (e->post[4], 100.0f) && same (e->post[5], -180.0f)
                     && same (e->post[6], 100.0f) && same (e->post[7], -50.25f) && same (e->pre[255], -180.0f) && same (e->pre[0], -12.5f);
    testkit::check (finite && mapped, "NaN / -inf / below floor -> silence, +inf / above ceiling -> ceiling",
                    "NaN %.1f, +inf %.1f, -inf %.1f, -1000 %.1f, +1000 %.1f, -50.25 %.2f dB",
                    e ? (double) e->post[0] : 0.0, e ? (double) e->post[1] : 0.0, e ? (double) e->post[2] : 0.0,
                    e ? (double) e->post[3] : 0.0, e ? (double) e->post[4] : 0.0, e ? (double) e->post[7] : 0.0);

    reg.publish (id, nullptr, nullptr, 6.0);
    const auto list2 = reg.others (-1, 6.0);
    const Entry* e2 = findId (list2, id);
    testkit::check (e2 != nullptr && sameSpectrum (e2->post, flat (kRegistrySilenceDb)) && sameSpectrum (e2->pre, flat (kRegistrySilenceDb)),
                    "a null spectrum is stored as silence", "post[0] %.1f, pre[0] %.1f dB",
                    e2 ? (double) e2->post[0] : 0.0, e2 ? (double) e2->pre[0] : 0.0);
    reg.remove (id);
}

//======================================================================================================================
static void testExhaustion()
{
    std::printf ("Id exhaustion (isolated table)\n");
    auto r = RegistryTestAccess::make();
    const int first = r->add ("first");
    RegistryTestAccess::setNextId (*r, (long long) INT_MAX - 1);
    const int a = r->add ("a"), b = r->add ("b"), c = r->add ("c"), d = r->add ("d");
    const size_t n = RegistryTestAccess::size (*r);
    r->publish (-1, flat (0).data(), flat (0).data(), 1.0);
    r->rename (-1, "x");
    r->remove (-1);
    r->publish (b, flat (-3).data(), flat (-3).data(), 1.0);
    const auto list = r->others (-1, 1.0);
    testkit::check (first == 1 && a == INT_MAX - 1 && b == INT_MAX && c == -1 && d == -1 && n == 3 && RegistryTestAccess::size (*r) == 3
                        && list.size() == 1 && list[0].id == INT_MAX,
                    "after INT_MAX ids add() returns -1 (no wrap, no reuse); calls with -1 are no-ops",
                    "first %d; then %d, %d, %d, %d; %d entries", first, a, b, c, d, (int) RegistryTestAccess::size (*r));
    const auto global = InstanceRegistry::instance().others (-1, 1.0, kInf);
    testkit::check (global.empty(), "an isolated table does not touch the process-wide one", "%d entries", (int) global.size());
}

//======================================================================================================================
static void testConcurrency()
{
    std::printf ("Concurrency (%s)\n", REGISTRY_TEST_SANITIZED ? "sanitizer build" : "plain build");
    auto& reg = InstanceRegistry::instance();
    constexpr int kWorkers = 6, kReaders = 2, kIterations = 600, kPublishes = 2, kLive = 3;
    std::atomic<int> bad { 0 }, running { kWorkers };
    std::atomic<long long> readerLists { 0 }, readerEntries { 0 }, readerMax { 0 }, workerSeen { 0 };
    std::vector<std::vector<int>> ids ((size_t) kWorkers);

    std::vector<std::thread> threads;
    for (int t = 0; t < kWorkers; ++t)
        threads.emplace_back ([&, t]
        {
            auto& mine = ids[(size_t) t];
            mine.reserve (kIterations);
            std::vector<int> live;
            Spectrum post, pre;
            for (int k = 0; k < kIterations; ++k)
            {
                const int id = reg.add ("w" + std::to_string (t));
                mine.push_back (id);
                live.push_back (id);
                for (int p = 0; p < kPublishes; ++p)
                {
                    const double now = 1000.0 + (double) (k * kPublishes + p) + 0.25 * t;
                    const float v = code (id, now);
                    post.fill (v); pre.fill (v - 5.0f);
                    reg.publish (id, post.data(), pre.data(), now);
                    reg.rename (id, "w" + std::to_string (t) + "-" + std::to_string (id) + "-r" + std::to_string (p));
                    const auto list = reg.others (id, now, 1.0e12);
                    bad += violations (list, id);
                    workerSeen += (long long) list.size();
                }
                if ((int) live.size() >= kLive) { reg.remove (live.front()); live.erase (live.begin()); }
            }
            for (int id : live) reg.remove (id);
            --running;
        });
    for (int t = 0; t < kReaders; ++t)
        threads.emplace_back ([&]
        {
            while (running.load() > 0)
            {
                const auto list = reg.others (-1, 2000.0, 1.0e12);
                bad += violations (list, -1);
                ++readerLists;
                readerEntries += (long long) list.size();
                readerMax = std::max (readerMax.load(), (long long) list.size());
            }
        });
    const auto t0 = std::chrono::steady_clock::now();
    for (auto& th : threads) th.join();
    const double wall = std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();

    std::vector<int> all;
    bool risingPerThread = true;
    for (const auto& v : ids)
    {
        for (size_t i = 1; i < v.size(); ++i) risingPerThread = risingPerThread && v[i] > v[i - 1];
        all.insert (all.end(), v.begin(), v.end());
    }
    std::sort (all.begin(), all.end());
    const bool unique = std::adjacent_find (all.begin(), all.end()) == all.end();
    const long long span = all.empty() ? 0 : (long long) all.back() - all.front() + 1;
    const int ops = kWorkers * kIterations * (2 + 3 * kPublishes);
    testkit::check (unique && risingPerThread && all.front() > 0 && span == (long long) all.size(),
                    "concurrent adds: ids unique, positive, rising per thread, none skipped",
                    "%d ids from %d threads, range %d .. %d (span %lld)", (int) all.size(), kWorkers, all.front(), all.back(), span);
    testkit::check (bad.load() == 0 && readerEntries.load() > 0 && readerMax.load() >= 2,
                    "no torn or misordered entry seen by workers or readers",
                    "%d violations; readers: %lld lists, %lld entries (up to %lld at once); workers saw %lld; %d ops in %.2f s",
                    bad.load(), readerLists.load(), readerEntries.load(), readerMax.load(), workerSeen.load(), ops, wall);
    const auto left = reg.others (-1, 2000.0, kInf);
    testkit::check (left.empty(), "every concurrently added instance removed itself", "%d entries left", (int) left.size());
}

//======================================================================================================================
static void testSeverity()
{
    std::printf ("collisionSeverity\n");
    constexpr int k = 100;   // the bin under test; bins 10 / 20 carry the spectra's maxima
    const auto pair = [] (float maxMine, float maxOther, float atMine, float atOther)
    {
        Spectrum m = flat (-60.0f), o = flat (-60.0f);
        m[10] = maxMine; o[20] = maxOther;
        m[k] = atMine; o[k] = atOther;
        return severityOf (m, o)[(size_t) k];
    };

    const float both = pair (-10, -10, -10, -10);
    testkit::check (same (both, 1.0f), "both at their maxima and equal: exactly 1", "%.6f", (double) both);

    const float edgeOut = pair (-10, -10, -34.01f, -34.01f), edgeAt = pair (-10, -10, -34, -34), edgeIn = pair (-10, -10, -33.5f, -33.5f);
    testkit::check (same (edgeOut, 0.0f) && same (edgeAt, 0.0f) && std::abs (edgeIn - 0.5 / 24.0) < 1e-6,
                    "quiet (windowDb = 24 below own maximum): exactly 0; just inside: > 0",
                    "24.01 dB below %.6f, 24 dB %.6f, 23.5 dB %.6f (expected %.6f)", (double) edgeOut, (double) edgeAt, (double) edgeIn, 0.5 / 24.0);

    // close in level, but one of them quiet relative to its own (much louder) maximum
    const float otherQuiet = pair (-10, 20, -10, -10), mineQuiet = pair (20, -10, -10, -10);
    testkit::check (same (otherQuiet, 0.0f) && same (mineQuiet, 0.0f), "either quiet (and equal levels): exactly 0",
                    "other 30 dB under its max %.6f, mine 30 dB under its max %.6f", (double) otherQuiet, (double) mineQuiet);

    // closeness: mine at its maximum, other d dB below it (and below its own maximum)
    double worstFormula = 0.0;
    bool monotonic = true;
    float prev = 2.0f;
    std::string row;
    for (double d : { 0.0, 1.5, 3.0, 6.0, 9.0, 11.99, 12.0, 15.0, 30.0 })
    {
        const float s = pair (-10, -10, -10, (float) (-10 - d));
        const double expected = std::sqrt (std::max (0.0, 1.0 - d / 24.0)) * std::max (0.0, 1.0 - d / 12.0);
        worstFormula = std::max (worstFormula, std::abs (s - expected));
        monotonic = monotonic && s <= prev;
        prev = s;
        char buf[32]; std::snprintf (buf, sizeof (buf), " %g:%.3f", d, (double) s); row += buf;
    }
    const float apart = pair (-10, -10, -10, -22), apartUp = pair (-10, 0, -10, 2);
    testkit::check (worstFormula < 1e-6 && monotonic && same (apart, 0.0f) && same (apartUp, 0.0f),
                    "closeness: sqrt(loud*loud)*(1-|d|/12), 0 at closeDb apart", "dB apart:severity%s; worst formula error %.1e", row.c_str(), worstFormula);

    // loudness: both equal, L dB under their maxima -> 1 - L / 24
    double worstLoud = 0.0;
    bool loudMono = true;
    prev = 2.0f;
    for (int L = 0; L <= 26; ++L)
    {
        const float s = pair (-10, -10, (float) (-10 - L), (float) (-10 - L));
        worstLoud = std::max (worstLoud, std::abs (s - std::max (0.0, 1.0 - L / 24.0)));
        loudMono = loudMono && s <= prev;
        prev = s;
    }
    testkit::check (worstLoud < 1e-6 && loudMono, "loudness: 1 - (max - level) / windowDb, monotonic",
                    "worst formula error %.1e over 0 .. 26 dB under the maxima", worstLoud);

    // random spectra: range, symmetry, level invariance, aliasing, determinism, default arguments
    std::mt19937 rng (11);
    testkit::UniformReal<double> u (-60.0, 0.0);
    bool range = true, symmetric = true, aliasOk = true, deterministic = true, defaults = true;
    double worstShift = 0.0, sum = 0.0;
    for (int trial = 0; trial < 500; ++trial)
    {
        Spectrum m, o, ms, os;
        for (int i = 0; i < kRegistryBins; ++i)
        {
            m[(size_t) i] = (float) u (rng);
            o[(size_t) i] = (float) (trial % 2 ? m[(size_t) i] + u (rng) * 0.3 : u (rng));   // half the trials correlated
            ms[(size_t) i] = m[(size_t) i] - 30.0f; os[(size_t) i] = o[(size_t) i] - 30.0f;
        }
        const auto s = severityOf (m, o), sr = severityOf (o, m), sh = severityOf (ms, os), again = severityOf (m, o);
        Spectrum d; collisionSeverity (m.data(), o.data(), kRegistryBins, d.data());
        Spectrum alias = m; collisionSeverity (alias.data(), o.data(), kRegistryBins, alias.data());
        Spectrum alias2 = o; collisionSeverity (m.data(), alias2.data(), kRegistryBins, alias2.data());
        for (int i = 0; i < kRegistryBins; ++i)
        {
            const float v = s[(size_t) i];
            range = range && v >= 0.0f && v <= 1.0f;
            symmetric = symmetric && same (v, sr[(size_t) i]);
            worstShift = std::max (worstShift, (double) std::abs (v - sh[(size_t) i]));
            aliasOk = aliasOk && same (v, alias[(size_t) i]) && same (v, alias2[(size_t) i]);
            deterministic = deterministic && same (v, again[(size_t) i]);
            defaults = defaults && same (v, d[(size_t) i]);
            sum += v;
        }
    }
    testkit::check (range && symmetric, "random spectra: within 0..1 and symmetric (mine <-> other)", "500 pairs, mean severity %.3f", sum / (500.0 * kRegistryBins));
    testkit::check (worstShift < 1e-5, "invariant to a common level change (-30 dB on both)", "worst difference %.1e", worstShift);
    testkit::check (aliasOk && deterministic && defaults, "output may alias either input; deterministic; defaults are 24 / 12 dB",
                    "alias %d, deterministic %d, defaults %d", aliasOk, deterministic, defaults);

    // silence: an idle instance publishes the analyser floor everywhere
    {
        const Spectrum loud = bump (300.0, -12.0, 6.0, -70.0);
        const auto idle = severityOf (loud, flat (kRegistrySilenceDb)), bothIdle = severityOf (flat (kRegistrySilenceDb), flat (kRegistrySilenceDb));
        const auto under = severityOf (flat (-125.0f), flat (-125.0f)), at = severityOf (flat (-120.0f), flat (-120.0f));
        const auto over = severityOf (flat (-119.99f), flat (-119.99f));
        float maxIdle = 0, maxBoth = 0, maxUnder = 0, maxAt = 0, minOver = 1;
        for (int i = 0; i < kRegistryBins; ++i)
        {
            maxIdle = std::max (maxIdle, idle[(size_t) i]); maxBoth = std::max (maxBoth, bothIdle[(size_t) i]);
            maxUnder = std::max (maxUnder, under[(size_t) i]); maxAt = std::max (maxAt, at[(size_t) i]);
            minOver = std::min (minOver, over[(size_t) i]);
        }
        testkit::check (same (maxIdle, 0.0f) && same (maxBoth, 0.0f) && same (maxUnder, 0.0f) && same (maxAt, 0.0f) && same (minOver, 1.0f),
                        "silence is quiet: idle other, both idle, both flat at <= -120 dBFS -> 0",
                        "max severity %.3f / %.3f / at -125 %.3f / at -120 %.3f; both flat at -119.99 dBFS (audible): min %.3f",
                        (double) maxIdle, (double) maxBoth, (double) maxUnder, (double) maxAt, (double) minOver);
    }

    // two overlapping tracks, mirror images on a log axis: the worst masking is where their levels cross
    {
        const Spectrum a = bump (150.0, -12.0, 8.0, -90.0), b = bump (250.0, -12.0, 8.0, -90.0);
        const auto s = severityOf (a, b);
        int at = 0;
        for (int i = 1; i < kRegistryBins; ++i) if (s[(size_t) i] > s[(size_t) at]) at = i;
        const double cross = std::sqrt (150.0 * 250.0), offOct = std::log2 (binFrequency (at) / cross);
        const double binOct = std::log2 (1000.0) / kRegistryBins;
        int lowNonZero = 0, highNonZero = 0;
        for (int i = 0; i < kRegistryBins; ++i)
        {
            if (binFrequency (i) < 40.0 && s[(size_t) i] > 0.0f) ++lowNonZero;
            if (binFrequency (i) > 2000.0 && s[(size_t) i] > 0.0f) ++highNonZero;
        }
        testkit::check (std::abs (offOct) <= 0.5 * binOct + 1e-9 && s[(size_t) at] > 0.8f && lowNonZero == 0 && highNonZero == 0,
                        "bumps at 150 / 250 Hz: worst at their crossing, 0 far away",
                        "worst %.3f at %.1f Hz (crossing %.1f Hz, %+.4f oct); non-zero bins < 40 Hz: %d, > 2 kHz: %d",
                        (double) s[(size_t) at], binFrequency (at), cross, offOct, lowNonZero, highNonZero);
    }

    // non-finite readings
    {
        bool ok = true, nanZero = true;
        for (int trial = 0; trial < 200; ++trial)
        {
            Spectrum m, o;
            for (int i = 0; i < kRegistryBins; ++i)
            {
                m[(size_t) i] = (float) u (rng); o[(size_t) i] = m[(size_t) i];
                const auto r = rng() % 16;
                if (r == 0) m[(size_t) i] = kNaNf; else if (r == 1) o[(size_t) i] = kNaNf;
                else if (r == 2 && trial % 4 == 0) m[(size_t) i] = kInff; else if (r == 3) o[(size_t) i] = -kInff;
            }
            const auto s = severityOf (m, o);
            for (int i = 0; i < kRegistryBins; ++i)
            {
                ok = ok && std::isfinite (s[(size_t) i]) && s[(size_t) i] >= 0.0f && s[(size_t) i] <= 1.0f;
                if (std::isnan (m[(size_t) i]) || std::isnan (o[(size_t) i]) || std::isinf (o[(size_t) i])) nanZero = nanZero && same (s[(size_t) i], 0.0f);
            }
        }
        testkit::check (ok && nanZero, "NaN / +-inf readings: finite 0..1, NaN and -inf bins are 0", "200 pairs, about 3 / 16 of the bins non-finite");
    }

    // parameters
    {
        Spectrum m = flat (-60.0f), o = flat (-60.0f);
        m[10] = -10; o[20] = -10; m[k] = -70; o[k] = -70;     // equal, 60 dB under both maxima
        Spectrum m2 = flat (-60.0f), o2 = flat (-60.0f);
        m2[10] = -10; o2[20] = -10; m2[k] = -10; o2[k] = -30; // mine at its max, other 20 dB under its own and mine
        const float wideWindow = severityOf (m, o, kInf, 12)[(size_t) k], plainWindow = severityOf (m, o)[(size_t) k];
        const float wideClose = severityOf (m2, o2, 24, kInf)[(size_t) k], plainClose = severityOf (m2, o2)[(size_t) k];
        const double expectedClose = std::sqrt (1.0 - 20.0 / 24.0);
        const Spectrum a = bump (150.0, -12.0, 8.0, -90.0), b = bump (250.0, -12.0, 8.0, -90.0);
        const bool nanDefault = sameSpectrum (severityOf (a, b, kNaN, kNaN), severityOf (a, b));
        Spectrum m3 = flat (-60.0f), o3 = flat (-60.0f);
        m3[k] = -10; o3[k] = -10; m3[k + 1] = -10.01f; o3[k + 1] = -10.01f;
        const auto zeroWin = severityOf (m3, o3, 0.0, 12), negWin = severityOf (m3, o3, -5.0, 12);
        testkit::check (same (wideWindow, 1.0f) && same (plainWindow, 0.0f) && std::abs (wideClose - expectedClose) < 1e-6 && same (plainClose, 0.0f)
                            && nanDefault && same (zeroWin[(size_t) k], 1.0f) && same (zeroWin[(size_t) k + 1], 0.0f) && sameSpectrum (zeroWin, negWin),
                        "parameters: +inf window / distance, NaN -> defaults, window <= 0 -> only the maxima",
                        "60 dB under the maxima: %.3f (inf window) / %.3f; 20 dB apart: %.4f (inf distance, expected %.4f) / %.3f; "
                        "window 0: max %.3f, 0.01 dB under %.3f",
                        (double) wideWindow, (double) plainWindow, (double) wideClose, expectedClose, (double) plainClose,
                        (double) zeroWin[(size_t) k], (double) zeroWin[(size_t) k + 1]);
    }

    // degenerate calls
    {
        Spectrum out = flat (-1.0f), m = flat (-10.0f);
        collisionSeverity (nullptr, m.data(), kRegistryBins, out.data());
        const bool zeros = sameSpectrum (out, flat (0.0f));
        out = flat (-1.0f);
        collisionSeverity (m.data(), m.data(), 0, out.data());
        collisionSeverity (m.data(), m.data(), -5, out.data());
        collisionSeverity (m.data(), m.data(), kRegistryBins, nullptr);
        testkit::check (zeros && sameSpectrum (out, flat (-1.0f)), "null input -> 0; n <= 0 or null output -> nothing written", "%d / %d", zeros, sameSpectrum (out, flat (-1.0f)));
    }
}

//======================================================================================================================
static void testIntegration()
{
    std::printf ("Two instances through the registry\n");
    auto& reg = InstanceRegistry::instance();
    const int me = reg.add ("Guitar"), other = reg.add ("Keys");
    const Spectrum mine = bump (400.0, -15.0, 5.0, -80.0), theirs = bump (600.0, -18.0, 5.0, -80.0);
    reg.publish (me, mine.data(), flat (-80).data(), 3.0);
    reg.publish (other, theirs.data(), flat (-80).data(), 3.1);
    const auto list = reg.others (me, 3.2);
    const Entry* e = findId (list, other);
    Spectrum viaRegistry; viaRegistry.fill (-1.0f);
    if (e != nullptr) collisionSeverity (mine.data(), e->post.data(), kRegistryBins, viaRegistry.data());
    const auto direct = severityOf (mine, theirs);
    float worst = 0; int at = 0;
    for (int i = 0; i < kRegistryBins; ++i) if (direct[(size_t) i] > worst) { worst = direct[(size_t) i]; at = i; }
    testkit::check (list.size() == 1 && e != nullptr && e->name == "Keys" && sameSpectrum (viaRegistry, direct),
                    "collision view path: others() -> collisionSeverity", "other '%s', worst %.3f at %.0f Hz",
                    e != nullptr ? e->name.c_str() : "-", (double) worst, binFrequency (at));
    reg.remove (me); reg.remove (other);
}

//======================================================================================================================
static void testAllocationAndCpu()
{
    std::printf ("Allocation and CPU (thread time)\n");
    auto& reg = InstanceRegistry::instance();
    std::vector<int> ids;
    for (int i = 0; i < 32; ++i) ids.push_back (reg.add ("Track " + std::to_string (i + 1)));
    const Spectrum p = bump (1000.0, -20.0, 3.0, -90.0), q = bump (800.0, -22.0, 3.0, -90.0);
    for (int id : ids) reg.publish (id, p.data(), q.data(), 1.0);
    const int extra = reg.add ("to remove");
    reg.publish (extra, p.data(), q.data(), 1.0);

    Spectrum sev;
    double acc = 0.0;
    gAllocs = 0; gCounting = true;
    for (int i = 0; i < 1000; ++i) reg.publish (ids[(size_t) i % ids.size()], p.data(), q.data(), 1.0 + i * 0.001);
    for (int i = 0; i < 1000; ++i) { collisionSeverity (p.data(), q.data(), kRegistryBins, sev.data()); acc += sev[100]; }
    for (int i = 0; i < 100000; ++i) acc += binFrequency (i % 300 - 20);
    reg.remove (extra);
    gCounting = false;
    testkit::check (gAllocs.load() == 0 && std::isfinite (acc), "no allocation in publish / remove / collisionSeverity / binFrequency",
                    "%lld allocations", gAllocs.load());

    if (REGISTRY_TEST_SANITIZED)
        testkit::check (true, "CPU gates", "skipped in a sanitizer build");
    else
    {
        const double scale = testkit::cpuGateScale();
        constexpr int kCalls = 2000;
        size_t listed = 0;
        const double tPublish = testkit::timeIt ([&] { for (int i = 0; i < kCalls; ++i) reg.publish (ids[(size_t) i % ids.size()], p.data(), q.data(), 2.0); }) / kCalls;
        const double tOthers = testkit::timeIt ([&] { for (int i = 0; i < kCalls; ++i) listed += reg.others (ids[0], 2.0).size(); }) / kCalls;
        Spectrum moving = p;   // a changing input and a use of every output, so the calls cannot be hoisted
        const double tSeverity = testkit::timeIt ([&]
        {
            for (int i = 0; i < kCalls; ++i)
            {
                moving[(size_t) (i % kRegistryBins)] += 0.001f;
                collisionSeverity (moving.data(), q.data(), kRegistryBins, sev.data());
                for (float v : sev) acc += v;
            }
        }) / kCalls;
        testkit::check (tPublish < 20e-6 * scale && tOthers < 200e-6 * scale && tSeverity < 20e-6 * scale && listed == (size_t) kCalls * 31 && std::isfinite (acc),
                        "per call: publish < 20 us, others (31 entries) < 200 us, severity < 20 us",
                        "publish %.2f us, others %.2f us, collisionSeverity %.2f us (gate scale %.1f)", tPublish * 1e6, tOthers * 1e6, tSeverity * 1e6, scale);
    }
    for (int id : ids) reg.remove (id);
}

int main()
{
    const ExitReport exitReport = runExitScenario();   // first: before any instance() call or thread in this process
    testTeardown (exitReport);
    testBins();
    testSingleton();
    testLifecycle();
    testStaleness();
    testSanitising();
    testExhaustion();
    testConcurrency();
    testSeverity();
    testIntegration();
    testAllocationAndCpu();
    return testkit::summary();
}
