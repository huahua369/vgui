#include <vgui/editor/table_view.h>

#include <vgui/editor/curve_editor.h>
#include <vgui/editor/drag_bridge.h>
#include <vgui/editor/gradient_editor.h>
#include <vgui/editor/spinbox.h>
#include "ui_scale.h"
#include <vgui/editor/vector_editor.h>

#include "tools/tools.hpp"
#include "view_clip.h"

#include <algorithm>
#include <unordered_set>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <utility>

#include <nlohmann/json.hpp>

namespace vgui_editor_kit {

	namespace {
		constexpr float kBorderInset = 1.0f;
		constexpr float kHeaderHeight = 26.0f;
		constexpr float kCellPaddingX = 7.0f;
		constexpr float kResizeGrab = 4.0f;
		constexpr float kScrollbarThickness = 10.0f;
		constexpr float kScrollbarMinThumb = 24.0f;
		constexpr float kScrollbarInset = 2.0f;
		constexpr std::size_t kNoRow = (std::size_t)-1;

		uint32_t to_ovg(vgui_color color)
		{
			return (color & 0xFF00FF00u) |
				((color & 0x000000FFu) << 16) |
				((color >> 16) & 0x000000FFu);
		}

		vgui_color with_alpha(vgui_color color, uint32_t alpha)
		{
			return (color & 0x00FFFFFFu) | ((alpha & 0xFFu) << 24);
		}

		std::string lower_copy(std::string text)
		{
			for (char& c : text)
				c = (char)std::tolower((unsigned char)c);
			return text;
		}

		std::string trim_copy(const std::string& text)
		{
			std::size_t begin = 0;
			while (begin < text.size() &&
				std::isspace((unsigned char)text[begin]))
				++begin;
			std::size_t end = text.size();
			while (end > begin &&
				std::isspace((unsigned char)text[end - 1]))
				--end;
			return text.substr(begin, end - begin);
		}

		bool parse_double_text(const std::string& text, double& out)
		{
			const std::string trimmed = trim_copy(text);
			if (trimmed.empty())
				return false;
			char* end = nullptr;
			const double value = std::strtod(trimmed.c_str(), &end);
			if (end == trimmed.c_str() || *end != '\0' || !std::isfinite(value))
				return false;
			out = value;
			return true;
		}

		bool parse_bool_text(const std::string& text, bool& out)
		{
			const std::string lowered = lower_copy(trim_copy(text));
			if (lowered == "true" || lowered == "1" || lowered == "yes" ||
				lowered == "on")
			{
				out = true;
				return true;
			}
			if (lowered == "false" || lowered == "0" || lowered == "no" ||
				lowered == "off")
			{
				out = false;
				return true;
			}
			return false;
		}

		int hex_digit(char c)
		{
			if (c >= '0' && c <= '9')
				return c - '0';
			if (c >= 'a' && c <= 'f')
				return c - 'a' + 10;
			if (c >= 'A' && c <= 'F')
				return c - 'A' + 10;
			return -1;
		}

		bool parse_hex_color(const std::string& text, vgui_color& out)
		{
			std::string value = trim_copy(text);
			if (value.size() > 2 && value[0] == '0' &&
				(value[1] == 'x' || value[1] == 'X'))
				value.erase(0, 2);
			if (!value.empty() && value[0] == '#')
				value.erase(0, 1);
			if (value.size() == 3 || value.size() == 4)
			{
				std::string expanded;
				expanded.reserve(value.size() * 2);
				for (char c : value)
				{
					expanded.push_back(c);
					expanded.push_back(c);
				}
				value = std::move(expanded);
			}
			if (value.size() != 6 && value.size() != 8)
				return false;
			uint32_t color = 0;
			for (char c : value)
			{
				const int digit = hex_digit(c);
				if (digit < 0)
					return false;
				color = (color << 4) | (uint32_t)digit;
			}
			if (value.size() == 6)
				color |= 0xFF000000u;
			out = color;
			return true;
		}

		int property_dimension(property_type type)
		{
			switch (type)
			{
			case property_type::vector2: return 2;
			case property_type::vector3: return 3;
			case property_type::vector4: return 4;
			default: return 0;
			}
		}

		/* Shorten `text` with a trailing ellipsis so it fits `max_width`,
		 * measured with the same font/metric the text is drawn with.  Truncate
		 * on UTF-8 code-point boundaries so multibyte labels are never split
		 * in the middle of a character. */
		std::string elide_text_to_width(vgui_widget* widget,
			const std::string& text, float max_width)
		{
			if (text.empty() || max_width <= 0.0f)
				return std::string();
			if (vgui_widget_measure_text(widget, text.c_str()) <= max_width)
				return text;

			static const char* kEllipsis = "\xE2\x80\xA6"; /* U+2026 */
			const float ellipsis_w = vgui_widget_measure_text(widget, kEllipsis);
			if (ellipsis_w >= max_width)
				return kEllipsis;

			const float budget = max_width - ellipsis_w;
			std::string out;
			float used = 0.0f;
			for (std::size_t i = 0; i < text.size();)
			{
				const unsigned char lead = static_cast<unsigned char>(text[i]);
				std::size_t clen = 1;
				if (lead >= 0xF0) clen = 4;
				else if (lead >= 0xE0) clen = 3;
				else if (lead >= 0xC0) clen = 2;
				if (i + clen > text.size()) clen = 1;
				const std::string one = text.substr(i, clen);
				const float w = vgui_widget_measure_text(widget, one.c_str());
				if (used + w > budget)
					break;
				used += w;
				out += one;
				i += clen;
			}
			out += kEllipsis;
			return out;
		}

		void draw_cell_text(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
			const std::string& text, float x, float y, float width,
			float height, vgui_color color, table_alignment alignment,
			bool elide = false, int font_weight = 0, int font_slant = 0,
			float font_size = 0.0f, bool underline = false)
		{
			if (text.empty() || width <= 0.0f || height <= 0.0f)
				return;
			const float align = alignment == table_alignment::center ? 0.5f
				: alignment == table_alignment::right ? 1.0f : 0.0f;
			const float padding = kCellPaddingX * ui_scale_of(widget);
			const float avail = std::max(1.0f, width - padding * 2.0f);
			const bool styled = font_weight != 0 || font_slant != 0 || font_size > 0.0f;
			auto draw_line = [&](const std::string& shown, float line_y,
				float line_height) {
				if (shown.empty() || line_height <= 0.0f)
					return;
				if (styled)
					vgui_custom_draw_text_styled(widget, cb, vg, shown.c_str(),
						x + padding, line_y, avail, line_height, color, align,
						0.5f, font_size, font_weight, font_slant);
				else
					vgui_custom_draw_text(widget, cb, vg, shown.c_str(),
						x + padding, line_y, avail, line_height, color, align,
						0.5f);
				if (underline)
				{
					// 下划线按实测文本宽度估算（字号与控件字体不一致时近似）。
					float text_w = vgui_widget_measure_text(widget, shown.c_str());
					if (font_size > 0.0f)
					{
						const float widget_size = static_cast<float>(vgui_widget_get_font_size(widget));
						if (widget_size > 0.0f)
							text_w *= font_size / widget_size;
					}
					text_w = std::min(text_w, avail);
					const float left = x + padding + (avail - text_w) * align;
					const float uy = line_y + line_height - 4.0f * ui_scale_of(widget);
					ovg_tools::line(cb, vg, left, uy, left + text_w, uy,
						to_ovg(color), std::max(1.0f, ui_scale_of(widget)),
						VG_LINE_CAP_BUTT);
				}
			};
			if (text.find('\n') != std::string::npos)
			{
				/* 多行单元格：行高足够时逐行显示（每行按字体行高成带自上而下
				 * 排布）；放不下的行数只画可容纳部分，并在首个不可见行前
				 * 用换行标记提示仍有后续内容（与 Excel 未启用换行一致，
				 * 完整内容始终在编辑器/公式栏可见）。 */
				std::vector<std::string> lines;
				std::size_t begin = 0;
				for (;;)
				{
					const std::size_t at = text.find('\n', begin);
					std::string line = text.substr(begin,
						at == std::string::npos ? std::string::npos : at - begin);
					if (!line.empty() && line.back() == '\r')
						line.pop_back();
					lines.push_back(std::move(line));
					if (at == std::string::npos)
						break;
					begin = at + 1;
				}
				float step = styled
					? vgui_widget_get_line_height_styled(widget, font_size,
						font_weight, font_slant)
					: vgui_widget_get_line_height(widget);
				if (!(step > 0.0f) || !std::isfinite(step))
					step = height;
				std::size_t fitted = static_cast<std::size_t>(
					std::floor(height / step));
				if (fitted == 0)
					fitted = 1;
				const bool truncated = fitted < lines.size();
				const std::size_t count = std::min(fitted, lines.size());
				for (std::size_t i = 0; i < count; ++i)
				{
					std::string line = lines[i];
					if (truncated && i + 1 == count)
						line += " \xE2\x86\xB5"; // ↵
					line = elide_text_to_width(widget, line, avail);
					const float line_y = y + static_cast<float>(i) * step;
					const float line_height = std::min(step, y + height - line_y);
					if (line_height <= 0.0f)
						break;
					draw_line(line, line_y, line_height);
				}
				return;
			}
			draw_line(elide ? elide_text_to_width(widget, text, avail) : text,
				y, height);
		}

		void draw_filter_match(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
			const std::string& text, const std::string& filter, float x,
			float y, float width, float height, table_alignment alignment,
			vgui_color accent)
		{
			if (text.empty() || filter.empty() || width <= 0.0f || height <= 0.0f)
				return;
			const float padding = kCellPaddingX * ui_scale_of(widget);
			const float available = std::max(1.0f, width - padding * 2.0f);
			const std::string shown = elide_text_to_width(widget, text, available);
			const std::string lowered = lower_copy(shown);
			const std::size_t at = lowered.find(lower_copy(filter));
			if (at == std::string::npos)
				return;
			const std::string before = shown.substr(0, at);
			const std::string match = shown.substr(at, filter.size());
			const float text_width = vgui_widget_measure_text(widget, shown.c_str());
			const float before_width = vgui_widget_measure_text(widget,
				before.c_str());
			const float match_width = vgui_widget_measure_text(widget,
				match.c_str());
			float align = 0.0f;
			if (alignment == table_alignment::center)
				align = 0.5f;
			else if (alignment == table_alignment::right)
				align = 1.0f;
			const float text_x = x + padding +
				std::max(0.0f, available - text_width) * align;
			const float highlight_height = std::max(2.0f,
				height * 0.62f);
			const float highlight_y = y + (height - highlight_height) * 0.5f;
			ovg_tools::fill_round_rect(cb, vg, text_x + before_width,
				highlight_y, std::max(1.0f, match_width), highlight_height,
				2.0f * ui_scale_of(widget),
				to_ovg(with_alpha(accent, 0x66)));
		}

		vgui_image_fit to_image_fit(table_image_fit fit)
		{
			switch (fit)
			{
			case table_image_fit::cover: return VGUI_IMAGE_FIT_COVER;
			case table_image_fit::stretch: return VGUI_IMAGE_FIT_STRETCH;
			case table_image_fit::none: return VGUI_IMAGE_FIT_NONE;
			case table_image_fit::contain:
			default: return VGUI_IMAGE_FIT_CONTAIN;
			}
		}

		/* Draw a borrowed texture inside a cell rectangle with the requested
		 * fit.  A small inset keeps the image clear of the grid lines. */
		void draw_cell_image(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
			const table_cell_image& image, float x, float y, float width,
			float height)
		{
			if (!image.texture || width <= 0.0f || height <= 0.0f)
				return;
			const float inset = 2.0f * ui_scale_of(widget);
			const float ix = x + inset;
			const float iy = y + inset;
			const float iw = std::max(1.0f, width - inset * 2.0f);
			const float ih = std::max(1.0f, height - inset * 2.0f);
			vgui_custom_draw_texture_fit(widget, cb, vg, image.texture,
				ix, iy, iw, ih, to_image_fit(image.fit), image.tint);
		}

		/* Draw an in-cell sparkline inside the cell rectangle: line, column
		 * or win/loss bars with optional hi/lo/first/last/negative markers.
		 * Missing points (present=0) are zero (empty_as_zero) or break the
		 * line into segments otherwise. */
		void draw_sparkline(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
			const table_sparkline& spark, float x, float y, float width,
			float height, vgui_color fallback_color)
		{
			if (!spark.valid || spark.values.empty() || width <= 4.0f || height <= 4.0f)
				return;
			const float scale = ui_scale_of(widget);
			const float inset = 3.0f * scale;
			const float iw = std::max(1.0f, width - inset * 2.0f);
			const float ih = std::max(1.0f, height - inset * 2.0f);
			const float ix = x + inset;
			const float iy = y + inset;
			const std::uint32_t color = to_ovg(spark.color ? spark.color : fallback_color);
			auto present_at = [&](std::size_t i) -> bool {
				return i >= spark.present.size() || spark.present[i] != 0;
			};
			double lo = 0.0, hi = 0.0;
			bool any = false;
			for (std::size_t i = 0; i < spark.values.size(); ++i)
			{
				if (!present_at(i) && !spark.empty_as_zero)
					continue;
				const double v = spark.values[i];
				if (!any) { lo = hi = v; any = true; }
				lo = std::min(lo, v);
				hi = std::max(hi, v);
			}
			if (!any)
				return;
			if (spark.type == 2)
			{
				lo = std::min(lo, 0.0);
				hi = std::max(hi, 0.0);
			}
			if (hi == lo) { hi = lo + 1.0; }
			const std::size_t n = spark.values.size();
			auto point_x = [&](std::size_t i) -> float {
				return n <= 1 ? ix + iw * 0.5f
					: ix + iw * static_cast<float>(i) / static_cast<float>(n - 1);
			};
			auto point_y = [&](double v) -> float {
				const double t = (v - lo) / (hi - lo);
				return iy + ih - static_cast<float>(t) * ih;
			};
			if (spark.axis)
				ovg_tools::line(cb, vg, ix, iy + ih - 0.5f * scale, ix + iw,
					iy + ih - 0.5f * scale, color, std::max(1.0f, scale), VG_LINE_CAP_BUTT);
			if (spark.type == 1 || spark.type == 2)
			{
				const float slot = iw / static_cast<float>(n);
				const float bar_w = std::max(1.0f, slot * 0.7f);
				const float zero_y = spark.type == 2 ? point_y(0.0) : iy + ih;
				for (std::size_t i = 0; i < n; ++i)
				{
					if (!present_at(i) && !spark.empty_as_zero)
						continue;
					const double v = spark.values[i];
					const float top = spark.type == 2 ? point_y(std::max(0.0, v)) : point_y(v);
					const float bottom = spark.type == 2 ? point_y(std::min(0.0, v)) : zero_y;
					ovg_tools::fill_rect(cb, vg, ix + slot * static_cast<float>(i) +
						(slot - bar_w) * 0.5f, top, bar_w,
						std::max(1.0f, bottom - top), color);
				}
			}
			else
			{
				std::vector<vec2> segment;
				auto flush = [&]() {
					if (segment.size() >= 2)
						ovg_tools::stroke_polyline(cb, vg, segment.data(), segment.size(),
							color, std::max(1.0f, scale), VG_LINE_CAP_ROUND, VG_LINE_JOIN_ROUND);
					segment.clear();
				};
				for (std::size_t i = 0; i < n; ++i)
				{
					if (!present_at(i) && !spark.empty_as_zero)
					{
						flush();
						continue;
					}
					segment.push_back({point_x(i), point_y(spark.values[i])});
				}
				flush();
			}
			auto marker = [&](std::size_t i) {
				ovg_tools::fill_circle(cb, vg, point_x(i), point_y(spark.values[i]),
					std::max(1.5f, 2.0f * scale), color);
			};
			if ((spark.markers & 1u) != 0 || (spark.markers & 2u) != 0 ||
				(spark.markers & 4u) != 0 || (spark.markers & 8u) != 0 ||
				(spark.markers & 16u) != 0)
			{
				std::size_t hi_i = 0, lo_i = 0;
				bool have_hi = false, have_lo = false;
				for (std::size_t i = 0; i < n; ++i)
				{
					if (!present_at(i)) continue;
					if (!have_hi || spark.values[i] > spark.values[hi_i]) { hi_i = i; have_hi = true; }
					if (!have_lo || spark.values[i] < spark.values[lo_i]) { lo_i = i; have_lo = true; }
				}
				if ((spark.markers & 1u) != 0 && have_hi) marker(hi_i);
				if ((spark.markers & 2u) != 0 && have_lo) marker(lo_i);
				if ((spark.markers & 4u) != 0 && present_at(0)) marker(0);
				if ((spark.markers & 8u) != 0 && n > 0 && present_at(n - 1)) marker(n - 1);
				if ((spark.markers & 16u) != 0)
					for (std::size_t i = 0; i < n; ++i)
						if (present_at(i) && spark.values[i] < 0.0) marker(i);
			}
		}
		/* Vector chart content inside a drawing rect (bar/line/pie/scatter).
		 * Series colours default to the Excel palette; palette index follows
		 * series order so xlsx round-trips stay stable. */
		void draw_chart_content(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
			const table_chart& chart, float x, float y, float width, float height,
			vgui_color text_color)
		{
			if (width <= 8.0f || height <= 8.0f)
				return;
			const float scale = ui_scale_of(widget);
			static const std::uint32_t kPalette[] = {
				0xFF4F81BDu, 0xFFC0504Du, 0xFF9BBB59u, 0xFF8064A2u,
				0xFF4BACC6u, 0xFFF79646u, 0xFFC4BDC6u, 0xFF7D7C82u
			};
			auto series_color = [&](std::size_t i, vgui_color own) -> std::uint32_t {
				return to_ovg(own ? own : kPalette[i % 8]);
			};
			float top = y + 4.0f * scale;
			float bottom = y + height - 4.0f * scale;
			const float text_h = 16.0f * scale;
			if (chart.title_visible && !chart.title.empty())
			{
				draw_cell_text(widget, cb, vg, chart.title, x, top, width, text_h,
					text_color, table_alignment::center);
				top += text_h + 2.0f * scale;
			}
			float legend_h = 0.0f;
			if (chart.legend && chart.series.size() > 1)
				legend_h = text_h;
			const float plot_bottom = bottom - legend_h - text_h;
			const float plot_top = top;
			const float plot_left = x + 34.0f * scale;
			const float plot_right = x + width - 6.0f * scale;
			const float plot_w = std::max(1.0f, plot_right - plot_left);
			const float plot_h = std::max(1.0f, plot_bottom - plot_top);
			if (!chart.has_data || chart.series.empty())
			{
				draw_cell_text(widget, cb, vg, "(no data)", x, y + height * 0.5f - text_h * 0.5f,
					width, text_h, text_color, table_alignment::center);
				return;
			}
			const table_chart_series& first = chart.series.front();
			const std::size_t count = chart.kind == 2 ? first.values.size()
				: [&]() {
					std::size_t m = 0;
					for (const auto& s : chart.series) m = std::max(m, s.values.size());
					return m;
				}();
			if (count == 0)
			{
				draw_cell_text(widget, cb, vg, "(no data)", x, y + height * 0.5f - text_h * 0.5f,
					width, text_h, text_color, table_alignment::center);
				return;
			}
			auto present_of = [](const table_chart_series& s, std::size_t i) -> bool {
				return i >= s.present.size() || s.present[i] != 0;
			};
			if (chart.kind == 2)
			{
				double total = 0.0;
				for (double v : first.values)
					if (v > 0.0) total += v;
				if (total <= 0.0) return;
				const float cx = plot_left + plot_w * 0.5f;
				const float cy = plot_top + plot_h * 0.5f;
				const float radius = std::min(plot_w, plot_h) * 0.5f;
				float angle = -1.57079632679f;
				for (std::size_t i = 0; i < first.values.size(); ++i)
				{
					const double v = first.values[i];
					if (v <= 0.0 || !present_of(first, i)) continue;
					const float sweep = static_cast<float>(v / total) * 6.28318530718f;
					ovg_tools::fill_pie(cb, vg, cx, cy, radius, angle, angle + sweep,
						series_color(i, first.color));
					if (chart.data_labels)
					{
						const float mid = angle + sweep * 0.5f;
						const float lr = radius * 0.62f;
						char pct[16];
						std::snprintf(pct, sizeof(pct), "%.1f%%", v / total * 100.0);
						const float tw = 44.0f * scale;
						draw_cell_text(widget, cb, vg, pct,
							cx + std::cos(mid) * lr - tw * 0.5f,
							cy + std::sin(mid) * lr - text_h * 0.5f,
							tw, text_h, text_color, table_alignment::center, true);
					}
					angle += sweep;
				}
			}
			else
			{
				double lo = 0.0, hi = 0.0;
				bool any = false;
				auto consider = [&](double v, bool present) {
					if (!present) return;
					if (!any) { lo = hi = v; any = true; }
					lo = std::min(lo, v);
					hi = std::max(hi, v);
				};
				if (chart.kind == 3)
				{
					for (const auto& s : chart.series)
						for (std::size_t i = 0; i < s.values.size(); ++i)
						{
							consider(s.values[i], present_of(s, i));
							double xv = 0.0;
							if (i < s.labels.size())
							{
								char* end = nullptr;
								xv = std::strtod(s.labels[i].c_str(), &end);
							}
							consider(xv, i < s.labels.size());
						}
				}
				else
				{
					for (const auto& s : chart.series)
						for (std::size_t i = 0; i < s.values.size(); ++i)
							consider(s.values[i], present_of(s, i));
					lo = std::min(lo, 0.0);
					hi = std::max(hi, 0.0);
				}
				if (!any) return;
				if (hi == lo) { hi = lo + 1.0; }
				auto map_x = [&](std::size_t i) -> float {
					return count <= 1 ? plot_left + plot_w * 0.5f
						: plot_left + plot_w * static_cast<float>(i) / static_cast<float>(count - 1);
				};
				auto map_y = [&](double v) -> float {
					const double t = (v - lo) / (hi - lo);
					return plot_top + plot_h - static_cast<float>(t) * plot_h;
				};
				const std::uint32_t axis_color = to_ovg(with_alpha(text_color, 0x88));
				if (chart.grid)
				{
					for (int k = 0; k <= 4; ++k)
					{
						const float gy = plot_top + plot_h * static_cast<float>(k) / 4.0f;
						ovg_tools::line(cb, vg, plot_left, gy, plot_right, gy, axis_color,
							std::max(1.0f, scale), VG_LINE_CAP_BUTT);
					}
				}
				ovg_tools::line(cb, vg, plot_left, plot_bottom, plot_right, plot_bottom,
					axis_color, std::max(1.0f, scale), VG_LINE_CAP_BUTT);
				char buffer[32];
				std::snprintf(buffer, sizeof(buffer), "%g", hi);
				draw_cell_text(widget, cb, vg, buffer, x, plot_top - text_h * 0.5f,
					30.0f * scale, text_h, text_color, table_alignment::right);
				std::snprintf(buffer, sizeof(buffer), "%g", lo);
				draw_cell_text(widget, cb, vg, buffer, x, plot_bottom - text_h * 0.5f,
					30.0f * scale, text_h, text_color, table_alignment::right);
				auto draw_trendline = [&](const table_chart_series& s, std::size_t si,
					const std::function<float(std::size_t)>& x_of) {
					if (!s.trendline)
						return;
					double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
					std::size_t npts = 0;
					for (std::size_t i = 0; i < s.values.size(); ++i)
					{
						if (!present_of(s, i)) continue;
						const double xv = static_cast<double>(i);
						const double yv = s.values[i];
						sx += xv; sy += yv; sxx += xv * xv; sxy += xv * yv;
						++npts;
					}
					if (npts < 2)
						return;
					const double denom = static_cast<double>(npts) * sxx - sx * sx;
					if (std::fabs(denom) < 1e-12)
						return;
					const double slope = (static_cast<double>(npts) * sxy - sx * sy) / denom;
					const double intercept = (sy - slope * sx) / static_cast<double>(npts);
					const float x0 = x_of(0);
					const float x1 = x_of(count - 1);
					auto clamp_y = [&](double v) -> float {
						return std::clamp(map_y(v), plot_top, plot_bottom);
					};
					ovg_tools::dashed_line(cb, vg, x0, clamp_y(intercept), x1,
						clamp_y(intercept + slope * static_cast<double>(count - 1)),
						series_color(si, s.color), std::max(1.0f, scale), 4.0f * scale, 3.0f * scale);
				};
				auto value_label = [&](double v) -> std::string {
					char buf[32];
					std::snprintf(buf, sizeof(buf), "%g", v);
					return buf;
				};
				if (chart.kind == 0)
				{
					const float slot = plot_w / static_cast<float>(count);
					const float group_w = slot * 0.8f;
					const float bar_w = std::max(1.0f, group_w / static_cast<float>(chart.series.size()));
					const float zero_y = map_y(0.0);
					for (std::size_t si = 0; si < chart.series.size(); ++si)
					{
						const auto& s = chart.series[si];
						const std::uint32_t color = series_color(si, s.color);
						for (std::size_t i = 0; i < s.values.size(); ++i)
						{
							if (!present_of(s, i)) continue;
							const float bx = plot_left + slot * static_cast<float>(i) +
								(slot - group_w) * 0.5f + bar_w * static_cast<float>(si);
							const float top_v = map_y(std::max(0.0, s.values[i]));
							const float bot_v = map_y(std::min(0.0, s.values[i]));
							ovg_tools::fill_rect(cb, vg, bx, top_v, bar_w,
								std::max(1.0f, bot_v - top_v), color);
						}
					}
					for (std::size_t si = 0; si < chart.series.size(); ++si)
					{
						const auto& s = chart.series[si];
						draw_trendline(s, si, [&](std::size_t i) -> float {
							return plot_left + slot * static_cast<float>(i) + slot * 0.5f;
						});
					}
					if (chart.data_labels)
					{
						for (std::size_t si = 0; si < chart.series.size(); ++si)
						{
							const auto& s = chart.series[si];
							for (std::size_t i = 0; i < s.values.size(); ++i)
							{
								if (!present_of(s, i)) continue;
								const float bx = plot_left + slot * static_cast<float>(i) +
									(slot - group_w) * 0.5f + bar_w * static_cast<float>(si);
								const float top_v = map_y(std::max(0.0, s.values[i]));
								const float bot_v = map_y(std::min(0.0, s.values[i]));
								const float label_y = s.values[i] >= 0.0
									? top_v - text_h : bot_v + 1.0f * scale;
								draw_cell_text(widget, cb, vg, value_label(s.values[i]),
									bx - bar_w * 0.5f, label_y, bar_w * 2.0f, text_h,
									text_color, table_alignment::center, true);
							}
						}
					}
					for (std::size_t i = 0; i < count; ++i)
					{
						const std::string label = i < first.labels.size() ? first.labels[i] : std::to_string(i + 1);
						draw_cell_text(widget, cb, vg, label,
							plot_left + slot * static_cast<float>(i), plot_bottom + 2.0f * scale,
							slot, text_h, text_color, table_alignment::center, true);
					}
				}
				else if (chart.kind == 1)
				{
					for (std::size_t si = 0; si < chart.series.size(); ++si)
					{
						const auto& s = chart.series[si];
						const std::uint32_t color = series_color(si, s.color);
						std::vector<vec2> segment;
						auto flush = [&]() {
							if (segment.size() >= 2)
								ovg_tools::stroke_polyline(cb, vg, segment.data(), segment.size(),
									color, std::max(1.0f, 1.5f * scale), VG_LINE_CAP_ROUND, VG_LINE_JOIN_ROUND);
							segment.clear();
						};
						for (std::size_t i = 0; i < s.values.size(); ++i)
						{
							if (!present_of(s, i))
							{
								flush();
								continue;
							}
							segment.push_back({map_x(i), map_y(s.values[i])});
						}
						flush();
						draw_trendline(s, si, [&](std::size_t i) -> float { return map_x(i); });
						if (chart.data_labels)
						{
							for (std::size_t i = 0; i < s.values.size(); ++i)
							{
								if (!present_of(s, i)) continue;
								const float slot_w = plot_w / static_cast<float>(std::max<std::size_t>(count, 1));
								draw_cell_text(widget, cb, vg, value_label(s.values[i]),
									map_x(i) - slot_w * 0.5f, map_y(s.values[i]) - text_h,
									slot_w, text_h, text_color, table_alignment::center, true);
							}
						}
					}
					for (std::size_t i = 0; i < count; ++i)
					{
						const std::string label = i < first.labels.size() ? first.labels[i] : std::to_string(i + 1);
						const float slot = plot_w / static_cast<float>(std::max<std::size_t>(count, 1));
						draw_cell_text(widget, cb, vg, label,
							(map_x(i) - slot * 0.5f), plot_bottom + 2.0f * scale,
							slot, text_h, text_color, table_alignment::center, true);
					}
				}
				else
				{
					double xlo = lo, xhi = hi;
					bool first_x = true;
					for (const auto& s : chart.series)
						for (std::size_t i = 0; i < s.labels.size() && i < s.values.size(); ++i)
						{
							char* end = nullptr;
							const double xv = std::strtod(s.labels[i].c_str(), &end);
							if (first_x) { xlo = xhi = xv; first_x = false; }
							xlo = std::min(xlo, xv);
							xhi = std::max(xhi, xv);
						}
					if (xhi == xlo) xhi = xlo + 1.0;
					auto map_sx = [&](double xv) -> float {
						return plot_left + static_cast<float>((xv - xlo) / (xhi - xlo)) * plot_w;
					};
					for (std::size_t si = 0; si < chart.series.size(); ++si)
					{
						const auto& s = chart.series[si];
						const std::uint32_t color = series_color(si, s.color);
						for (std::size_t i = 0; i < s.values.size() && i < s.labels.size(); ++i)
						{
							if (!present_of(s, i)) continue;
							char* end = nullptr;
							const double xv = std::strtod(s.labels[i].c_str(), &end);
							ovg_tools::fill_circle(cb, vg, map_sx(xv), map_y(s.values[i]),
								std::max(1.5f, 2.5f * scale), color);
						}
						if (s.trendline)
						{
							double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
							std::size_t npts = 0;
							for (std::size_t i = 0; i < s.values.size() && i < s.labels.size(); ++i)
							{
								if (!present_of(s, i)) continue;
								char* end = nullptr;
								const double xv = std::strtod(s.labels[i].c_str(), &end);
								if (end == s.labels[i].c_str()) continue;
								const double yv = s.values[i];
								sx += xv; sy += yv; sxx += xv * xv; sxy += xv * yv;
								++npts;
							}
							if (npts >= 2)
							{
								const double denom = static_cast<double>(npts) * sxx - sx * sx;
								if (std::fabs(denom) >= 1e-12)
								{
									const double slope = (static_cast<double>(npts) * sxy - sx * sy) / denom;
									const double intercept = (sy - slope * sx) / static_cast<double>(npts);
									auto clamp_y = [&](double v) -> float {
										return std::clamp(map_y(v), plot_top, plot_bottom);
									};
									ovg_tools::dashed_line(cb, vg, map_sx(xlo), clamp_y(intercept + slope * xlo),
										map_sx(xhi), clamp_y(intercept + slope * xhi),
										color, std::max(1.0f, scale), 4.0f * scale, 3.0f * scale);
								}
							}
						}
						if (chart.data_labels)
						{
							for (std::size_t i = 0; i < s.values.size() && i < s.labels.size(); ++i)
							{
								if (!present_of(s, i)) continue;
								char* end = nullptr;
								const double xv = std::strtod(s.labels[i].c_str(), &end);
								const float tw = 48.0f * scale;
								draw_cell_text(widget, cb, vg, value_label(s.values[i]),
									map_sx(xv) - tw * 0.5f, map_y(s.values[i]) - text_h,
									tw, text_h, text_color, table_alignment::center, true);
							}
						}
					}
				}
			}
			if (chart.legend && chart.series.size() > 1)
			{
				float lx = plot_left;
				const float ly = bottom - text_h + 2.0f * scale;
				for (std::size_t si = 0; si < chart.series.size(); ++si)
				{
					const auto& s = chart.series[si];
					const float sw = std::max(8.0f * scale, std::min(14.0f * scale, text_h));
					ovg_tools::fill_rect(cb, vg, lx, ly + (text_h - sw) * 0.5f, sw, sw,
						series_color(si, s.color));
					const float name_w = 90.0f * scale;
					draw_cell_text(widget, cb, vg, s.name, lx + sw + 4.0f * scale, ly,
						name_w, text_h, text_color, table_alignment::left, true);
					lx += sw + 4.0f * scale + name_w + 10.0f * scale;
					if (lx > plot_right) break;
				}
			}
		}
	}

	/* --------------------------------------------------------------------- */
	/* State serialization                                                   */
	/* --------------------------------------------------------------------- */

	std::string table_state_to_json(const table_state& state)
	{
		nlohmann::json root;
		root["version"] = table_state::current_version;
		root["column_widths"] = state.column_widths;
		/* Legacy mirror for readers that only understand v1. */
		root["sort"] = {
			{ "column", state.sort_column },
			{ "ascending", state.sort_ascending }
		};
		nlohmann::json sorts = nlohmann::json::array();
		for (const table_sort_spec& spec : state.sorts)
			sorts.push_back({ { "column", spec.column },
				{ "ascending", spec.ascending } });
		root["sorts"] = sorts;
		root["filter"] = {
			{ "column", state.filter_column },
			{ "text", state.filter_text }
		};
		root["frozen"] = {
			{ "rows", state.frozen_rows },
			{ "columns", state.frozen_columns }
		};
		return root.dump();
	}

	bool table_state_from_json(const std::string& text, table_state& out,
		std::string* error)
	{
		out = table_state{};
		auto fail = [error](const std::string& message) {
			if (error)
				*error = message;
			return false;
		};
		try
		{
			nlohmann::json root = nlohmann::json::parse(text);
			if (!root.is_object())
				return fail("table state root must be an object");

			auto version = root.find("version");
			if (version == root.end() || !version->is_number_integer())
				return fail("table state version is missing");
			const int file_version = version->get<int>();
			if (file_version < 1 || file_version > table_state::current_version)
				return fail("unsupported table state version");

			table_state parsed;
			parsed.version = file_version;

			auto widths = root.find("column_widths");
			if (widths != root.end())
			{
				if (!widths->is_array())
					return fail("column_widths must be an array");
				for (const auto& entry : *widths)
				{
					if (!entry.is_number())
						return fail("column width must be a number");
					const float width = entry.get<float>();
					if (!std::isfinite(width) || width <= 0.0f)
						return fail("column width must be positive");
					parsed.column_widths.push_back(width);
				}
			}

			auto sort = root.find("sort");
			if (sort != root.end())
			{
				if (!sort->is_object())
					return fail("sort must be an object");
				auto column = sort->find("column");
				if (column != sort->end())
				{
					if (!column->is_number_integer())
						return fail("sort.column must be an integer");
					parsed.sort_column = column->get<int>();
					if (parsed.sort_column < -1)
						return fail("sort.column is invalid");
				}
				auto ascending = sort->find("ascending");
				if (ascending != sort->end())
				{
					if (!ascending->is_boolean())
						return fail("sort.ascending must be a boolean");
					parsed.sort_ascending = ascending->get<bool>();
				}
			}

			/* v2 multi-column sort list.  When present it is authoritative;
			 * the legacy `sort` object above is only a mirror. */
			auto sorts = root.find("sorts");
			if (sorts != root.end())
			{
				if (!sorts->is_array())
					return fail("sorts must be an array");
				std::vector<bool> seen;
				for (const auto& entry : *sorts)
				{
					if (!entry.is_object())
						return fail("sorts entry must be an object");
					auto column = entry.find("column");
					auto ascending = entry.find("ascending");
					if (column == entry.end() ||
						!column->is_number_integer())
						return fail("sorts.column must be an integer");
					if (ascending == entry.end() ||
						!ascending->is_boolean())
						return fail("sorts.ascending must be a boolean");
					table_sort_spec spec;
					spec.column = column->get<int>();
					spec.ascending = ascending->get<bool>();
					if (spec.column < 0)
						return fail("sorts.column is invalid");
					if (seen.size() <= (std::size_t)spec.column)
						seen.resize((std::size_t)spec.column + 1, false);
					if (seen[(std::size_t)spec.column])
						return fail("duplicate sort column");
					seen[(std::size_t)spec.column] = true;
					parsed.sorts.push_back(spec);
				}
			}
			else if (file_version == 1 && parsed.sort_column >= 0)
			{
				parsed.sorts.push_back({ parsed.sort_column,
					parsed.sort_ascending });
			}

			/* Keep the mirror consistent with the authoritative list. */
			if (!parsed.sorts.empty())
			{
				parsed.sort_column = parsed.sorts.front().column;
				parsed.sort_ascending = parsed.sorts.front().ascending;
			}

			if (file_version >= 3)
			{
				auto filter = root.find("filter");
				if (filter != root.end())
				{
					if (!filter->is_object())
						return fail("filter must be an object");
					auto column = filter->find("column");
					if (column != filter->end())
					{
						if (!column->is_number_integer())
							return fail("filter.column must be an integer");
						parsed.filter_column = column->get<int>();
						if (parsed.filter_column < -1)
							return fail("filter.column is invalid");
					}
					auto filter_text = filter->find("text");
					if (filter_text != filter->end())
					{
						if (!filter_text->is_string())
							return fail("filter.text must be a string");
						parsed.filter_text = filter_text->get<std::string>();
					}
				}
			}
			if (file_version >= 4)
			{
				auto frozen = root.find("frozen");
				if (frozen != root.end())
				{
					if (!frozen->is_object())
						return fail("frozen must be an object");
					auto read_count = [&](const char* key,
						std::size_t& value) {
						auto entry = frozen->find(key);
						if (entry == frozen->end())
							return true;
						if (!entry->is_number_unsigned() &&
							(!entry->is_number_integer() ||
							 entry->get<std::int64_t>() < 0))
							return false;
						value = entry->get<std::size_t>();
						return true;
					};
					if (!read_count("rows", parsed.frozen_rows) ||
						!read_count("columns", parsed.frozen_columns))
						return fail("frozen counts must be non-negative integers");
				}
			}

			out = std::move(parsed);
			if (error)
				error->clear();
			return true;
		}
		catch (const std::exception& e)
		{
			return fail(e.what());
		}
	}

	/* --------------------------------------------------------------------- */
	/* Drawing snapshot serialization (S5)                                   */
	/* --------------------------------------------------------------------- */

	static nlohmann::json drawing_cell_to_json(const table_cell& cell)
	{
		return { { "row", cell.row }, { "column", cell.column } };
	}

	static bool json_to_drawing_cell(const nlohmann::json& value,
		table_cell& out, const char* what, std::string* error)
	{
		if (!value.is_object())
		{
			if (error) *error = std::string(what) + " must be an object";
			return false;
		}
		auto row = value.find("row");
		auto column = value.find("column");
		if (row == value.end() || !row->is_number_unsigned() ||
			column == value.end() || !column->is_number_integer())
		{
			if (error) *error = std::string(what) + " needs unsigned row and integer column";
			return false;
		}
		out.row = row->get<std::size_t>();
		out.column = column->get<int>();
		return true;
	}

	std::string table_drawings_to_json(
		const std::vector<table_drawing>& drawings)
	{
		nlohmann::json root = nlohmann::json::array();
		for (const table_drawing& d : drawings)
		{
			nlohmann::json item;
			item["id"] = d.id;
			item["key"] = d.key;
			item["anchor_from"] = drawing_cell_to_json(d.anchor_from);
			item["anchor_to"] = drawing_cell_to_json(d.anchor_to);
			item["from_dx"] = d.from_dx; item["from_dy"] = d.from_dy;
			item["to_dx"] = d.to_dx; item["to_dy"] = d.to_dy;
			item["sizing"] = (int)d.sizing;
			item["width"] = d.width; item["height"] = d.height;
			item["fit"] = (int)d.fit;
			item["rotation"] = d.rotation;
			item["opacity"] = d.opacity;
			item["z"] = d.z;
			item["alt_text"] = d.alt_text;
			/* `texture` is borrowed and intentionally not serialized. */
			root.push_back(std::move(item));
		}
		return root.dump();
	}

	bool table_drawings_from_json(const std::string& text,
		std::vector<table_drawing>& out, std::string* error)
	{
		std::vector<table_drawing> parsed;
		auto fail = [error](const std::string& message) {
			if (error) *error = message;
			return false;
		};
		try
		{
			nlohmann::json root = nlohmann::json::parse(text);
			if (!root.is_array())
				return fail("drawings snapshot root must be an array");
			for (const auto& entry : root)
			{
				if (!entry.is_object())
					return fail("drawings entry must be an object");
				table_drawing d;	/* defaults cover missing/older fields */
				auto read_string = [&](const char* name, std::string& dst) {
					auto it = entry.find(name);
					if (it != entry.end() && it->is_string())
						dst = it->get<std::string>();
				};
				auto read_float = [&](const char* name, float& dst) {
					auto it = entry.find(name);
					if (it != entry.end() && it->is_number())
						dst = it->get<float>();
				};
				read_string("id", d.id);
				read_string("key", d.key);
				read_string("alt_text", d.alt_text);
				auto af = entry.find("anchor_from");
				if (af != entry.end() &&
					!json_to_drawing_cell(*af, d.anchor_from, "anchor_from", error))
					return false;
				auto at = entry.find("anchor_to");
				if (at != entry.end() &&
					!json_to_drawing_cell(*at, d.anchor_to, "anchor_to", error))
					return false;
				read_float("from_dx", d.from_dx); read_float("from_dy", d.from_dy);
				read_float("to_dx", d.to_dx); read_float("to_dy", d.to_dy);
				read_float("width", d.width); read_float("height", d.height);
				read_float("rotation", d.rotation); read_float("opacity", d.opacity);
				auto sizing = entry.find("sizing");
				if (sizing != entry.end() && sizing->is_number_integer())
					d.sizing = (table_drawing_sizing)sizing->get<int>();
				auto fit = entry.find("fit");
				if (fit != entry.end() && fit->is_number_integer())
					d.fit = (table_image_fit)fit->get<int>();
				auto z = entry.find("z");
				if (z != entry.end() && z->is_number_integer())
					d.z = z->get<int>();
				/* texture stays null: the host re-binds it from `key`. */
				d.texture = nullptr;
				parsed.push_back(std::move(d));
			}
			out = std::move(parsed);
			if (error) error->clear();
			return true;
		}
		catch (const std::exception& e)
		{
			return fail(e.what());
		}
	}

	/* Long-lived kit drop target: offers OS files as an insert request and
	 * highlights the table body while hovered.  Defined before construction so
	 * the unique_ptr member has a complete type at destruction. */
	struct table_view::file_drop_target final : public drop_target
	{
		explicit file_drop_target(table_view* owner) : owner_(owner) {}

		bool can_accept(const drag_payload& payload) const override
		{
			return owner_ && owner_->drawing_request_listener_ &&
				payload.kind == drag_payload_kind::files && !payload.files.empty();
		}

		void hover(const drag_payload& payload, vgui_widget* target,
			float x, float y, vgui_drop_hint* hint) override
		{
			(void)payload; (void)x; (void)y;
			if (!hint) return;
			float wx = 0, wy = 0, ww = 0, wh = 0;
			if (target)
				vgui_widget_get_rect(target, &wx, &wy, &ww, &wh);
			hint->kind = VGUI_DROP_HINT_RECT;
			hint->x = wx; hint->y = wy; hint->w = ww; hint->h = wh;
		}

		bool drop(const drag_payload& payload, float x, float y) override
		{
			if (!owner_) return false;
			return owner_->insert_drawings_from_files(payload.files, x, y);
		}

		table_view* owner_;
	};

	/* --------------------------------------------------------------------- */
	/* Construction / widget                                                 */
	/* --------------------------------------------------------------------- */

	table_view::table_view() = default;

	table_view::~table_view()
	{
		editing_ = false;
		edit_preview_active_ = false;
		if (context_)
		{
			if (popup_content_ && vgui_popup_content(context_) == popup_content_)
				vgui_popup_close(context_);
			if (edit_menu_ && vgui_menu_is_open(edit_menu_))
				vgui_menu_close(edit_menu_);
		}
		close_popup();
		popup_content_ = nullptr;

		if (widget_)
		{
			/* The widget belongs to the host tree and may outlive this
			 * component; never leave a callback pointing at freed state. */
			vgui_custom_set_draw(widget_, nullptr, nullptr);
			vgui_custom_set_event(widget_, nullptr, nullptr);
		}
		widget_ = nullptr;
		context_ = nullptr;

		edit_number_.reset();
		if (edit_number_panel_)
			vgui_widget_destroy(edit_number_panel_);
		edit_number_panel_ = nullptr;
		for (int i = 0; i < 3; ++i)
		{
			edit_vectors_[i].reset();
			if (edit_vector_panels_[i])
				vgui_widget_destroy(edit_vector_panels_[i]);
			edit_vector_panels_[i] = nullptr;
		}
		if (edit_color_)
		{
			if (edit_color_->widget())
				vgui_widget_destroy(edit_color_->widget());
			edit_color_.reset();
		}
		if (edit_curve_)
		{
			if (edit_curve_->widget())
				vgui_widget_destroy(edit_curve_->widget());
			edit_curve_.reset();
		}
		if (edit_gradient_)
		{
			if (edit_gradient_->widget())
				vgui_widget_destroy(edit_gradient_->widget());
			edit_gradient_.reset();
		}
		if (edit_text_)
			vgui_widget_destroy(edit_text_);
		edit_text_ = nullptr;
		if (edit_bool_)
			vgui_widget_destroy(edit_bool_);
		edit_bool_ = nullptr;
		if (edit_menu_)
			vgui_widget_destroy(edit_menu_);
		edit_menu_ = nullptr;
	}

	void table_view::build(vgui_widget* parent)
	{
		if (widget_ || !parent)
			return;
		context_ = vgui_widget_get_context(parent);
		widget_ = vgui_widget_add(parent, VGUI_CUSTOM, nullptr);
		if (!widget_)
			return;
		vgui_widget_set_id(widget_, "table_view");
		vgui_widget_set_a11y_name(widget_, "Table");
		vgui_widget_set_size(widget_, 420, 220);
		vgui_widget_set_min_size(widget_, 160, 80);
		vgui_widget_set_grow(widget_, 1.0f);
		vgui_widget_set_focusable(widget_, 1);
		vgui_widget_set_multi_click_flags(widget_, VGUI_MULTI_CLICK_DOUBLE);	// 双击单元格进入编辑
		vgui_widget_set_border(widget_, 0xFF2E3440u, 1.0f);

		vgui_custom_set_draw(widget_, &table_view::on_draw, this);
		vgui_custom_set_event(widget_, &table_view::on_event, this);
		vgui_custom_set_clip_content(widget_, 1);

		/* S4: accept OS file drops.  The target is owned by this view and
		 * forwards files to the host as an insert request. */
		file_drop_target_ = std::make_unique<file_drop_target>(this);
		set_editor_drop_target(widget_, file_drop_target_.get());

		/* S5: dynamic tooltip showing the hovered drawing's alt text. */
		vgui_widget_set_tooltip_provider(widget_, &table_view::on_tooltip, this);
	}

	vgui_widget* table_view::widget() const noexcept
	{
		return widget_;
	}

	bool table_view::built() const noexcept
	{
		return widget_ != nullptr;
	}

	void table_view::focus()
	{
		request_focus();
	}

	/* --------------------------------------------------------------------- */
	/* Data source / columns                                                 */
	/* --------------------------------------------------------------------- */

	void table_view::set_source(table_source source)
	{
		source_ = std::move(source);
		refresh();
	}

	const table_source& table_view::source() const noexcept
	{
		return source_;
	}

	bool table_view::add_column(table_column column)
	{
		if (column.id.empty())
			column.id = "column_" + std::to_string(columns_.size());
		for (const table_column& existing : columns_)
		{
			if (existing.id == column.id)
				return false;
		}
		if (column.width <= 0.0f || !std::isfinite(column.width))
			column.width = 120.0f;
		if (column.min_width < 1.0f || !std::isfinite(column.min_width))
			column.min_width = 1.0f;
		column.width = std::max(column.width, column.min_width);
		if (column.label.empty())
			column.label = column.id;
		columns_.push_back(std::move(column));
		column_prefix_dirty_ = true;
		clamp_scroll();
		return true;
	}

	void table_view::set_columns(std::vector<table_column> columns)
	{
		columns_.clear();
		columns_.reserve(columns.size());
		column_prefix_dirty_ = true;
		std::unordered_set<std::string> seen_ids;
		seen_ids.reserve(columns.size() * 2);
		for (table_column& column : columns)
		{
			if (column.id.empty())
				column.id = "column_" + std::to_string(columns_.size());
			std::string base = column.id;
			int suffix = 1;
			while (seen_ids.count(column.id))
			{
				column.id = base + "_" + std::to_string(suffix++);
			}
			seen_ids.insert(column.id);
			if (column.width <= 0.0f || !std::isfinite(column.width))
				column.width = 120.0f;
			if (column.min_width < 1.0f || !std::isfinite(column.min_width))
				column.min_width = 1.0f;
			column.width = std::max(column.width, column.min_width);
			if (column.label.empty())
				column.label = column.id;
			columns_.push_back(std::move(column));
		}
		if (filter_column_ >= (int)columns_.size())
		{
			filter_column_ = -1;
			filter_text_.clear();
		}

		if (sort_column_ >= (int)columns_.size())
			clear_sort();
		else if (sort_column_ >= 0 && !columns_[(size_t)sort_column_].sortable)
			clear_sort();
		else if (sort_column_ >= 0)
			rebuild_display();
		if (!filter_text_.empty())
			rebuild_display();
		frozen_columns_ = std::min(frozen_columns_, columns_.size());
		clamp_scroll();
	}

	void table_view::clear_columns()
	{
		columns_.clear();
		column_prefix_dirty_ = true;
		frozen_columns_ = 0;
		frozen_rows_ = 0;
		clear_filter();
		clear_sort();
		clear_selection();
		scroll_x_ = 0.0f;
		scroll_y_ = 0.0f;
	}

	const std::vector<table_column>& table_view::columns() const noexcept
	{
		return columns_;
	}

	std::size_t table_view::column_count() const noexcept
	{
		return columns_.size();
	}

	bool table_view::set_column_width(std::size_t index, float width)
	{
		if (index >= columns_.size() || !std::isfinite(width))
			return false;
		columns_[index].width = std::max(width, columns_[index].min_width);
		column_prefix_dirty_ = true;
		clamp_scroll();
		return true;
	}

	float table_view::column_width(std::size_t index) const noexcept
	{
		return index < columns_.size() ? columns_[index].width : 0.0f;
	}

	/* --------------------------------------------------------------------- */
	/* Rows / sorting                                                        */
	/* --------------------------------------------------------------------- */

	void table_view::refresh()
	{
		row_count_ = source_.row_count ? source_.row_count() : 0;
		rebuild_display();
		if (selected_row_id_ != invalid_object)
		{
			std::size_t restored = 0;
			if (find_row_id(selected_row_id_, restored))
			{
				const std::size_t old_row = selected_.row;
				const bool single_cell = selection_.anchor == selection_.focus;
				selected_.row = restored;
				if (selection_.focus.row == old_row)
					selection_.focus.row = restored;
				if (single_cell && selection_.anchor.row == old_row)
					selection_.anchor.row = restored;
			}
			else if (selected_.valid())
			{
				clear_selection();
			}
		}
		else if (selected_.valid() && selected_.row >= row_count_)
		{
			clear_selection();
		}
		if (selected_.valid() && selected_.column >= (int)columns_.size())
			clear_selection();
		clamp_scroll();
	}

	void table_view::refresh_row(std::size_t source_row)
	{
		if (source_row >= row_count_)
			return;
		if (!sort_specs_.empty() || !filter_text_.empty())
			rebuild_display();
		clamp_scroll();
	}

	std::size_t table_view::row_count() const noexcept
	{
		return row_count_;
	}

	std::size_t table_view::display_row_count() const noexcept
	{
		return display_active_ ? display_.size() : row_count_;
	}

	std::size_t table_view::source_row_at(std::size_t display_row) const noexcept
	{
		if (display_row >= display_row_count())
			return 0;
		if (!display_active_)
			return display_row;
		return display_row < display_.size() ? display_[display_row] : 0;
	}

	int table_view::display_index_of(std::size_t source_row) const noexcept
	{
		if (source_row >= row_count_)
			return -1;
		if (!display_active_)
			return (int)source_row;
		for (std::size_t i = 0; i < display_.size(); ++i)
		{
			if (display_[i] == source_row)
				return (int)i;
		}
		return -1;
	}

	table_row_range table_view::visible_row_range() const noexcept
	{
		layout_metrics m = metrics();
		const std::size_t shown_rows = display_row_count();
		const float scroll_height = std::max(0.0f,
			m.body_height - m.frozen_height);
		if (scroll_height <= 0.0f || shown_rows <= frozen_rows_)
			return {};
		ensure_row_prefix();
		const float content_start = scroll_y_ + m.frozen_height;
		const auto first_it = std::upper_bound(row_prefix_.begin(), row_prefix_.end(), content_start);
		std::size_t first = first_it == row_prefix_.begin()
			? frozen_rows_
			: static_cast<std::size_t>(first_it - row_prefix_.begin() - 1);
		first = std::max(first, frozen_rows_);
		if (first >= shown_rows)
			return {};
		const float content_end = content_start + scroll_height;
		const auto end_it = std::lower_bound(row_prefix_.begin() + (std::ptrdiff_t)first,
			row_prefix_.end(), content_end);
		std::size_t count = static_cast<std::size_t>(end_it - row_prefix_.begin()) - first;
		count = std::max<std::size_t>(count, 1);
		count = std::min(count, shown_rows - first);
		return { first, count };
	}

	int table_view::sort_column() const noexcept
	{
		return sort_column_;
	}

	bool table_view::sort_ascending() const noexcept
	{
		return sort_ascending_;
	}

	bool table_view::set_sort(int column, bool ascending)
	{
		if (column < 0)
		{
			clear_sort();
			return true;
		}
		if (column >= (int)columns_.size() ||
			!columns_[(size_t)column].sortable)
			return false;
		sort_specs_.clear();
		sort_specs_.push_back({ column, ascending });
		sort_column_ = column;
		sort_ascending_ = ascending;
		rebuild_display();
		if (selected_row_id_ != invalid_object)
		{
			std::size_t row = 0;
			if (find_row_id(selected_row_id_, row))
				selected_.row = row;
		}
		clamp_scroll();
		return true;
	}

	void table_view::clear_sort()
	{
		sort_specs_.clear();
		sort_column_ = -1;
		sort_ascending_ = true;
		rebuild_display();
		clamp_scroll();
	}

	const std::vector<table_sort_spec>& table_view::sort_specs() const noexcept
	{
		return sort_specs_;
	}

	bool table_view::set_sort_specs(std::vector<table_sort_spec> specs)
	{
		if (specs.empty())
		{
			clear_sort();
			return true;
		}
		std::vector<bool> seen(columns_.size(), false);
		for (const table_sort_spec& spec : specs)
		{
			if (spec.column < 0 || spec.column >= (int)columns_.size() ||
				!columns_[(std::size_t)spec.column].sortable ||
				seen[(std::size_t)spec.column])
				return false;
			seen[(std::size_t)spec.column] = true;
		}
		sort_specs_ = std::move(specs);
		sort_column_ = sort_specs_.front().column;
		sort_ascending_ = sort_specs_.front().ascending;
		rebuild_display();
		if (selected_row_id_ != invalid_object)
		{
			std::size_t row = 0;
			if (find_row_id(selected_row_id_, row))
				selected_.row = row;
		}
		clamp_scroll();
		return true;
	}

	bool table_view::toggle_sort_spec(int column, bool ascending)
	{
		if (column < 0 || column >= (int)columns_.size() ||
			!columns_[(std::size_t)column].sortable)
			return false;
		for (table_sort_spec& spec : sort_specs_)
		{
			if (spec.column == column)
			{
				spec.ascending = !spec.ascending;
				sort_column_ = sort_specs_.front().column;
				sort_ascending_ = sort_specs_.front().ascending;
				rebuild_display();
				return true;
			}
		}
		if (sort_specs_.empty())
			return set_sort(column, ascending);
		sort_specs_.push_back({ column, ascending });
		rebuild_display();
		return true;
	}

	bool table_view::remove_sort_spec(int column)
	{
		for (auto it = sort_specs_.begin(); it != sort_specs_.end(); ++it)
		{
			if (it->column == column)
			{
				sort_specs_.erase(it);
				if (sort_specs_.empty())
				{
					sort_column_ = -1;
					sort_ascending_ = true;
					rebuild_display();
				}
				else
				{
					sort_column_ = sort_specs_.front().column;
					sort_ascending_ = sort_specs_.front().ascending;
					rebuild_display();
				}
				clamp_scroll();
				return true;
			}
		}
		return false;
	}

	bool table_view::set_filter(int column, std::string text)
	{
		if (column < -1 || column >= (int)columns_.size())
			return false;
		if (text.empty())
		{
			clear_filter();
			return true;
		}
		if (filter_column_ == column && filter_text_ == text)
			return true;
		filter_column_ = column;
		filter_text_ = std::move(text);
		rebuild_display();
		clamp_scroll();
		if (widget_)
			vgui_widget_mark_dirty(widget_);
		return true;
	}

	int table_view::filter_column() const noexcept
	{
		return filter_column_;
	}

	const std::string& table_view::filter_text() const noexcept
	{
		return filter_text_;
	}

	void table_view::clear_filter()
	{
		if (filter_text_.empty())
		{
			filter_column_ = -1;
			return;
		}
		filter_column_ = -1;
		filter_text_.clear();
		rebuild_display();
		clamp_scroll();
		if (widget_)
			vgui_widget_mark_dirty(widget_);
	}

	void table_view::set_frozen(std::size_t rows, std::size_t columns)
	{
		frozen_rows_ = std::min(rows, display_row_count());
		frozen_columns_ = std::min(columns, columns_.size());
		clamp_scroll();
		if (widget_)
			vgui_widget_mark_dirty(widget_);
	}

	std::size_t table_view::frozen_rows() const noexcept
	{
		return frozen_rows_;
	}

	std::size_t table_view::frozen_columns() const noexcept
	{
		return frozen_columns_;
	}

	bool table_view::move_row_by_id(object_id id, object_id before_id,
		std::size_t fallback_index)
	{
		if (!source_.move_row || id == invalid_object)
			return false;
		std::size_t from = 0;
		if (!find_row_id(id, from) || row_count_ == 0)
			return false;
		std::size_t target = std::min(fallback_index, row_count_ - 1);
		if (before_id != invalid_object)
		{
			std::size_t anchor = 0;
			if (find_row_id(before_id, anchor))
				target = anchor - (from < anchor ? 1 : 0);
		}
		else
			target = row_count_ - 1;
		if (from == target)
			return true;
		if (!source_.move_row(from, target))
			return false;
		refresh();
		if (widget_)
			vgui_widget_mark_dirty(widget_);
		return true;
	}

	bool table_view::can_reorder_rows() const noexcept
	{
		return source_.move_row && source_.row_id && sort_specs_.empty() &&
			filter_text_.empty() && !has_hidden_rows_;
	}

	bool table_view::move_row(std::size_t from, std::size_t to)
	{
		if (!source_.move_row || !source_.row_id || !sort_specs_.empty() ||
			!filter_text_.empty() || from >= row_count_ || to >= row_count_)
			return false;
		if (from == to)
			return true;
		const object_id moved_id = row_id_at(from);
		if (moved_id == invalid_object)
			return false;
		const object_id undo_before = from + 1 < row_count_
			? row_id_at(from + 1) : invalid_object;
		if (!source_.move_row(from, to))
			return false;
		refresh();
		const object_id redo_before = to + 1 < row_count_
			? row_id_at(to + 1) : invalid_object;
		if (commands_)
		{
			commands_->push(std::make_unique<function_command>("Move row",
				[this, moved_id, redo_before, to]() {
					(void)move_row_by_id(moved_id, redo_before, to);
				}, [this, moved_id, undo_before, from]() {
					(void)move_row_by_id(moved_id, undo_before, from);
				}));
		}
		if (widget_)
			vgui_widget_mark_dirty(widget_);
		return true;
	}

	void table_view::rebuild_display()
	{
		row_prefix_dirty_ = true;
		display_.clear();
		const bool filtering = !filter_text_.empty();
		has_hidden_rows_ = false;
		if (source_.row_hidden)
		{
			for (std::size_t row = 0; row < row_count_; ++row)
			{
				if (source_.row_hidden(row))
				{
					has_hidden_rows_ = true;
					break;
				}
			}
		}
		display_active_ = filtering || !sort_specs_.empty() || has_hidden_rows_;
		if (!display_active_ || row_count_ == 0)
		{
			frozen_rows_ = std::min(frozen_rows_, display_row_count());
			return;
		}

		/* Validate the priority list against current columns.  Invalid specs
		 * leave the table in natural order (getters still mirror spec[0]). */
		struct key_meta
		{
			int column = -1;
			bool ascending = true;
			bool numeric = false;
			bool boolean = false;
			const std::function<int(const std::string&,
				const std::string&)>* compare = nullptr;
		};
		std::vector<key_meta> metas;
		metas.reserve(sort_specs_.size());
		for (const table_sort_spec& spec : sort_specs_)
		{
			if (spec.column < 0 || spec.column >= (int)columns_.size() ||
				!columns_[(std::size_t)spec.column].sortable)
			{
				frozen_rows_ = std::min(frozen_rows_, display_row_count());
				return;
			}
			const table_column& column = columns_[(std::size_t)spec.column];
			key_meta meta;
			meta.column = spec.column;
			meta.ascending = spec.ascending;
			const property_type type = column.editor.type;
			meta.numeric = type == property_type::integer ||
				type == property_type::number;
			meta.boolean = type == property_type::boolean;
			if (column.compare)
				meta.compare = &column.compare;
			metas.push_back(std::move(meta));
		}

		struct cell_key
		{
			std::string text;
			std::string folded;
			double number = 0.0;
			bool has_number = false;
			bool flag = false;
		};
		struct entry
		{
			std::size_t row = 0;
			std::vector<cell_key> keys;
		};

		std::vector<entry> entries;
		entries.reserve(row_count_);
		for (std::size_t row = 0; row < row_count_; ++row)
		{
			if (has_hidden_rows_ && source_.row_hidden(row))
				continue;
			if (filtering && !row_matches_filter(row))
				continue;
			entry item;
			item.row = row;
			item.keys.reserve(metas.size());
			for (const key_meta& meta : metas)
			{
				cell_key key;
				key.text = cell_text(row, meta.column);
				key.folded = lower_copy(key.text);
				if (meta.numeric)
					key.has_number = parse_double_text(key.text, key.number);
				else if (meta.boolean)
					(void)parse_bool_text(key.text, key.flag);
				item.keys.push_back(std::move(key));
			}
			entries.push_back(std::move(item));
		}
		if (metas.empty())
		{
			display_.reserve(entries.size());
			for (const entry& item : entries)
				display_.push_back(item.row);
			frozen_rows_ = std::min(frozen_rows_, display_row_count());
			return;
		}

		auto compare_key = [](const cell_key& a, const cell_key& b,
			const key_meta& meta) {
			if (meta.compare)
				return (*meta.compare)(a.text, b.text);
			if (meta.numeric)
			{
				if (a.has_number && b.has_number)
					return a.number < b.number ? -1 :
						(a.number > b.number ? 1 : 0);
				if (a.has_number != b.has_number)
					return a.has_number ? -1 : 1;
			}
			else if (meta.boolean)
			{
				return a.flag == b.flag ? 0 : (a.flag ? 1 : -1);
			}
			return a.folded < b.folded ? -1 :
				(a.folded > b.folded ? 1 : 0);
		};

		std::sort(entries.begin(), entries.end(), [&](const entry& a,
			const entry& b) {
			for (std::size_t i = 0; i < metas.size(); ++i)
			{
				const key_meta& meta = metas[i];
				const int result = compare_key(a.keys[i], b.keys[i], meta);
				if (result != 0)
					return meta.ascending ? result < 0 : result > 0;
			}
			/* Stable tie-break on source order, independent of direction. */
			return a.row < b.row;
		});

		display_.reserve(entries.size());
		for (const entry& item : entries)
			display_.push_back(item.row);
		frozen_rows_ = std::min(frozen_rows_, display_row_count());
	}

	bool table_view::row_matches_filter(std::size_t source_row) const
	{
		if (source_.row_matches_filter)
			return source_.row_matches_filter(source_row, filter_column_,
				filter_text_);
		const std::string needle = lower_copy(filter_text_);
		if (needle.empty())
			return true;
		if (filter_column_ >= 0)
			return lower_copy(cell_text(source_row, filter_column_)).find(needle)
				!= std::string::npos;
		for (std::size_t column = 0; column < columns_.size(); ++column)
		{
			if (lower_copy(cell_text(source_row, (int)column)).find(needle)
				!= std::string::npos)
				return true;
		}
		return false;
	}

	bool table_view::selection_contains_row(std::size_t source_row) const
	{
		if (!selection_.valid())
			return false;
		const int row = display_index_of(source_row);
		if (row < 0)
			return false;
		const int anchor = display_index_of(selection_.anchor.row);
		const int focus = display_index_of(selection_.focus.row);
		if (anchor >= 0 && focus >= 0)
			return row >= std::min(anchor, focus) &&
				row <= std::max(anchor, focus);
		return source_row >= selection_.first_row() &&
			source_row <= selection_.last_row();
	}

	std::vector<std::size_t> table_view::selected_rows_display_order() const
	{
		std::vector<std::size_t> rows;
		if (!selection_.valid())
			return rows;
		const int anchor = display_index_of(selection_.anchor.row);
		const int focus = display_index_of(selection_.focus.row);
		if (anchor >= 0 && focus >= 0)
		{
			const int first = std::min(anchor, focus);
			const int last = std::max(anchor, focus);
			rows.reserve((std::size_t)(last - first + 1));
			for (int display = first; display <= last; ++display)
				rows.push_back(source_row_at((std::size_t)display));
			return rows;
		}
		for (std::size_t display = 0; display < display_row_count(); ++display)
		{
			const std::size_t row = source_row_at(display);
			if (row >= selection_.first_row() && row <= selection_.last_row())
				rows.push_back(row);
		}
		return rows;
	}

	/* --------------------------------------------------------------------- */
	/* Selection / navigation                                                */
	/* --------------------------------------------------------------------- */

	table_cell table_view::selected_cell() const noexcept
	{
		return selected_;
	}

	static bool selection_cell_valid(const table_cell& cell,
		std::size_t row_count, std::size_t column_count)
	{
		return cell.valid() && cell.row < row_count &&
			(std::size_t)cell.column < column_count;
	}

	bool table_view::select_cell(std::size_t source_row, int column)
	{
		if (source_row >= row_count_ || column < 0 ||
			column >= (int)columns_.size())
			return false;
		clear_drawing_selection();
		const table_cell cell{ source_row, column };
		selected_ = cell;
		selection_ = { cell, cell };
		selected_row_id_ = row_id_at(source_row);
		notify_selection();
		return true;
	}

	void table_view::clear_selection()
	{
		const bool was = selected_.valid();
		selected_ = {};
		selection_ = {};
		selected_row_id_ = invalid_object;
		if (was)
			notify_selection();
	}

	const table_selection& table_view::selection() const noexcept
	{
		return selection_;
	}

	bool table_view::select_range(const table_cell& anchor,
		const table_cell& focus)
	{
		if (!selection_cell_valid(anchor, row_count_, columns_.size()) ||
			!selection_cell_valid(focus, row_count_, columns_.size()))
			return false;
		/* Keep the caller's corners; normalized bounds are computed on demand. */
		selection_ = { anchor, focus };
		selected_ = focus;
		selected_row_id_ = row_id_at(focus.row);
		notify_selection();
		return true;
	}

	bool table_view::extend_selection(const table_cell& focus)
	{
		if (!selection_cell_valid(focus, row_count_, columns_.size()))
			return false;
		const table_cell anchor = selection_.valid()
			? selection_.anchor : focus;
		selection_ = { anchor, focus };
		selected_ = focus;
		selected_row_id_ = row_id_at(focus.row);
		notify_selection();
		return true;
	}

	void table_view::select_all()
	{
		const std::size_t count = display_row_count();
		if (count == 0 || columns_.empty())
		{
			clear_selection();
			return;
		}
		select_range({ source_row_at(0), 0 }, { source_row_at(count - 1),
			(int)columns_.size() - 1 });
	}

	bool table_view::select_row(std::size_t source_row)
	{
		if (source_row >= row_count_ || display_index_of(source_row) < 0 ||
			columns_.empty())
			return false;
		return select_range({ source_row, 0 },
			{ source_row, (int)columns_.size() - 1 });
	}

	bool table_view::select_column(int column)
	{
		const std::size_t count = display_row_count();
		if (column < 0 || column >= (int)columns_.size() || count == 0)
			return false;
		return select_range({ source_row_at(0), column },
			{ source_row_at(count - 1), column });
	}

	table_cell table_view::hit_test(float content_x, float content_y) const
	{
		layout_metrics m = metrics();
		const float grid_left = m.body_x - m.x;
		if (content_x < grid_left || content_y < 0.0f ||
			content_x >= grid_left + m.body_width ||
			content_y < m.header_height ||
			content_y >= m.header_height + m.body_height)
			return {};
		const float grid_x = content_x - grid_left;
		int column = column_at_view(grid_x);
		/* When the body is wider than the sum of all columns there is empty
		 * space to the right of the last column (no horizontal scrollbar).
		 * Clamp to the last column so a click/hover/double-click in that gap
		 * still targets the row under the cursor instead of being swallowed.
		 * The boundary check above already excludes scrollbars. */
		if (column < 0 && !columns_.empty())
			column = (int)columns_.size() - 1;
		if (column < 0)
			return {};
		const std::size_t display = row_at_view(content_y - m.header_height);
		if (display == kNoRow)
			return {};
		return { source_row_at(display), column };
	}

	void table_view::set_selection_listener(selection_listener listener)
	{
		selection_listener_ = std::move(listener);
	}

	void table_view::set_selection_range_listener(
		selection_range_listener listener)
	{
		selection_range_listener_ = std::move(listener);
	}

	void table_view::notify_selection()
	{
		if (selection_listener_)
			selection_listener_(selected_);
		if (selection_range_listener_)
			selection_range_listener_(selection_);
	}

	/* --------------------------------------------------------------------- */
	/* Floating drawings                                                     */
	/* --------------------------------------------------------------------- */

	std::vector<table_drawing> table_view::pull_drawings() const
	{
		std::vector<table_drawing> items;
		if (source_.drawings)
			items = source_.drawings();
		/* Ascending z: later entries (higher z) paint and hit-test on top. */
		std::stable_sort(items.begin(), items.end(),
			[](const table_drawing& a, const table_drawing& b) {
				return a.z < b.z;
			});
		return items;
	}

	bool table_view::drawing_content_rect(const table_drawing& drawing,
		float* x, float* y, float* width, float* height) const
	{
		const float scale = ui_scale();
		ensure_row_prefix();
		auto row_top_px = [&](std::size_t display) {
			return row_prefix_[std::min(display, display_row_count())];
		};
		const bool anchored = drawing.anchor_from.valid() &&
			drawing.anchor_to.valid();

		/* Anchor-derived rectangle first (move_and_size, and the fallback
		 * size for the other modes when width/height are not supplied). */
		float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
		if (anchored)
		{
			const int from_display =
				display_index_of(drawing.anchor_from.row);
			const int to_display = display_index_of(drawing.anchor_to.row);
			if (from_display < 0 || to_display < 0)
				return false;
			left = column_offset((std::size_t)drawing.anchor_from.column) +
				drawing.from_dx * scale;
			top = row_top_px((std::size_t)from_display) + drawing.from_dy * scale;
			right = column_offset((std::size_t)drawing.anchor_to.column) +
				column_width_px((std::size_t)drawing.anchor_to.column) +
				drawing.to_dx * scale;
			bottom = row_top_px((std::size_t)to_display + 1) + drawing.to_dy * scale;
			if (right < left) std::swap(left, right);
			if (bottom < top) std::swap(top, bottom);
		}
		else if (drawing.sizing != table_drawing_sizing::fixed)
		{
			return false;
		}

		float ax = 0.0f, ay = 0.0f, aw = 0.0f, ah = 0.0f;
		switch (drawing.sizing)
		{
		case table_drawing_sizing::fixed:
			ax = drawing.from_dx * scale;
			ay = drawing.from_dy * scale;
			aw = drawing.width > 0.0f ? drawing.width * scale : (right - left);
			ah = drawing.height > 0.0f ? drawing.height * scale : (bottom - top);
			break;
		case table_drawing_sizing::move_only:
			if (!anchored) return false;
			ax = left;
			ay = top;
			aw = drawing.width > 0.0f ? drawing.width * scale : (right - left);
			ah = drawing.height > 0.0f ? drawing.height * scale : (bottom - top);
			break;
		case table_drawing_sizing::move_and_size:
		default:
			if (!anchored) return false;
			ax = left;
			ay = top;
			aw = right - left;
			ah = bottom - top;
			break;
		}
		if (aw <= 0.0f || ah <= 0.0f)
			return false;
		if (x) *x = ax;
		if (y) *y = ay;
		if (width) *width = aw;
		if (height) *height = ah;
		return true;
	}

	std::string table_view::selected_drawing() const noexcept
	{
		return selected_drawing_id_;
	}

	bool table_view::select_drawing(const std::string& id)
	{
		bool found = false;
		for (const table_drawing& d : drawings_)
			if (d.id == id) { found = true; break; }
		if (!found)
		{
			// 缓存仅在绘制时刷新；程序化选中时先拉一次当前模型。
			drawings_ = pull_drawings();
			for (const table_drawing& d : drawings_)
				if (d.id == id) { found = true; break; }
		}
		if (!found)
			return false;
		/* Mutually exclusive with cell selection. */
		const bool had_cell = selected_.valid();
		selected_ = {};
		selection_ = {};
		selected_row_id_ = invalid_object;
		selected_drawing_id_ = id;
		if (had_cell) notify_selection();
		if (drawing_selection_listener_)
			drawing_selection_listener_(selected_drawing_id_);
		if (widget_) vgui_widget_mark_dirty(widget_);
		return true;
	}

	void table_view::clear_drawing_selection()
	{
		if (selected_drawing_id_.empty())
			return;
		selected_drawing_id_.clear();
		if (drawing_selection_listener_)
			drawing_selection_listener_(selected_drawing_id_);
		if (widget_) vgui_widget_mark_dirty(widget_);
	}

	std::string table_view::hit_test_drawing(float content_x,
		float content_y) const
	{
		const layout_metrics m = metrics();
		const float px = m.x + content_x;
		const float py = m.y + content_y;
		/* drawings_ is z-ascending: iterate backwards so the topmost wins. */
		for (auto it = drawings_.rbegin(); it != drawings_.rend(); ++it)
		{
			float dx = 0.0f, dy = 0.0f, dw = 0.0f, dh = 0.0f;
			if (!drawing_abs_rect(*it, &dx, &dy, &dw, &dh))
				continue;
			if (px >= dx && px < dx + dw && py >= dy && py < dy + dh)
				return it->id;
		}
		return {};
	}

	bool table_view::drawing_rect(const std::string& id, float* x, float* y,
		float* width, float* height) const
	{
		for (const table_drawing& d : drawings_)
		{
			if (d.id != id)
				continue;
			/* Absolute window coordinates, like cell_rect/header_rect. */
			if (!drawing_abs_rect(d, x, y, width, height))
				return false;
			return true;
		}
		return false;
	}

	std::size_t table_view::last_render_drawing_count() const noexcept
	{
		return render_drawing_count_;
	}

	void table_view::set_drawing_selection_listener(
		drawing_selection_listener listener)
	{
		drawing_selection_listener_ = std::move(listener);
	}

	void table_view::set_drawing_change_listener(
		drawing_change_listener listener)
	{
		drawing_change_listener_ = std::move(listener);
	}

	const table_drawing* table_view::find_drawing(const std::string& id) const
	{
		for (const table_drawing& d : drawings_)
			if (d.id == id) return &d;
		return nullptr;
	}

	bool table_view::drawing_abs_rect(const table_drawing& drawing, float* x,
		float* y, float* width, float* height) const
	{
		/* A live gesture overrides the anchor-derived geometry for its target. */
		if (drawing_gesture_active_ && drawing.id == drawing_gesture_id_)
		{
			if (x) *x = gesture_preview_x_;
			if (y) *y = gesture_preview_y_;
			if (width) *width = gesture_preview_w_;
			if (height) *height = gesture_preview_h_;
			return true;
		}
		float cx = 0.0f, cy = 0.0f, cw = 0.0f, ch = 0.0f;
		if (!drawing_content_rect(drawing, &cx, &cy, &cw, &ch))
			return false;
		const layout_metrics m = metrics();
		const bool anchored = drawing.anchor_from.valid() &&
			drawing.anchor_to.valid();
		const float screen_x = cx - (anchored && cx < frozen_width_px()
			? 0.0f : scroll_x_);
		const float screen_y = cy - (anchored && cy < frozen_height_px()
			? 0.0f : scroll_y_);
		if (x) *x = m.body_x + screen_x;
		if (y) *y = m.body_y + screen_y;
		if (width) *width = cw;
		if (height) *height = ch;
		return true;
	}

	/* Handle order must match the drawing_handle enum values 2..9. */
	void table_view::drawing_handle_points(float ax, float ay, float aw,
		float ah, float rotation, float points[9][2]) const
	{
		const float cx = ax + aw * 0.5f;
		const float cy = ay + ah * 0.5f;
		const float rad = rotation * 3.14159265358979323846f / 180.0f;
		const float c = std::cos(rad), s = std::sin(rad);
		/* Unrotated offsets from centre, in enum order:
		 * NW, N, NE, E, SE, S, SW, W. */
		const float ox[8] = { -aw*0.5f, 0.0f, aw*0.5f, aw*0.5f,
			aw*0.5f, 0.0f, -aw*0.5f, -aw*0.5f };
		const float oy[8] = { -ah*0.5f, -ah*0.5f, -ah*0.5f, 0.0f,
			ah*0.5f, ah*0.5f, ah*0.5f, 0.0f };
		for (int i = 0; i < 8; ++i)
		{
			points[i][0] = cx + c * ox[i] - s * oy[i];
			points[i][1] = cy + s * ox[i] + c * oy[i];
		}
	}

	table_view::drawing_handle table_view::hit_test_drawing_handle(
		const std::string& id, float abs_x, float abs_y) const
	{
		const table_drawing* d = find_drawing(id);
		if (!d) return drawing_handle::none;
		float ax = 0.0f, ay = 0.0f, aw = 0.0f, ah = 0.0f;
		if (!drawing_abs_rect(*d, &ax, &ay, &aw, &ah))
			return drawing_handle::none;
		const float rotation = drawing_gesture_active_ && id == drawing_gesture_id_
			? gesture_preview_rotation_ : d->rotation;
		float pts[8][2] = {};
		drawing_handle_points(ax, ay, aw, ah, rotation, pts);
		const float scale = ui_scale();
		const float grab = kResizeGrab * scale * 1.5f;
		/* Corner handles first, then edge handles. */
		const drawing_handle order[8] = {
			drawing_handle::north_west, drawing_handle::north_east,
			drawing_handle::south_east, drawing_handle::south_west,
			drawing_handle::north, drawing_handle::east,
			drawing_handle::south, drawing_handle::west
		};
		for (int i = 0; i < 8; ++i)
		{
			const float dx = abs_x - pts[i][0];
			const float dy = abs_y - pts[i][1];
			if (dx * dx + dy * dy <= grab * grab)
				return order[i];
		}
		/* Rotate handle: 22 px above the (rotated) top edge centre. */
		const float cx = ax + aw * 0.5f, cy = ay + ah * 0.5f;
		const float rad = rotation * 3.14159265358979323846f / 180.0f;
		const float c = std::cos(rad), s = std::sin(rad);
		const float reach = ah * 0.5f + 22.0f * scale;
		const float rx = cx + s * reach;
		const float ry = cy - c * reach;
		const float rdx = abs_x - rx, rdy = abs_y - ry;
		if (rdx * rdx + rdy * rdy <= grab * grab)
			return drawing_handle::rotate;
		/* Body -> move.  Point-in-rotated-rect via inverse rotation. */
		const float lx = abs_x - cx, ly = abs_y - cy;
		const float ux = c * lx + s * ly;
		const float uy = -s * lx + c * ly;
		if (ux >= -aw * 0.5f && ux <= aw * 0.5f &&
			uy >= -ah * 0.5f && uy <= ah * 0.5f)
			return drawing_handle::move;
		return drawing_handle::none;
	}

	bool table_view::drawing_gesture_active() const noexcept
	{
		return drawing_gesture_active_;
	}

	void table_view::begin_drawing_gesture(const std::string& id,
		drawing_handle handle, float abs_x, float abs_y, bool lock_aspect)
	{
		const table_drawing* d = find_drawing(id);
		if (!d) return;
		float ax = 0.0f, ay = 0.0f, aw = 0.0f, ah = 0.0f;
		if (!drawing_abs_rect(*d, &ax, &ay, &aw, &ah))
			return;
		drawing_gesture_active_ = true;
		drawing_gesture_id_ = id;
		drawing_gesture_handle_ = handle;
		drawing_gesture_before_ = *d;
		gesture_preview_x_ = ax;
		gesture_preview_y_ = ay;
		gesture_preview_w_ = aw;
		gesture_preview_h_ = ah;
		gesture_preview_rotation_ = d->rotation;
		gesture_base_x_ = ax;
		gesture_base_y_ = ay;
		gesture_base_w_ = aw;
		gesture_base_h_ = ah;
		gesture_start_abs_x_ = abs_x;
		gesture_start_abs_y_ = abs_y;
		gesture_lock_aspect_ = lock_aspect;
		const float cx = ax + aw * 0.5f, cy = ay + ah * 0.5f;
		gesture_rotation_start_ = std::atan2(abs_y - cy, abs_x - cx);
		if (widget_) vgui_widget_mark_dirty(widget_);
	}

	void table_view::update_drawing_gesture(float abs_x, float abs_y,
		bool lock_aspect)
	{
		if (!drawing_gesture_active_) return;
		gesture_lock_aspect_ = lock_aspect;
		const float scale = ui_scale();
		const float min_size = 16.0f * scale;

		const float ax = gesture_base_x_, ay = gesture_base_y_;
		const float aw = gesture_base_w_, ah = gesture_base_h_;
		if (drawing_gesture_handle_ == drawing_handle::move)
		{
			/* Recompute from the original rect at press to avoid drift. */
			gesture_preview_x_ = ax + (abs_x - gesture_start_abs_x_);
			gesture_preview_y_ = ay + (abs_y - gesture_start_abs_y_);
			gesture_preview_w_ = aw;
			gesture_preview_h_ = ah;
		}
		else if (drawing_gesture_handle_ == drawing_handle::rotate)
		{
			const float cx = ax + aw * 0.5f, cy = ay + ah * 0.5f;
			const float angle = std::atan2(abs_y - cy, abs_x - cx);
			float deg = (angle - gesture_rotation_start_) * 180.0f /
				3.14159265358979323846f;
			float result = drawing_gesture_before_.rotation + deg;
			if (!lock_aspect) /* Shift snaps rotation to 15-degree steps. */
				result = std::round(result / 15.0f) * 15.0f;
			gesture_preview_rotation_ = result;
			gesture_preview_x_ = ax;
			gesture_preview_y_ = ay;
			gesture_preview_w_ = aw;
			gesture_preview_h_ = ah;
		}
		else
		{
			/* Resize: anchor-derived rect at press is the base. */
			const float dx = abs_x - gesture_start_abs_x_;
			const float dy = abs_y - gesture_start_abs_y_;
			const drawing_handle h = drawing_gesture_handle_;
			bool west = h == drawing_handle::north_west ||
				h == drawing_handle::south_west || h == drawing_handle::west;
			bool east = h == drawing_handle::north_east ||
				h == drawing_handle::south_east || h == drawing_handle::east;
			bool north = h == drawing_handle::north_west ||
				h == drawing_handle::north_east || h == drawing_handle::north;
			bool south = h == drawing_handle::south_west ||
				h == drawing_handle::south_east || h == drawing_handle::south;

			float left = ax, top = ay, right = ax + aw, bottom = ay + ah;
			if (west) left += dx;
			if (east) right += dx;
			if (north) top += dy;
			if (south) bottom += dy;

			if (lock_aspect && (west || east) && (north || south))
			{
				/* Corner resize with aspect lock: drive from the larger relative
				 * delta and keep the opposite corner fixed. */
				const float aspect = aw / std::max(1.0f, ah);
				float nw = right - left, nh = bottom - top;
				if (std::fabs(dx) / std::max(1.0f, aw) >
					std::fabs(dy) / std::max(1.0f, ah))
				{
					nw = std::max(min_size, nw);
					nh = nw / aspect;
				}
				else
				{
					nh = std::max(min_size, nh);
					nw = nh * aspect;
				}
				if (west) left = right - nw; else right = left + nw;
				if (north) top = bottom - nh; else bottom = top + nh;
			}
			gesture_preview_x_ = std::min(left, right - min_size);
			gesture_preview_y_ = std::min(top, bottom - min_size);
			gesture_preview_w_ = std::max(min_size, right - left);
			gesture_preview_h_ = std::max(min_size, bottom - top);
			gesture_preview_rotation_ = drawing_gesture_before_.rotation;
		}
		if (widget_) vgui_widget_mark_dirty(widget_);
	}

	void table_view::emit_drawing_change(const std::string& id,
		const table_drawing& before, const table_drawing& after)
	{
		if (drawing_change_listener_)
			drawing_change_listener_(id, before, after);
		/* A committed change alters painted geometry/z; under on-demand
		 * rendering this is the signal to repaint (covers z-order commands,
		 * which do not go through the gesture commit path). */
		if (widget_) vgui_widget_mark_dirty(widget_);
	}

	void table_view::commit_drawing_gesture()
	{
		if (!drawing_gesture_active_) return;
		const bool changed =
			std::fabs(gesture_preview_x_ - gesture_base_x_) > 0.5f ||
			std::fabs(gesture_preview_y_ - gesture_base_y_) > 0.5f ||
			std::fabs(gesture_preview_w_ - gesture_base_w_) > 0.5f ||
			std::fabs(gesture_preview_h_ - gesture_base_h_) > 0.5f ||
			std::fabs(gesture_preview_rotation_ - drawing_gesture_before_.rotation) > 0.1f;

		if (changed)
		{
			const layout_metrics m = metrics();
			const float scale = ui_scale();
			table_drawing after = drawing_gesture_before_;
			/* Bake the edited absolute rect back into a fixed drawing so its
			 * geometry is explicit and host-owned (no hidden gesture state). */
			after.sizing = table_drawing_sizing::fixed;
			after.from_dx = (gesture_preview_x_ - m.body_x + scroll_x_) / scale;
			after.from_dy = (gesture_preview_y_ - m.body_y + scroll_y_) / scale;
			after.width = gesture_preview_w_ / scale;
			after.height = gesture_preview_h_ / scale;
			after.rotation = gesture_preview_rotation_;
			emit_drawing_change(drawing_gesture_id_, drawing_gesture_before_, after);
		}
		drawing_gesture_active_ = false;
		drawing_gesture_id_.clear();
		if (widget_) vgui_widget_mark_dirty(widget_);
	}

	void table_view::cancel_drawing_gesture()
	{
		if (!drawing_gesture_active_) return;
		drawing_gesture_active_ = false;
		drawing_gesture_id_.clear();
		if (widget_) vgui_widget_mark_dirty(widget_);
	}

	bool table_view::bring_drawing_to_front(const std::string& id)
	{
		const table_drawing* d = find_drawing(id);
		if (!d || drawings_.empty()) return false;
		int max_z = d->z;
		for (const table_drawing& it : drawings_) max_z = std::max(max_z, it.z);
		if (d->z == max_z) return false;
		table_drawing after = *d;
		after.z = max_z + 1;
		emit_drawing_change(id, *d, after);
		return true;
	}

	bool table_view::send_drawing_to_back(const std::string& id)
	{
		const table_drawing* d = find_drawing(id);
		if (!d || drawings_.empty()) return false;
		int min_z = d->z;
		for (const table_drawing& it : drawings_) min_z = std::min(min_z, it.z);
		if (d->z == min_z) return false;
		table_drawing after = *d;
		after.z = min_z - 1;
		emit_drawing_change(id, *d, after);
		return true;
	}

	bool table_view::move_drawing_z(const std::string& id, int direction)
	{
		const table_drawing* d = find_drawing(id);
		if (!d || direction == 0) return false;
		/* Find the neighbour z in the requested direction. */
		int target = d->z;
		for (const table_drawing& it : drawings_)
		{
			if (it.id == id) continue;
			if (direction > 0 && it.z > d->z) target = std::min(target, it.z + 1);
			if (direction < 0 && it.z < d->z) target = std::max(target, it.z - 1);
		}
		if (target == d->z)
			target = d->z + direction;
		table_drawing after = *d;
		after.z = target;
		emit_drawing_change(id, *d, after);
		return true;
	}

	/* --------------------------------------------------------------------- */
	/* Drawing insertion requests (S4)                                       */
	/* --------------------------------------------------------------------- */

	bool table_view::emit_drawing_request(
		const table_drawing_request& request) const
	{
		bool accepted = false;
		if (drawing_request_listener_)
			accepted = drawing_request_listener_(request) != false;
		if (accepted && widget_)
			vgui_widget_mark_dirty(widget_);
		return accepted;
	}

	void table_view::set_drawing_request_listener(
		drawing_request_listener listener)
	{
		drawing_request_listener_ = std::move(listener);
	}

	table_view::drawing_request_listener
	table_view::drawing_request_listener_fn() const
	{
		return drawing_request_listener_;
	}

	bool table_view::insert_drawing(const table_drawing& drawing)
	{
		table_drawing_request request;
		request.kind = table_drawing_request_kind::insert;
		request.drawing = drawing;
		request.source = "api";
		return emit_drawing_request(request);
	}

	bool table_view::remove_drawing(const std::string& id)
	{
		if (id.empty()) return false;
		table_drawing_request request;
		request.kind = table_drawing_request_kind::remove;
		request.id = id;
		request.source = "api";
		return emit_drawing_request(request);
	}

	bool table_view::update_drawing(const std::string& id,
		const table_drawing& drawing)
	{
		if (id.empty()) return false;
		table_drawing_request request;
		request.kind = table_drawing_request_kind::update;
		request.id = id;
		request.drawing = drawing;
		request.source = "api";
		return emit_drawing_request(request);
	}

	bool table_view::insert_drawings_from_files(
		const std::vector<std::string>& files, float abs_x, float abs_y)
	{
		if (files.empty() || !drawing_request_listener_) return false;
		/* Access the drop point in the same content space hit_test() uses:
		 * absolute window point -> widget-local -> minus border inset. */
		const layout_metrics m = metrics();
		const float scale = ui_scale();
		const float content_x = abs_x - m.x - kBorderInset * scale;
		const float content_y = abs_y - m.y - kBorderInset * scale;
		const table_cell cell = hit_test(content_x, content_y);

		table_drawing_request request;
		request.kind = table_drawing_request_kind::insert;
		request.files = files;
		request.anchor = cell;
		request.source = "drop";
		/* A sensible template: anchor at the drop cell, default size.  The
		 * host is free to replace it (it decodes the real image). */
		request.drawing.anchor_from = cell;
		request.drawing.anchor_to = cell;
		request.drawing.width = 96.0f;
		request.drawing.height = 64.0f;
		request.drawing.sizing = table_drawing_sizing::move_only;
		request.drawing.fit = table_image_fit::contain;
		return emit_drawing_request(request);
	}

	std::string table_view::drawing_tooltip_text(
		const std::string& id) const
	{
		if (id.empty()) return {};
		for (const table_drawing& d : drawings_)
		{
			if (d.id != id) continue;
			return d.alt_text.empty() ? d.key : d.alt_text;
		}
		return {};
	}

	const char* table_view::on_tooltip(vgui_widget* widget, void* user)
	{
		(void)widget;
		auto* self = static_cast<table_view*>(user);
		if (!self || self->hover_drawing_id_.empty())
			return nullptr;
		/* drawings_ is the last painted, z-sorted snapshot that hover hit
		 * testing also uses, so the hovered id is always present here. */
		self->tooltip_text_ = self->drawing_tooltip_text(self->hover_drawing_id_);
		return self->tooltip_text_.empty() ? nullptr
			: self->tooltip_text_.c_str();
	}

	/* --------------------------------------------------------------------- */
	/* Geometry / scrolling                                                  */
	/* --------------------------------------------------------------------- */

	float table_view::ui_scale() const
	{
		return context_ ? vgui_editor_kit::ui_scale_of(context_)
			: vgui_editor_kit::ui_scale_of(widget_);
	}

	float table_view::column_width_px(std::size_t column) const
	{
		if (column >= columns_.size() || columns_[column].hidden)
			return 0.0f;
		return std::max(0.0f, columns_[column].width * ui_scale());
	}

	float table_view::row_height_px() const
	{
		return std::max(1.0f, row_height_ * ui_scale());
	}

	void table_view::ensure_row_prefix() const
	{
		const float scale = ui_scale();
		const std::size_t count = display_row_count();
		if (!row_prefix_dirty_ && row_prefix_scale_ == scale &&
			row_prefix_.size() == count + 1)
			return;
		row_prefix_.assign(count + 1, 0.0f);
		for (std::size_t d = 0; d < count; ++d)
		{
			const std::size_t src = source_row_at(d);
			float logical = row_height_;
			if (resizing_row_ && src == resize_row_source_ && drag_row_height_override_ > 0.0f)
				logical = drag_row_height_override_;
			else if (source_.row_height_for_row)
			{
				const float custom = source_.row_height_for_row(src);
				if (custom > 0.0f && std::isfinite(custom))
					logical = custom;
			}
			row_prefix_[d + 1] = row_prefix_[d] + std::max(1.0f, logical * scale);
		}
		row_prefix_scale_ = scale;
		row_prefix_dirty_ = false;
	}

	float table_view::row_height_px_for_display(std::size_t display) const
	{
		ensure_row_prefix();
		if (display >= display_row_count())
			return row_height_px();
		return row_prefix_[display + 1] - row_prefix_[display];
	}

	void table_view::set_row_resize_listener(row_resize_listener listener)
	{
		row_resize_listener_ = std::move(listener);
	}

	void table_view::set_fill_range_listener(fill_range_listener listener)
	{
		fill_range_listener_ = std::move(listener);
		if (!fill_range_listener_)
		{
			fill_drag_active_ = false;
			fill_handle_hover_ = false;
		}
	}

	bool table_view::fill_handle_offset(float* x, float* y) const
	{
		if (!fill_range_listener_ || !selection_.valid() || columns_.empty())
			return false;
		const int first_display = display_index_of(selection_.first_row());
		const int last_display = display_index_of(selection_.last_row());
		if (first_display < 0 || last_display < 0)
			return false;
		const int last_column = selection_.last_column();
		if (last_column < 0 || last_column >= (int)columns_.size())
			return false;
		if (x)
			*x = column_screen_offset((std::size_t)last_column) +
				column_width_px((std::size_t)last_column);
		if (y)
			*y = display_row_screen_offset((std::size_t)last_display) +
				row_height_px_for_display((std::size_t)last_display);
		return true;
	}

	bool table_view::fill_handle_at(float content_x, float content_y) const
	{
		const layout_metrics m = metrics();
		float hx = 0.0f, hy = 0.0f;
		if (!fill_handle_offset(&hx, &hy))
			return false;
		const float grab = 7.0f * ui_scale();
		return std::fabs(content_x - m.row_header_width - hx) <= grab &&
			std::fabs(content_y - m.header_height - hy) <= grab;
	}

	void table_view::update_fill_drag(float content_x, float content_y)
	{
		if (!fill_drag_active_ || !fill_source_selection_.valid())
			return;
		layout_metrics m = metrics();
		float body_x = content_x - m.row_header_width;
		float body_y = content_y - m.header_height;
		/* 拖到边缘时自动滚动一步（无定时器，靠连续移动事件推进），随后
		 * 在新视口里重算目标格；滚出已生成范围时先请宿主扩容。 */
		const float edge = 24.0f * ui_scale();
		bool scrolled = false;
		if (body_y >= m.body_height - edge && body_y > 0.0f &&
			scroll_y_ < max_scroll_y())
		{
			set_scroll(scroll_x_, scroll_y_ + row_height_px() * 3.0f);
			scrolled = true;
		}
		else if (body_y <= edge && scroll_y_ > 0.0f)
		{
			set_scroll(scroll_x_, scroll_y_ - row_height_px() * 3.0f);
			scrolled = true;
		}
		if (body_x >= m.body_width - edge && scroll_x_ < max_scroll_x())
		{
			set_scroll(scroll_x_ + 48.0f * ui_scale(), scroll_y_);
			scrolled = true;
		}
		else if (body_x <= edge && scroll_x_ > 0.0f)
		{
			set_scroll(scroll_x_ - 48.0f * ui_scale(), scroll_y_);
			scrolled = true;
		}
		if (scrolled)
		{
			m = metrics();
			body_x = content_x - m.row_header_width;
			body_y = content_y - m.header_height;
		}
		int column = column_at_view(body_x);
		while (column < 0 && body_x >= frozen_width_px() &&
			boundary_expand_listener_)
		{
			const std::size_t before = columns_.size();
			if (!boundary_expand_listener_(boundary_direction::right) ||
				columns_.size() <= before)
				break;
			column = column_at_view(body_x);
		}
		if (column < 0)
			column = body_x < frozen_width_px() || columns_.empty()
				? 0 : (int)columns_.size() - 1;
		std::size_t display = row_at_view(body_y);
		while (display == kNoRow && body_y >= m.body_height - 1.0f &&
			boundary_expand_listener_)
		{
			const std::size_t before = display_row_count();
			if (!boundary_expand_listener_(boundary_direction::down) ||
				display_row_count() <= before)
				break;
			display = row_at_view(body_y);
		}
		if (display == kNoRow)
			display = body_y < 0.0f || display_row_count() == 0
				? 0 : display_row_count() - 1;
		if (column < 0 || display_row_count() == 0)
			return;
		const table_cell target{ source_row_at(display), column };
		const std::size_t first_row = std::min(fill_source_selection_.first_row(), target.row);
		const std::size_t last_row = std::max(fill_source_selection_.last_row(), target.row);
		const int first_column = std::min(fill_source_selection_.first_column(), target.column);
		const int last_column = std::max(fill_source_selection_.last_column(), target.column);
		const table_selection next{ { first_row, first_column }, { last_row, last_column } };
		if (!(next == fill_target_selection_))
		{
			fill_target_selection_ = next;
			if (widget_)
				vgui_widget_mark_dirty(widget_);
		}
	}

	bool table_view::cell_is_empty(std::size_t source_row, int column) const
	{
		const table_column* item = column_at_index(column);
		if (!item)
			return true;
		if (source_.cell_empty)
			return source_.cell_empty(source_row, item->id);
		return cell_text(source_row, column).empty();
	}

	bool table_view::cell_can_overflow_text(std::size_t source_row, int column) const
	{
		const table_column* item = column_at_index(column);
		if (!item)
			return false;
		if (source_.cell_can_overflow)
			return source_.cell_can_overflow(source_row, item->id);
		return !cell_text(source_row, column).empty();
	}

	table_source::cell_span table_view::cell_span_at(std::size_t source_row, int column) const
	{
		const table_column* item = column_at_index(column);
		if (!item || !source_.cell_span_for)
			return {};
		table_source::cell_span span = source_.cell_span_for(source_row, item->id);
		if (span.columns < 0)
			span.columns = 0;
		if (span.rows < 0)
			span.rows = 0;
		return span;
	}

	int table_view::dispatch_event(const vgui_event* event)
	{
		return widget_ && event ? on_event(widget_, event, this) : 0;
	}

	float table_view::frozen_width_px() const
	{
		float width = 0.0f;
		for (std::size_t column = 0;
			column < std::min(frozen_columns_, columns_.size()); ++column)
			width += column_width_px(column);
		return width;
	}

	float table_view::frozen_height_px() const
	{
		ensure_row_prefix();
		return row_prefix_[std::min(frozen_rows_, display_row_count())];
	}

	float table_view::column_screen_offset(std::size_t column) const
	{
		const float offset = column_offset(column);
		return column < frozen_columns_ ? offset : offset - scroll_x_;
	}

	float table_view::display_row_screen_offset(std::size_t row) const
	{
		ensure_row_prefix();
		const float offset = row_prefix_[std::min(row, display_row_count())];
		return row < frozen_rows_ ? offset : offset - scroll_y_;
	}

	table_view::layout_metrics table_view::metrics() const
	{
		layout_metrics m;
		if (!widget_)
			return m;

		const float scale = ui_scale();
		float wx = 0.0f, wy = 0.0f, ww = 0.0f, wh = 0.0f;
		vgui_widget_get_rect(widget_, &wx, &wy, &ww, &wh);
		m.x = wx + kBorderInset * scale;
		m.y = wy + kBorderInset * scale;
		m.width = std::max(0.0f, ww - kBorderInset * 2.0f * scale);
		m.height = std::max(0.0f, wh - kBorderInset * 2.0f * scale);
		if (m.width <= 0.0f || m.height <= 0.0f)
			return m;

		m.row_header_x = m.x;
		if (can_reorder_rows() || show_row_header_)
		{
			// 自适应宽度：按最大行号文本的实测宽度 + 两侧内边距定宽，
			// 行数跨越位数边界（9→10→100…）或字号缩放变化时自动跟随。
			// 下限容纳单位数行号，上限为控件宽度的 1/4，窄控件不被行头挤占。
			const std::string widest = std::to_string(std::max<std::size_t>(row_count_, 1));
			const float text_w = vgui_widget_measure_text(widget_, widest.c_str());
			const float want = std::max(30.0f * scale,
				text_w + 2.0f * kCellPaddingX * scale + 2.0f * scale);
			m.row_header_width = std::min(want, m.width * 0.25f);
		}
		else
			m.row_header_width = 0.0f;
		m.header_x = m.x + m.row_header_width;
		m.header_y = m.y;
		m.header_width = m.width - m.row_header_width;
		m.header_height = std::min(kHeaderHeight * scale, m.height);
		m.body_x = m.x + m.row_header_width;
		m.body_y = m.y + m.header_height;
		m.body_width = m.width - m.row_header_width;
		m.body_height = std::max(0.0f, m.height - m.header_height);

		m.columns_width = 0.0f;
		for (std::size_t i = 0; i < columns_.size(); ++i)
			m.columns_width += column_width_px(i);
		ensure_row_prefix();
		m.rows_height = row_prefix_.empty() ? 0.0f : row_prefix_.back();
		m.frozen_width = std::min(frozen_width_px(), m.body_width);
		m.frozen_height = std::min(frozen_height_px(), m.body_height);

		const float thickness = kScrollbarThickness * scale;
		bool vbar = m.rows_height - m.frozen_height >
			m.body_height - m.frozen_height + 0.5f;
		if (vbar)
			m.body_width = std::max(0.0f, m.body_width - thickness);
		m.frozen_width = std::min(frozen_width_px(), m.body_width);
		bool hbar = m.columns_width - m.frozen_width >
			m.body_width - m.frozen_width + 0.5f;
		if (hbar)
			m.body_height = std::max(0.0f, m.body_height - thickness);
		m.frozen_height = std::min(frozen_height_px(), m.body_height);
		if (!vbar && m.rows_height - m.frozen_height >
			m.body_height - m.frozen_height + 0.5f)
		{
			vbar = true;
			m.body_width = std::max(0.0f, m.body_width - thickness);
			m.frozen_width = std::min(frozen_width_px(), m.body_width);
			if (m.columns_width - m.frozen_width >
				m.body_width - m.frozen_width + 0.5f)
				hbar = true;
		}
		m.frozen_width = std::min(frozen_width_px(), m.body_width);
		m.frozen_height = std::min(frozen_height_px(), m.body_height);

		m.vertical_scrollbar = vbar;
		m.horizontal_scrollbar = hbar;
		if (vbar)
		{
			m.vbar_x = m.x + m.width - thickness;
			m.vbar_y = m.body_y + m.frozen_height;
			m.vbar_width = thickness;
			m.vbar_height = std::max(0.0f, m.body_height - m.frozen_height -
				(hbar ? thickness : 0.0f));
		}
		if (hbar)
		{
			m.hbar_x = m.body_x + m.frozen_width;
			m.hbar_y = m.y + m.height - thickness;
			m.hbar_width = std::max(0.0f, m.body_width - m.frozen_width -
				(vbar ? thickness : 0.0f));
			m.hbar_height = thickness;
		}
		return m;
	}

	float table_view::column_offset(std::size_t column) const
	{
		// 前缀和缓存：全量列（如 Excel 16384 列）下逐次求和是 O(n²) 热点。
		const float scale = ui_scale();
		if (column_prefix_dirty_ || column_prefix_scale_ != scale ||
			column_prefix_.size() != columns_.size() + 1)
		{
			column_prefix_.assign(columns_.size() + 1, 0.0f);
			for (std::size_t i = 0; i < columns_.size(); ++i)
				column_prefix_[i + 1] = column_prefix_[i] + column_width_px(i);
			column_prefix_scale_ = scale;
			column_prefix_dirty_ = false;
		}
		return column_prefix_[std::min(column, columns_.size())];
	}

	int table_view::column_at(float content_x) const
	{
		float offset = 0.0f;
		for (std::size_t i = 0; i < columns_.size(); ++i)
		{
			const float width = column_width_px(i);
			if (content_x >= offset && content_x < offset + width)
				return (int)i;
			offset += width;
		}
		return -1;
	}

	std::size_t table_view::row_at(float content_y) const
	{
		if (content_y < 0.0f)
			return kNoRow;
		ensure_row_prefix();
		const auto it = std::upper_bound(row_prefix_.begin(), row_prefix_.end(), content_y);
		if (it == row_prefix_.begin())
			return kNoRow;
		const std::size_t row = static_cast<std::size_t>(it - row_prefix_.begin() - 1);
		return row < display_row_count() ? row : kNoRow;
	}

	int table_view::column_at_view(float screen_x) const
	{
		const float frozen_width = frozen_width_px();
		if (screen_x < frozen_width)
			return column_at(screen_x);
		return column_at(screen_x + scroll_x_);
	}

	std::size_t table_view::row_at_view(float screen_y) const
	{
		if (screen_y < 0.0f)
			return kNoRow;
		if (screen_y < frozen_height_px())
			return row_at(screen_y);
		return row_at(screen_y + scroll_y_);
	}

	bool table_view::cell_rect(std::size_t source_row, int column, float* x,
		float* y, float* width, float* height) const
	{
		if (source_row >= row_count_ || column < 0 ||
			column >= (int)columns_.size())
			return false;
		const int display = display_index_of(source_row);
		if (display < 0)
			return false;
		const layout_metrics m = metrics();
		if (x)
			*x = m.body_x + column_screen_offset((std::size_t)column);
		if (y)
			*y = m.body_y + display_row_screen_offset((std::size_t)display);
		if (width)
			*width = column_width_px((std::size_t)column);
		if (height)
			*height = row_height_px_for_display((std::size_t)display);
		return true;
	}

	bool table_view::header_rect(int column, float* x, float* y, float* width,
		float* height) const
	{
		if (column < 0 || column >= (int)columns_.size())
			return false;
		const layout_metrics m = metrics();
		if (x)
			*x = m.header_x + column_screen_offset((std::size_t)column);
		if (y)
			*y = m.header_y;
		if (width)
			*width = column_width_px((std::size_t)column);
		if (height)
			*height = m.header_height;
		return true;
	}

	float table_view::scroll_x() const noexcept
	{
		return scroll_x_;
	}

	float table_view::scroll_y() const noexcept
	{
		return scroll_y_;
	}

	void table_view::clamp_scroll()
	{
		scroll_x_ = std::clamp(scroll_x_, 0.0f, max_scroll_x());
		scroll_y_ = std::clamp(scroll_y_, 0.0f, max_scroll_y());
		if (!std::isfinite(scroll_x_))
			scroll_x_ = 0.0f;
		if (!std::isfinite(scroll_y_))
			scroll_y_ = 0.0f;
	}

	void table_view::set_scroll(float x, float y)
	{
		scroll_x_ = std::isfinite(x) ? x : 0.0f;
		scroll_y_ = std::isfinite(y) ? y : 0.0f;
		clamp_scroll();
	}

	float table_view::max_scroll_x() const noexcept
	{
		const layout_metrics m = metrics();
		return std::max(0.0f, m.columns_width - m.frozen_width -
			std::max(0.0f, m.body_width - m.frozen_width));
	}

	float table_view::max_scroll_y() const noexcept
	{
		const layout_metrics m = metrics();
		return std::max(0.0f, m.rows_height - m.frozen_height -
			std::max(0.0f, m.body_height - m.frozen_height));
	}

	void table_view::scroll_to_row(std::size_t source_row)
	{
		const int display = display_index_of(source_row);
		if (display < 0)
			return;
		const layout_metrics m = metrics();
		if ((std::size_t)display < frozen_rows_)
			return;
		ensure_row_prefix();
		const float frozen_h = row_prefix_[std::min(frozen_rows_, display_row_count())];
		const float top = row_prefix_[(std::size_t)display] - frozen_h;
		const float bottom = top + row_height_px_for_display((std::size_t)display);
		if (top < scroll_y_)
			scroll_y_ = top;
		else if (bottom > scroll_y_ + m.body_height - m.frozen_height)
			scroll_y_ = bottom - (m.body_height - m.frozen_height);
		clamp_scroll();
	}

	void table_view::scroll_to_column(std::size_t column)
	{
		if (column >= columns_.size() || column < frozen_columns_)
			return;
		const layout_metrics m = metrics();
		const float fw = frozen_width_px();
		const float left = column_offset(column) - scroll_x_;
		const float width = column_width_px(column);
		if (left < fw)
			scroll_x_ = column_offset(column) - fw;
		else if (left + width > m.body_width)
			scroll_x_ = column_offset(column) + width - m.body_width;
		clamp_scroll();
	}

	void table_view::set_boundary_expand_listener(boundary_expand_listener listener)
	{
		boundary_expand_listener_ = std::move(listener);
	}

	bool table_view::scroll_step_by(int drow, int dcol)
	{
		if (!widget_ || columns_.empty() || display_row_count() == 0)
			return false;
		const float old_x = scroll_x_;
		const float old_y = scroll_y_;
		float new_x = scroll_x_;
		float new_y = scroll_y_;
		if (dcol > 0)
		{
			int left = column_at_view(frozen_width_px());
			if (left < 0)
				left = (int)columns_.size() - 1;
			const std::size_t target = (std::size_t)left + 1;
			// 目标列偏移超过最大滚动值（已生成区右缘）时先请宿主扩容，直到可达。
			while (true)
			{
				if (target >= columns_.size())
				{
					if (!boundary_expand_listener_ ||
						!boundary_expand_listener_(boundary_direction::right))
						return false;
					continue;
				}
				new_x = column_offset(target) - frozen_width_px();
				if (new_x <= max_scroll_x() + 0.5f)
					break;
				if (!boundary_expand_listener_ ||
					!boundary_expand_listener_(boundary_direction::right))
					break; // 扩不动了：钳制到最大滚动值（仍算移动）
			}
		}
		else if (dcol < 0)
		{
			const int left = column_at_view(frozen_width_px());
			if (left <= 0)
				return false;
			new_x = column_offset((std::size_t)left - 1) - frozen_width_px();
		}
		if (drow > 0)
		{
			const std::size_t head = row_at_view(frozen_height_px());
			const std::size_t target = head == kNoRow ? display_row_count() - 1 : head + 1;
			while (true)
			{
				if (target >= display_row_count())
				{
					if (!boundary_expand_listener_ ||
						!boundary_expand_listener_(boundary_direction::down))
						return false;
					continue;
				}
				ensure_row_prefix();
				new_y = row_prefix_[std::min(target, display_row_count())] - frozen_height_px();
				if (new_y <= max_scroll_y() + 0.5f)
					break;
				if (!boundary_expand_listener_ ||
					!boundary_expand_listener_(boundary_direction::down))
					break;
			}
		}
		else if (drow < 0)
		{
			const std::size_t head = row_at_view(frozen_height_px());
			if (head == kNoRow || head == 0)
				return false;
			ensure_row_prefix();
			new_y = row_prefix_[std::min(head - 1, display_row_count())] - frozen_height_px();
		}
		set_scroll(new_x, new_y);
		const bool moved = scroll_x_ != old_x || scroll_y_ != old_y;
		if (moved && widget_)
			vgui_widget_mark_dirty(widget_);
		return moved;
	}

	void table_view::set_row_height(float height)
	{
		if (height <= 0.0f || !std::isfinite(height))
			return;
		row_height_ = height;
		row_prefix_dirty_ = true;
		clamp_scroll();
	}

	float table_view::row_height() const noexcept
	{
		return row_height_;
	}

	void table_view::set_show_row_header(bool visible)
	{
		if (show_row_header_ == visible)
			return;
		show_row_header_ = visible;
		clamp_scroll();
		if (widget_)
			vgui_widget_mark_dirty(widget_);
	}

	float table_view::header_height() const noexcept
	{
		return kHeaderHeight;
	}

	/* --------------------------------------------------------------------- */
	/* Editing                                                               */
	/* --------------------------------------------------------------------- */

	bool table_view::begin_edit()
	{
		if (!selected_.valid())
			return false;
		return begin_edit(selected_.row, selected_.column);
	}

	bool table_view::begin_edit(std::size_t source_row, int column)
	{
		if (!widget_ || !context_ || source_row >= row_count_)
			return false;
		const table_column* item = column_at_index(column);
		if (!item || !item->editable || item->editor.read_only)
			return false;
		if (editing_)
			finish_edit_session(false);

		select_cell(source_row, column);
		scroll_to_row(source_row);
		scroll_to_column((std::size_t)column);

		float cx = 0.0f, cy = 0.0f, cw = 0.0f, ch = 0.0f;
		if (!cell_rect(source_row, column, &cx, &cy, &cw, &ch))
			return false;

		const property_desc* desc = editor_desc(column);
		const property_desc fallback;
		if (!desc)
			desc = &fallback;
		const property_type type = desc->type;

		edit_cell_ = { source_row, column };
		edit_original_ = cell_text(source_row, column);
		edit_preview_value_ = edit_original_;
		edit_preview_active_ = false;
		editing_ = true;
		edit_kind_ = edit_kind::none;

		switch (type)
		{
		case property_type::integer:
		case property_type::number:
		{
			ensure_number_editor();
			if (!edit_number_)
				break;
			configure_number_editor(*desc, edit_original_);
			edit_kind_ = edit_kind::number;
			popup_content_ = edit_number_panel_;
			if (!begin_popup_edit(popup_content_, edit_cell_, cx,
				cy))
			{
				editing_ = false;
				edit_kind_ = edit_kind::none;
				return false;
			}
			edit_number_->focus();
			return true;
		}
		case property_type::boolean:
		{
			ensure_bool_editor();
			if (!edit_bool_)
				break;
			bool checked = false;
			(void)parse_bool_text(edit_original_, checked);
			vgui_widget_set_checked(edit_bool_, checked ? 1 : 0);
			vgui_widget_set_text(edit_bool_, checked ? "true" : "false");
			vgui_widget_set_size(edit_bool_,
				std::max(110.0f, to_logical(widget_, cw)), 30.0f);
			edit_kind_ = edit_kind::boolean;
			popup_content_ = edit_bool_;
			if (!begin_popup_edit(popup_content_, edit_cell_, cx,
				cy))
			{
				editing_ = false;
				edit_kind_ = edit_kind::none;
				return false;
			}
			vgui_set_focus(context_, edit_bool_);
			return true;
		}
		case property_type::enumeration:
		{
			ensure_enum_menu();
			if (!edit_menu_)
				break;
			edit_kind_ = edit_kind::enumeration;
			edit_menu_values_.clear();
			vgui_menu_clear(edit_menu_);
			std::vector<std::string> labels = desc->choices;
			std::vector<std::string> values = desc->choice_values;
			if (values.empty())
				values = desc->choices;
			if (labels.empty())
				labels = values;
			if (desc->allow_empty)
			{
				const std::string label = desc->placeholder.empty()
					? "(None)" : desc->placeholder;
				vgui_item_id item = vgui_menu_add_item(edit_menu_, label.c_str());
				edit_menu_values_[item] = "";
			}
			const std::size_t count = std::min(labels.size(), values.size());
			for (std::size_t i = 0; i < count; ++i)
			{
				vgui_item_id item = vgui_menu_add_item(edit_menu_,
					labels[i].c_str());
				if (item)
					edit_menu_values_[item] = values[i];
			}
			vgui_menu_open(edit_menu_, cx, cy + ch);
			return true;
		}
		case property_type::color:
		{
			ensure_color_editor();
			if (!edit_color_)
				break;
			edit_color_->set_value(edit_original_);
			edit_color_->set_current(edit_original_);
			edit_kind_ = edit_kind::color;
			popup_content_ = edit_color_->widget();
			if (!begin_popup_edit(popup_content_, edit_cell_, cx,
				cy))
			{
				editing_ = false;
				edit_kind_ = edit_kind::none;
				return false;
			}
			return true;
		}
		case property_type::curve:
		{
			ensure_curve_editor();
			if (!edit_curve_)
				break;
			(void)edit_curve_->set_value_text(edit_original_);
			edit_kind_ = edit_kind::curve;
			popup_content_ = edit_curve_->widget();
			if (!begin_popup_edit(popup_content_, edit_cell_, cx,
				cy))
			{
				editing_ = false;
				edit_kind_ = edit_kind::none;
				return false;
			}
			return true;
		}
		case property_type::gradient:
		{
			ensure_gradient_editor();
			if (!edit_gradient_)
				break;
			(void)edit_gradient_->set_value_text(edit_original_);
			edit_kind_ = edit_kind::gradient;
			popup_content_ = edit_gradient_->widget();
			if (!begin_popup_edit(popup_content_, edit_cell_, cx,
				cy))
			{
				editing_ = false;
				edit_kind_ = edit_kind::none;
				return false;
			}
			return true;
		}
		case property_type::vector2:
		case property_type::vector3:
		case property_type::vector4:
		{
			const int dimension = property_dimension(type);
			ensure_vector_editor(dimension);
			const int slot = std::clamp(dimension, 2, 4) - 2;
			if (!edit_vectors_[slot])
				break;
			configure_vector_editor(*desc, edit_original_);
			edit_kind_ = edit_kind::vector;
			popup_content_ = edit_vector_panels_[slot];
			if (!begin_popup_edit(popup_content_, edit_cell_, cx,
				cy))
			{
				editing_ = false;
				edit_kind_ = edit_kind::none;
				return false;
			}
			edit_vectors_[slot]->focus_component(0);
			return true;
		}
		case property_type::text:
		case property_type::asset:
		case property_type::object_ref:
		default:
		{
			ensure_text_editor();
			if (!edit_text_)
				break;
			edit_kind_ = edit_kind::text;
			vgui_edit_set_text(edit_text_, edit_original_.c_str());
			vgui_edit_set_readonly(edit_text_, 0);
			{
				// 编辑器高度随内容行数增长（原位覆盖单元格，含换行与折行估算）。
				std::size_t lines = 1;
				for (char c : edit_original_)
					if (c == '\n') ++lines;
				const float logical_w = std::max(140.0f, to_logical(widget_, cw));
				const std::size_t per_line = std::max<std::size_t>(10,
					static_cast<std::size_t>(logical_w / 8.0f));
				lines = std::max(lines, (edit_original_.size() + per_line - 1) / per_line);
				const float height = std::min(140.0f, 28.0f + static_cast<float>(lines - 1) * 17.0f);
				vgui_widget_set_size(edit_text_, logical_w, height);
			}
			popup_content_ = edit_text_;
			if (!begin_popup_edit(popup_content_, edit_cell_, cx,
				cy))
			{
				editing_ = false;
				edit_kind_ = edit_kind::none;
				return false;
			}
			vgui_set_focus(context_, edit_text_);
			vgui_edit_select_all(edit_text_);
			return true;
		}
		}

		editing_ = false;
		edit_kind_ = edit_kind::none;
		return false;
	}

	bool table_view::cancel_edit()
	{
		if (!editing_)
			return false;
		finish_edit_session(false);
		return true;
	}

	bool table_view::editing() const noexcept
	{
		return editing_;
	}

	table_cell table_view::editing_cell() const noexcept
	{
		return editing_ ? edit_cell_ : table_cell{};
	}

	bool table_view::commit_edit(std::string value)
	{
		if (!editing_ || !edit_cell_.valid())
			return false;
		const property_desc* desc = editor_desc(edit_cell_.column);
		property_value_result normalized;
		if (desc)
			normalized = property_normalize_value(*desc, std::move(value));
		else
		{
			normalized.ok = true;
			normalized.value = std::move(value);
		}
		if (!normalized.ok)
			return false;
		const std::string old_value = edit_original_;
		if (normalized.value != old_value)
		{
			if (!apply_cell_value(edit_cell_, normalized.value, true))
				return false;
			push_cell_command(edit_cell_, old_value, normalized.value);
			edit_original_ = normalized.value;
		}
		finish_edit_session(false);
		return true;
	}

	void table_view::set_edit_handler(edit_handler handler)
	{
		edit_handler_ = std::move(handler);
	}

	void table_view::set_edit_listener(edit_listener listener)
	{
		edit_listener_ = std::move(listener);
	}

	void table_view::set_command_stack(command_stack* stack)
	{
		commands_ = stack;
	}

	command_stack* table_view::command_stack_ptr() const noexcept
	{
		return commands_;
	}

	std::string table_view::editor_value_text() const
	{
		switch (edit_kind_)
		{
		case edit_kind::text:
			if (edit_text_)
			{
				const char* text = vgui_edit_get_text(edit_text_);
				return text ? text : "";
			}
			break;
		case edit_kind::number:
			if (edit_number_)
				return edit_number_->value_text();
			break;
		case edit_kind::vector:
		{
			const int dimension =
				property_dimension(editor_desc(edit_cell_.column)
					? editor_desc(edit_cell_.column)->type
					: property_type::vector3);
			const int slot = std::clamp(dimension, 2, 4) - 2;
			if (edit_vectors_[slot])
				return edit_vectors_[slot]->value_text();
			break;
		}
		case edit_kind::boolean:
			if (edit_bool_)
				return vgui_widget_get_checked(edit_bool_) ? "true" : "false";
			break;
		case edit_kind::color:
			if (edit_color_)
				return edit_preview_active_ ? edit_preview_value_
					: edit_color_->value();
			break;
		case edit_kind::curve:
			if (edit_curve_)
				return edit_preview_active_ ? edit_preview_value_
					: edit_curve_->value_text();
			break;
		case edit_kind::gradient:
			if (edit_gradient_)
				return edit_preview_active_ ? edit_preview_value_
					: edit_gradient_->value_text();
			break;
		case edit_kind::enumeration:
			break;
		case edit_kind::none:
			break;
		}
		return edit_preview_active_ ? edit_preview_value_ : edit_original_;
	}

	bool table_view::commit_current_edit()
	{
		if (!editing_ || !edit_cell_.valid())
			return false;
		const property_desc* desc = editor_desc(edit_cell_.column);
		const std::string text = editor_value_text();
		property_value_result normalized;
		if (desc)
			normalized = property_normalize_value(*desc, text);
		else
		{
			normalized.ok = true;
			normalized.value = text;
		}
		if (!normalized.ok)
		{
			if (edit_kind_ == edit_kind::number && edit_number_)
				edit_number_->set_error(normalized.error);
			return false;
		}
		const std::string old_value = edit_original_;
		if (normalized.value == old_value)
			return true;
		if (!apply_cell_value(edit_cell_, normalized.value, true))
			return false;
		push_cell_command(edit_cell_, old_value, normalized.value);
		edit_preview_value_ = normalized.value;
		edit_preview_active_ = false;
		return true;
	}

	void table_view::set_edit_preview(const std::string& value)
	{
		if (!editing_ || !edit_cell_.valid())
			return;
		const property_desc* desc = editor_desc(edit_cell_.column);
		property_value_result normalized;
		if (desc)
			normalized = property_normalize_value(*desc, value);
		else
		{
			normalized.ok = true;
			normalized.value = value;
		}
		if (!normalized.ok)
			return;
		edit_preview_value_ = normalized.value;
		edit_preview_active_ = edit_preview_value_ != edit_original_;
	}

	void table_view::finish_edit_session(bool commit)
	{
		if (!editing_ || finishing_edit_)
			return;
		finishing_edit_ = true;

		const edit_kind kind = edit_kind_;
		bool applied = false;
		if (commit)
		{
			if (kind == edit_kind::color || kind == edit_kind::curve ||
				kind == edit_kind::gradient)
			{
				if (edit_preview_active_)
				{
					const std::string old_value = edit_original_;
					if (apply_cell_value(edit_cell_, edit_preview_value_, true))
					{
						push_cell_command(edit_cell_, old_value,
							edit_preview_value_);
						applied = true;
					}
				}
			}
			else if (kind != edit_kind::boolean &&
				kind != edit_kind::enumeration &&
				kind != edit_kind::none)
			{
				applied = commit_current_edit();
			}
		}
		(void)applied;

		editing_ = false;
		edit_kind_ = edit_kind::none;
		edit_cell_ = {};
		edit_original_.clear();
		edit_preview_value_.clear();
		edit_preview_active_ = false;
		close_popup();
		close_menu();
		finishing_edit_ = false;
	}

	void table_view::close_popup()
	{
		if (context_ && popup_content_ &&
			vgui_popup_content(context_) == popup_content_)
			vgui_popup_close(context_);
	}

	void table_view::close_menu()
	{
		if (edit_menu_ && vgui_menu_is_open(edit_menu_))
			vgui_menu_close(edit_menu_);
	}

	bool table_view::begin_popup_edit(vgui_widget* content, const table_cell& cell,
		float x, float y)
	{
		(void)cell;
		if (!context_ || !content)
			return false;
		if (!vgui_popup_open(context_, content, x, y))
			return false;
		vgui_popup_on_close(context_, &table_view::on_popup_close, this);
		return true;
	}

	void table_view::configure_number_editor(const property_desc& desc,
		const std::string& value)
	{
		if (!edit_number_)
			return;
		edit_number_->set_value_type(desc.type == property_type::integer
			? spinbox::value_type::integer : spinbox::value_type::number);
		if (desc.has_range)
			edit_number_->set_range(desc.min_value, desc.max_value);
		else
			edit_number_->clear_range();
		edit_number_->set_step(desc.step);
		edit_number_->set_error("");
		double number = 0.0;
		if (parse_double_text(value, number))
			edit_number_->set_value(number);
		else
			edit_number_->set_value(0.0);
		if (edit_number_panel_)
			vgui_widget_set_size(edit_number_panel_, 180.0f, 30.0f);
	}

	void table_view::configure_vector_editor(const property_desc& desc,
		const std::string& value)
	{
		const int dimension = property_dimension(desc.type);
		const int slot = std::clamp(dimension, 2, 4) - 2;
		vector_editor* editor = edit_vectors_[slot].get();
		if (!editor)
			return;
		editor->set_semantic(desc.semantic);
		editor->set_value_type(desc.type == property_type::integer
			? spinbox::value_type::integer : spinbox::value_type::number);
		if (desc.has_range)
			editor->set_range(desc.min_value, desc.max_value);
		else
			editor->clear_range();
		editor->set_step(desc.step);
		if (!desc.component_labels.empty())
			editor->set_axis_labels(desc.component_labels);
		if (!desc.component_colors.empty())
			editor->set_axis_colors(desc.component_colors);
		editor->clear_component_errors();
		vector_editor::vector_value values{};
		if (vector_editor::parse_value(value, dimension, values))
			editor->set_value(values);
		if (edit_vector_panels_[slot])
			vgui_widget_set_size(edit_vector_panels_[slot], 330.0f, 30.0f);
	}

	/* --------------------------------------------------------------------- */
	/* Typed editors                                                         */
	/* --------------------------------------------------------------------- */

	void table_view::ensure_text_editor()
	{
		if (edit_text_ || !context_)
			return;
		edit_text_ = vgui_widget_create(context_, VGUI_EDIT, "");
		if (!edit_text_)
			return;
		vgui_widget_set_id(edit_text_, "table_view.cell_text");
		vgui_widget_set_size(edit_text_, 160, 28);
		vgui_widget_set_font_size(edit_text_, 12);
		// 单元格文本编辑支持多行：Enter 插入换行，Ctrl+Enter 提交（见 vgui_edit_key）。
		vgui_edit_set_multiline(edit_text_, 1);
		vgui_widget_on_event(edit_text_, &table_view::on_text_event, this);
	}

	void table_view::ensure_number_editor()
	{
		if (edit_number_ || !context_)
			return;
		edit_number_panel_ = vgui_widget_create(context_, VGUI_PANEL, nullptr);
		if (!edit_number_panel_)
			return;
		vgui_widget_set_id(edit_number_panel_, "table_view.number_popup");
		vgui_widget_set_layout(edit_number_panel_, VGUI_LAYOUT_ROW);
		vgui_widget_set_padding(edit_number_panel_, 4, 2, 4, 2);
		vgui_widget_set_size(edit_number_panel_, 180, 30);
		edit_number_ = std::make_unique<spinbox>();
		edit_number_->set_id("table_view.cell_number");
		/* Cell popups keep the table's compact 24px chrome. */
		edit_number_->set_font_size(13.0f);
		edit_number_->build(edit_number_panel_, "");
		if (!edit_number_->widget())
		{
			edit_number_.reset();
			return;
		}
		vgui_widget_set_grow(edit_number_->widget(), 1.0f);
		vgui_widget_set_size(edit_number_->widget(), 0, 24);
		edit_number_->set_buttons_visible(false);
		edit_number_->set_on_commit([this](double) {
			if (commit_current_edit())
				finish_edit_session(false);
		});
	}

	void table_view::ensure_vector_editor(int dimension)
	{
		if (!context_)
			return;
		const int slot = std::clamp(dimension, 2, 4) - 2;
		if (edit_vectors_[slot])
			return;
		vgui_widget* panel = vgui_widget_create(context_, VGUI_PANEL, nullptr);
		if (!panel)
			return;
		vgui_widget_set_id(panel, "table_view.vector_popup");
		vgui_widget_set_layout(panel, VGUI_LAYOUT_ROW);
		vgui_widget_set_padding(panel, 4, 2, 4, 2);
		vgui_widget_set_size(panel, 330, 30);
		auto editor = std::make_unique<vector_editor>();
		editor->set_id("table_view.cell_vector");
		editor->build(panel, std::clamp(dimension, 2, 4));
		if (!editor->widget())
			return;
		vgui_widget_set_grow(editor->widget(), 1.0f);
		vgui_widget_set_align_self(editor->widget(), VGUI_ALIGN_STRETCH);
		editor->set_on_commit([this](const vector_editor::vector_value&) {
			if (commit_current_edit())
				finish_edit_session(false);
		});
		edit_vectors_[slot] = std::move(editor);
		edit_vector_panels_[slot] = panel;
	}

	void table_view::ensure_bool_editor()
	{
		if (edit_bool_ || !context_)
			return;
		edit_bool_ = vgui_widget_create(context_, VGUI_CHECKBOX, "false");
		if (!edit_bool_)
			return;
		vgui_widget_set_id(edit_bool_, "table_view.cell_bool");
		vgui_widget_set_size(edit_bool_, 130, 30);
		vgui_widget_on_value(edit_bool_, &table_view::on_bool_value, this);
	}

	void table_view::ensure_color_editor()
	{
		if (edit_color_ || !context_)
			return;
		edit_color_ = std::make_unique<color_picker>();
		edit_color_->set_id("table_view.color_picker");
		edit_color_->build(context_);
		if (!edit_color_->widget())
		{
			edit_color_.reset();
			return;
		}
		static const char* const kPresets[] = {
			"#FFFFFF", "#000000", "#FF0000", "#00FF00",
			"#0000FF", "#FFFF00", "#00FFFF", "#FF00FF"
		};
		std::vector<std::string> presets;
		for (const char* preset : kPresets)
			presets.push_back(preset);
		edit_color_->set_presets(presets);
		edit_color_->set_on_change([this](const std::string& hex) {
			set_edit_preview(hex);
		});
		edit_color_->set_on_commit([this](const std::string& hex) {
			set_edit_preview(hex);
		});
	}

	void table_view::ensure_curve_editor()
	{
		if (edit_curve_ || !context_)
			return;
		edit_curve_ = std::make_unique<curve_editor>();
		edit_curve_->set_id("table_view.curve_editor");
		edit_curve_->build(context_);
		if (!edit_curve_->widget())
		{
			edit_curve_.reset();
			return;
		}
		edit_curve_->set_on_change([this](const curve_value& value) {
			set_edit_preview(curve_editor::format_value(value));
		});
		edit_curve_->set_on_commit([this](const curve_value& value) {
			set_edit_preview(curve_editor::format_value(value));
		});
	}

	void table_view::ensure_gradient_editor()
	{
		if (edit_gradient_ || !context_)
			return;
		edit_gradient_ = std::make_unique<gradient_editor>();
		edit_gradient_->set_id("table_view.gradient_editor");
		edit_gradient_->build(context_);
		if (!edit_gradient_->widget())
		{
			edit_gradient_.reset();
			return;
		}
		edit_gradient_->set_on_change([this](const gradient_value& value) {
			set_edit_preview(gradient_editor::format_value(value));
		});
		edit_gradient_->set_on_commit([this](const gradient_value& value) {
			set_edit_preview(gradient_editor::format_value(value));
		});
	}

	void table_view::ensure_enum_menu()
	{
		if (edit_menu_ || !context_)
			return;
		edit_menu_ = vgui_widget_create(context_, VGUI_MENU, nullptr);
		if (!edit_menu_)
			return;
		vgui_widget_set_id(edit_menu_, "table_view.enum_menu");
		vgui_menu_on_activate(edit_menu_, &table_view::on_enum_activate, this);
		vgui_menu_on_close(edit_menu_, &table_view::on_enum_close, this);
	}

	void table_view::on_popup_close(void* user, int reason)
	{
		auto* self = static_cast<table_view*>(user);
		if (!self)
			return;
		if (self->editing_ && !self->finishing_edit_)
			self->finish_edit_session(reason != VGUI_POPUP_CLOSE_ESCAPE);
		if (self->context_)
			vgui_popup_on_close(self->context_, nullptr, nullptr);
	}

	void table_view::on_text_event(vgui_widget* widget, const vgui_event* event,
		void* user)
	{
		auto* self = static_cast<table_view*>(user);
		if (!self || !event || event->type != VGUI_EVENT_SUBMIT)
			return;
		if (widget != self->edit_text_ || !self->editing_)
			return;
		if (self->commit_current_edit())
			self->finish_edit_session(false);
	}

	void table_view::on_bool_value(vgui_widget* widget, float value, void* user)
	{
		auto* self = static_cast<table_view*>(user);
		if (!self || widget != self->edit_bool_ || !self->editing_)
			return;
		vgui_widget_set_checked(self->edit_bool_, value >= 0.5f ? 1 : 0);
		if (self->commit_current_edit())
			self->finish_edit_session(false);
	}

	void table_view::on_enum_activate(vgui_widget* menu, vgui_item_id item,
		void* user)
	{
		auto* self = static_cast<table_view*>(user);
		if (!self || menu != self->edit_menu_ || !self->editing_)
			return;
		auto found = self->edit_menu_values_.find(item);
		if (found == self->edit_menu_values_.end())
			return;
		const std::string value = found->second;
		const property_desc* desc = self->editor_desc(self->edit_cell_.column);
		property_value_result normalized;
		if (desc)
			normalized = property_normalize_value(*desc, value);
		else
		{
			normalized.ok = true;
			normalized.value = value;
		}
		if (!normalized.ok)
			return;
		if (self->apply_cell_value(self->edit_cell_, normalized.value, true))
		{
			self->push_cell_command(self->edit_cell_, self->edit_original_,
				normalized.value);
			self->edit_original_ = normalized.value;
		}
		self->finish_edit_session(false);
	}

	void table_view::on_enum_close(vgui_widget* menu, void* user)
	{
		auto* self = static_cast<table_view*>(user);
		if (!self || menu != self->edit_menu_ || !self->editing_)
			return;
		self->finish_edit_session(false);
	}

	/* --------------------------------------------------------------------- */
	/* Value application / commands                                          */
	/* --------------------------------------------------------------------- */

	const table_column* table_view::column_at_index(int index) const
	{
		if (index < 0 || index >= (int)columns_.size())
			return nullptr;
		return &columns_[(std::size_t)index];
	}

	const property_desc* table_view::editor_desc(int column) const
	{
		const table_column* item = column_at_index(column);
		return item ? &item->editor : nullptr;
	}

	std::string table_view::cell_text(std::size_t source_row, int column) const
	{
		const table_column* item = column_at_index(column);
		if (!item || source_row >= row_count_ || !source_.cell_text)
			return {};
		return source_.cell_text(source_row, item->id);
	}

	bool table_view::apply_cell_value(const table_cell& cell,
		const std::string& value, bool notify)
	{
		const table_column* column = column_at_index(cell.column);
		if (!column || cell.row >= row_count_)
			return false;
		bool ok = false;
		if (column->set_value)
			ok = column->set_value(cell.row, value);
		else if (edit_handler_)
			ok = edit_handler_(cell, value);
		else
			return false;
		if (!ok)
			return false;
		refresh_row(cell.row);
		if (notify)
			notify_edit(cell, value);
		return true;
	}

	void table_view::notify_edit(const table_cell& cell, const std::string& value)
	{
		if (edit_listener_)
			edit_listener_(cell, value);
	}

	/* --------------------------------------------------------------------- */
	/* Clipboard (TSV)                                                       */
	/* --------------------------------------------------------------------- */

	void table_view::set_clipboard_handlers(clipboard_get_fn get,
		clipboard_set_fn set)
	{
		clipboard_get_ = std::move(get);
		clipboard_set_ = std::move(set);
	}

	void table_view::set_clipboard_image_getter(clipboard_image_get_fn get)
	{
		clipboard_image_get_ = std::move(get);
	}

	bool table_view::paste_images_from_clipboard()
	{
		if (!clipboard_image_get_ || !drawing_request_listener_)
			return false;
		const std::vector<std::string> files = clipboard_image_get_();
		if (files.empty()) return false;

		table_drawing_request request;
		request.kind = table_drawing_request_kind::insert;
		request.files = files;
		request.source = "paste";
		/* Anchor at the current selection's top-left cell when available. */
		const std::vector<std::size_t> selected_rows =
			selected_rows_display_order();
		if (!selected_rows.empty())
			request.anchor = { selected_rows.front(),
				selection_.first_column() };
		request.drawing.anchor_from = request.anchor;
		request.drawing.anchor_to = request.anchor;
		request.drawing.width = 96.0f;
		request.drawing.height = 64.0f;
		request.drawing.sizing = table_drawing_sizing::move_only;
		request.drawing.fit = table_image_fit::contain;
		return emit_drawing_request(request);
	}

	static std::string tsv_escape(const std::string& value)
	{
		if (value.find_first_of("\t\n\r\"") == std::string::npos)
			return value;
		std::string out;
		out.reserve(value.size() + 2);
		out.push_back('"');
		for (char c : value)
		{
			if (c == '"')
				out.push_back('"');
			out.push_back(c);
		}
		out.push_back('"');
		return out;
	}

	std::vector<std::vector<std::string>> table_view::parse_tsv(
		const std::string& text)
	{
		std::vector<std::vector<std::string>> rows;
		std::vector<std::string> current;
		std::string field;
		bool quoted = false;
		for (std::size_t i = 0; i < text.size(); ++i)
		{
			const char c = text[i];
			if (quoted)
			{
				if (c == '"')
				{
					if (i + 1 < text.size() && text[i + 1] == '"')
					{
						field.push_back('"');
						++i;
					}
					else
						quoted = false;
				}
				else
					field.push_back(c);
				continue;
			}
			if (c == '"' && field.empty())
			{
				quoted = true;
			}
			else if (c == '\t')
			{
				current.push_back(std::move(field));
				field.clear();
			}
			else if (c == '\n')
			{
				if (!field.empty() || !current.empty())
					current.push_back(std::move(field));
				field.clear();
				rows.push_back(std::move(current));
				current.clear();
			}
			else if (c != '\r')
			{
				field.push_back(c);
			}
		}
		if (!field.empty() || !current.empty())
		{
			current.push_back(std::move(field));
			rows.push_back(std::move(current));
		}
		return rows;
	}

	std::string table_view::copy_selection() const
	{
		if (!selection_.valid())
			return {};
		const std::vector<std::size_t> ordered = selected_rows_display_order();
		std::string out;
		for (std::size_t r = 0; r < ordered.size(); ++r)
		{
			if (r)
				out.push_back('\n');
			for (int col = selection_.first_column();
				col <= selection_.last_column(); ++col)
			{
				if (col > selection_.first_column())
					out.push_back('\t');
				out += tsv_escape(cell_text(ordered[r], col));
			}
		}
		return out;
	}

	std::string table_view::copy_selection_to_clipboard()
	{
		const std::string tsv = copy_selection();
		if (clipboard_set_)
			clipboard_set_(tsv);
		return tsv;
	}

	bool table_view::cut_selection()
	{
		if (!selection_.valid() || !commands_)
			return false;
		const std::string tsv = copy_selection_to_clipboard();
		/* Clear every editable cell in the selection as one undo record. */
		commands_->begin_transaction("Cut cells");
		bool any = false;
		for (std::size_t row : selected_rows_display_order())
		{
			for (int col = selection_.first_column();
				col <= selection_.last_column(); ++col)
			{
				const table_column* column = column_at_index(col);
				if (!column || !column->editable)
					continue;
				const table_cell cell{ row, col };
				const std::string old_value = cell_text(row, col);
				if (old_value.empty())
					continue;
				const property_desc* desc = editor_desc(col);
				property_value_result normalized;
				if (desc)
					normalized = property_normalize_value(*desc, "");
				else
				{
					normalized.ok = true;
					normalized.value.clear();
				}
				if (!normalized.ok || normalized.value == old_value)
					continue;
				if (apply_cell_value(cell, normalized.value, false))
				{
					push_cell_command(cell, old_value, normalized.value);
					any = true;
				}
			}
		}
		if (any)
			commands_->commit_transaction();
		else
			commands_->rollback_transaction();
		return any;
	}

	bool table_view::paste_text(const std::string& tsv, std::string* error)
	{
		if (!selection_.valid() || !commands_)
		{
			if (error)
				*error = "no selection or command stack";
			return false;
		}
		const auto grid = parse_tsv(tsv);
		if (grid.empty())
		{
			if (error)
				*error = "empty clipboard data";
			return false;
		}
		/* Anchor at the selection's top-left in display order. */
		const std::vector<std::size_t> ordered = selected_rows_display_order();
		const int anchor_col = selection_.first_column();
		const std::size_t max_cols = grid.front().size();
		if (anchor_col + (int)max_cols > (int)columns_.size())
		{
			if (error)
				*error = "paste out of column range";
			return false;
		}
		if (grid.size() > ordered.size())
		{
			if (error)
				*error = "paste out of row range";
			return false;
		}
		commands_->begin_transaction("Paste cells");
		bool any = false;
		for (std::size_t r = 0; r < grid.size(); ++r)
		{
			const std::size_t source_row = ordered[r];
			for (std::size_t c = 0; c < grid[r].size(); ++c)
			{
				const int col = anchor_col + (int)c;
				const table_column* column = column_at_index(col);
				if (!column || !column->editable)
					continue;
				const table_cell cell{ source_row, col };
				const std::string old_value = cell_text(source_row, col);
				const property_desc* desc = editor_desc(col);
				property_value_result normalized;
				if (desc)
					normalized = property_normalize_value(*desc, grid[r][c]);
				else
				{
					normalized.ok = true;
					normalized.value = grid[r][c];
				}
				if (!normalized.ok || normalized.value == old_value)
					continue;
				if (apply_cell_value(cell, normalized.value, false))
				{
					push_cell_command(cell, old_value, normalized.value);
					any = true;
				}
			}
		}
		if (any)
		{
			commands_->commit_transaction();
			if (error)
				error->clear();
			return true;
		}
		commands_->rollback_transaction();
		if (error)
			*error = "no cell accepted the pasted data";
		return false;
	}

	void table_view::push_cell_command(const table_cell& cell,
		const std::string& old_value, const std::string& new_value)
	{
		if (!commands_ || old_value == new_value)
			return;
		const table_column* column = column_at_index(cell.column);
		const std::string label = column
			? (column->label.empty() ? column->id : column->label)
			: std::string("cell");
		const std::string column_id = column ? column->id : std::string();
		const object_id row_id = row_id_at(cell.row);
		auto applied = [this, cell, row_id, column_id](const std::string& value) {
			table_cell target = cell;
			if (row_id != invalid_object)
			{
				std::size_t row = 0;
				if (!find_row_id(row_id, row))
					return;
				target.row = row;
			}
			if (!column_id.empty())
			{
				target.column = -1;
				for (std::size_t i = 0; i < columns_.size(); ++i)
				{
					if (columns_[i].id == column_id)
					{
						target.column = (int)i;
						break;
					}
				}
				if (target.column < 0)
					return;
			}
			(void)apply_cell_value(target, value, true);
		};
		commands_->push(std::make_unique<function_command>("Set " + label,
			[applied, new_value]() { applied(new_value); },
			[applied, old_value]() { applied(old_value); }));
	}

	object_id table_view::row_id_at(std::size_t source_row) const
	{
		if (source_row >= row_count_ || !source_.row_id)
			return invalid_object;
		return source_.row_id(source_row);
	}

	bool table_view::find_row_id(object_id id, std::size_t& out) const
	{
		if (id == invalid_object || !source_.row_id)
			return false;
		for (std::size_t row = 0; row < row_count_; ++row)
		{
			if (source_.row_id(row) == id)
			{
				out = row;
				return true;
			}
		}
		return false;
	}

	/* --------------------------------------------------------------------- */
	/* Persistence                                                           */
	/* --------------------------------------------------------------------- */

	table_state table_view::capture_state() const
	{
		table_state state;
		state.column_widths.reserve(columns_.size());
		for (const table_column& column : columns_)
			state.column_widths.push_back(column.width);
		state.sort_column = sort_column_;
		state.sort_ascending = sort_ascending_;
		state.sorts = sort_specs_;
		state.filter_column = filter_column_;
		state.filter_text = filter_text_;
		state.frozen_rows = frozen_rows_;
		state.frozen_columns = frozen_columns_;
		return state;
	}

	bool table_view::apply_state(const table_state& state, std::string* error)
	{
		if (state.version < 1 || state.version > table_state::current_version)
		{
			if (error)
				*error = "unsupported table state version";
			return false;
		}
		for (float width : state.column_widths)
		{
			if (!std::isfinite(width) || width <= 0.0f)
			{
				if (error)
					*error = "invalid column width";
				return false;
			}
		}
		if (state.filter_column < -1 || (!state.filter_text.empty() &&
			state.filter_column >= (int)columns_.size()))
		{
			if (error)
				*error = "invalid filter column in table state";
			return false;
		}
		const std::size_t count = std::min(state.column_widths.size(),
			columns_.size());
		// 批量直接赋值（逐列 set_column_width 各自 clamp_scroll 全量扫描，
		// 大列数下是 O(n²)）；末尾已有统一 clamp_scroll。
		for (std::size_t i = 0; i < count; ++i)
			columns_[i].width = std::max(state.column_widths[i], columns_[i].min_width);
		if (count > 0)
			column_prefix_dirty_ = true;

		if (!state.sorts.empty())
		{
			/* Validate the full list before touching live state. */
			std::vector<bool> seen(columns_.size(), false);
			for (const table_sort_spec& spec : state.sorts)
			{
				if (spec.column < 0 || spec.column >= (int)columns_.size() ||
					!columns_[(std::size_t)spec.column].sortable ||
					seen[(std::size_t)spec.column])
				{
					if (error)
						*error = "invalid sort column in table state";
					return false;
				}
				seen[(std::size_t)spec.column] = true;
			}
			if (!set_sort_specs(state.sorts))
			{
				if (error)
					*error = "invalid sort spec in table state";
				return false;
			}
		}
		else if (state.sort_column < 0)
			clear_sort();
		else if (state.sort_column >= (int)columns_.size() ||
			!columns_[(std::size_t)state.sort_column].sortable)
			clear_sort();
		else
			set_sort(state.sort_column, state.sort_ascending);
		filter_column_ = state.filter_text.empty() ? -1 : state.filter_column;
		filter_text_ = state.filter_text;
		rebuild_display();
		set_frozen(state.frozen_rows, state.frozen_columns);
		clamp_scroll();

		if (error)
			error->clear();
		return true;
	}

	std::size_t table_view::last_render_cell_queries() const noexcept
	{
		return render_cell_queries_;
	}

	std::size_t table_view::last_render_cell_image_queries() const noexcept
	{
		return render_cell_image_queries_;
	}

	/* --------------------------------------------------------------------- */
	/* Drawing                                                               */
	/* --------------------------------------------------------------------- */

	void table_view::on_draw(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
		float abs_x, float abs_y, float abs_w, float abs_h, float delta_time,
		void* user)
	{
		(void)delta_time;
		auto* self = static_cast<table_view*>(user);
		if (!self || !widget || !cb || !vg)
			return;
		const float scale = self->ui_scale();
		self->draw(cb, vg, widget, abs_x + kBorderInset * scale,
			abs_y + kBorderInset * scale, abs_w - kBorderInset * 2.0f * scale,
			abs_h - kBorderInset * 2.0f * scale);
	}

	void table_view::draw(ovg_ctx_cb* cb, rvg_t* vg, vgui_widget* widget,
		float x, float y, float width, float height)
	{
		if (width <= 0.0f || height <= 0.0f)
			return;
		(void)x;
		(void)y;
		const layout_metrics m = metrics();
		if (m.width <= 0.0f || m.height <= 0.0f)
			return;

		vgui_theme theme = {};
		if (context_)
			vgui_context_get_theme(context_, &theme);

		const vgui_color background = theme.list_bg ? theme.list_bg :
			(theme.panel_bg ? theme.panel_bg : 0xFF1B1E24u);
		const vgui_color border = theme.list_border ? theme.list_border :
			(theme.panel_border ? theme.panel_border : 0xFF2E3440u);
		ovg_tools::fill_rect(cb, vg, m.x, m.y, m.width, m.height,
			to_ovg(background));

		render_cell_queries_ = 0;
		render_cell_image_queries_ = 0;
		draw_header(cb, vg, widget, m);
		draw_body(cb, vg, widget, m);
		draw_drawings(cb, vg, widget, m);
		draw_scrollbars(cb, vg, m);
		/* Paint the frame after the header, body and tracks so their fills
		 * cannot cover its inner edge. */
		ovg_tools::stroke_rect(cb, vg, m.x, m.y, m.width, m.height,
			to_ovg(border), 1.0f);
	}

	void table_view::draw_header(ovg_ctx_cb* cb, rvg_t* vg,
		vgui_widget* widget, const layout_metrics& m)
	{
		vgui_theme theme = {};
		if (context_)
			vgui_context_get_theme(context_, &theme);
		const vgui_color header_bg = theme.button_bg ? theme.button_bg
			: 0xFF232831u;
		const vgui_color border = theme.list_border ? theme.list_border :
			(theme.panel_border ? theme.panel_border : 0xFF2E3440u);
		const vgui_color text_color = theme.text ? theme.text : 0xFFD8DEE9u;
		const vgui_color accent = theme.accent ? theme.accent : 0xFF409EFFu;
		/* Column separators follow the text color so they stay visible in
		 * both light and dark themes (the raw border color is too close to
		 * the header background). */
		const uint32_t header_sep = to_ovg(with_alpha(text_color, 0x55));

		ovg_tools::fill_rect(cb, vg, m.x, m.header_y,
			m.width, m.header_height, to_ovg(header_bg));
		ovg_tools::line(cb, vg, m.x, m.header_y + m.header_height - 0.5f,
			m.x + m.width, m.header_y + m.header_height - 0.5f,
			to_ovg(border), 1.0f, VG_LINE_CAP_BUTT);
		if (m.row_header_width > 0.0f)
			ovg_tools::line(cb, vg, m.header_x, m.header_y,
				m.header_x, m.header_y + m.header_height, to_ovg(border),
				1.0f, VG_LINE_CAP_BUTT);

		const float scale = ui_scale();
		for (int pass = 0; pass < 2; ++pass)
		{
			const bool frozen_pass = pass == 1;
			const float clip_x = m.header_x +
				(frozen_pass ? 0.0f : m.frozen_width);
			const float clip_width = frozen_pass ? m.frozen_width
				: m.body_width - m.frozen_width;
			scoped_view_clip clip(cb, vg, clip_x, m.header_y, clip_width,
				m.header_height);
			if (!clip.visible())
				continue;
			for (std::size_t i = 0; i < columns_.size(); ++i)
			{
				if ((i < frozen_columns_) != frozen_pass)
					continue;
				const table_column& column = columns_[i];
				if (column.hidden)
					continue;
				const float column_width = column_width_px(i);
				const float column_x = m.header_x + column_screen_offset(i);
				if (column_x + column_width < clip_x)
					continue;
				if (column_x > clip_x + clip_width)
					break;

			/* Find this column in the sort priority list (mirror getters
			 * still expose sort_column_/sort_ascending_ for single sorts). */
			const table_sort_spec* sort_spec = nullptr;
			std::size_t sort_rank = 0;
			bool sorted = false;
			for (std::size_t s = 0; s < sort_specs_.size(); ++s)
			{
				if (sort_specs_[s].column == (int)i)
				{
					sort_spec = &sort_specs_[s];
					sort_rank = s;
					sorted = true;
					break;
				}
			}
			const bool multi_sort = sort_specs_.size() > 1;
			/* Reserve room for the sort arrow / priority badge only when one
			 * is actually drawn.  draw_cell_text already insets both sides by
			 * kCellPaddingX, so subtract padding here would double-count it
			 * and leave a large unused gap before the next column. */
			float arrow_space = 0.0f;
			if (sorted && sort_spec)
				arrow_space = multi_sort ? 30.0f * scale : 16.0f * scale;
			draw_cell_text(widget, cb, vg, column.label, column_x,
				m.header_y, column_width - arrow_space,
				m.header_height, text_color, table_alignment::left, true);
			if (sorted && sort_spec)
			{
				const float cx = column_x + column_width - 11.0f * scale;
				const float cy = m.header_y + m.header_height * 0.5f;
				ovg_tools::tri_glyph(cb, vg, cx, cy, 4.0f * scale,
					sort_spec->ascending ? 3 : 1, to_ovg(accent));
				if (multi_sort)
				{
					/* Priority badge to the left of the arrow. */
					const std::string rank = std::to_string(sort_rank + 1);
					draw_cell_text(widget, cb, vg, rank,
						column_x + column_width - 26.0f * scale,
						m.header_y, 12.0f * scale, m.header_height,
						accent, table_alignment::center);
				}
			}
			if (i + 1 < columns_.size())
			{
				ovg_tools::line(cb, vg, column_x + column_width,
					m.header_y, column_x + column_width,
					m.header_y + m.header_height, header_sep,
					1.0f, VG_LINE_CAP_BUTT);
			}
			}
		}
	}

	void table_view::draw_body(ovg_ctx_cb* cb, rvg_t* vg,
		vgui_widget* widget, const layout_metrics& m)
	{
		vgui_theme theme = {};
		if (context_)
			vgui_context_get_theme(context_, &theme);
		const vgui_color background = theme.list_bg ? theme.list_bg :
			(theme.panel_bg ? theme.panel_bg : 0xFF1B1E24u);
		const vgui_color border = theme.list_border ? theme.list_border :
			(theme.panel_border ? theme.panel_border : 0xFF2E3440u);
		const vgui_color row_text = theme.row_text ? theme.row_text :
			(theme.text ? theme.text : 0xFFD8DEE9u);
		const vgui_color row_hover = theme.row_hover ? theme.row_hover :
			(theme.button_hover ? theme.button_hover : 0xFF2C3440u);
		const vgui_color selection = theme.row_selected ? theme.row_selected
			: with_alpha(theme.accent ? theme.accent : 0xFF409EFFu, 0x55);
		const vgui_color selection_text = theme.row_selected_text
			? theme.row_selected_text : row_text;
		const vgui_color accent = theme.accent ? theme.accent : 0xFF409EFFu;
		const uint32_t grid_color = to_ovg(with_alpha(border, 0x55));
		const table_row_range visible = visible_row_range();
		const float scale = ui_scale();
		ensure_row_prefix();
		std::size_t frozen_visible_count = frozen_rows_;
		{
			const auto it = std::upper_bound(row_prefix_.begin(), row_prefix_.end(), m.frozen_height);
			std::size_t fitting = static_cast<std::size_t>(it - row_prefix_.begin());
			if (fitting > 0 && row_prefix_[fitting - 1] >= m.frozen_height) --fitting;
			frozen_visible_count = std::min(frozen_visible_count, fitting);
		}
		std::vector<std::size_t> visible_rows;
		visible_rows.reserve(frozen_visible_count + visible.count);
		for (std::size_t display = 0; display < frozen_visible_count; ++display)
			visible_rows.push_back(display);
		for (std::size_t i = 0; i < visible.count; ++i)
			visible_rows.push_back(visible.first + i);

		if (m.row_header_width > 0.0f)
		{
			scoped_view_clip gutter_clip(cb, vg, m.row_header_x, m.body_y,
				m.row_header_width, m.body_height);
			if (gutter_clip.visible())
			{
				const vgui_color gutter_bg = theme.button_bg ? theme.button_bg
					: 0xFF232831u;
				ovg_tools::fill_rect(cb, vg, m.row_header_x, m.body_y,
					m.row_header_width, m.body_height, to_ovg(gutter_bg));
				for (std::size_t display : visible_rows)
				{
					const std::size_t row = source_row_at(display);
					const float row_height = row_height_px_for_display(display);
					const float top = m.body_y +
						display_row_screen_offset(display);
					const bool frozen_row = display < frozen_rows_;
					const float clip_y = m.body_y +
						(frozen_row ? 0.0f : m.frozen_height);
					const float clip_height = frozen_row ? m.frozen_height
						: m.body_height - m.frozen_height;
					scoped_view_clip row_clip(cb, vg, m.row_header_x, clip_y,
						m.row_header_width, clip_height);
					if (!row_clip.visible() || top + row_height <= clip_y ||
						top >= clip_y + clip_height)
						continue;
					// 行头高亮覆盖整个选区行范围（Excel 式），不只是焦点行。
					const bool selected = selection_.valid() &&
						row >= selection_.first_row() && row <= selection_.last_row();
					const bool hovered = hover_row_ == row;
					if (selected)
						ovg_tools::fill_rect(cb, vg, m.row_header_x, top,
							m.row_header_width, row_height, to_ovg(selection));
					else if (hovered)
						ovg_tools::fill_rect(cb, vg, m.row_header_x, top,
							m.row_header_width, row_height,
							to_ovg(with_alpha(row_hover, 0x66)));
					// 行号为源行坐标（过滤/排序后保持 Excel 式断号），而非显示序号。
					const std::string label = std::to_string(row + 1);
					draw_cell_text(widget, cb, vg, label, m.row_header_x, top,
						m.row_header_width, row_height,
						selected ? selection_text : row_text,
						table_alignment::right, true);
				}
			}
		}

		if (m.body_width <= 0.0f || m.body_height <= 0.0f)
			return;

		ovg_tools::fill_rect(cb, vg, m.body_x, m.body_y, m.body_width,
			m.body_height, to_ovg(background));

		for (std::size_t display : visible_rows)
		{
			const std::size_t row = source_row_at(display);
			const float row_height = row_height_px_for_display(display);
			const float top = m.body_y + display_row_screen_offset(display);
			const bool frozen_row = display < frozen_rows_;
			const float row_clip_y = m.body_y +
				(frozen_row ? 0.0f : m.frozen_height);
			const float row_clip_height = frozen_row ? m.frozen_height
				: m.body_height - m.frozen_height;
			scoped_view_clip row_clip(cb, vg, m.body_x, row_clip_y,
				m.body_width, row_clip_height);
			if (!row_clip.visible() || top + row_height <= row_clip_y ||
				top >= row_clip_y + row_clip_height)
				continue;
			/* 文本溢出先收集、两遍绘制后再统一上层画出，避免邻格底色/边框盖住溢出字。 */
			struct overflow_text
			{
				std::string text;
				float x = 0.0f, y = 0.0f, width = 0.0f, height = 0.0f;
				vgui_color color = 0;
				table_alignment alignment = table_alignment::left;
				bool frozen = false;
				int font_weight = 0, font_slant = 0;
				float font_size = 0.0f;
				bool underline = false;
				vgui_color background = 0;
			};
			std::vector<overflow_text> overflows;
			const bool selected_row = selected_.valid() &&
				selected_.row == row;
			const bool hovered_row = hover_row_ == row && hover_column_ >= 0;
			/* A multi-cell range paints per-cell fills instead of a full row. */
			const bool range_mode = selection_.valid() &&
				(selection_.anchor != selection_.focus);

			if (selected_row && !range_mode)
				ovg_tools::fill_rect(cb, vg, m.body_x, top, m.body_width,
					row_height, to_ovg(selection));
			else if (!range_mode && hovered_row)
				ovg_tools::fill_rect(cb, vg, m.body_x, top, m.body_width,
					row_height, to_ovg(with_alpha(row_hover, 0x66)));
			else if (display % 2 == 1)
				ovg_tools::fill_rect(cb, vg, m.body_x, top, m.body_width,
					row_height, to_ovg(with_alpha(border, 0x12)));

			if (selected_row && selected_.column >= 0 &&
				selected_.column < (int)columns_.size())
			{
				const std::size_t selected_column =
					(std::size_t)selected_.column;
				const bool frozen_column = selected_column < frozen_columns_;
				const float clip_x = m.body_x +
					(frozen_column ? 0.0f : m.frozen_width);
				const float clip_width = frozen_column ? m.frozen_width
					: m.body_width - m.frozen_width;
				scoped_view_clip selected_clip(cb, vg, clip_x, row_clip_y,
					clip_width, row_clip_height);
				const float sx = m.body_x + column_screen_offset(selected_column);
				const float sw = column_width_px((std::size_t)selected_.column);
				if (selected_clip.visible())
					ovg_tools::stroke_rect(cb, vg, sx, top, sw, row_height,
						to_ovg(accent), 1.0f);
			}

			for (int pass = 0; pass < 2; ++pass)
			{
				const bool frozen_pass = pass == 1;
				const float column_clip_x = m.body_x +
					(frozen_pass ? 0.0f : m.frozen_width);
				const float column_clip_width = frozen_pass ? m.frozen_width
					: m.body_width - m.frozen_width;
				scoped_view_clip column_clip(cb, vg, column_clip_x,
					row_clip_y, column_clip_width, row_clip_height);
				if (!column_clip.visible())
					continue;
				for (std::size_t column_index = 0;
					column_index < columns_.size(); ++column_index)
				{
				if ((column_index < frozen_columns_) != frozen_pass)
					continue;
				const table_column& column = columns_[column_index];
				if (column.hidden)
					continue;
				const float column_width = column_width_px(column_index);
				const float cell_x = m.body_x +
					column_screen_offset(column_index);
				if (cell_x + column_width <= column_clip_x)
					continue;
				if (cell_x >= column_clip_x + column_clip_width)
					break; // 本 pass 列的画面偏移单调递增，越界即可停

				std::string text;
				const bool is_edit_cell = editing_ &&
					edit_cell_.row == row &&
					edit_cell_.column == (int)column_index;
				if (is_edit_cell && edit_preview_active_ &&
					(column.editor.type == property_type::color ||
						column.editor.type == property_type::curve ||
						column.editor.type == property_type::gradient))
					text = edit_preview_value_;
				else
					text = cell_text(row, (int)column_index);
				++render_cell_queries_;

				const bool in_range = range_mode &&
					selection_contains_row(row) &&
					(int)column_index >= selection_.first_column() &&
					(int)column_index <= selection_.last_column();
				vgui_color cell_text_color = (selected_row || in_range)
					? selection_text : row_text;
				vgui_color cell_bg = 0;
				if (in_range)
				{
					ovg_tools::fill_rect(cb, vg, cell_x, top, column_width,
						row_height, to_ovg(selection));
				}
				table_cell_style style;
				if (source_.cell_style)
				{
					style = source_.cell_style(row, column.id);
					if (style.background)
						cell_bg = style.background;
					if (style.text_color)
						cell_text_color = style.text_color;
				}
				if (cell_bg)
					ovg_tools::fill_rect(cb, vg, cell_x, top, column_width,
						row_height, to_ovg(cell_bg));

				/* Cell borders (solid widths by style code, dashed segmented). */
				{
					const vgui_color border_color = to_ovg(border);
					auto draw_edge = [&](float x0, float y0, float x1, float y1, std::uint8_t code) {
						if (code == 0)
							return;
						const float lw = (code == 2 ? 2.0f : code == 3 ? 3.0f : 1.0f) * scale;
						if (code == 4)
						{
							const float dx = x1 - x0, dy = y1 - y0;
							const float len = std::sqrt(dx * dx + dy * dy);
							if (len <= 0.0f)
								return;
							const float ux = dx / len, uy = dy / len;
							for (float d = 0.0f; d < len; d += 10.0f * scale)
							{
								const float e = std::min(len, d + 6.0f * scale);
								ovg_tools::line(cb, vg, x0 + ux * d, y0 + uy * d,
									x0 + ux * e, y0 + uy * e, border_color, lw, VG_LINE_CAP_BUTT);
							}
							return;
						}
						ovg_tools::line(cb, vg, x0, y0, x1, y1, border_color, lw, VG_LINE_CAP_BUTT);
					};
					const float bx0 = cell_x, bx1 = cell_x + column_width;
					const float by0 = top, by1 = top + row_height;
					draw_edge(bx0, by0 + 0.5f * scale, bx1, by0 + 0.5f * scale, style.border[0]);
					draw_edge(bx0, by1 - 0.5f * scale, bx1, by1 - 0.5f * scale, style.border[1]);
					draw_edge(bx0 + 0.5f * scale, by0, bx0 + 0.5f * scale, by1, style.border[2]);
					draw_edge(bx1 - 0.5f * scale, by0, bx1 - 0.5f * scale, by1, style.border[3]);
				}

				/* In-cell sparklines draw under text (and under in-cell images). */
				if (source_.cell_sparkline && !is_edit_cell)
				{
					const table_sparkline spark = source_.cell_sparkline(row, column.id);
					if (spark.valid)
						draw_sparkline(widget, cb, vg, spark, cell_x, top,
							column_width, row_height, accent);
				}

				/* In-cell images take priority over text: when the host returns
				 * a texture for this cell the image is the cell's content, just
				 * like Excel's "Place in Cell" pictures. */
				table_cell_image image;
				if (source_.cell_image)
				{
					image = source_.cell_image(row, column.id);
					++render_cell_image_queries_;
				}
				if (image.texture)
				{
					draw_cell_image(widget, cb, vg, image, cell_x, top,
						column_width, row_height);
					continue;
				}

				const property_type type = column.editor.type;
				if (type == property_type::color)
				{
					vgui_color color = 0;
					if (parse_hex_color(text, color))
					{
						const float swatch = std::max(8.0f * scale,
							std::min(14.0f * scale, row_height - 8.0f * scale));
						const float sy = top + (row_height - swatch) * 0.5f;
						ovg_tools::fill_round_rect(cb, vg,
							cell_x + kCellPaddingX * scale, sy, swatch, swatch,
							2.0f * scale, to_ovg(color));
						ovg_tools::stroke_round_rect_frame(cb, vg,
							cell_x + kCellPaddingX * scale, sy, swatch, swatch,
							2.0f * scale, to_ovg(with_alpha(border, 0xCC)), 1.0f);
						draw_cell_text(widget, cb, vg, text,
							cell_x + kCellPaddingX * scale + swatch + 4.0f * scale,
							top,
							column_width - swatch - 4.0f * scale, row_height,
							cell_text_color, column.alignment);
						continue;
					}
				}
				else if (type == property_type::curve)
				{
					curve_value value;
					if (curve_editor::parse_value(text, value))
					{
						curve_editor::draw_preview(cb, vg,
							cell_x + 2.0f * scale, top + 3.0f * scale,
							std::max(1.0f, column_width - 4.0f * scale),
							std::max(1.0f, row_height - 6.0f * scale), value,
							false, scale);
						continue;
					}
				}
				else if (type == property_type::gradient)
				{
					gradient_value value;
					if (gradient_editor::parse_value(text, value))
					{
						gradient_editor::draw_preview(cb, vg,
							cell_x + 2.0f * scale, top + 3.0f * scale,
							std::max(1.0f, column_width - 4.0f * scale),
							std::max(1.0f, row_height - 6.0f * scale), value,
							false, scale);
						continue;
					}
				}

				const table_alignment effective_alignment =
					style.align_h >= 0 ? static_cast<table_alignment>(style.align_h)
						: column.alignment;
				const bool filter_hit = !filter_text_.empty() &&
					!is_edit_cell && (filter_column_ < 0 ||
						filter_column_ == (int)column_index);
				/* 合并锚点：文本与底色按合并跨度在上层统一绘制（冻结边界不跨越）。 */
				if (!filter_hit && !is_edit_cell && !text.empty() && source_.cell_span_for)
				{
					const table_source::cell_span span = cell_span_at(row, (int)column_index);
					if (span.columns > 1 || span.rows > 1)
					{
						float span_width = column_width;
						for (int n = 1; n < span.columns; ++n)
						{
							const std::size_t next = column_index + (std::size_t)n;
							if (next >= columns_.size())
								break;
							if (frozen_pass && next >= frozen_columns_)
								break;
							span_width += column_width_px(next);
						}
						float span_height = row_height;
						if (span.rows > 1)
						{
							for (std::size_t d = display + 1; d < display_row_count(); ++d)
							{
								if (source_row_at(d) >= row + (std::size_t)span.rows)
									break;
								span_height += row_height_px_for_display(d);
							}
						}
						overflows.push_back({ text, cell_x, top, span_width,
							span_height, cell_text_color, effective_alignment,
							frozen_pass, style.bold ? 700 : 0, style.italic ? 2 : 0,
							style.font_size, style.underline, cell_bg });
						continue;
					}
				}
				/* 文本溢出：左对齐文本放不下本格且右侧连续邻格为空时，
				 * 按可用宽度跨格绘制（冻结窗格边界不跨越）。 */
				bool want_overflow = false;
				float spill_width = column_width;
				if (!filter_hit && !is_edit_cell && !text.empty() &&
					effective_alignment == table_alignment::left &&
					cell_can_overflow_text(row, (int)column_index))
				{
					const float padding = kCellPaddingX * scale;
					const float avail = std::max(1.0f, column_width - padding * 2.0f);
					float widest = 0.0f;
					std::size_t begin = 0;
					for (;;)
					{
						const std::size_t at = text.find('\n', begin);
						std::string line = text.substr(begin,
							at == std::string::npos ? std::string::npos : at - begin);
						if (!line.empty() && line.back() == '\r')
							line.pop_back();
						const float w = style.bold || style.italic || style.font_size > 0.0f
							? vgui_widget_measure_text_styled(widget, line.c_str(),
								style.font_size, style.bold ? 700 : 0,
								style.italic ? 2 : 0)
							: vgui_widget_measure_text(widget, line.c_str());
						widest = std::max(widest, w);
						if (at == std::string::npos)
							break;
						begin = at + 1;
					}
					if (widest > avail)
					{
						const float limit_x = column_clip_x + column_clip_width;
						for (std::size_t next = column_index + 1;
							next < columns_.size(); ++next)
						{
							if (frozen_pass && next >= frozen_columns_)
								break;
							const table_column& next_column = columns_[next];
							bool empty = cell_is_empty(row, (int)next);
							if (empty && source_.cell_image)
							{
								table_cell_image next_image = source_.cell_image(row, next_column.id);
								++render_cell_image_queries_;
								if (next_image.texture)
									empty = false;
							}
							if (!empty)
								break;
							spill_width += column_width_px(next);
							if (cell_x + spill_width >= limit_x ||
								widest <= std::max(1.0f, spill_width - padding * 2.0f))
								break;
						}
						want_overflow = spill_width > column_width + 0.5f;
					}
				}
				if (want_overflow)
				{
					overflows.push_back({ text, cell_x, top, spill_width,
						row_height, cell_text_color, effective_alignment,
						frozen_pass, style.bold ? 700 : 0, style.italic ? 2 : 0,
						style.font_size, style.underline });
					continue;
				}
				if (filter_hit)
					draw_filter_match(widget, cb, vg, text, filter_text_,
						cell_x, top, column_width, row_height,
						column.alignment, accent);
				draw_cell_text(widget, cb, vg, text, cell_x, top,
					column_width, row_height, cell_text_color,
					effective_alignment,
					false,
					style.bold ? 700 : 0,
					style.italic ? 2 : 0,
					style.font_size,
					style.underline);
				}
			}

			for (int pass = 0; pass < 2; ++pass)
			{
				const bool frozen_pass = pass == 1;
				const float clip_x = m.body_x + (frozen_pass ? 0.0f : m.frozen_width);
				const float clip_width = frozen_pass ? m.frozen_width
					: m.body_width - m.frozen_width;
				scoped_view_clip overflow_clip(cb, vg, clip_x, row_clip_y,
					clip_width, row_clip_height);
				if (!overflow_clip.visible())
					continue;
				for (const overflow_text& item : overflows)
				{
					if (item.frozen != frozen_pass)
						continue;
					if (item.background)
						ovg_tools::fill_rect(cb, vg, item.x, item.y, item.width,
							item.height, to_ovg(item.background));
					draw_cell_text(widget, cb, vg, item.text, item.x, item.y,
						item.width, item.height, item.color, item.alignment,
						false, item.font_weight, item.font_slant,
						item.font_size, item.underline);
				}
			}

			ovg_tools::line(cb, vg, m.body_x, top + row_height - 0.5f,
				m.body_x + m.body_width, top + row_height - 0.5f, grid_color,
				1.0f, VG_LINE_CAP_BUTT);
		}

		/* Column separators are kept faint so alternating rows remain the
		 * dominant rhythm. */
		for (std::size_t i = 0; i + 1 < columns_.size(); ++i)
		{
			const float sx = m.body_x + column_screen_offset(i) +
				column_width_px(i);
			if (sx <= m.body_x || sx >= m.body_x + m.body_width)
				continue;
			const bool freeze_boundary = i + 1 == frozen_columns_;
			const float line_y = m.body_y +
				(freeze_boundary || i + 1 < frozen_columns_
					? 0.0f : m.frozen_height);
			const float line_height = freeze_boundary
				? m.body_height : m.body_height - m.frozen_height;
			ovg_tools::line(cb, vg, sx, line_y, sx,
				line_y + line_height, grid_color, 1.0f,
				VG_LINE_CAP_BUTT);
		}
		if (frozen_columns_ > 0 && m.frozen_width > 0.0f)
			ovg_tools::line(cb, vg, m.body_x + m.frozen_width, m.body_y,
				m.body_x + m.frozen_width, m.body_y + m.body_height,
				to_ovg(border), 1.5f, VG_LINE_CAP_BUTT);
		if (frozen_rows_ > 0 && m.frozen_height > 0.0f)
			ovg_tools::line(cb, vg, m.body_x, m.body_y + m.frozen_height,
				m.body_x + m.body_width, m.body_y + m.frozen_height,
				to_ovg(border), 1.5f, VG_LINE_CAP_BUTT);
		if (m.row_header_width > 0.0f)
			ovg_tools::line(cb, vg, m.body_x, m.body_y, m.body_x,
				m.body_y + m.body_height, to_ovg(border), 1.0f,
				VG_LINE_CAP_BUTT);
		if (row_drag_active_)
		{
			ensure_row_prefix();
			const std::size_t slot = std::min(row_drag_slot_, display_row_count());
			const float line_y = m.body_y + (row_drag_slot_ <= frozen_rows_
				? row_prefix_[slot]
				: m.frozen_height + (row_prefix_[slot] -
					row_prefix_[std::min(frozen_rows_, display_row_count())]) - scroll_y_);
			const float y = std::clamp(line_y, m.body_y,
				m.body_y + m.body_height);
			ovg_tools::line(cb, vg, m.row_header_x, y,
				m.body_x + m.body_width, y, to_ovg(accent),
				2.0f * scale, VG_LINE_CAP_BUTT);
		}
		if (fill_drag_active_ && fill_target_selection_.valid() &&
			!(fill_target_selection_ == fill_source_selection_))
		{
			const int first_display = display_index_of(fill_target_selection_.first_row());
			const int last_display = display_index_of(fill_target_selection_.last_row());
			const int first_column = fill_target_selection_.first_column();
			const int last_column = fill_target_selection_.last_column();
			if (first_display >= 0 && last_display >= 0 && first_column >= 0 &&
				last_column >= first_column &&
				last_column < (int)columns_.size())
			{
				const float x0 = m.body_x + column_screen_offset((std::size_t)first_column);
				const float x1 = m.body_x + column_screen_offset((std::size_t)last_column) +
					column_width_px((std::size_t)last_column);
				const float y0 = m.body_y + display_row_screen_offset((std::size_t)first_display);
				const float y1 = m.body_y + display_row_screen_offset((std::size_t)last_display) +
					row_height_px_for_display((std::size_t)last_display);
				ovg_tools::fill_rect(cb, vg, x0, y0, x1 - x0, y1 - y0,
					to_ovg(with_alpha(accent, 0x33)));
				ovg_tools::stroke_rect(cb, vg, x0, y0, x1 - x0, y1 - y0,
					to_ovg(accent), 2.0f * scale);
			}
		}
		{
			float hx = 0.0f, hy = 0.0f;
			if (!editing_ && fill_handle_offset(&hx, &hy))
			{
				const float hs = 7.0f * scale;
				const vgui_color handle_color = fill_drag_active_ || fill_handle_hover_
					? 0xFFFFFFFFu : accent;
				ovg_tools::fill_rect(cb, vg, m.body_x + hx - hs * 0.5f,
					m.body_y + hy - hs * 0.5f, hs, hs, to_ovg(handle_color));
				ovg_tools::stroke_rect(cb, vg, m.body_x + hx - hs * 0.5f,
					m.body_y + hy - hs * 0.5f, hs, hs, to_ovg(border), 1.0f);
			}
		}
	}

	void table_view::draw_drawings(ovg_ctx_cb* cb, rvg_t* vg,
		vgui_widget* widget, const layout_metrics& m)
	{
		/* Pull once per paint and cache for pointer hit testing. */
		drawings_ = pull_drawings();
		render_drawing_count_ = drawings_.size();
		if (drawings_.empty())
			return;

		scoped_view_clip clip(cb, vg, m.body_x, m.body_y, m.body_width,
			m.body_height);
		if (!clip.visible())
			return;

		vgui_theme theme = {};
		if (context_)
			vgui_context_get_theme(context_, &theme);
		const vgui_color accent = theme.accent ? theme.accent : 0xFF409EFFu;
		const float scale = ui_scale();

		for (const table_drawing& d : drawings_)
		{
			float ax = 0.0f, ay = 0.0f, aw = 0.0f, ah = 0.0f;
			if (!drawing_abs_rect(d, &ax, &ay, &aw, &ah))
				continue;
			/* Cull drawings entirely outside the visible body. */
			if (ax + aw <= m.body_x || ax >= m.body_x + m.body_width ||
				ay + ah <= m.body_y || ay >= m.body_y + m.body_height)
				continue;
			const bool frozen_x = ax < m.body_x + m.frozen_width;
			const bool frozen_y = ay < m.body_y + m.frozen_height;
			const float clip_x = m.body_x +
				(frozen_x ? 0.0f : m.frozen_width);
			const float clip_y = m.body_y +
				(frozen_y ? 0.0f : m.frozen_height);
			const float clip_width = frozen_x ? m.frozen_width
				: m.body_width - m.frozen_width;
			const float clip_height = frozen_y ? m.frozen_height
				: m.body_height - m.frozen_height;
			scoped_view_clip drawing_clip(cb, vg, clip_x, clip_y,
				clip_width, clip_height);
			if (!drawing_clip.visible())
				continue;
			const bool is_gesture_target =
				drawing_gesture_active_ && d.id == drawing_gesture_id_;
			const float rotation = is_gesture_target
				? gesture_preview_rotation_ : d.rotation;

			if (d.texture)
			{
				vgui_color draw_tint = d.opacity < 1.0f
					? with_alpha(0x00FFFFFFu,
						(uint32_t)(std::clamp(d.opacity, 0.0f, 1.0f) * 255.0f))
					: 0;
				if (std::fabs(rotation) > 0.01f)
					vgui_custom_draw_texture_rotated(widget, cb, vg, d.texture,
						ax, ay, aw, ah, to_image_fit(d.fit), rotation, draw_tint);
				else
					vgui_custom_draw_texture_fit(widget, cb, vg, d.texture,
						ax, ay, aw, ah, to_image_fit(d.fit), draw_tint);
			}
			else if (d.chart)
			{
				const vgui_color chart_text = theme.text ? theme.text : 0xFFD8DEE9u;
				if (std::fabs(rotation) > 0.01f && cb->save && cb->restore &&
					cb->translate && cb->rotate)
				{
					const float cx = ax + aw * 0.5f;
					const float cy = ay + ah * 0.5f;
					cb->save(vg);
					cb->translate(vg, cx, cy);
					cb->rotate(vg, rotation * 0.01745329252f);
					cb->translate(vg, -cx, -cy);
					draw_chart_content(widget, cb, vg, *d.chart, ax, ay, aw, ah, chart_text);
					cb->restore(vg);
				}
				else
				{
					draw_chart_content(widget, cb, vg, *d.chart, ax, ay, aw, ah, chart_text);
				}
			}

			/* Selection / hover outline is real visual state: it is only
			 * entered on id changes, so no idle repaint tail is introduced. */
			const bool selected = d.id == selected_drawing_id_;
			const bool hovered = d.id == hover_drawing_id_;
			if (selected || hovered)
			{
				const vgui_color outline = selected ? accent
					: with_alpha(accent, 0x99);
				if (std::fabs(rotation) > 0.01f)
				{
					/* Rotated selection frame: stroke the four rotated corners. */
					float pts[8][2] = {};
					drawing_handle_points(ax, ay, aw, ah, rotation, pts);
					const vec2 corners[5] = {
						{ pts[0][0], pts[0][1] }, { pts[2][0], pts[2][1] },
						{ pts[4][0], pts[4][1] }, { pts[6][0], pts[6][1] },
						{ pts[0][0], pts[0][1] }
					};
					ovg_tools::stroke_polyline(cb, vg, corners, 5,
						to_ovg(outline), (selected ? 2.0f : 1.0f) * scale,
						VG_LINE_CAP_BUTT, VG_LINE_JOIN_MITER, true);
				}
				else
				{
					ovg_tools::stroke_rect(cb, vg, ax, ay, aw, ah,
						to_ovg(outline), (selected ? 2.0f : 1.0f) * scale);
				}

				if (selected)
				{
					/* Eight resize handles + a rotate handle on a stem. */
					float pts[8][2] = {};
					drawing_handle_points(ax, ay, aw, ah, rotation, pts);
					const float hs = 5.0f * scale;
					const drawing_handle order[8] = {
						drawing_handle::north_west, drawing_handle::north,
						drawing_handle::north_east, drawing_handle::east,
						drawing_handle::south_east, drawing_handle::south,
						drawing_handle::south_west, drawing_handle::west
					};
					for (int i = 0; i < 8; ++i)
					{
						const bool hot = hover_drawing_handle_ == order[i] ||
							(drawing_gesture_active_ &&
								drawing_gesture_handle_ == order[i]);
						ovg_tools::fill_rect(cb, vg,
							pts[i][0] - hs * 0.5f, pts[i][1] - hs * 0.5f,
							hs, hs, to_ovg(hot ? 0xFFFFFFFFu : accent));
					}
					/* Rotate stem + knob, centred on the rotated top edge. */
					const float cx = ax + aw * 0.5f, cy = ay + ah * 0.5f;
					const float rad = rotation * 3.14159265358979323846f / 180.0f;
					const float c = std::cos(rad), s = std::sin(rad);
					const float edge = ah * 0.5f;
					const float reach = edge + 22.0f * scale;
					const float bx = cx + s * edge, by = cy - c * edge;
					const float rx = cx + s * reach, ry = cy - c * reach;
					ovg_tools::line(cb, vg, bx, by, rx, ry, to_ovg(accent),
						1.0f, VG_LINE_CAP_BUTT);
					const float rr = (hover_drawing_handle_ == drawing_handle::rotate ||
						drawing_gesture_handle_ == drawing_handle::rotate)
						? 4.5f * scale : 3.5f * scale;
					ovg_tools::fill_round_rect(cb, vg, rx - rr, ry - rr,
						rr * 2.0f, rr * 2.0f, rr,
						to_ovg(hover_drawing_handle_ == drawing_handle::rotate ||
							drawing_gesture_handle_ == drawing_handle::rotate
							? 0xFFFFFFFFu : accent));
				}
			}
		}
	}

	void table_view::draw_scrollbars(ovg_ctx_cb* cb, rvg_t* vg,
		const layout_metrics& m)
	{
		vgui_theme theme = {};
		if (context_)
			vgui_context_get_theme(context_, &theme);
		const vgui_color track = theme.track ? theme.track : 0xFF15181Eu;
		const vgui_color thumb = theme.scrollbar ? theme.scrollbar
			: 0xFF4A5568u;
		const float scale = ui_scale();
		const float inset = kScrollbarInset * scale;
		const float radius = 3.0f * scale;
		const float min_thumb = kScrollbarMinThumb * scale;

		const float arrow_v = m.vertical_scrollbar && m.vbar_height > 0.0f
			? std::min(std::max(m.vbar_width, 14.0f * scale), m.vbar_height * 0.25f) : 0.0f;
		const float arrow_h = m.horizontal_scrollbar && m.hbar_width > 0.0f
			? std::min(std::max(m.hbar_height, 14.0f * scale), m.hbar_width * 0.25f) : 0.0f;
		const vgui_color arrow_bg = theme.button_bg ? theme.button_bg : 0xFF2A3038u;
		const vgui_color arrow_fg = theme.text ? theme.text : 0xFFD8DEE9u;

		if (m.vertical_scrollbar && m.vbar_height > 0.0f)
		{
			ovg_tools::fill_round_rect(cb, vg, m.vbar_x + inset,
				m.vbar_y + arrow_v + inset,
				std::max(1.0f, m.vbar_width - inset * 2.0f),
				std::max(1.0f, m.vbar_height - arrow_v * 2.0f - inset * 2.0f),
				radius, to_ovg(track));
			const float range = max_scroll_y();
			if (range > 0.0f)
			{
				const float track_h = m.vbar_height - arrow_v * 2.0f - inset * 2.0f;
				const float ratio = std::clamp((m.body_height - m.frozen_height) /
					std::max(1.0f, m.rows_height - m.frozen_height),
					0.0f, 1.0f);
				const float thumb_h = std::max(min_thumb,
					track_h * ratio);
				const float travel = std::max(0.0f, track_h - thumb_h);
				const float thumb_y = m.vbar_y + arrow_v + inset +
					travel * std::clamp(scroll_y_ / range, 0.0f, 1.0f);
				ovg_tools::fill_round_rect(cb, vg,
					m.vbar_x + inset, thumb_y,
					std::max(1.0f, m.vbar_width - inset * 2.0f),
					std::min(thumb_h, track_h), radius, to_ovg(thumb));
			}
			if (arrow_v > inset * 2.0f)
			{
				const float bw = std::max(1.0f, m.vbar_width - inset * 2.0f);
				ovg_tools::fill_round_rect(cb, vg, m.vbar_x + inset, m.vbar_y + inset,
					bw, arrow_v - inset * 2.0f, radius, to_ovg(arrow_bg));
				ovg_tools::fill_round_rect(cb, vg, m.vbar_x + inset,
					m.vbar_y + m.vbar_height - arrow_v + inset,
					bw, arrow_v - inset * 2.0f, radius, to_ovg(arrow_bg));
				ovg_tools::tri_glyph(cb, vg, m.vbar_x + m.vbar_width * 0.5f,
					m.vbar_y + arrow_v * 0.5f, 4.5f * scale, 3, to_ovg(arrow_fg));
				ovg_tools::tri_glyph(cb, vg, m.vbar_x + m.vbar_width * 0.5f,
					m.vbar_y + m.vbar_height - arrow_v * 0.5f, 4.5f * scale, 1, to_ovg(arrow_fg));
			}
		}

		if (m.horizontal_scrollbar && m.hbar_width > 0.0f)
		{
			ovg_tools::fill_round_rect(cb, vg, m.hbar_x + arrow_h + inset,
				m.hbar_y + inset,
				std::max(1.0f, m.hbar_width - arrow_h * 2.0f - inset * 2.0f),
				std::max(1.0f, m.hbar_height - inset * 2.0f),
				radius, to_ovg(track));
			const float range = max_scroll_x();
			if (range > 0.0f)
			{
				const float track_w = m.hbar_width - arrow_h * 2.0f - inset * 2.0f;
				const float ratio = std::clamp((m.body_width - m.frozen_width) /
					std::max(1.0f, m.columns_width - m.frozen_width),
					0.0f, 1.0f);
				const float thumb_w = std::max(min_thumb,
					track_w * ratio);
				const float travel = std::max(0.0f, track_w - thumb_w);
				const float thumb_x = m.hbar_x + arrow_h + inset +
					travel * std::clamp(scroll_x_ / range, 0.0f, 1.0f);
				ovg_tools::fill_round_rect(cb, vg, thumb_x,
					m.hbar_y + inset,
					std::min(thumb_w, track_w),
					std::max(1.0f, m.hbar_height - inset * 2.0f),
					radius, to_ovg(thumb));
			}
			if (arrow_h > inset * 2.0f)
			{
				const float bh = std::max(1.0f, m.hbar_height - inset * 2.0f);
				ovg_tools::fill_round_rect(cb, vg, m.hbar_x + inset, m.hbar_y + inset,
					arrow_h - inset * 2.0f, bh, radius, to_ovg(arrow_bg));
				ovg_tools::fill_round_rect(cb, vg,
					m.hbar_x + m.hbar_width - arrow_h + inset, m.hbar_y + inset,
					arrow_h - inset * 2.0f, bh, radius, to_ovg(arrow_bg));
				ovg_tools::tri_glyph(cb, vg, m.hbar_x + arrow_h * 0.5f,
					m.hbar_y + m.hbar_height * 0.5f, 4.5f * scale, 2, to_ovg(arrow_fg));
				ovg_tools::tri_glyph(cb, vg, m.hbar_x + m.hbar_width - arrow_h * 0.5f,
					m.hbar_y + m.hbar_height * 0.5f, 4.5f * scale, 0, to_ovg(arrow_fg));
			}
		}
	}

	/* --------------------------------------------------------------------- */
	/* Input                                                                 */
	/* --------------------------------------------------------------------- */

	void table_view::request_focus()
	{
		if (context_ && widget_)
			vgui_set_focus(context_, widget_);
	}

	int table_view::on_event(vgui_widget* widget, const vgui_event* event,
		void* user)
	{
		auto* self = static_cast<table_view*>(user);
		if (!self || !event || !widget)
			return 0;

		const float scale = self->ui_scale();
		const float inset = kScrollbarInset * scale;
		const float min_thumb = kScrollbarMinThumb * scale;
		const float resize_grab = kResizeGrab * scale;
		const float x = event->x - kBorderInset * scale;
		const float y = event->y - kBorderInset * scale;
		layout_metrics m = self->metrics();
		const bool inside = x >= 0.0f && y >= 0.0f &&
			x < m.width && y < m.height;
		const float vbar_x = m.vbar_x - m.x;
		const float vbar_y = m.vbar_y - m.y;
		const float hbar_x = m.hbar_x - m.x;
		const float hbar_y = m.hbar_y - m.y;
		// 滚动条两端方向按钮尺寸（与 draw_scrollbars 同公式）。
		const float arrow_v = m.vertical_scrollbar
			? std::min(std::max(m.vbar_width, 14.0f * scale), m.vbar_height * 0.25f) : 0.0f;
		const float arrow_h = m.horizontal_scrollbar
			? std::min(std::max(m.hbar_height, 14.0f * scale), m.hbar_width * 0.25f) : 0.0f;

		auto vbar_thumb = [&](float* thumb_y, float* thumb_h) {
			*thumb_y = vbar_y;
			*thumb_h = m.vbar_height;
			if (!m.vertical_scrollbar || m.vbar_height <= 0.0f)
				return false;
			const float range = self->max_scroll_y();
			if (range <= 0.0f)
				return false;
			const float track_h = m.vbar_height - arrow_v * 2.0f - inset * 2.0f;
			const float ratio = std::clamp((m.body_height - m.frozen_height) /
				std::max(1.0f, m.rows_height - m.frozen_height), 0.0f, 1.0f);
			const float h = std::min(track_h, std::max(min_thumb,
				track_h * ratio));
			const float travel = std::max(0.0f, track_h - h);
			*thumb_y = vbar_y + arrow_v + inset +
				travel * std::clamp(self->scroll_y_ / range, 0.0f, 1.0f);
			*thumb_h = h;
			return true;
		};
		auto hbar_thumb = [&](float* thumb_x, float* thumb_w) {
			*thumb_x = hbar_x;
			*thumb_w = m.hbar_width;
			if (!m.horizontal_scrollbar || m.hbar_width <= 0.0f)
				return false;
			const float range = self->max_scroll_x();
			if (range <= 0.0f)
				return false;
			const float track_w = m.hbar_width - arrow_h * 2.0f - inset * 2.0f;
			const float ratio = std::clamp((m.body_width - m.frozen_width) /
				std::max(1.0f, m.columns_width - m.frozen_width), 0.0f, 1.0f);
			const float w = std::min(track_w, std::max(min_thumb,
				track_w * ratio));
			const float travel = std::max(0.0f, track_w - w);
			*thumb_x = hbar_x + arrow_h + inset +
				travel * std::clamp(self->scroll_x_ / range, 0.0f, 1.0f);
			*thumb_w = w;
			return true;
		};

		// 滚动条方向按钮：只滚动视图（不移动选区），滚出生成范围时先请宿主扩容。

		switch (event->type)
		{
		case VGUI_EVENT_MOUSE_DOWN:
			if (!inside || event->button != 1)
				return 0;
			self->request_focus();
			if (m.vertical_scrollbar && x >= vbar_x &&
				x < vbar_x + m.vbar_width && y >= vbar_y &&
				y < vbar_y + m.vbar_height)
			{
				if (arrow_v > 0.0f && y < vbar_y + arrow_v)
				{
					self->scroll_step_by(-1, 0);
					return 1;
				}
				if (arrow_v > 0.0f && y >= vbar_y + m.vbar_height - arrow_v)
				{
					self->scroll_step_by(1, 0);
					return 1;
				}
				float thumb_y = 0.0f, thumb_h = 0.0f;
				if (!vbar_thumb(&thumb_y, &thumb_h))
					return 1;
				if (y >= thumb_y && y < thumb_y + thumb_h)
					self->drag_thumb_offset_ = y - thumb_y;
				else
					self->drag_thumb_offset_ = thumb_h * 0.5f;
				self->dragging_vbar_ = true;
				self->dragging_hbar_ = false;
				const float track_h = m.vbar_height - arrow_v * 2.0f - inset * 2.0f;
				const float travel = std::max(0.0f, track_h - thumb_h);
				if (travel > 0.0f)
				{
					const float pos = std::clamp(y - vbar_y - arrow_v -
						inset - self->drag_thumb_offset_,
						0.0f, travel);
					self->set_scroll(self->scroll_x_,
						pos / travel * self->max_scroll_y());
				}
				return 1;
			}
			if (m.horizontal_scrollbar && x >= hbar_x &&
				x < hbar_x + m.hbar_width && y >= hbar_y &&
				y < hbar_y + m.hbar_height)
			{
				if (arrow_h > 0.0f && x < hbar_x + arrow_h)
				{
					self->scroll_step_by(0, -1);
					return 1;
				}
				if (arrow_h > 0.0f && x >= hbar_x + m.hbar_width - arrow_h)
				{
					self->scroll_step_by(0, 1);
					return 1;
				}
				float thumb_x = 0.0f, thumb_w = 0.0f;
				if (!hbar_thumb(&thumb_x, &thumb_w))
					return 1;
				if (x >= thumb_x && x < thumb_x + thumb_w)
					self->drag_thumb_offset_ = x - thumb_x;
				else
					self->drag_thumb_offset_ = thumb_w * 0.5f;
				self->dragging_hbar_ = true;
				self->dragging_vbar_ = false;
				self->drag_start_scroll_x_ = self->scroll_x_;
				const float track_w = m.hbar_width - arrow_h * 2.0f - inset * 2.0f;
				const float travel = std::max(0.0f, track_w - thumb_w);
				if (travel > 0.0f)
				{
					const float pos = std::clamp(x - hbar_x - arrow_h -
						inset - self->drag_thumb_offset_,
						0.0f, travel);
					self->set_scroll(pos / travel * self->max_scroll_x(),
						self->scroll_y_);
				}
				return 1;
			}
			if (y < m.header_height)
			{
				const float view_x = x - (m.header_x - m.x);
				const int column = self->column_at_view(view_x);
				if (column < 0)
					return 1;
				const float right = self->column_screen_offset((std::size_t)column) +
					self->column_width_px((std::size_t)column);
				if (std::fabs(view_x - right) <= resize_grab)
				{
					self->resizing_ = true;
					self->resize_column_ = column;
					self->resize_start_x_ = x;
					self->resize_start_width_ =
						self->columns_[(std::size_t)column].width;
					self->header_press_column_ = -1;
				}
				else
				{
					self->header_press_column_ = column;
					self->header_press_x_ = x;
				}
				return 1;
			}
			if (y < m.header_height + m.body_height)
			{
				/* 行头下边框拖拽改行高优先于行拖拽重排。正点边框线时
				 * row_at_view 返回下一行，须同时检查上一行的下边。 */
				if (m.row_header_width > 0.0f && x >= 0.0f && x < m.row_header_width)
				{
					const std::size_t display = self->row_at_view(
						y - m.header_height);
					const std::size_t candidates[2] = { display,
						display != kNoRow && display > 0 ? display - 1 : kNoRow };
					for (std::size_t candidate : candidates)
					{
						if (candidate == kNoRow)
							continue;
						const float bottom = self->display_row_screen_offset(candidate) +
							self->row_height_px_for_display(candidate);
						if (std::fabs((y - m.header_height) - bottom) > 4.0f * scale)
							continue;
						self->resizing_row_ = true;
						self->resize_row_source_ = self->source_row_at(candidate);
						self->resize_start_y_ = y;
						float logical = self->row_height_;
						if (self->source_.row_height_for_row)
						{
							const float custom = self->source_.row_height_for_row(
								self->resize_row_source_);
							if (custom > 0.0f && std::isfinite(custom))
								logical = custom;
						}
						self->resize_start_height_ = logical;
						self->drag_row_height_override_ = logical;
						vgui_widget_set_cursor(widget, VGUI_CURSOR_SIZE_V);
						return 1;
					}
				}
				if (self->can_reorder_rows() && m.row_header_width > 0.0f &&
					x >= 0.0f && x < m.row_header_width)
				{
					const std::size_t display = self->row_at_view(
						y - m.header_height);
					if (display != kNoRow)
					{
						self->row_drag_from_ = self->source_row_at(display);
						self->row_drag_to_ = self->row_drag_from_;
						self->row_drag_slot_ = display;
						self->row_drag_active_ = true;
						self->select_row(self->row_drag_from_);
						vgui_widget_set_cursor(widget, VGUI_CURSOR_HAND);
						vgui_widget_mark_dirty(widget);
					}
					return 1;
				}
				/* 填充柄优先于浮动图命中（仅角落小方块）；编辑中不进入填充。 */
				if (!self->editing_ && self->fill_range_listener_ && self->fill_handle_at(x, y))
				{
					self->fill_drag_active_ = true;
					self->fill_source_selection_ = self->selection_;
					self->fill_target_selection_ = self->selection_;
					self->fill_handle_hover_ = true;
					vgui_widget_set_cursor(widget, VGUI_CURSOR_HAND);
					vgui_widget_mark_dirty(widget);
					return 1;
				}
				/* Selected drawing handles win over everything else.  Convert
				 * the local point to absolute (event coords are content-local). */
				const float abs_x = m.x + x;
				const float abs_y = m.y + y;
				const bool lock_aspect = (event->mods & VGUI_MOD_SHIFT) == 0;
				if (!self->selected_drawing_id_.empty())
				{
					const drawing_handle h = self->hit_test_drawing_handle(
						self->selected_drawing_id_, abs_x, abs_y);
					if (h != drawing_handle::none)
					{
						self->begin_drawing_gesture(self->selected_drawing_id_,
							h, abs_x, abs_y, lock_aspect);
						return 1;
					}
				}
				/* Floating drawings take priority over cells (topmost first).
				 * Alt acts as a passthrough so a cell under a picture is still
				 * reachable, matching Excel's selection behaviour. */
				const bool alt_down = (event->mods & VGUI_MOD_ALT) != 0;
				if (!alt_down)
				{
					const std::string hit = self->hit_test_drawing(x, y);
					if (!hit.empty())
					{
						self->select_drawing(hit);
						return 1;
					}
				}
				const table_cell cell = self->hit_test(x, y);
				if (cell.valid())
				{
					if ((event->mods & VGUI_MOD_SHIFT) != 0)
						self->extend_selection(cell);
					else
						self->select_cell(cell.row, cell.column);
				}
				else
					self->clear_drawing_selection();
				return 1;
			}
			return 0;

		case VGUI_EVENT_DOUBLE_CLICK:
			if (!inside)
				return 0;
			{
				const table_cell cell = self->hit_test(x, y);
				if (cell.valid())
				{
					self->select_cell(cell.row, cell.column);
					return self->begin_edit(cell.row, cell.column) ? 1 : 0;
				}
			}
			return 0;

		case VGUI_EVENT_MOUSE_MOVE:
			if (self->fill_drag_active_)
			{
				self->update_fill_drag(x, y);
				vgui_widget_set_cursor(widget, VGUI_CURSOR_HAND);
				return 1;
			}
			if (self->row_drag_active_)
			{
				const std::size_t count = self->display_row_count();
				std::size_t slot = 0;
				if (y <= m.header_height)
					slot = 0;
				else if (y >= m.header_height + m.body_height)
					slot = count;
				else
				{
					const std::size_t display = self->row_at_view(
						y - m.header_height);
					if (display == kNoRow)
						slot = count;
					else
					{
						const float top = self->display_row_screen_offset(display);
						slot = display + ((y - m.header_height - top) >=
							self->row_height_px_for_display(display) * 0.5f ? 1 : 0);
					}
				}
				if (count > 0)
				{
					slot = std::min(slot, count);
					std::size_t target = slot > self->row_drag_from_
						? slot - 1 : slot;
					target = std::min(target, count - 1);
					if (target != self->row_drag_to_ ||
						slot != self->row_drag_slot_)
					{
						self->row_drag_to_ = target;
						self->row_drag_slot_ = slot;
						vgui_widget_mark_dirty(widget);
					}
				}
				vgui_widget_set_cursor(widget, VGUI_CURSOR_HAND);
				return 1;
			}
			if (self->drawing_gesture_active_)
			{
				const bool lock_aspect = (event->mods & VGUI_MOD_SHIFT) == 0;
				self->update_drawing_gesture(m.x + x, m.y + y, lock_aspect);
				return 1;
			}
			if (self->resizing_row_)
			{
				const float new_height = std::clamp(
					self->resize_start_height_ + (y - self->resize_start_y_) / scale,
					8.0f, 500.0f);
				if (new_height != self->drag_row_height_override_)
				{
					self->drag_row_height_override_ = new_height;
					self->row_prefix_dirty_ = true;
					vgui_widget_mark_dirty(widget);
				}
				vgui_widget_set_cursor(widget, VGUI_CURSOR_SIZE_V);
				return 1;
			}
			if (self->resizing_)
			{
				if (self->resize_column_ >= 0)
				{
					self->set_column_width((std::size_t)self->resize_column_,
						self->resize_start_width_ +
						to_logical(widget, x - self->resize_start_x_));
				}
				return 1;
			}
			if (self->dragging_vbar_)
			{
				float thumb_y = 0.0f, thumb_h = 0.0f;
				if (vbar_thumb(&thumb_y, &thumb_h))
				{
					const float track_h = m.vbar_height - arrow_v * 2.0f -
						inset * 2.0f;
					const float travel = std::max(0.0f, track_h - thumb_h);
					if (travel > 0.0f)
					{
						const float pos = std::clamp(y - vbar_y - arrow_v -
							inset - self->drag_thumb_offset_,
							0.0f, travel);
						self->set_scroll(self->scroll_x_,
							pos / travel * self->max_scroll_y());
					}
				}
				return 1;
			}
			if (self->dragging_hbar_)
			{
				float thumb_x = 0.0f, thumb_w = 0.0f;
				if (hbar_thumb(&thumb_x, &thumb_w))
				{
					const float track_w = m.hbar_width - arrow_h * 2.0f -
						inset * 2.0f;
					const float travel = std::max(0.0f, track_w - thumb_w);
					if (travel > 0.0f)
					{
						const float pos = std::clamp(x - hbar_x - arrow_h -
							inset - self->drag_thumb_offset_,
							0.0f, travel);
						float target_x = pos / travel * self->max_scroll_x();
						if ((event->mods & VGUI_MOD_CTRL) != 0)
						{
							// Ctrl 细粒度：相对拖动起点的位移放慢 16 倍，
							// 并吸附到列边界，使全量列下也能逐列停靠。
							target_x = self->drag_start_scroll_x_ +
								(target_x - self->drag_start_scroll_x_) * 0.0625f;
							(void)self->column_offset(0); // 确保前缀缓存已建
							const auto& pre = self->column_prefix_;
							if (!pre.empty())
							{
								const auto it = std::upper_bound(pre.begin(), pre.end(), target_x);
								if (it == pre.begin())
									target_x = pre.front();
								else if (it == pre.end())
									target_x = pre.back();
								else
								{
									const float hi = *it, lo = *(it - 1);
									target_x = (target_x - lo <= hi - target_x) ? lo : hi;
								}
							}
						}
						self->set_scroll(target_x, self->scroll_y_);
					}
				}
				return 1;
			}
			if (!inside)
			{
				self->hover_row_ = kNoRow;
				self->hover_column_ = -1;
				if (!self->hover_drawing_id_.empty() ||
					self->hover_drawing_handle_ != drawing_handle::none)
				{
					self->hover_drawing_id_.clear();
					self->hover_drawing_handle_ = drawing_handle::none;
					vgui_widget_mark_dirty(widget);
				}
				return 0;
			}
			if (y < m.header_height)
			{
				self->hover_row_ = kNoRow;
				self->hover_column_ = -1;
				if (self->hover_drawing_handle_ != drawing_handle::none)
					self->hover_drawing_handle_ = drawing_handle::none;
				const float view_x = x - (m.header_x - m.x);
				const int column = self->column_at_view(view_x);
				bool near_edge = false;
				if (column >= 0)
				{
					const float right = self->column_screen_offset(
						(std::size_t)column) +
						self->column_width_px((std::size_t)column);
					near_edge = std::fabs(view_x - right) <=
						resize_grab;
				}
				vgui_widget_set_cursor(widget, near_edge
					? VGUI_CURSOR_SIZE_H : VGUI_CURSOR_ARROW);
				return 1;
			}
			if (m.row_header_width > 0.0f && x >= 0.0f &&
				x < m.row_header_width && y < m.header_height + m.body_height)
			{
				const std::size_t display = self->row_at_view(
					y - m.header_height);
				const std::size_t row = display == kNoRow
					? kNoRow : self->source_row_at(display);
				if (row != self->hover_row_ || self->hover_column_ != -1)
				{
					self->hover_row_ = row;
					self->hover_column_ = -1;
					vgui_widget_mark_dirty(widget);
				}
				/* 靠近行头下边框时显示竖向调整光标（与按下命中同口径）。 */
				bool near_row_edge = false;
				const std::size_t candidates[2] = { display,
					display != kNoRow && display > 0 ? display - 1 : kNoRow };
				for (std::size_t candidate : candidates)
				{
					if (candidate == kNoRow)
						continue;
					const float bottom = self->display_row_screen_offset(candidate) +
						self->row_height_px_for_display(candidate);
					if (std::fabs((y - m.header_height) - bottom) <= 4.0f * scale)
					{
						near_row_edge = true;
						break;
					}
				}
				vgui_widget_set_cursor(widget, near_row_edge
					? VGUI_CURSOR_SIZE_V : VGUI_CURSOR_HAND);
				return 1;
			}
			{
				const bool on_fill_handle = !self->editing_ &&
					self->fill_range_listener_ && self->fill_handle_at(x, y);
				if (on_fill_handle != self->fill_handle_hover_)
				{
					self->fill_handle_hover_ = on_fill_handle;
					vgui_widget_mark_dirty(widget);
				}
				if (on_fill_handle)
				{
					vgui_widget_set_cursor(widget, VGUI_CURSOR_HAND);
					return 1;
				}
				/* Hovering a floating drawing / handle is visible state (outline
				 * or highlighted handle).  Only an id or handle CHANGE marks the
				 * window dirty; micro-movements inside the same target do not. */
				const float abs_x = m.x + x;
				const float abs_y = m.y + y;
				const std::string drawing_hit = self->hit_test_drawing(x, y);
				if (drawing_hit != self->hover_drawing_id_)
				{
					self->hover_drawing_id_ = drawing_hit;
					vgui_widget_mark_dirty(widget);
				}
				const drawing_handle new_handle =
					!self->selected_drawing_id_.empty()
					? self->hit_test_drawing_handle(
						self->selected_drawing_id_, abs_x, abs_y)
					: drawing_handle::none;
				if (new_handle != self->hover_drawing_handle_)
				{
					self->hover_drawing_handle_ = new_handle;
					vgui_widget_mark_dirty(widget);
				}
				/* Resize/rotate handles own the cursor; return before the generic
				 * drawing/cell cursor logic can override it. */
				if (new_handle == drawing_handle::rotate)
				{
					vgui_widget_set_cursor(widget, VGUI_CURSOR_HAND);
					return 1;
				}
				if (new_handle != drawing_handle::none &&
					new_handle != drawing_handle::move)
				{
					vgui_widget_set_cursor(widget, VGUI_CURSOR_SIZE_H);
					return 1;
				}
				const bool alt_down = (event->mods & VGUI_MOD_ALT) != 0;
				if (!drawing_hit.empty() && !alt_down)
				{
					vgui_widget_set_cursor(widget, VGUI_CURSOR_HAND);
					return 1;
				}
				const table_cell cell = self->hit_test(x, y);
				const std::size_t new_row = cell.valid() ? cell.row : kNoRow;
				const int new_col = cell.valid() ? cell.column : -1;
				if (new_row != self->hover_row_ || new_col != self->hover_column_)
				{
					self->hover_row_ = new_row;
					self->hover_column_ = new_col;
					/* Row/column hover is private drawing state (no widget
					 * setter).  Mark it so the backend repaints on demand. */
					vgui_widget_mark_dirty(widget);
				}
				vgui_widget_set_cursor(widget, VGUI_CURSOR_ARROW);
			}
			return 1;

		case VGUI_EVENT_MOUSE_UP:
			if (event->button != 1)
				return 0;
			if (self->fill_drag_active_)
			{
				self->update_fill_drag(x, y);
				self->fill_drag_active_ = false;
				const table_selection source = self->fill_source_selection_;
				const table_selection target = self->fill_target_selection_;
				vgui_widget_set_cursor(widget, VGUI_CURSOR_ARROW);
				vgui_widget_mark_dirty(widget);
				if (self->fill_range_listener_ && source.valid() && target.valid() &&
					!(source == target))
					self->fill_range_listener_(source, target,
						(event->mods & VGUI_MOD_CTRL) != 0);
				return 1;
			}
			if (self->row_drag_active_)
			{
				const std::size_t from = self->row_drag_from_;
				const std::size_t to = self->row_drag_to_;
				self->row_drag_active_ = false;
				vgui_widget_mark_dirty(widget);
				if (from != to)
					(void)self->move_row(from, to);
				vgui_widget_set_cursor(widget, VGUI_CURSOR_ARROW);
				return 1;
			}
			if (self->drawing_gesture_active_)
			{
				self->commit_drawing_gesture();
				return 1;
			}
			if (self->resizing_row_)
			{
				self->resizing_row_ = false;
				const float new_height = self->drag_row_height_override_;
				self->drag_row_height_override_ = 0.0f;
				self->row_prefix_dirty_ = true;
				if (self->row_resize_listener_ && new_height > 0.0f)
					self->row_resize_listener_(self->resize_row_source_, new_height);
				vgui_widget_set_cursor(widget, VGUI_CURSOR_ARROW);
				vgui_widget_mark_dirty(widget);
				return 1;
			}
			if (self->resizing_)
			{
				self->resizing_ = false;
				self->resize_column_ = -1;
				return 1;
			}
			if (self->dragging_vbar_ || self->dragging_hbar_)
			{
				self->dragging_vbar_ = false;
				self->dragging_hbar_ = false;
				return 1;
			}
			if (self->header_press_column_ >= 0)
			{
				const int column = self->header_press_column_;
				self->header_press_column_ = -1;
				if (column >= 0 && column < (int)self->columns_.size() &&
					self->columns_[(std::size_t)column].sortable)
				{
					const bool shift = (event->mods & VGUI_MOD_SHIFT) != 0;
					if (shift)
					{
						/* Shift+click cycles a key: absent -> ascending ->
						 * descending -> removed.  toggle_sort_spec adds or
						 * flips; remove_sort_spec clears a descending key. */
						const table_sort_spec* existing = nullptr;
						for (const table_sort_spec& spec : self->sort_specs_)
							if (spec.column == column)
							{
								existing = &spec;
								break;
							}
						if (existing && !existing->ascending)
							self->remove_sort_spec(column);
						else
							self->toggle_sort_spec(column, true);
					}
					else
					{
						/* Plain click: ascending -> descending -> unsorted.
						 * Resets to a single primary key. */
						if (self->sort_column_ == column &&
							self->sort_specs_.size() == 1)
						{
							if (self->sort_ascending_)
								self->set_sort(column, false);
							else
								self->clear_sort();
						}
						else
							self->set_sort(column, true);
					}
				}
				else if (column >= 0 && column < (int)self->columns_.size() &&
					(event->mods & VGUI_MOD_SHIFT) == 0)
				{
					// 不可排序列：单击选中整列（排序列仍走上方排序切换）。
					self->select_column(column);
				}
				return 1;
			}
			return 0;

		case VGUI_EVENT_MOUSE_WHEEL:
			if (!inside || (event->wheel_x == 0.0f &&
				event->wheel_y == 0.0f))
				return 0;
			if ((event->mods & VGUI_MOD_SHIFT) != 0 ||
				std::fabs(event->wheel_x) > std::fabs(event->wheel_y))
			{
				const float delta = event->wheel_x != 0.0f
					? event->wheel_x : event->wheel_y;
				float target_x = self->scroll_x_ - delta * 48.0f * scale;
				// 向右滚出已生成列时先请宿主扩容（循环直到目标可达或宿主不再扩）。
				while (target_x > self->max_scroll_x() && delta < 0.0f &&
					self->boundary_expand_listener_)
				{
					const float before_max = self->max_scroll_x();
					if (!self->boundary_expand_listener_(boundary_direction::right) ||
						self->max_scroll_x() <= before_max)
						break;
				}
				self->set_scroll(target_x, self->scroll_y_);
			}
			else
			{
				float target_y = self->scroll_y_ - event->wheel_y *
					self->row_height_px() * 3.0f;
				// 向下滚出已生成行时先请宿主扩容（循环直到目标可达或宿主不再扩）。
				while (target_y > self->max_scroll_y() && event->wheel_y < 0.0f &&
					self->boundary_expand_listener_)
				{
					const float before_max = self->max_scroll_y();
					if (!self->boundary_expand_listener_(boundary_direction::down) ||
						self->max_scroll_y() <= before_max)
						break;
				}
				self->set_scroll(self->scroll_x_, target_y);
			}
			return 1;

		case VGUI_EVENT_KEY_DOWN:
		{
			if (!self->editing_ && event->key == VGUI_KEY_ESCAPE)
			{
				if (self->fill_drag_active_)
				{
					self->fill_drag_active_ = false;
					self->fill_target_selection_ = self->fill_source_selection_;
					vgui_widget_mark_dirty(widget);
					return 1;
				}
				if (self->row_drag_active_)
				{
					self->row_drag_active_ = false;
					vgui_widget_mark_dirty(widget);
					return 1;
				}
				/* Escape during a gesture cancels the preview (no undo entry). */
				if (self->drawing_gesture_active_)
				{
					self->cancel_drawing_gesture();
					return 1;
				}
				self->clear_selection();
				self->clear_drawing_selection();
				return 1;
			}
			if (event->key == VGUI_KEY_ENTER || event->key == VGUI_KEY_F2)
			{
				if (!self->selected_drawing_id_.empty())
					return 1;	/* drawings have no cell editor in S2 */
				if (self->begin_edit())
					return 1;
				return 0;
			}
			if (self->columns_.empty())
				return 0;
			const bool mod_ctrl = (event->mods & VGUI_MOD_CTRL) != 0;
			const bool mod_shift = (event->mods & VGUI_MOD_SHIFT) != 0;
			/* While a cell editor is active let it handle Ctrl+A/C/X/V. */
			if (mod_ctrl && !self->editing_)
			{
				if (event->key == 'A' || event->key == 'a')
				{
					self->select_all();
					return 1;
				}
				if (event->key == 'C' || event->key == 'c')
				{
					self->copy_selection_to_clipboard();
					return 1;
				}
				if (event->key == 'X' || event->key == 'x')
				{
					self->cut_selection();
					return 1;
				}
				if (event->key == 'V' || event->key == 'v')
				{
					/* S4: images on the clipboard take priority over TSV. */
					if (self->paste_images_from_clipboard())
						return 1;
					if (self->clipboard_get_)
						self->paste_text(self->clipboard_get_());
					return 1;
				}
			}
			if (event->key == ' ' && mod_shift &&
				self->selected_.valid())
			{
				if (self->select_row(self->selected_.row))
					return 1;
				return 0;
			}
			if (event->key == ' ' && mod_ctrl &&
				self->selected_.valid())
			{
				if (self->select_column(self->selected_.column))
					return 1;
				return 0;
			}
			table_cell current = self->selected_;
			int display = current.valid()
				? self->display_index_of(current.row) : 0;
			if (display < 0)
				display = 0;
			int column = current.valid() ? current.column : 0;
			if (column < 0 || column >= (int)self->columns_.size())
				column = 0;
			const std::size_t page = std::max<std::size_t>(1,
				(std::size_t)std::max(1.0f,
					(self->metrics().body_height / self->row_height_px())));
			switch (event->key)
			{
			case VGUI_KEY_UP:
				display = std::max(0, display - 1);
				break;
			case VGUI_KEY_DOWN:
				display = std::min((int)self->display_row_count() - 1,
					display + 1);
				break;
			case VGUI_KEY_LEFT:
				column = std::max(0, column - 1);
				break;
			case VGUI_KEY_RIGHT:
				column = std::min((int)self->columns_.size() - 1,
					column + 1);
				break;
			case VGUI_KEY_HOME:
				display = (event->mods & VGUI_MOD_CTRL) != 0 ? 0 : display;
				column = 0;
				break;
			case VGUI_KEY_END:
				display = (event->mods & VGUI_MOD_CTRL) != 0
					? (int)self->display_row_count() - 1 : display;
				column = (int)self->columns_.size() - 1;
				break;
			case VGUI_KEY_PAGE_UP:
				display = std::max(0, display - (int)page);
				break;
			case VGUI_KEY_PAGE_DOWN:
				display = std::min((int)self->display_row_count() - 1,
					display + (int)page);
				break;
			default:
				return 0;
			}
			if (self->display_row_count() == 0)
				return 1;
			const std::size_t row = self->source_row_at((std::size_t)display);
			const table_cell target{ row, column };
			const bool ok = mod_shift
				? self->extend_selection(target)
				: self->select_cell(row, column);
			if (ok)
			{
				self->scroll_to_row(row);
				self->scroll_to_column((std::size_t)column);
			}
			return 1;
		}

		case VGUI_EVENT_LEAVE:
			if (self->fill_handle_hover_)
			{
				self->fill_handle_hover_ = false;
				vgui_widget_mark_dirty(widget);
			}
			if (self->hover_row_ != kNoRow || self->hover_column_ != -1)
			{
				self->hover_row_ = kNoRow;
				self->hover_column_ = -1;
				vgui_widget_mark_dirty(widget);
			}
			vgui_widget_set_cursor(widget, VGUI_CURSOR_ARROW);
			return 0;

		case VGUI_EVENT_CANCEL:
			if (self->fill_drag_active_ || self->row_drag_active_ || self->resizing_ || self->resizing_row_ ||
				self->dragging_vbar_ ||
				self->dragging_hbar_ || self->header_press_column_ >= 0)
			{
				self->fill_drag_active_ = false;
				self->fill_target_selection_ = self->fill_source_selection_;
				self->row_drag_active_ = false;
				self->resizing_row_ = false;
				self->drag_row_height_override_ = 0.0f;
				self->row_prefix_dirty_ = true;
				self->resizing_ = false;
				self->resize_column_ = -1;
				self->dragging_vbar_ = false;
				self->dragging_hbar_ = false;
				self->header_press_column_ = -1;
				vgui_widget_mark_dirty(widget);
				return 1;
			}
			return 0;

		default:
			return 0;
		}
	}

} /* namespace vgui_editor_kit */
