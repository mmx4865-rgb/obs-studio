/* Voice handed over by a "send only" Bus Send ("bus_send_tap" signal) before it silences the
 * source, replayed from the source's capture callback of the same cycle - so that callback's
 * mute state (user mute, push-to-talk, push-to-mute) applies to it, and nothing depends on
 * timestamps (filters after the send may shift them or re-chunk blocks).
 * Capture thread only. */
#pragma once

#include <obs-module.h>
#include <util/platform.h>

#include <vector>

class TapRelay {
public:
	/* bus_send_tap: copy the voice for the coming capture callback */
	void Tap(const struct obs_audio_data *in)
	{
		if (!in || !in->frames)
			return;
		const uint64_t now = os_gettime_ns();
		const uint32_t rate = audio_output_get_sample_rate(obs_get_audio());
		const uint64_t half = (uint64_t)in->frames * 500000000ULL / (rate ? rate : 48000);
		/* a second "send only" send in the same block only sees silence */
		if (tapped_in_cycle && now - last_tap < half)
			return;
		tapped_in_cycle = true;
		last_tap = now;
		const size_t channels = audio_output_get_channels(obs_get_audio());
		if (frames + in->frames > rate) /* no capture callback for a second: drop the backlog */
			frames = 0;
		for (size_t c = 0; c < channels && c < MAX_AUDIO_CHANNELS; c++) {
			planes[c].resize(frames + in->frames);
			const float *src = in->data[c] ? (const float *)in->data[c] : nullptr;
			for (uint32_t i = 0; i < in->frames; i++)
				planes[c][frames + i] = src ? src[i] : 0.0f;
		}
		frames += in->frames;
	}

	/* capture callback: true = play `out` (tapped voice) instead of the callback's audio, or
	 * play nothing when `out.frames` is 0 (the callback's copy is the silenced one) */
	bool Take(struct audio_data &out)
	{
		tapped_in_cycle = false;
		const uint64_t now = os_gettime_ns();
		if (!last_tap || now - last_tap > 100000000ULL) /* no send-only tap lately */
			return frames ? Flush(out) : false;
		return Flush(out);
	}

private:
	bool Flush(struct audio_data &out)
	{
		out = {};
		const size_t channels = audio_output_get_channels(obs_get_audio());
		for (size_t c = 0; c < channels && c < MAX_AUDIO_CHANNELS; c++) {
			taken[c].swap(planes[c]);
			taken[c].resize(frames);
			out.data[c] = (uint8_t *)taken[c].data();
			planes[c].clear();
		}
		out.frames = frames;
		frames = 0;
		return true;
	}

	std::vector<float> planes[MAX_AUDIO_CHANNELS], taken[MAX_AUDIO_CHANNELS];
	uint32_t frames = 0;
	uint64_t last_tap = 0;
	bool tapped_in_cycle = false;
};
