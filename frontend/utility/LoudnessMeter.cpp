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
	firGain = 0.0f;
	for (int p = 0; p < factor; p++) {
		float g = 0.0f;
		for (int k = 0; k < taps; k++)
			g += std::fabs(coeffs[(size_t)p * taps + k]);
		firGain = std::max(firGain, g);
	}
	firGain *= 1.001f; /* float rounding margin */
	coeffs4.clear();
	if (factor == 4) {
		coeffs4.resize((size_t)taps * 4);
		for (int k = 0; k < taps; k++)
			for (int p = 0; p < 4; p++)
				coeffs4[(size_t)k * 4 + p] = coeffs[(size_t)p * taps + k];
	}
	lastBound = 0.0f;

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
	/* 100 ms blocks, read every 100 ms: plenty of room even if the UI stalls for seconds */
	newBlocks.reserve(256);
	newShorts.reserve(256);
	readBlocks.reserve(256);
	readShorts.reserve(256);
	momentary = shortTerm = momentaryMax = shortTermMax = -HUGE_VAL;
	peak = peakMax = 0.0;
	resetUi = true;
}

void LoudnessMeter::Reset()
{
	std::lock_guard<std::mutex> lock(mutex);
	subSinceReset = 0;
	/* the sub-block in progress holds audio from before the reset: start it again */
	subPos = 0;
	for (Channel &ch : chans)
		ch.sum = 0.0;
	newBlocks.clear();
	newShorts.clear();
	momentaryMax = shortTermMax = -HUGE_VAL;
	peak = peakMax = 0.0;
	resetUi = true;
}

void LoudnessMeter::Resume()
{
	std::lock_guard<std::mutex> lock(mutex);
	subPos = 0;
	subCount = 0;
	subSinceReset = 0; /* the next gating blocks are built only from new audio */
	std::fill(std::begin(ring), std::end(ring), 0.0);
	for (Channel &ch : chans) {
		ch.sum = 0.0;
		ch.shelf.z1 = ch.shelf.z2 = 0.0;
		ch.highpass.z1 = ch.highpass.z2 = 0.0;
		std::fill(ch.hist.begin(), ch.hist.end(), 0.0f);
		ch.histPos = 0;
		ch.quietRun = 0;
	}
	momentary = shortTerm = -HUGE_VAL;
}

/* `bound`: the true peak found so far (it only matters whether the result beats it). While the
 * last `taps` inputs were all at most bound / firGain, no interpolated value can exceed bound,
 * so the filter is skipped - the measured peak is exactly the same, at a fraction of the cost
 * (most audio sits well below its own peaks). */
float LoudnessMeter::Oversampled(Channel &ch, float x, float bound)
{
	if (factor == 1)
		return std::fabs(x);
	ch.histPos = ch.histPos + 1 == taps ? 0 : ch.histPos + 1;
	ch.hist[ch.histPos] = x;
	ch.hist[ch.histPos + taps] = x;
	if (std::fabs(x) * firGain > bound)
		ch.quietRun = 0;
	else if (ch.quietRun >= taps || ++ch.quietRun >= taps) /* stops counting: no overflow */
		return 0.0f;
	/* newest first: hist[histPos + taps - k] for k = 0 .. taps-1 */
	const float *newest = ch.hist.data() + ch.histPos + taps;
	if (factor == 4) {
		/* the 4 phases side by side: independent lanes, so the compiler vectorizes this
		 * without reordering any sum (results identical to the loop below) */
		float y[4] = {0.0f, 0.0f, 0.0f, 0.0f};
		const float *c = coeffs4.data();
		for (int k = 0; k < taps; k++, c += 4) {
			const float h = newest[-k];
			for (int p = 0; p < 4; p++)
				y[p] += c[p] * h;
		}
		return std::max(std::max(std::fabs(y[0]), std::fabs(y[1])), std::max(std::fabs(y[2]), std::fabs(y[3])));
	}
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
	/* the bound only grows within a block; after Read() reset the peak it starts lower, and
	 * what counted as quiet before must be checked again */
	const float bound0 = (float)peak;
	if (bound0 < lastBound)
		for (Channel &ch : chans)
			ch.quietRun = 0;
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
				pk = std::max(pk, Oversampled(ch, x, std::max(pk, bound0)));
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
	lastBound = (float)peak;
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

/* Histograms of gating-block / short-term loudness (0.01 LU bins from the absolute gate up):
 * integrated and range cost the same after a minute or a day of audio. Each bin also sums the
 * energies, so the integrated mean stays energy-exact; only the relative gate is placed to the
 * 0.01 LU bin. */
void LoudnessMeter::Histogram::Clear()
{
	count.assign(kBins, 0);
	energy.assign(kBins, 0.0);
	total = 0.0;
	n = 0;
}

void LoudnessMeter::Histogram::Add(double e)
{
	const double l = EnergyToLufs(e);
	if (!(l > kAbsGateLufs)) /* below the absolute gate (or silence): never counted */
		return;
	const int b = std::min(kBins - 1, (int)((l - kAbsGateLufs) / kBinLu));
	if (count.empty())
		Clear();
	count[b]++;
	energy[b] += e;
	total += e;
	n++;
}

double LoudnessMeter::Histogram::Integrated() const
{
	if (!n)
		return -HUGE_VAL;
	const double gate = EnergyToLufs(total / n * 0.1); /* relative gate: -10 LU */
	double sum = 0.0;
	uint64_t cnt = 0;
	for (int b = 0; b < kBins; b++) {
		if (!count[b] || kAbsGateLufs + (b + 0.5) * kBinLu <= gate)
			continue;
		sum += energy[b];
		cnt += count[b];
	}
	return cnt ? EnergyToLufs(sum / cnt) : -HUGE_VAL;
}

double LoudnessMeter::Histogram::Range() const
{
	if (!n)
		return 0.0;
	const double gate = EnergyToLufs(total / n * 0.01); /* relative gate: -20 LU */
	int first = 0;
	while (first < kBins && kAbsGateLufs + (first + 0.5) * kBinLu <= gate)
		first++;
	uint64_t cnt = 0;
	for (int b = first; b < kBins; b++)
		cnt += count[b];
	if (cnt < 2)
		return 0.0;
	/* the value at a fractional rank of the sorted list, as in GatedRange() */
	auto at = [&](double rank) {
		uint64_t seen = 0;
		for (int b = first; b < kBins; b++) {
			seen += count[b];
			if ((double)seen > rank)
				return kAbsGateLufs + (b + 0.5) * kBinLu;
		}
		return kAbsGateLufs + (kBins - 0.5) * kBinLu;
	};
	auto pct = [&](double p) {
		const double idx = p * (double)(cnt - 1);
		const double lo = std::floor(idx);
		const double a = at(lo), b = at(std::min(lo + 1.0, (double)(cnt - 1)));
		return a + (b - a) * (idx - lo);
	};
	return pct(0.95) - pct(0.10);
}

LoudnessMeter::Values LoudnessMeter::Read()
{
	Values v;
	std::vector<double> &nb = readBlocks, &ns = readShorts;
	nb.clear();
	ns.clear();
	bool reset = false;
	{
		/* only swaps under the lock: the audio thread never waits for the bookkeeping */
		std::lock_guard<std::mutex> lock(mutex);
		reset = resetUi;
		resetUi = false;
		nb.swap(newBlocks);
		ns.swap(newShorts);
		v.momentary = momentary;
		v.shortTerm = shortTerm;
		v.momentaryMax = momentaryMax;
		v.shortTermMax = shortTermMax;
		v.truePeak = LinToDb(peak);
		v.truePeakMax = LinToDb(peakMax);
		peak = 0.0;
		v.seconds = subSinceReset / 10.0;
	}
	if (reset) {
		blockHist.Clear();
		shortHist.Clear();
		integrated = -HUGE_VAL;
		range = 0.0;
		shortsSinceRange = 0;
	}

	for (double e : nb)
		blockHist.Add(e);
	for (double e : ns)
		shortHist.Add(e);
	if (!nb.empty())
		integrated = blockHist.Integrated();
	/* the range once a second is plenty */
	shortsSinceRange += ns.size();
	if (shortsSinceRange >= 10) {
		range = shortHist.Range();
		shortsSinceRange = 0;
	}
	v.integrated = integrated;
	v.range = range;
	return v;
}
