// Offline tests for the ZeroRes engine (no plugin host needed).
#include "../source/dsp/Engine.h"

#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <random>
#include <thread>
#include <vector>
#if defined(__SSE__)
#include <xmmintrin.h>
#endif

using namespace zerores;
static constexpr double FS = 48000.0;
static constexpr double PI = 3.14159265358979323846;
static std::mt19937 rng(1);
static bool allOk = true;

static void check(const char* name, bool ok, const char* fmt, double a = 0, double b = 0, double c = 0)
{
    allOk &= ok;
    std::printf("[%s] %s: ", ok ? "PASS" : "FAIL", name);
    std::printf(fmt, a, b, c);
    std::printf("\n");
}

static std::vector<float> pink(size_t n, double gain)
{
    std::normal_distribution<double> nd;
    const double b[4] = {0.049922035, -0.095993537, 0.050612699, -0.004408786};
    const double a[4] = {1, -2.494956002, 2.017265875, -0.522189400};
    double x[4] = {}, y[4] = {};
    std::vector<float> out(n);
    for (size_t i = 0; i < n; ++i) {
        x[3] = x[2]; x[2] = x[1]; x[1] = x[0]; x[0] = nd(rng);
        y[3] = y[2]; y[2] = y[1]; y[1] = y[0];
        y[0] = b[0] * x[0] + b[1] * x[1] + b[2] * x[2] + b[3] * x[3] - a[1] * y[1] - a[2] * y[2] - a[3] * y[3];
        out[i] = (float)(y[0] * gain);
    }
    return out;
}

static std::vector<float> resonator(const std::vector<float>& in, double f0, double q, double gdb)
{
    const double A = std::pow(10.0, gdb / 40), w0 = 2 * PI * f0 / FS, al = std::sin(w0) / (2 * q);
    double b0 = 1 + al * A, b1 = -2 * std::cos(w0), b2 = 1 - al * A, a0 = 1 + al / A, a1 = b1, a2 = 1 - al / A;
    b0 /= a0; b1 /= a0; b2 /= a0; a1 /= a0; a2 /= a0;
    double z1 = 0, z2 = 0;
    std::vector<float> out(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        const double x = in[i], y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        out[i] = (float)y;
    }
    return out;
}

// Welch PSD band level (dB), 8192 Hann, 50 % overlap
static double bandDb(const std::vector<float>& x, double f0, double widthOct = 1.0 / 12)
{
    const int N = 8192;
    std::vector<double> acc(N / 2 + 1, 0.0);
    std::vector<std::complex<double>> buf(N);
    int frames = 0;
    for (size_t s = 0; s + N <= x.size(); s += N / 2, ++frames) {
        for (int i = 0; i < N; ++i) buf[i] = x[s + i] * (0.5 - 0.5 * std::cos(2 * PI * i / N));
        // naive DFT only for bins of interest
        const double lo = f0 * std::pow(2.0, -widthOct / 2), hi = f0 * std::pow(2.0, widthOct / 2);
        for (int k = (int)std::ceil(lo * N / FS); k <= (int)std::floor(hi * N / FS); ++k) {
            std::complex<double> sum = 0, w = std::polar(1.0, -2 * PI * k / N), wk = 1;
            for (int i = 0; i < N; ++i, wk *= w) sum += buf[i] * wk;
            acc[k] += std::norm(sum);
        }
    }
    double s = 0;
    int cnt = 0;
    const double lo = f0 * std::pow(2.0, -widthOct / 2), hi = f0 * std::pow(2.0, widthOct / 2);
    for (int k = (int)std::ceil(lo * N / FS); k <= (int)std::floor(hi * N / FS); ++k, ++cnt) s += acc[k];
    return 10 * std::log10(s / std::max(1, cnt) / std::max(1, frames) + 1e-30);
}

struct RunResult {
    std::vector<float> out;
    std::vector<std::vector<float>> curves;   // display curve per hop
};

static RunResult run(const std::vector<float>& x, const Params& p, int block = 128,
                     const std::vector<float>* key = nullptr, bool logCurves = false)
{
    Engine e;
    e.setParams(p);
    e.prepare(FS, 1);
    e.setParams(p);
    RunResult r;
    r.out = x;
    std::vector<float> curve(e.numFine());
    for (size_t i = 0; i < x.size(); i += block) {
        const int n = (int)std::min<size_t>(block, x.size() - i);
        float* io[1] = {r.out.data() + i};
        const float* k[1] = {key ? key->data() + i : nullptr};
        e.process(io, 1, n, key ? k : nullptr, key ? 1 : 0);
        if (logCurves && ((i / block) % 2 == 0)) {
            e.copyDisplayCurve(curve.data(), (int)curve.size());
            r.curves.push_back(curve);
        }
    }
    return r;
}

int main()
{
#if defined(__SSE__)
    _mm_setcsr(_mm_getcsr() | 0x8040);   // FTZ / DAZ like a plugin host
#endif
    // 1. null test
    {
        auto x = pink(FS * 2, 0.1);
        Params p; p.depth = 0; p.maxCutDb = 0;
        auto r = run(x, p);
        double md = 0;
        for (size_t i = 0; i < x.size(); ++i) md = std::max(md, (double)std::abs(r.out[i] - x[i]));
        check("null (max cut 0)", md < 1e-6, "max diff %.2e", md);
    }
    // 2. latency (impulse peak position)
    {
        std::vector<float> imp(4096, 0.0f); imp[0] = 1.0f;
        Params p; p.maxCutDb = 0;
        auto r = run(imp, p);
        int pk = 0;
        for (int i = 0; i < 4096; ++i) if (std::abs(r.out[i]) > std::abs(r.out[pk])) pk = i;
        check("latency", pk == 0 && Engine::latencySamples() == 0, "peak at sample %.0f", pk);
    }
    // 3. resonance cut
    auto base = pink(FS * 4, 0.1);
    auto res = resonator(base, 3150, 12, 14);
    {
        Params p; p.depth = 6; p.detail = 7;
        auto r6 = run(res, p);
        p.depth = 9;
        auto r9 = run(res, p);
        const double c6 = bandDb(res, 3150) - bandDb(r6.out, 3150);
        const double c9 = bandDb(res, 3150) - bandDb(r9.out, 3150);
        const double off = bandDb(res, 800, 1.0 / 3) - bandDb(r6.out, 800, 1.0 / 3);
        check("resonance cut", c6 > 4 && c9 > 8 && off < 1.0, "depth6 %.1f dB, depth9 %.1f dB, off-peak %.2f dB", c6, c9, off);
    }
    // 4. level dependence
    {
        auto scaled = [&](double g) { auto y = res; for (auto& v : y) v *= (float)g; return y; };
        auto cut = [&](double g, Params::Mode m) {
            auto in = scaled(g);
            Params p; p.depth = 6; p.detail = 7; p.mode = m;
            auto r = run(in, p);
            return bandDb(in, 3150) - bandDb(r.out, 3150);
        };
        const double s0 = cut(1, Params::Mode::Soft), s1 = cut(0.03, Params::Mode::Soft);
        const double h0 = cut(1, Params::Mode::Hard), h1 = cut(0.03, Params::Mode::Hard);
        check("soft level-independent", std::abs(s0 - s1) < 1.5, "0 dB %.1f / -30 dB %.1f", s0, s1);
        check("hard level-dependent", h0 - h1 > 3, "0 dB %.1f / -30 dB %.1f", h0, h1);
    }
    // 5. sidechain
    {
        auto main = pink(FS * 3, 0.1);
        std::vector<float> key(main.size());
        for (size_t i = 0; i < key.size(); ++i) key[i] = (float)(0.3 * std::sin(2 * PI * 1000 * i / FS));
        Params p; p.depth = 6; p.detail = 6;
        auto r = run(main, p, 128, &key);
        const double red = bandDb(main, 1000) - bandDb(r.out, 1000);
        check("sidechain duck", red > 3, "1 kHz reduced %.1f dB", red);
    }
    // 6. flicker on plain noise
    {
        auto x = pink(FS * 3, 0.1);
        Params p; p.depth = 5; p.detail = 5;
        auto r = run(x, p, 128, nullptr, true);
        const size_t nf = r.curves[0].size();
        double maxStd = 0, mean = 0; size_t cnt = 0;
        for (size_t f = 0; f < nf; ++f) {
            double s = 0, s2 = 0; size_t n = 0;
            for (size_t t = 20; t < r.curves.size(); ++t) { s += r.curves[t][f]; s2 += r.curves[t][f] * r.curves[t][f]; ++n; }
            const double m = s / n; mean += s; cnt += n;
            maxStd = std::max(maxStd, std::sqrt(std::max(0.0, s2 / n - m * m)));
        }
        check("low flicker on noise", maxStd < 1.5 && mean / cnt < 2, "max std %.2f dB, mean %.2f dB", maxStd, mean / cnt);
    }
    // 7. block-size independence (host buffer sizes)
    {
        Params p; p.depth = 6; p.detail = 7;
        auto a = run(res, p, 64), b = run(res, p, 1000), c = run(res, p, 1);
        double md = 0;
        for (size_t i = 0; i < res.size(); ++i)
            md = std::max({md, (double)std::abs(a.out[i] - b.out[i]), (double)std::abs(a.out[i] - c.out[i])});
        check("block-size independent", md < 1e-5, "max diff %.2e", md);
    }
    // 8. stability with silence / huge / denormal input
    {
        std::vector<float> x(FS, 0.0f);
        for (size_t i = FS / 4; i < FS / 2; ++i) x[i] = (i % 2) ? 8.0f : -8.0f;   // loud square at Nyquist
        for (size_t i = FS / 2; i < FS; ++i) x[i] = 1e-30f;
        Params p; p.depth = 10; p.detail = 10; p.attack = 0; p.release = 0;
        auto r = run(x, p);
        bool finite = true; double mx = 0;
        for (auto v : r.out) { finite &= std::isfinite(v); mx = std::max(mx, (double)std::abs(v)); }
        check("stability", finite && mx < 20, "finite=%.0f max=%.2f", finite, mx);
    }
    // 9. detail change at runtime (worker swaps fit)
    {
        Engine e; Params p; p.detail = 2; e.setParams(p); e.prepare(FS, 1);
        auto x = res;
        float* io[1];
        for (size_t i = 0; i < x.size(); i += 256) {
            if (i == x.size() / 2) { p.detail = 9; e.setParams(p); }
            io[0] = x.data() + i;
            e.process(io, 1, (int)std::min<size_t>(256, x.size() - i));
        }
        bool finite = true;
        for (auto v : x) finite &= std::isfinite(v);
        for (int w = 0; w < 200 && e.fitPending(); ++w) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        check("runtime detail change", finite && !e.fitPending(), "finite=%.0f", finite);
    }
    // 10. offline render determinism (parameter change mid-render)
    {
        auto render = [&]() {
            Engine e; Params p; p.detail = 2; e.setNonRealtime(true); e.setParams(p); e.prepare(FS, 1);
            auto x = res;
            for (size_t i = 0; i < x.size(); i += 512) {
                if (i == 512 * 40) { p.detail = 8; p.tiltDetailHi = 0.5f; e.setParams(p); }
                float* io[1] = {x.data() + i};
                e.process(io, 1, (int)std::min<size_t>(512, x.size() - i));
            }
            return x;
        };
        auto a = render(), b = render();
        double md = 0;
        for (size_t i = 0; i < a.size(); ++i) md = std::max(md, (double)std::abs(a[i] - b[i]));
        check("offline determinism", md == 0.0, "max diff %.2e", md);
    }
    // 11. other sample rates: zero latency, stable, still cuts a resonant tone
    for (double sr : {44100.0, 88200.0, 96000.0, 192000.0}) {
        Engine e; Params p; p.depth = 8; p.detail = 7; e.setParams(p); e.prepare(sr, 2);
        std::normal_distribution<double> nd;
        const size_t n = (size_t)(sr * 2);
        std::vector<float> l(n), r(n);
        for (size_t i = 0; i < n; ++i) {
            const double tone = 0.2 * std::sin(2 * PI * 3000.0 * i / sr);
            l[i] = (float)(tone + 0.01 * nd(rng));
            r[i] = (float)(tone + 0.01 * nd(rng));
        }
        auto inL = l;
        for (size_t i = 0; i < n; i += 480) {
            float* io[2] = {l.data() + i, r.data() + i};
            e.process(io, 2, (int)std::min<size_t>(480, n - i));
        }
        // tone level in the last second via Goertzel
        auto tone = [&](const std::vector<float>& x) {
            const size_t a = n / 2;
            std::complex<double> s = 0;
            for (size_t i = a; i < n; ++i) s += (double)x[i] * std::polar(1.0, -2 * PI * 3000.0 * i / sr);
            return 20 * std::log10(std::abs(s) + 1e-30);
        };
        bool finite = true;
        for (auto v : l) finite &= std::isfinite(v);
        const double red = tone(inL) - tone(l);
        char name[64];
        std::snprintf(name, sizeof name, "sample rate %.1f kHz", sr / 1000);
        check(name, finite && red > 3, "tone cut %.1f dB (fft %.0f)", red, e.fftSize());
    }
    // 12. speed (stereo, 48 kHz)
    {
        Engine e; Params p; e.setParams(p); e.prepare(FS, 2);
        auto l = pink(FS * 10, 0.1), r = pink(FS * 10, 0.1);
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t i = 0; i < l.size(); i += 128) {
            float* io[2] = {l.data() + i, r.data() + i};
            e.process(io, 2, 128);
        }
        const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("[info] stereo 48 kHz: %.1fx realtime (%.1f %% of one core)\n", 10.0 / dt, dt / 10.0 * 100);
    }
    std::printf("%s\n", allOk ? "ALL PASS" : "SOME FAILED");
    return allOk ? 0 : 1;
}
