/******************************************************************************
    Tools menu: "Set up singing stream" (karaoke-setup.cpp).

    This module used to be "DSP mode" (routing every program's sound through OBS by
    switching the Windows default playback device). That feature was removed. What
    remains of it is a one-time clean-up for computers it ran on: if it left Windows
    on the virtual cable, or had changed monitoring settings, they are put back.

    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include <obs-module.h>
#include <obs.hpp>
#include <obs-frontend-api.h>
#include <util/platform.h>

#include <string>

#include "default-device.hpp"
#include "karaoke-setup.hpp"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("dsp-mode", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Set up singing stream";
}

#define OLD_PC_SOURCE_NAME "DSP: PC 소리"

static std::string config_path(const char *file)
{
	char *p = obs_module_config_path(file);
	std::string s = p ? p : "";
	bfree(p);
	return s;
}

/* The removed DSP mode switched the default playback device to a virtual cable while OBS ran.
 * If OBS last stopped while it was switched, Windows would stay silent: switch it back. */
static void restore_old_default_device()
{
	const std::string f = config_path("dsp-mode.json");
	OBSDataAutoRelease d = obs_data_create_from_json_file_safe(f.c_str(), "bak");
	if (!d)
		return;
	if (obs_data_get_bool(d, "switched")) {
		DefaultDevices saved;
		saved.console = obs_data_get_string(d, "saved_console");
		saved.multimedia = obs_data_get_string(d, "saved_multimedia");
		saved.communications = obs_data_get_string(d, "saved_communications");
		bool ok = restore_default_playback(saved);
		const std::string phones = obs_data_get_string(d, "phones_id");
		if (!ok && !phones.empty())
			ok = set_default_playback(phones);
		blog(ok ? LOG_INFO : LOG_WARNING, "[singing setup] old DSP mode: default playback device %s",
		     ok ? "restored" : "could not be restored (set it in the Windows sound settings)");
	}
	os_unlink(f.c_str());
	os_unlink((f + ".bak").c_str());
}

/* Its speaker mode had changed the monitoring of some sources (saved in a file): put it back,
 * and remove the "PC sound" source older versions saved into scene collections. */
static void restore_old_scene_changes()
{
	const std::string f = config_path("speaker-monitoring.json");
	OBSDataAutoRelease saved = obs_data_create_from_json_file_safe(f.c_str(), "bak");
	if (saved) {
		for (obs_data_item_t *item = obs_data_first(saved); item; obs_data_item_next(&item)) {
			OBSSourceAutoRelease s = obs_get_source_by_name(obs_data_item_get_name(item));
			OBSDataAutoRelease entry = obs_data_item_get_obj(item);
			const auto was = (obs_monitoring_type)(entry ? obs_data_get_int(entry, "was")
								      : obs_data_item_get_int(item));
			const auto set = (obs_monitoring_type)(entry ? obs_data_get_int(entry, "set")
								      : (long long)OBS_MONITORING_TYPE_NONE);
			if (s && obs_source_get_monitoring_type(s) == set)
				obs_source_set_monitoring_type(s, was);
		}
		os_unlink(f.c_str());
		os_unlink((f + ".bak").c_str());
	}
	OBSSourceAutoRelease old = obs_get_source_by_name(OLD_PC_SOURCE_NAME);
	if (old)
		obs_source_remove(old);
}

static void on_event(enum obs_frontend_event event, void *)
{
	if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING || event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED)
		restore_old_scene_changes();
}

bool obs_module_load(void)
{
	restore_old_default_device();
	obs_frontend_add_tools_menu_item(obs_module_text("Karaoke"), karaoke_setup_open, nullptr);
	obs_frontend_add_event_callback(on_event, nullptr);
	return true;
}
