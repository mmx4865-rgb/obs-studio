/*
 * Renders the real editor view (src/p1_view.cpp) to a PNG with the Cairo
 * backend: the same paint code the Linux editor window runs.
 *
 * usage: render_preview out.png [scale] [gr_db] [auto 0/1] [thr_db] [ceil_db] [rel_ms]
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "../src/p1_canvas_cairo.h"
#include "../src/p1_params.h"
#include "../src/p1_view.h"

#include <cstdio>
#include <cstdlib>

using namespace p1;

struct FakeHost : ViewHost {
	float v[kNumParams];
	FakeHost()
	{
		for (int i = 0; i < kNumParams; i++)
			v[i] = param_default(i);
	}
	float get_param(int id) const override { return v[id]; }
	void begin_edit(int) override {}
	void set_param_from_gui(int id, float n) override { v[id] = n; }
	void end_edit(int) override {}
};

int main(int argc, char **argv)
{
	if (argc < 2) {
		std::fprintf(stderr, "usage: %s out.png [scale] [gr_db] [auto] [thr] [ceil] [rel]\n", argv[0]);
		return 2;
	}
	const double scale = argc > 2 ? std::atof(argv[2]) : 1.0;
	FakeHost host;
	View view(&host);
	view.set_gr_db(argc > 3 ? (float)std::atof(argv[3]) : 4.9f);
	if (argc > 4)
		host.v[kParamAutoRelease] = std::atoi(argv[4]) ? 1.0f : 0.0f;
	if (argc > 5)
		host.v[kParamThreshold] = plain_to_param(kParamThreshold, std::atof(argv[5]));
	if (argc > 6)
		host.v[kParamCeiling] = plain_to_param(kParamCeiling, std::atof(argv[6]));
	if (argc > 7)
		host.v[kParamRelease] = plain_to_param(kParamRelease, std::atof(argv[7]));

	const int w = (int)(View::kDesignW * scale + 0.5), h = (int)(View::kDesignH * scale + 0.5);
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, scale, scale);
	CairoCanvas canvas(cr);
	view.paint(canvas);
	cairo_destroy(cr);
	const cairo_status_t st = cairo_surface_write_to_png(s, argv[1]);
	cairo_surface_destroy(s);
	if (st != CAIRO_STATUS_SUCCESS) {
		std::fprintf(stderr, "write failed: %s\n", cairo_status_to_string(st));
		return 1;
	}
	std::printf("wrote %s (%dx%d)\n", argv[1], w, h);
	return 0;
}
