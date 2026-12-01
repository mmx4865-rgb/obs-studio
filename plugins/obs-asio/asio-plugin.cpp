/******************************************************************************
    "ASIO Input" source and "Output to ASIO" filter.

    ASIO Input: channels of the ASIO driver as an OBS audio source. With direct
    monitoring on, the voice (after its filters, VST effects included) goes to
    the chosen ASIO output channels in the same buffer switch it was recorded in.

    Output to ASIO: sends the audio at this point of any source's filter chain
    (music, a bus return, the master...) to ASIO output channels, so everything
    can be heard through the ASIO device next to the direct monitoring - and
    routed further (e.g. an interface's loopback channel for voice chat).

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "asio-host.hpp"
#include "tap-relay.hpp"

#include <obs-module.h>

#include <cmath>
#include <cstring>
#include <string>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-asio", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "ASIO input and output";
}

using namespace vox_asio;

#define S_DRIVER "asio_driver"
#define S_BUFFER "asio_buffer"
#define S_IN_LEFT "input_left"
#define S_IN_RIGHT "input_right"
#define S_MONITOR "direct_monitor"
#define S_MONITOR_OUT "monitor_out"
#define S_OUT "output"
#define S_LEVEL "level_db"

#define T(x) obs_module_text(x)

/* output selection: channel | (mono ? MONO_FLAG : 0), -1 = none */
#define MONO_FLAG 0x10000

static void apply_output(Feed &f, long long sel)
{
	const int old_l = f.out_left, old_r = f.out_right;
	if (sel < 0) {
		f.out_left = -1;
		f.out_right = -1;
	} else if (sel & MONO_FLAG) {
		f.out_left = (int)(sel & 0xffff);
		f.out_right = -1;
	} else {
		f.out_left = (int)sel;
		f.out_right = (int)sel + 1;
	}
	if (f.out_left != old_l || f.out_right != old_r)
		f.RequestReset(); /* don't play what queued up while it went nowhere */
}

static std::string replace_all(std::string s, const char *key, const std::string &val)
{
	for (size_t p = s.find(key); p != std::string::npos; p = s.find(key, p + val.size()))
		s.replace(p, strlen(key), val);
	return s;
}

static std::string status_text()
{
	char buf[64];
	const Status st = Host::Get().GetStatus();
	switch (st.state) {
	case Status::Closed:
	case Status::NoDriver:
		return T("Status.NoDriver");
	case Status::Error:
		return replace_all(T("Status.Error"), "%1", st.error);
	case Status::Idle:
		return T("Status.Idle");
	case Status::Running: {
		std::string s = T("Status.Running");
		snprintf(buf, sizeof(buf), "%.0f", st.rate);
		s = replace_all(s, "%1", buf);
		snprintf(buf, sizeof(buf), "%ld", st.buffer);
		s = replace_all(s, "%2", buf);
		snprintf(buf, sizeof(buf), "%.2f", st.rate > 0 ? st.buffer * 1000.0 / st.rate : 0.0);
		s = replace_all(s, "%3", buf);
		snprintf(buf, sizeof(buf), "%.1f", st.rate > 0 ? st.in_latency * 1000.0 / st.rate : 0.0);
		s = replace_all(s, "%4", buf);
		snprintf(buf, sizeof(buf), "%.1f", st.rate > 0 ? st.out_latency * 1000.0 / st.rate : 0.0);
		s = replace_all(s, "%5", buf);
		if (st.resampled)
			s += "\n" + std::string(T("Status.Resampled"));
		return s;
	}
	}
	return "";
}

/* ---------------------------------------------------------------------------------------- */
/* shared driver properties                                                                  */

static bool control_panel_clicked(obs_properties_t *, obs_property_t *, void *)
{
	Host::Get().OpenControlPanel();
	return false;
}

static bool refresh_clicked(obs_properties_t *props, obs_property_t *, void *)
{
	obs_property_set_description(obs_properties_get(props, "status"), status_text().c_str());
	return true; /* rebuild (channel lists) */
}

static void add_driver_props(obs_properties_t *props)
{
	obs_property_t *d =
		obs_properties_add_list(props, S_DRIVER, T("Driver"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(d, T("Driver.None"), "");
	for (const std::string &name : Host::Get().ListDrivers())
		obs_property_list_add_string(d, name.c_str(), name.c_str());

	obs_property_t *b =
		obs_properties_add_list(props, S_BUFFER, T("BufferSize"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(b, T("BufferSize.Default"), 0);
	for (long n : Host::Get().BufferChoices()) {
		char label[64];
		snprintf(label, sizeof(label), "%ld (%.2f ms)", n,
			 n * 1000.0 / audio_output_get_sample_rate(obs_get_audio()));
		obs_property_list_add_int(b, label, n);
	}

	obs_properties_add_button(props, "control_panel", T("ControlPanel"), control_panel_clicked);
	obs_properties_add_button(props, "refresh", T("Refresh"), refresh_clicked);
	obs_property_t *st = obs_properties_add_text(props, "status", status_text().c_str(), OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(st, true);
	obs_property_t *info = obs_properties_add_text(props, "info_shared", T("Info.Shared"), OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(info, true);
}

static void fill_output_list(obs_property_t *list, bool allow_none)
{
	if (allow_none)
		obs_property_list_add_int(list, T("Output.None"), -1);
	const std::vector<std::string> names = Host::Get().OutputNames();
	for (size_t i = 0; i + 1 < names.size(); i += 2) {
		std::string label = names[i] + " + " + names[i + 1];
		obs_property_list_add_int(list, label.c_str(), (long long)i);
	}
	for (size_t i = 0; i < names.size(); i++) {
		std::string label = names[i] + " (" + T("Mono") + ")";
		obs_property_list_add_int(list, label.c_str(), (long long)(i | MONO_FLAG));
	}
}

/* settings carry the shared driver / buffer: show the current ones, apply edits */
static void driver_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, S_DRIVER, Host::Get().Driver().c_str());
	obs_data_set_default_int(settings, S_BUFFER, Host::Get().BufferPref());
}

/* What a source/filter last saw in its own settings for the shared driver / buffer: only a change
 * there (the user picking another one in this dialog) is applied, so values stored by other
 * sources, or loaded from a scene collection, never override the shared choice. */
struct DriverSeen {
	bool init = false;
	std::string driver;
	long long buffer = 0;
};

static void apply_driver_settings(obs_data_t *settings, DriverSeen &seen)
{
	Host &h = Host::Get();
	const std::string d = obs_data_get_string(settings, S_DRIVER);
	const long long b = obs_data_get_int(settings, S_BUFFER);
	if (!seen.init) {
		seen.init = true;
		if (h.Driver().empty() && !d.empty()) /* first use, or the plugin config was lost */
			h.SetDriver(d);
	} else {
		if (d != seen.driver)
			h.SetDriver(d);
		if (b != seen.buffer)
			h.SetBufferPref((long)b);
	}
	/* show the shared values next time this dialog opens */
	obs_data_set_string(settings, S_DRIVER, h.Driver().c_str());
	obs_data_set_int(settings, S_BUFFER, h.BufferPref());
	seen.driver = h.Driver();
	seen.buffer = h.BufferPref();
}

/* ---------------------------------------------------------------------------------------- */
/* ASIO Input                                                                                */

struct asio_input {
	obs_source_t *source;
	InputClient client;
	std::shared_ptr<Feed> monitor;
	std::atomic<bool> monitor_on{false};
	bool feed_added = false;
	TapRelay relay; /* driver thread: voice handed over by a "send only" Bus Send */
	DriverSeen seen;
	bool monitor_was_on = false;
};

static void monitor_push(asio_input *s, const uint8_t *const *data, uint32_t frames, bool muted)
{
	/* OBS monitoring of this source would play the same voice a second time */
	if (obs_source_get_monitoring_type(s->source) != OBS_MONITORING_TYPE_NONE)
		return;
	const float gain = muted ? 0.0f : obs_source_get_volume(s->source);
	s->monitor->Push(data, audio_output_get_channels(obs_get_audio()), frames, gain);
}

static void input_audio_cb(void *param, obs_source_t *, const struct audio_data *audio, bool muted)
{
	auto *s = static_cast<asio_input *>(param);
	struct audio_data tapped;
	const bool use_tap = s->relay.Take(tapped);
	if (!s->monitor_on)
		return;
	if (use_tap) {
		if (tapped.frames)
			monitor_push(s, tapped.data, tapped.frames, muted);
		return;
	}
	if (audio && audio->frames)
		monitor_push(s, audio->data, audio->frames, muted);
}

static void input_send_tap(void *param, calldata_t *cd)
{
	auto *s = static_cast<asio_input *>(param);
	if (s->monitor_on)
		s->relay.Tap(static_cast<struct obs_audio_data *>(calldata_ptr(cd, "audio")));
}

static const char *input_name(void *)
{
	return T("AsioInput");
}

static void input_update(void *data, obs_data_t *settings)
{
	auto *s = static_cast<asio_input *>(data);
	apply_driver_settings(settings, s->seen);
	s->client.ch_left = (int)obs_data_get_int(settings, S_IN_LEFT);
	s->client.ch_right = (int)obs_data_get_int(settings, S_IN_RIGHT);
	const bool mon = obs_data_get_bool(settings, S_MONITOR);
	apply_output(*s->monitor, mon ? obs_data_get_int(settings, S_MONITOR_OUT) : -1);
	s->monitor_on = mon;
	if (!s->feed_added) {
		Host::Get().AddFeed(s->monitor);
		s->feed_added = true;
	}
	/* turned on by the user: OBS monitoring of the same voice would be heard twice (while it
	 * stays on - e.g. restored from a saved collection - direct monitoring holds off instead) */
	if (mon && !s->monitor_was_on && s->feed_added &&
	    obs_source_get_monitoring_type(s->source) != OBS_MONITORING_TYPE_NONE)
		obs_source_set_monitoring_type(s->source, OBS_MONITORING_TYPE_NONE);
	s->monitor_was_on = mon;
	Host::Get().ChannelsChanged();
}

static void *input_create(obs_data_t *settings, obs_source_t *source)
{
	auto *s = new asio_input();
	s->source = source;
	s->client.source = source;
	s->monitor = std::make_shared<Feed>(std::string(obs_source_get_name(source)) + " (direct monitoring)");
	input_update(s, settings);

	signal_handler_t *sh = obs_source_get_signal_handler(source);
	signal_handler_add(sh, "void bus_send_tap(ptr audio)");
	signal_handler_connect(sh, "bus_send_tap", input_send_tap, s);
	obs_source_add_audio_capture_callback(source, input_audio_cb, s);
	Host::Get().AddInput(&s->client);
	return s;
}

static void input_destroy(void *data)
{
	auto *s = static_cast<asio_input *>(data);
	Host::Get().RemoveInput(&s->client); /* no more audio from the driver after this */
	obs_source_remove_audio_capture_callback(s->source, input_audio_cb, s);
	signal_handler_disconnect(obs_source_get_signal_handler(s->source), "bus_send_tap", input_send_tap, s);
	Host::Get().RemoveFeed(s->monitor);
	delete s;
}

static void input_defaults(obs_data_t *settings)
{
	driver_defaults(settings);
	obs_data_set_default_int(settings, S_IN_LEFT, 0);
	obs_data_set_default_int(settings, S_IN_RIGHT, -1);
	obs_data_set_default_bool(settings, S_MONITOR, false);
	obs_data_set_default_int(settings, S_MONITOR_OUT, 0);
}

static bool monitor_toggled(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	obs_property_set_visible(obs_properties_get(props, S_MONITOR_OUT), obs_data_get_bool(settings, S_MONITOR));
	return true;
}

static obs_properties_t *input_properties(void *)
{
	obs_properties_t *props = obs_properties_create();
	add_driver_props(props);

	const std::vector<std::string> names = Host::Get().InputNames();
	obs_property_t *l =
		obs_properties_add_list(props, S_IN_LEFT, T("Input.Left"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_t *r =
		obs_properties_add_list(props, S_IN_RIGHT, T("Input.Right"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(r, T("Input.Right.None"), -1);
	for (size_t i = 0; i < names.size(); i++) {
		obs_property_list_add_int(l, names[i].c_str(), (long long)i);
		obs_property_list_add_int(r, names[i].c_str(), (long long)i);
	}

	obs_property_t *m = obs_properties_add_bool(props, S_MONITOR, T("DirectMonitor"));
	obs_property_set_long_description(m, T("DirectMonitor.Description"));
	obs_property_set_modified_callback(m, monitor_toggled);
	obs_property_t *mo = obs_properties_add_list(props, S_MONITOR_OUT, T("DirectMonitor.Out"), OBS_COMBO_TYPE_LIST,
						     OBS_COMBO_FORMAT_INT);
	fill_output_list(mo, false);
	return props;
}

/* ---------------------------------------------------------------------------------------- */
/* Output to ASIO (filter)                                                                   */

struct asio_output {
	obs_source_t *filter;
	std::shared_ptr<Feed> feed;
	std::atomic<float> gain{1.0f};
	bool feed_added = false;
	DriverSeen seen;
};

static const char *output_name(void *)
{
	return T("AsioOutput");
}

static void output_update(void *data, obs_data_t *settings)
{
	auto *s = static_cast<asio_output *>(data);
	apply_driver_settings(settings, s->seen);
	const double db = obs_data_get_double(settings, S_LEVEL);
	s->gain = db <= -60.0 ? 0.0f : (float)std::pow(10.0, db / 20.0);
	apply_output(*s->feed, obs_data_get_int(settings, S_OUT));
	if (!s->feed_added) {
		Host::Get().AddFeed(s->feed);
		s->feed_added = true;
	}
	Host::Get().ChannelsChanged();
}

static void *output_create(obs_data_t *settings, obs_source_t *filter)
{
	auto *s = new asio_output();
	s->filter = filter;
	s->feed = std::make_shared<Feed>(std::string(obs_source_get_name(filter)));
	output_update(s, settings);
	return s;
}

static void output_destroy(void *data)
{
	auto *s = static_cast<asio_output *>(data);
	Host::Get().RemoveFeed(s->feed);
	delete s;
}

static struct obs_audio_data *output_filter_audio(void *data, struct obs_audio_data *audio)
{
	auto *s = static_cast<asio_output *>(data);
	s->feed->Push(audio->data, audio_output_get_channels(obs_get_audio()), audio->frames, s->gain.load());
	return audio;
}

static void output_defaults(obs_data_t *settings)
{
	driver_defaults(settings);
	obs_data_set_default_int(settings, S_OUT, 0);
	obs_data_set_default_double(settings, S_LEVEL, 0.0);
}

static obs_properties_t *output_properties(void *)
{
	obs_properties_t *props = obs_properties_create();
	add_driver_props(props);
	obs_property_t *o =
		obs_properties_add_list(props, S_OUT, T("Output.Channels"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	fill_output_list(o, true);
	obs_property_t *lvl = obs_properties_add_float_slider(props, S_LEVEL, T("Level"), -60.0, 12.0, 0.1);
	obs_property_float_set_suffix(lvl, " dB");
	obs_property_t *info = obs_properties_add_text(props, "info_output", T("Info.Output"), OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(info, true);
	return props;
}

/* ---------------------------------------------------------------------------------------- */

bool obs_module_load(void)
{
	Host::Get().LoadConfig();

	struct obs_source_info in = {};
	in.id = "asio_input_capture";
	in.type = OBS_SOURCE_TYPE_INPUT;
	in.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
	in.icon_type = OBS_ICON_TYPE_AUDIO_INPUT;
	in.get_name = input_name;
	in.create = input_create;
	in.destroy = input_destroy;
	in.update = input_update;
	in.get_defaults = input_defaults;
	in.get_properties = input_properties;
	obs_register_source(&in);

	struct obs_source_info out = {};
	out.id = "asio_output_filter";
	out.type = OBS_SOURCE_TYPE_FILTER;
	out.output_flags = OBS_SOURCE_AUDIO;
	out.get_name = output_name;
	out.create = output_create;
	out.destroy = output_destroy;
	out.update = output_update;
	out.get_defaults = output_defaults;
	out.get_properties = output_properties;
	out.filter_audio = output_filter_audio;
	obs_register_source(&out);
	return true;
}

void obs_module_unload(void)
{
	Host::Get().Shutdown();
}
