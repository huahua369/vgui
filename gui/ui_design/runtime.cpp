#include "runtime.h"
#include "primitive_runtime.h"
#include "collection_runtime.h"
#include "container_runtime.h"
#include "gradient_schema.h"
#include "../vgui_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <system_error>
#include <utility>

namespace vgui::ui_design {
namespace {
const value& property(const node& n, std::string_view key) {
    auto it = n.props.find(key);
    return it == n.props.end() ? find_property(n.type, key)->default_value : it->second;
}
float number(const node& n, std::string_view key) { return static_cast<float>(std::get<double>(property(n, key))); }
const std::string& text(const node& n, std::string_view key) { return std::get<std::string>(property(n, key)); }
bool boolean(const node& n, std::string_view key) { return std::get<bool>(property(n, key)); }

struct widget_properties {
    const node& item;
    bool has(std::string_view key) const { return item.props.contains(key); }
    float number(std::string_view key) const { return ui_design::number(item, key); }
    bool boolean(std::string_view key) const { return ui_design::boolean(item, key); }
    const std::string& text(std::string_view key) const { return ui_design::text(item, key); }
    std::optional<std::uint32_t> color(std::string_view key) const { return parse_text_color(text(key)); }
};

struct gradient_paint {
    vgui_gradient_desc desc{};
    std::vector<vgui_gradient_stop> stops;
};

bool read_gradient(gradient_paint& result, const widget_properties& props) {
    static_assert(max_gradient_stops == VGUI_GRADIENT_MAX_STOPS);
    auto& paint = result.desc;
    vgui_gradient_desc_default(&paint);
    const auto& kind = props.text("gradient_kind");
    const auto& spread = props.text("gradient_extend");
    paint.kind = kind == "radial" ? VGUI_GRADIENT_RADIAL : kind == "sweep" ? VGUI_GRADIENT_SWEEP : VGUI_GRADIENT_LINEAR;
    paint.extend = spread == "repeat" ? VGUI_GRADIENT_REPEAT : spread == "reflect" ? VGUI_GRADIENT_REFLECT : VGUI_GRADIENT_PAD;
    paint.x0 = props.number(kind == "linear" ? "gradient_x0" : "gradient_center_x");
    paint.y0 = props.number(kind == "linear" ? "gradient_y0" : "gradient_center_y");
    paint.x1 = props.number(kind == "linear" ? "gradient_x1" : "gradient_outer_x");
    paint.y1 = props.number(kind == "linear" ? "gradient_y1" : "gradient_outer_y");
    paint.radius0 = props.number("gradient_radius0");
    paint.radius1 = props.number("gradient_radius1");
    paint.ellipse = props.boolean("gradient_ellipse");
    paint.start_degrees = props.number("gradient_angle0");
    paint.end_degrees = props.number("gradient_angle1");
    constexpr std::string_view affine[] = {"gradient_affine_xx", "gradient_affine_yx", "gradient_affine_xy",
        "gradient_affine_yy", "gradient_affine_tx", "gradient_affine_ty"};
    for (std::size_t i = 0; i < std::size(affine); ++i) paint.affine[i] = props.number(affine[i]);
    std::vector<gradient_stop> decoded;
    std::string error;
    if (!decode_gradient_stops(props.text("gradient_stops"), decoded, error)) return false;
    result.stops.reserve(decoded.size());
    for (const auto& stop : decoded) result.stops.push_back({stop.offset, *parse_text_color(stop.color)});
    return true;
}

using linear_color = std::array<float, 4>;
linear_color linear_rgba(vgui_color c) {
    const auto linear_channel = [](unsigned x) {
        const float srgb = float(x & 255u) / 255.f;
        return srgb <= .04045f ? srgb / 12.92f : std::pow((srgb + .055f) / 1.055f, 2.4f);
    };
    return {linear_channel(c >> 16), linear_channel(c >> 8), linear_channel(c), float(c >> 24) / 255.f};
}

std::uint32_t color_byte(float x) {
    return static_cast<std::uint32_t>(std::lround(std::clamp(x, 0.f, 1.f) * 255.f));
}

std::uint32_t srgb_byte(float linear) {
    return color_byte(linear <= .0031308f ? 12.92f * linear : 1.055f * std::pow(linear, 1.f / 2.4f) - .055f);
}

vgui_color fade_color(const linear_color& source, const linear_color& target, float t) {
    // Keep the original alpha envelope. A partially transparent target can
    // dim a highlight, but can never turn its transparent endpoints opaque.
    const float target_alpha = source[3] * target[3];
    const float alpha = std::lerp(source[3], target_alpha, t);
    std::uint32_t packed = color_byte(alpha);
    for (int i = 0; i < 3; ++i) {
        const float channel = alpha > 0.f ? std::lerp(source[i] * source[3], target[i] * target_alpha, t) / alpha
            : std::lerp(source[i], target[i], t);
        packed = (packed << 8) | srgb_byte(channel);
    }
    return packed;
}

struct gradient_key_stop {
    vgui_gradient_stop authored;
    linear_color premultiplied;
};

gradient_key_stop key_stop(vgui_gradient_stop stop) {
    auto linear = linear_rgba(stop.color);
    for (int i = 0; i < 3; ++i) linear[i] *= linear[3];
    return {stop, linear};
}

vgui_gradient_stop blend_key_stop(const gradient_key_stop& from, const gradient_key_stop& to, double t) {
    if (&from == &to || t == 0.) return from.authored;
    if (t == 1.) return to.authored;
    // Both palettes have validated stop gaps, so one convex blend preserves their order.
    const auto offset = static_cast<float>(std::lerp(double(from.authored.offset), double(to.authored.offset), t));
    // In particular, preserve the RGB bytes of identical transparent colors.
    if (from.authored.color == to.authored.color) return {offset, from.authored.color};

    const auto& a = from.premultiplied;
    const auto& b = to.premultiplied;
    const double alpha = std::lerp(double(a[3]), double(b[3]), t);
    if (alpha == 0.) return {offset, 0};
    std::uint32_t packed = color_byte(static_cast<float>(alpha));
    for (int i = 0; i < 3; ++i) {
        const auto channel = static_cast<float>(std::lerp(double(a[i]), double(b[i]), t) / alpha);
        packed = (packed << 8) | srgb_byte(channel);
    }
    return {offset, packed};
}

// Descriptor fields in gradient_geometry_axis order; the gradient kinds share storage.
constexpr auto gradient_geometry_members = std::array{
    &vgui_gradient_desc::x0, &vgui_gradient_desc::y0, &vgui_gradient_desc::x1, &vgui_gradient_desc::y1,
    &vgui_gradient_desc::x0, &vgui_gradient_desc::y0, &vgui_gradient_desc::x1, &vgui_gradient_desc::y1,
    &vgui_gradient_desc::start_degrees, &vgui_gradient_desc::end_degrees,
    &vgui_gradient_desc::radius0, &vgui_gradient_desc::radius1,
};
static_assert(gradient_geometry_members.size() == gradient_geometry_channels.size());
using gradient_geometry_values = std::array<double, gradient_geometry_channels.size()>;

struct gradient_key_pose {
    double x, y;
    std::array<double, 3> tint;
    double opacity;
    gradient_geometry_values geometry;
};

gradient_key_pose key_pose(const gradient_keyframe& key, const gradient_geometry_values& authored) {
    const auto color = *parse_text_color(key.tint);
    const auto channel = [&](unsigned shift) { return double((color >> shift) & 255u) / 255.; };
    gradient_geometry_values geometry;
    for (std::size_t i = 0; i < geometry.size(); ++i) geometry[i] = key.geometry[i].value_or(authored[i]);
    return {key.x, key.y, {channel(16), channel(8), channel(0)}, key.opacity, geometry};
}

struct gradient_key {
    enum class easing { step, linear, smooth };
    double offset;
    easing interpolation;
    gradient_key_pose pose;
    std::vector<gradient_key_stop> palette; // Empty uses the widget's base palette.
};

gradient_key resolve_gradient_key(const gradient_keyframe& key, const gradient_geometry_values& authored) {
    using easing = gradient_key::easing;
    const auto interpolation = key.interpolation == "step" ? easing::step :
        key.interpolation == "smooth" ? easing::smooth : easing::linear;
    gradient_key resolved{key.offset, interpolation, key_pose(key, authored), {}};
    resolved.palette.reserve(key.stops.size());
    for (const auto& stop : key.stops)
        resolved.palette.push_back(key_stop({stop.offset, *parse_text_color(stop.color)}));
    return resolved;
}

struct gradient_key_sample {
    gradient_key_pose pose;
    const gradient_key& start;
    const gradient_key& end;
    double blend;
};

gradient_key_sample sample_gradient_keys(std::span<const gradient_key> keys, double seconds, double duration) {
    const auto next = std::upper_bound(keys.begin(), keys.end(), seconds,
        [&](double time, const gradient_key& key) { return time < key.offset * duration; });
    const auto& start = next == keys.begin() ? keys.front() : *(next - 1);
    const double start_time = start.offset * duration;
    if (next == keys.begin() || next == keys.end() || start.interpolation == gradient_key::easing::step || seconds == start_time)
        return {start.pose, start, start, 0.};
    double t = (seconds - start_time) / (next->offset * duration - start_time);
    if (start.interpolation == gradient_key::easing::smooth) t = t * t * (3. - 2. * t);
    auto pose = start.pose;
    const auto& end = next->pose;
    pose.x = std::lerp(pose.x, end.x, t);
    pose.y = std::lerp(pose.y, end.y, t);
    for (std::size_t i = 0; i < pose.tint.size(); ++i) pose.tint[i] = std::lerp(pose.tint[i], end.tint[i], t);
    pose.opacity = std::lerp(pose.opacity, end.opacity, t);
    for (std::size_t i = 0; i < pose.geometry.size(); ++i)
        pose.geometry[i] = std::lerp(pose.geometry[i], end.geometry[i], t);
    return {pose, start, *next, t};
}

vgui_gradient_stop sample_gradient_stop(const gradient_key_sample& sample, std::span<const gradient_key_stop> base,
        std::size_t index) {
    const auto& from = sample.start.palette.empty() ? base[index] : sample.start.palette[index];
    const auto& to = sample.end.palette.empty() ? base[index] : sample.end.palette[index];
    return blend_key_stop(from, to, sample.blend);
}

vgui_color tint_color(vgui_color source, const gradient_key_pose& pose) {
    const auto scaled = [&](unsigned shift, double factor) {
        return static_cast<vgui_color>(std::lround(((source >> shift) & 255u) * factor)) << shift;
    };
    // Alpha is scaled separately so tint never changes the palette's alpha envelope.
    return scaled(24, pose.opacity) | scaled(16, pose.tint[0]) | scaled(8, pose.tint[1]) | scaled(0, pose.tint[2]);
}

struct gradient_animation {
    enum class effect { shine, color, keyframes };
    vgui_widget* widget;
    gradient_paint source;
    double duration;
    bool loop;
    effect mode;
    float dx = 0, dy = 0;
    linear_color target{};
    std::vector<linear_color> base_colors;
    std::vector<gradient_key_stop> base_palette;
    std::vector<gradient_key> keys;
    double tx = 0, ty = 0; // Keep authored translation in double precision for keyframe addition.
    std::array<bool, gradient_geometry_channels.size()> active_geometry{};
    double elapsed = 0;
    bool sampled = false;
    std::optional<gradient_keyframe_draft> draft;

    void resolve_keys(std::span<const gradient_keyframe> decoded, const gradient_geometry_values& authored) {
        if (decoded.empty()) return;
        base_palette.reserve(source.stops.size());
        for (const auto& stop : source.stops) base_palette.push_back(key_stop(stop));
        keys.reserve(decoded.size());
        for (const auto& key : decoded) keys.push_back(resolve_gradient_key(key, authored));
    }

    double loop_time(double seconds) const {
        const double remainder = std::fmod(seconds, duration);
        if (mode == effect::keyframes && remainder != 0) {
            // A computed multiple of a decimal duration can be just below the
            // mathematical boundary. Match the represented boundary exactly,
            // without wrapping the preceding representable time.
            const double cycles = std::round(seconds / duration);
            if (cycles < 0x1p53 && cycles * duration == seconds) return 0;
        }
        return remainder;
    }

    void advance(double delta) {
        sample(loop ? loop_time(elapsed + loop_time(delta)) : std::min(elapsed + delta, duration));
    }

    void seek(double seconds, bool inspect_loop_end, std::optional<gradient_keyframe_draft> preview) {
        auto local = loop ? loop_time(seconds) : std::min(seconds, duration);
        if (inspect_loop_end && loop && mode == effect::keyframes && seconds > 0 && local == 0)
            local = duration;
        sample(local, std::move(preview));
    }

    void sample(double next, std::optional<gradient_keyframe_draft> preview = {}) {
        if (mode != effect::keyframes) preview.reset();
        if (sampled && next == elapsed && draft == preview) return;
        elapsed = next;
        sampled = true;
        draft = std::move(preview);
        const auto& stops = source.stops;
        auto paint = source.desc;
        std::array<vgui_gradient_stop, max_gradient_stops> frame;
        if (mode == effect::keyframes) {
            if (keys.empty()) return;
            const auto key = sample_gradient_keys(keys, elapsed, duration);
            const auto& pose = key.pose;
            paint.affine[4] = static_cast<float>(tx + pose.x);
            paint.affine[5] = static_cast<float>(ty + pose.y);
            for (std::size_t i = 0; i < pose.geometry.size(); ++i) {
                if (!active_geometry[i]) continue;
                const float sampled = static_cast<float>(pose.geometry[i]);
                paint.*gradient_geometry_members[i] = draft ? draft->geometry[i].value_or(sampled) : sampled;
            }
            for (std::size_t i = 0; i < stops.size(); ++i) {
                frame[i] = sample_gradient_stop(key, base_palette, i);
                if (draft && draft->color && draft->color->index == i)
                    frame[i].color = draft->color->color;
                frame[i].color = tint_color(frame[i].color, pose);
            }
            if (draft && draft->stop) {
                const auto [i, offset] = *draft->stop;
                if (i < stops.size() && offset >= 0.f && offset <= 1.f &&
                    (i == 0 || offset - frame[i - 1].offset >= gradient_stop_min_gap) &&
                    (i + 1 == stops.size() || frame[i + 1].offset - offset >= gradient_stop_min_gap))
                    frame[i].offset = offset;
            }
            if (!vgui_gradient_set(widget, &paint, frame.data(), stops.size())) {
                // Interpolated endpoints or angles can coincide between valid keys.
                // Even a positive radius gap can collapse when rounded to float.
                // Restore authored geometry, not a previous frame; keep this sample's translation and stops.
                auto fallback = source.desc;
                fallback.affine[4] = paint.affine[4];
                fallback.affine[5] = paint.affine[5];
                vgui_gradient_set(widget, &fallback, frame.data(), stops.size());
            }
            return;
        }
        const auto phase = static_cast<float>(elapsed / duration);
        if (mode == effect::shine) {
            paint.affine[4] += dx * (phase - .5f);
            paint.affine[5] += dy * (phase - .5f);
            vgui_gradient_set(widget, &paint, stops.data(), stops.size());
        } else {
            const float leg = loop ? 1.f - std::abs(2.f * phase - 1.f) : phase;
            const float t = leg * leg * (3.f - 2.f * leg);
            for (std::size_t i = 0; i < stops.size(); ++i)
                frame[i] = {stops[i].offset, t == 0.f ? stops[i].color : fade_color(base_colors[i], target, t)};
            vgui_gradient_set(widget, &paint, frame.data(), stops.size());
        }
    }
};

vgui_align alignment(std::string_view value) {
    if (value == "start") return VGUI_ALIGN_START;
    if (value == "end") return VGUI_ALIGN_END;
    if (value == "center") return VGUI_ALIGN_CENTER;
    if (value == "stretch") return VGUI_ALIGN_STRETCH;
    return VGUI_ALIGN_AUTO;
}

vgui_anchor_mode anchor_mode(std::string_view value) {
    if (value == "center") return VGUI_ANCHOR_CENTER;
    if (value == "end") return VGUI_ANCHOR_END;
    if (value == "stretch") return VGUI_ANCHOR_STRETCH;
    return VGUI_ANCHOR_START;
}

void apply_widget_properties(vgui_widget* widget, const widget_properties& p, bool document_root) {
    vgui_widget_set_pos(widget, p.number("x"), p.number("y"));
    vgui_widget_set_size(widget, p.number("width"), p.number("height"));
    vgui_widget_set_grow(widget, p.number("grow"));
    vgui_widget_set_visible(widget, p.boolean("visible"));
    vgui_widget_set_enabled(widget, p.boolean("enabled"));
    if (p.has("min_width") || p.has("min_height")) vgui_widget_set_min_size(widget, p.number("min_width"), p.number("min_height"));
    if (p.has("max_width") || p.has("max_height")) vgui_widget_set_max_size(widget, p.number("max_width"), p.number("max_height"));
    if (p.has("margin_left") || p.has("margin_top") || p.has("margin_right") || p.has("margin_bottom"))
        vgui_widget_set_margin(widget, p.number("margin_left"), p.number("margin_top"), p.number("margin_right"), p.number("margin_bottom"));
    if (p.has("align_self")) vgui_widget_set_align_self(widget, alignment(p.text("align_self")));
    // An unset page background leaves backing content visible, without
    // changing the normal panel defaults or overall widget opacity.
    const auto background = p.color("background");
    if (background || document_root)
        vgui_widget_set_background(widget, detail::primitive_theme_override(background.value_or(0)));
    const auto border = p.color("border_color");
    if (border || p.has("border_width"))
        vgui_widget_set_border(widget, border ? (*border ? *border : 1u) : 0,
            p.has("border_width") ? p.number("border_width") : 1.f);
    if (p.has("rounding")) vgui_widget_set_rounding(widget, p.number("rounding"));
    if (p.has("opacity")) vgui_widget_set_opacity(widget, p.number("opacity"));
    if (p.has("input_enabled")) vgui_widget_set_input_enabled(widget, p.boolean("input_enabled"));
    const auto& focusable = p.text("focusable");
    if (focusable != "default") vgui_widget_set_focusable(widget, focusable == "yes");
    if (p.has("focus_alpha")) vgui_widget_set_focus_alpha(widget, p.number("focus_alpha"));
    const auto& cursor = p.text("cursor");
    if (cursor != "default") {
        constexpr std::pair<std::string_view, vgui_cursor> cursors[] = {
            {"arrow", VGUI_CURSOR_ARROW}, {"text", VGUI_CURSOR_IBEAM}, {"wait", VGUI_CURSOR_WAIT},
            {"no", VGUI_CURSOR_NO}, {"hand", VGUI_CURSOR_HAND}, {"size_h", VGUI_CURSOR_SIZE_H}, {"size_v", VGUI_CURSOR_SIZE_V},
        };
        for (const auto& [name, shape] : cursors) if (cursor == name) vgui_widget_set_cursor(widget, shape);
    }
    if (p.has("tooltip")) vgui_widget_set_tooltip(widget, p.text("tooltip").c_str());
    if (p.has("tooltip_delay")) vgui_widget_set_tooltip_delay(widget, p.number("tooltip_delay"));
    if (p.has("tooltip_enabled")) vgui_widget_set_tooltip_enabled(widget, p.boolean("tooltip_enabled"));
    if (p.has("tooltip_when_disabled")) vgui_widget_set_tooltip_when_disabled(widget, p.boolean("tooltip_when_disabled"));
    if (p.text("tooltip_anchor") == "widget") vgui_widget_set_tooltip_anchor(widget, VGUI_TOOLTIP_ANCHOR_WIDGET);
    if (p.has("a11y_name")) vgui_widget_set_a11y_name(widget, p.text("a11y_name").c_str());
}

void apply_font(vgui_widget* widget, const node& n) {
    const float size = number(n, "font_size");
    if (size != 0) vgui_widget_set_font_size(widget, size);

    const auto& weight = text(n, "font_weight");
    if (weight == "regular") vgui_widget_set_font_weight(widget, VGUI_FONT_WEIGHT_REGULAR);
    else if (weight == "medium") vgui_widget_set_font_weight(widget, VGUI_FONT_WEIGHT_MEDIUM);
    else if (weight == "semi_bold") vgui_widget_set_font_weight(widget, VGUI_FONT_WEIGHT_SEMI_BOLD);
    else if (weight == "bold") vgui_widget_set_font_weight(widget, VGUI_FONT_WEIGHT_BOLD);

    const auto& slant = text(n, "font_slant");
    if (slant == "normal") vgui_widget_set_font_slant(widget, VGUI_FONT_SLANT_NORMAL);
    else if (slant == "italic") vgui_widget_set_font_slant(widget, VGUI_FONT_SLANT_ITALIC);
    else if (slant == "oblique") vgui_widget_set_font_slant(widget, VGUI_FONT_SLANT_OBLIQUE);

    if (const auto color = parse_text_color(text(n, "text_color"))) {
        // VGUI reserves 0 for theme inheritance. Transparent black still
        // needs a nonzero RGB bit to represent an explicit transparent color.
        vgui_widget_set_text_color(widget, *color == 0 ? 1u : *color);
    }
}
pixel_rect intersect(pixel_rect a, pixel_rect b) {
    float x = std::max(a.x, b.x), y = std::max(a.y, b.y);
    return {x, y, std::max(0.f, std::min(a.x+a.width,b.x+b.width)-x),
        std::max(0.f, std::min(a.y+a.height,b.y+b.height)-y)};
}
// Runtime paint requires strictly increasing stops; persisted keys also require
// the document's minimum gap. A float-rounded blend can fall one ULP short.
void space_captured_stops(std::vector<gradient_stop>& stops) {
    for (std::size_t i = 1; i < stops.size(); ++i) {
        const auto prev = stops[i - 1].offset;
        auto& offset = stops[i].offset;
        if (offset - prev >= gradient_stop_min_gap) continue;
        offset = prev + gradient_stop_min_gap;
        if (offset - prev < gradient_stop_min_gap) offset = std::nextafter(offset, 2.f);
    }
    if (stops.back().offset <= 1.f) return;
    stops.back().offset = 1.f;
    for (std::size_t i = stops.size() - 1; i > 0; --i) {
        const auto next = stops[i].offset;
        auto& offset = stops[i - 1].offset;
        if (next - offset >= gradient_stop_min_gap) break;
        offset = next - gradient_stop_min_gap;
        if (next - offset < gradient_stop_min_gap) offset = std::nextafter(offset, -1.f);
    }
}
}

gradient_keyframe capture_gradient_pose(std::string_view kind, const gradient_geometry_values& authored,
        std::span<const gradient_stop> stops, std::span<const gradient_keyframe> keys, double time, double duration) {
    gradient_keyframe result;
    auto geometry = authored;
    if (keys.empty()) {
        result.stops.assign(stops.begin(), stops.end());
    } else {
        std::vector<gradient_key> resolved;
        resolved.reserve(keys.size());
        for (const auto& key : keys) resolved.push_back(resolve_gradient_key(key, authored));
        const auto sample = sample_gradient_keys(resolved, time, duration);
        const auto& pose = sample.pose;
        result.x = pose.x;
        result.y = pose.y;
        result.opacity = pose.opacity;
        char tint[8];
        std::snprintf(tint, sizeof(tint), "#%02X%02X%02X", unsigned(color_byte(float(pose.tint[0]))),
            unsigned(color_byte(float(pose.tint[1]))), unsigned(color_byte(float(pose.tint[2]))));
        result.tint = tint;
        using easing = gradient_key::easing;
        result.interpolation = sample.start.interpolation == easing::step ? "step" :
            sample.start.interpolation == easing::smooth ? "smooth" : "linear";
        const auto coordinate = [&](gradient_geometry_axis axis) { return float(pose.geometry[std::size_t(axis)]); };
        if (!detail::gradient_shape_error(kind, coordinate, true)) geometry = pose.geometry;

        std::vector<gradient_key_stop> base;
        base.reserve(stops.size());
        for (const auto& stop : stops) base.push_back(key_stop({stop.offset, *parse_text_color(stop.color)}));
        result.stops.reserve(stops.size());
        for (std::size_t i = 0; i < stops.size(); ++i) {
            const auto stop = sample_gradient_stop(sample, base, i);
            char rgba[10];
            std::snprintf(rgba, sizeof(rgba), "#%06X%02X", unsigned(stop.color & 0xffffffu), unsigned(stop.color >> 24));
            result.stops.push_back({stop.offset, rgba});
        }
        space_captured_stops(result.stops);
    }
    for (std::size_t i = 0; i < result.geometry.size(); ++i)
        if (gradient_geometry_channels[i].applies_to(kind)) result.geometry[i] = geometry[i];
    return result;
}

struct runtime::mounted_tree {
    struct modal {
        vgui_widget* panel;
        vgui_widget* return_focus = nullptr;
    };
    struct entry {
        std::string id, action;
        vgui_widget* widget = nullptr;
        bool placeholder = false;
        runtime_bindings::action_handler handler = nullptr;
        void* user = nullptr;
        std::map<std::pair<vgui_item_id, int>, std::string> row_actions;
        const modal* modal_scope = nullptr;
        const modal* open_modal = nullptr;
        bool close_modal = false;
        mounted_tree* tree = nullptr; // For button activations.
    };
    struct menu_actions {
        const entry* owner = nullptr;
        std::map<vgui_item_id, std::string> actions;
    };
    struct combo_state {
        vgui_widget* button = nullptr;
        vgui_widget* menu = nullptr;
        std::vector<std::pair<vgui_item_id, std::string>> options; // Menu item ID -> option value.
        int selected = -1;
        std::string placeholder, node_id, action;
        runtime_bindings::action_handler handler = nullptr;
        void* user = nullptr;

        int index_of(const std::string& value) const {
            for (std::size_t i = 0; i < options.size(); ++i)
                if (options[i].second == value) return static_cast<int>(i);
            return -1;
        }
        bool is_open() const { return menu && vgui_menu_is_open(menu); }
        void close() const { if (is_open()) vgui_menu_close(menu); }
        void sync_button() const {
            if (!button || !menu) return;
            std::string label = placeholder;
            if (selected >= 0 && selected < static_cast<int>(options.size())) {
                const char* text = vgui_menu_get_item_text(menu, options[selected].first);
                if (text && *text) label = text;
            }
            if (label != vgui_widget_get_text(button)) vgui_widget_set_text(button, label.c_str());
        }
        void sync_checks() const {
            if (!menu) return;
            for (std::size_t i = 0; i < options.size(); ++i)
                vgui_menu_set_item_checked(menu, options[i].first, static_cast<int>(i) == selected ? 1 : 0);
        }
        void open() const {
            if (!menu || !button || options.empty()) return;
            sync_checks();
            vgui_menu_open_below(menu, button);
            if (selected >= 0 && is_open()) vgui_menu_set_cursor(menu, options[selected].first);
        }
        void select(int index, bool notify) {
            if (index < 0 || index >= static_cast<int>(options.size()) || index == selected) return;
            selected = index;
            sync_button();
            sync_checks();
            if (notify && handler && !action.empty()) handler(node_id, action, user);
        }
        void step(int direction) {
            const int count = static_cast<int>(options.size());
            int current = selected;
            for (int attempt = 0; attempt < count; ++attempt) {
                current += direction;
                if (current < 0) current = count - 1;
                else if (current >= count) current = 0;
                if (vgui_menu_get_item_enabled(menu, options[current].first)) {
                    select(current, true);
                    return;
                }
            }
        }
        void select_end(bool last) {
            const int count = static_cast<int>(options.size());
            for (int i = last ? count - 1 : 0; last ? i >= 0 : i < count; last ? --i : ++i)
                if (vgui_menu_get_item_enabled(menu, options[i].first)) {
                    select(i, true);
                    return;
                }
        }
        static void button_event(vgui_widget* widget, const vgui_event* event, void* user) {
            auto& c = *static_cast<combo_state*>(user);
            if (widget != c.button || !event) return;
            if (event->type == VGUI_EVENT_CLICK) {
                if (c.is_open()) c.close();
                else c.open();
                return;
            }
            if (event->type != VGUI_EVENT_KEY_DOWN || c.is_open()) return;
            switch (event->key) {
            case VGUI_KEY_UP:
            case VGUI_KEY_DOWN:
                if (event->mods & VGUI_MOD_ALT) c.open();
                else c.step(event->key == VGUI_KEY_DOWN ? 1 : -1);
                break;
            case VGUI_KEY_HOME: c.select_end(false); break;
            case VGUI_KEY_END: c.select_end(true); break;
            case VGUI_KEY_ESCAPE: c.close(); break;
            default: break;
            }
        }
        static void menu_event(vgui_widget* menu, vgui_item_id item, void* user) {
            auto& c = *static_cast<combo_state*>(user);
            if (menu != c.menu) return;
            for (std::size_t i = 0; i < c.options.size(); ++i)
                if (c.options[i].first == item) {
                    c.select(static_cast<int>(i), true);
                    return;
                }
        }
    };
    struct data_target {
        vgui_widget* widget;
        std::string_view node; // Points to the stable entry ID in this mount.
        std::string_view property; // Points into the schema.
        value fallback;
        std::string text_key;
        float min = 0, max = 0;
        double transition_seconds = 0;
        struct {
            float from = 0, to = 0;
            double elapsed = 0;
        } tween{};

        value current_value() const {
            if (property == "text") return std::string(vgui_widget_get_text(widget));
            if (property == "value") return static_cast<double>(vgui_widget_get_value(widget));
            if (property == "visible") return vgui_widget_get_visible(widget) != 0;
            return vgui_widget_get_enabled(widget) != 0;
        }

        float clamped_value(const value& data) const {
            return std::clamp(static_cast<float>(std::get<double>(data)), min, max);
        }

        void apply(const std::optional<value>& data) const {
            const auto& effective = data ? *data : fallback;
            if (property == "text") {
                if (!data && !text_key.empty()) vgui_widget_set_text_key(widget, text_key.c_str());
                else vgui_widget_set_text(widget, std::get<std::string>(effective).c_str());
            } else if (property == "value") {
                const float desired = clamped_value(effective);
                const float before = vgui_widget_get_value(widget);
                if (desired != before) {
                    vgui_widget_set_value(widget, desired); // Uses the native progress range and step.
                    if (vgui_widget_get_value(widget) != before) vgui_widget_mark_dirty(widget);
                }
            } else if (property == "visible") {
                const bool visible = std::get<bool>(effective);
                if (vgui_widget_get_visible(widget) != visible) {
                    vgui_widget_invalidate_recording(widget);
                    vgui_widget_set_visible(widget, visible);
                    vgui_widget_mark_dirty(widget);
                }
            } else if (vgui_widget_get_enabled(widget) != std::get<bool>(effective)) {
                vgui_widget_invalidate_recording(widget);
                vgui_widget_set_enabled(widget, std::get<bool>(effective));
            }
        }
    };
    struct data_field {
        value_type type;
        std::optional<value> live;
        std::vector<data_target> targets;
    };
    vgui_widget* root = nullptr;
    std::map<std::string, entry, std::less<>> entries;
    std::map<vgui_widget*, menu_actions> menus;
    std::map<vgui_widget*, combo_state> combos;
    std::map<std::string, data_field, std::less<>> fields;
    // Populated only after mount, when the field target vectors no longer grow.
    std::set<data_target*> active_data_transitions;
    std::set<vgui_texture*> collection_textures;
    std::vector<std::string> order;
    std::vector<diagnostic> diagnostics;
    std::vector<gradient_animation> gradient_animations;
    animation_span animation_timing;
    std::map<std::string, modal, std::less<>> modals;
    struct modal_request {
        const modal* target = nullptr;
        vgui_widget* opener = nullptr; // Absent for a direct open; in the pending queue, null means close.
    } pending_modal, active_modal;
    vgui_widget* start_focus = nullptr;
    vgui_widget* saved_focus = nullptr; // Owned by this tree while suspended.
    bool destroying = false;
    std::uint64_t revision = 0;
    float width = 0, height = 0;
    ~mounted_tree() {
        destroying = true;
        for (const auto& [button, combo] : combos) {
            if (!combo.menu) continue;
            if (vgui_menu_is_open(combo.menu)) vgui_menu_close(combo.menu);
            vgui_widget_destroy(combo.menu);
        }
        if (active_modal.target) {
            auto* ctx = vgui_widget_get_context(root);
            if (vgui_modal_panel(ctx) == active_modal.target->panel)
                vgui_modal_close(ctx, VGUI_MODAL_RESULT_CANCEL);
        }
        for (const auto& [id, modal] : modals)
            if (!vgui_widget_get_parent(modal.panel)) vgui_widget_destroy(modal.panel);
        if (root) vgui_widget_destroy(root);
        for (auto* texture : collection_textures) vgui_texture_release(texture);
    }
    static void event(vgui_widget*, const vgui_event* event, void* user) {
        const auto& e = *static_cast<entry*>(user);
        // Bound only to authored buttons. Core sends key events for native
        // button activation, but does not synthesize a click.
        const bool activate_key = event->type == VGUI_EVENT_KEY_DOWN && event->mods == VGUI_MOD_NONE &&
            (event->key == VGUI_KEY_ENTER || event->key == ' ');
        if (event->type != VGUI_EVENT_CLICK && !activate_key) return;
        if (!e.tree->pending_modal.target) {
            if (e.open_modal)
                e.tree->pending_modal = {e.open_modal, e.widget};
            else if (e.close_modal && e.tree->active_modal.target == e.modal_scope)
                e.tree->pending_modal = {e.modal_scope, nullptr};
        }
        if (e.handler) e.handler(e.id, e.action, e.user);
    }
    static void modal_closed(vgui_context* ctx, vgui_widget*, int, void* user) {
        auto& tree = *static_cast<mounted_tree*>(user);
        const auto closed = std::exchange(tree.active_modal, {});
        if (tree.pending_modal.target == closed.target) tree.pending_modal = {};
        if (!closed.target || tree.destroying || vgui_context_get_open_menu(ctx)) return;

        if (!vgui_navigation_restore_focus(ctx, closed.target->return_focus) &&
            !vgui_navigation_restore_focus(ctx, closed.opener))
            vgui_navigation_restore_focus(ctx, tree.start_focus);
    }
    bool show_modal(vgui_context* ctx, modal_request request) {
        auto* panel = request.target->panel;
        if (vgui_modal_active(ctx) || !vgui_widget_get_enabled(panel)) return false;

        vgui_modal_options options;
        vgui_modal_options_default(&options);
        options.on_close = modal_closed;
        options.user = this;
        // Let the authored priority order be the only focus restore, including
        // during teardown. Native show would otherwise save the current focus.
        auto* previous = vgui_get_focus(ctx);
        vgui_set_focus(ctx, nullptr);
        active_modal = request;
        if (vgui_modal_show(ctx, panel, &options)) return true;
        active_modal = {};
        vgui_navigation_restore_focus(ctx, previous);
        return false;
    }
    static void menu_event(vgui_widget*, vgui_item_id item, void* user) {
        const auto& menu = *static_cast<menu_actions*>(user);
        const auto action = menu.actions.find(item);
        if (action != menu.actions.end() && menu.owner->handler)
            menu.owner->handler(menu.owner->id, action->second, menu.owner->user);
    }
    static void row_button_event(vgui_widget* widget, vgui_item_id item, int button, void* user) {
        const auto& e = *static_cast<entry*>(user);
        const auto action = e.row_actions.find({item, button});
        if (action == e.row_actions.end() || !e.handler) return;
        // Native button hits bypass the enabled check used by row selection.
        const bool enabled = vgui_widget_get_kind(widget) == VGUI_TREE ?
            vgui_tree_get_item_enabled(widget, item) : vgui_list_get_item_enabled(widget, item);
        if (enabled) e.handler(e.id, action->second, e.user);
    }
};

runtime::runtime(vgui_context* ctx) : ctx_(ctx) {}
runtime::~runtime() { unmount(); }

void runtime::unmount() {
    vgui_context_remove_key_handler(ctx_, std::exchange(back_handler_, 0));
    back_pending_ = false;
    tree_.reset();
    history_.clear();
    view_.reset();
}

std::size_t runtime::page_depth() const { return history_.size() + (tree_ ? 1 : 0); }

bool runtime::has_overlay() const {
    return vgui_modal_active(ctx_) || vgui_popup_active(ctx_) || vgui_context_get_open_menu(ctx_);
}

void runtime::clear_page_input() {
    // A detached page is still alive. Drop pointer targets/hover and the old
    // keyboard focus before detaching so they cannot receive further input.
    if (vgui_context_has_pointer_capture(ctx_)) vgui_input_cancel(ctx_);
    else vgui_input_clear(ctx_);
    vgui_set_focus(ctx_, nullptr);
    tree_->pending_modal = {};
    back_pending_ = false;
}

bool runtime::mount(const document& doc, std::uint64_t revision, const runtime_bindings& bindings, diagnostic* error) {
    auto next = build_tree(doc, revision, bindings, error);
    if (!next) return false;
    unmount();
    tree_ = std::move(next);
    vgui_widget_attach(vgui_root(ctx_), tree_->root);
    return true;
}

bool runtime::push_page(const document& doc, std::uint64_t revision, const runtime_bindings& bindings, diagnostic* error) {
    const char* blocked = !view_ ? "lay out the initial page before pushing a page" :
        page_depth() >= 16 ? "page history limit reached" : has_overlay() ? "close the active overlay before switching pages" : nullptr;
    if (blocked) {
        if (error) *error = {"", blocked};
        return false;
    }
    auto next = build_tree(doc, revision, bindings, error);
    if (!next) return false;

    auto* focus = vgui_get_focus(ctx_);
    for (auto* w = focus; w; w = vgui_widget_get_parent(w)) {
        if (w != tree_->root) continue;
        tree_->saved_focus = focus;
        break;
    }
    clear_page_input();
    vgui_widget_remove(tree_->root);
    history_.push_back(std::move(tree_));
    tree_ = std::move(next);
    vgui_widget_attach(vgui_root(ctx_), tree_->root);
    restore_page_layout();
    focus_default();
    if (!back_handler_) back_handler_ = vgui_context_add_key_handler(ctx_, back_key, this);
    return true;
}

bool runtime::pop_page() {
    if (history_.empty() || has_overlay()) return false;
    clear_page_input();
    tree_ = std::move(history_.back());
    history_.pop_back();
    if (history_.empty()) vgui_context_remove_key_handler(ctx_, std::exchange(back_handler_, 0));
    vgui_widget_attach(vgui_root(ctx_), tree_->root);
    restore_page_layout();
    if (!vgui_navigation_restore_focus(ctx_, std::exchange(tree_->saved_focus, nullptr))) focus_default();
    return true;
}

int runtime::back_key(vgui_context* ctx, int key, int down, int mods, void* user) {
    auto& rt = *static_cast<runtime*>(user);
    // The core calls context handlers only after native widgets/overlays have
    // had first refusal. SDL's B button feeds this same Escape-down path.
    if (!down || key != VGUI_KEY_ESCAPE || mods != VGUI_MOD_NONE || rt.has_overlay() ||
        vgui_context_has_pointer_capture(ctx)) return 0;
    if (!rt.tree_->pending_modal.target) rt.back_pending_ = true;
    return 1;
}

void runtime::service_navigation() {
    if (std::exchange(back_pending_, false) && pop_page()) return;
    service_modals();
}

vgui_widget* runtime::widget(std::string_view id) const {
    if (!tree_) return nullptr;
    auto it = tree_->entries.find(id);
    return it == tree_->entries.end() ? nullptr : it->second.widget;
}
std::span<const diagnostic> runtime::diagnostics() const {
    return tree_ ? std::span<const diagnostic>(tree_->diagnostics) : std::span<const diagnostic>();
}

bool runtime::has_modals() const { return tree_ && !tree_->modals.empty(); }

bool runtime::open_modal(std::string_view panel_id) {
    if (!tree_ || !view_ || has_overlay() || tree_->pending_modal.target || back_pending_ ||
        vgui_context_has_pointer_capture(ctx_)) return false;
    const auto found = tree_->modals.find(panel_id);
    // Design mounts keep these panels attached; only Run detaches them.
    if (found == tree_->modals.end() || vgui_widget_get_parent(found->second.panel)) return false;
    return tree_->show_modal(ctx_, {&found->second, nullptr});
}

void runtime::service_modals() {
    if (!tree_) return;
    const auto request = std::exchange(tree_->pending_modal, {});
    if (!request.target) return;
    auto* panel = request.target->panel;
    if (!request.opener) {
        if (vgui_modal_panel(ctx_) == panel) vgui_modal_close(ctx_, VGUI_MODAL_RESULT_CONFIRM);
        return;
    }
    tree_->show_modal(ctx_, request);
}

bool runtime::set_data(std::string_view field, std::optional<value> data, data_update update) {
    if (!tree_) return false;
    const auto it = tree_->fields.find(field);
    if (it == tree_->fields.end() || (data && !valid_data_value(it->second.type, *data))) return false;
    auto& slot = it->second;
    const bool changed = slot.live != data;
    if (!changed && update != data_update::immediate) return true;
    if (changed) slot.live = std::move(data);
    auto& active = tree_->active_data_transitions;
    for (auto& target : slot.targets) {
        if (target.transition_seconds > 0) {
            if (slot.live && update == data_update::transition) {
                const float to = target.clamped_value(*slot.live);
                if (active.contains(&target) && target.tween.to == to) continue;
                const float from = vgui_widget_get_value(target.widget);
                if (from != to) {
                    active.insert(&target);
                    target.tween = {from, to, 0};
                } else {
                    active.erase(&target);
                }
                continue;
            }
            const bool was_active = active.erase(&target) != 0;
            if (was_active || changed) target.apply(slot.live);
        } else if (changed) {
            target.apply(slot.live);
        }
    }
    return true;
}

bool runtime::advance_data_transitions(double delta_seconds) {
    if (!tree_ || !std::isfinite(delta_seconds) || delta_seconds <= 0) return false;
    bool changed = false;
    auto& active = tree_->active_data_transitions;
    for (auto it = active.begin(); it != active.end();) {
        auto& target = **it;
        auto& tween = target.tween;
        tween.elapsed = std::min(tween.elapsed + delta_seconds, target.transition_seconds);
        // Ease out so streams that retarget every frame still move promptly.
        const double remaining = 1.0 - tween.elapsed / target.transition_seconds;
        const auto desired = static_cast<float>(std::lerp(double(tween.from), double(tween.to),
            1.0 - remaining * remaining * remaining));
        if (vgui_widget_set_progress_value_if_changed(target.widget, desired)) changed = true;
        if (tween.elapsed == target.transition_seconds) it = active.erase(it);
        else ++it;
    }
    return changed;
}

std::optional<data_field_snapshot> runtime::inspect_data(std::string_view field) const {
    if (!tree_) return std::nullopt;
    const auto it = tree_->fields.find(field);
    if (it == tree_->fields.end()) return std::nullopt;
    const auto& slot = it->second;
    data_field_snapshot result{slot.type, slot.live, {}};
    result.targets.reserve(slot.targets.size());
    for (const auto& target : slot.targets)
        result.targets.push_back({std::string(target.node), target.property, target.fallback,
            target.current_value(), target.text_key});
    return result;
}

namespace {
bool animation_visible(vgui_widget* widget, vgui_widget* root, vgui_widget* modal, int width, int height) {
    bool attached = false;
    for (auto* w = widget; w; w = vgui_widget_get_parent(w)) {
        if (!vgui_widget_get_visible(w)) return false;
        attached |= w == root || w == modal;
    }
    if (!attached) return false;
    pixel_rect rect;
    vgui_widget_get_rect(widget, &rect.x, &rect.y, &rect.width, &rect.height);
    const auto clipped = intersect(rect, {0, 0, float(width), float(height)});
    return clipped.width > 0 && clipped.height > 0;
}
} // namespace

void runtime::advance_animations(double delta_seconds) {
    advance_data_transitions(delta_seconds);
    if (!tree_ || tree_->gradient_animations.empty() || !std::isfinite(delta_seconds) || delta_seconds < 0) return;
    int width = 0, height = 0;
    vgui_context_get_size(ctx_, &width, &height);
    if (width <= 0 || height <= 0) return;
    auto* modal = vgui_modal_panel(ctx_);
    for (auto& animation : tree_->gradient_animations) {
        if (!animation.loop && animation.sampled && !animation.draft && animation.elapsed >= animation.duration) continue;
        if (animation_visible(animation.widget, tree_->root, modal, width, height)) animation.advance(delta_seconds);
    }
}

animation_span runtime::animation_timing() const {
    return tree_ ? tree_->animation_timing : animation_span{};
}

void runtime::seek_animations(double seconds, bool inspect_loop_end, const gradient_shape_preview* preview) {
    if (!tree_ || tree_->gradient_animations.empty() || !std::isfinite(seconds) || seconds < 0) return;
    int width = 0, height = 0;
    vgui_context_get_size(ctx_, &width, &height);
    if (width <= 0 || height <= 0) return;
    auto* target = preview ? widget(preview->node) : nullptr;
    auto* modal = vgui_modal_panel(ctx_);
    for (auto& animation : tree_->gradient_animations) {
        if (animation_visible(animation.widget, tree_->root, modal, width, height))
            animation.seek(seconds, inspect_loop_end,
                preview && animation.widget == target ? std::optional(preview->draft) : std::nullopt);
    }
}

std::unique_ptr<runtime::mounted_tree> runtime::build_tree(const document& doc, std::uint64_t revision,
    const runtime_bindings& bindings, diagnostic* error) {
    if (!validate(doc, error)) return nullptr;
    if (!ctx_ || !vgui_root(ctx_)) {
        if (error) *error = {"", "missing VGUI context or root"};
        return nullptr;
    }
    auto next = std::make_unique<mounted_tree>();
    next->revision = revision;
    const auto& root_node = doc.nodes.at(doc.root);
    next->width = number(root_node, "width"); next->height = number(root_node, "height");
    std::map<std::string, vgui_texture*, std::less<>> images;
    const auto load_image = [&](const std::string& key) -> vgui_texture* {
        auto [it, inserted] = images.emplace(key, nullptr);
        if (!inserted) return it->second;
        if (bindings.load_embedded_image) {
            it->second = bindings.load_embedded_image(ctx_, key, bindings.user);
        } else if (bindings.load_image) {
            const auto file = resolve_project_resource(bindings.project_root, doc.resources.at(key));
            if (!file.empty()) it->second = bindings.load_image(ctx_, key, file, bindings.user);
        }
        return it->second;
    };
    const auto image_unavailable = [&](std::string_view what, const std::string& key) {
        return std::string(what) + (bindings.load_embedded_image
            ? " unavailable: " : " unavailable or outside project root: ") + key;
    };
    const auto load_collection_icon = [&](const std::string& key, std::string path) -> vgui_texture* {
        auto* texture = load_image(key);
        if (!texture) next->diagnostics.push_back({std::move(path), image_unavailable("image resource", key)});
        // Native list/tree/menu item icon setters borrow the raw texture.
        else if (next->collection_textures.insert(texture).second) vgui_texture_retain(texture);
        return texture;
    };
    std::map<std::string, font_familys_t*, std::less<>> fonts;
    const auto load_font = [&](const std::string& key) -> font_familys_t* {
        auto [it, inserted] = fonts.emplace(key, nullptr);
        if (inserted && bindings.load_font) {
            if (is_builtin_font(key)) it->second = bindings.load_font(key, {}, bindings.user);
            else {
                const auto file = resolve_project_resource(bindings.project_root, doc.resources.at(key));
                if (!file.empty()) it->second = bindings.load_font(key, file, bindings.user);
            }
        }
        return it->second;
    };
    std::function<bool(const std::string&, vgui_widget*, const node*, const mounted_tree::modal*)> build =
        [&](const std::string& id, vgui_widget* parent, const node* parent_node, const mounted_tree::modal* scope) {
        const auto& n = doc.nodes.at(id);
        const auto kind = [&]() -> std::optional<vgui_widget_kind> {
            if (n.type == "panel") return VGUI_PANEL;
            if (n.type == "label") return VGUI_LABEL;
            if (n.type == "button" || n.type == "combo") return VGUI_BUTTON;
            if (n.type == "edit") return VGUI_EDIT;
            if (n.type == "image") return VGUI_IMAGE;
            if (n.type == "gradient") return VGUI_GRADIENT;
            if (const auto result = detail::primitive_kind(n.type)) return result;
            if (const auto result = detail::collection_mount_kind(n.type)) return result;
            return detail::container_kind(n.type);
        }();
        if (!kind) return false;
        auto* w = parent ? vgui_widget_add(parent, *kind, "") : vgui_widget_create(ctx_, *kind, "");
        if (!w) return false;
        if (!next->root) next->root = w;
        auto& e = next->entries[id]; e.id = id; e.widget = w;
        if (is_modal_panel(n)) scope = &next->modals.emplace(id, mounted_tree::modal{w}).first->second;
        e.modal_scope = scope;
        next->order.push_back(id);
        vgui_widget_set_id(w, id.c_str());
        const widget_properties p{n};
        apply_widget_properties(w, p, !parent_node);
        if (parent_node && parent_node->type == "panel") {
            const auto x = anchor_mode(p.text("anchor_x"));
            const auto y = anchor_mode(p.text("anchor_y"));
            const bool safe = p.boolean("anchor_safe_area");
            if (x != VGUI_ANCHOR_START || y != VGUI_ANCHOR_START || safe)
                vgui_widget_set_anchor(w, x, y, p.number("anchor_right"), p.number("anchor_bottom"), safe);
        }
        if (*kind == VGUI_GRADIENT) {
            gradient_paint paint;
            if (!read_gradient(paint, p) || !vgui_gradient_set(w, &paint.desc, paint.stops.data(), paint.stops.size())) return false;
            const auto& mode = p.text("gradient_animation");
            if (mode != "none") {
                using effect = gradient_animation::effect;
                auto& animation = next->gradient_animations.emplace_back(w, std::move(paint),
                    std::get<double>(property(n, "gradient_animation_duration")), p.boolean("gradient_animation_loop"),
                    mode == "shine" ? effect::shine : mode == "color" ? effect::color : effect::keyframes);
                auto& timing = next->animation_timing;
                timing.duration = std::max(timing.duration, animation.duration);
                timing.loops |= animation.loop;
                if (animation.mode == effect::shine) {
                    animation.dx = p.number("gradient_animation_dx");
                    animation.dy = p.number("gradient_animation_dy");
                } else if (animation.mode == effect::color) {
                    const auto& fallback = std::get<std::string>(find_property(n.type, "gradient_animation_color")->default_value);
                    animation.target = linear_rgba(p.color("gradient_animation_color").value_or(*parse_text_color(fallback)));
                    for (const auto& stop : animation.source.stops) animation.base_colors.push_back(linear_rgba(stop.color));
                } else {
                    std::vector<gradient_keyframe> keys;
                    std::string reason;
                    if (!decode_gradient_keyframes(p.text("gradient_animation_keyframes"), keys, reason)) return false;
                    animation.tx = std::get<double>(property(n, "gradient_affine_tx"));
                    animation.ty = std::get<double>(property(n, "gradient_affine_ty"));
                    const auto& gradient_kind = p.text("gradient_kind");
                    gradient_geometry_values authored{};
                    for (std::size_t i = 0; i < gradient_geometry_channels.size(); ++i) {
                        const auto& channel = gradient_geometry_channels[i];
                        if (!channel.applies_to(gradient_kind)) continue;
                        animation.active_geometry[i] = true;
                        authored[i] = std::get<double>(property(n, channel.property));
                    }
                    animation.resolve_keys(keys, authored);
                }
            }
        }
        detail::apply_container(w, n, p);
        if (n.type == "panel") {
            const auto& l = text(n,"layout");
            vgui_widget_set_layout(w, l == "row" ? VGUI_LAYOUT_ROW : l == "column" ? VGUI_LAYOUT_COLUMN :
                l == "wrap" ? VGUI_LAYOUT_WRAP : VGUI_LAYOUT_ABSOLUTE);
            vgui_widget_set_align_items(w, alignment(text(n,"align_items")));
            const auto& j = text(n,"justify");
            vgui_widget_set_justify(w, j == "center" ? VGUI_JUSTIFY_CENTER : j == "end" ? VGUI_JUSTIFY_END : j == "space-between" ? VGUI_JUSTIFY_SPACE_BETWEEN : j == "space-around" ? VGUI_JUSTIFY_SPACE_AROUND : VGUI_JUSTIFY_START);
            vgui_widget_set_gap(w, number(n,"gap"));
            vgui_widget_set_padding(w, number(n,"pad_left"),number(n,"pad_top"),number(n,"pad_right"),number(n,"pad_bottom"));
        } else if (n.type == "image") {
            const auto& key = text(n,"resource");
            if (!key.empty()) {
                if (auto* texture = load_image(key)) vgui_image_set_texture(w, texture);
                else {
                    e.placeholder = true;
                    vgui_widget_set_background(w, 0xFFFF00FF);
                    next->diagnostics.push_back({"/nodes/" + id + "/props/resource", image_unavailable("image resource", key)});
                }
            }
        } else if (find_property(n.type, "font_family")) {
            const auto& family = text(n, "font_family");
            if (!family.empty()) {
                if (auto* font = load_font(family)) vgui_widget_set_font_family(w, font);
                else next->diagnostics.push_back({"/nodes/" + id + "/props/font_family",
                    "font unavailable; using the context family: " + family});
            }
            apply_font(w, n);
            if (n.type == "edit") {
                vgui_edit_set_text(w, text(n,"text").c_str());
                vgui_edit_set_placeholder(w, text(n,"placeholder").c_str());
            } else if (find_property(n.type, "text")) vgui_widget_set_text(w, text(n,"text").c_str());
            if (find_property(n.type, "text_key") && !text(n,"text_key").empty())
                vgui_widget_set_text_key(w, text(n,"text_key").c_str());
            if (n.type == "button") {
                const auto& key = text(n,"atlas");
                if (!key.empty()) {
                    auto* atlas = load_image(key);
                    if (!atlas || !vgui_button_set_atlas(w, atlas)) {
                        e.placeholder = true;
                        next->diagnostics.push_back({"/nodes/" + id + "/props/atlas", !atlas ?
                            image_unavailable("button atlas", key) :
                            "button atlas requires an even-sized 2x2 image: " + key});
                    }
                }
                const auto& icon = text(n, "icon");
                if (!icon.empty()) {
                    if (auto* texture = load_image(icon)) detail::apply_button_icon(w, p, texture);
                    else next->diagnostics.push_back({"/nodes/" + id + "/props/icon",
                        image_unavailable("button icon", icon)});
                }
                if (!text(n,"action").empty()) {
                    e.action = text(n,"action"); e.handler = bindings.on_action; e.user = bindings.user;
                }
            }
        }
        if (*kind == VGUI_CHECKBOX || *kind == VGUI_RADIO) {
            const auto& key = p.text("indicator_atlas");
            if (!key.empty()) {
                const auto source = [&](std::string_view field) { return std::get<double>(property(n, field)); };
                const double x = source("indicator_source_x"), y = source("indicator_source_y");
                const double width = source("indicator_source_width"), height = source("indicator_source_height");
                // An authored subpixel value is still a region request, even if it rounds to zero.
                const bool has_region = x != 0 || y != 0 || width != 0 || height != 0;
                const auto diagnose = [&](std::string_view field, std::string message) {
                    next->diagnostics.push_back({"/nodes/" + id + "/props/" + std::string(field), std::move(message)});
                };
                auto* atlas = load_image(key);
                if (!atlas) diagnose("indicator_atlas", image_unavailable("indicator atlas", key));
                else if (!has_region) {
                    if (!vgui_choice_set_indicator_atlas(w, atlas))
                        diagnose("indicator_atlas", "indicator atlas requires an even-sized 2x2 image from this context: " + key);
                } else if (atlas->ctx != ctx_) {
                    diagnose("indicator_atlas", "indicator atlas must be from this context: " + key);
                } else {
                    const auto pixel = [](double value) { return static_cast<int>(std::lround(value)); };
                    if (!vgui_choice_set_indicator_atlas_region(w, atlas, pixel(x), pixel(y), pixel(width), pixel(height)))
                        diagnose("indicator_source_width",
                            "indicator source region requires positive even width and height within the image: " + key);
                }
            }
        }
        detail::apply_primitive(w, n, p);
        if (n.type == "combo") {
            vgui_widget_set_a11y_role(w, VGUI_A11Y_ROLE_COMBOBOX);
            auto& combo = next->combos[w];
            combo.button = w;
            combo.node_id = id;
            combo.placeholder = text(n, "placeholder");
            combo.action = text(n, "action");
            if (!combo.action.empty()) {
                combo.handler = bindings.on_action;
                combo.user = bindings.user;
            }
            combo.menu = vgui_widget_create(ctx_, VGUI_MENU, nullptr);
            if (!combo.menu) return false;
            vgui_widget_set_id(combo.menu, (id + "_menu").c_str());
            const auto options = nlohmann::json::parse(p.text("items"), nullptr, false);
            if (options.is_array()) {
                for (const auto& option : options) {
                    const std::string label = option.is_string() ? option.get<std::string>() :
                        option.value("text", std::string{});
                    const std::string value = option.is_string() ? label : option.value("value", label);
                    const bool enabled = !option.is_object() || !option.contains("enabled") ||
                        option.at("enabled").get<bool>();
                    const vgui_item_id item = vgui_menu_add_item(combo.menu, label.c_str());
                    if (!item) continue;
                    if (!enabled) vgui_menu_set_item_enabled(combo.menu, item, 0);
                    combo.options.emplace_back(item, value);
                }
            }
            if (p.has("menu_width")) vgui_menu_set_width(combo.menu, p.number("menu_width"));
            if (p.has("menu_max_height")) vgui_menu_set_max_height(combo.menu, p.number("menu_max_height"));
            vgui_menu_set_close_on_activate(combo.menu, 1);
            vgui_menu_on_activate(combo.menu, &mounted_tree::combo_state::menu_event, &combo);
            vgui_widget_on_event(w, &mounted_tree::combo_state::button_event, &combo);
            combo.selected = combo.index_of(text(n, "value"));
            combo.sync_button();
            combo.sync_checks();
        }
        for (const auto& binding : data_bindings()) {
            const auto it = n.props.find(binding.key);
            if (it == n.props.end()) continue;
            const auto& field = std::get<std::string>(it->second);
            if (field.empty() || !data_binding_applies(binding, n, parent_node)) continue;
            auto& slot = next->fields.try_emplace(field, mounted_tree::data_field{binding.type, {}, {}}).first->second;
            mounted_tree::data_target target{w, e.id, binding.target, property(n, binding.target), {}};
            if (binding.target == "text") target.text_key = p.text("text_key");
            else if (binding.target == "value") {
                target.min = p.number("min_value");
                target.max = p.number("max_value");
                target.transition_seconds = std::get<double>(property(n, "bind_value_transition_ms")) / 1000.;
            }
            slot.targets.push_back(std::move(target));
        }
        if (detail::collection_kind(n.type)) {
            e.handler = bindings.on_action;
            e.user = bindings.user;
            const auto bind_menu_action = [&](vgui_widget* owner, vgui_item_id item, const std::string& action) {
                if (!e.handler || action.empty()) return;
                auto& menu = next->menus[owner];
                menu.owner = &e;
                menu.actions.emplace(item, action);
                vgui_menu_on_activate(owner, mounted_tree::menu_event, &menu);
            };
            const auto bind_row_action = [&](vgui_item_id item, int button, const std::string& action) {
                if (e.handler && !action.empty()) e.row_actions.emplace(std::pair{item, button}, action);
            };
            if (!detail::apply_collection(w, n, p, "/nodes/" + id + "/props/items", load_collection_icon,
                bind_menu_action, bind_row_action)) return false;
            if (!e.row_actions.empty()) {
                if (*kind == VGUI_TREE) vgui_tree_on_item_button(w, mounted_tree::row_button_event, &e);
                else vgui_list_on_item_button(w, mounted_tree::row_button_event, &e);
            }
        }
        if (parent_node && !detail::insert_content(parent, *parent_node, w, n, p)) return false;
        for (const auto& child : n.children) if (!build(child, w, &n, scope)) return false;
        detail::finish_container(w, n, p);
        return true;
    };
    if (!build(doc.root, nullptr, nullptr, nullptr)) {
        if (error) *error = {"", "failed to create VGUI widget"};
        return nullptr;
    }

    const auto target_widget = [&](const node& source, std::string_view key) -> vgui_widget* {
        const auto prop = source.props.find(key);
        if (prop == source.props.end()) return nullptr;
        const auto& id = std::get<std::string>(prop->second);
        return id.empty() ? nullptr : next->entries.at(id).widget;
    };
    next->start_focus = target_widget(root_node, "nav_start");
    if (next->start_focus) vgui_navigation_set_start(next->root, next->start_focus);
    constexpr std::pair<std::string_view, vgui_nav_direction> directions[] = {
        {"nav_up", VGUI_NAV_UP}, {"nav_down", VGUI_NAV_DOWN},
        {"nav_left", VGUI_NAV_LEFT}, {"nav_right", VGUI_NAV_RIGHT}
    };
    for (const auto& [id, source] : doc.nodes) {
        auto& e = next->entries.at(id);
        auto* owner = e.modal_scope ? e.modal_scope->panel : next->root;
        for (const auto& [key, direction] : directions)
            if (auto* target = target_widget(source, key))
                vgui_navigation_set_direction(owner, e.widget, direction, target);
        if (source.type == "button") {
            if (!bindings.show_modal_design) {
                const auto& open = text(source, "open_modal");
                if (!open.empty()) e.open_modal = &next->modals.at(open);
                e.close_modal = boolean(source, "close_modal");
            }
            if (e.handler || e.open_modal || e.close_modal) {
                e.tree = next.get();
                vgui_widget_on_event(e.widget, mounted_tree::event, &e);
            }
        }
    }
    for (auto& [id, modal] : next->modals) {
        const auto& source = doc.nodes.at(id);
        modal.return_focus = target_widget(source, "modal_return_focus");
        if (!bindings.show_modal_design) {
            if (auto* start = target_widget(source, "modal_start_focus"))
                vgui_navigation_set_start(modal.panel, start);
            vgui_widget_remove(modal.panel);
            // Run visibility is controlled by attachment to the native modal
            // stage, independently of the authored Design visibility.
            vgui_widget_set_visible(modal.panel, 1);
        }
    }
    return next;
}

void runtime::apply_layout(viewport view, int width, int height) {
    vgui_context_set_ui_scale(ctx_, view.scale);
    vgui_context_set_size(ctx_, width, height);
    vgui_widget_set_size(tree_->root, tree_->width == 0 ? float(view.width) : tree_->width, tree_->height == 0 ? float(view.height) : tree_->height);
    vgui_layout(ctx_);
    view_ = view;
}

void runtime::restore_page_layout() {
    const auto view = *view_;
    apply_layout(view, static_cast<int>(std::lround(double(view.width)*view.scale)),
        static_cast<int>(std::lround(double(view.height)*view.scale)));
}

std::optional<layout_snapshot> runtime::layout(viewport view) {
    if (!tree_ || view.width <= 0 || view.height <= 0 || !std::isfinite(view.scale) || view.scale < .25f || view.scale > 4.f ||
        double(view.width)*view.scale > std::numeric_limits<int>::max() || double(view.height)*view.scale > std::numeric_limits<int>::max()) return std::nullopt;
    int width = static_cast<int>(std::lround(double(view.width)*view.scale));
    int height = static_cast<int>(std::lround(double(view.height)*view.scale));
    if (width <= 0 || height <= 0) return std::nullopt;
    apply_layout(view, width, height);
    layout_snapshot result; result.revision = tree_->revision; result.serial = ++serial_; result.view = view; result.pixel_width = width; result.pixel_height = height;
    struct state { pixel_rect clip; bool visible, enabled; };
    std::map<vgui_widget*, state> states;
    for (const auto& id : tree_->order) {
        const auto& e = tree_->entries.at(id);
        state parent{{0,0,float(width),float(height)},true,true};
        auto* parent_widget = vgui_widget_get_parent(e.widget);
        auto p = states.find(parent_widget); if (p != states.end()) parent = p->second;
        node_layout item; item.id = id; item.image_placeholder = e.placeholder;
        const bool detached = e.modal_scope && !vgui_widget_get_parent(e.modal_scope->panel);
        if (!detached) {
            vgui_widget_get_rect(e.widget, &item.rect_px.x, &item.rect_px.y, &item.rect_px.width, &item.rect_px.height);
            item.visible_px = intersect(parent.clip, item.rect_px);
        }
        item.visible = parent.visible && vgui_widget_get_visible(e.widget) && item.visible_px.width > 0 && item.visible_px.height > 0;
        item.enabled = parent.enabled && vgui_widget_get_enabled(e.widget);
        states.emplace(e.widget, state{item.visible_px, item.visible, item.enabled});
        result.nodes.push_back(std::move(item));
    }
    return result;
}

bool runtime::focus_default() {
    return tree_ && view_ && vgui_navigation_focus_start(ctx_, tree_->root);
}

std::filesystem::path resolve_project_resource(const std::filesystem::path& project_root, const std::string& relative) {
    if (project_root.empty()) return {};
    std::error_code ec;
    const auto root = std::filesystem::canonical(project_root, ec);
    if (ec || !std::filesystem::is_directory(root, ec)) return {};
    auto file = std::filesystem::canonical(root / std::filesystem::u8path(relative), ec);
    if (ec || !std::filesystem::is_regular_file(file, ec)) return {};
    // Compare components, not string prefixes. Canonicalization follows symlinks.
    auto f = file.begin();
    for (const auto& part : root) {
        if (f == file.end() || *f != part) return {};
        ++f;
    }
    return f != file.end() ? file : std::filesystem::path{};
}
} // namespace vgui::ui_design
