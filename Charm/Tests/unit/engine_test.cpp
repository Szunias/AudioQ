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
        double err = 0;
        for (size_t i = 0; i < out[0].size(); ++i) err = std::max (err, (double) std::abs (out[0][i] - mix[i]));
        check (db (err) < -90.0, charm::flavourName (f), "max deviation %.1f dBFS", db (err));
    }

    std::printf ("\nper flavour at MAGIC 0.25 / 0.5 / 0.75 / 1 (auto gain on): finite, <= 0 dBFS, loudness held\n");
    for (int f = 0; f < charm::numFlavours; ++f)
        for (float m : { 0.25f, 0.5f, 0.75f, 1.0f })
        {
            charm::CharmEngine e; e.prepare (sr, 512);
            charm::CharmEngine::Settings s; s.flavour = f; s.magic = m;
            auto out = runEngine (e, mix, s);
            const size_t a = (size_t) (5 * sr);
            const double g = db (rms (out[0], a) / rms (mix, a));
            charm::CharmEngine e2; e2.prepare (sr, 512);
            s.autoGain = false;
            auto raw = runEngine (e2, mix, s);
            const double g2 = db (rms (raw[0], a) / rms (mix, a));
            char what[96]; std::snprintf (what, sizeof what, "%s @ %.2f", charm::flavourName (f), m);
            check (finite (out[0]) && finite (out[1]) && peak (out[0]) <= 1.0 && std::abs (g) < 1.5, what,
                   "auto-gain delta %+.2f dB, raw %+.2f dB, peak %.1f dBFS", g, g2, db (peak (out[0])));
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
        double err = 0;
        for (size_t i = 0; i < a[0].size(); ++i) err = std::max (err, (double) std::abs (a[0][i] - b[0][i]) + std::abs (a[1][i] - b[1][i]));
        check (db (err) < -140.0, charm::flavourName (f), "max difference %.1f dB", db (err));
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
