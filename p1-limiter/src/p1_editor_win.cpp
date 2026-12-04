/*
 * P1 LIMITER - Windows editor: Win32 child window drawn with GDI+
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * GDI+ ships with every Windows version, so no runtime is needed. The
 * window lives on the host's GUI thread, so host calls go out directly.
 */

#include "p1_editor.h"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>

#include <algorithm>
namespace Gdiplus {
using std::max;
using std::min;
} // namespace Gdiplus
#include <gdiplus.h>

#include "p1_canvas.h"
#include "p1_view.h"

#include <cmath>
#include <cstring>
#include <vector>

namespace p1 {

namespace gp = Gdiplus;

/* ---- GDI+ canvas -------------------------------------------------------- */

class GdiplusCanvas : public Canvas {
public:
	explicit GdiplusCanvas(gp::Graphics &g) : g_(g) {}
	~GdiplusCanvas() override
	{
		for (auto &f : fonts_) {
			delete f.font;
			delete f.family;
		}
	}

	void fill_rect(float x, float y, float w, float h, Color c) override
	{
		gp::SolidBrush b(col(c));
		g_.FillRectangle(&b, x, y, w, h);
	}

	void fill_rect_vgradient(float x, float y, float w, float h, Color top, Color bottom) override
	{
		gp::LinearGradientBrush b(gp::PointF(0, y - 0.5f), gp::PointF(0, y + h + 0.5f), col(top), col(bottom));
		b.SetWrapMode(gp::WrapModeTileFlipXY);
		g_.FillRectangle(&b, x, y, w, h);
	}

	void fill_rect_hgradient(float x, float y, float w, float h, Color left, Color right) override
	{
		gp::LinearGradientBrush b(gp::PointF(x - 0.5f, 0), gp::PointF(x + w + 0.5f, 0), col(left), col(right));
		b.SetWrapMode(gp::WrapModeTileFlipXY);
		g_.FillRectangle(&b, x, y, w, h);
	}

	void fill_round_rect(float x, float y, float w, float h, float r, Color c) override
	{
		gp::GraphicsPath p;
		round_rect(p, x, y, w, h, r);
		gp::SolidBrush b(col(c));
		g_.FillPath(&b, &p);
	}

	void fill_round_rect_hgradient(float x, float y, float w, float h, float r, Color left, Color right) override
	{
		gp::GraphicsPath p;
		round_rect(p, x, y, w, h, r);
		gp::LinearGradientBrush b(gp::PointF(x - 0.5f, 0), gp::PointF(x + w + 0.5f, 0), col(left), col(right));
		b.SetWrapMode(gp::WrapModeTileFlipXY);
		g_.FillPath(&b, &p);
	}

	void stroke_round_rect(float x, float y, float w, float h, float r, float width, Color c) override
	{
		gp::GraphicsPath p;
		round_rect(p, x, y, w, h, r);
		gp::Pen pen(col(c), width);
		g_.DrawPath(&pen, &p);
	}

	void fill_circle(float cx, float cy, float r, Color c) override
	{
		gp::SolidBrush b(col(c));
		g_.FillEllipse(&b, cx - r, cy - r, 2 * r, 2 * r);
	}

	void fill_circle_radial(float cx, float cy, float r, float fx, float fy, Color inner, Color outer) override
	{
		gp::GraphicsPath p;
		p.AddEllipse(cx - r, cy - r, 2 * r, 2 * r);
		gp::PathGradientBrush b(&p);
		b.SetCenterPoint(gp::PointF(fx, fy));
		b.SetCenterColor(col(inner));
		gp::Color surround = col(outer);
		INT count = 1;
		b.SetSurroundColors(&surround, &count);
		g_.FillPath(&b, &p);
	}

	void stroke_circle(float cx, float cy, float r, float width, Color c) override
	{
		gp::Pen pen(col(c), width);
		g_.DrawEllipse(&pen, cx - r, cy - r, 2 * r, 2 * r);
	}

	void stroke_arc(float cx, float cy, float r, float a0, float a1, float width, Color c) override
	{
		gp::Pen pen(col(c), width);
		pen.SetStartCap(gp::LineCapRound);
		pen.SetEndCap(gp::LineCapRound);
		const float k = 57.29577951f;
		g_.DrawArc(&pen, cx - r, cy - r, 2 * r, 2 * r, (a0 * k) - 90.0f, (a1 - a0) * k);
	}

	void line(float x0, float y0, float x1, float y1, float width, Color c) override
	{
		gp::Pen pen(col(c), width);
		pen.SetStartCap(gp::LineCapRound);
		pen.SetEndCap(gp::LineCapRound);
		g_.DrawLine(&pen, x0, y0, x1, y1);
	}

	float text_width(const char *utf8, const Font &f) override
	{
		wchar_t w[128];
		widen(utf8, w, 128);
		FontEntry &fe = font(f);
		gp::StringFormat fmt(gp::StringFormat::GenericTypographic());
		fmt.SetFormatFlags(fmt.GetFormatFlags() | gp::StringFormatFlagsMeasureTrailingSpaces);
		gp::RectF box;
		g_.MeasureString(w, -1, fe.font, gp::PointF(0, 0), &fmt, &box);
		return box.Width;
	}

	void text(float x, float baseline, const char *utf8, const Font &f, Color c) override
	{
		wchar_t w[128];
		widen(utf8, w, 128);
		FontEntry &fe = font(f);
		gp::SolidBrush b(col(c));
		g_.DrawString(w, -1, fe.font, gp::PointF(x, baseline - fe.ascent), gp::StringFormat::GenericTypographic(),
			      &b);
	}

private:
	struct FontEntry {
		FontFace face;
		FontWeight weight;
		float size;
		gp::FontFamily *family;
		gp::Font *font;
		float ascent;
	};

	static gp::Color col(Color c) { return gp::Color(c.a, c.r, c.g, c.b); }

	static void widen(const char *s, wchar_t *out, size_t cap)
	{
		size_t i = 0;
		for (; s[i] && i + 1 < cap; i++)
			out[i] = (wchar_t)(unsigned char)s[i]; /* ASCII UI strings */
		out[i] = 0;
	}

	static void round_rect(gp::GraphicsPath &p, float x, float y, float w, float h, float r)
	{
		r = std::min(r, std::min(w, h) / 2);
		const float d = 2 * r;
		if (d <= 0.01f) {
			p.AddRectangle(gp::RectF(x, y, w, h));
			return;
		}
		p.AddArc(x, y, d, d, 180, 90);
		p.AddArc(x + w - d, y, d, d, 270, 90);
		p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
		p.AddArc(x, y + h - d, d, d, 90, 90);
		p.CloseFigure();
	}

	FontEntry &font(const Font &f)
	{
		for (auto &e : fonts_)
			if (e.face == f.face && e.weight == f.weight && e.size == f.size)
				return e;

		const wchar_t *name = f.face == FontFace::Mono ? L"Consolas"
							       : (f.weight == FontWeight::Light ? L"Segoe UI Light" : L"Segoe UI");
		gp::FontFamily *fam = new gp::FontFamily(name);
		if (fam->GetLastStatus() != gp::Ok) {
			delete fam;
			fam = f.face == FontFace::Mono ? gp::FontFamily::GenericMonospace()->Clone()
						       : gp::FontFamily::GenericSansSerif()->Clone();
		}
		const INT style = f.weight == FontWeight::Bold ? gp::FontStyleBold : gp::FontStyleRegular;
		gp::Font *font = new gp::Font(fam, f.size, style, gp::UnitPixel);
		const float ascent = f.size * (float)fam->GetCellAscent(style) / (float)fam->GetEmHeight(style);
		fonts_.push_back({f.face, f.weight, f.size, fam, font, ascent});
		return fonts_.back();
	}

	gp::Graphics &g_;
	std::vector<FontEntry> fonts_;
};

/* ---- window --------------------------------------------------------- */

static const wchar_t *kClassName = L"P1LimiterEditorWindow";
static int g_refs = 0;
static ULONG_PTR g_gdiplus_token = 0;

static HINSTANCE module_instance()
{
	HMODULE mod = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			   reinterpret_cast<LPCWSTR>(&module_instance), &mod);
	return mod;
}

struct Editor::Impl {
	EditorHost *plugin;
	View view;
	HWND hwnd = nullptr;
	double scale = View::kBaseScale;
	int width = 0, height = 0;
	bool acquired = false;

	explicit Impl(EditorHost *p) : plugin(p), view(p) {}

	static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
	LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
	void paint(HDC dc);
	float dx(LPARAM lp) const { return (float)(GET_X_LPARAM(lp) / scale); }
	float dy(LPARAM lp) const { return (float)(GET_Y_LPARAM(lp) / scale); }
};

static int mods_of(WPARAM wp)
{
	int m = 0;
	if (wp & MK_SHIFT)
		m |= kModShift;
	if (wp & MK_CONTROL)
		m |= kModCtrl;
	return m;
}

Editor::Editor(EditorHost *plugin) : plugin_(plugin)
{
	impl_ = new Impl(plugin);
	HDC sdc = GetDC(nullptr);
	int dpi = sdc ? GetDeviceCaps(sdc, LOGPIXELSX) : 96;
	if (sdc)
		ReleaseDC(nullptr, sdc);
	if (dpi < 96)
		dpi = 96;
	impl_->scale = View::kBaseScale * dpi / 96.0;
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
	if (impl_->hwnd)
		return true;
	if (!parent)
		return false;

	HINSTANCE inst = module_instance();
	if (g_refs == 0) {
		gp::GdiplusStartupInput in;
		if (gp::GdiplusStartup(&g_gdiplus_token, &in, nullptr) != gp::Ok)
			return false;
		WNDCLASSEXW wc = {};
		wc.cbSize = sizeof(wc);
		wc.style = CS_DBLCLKS;
		wc.lpfnWndProc = Impl::proc;
		wc.hInstance = inst;
		wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
		wc.lpszClassName = kClassName;
		if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
			gp::GdiplusShutdown(g_gdiplus_token);
			return false;
		}
	}
	g_refs++;
	impl_->acquired = true;

	impl_->hwnd = CreateWindowExW(0, kClassName, L"P1 LIMITER", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0,
				      impl_->width, impl_->height, static_cast<HWND>(parent), nullptr, inst, impl_);
	if (!impl_->hwnd) {
		close();
		return false;
	}
	SetTimer(impl_->hwnd, 1, 33, nullptr);
	return true;
}

void Editor::close()
{
	if (impl_->hwnd) {
		HWND h = impl_->hwnd;
		impl_->hwnd = nullptr;
		KillTimer(h, 1);
		SetWindowLongPtrW(h, GWLP_USERDATA, 0);
		DestroyWindow(h);
	}
	if (impl_->view.dragging() >= 0)
		impl_->view.mouse_up(0, 0, 0);
	if (impl_->acquired) {
		impl_->acquired = false;
		if (--g_refs == 0) {
			UnregisterClassW(kClassName, module_instance());
			gp::GdiplusShutdown(g_gdiplus_token);
		}
	}
}

void Editor::idle()
{
}

LRESULT CALLBACK Editor::Impl::proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_NCCREATE) {
		auto cs = reinterpret_cast<CREATESTRUCTW *>(lp);
		SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
	}
	Impl *self = reinterpret_cast<Impl *>(GetWindowLongPtrW(h, GWLP_USERDATA));
	if (!self)
		return DefWindowProcW(h, msg, wp, lp);
	if (msg == WM_NCDESTROY) {
		/* host destroyed the parent before effEditClose */
		SetWindowLongPtrW(h, GWLP_USERDATA, 0);
		self->hwnd = nullptr;
		return DefWindowProcW(h, msg, wp, lp);
	}
	if (!self->hwnd)
		self->hwnd = h;
	return self->handle(msg, wp, lp);
}

void Editor::Impl::paint(HDC dc)
{
	gp::Graphics g(dc);
	g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
	g.SetPixelOffsetMode(gp::PixelOffsetModeHalf);
	g.SetTextRenderingHint(gp::TextRenderingHintAntiAlias);
	g.ScaleTransform((gp::REAL)scale, (gp::REAL)scale);
	GdiplusCanvas canvas(g);
	view.paint(canvas);
}

LRESULT Editor::Impl::handle(UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_ERASEBKGND:
		return 1;

	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(hwnd, &ps);
		HDC mem = CreateCompatibleDC(dc);
		HBITMAP bmp = CreateCompatibleBitmap(dc, width, height);
		HGDIOBJ old = SelectObject(mem, bmp);
		paint(mem);
		BitBlt(dc, 0, 0, width, height, mem, 0, 0, SRCCOPY);
		SelectObject(mem, old);
		DeleteObject(bmp);
		DeleteDC(mem);
		EndPaint(hwnd, &ps);
		return 0;
	}

	case WM_PRINTCLIENT:
		paint(reinterpret_cast<HDC>(wp));
		return 0;

	case WM_TIMER: {
		float in_peak, out_peak, min_gain;
		plugin->take_meters(in_peak, out_peak, min_gain);
		view.update_meters(min_gain);
		InvalidateRect(hwnd, nullptr, FALSE);
		return 0;
	}

	case WM_LBUTTONDOWN:
	case WM_LBUTTONDBLCLK:
		SetFocus(hwnd);
		if (view.mouse_down(dx(lp), dy(lp), mods_of(wp), msg == WM_LBUTTONDBLCLK)) {
			if (view.dragging() >= 0)
				SetCapture(hwnd);
			InvalidateRect(hwnd, nullptr, FALSE);
		}
		return 0;

	case WM_MOUSEMOVE:
		if (view.mouse_move(dx(lp), dy(lp), mods_of(wp)))
			InvalidateRect(hwnd, nullptr, FALSE);
		return 0;

	case WM_LBUTTONUP:
		if (view.mouse_up(dx(lp), dy(lp), mods_of(wp))) {
			ReleaseCapture();
			InvalidateRect(hwnd, nullptr, FALSE);
		}
		return 0;

	case WM_CAPTURECHANGED:
		if (reinterpret_cast<HWND>(lp) != hwnd && view.dragging() >= 0) {
			view.mouse_up(0, 0, 0);
			InvalidateRect(hwnd, nullptr, FALSE);
		}
		return 0;

	case WM_MOUSEWHEEL: {
		POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
		ScreenToClient(hwnd, &pt);
		const float notches = GET_WHEEL_DELTA_WPARAM(wp) / (float)WHEEL_DELTA;
		if (view.wheel((float)(pt.x / scale), (float)(pt.y / scale), notches,
			       mods_of(GET_KEYSTATE_WPARAM(wp))))
			InvalidateRect(hwnd, nullptr, FALSE);
		return 0;
	}

	default:
		break;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace p1

#endif /* _WIN32 */
