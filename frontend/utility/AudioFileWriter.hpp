/******************************************************************************
    StudioPulse (DAW): track audio files for multitrack recording.

    - WAV: BWF (bext chunk with the start time as TimeReference, so a DAW can place the file
      at its recorded time), turns into RF64 by itself past 4 GB, markers as cue + labl chunks.
    - FLAC: a small built-in encoder (fixed predictors, Rice coding, stereo decorrelation), no
      external library needed.

    Writers are used from one thread (the recorder's writer thread).

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace MTRec {

enum class Format { Wav24, WavFloat, Flac24, Flac16 };

const char *FormatExtension(Format f); /* "wav" / "flac" */
bool FormatIsFlac(Format f);
int FormatBits(Format f);

struct FileMarker {
	uint64_t frame; /* from the start of the file */
	std::string name;
};

struct FileInfo {
	uint32_t sampleRate = 48000;
	uint32_t channels = 2;
	/* BWF: start of the recording as samples since local midnight, and its date/time */
	uint64_t timeReference = 0;
	std::string date; /* yyyy-mm-dd */
	std::string time; /* hh:mm:ss */
	std::string description;
};

class AudioFileWriter {
public:
	virtual ~AudioFileWriter() = default;
	/* planar float, `frames` per channel; null channel pointer = silence */
	virtual bool Write(const float *const *planes, size_t frames) = 0;
	bool WriteSilence(size_t frames);
	/* writes headers/trailers; markers (WAV only) go into cue/labl chunks. Closes the file. */
	virtual bool Finish(const std::vector<FileMarker> &markers) = 0;
	uint64_t Frames() const { return frames; }
	const std::string &Error() const { return error; }

	static std::unique_ptr<AudioFileWriter> Create(Format fmt, const std::string &path, const FileInfo &info);

protected:
	uint64_t frames = 0;
	std::string error;
};

} // namespace MTRec
