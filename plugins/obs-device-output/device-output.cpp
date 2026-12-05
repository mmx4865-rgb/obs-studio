/******************************************************************************
    "Output to device" audio filter: sends a source's audio (e.g. a mic chain or a bus) to any
    Windows playback device - for example "CABLE Input" so Discord or a game can use it as a
    microphone - independently of OBS's single monitoring device.
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include <obs-module.h>
#include <util/platform.h>
#include <util/threading.h>

#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "clock-ring.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <avrt.h>
#include <audioclient.h>
#include <initguid.h> /* defines PKEY_Device_FriendlyName below */
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>
#include <util/windows/ComPtr.hpp>
#include <util/windows/CoTaskMemPtr.hpp>
#endif

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-device-output", "en-US")

#define S_DEVICE "device_id"
#define S_LEVEL "level_db"

struct device_output {
	obs_source_t *filter = nullptr;
	std::string name; /* for the log when used through the procs (no filter) */
	std::atomic<float> gain{1.0f};
	ClockRing ring;

	std::mutex mutex; // device id + worker lifetime (UI thread)
	std::string device_id;
	std::thread worker;
	std::atomic<bool> stop{false};
	std::atomic<bool> running{false};
	std::atomic<uint32_t> latency_frames{0};
	std::atomic<uint32_t> device_rate{0};
	std::string status; // guarded by mutex
};

static void set_status(device_output *d, const std::string &s)
{
	std::lock_guard<std::mutex> g(d->mutex);
	d->status = s;
}

#ifdef _WIN32
/* ------------------------------------------------------------------------------------------ */
/* WASAPI                                                                                       */

static std::string narrow(const wchar_t *w)
{
	if (!w)
		return {};
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	std::string s(n > 0 ? n - 1 : 0, '\0');
	if (n > 1)
		WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
	return s;
}

static std::wstring widen(const std::string &s)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	std::wstring w(n > 0 ? n - 1 : 0, L'\0');
	if (n > 1)
		MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
	return w;
}

struct DeviceEntry {
	std::string id, name;
};

static std::vector<DeviceEntry> list_render_devices()
{
	std::vector<DeviceEntry> out;
	ComPtr<IMMDeviceEnumerator> en;
	if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
				    (void **)en.Assign())))
		return out;
	ComPtr<IMMDeviceCollection> coll;
	if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, coll.Assign())))
		return out;
	UINT n = 0;
	coll->GetCount(&n);
	for (UINT i = 0; i < n; i++) {
		ComPtr<IMMDevice> dev;
		if (FAILED(coll->Item(i, dev.Assign())))
			continue;
		CoTaskMemPtr<wchar_t> id;
		if (FAILED(dev->GetId(&id)))
			continue;
		DeviceEntry e;
		e.id = narrow(id);
		ComPtr<IPropertyStore> store;
		if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, store.Assign()))) {
			PROPVARIANT pv;
			PropVariantInit(&pv);
			if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR)
				e.name = narrow(pv.pwszVal);
			PropVariantClear(&pv);
		}
		if (e.name.empty())
			e.name = e.id;
		out.push_back(std::move(e));
	}
	return out;
}

enum class SampleFmt { F32, I16, I24, I32 };

static bool parse_format(const WAVEFORMATEX *wf, SampleFmt &fmt)
{
	bool is_float = false;
	if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
		is_float = true;
	} else if (wf->wFormatTag == WAVE_FORMAT_PCM) {
		is_float = false;
	} else if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
		auto ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wf);
		if (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)
			is_float = true;
		else if (ext->SubFormat == KSDATAFORMAT_SUBTYPE_PCM)
			is_float = false;
		else
			return false;
	} else {
		return false;
	}
	switch (wf->wBitsPerSample) {
	case 32:
		fmt = is_float ? SampleFmt::F32 : SampleFmt::I32;
		return true;
	case 16:
		fmt = SampleFmt::I16;
		return !is_float;
	case 24:
		fmt = SampleFmt::I24;
		return !is_float;
	}
	return false;
}

static inline void put_sample(BYTE *p, SampleFmt f, float v)
{
	v = v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
	switch (f) {
	case SampleFmt::F32:
		*reinterpret_cast<float *>(p) = v;
		break;
	case SampleFmt::I16:
		*reinterpret_cast<int16_t *>(p) = (int16_t)lrintf(v * 32767.0f);
		break;
	case SampleFmt::I24: {
		const int32_t x = (int32_t)lrintf(v * 8388607.0f);
		p[0] = (BYTE)x;
		p[1] = (BYTE)(x >> 8);
		p[2] = (BYTE)(x >> 16);
		break;
	}
	case SampleFmt::I32:
		*reinterpret_cast<int32_t *>(p) = (int32_t)llrint((double)v * 2147483647.0);
		break;
	}
}

/* Open the device, play until stopped or the device goes away. */
static void render_device(device_output *d, const std::string &id)
{
	ComPtr<IMMDeviceEnumerator> en;
	if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
				    (void **)en.Assign())))
		return;
	ComPtr<IMMDevice> dev;
	if (FAILED(en->GetDevice(widen(id).c_str(), dev.Assign()))) {
		set_status(d, obs_module_text("StatusMissing"));
		return;
	}
	ComPtr<IAudioClient> client;
	if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)client.Assign())))
		return;
	CoTaskMemPtr<WAVEFORMATEX> wf;
	if (FAILED(client->GetMixFormat(&wf)))
		return;
	SampleFmt fmt;
	if (!parse_format(wf, fmt)) {
		set_status(d, obs_module_text("StatusFormat"));
		return;
	}
	const UINT rate = wf->nSamplesPerSec;
	const UINT channels = wf->nChannels;
	const UINT block = wf->nBlockAlign;
	const UINT bytes_per_sample = wf->wBitsPerSample / 8;

	HANDLE event = CreateEvent(nullptr, false, false, nullptr);
	UINT32 period = 0;
	bool ok = false;
	/* low-latency engine period when available (Windows 10+) */
	ComPtr<IAudioClient3> c3;
	if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, (void **)c3.Assign()))) {
		UINT32 def = 0, fund = 0, mn = 0, mx = 0;
		if (SUCCEEDED(c3->GetSharedModeEnginePeriod(wf, &def, &fund, &mn, &mx)) && fund) {
			/* ~5 ms is plenty for voice and safe for virtual cables */
			UINT32 want = rate / 200;
			want = (want + fund - 1) / fund * fund;
			period = want < mn ? mn : (want > mx ? mx : want);
			if (SUCCEEDED(c3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, wf,
								      nullptr))) {
				client = c3.Get();
				ok = true;
			}
		}
	}
	if (!ok) {
		client.Clear();
		if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)client.Assign())) ||
		    FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, wf,
					      nullptr))) {
			CloseHandle(event);
			set_status(d, obs_module_text("StatusFailed"));
			return;
		}
		REFERENCE_TIME def = 0;
		client->GetDevicePeriod(&def, nullptr);
		period = (UINT32)(def * rate / 10000000);
	}
	UINT32 frames = 0;
	client->GetBufferSize(&frames);
	client->SetEventHandle(event);
	ComPtr<IAudioRenderClient> render;
	if (FAILED(client->GetService(__uuidof(IAudioRenderClient), (void **)render.Assign())) ||
	    FAILED(client->Start())) {
		CloseHandle(event);
		set_status(d, obs_module_text("StatusFailed"));
		return;
	}
	d->device_rate = rate;
	d->running = true;
	set_status(d, std::string(obs_module_text("StatusPlaying")));
	blog(LOG_INFO, "[device-output] '%s': %u Hz, %u ch, period %u, buffer %u",
	     d->filter ? obs_source_get_name(d->filter) : d->name.c_str(), rate, channels, period, frames);

	ClockReader reader;
	std::vector<float> buf;
	const UINT32 keep = std::min<UINT32>(frames, std::max<UINT32>(period * 2, rate / 100));
	while (!d->stop) {
		if (WaitForSingleObject(event, 200) != WAIT_OBJECT_0)
			continue;
		UINT32 pad = 0;
		if (FAILED(client->GetCurrentPadding(&pad)))
			break; /* device removed */
		if (pad >= keep)
			continue;
		const UINT32 n = keep - pad;
		buf.resize((size_t)n * 2);
		reader.read(d->ring, buf.data(), n, rate);
		BYTE *p = nullptr;
		if (FAILED(render->GetBuffer(n, &p)))
			continue;
		const float g = d->gain.load(std::memory_order_relaxed);
		for (UINT32 i = 0; i < n; i++) {
			for (UINT32 c = 0; c < channels; c++) {
				float v = channels == 1 ? (buf[i * 2] + buf[i * 2 + 1]) * 0.5f
							: (c < 2 ? buf[i * 2 + c] : 0.0f);
				put_sample(p + (size_t)i * block + (size_t)c * bytes_per_sample, fmt, v * g);
			}
		}
		render->ReleaseBuffer(n, 0);
		d->latency_frames =
			(uint32_t)(reader.fill * rate / std::max<uint32_t>(1, d->ring.src_rate.load()) + keep);
	}
	client->Stop();
	CloseHandle(event);
	d->running = false;
}

static void worker_main(device_output *d, std::string id)
{
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	DWORD task = 0;
	HANDLE av = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
	os_set_thread_name("device-output");
	while (!d->stop) {
		render_device(d, id);
		/* device missing or lost: retry */
		for (int i = 0; i < 20 && !d->stop; i++)
			os_sleep_ms(50);
	}
	if (av)
		AvRevertMmThreadCharacteristics(av);
	CoUninitialize();
}
#endif

/* ------------------------------------------------------------------------------------------ */

static void stop_worker(device_output *d)
{
	if (d->worker.joinable()) {
		d->stop = true;
		d->worker.join();
	}
	d->stop = false;
}

static void start_worker(device_output *d, const std::string &id)
{
	stop_worker(d);
	d->device_id = id;
	set_status(d, id.empty() ? "" : obs_module_text("StatusOpening"));
#ifdef _WIN32
	if (!id.empty())
		d->worker = std::thread(worker_main, d, id);
#else
	if (!id.empty())
		set_status(d, "Windows only");
#endif
}

static const char *dout_name(void *)
{
	return obs_module_text("DeviceOutput");
}

static void dout_update(void *data, obs_data_t *settings)
{
	auto *d = static_cast<device_output *>(data);
	const double db = obs_data_get_double(settings, S_LEVEL);
	d->gain = db <= -60.0 ? 0.0f : (float)pow(10.0, db / 20.0);
	const std::string id = obs_data_get_string(settings, S_DEVICE);
	if (id != d->device_id || (!id.empty() && !d->worker.joinable()))
		start_worker(d, id);
}

static void *dout_create(obs_data_t *settings, obs_source_t *filter)
{
	auto *d = new device_output();
	d->filter = filter;
	dout_update(d, settings);
	return d;
}

static void dout_destroy(void *data)
{
	auto *d = static_cast<device_output *>(data);
	stop_worker(d);
	delete d;
}

static struct obs_audio_data *dout_filter_audio(void *data, struct obs_audio_data *audio)
{
	auto *d = static_cast<device_output *>(data);
	const size_t channels = audio_output_get_channels(obs_get_audio());
	const uint32_t rate = audio_output_get_sample_rate(obs_get_audio());
	const float *planes[2] = {reinterpret_cast<const float *>(audio->data[0]),
				  channels > 1 ? reinterpret_cast<const float *>(audio->data[1]) : nullptr};
	d->ring.write(planes, channels, audio->frames, rate);
	return audio; /* the source itself is left untouched */
}

static void dout_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, S_DEVICE, "");
	obs_data_set_default_double(settings, S_LEVEL, 0.0);
}

static bool refresh_clicked(obs_properties_t *, obs_property_t *, void *)
{
	return true; /* rebuilds the properties (device list, status) */
}

static obs_properties_t *dout_properties(void *data)
{
	auto *d = static_cast<device_output *>(data);
	obs_properties_t *props = obs_properties_create();
	obs_property_t *list = obs_properties_add_list(props, S_DEVICE, obs_module_text("Device"), OBS_COMBO_TYPE_LIST,
						       OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(list, obs_module_text("None"), "");
#ifdef _WIN32
	for (auto &e : list_render_devices())
		obs_property_list_add_string(list, e.name.c_str(), e.id.c_str());
#endif
	obs_property_t *lvl =
		obs_properties_add_float_slider(props, S_LEVEL, obs_module_text("Level"), -60.0, 12.0, 0.1);
	obs_property_float_set_suffix(lvl, " dB");

	std::string status;
	if (d) {
		std::lock_guard<std::mutex> g(d->mutex);
		status = d->status;
	}
	if (d && d->running && d->device_rate) {
		char buf[96];
		snprintf(buf, sizeof(buf), "  (%s %.1f ms)", obs_module_text("Latency"),
			 d->latency_frames.load() * 1000.0 / d->device_rate.load());
		status += buf;
	}
	obs_property_t *st = obs_properties_add_text(props, "status", status.c_str(), OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(st, true);
	obs_properties_add_button(props, "refresh", obs_module_text("Refresh"), refresh_clicked);
	obs_property_t *info = obs_properties_add_text(props, "info", obs_module_text("Info"), OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(info, true);
	return props;
}

/* ------------------------------------------------------------------------------------------ */
/* Procedures for other plug-ins ("Send to input device" with a virtual-cable target):
 *   device_output_open(string device_id, string name, out ptr handle)
 *   device_output_write(ptr handle, ptr audio, float gain)   audio = obs_audio_data*, any thread
 *   device_output_close(ptr handle)
 *   device_output_devices(out string list)                  "id\tname\n" per render device
 *   device_output_status(ptr handle, out string status)                                       */

static void proc_open(void *, calldata_t *cd)
{
	auto *d = new device_output();
	const char *name = calldata_string(cd, "name");
	d->name = name ? name : "";
	const char *id = calldata_string(cd, "device_id");
	start_worker(d, id ? id : "");
	calldata_set_ptr(cd, "handle", d);
}

static void proc_write(void *, calldata_t *cd)
{
	auto *d = static_cast<device_output *>(calldata_ptr(cd, "handle"));
	auto *audio = static_cast<struct obs_audio_data *>(calldata_ptr(cd, "audio"));
	if (!d || !audio || !audio->frames)
		return;
	d->gain = (float)calldata_float(cd, "gain");
	dout_filter_audio(d, audio);
}

static void proc_close(void *, calldata_t *cd)
{
	auto *d = static_cast<device_output *>(calldata_ptr(cd, "handle"));
	if (!d)
		return;
	stop_worker(d);
	delete d;
}

static void proc_devices(void *, calldata_t *cd)
{
	std::string list;
#ifdef _WIN32
	for (auto &e : list_render_devices())
		list += e.id + "\t" + e.name + "\n";
#endif
	calldata_set_string(cd, "list", list.c_str());
}

static void proc_status(void *, calldata_t *cd)
{
	auto *d = static_cast<device_output *>(calldata_ptr(cd, "handle"));
	std::string st;
	if (d) {
		std::lock_guard<std::mutex> g(d->mutex);
		st = d->status;
	}
	calldata_set_string(cd, "status", st.c_str());
}

bool obs_module_load(void)
{
	proc_handler_t *ph = obs_get_proc_handler();
	proc_handler_add(ph, "void device_output_open(string device_id, string name, out ptr handle)", proc_open,
			 nullptr);
	proc_handler_add(ph, "void device_output_write(ptr handle, ptr audio, float gain)", proc_write, nullptr);
	proc_handler_add(ph, "void device_output_close(ptr handle)", proc_close, nullptr);
	proc_handler_add(ph, "void device_output_devices(out string list)", proc_devices, nullptr);
	proc_handler_add(ph, "void device_output_status(ptr handle, out string status)", proc_status, nullptr);

	struct obs_source_info info = {};
	info.id = "audio_device_output";
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_AUDIO;
	info.get_name = dout_name;
	info.create = dout_create;
	info.destroy = dout_destroy;
	info.update = dout_update;
	info.get_defaults = dout_defaults;
	info.get_properties = dout_properties;
	info.filter_audio = dout_filter_audio;
	obs_register_source(&info);
	return true;
}
