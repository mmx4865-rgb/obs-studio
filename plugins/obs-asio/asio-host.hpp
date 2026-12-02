/******************************************************************************
    One ASIO driver for the whole process: ASIO input sources hand their
    channels to OBS from the driver's buffer switch, and "feeds" (direct
    monitoring, "Output to ASIO" filters) are mixed into its output channels.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include "asio-backend.hpp"

#include <obs-module.h>
#include <media-io/audio-resampler.h>

#include <atomic>
#include <condition_variable>
#include <thread>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vox_asio {

/* Audio going to ASIO output channels. Producer: any one thread (the source's audio thread);
 * consumer: the driver thread. Lock-free single-producer/single-consumer ring of stereo frames at
 * the driver rate, with a cushion that grows only when the producer actually falls short (a feed
 * produced inside the same buffer switch, like direct monitoring, keeps no cushion at all). */
class Feed {
public:
	explicit Feed(std::string name);
	~Feed();

	const std::string name;
	std::atomic<int> out_left{-1}; /* driver output channel, -1 = none */
	std::atomic<int> out_right{-1};

	/* producer: planar float at the OBS rate */
	void Push(const uint8_t *const *data, size_t channels, uint32_t frames, float gain);

	/* consumer (driver thread) */
	void Pull(float *left, float *right, long frames);
	void SetDeviceRate(uint32_t rate); /* host, driver stopped */
	void RequestReset() { reset_req = true; }

private:
	static constexpr size_t kCap = 1u << 17; /* frames */
	std::vector<float> ring;                 /* interleaved stereo */
	std::atomic<uint64_t> w{0}, r{0};
	std::atomic<uint32_t> device_rate{0};
	std::atomic<uint32_t> max_push{0};
	std::atomic<bool> reset_req{false};

	/* producer only */
	audio_resampler_t *resampler = nullptr;
	uint32_t res_from = 0, res_to = 0;
	std::vector<float> scratch;

	/* consumer only */
	bool primed = false;
	uint64_t cushion = 0;
	uint64_t quiet = 0;
	uint64_t underruns = 0, last_report = 0;
	uint64_t trims = 0;
};

struct InputClient {
	obs_source_t *source = nullptr;
	std::atomic<int> ch_left{0};   /* driver input channel */
	std::atomic<int> ch_right{-1}; /* -1 = mono */
};

struct Status {
	enum State { Closed, NoDriver, Error, Idle, Running } state = Closed;
	std::string driver;
	std::string error;
	double rate = 0;
	long buffer = 0;
	long in_latency = 0, out_latency = 0;
	bool resampled = false;
};

class Host : public Listener {
public:
	static Host &Get();

	/* configuration shared by all ASIO sources and filters (saved in the plugin config) */
	std::string Driver();
	long BufferPref();
	void SetDriver(const std::string &name);
	void SetBufferPref(long frames);
	void LoadConfig();

	void AddInput(InputClient *c);
	void RemoveInput(InputClient *c); /* waits for a buffer switch in progress */
	void AddFeed(const std::shared_ptr<Feed> &f);
	void RemoveFeed(const std::shared_ptr<Feed> &f);
	void ChannelsChanged() { ScheduleReconfigure(false); }

	std::vector<std::string> ListDrivers();
	std::vector<std::string> InputNames();
	std::vector<std::string> OutputNames();
	std::vector<long> BufferChoices();
	Status GetStatus();
	void OpenControlPanel();
	void Shutdown();

	/* Listener */
	void OnBufferSwitch(long index) override;
	void OnResetRequest() override;
	void OnLatenciesChanged() override { ScheduleReconfigure(false); }

private:
	Host();
	~Host();
	void ScheduleReconfigure(bool restart);
	void Reconfigure();
	void ReconfigureOnce();
	void StopDriver();
	void SaveConfig();

	std::unique_ptr<Backend> backend;

	std::mutex cfg_mutex; /* config + status + names */
	std::string cfg_driver;
	long cfg_buffer = 0;
	Status status;
	std::vector<std::string> in_names, out_names;
	long buf_min = 0, buf_max = 0, buf_pref = 0, buf_gran = 0;
	std::string open_driver;
	bool shut_down = false;

	/* Reconfigure always runs later, from the UI thread's event loop: a request from the UI
	 * thread itself would otherwise run immediately (Qt direct call) - possibly while a driver
	 * call (control panel, setSampleRate, createBuffers) that triggered it is still running. */
	std::thread sched;
	std::mutex sched_mutex;
	std::condition_variable sched_cv;
	bool sched_req = false, sched_stop = false;
	void SchedulerLoop();
	void CheckDriverAlive();
	std::atomic<uint64_t> start_ns{0}, last_switch_ns{0};
	uint64_t last_restart_ns = 0; /* scheduler thread */
	bool busy = false;            /* UI thread: inside Reconfigure or a driver call */
	bool again = false;           /* UI thread: a request came in while busy */
	std::atomic<bool> force_restart{false};
	std::atomic<bool> adopt_driver_size{false}; /* reset came from the driver (its panel) */

	/* driver thread state; changed only while the driver is stopped */
	std::mutex process_mutex; /* inputs list vs. buffer switch */
	std::vector<InputClient *> inputs;
	std::atomic<bool> running{false};
	long size = 0;
	std::atomic<uint32_t> rate{0};
	uint64_t in_latency_ns = 0;
	/* driver-clock timeline: block time = anchor + samples counted, re-anchored only when it
	 * drifts far from the system clock (so consecutive blocks are exactly contiguous) */
	uint64_t clock_anchor = 0;
	uint64_t clock_samples = 0;
	uint64_t clock_reanchors = 0;
	std::vector<BufferSlot> slots;
	std::vector<int> in_slot;  /* driver input channel -> slot, -1 */
	std::vector<int> out_slot; /* driver output channel -> slot, -1 */
	std::vector<long> slot_type;
	std::vector<std::vector<float>> slot_f; /* float scratch per slot */
	std::vector<float> tmp_l, tmp_r;
	std::vector<int> used_in, used_out;

	std::shared_ptr<std::vector<std::shared_ptr<Feed>>> feeds; /* atomic_load/store */
	std::mutex feeds_mutex;                                    /* writers */
};

} // namespace vox_asio
