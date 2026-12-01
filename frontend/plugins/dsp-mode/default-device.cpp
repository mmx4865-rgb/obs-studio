/******************************************************************************
    Default playback device switching for the DSP mode.
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "default-device.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <util/windows/ComPtr.hpp>
#include <util/windows/CoTaskMemPtr.hpp>

/* IPolicyConfig: the (undocumented, long-stable) interface Windows' own Sound control panel
 * uses to change the default device; also used by SoundSwitch, EarTrumpet, AudioSwitcher. */
struct IPolicyConfigVox : public IUnknown {
	virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX **) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX **) = 0;
	virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX *, WAVEFORMATEX *) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void *) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void *) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY &, PROPVARIANT *) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY &, PROPVARIANT *) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR id, ERole role) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

static const GUID CLSID_PolicyConfigClientVox = {
	0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
static const GUID IID_IPolicyConfigVox = {
	0xf8679f50, 0x850a, 0x41cf, {0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8}};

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

static ComPtr<IMMDeviceEnumerator> enumerator()
{
	ComPtr<IMMDeviceEnumerator> en;
	CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
			 (void **)en.Assign());
	return en;
}

std::vector<PlaybackDevice> list_playback_devices()
{
	std::vector<PlaybackDevice> out;
	ComPtr<IMMDeviceEnumerator> en = enumerator();
	ComPtr<IMMDeviceCollection> coll;
	if (!en || FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, coll.Assign())))
		return out;
	UINT n = 0;
	coll->GetCount(&n);
	for (UINT i = 0; i < n; i++) {
		ComPtr<IMMDevice> dev;
		CoTaskMemPtr<wchar_t> id;
		if (FAILED(coll->Item(i, dev.Assign())) || FAILED(dev->GetId(&id)))
			continue;
		PlaybackDevice d;
		d.id = narrow(id);
		ComPtr<IPropertyStore> store;
		if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, store.Assign()))) {
			PROPVARIANT pv;
			PropVariantInit(&pv);
			if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR)
				d.name = narrow(pv.pwszVal);
			PropVariantClear(&pv);
		}
		if (d.name.empty())
			d.name = d.id;
		out.push_back(std::move(d));
	}
	return out;
}

static std::string default_for(IMMDeviceEnumerator *en, ERole role)
{
	ComPtr<IMMDevice> dev;
	CoTaskMemPtr<wchar_t> id;
	if (FAILED(en->GetDefaultAudioEndpoint(eRender, role, dev.Assign())) || FAILED(dev->GetId(&id)))
		return {};
	return narrow(id);
}

bool playback_device_active(const std::string &id)
{
	ComPtr<IMMDeviceEnumerator> en = enumerator();
	ComPtr<IMMDevice> dev;
	DWORD state = 0;
	if (!en || id.empty() || FAILED(en->GetDevice(widen(id).c_str(), dev.Assign())) || FAILED(dev->GetState(&state)))
		return false;
	return state == DEVICE_STATE_ACTIVE;
}

DefaultDevices get_default_playback()
{
	DefaultDevices d;
	ComPtr<IMMDeviceEnumerator> en = enumerator();
	if (!en)
		return d;
	d.console = default_for(en, eConsole);
	d.multimedia = default_for(en, eMultimedia);
	d.communications = default_for(en, eCommunications);
	return d;
}

static bool set_role(IPolicyConfigVox *pc, const std::string &id, ERole role)
{
	if (id.empty())
		return true;
	return SUCCEEDED(pc->SetDefaultEndpoint(widen(id).c_str(), role));
}

static ComPtr<IPolicyConfigVox> policy()
{
	ComPtr<IPolicyConfigVox> pc;
	CoCreateInstance(CLSID_PolicyConfigClientVox, nullptr, CLSCTX_ALL, IID_IPolicyConfigVox, (void **)pc.Assign());
	return pc;
}

bool set_default_playback(const std::string &id)
{
	ComPtr<IPolicyConfigVox> pc = policy();
	if (!pc)
		return false;
	bool ok = set_role(pc, id, eConsole);
	ok = set_role(pc, id, eMultimedia) && ok;
	ok = set_role(pc, id, eCommunications) && ok;
	return ok;
}

bool restore_default_playback(const DefaultDevices &d)
{
	ComPtr<IPolicyConfigVox> pc = policy();
	if (!pc)
		return false;
	bool ok = set_role(pc, d.console, eConsole);
	ok = set_role(pc, d.multimedia, eMultimedia) && ok;
	ok = set_role(pc, d.communications, eCommunications) && ok;
	return ok;
}

#else
std::vector<PlaybackDevice> list_playback_devices()
{
	return {};
}
DefaultDevices get_default_playback()
{
	return {};
}
bool set_default_playback(const std::string &)
{
	return false;
}
bool playback_device_active(const std::string &id)
{
	return !id.empty();
}
bool restore_default_playback(const DefaultDevices &)
{
	return false;
}
#endif
