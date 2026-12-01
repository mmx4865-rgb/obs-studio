/******************************************************************************
    Direct monitoring - see direct-monitor.hpp.

    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "direct-monitor.hpp"

#include <util/platform.h>
#include <util/util_uint64.h>
#include <util/windows/CoTaskMemPtr.hpp>

#include <ksmedia.h>
#ifndef KSAUDIO_SPEAKER_2POINT1
#define KSAUDIO_SPEAKER_2POINT1 (KSAUDIO_SPEAKER_STEREO | SPEAKER_LOW_FREQUENCY)
#endif
#include <algorithm>
#include <cstring>

#define do_log(level, format, ...) \
	blog(level, "[direct monitoring: '%s'] " format, obs_source_get_name(source), ##__VA_ARGS__)

DirectMonitor::DirectMonitor(obs_source_t *source_) : source(source_) {}

DirectMonitor::~DirectMonitor()
{
	std::lock_guard<std::mutex> g(mutex);
	Close();
}

void DirectMonitor::Configure(bool on, const std::string &device)
{
	std::lock_guard<std::mutex> g(mutex);
	const std::string dev = device.empty() ? std::string(DIRECT_MONITOR_DEVICE_MONITORING) : device;
	if (on == enabled && dev == device_setting)
		return;
	enabled = on;
	device_setting = dev;
	Close(); /* (re)opened by the capture thread with its next audio */
	retry_ns = 0;

	/* the same voice through OBS's monitoring as well would be heard twice, a little apart */
	if (on && obs_source_get_monitoring_type(source) == OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT) {
		obs_source_set_monitoring_type(source, OBS_MONITORING_TYPE_NONE);
		do_log(LOG_INFO, "OBS monitoring of this source turned off (direct monitoring replaces it)");
	}
}

std::string DirectMonitor::ResolveDevice() const
{
	if (device_setting == DIRECT_MONITOR_DEVICE_MONITORING) {
		/* a copy taken under libobs' lock: the UI thread may be replacing it */
		char *id = obs_get_audio_monitoring_device_id_copy();
		std::string out = id && *id ? id : "default";
		bfree(id);
		return out;
	}
	return device_setting;
}

void DirectMonitor::Close()
{
	if (client)
		client->Stop();
	render.Clear();
	client.Clear();
	audio_resampler_destroy(resampler);
	resampler = nullptr;
	open_id.clear();
	primed = false;
}

/* the device's speaker layout from its channel mask (as OBS's own monitoring does);
 * SPEAKERS_UNKNOWN if OBS has no matching layout */
static enum speaker_layout layout_for(const WAVEFORMATEX *wfex)
{
	const DWORD mask =
		wfex->wFormatTag == WAVE_FORMAT_EXTENSIBLE ? ((const WAVEFORMATEXTENSIBLE *)wfex)->dwChannelMask : 0;
	switch (mask) {
	case KSAUDIO_SPEAKER_2POINT1:
		return SPEAKERS_2POINT1;
	case KSAUDIO_SPEAKER_SURROUND:
		return SPEAKERS_4POINT0;
	case (KSAUDIO_SPEAKER_SURROUND | SPEAKER_LOW_FREQUENCY):
		return SPEAKERS_4POINT1;
	case KSAUDIO_SPEAKER_5POINT1:
		return SPEAKERS_5POINT1;
	case KSAUDIO_SPEAKER_7POINT1:
		return SPEAKERS_7POINT1;
	}
	switch (wfex->nChannels) {
	case 1:
		return SPEAKERS_MONO;
	case 2:
		return SPEAKERS_STEREO;
	case 6:
		return SPEAKERS_5POINT1;
	case 8:
		return SPEAKERS_7POINT1;
	}
	return SPEAKERS_UNKNOWN;
}

/* Runs on the capture thread (COM is initialized there). */
bool DirectMonitor::Open(const std::string &id)
{
	ComPtr<IMMDeviceEnumerator> en;
	HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
				      (void **)en.Assign());
	if (FAILED(hr))
		return false;
	ComPtr<IMMDevice> device;
	if (id == "default") {
		hr = en->GetDefaultAudioEndpoint(eRender, eConsole, device.Assign());
	} else {
		std::vector<wchar_t> w(id.size() + 1);
		os_utf8_to_wcs(id.c_str(), id.size(), w.data(), w.size());
		hr = en->GetDevice(w.data(), device.Assign());
	}
	if (FAILED(hr))
		return false;

	ComPtr<IAudioClient> c;
	if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)c.Assign())))
		return false;
	CoTaskMemPtr<WAVEFORMATEX> wfex;
	if (FAILED(c->GetMixFormat(&wfex)))
		return false;
	/* the shared-mode mix format is 32-bit float on every current Windows */
	const bool is_float = wfex->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
			      (wfex->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
			       ((WAVEFORMATEXTENSIBLE *)wfex.Get())->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
	if (!is_float || wfex->wBitsPerSample != 32) {
		if (!warned_open)
			do_log(LOG_WARNING, "output device mix format is not 32-bit float");
		warned_open = true;
		return false;
	}

	/* shortest engine period (IAudioClient3), with a buffer big enough for the cushion; else the
	 * standard shared stream */
	UINT32 engine = 0;
	bool ok = false;
	ComPtr<IAudioClient3> c3;
	if (SUCCEEDED(c->QueryInterface(__uuidof(IAudioClient3), (void **)c3.Assign()))) {
		UINT32 def = 0, fund = 0, minp = 0, maxp = 0;
		if (SUCCEEDED(c3->GetSharedModeEnginePeriod(wfex, &def, &fund, &minp, &maxp)) && minp && minp < def &&
		    SUCCEEDED(c3->InitializeSharedAudioStream(0, minp, wfex, nullptr))) {
			engine = minp;
			ok = true;
		}
	}
	if (ok) {
		UINT32 frames = 0;
		c->GetBufferSize(&frames);
		/* must hold one capture packet (up to 10 ms) plus the cushion */
		if (frames < wfex->nSamplesPerSec / 40) {
			c.Clear();
			ok = false;
			if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)c.Assign())))
				return false;
		}
	}
	if (!ok) {
		hr = c->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 400000 /* 40 ms buffer */, 0, wfex, nullptr);
		if (FAILED(hr)) {
			if (!warned_open)
				do_log(LOG_WARNING, "could not open the output device (%08lX)", hr);
			warned_open = true;
			return false;
		}
		REFERENCE_TIME def = 0;
		c->GetDevicePeriod(&def, nullptr);
		engine = (UINT32)util_mul_div64((uint64_t)def, wfex->nSamplesPerSec, 10000000);
	}

	ComPtr<IAudioRenderClient> r;
	if (FAILED(c->GetService(__uuidof(IAudioRenderClient), (void **)r.Assign())))
		return false;
	UINT32 frames = 0;
	c->GetBufferSize(&frames);

	const struct audio_output_info *oi = audio_output_get_info(obs_get_audio());
	struct resample_info from = {oi->samples_per_sec, AUDIO_FORMAT_FLOAT_PLANAR, oi->speakers};
	const enum speaker_layout layout = layout_for(wfex);
	if (layout == SPEAKERS_UNKNOWN || get_audio_channels(layout) != wfex->nChannels) {
		if (!warned_open) {
			do_log(LOG_WARNING, "output device has %u channels in a layout OBS cannot map",
			       (unsigned)wfex->nChannels);
			warned_open = true;
		}
		return false;
	}
	struct resample_info to = {wfex->nSamplesPerSec, AUDIO_FORMAT_FLOAT, layout};
	audio_resampler_t *rs = audio_resampler_create(&to, &from);
	if (!rs)
		return false;

	if (FAILED(c->Start())) {
		audio_resampler_destroy(rs);
		return false;
	}
	client = c;
	render = r;
	resampler = rs;
	buffer_frames = frames;
	period = engine ? engine : wfex->nSamplesPerSec / 100;
	rate = wfex->nSamplesPerSec;
	channels = wfex->nChannels;
	primed = false;
	open_id = id;
	warned_open = false;
	do_log(LOG_INFO, "on: output engine period %u frames (%.2f ms), buffer %u frames", period,
	       period * 1000.0 / rate, frames);
	return true;
}

void DirectMonitor::AudioCallback(void *param, obs_source_t *, const struct audio_data *audio, bool muted)
{
	auto *d = static_cast<DirectMonitor *>(param);
	/* already played from a "send only" Bus Send earlier in the chain (this copy is silence) */
	if (audio && audio->timestamp == d->tapped_ts && audio->frames == d->tapped_frames)
		return;
	d->Process(audio, muted);
}

void DirectMonitor::DeclareSignals(obs_source_t *source)
{
	signal_handler_add(obs_source_get_signal_handler(source), "void bus_send_tap(ptr audio)");
}

void DirectMonitor::SendTapCallback(void *param, calldata_t *cd)
{
	auto *d = static_cast<DirectMonitor *>(param);
	auto *in = static_cast<struct obs_audio_data *>(calldata_ptr(cd, "audio"));
	if (!in || !in->frames)
		return;
	/* several "send only" sends: only the first one still has the voice */
	if (in->timestamp == d->tapped_ts && in->frames == d->tapped_frames)
		return;
	d->tapped_ts = in->timestamp;
	d->tapped_frames = in->frames;
	struct audio_data a = {};
	for (size_t i = 0; i < MAX_AV_PLANES; i++)
		a.data[i] = in->data[i];
	a.frames = in->frames;
	a.timestamp = in->timestamp;
	d->Process(&a, obs_source_muted(d->source));
}

void DirectMonitor::Process(const struct audio_data *audio, bool muted)
{
	std::unique_lock<std::mutex> g(mutex, std::try_to_lock);
	if (!g.owns_lock() || !enabled || !audio || !audio->frames)
		return;
	/* OBS monitoring of this source turned back on (or loaded on): it already plays the voice */
	if (obs_source_get_monitoring_type(source) != OBS_MONITORING_TYPE_NONE) {
		if (!paused_for_monitoring)
			do_log(LOG_INFO, "paused: OBS monitoring of this source is on (it would be heard twice)");
		paused_for_monitoring = true;
		if (client)
			Close();
		return;
	}
	paused_for_monitoring = false;

	const uint64_t now = os_gettime_ns();
	/* follow a change of OBS's monitoring device (checked twice a second) */
	if (client && now >= check_ns) {
		check_ns = now + 500000000ULL;
		if (ResolveDevice() != open_id)
			Close();
	}
	if (!client) {
		if (now < retry_ns)
			return;
		if (!Open(ResolveDevice())) {
			retry_ns = now + 2000000000ULL; /* device missing or busy: try again later */
			Close();
			return;
		}
	}

	uint8_t *out_data[MAX_AV_PLANES];
	uint32_t out_frames = 0;
	uint64_t ts_offset = 0;
	if (!audio_resampler_resample(resampler, out_data, &out_frames, &ts_offset, (const uint8_t *const *)audio->data,
				      audio->frames) ||
	    !out_frames)
		return;

	UINT32 pad = 0;
	if (FAILED(client->GetCurrentPadding(&pad))) {
		Close();
		retry_ns = now + 1000000000ULL;
		return;
	}

	/* keep about one packet + one engine period queued: enough to never run dry between two
	 * packets, nothing more (that would only be delay) */
	const UINT32 cushion = std::max(out_frames, period) + period;
	UINT32 skip = 0, prime = 0;
	if (!primed || pad == 0) {
		prime = cushion > out_frames ? cushion - out_frames : 0; /* (re)start with silence ahead */
		primed = true;
	} else if (pad > cushion + 2 * period) {
		skip = std::min(out_frames, pad - cushion); /* the output runs slower: drop the excess */
	}
	const UINT32 room = buffer_frames > pad ? buffer_frames - pad : 0;
	prime = std::min(prime, room);
	const UINT32 n = std::min(out_frames - skip, room - prime);
	if (!prime && !n)
		return;

	BYTE *buf = nullptr;
	if (FAILED(render->GetBuffer(prime + n, &buf))) {
		Close();
		retry_ns = now + 1000000000ULL;
		return;
	}
	const size_t frame_bytes = channels * sizeof(float);
	memset(buf, 0, (size_t)prime * frame_bytes);
	const float vol = muted ? 0.0f : obs_source_get_volume(source);
	float *dst = (float *)(buf + (size_t)prime * frame_bytes);
	const float *src = (const float *)out_data[0] + (size_t)skip * channels;
	const size_t count = (size_t)n * channels;
	for (size_t i = 0; i < count; i++)
		dst[i] = src[i] * vol;
	render->ReleaseBuffer(prime + n, 0);
}
