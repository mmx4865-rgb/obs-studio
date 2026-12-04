/* P1 LIMITER DSP unit tests. SPDX-License-Identifier: GPL-2.0-or-later */

#include "../src/p1_dsp.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace p1;

static int g_fails = 0;
#define CHECK(cond, ...)                          \
	do {                                      \
		if (!(cond)) {                    \
			std::printf("FAIL: ");    \
			std::printf(__VA_ARGS__); \
			std::printf("\n");        \
			g_fails++;                \
		}                                 \
	} while (0)

static const double kPi = 3.141592653589793;

static float frand()
{
	return (float)std::rand() / (float)RAND_MAX * 2.0f - 1.0f;
}

static Params make(double t, double c, double r = 50.0, bool a = true)
{
	Params p;
	p.threshold_db = t;
	p.ceiling_db = c;
	p.release_ms = r;
	p.auto_release = a;
	return p;
}

/* run in random sized blocks (1..1024) like a host; returns max |out| */
static float run(Limiter &lim, std::vector<float> &l, std::vector<float> &r, bool in_place = false)
{
	const size_t n = l.size();
	std::vector<float> ol(n), orr(n);
	size_t pos = 0;
	while (pos < n) {
		size_t b = 1 + (size_t)(std::rand() % 1024);
		if (pos + b > n)
			b = n - pos;
		const float *in[2] = {&l[pos], &r[pos]};
		float *out[2] = {in_place ? &l[pos] : &ol[pos], in_place ? &r[pos] : &orr[pos]};
		lim.process(in, out, 2, (int)b);
		pos += b;
	}
	if (!in_place) {
		l = ol;
		r = orr;
	}
	float mx = 0.0f;
	for (size_t i = 0; i < n; i++) {
		if (!std::isfinite(l[i]) || !std::isfinite(r[i])) {
			g_fails++;
			std::printf("FAIL: non-finite output\n");
			return 1e9f;
		}
		mx = std::fmax(mx, std::fmax(std::fabs(l[i]), std::fabs(r[i])));
	}
	return mx;
}

/* steady tone through the limiter; returns output peak (dB) of the second half and THD+N */
static double tone(Limiter &lim, double freq, double amp_db, double *thd)
{
	const int n = (int)lim.sample_rate() * 3;
	std::vector<float> x(n);
	const double amp = db_to_lin(amp_db);
	for (int i = 0; i < n; i++)
		x[i] = (float)(amp * std::sin(2 * kPi * freq * i / lim.sample_rate()));
	const float *in[2] = {x.data(), x.data()};
	float *out[2] = {x.data(), nullptr};
	lim.reset();
	lim.process(in, out, 2, n);

	const int a = n / 2;
	double mx = 0, ss = 0, sc = 0, cc = 0, xs = 0, xc = 0;
	for (int i = a; i < n; i++) {
		double s = std::sin(2 * kPi * freq * i / lim.sample_rate()), c = std::cos(2 * kPi * freq * i / lim.sample_rate());
		ss += s * s;
		cc += c * c;
		sc += s * c;
		xs += x[i] * s;
		xc += x[i] * c;
		mx = std::fmax(mx, std::fabs(x[i]));
	}
	if (thd) {
		double det = ss * cc - sc * sc, A = (xs * cc - xc * sc) / det, B = (xc * ss - xs * sc) / det, e = 0, t = 0;
		for (int i = a; i < n; i++) {
			double f = A * std::sin(2 * kPi * freq * i / lim.sample_rate()) +
				   B * std::cos(2 * kPi * freq * i / lim.sample_rate());
			e += (x[i] - f) * (x[i] - f);
			t += f * f;
		}
		*thd = 10 * std::log10(e / t);
	}
	return lin_to_db(mx);
}

int main()
{
	std::srand(1234);
	auto lim = std::make_unique<Limiter>();
	int cases = 0;

	/* 1. brickwall on every sample, whole parameter grid */
	{
		const double rates[] = {44100, 48000, 96000};
		const double thrs[] = {0, -6, -12, -24};
		const double ceils[] = {0, -0.1, -1, -6, -12};
		const double rels[] = {10, 50, 1000};
		const size_t N = 48000 * 2;
		std::vector<float> L(N), R(N);
		for (double sr : rates)
			for (double t : thrs)
				for (double c : ceils)
					for (double rl : rels)
						for (int a = 0; a < 2; a++) {
							lim->set_sample_rate(sr);
							lim->set_params(make(t, c, rl, a != 0));
							lim->reset();
							for (size_t i = 0; i < N; i++) {
								float burst = (i / 4800) % 2 ? 1.0f : 0.05f;
								float spike = (std::rand() % 500 == 0) ? 4.0f : 1.0f;
								L[i] = frand() * burst * spike;
								R[i] = (float)std::sin((double)i * 0.05) * burst;
							}
							float mx = run(*lim, L, R, (cases % 2) == 0);
							float cl = (float)db_to_lin(c);
							CHECK(mx <= cl * 1.000001f,
							      "overshoot sr=%g thr=%g ceil=%g rel=%g auto=%d max=%g ceil=%g", sr,
							      t, c, rl, a, mx, cl);
							cases++;
						}
	}

	/* 2. static curve is monotonic, never above the ceiling, and the
	 *    reduction grows with level (the original P1 knee did not) */
	{
		double prev_out = -1e9, prev_gr = -1;
		bool mono = true, gr_mono = true, above = false;
		for (double l = -20; l <= 10; l += 0.01) {
			double o = static_curve(l, -1.0);
			if (o < prev_out - 1e-12)
				mono = false;
			if (l - o < prev_gr - 1e-12)
				gr_mono = false;
			if (o > -1.0 + 1e-12)
				above = true;
			prev_out = o;
			prev_gr = l - o;
		}
		CHECK(mono, "static curve not monotonic");
		CHECK(gr_mono, "gain reduction not monotonic");
		CHECK(!above, "static curve above ceiling");
		CHECK(std::fabs(static_curve(-2.0, -1.0) - (-2.0)) < 1e-12, "curve not unity below knee");
		CHECK(std::fabs(static_curve(0.0, -1.0) - (-1.0)) < 1e-12, "curve not at ceiling above knee");
	}

	/* 3. measured curve with a 1 kHz tone (thr -6, ceil -1): makeup +6 */
	{
		lim->set_sample_rate(48000);
		lim->set_params(make(-6, -1, 50, false));
		std::printf("tone in -> out (thr -6, ceil -1):");
		double prev = -1e9;
		for (double in : {-14.0, -10.0, -8.0, -7.0, -6.0, -5.0, -3.0, 0.0}) {
			double o = tone(*lim, 1000, in, nullptr);
			std::printf("  %.0f->%.2f", in, o);
			CHECK(o >= prev - 1e-3, "measured curve not monotonic at %g", in);
			CHECK(o <= -1.0 + 1e-4, "measured above ceiling at %g", in);
			prev = o;
		}
		std::printf("\n");
		double o = tone(*lim, 1000, -14, nullptr);
		CHECK(std::fabs(o - (-8.0)) < 0.01, "makeup gain wrong: -14 dB in -> %.3f (expected -8)", o);
	}

	/* 4. zero latency: impulses come out on the same sample */
	{
		lim->set_params(make(-6, -1));
		lim->reset();
		std::vector<float> l(4800, 0.0f), r(4800, 0.0f), ol(4800), orr(4800);
		l[1000] = 0.01f;
		l[3000] = 0.99f;
		const float *in[2] = {l.data(), r.data()};
		float *out[2] = {ol.data(), orr.data()};
		lim->process(in, out, 2, 4800);
		size_t first = 0, second = 0;
		for (size_t i = 0; i < ol.size(); i++)
			if (ol[i] != 0.0f) {
				if (!first)
					first = i;
				else if (!second)
					second = i;
			}
		CHECK(first == 1000 && second == 3000, "impulses moved: %zu %zu", first, second);
		CHECK(std::fabs(ol[3000] - (float)db_to_lin(-1)) < 1e-6f, "loud click not at ceiling: %g", ol[3000]);
		std::printf("latency: impulses out at %zu and %zu (in at 1000 and 3000)\n", first, second);
	}

	/* 5. low frequency distortion (original P1: -47 dB at 30-50 Hz) */
	{
		lim->set_params(make(-6, -1, 50, true));
		for (double f : {30.0, 50.0, 100.0, 1000.0}) {
			double thd = 0;
			tone(*lim, f, -0.0, &thd);
			std::printf("distortion: %4.0f Hz, 0 dBFS in (6 dB makeup, ~7 dB limiting): THD+N %.1f dB\n", f,
				    thd);
			CHECK(thd < -90.0, "%g Hz THD+N %.1f dB", f, thd);
		}
	}

	/* 6. release time is what the knob says (original P1: 100 ms -> 171 ms) */
	{
		for (double rel : {50.0, 100.0, 500.0}) {
			lim->set_params(make(0, -1, rel, false));
			lim->reset();
			const int n = 48000 * 4;
			std::vector<float> x(n);
			for (int i = 0; i < n; i++)
				x[i] = (float)((i < 9600 ? 2.0 : 0.001) * std::sin(2 * kPi * 1000 * i / 48000.0));
			double gr0 = 0;
			int t37 = -1;
			for (int i = 0; i < n; i++) {
				const float *in[2] = {&x[i], &x[i]};
				float *out[2] = {&x[i], nullptr};
				lim->process(in, out, 2, 1);
				float a, b, g;
				lim->take_meters(a, b, g);
				double gr = -lin_to_db(g);
				if (i == 9599)
					gr0 = gr;
				if (i >= 9600 && t37 < 0 && gr < gr0 * 0.36788)
					t37 = i - 9600;
			}
			/* hold (20 ms, or release if shorter) comes first */
			double hold = rel < kHoldMs ? rel : kHoldMs;
			double measured = t37 / 48.0 - hold;
			std::printf("release: set %.0f ms -> measured %.1f ms (after %.0f ms hold)\n", rel, measured, hold);
			CHECK(std::fabs(measured - rel) < rel * 0.05 + 1.0, "release %g ms measured %.1f", rel, measured);
		}
	}

	/* 7. auto release: deeper reduction releases slower */
	{
		auto t37 = [&](double over_db) {
			lim->set_params(make(0, -1, 50, true));
			lim->reset();
			const int n = 48000 * 2;
			std::vector<float> x(n);
			const double amp = db_to_lin(-1 + over_db);
			for (int i = 0; i < n; i++)
				x[i] = (float)((i < 9600 ? amp : 0.0001) * std::sin(2 * kPi * 1000 * i / 48000.0));
			double gr0 = 0;
			for (int i = 0; i < n; i++) {
				const float *in[2] = {&x[i], &x[i]};
				float *out[2] = {&x[i], nullptr};
				lim->process(in, out, 2, 1);
				float a, b, g;
				lim->take_meters(a, b, g);
				double gr = -lin_to_db(g);
				if (i == 9599)
					gr0 = gr;
				if (i >= 9600 && gr < gr0 * 0.36788)
					return (i - 9600) / 48.0;
			}
			return 1e9;
		};
		double shallow = t37(3), deep = t37(18);
		std::printf("auto release: 3 dB reduction -> %.0f ms, 18 dB reduction -> %.0f ms\n", shallow, deep);
		CHECK(deep > shallow * 1.5, "auto release does not stretch");
	}

	/* 8. parameter changes are smoothed, never overshoot */
	{
		lim->set_params(make(-6, -1));
		lim->reset();
		for (int k = 0; k < 40; k++) {
			Params p = make(-24.0 * (k % 5) / 4.0, -12.0 * (k % 7) / 6.0, 10 + 990.0 * (k % 3) / 2.0, k % 2);
			lim->set_params(p);
			std::vector<float> l(4800), r(4800);
			for (size_t i = 0; i < l.size(); i++) {
				l[i] = frand() * 2;
				r[i] = frand() * 2;
			}
			/* a falling ceiling is reached gradually but output stays
			 * below the smoothed ceiling, which is above the target */
			float mx = run(*lim, l, r);
			CHECK(mx <= 1.000001f, "overshoot 0 dBFS during change k=%d", k);
		}
		/* zipper check: threshold jump must not step the output */
		lim->set_params(make(0, 0));
		lim->reset();
		std::vector<float> a(4800, 0.1f), b(4800, 0.1f);
		run(*lim, a, b);
		lim->set_params(make(-12, 0));
		std::vector<float> c(9600, 0.1f), d(9600, 0.1f); /* 200 ms = 10 time constants */
		run(*lim, c, d);
		float max_step = 0;
		for (size_t i = 1; i < c.size(); i++)
			max_step = std::fmax(max_step, std::fabs(c[i] - c[i - 1]));
		CHECK(max_step < 0.01f, "threshold jump zippers: step %g", max_step);
		CHECK(std::fabs(c.back() - 0.1f * (float)db_to_lin(12)) < 1e-3f, "smoothing does not settle: %g", c.back());
	}

	/* 9. NaN / Inf / bad arguments */
	{
		std::vector<float> l(48000), r(48000);
		for (size_t i = 0; i < l.size(); i++)
			l[i] = r[i] = frand();
		l[100] = NAN;
		l[2000] = INFINITY;
		r[3000] = -INFINITY;
		run(*lim, l, r);
		for (size_t i = 0; i < l.size(); i++)
			l[i] = r[i] = 0.01f * frand();
		float mx = run(*lim, l, r);
		CHECK(mx > 0.001f, "state poisoned after NaN: %g", mx);

		const float *in[2] = {l.data(), nullptr};
		float *out[2] = {l.data(), nullptr};
		lim->process(in, out, 2, 512);
		lim->process(nullptr, nullptr, 2, 512);
		lim->process(in, out, 2, 0);
		lim->process(in, out, 8, 16);

		Params p = make(NAN, 50, -1, true);
		lim->set_params(p);
		CHECK(lim->params().threshold_db == kThresholdMinDb, "NaN threshold not clamped");
		CHECK(lim->params().ceiling_db == kCeilingMaxDb, "ceiling not clamped");
		CHECK(lim->params().release_ms == kReleaseMinMs, "release not clamped");
		lim->set_sample_rate(0);
		lim->set_sample_rate(1e9);
		lim->set_sample_rate(48000);
	}

	std::printf("%d brickwall cases, %s (%d failures)\n", cases, g_fails ? "FAILED" : "ALL PASSED", g_fails);
	return g_fails ? 1 : 0;
}
