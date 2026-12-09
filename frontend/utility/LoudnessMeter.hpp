/******************************************************************************
    StudioPulse: loudness meter (ITU-R BS.1770-4 / EBU R128 / EBU Tech 3341-3342).

    Momentary (400 ms), short-term (3 s), integrated (gated, since the last reset),
    loudness range (EBU Tech 3342) and true peak (oversampled to >= 192 kHz).
    No OBS or Qt dependency: Process() is fed planar float audio (audio thread),
    Read() / Reset() are called from one other thread (the UI).

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

class LoudnessMeter {
public:
	/* `weights`: BS.1770 weight per channel (1.0 front, 1.41 surround, 0 = LFE, not measured
	 * for loudness; every channel counts for true peak). Clears everything. Any thread. */
	void Configure(uint32_t rate, const std::vector<double> &weights);
	/* integrated, range and maxima start again (the filters keep running). UI thread. */
	void Reset();
	/* the measurement continues after a gap (the callback was off): the filters, the 3 s window
	 * and the sub-block in progress start empty, the integrated / range history is kept. Any
	 * thread, while no audio is being processed. */
	void Resume();

	/* audio thread: `planes[c]` holds `frames` samples of channel c */
	void Process(const float *const *planes, size_t frames);

	struct Values {
		double momentary = -HUGE_VAL;  /* LUFS (-inf: silence or under 400 ms of audio) */
		double shortTerm = -HUGE_VAL;  /* LUFS */
		double integrated = -HUGE_VAL; /* LUFS since the reset (-inf: nothing above the gate) */
		double range = 0.0;            /* LU */
		double momentaryMax = -HUGE_VAL;
		double shortTermMax = -HUGE_VAL;
		double truePeak = -HUGE_VAL;    /* dBTP of the audio since the previous Read() */
		double truePeakMax = -HUGE_VAL; /* dBTP since the reset */
		double seconds = 0.0;           /* audio measured since the reset */
	};
	/* UI thread */
	Values Read();

	static double EnergyToLufs(double e) { return e > 0.0 ? -0.691 + 10.0 * std::log10(e) : -HUGE_VAL; }
	static double LinToDb(double v) { return v > 0.0 ? 20.0 * std::log10(v) : -HUGE_VAL; }

	/* the gating of BS.1770-4 / Tech 3342 on a list of block energies (for tests too) */
	static double GatedIntegrated(const std::vector<double> &blockEnergies);
	static double GatedRange(const std::vector<double> &shortTermEnergies);

private:
	struct Biquad {
		double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
		double z1 = 0, z2 = 0;
		inline double Run(double x)
		{
			const double y = b0 * x + z1;
			z1 = b1 * x - a1 * y + z2;
			z2 = b2 * x - a2 * y;
			return y;
		}
		void Flush()
		{
			if (std::fabs(z1) < 1e-25 && std::fabs(z2) < 1e-25)
				z1 = z2 = 0.0;
		}
	};
	struct Channel {
		double weight = 1.0;
		Biquad shelf, highpass;
		double sum = 0.0; /* sum of squares in the current 100 ms sub-block */
		std::vector<float> hist; /* true peak interpolator: 2 * taps, newest written twice */
		int histPos = 0;
		/* samples in a row too small to beat the current true peak (see Oversampled) */
		int quietRun = 0;
	};

	void SubBlockDone(); /* audio thread, under the lock */
	float Oversampled(Channel &ch, float x, float bound);

	std::mutex mutex;

	/* audio thread state */
	uint32_t rate = 0;
	size_t subLen = 4800; /* samples per 100 ms */
	size_t subPos = 0;
	std::vector<Channel> chans;
	double ring[30] = {}; /* weighted energy of the last 30 sub-blocks (3 s) */
	size_t subCount = 0;  /* sub-blocks since Configure */

	int factor = 4; /* oversampling, 1 = sample peak */
	int taps = 0;   /* per phase */
	std::vector<float> coeffs; /* phase-major: coeffs[p * taps + k] */
	std::vector<float> coeffs4; /* factor 4, tap-major: coeffs4[k * 4 + p] (4 phases at once, SIMD) */
	float firGain = 1.0f;      /* max over phases of sum |coeff|: |output| <= firGain * max |input| */
	float lastBound = 0.0f;    /* audio thread: the true peak bound of the previous block */

	/* shared (under the lock) */
	size_t subSinceReset = 0;
	std::vector<double> newBlocks, newShorts; /* gating blocks / short-term energies, not read yet */
	/* UI thread: what Read() took last time, emptied and swapped back in so the audio thread
	 * always appends into reserved capacity (no allocation there) */
	std::vector<double> readBlocks, readShorts;
	double momentary = -HUGE_VAL, shortTerm = -HUGE_VAL;
	double momentaryMax = -HUGE_VAL, shortTermMax = -HUGE_VAL;
	double peak = 0.0, peakMax = 0.0; /* linear */
	bool resetUi = false; /* Read() drops its gating history */

	/* UI thread */
	static constexpr double kAbsGateLufs = -70.0;
	static constexpr double kBinLu = 0.01;
	/* -70 .. +70 LUFS: audio can run far over full scale in float before an encoder clips it,
	 * and a reading above the top bin would fall under its own relative gate (-inf) */
	static constexpr int kBins = 14000;
	struct Histogram {
		std::vector<uint32_t> count;
		std::vector<double> energy;
		double total = 0.0; /* every value above the absolute gate */
		uint64_t n = 0;
		void Clear();
		void Add(double energy);
		double Integrated() const; /* BS.1770-4 relative gate */
		double Range() const;      /* EBU Tech 3342 */
	};
	Histogram blockHist, shortHist;
	double integrated = -HUGE_VAL, range = 0.0;
	size_t shortsSinceRange = 0;
};
