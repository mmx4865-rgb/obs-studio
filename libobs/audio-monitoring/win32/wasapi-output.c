#include "../../media-io/audio-resampler.h"
#include "../../util/deque.h"
#include "../../util/platform.h"
#include "../../util/darray.h"
#include "../../util/util_uint64.h"
#include "../../obs-internal.h"

#include "wasapi-output.h"

#include <avrt.h>

#define ACTUALLY_DEFINE_GUID(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
	EXTERN_C const GUID DECLSPEC_SELECTANY name = {l, w1, w2, {b1, b2, b3, b4, b5, b6, b7, b8}}

#define do_log(level, format, ...) \
	blog(level, "[audio monitoring: '%s'] " format, obs_source_get_name(monitor->source), ##__VA_ARGS__)

#define warn(format, ...) do_log(LOG_WARNING, format, ##__VA_ARGS__)
#define info(format, ...) do_log(LOG_INFO, format, ##__VA_ARGS__)
#define debug(format, ...) do_log(LOG_DEBUG, format, ##__VA_ARGS__)

ACTUALLY_DEFINE_GUID(CLSID_MMDeviceEnumerator, 0xBCDE0395, 0xE52F, 0x467C, 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69,
		     0x2E);
ACTUALLY_DEFINE_GUID(IID_IMMDeviceEnumerator, 0xA95664D2, 0x9614, 0x4F35, 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17,
		     0xE6);
ACTUALLY_DEFINE_GUID(IID_IAudioClient, 0x1CB9AD4C, 0xDBFA, 0x4C32, 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2);
ACTUALLY_DEFINE_GUID(MON_SUBTYPE_FLOAT, 0x00000003, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
ACTUALLY_DEFINE_GUID(MON_SUBTYPE_PCM, 0x00000001, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
ACTUALLY_DEFINE_GUID(IID_IAudioClient3, 0x7ED4EE07, 0x8E67, 0x4CD4, 0x8C, 0x1A, 0x2B, 0x7A, 0x59, 0x87, 0xAD, 0x42);
ACTUALLY_DEFINE_GUID(IID_IAudioRenderClient, 0xF294ACFC, 0x3146, 0x4483, 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60,
		     0xE2);

struct audio_monitor {
	obs_source_t *source;
	IAudioClient *client;
	IAudioRenderClient *render;

	uint64_t last_recv_time;
	uint64_t prev_video_ts;
	uint64_t time_since_prev;
	audio_resampler_t *resampler;
	uint32_t sample_rate;
	uint32_t channels;
	bool source_has_video;
	bool ignore;

	int64_t lowest_audio_offset;
	struct deque delay_buffer;
	uint32_t delay_size;

	DARRAY(float) buf;
	SRWLOCK playback_mutex;

	/* Low-latency mode (audio buffer size < 1024): the device runs an IAudioClient3 shared
	 * stream with a short engine period; audio is queued in ll_fifo and written by an
	 * event-driven render thread. Otherwise audio is written directly, as in stock OBS. */
	bool ll;
	UINT32 ll_period;        /* engine period, frames */
	UINT32 ll_buffer_frames; /* device buffer size, frames */
	HANDLE ll_event;
	HANDLE ll_thread;
	volatile long ll_stop;
	volatile long ll_failed;
	SRWLOCK ll_lock; /* guards ll_fifo */
	volatile long ll_chunk; /* largest chunk recently queued, frames (decays) */
	/* exclusive mode: 0 = shared (float), 1 = float32, 2 = int16, 3 = int32 container */
	int ll_excl;
	WORD ll_block_align;
	struct deque ll_fifo;
};

/* #define DEBUG_AUDIO */

static bool process_audio_delay(struct audio_monitor *monitor, float **data, uint32_t *frames, uint64_t ts,
				uint32_t pad)
{
	obs_source_t *s = monitor->source;
	uint64_t last_frame_ts = s->last_frame_ts;
	uint64_t cur_time = os_gettime_ns();
	uint64_t front_ts;
	uint64_t cur_ts;
	int64_t diff;
	uint32_t blocksize = monitor->channels * sizeof(float);

	/* cut off audio if long-since leftover audio in delay buffer */
	if (cur_time - monitor->last_recv_time > 1000000000)
		deque_free(&monitor->delay_buffer);
	monitor->last_recv_time = cur_time;

	ts += monitor->source->sync_offset;

	deque_push_back(&monitor->delay_buffer, &ts, sizeof(ts));
	deque_push_back(&monitor->delay_buffer, frames, sizeof(*frames));
	deque_push_back(&monitor->delay_buffer, *data, *frames * blocksize);

	if (!monitor->prev_video_ts) {
		monitor->prev_video_ts = last_frame_ts;

	} else if (monitor->prev_video_ts == last_frame_ts) {
		monitor->time_since_prev += util_mul_div64(*frames, 1000000000ULL, monitor->sample_rate);
	} else {
		monitor->time_since_prev = 0;
	}

	while (monitor->delay_buffer.size != 0) {
		size_t size;
		bool bad_diff;

		deque_peek_front(&monitor->delay_buffer, &cur_ts, sizeof(ts));
		front_ts = cur_ts - util_mul_div64(pad, 1000000000ULL, monitor->sample_rate);
		diff = (int64_t)front_ts - (int64_t)last_frame_ts;
		bad_diff = !last_frame_ts || llabs(diff) > 5000000000 || monitor->time_since_prev > 100000000ULL;

		/* delay audio if rushing */
		if (!bad_diff && diff > 75000000) {
#ifdef DEBUG_AUDIO
			blog(LOG_INFO,
			     "audio rushing, cutting audio, "
			     "diff: %lld, delay buffer size: %lu, "
			     "v: %llu: a: %llu",
			     diff, (int)monitor->delay_buffer.size, last_frame_ts, front_ts);
#endif
			return false;
		}

		deque_pop_front(&monitor->delay_buffer, NULL, sizeof(ts));
		deque_pop_front(&monitor->delay_buffer, frames, sizeof(*frames));

		size = *frames * blocksize;
		da_resize(monitor->buf, size);
		deque_pop_front(&monitor->delay_buffer, monitor->buf.array, size);

		/* cut audio if dragging */
		if (!bad_diff && diff < -75000000 && monitor->delay_buffer.size > 0) {
#ifdef DEBUG_AUDIO
			blog(LOG_INFO,
			     "audio dragging, cutting audio, "
			     "diff: %lld, delay buffer size: %lu, "
			     "v: %llu: a: %llu",
			     diff, (int)monitor->delay_buffer.size, last_frame_ts, front_ts);
#endif
			continue;
		}

		*data = monitor->buf.array;
		return true;
	}

	return false;
}

static enum speaker_layout convert_speaker_layout(DWORD layout, WORD channels)
{
	switch (layout) {
	case KSAUDIO_SPEAKER_2POINT1:
		return SPEAKERS_2POINT1;
	case KSAUDIO_SPEAKER_SURROUND:
		return SPEAKERS_4POINT0;
	case KSAUDIO_SPEAKER_4POINT1:
		return SPEAKERS_4POINT1;
	case KSAUDIO_SPEAKER_5POINT1:
		return SPEAKERS_5POINT1;
	case KSAUDIO_SPEAKER_7POINT1:
		return SPEAKERS_7POINT1;
	}

	return (enum speaker_layout)channels;
}

/* ------------------------------------------------------------------------------------------ */
/* Low-latency monitoring                                                                      */

/* Exclusive mode (DSP mode): OBS owns the headphones, every program's sound reaches them through
 * OBS anyway. Device rate and channel count are kept (the resampler targets them); the sample
 * format is negotiated. On success monitor->client is replaced by the exclusive client. */
static bool try_init_exclusive(struct audio_monitor *monitor, IMMDeviceEnumerator *immde, const char *id,
			       const WAVEFORMATEX *mix)
{
	static const struct {
		bool flt;
		WORD bits, valid;
		int kind;
	} cands[] = {{true, 32, 32, 1}, {false, 32, 32, 3}, {false, 32, 24, 3}, {false, 16, 16, 2}};

	IMMDevice *device = NULL;
	HRESULT hr;
	if (strcmp(id, "default") == 0) {
		hr = immde->lpVtbl->GetDefaultAudioEndpoint(immde, eRender, eConsole, &device);
	} else {
		wchar_t w_id[512];
		os_utf8_to_wcs(id, 0, w_id, 512);
		hr = immde->lpVtbl->GetDevice(immde, w_id, &device);
	}
	if (FAILED(hr))
		return false;

	bool ok = false;
	const DWORD rate = mix->nSamplesPerSec;
	for (size_t k = 0; k < sizeof(cands) / sizeof(cands[0]) && !ok; k++) {
		WAVEFORMATEXTENSIBLE wf = {0};
		wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
		wf.Format.nChannels = mix->nChannels;
		wf.Format.nSamplesPerSec = rate;
		wf.Format.wBitsPerSample = cands[k].bits;
		wf.Format.nBlockAlign = (WORD)(mix->nChannels * cands[k].bits / 8);
		wf.Format.nAvgBytesPerSec = rate * wf.Format.nBlockAlign;
		wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
		wf.Samples.wValidBitsPerSample = cands[k].valid;
		wf.dwChannelMask = mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE ? ((const WAVEFORMATEXTENSIBLE *)mix)->dwChannelMask
									   : 0;
		wf.SubFormat = cands[k].flt ? MON_SUBTYPE_FLOAT : MON_SUBTYPE_PCM;

		IAudioClient *c = NULL;
		if (FAILED(device->lpVtbl->Activate(device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&c)))
			break;
		if (c->lpVtbl->IsFormatSupported(c, AUDCLNT_SHAREMODE_EXCLUSIVE, &wf.Format, NULL) != S_OK) {
			c->lpVtbl->Release(c);
			continue;
		}
		REFERENCE_TIME def = 0, minp = 0;
		c->lpVtbl->GetDevicePeriod(c, &def, &minp);
		REFERENCE_TIME per = (REFERENCE_TIME)util_mul_div64(audio_output_get_block_frames(), 10000000ULL, rate);
		if (per < minp)
			per = minp;
		hr = c->lpVtbl->Initialize(c, AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, per, per,
					   &wf.Format, NULL);
		if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
			UINT32 fr = 0;
			c->lpVtbl->GetBufferSize(c, &fr);
			c->lpVtbl->Release(c);
			c = NULL;
			per = (REFERENCE_TIME)(10000000.0 * fr / rate + 0.5);
			if (SUCCEEDED(device->lpVtbl->Activate(device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&c)))
				hr = c->lpVtbl->Initialize(c, AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
							   per, per, &wf.Format, NULL);
		}
		HANDLE ev = NULL;
		if (c && SUCCEEDED(hr)) {
			ev = CreateEvent(NULL, FALSE, FALSE, NULL);
			hr = ev ? c->lpVtbl->SetEventHandle(c, ev) : E_FAIL;
		}
		if (!c || FAILED(hr)) {
			if (ev)
				CloseHandle(ev);
			if (c)
				c->lpVtbl->Release(c);
			continue;
		}
		UINT32 frames = 0;
		c->lpVtbl->GetBufferSize(c, &frames);
		monitor->client->lpVtbl->Release(monitor->client);
		monitor->client = c;
		monitor->ll_event = ev;
		monitor->ll_period = frames;
		monitor->ll_excl = cands[k].kind;
		monitor->ll_block_align = wf.Format.nBlockAlign;
		InitializeSRWLock(&monitor->ll_lock);
		info("exclusive output: %lu Hz, %u-bit%s, buffer %u frames (%.2f ms)", rate, (unsigned)cands[k].valid,
		     cands[k].flt ? " float" : "", frames, frames * 1000.0 / rate);
		ok = true;
	}
	device->lpVtbl->Release(device);
	if (!ok)
		info("exclusive output not available (device in use or no supported format), using shared mode");
	return ok;
}

/* Tries an IAudioClient3 shared stream whose engine period matches the audio buffer size the
 * user chose. Returns false (client untouched) when the setting is the default 1024, or the
 * device/OS does not offer a shorter period - the caller then uses the standard Initialize. */
static bool try_init_low_latency(struct audio_monitor *monitor, WAVEFORMATEX *wfex)
{
	const uint32_t block = audio_output_get_block_frames();
	if (block >= AUDIO_OUTPUT_FRAMES_MAX)
		return false;

	IAudioClient3 *c3 = NULL;
	HRESULT hr = monitor->client->lpVtbl->QueryInterface(monitor->client, &IID_IAudioClient3, (void **)&c3);
	if (FAILED(hr) || !c3)
		return false;

	bool ok = false;
	UINT32 def = 0, fund = 0, minp = 0, maxp = 0;
	hr = c3->lpVtbl->GetSharedModeEnginePeriod(c3, wfex, &def, &fund, &minp, &maxp);
	if (SUCCEEDED(hr) && fund && minp < def) {
		const uint32_t obs_rate = audio_output_get_sample_rate(obs->audio.audio);
		uint64_t want = util_mul_div64(block, wfex->nSamplesPerSec, obs_rate ? obs_rate : 48000);
		UINT32 period = (UINT32)(((want + fund - 1) / fund) * fund);
		if (period < minp)
			period = minp;
		if (period > maxp)
			period = maxp;

		if (period < def) {
			HANDLE ev = CreateEvent(NULL, FALSE, FALSE, NULL);
			hr = ev ? c3->lpVtbl->InitializeSharedAudioStream(c3, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period,
									     wfex, NULL)
				: E_FAIL;
			if (SUCCEEDED(hr))
				hr = monitor->client->lpVtbl->SetEventHandle(monitor->client, ev);
			if (SUCCEEDED(hr)) {
				monitor->ll_event = ev;
				monitor->ll_period = period;
				InitializeSRWLock(&monitor->ll_lock);
				ok = true;
				info("low-latency output: period %u frames (%.2f ms, default %.2f ms)", period,
				     period * 1000.0 / wfex->nSamplesPerSec, def * 1000.0 / wfex->nSamplesPerSec);
			} else {
				if (ev)
					CloseHandle(ev);
				info("low-latency output not available (%08lX), using default", hr);
			}
		}
	}
	c3->lpVtbl->Release(c3);
	return ok;
}

/* Event-driven writer. Keeps latency minimal and bounded:
 *  - the device queue holds at most two periods,
 *  - every 250 ms, whatever stayed queued beyond (largest incoming chunk + one period) is
 *    dropped, so clock drift between the input and output devices never builds up. */
static DWORD WINAPI ll_render_thread(LPVOID param)
{
	struct audio_monitor *monitor = param;
	DWORD task = 0;
	HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
	const size_t frame_bytes = monitor->channels * sizeof(float);
	const uint64_t window = monitor->sample_rate / 4;
	const UINT32 qmax = monitor->ll_buffer_frames < 2 * monitor->ll_period ? monitor->ll_buffer_frames
										: 2 * monitor->ll_period;
	uint64_t seen = 0;
	size_t min_fill = SIZE_MAX;
	float *excl_buf = NULL;

	while (!os_atomic_load_long(&monitor->ll_stop)) {
		const DWORD w = WaitForSingleObject(monitor->ll_event, 200);
		if (os_atomic_load_long(&monitor->ll_stop))
			break;

		UINT32 pad = 0;
		HRESULT hr = monitor->client->lpVtbl->GetCurrentPadding(monitor->client, &pad);
		if (FAILED(hr)) {
			os_atomic_set_long(&monitor->ll_failed, 1);
			break;
		}
		if (monitor->ll_excl) {
			/* exclusive event mode: one whole buffer per event, converted to the device format */
			if (w != WAIT_OBJECT_0)
				continue;
			const UINT32 n = monitor->ll_buffer_frames;
			if (!excl_buf)
				excl_buf = bzalloc((size_t)n * frame_bytes);
			AcquireSRWLockExclusive(&monitor->ll_lock);
			size_t fill = monitor->ll_fifo.size / frame_bytes;
			if (fill < min_fill)
				min_fill = fill;
			seen += n;
			if (seen >= window) {
				const size_t keep = (size_t)os_atomic_load_long(&monitor->ll_chunk) + n;
				if (min_fill != SIZE_MAX && min_fill > keep) {
					deque_pop_front(&monitor->ll_fifo, NULL, (min_fill - keep) * frame_bytes);
					fill -= min_fill - keep;
				}
				long c = os_atomic_load_long(&monitor->ll_chunk);
				os_atomic_set_long(&monitor->ll_chunk, c - c / 16);
				seen = 0;
				min_fill = SIZE_MAX;
			}
			const size_t take = fill < n ? fill : n;
			deque_pop_front(&monitor->ll_fifo, excl_buf, take * frame_bytes);
			ReleaseSRWLockExclusive(&monitor->ll_lock);
			memset((uint8_t *)excl_buf + take * frame_bytes, 0, (n - take) * frame_bytes);

			BYTE *out = NULL;
			hr = monitor->render->lpVtbl->GetBuffer(monitor->render, n, &out);
			if (FAILED(hr)) {
				os_atomic_set_long(&monitor->ll_failed, 1);
				break;
			}
			const size_t count = (size_t)n * monitor->channels;
			for (size_t i = 0; i < count; i++) {
				float v = excl_buf[i];
				v = v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
				switch (monitor->ll_excl) {
				case 1:
					((float *)out)[i] = v;
					break;
				case 2:
					((int16_t *)out)[i] = (int16_t)(v * 32767.0f);
					break;
				default:
					((int32_t *)out)[i] = (int32_t)((double)v * 2147483647.0);
					break;
				}
			}
			monitor->render->lpVtbl->ReleaseBuffer(monitor->render, n, 0);
			continue;
		}
		const UINT32 room = qmax > pad ? qmax - pad : 0;

		AcquireSRWLockExclusive(&monitor->ll_lock);
		size_t fill = monitor->ll_fifo.size / frame_bytes;
		if (fill < min_fill)
			min_fill = fill;
		if (w == WAIT_OBJECT_0)
			seen += monitor->ll_period; /* count device periods, not timeouts */
		if (seen >= window) {
			const size_t keep = (size_t)os_atomic_load_long(&monitor->ll_chunk) + monitor->ll_period;
			if (min_fill != SIZE_MAX && min_fill > keep) {
				deque_pop_front(&monitor->ll_fifo, NULL, (min_fill - keep) * frame_bytes);
				fill -= min_fill - keep;
			}
			/* let the chunk estimate decay slowly */
			long c = os_atomic_load_long(&monitor->ll_chunk);
			os_atomic_set_long(&monitor->ll_chunk, c - c / 16);
			seen = 0;
			min_fill = SIZE_MAX;
		}

		const UINT32 n = (UINT32)(fill < room ? fill : room);
		if (n) {
			BYTE *out = NULL;
			hr = monitor->render->lpVtbl->GetBuffer(monitor->render, n, &out);
			if (SUCCEEDED(hr)) {
				deque_pop_front(&monitor->ll_fifo, out, n * frame_bytes);
				hr = monitor->render->lpVtbl->ReleaseBuffer(monitor->render, n, 0);
			}
		}
		ReleaseSRWLockExclusive(&monitor->ll_lock);

		if (FAILED(hr)) {
			os_atomic_set_long(&monitor->ll_failed, 1);
			break;
		}
	}

	bfree(excl_buf);
	if (mm)
		AvRevertMmThreadCharacteristics(mm);
	return 0;
}

static void ll_start(struct audio_monitor *monitor)
{
	if (!monitor->ll || monitor->ll_thread)
		return;
	os_atomic_set_long(&monitor->ll_stop, 0);
	os_atomic_set_long(&monitor->ll_failed, 0);
	monitor->ll_thread = CreateThread(NULL, 0, ll_render_thread, monitor, 0, NULL);
	if (!monitor->ll_thread) {
		/* nothing would drain the queue: reconnect (and try again) on the next callback */
		warn("could not start low-latency render thread");
		os_atomic_set_long(&monitor->ll_failed, 1);
	}
}

static void ll_stop(struct audio_monitor *monitor)
{
	if (monitor->ll_thread) {
		os_atomic_set_long(&monitor->ll_stop, 1);
		SetEvent(monitor->ll_event);
		WaitForSingleObject(monitor->ll_thread, INFINITE);
		CloseHandle(monitor->ll_thread);
		monitor->ll_thread = NULL;
	}
	if (monitor->ll_event) {
		CloseHandle(monitor->ll_event);
		monitor->ll_event = NULL;
	}
	deque_free(&monitor->ll_fifo);
	monitor->ll = false;
	/* the failure was handled by tearing the stream down: let the next callback re-open it */
	os_atomic_set_long(&monitor->ll_failed, 0);
}

static bool audio_monitor_init_wasapi(struct audio_monitor *monitor)
{
	bool success = false;
	IMMDeviceEnumerator *immde = NULL;
	WAVEFORMATEX *wfex = NULL;
	UINT32 frames;
	HRESULT hr;

	/* ------------------------------------------ *
	 * Init device                                */

	hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&immde);
	if (FAILED(hr)) {
		warn("%s: Failed to create IMMDeviceEnumerator: %08lX", __FUNCTION__, hr);
		return false;
	}

	IMMDevice *device = NULL;
	const char *const id = obs->audio.monitoring_device_id;
	if (strcmp(id, "default") == 0) {
		hr = immde->lpVtbl->GetDefaultAudioEndpoint(immde, eRender, eConsole, &device);
	} else {
		wchar_t w_id[512];
		os_utf8_to_wcs(id, 0, w_id, 512);

		hr = immde->lpVtbl->GetDevice(immde, w_id, &device);
	}

	if (FAILED(hr)) {
		warn("%s: Failed to get device: %08lX", __FUNCTION__, hr);
		goto fail;
	}

	/* ------------------------------------------ *
	 * Init client                                */

	hr = device->lpVtbl->Activate(device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&monitor->client);
	device->lpVtbl->Release(device);
	if (FAILED(hr)) {
		warn("%s: Failed to activate device: %08lX", __FUNCTION__, hr);
		goto fail;
	}

	hr = monitor->client->lpVtbl->GetMixFormat(monitor->client, &wfex);
	if (FAILED(hr)) {
		warn("%s: Failed to get mix format: %08lX", __FUNCTION__, hr);
		goto fail;
	}

	monitor->ll_excl = 0;
	if (obs->audio.monitoring_exclusive && try_init_exclusive(monitor, immde, id, wfex))
		monitor->ll = true;
	else
		monitor->ll = try_init_low_latency(monitor, wfex);
	if (!monitor->ll) {
		/* The device has no short engine period: still drive it from its own event with a
		 * bounded queue (the stock path lets the queue - and the latency - grow). */
		HANDLE ev = CreateEvent(NULL, FALSE, FALSE, NULL);
		hr = ev ? monitor->client->lpVtbl->Initialize(monitor->client, AUDCLNT_SHAREMODE_SHARED,
							      AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, wfex, NULL)
			: E_FAIL;
		if (SUCCEEDED(hr))
			hr = monitor->client->lpVtbl->SetEventHandle(monitor->client, ev);
		if (SUCCEEDED(hr)) {
			REFERENCE_TIME def = 0;
			monitor->client->lpVtbl->GetDevicePeriod(monitor->client, &def, NULL);
			monitor->ll_event = ev;
			monitor->ll_period = (UINT32)util_mul_div64((uint64_t)def, wfex->nSamplesPerSec, 10000000);
			if (!monitor->ll_period)
				monitor->ll_period = wfex->nSamplesPerSec / 100;
			InitializeSRWLock(&monitor->ll_lock);
			monitor->ll = true;
			info("output: event-driven, period %u frames (%.2f ms)", monitor->ll_period,
			     monitor->ll_period * 1000.0 / wfex->nSamplesPerSec);
		} else {
			if (ev)
				CloseHandle(ev);
			/* last resort: the stock push mode (needs a fresh client) */
			monitor->client->lpVtbl->Release(monitor->client);
			monitor->client = NULL;
			IMMDevice *dev2 = NULL;
			if (!id || strcmp(id, "default") == 0) {
				hr = immde->lpVtbl->GetDefaultAudioEndpoint(immde, eRender, eConsole, &dev2);
			} else {
				wchar_t w_id2[512];
				os_utf8_to_wcs(id, 0, w_id2, 512);
				hr = immde->lpVtbl->GetDevice(immde, w_id2, &dev2);
			}
			if (SUCCEEDED(hr)) {
				hr = dev2->lpVtbl->Activate(dev2, &IID_IAudioClient, CLSCTX_ALL, NULL,
							    (void **)&monitor->client);
				dev2->lpVtbl->Release(dev2);
			}
			if (SUCCEEDED(hr))
				hr = monitor->client->lpVtbl->Initialize(monitor->client, AUDCLNT_SHAREMODE_SHARED, 0,
									 10000000, 0, wfex, NULL);
			if (FAILED(hr)) {
				warn("%s: Failed to initialize: %08lX", __FUNCTION__, hr);
				goto fail;
			}
		}
	}

	/* ------------------------------------------ *
	 * Init resampler                             */

	const struct audio_output_info *info = audio_output_get_info(obs->audio.audio);
	WAVEFORMATEXTENSIBLE *ext = (WAVEFORMATEXTENSIBLE *)wfex;
	struct resample_info from;
	struct resample_info to;

	from.samples_per_sec = info->samples_per_sec;
	from.speakers = info->speakers;
	from.format = AUDIO_FORMAT_FLOAT_PLANAR;

	to.samples_per_sec = (uint32_t)wfex->nSamplesPerSec;
	to.speakers = convert_speaker_layout(ext->dwChannelMask, wfex->nChannels);
	to.format = AUDIO_FORMAT_FLOAT;

	monitor->sample_rate = (uint32_t)wfex->nSamplesPerSec;
	monitor->channels = wfex->nChannels;
	monitor->resampler = audio_resampler_create(&to, &from);
	if (!monitor->resampler) {
		goto fail;
	}

	/* ------------------------------------------ *
	 * Init client                                */

	hr = monitor->client->lpVtbl->GetBufferSize(monitor->client, &frames);
	if (FAILED(hr)) {
		warn("%s: Failed to get buffer size: %08lX", __FUNCTION__, hr);
		goto fail;
	}
	monitor->ll_buffer_frames = frames;

	hr = monitor->client->lpVtbl->GetService(monitor->client, &IID_IAudioRenderClient, (void **)&monitor->render);
	if (FAILED(hr)) {
		warn("%s: Failed to get IAudioRenderClient: %08lX", __FUNCTION__, hr);
		goto fail;
	}

	if (monitor->ll_excl) {
		BYTE *silence = NULL;
		if (SUCCEEDED(monitor->render->lpVtbl->GetBuffer(monitor->render, frames, &silence)))
			monitor->render->lpVtbl->ReleaseBuffer(monitor->render, frames, AUDCLNT_BUFFERFLAGS_SILENT);
	}

	hr = monitor->client->lpVtbl->Start(monitor->client);
	if (FAILED(hr)) {
		warn("%s: Failed to start audio: %08lX", __FUNCTION__, hr);
		goto fail;
	}

	success = true;

fail:
	safe_release(immde);
	if (wfex)
		CoTaskMemFree(wfex);
	return success;
}

static void audio_monitor_free_for_reconnect(struct audio_monitor *monitor)
{
	ll_stop(monitor);

	if (monitor->client)
		monitor->client->lpVtbl->Stop(monitor->client);

	if (monitor->render) {
		monitor->render->lpVtbl->Release(monitor->render);
		monitor->render = NULL;
	}

	if (monitor->client) {
		monitor->client->lpVtbl->Stop(monitor->client);
		monitor->client->lpVtbl->Release(monitor->client);
		monitor->client = NULL;
	}

	audio_resampler_destroy(monitor->resampler);
	monitor->resampler = NULL;

	deque_free(&monitor->delay_buffer);
	da_free(monitor->buf);
}

static void on_audio_playback(void *param, obs_source_t *source, const struct audio_data *audio_data, bool muted)
{
	struct audio_monitor *monitor = param;
	uint8_t *resample_data[MAX_AV_PLANES];
	float vol = source->user_volume;
	uint32_t resample_frames;
	uint64_t ts_offset;
	bool success;
	BYTE *output;

	if (!TryAcquireSRWLockExclusive(&monitor->playback_mutex)) {
		return;
	}
	if (os_atomic_load_long(&source->activate_refs) == 0) {
		goto unlock;
	}

	if (os_atomic_load_long(&monitor->ll_failed)) {
		goto free_for_reconnect;
	}

	if (!monitor->client) {
		if (!audio_monitor_init_wasapi(monitor))
			goto free_for_reconnect;
		ll_start(monitor);
	}

	success = audio_resampler_resample(monitor->resampler, resample_data, &resample_frames, &ts_offset,
					   (const uint8_t *const *)audio_data->data, (uint32_t)audio_data->frames);
	if (!success) {
		goto unlock;
	}

	UINT32 pad = 0;
	HRESULT hr = monitor->client->lpVtbl->GetCurrentPadding(monitor->client, &pad);
	if (FAILED(hr)) {
		goto free_for_reconnect;
	}
	if (monitor->ll) {
		AcquireSRWLockShared(&monitor->ll_lock);
		pad += (UINT32)(monitor->ll_fifo.size / (monitor->channels * sizeof(float)));
		ReleaseSRWLockShared(&monitor->ll_lock);
	}

	bool decouple_audio = source->async_unbuffered && source->async_decoupled;

	if (monitor->source_has_video && !decouple_audio) {
		uint64_t ts = audio_data->timestamp - ts_offset;

		if (!process_audio_delay(monitor, (float **)(&resample_data[0]), &resample_frames, ts, pad)) {
			goto unlock;
		}
	}

	if (monitor->ll) {
		/* queue for the render thread (volume / mute applied here, like below) */
		float *data = (float *)resample_data[0];
		const size_t count = (size_t)resample_frames * monitor->channels;
		if (muted) {
			memset(data, 0, count * sizeof(float));
		} else if (!close_float(vol, 1.0f, EPSILON)) {
			for (size_t i = 0; i < count; i++)
				data[i] *= vol;
		}
		if ((long)resample_frames > os_atomic_load_long(&monitor->ll_chunk))
			os_atomic_set_long(&monitor->ll_chunk, (long)resample_frames);
		AcquireSRWLockExclusive(&monitor->ll_lock);
		deque_push_back(&monitor->ll_fifo, data, count * sizeof(float));
		ReleaseSRWLockExclusive(&monitor->ll_lock);
		goto unlock;
	}

	IAudioRenderClient *const render = monitor->render;
	hr = render->lpVtbl->GetBuffer(render, resample_frames, &output);
	if (FAILED(hr)) {
		goto free_for_reconnect;
	}

	if (!muted) {
		/* apply volume */
		if (!close_float(vol, 1.0f, EPSILON)) {
			register float *cur = (float *)resample_data[0];
			register float *end = cur + resample_frames * monitor->channels;

			while (cur < end)
				*(cur++) *= vol;
		}
		memcpy(output, resample_data[0], resample_frames * monitor->channels * sizeof(float));
	}

	hr = render->lpVtbl->ReleaseBuffer(render, resample_frames, muted ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
	if (FAILED(hr)) {
		goto free_for_reconnect;
	}

	goto unlock;

free_for_reconnect:
	audio_monitor_free_for_reconnect(monitor);
unlock:
	ReleaseSRWLockExclusive(&monitor->playback_mutex);
}

static inline void audio_monitor_free(struct audio_monitor *monitor)
{
	if (monitor->ignore)
		return;

	if (monitor->source) {
		obs_source_remove_audio_capture_callback(monitor->source, on_audio_playback, monitor);
	}

	ll_stop(monitor);

	if (monitor->client)
		monitor->client->lpVtbl->Stop(monitor->client);

	safe_release(monitor->client);
	safe_release(monitor->render);
	audio_resampler_destroy(monitor->resampler);
	deque_free(&monitor->delay_buffer);
	da_free(monitor->buf);
}

extern bool devices_match(const char *id1, const char *id2);

static bool audio_monitor_init(struct audio_monitor *monitor, obs_source_t *source)
{
	monitor->source = source;

	const char *id = obs->audio.monitoring_device_id;
	if (!id) {
		warn("%s: No device ID set", __FUNCTION__);
		return false;
	}

	if (source->info.output_flags & OBS_SOURCE_DO_NOT_SELF_MONITOR) {
		obs_data_t *s = obs_source_get_settings(source);
		const char *s_dev_id = obs_data_get_string(s, "device_id");
		bool match = devices_match(s_dev_id, id);
		obs_data_release(s);

		if (match) {
			monitor->ignore = true;
			return true;
		}
	}

	InitializeSRWLock(&monitor->playback_mutex);

	return audio_monitor_init_wasapi(monitor);
}

static void audio_monitor_init_final(struct audio_monitor *monitor)
{
	if (monitor->ignore)
		return;

	monitor->source_has_video = (monitor->source->info.output_flags & OBS_SOURCE_VIDEO) != 0;
	ll_start(monitor);
	obs_source_add_audio_capture_callback(monitor->source, on_audio_playback, monitor);
}

struct audio_monitor *audio_monitor_create(obs_source_t *source)
{
	struct audio_monitor monitor = {0};
	struct audio_monitor *out;

	if (!audio_monitor_init(&monitor, source)) {
		goto fail;
	}

	out = bmemdup(&monitor, sizeof(monitor));

	pthread_mutex_lock(&obs->audio.monitoring_mutex);
	da_push_back(obs->audio.monitors, &out);
	pthread_mutex_unlock(&obs->audio.monitoring_mutex);

	audio_monitor_init_final(out);
	return out;

fail:
	audio_monitor_free(&monitor);
	return NULL;
}

void audio_monitor_reset(struct audio_monitor *monitor)
{
	struct audio_monitor new_monitor = {0};
	bool success;

	AcquireSRWLockExclusive(&monitor->playback_mutex);
	success = audio_monitor_init(&new_monitor, monitor->source);
	ReleaseSRWLockExclusive(&monitor->playback_mutex);

	if (success) {
		obs_source_t *source = monitor->source;
		audio_monitor_free(monitor);
		*monitor = new_monitor;
		audio_monitor_init_final(monitor);
	} else {
		audio_monitor_free(&new_monitor);
	}
}

void audio_monitor_destroy(struct audio_monitor *monitor)
{
	if (monitor) {
		audio_monitor_free(monitor);

		pthread_mutex_lock(&obs->audio.monitoring_mutex);
		da_erase_item(obs->audio.monitors, &monitor);
		pthread_mutex_unlock(&obs->audio.monitoring_mutex);

		bfree(monitor);
	}
}
