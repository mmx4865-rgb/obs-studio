/*
 * P1 LIMITER - drawing abstraction
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The view draws only through this interface, so the exact same paint
 * code runs on Windows (GDI+) and Linux (Cairo, also used to render
 * preview images in tests). Coordinates are in design units; backends
 * apply the window scale.
 *
 * Angles: radians, 0 = 12 o'clock, clockwise positive.
 */

#pragma once

#include <cstdint>

namespace p1 {

struct Color {
	uint8_t r, g, b, a;
	constexpr Color(uint8_t r_ = 0, uint8_t g_ = 0, uint8_t b_ = 0, uint8_t a_ = 255) : r(r_), g(g_), b(b_), a(a_)
	{
	}
	constexpr Color alpha(double f) const { return Color(r, g, b, (uint8_t)(a * f + 0.5)); }
};

enum class FontFace { Sans, Mono };
enum class FontWeight { Light, Regular, Bold };

struct Font {
	FontFace face;
	float size; /* pixel size in design units */
	FontWeight weight;
};

class Canvas {
public:
	virtual ~Canvas() = default;

	virtual void fill_rect(float x, float y, float w, float h, Color c) = 0;
	virtual void fill_rect_vgradient(float x, float y, float w, float h, Color top, Color bottom) = 0;
	virtual void fill_rect_hgradient(float x, float y, float w, float h, Color left, Color right) = 0;
	virtual void fill_round_rect(float x, float y, float w, float h, float r, Color c) = 0;
	virtual void fill_round_rect_hgradient(float x, float y, float w, float h, float r, Color left,
					       Color right) = 0;
	virtual void stroke_round_rect(float x, float y, float w, float h, float r, float width, Color c) = 0;
	virtual void fill_circle(float cx, float cy, float r, Color c) = 0;
	/* radial gradient: `inner` at the focal point (fx, fy), `outer` at the edge */
	virtual void fill_circle_radial(float cx, float cy, float r, float fx, float fy, Color inner, Color outer) = 0;
	virtual void stroke_circle(float cx, float cy, float r, float width, Color c) = 0;
	/* arc with round caps */
	virtual void stroke_arc(float cx, float cy, float r, float a0, float a1, float width, Color c) = 0;
	/* line with round caps */
	virtual void line(float x0, float y0, float x1, float y1, float width, Color c) = 0;

	virtual float text_width(const char *utf8, const Font &f) = 0;
	/* left aligned, y = baseline */
	virtual void text(float x, float baseline, const char *utf8, const Font &f, Color c) = 0;
};

} // namespace p1
