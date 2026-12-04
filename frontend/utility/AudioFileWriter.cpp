/******************************************************************************
    StudioPulse (DAW): track audio files for multitrack recording (WAV/BWF/RF64, FLAC).

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "AudioFileWriter.hpp"

#include <util/platform.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace MTRec {

const char *FormatExtension(Format f)
{
	return FormatIsFlac(f) ? "flac" : "wav";
}

bool FormatIsFlac(Format f)
{
	return f == Format::Flac24 || f == Format::Flac16;
}

int FormatBits(Format f)
{
	switch (f) {
	case Format::Flac16:
		return 16;
	case Format::WavFloat:
		return 32;
	default:
		return 24;
	}
}

bool AudioFileWriter::WriteSilence(size_t n)
{
	const float *none[8] = {};
	while (n) {
		const size_t chunk = std::min<size_t>(n, 4096);
		if (!Write(none, chunk))
			return false;
		n -= chunk;
	}
	return true;
}

/* ------------------------------------------------------------------------------------------ */
/* little-endian helpers                                                                      */

static void put_le(std::vector<uint8_t> &b, uint64_t v, int bytes)
{
	for (int i = 0; i < bytes; i++)
		b.push_back((uint8_t)(v >> (8 * i)));
}

static void put_tag(std::vector<uint8_t> &b, const char *tag)
{
	b.insert(b.end(), tag, tag + 4);
}

static void put_fixed_str(std::vector<uint8_t> &b, const std::string &s, size_t len)
{
	for (size_t i = 0; i < len; i++)
		b.push_back(i < s.size() ? (uint8_t)s[i] : 0);
}

static inline int32_t to_int(float v, int bits)
{
	const double scale = (double)(1u << (bits - 1));
	double d = std::isfinite(v) ? (double)v * scale : 0.0;
	d = std::nearbyint(d);
	if (d > scale - 1.0)
		d = scale - 1.0;
	if (d < -scale)
		d = -scale;
	return (int32_t)d;
}

/* ------------------------------------------------------------------------------------------ */
/* WAV (BWF, RF64 past 4 GB)                                                                  */

class WavWriter : public AudioFileWriter {
public:
	WavWriter(Format fmt, const FileInfo &info) : fmt(fmt), info(info) {}
	~WavWriter() override
	{
		if (f)
			fclose(f);
	}

	bool Open(const std::string &path)
	{
		f = os_fopen(path.c_str(), "wb");
		if (!f) {
			error = "cannot create " + path;
			return false;
		}
		const bool isFloat = fmt == Format::WavFloat;
		bytesPerSample = isFloat ? 4 : 3;
		const uint32_t ch = info.channels;
		const uint32_t align = ch * bytesPerSample;

		std::vector<uint8_t> h;
		put_tag(h, "RIFF");
		put_le(h, 0, 4);
		put_tag(h, "WAVE");
		/* JUNK: becomes the ds64 chunk if the file grows past 4 GB */
		ds64Pos = h.size();
		put_tag(h, "JUNK");
		put_le(h, 28, 4);
		h.insert(h.end(), 28, 0);

		put_tag(h, "fmt ");
		if (ch > 2) {
			put_le(h, 40, 4);
			put_le(h, 0xFFFE, 2); /* WAVE_FORMAT_EXTENSIBLE */
			put_le(h, ch, 2);
			put_le(h, info.sampleRate, 4);
			put_le(h, (uint64_t)info.sampleRate * align, 4);
			put_le(h, align, 2);
			put_le(h, bytesPerSample * 8, 2);
			put_le(h, 22, 2);
			put_le(h, bytesPerSample * 8, 2);
			static const uint32_t masks[9] = {0, 0x4, 0x3, 0xB, 0x33, 0x37, 0x3F, 0x13F, 0x63F};
			put_le(h, ch <= 8 ? masks[ch] : 0, 4);
			put_le(h, isFloat ? 3 : 1, 4); /* sub format GUID: xxxxxxxx-0000-0010-8000-00aa00389b71 */
			static const uint8_t guid_tail[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
							      0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
			h.insert(h.end(), guid_tail, guid_tail + 12);
		} else {
			put_le(h, isFloat ? 18 : 16, 4);
			put_le(h, isFloat ? 3 : 1, 2);
			put_le(h, ch, 2);
			put_le(h, info.sampleRate, 4);
			put_le(h, (uint64_t)info.sampleRate * align, 4);
			put_le(h, align, 2);
			put_le(h, bytesPerSample * 8, 2);
			if (isFloat)
				put_le(h, 0, 2);
		}
		if (isFloat) {
			put_tag(h, "fact");
			put_le(h, 4, 4);
			factPos = h.size();
			put_le(h, 0, 4);
		}

		/* bext (Broadcast Wave): description, originator, date/time, TimeReference */
		put_tag(h, "bext");
		put_le(h, 602, 4);
		put_fixed_str(h, info.description, 256);
		put_fixed_str(h, "StudioPulse (DAW)", 32);
		put_fixed_str(h, "", 32);
		put_fixed_str(h, info.date, 10);
		put_fixed_str(h, info.time, 8);
		put_le(h, info.timeReference & 0xFFFFFFFFu, 4);
		put_le(h, info.timeReference >> 32, 4);
		put_le(h, 1, 2);           /* version */
		h.insert(h.end(), 64, 0);  /* UMID */
		h.insert(h.end(), 10, 0);  /* loudness (unset) */
		h.insert(h.end(), 180, 0); /* reserved */

		put_tag(h, "data");
		dataSizePos = h.size();
		put_le(h, 0, 4);
		if (fwrite(h.data(), 1, h.size(), f) != h.size()) {
			error = "write failed";
			return false;
		}
		return true;
	}

	bool Write(const float *const *planes, size_t n) override
	{
		if (!f)
			return false;
		const uint32_t ch = info.channels;
		buf.resize(n * ch * bytesPerSample);
		uint8_t *o = buf.data();
		for (size_t i = 0; i < n; i++) {
			for (uint32_t c = 0; c < ch; c++) {
				const float v = planes[c] ? planes[c][i] : 0.0f;
				if (bytesPerSample == 4) {
					const float fv = std::isfinite(v) ? v : 0.0f;
					memcpy(o, &fv, 4); /* little-endian hosts only (x86/ARM) */
					o += 4;
				} else {
					const int32_t s = to_int(v, 24);
					o[0] = (uint8_t)s;
					o[1] = (uint8_t)(s >> 8);
					o[2] = (uint8_t)(s >> 16);
					o += 3;
				}
			}
		}
		if (fwrite(buf.data(), 1, buf.size(), f) != buf.size()) {
			error = "write failed (disk full?)";
			return false;
		}
		frames += n;
		dataBytes += buf.size();
		return true;
	}

	bool Finish(const std::vector<FileMarker> &markers) override
	{
		if (!f)
			return false;
		bool ok = true;
		std::vector<uint8_t> t;
		if (dataBytes & 1)
			t.push_back(0);
		if (!markers.empty()) {
			put_tag(t, "cue ");
			put_le(t, 4 + 24 * markers.size(), 4);
			put_le(t, markers.size(), 4);
			for (size_t i = 0; i < markers.size(); i++) {
				const uint32_t pos = (uint32_t)std::min<uint64_t>(markers[i].frame, 0xFFFFFFFFu);
				put_le(t, i + 1, 4); /* id */
				put_le(t, pos, 4);   /* position */
				put_tag(t, "data");
				put_le(t, 0, 4); /* chunk start */
				put_le(t, 0, 4); /* block start */
				put_le(t, pos, 4);
			}
			std::vector<uint8_t> adtl;
			put_tag(adtl, "adtl");
			for (size_t i = 0; i < markers.size(); i++) {
				const std::string &s = markers[i].name;
				put_tag(adtl, "labl");
				put_le(adtl, 4 + s.size() + 1, 4);
				put_le(adtl, i + 1, 4);
				adtl.insert(adtl.end(), s.begin(), s.end());
				adtl.push_back(0);
				if ((s.size() + 1) & 1)
					adtl.push_back(0);
			}
			put_tag(t, "LIST");
			put_le(t, adtl.size(), 4);
			t.insert(t.end(), adtl.begin(), adtl.end());
		}
		if (!t.empty() && fwrite(t.data(), 1, t.size(), f) != t.size())
			ok = false;

		const int64_t end = os_ftelli64(f);
		const uint64_t riffSize = end > 8 ? (uint64_t)end - 8 : 0;
		const bool rf64 = riffSize > 0xFFFFFFFFull || dataBytes > 0xFFFFFFFFull;
		std::vector<uint8_t> v;
		if (rf64) {
			os_fseeki64(f, 0, SEEK_SET);
			v.clear();
			put_tag(v, "RF64");
			put_le(v, 0xFFFFFFFFu, 4);
			ok = ok && fwrite(v.data(), 1, v.size(), f) == v.size();
			os_fseeki64(f, (int64_t)ds64Pos, SEEK_SET);
			v.clear();
			put_tag(v, "ds64");
			put_le(v, 28, 4);
			put_le(v, riffSize, 8);
			put_le(v, dataBytes, 8);
			put_le(v, frames, 8);
			put_le(v, 0, 4);
			ok = ok && fwrite(v.data(), 1, v.size(), f) == v.size();
		} else {
			os_fseeki64(f, 4, SEEK_SET);
			v.clear();
			put_le(v, riffSize, 4);
			ok = ok && fwrite(v.data(), 1, v.size(), f) == v.size();
		}
		os_fseeki64(f, (int64_t)dataSizePos, SEEK_SET);
		v.clear();
		put_le(v, rf64 ? 0xFFFFFFFFull : dataBytes, 4);
		ok = ok && fwrite(v.data(), 1, v.size(), f) == v.size();
		if (factPos) {
			os_fseeki64(f, (int64_t)factPos, SEEK_SET);
			v.clear();
			put_le(v, std::min<uint64_t>(frames, 0xFFFFFFFFu), 4);
			ok = ok && fwrite(v.data(), 1, v.size(), f) == v.size();
		}
		if (fclose(f) != 0)
			ok = false;
		f = nullptr;
		if (!ok && error.empty())
			error = "finishing the file failed";
		return ok;
	}

private:
	Format fmt;
	FileInfo info;
	FILE *f = nullptr;
	int bytesPerSample = 3;
	size_t ds64Pos = 0;
	size_t factPos = 0;
	size_t dataSizePos = 0;
	uint64_t dataBytes = 0;
	std::vector<uint8_t> buf;
};

/* ------------------------------------------------------------------------------------------ */
/* FLAC                                                                                       */

namespace {

struct BitWriter {
	std::vector<uint8_t> out;
	uint64_t acc = 0;
	int nbits = 0;

	void Clear()
	{
		out.clear();
		acc = 0;
		nbits = 0;
	}
	void Put(uint64_t v, int n) /* n <= 32 */
	{
		if (!n)
			return;
		acc = (acc << n) | (v & ((1ull << n) - 1));
		nbits += n;
		while (nbits >= 8) {
			nbits -= 8;
			out.push_back((uint8_t)(acc >> nbits));
		}
	}
	void PutSigned(int64_t v, int n) { Put((uint64_t)v, n); }
	void Unary(uint64_t q) /* q zeros, then a one */
	{
		while (q >= 32) {
			Put(0, 32);
			q -= 32;
		}
		Put(1, (int)q + 1);
	}
	void Align()
	{
		if (nbits)
			Put(0, 8 - nbits);
	}
};

uint8_t crc8(const uint8_t *d, size_t n)
{
	uint8_t c = 0;
	for (size_t i = 0; i < n; i++) {
		c ^= d[i];
		for (int b = 0; b < 8; b++)
			c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x07) : (uint8_t)(c << 1);
	}
	return c;
}

const uint16_t *crc16_table()
{
	static uint16_t t[256];
	static bool init = false;
	if (!init) {
		for (int i = 0; i < 256; i++) {
			uint16_t c = (uint16_t)(i << 8);
			for (int b = 0; b < 8; b++)
				c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x8005) : (uint16_t)(c << 1);
			t[i] = c;
		}
		init = true;
	}
	return t;
}

uint16_t crc16(const uint8_t *d, size_t n)
{
	const uint16_t *t = crc16_table();
	uint16_t c = 0;
	for (size_t i = 0; i < n; i++)
		c = (uint16_t)((c << 8) ^ t[(c >> 8) ^ d[i]]);
	return c;
}

inline uint32_t zigzag(int32_t r)
{
	return ((uint32_t)r << 1) ^ (uint32_t)(r >> 31);
}

/* fixed predictor residual of order `o` at i (i >= o) */
inline int64_t fixed_res(const int32_t *x, size_t i, int o)
{
	switch (o) {
	case 0:
		return x[i];
	case 1:
		return (int64_t)x[i] - x[i - 1];
	case 2:
		return (int64_t)x[i] - 2 * (int64_t)x[i - 1] + x[i - 2];
	case 3:
		return (int64_t)x[i] - 3 * (int64_t)x[i - 1] + 3 * (int64_t)x[i - 2] - x[i - 3];
	default:
		return (int64_t)x[i] - 4 * (int64_t)x[i - 1] + 6 * (int64_t)x[i - 2] - 4 * (int64_t)x[i - 3] + x[i - 4];
	}
}

struct SubframePlan {
	int order = 0;
	uint64_t absSum = 0; /* cost estimate */
};

SubframePlan plan_fixed(const int32_t *x, size_t n)
{
	SubframePlan best;
	best.absSum = std::numeric_limits<uint64_t>::max();
	const int maxOrder = (int)std::min<size_t>(4, n > 0 ? n - 1 : 0);
	for (int o = 0; o <= maxOrder; o++) {
		uint64_t s = 0;
		for (size_t i = (size_t)o; i < n; i++) {
			const int64_t r = fixed_res(x, i, o);
			s += (uint64_t)(r < 0 ? -r : r);
		}
		if (s < best.absSum) {
			best.absSum = s;
			best.order = o;
		}
	}
	return best;
}

int rice_param(uint64_t sum, uint64_t count)
{
	if (!count)
		return 0;
	int k = 0;
	while (k < 30 && (count << (k + 1)) < sum)
		k++;
	return k;
}

/* bits of a Rice-coded partition with parameter k (estimate from the sum of u) */
inline uint64_t rice_bits(uint64_t sum, uint64_t count, int k)
{
	return count * (uint64_t)(k + 1) + (sum >> k);
}

} // namespace

class FlacWriter : public AudioFileWriter {
public:
	FlacWriter(Format fmt, const FileInfo &info) : info(info), bps(FormatBits(fmt)) {}
	~FlacWriter() override
	{
		if (f)
			fclose(f);
	}

	bool Open(const std::string &path)
	{
		if (info.channels < 1 || info.channels > 8) {
			error = "FLAC: 1-8 channels only";
			return false;
		}
		f = os_fopen(path.c_str(), "wb");
		if (!f) {
			error = "cannot create " + path;
			return false;
		}
		for (uint32_t c = 0; c < info.channels; c++)
			pending[c].reserve(kBlock);

		std::vector<uint8_t> h = {'f', 'L', 'a', 'C'};
		/* STREAMINFO (rewritten at the end) */
		h.push_back(0x00);
		h.push_back(0);
		h.push_back(0);
		h.push_back(34);
		streamInfoPos = h.size();
		h.insert(h.end(), 34, 0);
		/* VORBIS_COMMENT, last block */
		std::vector<uint8_t> vc;
		const std::string vendor = "StudioPulse (DAW)";
		put_le(vc, vendor.size(), 4);
		vc.insert(vc.end(), vendor.begin(), vendor.end());
		std::vector<std::string> comments;
		if (!info.description.empty())
			comments.push_back("TITLE=" + info.description);
		if (!info.date.empty())
			comments.push_back("DATE=" + info.date);
		comments.push_back("ENCODER=StudioPulse (DAW)");
		comments.push_back("TIME_REFERENCE=" + std::to_string(info.timeReference));
		put_le(vc, comments.size(), 4);
		for (auto &c : comments) {
			put_le(vc, c.size(), 4);
			vc.insert(vc.end(), c.begin(), c.end());
		}
		h.push_back(0x80 | 4);
		h.push_back((uint8_t)(vc.size() >> 16));
		h.push_back((uint8_t)(vc.size() >> 8));
		h.push_back((uint8_t)vc.size());
		h.insert(h.end(), vc.begin(), vc.end());
		if (fwrite(h.data(), 1, h.size(), f) != h.size()) {
			error = "write failed";
			return false;
		}
		return WriteStreamInfo();
	}

	bool Write(const float *const *planes, size_t n) override
	{
		if (!f)
			return false;
		size_t i = 0;
		while (i < n) {
			const size_t take = std::min(n - i, kBlock - pendingN);
			for (uint32_t c = 0; c < info.channels; c++) {
				auto &p = pending[c];
				for (size_t k = 0; k < take; k++) {
					float v = planes[c] ? planes[c][i + k] : 0.0f;
					if (bps == 16 && planes[c]) { /* TPDF dither to 16 bit */
						v += (Rand() - Rand()) * (1.0f / 32768.0f);
					}
					p.push_back(to_int(v, bps));
				}
			}
			pendingN += take;
			i += take;
			if (pendingN == kBlock && !EncodeBlock())
				return false;
		}
		frames += n;
		return true;
	}

	bool Finish(const std::vector<FileMarker> &) override
	{
		if (!f)
			return false;
		bool ok = true;
		if (pendingN && !EncodeBlock())
			ok = false;
		ok = ok && WriteStreamInfo();
		if (fclose(f) != 0)
			ok = false;
		f = nullptr;
		if (!ok && error.empty())
			error = "finishing the file failed";
		return ok;
	}

private:
	static constexpr size_t kBlock = 4096;
	FileInfo info;
	int bps;
	FILE *f = nullptr;
	std::vector<int32_t> pending[8];
	size_t pendingN = 0;
	uint64_t frameNumber = 0;
	uint32_t minFrame = 0xFFFFFF, maxFrame = 0;
	size_t streamInfoPos = 0;
	BitWriter bw;
	std::vector<int32_t> tmp[4];
	std::vector<uint32_t> ures;
	uint32_t rng = 0x12345678u;

	float Rand() /* uniform [0, 1) */
	{
		rng = rng * 1664525u + 1013904223u;
		return (float)(rng >> 8) * (1.0f / 16777216.0f);
	}

	bool WriteStreamInfo()
	{
		uint8_t s[34] = {};
		const uint32_t minB = (uint32_t)kBlock, maxB = (uint32_t)kBlock;
		s[0] = (uint8_t)(minB >> 8);
		s[1] = (uint8_t)minB;
		s[2] = (uint8_t)(maxB >> 8);
		s[3] = (uint8_t)maxB;
		const uint32_t mnf = minFrame == 0xFFFFFF ? 0 : minFrame;
		s[4] = (uint8_t)(mnf >> 16);
		s[5] = (uint8_t)(mnf >> 8);
		s[6] = (uint8_t)mnf;
		s[7] = (uint8_t)(maxFrame >> 16);
		s[8] = (uint8_t)(maxFrame >> 8);
		s[9] = (uint8_t)maxFrame;
		/* 20 bits rate, 3 bits channels-1, 5 bits bps-1, 36 bits total samples */
		const uint64_t total = frames & 0xFFFFFFFFFull;
		uint64_t packed = ((uint64_t)(info.sampleRate & 0xFFFFF) << 44) |
				  ((uint64_t)((info.channels - 1) & 7) << 41) | ((uint64_t)((bps - 1) & 31) << 36) |
				  total;
		for (int i = 0; i < 8; i++)
			s[10 + i] = (uint8_t)(packed >> (56 - 8 * i));
		/* MD5 left 0 (unknown) */
		const int64_t pos = os_ftelli64(f);
		os_fseeki64(f, (int64_t)streamInfoPos, SEEK_SET);
		const bool ok = fwrite(s, 1, 34, f) == 34;
		os_fseeki64(f, pos, SEEK_SET);
		if (!ok)
			error = "write failed";
		return ok;
	}

	void PutUtf8(uint64_t v)
	{
		if (v < 0x80) {
			bw.Put(v, 8);
			return;
		}
		int bytes;
		if (v < 0x800)
			bytes = 2;
		else if (v < 0x10000)
			bytes = 3;
		else if (v < 0x200000)
			bytes = 4;
		else if (v < 0x4000000)
			bytes = 5;
		else if (v < 0x80000000ull)
			bytes = 6;
		else
			bytes = 7;
		const int shift = 6 * (bytes - 1);
		const uint8_t lead = bytes == 7 ? 0xFE : (uint8_t)(0xFF00 >> bytes);
		bw.Put(lead | (bytes == 7 ? 0 : (uint8_t)(v >> shift)), 8);
		for (int i = bytes - 2; i >= 0; i--)
			bw.Put(0x80 | ((v >> (6 * i)) & 0x3F), 8);
	}

	/* estimated bits of a subframe (fixed predictor + Rice) */
	static uint64_t EstimateBits(const SubframePlan &p, size_t n, int bits)
	{
		const uint64_t cnt = n - p.order;
		const uint64_t sum = p.absSum * 2;
		return 8 + (uint64_t)p.order * bits + 6 + rice_bits(sum, cnt, rice_param(sum, cnt));
	}

	void EncodeSubframe(const int32_t *x, size_t n, int bits)
	{
		bool constant = true;
		for (size_t i = 1; i < n && constant; i++)
			constant = x[i] == x[0];
		if (constant) {
			bw.Put(0x00, 8); /* CONSTANT */
			bw.PutSigned(x[0], bits);
			return;
		}

		const SubframePlan plan = plan_fixed(x, n);
		const int order = plan.order;
		ures.resize(n);
		for (size_t i = (size_t)order; i < n; i++)
			ures[i] = zigzag((int32_t)fixed_res(x, i, order));

		/* partition order: the largest that divides the block, at most 8, with room for the warm-up */
		int maxP = 0;
		while (maxP < 8 && (n % ((size_t)1 << (maxP + 1))) == 0 && (n >> (maxP + 1)) > (size_t)order)
			maxP++;
		std::vector<uint64_t> sums((size_t)1 << maxP, 0);
		const size_t plen = n >> maxP;
		for (size_t j = 0; j < sums.size(); j++) {
			const size_t s0 = j == 0 ? (size_t)order : j * plen;
			const size_t s1 = (j + 1) * plen;
			uint64_t s = 0;
			for (size_t i = s0; i < s1; i++)
				s += ures[i];
			sums[j] = s;
		}
		int bestP = 0;
		uint64_t bestBits = std::numeric_limits<uint64_t>::max();
		std::vector<int> bestK;
		for (int p = maxP; p >= 0; p--) {
			const size_t parts = (size_t)1 << p;
			const size_t len = n >> p;
			uint64_t total = 0;
			std::vector<int> ks(parts);
			for (size_t j = 0; j < parts; j++) {
				const uint64_t cnt = len - (j == 0 ? (size_t)order : 0);
				int k = rice_param(sums[j], cnt);
				uint64_t b = rice_bits(sums[j], cnt, k);
				for (int kk = std::max(0, k - 1); kk <= std::min(30, k + 1); kk++) {
					const uint64_t bb = rice_bits(sums[j], cnt, kk);
					if (bb < b) {
						b = bb;
						k = kk;
					}
				}
				ks[j] = k;
				total += 5 + b;
			}
			if (total < bestBits) {
				bestBits = total;
				bestP = p;
				bestK = ks;
			}
			if (p > 0) { /* merge pairs for the next coarser order */
				for (size_t j = 0; j < parts / 2; j++)
					sums[j] = sums[2 * j] + sums[2 * j + 1];
				sums.resize(parts / 2);
			}
		}

		const uint64_t fixedBits = 8 + (uint64_t)order * bits + 6 + bestBits;
		const uint64_t verbatimBits = 8 + (uint64_t)n * bits;
		if (fixedBits >= verbatimBits) {
			bw.Put(0x02, 8); /* VERBATIM */
			for (size_t i = 0; i < n; i++)
				bw.PutSigned(x[i], bits);
			return;
		}

		bw.Put((uint64_t)(0x08 | order) << 1, 8); /* 0 | 001xxx (FIXED, order xxx) | 0 */
		for (int i = 0; i < order; i++)
			bw.PutSigned(x[i], bits);
		bw.Put(1, 2); /* RICE2: 5-bit parameters */
		bw.Put((uint64_t)bestP, 4);
		const size_t parts = (size_t)1 << bestP;
		const size_t len = n >> bestP;
		for (size_t j = 0; j < parts; j++) {
			const int k = bestK[j];
			bw.Put((uint64_t)k, 5);
			const size_t s0 = j == 0 ? (size_t)order : j * len;
			const size_t s1 = (j + 1) * len;
			const uint32_t mask = k ? (uint32_t)((1ull << k) - 1) : 0;
			for (size_t i = s0; i < s1; i++) {
				const uint32_t u = ures[i];
				bw.Unary(u >> k);
				if (k)
					bw.Put(u & mask, k);
			}
		}
	}

	bool EncodeBlock()
	{
		const size_t n = pendingN;
		const uint32_t ch = info.channels;
		bw.Clear();

		/* stereo: independent, left/side, right/side or mid/side - the cheapest estimate */
		int assign = (int)ch - 1;
		if (ch == 2) {
			const int32_t *L = pending[0].data(), *R = pending[1].data();
			for (auto &t : tmp)
				t.resize(n);
			for (size_t i = 0; i < n; i++) {
				tmp[0][i] = (int32_t)(((int64_t)L[i] + R[i]) >> 1); /* mid */
				tmp[1][i] = L[i] - R[i];                            /* side (bps + 1 bits) */
			}
			const uint64_t cl = EstimateBits(plan_fixed(L, n), n, bps);
			const uint64_t cr = EstimateBits(plan_fixed(R, n), n, bps);
			const uint64_t cm = EstimateBits(plan_fixed(tmp[0].data(), n), n, bps);
			const uint64_t cs = EstimateBits(plan_fixed(tmp[1].data(), n), n, bps + 1);
			uint64_t best = cl + cr;
			if (cl + cs < best) {
				best = cl + cs;
				assign = 8;
			}
			if (cr + cs < best) {
				best = cr + cs;
				assign = 9;
			}
			if (cm + cs < best)
				assign = 10;
		}

		/* frame header */
		bw.Put(0xFFF8, 16); /* sync, reserved 0, fixed block size */
		int bsCode;
		if (n == 4096)
			bsCode = 12;
		else if (n <= 256)
			bsCode = 6;
		else
			bsCode = 7;
		int srCode = 0;
		switch (info.sampleRate) {
		case 88200:
			srCode = 1;
			break;
		case 176400:
			srCode = 2;
			break;
		case 192000:
			srCode = 3;
			break;
		case 32000:
			srCode = 8;
			break;
		case 44100:
			srCode = 9;
			break;
		case 48000:
			srCode = 10;
			break;
		case 96000:
			srCode = 11;
			break;
		default:
			srCode = 0; /* from STREAMINFO */
		}
		bw.Put((uint64_t)bsCode, 4);
		bw.Put((uint64_t)srCode, 4);
		bw.Put((uint64_t)assign, 4);
		bw.Put(bps == 16 ? 4 : 6, 3);
		bw.Put(0, 1);
		PutUtf8(frameNumber);
		if (bsCode == 6)
			bw.Put(n - 1, 8);
		else if (bsCode == 7)
			bw.Put(n - 1, 16);
		bw.Put(crc8(bw.out.data(), bw.out.size()), 8);

		switch (assign) {
		case 8:
			EncodeSubframe(pending[0].data(), n, bps);
			EncodeSubframe(tmp[1].data(), n, bps + 1);
			break;
		case 9:
			EncodeSubframe(tmp[1].data(), n, bps + 1);
			EncodeSubframe(pending[1].data(), n, bps);
			break;
		case 10:
			EncodeSubframe(tmp[0].data(), n, bps);
			EncodeSubframe(tmp[1].data(), n, bps + 1);
			break;
		default:
			for (uint32_t c = 0; c < ch; c++)
				EncodeSubframe(pending[c].data(), n, bps);
		}
		bw.Align();
		const uint16_t crc = crc16(bw.out.data(), bw.out.size());
		bw.out.push_back((uint8_t)(crc >> 8));
		bw.out.push_back((uint8_t)crc);

		if (fwrite(bw.out.data(), 1, bw.out.size(), f) != bw.out.size()) {
			error = "write failed (disk full?)";
			return false;
		}
		const uint32_t sz = (uint32_t)std::min<size_t>(bw.out.size(), 0xFFFFFF);
		minFrame = std::min(minFrame, sz);
		maxFrame = std::max(maxFrame, sz);
		frameNumber++;
		for (uint32_t c = 0; c < ch; c++)
			pending[c].clear();
		pendingN = 0;
		return true;
	}
};

std::unique_ptr<AudioFileWriter> AudioFileWriter::Create(Format fmt, const std::string &path, const FileInfo &info)
{
	if (FormatIsFlac(fmt)) {
		auto w = std::make_unique<FlacWriter>(fmt, info);
		w->Open(path); /* on failure Error() is set */
		return w;
	}
	auto w = std::make_unique<WavWriter>(fmt, info);
	w->Open(path);
	return w;
}

} // namespace MTRec
