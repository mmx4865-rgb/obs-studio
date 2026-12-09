/******************************************************************************
    VoxDSP loopback source: reads a VoxDSP loopback ring from shared memory.
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include <obs-module.h>
#include <util/platform.h>
#include <util/threading.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* Same as OBS_DECLARE_MODULE(), but reports libobs 25.0 instead of the libobs it is built with, so
 * the same DLL loads in every OBS Studio from 25.0 to 33 and later, and in PRISM Live Studio:
 * - OBS 32+ refuse modules built with a NEWER libobs (OBS 25-31 do not check the version).
 * - OBS before 30 refuse an obs_source_info larger than theirs: it is registered with the 25.0
 *   size (see obs_module_load; later versions only appended fields, which this source leaves 0).
 * - API newer than 25.0 (os_sleepto_ns_fast, obs_property_text_set_info_word_wrap, OBS_TEXT_INFO)
 *   is looked up in the running libobs and skipped / replaced when it is not there. */
static obs_module_t *obs_module_pointer;
MODULE_EXPORT void obs_module_set_pointer(obs_module_t *module);
void obs_module_set_pointer(obs_module_t *module)
{
	obs_module_pointer = module;
}
obs_module_t *obs_current_module(void)
{
	return obs_module_pointer;
}
MODULE_EXPORT uint32_t obs_module_ver(void);
uint32_t obs_module_ver(void)
{
	return MAKE_SEMANTIC_VERSION(25, 0, 0);
}
OBS_MODULE_USE_DEFAULT_LOCALE("obs-voxdsp", "en-US")

/* libobs functions newer than 25.0, resolved in the running libobs (NULL when it is older) */
typedef bool (*sleepto_fn)(uint64_t time_target);
typedef void (*word_wrap_fn)(obs_property_t *p, bool word_wrap);
static sleepto_fn host_sleepto_fast;
static word_wrap_fn host_text_word_wrap;

static void *host_symbol(const char *name)
{
#ifdef _WIN32
	/* the libobs this module is loaded into (also when a host renamed obs.dll) */
	HMODULE obs = NULL;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				(LPCWSTR)(void *)obs_get_version, &obs))
		return NULL;
	return (void *)GetProcAddress(obs, name);
#else
	return dlsym(RTLD_DEFAULT, name);
#endif
}

static void vx_sleepto(uint64_t time_target)
{
	if (host_sleepto_fast)
		host_sleepto_fast(time_target);
	else
		os_sleepto_ns(time_target);
}

/* Must match VoxDSP src/shm.rs / src/ring.rs (#[repr(C)]). */
#define RING_FRAMES 16384
#define NUM_SEND 8
#define NUM_LOOPBACK 2
#define MAGIC 0x53445856u
#define SEND_BASE 100

/* Written by another process. Aligned 32/64-bit loads are atomic on x86-64 and loads are not
 * reordered with other loads there, so volatile reads are enough on the reader side. */
struct vx_ring {
	volatile uint64_t write_pos;
	volatile uint32_t rate;
	uint32_t pad;
	volatile uint64_t alive_ms;
	volatile float data[RING_FRAMES * 2];
};

struct vx_layout {
	volatile uint32_t magic;
	uint32_t version;
	volatile uint32_t engine_rate;
	uint32_t pad;
	volatile uint64_t alive_ms;
	struct vx_ring sends[NUM_SEND];
	struct vx_ring loopbacks[NUM_LOOPBACK];
};

struct vx_source {
	obs_source_t *source;
	pthread_t thread;
	volatile bool stop;
	volatile long loopback; /* 0..1 = VoxDSP loopback, SEND_BASE + 0..7 = "VoxDSP Send" slot */
	struct vx_layout *map;
#ifdef _WIN32
	HANDLE handle;
#endif
};

static uint64_t now_ms(void)
{
#ifdef _WIN32
	FILETIME ft;
	GetSystemTimeAsFileTime(&ft);
	uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime; /* 100 ns since 1601 */
	return t / 10000 - 11644473600000ULL;
#else
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}

static bool map_open(struct vx_source *s)
{
	if (s->map)
		return true;
#ifdef _WIN32
	s->handle = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\VoxDSP_v1");
	if (!s->handle)
		return false;
	s->map = MapViewOfFile(s->handle, FILE_MAP_READ, 0, 0, sizeof(struct vx_layout));
	if (!s->map) {
		CloseHandle(s->handle);
		s->handle = NULL;
		return false;
	}
#else
	int fd = shm_open("/voxdsp_v1", O_RDONLY, 0);
	if (fd < 0)
		return false;
	struct stat st;
	if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(struct vx_layout)) {
		close(fd); /* VoxDSP has not sized it yet */
		return false;
	}
	void *p = mmap(NULL, sizeof(struct vx_layout), PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED)
		return false;
	s->map = p;
#endif
	if (s->map->magic != MAGIC) {
		/* not initialised yet; keep it mapped and check again later */
	}
	return true;
}

static void map_close(struct vx_source *s)
{
	if (!s->map)
		return;
#ifdef _WIN32
	UnmapViewOfFile(s->map);
	CloseHandle(s->handle);
	s->handle = NULL;
#else
	munmap(s->map, sizeof(struct vx_layout));
#endif
	s->map = NULL;
}

/* Adaptive reader (same algorithm as VoxDSP's AdaptiveReader): output paced by the system
 * clock, following the writer's clock by nudging the conversion ratio (+-0.5 %) so the fill
 * level stays near a small target. Keeps OBS's audio continuous although VoxDSP runs on the
 * audio device's clock. */
struct reader {
	uint64_t pos;
	double frac, integ, burst, fill;
	uint64_t last_wp;
	bool synced;
};

static inline void ring_frame(const struct vx_ring *r, uint64_t pos, float *l, float *rr)
{
	const size_t at = (size_t)(pos & (RING_FRAMES - 1)) * 2;
	*l = r->data[at];
	*rr = r->data[at + 1];
}

static inline float cubic(float y0, float y1, float y2, float y3, float t)
{
	const float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
	const float b = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
	const float c = -0.5f * y0 + 0.5f * y2;
	return ((a * t + b) * t + c) * t + y1;
}

/* Produce n frames at the writer's nominal rate. Returns false if there is no live writer. */
static bool reader_read(struct reader *rd, const struct vx_ring *r, float *outl, float *outr, size_t n)
{
	const uint32_t rate = r->rate;
	const uint64_t wp = r->write_pos;
	const uint64_t alive = r->alive_ms;
	const uint64_t now = now_ms();
	if (!rate || !wp || (now > alive && now - alive > 500)) {
		rd->synced = false;
		rd->last_wp = 0;
		return false;
	}
	if (rd->synced && wp < rd->last_wp) /* VoxDSP restarted: its ring starts over */
		rd->synced = false;
	double delta = rd->last_wp ? (double)(wp - rd->last_wp) : (double)(wp < 1024 ? wp : 1024);
	if (delta > 4096.0)
		delta = 4096.0;
	rd->last_wp = wp;
	rd->burst = delta > rd->burst ? delta : rd->burst * 0.9995 + delta * 0.0005;
	double target = rd->burst + (double)n + (double)(rate / 200); /* + 5 ms safety */
	if (target > RING_FRAMES / 2)
		target = RING_FRAMES / 2;

	if (!rd->synced) {
		if ((double)wp < target + 1.0) {
			memset(outl, 0, n * sizeof(float));
			memset(outr, 0, n * sizeof(float));
			return true;
		}
		rd->pos = wp - (uint64_t)target;
		rd->frac = rd->integ = 0.0;
		rd->synced = true;
	}
	double avail = (double)wp - ((double)rd->pos + rd->frac);
	if (avail > RING_FRAMES * 0.75 || avail > target * 2.0 + 256.0) {
		rd->pos = wp - (uint64_t)target;
		rd->frac = rd->integ = 0.0;
		avail = target;
	}
	rd->fill = avail;
	if (avail < (double)n + 2.0) {
		memset(outl, 0, n * sizeof(float));
		memset(outr, 0, n * sizeof(float));
		if (rd->burst < (double)n * 2.0) /* a stall: keep more in reserve from now on */
			rd->burst = (double)n * 2.0;
		return true;
	}
	const double err = (avail - target) / target;
	rd->integ += err * 0.0005;
	if (rd->integ > 0.004)
		rd->integ = 0.004;
	if (rd->integ < -0.004)
		rd->integ = -0.004;
	double corr = err * 0.002 + rd->integ;
	if (corr > 0.005)
		corr = 0.005;
	if (corr < -0.005)
		corr = -0.005;
	const double step = 1.0 + corr;
	for (size_t i = 0; i < n; i++) {
		float am, a0, a1, a2, bm, b0, b1, b2;
		ring_frame(r, rd->pos - 1, &am, &bm);
		ring_frame(r, rd->pos, &a0, &b0);
		ring_frame(r, rd->pos + 1, &a1, &b1);
		ring_frame(r, rd->pos + 2, &a2, &b2);
		const float t = (float)rd->frac;
		outl[i] = cubic(am, a0, a1, a2, t);
		outr[i] = cubic(bm, b0, b1, b2, t);
		rd->frac += step;
		const double adv = (double)(uint64_t)rd->frac;
		rd->pos += (uint64_t)adv;
		rd->frac -= adv;
	}
	return true;
}

static void *vx_thread(void *data)
{
	struct vx_source *s = data;
	enum { MAX_N = 4096 };
	float *planes[2];
	planes[0] = bmalloc(MAX_N * sizeof(float));
	planes[1] = bmalloc(MAX_N * sizeof(float));
	struct reader rd = {0};
	long cur_lb = -1;
	uint64_t start_ns = 0, produced = 0;
	uint32_t cur_rate = 0;
	uint64_t last_live_ns = os_gettime_ns();
	os_set_thread_name("voxdsp-loopback");

	while (!s->stop) {
		if (!map_open(s) || s->map->magic != MAGIC) {
			os_sleep_ms(500);
			start_ns = 0;
			continue;
		}
		const long lb = s->loopback;
		/* a "VoxDSP Send" plug-in in a DAW writes its slot directly (no VoxDSP needed) */
		const struct vx_ring *r = lb >= SEND_BASE && lb < SEND_BASE + NUM_SEND
						  ? &s->map->sends[lb - SEND_BASE]
						  : &s->map->loopbacks[lb < 0 || lb >= NUM_LOOPBACK ? 0 : lb];
		const uint32_t rate = r->rate;
		if (lb != cur_lb || rate != cur_rate || !rate) {
			cur_lb = lb;
			cur_rate = rate;
			memset(&rd, 0, sizeof(rd));
			start_ns = 0;
			if (!rate) {
				os_sleep_ms(100);
				continue;
			}
		}
		/* fixed 5 ms schedule on the system clock */
		const uint64_t now = os_gettime_ns();
		if (!start_ns || now > start_ns + util_mul_div64(produced, 1000000000ULL, rate) + 200000000ULL) {
			start_ns = now;
			produced = 0;
		}
		const uint64_t due = util_mul_div64(now - start_ns, rate, 1000000000ULL);
		size_t n = due > produced ? (size_t)(due - produced) : 0;
		if (n > MAX_N)
			n = MAX_N;
		if (n) {
			const uint64_t ts = start_ns + util_mul_div64(produced, 1000000000ULL, rate);
			const bool live = reader_read(&rd, r, planes[0], planes[1], n);
			produced += n;
#ifndef _WIN32
			/* VoxDSP restarted: it unlinks and creates the shared memory again, and the old
			 * mapping never comes alive. Quiet for a few seconds: map it again. (Windows keeps
			 * the named mapping while it is open here, so the new VoxDSP writes into it.) */
			if (live) {
				last_live_ns = now;
			} else if (now - last_live_ns > 3000000000ULL) {
				map_close(s);
				last_live_ns = now;
				start_ns = 0;
				continue;
			}
#endif
			if (live) {
				struct obs_source_audio a = {0};
				a.data[0] = (const uint8_t *)planes[0];
				a.data[1] = (const uint8_t *)planes[1];
				a.frames = (uint32_t)n;
				a.speakers = SPEAKERS_STEREO;
				a.format = AUDIO_FORMAT_FLOAT_PLANAR;
				a.samples_per_sec = rate;
				a.timestamp = ts;
				obs_source_output_audio(s->source, &a);
			}
		}
		/* _fast (OBS 28+): on Windows os_sleepto_ns spins (YieldProcessor) for the last millisecond of
		 * every wait - 20-40 % of a core at this 5 ms pace. Waking a little late is harmless:
		 * the timestamps come from the sample count and the next pass catches up. */
		vx_sleepto(start_ns + util_mul_div64(produced + rate / 200, 1000000000ULL, rate));
	}
	bfree(planes[0]);
	bfree(planes[1]);
	return NULL;
}

static const char *vx_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("VoxDSPLoopback");
}

static void vx_update(void *data, obs_data_t *settings)
{
	struct vx_source *s = data;
	s->loopback = (long)obs_data_get_int(settings, "loopback");
}

static void *vx_create(obs_data_t *settings, obs_source_t *source)
{
	struct vx_source *s = bzalloc(sizeof(*s));
	s->source = source;
	vx_update(s, settings);
	if (pthread_create(&s->thread, NULL, vx_thread, s) != 0) {
		bfree(s);
		return NULL;
	}
	return s;
}

static void vx_destroy(void *data)
{
	struct vx_source *s = data;
	s->stop = true;
	pthread_join(s->thread, NULL);
	map_close(s);
	bfree(s);
}

static void vx_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "loopback", SEND_BASE);
}

static obs_properties_t *vx_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();
	obs_property_t *p = obs_properties_add_list(props, "loopback", obs_module_text("Loopback"), OBS_COMBO_TYPE_LIST,
						    OBS_COMBO_FORMAT_INT);
	for (int i = 0; i < NUM_SEND; i++) {
		char label[64];
		snprintf(label, sizeof(label), obs_module_text("DawSend"), i + 1, i + 1);
		obs_property_list_add_int(p, label, SEND_BASE + i);
	}
	obs_property_list_add_int(p, obs_module_text("Loopback1"), 0);
	obs_property_list_add_int(p, obs_module_text("Loopback2"), 1);
	/* OBS_TEXT_INFO and its word wrap came with OBS 28: older hosts get no info text */
	if (host_text_word_wrap) {
		obs_property_t *info = obs_properties_add_text(props, "info", obs_module_text("Info"), OBS_TEXT_INFO);
		host_text_word_wrap(info, true);
	}
	return props;
}

bool obs_module_load(void)
{
	struct obs_source_info info = {0};
	info.id = "voxdsp_loopback";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_AUDIO;
	info.icon_type = OBS_ICON_TYPE_AUDIO_INPUT;
	info.get_name = vx_name;
	info.create = vx_create;
	info.destroy = vx_destroy;
	info.update = vx_update;
	info.get_defaults = vx_defaults;
	info.get_properties = vx_properties;
	host_sleepto_fast = (sleepto_fn)host_symbol("os_sleepto_ns_fast");
	host_text_word_wrap = (word_wrap_fn)host_symbol("obs_property_text_set_info_word_wrap");
	/* size of obs_source_info in libobs 25.0 (it ends with unversioned_id): accepted by every
	 * libobs from 25.0 on, newer ones zero the fields after it */
	obs_register_source_s(&info, offsetof(struct obs_source_info, missing_files));
	return true;
}
