/*
 * P1 LIMITER - Cairo canvas backend
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "p1_canvas_cairo.h"

#include <cmath>

namespace p1 {

static const double kHalfPi = 1.5707963267948966;

void CairoCanvas::set(Color c)
{
	cairo_set_source_rgba(cr_, c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0);
}

static void add_stop(cairo_pattern_t *p, double off, Color c)
{
	cairo_pattern_add_color_stop_rgba(p, off, c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0);
}

void CairoCanvas::round_rect_path(float x, float y, float w, float h, float r)
{
	if (r > w / 2)
		r = w / 2;
	if (r > h / 2)
		r = h / 2;
	cairo_new_sub_path(cr_);
	cairo_arc(cr_, x + w - r, y + r, r, -kHalfPi, 0);
	cairo_arc(cr_, x + w - r, y + h - r, r, 0, kHalfPi);
	cairo_arc(cr_, x + r, y + h - r, r, kHalfPi, 2 * kHalfPi);
	cairo_arc(cr_, x + r, y + r, r, 2 * kHalfPi, 3 * kHalfPi);
	cairo_close_path(cr_);
}

void CairoCanvas::fill_rect(float x, float y, float w, float h, Color c)
{
	set(c);
	cairo_rectangle(cr_, x, y, w, h);
	cairo_fill(cr_);
}

void CairoCanvas::fill_rect_vgradient(float x, float y, float w, float h, Color top, Color bottom)
{
	cairo_pattern_t *p = cairo_pattern_create_linear(0, y, 0, y + h);
	add_stop(p, 0, top);
	add_stop(p, 1, bottom);
	cairo_set_source(cr_, p);
	cairo_rectangle(cr_, x, y, w, h);
	cairo_fill(cr_);
	cairo_pattern_destroy(p);
}

void CairoCanvas::fill_rect_hgradient(float x, float y, float w, float h, Color left, Color right)
{
	cairo_pattern_t *p = cairo_pattern_create_linear(x, 0, x + w, 0);
	add_stop(p, 0, left);
	add_stop(p, 1, right);
	cairo_set_source(cr_, p);
	cairo_rectangle(cr_, x, y, w, h);
	cairo_fill(cr_);
	cairo_pattern_destroy(p);
}

void CairoCanvas::fill_round_rect(float x, float y, float w, float h, float r, Color c)
{
	set(c);
	round_rect_path(x, y, w, h, r);
	cairo_fill(cr_);
}

void CairoCanvas::fill_round_rect_hgradient(float x, float y, float w, float h, float r, Color left, Color right)
{
	cairo_pattern_t *p = cairo_pattern_create_linear(x, 0, x + w, 0);
	add_stop(p, 0, left);
	add_stop(p, 1, right);
	cairo_set_source(cr_, p);
	round_rect_path(x, y, w, h, r);
	cairo_fill(cr_);
	cairo_pattern_destroy(p);
}

void CairoCanvas::stroke_round_rect(float x, float y, float w, float h, float r, float width, Color c)
{
	set(c);
	cairo_set_line_width(cr_, width);
	round_rect_path(x, y, w, h, r);
	cairo_stroke(cr_);
}

void CairoCanvas::fill_circle(float cx, float cy, float r, Color c)
{
	set(c);
	cairo_new_path(cr_);
	cairo_arc(cr_, cx, cy, r, 0, 4 * kHalfPi);
	cairo_fill(cr_);
}

void CairoCanvas::fill_circle_radial(float cx, float cy, float r, float fx, float fy, Color inner, Color outer)
{
	cairo_pattern_t *p = cairo_pattern_create_radial(fx, fy, 0, cx, cy, r);
	add_stop(p, 0, inner);
	add_stop(p, 1, outer);
	cairo_set_source(cr_, p);
	cairo_new_path(cr_);
	cairo_arc(cr_, cx, cy, r, 0, 4 * kHalfPi);
	cairo_fill(cr_);
	cairo_pattern_destroy(p);
}

void CairoCanvas::stroke_circle(float cx, float cy, float r, float width, Color c)
{
	set(c);
	cairo_set_line_width(cr_, width);
	cairo_new_path(cr_);
	cairo_arc(cr_, cx, cy, r, 0, 4 * kHalfPi);
	cairo_stroke(cr_);
}

void CairoCanvas::stroke_arc(float cx, float cy, float r, float a0, float a1, float width, Color c)
{
	set(c);
	cairo_set_line_width(cr_, width);
	cairo_set_line_cap(cr_, CAIRO_LINE_CAP_ROUND);
	cairo_new_path(cr_);
	cairo_arc(cr_, cx, cy, r, a0 - kHalfPi, a1 - kHalfPi);
	cairo_stroke(cr_);
	cairo_set_line_cap(cr_, CAIRO_LINE_CAP_BUTT);
}

void CairoCanvas::line(float x0, float y0, float x1, float y1, float width, Color c)
{
	set(c);
	cairo_set_line_width(cr_, width);
	cairo_set_line_cap(cr_, CAIRO_LINE_CAP_ROUND);
	cairo_new_path(cr_);
	cairo_move_to(cr_, x0, y0);
	cairo_line_to(cr_, x1, y1);
	cairo_stroke(cr_);
	cairo_set_line_cap(cr_, CAIRO_LINE_CAP_BUTT);
}

void CairoCanvas::select(const Font &f)
{
	const char *family;
	if (f.face == FontFace::Mono)
		family = "DejaVu Sans Mono";
	else if (f.weight == FontWeight::Light)
		family = "Inter Light";
	else
		family = "Inter";
	cairo_select_font_face(cr_, family, CAIRO_FONT_SLANT_NORMAL,
			       f.weight == FontWeight::Bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr_, f.size);
}

float CairoCanvas::text_width(const char *utf8, const Font &f)
{
	select(f);
	cairo_text_extents_t e;
	cairo_text_extents(cr_, utf8, &e);
	return (float)e.x_advance;
}

void CairoCanvas::text(float x, float baseline, const char *utf8, const Font &f, Color c)
{
	select(f);
	set(c);
	cairo_move_to(cr_, x, baseline);
	cairo_show_text(cr_, utf8);
	cairo_new_path(cr_);
}

} // namespace p1
