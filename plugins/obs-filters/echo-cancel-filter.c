/******************************************************************************
    Echo canceller: removes what the speakers play from the microphone.

    The reference is captured from the output device itself (loopback of the
    device the speakers are on: by default OBS's monitoring device), so it is
    exactly what the room hears - PC sound, MR, Discord, everything. The
    SpeexDSP adaptive echo canceller (MDF) subtracts its echo from the
    microphone, and a residual echo suppressor cleans up what is left.

    Alignment: both streams carry OBS timestamps. For each 10 ms microphone
    frame, the reference from the same moment (plus a small look-ahead) is
    used, so the echo always comes after the reference, inside the
    canceller's tail. The microphone waits (at most 50 ms) for that part of
    the reference to arrive; the delay is constant and the timestamps are
    corrected, so audio and video stay in sync.

    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include <obs-module.h>
#include <util/threading.h>
#include <util/platform.h>
#include <util/deque.h>
#include <util/bmem.h>
#include <util/dstr.h>
#include <speex/speex_echo.h>
#include <speex/speex_preprocess.h>
#include <math.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#define OUTPUT_CAPTURE_ID "wasapi_output_capture"
#elif defined(__APPLE__)
#define OUTPUT_CAPTURE_ID "coreaudio_output_capture"
#else
#define OUTPUT_CAPTURE_ID "pulse_output_capture"
#endif

#define S_REF "reference_device"
#define S_TAIL "tail_ms"
#define S_SUPPRESS "suppress_db"
#define REF_MONITORING "__monitoring__"

#define RING_BITS 17 /* 131072 samples: 2.7 s at 48 kHz */
#define RING_SIZE (1u << RING_BITS)
#define LOOKAHEAD_MS 10 /* reference read this much ahead of the microphone: tolerates timestamp jitter */
#define WAIT_MS 50      /* the microphone waits at most this long for the reference */
#define PREFILL_MS 60   /* constant output delay (covers the wait) */

#define do_log(level, format, ...) \
	blog(level, "[echo cancel: '%s'] " format, obs_source_get_name(ec->context), ##__VA_ARGS__)

struct echo_data {
	obs_source_t *context;
	uint32_t rate;
	size_t frame; /* samples per 10 ms */

	/* reference (loopback) */
	pthread_mutex_t ref_mutex;
	float *ring;
	uint64_t written;   /* samples written in total */
	uint64_t anchor_ts; /* timestamp of sample number anchor_n */
	uint64_t anchor_n;
	bool anchored;
	pthread_mutex_t attach_mutex; /* ref_attach runs from update (UI) and the tick (graphics) */
	obs_source_t *ref_source;
	char *ref_setting;  /* as chosen in the properties */
	char *ref_device;   /* resolved device id in use */

	/* canceller (filter thread) */
	pthread_mutex_t ec_mutex; /* guards the speex states against update() */
	SpeexEchoState *echo;
	SpeexPreprocessState *pre;
	int tail_ms, suppress_db;
	struct deque in_fifo;  /* mono float microphone samples waiting for a full frame */
	struct deque out_fifo; /* mono float processed samples */
	uint64_t in_ts;        /* timestamp of the first sample in in_fifo */
	bool in_ts_set;
	spx_int16_t *mic16, *ref16, *out16;
	float *tmp;
	float *out_planes[MAX_AUDIO_CHANNELS];
	size_t out_cap;
	struct obs_audio_data out_audio;
	float last_check;
	volatile bool attach_queued;
	bool warned_missing;
};

static const char *ec_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("EchoCancel");
}

/* ---- reference ------------------------------------------------------------------------ */

/* nanoseconds for `n` samples, without overflowing on long uptimes */
static inline uint64_t samples_to_ns(uint64_t n, uint32_t rate)
{
	return n / rate * 1000000000ULL + n % rate * 1000000000ULL / rate;
}

static void ref_audio(void *param, obs_source_t *source, const struct audio_data *audio, bool muted)
{
	UNUSED_PARAMETER(source);
	struct echo_data *ec = param;
	if (!audio || !audio->frames)
		return;
	const float *l = (const float *)audio->data[0];
	const float *r = audio->data[1] ? (const float *)audio->data[1] : l;
	if (!l)
		return;

	pthread_mutex_lock(&ec->ref_mutex);
	const uint64_t ns_per = 1000000000ULL;
	if (ec->anchored) {
		/* where this packet should start, by the samples already written */
		const uint64_t expect = ec->anchor_ts + samples_to_ns(ec->written - ec->anchor_n, ec->rate);
		const int64_t diff = (int64_t)audio->timestamp - (int64_t)expect;
		if (diff > 20000000 && diff < 1000000000) {
			/* the output was silent for a while (loopback sends nothing then): fill the gap */
			uint64_t gap = (uint64_t)diff * ec->rate / ns_per;
			for (uint64_t i = 0; i < gap; i++)
				ec->ring[(ec->written++) & (RING_SIZE - 1)] = 0.0f;
		} else if (diff > 20000000 || diff < -20000000) {
			ec->anchored = false;
		}
	}
	if (!ec->anchored) {
		ec->anchor_ts = audio->timestamp;
		ec->anchor_n = ec->written;
		ec->anchored = true;
	}
	for (uint32_t i = 0; i < audio->frames; i++)
		ec->ring[(ec->written++) & (RING_SIZE - 1)] = muted ? 0.0f : 0.5f * (l[i] + r[i]);
	pthread_mutex_unlock(&ec->ref_mutex);
}

/* end of the reference received so far (timestamp); 0 = none */
static uint64_t ref_end(struct echo_data *ec)
{
	pthread_mutex_lock(&ec->ref_mutex);
	const uint64_t end = ec->anchored ? ec->anchor_ts + samples_to_ns(ec->written - ec->anchor_n, ec->rate)
					  : 0;
	pthread_mutex_unlock(&ec->ref_mutex);
	return end;
}

/* Reference samples for the microphone frame starting at `ts` (plus the look-ahead). */
static void ref_read(struct echo_data *ec, uint64_t ts, float *dst, size_t n)
{
	memset(dst, 0, n * sizeof(float));
	pthread_mutex_lock(&ec->ref_mutex);
	if (ec->anchored) {
		const int64_t rel = (int64_t)ts - (int64_t)ec->anchor_ts + (int64_t)LOOKAHEAD_MS * 1000000;
		/* split into whole seconds and the rest: rel * rate would overflow after ~2 days */
		const int64_t sec = rel / 1000000000, rest = rel % 1000000000;
		const int64_t start = (int64_t)ec->anchor_n + sec * (int64_t)ec->rate + rest * (int64_t)ec->rate / 1000000000;
		for (size_t i = 0; i < n; i++) {
			const int64_t k = start + (int64_t)i;
			if (k >= 0 && (uint64_t)k < ec->written && ec->written - (uint64_t)k < RING_SIZE)
				dst[i] = ec->ring[(uint64_t)k & (RING_SIZE - 1)];
		}
	}
	pthread_mutex_unlock(&ec->ref_mutex);
}

static char *resolve_device(const char *setting)
{
	if (!setting || !*setting || strcmp(setting, REF_MONITORING) == 0) {
		char *id = obs_get_audio_monitoring_device_id_copy();
		if (id && *id)
			return id;
		bfree(id);
		return bstrdup("default");
	}
	return bstrdup(setting);
}

/* (Re)creates the loopback capture of the output device. Not called from audio threads. */
static void ref_attach_locked(struct echo_data *ec);
static void ref_attach(struct echo_data *ec)
{
	pthread_mutex_lock(&ec->attach_mutex);
	ref_attach_locked(ec);
	pthread_mutex_unlock(&ec->attach_mutex);
}

static void ref_attach_locked(struct echo_data *ec)
{
	char *dev = resolve_device(ec->ref_setting);
	if (ec->ref_source && ec->ref_device && strcmp(dev, ec->ref_device) == 0 && !obs_source_removed(ec->ref_source)) {
		bfree(dev);
		return;
	}
	if (ec->ref_source) {
		obs_source_remove_audio_capture_callback(ec->ref_source, ref_audio, ec);
		obs_source_release(ec->ref_source);
		ec->ref_source = NULL;
	}
	bfree(ec->ref_device);
	ec->ref_device = dev;

	if (strncmp(dev, "source:", 7) == 0) {
		/* the reference is an OBS source (e.g. the MR player) instead of an output device */
		ec->ref_source = obs_get_source_by_name(dev + 7);
		if (ec->ref_source) {
			pthread_mutex_lock(&ec->ref_mutex);
			ec->anchored = false;
			pthread_mutex_unlock(&ec->ref_mutex);
			obs_source_add_audio_capture_callback(ec->ref_source, ref_audio, ec);
			do_log(LOG_INFO, "reference: source '%s'", dev + 7);
			ec->warned_missing = false;
		} else if (!ec->warned_missing) {
			/* retried every second; said once */
			do_log(LOG_WARNING, "reference source '%s' not found (yet)", dev + 7);
			ec->warned_missing = true;
		}
		return;
	}

	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "device_id", dev);
	obs_data_set_bool(s, "use_device_timing", false); /* same clock as the microphone */
	ec->ref_source = obs_source_create_private(OUTPUT_CAPTURE_ID, "echo-cancel reference", s);
	obs_data_release(s);
	if (ec->ref_source) {
		pthread_mutex_lock(&ec->ref_mutex);
		ec->anchored = false;
		pthread_mutex_unlock(&ec->ref_mutex);
		obs_source_add_audio_capture_callback(ec->ref_source, ref_audio, ec);
		do_log(LOG_INFO, "reference: what device '%s' plays", dev);
	} else {
		do_log(LOG_WARNING, "could not capture the output device '%s'", dev);
	}
}

/* UI thread: (re)attach the reference. Holds a reference of the filter, so it is alive. */
static void ec_attach_task(void *param)
{
	obs_weak_source_t *weak = param;
	obs_source_t *filter = obs_weak_source_get_source(weak);
	obs_weak_source_release(weak);
	if (!filter)
		return;
	struct echo_data *ec = obs_obj_get_data(filter);
	if (ec) {
		ref_attach(ec);
		os_atomic_set_bool(&ec->attach_queued, false);
	}
	obs_source_release(filter);
}

/* Once a second (graphics thread): follow the monitoring device, and find a reference source
 * that did not exist yet when the filter was loaded (or was removed). The work itself is done
 * on the UI thread - creating or stopping a capture here would stall rendering. */
static void ec_tick(void *data, float seconds)
{
	struct echo_data *ec = data;
	ec->last_check += seconds;
	if (ec->last_check < 1.0f)
		return;
	ec->last_check = 0.0f;

	bool needed = false;
	/* a settings change is attaching right now (it may be opening a device): next second */
	if (pthread_mutex_trylock(&ec->attach_mutex) != 0)
		return;
	const char *set = ec->ref_setting;
	if (!set || strcmp(set, REF_MONITORING) == 0) {
		char *dev = resolve_device(set);
		needed = !ec->ref_source || !ec->ref_device || strcmp(dev, ec->ref_device) != 0;
		bfree(dev);
	} else if (strncmp(set, "source:", 7) == 0) {
		needed = !ec->ref_source || obs_source_removed(ec->ref_source);
	}
	pthread_mutex_unlock(&ec->attach_mutex);

	if (needed && !os_atomic_set_bool(&ec->attach_queued, true))
		obs_queue_task(OBS_TASK_UI, ec_attach_task, obs_source_get_weak_source(ec->context), false);
}

/* ---- canceller ------------------------------------------------------------------------ */

static void ec_free_states(struct echo_data *ec)
{
	if (ec->pre)
		speex_preprocess_state_destroy(ec->pre);
	if (ec->echo)
		speex_echo_state_destroy(ec->echo);
	ec->pre = NULL;
	ec->echo = NULL;
}

static void ec_update(void *data, obs_data_t *settings)
{
	struct echo_data *ec = data;
	const int tail = (int)obs_data_get_int(settings, S_TAIL);
	const int sup = (int)obs_data_get_int(settings, S_SUPPRESS);

	pthread_mutex_lock(&ec->ec_mutex);
	if (!ec->echo || tail != ec->tail_ms) {
		ec_free_states(ec);
		ec->tail_ms = tail;
		const int tail_samples = (int)((uint64_t)ec->rate * (uint64_t)(tail + LOOKAHEAD_MS) / 1000);
		ec->echo = speex_echo_state_init((int)ec->frame, tail_samples);
		int rate = (int)ec->rate;
		speex_echo_ctl(ec->echo, SPEEX_ECHO_SET_SAMPLING_RATE, &rate);
		ec->pre = speex_preprocess_state_init((int)ec->frame, rate);
		int off = 0, on = 1, noise_db = -3;
		/* the residual echo suppressor only works with the denoiser on: keep that one gentle */
		speex_preprocess_ctl(ec->pre, SPEEX_PREPROCESS_SET_DENOISE, &on);
		speex_preprocess_ctl(ec->pre, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &noise_db);
		speex_preprocess_ctl(ec->pre, SPEEX_PREPROCESS_SET_AGC, &off);
		speex_preprocess_ctl(ec->pre, SPEEX_PREPROCESS_SET_DEREVERB, &off);
		speex_preprocess_ctl(ec->pre, SPEEX_PREPROCESS_SET_ECHO_STATE, ec->echo);
	}
	ec->suppress_db = sup;
	int s = -sup, active = -(sup * 3 / 8);
	speex_preprocess_ctl(ec->pre, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS, &s);
	speex_preprocess_ctl(ec->pre, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS_ACTIVE, &active);
	pthread_mutex_unlock(&ec->ec_mutex);

	const char *ref = obs_data_get_string(settings, S_REF);
	pthread_mutex_lock(&ec->attach_mutex);
	if (!ec->ref_setting || strcmp(ec->ref_setting, ref) != 0) {
		ec->warned_missing = false;
		bfree(ec->ref_setting);
		ec->ref_setting = bstrdup(ref);
		ref_attach_locked(ec);
	}
	pthread_mutex_unlock(&ec->attach_mutex);
}

static void *ec_create(obs_data_t *settings, obs_source_t *filter)
{
	struct echo_data *ec = bzalloc(sizeof(*ec));
	ec->context = filter;
	ec->rate = audio_output_get_sample_rate(obs_get_audio());
	ec->frame = ec->rate / 100;
	pthread_mutex_init(&ec->ref_mutex, NULL);
	pthread_mutex_init(&ec->ec_mutex, NULL);
	pthread_mutex_init(&ec->attach_mutex, NULL);
	ec->ring = bzalloc(RING_SIZE * sizeof(float));
	ec->mic16 = bzalloc(ec->frame * sizeof(spx_int16_t));
	ec->ref16 = bzalloc(ec->frame * sizeof(spx_int16_t));
	ec->out16 = bzalloc(ec->frame * sizeof(spx_int16_t));
	ec->tmp = bzalloc(ec->frame * sizeof(float));
	/* constant delay that covers the wait for the reference (timestamps are corrected) */
	const size_t prefill = (size_t)ec->rate * PREFILL_MS / 1000;
	float *zero = bzalloc(prefill * sizeof(float));
	deque_push_back(&ec->out_fifo, zero, prefill * sizeof(float));
	bfree(zero);
	ec_update(ec, settings);
	obs_add_tick_callback(ec_tick, ec);
	return ec;
}

static void ec_destroy(void *data)
{
	struct echo_data *ec = data;
	obs_remove_tick_callback(ec_tick, ec);
	if (ec->ref_source) {
		obs_source_remove_audio_capture_callback(ec->ref_source, ref_audio, ec);
		obs_source_release(ec->ref_source);
	}
	ec_free_states(ec);
	pthread_mutex_destroy(&ec->ref_mutex);
	pthread_mutex_destroy(&ec->ec_mutex);
	pthread_mutex_destroy(&ec->attach_mutex);
	deque_free(&ec->in_fifo);
	deque_free(&ec->out_fifo);
	for (size_t c = 0; c < MAX_AUDIO_CHANNELS; c++)
		bfree(ec->out_planes[c]);
	bfree(ec->ring);
	bfree(ec->mic16);
	bfree(ec->ref16);
	bfree(ec->out16);
	bfree(ec->tmp);
	bfree(ec->ref_setting);
	bfree(ec->ref_device);
	bfree(ec);
}

static inline spx_int16_t to16(float v)
{
	v *= 32767.0f;
	return (spx_int16_t)(v > 32767.0f ? 32767 : (v < -32768.0f ? -32768 : lrintf(v)));
}

static struct obs_audio_data *ec_filter_audio(void *data, struct obs_audio_data *audio)
{
	struct echo_data *ec = data;
	const size_t channels = audio_output_get_channels(obs_get_audio());
	const size_t n = audio->frames;
	const size_t fb = ec->frame * sizeof(float);
	const uint64_t frame_ns = (uint64_t)ec->frame * 1000000000ULL / ec->rate;

	/* microphone, mono */
	const float *l = (const float *)audio->data[0];
	if (!l)
		return audio;
	const float *r = channels > 1 && audio->data[1] ? (const float *)audio->data[1] : l;
	const uint64_t queued_ns = (uint64_t)(ec->in_fifo.size / sizeof(float)) * 1000000000ULL / ec->rate;
	const uint64_t expect = ec->in_ts + queued_ns;
	const uint64_t drift = audio->timestamp > expect ? audio->timestamp - expect : expect - audio->timestamp;
	if (ec->in_ts_set && drift > 20000000ULL) {
		/* a gap (filter re-enabled, timestamps jumped): start over, aligned again */
		deque_free(&ec->in_fifo);
		deque_free(&ec->out_fifo);
		const size_t prefill = (size_t)ec->rate * PREFILL_MS / 1000;
		float *zero = bzalloc(prefill * sizeof(float));
		deque_push_back(&ec->out_fifo, zero, prefill * sizeof(float));
		bfree(zero);
		ec->in_ts_set = false;
	}
	if (!ec->in_ts_set || ec->in_fifo.size == 0) {
		ec->in_ts = audio->timestamp - (uint64_t)(ec->in_fifo.size / sizeof(float)) * 1000000000ULL / ec->rate;
		ec->in_ts_set = true;
	}
	if (l == r) {
		deque_push_back(&ec->in_fifo, l, n * sizeof(float));
	} else {
		/* downmix in small blocks: one deque push per block, not one per sample */
		float mono[256];
		for (size_t i = 0; i < n;) {
			const size_t m = n - i < 256 ? n - i : 256;
			for (size_t k = 0; k < m; k++)
				mono[k] = 0.5f * (l[i + k] + r[i + k]);
			deque_push_back(&ec->in_fifo, mono, m * sizeof(float));
			i += m;
		}
	}

	const uint64_t wait_bytes = (uint64_t)ec->rate * WAIT_MS / 1000 * sizeof(float);
	pthread_mutex_lock(&ec->ec_mutex);
	while (ec->in_fifo.size >= fb) {
		/* the reference for this frame must have arrived (it comes in its own packets, a little
		 * after the microphone) - unless there is none, or we waited long enough */
		const uint64_t need = ec->in_ts + (uint64_t)LOOKAHEAD_MS * 1000000ULL + frame_ns;
		const uint64_t have = ref_end(ec);
		if (have && have < need && ec->in_fifo.size < wait_bytes)
			break;
		deque_pop_front(&ec->in_fifo, ec->tmp, fb);
		for (size_t i = 0; i < ec->frame; i++)
			ec->mic16[i] = to16(ec->tmp[i]);
		ref_read(ec, ec->in_ts, ec->tmp, ec->frame);
		for (size_t i = 0; i < ec->frame; i++)
			ec->ref16[i] = to16(ec->tmp[i]);
		speex_echo_cancellation(ec->echo, ec->mic16, ec->ref16, ec->out16);
		speex_preprocess_run(ec->pre, ec->out16);
		for (size_t i = 0; i < ec->frame; i++)
			ec->tmp[i] = (float)ec->out16[i] / 32768.0f;
		deque_push_back(&ec->out_fifo, ec->tmp, fb);
		ec->in_ts += frame_ns;
	}
	pthread_mutex_unlock(&ec->ec_mutex);

	/* hand back as many samples as came in (the queue holds one frame in advance) */
	if (ec->out_cap < n) {
		for (size_t c = 0; c < MAX_AUDIO_CHANNELS; c++)
			ec->out_planes[c] = brealloc(ec->out_planes[c], n * sizeof(float));
		ec->out_cap = n;
	}
	const size_t avail = ec->out_fifo.size / sizeof(float);
	const size_t take = avail < n ? avail : n;
	memset(ec->out_planes[0], 0, (n - take) * sizeof(float));
	deque_pop_front(&ec->out_fifo, ec->out_planes[0] + (n - take), take * sizeof(float));
	for (size_t c = 1; c < channels; c++)
		memcpy(ec->out_planes[c], ec->out_planes[0], n * sizeof(float));

	ec->out_audio = *audio;
	for (size_t c = 0; c < MAX_AV_PLANES; c++)
		ec->out_audio.data[c] = c < channels && audio->data[c] ? (uint8_t *)ec->out_planes[c] : NULL;
	ec->out_audio.frames = (uint32_t)n;
	/* the output is late by the prefill: give it its true time so audio and video stay in sync
	 * (measured in OBS with clock-stamped sources: within ~6 ms, well under what can be seen) */
	const uint64_t late = (uint64_t)PREFILL_MS * 1000000ULL;
	if (ec->out_audio.timestamp > late)
		ec->out_audio.timestamp -= late;
	return &ec->out_audio;
}

static void ec_defaults(obs_data_t *s)
{
	obs_data_set_default_string(s, S_REF, REF_MONITORING);
	obs_data_set_default_int(s, S_TAIL, 200);
	obs_data_set_default_int(s, S_SUPPRESS, 40);
}

static bool add_audio_source(void *param, obs_source_t *src)
{
	obs_property_t *list = param;
	if (!(obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO))
		return true;
	const char *name = obs_source_get_name(src);
	struct dstr label = {0}, value = {0};
	dstr_printf(&label, "%s %s", obs_module_text("EchoCancel.Reference.Source"), name);
	dstr_printf(&value, "source:%s", name);
	obs_property_list_add_string(list, label.array, value.array);
	dstr_free(&label);
	dstr_free(&value);
	return true;
}

static obs_properties_t *ec_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();

	obs_property_t *p = obs_properties_add_list(props, S_REF, obs_module_text("EchoCancel.Reference"),
						    OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("EchoCancel.Reference.Monitoring"), REF_MONITORING);
	/* the output devices, as the output capture source lists them */
	obs_properties_t *dp = obs_get_source_properties(OUTPUT_CAPTURE_ID);
	if (dp) {
		obs_property_t *devs = obs_properties_get(dp, "device_id");
		if (devs) {
			const size_t count = obs_property_list_item_count(devs);
			for (size_t i = 0; i < count; i++)
				obs_property_list_add_string(p, obs_property_list_item_name(devs, i),
							     obs_property_list_item_string(devs, i));
		}
		obs_properties_destroy(dp);
	}
	obs_enum_sources(add_audio_source, p); /* or one OBS source (only what it plays is removed) */
	obs_property_set_long_description(p, obs_module_text("EchoCancel.Reference.Description"));

	p = obs_properties_add_int_slider(props, S_TAIL, obs_module_text("EchoCancel.Tail"), 50, 500, 10);
	obs_property_int_set_suffix(p, " ms");
	obs_property_set_long_description(p, obs_module_text("EchoCancel.Tail.Description"));

	p = obs_properties_add_int_slider(props, S_SUPPRESS, obs_module_text("EchoCancel.Suppress"), 0, 60, 1);
	obs_property_int_set_suffix(p, " dB");
	obs_property_set_long_description(p, obs_module_text("EchoCancel.Suppress.Description"));

	obs_properties_add_text(props, "info", obs_module_text("EchoCancel.Info"), OBS_TEXT_INFO);
	return props;
}

struct obs_source_info echo_cancel_filter = {
	.id = "echo_cancel_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_AUDIO,
	.get_name = ec_name,
	.create = ec_create,
	.destroy = ec_destroy,
	.update = ec_update,
	.filter_audio = ec_filter_audio,
	.get_defaults = ec_defaults,
	.get_properties = ec_properties,
};
