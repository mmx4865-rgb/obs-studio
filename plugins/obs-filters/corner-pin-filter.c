/* Corner pin: each corner of the source can be moved on its own; the picture is warped in
 * perspective to fill the new four-sided shape (StudioPulse). */
#include <obs-module.h>
#include <graphics/vec2.h>
#include <graphics/vec3.h>
#include <util/threading.h>
#include <math.h>
#include <string.h>

#define S_TL_X "tl_x"
#define S_TL_Y "tl_y"
#define S_TR_X "tr_x"
#define S_TR_Y "tr_y"
#define S_BR_X "br_x"
#define S_BR_Y "br_y"
#define S_BL_X "bl_x"
#define S_BL_Y "bl_y"

struct corner_pin {
	obs_source_t *context;
	gs_effect_t *effect;
	gs_eparam_t *param_row[3];
	gs_eparam_t *param_multiplier;

	/* corners in 0..1 of the source size (moved by the settings): top-left, top-right,
	 * bottom-right, bottom-left */
	double x[4], y[4];
	/* output position -> source position */
	float inv[3][3];
	bool identity; /* corners where they belong: drawn unchanged */
	bool valid;    /* shape can be drawn (not folded or collapsed) */

	/* update (UI thread) publishes inv/identity/valid under this; render copies them out */
	pthread_mutex_t lock;
};

static const char *corner_pin_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("CornerPinFilter");
}

/* Unit square (u, v) -> the four corners (Heckbert's square-to-quad mapping), inverted. */
static bool compute_matrix(struct corner_pin *f)
{
	const double *x = f->x, *y = f->y;
	double a, b, c, d, e, g, h, i = 1.0, ff;
	const double dx1 = x[1] - x[2], dx2 = x[3] - x[2], dx3 = x[0] - x[1] + x[2] - x[3];
	const double dy1 = y[1] - y[2], dy2 = y[3] - y[2], dy3 = y[0] - y[1] + y[2] - y[3];

	if (fabs(dx3) < 1e-12 && fabs(dy3) < 1e-12) {
		/* a parallelogram: no perspective */
		a = x[1] - x[0];
		b = x[3] - x[0];
		c = x[0];
		d = y[1] - y[0];
		e = y[3] - y[0];
		ff = y[0];
		g = h = 0.0;
	} else {
		const double det = dx1 * dy2 - dx2 * dy1;
		if (fabs(det) < 1e-12)
			return false;
		g = (dx3 * dy2 - dx2 * dy3) / det;
		h = (dx1 * dy3 - dx3 * dy1) / det;
		a = x[1] - x[0] + g * x[1];
		b = x[3] - x[0] + h * x[3];
		c = x[0];
		d = y[1] - y[0] + g * y[1];
		e = y[3] - y[0] + h * y[3];
		ff = y[0];
	}

	/* M = [a b c; d e f; g h i]  maps (u, v, 1) -> (x w, y w, w); invert it */
	const double A = e * i - ff * h, B = -(d * i - ff * g), C = d * h - e * g;
	const double det = a * A + b * B + c * C;
	if (fabs(det) < 1e-12)
		return false;
	const double m[3][3] = {
		{A, -(b * i - c * h), b * ff - c * e},
		{B, a * i - c * g, -(a * ff - c * d)},
		{C, -(a * h - b * g), a * e - b * d},
	};
	for (int r = 0; r < 3; r++)
		for (int k = 0; k < 3; k++)
			f->inv[r][k] = (float)(m[r][k] / det);

	/* every corner must map back in front (w > 0), or the shape is folded over */
	for (int n = 0; n < 4; n++) {
		const double w = f->inv[2][0] * x[n] + f->inv[2][1] * y[n] + f->inv[2][2];
		if (w <= 0.0)
			return false;
	}
	return true;
}

static void corner_pin_update(void *data, obs_data_t *settings)
{
	struct corner_pin *f = data;
	static const double base_x[4] = {0.0, 1.0, 1.0, 0.0};
	static const double base_y[4] = {0.0, 0.0, 1.0, 1.0};
	const char *keys_x[4] = {S_TL_X, S_TR_X, S_BR_X, S_BL_X};
	const char *keys_y[4] = {S_TL_Y, S_TR_Y, S_BR_Y, S_BL_Y};

	/* computed on a copy: the render thread must never see a half-written matrix */
	struct corner_pin t;
	t.identity = true;
	for (int n = 0; n < 4; n++) {
		const double ox = obs_data_get_double(settings, keys_x[n]) / 100.0;
		const double oy = obs_data_get_double(settings, keys_y[n]) / 100.0;
		t.x[n] = base_x[n] + ox;
		t.y[n] = base_y[n] + oy;
		if (ox != 0.0 || oy != 0.0)
			t.identity = false;
	}
	memset(t.inv, 0, sizeof(t.inv));
	t.valid = t.identity || compute_matrix(&t);

	pthread_mutex_lock(&f->lock);
	memcpy(f->x, t.x, sizeof(f->x));
	memcpy(f->y, t.y, sizeof(f->y));
	memcpy(f->inv, t.inv, sizeof(f->inv));
	f->identity = t.identity;
	f->valid = t.valid;
	pthread_mutex_unlock(&f->lock);
}

static void *corner_pin_create(obs_data_t *settings, obs_source_t *context)
{
	struct corner_pin *f = bzalloc(sizeof(*f));
	f->context = context;
	pthread_mutex_init(&f->lock, NULL);

	char *path = obs_module_file("corner_pin_filter.effect");
	obs_enter_graphics();
	f->effect = gs_effect_create_from_file(path, NULL);
	obs_leave_graphics();
	bfree(path);
	if (!f->effect) {
		pthread_mutex_destroy(&f->lock);
		bfree(f);
		return NULL;
	}
	f->param_row[0] = gs_effect_get_param_by_name(f->effect, "row0");
	f->param_row[1] = gs_effect_get_param_by_name(f->effect, "row1");
	f->param_row[2] = gs_effect_get_param_by_name(f->effect, "row2");
	f->param_multiplier = gs_effect_get_param_by_name(f->effect, "multiplier");

	obs_source_update(context, settings);
	return f;
}

static void corner_pin_destroy(void *data)
{
	struct corner_pin *f = data;
	obs_enter_graphics();
	gs_effect_destroy(f->effect);
	obs_leave_graphics();
	pthread_mutex_destroy(&f->lock);
	bfree(f);
}

static const char *tech_and_multiplier(enum gs_color_space current, enum gs_color_space source, float *multiplier)
{
	*multiplier = 1.f;
	switch (source) {
	case GS_CS_SRGB:
	case GS_CS_SRGB_16F:
		if (current == GS_CS_709_SCRGB) {
			*multiplier = obs_get_video_sdr_white_level() / 80.0f;
			return "DrawMultiply";
		}
		break;
	case GS_CS_709_EXTENDED:
		if (current == GS_CS_SRGB || current == GS_CS_SRGB_16F)
			return "DrawTonemap";
		if (current == GS_CS_709_SCRGB) {
			*multiplier = obs_get_video_sdr_white_level() / 80.0f;
			return "DrawMultiply";
		}
		break;
	case GS_CS_709_SCRGB:
		if (current == GS_CS_SRGB || current == GS_CS_SRGB_16F) {
			*multiplier = 80.0f / obs_get_video_sdr_white_level();
			return "DrawMultiplyTonemap";
		}
		if (current == GS_CS_709_EXTENDED) {
			*multiplier = 80.0f / obs_get_video_sdr_white_level();
			return "DrawMultiply";
		}
		break;
	}
	return "Draw";
}

static void corner_pin_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct corner_pin *f = data;
	obs_source_t *target = obs_filter_get_target(f->context);
	const uint32_t w = obs_source_get_base_width(target);
	const uint32_t h = obs_source_get_base_height(target);

	float inv[3][3];
	pthread_mutex_lock(&f->lock);
	const bool identity = f->identity, valid = f->valid;
	memcpy(inv, f->inv, sizeof(inv));
	pthread_mutex_unlock(&f->lock);

	if (identity || !w || !h) {
		obs_source_skip_video_filter(f->context);
		return;
	}
	if (!valid)
		return; /* folded shape: nothing sensible to draw */

	const enum gs_color_space preferred[] = {GS_CS_SRGB, GS_CS_SRGB_16F, GS_CS_709_EXTENDED};
	const enum gs_color_space source_space =
		obs_source_get_color_space(target, OBS_COUNTOF(preferred), preferred);
	float multiplier;
	const char *tech = tech_and_multiplier(gs_get_color_space(), source_space, &multiplier);
	const enum gs_color_format format = gs_get_format_from_space(source_space);

	if (obs_source_process_filter_begin_with_color_space(f->context, format, source_space,
							     OBS_NO_DIRECT_RENDERING)) {
		for (int r = 0; r < 3; r++) {
			struct vec3 row;
			vec3_set(&row, inv[r][0], inv[r][1], inv[r][2]);
			gs_effect_set_vec3(f->param_row[r], &row);
		}
		gs_effect_set_float(f->param_multiplier, multiplier);

		gs_blend_state_push();
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
		obs_source_process_filter_tech_end(f->context, f->effect, w, h, tech);
		gs_blend_state_pop();
	}
}

static enum gs_color_space corner_pin_get_color_space(void *data, size_t count,
						      const enum gs_color_space *preferred_spaces)
{
	struct corner_pin *f = data;
	const enum gs_color_space potential[] = {GS_CS_SRGB, GS_CS_SRGB_16F, GS_CS_709_EXTENDED};
	const enum gs_color_space source_space =
		obs_source_get_color_space(obs_filter_get_target(f->context), OBS_COUNTOF(potential), potential);
	enum gs_color_space space = source_space;
	for (size_t i = 0; i < count; ++i) {
		space = preferred_spaces[i];
		if (space == source_space)
			break;
	}
	return space;
}

static bool reset_clicked(obs_properties_t *props, obs_property_t *p, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(p);
	struct corner_pin *f = data;
	obs_data_t *s = obs_source_get_settings(f->context);
	const char *keys[] = {S_TL_X, S_TL_Y, S_TR_X, S_TR_Y, S_BR_X, S_BR_Y, S_BL_X, S_BL_Y};
	for (size_t i = 0; i < OBS_COUNTOF(keys); i++)
		obs_data_set_double(s, keys[i], 0.0);
	obs_source_update(f->context, s);
	obs_data_release(s);
	return true;
}

static void add_corner(obs_properties_t *props, const char *group_key, const char *name_key, const char *kx,
		       const char *ky)
{
	obs_properties_t *g = obs_properties_create();
	obs_property_t *p = obs_properties_add_float_slider(g, kx, obs_module_text("CornerPin.Horizontal"), -100.0,
							   100.0, 0.1);
	obs_property_float_set_suffix(p, " %");
	p = obs_properties_add_float_slider(g, ky, obs_module_text("CornerPin.Vertical"), -100.0, 100.0, 0.1);
	obs_property_float_set_suffix(p, " %");
	obs_properties_add_group(props, group_key, obs_module_text(name_key), OBS_GROUP_NORMAL, g);
}

static obs_properties_t *corner_pin_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_text(props, "help", obs_module_text("CornerPin.Help"), OBS_TEXT_INFO);
	add_corner(props, "g_tl", "CornerPin.TopLeft", S_TL_X, S_TL_Y);
	add_corner(props, "g_tr", "CornerPin.TopRight", S_TR_X, S_TR_Y);
	add_corner(props, "g_bl", "CornerPin.BottomLeft", S_BL_X, S_BL_Y);
	add_corner(props, "g_br", "CornerPin.BottomRight", S_BR_X, S_BR_Y);
	obs_properties_add_button(props, "reset", obs_module_text("CornerPin.Reset"), reset_clicked);
	return props;
}

static void corner_pin_defaults(obs_data_t *settings)
{
	const char *keys[] = {S_TL_X, S_TL_Y, S_TR_X, S_TR_Y, S_BR_X, S_BR_Y, S_BL_X, S_BL_Y};
	for (size_t i = 0; i < OBS_COUNTOF(keys); i++)
		obs_data_set_default_double(settings, keys[i], 0.0);
}

struct obs_source_info corner_pin_filter = {
	.id = "corner_pin_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB,
	.get_name = corner_pin_get_name,
	.create = corner_pin_create,
	.destroy = corner_pin_destroy,
	.update = corner_pin_update,
	.get_properties = corner_pin_properties,
	.get_defaults = corner_pin_defaults,
	.video_render = corner_pin_render,
	.video_get_color_space = corner_pin_get_color_space,
};
