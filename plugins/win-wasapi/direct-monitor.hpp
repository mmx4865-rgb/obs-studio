/******************************************************************************
    Direct monitoring for audio inputs: the microphone is played on the headphones
    from the capture thread itself, right after its filters (VST effects included),
    instead of going through OBS's monitoring queue and output thread.

    Latency = capture period + a small output cushion + the device, with both
    streams at the shortest period the Windows audio engine offers.

    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <obs-module.h>
#include <media-io/audio-resampler.h>
#include <util/windows/ComPtr.hpp>

#include <audioclient.h>
#include <mmdeviceapi.h>

#include <mutex>
#include <string>
#include <vector>

#define DIRECT_MONITOR_DEVICE_MONITORING "monitoring" /* follow OBS's monitoring device */

class DirectMonitor {
public:
	explicit DirectMonitor(obs_source_t *source);
	~DirectMonitor();

	/* UI thread: turn on/off, choose the output device ("monitoring" = OBS's monitoring device) */
	void Configure(bool enabled, const std::string &device);
	bool Enabled() const { return enabled; }

	/* obs_source audio capture callback (capture thread, after the filters) */
	static void AudioCallback(void *param, obs_source_t *source, const struct audio_data *audio, bool muted);
	/* "bus_send_tap" signal: a Bus Send in "send only" mode hands over the audio right before it
	 * silences the source (same thread, before AudioCallback) - otherwise only silence would
	 * reach the end of the filter chain and direct monitoring would play nothing. */
	static void SendTapCallback(void *param, calldata_t *cd);
	static void DeclareSignals(obs_source_t *source);

private:
	void Process(const struct audio_data *audio, bool muted);
	bool Open(const std::string &id);
	void Close();
	std::string ResolveDevice() const;

	obs_source_t *source;
	std::mutex mutex; /* guards everything below against Configure() */
	bool enabled = false;
	std::string device_setting = DIRECT_MONITOR_DEVICE_MONITORING;
	std::string open_id; /* device in use */

	ComPtr<IAudioClient> client;
	ComPtr<IAudioRenderClient> render;
	audio_resampler_t *resampler = nullptr;
	UINT32 buffer_frames = 0;
	UINT32 period = 0; /* engine period, frames */
	uint32_t rate = 0;
	uint32_t channels = 0;
	bool primed = false;
	uint64_t retry_ns = 0;
	uint64_t check_ns = 0;
	std::vector<float> silence;
	bool warned_open = false; /* an open failure is logged once until it works again */
	bool paused_for_monitoring = false;
	uint64_t tapped_ts = 0; /* capture thread: block already played from a send tap */
	uint32_t tapped_frames = 0;
};
