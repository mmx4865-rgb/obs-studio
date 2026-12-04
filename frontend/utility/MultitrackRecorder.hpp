/******************************************************************************
    StudioPulse (DAW): multitrack recording - every armed mixer track to its own file at the
    same time, plus the master mix, with markers.

    Timing: every file starts at the same instant T0 (the press of REC) on the mix timeline.
    Each track's samples are placed by their mix-timeline timestamps (libobs
    obs_source_add_audio_timeline_callback: after timing adjustment, smoothing and sync offset),
    the master by the output's own timestamps - so the files line up with each other and with
    the program audio sample for sample, gaps are filled with silence and all files end equally
    long. Audio threads only copy into a queue; one writer thread places, encodes and writes.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include "AudioFileWriter.hpp"

#include <obs.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace MTRec {

struct TrackSpec {
	OBSSource source;
	std::string name;
	int number = 0;              /* mixer track number (file name prefix) */
	uint32_t color = 0xFFFFFFFF; /* 0xRRGGBB, or none */
};

struct SessionSpec {
	std::string dir;   /* session folder (created by the caller), UTF-8 */
	std::string title; /* project / folder name */
	Format format = Format::Wav24;
	bool master = true; /* also record the master mix (output track 1) */
	std::vector<TrackSpec> tracks;
};

struct Marker {
	int number = 0;
	uint64_t ns = 0;   /* os_gettime_ns() when it was set */
	int64_t frame = 0; /* from T0 (set when the files are finished) */
	std::string name;
	std::string wallclock; /* local yyyy-mm-dd hh:mm:ss.mmm */
};

class Session;

/* One recording at a time. UI thread only (AddMarker also from the UI thread). */
class Recorder {
public:
	static Recorder &Get();

	bool Start(const SessionSpec &spec, std::string &error);
	/* returns at once: the writer thread pads, finishes the files and writes the projects */
	void Stop();
	/* stops and waits for the files to be finished (shutdown) */
	void StopAndWait();

	bool Recording() const; /* REC on */
	bool Busy() const;      /* recording or finishing */
	double Seconds() const; /* since T0 while recording */
	/* adds a marker at this instant; returns its number (0: not recording) */
	int AddMarker(const std::string &name = std::string());
	int MarkerCount() const;
	/* names a marker afterwards (until the files are finished) */
	bool RenameMarker(int number, const std::string &name);

	/* after a recording finished: polled by the UI; returns true once per finished session */
	bool TakeFinished(std::string &dir, std::string &error);

private:
	Recorder() = default;
	std::unique_ptr<Session> session;
	void Reap();
};

} // namespace MTRec
