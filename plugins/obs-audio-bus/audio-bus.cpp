/******************************************************************************
    DAW-style audio routing for OBS: "Send" filter + "Bus Return" source.
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    How it works
    ------------
    Any audio source can carry one or more "Send" filters. A Send copies the audio at its
    position in the filter chain (so pre-/post-FX is decided by where you put it) to a named
    bus. A "Bus Return" source with the same bus name outputs the mix of all sends. Because
    the Return is an ordinary audio source, it appears in the Audio Mixer (fader, mute,
    monitoring, track routing) and accepts filters - including VST 3 plug-ins - like an
    FX return track in a DAW.

    Timing: every send's timestamps are mapped to the system clock (the same rule libobs uses)
    and summed on a shared timeline. The bus only emits audio up to the point that every
    active send has delivered, so sends from different sources stay sample-aligned with each
    other and with the original sources. No extra buffering is added beyond waiting for the
    slowest active send.
******************************************************************************/
#include <obs-module.h>
#include <util/platform.h>
#include <util/threading.h>
#include <util/util_uint64.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-audio-bus", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Audio bus routing (Send filter / Bus Return source)";
}

#define S_BUS "bus"
#define S_LEVEL "level_db"
#define S_SEND_ONLY "send_only"
#define S_POST_FADER "post_fader"

static constexpr uint64_t MAX_TS_VAR_NS = 2000000000ULL; // same as libobs
static constexpr uint64_t SEND_IDLE_NS = 40000000ULL;    // send counts as stopped after 40 ms
/* ... or after 1.5 of its own blocks (+5 ms), for sources that deliver in large blocks, at most
 * 250 ms. With 40 ms alone, two media sources (43 ms blocks) on one bus each looked stopped
 * between their blocks: the bus went on without one, its next block counted as late, and the
 * two pushed each other later by turns up to the 500 ms limit, then lost audio. */
static inline uint64_t idle_after(uint64_t block_ns)
{
	return std::min<uint64_t>(std::max<uint64_t>(SEND_IDLE_NS, block_ns + block_ns / 2 + 5000000ULL), 250000000ULL);
}
/* Audio older than this (vs. the system clock) is never emitted: a late block would make libobs
 * raise its audio buffering for good (dynamic mode) or drop the source (fixed mode). A send whose
 * audio is this late is not waited for either. */
static constexpr uint64_t MAX_LATENESS_NS = 40000000ULL;
/* When late audio has to be skipped, skip at least this much: libobs glues timestamp gaps
 * shorter than TS_SMOOTHING_THRESHOLD (70 ms) back onto the previous block, which would keep
 * the Return exactly as late as before. */
static constexpr uint64_t RESYNC_JUMP_NS = 80000000ULL;
/* A send that keeps arriving late is moved later by up to this much instead of being lost. */
static constexpr uint64_t MAX_SEND_OFFSET_NS = 500000000ULL;
static constexpr uint64_t MAX_TIMELINE_NS = 1000000000ULL; // never buffer more than 1 s
/* largest plug-in latency compensated (a look-ahead limiter or linear-phase EQ is far below) */
static constexpr uint64_t MAX_PDC_NS = 500000000ULL;
static constexpr uint64_t TS_SMOOTHING_NS = 70000000ULL;   // same as libobs TS_SMOOTHING_THRESHOLD

/* ------------------------------------------------------------------------------------------ */
/* Bus                                                                                         */

/* ASIO clock (DAW mode): while an ASIO driver runs, its buffer switch ticks every bus in
 * upstream-first order and the buses emit on that clock instead of waiting for their sends.
 * Sends from the ASIO inputs arrive inside the same tick; sends from elsewhere (an app's music)
 * that arrive late are placed just late enough, once, and stay there. */
static std::atomic<uint64_t> g_clock_tick_ns{0};
static inline bool clocked()
{
	const uint64_t t = g_clock_tick_ns.load();
	return t && os_gettime_ns() - t < 100000000ULL;
}

struct SendState {
	/* end of what this send has written, in timeline samples */
	int64_t written_end = -1;
	uint64_t last_write_wall = 0;
	/* duration of its last block: a source delivering in large blocks (a media file: 2048
	 * samples, ~43 ms) is quiet that long between them without having stopped */
	uint64_t block_ns = 0;
	/* extra delay (samples) for a send whose audio arrives after the bus already emitted that
	 * time - e.g. a capture card, Bluetooth, a source delivering in large chunks, or a feedback
	 * route. Its audio is placed this much later instead of being dropped. It shrinks again
	 * once the send has stayed well ahead of the bus for a while (see Bus::write), so a one-off
	 * stall or a clock jump does not leave it - and everything downstream - late for good. */
	int64_t offset = 0;
	/* smallest lead over the bus (samples) since window_start, for shrinking `offset` */
	int64_t min_slack = INT64_MAX;
	uint64_t window_start = 0;
	/* delay (samples) its plug-ins put on this send's audio (VST3 latency): the bus holds
	 * the other sends back by the difference, so every path lines up (DAW delay compensation) */
	int64_t latency = 0;
};

class Bus {
public:
	explicit Bus(std::string n) : name(std::move(n)) {}
	~Bus()
	{
		obs_weak_source_release(ret);
		for (obs_weak_source_t *w : spare)
			obs_weak_source_release(w);
	}

	/* The newest Return of this bus name plays it. Others with the same name (a duplicated
	 * bus track / MASTER, a Return renamed onto a used name) wait as spares: when the playing
	 * one goes, a remaining one takes over instead of the bus going silent. */
	void setReturn(obs_source_t *src)
	{
		std::lock_guard<std::mutex> g(mutex);
		if (!src)
			return;
		if (ret && !obs_weak_source_references_source(ret, src))
			spare.push_back(ret);
		else
			obs_weak_source_release(ret);
		ret = obs_source_get_weak_source(src);
		dropSpare(src);
		resetLocked();
	}

	void clearReturn(obs_source_t *src)
	{
		std::lock_guard<std::mutex> g(mutex);
		dropSpare(src);
		if (ret && obs_weak_source_references_source(ret, src)) {
			obs_weak_source_release(ret);
			ret = nullptr;
			/* the newest spare still alive takes over */
			while (!ret && !spare.empty()) {
				obs_weak_source_t *w = spare.back();
				spare.pop_back();
				if (obs_weak_source_expired(w))
					obs_weak_source_release(w);
				else
					ret = w;
			}
			resetLocked();
		}
	}

	/* Receive mode ("send to an input source"): no Return; the target source pulls the mix into
	 * its own audio blocks (mixInto), before its filters. */
	void setReceiver(bool on)
	{
		std::lock_guard<std::mutex> g(mutex);
		receiver = on;
		resetLocked();
	}

	/* Target source's block [ts, ts + frames) (ts on the system clock): add what the sends
	 * wrote for that time. Runs on the target's audio thread. */
	void mixInto(uint64_t ts, struct obs_audio_data *a, size_t channels, uint32_t rate);

	/* Target source silent (no audio of its own, e.g. "DAW 소리 받기" while the DAW is stopped):
	 * take what the sends wrote up to `upto_ts` so it can be output as the target's audio.
	 * Returns the frame count (at most `max`), *block_ts = its start time. */
	size_t drain(uint64_t upto_ts, std::vector<float> *out, size_t channels, uint32_t rate, size_t max,
		     uint64_t *block_ts);

	/* Name of the Bus Return source currently attached, or "" if none. UI thread. */
	std::string returnName()
	{
		std::lock_guard<std::mutex> g(mutex);
		std::string n;
		if (obs_source_t *src = ret ? obs_weak_source_get_source(ret) : nullptr) {
			n = obs_source_get_name(src);
			obs_source_release(src);
		}
		return n;
	}

	/* True if audio was written within the last second. */
	bool recentlyActive()
	{
		std::lock_guard<std::mutex> g(mutex);
		const uint64_t now = os_gettime_ns();
		for (auto &[k, s] : sends)
			if (s.written_end >= 0 && now - s.last_write_wall < 1000000000ULL)
				return true;
		return false;
	}

	void removeSend(const void *key)
	{
		std::lock_guard<std::mutex> g(mutex);
		sends.erase(key);
	}

	/* Called from the sending source's audio thread (inside its filter chain).
	 * `ts` is the block's start time on the system clock (see SendClock). */
	void write(const void *key, uint64_t ts, const obs_audio_data *audio, size_t channels, uint32_t rate,
		   float gain_start, float gain_end, int64_t latency = 0);

	/* Delay compensation this bus applies (the largest latency of its sends, samples): its
	 * output carries that much plug-in delay, for the sends of its Return. Any thread. */
	int64_t outLatency() const { return pdc.load(); }

	/* ASIO clock: emit everything up to end_ts (missing audio = silence). */
	void tick(uint64_t end_ts, size_t channels, uint32_t rate);

	/* `up`'s Return sends into this bus: tick it first */
	void noteUpstream(const std::shared_ptr<Bus> &up)
	{
		std::lock_guard<std::mutex> g(up_mutex);
		upstream.erase(std::remove_if(upstream.begin(), upstream.end(),
					      [](const std::weak_ptr<Bus> &w) { return w.expired(); }),
			       upstream.end());
		for (auto &w : upstream)
			if (w.lock() == up)
				return;
		upstream.push_back(up);
	}

	/* its Return (the bus track / MASTER) is soloed */
	bool returnSoloed()
	{
		obs_source_t *r = nullptr;
		{
			std::lock_guard<std::mutex> g(mutex);
			r = ret ? obs_weak_source_get_source(ret) : nullptr;
		}
		const bool solo = r && obs_source_get_monitor_solo(r);
		obs_source_release(r);
		return solo;
	}

	/* `b` feeds this bus, directly or through other buses */
	bool fedBy(const Bus *b, int depth = 0)
	{
		if (depth > 8) /* feedback route */
			return false;
		std::vector<std::shared_ptr<Bus>> ups;
		{
			std::lock_guard<std::mutex> g(up_mutex);
			for (auto &w : upstream)
				if (auto u = w.lock())
					ups.push_back(u);
		}
		for (auto &u : ups)
			if (u.get() == b || u->fedBy(b, depth + 1))
				return true;
		return false;
	}

	int rank(int depth = 0)
	{
		if (depth > 8) /* feedback route */
			return 0;
		std::vector<std::shared_ptr<Bus>> ups;
		{
			std::lock_guard<std::mutex> g(up_mutex);
			for (auto &w : upstream)
				if (auto u = w.lock())
					ups.push_back(u);
		}
		int r = 0;
		for (auto &u : ups)
			r = std::max(r, 1 + u->rank(depth + 1));
		return r;
	}

	const std::string name;

private:
	void resetLocked()
	{
		for (auto &c : acc)
			c.clear();
		base_ts = 0;
		emitted = 0;
		for (auto &[k, s] : sends) {
			s.written_end = -1;
			s.offset = 0;
			s.min_slack = INT64_MAX;
			s.window_start = 0;
		}
	}
	void emit(size_t channels, uint32_t rate);

	std::mutex up_mutex;
	std::vector<std::weak_ptr<Bus>> upstream;
	bool receiver = false; // under mutex
	void output(obs_source_t *out, size_t channels, uint32_t rate, size_t frames, uint64_t block_ts);

	std::mutex mutex;      // timeline + send table
	std::mutex emit_mutex; // keeps emitted blocks in order; only ever try-locked
	obs_weak_source_t *ret = nullptr;
	std::vector<obs_weak_source_t *> spare; // other Returns of the same name (under mutex)
	void dropSpare(obs_source_t *src)
	{
		for (auto it = spare.begin(); it != spare.end();) {
			if (obs_weak_source_references_source(*it, src)) {
				obs_weak_source_release(*it);
				it = spare.erase(it);
			} else {
				++it;
			}
		}
	}
	std::map<const void *, SendState> sends;

	/* Timeline in samples: sample k is at base_ts + k / rate. acc[c][0] is sample `emitted`. */
	std::vector<float> acc[MAX_AUDIO_CHANNELS];
	uint64_t base_ts = 0;
	int64_t emitted = 0;
	std::vector<float> out_block[MAX_AUDIO_CHANNELS]; // emit() only, under emit_mutex
	uint64_t dropped_frames = 0;                      // for the log only
	uint64_t last_drop_log = 0;
	uint64_t last_offset_log = 0;
	uint64_t last_prune = 0; // under mutex
	std::atomic<int64_t> pdc{0}; // written under mutex
	uint64_t last_pdc_log = 0;   // under mutex
};

static inline uint64_t frames_to_ns(uint64_t frames, uint32_t rate)
{
	return util_mul_div64(frames, 1000000000ULL, rate);
}

static inline uint64_t udiff(uint64_t a, uint64_t b)
{
	return a > b ? a - b : b - a;
}

/* Signed ns -> nearest sample. */
static inline int64_t ns_to_samples(int64_t ns, uint32_t rate)
{
	const uint64_t half = 500000000ULL;
	const uint64_t m = (uint64_t)(ns < 0 ? -ns : ns);
	const int64_t s = (int64_t)util_mul_div64(m * 1ULL, rate, 1000000000ULL);
	/* round to nearest using the remainder */
	const uint64_t back = util_mul_div64((uint64_t)s, 1000000000ULL, rate);
	const int64_t r = (m - back) * rate >= half ? s + 1 : s;
	return ns < 0 ? -r : r;
}

void Bus::write(const void *key, uint64_t ts, const obs_audio_data *audio, size_t channels, uint32_t rate,
		float gain_start, float gain_end, int64_t latency)
{
	const uint64_t now = os_gettime_ns();
	{
		std::lock_guard<std::mutex> g(mutex);
		if (!ret && !receiver)
			return;

		const uint64_t head_ts = base_ts + frames_to_ns((uint64_t)emitted, rate);
		if (base_ts == 0 || ts + MAX_TIMELINE_NS < head_ts || ts > head_ts + MAX_TIMELINE_NS) {
			resetLocked();
			base_ts = ts;
		}

		/* forget sends that stopped writing long ago (removed filters whose last block
		 * arrived after removeSend, sources that went away) */
		if (now - last_prune >= 5000000000ULL) {
			for (auto it = sends.begin(); it != sends.end();)
				it = (it->first != key && now - it->second.last_write_wall >= 10000000000ULL)
					     ? sends.erase(it)
					     : std::next(it);
			last_prune = now;
		}

		SendState &s = sends[key];
		/* Delay compensation: every send is placed (largest latency - its own) later, so audio
		 * that went through a plug-in with latency lines up with audio that did not. */
		s.latency = std::clamp<int64_t>(latency, 0, (int64_t)util_mul_div64(MAX_PDC_NS, rate, 1000000000ULL));
		int64_t max_lat = s.latency;
		for (auto &[k, o] : sends)
			if (k != key && o.written_end >= 0 && now - o.last_write_wall < 1000000000ULL)
				max_lat = std::max(max_lat, o.latency);
		if (max_lat != pdc.load()) {
			pdc = max_lat;
			if (now - last_pdc_log >= 1000000000ULL) {
				blog(LOG_INFO, "[audio-bus] '%s': plug-in delay compensation %.1f ms", name.c_str(),
				     (double)max_lat * 1000.0 / rate);
				last_pdc_log = now;
			}
		}
		int64_t start = ns_to_samples((int64_t)(ts - base_ts), rate) + s.offset +
				(max_lat - s.latency); // ts >= base_ts - 1 s
		const int64_t now_pos = ns_to_samples((int64_t)now - (int64_t)base_ts, rate);
		if (s.written_end >= 0 && start >= emitted) {
			/* Shrink a send offset that is no longer needed: over a 3 s window the send was
			 * always comfortably ahead - of the bus and of real time (with one send the bus
			 * follows it at once, so only real time shows the extra delay). */
			const int64_t slack = start - std::max(emitted, now_pos);
			s.min_slack = std::min(s.min_slack, slack);
			if (!s.window_start)
				s.window_start = now;
			if (now - s.window_start >= 3000000000ULL) {
				const int64_t keep = 256 + (int64_t)audio->frames;
				/* the whole window and this very block must have room */
				const int64_t spare = std::min(s.min_slack, slack) - keep;
				if (s.offset > 0 && spare >= (int64_t)(rate / 100)) { /* at least 10 ms */
					const int64_t back = std::min(s.offset, spare);
					s.offset -= back;
					start -= back;
					blog(LOG_INFO, "[audio-bus] '%s': a send is on time again, now placed %.1f ms later",
					     name.c_str(), (double)s.offset * 1000.0 / rate);
				}
				s.min_slack = INT64_MAX;
				s.window_start = now;
			}
		}
		/* The bus can be ahead of real time: sends that deliver early (a media file hands over
		 * each block ~43 ms before it is due) let it emit future audio. A send that is on time
		 * (its block ends about now) but behind that point is not late - the bus is early: let
		 * the bus wait for it (it is active now, so nothing is emitted past it) and drop only
		 * the overlap once, instead of placing it later for good (that was ~45 ms more delay
		 * on a microphone sharing a bus with background music). Not on the ASIO clock: there the
		 * bus emits on the device's clock, not when its sends have written. */
		const bool bus_early = !clocked() && emitted > now_pos &&
				       start + (int64_t)audio->frames + (int64_t)(rate / 40) >= now_pos; /* 25 ms */
		if (start < emitted && s.written_end >= 0 && !bus_early) {
			/* arrived after the bus emitted this time: move this send later (once) rather than
			 * lose its audio, with a little reserve so jitter does not trigger it again */
			const int64_t reserve = clocked() ? (int64_t)(rate / 1000) : 256; /* 1 ms on the ASIO clock */
			const int64_t need = emitted - start + std::min<int64_t>((int64_t)audio->frames, reserve);
			const int64_t cap = (int64_t)util_mul_div64(MAX_SEND_OFFSET_NS, rate, 1000000000ULL);
			if (s.offset + need <= cap) {
				s.offset += need;
				start += need;
				/* the slack measured so far was before this: start the window again */
				s.min_slack = INT64_MAX;
				s.window_start = now;
				if (now - last_offset_log >= 1000000000ULL) {
					blog(LOG_INFO,
					     "[audio-bus] '%s': a send arrived late, now placed %.1f ms later",
					     name.c_str(), (double)s.offset * 1000.0 / rate);
					last_offset_log = now;
				}
			}
		}
		/* Still too late: drop. And never add over what this send already wrote (after its
		 * offset shrank, or when its own clock stepped back): that would double the audio. */
		int64_t skip = std::max<int64_t>(0, emitted - start);
		if (s.written_end > start)
			skip = std::max(skip, s.written_end - start);
		skip = std::min<int64_t>(skip, (int64_t)audio->frames);
		const int64_t n = (int64_t)audio->frames - skip;
		if (n > 0) {
			const size_t at = (size_t)(start + skip - emitted);
			for (size_t c = 0; c < channels; c++) {
				auto &a = acc[c];
				if (a.size() < at + (size_t)n)
					a.resize(at + (size_t)n, 0.0f);
				if (gain_start == 0.0f && gain_end == 0.0f)
					continue; /* muted: timeline extended with silence above, nothing to add */
				const float *src = reinterpret_cast<const float *>(audio->data[c]) + skip;
				float *dst = a.data() + at;
				if (gain_start == gain_end) {
					for (int64_t i = 0; i < n; i++)
						dst[i] += src[i] * gain_end;
				} else {
					/* linear ramp over the whole block so fader moves don't click */
					const float step = (gain_end - gain_start) / (float)audio->frames;
					float g = gain_start + step * (float)skip;
					for (int64_t i = 0; i < n; i++, g += step)
						dst[i] += src[i] * g;
				}
			}
		}
		s.written_end = std::max(s.written_end, start + (int64_t)audio->frames);
		s.last_write_wall = now;
		s.block_ns = frames_to_ns(audio->frames, rate);
	}
	if (!clocked())
		emit(channels, rate);
}

void Bus::output(obs_source_t *out, size_t channels, uint32_t rate, size_t frames, uint64_t block_ts)
{
	obs_source_audio oa = {};
	for (size_t c = 0; c < channels; c++)
		oa.data[c] = reinterpret_cast<const uint8_t *>(out_block[c].data());
	oa.frames = (uint32_t)frames;
	oa.speakers = audio_output_get_info(obs_get_audio())->speakers;
	oa.format = AUDIO_FORMAT_FLOAT_PLANAR;
	oa.samples_per_sec = rate;
	oa.timestamp = block_ts;
	obs_source_output_audio(out, &oa);
}

void Bus::mixInto(uint64_t ts, struct obs_audio_data *a, size_t channels, uint32_t rate)
{
	std::lock_guard<std::mutex> g(mutex);
	if (!receiver || !base_ts || !a->frames)
		return;
	const int64_t pos = ns_to_samples((int64_t)ts - (int64_t)base_ts, rate);
	if (pos > emitted) {
		/* the target moved on (or the sends ran ahead): drop what is now in the past */
		const size_t drop = (size_t)(pos - emitted);
		for (size_t c = 0; c < channels; c++) {
			auto &acc_c = acc[c];
			acc_c.erase(acc_c.begin(), acc_c.begin() + std::min(drop, acc_c.size()));
		}
		emitted = pos;
	} else if (pos + (int64_t)rate < emitted) {
		/* the target's clock jumped back by more than a second: start over */
		resetLocked();
		return;
	} else if (pos + (int64_t)(rate / 50) < emitted) {
		/* The target's clock stepped back (libobs re-anchors a drifting device clock in steps
		 * of 70 ms or more). Follow it: otherwise the timeline would stay ahead, every send
		 * would arrive "late" and get placed later for good. The gap is silence. */
		const size_t back = (size_t)(emitted - pos);
		for (size_t c = 0; c < channels; c++)
			acc[c].insert(acc[c].begin(), back, 0.0f);
		emitted = pos;
	}
	/* a block slightly behind the timeline (jitter) just continues from where we are */
	const size_t n = a->frames;
	for (size_t c = 0; c < channels && c < MAX_AV_PLANES; c++) {
		auto &acc_c = acc[c];
		float *dst = reinterpret_cast<float *>(a->data[c]);
		const size_t have = std::min(n, acc_c.size());
		if (dst)
			for (size_t i = 0; i < have; i++)
				dst[i] += acc_c[i];
		acc_c.erase(acc_c.begin(), acc_c.begin() + have);
	}
	emitted += (int64_t)n;
}

size_t Bus::drain(uint64_t upto_ts, std::vector<float> *out, size_t channels, uint32_t rate, size_t max,
		  uint64_t *block_ts)
{
	std::lock_guard<std::mutex> g(mutex);
	if (!receiver || !base_ts || upto_ts <= base_ts)
		return 0;
	const int64_t end = ns_to_samples((int64_t)(upto_ts - base_ts), rate);
	if (end <= emitted)
		return 0;
	const size_t n = (size_t)std::min<int64_t>(end - emitted, (int64_t)max);
	*block_ts = base_ts + frames_to_ns((uint64_t)emitted, rate);
	for (size_t c = 0; c < channels; c++) {
		auto &a = acc[c];
		out[c].assign(n, 0.0f);
		const size_t have = std::min(n, a.size());
		std::copy(a.begin(), a.begin() + have, out[c].begin());
		a.erase(a.begin(), a.begin() + have);
	}
	emitted += (int64_t)n;
	return n;
}

void Bus::tick(uint64_t end_ts, size_t channels, uint32_t rate)
{
	static thread_local std::vector<const Bus *> emitting;
	if (std::find(emitting.begin(), emitting.end(), this) != emitting.end())
		return;
	std::unique_lock<std::mutex> order(emit_mutex, std::try_to_lock);
	if (!order.owns_lock())
		return;
	emitting.push_back(this);

	size_t frames = 0;
	uint64_t block_ts = 0;
	obs_source_t *out = nullptr;
	{
		std::lock_guard<std::mutex> g(mutex);
		if (ret && base_ts && end_ts > base_ts) {
			const int64_t end_pos = ns_to_samples((int64_t)(end_ts - base_ts), rate);
			if (end_pos > emitted) {
				frames = (size_t)std::min<int64_t>(end_pos - emitted, (int64_t)rate);
				for (size_t c = 0; c < channels; c++) {
					auto &a = acc[c];
					if (a.size() < frames)
						a.resize(frames, 0.0f); /* nothing written yet: silence */
					out_block[c].assign(a.begin(), a.begin() + frames);
					a.erase(a.begin(), a.begin() + frames);
				}
				block_ts = base_ts + frames_to_ns((uint64_t)emitted, rate);
				emitted += (int64_t)frames;
				out = obs_weak_source_get_source(ret);
			}
		}
	}
	if (out) {
		output(out, channels, rate, frames, block_ts);
		obs_source_release(out);
	}
	emitting.pop_back();
}

/* Emit everything that every active send has already delivered. Runs on whichever send thread
 * gets here first; never blocks (try_lock), so no routing - not even a feedback loop - can
 * deadlock. Output happens outside the timeline mutex. */
static constexpr size_t kMaxEmitFrames = 4096;

void Bus::emit(size_t channels, uint32_t rate)
{
	/* A feedback route (A -> B -> A) re-enters emit() of a bus this thread is already emitting:
	 * skip it (try_lock on a mutex the thread owns is not allowed). */
	static thread_local std::vector<const Bus *> emitting;
	if (std::find(emitting.begin(), emitting.end(), this) != emitting.end())
		return;
	std::unique_lock<std::mutex> order(emit_mutex, std::try_to_lock);
	if (!order.owns_lock())
		return;
	emitting.push_back(this);

	/* loop: a write that landed while we were outputting (and found emit busy) is sent too */
	/* (more rounds than writes need: a backlog after a stall goes out in blocks of at most
	 * kMaxEmitFrames - plug-ins on the Return expect blocks of a normal size) */
	for (int round = 0; round < 16; round++) {
		auto &block = out_block; /* reused (emit is serialized per bus): no allocation per block */
		uint64_t block_ts = 0;
		size_t frames = 0;
		obs_source_t *out = nullptr;
		{
			std::lock_guard<std::mutex> g(mutex);
			if (!ret || base_ts == 0)
				break;
			const uint64_t now = os_gettime_ns();
			/* timeline position before which audio counts as late */
			const int64_t late_pos =
				ns_to_samples((int64_t)now - (int64_t)MAX_LATENESS_NS - (int64_t)base_ts, rate);

			/* Wait only for sends that are running and on time. A stalled send (its thread
			 * blocked, e.g. by a plug-in connecting to another program) must not hold back the
			 * whole bus - that would push everything downstream late. */
			int64_t safe_end = INT64_MAX;
			int64_t any_end = -1;
			for (auto &[k, s] : sends) {
				if (s.written_end < 0 || now - s.last_write_wall >= idle_after(s.block_ns))
					continue;
				any_end = std::max(any_end, s.written_end);
				if (s.written_end > late_pos)
					safe_end = std::min(safe_end, s.written_end);
			}
			if (safe_end == INT64_MAX)
				safe_end = any_end;

			/* Late: jump ahead far enough that libobs re-anchors instead of gluing the gap. */
			if (late_pos > emitted) {
				const int64_t now_pos =
					ns_to_samples((int64_t)now - 5000000 - (int64_t)base_ts, rate); /* now - 5 ms */
				const int64_t min_jump = (int64_t)util_mul_div64(RESYNC_JUMP_NS, rate, 1000000000ULL);
				const int64_t target = std::max(now_pos, emitted + min_jump);
				const size_t drop = (size_t)(target - emitted);
				for (size_t c = 0; c < channels; c++) {
					auto &a = acc[c];
					a.erase(a.begin(), a.begin() + std::min(drop, a.size()));
				}
				emitted = target;
				dropped_frames += drop;
			}
			if (dropped_frames && now - last_drop_log >= 2000000000ULL) {
				blog(LOG_INFO, "[audio-bus] '%s': skipped %.1f ms of late audio", name.c_str(),
				     (double)dropped_frames * 1000.0 / rate);
				dropped_frames = 0;
				last_drop_log = now;
			}
			if (safe_end <= emitted)
				break;
			frames = std::min({(size_t)(safe_end - emitted), acc[0].size(), kMaxEmitFrames});
			if (!frames)
				break;
			for (size_t c = 0; c < channels; c++) {
				auto &a = acc[c];
				block[c].assign(a.begin(), a.begin() + frames);
				a.erase(a.begin(), a.begin() + frames);
			}
			block_ts = base_ts + frames_to_ns((uint64_t)emitted, rate);
			emitted += (int64_t)frames;
			out = obs_weak_source_get_source(ret);
		}
		if (!out)
			break;

		output(out, channels, rate, frames, block_ts);
		obs_source_release(out);
	}
	emitting.pop_back();
}

/* Maps a source's audio timestamps onto the system clock exactly the way libobs does for the
 * source itself (source_output_audio_data): direct timestamps are used as-is; otherwise the
 * offset is anchored on the first packet and kept, with small jitter smoothed away. Updated on
 * every packet from the filter's first one - even with no bus attached - so it matches the
 * anchor libobs chose for the parent source. */
/* One caller's own smoothing state on a SendClock (a send, or a receiver's prefilter) */
struct ClockUser {
	uint64_t next_ts = 0;
	/* memo of the last block: a block mapped again (the same block seen twice, e.g. by the
	 * drive path and the source's own) must get the identical mapping - re-mapping it would
	 * look like a jump to the smoother */
	bool has_last = false;
	uint64_t last_raw = 0;
	uint32_t last_frames = 0;
	uint64_t last_mapped = 0;
};

struct SendClock {
	std::mutex mutex;
	bool timing_set = false;
	int64_t adjust = 0;
	uint64_t anchor_raw = 0; /* the block `adjust` was last anchored on */

	/* Only the anchor (`adjust`) is shared by the source's sends: the smoothing (ClockUser,
	 * the caller's own) is not. A filter between two sends can re-stamp blocks (noise
	 * suppression hands its blocks on one block late), so a send before it and one after it
	 * see different timestamps for the same moment; one shared `next_ts` would pull each one
	 * onto the other's and make both jump. Sends seeing the same block still get the same
	 * mapping, as their own smoothing follows the same timestamps. */
	uint64_t map(uint64_t raw_ts, uint32_t frames, uint32_t rate, ClockUser &u)
	{
		std::lock_guard<std::mutex> g(mutex);
		if (u.has_last && raw_ts == u.last_raw && frames == u.last_frames)
			return u.last_mapped;
		uint64_t in_ts = raw_ts;
		const uint64_t now = os_gettime_ns();
		const bool direct = udiff(in_ts, now) < MAX_TS_VAR_NS;
		if (direct) {
			adjust = 0;
			timing_set = true;
		}
		if (!timing_set) {
			adjust = (int64_t)now - (int64_t)in_ts;
			anchor_raw = raw_ts;
			timing_set = true;
		} else if (u.next_ts) {
			const uint64_t diff = udiff(u.next_ts, in_ts);
			if (diff > MAX_TS_VAR_NS && !direct) {
				/* timestamp jump: re-anchor - once per block, the source's other sends
				 * seeing the same jump keep that anchor */
				if (raw_ts != anchor_raw)
					adjust = (int64_t)now - (int64_t)in_ts;
				anchor_raw = raw_ts;
			} else if (diff < TS_SMOOTHING_NS) {
				in_ts = u.next_ts;
			}
		}
		u.next_ts = in_ts + frames_to_ns(frames, rate);
		u.has_last = true;
		u.last_raw = raw_ts;
		u.last_frames = frames;
		u.last_mapped = (uint64_t)((int64_t)in_ts + adjust);
		return u.last_mapped;
	}
};

/* One clock per source, shared by all of its Send filters, so they are anchored once - at the
 * same instant - no matter how long the sends earlier in the chain take on their first block. */
static std::mutex g_clocks_mutex;
/* keyed by UUID, not by address: a receiver kept alive after its source went away holds the
 * old clock, and a new source allocated at the same address must not inherit it */
static std::map<std::string, std::weak_ptr<SendClock>> g_clocks;

static std::shared_ptr<SendClock> clock_for(const obs_source_t *parent)
{
	const char *uuid = obs_source_get_uuid(parent);
	std::lock_guard<std::mutex> g(g_clocks_mutex);
	for (auto it = g_clocks.begin(); it != g_clocks.end();) // drop clocks of removed sources
		it = it->second.expired() ? g_clocks.erase(it) : std::next(it);
	auto &w = g_clocks[uuid ? uuid : ""];
	auto c = w.lock();
	if (!c) {
		c = std::make_shared<SendClock>();
		w = c;
	}
	return c;
}

/* Registry of named buses. */
static std::mutex g_buses_mutex;
static std::map<std::string, std::shared_ptr<Bus>> g_buses;

/* While something is soloed: does a send into `bus` still reach the output? Yes when that bus
 * track, or a bus it feeds (e.g. MASTER), is the one soloed - soloing a bus opens what goes in. */
static bool solo_passes(const std::shared_ptr<Bus> &bus)
{
	if (bus->returnSoloed())
		return true;
	std::vector<std::shared_ptr<Bus>> all;
	{
		std::lock_guard<std::mutex> g(g_buses_mutex);
		for (auto &[n, b] : g_buses)
			if (b != bus)
				all.push_back(b);
	}
	for (auto &b : all)
		if (b->returnSoloed() && b->fedBy(bus.get()))
			return true;
	return false;
}

static std::shared_ptr<Bus> get_bus(const std::string &name)
{
	std::lock_guard<std::mutex> g(g_buses_mutex);
	/* forget buses only the registry still holds (e.g. names typed letter by letter) */
	for (auto it = g_buses.begin(); it != g_buses.end();)
		it = (it->first != name && it->second.use_count() == 1) ? g_buses.erase(it) : std::next(it);
	auto &b = g_buses[name];
	if (!b)
		b = std::make_shared<Bus>(name);
	return b;
}

static std::string clean_bus_name(const char *s)
{
	std::string n = s ? s : "";
	n.erase(0, n.find_first_not_of(" \t"));
	n.erase(n.find_last_not_of(" \t") + 1);
	/* Earlier versions listed buses as "<bus>  (<source name>)" in an editable combo box, which
	 * stores the visible text - so settings may contain that label. Strip the suffix. */
	const size_t p = n.rfind("  (");
	if (p != std::string::npos && !n.empty() && n.back() == ')')
		n.erase(p);
	return n;
}

/* ------------------------------------------------------------------------------------------ */
/* Bus Return source                                                                           */

struct bus_return {
	obs_source_t *source;
	std::shared_ptr<Bus> bus;
};

static const char *return_name(void *)
{
	return obs_module_text("BusReturn");
}

static void return_update(void *data, obs_data_t *settings)
{
	auto *r = static_cast<bus_return *>(data);
	std::string name = clean_bus_name(obs_data_get_string(settings, S_BUS));
	std::shared_ptr<Bus> cur = std::atomic_load(&r->bus);
	if (cur && cur->name == name)
		return;
	if (cur)
		cur->clearReturn(r->source);
	std::shared_ptr<Bus> next = name.empty() ? nullptr : get_bus(name);
	std::atomic_store(&r->bus, next); /* read by send filters on audio threads */
	if (next)
		next->setReturn(r->source);
}

static void *return_create(obs_data_t *settings, obs_source_t *source)
{
	auto *r = new bus_return{source, nullptr};
	return_update(r, settings);
	return r;
}

static void return_destroy(void *data)
{
	auto *r = static_cast<bus_return *>(data);
	if (r->bus)
		r->bus->clearReturn(r->source);
	delete r;
}

static void return_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, S_BUS, "FX 1");
}

static obs_properties_t *return_properties(void *)
{
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_text(props, S_BUS, obs_module_text("BusName"), OBS_TEXT_DEFAULT);
	obs_property_t *info = obs_properties_add_text(props, "info", obs_module_text("ReturnInfo"), OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(info, true);
	return props;
}

/* ------------------------------------------------------------------------------------------ */
/* Send filter                                                                                 */

/* Targets of "send to an input source": one Bus per target source, pulled into the target's
 * audio before its filters by a libobs prefilter hook. Created when the first send picks the
 * target, removed with the last. UI thread. */
struct Receiver {
	std::string uuid;
	std::shared_ptr<Bus> bus;
	obs_weak_source_t *weak = nullptr;
	int users = 0;
	std::shared_ptr<SendClock> clock;      /* the target's clock (kept: smoothing needs its state) */
	/* audio thread only: this receiver's own smoothing on that clock */
	std::shared_ptr<SendClock> clock_of_next;
	ClockUser clock_user;
	std::atomic<uint64_t> own_audio_ns{0}; /* when the target last output audio of its own */
	std::atomic<bool> gone{false};         /* the target source was destroyed (removed) */
	bool driving = false;                  /* drive thread only */
	uint64_t drive_ts = 0;                 /* drive thread only: next output timestamp */
};

static std::mutex g_receivers_mutex;
static std::map<std::string, std::shared_ptr<Receiver>> g_receivers;
static thread_local bool t_driving = false; /* this thread is outputting a silent target's audio */

static void receiver_prefilter(void *param, obs_source_t *, struct obs_audio_data *audio)
{
	auto *r = static_cast<Receiver *>(param);
	if (t_driving)
		return; /* our own output for a silent target: already the sent audio */
	r->own_audio_ns = os_gettime_ns();
	const uint32_t rate = audio_output_get_sample_rate(obs_get_audio());
	const size_t channels = audio_output_get_channels(obs_get_audio());
	/* the source's own clock, exactly as its sends map the same block */
	/* atomic: an undo of the target's removal swaps it in on the UI thread while the old
	 * source may still be running its last block here */
	const std::shared_ptr<SendClock> clock = std::atomic_load(&r->clock);
	if (clock != r->clock_of_next) { /* swapped in: its smoothing starts again */
		r->clock_of_next = clock;
		r->clock_user = ClockUser();
	}
	const uint64_t ts = clock->map(audio->timestamp, audio->frames, rate, r->clock_user);
	r->bus->mixInto(ts, audio, channels, rate);
}

/* receivers of destroyed targets, kept a moment (see receiver_release); g_receivers_mutex */
static std::vector<std::pair<uint64_t, std::shared_ptr<Receiver>>> g_receivers_kept;

static void receivers_prune()
{
	std::vector<std::shared_ptr<Receiver>> expired; /* freed outside the lock */
	{
		std::lock_guard<std::mutex> g(g_receivers_mutex);
		if (g_receivers_kept.empty())
			return;
		const uint64_t now = os_gettime_ns();
		auto it = g_receivers_kept.begin();
		while (it != g_receivers_kept.end()) {
			if (now - it->first >= 5000000000ULL) {
				expired.push_back(std::move(it->second));
				it = g_receivers_kept.erase(it);
			} else {
				++it;
			}
		}
	}
}

static std::shared_ptr<Receiver> receiver_acquire(const std::string &uuid)
{
	std::lock_guard<std::mutex> g(g_receivers_mutex);
	auto it = g_receivers.find(uuid);
	if (it != g_receivers.end() && !it->second->gone && !obs_weak_source_expired(it->second->weak)) {
		it->second->users++;
		return it->second;
	}
	obs_source_t *src = obs_get_source_by_uuid(uuid.c_str());
	if (!src)
		return nullptr;
	std::shared_ptr<Receiver> r;
	if (it != g_receivers.end()) {
		/* the target was removed and is back (undo): same UUID, a new source. Its hooks went
		 * with the old source; hook the new one, keep the users and the bus. */
		r = it->second;
		obs_weak_source_release(r->weak);
		r->users++;
	} else {
		r = std::make_shared<Receiver>();
		r->uuid = uuid;
		r->bus = get_bus(std::string("\x01src:") + uuid);
		r->bus->setReceiver(true);
		r->users = 1;
		g_receivers[uuid] = r;
	}
	r->weak = obs_source_get_weak_source(src);
	std::atomic_store(&r->clock, clock_for(src));
	r->own_audio_ns = os_gettime_ns(); /* not "silent" before it had a chance to output */
	r->gone = false;
	obs_source_add_audio_prefilter(src, receiver_prefilter, r.get());
	blog(LOG_INFO, "[audio-bus] '%s' now receives sent audio", obs_source_get_name(src));
	obs_source_release(src);
	return r;
}

static void receiver_release(const std::string &uuid)
{
	std::shared_ptr<Receiver> r;
	{
		std::lock_guard<std::mutex> g(g_receivers_mutex);
		auto it = g_receivers.find(uuid);
		if (it == g_receivers.end() || --it->second->users > 0)
			return;
		r = it->second;
		g_receivers.erase(it);
	}
	if (obs_source_t *src = obs_weak_source_get_source(r->weak)) {
		obs_source_remove_audio_prefilter(src, receiver_prefilter, r.get()); /* waits for a block in progress */
		obs_source_release(src);
	} else {
		/* The target is being or was destroyed: its hooks go with it (obs_source_destroy
		 * frees the prefilter list right after the last reference, waiting for a call in
		 * progress), but for that moment its audio thread may still call ours. Keep the
		 * receiver - and its bus - for a few seconds instead of freeing memory that call could
		 * still use; receivers_prune() lets it go. */
		std::lock_guard<std::mutex> g(g_receivers_mutex);
		g_receivers_kept.emplace_back(os_gettime_ns(), r);
	}
	std::lock_guard<std::mutex> g(g_receivers_mutex); /* the drive thread reads `weak` under it */
	/* a new receiver for the same target may have been made meanwhile (undo, paste): it shares
	 * the bus and has switched it on again */
	if (g_receivers.find(uuid) == g_receivers.end())
		r->bus->setReceiver(false);
	obs_weak_source_release(r->weak);
	r->weak = nullptr;
}

/* A target that outputs no audio of its own (a "DAW 소리 받기" source while the DAW is stopped,
 * an application capture while the program is quiet) would never pull the sent audio: after a
 * short silence the sent audio is output as that source's audio instead, a little later than
 * the sends wrote it so every send has arrived. */
/* Drive thread, every 5 ms. It is stopped at the very start of obs_shutdown() (the send filter
 * type's free_type_data runs before libobs closes the audio output): reading the audio output
 * after that crashed OBS while it was closing. */
static std::thread g_drive_thread;
static std::atomic<bool> g_drive_stop{false};

/* returns false while no target receives sent audio (the loop then idles) */
static bool drive_once()
{
	constexpr uint64_t kIdle = 150000000ULL;           /* target silent this long: drive it */
	constexpr uint64_t kDelay = 30000000ULL;           /* output what the sends wrote up to now - 30 ms */
	static std::vector<float> buf[MAX_AUDIO_CHANNELS]; /* drive thread only */

	receivers_prune();
	audio_t *audio = obs_get_audio();
	if (!audio)
		return true; /* audio being reset */
	std::vector<std::shared_ptr<Receiver>> list;
	{
		std::lock_guard<std::mutex> g(g_receivers_mutex);
		for (auto &[k, r] : g_receivers)
			list.push_back(r);
	}
	if (list.empty())
		return false;
	const uint64_t now = os_gettime_ns();
	const uint32_t rate = audio_output_get_sample_rate(audio);
	const size_t channels = audio_output_get_channels(audio);
	const enum speaker_layout speakers = audio_output_get_info(audio)->speakers;
	for (auto &r : list) {
		/* written by the target's audio thread meanwhile (later than `now`): not silent */
		const uint64_t own = r->own_audio_ns.load();
		const bool silent = own < now && now - own > kIdle;
		if (!silent || !r->bus->recentlyActive()) {
			if (r->driving && !silent)
				blog(LOG_INFO, "[audio-bus] '%s' has its own audio again", r->uuid.c_str());
			r->driving = false;
			continue;
		}
		obs_source_t *src = nullptr;
		{
			std::lock_guard<std::mutex> g(g_receivers_mutex);
			if (r->weak)
				src = obs_weak_source_get_source(r->weak);
		}
		if (!src) {
			r->gone = true; /* sends re-check their target (undo of a removal brings it back) */
			continue;
		}
		uint64_t ts = 0;
		size_t n;
		if (!r->driving) {
			blog(LOG_INFO,
			     "[audio-bus] '%s' outputs no audio of its own: sending the sent audio as its audio",
			     obs_source_get_name(src));
			/* what piled up while the target was silent is in the past now: drop it */
			while (r->bus->drain(now - kDelay, buf, channels, rate, 65536, &ts) > 0) {
			}
			r->drive_ts = 0;
		}
		r->driving = true;
		while ((n = r->bus->drain(now - kDelay, buf, channels, rate, 4096, &ts)) > 0) {
			/* Stamp on a continuous timeline ending at "now": the audio is as fresh as it can be
			 * for OBS, so OBS adds no audio buffering for it (its own time would be 30-60 ms
			 * old and raise the buffering of everything). */
			const uint64_t dur = util_mul_div64(n, 1000000000ULL, rate);
			if (!r->drive_ts || udiff(r->drive_ts + dur, now) > 100000000ULL)
				r->drive_ts = now - dur;
			obs_source_audio oa = {};
			for (size_t c = 0; c < channels; c++)
				oa.data[c] = reinterpret_cast<const uint8_t *>(buf[c].data());
			oa.frames = (uint32_t)n;
			oa.speakers = speakers;
			oa.format = AUDIO_FORMAT_FLOAT_PLANAR;
			oa.samples_per_sec = rate;
			oa.timestamp = r->drive_ts;
			r->drive_ts += dur;
			t_driving = true;
			/* sent audio: the track's input channels setting is for its own input only */
			obs_source_output_sent_audio(src, &oa);
			t_driving = false;
		}
		obs_source_release(src);
	}
	return true;
}

static void drive_loop()
{
	os_set_thread_name("audio-bus-drive");
	bool active = false;
	while (!g_drive_stop) {
		/* every 5 ms while something receives sent audio, otherwise only a check now and then */
		os_sleep_ms(active ? 5 : 50);
		if (!g_drive_stop)
			active = drive_once();
	}
}

static void drive_start()
{
	g_drive_stop = false;
	g_drive_thread = std::thread(drive_loop);
}

static void drive_stop(void * = nullptr)
{
	g_drive_stop = true;
	if (g_drive_thread.joinable())
		g_drive_thread.join();
}

/* ------------------------------------------------------------------------------------------ */
/* "Send to input device" filter (id kept as audio_bus_send: existing scenes keep working)     */

#define S_KIND "target_kind" /* 0 = earlier bus (by name), 1 = OBS source, 2 = Windows device */
#define S_TARGET "target"    /* source uuid */
#define S_TARGET_NAME "target_name"
#define S_DEVICE "device_id"
#define S_DEVICE_NAME "device_name"

enum TargetKind { KIND_BUS = 0, KIND_SOURCE = 1, KIND_DEVICE = 2 };

struct bus_send {
	obs_source_t *filter;
	std::shared_ptr<Bus> bus;
	std::mutex bus_mutex; // guards bus / device between update (UI) and filter_audio (audio thread)
	/* current target (UI thread) */
	int kind = KIND_BUS;
	std::string bus_name;          // KIND_BUS, or a Bus Return picked as the target
	std::string receiver;          // uuid of the receiving source (KIND_SOURCE)
	std::shared_ptr<Receiver> rcv; // its entry (under bus_mutex)
	std::string device_id;         // KIND_DEVICE
	void *device = nullptr;        // device-output handle (KIND_DEVICE), guarded by bus_mutex
	std::atomic<bool> device_ready{false}; // device != nullptr, readable without the lock
	float gain = 1.0f;
	bool send_only = false;
	bool post_fader = true;
	float last_gain = -1.0f;          // audio thread only: previous block's effective gain
	std::shared_ptr<SendClock> clock; // audio thread only: shared with the source's other sends
	ClockUser clock_user;             // audio thread only: this send's own smoothing on it
	/* audio thread only: the target as last read under bus_mutex (used while it is busy) */
	std::shared_ptr<Bus> seen_bus;
	bool seen_to_source = false;
	const obs_source_t *clock_parent = nullptr;
	/* While the filter is disabled libobs stops calling filter_audio. A capture callback on the
	 * parent (runs after the filter chain, on the same thread) then keeps writing silence, so
	 * the target neither stalls waiting for this send nor stops: a reverb/delay rings out, and
	 * nothing stale is left when the send is turned on again.
	 * Decided by the enabled flag, never by matching timestamps: filters after this one (noise
	 * suppression...) shift timestamps and re-chunk blocks. */
	std::mutex cb_mutex;                            // attach / detach (UI or audio thread)
	std::atomic<obs_source_t *> cb_parent{nullptr}; // parent the callback is attached to
	obs_weak_source_t *cb_weak = nullptr;           // its weak ref (the parent may die first)
	std::atomic<uint64_t> filter_run_ns{0};         // when filter_audio last ran
	uint64_t next_ts = 0;                           // audio thread: end of the last block written
	/* the target source was not loaded yet (scene collection loading): retry from the UI */
	std::atomic<bool> target_pending{false};
	uint64_t last_retry_ns = 0;            // audio thread
	int retries = 0;                       // audio thread
	std::atomic<bool> loop_refused{false}; // the target sends back into this source
	int64_t latency = 0;                   // audio thread: plug-in latency in front of this send
	uint64_t latency_check_ns = 0;         // audio thread: when it was last worked out
};

static const char *send_name(void *)
{
	return obs_module_text("Send");
}

static bool is_return(obs_source_t *src)
{
	return src && strcmp(obs_source_get_unversioned_id(src), "audio_bus_return") == 0;
}

static std::string return_bus_name(obs_source_t *ret)
{
	obs_data_t *st = obs_source_get_settings(ret);
	std::string n = clean_bus_name(obs_data_get_string(st, S_BUS));
	obs_data_release(st);
	return n;
}

/* an earlier scene's send (bus name only): the Bus Return using that bus, if loaded already */
static obs_source_t *find_return_for_bus(const std::string &bus)
{
	struct ctx_t {
		const std::string *bus;
		obs_source_t *found;
	} ctx{&bus, nullptr};
	obs_enum_sources(
		[](void *p, obs_source_t *src) {
			auto *c = static_cast<ctx_t *>(p);
			if (is_return(src) && return_bus_name(src) == *c->bus) {
				c->found = obs_source_get_ref(src);
				return false;
			}
			return true;
		},
		&ctx);
	return ctx.found;
}

static void device_close(void *handle)
{
	if (!handle)
		return;
	uint8_t stack[64];
	calldata_t cd;
	calldata_init_fixed(&cd, stack, sizeof(stack));
	calldata_set_ptr(&cd, "handle", handle);
	proc_handler_call(obs_get_proc_handler(), "device_output_close", &cd);
}

static void *device_open(const std::string &id, const char *name)
{
	calldata_t cd = {};
	calldata_set_string(&cd, "device_id", id.c_str());
	calldata_set_string(&cd, "name", name ? name : "");
	void *h = nullptr;
	if (proc_handler_call(obs_get_proc_handler(), "device_output_open", &cd))
		h = calldata_ptr(&cd, "handle");
	calldata_free(&cd);
	return h;
}

/* drop the current target (UI thread; bus_mutex held) */
static void send_clear_target(bus_send *s)
{
	if (s->bus)
		s->bus->removeSend(s);
	s->bus.reset();
	if (!s->receiver.empty()) {
		receiver_release(s->receiver);
		s->receiver.clear();
		s->rcv.reset();
	}
	if (s->device) {
		s->device_ready = false;
		device_close(s->device);
		s->device = nullptr;
	}
	s->bus_name.clear();
	s->device_id.clear();
}

/* Does `from` (an input source) send, directly or through other sources, into `to`? */
static bool sends_into(obs_source_t *from, const std::string &to, int depth = 0)
{
	if (!from || depth > 8)
		return depth > 8; /* too deep: treat as a loop */
	struct ctx_t {
		const std::string &to;
		int depth;
		bool found;
	} ctx{to, depth, false};
	obs_source_enum_filters(
		from,
		[](obs_source_t *, obs_source_t *f, void *p) {
			auto *c = static_cast<ctx_t *>(p);
			if (c->found || strcmp(obs_source_get_id(f), "audio_bus_send") != 0)
				return;
			auto *o = static_cast<bus_send *>(obs_obj_get_data(f));
			if (!o)
				return;
			std::string next, bus;
			{
				std::lock_guard<std::mutex> g(o->bus_mutex);
				next = o->receiver;
				bus = o->bus_name;
			}
			/* a send to a Bus Return goes on through that Return's own sends */
			obs_source_t *n = nullptr;
			if (next.empty() && !bus.empty()) {
				n = find_return_for_bus(bus);
				if (n)
					next = obs_source_get_uuid(n);
			}
			if (next.empty()) {
				obs_source_release(n);
				return;
			}
			if (next == c->to) {
				obs_source_release(n);
				c->found = true;
				return;
			}
			if (!n)
				n = obs_get_source_by_uuid(next.c_str());
			c->found = sends_into(n, c->to, c->depth + 1);
			obs_source_release(n);
		},
		&ctx);
	return ctx.found;
}

static void send_update(void *data, obs_data_t *settings)
{
	auto *s = static_cast<bus_send *>(data);
	const double db = obs_data_get_double(settings, S_LEVEL);
	s->gain = db <= -60.0 ? 0.0f : (float)std::pow(10.0, db / 20.0);
	s->send_only = obs_data_get_bool(settings, S_SEND_ONLY);
	s->post_fader = obs_data_get_bool(settings, S_POST_FADER);

	/* a filter from an earlier version has a bus name and no target kind; a new one keeps the
	 * default kind (OBS source) until the user changes it, so do not test for a user value only */
	int kind = (int)obs_data_get_int(settings, S_KIND);
	if (!obs_data_has_user_value(settings, S_KIND) && *obs_data_get_string(settings, S_BUS))
		kind = KIND_BUS;
	std::string bus_name, receiver, device_id;

	if (kind == KIND_BUS) {
		/* earlier scene: point it at the Bus Return of that bus once it is loaded */
		bus_name = clean_bus_name(obs_data_get_string(settings, S_BUS));
		if (obs_source_t *ret = bus_name.empty() ? nullptr : find_return_for_bus(bus_name)) {
			obs_data_set_int(settings, S_KIND, KIND_SOURCE);
			obs_data_set_string(settings, S_TARGET, obs_source_get_uuid(ret));
			obs_data_set_string(settings, S_TARGET_NAME, obs_source_get_name(ret));
			obs_source_release(ret);
			kind = KIND_SOURCE;
		}
	}
	s->target_pending = false;
	if (kind == KIND_SOURCE) {
		const std::string uuid = obs_data_get_string(settings, S_TARGET);
		obs_source_t *t = uuid.empty() ? nullptr : obs_get_source_by_uuid(uuid.c_str());
		if (!uuid.empty() && !t)
			s->target_pending = true;
		if (uuid.empty())
			obs_data_set_string(settings, S_TARGET_NAME, "");
		obs_source_t *parent = obs_filter_get_parent(s->filter);
		/* A -> B while B -> A (or through others): the sound would go round for ever */
		const bool loop = t && parent && t != parent && sends_into(t, obs_source_get_uuid(parent));
		s->loop_refused = loop;
		if (loop)
			blog(LOG_WARNING, "[audio-bus] '%s' would send back into its own source: not connected",
			     obs_source_get_name(s->filter));
		if (t && t != parent && !loop) {
			obs_data_set_string(settings, S_TARGET_NAME, obs_source_get_name(t)); /* follows renames */
			if (is_return(t))
				bus_name = return_bus_name(t); /* a Bus Return: its bus, as before */
			else
				receiver = uuid;
		}
		obs_source_release(t);
	} else if (kind == KIND_DEVICE) {
		device_id = obs_data_get_string(settings, S_DEVICE);
	}

	std::lock_guard<std::mutex> g(s->bus_mutex);
	/* a target removed and restored (undo) has the same UUID: connect again */
	bool target_back = !receiver.empty() && s->rcv && s->rcv->gone;
	if (!receiver.empty() && s->rcv && !target_back) {
		/* removed while quiet: the drive thread never marked it gone, but its source is */
		std::lock_guard<std::mutex> rg(g_receivers_mutex);
		target_back = obs_weak_source_expired(s->rcv->weak);
	}
	if (bus_name == s->bus_name && receiver == s->receiver && device_id == s->device_id && kind == s->kind &&
	    !target_back)
		return;
	send_clear_target(s);
	s->kind = kind;
	if (!receiver.empty()) {
		s->rcv = receiver_acquire(receiver);
		if (s->rcv) {
			s->bus = s->rcv->bus;
			s->receiver = receiver;
		}
	} else if (!bus_name.empty()) {
		s->bus = get_bus(bus_name);
		s->bus_name = bus_name;
	} else if (!device_id.empty()) {
		s->device = device_open(device_id, obs_source_get_name(s->filter));
		s->device_ready = s->device != nullptr;
		s->device_id = device_id;
	}
}

static void *send_create(obs_data_t *settings, obs_source_t *filter)
{
	auto *s = new bus_send();
	s->filter = filter;
	send_update(s, settings);
	return s;
}

static void send_attach(bus_send *s, obs_source_t *parent);

static void send_destroy(void *data)
{
	auto *s = static_cast<bus_send *>(data);
	send_attach(s, nullptr); /* normally already done by filter_remove */
	{
		std::lock_guard<std::mutex> g(s->bus_mutex);
		send_clear_target(s);
	}
	delete s;
}

/* The bus this send writes to on the audio thread (null: none, or it would feed back). */
static std::shared_ptr<Bus> send_target_bus(bus_send *s, obs_source_t *parent, bool *into_bus = nullptr)
{
	std::shared_ptr<Bus> bus;
	bool to_source = false;
	{
		std::unique_lock<std::mutex> g(s->bus_mutex, std::try_to_lock);
		if (g.owns_lock()) {
			bus = s->bus;
			to_source = s->rcv != nullptr;
			if (s->rcv) {
				if (s->rcv->gone)
					s->target_pending = true; /* removed: reconnect if it comes back (undo) */
				/* never into its own source (e.g. filters pasted onto the target itself):
				 * it would feed back on itself */
				if (parent && s->receiver == obs_source_get_uuid(parent))
					bus = nullptr;
			}
			s->seen_bus = bus;
			s->seen_to_source = to_source;
		} else {
			/* the UI thread is changing the target (a device closing can take a while): keep
			 * the last one for these blocks. A null bus here would let a send-only track's
			 * sound into the mix directly, and the bus would miss it. */
			bus = s->seen_bus;
			to_source = s->seen_to_source;
		}
	}
	/* a Bus Return sending into its own bus would feed back on itself: ignore it; into another
	 * bus: that bus is downstream of the Return's */
	if (bus && parent && is_return(parent)) {
		auto *r = static_cast<bus_return *>(obs_obj_get_data(parent));
		std::shared_ptr<Bus> up = r ? std::atomic_load(&r->bus) : nullptr;
		if (up == bus)
			bus = nullptr;
		else if (up)
			bus->noteUpstream(up);
	}
	if (into_bus)
		*into_bus = bus && !to_source; /* a bus track / MASTER, not "into an input source" */
	return bus;
}

/* Plug-in latency in front of this send (samples): what the enabled filters before it in the
 * parent's chain report (VST3: get_latency), plus, for a Bus Return, the compensation its own
 * bus applied. Worked out at most twice a second on the audio thread (the chain's mutex is
 * recursive and already held by this thread while the chain runs). */
static int64_t send_latency(bus_send *s, obs_source_t *parent)
{
	const uint64_t now = os_gettime_ns();
	if (!parent || (s->latency_check_ns && now - s->latency_check_ns < 500000000ULL))
		return s->latency;
	s->latency_check_ns = now;

	struct ctx_t {
		obs_source_t *self;
		bool reached;
		int64_t total;
	} ctx{s->filter, false, 0};
	obs_source_enum_filters(
		parent,
		[](obs_source_t *, obs_source_t *f, void *p) {
			auto *c = static_cast<ctx_t *>(p);
			if (c->reached)
				return;
			if (f == c->self) {
				c->reached = true;
				return;
			}
			if (!obs_source_enabled(f))
				return;
			uint8_t stack[128];
			calldata_t cd;
			calldata_init_fixed(&cd, stack, sizeof(stack));
			if (proc_handler_call(obs_source_get_proc_handler(f), "get_latency", &cd)) {
				const long long n = calldata_int(&cd, "samples");
				if (n > 0)
					c->total += n;
			}
		},
		&ctx);
	if (is_return(parent)) {
		auto *r = static_cast<bus_return *>(obs_obj_get_data(parent));
		std::shared_ptr<Bus> up = r ? std::atomic_load(&r->bus) : nullptr;
		if (up)
			ctx.total += up->outLatency();
	}
	s->latency = ctx.total;
	return s->latency;
}

static uint64_t send_map_ts(bus_send *s, obs_source_t *parent, uint64_t raw_ts, uint32_t frames, uint32_t rate)
{
	if (!s->clock || s->clock_parent != parent) {
		s->clock = clock_for(parent);
		s->clock_parent = parent;
		s->clock_user = ClockUser();
	}
	return s->clock->map(raw_ts, frames, rate, s->clock_user);
}

/* to a Windows device (virtual cable): through the "Output to device" plug-in */
static void send_to_device(bus_send *s, struct obs_audio_data *audio, float gain)
{
	std::unique_lock<std::mutex> g(s->bus_mutex, std::try_to_lock);
	if (!g.owns_lock() || !s->device)
		return;
	uint8_t stack[128];
	calldata_t cd;
	calldata_init_fixed(&cd, stack, sizeof(stack));
	calldata_set_ptr(&cd, "handle", s->device);
	calldata_set_ptr(&cd, "audio", audio);
	calldata_set_float(&cd, "gain", gain);
	proc_handler_call(obs_get_proc_handler(), "device_output_write", &cd);
}

/* Parent's audio after its filters. Only acts while this send filter is disabled. Must not take
 * cb_mutex: it runs with the parent's capture-callback lock held. */
static void send_disabled_audio(void *param, obs_source_t *parent, const struct audio_data *data, bool)
{
	auto *s = static_cast<bus_send *>(param);
	if (!data || !data->frames || obs_source_enabled(s->filter))
		return;
	const audio_output_info *info = audio_output_get_info(obs_get_audio());
	const size_t channels = audio_output_get_channels(obs_get_audio());
	const uint64_t now = os_gettime_ns();
	const uint64_t dur = frames_to_ns(data->frames, info->samples_per_sec);
	/* the filter wrote this very block just before it was switched off */
	if (now - s->filter_run_ns.load() < dur / 2)
		return;
	std::shared_ptr<Bus> bus = send_target_bus(s, parent);

	/* continue the send's own timeline (the post-chain timestamp can be shifted, and the
	 * source's shared clock must only ever see the raw timestamps its sends see) */
	uint64_t ts = now - dur;
	if (s->next_ts && udiff(s->next_ts, ts) < 500000000ULL)
		ts = s->next_ts;
	s->next_ts = ts + dur;

	/* fade out over the first block after switching off, then silence */
	const float start = s->last_gain < 0.0f ? 0.0f : s->last_gain;
	s->last_gain = 0.0f;
	if (!bus)
		return;
	obs_audio_data a = {};
	bool have_data = true;
	for (size_t c = 0; c < channels && c < MAX_AV_PLANES; c++) {
		a.data[c] = const_cast<uint8_t *>(data->data[c]);
		have_data = have_data && a.data[c];
	}
	a.frames = data->frames;
	a.timestamp = data->timestamp;
	bus->write(s, ts, &a, channels, info->samples_per_sec, have_data ? start : 0.0f, 0.0f, s->latency);
}

/* Attach the capture callback to `parent` (nullptr: detach). UI thread (filter_add/remove,
 * destroy) or, for filters restored without filter_add (undo of "paste filters"), the audio
 * thread. */
static void send_attach(bus_send *s, obs_source_t *parent)
{
	std::lock_guard<std::mutex> g(s->cb_mutex);
	if (s->cb_parent.load() == parent)
		return;
	if (s->cb_weak) {
		obs_source_t *old = obs_weak_source_get_source(s->cb_weak);
		if (old) { /* a parent being destroyed has already dropped its callbacks */
			obs_source_remove_audio_capture_callback(old, send_disabled_audio, s);
			obs_source_release(old);
		}
		obs_weak_source_release(s->cb_weak);
		s->cb_weak = nullptr;
	}
	s->cb_parent = parent;
	if (parent) {
		s->cb_weak = obs_source_get_weak_source(parent);
		obs_source_add_audio_capture_callback(parent, send_disabled_audio, s);
	}
}

static void send_filter_add(void *data, obs_source_t *parent)
{
	auto *s = static_cast<bus_send *>(data);
	send_attach(s, parent);
	/* created before it had a parent (scene loading, pasted filters): check the target again
	 * now that the parent is known (not into itself, no A -> B -> A loop) */
	bool has_receiver;
	{
		std::lock_guard<std::mutex> g(s->bus_mutex);
		has_receiver = !s->receiver.empty();
	}
	if (has_receiver) {
		obs_data_t *st = obs_source_get_settings(s->filter);
		send_update(s, st);
		obs_data_release(st);
	}
}

static void send_filter_remove(void *data, obs_source_t *)
{
	send_attach(static_cast<bus_send *>(data), nullptr);
}

static struct obs_audio_data *send_filter_audio(void *data, struct obs_audio_data *audio)
{
	auto *s = static_cast<bus_send *>(data);
	const audio_output_info *info = audio_output_get_info(obs_get_audio());
	const size_t channels = audio_output_get_channels(obs_get_audio());

	obs_source_t *parent = obs_filter_get_parent(s->filter);
	if (parent != s->cb_parent.load()) /* restored without filter_add (undo of paste filters) */
		send_attach(s, parent);
	s->filter_run_ns = os_gettime_ns();
	const uint64_t ts = send_map_ts(s, parent, audio->timestamp, audio->frames, info->samples_per_sec);
	s->next_ts = ts + frames_to_ns(audio->frames, info->samples_per_sec);
	bool into_bus = false;
	std::shared_ptr<Bus> bus = send_target_bus(s, parent, &into_bus);
	/* Post-fader: follow the parent source's volume fader and mute, like a DAW post-fader send. */
	float target = s->gain;
	if (s->post_fader) {
		if (parent)
			target *= obs_source_muted(parent) ? 0.0f : obs_source_get_volume(parent);
	}
	/* A bus track / MASTER only takes what is on air: a source that is not in the program scene
	 * (another scene, or only in the studio-mode preview) sends silence, so a scene change takes
	 * its sound out of the buses and MASTER as well, as for a track going straight out. Silence
	 * is still written (see below), with the usual one-block fade, so nothing clicks or stalls.
	 * Sends into an input source or a device are left as they are, and so is a bus track's own
	 * send (a Bus Return into MASTER): it only carries what its tracks sent, which is already
	 * gated here, and a bus placed in one scene keeps serving the tracks of the others. */
	const bool off_air = into_bus && parent && !is_return(parent) && !obs_source_active(parent);
	if (off_air)
		target = 0.0f;
	/* SOLO: only soloed tracks reach a bus / MASTER (the Returns themselves are not muted by a
	 * solo, see libobs get_source_volume), unless the bus it goes into is what is soloed */
	if (into_bus && target > 0.0f && parent && !is_return(parent) && obs_source_monitor_silenced(parent) &&
	    !solo_passes(bus))
		target = 0.0f;
	const float start = s->last_gain < 0.0f ? target : s->last_gain;
	s->last_gain = target;

	/* Always write, even when muted / at zero level: a send that stops writing makes the bus
	 * wait for it (up to SEND_IDLE_NS) before it notices, which stalls the whole bus and adds
	 * that much delay to everything downstream. Writing silence keeps the timeline flowing. */
	if (bus)
		bus->write(s, ts, audio, channels, info->samples_per_sec, start, target, send_latency(s, parent));
	else
		send_to_device(s, audio, target);

	/* target not loaded when this filter was: try again (UI thread), at most once a second */
	if (s->target_pending) {
		const uint64_t now = os_gettime_ns();
		/* every second at first (scene loading), then every 10 s (a removed target) */
		const uint64_t interval = s->retries < 30 ? 1000000000ULL : 10000000000ULL;
		if (now - s->last_retry_ns > interval) {
			s->last_retry_ns = now;
			s->retries++;
			obs_queue_task(
				OBS_TASK_UI,
				[](void *p) {
					auto *w = static_cast<obs_weak_source_t *>(p);
					if (obs_source_t *f = obs_weak_source_get_source(w)) {
						obs_data_t *st = obs_source_get_settings(f);
						obs_source_update(f, st);
						obs_data_release(st);
						obs_source_release(f);
					}
					obs_weak_source_release(w);
				},
				obs_source_get_weak_source(s->filter), false);
		}
	}

	/* Send-only takes the track out of the mix only while the sound really goes somewhere: a
	 * bus / source target, or an open device. No target ("none"), a refused loop, a device that
	 * failed to open, or a target that stays missing (deleted, or a scene collection from a build
	 * without it, e.g. the MASTER bus) must not silence the track: it is heard directly. A target
	 * still loading gets a few retries first (scene loading resolves within a second or two). */
	const bool loading = !bus && s->target_pending && s->retries < 3;
	const bool has_dest = bus || s->device_ready.load(std::memory_order_relaxed) || loading;
	if (s->send_only && parent && has_dest) {
		if (!(obs_source_get_output_flags(parent) & OBS_SOURCE_COMPOSITE)) {
			/* out of the mix only: monitoring, direct monitoring and the filters after this
			 * one still get the sound (a reverb return can be monitored) */
			obs_source_set_audio_send_only_block(parent);
			/* heard through that bus ("headphones = MASTER"); a device is not in any mix */
			if (bus && !off_air) /* off air: MASTER does not carry it, monitor it directly */
				obs_source_mark_sent_to_bus(parent);
		} else {
			/* composite sources mix through another path: silence the block here (direct
			 * monitoring hears it through the tap first) */
			uint8_t stack[128];
			calldata_t cd;
			calldata_init_fixed(&cd, stack, sizeof(stack));
			calldata_set_ptr(&cd, "audio", audio);
			signal_handler_signal(obs_source_get_signal_handler(parent), "bus_send_tap", &cd);
			for (size_t c = 0; c < channels; c++)
				if (audio->data[c])
					memset(audio->data[c], 0, audio->frames * sizeof(float));
		}
	}
	return audio;
}

static void send_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, S_KIND, KIND_SOURCE);
	obs_data_set_default_string(settings, S_TARGET, "");
	obs_data_set_default_string(settings, S_DEVICE, "");
	obs_data_set_default_double(settings, S_LEVEL, 0.0);
	obs_data_set_default_bool(settings, S_SEND_ONLY, false);
	obs_data_set_default_bool(settings, S_POST_FADER, true);
}

static std::string device_status(void *handle)
{
	if (!handle)
		return "";
	calldata_t cd = {};
	calldata_set_ptr(&cd, "handle", handle);
	std::string st;
	if (proc_handler_call(obs_get_proc_handler(), "device_output_status", &cd)) {
		const char *t = calldata_string(&cd, "status");
		st = t ? t : "";
	}
	calldata_free(&cd);
	return st;
}

static std::string send_status(bus_send *s)
{
	std::lock_guard<std::mutex> g(s->bus_mutex);
	if (s->kind == KIND_DEVICE) {
		if (!s->device)
			return obs_module_text("StatusNoDevice");
		std::string st = device_status(s->device);
		return std::string(obs_module_text("StatusDevice")) + (st.empty() ? "" : " - " + st);
	}
	if (s->loop_refused)
		return obs_module_text("StatusLoop");
	if (!s->bus)
		return obs_module_text("StatusNoTarget");
	std::string text = obs_module_text("StatusConnected");
	if (s->gain <= 0.0f)
		text += "  -  " + std::string(obs_module_text("StatusLevelOff"));
	else if (!s->bus->recentlyActive())
		text += "  -  " + std::string(obs_module_text("StatusNoSignal"));
	return text;
}

struct source_list_ctx {
	obs_property_t *list;
	obs_source_t *parent;
};

static bool add_target_sources(void *param, obs_source_t *src)
{
	auto *c = static_cast<source_list_ctx *>(param);
	const uint32_t flags = obs_source_get_output_flags(src);
	if (src == c->parent || obs_source_get_type(src) != OBS_SOURCE_TYPE_INPUT || !(flags & OBS_SOURCE_AUDIO) ||
	    (flags & OBS_SOURCE_COMPOSITE))
		return true;
	std::string label = obs_source_get_name(src);
	if (is_return(src))
		label += " " + std::string(obs_module_text("ReturnTag"));
	obs_property_list_add_string(c->list, label.c_str(), obs_source_get_uuid(src));
	return true;
}

static void add_device_list(obs_property_t *list)
{
	calldata_t cd = {};
	std::string all;
	if (proc_handler_call(obs_get_proc_handler(), "device_output_devices", &cd)) {
		const char *t = calldata_string(&cd, "list");
		all = t ? t : "";
	}
	calldata_free(&cd);
	size_t pos = 0;
	while (pos < all.size()) {
		size_t end = all.find('\n', pos);
		if (end == std::string::npos)
			end = all.size();
		const std::string line = all.substr(pos, end - pos);
		pos = end + 1;
		const size_t tab = line.find('\t');
		if (tab == std::string::npos)
			continue;
		const std::string id = line.substr(0, tab), name = line.substr(tab + 1);
		/* a virtual cable's playback side shows up to other programs as its recording side */
		std::string label = name;
		const size_t in = name.find("Input");
		if (in != std::string::npos) {
			std::string mic = name;
			mic.replace(in, 5, "Output");
			label += "  →  " + std::string(obs_module_text("AsMic")) + " \"" + mic + "\"";
		}
		obs_property_list_add_string(list, label.c_str(), id.c_str());
	}
}

static bool kind_modified(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	const int kind = (int)obs_data_get_int(settings, S_KIND);
	obs_property_set_visible(obs_properties_get(props, S_TARGET), kind != KIND_DEVICE);
	obs_property_set_visible(obs_properties_get(props, S_DEVICE), kind == KIND_DEVICE);
	obs_property_set_visible(obs_properties_get(props, "info_device"), kind == KIND_DEVICE);
	return true;
}

static bool target_modified(void *data, obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	auto *s = static_cast<bus_send *>(data);
	if (!s)
		return false;
	/* keep the names shown on the audio mixer's buttons */
	obs_property_t *dev = obs_properties_get(props, S_DEVICE);
	const char *id = obs_data_get_string(settings, S_DEVICE);
	for (size_t i = 0; dev && i < obs_property_list_item_count(dev); i++)
		if (strcmp(obs_property_list_item_string(dev, i), id) == 0) {
			std::string n = obs_property_list_item_name(dev, i);
			const size_t arrow = n.find("  →  ");
			obs_data_set_string(settings, S_DEVICE_NAME, n.substr(0, arrow).c_str());
		}
	send_update(s, settings); /* apply the choice first so the status matches it */
	obs_property_set_description(obs_properties_get(props, "status"), send_status(s).c_str());
	return true;
}

static obs_properties_t *send_properties(void *data)
{
	auto *s = static_cast<bus_send *>(data);
	obs_properties_t *props = obs_properties_create();

	obs_property_t *kind = obs_properties_add_list(props, S_KIND, obs_module_text("TargetKind"),
						       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(kind, obs_module_text("KindSource"), KIND_SOURCE);
	obs_property_list_add_int(kind, obs_module_text("KindDevice"), KIND_DEVICE);
	obs_property_set_modified_callback(kind, kind_modified);

	obs_property_t *tgt = obs_properties_add_list(props, S_TARGET, obs_module_text("TargetSource"),
						      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(tgt, obs_module_text("TargetNone"), "");
	source_list_ctx ctx{tgt, s ? obs_filter_get_parent(s->filter) : nullptr};
	obs_enum_sources(add_target_sources, &ctx);
	obs_property_set_modified_callback2(tgt, target_modified, data);

	obs_property_t *dev = obs_properties_add_list(props, S_DEVICE, obs_module_text("TargetDevice"),
						      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(dev, obs_module_text("TargetNone"), "");
	add_device_list(dev);
	obs_property_set_modified_callback2(dev, target_modified, data);

	obs_property_t *status =
		obs_properties_add_text(props, "status", s ? send_status(s).c_str() : "", OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(status, true);

	obs_property_t *lvl =
		obs_properties_add_float_slider(props, S_LEVEL, obs_module_text("SendLevel"), -60.0, 6.0, 0.1);
	obs_property_float_set_suffix(lvl, " dB");
	obs_properties_add_bool(props, S_SEND_ONLY, obs_module_text("SendOnly"));
	obs_properties_add_bool(props, S_POST_FADER, obs_module_text("PostFader"));
	obs_property_t *infod =
		obs_properties_add_text(props, "info_device", obs_module_text("DeviceInfo"), OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(infod, true);
	obs_property_t *info = obs_properties_add_text(props, "info", obs_module_text("SendInfo"), OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(info, true);
	return props;
}

/* ------------------------------------------------------------------------------------------ */

bool obs_module_load(void)
{
	drive_start();
	struct obs_source_info ret = {};
	ret.id = "audio_bus_return";
	ret.type = OBS_SOURCE_TYPE_INPUT;
	/* earlier scenes only: not offered in the add-source list any more */
	ret.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_DEPRECATED;
	ret.icon_type = OBS_ICON_TYPE_AUDIO_OUTPUT;
	ret.get_name = return_name;
	ret.create = return_create;
	ret.destroy = return_destroy;
	ret.update = return_update;
	ret.get_defaults = return_defaults;
	ret.get_properties = return_properties;
	obs_register_source(&ret);

	struct obs_source_info send = {};
	send.id = "audio_bus_send";
	send.type = OBS_SOURCE_TYPE_FILTER;
	send.output_flags = OBS_SOURCE_AUDIO;
	send.get_name = send_name;
	send.create = send_create;
	send.destroy = send_destroy;
	send.update = send_update;
	send.get_defaults = send_defaults;
	send.get_properties = send_properties;
	send.filter_audio = send_filter_audio;
	send.filter_add = send_filter_add;
	send.filter_remove = send_filter_remove;
	/* obs_shutdown() frees type data first, before it closes the audio output */
	send.type_data = (void *)&g_drive_thread;
	send.free_type_data = drive_stop;
	obs_register_source(&send);
	return true;
}

void obs_module_unload(void)
{
	drive_stop();
	{
		std::vector<std::pair<uint64_t, std::shared_ptr<Receiver>>> kept;
		std::lock_guard<std::mutex> g(g_receivers_mutex);
		kept.swap(g_receivers_kept);
	}
	std::lock_guard<std::mutex> g(g_buses_mutex);
	g_buses.clear();
}
