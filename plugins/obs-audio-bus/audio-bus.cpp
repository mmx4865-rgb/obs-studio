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
#include <util/util_uint64.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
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
	/* extra delay (samples) for a send whose audio arrives after the bus already emitted that
	 * time - e.g. a capture card, Bluetooth, a source delivering in large chunks, or a feedback
	 * route. Its audio is placed this much later instead of being dropped. Only grows. */
	int64_t offset = 0;
};

class Bus {
public:
	explicit Bus(std::string n) : name(std::move(n)) {}

	void setReturn(obs_source_t *src)
	{
		std::lock_guard<std::mutex> g(mutex);
		obs_weak_source_release(ret);
		ret = src ? obs_source_get_weak_source(src) : nullptr;
		resetLocked();
	}

	void clearReturn(obs_source_t *src)
	{
		std::lock_guard<std::mutex> g(mutex);
		if (ret && obs_weak_source_references_source(ret, src)) {
			obs_weak_source_release(ret);
			ret = nullptr;
			resetLocked();
		}
	}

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
		   float gain_start, float gain_end);

	/* ASIO clock: emit everything up to end_ts (missing audio = silence). */
	void tick(uint64_t end_ts, size_t channels, uint32_t rate);

	/* `up`'s Return sends into this bus: tick it first */
	void noteUpstream(const std::shared_ptr<Bus> &up)
	{
		std::lock_guard<std::mutex> g(up_mutex);
		for (auto &w : upstream)
			if (w.lock() == up)
				return;
		upstream.push_back(up);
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
		}
	}
	void emit(size_t channels, uint32_t rate);

	std::mutex up_mutex;
	std::vector<std::weak_ptr<Bus>> upstream;
	void output(obs_source_t *out, size_t channels, uint32_t rate, size_t frames, uint64_t block_ts);

	std::mutex mutex;      // timeline + send table
	std::mutex emit_mutex; // keeps emitted blocks in order; only ever try-locked
	obs_weak_source_t *ret = nullptr;
	std::map<const void *, SendState> sends;

	/* Timeline in samples: sample k is at base_ts + k / rate. acc[c][0] is sample `emitted`. */
	std::vector<float> acc[MAX_AUDIO_CHANNELS];
	uint64_t base_ts = 0;
	int64_t emitted = 0;
	std::vector<float> out_block[MAX_AUDIO_CHANNELS]; // emit() only, under emit_mutex
	uint64_t dropped_frames = 0;                      // for the log only
	uint64_t last_drop_log = 0;
	uint64_t last_offset_log = 0;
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
		float gain_start, float gain_end)
{
	const uint64_t now = os_gettime_ns();
	{
		std::lock_guard<std::mutex> g(mutex);
		if (!ret)
			return;

		const uint64_t head_ts = base_ts + frames_to_ns((uint64_t)emitted, rate);
		if (base_ts == 0 || ts + MAX_TIMELINE_NS < head_ts || ts > head_ts + MAX_TIMELINE_NS) {
			resetLocked();
			base_ts = ts;
		}

		SendState &s = sends[key];
		int64_t start = ns_to_samples((int64_t)(ts - base_ts), rate) + s.offset; // ts >= base_ts - 1 s
		if (start < emitted && s.written_end >= 0) {
			/* arrived after the bus emitted this time: move this send later (once) rather than
			 * lose its audio, with a little reserve so jitter does not trigger it again */
			const int64_t reserve = clocked() ? (int64_t)(rate / 1000) : 256; /* 1 ms on the ASIO clock */
			const int64_t need = emitted - start + std::min<int64_t>((int64_t)audio->frames, reserve);
			const int64_t cap = (int64_t)util_mul_div64(MAX_SEND_OFFSET_NS, rate, 1000000000ULL);
			if (s.offset + need <= cap) {
				s.offset += need;
				start += need;
				if (now - last_offset_log >= 1000000000ULL) {
					blog(LOG_INFO, "[audio-bus] '%s': a send arrived late, now placed %.1f ms later",
					     name.c_str(), (double)s.offset * 1000.0 / rate);
					last_offset_log = now;
				}
			}
		}
		const int64_t skip = std::max<int64_t>(0, emitted - start); // still too late: drop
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
	for (int round = 0; round < 4; round++) {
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
				if (s.written_end < 0 || now - s.last_write_wall >= SEND_IDLE_NS)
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
			frames = std::min((size_t)(safe_end - emitted), acc[0].size());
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
struct SendClock {
	std::mutex mutex;
	bool timing_set = false;
	int64_t adjust = 0;
	uint64_t next_ts = 0;
	/* memo of the last block: every Send on the same source sees the same block and must get
	 * the identical mapping (re-mapping it would look like a jump to the smoother) */
	uint64_t last_raw = 0;
	uint32_t last_frames = 0;
	uint64_t last_mapped = 0;

	uint64_t map(uint64_t raw_ts, uint32_t frames, uint32_t rate)
	{
		std::lock_guard<std::mutex> g(mutex);
		if (timing_set && raw_ts == last_raw && frames == last_frames)
			return last_mapped;
		uint64_t in_ts = raw_ts;
		const uint64_t now = os_gettime_ns();
		const bool direct = udiff(in_ts, now) < MAX_TS_VAR_NS;
		if (direct) {
			adjust = 0;
			timing_set = true;
		}
		if (!timing_set) {
			adjust = (int64_t)now - (int64_t)in_ts;
			timing_set = true;
		} else if (next_ts) {
			const uint64_t diff = udiff(next_ts, in_ts);
			if (diff > MAX_TS_VAR_NS && !direct)
				adjust = (int64_t)now - (int64_t)in_ts; // timestamp jump: re-anchor
			else if (diff < TS_SMOOTHING_NS)
				in_ts = next_ts;
		}
		next_ts = in_ts + frames_to_ns(frames, rate);
		last_raw = raw_ts;
		last_frames = frames;
		last_mapped = (uint64_t)((int64_t)in_ts + adjust);
		return last_mapped;
	}
};

/* One clock per source, shared by all of its Send filters, so they are anchored once - at the
 * same instant - no matter how long the sends earlier in the chain take on their first block. */
static std::mutex g_clocks_mutex;
static std::map<const obs_source_t *, std::weak_ptr<SendClock>> g_clocks;

static std::shared_ptr<SendClock> clock_for(const obs_source_t *parent)
{
	std::lock_guard<std::mutex> g(g_clocks_mutex);
	for (auto it = g_clocks.begin(); it != g_clocks.end();) // drop clocks of removed sources
		it = it->second.expired() ? g_clocks.erase(it) : std::next(it);
	auto &w = g_clocks[parent];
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

struct bus_send {
	obs_source_t *filter;
	std::shared_ptr<Bus> bus;
	std::mutex bus_mutex; // guards `bus` between update (UI) and filter_audio (audio thread)
	float gain = 1.0f;
	bool send_only = false;
	bool post_fader = true;
	float last_gain = -1.0f;          // audio thread only: previous block's effective gain
	std::shared_ptr<SendClock> clock; // audio thread only: shared with the source's other sends
	const obs_source_t *clock_parent = nullptr;
	/* While the filter is disabled libobs stops calling filter_audio. A capture callback on the
	 * parent (runs after the filter chain, on the same thread) then keeps writing silence, so
	 * the bus neither stalls waiting for this send nor stops: a reverb/delay on the Return
	 * rings out, and nothing stale is left in it when the send is turned on again.
	 * Decided by the enabled flag, never by matching timestamps: filters after this one (noise
	 * suppression...) shift timestamps and re-chunk blocks. */
	std::mutex cb_mutex;                            // attach / detach (UI or audio thread)
	std::atomic<obs_source_t *> cb_parent{nullptr}; // parent the callback is attached to
	obs_weak_source_t *cb_weak = nullptr;           // its weak ref (the parent may die first)
	std::atomic<uint64_t> filter_run_ns{0};         // when filter_audio last ran
	uint64_t next_ts = 0;                           // audio thread: end of the last block written
};

static const char *send_name(void *)
{
	return obs_module_text("Send");
}

static void send_update(void *data, obs_data_t *settings)
{
	auto *s = static_cast<bus_send *>(data);
	std::string name = clean_bus_name(obs_data_get_string(settings, S_BUS));
	const double db = obs_data_get_double(settings, S_LEVEL);
	s->gain = db <= -60.0 ? 0.0f : (float)std::pow(10.0, db / 20.0);
	s->send_only = obs_data_get_bool(settings, S_SEND_ONLY);
	s->post_fader = obs_data_get_bool(settings, S_POST_FADER);

	std::lock_guard<std::mutex> g(s->bus_mutex);
	if (s->bus && s->bus->name == name)
		return;
	if (s->bus)
		s->bus->removeSend(s);
	s->bus = name.empty() ? nullptr : get_bus(name);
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
		if (s->bus)
			s->bus->removeSend(s);
	}
	delete s;
}

/* The bus this send writes to on the audio thread (null: none, or it would feed back). */
static std::shared_ptr<Bus> send_target_bus(bus_send *s, obs_source_t *parent)
{
	std::shared_ptr<Bus> bus;
	{
		std::unique_lock<std::mutex> g(s->bus_mutex, std::try_to_lock);
		if (g.owns_lock())
			bus = s->bus;
	}
	/* a Bus Return sending into its own bus would feed back on itself: ignore it; into another
	 * bus: that bus is downstream of the Return's (ASIO clock ticks upstream first) */
	if (bus && parent && strcmp(obs_source_get_unversioned_id(parent), "audio_bus_return") == 0) {
		auto *r = static_cast<bus_return *>(obs_obj_get_data(parent));
		std::shared_ptr<Bus> up = r ? std::atomic_load(&r->bus) : nullptr;
		if (up == bus)
			bus = nullptr;
		else if (up)
			bus->noteUpstream(up);
	}
	return bus;
}

static uint64_t send_map_ts(bus_send *s, obs_source_t *parent, uint64_t raw_ts, uint32_t frames, uint32_t rate)
{
	if (!s->clock || s->clock_parent != parent) {
		s->clock = clock_for(parent);
		s->clock_parent = parent;
	}
	return s->clock->map(raw_ts, frames, rate);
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
	bus->write(s, ts, &a, channels, info->samples_per_sec, have_data ? start : 0.0f, 0.0f);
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
	send_attach(static_cast<bus_send *>(data), parent);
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
	std::shared_ptr<Bus> bus = send_target_bus(s, parent);
	/* Post-fader: follow the parent source's volume fader and mute, like a DAW post-fader send. */
	float target = s->gain;
	if (s->post_fader) {
		if (parent)
			target *= obs_source_muted(parent) ? 0.0f : obs_source_get_volume(parent);
	}
	const float start = s->last_gain < 0.0f ? target : s->last_gain;
	s->last_gain = target;

	/* Always write, even when muted / at zero level: a send that stops writing makes the bus
	 * wait for it (up to SEND_IDLE_NS) before it notices, which stalls the whole bus and adds
	 * that much delay to everything downstream. Writing silence keeps the timeline flowing. */
	if (bus)
		bus->write(s, ts, audio, channels, info->samples_per_sec, start, target);

	if (s->send_only && parent) {
		if (!(obs_source_get_output_flags(parent) & OBS_SOURCE_COMPOSITE)) {
			/* out of the mix only: monitoring, direct monitoring and the filters after this
			 * one still get the sound (a reverb return can be monitored) */
			obs_source_set_audio_send_only_block(parent);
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
	obs_data_set_default_string(settings, S_BUS, "FX 1");
	obs_data_set_default_double(settings, S_LEVEL, 0.0);
	obs_data_set_default_bool(settings, S_SEND_ONLY, false);
	obs_data_set_default_bool(settings, S_POST_FADER, true);
}

static bool add_return_names(void *param, obs_source_t *src)
{
	auto *list = static_cast<obs_property_t *>(param);
	if (strcmp(obs_source_get_unversioned_id(src), "audio_bus_return") == 0) {
		obs_data_t *st = obs_source_get_settings(src);
		std::string bus = clean_bus_name(obs_data_get_string(st, S_BUS));
		obs_data_release(st);
		if (!bus.empty() && obs_property_list_item_count(list) < 256) {
			/* editable combo boxes store the visible text, so the label must be the bus name */
			bool dup = false;
			for (size_t i = 0; i < obs_property_list_item_count(list); i++)
				dup = dup || bus == obs_property_list_item_string(list, i);
			if (!dup)
				obs_property_list_add_string(list, bus.c_str(), bus.c_str());
		}
	}
	return true;
}

static std::string send_status(bus_send *s)
{
	std::shared_ptr<Bus> bus;
	{
		std::lock_guard<std::mutex> g(s->bus_mutex);
		bus = s->bus;
	}
	if (!bus)
		return obs_module_text("StatusNoName");
	const std::string ret = bus->returnName();
	if (ret.empty())
		return std::string(obs_module_text("StatusNoReturn")) + " (\"" + bus->name + "\")";
	std::string text = std::string(obs_module_text("StatusConnected")) + ": \"" + ret + "\"";
	if (s->gain <= 0.0f)
		text += "  -  " + std::string(obs_module_text("StatusLevelOff"));
	else if (!bus->recentlyActive())
		text += "  -  " + std::string(obs_module_text("StatusNoSignal"));
	return text;
}

static bool send_refresh_status(void *data, obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	auto *s = static_cast<bus_send *>(data);
	if (!s)
		return false;
	send_update(s, settings); /* apply the edited name first so the status matches it */
	obs_property_set_description(obs_properties_get(props, "status"), send_status(s).c_str());
	return true;
}

static obs_properties_t *send_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	obs_property_t *list = obs_properties_add_list(props, S_BUS, obs_module_text("BusName"),
						       OBS_COMBO_TYPE_EDITABLE, OBS_COMBO_FORMAT_STRING);
	obs_enum_sources(add_return_names, list);
	obs_property_set_modified_callback2(list, send_refresh_status, data);

	obs_property_t *status = obs_properties_add_text(
		props, "status", data ? send_status(static_cast<bus_send *>(data)).c_str() : "", OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(status, true);

	obs_property_t *lvl =
		obs_properties_add_float_slider(props, S_LEVEL, obs_module_text("SendLevel"), -60.0, 6.0, 0.1);
	obs_property_float_set_suffix(lvl, " dB");
	obs_properties_add_bool(props, S_SEND_ONLY, obs_module_text("SendOnly"));
	obs_properties_add_bool(props, S_POST_FADER, obs_module_text("PostFader"));
	obs_property_t *info = obs_properties_add_text(props, "info", obs_module_text("SendInfo"), OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(info, true);
	return props;
}

/* ------------------------------------------------------------------------------------------ */

/* ASIO clock tick (obs-asio, driver thread): emit every bus up to end_ts, upstream first */
static void proc_clock_tick(void *, calldata_t *cd)
{
	const uint64_t end_ts = (uint64_t)calldata_int(cd, "end_ts");
	if (!end_ts)
		return;
	if (!g_clock_tick_ns.load())
		blog(LOG_INFO, "[audio-bus] buses follow the ASIO clock");
	g_clock_tick_ns = os_gettime_ns();
	std::vector<std::pair<int, std::shared_ptr<Bus>>> list;
	{
		std::lock_guard<std::mutex> g(g_buses_mutex);
		for (auto &[name, b] : g_buses)
			list.emplace_back(0, b);
	}
	for (auto &e : list)
		e.first = e.second->rank();
	std::stable_sort(list.begin(), list.end(), [](auto &a, auto &b) { return a.first < b.first; });
	const uint32_t rate = audio_output_get_sample_rate(obs_get_audio());
	const size_t channels = audio_output_get_channels(obs_get_audio());
	for (auto &e : list)
		e.second->tick(end_ts, channels, rate);
}

bool obs_module_load(void)
{
	proc_handler_add(obs_get_proc_handler(), "void audio_bus_clock_tick(int end_ts)", proc_clock_tick, nullptr);
	struct obs_source_info ret = {};
	ret.id = "audio_bus_return";
	ret.type = OBS_SOURCE_TYPE_INPUT;
	ret.output_flags = OBS_SOURCE_AUDIO;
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
	obs_register_source(&send);
	return true;
}

void obs_module_unload(void)
{
	std::lock_guard<std::mutex> g(g_buses_mutex);
	g_buses.clear();
}
