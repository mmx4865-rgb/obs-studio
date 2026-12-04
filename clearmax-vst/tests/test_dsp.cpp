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
	const double looks[] = {0, 0.1, 2, 5, 10};
	const double rels[] = {1, 50, 1000};
	int cases = 0;

	/* 1. brickwall guarantee */
	for (double sr : rates)
		for (double t : thrs)
			for (double c : ceils)
				for (double la : looks)
					for (double rl : rels)
						for (int a = 0; a < 2; a++) {
							lim->set_sample_rate(sr);
							Params p;
							p.threshold_db = t;
							p.ceiling_db = c;
							p.lookahead_ms = la;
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
							      "overshoot sr=%g thr=%g ceil=%g look=%g rel=%g auto=%d max=%g ceil=%g",
							      sr, t, c, la, rl, a, mx, cl);
							cases++;
						}

	/* 2. transparent below threshold: exact gain + exact latency */
	{
		lim->set_sample_rate(48000);
		Params p;
		p.threshold_db = -6;
		p.ceiling_db = 0;
		p.lookahead_ms = 2;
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
		CHECK(D == 96, "latency %d != 96", D);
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
			p.lookahead_ms = looks[k % 5];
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
		p.lookahead_ms = 1e9;
		lim->set_params(p);
		CHECK(lim->params().ceiling_db == 0.0, "ceiling not clamped");
		CHECK(lim->params().threshold_db == kThresholdMinDb, "NaN threshold not clamped");
		CHECK(lim->params().lookahead_ms == kLookaheadMaxMs, "lookahead not clamped");
		lim->set_sample_rate(0);
		lim->set_sample_rate(1e9);
		for (size_t i = 0; i < 4096; i++)
			L[i] = R[i] = frand() * 10;
		std::vector<float> l(L.begin(), L.begin() + 4096), r(R.begin(), R.begin() + 4096);
		CHECK(run(*lim, l, r, true) <= 1.000001f, "overshoot at extreme sample rate");
	}

	std::printf("%d brickwall cases, %s (%d failures)\n", cases, g_fails ? "FAILED" : "ALL PASSED", g_fails);
	return g_fails ? 1 : 0;
}
