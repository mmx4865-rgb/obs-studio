/******************************************************************************
    Hum remover: removes mains hum (50/60 Hz and its harmonics) with very narrow
    notch filters, plus an optional low cut. Zero latency: every sample is
    processed as it arrives (IIR filters, no look-ahead, no blocks), and only
    the hum frequencies are touched - loud singing is never mistaken for noise.

    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include <obs-module.h>
#include <util/threading.h>
#include <math.h>
#include <string.h>

#define S_FREQ "mains_hz"
#define S_HARMONICS "harmonics"
#define S_WIDTH "width_hz"
#define S_LOWCUT "lowcut_hz"

#define MAX_NOTCHES 10
#define MAX_STAGES (MAX_NOTCHES + 1)

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

struct biquad {
	double b0, b1, b2, a1, a2; /* normalized: a0 = 1 */
};

struct hum_data {
	obs_source_t *context;

	pthread_mutex_t mutex; /* guards `pending` */
	struct biquad pending[MAX_STAGES];
	size_t pending_count;
	bool changed;

	/* audio thread only */
	struct biquad stages[MAX_STAGES];
	size_t count;
	double z[MAX_AUDIO_CHANNELS][MAX_STAGES][2]; /* transposed direct form II state */
};

static struct biquad notch(double f, double bw, double fs)
{
	/* RBJ cookbook notch, Q = f / bandwidth */
	const double w0 = 2.0 * M_PI * f / fs;
	const double q = f / bw;
	const double alpha = sin(w0) / (2.0 * q);
	const double c = cos(w0);
	const double a0 = 1.0 + alpha;
	struct biquad b = {1.0 / a0, -2.0 * c / a0, 1.0 / a0, -2.0 * c / a0, (1.0 - alpha) / a0};
	return b;
}

static struct biquad highpass(double f, double fs)
{
	/* RBJ cookbook high-pass, Butterworth (Q = 0.7071) */
	const double w0 = 2.0 * M_PI * f / fs;
	const double alpha = sin(w0) / (2.0 * 0.70710678118654752);
	const double c = cos(w0);
	const double a0 = 1.0 + alpha;
	struct biquad b = {(1.0 + c) / 2.0 / a0, -(1.0 + c) / a0, (1.0 + c) / 2.0 / a0, -2.0 * c / a0,
			   (1.0 - alpha) / a0};
	return b;
}

static const char *hum_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("HumRemover");
}

static void hum_update(void *data, obs_data_t *s)
{
	struct hum_data *hf = data;
	const double fs = (double)audio_output_get_sample_rate(obs_get_audio());
	const double mains = (double)obs_data_get_int(s, S_FREQ) == 50 ? 50.0 : 60.0;
	long long harmonics = obs_data_get_int(s, S_HARMONICS);
	double width = obs_data_get_double(s, S_WIDTH);
	const double lowcut = (double)obs_data_get_int(s, S_LOWCUT);

	if (harmonics < 1)
		harmonics = 1;
	if (harmonics > MAX_NOTCHES)
		harmonics = MAX_NOTCHES;
	if (width < 0.5)
		width = 0.5;

	struct biquad st[MAX_STAGES];
	size_t n = 0;
	for (long long k = 1; k <= harmonics; k++) {
		const double f = mains * (double)k;
		if (f < fs * 0.45)
			st[n++] = notch(f, width, fs); /* same width in Hz for every harmonic: voice untouched */
	}
	if (lowcut > 0.0)
		st[n++] = highpass(lowcut, fs);

	pthread_mutex_lock(&hf->mutex);
	memcpy(hf->pending, st, sizeof(st));
	hf->pending_count = n;
	hf->changed = true;
	pthread_mutex_unlock(&hf->mutex);
}

static void *hum_create(obs_data_t *settings, obs_source_t *filter)
{
	struct hum_data *hf = bzalloc(sizeof(*hf));
	hf->context = filter;
	if (pthread_mutex_init(&hf->mutex, NULL) != 0) {
		bfree(hf);
		return NULL;
	}
	hum_update(hf, settings);
	return hf;
}

static void hum_destroy(void *data)
{
	struct hum_data *hf = data;
	pthread_mutex_destroy(&hf->mutex);
	bfree(hf);
}

static struct obs_audio_data *hum_filter_audio(void *data, struct obs_audio_data *audio)
{
	struct hum_data *hf = data;

	/* new settings: take them without ever blocking the audio thread */
	if (pthread_mutex_trylock(&hf->mutex) == 0) {
		if (hf->changed) {
			/* a stage whose filter changed (another frequency, or a notch slot that became
			 * the low cut) starts from silence; unchanged stages keep running smoothly */
			for (size_t st = 0; st < MAX_STAGES; st++) {
				const bool used = st < hf->pending_count;
				const bool was = st < hf->count;
				if (used != was || memcmp(&hf->stages[st], &hf->pending[st], sizeof(struct biquad)) != 0)
					for (size_t c = 0; c < MAX_AUDIO_CHANNELS; c++)
						hf->z[c][st][0] = hf->z[c][st][1] = 0.0;
			}
			memcpy(hf->stages, hf->pending, sizeof(hf->stages));
			hf->count = hf->pending_count;
			hf->changed = false;
		}
		pthread_mutex_unlock(&hf->mutex);
	}

	const size_t channels = audio_output_get_channels(obs_get_audio());
	const size_t count = hf->count;
	for (size_t c = 0; c < channels && c < MAX_AUDIO_CHANNELS; c++) {
		float *p = (float *)audio->data[c];
		if (!p)
			continue;
		for (size_t i = 0; i < audio->frames; i++) {
			double x = p[i];
			for (size_t s = 0; s < count; s++) {
				const struct biquad *b = &hf->stages[s];
				double *z = hf->z[c][s];
				const double y = b->b0 * x + z[0];
				z[0] = b->b1 * x - b->a1 * y + z[1];
				z[1] = b->b2 * x - b->a2 * y;
				x = y;
			}
			p[i] = (float)x;
		}
		/* keep denormals and runaway values out of the state */
		for (size_t s = 0; s < count; s++) {
			double *z = hf->z[c][s];
			for (int k = 0; k < 2; k++)
				if (!isfinite(z[k]) || fabs(z[k]) < 1e-25)
					z[k] = 0.0;
		}
	}
	return audio;
}

static void hum_defaults(obs_data_t *s)
{
	obs_data_set_default_int(s, S_FREQ, 60); /* Korea, Japan (west), Americas: 60 Hz */
	obs_data_set_default_int(s, S_HARMONICS, 5);
	obs_data_set_default_double(s, S_WIDTH, 3.0);
	obs_data_set_default_int(s, S_LOWCUT, 0);
}

static obs_properties_t *hum_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();

	obs_property_t *p = obs_properties_add_list(props, S_FREQ, obs_module_text("HumRemover.Mains"),
						    OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(p, obs_module_text("HumRemover.Mains60"), 60);
	obs_property_list_add_int(p, obs_module_text("HumRemover.Mains50"), 50);
	obs_property_set_long_description(p, obs_module_text("HumRemover.Mains.Description"));

	p = obs_properties_add_int_slider(props, S_HARMONICS, obs_module_text("HumRemover.Harmonics"), 1, MAX_NOTCHES,
					  1);
	obs_property_set_long_description(p, obs_module_text("HumRemover.Harmonics.Description"));

	p = obs_properties_add_float_slider(props, S_WIDTH, obs_module_text("HumRemover.Width"), 1.0, 10.0, 0.5);
	obs_property_float_set_suffix(p, " Hz");
	obs_property_set_long_description(p, obs_module_text("HumRemover.Width.Description"));

	p = obs_properties_add_int_slider(props, S_LOWCUT, obs_module_text("HumRemover.LowCut"), 0, 150, 5);
	obs_property_int_set_suffix(p, " Hz");
	obs_property_set_long_description(p, obs_module_text("HumRemover.LowCut.Description"));

	obs_properties_add_text(props, "info", obs_module_text("HumRemover.Info"), OBS_TEXT_INFO);
	return props;
}

struct obs_source_info hum_filter = {
	.id = "hum_remover_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_AUDIO,
	.get_name = hum_name,
	.create = hum_create,
	.destroy = hum_destroy,
	.update = hum_update,
	.filter_audio = hum_filter_audio,
	.get_defaults = hum_defaults,
	.get_properties = hum_properties,
};
