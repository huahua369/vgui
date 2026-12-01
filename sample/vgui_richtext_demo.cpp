// Native SDL3 example: UTF-8 spans, inline images and an offscreen gradient title.
#include "pch.h"
#include "gpu_test_util.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>

#include <ovg_c.h>
#include <ovg_text_gradient.h>
#include <vgui/backend/vgui_multiwindow.h>
#include <vgui/richtext.h>

namespace {

constexpr vgui_color paper = 0xFF0D1523u;
constexpr vgui_color card_bg = 0xFF172235u;
constexpr vgui_color edge = 0xFF2B3D55u;
constexpr vgui_color ink = 0xFFF0F5FCu;
constexpr vgui_color muted = 0xFFA8BCD7u;
constexpr vgui_color cyan = 0xFF7DE2F3u;
constexpr vgui_color gold = 0xFFFFC890u;
constexpr vgui_color lilac = 0xFFD4B9FFu;

struct demo_state {
	vgui_widget* align[3] = {};
	vgui_widget* glow[3] = {};
	vgui_widget* sigma = nullptr;
	vgui_widget* sigma_label = nullptr;
	vgui_widget* skip_ink = nullptr;
	vgui_widget* previews[3] = {};
	vgui_widget* wrap_width = nullptr;
	vgui_widget* wrap_mode[3] = {};
	vgui_widget* wrap_preview = nullptr;
	vgui_texture* badge_texture = nullptr; // Borrowed from main.
};

// The texture belongs to this 1x renderer; only its sampling handle belongs
// to the 4x window renderer. Both submit on the same SDL GPU device.
struct gradient_title {
	static constexpr auto format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
	static constexpr uint32_t backdrop = 0xFF23150Du;
	static constexpr int supersample = 2;
	// Vulkan 1.2 guarantees maxImageDimension2D >= 4096. Keep the extra
	// attachment inside that portable bound without native device queries.
	static constexpr int max_ssaa_extent = 4096;
	static bool can_supersample(SDL_Rect r)
	{
		return r.w > 0 && r.h > 0 && r.w <= max_ssaa_extent / supersample && r.h <= max_ssaa_extent / supersample;
	}

	SDL_GPUDevice* gpu;
	ovg_ctx_cb* cb;
	rvg_t* canvas;
	vgpu_ctx_t* renderer;
	font_familys_t* font;
	font_familys_t* emoji;
	vg_fbo_t fbo{};
	vg_fbo_t high_res{};
	bool use_supersampling;
	vgui_texture* image = nullptr;
	vgui_widget* preview = nullptr;
	vgui_widget* bar = nullptr;
	vgui_widget* heading = nullptr;
	vgui_widget* hint = nullptr;
	vgui_widget* directions[3]{};
	vgui_context* ui = nullptr;
	int focus_listener = 0;
	bool stacked = false;
	int layout_width = 0, layout_height = 0;
	float layout_scale = 0;
	float scale = 0;
	int direction = -1;
	unsigned redraws = 0;

	gradient_title(app_mgr& app, ovg_ctx_cb* cb, font_familys_t* font, font_familys_t* emoji, bool use_supersampling)
		: gpu(app.device), cb(cb), canvas(cb->new_rvg(cb->ac)),
		renderer(vgpu_create_context(app.vgdev, format, SDL_GPU_TEXTUREFORMAT_INVALID, SDL_GPU_SAMPLECOUNT_1)),
		font(font), emoji(emoji), use_supersampling(use_supersampling) {}

	gradient_title(const gradient_title&) = delete;
	gradient_title& operator=(const gradient_title&) = delete;
	~gradient_title()
	{
		if (focus_listener) vgui_context_remove_focus_listener(ui, focus_listener);
		// After GPU idle, the borrowed handle's retire callback can run during
		// UI destruction. It only removes the window renderer's sampling entry.
		vgui_texture_destroy(image);
		vgpu_destroy_fbo(&high_res);
		vgpu_destroy_fbo(&fbo);
		if (renderer) vgpu_destroy_context(renderer);
		if (canvas) cb->destroy_rvg(canvas);
	}

	static void reveal_radio(vgui_context* ui, vgui_widget*, vgui_widget* focus, void* user)
	{
		const auto& title = *static_cast<const gradient_title*>(user);
		if (!focus || std::find(std::begin(title.directions), std::end(title.directions), focus) ==
			std::end(title.directions)) return;
		float y = 0, h = 0;
		int view_h = 0;
		vgui_widget_get_rect(focus, nullptr, &y, nullptr, &h);
		vgui_context_get_size(ui, nullptr, &view_h);
		const float inset = 24 * vgui_context_get_ui_scale(ui); // Root's vertical padding.
		const float dy = y < inset ? y - inset : (std::max)(0.f, y + h - (view_h - inset));
		if (dy != 0) vgui_panel_scroll_by(vgui_root(ui), 0, dy);
	}

	void layout(vgui_context* ui)
	{
		int width = 0, height = 0;
		vgui_context_get_size(ui, &width, &height);
		const float next_scale = vgui_context_get_ui_scale(ui);
		if (width == layout_width && height == layout_height && next_scale == layout_scale) return;
		layout_width = width;
		layout_height = height;
		layout_scale = next_scale;
		const bool next = width < 610 * next_scale;
		if (next != stacked) {
			stacked = next;
			vgui_widget_set_layout(bar, stacked ? VGUI_LAYOUT_COLUMN : VGUI_LAYOUT_ROW);
			vgui_widget_set_align_items(bar, stacked ? VGUI_ALIGN_START : VGUI_ALIGN_CENTER);
			vgui_widget_set_grow(heading, stacked ? 0 : 1);
			vgui_widget_set_size(preview, 0, stacked ? 3 * 100.f : 108.f);
			vgui_widget_set_visible(hint, !stacked);
		}
		// Reflow can move an already-focused radio outside the viewport.
		reveal_radio(ui, nullptr, vgui_get_focus(ui), this);
	}

	struct cell {
		float x, y, w, h;
	};
	cell area(int width, int height, int index) const
	{
		if (stacked) {
			const float h = height / 3.0f;
			return {0, h * index, static_cast<float>(width), h};
		}
		const float w = width * 0.4f;
		return {w * index, 0, index == 2 ? width - 2 * w : w, static_cast<float>(height)};
	}

	struct paint {
		static constexpr char heading[] = "IRON ATLAS";
		static constexpr uint32_t solid = 0xFF90C8FFu;
		gradient_title& title;
		int width, height, direction;
		float scale;
		SDL_Rect patch{};
		bool draw_metal = true;
		ovg_text_gradient_stats stats{};

		float inset() const { return (title.stacked ? 12.f : 18.f) * scale; }
		float body_top() const { return 31 * scale; }

		int heading_size() const
		{
			const int nominal = (std::max)(1, static_cast<int>(52 * scale));
			const float nominal_width = vg_measure_text_width(title.font, nominal, heading, sizeof(heading) - 1);
			const float available = title.area(width, height, 0).w - 2 * inset();
			const float fit = nominal_width > 0 ? available / nominal_width : 1;
			return (std::max)(1, static_cast<int>(nominal * (std::min)(1.0f, fit)));
		}

		SDL_Rect metal_region() const
		{
			const auto c = title.area(width, height, 1);
			// Only the metallic ink region is replaced; leave the dividers
			// and caption in the 1x card. Bounds are whole destination pixels.
			const int x = title.stacked ? 0 : static_cast<int>(std::ceil(c.x)) + 1;
			const int y = static_cast<int>(std::floor(c.y + body_top()));
			return {x, y, static_cast<int>(std::floor(c.x + c.w)) - x,
				static_cast<int>(std::floor(c.y + c.h)) - y};
		}

		void text(rvg_t* vg, font_familys_t* font, const char* value, float x, float top, int size,
			uint32_t color, const ovg_text_gradient* brush = nullptr, int width = 0)
		{
			text_st_t t{};
			t.pos = {x, top};
			t.text = value;
			t.text_len = -1;
			text_style_t style{};
			style.family = font;
			style.fontsize = static_cast<float>(size);
			style.color = color;
			text_box_rt box{};
			box.rc.z = width;
			box.baseline = static_cast<int>(vg_get_font_metrics(font, style.fontsize).ascent);
			if (brush) {
				const ovg_text_gradient_test_options observe{&stats};
				ovg_add_text_gradient(vg, &t, &style, &box, brush, &observe);
			}
			else title.cb->add_text(vg, &t, &style, &box);
		}

		void rect(rvg_t* vg, float x, float y, float w, float h, uint32_t abgr)
		{
			auto* cb = title.cb;
			cb->new_path(vg);
			cb->set_source_color(vg, abgr);
			cb->rectangle(vg, x, y, w, h);
			cb->fill(vg);
		}

		void metal(rvg_t* vg, int size)
		{
			constexpr std::array<ovg_text_gradient_stop, 6> stops{{
				{0, 0xFF225EADu}, {0.28f, 0xFF89D9FFu}, {0.45f, 0xFFE0F8FFu},
				{0.53f, 0xFF2B568Bu}, {0.72f, 0xFF3895D7u}, {1, 0xFF9AD6FFu}
			}};
			constexpr vec2 ends[] = {{1, 0}, {0, 1}, {1, 1}};
			const ovg_text_gradient brush{{0, 0}, ends[direction], stops};
			const int paint_width = static_cast<int>(vg_measure_text_width(title.font, size, heading, sizeof(heading) - 1));
			const auto c = title.area(width, height, 1);
			text(vg, title.font, heading, c.x + inset(), c.y + body_top(), size, solid, &brush, paint_width);
		}

		static void draw(void* user, rvg_t* vg)
		{
			auto& p = *static_cast<paint*>(user);
			// An opaque background avoids alpha re-composition when sampled by VGUI.
			p.rect(vg, 0, 0, static_cast<float>(p.width), static_cast<float>(p.height), backdrop);
			constexpr const char* captions[] = {"SOLID", "METALLIC", "COLOR EMOJI"};
			auto* face = p.title.font;
			const float inset = p.inset();
			const int size = p.heading_size();
			constexpr uint32_t neutral = 0xFFD7BCA8u;
			for (int i = 0; i < 3; ++i) {
				const auto c = p.title.area(p.width, p.height, i);
				if (i && p.title.stacked)
					p.rect(vg, c.x + inset, c.y, c.w - 2 * inset, 1, 0xFF553D2Bu);
				else if (i)
					p.rect(vg, c.x, c.y + inset, 1, c.h - 2 * inset, 0xFF553D2Bu);
				const int cap = (std::max)(1, static_cast<int>(13 * p.scale));
				const float cap_width = vg_measure_text_width(face, cap, captions[i], -1);
				const float cap_fit = cap_width > 0 ? (c.w - 2 * inset) / cap_width : 1;
				const int caption = (std::max)(1, static_cast<int>(cap * (std::min)(1.f, cap_fit)));
				p.text(vg, face, captions[i], c.x + inset, c.y + 12 * p.scale, caption, neutral);
				const float x = c.x + inset, y = c.y + p.body_top();
				if (i == 0) p.text(vg, face, heading, x, y, size, solid);
				if (i == 1 && p.draw_metal) p.metal(vg, size);
				if (i == 2) p.text(vg, p.title.emoji, "\xF0\x9F\x98\x83", x, y, size, 0xFFFFFFFFu);
			}
		}

		static void draw_high_res(void* user, rvg_t* vg)
		{
			auto& p = *static_cast<paint*>(user);
			p.rect(vg, 0, 0, static_cast<float>(vg->width), static_cast<float>(vg->height), backdrop);
			// Scale the device transform, not the font size or the brush's text box.
			constexpr float n = supersample;
			const glm::mat3x2 transform(n, 0, 0, n, -n * p.patch.x, -n * p.patch.y);
			auto* cb = p.title.cb;
			cb->set_matrix(vg, &transform);
			p.metal(vg, p.heading_size());
			constexpr glm::mat3x2 identity(1);
			cb->set_matrix(vg, &identity);
		}
	};

	static void sample_texture(vgui_widget* w, ovg_ctx_cb* cb, rvg_t* vg,
		float x, float y, float width, float height, float, void* user)
	{
		auto* image = static_cast<gradient_title*>(user)->image;
		if (image) vgui_custom_draw_texture_fit(w, cb, vg, image, x, y, width, height,
			VGUI_IMAGE_FIT_STRETCH, 0xFFFFFFFFu);
	}

	bool render_base(paint& frame, vg_fbo_t& card)
	{
		canvas->width = frame.width; // Legacy atlas projection uses the canvas extent.
		canvas->height = frame.height;
		return vgpu_fbo_color_texture(&card) &&
			vgpu_text_gradient_render_sdl3(canvas, &card, true, paint::draw, &frame);
	}

	bool render_card(paint& frame, vg_fbo_t& card, vg_fbo_t* high)
	{
		auto* color = vgpu_fbo_color_texture(&card);
		auto* hi_color = vgpu_fbo_color_texture(high);
		frame.draw_metal = !high;
		if ((high && !hi_color) || !render_base(frame, card)) return false;
		if (high) {
			canvas->width = static_cast<int>(high->width);
			canvas->height = static_cast<int>(high->height);
			if (!vgpu_text_gradient_render_sdl3(canvas, high, true, paint::draw_high_res, &frame))
				return false;
		}
		if (frame.stats.gradient_glyphs != 9 || frame.stats.fallback_glyphs != 0) return false;
		if (!high) return true;

		// At exactly 2:1, linear filtering averages the four 2x2 texels.
		// Blend the opaque samples in the same UNORM byte space as the demo.
		SDL_GPUBlitInfo blit{};
		blit.source = {hi_color, 0, 0, 0, 0, high->width, high->height};
		const auto [x, y, w, h] = frame.patch;
		blit.destination = {color, 0, 0, Uint32(x), Uint32(y), Uint32(w), Uint32(h)};
		blit.load_op = SDL_GPU_LOADOP_LOAD; // Preserve the rest of the card.
		blit.filter = SDL_GPU_FILTER_LINEAR;
		auto* cmd = SDL_AcquireGPUCommandBuffer(gpu);
		if (!cmd) return false;
		SDL_BlitGPUTexture(cmd, &blit);
		return SDL_SubmitGPUCommandBuffer(cmd);
	}

	bool refresh(vgui_context* ui, vgpu_ctx_t* window_renderer)
	{
		layout(ui);
		float w = 0, h = 0;
		vgui_widget_get_rect(preview, nullptr, nullptr, &w, &h);
		const int width = static_cast<int>(w + 0.5f), height = static_cast<int>(h + 0.5f);
		if (width <= 0 || height <= 0) return true;
		const float next_scale = vgui_context_get_ui_scale(ui);
		const int next_direction = vgui_widget_get_checked(directions[2]) ? 2 :
			(vgui_widget_get_checked(directions[0]) ? 0 : 1);
		const bool replace = fbo.width != static_cast<uint32_t>(width) ||
			fbo.height != static_cast<uint32_t>(height);
		if (!replace && next_scale == scale && next_direction == direction) return true;

		vg_fbo_t next = replace ? vgpu_create_fbo(renderer, width, height) : vg_fbo_t{};
		next.cycle_target = true; // A previous window frame may still be sampling this SDL texture.
		auto* target = replace ? &next : &fbo;
		auto* color = vgpu_fbo_color_texture(target);
		paint frame{*this, width, height, next_direction, next_scale};
		frame.patch = frame.metal_region();
		vg_fbo_t* high = nullptr;
		if (use_supersampling && can_supersample(frame.patch)) {
			const auto ss_width = static_cast<uint32_t>(supersample * frame.patch.w);
			const auto ss_height = static_cast<uint32_t>(supersample * frame.patch.h);
			if (ss_width != high_res.width || ss_height != high_res.height || !vgpu_fbo_color_texture(&high_res)) {
				vgpu_destroy_fbo(&high_res); // SDL defers release until submitted users are done.
				high_res = vgpu_create_fbo(renderer, static_cast<int>(ss_width), static_cast<int>(ss_height));
				high_res.cycle_target = true;
			}
			if (vgpu_fbo_color_texture(&high_res)) high = &high_res;
		}
		else if (high_res.ctx) {
			vgpu_destroy_fbo(&high_res);
			high_res = {};
		}
		// A missing or oversized extra attachment still gets the old 1x O3 title.
		if (!render_card(frame, *target, high)) {
			vgpu_destroy_fbo(&next);
			return false;
		}
		if (replace) {
			if (!image) {
				image = vgui_sdl3_texture_create_native(ui, window_renderer, color, width, height,
					VGUI_TEXTURE_FORMAT_RGBA8);
				if (!image) {
					vgpu_destroy_fbo(&next);
					return false;
				}
			}
			else if (!vgui_sdl3_texture_update_native(image, window_renderer, color, width, height,
				VGUI_TEXTURE_FORMAT_RGBA8)) {
				vgpu_destroy_fbo(&next);
				return false;
			}
			// Previously submitted window sampling can finish on the old texture.
			vgpu_destroy_fbo(&fbo);
			fbo = next;
		}
		scale = next_scale;
		direction = next_direction;
		++redraws;
		vgui_widget_mark_dirty(preview);
		return true;
	}
};

vgui_texture* create_badge_texture(vgui_context* ui)
{
	// A tintable badge generated once, without loading an external asset.
	constexpr int width = 32, height = 16, radius = 6;
	std::array<unsigned char, width * height * 4> pixels{};
	for (int y = 0; y < height; ++y) {
		for (int x = 0; x < width; ++x) {
			const int dx = x - std::clamp(x, radius, width - radius - 1);
			const int dy = y - std::clamp(y, radius, height - radius - 1);
			if (dx * dx + dy * dy > radius * radius) continue;
			const bool mark = (x >= 6 && x < 12 && y >= 5 && y < 11) ||
				(x >= 16 && x < 26 && (y == 5 || y == 6 || y == 9 || y == 10));
			auto* rgba = &pixels[(y * width + x) * 4];
			rgba[0] = rgba[1] = rgba[2] = mark ? 45 : 255;
			rgba[3] = 255;
		}
	}
	const vgui_texture_desc desc{width, height, width * 4, VGUI_TEXTURE_FORMAT_RGBA8, pixels.data()};
	return vgui_texture_create(ui, &desc); // Copies pixels; the upload is lazy.
}

float preview_alignment(const demo_state& state)
{
	return vgui_widget_get_checked(state.align[2]) ? 1.0f :
		(vgui_widget_get_checked(state.align[1]) ? 0.5f : 0.0f);
}

// The C API takes byte offsets, not Unicode character counts.
vgui_text_span span_for(const char* text, const char* part, vgui_color color = 0, float size = 0)
{
	vgui_text_span span{};
	if (const char* start = std::strstr(text, part)) {
		span.start = static_cast<int>(start - text);
		span.length = static_cast<int>(std::strlen(part));
	}
	span.color = color;
	span.font_size = size;
	return span;
}

struct draw_area {
	vgui_widget* widget;
	ovg_ctx_cb* cb;
	rvg_t* vg;
	float x, y, w, h;
	float align;

	template <size_t N>
	void draw(const char* text, const vgui_text_span (&spans)[N], float base_size) const
	{
		vgui_custom_draw_text_spans(widget, cb, vg, text, spans, static_cast<int>(N),
			x, y, w, h, ink, align, 0.5f, base_size);
	}
};

void draw_type(const draw_area& area)
{
	// "é" is two UTF-8 bytes. The last line also mixes sizes on one baseline.
	const char* text = "Regular / Bold / Italic\nWarm + Cool + caf\xC3\xA9\nSmall / Signal / Bold italic";
	vgui_text_span spans[] = {
		span_for(text, "Bold"), span_for(text, "Italic"),
		span_for(text, "Warm", gold), span_for(text, "Cool", cyan),
		span_for(text, "caf\xC3\xA9", lilac), span_for(text, "Small", muted, 16),
		span_for(text, "Signal", cyan, 34), span_for(text, "Bold italic", lilac)
	};
	spans[0].font_weight = spans[7].font_weight = VGUI_FONT_WEIGHT_BOLD;
	spans[1].font_slant = spans[7].font_slant = VGUI_FONT_SLANT_ITALIC;
	area.draw(text, spans, 23);
}

void draw_decor(const draw_area& area, bool skip_ink)
{
	const char* text = "Solid gypq / Double fj\nDotted / Dashed / Wavy\n\nStrike / Overline / Both";
	vgui_text_span spans[] = {
		span_for(text, "Solid gypq"), span_for(text, "Double fj"), span_for(text, "Dotted"),
		span_for(text, "Dashed"), span_for(text, "Wavy"), span_for(text, "Strike"),
		span_for(text, "Overline"), span_for(text, "Both")
	};
	constexpr unsigned styles[] = { VGUI_TEXT_DECOR_STYLE_SOLID, VGUI_TEXT_DECOR_STYLE_DOUBLE,
		VGUI_TEXT_DECOR_STYLE_DOTTED, VGUI_TEXT_DECOR_STYLE_DASHED, VGUI_TEXT_DECOR_STYLE_WAVY };
	for (int i = 0; i < 5; ++i) {
		spans[i].decor = VGUI_TEXT_DECOR_UNDERLINE;
		spans[i].decor_color = cyan;
		spans[i].decor_style = styles[i];
		spans[i].decor_thickness = 2.0f;
		// Limit the toggle to the descender examples so the other line styles stay visible.
		if (skip_ink && i < 2) spans[i].decor_flags = VGUI_TEXT_DECOR_FLAG_SKIP_INK;
	}
	spans[4].decor_offset = 3.0f; // Leave room for the wave's crest above its center.
	spans[5].decor = VGUI_TEXT_DECOR_STRIKETHROUGH;
	spans[5].decor_color = gold;
	spans[6].decor = VGUI_TEXT_DECOR_OVERLINE;
	spans[6].decor_color = lilac;
	spans[6].decor_thickness = 2.0f;
	spans[7].decor = VGUI_TEXT_DECOR_UNDERLINE | VGUI_TEXT_DECOR_OVERLINE;
	spans[7].decor_color = cyan;
	spans[7].decor_thickness = 2.0f;
	spans[7].overline.present = VGUI_TEXT_DECOR_PRESENT_COLOR | VGUI_TEXT_DECOR_PRESENT_STYLE;
	spans[7].overline.color = gold;
	spans[7].overline.style = VGUI_TEXT_DECOR_STYLE_DASHED;
	area.draw(text, spans, 23);
}

void draw_glow(const draw_area& area, const demo_state& state)
{
	const char* text = "Halo signal   /   This run has no glow";
	vgui_text_span spans[] = { span_for(text, "Halo signal", lilac, 48) };
	spans[0].font_weight = VGUI_FONT_WEIGHT_BOLD;
	if (vgui_widget_get_checked(state.glow[0])) {
		spans[0].glow.flags = VGUI_TEXT_GLOW_OFF;
	} else {
		spans[0].glow.color = 0xF063D8FFu;
		spans[0].glow.sigma = vgui_widget_get_value(state.sigma);
		spans[0].glow.mode = vgui_widget_get_checked(state.glow[2]) ? VGUI_TEXT_GLOW_INNER : VGUI_TEXT_GLOW_OUTER;
	}
	area.draw(text, spans, 19);
}

void draw_preview(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
	float x, float y, float w, float h, float, void* user)
{
	const auto& state = *static_cast<demo_state*>(user);
	const bool halo = widget == state.previews[2];
	const float inset = (halo ? 36.0f : 18.0f) * vgui_context_get_ui_scale(vgui_widget_get_context(widget));
	draw_area area{ widget, cb, vg, x + inset, y, w - 2 * inset, h, preview_alignment(state) };
	if (halo) draw_glow(area, state);
	else if (widget == state.previews[0]) draw_type(area);
	else draw_decor(area, vgui_widget_get_checked(state.skip_ink) != 0);
}

void draw_wrap_preview(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
	float x, float y, float w, float h, float, void* user)
{
	const auto& state = *static_cast<demo_state*>(user);
	const float scale = vgui_context_get_ui_scale(vgui_widget_get_context(widget));
	const float pad = 12 * scale;
	const float max_width = std::min(820 * scale, w - 2 * pad);
	const float body_height = h - 2 * pad - 20 * scale;
	if (max_width <= 0 || body_height <= 0) return;
	const float min_width = std::min(185 * scale, max_width);
	const float width = min_width + (max_width - min_width) * (vgui_widget_get_value(state.wrap_width) / 100);

	// The highlighted area and its right edge show the actual wrapping bounds.
	const float left = x + pad;
	auto fill_rect = [&](float rect_x, float rect_width, uint32_t ovg_color) {
		cb->rectangle(vg, rect_x, y + pad, rect_width, body_height);
		cb->set_source_color(vg, ovg_color); // OVG uses AABBGGRR.
		cb->fill(vg);
	};
	fill_rect(left, width, 0xFF35251Au);
	fill_rect(left + width, scale, 0xFF847046u);

	const char* text = "Drag the slider to reflow a caf\xC3\xA9 note. Bold text and a wavy underline keep their styles.\n"
		"After the hard break.";
	constexpr float font_size = 17;
	float text_width = 0, text_height = 0;
	const bool text_only = vgui_widget_get_checked(state.wrap_mode[0]);
	if (text_only) {
		vgui_text_span spans[] = {
			span_for(text, "caf\xC3\xA9", lilac), span_for(text, "Bold text", gold, 19),
			span_for(text, "wavy underline", cyan)
		};
		spans[1].font_weight = VGUI_FONT_WEIGHT_BOLD;
		spans[2].decor = VGUI_TEXT_DECOR_UNDERLINE;
		spans[2].decor_style = VGUI_TEXT_DECOR_STYLE_WAVY;
		spans[2].decor_offset = 2;
		vgui_widget_measure_text_spans_wrapped(widget, text, spans, 3, width, font_size, &text_width, &text_height);
		vgui_custom_draw_text_spans_wrapped(widget, cb, vg, text, spans, 3,
			left, y + pad, width, body_height, ink, preview_alignment(state), 0, font_size);
	} else {
		text = "Status " VGUI_RICHTEXT_IMAGE_MARKER " online. A larger " VGUI_RICHTEXT_IMAGE_MARKER
			" badge moves with the caf\xC3\xA9 note.\nAfter the hard break.";
		const char* small = std::strstr(text, VGUI_RICHTEXT_IMAGE_MARKER);
		const char* large = std::strstr(small + sizeof(VGUI_RICHTEXT_IMAGE_MARKER) - 1, VGUI_RICHTEXT_IMAGE_MARKER);
		vgui_texture* texture = vgui_widget_get_checked(state.wrap_mode[2]) ? nullptr : state.badge_texture;
		const vgui_richtext_image images[] = {
			{static_cast<int>(small - text), texture, 30, 15, 2, cyan},
			{static_cast<int>(large - text), texture, 56, 28, 5, gold}
		};
		vgui_text_span spans[] = {span_for(text, "online", cyan), span_for(text, "caf\xC3\xA9", lilac)};
		spans[0].font_weight = VGUI_FONT_WEIGHT_BOLD;
		const vgui_richtext_content content{text, spans, 2, images, 2};
		vgui_widget_measure_richtext(widget, &content, width, VGUI_RICHTEXT_WRAP_UNICODE,
			font_size, &text_width, &text_height);
		vgui_custom_draw_richtext(widget, cb, vg, &content, left, y + pad, width, body_height,
			VGUI_RICHTEXT_WRAP_UNICODE, ink, preview_alignment(state), 0, font_size);
	}

	char metrics[88];
	std::snprintf(metrics, sizeof(metrics), "Box %.0f px   /   %s %.0f x %.0f px",
		width, text_only ? "Text" : "Layout", text_width, text_height);
	vgui_custom_draw_text_sized(widget, cb, vg, metrics,
		left, y + pad + body_height, w - 2 * pad, 20 * scale, muted, 0, 0.5f, 13);
}

void update_previews(vgui_widget*, float, void* user)
{
	const auto& state = *static_cast<demo_state*>(user);
	char label[24];
	std::snprintf(label, sizeof(label), "%.0f px", vgui_widget_get_value(state.sigma));
	vgui_widget_set_text(state.sigma_label, label);
	for (auto* preview : state.previews) vgui_widget_mark_dirty(preview);
	if (state.wrap_preview) vgui_widget_mark_dirty(state.wrap_preview);
}

vgui_widget* panel(vgui_widget* parent, vgui_layout_kind layout, float gap, vgui_color color = 0)
{
	auto* w = vgui_widget_add(parent, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(w, layout);
	vgui_widget_set_gap(w, gap);
	vgui_widget_set_padding(w, 0, 0, 0, 0);
	vgui_widget_set_background(w, color);
	vgui_widget_set_border(w, color ? edge : 0, color ? 1 : 0);
	vgui_widget_set_align_items(w, VGUI_ALIGN_STRETCH);
	if (color) vgui_widget_set_rounding(w, 12);
	return w;
}

vgui_widget* label(vgui_widget* parent, const char* text, float size, vgui_color color)
{
	auto* w = vgui_widget_add(parent, VGUI_LABEL, text);
	vgui_widget_set_font_size(w, size);
	vgui_widget_set_text_color(w, color);
	return w;
}

void add_radios(vgui_widget* parent, const char* title, const char* const (&names)[3],
	vgui_widget* (&buttons)[3], int selected, demo_state& state)
{
	auto* group = panel(parent, VGUI_LAYOUT_ROW, 10);
	vgui_widget_set_align_items(group, VGUI_ALIGN_CENTER);
	label(group, title, 13, cyan);
	// VGUI_RADIO exclusivity is scoped to a shared parent.
	for (int i = 0; i < 3; ++i) {
		buttons[i] = vgui_widget_add(group, VGUI_RADIO, names[i]);
		vgui_widget_set_checked(buttons[i], i == selected);
		vgui_widget_on_value(buttons[i], update_previews, &state);
	}
}

void add_specimen(vgui_widget* parent, demo_state& state, int index,
	const char* title, const char* hint, float height)
{
	auto* card = panel(parent, VGUI_LAYOUT_COLUMN, 6, card_bg);
	if (index < 2) {
		vgui_widget_set_size(card, 418, 0);
		vgui_widget_set_grow(card, 1);
	}
	vgui_widget_set_padding(card, 16, 12, 16, 14);
	label(card, title, 15, cyan);
	auto* preview = state.previews[index] = vgui_widget_add(card, VGUI_CUSTOM, nullptr);
	vgui_widget_set_size(preview, 0, height);
	vgui_widget_set_background(preview, paper);
	vgui_widget_set_border(preview, 0, 0);
	vgui_widget_set_rounding(preview, 7);
	vgui_custom_set_draw(preview, draw_preview, &state);
	label(card, hint, 13, muted);
}

void add_wrap_specimen(vgui_widget* root, demo_state& state)
{
	auto* card = panel(root, VGUI_LAYOUT_COLUMN, 6, card_bg);
	vgui_widget_set_padding(card, 16, 12, 16, 14);
	auto* bar = panel(card, VGUI_LAYOUT_ROW, 14);
	vgui_widget_set_align_items(bar, VGUI_ALIGN_CENTER);
	vgui_widget_set_grow(label(bar, "04 / AUTO WRAP", 15, cyan), 1);
	add_radios(bar, "PREVIEW", { "Text", "Inline images", "Placeholders" }, state.wrap_mode, 1, state);
	label(bar, "WIDTH", 13, cyan);
	state.wrap_width = vgui_widget_add(bar, VGUI_SLIDER, nullptr);
	vgui_widget_set_size(state.wrap_width, 180, 22);
	vgui_widget_set_range(state.wrap_width, 0, 100);
	vgui_widget_set_value(state.wrap_width, 54);

	auto* preview = state.wrap_preview = vgui_widget_add(card, VGUI_CUSTOM, nullptr);
	vgui_widget_set_size(preview, 0, 174);
	vgui_widget_set_background(preview, paper);
	vgui_widget_set_border(preview, 0, 0);
	vgui_widget_set_rounding(preview, 7);
	vgui_custom_set_draw(preview, draw_wrap_preview, &state);
	vgui_widget_on_value(state.wrap_width, [](vgui_widget*, float, void* user) {
		vgui_widget_mark_dirty(static_cast<demo_state*>(user)->wrap_preview);
	}, &state);
}

void add_gradient_specimen(vgui_widget* root, gradient_title& title)
{
	auto* card = panel(root, VGUI_LAYOUT_COLUMN, 6, card_bg);
	vgui_widget_set_padding(card, 16, 12, 16, 14);
	auto* bar = title.bar = panel(card, VGUI_LAYOUT_ROW, 10);
	vgui_widget_set_align_items(bar, VGUI_ALIGN_CENTER);
	title.heading = label(bar, "00 / GRADIENT TITLE", 15, cyan);
	vgui_widget_set_grow(title.heading, 1);
	label(bar, "DIRECTION", 13, muted);
	constexpr const char* directions[] = {"Horizontal", "Vertical", "Diagonal"};
	for (int i = 0; i < 3; ++i) {
		title.directions[i] = vgui_widget_add(bar, VGUI_RADIO, directions[i]);
		vgui_widget_set_checked(title.directions[i], i == 1);
	}

	title.preview = vgui_widget_add(card, VGUI_CUSTOM, nullptr);
	vgui_widget_set_size(title.preview, 0, 108);
	vgui_widget_set_border(title.preview, 0, 0);
	vgui_widget_set_focusable(title.preview, 0);
	vgui_widget_set_a11y_role(title.preview, VGUI_A11Y_ROLE_IMAGE);
	vgui_widget_set_a11y_name(title.preview, "Iron Atlas in solid and metallic lettering, beside a red and blue COLR test emoji");
	vgui_custom_set_draw(title.preview, gradient_title::sample_texture, &title);
	title.hint = label(card, "One brush spans the whole title. The COLR test emoji keeps its palette.", 13, muted);
}

void build_ui(vgui_context* ui, demo_state& state, gradient_title& title)
{
	vgui_theme theme{};
	vgui_context_get_theme(ui, &theme);
	theme.text = ink;
	theme.accent = 0xFF57B5C9u;
	theme.accent_hover = cyan;
	theme.button_bg = paper;
	theme.button_border = edge;
	theme.track = edge;
	vgui_context_set_theme(ui, &theme);

	auto* root = vgui_root(ui);
	vgui_widget_set_layout(root, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(root, VGUI_ALIGN_STRETCH);
	vgui_widget_set_background(root, paper);
	vgui_widget_set_border(root, 0, 0);
	vgui_widget_set_padding(root, 26, 24, 26, 24);
	vgui_widget_set_gap(root, 16);
	vgui_panel_set_scrollable(root, 0, 1);

	auto* header = panel(root, VGUI_LAYOUT_COLUMN, 3);
	label(header, "OVG / TEXT LAB", 14, cyan);
	vgui_widget_set_font_weight(label(header, "Rich text", 42, ink), VGUI_FONT_WEIGHT_BOLD);
	label(header, "UTF-8 byte ranges, mixed typography and glyph effects in a single draw call.", 16, muted);
	add_gradient_specimen(root, title);
	title.ui = ui;
	title.focus_listener = vgui_context_add_focus_listener(ui, gradient_title::reveal_radio, &title);

	auto* controls = panel(root, VGUI_LAYOUT_ROW, 14, card_bg);
	vgui_widget_set_align_items(controls, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(controls, VGUI_JUSTIFY_SPACE_BETWEEN);
	vgui_widget_set_padding(controls, 16, 10, 16, 10);
	add_radios(controls, "GLOW", { "Off", "Outer", "Inner" }, state.glow, 1, state);
	add_radios(controls, "ALIGN", { "Left", "Center", "Right" }, state.align, 0, state);
	auto* blur = panel(controls, VGUI_LAYOUT_ROW, 8);
	vgui_widget_set_align_items(blur, VGUI_ALIGN_CENTER);
	label(blur, "SIGMA", 13, cyan);
	state.sigma = vgui_widget_add(blur, VGUI_SLIDER, nullptr);
	vgui_widget_set_size(state.sigma, 76, 22);
	vgui_widget_set_range(state.sigma, 1, 9);
	vgui_widget_set_step(state.sigma, 1);
	vgui_widget_set_value(state.sigma, 4);
	vgui_widget_on_value(state.sigma, update_previews, &state);
	state.sigma_label = label(blur, "4 px", 13, muted);
	state.skip_ink = vgui_widget_add(controls, VGUI_CHECKBOX, "Skip ink");
	vgui_widget_set_checked(state.skip_ink, 1);
	vgui_widget_on_value(state.skip_ink, update_previews, &state);

	auto* grid = panel(root, VGUI_LAYOUT_ROW, 16);
	add_specimen(grid, state, 0, "01 / TYPOGRAPHY", "Weight, slant, size and color on shared baselines.", 134);
	add_specimen(grid, state, 1, "02 / DECORATIONS", "Toggle Skip ink to see gaps around gypq and fj.", 134);
	add_specimen(root, state, 2, "03 / GLOW", "Only the first span glows. Change mode or adjust the blur sigma.", 132);
	add_wrap_specimen(root, state);
	label(root, "VGUI_CUSTOM  /  Explicit and automatic line breaks", 13, muted);
}

bool near_rgb(uint32_t p, uint32_t q, int tolerance)
{
	for (int shift : {0, 8, 16})
		if (std::abs(int((p >> shift) & 255) - int((q >> shift) & 255)) > tolerance) return false;
	return true;
}

// Mirror the same UI draw into a readable 4x target on the window renderer.
// SDL's presentation swapchain itself is write-only. Match ink pixels from
// the producer, not just the rectangle or number of attempted window frames.
bool check_title_consumer(app_mgr& app, vgui_context* ui, const gradient_title& title,
	const std::vector<uint32_t>& producer, bool expected_match = true, std::span<const size_t> edges = {})
{
	int w = 0, h = 0;
	vgui_context_get_size(ui, &w, &h);
	float x = 0, y = 0;
	vgui_widget_get_rect(title.preview, &x, &y, nullptr, nullptr);
	const int left = static_cast<int>(std::lround(x)), top = static_cast<int>(std::lround(y));
	const int card_w = static_cast<int>(title.fbo.width), card_h = static_cast<int>(title.fbo.height);
	if (left < 0 || top < 0 || left + card_w > w || top + card_h > h) return false;

	auto fbo = vgpu_create_fbo(app.vgctx, w, h, nullptr, 0, gradient_title::format);
	std::vector<uint32_t> pixels;
	auto* canvas = title.cb->new_rvg(title.cb->ac);
	bool captured = false;
	if (canvas && fbo.samples == SDL_GPU_SAMPLECOUNT_4 && vgpu_fbo_color_texture(&fbo)) {
		canvas->width = w;
		canvas->height = h;
		vgui_draw(ui, title.cb, canvas);
		draw_datas_cx pass;
		pass.set(&fbo);
		pass.add(canvas);
		pass.render(app.vgctx);
		captured = download_texture(app.device, vgpu_fbo_color_texture(&fbo), w, h, pixels);
	}
	if (canvas) title.cb->destroy_rvg(canvas);
	vgpu_destroy_fbo(&fbo);
	if (!captured) return false;

	std::array<int, 3> ink_count{}, matches{};
	for (int row = static_cast<int>(31 * title.scale); row < card_h; ++row) {
		for (int col = 0; col < card_w; ++col) {
			const auto p = producer[size_t(row) * card_w + col];
			const int cell = col * 5 < card_w * 2 ? 0 : col * 5 < card_w * 4 ? 1 : 2;
			if (cell == 0 && p != 0xFF90C8FFu) continue;
			if (cell == 1 && ((p & 255) < 130 || ((p >> 8) & 255) < 80)) continue;
			if (cell == 2 && p != rgba(255, 0, 0) && p != rgba(0, 0, 255)) continue;
			const uint32_t q = pixels[size_t(top + row) * w + left + col];
			++ink_count[cell];
			matches[cell] += near_rgb(p, q, 4);
		}
	}
	bool similar = true;
	for (int cell = 0; cell < 3; ++cell) {
		if (ink_count[cell] < 100) return false; // Invalid reference, not a successful negative control.
		similar &= matches[cell] >= ink_count[cell] * 9 / 10;
	}
	size_t edge_matches = 0;
	for (const size_t i : edges) {
		const size_t consumer = (top + i / card_w) * w + left + i % card_w;
		if (near_rgb(producer[i], pixels[consumer], 4)) ++edge_matches;
	}
	if (edge_matches * 10 < edges.size() * 9) return false;
	return similar == expected_match;
}

bool test_title_edge_pixels(gradient_title& title, const std::vector<uint32_t>& result, std::vector<size_t>& edges)
{
	const int w = static_cast<int>(title.fbo.width), h = static_cast<int>(title.fbo.height);
	gradient_title::paint direct{title, w, h, title.direction, title.scale};
	const auto region = direct.metal_region();
	const int hi_w = region.w * 2, hi_h = region.h * 2;
	if (!title.use_supersampling || title.high_res.samples != SDL_GPU_SAMPLECOUNT_1 ||
		title.high_res.width != static_cast<Uint32>(hi_w) || title.high_res.height != static_cast<Uint32>(hi_h))
		return false;
	auto reference = vgpu_create_fbo(title.renderer, w, h);
	std::vector<uint32_t> base, single, high;
	direct.draw_metal = false;
	const bool read = title.render_base(direct, reference) &&
		download_texture(title.gpu, vgpu_fbo_color_texture(&reference), w, h, base) &&
		title.render_card(direct, reference, nullptr) &&
		download_texture(title.gpu, vgpu_fbo_color_texture(&reference), w, h, single) &&
		download_texture(title.gpu, vgpu_fbo_color_texture(&title.high_res), hi_w, hi_h, high);
	vgpu_destroy_fbo(&reference);
	if (!read) return false;

	std::array<size_t, 5> coverage{};
	std::array<size_t, 2> changed_edges{}; // 1x missed an edge / treated it as full ink.
	for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
		const size_t i = size_t(y) * w + x;
		if (base[i] != gradient_title::backdrop && base[i] != result[i]) {
			std::fprintf(stderr, "Title resolve overwrote non-background native card pixel (%d,%d).\n", x, y);
			return false;
		}
		if (x < region.x || x >= region.x + region.w || y < region.y || y >= region.y + region.h) {
			if (single[i] != result[i]) return false; // Captions, solid title and emoji unchanged.
			continue;
		}

		const size_t t = size_t(2 * (y - region.y)) * hi_w + 2 * (x - region.x);
		const uint32_t samples[] = {high[t], high[t + 1], high[t + hi_w], high[t + hi_w + 1]};
		int covered = 0;
		uint32_t expected = 0;
		for (auto s : samples) {
			if (s >> 24 != 255) return false;
			covered += s != gradient_title::backdrop;
		}
		for (int shift : {0, 8, 16}) {
			unsigned sum = 0;
			for (auto s : samples) sum += (s >> shift) & 255;
			expected |= ((sum + 2) / 4) << shift;
		}
		++coverage[covered];
		if (!near_rgb(result[i], expected, 1)) return false;
		if (covered > 0 && covered < 4 && !near_rgb(result[i], single[i], 12)) {
			edges.push_back(i);
			++changed_edges[single[i] != gradient_title::backdrop];
		}
	}
	std::printf("Title GPU supersampling: %zu / %zu / %zu pixels at 25%% / 50%% / 75%% coverage; "
		"%zu missed and %zu fully covered at 1x.\n",
		coverage[1], coverage[2], coverage[3], changed_edges[0], changed_edges[1]);
	return coverage[0] > 100 && coverage[4] > 100 && coverage[1] > 0 && coverage[2] > 0 &&
		coverage[3] > 0 && changed_edges[0] > 20 && changed_edges[1] > 20;
}

template <class DrawFrame>
bool test_gradient_title(app_mgr& app, os_window* window, vgui_context* ui, const demo_state& state,
	gradient_title& title, DrawFrame draw_frame)
{
	const auto frame = [&] {
		return app.get_event() < 0 || window->pending_close ? -1 : draw_frame();
	};
	const auto click = [ui](vgui_widget* w) {
		float x = 0, y = 0, width = 0, height = 0;
		vgui_widget_get_rect(w, &x, &y, &width, &height);
		x += width / 2;
		y += height / 2;
		vgui_input_mouse_move(ui, x, y);
		vgui_input_mouse_down(ui, 1, x, y, 1);
		vgui_input_mouse_up(ui, 1, x, y, 1);
	};
	const auto idle = [&](unsigned expected_redraws) {
		int quiet = 0;
		for (int i = 0; i < 120; ++i) {
			const int submitted = frame();
			if (submitted < 0 || title.redraws != expected_redraws) return false;
			quiet = submitted == 0 ? quiet + 1 : 0;
			if (quiet == 8) return true;
		}
		return false;
	};
	const auto check = [](bool valid, const char* step) {
		if (!valid) std::fprintf(stderr, "Gradient title self-test failed: %s\n", step);
		return valid;
	};
	if (!check(gradient_title::can_supersample({0, 0, 2048, 100}) &&
		!gradient_title::can_supersample({0, 0, 2049, 100}) &&
		!gradient_title::can_supersample({0, 0, 100, 2049}),
		"supersampling respects the extra attachment dimension limit")) return false;
	const auto read_title = [&](std::vector<uint32_t>& pixels) {
		const int w = static_cast<int>(title.fbo.width), h = static_cast<int>(title.fbo.height);
		if (!download_texture(app.device, vgpu_fbo_color_texture(&title.fbo), w, h, pixels))
			return false;
		bool solid = false, metal = false, red = false, blue = false;
		for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
			const auto color = pixels[size_t(y) * w + x];
			if (color >> 24 != 255) return false;
			const int cell = title.stacked ? (std::min)(2, y * 3 / h) :
				(x * 5 < w * 2 ? 0 : x * 5 < w * 4 ? 1 : 2);
			if (cell == 0) solid |= color == 0xFF90C8FFu;
			if (cell == 1 && y > title.area(w, h, cell).y + 31 * title.scale)
				metal |= (color & 255) > 130 && ((color >> 8) & 255) > 80;
			if (cell == 2) {
				red |= color == rgba(255, 0, 0);
				blue |= color == rgba(0, 0, 255);
			}
		}
		return solid && metal && red && blue;
	};

	window->viewport->ui_scale_override = 1.0f;
	if (!check(frame() > 0 && title.redraws == 1 && title.image && title.direction == 1 &&
		window->fbo.samples == SDL_GPU_SAMPLECOUNT_4 && title.fbo.samples == SDL_GPU_SAMPLECOUNT_1,
		"initial offscreen 1x / window 4x submission")) return false;
	const auto previous_width = title.fbo.width, height = title.fbo.height;
	auto* const bridge = title.image;
	auto* const first_color = vgpu_fbo_color_texture(&title.fbo);
	std::vector<uint32_t> vertical, horizontal;
	// Replace the just-submitted attachment before any explicit wait or readback.
	if (!check(SDL_SetWindowSize(window->window, 920, 840) && SDL_SyncWindow(window->window) &&
		frame() > 0 && title.redraws == 2 && title.fbo.width < previous_width && title.fbo.height == height &&
		title.image == bridge && vgpu_fbo_color_texture(&title.fbo) != first_color &&
		vgui_texture_get_width(bridge) == static_cast<int>(title.fbo.width), "resize rebinds the same bridge") ||
		!check(read_title(vertical) && check_title_consumer(app, ui, title, vertical), "resized 4x consumer shows all three columns") ||
		!check(idle(2), "static title and resized window settle")) return false;
	const auto width = title.fbo.width;
	auto* const resized_color = vgpu_fbo_color_texture(&title.fbo);
	std::vector<size_t> edges;
	if (!check(test_title_edge_pixels(title, vertical, edges), "2x resolves four texels per pixel, unlike direct 1x") ||
		!check(check_title_consumer(app, ui, title, vertical, true, edges),
			"4x window renderer preserves the fractional edge pixels")) return false;

	click(title.directions[0]);
	if (!check(frame() > 0 && title.direction == 0 && title.redraws == 3 &&
		vgpu_fbo_color_texture(&title.fbo) == resized_color, "click redraws in place before the window") ||
		!check(read_title(horizontal) && check_title_consumer(app, ui, title, horizontal),
			"4x consumer shows the new direction and both unchanged glyph paths") ||
		!check(idle(3), "direction change settles")) return false;
	size_t changed = 0;
	for (size_t i = 0; i < vertical.size(); ++i) {
		if (vertical[i] == horizontal[i]) continue;
		const size_t x = i % width;
		if (!check(x * 5 >= width * 2 && x * 5 <= width * 4, "only metallic title pixels change"))
			return false;
		++changed;
	}
	if (!check(changed > 100, "switching direction changes the metallic title pixels")) return false;
	click(state.skip_ink);
	if (!check(frame() > 0 && idle(3), "other cards repaint without redrawing the title")) return false;

	window->viewport->ui_scale_override = 1.5f;
	vgui_panel_set_scroll(vgui_root(ui), 0, 0);
	window->request_render(1); // Simulate the host's real DPI-change event.
	if (!check(frame() > 0 && title.redraws == 4 && title.scale == 1.5f && title.fbo.height > height &&
		title.image == bridge && vgui_texture_get_height(bridge) == static_cast<int>(title.fbo.height),
		"1.5x scale rebuilds and rebinds at physical height") ||
		!check(read_title(horizontal) && check_title_consumer(app, ui, title, horizontal),
			"scaled 4x consumer shows the live producer") ||
		!check(idle(4), "scaled title and window settle")) return false;
	vgui_custom_set_draw(title.preview, nullptr, nullptr);
	vgui_widget_mark_dirty(title.preview);
	const bool missing_sampler_detected = check_title_consumer(app, ui, title, horizontal, false);
	vgui_custom_set_draw(title.preview, gradient_title::sample_texture, &title);
	vgui_widget_mark_dirty(title.preview);
	if (!check(missing_sampler_detected, "4x pixel check rejects a missing sampling draw")) return false;

	for (const float zoom : {2.f, 4.f}) {
		window->viewport->ui_scale_override = zoom;
		vgui_widget_set_checked(title.directions[1], 1);
		window->request_render(1);
		if (!check(frame() > 0 && title.stacked && title.scale == zoom && title.direction == 1 && read_title(horizontal),
			"920px high-DPI layout stacks sections without losing the three specimens")) return false;
		if (zoom == 2.f) {
			edges.clear();
			if (!check(test_title_edge_pixels(title, horizontal, edges), "stacked SSAA preserves the native card")) return false;
		}
		vgui_set_focus(ui, nullptr);
		const auto tab = [&] {
			vgui_input_key(ui, VGUI_KEY_TAB, 1, 0);
			vgui_input_key(ui, VGUI_KEY_TAB, 0, 0);
		};
		for (int n = 0; n < 24 && vgui_get_focus(ui) != title.directions[0]; ++n) tab();
		for (int i = 0; i < 3; ++i) {
			if (i) tab();
			auto* selected = title.directions[i];
			int ui_width = 0, ui_height = 0;
			float x = 0, y = 0, w = 0, h = 0;
			vgui_context_get_size(ui, &ui_width, &ui_height);
			vgui_widget_get_rect(selected, &x, &y, &w, &h);
			if (!check(vgui_get_focus(ui) == selected && x >= 0 && x + w <= ui_width &&
				y >= 0 && y + h <= ui_height, "each direction radio is reachable and visible with Tab")) {
				std::fprintf(stderr, "scale %.1f choice %d, focus %d, rect %.0f,%.0f %.0fx%.0f in %dx%d\n",
					zoom, i, vgui_get_focus(ui) == selected, x, y, w, h, ui_width, ui_height);
				return false;
			}
			vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
			if (!check(vgui_widget_get_checked(selected) && frame() > 0 && title.direction == i,
				"keyboard activates the direction at high DPI")) return false;
		}
	}
	const unsigned before_height_change = title.redraws;
	if (!check(SDL_SetWindowSize(window->window, 920, 480) && SDL_SyncWindow(window->window) &&
		frame() > 0 && vgui_get_focus(ui) == title.directions[2] &&
		title.redraws == before_height_change, "height-only resize retains focus and the cached title")) return false;
	float focus_y = 0, focus_h = 0;
	int view_h = 0;
	vgui_widget_get_rect(title.directions[2], nullptr, &focus_y, nullptr, &focus_h);
	vgui_context_get_size(ui, nullptr, &view_h);
	if (!check(focus_y >= 0 && focus_y + focus_h <= view_h,
		"4x focused radio stays visible after a height-only shrink without another Tab")) return false;
	std::puts("Gradient title self-test passed (1x producer/4x consumer pixels, resize, idle and 1.5x/2x/4x UI scale).");
	return true;
}

} // namespace

int main(int argc, char** argv)
{
	const bool self_test = argc == 2 && std::strcmp(argv[1], "--self-test-gradient") == 0;
	const bool use_supersampling = argc != 2 || std::strcmp(argv[1], "--no-title-ssaa") != 0;
	app_mgr app;
	app.set_msaa_samples(4);
	const char* path = VGUI_SOURCE_DIR "/sample/res/fonts/DejaVuSans.ttf";
	std::unique_ptr<font_familys_t, decltype(&delete_font_family)> font(
		load_font_from_path(app.font_ctx, path, "RichtextDemo") ?
			new_font_family(app.font_ctx, "RichtextDemo", 0) : nullptr, delete_font_family);
	if (!font) {
		std::fprintf(stderr, "Cannot load demo font: %s\n", path);
		return 1;
	}
	const char* emoji_path = VGUI_SOURCE_DIR "/sample/res/fonts/ovg-color-glyph-fixture/OvgColorGlyphFixture.ttf";
	std::unique_ptr<font_familys_t, decltype(&delete_font_family)> emoji(
		load_font_from_path(app.font_ctx, emoji_path, "RichtextEmoji") ?
			new_font_family(app.font_ctx, "RichtextEmoji", nullptr) : nullptr, delete_font_family);
	if (!emoji) {
		std::fprintf(stderr, "Cannot load demo color font: %s\n", emoji_path);
		return 1;
	}
	if (!app.init_gpu(true)) {
		std::fprintf(stderr, "Cannot initialize the SDL3 Vulkan renderer: %s\n", SDL_GetError());
		return 1;
	}
	auto* window = app.create("VGUI / Rich Text", 1060, 926, 0, true);
	if (!window) {
		std::fprintf(stderr, "Cannot open the rich text demo: %s\n", SDL_GetError());
		return 1;
	}
	SDL_SetWindowMinimumSize(window->window, 920, 480);

	demo_state state;
	std::unique_ptr<ovg_ctx_cb, decltype(&free_ctx_cb)> cb(new_ctx_cb(), free_ctx_cb);
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ui(vgui_create(font.get(), 15), vgui_destroy);
	std::unique_ptr<vgui_texture, decltype(&vgui_texture_destroy)> badge(create_badge_texture(ui.get()), vgui_texture_destroy);
	if (!badge) {
		std::fprintf(stderr, "Cannot create the inline image texture\n");
		return 1;
	}
	state.badge_texture = badge.get();
	gradient_title title(app, cb.get(), font.get(), emoji.get(), use_supersampling);
	if (!title.canvas || !title.renderer) {
		std::fprintf(stderr, "Cannot create the single-sample title renderer: %s\n", SDL_GetError());
		return 1;
	}
	multiwindow_host host(&app, cb.get());
	if (!host.attach(window, ui.get())) {
		std::fprintf(stderr, "Cannot create the rich text demo canvas\n");
		return 1;
	}
	build_ui(ui.get(), state, title);
	host.set_on_demand_render(true);
	Uint64 last = SDL_GetTicks();
	const auto draw_frame = [&] {
		const Uint64 now = SDL_GetTicks();
		host.begin_frame(static_cast<float>(now - last) / 1000.0f);
		last = now;
		// The producer submits before window recording, never from inside a widget draw.
		if (host.should_render_slot(host.slots().front()) && !title.refresh(ui.get(), app.vgctx)) {
			std::fprintf(stderr, "Cannot render the title as a gradient: %s\n", SDL_GetError());
			return -1;
		}
		host.draw_all();
		return host.end_frame();
	};
	int result = 0;
	if (self_test) {
		result = test_gradient_title(app, window, ui.get(), state, title, draw_frame) ? 0 : 1;
	}
	else {
		while (app.get_event() >= 0 && !window->pending_close) {
			if (draw_frame() >= 0) continue;
			result = 1;
			break;
		}
	}
	app.wait_gpu();
	window->viewport->ui = nullptr; // The unique_ptr owns the UI, not the viewport.
	return result;
}
