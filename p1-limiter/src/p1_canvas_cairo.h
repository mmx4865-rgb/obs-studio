/*
 * P1 LIMITER - Cairo canvas backend (Linux editor + preview renders)
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "p1_canvas.h"

#include <cairo.h>

namespace p1 {

class CairoCanvas : public Canvas {
public:
	/* cr must already carry the window scale (cairo_scale) */
	explicit CairoCanvas(cairo_t *cr) : cr_(cr) {}

	void fill_rect(float x, float y, float w, float h, Color c) override;
	void fill_rect_vgradient(float x, float y, float w, float h, Color top, Color bottom) override;
	void fill_rect_hgradient(float x, float y, float w, float h, Color left, Color right) override;
	void fill_round_rect(float x, float y, float w, float h, float r, Color c) override;
	void fill_round_rect_hgradient(float x, float y, float w, float h, float r, Color left, Color right) override;
	void stroke_round_rect(float x, float y, float w, float h, float r, float width, Color c) override;
	void fill_circle(float cx, float cy, float r, Color c) override;
	void fill_circle_radial(float cx, float cy, float r, float fx, float fy, Color inner, Color outer) override;
	void stroke_circle(float cx, float cy, float r, float width, Color c) override;
	void stroke_arc(float cx, float cy, float r, float a0, float a1, float width, Color c) override;
	void line(float x0, float y0, float x1, float y1, float width, Color c) override;
	float text_width(const char *utf8, const Font &f) override;
	void text(float x, float baseline, const char *utf8, const Font &f, Color c) override;

private:
	void set(Color c);
	void round_rect_path(float x, float y, float w, float h, float r);
	void select(const Font &f);

	cairo_t *cr_;
};

} // namespace p1
