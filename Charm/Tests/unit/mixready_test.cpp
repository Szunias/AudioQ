// CHARM - MixReady unit tests (pure C++17).
// Build: g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -I Source/dsp -I Tests/unit Tests/unit/mixready_test.cpp -o mixready_test

#include "MixReady.h"
#include "RealFFT.h"
#include "TestKit.h"

#include <cstdio>
#include <random>

using namespace testkit;
using charm::MixReady;

#define CHECK(...) testkit::check (__VA_ARGS__)

namespace
{
MixReady::Params prm (float amount, float envelope, float release = 0.25f)
{
    MixReady::Params p; p.amount = amount; p.envelope = envelope; p.release = release; return p;
}

struct Stereo { Vec L, R; };

/** Runs the ducker in blocks over copies of the wet signal. */
Stereo run (MixReady& m, const Vec& wL, const Vec& wR, const Vec& dL, const Vec& dR, int block = 512)
{
    Stereo s { wL, wR };
    const size_t n = s.L.size();
    for (size_t i = 0; i < n; i += (size_t) block)
    {
        const int len = (int) std::min ((size_t) block, n - i);
        m.process (s.L.data() + i, s.R.data() + i, dL.data() + i, dR.data() + i, len);
    }
    return s;
}

Vec add (const Vec& a, const Vec& b) { Vec r = a; for (size_t i = 0; i < r.size(); ++i) r[i] += b[i]; return r; }

double hfPeak (const Vec& v, double sr, double fc, size_t from)
{
    charm::Biquad h1, h2;
    h1.set (charm::Biquad::Type::highpass, (float) fc, 0.70710678f, 0, (float) sr);
    h2.set (charm::Biquad::Type::highpass, (float) fc, 0.70710678f, 0, (float) sr);
    double p = 0;
    for (size_t i = 0; i < v.size(); ++i)
    {
        const float y = h2.process (h1.process (v[i]));
        if (i >= from) p = std::max (p, (double) std::abs (y));
    }
    return p;
}

bool bitExact (const Vec& a, const Vec& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (a[i] != b[i]) return false;
    return true;
}
} // namespace

int main()
{
    const double sr = 48000.0;
    std::printf ("MixReady tests\n");

    // ------------------------------------------------------------------ 1. off == flat allpass sum
    // (8 and 11.025 kHz put the 6 kHz crossover at or above Nyquist: it is clamped together with its allpasses)
    for (double rate : { 8000.0, 11025.0, 44100.0, 48000.0, 96000.0, 192000.0 })
    {
        MixReady m; m.setParams (prm (0, 0)); m.prepare (rate, 512);
        const int order = 16;   // 65536-point impulse response
        const size_t N = (size_t) 1 << order;
        Vec imp (N, 0.0f); imp[0] = 1.0f;
        const Vec z (N, 0.0f);
        Stereo o = run (m, imp, imp, z, z, 480);
        RealFFT fft (order);
        std::vector<float> buf (N + 2, 0.0f);
        std::copy (o.L.begin(), o.L.end(), buf.begin());
        fft.forward (buf.data());
        double worst = 0;
        for (size_t k = 1; k <= N / 2; ++k)
        {
            const double hz = (double) k * rate / (double) N;
            if (hz < 10.0 || hz > 0.45 * rate) continue;
            const double mag = std::sqrt ((double) buf[2 * k] * buf[2 * k] + (double) buf[2 * k + 1] * buf[2 * k + 1]);
            worst = std::max (worst, std::abs (db (mag)));
        }
        char what[96];
        std::snprintf (what, sizeof (what), "amount 0, envelope 0: |H| flat @ %g kHz (impulse FFT)", rate / 1000.0);
        CHECK (worst < 0.1 && finite (o.L) && std::abs (o.L[0]) > 0.01 && bitExact (o.L, o.R), what,
               "max dev %.5f dB (10 Hz..0.45 fs), h[0] %.3f (zero latency)", worst, o.L[0]);
    }
    {
        // sine sweep and noise at 48 kHz, with a LOUD dry signal present: off must really be off
        MixReady m; m.setParams (prm (0, 0)); m.prepare (sr, 512);
        double worst = 0;
        for (double hz = 20.0; hz <= 20000.0; hz *= 1.18)
        {
            const Vec w = sine (sr, hz, 0.25, 0.25f), d = sine (sr, 700.0, 0.25, 0.8f);
            Stereo o = run (m, w, w, d, d);
            const double g = toneAmplitude (o.L, sr, hz, (size_t) (0.1 * sr), o.L.size()) / toneAmplitude (w, sr, hz, (size_t) (0.1 * sr), w.size());
            worst = std::max (worst, std::abs (db (g)));
        }
        CHECK (worst < 0.1, "amount 0: sine sweep 20 Hz-20 kHz flat (+-0.1 dB), loud dry present", "max dev %.5f dB", worst);

        MixReady q; q.setParams (prm (0, 0)); q.prepare (sr, 512);
        const Vec wn = noise (sr, 4.0, 0.2f, 3), dn = noise (sr, 4.0, 0.5f, 4);
        Stereo o = run (q, wn, wn, dn, dn);
        const double r = db (rms (o.L, (size_t) sr) / rms (wn, (size_t) sr));
        CHECK (std::abs (r) < 0.05 && q.getBandReductionDb (2) == 0.0f && q.getEnvelopeDuckDb() == 0.0f,
               "amount 0: white-noise level preserved, no gain applied", "%.4f dB", r);
    }

    // ------------------------------------------------------------------ 2. spectral ducking where the dry sits
    {
        const double secs = 2.0;
        const Vec w = add (add (sine (sr, 80, secs, 0.05f), sine (sr, 700, secs, 0.05f)), sine (sr, 9000, secs, 0.05f));
        const Vec d = sine (sr, 700, secs, 0.5f);
        auto measure = [&] (float amount, double hz)
        {
            MixReady m; m.setParams (prm (amount, 0)); m.prepare (sr, 512);
            Stereo o = run (m, w, w, d, d);
            return db (toneAmplitude (o.L, sr, hz, (size_t) (1.0 * sr), o.L.size()) / 0.05);
        };
        const double r700 = measure (1, 700) - measure (0, 700);
        const double r80 = measure (1, 80) - measure (0, 80);
        const double r9k = measure (1, 9000) - measure (0, 9000);
        CHECK (r700 <= -8.0, "amount 1: wet band under a loud dry 700 Hz reduced >= 8 dB", "%.2f dB", r700);
        CHECK (std::abs (r80) < 1.0 && std::abs (r9k) < 1.0, "distant bands (80 Hz, 9 kHz) change < 1 dB", "80 Hz %.3f dB, 9 kHz %.3f dB", r80, r9k);
        const double h700 = measure (0.5f, 700) - measure (0, 700);
        CHECK (std::abs (h700 + 6.0) < 1.5, "amount 0.5 -> about half the reduction", "%.2f dB", h700);

        // high band: dry 3 kHz ducks the wet 3 kHz, leaves 200 Hz alone
        const Vec w2 = add (sine (sr, 200, secs, 0.05f), sine (sr, 3000, secs, 0.05f));
        const Vec d2 = sine (sr, 3000, secs, 0.4f);
        MixReady a; a.setParams (prm (1, 0)); a.prepare (sr, 512);
        MixReady b; b.setParams (prm (0, 0)); b.prepare (sr, 512);
        Stereo oa = run (a, w2, w2, d2, d2), ob = run (b, w2, w2, d2, d2);
        const double r3k = db (toneAmplitude (oa.L, sr, 3000, (size_t) sr, oa.L.size()) / toneAmplitude (ob.L, sr, 3000, (size_t) sr, ob.L.size()));
        const double r200 = db (toneAmplitude (oa.L, sr, 200, (size_t) sr, oa.L.size()) / toneAmplitude (ob.L, sr, 200, (size_t) sr, ob.L.size()));
        CHECK (r3k <= -8.0 && std::abs (r200) < 1.0, "dry 3 kHz: wet 3 kHz ducked, wet 200 Hz untouched", "3 kHz %.2f dB, 200 Hz %.3f dB", r3k, r200);

        // wet clearly louder than the dry in that band -> left alone
        const Vec dq = sine (sr, 700, secs, 0.0125f);   // 12 dB under the wet 700 Hz
        MixReady c; c.setParams (prm (1, 0)); c.prepare (sr, 512);
        Stereo oc = run (c, w, w, dq, dq);
        const double rq = db (toneAmplitude (oc.L, sr, 700, (size_t) sr, oc.L.size()) / 0.05);
        CHECK (std::abs (rq) < 0.5, "wet 12 dB over the dry in a band -> no reduction", "%.3f dB", rq);

        // the formula: dry == wet level in a band -> 6 dB * amount
        const Vec de = sine (sr, 700, secs, 0.05f);
        MixReady e; e.setParams (prm (1, 0)); e.prepare (sr, 512);
        Stereo oe = run (e, sine (sr, 700, secs, 0.05f), sine (sr, 700, secs, 0.05f), de, de);
        CHECK (std::abs (e.getBandReductionDb (2) - 6.0f) < 1.0f, "dry == wet in a band -> ~6 dB reduction", "%.2f dB", e.getBandReductionDb (2));
        (void) oe;
    }

    // ------------------------------------------------------------------ 2b. no AM distortion from low-band detector ripple
    {
        // dry bass 45 Hz at the wet's level (linear region of the reduction curve, the most ripple-sensitive
        // point): the 2f ripple of both detectors must not modulate the wet 70 Hz (sidebands at 70 +- 90 Hz)
        const double secs = 3.0;
        const Vec w = sine (sr, 70, secs, 0.05f), d = sine (sr, 45, secs, 0.05f);
        MixReady m; m.setParams (prm (1, 0)); m.prepare (sr, 512);
        Stereo o = run (m, w, w, d, d);
        const size_t a0 = (size_t) (1.0 * sr);
        const double carrier = toneAmplitude (o.L, sr, 70, a0, o.L.size());
        const double side = std::max ({ toneAmplitude (o.L, sr, 160, a0, o.L.size()), toneAmplitude (o.L, sr, 250, a0, o.L.size()),
                                        toneAmplitude (o.L, sr, 20, a0, o.L.size()) });
        CHECK (m.getBandReductionDb (0) > 2.0f && db (side / carrier) < -45.0, "low band: detector ripple causes no audible AM",
               "reduction %.1f dB, sidebands %.1f dB re carrier", m.getBandReductionDb (0), db (side / carrier));
    }

    // ------------------------------------------------------------------ 3. attack and release of the spectral ducking
    {
        const double secs = 2.0;
        const size_t n = (size_t) (secs * sr), on = (size_t) (0.5 * sr), off = (size_t) (1.2 * sr);
        Vec d (n, 0.0f);
        for (size_t i = on; i < off; ++i) d[i] = 0.5f * (float) std::sin (2.0 * kPi * 700.0 * (double) i / sr);
        const Vec w = sine (sr, 700, secs, 0.05f);
        MixReady m; m.setParams (prm (1, 0, 0.25f)); m.prepare (sr, 512);
        Stereo o { w, w };
        std::vector<float> red (n / 32 + 1);
        for (size_t i = 0; i < n; i += 32)
        {
            m.process (o.L.data() + i, o.R.data() + i, d.data() + i, d.data() + i, 32);
            red[i / 32] = m.getBandReductionDb (2);
        }
        const float final = red[(off - 64) / 32];
        size_t t63 = 0;
        for (size_t k = on / 32; k < off / 32; ++k) if (red[k] >= 0.63f * final) { t63 = k * 32 - on; break; }
        size_t tRel = 0;
        for (size_t k = off / 32; k < red.size(); ++k) if (red[k] < 1.0f) { tRel = k * 32 - off; break; }
        CHECK (final > 11.0f && t63 > 0 && t63 < (size_t) (0.012 * sr), "spectral ducking attack fast (63 % within 12 ms)", "final %.1f dB, t63 %.1f ms", final, 1e3 * (double) t63 / sr);
        CHECK (tRel > (size_t) (0.05 * sr) && tRel < (size_t) (0.75 * sr), "release musical (to < 1 dB in 50 ms .. 3x release)", "%.0f ms", 1e3 * (double) tRel / sr);
    }

    // ------------------------------------------------------------------ 4. envelope ducking (classic ducked echo)
    {
        const double secs = 3.5, rel = 0.25;
        const size_t n = (size_t) (secs * sr), on = (size_t) (0.5 * sr), off = (size_t) (1.5 * sr);
        Vec d = noise (sr, secs, 0.25f, 9);
        for (size_t i = 0; i < n; ++i) if (i < on || i >= off) d[i] = 0.0f;
        const Vec w = sine (sr, 3000, secs, 0.1f);
        auto levelDb = [&] (const Vec& v, size_t a) { return db (rms (v, a, a + 480) / (0.1 / std::sqrt (2.0))); };   // 10 ms windows

        MixReady m; m.setParams (prm (0, 1, (float) rel)); m.prepare (sr, 512);
        Stereo o = run (m, w, w, d, d, 256);
        const double before = levelDb (o.L, on - 4800);
        double during = -1e9;
        for (size_t a = on + (size_t) (0.1 * sr); a + 480 < off; a += 480) during = std::max (during, levelDb (o.L, a));
        size_t back = 0;
        for (size_t a = off; a + 480 < n; a += 96) if (levelDb (o.L, a) > -1.0) { back = a - off; break; }
        const double at3 = levelDb (o.L, off + (size_t) (3 * rel * sr));
        CHECK (std::abs (before) < 0.1, "no dry -> no ducking", "%.3f dB", before);
        CHECK (during < -12.0, "envelope 1: wet ducked while the dry plays (up to -15 dB)", "%.2f dB", during);
        CHECK (back > (size_t) (0.05 * sr) && back <= (size_t) (3 * rel * sr) && at3 > -1.0, "wet recovers within 3x release (and not instantly)",
               "back within 1 dB after %.0f ms, at 3x release %.2f dB", 1e3 * (double) back / sr, at3);

        MixReady h; h.setParams (prm (0, 0.5f, (float) rel)); h.prepare (sr, 512);
        Stereo oh = run (h, w, w, d, d, 256);
        double dh = -1e9;
        for (size_t a = on + (size_t) (0.1 * sr); a + 480 < off; a += 480) dh = std::max (dh, levelDb (oh.L, a));
        CHECK (std::abs (dh + 7.5) < 1.5, "envelope 0.5 -> about -7.5 dB", "%.2f dB", dh);

        // auto threshold: a quiet source ducks just as much as a loud one (relative to its own peak)
        Vec dq = d;
        for (auto& v : dq) v *= 0.05f;   // -26 dB
        MixReady q; q.setParams (prm (0, 1, (float) rel)); q.prepare (sr, 512);
        Stereo oq = run (q, w, w, dq, dq, 256);
        double dqm = -1e9;
        for (size_t a = on + (size_t) (0.1 * sr); a + 480 < off; a += 480) dqm = std::max (dqm, levelDb (oq.L, a));
        CHECK (std::abs (dqm - during) < 1.5, "ducking depth is level independent (auto threshold)", "-26 dB source: %.2f dB vs %.2f dB", dqm, during);
    }

    // ------------------------------------------------------------------ 5. no clicks under gated dry + abrupt automation
    {
        const double secs = 8.0;
        const size_t n = (size_t) (secs * sr);
        const Vec w = sine (sr, 110, secs, 0.3f);
        std::mt19937 rng (5);
        testkit::UniformReal<float> u01 (0, 1);
        // dry: hard-gated (rectangular) noise and tone bursts, the worst case for a ducker
        Vec d = noise (sr, secs, 0.3f, 6);
        const Vec tone = sine (sr, 220, secs, 0.6f);
        bool gateOn = false; size_t nextFlip = 0;
        for (size_t i = 0; i < n; ++i)
        {
            if (i >= nextFlip) { gateOn = ! gateOn; nextFlip = i + (size_t) ((0.03 + 0.25 * u01 (rng)) * sr); }
            d[i] = gateOn ? ((i / (size_t) sr) % 2 ? d[i] : tone[i]) : 0.0f;
        }
        MixReady m; m.setParams (prm (1, 1, 0.1f)); m.prepare (sr, 512);
        Stereo o { w, w };
        for (size_t i = 0; i < n; i += 256)
        {
            if (u01 (rng) < 0.05f) m.setParams (prm (u01 (rng) < 0.5f ? 0.0f : 1.0f, u01 (rng) < 0.5f ? 0.0f : 1.0f, 0.02f + 0.5f * u01 (rng)));
            m.process (o.L.data() + i, o.R.data() + i, d.data() + i, d.data() + i, 256);
        }
        Vec stepRef = w;
        const size_t atPeak = (size_t) ((4.0 + 0.25 / 110.0) * sr);
        for (size_t i = atPeak; i < n; ++i) stepRef[i] *= 0.99f;
        const double hf = hfPeak (o.L, sr, 6000, (size_t) (0.05 * sr));
        const double hfStep = hfPeak (stepRef, sr, 6000, (size_t) (0.05 * sr));
        CHECK (hf < 0.25 * hfStep, "gated dry + abrupt automation: no clicks on the wet", "HF peak %.2e (a 1%% gain step gives %.2e)", hf, hfStep);
    }

    // ------------------------------------------------------------------ 6. random automation, all sample rates
    for (double rate : { 8000.0, 11025.0, 44100.0, 48000.0, 96000.0, 192000.0 })
    {
        MixReady m; m.prepare (rate, 1024);
        std::mt19937 rng ((unsigned) rate + 1);
        testkit::UniformReal<float> u01 (0, 1);
        const double secs = 5.0;
        const size_t n = (size_t) (secs * rate);
        Vec wL = noise (rate, secs, 0.3f, 1), wR = noise (rate, secs, 0.3f, 2), dL = noise (rate, secs, 0.3f, 3), dR = noise (rate, secs, 0.3f, 4);
        double inPeak = 0;
        for (size_t i = 0; i < n; ++i)
        {
            for (Vec* v : { &wL, &wR, &dL, &dR }) (*v)[i] = charm::clampf ((*v)[i], -1, 1);
            if ((i / (size_t) (0.2 * rate)) % 5 == 4) { wL[i] = (i % 61) < 30 ? 1.0f : -1.0f; wR[i] = -wL[i]; }
            if ((i / (size_t) (0.3 * rate)) % 3 == 1) { dL[i] = dR[i] = 0.0f; }
            inPeak = std::max ({ inPeak, (double) std::abs (wL[i]), (double) std::abs (wR[i]) });
        }
        bool ok = true; double pk = 0;
        for (size_t i = 0; i < n;)
        {
            const int len = (int) std::min<size_t> (1 + rng() % 1024, n - i);
            m.setParams (prm (u01 (rng), u01 (rng), 3.5f * u01 (rng) * u01 (rng)));
            m.process (wL.data() + i, wR.data() + i, dL.data() + i, dR.data() + i, len);
            for (int k = 0; k < len; ++k)
            {
                ok = ok && std::isfinite (wL[i + (size_t) k]) && std::isfinite (wR[i + (size_t) k]);
                pk = std::max ({ pk, (double) std::abs (wL[i + (size_t) k]), (double) std::abs (wR[i + (size_t) k]) });
            }
            i += (size_t) len;
        }
        MixReady::Params bad; bad.amount = NAN; bad.envelope = INFINITY; bad.release = NAN;
        m.setParams (bad);
        Vec a = noise (rate, 0.2, 0.3f, 7), b = a, c = noise (rate, 0.2, 0.3f, 8);
        m.process (a.data(), b.data(), c.data(), c.data(), (int) a.size());
        ok = ok && finite (a) && finite (b);
        char what[96];
        std::snprintf (what, sizeof (what), "random automation @ %g kHz: finite, bounded", rate / 1000.0);
        CHECK (ok && pk < 2.0 * inPeak, what, "out peak %.3f (in peak %.2f)", pk, inPeak);
    }

    // ------------------------------------------------------------------ 7. reset()
    {
        MixReady m; m.setParams (prm (1, 1)); m.prepare (sr, 512);
        const Vec w = noise (sr, 1.0, 0.3f, 1), d = noise (sr, 1.0, 0.5f, 2);
        run (m, w, w, d, d);
        const bool wasDucking = m.getBandReductionDb (3) > 1.0f && m.getEnvelopeDuckDb() > 1.0f;
        m.reset();
        const Vec z ((size_t) sr, 0.0f);
        Stereo s = run (m, z, z, z, z);
        CHECK (wasDucking && peak (s.L) == 0.0 && peak (s.R) == 0.0 && m.getBandReductionDb (3) == 0.0f, "reset() clears filters and followers", "");

        MixReady fresh; fresh.setParams (prm (1, 1)); fresh.prepare (sr, 512);
        m.reset();
        Stereo r1 = run (m, w, w, d, d, 333), r2 = run (fresh, w, w, d, d, 333);
        CHECK (bitExact (r1.L, r2.L) && bitExact (r1.R, r2.R), "reset() -> identical to a freshly prepared instance", "");
    }

    // ------------------------------------------------------------------ 8. denormals: long silent tail costs no more than audio
    {
        MixReady m; m.setParams (prm (1, 1, 2.0f)); m.prepare (sr, 512);
        Vec w = noise (sr, 1.0, 0.3f, 1), d = noise (sr, 1.0, 0.3f, 2);
        const double tSig = timeIt ([&] { run (m, w, w, d, d); });
        const Vec z ((size_t) (10.0 * sr), 0.0f);
        const double tSil = timeIt ([&] { run (m, z, z, z, z); }) / 10.0;
        CHECK (tSil < 3.0 * tSig, "silent tail after audio: no denormal slowdown", "%.2f ms/s silence vs %.2f ms/s audio", 1e3 * tSil, 1e3 * tSig);
    }

    // ------------------------------------------------------------------ 9. CPU
    {
        MixReady m; m.setParams (prm (1, 1)); m.prepare (sr, 512);
        const double seconds = 20.0;
        Vec wL = noise (sr, seconds, 0.3f, 1), wR = noise (sr, seconds, 0.3f, 2);
        const Vec dL = noise (sr, seconds, 0.3f, 3), dR = noise (sr, seconds, 0.3f, 4);
        const double t = timeIt ([&] {
            for (size_t i = 0; i + 512 <= wL.size(); i += 512) { m.setParams (prm (1, 1)); m.process (wL.data() + i, wR.data() + i, dL.data() + i, dR.data() + i, 512); }
        });
        const double pct = 100.0 * t / seconds;
        CHECK (pct < 0.5 * testkit::cpuGateScale() && finite (wL), "CPU, stereo 48 kHz (6 bands x wet+dry)", "%.3f %% of one core", pct);
    }

    return summary();
}
