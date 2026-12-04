/* ClearMax DSP unit tests. SPDX-License-Identifier: GPL-2.0-or-later */

#include "../src/clearmax_dsp.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace clearmax;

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

static float frand()
{
	return (float)std::rand() / (float)RAND_MAX * 2.0f - 1.0f;
}

/* run in random sized blocks (1..1024), like a host would */
static float run(Limiter &lim, std::vector<float> &l, std::vector<float> &r, bool in_place)
{
	const size_t n = l.size();
	std::vector<float> ol(n), orr(n);
	size_t pos = 0;
	while (pos < n) {
		size_t b = 1 + (size_t)(std::rand() % 1024);
		if (pos + b > n)
			b = n - pos;
		const float *in[2] = {&l[pos], &r[pos]};
		float *out[2];
		if (in_place) {
			out[0] = &l[pos];
			out[1] = &r[pos];
		} else {
			out[0] = &ol[pos];
			out[1] = &orr[pos];
		}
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

int main()
{
	std::srand(1234);
	auto lim = std::make_unique<Limiter>();
	const size_t N = 48000 * 3;
	std::vector<float> L(N), R(N);

	const double rates[] = {44100, 48000, 96000};
	const double thrs[] = {0, -3, -12, -30};
	const double ceils[] = {0, -0.1, -1, -6, -30};
	const double holds[] = {0, 5, 20, 50};
	const double rels[] = {1, 50, 1000};
	int cases = 0;

	/* 1. brickwall guarantee */
	for (double sr : rates)
		for (double t : thrs)
			for (double c : ceils)
				for (double hd : holds)
					for (double rl : rels)
						for (int a = 0; a < 2; a++) {
							lim->set_sample_rate(sr);
							Params p;
							p.threshold_db = t;
							p.ceiling_db = c;
							p.hold_ms = hd;
							p.release_ms = rl;
							p.auto_release = a != 0;
							lim->set_params(p);
							lim->reset();
							for (size_t i = 0; i < N; i++) {
								float burst = (i / 4800) % 2 ? 1.0f : 0.05f;
								float spike = (std::rand() % 500 == 0) ? 4.0f : 1.0f;
								L[i] = frand() * burst * spike;
								R[i] = std::sin((float)i * 0.05f) * burst;
							}
							float mx = run(*lim, L, R, (cases % 2) == 0);
							float cl = db_to_lin(c);
							CHECK(mx <= cl * 1.000001f,
							      "overshoot sr=%g thr=%g ceil=%g hold=%g rel=%g auto=%d max=%g ceil=%g",
							      sr, t, c, hd, rl, a, mx, cl);
							cases++;
						}

	/* 2. transparent below threshold: exact gain, ZERO latency */
	{
		lim->set_sample_rate(48000);
		Params p;
		p.threshold_db = -6;
		p.ceiling_db = 0;
		lim->set_params(p);
		lim->reset();
		const int D = lim->latency();
		std::vector<float> ref(N);
		for (size_t i = 0; i < N; i++)
			ref[i] = L[i] = R[i] = 0.4f * std::sin((float)i * 0.01f);
		run(*lim, L, R, false);
		float g = db_to_lin(6.0), err = 0;
		for (size_t i = (size_t)D; i < N; i++)
			err = std::fmax(err, std::fabs(L[i] - ref[i - D] * g));
		CHECK(D == 0, "latency %d != 0", D);
		CHECK(err < 1e-5f, "not transparent: err=%g", err);
		std::printf("transparency: latency %d samples, max err %g\n", D, err);
	}

	/* 3. loud sine is maximized to the ceiling */
	{
		Params p;
		p.threshold_db = -12;
		p.ceiling_db = -1;
		p.release_ms = 200;
		lim->set_params(p);
		lim->reset();
		for (size_t i = 0; i < N; i++)
			L[i] = R[i] = 0.9f * std::sin(2.0f * 3.14159265f * 100.0f * (float)i / 48000.0f);
		float mx = run(*lim, L, R, true);
		std::printf("loud sine: peak %.3f dB (ceiling -1)\n", lin_to_db(mx));
		CHECK(lin_to_db(mx) > -1.5, "sine not maximized: %g dB", lin_to_db(mx));
	}

	/* 4. NaN / Inf input does not poison the state; null channel */
	{
		for (size_t i = 0; i < N; i++)
			L[i] = frand();
		L[100] = NAN;
		L[2000] = INFINITY;
		L[3000] = -INFINITY;
		run(*lim, L, R, false);
		for (size_t i = 0; i < N; i++)
			L[i] = R[i] = 0.1f * frand();
		float mx = run(*lim, L, R, false);
		CHECK(mx > 0.05f, "state poisoned after NaN: %g", mx);

		const float *in[2] = {L.data(), nullptr};
		float *out[2] = {L.data(), nullptr};
		lim->process(in, out, 2, 512);
		lim->process(nullptr, nullptr, 2, 512);
		lim->process(in, out, 2, 0);
		lim->process(in, out, 8, 16); /* more channels than supported */
	}

	/* 5. parameter changes mid-stream */
	{
		for (int k = 0; k < 40; k++) {
			Params p;
			p.hold_ms = holds[k % 4];
			p.release_ms = rels[k % 3];
			p.ceiling_db = ceils[k % 5];
			p.threshold_db = thrs[k % 4];
			p.auto_release = k % 2;
			lim->set_params(p);
			std::vector<float> l(48000), r(48000);
			for (size_t i = 0; i < l.size(); i++) {
				l[i] = frand();
				r[i] = frand();
			}
			float mx = run(*lim, l, r, false);
			CHECK(mx <= db_to_lin(p.ceiling_db) * 1.000001f, "overshoot after param change k=%d", k);
		}
	}

	/* 6. out-of-range / NaN parameters are clamped */
	{
		Params p;
		p.threshold_db = NAN;
		p.ceiling_db = 50;
		p.release_ms = -1;
		p.hold_ms = 1e9;
		lim->set_params(p);
		CHECK(lim->params().ceiling_db == 0.0, "ceiling not clamped");
		CHECK(lim->params().threshold_db == kThresholdMinDb, "NaN threshold not clamped");
		CHECK(lim->params().hold_ms == kHoldMaxMs, "hold not clamped");
		lim->set_sample_rate(0);
		lim->set_sample_rate(1e9);
		for (size_t i = 0; i < 4096; i++)
			L[i] = R[i] = frand() * 10;
		std::vector<float> l(L.begin(), L.begin() + 4096), r(R.begin(), R.begin() + 4096);
		CHECK(run(*lim, l, r, true) <= 1.000001f, "overshoot at extreme sample rate");
	}


	/* 7. zero latency: an impulse comes out on the very same sample,
	 *    also while the limiter is reducing gain */
	{
		lim->set_sample_rate(48000);
		Params p;
		p.threshold_db = -6;
		p.ceiling_db = -1;
		lim->set_params(p);
		lim->reset();
		std::vector<float> l(4800, 0.0f), r(4800, 0.0f);
		l[1000] = 0.01f;  /* quiet click */
		l[3000] = 0.99f;  /* loud click, gets limited */
		const float *in[2] = {l.data(), r.data()};
		std::vector<float> ol(l.size()), orr(l.size());
		float *out[2] = {ol.data(), orr.data()};
		lim->process(in, out, 2, (int)l.size());
		size_t first = 0, second = 0;
		for (size_t i = 0; i < ol.size(); i++)
			if (ol[i] != 0.0f) {
				if (!first)
					first = i;
				else if (!second)
					second = i;
			}
		CHECK(first == 1000 && second == 3000, "impulses moved: %zu %zu (expected 1000 3000)", first, second);
		CHECK(std::fabs(ol[3000] - db_to_lin(-1)) < 1e-6f, "loud click not at ceiling: %g", ol[3000]);
		std::printf("latency: impulses out at %zu and %zu (in at 1000 and 3000)\n", first, second);
	}

	/* 8. distortion of a steady sine pushed 6 dB into the limiter */
	{
		const double freqs[] = {30, 50, 100, 1000};
		for (double f : freqs) {
			lim->set_sample_rate(48000);
			Params p;
			p.threshold_db = -6;
			p.ceiling_db = -1;
			p.release_ms = 50;
			lim->set_params(p);
			lim->reset();
			const int n = 48000 * 3;
			std::vector<float> x(n);
			for (int i = 0; i < n; i++)
				x[i] = 0.9f * (float)std::sin(2 * 3.141592653589793 * f * i / 48000.0);
			const float *in[2] = {x.data(), x.data()};
			float *out[2] = {x.data(), nullptr};
			lim->process(in, out, 2, n);
			double ss = 0, sc = 0, cc = 0, xs = 0, xc = 0;
			for (int i = 48000; i < n; i++) {
				double sv = std::sin(2 * 3.141592653589793 * f * i / 48000.0);
				double cv = std::cos(2 * 3.141592653589793 * f * i / 48000.0);
				ss += sv * sv;
				cc += cv * cv;
				sc += sv * cv;
				xs += x[i] * sv;
				xc += x[i] * cv;
			}
			double det = ss * cc - sc * sc, A = (xs * cc - xc * sc) / det, B = (xc * ss - xs * sc) / det;
			double e = 0, t = 0;
			for (int i = 48000; i < n; i++) {
				double fit = A * std::sin(2 * 3.141592653589793 * f * i / 48000.0) +
					     B * std::cos(2 * 3.141592653589793 * f * i / 48000.0);
				e += (x[i] - fit) * (x[i] - fit);
				t += fit * fit;
			}
			double thd = 10 * std::log10(e / t);
			std::printf("distortion: %4.0f Hz sine, 6 dB of limiting: THD+N %.1f dB\n", f, thd);
			CHECK(thd < -90.0, "%g Hz THD+N %.1f dB", f, thd);
		}
	}

	std::printf("%d brickwall cases, %s (%d failures)\n", cases, g_fails ? "FAILED" : "ALL PASSED", g_fails);
	return g_fails ? 1 : 0;
}
