/******************************************************************************
    VST 3 plugin editor window for OBS.
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <QWidget>
#include <map>
#include <vector>

#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"

class QSocketNotifier;
class QTimer;

class Vst3EditorWindow : public QWidget,
			 public Steinberg::IPlugFrame
#ifdef __linux__
	,
			 public Steinberg::Linux::IRunLoop
#endif
{
	Q_OBJECT

public:
	/* With `embedParent` the editor is a child widget shown inside that widget (e.g. the
	 * filters dialog) instead of a window of its own. */
	Vst3EditorWindow(Steinberg::IPtr<Steinberg::Vst::IEditController> controller, const QString &title,
			 QWidget *embedParent = nullptr);
	~Vst3EditorWindow() override;

	/* Creates the plugin view and attaches it. Returns false if the plugin has no editor. */
	bool open();

	/* IPlugFrame */
	Steinberg::tresult PLUGIN_API resizeView(Steinberg::IPlugView *view, Steinberg::ViewRect *newSize) override;

#ifdef __linux__
	/* IRunLoop */
	Steinberg::tresult PLUGIN_API registerEventHandler(Steinberg::Linux::IEventHandler *handler,
							   Steinberg::Linux::FileDescriptor fd) override;
	Steinberg::tresult PLUGIN_API unregisterEventHandler(Steinberg::Linux::IEventHandler *handler) override;
	Steinberg::tresult PLUGIN_API registerTimer(Steinberg::Linux::ITimerHandler *handler,
						    Steinberg::Linux::TimerInterval milliseconds) override;
	Steinberg::tresult PLUGIN_API unregisterTimer(Steinberg::Linux::ITimerHandler *handler) override;
#endif

	/* FUnknown (lifetime is owned by Qt, not by refcount) */
	Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void **obj) override;
	Steinberg::uint32 PLUGIN_API addRef() override { return 1; }
	Steinberg::uint32 PLUGIN_API release() override { return 1; }

signals:
	void closed();

protected:
	void closeEvent(QCloseEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;

private:
	void detach();
	int toLogical(int pixels) const; /* plug-in pixels -> Qt units */
	int toPixels(int logical) const; /* Qt units -> plug-in pixels */

	Steinberg::IPtr<Steinberg::Vst::IEditController> controller;
	Steinberg::IPtr<Steinberg::IPlugView> view;
	bool resizingFromPlugin = false;
	bool embedded = false;
	double scale = 1.0;         /* screen scale (devicePixelRatio) told to the plug-in */
	bool legacyScaling = false; /* Windows scales a plug-in that cannot scale itself */

#ifdef __linux__
	std::map<Steinberg::Linux::IEventHandler *, std::vector<QSocketNotifier *>> fdHandlers;
	std::map<Steinberg::Linux::ITimerHandler *, QTimer *> timers;
#endif
};
