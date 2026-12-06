/*
 * P1 LIMITER - CoreGraphics / CoreText canvas backend (macOS)
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Expects a y-down context (a flipped NSView's context).
 */

#pragma once

#include "p1_canvas.h"

#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>

namespace p1 {

class CGCanvas final : public Canvas {
public:
	explicit CGCanvas(CGContextRef ctx);
	~CGCanvas() override;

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
	void set_fill(Color c);
	void set_stroke(Color c);
	void round_rect_path(float x, float y, float w, float h, float r);
	CGGradientRef gradient(Color a, Color b);
	CTLineRef make_line(const char *utf8, const Font &f);

	CGContextRef ctx_;
	CGColorSpaceRef space_;
};

} // namespace p1
