/*
 * P1 LIMITER - platform independent editor view (layout, paint, input)
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "p1_canvas.h"

namespace p1 {

/* what the view needs from the plugin */
class ViewHost {
public:
	virtual ~ViewHost() = default;
	virtual float get_param(int id) const = 0;
	virtual void begin_edit(int id) = 0;
	virtual void set_param_from_gui(int id, float norm) = 0;
	virtual void end_edit(int id) = 0;
};

/* what a native editor window needs from its plugin (VST2 or VST3) */
class EditorHost : public ViewHost {
public:
	virtual void take_meters(float &in_peak, float &out_peak, float &min_gain) = 0;
	/* editors that run on their own thread queue host notifications;
	 * the plugin sends them later from the host's UI thread */
	virtual void set_queue_host_calls(bool queue) = 0;
	virtual void flush_host_calls() = 0;
};

enum Modifier { kModShift = 1, kModCtrl = 2 };

class View {
public:
	/* design size (the P1 v4 mock-up at 1x) */
	static constexpr float kDesignW = 1000.0f;
	static constexpr float kDesignH = 639.0f;
	/* the window is this fraction of the design size at 100% DPI */
	static constexpr float kBaseScale = 0.72f;

	explicit View(ViewHost *host) : host_(host) {}

	void paint(Canvas &c);

	/* meters, called ~30x per second with the DSP's min gain (linear) */
	void update_meters(float min_gain);
	float gr_db() const { return gr_db_; }
	void set_gr_db(float db) { gr_db_ = db; } /* for previews */

	/* input in design units; return true if a repaint is needed */
	bool mouse_down(float x, float y, int mods, bool double_click);
	bool mouse_move(float x, float y, int mods);
	bool mouse_up(float x, float y, int mods);
	bool wheel(float x, float y, float notches, int mods);

	/* id under the point: parameter id, or -1 */
	int hit_test(float x, float y) const;

	int dragging() const { return drag_id_; }

private:
	void draw_knob(Canvas &c, float cx, float cy, float value, Color arc, bool pointer);
	void draw_spaced(Canvas &c, float x, float baseline, const char *s, const Font &f, Color col, float spacing);
	float spaced_width(Canvas &c, const char *s, const Font &f, float spacing);
	void set_value(int id, float v);

	ViewHost *host_;
	float gr_db_ = 0.0f; /* displayed reduction, positive dB */

	int drag_id_ = -1;
	float drag_start_y_ = 0.0f;
	float drag_start_val_ = 0.0f;
};

} // namespace p1
