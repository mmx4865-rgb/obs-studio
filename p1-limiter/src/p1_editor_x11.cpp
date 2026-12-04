/*
 * P1 LIMITER - Linux editor: X11 child window drawn with Cairo
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The host passes its X11 window id to effEditOpen. We create a child of
 * that window on our OWN display connection and run its event loop on our
 * own thread, because some hosts (OBS) never send effEditIdle. Calls back
 * into the host are queued by the plugin and sent from the host's thread
 * on effEditIdle / effIdle.
 */

#include "p1_editor.h"

#if defined(P1_WITH_X11)

#include "p1_canvas_cairo.h"
#include "p1_view.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <cairo-xlib.h>
#include <cairo.h>
#include <poll.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>

namespace p1 {

struct Editor::Impl {
	EditorHost *plugin;
	View view;
	std::thread thread;
	std::atomic<bool> running{false};
	std::atomic<bool> window_ok{false};
	unsigned long parent = 0;
	int width = 0, height = 0;
	double scale = View::kBaseScale;

	explicit Impl(EditorHost *p) : plugin(p), view(p) {}

	void run();
};

static double ui_scale()
{
	/* P1_UI_SCALE=1.5 etc. for HiDPI screens */
	if (const char *s = std::getenv("P1_UI_SCALE")) {
		double v = std::atof(s);
		if (v >= 0.5 && v <= 4.0)
			return v;
	}
	return 1.0;
}

Editor::Editor(EditorHost *plugin) : plugin_(plugin)
{
	impl_ = new Impl(plugin);
	impl_->scale = View::kBaseScale * ui_scale();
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
	if (impl_->running)
		return true;
	if (!parent)
		return false;
	impl_->parent = (unsigned long)(uintptr_t)parent;
	plugin_->set_queue_host_calls(true);
	impl_->running = true;
	impl_->window_ok = false;
	impl_->thread = std::thread([this] { impl_->run(); });

	/* wait (briefly) until the window exists so the host can size it */
	for (int i = 0; i < 200 && impl_->running && !impl_->window_ok; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	return impl_->window_ok;
}

void Editor::close()
{
	if (impl_->thread.joinable()) {
		impl_->running = false;
		impl_->thread.join();
	}
	plugin_->flush_host_calls();
	plugin_->set_queue_host_calls(false);
}

void Editor::idle()
{
	plugin_->flush_host_calls();
}

static int mods_of(unsigned int state)
{
	int m = 0;
	if (state & ShiftMask)
		m |= kModShift;
	if (state & ControlMask)
		m |= kModCtrl;
	return m;
}

void Editor::Impl::run()
{
	Display *dpy = XOpenDisplay(nullptr);
	if (!dpy) {
		running = false;
		return;
	}

	const int screen = DefaultScreen(dpy);
	Window win = XCreateSimpleWindow(dpy, (Window)parent, 0, 0, (unsigned)width, (unsigned)height, 0,
					 BlackPixel(dpy, screen), BlackPixel(dpy, screen));
	XSelectInput(dpy, win,
		     ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | StructureNotifyMask);
	XMapWindow(dpy, win);
	XFlush(dpy);

	cairo_surface_t *target =
		cairo_xlib_surface_create(dpy, win, DefaultVisual(dpy, screen), width, height);
	cairo_surface_t *back = cairo_image_surface_create(CAIRO_FORMAT_RGB24, width, height);
	window_ok = true;

	bool destroyed = false, dirty = true;
	Time last_click = 0;
	int last_x = -100, last_y = -100;
	auto next_meter = std::chrono::steady_clock::now();

	while (running && !destroyed) {
		while (XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			switch (ev.type) {
			case Expose:
				dirty = true;
				break;
			case DestroyNotify:
				if (ev.xdestroywindow.window == win)
					destroyed = true; /* the host destroyed our parent */
				break;
			case ButtonPress: {
				const float x = (float)(ev.xbutton.x / scale), y = (float)(ev.xbutton.y / scale);
				const int m = mods_of(ev.xbutton.state);
				if (ev.xbutton.button == Button1) {
					const bool dbl = ev.xbutton.time - last_click < 350 &&
							 std::abs(ev.xbutton.x - last_x) < 4 &&
							 std::abs(ev.xbutton.y - last_y) < 4;
					last_click = dbl ? 0 : ev.xbutton.time;
					last_x = ev.xbutton.x;
					last_y = ev.xbutton.y;
					dirty |= view.mouse_down(x, y, m, dbl);
				} else if (ev.xbutton.button == Button4 || ev.xbutton.button == Button5) {
					dirty |= view.wheel(x, y, ev.xbutton.button == Button4 ? 1.0f : -1.0f, m);
				}
				break;
			}
			case ButtonRelease:
				if (ev.xbutton.button == Button1)
					dirty |= view.mouse_up((float)(ev.xbutton.x / scale),
							       (float)(ev.xbutton.y / scale), mods_of(ev.xbutton.state));
				break;
			case MotionNotify:
				dirty |= view.mouse_move((float)(ev.xmotion.x / scale), (float)(ev.xmotion.y / scale),
							 mods_of(ev.xmotion.state));
				break;
			default:
				break;
			}
		}
		if (destroyed)
			break;

		const auto now = std::chrono::steady_clock::now();
		if (now >= next_meter) {
			float in_peak, out_peak, min_gain;
			plugin->take_meters(in_peak, out_peak, min_gain);
			view.update_meters(min_gain);
			next_meter = now + std::chrono::milliseconds(33);
			dirty = true; /* meters and host automation may have changed */
		}

		if (dirty) {
			cairo_t *cr = cairo_create(back);
			cairo_scale(cr, scale, scale);
			CairoCanvas canvas(cr);
			view.paint(canvas);
			cairo_destroy(cr);
			cairo_surface_flush(back);

			cairo_t *out = cairo_create(target);
			cairo_set_source_surface(out, back, 0, 0);
			cairo_paint(out);
			cairo_destroy(out);
			cairo_surface_flush(target);
			XFlush(dpy);
			dirty = false;
		}

		pollfd pfd = {ConnectionNumber(dpy), POLLIN, 0};
		poll(&pfd, 1, 10);
	}

	if (view.dragging() >= 0)
		view.mouse_up(0, 0, 0);

	cairo_surface_destroy(back);
	cairo_surface_destroy(target);
	if (!destroyed) {
		XDestroyWindow(dpy, win);
		XFlush(dpy);
	}
	XCloseDisplay(dpy);
	window_ok = false;
	running = false;
}

} // namespace p1

#endif /* P1_WITH_X11 */
