/*
 * P1 LIMITER - platform independent editor view
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Layout follows the "P1 LIMITER v4" design (1000 x 639 design units):
 * title row, GAIN REDUCTION bar, four knobs (THRESHOLD, CEILING, RELEASE
 * and a GR readout), footer with makeup gain + ZERO LATENCY and the
 * AUTO RELEASE pill.
 *
 * Input: drag a knob up/down (Shift = fine), mouse wheel, double-click or
 * Ctrl+click = default, click the pill = toggle auto release.
 */

#include "p1_view.h"
#include "p1_params.h"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace p1 {

namespace {

const float kPi = 3.14159265358979f;
const float kArcStart = -0.75f * kPi; /* 7:30 */
const float kArcSweep = 1.5f * kPi;   /* to 4:30 */

const Color kBgTop(23, 27, 32);
const Color kBgBottom(11, 13, 16);
const Color kText(238, 241, 244);
const Color kSoft(201, 206, 211);
const Color kDim(138, 147, 156);
const Color kFaint(95, 104, 114);
const Color kTrack(31, 33, 37);
const Color kWell(8, 9, 11);
const Color kAmber(240, 176, 79);
const Color kAmberDeep(217, 140, 43);
const Color kMint(71, 216, 189);
const Color kWhite(255, 255, 255);
const Color kBlack(0, 0, 0);

/* layout */
const float kKnobX[4] = {187.5f, 395.5f, 603.5f, 811.0f};
const float kKnobY = 265.0f;
const float kArcR = 70.5f;
const float kArcW = 8.0f;
const float kBodyR = 61.0f;
const float kHitR = 82.0f;
const float kGrBarX = 222.0f, kGrBarY = 126.0f, kGrBarW = 610.0f, kGrBarH = 10.0f;
const float kGrRangeDb = 15.0f;
const float kPillX = 776.0f, kPillY = 579.0f, kPillW = 181.0f, kPillH = 32.0f;

const Font kTitleLight{FontFace::Sans, 30.0f, FontWeight::Light};
const Font kTitleBold{FontFace::Sans, 30.0f, FontWeight::Bold};
const Font kCaps{FontFace::Sans, 9.5f, FontWeight::Regular};
const Font kCapsFooter{FontFace::Sans, 10.5f, FontWeight::Regular};
const Font kCapsPill{FontFace::Sans, 10.0f, FontWeight::Regular};
const Font kValue{FontFace::Mono, 16.5f, FontWeight::Bold};
const Font kUnit{FontFace::Mono, 10.0f, FontWeight::Regular};
const Font kGrValue{FontFace::Mono, 15.5f, FontWeight::Bold};
const Font kVersion{FontFace::Mono, 9.5f, FontWeight::Regular};

} // namespace

/* ---- text helpers ------------------------------------------------------ */

float View::spaced_width(Canvas &c, const char *s, const Font &f, float spacing)
{
	float w = 0.0f;
	char ch[2] = {0, 0};
	size_t n = std::strlen(s);
	for (size_t i = 0; i < n; i++) {
		ch[0] = s[i];
		w += c.text_width(ch, f) + (i + 1 < n ? spacing : 0.0f);
	}
	return w;
}

void View::draw_spaced(Canvas &c, float x, float baseline, const char *s, const Font &f, Color col, float spacing)
{
	char ch[2] = {0, 0};
	for (const char *p = s; *p; p++) {
		ch[0] = *p;
		c.text(x, baseline, ch, f, col);
		x += c.text_width(ch, f) + spacing;
	}
}

/* ---- knob ------------------------------------------------------------- */

void View::draw_knob(Canvas &c, float cx, float cy, float value, Color arc, bool pointer)
{
	if (value < 0.0f)
		value = 0.0f;
	if (value > 1.0f)
		value = 1.0f;

	/* soft drop shadow */
	for (int i = 0; i < 6; i++)
		c.fill_circle(cx, cy + 6.0f, kArcR + 6.0f - (float)i * 2.0f, kBlack.alpha(0.05));

	/* track + value arc */
	c.stroke_arc(cx, cy, kArcR, kArcStart, kArcStart + kArcSweep, kArcW, kTrack);
	if (value > 0.002f)
		c.stroke_arc(cx, cy, kArcR, kArcStart, kArcStart + value * kArcSweep, kArcW, arc);

	/* body */
	c.fill_circle(cx, cy + 3.0f, kBodyR + 2.0f, kBlack.alpha(0.55));
	c.fill_circle_radial(cx, cy, kBodyR, cx - 0.30f * kBodyR, cy - 0.42f * kBodyR, Color(62, 66, 74),
			     Color(17, 18, 21));
	c.stroke_circle(cx, cy, kBodyR - 0.5f, 1.0f, kWhite.alpha(0.07));

	if (pointer) {
		const float a = kArcStart + value * kArcSweep;
		const float len = kBodyR * 0.72f;
		c.line(cx, cy, cx + len * std::sin(a), cy - len * std::cos(a), 3.0f, Color(232, 234, 237));
	}
}

/* ---- paint ------------------------------------------------------------ */

void View::paint(Canvas &c)
{
	const float W = kDesignW, H = kDesignH;
	char buf[64], val[32];

	/* background */
	c.fill_rect_vgradient(0, 0, W, H, kBgTop, kBgBottom);
	c.fill_rect_vgradient(0, 0, W, 80, Color(255, 255, 255, 6), Color(255, 255, 255, 0));
	c.stroke_round_rect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 10.0f, 1.0f, kWhite.alpha(0.09));

	/* header */
	{
		c.text(42, 52, "P1", kTitleLight, kText);
		const float lx = 42 + c.text_width("P1", kTitleLight) + 14;
		draw_spaced(c, lx, 52, "LIMITER", kTitleBold, kText, 3.0f);
		const float sx = lx + spaced_width(c, "LIMITER", kTitleBold, 3.0f) + 28;
		draw_spaced(c, sx, 47.5f, "BRICKWALL LIMITER / MAXIMIZER", kCaps, kDim, 3.3f);
	}

	{
		const float pw = 64, ph = 19, px = W - 43 - pw, py = 31;
		c.stroke_round_rect(px, py, pw, ph, ph / 2, 1.0f, kWhite.alpha(0.13));
		const float tw = spaced_width(c, "v" P1_VERSION_STR, kVersion, 1.6f);
		draw_spaced(c, px + (pw - tw) / 2, py + 13.2f, "v" P1_VERSION_STR, kVersion, kDim, 1.6f);
	}

	/* header rule: amber fading out */
	c.fill_rect(0, 79, W, 1, kWhite.alpha(0.04));
	c.fill_rect_hgradient(0, 79, W * 0.62f, 1, kAmber.alpha(0.45), kAmber.alpha(0.0));

	/* gain reduction bar */
	draw_spaced(c, 93, 134, "GAIN REDUCTION", kCaps, kDim, 3.0f);
	c.fill_round_rect(kGrBarX, kGrBarY, kGrBarW, kGrBarH, kGrBarH / 2, kWell);
	c.stroke_round_rect(kGrBarX, kGrBarY, kGrBarW, kGrBarH, kGrBarH / 2, 1.0f, kWhite.alpha(0.04));
	{
		float amount = gr_db_ / kGrRangeDb;
		if (amount > 1.0f)
			amount = 1.0f;
		if (amount > 0.001f) {
			float w = kGrBarW * amount;
			if (w < kGrBarH)
				w = kGrBarH;
			for (int i = 3; i >= 1; i--) /* glow */
				c.fill_round_rect(kGrBarX - i * 2.0f, kGrBarY - i * 2.0f, w + i * 4.0f, kGrBarH + i * 4.0f,
						  kGrBarH / 2 + i * 2.0f, kAmber.alpha(0.05));
			c.fill_round_rect_hgradient(kGrBarX, kGrBarY, w, kGrBarH, kGrBarH / 2, kAmberDeep, kAmber);
		}
		std::snprintf(buf, sizeof(buf), "%.1f dB", gr_db_ > 0.05f ? -gr_db_ : 0.0f);
		c.text(848, 136.5f, buf, kGrValue, kText);
	}

	/* knobs */
	const int ids[3] = {kParamThreshold, kParamCeiling, kParamRelease};
	const Color arcs[3] = {kAmber, kMint, kMint};
	for (int k = 0; k < 4; k++) {
		const float cx = kKnobX[k];
		const char *label;
		const char *unit;
		Color num_col = kText;

		if (k < 3) {
			const int id = ids[k];
			const float v = host_->get_param(id);
			draw_knob(c, cx, kKnobY, v, arcs[k], true);
			label = param_label(id);
			unit = param_unit(id);
			param_display(id, v, val, sizeof(val));
			if (drag_id_ == id)
				num_col = arcs[k];
		} else {
			draw_knob(c, cx, kKnobY, gr_db_ / kGrRangeDb, kAmber, true);
			label = "GR";
			unit = "dB";
			std::snprintf(val, sizeof(val), "%.1f", gr_db_ > 0.05f ? -gr_db_ : 0.0f);
		}

		const float lw = spaced_width(c, label, kCaps, 3.3f);
		draw_spaced(c, cx - lw / 2, 355, label, kCaps, kDim, 3.3f);

		const float nw = c.text_width(val, kValue), uw = c.text_width(unit, kUnit), gap = 5.0f;
		const float x0 = cx - (nw + gap + uw) / 2;
		c.text(x0, 378, val, kValue, num_col);
		c.text(x0 + nw + gap, 378, unit, kUnit, kDim);
	}

	/* footer */
	c.fill_rect(42, 559, W - 84, 1, kWhite.alpha(0.05));
	{
		const double makeup = -param_to_plain(kParamThreshold, host_->get_param(kParamThreshold));
		float x = 42;
		draw_spaced(c, x, 599, "GAIN", kCapsFooter, kDim, 3.0f);
		x += spaced_width(c, "GAIN", kCapsFooter, 3.0f) + 10;
		std::snprintf(buf, sizeof(buf), "+%.1f dB", std::fabs(makeup) < 0.05 ? 0.0 : makeup);
		draw_spaced(c, x, 599, buf, kCapsFooter, kSoft, 2.0f);
		x += spaced_width(c, buf, kCapsFooter, 2.0f) + 14;
		c.fill_circle(x + 2, 595, 2.0f, kFaint);
		x += 18;
		draw_spaced(c, x, 599, "ZERO LATENCY", kCapsFooter, kDim, 3.0f);
	}

	/* auto release pill */
	{
		const bool on = host_->get_param(kParamAutoRelease) >= 0.5f;
		const Color col = on ? kMint : kFaint;
		c.fill_round_rect(kPillX, kPillY, kPillW, kPillH, kPillH / 2, col.alpha(on ? 0.08 : 0.05));
		c.stroke_round_rect(kPillX, kPillY, kPillW, kPillH, kPillH / 2, 1.0f, col.alpha(on ? 0.38 : 0.30));
		const Color tc = on ? Color(214, 239, 233) : kDim;
		/* fit "AUTO RELEASE  ON|OFF" into the pill whatever the font */
		float sp = 2.6f;
		const float avail = kPillW - 33 - 16;
		float tw = spaced_width(c, "AUTO RELEASE", kCapsPill, sp) + 12 + spaced_width(c, "OFF", kCapsPill, sp);
		if (tw > avail)
			sp -= (tw - avail) / 14.0f; /* 14 gaps */
		c.fill_circle(kPillX + 20, kPillY + kPillH / 2, 3.5f, col);
		draw_spaced(c, kPillX + 33, kPillY + 20, "AUTO RELEASE", kCapsPill, tc, sp);
		const float ox = kPillX + 33 + spaced_width(c, "AUTO RELEASE", kCapsPill, sp) + 12;
		draw_spaced(c, ox, kPillY + 20, on ? "ON" : "OFF", kCapsPill, tc, sp);
	}
}

/* ---- meters ----------------------------------------------------------- */

void View::update_meters(float min_gain)
{
	float db = min_gain < 1.0f ? (float)(-lin_to_db(min_gain)) : 0.0f;
	if (db < 0.0f)
		db = 0.0f;
	/* instant rise, 30 dB/s fall at ~30 Hz updates */
	if (db >= gr_db_)
		gr_db_ = db;
	else
		gr_db_ = (gr_db_ - 1.0f > db) ? gr_db_ - 1.0f : db;
}

/* ---- input ------------------------------------------------------------ */

int View::hit_test(float x, float y) const
{
	const int ids[3] = {kParamThreshold, kParamCeiling, kParamRelease};
	for (int k = 0; k < 3; k++) {
		const float dx = x - kKnobX[k], dy = y - kKnobY;
		if (dx * dx + dy * dy <= kHitR * kHitR)
			return ids[k];
		/* the caption and value under a knob also grab it */
		if (std::fabs(dx) < 70 && y > 340 && y < 390)
			return ids[k];
	}
	if (x >= kPillX && x <= kPillX + kPillW && y >= kPillY && y <= kPillY + kPillH)
		return kParamAutoRelease;
	return -1;
}

void View::set_value(int id, float v)
{
	if (v < 0.0f)
		v = 0.0f;
	if (v > 1.0f)
		v = 1.0f;
	host_->set_param_from_gui(id, v);
}

bool View::mouse_down(float x, float y, int mods, bool double_click)
{
	const int id = hit_test(x, y);
	if (id < 0)
		return false;

	host_->begin_edit(id);
	if (id == kParamAutoRelease) {
		set_value(id, host_->get_param(id) >= 0.5f ? 0.0f : 1.0f);
		host_->end_edit(id);
		return true;
	}
	if (double_click || (mods & kModCtrl)) {
		set_value(id, param_default(id));
		host_->end_edit(id);
		return true;
	}
	drag_id_ = id;
	drag_start_y_ = y;
	drag_start_val_ = host_->get_param(id);
	return true;
}

bool View::mouse_move(float, float y, int mods)
{
	if (drag_id_ < 0)
		return false;
	const float range = 300.0f; /* design units for the full sweep */
	const float sens = (mods & kModShift) ? 0.1f : 1.0f;
	set_value(drag_id_, drag_start_val_ + (drag_start_y_ - y) / range * sens);
	/* re-anchor so switching Shift mid-drag does not jump */
	drag_start_val_ = host_->get_param(drag_id_);
	drag_start_y_ = y;
	return true;
}

bool View::mouse_up(float, float, int)
{
	if (drag_id_ < 0)
		return false;
	const int id = drag_id_;
	drag_id_ = -1;
	host_->end_edit(id);
	return true;
}

bool View::wheel(float x, float y, float notches, int mods)
{
	const int id = hit_test(x, y);
	if (id < 0 || id == kParamAutoRelease)
		return false;
	float step = 1.0f / 48.0f;
	if (mods & kModShift)
		step /= 8.0f;
	host_->begin_edit(id);
	set_value(id, host_->get_param(id) + notches * step);
	host_->end_edit(id);
	return true;
}

} // namespace p1
