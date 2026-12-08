// RealFft: matches a direct DFT; inverse(forward(x)) == x; sizes 2 .. 65536.
#include "TestKit.h"
#include "../../Source/dsp/Fft.h"
#include <complex>

using namespace vernier::dsp;

int main()
{
    std::printf ("RealFft\n");
    std::mt19937 rng (7);
    for (int order : { 1, 2, 3, 5, 8, 10 })
    {
        const int n = 1 << order;
        std::vector<double> x ((size_t) n), spec ((size_t) (n + 2)), back ((size_t) n);
        for (auto& v : x) v = testkit::UniformReal (-1.0, 1.0) (rng);
        RealFft<double> fft; fft.prepare (order);
        fft.forward (x.data(), spec.data());
        double err = 0.0;
        for (int k = 0; k <= n / 2; ++k)
        {
            std::complex<double> ref {};
            for (int t = 0; t < n; ++t) ref += x[(size_t) t] * std::polar (1.0, -2.0 * testkit::kPi * k * t / n);
            err = std::max (err, std::abs (ref - std::complex<double> (spec[(size_t) (2 * k)], spec[(size_t) (2 * k + 1)])));
        }
        fft.inverse (spec.data(), back.data());
        double rt = 0.0;
        for (int t = 0; t < n; ++t) rt = std::max (rt, std::abs (back[(size_t) t] - x[(size_t) t]));
        testkit::check (err < 1e-9 * n && rt < 1e-12, "forward == DFT and round trip", "N %d: DFT err %.2e, round trip %.2e", n, err, rt);
    }
    for (int order : { 12, 16 })
    {
        const int n = 1 << order;
        std::vector<float> x ((size_t) n), spec ((size_t) (n + 2)), back ((size_t) n);
        for (auto& v : x) v = (float) testkit::UniformReal (-1.0, 1.0) (rng);
        RealFft<float> fft; fft.prepare (order);
        fft.forward (x.data(), spec.data());
        fft.inverse (spec.data(), back.data());
        double rt = 0.0;
        for (int t = 0; t < n; ++t) rt = std::max (rt, (double) std::abs (back[(size_t) t] - x[(size_t) t]));
        // a unit impulse at t0 has |X[k]| == 1 everywhere
        std::fill (x.begin(), x.end(), 0.0f); x[5] = 1.0f;
        fft.forward (x.data(), spec.data());
        double flat = 0.0;
        for (int k = 0; k <= n / 2; ++k) flat = std::max (flat, std::abs (std::hypot ((double) spec[(size_t) (2 * k)], (double) spec[(size_t) (2 * k + 1)]) - 1.0));
        testkit::check (rt < 1e-5 && flat < 1e-5, "float round trip and impulse spectrum", "N %d: round trip %.2e, impulse |X| err %.2e", n, rt, flat);
    }
    return testkit::summary();
}
