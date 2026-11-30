// CHARM engine integration test (pure C++): transparency, bounds, loudness, timing, CPU per flavour.
#include "CharmEngine.h"
#include "TestKit.h"
#include "../CharmSignals.h"

using namespace testkit;

static std::vector<Vec> runEngine (charm::CharmEngine& e, const Vec& in, charm::CharmEngine::Settings s, int block = 512)
{
    Vec L (in), R (in);
    for (size_t pos = 0; pos < in.size(); pos += (size_t) block)
    {
        const int n = (int) std::min ((size_t) block, in.size() - pos);
        e.process (L.data() + pos, R.data() + pos, n, s);
    }
    return { L, R };
}

/** max |a - b| that a NaN cannot hide: std::max (err, NaN) keeps err, so a NaN output would read as identical. */
static double maxAbsDiff (const Vec& a, const Vec& b, size_t n)
{
    double err = 0;
    for (size_t i = 0; i < n; ++i)
    {
        const double d = std::abs ((double) a[i] - (double) b[i]);
        err = std::isfinite (d) ? std::max (err, d) : INFINITY;
    }
    return err;
}

/** BS.1770 loudness (LUFS) of L/R over [from, end): one window spanning exactly that part, filters run from 0. */
static double lufsFrom (const Vec& L, const Vec& R, size_t from, double sr)
{
    charm::LoudnessMeter m;
    m.prepare (sr, (double) (L.size() - from) / sr);
    m.process (L.data(), R.data(), (int) L.size());
    return m.shortTermLufs();
}

int main()
{
    const double sr = 48000.0;
    const auto mix = sig::fullMix (sr, 8.0);

    std::printf ("transparency at MAGIC 0\n");
    for (int f = 0; f < charm::numFlavours; ++f)
    {
        charm::CharmEngine e; e.prepare (sr, 512);
        charm::CharmEngine::Settings s; s.flavour = f; s.magic = 0;
        auto out = runEngine (e, Vec (mix.begin(), mix.begin() + (long) (2 * sr)), s);
        const double err = std::max (maxAbsDiff (out[0], mix, out[0].size()), maxAbsDiff (out[1], mix, out[1].size()));
        check (db (err) < -90.0, charm::flavourName (f), "max deviation %.1f dBFS", db (err));
    }

    std::printf ("\nper flavour at MAGIC 0.25 / 0.5 / 0.75 / 1 (auto gain on, full mix): finite, <= 0 dBFS\n");
    for (int f = 0; f < charm::numFlavours; ++f)
        for (float m : { 0.25f, 0.5f, 0.75f, 1.0f })
        {
            charm::CharmEngine e; e.prepare (sr, 512);
            charm::CharmEngine::Settings s; s.flavour = f; s.magic = m;
            auto out = runEngine (e, mix, s);
            char what[96]; std::snprintf (what, sizeof what, "%s @ %.2f", charm::flavourName (f), m);
            check (finite (out[0]) && finite (out[1]) && peak (out[0]) <= 1.0 && peak (out[1]) <= 1.0, what,
                   "peak %.1f dBFS", db (std::max (peak (out[0]), peak (out[1]))));
        }

    // The full mix above barely changes level at any MAGIC (auto gain off moves it by < 0.2 dB), so it cannot
    // tell a working auto gain from a missing one. A dry vocal with Mix-Ready off gets several dB louder at
    // MAGIC 1 in the reverb flavours: there the gain has real work to do. Measured in LUFS (what it matches).
    std::printf ("\nauto gain holds the loudness where the effect changes it (vocal, Mix-Ready off, MAGIC 1, LUFS after 4 s)\n");
    {
        const auto vox = sig::vocal (sr, 8.0, 3);
        const size_t a = (size_t) (4 * sr);
        const double inLufs = lufsFrom (vox, vox, a, sr);
        int exercised = 0;
        for (int f = 0; f < charm::numFlavours; ++f)
        {
            charm::CharmEngine::Settings s; s.flavour = f; s.magic = 1.0f; s.duck = 0.0f;
            charm::CharmEngine on; on.prepare (sr, 512);
            const auto o = runEngine (on, vox, s);
            s.autoGain = false;
            charm::CharmEngine off; off.prepare (sr, 512);
            const auto r = runEngine (off, vox, s);
            const double dOn = lufsFrom (o[0], o[1], a, sr) - inLufs, dOff = lufsFrom (r[0], r[1], a, sr) - inLufs;
            const bool works = std::abs (dOff) >= 3.0;   // the effect alone moves the loudness: auto gain must act
            exercised += works ? 1 : 0;
            check (finite (o[0]) && finite (o[1]) && std::abs (dOn) <= 1.0 && (! works || std::abs (dOn) < std::abs (dOff) - 2.0),
                   charm::flavourName (f), "out - in %+.2f LU with auto gain, %+.2f LU without", dOn, dOff);
        }
        check (exercised >= 2, "(the case is valid: >= 2 flavours change the loudness by >= 3 LU on their own)", "%d flavours", exercised);
    }

    std::printf ("\nreset is complete: a used, re-prepared engine renders exactly like a fresh one\n");
    for (int f = 0; f < charm::numFlavours; ++f)
    {
        charm::CharmEngine::Settings s; s.flavour = f; s.magic = 0.7f; s.tone = -0.6f; s.variation = 0.4554f;
        charm::CharmEngine used; used.prepare (sr, 512);
        charm::CharmEngine::Settings other = s; other.magic = 1.0f; other.tone = 0.8f; other.throwAmount = 1.0f; other.flavour = (f + 2) % charm::numFlavours;
        runEngine (used, Vec (mix.begin(), mix.begin() + (long) sr), other);
        used.prepare (sr, 512);
        charm::CharmEngine fresh; fresh.prepare (sr, 512);
        const Vec part (mix.begin(), mix.begin() + (long) (2 * sr));
        auto a = runEngine (used, part, s), b = runEngine (fresh, part, s);
        const double err = maxAbsDiff (a[0], b[0], a[0].size()) + maxAbsDiff (a[1], b[1], a[1].size());
        check (db (err) < -140.0 && finite (b[0]), charm::flavourName (f), "max difference %.1f dB", db (err));
    }

    std::printf ("\nthe first block after prepare() / reset() plays at the Output trim (no 20 ms glide from unity)\n");
    {
        const auto tone = sine (sr, 1000.0, 0.2, 0.5f);   // -6 dBFS
        double worst = 0;
        for (float outDb : { -24.0f, -12.0f, 12.0f })
            for (bool ag : { false, true })
                for (int viaReset = 0; viaReset < 2; ++viaReset)
                {
                    charm::CharmEngine e; e.prepare (sr, 512);
                    charm::CharmEngine::Settings s; s.magic = 0.0f; s.autoGain = ag; s.outputDb = outDb;
                    if (viaReset)
                    {
                        charm::CharmEngine::Settings before = s; before.outputDb = 0.0f;
                        runEngine (e, tone, before);   // a session at 0 dB, then the host's reset at a new setting
                        e.reset();
                    }
                    const auto o = runEngine (e, Vec (tone.begin(), tone.begin() + 512), s);
                    const double g = db (rms (o[0], 0, 48) / rms (tone, 0, 48));   // first 1 ms
                    worst = std::isfinite (g) ? std::max (worst, std::abs (g - (double) outDb)) : INFINITY;
                }
        check (worst < 0.1, "Output -24 / -12 / +12 dB, auto gain off / on, after prepare and reset", "worst first-ms error %.3f dB", worst);
    }

    std::printf ("\nsample rates 8 .. 192 kHz: every flavour finite and bounded (default MAGIC and MAGIC 1)\n");
    for (double rate : { 8000.0, 11025.0, 22050.0, 44100.0, 96000.0, 192000.0 })
    {
        const auto in = sig::fullMix (rate, 3.0);
        int bad = 0;
        size_t firstBad = 0;
        for (int f = 0; f < charm::numFlavours; ++f)
            for (float m : { 0.35f, 1.0f })
            {
                charm::CharmEngine e; e.prepare (rate, 512);
                charm::CharmEngine::Settings s; s.flavour = f; s.magic = m;
                const auto o = runEngine (e, in, s);
                for (size_t i = 0; i < o[0].size(); ++i)
                    if (! std::isfinite (o[0][i]) || ! std::isfinite (o[1][i]) || std::abs (o[0][i]) > 1.0f || std::abs (o[1][i]) > 1.0f)
                    {
                        if (bad++ == 0) firstBad = i;
                        break;
                    }
            }
        char what[96], detail[96];
        std::snprintf (what, sizeof what, "%.3f kHz: all output finite, <= 0 dBFS", rate / 1000.0);
        if (bad == 0) std::snprintf (detail, sizeof detail, "12 runs");
        else          std::snprintf (detail, sizeof detail, "%d of 12 runs bad (first at %.1f ms)", bad, 1e3 * (double) firstBad / rate);
        check (bad == 0, what, "%s", detail);
    }

    std::printf ("\nnon-finite input never leaves as NaN / inf (the output stage maps it to silence)\n");
    for (int f = 0; f < charm::numFlavours; ++f)
    {
        Vec in (mix.begin(), mix.begin() + (long) sr);
        for (size_t i = 12000; i < 12064; ++i) in[i] = (i & 1) ? NAN : INFINITY;
        charm::CharmEngine e; e.prepare (sr, 512);
        charm::CharmEngine::Settings s; s.flavour = f; s.magic = 0.6f;
        const auto o = runEngine (e, in, s);
        check (finite (o[0]) && finite (o[1]), charm::flavourName (f), "");
    }

    std::printf ("\nCPU (MAGIC 1, 48 kHz stereo, 512 blocks)\n");
    for (int f = 0; f < charm::numFlavours; ++f)
    {
        charm::CharmEngine e; e.prepare (sr, 512);
        charm::CharmEngine::Settings s; s.flavour = f; s.magic = 1.0f;
        runEngine (e, Vec (mix.begin(), mix.begin() + (long) sr), s);
        const double t = timeIt ([&] { runEngine (e, mix, s); });
        const double pct = 100.0 * t / (mix.size() / sr);
        check (pct < 5.0 * cpuGateScale(), charm::flavourName (f), "%.2f %% of one core (gate %.1f %%)", pct, 5.0 * cpuGateScale());
    }
    return summary();
}
