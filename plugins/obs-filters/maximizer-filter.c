/*
 * Maximizer: a free brickwall limiter / loudness maximizer for OBS.
 *
 * Workflow follows the classic "threshold + output ceiling" maximizer
 * design popularised by freeware such as the W1 Limiter:
 *
 *   - Threshold: the signal is amplified by -threshold dB, so peaks that
 *     reached the threshold now reach the ceiling (automatic makeup gain).
 *   - Output ceiling: the absolute maximum output peak level.
 *   - Release: how quickly gain reduction recovers.
 *
 * In addition, it borrows ideas from other free limiters:
 *
 *   - Lookahead (LoudMax / TDR Limiter style): the audio is delayed by a
 *     few milliseconds so gain reduction can ramp in smoothly *before* a
 *     peak arrives instead of distorting it. The gain computer is a
 *     sliding-window minimum followed by a moving average of the same
 *     length, which guarantees the gain has reached its target exactly
 *     when the peak leaves the delay line.
 *   - Auto release (program-dependent release, Limiter No6 / L2 style):
 *     short transient peaks recover fast, sustained gain reduction
 *     recovers slowly, reducing pumping.
 *   - Final safety clip: any residual overshoot (e.g. from floating point
 *     rounding) is hard clipped at the ceiling, so the output never
 *     exceeds it.
 *
 * All channels are linked (one gain for all channels) to keep the stereo
 * image stable.
 */

#include <stdint.h>
#include <inttypes.h>
#include <math.h>
#include <string.h>

#include <obs-module.h>
#include <media-io/audio-math.h>
#include <util/platform.h>
#include <util/threading.h>

/* -------------------------------------------------------- */

#define do_log(level, format, ...) \
	blog(level, "[maximizer: '%s'] " format, obs_source_get_name(md->context), ##__VA_ARGS__)

#define warn(format, ...) do_log(LOG_WARNING, format, ##__VA_ARGS__)
#define info(format, ...) do_log(LOG_INFO, format, ##__VA_ARGS__)

/* -------------------------------------------------------- */

/* clang-format off */

#define S_THRESHOLD                     "threshold"
#define S_CEILING                       "ceiling"
#define S_RELEASE_TIME                  "release_time"
#define S_AUTO_RELEASE                  "auto_release"
#define S_LOOKAHEAD                     "lookahead"

#define MT_ obs_module_text
#define TEXT_NAME                       MT_("Maximizer")
#define TEXT_THRESHOLD                  MT_("Maximizer.Threshold")
#define TEXT_CEILING                    MT_("Maximizer.Ceiling")
#define TEXT_RELEASE_TIME               MT_("Maximizer.ReleaseTime")
#define TEXT_AUTO_RELEASE               MT_("Maximizer.AutoRelease")
#define TEXT_LOOKAHEAD                  MT_("Maximizer.Lookahead")
#define TEXT_LOOKAHEAD_DESC             MT_("Maximizer.Lookahead.Description")

#define MIN_THRESHOLD_DB                -30.0
#define MAX_THRESHOLD_DB                0.0
#define MIN_CEILING_DB                  -30.0
#define MAX_CEILING_DB                  0.0
#define MIN_RELEASE_MS                  1
#define MAX_RELEASE_MS                  1000
#define MIN_LOOKAHEAD_MS                0.0
#define MAX_LOOKAHEAD_MS                10.0

#define DEFAULT_THRESHOLD_DB            -6.0
#define DEFAULT_CEILING_DB              -1.0
#define DEFAULT_RELEASE_MS              50
#define DEFAULT_LOOKAHEAD_MS            2.0

/* auto release: fast stage = release * FAST, slow stage = release * SLOW */
#define AUTO_RELEASE_FAST_SCALE         0.3f
#define AUTO_RELEASE_SLOW_SCALE         3.0f
/* time constant of the long-term average gain used by auto release */
#define AUTO_RELEASE_AVG_MS             400.0f
/* ~3 dB below the long-term average counts as a pure transient */
#define AUTO_RELEASE_TRANSIENT_RATIO    0.70794578f

/* clang-format on */

/* -------------------------------------------------------- */

struct maximizer_params {
	float input_gain; /* linear, = db_to_mul(-threshold) */
	float ceiling;    /* linear */
	float release_coef;
	float release_fast_coef;
	float release_slow_coef;
	float avg_coef;
	bool auto_release;
	size_t window; /* lookahead window in samples, >= 1 */
};

struct maximizer_data {
	obs_source_t *context;

	size_t num_channels;
	uint32_t sample_rate;

	/* parameters written by update (UI thread), read by audio thread */
	pthread_mutex_t mutex;
	struct maximizer_params pending;
	bool params_dirty;

	/* parameters owned by the audio thread */
	struct maximizer_params p;

	/* buffers, allocated once for the max window size */
	size_t max_window;
	float *delay[MAX_AUDIO_CHANNELS]; /* audio delay lines */
	size_t delay_pos;

	float *dq_val; /* monotonic deque for sliding minimum */
	uint64_t *dq_idx;
	size_t dq_head;
	size_t dq_count;
	uint64_t sample_index;

	float *avg_buf; /* moving average of the held minimum */
	size_t avg_pos;
	double avg_sum;

	float gain;     /* current (smoothed) gain */
	float avg_gain; /* long-term average gain for auto release */
};

/* -------------------------------------------------------- */

static inline float time_coef(uint32_t sample_rate, float time_ms)
{
	if (time_ms <= 0.0f)
		return 0.0f;
	return (float)exp(-1.0 / ((double)sample_rate * (double)time_ms / 1000.0));
}

static inline size_t lookahead_window(uint32_t sample_rate, double lookahead_ms)
{
	/* window = delay + 1; a window of 1 means no lookahead (zero delay) */
	size_t delay = (size_t)((double)sample_rate * lookahead_ms / 1000.0 + 0.5);
	return delay + 1;
}

static void maximizer_reset_state(struct maximizer_data *md)
{
	const size_t window = md->p.window;

	for (size_t c = 0; c < md->num_channels; c++)
		memset(md->delay[c], 0, md->max_window * sizeof(float));
	md->delay_pos = 0;

	md->dq_head = 0;
	md->dq_count = 0;
	md->sample_index = 0;

	for (size_t i = 0; i < window; i++)
		md->avg_buf[i] = 1.0f;
	md->avg_pos = 0;
	md->avg_sum = (double)window;

	md->gain = 1.0f;
	md->avg_gain = 1.0f;
}

static const char *maximizer_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return TEXT_NAME;
}

static void maximizer_update(void *data, obs_data_t *s)
{
	struct maximizer_data *md = data;
	struct maximizer_params p;

	const double threshold_db = obs_data_get_double(s, S_THRESHOLD);
	double ceiling_db = obs_data_get_double(s, S_CEILING);
	const float release_ms = (float)obs_data_get_int(s, S_RELEASE_TIME);
	double lookahead_ms = obs_data_get_double(s, S_LOOKAHEAD);

	if (ceiling_db > MAX_CEILING_DB)
		ceiling_db = MAX_CEILING_DB;
	if (lookahead_ms < MIN_LOOKAHEAD_MS)
		lookahead_ms = MIN_LOOKAHEAD_MS;
	if (lookahead_ms > MAX_LOOKAHEAD_MS)
		lookahead_ms = MAX_LOOKAHEAD_MS;

	p.input_gain = db_to_mul((float)(threshold_db > 0.0 ? 0.0 : -threshold_db));
	p.ceiling = db_to_mul((float)ceiling_db);
	p.release_coef = time_coef(md->sample_rate, release_ms);
	p.release_fast_coef = time_coef(md->sample_rate, release_ms * AUTO_RELEASE_FAST_SCALE);
	p.release_slow_coef = time_coef(md->sample_rate, release_ms * AUTO_RELEASE_SLOW_SCALE);
	p.avg_coef = time_coef(md->sample_rate, AUTO_RELEASE_AVG_MS);
	p.auto_release = obs_data_get_bool(s, S_AUTO_RELEASE);
	p.window = lookahead_window(md->sample_rate, lookahead_ms);
	if (p.window > md->max_window)
		p.window = md->max_window;

	pthread_mutex_lock(&md->mutex);
	md->pending = p;
	md->params_dirty = true;
	pthread_mutex_unlock(&md->mutex);
}

static void maximizer_destroy(void *data)
{
	struct maximizer_data *md = data;

	for (size_t c = 0; c < MAX_AUDIO_CHANNELS; c++)
		bfree(md->delay[c]);
	bfree(md->dq_val);
	bfree(md->dq_idx);
	bfree(md->avg_buf);
	pthread_mutex_destroy(&md->mutex);
	bfree(md);
}

static void *maximizer_create(obs_data_t *settings, obs_source_t *filter)
{
	struct maximizer_data *md = bzalloc(sizeof(struct maximizer_data));
	md->context = filter;

	if (pthread_mutex_init(&md->mutex, NULL) != 0) {
		bfree(md);
		return NULL;
	}

	md->sample_rate = audio_output_get_sample_rate(obs_get_audio());
	md->num_channels = audio_output_get_channels(obs_get_audio());
	if (md->num_channels > MAX_AUDIO_CHANNELS)
		md->num_channels = MAX_AUDIO_CHANNELS;

	md->max_window = lookahead_window(md->sample_rate, MAX_LOOKAHEAD_MS);

	for (size_t c = 0; c < md->num_channels; c++)
		md->delay[c] = bzalloc(md->max_window * sizeof(float));
	md->dq_val = bzalloc(md->max_window * sizeof(float));
	md->dq_idx = bzalloc(md->max_window * sizeof(uint64_t));
	md->avg_buf = bzalloc(md->max_window * sizeof(float));

	maximizer_update(md, settings);

	/* apply the initial parameters right away */
	md->p = md->pending;
	md->params_dirty = false;
	maximizer_reset_state(md);

	return md;
}

static void apply_pending_params(struct maximizer_data *md)
{
	if (pthread_mutex_trylock(&md->mutex) != 0)
		return; /* try again on the next packet */

	if (md->params_dirty) {
		const size_t old_window = md->p.window;
		md->p = md->pending;
		md->params_dirty = false;

		/* the lookahead length changed: the delay line and gain
		 * computer have to start over */
		if (md->p.window != old_window)
			maximizer_reset_state(md);
	}

	pthread_mutex_unlock(&md->mutex);
}

/* sliding window minimum of the required gain, O(1) amortised per sample */
static inline float sliding_min_push(struct maximizer_data *md, float value)
{
	const size_t cap = md->max_window;
	const uint64_t idx = md->sample_index++;

	/* drop entries from the back that are not smaller than the new one */
	while (md->dq_count > 0) {
		size_t back = (md->dq_head + md->dq_count - 1) % cap;
		if (md->dq_val[back] < value)
			break;
		md->dq_count--;
	}

	size_t pos = (md->dq_head + md->dq_count) % cap;
	md->dq_val[pos] = value;
	md->dq_idx[pos] = idx;
	md->dq_count++;

	/* drop entries from the front that fell out of the window */
	while (md->dq_idx[md->dq_head] + md->p.window <= idx) {
		md->dq_head = (md->dq_head + 1) % cap;
		md->dq_count--;
	}

	return md->dq_val[md->dq_head];
}

static inline float moving_average_push(struct maximizer_data *md, float value)
{
	const size_t window = md->p.window;

	md->avg_sum += (double)value - (double)md->avg_buf[md->avg_pos];
	md->avg_buf[md->avg_pos] = value;
	if (++md->avg_pos >= window) {
		md->avg_pos = 0;

		/* recompute once per cycle to avoid accumulated drift */
		double sum = 0.0;
		for (size_t i = 0; i < window; i++)
			sum += md->avg_buf[i];
		md->avg_sum = sum;
	}

	return (float)(md->avg_sum / (double)window);
}

static inline float release_coefficient(const struct maximizer_data *md)
{
	if (!md->p.auto_release)
		return md->p.release_coef;

	/* how far below the long-term average is the current gain?
	 * far below = short transient -> fast release
	 * close to it = sustained reduction -> slow release */
	float ratio = md->avg_gain > 0.0f ? md->gain / md->avg_gain : 1.0f;
	float t = (1.0f - ratio) / (1.0f - AUTO_RELEASE_TRANSIENT_RATIO);
	if (t < 0.0f)
		t = 0.0f;
	else if (t > 1.0f)
		t = 1.0f;

	return md->p.release_slow_coef + t * (md->p.release_fast_coef - md->p.release_slow_coef);
}

static struct obs_audio_data *maximizer_filter_audio(void *data, struct obs_audio_data *audio)
{
	struct maximizer_data *md = data;
	const uint32_t frames = audio->frames;
	float **samples = (float **)audio->data;

	if (frames == 0)
		return audio;

	apply_pending_params(md);

	const size_t channels = md->num_channels;
	const size_t delay_len = md->p.window - 1;
	const float input_gain = md->p.input_gain;
	const float ceiling = md->p.ceiling;
	const float avg_coef = md->p.avg_coef;

	for (uint32_t i = 0; i < frames; i++) {
		/* 1. detect the linked peak of the amplified input */
		float peak = 0.0f;
		for (size_t c = 0; c < channels; c++) {
			if (!samples[c])
				continue;
			float v = fabsf(samples[c][i] * input_gain);
			if (!isfinite(v))
				v = 0.0f; /* never let NaN/Inf poison the state */
			if (v > peak)
				peak = v;
		}

		/* 2. gain needed so this sample does not exceed the ceiling */
		float required = peak > ceiling ? ceiling / peak : 1.0f;

		/* 3. lookahead: hold the minimum over the window, then smooth
		 *    it with a moving average of the same length (attack) */
		float target = moving_average_push(md, sliding_min_push(md, required));

		/* 4. release: gain may drop instantly to the target (the
		 *    attack ramp is already done above) but rises slowly */
		if (target < md->gain) {
			md->gain = target;
		} else {
			float coef = release_coefficient(md);
			md->gain = target + coef * (md->gain - target);
		}
		md->avg_gain = md->gain + avg_coef * (md->avg_gain - md->gain);

		const float gain = md->gain * input_gain;

		/* 5. delay the audio, apply the gain, safety clip */
		for (size_t c = 0; c < channels; c++) {
			if (!samples[c])
				continue;

			float in = samples[c][i];
			if (!isfinite(in))
				in = 0.0f;

			float out;
			if (delay_len > 0) {
				out = md->delay[c][md->delay_pos];
				md->delay[c][md->delay_pos] = in;
			} else {
				out = in;
			}

			out *= gain;
			if (out > ceiling)
				out = ceiling;
			else if (out < -ceiling)
				out = -ceiling;

			samples[c][i] = out;
		}

		if (delay_len > 0 && ++md->delay_pos >= delay_len)
			md->delay_pos = 0;
	}

	return audio;
}

static void maximizer_defaults(obs_data_t *s)
{
	obs_data_set_default_double(s, S_THRESHOLD, DEFAULT_THRESHOLD_DB);
	obs_data_set_default_double(s, S_CEILING, DEFAULT_CEILING_DB);
	obs_data_set_default_int(s, S_RELEASE_TIME, DEFAULT_RELEASE_MS);
	obs_data_set_default_bool(s, S_AUTO_RELEASE, true);
	obs_data_set_default_double(s, S_LOOKAHEAD, DEFAULT_LOOKAHEAD_MS);
}

static obs_properties_t *maximizer_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	obs_property_t *p;

	p = obs_properties_add_float_slider(props, S_THRESHOLD, TEXT_THRESHOLD, MIN_THRESHOLD_DB, MAX_THRESHOLD_DB,
					    0.1);
	obs_property_float_set_suffix(p, " dB");

	p = obs_properties_add_float_slider(props, S_CEILING, TEXT_CEILING, MIN_CEILING_DB, MAX_CEILING_DB, 0.1);
	obs_property_float_set_suffix(p, " dB");

	p = obs_properties_add_int_slider(props, S_RELEASE_TIME, TEXT_RELEASE_TIME, MIN_RELEASE_MS, MAX_RELEASE_MS, 1);
	obs_property_int_set_suffix(p, " ms");

	obs_properties_add_bool(props, S_AUTO_RELEASE, TEXT_AUTO_RELEASE);

	p = obs_properties_add_float_slider(props, S_LOOKAHEAD, TEXT_LOOKAHEAD, MIN_LOOKAHEAD_MS, MAX_LOOKAHEAD_MS,
					    0.1);
	obs_property_float_set_suffix(p, " ms");
	obs_property_set_long_description(p, TEXT_LOOKAHEAD_DESC);

	UNUSED_PARAMETER(data);
	return props;
}

struct obs_source_info maximizer_filter = {
	.id = "maximizer_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_AUDIO,
	.get_name = maximizer_name,
	.create = maximizer_create,
	.destroy = maximizer_destroy,
	.update = maximizer_update,
	.filter_audio = maximizer_filter_audio,
	.get_defaults = maximizer_defaults,
	.get_properties = maximizer_properties,
};
