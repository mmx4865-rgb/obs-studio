/******************************************************************************
    StudioPulse (DAW): multitrack recording (see MultitrackRecorder.hpp).

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "MultitrackRecorder.hpp"

#include <util/platform.h>
#include <util/threading.h>
#include <util/util_uint64.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <thread>

namespace MTRec {

namespace {

constexpr uint64_t kMs = 1000000ULL;

/* local wall clock of a system_clock time point */
struct WallTime {
	std::tm tm{};
	int ms = 0;
};

WallTime LocalTime(std::chrono::system_clock::time_point tp)
{
	WallTime w;
	const std::time_t t = std::chrono::system_clock::to_time_t(tp);
#ifdef _WIN32
	localtime_s(&w.tm, &t);
#else
	localtime_r(&t, &w.tm);
#endif
	w.ms = (int)(std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count() % 1000);
	if (w.ms < 0)
		w.ms += 1000;
	return w;
}

std::string Fmt(const char *f, const WallTime &w)
{
	char buf[64];
	std::strftime(buf, sizeof(buf), f, &w.tm);
	return buf;
}

/* "12.345678" from a frame count, independent of the C locale */
std::string SecStr(int64_t frames, uint32_t rate)
{
	const bool neg = frames < 0;
	const uint64_t f = (uint64_t)(neg ? -frames : frames);
	const uint64_t us = util_mul_div64(f, 1000000ULL, rate);
	char buf[48];
	snprintf(buf, sizeof(buf), "%s%llu.%06llu", neg ? "-" : "", (unsigned long long)(us / 1000000ULL),
		 (unsigned long long)(us % 1000000ULL));
	return buf;
}

/* "h:mm:ss.mmm" */
std::string Clock(int64_t frames, uint32_t rate)
{
	const uint64_t ms = frames > 0 ? util_mul_div64((uint64_t)frames, 1000ULL, rate) : 0;
	char buf[48];
	snprintf(buf, sizeof(buf), "%llu:%02llu:%02llu.%03llu", (unsigned long long)(ms / 3600000ULL),
		 (unsigned long long)(ms / 60000ULL % 60), (unsigned long long)(ms / 1000ULL % 60),
		 (unsigned long long)(ms % 1000ULL));
	return buf;
}

/* a file name part: no path / reserved characters, no trailing dots or spaces (Windows) */
std::string SafeFileName(const std::string &in)
{
	std::string s;
	for (unsigned char c : in) {
		if (c < 0x20 || strchr("<>:\"/\\|?*", c))
			s += '_';
		else
			s += (char)c;
	}
	/* at most ~80 bytes, cut on a UTF-8 boundary */
	if (s.size() > 80) {
		size_t n = 80;
		while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80)
			n--;
		s.resize(n);
	}
	while (!s.empty() && (s.back() == '.' || s.back() == ' '))
		s.pop_back();
	return s.empty() ? std::string("Track") : s;
}

/* a string for a .RPP line: quoted the way REAPER reads it */
std::string RppQuote(std::string s)
{
	for (char &c : s)
		if (c == '\n' || c == '\r' || c == '\t')
			c = ' ';
	if (s.find('"') == std::string::npos)
		return "\"" + s + "\"";
	if (s.find('\'') == std::string::npos)
		return "'" + s + "'";
	if (s.find('`') == std::string::npos)
		return "`" + s + "`";
	std::replace(s.begin(), s.end(), '"', '\'');
	return "\"" + s + "\"";
}

std::string CsvQuote(const std::string &s)
{
	std::string o = "\"";
	for (char c : s) {
		if (c == '"')
			o += '"';
		o += (c == '\n' || c == '\r') ? ' ' : c;
	}
	return o + "\"";
}

bool WriteText(const std::string &path, const std::string &text, bool bom)
{
	return os_quick_write_utf8_file(path.c_str(), text.data(), text.size(), bom);
}

struct Chunk {
	int stream = 0;
	uint64_t ts = 0;
	uint32_t frames = 0;
	std::vector<float> data; /* planar: channel c at c * frames */
};

} // namespace

/* ------------------------------------------------------------------------------------------ */

struct Stream {
	class Session *session = nullptr;
	int index = 0;
	bool master = false;
	bool clockOnly = false; /* the master mix, not recorded: only the tick grid for T0 */
	OBSSource source;       /* tracks: kept alive while the callback is connected */
	std::string name;
	std::string file; /* relative to the session folder */
	int number = 0;
	uint32_t color = 0xFFFFFFFF;
	std::unique_ptr<AudioFileWriter> writer;
	bool connected = false;

	/* writer thread */
	int64_t written = 0;
	bool gotData = false;
	bool failed = false;
	uint64_t lastDataNs = 0;
};

class Session {
public:
	SessionSpec spec;
	uint32_t rate = 48000;
	uint32_t channels = 2;
	uint64_t requestNs = 0; /* REC pressed */
	uint64_t t0 = 0;        /* writer thread: the master tick at requestNs (file start) */
	int clockIndex = 0;     /* the master mix stream */
	std::chrono::system_clock::time_point wall0;
	std::vector<std::unique_ptr<Stream>> streams;

	std::mutex qmutex;
	std::condition_variable cv;
	std::deque<Chunk> queue;
	size_t queuedFrames = 0;
	bool overrun = false;
	std::atomic<bool> accepting{true};

	std::atomic<bool> stopRequested{false};
	std::atomic<uint64_t> stopNs{0};
	std::atomic<bool> finished{false};
	std::thread thread;

	mutable std::mutex markerMutex;
	std::vector<Marker> markers;

	std::string error; /* writer thread; read after `finished` */

	~Session()
	{
		Disconnect();
		if (thread.joinable())
			thread.join();
	}

	/* T0 is a master tick: like the mixer (mix_audio), a source's samples go to the frame
	 * truncated from the tick; the tick grid itself is in whole frames whose nanoseconds were
	 * truncated, hence the 2 ns allowance */
	int64_t FrameAt(uint64_t ts) const
	{
		const uint64_t eps = 2;
		if (ts + eps >= t0)
			return (int64_t)util_mul_div64(ts + eps - t0, rate, 1000000000ULL);
		return -(int64_t)util_mul_div64(t0 - ts - eps, rate, 1000000000ULL) - 1;
	}

	void Push(int stream, const uint8_t *const *planes, uint32_t frames, uint64_t ts)
	{
		if (!accepting.load(std::memory_order_relaxed) || !frames)
			return;
		Chunk c;
		c.stream = stream;
		c.ts = ts;
		c.frames = frames;
		c.data.resize((size_t)channels * frames);
		for (uint32_t ch = 0; ch < channels; ch++) {
			float *dst = c.data.data() + (size_t)ch * frames;
			if (planes[ch])
				memcpy(dst, planes[ch], sizeof(float) * frames);
			else
				memset(dst, 0, sizeof(float) * frames);
		}
		{
			std::lock_guard<std::mutex> l(qmutex);
			/* the writer cannot keep up (disk too slow): drop rather than eat all memory */
			if (queuedFrames + frames > (size_t)rate * 30 * streams.size()) {
				overrun = true;
				return;
			}
			queuedFrames += frames;
			queue.push_back(std::move(c));
		}
		cv.notify_one();
	}

	static void SourceAudio(void *param, obs_source_t *, const struct audio_data *ad, bool)
	{
		auto *s = static_cast<Stream *>(param);
		s->session->Push(s->index, ad->data, ad->frames, ad->timestamp);
	}

	static void MasterAudio(void *param, size_t, struct audio_data *ad)
	{
		auto *s = static_cast<Stream *>(param);
		s->session->Push(s->index, ad->data, ad->frames, ad->timestamp);
	}

	void Connect()
	{
		for (auto &s : streams) {
			if (s->master) {
				s->connected = audio_output_connect(obs_get_audio(), 0, nullptr, MasterAudio, s.get());
				if (!s->connected)
					blog(LOG_WARNING, "[multitrack] could not connect to the master mix");
			} else {
				obs_source_add_audio_timeline_callback(s->source, SourceAudio, s.get());
				s->connected = true;
			}
		}
	}

	/* after this no callback runs any more (removal waits for a call in progress) */
	void Disconnect()
	{
		accepting = false;
		for (auto &s : streams) {
			if (!s->connected)
				continue;
			if (s->master)
				audio_output_disconnect(obs_get_audio(), 0, MasterAudio, s.get());
			else
				obs_source_remove_audio_timeline_callback(s->source, SourceAudio, s.get());
			s->connected = false;
		}
	}

	void Fail(Stream &s)
	{
		if (s.failed)
			return;
		s.failed = true;
		const std::string e = s.writer ? s.writer->Error() : std::string("no file");
		blog(LOG_ERROR, "[multitrack] '%s': %s", s.file.c_str(), e.c_str());
		if (error.empty())
			error = s.file + ": " + e;
	}

	void Place(const Chunk &c, int64_t limit)
	{
		Stream &s = *streams[c.stream];
		if (s.failed || s.clockOnly)
			return;
		s.lastDataNs = os_gettime_ns();
		const int64_t n = c.frames;
		int64_t pos = FrameAt(c.ts);
		/* within a millisecond of where the last block ended: rounding, keep it seamless */
		const int64_t tol = std::max<int64_t>(2, rate / 1000);
		if (s.gotData && pos != s.written && std::llabs(pos - s.written) <= tol)
			pos = s.written;
		s.gotData = true;

		const int64_t start = std::max(pos, s.written);
		const int64_t skip = start - pos; /* already covered (overlap) or before T0 */
		if (skip >= n || start >= limit)
			return;
		int64_t count = n - skip;
		if (start + count > limit)
			count = limit - start;
		if (start - s.written > (int64_t)rate * 3600 * 24) {
			blog(LOG_WARNING, "[multitrack] '%s': timestamp jump ignored", s.name.c_str());
			return;
		}
		if (start > s.written && !s.writer->WriteSilence((size_t)(start - s.written))) {
			Fail(s);
			return;
		}
		const float *planes[MAX_AUDIO_CHANNELS] = {};
		for (uint32_t ch = 0; ch < channels && ch < MAX_AUDIO_CHANNELS; ch++)
			planes[ch] = c.data.data() + (size_t)ch * c.frames + skip;
		if (!s.writer->Write(planes, (size_t)count)) {
			Fail(s);
			return;
		}
		s.written = start + count;
	}

	void Run()
	{
		os_set_thread_name("multitrack-rec");
		std::deque<Chunk> local, held;
		bool haveT0 = false;
		bool stopSeen = false;
		bool stopping = false;
		int64_t endFrame = INT64_MAX;
		uint64_t stopWall = 0;

		for (;;) {
			{
				std::unique_lock<std::mutex> l(qmutex);
				cv.wait_for(l, std::chrono::milliseconds(50),
					    [&] { return !queue.empty() || (stopRequested && !stopSeen); });
				local.swap(queue);
				queuedFrames = 0;
			}
			if (stopRequested && !stopSeen) {
				stopSeen = true;
				stopWall = os_gettime_ns();
			}

			/* T0: the master tick that holds the press of REC (the mix comes after the audio
			 * buffering: the tracks' audio is held until then) */
			if (!haveT0) {
				for (Chunk &c : local) {
					if (!haveT0 && c.stream == clockIndex &&
					    c.ts + util_mul_div64(c.frames, 1000000000ULL, rate) > requestNs) {
						t0 = c.ts;
						haveT0 = true;
					}
					held.push_back(std::move(c));
				}
				local.clear();
				if (!haveT0 && os_gettime_ns() - requestNs > 2000 * kMs) {
					blog(LOG_WARNING,
					     "[multitrack] no master mix: tracks start at the press of REC");
					t0 = requestNs;
					haveT0 = true;
				}
				if (!haveT0)
					continue;
				local.swap(held);
			}

			if (stopSeen && !stopping) {
				stopping = true;
				/* every file ends here: at the stop instant, or later if a track (with a
				 * positive sync offset) already got further */
				endFrame = std::max<int64_t>(FrameAt(stopNs), 0);
				for (auto &s : streams)
					endFrame = std::max(endFrame, s->written);
			}
			for (const Chunk &c : local)
				Place(c, stopping ? endFrame : INT64_MAX);
			local.clear();

			if (stopping) {
				/* wait until every track reached the end (the master comes after the audio
				 * buffering); a track that gets no more audio is padded with silence */
				const uint64_t now = os_gettime_ns();
				bool done = true;
				for (auto &s : streams) {
					if (s->failed || s->clockOnly || s->written >= endFrame)
						continue;
					if (now - stopWall < 300 * kMs ||
					    (s->lastDataNs && now - s->lastDataNs < 300 * kMs))
						done = false;
				}
				if (done || now - stopWall > 3000 * kMs)
					break;
			}
		}

		Disconnect();
		{
			std::lock_guard<std::mutex> l(qmutex);
			local.swap(queue);
			queuedFrames = 0;
		}
		for (const Chunk &c : local)
			Place(c, endFrame);
		local.clear();

		std::vector<Marker> marks;
		{
			std::lock_guard<std::mutex> l(markerMutex);
			marks = markers;
		}
		for (Marker &m : marks)
			m.frame = FrameAt(m.ns);
		std::vector<FileMarker> fileMarks;
		for (const Marker &m : marks)
			if (m.frame >= 0 && m.frame <= endFrame)
				fileMarks.push_back({(uint64_t)m.frame, m.name});

		for (auto &sp : streams) {
			Stream &s = *sp;
			if (s.clockOnly)
				continue;
			if (!s.failed && s.written < endFrame &&
			    !s.writer->WriteSilence((size_t)(endFrame - s.written)))
				Fail(s);
			if (!s.failed && !s.writer->Finish(fileMarks))
				Fail(s);
			s.writer.reset();
		}
		{
			std::lock_guard<std::mutex> l(qmutex);
			if (overrun && error.empty())
				error = "the disk could not keep up: some audio was dropped";
		}
		WriteProjects(marks, endFrame);
		blog(LOG_INFO, "[multitrack] finished: %s (%s s, %zu files, %zu markers)%s%s", spec.dir.c_str(),
		     SecStr(endFrame, rate).c_str(), streams.size() - (spec.master ? 0 : 1), marks.size(),
		     error.empty() ? "" : " - ", error.c_str());
		finished = true;
	}

	void WriteProjects(const std::vector<Marker> &marks, int64_t endFrame)
	{
		const std::string dir = spec.dir + "/";

		/* markers.csv (UTF-8 with BOM, opens in spreadsheet programs) */
		std::string csv = "#,Name,Time,Seconds,Samples,Wallclock\r\n";
		for (const Marker &m : marks)
			csv += std::to_string(m.number) + "," + CsvQuote(m.name) + "," + Clock(m.frame, rate) + "," +
			       SecStr(m.frame, rate) + "," + std::to_string(m.frame) + "," + m.wallclock + "\r\n";
		if (!WriteText(dir + "markers.csv", csv, true) && error.empty())
			error = "markers.csv could not be written";

		/* markers.json: markers and the session's files */
		OBSDataAutoRelease root = obs_data_create();
		obs_data_set_string(root, "app", "StudioPulse (DAW)");
		obs_data_set_string(root, "title", spec.title.c_str());
		obs_data_set_string(root, "start", Fmt("%Y-%m-%dT%H:%M:%S", LocalTime(wall0)).c_str());
		obs_data_set_int(root, "sample_rate", rate);
		obs_data_set_int(root, "channels", channels);
		obs_data_set_int(root, "length_samples", endFrame);
		obs_data_set_double(root, "length_seconds", (double)endFrame / rate);
		OBSDataArrayAutoRelease jm = obs_data_array_create();
		for (const Marker &m : marks) {
			OBSDataAutoRelease o = obs_data_create();
			obs_data_set_int(o, "index", m.number);
			obs_data_set_string(o, "name", m.name.c_str());
			obs_data_set_double(o, "seconds", (double)m.frame / rate);
			obs_data_set_int(o, "samples", m.frame);
			obs_data_set_string(o, "time", Clock(m.frame, rate).c_str());
			obs_data_set_string(o, "wallclock", m.wallclock.c_str());
			obs_data_array_push_back(jm, o);
		}
		obs_data_set_array(root, "markers", jm);
		OBSDataArrayAutoRelease jt = obs_data_array_create();
		for (auto &s : streams) {
			if (s->clockOnly)
				continue;
			OBSDataAutoRelease o = obs_data_create();
			obs_data_set_int(o, "number", s->number);
			obs_data_set_string(o, "name", s->name.c_str());
			obs_data_set_string(o, "file", s->file.c_str());
			obs_data_set_bool(o, "master", s->master);
			obs_data_array_push_back(jt, o);
		}
		obs_data_set_array(root, "tracks", jt);
		const char *json = obs_data_get_json_pretty(root);
		if ((!json || !WriteText(dir + "markers.json", json, false)) && error.empty())
			error = "markers.json could not be written";

		/* REAPER project (.RPP, plain text): one track per file at 0, markers, master muted
		 * (it is the mix of the other tracks: a reference) */
		std::string r;
		r += "<REAPER_PROJECT 0.1 \"6.0/StudioPulse\" " +
		     std::to_string((long long)std::chrono::system_clock::to_time_t(wall0)) + "\n";
		r += "  SAMPLERATE " + std::to_string(rate) + " 0 0\n";
		for (const Marker &m : marks)
			r += "  MARKER " + std::to_string(m.number) + " " + SecStr(m.frame, rate) + " " +
			     RppQuote(m.name) + " 0\n";
		const std::string len = SecStr(endFrame, rate);
		const char *srcType = FormatIsFlac(spec.format) ? "FLAC" : "WAVE";
		const uint32_t nchan = channels <= 2 ? 2 : channels + (channels & 1);
		for (auto &s : streams) {
			if (s->clockOnly)
				continue;
			r += "  <TRACK\n";
			r += "    NAME " + RppQuote(s->master ? s->name + " (reference)" : s->name) + "\n";
			if (s->color != 0xFFFFFFFF) {
				/* Windows colour value (0x00BBGGRR) with the "custom colour" flag */
				const uint32_t c = s->color;
				const uint32_t bgr = ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF);
				r += "    PEAKCOL " + std::to_string(0x1000000 | bgr) + "\n";
			}
			r += std::string("    MUTESOLO ") + (s->master ? "1" : "0") + " 0 0\n";
			r += "    NCHAN " + std::to_string(nchan) + "\n";
			r += "    <ITEM\n";
			r += "      POSITION 0\n";
			r += "      LENGTH " + len + "\n";
			r += "      NAME " + RppQuote(s->file) + "\n";
			r += std::string("      <SOURCE ") + srcType + "\n";
			r += "        FILE " + RppQuote(s->file) + "\n";
			r += "      >\n";
			r += "    >\n";
			r += "  >\n";
		}
		r += ">\n";
		if (!WriteText(dir + SafeFileName(spec.title) + ".RPP", r, false) && error.empty())
			error = "the .RPP project could not be written";
	}
};

/* ------------------------------------------------------------------------------------------ */

static std::string g_finishedDir, g_finishedError;
static bool g_finishedPending = false;

Recorder &Recorder::Get()
{
	static Recorder r;
	return r;
}

bool Recorder::Start(const SessionSpec &spec, std::string &error)
{
	Reap();
	if (session) {
		error = "a multitrack recording is still being finished";
		return false;
	}
	if (spec.tracks.empty() && !spec.master) {
		error = "no track is armed for recording";
		return false;
	}
	audio_t *audio = obs_get_audio();
	if (!audio) {
		error = "audio is not running";
		return false;
	}

	auto s = std::make_unique<Session>();
	s->spec = spec;
	s->rate = audio_output_get_sample_rate(audio);
	s->channels = (uint32_t)audio_output_get_channels(audio);
	s->wall0 = std::chrono::system_clock::now();
	s->requestNs = os_gettime_ns();

	const WallTime wt = LocalTime(s->wall0);
	FileInfo info;
	info.sampleRate = s->rate;
	info.channels = s->channels;
	info.date = Fmt("%Y-%m-%d", wt);
	info.time = Fmt("%H:%M:%S", wt);
	const uint64_t msOfDay = (uint64_t)((wt.tm.tm_hour * 60 + wt.tm.tm_min) * 60 + wt.tm.tm_sec) * 1000 + wt.ms;
	info.timeReference = util_mul_div64(msOfDay, s->rate, 1000);

	auto add = [&](bool master, const OBSSource &src, const std::string &name, int number, uint32_t color) {
		auto st = std::make_unique<Stream>();
		st->session = s.get();
		st->index = (int)s->streams.size();
		st->master = master;
		st->source = src;
		st->name = name;
		st->number = number;
		st->color = color;
		char prefix[16];
		snprintf(prefix, sizeof(prefix), "%02d ", number);
		st->file = std::string(prefix) + SafeFileName(name) + "." + FormatExtension(spec.format);
		FileInfo fi = info;
		fi.description = spec.title + " - " + name;
		st->writer = AudioFileWriter::Create(spec.format, spec.dir + "/" + st->file, fi);
		if (!st->writer->Error().empty()) {
			error = st->writer->Error();
			return false;
		}
		s->streams.push_back(std::move(st));
		return true;
	};
	if (spec.master) {
		if (!add(true, OBSSource(), "Master", 0, 0xFFFFFFFF))
			return false;
	} else { /* not recorded, but its ticks set T0 */
		auto st = std::make_unique<Stream>();
		st->session = s.get();
		st->index = (int)s->streams.size();
		st->master = true;
		st->clockOnly = true;
		st->name = "Master";
		s->streams.push_back(std::move(st));
	}
	s->clockIndex = 0;
	for (const TrackSpec &t : spec.tracks)
		if (!t.source || !add(false, t.source, t.name, t.number, t.color)) {
			if (error.empty())
				error = "a track went away";
			return false;
		}

	s->Connect();
	Session *raw = s.get();
	s->thread = std::thread([raw] { raw->Run(); });
	blog(LOG_INFO, "[multitrack] recording %zu file(s) to %s (%u Hz, %u ch, %s)",
	     s->streams.size() - (spec.master ? 0 : 1), spec.dir.c_str(), s->rate, s->channels,
	     FormatExtension(spec.format));
	session = std::move(s);
	return true;
}

void Recorder::Stop()
{
	if (!session || session->stopRequested)
		return;
	session->stopNs = os_gettime_ns();
	session->stopRequested = true;
	session->cv.notify_one();
	blog(LOG_INFO, "[multitrack] stop (%.3f s)", (double)(session->stopNs - session->requestNs) / 1e9);
}

void Recorder::StopAndWait()
{
	if (!session)
		return;
	Stop();
	if (session->thread.joinable())
		session->thread.join();
	Reap();
}

void Recorder::Reap()
{
	if (!session || !session->finished)
		return;
	if (session->thread.joinable())
		session->thread.join();
	g_finishedDir = session->spec.dir;
	g_finishedError = session->error;
	g_finishedPending = true;
	session.reset();
}

bool Recorder::Recording() const
{
	return session && !session->stopRequested;
}

bool Recorder::Busy() const
{
	return !!session;
}

double Recorder::Seconds() const
{
	if (!Recording())
		return 0.0;
	return (double)(os_gettime_ns() - session->requestNs) / 1e9;
}

int Recorder::AddMarker(const std::string &name)
{
	if (!Recording())
		return 0;
	const uint64_t now = os_gettime_ns();
	const auto wall = std::chrono::system_clock::now();
	std::lock_guard<std::mutex> l(session->markerMutex);
	Marker m;
	m.number = (int)session->markers.size() + 1;
	m.ns = now; /* in frames once T0 is known (when the files are finished) */
	m.name = name.empty() ? "M" + std::to_string(m.number) : name;
	const WallTime wt = LocalTime(wall);
	char ms[8];
	snprintf(ms, sizeof(ms), ".%03d", wt.ms);
	m.wallclock = Fmt("%Y-%m-%d %H:%M:%S", wt) + ms;
	session->markers.push_back(m);
	blog(LOG_INFO, "[multitrack] marker %d '%s' at %.3f s", m.number, m.name.c_str(),
	     (double)(now - session->requestNs) / 1e9);
	return m.number;
}

int Recorder::MarkerCount() const
{
	if (!session)
		return 0;
	std::lock_guard<std::mutex> l(session->markerMutex);
	return (int)session->markers.size();
}

bool Recorder::RenameMarker(int number, const std::string &name)
{
	if (!session || name.empty())
		return false;
	std::lock_guard<std::mutex> l(session->markerMutex);
	if (number < 1 || number > (int)session->markers.size())
		return false;
	session->markers[number - 1].name = name;
	return true;
}

bool Recorder::TakeFinished(std::string &dir, std::string &error)
{
	Reap();
	if (!g_finishedPending)
		return false;
	g_finishedPending = false;
	dir = g_finishedDir;
	error = g_finishedError;
	return true;
}

} // namespace MTRec
