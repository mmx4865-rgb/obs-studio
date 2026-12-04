/*
 * ClearMax - free brickwall limiter / loudness maximizer
 * Copyright (C) 2026 ClearMax contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#if defined(_WIN32)
#define CLEARMAX_HAS_EDITOR 1
#else
/* OBS needs a plugin editor window to change settings; only a native
 * Win32 editor is implemented so far. Other platforms get generic host
 * controls (DAWs) only. */
#define CLEARMAX_HAS_EDITOR 0
#endif

#if CLEARMAX_HAS_EDITOR

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace clearmax {

class Plugin;

/* layout of the VST2 ERect structure */
struct EditorRect {
	short top, left, bottom, right;
};

class Editor {
public:
	explicit Editor(Plugin *plugin);
	~Editor();

	EditorRect *rect() { return &rect_; }
	bool open(void *parent);
	void close();
	void idle() {}

	/* the editor window (null while closed) */
	HWND hwnd() const { return hwnd_; }

private:
	static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
	LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

	void paint(HDC dc);
	void on_timer();
	int hit_test(int x, int y) const;
	void set_value(int id, float v);

	int S(double v) const { return (int)(v * scale_ + 0.5); }

	Plugin *plugin_;
	HWND hwnd_ = nullptr;
	EditorRect rect_ = {0, 0, 0, 0};
	double scale_ = 1.0;

	HFONT font_title_ = nullptr;
	HFONT font_label_ = nullptr;
	HFONT font_value_ = nullptr;
	HFONT font_small_ = nullptr;

	/* displayed meter values in dB (with decay) */
	double disp_in_db_ = -100.0;
	double disp_out_db_ = -100.0;
	double disp_gr_db_ = 0.0;
	double hold_out_db_ = -100.0;
	int hold_out_ticks_ = 0;

	/* mouse drag */
	int drag_id_ = -1;
	int drag_start_y_ = 0;
	float drag_start_val_ = 0.0f;
};

} // namespace clearmax

#endif
