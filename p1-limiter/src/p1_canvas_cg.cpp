/*
 * P1 LIMITER - CoreGraphics / CoreText canvas backend (macOS)
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "p1_canvas_cg.h"

#include <cmath>

namespace p1 {

static const CGFloat kHalfPi = 1.5707963267948966;

CGCanvas::CGCanvas(CGContextRef ctx) : ctx_(ctx)
{
	space_ = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CGContextSetShouldAntialias(ctx_, true);
	CGContextSetLineCap(ctx_, kCGLineCapButt);
	/* text is drawn in a y-down context: flip glyphs back upright */
	CGContextSetTextMatrix(ctx_, CGAffineTransformMakeScale(1.0, -1.0));
}

CGCanvas::~CGCanvas()
{
	CGColorSpaceRelease(space_);
}

static void components(Color c, CGFloat out[4])
{
	out[0] = c.r / 255.0;
	out[1] = c.g / 255.0;
	out[2] = c.b / 255.0;
	out[3] = c.a / 255.0;
}

void CGCanvas::set_fill(Color c)
{
	CGFloat v[4];
	components(c, v);
	CGContextSetFillColorSpace(ctx_, space_);
	CGContextSetFillColor(ctx_, v);
}

void CGCanvas::set_stroke(Color c)
{
	CGFloat v[4];
	components(c, v);
	CGContextSetStrokeColorSpace(ctx_, space_);
	CGContextSetStrokeColor(ctx_, v);
}

CGGradientRef CGCanvas::gradient(Color a, Color b)
{
	CGFloat comps[8];
	components(a, comps);
	components(b, comps + 4);
	const CGFloat locs[2] = {0.0, 1.0};
	return CGGradientCreateWithColorComponents(space_, comps, locs, 2);
}

void CGCanvas::round_rect_path(float x, float y, float w, float h, float r)
{
	CGContextBeginPath(ctx_);
	/* CGPathAddRoundedRect asserts on empty rects and on radii that are
	 * negative or larger than half a side */
	if (!(w > 0) || !(h > 0))
		return;
	if (r > w / 2)
		r = w / 2;
	if (r > h / 2)
		r = h / 2;
	if (!(r > 0))
		r = 0;
	CGMutablePathRef p = CGPathCreateMutable();
	CGPathAddRoundedRect(p, nullptr, CGRectMake(x, y, w, h), r, r);
	CGContextAddPath(ctx_, p);
	CGPathRelease(p);
}

void CGCanvas::fill_rect(float x, float y, float w, float h, Color c)
{
	set_fill(c);
	CGContextFillRect(ctx_, CGRectMake(x, y, w, h));
}

void CGCanvas::fill_rect_vgradient(float x, float y, float w, float h, Color top, Color bottom)
{
	CGGradientRef g = gradient(top, bottom);
	CGContextSaveGState(ctx_);
	CGContextClipToRect(ctx_, CGRectMake(x, y, w, h));
	CGContextDrawLinearGradient(ctx_, g, CGPointMake(x, y), CGPointMake(x, y + h), 0);
	CGContextRestoreGState(ctx_);
	CGGradientRelease(g);
}

void CGCanvas::fill_rect_hgradient(float x, float y, float w, float h, Color left, Color right)
{
	CGGradientRef g = gradient(left, right);
	CGContextSaveGState(ctx_);
	CGContextClipToRect(ctx_, CGRectMake(x, y, w, h));
	CGContextDrawLinearGradient(ctx_, g, CGPointMake(x, y), CGPointMake(x + w, y), 0);
	CGContextRestoreGState(ctx_);
	CGGradientRelease(g);
}

void CGCanvas::fill_round_rect(float x, float y, float w, float h, float r, Color c)
{
	set_fill(c);
	round_rect_path(x, y, w, h, r);
	CGContextFillPath(ctx_);
}

void CGCanvas::fill_round_rect_hgradient(float x, float y, float w, float h, float r, Color left, Color right)
{
	if (w <= 0 || h <= 0)
		return;
	CGGradientRef g = gradient(left, right);
	CGContextSaveGState(ctx_);
	round_rect_path(x, y, w, h, r);
	CGContextClip(ctx_);
	CGContextDrawLinearGradient(ctx_, g, CGPointMake(x, y), CGPointMake(x + w, y), 0);
	CGContextRestoreGState(ctx_);
	CGGradientRelease(g);
}

void CGCanvas::stroke_round_rect(float x, float y, float w, float h, float r, float width, Color c)
{
	set_stroke(c);
	CGContextSetLineWidth(ctx_, width);
	round_rect_path(x, y, w, h, r);
	CGContextStrokePath(ctx_);
}

void CGCanvas::fill_circle(float cx, float cy, float r, Color c)
{
	set_fill(c);
	CGContextFillEllipseInRect(ctx_, CGRectMake(cx - r, cy - r, 2 * r, 2 * r));
}

void CGCanvas::fill_circle_radial(float cx, float cy, float r, float fx, float fy, Color inner, Color outer)
{
	CGGradientRef g = gradient(inner, outer);
	CGContextSaveGState(ctx_);
	CGContextBeginPath(ctx_);
	CGContextAddEllipseInRect(ctx_, CGRectMake(cx - r, cy - r, 2 * r, 2 * r));
	CGContextClip(ctx_);
	CGContextDrawRadialGradient(ctx_, g, CGPointMake(fx, fy), 0, CGPointMake(cx, cy), r,
				    kCGGradientDrawsAfterEndLocation);
	CGContextRestoreGState(ctx_);
	CGGradientRelease(g);
}

void CGCanvas::stroke_circle(float cx, float cy, float r, float width, Color c)
{
	set_stroke(c);
	CGContextSetLineWidth(ctx_, width);
	CGContextStrokeEllipseInRect(ctx_, CGRectMake(cx - r, cy - r, 2 * r, 2 * r));
}

void CGCanvas::stroke_arc(float cx, float cy, float r, float a0, float a1, float width, Color c)
{
	set_stroke(c);
	CGContextSetLineWidth(ctx_, width);
	CGContextSetLineCap(ctx_, kCGLineCapRound);
	CGContextBeginPath(ctx_);
	/* y-down space: increasing angles turn clockwise on screen, as in
	 * Cairo; clockwise = 0 means "increasing angle" in CG */
	CGContextAddArc(ctx_, cx, cy, r, a0 - kHalfPi, a1 - kHalfPi, 0);
	CGContextStrokePath(ctx_);
	CGContextSetLineCap(ctx_, kCGLineCapButt);
}

void CGCanvas::line(float x0, float y0, float x1, float y1, float width, Color c)
{
	set_stroke(c);
	CGContextSetLineWidth(ctx_, width);
	CGContextSetLineCap(ctx_, kCGLineCapRound);
	CGContextBeginPath(ctx_);
	CGContextMoveToPoint(ctx_, x0, y0);
	CGContextAddLineToPoint(ctx_, x1, y1);
	CGContextStrokePath(ctx_);
	CGContextSetLineCap(ctx_, kCGLineCapButt);
}

/* ---- text -------------------------------------------------------------- */

static CTFontRef font_for(const Font &f)
{
	/* cached per (face, weight, size); a handful of combinations is used */
	struct Entry {
		FontFace face;
		FontWeight weight;
		float size;
		CTFontRef font;
	};
	static Entry cache[32];
	static int used = 0;
	for (int i = 0; i < used; i++)
		if (cache[i].face == f.face && cache[i].weight == f.weight && cache[i].size == f.size)
			return cache[i].font;

	CFStringRef name;
	if (f.face == FontFace::Mono)
		name = f.weight == FontWeight::Bold ? CFSTR("Menlo-Bold") : CFSTR("Menlo-Regular");
	else if (f.weight == FontWeight::Light)
		name = CFSTR("HelveticaNeue-Light");
	else if (f.weight == FontWeight::Bold)
		name = CFSTR("HelveticaNeue-Bold");
	else
		name = CFSTR("HelveticaNeue");
	CTFontRef font = CTFontCreateWithName(name, f.size, nullptr);
	if (used < 32)
		cache[used++] = {f.face, f.weight, f.size, font}; /* kept for the process lifetime */
	return font;
}

CTLineRef CGCanvas::make_line(const char *utf8, const Font &f)
{
	CFStringRef str = CFStringCreateWithCString(kCFAllocatorDefault, utf8 ? utf8 : "", kCFStringEncodingUTF8);
	if (!str)
		return nullptr;
	const void *keys[2] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName};
	const void *vals[2] = {font_for(f), kCFBooleanTrue};
	CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks,
						   &kCFTypeDictionaryValueCallBacks);
	CFAttributedStringRef as = CFAttributedStringCreate(kCFAllocatorDefault, str, attrs);
	CTLineRef line = as ? CTLineCreateWithAttributedString(as) : nullptr;
	if (as)
		CFRelease(as);
	CFRelease(attrs);
	CFRelease(str);
	return line;
}

float CGCanvas::text_width(const char *utf8, const Font &f)
{
	CTLineRef l = make_line(utf8, f);
	if (!l)
		return 0.0f;
	const double w = CTLineGetTypographicBounds(l, nullptr, nullptr, nullptr);
	CFRelease(l);
	return (float)w;
}

void CGCanvas::text(float x, float baseline, const char *utf8, const Font &f, Color c)
{
	CTLineRef l = make_line(utf8, f);
	if (!l)
		return;
	set_fill(c);
	CGContextSetTextPosition(ctx_, x, baseline);
	CTLineDraw(l, ctx_);
	CFRelease(l);
}

} // namespace p1
