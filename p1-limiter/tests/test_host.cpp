/*
 * Minimal VST2 host that loads the built P1 LIMITER binary the same way OBS
 * does (VSTPluginMain -> effOpen -> effSetSampleRate -> effSetBlockSize ->
 * effMainsChanged -> processReplacing with separate in/out buffers), then
 * exercises parameters, audio, and (on Windows) the editor window.
 *
 * usage: test_host <plugin.dll|.so> [screenshot.bmp]
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-private-field" /* VeSTige VstEvents */
#endif
#include "../src/aeffectx.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

typedef AEffect *(*MainFn)(audioMasterCallback);

static int g_fails = 0;
static int g_automate = 0, g_begin = 0, g_end = 0;
#define CHECK(cond, ...)                          \
	do {                                      \
		if (!(cond)) {                    \
			std::printf("FAIL: ");    \
			std::printf(__VA_ARGS__); \
			std::printf("\n");        \
			g_fails++;                \
		}                                 \
	} while (0)

static intptr_t host_cb(AEffect *, int32_t op, int32_t, intptr_t, void *, float)
{
	if (op == audioMasterVersion)
		return 2400;
	if (op == audioMasterAutomate)
		g_automate++;
	if (op == audioMasterBeginEdit)
		g_begin++;
	if (op == audioMasterEndEdit)
		g_end++;
	return 0;
}

static float frand()
{
	return (float)std::rand() / (float)RAND_MAX * 2.0f - 1.0f;
}

struct Lib {
#if defined(_WIN32)
	HMODULE h = nullptr;
	bool load(const char *p) { return (h = LoadLibraryA(p)) != nullptr; }
	void *sym(const char *s) { return (void *)GetProcAddress(h, s); }
	void unload()
	{
		if (h)
			FreeLibrary(h);
		h = nullptr;
	}
#else
	void *h = nullptr;
	bool load(const char *p) { return (h = dlopen(p, RTLD_NOW | RTLD_LOCAL)) != nullptr; }
	void *sym(const char *s) { return dlsym(h, s); }
	/* no dlclose: hosts keep modules loaded, and LeakSanitizer reports
	 * allocations made by an unloaded library's static init (Cairo,
	 * Xlib, ...) as leaks */
	void unload() { h = nullptr; }
#endif
};

static float process_obs_style(AEffect *e, std::vector<float> &l, std::vector<float> &r)
{
	/* OBS: BLOCK_SIZE 512, separate output buffers, last block shorter */
	const int BS = 512;
	std::vector<float> o0(BS), o1(BS);
	float mx = 0;
	size_t pos = 0;
	while (pos < l.size()) {
		int n = (int)std::min<size_t>(BS, l.size() - pos);
		if (std::rand() % 3 == 0)
			n = 1 + std::rand() % n;
		float *in[2] = {&l[pos], &r[pos]};
		float *out[2] = {o0.data(), o1.data()};
		e->processReplacing(e, in, out, n);
		for (int i = 0; i < n; i++) {
			l[pos + i] = o0[i];
			r[pos + i] = o1[i];
			if (!std::isfinite(o0[i]) || !std::isfinite(o1[i]))
				return 1e9f;
			mx = std::fmax(mx, std::fmax(std::fabs(o0[i]), std::fabs(o1[i])));
		}
		pos += (size_t)n;
	}
	return mx;
}

#if defined(_WIN32)
static void pump(int ms)
{
	DWORD end = GetTickCount() + (DWORD)ms;
	while (GetTickCount() < end) {
		MSG m;
		while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
			TranslateMessage(&m);
			DispatchMessageW(&m);
		}
		Sleep(5);
	}
}

static bool save_bmp(HWND hwnd, int w, int h, const char *path)
{
	HDC wdc = GetDC(hwnd);
	HDC mem = CreateCompatibleDC(wdc);
	BITMAPINFO bi = {};
	bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
	bi.bmiHeader.biWidth = w;
	bi.bmiHeader.biHeight = -h;
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	void *bits = nullptr;
	HBITMAP bmp = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
	HGDIOBJ old = SelectObject(mem, bmp);
	SendMessageW(hwnd, WM_PRINTCLIENT, (WPARAM)mem, PRF_CLIENT);
	GdiFlush();

	bool ok = false;
	FILE *f = std::fopen(path, "wb");
	if (f) {
		BITMAPFILEHEADER fh = {};
		BITMAPINFOHEADER ih = bi.bmiHeader;
		ih.biHeight = h; /* bottom-up for maximum compatibility */
		const DWORD row = (DWORD)w * 4;
		fh.bfType = 0x4D42;
		fh.bfOffBits = sizeof(fh) + sizeof(ih);
		fh.bfSize = fh.bfOffBits + row * (DWORD)h;
		std::fwrite(&fh, sizeof(fh), 1, f);
		std::fwrite(&ih, sizeof(ih), 1, f);
		for (int y = h - 1; y >= 0; y--)
			std::fwrite((char *)bits + (size_t)y * row, row, 1, f);
		std::fclose(f);
		ok = true;
	}
	SelectObject(mem, old);
	DeleteObject(bmp);
	DeleteDC(mem);
	ReleaseDC(hwnd, wdc);
	return ok;
}

struct VstRect {
	short top, left, bottom, right;
};

static void test_editor(AEffect *e, const char *shot)
{
	CHECK(e->flags & effFlagsHasEditor, "no editor flag on Windows");

	WNDCLASSW wc = {};
	wc.lpfnWndProc = DefWindowProcW;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"TestHostFrame";
	RegisterClassW(&wc);

	for (int round = 0; round < 3; round++) {
		HWND frame = CreateWindowW(L"TestHostFrame", L"host", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 700,
					   400, nullptr, nullptr, wc.hInstance, nullptr);
		CHECK(frame != nullptr, "could not create host frame");

		/* OBS order: open first, then get rect */
		CHECK(e->dispatcher(e, effEditOpen, 0, 0, frame, 0) == 1, "effEditOpen failed");
		VstRect *rc = nullptr;
		CHECK(e->dispatcher(e, effEditGetRect, 0, 0, &rc, 0) == 1 && rc, "effEditGetRect failed");
		int w = rc ? rc->right - rc->left : 0, h = rc ? rc->bottom - rc->top : 0;
		CHECK(w > 100 && h > 100, "bad editor size %dx%d", w, h);

		HWND child = GetWindow(frame, GW_CHILD);
		CHECK(child != nullptr, "editor did not create a child window");

		/* feed some audio so the meters move */
		std::vector<float> l(48000), r(48000);
		for (size_t i = 0; i < l.size(); i++)
			l[i] = r[i] = 0.9f * std::sin((float)i * 0.03f) * (frand() * 0.3f + 0.7f);
		process_obs_style(e, l, r);
		pump(150);

		if (round == 0 && child) {
			/* drag the threshold slider down by 30 px */
			float before = e->getParameter(e, 0);
			int a0 = g_automate, b0 = g_begin, e0 = g_end;
			SendMessageW(child, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(188 * w / 1000, 265 * h / 639));
			SendMessageW(child, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(188 * w / 1000, 295 * h / 639));
			SendMessageW(child, WM_LBUTTONUP, 0, MAKELPARAM(188 * w / 1000, 295 * h / 639));
			float after = e->getParameter(e, 0);
			CHECK(after < before, "drag did not lower threshold (%f -> %f)", before, after);
			CHECK(g_automate > a0 && g_begin == b0 + 1 && g_end == e0 + 1,
			      "automation callbacks not sent (%d %d %d)", g_automate - a0, g_begin - b0, g_end - e0);
			std::printf("editor: drag threshold %.3f -> %.3f, size %dx%d\n", before, after, w, h);

			/* toggle auto release twice */
			float ar = e->getParameter(e, 3);
			SendMessageW(child, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(866 * w / 1000, 595 * h / 639));
			SendMessageW(child, WM_LBUTTONUP, 0, MAKELPARAM(866 * w / 1000, 595 * h / 639));
			CHECK(e->getParameter(e, 3) != ar, "auto release toggle failed");
			SendMessageW(child, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(866 * w / 1000, 595 * h / 639));
			SendMessageW(child, WM_LBUTTONUP, 0, MAKELPARAM(866 * w / 1000, 595 * h / 639));
			CHECK(e->getParameter(e, 3) == ar, "auto release toggle back failed");

			/* double click resets to default */
			SendMessageW(child, WM_LBUTTONDBLCLK, MK_LBUTTON, MAKELPARAM(188 * w / 1000, 265 * h / 639));
			CHECK(std::fabs(e->getParameter(e, 0) - before) < 1e-6f, "double click did not reset");

			for (int k = 0; k < 3; k++) /* a burst of audio for the meters */
				process_obs_style(e, l, r);
			pump(100);
			if (shot)
				CHECK(save_bmp(child, w, h, shot), "screenshot failed");
		}

		CHECK(e->dispatcher(e, effEditClose, 0, 0, nullptr, 0) == 1, "effEditClose failed");
		CHECK(GetWindow(frame, GW_CHILD) == nullptr, "editor window not destroyed");

		if (round == 2) {
			/* host destroys the frame while the editor is still open */
			e->dispatcher(e, effEditOpen, 0, 0, frame, 0);
			DestroyWindow(frame);
			pump(20);
			e->dispatcher(e, effEditClose, 0, 0, nullptr, 0);
		} else {
			DestroyWindow(frame);
		}
	}
}
#endif

static int run_instance(Lib &lib, const char *shot)
{
	MainFn main_fn = (MainFn)lib.sym("VSTPluginMain");
	CHECK(main_fn != nullptr, "VSTPluginMain not exported");
	if (!main_fn)
		return 1;
#if defined(_WIN32)
	CHECK(lib.sym("main") != nullptr, "'main' alias not exported");
#endif

	AEffect *e = main_fn(host_cb);
	CHECK(e != nullptr, "VSTPluginMain returned null");
	if (!e)
		return 1;

	CHECK(e->magic == kEffectMagic, "bad magic");
	CHECK(e->numParams == 4, "numParams=%d", e->numParams);
	CHECK(e->numInputs == 2 && e->numOutputs == 2, "io %d/%d", e->numInputs, e->numOutputs);
	CHECK(e->flags & effFlagsCanReplacing, "no replacing");
	CHECK(!(e->flags & effFlagsIsSynth), "synth flag set");
	CHECK(e->uniqueID == CCONST('P', '1', 'L', 'm'), "unique id");

	char name[64] = {0}, vendor[64] = {0};
	e->dispatcher(e, effGetEffectName, 0, 0, name, 0);
	e->dispatcher(e, effGetVendorString, 0, 0, vendor, 0);
	CHECK(!std::strcmp(name, "P1 LIMITER"), "name '%s'", name);
	std::printf("loaded '%s' by '%s'\n", name, vendor);

	/* OBS init sequence */
	e->dispatcher(e, effIdentify, 0, 0, nullptr, 0);
	e->dispatcher(e, effOpen, 0, 0, nullptr, 0);
	e->dispatcher(e, effSetSampleRate, 0, 0, nullptr, 48000.0f);
	e->dispatcher(e, effSetBlockSize, 0, 512, nullptr, 0);
	e->dispatcher(e, effMainsChanged, 0, 1, nullptr, 0);

	/* parameter strings fit the VST2 8 char limit */
	for (int i = 0; i < e->numParams; i++) {
		char buf[3][64];
		std::memset(buf, 'X', sizeof(buf));
		e->dispatcher(e, effGetParamName, i, 0, buf[0], 0);
		e->dispatcher(e, effGetParamLabel, i, 0, buf[1], 0);
		e->dispatcher(e, effGetParamDisplay, i, 0, buf[2], 0);
		for (int k = 0; k < 3; k++)
			CHECK(std::memchr(buf[k], 0, 8) != nullptr, "param %d string %d not terminated within 8", i, k);
		std::printf("  param %d: %-8s = %s %s\n", i, buf[0], buf[2], buf[1]);
	}

	/* zero latency: hosts must not have to compensate anything */
	CHECK(e->initialDelay == 0, "initialDelay %d (expected 0)", e->initialDelay);

	/* get/set round trip (this is how OBS saves settings) */
	std::vector<float> saved;
	for (int i = 0; i < e->numParams; i++)
		saved.push_back(e->getParameter(e, i));
	e->setParameter(e, 0, 0.5f);
	CHECK(std::fabs(e->getParameter(e, 0) - 0.5f) < 1e-6f, "set/get");
	e->setParameter(e, 0, 7.0f);
	CHECK(e->getParameter(e, 0) == 1.0f, "no clamp");
	e->setParameter(e, 99, 0.5f); /* out of range must not crash */
	CHECK(e->getParameter(e, 99) == 0.0f, "bad index");
	for (int i = 0; i < e->numParams; i++)
		e->setParameter(e, i, saved[(size_t)i]);

	/* audio: brickwall at -1 dB with loud random input */
	const size_t N = 48000 * 4;
	std::vector<float> l(N), r(N);
	for (size_t i = 0; i < N; i++) {
		l[i] = frand() * ((i / 4800) % 2 ? 1.5f : 0.1f);
		r[i] = frand() * 0.8f;
	}
	float mx = process_obs_style(e, l, r);
	std::printf("audio: output peak %.4f dB (ceiling -1.0)\n", 20 * std::log10(mx));
	CHECK(mx <= std::pow(10.0f, -1.0f / 20.0f) * 1.000001f, "overshoot %f", mx);

	/* change every parameter while processing. A falling ceiling is
	 * approached over 20 ms, so allow the previous ceiling for the block
	 * right after a change, and the new one afterwards. */
	{
		float prev_ceil_db = -1.0f;
		for (int k = 0; k < 30; k++) {
			for (int i = 0; i < e->numParams; i++)
				e->setParameter(e, i, (float)std::rand() / (float)RAND_MAX);
			const float ceil_db = -12.0f + 12.0f * e->getParameter(e, 1);
			std::vector<float> a(4800), b(4800);
			for (size_t i = 0; i < a.size(); i++) {
				a[i] = frand() * 3;
				b[i] = frand() * 3;
			}
			float m1 = process_obs_style(e, a, b);
			const float allowed1 = std::pow(10.0f, std::max(ceil_db, prev_ceil_db) / 20.0f);
			CHECK(m1 <= allowed1 * 1.00001f, "overshoot during change k=%d (%f > %f)", k, m1, allowed1);
			for (size_t i = 0; i < a.size(); i++) {
				a[i] = frand() * 3;
				b[i] = frand() * 3;
			}
			float m2 = process_obs_style(e, a, b);
			/* from 100 ms on, the ceiling (one-pole, 20 ms) is at most
			 * e^-5 of the step above its new value */
			const float c_new = std::pow(10.0f, ceil_db / 20.0f), c_prev = std::pow(10.0f, prev_ceil_db / 20.0f);
			const float allowed2 = (c_new + std::exp(-5.0f) * std::max(0.0f, c_prev - c_new)) * 1.00001f;
			CHECK(m2 <= allowed2, "overshoot after change k=%d (%f > %f)", k, m2, allowed2);
			prev_ceil_db = ceil_db;
		}
	}
	for (int i = 0; i < e->numParams; i++)
		e->setParameter(e, i, saved[(size_t)i]);

	/* accumulating process() adds to the output */
	{
		std::vector<float> a(256, 0.0f), b(256, 0.0f), oa(256, 1.0f), ob(256, 1.0f);
		float *in[2] = {a.data(), b.data()};
		float *out[2] = {oa.data(), ob.data()};
		e->process(e, in, out, 256);
		CHECK(oa[200] == 1.0f && ob[200] == 1.0f, "accumulate broken");
	}

	/* sample rate change */
	e->dispatcher(e, effMainsChanged, 0, 0, nullptr, 0);
	e->dispatcher(e, effSetSampleRate, 0, 0, nullptr, 96000.0f);
	e->dispatcher(e, effMainsChanged, 0, 1, nullptr, 0);
	CHECK(e->initialDelay == 0, "initialDelay %d @96k", e->initialDelay);
	e->dispatcher(e, effSetSampleRate, 0, 0, nullptr, 48000.0f);

#if defined(_WIN32)
	test_editor(e, shot);
#else
	(void)shot;
	/* Linux (X11 + Cairo) and macOS (Cocoa) builds have an editor */
	if (e->flags & effFlagsHasEditor) {
		short *rect = nullptr;
		CHECK(e->dispatcher(e, effEditGetRect, 0, 0, &rect, 0) == 1 && rect, "effEditGetRect");
		if (rect) {
			std::printf("editor: %dx%d\n", rect[3] - rect[1], rect[2] - rect[0]);
			CHECK(rect[3] - rect[1] >= 400 && rect[2] - rect[0] >= 250, "editor size");
		}
		CHECK(e->dispatcher(e, effEditOpen, 0, 0, nullptr, 0) == 0, "effEditOpen without a parent fails");
	}
#endif

	e->dispatcher(e, effMainsChanged, 0, 0, nullptr, 0);
	e->dispatcher(e, effClose, 0, 0, nullptr, 0);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		std::printf("usage: %s <plugin> [shot.bmp]\n", argv[0]);
		return 2;
	}
	std::srand(42);

	/* load, use, unload twice: catches stale window classes etc. */
	for (int pass = 0; pass < 2; pass++) {
		Lib lib;
		if (!lib.load(argv[1])) {
			std::printf("FAIL: cannot load %s\n", argv[1]);
			return 1;
		}
		run_instance(lib, pass == 0 && argc > 2 ? argv[2] : nullptr);
		lib.unload();
	}

	std::printf("host test: %s (%d failures)\n", g_fails ? "FAILED" : "ALL PASSED", g_fails);
	return g_fails ? 1 : 0;
}
