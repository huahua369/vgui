// sample/vgui_runtime_hud.cpp: R1 runtime HUD compositing demo.
//
// Uses vgui the way a 2D/3D game engine would at runtime -- the engine owns
// the frame, vgui draws the overlaying HUD.  A phase0 3D scene (rotating cube
// ring) renders first; the HUD on top is a regular retained vgui tree:
// vitals (progress), a minimap with live markers, a crosshair and a hotbar
// with per-frame cooldown bars, all bound to simulated game state each frame.
//
// Two HUD compositing modes, toggled with M (see docs/runtime_roadmap.md R1):
//   A "load-op": the engine blits the scene into the swapchain inside vgpu's
//                command buffer, then the HUD pass runs with
//                vg_fbo_t::clear = false and blends on top.
//   B "offscreen": the HUD renders into its own FBO in the same submission;
//                the engine then samples the HUD color texture as a
//                full-screen image in a composite pass (the "UI as engine
//                texture" path).
//
// All vgpu passes of a frame go through ONE vgpu_render_frame call, so shared
// uploads and dependent passes stay ordered inside the same command buffer.
//
// The screen HUD is loaded from an editor design or delivery package; the host
// supplies safe-area insets, simulation values, action handlers and custom
// minimap markers. The design owns the minimap backdrop, grid and placement.
// An independent design supplies the UI drawn on the world-space billboard.
// Run with --smoke to render both modes or --check-design for a no-window check.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "pch.h"
#include "ovg_main.h"
#include <SDL3/SDL.h>
#include <vgui/backend/vgui_sdl3.h>
#include <vgui/vgui.h>
#include <ovg_fonts.h>

#include "phase0_renderer.h"
#include "delivery.h"
#include "runtime.h"
#include "ui_json_images.h"

namespace ui = vgui::ui_design;
namespace fs = std::filesystem;

static constexpr int kInitialWidth = 1280;
static constexpr int kInitialHeight = 800;
static constexpr int kEntityCount = 12;
static constexpr float kEntityCenterY = 0.5f, kEntityHalfExtent = 0.8f, kNameplateAnchorY = 1.35f;
static constexpr float kHudNearPlane = 0.1f; // Same projection as phase0.
static constexpr int kBillboardWidth = 256, kBillboardHeight = 128;
static constexpr float kBillboardCenter[3] = {0.0f, 3.4f, 0.0f};
static constexpr float kBillboardWorldWidth = 3.2f, kBillboardWorldHeight = 1.6f;
static constexpr char kArenaHealth[] = "arena.hp_ratio", kArenaMana[] = "arena.mana_ratio";
enum plate_field { plate_name, plate_health, plate_mana, plate_selected };
static constexpr std::array<std::string_view, 4> kPlateFields{
	"entity.name", "entity.hp_ratio", "entity.mana_ratio", "entity.selected"};
static constexpr std::array<std::string_view, 4> kPlateBindings{
	"bind_text", "bind_value", "bind_value", "bind_visible"};
enum selection_field { selection_active, selection_name, selection_health, selection_mana };
static constexpr std::array<std::pair<std::string_view, ui::value_type>, 4> kSelectionFields{{
	{"selection.active", ui::value_type::boolean}, {"selection.name", ui::value_type::text},
	{"selection.hp_ratio", ui::value_type::number}, {"selection.mana_ratio", ui::value_type::number}
}};
static constexpr std::array kSkillActions = {
	"hud.skill.1", "hud.skill.2", "hud.skill.3", "hud.skill.4", "hud.skill.5", "hud.skill.6"
};
static constexpr char kPauseDialog[] = "pause_dialog";
static constexpr char kSafeAreaText[] = "hud.safe_area.current";
static constexpr std::array<std::pair<std::string_view, int>, 3> kSafeAreaLevels{{
	{"hud.safe_area.0", 0}, {"hud.safe_area.60", 60}, {"hud.safe_area.100", 100}
}};
enum hud_progress_index { hp_progress, shield_progress, ult_progress, first_skill_progress };

struct hud_progress
{
	const char* id;
	const char* key;
	vgui_widget* widget = nullptr;
	bool bound = false;

	void set(ui::runtime& design, float ratio) const
	{
		if (!bound)
			vgui_widget_set_value(widget, ratio); // Older HUD designs have no field.
		else if (!design.set_data(key, ui::value{static_cast<double>(ratio)}))
			std::fprintf(stderr, "hud: cannot update data field '%s'\n", key);
	}
};

struct hud_input
{
	ui::embedded_delivery content;
	fs::path project_root;
	bool embedded = false;
};

static bool read_design(const fs::path& source, hud_input& input, ui::diagnostic& error)
{
	std::error_code ec;
	if (fs::is_directory(source, ec))
	{
		input.project_root = source;
		return ui::read_delivery(source, input.content.design, &error);
	}
	input.embedded = source.native().ends_with(fs::path(ui::json_delivery_suffix).native());
	if (input.embedded) return ui::read_json_delivery(source, input.content, &error);
	input.project_root = source.has_parent_path() ? source.parent_path() : fs::path(".");
	return ui::read_document(source, input.content.design, &error);
}

struct hud_mount_assets
{
	const hud_input& input;
	font_cache_cx* fonts;
	std::string_view surface;
	vgui_sample::json_image_decoder images;
	std::size_t font_bytes = 0;
};

using hud_insets = std::array<int, 4>; // Logical left, top, right, bottom.

struct hud_actions
{
	std::array<bool, kSkillActions.size()> skills{};
	bool ultimate = false;
	std::optional<int> selection; // -1 clears; no value leaves the selection alone.
};

struct hud_frame_clock
{
	std::optional<Uint64> previous;

	float sample(Uint64 ticks)
	{
		const auto last = std::exchange(previous, ticks);
		return last ? static_cast<float>(ticks - *last) / 1000.f : 0.f;
	}
};

struct hud_state
{
	vgui_context* ui = nullptr;
	std::unique_ptr<ui::runtime> design;
	hud_mount_assets* loading = nullptr; // Only during the synchronous mount.
	std::vector<std::unique_ptr<font_familys_t, decltype(&delete_font_family)>> design_fonts;
	phase0_renderer* renderer = nullptr;

	// HUD widgets bound to simulated game state.
	std::array<hud_progress, first_skill_progress + kSkillActions.size()> progress{{
		{"hp", "player.hp_ratio"},
		{"shield", "player.shield_ratio"},
		{"ult", "player.ult_cooldown"},
		{"cooldown1", "skill.1.cooldown"},
		{"cooldown2", "skill.2.cooldown"},
		{"cooldown3", "skill.3.cooldown"},
		{"cooldown4", "skill.4.cooldown"},
		{"cooldown5", "skill.5.cooldown"},
		{"cooldown6", "skill.6.cooldown"},
	}};
	vgui_widget* status = nullptr;
	vgui_widget* pause_dialog = nullptr;
	hud_actions pending;

	// R4-2 demo: radial ultimate cooldown + safe-area cycling.
	float ult_cd = 0.0f;
	std::size_t safe_confirmed = 0;
	std::optional<std::size_t> safe_draft; // Engaged only during this opening of pause_dialog.
	bool safe_text_bound = false;
	std::optional<std::pair<std::size_t, std::size_t>> shown_safe_area;
	std::optional<hud_insets> pending_safe_area;

	// World-anchored nameplates: name + health bar + mana bar per entity,
	// projected from world space onto the screen every frame.
	std::unique_ptr<ui::runtime> plate_design;
	struct nameplate
	{
		vgui_widget* anchor = nullptr;
		std::array<std::string, kPlateFields.size()> fields;
	};
	std::array<nameplate, kEntityCount> plates;
	float plate_width = 0, plate_height = 0;
	float ent_hp[kEntityCount] = {};
	float ent_mp[kEntityCount] = {};
	int selected = -1;
	std::array<bool, kSelectionFields.size()> selection_bound{};
	float cam_eye[3] = { 0.0f, 6.5f, 9.0f };
	float cam_target[3] = { 0.0f, 0.0f, 0.0f };
	float cam_fov = 50.0f;

	// Simulation state (stands in for the game).
	float time = 0.0f;
	float hp_value = 1.0f;
	float shield_value = 0.5f;
	float skill_cd[6] = {};
	float ent_x[kEntityCount] = {};
	float ent_z[kEntityCount] = {};
	int frames = 0;

	// HUD compositing mode: 0 = load-op direct, 1 = offscreen texture.
	int mode = 0;
	bool quit = false;

	int last_w = 0;
	int last_h = 0;

	// Mode B offscreen target: the rendered HUD, borrowed as a texture.
	vg_fbo_t ui_fbo{};
	ovg_texture_t ui_tex{};
	bool ui_tex_ready = false;

	// R5-1 world panel: its own tiny UI context rendered into an offscreen
	// target; phase0 samples that texture on a world-space billboard.
	vgui_context* panel_ui = nullptr;
	std::unique_ptr<ui::runtime> panel_design;
};

// ---------------------------------------------------------------------------
// HUD custom widgets
// ---------------------------------------------------------------------------

static constexpr float kMinimapSpan = 18.0f; // World X/Z from -9 to +9.

static void paint_minimap_markers(ovg_ctx_cb* cb, rvg_t* vg, const hud_state& st,
	float cx, float cy, float scale_x, float scale_z)
{
	cb->set_source_rgba(vg, 0.95f, 0.30f, 0.25f, 1.0f);
	for (int i = 0; i < kEntityCount; ++i)
		cb->circle(vg, cx + st.ent_x[i] * scale_x, cy + st.ent_z[i] * scale_z, 3.0f);
	cb->fill(vg);

	cb->set_source_rgba(vg, 0.40f, 0.90f, 1.0f, 1.0f);
	cb->move_to(vg, cx, cy - 6.0f);
	cb->line_to(vg, cx - 4.5f, cy + 5.0f);
	cb->line_to(vg, cx + 4.5f, cy + 5.0f);
	cb->close_path(vg);
	cb->fill(vg);
}

static void draw_minimap_markers(vgui_widget*, ovg_ctx_cb* cb, rvg_t* vg,
	float x, float y, float w, float h, float, void* user)
{
	paint_minimap_markers(cb, vg, *static_cast<const hud_state*>(user),
		x + w * 0.5f, y + h * 0.5f, w / kMinimapSpan, h / kMinimapSpan);
}

static void draw_legacy_minimap(vgui_widget*, ovg_ctx_cb* cb, rvg_t* vg,
	float x, float y, float w, float h, float, void* user)
{
	// Backdrop: translucent dark plate so the 3D scene stays visible.
	cb->set_source_rgba(vg, 0.05f, 0.07f, 0.10f, 0.72f);
	cb->rectangle(vg, x, y, w, h);
	cb->fill(vg);

	// Grid: one line every 3 world units.
	const float scale = w / kMinimapSpan; // Old templates used the width for both axes.
	const float cx = x + w * 0.5f, cy = y + h * 0.5f;
	cb->set_source_rgba(vg, 1.0f, 1.0f, 1.0f, 0.10f);
	cb->set_line_width(vg, 1.0f);
	for (int g = -6; g <= 6; g += 3)
	{
		if (g == 0) continue;
		const float gx = cx + g * scale, gy = cy + g * scale;
		cb->move_to(vg, gx, y);
		cb->line_to(vg, gx, y + h);
		cb->move_to(vg, x, gy);
		cb->line_to(vg, x + w, gy);
	}
	cb->stroke(vg);

	paint_minimap_markers(cb, vg, *static_cast<const hud_state*>(user), cx, cy, scale, scale);
}

// Compatibility for older designs that delegated the whole reticle to the host.
static void draw_legacy_crosshair(vgui_widget*, ovg_ctx_cb* cb, rvg_t* vg,
	float x, float y, float w, float h, float, void*)
{
	const float cx = x + w * 0.5f, cy = y + h * 0.5f;
	const float gap = 5.0f, len = 7.0f;
	cb->set_source_rgba(vg, 1.0f, 1.0f, 1.0f, 0.85f);
	cb->set_line_width(vg, 1.5f);
	cb->move_to(vg, cx - gap - len, cy); cb->line_to(vg, cx - gap, cy);
	cb->move_to(vg, cx + gap, cy);       cb->line_to(vg, cx + gap + len, cy);
	cb->move_to(vg, cx, cy - gap - len); cb->line_to(vg, cx, cy - gap);
	cb->move_to(vg, cx, cy + gap);       cb->line_to(vg, cx, cy + gap + len);
	cb->stroke(vg);
	cb->circle(vg, cx, cy, 1.4f);
	cb->fill(vg);
}

// ---------------------------------------------------------------------------
// Input: M toggles the compositing mode, Q/W/E/R/T/Y use hotbar skills
// (TAB itself is consumed by the core as the focus-traversal key, so app key
// handlers never see it.)
// ---------------------------------------------------------------------------

static const char kSkillKeys[6] = { 'Q', 'W', 'E', 'R', 'T', 'Y' };
static void activate_skill(hud_state* st, int slot)
{
	st->skill_cd[slot] = 3.0f;
	// R4-2 floating text demo: report the fresh cooldown above the slot.
	float x, y, width, height;
	vgui_widget_get_rect(st->progress[first_skill_progress + slot].widget, &x, &y, &width, &height);
	vgui_spawn_float_text(st->ui, x + width * 0.5f, y - 6.0f, "3.0s", 0xFFFFE080, 1.2f, 26.0f);
}

static int pick_unit(const hud_state* st, float mx, float my);

static bool game_paused(const hud_state* st)
{
	return st->pause_dialog && vgui_modal_panel(st->ui) == st->pause_dialog;
}

static void on_hud_action(std::string_view id, std::string_view action, void* user) noexcept
{
	auto* st = static_cast<hud_state*>(user);
	for (std::size_t i = 0; i < kSkillActions.size(); ++i)
	{
		if (action != kSkillActions[i]) continue;
		st->pending.skills[i] = true;
		return;
	}
	if (!action.starts_with("hud.safe_area.") || !st->safe_draft || !game_paused(st)) return;
	auto* source = st->design->widget(id);
	if (!source || vgui_widget_get_kind(source) != VGUI_BUTTON) return;
	auto* ancestor = vgui_widget_get_parent(source);
	while (ancestor && ancestor != st->pause_dialog) ancestor = vgui_widget_get_parent(ancestor);
	if (!ancestor) return;

	// Keep the order of actions in this input batch, without touching layout.
	if (action == "hud.safe_area.apply")
		st->safe_confirmed = *st->safe_draft;
	else
		for (std::size_t i = 0; i < kSafeAreaLevels.size(); ++i)
			if (action == kSafeAreaLevels[i].first) st->safe_draft = i;
}

// R5-2: clicks that miss every HUD widget land on the root panel; unproject
// them into the scene and select the entity under the cursor.  Right click
// clears the selection.  Nameplates are input-disabled so clicks over them
// also end up here.
static void on_root_event(vgui_widget*, const vgui_event* e, void* user)
{
	hud_state* st = static_cast<hud_state*>(user);
	if (e->type != VGUI_EVENT_CLICK)
		return;
	if (e->button == 3)
	{
		st->pending.selection = -1;
		return;
	}
	if (e->button == 1)
	{
		// Pick with the camera/viewport of the click, not of the next frame.
		const int hit = pick_unit(st, e->x, e->y);
		if (hit >= 0)
			st->pending.selection = hit;
	}
}

static int on_key(vgui_context*, int key, int down, int, void* user)
{
	hud_state* st = static_cast<hud_state*>(user);
	if (!down) return 0;
	if (key == 'M')
	{
		st->mode = st->mode ? 0 : 1;
		return 1;
	}
	// vgui_input_key uppercases a-z, so the handler sees 'Q'..'Y'.
	for (int i = 0; i < 6; ++i)
	{
		if (key == (int)(unsigned char)kSkillKeys[i])
		{
			st->pending.skills[i] = true;
			return 1;
		}
	}
	if (key == 'U')
	{
		st->pending.ultimate = true;
		return 1;
	}
	if (key == 'B')
	{
		st->safe_confirmed = (st->safe_confirmed + 1) % kSafeAreaLevels.size();
		return 1;
	}
	return 0;
}

// ---------------------------------------------------------------------------
// HUD tree
// ---------------------------------------------------------------------------

static bool layout_hud(hud_state* st, int width, int height)
{
	if (!st->pending_safe_area && st->last_w == width && st->last_h == height) return true;
	// Apply safe-area changes after input dispatch, even at the same viewport size.
	if (st->pending_safe_area)
	{
		const auto [left, top, right, bottom] = *st->pending_safe_area;
		vgui_context_set_safe_area(st->ui, left, top, right, bottom);
	}
	if (!st->design->layout({width, height, 1.0f})) return false;
	if (!st->plate_design->layout({width, height, 1.0f})) return false;
	st->pending_safe_area.reset();
	st->last_w = width;
	st->last_h = height;
	return true;
}

static bool show_hud_safe_area(hud_state* st)
{
	const auto effective = st->safe_draft.value_or(st->safe_confirmed);
	const auto display = std::pair{effective, st->safe_confirmed};
	if (st->shown_safe_area == display) return true;

	const int inset = kSafeAreaLevels[effective].second;
	const hud_insets target{inset, inset, inset, inset};
	hud_insets actual{};
	vgui_context_get_safe_area(st->ui, &actual[0], &actual[1], &actual[2], &actual[3]);
	if (actual != target) st->pending_safe_area = target;

	if (st->safe_text_bound)
	{
		const auto saved = kSafeAreaLevels[st->safe_confirmed].second;
		char text[80];
		if (effective == st->safe_confirmed)
			std::snprintf(text, sizeof(text), "HUD safe area: %d px", inset);
		else
			std::snprintf(text, sizeof(text), "Preview: %d px (confirmed: %d px)", inset, saved);
		if (!st->design->set_data(kSafeAreaText, ui::value{std::string(text)})) return false;
	}
	if (st->pending_safe_area)
	{
		if (!layout_hud(st, st->last_w, st->last_h)) return false;
	}
	else if (st->safe_text_bound)
		vgui_layout(st->ui); // Confirm can change the readout without changing the insets.
	st->shown_safe_area = display;
	return true;
}

static font_familys_t* load_hud_font(std::string_view key, const fs::path& path, void* user)
{
	auto* st = static_cast<hud_state*>(user);
	auto& assets = *st->loading;
	if (!assets.fonts) return nullptr;
	const std::string alias = key == "builtin.sans" ? "HudBundled" :
		std::string(assets.surface) + ".design." + std::string(key);
	if (key != "builtin.sans")
	{
		const auto file = path.empty() ? fs::u8path(VGUI_SOURCE_DIR) / "sample/res/fonts/DesignerSansSC.ttf" : path;
		constexpr std::size_t max_font_file = 16u << 20, max_font_bytes = 64u << 20;
		auto bytes = vgui_sample::read_asset(file, std::min(max_font_file, max_font_bytes - assets.font_bytes));
		assets.font_bytes += bytes.size();
		if (bytes.empty() || !load_font_from_memory(assets.fonts, bytes.data(), (long)bytes.size(), alias.c_str()))
			return nullptr;
	}
	std::unique_ptr<font_familys_t, decltype(&delete_font_family)> family(
		new_font_family(assets.fonts, alias.c_str(), nullptr), delete_font_family);
	if (!family || family->count <= 0) return nullptr;
	return st->design_fonts.emplace_back(std::move(family)).get();
}

static bool mount_design(hud_state* st, ui::runtime& design, const ui::document& document, const hud_input& input,
	font_cache_cx* cache, const char* surface, ui::runtime_bindings::action_handler on_action = nullptr)
{
	ui::runtime_bindings bindings;
	bindings.project_root = input.project_root;
	bindings.user = st;
	bindings.load_font = load_hud_font;
	bindings.on_action = on_action;
	if (input.embedded)
		bindings.load_embedded_image = [](vgui_context* ctx, std::string_view key, void* user) -> vgui_texture* {
			auto& assets = *static_cast<hud_state*>(user)->loading;
			const auto it = assets.input.content.images.find(key);
			return it == assets.input.content.images.end() ? nullptr :
				assets.images.load(ctx, std::span<const std::uint8_t>(it->second));
		};
	else
		bindings.load_image = [](vgui_context* ctx, std::string_view, const fs::path& file, void* user) {
			return static_cast<hud_state*>(user)->loading->images.load(ctx, file);
		};
	ui::diagnostic error;
	bool mounted = false;
	{
		hud_mount_assets assets{input, cache, surface, {}, 0};
		st->loading = &assets;
		mounted = design.mount(document, 1, bindings, &error);
		st->loading = nullptr;
	} // Drop loader refs; the mounted widgets retain assigned textures.
	if (!mounted)
	{
		std::fprintf(stderr, "%s: cannot mount design (%s): %s\n", surface, error.path.c_str(), error.message.c_str());
		return false;
	}
	for (const auto& warning : design.diagnostics())
		std::fprintf(stderr, "%s: resource warning (%s): %s\n", surface, warning.path.c_str(), warning.message.c_str());
	return true;
}

static std::string unit_name(int index)
{
	char name[24];
	std::snprintf(name, sizeof(name), "Unit %02d", index + 1);
	return name;
}

static bool publish_selection(hud_state* st)
{
	const auto set = [&](selection_field field, std::optional<ui::value> value) {
		return !st->selection_bound[field] ||
			st->design->set_data(kSelectionFields[field].first, std::move(value), ui::data_update::immediate);
	};
	const int index = st->selected;
	if (index < 0)
		return set(selection_active, ui::value{false}) && set(selection_name, std::nullopt) &&
			set(selection_health, std::nullopt) && set(selection_mana, std::nullopt);
	// HUD details belong to the selection, not to the nameplate's visibility.
	return set(selection_active, ui::value{true}) && set(selection_name, ui::value{unit_name(index)}) &&
		set(selection_health, ui::value{static_cast<double>(st->ent_hp[index])}) &&
		set(selection_mana, ui::value{static_cast<double>(st->ent_mp[index])});
}

static bool build_nameplates(hud_state* st, const hud_input& input, font_cache_cx* cache)
{
	const auto& source = input.content.design;
	const auto& root = source.nodes.at(source.root);
	const auto prop = [&](std::string_view key) -> const ui::value& {
		const auto it = root.props.find(key);
		return it != root.props.end() ? it->second : ui::find_property(root.type, key)->default_value;
	};
	const auto number = [&](std::string_view key) { return std::get<double>(prop(key)); };
	const auto width = number("width"), height = number("height");
	if (width <= 0 || height <= 0 || number("x") != 0 || number("y") != 0 ||
		number("margin_left") != 0 || number("margin_top") != 0 ||
		number("margin_right") != 0 || number("margin_bottom") != 0 ||
		number("min_width") > width || number("min_height") > height ||
		(number("max_width") > 0 && number("max_width") < width) ||
		(number("max_height") > 0 && number("max_height") < height) ||
		std::get<std::string>(prop("anchor_x")) != "start" ||
		std::get<std::string>(prop("anchor_y")) != "start" ||
		std::get<bool>(prop("anchor_safe_area")))
	{
		std::fputs("nameplate: root needs positive width and height at (0,0), default anchors, no margins or size overrides\n", stderr);
		return false;
	}
	if (source.nodes.size() > (ui::max_nodes - 1) / kEntityCount - 1)
	{
		std::fputs("nameplate: template exceeds the node limit after instancing\n", stderr);
		return false;
	}

	constexpr std::array<std::string_view, 6> supported{"panel", "label", "progress", "image", "gradient", "separator"};
	std::array<bool, kPlateFields.size()> bound{};
	std::map<std::string, std::string, std::less<>> node_ids;
	for (const auto& [id, item] : source.nodes)
	{
		if (ui::is_modal_panel(item) || std::ranges::find(supported, item.type) == supported.end())
		{
			std::fprintf(stderr, "nameplate: '%s' must use a non-interactive display control\n", id.c_str());
			return false;
		}
		for (const auto& binding : ui::data_bindings())
		{
			const auto it = item.props.find(binding.key);
			if (it == item.props.end()) continue;
			const auto field = std::ranges::find(kPlateFields, std::get<std::string>(it->second));
			if (field == kPlateFields.end()) continue;
			const auto slot = static_cast<std::size_t>(field - kPlateFields.begin());
			if (binding.key != kPlateBindings[slot] || (slot == plate_selected &&
				(id == source.root || (item.type != "panel" && item.type != "gradient"))))
			{
				std::fprintf(stderr, "nameplate: invalid binding target for '%s' on '%s'\n", field->data(), id.c_str());
				return false;
			}
			bound[slot] = true;
		}
		node_ids.emplace(id, std::to_string(node_ids.size()));
	}
	for (std::size_t k = 0; k < bound.size(); ++k)
		if (!bound[k])
		{
			std::fprintf(stderr, "nameplate: missing %s for '%s'\n", kPlateBindings[k].data(), kPlateFields[k].data());
			return false;
		}

	const ui::node layer{"panel", "", {
		{"layout", std::string("absolute")}, {"background", std::string("#00000000")},
		{"border_width", 0.0}, {"input_enabled", false}}, {}};
	ui::document expanded{"nameplates", {}, source.resources};
	auto& overlay = expanded.nodes.emplace(expanded.root, layer).first->second;
	for (std::size_t i = 0; i < st->plates.size(); ++i)
	{
		auto& instance = st->plates[i];
		const auto anchor_id = "plate." + std::to_string(i);
		const auto prefix = anchor_id + ".";
		for (std::size_t k = 0; k < kPlateFields.size(); ++k)
			instance.fields[k] = prefix + std::string(kPlateFields[k]);

		overlay.children.push_back(anchor_id);
		auto& anchor = expanded.nodes.emplace(anchor_id, layer).first->second;
		anchor.props["width"] = width;
		anchor.props["height"] = height;
		anchor.props["visible"] = false; // No projected position before the first simulation tick.
		anchor.children.push_back(prefix + node_ids.at(source.root));

		for (const auto& [id, prototype] : source.nodes)
		{
			auto item = prototype;
			for (auto& child : item.children) child = prefix + node_ids.at(child);
			std::erase_if(item.props, [](const auto& p) { return p.first.starts_with("nav_"); });
			for (const auto& binding : ui::data_bindings())
			{
				const auto it = item.props.find(binding.key);
				if (it == item.props.end()) continue;
				const auto field = std::ranges::find(kPlateFields, std::get<std::string>(it->second));
				if (field == kPlateFields.end()) item.props.erase(it); // Leave the authored fallback.
				else it->second = instance.fields[static_cast<std::size_t>(field - kPlateFields.begin())];
			}
			if (id == source.root) item.props.try_emplace("background", std::string("#00000000"));
			// Pointer input is blocked by the overlay; Tab checks each descendant separately.
			item.props["focusable"] = std::string("no");
			expanded.nodes.emplace(prefix + node_ids.at(id), std::move(item));
		}
	}

	st->plate_design = std::make_unique<ui::runtime>(st->ui);
	if (!mount_design(st, *st->plate_design, expanded, input, cache, "nameplate")) return false;
	st->plate_width = static_cast<float>(width);
	st->plate_height = static_cast<float>(height);
	for (std::size_t i = 0; i < st->plates.size(); ++i)
	{
		auto& instance = st->plates[i];
		instance.anchor = st->plate_design->widget(overlay.children[i]);
		if (!st->plate_design->set_data(instance.fields[plate_name], ui::value{unit_name(static_cast<int>(i))}) ||
			!st->plate_design->set_data(instance.fields[plate_selected], ui::value{false}))
			return false;
	}
	return true;
}

static bool build_hud(hud_state* st, const hud_input& input, const hud_input& nameplate,
	font_cache_cx* cache, font_familys_t* family)
{
	st->ui = vgui_create(family, 16.0f);
	if (!st->ui) return false;
	// Nameplates draw below the HUD and its overlays; they never compete for input.
	if (!build_nameplates(st, nameplate, cache)) return false;
	st->design = std::make_unique<ui::runtime>(st->ui);
	const auto& document = input.content.design;
	if (!mount_design(st, *st->design, document, input, cache, "hud", on_hud_action)) return false;

	if (const auto pause = document.nodes.find(kPauseDialog);
		pause != document.nodes.end() && ui::is_modal_panel(pause->second))
		st->pause_dialog = st->design->widget(kPauseDialog);

	const auto require = [&](const char* id, vgui_widget_kind kind) -> vgui_widget* {
		auto* w = st->design->widget(id);
		if (w && vgui_widget_get_kind(w) == kind) return w;
		std::fprintf(stderr, "hud: missing or incompatible widget ID '%s'\n", id);
		return nullptr;
	};
	auto* root = vgui_root(st->ui);
	auto* page = st->design->widget(document.root);
	const auto& root_props = document.nodes.at(document.root).props;
	const auto root_number = [&](const char* key) {
		const auto it = root_props.find(key);
		return it == root_props.end() ? 0.0f : (float)std::get<double>(it->second);
	};
	for (const auto* key : {"x", "y", "width", "height"})
		if (root_number(key) != 0.0f)
		{
			std::fprintf(stderr, "hud: root must fill the viewport at (0, 0); set '%s' to zero\n", key);
			return false;
		}
	if (const auto it = root_props.find("layout"); it != root_props.end() && std::get<std::string>(it->second) != "absolute")
	{
		std::fprintf(stderr, "hud: root must use absolute layout\n");
		return false;
	}
	const auto fields = ui::data_fields(document);
	const auto safe_text = fields.find(kSafeAreaText);
	st->safe_text_bound = safe_text != fields.end() && safe_text->second == ui::value_type::text;
	for (std::size_t i = 0; i < kSelectionFields.size(); ++i)
	{
		const auto [key, type] = kSelectionFields[i];
		const auto it = fields.find(key);
		st->selection_bound[i] = it != fields.end() && it->second == type;
	}
	if (!publish_selection(st)) return false;
	for (auto& field : st->progress)
	{
		field.widget = require(field.id, VGUI_PROGRESS);
		if (!field.widget) return false;
		const auto& props = document.nodes.at(field.id).props;
		const auto prop = props.find("bind_value");
		const std::string_view declared = prop == props.end() ?
			std::string_view{} : std::string_view(std::get<std::string>(prop->second));
		field.bound = declared == field.key;
		// Only an undeclared field and an unbound widget qualify for the
		// legacy direct setter.
		if (!field.bound && (!declared.empty() || fields.contains(field.key)))
		{
			std::fprintf(stderr, "hud: widget '%s' has an incompatible binding; expected bind_value '%s'\n",
				field.id, field.key);
			return false;
		}
	}
	st->status = require("status", VGUI_LABEL);
	if (!st->status) return false;

	auto* minimap = require("minimap", VGUI_PANEL);
	auto* crosshair = require("crosshair", VGUI_PANEL);
	if (!minimap || !crosshair) return false;

	// JSON owns the bounds of the engine's custom draws.
	const auto add_canvas = [&](vgui_widget* panel, vgui_custom_draw_fn draw) {
		auto* canvas = vgui_widget_add(panel, VGUI_CUSTOM, nullptr);
		vgui_widget_set_grow(canvas, 1.0f);
		vgui_widget_set_align_self(canvas, VGUI_ALIGN_STRETCH);
		vgui_custom_set_draw(canvas, draw, st);
		return canvas;
	};
	const auto stretch = [](vgui_widget* canvas) {
		vgui_widget_set_anchor(canvas, VGUI_ANCHOR_STRETCH, VGUI_ANCHOR_STRETCH, 0, 0, 0);
	};
	if (const auto plot_node = document.nodes.find("minimap_plot"); plot_node != document.nodes.end())
	{
		auto* plot = st->design->widget("minimap_plot");
		const auto& props = plot_node->second.props;
		const auto layout = props.find("layout");
		if (!plot || vgui_widget_get_kind(plot) != VGUI_PANEL || vgui_widget_get_parent(plot) != minimap ||
			(layout != props.end() && std::get<std::string>(layout->second) != "absolute"))
		{
			std::fputs("hud: 'minimap_plot' must be an absolute-layout panel directly under 'minimap'\n", stderr);
			return false;
		}
		// Append after the grid. Hidden or deleted grid layers must not bring back the old artwork.
		auto* markers = add_canvas(plot, draw_minimap_markers);
		stretch(markers);
		// VGUI_CUSTOM inherits panel chrome and keyboard focus by default.
		vgui_widget_set_background(markers, 0);
		vgui_widget_set_border(markers, 0, 0);
		vgui_widget_set_focusable(markers, 0);
		vgui_widget_set_input_enabled(markers, 0);
	}
	else
		add_canvas(minimap, draw_legacy_minimap);
	// Authored marks replace the legacy drawing, even if they are all hidden.
	if (document.nodes.at("crosshair").children.empty())
		stretch(add_canvas(crosshair, draw_legacy_crosshair));

	// R5-2 world picking: clicks that miss every widget land on the root
	// panel; the handler unprojects them into the scene and selects the
	// entity under the cursor.  Right click clears the selection.
	vgui_widget_on_event(root, on_root_event, st);
	vgui_widget_on_event(page, on_root_event, st); // The loaded panel covers the built-in root.

	vgui_context_add_key_handler(st->ui, on_key, st);
	if (!layout_hud(st, kInitialWidth, kInitialHeight) || !show_hud_safe_area(st)) return false;
	st->design->focus_default();
	vgui_update(st->ui, 0.0f);
	return true;
}

static bool build_billboard(hud_state* st, const hud_input& input, font_cache_cx* cache, font_familys_t* family)
{
	st->panel_ui = vgui_create(family, 16.0f);
	if (!st->panel_ui) return false;
	st->panel_design = std::make_unique<ui::runtime>(st->panel_ui);
	if (!mount_design(st, *st->panel_design, input.content.design, input, cache, "billboard")) return false;
	for (const auto* key : {kArenaHealth, kArenaMana})
	{
		const auto field = st->panel_design->inspect_data(key);
		if (!field || field->type != ui::value_type::number || field->targets.empty())
		{
			std::fprintf(stderr, "billboard: expected a numeric progress binding for '%s'\n", key);
			return false;
		}
	}
	return st->panel_design->layout({kBillboardWidth, kBillboardHeight, 1.0f}).has_value();
}

static bool publish_billboard(hud_state* st)
{
	double hp = 0.0, mana = 0.0;
	for (int i = 0; i < kEntityCount; ++i)
	{
		hp += st->ent_hp[i];
		mana += st->ent_mp[i];
	}
	// The design can reorder or duplicate the meters; the host only knows fields.
	return st->panel_design->set_data(kArenaHealth, ui::value{hp / kEntityCount}) &&
		st->panel_design->set_data(kArenaMana, ui::value{mana / kEntityCount});
}

static void destroy_hud(hud_state* st)
{
	st->design.reset(); // Mounted widgets borrow the context and the fonts.
	st->plate_design.reset();
	st->panel_design.reset();
	vgui_destroy(st->ui);
	vgui_destroy(st->panel_ui);
	st->design_fonts.clear();
}

// Match the phase0 camera (RH_ZO projection with a Y flip).
static glm::mat4 hud_projection(const hud_state* st, int cw, int ch)
{
	return glm::perspectiveRH_ZO(glm::radians(st->cam_fov),
		ch > 0 ? (float)cw / (float)ch : 1.0f, kHudNearPlane, 100.0f)
		* glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, -1.0f, 1.0f));
}

static glm::mat4 hud_view(const hud_state* st)
{
	return glm::lookAt(
		glm::vec3(st->cam_eye[0], st->cam_eye[1], st->cam_eye[2]),
		glm::vec3(st->cam_target[0], st->cam_target[1], st->cam_target[2]),
		glm::vec3(0.0f, 1.0f, 0.0f));
}

static glm::mat4 build_view_projection(const hud_state* st, int cw, int ch)
{
	return hud_projection(st, cw, ch) * hud_view(st);
}

static glm::vec3 entity_center(const hud_state* st, int index)
{
	return {st->ent_x[index], kEntityCenterY, st->ent_z[index]};
}

static float entity_yaw(const hud_state* st, int index)
{
	return st->time * 0.8f + (float)index;
}

static glm::vec3 nameplate_anchor(const hud_state* st, int index)
{
	return {st->ent_x[index], kNameplateAnchorY, st->ent_z[index]};
}

// The caller checks the projected point or bounds against the viewport.
static bool project_point(glm::vec3 point, const glm::mat4& view_projection, int cw, int ch,
	float* out_x, float* out_y, float* out_depth = nullptr)
{
	const glm::vec4 clip = view_projection * glm::vec4(point, 1.0f);
	if (!std::isfinite(clip.w) || clip.w <= 0.05f)
		return false;
	const float ndc_x = clip.x / clip.w;
	const float ndc_y = clip.y / clip.w;
	*out_x = (ndc_x * 0.5f + 0.5f) * (float)cw;
	*out_y = (ndc_y * 0.5f + 0.5f) * (float)ch;
	// The RH perspective projection stores -view_z in clip.w.
	if (out_depth) *out_depth = clip.w;
	return std::isfinite(*out_x) && std::isfinite(*out_y);
}

static bool project_entity(const hud_state* st, int index, int cw, int ch, float* out_x, float* out_y)
{
	return project_point(nameplate_anchor(st, index), build_view_projection(st, cw, ch), cw, ch, out_x, out_y);
}

static std::optional<ui::pixel_rect> clip_to_viewport(ui::pixel_rect r, int cw, int ch)
{
	const float left = std::max(r.x, 0.0f), top = std::max(r.y, 0.0f);
	const float right = std::min(r.x + r.width, float(cw)), bottom = std::min(r.y + r.height, float(ch));
	if (!(left < right && top < bottom)) return std::nullopt;
	return ui::pixel_rect{left, top, right - left, bottom - top};
}

static bool screen_rects_overlap(const ui::pixel_rect& a, const ui::pixel_rect& b)
{
	return a.x < b.x + b.width && b.x < a.x + a.width &&
		a.y < b.y + b.height && b.y < a.y + a.height;
}

static std::optional<ui::pixel_rect> project_billboard(const glm::mat4& projection,
	const glm::mat4& view_projection, int cw, int ch)
{
	const glm::vec4 clip = view_projection *
		glm::vec4(kBillboardCenter[0], kBillboardCenter[1], kBillboardCenter[2], 1.0f);
	if (!std::isfinite(clip.w) || clip.w <= 0) return std::nullopt;
	const float x = (clip.x / clip.w * 0.5f + 0.5f) * cw;
	const float y = (clip.y / clip.w * 0.5f + 0.5f) * ch;
	// Phase0 aligns the quad to the camera's right and up. All corners
	// share the center's view depth; use the projection before view rotation.
	const float width = std::abs(projection[0][0]) * cw * 0.5f * kBillboardWorldWidth / clip.w;
	const float height = std::abs(projection[1][1]) * ch * 0.5f * kBillboardWorldHeight / clip.w;
	return clip_to_viewport({x - width * 0.5f, y - height * 0.5f, width, height}, cw, ch);
}

static std::optional<float> first_cube_surface(glm::vec3 origin, glm::vec3 direction,
	glm::vec3 center, float yaw, float start, float end)
{
	// Inverse yaw puts the ray into the rendered cube's local axes.
	const float c = std::cos(yaw), s = std::sin(yaw);
	const auto local = [=](glm::vec3 p) {
		return glm::vec3{c * p.x - s * p.z, p.y, s * p.x + c * p.z};
	};
	origin = local(origin - center);
	direction = local(direction);
	float entry = -std::numeric_limits<float>::infinity(), exit = -entry;
	for (int axis = 0; axis < 3; ++axis)
	{
		if (direction[axis] == 0)
		{
			if (std::abs(origin[axis]) > kEntityHalfExtent) return std::nullopt;
			continue; // Parallel to the slab and within it.
		}
		const float a = (-kEntityHalfExtent - origin[axis]) / direction[axis];
		const float b = ( kEntityHalfExtent - origin[axis]) / direction[axis];
		entry = std::max(entry, std::min(a, b));
		exit = std::min(exit, std::max(a, b));
		if (entry > exit) return std::nullopt;
	}
	// Test actual surfaces, not the portion of the ray inside the solid.
	// If the entry is before start, the exit may still lie within [start, end).
	if (entry >= start && entry < end) return entry;
	if (exit >= start && exit < end) return exit;
	return std::nullopt;
}

static bool nameplate_occluded(const hud_state* st, int entity, float depth)
{
	// The segment parameter at the CPU near boundary uses view depth, not distance.
	const float start = kHudNearPlane / depth;
	if (start >= 1.0f) return false;
	const glm::vec3 eye{st->cam_eye[0], st->cam_eye[1], st->cam_eye[2]};
	const auto anchor = nameplate_anchor(st, entity);
	for (int other = 0; other < kEntityCount; ++other)
		if (other != entity &&
			first_cube_surface(eye, anchor - eye, entity_center(st, other), entity_yaw(st, other), start, 1.0f))
			return true;
	return false;
}

struct projected_nameplate
{
	int entity;
	float depth;
	ui::pixel_rect clipped;
};

static std::array<bool, kEntityCount> choose_nameplates(std::span<projected_nameplate> candidates, int selected)
{
	std::ranges::sort(candidates, [selected](const auto& a, const auto& b) {
		if ((a.entity == selected) != (b.entity == selected)) return a.entity == selected;
		if (a.depth != b.depth) return a.depth < b.depth;
		return a.entity < b.entity;
	});
	std::array<bool, kEntityCount> visible{};
	std::array<ui::pixel_rect, kEntityCount> kept{};
	std::size_t count = 0;
	for (const auto& candidate : candidates)
	{
		const auto& a = candidate.clipped;
		if (std::ranges::any_of(std::span{kept}.first(count), [&](const auto& b) {
			return screen_rects_overlap(a, b);
		})) continue;
		visible[candidate.entity] = true;
		kept[count++] = a; // A suppressed plate never blocks another candidate.
	}
	return visible;
}

static bool update_nameplates(hud_state* st, int cw, int ch)
{
	std::array<projected_nameplate, kEntityCount> candidates{};
	std::array<ui::pixel_rect, kEntityCount> positions{};
	const auto projection = hud_projection(st, cw, ch);
	const auto view_projection = projection * hud_view(st);
	// The scene only has a billboard after the first texture submission.
	const auto board = st->frames > 0 ? project_billboard(projection, view_projection, cw, ch) : std::nullopt;
	std::size_t count = 0;
	for (int i = 0; i < kEntityCount; ++i)
	{
		float sx = 0, sy = 0, depth = 0;
		if (!project_point(nameplate_anchor(st, i), view_projection, cw, ch, &sx, &sy, &depth)) continue;
		// Clip for overlap detection only; draw at the original projected position.
		const float x = sx - st->plate_width * 0.5f, y = sy - st->plate_height - 4.0f;
		const ui::pixel_rect bounds{x, y, st->plate_width, st->plate_height};
		const auto clipped = clip_to_viewport(bounds, cw, ch);
		if (!clipped || (board && screen_rects_overlap(*clipped, *board))) continue;
		if (nameplate_occluded(st, i, depth)) continue; // Occluded plates cannot win the screen-space sort.
		positions[i] = bounds;
		candidates[count++] = {i, depth, *clipped};
	}
	const auto visible = choose_nameplates(std::span{candidates}.first(count), st->selected);
	auto& design = *st->plate_design;
	for (int i = 0; i < kEntityCount; ++i)
	{
		const auto& instance = st->plates[i];
		vgui_widget_set_visible(instance.anchor, visible[i]);
		if (visible[i])
			vgui_widget_set_pos(instance.anchor, positions[i].x, positions[i].y);
		if (!design.set_data(instance.fields[plate_health], ui::value{static_cast<double>(st->ent_hp[i])}) ||
			!design.set_data(instance.fields[plate_mana], ui::value{static_cast<double>(st->ent_mp[i])}) ||
			!design.set_data(instance.fields[plate_selected], ui::value{i == st->selected}))
			return false;
	}
	return true;
}

// Pick the closest cube surface on the near-to-far segment.
static int pick_unit(const hud_state* st, float mx, float my)
{
	if (!(mx >= 0 && my >= 0 && mx < st->last_w && my < st->last_h))
		return -1;
	const glm::mat4 inv = glm::inverse(build_view_projection(st,
		st->last_w, st->last_h));
	const float ndc_x = 2.0f * mx / (float)st->last_w - 1.0f;
	const float ndc_y = 2.0f * my / (float)st->last_h - 1.0f;
	// The right-handed ZO projection puts the near/far planes at 0 and 1.
	const glm::vec4 p0 = inv * glm::vec4(ndc_x, ndc_y, 0.0f, 1.0f);
	const glm::vec4 p1 = inv * glm::vec4(ndc_x, ndc_y, 1.0f, 1.0f);
	if (!(p0.w > 0.0f && p1.w > 0.0f))
		return -1;
	const glm::vec3 origin(p0 / p0.w);
	const glm::vec3 direction = glm::vec3(p1 / p1.w) - origin;

	int best = -1;
	float best_t = 1.0f;
	for (int i = 0; i < kEntityCount; ++i)
	{
		if (const auto hit = first_cube_surface(origin, direction, entity_center(st, i),
			entity_yaw(st, i), 0.0f, best_t))
		{
			best_t = *hit;
			best = i;
		}
	}
	return best;
}

static void select_unit(hud_state* st, int index)
{
	// Publish the selection to the template after input dispatch, with the other data.
	st->selected = index;
}

// ---------------------------------------------------------------------------
// Game simulation (stands in for the engine)
// ---------------------------------------------------------------------------

static void simulate(hud_state* st, float delta)
{
	st->time += delta;
	st->hp_value = 0.62f + 0.36f * std::sin(st->time * 0.6f);
	st->shield_value = 0.45f + 0.45f * std::sin(st->time * 0.9f + 1.3f);
	auto& design = *st->design;
	st->progress[hp_progress].set(design, st->hp_value);
	st->progress[shield_progress].set(design, st->shield_value);
	for (std::size_t i = 0; i < kSkillActions.size(); ++i)
	{
		if (st->skill_cd[i] > 0.0f)
			st->skill_cd[i] = std::max(0.0f, st->skill_cd[i] - delta);
		st->progress[first_skill_progress + i].set(design, st->skill_cd[i] / 3.0f);
	}
	if (st->ult_cd > 0.0f)
		st->ult_cd = std::max(0.0f, st->ult_cd - delta);
	st->progress[ult_progress].set(design, st->ult_cd / 5.0f);
	for (int i = 0; i < kEntityCount; ++i)
	{
		const float angle = st->time * 0.4f
			+ (float)i * (6.2831853f / (float)kEntityCount);
		const float radius = 4.5f + 2.0f * std::sin(st->time * 0.23f + (float)i);
		st->ent_x[i] = std::cos(angle) * radius;
		st->ent_z[i] = std::sin(angle) * radius;
		st->ent_hp[i] = 0.5f + 0.45f * std::sin(st->time * 0.7f + (float)i * 0.9f);
		st->ent_mp[i] = 0.5f + 0.45f * std::sin(st->time * 0.45f + (float)i * 1.7f);
	}
}

static bool finish_hud_frame(hud_state* st, bool was_paused, bool drawable,
	std::optional<float> simulation_step = {})
{
	// Escape can close the old session before a queued reopen of the same panel.
	if (!game_paused(st)) st->safe_draft.reset();
	st->design->service_modals();
	const bool paused = game_paused(st);
	if (!paused) st->safe_draft.reset();
	else if (!st->safe_draft) st->safe_draft = st->safe_confirmed;

	const auto actions = std::exchange(st->pending, {});
	if (drawable && !show_hud_safe_area(st)) return false;
	// Buttons defer modal changes; Escape/B may already have closed the modal
	// inside the event pump. Don't carry game input or time across either edge.
	if (!drawable || was_paused || paused) return true;

	for (std::size_t i = 0; i < actions.skills.size(); ++i)
		if (actions.skills[i]) activate_skill(st, static_cast<int>(i));
	if (actions.ultimate) st->ult_cd = 5.0f;
	if (actions.selection) select_unit(st, *actions.selection);
	if (simulation_step) simulate(st, *simulation_step);
	return true;
}

static void feed_scene(hud_state* st)
{
	phase0_instance insts[kEntityCount] = {};
	for (int i = 0; i < kEntityCount; ++i)
	{
		const auto center = entity_center(st, i);
		insts[i].position[0] = center.x;
		insts[i].position[1] = center.y;
		insts[i].position[2] = center.z;
		const float yaw = entity_yaw(st, i);
		insts[i].rotation[1] = std::sin(yaw * 0.5f);
		insts[i].rotation[3] = std::cos(yaw * 0.5f);
		insts[i].scale[0] = insts[i].scale[1] = insts[i].scale[2] = kEntityHalfExtent;
	}
	phase0_renderer_set_instances(st->renderer, insts, kEntityCount);
}

// Blits the completed 3D scene into the swapchain inside vgpu's pending
// command buffer, so the HUD pass that follows stays ordered after it.
static void blit_scene_to_swapchain(vgpu_ctx_t* vgctx, vg_fbo_t* fbo,
	hud_state* st)
{
	SDL_GPUBlitInfo info = {};
	info.source.texture = phase0_renderer_color_texture(st->renderer);
	info.source.w = static_cast<Uint32>(phase0_renderer_width(st->renderer));
	info.source.h = static_cast<Uint32>(phase0_renderer_height(st->renderer));
	info.destination.texture = fbo->swapchain;
	info.destination.w = fbo->width;
	info.destination.h = fbo->height;
	info.load_op = SDL_GPU_LOADOP_DONT_CARE;
	info.filter = SDL_GPU_FILTER_LINEAR;
	SDL_BlitGPUTexture(vgpu_current_command_buffer(vgctx), &info);
}

// Mode B: keep the offscreen HUD target and its borrowed texture in sync with
// the window size.
static void sync_ui_fbo(vgpu_ctx_t* vgctx, hud_state* st, int w, int h)
{
	if (!st->ui_fbo.ctx)
	{
		st->ui_fbo = vgpu_create_fbo(vgctx, w, h, nullptr);
		// Rewritten every frame and sampled later in the same command buffer;
		// cycling avoids a write/write race against the still pending
		// previous frame.
		st->ui_fbo.cycle_target = true;
	}
	else if (st->ui_fbo.width != (uint32_t)w || st->ui_fbo.height != (uint32_t)h)
	{
		vgpu_reset_fbo(&st->ui_fbo, w, h);
		st->ui_fbo.cycle_target = true;
	}
	else
		return;

	// The FBO texture was (re)created: (re)borrow it as an ovg texture.
	if (st->ui_tex_ready)
	{
		SDL_GPUTexture* tex = vgpu_fbo_color_texture(&st->ui_fbo);
		vgpu_texture_update_native(vgctx, &st->ui_tex, tex, w, h,
			vgpu_color_format(vgctx));
		return;
	}
	std::memset(&st->ui_tex, 0, sizeof(st->ui_tex));
	vgpu_texture_init_native(vgctx, &st->ui_tex,
		vgpu_fbo_color_texture(&st->ui_fbo), w, h, vgpu_color_format(vgctx));
	st->ui_tex_ready = true;
}

static void draw_status(hud_state* st, FpsCounter* fps, float upms, float drawms)
{
	char text[160] = {};
	std::snprintf(text, sizeof(text),
		"%s  \xC2\xB7  %d fps  \xC2\xB7  ui %.2f/%.2f ms  \xC2\xB7  M: mode",
		st->mode == 0 ? "mode A: load-op" : "mode B: offscreen",
		fps->get_fps(), upms * 0.001, drawms * 0.001);
	if (st->selected >= 0)
	{
		char sel[32] = {};
		std::snprintf(sel, sizeof(sel), "  \xC2\xB7  sel Unit %02d", st->selected + 1);
		std::strncat(text, sel, sizeof(text) - std::strlen(text) - 1);
	}
	vgui_widget_set_text(st->status, text);
}

// Observe the actual minimap paint rather than inferring it from widget kinds.
struct minimap_paint
{
	int plate_fills = 0, borders = 0, markers = 0, entity_fills = 0, player_fills = 0;
	bool legacy_plate = false, legacy_grid = false, grid_over_markers = false;
	std::vector<ui::pixel_rect> grid;
	std::vector<glm::vec2> legacy_grid_starts;
	glm::vec2 first_marker{};
};

struct minimap_draw_probe
{
	enum class paint { none, solid, legacy_plate, legacy_grid, entity, player };
	inline static minimap_draw_probe* active = nullptr; // Synchronous, single-threaded self-test.
	const std::unique_ptr<ovg_ctx_cb, decltype(&free_ctx_cb)> base{new_ctx_cb(), &free_ctx_cb};
	ovg_ctx_cb trace = *base; // Outlives the tested contexts, which borrow this table.
	minimap_paint result;
	ui::pixel_rect plot{};
	std::optional<ui::pixel_rect> path_rect;
	paint source = paint::none;
	uint32_t argb = 0;
	float line_width = 0;
	int player_vertices = 0;

	minimap_draw_probe()
	{
		trace.rectangle = [](rvg_t* vg, float x, float y, float w, float h) {
			active->path_rect = ui::pixel_rect{x, y, w, h};
			active->base->rectangle(vg, x, y, w, h);
		};
		trace.set_source_color = [](rvg_t* vg, uint32_t color) {
			active->source = paint::solid;
			active->argb = color;
			active->base->set_source_color(vg, color);
		};
		trace.set_source_rgba = [](rvg_t* vg, float r, float g, float b, float a) {
			auto& p = *active;
			p.source = r == .05f && g == .07f && b == .10f && a == .72f ? paint::legacy_plate :
				r == 1.f && g == 1.f && b == 1.f && a == .10f ? paint::legacy_grid :
				r == .95f && g == .30f && b == .25f && a == 1.f ? paint::entity :
				r == .40f && g == .90f && b == 1.f && a == 1.f ? paint::player : paint::none;
			p.base->set_source_rgba(vg, r, g, b, a);
		};
		trace.set_line_width = [](rvg_t* vg, float width) {
			active->line_width = width;
			active->base->set_line_width(vg, width);
		};
		trace.move_to = [](rvg_t* vg, float x, float y) {
			auto& p = *active;
			if (p.source == paint::legacy_grid) p.result.legacy_grid_starts.push_back({x, y});
			if (p.source == paint::player) p.player_vertices = 1;
			p.base->move_to(vg, x, y);
		};
		trace.line_to = [](rvg_t* vg, float x, float y) {
			auto& p = *active;
			if (p.source == paint::player && p.player_vertices > 0) ++p.player_vertices;
			p.base->line_to(vg, x, y);
		};
		trace.circle = [](rvg_t* vg, float x, float y, float radius) {
			auto& p = *active;
			if (p.source == paint::entity && radius == 3.0f && p.result.markers++ == 0)
				p.result.first_marker = {x, y};
			p.base->circle(vg, x, y, radius);
		};
		trace.fill = [](rvg_t* vg) {
			auto& p = *active;
			if (p.source == paint::legacy_plate && p.path_rect && p.covers_plot(*p.path_rect, 0))
				p.result.legacy_plate = true;
			if (p.source == paint::solid && p.path_rect)
			{
				if (p.argb >> 24 && p.covers_plot(*p.path_rect, 0)) ++p.result.plate_fills;
				if (p.argb == 0x1AFFFFFFu)
				{
					p.result.grid.push_back(*p.path_rect);
					p.result.grid_over_markers |= p.result.entity_fills > 0 || p.result.player_fills > 0;
				}
			}
			if (p.source == paint::entity) ++p.result.entity_fills;
			if (p.source == paint::player && p.player_vertices == 3) ++p.result.player_fills;
			p.player_vertices = 0;
			p.path_rect.reset();
			p.base->fill(vg);
		};
		trace.stroke = [](rvg_t* vg) {
			auto& p = *active;
			if (p.source == paint::legacy_grid) p.result.legacy_grid = true;
			if (p.source == paint::solid && p.path_rect && p.covers_plot(*p.path_rect, p.line_width * .5f))
				++p.result.borders;
			p.path_rect.reset();
			p.base->stroke(vg);
		};
	}

	bool covers_plot(ui::pixel_rect box, float inset) const
	{
		return box.x == plot.x + inset && box.y == plot.y + inset &&
			box.width == plot.width - 2 * inset && box.height == plot.height - 2 * inset;
	}

	minimap_paint measure(hud_state& st, ui::pixel_rect area)
	{
		result = {};
		plot = area;
		path_rect.reset();
		source = paint::none;
		player_vertices = 0;
		const std::unique_ptr<rvg_t, decltype(base->destroy_rvg)> vg(base->new_rvg(base->ac), base->destroy_rvg);
		vg->width = st.last_w;
		vg->height = st.last_h;
		active = this;
		vgui_draw(st.ui, &trace, vg.get());
		active = nullptr;
		return std::move(result);
	}
};

static void click_hud(hud_state& st, int button, float x, float y)
{
	vgui_input_mouse_move(st.ui, x, y);
	vgui_input_mouse_down(st.ui, button, x, y, 1);
	vgui_input_mouse_up(st.ui, button, x, y, 1);
}

static void click_hud(hud_state& st, vgui_widget* widget)
{
	float x, y, w, h;
	vgui_widget_get_rect(widget, &x, &y, &w, &h);
	click_hud(st, 1, x + w * .5f, y + h * .5f);
}

static bool hud_safe_area_matches(hud_state& st, int inset, std::string_view text)
{
	hud_insets actual{};
	vgui_context_get_safe_area(st.ui, &actual[0], &actual[1], &actual[2], &actual[3]);
	auto* label = st.design->widget("pause_safe_value");
	return actual == hud_insets{inset, inset, inset, inset} &&
		(text.empty() || (label && vgui_widget_get_text(label) == text));
}

static bool check_hud_safe_area(const hud_input& input, const hud_input& nameplate, bool check_edges)
{
	bool ok = true;
	const auto check = [&](bool pass, const char* message) {
		if (!pass) std::fprintf(stderr, "hud safe area check: %s\n", message);
		ok = ok && pass;
	};
	hud_state st;
	const auto mount = [&](const hud_input& data) { return build_hud(&st, data, nameplate, nullptr, nullptr); };
	if (!mount(input))
	{
		destroy_hud(&st);
		return false;
	}
	const auto widget = [&](std::string_view id) { return st.design->widget(id); };
	const auto commit = [&](bool was_paused, bool drawable = true) {
		check(finish_hud_frame(&st, was_paused, drawable, .25f), "could not finish HUD frame");
	};
	const auto open = [&] { click_hud(st, widget("pause_button")); commit(false); };
	const auto click = [&](std::string_view id) { click_hud(st, widget(id)); };
	const auto key = [&](int code, int mods = 0) { vgui_input_key(st.ui, code, 1, mods); };
	const auto matches = [&](int inset, std::string_view text) { return hud_safe_area_matches(st, inset, text); };
	const auto bounds = [&](std::string_view id) {
		ui::pixel_rect r{};
		vgui_widget_get_rect(widget(id), &r.x, &r.y, &r.width, &r.height);
		return r;
	};
	const auto vitals = bounds("vitals");
	const auto reticle = bounds("crosshair");
	const auto before_time = st.time;
	const auto focused = [&](std::string_view id) {
		return widget(id) && vgui_get_focus(st.ui) == widget(id);
	};
	const auto closed = [&](int inset, std::string_view text) {
		return !game_paused(&st) && focused("skill1") && matches(inset, text);
	};
	open();
	const auto dialog = bounds(kPauseDialog);
	check(game_paused(&st) && focused("pause_close") && matches(0, "HUD safe area: 0 px"),
		"opening must read the default confirmed inset and focus Return");
	key(VGUI_KEY_TAB);
	check(focused("pause_safe_0"), "Tab from Return must start at the first preset");
	key(VGUI_KEY_TAB);
	check(focused("pause_safe_60") && matches(0, "HUD safe area: 0 px"), "focus must not edit the inset");
	key(' ');
	check(matches(0, "HUD safe area: 0 px"), "preset must not change layout inside event dispatch");
	commit(true);
	check(matches(60, "Preview: 60 px (confirmed: 0 px)") && st.safe_confirmed == 0 &&
		bounds("vitals").x == vitals.x + 60 && bounds("vitals").y == vitals.y + 60 &&
		bounds("crosshair").x == reticle.x && bounds("crosshair").y == reticle.y &&
		bounds(kPauseDialog).x == dialog.x && bounds(kPauseDialog).y == dialog.y && st.time == before_time,
		"preview must move anchored HUD only, leaving the confirmed value and scene alone");
	click("pause_safe_apply");
	commit(true);
	check(game_paused(&st) && st.time == before_time && matches(60, "HUD safe area: 60 px"),
		"Apply must update the readout even when geometry is unchanged, without resuming");
	click("pause_safe_100");
	commit(true);
	check(matches(100, "Preview: 100 px (confirmed: 60 px)"), "second preview must not overwrite Apply");
	key(VGUI_KEY_ESCAPE);
	commit(true);
	check(closed(60, "HUD safe area: 60 px") && st.time == before_time, "Escape must restore the last confirmed value");

	if (check_edges)
	{
		check(layout_hud(&st, 1000, 700), "could not resize the view");
		open();
		click("pause_safe_100");
		key(VGUI_KEY_ESCAPE);
		commit(true);
		check(closed(60, "HUD safe area: 60 px"), "a same-batch Escape must discard the unpainted preview");
		open();
		click("pause_safe_0");
		click("pause_safe_apply");
		click("pause_safe_100");
		key(VGUI_KEY_ESCAPE);
		commit(true);
		check(closed(0, "HUD safe area: 0 px"), "a same-batch Apply must save the selected value at the time of Apply");
		open();
		click("pause_safe_apply");
		click("pause_safe_100");
		key(VGUI_KEY_ESCAPE);
		commit(true);
		check(closed(0, "HUD safe area: 0 px"), "Apply before any preview must not keep later input");

		open();
		click("pause_safe_100");
		commit(true);
		key(VGUI_KEY_ESCAPE);
		click("pause_button");
		commit(true);
		check(game_paused(&st) && focused("pause_close") && st.time == before_time &&
			matches(0, "HUD safe area: 0 px"), "same-batch reopen must not inherit the old visible draft");

		const ui::viewport view{st.last_w, st.last_h, 1.0f};
		const auto layout_before = st.design->layout(view);
		click("pause_safe_0");
		commit(true);
		const auto layout_after = st.design->layout(view);
		check(layout_before && layout_after && layout_after->serial == layout_before->serial + 1,
			"a duplicate preset must not run an extra runtime layout");

		click("pause_safe_100");
		click("pause_close");
		commit(true);
		const auto layout_after_return = st.design->layout(view);
		check(layout_after && layout_after_return && layout_after_return->serial == layout_after->serial + 1,
			"same-batch Return must not lay out its unpainted preview");
		check(closed(0, "HUD safe area: 0 px"), "same-batch Return must discard its unpainted preview");
		open();
		click("pause_safe_60");
		click("pause_close"); // Explicit widget close is deferred, unlike Escape.
		click("pause_safe_apply");
		commit(true);
		check(closed(60, "HUD safe area: 60 px"), "an Apply delivered before the deferred close must count");

		open();
		click("pause_safe_100");
		commit(true, false);
		check(matches(60, "HUD safe area: 60 px"), "no swapchain must not materialize a preview");
		click("pause_safe_apply");
		commit(true, false);
		click("pause_safe_0");
		key(VGUI_KEY_ESCAPE);
		commit(true, false);
		check(matches(60, "HUD safe area: 60 px"), "no swapchain must leave layout and readout untouched");
		commit(false);
		check(closed(100, "HUD safe area: 100 px") && st.time == before_time + .25f,
			"drawable recovery must keep the unpainted Apply without replaying the canceled draft");

		key('B');
		commit(false);
		check(matches(0, "HUD safe area: 0 px"), "keyboard B must cycle from the latest confirmed value");
		open();
		// Inject the host-facing action payload to exercise validation even for
		// sources that an authored runtime would not send as normal buttons.
		on_hud_action("pause_safe_0", "hud.safe_area.unknown", &st);
		on_hud_action("skill1", "hud.safe_area.100", &st);
		on_hud_action("pause_safe_value", "hud.safe_area.100", &st);
		commit(true);
		check(matches(0, "HUD safe area: 0 px"), "unknown, outside and non-button sources must be ignored");
	}
	destroy_hud(&st);
	if (!check_edges) return ok;

	auto variant = input;
	auto& nodes = variant.content.design.nodes;
	nodes.at("pause_safe_value").props.erase("bind_text");
	for (const bool wrong_type : {false, true})
	{
		if (wrong_type) nodes.at("skill2").props["bind_enabled"] = std::string(kSafeAreaText);
		hud_state old;
		if (build_hud(&old, variant, nameplate, nullptr, nullptr))
		{
			click_hud(old, old.design->widget("pause_button"));
			finish_hud_frame(&old, false, true);
			click_hud(old, old.design->widget("pause_safe_60"));
			click_hud(old, old.design->widget("pause_safe_apply"));
			const bool applied = finish_hud_frame(&old, true, true);
			const auto text = old.design->inspect_data(kSafeAreaText);
			check(applied && hud_safe_area_matches(old, 60, "HUD safe area: 0 px") &&
				!old.safe_text_bound && old.safe_confirmed == 1,
				"missing or non-text readout must not block Apply");
			check(wrong_type ? text && text->type == ui::value_type::boolean && !text->published : !text,
				"Apply must not publish to a missing or non-text readout field");
		}
		else
			check(false, "could not mount compatible readout fixture");
		destroy_hud(&old);
	}
	nodes.at("skill2").props.erase("bind_enabled");
	nodes.at("pause_close").props.erase("nav_up");
	nodes.at("pause_close").props.erase("nav_left");
	nodes.at(kPauseDialog).children = {"pause_title", "pause_hint", "pause_close"};
	for (const auto id : {"pause_safe_value", "pause_safe_presets", "pause_safe_footer",
		"pause_safe_0", "pause_safe_60", "pause_safe_100", "pause_safe_apply"}) nodes.erase(id);
	hud_state legacy;
	if (build_hud(&legacy, variant, nameplate, nullptr, nullptr))
	{
		vgui_input_key(legacy.ui, 'B', 1, 0);
		finish_hud_frame(&legacy, false, true);
		click_hud(legacy, legacy.design->widget("pause_button"));
		finish_hud_frame(&legacy, false, true);
		check(game_paused(&legacy), "older design must still open its pause menu");
		vgui_input_key(legacy.ui, VGUI_KEY_ESCAPE, 1, 0);
		check(finish_hud_frame(&legacy, true, true) && !game_paused(&legacy) &&
			vgui_get_focus(legacy.ui) == legacy.design->widget("skill1") && hud_safe_area_matches(legacy, 60, {}),
			"older design must still return, focus the skill and preserve keyboard insets");
	}
	else
		check(false, "could not mount the older pause menu");
	destroy_hud(&legacy);
	return ok;
}

static bool check_packaged_hud_safe_area(const hud_input& input, const hud_input& nameplate)
{
	struct temporary_directory
	{
		fs::path path;
		~temporary_directory()
		{
			std::error_code ignored;
			if (!path.empty()) fs::remove_all(path, ignored);
		}
	} temporary;
	std::error_code ec;
	const auto parent = fs::temp_directory_path(ec);
	if (!ec)
	{
		std::random_device random;
		for (int attempt = 0; attempt < 32; ++attempt)
		{
			auto candidate = parent / ("vgui-hud-check-" + std::to_string(random()) + "-" + std::to_string(random()));
			if (fs::create_directory(candidate, ec))
			{
				temporary.path = std::move(candidate);
				break;
			}
			if (ec) break;
		}
	}
	if (temporary.path.empty())
	{
		std::fputs("hud safe area check: could not reserve a package test directory\n", stderr);
		return false;
	}

	const auto directory = temporary.path / "hud";
	const auto package = temporary.path / ("hud" + std::string(ui::json_delivery_suffix));
	const auto& authored = input.content.design;
	ui::diagnostic error;
	hud_input delivered, embedded;
	if (!ui::export_delivery(authored, input.project_root, directory, &error) ||
		!ui::export_json_delivery(authored, input.project_root, package, &error) ||
		!read_design(directory, delivered, error) || !read_design(package, embedded, error))
	{
		std::fprintf(stderr, "hud safe area check: package round-trip failed (%s): %s\n",
			error.path.c_str(), error.message.c_str());
		return false;
	}
	const bool directory_ok = check_hud_safe_area(delivered, nameplate, false);
	const bool embedded_ok = check_hud_safe_area(embedded, nameplate, false);
	return directory_ok && embedded_ok;
}

static bool check_hud_pause(const hud_input& input, const hud_input& nameplate)
{
	bool ok = true;
	const auto check = [&](bool pass, const char* message) {
		if (!pass) std::fprintf(stderr, "hud pause check: %s\n", message);
		ok = ok && pass;
	};
	hud_state st;
	if (!build_hud(&st, input, nameplate, nullptr, nullptr))
	{
		destroy_hud(&st);
		return false;
	}
	auto* open = st.design->widget("pause_button");
	auto* resume = st.design->widget("pause_close");
	auto* skill = st.design->widget("skill1");
	if (!open || !resume || !skill || !st.pause_dialog)
	{
		std::fputs("hud pause check: missing bundled pause controls\n", stderr);
		destroy_hud(&st);
		return false;
	}
	const auto key = [&](int code) { vgui_input_key(st.ui, code, 1, 0); };
	key('Q');
	key('U');
	finish_hud_frame(&st, false, true, .25f);
	check(st.skill_cd[0] == 2.75f && st.ult_cd == 4.75f, "normal input must start both cooldowns");
	select_unit(&st, 2);
	// Place a known target behind the reticle for a same-batch click.
	st.cam_eye[1] = st.cam_target[1] = kEntityCenterY;
	std::ranges::fill(st.ent_z, 20.f);
	st.ent_x[0] = st.ent_z[0] = 0;
	const auto state = [&] {
		return std::tuple{st.time, st.selected, st.hp_value, st.shield_value, st.ult_cd,
			std::to_array(st.skill_cd), std::to_array(st.ent_x), std::to_array(st.ent_z),
			std::to_array(st.ent_hp), std::to_array(st.ent_mp)};
	};
	const auto frozen = state();
	const auto begin_open = [&] {
		const bool was_paused = game_paused(&st);
		click_hud(st, open);
		check(!game_paused(&st), "opening via button is deferred until after dispatch");
		return was_paused;
	};
	bool was_paused = begin_open();
	key('W');
	key('U');
	click_hud(st, 1, st.last_w * .5f, st.last_h * .5f);
	check(st.pending.skills[1] && st.pending.ultimate && st.pending.selection == 0 && state() == frozen,
		"opening batch must receive real game input but defer writes");
	finish_hud_frame(&st, was_paused, true, .5f);
	check(game_paused(&st) && vgui_get_focus(st.ui) == resume && state() == frozen,
		"opening must freeze the game and focus the resume button without committing gameplay");
	check(layout_hud(&st, 1000, 700), "resize while paused failed");
	finish_hud_frame(&st, game_paused(&st), true, 8.0f);
	check(state() == frozen && game_paused(&st), "paused frames must not advance any gameplay state");

	was_paused = game_paused(&st);
	key(VGUI_KEY_ESCAPE);
	check(!game_paused(&st) && vgui_get_focus(st.ui) == skill, "Esc must synchronously restore the skill focus");
	key('E');
	key('U');
	click_hud(st, 3, 4, 4);
	check(st.pending.skills[2] && st.pending.ultimate && st.pending.selection == -1,
		"remaining events after Esc must reach the gameplay queue");
	finish_hud_frame(&st, was_paused, true, .5f);
	check(state() == frozen, "the synchronous close batch must discard its gameplay actions and time");

	finish_hud_frame(&st, begin_open(), true, .5f);
	was_paused = game_paused(&st);
	vgui_layout(st.ui);
	click_hud(st, resume);
	check(game_paused(&st), "resume button must queue the modal close instead of closing during dispatch");
	hud_frame_clock clock;
	clock.sample(100);
	finish_hud_frame(&st, was_paused, false, clock.sample(850)); // Acquire took 750 ms before failing.
	check(!game_paused(&st) && vgui_get_focus(st.ui) == skill && state() == frozen,
		"resume button must close, restore focus and freeze even without a swapchain");

	key('R');
	key('U');
	click_hud(st, 3, 4, 4);
	finish_hud_frame(&st, false, false, clock.sample(1350));
	check(state() == frozen, "a non-drawable game batch must not commit its queued input");
	finish_hud_frame(&st, false, true, clock.sample(1475));
	check(st.time == .375f && st.ult_cd == 4.625f && st.skill_cd[0] == 2.625f &&
		st.skill_cd[1] == 0 && st.skill_cd[2] == 0 && st.skill_cd[3] == 0 && st.selected == 2,
		"resume must use only the new step and never replay discarded inputs");
	destroy_hud(&st);

	const auto check_compatible = [&](const hud_input& variant, const char* other_modal) {
		hud_state custom;
		if (build_hud(&custom, variant, nameplate, nullptr, nullptr))
		{
			if (other_modal)
			{
				check(custom.design->open_modal(other_modal), "could not open the non-pause modal");
				click_hud(custom, custom.design->widget("pause_safe_100"));
				click_hud(custom, custom.design->widget("pause_safe_apply"));
			}
			finish_hud_frame(&custom, game_paused(&custom), true, .25f);
			check(!custom.pause_dialog && !game_paused(&custom) && custom.time == .25f,
				"HUD without a declared pause_dialog must keep simulating");
			if (other_modal)
				check(vgui_modal_panel(custom.ui) == custom.design->widget(other_modal) &&
					hud_safe_area_matches(custom, 0, "HUD safe area: 0 px"),
					"safe-area actions in a different modal must leave the inset unchanged");
		}
		else
			check(false, "could not mount a compatible HUD");
		destroy_hud(&custom);
	};
	auto variant = input;
	auto& design = variant.content.design;
	auto& nodes = design.nodes;
	auto& children = nodes.at(design.root).children;
	auto other = nodes.extract(kPauseDialog);
	other.key() = "ordinary_dialog";
	nodes.insert(std::move(other));
	std::ranges::replace(children, std::string(kPauseDialog), std::string("ordinary_dialog"));
	nodes.at("pause_button").props["open_modal"] = std::string("ordinary_dialog");
	check_compatible(variant, "ordinary_dialog");
	nodes.emplace(kPauseDialog, ui::node{"panel", {}, {}, {}});
	children.push_back(kPauseDialog);
	check_compatible(variant, "ordinary_dialog");
	if (ok) std::puts("hud pause check: ok (game clock, input batches, resize, swapchain miss, compatible templates)");
	return ok;
}

static int check_hud(const hud_input& input, const hud_input& billboard, const hud_input& nameplate, bool bundled_hud)
{
	hud_state st;
	if (!build_hud(&st, input, nameplate, nullptr, nullptr) || !build_billboard(&st, billboard, nullptr, nullptr))
	{
		destroy_hud(&st);
		return 1;
	}
	bool ok = true;
	const auto check = [&](bool pass, const char* message) {
		if (!pass) std::fprintf(stderr, "hud design check: %s\n", message);
		ok = ok && pass;
	};
	const auto rect = [](vgui_widget* widget) {
		ui::pixel_rect r;
		vgui_widget_get_rect(widget, &r.x, &r.y, &r.width, &r.height);
		return r;
	};
	const auto near = [](float a, float b) { return std::abs(a - b) < 0.01f; };
	const auto same_size = [&](ui::pixel_rect actual, ui::pixel_rect authored) {
		return actual.width > 0 && actual.height > 0 &&
			near(actual.width, authored.width) && near(actual.height, authored.height);
	};
	const auto initial_hotbar = rect(st.design->widget("hotbar"));
	const auto initial_minimap = rect(st.design->widget("minimap"));
	const auto initial_reticle = rect(st.design->widget("crosshair"));
	const auto& hp = st.progress[hp_progress];
	const auto initial_hp_rect = rect(hp.widget);
	const auto hotbar_margin = kInitialHeight - initial_hotbar.y - initial_hotbar.height;
	const auto minimap_margin = kInitialHeight - initial_minimap.y - initial_minimap.height;

	const auto check_layout = [&](int width, int height, hud_insets safe) {
		const bool laid_out = layout_hud(&st, width, height);
		check(laid_out, "could not lay out the mounted design");
		if (!laid_out) return;
		const auto [left, top, right, bottom] = safe;
		const float safe_right = (float)(width - right);
		const float safe_bottom = (float)(height - bottom);
		const auto hp_rect = rect(hp.widget);
		check(same_size(hp_rect, initial_hp_rect) && near(hp_rect.x - left, initial_hp_rect.x) &&
			near(hp_rect.y - top, initial_hp_rect.y), "vitals must move with the upper-left safe-area edge");
		const auto hotbar = rect(st.design->widget("hotbar"));
		check(same_size(hotbar, initial_hotbar) &&
			near(hotbar.x + hotbar.width * 0.5f, (left + safe_right) * 0.5f) &&
			near(safe_bottom - hotbar.y - hotbar.height, hotbar_margin),
			"hotbar must be bottom-centered in the safe area, with authored size and margin");
		auto* map = st.design->widget("minimap");
		const auto minimap = rect(map);
		const bool map_visible = vgui_widget_get_visible(map);
		check(!map_visible || (same_size(minimap, initial_minimap) &&
			near(minimap.x - left, initial_minimap.x) &&
			near(safe_bottom - minimap.y - minimap.height, minimap_margin) &&
			minimap.x >= left && minimap.x + minimap.width <= safe_right &&
			minimap.y >= top && minimap.y + minimap.height <= safe_bottom),
			"minimap must keep its lower-left margins inside the safe area");
		auto* plot = st.design->widget("minimap_plot");
		auto* marker_parent = plot ? plot : map;
		const auto marker_count = vgui_widget_get_child_count(marker_parent);
		auto* markers = marker_count ? vgui_widget_get_child(marker_parent, marker_count - 1) : nullptr;
		const auto canvas = rect(markers);
		const auto area = rect(marker_parent);
		check(markers && vgui_widget_get_kind(markers) == VGUI_CUSTOM, "host markers must draw after the design artwork");
		if (bundled_hud)
		{
			check(plot && marker_count == 3 && same_size(canvas, area) && near(canvas.x, area.x) && near(canvas.y, area.y) &&
				same_size(area, minimap) && near(area.x, minimap.x) && near(area.y, minimap.y),
				"default minimap must fill its plate with authored grid and the host marker canvas");
			check(!vgui_widget_get_focusable(markers), "minimap markers must not take keyboard focus");
			check(vgui_hit_test(st.ui, minimap.x + minimap.width * .5f, minimap.y + minimap.height * .5f) ==
				st.design->widget(input.content.design.root), "minimap and its markers must not intercept scene input");
		}
		auto* crosshair = st.design->widget("crosshair");
		const auto reticle = rect(crosshair);
		const bool reticle_visible = vgui_widget_get_visible(crosshair);
		check(!reticle_visible || (same_size(reticle, initial_reticle) &&
			near(reticle.x + reticle.width * 0.5f, width * 0.5f) &&
			near(reticle.y + reticle.height * 0.5f, height * 0.5f)),
			"crosshair must stay at the full viewport center");
		const auto& marks = input.content.design.nodes.at("crosshair").children;
		const auto count = vgui_widget_get_child_count(crosshair);
		if (marks.empty())
		{
			auto* child = vgui_widget_get_child(crosshair, 0);
			check(!bundled_hud, "bundled HUD must supply editable crosshair marks");
			const auto canvas = rect(child);
			check(count == 1 && child && vgui_widget_get_kind(child) == VGUI_CUSTOM &&
				(!reticle_visible || (same_size(canvas, reticle) && near(canvas.x, reticle.x) && near(canvas.y, reticle.y))),
				"legacy drawing must fill the empty reticle panel");
		}
		else
		{
			check(count == marks.size(), "authored crosshair must not get an extra host canvas");
			for (auto i = std::size_t{0}; i < marks.size(); ++i)
				check(st.design->widget(marks[i]) == vgui_widget_get_child(crosshair, i),
					"crosshair marks must come from the design in authored order");
		}
		if (bundled_hud)
		{
			auto* dot = st.design->widget("crosshair_dot");
			const auto center = rect(dot);
			check(count == 5 && dot && vgui_widget_get_visible(dot) && near(center.width, 3.f) &&
				near(center.height, 3.f) && near(center.x + center.width * .5f, width * .5f) &&
				near(center.y + center.height * .5f, height * .5f), "crosshair center dot must stay on the full viewport center");
			check(vgui_hit_test(st.ui, width * .5f, height * .5f) == st.design->widget(input.content.design.root),
				"scene clicks must pass through the crosshair");
		}
		const auto ult = rect(st.design->widget("ult"));
		check(ult.x >= hotbar.x + hotbar.width || ult.x + ult.width <= hotbar.x ||
			ult.y >= hotbar.y + hotbar.height || ult.y + ult.height <= hotbar.y,
			"ultimate ring must not overlap the hotbar");
	};

	check_layout(1600, 900, {});
	if (bundled_hud)
	{
		// Exercise the actual callback and paint order on a non-square map.
		auto variant = input;
		auto& nodes = variant.content.design.nodes;
		auto& map = nodes.at("minimap");
		map.props["width"] = 216.0;
		map.props["height"] = 126.0;
		minimap_draw_probe probe;
		hud_state radar;
		if (build_hud(&radar, variant, nameplate, nullptr, nullptr))
		{
			radar.ent_x[0] = -6.0f;
			radar.ent_z[0] = 3.0f;
			const auto area = rect(radar.design->widget("minimap_plot"));
			const auto paint = probe.measure(radar, area);
			check(near(area.width, 216.f) && near(area.height, 126.f) && paint.markers == kEntityCount &&
				near(paint.first_marker.x, area.x + 36.f) && near(paint.first_marker.y, area.y + 84.f),
				"non-square minimap must map X and Z using the plot's width and height independently");
			check(paint.plate_fills == 1 && paint.borders == 0 && paint.grid.size() == 8 &&
				paint.entity_fills == 1 && paint.player_fills == 1 && !paint.grid_over_markers &&
				!paint.legacy_grid && !paint.legacy_plate, "minimap must draw only one authored plate, then grid, then markers");
			for (bool vertical : {true, false})
				for (int tick : {1, 2, 4, 5})
					check(std::ranges::any_of(paint.grid, [&](const ui::pixel_rect& line) {
						const float length = vertical ? area.width : area.height;
						const float start = (length - 1.f) * tick / 6.f;
						return vertical ? near(line.x, area.x + start) && near(line.y, area.y) &&
							near(line.width, 1.f) && near(line.height, area.height) :
							near(line.x, area.x) && near(line.y, area.y + start) &&
							near(line.width, area.width) && near(line.height, 1.f);
					}), "non-square minimap must draw every grid line at its authored fraction");

			for (const auto* layer : {"minimap_grid_x", "minimap_grid_z"})
				vgui_widget_set_visible(radar.design->widget(layer), 0);
			const auto without_grid = probe.measure(radar, area);
			check(without_grid.markers == kEntityCount && without_grid.player_fills == 1 && without_grid.grid.empty() &&
				without_grid.plate_fills == 1 && !without_grid.legacy_plate && !without_grid.legacy_grid,
				"hiding the authored grid must leave markers without bringing back legacy artwork");
		}
		else
			check(false, "could not mount the non-square minimap fixture");
		destroy_hud(&radar);

		std::vector<std::string> erase = std::exchange(map.children, {"legacy_spacer"});
		while (!erase.empty())
		{
			auto node = nodes.extract(erase.back());
			erase.pop_back();
			erase.insert(erase.end(), node.mapped().children.begin(), node.mapped().children.end());
		}
		map.props["layout"] = std::string("column");
		map.props["background"] = std::string("#00000000");
		nodes.emplace("legacy_spacer", ui::node{"panel", {}, {{"height", 8.0}}, {}});
		hud_state legacy;
		if (build_hud(&legacy, variant, nameplate, nullptr, nullptr))
		{
			auto* panel = legacy.design->widget("minimap");
			auto* markers = vgui_widget_get_child(panel, 1);
			const auto area = rect(markers);
			legacy.ent_z[0] = 3.0f;
			const auto paint = probe.measure(legacy, area);
			const float line_y = area.y + area.height * .5f + 36.f; // The old grid uses width on both axes.
			check(vgui_widget_get_child(panel, 0) == legacy.design->widget("legacy_spacer") &&
				near(area.width, 216.f) && near(area.height, 118.f) &&
				paint.legacy_plate && paint.legacy_grid && paint.markers == kEntityCount &&
				near(paint.first_marker.y, line_y) &&
				std::ranges::any_of(paint.legacy_grid_starts, [&](glm::vec2 p) {
					return near(p.x, area.x) && near(p.y, line_y);
				}), "legacy non-square minimap must retain its children and width-based grid and markers");
		}
		else
			check(false, "could not mount the legacy minimap fixture");
		destroy_hud(&legacy);
	}
	auto* skill = st.design->widget("skill1");
	check(skill && vgui_widget_get_kind(skill) == VGUI_BUTTON, "expected a mounted skill1 button");
	if (skill && vgui_widget_get_kind(skill) == VGUI_BUTTON)
	{
		std::array<float, first_skill_progress + kSkillActions.size()> authored{}, live{}, expected{};
		std::array<double, first_skill_progress + kSkillActions.size()> transitions{};
		for (std::size_t i = 0; i < st.progress.size(); ++i)
		{
			const auto& field = st.progress[i];
			if (!field.bound)
				std::fprintf(stderr, "hud design check: missing bind_value '%s' on '%s'\n", field.key, field.id);
			ok = ok && field.bound;
			authored[i] = vgui_widget_get_value(field.widget);
			const auto& props = input.content.design.nodes.at(field.id).props;
			if (const auto duration = props.find("bind_value_transition_ms"); duration != props.end())
				transitions[i] = std::get<double>(duration->second) / 1000.0;
		}
		const auto button = rect(skill);
		const float x = button.x + button.width * 0.5f;
		const float y = button.y + button.height * 0.5f;
		vgui_input_mouse_move(st.ui, x, y);
		vgui_input_mouse_down(st.ui, 1, x, y, 1);
		check(!st.pending.skills[0], "skill cannot activate until the click completes");
		vgui_input_mouse_up(st.ui, 1, x, y, 1);
		check(st.pending.skills[0] && st.skill_cd[0] == 0, "click must queue the JSON action without updating in dispatch");
		for (std::size_t i = 1; i < kSkillActions.size(); ++i)
			st.skill_cd[i] = 1.0f + 0.25f * static_cast<float>(i);
		st.ult_cd = 4.0f;
		finish_hud_frame(&st, false, true, 0.1f);
		expected[hp_progress] = st.hp_value;
		expected[shield_progress] = st.shield_value;
		expected[ult_progress] = st.ult_cd / 5.0f;
		for (std::size_t i = 0; i < kSkillActions.size(); ++i)
			expected[first_skill_progress + i] = st.skill_cd[i] / 3.0f;
		for (std::size_t i = 0; i < st.progress.size(); ++i)
			check(near(vgui_widget_get_value(st.progress[i].widget), transitions[i] > 0.0 ? authored[i] : expected[i]),
				"only configured meters should defer their displayed value");
		st.design->advance_animations(*std::max_element(transitions.begin(), transitions.end()));
		for (std::size_t i = 0; i < st.progress.size(); ++i)
		{
			live[i] = vgui_widget_get_value(st.progress[i].widget);
			check(near(live[i], expected[i]), "simulation data must reach each HUD meter by its transition end");
		}
		check(live[first_skill_progress] > 0.9f, "JSON action did not start the live cooldown");
		check(!st.design->set_data("hud.unknown", ui::value{0.25}), "unknown fields must be rejected");
		check(!st.design->set_data(hp.key, ui::value{true}) && vgui_widget_get_value(hp.widget) == live[hp_progress],
			"invalid data must leave the live HP unchanged");

		constexpr int wide_width = 2520, wide_height = 1080; // 21:9
		check_layout(wide_width, wide_height, {});
		check(vgui_input_key(st.ui, 'B', 1, 0) != 0, "B must cycle the safe-area preset");
		check(finish_hud_frame(&st, false, true), "could not apply the safe-area preset");
		check_layout(wide_width, wide_height, {60, 60, 60, 60});
		constexpr hud_insets asymmetric{96, 40, 32, 104};
		st.pending_safe_area = asymmetric;
		check_layout(wide_width, wide_height, asymmetric);

		check(st.design->widget("skill1") == skill, "viewport and safe-area changes must not remount skill1");
		for (std::size_t i = 0; i < st.progress.size(); ++i)
		{
			const auto& field = st.progress[i];
			auto* current = st.design->widget(field.id);
			check(current == field.widget, "viewport and safe-area changes must not remount HUD meters");
			check(current && vgui_widget_get_value(current) == live[i],
				"viewport and safe-area changes must not reset live HUD values");
			// Reverting the override proves simulate() wrote to the field,
			// not directly to the widget as it would for a legacy design.
			check(st.design->set_data(field.key, std::nullopt) && current &&
				vgui_widget_get_value(current) == authored[i], "clearing the override must restore the design value");
		}
	}
	auto& panel = *st.panel_design;
	const auto before_health = *panel.inspect_data(kArenaHealth);
	const auto before_mana = *panel.inspect_data(kArenaMana);
	const auto panel_view = ui::viewport{kBillboardWidth, kBillboardHeight, 1.0f};
	const auto layout = panel.layout(panel_view);
	check(layout && layout->pixel_width == kBillboardWidth && layout->pixel_height == kBillboardHeight,
		"billboard must use the same dimensions as its texture");
	std::vector<std::pair<std::string, vgui_widget*>> meters;
	for (const auto* field : {&before_health, &before_mana})
	{
		check(!field->published, "billboard must start with authored values");
		bool visible = false;
		for (const auto& target : field->targets)
		{
			meters.emplace_back(target.node, panel.widget(target.node));
			if (layout)
			{
				const auto node = std::ranges::find(layout->nodes, target.node, &ui::node_layout::id);
				visible |= node != layout->nodes.end() && node->visible;
			}
		}
		check(visible, "the billboard needs a visible target for each meter");
	}
	for (int i = 0; i < kEntityCount; ++i)
	{
		st.ent_hp[i] = i % 2 == 0 ? 0.5f : 0.0f;
		st.ent_mp[i] = i % 2 == 0 ? 0.5f : 1.0f;
	}
	check(publish_billboard(&st), "could not publish aggregate billboard data");
	panel.advance_animations(5.0); // Let any authored progress transitions settle.
	check(panel.layout(panel_view).has_value(), "could not relayout the billboard");
	const auto check_value = [&](const char* key, double expected) {
		const auto field = panel.inspect_data(key);
		check(field && field->published == ui::value{expected}, "billboard field received the wrong average");
		if (field)
			for (const auto& target : field->targets)
			{
				const auto& node = billboard.content.design.nodes.at(target.node);
				// Progress follows the authored range and step, not a host-imposed style.
				const auto number = [&](const char* prop, float fallback) {
					const auto it = node.props.find(prop);
					return it != node.props.end() ? (float)std::get<double>(it->second) : fallback;
				};
				const auto min = number("min_value", 0), max = number("max_value", 1), step = number("step", 0);
				float value = std::clamp((float)expected, min, max);
				if (step > 0) value = std::clamp(min + std::round((value - min) / step) * step, min, max);
				check(near((float)std::get<double>(target.effective), value),
					"billboard bound progress did not show the published aggregate");
			}
	};
	check_value(kArenaHealth, 0.25);
	check_value(kArenaMana, 0.75);
	check(panel.set_data(kArenaMana, std::nullopt), "could not clear the billboard mana field");
	check_value(kArenaHealth, 0.25); // Clearing one field must not change the other.
	const auto cleared = panel.inspect_data(kArenaMana);
	check(cleared && !cleared->published && cleared->targets.size() == before_mana.targets.size(),
		"clearing billboard mana must keep its bindings and remove the publication");
	if (cleared && cleared->targets.size() == before_mana.targets.size())
		for (std::size_t i = 0; i < cleared->targets.size(); ++i)
			check(cleared->targets[i].node == before_mana.targets[i].node &&
				cleared->targets[i].effective == before_mana.targets[i].effective,
				"clearing billboard mana must restore the authored display");
	for (const auto& [id, handle] : meters)
		check(handle && panel.widget(id) == handle, "publishing and layout must not remount billboard meters");

	auto& plates = *st.plate_design;
	const auto field = [&](int entity, plate_field key) {
		return plates.inspect_data(st.plates[entity].fields[key]);
	};
	const auto published = [&](int entity, plate_field key, const ui::value& expected) {
		const auto data = field(entity, key);
		return data && data->published == expected;
	};
	const auto check_meter = [&](int entity, plate_field key, double expected) {
		const auto data = field(entity, key);
		check(data && data->published == ui::value{expected} && !data->targets.empty(),
			"nameplate meters must use independent per-entity fields");
		// The default meters are unquantized ratios. A custom template can
		// choose another range or a step, so only compare like for like.
		const auto& nodes = nameplate.content.design.nodes;
		const auto unquantized_ratio = std::ranges::all_of(nodes, [&](const auto& pair) {
			const auto& props = pair.second.props;
			const auto binding = props.find("bind_value");
			if (binding == props.end() || std::get<std::string>(binding->second) != kPlateFields[key]) return true;
			const auto is_default = [&](const char* prop, double fallback) {
				const auto it = props.find(prop);
				return it == props.end() || std::get<double>(it->second) == fallback;
			};
			return is_default("min_value", 0) && is_default("max_value", 1) && is_default("step", 0);
		});
		if (data && unquantized_ratio)
			check(std::ranges::all_of(data->targets, [&](const auto& t) {
				return near(static_cast<float>(std::get<double>(t.effective)), static_cast<float>(expected));
			}), "the nameplate's visible progress values must follow its entity");
	};
	const auto check_selection = [&](int selected) {
		for (int i = 0; i < kEntityCount; ++i)
		{
			const auto data = field(i, plate_selected);
			const ui::value expected{i == selected};
			check(data && data->published == expected && !data->targets.empty() &&
				std::ranges::all_of(data->targets, [&](const auto& t) { return t.effective == expected; }),
				"only the selected entity's own nameplate marker may be visible");
		}
	};
	st.ent_x[0] = -2.0f;
	st.ent_x[1] = 2.0f;
	std::ranges::fill(st.ent_z, 100.0f); // Isolate each plate, including for wide custom templates.
	st.ent_hp[0] = 0.25f; st.ent_hp[1] = 0.75f;
	st.ent_mp[0] = 0.875f; st.ent_mp[1] = 0.125f;
	const auto update_plates = [&] {
		check(update_nameplates(&st, st.last_w, st.last_h), "could not publish entity nameplate values");
		plates.advance_animations(5.0);
		vgui_layout(st.ui);
	};
	const auto check_projection = [&](int entity) {
		float x = 0, y = 0;
		const auto bounds = rect(st.plates[entity].anchor);
		check(project_entity(&st, entity, st.last_w, st.last_h, &x, &y) &&
			vgui_widget_get_visible(st.plates[entity].anchor) && near(bounds.width, st.plate_width) &&
			near(bounds.height, st.plate_height) && near(bounds.x + bounds.width / 2, x) &&
			near(bounds.y + bounds.height + 4, y), "nameplate must stay centered above its own projected anchor");
	};
	std::array<float, 2> plate_x{};
	for (int i = 0; i < 2; ++i)
	{
		st.ent_z[i] = 0;
		update_plates();
		check_projection(i);
		plate_x[i] = rect(st.plates[i].anchor).x;
		const auto name = field(i, plate_name);
		const ui::value expected{std::string(i == 0 ? "Unit 01" : "Unit 02")};
		check(name && name->published == expected && !name->targets.empty() &&
			std::ranges::all_of(name->targets, [&](const auto& t) {
				return t.effective == expected && !vgui_widget_get_focusable(plates.widget(t.node));
			}), "each nameplate must show only its own name and not take focus");
		check_meter(i, plate_health, st.ent_hp[i]);
		check_meter(i, plate_mana, st.ent_mp[i]);
		st.ent_z[i] = 100;
	}
	auto* first = st.plates[0].anchor;
	auto* second = st.plates[1].anchor;
	const std::string first_id = vgui_widget_get_id(first), second_id = vgui_widget_get_id(second);
	check(first != second && plate_x[0] < plate_x[1], "entities must use separate nameplate instances");
	check_selection(-1);
	for (const int picked : {0, 1, -1})
	{
		select_unit(&st, picked);
		update_plates();
		check_selection(picked);
	}
	st.ent_z[0] = 0;
	update_plates();
	const auto point = rect(first);
	auto* page = st.design->widget(input.content.design.root);
	auto* context_root = vgui_root(st.ui);
	// Bypass the full-window HUD page so it cannot mask a hit on the nameplate layer.
	vgui_widget_set_input_enabled(page, 0);
	check(vgui_hit_test(st.ui, point.x + point.width / 2, point.y + point.height / 2) == context_root,
		"pointer input inside a nameplate must reach the world");
	vgui_widget_set_input_enabled(page, 1);
	st.ent_x[0] = -1000;
	st.ent_z[1] = 100;
	st.ent_hp[0] = 0.5f;
	update_plates();
	check(!vgui_widget_get_visible(first) && !vgui_widget_get_visible(second),
		"hide nameplates outside the screen or behind the camera");
	check(published(0, plate_health, ui::value{0.5}) && published(1, plate_health, ui::value{0.75}),
		"changing a hidden entity must not change another nameplate");
	check(layout_hud(&st, kInitialWidth, kInitialHeight), "could not resize the shared nameplate viewport");
	st.ent_x[0] = -2;
	for (int i = 0; i < 2; ++i)
	{
		st.ent_z[i] = 0;
		update_plates();
		check_projection(i);
		st.ent_z[i] = 100;
	}
	check_meter(0, plate_health, 0.5);
	check_meter(1, plate_health, 0.75);
	check(plates.widget(first_id) == first && plates.widget(second_id) == second,
		"nameplates must retain their widget instances across hiding and resize");

	// Put the camera at anchor height so two entities directly ahead project
	// to the same point at different depths, independent of template size.
	st.cam_eye[1] = st.cam_target[1] = 1.35f;
	st.ent_x[0] = st.ent_x[1] = 0;
	st.ent_z[0] = 0;
	st.ent_z[1] = 1;
	const auto check_winner = [&](int winner, const char* message) {
		update_plates();
		check(bool(vgui_widget_get_visible(first)) == (winner == 0) &&
			bool(vgui_widget_get_visible(second)) == (winner == 1), message);
		check_projection(winner);
	};
	check_winner(1, "overlap: the nearer entity must win even with a higher index");
	select_unit(&st, 0);
	check_winner(0, "overlap: the selected entity must take priority over depth");
	check_selection(0);
	st.ent_mp[1] = 0.625f;
	check_winner(0, "overlap: a hidden nameplate must not reappear just because its data changed");
	check_meter(1, plate_mana, 0.625);
	select_unit(&st, -1);
	check_winner(1, "overlap: clearing selection must restore the normal depth order");
	st.ent_z[1] = 0;
	check_winner(0, "overlap: identical depth must consistently prefer the lower index");
	st.ent_z[0] = 100;
	check_winner(1, "overlap: a previously suppressed plate must reappear as soon as the winner leaves");
	check_meter(1, plate_mana, 0.625);
	check(plates.widget(second_id) == second, "overlap: restoring a nameplate must not remount it");

	// Exact screen coordinates exercise edge contact without projection rounding.
	std::array touching{
		projected_nameplate{1, 5, {10, 0, 20, 10}},
		projected_nameplate{2, 5, {20, 0, 20, 10}},
		projected_nameplate{0, 5, {0, 0, 20, 10}},
	};
	const auto kept = choose_nameplates(touching, -1);
	check(kept[0] && !kept[1] && kept[2],
		"overlap: touching plates may coexist and suppressed candidates must not block others");

	// Move the anchor just outside the left edge while leaving part of the plate visible.
	const float center_x = st.last_w * 0.5f;
	float sample_x = 0, sample_y = 0;
	st.ent_x[1] = 1;
	const bool measured = project_entity(&st, 1, st.last_w, st.last_h, &sample_x, &sample_y) && sample_x > center_x;
	check(measured, "could not measure the projection for the screen-edge fixture");
	if (measured)
	{
		st.ent_x[1] = (-std::min(st.plate_width * 0.25f, 8.0f) - center_x) / (sample_x - center_x);
		check_winner(1, "overlap: a partially visible nameplate must remain a candidate");
		float sx = 0, sy = 0;
		check(project_entity(&st, 1, st.last_w, st.last_h, &sx, &sy) && sx < 0 &&
			rect(second).x < 0 && rect(second).x + rect(second).width > 0,
			"overlap: a partial plate must remain at its original offscreen position");
	}

	// The camera looks from below the nameplate anchor. Another cube can
	// cross this sight line without moving the target or changing its fields.
	st.cam_eye[1] = st.cam_target[1] = kEntityCenterY;
	st.time = 0;
	st.ent_x[1] = st.ent_z[1] = 0;
	st.ent_x[0] = 0;
	st.ent_z[0] = 100;
	select_unit(&st, 1);
	update_plates();
	check_projection(1); // Its own cube intersects the ray, but must not hide its nameplate.
	st.ent_z[0] = 4;
	update_plates();
	check(!vgui_widget_get_visible(second), "occlusion: a foreground cube must hide even the selected plate");
	check_projection(0);
	check_selection(1);
	st.ent_hp[1] = 0.375f;
	update_plates();
	check(!vgui_widget_get_visible(second), "occlusion: publishing data must not reveal a blocked plate");
	check_meter(1, plate_health, 0.375);

	if (st.plate_height >= 16)
	{
		st.ent_z[0] = 1.1f;
		float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
		check(project_entity(&st, 0, st.last_w, st.last_h, &x0, &y0) &&
			project_entity(&st, 1, st.last_w, st.last_h, &x1, &y1) &&
			near(x0, x1) && std::abs(y0 - y1) < st.plate_height,
			"occlusion: the foreground and selected plates must overlap in this fixture");
		update_plates();
		check(!vgui_widget_get_visible(second), "occlusion: the selected plate must not enter the overlap sort");
		check_projection(0); // The suppressed selection must not reserve screen space.
	}
	st.ent_z[0] = 4;
	st.ent_x[0] = 0.9f;
	update_plates();
	check_projection(1); // The unrotated cube stops short of the ray.
	st.time = 0.7853981634f / 0.8f; // The blocker (entity 0) now has a 45-degree yaw.
	update_plates();
	check(!vgui_widget_get_visible(second), "occlusion: a rotated corner must block the sight line");
	st.ent_x[0] = 0;
	st.ent_z[0] = -4;
	update_plates();
	check_projection(1); // A cube behind the anchor must not hide it.
	st.ent_z[0] = 12;
	update_plates();
	check_projection(1); // Neither may geometry behind the camera.
	check_meter(1, plate_health, 0.375);
	check(plates.widget(second_id) == second, "occlusion: revealing the plate must not remount it");

	st.ent_x[1] = 5;
	st.ent_x[0] = 3.9f;
	st.ent_z[0] = 4;
	st.time = -0.3926990817f / 0.8f;
	update_plates();
	check_projection(1);
	st.time = -st.time;
	update_plates();
	check(!vgui_widget_get_visible(second), "occlusion: the yaw sign matters for an off-center ray");

	st.time = 0.7853981634f / 0.8f;
	st.ent_x[0] = 1.13404f;
	st.ent_z[0] = 8.956f; // Both cube surfaces lie before the CPU near boundary.
	update_plates();
	check_projection(1);
	st.ent_z[0] = 8.940f; // Only the exit surface now lies beyond the near boundary.
	update_plates();
	check(!vgui_widget_get_visible(second), "occlusion: the far surface may block when the front surface is too near");

	// The active billboard covers the projected nameplate at (0,-5). Keep
	// all other cubes behind the camera so nothing else can hide the plate.
	st.cam_eye[1] = 6.5f;
	st.cam_target[1] = 0;
	std::ranges::fill(st.ent_z, 100.0f);
	st.ent_x[1] = 0;
	st.ent_z[1] = -5;
	select_unit(&st, -1);
	update_plates();
	check_projection(1); // Frame zero: the scene does not sample the billboard yet.
	++st.frames;
	update_plates();
	check(!vgui_widget_get_visible(second), "billboard: hide a nameplate that covers the projected board");
	select_unit(&st, 1);
	st.ent_hp[1] = 0.625f;
	update_plates();
	check(!vgui_widget_get_visible(second), "billboard: selection and data changes must not cover the board");
	check_selection(1);
	check_meter(1, plate_health, 0.625);

	if (bundled_hud)
	{
		auto* target = st.design->widget("selection_panel");
		auto* name = st.design->widget("selection_name");
		auto* health = st.design->widget("selection_hp");
		auto* mana = st.design->widget("selection_mana");
		check(target && name && health && mana && std::ranges::all_of(st.selection_bound, std::identity{}),
			"selection HUD: bundled design must provide all four bindings");
		if (target && name && health && mana)
		{
			const auto active = st.design->inspect_data("selection.active");
			check(active && active->published == ui::value{false} && !vgui_widget_get_visible(target) &&
				active->targets.size() == 1 && active->targets[0].authored == ui::value{false},
				"selection HUD: start hidden with or without game data");
			st.ent_mp[1] = 0.375f;
			check(publish_selection(&st) && vgui_widget_get_visible(target) &&
				std::string_view(vgui_widget_get_text(name)) == "Unit 02" &&
				near(vgui_widget_get_value(health), 0.625f) && near(vgui_widget_get_value(mana), 0.375f),
				"selection HUD: show details even while the selected nameplate is hidden");
			st.ent_hp[1] = 0.75f;
			check(publish_selection(&st) && near(vgui_widget_get_value(health), 0.75f),
				"selection HUD: update the current target without a new pick");
			st.ent_hp[0] = 0.125f;
			st.ent_mp[0] = 0.875f;
			select_unit(&st, 0);
			check(publish_selection(&st) && vgui_widget_get_visible(target) &&
				std::string_view(vgui_widget_get_text(name)) == "Unit 01" &&
				near(vgui_widget_get_value(health), 0.125f) && near(vgui_widget_get_value(mana), 0.875f),
				"selection HUD: changing the selected entity must replace both meter values");

			// The previous safe-area test left nonzero insets. Measure this
			// fixture's baseline after restoring the default viewport and insets.
			st.pending_safe_area = hud_insets{};
			check(layout_hud(&st, kInitialWidth, kInitialHeight), "selection HUD: could not lay out the baseline");
			const auto default_bounds = rect(target);
			constexpr hud_insets insets{96, 40, 32, 104};
			st.pending_safe_area = insets;
			check(layout_hud(&st, 1000, 700), "selection HUD: could not lay out the safe area");
			const auto bounds = rect(target);
			check(same_size(bounds, default_bounds) &&
				near(1000 - insets[2] - bounds.x - bounds.width, kInitialWidth - default_bounds.x - default_bounds.width) &&
				near(bounds.y + bounds.height * .5f, (700 + insets[1] - insets[3]) * .5f),
				"selection HUD: stay centered along the right safe-area edge");
			for (auto* child : {name, health, mana})
			{
				const auto r = rect(child);
				check(r.width > 0 && r.height > 0 && r.x >= bounds.x && r.y >= bounds.y &&
					r.x + r.width <= bounds.x + bounds.width && r.y + r.height <= bounds.y + bounds.height,
					"selection HUD: show the entire label and both progress bars");
			}
			const auto bar = rect(health);
			const float px = bar.x + bar.width * .5f, py = bar.y + bar.height * .5f;
			check(bar.width > 0 && bar.height > 0 && vgui_hit_test(st.ui, px, py) == page &&
				!vgui_widget_get_focusable(target) && !vgui_widget_get_focusable(name) &&
				!vgui_widget_get_focusable(health) && !vgui_widget_get_focusable(mana),
				"selection HUD: visible details must not intercept world clicks or take focus");
			for (const auto [w, h, safe] : {std::tuple{800, 800, hud_insets{}},
				std::tuple{1000, 400, hud_insets{100, 100, 100, 100}}})
			{
				st.pending_safe_area = safe;
				check(layout_hud(&st, w, h), "selection HUD: could not lay out the compact viewport");
				const auto r = rect(target);
				const auto projection = hud_projection(&st, w, h);
				const auto board = project_billboard(projection, projection * hud_view(&st), w, h);
				check(board && !screen_rects_overlap(r, *board) && r.x >= safe[0] && r.y >= safe[1] &&
					r.x + r.width <= w - safe[2] && r.y + r.height <= h - safe[3],
					"selection HUD: keep the panel inside the compact safe area and clear of the billboard");
			}
			st.pending_safe_area = insets;
			check(layout_hud(&st, 1000, 700), "selection HUD: could not restore the input test viewport");
			vgui_input_mouse_move(st.ui, px, py);
			vgui_input_mouse_down(st.ui, 3, px, py, 1);
			vgui_input_mouse_up(st.ui, 3, px, py, 1);
			check(finish_hud_frame(&st, false, true), "selection HUD: could not service input");
			check(st.selected == -1 && publish_selection(&st) && !vgui_widget_get_visible(target),
				"selection HUD: right-click through the panel must clear selection and hide it");
			for (const auto key : {"selection.name", "selection.hp_ratio", "selection.mana_ratio"})
			{
				const auto data = st.design->inspect_data(key);
				check(data && !data->published && !data->targets.empty() &&
					std::ranges::all_of(data->targets, [](const auto& item) { return item.authored == item.effective; }),
					"selection HUD: clearing selection must restore each authored value");
			}
			st.pending_safe_area = hud_insets{};
			check(layout_hud(&st, kInitialWidth, kInitialHeight), "selection HUD: could not restore viewport");
			st.ent_hp[1] = 0.625f; // Restore the surrounding nameplate fixture's value.
		}
	}
	else
		check(publish_selection(&st), "selection HUD: optional bindings must not prevent a custom HUD from updating");

	const auto board_at = [&](int w, int h) {
		const auto p = hud_projection(&st, w, h);
		return project_billboard(p, p * hud_view(&st), w, h);
	};
	const auto bounds = board_at(st.last_w, st.last_h);
	// Bounds independently calculated from the four rendered quad corners.
	check(bounds && near(bounds->x, 489.36f) && near(bounds->y, 65.18f) &&
		near(bounds->width, 301.28f) && near(bounds->height, 150.64f),
		"billboard: screen bounds must match the tilted camera's quad");

	float sx = 0, sy = 0;
	st.ent_x[1] = 1;
	if (project_entity(&st, 1, st.last_w, st.last_h, &sx, &sy) && sx > center_x)
	{
		const float edge = 489.362f;
		const float step = std::min(st.plate_width * 0.25f, 8.0f);
		const float x_at_edge = edge - st.plate_width * 0.5f - center_x;
		st.ent_z[0] = st.ent_z[1];
		st.ent_x[0] = (x_at_edge + step) / (sx - center_x);
		st.ent_x[1] = (x_at_edge - step) / (sx - center_x);
		select_unit(&st, 0);
		update_plates();
		check(!vgui_widget_get_visible(first), "billboard: hide the selected plate at the billboard's edge");
		check_projection(1); // The hidden selection must not displace its neighbour.

		// World projections shrink with the viewport height, but the nameplate
		// keeps its authored pixel width, so it now crosses the same board edge.
		st.ent_z[0] = 100; // No neighbour can hide the resized plate.
		check(layout_hud(&st, 1000, kInitialHeight / 2), "billboard: could not shrink the viewport");
		update_plates();
		check(!vgui_widget_get_visible(second), "billboard: hide the same nameplate when resizing creates overlap");
		check(layout_hud(&st, kInitialWidth, kInitialHeight), "billboard: could not restore the viewport");
		update_plates();
		check_projection(1);
		check_meter(1, plate_health, 0.625);
		check(plates.widget(second_id) == second, "billboard: restoring a nameplate must not remount it");
	}
	else
		check(false, "billboard: could not place two overlapping plates at the board's edge");

	// Horizontal camera: 3.2 x 1.6 at depth 8 and 90-degree FOV projects to
	// 120 x 60 px at height 600. With a narrow viewport its center is offscreen.
	st.cam_eye[0] = st.cam_target[0] = 4;
	st.cam_eye[1] = st.cam_target[1] = kBillboardCenter[1];
	st.cam_eye[2] = 8;
	st.cam_fov = 90;
	const auto cropped = board_at(200, 600);
	check(cropped && near(cropped->x, 0) && near(cropped->y, 270) &&
		near(cropped->width, 10) && near(cropped->height, 60),
		"billboard: keep the visible strip even when the center is outside the viewport");
	const auto resized = board_at(400, 600);
	check(resized && near(resized->width, 110), "billboard: recompute the protected region on resize");
	st.cam_eye[0] = st.cam_target[0] = 5;
	check(!board_at(200, 600), "billboard: an entirely offscreen board must not reserve space");
	st.cam_target[2] = 16;
	check(!board_at(1000, 600), "billboard: a board behind the camera must not reserve space");

	// With a level camera and 90-degree vertical FOV, one world unit at
	// depth 9 spans half the viewport height divided by 9 pixels.
	hud_state picking;
	picking.last_w = kInitialWidth;
	picking.last_h = kInitialHeight;
	picking.cam_eye[1] = picking.cam_target[1] = kEntityCenterY;
	picking.cam_fov = 90.0f;
	const auto pick = [&](float world_x = 0.0f) {
		return pick_unit(&picking, kInitialWidth * 0.5f + world_x * kInitialHeight / 18.0f, kInitialHeight * 0.5f);
	};
	std::ranges::fill(picking.ent_z, 20.0f);
	picking.ent_z[0] = 0;
	picking.ent_x[0] = 0.85f; // Outside the flat face, inside the old 0.9 sphere.
	check(pick() == -1, "picking: a gap beside an axis-aligned cube must miss");
	picking.ent_x[0] = 0;
	check(pick() == 0 && pick(1.02f) == -1, "picking: hit the face but not beyond its edge");
	picking.time = 0.7853981634f / 0.8f;
	check(pick(1.02f) == 0, "picking: the same click must hit the rotated corner");
	picking.ent_z[1] = 0.2f;
	check(pick() == 0, "picking: the nearest surface wins even when its center is farther away");
	picking.ent_z[1] = 2;
	check(pick() == 1, "picking: a foreground cube must win over a lower-index cube");
	picking.ent_z[1] = 0;
	picking.time = -0.625f; // Opposite yaws (-0.5 and +0.5) hit at the same axial distance.
	check(pick() == 0, "picking: ties must consistently keep the lower index");
	picking.ent_z[1] = -93;
	picking.ent_z[0] = 9.725f;
	picking.time = 0;
	check(pick() == -1, "picking: ignore surfaces before the near plane and beyond the far plane");
	picking.ent_z[0] = 9.65f; // The camera starts inside; only the exit lies in range.
	check(pick() == 0, "picking: hit the exit surface when the entry is before the near plane");
	check(first_cube_surface({0, 0, -kEntityHalfExtent}, {0, 0, 1}, {}, 0, 0, 1) == 0.0f,
		"picking: include a surface exactly at the start of the segment");
	check(!first_cube_surface({}, {0, 0, kEntityHalfExtent}, {}, 0, 0, 1),
		"picking: exclude a surface exactly at the end of the segment");

	if (bundled_hud)
	{
		// Put a single cube directly behind the center dot. A hit on the
		// reticle itself would prevent the page from forwarding the click.
		st.cam_eye[0] = st.cam_target[0] = 0;
		st.cam_eye[1] = st.cam_target[1] = kEntityCenterY;
		st.cam_eye[2] = 9;
		st.cam_target[2] = 0;
		std::ranges::fill(st.ent_z, 20.f);
		st.ent_x[1] = st.ent_z[1] = 0;
		select_unit(&st, -1);
		const float x = st.last_w * .5f, y = st.last_h * .5f;
		vgui_input_mouse_move(st.ui, x, y);
		vgui_input_mouse_down(st.ui, 1, x, y, 1);
		check(st.selected == -1, "scene picking must wait for the click to complete");
		vgui_input_mouse_up(st.ui, 1, x, y, 1);
		check(st.selected == -1 && st.pending.selection == 1, "scene picking must defer publishing the hit");
		check(finish_hud_frame(&st, false, true), "picking: could not service input");
		check(st.selected == 1, "clicking the reticle dot must select the cube behind it");

		auto variant = input;
		auto& nodes = variant.content.design.nodes;
		auto& marks = nodes.at("crosshair").children;
		auto mark = nodes.at("crosshair_dot");
		for (const auto& id : marks) nodes.erase(id);
		constexpr auto custom_id = "custom_reticle_mark";
		auto& custom = nodes.emplace(custom_id, std::move(mark)).first->second;
		marks = {custom_id};
		for (bool visible : {true, false})
		{
			custom.props["visible"] = visible;
			hud_state authored;
			if (build_hud(&authored, variant, nameplate, nullptr, nullptr))
			{
				auto* panel = authored.design->widget("crosshair");
				auto* child = authored.design->widget(custom_id);
				check(child && bool(vgui_widget_get_visible(child)) == visible &&
					vgui_widget_get_child_count(panel) == 1 && vgui_widget_get_child(panel, 0) == child,
					"a custom crosshair mark must replace the legacy drawing even when hidden");
			}
			else
				check(false, "could not mount a custom crosshair");
			destroy_hud(&authored);
		}

		nodes.erase(custom_id);
		marks.clear();
		hud_state legacy;
		if (build_hud(&legacy, variant, nameplate, nullptr, nullptr))
		{
			auto* panel = legacy.design->widget("crosshair");
			auto* canvas = vgui_widget_get_child(panel, 0);
			check(vgui_widget_get_child_count(panel) == 1 && canvas && vgui_widget_get_kind(canvas) == VGUI_CUSTOM &&
				same_size(rect(canvas), rect(panel)), "legacy HUD must still draw a crosshair without authored marks");
		}
		else
			check(false, "could not mount a legacy crosshair");
		destroy_hud(&legacy);
	}

	if (bundled_hud && st.design->widget("selection_panel") && st.design->widget("selection_name") &&
		st.design->widget("selection_hp") && st.design->widget("selection_mana"))
	{
		// A custom HUD may bind just one supported field. A mismatched field
		// must neither receive incompatible data nor suppress the valid field.
		auto partial = input;
		auto& nodes = partial.content.design.nodes;
		nodes.at("selection_panel").props.erase("bind_visible");
		nodes.at("selection_name").props["bind_text"] = std::string("selection.active");
		nodes.at("selection_mana").props.erase("bind_value");
		nodes.at("selection_hp").props["bind_value_transition_ms"] = 500.0;
		hud_state custom;
		if (build_hud(&custom, partial, nameplate, nullptr, nullptr))
		{
			auto* hp = custom.design->widget("selection_hp");
			custom.ent_hp[0] = 0.25f;
			custom.ent_hp[1] = 0.75f;
			select_unit(&custom, 0);
			check(publish_selection(&custom) && near(vgui_widget_get_value(hp), 0.25f),
				"selection HUD: a compatible partial binding must update immediately");
			select_unit(&custom, 1);
			check(publish_selection(&custom) && near(vgui_widget_get_value(hp), 0.75f),
				"selection HUD: switching targets must not tween from the previous value");
			const auto wrong_type = custom.design->inspect_data("selection.active");
			check(wrong_type && !wrong_type->published, "selection HUD: do not publish mismatched field types");
			select_unit(&custom, -1);
			check(publish_selection(&custom) && near(vgui_widget_get_value(hp), 0.0f),
				"selection HUD: a compatible partial binding must also reset");
		}
		else
			check(false, "selection HUD: could not mount a template with only one compatible field");
		destroy_hud(&custom);
	}
	destroy_hud(&st);
	if (bundled_hud)
	{
		ok = check_hud_pause(input, nameplate) && ok;
		const bool authored = check_hud_safe_area(input, nameplate, true);
		const bool packaged = check_packaged_hud_safe_area(input, nameplate);
		if (authored && packaged)
			std::puts("hud safe area check: ok (preview, Apply, rollback, directory and single-file packages)");
		ok = authored && packaged && ok;
	}
	if (ok) std::puts("hud design check: ok (screen HUD, world billboard and independent nameplates, no remount)");
	return ok ? 0 : 1;
}

static bool smoke_pause_gamepad(app_mgr& host, SDL_Window* window, hud_state& st)
{
	// pump_gamepad uses the first device, not a supplied ID. Keep that device
	// list stable while the probe is attached and driving the production pump.
	struct joystick_lock
	{
		joystick_lock() { SDL_LockJoysticks(); }
		~joystick_lock() { SDL_UnlockJoysticks(); }
	} lock;
	int count = 0;
	auto* pads = SDL_GetGamepads(&count);
	if (!pads)
	{
		std::fprintf(stderr, "hud pause gamepad smoke: %s\n", SDL_GetError());
		return false;
	}
	SDL_free(pads);
	if (count > 0)
	{
		// The demo backend uses the first pad; don't take over another device.
		std::puts("hud pause gamepad smoke: skipped (a controller is already connected)");
		return true;
	}
	if (SDL_GetKeyboardFocus() != window)
	{
		std::puts("hud pause gamepad smoke: skipped (window has no keyboard focus)");
		return true;
	}
	host.pump_gamepad(); // Drop any previously disconnected controller.

	SDL_VirtualJoystickDesc desc;
	SDL_INIT_INTERFACE(&desc);
	desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
	desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
	desc.button_mask = (Uint32{1} << SDL_GAMEPAD_BUTTON_COUNT) - 1;
	desc.name = "VGUI HUD pause smoke";
	const auto id = SDL_AttachVirtualJoystick(&desc);
	auto* open = st.design->widget("pause_button");
	const auto* skill = st.design->widget("skill1");
	bool ok = false;
	if (id)
	{
		const std::unique_ptr<SDL_Joystick, decltype(&SDL_CloseJoystick)> pad(SDL_OpenJoystick(id), SDL_CloseJoystick);
		const std::unique_ptr<SDL_JoystickID, decltype(&SDL_free)> available(SDL_GetGamepads(&count), SDL_free);
		if (pad && available && count == 1 && *available == id && open && skill)
		{
			host.pump_gamepad(); // Sample neutral first, even after a previous device was held.
			click_hud(st, open);
			const bool opened = finish_hud_frame(&st, false, true, 1.0f / 60.0f) && game_paused(&st);
			const float paused_time = st.time;
			const auto gamepad = SDL_GetGamepadFromID(id);
			const auto focused = [&](std::string_view target) {
				auto* widget = st.design->widget(target);
				return widget && vgui_get_focus(st.ui) == widget;
			};
			const auto tap = [&](SDL_GamepadButton button) {
				if (SDL_GetKeyboardFocus() != window ||
					!SDL_SetJoystickVirtualButton(pad.get(), button, true)) return false;
				const bool was_paused = game_paused(&st);
				SDL_UpdateJoysticks();
				const bool pressed = SDL_GetGamepadButton(gamepad, button);
				host.pump_gamepad();
				const bool finished = finish_hud_frame(&st, was_paused, true, 1.0f / 60.0f);
				const bool released = SDL_SetJoystickVirtualButton(pad.get(), button, false);
				SDL_UpdateJoysticks();
				host.pump_gamepad();
				return pressed && released && !SDL_GetGamepadButton(gamepad, button) && finished;
			};
			ok = opened && gamepad && focused("pause_close") &&
				tap(SDL_GAMEPAD_BUTTON_DPAD_UP) && focused("pause_safe_60") &&
				hud_safe_area_matches(st, 0, "HUD safe area: 0 px") &&
				tap(SDL_GAMEPAD_BUTTON_SOUTH) && hud_safe_area_matches(st, 60, "Preview: 60 px (confirmed: 0 px)") &&
				tap(SDL_GAMEPAD_BUTTON_DPAD_DOWN) && focused("pause_safe_apply") &&
				tap(SDL_GAMEPAD_BUTTON_SOUTH) && game_paused(&st) && hud_safe_area_matches(st, 60, "HUD safe area: 60 px") &&
				tap(SDL_GAMEPAD_BUTTON_DPAD_UP) && tap(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) && focused("pause_safe_100") &&
				tap(SDL_GAMEPAD_BUTTON_SOUTH) && hud_safe_area_matches(st, 100, "Preview: 100 px (confirmed: 60 px)") &&
				tap(SDL_GAMEPAD_BUTTON_EAST) && !game_paused(&st) && vgui_get_focus(st.ui) == skill &&
				hud_safe_area_matches(st, 60, "HUD safe area: 60 px") && st.time == paused_time;
		}
	}
	if (id && !SDL_DetachVirtualJoystick(id)) ok = false;
	host.pump_gamepad(); // Release the backend's disconnected handle before SDL shutdown.
	std::printf("hud pause gamepad smoke: %s (%dx%d, virtual directions/A preview and Apply; B rolls back and refocuses Q)\n",
		ok ? "ok" : "FAIL", st.last_w, st.last_h);
	return ok;
}

int main(int argc, char** argv)
{
	bool smoke = false, check = false;
	fs::path source, billboard_source, nameplate_source;
	for (int i = 1; i < argc; ++i)
	{
		const std::string_view arg = argv[i];
		if (arg == "--smoke") smoke = true;
		else if (arg == "--check-design") check = true;
		else if (arg == "--help")
		{
			std::puts("Usage: vgui_runtime_hud [--smoke | --check-design] [--billboard PATH] [--nameplate PATH] [HUD_PATH]\n"
				"Each path can be a design JSON, a single-file package or a delivery directory.");
			return 0;
		}
		else if (arg == "--billboard" || arg == "--nameplate")
		{
			auto& destination = arg == "--billboard" ? billboard_source : nameplate_source;
			if (!destination.empty() || i + 1 == argc || !*argv[i + 1] || argv[i + 1][0] == '-')
			{
				std::fprintf(stderr, "hud: %s needs exactly one path (see --help)\n", argv[i]);
				return 2;
			}
			destination = fs::u8path(argv[++i]);
		}
		else if (!arg.starts_with('-') && source.empty()) source = fs::u8path(arg);
		else
		{
			std::fprintf(stderr, "hud: unexpected argument '%s' (see --help)\n", argv[i]);
			return 2;
		}
	}
	const bool bundled_hud = source.empty();
	if (bundled_hud) source = fs::u8path(VGUI_SOURCE_DIR) / "sample/res/game-hud.vgui.json";
	if (billboard_source.empty()) billboard_source = fs::u8path(VGUI_SOURCE_DIR) / "sample/res/game-billboard.vgui.json";
	if (nameplate_source.empty()) nameplate_source = fs::u8path(VGUI_SOURCE_DIR) / "sample/res/game-nameplate.vgui.json";
	hud_input input, billboard, nameplate;
	ui::diagnostic error;
	if (!read_design(source, input, error))
	{
		std::fprintf(stderr, "hud: cannot load design (%s): %s\n", error.path.c_str(), error.message.c_str());
		return 1;
	}
	if (!read_design(billboard_source, billboard, error))
	{
		std::fprintf(stderr, "billboard: cannot load design (%s): %s\n", error.path.c_str(), error.message.c_str());
		return 1;
	}
	if (!read_design(nameplate_source, nameplate, error))
	{
		std::fprintf(stderr, "nameplate: cannot load design (%s): %s\n", error.path.c_str(), error.message.c_str());
		return 1;
	}
	if (check) return check_hud(input, billboard, nameplate, bundled_hud);

	auto* wg = new app_mgr();
	// Runtime apps bundle their fonts (sample/res/fonts, see
	// LICENSE-DejaVu.txt) instead of relying on the system fontconfig
	// database: register the file from memory via the C API, then fall back
	// to the system lookup if the bundled file is unavailable.
	font_familys_t* familys = nullptr;
	{
		auto bytes = vgui_sample::read_asset(fs::u8path(VGUI_SOURCE_DIR) / "sample/res/fonts/DejaVuSans.ttf", 16u << 20);
		if (!bytes.empty()) load_font_from_memory(wg->font_ctx, bytes.data(), (long)bytes.size(), "HudBundled");
		familys = new_font_family(wg->font_ctx, "HudBundled", nullptr);
		if (!familys || familys->count <= 0)
			familys = new_font_family(wg->font_ctx,
				"微软雅黑,Tahoma,Arial Unicode MS,Segoe UI,Arial,Consolas,Segoe UI Emoji", 0);
	}
	if (!familys || familys->count <= 0)
		std::fprintf(stderr, "hud: font family has no faces, text is disabled\n");
	hud_state st;
	const auto destroy_host = [&] {
		destroy_hud(&st);
		delete_font_family(familys);
		delete wg;
	};
	if (!build_hud(&st, input, nameplate, wg->font_ctx, familys) ||
		!build_billboard(&st, billboard, wg->font_ctx, familys))
	{
		destroy_host();
		return 1;
	}
	if (!wg->init_gpu(true))
	{
		std::fprintf(stderr, "hud: init_gpu failed\n");
		destroy_host();
		return smoke ? 77 : 2;
	}

	os_window* form = wg->create("vgui runtime HUD (M toggles compositing)",
		kInitialWidth, kInitialHeight, ef_resizable, true);
	if (!form || !form->viewport)
	{
		std::fprintf(stderr, "hud: window creation failed\n");
		destroy_host();
		return smoke ? 77 : 2;
	}
	st.renderer = phase0_renderer_create(wg->device);
	if (!st.renderer)
	{
		std::fprintf(stderr, "hud: 3D renderer creation failed\n");
		wg->wait_gpu();
		destroy_host();
		return 2;
	}
	// This host lays out the HUD and nameplates directly in framebuffer pixels.
	// Keep the backend from rescaling only the screen HUD on a monitor change.
	form->viewport->ui_scale_override = 1.0f;
	form->viewport->ui = st.ui;
	form->sync_ui_scale(true);
	auto* cb = new_ctx_cb();
	rvg_t* vg = cb->new_rvg(cb->ac);
	rvg_t* vg_composite = cb->new_rvg(cb->ac);
	vgui_render_target_desc panel_desc;
	vgui_render_target_desc_default(&panel_desc);
	panel_desc.width = kBillboardWidth;
	panel_desc.height = kBillboardHeight;
	auto* panel_target = vgui_render_target_create(st.panel_ui, wg->vgctx, cb, &panel_desc);
	auto* billboard_texture = vgui_render_target_native_texture(panel_target);
	if (!billboard_texture)
		std::fprintf(stderr, "billboard: cannot create render target: %s\n",
			vgui_render_target_last_error(nullptr));
	// Player camera: slightly above the arena looking at the centre.  The
	// nameplate projection uses the same parameters.
	phase0_camera cam;
	cam.eye[0] = st.cam_eye[0]; cam.eye[1] = st.cam_eye[1]; cam.eye[2] = st.cam_eye[2];
	cam.target[0] = st.cam_target[0]; cam.target[1] = st.cam_target[1];
	cam.target[2] = st.cam_target[2];
	cam.fov_deg = st.cam_fov;
	phase0_renderer_set_camera(st.renderer, &cam);

	vg_fbo_t* fbo = &form->fbo;
	FpsCounter fps;
	hud_frame_clock clock;
	runtime_cx rtc;
	int smoke_frames = 0;
	bool ok = billboard_texture != nullptr;
	float upms = 0.0f, drawms = 0.0f;
	const auto smoke_selection_matches = [&] {
		if (!bundled_hud) return true;
		auto* target = st.design->widget("selection_panel");
		if (!target || bool(vgui_widget_get_visible(target)) != (st.selected >= 0)) return false;
		const auto name = st.design->inspect_data("selection.name");
		const auto hp = st.design->inspect_data("selection.hp_ratio");
		const auto mana = st.design->inspect_data("selection.mana_ratio");
		if (!name || !hp || !mana) return false;
		if (st.selected < 0) return !name->published && !hp->published && !mana->published;
		const auto matches = [](const ui::data_field_snapshot& field, const ui::value& expected) {
			return field.published == expected && !field.targets.empty() &&
				std::ranges::all_of(field.targets, [&](const auto& t) { return t.effective == expected; });
		};
		return matches(*name, ui::value{unit_name(st.selected)}) &&
			matches(*hp, ui::value{static_cast<double>(st.ent_hp[st.selected])}) &&
			matches(*mana, ui::value{static_cast<double>(st.ent_mp[st.selected])});
	};

	// Startup mode can be pinned with VGUI_HUD_MODE=0/1; with it set the smoke
	// run stays on one compositing path (handy for regression tests).
	bool mode_pinned = false;
	if (const char* m = std::getenv("VGUI_HUD_MODE"); m && *m)
	{
		st.mode = (*m == '1') ? 1 : 0;
		mode_pinned = true;
	}

	while (billboard_texture && !st.quit)
	{
		fps.tick();
		const bool was_paused = game_paused(&st);
		if (wg->get_event() < 0)
			break;

		const bool drawable = vgpu_acquire_swapchain(wg->vgctx, fbo, 1, true) != 0;
		// Sample *after* acquire so that even a slow failed acquire drops
		// its elapsed time rather than adding it to the next successful step.
		const float delta = clock.sample(SDL_GetTicks());
		if (!drawable)
		{
			finish_hud_frame(&st, was_paused, false, 0.0f);
			continue;
		}

		const int cw = (int)fbo->display_size.x;
		const int ch = (int)fbo->display_size.y;
		if (!layout_hud(&st, cw, ch))
		{
			std::fprintf(stderr, "hud: invalid viewport %dx%d\n", cw, ch);
			ok = false;
			break;
		}
		if (fbo->upsize)
		{
			fbo->upsize = false;
			vg->width = fbo->display_size.x;
			vg->height = fbo->display_size.y;
			vg_composite->width = fbo->display_size.x;
			vg_composite->height = fbo->display_size.y;
		}
		if (st.mode == 1)
			sync_ui_fbo(wg->vgctx, &st, cw, ch);

		// Exercise picking in a drawable batch. A real failed acquire
		// intentionally discards input and is covered by the headless probe.
		if (smoke && smoke_frames == 15)
		{
			float px = 0.0f, py = 0.0f;
			const auto pv = build_view_projection(&st, cw, ch);
			if (project_point(entity_center(&st, 0), pv, cw, ch, &px, &py))
				click_hud(st, 1, px, py);
		}
		if (smoke && smoke_frames == 19) click_hud(st, 3, 4, 4);

		// Keep the smoke test's click pose independent of GPU and window startup time.
		if (!finish_hud_frame(&st, was_paused, true, smoke ? 1.0f / 60.0f : delta))
		{
			std::fputs("hud: could not lay out the safe-area preview\n", stderr);
			ok = false;
			break;
		}
		if (!publish_selection(&st) || !update_nameplates(&st, cw, ch) || !publish_billboard(&st))
		{
			std::fputs("hud: could not publish world UI data\n", stderr);
			ok = false;
			break;
		}
		rtc.begin();
		st.design->advance_animations(delta);
		st.plate_design->advance_animations(delta);
		vgui_update(st.ui, delta);
		upms = (float)rtc.end();

		// 3D first: it owns its command buffer and submits immediately.
		feed_scene(&st);
		phase0_renderer_resize(st.renderer, cw, ch);
		phase0_renderer_render(st.renderer, st.time);

		// Record the HUD.
		rtc.begin();
		cb->clear(vg);
		cb->reset_clip(vg, 1);
		vgui_draw(st.ui, cb, vg);
		drawms = (float)rtc.end();

		// The engine composites first: scene into the swapchain inside vgpu's
		// pending command buffer, then the HUD pass(es) with load-op LOAD.
		// The blit and dependent HUD passes stay in one vgpu command buffer.
		fbo->clear = false;
		blit_scene_to_swapchain(wg->vgctx, fbo, &st);

		// Record the billboard as the first item in the same vgpu submission.
		// Phase0 samples the resulting texture on the next frame.
		st.panel_design->advance_animations(delta);
		vgui_update(st.panel_ui, delta);
		ovg_draw_data_t items[3] = {};
		if (!vgui_render_target_record_context(panel_target, st.panel_ui, &items[0]))
		{
			std::fprintf(stderr, "billboard: cannot record render target: %s\n",
				vgui_render_target_last_error(panel_target));
			vgpu_render_frame(wg->vgctx, nullptr, 0); // Finish the already-acquired swapchain frame.
			ok = false;
			break;
		}
		size_t item_count = 1;
		if (smoke && (items[0].count == 0 || items[0].i_count == 0))
		{
			std::fputs("billboard smoke: no recorded geometry\n", stderr);
			ok = false;
		}

		if (st.mode == 0)
		{
			items[item_count] = get_draw_list(vg);
			items[item_count].fbo = fbo;
			++item_count;
		}
		else
		{
			ovg_texture_r composite = {};
			composite.tex = &st.ui_tex;
			composite.rc = { -1, 0, 0, 0 };		// whole texture
			composite.sliced = { 0, 0, 0, 0 };	// no 9-slice
			composite.dst = { 0, 0, cw, ch };
			composite.color = 0xFFFFFFFFu;
			cb->clear(vg_composite);
			cb->reset_clip(vg_composite, 1);
			cb->add_texture(vg_composite, &composite);

			items[item_count] = get_draw_list(vg);
			items[item_count].fbo = &st.ui_fbo;
			++item_count;
			items[item_count] = get_draw_list(vg_composite);
			items[item_count].fbo = fbo;
			++item_count;
		}
		vgpu_render_frame(wg->vgctx, items, item_count);
		// A new texture has undefined contents until the first write.
		if (st.frames == 0)
			phase0_renderer_set_billboard(st.renderer, billboard_texture, kBillboardCenter,
				kBillboardWorldWidth, kBillboardWorldHeight);

		++st.frames;
		if (st.frames % 20 == 0)
			draw_status(&st, &fps, upms, drawms);

		if (smoke)
		{
			// Mid-run window resize exercises the swapchain-recreate path
			// (vg->width, ui_fbo reset, native texture rebind).
			if (smoke_frames == 10)
				SDL_SetWindowSize(form->window, 1000, 700);
			if (smoke_frames == 15)
			{
				const bool pass = st.selected == 0 && smoke_selection_matches();
				ok = ok && pass;
				std::printf("pick self-test: %s (selected=%d)\n", pass ? "ok" : "FAIL", st.selected);
			}
			if (smoke_frames == 19)
			{
				const bool pass = st.selected == -1 && smoke_selection_matches();
				ok = ok && pass;
				std::printf("deselect self-test: %s (selected=%d)\n", pass ? "ok" : "FAIL", st.selected);
			}
			// Exercise both modes before exiting (unless pinned).
			if (!mode_pinned && st.frames == 20) st.mode = 1;
			if (++smoke_frames >= 40)
				break;
		}
	}

	if (smoke)
	{
		ok = ok && smoke_frames == 40;
		if (ok && bundled_hud) ok = smoke_pause_gamepad(*wg, form->window, st);
	}
	wg->wait_gpu();
	if (st.ui_tex_ready)
		vgpu_texture_fini_native(wg->vgctx, &st.ui_tex);
	if (st.ui_fbo.ctx)
		vgpu_destroy_fbo(&st.ui_fbo);
	phase0_renderer_destroy(st.renderer); // Stops borrowing the billboard texture.
	vgui_render_target_destroy(panel_target);
	form->viewport->ui = nullptr;
	destroy_hud(&st);
	delete_font_family(familys);
	cb->destroy_rvg(vg);
	cb->destroy_rvg(vg_composite);
	free_ctx_cb(cb);
	delete wg;

	if (smoke)
		std::printf("hud smoke: %s (%d frames, mode %d)\n",
			ok ? "ok" : "failed", st.frames, st.mode);
	return ok ? 0 : 1;
}
