/*
 * ClearMax - free brickwall limiter / loudness maximizer
 * Copyright (C) 2026 ClearMax contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Native Win32 / GDI editor. No external GUI toolkit.
 *
 * Controls:
 *   drag up/down        change value  (Shift = fine)
 *   mouse wheel         step          (Shift = fine)
 *   double / Ctrl-click reset to default
 */

#include "clearmax_editor.h"

#if CLEARMAX_HAS_EDITOR

#include "clearmax_plugin.h"

#include <windowsx.h>
#include <cmath>
#include <cstdio>

namespace clearmax {

/* ---- layout (logical pixels at 96 DPI) ------------------------------- */

static const int kWidth = 520;
static const int kHeight = 290;

static const int kTrackTop = 74;
static const int kTrackBottom = 224;
static const double kMeterMinDb = -40.0;
static const double kGrMaxDb = 20.0;

struct Column {
	int id; /* parameter id, or -1 for meters */
	int x, w;
};

enum { kMeterIn = 100, kMeterGr, kMeterOut };

static const Column kColumns[] = {
	{kMeterIn, 26, 22},          {kParamThreshold, 80, 60}, {kMeterGr, 166, 22},
	{kParamCeiling, 214, 60},    {kMeterOut, 300, 22},      {kParamRelease, 360, 60},
	{kParamLookahead, 440, 60},
};

static const RECT kToggleRect = {360, 252, 500, 278};

/* ---- colours ---------------------------------------------------------- */

static const COLORREF kBg = RGB(22, 24, 28);
static const COLORREF kHeader = RGB(32, 35, 41);
static const COLORREF kGroove = RGB(12, 13, 16);
static const COLORREF kGrid = RGB(48, 52, 60);
static const COLORREF kText = RGB(222, 226, 232);
static const COLORREF kDim = RGB(128, 134, 144);
static const COLORREF kAccent = RGB(0, 190, 168);
static const COLORREF kAccentDark = RGB(0, 92, 82);
static const COLORREF kAmber = RGB(242, 152, 40);
static const COLORREF kRed = RGB(230, 64, 60);

/* ---- window class (ref counted so it is gone before the DLL unloads) -- */

static const wchar_t *kClassName = L"ClearMaxEditorWindow";
static int g_class_refs = 0;

static HINSTANCE module_instance()
{
	HMODULE mod = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			   reinterpret_cast<LPCWSTR>(&module_instance), &mod);
	return mod;
}

/* ---- helpers ---------------------------------------------------------- */

static void fill(HDC dc, int l, int t, int r, int b, COLORREF c)
{
	RECT rc = {l, t, r, b};
	HBRUSH br = CreateSolidBrush(c);
	FillRect(dc, &rc, br);
	DeleteObject(br);
}

static void text(HDC dc, HFONT font, COLORREF c, int l, int t, int r, int b, const char *s,
		 UINT fmt = DT_CENTER | DT_VCENTER | DT_SINGLELINE)
{
	RECT rc = {l, t, r, b};
	HGDIOBJ old = SelectObject(dc, font);
	SetTextColor(dc, c);
	SetBkMode(dc, TRANSPARENT);
	DrawTextA(dc, s, -1, &rc, fmt | DT_NOPREFIX);
	SelectObject(dc, old);
}

static double db_to_pos(double db)
{
	double v = (db - kMeterMinDb) / (0.0 - kMeterMinDb);
	return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
}

/* ---- Editor ----------------------------------------------------------- */

Editor::Editor(Plugin *plugin) : plugin_(plugin)
{
	HDC sdc = GetDC(nullptr);
	int dpi = sdc ? GetDeviceCaps(sdc, LOGPIXELSX) : 96;
	if (sdc)
		ReleaseDC(nullptr, sdc);
	if (dpi < 96)
		dpi = 96;
	scale_ = dpi / 96.0;

	rect_.top = 0;
	rect_.left = 0;
	rect_.right = (short)S(kWidth);
	rect_.bottom = (short)S(kHeight);
}

Editor::~Editor()
{
	close();
}

bool Editor::open(void *parent)
{
	if (hwnd_)
		return true;
	if (!parent)
		return false;

	HINSTANCE inst = module_instance();

	if (g_class_refs == 0) {
		WNDCLASSEXW wc = {};
		wc.cbSize = sizeof(wc);
		wc.style = CS_DBLCLKS;
		wc.lpfnWndProc = wnd_proc;
		wc.hInstance = inst;
		wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
		wc.lpszClassName = kClassName;
		if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
			return false;
	}
	g_class_refs++;

	auto make_font = [this](int px, int weight) {
		return CreateFontW(-S(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
				   CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
	};
	font_title_ = make_font(19, FW_BOLD);
	font_label_ = make_font(12, FW_SEMIBOLD);
	font_value_ = make_font(14, FW_BOLD);
	font_small_ = make_font(11, FW_NORMAL);

	hwnd_ = CreateWindowExW(0, kClassName, L"ClearMax", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, S(kWidth),
				S(kHeight), static_cast<HWND>(parent), nullptr, inst, this);
	if (!hwnd_) {
		close();
		return false;
	}

	SetTimer(hwnd_, 1, 33, nullptr);
	return true;
}

void Editor::close()
{
	bool had_resources = font_title_ != nullptr;

	if (hwnd_) {
		KillTimer(hwnd_, 1);
		HWND h = hwnd_;
		hwnd_ = nullptr;
		SetWindowLongPtrW(h, GWLP_USERDATA, 0);
		DestroyWindow(h);
	}

	if (drag_id_ >= 0) {
		plugin_->end_edit(drag_id_);
		drag_id_ = -1;
	}

	HFONT *fonts[] = {&font_title_, &font_label_, &font_value_, &font_small_};
	for (HFONT *f : fonts) {
		if (*f)
			DeleteObject(*f);
		*f = nullptr;
	}

	if (had_resources && g_class_refs > 0 && --g_class_refs == 0)
		UnregisterClassW(kClassName, module_instance());
}

LRESULT CALLBACK Editor::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_NCCREATE) {
		auto cs = reinterpret_cast<CREATESTRUCTW *>(lp);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
	}

	Editor *ed = reinterpret_cast<Editor *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
	if (!ed)
		return DefWindowProcW(hwnd, msg, wp, lp);

	if (msg == WM_NCDESTROY) {
		/* the host destroyed our parent before effEditClose */
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
		ed->hwnd_ = nullptr;
		return DefWindowProcW(hwnd, msg, wp, lp);
	}

	if (!ed->hwnd_)
		ed->hwnd_ = hwnd; /* messages sent during CreateWindowEx */
	return ed->handle(msg, wp, lp);
}

int Editor::hit_test(int x, int y) const
{
	for (const Column &c : kColumns) {
		if (c.id >= kNumParams)
			continue;
		if (x >= S(c.x - 6) && x < S(c.x + c.w + 6) && y >= S(kTrackTop - 24) && y < S(kTrackBottom + 26))
			return c.id;
	}
	if (x >= S(kToggleRect.left) && x < S(kToggleRect.right) && y >= S(kToggleRect.top) &&
	    y < S(kToggleRect.bottom))
		return kParamAutoRelease;
	return -1;
}

void Editor::set_value(int id, float v)
{
	if (v < 0.0f)
		v = 0.0f;
	if (v > 1.0f)
		v = 1.0f;
	plugin_->set_param_from_gui(id, v);
	if (hwnd_)
		InvalidateRect(hwnd_, nullptr, FALSE);
}

void Editor::on_timer()
{
	float in_peak, out_peak, min_gain;
	plugin_->take_meters(in_peak, out_peak, min_gain);

	const double fall = 1.2; /* dB per tick (~36 dB/s) */
	double in_db = lin_to_db(in_peak);
	double out_db = lin_to_db(out_peak);
	double gr_db = -lin_to_db(min_gain);

	disp_in_db_ = in_db > disp_in_db_ - fall ? in_db : disp_in_db_ - fall;
	disp_out_db_ = out_db > disp_out_db_ - fall ? out_db : disp_out_db_ - fall;
	disp_gr_db_ = gr_db > disp_gr_db_ - fall ? gr_db : disp_gr_db_ - fall;
	if (disp_gr_db_ < 0.0)
		disp_gr_db_ = 0.0;

	if (out_db >= hold_out_db_) {
		hold_out_db_ = out_db;
		hold_out_ticks_ = 45;
	} else if (--hold_out_ticks_ <= 0) {
		hold_out_db_ = disp_out_db_;
	}

	if (hwnd_)
		InvalidateRect(hwnd_, nullptr, FALSE);
}

LRESULT Editor::handle(UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_ERASEBKGND:
		return 1;

	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(hwnd_, &ps);
		const int w = S(kWidth), h = S(kHeight);
		HDC mem = CreateCompatibleDC(dc);
		HBITMAP bmp = CreateCompatibleBitmap(dc, w, h);
		HGDIOBJ old = SelectObject(mem, bmp);
		paint(mem);
		BitBlt(dc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
		SelectObject(mem, old);
		DeleteObject(bmp);
		DeleteDC(mem);
		EndPaint(hwnd_, &ps);
		return 0;
	}

	case WM_PRINTCLIENT:
		paint(reinterpret_cast<HDC>(wp));
		return 0;

	case WM_TIMER:
		on_timer();
		return 0;

	case WM_LBUTTONDOWN:
	case WM_LBUTTONDBLCLK: {
		int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
		int id = hit_test(x, y);
		if (id < 0)
			return 0;
		SetFocus(hwnd_);

		if (id == kParamAutoRelease) {
			plugin_->begin_edit(id);
			set_value(id, plugin_->get_param(id) >= 0.5f ? 0.0f : 1.0f);
			plugin_->end_edit(id);
			return 0;
		}

		if (msg == WM_LBUTTONDBLCLK || (wp & MK_CONTROL)) {
			plugin_->begin_edit(id);
			set_value(id, param_default(id));
			plugin_->end_edit(id);
			return 0;
		}

		drag_id_ = id;
		drag_start_y_ = y;
		drag_start_val_ = plugin_->get_param(id);
		plugin_->begin_edit(id);
		SetCapture(hwnd_);
		return 0;
	}

	case WM_MOUSEMOVE:
		if (drag_id_ >= 0) {
			int y = GET_Y_LPARAM(lp);
			double range = S(kTrackBottom - kTrackTop);
			double sens = (wp & MK_SHIFT) ? 0.1 : 1.0;
			set_value(drag_id_, (float)(drag_start_val_ + (drag_start_y_ - y) / range * sens));
		}
		return 0;

	case WM_LBUTTONUP:
		if (drag_id_ >= 0) {
			int id = drag_id_;
			drag_id_ = -1;
			ReleaseCapture();
			plugin_->end_edit(id);
		}
		return 0;

	case WM_CAPTURECHANGED:
		if (drag_id_ >= 0 && reinterpret_cast<HWND>(lp) != hwnd_) {
			int id = drag_id_;
			drag_id_ = -1;
			plugin_->end_edit(id);
		}
		return 0;

	case WM_MOUSEWHEEL: {
		POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
		ScreenToClient(hwnd_, &pt);
		int id = hit_test(pt.x, pt.y);
		if (id < 0 || id == kParamAutoRelease)
			return 0;
		double notches = GET_WHEEL_DELTA_WPARAM(wp) / (double)WHEEL_DELTA;
		double step = (id == kParamLookahead) ? 0.01 : (1.0 / 60.0);
		if (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT)
			step /= 5.0;
		plugin_->begin_edit(id);
		set_value(id, (float)(plugin_->get_param(id) + notches * step));
		plugin_->end_edit(id);
		return 0;
	}

	default:
		break;
	}
	return DefWindowProcW(hwnd_, msg, wp, lp);
}

void Editor::paint(HDC dc)
{
	const int W = S(kWidth), H = S(kHeight);
	char buf[64];

	fill(dc, 0, 0, W, H, kBg);

	/* header */
	fill(dc, 0, 0, W, S(40), kHeader);
	fill(dc, 0, S(40), W, S(42), kAccent);
	text(dc, font_title_, kText, S(16), 0, S(200), S(40), "ClearMax", DT_LEFT | DT_VCENTER | DT_SINGLELINE);
	text(dc, font_small_, kDim, S(112), 0, S(360), S(40), "Brickwall Limiter / Maximizer",
	     DT_LEFT | DT_VCENTER | DT_SINGLELINE);
	text(dc, font_small_, kDim, S(380), 0, S(kWidth - 16), S(40), "v" CLEARMAX_VERSION_STR,
	     DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

	const int top = S(kTrackTop), bottom = S(kTrackBottom), track_h = bottom - top;

	for (const Column &c : kColumns) {
		const int l = S(c.x), r = S(c.x + c.w);

		if (c.id >= kNumParams) {
			/* ---- meters ---- */
			const char *label = c.id == kMeterIn ? "IN" : (c.id == kMeterOut ? "OUT" : "GR");
			text(dc, font_label_, kDim, l - S(14), S(50), r + S(14), S(68), label);
			fill(dc, l, top, r, bottom, kGroove);

			if (c.id == kMeterGr) {
				double v = disp_gr_db_ / kGrMaxDb;
				if (v > 1.0)
					v = 1.0;
				int hgt = (int)(v * track_h);
				if (hgt > 0)
					fill(dc, l + S(2), top, r - S(2), top + hgt, kAmber);
				for (int db = 0; db <= (int)kGrMaxDb; db += 5) {
					int y = top + (int)(db / kGrMaxDb * track_h);
					fill(dc, r + S(2), y, r + S(5), y + 1, kGrid);
				}
				snprintf(buf, sizeof(buf), "-%.1f", disp_gr_db_);
			} else {
				double db = c.id == kMeterIn ? disp_in_db_ : disp_out_db_;
				int hgt = (int)(db_to_pos(db) * track_h);
				if (hgt > 0) {
					COLORREF col = kAccent;
					if (c.id == kMeterIn && db > param_to_plain(kParamThreshold,
										    plugin_->get_param(kParamThreshold)))
						col = kAmber;
					fill(dc, l + S(2), bottom - hgt, r - S(2), bottom, col);
				}
				if (c.id == kMeterOut && hold_out_db_ > kMeterMinDb) {
					int y = bottom - (int)(db_to_pos(hold_out_db_) * track_h);
					fill(dc, l + S(2), y, r - S(2), y + S(2), kText);
				}
				for (int t = 0; t >= (int)kMeterMinDb; t -= 6) {
					int y = bottom - (int)(db_to_pos(t) * track_h);
					fill(dc, r + S(2), y, r + S(5), y + 1, kGrid);
				}
				if (db <= -99.0)
					snprintf(buf, sizeof(buf), "-inf");
				else
					snprintf(buf, sizeof(buf), "%.1f", db);
			}
			text(dc, font_small_, kDim, l - S(16), S(230), r + S(16), S(246), buf);
			continue;
		}

		/* ---- sliders ---- */
		const float v = plugin_->get_param(c.id);
		text(dc, font_label_, kText, l - S(10), S(50), r + S(10), S(68), param_long_name(c.id));

		const int cx = (l + r) / 2;
		fill(dc, cx - S(4), top, cx + S(4), bottom, kGroove);

		int y = bottom - (int)(v * track_h);
		fill(dc, cx - S(4), y, cx + S(4), bottom, (c.id == kParamThreshold) ? kAmber : kAccentDark);

		/* thumb */
		fill(dc, l + S(4), y - S(6), r - S(4), y + S(6), kText);
		fill(dc, l + S(8), y - 1, r - S(8), y + 1, kBg);

		char val[32];
		param_display(c.id, v, val, sizeof(val));
		snprintf(buf, sizeof(buf), "%s %s", val, param_unit(c.id));
		text(dc, font_value_, (c.id == drag_id_) ? kAccent : kText, l - S(14), S(230), r + S(14), S(248),
		     buf);
	}

	/* auto release toggle */
	{
		const bool on = plugin_->get_param(kParamAutoRelease) >= 0.5f;
		const int l = S(kToggleRect.left), t = S(kToggleRect.top), r = S(kToggleRect.right),
			  b = S(kToggleRect.bottom);
		fill(dc, l, t, r, b, on ? kAccent : kGroove);
		fill(dc, l + 1, t + 1, r - 1, b - 1, on ? kAccentDark : kHeader);
		text(dc, font_label_, on ? kText : kDim, l, t, r, b, on ? "AUTO RELEASE: ON" : "AUTO RELEASE: OFF");
	}

	/* footer info */
	{
		const double look = param_to_plain(kParamLookahead, plugin_->get_param(kParamLookahead));
		const double thr = param_to_plain(kParamThreshold, plugin_->get_param(kParamThreshold));
		snprintf(buf, sizeof(buf), "Gain +%.1f dB    Latency %.1f ms", -thr, look);
		text(dc, font_small_, kDim, S(26), S(252), S(340), S(278), buf, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
	}
}

} // namespace clearmax

#endif /* CLEARMAX_HAS_EDITOR */
