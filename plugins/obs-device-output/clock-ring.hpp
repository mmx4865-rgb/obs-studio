/******************************************************************************
    Lock-free stereo ring + clock-following reader (same algorithm as VoxDSP).
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <vector>

/* One writer (the source's audio thread), one reader (the device thread). */
class ClockRing {
public:
	static constexpr size_t FRAMES = 1 << 14;

	void write(const float *const *planes, size_t channels, size_t frames, uint32_t rate)
	{
		const uint64_t wp = write_pos.load(std::memory_order_relaxed);
		for (size_t i = 0; i < frames; i++) {
			const size_t at = (size_t)((wp + i) & (FRAMES - 1)) * 2;
			const float l = planes[0] ? planes[0][i] : 0.0f;
			const float r = channels > 1 && planes[1] ? planes[1][i] : l;
			data[at] = l;
			data[at + 1] = r;
		}
		src_rate.store(rate, std::memory_order_relaxed);
		write_pos.store(wp + frames, std::memory_order_release);
		alive.store(now_ms(), std::memory_order_relaxed);
	}

	static uint64_t now_ms()
	{
		using namespace std::chrono;
		return (uint64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
	}

	std::atomic<uint64_t> write_pos{0};
	std::atomic<uint32_t> src_rate{0};
	std::atomic<uint64_t> alive{0};
	float data[FRAMES * 2] = {};
};

/* Reads the ring at the device rate, following the writer's clock: the fill level is held near a
 * small target by nudging the conversion ratio (+-0.5 %). Windowed-sinc interpolation (32 taps):
 * the ratio is never exactly 1, so every sample is interpolated, and a cubic would dull the top
 * octave (about -1.3 dB at 16 kHz, -2.3 dB at 20 kHz). */
class ClockReader {
public:
	double margin = 64.0;
	double fill = 0.0;
	uint64_t underruns = 0;

	void reset()
	{
		const double m = margin;
		*this = ClockReader();
		margin = m;
	}

	/* Fill `out` (stereo interleaved, n frames at dst_rate). False = no live writer (silence). */
	bool read(const ClockRing &ring, float *out, size_t n, uint32_t dst_rate)
	{
		const uint32_t rate = ring.src_rate.load(std::memory_order_relaxed);
		const uint64_t wp = ring.write_pos.load(std::memory_order_acquire);
		const uint64_t alive = ring.alive.load(std::memory_order_relaxed); /* before now(): no wrap */
		const uint64_t now = ClockRing::now_ms();
		if (!rate || !wp || (now > alive && now - alive > 300)) {
			std::memset(out, 0, n * 2 * sizeof(float));
			synced = false;
			last_wp = 0;
			return false;
		}
		const double base = (double)rate / (double)dst_rate;
		double delta = last_wp ? (double)(wp - last_wp) : (double)std::min<uint64_t>(wp, 1024);
		delta = std::min(delta, 4096.0);
		last_wp = wp;
		burst = delta > burst ? delta : burst * 0.9995 + delta * 0.0005;
		const double need = (double)n * base;
		const double target = std::clamp(burst + need + margin, 16.0, (double)ClockRing::FRAMES / 2);

		if (synced && wp < last_seen_wp) /* writer restarted its ring */
			synced = false;
		last_seen_wp = wp;
		if (!synced) {
			if ((double)wp < target + 1.0) {
				std::memset(out, 0, n * 2 * sizeof(float));
				return true;
			}
			pos = wp - (uint64_t)target;
			frac = integ = 0.0;
			synced = true;
		}
		double avail = (double)wp - ((double)pos + frac);
		if (avail > ClockRing::FRAMES * 0.75 || avail > target * 2.0 + 256.0) {
			pos = wp - (uint64_t)target;
			frac = integ = 0.0;
			avail = target;
		}
		fill = avail;
		if (avail < need + (double)(TAPS / 2 + 1)) {
			std::memset(out, 0, n * 2 * sizeof(float));
			underruns++;
			burst = std::max(burst, need * 2.0); /* keep more in reserve after a stall */
			return true;
		}
		const double err = (avail - target) / target;
		integ = std::clamp(integ + err * 0.0005, -0.004, 0.004);
		const double step = base * (1.0 + std::clamp(err * 0.002 + integ, -0.005, 0.005));
		if (base != table_base)
			build_table(base);
		for (size_t i = 0; i < n; i++) {
			/* two neighbouring phases, blended */
			const double ph = frac * PHASES;
			const size_t p0 = std::min((size_t)ph, PHASES - 1);
			const float w = (float)(ph - (double)p0);
			const float *k0 = &table[p0 * TAPS];
			const float *k1 = &table[(p0 + 1) * TAPS];
			float l = 0.0f, r = 0.0f;
			for (size_t k = 0; k < TAPS; k++) {
				const float c = k0[k] + (k1[k] - k0[k]) * w;
				const size_t at = (size_t)((pos + k - (TAPS / 2 - 1)) & (ClockRing::FRAMES - 1)) * 2;
				l += c * ring.data[at];
				r += c * ring.data[at + 1];
			}
			out[i * 2] = l;
			out[i * 2 + 1] = r;
			frac += step;
			const double adv = (double)(uint64_t)frac;
			pos += (uint64_t)adv;
			frac -= adv;
		}
		return true;
	}

private:
	static constexpr size_t TAPS = 32;    /* samples pos-15 .. pos+16 */
	static constexpr size_t PHASES = 256; /* fractional positions per sample (+1 row for frac -> 1) */

	static double bessel_i0(double x)
	{
		double sum = 1.0, term = 1.0;
		for (int k = 1; k < 30; k++) {
			term *= (x / (2.0 * k)) * (x / (2.0 * k));
			sum += term;
		}
		return sum;
	}

	/* Kaiser-windowed sinc; cut off below the lower of the two Nyquist frequencies so a
	 * 48 -> 44.1 kHz conversion does not fold the top octave back down. Each phase sums to 1. */
	void build_table(double base)
	{
		const double kPi = 3.14159265358979323846;
		const double beta = 9.0;
		const double cutoff = 0.5 * std::min(1.0, 1.0 / base) * 0.95; /* cycles per input sample */
		table.assign((PHASES + 1) * TAPS, 0.0f);
		for (size_t p = 0; p <= PHASES; p++) {
			const double t = (double)p / PHASES;
			double sum = 0.0;
			for (size_t k = 0; k < TAPS; k++) {
				const double x = (double)k - (double)(TAPS / 2 - 1) - t; /* distance in samples */
				const double arg = 2.0 * cutoff * x;
				const double sinc = std::fabs(arg) < 1e-9 ? 1.0 : std::sin(kPi * arg) / (kPi * arg);
				const double u = x / (TAPS / 2.0);
				const double win = std::fabs(u) >= 1.0 ? 0.0
								       : bessel_i0(beta * std::sqrt(1.0 - u * u)) / bessel_i0(beta);
				const double v = sinc * win;
				table[p * TAPS + k] = (float)v;
				sum += v;
			}
			for (size_t k = 0; k < TAPS; k++)
				table[p * TAPS + k] = (float)(table[p * TAPS + k] / sum);
		}
		table_base = base;
	}

	std::vector<float> table;
	double table_base = 0.0;
	uint64_t pos = 0, last_wp = 0, last_seen_wp = 0;
	double frac = 0.0, integ = 0.0, burst = 0.0;
	bool synced = false;
};
