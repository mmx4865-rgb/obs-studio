/* Driver access behind a small interface: the Windows ASIO driver, or (test builds on other
 * platforms) a simulated driver. */
#pragma once

#include <memory>
#include <string>
#include <vector>

namespace vox_asio {

/* little-endian sample formats (the only ones on Windows) */
enum SampleType : long {
	ST_Int16LSB = 16,
	ST_Int24LSB = 17,
	ST_Int32LSB = 18,
	ST_Float32LSB = 19,
	ST_Float64LSB = 20,
	ST_Int32LSB16 = 24,
	ST_Int32LSB18 = 25,
	ST_Int32LSB20 = 26,
	ST_Int32LSB24 = 27,
};

struct ChannelInfo {
	std::string name;
	long type = ST_Int32LSB;
};

struct BufferSlot {
	bool input = false;
	long channel = 0;
	void *buffers[2] = {nullptr, nullptr};
};

class Listener {
public:
	virtual ~Listener() = default;
	virtual void OnBufferSwitch(long index) = 0; /* driver thread */
	virtual void OnResetRequest() = 0;           /* any thread */
	virtual void OnLatenciesChanged() = 0;       /* any thread */
};

/* All calls except OutputReady come from the UI thread. */
class Backend {
public:
	virtual ~Backend() = default;
	virtual std::vector<std::string> ListDrivers() = 0;
	virtual bool Open(const std::string &name, std::string &error) = 0;
	virtual void Close() = 0;
	virtual bool IsOpen() const = 0;
	virtual void GetChannels(long &in, long &out) = 0;
	virtual void GetBufferSize(long &mn, long &mx, long &pref, long &gran) = 0;
	virtual bool SetSampleRate(double rate) = 0;
	virtual double GetSampleRate() = 0;
	virtual ChannelInfo GetChannelInfo(long ch, bool input) = 0;
	virtual bool CreateBuffers(std::vector<BufferSlot> &slots, long size, Listener *l, std::string &error) = 0;
	virtual void DisposeBuffers() = 0;
	virtual bool Start() = 0;
	virtual void Stop() = 0;
	virtual void GetLatencies(long &in, long &out) = 0;
	virtual void OutputReady() = 0; /* driver thread */
	virtual void ControlPanel() = 0;
};

std::unique_ptr<Backend> CreateBackend();

} // namespace vox_asio
