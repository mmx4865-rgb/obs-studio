/* Simulated ASIO driver for test builds on non-Windows platforms (ENABLE_ASIO_MOCK).
 * 4 inputs: 1 = 1 kHz beep (50 ms every second), 2 = 440 Hz tone, 3-4 = silence.
 * 4 outputs, written interleaved as 32-bit float to $OBS_ASIO_MOCK_OUT (if set), one record per
 * buffer switch, so tests can measure what the host played and when.
 * Formats: inputs Int32LSB, outputs Int24LSB (exercises the conversions). */
#include "asio-backend.hpp"

#include <obs-module.h>
#include <util/platform.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

namespace vox_asio {

class MockBackend : public Backend {
	static constexpr long kIn = 4, kOut = 4;
	bool open = false;
	double rate = 48000.0;
	long size = 0;
	std::vector<BufferSlot> slots;
	std::vector<std::vector<uint8_t>> mem;
	Listener *listener = nullptr;
	std::thread thread;
	std::atomic<bool> stop{false};
	bool running = false;
	uint64_t pos = 0; /* input sample position */
	FILE *out = nullptr;
	bool stalled_once = false, stall_logged = false;

	void Run()
	{
		long index = 0;
		const uint64_t period = (uint64_t)(size * 1e9 / rate);
		uint64_t next = os_gettime_ns() + period;
		std::vector<float> rec((size_t)size * kOut);
		while (!stop) {
			os_sleepto_ns(next);
			next += period;
			/* fill inputs for this half */
			for (auto &s : slots) {
				if (!s.input)
					continue;
				int32_t *d = (int32_t *)s.buffers[index];
				for (long i = 0; i < size; i++) {
					const uint64_t p = pos + (uint64_t)i;
					double v = 0;
					if (s.channel == 0) {
						const uint64_t in_sec = p % (uint64_t)rate;
						if (in_sec < (uint64_t)(rate * 0.05))
							v = 0.5 * std::sin(2 * M_PI * 1000.0 * (double)in_sec / rate);
					} else if (s.channel == 1) {
						v = 0.1 * std::sin(2 * M_PI * 440.0 * (double)p / rate);
					}
					d[i] = (int32_t)(v * 2147483647.0);
				}
			}
			bool has_out = false;
			for (auto &sl : slots)
				has_out = has_out || !sl.input;
			const bool need_out = getenv("OBS_ASIO_MOCK_NEED_OUTPUT") != nullptr;
			const char *stall = getenv("OBS_ASIO_MOCK_STALL_AFTER");
			const bool stalled = stall && !stalled_once && pos >= (uint64_t)(atof(stall) * rate);
			if (stalled && !stall_logged) {
				blog(LOG_INFO, "[asio] mock: simulating a driver that stops calling back");
				stall_logged = true;
			}
			if ((!need_out || has_out) && !stalled)
				listener->OnBufferSwitch(index);
			/* record outputs of this half */
			std::fill(rec.begin(), rec.end(), 0.0f);
			for (auto &s : slots) {
				if (s.input || s.channel >= kOut)
					continue;
				const uint8_t *b = (const uint8_t *)s.buffers[index];
				for (long i = 0; i < size; i++) {
					int32_t v = (int32_t)((uint32_t)b[i * 3] << 8 | (uint32_t)b[i * 3 + 1] << 16 |
							      (uint32_t)b[i * 3 + 2] << 24) >>
						    8;
					rec[(size_t)i * kOut + (size_t)s.channel] = (float)v / 8388607.0f;
				}
			}
			if (out)
				fwrite(rec.data(), sizeof(float), rec.size(), out);
			pos += (uint64_t)size;
			index ^= 1;
		}
	}

public:
	~MockBackend() override { Close(); }
	std::vector<std::string> ListDrivers() override { return {"VOX Mock ASIO"}; }
	bool Open(const std::string &name, std::string &error) override
	{
		if (name != "VOX Mock ASIO") {
			error = "driver not installed";
			return false;
		}
		open = true;
		return true;
	}
	void Close() override
	{
		DisposeBuffers();
		open = false;
	}
	bool IsOpen() const override { return open; }
	void GetChannels(long &in, long &o) override
	{
		in = kIn;
		o = kOut;
	}
	void GetBufferSize(long &mn, long &mx, long &pref, long &gran) override
	{
		mn = 32;
		mx = 2048;
		pref = 256;
		gran = -1;
	}
	bool SetSampleRate(double r) override
	{
		if (r != 44100.0 && r != 48000.0)
			return false;
		rate = r;
		return true;
	}
	double GetSampleRate() override { return rate; }
	ChannelInfo GetChannelInfo(long ch, bool input) override
	{
		ChannelInfo c;
		char buf[32];
		snprintf(buf, sizeof(buf), "%s %ld", input ? "Mock In" : "Mock Out", ch + 1);
		c.name = buf;
		c.type = input ? ST_Int32LSB : ST_Int24LSB;
		return c;
	}
	bool CreateBuffers(std::vector<BufferSlot> &s, long n, Listener *l, std::string &) override
	{
		DisposeBuffers();
		slots = s;
		size = n;
		listener = l;
		mem.clear();
		for (auto &slot : slots) {
			const size_t bytes = (size_t)n * (slot.input ? 4 : 3);
			for (int h = 0; h < 2; h++) {
				mem.emplace_back(bytes, 0);
				slot.buffers[h] = mem.back().data();
			}
		}
		s = slots;
		return true;
	}
	void DisposeBuffers() override
	{
		Stop();
		slots.clear();
		mem.clear();
	}
	bool Start() override
	{
		if (slots.empty())
			return false;
		const char *path = getenv("OBS_ASIO_MOCK_OUT");
		out = path ? fopen(path, "wb") : nullptr; /* last run only, aligned with pos 0 */
		pos = 0;
		stop = false;
		thread = std::thread([this] { Run(); });
		running = true;
		return true;
	}
	void Stop() override
	{
		if (!running)
			return;
		stop = true;
		thread.join();
		running = false;
		if (stall_logged)
			stalled_once = true; /* the next run works */
		if (out) {
			fclose(out);
			out = nullptr;
		}
	}
	void GetLatencies(long &in, long &o) override
	{
		in = size;
		o = size;
	}
	void OutputReady() override {}
	void ControlPanel() override { blog(LOG_INFO, "[asio] mock control panel"); }
};

std::unique_ptr<Backend> CreateBackend()
{
	return std::make_unique<MockBackend>();
}

} // namespace vox_asio
