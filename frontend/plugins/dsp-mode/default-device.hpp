/* Windows playback device list and default-device switching (no-ops elsewhere). */
#pragma once

#include <string>
#include <vector>

struct PlaybackDevice {
	std::string id;
	std::string name;
};

std::vector<PlaybackDevice> list_playback_devices();

/* Default playback device ids for the console, multimedia and communications roles. */
struct DefaultDevices {
	std::string console, multimedia, communications;
};
DefaultDevices get_default_playback();

/* Make `id` the default playback device for every role. Returns false on failure. */
bool set_default_playback(const std::string &id);
/* True if the playback device is present and enabled (headphones plugged in, ...). */
bool playback_device_active(const std::string &id);
/* Restore saved defaults (empty entries are skipped). */
bool restore_default_playback(const DefaultDevices &d);
