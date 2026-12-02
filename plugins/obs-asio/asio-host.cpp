#include "asio-host.hpp"

#include <util/platform.h>
#include <util/util_uint64.h>
#include <util/config-file.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <set>

#define do_log(level, format, ...) blog(level, "[asio] " format, ##__VA_ARGS__)

namespace vox_asio {

/* ---------------------------------------------------------------------------------------- */
/* sample conversion                                                                         */

static inline float clampf(float v)
{
	return v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
}

static void to_float(const void *src, long type, float *dst, long n)
{
	const uint8_t *b = (const uint8_t *)src;
	switch (type) {
	case ST_Int16LSB:
		for (long i = 0; i < n; i++)
			dst[i] = (float)((const int16_t *)src)[i] / 32768.0f;
		break;
	case ST_Int24LSB:
		for (long i = 0; i < n; i++) {
			int32_t v = (int32_t)((uint32_t)b[i * 3] << 8 | (uint32_t)b[i * 3 + 1] << 16 |
					      (uint32_t)b[i * 3 + 2] << 24) >>
				    8;
			dst[i] = (float)v / 8388608.0f;
		}
		break;
	case ST_Int32LSB:
		for (long i = 0; i < n; i++)
			dst[i] = (float)((double)((const int32_t *)src)[i] / 2147483648.0);
		break;
	case ST_Float32LSB:
		memcpy(dst, src, (size_t)n * sizeof(float));
		break;
	case ST_Float64LSB:
		for (long i = 0; i < n; i++)
			dst[i] = (float)((const double *)src)[i];
		break;
	case ST_Int32LSB16:
		for (long i = 0; i < n; i++)
			dst[i] = (float)((const int32_t *)src)[i] / 32768.0f;
		break;
	case ST_Int32LSB18:
		for (long i = 0; i < n; i++)
			dst[i] = (float)((const int32_t *)src)[i] / 131072.0f;
		break;
	case ST_Int32LSB20:
		for (long i = 0; i < n; i++)
			dst[i] = (float)((const int32_t *)src)[i] / 524288.0f;
		break;
	case ST_Int32LSB24:
		for (long i = 0; i < n; i++)
			dst[i] = (float)((const int32_t *)src)[i] / 8388608.0f;
		break;
	default:
		memset(dst, 0, (size_t)n * sizeof(float));
	}
}

static void from_float(const float *src, long type, void *dst, long n)
{
	uint8_t *b = (uint8_t *)dst;
	switch (type) {
	case ST_Int16LSB:
		for (long i = 0; i < n; i++)
			((int16_t *)dst)[i] = (int16_t)(clampf(src[i]) * 32767.0f);
		break;
	case ST_Int24LSB:
		for (long i = 0; i < n; i++) {
			const int32_t v = (int32_t)(clampf(src[i]) * 8388607.0f);
			b[i * 3] = (uint8_t)(v & 0xff);
			b[i * 3 + 1] = (uint8_t)((v >> 8) & 0xff);
			b[i * 3 + 2] = (uint8_t)((v >> 16) & 0xff);
		}
		break;
	case ST_Int32LSB:
		for (long i = 0; i < n; i++)
			((int32_t *)dst)[i] = (int32_t)((double)clampf(src[i]) * 2147483647.0);
		break;
	case ST_Float32LSB:
		memcpy(dst, src, (size_t)n * sizeof(float));
		break;
	case ST_Float64LSB:
		for (long i = 0; i < n; i++)
			((double *)dst)[i] = (double)src[i];
		break;
	case ST_Int32LSB16:
		for (long i = 0; i < n; i++)
			((int32_t *)dst)[i] = (int32_t)(clampf(src[i]) * 32767.0f);
		break;
	case ST_Int32LSB18:
		for (long i = 0; i < n; i++)
			((int32_t *)dst)[i] = (int32_t)(clampf(src[i]) * 131071.0f);
		break;
	case ST_Int32LSB20:
		for (long i = 0; i < n; i++)
			((int32_t *)dst)[i] = (int32_t)(clampf(src[i]) * 524287.0f);
		break;
	case ST_Int32LSB24:
		for (long i = 0; i < n; i++)
			((int32_t *)dst)[i] = (int32_t)(clampf(src[i]) * 8388607.0f);
		break;
	default:
		break;
	}
}

static size_t sample_bytes(long type)
{
	switch (type) {
	case ST_Int16LSB:
		return 2;
	case ST_Int24LSB:
		return 3;
	case ST_Float64LSB:
		return 8;
	default:
		return 4;
	}
}

static bool type_supported(long type)
{
	switch (type) {
	case ST_Int16LSB:
	case ST_Int24LSB:
	case ST_Int32LSB:
	case ST_Float32LSB:
	case ST_Float64LSB:
	case ST_Int32LSB16:
	case ST_Int32LSB18:
	case ST_Int32LSB20:
	case ST_Int32LSB24:
		return true;
	}
	return false;
}

/* ---------------------------------------------------------------------------------------- */
/* Feed                                                                                      */

Feed::Feed(std::string n) : name(std::move(n)), ring(kCap * 2, 0.0f) {}

Feed::~Feed()
{
	audio_resampler_destroy(resampler);
}

void Feed::SetDeviceRate(uint32_t rate)
{
	device_rate = rate;
	reset_req = true;
}

void Feed::Push(const uint8_t *const *data, size_t channels, uint32_t frames, float gain)
{
	const uint32_t dev = device_rate.load();
	if (!dev || !frames || !data || !data[0] || !channels)
		return;
	const uint32_t obs_rate = audio_output_get_sample_rate(obs_get_audio());

	const float *in_l = (const float *)data[0];
	const float *in_r = channels >= 2 && data[1] ? (const float *)data[1] : in_l;
	const float *src_l = in_l, *src_r = in_r;
	uint32_t n = frames;

	if (dev != obs_rate) {
		if (!resampler || res_from != obs_rate || res_to != dev) {
			audio_resampler_destroy(resampler);
			struct resample_info from = {obs_rate, AUDIO_FORMAT_FLOAT_PLANAR, SPEAKERS_STEREO};
			struct resample_info to = {dev, AUDIO_FORMAT_FLOAT_PLANAR, SPEAKERS_STEREO};
			resampler = audio_resampler_create(&to, &from);
			res_from = obs_rate;
			res_to = dev;
		}
		if (!resampler)
			return;
		const uint8_t *planes[2] = {(const uint8_t *)in_l, (const uint8_t *)in_r};
		uint8_t *out[MAX_AV_PLANES] = {};
		uint32_t out_frames = 0;
		uint64_t ts_offset = 0;
		if (!audio_resampler_resample(resampler, out, &out_frames, &ts_offset, planes, frames) || !out_frames)
			return;
		src_l = (const float *)out[0];
		src_r = (const float *)out[1];
		n = out_frames;
	}

	const uint64_t wi = w.load(std::memory_order_relaxed);
	const uint64_t ri = r.load(std::memory_order_acquire);
	const uint64_t space = kCap - (wi - ri);
	if (n > space)
		n = (uint32_t)space; /* consumer stalled: drop the rest (it trims back on resume) */
	for (uint32_t i = 0; i < n; i++) {
		const size_t at = (size_t)((wi + i) & (kCap - 1)) * 2;
		ring[at] = src_l[i] * gain;
		ring[at + 1] = src_r[i] * gain;
	}
	w.store(wi + n, std::memory_order_release);
	if (n > max_push.load(std::memory_order_relaxed))
		max_push.store(n, std::memory_order_relaxed);
}

void Feed::Pull(float *left, float *right, long frames)
{
	const uint64_t dev = device_rate.load();
	const uint64_t ms = dev ? dev / 1000 : 48;
	const uint64_t n = (uint64_t)frames;
	if (reset_req.exchange(false)) {
		r.store(w.load(std::memory_order_acquire), std::memory_order_release);
		primed = false;
		cushion = 0;
		quiet = 0;
	}
	const uint64_t wi = w.load(std::memory_order_acquire);
	uint64_t ri = r.load(std::memory_order_relaxed);
	uint64_t avail = wi - ri;

	if (!primed) {
		if (avail < cushion + n) {
			memset(left, 0, (size_t)n * sizeof(float));
			memset(right, 0, (size_t)n * sizeof(float));
			return;
		}
		/* start with exactly the cushion queued after this read */
		const uint64_t excess = avail - (cushion + n);
		ri += excess;
		avail -= excess;
		primed = true;
	}

	const uint64_t take = std::min(avail, n);
	for (uint64_t i = 0; i < take; i++) {
		const size_t at = (size_t)((ri + i) & (kCap - 1)) * 2;
		left[i] = ring[at];
		right[i] = ring[at + 1];
	}
	for (uint64_t i = take; i < n; i++)
		left[i] = right[i] = 0.0f;
	ri += take;

	if (take < n) {
		/* ran dry: queue a little more from now on */
		primed = false;
		cushion = std::min<uint64_t>(cushion + std::max<uint64_t>(n - take, ms), 200 * ms);
		quiet = 0;
		underruns++;
	} else {
		const uint64_t remaining = avail - n;
		const uint64_t hyst = std::max<uint64_t>(n, max_push.load(std::memory_order_relaxed)) + ms;
		if (remaining > cushion + hyst) { /* producer clock runs faster: drop the excess */
			ri += remaining - cushion;
			trims++;
		}
		quiet += n;
		if (quiet >= 30 * dev && dev) { /* 30 s without running dry: try a bit less */
			quiet = 0;
			cushion = cushion > ms / 2 ? cushion - ms / 2 : 0;
		}
	}
	r.store(ri, std::memory_order_release);

	const uint64_t now = os_gettime_ns();
	if (underruns && now - last_report >= 60000000000ULL) {
		do_log(LOG_INFO, "'%s': ran dry %llu times in the last minute, now keeping %.1f ms queued",
		       name.c_str(), (unsigned long long)underruns, dev ? (double)cushion * 1000.0 / dev : 0.0);
		underruns = 0;
		last_report = now;
	}
}

/* ---------------------------------------------------------------------------------------- */
/* Host                                                                                      */

Host &Host::Get()
{
	static Host host;
	return host;
}

Host::Host() : backend(CreateBackend()), feeds(std::make_shared<std::vector<std::shared_ptr<Feed>>>()) {}

Host::~Host()
{
	{
		std::lock_guard<std::mutex> lk(sched_mutex);
		sched_stop = true;
		sched_cv.notify_all();
	}
	if (sched.joinable())
		sched.join();
}

void Host::LoadConfig()
{
	char *path = obs_module_config_path("asio.ini");
	if (!path)
		return;
	config_t *cfg = nullptr;
	if (config_open(&cfg, path, CONFIG_OPEN_EXISTING) == CONFIG_SUCCESS) {
		std::lock_guard<std::mutex> g(cfg_mutex);
		const char *d = config_get_string(cfg, "ASIO", "Driver");
		cfg_driver = d ? d : "";
		cfg_buffer = (long)config_get_int(cfg, "ASIO", "Buffer");
		config_close(cfg);
	}
	bfree(path);
}

void Host::SaveConfig()
{
	char *dir = obs_module_config_path("");
	if (dir) {
		os_mkdirs(dir);
		bfree(dir);
	}
	char *path = obs_module_config_path("asio.ini");
	if (!path)
		return;
	config_t *cfg = nullptr;
	if (config_open(&cfg, path, CONFIG_OPEN_ALWAYS) == CONFIG_SUCCESS) {
		std::string d;
		long b;
		{
			std::lock_guard<std::mutex> g(cfg_mutex);
			d = cfg_driver;
			b = cfg_buffer;
		}
		config_set_string(cfg, "ASIO", "Driver", d.c_str());
		config_set_int(cfg, "ASIO", "Buffer", b);
		config_save_safe(cfg, "tmp", nullptr);
		config_close(cfg);
	}
	bfree(path);
}

std::string Host::Driver()
{
	std::lock_guard<std::mutex> g(cfg_mutex);
	return cfg_driver;
}

long Host::BufferPref()
{
	std::lock_guard<std::mutex> g(cfg_mutex);
	return cfg_buffer;
}

void Host::SetDriver(const std::string &name)
{
	{
		std::lock_guard<std::mutex> g(cfg_mutex);
		if (cfg_driver == name)
			return;
		cfg_driver = name;
	}
	do_log(LOG_INFO, "driver set to '%s'", name.c_str());
	SaveConfig();
	ScheduleReconfigure(true);
}

void Host::SetBufferPref(long frames)
{
	{
		std::lock_guard<std::mutex> g(cfg_mutex);
		if (cfg_buffer == frames)
			return;
		cfg_buffer = frames;
	}
	SaveConfig();
	ScheduleReconfigure(true);
}

void Host::AddInput(InputClient *c)
{
	{
		std::lock_guard<std::mutex> g(process_mutex);
		inputs.push_back(c);
	}
	ScheduleReconfigure(false);
}

void Host::RemoveInput(InputClient *c)
{
	{
		std::lock_guard<std::mutex> g(process_mutex); /* waits for a buffer switch in progress */
		inputs.erase(std::remove(inputs.begin(), inputs.end(), c), inputs.end());
	}
	ScheduleReconfigure(false);
}

void Host::AddFeed(const std::shared_ptr<Feed> &f)
{
	{
		std::lock_guard<std::mutex> g(feeds_mutex);
		auto next = std::make_shared<std::vector<std::shared_ptr<Feed>>>(*std::atomic_load(&feeds));
		next->push_back(f);
		f->SetDeviceRate(running ? rate.load() : 0);
		std::atomic_store(&feeds, next);
	}
	ScheduleReconfigure(false);
}

void Host::RemoveFeed(const std::shared_ptr<Feed> &f)
{
	{
		std::lock_guard<std::mutex> g(feeds_mutex);
		auto next = std::make_shared<std::vector<std::shared_ptr<Feed>>>(*std::atomic_load(&feeds));
		next->erase(std::remove(next->begin(), next->end(), f), next->end());
		std::atomic_store(&feeds, next);
	}
	ScheduleReconfigure(false);
}

std::vector<std::string> Host::ListDrivers()
{
	return backend->ListDrivers(); /* registry read: fine from any thread */
}

std::vector<std::string> Host::InputNames()
{
	std::lock_guard<std::mutex> g(cfg_mutex);
	return in_names;
}

std::vector<std::string> Host::OutputNames()
{
	std::lock_guard<std::mutex> g(cfg_mutex);
	return out_names;
}

std::vector<long> Host::BufferChoices()
{
	std::lock_guard<std::mutex> g(cfg_mutex);
	std::vector<long> v;
	if (buf_min <= 0 || buf_max < buf_min)
		return v;
	if (buf_gran == -1) {
		for (long s = 1; s <= buf_max && s <= (1L << 20); s *= 2)
			if (s >= buf_min)
				v.push_back(s);
	} else if (buf_gran > 0) {
		for (long s = buf_min; s <= buf_max && v.size() < 64; s += buf_gran)
			v.push_back(s);
	}
	if (buf_pref > 0 && std::find(v.begin(), v.end(), buf_pref) == v.end())
		v.push_back(buf_pref);
	std::sort(v.begin(), v.end());
	return v;
}

Status Host::GetStatus()
{
	std::lock_guard<std::mutex> g(cfg_mutex);
	return status;
}

void Host::OpenControlPanel()
{
	obs_queue_task(
		OBS_TASK_UI,
		[](void *) {
			Host &h = Get();
			if (h.busy || !h.backend->IsOpen())
				return;
			h.busy = true; /* the panel may send reset requests while it is open */
			h.backend->ControlPanel();
			h.busy = false;
			if (h.again) {
				h.again = false;
				h.ScheduleReconfigure(false);
			}
		},
		nullptr, false);
}

void Host::OnResetRequest()
{
	adopt_driver_size = true; /* e.g. the buffer size was changed in the driver's panel */
	ScheduleReconfigure(true);
}

void Host::SchedulerLoop()
{
	std::unique_lock<std::mutex> lk(sched_mutex);
	for (;;) {
		/* wakes for requests, and four times a second to watch the driver */
		sched_cv.wait_for(lk, std::chrono::milliseconds(250), [this] { return sched_req || sched_stop; });
		if (sched_stop)
			return;
		if (!sched_req) {
			lk.unlock();
			CheckDriverAlive();
			lk.lock();
			continue;
		}
		/* gather a burst of requests (a scene collection loading many sources) into one */
		sched_cv.wait_for(lk, std::chrono::milliseconds(30), [this] { return sched_stop; });
		if (sched_stop)
			return;
		sched_req = false;
		lk.unlock();
		/* from this thread the UI task is always queued, never run in place */
		obs_queue_task(OBS_TASK_UI, [](void *) { Get().Reconfigure(); }, nullptr, false);
		lk.lock();
	}
}

/* A driver that silently stops calling back (it lost the device, another program took it...)
 * would leave the ASIO sources without audio - OBS would then raise its audio buffering for
 * good. Restart it instead. */
void Host::CheckDriverAlive()
{
	if (!running)
		return;
	const uint64_t now = os_gettime_ns();
	const uint64_t last = last_switch_ns.load();
	const uint64_t since = last ? now - last : now - start_ns.load();
	if (now - start_ns.load() < 1500000000ULL || since < 500000000ULL)
		return;
	if (last_restart_ns && now - last_restart_ns < 5000000000ULL)
		return;
	last_restart_ns = now;
	blog(LOG_WARNING, "[asio] the driver stopped processing audio (nothing for %.0f ms): restarting it",
	     since / 1e6);
	ScheduleReconfigure(true);
}

void Host::ScheduleReconfigure(bool restart)
{
	if (restart)
		force_restart = true;
	std::lock_guard<std::mutex> lk(sched_mutex);
	if (sched_stop)
		return;
	if (!sched.joinable())
		sched = std::thread([this] { SchedulerLoop(); });
	sched_req = true;
	sched_cv.notify_one();
}

void Host::StopDriver()
{
	/* never with process_mutex held: stopping waits for the buffer switch, which takes it */
	running = false;
	backend->Stop();
	{
		/* a buffer switch that started before `running` went false finishes before the buffers
		 * and the switch state go away (not every driver's stop() waits for it) */
		std::lock_guard<std::mutex> g(process_mutex);
	}
	backend->DisposeBuffers();
	auto list = std::atomic_load(&feeds);
	for (auto &f : *list)
		f->SetDeviceRate(0);
}

void Host::Reconfigure()
{
	if (busy) { /* inside a driver call or another Reconfigure: run again afterwards */
		again = true;
		return;
	}
	busy = true;
	do {
		again = false;
		ReconfigureOnce();
	} while (again);
	busy = false;
}

void Host::ReconfigureOnce()
{
	const bool restart = force_restart.exchange(false);
	if (adopt_driver_size.exchange(false)) {
		/* follow a size chosen in the driver's own panel */
		{
			std::lock_guard<std::mutex> g(cfg_mutex);
			cfg_buffer = 0;
		}
		SaveConfig();
	}

	std::string driver;
	long pref;
	{
		std::lock_guard<std::mutex> g(cfg_mutex);
		if (shut_down)
			return;
		driver = cfg_driver;
		pref = cfg_buffer;
	}

	std::set<int> want_in, want_out;
	size_t clients;
	{
		std::lock_guard<std::mutex> g(process_mutex);
		for (InputClient *c : inputs) {
			if (c->ch_left >= 0)
				want_in.insert(c->ch_left);
			if (c->ch_right >= 0)
				want_in.insert(c->ch_right);
		}
		clients = inputs.size();
	}
	auto list = std::atomic_load(&feeds);
	for (auto &f : *list) {
		if (f->out_left >= 0)
			want_out.insert(f->out_left);
		if (f->out_right >= 0)
			want_out.insert(f->out_right);
	}
	clients += list->size();

	auto set_status = [&](Status::State s, const std::string &err = "") {
		std::lock_guard<std::mutex> g(cfg_mutex);
		status.state = s;
		status.driver = driver;
		status.error = err;
	};

	/* nobody uses ASIO, or the driver changed: release it */
	if (!clients || driver.empty() || (backend->IsOpen() && open_driver != driver) || restart) {
		if (backend->IsOpen()) {
			StopDriver();
			backend->Close();
			do_log(LOG_INFO, "driver '%s' closed", open_driver.c_str());
			open_driver.clear();
		}
	}
	if (!clients) {
		set_status(Status::Closed);
		return;
	}
	if (driver.empty()) {
		set_status(Status::NoDriver);
		return;
	}

	if (!backend->IsOpen()) {
		std::string err;
		if (!backend->Open(driver, err)) {
			do_log(LOG_WARNING, "could not open driver '%s': %s", driver.c_str(), err.c_str());
			set_status(Status::Error, err);
			return;
		}
		open_driver = driver;
		long ni = 0, no = 0;
		backend->GetChannels(ni, no);
		std::vector<std::string> ins, outs;
		for (long i = 0; i < ni; i++)
			ins.push_back(backend->GetChannelInfo(i, true).name);
		for (long i = 0; i < no; i++)
			outs.push_back(backend->GetChannelInfo(i, false).name);
		long mn, mx, pr, gr;
		backend->GetBufferSize(mn, mx, pr, gr);
		{
			std::lock_guard<std::mutex> g(cfg_mutex);
			in_names = ins;
			out_names = outs;
			buf_min = mn;
			buf_max = mx;
			buf_pref = pr;
			buf_gran = gr;
		}
		do_log(LOG_INFO, "driver '%s' opened: %ld inputs, %ld outputs, buffer %ld..%ld (preferred %ld)",
		       driver.c_str(), ni, no, mn, mx, pr);
	}

	long ni = 0, no = 0;
	backend->GetChannels(ni, no);
	for (auto it = want_in.begin(); it != want_in.end();)
		it = *it < ni ? std::next(it) : want_in.erase(it);
	for (auto it = want_out.begin(); it != want_out.end();)
		it = *it < no ? std::next(it) : want_out.erase(it);

	long mn, mx, pr, gr;
	backend->GetBufferSize(mn, mx, pr, gr);
	long want_size = pr > 0 ? pr : 256;
	if (pref > 0) { /* nearest size this driver accepts (the setting may come from another driver) */
		const std::vector<long> choices = BufferChoices();
		long best = 0;
		for (long c : choices)
			if (!best || std::labs(c - pref) < std::labs(best - pref))
				best = c;
		if (best > 0)
			want_size = best;
	}

	/* Some drivers (ASIO4ALL) stop calling back when no output buffer exists: with inputs only,
	 * keep the first output pair open (silent) so the driver keeps running. */
	if (!want_in.empty() && want_out.empty() && no > 0) {
		want_out.insert(0);
		if (no > 1)
			want_out.insert(1);
	}
	std::vector<int> want_in_v(want_in.begin(), want_in.end());
	std::vector<int> want_out_v(want_out.begin(), want_out.end());
	if (running && !restart && want_in_v == used_in && want_out_v == used_out && want_size == size) {
		long li = 0, lo = 0;
		backend->GetLatencies(li, lo);
		std::lock_guard<std::mutex> g(cfg_mutex);
		status.in_latency = li;
		status.out_latency = lo;
		return;
	}

	StopDriver();
	used_in.clear();
	used_out.clear();
	if (want_in_v.empty() && want_out_v.empty()) {
		set_status(Status::Idle);
		return;
	}

	const uint32_t obs_rate = audio_output_get_sample_rate(obs_get_audio());
	bool resampled = false;
	if (!backend->SetSampleRate((double)obs_rate)) {
		resampled = true;
		do_log(LOG_INFO, "driver cannot run at %u Hz: converting from %.0f Hz", obs_rate,
		       backend->GetSampleRate());
	}
	const double drv_rate = backend->GetSampleRate();
	if (drv_rate <= 0) {
		set_status(Status::Error, "no sample rate");
		return;
	}

	std::vector<BufferSlot> new_slots;
	std::vector<long> types;
	for (int ch : want_in_v) {
		const long t = backend->GetChannelInfo(ch, true).type;
		if (!type_supported(t)) {
			do_log(LOG_WARNING, "input %d: unsupported sample format %ld", ch + 1, t);
			continue;
		}
		BufferSlot s;
		s.input = true;
		s.channel = ch;
		new_slots.push_back(s);
		types.push_back(t);
	}
	for (int ch : want_out_v) {
		const long t = backend->GetChannelInfo(ch, false).type;
		if (!type_supported(t)) {
			do_log(LOG_WARNING, "output %d: unsupported sample format %ld", ch + 1, t);
			continue;
		}
		BufferSlot s;
		s.input = false;
		s.channel = ch;
		new_slots.push_back(s);
		types.push_back(t);
	}

	std::string err;
	if (new_slots.empty() || !backend->CreateBuffers(new_slots, want_size, this, err)) {
		do_log(LOG_WARNING, "could not create buffers (%ld frames): %s", want_size, err.c_str());
		set_status(Status::Error, err.empty() ? "createBuffers" : err);
		return;
	}

	/* the driver is stopped: nothing reads these now */
	slots = new_slots;
	slot_type = types;
	size = want_size;
	rate = (uint32_t)drv_rate;
	in_slot.assign((size_t)ni, -1);
	out_slot.assign((size_t)no, -1);
	slot_f.assign(slots.size(), std::vector<float>((size_t)size, 0.0f));
	tmp_l.assign((size_t)size, 0.0f);
	tmp_r.assign((size_t)size, 0.0f);
	for (size_t i = 0; i < slots.size(); i++) {
		if (slots[i].input) {
			in_slot[(size_t)slots[i].channel] = (int)i;
			used_in.push_back((int)slots[i].channel);
		} else {
			out_slot[(size_t)slots[i].channel] = (int)i;
			used_out.push_back((int)slots[i].channel);
			/* silence both halves before the first switch */
			memset(slots[i].buffers[0], 0, (size_t)size * sample_bytes(types[i]));
			memset(slots[i].buffers[1], 0, (size_t)size * sample_bytes(types[i]));
		}
	}
	long li = 0, lo = 0;
	backend->GetLatencies(li, lo);
	in_latency_ns = util_mul_div64((uint64_t)std::max(li, size), 1000000000ULL, rate);
	clock_anchor = 0;
	clock_samples = 0;
	for (auto &f : *std::atomic_load(&feeds))
		f->SetDeviceRate(rate.load());

	start_ns = os_gettime_ns();
	last_switch_ns = 0;
	running = true;
	if (!backend->Start()) {
		running = false;
		do_log(LOG_WARNING, "driver failed to start");
		set_status(Status::Error, "start");
		return;
	}
	do_log(LOG_INFO,
	       "running: %u Hz, buffer %ld (%.2f ms), latency in %ld / out %ld frames, %zu in / %zu out channels",
	       rate.load(), size, size * 1000.0 / rate, li, lo, used_in.size(), used_out.size());
	std::lock_guard<std::mutex> g(cfg_mutex);
	status.state = Status::Running;
	status.driver = driver;
	status.error.clear();
	status.rate = rate.load();
	status.buffer = size;
	status.in_latency = li;
	status.out_latency = lo;
	status.resampled = resampled;
}

void Host::OnBufferSwitch(long index)
{
	std::lock_guard<std::mutex> g(process_mutex);
	if (!running)
		return;
	last_switch_ns = os_gettime_ns();
	const long n = size;
	const uint64_t now = os_gettime_ns();
	index &= 1;

	/* this input block's start time on the driver clock */
	const uint64_t wall = now - in_latency_ns;
	uint64_t block_ts = clock_anchor + util_mul_div64(clock_samples, 1000000000ULL, rate);
	const uint64_t drift = block_ts > wall ? block_ts - wall : wall - block_ts;
	if (!clock_anchor || drift > 20000000ULL) { /* start, or a stall / clock skew of 20 ms+ */
		if (clock_anchor && clock_reanchors++ < 20)
			blog(LOG_INFO, "[asio] driver clock re-anchored (%.1f ms off)", drift / 1e6);
		clock_anchor = wall;
		clock_samples = 0;
		block_ts = wall;
	}
	clock_samples += (uint64_t)n;
	const uint64_t block_end = block_ts + util_mul_div64((uint64_t)n, 1000000000ULL, rate);

	/* inputs -> OBS (filters run right here, so direct monitoring below sees this block) */
	for (size_t i = 0; i < slots.size(); i++)
		if (slots[i].input)
			to_float(slots[i].buffers[index], slot_type[i], slot_f[i].data(), n);

	for (InputClient *c : inputs) {
		const int l = c->ch_left, r = c->ch_right;
		const int sl = l >= 0 && (size_t)l < in_slot.size() ? in_slot[(size_t)l] : -1;
		const int sr = r >= 0 && (size_t)r < in_slot.size() ? in_slot[(size_t)r] : -1;
		if (sl < 0)
			continue;
		obs_source_audio a = {};
		a.data[0] = (const uint8_t *)slot_f[(size_t)sl].data();
		if (sr >= 0) {
			a.data[1] = (const uint8_t *)slot_f[(size_t)sr].data();
			a.speakers = SPEAKERS_STEREO;
		} else {
			a.speakers = SPEAKERS_MONO;
		}
		a.format = AUDIO_FORMAT_FLOAT_PLANAR;
		a.samples_per_sec = rate;
		a.frames = (uint32_t)n;
		a.timestamp = block_ts;
		obs_source_output_audio(c->source, &a);
	}

	/* buses on the ASIO clock (obs-audio-bus): everything up to the end of this input block -
	 * the inputs' sends above already landed, so voice, reverb and master all leave in this
	 * very buffer switch */
	{
		uint8_t stack[64];
		calldata_t cd;
		calldata_init_fixed(&cd, stack, sizeof(stack));
		calldata_set_int(&cd, "end_ts", (long long)block_end);
		proc_handler_call(obs_get_proc_handler(), "audio_bus_clock_tick", &cd);
	}

	/* feeds -> outputs */
	for (size_t i = 0; i < slots.size(); i++)
		if (!slots[i].input)
			std::fill(slot_f[i].begin(), slot_f[i].end(), 0.0f);
	auto list = std::atomic_load(&feeds);
	for (auto &f : *list) {
		const int l = f->out_left, r = f->out_right;
		const int sl = l >= 0 && (size_t)l < out_slot.size() ? out_slot[(size_t)l] : -1;
		const int sr = r >= 0 && (size_t)r < out_slot.size() ? out_slot[(size_t)r] : -1;
		if (sl < 0 && sr < 0)
			continue;
		f->Pull(tmp_l.data(), tmp_r.data(), n);
		if (sl >= 0 && sr < 0 && r < 0) {
			/* mono output channel: both sides */
			float *d = slot_f[(size_t)sl].data();
			for (long k = 0; k < n; k++)
				d[k] += 0.5f * (tmp_l[(size_t)k] + tmp_r[(size_t)k]);
			continue;
		}
		if (sl >= 0) {
			float *d = slot_f[(size_t)sl].data();
			for (long k = 0; k < n; k++)
				d[k] += tmp_l[(size_t)k];
		}
		if (sr >= 0) {
			float *d = slot_f[(size_t)sr].data();
			for (long k = 0; k < n; k++)
				d[k] += tmp_r[(size_t)k];
		}
	}
	for (size_t i = 0; i < slots.size(); i++)
		if (!slots[i].input)
			from_float(slot_f[i].data(), slot_type[i], slots[i].buffers[index], n);
	backend->OutputReady();
}

void Host::Shutdown()
{
	{
		std::lock_guard<std::mutex> g(cfg_mutex);
		shut_down = true;
	}
	{
		std::lock_guard<std::mutex> lk(sched_mutex);
		sched_stop = true;
		sched_cv.notify_all();
	}
	if (sched.joinable())
		sched.join();
	if (backend->IsOpen())
		StopDriver();
	backend->Close();
}

} // namespace vox_asio
