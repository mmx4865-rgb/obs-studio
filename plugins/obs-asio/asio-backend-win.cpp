/******************************************************************************
    ASIO driver access on Windows: drivers are COM objects registered under
    HKLM\SOFTWARE\ASIO. One driver at a time per process (ASIO callbacks carry
    no context), so the listener is global.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "asio-backend.hpp"
#include "asio-abi.h"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>

#include <atomic>
#include <cstdio>

namespace vox_asio {

static std::atomic<Listener *> g_listener{nullptr};
static std::atomic<bool> g_time_info{false};

static void cb_buffer_switch(long index, ASIOBool)
{
	if (Listener *l = g_listener.load())
		l->OnBufferSwitch(index);
}

static ASIOTime *cb_buffer_switch_time_info(ASIOTime *params, long index, ASIOBool direct)
{
	cb_buffer_switch(index, direct);
	return params;
}

static void cb_sample_rate_changed(ASIOSampleRate)
{
	if (Listener *l = g_listener.load())
		l->OnResetRequest();
}

static long cb_asio_message(long selector, long value, void *, double *)
{
	Listener *l = g_listener.load();
	switch (selector) {
	case kAsioSelectorSupported:
		return value == kAsioEngineVersion || value == kAsioResetRequest || value == kAsioBufferSizeChange ||
		       value == kAsioResyncRequest || value == kAsioLatenciesChanged || value == kAsioSupportsTimeInfo;
	case kAsioEngineVersion:
		return 2;
	case kAsioResetRequest:
	case kAsioBufferSizeChange:
		if (l)
			l->OnResetRequest();
		return 1;
	case kAsioResyncRequest:
		return 1;
	case kAsioLatenciesChanged:
		if (l)
			l->OnLatenciesChanged();
		return 1;
	case kAsioSupportsTimeInfo:
		/* some drivers only ever call bufferSwitchTimeInfo: both lead to the same place */
		return g_time_info.load() ? 1 : 0;
	}
	return 0;
}

static ASIOCallbacks g_callbacks = {cb_buffer_switch, cb_sample_rate_changed, cb_asio_message,
				    cb_buffer_switch_time_info};

struct DriverEntry {
	std::string name;
	CLSID clsid;
};

static std::string wide_to_utf8(const wchar_t *w)
{
	char *out = nullptr;
	os_wcs_to_utf8_ptr(w, 0, &out);
	std::string s = out ? out : "";
	bfree(out);
	return s;
}

static std::vector<DriverEntry> enumerate_drivers()
{
	std::vector<DriverEntry> list;
	HKEY root = nullptr;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ | KEY_WOW64_64KEY, &root) != ERROR_SUCCESS)
		return list;
	for (DWORD i = 0;; i++) {
		wchar_t key[256];
		DWORD key_len = 256;
		if (RegEnumKeyExW(root, i, key, &key_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
			break;
		HKEY sub = nullptr;
		if (RegOpenKeyExW(root, key, 0, KEY_READ | KEY_WOW64_64KEY, &sub) != ERROR_SUCCESS)
			continue;
		wchar_t clsid_str[128];
		DWORD size = sizeof(clsid_str);
		DWORD type = 0;
		if (RegQueryValueExW(sub, L"CLSID", nullptr, &type, (LPBYTE)clsid_str, &size) == ERROR_SUCCESS &&
		    type == REG_SZ) {
			clsid_str[127] = 0;
			CLSID clsid;
			if (SUCCEEDED(CLSIDFromString(clsid_str, &clsid)))
				list.push_back({wide_to_utf8(key), clsid});
		}
		RegCloseKey(sub);
	}
	RegCloseKey(root);
	return list;
}

class WinBackend : public Backend {
	IASIO *drv = nullptr;
	bool buffers = false;
	bool running = false;
	bool output_ready = false;
	bool com_init = false;

public:
	~WinBackend() override { Close(); }

	std::vector<std::string> ListDrivers() override
	{
		std::vector<std::string> names;
		for (auto &e : enumerate_drivers())
			names.push_back(e.name);
		return names;
	}

	bool Open(const std::string &name, std::string &error) override
	{
		Close();
		const CLSID *clsid = nullptr;
		auto list = enumerate_drivers();
		for (auto &e : list)
			if (e.name == name)
				clsid = &e.clsid;
		if (!clsid) {
			error = "driver not installed";
			return false;
		}
		HRESULT hr = CoCreateInstance(*clsid, nullptr, CLSCTX_INPROC_SERVER, *clsid, (void **)&drv);
		if (hr == CO_E_NOTINITIALIZED) {
			com_init = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
			hr = CoCreateInstance(*clsid, nullptr, CLSCTX_INPROC_SERVER, *clsid, (void **)&drv);
		}
		if (FAILED(hr) || !drv) {
			drv = nullptr;
			if (com_init) {
				CoUninitialize();
				com_init = false;
			}
			char buf[64];
			snprintf(buf, sizeof(buf), "could not load the driver (%08lX)", (unsigned long)hr);
			error = buf;
			return false;
		}
		HWND wnd = (HWND)obs_frontend_get_main_window_handle();
		if (!wnd)
			wnd = GetDesktopWindow();
		if (!drv->init(wnd)) {
			char msg[128] = {};
			drv->getErrorMessage(msg);
			msg[127] = 0;
			error = msg[0] ? msg : "the driver failed to start";
			drv->Release();
			drv = nullptr;
			return false;
		}
		return true;
	}

	void Close() override
	{
		if (drv) {
			Stop();
			DisposeBuffers();
			drv->Release();
			drv = nullptr;
		}
		if (com_init) {
			CoUninitialize();
			com_init = false;
		}
	}

	bool IsOpen() const override { return drv != nullptr; }

	void GetChannels(long &in, long &out) override
	{
		in = out = 0;
		if (drv && drv->getChannels(&in, &out) != ASE_OK)
			in = out = 0;
	}

	void GetBufferSize(long &mn, long &mx, long &pref, long &gran) override
	{
		mn = mx = pref = gran = 0;
		if (drv)
			drv->getBufferSize(&mn, &mx, &pref, &gran);
	}

	bool SetSampleRate(double rate) override
	{
		if (!drv)
			return false;
		double cur = 0;
		if (drv->getSampleRate(&cur) == ASE_OK && cur == rate)
			return true;
		if (drv->canSampleRate(rate) != ASE_OK)
			return false;
		return drv->setSampleRate(rate) == ASE_OK;
	}

	double GetSampleRate() override
	{
		double r = 0;
		if (drv && drv->getSampleRate(&r) != ASE_OK)
			r = 0;
		return r;
	}

	ChannelInfo GetChannelInfo(long ch, bool input) override
	{
		ChannelInfo out;
		if (!drv)
			return out;
		ASIOChannelInfo info = {};
		info.channel = ch;
		info.isInput = input ? 1 : 0;
		if (drv->getChannelInfo(&info) == ASE_OK) {
			info.name[31] = 0;
			out.name = info.name;
			out.type = info.type;
		}
		return out;
	}

	bool CreateBuffers(std::vector<BufferSlot> &slots, long size, Listener *l, std::string &error) override
	{
		if (!drv || slots.empty())
			return false;
		DisposeBuffers();
		std::vector<ASIOBufferInfo> infos(slots.size());
		for (size_t i = 0; i < slots.size(); i++) {
			infos[i].isInput = slots[i].input ? 1 : 0;
			infos[i].channelNum = slots[i].channel;
		}
		g_time_info = false;
		g_listener = l;
		ASIOError err = drv->createBuffers(infos.data(), (long)infos.size(), size, &g_callbacks);
		if (err != ASE_OK) {
			char buf[64];
			snprintf(buf, sizeof(buf), "createBuffers failed (%ld)", (long)err);
			error = buf;
			g_listener = nullptr;
			return false;
		}
		for (size_t i = 0; i < slots.size(); i++) {
			slots[i].buffers[0] = infos[i].buffers[0];
			slots[i].buffers[1] = infos[i].buffers[1];
		}
		buffers = true;
		output_ready = drv->outputReady() == ASE_OK;
		return true;
	}

	void DisposeBuffers() override
	{
		if (drv && buffers) {
			Stop();
			drv->disposeBuffers();
			buffers = false;
		}
		g_listener = nullptr;
	}

	bool Start() override
	{
		if (!drv || !buffers)
			return false;
		running = drv->start() == ASE_OK;
		return running;
	}

	void Stop() override
	{
		if (drv && running) {
			drv->stop(); /* no callback runs after this returns */
			running = false;
		}
	}

	void GetLatencies(long &in, long &out) override
	{
		in = out = 0;
		if (drv)
			drv->getLatencies(&in, &out);
	}

	void OutputReady() override
	{
		if (output_ready && drv)
			drv->outputReady();
	}

	void ControlPanel() override
	{
		if (drv)
			drv->controlPanel();
	}
};

std::unique_ptr<Backend> CreateBackend()
{
	return std::make_unique<WinBackend>();
}

} // namespace vox_asio
