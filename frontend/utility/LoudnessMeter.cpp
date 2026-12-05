/******************************************************************************
    StudioPulse: loudness meter (ITU-R BS.1770-4 / EBU R128 / EBU Tech 3341-3342).

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "LoudnessMeter.hpp"

#include <algorithm>

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kAbsGateLufs = -70.0;

double LufsToEnergy(double lufs)
{
	return std::pow(10.0, (lufs + 0.691) / 10.0);
}

double BesselI0(double x)
{
	double sum = 1.0, term = 1.0;
	for (int k = 1; k < 50; k++) {
		term *= (x / (2.0 * k)) * (x / (2.0 * k));
		sum += term;
		if (term < sum * 1e-17)
			break;
	}
	return sum;
}
} // namespace

void LoudnessMeter::Configure(uint32_t sampleRate, const std::vector<double> &weights)
{
	std::lock_guard<std::mutex> lock(mutex);
	rate = sampleRate ? sampleRate : 48000;
	subLen = std::max<size_t>(1, (size_t)std::lround(rate / 10.0));
	subPos = 0;
	subCount = 0;
	std::fill(std::begin(ring), std::end(ring), 0.0);

	/* K-weighting: BS.1770 stage 1 (high shelf) and stage 2 (RLB high-pass), derived for any
	 * rate the way libebur128 does (at 48 kHz these are the coefficients of the standard) */
	Biquad shelf, hp;
	{
		const double f0 = 1681.974450955533, G = 3.999843853973347, Q = 0.7071752369554196;
		const double K = std::tan(kPi * f0 / rate);
		const double Vh = std::pow(10.0, G / 20.0);
		const double Vb = std::pow(Vh, 0.4996667741545416);
		const double a0 = 1.0 + K / Q + K * K;
		shelf.b0 = (Vh + Vb * K / Q + K * K) / a0;
		shelf.b1 = 2.0 * (K * K - Vh) / a0;
		shelf.b2 = (Vh - Vb * K / Q + K * K) / a0;
		shelf.a1 = 2.0 * (K * K - 1.0) / a0;
		shelf.a2 = (1.0 - K / Q + K * K) / a0;
	}
	{
		const double f0 = 38.13547087602444, Q = 0.5003270373238773;
		const double K = std::tan(kPi * f0 / rate);
		const double a0 = 1.0 + K / Q + K * K;
		hp.b0 = 1.0;
		hp.b1 = -2.0;
		hp.b2 = 1.0;
		hp.a1 = 2.0 * (K * K - 1.0) / a0;
		hp.a2 = (1.0 - K / Q + K * K) / a0;
	}

	/* true peak: oversample to >= 192 kHz (4x at 48 kHz, as BS.1770-4 annex 2 suggests) with a
	 * Kaiser-windowed sinc, cut off a little below the original Nyquist */
	factor = rate >= 192000 ? 1 : rate >= 96000 ? 2 : 4;
	taps = factor > 1 ? 48 : 1;
	coeffs.assign((size_t)factor * taps, 0.0f);
	if (factor > 1) {
		const int len = factor * taps;
		const double center = (len - 1) / 2.0;
		const double beta = 8.0;
		const double cutoff = 0.95 / factor; /* of the oversampled rate's Nyquist */
		std::vector<double> h(len);
		for (int n = 0; n < len; n++) {
			const double t = n - center;
			const double x = kPi * cutoff * t;
			const double sinc = std::fabs(t) < 1e-12 ? 1.0 : std::sin(x) / x;
			const double r = t / center;
			const double win = BesselI0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / BesselI0(beta);
			h[n] = sinc * win;
		}
		/* polyphase, each phase normalised to unity gain at DC */
		for (int p = 0; p < factor; p++) {
			double sum = 0.0;
			for (int k = 0; k < taps; k++)
				sum += h[p + k * factor];
			for (int k = 0; k < taps; k++)
				coeffs[(size_t)p * taps + k] = (float)(h[p + k * factor] / sum);
		}
	} else {
		coeffs[0] = 1.0f;
	}

	chans.assign(weights.size(), Channel());
	for (size_t c = 0; c < weights.size(); c++) {
		Channel &ch = chans[c];
		ch.weight = weights[c];
		ch.shelf = shelf;
		ch.highpass = hp;
		ch.hist.assign((size_t)taps * 2, 0.0f);
	}

	subSinceReset = 0;
	newBlocks.clear();
	newShorts.clear();
	momentary = shortTerm = momentaryMax = shortTermMax = -HUGE_VAL;
	peak = peakMax = 0.0;
	resetUi = true;
}

void LoudnessMeter::Reset()
{
	std::lock_guard<std::mutex> lock(mutex);
	subSinceReset = 0;
	newBlocks.clear();
	newShorts.clear();
	momentaryMax = shortTermMax = -HUGE_VAL;
	peak = peakMax = 0.0;
	resetUi = true;
}

float LoudnessMeter::Oversampled(Channel &ch, float x)
{
	if (factor == 1)
		return std::fabs(x);
	ch.histPos = ch.histPos + 1 == taps ? 0 : ch.histPos + 1;
	ch.hist[ch.histPos] = x;
	ch.hist[ch.histPos + taps] = x;
	/* newest first: hist[histPos + taps - k] for k = 0 .. taps-1 */
	const float *newest = ch.hist.data() + ch.histPos + taps;
	float m = 0.0f;
	for (int p = 0; p < factor; p++) {
		const float *c = coeffs.data() + (size_t)p * taps;
		float y = 0.0f;
		for (int k = 0; k < taps; k++)
			y += c[k] * newest[-k];
		m = std::max(m, std::fabs(y));
	}
	return m;
}

void LoudnessMeter::Process(const float *const *planes, size_t frames)
{
	std::lock_guard<std::mutex> lock(mutex);
	if (!rate || chans.empty())
		return;

	const size_t nch = chans.size();
	size_t done = 0;
	float pk = 0.0f;
	while (done < frames) {
		const size_t n = std::min(frames - done, subLen - subPos);
		for (size_t c = 0; c < nch; c++) {
			Channel &ch = chans[c];
			const float *in = planes[c] + done;
			double sum = 0.0;
			for (size_t i = 0; i < n; i++) {
				float x = in[i];
				if (!std::isfinite(x))
					x = 0.0f;
				pk = std::max(pk, Oversampled(ch, x));
				if (ch.weight > 0.0) {
					const double y = ch.highpass.Run(ch.shelf.Run(x));
					sum += y * y;
				}
			}
			ch.sum += sum;
		}
		done += n;
		subPos += n;
		if (subPos == subLen) {
			SubBlockDone();
			subPos = 0;
		}
	}
	peak = std::max(peak, (double)pk);
	peakMax = std::max(peakMax, (double)pk);
}

void LoudnessMeter::SubBlockDone()
{
	double e = 0.0;
	for (Channel &ch : chans) {
		e += ch.weight * ch.sum / (double)subLen;
		ch.sum = 0.0;
		ch.shelf.Flush();
		ch.highpass.Flush();
	}
	ring[subCount % 30] = e;
	subCount++;
	subSinceReset++;

	/* gating blocks: 400 ms, overlapping by 75 % (one every 100 ms) */
	if (subCount >= 4) {
		double m = 0.0;
		for (size_t i = 1; i <= 4; i++)
			m += ring[(subCount - i) % 30];
		m /= 4.0;
		momentary = EnergyToLufs(m);
		if (subSinceReset >= 4) {
			newBlocks.push_back(m);
			momentaryMax = std::max(momentaryMax, momentary);
		}
	}
	if (subCount >= 30) {
		double s = 0.0;
		for (size_t i = 0; i < 30; i++)
			s += ring[i];
		s /= 30.0;
		shortTerm = EnergyToLufs(s);
		if (subSinceReset >= 30) {
			newShorts.push_back(s);
			shortTermMax = std::max(shortTermMax, shortTerm);
		}
	} else {
		shortTerm = -HUGE_VAL;
	}
}

double LoudnessMeter::GatedIntegrated(const std::vector<double> &e)
{
	const double absGate = LufsToEnergy(kAbsGateLufs);
	double sum = 0.0;
	size_t n = 0;
	for (double v : e)
		if (v > absGate) {
			sum += v;
			n++;
		}
	if (!n)
		return -HUGE_VAL;
	const double relGate = sum / n * 0.1; /* -10 LU */
	sum = 0.0;
	n = 0;
	for (double v : e)
		if (v > absGate && v > relGate) {
			sum += v;
			n++;
		}
	return n ? EnergyToLufs(sum / n) : -HUGE_VAL;
}

double LoudnessMeter::GatedRange(const std::vector<double> &e)
{
	const double absGate = LufsToEnergy(kAbsGateLufs);
	double sum = 0.0;
	size_t n = 0;
	for (double v : e)
		if (v > absGate) {
			sum += v;
			n++;
		}
	if (!n)
		return 0.0;
	const double relGate = sum / n * 0.01; /* -20 LU */
	std::vector<double> l;
	l.reserve(n);
	for (double v : e)
		if (v > absGate && v > relGate)
			l.push_back(EnergyToLufs(v));
	if (l.size() < 2)
		return 0.0;
	std::sort(l.begin(), l.end());
	auto pct = [&](double p) {
		const double idx = p * (double)(l.size() - 1);
		const size_t lo = (size_t)idx;
		const size_t hi = std::min(lo + 1, l.size() - 1);
		return l[lo] + (l[hi] - l[lo]) * (idx - (double)lo);
	};
	return pct(0.95) - pct(0.10);
}

LoudnessMeter::Values LoudnessMeter::Read()
{
	Values v;
	size_t nb = 0, ns = 0;
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (resetUi) {
			blocks.clear();
			shorts.clear();
			integrated = -HUGE_VAL;
			range = 0.0;
			shortsAtRange = 0;
			resetUi = false;
		}
		nb = newBlocks.size();
		ns = newShorts.size();
		blocks.insert(blocks.end(), newBlocks.begin(), newBlocks.end());
		shorts.insert(shorts.end(), newShorts.begin(), newShorts.end());
		newBlocks.clear();
		newShorts.clear();
		v.momentary = momentary;
		v.shortTerm = shortTerm;
		v.momentaryMax = momentaryMax;
		v.shortTermMax = shortTermMax;
		v.truePeak = LinToDb(peak);
		v.truePeakMax = LinToDb(peakMax);
		peak = 0.0;
		v.seconds = subSinceReset / 10.0;
	}

	if (nb)
		integrated = GatedIntegrated(blocks);
	/* the range sorts every short-term value: once a second is plenty */
	if (ns && shorts.size() >= shortsAtRange + 10) {
		range = GatedRange(shorts);
		shortsAtRange = shorts.size();
	}
	v.integrated = integrated;
	v.range = range;
	return v;
}
