/*
 * P1 LIMITER - macOS editor: NSView drawn with CoreGraphics
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The host passes an NSView (VST2 effEditOpen, VST3 kPlatformTypeNSView).
 * We add our own flipped NSView to it. Everything runs on the main thread,
 * which is the host's UI thread, so host notifications are sent directly.
 * Build with -fobjc-arc.
 */

#include "p1_editor.h"

#if defined(__APPLE__)

#import <Cocoa/Cocoa.h>

#include "p1_canvas_cg.h"
#include "p1_params.h"
#include "p1_view.h"

/* Objective-C class names are global in a process. The VST2 and VST3
 * builds (and other versions) can be loaded at the same time, so each
 * gets its own class name: P1LimiterView_<version>_<P1_OBJC_SUFFIX>. */
#ifndef P1_OBJC_SUFFIX
#define P1_OBJC_SUFFIX Plugin
#endif
#define P1_CAT2(a, b) a##b
#define P1_CAT(a, b) P1_CAT2(a, b)
#define P1_VIEW_CLASS P1_CAT(P1_CAT(P1_CAT(P1LimiterView_, P1_VERSION), _), P1_OBJC_SUFFIX)

@interface P1_VIEW_CLASS : NSView
- (instancetype)initWithImpl:(p1::Editor::Impl *)impl frame:(NSRect)frame;
- (void)detach;
@end

namespace p1 {

struct Editor::Impl {
	EditorHost *plugin;
	View view;
	P1_VIEW_CLASS *nsview = nil;
	NSTimer *timer = nil;
	double scale = View::kBaseScale;
	int width = 0, height = 0;
	float wheel_accum = 0.0f;

	explicit Impl(EditorHost *p) : plugin(p), view(p) {}

	void tick()
	{
		float in_peak, out_peak, min_gain;
		plugin->take_meters(in_peak, out_peak, min_gain);
		view.update_meters(min_gain);
		[nsview setNeedsDisplay:YES]; /* meters and host automation */
	}
};

static int mods_of(NSEventModifierFlags f)
{
	int m = 0;
	if (f & NSEventModifierFlagShift)
		m |= kModShift;
	/* Cmd+click and Ctrl+click both reset to the default */
	if (f & (NSEventModifierFlagCommand | NSEventModifierFlagControl))
		m |= kModCtrl;
	return m;
}

Editor::Editor(EditorHost *plugin) : plugin_(plugin)
{
	impl_ = new Impl(plugin);
	/* sizes are in points; Retina backing scale is handled by AppKit */
	impl_->width = (int)(View::kDesignW * impl_->scale + 0.5);
	impl_->height = (int)(View::kDesignH * impl_->scale + 0.5);
	rect_.right = (short)impl_->width;
	rect_.bottom = (short)impl_->height;
}

Editor::~Editor()
{
	close();
	delete impl_;
}

bool Editor::open(void *parent)
{
	if (impl_->nsview)
		return true;
	if (!parent)
		return false;
	NSView *host_view = (__bridge NSView *)parent;

	NSRect frame = NSMakeRect(0, 0, impl_->width, impl_->height);
	/* pin to the top-left corner of a non-flipped (y-up) parent */
	if (![host_view isFlipped] && host_view.bounds.size.height > impl_->height)
		frame.origin.y = host_view.bounds.size.height - impl_->height;
	P1_VIEW_CLASS *v = [[P1_VIEW_CLASS alloc] initWithImpl:impl_ frame:frame];
	if (!v)
		return false;
	v.autoresizingMask = NSViewMinYMargin | NSViewMaxXMargin;
	[host_view addSubview:v];
	impl_->nsview = v;

	Impl *impl = impl_;
	NSTimer *t = [NSTimer timerWithTimeInterval:1.0 / 30.0
					     repeats:YES
					       block:^(NSTimer *__unused timer) {
						       impl->tick();
					       }];
	/* common modes: keep the meters running while the mouse is dragging */
	[[NSRunLoop mainRunLoop] addTimer:t forMode:NSRunLoopCommonModes];
	impl_->timer = t;
	return true;
}

void Editor::close()
{
	if (impl_->timer) {
		[impl_->timer invalidate];
		impl_->timer = nil;
	}
	if (impl_->nsview) {
		if (impl_->view.dragging() >= 0)
			impl_->view.mouse_up(0, 0, 0);
		[impl_->nsview detach];
		[impl_->nsview removeFromSuperview];
		impl_->nsview = nil;
	}
	plugin_->flush_host_calls(); /* nothing is queued on macOS; harmless */
}

void Editor::idle()
{
	plugin_->flush_host_calls();
}

} // namespace p1

@implementation P1_VIEW_CLASS {
	p1::Editor::Impl *impl_;
}

- (instancetype)initWithImpl:(p1::Editor::Impl *)impl frame:(NSRect)frame
{
	self = [super initWithFrame:frame];
	if (self)
		impl_ = impl;
	return self;
}

- (void)detach
{
	impl_ = nullptr; /* the host may keep the view alive after close */
}

- (BOOL)isFlipped
{
	return YES; /* y down, like the design */
}

- (BOOL)isOpaque
{
	return YES;
}

- (BOOL)acceptsFirstMouse:(NSEvent *)event
{
	return YES; /* first click on an inactive plugin window works */
}

- (void)drawRect:(NSRect)dirty
{
	CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
	if (!ctx)
		return;
	if (!impl_) {
		CGContextSetRGBFillColor(ctx, 0, 0, 0, 1);
		CGContextFillRect(ctx, NSRectToCGRect(self.bounds));
		return;
	}
	CGContextSaveGState(ctx);
	CGContextScaleCTM(ctx, impl_->scale, impl_->scale);
	{
		p1::CGCanvas canvas(ctx);
		impl_->view.paint(canvas);
	}
	CGContextRestoreGState(ctx);
}

- (NSPoint)designPoint:(NSEvent *)event
{
	NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
	const double s = impl_ ? impl_->scale : 1.0;
	return NSMakePoint(p.x / s, p.y / s);
}

- (void)mouseDown:(NSEvent *)event
{
	if (!impl_)
		return;
	NSPoint p = [self designPoint:event];
	if (impl_->view.mouse_down((float)p.x, (float)p.y, p1::mods_of(event.modifierFlags), event.clickCount >= 2))
		[self setNeedsDisplay:YES];
}

- (void)mouseDragged:(NSEvent *)event
{
	if (!impl_)
		return;
	NSPoint p = [self designPoint:event];
	if (impl_->view.mouse_move((float)p.x, (float)p.y, p1::mods_of(event.modifierFlags)))
		[self setNeedsDisplay:YES];
}

- (void)mouseUp:(NSEvent *)event
{
	if (!impl_)
		return;
	NSPoint p = [self designPoint:event];
	if (impl_->view.mouse_up((float)p.x, (float)p.y, p1::mods_of(event.modifierFlags)))
		[self setNeedsDisplay:YES];
}

- (void)rightMouseDown:(NSEvent *)event
{
	/* do not pass to the host's context menu while over a control */
	if (!impl_)
		[super rightMouseDown:event];
}

- (void)scrollWheel:(NSEvent *)event
{
	if (!impl_)
		return;
	/* trackpads send many small precise deltas: about 10 points per notch */
	float notches = (float)event.scrollingDeltaY;
	if (event.hasPreciseScrollingDeltas) {
		impl_->wheel_accum += notches / 10.0f;
		notches = (float)(int)impl_->wheel_accum;
		impl_->wheel_accum -= notches;
	}
	if (event.isDirectionInvertedFromDevice)
		notches = -notches; /* "natural" scrolling: up still means more */
	if (notches == 0.0f)
		return;
	NSPoint p = [self designPoint:event];
	if (impl_->view.wheel((float)p.x, (float)p.y, notches, p1::mods_of(event.modifierFlags)))
		[self setNeedsDisplay:YES];
}

@end

#endif /* __APPLE__ */
