/*
 * P1 LIMITER - native editor window (platform specific implementation)
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *   Windows : p1_editor_win.cpp  (Win32 child window, GDI+)
 *   Linux   : p1_editor_x11.cpp  (X11 child window, Cairo; build with
 *             P1_WITH_X11). OBS and REAPER on Linux both embed VST2
 *             editors as X11 windows.
 *   macOS   : p1_editor_mac.mm   (NSView, CoreGraphics)
 */

#pragma once

#if defined(_WIN32) || defined(P1_WITH_X11) || defined(__APPLE__)
#define P1_HAS_EDITOR 1
#else
#define P1_HAS_EDITOR 0
#endif

#if P1_HAS_EDITOR

namespace p1 {

class EditorHost;

/* layout of the VST2 ERect structure */
struct EditorRect {
	short top, left, bottom, right;
};

class Editor {
public:
	explicit Editor(EditorHost *plugin);
	~Editor();

	EditorRect *rect() { return &rect_; }
	bool open(void *parent);
	void close();
	void idle();

	struct Impl;

private:
	EditorHost *plugin_;
	EditorRect rect_ = {0, 0, 0, 0};
	Impl *impl_ = nullptr;
};

} // namespace p1

#endif
