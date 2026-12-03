/******************************************************************************
    VST 3 plugin editor window for OBS.
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "vst3-editor.hpp"

#include <algorithm>
#include <cmath>

#include <QCloseEvent>
#include <QResizeEvent>
#include <QSocketNotifier>
#include <QTimer>

#include <QCursor>
#include <QGuiApplication>
#include <QScreen>
#include <QWindow>

#include <obs-module.h>

#include "pluginterfaces/gui/iplugviewcontentscalesupport.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

using namespace Steinberg;

#ifdef _WIN32
/* Windows 10 1803+ DPI functions, loaded at run time (OBS also runs on older systems). */
typedef DPI_AWARENESS_CONTEXT(WINAPI *SetThreadDpiAwarenessContext_t)(DPI_AWARENESS_CONTEXT);
typedef DPI_HOSTING_BEHAVIOR(WINAPI *SetThreadDpiHostingBehavior_t)(DPI_HOSTING_BEHAVIOR);

static SetThreadDpiAwarenessContext_t dpi_ctx_fn()
{
	static auto fn = (SetThreadDpiAwarenessContext_t)GetProcAddress(GetModuleHandleW(L"user32.dll"),
									  "SetThreadDpiAwarenessContext");
	return fn;
}

static SetThreadDpiHostingBehavior_t dpi_hosting_fn()
{
	static auto fn = (SetThreadDpiHostingBehavior_t)GetProcAddress(GetModuleHandleW(L"user32.dll"),
									 "SetThreadDpiHostingBehavior");
	return fn;
}
#endif

#if defined(_WIN32)
static const FIDString kPlatform = kPlatformTypeHWND;
#elif defined(__APPLE__)
static const FIDString kPlatform = kPlatformTypeNSView;
#else
static const FIDString kPlatform = kPlatformTypeX11EmbedWindowID;
#endif

Vst3EditorWindow::Vst3EditorWindow(IPtr<Vst::IEditController> ctrl, const QString &title, QWidget *embedParent)
	: QWidget(embedParent, embedParent ? Qt::Widget : Qt::Window),
	  controller(std::move(ctrl)),
	  embedded(embedParent != nullptr)
{
	setWindowTitle(title);
	setAttribute(Qt::WA_NativeWindow);
	if (!embedded)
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

#ifdef _WIN32
	/* Our window must allow child windows with a different DPI mode, so a plug-in that cannot
	 * scale itself can be scaled by Windows instead (DAWs call this "legacy scaling").
	 * Not possible inside another window (that window decides), so not when embedded. */
	DPI_HOSTING_BEHAVIOR prevHosting = DPI_HOSTING_BEHAVIOR_INVALID;
	if (auto fn = dpi_hosting_fn(); fn && !embedded)
		prevHosting = fn(DPI_HOSTING_BEHAVIOR_MIXED);
#endif
	/* open on the monitor the user is working on (where the mouse is: the button was just
	 * clicked), so its scale is used from the start - monitors can have different scales.
	 * Embedded: the monitor of the window it is shown in. */
	QScreen *target = embedded ? window()->screen() : QGuiApplication::screenAt(QCursor::pos());
	if (!target)
		target = QGuiApplication::primaryScreen();
	if (target && !embedded)
		setScreen(target);
	void *handle = reinterpret_cast<void *>(winId()); /* creates the native window */
#ifdef _WIN32
	if (auto fn = dpi_hosting_fn(); fn && prevHosting != DPI_HOSTING_BEHAVIOR_INVALID)
		fn(prevHosting);
#endif

	/* VST 3 sizes are physical pixels; Qt sizes are scaled by the screen's ratio (e.g. 1.5 at
	 * 150 %). Tell the plug-in the scale so it draws at the right size. */
	scale = windowHandle() ? windowHandle()->devicePixelRatio() : devicePixelRatioF();
	FUnknownPtr<IPlugViewContentScaleSupport> scaleSupport(view);
	legacyScaling = false;
	if (scaleSupport) {
		if (scale != 1.0)
			scaleSupport->setContentScaleFactor((IPlugViewContentScaleSupport::ScaleFactor)scale);
	} else {
#ifdef _WIN32
		/* Windows scales it for us - also when it opens at 100 %, so it keeps the right size
		 * when the window is later moved to a monitor with another scale */
		legacyScaling = !embedded && dpi_ctx_fn() && dpi_hosting_fn();
#endif
	}

	ViewRect r;
	bool fitted = false;
	if (view->getSize(&r) == kResultTrue && r.getWidth() > 0 && r.getHeight() > 0) {
		/* larger than the screen (small laptop screen, big plug-in): shrink it if the plug-in
		 * can be resized */
		const QRect avail = target ? target->availableGeometry() : QRect();
		if (avail.isValid() && view->canResize() == kResultTrue &&
		    (toLogical(r.getWidth()) > avail.width() || toLogical(r.getHeight()) > avail.height() - 40)) {
			ViewRect fit(0, 0, std::min(r.getWidth(), toPixels(avail.width())),
				     std::min(r.getHeight(), toPixels(avail.height() - 40)));
			if (view->checkSizeConstraint(&fit) == kResultTrue) {
				r = fit;
				fitted = true; /* applied with onSize once attached */
			}
		}
		resize(toLogical(r.getWidth()), toLogical(r.getHeight()));
	}
	/* embedded: the plug-in decides the size, the dialog around it follows */
	if (embedded || view->canResize() != kResultTrue)
		setFixedSize(size());

	/* centre on that monitor, but keep the title bar on screen even if the window is larger */
	if (target && !embedded) {
		const QRect avail = target->availableGeometry();
		int x = avail.x() + (avail.width() - width()) / 2;
		int y = avail.y() + (avail.height() - height()) / 2;
		x = std::max(x, avail.x());
		y = std::max(y, avail.y() + 30);
		move(x, y);
	}

	view->setFrame(this);
	tresult res;
#ifdef _WIN32
	/* a plug-in without scale support creates its window "DPI unaware": Windows enlarges it */
	DPI_AWARENESS_CONTEXT prevCtx = nullptr;
	if (legacyScaling)
		prevCtx = dpi_ctx_fn()(DPI_AWARENESS_CONTEXT_UNAWARE);
	res = view->attached(handle, kPlatform);
	if (prevCtx)
		dpi_ctx_fn()(prevCtx);
#else
	res = view->attached(handle, kPlatform);
#endif
	if (res == kResultOk && fitted)
		view->onSize(&r);
	if (res != kResultOk) {
		blog(LOG_WARNING, "[VST3] editor failed to attach");
		view->setFrame(nullptr);
		view = nullptr;
		return false;
	}
	blog(embedded ? LOG_DEBUG : LOG_INFO, "[VST3] editor opened: %dx%d px, screen scale %.2f%s", r.getWidth(), r.getHeight(), scale,
	     legacyScaling ? " (scaled by Windows: plug-in has no scale support)" : "");

	/* moved to a monitor with another scale: tell the plug-in again */
	if (QWindow *wh = window()->windowHandle()) {
		connect(wh, &QWindow::screenChanged, this, [this, wh](QScreen *) {
			if (!view || legacyScaling)
				return;
			const double s = wh->devicePixelRatio();
			if (s == scale)
				return;
			scale = s;
			FUnknownPtr<IPlugViewContentScaleSupport> sc(view);
			if (sc)
				sc->setContentScaleFactor((IPlugViewContentScaleSupport::ScaleFactor)scale);
			ViewRect nr;
			if (view->getSize(&nr) == kResultTrue && nr.getWidth() > 0 && nr.getHeight() > 0)
				resizeView(view, &nr);
		});
	}
	show();
	return true;
}

int Vst3EditorWindow::toLogical(int px) const
{
	/* round up: at fractional scales (125 %, 175 %) the window must never be a pixel smaller
	 * than the plug-in, or its right/bottom edge is cut off */
	return legacyScaling || scale <= 0.0 ? px : (int)std::ceil(px / scale - 1e-6);
}

int Vst3EditorWindow::toPixels(int logical) const
{
	return legacyScaling || scale <= 0.0 ? logical : (int)std::floor(logical * scale + 1e-6);
}

void Vst3EditorWindow::detach()
{
	if (view) {
		/* logged around the plug-in's call: a plug-in that never returns shows in the log */
		blog(LOG_INFO, "[VST3] closing editor");
		view->removed();
		view->setFrame(nullptr);
		view = nullptr;
		blog(LOG_INFO, "[VST3] editor closed");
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
	if (!view || embedded || resizingFromPlugin || view->canResize() != kResultTrue)
		return;
	ViewRect r(0, 0, toPixels(event->size().width()), toPixels(event->size().height()));
	view->checkSizeConstraint(&r);
	view->onSize(&r);
}

tresult PLUGIN_API Vst3EditorWindow::resizeView(IPlugView *v, ViewRect *newSize)
{
	if (!v || !newSize)
		return kInvalidArgument;
	resizingFromPlugin = true;
	if (v->canResize() == kResultTrue && !embedded) {
		setMinimumSize(0, 0);
		setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
		resize(toLogical(newSize->getWidth()), toLogical(newSize->getHeight()));
	} else {
		setFixedSize(toLogical(newSize->getWidth()), toLogical(newSize->getHeight()));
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
