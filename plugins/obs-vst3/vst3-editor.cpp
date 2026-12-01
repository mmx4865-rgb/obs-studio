/******************************************************************************
    VST 3 plugin editor window for OBS.
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "vst3-editor.hpp"

#include <QCloseEvent>
#include <QResizeEvent>
#include <QSocketNotifier>
#include <QTimer>

#include <obs-module.h>

using namespace Steinberg;

#if defined(_WIN32)
static const FIDString kPlatform = kPlatformTypeHWND;
#elif defined(__APPLE__)
static const FIDString kPlatform = kPlatformTypeNSView;
#else
static const FIDString kPlatform = kPlatformTypeX11EmbedWindowID;
#endif

Vst3EditorWindow::Vst3EditorWindow(IPtr<Vst::IEditController> ctrl, const QString &title)
	: QWidget(nullptr, Qt::Window),
	  controller(std::move(ctrl))
{
	setWindowTitle(title);
	setAttribute(Qt::WA_NativeWindow);
	setAttribute(Qt::WA_DeleteOnClose);
}

Vst3EditorWindow::~Vst3EditorWindow()
{
	detach();
}

bool Vst3EditorWindow::open()
{
	if (!controller)
		return false;
	view = owned(controller->createView(Vst::ViewType::kEditor));
	if (!view) {
		blog(LOG_WARNING, "[VST3] plugin has no editor view");
		return false;
	}
	if (view->isPlatformTypeSupported(kPlatform) != kResultTrue) {
		blog(LOG_WARNING, "[VST3] editor does not support this platform's window type");
		view = nullptr;
		return false;
	}

	ViewRect r;
	if (view->getSize(&r) == kResultTrue && r.getWidth() > 0 && r.getHeight() > 0)
		resize(r.getWidth(), r.getHeight());
	if (view->canResize() != kResultTrue)
		setFixedSize(size());

	view->setFrame(this);
	void *handle = reinterpret_cast<void *>(winId());
	if (view->attached(handle, kPlatform) != kResultOk) {
		blog(LOG_WARNING, "[VST3] editor failed to attach");
		view->setFrame(nullptr);
		view = nullptr;
		return false;
	}
	show();
	return true;
}

void Vst3EditorWindow::detach()
{
	if (view) {
		view->removed();
		view->setFrame(nullptr);
		view = nullptr;
	}
	/* the window itself is deleted later (WA_DeleteOnClose), possibly after the plug-in module
	 * was unloaded: drop our reference to the plug-in now */
	controller = nullptr;
#ifdef __linux__
	for (auto &[h, list] : fdHandlers)
		for (auto *n : list)
			delete n;
	fdHandlers.clear();
	for (auto &[h, t] : timers)
		delete t;
	timers.clear();
#endif
}

void Vst3EditorWindow::closeEvent(QCloseEvent *event)
{
	detach();
	emit closed();
	event->accept();
}

void Vst3EditorWindow::resizeEvent(QResizeEvent *event)
{
	QWidget::resizeEvent(event);
	if (!view || resizingFromPlugin || view->canResize() != kResultTrue)
		return;
	ViewRect r(0, 0, event->size().width(), event->size().height());
	view->checkSizeConstraint(&r);
	view->onSize(&r);
}

tresult PLUGIN_API Vst3EditorWindow::resizeView(IPlugView *v, ViewRect *newSize)
{
	if (!v || !newSize)
		return kInvalidArgument;
	resizingFromPlugin = true;
	if (v->canResize() == kResultTrue) {
		setMinimumSize(0, 0);
		setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
		resize(newSize->getWidth(), newSize->getHeight());
	} else {
		setFixedSize(newSize->getWidth(), newSize->getHeight());
	}
	resizingFromPlugin = false;
	v->onSize(newSize);
	return kResultTrue;
}

tresult PLUGIN_API Vst3EditorWindow::queryInterface(const TUID iid, void **obj)
{
	if (FUnknownPrivate::iidEqual(iid, IPlugFrame::iid) || FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
		*obj = static_cast<IPlugFrame *>(this);
		return kResultOk;
	}
#ifdef __linux__
	if (FUnknownPrivate::iidEqual(iid, Linux::IRunLoop::iid)) {
		*obj = static_cast<Linux::IRunLoop *>(this);
		return kResultOk;
	}
#endif
	*obj = nullptr;
	return kNoInterface;
}

#ifdef __linux__
tresult PLUGIN_API Vst3EditorWindow::registerEventHandler(Linux::IEventHandler *handler, Linux::FileDescriptor fd)
{
	if (!handler)
		return kInvalidArgument;
	auto *n = new QSocketNotifier(fd, QSocketNotifier::Read, this);
	connect(n, &QSocketNotifier::activated, this, [handler, fd]() { handler->onFDIsSet(fd); });
	fdHandlers[handler].push_back(n);
	return kResultTrue;
}

tresult PLUGIN_API Vst3EditorWindow::unregisterEventHandler(Linux::IEventHandler *handler)
{
	auto it = fdHandlers.find(handler);
	if (it == fdHandlers.end())
		return kInvalidArgument;
	for (auto *n : it->second) {
		n->setEnabled(false); /* the plug-in may free the handler right after this call */
		n->deleteLater();
	}
	fdHandlers.erase(it);
	return kResultTrue;
}

tresult PLUGIN_API Vst3EditorWindow::registerTimer(Linux::ITimerHandler *handler, Linux::TimerInterval ms)
{
	if (!handler)
		return kInvalidArgument;
	unregisterTimer(handler);
	auto *t = new QTimer(this);
	connect(t, &QTimer::timeout, this, [handler]() { handler->onTimer(); });
	t->start((int)ms);
	timers[handler] = t;
	return kResultTrue;
}

tresult PLUGIN_API Vst3EditorWindow::unregisterTimer(Linux::ITimerHandler *handler)
{
	auto it = timers.find(handler);
	if (it == timers.end())
		return kInvalidArgument;
	it->second->stop();
	it->second->deleteLater();
	timers.erase(it);
	return kResultTrue;
}
#endif
