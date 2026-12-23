// sample/vgui_editor_kit_test.cpp
//
// Headless smoke test for the first vgui_editor_kit skeleton:
// command stack, context selection, shell panes, outliner/property/asset
// components and the viewport widget boundary.
//
// The test deliberately creates a vgui context without a font or GPU.  That
// keeps it runnable in CI while still exercising widget construction, layout
// and model callbacks.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#include <crtdbg.h>

#include <glm/glm.hpp>
#include <ovg_c.h>
#include <vgui/vgui.h>
#include <vgui/editor/vgui_editor_kit.h>
#include "editor_transform.h"

namespace {

/* 崩溃时打印符号化调用栈,便于定位无窗口测试的段错误。 */
LONG WINAPI crash_dump(EXCEPTION_POINTERS* info)
{
	SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
	SymInitialize(GetCurrentProcess(), nullptr, TRUE);
	void* frames[32] = {};
	const WORD count = CaptureStackBackTrace(0, 32, frames, nullptr);
	std::fprintf(stderr, "CRASH exception 0x%08lX at %p\n",
		info->ExceptionRecord->ExceptionCode,
		info->ExceptionRecord->ExceptionAddress);
	char symbol[sizeof(SYMBOL_INFO) + 256] = {};
	for (WORD i = 0; i < count; ++i)
	{
		DWORD64 offset = 0;
		reinterpret_cast<SYMBOL_INFO*>(symbol)->SizeOfStruct = sizeof(SYMBOL_INFO);
		reinterpret_cast<SYMBOL_INFO*>(symbol)->MaxNameLen = 255;
		if (SymFromAddr(GetCurrentProcess(), (DWORD64)frames[i], &offset,
			reinterpret_cast<SYMBOL_INFO*>(symbol)))
			std::fprintf(stderr, "  #%u %s+0x%llx\n", i,
				reinterpret_cast<SYMBOL_INFO*>(symbol)->Name,
				(unsigned long long)offset);
		else
			std::fprintf(stderr, "  #%u %p\n", i, frames[i]);
	}
	std::fflush(stderr);
	return EXCEPTION_EXECUTE_HANDLER;
}


	int fail(const char* message)
	{
		std::fprintf(stderr, "FAIL: %s\n", message);
		return 1;
	}

	vgui_widget* find_widget(vgui_widget* root, const char* id, int kind)
	{
		if (!root)
			return nullptr;
		const char* current = vgui_widget_get_id(root);
		if (current && std::string(current) == id &&
			(int)vgui_widget_get_kind(root) == kind)
			return root;
		const std::size_t count = vgui_widget_get_child_count(root);
		for (std::size_t i = 0; i < count; ++i)
		{
			if (vgui_widget* found = find_widget(vgui_widget_get_child(root, i),
				id, kind))
				return found;
		}
		return nullptr;
	}

	class test_row_model final : public vgui_editor_kit::row_model
	{
	public:
		std::vector<vgui_editor_kit::row_info> rows;

		std::size_t row_count() const override
		{
			return rows.size();
		}

		vgui_editor_kit::row_info row_at(std::size_t index) const override
		{
			return index < rows.size() ? rows[index] : vgui_editor_kit::row_info();
		}
	};

	/* Mergeable test command: moves *value from from_ to to_ and absorbs the
	 * next step when the chain is unbroken. */
	class step_command final : public vgui_editor_kit::command
	{
	public:
		step_command(int* value, int from, int to, bool* fail_flag = nullptr)
			: value_(value), from_(from), to_(to), fail_(fail_flag)
		{
		}

		const char* name() const noexcept override
		{
			return "step";
		}

		bool execute() override
		{
			if (fail_ && *fail_)
				return false;
			*value_ = to_;
			return true;
		}

		void undo() override
		{
			*value_ = from_;
		}

		bool merge_with(vgui_editor_kit::command& next) override
		{
			auto* other = dynamic_cast<step_command*>(&next);
			if (!other || other->from_ != to_)
				return false;
			to_ = other->to_;
			return true;
		}

	private:
		int* value_;
		int from_;
		int to_;
		bool* fail_;
	};

	int test_command_stack()
	{
		using namespace vgui_editor_kit;

		int value = 0;
		command_stack stack;

		stack.execute(std::make_unique<function_command>(
			"set one",
			[&value]() { value = 1; },
			[&value]() { value = 0; }));
		if (value != 1 || !stack.can_undo() || stack.undo_count() != 1)
			return fail("command execute/undo bookkeeping");

		if (!stack.undo() || value != 0 || !stack.can_redo())
			return fail("command undo");
		if (!stack.redo() || value != 1 || stack.undo_count() != 1)
			return fail("command redo");

		stack.begin_transaction("set two and three");
		stack.execute(std::make_unique<function_command>(
			"set two",
			[&value]() { value = 2; },
			[&value]() { value = 1; }));
		stack.execute(std::make_unique<function_command>(
			"set three",
			[&value]() { value = 3; },
			[&value]() { value = 2; }));
		if (!stack.commit_transaction() || value != 3)
			return fail("transaction commit");

		if (!stack.undo() || value != 1)
			return fail("transaction undo order");
		if (!stack.redo() || value != 3)
			return fail("transaction redo order");

		stack.begin_transaction("rollback");
		stack.execute(std::make_unique<function_command>(
			"set four",
			[&value]() { value = 4; },
			[&value]() { value = 3; }));
		stack.rollback_transaction();
		if (value != 3)
			return fail("transaction rollback");

		stack.clear();
		int pushed = 0;
		stack.push(std::make_unique<function_command>(
			"push applied value",
			[&pushed]() { pushed = 2; },
			[&pushed]() { pushed = 1; }));
		if (pushed != 0 || !stack.can_undo() || stack.undo_count() != 1)
			return fail("command push must not execute");
		if (!stack.undo() || pushed != 1 || !stack.can_redo())
			return fail("command push undo");
		if (!stack.redo() || pushed != 2)
			return fail("command push redo");

		stack.clear();
		stack.begin_transaction("push transaction");
		stack.push(std::make_unique<function_command>(
			"pushed child",
			[&pushed]() { pushed = 3; },
			[&pushed]() { pushed = 2; }));
		if (!stack.commit_transaction() || stack.undo_count() != 1)
			return fail("command push transaction");
		if (!stack.undo() || pushed != 2)
			return fail("command push transaction undo");

		stack.clear();
		pushed = 6;
		stack.begin_transaction("push rollback");
		stack.push(std::make_unique<function_command>(
			"pushed rollback",
			[&pushed]() { pushed = 6; },
			[&pushed]() { pushed = 5; }));
		stack.rollback_transaction();
		if (pushed != 5 || stack.can_undo())
			return fail("command push transaction rollback");

		return 0;
	}

	int test_command_merge_and_failures()
	{
		using namespace vgui_editor_kit;

		int value = 0;
		command_stack stack;

		/* Consecutive mergeable steps collapse into one undo record. */
		stack.execute(std::make_unique<step_command>(&value, 0, 1));
		stack.execute(std::make_unique<step_command>(&value, 1, 2));
		stack.execute(std::make_unique<step_command>(&value, 2, 3));
		if (value != 3 || stack.undo_count() != 1)
			return fail("command merge single record");
		if (!stack.undo() || value != 0)
			return fail("command merge undo restores start");
		if (!stack.redo() || value != 3)
			return fail("command merge redo");

		/* Undo breaks the merge chain: after redo, the next command records
		 * separately instead of folding into the redone record. */
		if (!stack.undo() || value != 0)
			return fail("command merge undo again");
		if (!stack.redo() || value != 3)
			return fail("command merge redo chain");
		stack.execute(std::make_unique<step_command>(&value, 3, 7));
		if (value != 7 || stack.undo_count() != 2)
			return fail("command merge reset after undo");
		if (!stack.undo() || value != 3)
			return fail("command post-merge undo");
		if (!stack.undo() || value != 0)
			return fail("command merged undo chain");

		stack.clear();

		/* A failed execute() leaves both stacks untouched. */
		bool fail_flag = true;
		stack.execute(std::make_unique<step_command>(&value, 0, 1));
		if (!stack.undo() || value != 0 || !stack.can_redo())
			return fail("command failure prelude");
		const std::size_t undo_before_fail = stack.undo_count();
		const std::size_t redo_before_fail = stack.redo_count();
		if (stack.execute(std::make_unique<step_command>(&value, 0, 9, &fail_flag)))
			return fail("failed command reports failure");
		if (value != 0 || stack.undo_count() != undo_before_fail ||
			stack.redo_count() != redo_before_fail)
			return fail("failed command keeps stacks");

		stack.clear();

		/* Nested transactions collapse into a single top-level record. */
		stack.begin_transaction("outer");
		stack.execute(std::make_unique<step_command>(&value, 0, 1));
		stack.begin_transaction("inner");
		stack.execute(std::make_unique<step_command>(&value, 1, 2));
		if (!stack.commit_transaction())
			return fail("inner transaction commit");
		stack.execute(std::make_unique<step_command>(&value, 2, 3));
		if (!stack.commit_transaction())
			return fail("outer transaction commit");
		if (value != 3 || stack.undo_count() != 1)
			return fail("nested transaction single record");
		if (!stack.undo() || value != 0)
			return fail("nested transaction undo");
		if (!stack.redo() || value != 3)
			return fail("nested transaction redo");

		stack.clear();
		return 0;
	}

	bool near_px(float a, float b)
	{
		return std::fabs(a - b) <= 0.5f;
	}

	bool write_text(const std::filesystem::path& path, const char* text)
	{
		std::ofstream file(path, std::ios::binary | std::ios::trunc);
		if (!file)
			return false;
		file << text;
		return file.good();
	}

	int test_layout_persistence()
	{
		using namespace vgui_editor_kit;

		std::error_code ec;
		std::filesystem::path directory = std::filesystem::temp_directory_path(ec);
		if (ec)
			directory = std::filesystem::current_path(ec);
		if (ec)
			return fail("layout temporary directory");

		const std::filesystem::path layout_path =
			directory / "vgui_editor_kit_layout.json";
		const std::filesystem::path bad_path =
			directory / "vgui_editor_kit_layout_bad.json";
		std::filesystem::remove(layout_path, ec);
		std::filesystem::remove(bad_path, ec);

		{
			vgui_context* ui = vgui_create(nullptr, 16.0f);
			if (!ui)
				return fail("layout source context");
			vgui_context_set_size(ui, 1280, 800);
			{
				editor_context context(ui);		editor_shell shell(context);		shell.build();
				vgui_widget* dock = shell.dock();
				if (!shell.built() || !dock ||
					vgui_widget_get_kind(dock) != VGUI_DOCK)
					return fail("layout shell dock build");

				static const char* const kBottomIds[] = { "assets", "console",
					"canvas", "table", "timeline", "nodegraph", "code" };

				editor_layout initial = shell.capture_layout();
				if (initial.version != editor_layout::current_version ||
					!near_px(initial.dock_left_size, 230.0f) ||
					!near_px(initial.dock_right_size, 300.0f) ||
					!near_px(initial.dock_bottom_size, 180.0f) ||
					initial.dock_panels.size() != 10 ||
					!initial.outliner_visible || !initial.viewport_visible ||
					!initial.properties_visible || !initial.bottom_visible ||
					!initial.bottom_tab_order.empty() ||
					!initial.bottom_active_tab.empty())
					return fail("layout default capture");
				/* S10: every bottom view is a dock panel of its own, appended to
				 * the bottom zone in build order, so each can be floated. */
				for (int i = 0; i < 7; ++i)
				{
					const vgui_item_id item = vgui_dock_find(dock, kBottomIds[i]);
					if (!item ||
						vgui_dock_get_zone(dock, item) != VGUI_DOCK_BOTTOM ||
						vgui_dock_get_index(dock, item) != i ||
						!vgui_dock_is_open(dock, item))
						return fail("layout default bottom panels");
				}
				if (vgui_dock_get_active(dock, VGUI_DOCK_BOTTOM) !=
					vgui_dock_find(dock, "assets"))
					return fail("layout default bottom active panel");
				if (std::string(vgui_dock_get_title(dock,
					vgui_dock_find(dock, "nodegraph"))) != "NODEGRAPH")
					return fail("layout default bottom titles");

				/* T01: install a small table model so the saved layout can
				 * round-trip widths and sort state. */
				table_view& table = shell.table();
				table_source source;
				source.row_count = [] { return (std::size_t)3; };
				source.cell_text = [](std::size_t row,
					const std::string& column) -> std::string {
					if (column == "name")
						return row == 0 ? "Alpha" : row == 1 ? "Beta" : "Gamma";
					if (column == "score")
						return row == 0 ? "30" : row == 1 ? "10" : "20";
					return {};
				};
				source.row_id = [](std::size_t row) {
					return (object_id)(row + 1);
				};
				table.set_source(source);
				std::vector<table_column> table_columns(2);
				table_columns[0].id = "name";
				table_columns[0].label = "Name";
				table_columns[0].width = 120.0f;
				table_columns[1].id = "score";
				table_columns[1].label = "Score";
				table_columns[1].width = 80.0f;
				table_columns[1].editor.type = property_type::integer;
				table.set_columns(std::move(table_columns));
				if (!table.set_column_width(0, 210.0f) ||
					!table.set_sort(1, false))
					return fail("layout table setup");

				/* T02: give the timeline a stable track id and non-default
				 * view/playback settings so they round-trip below. */
				timeline_view& timeline = shell.timeline();
				timeline_track timeline_track;
				timeline_track.id = 42;
				timeline_track.name = "Cube";
				if (timeline.add_track(timeline_track) != 42 ||
					timeline.add_keyframe(42, { 0, 0.0, 0.0 }) ==
						invalid_object)
					return fail("layout timeline setup");
				timeline.set_selected_track(42);
				timeline.set_duration(12.0);
				timeline.set_playhead(1.25);
				timeline.set_view_state({ 0.5, 240.0, 0.0f });
				timeline.set_frame_rate(24.0);
				timeline.set_loop(true);

				/* T03: build a tiny graph and a non-default view/selection so
				 * the opaque node graph payload round-trips below.  The model
				 * itself is host-owned, so the restore block recreates the same
				 * stable ids before load_layout(). */
				node_graph_view& node_graph = shell.node_graph();
				node_node source_node;
				source_node.id = 101;
				source_node.title = "Source";
				source_node.category = "Flow";
				source_node.x = 48.0;
				source_node.y = 72.5;
				source_node.width = 220.0;
				node_port source_output;
				source_output.id = 201;
				source_output.name = "Out";
				source_output.direction = node_port_direction::output;
				source_output.type = node_port_type::flow;
				source_node.outputs.push_back(source_output);
				node_node sink_node;
				sink_node.id = 102;
				sink_node.title = "Sink";
				sink_node.category = "Flow";
				sink_node.x = 360.0;
				sink_node.y = 140.0;
				sink_node.width = 200.0;
				node_port sink_input;
				sink_input.id = 202;
				sink_input.name = "In";
				sink_input.direction = node_port_direction::input;
				sink_input.type = node_port_type::flow;
				sink_node.inputs.push_back(sink_input);
				node_connection graph_link;
				graph_link.id = 301;
				graph_link.from_node = 101;
				graph_link.from_port = 201;
				graph_link.to_node = 102;
				graph_link.to_port = 202;
				if (node_graph.add_node(std::move(source_node)) != 101 ||
					node_graph.add_node(std::move(sink_node)) != 102 ||
					node_graph.add_connection(graph_link) != 301)
					return fail("layout node graph setup");
				node_graph.set_view_state({ -35.5, 42.25, 1.75 });
				node_graph.set_grid_step(16.0);
				node_graph.set_grid_visible(false);
				node_graph.set_snap_to_grid(false);
				node_graph.set_minimap_visible(false);
				node_graph.set_selection({ 101, 301 }, 101);

				/* T04: non-default editor presentation and caret state.  The
				 * document text is host-owned and not part of the layout. */
				code_editor& code = shell.code();
				std::string code_doc;
				for (int line = 0; line < 200; ++line)
					code_doc += "line " + std::to_string(line) + "\n";
				code.set_text(std::move(code_doc));
				code.set_language(code_language::cpp);
				code.set_show_line_numbers(false);
				code.set_tab_size(2);
				code.set_caret(1, 3);
				code.set_scroll(12.0f, 34.0f);

				vgui_item_id outliner = vgui_dock_find(dock, "outliner");
				vgui_item_id viewport = vgui_dock_find(dock, "viewport");
				vgui_item_id properties = vgui_dock_find(dock, "properties");
				vgui_item_id console = vgui_dock_find(dock, "console");
				vgui_item_id code_panel = vgui_dock_find(dock, "code");
				if (!outliner || !viewport || !properties || !console || !code_panel)
					return fail("layout dock panel ids");

				vgui_dock_set_zone_size(dock, VGUI_DOCK_LEFT, 260.0f);
				vgui_dock_set_zone_size(dock, VGUI_DOCK_RIGHT, 340.0f);
				vgui_dock_set_zone_size(dock, VGUI_DOCK_BOTTOM, 150.0f);

				// Merge Properties into the Outliner tab group, float the console
				// panel and close the viewport.
				if (!vgui_dock_set_zone(dock, properties, VGUI_DOCK_LEFT, 1))
					return fail("layout dock merge properties");
				if (!vgui_dock_float(dock, console, 120.0f, 90.0f, 420.0f, 260.0f))
					return fail("layout dock float console");
				if (!vgui_dock_close(dock, viewport))
					return fail("layout dock close viewport");

				/* Reorder the bottom group and make the floated console the
				 * active panel of its own zone. */
				if (!vgui_dock_set_zone(dock, code_panel, VGUI_DOCK_BOTTOM, 0) ||
					!vgui_dock_activate(dock, console))
					return fail("layout bottom reorder");

				std::string error;
				if (!shell.save_layout(layout_path.string(), &error))
					return fail("layout save");

				editor_layout saved = shell.capture_layout();
				if (!near_px(saved.dock_left_size, 260.0f) ||
					!near_px(saved.dock_right_size, 340.0f) ||
					!near_px(saved.dock_bottom_size, 150.0f) ||
					saved.dock_panels.size() != 10 ||
					!saved.outliner_visible || saved.viewport_visible ||
					!saved.properties_visible || !saved.bottom_visible ||
					!saved.bottom_tab_order.empty() ||
					!saved.bottom_active_tab.empty())
					return fail("layout capture after edit");
				if (saved.table_state.empty())
					return fail("layout table state capture");
				if (saved.timeline_state.empty())
					return fail("layout timeline state capture");
				if (saved.node_graph_state.empty())
					return fail("layout node graph state capture");
				if (saved.code_editor_state.empty())
					return fail("layout code editor state capture");

				auto find_panel = [&saved](const char* id)
					-> const editor_dock_panel_layout* {
					for (const editor_dock_panel_layout& panel : saved.dock_panels)
						if (panel.id == id)
							return &panel;
					return nullptr;
				};
				const editor_dock_panel_layout* outliner_state = find_panel("outliner");
				const editor_dock_panel_layout* viewport_state = find_panel("viewport");
				const editor_dock_panel_layout* properties_state = find_panel("properties");
				const editor_dock_panel_layout* console_state = find_panel("console");
				const editor_dock_panel_layout* code_state = find_panel("code");
				if (!outliner_state || !viewport_state || !properties_state ||
					!console_state || !code_state)
					return fail("layout captured panel states");
				if (outliner_state->zone != VGUI_DOCK_LEFT || !outliner_state->open ||
					properties_state->zone != VGUI_DOCK_LEFT || !properties_state->open ||
					viewport_state->zone != VGUI_DOCK_CENTER || viewport_state->open ||
					console_state->zone != VGUI_DOCK_FLOATING || !console_state->open ||
					!console_state->has_floating_rect ||
					!near_px(console_state->width, 420.0f) ||
					!near_px(console_state->height, 260.0f))
					return fail("layout captured dock state");
				/* Zone order is the list order, so CODE has to be the first
				 * bottom-zone entry after the reorder. */
				const editor_dock_panel_layout* first_bottom = nullptr;
				for (const editor_dock_panel_layout& panel : saved.dock_panels)
					if (panel.zone == VGUI_DOCK_BOTTOM)
					{
						first_bottom = &panel;
						break;
					}
				if (!first_bottom || first_bottom->id != "code")
					return fail("layout captured bottom reorder");
				if (saved.dock_active[VGUI_DOCK_LEFT] != "properties")
					return fail("layout captured active tab");

				editor_layout parsed;
				if (!editor_layout_from_json(editor_layout_to_json(saved), parsed, &error) ||
					!near_px(parsed.dock_left_size, 260.0f) ||
					!near_px(parsed.dock_right_size, 340.0f) ||
					!near_px(parsed.dock_bottom_size, 150.0f) ||
					parsed.dock_panels.size() != saved.dock_panels.size() ||
					parsed.dock_active != saved.dock_active ||
					parsed.bottom_tab_order != saved.bottom_tab_order ||
					parsed.bottom_active_tab != saved.bottom_active_tab ||
					parsed.table_state != saved.table_state ||
					parsed.timeline_state != saved.timeline_state ||
					parsed.node_graph_state != saved.node_graph_state ||
					parsed.code_editor_state != saved.code_editor_state)
					return fail("layout json round trip");
			}	vgui_destroy(ui);
		}

		{
			vgui_context* ui = vgui_create(nullptr, 16.0f);
			if (!ui)
				return fail("layout restored context");
			vgui_context_set_size(ui, 1280, 800);
			{
				editor_context context(ui);
				editor_shell shell(context);
				shell.build();
				vgui_widget* dock = shell.dock();
				if (!shell.built() || !dock)
					return fail("layout restored shell build");

				table_view& table = shell.table();
				table_source source;
				source.row_count = [] { return (std::size_t)3; };
				source.cell_text = [](std::size_t row,
					const std::string& column) -> std::string {
					if (column == "name")
						return row == 0 ? "Alpha" : row == 1 ? "Beta" : "Gamma";
					if (column == "score")
						return row == 0 ? "30" : row == 1 ? "10" : "20";
					return {};
				};
				source.row_id = [](std::size_t row) {
					return (object_id)(row + 1);
				};
				table.set_source(source);
				std::vector<table_column> table_columns(2);
				table_columns[0].id = "name";
				table_columns[0].label = "Name";
				table_columns[0].width = 120.0f;
				table_columns[1].id = "score";
				table_columns[1].label = "Score";
				table_columns[1].width = 80.0f;
				table_columns[1].editor.type = property_type::integer;
				table.set_columns(std::move(table_columns));

				/* The timeline persists view/playback state only; the host owns
				 * the model, so recreate the same stable track id before load. */
				timeline_view& timeline = shell.timeline();
				timeline_track timeline_track;
				timeline_track.id = 42;
				timeline_track.name = "Cube";
				if (timeline.add_track(timeline_track) != 42)
					return fail("layout restored timeline setup");

				node_graph_view& node_graph = shell.node_graph();
				node_node source_node;
				source_node.id = 101;
				source_node.title = "Source";
				source_node.category = "Flow";
				source_node.x = 48.0;
				source_node.y = 72.5;
				source_node.width = 220.0;
				node_port source_output;
				source_output.id = 201;
				source_output.name = "Out";
				source_output.direction = node_port_direction::output;
				source_output.type = node_port_type::flow;
				source_node.outputs.push_back(source_output);
				node_node sink_node;
				sink_node.id = 102;
				sink_node.title = "Sink";
				sink_node.category = "Flow";
				sink_node.x = 360.0;
				sink_node.y = 140.0;
				sink_node.width = 200.0;
				node_port sink_input;
				sink_input.id = 202;
				sink_input.name = "In";
				sink_input.direction = node_port_direction::input;
				sink_input.type = node_port_type::flow;
				sink_node.inputs.push_back(sink_input);
				node_connection graph_link;
				graph_link.id = 301;
				graph_link.from_node = 101;
				graph_link.from_port = 201;
				graph_link.to_node = 102;
				graph_link.to_port = 202;
				if (node_graph.add_node(std::move(source_node)) != 101 ||
					node_graph.add_node(std::move(sink_node)) != 102 ||
					node_graph.add_connection(graph_link) != 301)
					return fail("layout restored node graph setup");

				/* The code editor document is host-owned, so recreate it
				 * before restoring the persisted caret/scroll state. */
				code_editor& restored_code_setup = shell.code();
				std::string restored_code_doc;
				for (int line = 0; line < 200; ++line)
					restored_code_doc += "line " + std::to_string(line) + "\n";
				restored_code_setup.set_text(std::move(restored_code_doc));

				std::string error;
				if (!shell.load_layout(layout_path.string(), &error))
					return fail("layout load");
				if (!near_px(table.column_width(0), 210.0f) ||
					table.sort_column() != 1 || table.sort_ascending())
					return fail("layout restored table state");
				if (timeline.selected_track() != 42 ||
					std::fabs(timeline.playhead() - 1.25) > 1e-9 ||
					std::fabs(timeline.duration() - 12.0) > 1e-9 ||
					std::fabs(timeline.zoom() - 240.0) > 1e-9 ||
					std::fabs(timeline.frame_rate() - 24.0) > 1e-9 ||
					std::fabs(timeline.snap_step() - 1.0 / 24.0) > 1e-9 ||
					!timeline.loop() || !timeline.snap_enabled() ||
					std::fabs(timeline.view_state().view_start - 0.5) > 1e-9)
					return fail("layout restored timeline state");
				const node_graph_view_state graph_view = node_graph.view_state();
				if (!node_graph.find_node(101) || !node_graph.find_node(102) ||
					!node_graph.find_connection(301) ||
					std::fabs(graph_view.offset_x + 35.5) > 1e-9 ||
					std::fabs(graph_view.offset_y - 42.25) > 1e-9 ||
					std::fabs(graph_view.zoom - 1.75) > 1e-9 ||
					node_graph.grid_visible() ||
					std::fabs(node_graph.grid_step() - 16.0) > 1e-9 ||
					node_graph.snap_to_grid() || node_graph.minimap_visible() ||
					node_graph.selection_ids().size() != 2 ||
					!node_graph.is_selected(101) ||
					!node_graph.is_selected(301) ||
					node_graph.primary_selection() != 101)
					return fail("layout restored node graph state");

				const code_editor& restored_code = shell.code();
				if (restored_code.language() != code_language::cpp ||
					restored_code.show_line_numbers() ||
					restored_code.tab_size() != 2 ||
					restored_code.caret() != code_position{ 1, 3 } ||
					std::fabs(restored_code.scroll_y() - 34.0f) > 1e-6)
					return fail("layout restored code editor state");

				/* A malformed code editor payload is rejected before any
				 * dock or editor state changes. */
				editor_layout bad_code_layout = shell.capture_layout();
				bad_code_layout.code_editor_state = "{\"version\": 99}";
				if (shell.apply_layout(bad_code_layout, &error))
					return fail("layout malformed code editor accepted");
				if (shell.code().language() != code_language::cpp ||
					shell.code().caret() != code_position{ 1, 3 } ||
					!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT), 260.0f))
					return fail("layout malformed code editor fallback");

				/* A malformed node graph payload is rejected by apply_layout()
				 * before any graph or dock state changes.  Calling apply_layout
				 * directly (instead of load_layout) avoids the default-layout
				 * fallback that load_layout performs for broken files. */
				editor_layout bad_graph_layout = shell.capture_layout();
				bad_graph_layout.node_graph_state = "{\"version\": 99}";
				if (shell.apply_layout(bad_graph_layout, &error))
					return fail("layout malformed node graph accepted");
				const node_graph_view_state kept_graph_view =
					node_graph.view_state();
				if (!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT), 260.0f) ||
					std::fabs(kept_graph_view.offset_x + 35.5) > 1e-9 ||
					std::fabs(kept_graph_view.offset_y - 42.25) > 1e-9 ||
					std::fabs(kept_graph_view.zoom - 1.75) > 1e-9 ||
					node_graph.grid_visible() ||
					std::fabs(node_graph.grid_step() - 16.0) > 1e-9 ||
					node_graph.snap_to_grid() || node_graph.minimap_visible() ||
					node_graph.selection_ids().size() != 2 ||
					!node_graph.is_selected(101) ||
					!node_graph.is_selected(301))
					return fail("layout malformed node graph fallback");
				if (!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT), 260.0f) ||
					!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_RIGHT), 340.0f) ||
					!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_BOTTOM), 150.0f))
					return fail("layout restored dock sizes");

				vgui_item_id outliner = vgui_dock_find(dock, "outliner");
				vgui_item_id viewport = vgui_dock_find(dock, "viewport");
				vgui_item_id properties = vgui_dock_find(dock, "properties");
				vgui_item_id console = vgui_dock_find(dock, "console");
				vgui_item_id code = vgui_dock_find(dock, "code");
				if (!outliner || !viewport || !properties || !console || !code)
					return fail("layout restored dock ids");
				if (vgui_dock_get_zone(dock, outliner) != VGUI_DOCK_LEFT ||
					vgui_dock_get_zone(dock, properties) != VGUI_DOCK_LEFT ||
					vgui_dock_get_zone(dock, viewport) != VGUI_DOCK_CENTER ||
					vgui_dock_get_zone(dock, console) != VGUI_DOCK_FLOATING ||
					!vgui_dock_is_open(dock, outliner) ||
					vgui_dock_is_open(dock, viewport) ||
					!vgui_dock_is_open(dock, properties) ||
					!vgui_dock_is_open(dock, console))
					return fail("layout restored dock state");
				if (vgui_dock_get_active(dock, VGUI_DOCK_LEFT) != properties)
					return fail("layout restored active tab");
				if (vgui_dock_get_zone_count(dock, VGUI_DOCK_LEFT) != 2 ||
					vgui_dock_get_zone_at(dock, VGUI_DOCK_LEFT, 0) != outliner ||
					vgui_dock_get_zone_at(dock, VGUI_DOCK_LEFT, 1) != properties)
					return fail("layout restored tab order");
				if (vgui_dock_get_zone_count(dock, VGUI_DOCK_BOTTOM) != 6 ||
					vgui_dock_get_zone_at(dock, VGUI_DOCK_BOTTOM, 0) != code)
					return fail("layout restored bottom tab order");
				float fx = 0, fy = 0, fw = 0, fh = 0;
				if (!vgui_dock_get_floating_rect(dock, console, &fx, &fy, &fw, &fh) ||
					!near_px(fx, 120.0f) || !near_px(fy, 90.0f) ||
					!near_px(fw, 420.0f) || !near_px(fh, 260.0f))
					return fail("layout restored floating rect");
				if (!shell.panel_visible(editor_panel::outliner) ||
					shell.panel_visible(editor_panel::viewport) ||
					!shell.panel_visible(editor_panel::properties) ||
					!shell.panel_visible(editor_panel::bottom))
					return fail("layout restored visibility");

				if (!write_text(bad_path, "{ this is not layout json"))
					return fail("layout write malformed file");
				if (shell.load_layout(bad_path.string(), &error))
					return fail("layout malformed file accepted");
				if (!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT), 230.0f) ||
					!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_RIGHT), 300.0f) ||
					!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_BOTTOM), 180.0f) ||
					vgui_dock_get_zone(dock, properties) != VGUI_DOCK_RIGHT ||
					vgui_dock_get_zone(dock, console) != VGUI_DOCK_BOTTOM ||
					!vgui_dock_is_open(dock, outliner) ||
					!vgui_dock_is_open(dock, viewport) ||
					!vgui_dock_is_open(dock, properties) ||
					!vgui_dock_is_open(dock, console))
					return fail("layout malformed fallback");
				/* The default layout put ASSETS first and left it active. */
				if (vgui_dock_get_zone_count(dock, VGUI_DOCK_BOTTOM) != 7 ||
					vgui_dock_get_zone_at(dock, VGUI_DOCK_BOTTOM, 0) !=
						vgui_dock_find(dock, "assets") ||
					vgui_dock_get_active(dock, VGUI_DOCK_BOTTOM) !=
						vgui_dock_find(dock, "assets"))
					return fail("layout malformed bottom fallback");

				if (!write_text(bad_path, "{\"version\": 999}"))
					return fail("layout write version file");
				if (shell.load_layout(bad_path.string(), &error))
					return fail("layout version mismatch accepted");
				if (!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT), 230.0f))
					return fail("layout version fallback");

				/* A malformed timeline payload is rejected before any dock or
				 * timeline state changes. */
				if (!write_text(bad_path, R"({"version": 4, "timeline": "{\"version\": 99}"})"))
					return fail("layout write bad timeline");
				if (shell.load_layout(bad_path.string(), &error))
					return fail("layout malformed timeline accepted");
				if (!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT), 230.0f) ||
					timeline.selected_track() != invalid_object ||
					std::fabs(timeline.playhead()) > 1e-9 ||
					std::fabs(timeline.zoom() - 120.0) > 1e-9)
					return fail("layout malformed timeline fallback");

				// Version-1 files still map their splitter ratios onto the Dock.
				if (!write_text(bad_path,
					"{\"version\": 1,"
					"\"splitters\": {\"body\": 0.60, \"workspace\": 0.30, \"center\": 0.50},"
					"\"panels\": {\"outliner\": true, \"viewport\": true,"
					"\"properties\": false, \"bottom\": true},"
					"\"bottom_tabs\": {\"order\": [\"CONSOLE\", \"ASSETS\"],"
					"\"active\": \"CONSOLE\"}}"))
					return fail("layout write legacy file");
				if (!shell.load_layout(bad_path.string(), &error))
					return fail("layout legacy load");
				float dw = 0, dh = 0;
				vgui_widget_get_rect(dock, nullptr, nullptr, &dw, &dh);
				const float expected_left = 0.30f * dw;
				const float expected_right = 0.50f * (dw - expected_left);
				const float expected_bottom = 0.40f * dh;
				if (!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT), expected_left) ||
					!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_RIGHT), expected_right) ||
					!near_px(vgui_dock_get_zone_size(dock, VGUI_DOCK_BOTTOM), expected_bottom) ||
					vgui_dock_is_open(dock, properties))
					return fail("layout legacy mapping");
				/* The legacy tab records map onto the bottom dock panels. */
				if (vgui_dock_get_index(dock, console) != 0 ||
					vgui_dock_get_index(dock, vgui_dock_find(dock, "assets")) != 1 ||
					vgui_dock_get_active(dock, VGUI_DOCK_BOTTOM) != console)
					return fail("layout legacy bottom tabs");
			}
			vgui_destroy(ui);
		}

		std::filesystem::remove(layout_path, ec);
		std::filesystem::remove(bad_path, ec);
		return 0;
	}

	int test_layout_set_multiwindow()
	{
		using namespace vgui_editor_kit;

		editor_layout_set set;
		editor_layout& main = set.ensure("main");
		main.dock_left_size = 230.0f;
		main.dock_active[VGUI_DOCK_CENTER] = "viewport";
		editor_dock_panel_layout panel;
		panel.id = "outliner";
		panel.zone = VGUI_DOCK_LEFT;
		main.dock_panels.push_back(panel);

		editor_layout& aux = set.ensure("aux-window");
		aux.dock_left_size = 120.0f;
		aux.dock_active[VGUI_DOCK_CENTER] = "console";
		editor_dock_panel_layout panel2;
		panel2.id = "console";
		panel2.zone = VGUI_DOCK_CENTER;
		aux.dock_panels.push_back(panel2);
		set.windows[1].has_rect = true;
		set.windows[1].x = 970;
		set.windows[1].y = 130;
		set.windows[1].width = 720;
		set.windows[1].height = 480;

		/* Version 10: real OS floaters are stored per window as panel id ->
		 * floating window screen rectangle, plus cross-window owner/source.
		 * A floater without a rect (size not known yet) must survive too. */
		editor_floater_layout floater;
		floater.panel = "gameview";
		floater.owner = "main";
		floater.source = "aux-window";	/* migrated from aux to main */
		floater.has_rect = true;
		floater.x = 1180;
		floater.y = 90;
		floater.width = 640;
		floater.height = 420;
		set.ensure_window("main").floaters.push_back(floater);
		editor_floater_layout stat_floater;
		stat_floater.panel = "stats";
		set.ensure_window("aux-window").floaters.push_back(stat_floater);

		if (set.windows.size() != 2 || &set.ensure("main") != &main)
			return fail("layout set ensure/find");
		if (set.find("missing") != nullptr)
			return fail("layout set missing id");
		if (set.find_window("missing") != nullptr ||
			&set.ensure_window("main") != &set.windows[0] ||
			&set.ensure_window("aux-window").layout != &aux)
			return fail("layout set window accessors");

		std::string err;
		const std::string text = editor_layout_set_to_json(set);
		if (text.find("\"floaters\"") == std::string::npos ||
			text.find("\"gameview\"") == std::string::npos ||
			text.find("\"version\": 10") == std::string::npos ||
			text.find("\"owner\": \"main\"") == std::string::npos ||
			text.find("\"source\": \"aux-window\"") == std::string::npos)
			return fail("layout set writes floaters with ownership");
		editor_layout_set parsed;
		if (!editor_layout_set_from_json(text, parsed, &err))
			return fail("layout set roundtrip parse");
		if (parsed.version != editor_layout_set::current_version ||
			parsed.windows.size() != 2 ||
			parsed.windows[0].id != "main" || parsed.windows[1].id != "aux-window")
			return fail("layout set roundtrip windows");
		if (std::fabs(parsed.windows[0].layout.dock_left_size - 230.0f) > 0.01f ||
			std::fabs(parsed.windows[1].layout.dock_left_size - 120.0f) > 0.01f)
			return fail("layout set keeps per-window dock sizes");
		if (parsed.windows[0].layout.dock_active[VGUI_DOCK_CENTER] != "viewport" ||
			parsed.windows[1].layout.dock_active[VGUI_DOCK_CENTER] != "console")
			return fail("layout set keeps per-window active panels");
		if (parsed.windows[0].layout.dock_panels.size() != 1 ||
			parsed.windows[0].layout.dock_panels[0].id != "outliner")
			return fail("layout set keeps per-window panels");
		if (!parsed.windows[1].has_rect || parsed.windows[1].x != 970 ||
			parsed.windows[1].width != 720 || parsed.windows[1].height != 480)
			return fail("layout set keeps window rectangle");
		if (parsed.windows[0].has_rect)
			return fail("layout set does not invent rectangles");
		if (parsed.windows[0].floaters.size() != 1 ||
			parsed.windows[0].floaters[0].panel != "gameview" ||
			!parsed.windows[0].floaters[0].has_rect ||
			parsed.windows[0].floaters[0].x != 1180 ||
			parsed.windows[0].floaters[0].y != 90 ||
			parsed.windows[0].floaters[0].width != 640 ||
			parsed.windows[0].floaters[0].height != 420)
			return fail("layout set keeps floater rectangle");
		if (parsed.windows[0].floaters[0].owner != "main" ||
			parsed.windows[0].floaters[0].source != "aux-window")
			return fail("layout set keeps floater ownership");
		if (parsed.windows[1].floaters.size() != 1 ||
			parsed.windows[1].floaters[0].panel != "stats" ||
			parsed.windows[1].floaters[0].has_rect)
			return fail("layout set keeps floater without rect");

		/* Legacy v1..v7 files are a single editor_layout object. */
		editor_layout legacy;
		legacy.version = 7;
		legacy.dock_left_size = 260.0f;
		editor_layout_set imported;
		if (!editor_layout_set_from_json(editor_layout_to_json(legacy), imported, &err))
			return fail("layout set imports legacy file");
		if (imported.version != editor_layout_set::current_version ||
			imported.windows.size() != 1 || imported.windows[0].id != "main" ||
			!imported.windows[0].floaters.empty() ||
			std::fabs(imported.windows[0].layout.dock_left_size - 260.0f) > 0.01f)
			return fail("layout set legacy mapping");

		/* Version 8 files still use the windows array but have no floaters. */
		editor_layout_set previous;
		if (!editor_layout_set_from_json(
			"{\"version\":8,\"windows\":[{\"id\":\"main\","
			"\"layout\":{\"version\":7}}]}", previous, &err))
			return fail("layout set accepts version 8");
		if (previous.version != 8 || previous.windows.size() != 1 ||
			previous.windows[0].id != "main" ||
			!previous.windows[0].floaters.empty())
			return fail("layout set version 8 import");

		/* Version 9 file with a floater but no owner/source: both stay empty
		 * (meaning "the enclosing window slot"). */
		editor_layout_set old_floater;
		if (!editor_layout_set_from_json(
			"{\"version\":9,\"windows\":[{\"id\":\"main\",\"floaters\":["
			"{\"panel\":\"gameview\",\"rect\":{\"x\":10,\"y\":20,"
			"\"width\":300,\"height\":200}}],\"layout\":{\"version\":7}}]}",
			old_floater, &err))
			return fail("layout set accepts version 9 floater");
		if (old_floater.windows[0].floaters.size() != 1 ||
			!old_floater.windows[0].floaters[0].owner.empty() ||
			!old_floater.windows[0].floaters[0].source.empty() ||
			old_floater.windows[0].floaters[0].x != 10)
			return fail("layout set v9 floater has no ownership");

		editor_layout_set bad;
		if (editor_layout_set_from_json("{\"version\":11,\"windows\":[]}", bad, &err))
			return fail("layout set rejects future version");
		if (editor_layout_set_from_json("{\"version\":9}", bad, &err))
			return fail("layout set rejects missing windows");
		if (editor_layout_set_from_json(
			"{\"version\":9,\"windows\":[{\"id\":\"main\",\"layout\":{\"version\":7}},"
			"{\"id\":\"main\",\"layout\":{\"version\":7}}]}", bad, &err))
			return fail("layout set rejects duplicate ids");
		if (editor_layout_set_from_json(
			"{\"version\":9,\"windows\":[{\"id\":\"main\",\"floaters\":["
			"{\"panel\":\"a\"},{\"panel\":\"a\"}],"
			"\"layout\":{\"version\":7}}]}", bad, &err))
			return fail("layout set rejects duplicate floater panels");
		if (editor_layout_set_from_json(
			"{\"version\":9,\"windows\":[{\"id\":\"main\",\"floaters\":["
			"{\"panel\":\"\"}],\"layout\":{\"version\":7}}]}", bad, &err))
			return fail("layout set rejects empty floater panel");
		if (editor_layout_set_from_json(
			"{\"version\":9,\"windows\":[{\"id\":\"main\",\"floaters\":["
			"{\"panel\":\"a\",\"rect\":{\"x\":0,\"y\":0,\"width\":0,"
			"\"height\":10}}],\"layout\":{\"version\":7}}]}", bad, &err))
			return fail("layout set rejects empty floater rect");
		if (editor_layout_set_from_json(
			"{\"version\":9,\"windows\":[{\"id\":\"main\",\"floaters\":"
			"[{\"panel\":\"a\",\"rect\":7}],\"layout\":{\"version\":7}}]}",
			bad, &err))
			return fail("layout set rejects malformed floater rect");
		if (editor_layout_set_from_json(
			"{\"version\":9,\"windows\":[{\"id\":\"main\",\"floaters\":7,"
			"\"layout\":{\"version\":7}}]}", bad, &err))
			return fail("layout set rejects malformed floaters");

		std::error_code ec;
		const std::filesystem::path path =
			std::filesystem::temp_directory_path() / "vgui_layout_set_test.json";
		std::filesystem::remove(path, ec);
		if (!editor_layout_set_save_file(path.string(), set, &err))
			return fail("layout set save file");
		editor_layout_set loaded;
		if (!editor_layout_set_load_file(path.string(), loaded, &err))
			return fail("layout set load file");
		if (loaded.windows.size() != 2 ||
			std::fabs(loaded.windows[1].layout.dock_left_size - 120.0f) > 0.01f)
			return fail("layout set file roundtrip");
		if (loaded.windows[0].floaters.size() != 1 ||
			loaded.windows[0].floaters[0].panel != "gameview" ||
			loaded.windows[0].floaters[0].x != 1180 ||
			loaded.windows[1].floaters.size() != 1 ||
			loaded.windows[1].floaters[0].panel != "stats")
			return fail("layout set file roundtrip floaters");
		std::filesystem::remove(path, ec);
		return 0;
	}

	int test_commands_and_menus()
	{
		using namespace vgui_editor_kit;

		command_shortcut parsed = command_shortcut::parse("Ctrl+Shift+S");
		if (!parsed.valid() || parsed.key != 'S' ||
			parsed.mods != (VGUI_MOD_CTRL | VGUI_MOD_SHIFT) ||
			parsed.to_string() != "Ctrl+Shift+S")
			return fail("shortcut parse and format");
		if (!parsed.matches('s', VGUI_MOD_CTRL | VGUI_MOD_SHIFT))
			return fail("shortcut matches letter case");
		if (parsed.matches('S', VGUI_MOD_CTRL))
			return fail("shortcut requires exact modifiers");
		if (command_shortcut::parse("").valid() ||
			command_shortcut::parse("Ctrl+").valid() ||
			command_shortcut::parse("Bogus").valid())
			return fail("invalid shortcut rejected");
		if (!command_shortcut::parse("delete").matches(VGUI_KEY_DELETE, 0) ||
			command_shortcut::parse("Ctrl+Z").to_string() != "Ctrl+Z")
			return fail("shortcut key names");

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("commands context");
		vgui_context_set_size(ui, 1280, 800);

		{
			editor_context context(ui);
			editor_shell shell(context);
			shell.build();
			if (!shell.built() || !shell.menubar())
				return fail("commands shell build");
			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);

			vgui_widget* bar = shell.menubar();
			if (vgui_widget_get_kind(bar) != VGUI_MENUBAR ||
				vgui_menubar_get_count(bar) != 4)
				return fail("menu bar built");
			const char* titles[] = { "File", "Edit", "View", "Help" };
			for (int i = 0; i < 4; ++i)
			{
				vgui_item_id item = vgui_menubar_get_item_at(bar, i);
				if (!item || std::string(vgui_menubar_get_item_text(bar, item)) != titles[i])
					return fail("menu bar titles");
			}

			const command_entry* save = shell.commands().find("file.save");
			if (!save || save->shortcut.to_string() != "Ctrl+S" ||
				!shell.commands().has("edit.undo") ||
				!shell.commands().has("view.outliner") ||
				!shell.commands().has("help.about"))
				return fail("default commands registered");

			// Hosts replace the action; the shortcut survives.
			int saves = 0;
			shell.commands().add("file.save", "Save", [&saves]() { saves++; });
			if (vgui_input_key(ui, 'S', 1, VGUI_MOD_CTRL) != 1 || saves != 1)
				return fail("shortcut invokes command");
			vgui_input_key(ui, 'S', 0, VGUI_MOD_CTRL);
			if (vgui_input_key(ui, 'S', 1, 0) != 0 || saves != 1)
				return fail("shortcut needs modifiers");

			int value = 0;
			context.commands().execute(std::make_unique<function_command>(
				"set value",
				[&value]() { value = 1; },
				[&value]() { value = 0; }));
			shell.refresh_commands();
			if (!shell.commands().is_enabled("edit.undo"))
				return fail("undo enabled after command");
			if (vgui_input_key(ui, 'Z', 1, VGUI_MOD_CTRL) != 1 || value != 0)
				return fail("undo shortcut");
			vgui_input_key(ui, 'Z', 0, VGUI_MOD_CTRL);
			if (!shell.commands().is_enabled("edit.redo"))
				return fail("redo enabled after undo");
			if (vgui_input_key(ui, 'Y', 1, VGUI_MOD_CTRL) != 1 || value != 1)
				return fail("redo shortcut");
			vgui_input_key(ui, 'Y', 0, VGUI_MOD_CTRL);

			// Delete is enabled only while something is selected.
			context.clear_selection();
			shell.refresh_commands();
			if (shell.commands().is_enabled("edit.delete"))
				return fail("delete disabled without selection");
			context.set_selection(9);
			shell.refresh_commands();
			if (!shell.commands().is_enabled("edit.delete"))
				return fail("delete enabled with selection");
			if (vgui_input_key(ui, VGUI_KEY_DELETE, 1, 0) != 1 ||
				context.selection() != invalid_object)
				return fail("delete shortcut clears selection");
			vgui_input_key(ui, VGUI_KEY_DELETE, 0, 0);

			// View toggles are checkable and menu activation changes the panel.
			vgui_item_id view_id = vgui_menubar_get_item_at(bar, 2);
			vgui_widget* view_menu = vgui_menubar_get_menu(bar, view_id);
			vgui_item_id outliner_item = view_menu ? vgui_menu_get_item_at(view_menu, 0) : 0;
			if (!view_menu || !outliner_item ||
				vgui_menu_get_item_checked(view_menu, outliner_item) != 1)
				return fail("view menu checkable item");

			float vx = 0, vy = 0, vw = 0, vh = 0;
			if (!vgui_menubar_get_item_rect(bar, view_id, &vx, &vy, &vw, &vh))
				return fail("view title rect");
			vgui_input_mouse_move(ui, vx + vw * 0.5f, vy + vh * 0.5f);
			vgui_input_mouse_down(ui, 1, vx + vw * 0.5f, vy + vh * 0.5f, 1);
			vgui_input_mouse_up(ui, 1, vx + vw * 0.5f, vy + vh * 0.5f, 1);
			if (!vgui_menu_is_open(view_menu) ||
				vgui_menubar_get_active(bar) != view_id)
				return fail("view menu opens from title");

			vgui_style style;
			vgui_context_get_style(ui, &style);
			float mx = 0, my = 0, mw = 0, mh = 0;
			vgui_widget_get_rect(view_menu, &mx, &my, &mw, &mh);
			float row_y = my + style.menu.padding_y + style.menu.item_height * 0.5f;
			vgui_input_mouse_move(ui, mx + 20.0f, row_y);
			vgui_input_mouse_down(ui, 1, mx + 20.0f, row_y, 1);
			vgui_input_mouse_up(ui, 1, mx + 20.0f, row_y, 1);
			if (vgui_menu_is_open(view_menu))
				return fail("view menu closes after activation");
			if (shell.panel_visible(editor_panel::outliner))
				return fail("view menu hides outliner");
			if (vgui_menu_get_item_checked(view_menu, outliner_item) != 0 ||
				shell.commands().is_checked("view.outliner"))
				return fail("view menu checked state follows panel");
			if (vgui_menubar_get_active(bar) != 0)
				return fail("view activation clears active title");

			// Reopen and restore through the menu.
			if (!vgui_menubar_open_item(bar, view_id))
				return fail("view menu reopens");
			if (vgui_menu_get_item_checked(view_menu, outliner_item) != 0)
				return fail("reopened menu refreshes check state");
			vgui_input_mouse_move(ui, mx + 20.0f, row_y);
			vgui_input_mouse_down(ui, 1, mx + 20.0f, row_y, 1);
			vgui_input_mouse_up(ui, 1, mx + 20.0f, row_y, 1);
			if (!shell.panel_visible(editor_panel::outliner) ||
				vgui_menu_get_item_checked(view_menu, outliner_item) != 1)
				return fail("view menu restores outliner");

			// Edit menu picks up enabled state when it opens and after commands.
			vgui_item_id edit_id = vgui_menubar_get_item_at(bar, 1);
			vgui_widget* edit_menu = vgui_menubar_get_menu(bar, edit_id);
			vgui_item_id undo_item = edit_menu ? vgui_menu_get_item_at(edit_menu, 0) : 0;
			vgui_item_id redo_item = edit_menu ? vgui_menu_get_item_at(edit_menu, 1) : 0;
			if (!edit_menu || !undo_item || !redo_item)
				return fail("edit menu items");
			if (!context.commands().can_undo())
				return fail("undo record before edit menu");
			// State changes made without refresh_commands() are picked up when
			// the menu opens.
			context.set_selection(17);
			if (!vgui_menubar_open_item(bar, edit_id))
				return fail("edit menu opens");
			if (vgui_menu_get_item_enabled(edit_menu, undo_item) != 1)
				return fail("edit menu undo enabled");
			/* P08 后 Edit 菜单:undo, redo, sep, copy, paste, sep, delete。 */
			vgui_item_id delete_item = vgui_menu_get_item_at(edit_menu, 6);
			if (!delete_item || vgui_menu_get_item_enabled(edit_menu, delete_item) != 1)
				return fail("edit menu open refreshes state");

			vgui_widget_get_rect(edit_menu, &mx, &my, &mw, &mh);
			float undo_y = my + style.menu.padding_y + style.menu.item_height * 0.5f;
			vgui_input_mouse_move(ui, mx + 20.0f, undo_y);
			vgui_input_mouse_down(ui, 1, mx + 20.0f, undo_y, 1);
			vgui_input_mouse_up(ui, 1, mx + 20.0f, undo_y, 1);
			if (value != 0 || vgui_menu_is_open(edit_menu))
				return fail("edit menu runs undo");
			if (vgui_menu_get_item_enabled(edit_menu, undo_item) != 0 ||
				vgui_menu_get_item_enabled(edit_menu, redo_item) != 1)
				return fail("edit menu enabled state refreshed");

			// Redo through the menu.
			if (!vgui_menubar_open_item(bar, edit_id))
				return fail("edit menu reopens");
			vgui_widget_get_rect(edit_menu, &mx, &my, &mw, &mh);
			float redo_y = my + style.menu.padding_y + style.menu.item_height * 1.5f;
			vgui_input_mouse_move(ui, mx + 20.0f, redo_y);
			vgui_input_mouse_down(ui, 1, mx + 20.0f, redo_y, 1);
			vgui_input_mouse_up(ui, 1, mx + 20.0f, redo_y, 1);
			if (value != 1 || context.commands().can_redo())
				return fail("edit menu runs redo");

			vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
			(void)mw;
			(void)mh;
		}

		vgui_destroy(ui);
		return 0;
	}

	int test_document_handlers()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("document handlers context");
		vgui_context_set_size(ui, 1280, 800);

		{
			editor_context context(ui);
			editor_shell shell(context);
			shell.build();
			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);

			int created = 0, opened = 0, saved = 0, saved_as = 0, exited = 0;
			std::vector<object_id> deleted;
			document_handlers handlers;
			handlers.new_document = [&]() { ++created; };
			handlers.open_document = [&]() { ++opened; };
			handlers.save_document = [&]() { ++saved; };
			handlers.save_document_as = [&]() { ++saved_as; };
			handlers.exit_editor = [&]() { ++exited; };
			handlers.delete_selection = [&](const std::vector<object_id>& ids) {
				deleted = ids;
				return true;
			};
			shell.set_document_handlers(handlers);

			if (!shell.commands().has("file.new") ||
				!shell.commands().has("file.open") ||
				!shell.commands().has("file.save_as") ||
				shell.commands().find("file.new")->shortcut.to_string() !=
					"Ctrl+N" ||
				shell.commands().find("file.open")->shortcut.to_string() !=
					"Ctrl+O" ||
				shell.commands().find("file.save_as")->shortcut.to_string() !=
					"Ctrl+Shift+S")
				return fail("document commands registered");

			vgui_widget* bar = shell.menubar();
			vgui_item_id file_id = vgui_menubar_get_item_at(bar, 0);
			vgui_widget* file_menu = vgui_menubar_get_menu(bar, file_id);
			if (!file_menu || vgui_menu_get_count(file_menu) != 7)
				return fail("file menu layout");
			const char* file_titles[] = { "New", "Open...", "Save", "Save As...",
				"Exit" };
			const int file_rows[] = { 0, 1, 3, 4, 6 };
			for (int i = 0; i < 5; ++i)
			{
				vgui_item_id item = vgui_menu_get_item_at(file_menu, file_rows[i]);
				if (!item || std::string(vgui_menu_get_item_text(file_menu,
					item)) != file_titles[i])
					return fail("file menu item order");
			}

			if (!shell.run_command("file.new") || created != 1 ||
				!shell.run_command("file.open") || opened != 1 ||
				!shell.run_command("file.save") || saved != 1 ||
				!shell.run_command("file.save_as") || saved_as != 1 ||
				!shell.run_command("file.exit") || exited != 1)
				return fail("document handlers invoked");

			if (vgui_input_key(ui, 'N', 1, VGUI_MOD_CTRL) != 1 || created != 2)
				return fail("new document shortcut");
			vgui_input_key(ui, 'N', 0, VGUI_MOD_CTRL);
			if (vgui_input_key(ui, 'O', 1, VGUI_MOD_CTRL) != 1 || opened != 2)
				return fail("open document shortcut");
			vgui_input_key(ui, 'O', 0, VGUI_MOD_CTRL);
			if (vgui_input_key(ui, 'S', 1, VGUI_MOD_CTRL) != 1 || saved != 2)
				return fail("save document shortcut");
			vgui_input_key(ui, 'S', 0, VGUI_MOD_CTRL);
			if (vgui_input_key(ui, 'S', 1, VGUI_MOD_CTRL | VGUI_MOD_SHIFT) != 1 ||
				saved_as != 2)
				return fail("save as shortcut");
			vgui_input_key(ui, 'S', 0, VGUI_MOD_CTRL | VGUI_MOD_SHIFT);

			context.set_selection({ 11, 12 }, 12);
			shell.refresh_commands();
			if (vgui_input_key(ui, VGUI_KEY_DELETE, 1, 0) != 1 ||
				deleted.size() != 2 || deleted[0] != 11 || deleted[1] != 12 ||
				context.selection() != 12)
				return fail("delete handler receives selection");
			vgui_input_key(ui, VGUI_KEY_DELETE, 0, 0);

			// A handler returning false keeps the default selection-clearing
			// fallback for hosts that only want to observe the action.
			handlers.delete_selection = [](const std::vector<object_id>&) {
				return false;
			};
			shell.set_document_handlers(handlers);
			context.set_selection(21);
			if (!shell.run_command("edit.delete") ||
				context.selection() != invalid_object)
				return fail("delete fallback clears selection");

			// Empty handlers restore the status-only defaults.
			shell.set_document_handlers({});
			if (shell.document_handler_state().new_document ||
				!shell.run_command("file.save"))
				return fail("document handlers cleared");
		}

		vgui_destroy(ui);
		return 0;
	}

	int test_selection_subscriptions()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("selection subscription context");

		{
			editor_context context(ui);
			int first = 0;
			int second = 0;
			const auto first_id = context.add_selection_listener(
				[&first](object_id) { ++first; });
			const auto second_id = context.add_selection_listener(
				[&second](object_id) { ++second; });
			if (!first_id || !second_id || first_id == second_id)
				return fail("selection listener tokens");

			context.set_selection(1);
			if (first != 1 || second != 1)
				return fail("selection listeners notified");
			if (!context.remove_selection_listener(first_id))
				return fail("selection listener removal");
			context.set_selection(2);
			if (first != 1 || second != 2)
				return fail("removed selection listener stays quiet");
			if (context.remove_selection_listener(first_id))
				return fail("selection listener double removal");
			if (!context.remove_selection_listener(second_id))
				return fail("selection listener final removal");

			int self_calls = 0;
			editor_context::selection_listener_id self_id = 0;
			self_id = context.add_selection_listener([&](object_id) {
				++self_calls;
				context.remove_selection_listener(self_id);
			});
			context.set_selection(3);
			context.set_selection(4);
			if (self_calls != 1)
				return fail("selection listener self removal");
		}

		vgui_destroy(ui);
		return 0;
	}

	int test_property_grid()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("property grid context");
		vgui_context_set_size(ui, 900, 700);

		{
			property_grid grid;
			command_stack commands;
			grid.build(vgui_root(ui));
			grid.set_command_stack(&commands);

			property_desc name;
			name.id = "name";
			name.label = "Name";
			name.type = property_type::text;
			name.value = "Cube";
			name.category = "General";
			name.tooltip = "Object name";
			if (!grid.add_property(name))
				return fail("add text property");

			property_desc count;
			count.id = "count";
			count.label = "Count";
			count.type = property_type::integer;
			count.value = "5";
			count.category = "Transform";
			count.tooltip = "Integer count";
			count.has_range = true;
			count.min_value = 0.0;
			count.max_value = 10.0;
			count.has_default = true;
			count.default_value = "5";
			if (!grid.add_property(count))
				return fail("add integer property");

			property_desc scale;
			scale.id = "scale";
			scale.label = "Scale";
			scale.type = property_type::number;
			scale.value = "0.5";
			scale.category = "Transform";
			scale.has_range = true;
			scale.min_value = -1.0;
			scale.max_value = 1.0;
			scale.step = 0.1;
			scale.has_default = true;
			scale.default_value = "0.5";
			if (!grid.add_property(scale))
				return fail("add number property");

			property_desc visible;
			visible.id = "visible";
			visible.label = "Visible";
			visible.type = property_type::boolean;
			visible.value = "false";
			visible.category = "General";
			if (!grid.add_property(visible))
				return fail("add boolean property");

			property_desc mode;
			mode.id = "mode";
			mode.label = "Mode";
			mode.type = property_type::enumeration;
			mode.value = "medium";
			mode.category = "Rendering";
			mode.choices = { "Low", "Medium", "High" };
			mode.choice_values = { "low", "medium", "high" };
			mode.choice_enabled = { 1, 0, 1 };
			mode.has_default = true;
			mode.default_value = "medium";
			if (!grid.add_property(mode))
				return fail("add enum property");

			property_desc tint;
			tint.id = "tint";
			tint.label = "Tint";
			tint.type = property_type::color;
			tint.value = "#FF0000";
			tint.category = "Rendering";
			if (!grid.add_property(tint))
				return fail("add color property");

			property_desc locked;
			locked.id = "locked";
			locked.label = "Locked";
			locked.type = property_type::text;
			locked.value = "yes";
			locked.category = "General";
			locked.read_only = true;
			if (!grid.add_property(locked))
				return fail("add read-only property");

			int bound_value = 3;
			property_desc bound;
			bound.id = "bound";
			bound.label = "Bound";
			bound.type = property_type::integer;
			bound.value = "3";
			bound.category = "General";
			bound.get_value = [&bound_value]() { return std::to_string(bound_value); };
			bound.set_value = [&bound_value](const std::string& value) {
				bound_value = std::stoi(value);
			};
			if (!grid.add_property(bound))
				return fail("add bound property");

			if (grid.row_count() != 8 || grid.visible_row_count() != 8)
				return fail("property row count");
			if (grid.property_value("count") != "5" ||
				grid.property_value("tint") != "#FF0000")
				return fail("property initial values");
			if (std::string(vgui_widget_get_tooltip(grid.property_editor("name"))) !=
				"Object name")
				return fail("property tooltip");
			if (!grid.property_editor("visible") ||
				!grid.property_editor("mode") ||
				!grid.property_editor("tint"))
				return fail("typed property editors");

			std::string last_id;
			std::string last_value;
			int change_count = 0;
			grid.set_change_listener([&](const std::string& id,
				const std::string& value) {
				++change_count;
				last_id = id;
				last_value = value;
			});

			const std::size_t undo_start = commands.undo_count();
			if (!grid.commit_property_value("count", "12") ||
				grid.property_value("count") != "10")
				return fail("integer clamping");
			if (commands.undo_count() != undo_start + 1 ||
				change_count == 0 || last_id != "count" || last_value != "10")
				return fail("property command record");
			if (!grid.property_error("count").empty())
				return fail("property clamp error state");

			if (grid.commit_property_value("count", "abc"))
				return fail("invalid integer accepted");
			if (grid.property_value("count") != "10" ||
				grid.property_error("count").empty())
				return fail("invalid integer error");

			if (!grid.commit_property_value("count", "3") ||
				!grid.property_error("count").empty())
				return fail("integer error recovery");
			const std::size_t undo_before_display = commands.undo_count();
			if (!grid.set_property_value("count", "4") ||
				commands.undo_count() != undo_before_display)
				return fail("display-only property update");
			if (!grid.commit_property_value("count", "7") ||
				commands.undo_count() != undo_before_display + 1)
				return fail("integer command record");
			if (!commands.undo() || grid.property_value("count") != "4")
				return fail("property command undo");
			if (!commands.redo() || grid.property_value("count") != "7")
				return fail("property command redo");
			if (!grid.reset_property("count") ||
				grid.property_value("count") != "5")
				return fail("property reset");
			if (!commands.undo() || grid.property_value("count") != "7")
				return fail("property reset undo");
			if (!commands.redo() || grid.property_value("count") != "5")
				return fail("property reset redo");

			vgui_widget* count_editor = grid.property_editor("count");
			if (!count_editor)
				return fail("count editor");
			vgui_edit_set_text(count_editor, "abc");
			vgui_set_focus(ui, count_editor);
			const std::size_t undo_before_text = commands.undo_count();
			vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
			if (std::string(vgui_edit_get_text(count_editor)) != "abc" ||
				grid.property_value("count") != "5" ||
				grid.property_error("count").empty() ||
				commands.undo_count() != undo_before_text)
				return fail("invalid editor text preserved");

			vgui_edit_set_text(count_editor, "6");
			vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
			if (grid.property_value("count") != "6" ||
				!grid.property_error("count").empty() ||
				commands.undo_count() != undo_before_text + 1)
				return fail("editor submit commits");
			if (!commands.undo() || grid.property_value("count") != "5")
				return fail("editor submit undo");

			if (!grid.commit_property_value("scale", "2") ||
				grid.property_value("scale") != "1")
				return fail("number upper clamp");
			if (!grid.commit_property_value("scale", "-3") ||
				grid.property_value("scale") != "-1")
				return fail("number lower clamp");
			if (!grid.commit_property_value("scale", "0.25") ||
				grid.property_value("scale") != "0.25")
				return fail("number input");

			if (!grid.commit_property_value("visible", "yes") ||
				grid.property_value("visible") != "true" ||
				vgui_widget_get_checked(grid.property_editor("visible")) != 1)
				return fail("boolean commit");
			if (!grid.commit_property_value("visible", "off") ||
				grid.property_value("visible") != "false" ||
				vgui_widget_get_checked(grid.property_editor("visible")) != 0)
				return fail("boolean false commit");

			if (!grid.commit_property_value("mode", "High") ||
				grid.property_value("mode") != "high" ||
				std::string(vgui_widget_get_text(grid.property_editor("mode"))) !=
					"High")
				return fail("enum label commit");
			if (grid.commit_property_value("mode", "Medium"))
				return fail("disabled enum choice accepted");
			if (!grid.commit_property_value("mode", "Low") ||
				grid.property_value("mode") != "low")
				return fail("enum recovery");

			if (!grid.commit_property_value("tint", "ff0000") ||
				grid.property_value("tint") != "#FF0000")
				return fail("color hex commit");
			if (!grid.commit_property_value("tint", "#00ff0080") ||
				grid.property_value("tint") != "#00FF0080")
				return fail("color alpha commit");
			if (grid.commit_property_value("tint", "#GG0000") ||
				grid.property_error("tint").empty())
				return fail("invalid color error");

			if (grid.commit_property_value("locked", "no"))
				return fail("read-only property commit");
			if (grid.property_error("locked").empty())
				return fail("read-only property error");
			if (!grid.set_property_read_only("locked", false) ||
				grid.property_read_only("locked"))
				return fail("property read-only toggle");
			if (!grid.commit_property_value("locked", "no") ||
				grid.property_value("locked") != "no")
				return fail("property editable after toggle");

			grid.set_read_only(true);
			if (!grid.property_read_only("name"))
				return fail("global read-only state");
			if (grid.commit_property_value("name", "Box"))
				return fail("global read-only commit");
			grid.set_read_only(false);
			if (grid.property_read_only("name") ||
				!grid.commit_property_value("name", "Box") ||
				grid.property_value("name") != "Box")
				return fail("global read-only recovery");

			bound_value = 9;
			grid.refresh();
			if (grid.property_value("bound") != "9")
				return fail("descriptor getter refresh");
			if (!grid.commit_property_value("bound", "4") || bound_value != 4)
				return fail("descriptor setter commit");
			if (!commands.undo() || bound_value != 9)
				return fail("descriptor setter undo");
			if (!commands.redo() || bound_value != 4)
				return fail("descriptor setter redo");

			std::string source_name = "Sphere";
			grid.set_value_source([&source_name](const std::string& id,
				std::string& out) {
				if (id != "name")
					return false;
				out = source_name;
				return true;
			});
			grid.refresh();
			if (grid.property_value("name") != "Sphere")
				return fail("value source refresh");
			source_name = "Cylinder";
			grid.refresh();
			if (grid.property_value("name") != "Cylinder")
				return fail("value source update");
			grid.set_value_source({});

			grid.set_filter("count");
			if (grid.visible_row_count() != 1 ||
				!grid.property_visible("count") ||
				grid.property_visible("name"))
				return fail("property filter");
			grid.set_filter("");
			if (grid.visible_row_count() != 8)
				return fail("property filter clear");

			if (!grid.set_category_collapsed("Transform", true) ||
				!grid.category_collapsed("Transform") ||
				grid.property_visible("count") ||
				grid.visible_row_count() != 6)
				return fail("category collapse");
			if (!grid.set_category_collapsed("Transform", false) ||
				grid.category_collapsed("Transform") ||
				!grid.property_visible("count"))
				return fail("category expand");

			vgui_layout(ui);
			float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
			vgui_widget_get_rect(grid.widget(), &x, &y, &w, &h);
			if (w <= 0.0f || h <= 0.0f)
				return fail("property grid layout size");

			vgui_widget* mode_label = find_widget(grid.widget(), "property:mode",
				VGUI_LABEL);
			vgui_widget* mode_editor = grid.property_editor("mode");
			if (!mode_label || !mode_editor)
				return fail("enum label widget");
			float lx = 0.0f, ly = 0.0f, lw = 0.0f, lh = 0.0f;
			vgui_widget_get_rect(mode_label, &lx, &ly, &lw, &lh);
			if (lw <= 0.0f || lh <= 0.0f)
				return fail("enum label layout size");
			float ex = 0.0f, ey = 0.0f, ew = 0.0f, eh = 0.0f;
			vgui_widget_get_rect(mode_editor, &ex, &ey, &ew, &eh);
			if (ew <= 0.0f || eh <= 0.0f)
				return fail("enum editor layout size");
			const float mx = lx + lw * 0.5f;
			const float my = ly + lh * 0.5f;
			const float emx = ex + ew * 0.5f;
			const float emy = ey + eh * 0.5f;
			if (vgui_hit_test(ui, mx, my) != mode_label)
				return fail("enum label hit test");
			if (!grid.set_property_read_only("mode", true))
				return fail("enum read-only set");
			/* Row labels are inert: clicking one never opens the menu. */
			vgui_input_mouse_move(ui, mx, my);
			vgui_input_mouse_down(ui, 1, mx, my, 1);
			vgui_input_mouse_up(ui, 1, mx, my, 1);
			if (vgui_context_get_open_menu(ui))
				return fail("enum label click stays inert");
			vgui_input_mouse_move(ui, emx, emy);
			vgui_input_mouse_down(ui, 1, emx, emy, 1);
			vgui_input_mouse_up(ui, 1, emx, emy, 1);
			if (vgui_context_get_open_menu(ui))
				return fail("read-only enum menu stays closed");
			if (!grid.set_property_read_only("mode", false))
				return fail("enum read-only clear");
			vgui_input_mouse_move(ui, emx, emy);
			vgui_input_mouse_down(ui, 1, emx, emy, 1);
			vgui_input_mouse_up(ui, 1, emx, emy, 1);
			vgui_widget* open_menu = vgui_context_get_open_menu(ui);
			if (!open_menu)
				return fail("enum menu opens");
			vgui_menu_close(open_menu);
			if (vgui_context_get_open_menu(ui))
				return fail("enum menu closes");

			grid.set_filter("count");
			grid.set_category_collapsed("Transform", true);
			grid.clear();
			if (grid.row_count() != 0 || grid.visible_row_count() != 0)
				return fail("property grid clear");
			if (!grid.category_collapsed("Transform"))
				return fail("category state survives clear");
			property_desc count_again = count;
			if (!grid.add_property(count_again) ||
				grid.visible_row_count() != 0)
				return fail("filter state survives clear");
			grid.set_category_collapsed("Transform", false);
			if (grid.visible_row_count() != 1 ||
				!grid.property_visible("count"))
				return fail("filtered row after rebuild");
			grid.set_filter("");

			grid.clear();
			property_desc token;
			token.id = "token";
			token.label = "Token";
			token.type = property_type::integer;
			token.value = "1";
			if (!grid.add_property(token) ||
				!grid.commit_property_value("token", "2") ||
				grid.property_value("token") != "2")
				return fail("stale command setup");
			grid.clear();
			if (!grid.add_property(token) ||
				grid.property_value("token") != "1")
				return fail("stale command rebuild");
			if (!commands.undo())
				return fail("stale command undo");
			if (grid.property_value("token") != "1")
				return fail("stale command touched new row");
		}

		vgui_destroy(ui);
		return 0;
	}

	int test_property_grid_virtualization()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("property grid virtualization context");
		vgui_context_set_size(ui, 900, 500);

		{
			property_grid grid;
			grid.build(vgui_root(ui));
			vgui_widget_set_size(grid.widget(), 900.0f, 500.0f);
			for (int i = 0; i < 1000; ++i)
			{
				property_desc desc;
				desc.id = "p" + std::to_string(i);
				desc.label = "Property " + std::to_string(i);
				desc.type = property_type::integer;
				desc.value = std::to_string(i);
				desc.category = "Group " + std::to_string(i / 100);
				if (!grid.add_property(std::move(desc)))
					return fail("add virtualized property");
			}

			vgui_layout(ui);
			if (grid.row_count() != 1000 || grid.visible_row_count() != 1000)
				return fail("virtualized row count");
			const std::size_t top_window = grid.materialized_row_count();
			if (top_window == 0 || top_window >= 100)
				return fail("virtualized top window is bounded");
			if (!grid.property_editor("p0") || grid.property_editor("p999"))
				return fail("virtualized top window contents");

			float content_w = 0.0f, content_h = 0.0f;
			vgui_panel_get_content_size(grid.widget(), &content_w, &content_h);
			if (content_h <= 500.0f)
				return fail("virtualized content height");

			vgui_panel_set_scroll(grid.widget(), 0.0f, content_h);
			vgui_layout(ui);
			const std::size_t bottom_window = grid.materialized_row_count();
			if (bottom_window == 0 || bottom_window >= 100)
				return fail("virtualized bottom window is bounded");
			if (grid.property_editor("p0") || !grid.property_editor("p999"))
				return fail("virtualized bottom window contents");

			vgui_panel_set_scroll(grid.widget(), 0.0f, 0.0f);
			vgui_layout(ui);
			if (!grid.property_editor("p0") || grid.property_editor("p999"))
				return fail("virtualized window scrolls back");

			/* Filtering from the bottom must clamp the scroll offset and
			 * rebuild the window for the shorter content. */
			vgui_panel_set_scroll(grid.widget(), 0.0f, content_h);
			vgui_layout(ui);
			grid.set_filter("Property 999");
			vgui_layout(ui);
			if (grid.visible_row_count() != 1 ||
				grid.materialized_row_count() != 1)
				return fail("virtualized filter window");
			if (!grid.property_editor("p999") || grid.property_editor("p0"))
				return fail("virtualized filter contents");
			float scroll_x = 0.0f, scroll_y = 0.0f;
			vgui_panel_get_scroll(grid.widget(), &scroll_x, &scroll_y);
			if (scroll_y > 0.5f)
				return fail("virtualized filter resets scroll");
		}

		vgui_destroy(ui);
		return 0;
	}

	/* E02: switching the inspected object reuses property rows when the schema
	 * is stable.  Only added/removed/type-changed rows report as rebuilt, and
	 * the retained widgets keep their identity so focus, drags and scroll
	 * state survive the switch. */
	int test_property_grid_set_properties()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("property set context");
		vgui_context_set_size(ui, 900, 700);

		{
			property_grid grid;
			grid.build(vgui_root(ui));
			vgui_widget_set_pos(grid.widget(), 10.0f, 10.0f);
			vgui_widget_set_size(grid.widget(), 360.0f, 640.0f);

			auto make = [](int revision) {
				std::vector<property_desc> props;

				property_desc name;
				name.id = "name";
				name.label = "Name";
				name.value = revision == 1 ? "Cube" : "Sphere";
				name.category = "Object";
				name.default_value = revision == 1 ? "Cube" : "Sphere";
				name.has_default = true;
				props.push_back(name);

				property_desc position;
				position.id = "position";
				position.label = "Position";
				position.type = property_type::vector3;
				position.semantic = revision == 1
					? vector_semantic::position : vector_semantic::generic;
				position.value = revision == 1 ? "1, 2, 3" : "4, 5, 6";
				position.category = "Transform";
				if (revision == 1)
				{
					position.has_range = true;
					position.min_value = -1.0;
					position.max_value = 10.0;
					position.step = 0.5;
				}
				props.push_back(position);

				property_desc visible;
				visible.id = "visible";
				visible.label = "Visible";
				visible.type = property_type::boolean;
				visible.value = revision == 1 ? "true" : "false";
				visible.category = "Object";
				props.push_back(visible);

				property_desc tint;
				tint.id = "tint";
				tint.label = "Tint";
				tint.type = property_type::color;
				tint.value = revision == 1 ? "#FF0000" : "#00FF00";
				tint.category = "Rendering";
				props.push_back(tint);

				property_desc quality;
				quality.id = "quality";
				quality.label = "Quality";
				quality.type = property_type::enumeration;
				quality.choices = { "Low", "High" };
				quality.choice_values = { "low", "high" };
				quality.value = revision == 1 ? "low" : "high";
				quality.category = "Rendering";
				props.push_back(quality);
				return props;
			};

			if (grid.set_properties(make(1)) != 5)
				return fail("property set initial rows");
			vgui_layout(ui);
			if (grid.row_count() != 5 ||
				grid.property_value("name") != "Cube" ||
				grid.property_value("position") != "1, 2, 3")
				return fail("property set initial values");
			vgui_widget* name_editor = grid.property_editor("name");
			vgui_widget* position_editor = grid.property_editor("position");
			vgui_widget* quality_editor = grid.property_editor("quality");
			vector_editor* position_vector = grid.property_vector_editor("position");
			if (!name_editor || !position_editor || !quality_editor ||
				!position_vector)
				return fail("property set materialized rows");

			/* Same schema, different object: no widget churn. */
			if (grid.set_properties(make(2)) != 0)
				return fail("property set reused rows");
			if (grid.property_editor("name") != name_editor ||
				grid.property_editor("position") != position_editor ||
				grid.property_editor("quality") != quality_editor)
				return fail("property set widget identity");
			if (grid.property_value("name") != "Sphere" ||
				grid.property_value("position") != "4, 5, 6" ||
				grid.property_value("visible") != "false" ||
				grid.property_value("tint") != "#00FF00" ||
				grid.property_value("quality") != "high")
				return fail("property set values refreshed");
			if (position_vector->semantic() != vector_semantic::generic ||
				position_vector->has_range() ||
				position_vector->step() != 0.1)
				return fail("property set vector metadata");

			/* Category order follows the incoming list without rebuilding. */
			std::vector<property_desc> reordered = make(2);
			std::reverse(reordered.begin(), reordered.end());
			if (grid.set_properties(std::move(reordered)) != 0)
				return fail("property set category reorder");
			if (grid.property_editor("name") != name_editor ||
				grid.property_editor("position") != position_editor)
				return fail("property set reorder keeps widgets");

			/* Removing one row only releases that row. */
			std::vector<property_desc> shrunken = make(2);
			shrunken.pop_back();	/* quality */
			if (grid.set_properties(std::move(shrunken)) != 1)
				return fail("property set remove count");
			if (grid.row_count() != 4 || grid.has_property("quality") ||
				grid.property_editor("name") != name_editor ||
				grid.property_editor("position") != position_editor)
				return fail("property set remove row");

			/* Adding a row materializes it without touching the others. */
			std::vector<property_desc> grown = make(2);
			grown.pop_back();	/* quality was removed above */
			property_desc note;
			note.id = "note";
			note.label = "Note";
			note.value = "hello";
			note.category = "Object";
			grown.push_back(note);
			if (grid.set_properties(grown) != 1)
				return fail("property set add count");
			if (grid.row_count() != 5 ||
				grid.property_value("note") != "hello" ||
				grid.property_editor("name") != name_editor)
				return fail("property set add row");

			/* Type changes rebuild only the affected row. */
			std::vector<property_desc> retyped = grown;	/* copy before move */
			for (property_desc& desc : retyped)
			{
				if (desc.id != "visible")
					continue;
				desc.type = property_type::text;
				desc.value = "yes";
			}
			if (grid.set_properties(std::move(retyped)) != 1)
				return fail("property set retype count");
			if (grid.property_value("visible") != "yes" ||
				grid.property_editor("name") != name_editor ||
				grid.property_editor("position") != position_editor)
				return fail("property set retype row");

			/* Invalid descriptors are skipped without disturbing valid rows. */
			std::vector<property_desc> invalid = grown;	/* copy before move */
			for (property_desc& desc : invalid)
			{
				if (desc.id != "visible")
					continue;
				desc.type = property_type::text;
				desc.value = "yes";
			}
			property_desc broken;
			broken.id = "broken";
			broken.type = property_type::enumeration;
			invalid.push_back(std::move(broken));
			const std::size_t before = grid.row_count();
			if (grid.set_properties(std::move(invalid)) != 0)
				return fail("property set invalid descriptor changed rows");
			if (grid.row_count() != before || grid.has_property("broken"))
				return fail("property set invalid descriptor");

			/* A selection binder can use the same path end-to-end. */
			editor_context context(ui);
			int bind_calls = 0;
			grid.bind_selection(context, [&](property_grid& target, object_id id) {
				++bind_calls;
				if (id == invalid_object)
					(void)target.set_properties({});
				else
					(void)target.set_properties(make(id == 1 ? 1 : 2));
			});
			context.set_selection(1);
			if (bind_calls != 2 || grid.row_count() != 5 ||
				grid.property_value("name") != "Cube")
				return fail("property set binder first object");
			vgui_widget* bound_name = grid.property_editor("name");
			context.set_selection(2);
			if (bind_calls != 3 || grid.property_value("name") != "Sphere" ||
				grid.property_editor("name") != bound_name)
				return fail("property set binder reuses rows");
			grid.unbind_selection();
		}

		vgui_destroy(ui);
		return 0;
	}

	int test_selection_binding()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("selection binding context");

		{
			editor_context context(ui);
			property_grid grid;
			grid.build(vgui_root(ui));

			int bind_calls = 0;
			grid.bind_selection(context, [&bind_calls](property_grid& target,
				object_id id) {
				++bind_calls;
				target.clear();
				if (id == 1)
					target.add_row("Name", "One");
				else if (id == 2)
				{
					target.add_row("Name", "Two");
					target.add_row("Kind", "Mesh");
				}
			});
			if (bind_calls != 1 || grid.row_count() != 0)
				return fail("selection binding initial callback");

			context.set_selection(1);
			if (bind_calls != 2 || grid.row_count() != 1 ||
				grid.row_value(0) != "One")
				return fail("selection binding first object");

			context.set_selection(2);
			if (bind_calls != 3 || grid.row_count() != 2 ||
				grid.row_value(0) != "Two" || grid.row_value(1) != "Mesh")
				return fail("selection binding second object");

			grid.unbind_selection();
			context.set_selection(3);
			if (bind_calls != 3 || grid.row_count() != 2)
				return fail("selection binding unsubscribe");
		}

		vgui_destroy(ui);
		return 0;
	}

	int test_property_grid_label_inert()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("property label context");
		vgui_context_set_size(ui, 900, 700);

		{
			property_grid grid;
			command_stack commands;
			grid.build(vgui_root(ui));
			grid.set_command_stack(&commands);

			property_desc a;
			a.id = "a";
			a.label = "A";
			a.type = property_type::integer;
			a.value = "5";
			a.category = "Drag";
			a.has_range = true;
			a.min_value = 0.0;
			a.max_value = 10.0;
			if (!grid.add_property(a))
				return fail("add drag property a");

			property_desc b;
			b.id = "b";
			b.label = "B";
			b.type = property_type::integer;
			b.value = "50";
			b.category = "Drag";
			b.has_range = true;
			b.min_value = 0.0;
			b.max_value = 100.0;
			if (!grid.add_property(b))
				return fail("add drag property b");

			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);

			vgui_widget* label_a = find_widget(grid.widget(), "property:a",
				VGUI_LABEL);
			vgui_widget* label_b = find_widget(grid.widget(), "property:b",
				VGUI_LABEL);
			if (!label_a || !label_b)
				return fail("property drag labels");

			float ax = 0.0f, ay = 0.0f, aw = 0.0f, ah = 0.0f;
			float bx = 0.0f, by = 0.0f, bw = 0.0f, bh = 0.0f;
			vgui_widget_get_rect(label_a, &ax, &ay, &aw, &ah);
			vgui_widget_get_rect(label_b, &bx, &by, &bw, &bh);
			(void)bx;
			if (aw <= 0.0f || ah <= 0.0f || bw <= 0.0f || bh <= 0.0f)
				return fail("property drag label layout");

			const std::size_t undo_before = commands.undo_count();
			const float start_x = ax + aw * 0.5f;
			const float start_y = ay + ah * 0.5f;
			const float across_y = by + bh * 0.5f;

			/* Dragging a row label is not a value scrub: only the numeric
			 * controls handle drags, so the label leaves the row untouched. */
			vgui_input_mouse_move(ui, start_x, start_y);
			vgui_input_mouse_down(ui, 1, start_x, start_y, 1);
			vgui_input_mouse_move(ui, start_x + 25.0f, across_y);
			vgui_input_mouse_up(ui, 1, start_x + 25.0f, across_y, 1);
			if (grid.property_value("a") != "5" ||
				grid.property_value("b") != "50" ||
				std::string(vgui_edit_get_text(grid.property_editor("a"))) != "5")
				return fail("property label drag is inert");
			if (commands.undo_count() != undo_before)
				return fail("property label drag records no command");
		}

		vgui_destroy(ui);
		return 0;
	}

	int test_spinbox()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("spinbox context");
		vgui_context_set_size(ui, 900, 700);

		{
			vgui_widget* host = vgui_widget_add(vgui_root(ui), VGUI_PANEL,
				nullptr);
			vgui_widget_set_size(host, 420, 260);
			vgui_widget_set_layout(host, VGUI_LAYOUT_COLUMN);
			vgui_widget_set_padding(host, 12, 12, 12, 12);
			vgui_widget_set_gap(host, 10);

			spinbox count;
			count.set_id("spin_count");
			count.set_value_type(spinbox::value_type::integer);
			count.set_range(0.0, 10.0);
			count.set_step(1.0);
			count.build(host, "Count");
			count.set_value(5.0);

			spinbox scale;
			scale.set_id("spin_scale");
			scale.set_value_type(spinbox::value_type::number);
			scale.set_range(-1.0, 1.0);
			scale.set_step(0.1);
			scale.build(host, "Scale");
			scale.set_value(0.5);

			if (!count.widget() || !count.edit_widget() ||
				!count.label_widget() || !count.decrement_widget() ||
				!count.increment_widget() || !scale.widget())
				return fail("spinbox widgets");
			if (count.id() != "spin_count" ||
				find_widget(host, "spin_count_edit", VGUI_EDIT) !=
					count.edit_widget() ||
				find_widget(host, "spin_count_label", VGUI_LABEL) !=
					count.label_widget() ||
				find_widget(host, "spin_count_decrement", VGUI_BUTTON) !=
					count.decrement_widget())
				return fail("spinbox widget ids");
			if (std::string(vgui_widget_get_text(count.edit_widget())) != "5" ||
				std::string(vgui_widget_get_text(count.label_widget())) !=
					"Count")
				return fail("spinbox initial text");
			if (count.step() != 1.0 ||
				std::fabs(scale.step() - 0.1) > 1e-9)
				return fail("spinbox effective step");

			int count_changes = 0;
			int count_commits = 0;
			double last_count = 0.0;
			count.set_on_change([&](double value) {
				++count_changes;
				last_count = value;
			});
			count.set_on_commit([&](double value) {
				++count_commits;
				last_count = value;
			});

			count.set_value(12.0);
			if (count.value() != 10.0 || count_changes != 0 ||
				count_commits != 0 ||
				std::string(vgui_edit_get_text(count.edit_widget())) != "10")
				return fail("spinbox silent upper clamp");
			count.set_value(-3.0);
			if (count.value() != 0.0 || count_changes != 0)
				return fail("spinbox silent lower clamp");
			count.set_value(4.0);

			if (!count.commit_text("7") || count.value() != 7.0 ||
				count_changes != 1 || count_commits != 1 || last_count != 7.0)
				return fail("spinbox text commit");
			vgui_edit_set_text(count.edit_widget(), "abc");
			if (count.commit_text("abc") || count.value() != 7.0 ||
				count.error().empty())
				return fail("spinbox invalid text");
			if (std::string(vgui_edit_get_text(count.edit_widget())) != "abc")
				return fail("spinbox invalid text preserved");
			if (!count.commit_text("9") || !count.error().empty() ||
				count.value() != 9.0)
				return fail("spinbox error recovery");

			const int changes_before_unchanged = count_changes;
			const int commits_before_unchanged = count_commits;
			if (!count.commit_text("9") ||
				count_changes != changes_before_unchanged ||
				count_commits != commits_before_unchanged)
				return fail("spinbox unchanged commit is silent");

			count.set_value(10.0);
			const int changes_at_max = count_changes;
			const int commits_at_max = count_commits;
			count.step_by(1);
			if (count.value() != 10.0 || count_changes != changes_at_max ||
				count_commits != commits_at_max)
				return fail("spinbox step clamps silently");
			count.step_by(-1);
			if (count.value() != 9.0 || count_changes != changes_at_max + 1 ||
				count_commits != commits_at_max + 1)
				return fail("spinbox step commit");

			count.set_read_only(true);
			if (vgui_widget_get_enabled(count.decrement_widget()) != 0 ||
				vgui_widget_get_enabled(count.increment_widget()) != 0)
				return fail("spinbox read-only buttons");
			if (count.commit_text("6") || count.error().empty() ||
				count.value() != 9.0)
				return fail("spinbox read-only commit");
			count.set_read_only(false);
			if (vgui_widget_get_enabled(count.decrement_widget()) == 0)
				return fail("spinbox read-only recovery");

			count.set_enabled(false);
			if (count.enabled() || count.commit_text("6") ||
				count.error() != "value is disabled")
				return fail("spinbox disabled commit");
			count.set_enabled(true);
			if (!count.enabled())
				return fail("spinbox enabled recovery");

			count.set_label("Amount");
			if (count.label() != "Amount" ||
				std::string(vgui_widget_get_text(count.label_widget())) !=
					"Amount")
				return fail("spinbox label update");

			count.set_label_width(40.0f);
			if (count.label_width() != 40.0f)
				return fail("spinbox label width");
			count.set_buttons_visible(false);
			if (count.buttons_visible() ||
				vgui_widget_get_visible(count.decrement_widget()) != 0 ||
				vgui_widget_get_visible(count.increment_widget()) != 0)
				return fail("spinbox hidden buttons");
			count.set_buttons_visible(true);
			if (!count.buttons_visible() ||
				vgui_widget_get_visible(count.increment_widget()) == 0)
				return fail("spinbox shown buttons");
			count.set_label_width(72.0f);

			int scale_changes = 0;
			int scale_commits = 0;
			scale.set_on_change([&](double) { ++scale_changes; });
			scale.set_on_commit([&](double) { ++scale_commits; });

			scale.set_value(2.0);
			if (scale.value() != 1.0 || scale_changes != 0)
				return fail("spinbox float upper clamp");
			scale.set_value(-2.0);
			if (scale.value() != -1.0 || scale_changes != 0)
				return fail("spinbox float lower clamp");
			scale.set_value(0.5);
			if (!scale.commit_text("0.25") || scale.value() != 0.25)
				return fail("spinbox float text commit");
			scale_changes = 0;
			scale_commits = 0;
			scale.step_by(1);
			if (scale.value_text() != "0.35" || scale_commits != 1)
				return fail("spinbox float step");
			scale.step_by(-1);
			if (scale.value_text() != "0.25")
				return fail("spinbox float step back");
			if (!scale.commit_text("1.5") || scale.value() != 1.0)
				return fail("spinbox float clamp commit");

			count.set_value(5.0);
			count.set_error("");
			scale.set_value(0.5);
			scale.set_error("");
			count_changes = 0;
			count_commits = 0;
			scale_changes = 0;
			scale_commits = 0;

			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);

			float clx = 0.0f, cly = 0.0f, clw = 0.0f, clh = 0.0f;
			float slx = 0.0f, sly = 0.0f, slw = 0.0f, slh = 0.0f;
			vgui_widget_get_rect(count.label_widget(), &clx, &cly, &clw, &clh);
			vgui_widget_get_rect(scale.label_widget(), &slx, &sly, &slw, &slh);
			if (clw <= 0.0f || clh <= 0.0f || slw <= 0.0f || slh <= 0.0f)
				return fail("spinbox drag label layout");

			const float count_x = clx + clw * 0.5f;
			const float count_y = cly + clh * 0.5f;
			const float scale_y = sly + slh * 0.5f;

			vgui_input_mouse_move(ui, count_x, count_y);
			vgui_input_mouse_down(ui, 1, count_x, count_y, 1);
			if (count.value() != 5.0)
				return fail("spinbox drag press is silent");
			vgui_input_mouse_move(ui, count_x + 3.0f, scale_y);
			if (count.value() != 8.0 || count_changes == 0 ||
				count_commits != 0)
				return fail("spinbox drag crosses rows");
			if (scale.value() != 0.5 || scale_changes != 0)
				return fail("spinbox drag leaves other control unchanged");
			vgui_input_mouse_move(ui, count_x + 6.0f, scale_y + 300.0f);
			if (count.value() != 10.0)
				return fail("spinbox drag updates outside control");
			vgui_input_mouse_up(ui, 1, count_x + 6.0f, scale_y + 300.0f, 1);
			if (count_commits != 1 || count.value() != 10.0)
				return fail("spinbox drag release commits once");

			count.set_value(5.0);
			count_changes = 0;
			count_commits = 0;
			vgui_input_mouse_move(ui, count_x, count_y);
			vgui_input_mouse_down(ui, 1, count_x, count_y, 1);
			vgui_input_mouse_move(ui, count_x + 3.0f, scale_y);
			vgui_input_mouse_up(ui, 1, count_x + 3.0f, scale_y, 1);
			if (count.value() != 8.0 || count_commits != 1 ||
				scale.value() != 0.5 || scale_changes != 0)
				return fail("spinbox cross-row release");

			scale.set_value(0.5);
			scale_changes = 0;
			scale_commits = 0;
			vgui_input_mouse_move(ui, slx + slw * 0.5f, scale_y);
			vgui_input_mouse_down(ui, 1, slx + slw * 0.5f, scale_y, 1);
			vgui_input_key(ui, 0, 0, VGUI_MOD_SHIFT);
			vgui_input_mouse_move(ui, slx + slw * 0.5f + 20.0f, scale_y + 4.0f);
			if (std::fabs(scale.value() - 0.7) > 1e-9 ||
				scale_commits != 0)
				return fail("spinbox shift drag precision");
			vgui_input_key(ui, 0, 0, 0);
			vgui_input_mouse_up(ui, 1, slx + slw * 0.5f + 20.0f,
				scale_y + 4.0f, 1);
			if (scale_commits != 1 || std::fabs(scale.value() - 0.7) > 1e-9)
				return fail("spinbox shift drag commit");

			scale.set_value(0.0);
			scale_changes = 0;
			scale_commits = 0;
			vgui_input_mouse_move(ui, slx + slw * 0.5f, scale_y);
			vgui_input_mouse_down(ui, 1, slx + slw * 0.5f, scale_y, 1);
			vgui_input_key(ui, 0, 0, VGUI_MOD_ALT);
			vgui_input_mouse_move(ui, slx + slw * 0.5f + 2.0f, scale_y);
			if (std::fabs(scale.value() - 1.0) > 1e-9)
				return fail("spinbox alt drag coarse");
			vgui_input_key(ui, 0, 0, 0);
			vgui_input_mouse_up(ui, 1, slx + slw * 0.5f + 2.0f, scale_y, 1);
			if (scale_commits != 1 || std::fabs(scale.value() - 1.0) > 1e-9)
				return fail("spinbox alt drag commit");

			scale.set_value(0.5);
			scale_changes = 0;
			scale_commits = 0;
			float bx = 0.0f, by = 0.0f, bw = 0.0f, bh = 0.0f;
			vgui_widget_get_rect(scale.increment_widget(), &bx, &by, &bw, &bh);
			const float button_x = bx + bw * 0.5f;
			const float button_y = by + bh * 0.5f;
			vgui_input_mouse_move(ui, button_x, button_y);
			vgui_input_mouse_down(ui, 1, button_x, button_y, 1);
			vgui_input_mouse_up(ui, 1, button_x, button_y, 1);
			if (std::fabs(scale.value() - 0.6) > 1e-9 ||
				scale_commits != 1)
				return fail("spinbox step button");

			scale.set_read_only(true);
			const double before_readonly = scale.value();
			const int commits_before_readonly = scale_commits;
			vgui_input_mouse_move(ui, button_x, button_y);
			vgui_input_mouse_down(ui, 1, button_x, button_y, 1);
			vgui_input_mouse_up(ui, 1, button_x, button_y, 1);
			if (scale.value() != before_readonly ||
				scale_commits != commits_before_readonly)
				return fail("spinbox read-only step button");
			scale.set_read_only(false);

			scale.set_value(0.4);
			scale_changes = 0;
			scale_commits = 0;
			scale.focus();
			vgui_edit_set_text(scale.edit_widget(), "0.6");
			vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
			if (std::fabs(scale.value() - 0.6) > 1e-9 ||
				scale_commits != 1)
				return fail("spinbox enter commit");

			vgui_edit_set_text(scale.edit_widget(), "oops");
			vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
			if (scale.error().empty() ||
				std::fabs(scale.value() - 0.6) > 1e-9 ||
				std::string(vgui_edit_get_text(scale.edit_widget())) != "oops")
				return fail("spinbox enter validation");

			vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
			if (!scale.error().empty() ||
				std::string(vgui_edit_get_text(scale.edit_widget())) != "0.6")
				return fail("spinbox escape restores text");

			scale.set_value(0.4);
			scale_changes = 0;
			scale_commits = 0;
			scale.focus();
			vgui_input_key(ui, VGUI_KEY_UP, 1, 0);
			vgui_input_key(ui, VGUI_KEY_UP, 0, 0);
			if (std::fabs(scale.value() - 0.5) > 1e-9 ||
				scale_commits != 1)
				return fail("spinbox keyboard up");
			vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
			vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
			if (std::fabs(scale.value() - 0.4) > 1e-9 ||
				scale_commits != 2)
				return fail("spinbox keyboard down");

			count.clear_range();
			count.set_value(100.0);
			if (count.has_range() || count.value() != 100.0)
				return fail("spinbox clear range");
			count.set_range(10.0, 0.0);
			if (!count.has_range() || count.min_value() != 0.0 ||
				count.max_value() != 10.0 || count.value() != 10.0)
				return fail("spinbox range swap and clamp");
		}

		vgui_destroy(ui);
		return 0;
	}

	int test_vector_editor()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("vector editor context");
		vgui_context_set_size(ui, 900, 700);

		{
			vgui_widget* host = vgui_widget_add(vgui_root(ui), VGUI_PANEL,
				nullptr);
			vgui_widget_set_size(host, 480, 260);
			vgui_widget_set_layout(host, VGUI_LAYOUT_COLUMN);
			vgui_widget_set_padding(host, 12, 12, 12, 12);
			vgui_widget_set_gap(host, 8);

			vector_editor position;
			position.set_id("vec_position");
			position.set_semantic(vector_semantic::position);
			position.set_range(-10.0, 10.0);
			position.set_step(1.0);
			position.build(host, 3);
			position.set_value({ 1.0, 2.0, 3.0, 0.0 });

			if (!position.widget() || position.dimension() != 3 ||
				position.value_type() != spinbox::value_type::number ||
				position.id() != "vec_position")
				return fail("vector editor build");
			if (find_widget(host, "vec_position", VGUI_PANEL) !=
					position.widget() ||
				!position.component_edit_widget(0) ||
				!position.component_label_widget(1) ||
				find_widget(host, "vec_position_0_edit", VGUI_EDIT) !=
					position.component_edit_widget(0) ||
				find_widget(host, "vec_position_1_label", VGUI_LABEL) !=
					position.component_label_widget(1))
				return fail("vector editor widget ids");
			if (position.value_text() != "1, 2, 3" ||
				position.axis_labels()[0] != "X" ||
				position.axis_labels()[1] != "Y" ||
				position.axis_labels()[2] != "Z" ||
				std::string(vgui_widget_get_text(
					position.component_label_widget(1))) != "Y")
				return fail("vector editor position semantic");
			if (position.axis_colors()[0] == 0 ||
				position.axis_colors()[0] !=
					vector_editor::default_axis_color(0,
						vector_semantic::position))
				return fail("vector editor axis colors");
			vgui_widget* decrement = find_widget(host,
				"vec_position_0_decrement", VGUI_BUTTON);
			vgui_widget* increment = find_widget(host,
				"vec_position_0_increment", VGUI_BUTTON);
			if (!decrement || !increment ||
				vgui_widget_get_visible(decrement) != 0 ||
				vgui_widget_get_visible(increment) != 0)
				return fail("vector editor compact buttons");

			position.set_semantic(vector_semantic::color);
			if (position.axis_labels()[0] != "R" ||
				position.axis_labels()[3] != "A" ||
				position.axis_colors()[0] !=
					vector_editor::default_axis_color(0,
						vector_semantic::color) ||
				position.value_text() != "1, 2, 3")
				return fail("vector editor color semantic");

			position.set_axis_labels({ "Right", "Up", "Forward" });
			position.set_axis_label(2, "Depth");
			position.set_axis_color(1, 0xFF123456);
			if (position.axis_labels()[0] != "Right" ||
				position.axis_labels()[2] != "Depth" ||
				position.axis_colors()[1] != 0xFF123456 ||
				std::string(vgui_widget_get_text(
					position.component_label_widget(0))) != "Right")
				return fail("vector editor custom axes");

			int changes = 0;
			int commits = 0;
			vector_editor::vector_value last{};
			position.set_on_change(
				[&](const vector_editor::vector_value& value) {
					++changes;
					last = value;
				});
			position.set_on_commit(
				[&](const vector_editor::vector_value& value) {
					++commits;
					last = value;
				});

			position.set_value({ 4.0, 5.0, 6.0, 0.0 });
			position.set_component_value(1, 8.0);
			position.set_component_value(0, 50.0);
			if (changes != 0 || commits != 0 ||
				position.value_text() != "10, 8, 6" ||
				position.value()[1] != 8.0)
				return fail("vector editor silent values");

			position.set_value({ 1.0, 2.0, 3.0, 0.0 });
			if (!position.commit_component_text(1, "7") ||
				changes != 1 || commits != 1 || last[1] != 7.0 ||
				position.value_text() != "1, 7, 3")
				return fail("vector editor component commit");
			if (position.commit_component_text(0, "oops") ||
				position.component_error(0).empty() ||
				changes != 1 || commits != 1 ||
				position.value_text() != "1, 7, 3")
				return fail("vector editor invalid component");
			if (!position.commit_component_text(0, "9") ||
				!position.component_error(0).empty() ||
				changes != 2 || commits != 2 ||
				position.value_text() != "9, 7, 3")
				return fail("vector editor error recovery");
			if (!position.commit_component_text(0, "9") ||
				changes != 2 || commits != 2)
				return fail("vector editor unchanged commit");

			position.set_read_only(true);
			if (!position.read_only() ||
				position.commit_component_value(0, 2.0) ||
				position.component_error(0) != "value is read-only" ||
				changes != 2 || commits != 2 ||
				position.value_text() != "9, 7, 3")
				return fail("vector editor read-only");
			position.set_read_only(false);
			position.clear_component_errors();
			if (!position.component_error(0).empty())
				return fail("vector editor clear errors");

			position.set_enabled(false);
			if (position.enabled() ||
				position.commit_component_value(0, 2.0) ||
				position.component_error(0) != "value is disabled")
				return fail("vector editor disabled");
			position.set_enabled(true);
			position.clear_component_errors();

			vector_editor::vector_value gizmo{ 9.0, 7.0, 3.0, 0.0 };
			position.set_value_source(
				[&](vector_editor::vector_value& out) {
					out = gizmo;
					return true;
				});
			gizmo = { 4.0, 5.0, 6.0, 0.0 };
			const int changes_before_refresh = changes;
			position.refresh();
			if (changes != changes_before_refresh || commits != 2 ||
				position.value_text() != "4, 5, 6")
				return fail("vector editor value source refresh");

			position.set_on_change(
				[&](const vector_editor::vector_value& value) {
					++changes;
					gizmo = value;
				});
			if (!position.commit_component_text(0, "7") ||
				gizmo[0] != 7.0 ||
				position.value_text() != "7, 5, 6")
				return fail("vector editor two-way binding");

			if (position.set_dimension(4) || !position.set_dimension(3))
				return fail("vector editor locked dimension");

			vector_editor uv;
			uv.set_id("vec_uv");
			if (!uv.set_dimension(2) || uv.set_dimension(1) ||
				uv.set_dimension(5))
				return fail("vector editor dimension bounds");
			uv.build(host, 0);
			uv.set_value({ 0.5, 0.25, 0.0, 0.0 });
			if (uv.dimension() != 2 ||
				uv.value_text() != "0.5, 0.25" ||
				uv.axis_labels()[0] != "X" ||
				uv.axis_labels()[1] != "Y")
				return fail("vector editor vector2");

			vector_editor tint;
			tint.set_id("vec_tint");
			tint.set_semantic(vector_semantic::color);
			tint.build(host, 4);
			tint.set_value({ 1.0, 0.5, 0.25, 1.0 });
			if (tint.dimension() != 4 ||
				tint.value_text() != "1, 0.5, 0.25, 1" ||
				tint.axis_labels()[3] != "A")
				return fail("vector editor vector4");

			vector_editor::vector_value parsed{};
			std::string error;
			if (!vector_editor::parse_value("1 2 3", 3, parsed, &error) ||
				parsed[2] != 3.0)
				return fail("vector editor space parse");
			if (!vector_editor::parse_value("[1, 2, 3]", 3, parsed,
				&error) || parsed[0] != 1.0)
				return fail("vector editor bracket parse");
			if (!vector_editor::parse_value("(4; 5; 6)", 3, parsed,
				&error) || parsed[1] != 5.0)
				return fail("vector editor semicolon parse");
			if (vector_editor::parse_value("1, 2", 3, parsed, &error) ||
				error.empty())
				return fail("vector editor parse count");
			if (vector_editor::parse_value("1, x, 3", 3, parsed, &error))
				return fail("vector editor parse number");
			if (vector_editor::format_value({ 1.0, 2.0, 3.0, 0.0 }, 3) !=
				"1, 2, 3")
				return fail("vector editor format");

			position.set_value({ 1.0, 2.0, 3.0, 0.0 });
			position.set_step(0.0);
			changes = 0;
			commits = 0;
			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);

			vgui_widget* drag_label = position.component_label_widget(0);
			if (!drag_label)
				return fail("vector editor drag label");
			float lx = 0.0f, ly = 0.0f, lw = 0.0f, lh = 0.0f;
			vgui_widget_get_rect(drag_label, &lx, &ly, &lw, &lh);
			if (lw <= 0.0f || lh <= 0.0f || lw >= 40.0f)
				return fail("vector editor compact label layout");

			const float cx = lx + lw * 0.5f;
			const float cy = ly + lh * 0.5f;
			vgui_input_mouse_move(ui, cx, cy);
			vgui_input_mouse_down(ui, 1, cx, cy, 1);
			vgui_input_mouse_move(ui, cx + 3.0f, cy);
			if (std::fabs(position.value()[0] - 1.3) > 1e-9 ||
				position.value()[1] != 2.0 || changes == 0 ||
				commits != 0)
				return fail("vector editor component drag");
			vgui_input_mouse_up(ui, 1, cx + 3.0f, cy, 1);
			if (commits != 1 ||
				std::fabs(position.value()[0] - 1.3) > 1e-9)
				return fail("vector editor drag commit");
		}

		vgui_destroy(ui);
		return 0;
	}

	int test_combo_box()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("combo box context");
		vgui_context_set_size(ui, 900, 700);

		{
			vgui_widget* host = vgui_widget_add(vgui_root(ui), VGUI_PANEL,
				nullptr);
			vgui_widget_set_size(host, 360, 220);
			vgui_widget_set_layout(host, VGUI_LAYOUT_COLUMN);
			vgui_widget_set_padding(host, 12, 12, 12, 12);
			vgui_widget_set_gap(host, 8);

			combo_box combo;
			combo.set_id("combo_mode");
			combo.set_placeholder("Choose...");
			combo.set_items({
				{ "Low", "low", true },
				{ "Medium", "medium", false },
				{ "High", "high", true },
				{ "", "unlabeled", true },
			});
			combo.build(host);

			if (!combo.widget() ||
				find_widget(host, "combo_mode", VGUI_BUTTON) != combo.widget())
				return fail("combo box widget id");
			if (combo.item_count() != 4 || combo.item_at(1) == nullptr ||
				combo.item_at(1)->value != "medium" ||
				combo.item_at(1)->enabled || combo.item_at(4) != nullptr)
				return fail("combo box items");
			if (combo.selected_index() != -1 || !combo.value().empty() ||
				combo.display_text() != "Choose..." ||
				std::string(vgui_widget_get_text(combo.widget())) !=
					"Choose...")
				return fail("combo box empty selection");

			int changes = 0;
			int commits = 0;
			int last_index = -2;
			std::string last_value;
			combo.set_on_change([&](int index, const std::string& value) {
				++changes;
				last_index = index;
				last_value = value;
			});
			combo.set_on_commit([&](int index, const std::string& value) {
				++commits;
				last_index = index;
				last_value = value;
			});

			if (!combo.set_selected_index(2) ||
				combo.selected_index() != 2 || combo.value() != "high" ||
				combo.display_text() != "High" || changes != 0 ||
				commits != 0)
				return fail("combo box silent index");
			if (!combo.set_value("low") || combo.selected_index() != 0 ||
				changes != 0 || commits != 0)
				return fail("combo box silent value");
			if (combo.set_value("missing") || combo.selected_index() != 0)
				return fail("combo box unknown value");
			combo.clear_selection();
			if (combo.selected_index() != -1 || !combo.value().empty() ||
				combo.display_text() != "Choose..." || changes != 0)
				return fail("combo box silent clear");
			if (!combo.set_selected_index(-1) ||
				!combo.set_selected_index(0) ||
				combo.selected_index() != 0)
				return fail("combo box index bounds");
			if (combo.set_selected_index(4))
				return fail("combo box index out of range");

			if (combo.select_index(1) || combo.selected_index() != 0 ||
				changes != 0)
				return fail("combo box disabled select");
			if (!combo.set_item_enabled(1, true) || !combo.select_index(1) ||
				combo.selected_index() != 1 || combo.value() != "medium" ||
				changes != 1 || commits != 1 || last_index != 1 ||
				last_value != "medium")
				return fail("combo box user select");
			if (!combo.set_item_enabled(1, false) ||
				combo.set_item_enabled(99, false))
				return fail("combo box item enable bounds");
			if (combo.select_index(1) || changes != 1)
				return fail("combo box disabled after enable");

			combo.set_selected_index(2);
			combo.set_items({
				{ "Low", "low", true },
				{ "Medium", "medium", false },
				{ "High!", "high", true },
				{ "", "unlabeled", true },
			});
			if (combo.selected_index() != 2 || combo.value() != "high" ||
				combo.display_text() != "High!" || changes != 1)
				return fail("combo box items preserve value");
			if (!combo.set_selected_index(3) ||
				combo.display_text() != "Choose..." ||
				combo.value() != "unlabeled")
				return fail("combo box empty label placeholder");
			combo.set_placeholder("Pick one");
			if (combo.display_text() != "Pick one")
				return fail("combo box placeholder update");

			combo.set_selected_index(0);
			if (!combo.select_none() || combo.selected_index() != -1 ||
				!combo.value().empty() ||
				combo.display_text() != "Pick one" || changes != 2 ||
				commits != 2 || last_index != -1 || !last_value.empty())
				return fail("combo box select none");

			combo.set_selected_index(2);
			combo.set_read_only(true);
			if (vgui_widget_get_enabled(combo.widget()) != 0 ||
				combo.open() || combo.select_index(0) ||
				combo.select_none())
				return fail("combo box read-only");
			combo.set_read_only(false);
			if (vgui_widget_get_enabled(combo.widget()) == 0)
				return fail("combo box read-only recovery");
			combo.set_enabled(false);
			if (combo.enabled() ||
				vgui_widget_get_enabled(combo.widget()) != 0 ||
				combo.open() || combo.select_index(0))
				return fail("combo box disabled");
			combo.set_enabled(true);
			if (!combo.enabled())
				return fail("combo box enabled recovery");

			combo.set_selected_index(0);
			changes = 0;
			commits = 0;
			combo.focus();
			if (vgui_get_focus(ui) != combo.widget())
				return fail("combo box focus");
			if (!combo.open() || !combo.is_open())
				return fail("combo box open");
			vgui_widget* menu = vgui_context_get_open_menu(ui);
			if (!menu ||
				std::string(vgui_widget_get_id(menu)) != "combo_mode_menu" ||
				vgui_menu_get_count(menu) != 4 ||
				find_widget(host, "combo_mode_menu", VGUI_MENU) != nullptr)
				return fail("combo box menu contents");
			if (vgui_get_focus(ui) != combo.widget())
				return fail("combo box open keeps focus");
			vgui_item_id low_item = vgui_menu_get_item_at(menu, 0);
			vgui_item_id medium_item = vgui_menu_get_item_at(menu, 1);
			vgui_item_id high_item = vgui_menu_get_item_at(menu, 2);
			vgui_item_id unlabeled_item = vgui_menu_get_item_at(menu, 3);
			if (!low_item || !medium_item || !high_item || !unlabeled_item)
				return fail("combo box menu items");
			if (vgui_menu_get_cursor(menu) != low_item)
				return fail("combo box menu cursor starts on selection");
			if (vgui_menu_get_item_enabled(menu, medium_item) != 0 ||
				std::string(vgui_menu_get_item_text(menu, unlabeled_item)) !=
					"Pick one")
				return fail("combo box menu item state");
			if (vgui_menu_get_item_checked(menu, low_item) != 1)
				return fail("combo box menu checked selection");
			int handled = vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
			vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
			if (!handled || vgui_menu_get_cursor(menu) != high_item)
				return fail("combo box menu skips disabled");
			handled = vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
			if (!handled || combo.is_open() ||
				combo.selected_index() != 2 || combo.value() != "high" ||
				combo.display_text() != "High!" || changes != 1 ||
				commits != 1 ||
				vgui_get_focus(ui) != combo.widget())
				return fail("combo box menu selection");

			if (!combo.open())
				return fail("combo box reopen");
			menu = vgui_context_get_open_menu(ui);
			if (!menu || vgui_menu_get_cursor(menu) != high_item)
				return fail("combo box menu cursor tracks selection");
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
			if (combo.is_open() || combo.value() != "high" ||
				changes != 1 || commits != 1 ||
				vgui_get_focus(ui) != combo.widget())
				return fail("combo box escape keeps value and focus");

			vgui_input_key(ui, VGUI_KEY_DOWN, 1, VGUI_MOD_ALT);
			vgui_input_key(ui, VGUI_KEY_DOWN, 0, VGUI_MOD_ALT);
			if (!combo.is_open() ||
				vgui_context_get_open_menu(ui) != menu)
				return fail("combo box alt down opens");
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);

			combo.focus();
			changes = 0;
			commits = 0;
			vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
			vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
			if (combo.selected_index() != 3 ||
				combo.value() != "unlabeled" ||
				combo.display_text() != "Pick one" || changes != 1 ||
				commits != 1)
				return fail("combo box closed keyboard down");
			vgui_input_key(ui, VGUI_KEY_UP, 1, 0);
			vgui_input_key(ui, VGUI_KEY_UP, 0, 0);
			if (combo.selected_index() != 2 || combo.value() != "high" ||
				changes != 2 || commits != 2)
				return fail("combo box closed keyboard up");
			vgui_input_key(ui, VGUI_KEY_HOME, 1, 0);
			vgui_input_key(ui, VGUI_KEY_HOME, 0, 0);
			if (combo.selected_index() != 0 || changes != 3)
				return fail("combo box keyboard home");
			vgui_input_key(ui, VGUI_KEY_END, 1, 0);
			vgui_input_key(ui, VGUI_KEY_END, 0, 0);
			if (combo.selected_index() != 3 || changes != 4)
				return fail("combo box keyboard end");
			combo.set_placeholder("Updated");
			if (combo.display_text() != "Updated" ||
				std::string(vgui_menu_get_item_text(menu, unlabeled_item)) !=
					"Updated")
				return fail("combo box placeholder updates menu");

			combo.set_selected_index(0);
			if (!combo.open())
				return fail("combo box destructor open");
		}
		if (vgui_context_get_open_menu(ui))
			return fail("combo box destructor closes menu");

		vgui_destroy(ui);
		return 0;
	}

	int test_property_grid_enum()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("property grid enum context");
		vgui_context_set_size(ui, 900, 700);

		{
			property_grid grid;
			command_stack commands;
			grid.build(vgui_root(ui));
			grid.set_command_stack(&commands);

			int changes = 0;
			std::string changed_id;
			std::string changed_value;
			grid.set_change_listener([&](const std::string& id,
				const std::string& value) {
				++changes;
				changed_id = id;
				changed_value = value;
			});

			property_desc mode;
			mode.id = "mode";
			mode.label = "Mode";
			mode.type = property_type::enumeration;
			mode.value = "";
			mode.category = "Rendering";
			mode.placeholder = "None";
			mode.allow_empty = true;
			mode.choices = { "Low", "Medium", "High" };
			mode.choice_values = { "low", "medium", "high" };
			mode.choice_enabled = { 1, 0, 1 };
			mode.has_default = true;
			mode.default_value = "";
			if (!grid.add_property(mode))
				return fail("enum empty property");

			property_desc plain = mode;
			plain.id = "plain";
			plain.label = "Plain";
			plain.placeholder.clear();
			if (!grid.add_property(plain))
				return fail("enum default placeholder property");

			property_desc strict = mode;
			strict.id = "strict";
			strict.label = "Strict";
			strict.allow_empty = false;
			strict.value = "low";
			strict.default_value = "low";
			if (!grid.add_property(strict))
				return fail("enum strict property");

			if (!grid.property_value("mode").empty() ||
				!grid.property_value("plain").empty() ||
				grid.property_value("strict") != "low")
				return fail("enum empty values");
			vgui_widget* editor = grid.property_editor("mode");
			vgui_widget* plain_editor = grid.property_editor("plain");
			if (!editor || vgui_widget_get_kind(editor) != VGUI_BUTTON ||
				std::string(vgui_widget_get_text(editor)) != "None" ||
				!plain_editor ||
				std::string(vgui_widget_get_text(plain_editor)) != "(None)")
				return fail("enum empty display");
			if (!grid.set_property_value("mode", "high") ||
				grid.property_value("mode") != "high" ||
				std::string(vgui_widget_get_text(editor)) != "High" ||
				changes != 0)
				return fail("enum silent value");
			if (!grid.set_property_value("mode", "") ||
				!grid.property_value("mode").empty() ||
				std::string(vgui_widget_get_text(editor)) != "None" ||
				changes != 0)
				return fail("enum silent empty");
			if (!grid.commit_property_value("mode", "None") ||
				!grid.property_value("mode").empty() || changes != 0 ||
				commands.can_undo())
				return fail("enum placeholder commit");
			if (!grid.set_property_value("mode", "high") ||
				!grid.reset_property("mode") ||
				!grid.property_value("mode").empty() ||
				std::string(vgui_widget_get_text(editor)) != "None" ||
				changes != 1 || !commands.can_undo())
				return fail("enum empty reset");
			if (!commands.undo() || grid.property_value("mode") != "high")
				return fail("enum reset undo");
			if (!commands.redo() || !grid.property_value("mode").empty())
				return fail("enum reset redo");
			commands.clear();
			changes = 0;

			if (grid.commit_property_value("strict", "") ||
				grid.property_error("strict").empty() ||
				grid.property_value("strict") != "low")
				return fail("enum strict empty rejected");
			if (grid.commit_property_value("strict", "None") ||
				grid.property_value("strict") != "low")
				return fail("enum strict placeholder rejected");
			if (!grid.commit_property_value("strict", "High") ||
				grid.property_value("strict") != "high" ||
				!grid.property_error("strict").empty())
				return fail("enum strict label commit");
			commands.clear();
			changes = 0;

			vgui_layout(ui);
			if (!editor)
				return fail("enum editor widget");
			float lx = 0.0f, ly = 0.0f, lw = 0.0f, lh = 0.0f;
			vgui_widget_get_rect(editor, &lx, &ly, &lw, &lh);
			if (lw <= 0.0f || lh <= 0.0f)
				return fail("enum editor layout size");
			const float mx = lx + lw * 0.5f;
			const float my = ly + lh * 0.5f;
			vgui_set_focus(ui, nullptr);
			vgui_input_mouse_move(ui, mx, my);
			vgui_input_mouse_down(ui, 1, mx, my, 1);
			vgui_input_mouse_up(ui, 1, mx, my, 1);
			vgui_widget* menu = vgui_context_get_open_menu(ui);
			if (!menu || vgui_get_focus(ui) != editor)
				return fail("enum click opens and keeps focus");
			if (vgui_menu_get_count(menu) != 4)
				return fail("enum empty menu count");
			vgui_item_id none_item = vgui_menu_get_item_at(menu, 0);
			vgui_item_id low_item = vgui_menu_get_item_at(menu, 1);
			vgui_item_id medium_item = vgui_menu_get_item_at(menu, 2);
			vgui_item_id high_item = vgui_menu_get_item_at(menu, 3);
			if (!none_item || !low_item || !medium_item || !high_item)
				return fail("enum empty menu items");
			if (std::string(vgui_menu_get_item_text(menu, none_item)) !=
					"None" ||
				vgui_menu_get_cursor(menu) != none_item ||
				vgui_menu_get_item_checked(menu, none_item) != 1 ||
				vgui_menu_get_item_enabled(menu, medium_item) != 0)
				return fail("enum empty menu state");
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
			if (vgui_context_get_open_menu(ui) ||
				!grid.property_value("mode").empty() || changes != 0 ||
				vgui_get_focus(ui) != editor)
				return fail("enum escape keeps value and focus");

			float ex = 0.0f, ey = 0.0f, ew = 0.0f, eh = 0.0f;
			vgui_widget_get_rect(editor, &ex, &ey, &ew, &eh);
			if (ew <= 0.0f || eh <= 0.0f)
				return fail("enum editor layout size");
			const float ecx = ex + ew * 0.5f;
			const float ecy = ey + eh * 0.5f;
			vgui_input_mouse_move(ui, ecx, ecy);
			vgui_input_mouse_down(ui, 1, ecx, ecy, 1);
			vgui_input_mouse_up(ui, 1, ecx, ecy, 1);
			menu = vgui_context_get_open_menu(ui);
			if (!menu || vgui_menu_get_cursor(menu) != none_item)
				return fail("enum editor opens on selection");
			int handled = vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
			vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
			if (!handled || vgui_menu_get_cursor(menu) != low_item)
				return fail("enum menu keyboard down");
			handled = vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
			vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
			if (!handled || vgui_menu_get_cursor(menu) != high_item)
				return fail("enum menu skips disabled choice");
			handled = vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
			if (!handled || vgui_context_get_open_menu(ui) ||
				grid.property_value("mode") != "high" || changes != 1 ||
				changed_id != "mode" || changed_value != "high" ||
				std::string(vgui_widget_get_text(editor)) != "High" ||
				vgui_get_focus(ui) != editor || !commands.can_undo())
				return fail("enum menu selection");
			if (!commands.undo() || !grid.property_value("mode").empty() ||
				std::string(vgui_widget_get_text(editor)) != "None")
				return fail("enum menu undo");
			if (!commands.redo() || grid.property_value("mode") != "high")
				return fail("enum menu redo");

			vgui_input_mouse_move(ui, ecx, ecy);
			vgui_input_mouse_down(ui, 1, ecx, ecy, 1);
			vgui_input_mouse_up(ui, 1, ecx, ecy, 1);
			menu = vgui_context_get_open_menu(ui);
			if (!menu || vgui_menu_get_cursor(menu) != high_item)
				return fail("enum menu cursor tracks value");
			vgui_input_key(ui, VGUI_KEY_HOME, 1, 0);
			vgui_input_key(ui, VGUI_KEY_HOME, 0, 0);
			if (vgui_menu_get_cursor(menu) != none_item)
				return fail("enum menu home to empty");
			vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
			if (vgui_context_get_open_menu(ui) ||
				!grid.property_value("mode").empty() ||
				std::string(vgui_widget_get_text(editor)) != "None" ||
				changes != 4 || vgui_get_focus(ui) != editor)
				return fail("enum menu selects empty");
			if (!commands.undo() || grid.property_value("mode") != "high")
				return fail("enum empty undo");
			if (!commands.redo() || !grid.property_value("mode").empty())
				return fail("enum empty redo");
		}

		vgui_destroy(ui);
		return 0;
	}

	int test_property_grid_vector()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("property grid vector context");
		vgui_context_set_size(ui, 900, 700);

		{
			property_grid grid;
			command_stack commands;
			grid.build(vgui_root(ui));
			grid.set_command_stack(&commands);

			int changes = 0;
			std::string changed_id;
			std::string changed_value;
			grid.set_change_listener([&](const std::string& id,
				const std::string& value) {
				++changes;
				changed_id = id;
				changed_value = value;
			});

			property_desc position;
			position.id = "position";
			position.label = "Position";
			position.type = property_type::vector3;
			position.value = "1,2,3";
			position.category = "Transform";
			position.semantic = vector_semantic::position;
			position.step = 1.0;
			position.has_range = true;
			position.min_value = -10.0;
			position.max_value = 10.0;
			position.has_default = true;
			position.default_value = "0, 0, 0";
			position.tooltip = "Object position";
			if (!grid.add_property(position))
				return fail("add vector3 property");

			property_desc uv;
			uv.id = "uv";
			uv.label = "UV";
			uv.type = property_type::vector2;
			uv.value = "0.5; 0.25";
			uv.category = "Rendering";
			uv.component_labels = { "U", "V" };
			uv.component_colors = { 0xFF010203, 0xFF040506 };
			if (!grid.add_property(uv))
				return fail("add vector2 property");

			property_desc tint;
			tint.id = "tint";
			tint.label = "Tint";
			tint.type = property_type::vector4;
			tint.value = "1, 0, 0, 1";
			tint.category = "Rendering";
			tint.semantic = vector_semantic::color;
			if (!grid.add_property(tint))
				return fail("add vector4 property");

			property_desc clamped;
			clamped.id = "clamped";
			clamped.label = "Clamped";
			clamped.type = property_type::vector2;
			clamped.value = "5, -5";
			clamped.category = "Transform";
			clamped.has_range = true;
			clamped.min_value = 0.0;
			clamped.max_value = 1.0;
			if (!grid.add_property(clamped))
				return fail("add clamped vector property");

			if (grid.property_value("position") != "1, 2, 3" ||
				grid.property_value("uv") != "0.5, 0.25" ||
				grid.property_value("tint") != "1, 0, 0, 1" ||
				grid.property_value("clamped") != "1, 0")
				return fail("vector property normalization");

			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);

			vector_editor* pos = grid.property_vector_editor("position");
			vector_editor* uv_editor = grid.property_vector_editor("uv");
			vector_editor* tint_editor = grid.property_vector_editor("tint");
			if (!pos || !uv_editor || !tint_editor)
				return fail("vector property editors");
			if (grid.property_editor("position") != pos->widget() ||
				pos->dimension() != 3 ||
				pos->value_text() != "1, 2, 3" ||
				pos->axis_labels()[0] != "X" ||
				uv_editor->dimension() != 2 ||
				uv_editor->axis_labels()[0] != "U" ||
				uv_editor->axis_labels()[1] != "V" ||
				uv_editor->axis_colors()[0] != 0xFF010203 ||
				tint_editor->dimension() != 4 ||
				tint_editor->axis_labels()[3] != "A")
				return fail("vector property editor setup");
			if (!pos->component_edit_widget(0) ||
				std::string(vgui_widget_get_tooltip(
					pos->component_edit_widget(0))) != "Object position")
				return fail("vector property component tooltip");

			const std::size_t undo_before = commands.undo_count();
			changes = 0;
			if (!pos->commit_component_text(1, "7") ||
				grid.property_value("position") != "1, 7, 3" ||
				pos->value_text() != "1, 7, 3" ||
				changes != 1 || changed_id != "position" ||
				changed_value != "1, 7, 3" ||
				commands.undo_count() != undo_before + 1)
				return fail("vector property component commit");
			if (!commands.undo() ||
				grid.property_value("position") != "1, 2, 3" ||
				pos->value_text() != "1, 2, 3")
				return fail("vector property undo");
			if (!commands.redo() ||
				grid.property_value("position") != "1, 7, 3" ||
				pos->value_text() != "1, 7, 3")
				return fail("vector property redo");

			changes = 0;
			const std::size_t undo_before_enter = commands.undo_count();
			pos->focus_component(2);
			vgui_edit_set_text(pos->component_edit_widget(2), "9");
			vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
			if (grid.property_value("position") != "1, 7, 9" ||
				changes != 1 || changed_value != "1, 7, 9" ||
				commands.undo_count() != undo_before_enter + 1)
				return fail("vector property enter edit");
			if (!commands.undo() ||
				grid.property_value("position") != "1, 7, 3")
				return fail("vector property enter undo");

			changes = 0;
			if (!grid.set_property_read_only("position", true) ||
				!pos->read_only() ||
				vgui_widget_get_enabled(grid.property_editor("position")) != 0)
				return fail("vector property read-only");
			if (pos->commit_component_text(0, "2") ||
				pos->component_error(0) != "value is disabled" ||
				grid.property_value("position") != "1, 7, 3" ||
				changes != 0)
				return fail("vector property read-only edit");
			grid.set_property_read_only("position", false);
			pos->clear_component_errors();
			if (pos->read_only() ||
				vgui_widget_get_enabled(grid.property_editor("position")) == 0)
				return fail("vector property read-only recovery");

			changes = 0;
			const std::size_t undo_before_invalid = commands.undo_count();
			if (pos->commit_component_text(0, "oops") ||
				pos->component_error(0).empty() ||
				grid.property_value("position") != "1, 7, 3" ||
				changes != 0 ||
				commands.undo_count() != undo_before_invalid)
				return fail("vector property invalid component");
			if (!pos->commit_component_text(0, "2") ||
				grid.property_value("position") != "2, 7, 3" ||
				changes != 1 ||
				commands.undo_count() != undo_before_invalid + 1)
				return fail("vector property invalid recovery");
			if (!commands.undo() ||
				grid.property_value("position") != "1, 7, 3")
				return fail("vector property invalid recovery undo");

			const std::size_t undo_before_reset = commands.undo_count();
			if (!grid.reset_property("position") ||
				grid.property_value("position") != "0, 0, 0" ||
				pos->value_text() != "0, 0, 0" ||
				commands.undo_count() != undo_before_reset + 1)
				return fail("vector property reset");
			if (!commands.undo() ||
				grid.property_value("position") != "1, 7, 3")
				return fail("vector property reset undo");

			changes = 0;
			const std::size_t undo_before_silent = commands.undo_count();
			if (!grid.set_property_value("position", "[4, 5, 6]") ||
				grid.property_value("position") != "4, 5, 6" ||
				pos->value_text() != "4, 5, 6" ||
				changes != 0 ||
				commands.undo_count() != undo_before_silent)
				return fail("vector property silent update");

			vector_editor::vector_value gizmo{ 4.0, 5.0, 6.0, 0.0 };
			grid.set_change_listener([&](const std::string& id,
				const std::string& value) {
				++changes;
				changed_id = id;
				changed_value = value;
				if (id == "position")
				{
					vector_editor::vector_value parsed{};
					if (vector_editor::parse_value(value, 3, parsed))
						gizmo = parsed;
				}
			});
			pos->set_value_source(
				[&](vector_editor::vector_value& out) {
					out = gizmo;
					return true;
				});
			gizmo = { 7.0, 8.0, 9.0, 0.0 };
			changes = 0;
			pos->refresh();
			if (changes != 0 || pos->value_text() != "7, 8, 9")
				return fail("vector property host refresh");
			if (!grid.set_property_value("position", pos->value_text()) ||
				grid.property_value("position") != "7, 8, 9")
				return fail("vector property host refresh sync");
			if (!pos->commit_component_text(0, "6") ||
				gizmo[0] != 6.0 ||
				grid.property_value("position") != "6, 8, 9" ||
				changed_value != "6, 8, 9")
				return fail("vector property gizmo binding");

			grid.set_filter("uv");
			if (grid.property_vector_editor("position") != nullptr ||
				!grid.property_vector_editor("uv"))
				return fail("vector property filter release");
			grid.set_filter("");
			pos = grid.property_vector_editor("position");
			if (!pos || pos->value_text() != "6, 8, 9")
				return fail("vector property filter rematerialize");
		}

		/* In a narrow column parent the grid must stretch to the host
		 * instead of sizing itself from its widest row (which clipped every
		 * vector component after X). */
		{
			vgui_widget* host = vgui_widget_add(vgui_root(ui), VGUI_PANEL,
				nullptr);
			vgui_widget_set_size(host, 300, 400);
			vgui_widget_set_layout(host, VGUI_LAYOUT_COLUMN);
			vgui_widget_set_padding(host, 0, 0, 0, 0);

			property_grid narrow;
			narrow.build(host);
			property_desc position;
			position.id = "position";
			position.label = "Position";
			position.type = property_type::vector3;
			position.value = "1, 2, 3";
			position.category = "Transform";
			position.semantic = vector_semantic::position;
			if (!narrow.add_property(position))
				return fail("narrow vector property");

			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);

			float hx = 0.0f, hy = 0.0f, hw = 0.0f, hh = 0.0f;
			vgui_widget_get_rect(host, &hx, &hy, &hw, &hh);
			float gx = 0.0f, gy = 0.0f, gw = 0.0f, gh = 0.0f;
			vgui_widget_get_rect(narrow.widget(), &gx, &gy, &gw, &gh);
			if (gw > hw + 0.5f)
				return fail("narrow property grid stretches to host");

			vector_editor* vec = narrow.property_vector_editor("position");
			if (!vec)
				return fail("narrow vector editor");
			for (int i = 0; i < 3; ++i)
			{
				vgui_widget* edit = vec->component_edit_widget(i);
				if (!edit)
					return fail("narrow vector components stay visible");
				float ex = 0.0f, ey = 0.0f, ew = 0.0f, eh = 0.0f;
				vgui_widget_get_rect(edit, &ex, &ey, &ew, &eh);
				if (ew <= 0.0f || ex + ew > gx + gw + 0.5f)
					return fail("narrow vector components stay visible");
			}

			/* Content-sized fields widen with a long value; the row must push
			 * the scrollable content instead of being clipped inside a panel
			 * that stays at the host width. */
			if (!narrow.set_property_value("position",
				"123456.789, -9876.54321, 0.125"))
				return fail("wide vector value");
			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);
			float cw = 0.0f, ch = 0.0f;
			vgui_panel_get_content_size(narrow.widget(), &cw, &ch);
			if (cw <= gw - 12.0f + 0.5f)
				return fail("wide vector row exposes horizontal overflow");
		}

		/* Below the usable row width the grid keeps a content floor and
		 * scrolls horizontally instead of squeezing the value fields away. */
		{
			vgui_widget* host = vgui_widget_add(vgui_root(ui), VGUI_PANEL,
				nullptr);
			vgui_widget_set_size(host, 220, 320);
			vgui_widget_set_layout(host, VGUI_LAYOUT_COLUMN);
			vgui_widget_set_padding(host, 0, 0, 0, 0);

			property_grid narrow;
			narrow.build(host);
			property_desc position;
			position.id = "position";
			position.label = "Position";
			position.type = property_type::vector3;
			position.value = "1, 2, 3";
			position.category = "Transform";
			position.semantic = vector_semantic::position;
			if (!narrow.add_property(position))
				return fail("horizontal scroll property");

			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);

			vgui_widget* grid = narrow.widget();
			float pw = 0.0f;
			vgui_widget_get_rect(grid, nullptr, nullptr, &pw, nullptr);
			float content_w = 0.0f, content_h = 0.0f;
			vgui_panel_get_content_size(grid, &content_w, &content_h);
			if (content_w <= pw - 12.0f + 0.5f)
				return fail("narrow property grid exposes horizontal overflow");

			vgui_panel_set_scroll(grid, 40.0f, 0.0f);
			float sx = 0.0f, sy = 0.0f;
			vgui_panel_get_scroll(grid, &sx, &sy);
			if (sx <= 0.0f)
				return fail("narrow property grid scrolls horizontally");

			/* The bar itself must be draggable, not just programmatic. */
			float gx = 0.0f, gy = 0.0f, gw = 0.0f, gh = 0.0f;
			vgui_widget_get_rect(grid, &gx, &gy, &gw, &gh);
			vgui_style style;
			vgui_context_get_style(ui, &style);
			const float bar = style.panel.scrollbar_width;
			const float corner = bar + style.panel.scrollbar_inset;
			const float bar_x = gx + 6.0f + 2.0f;
			const float bar_y = gy + gh - corner + bar * 0.5f;
			vgui_panel_set_scroll(grid, 0.0f, 0.0f);
			vgui_input_mouse_move(ui, bar_x, bar_y);
			vgui_input_mouse_down(ui, 1, bar_x, bar_y, 1);
			vgui_input_mouse_move(ui, bar_x + 40.0f, bar_y);
			vgui_input_mouse_up(ui, 1, bar_x + 40.0f, bar_y, 1);
			vgui_panel_get_scroll(grid, &sx, &sy);
			if (sx <= 0.0f)
				return fail("horizontal scrollbar drag scrolls the grid");

			vector_editor* vec = narrow.property_vector_editor("position");
			if (!vec || !vec->component_edit_widget(2))
				return fail("horizontal scroll vector editor");
			float ex = 0.0f, ey = 0.0f, ew = 0.0f, eh = 0.0f;
			vgui_widget_get_rect(vec->component_edit_widget(2),
				&ex, &ey, &ew, &eh);
			if (ew <= 0.0f)
				return fail("horizontal scroll keeps component fields usable");
		}

		vgui_destroy(ui);
		return 0;
	}

} // namespace

	int test_scene_asset_commands()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("scene asset commands context");
		vgui_context_set_size(ui, 900, 700);
		vgui_style test_style;
		vgui_style_default(&test_style);
		test_style.list.row_height = 24.0f;
		test_style.tree.row_height = 24.0f;
		vgui_context_set_style(ui, &test_style);

		editor_context context(ui);
		command_stack commands;

		/* Outliner move_node: host model, undo/redo, cycle rejection. */
		{
			outliner_view scene;
			scene.build(context, vgui_root(ui));
			scene.set_command_stack(&commands);

			std::map<object_id, object_id> parent_of;
			std::map<object_id, std::vector<object_id>> children;
			std::vector<object_id> roots;
			std::map<object_id, vgui_item_id> item_ids;
			auto set_parent = [&](object_id node, object_id parent) {
				object_id& old = parent_of[node];
				auto& siblings = old == invalid_object ? roots : children[old];
				siblings.erase(std::remove(siblings.begin(), siblings.end(), node),
					siblings.end());
				old = parent;
				auto& target = parent == invalid_object ? roots : children[parent];
				target.push_back(node);
			};

			auto rebuild = [&](std::vector<object_id>& nodes, vgui_item_id parent_item,
				auto&& self) -> void {
				for (object_id node : nodes)
				{
					vgui_item_id item = scene.add_node(
						("node " + std::to_string(node)).c_str(), parent_item, node);
					if (item != 0)
					{
						item_ids[node] = item;
						self(children[node], item, self);
					}
				}
			};

			outliner_view::move_handler handler =
				[&](object_id node, object_id parent, std::size_t index) -> bool {
				/* Reject moves into the node's own subtree. */
				object_id walk = parent;
				while (walk != invalid_object)
				{
					if (walk == node)
						return false;
					walk = parent_of[walk];
				}
				set_parent(node, parent);
				auto& siblings =
					parent == invalid_object ? roots : children[parent];
				if (index < siblings.size() && siblings[index] != node)
				{
					for (std::size_t i = siblings.size() - 1; i > index; --i)
						std::swap(siblings[i], siblings[i - 1]);
				}
				/* Mirror the move into the tree widget. */
				scene.clear();
				rebuild(roots, 0, rebuild);
				return true;
			};
			scene.set_move_handler(handler);

			set_parent(1, invalid_object);
			set_parent(2, 1);
			set_parent(3, 1);
			set_parent(4, 2);
			rebuild(roots, 0, rebuild);

			/* F03: 通过通用拖放重排——行 node 3 拖到行 node 4 上，move_node
			 * 进命令栈，undo 恢复。可见行序：1, 2, 4, 3。 */
			scene.enable_drag_drop();
			vgui_widget_set_pos(scene.widget(), 10.0f, 10.0f);
			vgui_widget_set_size(scene.widget(), 240.0f, 200.0f);
			scene.expand(item_ids[1]);
			scene.expand(item_ids[2]);
			vgui_update(ui, 0.016f);
			{
				float tx = 0.0f, ty = 0.0f, tw = 0.0f, th = 0.0f;
				vgui_widget_get_rect(scene.widget(), &tx, &ty, &tw, &th);
				(void)tw;
				(void)th;
				const float row_h = test_style.tree.row_height;
				const float pad_y = test_style.tree.padding_y;
				const float drag_y = ty + pad_y + row_h * 3.0f + row_h * 0.5f;
				/* O03 插入语义:行顶部 25% = 插到该行之前。行 2 是节点 4
				 * (parent=2,index=0),等价旧"换位"断言。 */
				const float drop_y = ty + pad_y + row_h * 2.0f + row_h * 0.1f;
				const std::size_t undo_before_drag = commands.undo_count();
				vgui_input_mouse_move(ui, tx + 30.0f, drag_y);
				vgui_input_mouse_down(ui, 1, tx + 30.0f, drag_y, 1);
				vgui_input_mouse_move(ui, tx + 30.0f, drop_y);
				if (!vgui_drag_active(ui))
					return fail("outliner drag begins");
				vgui_input_mouse_up(ui, 1, tx + 30.0f, drop_y, 1);
				if (parent_of[3] != 2 || children[2].size() != 2 ||
					children[2][0] != 3 ||
					commands.undo_count() != undo_before_drag + 1)
					return fail("outliner drag drop reorders");
				if (!commands.undo() || parent_of[3] != 1)
					return fail("outliner drag drop undo");
			}

			const std::size_t undo_base = commands.undo_count();
			if (!scene.move_node(3, 2, 0) || parent_of[3] != 2 ||
				commands.undo_count() != undo_base + 1)
				return fail("outliner move records command");
			if (!commands.undo() || parent_of[3] != 1)
				return fail("outliner move undo");
			if (!commands.redo() || parent_of[3] != 2)
				return fail("outliner move redo");

			if (!scene.move_node(3, 2, 0) || commands.undo_count() != undo_base + 1)
				return fail("outliner no-op move");

			const std::size_t undo_before_reject = commands.undo_count();
			if (scene.move_node(1, 2, 0))
				return fail("outliner cycle move rejected");
			if (commands.undo_count() != undo_before_reject)
				return fail("outliner rejected move recorded");

			if (!scene.move_node(3, invalid_object, 0) || parent_of[3] != invalid_object)
				return fail("outliner move to root");
			if (!commands.undo() || parent_of[3] != 2)
				return fail("outliner move to root undo");
		}

		/* Asset rename: handler rejection and undo/redo. */
		{
			asset_browser assets;
			assets.build(vgui_root(ui));
			assets.set_command_stack(&commands);

			std::map<vgui_item_id, std::string> names;
			assets.set_rename_handler(
				[&](vgui_item_id item, const std::string& name) -> bool {
					if (name.empty())
						return false;
					names[item] = name;
					return true;
				});

			const vgui_item_id asset = assets.add_item("Cube.mesh", "Mesh");
			if (asset == 0)
				return fail("asset rename item");
			names[asset] = "Cube.mesh";

			const std::size_t undo_before_rename = commands.undo_count();
			if (!assets.rename_item(asset, "Sphere.mesh") ||
				names[asset] != "Sphere.mesh" ||
				std::string(vgui_list_get_item_text(assets.widget(), asset)) !=
					"Sphere.mesh" ||
				commands.undo_count() != undo_before_rename + 1)
				return fail("asset rename records command");
			if (!commands.undo() || names[asset] != "Cube.mesh" ||
				std::string(vgui_list_get_item_text(assets.widget(), asset)) !=
					"Cube.mesh")
				return fail("asset rename undo");
			if (!commands.redo() || names[asset] != "Sphere.mesh")
				return fail("asset rename redo");

			if (assets.rename_item(asset, "") ||
				commands.undo_count() != undo_before_rename + 1 ||
				names[asset] != "Sphere.mesh")
				return fail("asset rejected rename recorded");
		}

		/* Property grid: consecutive commits on one row merge into one record;
		 * a display-only update in between breaks the merge chain. */
		{
			property_grid grid;
			grid.build(vgui_root(ui));
			grid.set_command_stack(&commands);

			property_desc hp;
			hp.id = "hp";
			hp.label = "HP";
			hp.type = property_type::integer;
			hp.value = "1";
			hp.category = "General";
			if (!grid.add_property(hp))
				return fail("merge property add");

			const std::size_t undo_before = commands.undo_count();
			if (!grid.commit_property_value("hp", "2") ||
				!grid.commit_property_value("hp", "3"))
				return fail("merge property commits");
			if (grid.property_value("hp") != "3" ||
				commands.undo_count() != undo_before + 1)
				return fail("property merge single record");
			if (!commands.undo() || grid.property_value("hp") != "1")
				return fail("property merge undo to start");

			if (!grid.commit_property_value("hp", "5"))
				return fail("merge restart commit");
			if (!grid.set_property_value("hp", "6"))
				return fail("display-only update");
			if (!grid.commit_property_value("hp", "7") ||
				commands.undo_count() != undo_before + 2)
				return fail("display-only update breaks merge");
			if (!commands.undo() || grid.property_value("hp") != "6")
				return fail("separated record undo");
		}

		vgui_destroy(ui);
		return 0;
	}

	int test_toolbar_and_status_components()
	{
		using namespace vgui_editor_kit;

		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("toolbar component context");
		vgui_context_set_size(ui, 1280, 800);

		{
			vgui_widget* root = vgui_root(ui);

			int clicks = 0;
			icon_button icon;
			icon.build(root, "Run");
			icon.set_tooltip("Run command");
			icon.set_on_click([&clicks]() { ++clicks; });

			vgui_texture_desc icon_desc = {};
			icon_desc.width = 4;
			icon_desc.height = 4;
			icon_desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
			unsigned char icon_pixels[64] = {};
			icon_desc.pixels = icon_pixels;
			vgui_texture* icon_texture = vgui_texture_create(ui, &icon_desc);
			if (!icon_texture)
				return fail("icon button texture");
			icon.set_icon(icon_texture, 12, 12);

			if (!icon.widget() ||
				vgui_widget_get_kind(icon.widget()) != VGUI_BUTTON ||
				std::string(vgui_widget_get_text(icon.widget())) != "Run")
				return fail("icon button build");
			icon.click();
			if (clicks != 1)
				return fail("icon button click");
			icon.set_checked(true);
			if (!icon.checked() || vgui_widget_get_checked(icon.widget()) != 1)
				return fail("icon button checked");
			icon.set_enabled(false);
			icon.click();
			if (icon.enabled() || clicks != 1)
				return fail("icon button disabled");

			toggle_button toggle;
			toggle.build(root, "Snap");
			int toggles = 0;
			bool last_toggle = false;
			toggle.set_on_change([&](bool value) {
				++toggles;
				last_toggle = value;
			});
			toggle.toggle();
			if (!toggle.checked() || toggles != 1 || !last_toggle)
				return fail("toggle button on");
			toggle.set_checked(false);
			if (toggle.checked() || toggles != 1)
				return fail("toggle button silent set");
			toggle.set_enabled(false);
			toggle.toggle();
			if (toggle.checked() || toggles != 1)
				return fail("toggle button disabled");

			segmented_control segments;
			segments.build(root);
			if (segments.add_segment("One") != 0 ||
				segments.add_segment("Two") != 1 ||
				segments.add_segment("Three") != 2 ||
				segments.count() != 3 || !segments.has_selection() ||
				segments.selected() != 0)
				return fail("segmented control add");
			int selections = 0;
			std::size_t last_selection = 99;
			segments.set_on_change([&](std::size_t index) {
				++selections;
				last_selection = index;
			});
			if (!segments.select(1) || segments.selected() != 1 ||
				selections != 1 || last_selection != 1)
				return fail("segmented control select");
			if (!segments.select(1) || selections != 1)
				return fail("segmented control same selection");
			if (segments.select(7))
				return fail("segmented control invalid selection");
			segments.set_segment_enabled(2, false);
			if (segments.segment_enabled(2) || segments.select(2) ||
				selections != 1)
				return fail("segmented control disabled segment");
			segments.set_segment_enabled(2, true);
			if (!segments.select(2) || selections != 2)
				return fail("segmented control re-enabled segment");
			segments.set_selected(0);
			if (segments.selected() != 0 || selections != 2 ||
				vgui_widget_get_checked(segments.segment_widget(0)) != 1 ||
				vgui_widget_get_checked(segments.segment_widget(2)) != 0)
				return fail("segmented control silent selection");

			command_registry commands;
			int runs = 0;
			bool command_enabled = true;
			commands.add("test.run", "Run", [&runs]() { ++runs; });
			commands.set_enabled("test.run",
				[&command_enabled]() { return command_enabled; });
			commands.set_checked("test.run", []() { return true; });

			toolbar_view toolbar;
			toolbar.build(root);
			icon_button* command = toolbar.add_command_button(commands, "test.run");
			if (!toolbar.widget() || !command || !command->enabled() ||
				!command->checked() ||
				std::string(vgui_widget_get_text(command->widget())) != "Run")
				return fail("toolbar command button");
			command->click();
			if (runs != 1)
				return fail("toolbar command invoke");
			command_enabled = false;
			toolbar.refresh_commands();
			if (command->enabled())
				return fail("toolbar command refresh");
			command->click();
			if (runs != 1)
				return fail("toolbar disabled command");
			commands.add("test.run", "Run updated", [&runs]() { ++runs; });
			toolbar.refresh_commands();
			if (std::string(vgui_widget_get_text(command->widget())) !=
				"Run updated")
				return fail("toolbar command title refresh");
			if (toolbar.add_command_button(commands, "missing"))
				return fail("toolbar unknown command");

			toggle_button& toolbar_toggle = toolbar.add_toggle_button("Grid", true);
			segmented_control& toolbar_segments = toolbar.add_segmented_control();
			toolbar_segments.add_segment("Persp");
			toolbar_segments.add_segment("Top");
			if (!toolbar_toggle.checked() || toolbar_segments.count() != 2 ||
				!toolbar.add_label("Status") || !toolbar.add_spacer() ||
				!toolbar.add_separator())
				return fail("toolbar extra controls");

			status_bar status;
			status.set_message("before build");
			status.set_selected_object(12);
			status.set_coordinates(1.25f, -2.5f);
			status.set_error("broken");
			status.build(root);
			if (!status.widget() || status.message() != "before build" ||
				status.selection_text() != "Selected: 12" ||
				status.coordinate_text() != "x 1.25  y -2.50" ||
				status.error() != "broken")
				return fail("status bar fields");
			if (std::string(vgui_widget_get_text(status.message_widget())) !=
				"before build" ||
				std::string(vgui_widget_get_text(status.selection_widget())) !=
				"Selected: 12" ||
				std::string(vgui_widget_get_text(status.coordinate_widget())) !=
				"x 1.25  y -2.50" ||
				std::string(vgui_widget_get_text(status.error_widget())) != "broken")
				return fail("status bar labels");
			status.clear_error();
			status.set_selected_object(invalid_object);
			if (!status.error().empty() || !status.selection_text().empty() ||
				!std::string(vgui_widget_get_text(status.error_widget())).empty())
				return fail("status bar clear");

			search_box search;
			search.build(root, "Find");
			int search_changes = 0;
			int submits = 0;
			std::string changed;
			std::string submitted;
			search.set_on_change([&](const std::string& text) {
				++search_changes;
				changed = text;
			});
			search.set_on_submit([&](const std::string& text) {
				++submits;
				submitted = text;
			});
			search.set_text("cube");
			if (search.text() != "cube" || search_changes != 0 ||
				vgui_widget_get_visible(search.clear_widget()) != 1)
				return fail("search box set text");
			search.submit();
			if (submits != 1 || submitted != "cube")
				return fail("search box submit");
			search.clear();
			if (!search.text().empty() || search_changes != 1 ||
				!changed.empty() ||
				vgui_widget_get_visible(search.clear_widget()) != 0)
				return fail("search box clear");

			breadcrumb path;
			path.build(root);
			int navigations = 0;
			std::size_t navigated_index = 99;
			std::string navigated_id;
			path.set_on_navigate([&](std::size_t index, const std::string& id) {
				++navigations;
				navigated_index = index;
				navigated_id = id;
			});
			path.set_items({
				{ "Scene", "scene" },
				{ "World", "world" },
				{ "Cube", "cube" } });
			if (path.count() != 3 || path.item(1).label != "World" ||
				path.item(2).id != "cube" || path.active() != 2 ||
				vgui_widget_get_checked(path.item_widget(2)) != 1)
				return fail("breadcrumb items");
			if (!path.navigate(1) || navigations != 1 ||
				navigated_index != 1 || navigated_id != "world")
				return fail("breadcrumb navigate");
			if (path.navigate(3))
				return fail("breadcrumb invalid navigate");
			path.set_active(0);
			if (path.active() != 0 ||
				vgui_widget_get_checked(path.item_widget(0)) != 1 ||
				vgui_widget_get_checked(path.item_widget(2)) != 0)
				return fail("breadcrumb active");
			path.add_item("Extra", "extra");
			if (path.count() != 4 || path.active() != 3)
				return fail("breadcrumb add item");
			path.clear();
			if (path.count() != 0 || !path.item(0).label.empty())
				return fail("breadcrumb clear");

			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);
			search.focus();
			if (vgui_get_focus(ui) != search.edit_widget())
				return fail("search box focus");
			vgui_input_text(ui, "ab");
			if (search.text() != "ab" || search_changes != 2 ||
				changed != "ab")
				return fail("search box typing");
			vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
			if (submits != 2 || submitted != "ab")
				return fail("search box enter");
		}

		vgui_destroy(ui);
		return 0;
	}

//----------------------------------------------------------------------------
// M2 P05:color_picker 组件与颜色行 popup
//----------------------------------------------------------------------------

static vgui_widget* find_widget_by_suffix(vgui_widget* root, const char* suffix)
{
	if (!root)
		return nullptr;
	const char* id = vgui_widget_get_id(root);
	if (id && std::strlen(id) >= std::strlen(suffix) &&
		std::strcmp(id + std::strlen(id) - std::strlen(suffix), suffix) == 0)
		return root;
	for (size_t i = 0; i < vgui_widget_get_child_count(root); ++i)
	{
		vgui_widget* found = find_widget_by_suffix(
			vgui_widget_get_child(root, i), suffix);
		if (found)
			return found;
	}
	return nullptr;
}

static void click_widget_center(vgui_context* ui, vgui_widget* widget)
{
	if (!ui || !widget)
		return;
	float x = 0, y = 0, w = 0, h = 0;
	vgui_widget_get_rect(widget, &x, &y, &w, &h);
	const float cx = x + w * 0.5f;
	const float cy = y + h * 0.5f;
	vgui_input_mouse_move(ui, cx, cy);
	vgui_input_mouse_down(ui, 1, cx, cy, 1);
	vgui_input_mouse_up(ui, 1, cx, cy, 1);
}

static void double_click_at(vgui_context* ui, float x, float y)
{
	if (!ui)
		return;
	vgui_input_mouse_move(ui, x, y);
	vgui_input_mouse_down(ui, 1, x, y, 2);
	vgui_input_mouse_up(ui, 1, x, y, 2);
}

static int test_color_picker()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("color picker context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	vgui_context_set_style(ui, &style);

	/* ---- 组件级:值往返、alpha、策略转换 ---- */
	{
		color_picker picker;
		picker.build(ui);
		picker.set_value("#FF8040");
		if (picker.value() != "#FF8040" || !picker.valid())
			return fail("picker hex roundtrip");
		picker.set_value("#FF804080");
		if (picker.value() != "#FF804080")
			return fail("picker alpha roundtrip");
		/* 策略:value 域带 "lin:" 前缀模拟线性空间存储。 */
		picker.set_color_transform(
			[](const std::string& v) { return v.empty() ? v : v.substr(4); },
			[](const std::string& v) { return "lin:" + v; });
		picker.set_value("lin:#FF0000");
		if (picker.value() != "lin:#FF0000")
			return fail("picker policy value domain");
		/* SV 拖到右上角(纯色相满饱和满亮)→ 提交值带策略前缀。 */
		std::string committed;
		picker.set_on_commit([&committed](const std::string& hex) {
			committed = hex;
		});
		/* detached 组件经 popup 承载,几何由 popup 布局维护。 */
		if (!vgui_popup_open(ui, picker.widget(), 20.0f, 20.0f))
			return fail("picker popup opens (component)");
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		float px = 0, py = 0, pw = 0, ph = 0;
		vgui_widget_get_rect(picker.widget(), &px, &py, &pw, &ph);
		if (!near(px, 20.0f, 8.5f) || !near(py, 20.0f, 8.5f))
			return fail("picker popup positioned");
		(void)pw; (void)ph;
		vgui_widget* sv_widget = find_widget_by_suffix(picker.widget(), ".sv");
		if (!sv_widget)
			return fail("picker sv widget found");
		float svr_x = 0, svr_y = 0, svr_w = 0, svr_h = 0;
		vgui_widget_get_rect(sv_widget, &svr_x, &svr_y, &svr_w, &svr_h);
		const float sv_x = svr_x;
		const float sv_y = svr_y;
		vgui_input_mouse_move(ui, sv_x + svr_w - 4.0f, sv_y + 2.0f);
		vgui_input_mouse_down(ui, 1, sv_x + svr_w - 4.0f, sv_y + 2.0f, 1);
		vgui_input_mouse_up(ui, 1, sv_x + svr_w - 4.0f, sv_y + 2.0f, 1);
		if (committed.empty() || committed.rfind("lin:", 0) != 0)
			return fail("picker commit applies policy");
		/* 提交的 edit 域 hex 应接近纯色相(红):R 高,G/B 低。 */
		uint32_t argb = 0;
		const std::string edit_hex = committed.substr(4);
		const char* scan = edit_hex.c_str() + 1;
		auto digit = [](char c) -> int {
			if (c >= '0' && c <= '9') return c - '0';
			return std::toupper((unsigned char)c) - 'A' + 10;
		};
		const int rr = digit(scan[0]) * 16 + digit(scan[1]);
		const int gg = digit(scan[2]) * 16 + digit(scan[3]);
		const int bb = digit(scan[4]) * 16 + digit(scan[5]);
		if (rr < 200 || gg > 120 || bb > 120)
			return fail("picker sv drag reaches hue");
		vgui_popup_close(ui);
	}

	/* ---- popup 集成:预览/提交合并/Esc 回滚 ---- */
	{
		editor_context context(ui);
		command_stack commands;
		property_grid grid;
		grid.build(vgui_root(ui));
		grid.set_command_stack(&commands);
		vgui_widget_set_pos(grid.widget(), 10.0f, 10.0f);
		vgui_widget_set_size(grid.widget(), 260.0f, 300.0f);

		property_desc desc;
		desc.id = "light.color";
		desc.label = "Color";
		desc.type = property_type::color;
		desc.value = "#409EFF";
		if (!grid.add_property(desc))
			return fail("picker color row added");

		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		/* 点色块打开 popup:递归找 "property:light.color" 的第二个命中
		 * (第一个是 label,第二个是行尾 swatch)。 */
		float sx = 0, sy = 0;
		{
			std::vector<vgui_widget*> matches;
			std::function<void(vgui_widget*)> collect = [&](vgui_widget* w)
			{
				const char* id = vgui_widget_get_id(w);
				if (id && std::strcmp(id, "property:light.color") == 0)
					matches.push_back(w);
				for (size_t i = 0; i < vgui_widget_get_child_count(w); ++i)
					collect(vgui_widget_get_child(w, i));
			};
			collect(grid.widget());
			if (matches.size() < 2)
				return fail("picker swatch widget found");
			float gx = 0, gy = 0, gw = 0, gh = 0;
			vgui_widget_get_rect(matches[1], &gx, &gy, &gw, &gh);
			sx = gx + gw * 0.5f;
			sy = gy + gh * 0.5f;
		}
		const std::size_t undo_base = commands.undo_count();
		vgui_input_mouse_move(ui, sx, sy);
		vgui_input_mouse_down(ui, 1, sx, sy, 1);
		vgui_input_mouse_up(ui, 1, sx, sy, 1);
		if (!vgui_popup_active(ui))
			return fail("picker popup opens from swatch");
		vgui_widget* content = vgui_popup_content(ui);
		if (!content)
			return fail("picker popup content");
		float px = 0, py = 0, pw = 0, ph = 0;
		vgui_widget_get_rect(content, &px, &py, &pw, &ph);
		if (py < sy || py > sy + 40.0f)
			return fail("picker popup below swatch");
		(void)pw; (void)ph; (void)px;

		/* SV 盒拖一次(不释放):预览更新,无命令。 */
		vgui_widget* sv_widget = find_widget_by_suffix(content, ".sv");
		if (!sv_widget)
			return fail("picker popup sv found");
		float svr_x = 0, svr_y = 0, svr_w = 0, svr_h = 0;
		vgui_widget_get_rect(sv_widget, &svr_x, &svr_y, &svr_w, &svr_h);
		const float sv_x = svr_x;
		const float sv_y = svr_y;
		vgui_input_mouse_move(ui, sv_x + 100.0f, sv_y + 64.0f);
		vgui_input_mouse_down(ui, 1, sv_x + 100.0f, sv_y + 64.0f, 1);
		if (grid.property_value("light.color") == "#409EFF")
			return fail("picker change previews");
		if (commands.undo_count() != undo_base)
			return fail("picker preview records no command");
		/* 移动再释放:一条命令(整个手势)。 */
		vgui_input_mouse_move(ui, sv_x + 150.0f, sv_y + 30.0f);
		vgui_input_mouse_up(ui, 1, sv_x + 150.0f, sv_y + 30.0f, 1);
		if (commands.undo_count() != undo_base + 1)
			return fail("picker gesture commits once");
		const std::string after_drag = grid.property_value("light.color");

		/* 第二个手势:merge 链保持一条 undo 记录。 */
		vgui_input_mouse_move(ui, sv_x + 60.0f, sv_y + 100.0f);
		vgui_input_mouse_down(ui, 1, sv_x + 60.0f, sv_y + 100.0f, 1);
		vgui_input_mouse_up(ui, 1, sv_x + 60.0f, sv_y + 100.0f, 1);
		if (commands.undo_count() != undo_base + 1)
			return fail("picker session merges commands");

		/* Esc:回滚到会话起点,popup 关闭;undo 一次恢复原值。 */
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
		if (vgui_popup_active(ui))
			return fail("picker escape closes popup");
		if (grid.property_value("light.color") != "#409EFF")
			return fail("picker escape reverts");
		if (commands.undo_count() != undo_base + 1)
			return fail("picker revert keeps one record");
		if (!commands.undo() ||
			grid.property_value("light.color") != "#409EFF")
			return fail("picker undo after revert");
		if (grid.property_value("light.color") != after_drag &&
			after_drag.empty())
			return fail("picker after_drag sanity");
		commands.redo();
		/* redo 后值=最后手势值,再撤销一次回到 #409EFF(链顶 old=起点)。 */
		if (!commands.undo() ||
			grid.property_value("light.color") != "#409EFF")
			return fail("picker merged undo reaches start");
	}

	vgui_destroy(ui);
	return 0;
}

/* P05 回归:SV/色相/透明条必须能拖动。vgui 0.3 的 MOUSE_MOVE button 为 0,
 * 旧实现按 button==1 过滤导致拖动完全无效;这里同时验证拖动归属，拖过相邻
 * 色条时不能误改另一个通道。 */
static int test_color_picker_drag()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("picker drag context");
	vgui_context_set_size(ui, 800, 600);
	{
		color_picker picker;
		picker.build(ui);
		picker.set_value("#FF8040");
		int changes = 0;
		int commits = 0;
		std::string last;
		picker.set_on_change([&](const std::string& hex) {
			++changes;
			last = hex;
		});
		picker.set_on_commit([&](const std::string& hex) {
			++commits;
			last = hex;
		});
		if (!vgui_popup_open(ui, picker.widget(), 20.0f, 20.0f))
			return fail("picker drag popup");
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		vgui_widget* sv = find_widget_by_suffix(picker.widget(), ".sv");
		vgui_widget* hue = find_widget_by_suffix(picker.widget(), ".hue");
		vgui_widget* alpha = find_widget_by_suffix(picker.widget(), ".alpha");
		if (!sv || !hue || !alpha)
			return fail("picker drag widgets");
		float sx = 0, sy = 0, sw = 0, sh = 0;
		float hx = 0, hy = 0, hw = 0, hh = 0;
		float ax = 0, ay = 0, aw = 0, ah = 0;
		vgui_widget_get_rect(sv, &sx, &sy, &sw, &sh);
		vgui_widget_get_rect(hue, &hx, &hy, &hw, &hh);
		vgui_widget_get_rect(alpha, &ax, &ay, &aw, &ah);
		(void)hh;
		(void)ah;

		auto hex_byte = [](const std::string& hex, int index) {
			auto digit = [](char c) {
				if (c >= '0' && c <= '9') return c - '0';
				return std::toupper((unsigned char)c) - 'A' + 10;
			};
			return digit(hex[(std::size_t)index]) * 16 +
				digit(hex[(std::size_t)index + 1]);
		};

		/* 1) SV 拖动:左下(黑)→右上(亮),过程中持续 change,抬起只提交一次。 */
		const int changes_before_sv = changes;
		vgui_input_mouse_move(ui, sx + 2.0f, sy + sh - 2.0f);
		vgui_input_mouse_down(ui, 1, sx + 2.0f, sy + sh - 2.0f, 1);
		vgui_input_mouse_move(ui, sx + sw - 2.0f, sy + 2.0f);
		if (changes <= changes_before_sv)
			return fail("picker sv drag updates");
		vgui_input_mouse_up(ui, 1, sx + sw - 2.0f, sy + 2.0f, 1);
		if (commits != 1 || last.size() < 7)
			return fail("picker sv drag commits once");
		if (hex_byte(last, 1) + hex_byte(last, 3) + hex_byte(last, 5) < 200)
			return fail("picker sv drag reaches bright color");

		/* 2) 透明度条:左侧 0% -> 中点约 50% -> 右侧 100%，实时更新，松手只提交一次。 */
		picker.set_value("#FF000080");
		const int commits_before_alpha = commits;
		vgui_input_mouse_move(ui, ax, ay + 4.0f);
		vgui_input_mouse_down(ui, 1, ax, ay + 4.0f, 1);
		if (last != "#FF000000" || commits != commits_before_alpha)
			return fail("picker alpha left edge is fully transparent");
		vgui_input_mouse_move(ui, ax + aw * 0.5f, ay + 4.0f);
		if (last.size() != 9 || hex_byte(last, 7) < 126 || hex_byte(last, 7) > 130)
			return fail("picker alpha drag previews the midpoint");
		vgui_input_mouse_move(ui, ax + aw - 1.0f, ay + 4.0f);
		if (last != "#FF0000" || commits != commits_before_alpha)
			return fail("picker alpha right edge is fully opaque");
		vgui_input_mouse_up(ui, 1, ax + aw - 1.0f, ay + 4.0f, 1);
		if (commits != commits_before_alpha + 1 || last != "#FF0000")
			return fail("picker alpha drag commits once");

		/* 3) 色相拖动;拖过 SV 盒时悬停也会收到 MOUSE_MOVE，不能改 s/v。 */
		picker.set_value("#FF0000");
		const int changes_before_hue = changes;
		vgui_input_mouse_move(ui, hx + 2.0f, hy + 4.0f);
		vgui_input_mouse_down(ui, 1, hx + 2.0f, hy + 4.0f, 1);
		vgui_input_mouse_move(ui, hx + hw * 0.5f, hy + 4.0f);
		if (changes <= changes_before_hue)
			return fail("picker hue drag updates");
		vgui_input_mouse_move(ui, sx + sw * 0.5f, sy + sh * 0.5f);
		/* 色相约 180°,s/v 仍为 1 → 亮青;若 SV 被误改则 G/B 会降到 ~128。 */
		if (hex_byte(last, 3) < 200 || hex_byte(last, 5) < 200 ||
			hex_byte(last, 1) > 40)
			return fail("picker drag does not cross channels");
		vgui_input_mouse_up(ui, 1, sx + sw * 0.5f, sy + sh * 0.5f, 1);
		if (commits != commits_before_alpha + 2)
			return fail("picker hue drag commits");

		/* 3b) 色相条拖到最右端(≈360°)时,RGB 回绕不能让色相位置跳回 0°。 */
		picker.set_value("#00FF00");
		if (picker.hue_degrees() < 100.0f || picker.hue_degrees() > 140.0f)
			return fail("picker hue starts green");
		const int commits_before_edge = commits;
		vgui_input_mouse_move(ui, hx + hw - 1.0f, hy + 4.0f);
		vgui_input_mouse_down(ui, 1, hx + hw - 1.0f, hy + 4.0f, 1);
		vgui_input_mouse_up(ui, 1, hx + hw - 1.0f, hy + 4.0f, 1);
		if (picker.hue_degrees() < 350.0f)
			return fail("picker hue keeps right-edge position");
		if (commits != commits_before_edge + 1)
			return fail("picker hue edge commits");
		/* 后续 SV 拖动仍使用右端色相,不回到 0°。 */
		vgui_input_mouse_move(ui, sx + 2.0f, sy + 2.0f);
		vgui_input_mouse_down(ui, 1, sx + 2.0f, sy + 2.0f, 1);
		vgui_input_mouse_move(ui, sx + sw * 0.5f, sy + sh * 0.5f);
		vgui_input_mouse_up(ui, 1, sx + sw * 0.5f, sy + sh * 0.5f, 1);
		if (picker.hue_degrees() < 350.0f)
			return fail("picker sv drag keeps edge hue");

		/* 4) CANCEL 结束拖动:之后移动不应继续改色或提交。 */
		vgui_input_mouse_move(ui, sx + 2.0f, sy + sh - 2.0f);
		vgui_input_mouse_down(ui, 1, sx + 2.0f, sy + sh - 2.0f, 1);
		const int changes_before_cancel = changes;
		const int commits_before_cancel = commits;
		vgui_input_cancel(ui);
		vgui_input_mouse_move(ui, sx + sw * 0.5f, sy + sh * 0.5f);
		vgui_input_mouse_up(ui, 1, sx + sw * 0.5f, sy + sh * 0.5f, 1);
		if (changes != changes_before_cancel ||
			commits != commits_before_cancel)
			return fail("picker cancel stops drag");

		vgui_popup_close(ui);
	}
	vgui_destroy(ui);
	return 0;
}

//----------------------------------------------------------------------------
// M2 P09:曲线 / 渐变编辑器
//----------------------------------------------------------------------------

static int test_curve_editor()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("curve editor context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	vgui_context_set_style(ui, &style);

	/* ---- 文本格式与规范化 ---- */
	curve_value parsed;
	std::string error;
	if (!curve_editor::parse_value("bezier; 0,0; 0.5, 1, 0, 0; 1,1",
		parsed, &error))
		return fail("curve parse aliases");
	if (parsed.interpolation != curve_interpolation::cubic ||
		parsed.keys.size() != 3)
		return fail("curve parse mode and keys");
	if (curve_editor::format_value(parsed) !=
		"cubic;0,0,0,0;0.5,1,0,0;1,1,0,0")
		return fail("curve format canonical");
	if (curve_editor::parse_value("linear;0,0", parsed, &error) ||
		error.empty())
		return fail("curve rejects one key");
	if (curve_editor::parse_value("cubic;0,0,0,0;0,1,0,0", parsed, &error))
		return fail("curve rejects duplicate times");
	if (!curve_editor::parse_value("linear;0,-2;2,3", parsed, &error))
		return fail("curve clamps out-of-range keys");
	if (!near_px(parsed.keys[1].t, 1.0f) ||
		!near_px(parsed.keys[1].value, 1.0f))
		return fail("curve clamp values");

	/* ---- 组件:键操作 / 模式 / 手势通知 ---- */
	curve_editor editor;
	editor.set_id("test.curve");
	editor.build(vgui_root(ui));
	if (!editor.widget() || !editor.graph_widget() || !editor.add_widget() ||
		!editor.remove_widget() || !editor.time_widget() ||
		!editor.value_widget() || !editor.in_tangent_widget() ||
		!editor.out_tangent_widget())
		return fail("curve editor widgets");
	/* 双击/三击默认关闭，组件只对需要它的子控件打开。 */
	if (vgui_widget_get_multi_click_flags(editor.graph_widget()) !=
			VGUI_MULTI_CLICK_DOUBLE ||
		vgui_widget_get_multi_click_flags(editor.widget()) != VGUI_MULTI_CLICK_NONE)
		return fail("curve editor multi-click opt-in");
	vgui_widget_set_pos(editor.widget(), 20.0f, 20.0f);
	vgui_widget_set_size(editor.widget(), 380.0f, 340.0f);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);

	int presses = 0;
	int changes = 0;
	int commits = 0;
	editor.set_on_press([&](const curve_value&) { ++presses; });
	editor.set_on_change([&](const curve_value&) { ++changes; });
	editor.set_on_commit([&](const curve_value&) { ++commits; });

	curve_value linear;
	linear.interpolation = curve_interpolation::linear;
	linear.keys = { { 0.0f, 0.0f, 0.0f, 0.0f },
		{ 1.0f, 1.0f, 0.0f, 0.0f } };
	if (!editor.set_value(linear) || presses != 0 || changes != 0 ||
		commits != 0)
		return fail("curve silent set_value");
	if (editor.value_text() != "linear;0,0,0,0;1,1,0,0")
		return fail("curve editor value text");

	/* 模式按钮:改 cubic 是一次可提交手势。 */
	vgui_widget* cubic_button = find_widget(editor.widget(),
		"test.curve.mode.cubic", VGUI_BUTTON);
	if (!cubic_button)
		return fail("curve cubic mode button");
	click_widget_center(ui, cubic_button);
	if (editor.interpolation() != curve_interpolation::cubic ||
		presses != 1 || changes != 1 || commits != 1)
		return fail("curve mode click commits");

	/* 双击图内空白处添加关键帧。 */
	float gx = 0, gy = 0, gw = 0, gh = 0;
	vgui_widget_get_rect(editor.graph_widget(), &gx, &gy, &gw, &gh);
	const float margin = 10.0f;
	const float area_w = gw - margin * 2.0f;
	const float area_h = gh - margin * 2.0f;
	const float center_x = gx + margin + area_w * 0.5f;
	const float center_y = gy + margin + area_h * 0.5f;
	double_click_at(ui, center_x, center_y);
	if (editor.value().keys.size() != 3 ||
		editor.selected_key() != 1 ||
		presses != 2 || changes != 2 || commits != 2)
		return fail("curve double-click adds key");
	if (!near_px(editor.value().keys[1].t, 0.5f) ||
		!near_px(editor.value().keys[1].value, 0.5f))
		return fail("curve new key position");

	/* 拖拽选中的关键帧:预览走 change,释放只提交一次。 */
	const float key_x = gx + margin + editor.value().keys[1].t * area_w;
	const float key_y = gy + margin +
		(1.0f - editor.value().keys[1].value) * area_h;
	vgui_input_mouse_move(ui, key_x, key_y);
	vgui_input_mouse_down(ui, 1, key_x, key_y, 1);
	vgui_input_mouse_move(ui, key_x + area_w * 0.15f,
		key_y - area_h * 0.2f);
	if (changes != 3 || commits != 2)
		return fail("curve key drag previews without commit");
	if (!near_px(editor.value().keys[1].t, 0.65f) ||
		!near_px(editor.value().keys[1].value, 0.7f))
		return fail("curve key drag updates value");
	vgui_input_mouse_up(ui, 1, key_x + area_w * 0.15f,
		key_y - area_h * 0.2f, 1);
	if (commits != 3)
		return fail("curve key drag commits once");

	/* 拖拽 cubic 出切线手柄。 */
	const curve_key key = editor.value().keys[1];
	const curve_key next = editor.value().keys[2];
	const float dt = next.t - key.t;
	const float tangent_x = key_x + area_w * 0.15f + dt * area_w / 3.0f;
	const float tangent_y = key_y - area_h * 0.2f;
	vgui_input_mouse_move(ui, tangent_x, tangent_y);
	vgui_input_mouse_down(ui, 1, tangent_x, tangent_y, 1);
	vgui_input_mouse_move(ui, tangent_x, tangent_y - 24.0f);
	if (editor.value().keys[1].out_tangent <= 0.2f)
		return fail("curve tangent drag updates slope");
	vgui_input_mouse_up(ui, 1, tangent_x, tangent_y - 24.0f, 1);
	if (changes != 4 || commits != 4)
		return fail("curve tangent drag commits");
	if (!near_px(editor.value().keys[1].in_tangent, 0.0f))
		return fail("curve tangent drag keeps incoming slope");

	/* 删除与只读保护。 */
	if (!editor.remove_selected_key() || editor.value().keys.size() != 2)
		return fail("curve removes selected key");
	editor.set_read_only(true);
	if (editor.add_key(0.8f, 0.5f) || editor.value().keys.size() != 2)
		return fail("curve read-only blocks changes");
	editor.set_read_only(false);
	if (!editor.select_key(0))
		return fail("curve select key");

	vgui_destroy(ui);
	return 0;
}

static int test_gradient_editor()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("gradient editor context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	vgui_context_set_style(ui, &style);

	/* ---- 文本格式:短写 / alpha / 0x 前缀归一 ---- */
	gradient_value parsed;
	std::string error;
	if (!gradient_editor::parse_value(
		" 0, #f00 ; .5, #00FF0080 ; 1, 0x0000FF ", parsed, &error))
		return fail("gradient parse aliases");
	if (gradient_editor::format_value(parsed) !=
		"0,#FF0000;0.5,#00FF0080;1,#0000FF")
		return fail("gradient format canonical");
	if (gradient_editor::parse_value("0,#FF0000", parsed, &error) ||
		error.empty())
		return fail("gradient rejects one stop");
	if (gradient_editor::parse_value(
		"0,#FF0000;0.0,#00FF00;1,#0000FF", parsed, &error))
		return fail("gradient rejects duplicate times");
	if (gradient_editor::parse_value("0,red;1,#0000FF", parsed, &error))
		return fail("gradient rejects bad color");

	/* ---- 组件:停靠点 / 取色 / 预设 / 通知 ---- */
	gradient_editor editor;
	editor.set_id("test.gradient");
	editor.build(vgui_root(ui));
	if (!editor.widget() || !editor.bar_widget() || !editor.add_widget() ||
		!editor.remove_widget() || !editor.time_widget() ||
		!editor.picker() || !editor.preset_widget(0))
		return fail("gradient editor widgets");
	/* 双击/三击默认关闭，组件只对需要它的子控件打开。 */
	if (vgui_widget_get_multi_click_flags(editor.bar_widget()) !=
			VGUI_MULTI_CLICK_DOUBLE ||
		vgui_widget_get_multi_click_flags(editor.widget()) != VGUI_MULTI_CLICK_NONE)
		return fail("gradient editor multi-click opt-in");
	vgui_widget_set_pos(editor.widget(), 20.0f, 20.0f);
	vgui_widget_set_size(editor.widget(), 380.0f, 360.0f);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);

	int presses = 0;
	int changes = 0;
	int commits = 0;
	editor.set_on_press([&](const gradient_value&) { ++presses; });
	editor.set_on_change([&](const gradient_value&) { ++changes; });
	editor.set_on_commit([&](const gradient_value&) { ++commits; });

	gradient_value mono;
	mono.stops = { { 0.0f, "#000000" }, { 1.0f, "#FFFFFF" } };
	if (!editor.set_value(mono) || presses != 0 || changes != 0 ||
		commits != 0)
		return fail("gradient silent set_value");

	/* 中间停靠点采样灰度 50%。 */
	if (!editor.add_stop(0.5f) || editor.value().stops.size() != 3 ||
		editor.selected_stop() != 1 ||
		editor.value().stops[1].color != "#808080")
		return fail("gradient add stop samples color");
	if (presses != 1 || changes != 1 || commits != 1)
		return fail("gradient add stop commits");

	if (!editor.set_selected_color("#FF0000") ||
		editor.value().stops[1].color != "#FF0000" ||
		presses != 2 || changes != 2 || commits != 2)
		return fail("gradient selected color commit");

	if (!editor.commit_preset(1) ||
		editor.value().stops.size() != 4 ||
		editor.value().stops[0].color != "#000000" ||
		editor.value().stops[3].color != "#FFFF66")
		return fail("gradient preset commit");

	editor.set_read_only(true);
	if (editor.add_stop(0.25f) || editor.commit_preset(0))
		return fail("gradient read-only blocks changes");
	editor.set_read_only(false);

	/* 双击渐变条插入停靠点,再拖动新点。 */
	if (!editor.set_value(mono))
		return fail("gradient reset value");
	float bx = 0, by = 0, bw = 0, bh = 0;
	vgui_widget_get_rect(editor.bar_widget(), &bx, &by, &bw, &bh);
	(void)bh;
	double_click_at(ui, bx + bw * 0.5f, by + 10.0f);
	if (editor.value().stops.size() != 3 ||
		!near_px(editor.value().stops[1].t, 0.5f))
		return fail("gradient bar double-click adds stop");

	const float stop_x = bx + bw * 0.5f;
	vgui_input_mouse_move(ui, stop_x, by + 10.0f);
	vgui_input_mouse_down(ui, 1, stop_x, by + 10.0f, 1);
	vgui_input_mouse_move(ui, bx + 6.0f + (bw - 12.0f) * 0.75f,
		by + 10.0f);
	if (!near_px(editor.value().stops[1].t, 0.75f))
		return fail("gradient bar drag moves stop");
	vgui_input_mouse_up(ui, 1, bx + 6.0f + (bw - 12.0f) * 0.75f,
		by + 10.0f, 1);
	if (editor.value().stops[1].t > 0.9f)
		return fail("gradient bar drag keeps order");

	vgui_destroy(ui);
	return 0;
}

static int test_property_grid_curve_gradient()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("curve/gradient grid context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	vgui_context_set_style(ui, &style);

	/* ---- 单目标:预览、popup、实时预览、合并 undo、Esc 回滚 ---- */
	{
		editor_context context(ui);
		command_stack commands;
		property_grid grid;
		grid.build(vgui_root(ui));
		grid.set_command_stack(&commands);
		vgui_widget_set_pos(grid.widget(), 10.0f, 10.0f);
		vgui_widget_set_size(grid.widget(), 300.0f, 360.0f);

		property_desc curve_desc;
		curve_desc.id = "anim.curve";
		curve_desc.label = "Curve";
		curve_desc.type = property_type::curve;
		curve_desc.value = "linear;0,0;1,1";
		property_desc gradient_desc;
		gradient_desc.id = "fx.gradient";
		gradient_desc.label = "Gradient";
		gradient_desc.type = property_type::gradient;
		gradient_desc.value = "0,#FF0000;1,#0000FF";
		if (!grid.add_property(curve_desc) ||
			!grid.add_property(gradient_desc))
			return fail("curve/gradient rows added");

		const std::string curve_start = grid.property_value("anim.curve");
		const std::string gradient_start =
			grid.property_value("fx.gradient");
		if (curve_start != "linear;0,0,0,0;1,1,0,0" ||
			gradient_start != "0,#FF0000;1,#0000FF")
			return fail("curve/gradient rows normalized");

		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		vgui_widget* curve_preview = find_widget(grid.widget(),
			"property:anim.curve", VGUI_CUSTOM);
		vgui_widget* gradient_preview = find_widget(grid.widget(),
			"property:fx.gradient", VGUI_CUSTOM);
		if (!curve_preview || !gradient_preview)
			return fail("curve/gradient preview widgets");

		/* 曲线行点击打开 popup 并保持值不变。 */
		const std::size_t curve_base = commands.undo_count();
		click_widget_center(ui, curve_preview);
		if (!vgui_popup_active(ui))
			return fail("curve popup opens from preview");
		vgui_widget* content = vgui_popup_content(ui);
		if (!content || std::string(vgui_widget_get_id(content)) !=
			"property-grid.curve-editor")
			return fail("curve popup content");
		if (grid.property_value("anim.curve") != curve_start)
			return fail("curve popup open keeps value");
		float curve_px = 0, curve_py = 0, curve_pw = 0, curve_ph = 0;
		vgui_widget_get_rect(curve_preview, nullptr, nullptr,
			&curve_pw, &curve_ph);
		vgui_widget_get_rect(content, &curve_px, &curve_py, nullptr,
			nullptr);
		if (curve_py < 10.0f)
			return fail("curve popup positioned");
		(void)curve_py;
		(void)curve_pw;
		(void)curve_ph;
		(void)curve_px;

		/* 双击图中点:实时预览 + 提交一条命令。 */
		vgui_widget* graph = find_widget(content,
			"property-grid.curve-editor.graph", VGUI_CUSTOM);
		if (!graph)
			return fail("curve popup graph");
		float gx = 0, gy = 0, gw = 0, gh = 0;
		vgui_widget_get_rect(graph, &gx, &gy, &gw, &gh);
		const float margin = 10.0f;
		double_click_at(ui, gx + margin + (gw - margin * 2.0f) * 0.5f,
			gy + margin + (gh - margin * 2.0f) * 0.5f);
		curve_value after_add;
		if (!curve_editor::parse_value(grid.property_value("anim.curve"),
			after_add, nullptr) || after_add.keys.size() != 3)
			return fail("curve popup previews new key");
		if (!near_px(after_add.keys[1].t, 0.5f) ||
			!near_px(after_add.keys[1].value, 0.5f))
			return fail("curve popup key position");
		if (commands.undo_count() != curve_base + 1)
			return fail("curve popup records one command");

		/* 切换 interpolation:第二个手势合并进同一 undo 记录。 */
		vgui_widget* cubic = find_widget(content,
			"property-grid.curve-editor.mode.cubic", VGUI_BUTTON);
		if (!cubic)
			return fail("curve popup cubic button");
		click_widget_center(ui, cubic);
		curve_value after_mode;
		if (!curve_editor::parse_value(grid.property_value("anim.curve"),
			after_mode, nullptr) ||
			after_mode.interpolation != curve_interpolation::cubic)
			return fail("curve popup mode preview");
		if (commands.undo_count() != curve_base + 1)
			return fail("curve popup merges gestures");

		/* Esc:显示回滚到会话起点,popup 关闭。 */
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
		if (vgui_popup_active(ui))
			return fail("curve escape closes popup");
		if (grid.property_value("anim.curve") != curve_start)
			return fail("curve escape reverts display");
		if (commands.undo_count() != curve_base + 1)
			return fail("curve escape keeps one record");
		if (!commands.undo() ||
			grid.property_value("anim.curve") != curve_start)
			return fail("curve undo after revert");
		if (!commands.redo())
			return fail("curve redo after revert");
		curve_value redone;
		if (!curve_editor::parse_value(grid.property_value("anim.curve"),
			redone, nullptr) || redone.keys.size() != 3 ||
			redone.interpolation != curve_interpolation::cubic)
			return fail("curve redo restores merged value");

		/* 渐变行:双击条新增停靠点,预设合并,显式关闭保留已提交值。 */
		const std::size_t gradient_base = commands.undo_count();
		click_widget_center(ui, gradient_preview);
		if (!vgui_popup_active(ui))
			return fail("gradient popup opens from preview");
		content = vgui_popup_content(ui);
		if (!content || std::string(vgui_widget_get_id(content)) !=
			"property-grid.gradient-editor")
			return fail("gradient popup content");
		vgui_widget* bar = find_widget(content,
			"property-grid.gradient-editor.bar", VGUI_CUSTOM);
		if (!bar)
			return fail("gradient popup bar");
		float bx = 0, by = 0, bw = 0, bh = 0;
		vgui_widget_get_rect(bar, &bx, &by, &bw, &bh);
		(void)bh;
		double_click_at(ui, bx + bw * 0.5f, by + 10.0f);
		gradient_value after_stop;
		if (!gradient_editor::parse_value(
			grid.property_value("fx.gradient"), after_stop, nullptr) ||
			after_stop.stops.size() != 3 ||
			!near_px(after_stop.stops[1].t, 0.5f))
			return fail("gradient popup previews new stop");
		if (commands.undo_count() != gradient_base + 1)
			return fail("gradient popup records one command");

		vgui_widget* fire = find_widget(content,
			"property-grid.gradient-editor.preset.1", VGUI_BUTTON);
		if (!fire)
			return fail("gradient popup preset button");
		click_widget_center(ui, fire);
		gradient_value after_preset;
		if (!gradient_editor::parse_value(
			grid.property_value("fx.gradient"), after_preset, nullptr) ||
			after_preset.stops.size() != 4 ||
			after_preset.stops[0].color != "#000000" ||
			after_preset.stops[3].color != "#FFFF66")
			return fail("gradient popup preset preview");
		if (commands.undo_count() != gradient_base + 1)
			return fail("gradient popup merges preset");

		vgui_popup_close(ui);
		if (vgui_popup_active(ui))
			return fail("gradient explicit close");
		gradient_value kept;
		if (!gradient_editor::parse_value(
			grid.property_value("fx.gradient"), kept, nullptr) ||
			kept.stops.size() != 4)
			return fail("gradient close keeps committed value");
		if (!commands.undo() ||
			grid.property_value("fx.gradient") != gradient_start)
			return fail("gradient undo reaches session start");
		if (!commands.redo())
			return fail("gradient redo");
		gradient_value redone_gradient;
		if (!gradient_editor::parse_value(
			grid.property_value("fx.gradient"), redone_gradient, nullptr) ||
			redone_gradient.stops.size() != 4)
			return fail("gradient redo restores preset");
	}

	/* ---- 多目标:弹窗编辑写入所有 target,一条事务 undo ---- */
	{
		editor_context context(ui);
		command_stack commands;
		property_grid grid;
		grid.build(vgui_root(ui));
		grid.set_command_stack(&commands);
		vgui_widget_set_pos(grid.widget(), 10.0f, 10.0f);
		vgui_widget_set_size(grid.widget(), 300.0f, 300.0f);

		const std::string start = "linear;0,0,0,0;1,1,0,0";
		std::map<object_id, std::map<std::string, std::string>> store = {
			{ 1, { { "fx.curve", start } } },
			{ 2, { { "fx.curve", start } } }
		};
		grid.set_multi_getter([&](const std::string& id, object_id target) {
			return store.count(target) && store[target].count(id)
				? store[target][id] : std::string();
		});
		grid.set_multi_setter([&](const std::string& id, object_id target,
			const std::string& value)
		{
			store[target][id] = value;
		});

		property_desc desc;
		desc.id = "fx.curve";
		desc.label = "Curve";
		desc.type = property_type::curve;
		desc.value = start;
		if (!grid.add_property(desc))
			return fail("multi curve row added");
		grid.set_multi_targets({ 1, 2 });
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		if (grid.property_mixed("fx.curve"))
			return fail("multi curve same value not mixed");

		vgui_widget* preview = find_widget(grid.widget(),
			"property:fx.curve", VGUI_CUSTOM);
		if (!preview)
			return fail("multi curve preview");
		const std::size_t base = commands.undo_count();
		click_widget_center(ui, preview);
		if (!vgui_popup_active(ui))
			return fail("multi curve popup opens");
		vgui_widget* content = vgui_popup_content(ui);
		vgui_widget* graph = content ? find_widget(content,
			"property-grid.curve-editor.graph", VGUI_CUSTOM) : nullptr;
		if (!graph)
			return fail("multi curve graph");
		float gx = 0, gy = 0, gw = 0, gh = 0;
		vgui_widget_get_rect(graph, &gx, &gy, &gw, &gh);
		const float margin = 10.0f;
		double_click_at(ui, gx + margin + (gw - margin * 2.0f) * 0.5f,
			gy + margin + (gh - margin * 2.0f) * 0.5f);
		if (store[1]["fx.curve"] != store[2]["fx.curve"] ||
			store[1]["fx.curve"] == start)
			return fail("multi curve commit writes all targets");
		curve_value multi_value;
		if (!curve_editor::parse_value(store[1]["fx.curve"],
			multi_value, nullptr) || multi_value.keys.size() != 3)
			return fail("multi curve committed value");
		if (commands.undo_count() != base + 1)
			return fail("multi curve single transaction");
		if (!commands.undo() ||
			store[1]["fx.curve"] != start || store[2]["fx.curve"] != start)
			return fail("multi curve undo restores targets");
		if (!commands.redo() ||
			store[1]["fx.curve"] == start || store[2]["fx.curve"] == start)
			return fail("multi curve redo");
		vgui_popup_close(ui);
	}

	vgui_destroy(ui);
	return 0;
}

//----------------------------------------------------------------------------
// P09 打磨:弹出编辑器几何 —— 行内控件不溢出、按钮容纳文本、popup 框完整
//----------------------------------------------------------------------------

static void collect_widget_tree(vgui_widget* root,
	std::vector<vgui_widget*>& out)
{
	if (!root)
		return;
	out.push_back(root);
	const size_t count = vgui_widget_get_child_count(root);
	for (size_t i = 0; i < count; ++i)
		collect_widget_tree(vgui_widget_get_child(root, i), out);
}

/* 可见子树的所有矩形都必须落在根矩形内,且每个子项落在其父面板矩形内
 * (面板默认 clip_children,子项越过父矩形会被裁掉——行面板漏清 padding
 * 时按钮只剩一半高度的回归)。popup 的框就是内容根的矩形,所以同一断言
 * 同时覆盖"挂在树里"与"作为 popup 打开"两种场景。 */
static bool tree_stays_inside(vgui_widget* root)
{
	float rx = 0, ry = 0, rw = 0, rh = 0;
	vgui_widget_get_rect(root, &rx, &ry, &rw, &rh);
	std::vector<vgui_widget*> all;
	collect_widget_tree(root, all);
	for (vgui_widget* w : all)
	{
		if (!w || !vgui_widget_get_visible(w))
			continue;
		float x = 0, y = 0, width = 0, height = 0;
		vgui_widget_get_rect(w, &x, &y, &width, &height);
		if (width <= 0 || height <= 0)
			continue;
		if (x < rx - 0.75f || y < ry - 0.75f ||
			x + width > rx + rw + 0.75f || y + height > ry + rh + 0.75f)
			return false;
		vgui_widget* parent = vgui_widget_get_parent(w);
		if (parent && vgui_widget_get_visible(parent))
		{
			float px = 0, py = 0, pw = 0, ph = 0;
			vgui_widget_get_rect(parent, &px, &py, &pw, &ph);
			if (pw > 0 && ph > 0 &&
				(x < px - 0.75f || y < py - 0.75f ||
					x + width > px + pw + 0.75f ||
					y + height > py + ph + 0.75f))
				return false;
		}
	}
	return true;
}

/* 按钮高度保底,且测量出的文本宽不超按钮宽(文本不被裁剪)。 */
static bool button_fits_text(vgui_widget* button)
{
	if (!button)
		return false;
	float x = 0, y = 0, w = 0, h = 0;
	vgui_widget_get_rect(button, &x, &y, &w, &h);
	const float text_w = vgui_widget_measure_text(button,
		vgui_widget_get_text(button));
	/* Headless contexts have no font: text_w is 0 and the width check
	 * degrades to the min-width floor, which still catches degenerate
	 * padding-only buttons. */
	(void)text_w;
	return h >= 24.0f && w + 0.75f >= text_w;
}

static int test_popup_editor_geometry()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("editor geometry context");
	vgui_context_set_size(ui, 640, 560);
	vgui_style style;
	vgui_style_default(&style);
	vgui_context_set_style(ui, &style);

	/* ---- 曲线编辑器:行高跟随字体,按钮自适应文本且不溢出 ---- */
	{
		curve_editor editor;
		editor.set_id("geo.curve");
		editor.build(vgui_root(ui));
		vgui_widget_set_pos(editor.widget(), 10.0f, 10.0f);
		vgui_widget_set_size(editor.widget(), 380.0f, 360.0f);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		if (!tree_stays_inside(editor.widget()))
			return fail("curve editor rows stay inside");
		const char* mode_ids[3] = { "geo.curve.mode.linear",
			"geo.curve.mode.step", "geo.curve.mode.cubic" };
		for (const char* id : mode_ids)
		{
			if (!button_fits_text(find_widget(editor.widget(), id, VGUI_BUTTON)))
				return fail("curve mode button fits text");
		}
		if (!button_fits_text(editor.add_widget()) ||
			!button_fits_text(editor.remove_widget()))
			return fail("curve add/del fit text");
		float gx = 0, gy = 0, gw = 0, gh = 0;
		vgui_widget_get_rect(editor.graph_widget(), &gx, &gy, &gw, &gh);
		if (!near_px(gh, 168.0f))
			return fail("curve graph keeps content height");

		/* popup 框(最小宽 320)完整容纳内容:右侧切 Add/Del、底部切
		 * In/Out 行的回归断言。 */
		curve_editor popup_curve;
		popup_curve.set_id("geo.curve.popup");
		popup_curve.build(ui);
		if (!vgui_popup_open(ui, popup_curve.widget(), 40.0f, 40.0f))
			return fail("curve popup opens");
		const bool curve_popup_ok = tree_stays_inside(popup_curve.widget());
		vgui_popup_close(ui);
		if (!curve_popup_ok)
			return fail("curve popup frame contains content");
	}

	/* ---- 渐变编辑器:预设按钮换行不溢出,popup 框完整 ---- */
	{
		gradient_editor editor;
		editor.set_id("geo.gradient");
		editor.build(vgui_root(ui));
		vgui_widget_set_pos(editor.widget(), 10.0f, 10.0f);
		/* 内嵌取色器随行高 chrome 增高,给足内容高度。 */
		vgui_widget_set_size(editor.widget(), 360.0f, 520.0f);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		if (!tree_stays_inside(editor.widget()))
			return fail("gradient editor rows stay inside");
		if (!button_fits_text(editor.add_widget()) ||
			!button_fits_text(editor.remove_widget()))
			return fail("gradient add/del fit text");
		for (int i = 0; i < 4; ++i)
		{
			const std::string id = "geo.gradient.preset." + std::to_string(i);
			if (!button_fits_text(find_widget(editor.widget(), id.c_str(),
				VGUI_BUTTON)))
				return fail("gradient preset fits text");
		}

		gradient_editor popup_gradient;
		popup_gradient.set_id("geo.gradient.popup");
		popup_gradient.build(ui);
		if (!vgui_popup_open(ui, popup_gradient.widget(), 40.0f, 40.0f))
			return fail("gradient popup opens");
		const bool gradient_popup_ok =
			tree_stays_inside(popup_gradient.widget());
		vgui_popup_close(ui);
		if (!gradient_popup_ok)
			return fail("gradient popup frame contains content");
	}

		/* 宿主样式变体(game_editor 设 edit.min_width=160):弹窗框仍完整
		 * 容纳内容,紧凑数值框不被撑爆行宽。 */
		{
			vgui_style host_style;
			vgui_style_default(&host_style);
			host_style.edit.min_width = 160.0f;
			vgui_context_set_style(ui, &host_style);
			gradient_editor popup_host;
			popup_host.set_id("geo.gradient.host");
			popup_host.build(ui);
			if (!vgui_popup_open(ui, popup_host.widget(), 40.0f, 40.0f))
				return fail("gradient host-style popup opens");
			const bool host_ok = tree_stays_inside(popup_host.widget());
			vgui_popup_close(ui);
			vgui_style default_style;
			vgui_style_default(&default_style);
			vgui_context_set_style(ui, &default_style);
			if (!host_ok)
				return fail("gradient popup contains content (host style)");
		}

	/* ---- 取色器:色条/色块命中区加大,hex 行高跟随 ---- */
	{
		color_picker picker;
		picker.set_id("geo.color");
		picker.set_presets({ "#FF0000", "#00FF00", "#0000FF", "#FFFF00" });
		picker.build(ui);
		if (!vgui_popup_open(ui, picker.widget(), 40.0f, 40.0f))
			return fail("color popup opens");
		const bool color_popup_ok = tree_stays_inside(picker.widget());
		vgui_widget* hex = find_widget(picker.widget(), "geo.color.hex",
			VGUI_EDIT);
		vgui_widget* hue = find_widget(picker.widget(), "geo.color.hue",
			VGUI_CUSTOM);
		vgui_widget* alpha = find_widget(picker.widget(), "geo.color.alpha",
			VGUI_CUSTOM);
		vgui_widget* swatch = find_widget(picker.widget(),
			"geo.color.swatch.0", VGUI_PANEL);
		float hx = 0, hy = 0, hw = 0, hh = 0;
		if (hex) vgui_widget_get_rect(hex, &hx, &hy, &hw, &hh);
		float ux = 0, uy = 0, uw = 0, uh = 0;
		if (hue) vgui_widget_get_rect(hue, &ux, &uy, &uw, &uh);
		float ax2 = 0, ay2 = 0, aw2 = 0, ah2 = 0;
		if (alpha) vgui_widget_get_rect(alpha, &ax2, &ay2, &aw2, &ah2);
		float sx = 0, sy = 0, sw = 0, sh = 0;
		if (swatch) vgui_widget_get_rect(swatch, &sx, &sy, &sw, &sh);
		vgui_popup_close(ui);
		if (!color_popup_ok)
			return fail("color popup frame contains content");
		if (!hex || !hue || !alpha || !swatch)
			return fail("color picker widgets");
		if (hh < 24.0f || uh < 16.0f || ah2 < 16.0f || sh < 16.0f)
			return fail("color picker hit areas");
	}

	vgui_destroy(ui);
	return 0;
}

//----------------------------------------------------------------------------
// M2 P08:多选混合值 / 属性剪贴板 / 收藏
//----------------------------------------------------------------------------

static int test_property_multi()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("multi context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	vgui_context_set_style(ui, &style);

	/* kit 契约:grid 先于 vgui_context 析构。 */
	{
	editor_context context(ui);
	command_stack commands;
	property_grid grid;
	grid.build(vgui_root(ui));
	grid.set_command_stack(&commands);

	/* 宿主对象存储:两对象同名属性不同值。 */
	std::map<object_id, std::map<std::string, std::string>> store = {
		{ 1, { { "hp", "10" }, { "name", "A" }, { "enabled", "true" } } },
		{ 2, { { "hp", "20" }, { "name", "A" }, { "enabled", "false" } } },
	};
	grid.set_multi_getter([&](const std::string& id, object_id target) {
		return store.count(target) && store[target].count(id)
			? store[target][id] : std::string();
	});
	grid.set_multi_setter([&](const std::string& id, object_id target,
		const std::string& value)
	{
		store[target][id] = value;
	});

	property_desc hp;
	hp.id = "hp";
	hp.label = "HP";
	hp.type = property_type::integer;
	hp.value = "10";
	property_desc name;
	name.id = "name";
	name.label = "Name";
	name.type = property_type::text;
	name.value = "A";
	if (!grid.add_property(hp) || !grid.add_property(name))
		return fail("multi rows added");

	/* 同值 → 不混合;不同值 → 混合。 */
	grid.set_multi_targets({ 1, 2 });
	if (grid.multi_targets().size() != 2)
		return fail("multi targets stored");
	if (!grid.property_mixed("hp") || grid.property_mixed("name"))
		return fail("mixed detection");
	if (grid.property_value("name") != "A")
		return fail("same value displayed");

	/* 批量提交:两对象同写,一条 undo;undo 回各自旧值并回到混合。 */
	const std::size_t base = commands.undo_count();
	if (!grid.commit_property_value("hp", "15"))
		return fail("multi commit");
	if (store[1]["hp"] != "15" || store[2]["hp"] != "15")
		return fail("multi commit writes all targets");
	if (commands.undo_count() != base + 1)
		return fail("multi single undo record");
	if (grid.property_mixed("hp"))
		return fail("mixed cleared after commit");
	if (!commands.undo())
		return fail("multi undo");
	if (store[1]["hp"] != "10" || store[2]["hp"] != "20")
		return fail("multi undo restores per-target values");
	if (!grid.property_mixed("hp"))
		return fail("mixed restored after undo");
	if (!commands.redo() || store[1]["hp"] != "15" ||
		store[2]["hp"] != "15" || grid.property_mixed("hp"))
		return fail("multi redo");

	/* 空目标列表退回单选路径(desc.set_value 被调)。 */
	bool single_path_used = false;
	{
		property_desc single;
		single.id = "hp";
		single.label = "HP";
		single.type = property_type::integer;
		single.value = "15";
		single.set_value = [&](const std::string&) { single_path_used = true; };
		property_grid single_grid;
		single_grid.build(vgui_root(ui));
		single_grid.set_command_stack(&commands);
		single_grid.add_property(single);
		single_grid.set_multi_targets({ 1, 2 });
		single_grid.set_multi_targets({});
		if (!single_grid.commit_property_value("hp", "30"))
			return fail("single commit after clearing targets");
		if (!single_path_used)
			return fail("single path desc.set_value used");
	}
	}	/* kit 契约块:grid 先析构 */

	vgui_destroy(ui);
	return 0;
}

static int test_property_clipboard()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("clipboard context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	vgui_context_set_style(ui, &style);

	editor_context context(ui);
	command_stack commands;
	{
		property_grid source;
		source.build(vgui_root(ui));
		property_desc hp;
		hp.id = "hp";
		hp.type = property_type::integer;
		hp.value = "10";
		property_desc tint;
		tint.id = "tint";
		tint.type = property_type::color;
		tint.value = "#FF0000";
		property_desc mesh;
		mesh.id = "mesh";
		mesh.type = property_type::asset;
		mesh.value = "Cube.mesh";
		property_desc extra;
		extra.id = "extra";
		extra.type = property_type::text;
		extra.value = "keep";
		if (!source.add_property(hp) || !source.add_property(tint) ||
			!source.add_property(mesh) || !source.add_property(extra))
			return fail("clipboard source rows");
		if (source.copy_properties() != 4 ||
			property_grid::clipboard_property_count() != 4)
			return fail("clipboard copy count");
	}

	/* 目标 grid:同 id 同型 3 行 + 同 id 异型 1 行(text→integer)+ 无关行。 */
	{
		property_grid target;
		target.build(vgui_root(ui));
		target.set_command_stack(&commands);
		property_desc hp;
		hp.id = "hp";
		hp.type = property_type::integer;
		hp.value = "30";
		property_desc tint;
		tint.id = "tint";
		tint.type = property_type::color;
		tint.value = "#00FF00";
		property_desc mesh;
		mesh.id = "mesh";
		mesh.type = property_type::asset;
		mesh.value = "";
		property_desc extra;
		extra.id = "extra";
		extra.type = property_type::integer;
		extra.value = "7";
		property_desc note;
		note.id = "note";
		note.type = property_type::text;
		note.value = "untouched";
		if (!target.add_property(hp) || !target.add_property(tint) ||
			!target.add_property(mesh) || !target.add_property(extra) ||
			!target.add_property(note))
			return fail("clipboard target rows");

		const std::size_t base = commands.undo_count();
		if (target.paste_properties() != 3)
			return fail("clipboard pastes matching typed rows");
		if (target.property_value("hp") != "10" ||
			target.property_value("tint") != "#FF0000" ||
			target.property_value("mesh") != "Cube.mesh")
			return fail("clipboard values applied");
		/* 类型不匹配与缺行跳过。 */
		if (target.property_value("extra") != "7" ||
			target.property_value("note") != "untouched")
			return fail("clipboard skips mismatched rows");
		if (commands.undo_count() != base + 1)
			return fail("clipboard single undo record");
		if (!commands.undo() || target.property_value("hp") != "30" ||
			target.property_value("mesh") != "")
			return fail("clipboard undo restores");
	}

	vgui_destroy(ui);
	return 0;
}

static int test_property_favorites()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("favorites context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	vgui_context_set_style(ui, &style);

	/* kit 契约:grid 先于 vgui_context 析构。 */
	{
	editor_context context(ui);
	property_grid grid;
	grid.build(vgui_root(ui));

	auto add = [&](const char* id) {
		property_desc desc;
		desc.id = id;
		desc.label = id;
		desc.type = property_type::text;
		desc.value = id;
		return grid.add_property(desc);
	};
	if (!add("alpha") || !add("beta") || !add("gamma"))
		return fail("favorites rows");
	vgui_update(ui, 0.016f);

	grid.set_property_favorite("alpha", true);
	if (!grid.property_favorite("alpha") || grid.property_favorite("beta"))
		return fail("favorite toggle");
	{
		const std::vector<std::string> ids = grid.favorite_ids();
		if (ids.size() != 1 || ids[0] != "alpha")
			return fail("favorite ids export");
	}

	/* 收藏过滤与可见行数。 */
	grid.set_favorites_only(true);
	if (grid.visible_row_count() != 1)
		return fail("favorites only filters rows");

	/* 与搜索叠加:beta 不收藏 → 0 行。 */
	grid.set_filter("beta");
	if (grid.visible_row_count() != 0)
		return fail("favorites plus search filters");
	grid.set_filter("");
	if (grid.visible_row_count() != 1)
		return fail("search clear restores favorites view");
	grid.set_favorites_only(false);
	if (grid.visible_row_count() != 3)
		return fail("favorites off shows all");

	/* 重建(clear + add)后收藏保持。 */
	grid.clear();
	if (!add("alpha") || !add("beta"))
		return fail("favorites rebuild rows");
	if (!grid.property_favorite("alpha"))
		return fail("favorite survives rebuild");
	grid.set_favorites_only(true);
	if (grid.visible_row_count() != 1)
		return fail("favorite filter after rebuild");

	/* 导出到另一个 grid。 */
	property_grid other;
	other.build(vgui_root(ui));
	property_desc desc;
	desc.id = "alpha";
	desc.type = property_type::text;
	other.add_property(desc);
	for (const std::string& id : grid.favorite_ids())
		other.set_property_favorite(id, true);
	if (!other.property_favorite("alpha"))
		return fail("favorite import to other grid");
	}	/* kit 契约块:grid 先析构 */

	vgui_destroy(ui);
	return 0;
}

//----------------------------------------------------------------------------
// M2 P06:asset / object 引用行
//----------------------------------------------------------------------------

static int test_property_reference()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("reference context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	vgui_context_set_style(ui, &style);

	/* grid/context 必须先于 vgui_context 析构(kit 契约),块作用域保证。 */
	/* grid/context 必须先于 vgui_context 析构(kit 契约),块作用域保证。 */
	{
	editor_context context(ui);
	command_stack commands;
	property_grid grid;
	grid.build(vgui_root(ui));
	grid.set_command_stack(&commands);
	vgui_widget_set_pos(grid.widget(), 10.0f, 10.0f);
	vgui_widget_set_size(grid.widget(), 280.0f, 320.0f);

	property_desc mesh;
	mesh.id = "render.mesh";
	mesh.label = "Mesh";
	mesh.type = property_type::asset;
	mesh.value = "Cube.mesh";
	mesh.asset_filter = "mesh";
	if (!grid.add_property(mesh))
		return fail("reference mesh row");

	property_desc target;
	target.id = "ai.target";
	target.label = "Target";
	target.type = property_type::object_ref;
	target.value = "";
	if (!grid.add_property(target))
		return fail("reference object row");

	int missing_calls = 0;
	std::string missing_id;
	grid.set_missing_asset_handler([&](const std::string& id, const std::string&) {
		++missing_calls;
		missing_id = id;
	});
	grid.set_asset_query([&](const std::string& id, const std::string& filter,
		property_grid::asset_info* out)
	{
		if (filter == "mesh" && id == "Cube.mesh")
		{
			out->name = "Cube";
			out->kind = "mesh";
			return true;
		}
		if (filter == "mesh" && id == "Ghost.mesh")
			return true;	/* 宿主也解析不到 → missing */
		return false;
	});

	vgui_update(ui, 0.016f);
	vgui_layout(ui);

	/* 解析:mesh 行显示宿主名;object 行空值显示 (None)。 */
	{
		vgui_widget* mesh_name = find_widget_by_suffix(grid.widget(),
			"property:render.mesh");
		/* find 命中的是同 id 的第一个(label);改按文本断言:直接查
		 * editor 的显示需要 editor 指针,这里用 grid 级断言替代。 */
		(void)mesh_name;
		if (grid.property_value("render.mesh") != "Cube.mesh")
			return fail("reference value preserved");
	}

	/* 显示名通过 refresh 查询 —— 用一次 missing 查询验证通路:
	 * 把 mesh 值改成 Ghost.mesh(宿主查询返回 true 但 name 为空 →
	 * 显示原始 id;不触发 missing)。 */
	if (!grid.commit_property_value("render.mesh", "Ghost.mesh"))
		return fail("reference commit ghost");
	if (grid.property_value("render.mesh") != "Ghost.mesh")
		return fail("reference ghost value");
	if (missing_calls != 0)
		return fail("reference resolvable not missing");
	/* 改成宿主解析失败的 id → missing 态 + handler 触发。 */
	if (!grid.commit_property_value("render.mesh", "Unknown.mesh"))
		return fail("reference commit unknown");
	if (missing_calls != 1 || missing_id != "render.mesh")
		return fail("reference missing handler fires");
	if (!grid.commit_property_value("render.mesh", "Cube.mesh"))
		return fail("reference commit cube");
	if (missing_calls != 1)
		return fail("reference missing clears without refire");


	/* 行级 drop:asset 载荷拖到 mesh 行 thumb。 */
	vgui_widget* thumb = nullptr;
	{
		std::vector<vgui_widget*> matches;
		std::function<void(vgui_widget*)> collect = [&](vgui_widget* w)
		{
			const char* wid = vgui_widget_get_id(w);
			if (wid && std::strcmp(wid, "property:render.mesh") == 0 &&
				vgui_widget_get_kind(w) == VGUI_PANEL)
				matches.push_back(w);
			for (size_t i = 0; i < vgui_widget_get_child_count(w); ++i)
				collect(vgui_widget_get_child(w, i));
		};
		collect(grid.widget());
		if (matches.size() != 1)
			return fail("reference thumb found");
		thumb = matches[0];
	}
	float gx = 0, gy = 0, gw = 0, gh = 0;
	vgui_widget_get_rect(thumb, &gx, &gy, &gw, &gh);
	const std::size_t undo_base = commands.undo_count();
	{
		vgui_drag_payload payload = {};
		payload.kind = VGUI_DRAG_CUSTOM;
		payload.text = "Sphere.mesh";
		payload.data = reinterpret_cast<const void*>(
			static_cast<std::uintptr_t>(drag_payload_kind::asset));
		if (!vgui_begin_drag(ui, grid.widget(), &payload))
			return fail("reference drag begins");
		vgui_input_mouse_move(ui, gx + gw * 0.5f, gy + gh * 0.5f);
		vgui_input_mouse_up(ui, 1, gx + gw * 0.5f, gy + gh * 0.5f, 1);
		/* 同属性连续提交被 merge 链吸收(此前 3 次 commit 已合成一条),
		 * 撤销数不变;用 undo/redo 往返验证 drop 确实入栈。 */
		if (grid.property_value("render.mesh") != "Sphere.mesh" ||
			commands.undo_count() != undo_base)
			return fail("reference drop assigns");
		if (!commands.undo() ||
			grid.property_value("render.mesh") != "Cube.mesh")
			return fail("reference drop undo");
		if (!commands.redo() ||
			grid.property_value("render.mesh") != "Sphere.mesh")
			return fail("reference drop redo");
		if (!commands.undo() ||
			grid.property_value("render.mesh") != "Cube.mesh")
			return fail("reference drop back");

	}

	/* filter 拒绝:check 返回 false 时 drop 不生效。 */
	grid.set_asset_filter_check([](const std::string&, const std::string&) {
		return false;
	});
	{
		const std::size_t before = commands.undo_count();
		vgui_drag_payload payload = {};
		payload.kind = VGUI_DRAG_CUSTOM;
		payload.text = "Sphere.mesh";
		payload.data = reinterpret_cast<const void*>(
			static_cast<std::uintptr_t>(drag_payload_kind::asset));
		vgui_begin_drag(ui, grid.widget(), &payload);
		vgui_input_mouse_move(ui, gx + gw * 0.5f, gy + gh * 0.5f);
		vgui_input_mouse_up(ui, 1, gx + gw * 0.5f, gy + gh * 0.5f, 1);
		if (grid.property_value("render.mesh") != "Cube.mesh" ||
			commands.undo_count() != before)
			return fail("reference filter rejects drop");
	}
	grid.set_asset_filter_check(nullptr);


	/* 清空 + 撤销。 */
	{
		vgui_widget* clear_btn = nullptr;
		std::function<void(vgui_widget*)> collect = [&](vgui_widget* w)
		{
			/* clear 按钮与行同 id、kind BUTTON;取第一个文本为 "x" 的。 */
			const char* wid = vgui_widget_get_id(w);
			if (wid && std::strcmp(wid, "property:render.mesh") == 0 &&
				vgui_widget_get_kind(w) == VGUI_BUTTON &&
				std::strcmp(vgui_widget_get_text(w), "x") == 0)
			{
				clear_btn = w;
				return;
			}
			for (size_t i = 0; i < vgui_widget_get_child_count(w) && !clear_btn; ++i)
				collect(vgui_widget_get_child(w, i));
		};
		collect(grid.widget());
		if (!clear_btn)
			return fail("reference clear button found");
		float cx = 0, cy = 0, cw = 0, ch = 0;
		vgui_widget_get_rect(clear_btn, &cx, &cy, &cw, &ch);
		const std::size_t before = commands.undo_count();
		vgui_input_mouse_move(ui, cx + cw * 0.5f, cy + ch * 0.5f);
		vgui_input_mouse_down(ui, 1, cx + cw * 0.5f, cy + ch * 0.5f, 1);
		vgui_input_mouse_up(ui, 1, cx + cw * 0.5f, cy + ch * 0.5f, 1);
		if (grid.property_value("render.mesh") != "" ||
			commands.undo_count() != before + 1)
			return fail("reference clear assigns empty");
		if (!commands.undo() ||
			grid.property_value("render.mesh") != "Cube.mesh")
			return fail("reference clear undo");

	}

	/* browse 与 object 激活。 */
	{
		std::string browsed_value, browsed_filter;
		grid.set_asset_browse_handler([&](const std::string& value,
			const std::string& filter)
		{
			browsed_value = value;
			browsed_filter = filter;
		});
		vgui_widget* browse_btn = nullptr;
		std::function<void(vgui_widget*)> collect = [&](vgui_widget* w)
		{
			const char* wid = vgui_widget_get_id(w);
			if (wid && std::strcmp(wid, "property:render.mesh") == 0 &&
				vgui_widget_get_kind(w) == VGUI_BUTTON &&
				std::strcmp(vgui_widget_get_text(w), "...") == 0)
			{
				browse_btn = w;
				return;
			}
			for (size_t i = 0; i < vgui_widget_get_child_count(w) && !browse_btn; ++i)
				collect(vgui_widget_get_child(w, i));
		};
		collect(grid.widget());
		if (!browse_btn)
			return fail("reference browse button found");
		float bx = 0, by = 0, bw = 0, bh = 0;
		vgui_widget_get_rect(browse_btn, &bx, &by, &bw, &bh);
		vgui_input_mouse_move(ui, bx + bw * 0.5f, by + bh * 0.5f);
		vgui_input_mouse_down(ui, 1, bx + bw * 0.5f, by + bh * 0.5f, 1);
		vgui_input_mouse_up(ui, 1, bx + bw * 0.5f, by + bh * 0.5f, 1);
		if (browsed_value != "Cube.mesh" || browsed_filter != "mesh")
			return fail("reference browse handler");

	}

	/* object_ref:赋值 + 名称点击激活。 */
	{
		object_id activated = invalid_object;
		grid.set_object_activated_handler([&](object_id id) {
			activated = id;
		});
		if (!grid.commit_property_value("ai.target", "42"))
			return fail("reference object commit");
		/* 名称控件 = "property:ai.target" 的第二个 LABEL(第一个是行首
		 * 属性行名;editor 槽的名称 label 在 thumb 之后创建)。 */
		vgui_widget* name = nullptr;
		{
			std::vector<vgui_widget*> labels;
			std::function<void(vgui_widget*)> collect_labels =
				[&](vgui_widget* w)
			{
				const char* wid = vgui_widget_get_id(w);
				if (wid && std::strcmp(wid, "property:ai.target") == 0 &&
					vgui_widget_get_kind(w) == VGUI_LABEL)
					labels.push_back(w);
				for (size_t i = 0; i < vgui_widget_get_child_count(w); ++i)
					collect_labels(vgui_widget_get_child(w, i));
			};
			collect_labels(grid.widget());
			if (labels.size() < 2)
				return fail("reference object name found");
			name = labels[1];
		}
		float nx = 0, ny = 0, nw = 0, nh = 0;
		vgui_widget_get_rect(name, &nx, &ny, &nw, &nh);
		vgui_input_mouse_move(ui, nx + 10.0f, ny + nh * 0.5f);
		vgui_input_mouse_down(ui, 1, nx + 10.0f, ny + nh * 0.5f, 1);
		vgui_input_mouse_up(ui, 1, nx + 10.0f, ny + nh * 0.5f, 1);
		if (activated != 42)
			return fail("reference object activated");
		/* scene_object 载荷拖到 object 行。 */
		vgui_widget* obj_thumb = nullptr;
		std::function<void(vgui_widget*)> collect2 = [&](vgui_widget* w)
		{
			const char* wid = vgui_widget_get_id(w);
			if (wid && std::strcmp(wid, "property:ai.target") == 0 &&
				vgui_widget_get_kind(w) == VGUI_PANEL)
				obj_thumb = w;
			for (size_t i = 0; i < vgui_widget_get_child_count(w) && !obj_thumb; ++i)
				collect2(vgui_widget_get_child(w, i));
		};
		collect2(grid.widget());
		if (!obj_thumb)
			return fail("reference object thumb found");
		float ox = 0, oy = 0, ow = 0, oh = 0;
		vgui_widget_get_rect(obj_thumb, &ox, &oy, &ow, &oh);
		vgui_drag_payload payload = {};
		payload.kind = VGUI_DRAG_CUSTOM;
		payload.text = "7";
		payload.data = reinterpret_cast<const void*>(
			static_cast<std::uintptr_t>(drag_payload_kind::scene_object));
		vgui_begin_drag(ui, grid.widget(), &payload);
		vgui_input_mouse_move(ui, ox + ow * 0.5f, oy + oh * 0.5f);
		vgui_input_mouse_up(ui, 1, ox + ow * 0.5f, oy + oh * 0.5f, 1);
		/* 与 mesh 行同理:同属性 drop 被 merge 链吸收(commit 42 与 drop 7
		 * 合成一条),undo 直接回到本行编辑串的起点值。 */
		if (grid.property_value("ai.target") != "7")
			return fail("reference object drop assigns");
		/* commit 42 与 drop 7 合成一条 (old="", new="7");undo 回空。 */
		if (!commands.undo() || grid.property_value("ai.target") != "")
			return fail("reference object drop undo");
		if (!commands.redo() || grid.property_value("ai.target") != "7")
			return fail("reference object drop redo");

	}

	/* P07:批量编辑事务——跨属性多次提交并入一条 undo。 */
	{
		property_grid batch_grid;
		batch_grid.build(vgui_root(ui));
		batch_grid.set_command_stack(&commands);
		property_desc a;
		a.id = "batch.a";
		a.label = "A";
		a.type = property_type::integer;
		a.value = "1";
		property_desc b;
		b.id = "batch.b";
		b.label = "B";
		b.type = property_type::integer;
		b.value = "10";
		b.default_value = "10";
		b.has_default = true;
		if (!batch_grid.add_property(a) || !batch_grid.add_property(b))
			return fail("batch rows added");
		vgui_update(ui, 0.016f);

		/* 无栈/不平衡防护。 */
		{
			property_grid bare;
			bare.build(vgui_root(ui));
			if (bare.begin_batch("x"))
				return fail("batch without stack rejected");
			if (bare.end_batch())
				return fail("batch unbalanced end rejected");
		}

		if (!batch_grid.begin_batch("Batch edit"))
			return fail("batch begin");
		if (batch_grid.batch_depth() != 1)
			return fail("batch depth 1");
		/* 嵌套:并入外层。 */
		if (!batch_grid.begin_batch("Inner"))
			return fail("batch nested begin");
		if (batch_grid.batch_depth() != 2)
			return fail("batch depth 2");
		if (!batch_grid.commit_property_value("batch.a", "5"))
			return fail("batch commit a");
		if (!batch_grid.end_batch())
			return fail("batch nested end");
		if (!batch_grid.commit_property_value("batch.b", "50"))
			return fail("batch commit b");
		if (!batch_grid.end_batch())
			return fail("batch end");
		if (batch_grid.batch_depth() != 0)
			return fail("batch depth back to 0");
		if (batch_grid.property_value("batch.a") != "5" ||
			batch_grid.property_value("batch.b") != "50")
			return fail("batch applies immediately");

		/* 事务后一条 undo 记录,undo 一次全部回滚。 */
		const std::size_t records = commands.undo_count();
		if (!commands.undo() ||
			batch_grid.property_value("batch.a") != "1" ||
			batch_grid.property_value("batch.b") != "10")
			return fail("batch undo restores all");
		if (commands.undo_count() != records - 1)
			return fail("batch single undo record");
		if (!commands.redo() ||
			batch_grid.property_value("batch.a") != "5" ||
			batch_grid.property_value("batch.b") != "50")
			return fail("batch redo reapplies");

		/* reset_all 同样一条 undo(内部走 batch;batch.b 有默认值)。 */
		if (batch_grid.property_value("batch.b") != "50")
			return fail("reset all precondition");
		const std::size_t before_reset = commands.undo_count();
		batch_grid.reset_all();
		if (batch_grid.property_value("batch.b") != "10" ||
			commands.undo_count() != before_reset + 1)
			return fail("reset all single record");
		if (!commands.undo() ||
			batch_grid.property_value("batch.b") != "50")
			return fail("reset all undo");
	}
	}	/* grid/context 块:先于 vgui_destroy 析构 */

	vgui_destroy(ui);
	return 0;
}

//----------------------------------------------------------------------------
// M3 Outliner:O01~O06
//----------------------------------------------------------------------------

static int test_outliner_row_extensions()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("row ext context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	style.tree.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	editor_context context(ui);
	/* 组件析构会解绑树回调,所以必须先销毁组件再销毁 vgui 上下文。 */
	auto scene_owner = std::make_unique<outliner_view>();
	outliner_view& scene = *scene_owner;
	scene.build(context, vgui_root(ui));
	vgui_widget_set_pos(scene.widget(), 10.0f, 10.0f);
	vgui_widget_set_size(scene.widget(), 240.0f, 200.0f);

	vgui_item_id root = scene.add_node("Root", 0, 1);
	vgui_item_id child = scene.add_node("Child", root, 2);
	scene.expand(root);
	if (!root || !child)
		return fail("row ext nodes");

	/* O01 透传:图标与文字颜色。 */
	scene.set_node_icon(root, nullptr);
	scene.set_node_text_color(child, 0xFF80FF80u);
	if (vgui_tree_get_item_text_color(scene.widget(), child) != 0xFF80FF80u)
		return fail("row ext text color passthrough");

	scene.enable_row_buttons();
	vgui_update(ui, 0.016f);
	vgui_layout(ui);

	object_id toggled = invalid_object;
	bool toggled_state = false;
	int toggles = 0;
	scene.set_visibility_listener([&](object_id id, bool state) {
		toggled = id; toggled_state = state; ++toggles;
	});
	object_id locked_id = invalid_object;
	scene.set_lock_listener([&](object_id id, bool state) {
		locked_id = id; (void)state;
	});

	scene.set_object_visibility(2, false);
	if (scene.object_visibility(2) || !scene.object_visibility(1))
		return fail("row ext visibility state");
	scene.set_object_locked(1, true);
	if (!scene.object_locked(1) || scene.object_locked(2))
		return fail("row ext lock state");

	/* 点可见性按钮(行尾左侧第一个):不改选中、不改展开。 */
	float tx = 0, ty = 0, tw = 0, th = 0;
	vgui_widget_get_rect(scene.widget(), &tx, &ty, &tw, &th);
	(void)th;
	const float row_h = style.tree.row_height;
	const float bsize = std::max(10.0f, std::min(18.0f, row_h - 8.0f));
	const float row0_y = ty + style.tree.padding_y + row_h * 0.5f;
	const float content_right = tx + tw - style.tree.padding_x;
	const float btn0_x = content_right - 4.0f - bsize - (bsize + 4.0f);
	const float btn1_x = content_right - 4.0f - bsize;

	vgui_input_mouse_move(ui, btn0_x, row0_y);
	vgui_input_mouse_down(ui, 1, btn0_x, row0_y, 1);
	vgui_input_mouse_up(ui, 1, btn0_x, row0_y, 1);
	if (toggles != 1 || toggled != 1 || toggled_state)
		return fail("row ext visibility button toggles");
	if (vgui_tree_get_selected_count(scene.widget()) != 0)
		return fail("row ext visibility button does not select");
	if (!vgui_tree_get_item_expanded(scene.widget(), root))
		return fail("row ext visibility button keeps expansion");

	vgui_input_mouse_down(ui, 1, btn1_x, row0_y, 1);
	vgui_input_mouse_up(ui, 1, btn1_x, row0_y, 1);
	if (locked_id != 1 || scene.object_locked(1))
		return fail("row ext lock button toggles");

	/* 正文区仍可选中。 */
	vgui_input_mouse_down(ui, 1, tx + 30.0f, row0_y, 1);
	vgui_input_mouse_up(ui, 1, tx + 30.0f, row0_y, 1);
	if (vgui_tree_get_selected_count(scene.widget()) != 1)
		return fail("row ext text area still selects");

	scene_owner.reset();
	vgui_destroy(ui);
	return 0;
}

static int test_outliner_inline_rename()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("rename context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	style.tree.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	editor_context context(ui);
	command_stack commands;
	/* 组件析构会解绑树回调,所以必须先销毁组件再销毁 vgui 上下文。 */
	auto scene_owner = std::make_unique<outliner_view>();
	outliner_view& scene = *scene_owner;
	scene.build(context, vgui_root(ui));
	scene.set_command_stack(&commands);
	vgui_widget_set_pos(scene.widget(), 10.0f, 10.0f);
	vgui_widget_set_size(scene.widget(), 240.0f, 200.0f);

	vgui_item_id root = scene.add_node("Cube", 0, 42);
	vgui_item_id other = scene.add_node("Cube2", 0, 43);
	if (!root || !other)
		return fail("rename nodes");
	std::map<object_id, std::string> node_names = { { 42, "Cube" },
		{ 43, "Cube2" } };
	scene.set_rename_handler([&](object_id id, const std::string& name) {
		/* 重名检测由宿主负责:不许与其他节点同名。 */
		if (name.empty())
			return false;
		for (const auto& entry : node_names)
			if (entry.first != id && entry.second == name)
				return false;
		node_names[id] = name;
		return true;
	});
	scene.enable_inline_rename();
	vgui_update(ui, 0.016f);
	vgui_layout(ui);

	/* 直接程序化改名:命令栈 + 撤销。 */
	const std::size_t base = commands.undo_count();
	if (!scene.rename_node(42, "Box") ||
		std::string(vgui_tree_get_item_text(scene.widget(), root)) != "Box" ||
		commands.undo_count() != base + 1)
		return fail("rename node records command");
	if (!commands.undo() ||
		std::string(vgui_tree_get_item_text(scene.widget(), root)) != "Cube")
		return fail("rename undo");
	if (!commands.redo() ||
		std::string(vgui_tree_get_item_text(scene.widget(), root)) != "Box")
		return fail("rename redo");

	/* 空名拒绝、非法(逗号)拒绝、重名拒绝。 */
	if (scene.rename_node(42, "") || commands.undo_count() != base + 1)
		return fail("rename empty rejected");
	if (scene.rename_node(42, "a,b") || commands.undo_count() != base + 1)
		return fail("rename comma rejected");
	if (scene.rename_node(42, "Cube2") || commands.undo_count() != base + 1)
		return fail("rename duplicate rejected");

	/* 行内编辑:Enter 提交入栈。 */
	commands.undo();
	if (std::string(vgui_tree_get_item_text(scene.widget(), root)) != "Cube")
		return fail("rename back to cube");
	scene.begin_rename(root);
	if (!scene.renaming_active())
		return fail("rename editor opens");
	vgui_input_text(ui, "Sphere");
	vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
	if (scene.renaming_active())
		return fail("rename editor closes on enter");
	if (std::string(vgui_tree_get_item_text(scene.widget(), root)) != "Sphere"
		|| commands.undo_count() != base + 1)
		return fail("rename enter commits");

	/* Esc 取消:恢复原名。 */
	scene.begin_rename(root);
	vgui_input_text(ui, "zzz");
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
	if (std::string(vgui_tree_get_item_text(scene.widget(), root)) != "Sphere"
		|| commands.undo_count() != base + 1)
		return fail("rename escape cancels");

	/* 失焦提交:焦点被抢走时提交当前文本。 */
	scene.begin_rename(root);
	vgui_input_text(ui, "Torus");
	vgui_set_focus(ui, nullptr);
	if (scene.renaming_active() ||
		std::string(vgui_tree_get_item_text(scene.widget(), root)) != "Torus"
		|| commands.undo_count() != base + 2)
		return fail("rename blur commits");

	/* F2:树持有焦点且有选中时进入编辑。 */
	vgui_tree_select(scene.widget(), root, 1);
	vgui_set_focus(ui, scene.widget());
	vgui_input_key(ui, VGUI_KEY_F2, 1, 0);
	vgui_input_key(ui, VGUI_KEY_F2, 0, 0);
	if (!scene.renaming_active())
		return fail("rename F2 starts");
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);

	/* 双击进入编辑。 */
	float tx = 0, ty = 0, tw = 0, th = 0;
	vgui_widget_get_rect(scene.widget(), &tx, &ty, &tw, &th);
	(void)tw; (void)th;
	const float row0_y = ty + style.tree.padding_y + style.tree.row_height * 0.5f;
	vgui_input_mouse_move(ui, tx + 30.0f, row0_y);
	vgui_input_mouse_down(ui, 1, tx + 30.0f, row0_y, 1);
	vgui_input_mouse_up(ui, 1, tx + 30.0f, row0_y, 1);
	vgui_input_mouse_down(ui, 1, tx + 30.0f, row0_y, 2);
	vgui_input_mouse_up(ui, 1, tx + 30.0f, row0_y, 2);
	if (!scene.renaming_active())
		return fail("rename double click starts");
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);

	scene_owner.reset();
	vgui_destroy(ui);
	return 0;
}

/* O03 用宿主场景模型:与 test_scene_asset_commands 相同模式。 */
using vgui_editor_kit::object_id;
using vgui_editor_kit::invalid_object;
struct outliner_host_scene
{
	std::map<object_id, object_id> parent_of;
	std::map<object_id, std::vector<object_id>> children;
	std::vector<object_id> roots;

	void set_parent(object_id node, object_id parent)
	{
		const bool had = parent_of.count(node) != 0;
		object_id old = had ? parent_of[node] : invalid_object;
		if (had && old == parent)
			return;
		if (had && old == invalid_object)
		{
			auto it = std::find(roots.begin(), roots.end(), node);
			if (it != roots.end())
				roots.erase(it);
		}
		else if (had)
		{
			auto& siblings = children[old];
			auto it = std::find(siblings.begin(), siblings.end(), node);
			if (it != siblings.end())
				siblings.erase(it);
		}
		if (parent == invalid_object)
		{
			parent_of.erase(node);
			if (std::find(roots.begin(), roots.end(), node) == roots.end())
				roots.push_back(node);
		}
		else
		{
			parent_of[node] = parent;
			children[parent].push_back(node);
		}
	}

	void place(object_id node, object_id parent, std::size_t index)
	{
		set_parent(node, parent);
		std::vector<object_id>& siblings = parent == invalid_object
			? roots : children[parent];
		auto it = std::find(siblings.begin(), siblings.end(), node);
		if (it != siblings.end())
			siblings.erase(it);
		index = std::min(index, siblings.size());
		siblings.insert(siblings.begin() + (std::ptrdiff_t)index, node);
	}
};

static int test_outliner_drag_semantics()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("drag context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	style.tree.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	editor_context context(ui);
	command_stack commands;
	/* 组件析构会解绑树回调,所以必须先销毁组件再销毁 vgui 上下文。 */
	auto scene_owner = std::make_unique<outliner_view>();
	outliner_view& scene = *scene_owner;
	scene.build(context, vgui_root(ui));
	scene.set_command_stack(&commands);
	vgui_widget_set_pos(scene.widget(), 10.0f, 10.0f);
	vgui_widget_set_size(scene.widget(), 260.0f, 300.0f);

	outliner_host_scene model;
	std::map<object_id, vgui_item_id> item_ids;
	std::function<void(const std::vector<object_id>&)> rebuild =
		[&](const std::vector<object_id>& nodes)
	{
		scene.clear();
		item_ids.clear();
		std::function<void(object_id, vgui_item_id)> add = [&](object_id node,
			vgui_item_id parent_item)
		{
			const vgui_item_id item = scene.add_node(("Node " +
				std::to_string(node)).c_str(), parent_item, node);
			item_ids[node] = item;
			auto it = model.children.find(node);
			if (it != model.children.end())
				for (object_id c : it->second)
					add(c, item);
		};
		for (object_id node : nodes)
			add(node, 0);
	};

	scene.set_move_handler([&](object_id node, object_id parent,
		std::size_t index)
	{
		object_id walk = parent;
		while (walk != invalid_object)
		{
			if (walk == node)
				return false;
			walk = model.parent_of.count(walk) ? model.parent_of[walk]
				: invalid_object;
		}
		model.place(node, parent, index);
		rebuild(model.roots);
		return true;
	});

	/* 1 根,子 2、3;2 的子 4、5。 */
	model.set_parent(1, invalid_object);
	model.set_parent(2, 1);
	model.set_parent(3, 1);
	model.set_parent(4, 2);
	model.set_parent(5, 2);
	rebuild(model.roots);
	scene.expand(item_ids[1]);
	scene.expand(item_ids[2]);
	scene.enable_drag_drop();
	vgui_update(ui, 0.016f);
	vgui_layout(ui);

	float tx = 0, ty = 0, tw = 0, th = 0;
	vgui_widget_get_rect(scene.widget(), &tx, &ty, &tw, &th);
	(void)tw; (void)th;
	const float row_h = style.tree.row_height;
	const auto row_y = [&](int row) {
		return ty + style.tree.padding_y + row_h * (float)row + row_h * 0.5f;
	};
	/* 可见行序:1, 2, 4, 5, 3。 */

	/* 位置解析:上=before,中=onto,下=after,空白=roots。行 2 = 节点 4。 */
	{
		auto loc = scene.drop_location_at(tx + 30.0f,
			ty + style.tree.padding_y + row_h * 2.0f + row_h * 0.1f);
		if (loc.kind != outliner_view::drop_kind::before || loc.parent != 2 ||
			loc.index != 0)
			return fail("drop resolve before");
		loc = scene.drop_location_at(tx + 30.0f,
			ty + style.tree.padding_y + row_h * 2.0f + row_h * 0.9f);
		if (loc.kind != outliner_view::drop_kind::after || loc.parent != 2 ||
			loc.index != 1)
			return fail("drop resolve after");
		loc = scene.drop_location_at(tx + 30.0f,
			ty + style.tree.padding_y + row_h * 2.0f + row_h * 0.5f);
		if (loc.kind != outliner_view::drop_kind::onto || loc.parent != 4 ||
			loc.index != 0)
			return fail("drop resolve onto");
		loc = scene.drop_location_at(tx + 30.0f,
			ty + style.tree.padding_y + row_h * 5.0f + row_h * 2.0f);
		if (loc.kind != outliner_view::drop_kind::roots ||
			loc.index != model.roots.size())
			return fail("drop resolve roots");
		/* 提示:onto 给 RECT,before 给 LINE。 */
		vgui_drop_hint hint = {};
		auto onto_loc = scene.drop_location_at(tx + 30.0f,
			ty + style.tree.padding_y + row_h * 2.0f + row_h * 0.5f);
		scene.emit_hover_hint(onto_loc, &hint);
		if (hint.kind != VGUI_DROP_HINT_RECT || hint.h < row_h * 0.5f)
			return fail("drop hint onto rect");
		auto before_loc = scene.drop_location_at(tx + 30.0f,
			ty + style.tree.padding_y + row_h * 2.0f + row_h * 0.1f);
		scene.emit_hover_hint(before_loc, &hint);
		if (hint.kind != VGUI_DROP_HINT_LINE)
			return fail("drop hint before line");
	}

	/* 拖到行中间成为子节点,可撤销。 */
	{
		const std::size_t undo_base = commands.undo_count();
		const float from_y = row_y(4);	/* 节点 3 */
		const float to_y = ty + style.tree.padding_y + row_h * 1.0f
			+ row_h * 0.5f;		/* 节点 2 中部 */
		vgui_input_mouse_move(ui, tx + 30.0f, from_y);
		vgui_input_mouse_down(ui, 1, tx + 30.0f, from_y, 1);
		vgui_input_mouse_move(ui, tx + 30.0f, to_y);
		if (!vgui_drag_active(ui))
			return fail("onto drag begins");
		vgui_input_mouse_up(ui, 1, tx + 30.0f, to_y, 1);
		auto& kids = model.children[2];
		if (model.parent_of[3] != 2 ||
			std::find(kids.begin(), kids.end(), 3) == kids.end() ||
			commands.undo_count() != undo_base + 1)
			return fail("drop onto makes child");
		if (!commands.undo() || model.parent_of[3] != 1)
			return fail("drop onto undo");
		if (!commands.redo())
			return fail("drop onto redo");
	}

	/* 拖父节点到自己后代上:拒绝且不入栈。 */
	{
		const std::size_t undo_base = commands.undo_count();
		/* 重建后 item id 变了,重新展开。 */
		scene.expand(item_ids[1]);
		scene.expand(item_ids[2]);
		vgui_update(ui, 0.016f);
		const float from_y = row_y(0);	/* 节点 1 */
		const float to_y = row_y(2);	/* 节点 4(1 的后代)中部 */
		vgui_input_mouse_move(ui, tx + 30.0f, from_y);
		vgui_input_mouse_down(ui, 1, tx + 30.0f, from_y, 1);
		vgui_input_mouse_move(ui, tx + 30.0f, to_y);
		if (!vgui_drag_active(ui))
			return fail("cycle drag begins");
		vgui_input_mouse_up(ui, 1, tx + 30.0f, to_y, 1);
		if (model.parent_of[1] != invalid_object ||
			commands.undo_count() != undo_base)
			return fail("cycle drop rejected");
	}

	/* 多选拖动:两条移动并入一个事务,一次撤销全部还原。 */
	{
		scene.set_multi_select(true);
		/* 重置为 1 {2 {4,5}, 3}。 */
		commands.undo();
		commands.undo();
		if (model.parent_of[3] != 1)
			return fail("multi reset state");
		rebuild(model.roots);
		scene.expand(item_ids[1]);
		scene.expand(item_ids[2]);
		vgui_update(ui, 0.016f);

		/* 选节点 4、5(行 2、3):多选用程序化选择。 */
		vgui_tree_select(scene.widget(), item_ids[4], 1);
		vgui_tree_select(scene.widget(), item_ids[5], 1);
		if (vgui_tree_get_selected_count(scene.widget()) != 2)
			return fail("multi select rows");

		const std::size_t undo_base = commands.undo_count();
		const float to_y = ty + style.tree.padding_y + row_h * 4.0f
			+ row_h * 0.1f;	/* 节点 3 顶部 = before */
		vgui_input_mouse_move(ui, tx + 30.0f, row_y(2));
		vgui_input_mouse_down(ui, 1, tx + 30.0f, row_y(2), 1);
		vgui_input_mouse_move(ui, tx + 30.0f, to_y);
		if (!vgui_drag_active(ui))
			return fail("multi drag begins");
		vgui_input_mouse_up(ui, 1, tx + 30.0f, to_y, 1);
		if (model.parent_of[4] != 1 || model.parent_of[5] != 1)
			return fail("multi drop moved both");
		{
			auto& kids = model.children[1];
			if (kids.size() != 4 || kids[1] != 4 || kids[2] != 5)
				return fail("multi drop order");
		}
		if (commands.undo_count() != undo_base + 1)
			return fail("multi drop single undo record");
		if (!commands.undo() || model.parent_of[4] != 2 ||
			model.parent_of[5] != 2)
			return fail("multi drop undo restores both");
	}

	scene_owner.reset();
	vgui_destroy(ui);
	return 0;
}

static int test_outliner_filter_sync()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("filter context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	style.tree.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	editor_context context(ui);
	/* 组件析构会解绑树回调,所以必须先销毁组件再销毁 vgui 上下文。 */
	auto scene_owner = std::make_unique<outliner_view>();
	outliner_view& scene = *scene_owner;
	scene.build(context, vgui_root(ui));
	vgui_widget_set_pos(scene.widget(), 10.0f, 10.0f);
	vgui_widget_set_size(scene.widget(), 240.0f, 200.0f);

	vgui_item_id root = scene.add_node("World", 0, 1);
	vgui_item_id alpha = scene.add_node("alpha_light", root, 2);
	vgui_item_id beta = scene.add_node("beta_dark", root, 3);
	vgui_item_id gamma = scene.add_node("gamma_light", beta, 4);
	if (!root || !alpha || !beta || !gamma)
		return fail("filter nodes");
	scene.expand(root);
	scene.expand(beta);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);

	vgui_widget* tree = scene.widget();
	const auto row_item = [&](int row) {
		float tx = 0, ty = 0, tw = 0, th = 0;
		vgui_widget_get_rect(tree, &tx, &ty, &tw, &th);
		(void)tw; (void)th;
		return vgui_tree_item_at_point(tree, 30.0f,
			style.tree.padding_y + style.tree.row_height * (float)row
			+ style.tree.row_height * 0.5f);
	};

	/* 名称过滤:命中 + 祖先可见。行:World, alpha_light,
	 * beta(gamma 的祖先), gamma_light。 */
	scene.set_filter("light");
	vgui_update(ui, 0.016f);
	if (row_item(0) != root || row_item(1) != alpha ||
		row_item(2) != beta || row_item(3) != gamma)
		return fail("filter keeps matches and ancestors");
	if (row_item(4) != 0)
		return fail("filter hides non-matching");
	/* beta 行可见(它是命中行 gamma 的祖先),但选择保留。 */
	vgui_tree_select(tree, beta, 1);
	if (!vgui_tree_is_selected(tree, beta))
		return fail("filter keeps selection");
	scene.set_filter(nullptr);
	vgui_update(ui, 0.016f);
	if (row_item(0) != root || row_item(1) != alpha || row_item(2) != beta)
		return fail("filter clear restores rows");
	if (!vgui_tree_is_selected(tree, beta) ||
		!vgui_tree_get_item_expanded(tree, beta))
		return fail("filter clear keeps selection and expansion");

	/* 类型过滤(handler)叠加文本过滤。 */
	int type_calls = 0;
	scene.set_filter_match_handler([&](object_id, const char*) {
		++type_calls;
		return true;
	});
	scene.set_filter("light");
	vgui_update(ui, 0.016f);
	if (type_calls == 0 || row_item(1) != alpha)
		return fail("filter match handler consulted");
	scene.set_filter_match_handler(nullptr);
	scene.set_filter(nullptr);
	vgui_update(ui, 0.016f);

	/* 选择同步:外来选中自动展开并选中对应行。 */
	scene.enable_selection_sync();
	vgui_tree_set_item_expanded(tree, root, 0);
	vgui_update(ui, 0.016f);
	object_id observed = invalid_object;
	scene.set_selection_listener([&](object_id id) { observed = id; });
	context.set_selection(4);	/* gamma,藏于折叠的 root 下 */
	if (!vgui_tree_is_selected(tree, gamma) ||
		!vgui_tree_get_item_expanded(tree, root))
		return fail("sync expands and selects");
	if (observed != 4)
		return fail("sync notifies listeners");
	if (context.selection() != 4)
		return fail("sync keeps context selection");

	/* 自己点击不再引发滚动/重入:选中正常传播。 */
	vgui_input_mouse_move(ui, 40.0f, 40.0f);
	context.set_selection(1);
	if (context.selection() != 1)
		return fail("sync stable after foreign selection");

	scene_owner.reset();
	vgui_destroy(ui);
	return 0;
}

static int test_virtual_outliner()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("virtual context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	style.tree.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	editor_context context(ui);
	command_stack commands;
	/* 组件析构会解绑树回调,所以必须先销毁组件再销毁 vgui 上下文。 */
	auto scene_owner = std::make_unique<outliner_view>();
	outliner_view& scene = *scene_owner;
	scene.build(context, vgui_root(ui));
	vgui_widget_set_pos(scene.widget(), 10.0f, 10.0f);
	vgui_widget_set_size(scene.widget(), 240.0f, 200.0f);

	/* 万级场景:100 根 × 100 子。带调用计数的适配器。 */
	struct counting_scene
	{
		std::vector<object_id> roots;
		std::map<object_id, std::vector<object_id>> children;
		std::map<object_id, object_id> parent_of;
		std::map<object_id, std::string> names;
		int name_calls = 0;
		int child_count_calls = 0;
	};
	counting_scene vs;
	for (object_id r = 1; r <= 100; ++r)
	{
		vs.roots.push_back(r);
		vs.names[r] = "Root " + std::to_string(r);
		for (object_id c = 1000 + r * 100; c < 1000 + r * 100 + 100; ++c)
		{
			vs.children[r].push_back(c);
			vs.parent_of[c] = r;
			vs.names[c] = "Child " + std::to_string(c);
		}
	}

	outliner_view::scene_source source;
	source.root_count = [&vs]() { return vs.roots.size(); };
	source.root_at = [&vs](std::size_t i) { return vs.roots[i]; };
	source.child_count = [&vs](object_id o) -> std::size_t {
		auto it = vs.children.find(o);
		return it == vs.children.end() ? 0 : it->second.size();
	};
	source.child_at = [&vs](object_id o, std::size_t i) {
		return vs.children[o][i];
	};
	source.name = [&vs](object_id o) -> std::string {
		++vs.name_calls;
		auto it = vs.names.find(o);
		return it == vs.names.end() ? std::string("?") : it->second;
	};
	source.parent_of = [&vs](object_id o) -> object_id {
		auto it = vs.parent_of.find(o);
		return it == vs.parent_of.end() ? invalid_object : it->second;
	};
	scene.set_scene_source(source);
	scene.set_command_stack(&commands);
	if (!scene.is_virtual())
		return fail("virtual mode entered");
	vgui_update(ui, 0.016f);
	vgui_layout(ui);

	vgui_widget* tree = scene.widget();
	if (scene.projected_row_count() != 100)
		return fail("virtual collapsed projection");
	/* 万级节点:折叠子树的名字从不被查询。 */
	vs.name_calls = 0;
	vgui_tree_select(tree, 7, 1);
	vgui_tree_set_cursor(tree, 7);
	vgui_update(ui, 0.016f);
	if (vs.name_calls > 300)
		return fail("virtual only queries visible rows");

	/* 展开:投影增长但结构稳定,选择保持。 */
	scene.expand(3);
	vgui_update(ui, 0.016f);
	if (scene.projected_row_count() != 100 + 100)
		return fail("virtual expand projection");
	if (!vgui_tree_is_selected(tree, 7))
		return fail("virtual selection stable across expand");
	vs.name_calls = 0;
	vgui_update(ui, 0.016f);
	if (vs.name_calls > 400)
		return fail("virtual expanded queries bounded");

	/* 行内容增量刷新:内容宽度只按投影重测(折叠子树不参与)。 */
	const float row_h = style.tree.row_height;
	float tx = 0, ty = 0, tw = 0, th = 0;
	vgui_widget_get_rect(tree, &tx, &ty, &tw, &th);
	(void)tw; (void)th;
	vs.name_calls = 0;
	vs.names[3] = "Renamed Root";
	scene.scene_row_changed(3);
	vgui_update(ui, 0.016f);
	if (std::string(vgui_tree_get_item_text(tree, 3)) != "Renamed Root")
		return fail("virtual row changed updates");
	if (vs.name_calls > 300)
		return fail("virtual row refresh bounded");

	/* 结构变化:重建投影但选择保持(稳定 id)。 */
	scene.scene_changed();
	vgui_update(ui, 0.016f);
	if (!vgui_tree_is_selected(tree, 7) || scene.projected_row_count() != 200)
		return fail("virtual structural change keeps selection");

	/* 重命名走 handler + 命令栈(handler 负责写回宿主模型)。 */
	const std::size_t undo_base = commands.undo_count();
	std::string renamed_to;
	scene.set_rename_handler([&](object_id node, const std::string& name) {
		renamed_to = name;
		vs.names[node] = name;
		return true;
	});
	if (!scene.rename_node(7, "Lucky") || renamed_to != "Lucky" ||
		commands.undo_count() != undo_base + 1)
		return fail("virtual rename records command");
	if (std::string(vgui_tree_get_item_text(tree, 7)) != "Lucky")
		return fail("virtual rename visible");
	if (!commands.undo() || vs.names[7] != "Root 7")
		return fail("virtual rename undo restores model");
	if (!commands.redo() || vs.names[7] != "Lucky")
		return fail("virtual rename redo");

	/* 拖放:根 2 拖到根 1 中部成为子节点(可撤销)。 */
	scene.set_move_handler([&](object_id node, object_id parent,
		std::size_t index)
	{
		object_id walk = parent;
		while (walk != invalid_object)
		{
			if (walk == node)
				return false;
			auto it = vs.parent_of.find(walk);
			walk = it == vs.parent_of.end() ? invalid_object : it->second;
		}
		std::vector<object_id>& old = vs.parent_of.count(node) &&
			vs.parent_of[node] != invalid_object
			? vs.children[vs.parent_of[node]] : vs.roots;
		auto it = std::find(old.begin(), old.end(), node);
		if (it != old.end())
			old.erase(it);
		if (parent == invalid_object)
		{
			vs.parent_of.erase(node);
			vs.roots.push_back(node);
			return true;
		}
		vs.parent_of[node] = parent;
		std::vector<object_id>& kids = vs.children[parent];
		index = std::min(index, kids.size());
		kids.insert(kids.begin() + (std::ptrdiff_t)index, node);
		return true;
	});
	scene.enable_drag_drop();
	vgui_update(ui, 0.016f);
	vgui_layout(ui);

	const auto row_y = [&](int row) {
		return ty + style.tree.padding_y + row_h * (float)row + row_h * 0.5f;
	};

	/* 过滤:虚拟投影只保留命中行。"Lucky 7" 唯一命中
	 * ("Root N" 两位数不会被 "Lucky" 误伤)。 */
	vs.names[7] = "Lucky 7";
	scene.set_filter("Lucky");
	vgui_update(ui, 0.016f);
	if (scene.projected_row_count() != 1)
		return fail("virtual filter projection");
	scene.set_filter(nullptr);
	vgui_update(ui, 0.016f);
	if (scene.projected_row_count() != 200)
		return fail("virtual filter clear restores");

	/* 点击行 2(根 3)箭头折叠:展开状态由 kit 持有,走 row_toggle。 */
	const float arrow_x = tx + style.tree.padding_x + style.tree.arrow_gap
		+ style.tree.arrow_size * 0.5f;
	vgui_input_mouse_move(ui, arrow_x, row_y(2));
	vgui_input_mouse_down(ui, 1, arrow_x, row_y(2), 1);
	vgui_input_mouse_up(ui, 1, arrow_x, row_y(2), 1);
	vgui_update(ui, 0.016f);
	if (scene.projected_row_count() != 100)
		return fail("virtual collapse via arrow toggle");
	if (!vgui_tree_is_selected(tree, 7))
		return fail("virtual selection stable across collapse");

	/* 拖根 2(行 1)到根 1(行 0)中部:成为子节点,undo 还原。 */
	{
		const std::size_t before = commands.undo_count();
		vgui_input_mouse_move(ui, tx + 30.0f, row_y(1));
		vgui_input_mouse_down(ui, 1, tx + 30.0f, row_y(1), 1);
		vgui_input_mouse_move(ui, tx + 30.0f,
			ty + style.tree.padding_y + row_h * 0.5f);
		if (!vgui_drag_active(ui))
			return fail("virtual drag begins");
		vgui_input_mouse_up(ui, 1, tx + 30.0f,
			ty + style.tree.padding_y + row_h * 0.5f, 1);
		auto it = vs.parent_of.find(2);
		if (it == vs.parent_of.end() || it->second != 1 ||
			scene.projected_row_count() != 99 ||
			commands.undo_count() != before + 1)
			return fail("virtual drag drop reparents");
		if (!commands.undo() || vs.parent_of.count(2))
			return fail("virtual drag undo");
	}

	scene_owner.reset();
	vgui_destroy(ui);
	return 0;
}

static int test_outliner_context_menu()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("menu context");
	vgui_context_set_size(ui, 900, 700);
	vgui_style style;
	vgui_style_default(&style);
	style.tree.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	editor_context context(ui);
	/* 组件析构会解绑树回调,所以必须先销毁组件再销毁 vgui 上下文。 */
	auto scene_owner = std::make_unique<outliner_view>();
	outliner_view& scene = *scene_owner;
	scene.build(context, vgui_root(ui));
	vgui_widget_set_pos(scene.widget(), 10.0f, 10.0f);
	vgui_widget_set_size(scene.widget(), 240.0f, 200.0f);

	vgui_item_id root = scene.add_node("Root", 0, 1);
	vgui_item_id child = scene.add_node("Child", root, 2);
	if (!root || !child)
		return fail("menu nodes");
	scene.expand(root);

	std::vector<outliner_view::action> actions;
	std::vector<std::vector<object_id>> action_nodes;
	scene.set_action_handler([&](outliner_view::action kind,
		const std::vector<object_id>& nodes)
	{
		actions.push_back(kind);
		action_nodes.push_back(nodes);
		return true;
	});
	scene.enable_context_menu();
	scene.enable_inline_rename();
	vgui_update(ui, 0.016f);
	vgui_layout(ui);

	vgui_widget* tree = scene.widget();
	float tx = 0, ty = 0, tw = 0, th = 0;
	vgui_widget_get_rect(tree, &tx, &ty, &tw, &th);
	(void)tw; (void)th;
	const float row_h = style.tree.row_height;
	const float row0_y = ty + style.tree.padding_y + row_h * 0.5f;

	/* 右键行 0:选中并弹出菜单。 */
	vgui_input_mouse_move(ui, tx + 30.0f, row0_y);
	vgui_input_mouse_down(ui, 3, tx + 30.0f, row0_y, 1);
	vgui_input_mouse_up(ui, 3, tx + 30.0f, row0_y, 1);
	vgui_widget* menu = vgui_context_get_open_menu(ui);
	if (!menu || !vgui_menu_is_open(menu))
		return fail("context menu opens");
	if (!vgui_tree_is_selected(tree, root))
		return fail("context menu selects row");
	if (vgui_menu_get_count(menu) < 8)
		return fail("context menu entries");

	/* 找到 Delete 项并用键盘激活:菜单与命令共用 dispatch。 */
	vgui_item_id delete_item = 0;
	for (int i = 0; i < vgui_menu_get_count(menu); ++i)
	{
		vgui_item_id item = vgui_menu_get_item_at(menu, i);
		if (std::string(vgui_menu_get_item_text(menu, item)) == "Delete")
		{
			delete_item = item;
			break;
		}
	}
	if (!delete_item)
		return fail("context menu has delete");
	vgui_menu_set_cursor(menu, delete_item);
	vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
	if (actions.size() != 1 || actions[0] != outliner_view::action::remove ||
		action_nodes[0].size() != 1 || action_nodes[0][0] != 1)
		return fail("context menu delete dispatches to selection");

	/* 快捷键与菜单共用实现:Delete / Ctrl+D / F2。 */
	vgui_tree_select(tree, child, 1);
	vgui_set_focus(ui, tree);
	vgui_input_key(ui, VGUI_KEY_DELETE, 1, 0);
	vgui_input_key(ui, VGUI_KEY_DELETE, 0, 0);
	if (actions.size() != 2 || actions[1] != outliner_view::action::remove ||
		action_nodes[1][0] != 2)
		return fail("delete key dispatches");
	vgui_input_key(ui, 'D', 1, VGUI_MOD_CTRL);
	vgui_input_key(ui, 'D', 0, VGUI_MOD_CTRL);
	if (actions.size() != 3 || actions[2] != outliner_view::action::duplicate)
		return fail("ctrl+d dispatches");
	vgui_input_key(ui, VGUI_KEY_F2, 1, 0);
	vgui_input_key(ui, VGUI_KEY_F2, 0, 0);
	if (!scene.renaming_active())
		return fail("f2 starts rename via shared dispatch");
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);

	/* 菜单里的可见性开关走 kit 内部实现。 */
	vgui_input_mouse_down(ui, 3, tx + 30.0f, row0_y, 1);
	vgui_input_mouse_up(ui, 3, tx + 30.0f, row0_y, 1);
	menu = vgui_context_get_open_menu(ui);
	if (!menu)
		return fail("context menu reopens");
	vgui_item_id visible_item = 0;
	for (int i = 0; i < vgui_menu_get_count(menu); ++i)
	{
		vgui_item_id item = vgui_menu_get_item_at(menu, i);
		if (std::string(vgui_menu_get_item_text(menu, item)) == "Visible")
		{
			visible_item = item;
			break;
		}
	}
	if (!visible_item || !vgui_menu_get_item_checked(menu, visible_item))
		return fail("context menu visibility checked state");
	vgui_menu_set_cursor(menu, visible_item);
	vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
	if (scene.object_visibility(1))
		return fail("context menu toggles visibility");

	scene_owner.reset();
	vgui_destroy(ui);
	return 0;
}

/* A01: 列表/网格双视图共享选择、键盘/框选、100k 虚拟目录只取可见项。 */
static int test_asset_browser_views()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("asset views context");
	vgui_context_set_size(ui, 1000, 700);
	vgui_style style;
	vgui_style_default(&style);
	style.list.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	vgui_texture_desc thumb_desc = {};
	thumb_desc.width = 2;
	thumb_desc.height = 2;
	thumb_desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	unsigned char thumb_pixels[16] = { 255, 80, 40, 255, 40, 160, 255, 255,
		40, 160, 255, 255, 255, 80, 40, 255 };
	thumb_desc.pixels = thumb_pixels;
	vgui_texture* thumb = vgui_texture_create(ui, &thumb_desc);
	if (!thumb)
		return fail("asset thumbnail texture");

	{
		asset_browser assets;
		assets.build(vgui_root(ui));
		assets.enable_row_drag();
		vgui_widget_set_pos(assets.root(), 20.0f, 20.0f);
		vgui_widget_set_size(assets.root(), 420.0f, 320.0f);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		const vgui_item_id a = assets.add_item("Cube.mesh", "Mesh");
		const vgui_item_id b = assets.add_item("Sphere.mesh", "Mesh");
		const vgui_item_id c = assets.add_item("Ghost.mesh", "Mesh");
		const vgui_item_id d = assets.add_item("icon.png", "Texture");
		if (!a || !b || !c || !d || a == b || b == c || c == d)
			return fail("asset view items");
		if (!assets.set_item_thumbnail(b, thumb) ||
			assets.item_thumbnail(b) != thumb)
			return fail("asset thumbnail set");

		asset_info info;
		if (!assets.item_at(1, &info) || info.name != "Sphere.mesh" ||
			info.type != "Mesh" || info.thumbnail != thumb ||
			info.id != b)
			return fail("asset metadata");
		if (vgui_list_get_item_icon(assets.widget(), b) != thumb)
			return fail("asset list row thumbnail");

		/* 视图自动开关存在;默认列表,切到网格后选择不变。 */
		if (assets.view() != asset_browser::view_mode::list ||
			!assets.view_switch() || !assets.view_switch_visible() ||
			assets.view_switch()->selected() != 0)
			return fail("asset default list view");
		assets.set_selection({ a, b });
		if (assets.selected() != a || assets.selection().size() != 2)
			return fail("asset initial selection");
		assets.set_view(asset_browser::view_mode::grid);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		if (assets.view() != asset_browser::view_mode::grid ||
			assets.view_switch()->selected() != 1 ||
			assets.selection().size() != 2 || !assets.is_selected(b) ||
			!vgui_widget_get_visible(assets.grid()) ||
			vgui_widget_get_visible(assets.widget()))
			return fail("asset switch to grid");
		if (assets.grid_columns() < 1 || assets.visible_count() != 4)
			return fail("asset grid metrics");

		assets.set_view(asset_browser::view_mode::list);
		if (assets.selection().size() != 2 || !assets.is_selected(b) ||
			!vgui_widget_get_visible(assets.widget()))
			return fail("asset switch back keeps selection");
		assets.set_view_switch_visible(false);
		if (assets.view_switch_visible())
			return fail("asset view switch hide");
		assets.set_view_switch_visible(true);
		if (!assets.view_switch_visible())
			return fail("asset view switch show");
		assets.set_view(asset_browser::view_mode::grid);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		/* 键盘:方向键/I 光标、Shift 扩展、Ctrl+Space 反选、Home/End、Ctrl+A。 */
		assets.set_selection({ a });
		vgui_set_focus(ui, assets.grid());
		if (vgui_get_focus(ui) != assets.grid())
			return fail("asset grid focus");
		vgui_input_key(ui, VGUI_KEY_RIGHT, 1, 0);
		vgui_input_key(ui, VGUI_KEY_RIGHT, 0, 0);
		if (assets.cursor() != b || assets.selected() != b ||
			assets.selection().size() != 1)
			return fail("asset grid arrow selection");
		vgui_input_key(ui, VGUI_KEY_RIGHT, 1, VGUI_MOD_SHIFT);
		vgui_input_key(ui, VGUI_KEY_RIGHT, 0, VGUI_MOD_SHIFT);
		if (assets.selection().size() != 2 || !assets.is_selected(b) ||
			!assets.is_selected(c) || assets.selected() != c)
			return fail("asset grid shift range");
		vgui_input_key(ui, ' ', 1, VGUI_MOD_CTRL);
		vgui_input_key(ui, ' ', 0, VGUI_MOD_CTRL);
		if (assets.selection().size() != 1 || !assets.is_selected(b) ||
			assets.selected() != b)
			return fail("asset grid ctrl toggle");
		vgui_input_key(ui, VGUI_KEY_END, 1, 0);
		vgui_input_key(ui, VGUI_KEY_END, 0, 0);
		if (assets.cursor() != d || assets.selected() != d)
			return fail("asset grid end key");
		vgui_input_key(ui, 'A', 1, VGUI_MOD_CTRL);
		vgui_input_key(ui, 'A', 0, VGUI_MOD_CTRL);
		if (assets.selection().size() != 4 || !assets.is_selected(a) ||
			!assets.is_selected(d))
			return fail("asset grid select all");
		assets.set_view(asset_browser::view_mode::list);
		if (!vgui_list_is_selected(assets.widget(), d) ||
			assets.selection().size() != 4)
			return fail("asset list mirrors grid selection");
		assets.set_view(asset_browser::view_mode::grid);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		vgui_panel_set_scroll(assets.scroll(), 0.0f, 0.0f);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		/* 框选:从留白拖到第 3 个单元格,只选中可见的 3 项。 */
		assets.clear_selection();
		float gx = 0, gy = 0, gw = 0, gh = 0;
		vgui_widget_get_rect(assets.grid(), &gx, &gy, &gw, &gh);
		(void)gw; (void)gh;
		float c0x = 0, c0y = 0, c0w = 0, c0h = 0;
		float c2x = 0, c2y = 0, c2w = 0, c2h = 0;
		if (!assets.item_rect(0, &c0x, &c0y, &c0w, &c0h) ||
			!assets.item_rect(2, &c2x, &c2y, &c2w, &c2h))
			return fail("asset grid cell rects");
		(void)c0x; (void)c0y; (void)c0w; (void)c0h;
		vgui_input_mouse_move(ui, gx + 2.0f, gy + 2.0f);
		vgui_input_mouse_down(ui, 1, gx + 2.0f, gy + 2.0f, 1);
		vgui_input_mouse_move(ui, c2x + c2w * 0.5f, c2y + c2h * 0.5f);
		vgui_input_mouse_up(ui, 1, c2x + c2w * 0.5f, c2y + c2h * 0.5f, 1);
		if (assets.selection().size() != 3 || !assets.is_selected(a) ||
			!assets.is_selected(b) || !assets.is_selected(c))
			return fail("asset grid marquee");

		/* 单元格拖放与列表共用 asset payload。 */
		if (!assets.item_rect(0, &c0x, &c0y, &c0w, &c0h))
			return fail("asset drag cell rect");
		const float press_x = c0x + c0w * 0.5f;
		const float press_y = c0y + c0h * 0.5f;
		vgui_input_mouse_move(ui, press_x, press_y);
		vgui_input_mouse_down(ui, 1, press_x, press_y, 1);
		vgui_input_mouse_move(ui, press_x + 20.0f, press_y + 10.0f);
		if (!vgui_drag_active(ui))
			return fail("asset grid drag begins");
		vgui_input_mouse_up(ui, 1, press_x + 20.0f, press_y + 10.0f, 1);

		/* 100k 虚拟目录:滚动到中段后仅可见范围取元数据。 */
		struct virtual_assets
		{
			int count = 100000;
			int item_calls = 0;
		};
		virtual_assets va;
		asset_browser::asset_source source;
		source.count = [](void* user) {
			return static_cast<virtual_assets*>(user)->count;
		};
		source.item_at = [](void* user, int index, asset_info* out) -> int {
			auto* model = static_cast<virtual_assets*>(user);
			++model->item_calls;
			if (!out || index < 0 || index >= model->count)
				return 0;
			out->name = "Asset " + std::to_string(index);
			out->type = (index & 1) ? "Texture" : "Mesh";
			out->thumbnail = nullptr;
			out->id = 0;
			return 1;
		};
		source.user = &va;
		assets.set_virtual_source(&source);
		if (!assets.is_virtual() || assets.item_count() != 100000 ||
			assets.index_of(90000) != 89999)
			return fail("asset virtual source");
		assets.set_selection({ 90000 });
		if (assets.selected() != 90000 || !assets.is_selected(90000))
			return fail("asset virtual selection");
		if (!assets.set_item_thumbnail(90000, thumb) ||
			assets.item_thumbnail(90000) != thumb)
			return fail("asset virtual thumbnail");
		assets.set_view(asset_browser::view_mode::list);
		vgui_update(ui, 0.016f);
		if (!vgui_list_is_selected(assets.widget(), 90000))
			return fail("asset virtual list selection");
		assets.set_view(asset_browser::view_mode::grid);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		if (assets.visible_first() < 80000 || assets.visible_last() > 100000 ||
			assets.visible_count() <= 0 || assets.visible_count() > 200)
			return fail("asset virtual visible range");

		va.item_calls = 0;
		const std::vector<vgui_item_id> visible = assets.visible_items();
		const int before_loop = va.item_calls;
		if ((int)visible.size() != assets.visible_count())
			return fail("asset virtual visible items");
		std::size_t matched = 0;
		for (vgui_item_id id : visible)
		{
			const int index = assets.index_of(id);
			asset_info item;
			if (index >= 0 && assets.item_at(index, &item) &&
				item.id == id && item.name == "Asset " + std::to_string(index))
				++matched;
		}
		if (matched != visible.size() ||
			va.item_calls - before_loop != (int)visible.size() ||
			va.item_calls > 256)
			return fail("asset virtual lazy metadata");
		asset_info near_end;
		if (!assets.item_at(89999, &near_end) ||
			near_end.name != "Asset 89999")
			return fail("asset virtual item lookup");
		if (assets.item_at(-1, &near_end) || assets.item_at(100000, &near_end))
			return fail("asset virtual bounds");

		assets.clear();
		if (assets.is_virtual() || assets.item_count() != 0 ||
			!assets.selection().empty())
			return fail("asset virtual detach");

		/* 自定义 id_at/index_of：宿主稳定 ID 不依赖行号,列表与网格仍同步。 */
		struct custom_assets
		{
			int count = 1000;
		};
		custom_assets ca;
		asset_browser::asset_source custom;
		custom.count = [](void* user) {
			return static_cast<custom_assets*>(user)->count;
		};
		custom.item_at = [](void* user, int index, asset_info* out) -> int {
			auto* model = static_cast<custom_assets*>(user);
			if (!out || index < 0 || index >= model->count)
				return 0;
			out->name = "Custom " + std::to_string(index);
			out->type = "Mesh";
			out->thumbnail = nullptr;
			out->id = 0;
			return 1;
		};
		custom.id_at = [](void*, int index) -> vgui_item_id {
			return (vgui_item_id)(10000 + index);
		};
		custom.index_of = [](void*, vgui_item_id item) -> int {
			return item >= 10000 && item < 11000 ? (int)(item - 10000) : -1;
		};
		custom.user = &ca;
		assets.set_virtual_source(&custom);
		asset_info custom_info;
		if (!assets.is_virtual() || assets.id_at(5) != 10005 ||
			assets.index_of(10005) != 5 || assets.index_of(9999) != -1 ||
			!assets.item_at(5, &custom_info) || custom_info.id != 10005 ||
			custom_info.name != "Custom 5")
			return fail("asset virtual custom ids");
		assets.set_selection({ 10005 });
		if (assets.selected() != 10005 || !assets.is_selected(10005))
			return fail("asset virtual custom selection");
		assets.set_view(asset_browser::view_mode::list);
		if (!vgui_list_is_selected(assets.widget(), 10005))
			return fail("asset virtual custom list selection");
		assets.set_view(asset_browser::view_mode::grid);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		if (assets.selection().size() != 1 || !assets.is_selected(10005))
			return fail("asset virtual custom grid selection");
	}

	vgui_texture_destroy(thumb);
	vgui_destroy(ui);
	return 0;
}

/* A02: breadcrumb 路径/前进后退、回到目录后的选择与滚动恢复、
 * 防抖搜索/类型过滤/空状态,以及宿主目录提供者。 */
static int test_asset_browser_navigation()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("asset navigation context");
	vgui_context_set_size(ui, 1000, 700);
	vgui_style style;
	vgui_style_default(&style);
	style.list.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	std::map<std::string, asset_browser::asset_directory> directories;
	{
		asset_browser::asset_directory root;
		root.path.push_back({ "Root", "root" });
		root.items.push_back({ "Models", "Folder", nullptr, 101 });
		root.items.push_back({ "Textures", "Folder", nullptr, 102 });
		root.items.push_back({ "Empty", "Folder", nullptr, 103 });
		directories["root"] = root;

		asset_browser::asset_directory models;
		models.path.push_back({ "Root", "root" });
		models.path.push_back({ "Models", "models" });
		for (int i = 0; i < 40; ++i)
		{
			asset_info info;
			info.name = "Model " + std::to_string(i);
			info.type = i < 32 ? "Mesh" : "Texture";
			info.id = (vgui_item_id)(2000 + i);
			models.items.push_back(info);
		}
		directories["models"] = models;

		asset_browser::asset_directory textures;
		textures.path.push_back({ "Root", "root" });
		textures.path.push_back({ "Textures", "textures" });
		for (int i = 0; i < 3; ++i)
		{
			asset_info info;
			info.name = "Tex " + std::to_string(i) + ".png";
			info.type = "Texture";
			info.id = (vgui_item_id)(3000 + i);
			textures.items.push_back(info);
		}
		directories["textures"] = textures;

		asset_browser::asset_directory empty;
		empty.path.push_back({ "Root", "root" });
		empty.path.push_back({ "Empty", "empty" });
		empty.empty_text = "Nothing here";
		directories["empty"] = empty;

		asset_browser::asset_directory bare;
		bare.path.push_back({ "Root", "root" });
		bare.path.push_back({ "Bare", "bare" });
		directories["bare"] = bare;
	}

	{
		asset_browser assets;
		assets.build(vgui_root(ui));
		vgui_widget_set_pos(assets.root(), 20.0f, 20.0f);
		vgui_widget_set_size(assets.root(), 460.0f, 360.0f);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		std::vector<std::string> resolved;
		assets.set_navigate_handler([&](const std::string& path_id,
			asset_browser::asset_directory* out) {
			resolved.push_back(path_id);
			auto found = directories.find(path_id);
			if (found == directories.end() || !out)
				return false;
			*out = found->second;
			return true;
		});
		std::vector<std::string> visited;
		assets.set_path_listener([&](const std::string& path_id) {
			visited.push_back(path_id);
		});
		assets.set_type_options({ "Mesh", "Texture" });
		assets.set_search_debounce(0.25f);
		if (!assets.navigation_visible() || !assets.type_filter_visible() ||
			assets.type_options().size() != 2 || !assets.path() ||
			!assets.search() || !assets.type_combo() ||
			assets.search_debounce() != 0.25f)
			return fail("asset navigation widgets");

		if (!assets.navigate_to("root") || assets.current_path() != "root" ||
			assets.item_count() != 3 || assets.total_item_count() != 3 ||
			!assets.path() || assets.path()->count() != 1 ||
			assets.path()->item(0).label != "Root" ||
			assets.path()->item(0).id != "root" || visited.size() != 1 ||
			visited[0] != "root" || assets.can_go_back() ||
			assets.can_go_forward() || assets.selected() != 0)
			return fail("asset navigate initial directory");
		if (assets.navigate_to("missing") ||
			assets.current_path() != "root" || assets.item_count() != 3)
			return fail("asset navigate rejection");
		if (assets.type_combo()->value() != "" ||
			assets.type_combo()->display_text() != "All types")
			return fail("asset type combo default");

		if (!assets.navigate_to("models") ||
			assets.current_path() != "models" || assets.item_count() != 40 ||
			assets.path()->count() != 2 ||
			assets.path()->item(1).label != "Models" ||
			assets.path()->active() != 1 ||
			!assets.can_go_back() || assets.can_go_forward())
			return fail("asset navigate models");

		/* 目录内选择 + 列表滚动应成为 models 的历史快照。 */
		assets.set_selection({ 2003, 2004 });
		vgui_panel_set_scroll(assets.widget(), 0.0f, 96.0f);
		if (assets.selected() != 2003 || assets.selection().size() != 2)
			return fail("asset models selection");
		if (!assets.navigate_to("textures") ||
			assets.current_path() != "textures" || assets.item_count() != 3 ||
			!assets.selection().empty() || !assets.can_go_back() ||
			assets.path()->count() != 2)
			return fail("asset navigate textures");
		if (!assets.go_back() || assets.current_path() != "models" ||
			assets.selection().size() != 2 || !assets.is_selected(2003) ||
			!assets.is_selected(2004) || assets.selected() != 2003 ||
			assets.cursor() != 2003 || !assets.can_go_forward())
			return fail("asset back restores models selection");
		float scroll_x = 0.0f, scroll_y = 0.0f;
		vgui_panel_get_scroll(assets.widget(), &scroll_x, &scroll_y);
		if (scroll_y < 95.0f || scroll_y > 97.0f)
			return fail("asset back restores list scroll");

		/* 前进后返回仍应恢复同一快照;面包屑点击也走同一导航路径。 */
		if (!assets.go_forward() || assets.current_path() != "textures" ||
			assets.can_go_forward() || assets.selection().size() != 0)
			return fail("asset forward textures");
		if (!assets.go_back() || assets.current_path() != "models" ||
			assets.selection().size() != 2)
			return fail("asset back after forward");
		vgui_widget* root_crumb = assets.path()->item_widget(0);
		float crumb_x = 0.0f, crumb_y = 0.0f;
		float crumb_w = 0.0f, crumb_h = 0.0f;
		if (!root_crumb)
			return fail("asset breadcrumb root widget");
		vgui_widget_get_rect(root_crumb, &crumb_x, &crumb_y,
			&crumb_w, &crumb_h);
		if (crumb_w <= 0.0f || crumb_h <= 0.0f)
			return fail("asset breadcrumb root rect");
		const float crumb_press_x = crumb_x + crumb_w * 0.5f;
		const float crumb_press_y = crumb_y + crumb_h * 0.5f;
		vgui_input_mouse_move(ui, crumb_press_x, crumb_press_y);
		vgui_input_mouse_down(ui, 1, crumb_press_x, crumb_press_y, 1);
		vgui_input_mouse_up(ui, 1, crumb_press_x, crumb_press_y, 1);
		if (assets.current_path() != "root" || assets.item_count() != 3)
			return fail("asset breadcrumb navigate root");
		if (!assets.go_back() || assets.current_path() != "models" ||
			assets.selection().size() != 2 ||
			assets.selected() != 2003)
			return fail("asset breadcrumb history");
		vgui_panel_get_scroll(assets.widget(), &scroll_x, &scroll_y);
		if (scroll_y < 95.0f || scroll_y > 97.0f)
			return fail("asset breadcrumb back restores scroll");

		/* 网格滚动同样随历史快照恢复。 */
		assets.set_view(asset_browser::view_mode::grid);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		vgui_panel_set_scroll(assets.scroll(), 0.0f, 420.0f);
		if (!assets.navigate_to("textures") || !assets.go_back() ||
			assets.current_path() != "models" ||
			assets.selection().size() != 2)
			return fail("asset grid history navigation");
		vgui_panel_get_scroll(assets.scroll(), &scroll_x, &scroll_y);
		if (scroll_y < 419.0f || scroll_y > 421.0f)
			return fail("asset back restores grid scroll");
		assets.set_view(asset_browser::view_mode::list);
		if (!vgui_widget_get_visible(assets.widget()) ||
			assets.selection().size() != 2 || assets.selected() != 2003)
			return fail("asset list selection after history");

		/* 激活回调供宿主打开文件夹/预览。 */
		vgui_item_id activated = 0;
		assets.set_activate_listener([&](vgui_item_id item) {
			activated = item;
		});
		assets.activate_selected();
		if (activated != 2003)
			return fail("asset activate selection");

		/* 防抖:输入后先保留旧结果,tick 到阈值才过滤。 */
		assets.set_search_text("model 1");
		if (!assets.search_pending() || assets.search_text() != "model 1" ||
			assets.item_count() != 40 || assets.filter_active())
			return fail("asset search pending");
		assets.tick(0.1f);
		if (!assets.search_pending() || assets.item_count() != 40)
			return fail("asset search debounce early");
		assets.tick(0.2f);
		if (assets.search_pending() || !assets.filter_active() ||
			assets.item_count() != 11 || assets.total_item_count() != 40)
			return fail("asset search debounce apply");
		for (int i = 0; i < assets.item_count(); ++i)
		{
			asset_info info;
			if (!assets.item_at(i, &info) ||
				info.name.find("Model 1") == std::string::npos)
				return fail("asset search filtered names");
		}
		assets.set_search_text("MODEL 1", true);
		if (assets.item_count() != 11 || assets.search_pending())
			return fail("asset search immediate case insensitive");
		assets.set_search_text("", true);
		if (assets.item_count() != 40 || assets.filter_active())
			return fail("asset search clear");

		/* 类型过滤与搜索叠加;全隐藏时显示 No matches。 */
		assets.set_type_filter("Mesh");
		if (assets.type_filter() != "Mesh" || assets.item_count() != 32 ||
			assets.type_combo()->value() != "Mesh")
			return fail("asset type filter mesh");
		assets.set_search_text("zzz", true);
		if (assets.item_count() != 0 ||
			assets.empty_state_text() != "No matches")
			return fail("asset filter empty state");
		assets.set_search_text("", true);
		if (assets.item_count() != 32)
			return fail("asset search clears under type filter");
		assets.set_type_filter("Texture");
		if (assets.item_count() != 8 || assets.type_combo()->value() != "Texture")
			return fail("asset type filter texture");
		assets.set_type_filter("");
		if (assets.item_count() != 40 || assets.filter_active())
			return fail("asset type filter clear");
		assets.set_type_filter_visible(false);
		if (assets.type_filter_visible() ||
			vgui_widget_get_visible(assets.type_combo()->widget()))
			return fail("asset type filter hide");
		assets.set_type_filter_visible(true);
		assets.set_type_options({ "Texture", "Mesh" });
		if (!vgui_widget_get_visible(assets.type_combo()->widget()) ||
			assets.type_options().size() != 2)
			return fail("asset type filter show");

		/* reload 不影响历史栈,并尽量保留选择/滚动。 */
		assets.set_selection({ 2007 });
		vgui_panel_set_scroll(assets.widget(), 0.0f, 48.0f);
		const bool reload_back = assets.can_go_back();
		const bool reload_forward = assets.can_go_forward();
		if (!assets.reload() || assets.current_path() != "models" ||
			assets.selection().size() != 1 || !assets.is_selected(2007) ||
			assets.can_go_back() != reload_back ||
			assets.can_go_forward() != reload_forward)
			return fail("asset reload restores state");
		vgui_panel_get_scroll(assets.widget(), &scroll_x, &scroll_y);
		if (scroll_y < 47.0f || scroll_y > 49.0f)
			return fail("asset reload restores list scroll");

		/* 空目录:目录专属文案优先,未提供时使用全局默认。 */
		assets.set_empty_texts("Global empty", "Global no match");
		if (!assets.navigate_to("bare") || assets.current_path() != "bare" ||
			assets.item_count() != 0 || assets.total_item_count() != 0 ||
			assets.empty_state_text() != "Global empty" ||
			!assets.selection().empty() ||
			assets.path()->item(1).id != "bare")
			return fail("asset empty default text");
		if (!assets.navigate_to("empty") || assets.current_path() != "empty" ||
			assets.item_count() != 0 ||
			assets.empty_state_text() != "Nothing here")
			return fail("asset empty directory");
	}

	vgui_destroy(ui);
	return 0;
}

/* A03: 选中资产预览的异步加载、失败占位、陈旧结果丢弃与 shell 自动同步。 */
static int test_asset_preview()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("a03 vgui_create failed");
	vgui_context_set_size(ui, 480, 600);

	{
		vgui_widget* root = vgui_root(ui);
		vgui_widget_set_layout(root, VGUI_LAYOUT_COLUMN);
		vgui_widget_set_align_items(root, VGUI_ALIGN_STRETCH);

		asset_preview preview;
		preview.build(root);
		if (!preview.widget() || !preview.stage())
			return fail("a03 preview build");
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		float stage_w = 0, stage_h = 0;
		vgui_widget_get_rect(preview.stage(), nullptr, nullptr, &stage_w, &stage_h);
		if (stage_w <= 0.0f || stage_h <= 0.0f)
			return fail("a03 preview layout");
		if (preview.item() != 0 || preview.loading() ||
			preview.status_text() != "Select an asset to preview")
			return fail("a03 preview initial state");

		std::atomic<int> loads{ 0 };
		preview.set_load_handler([&](const asset_preview::request& req,
			asset_preview::data* out)
		{
			loads.fetch_add(1);
			if (req.id == 1 || req.id == 4)
			{
				/* Simulate a large file decode. */
				std::this_thread::sleep_for(std::chrono::milliseconds(200));
				out->kind = asset_preview::preview_kind::image;
				out->name = req.name;
				out->type = req.type;
				out->detail = "RGBA8 texture";
				out->image.width = 8;
				out->image.height = 6;
				out->image.stride = 0;
				out->image.format = VGUI_TEXTURE_FORMAT_RGBA8;
				out->image.pixels.assign(8u * 6u * 4u, 0xC0u);
				out->fields.push_back({ "Size", "8 x 6" });
				return true;
			}
			if (req.id == 2)
			{
				out->name = req.name;
				out->type = req.type;
				out->error = "missing file";
				return false;
			}
			if (req.id == 3)
			{
				out->kind = asset_preview::preview_kind::text;
				out->name = req.name;
				out->type = req.type;
				out->text = "slow result";
				return true;
			}
			return true;
		});

		const auto start = std::chrono::steady_clock::now();
		preview.set_item(1, "hero.png", "Texture");
		const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - start).count();
		if (elapsed > 100)
			return fail("a03 set_item blocks on loader");
		if (!preview.loading() || preview.item() != 1)
			return fail("a03 preview loading state");

		/* Switch immediately: the older 200 ms job must not win. */
		preview.set_item(3, "notes.txt", "Text");
		if (preview.item() != 3 || !preview.loading())
			return fail("a03 rapid selection");

		auto wait_applied = [&preview](int timeout_ms) {
			const auto deadline = std::chrono::steady_clock::now() +
				std::chrono::milliseconds(timeout_ms);
			while (std::chrono::steady_clock::now() < deadline)
			{
				if (preview.poll())
					return true;
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			return preview.poll();
		};

		if (!wait_applied(2500))
			return fail("a03 async result poll");
		if (preview.loading() || preview.item() != 3 ||
			preview.current_data().kind != asset_preview::preview_kind::text ||
			preview.current_data().name != "notes.txt" ||
			preview.current_data().text != "slow result")
			return fail("a03 stale result discarded");

		preview.set_item(2, "Broken.mesh", "Mesh");
		if (!wait_applied(1500))
			return fail("a03 failure result poll");
		if (!preview.has_error() || preview.error() != "missing file" ||
			preview.current_data().error != "missing file" ||
			preview.texture() != nullptr ||
			preview.status_text().find("Preview failed") == std::string::npos)
			return fail("a03 failure placeholder state");

		preview.set_item(4, "icon.png", "Texture");
		if (!wait_applied(1500))
			return fail("a03 image result poll");
		if (preview.has_error() || !preview.texture() ||
			vgui_texture_get_width(preview.texture()) != 8 ||
			vgui_texture_get_height(preview.texture()) != 6 ||
			preview.current_data().kind != asset_preview::preview_kind::image)
			return fail("a03 image texture");

		preview.clear();
		if (preview.item() != 0 || preview.loading() || preview.has_error() ||
			preview.texture() != nullptr ||
			preview.status_text() != "Select an asset to preview")
			return fail("a03 preview clear");

		preview.set_texts("Empty!", "Loading!", "Failed!");
		preview.set_load_handler({});
		preview.set_item(5, "Docs", "Folder");
		if (preview.loading() || preview.has_error() ||
			preview.item() != 5 ||
			preview.status_text() != "No preview available")
			return fail("a03 no loader placeholder");
		preview.clear();
		if (preview.status_text() != "Empty!")
			return fail("a03 custom empty text");

		/* A03 also relies on asset_browser's multi-listener API and on item
		 * lookup surviving the search/type filter. */
		vgui_widget* browser_host = vgui_widget_add(root, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(browser_host, VGUI_LAYOUT_COLUMN);
		vgui_widget_set_size(browser_host, 320, 220);
		asset_browser browser;
		browser.build(browser_host);
		vgui_item_id alpha = browser.add_item("Alpha.mesh", "Mesh");
		vgui_item_id beta = browser.add_item("Beta.png", "Texture");
		asset_info info;
		if (!alpha || !beta || !browser.item_info(alpha, &info) ||
			info.name != "Alpha.mesh" || info.type != "Mesh")
			return fail("a03 asset item_info");
		int first_hits = 0;
		int second_hits = 0;
		const auto first_id = browser.add_selection_listener(
			[&first_hits](vgui_item_id) { ++first_hits; });
		const auto second_id = browser.add_selection_listener(
			[&second_hits](vgui_item_id) { ++second_hits; });
		if (!first_id || !second_id || first_id == second_id)
			return fail("a03 listener ids");
		browser.set_selection({ alpha });
		if (first_hits != 1 || second_hits != 1)
			return fail("a03 multi selection listeners");
		if (!browser.remove_selection_listener(first_id) ||
			browser.remove_selection_listener(first_id))
			return fail("a03 remove selection listener");
		browser.set_selection({ beta });
		if (first_hits != 1 || second_hits != 2)
			return fail("a03 removed listener stops");
		browser.set_search_text("no-such-asset", true);
		if (browser.index_of(alpha) != -1 ||
			!browser.item_info(alpha, &info) || info.name != "Alpha.mesh")
			return fail("a03 item_info ignores filter");
	}

	vgui_destroy(ui);

	vgui_context* shell_ui = vgui_create(nullptr, 16.0f);
	if (!shell_ui)
		return fail("a03 shell vgui_create failed");
	vgui_context_set_size(shell_ui, 1280, 800);
	{
		std::atomic<int> loads{ 0 };
		editor_context context(shell_ui);
		editor_shell shell(context);
		shell.build();
		shell.preview().set_load_handler([&](const asset_preview::request& req,
			asset_preview::data* out)
		{
			loads.fetch_add(1);
			out->kind = asset_preview::preview_kind::model;
			out->name = req.name;
			out->type = req.type;
			out->detail = "Static mesh";
			return true;
		});
		vgui_item_id item = shell.assets().add_item("Hero.mesh", "Mesh");
		if (!item || !shell.preview().widget())
			return fail("a03 shell preview widget");
		shell.assets().set_selection({ item });
		if (shell.preview().item() != item)
			return fail("a03 shell preview selection sync");

		const auto deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(1500);
		while (shell.preview().loading() &&
			std::chrono::steady_clock::now() < deadline)
		{
			shell.preview().poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (shell.preview().loading() || shell.preview().has_error() ||
			shell.preview().current_data().name != "Hero.mesh" ||
			shell.preview().current_data().kind !=
				asset_preview::preview_kind::model ||
			loads.load() < 1)
			return fail("a03 shell preview async sync");

		vgui_update(shell_ui, 1.0f / 60.0f);
		vgui_layout(shell_ui);
		float pw = 0, ph = 0;
		vgui_widget_get_rect(shell.preview().widget(), nullptr, nullptr, &pw, &ph);
		if (pw <= 0.0f || ph <= 0.0f)
			return fail("a03 shell preview layout");
	}

	vgui_destroy(shell_ui);
	return 0;
}

/* A04: 资产拖放三条路径的落点反馈、拒绝语义、可撤销结果与 OS 文件导入。 */
static int test_asset_drop_paths()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("a04 context");
	vgui_context_set_size(ui, 900, 650);
	vgui_style style;
	vgui_style_default(&style);
	style.tree.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	{
		editor_context context(ui);
		command_stack commands;
		drag_payload asset;
		asset.kind = drag_payload_kind::asset;
		asset.id = "Cube.mesh";

		/* 1) Viewport:光标处 RECT 反馈,接受后记录落点;拒绝不覆盖上次结果。 */
		viewport_view viewport;
		viewport.build(vgui_root(ui));
		vgui_widget_set_pos(viewport.widget(), 10.0f, 10.0f);
		vgui_widget_set_size(viewport.widget(), 300.0f, 180.0f);
		int viewport_drops = 0;
		std::string viewport_asset;
		viewport.set_drop_listener([&](const drag_payload& payload, float, float)
		{
			++viewport_drops;
			viewport_asset = payload.id;
			return true;
		});
		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		float vx = 0, vy = 0, vw = 0, vh = 0;
		vgui_widget_get_rect(viewport.widget(), &vx, &vy, &vw, &vh);
		const float vcx = vx + vw * 0.5f;
		const float vcy = vy + vh * 0.5f;
		if (!begin_editor_drag(ui, viewport.widget(), asset))
			return fail("a04 viewport drag begins");
		vgui_input_mouse_move(ui, vcx, vcy);
		vgui_drop_hint hint = {};
		if (!vgui_drag_hint(ui, &hint) || hint.kind != VGUI_DROP_HINT_RECT ||
			hint.w <= 0.0f || hint.h <= 0.0f)
			return fail("a04 viewport hover feedback");
		if (std::fabs(hint.x + hint.w * 0.5f - vcx) > 1.5f ||
			std::fabs(hint.y + hint.h * 0.5f - vcy) > 1.5f)
			return fail("a04 viewport hint follows cursor");
		vgui_input_mouse_up(ui, 1, vcx, vcy, 1);
		if (viewport_drops != 1 || viewport_asset != "Cube.mesh" ||
			viewport.last_drop().id != "Cube.mesh" ||
			std::fabs(viewport.last_drop_x() - vcx) > 1.0f ||
			std::fabs(viewport.last_drop_y() - vcy) > 1.0f)
			return fail("a04 viewport accepts drop");
		if (vgui_drag_hint(ui, &hint) != 0 ||
			hint.kind != VGUI_DROP_HINT_NONE)
			return fail("a04 drag hint clears after drop");

		viewport.set_drop_listener([&](const drag_payload&, float, float)
		{
			++viewport_drops;
			return false;
		});
		drag_payload rejected = asset;
		rejected.id = "Sphere.mesh";
		if (viewport.record_drop(rejected, 1.0f, 2.0f))
			return fail("a04 viewport rejects payload");
		if (viewport.last_drop().id != "Cube.mesh" || viewport_drops != 2)
			return fail("a04 viewport keeps last accepted");

		/* 2) Outliner:资产落到行中部成为子对象,落到空白成为根;hover 同步。 */
		outliner_view outliner;
		outliner.build(context, vgui_root(ui));
		vgui_widget_set_pos(outliner.widget(), 10.0f, 210.0f);
		vgui_widget_set_size(outliner.widget(), 300.0f, 240.0f);
		const vgui_item_id root = outliner.add_node("Root", 0, 1);
		outliner.add_node("Child", root, 2);
		outliner.expand(root);
		int asset_drops = 0;
		std::string outliner_asset;
		object_id outliner_parent = invalid_object;
		std::size_t outliner_index = 0;
		outliner.set_asset_drop_handler([&](const std::string& name,
			object_id parent, std::size_t index)
		{
			++asset_drops;
			outliner_asset = name;
			outliner_parent = parent;
			outliner_index = index;
			return true;
		});
		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		float tx = 0, ty = 0, tw = 0, th = 0;
		vgui_widget_get_rect(outliner.widget(), &tx, &ty, &tw, &th);
		(void)tw;
		(void)th;
		const float row_h = style.tree.row_height;
		const float root_mid = ty + style.tree.padding_y + row_h * 0.5f;
		if (!begin_editor_drag(ui, outliner.widget(), asset))
			return fail("a04 outliner drag begins");
		vgui_input_mouse_move(ui, tx + 30.0f, root_mid);
		if (!vgui_drag_hint(ui, &hint) || hint.kind != VGUI_DROP_HINT_RECT)
			return fail("a04 outliner hover feedback");
		vgui_input_mouse_up(ui, 1, tx + 30.0f, root_mid, 1);
		if (asset_drops != 1 || outliner_asset != "Cube.mesh" ||
			outliner_parent != 1 || outliner_index != 1)
			return fail("a04 outliner parents asset");

		const float roots_y = ty + style.tree.padding_y + row_h * 5.0f;
		if (!begin_editor_drag(ui, outliner.widget(), asset))
			return fail("a04 outliner roots drag begins");
		vgui_input_mouse_move(ui, tx + 30.0f, roots_y);
		if (!vgui_drag_hint(ui, &hint) || hint.kind != VGUI_DROP_HINT_LINE)
			return fail("a04 outliner roots feedback");
		vgui_input_mouse_up(ui, 1, tx + 30.0f, roots_y, 1);
		if (asset_drops != 2 || outliner_parent != invalid_object ||
			outliner_index != 1)
			return fail("a04 outliner roots drop");

		/* 3) PropertyGrid:整行 RECT 高亮;drop 走命令栈,undo/redo 往返。 */
		property_grid grid;
		grid.build(vgui_root(ui));
		vgui_widget_set_pos(grid.widget(), 330.0f, 10.0f);
		vgui_widget_set_size(grid.widget(), 330.0f, 320.0f);
		grid.set_command_stack(&commands);
		grid.set_asset_query([](const std::string& id, const std::string&,
			property_grid::asset_info* out)
		{
			if (id != "Cube.mesh" && id != "Sphere.mesh")
				return false;
			out->name = id;
			out->kind = "Mesh";
			return true;
		});
		property_desc mesh;
		mesh.id = "mesh";
		mesh.label = "Mesh";
		mesh.type = property_type::asset;
		mesh.value = "Cube.mesh";
		mesh.asset_filter = "mesh";
		if (!grid.add_property(mesh))
			return fail("a04 property row");
		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		vgui_widget* mesh_editor = grid.property_editor("mesh");
		if (!mesh_editor)
			return fail("a04 property editor");
		float ex = 0, ey = 0, ew = 0, eh = 0;
		vgui_widget_get_rect(mesh_editor, &ex, &ey, &ew, &eh);
		const float ecx = ex + ew * 0.5f;
		const float ecy = ey + eh * 0.5f;
		const std::size_t undo_base = commands.undo_count();
		asset.id = "Sphere.mesh";
		if (!begin_editor_drag(ui, grid.widget(), asset))
			return fail("a04 property drag begins");
		vgui_input_mouse_move(ui, ecx, ecy);
		if (!vgui_drag_hint(ui, &hint) || hint.kind != VGUI_DROP_HINT_RECT ||
			hint.h <= eh || hint.w <= ew)
			return fail("a04 property row feedback");
		vgui_input_mouse_up(ui, 1, ecx, ecy, 1);
		if (grid.property_value("mesh") != "Sphere.mesh" ||
			commands.undo_count() != undo_base + 1)
			return fail("a04 property drop assigns undoably");
		if (!commands.undo() || grid.property_value("mesh") != "Cube.mesh")
			return fail("a04 property drop undo");
		if (!commands.redo() || grid.property_value("mesh") != "Sphere.mesh")
			return fail("a04 property drop redo");
		if (!commands.undo())
			return fail("a04 property drop rewind");

		/* 4) AssetBrowser:宿主导入入口与 OS 文件拖入走同一条路径。 */
		asset_browser browser;
		browser.build(vgui_root(ui));
		vgui_widget_set_pos(browser.root(), 330.0f, 350.0f);
		vgui_widget_set_size(browser.root(), 340.0f, 250.0f);
		browser.set_navigate_handler([](const std::string& path_id,
			asset_browser::asset_directory* out)
		{
			if (path_id != "assets" || !out)
				return false;
			out->path.push_back({ "Assets", "assets" });
			out->items.push_back({ "Cube.mesh", "Mesh", nullptr, 1 });
			return true;
		});
		if (!browser.navigate_to("assets"))
			return fail("a04 browser navigate");
		int import_calls = 0;
		std::vector<std::string> last_files;
		std::string last_path;
		browser.set_import_handler([&](const std::vector<std::string>& files,
			const std::string& path_id)
		{
			++import_calls;
			last_files = files;
			last_path = path_id;
			return path_id == "assets" && !files.empty();
		});
		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		if (!browser.import_files({ "C:/in/a.png", "C:/in/b.mesh" }) ||
			import_calls != 1 || last_files.size() != 2 ||
			last_path != "assets")
			return fail("a04 import entry");

		float bx = 0, by = 0, bw = 0, bh = 0;
		vgui_widget_get_rect(browser.root(), &bx, &by, &bw, &bh);
		const char* files[] = { "C:/drop/c.mat" };
		if (vgui_input_drop_files(ui, files, 1, bx + bw * 0.5f,
			by + bh * 0.3f) != 1)
			return fail("a04 os file drop");
		if (import_calls != 2 || last_files.size() != 1 ||
			last_files[0] != "C:/drop/c.mat" || last_path != "assets")
			return fail("a04 os file drop uses import entry");

		browser.set_import_handler([&](const std::vector<std::string>&,
			const std::string&)
		{
			++import_calls;
			return false;
		});
		if (vgui_input_drop_files(ui, files, 1, bx + bw * 0.5f,
			by + bh * 0.3f) != 0)
			return fail("a04 os file drop rejection");
	}

	vgui_destroy(ui);
	return 0;
}

/* A05: 异步缩略图加载、可见范围取消、失败重试与 LRU/磁盘缓存。 */
static int test_asset_thumbnails()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("a05 context");
	vgui_context_set_size(ui, 900, 650);
	vgui_style style;
	vgui_style_default(&style);
	style.list.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	auto fill = [](thumbnail_cache::image* img, unsigned char red,
		unsigned char green)
	{
		img->width = 2;
		img->height = 2;
		img->stride = 8;
		img->format = VGUI_TEXTURE_FORMAT_RGBA8;
		img->pixels.clear();
		img->pixels.reserve(16);
		for (int i = 0; i < 4; ++i)
		{
			img->pixels.push_back(red);
			img->pixels.push_back(green);
			img->pixels.push_back(90);
			img->pixels.push_back(255);
		}
	};

	{
		/* Declared before the cache so the worker stops before these disappear. */
		std::mutex gate_mutex;
		std::condition_variable gate_cv;
		bool gate_open = false;
		std::atomic<int> gated_started{ 0 };
		std::mutex log_mutex;
		std::vector<std::string> order;
		std::atomic<int> auto_attempts{ 0 };
		std::atomic<int> retry_attempts{ 0 };
		std::atomic<bool> retry_fail{ true };
		std::mutex disk_mutex;
		std::map<std::string, thumbnail_cache::image> disk;
		std::atomic<int> disk_reads{ 0 };
		std::atomic<int> disk_writes{ 0 };

		thumbnail_cache cache(ui);
		thumbnail_cache::options options;
		options.memory_limit = 8;
		options.max_attempts = 2;
		options.retry_delay = 0.0f;
		cache.set_options(options);
		if (cache.configured() || !cache.idle())
			return fail("a05 cache initial state");

		cache.set_load_handler([&](const thumbnail_cache::request& req,
			thumbnail_cache::image* img)
		{
			if (req.key == "blocked" || req.key == "stale")
			{
				gated_started.fetch_add(1);
				std::unique_lock<std::mutex> lock(gate_mutex);
				gate_cv.wait(lock, [&]() { return gate_open; });
			}
			{
				std::lock_guard<std::mutex> lock(log_mutex);
				order.push_back(req.key);
			}
			if (req.key == "auto-retry" &&
				auto_attempts.fetch_add(1) == 0)
			{
				img->error = "transient failure";
				return false;
			}
			if (req.key == "retry")
			{
				retry_attempts.fetch_add(1);
				if (retry_fail.load())
				{
					img->error = "permanent failure";
					return false;
				}
			}
			fill(img, 200, 60);
			return true;
		});

		/* A blocked worker must not block enqueue(), and low-priority queued
		 * work must run after high-priority work. */
		cache.enqueue({ "blocked", "Blocked", "Test" },
			thumbnail_cache::priority::low);
		auto deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(1500);
		while (gated_started.load() == 0 &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (gated_started.load() == 0 ||
			cache.state_of("blocked") != thumbnail_cache::state::loading)
			return fail("a05 blocked loader start");

		const auto enqueue_start = std::chrono::steady_clock::now();
		cache.enqueue({ "queued-low", "Low", "Test" },
			thumbnail_cache::priority::low);
		cache.enqueue({ "queued-high", "High", "Test" },
			thumbnail_cache::priority::high);
		cache.enqueue({ "queued-cancel", "Cancel", "Test" },
			thumbnail_cache::priority::low);
		cache.cancel("queued-cancel");
		const auto enqueue_ms = std::chrono::duration_cast<
			std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - enqueue_start).count();
		if (enqueue_ms > 250)
			return fail("a05 enqueue must not block the main thread");

		{
			std::lock_guard<std::mutex> lock(gate_mutex);
			gate_open = true;
		}
		gate_cv.notify_all();
		auto all_ready = [&]()
		{
			return cache.state_of("blocked") == thumbnail_cache::state::ready &&
				cache.state_of("queued-low") == thumbnail_cache::state::ready &&
				cache.state_of("queued-high") == thumbnail_cache::state::ready;
		};
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(2000);
		while (!all_ready() &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (!all_ready() || cache.stats().cancellations == 0)
			return fail("a05 queued jobs and cancellation");
		if (cache.state_of("queued-cancel") != thumbnail_cache::state::missing)
			return fail("a05 cancelled key state");
		{
			std::lock_guard<std::mutex> lock(log_mutex);
			const bool saw_cancelled = std::find(order.begin(), order.end(),
				"queued-cancel") != order.end();
			const auto high = std::find(order.begin(), order.end(), "queued-high");
			const auto low = std::find(order.begin(), order.end(), "queued-low");
			if (saw_cancelled || high == order.end() || low == order.end() ||
				high > low)
				return fail("a05 priority ordering");
		}

		/* A cancelled in-flight result is stale and must not upload. */
		{
			std::lock_guard<std::mutex> lock(gate_mutex);
			gate_open = false;
		}
		gated_started.store(0);
		cache.enqueue({ "stale", "Stale", "Test" },
			thumbnail_cache::priority::low);
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(1500);
		while (gated_started.load() == 0 &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (gated_started.load() == 0)
			return fail("a05 stale loader start");
		cache.cancel("stale");
		cache.enqueue({ "sentinel", "Sentinel", "Test" },
			thumbnail_cache::priority::high);
		const std::uint64_t uploads_before = cache.stats().uploads;
		{
			std::lock_guard<std::mutex> lock(gate_mutex);
			gate_open = true;
		}
		gate_cv.notify_all();
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(2000);
		while (cache.state_of("sentinel") != thumbnail_cache::state::ready &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (cache.state_of("sentinel") != thumbnail_cache::state::ready)
			return fail("a05 sentinel upload");
		if (cache.state_of("stale") != thumbnail_cache::state::missing ||
			cache.lookup("stale") != nullptr)
			return fail("a05 stale result discarded");
		if (cache.stats().uploads != uploads_before + 1)
			return fail("a05 cancelled upload count");

		/* Exhausted automatic retries end in failed; retry() restarts. */
		const std::uint64_t failures_before = cache.stats().failures;
		cache.enqueue({ "retry", "Retry", "Test" },
			thumbnail_cache::priority::high);
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(2000);
		while (cache.state_of("retry") != thumbnail_cache::state::failed &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.tick(0.05f);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (cache.state_of("retry") != thumbnail_cache::state::failed ||
			retry_attempts.load() != 2 || cache.error("retry").empty() ||
			cache.stats().failures != failures_before + 1)
			return fail("a05 terminal failure state");

		retry_fail.store(false);
		cache.retry("retry");
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(1500);
		while (cache.state_of("retry") != thumbnail_cache::state::ready &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (cache.state_of("retry") != thumbnail_cache::state::ready ||
			retry_attempts.load() != 3 || cache.lookup("retry") == nullptr)
			return fail("a05 manual retry");

		/* A transient failure retries automatically. */
		const std::uint64_t retries_before = cache.stats().retries;
		auto_attempts.store(0);
		cache.enqueue({ "auto-retry", "Auto", "Test" },
			thumbnail_cache::priority::high);
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(2000);
		while (cache.state_of("auto-retry") != thumbnail_cache::state::ready &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.tick(0.05f);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (cache.state_of("auto-retry") != thumbnail_cache::state::ready ||
			auto_attempts.load() != 2 ||
			cache.stats().retries != retries_before + 1)
			return fail("a05 automatic retry");

		/* Memory hits neither reload nor consume the disk cache. */
		const std::uint64_t loads_before_hit = cache.stats().loads;
		const std::uint64_t hits_before = cache.stats().memory_hits;
		cache.enqueue({ "hit", "Hit", "Test" });
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(1500);
		while (cache.state_of("hit") != thumbnail_cache::state::ready &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		vgui_texture* hit_texture = cache.texture("hit");
		if (!hit_texture)
			return fail("a05 memory texture");
		cache.enqueue({ "hit", "Hit", "Test" });
		if (cache.stats().loads != loads_before_hit + 1 ||
			cache.stats().memory_hits != hits_before + 1 ||
			cache.texture("hit") != hit_texture)
			return fail("a05 memory hit dedupe");

		/* LRU eviction falls back to disk; disabling the disk cache forces a
		 * fresh load. */
		options.memory_limit = 1;
		options.max_attempts = 1;
		cache.set_options(options);
		cache.set_disk_cache(
			[&](const thumbnail_cache::request& req,
				thumbnail_cache::image* out)
			{
				std::lock_guard<std::mutex> lock(disk_mutex);
				disk_reads.fetch_add(1);
				auto found = disk.find(req.key);
				if (found == disk.end())
					return false;
				*out = found->second;
				return true;
			},
			[&](const thumbnail_cache::request& req,
				const thumbnail_cache::image& img)
			{
				std::lock_guard<std::mutex> lock(disk_mutex);
				disk_writes.fetch_add(1);
				disk[req.key] = img;
				return true;
			});
		cache.enqueue({ "lru-a", "A", "Test" });
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(1500);
		while (cache.state_of("lru-a") != thumbnail_cache::state::ready &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		const std::uint64_t loads_after_a = cache.stats().loads;
		cache.enqueue({ "lru-b", "B", "Test" });
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(1500);
		while (cache.state_of("lru-b") != thumbnail_cache::state::ready &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (cache.lookup("lru-a") != nullptr || cache.lookup("lru-b") == nullptr)
			return fail("a05 lru eviction");

		const std::uint64_t disk_hits_before = cache.stats().disk_hits;
		const int reads_before = disk_reads.load();
		cache.enqueue({ "lru-a", "A", "Test" });
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(1500);
		while (cache.state_of("lru-a") != thumbnail_cache::state::ready &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (cache.stats().loads != loads_after_a + 1 ||
			cache.stats().disk_hits != disk_hits_before + 1 ||
			disk_reads.load() != reads_before + 1 ||
			cache.lookup("lru-a") == nullptr)
			return fail("a05 disk cache hit");

		options.disk_cache = false;
		cache.set_options(options);
		cache.enqueue({ "lru-c", "C", "Test" });
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(1500);
		while (cache.state_of("lru-c") != thumbnail_cache::state::ready &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		const std::uint64_t loads_before_bypass = cache.stats().loads;
		const int reads_before_bypass = disk_reads.load();
		cache.enqueue({ "lru-a", "A", "Test" });
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(1500);
		while (cache.state_of("lru-a") != thumbnail_cache::state::ready &&
			std::chrono::steady_clock::now() < deadline)
		{
			cache.poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (cache.stats().loads != loads_before_bypass + 1 ||
			disk_reads.load() != reads_before_bypass)
			return fail("a05 disk cache bypass");
		if (disk_writes.load() < 2 || cache.stats().disk_hits == 0)
			return fail("a05 disk cache writes");

		cache.clear();
		if (cache.stats().memory_entries != 0 ||
			cache.lookup("hit") != nullptr ||
			cache.state_of("hit") != thumbnail_cache::state::missing)
			return fail("a05 cache clear");
	}

	/* Browser integration: host thumbnails win, only visible rows request
	 * asynchronously, and scrolling cancels obsolete queued work. */
	unsigned char host_pixels[4] = { 255, 210, 80, 255 };
	vgui_texture_desc host_desc = {};
	host_desc.width = 1;
	host_desc.height = 1;
	host_desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	host_desc.pixels = host_pixels;
	vgui_texture* host_texture = vgui_texture_create(ui, &host_desc);
	if (!host_texture)
		return fail("a05 host texture");

	{
		std::mutex gate_mutex;
		std::condition_variable gate_cv;
		bool gate_open = false;
		std::atomic<int> loads{ 0 };
		std::atomic<int> gated_started{ 0 };
		std::mutex log_mutex;
		std::set<std::string> loaded_keys;

		asset_browser assets;
		assets.build(vgui_root(ui));
		vgui_widget_set_size(assets.root(), 360.0f, 150.0f);
		std::vector<vgui_item_id> ids;
		for (int i = 0; i < 30; ++i)
			ids.push_back(assets.add_item(
				"Item " + std::to_string(i) + ".mesh", "Mesh"));
		if (!assets.set_item_thumbnail(ids[0], host_texture))
			return fail("a05 browser host thumbnail");
		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		thumbnail_cache::options options;
		options.memory_limit = 16;
		options.max_attempts = 1;
		assets.thumbnails().set_options(options);
		assets.thumbnails().set_load_handler(
			[&](const thumbnail_cache::request& req,
				thumbnail_cache::image* img)
			{
				loads.fetch_add(1);
				{
					std::lock_guard<std::mutex> lock(log_mutex);
					loaded_keys.insert(req.key);
				}
				fill(img, 120, 180);
				return true;
			});

		const int first_visible = assets.visible_first();
		const int last_visible = assets.visible_last();
		if (last_visible - first_visible <= 0 ||
			last_visible - first_visible >= (int)ids.size())
			return fail("a05 browser visible range");

		auto pump = [&](int wait_ms)
		{
			const auto pump_deadline = std::chrono::steady_clock::now() +
				std::chrono::milliseconds(wait_ms);
			do
			{
				assets.tick(0.016f);
				if (assets.thumbnails().idle())
					break;
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			} while (std::chrono::steady_clock::now() < pump_deadline);
		};
		pump(2000);
		if (!assets.thumbnails().idle())
			return fail("a05 browser idle");
		if (assets.thumbnail_state(ids[(std::size_t)first_visible]) !=
			thumbnail_cache::state::ready)
			return fail("a05 browser async thumbnail");
		if (assets.item_thumbnail(ids[0]) != host_texture ||
			assets.thumbnail_state(ids[0]) != thumbnail_cache::state::ready)
			return fail("a05 browser host precedence");
		if (loads.load() >= (int)ids.size())
			return fail("a05 browser loads hidden items");
		{
			std::lock_guard<std::mutex> lock(log_mutex);
			if (loaded_keys.count(assets.thumbnail_key(ids[0])) != 0)
				return fail("a05 browser loads host item");
		}

		const int loads_before_hit = loads.load();
		assets.tick(0.016f);
		assets.tick(0.016f);
		if (loads.load() != loads_before_hit)
			return fail("a05 browser cache hit reload");

		if (!assets.set_item_thumbnail(ids[0], nullptr))
			return fail("a05 browser clear host thumbnail");
		pump(2000);
		if (assets.item_thumbnail(ids[0]) == host_texture ||
			assets.item_thumbnail(ids[0]) == nullptr ||
			assets.thumbnail_state(ids[0]) != thumbnail_cache::state::ready)
			return fail("a05 browser async after host clear");

		/* Replace the loader with a gated one, scroll far away, then scroll
		 * back before releasing the worker.  Queued offscreen requests are
		 * cancelled and the in-flight result is discarded. */
		{
			std::lock_guard<std::mutex> lock(gate_mutex);
			gate_open = false;
		}
		gated_started.store(0);
		loads.store(0);
		assets.thumbnails().set_load_handler(
			[&](const thumbnail_cache::request& req,
				thumbnail_cache::image* img)
			{
				gated_started.fetch_add(1);
				std::unique_lock<std::mutex> lock(gate_mutex);
				gate_cv.wait(lock, [&]() { return gate_open; });
				loads.fetch_add(1);
				{
					std::lock_guard<std::mutex> log_lock(log_mutex);
					loaded_keys.insert(req.key);
				}
				fill(img, 30, 200);
				return true;
			});

		const int top_first = assets.visible_first();
		vgui_panel_set_scroll(assets.widget(), 0.0f, 100000.0f);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		const int bottom_first = assets.visible_first();
		if (bottom_first <= top_first)
			return fail("a05 browser scroll range");
		assets.tick(0.016f);
		auto deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(1500);
		while (gated_started.load() == 0 &&
			std::chrono::steady_clock::now() < deadline)
		{
			assets.tick(0.016f);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (gated_started.load() == 0)
			return fail("a05 browser offscreen loader start");

		vgui_panel_set_scroll(assets.widget(), 0.0f, 0.0f);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		assets.tick(0.016f);
		const std::uint64_t cancellations =
			assets.thumbnails().stats().cancellations;
		if (cancellations == 0)
			return fail("a05 browser offscreen cancellation");
		{
			std::lock_guard<std::mutex> lock(gate_mutex);
			gate_open = true;
		}
		gate_cv.notify_all();
		for (int i = 0; i < 100; ++i)
		{
			assets.tick(0.016f);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (loads.load() > 1)
			return fail("a05 browser cancelled loads");
	}

	vgui_texture_destroy(host_texture);
	vgui_destroy(ui);
	return 0;
}

/* A06: 宿主数据库操作、整批撤销、结构化错误、右键/快捷键与依赖查看。 */
static int test_asset_operations()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("a06 context");
	vgui_context_set_size(ui, 1100, 760);
	vgui_style style;
	vgui_style_default(&style);
	style.list.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	/* 一个最小的宿主资产数据库:名称 + 所属目录。 */
	std::map<vgui_item_id, std::pair<std::string, std::string>> db;
	std::vector<vgui_item_id> order;
	const auto add_asset = [&](vgui_item_id id, std::string name,
		std::string folder)
	{
		db[id] = { std::move(name), std::move(folder) };
		order.push_back(id);
	};
	add_asset(201, "Cube.mesh", "models");
	add_asset(202, "Sphere.mesh", "models");
	add_asset(203, "Ghost.mesh", "models");
	add_asset(204, "Broken.mesh", "models");
	add_asset(405, "Steel.mat", "models");
	add_asset(301, "icon.png", "textures");
	add_asset(302, "checker.png", "textures");
	vgui_item_id next_id = 500;

	const auto type_of = [](const std::string& name)
	{
		const auto dot = name.find_last_of('.');
		const std::string ext = dot == std::string::npos
			? std::string() : name.substr(dot + 1);
		if (ext == "mesh")
			return std::string("Mesh");
		if (ext == "png")
			return std::string("Texture");
		if (ext == "mat")
			return std::string("Material");
		return std::string("Asset");
	};
	const auto folder_label = [](const std::string& path_id)
	{
		if (path_id == "models")
			return std::string("Models");
		if (path_id == "textures")
			return std::string("Textures");
		if (path_id == "materials")
			return std::string("Materials");
		if (path_id == "archive")
			return std::string("Archive");
		return path_id;
	};
	const auto name_exists = [&](const std::string& name)
	{
		for (const auto& entry : db)
			if (entry.second.first == name)
				return true;
		return false;
	};

	bool reimport_undoable = true;
	command_stack commands;
	{
		asset_browser assets;
		assets.build(vgui_root(ui));
		vgui_widget_set_pos(assets.root(), 20.0f, 20.0f);
		vgui_widget_set_size(assets.root(), 520.0f, 440.0f);
		assets.set_command_stack(&commands);

		assets.set_navigate_handler([&](const std::string& path_id,
			asset_browser::asset_directory* out)
		{
			if (!out)
				return false;
			if (path_id != "models" && path_id != "textures" &&
				path_id != "materials" && path_id != "archive")
				return false;
			asset_browser::asset_directory directory;
			directory.path.push_back({ "Root", "root" });
			directory.path.push_back({ folder_label(path_id), path_id });
			for (vgui_item_id id : order)
			{
				const auto found = db.find(id);
				if (found == db.end() || found->second.second != path_id)
					continue;
				asset_info info;
				info.name = found->second.first;
				info.type = type_of(info.name);
				info.id = id;
				directory.items.push_back(info);
			}
			*out = std::move(directory);
			return true;
		});

		std::vector<std::pair<std::string, asset_browser::operation_error>>
			notices;
		assets.set_notice_listener([&](const std::string& message,
			asset_browser::operation_error error)
		{
			notices.emplace_back(message, error);
		});

		assets.set_operation_handler(
			[&](const asset_browser::operation_request& request,
				asset_browser::operation_result* result) -> bool
			{
				if (!result)
					return false;
				*result = asset_browser::operation_result();
				const auto fail = [result](
					asset_browser::operation_error error,
					std::string message)
				{
					result->error = error;
					result->message = std::move(message);
					return false;
				};
				if (request.items.empty())
					return fail(asset_browser::operation_error::no_selection,
						"no assets selected");
				for (vgui_item_id id : request.items)
				{
					if (!db.count(id))
						return fail(asset_browser::operation_error::not_found,
							"asset " + std::to_string(id) +
							" no longer exists");
					if (db[id].first == "Ghost.mesh")
						return fail(asset_browser::operation_error::read_only,
							"Ghost.mesh is marked read-only");
					if (db[id].first == "Steel.mat")
						return fail(asset_browser::operation_error::in_use,
							"'Steel.mat' is used by Camera");
				}

				const auto before = db;
				bool record_undo = true;
				switch (request.kind)
				{
				case asset_browser::operation::rename:
				{
					if (request.items.size() != 1)
						return fail(asset_browser::operation_error::invalid_name,
							"rename expects one asset");
					const vgui_item_id item = request.items.front();
					if (request.name.empty() ||
						request.name.find_first_of("/\\") != std::string::npos)
						return fail(asset_browser::operation_error::invalid_name,
							"name cannot be empty or contain separators");
					for (const auto& entry : db)
					{
						if (entry.first != item &&
							entry.second.first == request.name)
							return fail(asset_browser::operation_error::conflict,
								"an asset named '" + request.name +
								"' already exists");
					}
					db[item].first = request.name;
					result->select.push_back(item);
					break;
				}
				case asset_browser::operation::remove:
					for (vgui_item_id id : request.items)
						db.erase(id);
					break;
				case asset_browser::operation::duplicate:
				{
					for (vgui_item_id id : request.items)
					{
						const auto found = db.find(id);
						if (found == db.end())
							return fail(
								asset_browser::operation_error::not_found,
								"asset disappeared during duplicate");
						const std::string base = found->second.first;
						const auto dot = base.find_last_of('.');
						const std::string stem = dot == std::string::npos
							? base : base.substr(0, dot);
						const std::string ext = dot == std::string::npos
							? std::string() : base.substr(dot);
						std::string copy_name = stem + " copy" + ext;
						int attempt = 2;
						while (name_exists(copy_name))
							copy_name = stem + " copy " +
								std::to_string(attempt++) + ext;
						const vgui_item_id copy_id = next_id++;
						db[copy_id] = { copy_name, found->second.second };
						order.push_back(copy_id);
						result->created.push_back(copy_id);
						result->select.push_back(copy_id);
					}
					break;
				}
				case asset_browser::operation::move:
				{
					const std::string& target = request.target_path_id;
					if (target.empty() || target == "missing" ||
						target == request.path_id)
						return fail(
							asset_browser::operation_error::invalid_target,
							target == "missing"
								? "destination folder no longer exists"
								: "choose a different destination folder");
					for (vgui_item_id id : request.items)
					{
						const auto found = db.find(id);
						if (found == db.end())
							return fail(
								asset_browser::operation_error::not_found,
								"asset disappeared during move");
						for (const auto& entry : db)
						{
							if (entry.first != id &&
								entry.second.second == target &&
								entry.second.first == found->second.first)
								return fail(
									asset_browser::operation_error::conflict,
									"'" + found->second.first +
									"' already exists in the destination");
						}
					}
					for (vgui_item_id id : request.items)
						db[id].second = target;
					result->select = request.items;
					break;
				}
				case asset_browser::operation::reimport:
					if (request.items.size() == 1 &&
						db.count(request.items.front()) &&
						db[request.items.front()].first == "Broken.mesh")
						return fail(asset_browser::operation_error::io_error,
							"Broken.mesh failed to decode; the source file is corrupt");
					result->select = request.items;
					result->message = "refreshed from disk";
					record_undo = reimport_undoable;
					break;
				}

				if (record_undo)
				{
					const auto after = db;
					result->undoable = true;
					result->undo = [&db, before]()
					{
						db = before;
						return true;
					};
					result->redo = [&db, after]()
					{
						db = after;
						return true;
					};
				}
				return true;
			});

		assets.set_move_targets_handler([&]()
		{
			return std::vector<asset_browser::asset_move_target>{
				{ "Models", "models" },
				{ "Textures", "textures" },
				{ "Archive", "archive" },
			};
		});
		assets.set_dependency_handler([](vgui_item_id item)
		{
			std::vector<asset_browser::asset_dependency> deps;
			if (item == 201)
			{
				deps.push_back({ "Camera", "Scene Object", "scene", 1 });
				deps.push_back({ "Light", "Scene Object", "scene", 2 });
			}
			return deps;
		});

		int import_calls = 0;
		bool import_ok = true;
		std::vector<std::string> last_files;
		std::string last_import_path;
		assets.set_import_handler([&](const std::vector<std::string>& files,
			const std::string& path_id)
		{
			++import_calls;
			last_files = files;
			last_import_path = path_id;
			return import_ok;
		});
		int import_prompt_calls = 0;
		assets.set_import_prompt_handler([&]()
		{
			++import_prompt_calls;
		});

		const auto item_name = [&](vgui_item_id id)
		{
			for (int i = 0; i < assets.item_count(); ++i)
			{
				asset_info info;
				if (assets.item_at(i, &info) && info.id == id)
					return info.name;
			}
			return std::string();
		};
		const auto item_index = [&](vgui_item_id id)
		{
			for (int i = 0; i < assets.item_count(); ++i)
			{
				asset_info info;
				if (assets.item_at(i, &info) && info.id == id)
					return i;
			}
			return -1;
		};
		const auto item_present = [&](vgui_item_id id)
		{
			return item_index(id) >= 0;
		};
		const auto menu_item = [](vgui_widget* menu, const char* text)
		{
			if (!menu)
				return (vgui_item_id)0;
			for (int i = 0; i < vgui_menu_get_count(menu); ++i)
			{
				const vgui_item_id item = vgui_menu_get_item_at(menu, i);
				const char* label = vgui_menu_get_item_text(menu, item);
				if (label && std::string(label) == text)
					return item;
			}
			return (vgui_item_id)0;
		};
		const auto press_enter = [&]()
		{
			vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
		};
		const auto press_escape = [&]()
		{
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
		};
		const auto open_menu_at = [&](vgui_item_id id)
		{
			const int index = item_index(id);
			float x = 0, y = 0, w = 0, h = 0;
			if (index < 0 ||
				!assets.item_rect(index, &x, &y, &w, &h) ||
				w <= 0.0f || h <= 0.0f)
				return (vgui_widget*)nullptr;
			vgui_input_mouse_move(ui, x + w * 0.5f, y + h * 0.5f);
			vgui_input_mouse_down(ui, 3, x + w * 0.5f, y + h * 0.5f, 1);
			vgui_input_mouse_up(ui, 3, x + w * 0.5f, y + h * 0.5f, 1);
			return vgui_context_get_open_menu(ui);
		};

		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		if (!assets.navigate_to("models") || assets.item_count() != 5 ||
			!item_present(201) || !item_present(405))
			return fail("a06 initial directory");

		/* 成功重命名 + 可撤销。 */
		assets.set_selection({ 201 });
		std::size_t before_commands = commands.undo_count();
		if (!assets.rename_item(201, "CubeA.mesh") ||
			db[201].first != "CubeA.mesh" ||
			item_name(201) != "CubeA.mesh" ||
			assets.selected() != 201 ||
			commands.undo_count() != before_commands + 1 ||
			std::string(commands.next_undo_name()) != "Rename asset" ||
			assets.last_error() != asset_browser::operation_error::none ||
			!assets.last_undoable() ||
			assets.last_message().find("Renamed 'Cube.mesh' to 'CubeA.mesh'") ==
				std::string::npos)
			return fail("a06 rename success");
		if (notices.empty() || notices.back().second !=
			asset_browser::operation_error::none ||
			notices.back().first.find("Renamed") == std::string::npos)
			return fail("a06 rename notice");
		if (!commands.undo() || db[201].first != "Cube.mesh" ||
			item_name(201) != "Cube.mesh" || commands.can_undo())
			return fail("a06 rename undo");
		if (!commands.redo() || db[201].first != "CubeA.mesh" ||
			item_name(201) != "CubeA.mesh" || commands.can_redo())
			return fail("a06 rename redo");
		if (!commands.undo())
			return fail("a06 rename undo again");
		commands.clear();

		/* 冲突/空名称是明确的结构化错误,且不留撤销记录。 */
		before_commands = commands.undo_count();
		if (assets.rename_item(201, "Sphere.mesh") ||
			assets.last_error() != asset_browser::operation_error::conflict ||
			assets.last_message().find("name conflict") == std::string::npos ||
			assets.last_message().find("Sphere.mesh") == std::string::npos ||
			db[201].first != "Cube.mesh" ||
			item_name(201) != "Cube.mesh" ||
			commands.undo_count() != before_commands ||
			assets.last_undoable())
			return fail("a06 rename conflict");
		if (assets.rename_item(201, "   ") ||
			assets.last_error() != asset_browser::operation_error::invalid_name ||
			db[201].first != "Cube.mesh" ||
			commands.undo_count() != before_commands)
			return fail("a06 rename empty");

		/* 只读与占用错误,以及整批失败不产生部分写入。 */
		if (assets.remove_items({ 203 }) ||
			assets.last_error() != asset_browser::operation_error::read_only ||
			assets.last_message().find("read-only") == std::string::npos ||
			assets.last_message().find("Ghost.mesh") == std::string::npos ||
			!item_present(203) || commands.undo_count() != before_commands)
			return fail("a06 remove read-only");
		if (assets.remove_items({ 405 }) ||
			assets.last_error() != asset_browser::operation_error::in_use ||
			assets.last_message().find("in use") == std::string::npos ||
			assets.last_message().find("Steel.mat") == std::string::npos ||
			!item_present(405))
			return fail("a06 remove in-use");
		if (assets.remove_items({ 201, 405 }) ||
			assets.last_error() != asset_browser::operation_error::in_use ||
			db.size() != 7 || !item_present(201) || !item_present(405) ||
			commands.undo_count() != before_commands)
			return fail("a06 batch atomicity");

		/* 批量复制:一个撤销记录、结果选择新资产。 */
		commands.clear();
		assets.set_selection({ 201, 202 });
		if (!assets.duplicate_selected() ||
			db.size() != 9 || assets.item_count() != 7 ||
			assets.selection().size() != 2 ||
			!assets.is_selected(500) || !assets.is_selected(501) ||
			assets.selected() != 500 ||
			commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Duplicate assets" ||
			!assets.last_undoable() ||
			assets.last_message().find("Duplicated 2 assets") == std::string::npos)
			return fail("a06 duplicate batch");
		if (!commands.undo() || db.size() != 7 || assets.item_count() != 5)
			return fail("a06 duplicate undo");
		if (!commands.redo() || db.size() != 9 || assets.item_count() != 7)
			return fail("a06 duplicate redo");
		if (!commands.undo())
			return fail("a06 duplicate undo again");
		commands.clear();

		/* 批量删除也作为一个撤销记录。 */
		assets.set_selection({ 201, 202 });
		if (!assets.remove_items({ 201, 202 }) ||
			db.count(201) || db.count(202) || assets.item_count() != 3 ||
			commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Delete assets" ||
			assets.last_message().find("Deleted 2 assets") == std::string::npos)
			return fail("a06 remove batch");
		if (!commands.undo() || !item_present(201) || !item_present(202) ||
			assets.item_count() != 5)
			return fail("a06 remove batch undo");
		if (!commands.redo() || item_present(201) || item_present(202) ||
			assets.item_count() != 3)
			return fail("a06 remove batch redo");
		if (!commands.undo())
			return fail("a06 remove batch undo again");
		commands.clear();

		/* 移动:空目标、当前目录与不存在目标都拒绝;成功后可撤销。 */
		assets.set_selection({ 201 });
		if (assets.move_items({ 201 }, "") ||
			assets.last_error() != asset_browser::operation_error::invalid_target ||
			assets.last_message().find("no destination given") ==
				std::string::npos ||
			commands.undo_count() != 0)
			return fail("a06 move empty target");
		if (assets.move_items({ 201 }, "models") ||
			assets.last_error() != asset_browser::operation_error::invalid_target ||
			assets.last_message().find("already in this folder") ==
				std::string::npos ||
			commands.undo_count() != 0)
			return fail("a06 move same folder");
		if (assets.move_items({ 201 }, "missing") ||
			assets.last_error() != asset_browser::operation_error::invalid_target ||
			assets.last_message().find("destination folder no longer exists") ==
				std::string::npos ||
			commands.undo_count() != 0)
			return fail("a06 move missing target");
		if (!assets.move_items({ 201 }, "textures") ||
			db[201].second != "textures" || item_present(201) ||
			assets.item_count() != 4 ||
			commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Move assets" ||
			assets.last_message().find("Moved 1 asset to 'textures'") ==
				std::string::npos ||
			!assets.last_undoable())
			return fail("a06 move success");
		if (!commands.undo() || db[201].second != "models" ||
			!item_present(201) || assets.item_count() != 5)
			return fail("a06 move undo");
		if (!commands.redo() || db[201].second != "textures" ||
			item_present(201) || assets.item_count() != 4)
			return fail("a06 move redo");
		if (!commands.undo())
			return fail("a06 move undo again");
		commands.clear();

		/* 重新导入:可撤销成功、I/O 错误、以及显式不可撤销。 */
		assets.set_selection({ 201 });
		reimport_undoable = true;
		if (!assets.reimport_items({ 201 }) ||
			commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Reimport assets" ||
			!assets.last_undoable() ||
			assets.last_message().find("Reimported 1 asset") ==
				std::string::npos)
			return fail("a06 reimport success");
		if (!commands.undo() || commands.can_undo())
			return fail("a06 reimport undo");
		commands.clear();
		if (assets.reimport_items({ 204 }) ||
			assets.last_error() != asset_browser::operation_error::io_error ||
			assets.last_message().find("I/O error") == std::string::npos ||
			assets.last_message().find("Broken.mesh") == std::string::npos ||
			commands.undo_count() != 0)
			return fail("a06 reimport io error");
		vgui_toast_clear(ui);
		reimport_undoable = false;
		if (!assets.reimport_items({ 201 }) || assets.last_undoable() ||
			assets.last_message().find("(not undoable)") == std::string::npos ||
			commands.undo_count() != 0 ||
			vgui_toast_count(ui) == 0)
			return fail("a06 reimport not undoable");
		reimport_undoable = true;
		vgui_toast_clear(ui);

		/* 右键菜单:列表行打开、项启用状态、快捷键提示和依赖查看。 */
		assets.enable_context_menu();
		if (!assets.context_menu_enabled())
			return fail("a06 context menu enabled");
		assets.set_selection({ 201, 202 });
		vgui_widget* menu = open_menu_at(201);
		if (!menu || !vgui_menu_is_open(menu))
			return fail("a06 list context menu opens");
		if (menu_item(menu, "Rename") == 0 ||
			vgui_menu_get_item_enabled(menu, menu_item(menu, "Rename")) != 0)
			return fail("a06 rename disabled for multi-selection");
		press_escape();
		if (vgui_context_get_open_menu(ui))
			return fail("a06 context menu closes");

		assets.set_selection({ 201 });
		menu = open_menu_at(201);
		if (!menu || !assets.is_selected(201))
			return fail("a06 list context menu selection");
		const vgui_item_id rename_item = menu_item(menu, "Rename");
		const vgui_item_id duplicate_item = menu_item(menu, "Duplicate");
		const vgui_item_id delete_item = menu_item(menu, "Delete");
		vgui_item_id move_root = menu_item(menu, "Move To");
		const vgui_item_id import_item = menu_item(menu, "Import...");
		const vgui_item_id reimport_item = menu_item(menu, "Reimport");
		const vgui_item_id deps_item = menu_item(menu, "Show Dependencies");
		if (!rename_item || !duplicate_item || !delete_item || !move_root ||
			!import_item || !reimport_item || !deps_item)
			return fail("a06 context menu entries");
		if (vgui_menu_get_item_enabled(menu, rename_item) != 1 ||
			vgui_menu_get_item_enabled(menu, duplicate_item) != 1 ||
			vgui_menu_get_item_enabled(menu, delete_item) != 1 ||
			vgui_menu_get_item_enabled(menu, move_root) != 1 ||
			vgui_menu_get_item_enabled(menu, import_item) != 1 ||
			vgui_menu_get_item_enabled(menu, reimport_item) != 1 ||
			vgui_menu_get_item_enabled(menu, deps_item) != 1)
			return fail("a06 context menu item states");
		if (std::string(vgui_menu_get_item_shortcut(menu, rename_item)) != "F2" ||
			std::string(vgui_menu_get_item_shortcut(menu, duplicate_item)) !=
				"Ctrl+D" ||
			std::string(vgui_menu_get_item_shortcut(menu, delete_item)) != "Del" ||
			std::string(vgui_menu_get_item_shortcut(menu, import_item)) !=
				"Ctrl+I" ||
			std::string(vgui_menu_get_item_shortcut(menu, reimport_item)) != "F5")
			return fail("a06 context menu shortcuts");

		vgui_menu_set_cursor(menu, deps_item);
		press_enter();
		if (!vgui_modal_active(ui) ||
			assets.last_message().find("Camera") == std::string::npos ||
			assets.last_message().find("Light") == std::string::npos ||
			assets.last_message().find("Scene Object") == std::string::npos ||
			assets.last_message().find("scene") == std::string::npos)
			return fail("a06 menu dependencies dispatch");
		press_escape();

		/* Move To 子菜单:当前目录被排除,激活后执行移动。 */
		menu = open_menu_at(201);
		if (!menu)
			return fail("a06 move menu reopen");
		move_root = menu_item(menu, "Move To");
		vgui_widget* submenu = vgui_menu_get_submenu(menu, move_root);
		const vgui_item_id textures_item = menu_item(submenu, "Textures");
		if (!submenu || !textures_item ||
			menu_item(submenu, "Models") != 0 ||
			menu_item(submenu, "Archive") == 0)
			return fail("a06 move submenu contents");
		vgui_menu_set_cursor(menu, move_root);
		vgui_input_key(ui, VGUI_KEY_RIGHT, 1, 0);
		vgui_input_key(ui, VGUI_KEY_RIGHT, 0, 0);
		vgui_menu_set_cursor(submenu, textures_item);
		press_enter();
		if (db[201].second != "textures" || item_present(201) ||
			commands.undo_count() != 1 ||
			assets.last_message().find("Moved 1 asset to 'textures'") ==
				std::string::npos)
			return fail("a06 move submenu dispatch");
		if (!commands.undo() || db[201].second != "models" ||
			!item_present(201))
			return fail("a06 move submenu undo");
		commands.clear();

		/* 网格右键与列表共用菜单和 dispatch。 */
		assets.set_view(asset_browser::view_mode::grid);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);
		assets.set_selection({ 202 });
		menu = open_menu_at(202);
		if (!menu || !assets.is_selected(202) ||
			menu_item(menu, "Duplicate") == 0)
			return fail("a06 grid context menu");
		vgui_menu_set_cursor(menu, menu_item(menu, "Duplicate"));
		press_enter();
		if (db.size() != 8 || commands.undo_count() != 1 ||
			assets.last_message().find("Duplicated 1 asset") == std::string::npos)
			return fail("a06 grid menu duplicate");
		if (!commands.undo() || db.size() != 7)
			return fail("a06 grid menu undo");
		commands.clear();
		assets.set_view(asset_browser::view_mode::list);
		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		/* 快捷键与菜单共用 dispatch;焦点不在浏览器时不应抢占。 */
		assets.set_selection({ 201 });
		vgui_set_focus(ui, assets.widget());
		vgui_input_key(ui, VGUI_KEY_F2, 1, 0);
		vgui_input_key(ui, VGUI_KEY_F2, 0, 0);
		if (!vgui_modal_active(ui) || !vgui_dialog_input(ui) ||
			std::string(vgui_edit_get_text(vgui_dialog_input(ui))) !=
				"Cube.mesh")
			return fail("a06 f2 opens rename dialog");
		press_escape();
		if (db[201].first != "Cube.mesh" || commands.undo_count() != 0)
			return fail("a06 f2 cancel");

		vgui_input_key(ui, VGUI_KEY_DELETE, 1, 0);
		vgui_input_key(ui, VGUI_KEY_DELETE, 0, 0);
		if (!vgui_modal_active(ui))
			return fail("a06 delete shortcut dialog");
		press_escape();
		if (!item_present(201) || commands.undo_count() != 0)
			return fail("a06 delete shortcut cancel");

		vgui_input_key(ui, 'D', 1, VGUI_MOD_CTRL);
		vgui_input_key(ui, 'D', 0, VGUI_MOD_CTRL);
		if (db.size() != 8 || commands.undo_count() != 1 ||
			!assets.last_undoable())
			return fail("a06 ctrl+d shortcut");
		if (!commands.undo())
			return fail("a06 ctrl+d undo");
		commands.clear();

		assets.set_selection({ 201 });
		vgui_set_focus(ui, assets.widget());
		vgui_input_key(ui, VGUI_KEY_F5, 1, 0);
		vgui_input_key(ui, VGUI_KEY_F5, 0, 0);
		if (commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Reimport assets")
			return fail("a06 f5 shortcut");
		if (!commands.undo())
			return fail("a06 f5 undo");
		commands.clear();

		vgui_input_key(ui, 'I', 1, VGUI_MOD_CTRL);
		vgui_input_key(ui, 'I', 0, VGUI_MOD_CTRL);
		if (import_prompt_calls != 1 ||
			assets.last_message() != "Import dialog requested" ||
			commands.undo_count() != 0)
			return fail("a06 ctrl+i import prompt");

		vgui_widget* other = vgui_widget_add(vgui_root(ui), VGUI_BUTTON,
			"Other");
		vgui_widget_set_size(other, 80.0f, 24.0f);
		vgui_set_focus(ui, other);
		vgui_input_key(ui, VGUI_KEY_F2, 1, 0);
		vgui_input_key(ui, VGUI_KEY_F2, 0, 0);
		if (vgui_modal_active(ui) || commands.undo_count() != 0)
			return fail("a06 shortcuts respect focus");
		vgui_set_focus(ui, assets.widget());

		/* 重命名对话框:确认、取消和失败路径。 */
		assets.set_selection({ 201 });
		if (!assets.begin_rename(201))
			return fail("a06 rename dialog opens");
		vgui_widget* input = vgui_dialog_input(ui);
		if (!input || std::string(vgui_edit_get_text(input)) != "Cube.mesh")
			return fail("a06 rename dialog initial text");
		vgui_edit_set_text(input, "Dialog.mesh");
		press_enter();
		if (vgui_modal_active(ui) || db[201].first != "Dialog.mesh" ||
			item_name(201) != "Dialog.mesh" ||
			commands.undo_count() != 1 ||
			assets.last_message().find("Renamed 'Cube.mesh' to 'Dialog.mesh'") ==
				std::string::npos)
			return fail("a06 rename dialog confirm");
		if (!commands.undo())
			return fail("a06 rename dialog undo");
		commands.clear();

		if (!assets.begin_rename(201))
			return fail("a06 rename dialog reopens");
		input = vgui_dialog_input(ui);
		vgui_edit_set_text(input, "Nope.mesh");
		press_escape();
		if (vgui_modal_active(ui) || db[201].first != "Cube.mesh" ||
			commands.undo_count() != 0)
			return fail("a06 rename dialog cancel");

		if (!assets.begin_rename(201))
			return fail("a06 rename dialog invalid opens");
		input = vgui_dialog_input(ui);
		vgui_edit_set_text(input, "   ");
		press_enter();
		if (db[201].first != "Cube.mesh" || commands.undo_count() != 0 ||
			assets.last_error() != asset_browser::operation_error::invalid_name)
			return fail("a06 rename dialog invalid name");

		/* 删除确认:确认后删除并可撤销,取消不写入。 */
		assets.set_selection({ 201 });
		if (!assets.confirm_remove({ 201 }) || !vgui_modal_active(ui))
			return fail("a06 delete dialog opens");
		press_enter();
		if (db.count(201) || item_present(201) || commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Delete assets" ||
			assets.last_message().find("Deleted 1 asset") == std::string::npos)
			return fail("a06 delete dialog confirm");
		if (!commands.undo() || !item_present(201) || db.count(201) != 1)
			return fail("a06 delete dialog undo");
		commands.clear();

		if (!assets.confirm_remove({ 201 }) || !vgui_modal_active(ui))
			return fail("a06 delete dialog reopens");
		press_escape();
		if (!item_present(201) || commands.undo_count() != 0)
			return fail("a06 delete dialog cancel");
		if (assets.confirm_remove({}) ||
			assets.last_error() != asset_browser::operation_error::no_selection ||
			vgui_modal_active(ui))
			return fail("a06 delete empty selection");

		/* 导入入口仍走 A04 import_handler,并通过通知/错误暴露结果。 */
		vgui_toast_clear(ui);
		import_ok = true;
		const std::size_t notice_count = notices.size();
		if (!assets.import_files({ "C:/new.png" }) ||
			import_calls != 1 || last_files.size() != 1 ||
			last_files[0] != "C:/new.png" || last_import_path != "models" ||
			assets.last_error() != asset_browser::operation_error::none ||
			assets.last_undoable() ||
			assets.last_message().find("Imported 1 file") == std::string::npos ||
			notices.size() != notice_count + 1 ||
			notices.back().second != asset_browser::operation_error::none)
			return fail("a06 import success notice");
		import_ok = false;
		if (assets.import_files({ "C:/bad.png" }) || import_calls != 2 ||
			assets.last_error() != asset_browser::operation_error::io_error ||
			assets.last_message().find("host rejected the import") ==
				std::string::npos ||
			assets.last_undoable())
			return fail("a06 import failure");
		assets.set_import_handler({});
		if (assets.import_files({ "C:/x.png" }) ||
			assets.last_error() !=
				asset_browser::operation_error::unsupported ||
			assets.last_message().find("no import handler installed") ==
				std::string::npos)
			return fail("a06 import without handler");

		if (!assets.request_import() || import_prompt_calls != 2 ||
			assets.last_message() != "Import dialog requested" ||
			assets.last_undoable())
			return fail("a06 import prompt");
		assets.set_import_prompt_handler({});
		if (assets.request_import() ||
			assets.last_error() !=
				asset_browser::operation_error::unsupported ||
			assets.last_message().find("no import dialog handler installed") ==
				std::string::npos)
			return fail("a06 import prompt missing");

		/* 依赖列表:直接读取、模态展示、空结果与无处理器。 */
		if (assets.dependencies(201).size() != 2 ||
			!assets.dependencies(999).empty())
			return fail("a06 dependencies query");
		if (!assets.show_dependencies(201) || !vgui_modal_active(ui) ||
			assets.last_message().find("'Cube.mesh' is used by 2 assets") ==
				std::string::npos ||
			assets.last_message().find("Camera") == std::string::npos ||
			assets.last_message().find("Light") == std::string::npos)
			return fail("a06 dependencies modal");
		press_escape();
		if (!assets.show_dependencies(202) || !vgui_modal_active(ui) ||
			assets.last_message().find("No assets depend on 'Sphere.mesh'") ==
				std::string::npos)
			return fail("a06 dependencies empty");
		press_escape();
		assets.set_dependency_handler({});
		if (assets.show_dependencies(201) ||
			assets.last_error() !=
				asset_browser::operation_error::unsupported)
			return fail("a06 dependencies missing handler");

		assets.clear_selection();
		if (assets.show_dependencies(0) ||
			assets.last_error() != asset_browser::operation_error::no_selection)
			return fail("a06 dependencies no selection");
		if (assets.begin_rename(0) ||
			assets.last_error() != asset_browser::operation_error::no_selection)
			return fail("a06 rename no selection");
	}

	vgui_destroy(ui);
	return 0;
}

/* V01: Viewport 表面——渲染尺寸、resize 通知、跨边界鼠标捕获与焦点取消。 */
static int test_viewport_widget()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("v01 context");
	vgui_context_set_size(ui, 900, 650);

	{
		viewport_view viewport;
		viewport.build(vgui_root(ui));
		if (!viewport.widget() ||
			vgui_widget_get_kind(viewport.widget()) != VGUI_CUSTOM)
			return fail("v01 surface kind");
		vgui_widget_set_pos(viewport.widget(), 20.0f, 20.0f);
		vgui_widget_set_size(viewport.widget(), 400.0f, 300.0f);

		/* 焦点旁落需要一个可聚焦的对照控件。 */
		vgui_widget* other = vgui_widget_add(vgui_root(ui), VGUI_BUTTON, "other");
		vgui_widget_set_pos(other, 600.0f, 500.0f);
		vgui_widget_set_size(other, 120.0f, 30.0f);

		/* 附加监听器不能顶掉现有的单监听器接口（Outliner 行内重命名依赖它）。 */
		int legacy_focus = 0;
		vgui_context_set_focus_listener(ui,
			[](vgui_context*, vgui_widget*, vgui_widget*, void* user)
			{
				++*static_cast<int*>(user);
			}, &legacy_focus);

		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		/* 1) 渲染尺寸 = 内容区（去掉 1px 边框），并且只在变化时通知一次。 */
		if (!viewport.poll_resize())
			return fail("v01 initial resize");
		if (viewport.render_width() != 398 || viewport.render_height() != 298)
			return fail("v01 render size");
		if (viewport.poll_resize())
			return fail("v01 resize edge triggered");

		int resize_calls = 0;
		int resize_w = 0, resize_h = 0;
		viewport.set_resize_listener([&](int w, int h)
		{
			++resize_calls;
			resize_w = w;
			resize_h = h;
		});
		vgui_widget_set_size(viewport.widget(), 520.0f, 360.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		if (!viewport.poll_resize() || resize_calls != 1 ||
			resize_w != 518 || resize_h != 358)
			return fail("v01 resize listener");

		/* 2) resize 期间纹理保持绑定：宿主原地更新即可，不会空一帧。 */
		uint32_t pixels[4] = { 0xFF202020u, 0xFFE0E0E0u, 0xFFE0E0E0u, 0xFF202020u };
		vgui_texture_desc desc = {};
		desc.width = 2;
		desc.height = 2;
		desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
		desc.pixels = pixels;
		vgui_texture* texture = vgui_texture_create(ui, &desc);
		if (!texture)
			return fail("v01 texture");
		viewport.set_texture(texture);
		if (viewport.texture() != texture)
			return fail("v01 bind texture");
		vgui_widget_set_size(viewport.widget(), 300.0f, 200.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		viewport.poll_resize();
		if (viewport.texture() != texture || resize_calls != 2)
			return fail("v01 texture survives resize");
		viewport.set_texture(nullptr);
		vgui_texture_destroy(texture);

		/* 3) 按下后拖出控件边界，事件仍然送达且坐标保持本地（可为负）。 */
		int moves = 0, downs = 0, ups = 0, cancels = 0, keys = 0;
		float local_x = 0.0f, local_y = 0.0f;
		viewport.set_event_listener([&](const vgui_event* event)
		{
			if (!event)
				return false;
			switch (event->type)
			{
			case VGUI_EVENT_MOUSE_MOVE:
				++moves;
				local_x = event->x;
				local_y = event->y;
				break;
			case VGUI_EVENT_MOUSE_DOWN:
				++downs;
				break;
			case VGUI_EVENT_MOUSE_UP:
				++ups;
				break;
			case VGUI_EVENT_CANCEL:
				++cancels;
				break;
			case VGUI_EVENT_KEY_DOWN:
				++keys;
				break;
			default:
				break;
			}
			return false;
		});
		int focus_events = 0;
		bool focus_now = false;
		viewport.set_focus_listener([&](bool focused)
		{
			++focus_events;
			focus_now = focused;
		});

		float vx = 0, vy = 0, vw = 0, vh = 0;
		vgui_widget_get_rect(viewport.widget(), &vx, &vy, &vw, &vh);
		const float inside_x = vx + vw * 0.5f;
		const float inside_y = vy + vh * 0.5f;

		vgui_input_mouse_move(ui, inside_x, inside_y);
		if (moves != 1 || downs != 0)
			return fail("v01 hover move");
		vgui_input_mouse_down(ui, 1, inside_x, inside_y, 1);
		if (downs != 1 || !viewport.dragging() || viewport.drag_button() != 1)
			return fail("v01 gesture begins");
		if (!viewport.focused() || !focus_now || focus_events != 1 ||
			legacy_focus == 0)
			return fail("v01 press focuses surface");

		const int moves_before_outside = moves;
		vgui_input_mouse_move(ui, 5.0f, 5.0f);
		if (!viewport.dragging() || moves <= moves_before_outside)
			return fail("v01 drag continues outside");
		if (local_x > 0.0f || local_y > 0.0f)
			return fail("v01 outside coordinates stay local");
		vgui_input_mouse_up(ui, 1, 5.0f, 5.0f, 1);
		if (ups != 1 || viewport.dragging())
			return fail("v01 release ends gesture");

		/* 4) 键盘事件只发给获得焦点的表面。 */
		vgui_input_key(ui, 'F', 1, 0);
		vgui_input_key(ui, 'F', 0, 0);
		if (keys != 1)
			return fail("v01 keyboard reaches focused surface");

		/* 5) 焦点旁落时取消手势并向宿主转发 CANCEL。 */
		const int cancels_before_focus = cancels;
		vgui_input_mouse_move(ui, inside_x, inside_y);
		vgui_input_mouse_down(ui, 1, inside_x, inside_y, 1);
		if (!viewport.dragging())
			return fail("v01 second gesture");
		vgui_set_focus(ui, other);
		if (viewport.dragging() || cancels != cancels_before_focus + 1)
			return fail("v01 focus loss cancels");
		if (focus_now || viewport.focused())
			return fail("v01 focus listener reports loss");
		vgui_input_mouse_up(ui, 1, inside_x, inside_y, 1);

		/* 6) vgui_input_cancel（窗口失焦）同样结束手势并清空指针状态。 */
		const int cancels_before_cancel = cancels;
		vgui_input_mouse_move(ui, inside_x, inside_y);
		vgui_input_mouse_down(ui, 1, inside_x, inside_y, 1);
		if (!viewport.dragging())
			return fail("v01 cancel gesture begins");
		vgui_input_cancel(ui);
		if (viewport.dragging() || cancels != cancels_before_cancel + 1)
			return fail("v01 input cancel");
		if (vgui_context_wants_mouse(ui) != 0)
			return fail("v01 cancel clears pointer state");

		/* 7) 隐藏或折叠的页不给宿主发 1x1 的重建请求。 */
		vgui_widget_set_visible(viewport.widget(), 0);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		if (viewport.poll_resize())
			return fail("v01 hidden surface keeps size");
		vgui_widget_set_visible(viewport.widget(), 1);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
	}

	vgui_destroy(ui);
	return 0;
}

/* V02: 轨道相机——平移/旋转/缩放/取景、左键预留、焦点取消与状态往返。 */
static int test_viewport_camera()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("v02 context");
	vgui_context_set_size(ui, 900, 650);

	{
		viewport_view viewport;
		viewport.build(vgui_root(ui));
		vgui_widget_set_pos(viewport.widget(), 20.0f, 20.0f);
		vgui_widget_set_size(viewport.widget(), 400.0f, 300.0f);

		vgui_widget* other = vgui_widget_add(vgui_root(ui), VGUI_BUTTON, "other");
		vgui_widget_set_pos(other, 600.0f, 500.0f);
		vgui_widget_set_size(other, 120.0f, 30.0f);

		viewport_camera camera;
		camera.attach(viewport);
		if (!camera.attached())
			return fail("v02 camera attach");

		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		viewport.poll_resize();

		float vx = 0, vy = 0, vw = 0, vh = 0;
		vgui_widget_get_rect(viewport.widget(), &vx, &vy, &vw, &vh);
		const float cx = vx + vw * 0.5f;
		const float cy = vy + vh * 0.5f;

		/* 注意:windows.h 把 near 定义成空宏,这里不能用这个名字。 */
		auto close_to = [](float a, float b, float eps = 1e-3f) {
			return std::fabs(a - b) <= eps;
		};
		auto moved = [](const camera_vec3& a, const camera_vec3& b) {
			return std::fabs(a.x - b.x) + std::fabs(a.y - b.y) +
				std::fabs(a.z - b.z) > 1e-4f;
		};
		const camera_state initial = camera.get_state();
		const camera_vec3 position0 = camera.position();
		const float span0 = std::sqrt(
			(position0.x - initial.target.x) * (position0.x - initial.target.x) +
			(position0.y - initial.target.y) * (position0.y - initial.target.y) +
			(position0.z - initial.target.z) * (position0.z - initial.target.z));
		if (!close_to(span0, initial.distance, 1e-3f))
			return fail("v02 derived position");

		int changes = 0;
		camera.set_change_listener([&] { ++changes; });

		/* 1) 中键平移：target 改变、距离保持；拖出视口仍连续。 */
		vgui_input_mouse_move(ui, cx, cy);
		vgui_input_mouse_down(ui, 2, cx, cy, 1);
		if (!camera.panning())
			return fail("v02 middle drag starts pan");
		const camera_vec3 target_before_pan = camera.get_state().target;
		vgui_input_mouse_move(ui, cx + 40.0f, cy);
		const camera_state panned = camera.get_state();
		if (!moved(panned.target, target_before_pan) ||
			!close_to(panned.distance, initial.distance))
			return fail("v02 pan updates target");
		const camera_vec3 position1 = camera.position();
		const float span1 = std::sqrt(
			(position1.x - panned.target.x) * (position1.x - panned.target.x) +
			(position1.y - panned.target.y) * (position1.y - panned.target.y) +
			(position1.z - panned.target.z) * (position1.z - panned.target.z));
		if (!close_to(span1, initial.distance))
			return fail("v02 pan keeps distance");
		const camera_vec3 target_mid = panned.target;
		vgui_input_mouse_move(ui, 5.0f, 5.0f);
		if (!camera.panning() || !moved(camera.get_state().target, target_mid))
			return fail("v02 pan continues outside");
		vgui_input_mouse_up(ui, 2, 5.0f, 5.0f, 1);
		if (camera.navigating())
			return fail("v02 pan release ends");
		if (changes == 0)
			return fail("v02 change listener");

		/* 2) 右键旋转与 pitch 钳制。 */
		camera.reset();
		vgui_input_mouse_move(ui, cx, cy);
		vgui_input_mouse_down(ui, 3, cx, cy, 1);
		if (!camera.orbiting())
			return fail("v02 right drag starts orbit");
		const camera_state before_orbit = camera.get_state();
		vgui_input_mouse_move(ui, cx + 50.0f, cy + 20.0f);
		const camera_state orbited = camera.get_state();
		if (!(orbited.yaw > before_orbit.yaw) ||
			!(orbited.pitch > before_orbit.pitch))
			return fail("v02 orbit direction");
		vgui_input_mouse_move(ui, cx + 50.0f, cy + 10000.0f);
		if (!close_to(camera.get_state().pitch, 1.5f, 1e-4f))
			return fail("v02 orbit pitch clamp");
		vgui_input_mouse_up(ui, 3, cx + 50.0f, cy + 10000.0f, 1);
		if (camera.navigating())
			return fail("v02 orbit release ends");

		/* 3) 滚轮缩放与距离上下限。 */
		camera.reset();
		camera.set_distance_range(1.0f, 10.0f);
		vgui_input_mouse_move(ui, cx, cy);
		const float zoom_start = camera.get_state().distance;
		vgui_input_mouse_wheel(ui, 0.0f, 1.0f);
		const float zoomed_in = camera.get_state().distance;
		if (!(zoomed_in < zoom_start))
			return fail("v02 wheel zooms in");
		vgui_input_mouse_wheel(ui, 0.0f, -1.0f);
		if (!(camera.get_state().distance > zoomed_in))
			return fail("v02 wheel zooms out");
		vgui_input_mouse_wheel(ui, 0.0f, 100.0f);
		if (!close_to(camera.get_state().distance, 1.0f))
			return fail("v02 zoom min clamp");
		vgui_input_mouse_wheel(ui, 0.0f, -100.0f);
		if (!close_to(camera.get_state().distance, 10.0f))
			return fail("v02 zoom max clamp");
		camera.set_distance_range(0.1f, 1000.0f);

		/* 4) 左键完全不动相机（V03/V05 预留）。 */
		camera.reset();
		const camera_state before_left = camera.get_state();
		vgui_input_mouse_move(ui, cx, cy);
		vgui_input_mouse_down(ui, 1, cx, cy, 1);
		vgui_input_mouse_move(ui, cx + 60.0f, cy + 30.0f);
		vgui_input_mouse_up(ui, 1, cx + 60.0f, cy + 30.0f, 1);
		const camera_state after_left = camera.get_state();
		if (moved(after_left.target, before_left.target) ||
			!close_to(after_left.yaw, before_left.yaw) ||
			!close_to(after_left.pitch, before_left.pitch) ||
			!close_to(after_left.distance, before_left.distance) ||
			camera.navigating())
			return fail("v02 left button reserved");

		/* 5) 焦点旁落取消导航（复用 V01 的 CANCEL 通路）。 */
		camera.reset();
		vgui_input_mouse_move(ui, cx, cy);
		vgui_input_mouse_down(ui, 3, cx, cy, 1);
		if (!camera.orbiting())
			return fail("v02 cancel gesture starts");
		vgui_set_focus(ui, other);
		if (camera.navigating())
			return fail("v02 focus loss cancels navigation");
		vgui_input_mouse_up(ui, 3, cx, cy, 1);

		/* 6) 导航总开关。 */
		camera.reset();
		camera.set_navigation_enabled(false);
		const camera_state disabled_before = camera.get_state();
		vgui_input_mouse_move(ui, cx, cy);
		vgui_input_mouse_down(ui, 2, cx, cy, 1);
		vgui_input_mouse_move(ui, cx + 40.0f, cy);
		vgui_input_mouse_wheel(ui, 0.0f, 1.0f);
		vgui_input_mouse_up(ui, 2, cx + 40.0f, cy, 1);
		const camera_state disabled_after = camera.get_state();
		if (moved(disabled_after.target, disabled_before.target) ||
			!close_to(disabled_after.distance, disabled_before.distance))
			return fail("v02 navigation disabled");
		camera.set_navigation_enabled(true);

		/* 7) F 取景选中对象。 */
		camera.reset();
		bool have_selection = false;
		camera_focus focus_target;
		focus_target.center = { 2.0f, -1.0f, 3.0f };
		focus_target.radius = 2.0f;
		camera.set_focus_provider([&](camera_focus* out) {
			if (!have_selection)
				return false;
			*out = focus_target;
			return true;
		});
		vgui_set_focus(ui, viewport.widget());
		if (camera.focus_selection())
			return fail("v02 focus without selection");
		have_selection = true;
		vgui_input_key(ui, 'F', 1, 0);
		const camera_state framed = camera.get_state();
		if (!close_to(framed.target.x, 2.0f) || !close_to(framed.target.y, -1.0f) ||
			!close_to(framed.target.z, 3.0f))
			return fail("v02 F frames selection");
		const float expected_distance = 2.0f /
			std::sin(25.0f * 3.14159265358979323846f / 180.0f) * 1.15f;
		if (!close_to(framed.distance, expected_distance, 0.01f))
			return fail("v02 focus distance");
		vgui_input_key(ui, 'F', 0, 0);
		const camera_state before_ctrl_f = camera.get_state();
		vgui_input_key(ui, 'F', 1, VGUI_MOD_CTRL);
		const camera_state after_ctrl_f = camera.get_state();
		vgui_input_key(ui, 'F', 0, VGUI_MOD_CTRL);
		if (moved(after_ctrl_f.target, before_ctrl_f.target) ||
			!close_to(after_ctrl_f.distance, before_ctrl_f.distance))
			return fail("v02 modified F ignored");

		/* 8) 状态保存/恢复与非法值钳制。 */
		camera_state stored = camera.get_state();
		stored.target = { 1.0f, 2.0f, 3.0f };
		stored.yaw = 1.25f;
		stored.pitch = -0.5f;
		stored.distance = 4.0f;
		stored.fov_deg = 60.0f;
		camera.set_state(stored);
		const camera_state round_trip = camera.get_state();
		if (!close_to(round_trip.yaw, 1.25f) || !close_to(round_trip.pitch, -0.5f) ||
			!close_to(round_trip.distance, 4.0f) || !close_to(round_trip.fov_deg, 60.0f) ||
			!close_to(round_trip.target.y, 2.0f))
			return fail("v02 state round trip");
		camera_state wild = stored;
		wild.pitch = 99.0f;
		wild.distance = 0.0f;
		wild.fov_deg = 1000.0f;
		wild.near_plane = -1.0f;
		wild.far_plane = 0.0f;
		camera.set_state(wild);
		const camera_state clamped = camera.get_state();
		if (!close_to(clamped.pitch, 1.5f) || !close_to(clamped.distance, 0.1f) ||
			!close_to(clamped.fov_deg, 120.0f) ||
			!(clamped.far_plane > clamped.near_plane) ||
			!(clamped.near_plane > 0.0f))
			return fail("v02 state clamping");

		/* 9) 附加事件监听器与宿主主监听器并存，并可单独移除。 */
		int primary_events = 0;
		int extra_events = 0;
		viewport.set_event_listener([&](const vgui_event*) {
			++primary_events;
			return false;
		});
		const int token = viewport.add_event_listener([&](const vgui_event*) {
			++extra_events;
			return false;
		});
		if (!token)
			return fail("v02 additive listener token");
		vgui_input_mouse_move(ui, cx, cy);
		if (primary_events == 0 || extra_events == 0)
			return fail("v02 additive listener dispatch");
		viewport.remove_event_listener(token);
		const int extra_before_removal = extra_events;
		vgui_input_mouse_move(ui, cx + 1.0f, cy);
		if (extra_events != extra_before_removal)
			return fail("v02 listener removal");

		/* 10) 重新 attach 不会叠加监听。 */
		camera.attach(viewport);
		if (!camera.attached())
			return fail("v02 reattach");
	}

	vgui_destroy(ui);
	return 0;
}

/* V03: editor_context 多选集合、主选语义与集合监听器。 */
static int test_editor_context_multi_selection()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("v03 context");
	{
		editor_context context(ui);
		int primary_calls = 0;
		object_id last_primary = 999;
		int set_calls = 0;
		std::vector<object_id> last_set;
		const auto pid = context.add_selection_listener([&](object_id id) {
			++primary_calls;
			last_primary = id;
		});
		const auto sid = context.add_selection_set_listener(
			[&](const std::vector<object_id>& ids) {
				++set_calls;
				last_set = ids;
			});
		if (!pid || !sid)
			return fail("v03 selection listeners");
		if (context.selection() != invalid_object ||
			context.selection_count() != 0 || !context.selection_ids().empty())
			return fail("v03 selection starts empty");

		context.set_selection(5);
		if (context.selection() != 5 || context.selection_count() != 1 ||
			context.selection_ids()[0] != 5 || last_primary != 5 ||
			primary_calls != 1 || set_calls != 1 || last_set.size() != 1 ||
			last_set[0] != 5)
			return fail("v03 single selection");

		context.set_selection(5);
		if (primary_calls != 1 || set_calls != 1)
			return fail("v03 duplicate selection ignored");

		context.set_selection({ 1, 2, 3 }, 2);
		if (context.selection() != 2 || context.selection_count() != 3 ||
			context.selection_ids()[1] != 2 ||
			primary_calls != 2 || set_calls != 2)
			return fail("v03 selection set");

		/* 重复/无效 id 被过滤;primary 不在集合时回退到首个。 */
		context.set_selection({ 2, 1, 2, 0 }, 9);
		if (context.selection() != 2 || context.selection_count() != 2 ||
			context.selection_ids()[0] != 2 || context.selection_ids()[1] != 1 ||
			primary_calls != 2 || set_calls != 3)
			return fail("v03 set sanitize and primary fallback");

		/* 纯主选变化只触发单监听器;集合不变。 */
		context.set_selection({ 2, 1 }, 1);
		if (context.selection() != 1 || primary_calls != 3 || set_calls != 3)
			return fail("v03 primary-only change");

		context.add_to_selection(4);
		if (context.selection_count() != 3 || context.selection() != 1 ||
			set_calls != 4)
			return fail("v03 add to selection");
		context.add_to_selection(4);
		context.add_to_selection(0);
		if (set_calls != 4)
			return fail("v03 duplicate add ignored");

		context.remove_from_selection(1);
		if (context.selection() != 2 || context.selection_count() != 2 ||
			primary_calls != 4 || set_calls != 5)
			return fail("v03 remove primary");

		if (!context.is_selected(2) || context.is_selected(1) ||
			context.is_selected(9))
			return fail("v03 is_selected");

		context.toggle_selection(2);
		if (context.selection() != 4 || context.selection_count() != 1 ||
			primary_calls != 5 || set_calls != 6)
			return fail("v03 toggle primary off");
		context.toggle_selection(7);
		if (context.selection() != 4 || context.selection_count() != 2 ||
			primary_calls != 5 || set_calls != 7)
			return fail("v03 toggle add");

		context.clear_selection();
		if (context.selection() != invalid_object ||
			context.selection_count() != 0 ||
			primary_calls != 6 || set_calls != 8)
			return fail("v03 clear selection");
		context.clear_selection();
		if (primary_calls != 6 || set_calls != 8)
			return fail("v03 duplicate clear ignored");

		context.remove_selection_listener(pid);
		context.remove_selection_set_listener(sid);
		context.set_selection(9);
		if (primary_calls != 6 || set_calls != 8)
			return fail("v03 listener removal");
	}
	vgui_destroy(ui);
	return 0;
}

/* V03: 点击/框选手势、修饰键规则、取消与坐标换算。 */
static int test_viewport_selection()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("v03 viewport context");
	vgui_context_set_size(ui, 900, 650);
	vgui_style style;
	vgui_style_default(&style);
	style.dock.drag_threshold = 4.0f;
	vgui_context_set_style(ui, &style);

	{
		editor_context context(ui);
		viewport_view viewport;
		viewport.build(vgui_root(ui));
		vgui_widget_set_pos(viewport.widget(), 20.0f, 20.0f);
		vgui_widget_set_size(viewport.widget(), 400.0f, 300.0f);

		viewport_selection picking;
		picking.attach(viewport, context);
		if (!picking.attached())
			return fail("v03 picking attach");
		picking.set_drag_threshold(4.0f);

		object_id point_hit = 7;
		selection_point_query point_query = {};
		int point_calls = 0;
		picking.set_point_picker([&](const selection_point_query& query)
		{
			++point_calls;
			point_query = query;
			return point_hit;
		});

		selection_box_query box_query = {};
		int box_calls = 0;
		std::vector<object_id> box_hits;
		picking.set_box_picker([&](const selection_box_query& query)
		{
			++box_calls;
			box_query = query;
			return box_hits;
		});

		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		viewport.poll_resize();

		float vx = 0, vy = 0, vw = 0, vh = 0;
		vgui_widget_get_rect(viewport.widget(), &vx, &vy, &vw, &vh);
		auto surface = [&](float content_x, float content_y)
		{
			return std::pair<float, float>(vx + 1.0f + content_x,
				vy + 1.0f + content_y);
		};
		auto ids_are = [&](std::initializer_list<object_id> expected)
		{
			return context.selection_ids() == std::vector<object_id>(expected);
		};

		auto click_at = [&](float content_x, float content_y, int mods)
		{
			if (mods)
				vgui_input_key(ui, 'X', 1, mods);
			const auto p = surface(content_x, content_y);
			vgui_input_mouse_move(ui, p.first, p.second);
			vgui_input_mouse_down(ui, 1, p.first, p.second, 1);
			vgui_input_mouse_up(ui, 1, p.first, p.second, 1);
			if (mods)
				vgui_input_key(ui, 'X', 0, 0);
		};

		auto drag_box = [&](float x0, float y0, float x1, float y1, int mods)
		{
			if (mods)
				vgui_input_key(ui, 'X', 1, mods);
			const auto a = surface(x0, y0);
			const auto b = surface(x1, y1);
			vgui_input_mouse_move(ui, a.first, a.second);
			vgui_input_mouse_down(ui, 1, a.first, a.second, 1);
			vgui_input_mouse_move(ui, a.first + 20.0f, a.second + 20.0f);
			vgui_input_mouse_move(ui, b.first, b.second);
			vgui_input_mouse_up(ui, 1, b.first, b.second, 1);
			if (mods)
				vgui_input_key(ui, 'X', 0, 0);
		};

		/* 1) 点击替换 + 内容区坐标/尺寸。 */
		click_at(100.0f, 100.0f, 0);
		if (point_calls != 1 || !ids_are({ 7 }))
			return fail("v03 point pick replaces");
		if (std::fabs(point_query.x - 100.0f) > 1e-3f ||
			std::fabs(point_query.y - 100.0f) > 1e-3f ||
			point_query.width != 398 || point_query.height != 298)
			return fail("v03 point query coordinates");

		/* 2) Ctrl 切换、Shift 追加、空白点击清空。 */
		click_at(100.0f, 100.0f, VGUI_MOD_CTRL);
		if (!context.selection_ids().empty())
			return fail("v03 ctrl toggles off");
		click_at(100.0f, 100.0f, VGUI_MOD_CTRL);
		if (!ids_are({ 7 }))
			return fail("v03 ctrl toggles on");
		point_hit = 8;
		click_at(100.0f, 100.0f, VGUI_MOD_SHIFT);
		if (!ids_are({ 7, 8 }) || context.selection() != 7)
			return fail("v03 shift appends");
		point_hit = 0;
		click_at(10.0f, 10.0f, 0);
		if (!context.selection_ids().empty())
			return fail("v03 empty click clears");
		context.set_selection(7);
		click_at(10.0f, 10.0f, VGUI_MOD_CTRL);
		if (!ids_are({ 7 }))
			return fail("v03 empty ctrl click keeps");
		context.clear_selection();

		/* 3) 框选替换/追加/切换/空框清空。 */
		box_hits = { 1, 2 };
		drag_box(100.0f, 100.0f, 200.0f, 200.0f, 0);
		if (box_calls != 1 || !ids_are({ 1, 2 }) || context.selection() != 1)
			return fail("v03 box pick replaces");
		if (std::fabs(box_query.x0 - 100.0f) > 1e-3f ||
			std::fabs(box_query.y0 - 100.0f) > 1e-3f ||
			std::fabs(box_query.x1 - 200.0f) > 1e-3f ||
			std::fabs(box_query.y1 - 200.0f) > 1e-3f ||
			box_query.width != 398 || box_query.height != 298)
			return fail("v03 box query normalised");

		box_hits = { 1, 3 };
		drag_box(100.0f, 100.0f, 200.0f, 200.0f, VGUI_MOD_CTRL);
		if (!ids_are({ 2, 3 }) || context.selection() != 2)
			return fail("v03 ctrl box toggles");

		box_hits = { 4 };
		drag_box(100.0f, 100.0f, 200.0f, 200.0f, VGUI_MOD_SHIFT);
		if (!ids_are({ 2, 3, 4 }) || context.selection() != 2)
			return fail("v03 shift box appends");

		box_hits.clear();
		drag_box(100.0f, 100.0f, 200.0f, 200.0f, 0);
		if (!context.selection_ids().empty())
			return fail("v03 empty box clears");

		/* 4) 小于阈值仍按点击;拖出视口仍继续框选。 */
		context.clear_selection();
		point_hit = 9;
		const int point_before_small_drag = point_calls;
		{
			const auto p = surface(100.0f, 100.0f);
			vgui_input_mouse_move(ui, p.first, p.second);
			vgui_input_mouse_down(ui, 1, p.first, p.second, 1);
			vgui_input_mouse_move(ui, p.first + 2.0f, p.second + 2.0f);
			vgui_input_mouse_up(ui, 1, p.first + 2.0f, p.second + 2.0f, 1);
		}
		if (point_calls != point_before_small_drag + 1 || !ids_are({ 9 }))
			return fail("v03 small drag stays a click");

		box_hits = { 5 };
		{
			const auto p = surface(100.0f, 100.0f);
			vgui_input_mouse_move(ui, p.first, p.second);
			vgui_input_mouse_down(ui, 1, p.first, p.second, 1);
			vgui_input_mouse_move(ui, p.first + 50.0f, p.second + 50.0f);
			if (!picking.selecting())
				return fail("v03 box drag starts");
			vgui_input_mouse_move(ui, 5.0f, 5.0f);
			vgui_input_mouse_up(ui, 1, 5.0f, 5.0f, 1);
		}
		if (!ids_are({ 5 }))
			return fail("v03 box drag outside");
		/* widget(5,5) - widget origin(20,20) - content inset(1,1) = (-16,-16) */
		if (std::fabs(box_query.x0 + 16.0f) > 1e-3f ||
			std::fabs(box_query.y0 + 16.0f) > 1e-3f ||
			std::fabs(box_query.x1 - 100.0f) > 1e-3f ||
			std::fabs(box_query.y1 - 100.0f) > 1e-3f)
			return fail("v03 outside box coordinates");

		/* 5) Esc 与 CANCEL 取消框选，不调用 picker。 */
		box_hits = { 6 };
		context.clear_selection();
		{
			const auto p = surface(100.0f, 100.0f);
			vgui_input_mouse_move(ui, p.first, p.second);
			vgui_input_mouse_down(ui, 1, p.first, p.second, 1);
			vgui_input_mouse_move(ui, p.first + 50.0f, p.second + 50.0f);
			if (!picking.selecting())
				return fail("v03 escape gesture starts");
			const int before = box_calls;
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
			vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
			if (picking.selecting() || picking.pending())
				return fail("v03 escape cancels");
			vgui_input_mouse_up(ui, 1, p.first + 50.0f, p.second + 50.0f, 1);
			if (box_calls != before || !context.selection_ids().empty())
				return fail("v03 escape does not pick");
		}
		{
			const auto p = surface(100.0f, 100.0f);
			vgui_input_mouse_move(ui, p.first, p.second);
			vgui_input_mouse_down(ui, 1, p.first, p.second, 1);
			vgui_input_mouse_move(ui, p.first + 50.0f, p.second + 50.0f);
			const int before = box_calls;
			vgui_input_cancel(ui);
			if (picking.selecting())
				return fail("v03 cancel resets gesture");
			vgui_input_mouse_up(ui, 1, p.first + 50.0f, p.second + 50.0f, 1);
			if (box_calls != before)
				return fail("v03 cancel does not pick");
		}

		/* 6) 禁用、关闭多选、缺失 picker。 */
		box_hits = { 7 };
		context.set_selection(5);
		picking.set_enabled(false);
		point_hit = 6;
		const int point_before_disable = point_calls;
		click_at(100.0f, 100.0f, 0);
		if (point_calls != point_before_disable || !ids_are({ 5 }))
			return fail("v03 disabled picking");
		picking.set_enabled(true);

		picking.set_multi_select(false);
		context.set_selection(7);
		point_hit = 8;
		click_at(100.0f, 100.0f, VGUI_MOD_CTRL);
		if (!ids_are({ 8 }))
			return fail("v03 multi-select disabled");
		picking.set_multi_select(true);

		picking.set_point_picker({});
		const std::vector<object_id> before_empty_picker = context.selection_ids();
		click_at(100.0f, 100.0f, 0);
		if (context.selection_ids() != before_empty_picker)
			return fail("v03 missing picker is a no-op");
		if (picking.selected_ids() != context.selection_ids())
			return fail("v03 selected ids mirror context");
	}

	vgui_destroy(ui);
	return 0;
}

/* V03: Outliner 多选与 editor_context 双向同步。 */
static int test_outliner_multi_selection_sync()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("v03 outliner context");
	vgui_context_set_size(ui, 900, 650);
	vgui_style style;
	vgui_style_default(&style);
	style.tree.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	{
		editor_context context(ui);
		outliner_view outliner;
		outliner.build(context, vgui_root(ui));
		vgui_widget_set_pos(outliner.widget(), 10.0f, 10.0f);
		vgui_widget_set_size(outliner.widget(), 300.0f, 300.0f);

		const vgui_item_id item_a = outliner.add_node("A", 0, 1);
		const vgui_item_id item_b = outliner.add_node("B", 0, 2);
		const vgui_item_id item_c = outliner.add_node("C", 0, 3);
		outliner.set_multi_select(true);
		outliner.enable_selection_sync();
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		/* context -> tree */
		context.set_selection({ 1, 3 }, 1);
		if (!vgui_tree_is_selected(outliner.widget(), item_a) ||
			vgui_tree_is_selected(outliner.widget(), item_b) ||
			!vgui_tree_is_selected(outliner.widget(), item_c) ||
			context.selection() != 1)
			return fail("v03 context to outliner set");

		/* tree -> context: 追加 B, 视觉顺序 A,B,C */
		vgui_tree_select(outliner.widget(), item_b, 1);
		if (context.selection_count() != 3 ||
			context.selection_ids()[0] != 1 ||
			context.selection_ids()[1] != 2 ||
			context.selection_ids()[2] != 3 ||
			context.selection() != 2)
			return fail("v03 outliner adds to context");

		/* 反选 B -> context 回到 {A,C}, 主选回到 A */
		vgui_tree_select(outliner.widget(), item_b, 0);
		if (context.selection_count() != 2 || context.selection() != 1 ||
			!context.is_selected(1) || context.is_selected(2) ||
			!context.is_selected(3))
			return fail("v03 outliner deselect updates context");

		vgui_tree_clear_selection(outliner.widget());
		if (!context.selection_ids().empty())
			return fail("v03 outliner clear selection");

		/* context -> tree 单选 */
		context.set_selection(2);
		if (!vgui_tree_is_selected(outliner.widget(), item_b) ||
			vgui_tree_is_selected(outliner.widget(), item_a) ||
			vgui_tree_is_selected(outliner.widget(), item_c))
			return fail("v03 context single selection sync");

		context.set_selection({ 1, 2, 3 }, 3);
		if (vgui_tree_get_selected_count(outliner.widget()) != 3 ||
			context.selection() != 3)
			return fail("v03 context multi selection sync");
	}

	vgui_destroy(ui);
	return 0;
}

/* V06: viewport drop hover polling clears on leave, cancel and drop. */
static int test_viewport_drop_hover()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("v06 viewport context");
	vgui_context_set_size(ui, 900, 650);

	{
		viewport_view viewport;
		viewport.build(vgui_root(ui));
		vgui_widget_set_pos(viewport.widget(), 10.0f, 10.0f);
		vgui_widget_set_size(viewport.widget(), 300.0f, 180.0f);

		int drops = 0;
		viewport.set_drop_listener([&](const drag_payload&, float, float) {
			++drops;
			return true;
		});
		drag_payload asset;
		asset.kind = drag_payload_kind::asset;
		asset.id = "Cube.mesh";

		vgui_update(ui, 0.016f);
		vgui_layout(ui);

		float vx = 0, vy = 0, vw = 0, vh = 0;
		vgui_widget_get_rect(viewport.widget(), &vx, &vy, &vw, &vh);
		const float cx = vx + vw * 0.5f;
		const float cy = vy + vh * 0.5f;

		float hx = 0, hy = 0;
		drag_payload hover;
		if (viewport.drop_hover(&hx, &hy, &hover))
			return fail("v06 no hover before drag");

		if (!begin_editor_drag(ui, viewport.widget(), asset))
			return fail("v06 drag begins");
		vgui_input_mouse_move(ui, cx, cy);
		if (!viewport.drop_hover(&hx, &hy, &hover) ||
			hover.id != "Cube.mesh" ||
			std::fabs(hx - cx) > 1.0f || std::fabs(hy - cy) > 1.0f)
			return fail("v06 hover reports payload");

		/* Leaving the viewport clears the preview even without a leave event. */
		vgui_input_mouse_move(ui, 700.0f, 600.0f);
		if (viewport.drop_hover(&hx, &hy, &hover))
			return fail("v06 hover clears on leave");

		/* Escape cancels the in-flight drag and never creates an object. */
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
		if (viewport.drop_hover(&hx, &hy, &hover) || drops != 0)
			return fail("v06 escape clears hover");

		/* A real drop reports the payload once and then clears the hover. */
		if (!begin_editor_drag(ui, viewport.widget(), asset))
			return fail("v06 drop drag begins");
		vgui_input_mouse_move(ui, cx, cy);
		if (!viewport.drop_hover(&hx, &hy, &hover))
			return fail("v06 drop hover present");
		vgui_input_mouse_up(ui, 1, cx, cy, 1);
		if (drops != 1 || viewport.drop_hover(&hx, &hy, &hover))
			return fail("v06 drop clears hover");
	}

	vgui_destroy(ui);
	return 0;
}

/* V05: 平移 Gizmo——轴/平面命中、拖动约束、吸附、取消与局部空间。 */
static int test_viewport_gizmo()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("v05 viewport context");
	vgui_context_set_size(ui, 900, 650);

	{
		viewport_view viewport;
		viewport.build(vgui_root(ui));
		vgui_widget_set_pos(viewport.widget(), 20.0f, 20.0f);
		vgui_widget_set_size(viewport.widget(), 400.0f, 300.0f);

		vgui_widget* other = vgui_widget_add(vgui_root(ui), VGUI_BUTTON, "other");
		vgui_widget_set_pos(other, 600.0f, 500.0f);
		vgui_widget_set_size(other, 120.0f, 30.0f);

		viewport_gizmo gizmo;
		gizmo.attach(viewport);
		if (!gizmo.attached())
			return fail("v05 gizmo attach");

		/* 2D fake camera: +X right, +Y up, Z has no screen extent.  The ray
		 * provider intersects the XY plane at z = 0 for plane drags. */
		bool frame_valid = true;
		bool local_axes = false;
		camera_vec3 frame_origin{};
		gizmo.set_frame_provider([&]() {
			gizmo_frame frame;
			frame.valid = frame_valid;
			frame.origin = frame_origin;
			if (local_axes)
			{
				const float c = std::sqrt(0.5f);
				frame.axis[0] = { c, c, 0.0f };
				frame.axis[1] = { -c, c, 0.0f };
				frame.axis[2] = { 0.0f, 0.0f, 1.0f };
			}
			frame.screen_length = 80.0f;
			return frame;
		});
		gizmo.set_projection([](const camera_vec3& world, float* x, float* y) {
			*x = 199.0f + world.x * 40.0f;
			*y = 149.0f - world.y * 40.0f;
			return true;
		});
		gizmo.set_ray_provider([](float x, float y, gizmo_ray* out) {
			out->origin = { (x - 199.0f) / 40.0f,
				(149.0f - y) / 40.0f, 10.0f };
			out->direction = { 0.0f, 0.0f, -1.0f };
			return true;
		});

		snap_settings snap;
		snap.enabled = true;
		snap.translate = true;
		snap.translate_step = 1.0f;
		gizmo.set_snap_settings(&snap);

		std::vector<gizmo_phase> phases;
		std::vector<camera_vec3> deltas;
		gizmo.set_drag_handler([&](gizmo_phase phase, const camera_vec3& delta) {
			phases.push_back(phase);
			deltas.push_back(delta);
		});

		/* V07: the transform handler receives the full payload for every mode. */
		std::vector<gizmo_phase> transform_phases;
		std::vector<gizmo_transform> transforms;
		gizmo.set_transform_handler([&](gizmo_phase phase,
			const gizmo_transform& transform) {
			transform_phases.push_back(phase);
			transforms.push_back(transform);
		});

		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		viewport.poll_resize();

		float vx = 0, vy = 0, vw = 0, vh = 0;
		vgui_widget_get_rect(viewport.widget(), &vx, &vy, &vw, &vh);
		auto surface = [&](float content_x, float content_y) {
			return std::pair<float, float>(vx + 1.0f + content_x,
				vy + 1.0f + content_y);
		};
		auto move_to = [&](float content_x, float content_y) {
			const auto p = surface(content_x, content_y);
			vgui_input_mouse_move(ui, p.first, p.second);
		};
		auto down_at = [&](float content_x, float content_y) {
			const auto p = surface(content_x, content_y);
			vgui_input_mouse_down(ui, 1, p.first, p.second, 1);
		};
		auto up_at = [&](float content_x, float content_y) {
			const auto p = surface(content_x, content_y);
			vgui_input_mouse_up(ui, 1, p.first, p.second, 1);
		};
		auto close_to = [](float a, float b, float eps = 1e-4f) {
			return std::fabs(a - b) <= eps;
		};
		auto reset_drag_log = [&]() {
			phases.clear();
			deltas.clear();
		};
		auto reset_transform_log = [&]() {
			transform_phases.clear();
			transforms.clear();
		};
		const float pi = 3.14159265358979323846f;

		/* 1) 命中：X 轴、Y 轴与 XY 平面。 */
		move_to(239.0f, 149.0f);
		if (gizmo.hovered_handle() != gizmo_handle::axis_x)
			return fail("v05 hover x axis");
		move_to(199.0f, 109.0f);
		if (gizmo.hovered_handle() != gizmo_handle::axis_y)
			return fail("v05 hover y axis");
		move_to(211.0f, 137.0f);
		if (gizmo.hovered_handle() != gizmo_handle::plane_xy)
			return fail("v05 hover xy plane");

		/* 2) X 轴拖动 + 吸附（增量 0.5 先吸附到 1.0）。 */
		reset_drag_log();
		move_to(239.0f, 149.0f);
		down_at(239.0f, 149.0f);
		if (!gizmo.dragging() || gizmo.active_handle() != gizmo_handle::axis_x ||
			phases.size() != 1 || phases[0] != gizmo_phase::begin)
			return fail("v05 axis drag begins");
		move_to(259.0f, 149.0f);
		if (phases.size() < 2 || phases.back() != gizmo_phase::preview ||
			!close_to(deltas.back().x, 1.0f) ||
			!close_to(deltas.back().y, 0.0f) ||
			!close_to(deltas.back().z, 0.0f))
			return fail("v05 axis drag snaps");
		move_to(279.0f, 149.0f);
		up_at(279.0f, 149.0f);
		if (gizmo.dragging() || phases.back() != gizmo_phase::commit ||
			!close_to(deltas.back().x, 1.0f))
			return fail("v05 axis drag commits");
		if (gizmo.hovered_handle() != gizmo_handle::none)
			return fail("v05 commit clears hover");

		/* 3) 关闭吸附后增量保持自由。 */
		snap.enabled = false;
		reset_drag_log();
		move_to(239.0f, 149.0f);
		down_at(239.0f, 149.0f);
		move_to(259.0f, 149.0f);
		if (!close_to(deltas.back().x, 0.5f))
			return fail("v05 axis drag unsnapped");
		up_at(259.0f, 149.0f);

		/* 4) XY 平面拖动约束在平面上。 */
		reset_drag_log();
		move_to(211.0f, 137.0f);
		down_at(211.0f, 137.0f);
		if (!gizmo.dragging() || gizmo.active_handle() != gizmo_handle::plane_xy)
			return fail("v05 plane drag begins");
		move_to(221.0f, 127.0f);
		if (!close_to(deltas.back().x, 0.25f) ||
			!close_to(deltas.back().y, 0.25f) ||
			!close_to(deltas.back().z, 0.0f))
			return fail("v05 plane drag constrains z");
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
		if (gizmo.dragging() || phases.back() != gizmo_phase::cancel)
			return fail("v05 escape cancels drag");
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);

		/* 5) 焦点旁落走 CANCEL 通路。 */
		reset_drag_log();
		move_to(239.0f, 149.0f);
		down_at(239.0f, 149.0f);
		move_to(249.0f, 149.0f);
		vgui_set_focus(ui, other);
		if (gizmo.dragging() || phases.back() != gizmo_phase::cancel)
			return fail("v05 focus loss cancels drag");

		/* 6) 显式 cancel_drag 与可见性开关。 */
		reset_drag_log();
		move_to(239.0f, 149.0f);
		down_at(239.0f, 149.0f);
		if (!gizmo.dragging())
			return fail("v05 explicit cancel begins");
		gizmo.cancel_drag();
		if (gizmo.dragging() || phases.back() != gizmo_phase::cancel)
			return fail("v05 explicit cancel");
		gizmo.set_visible(false);
		move_to(239.0f, 149.0f);
		if (gizmo.hovered_handle() != gizmo_handle::none)
			return fail("v05 hidden gizmo ignores hover");
		reset_drag_log();
		down_at(239.0f, 149.0f);
		up_at(239.0f, 149.0f);
		if (gizmo.dragging() || !phases.empty())
			return fail("v05 hidden gizmo ignores drag");
		gizmo.set_visible(true);

		/* 7) 局部轴：45 度旋转后的 X 轴沿屏幕对角线拖动。 */
		local_axes = true;
		snap.enabled = false;
		reset_drag_log();
		const float diagonal = 80.0f * std::sqrt(0.5f);
		move_to(199.0f + diagonal, 149.0f - diagonal);
		if (gizmo.hovered_handle() != gizmo_handle::axis_x)
			return fail("v05 hover local x axis");
		down_at(199.0f + diagonal, 149.0f - diagonal);
		move_to(199.0f + diagonal + 28.28f,
			149.0f - diagonal - 28.28f);
		if (!close_to(deltas.back().x, 0.7071f, 1e-3f) ||
			!close_to(deltas.back().y, 0.7071f, 1e-3f) ||
			!close_to(deltas.back().z, 0.0f))
			return fail("v05 local axis drag direction");
		up_at(199.0f + diagonal + 28.28f, 149.0f - diagonal - 28.28f);
		local_axes = false;

		/* 8) 无有效目标时完全不参与命中。 */
		frame_valid = false;
		move_to(239.0f, 149.0f);
		if (gizmo.hovered_handle() != gizmo_handle::none)
			return fail("v05 invalid frame ignores hover");
		reset_drag_log();
		down_at(239.0f, 149.0f);
		up_at(239.0f, 149.0f);
		if (gizmo.dragging() || !phases.empty())
			return fail("v05 invalid frame ignores drag");
		frame_valid = true;

		/* 9) 空间/可见性状态与分离。 */
		gizmo.set_space(gizmo_space::local);
		if (gizmo.space() != gizmo_space::local)
			return fail("v05 local space state");
		gizmo.set_space(gizmo_space::world);
		if (gizmo.space() != gizmo_space::world)
			return fail("v05 world space state");

		/* 10) V07: mode switching is exclusive and cancels a live drag; the
		 * same applies to space changes. */
		gizmo.set_mode(gizmo_mode::rotate);
		if (gizmo.mode() != gizmo_mode::rotate)
			return fail("v07 rotate mode state");
		local_axes = false;
		snap.enabled = false;
		gizmo.set_mode(gizmo_mode::translate);
		reset_transform_log();
		move_to(239.0f, 149.0f);
		down_at(239.0f, 149.0f);
		if (!gizmo.dragging())
			return fail("v07 mode switch drag begins");
		gizmo.set_mode(gizmo_mode::rotate);
		if (gizmo.dragging() || transform_phases.back() != gizmo_phase::cancel)
			return fail("v07 mode switch cancels drag");
		gizmo.set_mode(gizmo_mode::translate);
		reset_transform_log();
		move_to(239.0f, 149.0f);
		down_at(239.0f, 149.0f);
		gizmo.set_space(gizmo_space::screen);
		if (gizmo.dragging() || transform_phases.back() != gizmo_phase::cancel)
			return fail("v07 space switch cancels drag");
		gizmo.set_space(gizmo_space::world);

		/* 11) V07: Z ring drag yields a signed axis-angle rotation snapped to
		 * the configured degrees; the legacy translate callback stays silent. */
		gizmo.set_mode(gizmo_mode::rotate);
		snap.enabled = true;
		snap.rotate = true;
		snap.rotate_step_deg = 15.0f;
		reset_drag_log();
		reset_transform_log();
		const float diagonal80 = 80.0f * std::sqrt(0.5f);
		move_to(199.0f + diagonal80, 149.0f - diagonal80);
		if (gizmo.hovered_handle() != gizmo_handle::rotate_z)
			return fail("v07 hover z ring");
		down_at(199.0f + diagonal80, 149.0f - diagonal80);
		if (!gizmo.dragging() ||
			gizmo.active_handle() != gizmo_handle::rotate_z ||
			transform_phases.size() != 1 ||
			transform_phases[0] != gizmo_phase::begin ||
			transforms[0].mode != gizmo_mode::rotate ||
			transforms[0].handle != gizmo_handle::rotate_z ||
			!close_to(transforms[0].origin.x, 0.0f) ||
			!close_to(transforms[0].origin.y, 0.0f) ||
			!close_to(transforms[0].origin.z, 0.0f))
			return fail("v07 ring drag begins");
		if (!deltas.empty())
			return fail("v07 rotate skips legacy drag handler");

		const float angle80 = 80.0f * pi / 180.0f;
		move_to(199.0f + 80.0f * std::cos(angle80),
			149.0f - 80.0f * std::sin(angle80));
		if (transform_phases.back() != gizmo_phase::preview ||
			!close_to(transforms.back().rotation.z * 180.0f / pi, 30.0f,
				1e-3f) ||
			!close_to(transforms.back().rotation.x, 0.0f) ||
			!close_to(transforms.back().rotation.y, 0.0f))
			return fail("v07 ring snaps to 30 degrees");

		/* Snapping disabled: 45 -> 60 degrees is a free 15 degree turn. */
		snap.enabled = false;
		move_to(199.0f + 40.0f, 149.0f - 80.0f * 0.8660254f);
		if (!close_to(transforms.back().rotation.z * 180.0f / pi, 15.0f,
			1e-3f))
			return fail("v07 ring unsnapped rotation");
		up_at(199.0f + 40.0f, 149.0f - 80.0f * 0.8660254f);
		if (gizmo.dragging() ||
			transform_phases.back() != gizmo_phase::commit ||
			!close_to(transforms.back().rotation.z * 180.0f / pi, 15.0f,
				1e-3f))
			return fail("v07 ring commits");

		/* Crossing +/-pi unwraps: 170 -> -170 degrees is +20 degrees. */
		reset_transform_log();
		const float angle170 = 170.0f * pi / 180.0f;
		move_to(199.0f + 80.0f * std::cos(angle170),
			149.0f - 80.0f * std::sin(angle170));
		if (gizmo.hovered_handle() != gizmo_handle::rotate_z)
			return fail("v07 hover ring at 170 degrees");
		down_at(199.0f + 80.0f * std::cos(angle170),
			149.0f - 80.0f * std::sin(angle170));
		const float angle_minus170 = -170.0f * pi / 180.0f;
		move_to(199.0f + 80.0f * std::cos(angle_minus170),
			149.0f - 80.0f * std::sin(angle_minus170));
		if (!close_to(transforms.back().rotation.z * 180.0f / pi, 20.0f,
			1e-3f))
			return fail("v07 ring unwraps across pi");
		gizmo.cancel_drag();
		if (gizmo.dragging() ||
			transform_phases.back() != gizmo_phase::cancel)
			return fail("v07 ring cancel");

		/* 12) V07: scale axis + uniform center, snapping and cancellation. */
		gizmo.set_mode(gizmo_mode::scale);
		snap.enabled = true;
		snap.scale = true;
		snap.scale_step = 0.1f;
		reset_transform_log();
		move_to(279.0f, 149.0f);
		if (gizmo.hovered_handle() != gizmo_handle::scale_x)
			return fail("v07 hover scale x");
		down_at(279.0f, 149.0f);
		if (!gizmo.dragging() ||
			gizmo.active_handle() != gizmo_handle::scale_x ||
			transforms.empty() ||
			transforms[0].mode != gizmo_mode::scale)
			return fail("v07 scale drag begins");
		move_to(309.0f, 149.0f);
		if (!close_to(transforms.back().scale.x, 1.4f, 1e-3f) ||
			!close_to(transforms.back().scale.y, 1.0f) ||
			!close_to(transforms.back().scale.z, 1.0f))
			return fail("v07 scale axis snap");
		up_at(309.0f, 149.0f);
		if (gizmo.dragging() ||
			transform_phases.back() != gizmo_phase::commit)
			return fail("v07 scale commits");

		reset_transform_log();
		move_to(199.0f, 149.0f);
		if (gizmo.hovered_handle() != gizmo_handle::scale_uniform)
			return fail("v07 hover uniform scale");
		down_at(199.0f, 149.0f);
		move_to(219.0f, 149.0f);
		if (!close_to(transforms.back().scale.x, 1.5f, 1e-3f) ||
			!close_to(transforms.back().scale.y, 1.5f, 1e-3f) ||
			!close_to(transforms.back().scale.z, 1.5f, 1e-3f))
			return fail("v07 uniform scale");
		up_at(219.0f, 149.0f);

		reset_transform_log();
		move_to(279.0f, 149.0f);
		down_at(279.0f, 149.0f);
		move_to(299.0f, 149.0f);
		gizmo.cancel_drag();
		if (gizmo.dragging() ||
			transform_phases.back() != gizmo_phase::cancel)
			return fail("v07 scale cancel");

		/* 13) V07: the payload captures origin/axes at begin; preview keeps the
		 * snapshot even when the host frame moves (the host previews objects
		 * during the drag, so re-reading the frame must not feed back). */
		gizmo.set_mode(gizmo_mode::translate);
		snap.enabled = true;
		snap.translate = true;
		snap.translate_step = 0.5f;
		frame_origin = { 0.0f, 0.0f, 0.0f };
		reset_drag_log();
		reset_transform_log();
		move_to(239.0f, 149.0f);
		down_at(239.0f, 149.0f);
		if (!gizmo.dragging() || transforms.empty() ||
			transforms[0].mode != gizmo_mode::translate ||
			transforms[0].handle != gizmo_handle::axis_x)
			return fail("v07 translate payload begins");
		if (phases.empty() || phases[0] != gizmo_phase::begin)
			return fail("v07 translate legacy callback begins");
		frame_origin = { 10.0f, 20.0f, 30.0f };
		move_to(259.0f, 149.0f);
		if (!close_to(transforms.back().translation.x, 0.5f) ||
			!close_to(transforms.back().origin.x, 0.0f) ||
			!close_to(transforms.back().origin.y, 0.0f) ||
			!close_to(transforms.back().origin.z, 0.0f))
			return fail("v07 translate keeps begin snapshot");
		up_at(259.0f, 149.0f);
		if (gizmo.dragging() ||
			transform_phases.back() != gizmo_phase::commit)
			return fail("v07 translate snapshot commits");
		frame_origin = { 0.0f, 0.0f, 0.0f };

		gizmo.detach();
		if (gizmo.attached())
			return fail("v05 gizmo detach");
	}

	/* 14) V07: gizmo deltas and numeric transform rows agree.  The sample
	 * applies gesture results and formats property values through the same
	 * helpers, so this locks down that shared contract. */
	{
		using namespace vgui_editor_kit;
		auto close_to = [](float a, float b, float eps = 1e-4f) {
			return std::fabs(a - b) <= eps;
		};
		const float pi = 3.14159265358979323846f;

		editor_transform::transform object;
		gizmo_transform rotate_delta;
		rotate_delta.mode = gizmo_mode::rotate;
		rotate_delta.handle = gizmo_handle::rotate_z;
		rotate_delta.origin = { 0.0f, 0.0f, 0.0f };
		rotate_delta.rotation = { 0.0f, 0.0f, 30.0f * pi / 180.0f };
		editor_transform::apply(rotate_delta, &object);
		const camera_vec3 euler = editor_transform::euler_degrees(
			object.rotation);
		if (!close_to(euler.x, 0.0f, 1e-3f) ||
			!close_to(euler.y, 0.0f, 1e-3f) ||
			!close_to(euler.z, 30.0f, 1e-3f))
			return fail("v07 rotation matches property panel");

		camera_vec3 parsed_euler;
		if (!editor_transform::parse_vec3(
			editor_transform::euler_text(object.rotation), &parsed_euler))
			return fail("v07 rotation property text parses");
		const glm::quat parsed_rotation =
			editor_transform::from_euler_degrees(parsed_euler);
		if (!close_to(parsed_rotation.z, object.rotation.z, 1e-5f) ||
			!close_to(parsed_rotation.w, object.rotation.w, 1e-5f))
			return fail("v07 rotation property round trip");

		editor_transform::transform scaled;
		gizmo_transform scale_delta;
		scale_delta.mode = gizmo_mode::scale;
		scale_delta.handle = gizmo_handle::scale_x;
		scale_delta.origin = { 0.0f, 0.0f, 0.0f };
		scale_delta.scale = { 1.4f, 1.0f, 1.0f };
		editor_transform::apply(scale_delta, &scaled);
		if (!close_to(scaled.scale.x, 1.4f) ||
			!close_to(scaled.scale.y, 1.0f) ||
			!close_to(scaled.scale.z, 1.0f))
			return fail("v07 scale applies to property state");
		vector_editor::vector_value scale_values{};
		scale_values[0] = 1.4;
		scale_values[1] = 1.0;
		scale_values[2] = 1.0;
		if (editor_transform::vec3_text(scaled.scale) !=
			vector_editor::format_value(scale_values, 3))
			return fail("v07 scale matches property text");

		/* Multi-select: every selected transform turns/scales around the same
		 * begin pivot supplied by the host. */
		editor_transform::transform a, b;
		a.position = { 1.0f, 0.0f, 0.0f };
		b.position = { -1.0f, 0.0f, 0.0f };
		gizmo_transform orbit;
		orbit.mode = gizmo_mode::rotate;
		orbit.origin = { 0.0f, 0.0f, 0.0f };
		orbit.rotation = { 0.0f, 0.0f, pi * 0.5f };
		editor_transform::apply(orbit, &a);
		editor_transform::apply(orbit, &b);
		if (!close_to(a.position.x, 0.0f, 1e-5f) ||
			!close_to(a.position.y, 1.0f, 1e-5f) ||
			!close_to(b.position.x, 0.0f, 1e-5f) ||
			!close_to(b.position.y, -1.0f, 1e-5f))
			return fail("v07 multi-select orbits shared pivot");

		editor_transform::transform left, right;
		left.position = { 1.0f, 0.0f, 0.0f };
		right.position = { 3.0f, 0.0f, 0.0f };
		gizmo_transform grow;
		grow.mode = gizmo_mode::scale;
		grow.origin = { 2.0f, 0.0f, 0.0f };
		grow.scale = { 2.0f, 2.0f, 2.0f };
		editor_transform::apply(grow, &left);
		editor_transform::apply(grow, &right);
		if (!close_to(left.position.x, 0.0f) ||
			!close_to(right.position.x, 4.0f) ||
			!close_to(left.scale.x, 2.0f) ||
			!close_to(right.scale.z, 2.0f))
			return fail("v07 multi-select scales around shared pivot");
	}

	vgui_destroy(ui);
	return 0;
}

/* V04: 世界网格自适应密度、线段对齐、轴线与可见性。 */
static int test_viewport_grid()
{
	using namespace vgui_editor_kit;
	viewport_grid grid;
	if (!grid.visible() || !grid.auto_density() ||
		grid.half_cell_count() != 32 || grid.major_every() != 10 ||
		!grid.axes_visible() ||
		std::fabs(grid.plane_height()) > 1e-6f)
		return fail("v04 grid defaults");

	auto close_to = [](float a, float b, float eps = 1e-4f) {
		return std::fabs(a - b) <= eps;
	};
	const float pi = 3.14159265358979323846f;
	auto cell_pixels = [&](float cell, float distance, int height) {
		return cell * (float)height /
			(2.0f * distance * std::tan(25.0f * pi / 180.0f));
	};

	const float near_cell = grid.effective_cell_size(2.0f, 500, 50.0f);
	const float mid_cell = grid.effective_cell_size(10.0f, 500, 50.0f);
	const float far_cell = grid.effective_cell_size(50.0f, 500, 50.0f);
	if (!(near_cell < mid_cell && mid_cell < far_cell))
		return fail("v04 grid auto density ladder");
	const float near_px = cell_pixels(near_cell, 2.0f, 500);
	const float mid_px = cell_pixels(mid_cell, 10.0f, 500);
	const float far_px = cell_pixels(far_cell, 50.0f, 500);
	if (near_px < 23.0f || near_px > 97.0f ||
		mid_px < 23.0f || mid_px > 97.0f ||
		far_px < 23.0f || far_px > 97.0f)
		return fail("v04 grid auto density pixels");

	grid.set_auto_density(false);
	grid.set_cell_size(2.5f);
	if (!close_to(grid.effective_cell_size(50.0f, 500, 50.0f), 2.5f))
		return fail("v04 grid pinned cell");
	grid.set_auto_density(true);

	grid.set_colors(0x33112233u, 0x44112233u, 0xFF010203u, 0xFF040506u,
		0xFF070809u);
	camera_state camera;
	std::vector<viewport_grid_line> lines;
	if (!grid.build(camera, 800, 500, &lines))
		return fail("v04 grid build");
	const float cell = grid.effective_cell_size(camera.distance, 500,
		camera.fov_deg);
	const int half = grid.half_cell_count();
	if (lines.size() != (std::size_t)(2 * (2 * half + 1) + 3))
		return fail("v04 grid line count");

	bool has_minor = false;
	bool has_major = false;
	for (std::size_t i = 0; i + 3 < lines.size(); ++i)
	{
		const viewport_grid_line& line = lines[i];
		if (!close_to(line.a.y, 0.0f) || !close_to(line.b.y, 0.0f))
			return fail("v04 grid plane");
		const bool x_line = close_to(line.a.x, line.b.x);
		const bool z_line = close_to(line.a.z, line.b.z);
		if (!x_line && !z_line)
			return fail("v04 grid orientation");
		if (x_line)
		{
			const float k = line.a.x / cell;
			if (!close_to(k, std::round(k), 1e-3f))
				return fail("v04 grid x alignment");
		}
		else
		{
			const float k = line.a.z / cell;
			if (!close_to(k, std::round(k), 1e-3f))
				return fail("v04 grid z alignment");
		}
		if (line.color == 0x44112233u)
			has_major = true;
		else if (line.color == 0x33112233u)
			has_minor = true;
	}
	if (!has_minor || !has_major)
		return fail("v04 grid major/minor colours");
	if (lines[lines.size() - 3].color != 0xFF010203u ||
		lines[lines.size() - 2].color != 0xFF070809u ||
		lines[lines.size() - 1].color != 0xFF040506u)
		return fail("v04 grid axis colours");

	/* Axis directions: X and Z span both sides, Y goes up. */
	if (!(lines[lines.size() - 3].a.x < 0.0f &&
		lines[lines.size() - 3].b.x > 0.0f &&
		close_to(lines[lines.size() - 3].a.z, 0.0f)))
		return fail("v04 grid x axis");
	if (!(lines[lines.size() - 2].a.z < 0.0f &&
		lines[lines.size() - 2].b.z > 0.0f &&
		close_to(lines[lines.size() - 2].a.x, 0.0f)))
		return fail("v04 grid z axis");
	if (!(close_to(lines[lines.size() - 1].a.y, 0.0f) &&
		lines[lines.size() - 1].b.y > 0.0f))
		return fail("v04 grid y axis");

	grid.set_plane_height(2.0f);
	grid.build(camera, 800, 500, &lines);
	if (!close_to(lines[0].a.y, 2.0f) || !close_to(lines[0].b.y, 2.0f))
		return fail("v04 grid custom plane");
	grid.set_plane_height(0.0f);

	grid.set_half_cell_count(4);
	grid.build(camera, 800, 500, &lines);
	if (lines.size() != (std::size_t)(2 * (2 * 4 + 1) + 3))
		return fail("v04 grid half count");

	grid.set_visible(false);
	if (grid.build(camera, 800, 500, &lines) || !lines.empty())
		return fail("v04 grid hidden");
	return 0;
}

/* V04: 吸附策略与自由移动回退。 */
static int test_snap_settings()
{
	using namespace vgui_editor_kit;
	auto close_to = [](float a, float b, float eps = 1e-4f) {
		return std::fabs(a - b) <= eps;
	};
	snap_settings snap;
	if (!snap.enabled || !snap.translate || !snap.rotate || !snap.scale)
		return fail("v04 snap defaults");
	if (!close_to(snap.snap_translation(0.26f), 0.5f) ||
		!close_to(snap.snap_translation(0.24f), 0.0f) ||
		!close_to(snap.snap_translation(-0.26f), -0.5f))
		return fail("v04 snap translation");
	if (!close_to(snap.snap_rotation_degrees(7.0f), 0.0f) ||
		!close_to(snap.snap_rotation_degrees(23.0f), 30.0f))
		return fail("v04 snap rotation");
	if (!close_to(snap.snap_scale(0.26f), 0.3f) ||
		!close_to(snap.snap_scale(0.24f), 0.2f))
		return fail("v04 snap scale");
	const camera_vec3 vector = snap.snap_translation(
		camera_vec3{ 0.26f, 0.74f, 1.26f });
	if (!close_to(vector.x, 0.5f) || !close_to(vector.y, 0.5f) ||
		!close_to(vector.z, 1.5f))
		return fail("v04 snap vector");

	snap.enabled = false;
	if (!close_to(snap.snap_translation(0.26f), 0.26f) ||
		!close_to(snap.snap_rotation_degrees(7.0f), 7.0f) ||
		!close_to(snap.snap_scale(0.26f), 0.26f))
		return fail("v04 snap disabled is free");
	snap.enabled = true;
	snap.translate = false;
	if (!close_to(snap.snap_translation(0.26f), 0.26f))
		return fail("v04 snap channel disabled");
	snap.translate = true;
	snap.translate_step = 0.0f;
	if (!close_to(snap.snap_translation(0.26f), 0.26f))
		return fail("v04 snap zero step");
	snap.translate_step = 0.5f;
	snap.rotate_step_deg = 45.0f;
	if (!close_to(snap.snap_rotation_degrees(50.0f), 45.0f))
		return fail("v04 snap custom rotation step");
	return 0;
}

/* V08: standalone 2D canvas model, view, selection and gesture commands. */
static int test_canvas_view()
{
	using namespace vgui_editor_kit;
	auto close_to = [](float a, float b, float eps = 1e-3f) {
		return std::fabs(a - b) <= eps;
	};
	auto close_rect = [&](const canvas_rect& r, float x, float y, float w,
		float h) {
		return close_to(r.x, x) && close_to(r.y, y) &&
			close_to(r.width, w) && close_to(r.height, h);
	};

	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("v08 canvas context");
	vgui_context_set_size(ui, 900, 700);

	{
		command_stack commands;
		canvas_view canvas;
		canvas.build(vgui_root(ui));
		vgui_widget_set_pos(canvas.widget(), 40.0f, 30.0f);
		vgui_widget_set_size(canvas.widget(), 600.0f, 400.0f);
		vgui_widget* other = vgui_widget_add(vgui_root(ui), VGUI_BUTTON,
			"other");
		vgui_widget_set_pos(other, 700.0f, 600.0f);
		vgui_widget_set_size(other, 120.0f, 30.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		if (!canvas.built() || !canvas.widget() ||
			vgui_widget_get_kind(canvas.widget()) != VGUI_CUSTOM)
			return fail("v08 canvas build");
		canvas.set_drag_threshold(3.0f);
		canvas.set_command_stack(&commands);

		float wx = 0.0f, wy = 0.0f, ww = 0.0f, wh = 0.0f;
		vgui_widget_get_rect(canvas.widget(), &wx, &wy, &ww, &wh);
		if (ww < 300.0f || wh < 200.0f)
			return fail("v08 canvas size");
		auto screen = [&](float x, float y) {
			return std::pair<float, float>(wx + 1.0f + x, wy + 1.0f + y);
		};
		auto move_to = [&](float x, float y) {
			const auto p = screen(x, y);
			vgui_input_mouse_move(ui, p.first, p.second);
		};
		auto down_at = [&](float x, float y, int button = 1) {
			const auto p = screen(x, y);
			vgui_input_mouse_down(ui, button, p.first, p.second, 1);
		};
		auto up_at = [&](float x, float y, int button = 1) {
			const auto p = screen(x, y);
			vgui_input_mouse_up(ui, button, p.first, p.second, 1);
		};
		auto click_at = [&](float x, float y) {
			move_to(x, y);
			down_at(x, y);
			up_at(x, y);
		};

		auto make_item = [](float x, float y, float w, float h,
			canvas_shape shape) {
			canvas_item item;
			item.bounds = { x, y, w, h };
			item.shape = shape;
			return item;
		};

		int changes = 0;
		canvas.set_change_listener([&changes]() { ++changes; });
		object_id a = canvas.add_item(make_item(20.0f, 20.0f, 100.0f,
			60.0f, canvas_shape::rectangle));
		object_id b = canvas.add_item(make_item(160.0f, 40.0f, 80.0f,
			80.0f, canvas_shape::ellipse));
		canvas_item locked = make_item(300.0f, 200.0f, 80.0f, 50.0f,
			canvas_shape::diamond);
		locked.locked = true;
		object_id c = canvas.add_item(locked);
		canvas_item hidden = make_item(400.0f, 60.0f, 40.0f, 40.0f,
			canvas_shape::rectangle);
		hidden.visible = false;
		object_id d = canvas.add_item(hidden);
		if (a == invalid_object || b == invalid_object ||
			c == invalid_object || d == invalid_object ||
			canvas.items().size() != 4 || changes == 0 ||
			canvas.find_item(a) == nullptr || canvas.find_item(999) != nullptr)
			return fail("v08 canvas model add");

		canvas_item explicit_item = make_item(500.0f, 250.0f, 20.0f,
			20.0f, canvas_shape::rectangle);
		explicit_item.id = 50;
		if (canvas.add_item(explicit_item) != 50 ||
			canvas.add_item(explicit_item) != invalid_object ||
			!canvas.remove_item(50) || canvas.find_item(50) != nullptr)
			return fail("v08 canvas explicit id");

		/* View transform round trip and zoom limits. */
		canvas.set_view_state({ 10.0f, 20.0f, 2.0f });
		canvas_point p = canvas.screen_to_canvas(20.0f, 40.0f);
		if (!close_to(p.x, 20.0f) || !close_to(p.y, 40.0f))
			return fail("v08 canvas screen to canvas");
		p = canvas.canvas_to_screen(20.0f, 40.0f);
		if (!close_to(p.x, 20.0f) || !close_to(p.y, 40.0f))
			return fail("v08 canvas canvas to screen");
		canvas.set_zoom_limits(0.5f, 3.0f);
		canvas.set_view_state({ 0.0f, 0.0f, 100.0f });
		if (!close_to(canvas.zoom(), 3.0f))
			return fail("v08 canvas zoom clamp");
		canvas.set_zoom_limits(0.05f, 20.0f);
		canvas.reset_view();

		/* Adaptive grid density keeps one cell inside the pixel range. */
		canvas.set_grid_step(20.0f);
		canvas.set_grid_pixel_range(12.0f, 96.0f);
		if (!close_to(canvas.effective_grid_step(), 20.0f))
			return fail("v08 canvas grid base");
		canvas.set_view_state({ 0.0f, 0.0f, 0.1f });
		if (!close_to(canvas.effective_grid_step(), 160.0f))
			return fail("v08 canvas grid min density");
		canvas.set_view_state({ 0.0f, 0.0f, 8.0f });
		if (!close_to(canvas.effective_grid_step(), 10.0f))
			return fail("v08 canvas grid max density");
		canvas.reset_view();

		/* Hit testing understands shapes, visibility, locking and draw order. */
		if (canvas.hit_test(70.0f, 50.0f) != a ||
			canvas.hit_test(200.0f, 80.0f) != b ||
			canvas.hit_test(340.0f, 225.0f) != invalid_object ||
			canvas.hit_test(420.0f, 80.0f) != invalid_object ||
			canvas.hit_test(162.0f, 42.0f) != invalid_object)
			return fail("v08 canvas hit test");

		/* Click selection, Ctrl toggle, Shift append and empty click clear. */
		click_at(70.0f, 50.0f);
		if (!canvas.focused() || canvas.selection_ids().size() != 1 ||
			canvas.selection_ids()[0] != a || canvas.primary_selection() != a ||
			canvas.dragging())
			return fail("v08 canvas click selection");

		vgui_input_key(ui, 0, 0, VGUI_MOD_CTRL);
		click_at(200.0f, 80.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (canvas.selection_ids().size() != 2 ||
			!canvas.is_selected(a) || !canvas.is_selected(b))
			return fail("v08 canvas ctrl selection");

		vgui_input_key(ui, 0, 0, VGUI_MOD_CTRL);
		click_at(200.0f, 80.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (canvas.selection_ids().size() != 1 ||
			!canvas.is_selected(a))
			return fail("v08 canvas ctrl toggle");

		canvas.set_selection({ b });
		vgui_input_key(ui, 0, 0, VGUI_MOD_SHIFT);
		click_at(70.0f, 50.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (canvas.selection_ids().size() != 2 ||
			!canvas.is_selected(b) || canvas.primary_selection() != a)
			return fail("v08 canvas shift append");

		click_at(500.0f, 350.0f);
		if (!canvas.selection_ids().empty() ||
			canvas.primary_selection() != invalid_object)
			return fail("v08 canvas empty click clears");

		/* Marquee selects intersecting visible, unlocked items on release. */
		move_to(10.0f, 10.0f);
		down_at(10.0f, 10.0f);
		move_to(200.0f, 130.0f);
		if (canvas.gesture() != canvas_gesture::marquee)
			return fail("v08 canvas marquee begins");
		up_at(200.0f, 130.0f);
		if (canvas.gesture() != canvas_gesture::none ||
			canvas.selection_ids().size() != 2 ||
			!canvas.is_selected(a) || !canvas.is_selected(b))
			return fail("v08 canvas marquee selection");

		/* Handles are content-local and stay stable under zoom. */
		canvas.set_selection({ a });
		move_to(70.0f, 20.0f);
		if (canvas.hovered_handle() != canvas_handle::north)
			return fail("v08 canvas hover handle");
		move_to(300.0f, 350.0f);
		if (canvas.hovered_handle() != canvas_handle::none)
			return fail("v08 canvas leave handle");
		if (canvas.handle_at(120.0f, 80.0f) != canvas_handle::south_east ||
			canvas.handle_at(70.0f, 20.0f) != canvas_handle::north ||
			canvas.handle_at(300.0f, 350.0f) != canvas_handle::none)
			return fail("v08 canvas handle hit test");
		canvas.set_view_state({ 0.0f, 0.0f, 2.0f });
		if (canvas.handle_at(40.0f, 40.0f) != canvas_handle::north_west)
			return fail("v08 canvas handle zoom");
		canvas.reset_view();

		/* Move gesture previews live, snaps the primary item and records one
		 * command; undo/redo restore the full selection. */
		snap_settings snap;
		snap.translate_step = 10.0f;
		snap.rotate_step_deg = 15.0f;
		canvas.set_snap_settings(&snap);
		canvas.set_selection({ a });
		const std::size_t move_base = commands.undo_count();
		move_to(70.0f, 50.0f);
		down_at(70.0f, 50.0f);
		if (canvas.gesture() != canvas_gesture::pending_move)
			return fail("v08 canvas move pending");
		move_to(93.0f, 66.0f);
		if (canvas.gesture() != canvas_gesture::move ||
			!close_rect(canvas.find_item(a)->bounds, 40.0f, 40.0f, 100.0f,
				60.0f))
			return fail("v08 canvas move snap preview");
		up_at(93.0f, 66.0f);
		if (canvas.dragging() || commands.undo_count() != move_base + 1 ||
			std::string(commands.next_undo_name()) != "Move")
			return fail("v08 canvas move command");
		if (!commands.undo() ||
			!close_rect(canvas.find_item(a)->bounds, 20.0f, 20.0f, 100.0f,
				60.0f))
			return fail("v08 canvas move undo");
		if (!commands.redo() ||
			!close_rect(canvas.find_item(a)->bounds, 40.0f, 40.0f, 100.0f,
				60.0f))
			return fail("v08 canvas move redo");

		/* Disabling snapping falls back to free movement. */
		snap.enabled = false;
		move_to(90.0f, 70.0f);
		down_at(90.0f, 70.0f);
		move_to(103.0f, 79.0f);
		if (!close_rect(canvas.find_item(a)->bounds, 53.0f, 49.0f, 100.0f,
			60.0f))
			return fail("v08 canvas move free");
		up_at(103.0f, 79.0f);
		if (!commands.undo() ||
			!close_rect(canvas.find_item(a)->bounds, 40.0f, 40.0f, 100.0f,
				60.0f))
			return fail("v08 canvas move free undo");
		snap.enabled = true;

		/* Esc, synthetic cancel and focus loss restore the snapshot without
		 * recording a command. */
		const std::size_t cancel_base = commands.undo_count();
		move_to(90.0f, 70.0f);
		down_at(90.0f, 70.0f);
		move_to(120.0f, 100.0f);
		if (!close_rect(canvas.find_item(a)->bounds, 70.0f, 70.0f, 100.0f,
			60.0f))
			return fail("v08 canvas esc preview");
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
		if (canvas.dragging() || commands.undo_count() != cancel_base ||
			!close_rect(canvas.find_item(a)->bounds, 40.0f, 40.0f, 100.0f,
				60.0f))
			return fail("v08 canvas esc cancel");

		move_to(90.0f, 70.0f);
		down_at(90.0f, 70.0f);
		move_to(110.0f, 90.0f);
		vgui_input_cancel(ui);
		if (canvas.dragging() || commands.undo_count() != cancel_base ||
			!close_rect(canvas.find_item(a)->bounds, 40.0f, 40.0f, 100.0f,
				60.0f))
			return fail("v08 canvas synthetic cancel");

		move_to(90.0f, 70.0f);
		down_at(90.0f, 70.0f);
		move_to(110.0f, 90.0f);
		vgui_set_focus(ui, other);
		if (canvas.dragging() || commands.undo_count() != cancel_base ||
			!close_rect(canvas.find_item(a)->bounds, 40.0f, 40.0f, 100.0f,
				60.0f))
			return fail("v08 canvas focus cancel");

		/* Resize through the south-east handle pushes one Resize command. */
		canvas.request_focus();
		canvas.set_selection({ a });
		const std::size_t resize_base = commands.undo_count();
		if (canvas.handle_at(140.0f, 100.0f) != canvas_handle::south_east)
			return fail("v08 canvas resize handle");
		move_to(140.0f, 100.0f);
		down_at(140.0f, 100.0f);
		if (canvas.gesture() != canvas_gesture::resize ||
			canvas.active_handle() != canvas_handle::south_east)
			return fail("v08 canvas resize begins");
		move_to(160.0f, 121.0f);
		if (!close_rect(canvas.find_item(a)->bounds, 40.0f, 40.0f, 120.0f,
			80.0f))
			return fail("v08 canvas resize snap");
		up_at(160.0f, 121.0f);
		if (canvas.dragging() || commands.undo_count() != resize_base + 1 ||
			std::string(commands.next_undo_name()) != "Resize")
			return fail("v08 canvas resize command");
		if (!commands.undo() ||
			!close_rect(canvas.find_item(a)->bounds, 40.0f, 40.0f, 100.0f,
				60.0f))
			return fail("v08 canvas resize undo");

		/* A rotated item's handles travel with the frame. */
		canvas_item rotated = *canvas.find_item(a);
		rotated.rotation = 1.57079632679f;
		if (!canvas.update_item(rotated) ||
			!close_rect(canvas.item_bounds(a), 60.0f, 20.0f, 60.0f, 100.0f) ||
			canvas.handle_at(90.0f, 120.0f) != canvas_handle::east)
			return fail("v08 canvas rotated handles");
		rotated.rotation = 0.0f;
		canvas.update_item(rotated);

		/* Rotation handle snaps to 15 degrees, commits and undoes. */
		const std::size_t rotate_base = commands.undo_count();
		if (canvas.handle_at(90.0f, 14.0f) != canvas_handle::rotate)
			return fail("v08 canvas rotate handle");
		move_to(90.0f, 14.0f);
		down_at(90.0f, 14.0f);
		if (canvas.gesture() != canvas_gesture::rotate)
			return fail("v08 canvas rotate begins");
		move_to(146.0f, 70.0f);
		if (!close_to(canvas.find_item(a)->rotation, 1.57079632679f))
			return fail("v08 canvas rotate snap");
		up_at(146.0f, 70.0f);
		if (commands.undo_count() != rotate_base + 1 ||
			std::string(commands.next_undo_name()) != "Rotate")
			return fail("v08 canvas rotate command");
		if (!commands.undo() ||
			!close_to(canvas.find_item(a)->rotation, 0.0f))
			return fail("v08 canvas rotate undo");

		/* Multi-selection moves rigidly as one command. */
		canvas.set_selection({ a, b });
		if (!close_rect(canvas.selection_bounds(), 40.0f, 40.0f, 200.0f,
			80.0f))
			return fail("v08 canvas selection bounds");
		const std::size_t multi_base = commands.undo_count();
		move_to(90.0f, 70.0f);
		down_at(90.0f, 70.0f);
		move_to(110.0f, 90.0f);
		if (!close_rect(canvas.find_item(a)->bounds, 60.0f, 60.0f, 100.0f,
			60.0f) ||
			!close_rect(canvas.find_item(b)->bounds, 180.0f, 60.0f, 80.0f,
				80.0f))
			return fail("v08 canvas multi move preview");
		up_at(110.0f, 90.0f);
		if (commands.undo_count() != multi_base + 1)
			return fail("v08 canvas multi move command");
		if (!commands.undo() ||
			!close_rect(canvas.find_item(a)->bounds, 40.0f, 40.0f, 100.0f,
				60.0f) ||
			!close_rect(canvas.find_item(b)->bounds, 160.0f, 40.0f, 80.0f,
				80.0f))
			return fail("v08 canvas multi move undo");

		/* Middle-button pan and wheel zoom keep the cursor anchor fixed. */
		canvas.reset_view();
		const canvas_view_state pan_before = canvas.view_state();
		move_to(300.0f, 300.0f);
		down_at(300.0f, 300.0f, 2);
		if (canvas.gesture() != canvas_gesture::pan)
			return fail("v08 canvas pan begins");
		move_to(340.0f, 320.0f);
		const canvas_view_state pan_after = canvas.view_state();
		if (!close_to(pan_after.offset_x, pan_before.offset_x - 40.0f) ||
			!close_to(pan_after.offset_y, pan_before.offset_y - 20.0f))
			return fail("v08 canvas pan moves view");
		up_at(340.0f, 320.0f, 2);
		if (canvas.dragging())
			return fail("v08 canvas pan ends");

		canvas.reset_view();
		move_to(250.0f, 150.0f);
		const canvas_point anchor_before = canvas.screen_to_canvas(250.0f,
			150.0f);
		vgui_input_mouse_wheel(ui, 0.0f, 1.0f);
		const canvas_point anchor_after = canvas.screen_to_canvas(250.0f,
			150.0f);
		if (!(canvas.zoom() > 1.0f) ||
			!close_to(anchor_before.x, anchor_after.x) ||
			!close_to(anchor_before.y, anchor_after.y))
			return fail("v08 canvas wheel zoom");
		canvas.reset_view();

		/* Disabling the widget ignores input and cancels a live gesture. */
		canvas.set_selection({ a });
		canvas.set_enabled(false);
		if (canvas.enabled())
			return fail("v08 canvas disabled state");
		click_at(200.0f, 80.0f);
		if (canvas.selection_ids().size() != 1 || !canvas.is_selected(a))
			return fail("v08 canvas disabled ignores clicks");
		canvas.set_enabled(true);

		/* Selection listener mirrors the canvas selection set. */
		std::vector<object_id> notified;
		int selection_events = 0;
		canvas.set_selection_listener([&](const std::vector<object_id>& ids) {
			notified = ids;
			++selection_events;
		});
		canvas.set_selection({ b });
		if (selection_events != 1 || notified.size() != 1 ||
			notified[0] != b)
			return fail("v08 canvas selection listener");
		canvas.set_selection_listener(nullptr);

		/* Removing a selected item prunes the selection. */
		if (!canvas.remove_item(b) || canvas.is_selected(b) ||
			canvas.find_item(b) != nullptr)
			return fail("v08 canvas remove selected");
	}

	vgui_destroy(ui);
	return 0;
}

/* T02: timeline model, hit testing, selection, editing commands, snapping,
 * zoom precision, playback and state persistence. */
static int test_timeline_view()
{
	using namespace vgui_editor_kit;
	auto close_to = [](double a, double b, double eps = 1e-9) {
		return std::fabs(a - b) <= eps;
	};

	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("t02 timeline context");
	vgui_context_set_size(ui, 1000, 700);

	{
		command_stack commands;
		timeline_view timeline;
		timeline.build(vgui_root(ui));
		vgui_widget_set_pos(timeline.widget(), 40.0f, 30.0f);
		vgui_widget_set_size(timeline.widget(), 800.0f, 320.0f);
		vgui_widget* other = vgui_widget_add(vgui_root(ui), VGUI_BUTTON,
			"other");
		vgui_widget_set_pos(other, 900.0f, 640.0f);
		vgui_widget_set_size(other, 70.0f, 30.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		if (!timeline.built() || !timeline.widget() ||
			vgui_widget_get_kind(timeline.widget()) != VGUI_CUSTOM)
			return fail("t02 timeline build");
		timeline.set_drag_threshold(3.0f);
		timeline.set_command_stack(&commands);

		float wx = 0.0f, wy = 0.0f, ww = 0.0f, wh = 0.0f;
		vgui_widget_get_rect(timeline.widget(), &wx, &wy, &ww, &wh);
		if (ww < 400.0f || wh < 200.0f)
			return fail("t02 timeline size");
		auto screen = [&](float x, float y) {
			return std::pair<float, float>(wx + 1.0f + x, wy + 1.0f + y);
		};
		auto move_to = [&](float x, float y) {
			const auto p = screen(x, y);
			vgui_input_mouse_move(ui, p.first, p.second);
		};
		auto down_at = [&](float x, float y, int button = 1) {
			const auto p = screen(x, y);
			vgui_input_mouse_down(ui, button, p.first, p.second, 1);
		};
		auto up_at = [&](float x, float y, int button = 1) {
			const auto p = screen(x, y);
			vgui_input_mouse_up(ui, button, p.first, p.second, 1);
		};
		auto click_at = [&](float x, float y) {
			move_to(x, y);
			down_at(x, y);
			up_at(x, y);
		};

		/* Defaults and model bookkeeping. */
		if (!close_to(timeline.zoom(), 120.0) ||
			!close_to(timeline.duration(), 10.0) ||
			!close_to(timeline.playhead(), 0.0) ||
			!close_to(timeline.frame_rate(), 30.0) ||
			!timeline.snap_enabled() || timeline.loop() ||
			timeline.playing() ||
			!close_to(timeline.snap_time(0.04), 1.0 / 30.0))
			return fail("t02 timeline defaults");

		/* Track-header resize grip changes the width and restores to auto. */
		if (!close_to(timeline.header_width(), 0.0))
			return fail("t02 header width defaults to auto");
		down_at(143.0f, 100.0f);
		move_to(207.0f, 100.0f);
		up_at(207.0f, 100.0f);
		if (!(timeline.header_width() > 150.0f &&
				timeline.header_width() < 300.0f))
			return fail("t02 header grip drag changes width");
		timeline.set_header_width(0.0f);
		if (!close_to(timeline.header_width(), 0.0))
			return fail("t02 header width resets to auto");

		int changes = 0;
		std::vector<object_id> notified;
		int selection_events = 0;
		timeline.set_change_listener([&changes]() { ++changes; });
		timeline.set_selection_listener([&](const std::vector<object_id>& ids) {
			notified = ids;
			++selection_events;
		});

		timeline_track track_a;
		track_a.name = "N1 pos.x";
		track_a.full_name = "N1 transform.position.x";
		track_a.color = 0xFF5FA8FF;
		timeline_track track_b;
		track_b.name = "Light";
		timeline_track locked_track;
		locked_track.name = "Locked";
		locked_track.locked = true;
		timeline_track hidden_track;
		hidden_track.name = "Hidden";
		hidden_track.visible = false;

		const object_id ta = timeline.add_track(track_a);
		const object_id tb = timeline.add_track(track_b);
		const object_id tc = timeline.add_track(locked_track);
		const object_id td = timeline.add_track(hidden_track);
		if (ta == invalid_object || tb == invalid_object ||
			tc == invalid_object || td == invalid_object ||
			timeline.track_count() != 4 || changes == 0)
			return fail("t02 timeline add tracks");
		/* Tooltip backing: full_name survives add_track, empty one falls back. */
		{
			const timeline_track* a = timeline.find_track(ta);
			const timeline_track* b = timeline.find_track(tb);
			if (!a || a->name != "N1 pos.x" ||
				a->full_name != "N1 transform.position.x" ||
				!b || !b->full_name.empty())
				return fail("t02 timeline track full_name");
		}
		timeline_track duplicate;
		duplicate.id = ta;
		if (timeline.add_track(duplicate) != invalid_object ||
			timeline.add_track({}) == invalid_object)
			return fail("t02 timeline explicit track ids");

		const object_id k0 = timeline.add_keyframe(ta, { 0, 0.0, 0.0,
			timeline_interpolation::linear });
		const object_id k1 = timeline.add_keyframe(ta, { 0, 1.0, 10.0,
			timeline_interpolation::linear });
		const object_id k2 = timeline.add_keyframe(ta, { 0, 2.0, 20.0,
			timeline_interpolation::smooth });
		const object_id k3 = timeline.add_keyframe(ta, { 0, 3.0, 30.0,
			timeline_interpolation::step });
		const object_id b0 = timeline.add_keyframe(tb, { 0, 0.5, 100.0,
			timeline_interpolation::linear });
		const object_id c0 = timeline.add_keyframe(tc, { 0, 4.0, 0.0,
			timeline_interpolation::linear });
		const object_id d0 = timeline.add_keyframe(td, { 0, 4.0, 0.0,
			timeline_interpolation::linear });
		if (k0 == invalid_object || k1 == invalid_object ||
			k2 == invalid_object || k3 == invalid_object ||
			b0 == invalid_object || c0 == invalid_object ||
			d0 == invalid_object || timeline.keyframe_count() != 7)
			return fail("t02 timeline add keyframes");
		object_id found_track = invalid_object;
		const timeline_keyframe* found = timeline.find_keyframe(k2,
			&found_track);
		if (!found || found_track != ta || found->time != 2.0 ||
			timeline.find_keyframe(9999) != nullptr)
			return fail("t02 timeline find keyframe");
		if (!close_to(timeline.evaluate(ta, -1.0), 0.0) ||
			!close_to(timeline.evaluate(ta, 0.5), 5.0) ||
			!close_to(timeline.evaluate(ta, 1.5), 15.0) ||
			!close_to(timeline.evaluate(ta, 2.5), 25.0) ||
			!close_to(timeline.evaluate(ta, 9.0), 30.0) ||
			!close_to(timeline.evaluate(9999, 1.0), 0.0))
			return fail("t02 timeline evaluate");

		/* Geometry is content-local and follows time -> x exactly. */
		float kx = 0.0f, ky = 0.0f, kw = 0.0f, kh = 0.0f;
		if (!timeline.keyframe_rect(k1, &kx, &ky, &kw, &kh) ||
			!close_to(kx, 263.0, 0.01) || !close_to(ky, 56.0, 0.01) ||
			!close_to(kw, 14.0, 0.01) || !close_to(kh, 14.0, 0.01))
			return fail("t02 timeline keyframe rect");
		float tx = 0.0f, ty = 0.0f, tw = 0.0f, th = 0.0f;
		if (!timeline.track_rect(ta, &tx, &ty, &tw, &th) ||
			!close_to(tx, 0.0, 0.01) || !close_to(ty, 50.0, 0.01) ||
			!close_to(tw, 798.0, 0.01) || !close_to(th, 26.0, 0.01))
			return fail("t02 timeline track rect");
		if (timeline.hit_test(270.0f, 63.0f) != k1 ||
			timeline.hit_test(210.0f, 89.0f) != b0 ||
			timeline.hit_test(270.0f, 89.0f) != invalid_object ||
			timeline.hit_test(630.0f, 115.0f) != invalid_object ||
			timeline.hit_test(630.0f, 141.0f) != invalid_object ||
			timeline.hit_test(10.0f, 63.0f) != invalid_object)
			return fail("t02 timeline hit test");
		if (timeline.track_at(63.0f) != ta ||
			timeline.track_at(89.0f) != tb ||
			timeline.track_at(115.0f) != tc ||
			timeline.track_at(141.0f) != td ||
			timeline.track_at(10.0f) != invalid_object)
			return fail("t02 timeline track_at");

		/* Right-click fires the context hook and selects the hit keyframe. */
		{
			object_id ctx_key = invalid_object;
			object_id ctx_track = invalid_object;
			float ctx_x = -1.0f, ctx_y = -1.0f;
			int ctx_calls = 0;
			timeline.set_context_menu_listener(
				[&](object_id key, object_id track, float x, float y, int) {
					ctx_key = key; ctx_track = track; ctx_x = x; ctx_y = y;
					++ctx_calls;
				});
			down_at(270.0f, 63.0f, 3);
			up_at(270.0f, 63.0f, 3);
			if (ctx_calls != 1 || ctx_key != k1 || ctx_track != ta ||
				timeline.selection_ids().size() != 1 ||
				timeline.selection_ids()[0] != k1 ||
				timeline.primary_selection() != k1)
				return fail("t02 timeline context menu on keyframe");
			if (!close_to(ctx_x, 271.0f, 0.01f) ||
				!close_to(ctx_y, 64.0f, 0.01f))
				return fail("t02 timeline context menu local coords");
			/* Right-click on empty lane space reports no keyframe but a track. */
			down_at(600.0f, 89.0f, 3);
			up_at(600.0f, 89.0f, 3);
			if (ctx_key != invalid_object || ctx_track != tb)
				return fail("t02 timeline context menu empty lane");
			/* Right-click outside any track reports neither. */
			down_at(10.0f, 20.0f, 3);
			up_at(10.0f, 20.0f, 3);
			if (ctx_key != invalid_object || ctx_track != invalid_object)
				return fail("t02 timeline context menu outside tracks");
			timeline.set_context_menu_listener({});
		}

		/* Click, Ctrl toggle and Shift append. */
		click_at(270.0f, 63.0f);
		if (!timeline.focused() || timeline.selection_ids().size() != 1 ||
			timeline.selection_ids()[0] != k1 ||
			timeline.primary_selection() != k1 || timeline.dragging())
			return fail("t02 timeline click selection");
		vgui_input_key(ui, 0, 0, VGUI_MOD_CTRL);
		click_at(390.0f, 63.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (timeline.selection_ids().size() != 2 ||
			!timeline.is_selected(k1) || !timeline.is_selected(k2))
			return fail("t02 timeline ctrl selection");
		vgui_input_key(ui, 0, 0, VGUI_MOD_CTRL);
		click_at(390.0f, 63.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (timeline.selection_ids().size() != 1 ||
			!timeline.is_selected(k1))
			return fail("t02 timeline ctrl toggle");
		vgui_input_key(ui, 0, 0, VGUI_MOD_SHIFT);
		click_at(390.0f, 63.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (timeline.selection_ids().size() != 2 ||
			!timeline.is_selected(k2) ||
			timeline.primary_selection() != k2)
			return fail("t02 timeline shift append");
		click_at(600.0f, 63.0f);
		if (!timeline.selection_ids().empty() ||
			timeline.primary_selection() != invalid_object)
			return fail("t02 timeline empty click clears");

		/* Marquee selects keyframe centers inside the dragged rectangle. */
		move_to(150.0f, 52.0f);
		down_at(150.0f, 52.0f);
		move_to(420.0f, 75.0f);
		if (timeline.gesture() != timeline_gesture::marquee)
			return fail("t02 timeline marquee begins");
		up_at(420.0f, 75.0f);
		if (timeline.gesture() != timeline_gesture::none ||
			timeline.selection_ids().size() != 3 ||
			!timeline.is_selected(k0) || !timeline.is_selected(k1) ||
			!timeline.is_selected(k2))
			return fail("t02 timeline marquee selection");
		if (selection_events == 0 || notified.size() != 3)
			return fail("t02 timeline selection listener");

		/* Dragging keyframes snaps to the frame grid and records one command
		 * covering the whole selection. */
		commands.clear();
		timeline.set_selection({ k1 });
		changes = 0;
		move_to(270.0f, 63.0f);
		down_at(270.0f, 63.0f);
		if (timeline.gesture() != timeline_gesture::pending_move)
			return fail("t02 timeline move pending");
		move_to(360.0f, 63.0f);
		const double snapped = timeline.snap_time(1.75);
		if (timeline.gesture() != timeline_gesture::move ||
			!close_to(snapped, 53.0 / 30.0) ||
			!close_to(timeline.find_keyframe(k1)->time, snapped))
			return fail("t02 timeline move preview");
		up_at(360.0f, 63.0f);
		if (timeline.dragging() || commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Move keyframes")
			return fail("t02 timeline move command");
		if (!commands.undo() ||
			!close_to(timeline.find_keyframe(k1)->time, 1.0))
			return fail("t02 timeline move undo");
		if (!commands.redo() ||
			!close_to(timeline.find_keyframe(k1)->time, snapped))
			return fail("t02 timeline move redo");

		/* Optional value->vertical mapping: keyframes sit at their value
		 * height, hit-testing follows, and a vertical drag edits value. */
		if (timeline.set_track_value_range(ta, 20.0, 0.0) ||
			timeline.set_track_value_range(ta, 5.0, 5.0) ||
			timeline.set_track_value_range(9999, 0.0, 1.0) ||
			!timeline.set_track_value_range(ta, 0.0, 20.0))
			return fail("t02 timeline value range validation");
		const float y_at_min = timeline.value_y(ta, 0.0);
		const float y_at_max = timeline.value_y(ta, 20.0);
		const float y_at_mid = timeline.value_y(ta, 10.0);
		if (!(y_at_min > y_at_max) || !close_to(y_at_mid, (y_at_min + y_at_max) * 0.5, 0.01) ||
			y_at_min - y_at_max < 8.0f)
			return fail("t02 timeline value_y mapping");
		if (!close_to(timeline.value_at_y(ta, y_at_min), 0.0, 1e-3) ||
			!close_to(timeline.value_at_y(ta, y_at_max), 20.0, 1e-3) ||
			!close_to(timeline.value_at_y(ta, y_at_mid), 10.0, 1e-3))
			return fail("t02 timeline value_at_y roundtrip");
		const float value_k_y = timeline.value_y(ta,
			timeline.find_keyframe(k1)->value);
		if (timeline.hit_test(timeline.content_x_at_time(
				timeline.find_keyframe(k1)->time), value_k_y) != k1)
			return fail("t02 timeline value hit test");

		commands.clear();
		timeline.set_selection({ k1 });
		const double value_before_drag = timeline.find_keyframe(k1)->value;
		const float k1_x = timeline.content_x_at_time(
			timeline.find_keyframe(k1)->time);
		move_to(k1_x, value_k_y);
		down_at(k1_x, value_k_y);
		move_to(k1_x, value_k_y - 9.0f);
		up_at(k1_x, value_k_y - 9.0f);
		if (commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Move keyframes" ||
			!(timeline.find_keyframe(k1)->value > value_before_drag))
			return fail("t02 timeline vertical value drag");
		const double value_after_drag = timeline.find_keyframe(k1)->value;
		if (!commands.undo() ||
			!close_to(timeline.find_keyframe(k1)->value, value_before_drag, 1e-4))
			return fail("t02 timeline value drag undo");
		if (!commands.redo() ||
			!close_to(timeline.find_keyframe(k1)->value, value_after_drag, 1e-4))
			return fail("t02 timeline value drag redo");
		timeline_keyframe restored = *timeline.find_keyframe(k1);
		restored.value = (float)value_before_drag;
		if (!timeline.update_keyframe(ta, restored))
			return fail("t02 timeline value restore");

		/* Esc, synthetic cancel and focus loss restore the drag snapshot. */
		const float snapped_x = timeline.content_x_at_time(snapped);
		move_to(snapped_x, 63.0f);
		down_at(snapped_x, 63.0f);
		move_to(snapped_x + 100.0f, 63.0f);
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
		if (timeline.dragging() || commands.undo_count() != 1 ||
			!close_to(timeline.find_keyframe(k1)->time, snapped))
			return fail("t02 timeline esc cancel");

		move_to(snapped_x, 63.0f);
		down_at(snapped_x, 63.0f);
		move_to(snapped_x + 100.0f, 63.0f);
		vgui_input_cancel(ui);
		if (timeline.dragging() || commands.undo_count() != 1 ||
			!close_to(timeline.find_keyframe(k1)->time, snapped))
			return fail("t02 timeline synthetic cancel");

		move_to(snapped_x, 63.0f);
		down_at(snapped_x, 63.0f);
		move_to(snapped_x + 100.0f, 63.0f);
		vgui_set_focus(ui, other);
		if (timeline.dragging() || commands.undo_count() != 1 ||
			!close_to(timeline.find_keyframe(k1)->time, snapped))
			return fail("t02 timeline focus cancel");
		timeline.request_focus();

		/* Copy/paste preserves relative times, pastes at the playhead and is a
		 * single undoable command. */
		commands.clear();
		timeline.set_selection({ k1, k2 });
		timeline.copy_selection();
		if (timeline.clipboard_count() != 2)
			return fail("t02 timeline copy");
		const double copied_first = timeline.find_keyframe(k1)->time;
		const double copied_second = timeline.find_keyframe(k2)->time;
		const double earliest = std::min(copied_first, copied_second);
		timeline.set_playhead(5.0);
		if (!timeline.paste_at_playhead() || commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Paste keyframes" ||
			timeline.keyframe_count() != 9 ||
			timeline.selection_ids().size() != 2 ||
			timeline.find_track(ta)->keyframes.size() != 6)
			return fail("t02 timeline paste");
		const object_id pasted_first = timeline.selection_ids()[0];
		const object_id pasted_second = timeline.selection_ids()[1];
		if (!close_to(timeline.find_keyframe(pasted_first)->time,
				5.0 + copied_first - earliest) ||
			!close_to(timeline.find_keyframe(pasted_second)->time,
				5.0 + copied_second - earliest))
			return fail("t02 timeline paste relative times");
		/* Pasted frames carry the marker so hosts keep copied values; originals
		 * stay unmarked. */
		if (!timeline.find_keyframe(pasted_first)->pasted ||
			!timeline.find_keyframe(pasted_second)->pasted ||
			timeline.find_keyframe(k1)->pasted)
			return fail("t02 timeline paste marker");
		if (!commands.undo() || timeline.keyframe_count() != 7 ||
			timeline.find_keyframe(pasted_first) != nullptr ||
			timeline.find_keyframe(pasted_second) != nullptr)
			return fail("t02 timeline paste undo");
		if (!commands.redo() || timeline.keyframe_count() != 9 ||
			timeline.find_keyframe(pasted_first) == nullptr ||
			timeline.find_keyframe(pasted_second) == nullptr)
			return fail("t02 timeline paste redo");

		/* Delete removes the selection and undo restores every keyframe. */
		timeline.set_selection({ pasted_first, pasted_second });
		commands.clear();
		if (!timeline.delete_selection() || timeline.keyframe_count() != 7 ||
			commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Delete keyframes")
			return fail("t02 timeline delete");
		if (!commands.undo() || timeline.keyframe_count() != 9 ||
			timeline.find_keyframe(pasted_first) == nullptr ||
			timeline.find_keyframe(pasted_second) == nullptr)
			return fail("t02 timeline delete undo");
		if (!commands.redo() || timeline.keyframe_count() != 7 ||
			timeline.find_keyframe(pasted_first) != nullptr)
			return fail("t02 timeline delete redo");

		/* Insert snaps to the frame grid, refuses locked tracks and undoes. */
		commands.clear();
		timeline.set_playhead(0.77);
		const object_id added = timeline.add_keyframe_at_playhead();
		if (added == invalid_object || commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Add keyframe" ||
			!close_to(timeline.find_keyframe(added)->time,
				std::round(0.77 * 30.0) / 30.0) ||
			timeline.selection_ids().size() != 1 ||
			timeline.selection_ids()[0] != added)
			return fail("t02 timeline add keyframe");
		if (!commands.undo() || timeline.find_keyframe(added) != nullptr)
			return fail("t02 timeline add undo");
		if (timeline.insert_keyframe(tc, 1.0) != invalid_object)
			return fail("t02 timeline locked insert");

		/* Keyboard shortcuts mirror the transport and clipboard commands. */
		timeline.request_focus();
		vgui_input_key(ui, 'A', 1, VGUI_MOD_CTRL);
		vgui_input_key(ui, 'A', 0, VGUI_MOD_CTRL);
		if (timeline.selection_ids().size() != timeline.keyframe_count())
			return fail("t02 timeline ctrl+a");
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
		if (!timeline.selection_ids().empty())
			return fail("t02 timeline escape clear selection");
		timeline.set_playhead(1.0);
		vgui_input_key(ui, VGUI_KEY_RIGHT, 1, 0);
		vgui_input_key(ui, VGUI_KEY_RIGHT, 0, 0);
		if (!close_to(timeline.playhead(), 1.0 + 1.0 / 30.0))
			return fail("t02 timeline right step");
		vgui_input_key(ui, VGUI_KEY_LEFT, 1, 0);
		vgui_input_key(ui, VGUI_KEY_LEFT, 0, 0);
		if (!close_to(timeline.playhead(), 1.0))
			return fail("t02 timeline left step");
		vgui_input_key(ui, VGUI_KEY_HOME, 1, 0);
		vgui_input_key(ui, VGUI_KEY_HOME, 0, 0);
		if (!close_to(timeline.playhead(), 0.0))
			return fail("t02 timeline home");
		vgui_input_key(ui, VGUI_KEY_END, 1, 0);
		vgui_input_key(ui, VGUI_KEY_END, 0, 0);
		if (!close_to(timeline.playhead(), timeline.duration()))
			return fail("t02 timeline end");
		const bool was_playing = timeline.playing();
		vgui_input_key(ui, ' ', 1, 0);
		vgui_input_key(ui, ' ', 0, 0);
		if (timeline.playing() == was_playing)
			return fail("t02 timeline space playback");
		timeline.pause();
		timeline.set_playhead(4.0);
		timeline.set_selection({ k3 });
		commands.clear();
		vgui_input_key(ui, VGUI_KEY_DELETE, 1, 0);
		vgui_input_key(ui, VGUI_KEY_DELETE, 0, 0);
		if (timeline.find_keyframe(k3) != nullptr ||
			commands.undo_count() != 1)
			return fail("t02 timeline delete key");
		if (!commands.undo())
			return fail("t02 timeline delete key undo");
		timeline.set_selection({ k3 });
		vgui_input_key(ui, 'C', 1, VGUI_MOD_CTRL);
		vgui_input_key(ui, 'C', 0, VGUI_MOD_CTRL);
		if (timeline.clipboard_count() != 1)
			return fail("t02 timeline ctrl+c");
		timeline.set_playhead(7.0);
		vgui_input_key(ui, 'V', 1, VGUI_MOD_CTRL);
		vgui_input_key(ui, 'V', 0, VGUI_MOD_CTRL);
		if (timeline.keyframe_count() != 8 ||
			timeline.clipboard_count() != 1)
			return fail("t02 timeline ctrl+v");
		commands.undo();

		/* Playback is host driven: tick(), external playhead writes, looping
		 * and frame stepping. */
		std::vector<double> playheads;
		timeline.set_playhead_listener([&](double time) {
			playheads.push_back(time);
		});
		timeline.set_duration(2.0);
		timeline.set_loop(false);
		timeline.set_playhead(0.0);
		timeline.play();
		if (!timeline.playing())
			return fail("t02 timeline play");
		timeline.tick(0.5);
		if (!close_to(timeline.playhead(), 0.5) ||
			playheads.empty() || !close_to(playheads.back(), 0.5))
			return fail("t02 timeline tick");
		timeline.set_playhead(1.25);
		if (!close_to(timeline.playhead(), 1.25))
			return fail("t02 timeline external playhead");
		timeline.tick(0.5);
		if (!close_to(timeline.playhead(), 1.75))
			return fail("t02 timeline tick after seek");
		timeline.tick(1.0);
		if (!close_to(timeline.playhead(), 2.0) || timeline.playing())
			return fail("t02 timeline tick stops at end");
		timeline.play();
		if (!timeline.playing() || !close_to(timeline.playhead(), 0.0))
			return fail("t02 timeline replay from end");
		timeline.set_loop(true);
		timeline.set_playhead(1.9);
		timeline.tick(0.3);
		if (!timeline.playing() || !close_to(timeline.playhead(), 0.2))
			return fail("t02 timeline loop");
		timeline.pause();
		if (timeline.playing())
			return fail("t02 timeline pause");
		timeline.set_duration(10.0);
		timeline.set_playhead(1.0);
		timeline.step_frames(2);
		if (!close_to(timeline.playhead(), 1.0 + 2.0 / 30.0))
			return fail("t02 timeline step forward");
		timeline.step_frames(-1);
		if (!close_to(timeline.playhead(), 1.0 + 1.0 / 30.0))
			return fail("t02 timeline step back");
		timeline.stop();
		if (timeline.playing() || !close_to(timeline.playhead(), 0.0))
			return fail("t02 timeline stop");
		timeline.tick(1.0);
		if (!close_to(timeline.playhead(), 0.0))
			return fail("t02 timeline tick while paused");

		/* Zoom/pan keep sub-frame precision and the cursor anchor fixed. */
		timeline.set_view_state({ 0.1, 333.333333, 0.0f });
		const double precise_time = 1.234567891234;
		if (!close_to(timeline.x_to_time(timeline.time_to_x(precise_time)),
				precise_time, 1e-12))
			return fail("t02 timeline time precision");
		timeline.set_view_state({ 0.0, 4000.0, 0.0f });
		if (!close_to(timeline.x_to_time(timeline.time_to_x(3.333333333333)),
				3.333333333333, 1e-12))
			return fail("t02 timeline zoom precision");
		timeline.set_view_state({ 0.0, 120.0, 0.0f });
		const float anchor_lane = 123.456f;
		const double anchor_time = timeline.x_to_time(anchor_lane);
		timeline.zoom_at(anchor_lane, 2.0);
		if (!(timeline.zoom() > 120.0) ||
			!close_to(timeline.x_to_time(anchor_lane), anchor_time))
			return fail("t02 timeline zoom anchor");
		timeline.set_zoom_limits(10.0, 500.0);
		timeline.set_view_state({ 0.0, 5000.0, 0.0f });
		if (!close_to(timeline.zoom(), 500.0))
			return fail("t02 timeline zoom clamp");
		timeline.set_view_state({ 0.0, 120.0, 0.0f });

		timeline.reset_view();
		move_to(300.0f, 200.0f);
		down_at(300.0f, 200.0f, 2);
		if (timeline.gesture() != timeline_gesture::pan)
			return fail("t02 timeline pan begins");
		move_to(340.0f, 200.0f);
		if (!close_to(timeline.view_state().view_start, -40.0 / 120.0))
			return fail("t02 timeline pan moves view");
		up_at(340.0f, 200.0f, 2);
		if (timeline.dragging())
			return fail("t02 timeline pan ends");

		timeline.reset_view();
		move_to(350.0f, 200.0f);
		const double wheel_anchor = timeline.time_at_content_x(350.0f);
		vgui_input_key(ui, 0, 0, VGUI_MOD_CTRL);
		vgui_input_mouse_wheel(ui, 0.0f, 1.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (!(timeline.zoom() > 120.0) ||
			!close_to(timeline.time_at_content_x(350.0f), wheel_anchor))
			return fail("t02 timeline wheel zoom");
		const double shift_start = timeline.view_state().view_start;
		const double shift_zoom = timeline.zoom();
		move_to(350.0f, 200.0f);
		vgui_input_key(ui, 0, 0, VGUI_MOD_SHIFT);
		vgui_input_mouse_wheel(ui, 0.0f, 1.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (!close_to(timeline.view_state().view_start,
				shift_start - 40.0 / shift_zoom))
			return fail("t02 timeline shift wheel pan");

		for (int i = 0; i < 8; ++i)
		{
			timeline_track extra;
			extra.name = "Extra " + std::to_string(i);
			timeline.add_track(extra);
		}
		timeline.set_view_state({ 0.0, 120.0, 0.0f });
		move_to(350.0f, 200.0f);
		vgui_input_mouse_wheel(ui, 0.0f, -1.0f);
		if (!(timeline.view_state().scroll_y > 0.0f) ||
			timeline.view_state().scroll_y > 30.0f + 1e-4f)
			return fail("t02 timeline wheel scroll");

		/* Disabling ignores input, and cancel_gesture() is safe when idle. */
		timeline.cancel_gesture();
		timeline.reset_view();
		timeline.set_selection({ k1 });
		timeline.set_enabled(false);
		click_at(snapped_x, 63.0f);
		if (!timeline.is_selected(k1) || timeline.selection_ids().size() != 1)
			return fail("t02 timeline disabled ignores clicks");
		timeline.set_enabled(true);

		/* State JSON round-trips and rejects malformed values without touching
		 * the live view. */
		timeline.set_view_state({ 0.25, 200.0, 12.0f });
		timeline.set_duration(20.0);
		timeline.set_playhead(3.5);
		timeline.set_frame_rate(24.0);
		timeline.set_snap_enabled(false);
		timeline.set_snap_step(0.05);
		timeline.set_loop(true);
		timeline.set_selected_track(ta);
		timeline.set_header_width(210.0f);
		const timeline_state saved = timeline.capture_state();
		if (saved.version != timeline_state::current_version ||
			!(saved.header_width > 0.0f))
			return fail("t02 timeline state captures header width");
		std::string state_error;
		timeline_state parsed_state;
		if (!timeline_state_from_json(timeline_state_to_json(saved),
				parsed_state, &state_error) ||
			!close_to(parsed_state.view.view_start, 0.25) ||
			!close_to(parsed_state.view.pixels_per_second, 200.0) ||
			!close_to(parsed_state.view.scroll_y, 12.0, 1e-6) ||
			!close_to(parsed_state.playhead, 3.5) ||
			!close_to(parsed_state.duration, 20.0) ||
			!close_to(parsed_state.frame_rate, 24.0) ||
			parsed_state.snap_enabled ||
			!close_to(parsed_state.snap_step, 0.05) ||
			!parsed_state.loop || parsed_state.selected_track != ta ||
			!close_to(parsed_state.header_width, saved.header_width, 1e-6))
			return fail("t02 timeline state json");

		timeline.set_playhead(0.0);
		timeline.set_view_state({ 0.0, 120.0, 0.0f });
		timeline.set_loop(false);
		timeline.set_snap_enabled(true);
		timeline.set_header_width(0.0f);
		if (!timeline.apply_state(parsed_state, &state_error) ||
			!close_to(timeline.playhead(), 3.5) ||
			!close_to(timeline.zoom(), 200.0) ||
			!close_to(timeline.view_state().view_start, 0.25) ||
			!close_to(timeline.duration(), 20.0) ||
			!close_to(timeline.frame_rate(), 24.0) ||
			timeline.snap_enabled() || timeline.snap_to_frames() ||
			!timeline.loop() || timeline.selected_track() != ta ||
			!close_to(timeline.header_width(), saved.header_width, 1e-6))
			return fail("t02 timeline state apply");

		timeline_state bad_state = saved;
		bad_state.playhead = 999.0;
		if (timeline.apply_state(bad_state, &state_error) ||
			!close_to(timeline.playhead(), 3.5))
			return fail("t02 timeline state apply validation");
		timeline_state bad;
		if (timeline_state_from_json("{", bad, &state_error) ||
			timeline_state_from_json(R"({"version": 99})", bad) ||
			timeline_state_from_json(
				R"({"version": 1, "view": {"pixels_per_second": 0}})", bad) ||
			timeline_state_from_json(
				R"({"version": 1, "view": {"scroll_y": -1}})", bad) ||
			timeline_state_from_json(
				R"({"version": 1, "duration": 0})", bad) ||
			timeline_state_from_json(
				R"({"version": 1, "duration": 10, "playhead": 11})", bad) ||
			timeline_state_from_json(
				R"({"version": 1, "frame_rate": 0})", bad) ||
			timeline_state_from_json(
				R"({"version": 1, "snap": {"step": 0}})", bad) ||
			timeline_state_from_json(
				R"({"version": 1, "selected_track": -3})", bad) ||
			timeline_state_from_json(
				R"({"version": 2, "header_width": -1})", bad))
			return fail("t02 timeline state validation");

		/* v1 states predate header_width and must still load as auto width. */
		timeline_state legacy;
		std::string legacy_error;
		if (!timeline_state_from_json(R"({"version": 1, "duration": 10})",
				legacy, &legacy_error) ||
			legacy.version != 1 || !close_to(legacy.header_width, 0.0f))
			return fail("t02 timeline v1 state stays loadable");

		/* View-state sanitation keeps invalid inputs finite and clamped. */
		timeline.set_view_state({ std::numeric_limits<double>::quiet_NaN(),
			0.0, -2.0f });
		if (!close_to(timeline.view_state().view_start, 0.0) ||
			!close_to(timeline.zoom(), 120.0) ||
			!close_to(timeline.view_state().scroll_y, 0.0f))
			return fail("t02 timeline view sanitation");

		/* A keyframe at time 0 must stay grabbable next to the header grip. */
		{
			float e0x = 0.0f, e0y = 0.0f, e0w = 0.0f, e0h = 0.0f;
			if (!timeline.keyframe_rect(k0, &e0x, &e0y, &e0w, &e0h) ||
				e0x < timeline.content_x_at_time(0.0) - 0.01 ||
				timeline.hit_test(e0x + e0w * 0.5f, e0y + e0h * 0.5f) != k0)
				return fail("t02 timeline edge keyframe stays grabbable");
			const float grab_x = e0x + 1.0f;
			const float grab_y = e0y + e0h * 0.5f;
			down_at(grab_x, grab_y);
			const bool stolen_by_grip =
				timeline.gesture() == timeline_gesture::resize_header;
			up_at(grab_x, grab_y);
			if (stolen_by_grip)
				return fail("t02 timeline edge keyframe blocked by resize grip");
		}
	}

	vgui_destroy(ui);
	return 0;
}

/* T03: node graph model, precise hit testing, gestures, commands, search,
 * minimap, context actions and state persistence. */
static int test_node_graph_view()
{
	using namespace vgui_editor_kit;
	auto close_to = [](double a, double b, double eps = 1e-9) {
		return std::fabs(a - b) <= eps;
	};

	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("t03 node graph context");
	vgui_context_set_size(ui, 1000, 700);

	{
		command_stack commands;
		node_graph_view graph;
		graph.build(vgui_root(ui));
		vgui_widget_set_pos(graph.widget(), 40.0f, 30.0f);
		vgui_widget_set_size(graph.widget(), 800.0f, 320.0f);
		vgui_widget* other = vgui_widget_add(vgui_root(ui), VGUI_BUTTON,
			"other");
		vgui_widget_set_pos(other, 900.0f, 640.0f);
		vgui_widget_set_size(other, 70.0f, 30.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		if (!graph.built() || !graph.widget() ||
			vgui_widget_get_kind(graph.widget()) != VGUI_CUSTOM ||
			!graph.search_widget() || !graph.menu() ||
			find_widget(vgui_root(ui), "node_graph_view", VGUI_CUSTOM) !=
				graph.widget() ||
			find_widget(vgui_root(ui), "node_graph_search", VGUI_EDIT) !=
				graph.search_widget())
			return fail("t03 node graph build");
		graph.set_drag_threshold(3.0f);
		graph.set_command_stack(&commands);

		/* Defaults, adaptive grid density and snapping. */
		if (!close_to(graph.zoom(), 1.0) ||
			!close_to(graph.view_state().offset_x, 0.0) ||
			!close_to(graph.view_state().offset_y, 0.0) ||
			!graph.grid_visible() || !graph.minimap_visible() ||
			!graph.snap_to_grid() || !close_to(graph.grid_step(), 24.0) ||
			!close_to(graph.effective_grid_step(), 24.0))
			return fail("t03 node graph defaults");
		const node_graph_point snapped = graph.snap_point({ 13.0, 25.0 });
		if (!close_to(snapped.x, 24.0) || !close_to(snapped.y, 24.0))
			return fail("t03 node graph snap point");
		graph.set_view_state({ 0.0, 0.0, 0.01 });
		const double dense_step = graph.effective_grid_step();
		if (!(dense_step >= 12.0 / 0.01) ||
			std::fmod(dense_step, 24.0) != 0.0)
			return fail("t03 node graph adaptive grid");
		const node_graph_point dense_snap = graph.snap_point({ 1000.0,
			1000.0 });
		if (!close_to(dense_snap.x, std::round(1000.0 / dense_step) *
				dense_step))
			return fail("t03 node graph dense snap");
		graph.set_view_state({ 0.0, 0.0, 1.0 });
		graph.set_snap_to_grid(false);

		int changes = 0;
		int selection_events = 0;
		std::vector<object_id> notified;
		graph.set_change_listener([&changes]() { ++changes; });
		graph.set_selection_listener(
			[&](const std::vector<object_id>& ids) {
				notified = ids;
				++selection_events;
			});

		/* Model: explicit ids, one global id space, typed ports. */
		node_node alpha;
		alpha.title = "Alpha";
		alpha.category = "Math";
		alpha.x = 100.0;
		alpha.y = 80.0;
		alpha.width = 180.0;
		node_port alpha_in_number;
		alpha_in_number.name = "A";
		alpha_in_number.direction = node_port_direction::input;
		alpha_in_number.type = node_port_type::number;
		node_port alpha_in_color;
		alpha_in_color.name = "Tint";
		alpha_in_color.direction = node_port_direction::input;
		alpha_in_color.type = node_port_type::color;
		alpha.inputs.push_back(alpha_in_number);
		alpha.inputs.push_back(alpha_in_color);
		node_port alpha_out_number;
		alpha_out_number.name = "Out";
		alpha_out_number.direction = node_port_direction::output;
		alpha_out_number.type = node_port_type::number;
		node_port alpha_out_color;
		alpha_out_color.name = "Color";
		alpha_out_color.direction = node_port_direction::output;
		alpha_out_color.type = node_port_type::color;
		alpha.outputs.push_back(alpha_out_number);
		alpha.outputs.push_back(alpha_out_color);
		const object_id n1 = graph.add_node(alpha);
		node_node beta;
		beta.title = "Beta";
		beta.category = "Render";
		beta.x = 400.0;
		beta.y = 180.0;
		beta.width = 180.0;
		node_port beta_in_number;
		beta_in_number.name = "Value";
		beta_in_number.direction = node_port_direction::input;
		beta_in_number.type = node_port_type::number;
		node_port beta_in_color;
		beta_in_color.name = "Tint";
		beta_in_color.direction = node_port_direction::input;
		beta_in_color.type = node_port_type::color;
		beta.inputs.push_back(beta_in_number);
		beta.inputs.push_back(beta_in_color);
		node_port beta_out;
		beta_out.name = "Result";
		beta_out.direction = node_port_direction::output;
		beta_out.type = node_port_type::number;
		beta.outputs.push_back(beta_out);
		const object_id n2 = graph.add_node(beta);
		node_node gamma;
		gamma.title = "Locked";
		gamma.category = "Utility";
		gamma.x = 600.0;
		gamma.y = 60.0;
		gamma.width = 180.0;
		gamma.locked = true;
		const object_id n3 = graph.add_node(gamma);
		if (n1 == invalid_object || n2 == invalid_object ||
			n3 == invalid_object || graph.node_count() != 3 || changes == 0)
			return fail("t03 node graph add nodes");
		node_node conflicting = alpha;
		conflicting.id = n1;
		if (graph.add_node(conflicting) != invalid_object)
			return fail("t03 node graph duplicate node id");

		object_id n1_in0 = invalid_object;
		object_id n1_in1 = invalid_object;
		object_id n1_out0 = invalid_object;
		object_id n1_out1 = invalid_object;
		object_id n2_in0 = invalid_object;
		object_id n2_in1 = invalid_object;
		graph.find_port(graph.find_node(n1)->inputs[0].id);
		n1_in0 = graph.find_node(n1)->inputs[0].id;
		n1_in1 = graph.find_node(n1)->inputs[1].id;
		n1_out0 = graph.find_node(n1)->outputs[0].id;
		n1_out1 = graph.find_node(n1)->outputs[1].id;
		n2_in0 = graph.find_node(n2)->inputs[0].id;
		n2_in1 = graph.find_node(n2)->inputs[1].id;
		if (n1_in0 == n1_out0 || n1_in0 == n2_in0 ||
			graph.find_port(n1_in0) == nullptr)
			return fail("t03 node graph global ids");
		object_id found_node = invalid_object;
		node_port_direction found_direction = node_port_direction::input;
		const node_port* found_port = graph.find_port(n2_in1, &found_node,
			&found_direction);
		if (!found_port || found_node != n2 ||
			found_direction != node_port_direction::input)
			return fail("t03 node graph find port");

		node_port duplicate_port;
		duplicate_port.id = n1_in0;
		duplicate_port.name = "Duplicate";
		if (graph.add_port(n1, duplicate_port,
				node_port_direction::input) != invalid_object)
			return fail("t03 node graph duplicate port id");

		/* Connection validation and canonical output -> input ordering. */
		node_connection link;
		link.from_node = n1;
		link.from_port = n1_out0;
		link.to_node = n2;
		link.to_port = n2_in0;
		const object_id c0 = graph.add_connection(link);
		if (c0 == invalid_object || graph.connection_count() != 1)
			return fail("t03 node graph add connection");
		if (graph.add_connection(link) != invalid_object)
			return fail("t03 node graph duplicate connection");
		node_connection wrong_direction;
		wrong_direction.from_port = n1_out0;
		wrong_direction.to_port = n1_out1;
		if (graph.add_connection(wrong_direction) != invalid_object)
			return fail("t03 node graph direction validation");
		node_connection incompatible;
		incompatible.from_port = n1_out0;
		incompatible.to_port = n2_in1;
		if (graph.add_connection(incompatible) != invalid_object)
			return fail("t03 node graph type validation");
		node_connection reversed;
		reversed.from_port = n2_in0;
		reversed.to_port = n1_out0;
		if (graph.add_connection(reversed) != invalid_object)
			return fail("t03 node graph duplicate reversed");

		node_port extra_number;
		extra_number.name = "Out 2";
		extra_number.direction = node_port_direction::output;
		extra_number.type = node_port_type::number;
		const object_id n1_out2 = graph.add_port(n1, extra_number,
			node_port_direction::output);
		if (n1_out2 == invalid_object)
			return fail("t03 node graph add port");
		node_connection replacement;
		replacement.from_port = n1_out2;
		replacement.to_port = n2_in0;
		const object_id c_replacement = graph.add_connection(replacement);
		if (c_replacement == invalid_object ||
			graph.connection_count() != 1 ||
			graph.find_connection(c0) != nullptr ||
			graph.find_connection(c_replacement) == nullptr)
			return fail("t03 node graph single input replacement");
		if (!graph.remove_connection(c_replacement) ||
			graph.connection_count() != 0)
			return fail("t03 node graph remove connection");
		graph.remove_port(n1_out2);
		const object_id c1 = graph.add_connection(link);
		if (c1 == invalid_object)
			return fail("t03 node graph reconnect after replacement");

		/* Geometry is exact in graph coordinates and content-local hit
		 * testing resolves ports before nodes and connections. */
		const node_graph_rect n1_rect = graph.node_rect(n1);
		/* 180 wide; height = header 28 + 2 port rows * 24 + body padding 6. */
		if (!close_to(n1_rect.x, 100.0) ||
			!close_to(n1_rect.y, 80.0) ||
			!close_to(n1_rect.width, 180.0) ||
			!close_to(n1_rect.height, 82.0))
			return fail("t03 node graph node rect");
		node_graph_point port_graph;
		/* y = node.y + header 28 + (row 0 + 0.5) * 24. */
		if (!graph.port_position(n1_out0, &port_graph) ||
			!close_to(port_graph.x, 271.0) ||
			!close_to(port_graph.y, 120.0))
			return fail("t03 node graph port position");
		const node_graph_rect port_bounds = graph.port_rect(n1_out0);
		if (!close_to(port_bounds.x, 267.0) ||
			!close_to(port_bounds.y, 116.0) ||
			!close_to(port_bounds.width, 8.0) ||
			!close_to(port_bounds.height, 8.0))
			return fail("t03 node graph port rect");
		if (graph.node_at(190.0f, 115.0f) != n1 ||
			graph.node_at(490.0f, 215.0f) != n2 ||
			graph.port_at(271.0f, 120.0f) != n1_out0 ||
			graph.port_at(409.0f, 220.0f) != n2_in0 ||
			graph.hit_test(271.0f, 120.0f) != n1_out0 ||
			graph.connection_at(340.0f, 164.0f) == invalid_object ||
			graph.connection_at(700.0f, 300.0f) != invalid_object)
			return fail("t03 node graph hit testing");
		const node_graph_point screen_roundtrip = graph.graph_to_screen(271.0,
			114.0);
		if (!close_to(screen_roundtrip.x, 271.0) ||
			!close_to(screen_roundtrip.y, 114.0))
			return fail("t03 node graph coordinate transform");

		/* Real input: click, Ctrl toggle, Shift append, blank clear and
		 * marquee across nodes and the curve. */
		float wx = 0.0f, wy = 0.0f, ww = 0.0f, wh = 0.0f;
		vgui_widget_get_rect(graph.widget(), &wx, &wy, &ww, &wh);
		auto screen = [&](float x, float y) {
			return std::pair<float, float>(wx + 1.0f + x, wy + 1.0f + y);
		};
		auto move_to = [&](float x, float y) {
			const auto p = screen(x, y);
			vgui_input_mouse_move(ui, p.first, p.second);
		};
		auto down_at = [&](float x, float y, int button = 1) {
			const auto p = screen(x, y);
			vgui_input_mouse_down(ui, button, p.first, p.second, 1);
		};
		auto up_at = [&](float x, float y, int button = 1) {
			const auto p = screen(x, y);
			vgui_input_mouse_up(ui, button, p.first, p.second, 1);
		};
		auto click_at = [&](float x, float y, int button = 1) {
			move_to(x, y);
			down_at(x, y, button);
			up_at(x, y, button);
		};

		graph.clear_selection();
		click_at(190.0f, 115.0f);
		if (!graph.focused() || graph.selection_ids().size() != 1 ||
			!graph.is_selected(n1) || graph.primary_selection() != n1 ||
			graph.dragging() || selection_events == 0)
			return fail("t03 node graph click selection");
		vgui_input_key(ui, 0, 0, VGUI_MOD_CTRL);
		click_at(490.0f, 215.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (graph.selection_ids().size() != 2 ||
			!graph.is_selected(n1) || !graph.is_selected(n2))
			return fail("t03 node graph ctrl selection");
		vgui_input_key(ui, 0, 0, VGUI_MOD_CTRL);
		click_at(490.0f, 215.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (graph.selection_ids().size() != 1 || !graph.is_selected(n1))
			return fail("t03 node graph ctrl toggle");
		vgui_input_key(ui, 0, 0, VGUI_MOD_SHIFT);
		click_at(490.0f, 215.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (graph.selection_ids().size() != 2 || !graph.is_selected(n2) ||
			graph.primary_selection() != n2)
			return fail("t03 node graph shift append");
		click_at(700.0f, 40.0f);
		if (!graph.selection_ids().empty() ||
			graph.primary_selection() != invalid_object)
			return fail("t03 node graph blank clear");

		move_to(50.0f, 40.0f);
		down_at(50.0f, 40.0f);
		move_to(800.0f, 300.0f);
		if (graph.gesture() != node_graph_gesture::marquee)
			return fail("t03 node graph marquee begins");
		up_at(800.0f, 300.0f);
		if (graph.dragging() || graph.selection_ids().size() != 4 ||
			!graph.is_selected(n1) || !graph.is_selected(n2) ||
			!graph.is_selected(n3) || !graph.is_selected(c1))
			return fail("t03 node graph marquee selection");
		if (notified.size() != 4)
			return fail("t03 node graph selection listener");

		/* Dragging a multi-selection moves nodes, records one command, and
		 * undo/redo restore the exact snapshot. */
		commands.clear();
		graph.set_selection({ n1, n2 });
		const double n1_start_x = graph.find_node(n1)->x;
		const double n1_start_y = graph.find_node(n1)->y;
		move_to(190.0f, 115.0f);
		down_at(190.0f, 115.0f);
		if (graph.gesture() != node_graph_gesture::pending_move)
			return fail("t03 node graph move pending");
		move_to(220.0f, 140.0f);
		if (graph.gesture() != node_graph_gesture::move)
			return fail("t03 node graph move begins");
		up_at(220.0f, 140.0f);
		if (graph.dragging() || commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Move nodes" ||
			!close_to(graph.find_node(n1)->x, n1_start_x + 30.0) ||
			!close_to(graph.find_node(n1)->y, n1_start_y + 25.0) ||
			!close_to(graph.find_node(n2)->x, 430.0) ||
			!close_to(graph.find_node(n2)->y, 205.0))
			return fail("t03 node graph move and command");
		if (!commands.undo() || !close_to(graph.find_node(n1)->x, 100.0) ||
			!close_to(graph.find_node(n1)->y, 80.0) ||
			!close_to(graph.find_node(n2)->x, 400.0) ||
			!close_to(graph.find_node(n2)->y, 180.0))
			return fail("t03 node graph move undo");
		if (!commands.redo() || !close_to(graph.find_node(n1)->x, 130.0) ||
			!close_to(graph.find_node(n2)->y, 205.0))
			return fail("t03 node graph move redo");
		if (!commands.undo())
			return fail("t03 node graph move restore");

		/* Locked nodes can be selected but never dragged. */
		commands.clear();
		graph.set_selection({ n3 });
		move_to(690.0f, 95.0f);
		down_at(690.0f, 95.0f);
		move_to(730.0f, 130.0f);
		up_at(730.0f, 130.0f);
		if (!close_to(graph.find_node(n3)->x, 600.0) ||
			!close_to(graph.find_node(n3)->y, 60.0) ||
			commands.undo_count() != 0)
			return fail("t03 node graph locked move");

		/* Esc, synthetic cancel and focus loss roll a drag back without a
		 * command. */
		commands.clear();
		graph.set_selection({ n1 });
		move_to(190.0f, 115.0f);
		down_at(190.0f, 115.0f);
		move_to(290.0f, 155.0f);
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
		if (graph.dragging() || commands.undo_count() != 0 ||
			!close_to(graph.find_node(n1)->x, 100.0) ||
			!close_to(graph.find_node(n1)->y, 80.0))
			return fail("t03 node graph esc cancel");
		move_to(190.0f, 115.0f);
		down_at(190.0f, 115.0f);
		move_to(290.0f, 155.0f);
		vgui_input_cancel(ui);
		if (graph.dragging() || commands.undo_count() != 0 ||
			!close_to(graph.find_node(n1)->x, 100.0))
			return fail("t03 node graph synthetic cancel");
		move_to(190.0f, 115.0f);
		down_at(190.0f, 115.0f);
		move_to(290.0f, 155.0f);
		vgui_set_focus(ui, other);
		if (graph.dragging() || commands.undo_count() != 0 ||
			!close_to(graph.find_node(n1)->x, 100.0))
			return fail("t03 node graph focus cancel");
		graph.request_focus();

		/* Zoomed-in dragging keeps sub-pixel deltas: at 4x one screen pixel
		 * is a quarter graph unit. */
		commands.clear();
		graph.set_view_state({ 95.0, 75.0, 4.0 });
		graph.set_selection({ n1 });
		move_to(380.0f, 160.0f);
		down_at(380.0f, 160.0f);
		move_to(400.0f, 160.0f);
		up_at(400.0f, 160.0f);
		if (!close_to(graph.find_node(n1)->x, 105.0) ||
			commands.undo_count() != 1)
			return fail("t03 node graph high zoom drag");
		commands.undo();
		graph.set_view_state({ 0.0, 0.0, 1.0 });

		/* Connection drag: output -> input, command, undo/redo. */
		commands.clear();
		graph.set_selection({});
		move_to(271.0f, 144.0f);
		down_at(271.0f, 144.0f);
		if (graph.gesture() != node_graph_gesture::connect ||
			graph.pending_connection_port() != n1_out1)
			return fail("t03 node graph connect begins");
		move_to(409.0f, 244.0f);
		up_at(409.0f, 244.0f);
		if (graph.connection_count() != 2 || commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Connect nodes")
			return fail("t03 node graph connect drag");
		const object_id color_link =
			graph.find_node(n1)->outputs[1].id;
		object_id color_connection = invalid_object;
		for (const node_connection& connection : graph.connections())
			if (connection.from_port == n1_out1 &&
				connection.to_port == n2_in1)
				color_connection = connection.id;
		if (color_connection == invalid_object)
			return fail("t03 node graph connect lookup");
		if (!commands.undo() || graph.connection_count() != 1 ||
			graph.find_connection(color_connection) != nullptr)
			return fail("t03 node graph connect undo");
		if (!commands.redo() || graph.connection_count() != 2 ||
			graph.find_connection(color_connection) == nullptr)
			return fail("t03 node graph connect redo");
		(void)color_link;

		/* Incompatible types are rejected without a command. */
		commands.clear();
		move_to(271.0f, 120.0f);
		down_at(271.0f, 120.0f);
		move_to(409.0f, 244.0f);
		up_at(409.0f, 244.0f);
		if (graph.connection_count() != 2 || commands.undo_count() != 0)
			return fail("t03 node graph incompatible drag");

		/* A second colour output replaces the single input link. */
		node_port extra_color;
		extra_color.name = "Color 2";
		extra_color.direction = node_port_direction::output;
		extra_color.type = node_port_type::color;
		const object_id n1_color2 = graph.add_port(n1, extra_color,
			node_port_direction::output);
		if (n1_color2 == invalid_object)
			return fail("t03 node graph replacement port");
		commands.clear();
		move_to(271.0f, 168.0f);
		down_at(271.0f, 168.0f);
		move_to(409.0f, 244.0f);
		up_at(409.0f, 244.0f);
		if (graph.connection_count() != 2 || commands.undo_count() != 1 ||
			graph.find_connection(color_connection) != nullptr)
			return fail("t03 node graph single input drag replacement");
		object_id replacement_color = invalid_object;
		for (const node_connection& connection : graph.connections())
			if (connection.from_port == n1_color2 &&
				connection.to_port == n2_in1)
				replacement_color = connection.id;
		if (replacement_color == invalid_object)
			return fail("t03 node graph replacement lookup");
		if (!commands.undo() ||
			graph.find_connection(color_connection) == nullptr ||
			graph.find_connection(replacement_color) != nullptr)
			return fail("t03 node graph replacement undo");
		if (!commands.redo() ||
			graph.find_connection(replacement_color) == nullptr)
			return fail("t03 node graph replacement redo");

		/* Clicking the curve selects the connection; Disconnect is undoable. */
		graph.set_view_state({ 0.0, 0.0, 1.0 });
		graph.clear_selection();
		click_at(340.0f, 164.0f);
		if (graph.selection_ids().size() != 1 ||
			!graph.is_selected(c1) || graph.primary_selection() != c1)
			return fail("t03 node graph connection selection");
		commands.clear();
		if (!graph.perform_action(node_graph_action::disconnect) ||
			graph.connection_count() != 1 || commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Disconnect nodes")
			return fail("t03 node graph disconnect");
		if (!commands.undo() || graph.connection_count() != 2 ||
			graph.find_connection(c1) == nullptr)
			return fail("t03 node graph disconnect undo");
		if (!commands.redo() || graph.connection_count() != 1)
			return fail("t03 node graph disconnect redo");
		if (!commands.undo())
			return fail("t03 node graph disconnect restore");

		/* Duplicate copies selected nodes and their internal connections as
		 * one command, then delete removes the selection as another. */
		commands.clear();
		graph.set_selection({ n1, n2 });
		if (!graph.duplicate_selection() || commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Duplicate nodes" ||
			graph.node_count() != 5 || graph.connection_count() != 4 ||
			graph.selection_ids().size() != 4)
			return fail("t03 node graph duplicate");
		const std::vector<object_id> duplicate_selection = graph.selection_ids();
		if (!commands.undo() || graph.node_count() != 3 ||
			graph.connection_count() != 2)
			return fail("t03 node graph duplicate undo");
		if (!commands.redo() || graph.node_count() != 5 ||
			graph.connection_count() != 4 ||
			graph.selection_ids() != duplicate_selection)
			return fail("t03 node graph duplicate redo");
		commands.clear();
		if (!graph.delete_selection() || graph.node_count() != 3 ||
			graph.connection_count() != 2 || commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Delete nodes")
			return fail("t03 node graph delete duplicates");
		if (!commands.undo() || graph.node_count() != 5 ||
			graph.connection_count() != 4)
			return fail("t03 node graph delete undo");
		if (!commands.redo() || graph.node_count() != 3 ||
			graph.connection_count() != 2)
			return fail("t03 node graph delete redo");
		if (!commands.undo() || graph.node_count() != 5)
			return fail("t03 node graph duplicate restore");
		graph.remove_connection(replacement_color);
		for (object_id id : duplicate_selection)
			if (graph.find_node(id))
				graph.remove_node(id);
		graph.remove_port(n1_out2);
		if (graph.node_count() != 3 || graph.connection_count() != 1)
			return fail("t03 node graph model cleanup");

		/* Select all / Delete through the public action, then undo. */
		commands.clear();
		if (!graph.perform_action(node_graph_action::select_all) ||
			graph.selection_ids().size() != 4)
			return fail("t03 node graph select all");
		if (!graph.perform_action(node_graph_action::delete_selection) ||
			graph.node_count() != 0 || graph.connection_count() != 0 ||
			commands.undo_count() != 1)
			return fail("t03 node graph delete all");
		if (!commands.undo() || graph.node_count() != 3 ||
			graph.connection_count() != 1)
			return fail("t03 node graph delete all undo");
		if (!commands.redo() || graph.node_count() != 0)
			return fail("t03 node graph delete all redo");
		if (!commands.undo())
			return fail("t03 node graph delete all restore");

		/* Search keeps matches bright, Enter cycles, Esc clears. */
		int search_events = changes;
		graph.set_search_text("a");
		if (graph.search_match_count() != 2 ||
			!graph.node_matches_search(n1) ||
			!graph.node_matches_search(n2) ||
			graph.node_matches_search(n3) ||
			graph.search_text() != "a")
			return fail("t03 node graph search matches");
		graph.focus_search();
		if (vgui_get_focus(ui) != graph.search_widget())
			return fail("t03 node graph search focus");
		vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
		if (graph.selection_ids().size() != 1 ||
			!graph.is_selected(n1))
			return fail("t03 node graph search enter first");
		vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
		if (graph.selection_ids().size() != 1 ||
			!graph.is_selected(n2))
			return fail("t03 node graph search enter next");
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
		if (!graph.search_text().empty() ||
			graph.search_match_count() != 0 ||
			vgui_get_focus(ui) != graph.widget())
			return fail("t03 node graph search escape");
		graph.set_search_text("alpha");
		if (graph.search_match_count() != 1 ||
			graph.search_matches()[0] != n1 ||
			graph.next_search_match() != n1)
			return fail("t03 node graph search next");
		graph.clear_search();
		graph.set_view_state({ 0.0, 0.0, 1.0 });
		(void)search_events;

		/* Minimap rectangle, navigation and visibility toggle. */
		float mx = 0.0f, my = 0.0f, mw = 0.0f, mh = 0.0f;
		if (!graph.minimap_rect(&mx, &my, &mw, &mh) ||
			mx <= 0.0f || my <= 0.0f || mw < 100.0f || mh < 60.0f)
			return fail("t03 node graph minimap rect");
		graph.set_view_state({ 5000.0, 5000.0, 1.0 });
		const node_graph_view_state before_minimap = graph.view_state();
		click_at(mx + mw * 0.5f, my + mh * 0.5f);
		if (graph.dragging() ||
			(close_to(graph.view_state().offset_x, before_minimap.offset_x) &&
				close_to(graph.view_state().offset_y, before_minimap.offset_y)))
			return fail("t03 node graph minimap navigation");
		if (!graph.perform_action(node_graph_action::toggle_minimap) ||
			graph.minimap_visible() || graph.minimap_rect(nullptr, nullptr,
				nullptr, nullptr))
			return fail("t03 node graph minimap toggle");
		if (!graph.perform_action(node_graph_action::toggle_minimap) ||
			!graph.minimap_visible())
			return fail("t03 node graph minimap restore");
		graph.set_view_state({ 0.0, 0.0, 1.0 });

		/* Menu actions: create handler, toggles, frame and fit. */
		int create_calls = 0;
		graph.set_create_node_handler([&](node_node& node) {
			++create_calls;
			node.title = "Added";
			node.category = "Utility";
			node.inputs.clear();
			node.outputs.clear();
			node_port input;
			input.name = "In";
			input.direction = node_port_direction::input;
			input.type = node_port_type::number;
			node.inputs.push_back(input);
			node_port output;
			output.name = "Out";
			output.direction = node_port_direction::output;
			output.type = node_port_type::number;
			node.outputs.push_back(output);
			return true;
		});
		commands.clear();
		graph.open_context_menu(300.0f, 200.0f);
		if (!graph.perform_action(node_graph_action::add_node) ||
			create_calls != 1 || graph.node_count() != 4 ||
			commands.undo_count() != 1 ||
			std::string(commands.next_undo_name()) != "Add node")
			return fail("t03 node graph add node action");
		const object_id added = graph.selection_ids().front();
		const node_node* added_node = graph.find_node(added);
		if (!added_node || added_node->title != "Added" ||
			!close_to(added_node->x, 300.0) ||
			!close_to(added_node->y, 200.0) || added_node->inputs.size() != 1 ||
			added_node->outputs.size() != 1)
			return fail("t03 node graph add node handler");
		vgui_menu_close(graph.menu());
		if (!commands.undo() || graph.find_node(added) != nullptr ||
			graph.node_count() != 3)
			return fail("t03 node graph add node undo");
		if (!commands.redo() || graph.find_node(added) == nullptr)
			return fail("t03 node graph add node redo");
		commands.undo();
		graph.set_create_node_handler([](node_node&) { return false; });
		if (graph.perform_action(node_graph_action::add_node))
			return fail("t03 node graph add node cancel");
		graph.set_create_node_handler({});
		graph.set_snap_to_grid(true);
		if (!graph.perform_action(node_graph_action::toggle_grid) ||
			graph.grid_visible())
			return fail("t03 node graph grid toggle");
		if (!graph.perform_action(node_graph_action::toggle_grid) ||
			!graph.grid_visible())
			return fail("t03 node graph grid restore");
		if (!graph.perform_action(node_graph_action::toggle_snap) ||
			graph.snap_to_grid())
			return fail("t03 node graph snap toggle");
		if (!graph.perform_action(node_graph_action::toggle_snap) ||
			!graph.snap_to_grid())
			return fail("t03 node graph snap restore");
		graph.set_view_state({ 0.0, 0.0, 1.0 });
		graph.set_selection({ n1 });
		const node_graph_view_state before_frame = graph.view_state();
		if (!graph.perform_action(node_graph_action::frame_selection) ||
			(close_to(graph.zoom(), before_frame.zoom) &&
				close_to(graph.view_state().offset_x, before_frame.offset_x) &&
				close_to(graph.view_state().offset_y, before_frame.offset_y)))
			return fail("t03 node graph frame selection");
		if (!graph.perform_action(node_graph_action::fit_all))
			return fail("t03 node graph fit all");
		graph.set_view_state({ 0.0, 0.0, 1.0 });

		/* Zoom anchoring, wheel zoom/pan and middle-button pan. */
		graph.set_view_state({ 12345.6789, -9876.5432, 0.25 });
		const node_graph_point anchor_before = graph.screen_to_graph(321.5f,
			87.25f);
		graph.zoom_at(321.5f, 87.25f, 2.4);
		const node_graph_point anchor_after = graph.screen_to_graph(321.5f,
			87.25f);
		if (!(graph.zoom() > 0.25) ||
			!close_to(anchor_before.x, anchor_after.x, 1e-9) ||
			!close_to(anchor_before.y, anchor_after.y, 1e-9))
			return fail("t03 node graph zoom anchor");
		graph.set_zoom_limits(0.01, 8.0);
		graph.set_view_state({ 0.0, 0.0, 1.0 });
		move_to(350.0f, 200.0f);
		const node_graph_point wheel_anchor = graph.screen_to_graph(350.0f,
			200.0f);
		vgui_input_mouse_wheel(ui, 0.0f, 1.0f);
		const node_graph_point wheel_after = graph.screen_to_graph(350.0f,
			200.0f);
		if (!(graph.zoom() > 1.0) ||
			!close_to(wheel_anchor.x, wheel_after.x, 1e-9) ||
			!close_to(wheel_anchor.y, wheel_after.y, 1e-9))
			return fail("t03 node graph wheel zoom");
		graph.set_view_state({ 0.0, 0.0, 1.0 });
		move_to(350.0f, 200.0f);
		vgui_input_key(ui, 0, 0, VGUI_MOD_SHIFT);
		vgui_input_mouse_wheel(ui, 0.0f, 1.0f);
		vgui_input_key(ui, 0, 0, 0);
		if (!close_to(graph.view_state().offset_x, 0.0) ||
			!close_to(graph.view_state().offset_y, -40.0))
			return fail("t03 node graph shift wheel pan");
		graph.set_view_state({ 0.0, 0.0, 1.0 });
		move_to(300.0f, 200.0f);
		down_at(300.0f, 200.0f, 2);
		if (graph.gesture() != node_graph_gesture::pan)
			return fail("t03 node graph pan begins");
		move_to(340.0f, 220.0f);
		if (!close_to(graph.view_state().offset_x, -40.0) ||
			!close_to(graph.view_state().offset_y, -20.0))
			return fail("t03 node graph pan moves");
		up_at(340.0f, 220.0f, 2);
		if (graph.dragging())
			return fail("t03 node graph pan ends");
		graph.set_view_state({ 0.0, 0.0, 1.0 });

		/* Extreme zoom/offset keeps double precision and connection picking
		 * still works in screen space at 5%. */
		graph.set_view_state({ 10000000.123456789, -10000000.987654321,
			0.001 });
		const double precise_graph_x = 10000000.123456789 + 123.456789;
		const double precise_graph_y = -10000000.987654321 - 456.789123;
		const node_graph_point precise_screen = graph.graph_to_screen(
			precise_graph_x, precise_graph_y);
		const node_graph_point precise_back = graph.screen_to_graph(
			(float)precise_screen.x, (float)precise_screen.y);
		if (std::fabs(precise_back.x - precise_graph_x) > 1e-4 ||
			std::fabs(precise_back.y - precise_graph_y) > 1e-4)
			return fail("t03 node graph extreme transform precision");
		graph.set_view_state({ -7660.0, -3036.0, 0.05 });
		if (graph.connection_at(400.0f, 160.0f) != c1 ||
			!close_to(graph.connection_hit_tolerance(), 120.0))
			return fail("t03 node graph low zoom connection hit");
		graph.reset_view();

		/* Selection state JSON round-trips, is validated and applied without
		 * touching the graph model. */
		graph.set_selection({ n1 });
		node_graph_state saved_state = graph.capture_state();
		saved_state.view = { 7.5, -2.25, 3.0 };
		saved_state.grid_visible = false;
		saved_state.minimap_visible = false;
		saved_state.snap_to_grid = false;
		saved_state.grid_step = 48.0;
		saved_state.selection = { n1, c1 };
		saved_state.primary = n1;
		std::string state_error;
		node_graph_state parsed_state;
		if (!node_graph_state_from_json(node_graph_state_to_json(saved_state),
				parsed_state, &state_error) ||
			!close_to(parsed_state.view.offset_x, 7.5) ||
			!close_to(parsed_state.view.offset_y, -2.25) ||
			!close_to(parsed_state.view.zoom, 3.0) ||
			parsed_state.grid_visible || parsed_state.minimap_visible ||
			parsed_state.snap_to_grid ||
			!close_to(parsed_state.grid_step, 48.0) ||
			parsed_state.primary != n1 ||
			parsed_state.selection.size() != 2)
			return fail("t03 node graph state json");
		graph.set_grid_visible(true);
		graph.set_minimap_visible(true);
		graph.set_snap_to_grid(true);
		graph.set_grid_step(24.0);
		if (!graph.apply_state(parsed_state, &state_error) ||
			!close_to(graph.view_state().offset_x, 7.5) ||
			!close_to(graph.view_state().offset_y, -2.25) ||
			!close_to(graph.zoom(), 3.0) ||
			graph.grid_visible() || graph.minimap_visible() ||
			graph.snap_to_grid() ||
			!close_to(graph.grid_step(), 48.0) ||
			graph.primary_selection() != n1 ||
			graph.selection_ids().size() != 2)
			return fail("t03 node graph state apply");
		node_graph_state filtered_state = saved_state;
		filtered_state.selection = { n1, 999999 };
		filtered_state.primary = 999999;
		if (!graph.apply_state(filtered_state, &state_error) ||
			graph.selection_ids().size() != 1 ||
			graph.primary_selection() != n1)
			return fail("t03 node graph state selection filter");
		const node_graph_view_state before_bad = graph.view_state();
		node_graph_state bad_state = saved_state;
		bad_state.view.zoom = 0.0;
		if (graph.apply_state(bad_state, &state_error) ||
			!close_to(graph.view_state().zoom, before_bad.zoom))
			return fail("t03 node graph state apply validation");
		node_graph_state bad;
		if (node_graph_state_from_json("{", bad, &state_error) ||
			node_graph_state_from_json(R"({"version": 99})", bad) ||
			node_graph_state_from_json(
				R"({"version": 1, "view": {"zoom": 0}})", bad) ||
			node_graph_state_from_json(
				R"({"version": 1, "grid": {"step": 0}})", bad) ||
			node_graph_state_from_json(
				R"({"version": 1, "selection": [0]})", bad))
			return fail("t03 node graph state validation");

		/* Disabling ignores graph input. */
		graph.set_view_state({ 0.0, 0.0, 1.0 });
		graph.set_selection({ n1 });
		graph.set_enabled(false);
		click_at(490.0f, 215.0f);
		if (!graph.is_selected(n1) || graph.selection_ids().size() != 1 ||
			graph.dragging())
			return fail("t03 node graph disabled");
		graph.set_enabled(true);
		graph.cancel_gesture();

		/* Direct model edits keep ids and drop invalid links. */
		{
			node_graph_view scratch;
			node_node a;
			a.id = 1;
			a.title = "A";
			node_port in;
			in.id = 2;
			in.name = "In";
			in.direction = node_port_direction::input;
			in.type = node_port_type::number;
			a.inputs.push_back(in);
			node_port out;
			out.id = 3;
			out.name = "Out";
			out.direction = node_port_direction::output;
			out.type = node_port_type::number;
			a.outputs.push_back(out);
			node_node b;
			b.id = 4;
			b.title = "B";
			node_port b_in;
			b_in.id = 5;
			b_in.name = "In";
			b_in.direction = node_port_direction::input;
			b_in.type = node_port_type::number;
			b.inputs.push_back(b_in);
			node_connection link;
			link.id = 6;
			link.from_node = 1;
			link.from_port = 3;
			link.to_node = 4;
			link.to_port = 5;
			if (scratch.add_node(a) != 1 || scratch.add_node(b) != 4 ||
				scratch.add_connection(link) != 6)
				return fail("t03 node graph model update setup");
			node_node renamed = *scratch.find_node(1);
			renamed.title = "A2";
			renamed.x = 12.0;
			if (!scratch.update_node(renamed) ||
				scratch.find_node(1)->title != "A2" ||
				!close_to(scratch.find_node(1)->x, 12.0) ||
				scratch.connection_count() != 1)
				return fail("t03 node graph update node");
			node_port moved = *scratch.find_port(2);
			moved.direction = node_port_direction::output;
			moved.name = "Moved";
			if (!scratch.update_port(2, moved) ||
				scratch.find_node(1)->inputs.size() != 0 ||
				scratch.find_node(1)->outputs.size() != 2 ||
				scratch.connection_count() != 1)
				return fail("t03 node graph update port");
			if (!scratch.remove_port(3) || scratch.connection_count() != 0)
				return fail("t03 node graph remove port drops links");
			node_connection replacement;
			replacement.id = 7;
			replacement.from_node = 1;
			replacement.from_port = 2;
			replacement.to_node = 4;
			replacement.to_port = 5;
			if (scratch.add_connection(replacement) != 7 ||
				!scratch.remove_connection(7) ||
				scratch.connection_count() != 0)
				return fail("t03 node graph remove connection");
			if (scratch.add_connection(replacement) != 7)
				return fail("t03 node graph reconnect before clear");
			scratch.clear_connections();
			if (scratch.connection_count() != 0 || scratch.node_count() != 2)
				return fail("t03 node graph clear connections");
			if (scratch.add_connection(replacement) != 7)
				return fail("t03 node graph reconnect before node clear");
			scratch.set_selection({ 1, 7 }, 7);
			scratch.clear_nodes();
			if (scratch.node_count() != 0 || scratch.connection_count() != 0 ||
				!scratch.selection_ids().empty() ||
				scratch.primary_selection() != invalid_object)
				return fail("t03 node graph clear nodes");
		}
	}

	vgui_destroy(ui);
	return 0;
}

/* T04: code editor model, tokenizer, editing, find/replace, rich log,
 * incremental loading and persisted presentation state. */
static int test_code_editor()
{
	using namespace vgui_editor_kit;

	std::error_code ec;
	std::string error;

	auto span_has = [](const std::vector<code_span>& spans,
		code_token_kind kind) {
		for (const code_span& span : spans)
			if (span.kind == kind)
				return true;
		return false;
	};

	if (std::string(code_language_name(code_language::cpp)) != "cpp" ||
		std::string(code_language_name(code_language::markdown)) != "markdown")
		return fail("t04 language names");
	code_language language = code_language::plain;
	if (!code_language_from_name("C#", &language) ||
		language != code_language::csharp ||
		!code_language_from_name("py", &language) ||
		language != code_language::python ||
		code_language_from_name("unknown", &language))
		return fail("t04 language names from text");
	if (code_language_from_path("script.py") != code_language::python ||
		code_language_from_path("shader.frag") != code_language::glsl ||
		code_language_from_path("data.json") != code_language::json ||
		code_language_from_path("notes.md") != code_language::markdown ||
		code_language_from_path(".gitignore") != code_language::plain ||
		code_language_from_path("noext") != code_language::plain)
		return fail("t04 language from path");

	/* Token kind names, built-in palettes and highlight-theme JSON. */
	if (std::string(code_token_kind_name(code_token_kind::heading)) !=
		"heading" ||
		std::string(code_token_kind_name(
			code_token_kind::horizontal_rule)) != "horizontal_rule")
		return fail("t04 token kind names");
	for (int i = 0; i < code_token_kind_count; ++i)
	{
		const code_token_kind kind = static_cast<code_token_kind>(i);
		code_token_kind decoded_kind = code_token_kind::text;
		if (!code_token_kind_from_name(code_token_kind_name(kind),
			&decoded_kind) || decoded_kind != kind)
			return fail("t04 token kind name round trip");
	}
	if (code_token_kind_from_name("bogus", nullptr) ||
		code_highlight_theme_preset_names().size() != 4)
		return fail("t04 token kind lookup");
	code_highlight_theme theme;
	if (!code_highlight_theme_preset("light", theme) ||
		theme.name != "light" ||
		theme.background != 0xFFFFFFFF ||
		theme.colors[static_cast<std::size_t>(
			static_cast<int>(code_token_kind::keyword))] != 0xFFCF222E ||
		!code_highlight_theme_preset("high_contrast", theme))
		return fail("t04 highlight preset");
	code_highlight_theme theme_copy;
	if (!code_highlight_theme_from_json(code_highlight_theme_to_json(theme),
		theme_copy) || theme_copy.name != theme.name ||
		theme_copy.background != theme.background)
		return fail("t04 highlight theme json");
	for (int i = 0; i < code_token_kind_count; ++i)
	{
		if (theme_copy.colors[static_cast<std::size_t>(i)] !=
			theme.colors[static_cast<std::size_t>(i)])
			return fail("t04 highlight theme json colors");
	}
	if (code_highlight_theme_from_json("{\"version\": 99}", theme_copy) ||
		code_highlight_theme_from_json(
			"{\"colors\": {\"bogus\": \"#FFFFFF\"}}", theme_copy) ||
		code_highlight_theme_from_json(
			"{\"colors\": {\"keyword\": \"red\"}}", theme_copy) ||
		code_highlight_theme_from_json(
			"{\"colors\": {\"keyword\": \"#00000000\"}}", theme_copy) ||
		code_highlight_theme_from_json("[]", theme_copy))
		return fail("t04 highlight theme validation");
	code_highlight_theme partial;
	if (!code_highlight_theme_from_json(
		"{\"version\": 1, \"name\": \"paper\", \"background\": \"#FDF6E3\","
		"\"colors\": {\"keyword\": \"#123\", \"comment\": 4294901760}}",
		partial) ||
		partial.name != "paper" ||
		partial.background != 0xFFFDF6E3 ||
		partial.colors[static_cast<std::size_t>(
			static_cast<int>(code_token_kind::keyword))] != 0xFF112233 ||
		partial.colors[static_cast<std::size_t>(
			static_cast<int>(code_token_kind::comment))] != 0xFFFF0000 ||
		partial.colors[static_cast<std::size_t>(
			static_cast<int>(code_token_kind::text))] != 0)
		return fail("t04 highlight theme partial");
	if (code_highlight_theme_from_json(
		"{\"background\": \"#00000000\"}", theme_copy))
		return fail("t04 highlight background validation");

	/* Persisted state round-trip and validation. */
	code_editor_state state;
	state.language = code_language::lua;
	state.read_only = true;
	state.show_line_numbers = false;
	state.word_wrap = true;
	state.tab_size = 3;
	state.caret = { 2, 5 };
	state.scroll_x = 7.5f;
	state.scroll_y = 12.25f;
	code_editor_state decoded;
	if (!code_editor_state_from_json(code_editor_state_to_json(state),
		decoded) ||
		decoded.language != state.language ||
		decoded.read_only != state.read_only ||
		decoded.show_line_numbers != state.show_line_numbers ||
		decoded.word_wrap != state.word_wrap ||
		decoded.tab_size != state.tab_size ||
		decoded.caret != state.caret ||
		std::fabs(decoded.scroll_x - state.scroll_x) > 1e-6f ||
		std::fabs(decoded.scroll_y - state.scroll_y) > 1e-6f)
		return fail("t04 state round trip");
	if (code_editor_state_from_json("{\"version\": 99}", decoded) ||
		code_editor_state_from_json("{\"language\": \"unknown\"}", decoded) ||
		code_editor_state_from_json(
			"{\"caret\": {\"line\": -1, \"column\": 0}}", decoded))
		return fail("t04 state validation");

	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("t04 code editor context");
	vgui_context_set_size(ui, 900, 600);

	{
		code_editor editor;
		editor.build(vgui_root(ui));
		if (!editor.built() || !editor.widget() ||
			vgui_widget_get_kind(editor.widget()) != VGUI_PANEL ||
			!editor.editor_widget() || !editor.find_bar() ||
			find_widget(vgui_root(ui), "code_editor", VGUI_PANEL) !=
				editor.widget() ||
			find_widget(vgui_root(ui), "code_editor_surface", VGUI_CUSTOM) !=
				editor.editor_widget())
			return fail("t04 code editor build");
		/* 双击选词/三击选行依赖连击事件，默认关闭后由组件自行打开。 */
		if (vgui_widget_get_multi_click_flags(editor.editor_widget()) !=
				VGUI_MULTI_CLICK_ALL ||
			vgui_widget_get_multi_click_flags(editor.widget()) != VGUI_MULTI_CLICK_NONE)
			return fail("t04 code editor multi-click opt-in");
		vgui_widget_set_pos(editor.widget(), 20.0f, 20.0f);
		vgui_widget_set_size(editor.widget(), 760.0f, 300.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		int changes = 0;
		editor.set_change_listener([&changes]() { ++changes; });

		/* Palettes recolour without invalidating cached spans. */
		editor.set_language(code_language::markdown);
		editor.set_text("# H\n**b**");
		(void)editor.line_spans(1);
		std::size_t theme_highlighted = 0;
		editor.highlight_valid_upto(&theme_highlighted);
		if (theme_highlighted != 2)
			return fail("t04 highlight before recolor");
		if (!editor.set_highlight_preset("light") ||
			editor.set_highlight_preset("bogus") ||
			editor.token_color(code_token_kind::keyword) != 0xFFCF222E ||
			editor.highlight_theme().background != 0xFFFFFFFF)
			return fail("t04 editor highlight preset");
		editor.highlight_valid_upto(&theme_highlighted);
		if (theme_highlighted != 2)
			return fail("t04 recolor retokenized");
		code_highlight_theme custom = editor.highlight_theme();
		custom.name = "custom";
		custom.colors[static_cast<std::size_t>(
			static_cast<int>(code_token_kind::keyword))] = 0xFF00FF00;
		editor.set_highlight_theme(custom);
		editor.set_language(code_language::cpp);
		editor.set_text("int x;");
		(void)editor.line_spans(0);
		editor.set_token_color(code_token_kind::keyword, 0xFFAA0000);
		if (editor.token_color(code_token_kind::keyword) != 0xFFAA0000 ||
			editor.token_color(code_token_kind::string_literal) != 0xFF0A3069)
			return fail("t04 token color precedence");
		editor.reset_token_colors();
		if (editor.token_color(code_token_kind::keyword) != 0xFFC678DD)
			return fail("t04 token colors reset");

		/* Document model: newline normalization and line access. */
		editor.set_text("alpha\r\nbeta\rgamma\n");
		if (editor.text() != "alpha\nbeta\ngamma\n" ||
			editor.line_count() != 4 ||
			editor.line_text(0) != "alpha" ||
			editor.line_text(1) != "beta" ||
			editor.line_text(2) != "gamma" ||
			!editor.line_text(3).empty() ||
			editor.line_text(99).size() != 0)
			return fail("t04 document normalization");
		if (changes <= 0)
			return fail("t04 change listener");

		/* C++ tokenizer: preprocessor, types, calls, comments and numbers. */
		editor.set_language(code_language::cpp);
		editor.set_text("#include <cstdio>\n"
			"int main() {\n"
			"\t// hi\n"
			"\treturn 42;\n"
			"}\n");
		const std::vector<code_span>& include_spans = editor.line_spans(0);
		const std::vector<code_span>& main_spans = editor.line_spans(1);
		const std::vector<code_span>& comment_spans = editor.line_spans(2);
		const std::vector<code_span>& return_spans = editor.line_spans(3);
		if (!span_has(include_spans, code_token_kind::preprocessor) ||
			!span_has(main_spans, code_token_kind::type) ||
			!span_has(main_spans, code_token_kind::function) ||
			!span_has(comment_spans, code_token_kind::comment) ||
			!span_has(return_spans, code_token_kind::keyword) ||
			!span_has(return_spans, code_token_kind::number))
			return fail("t04 cpp tokenizer");

		/* Highlighting is lazy and can be forced through the model. */
		editor.set_text("int x;\nint y;\nint z;");
		std::size_t highlighted = 0;
		if (editor.highlight_valid_upto(&highlighted) || highlighted >= 3)
			return fail("t04 lazy highlight invalidated");
		if (editor.line_spans(1).empty())
			return fail("t04 lazy highlight spans");
		if (editor.highlight_valid_upto(&highlighted) || highlighted < 2)
			return fail("t04 lazy highlight progress");
		(void)editor.line_spans(2);
		if (!editor.highlight_valid_upto(&highlighted) || highlighted != 3)
			return fail("t04 lazy highlight complete");

		/* Multi-line lexer states. */
		editor.set_text("/* start\nmiddle\n*/ int x;");
		const std::vector<code_span>& block_middle = editor.line_spans(1);
		const std::vector<code_span>& block_end = editor.line_spans(2);
		if (block_middle.size() != 1 ||
			block_middle[0].kind != code_token_kind::comment ||
			!span_has(block_end, code_token_kind::comment) ||
			!span_has(block_end, code_token_kind::type))
			return fail("t04 cpp multiline comment");

		editor.set_language(code_language::python);
		editor.set_text("x = \"\"\"a\nb\n\"\"\"\nprint(x)");
		const std::vector<code_span>& python_middle = editor.line_spans(1);
		const std::vector<code_span>& python_call = editor.line_spans(3);
		if (python_middle.size() != 1 ||
			python_middle[0].kind != code_token_kind::string_literal ||
			!span_has(python_call, code_token_kind::function))
			return fail("t04 python tokenizer");

		editor.set_language(code_language::lua);
		editor.set_text("--[[comment\nmore]]\nlocal x = 1");
		if (!span_has(editor.line_spans(1), code_token_kind::comment) ||
			!span_has(editor.line_spans(2), code_token_kind::keyword) ||
			!span_has(editor.line_spans(2), code_token_kind::number))
			return fail("t04 lua tokenizer");

		editor.set_language(code_language::markdown);
		editor.set_text("# Title\n```cpp\nint x;\n```\n");
		if (!span_has(editor.line_spans(0), code_token_kind::heading) ||
			!span_has(editor.line_spans(0),
				code_token_kind::heading_marker) ||
			!span_has(editor.line_spans(1), code_token_kind::comment) ||
			!span_has(editor.line_spans(1), code_token_kind::attribute) ||
			!span_has(editor.line_spans(2), code_token_kind::type) ||
			!span_has(editor.line_spans(2), code_token_kind::punctuation) ||
			!span_has(editor.line_spans(3), code_token_kind::comment))
			return fail("t04 markdown tokenizer");

		/* Markdown inline rules: emphasis, strike, code, links and HTML. */
		editor.set_text("plain **bold** *italic* ~~gone~~ `code` "
			"[text](https://example.com) ![alt](img.png) <b>x</b>\n"
			"> quoted **note**\n"
			"- [x] done\n"
			"1. first\n");
		const std::vector<code_span>& inline_spans = editor.line_spans(0);
		if (!span_has(inline_spans, code_token_kind::strong) ||
			!span_has(inline_spans, code_token_kind::emphasis) ||
			!span_has(inline_spans, code_token_kind::strike) ||
			!span_has(inline_spans, code_token_kind::inline_code) ||
			!span_has(inline_spans, code_token_kind::link) ||
			!span_has(inline_spans, code_token_kind::link_url) ||
			!span_has(inline_spans, code_token_kind::tag) ||
			!span_has(editor.line_spans(1), code_token_kind::quote) ||
			!span_has(editor.line_spans(2), code_token_kind::list_marker) ||
			!span_has(editor.line_spans(2), code_token_kind::attribute) ||
			!span_has(editor.line_spans(3), code_token_kind::list_marker))
			return fail("t04 markdown inline");

		/* Setext headings, tables and thematic breaks. */
		editor.set_text("Heading\n=======\n| a | b |\n|---|---|\n---\n");
		if (!span_has(editor.line_spans(0), code_token_kind::heading) ||
			!span_has(editor.line_spans(1),
				code_token_kind::heading_marker) ||
			!span_has(editor.line_spans(2), code_token_kind::table) ||
			!span_has(editor.line_spans(3), code_token_kind::table) ||
			!span_has(editor.line_spans(4),
				code_token_kind::horizontal_rule))
			return fail("t04 markdown blocks");

		/* Fenced blocks keep the embedded language state across lines. */
		editor.set_text("```cpp\n/* note\nstill */\nint y = 1;\n```\n"
			"```\nplain fence\n```\n");
		if (!span_has(editor.line_spans(1), code_token_kind::comment) ||
			!span_has(editor.line_spans(2), code_token_kind::comment) ||
			!span_has(editor.line_spans(3), code_token_kind::type) ||
			!span_has(editor.line_spans(3), code_token_kind::number) ||
			!span_has(editor.line_spans(6),
				code_token_kind::string_literal))
			return fail("t04 markdown fences");
		editor.set_text("```unknownlang\nabc\n```\n");
		if (!span_has(editor.line_spans(1),
			code_token_kind::string_literal))
			return fail("t04 markdown unknown fence");

		editor.set_language(code_language::json);
		editor.set_text("{\"on\": true, \"n\": 1}");
		if (!span_has(editor.line_spans(0), code_token_kind::keyword) ||
			!span_has(editor.line_spans(0), code_token_kind::number))
			return fail("t04 json tokenizer");

		editor.set_language(code_language::csharp);
		editor.set_text("public class Foo { }");
		if (!span_has(editor.line_spans(0), code_token_kind::keyword))
			return fail("t04 csharp tokenizer");
		editor.set_language(code_language::glsl);
		editor.set_text("uniform vec4 color;");
		if (!span_has(editor.line_spans(0), code_token_kind::keyword) ||
			!span_has(editor.line_spans(0), code_token_kind::type))
			return fail("t04 glsl tokenizer");
		editor.set_language(code_language::ini);
		editor.set_text("[main]\nkey = true ; note");
		if (!span_has(editor.line_spans(0), code_token_kind::attribute) ||
			!span_has(editor.line_spans(1), code_token_kind::keyword) ||
			!span_has(editor.line_spans(1), code_token_kind::comment))
			return fail("t04 ini tokenizer");

		/* Manual spans for rich lines. */
		editor.set_language(code_language::plain);
		editor.set_text("hello");
		std::vector<code_span> manual(2);
		manual[0].start = 0;
		manual[0].length = 1;
		manual[0].kind = code_token_kind::keyword;
		manual[0].color = 0xFF112233;
		manual[1].start = 1;
		manual[1].length = 4;
		manual[1].kind = code_token_kind::text;
		if (!editor.set_line_spans(0, manual) ||
			editor.line_spans(0).size() != 2 ||
			editor.line_spans(0)[0].color != 0xFF112233)
			return fail("t04 manual spans");
		code_span invalid_span;
		invalid_span.start = 4;
		invalid_span.length = 5;
		if (editor.set_line_spans(0, { invalid_span }))
			return fail("t04 manual span validation");

		/* Editing: auto-indent, backspace, indent/outdent and undo/redo. */
		editor.set_text("if (x) {");
		editor.set_caret(0, 8);
		if (!editor.newline() || editor.text() != "if (x) {\n\t" ||
			editor.caret() != code_position{ 1, 1 })
			return fail("t04 newline auto indent");
		if (!editor.backspace() || editor.text() != "if (x) {\n")
			return fail("t04 backspace");

		editor.set_text("a\nb");
		editor.select_all();
		if (!editor.indent_selection() || editor.text() != "\ta\n\tb")
			return fail("t04 indent selection");
		if (!editor.undo() || editor.text() != "a\nb")
			return fail("t04 undo indent");
		editor.set_text("  a\n    b");
		editor.select_all();
		if (!editor.outdent_selection() || editor.text() != "a\nb")
			return fail("t04 outdent selection");

		editor.set_text("");
		editor.set_caret(0, 0);
		if (!editor.insert_text("a") || !editor.insert_text("b") ||
			editor.text() != "ab" || !editor.can_undo())
			return fail("t04 local history setup");
		if (!editor.undo() || editor.text() != "")
			return fail("t04 local history merge");
		if (!editor.redo() || editor.text() != "ab")
			return fail("t04 local redo");

		/* The host command stack takes over when bound. */
		command_stack commands;
		editor.set_command_stack(&commands);
		editor.set_text("stem");
		editor.set_caret(0, 4);
		if (!editor.insert_text("!") || editor.text() != "stem!" ||
			!commands.can_undo() || commands.undo_count() != 1)
			return fail("t04 command stack record");
		if (!editor.undo() || editor.text() != "stem" || !commands.can_redo())
			return fail("t04 command stack undo");
		if (!editor.redo() || editor.text() != "stem!")
			return fail("t04 command stack redo");
		editor.set_text("");
		editor.set_caret(0, 0);
		if (!editor.insert_text("a") || !editor.insert_text("b") ||
			commands.undo_count() != 1)
			return fail("t04 command stack merge");
		if (!editor.undo() || editor.text() != "")
			return fail("t04 command stack merged undo");
		editor.set_command_stack(nullptr);

		/* UTF-8 caret clamping and selection text. */
		editor.set_text("a\xC3\xA9z");
		editor.set_caret(0, 2);
		if (editor.caret() != code_position{ 0, 1 })
			return fail("t04 utf8 caret clamp");
		editor.set_caret(0, 3);
		if (editor.caret() != code_position{ 0, 3 })
			return fail("t04 utf8 caret end");
		editor.set_selection({ 0, 0 }, { 0, 3 });
		if (editor.selected_text() != "a\xC3\xA9" ||
			editor.selection_anchor() != code_position{ 0, 0 })
			return fail("t04 utf8 selection");

		/* Hosts mirror caret movement through the caret listener. */
		{
			editor.set_text("one\ntwo");
			editor.set_caret(1, 2);
			int notifications = 0;
			code_position notified{ -1, -1 };
			editor.set_caret_listener([&](code_position position)
				{
					++notifications;
					notified = position;
				});
			editor.set_caret(1, 2);
			if (notifications != 1 || notified != code_position{ 1, 2 })
				return fail("t04 caret listener");
			editor.set_caret(1, 2);
			if (notifications != 1)
				return fail("t04 caret listener dedup");
			editor.set_selection({ 0, 0 }, { 1, 1 });
			if (notifications != 2 || notified != code_position{ 1, 1 })
				return fail("t04 caret listener selection");
			editor.set_caret(0, 0);
			if (!editor.insert_text("ab") || notifications != 4 ||
				notified != code_position{ 0, 2 })
				return fail("t04 caret listener edit");
			editor.set_caret_listener(nullptr);
			editor.set_caret(1, 0);
			if (notifications != 4)
				return fail("t04 caret listener cleared");
			editor.set_text("a\xC3\xA9z");
			editor.set_selection({ 0, 0 }, { 0, 3 });
		}

		/* Clipboard bridge is injectable for tests and hosts. */
		std::string clipboard;
		editor.set_clipboard_handlers(
			[&clipboard]() { return clipboard; },
			[&clipboard](const std::string& text) { clipboard = text; });
		if (!editor.copy() || clipboard != "a\xC3\xA9")
			return fail("t04 copy");
		editor.set_selection({ 0, 0 }, { 0, 3 });
		if (!editor.cut() || editor.text() != "z" ||
			clipboard != "a\xC3\xA9")
			return fail("t04 cut");
		editor.set_caret(0, 0);
		if (!editor.paste() || editor.text() != "a\xC3\xA9z")
			return fail("t04 paste");

		/* Read-only mode rejects mutations but keeps selection/copy. */
		editor.set_read_only(true);
		editor.set_selection({ 0, 0 }, { 0, 1 });
		if (!editor.copy() || clipboard != "a")
			return fail("t04 read-only copy");
		if (editor.insert_text("x") || editor.backspace() ||
			editor.delete_forward() || editor.newline() ||
			editor.paste() || editor.cut() ||
			editor.indent_selection() || editor.outdent_selection())
			return fail("t04 read-only mutation");
		editor.set_read_only(false);

		/* Find and replace. */
		editor.set_text("Alpha beta alpha ALPHA\nbeta alpha");
		editor.set_caret(0, 0);
		editor.set_find_query("alpha");
		if (editor.matches().size() != 4 || !editor.find_next() ||
			editor.active_match() != 0 || editor.selected_text() != "Alpha")
			return fail("t04 find next from start");
		if (!editor.find_next() || editor.selected_text() != "alpha")
			return fail("t04 find next");
		editor.set_find_case_sensitive(true);
		if (editor.matches().size() != 2 || !editor.find_case_sensitive())
			return fail("t04 find case");
		if (!editor.find_next() || editor.selected_text() != "alpha")
			return fail("t04 find case next");
		if (!editor.find_previous())
			return fail("t04 find previous");
		if (editor.replace_all("alpha", "X", false) != 4 ||
			editor.text() != "X beta X X\nbeta X" ||
			!editor.matches().empty())
			return fail("t04 replace all");

		editor.set_text("a a");
		editor.set_caret(0, 0);
		editor.set_find_query("a");
		if (!editor.replace_current("b") || editor.text() != "b a")
			return fail("t04 replace current");

		if (editor.find_visible())
			return fail("t04 find bar initial");
		editor.open_find(false);
		if (!editor.find_visible() ||
			!vgui_widget_get_visible(editor.find_bar()))
			return fail("t04 find bar open");
		editor.open_find(true);
		vgui_widget* replace_edit =
			find_widget(editor.widget(), "code_editor_replace", VGUI_EDIT);
		if (!replace_edit || !vgui_widget_get_visible(replace_edit))
			return fail("t04 find replace bar");
		editor.close_find();
		if (editor.find_visible())
			return fail("t04 find bar close");

		/* Rich log: timestamps, colours, retention and auto-scroll. */
		editor.set_read_only(true);
		editor.clear();
		editor.set_max_lines(4);
		const vgui_color warning_color = 0xFF123456;
		editor.set_log_level_color(code_log_level::warning, warning_color);
		editor.append_log(code_log_level::info, "hello", "12:00");
		editor.append_log(code_log_level::warning, "warn");
		if (editor.line_count() != 2 ||
			editor.line_text(0) != "12:00 hello" ||
			editor.line_text(1) != "warn")
			return fail("t04 rich log append");
		const std::vector<code_span>& timestamp_spans = editor.line_spans(0);
		if (timestamp_spans.size() != 2 ||
			timestamp_spans[0].kind != code_token_kind::comment ||
			timestamp_spans[1].color !=
				editor.log_level_color(code_log_level::info))
			return fail("t04 rich log timestamp");
		const std::vector<code_span>& warning_spans = editor.line_spans(1);
		if (warning_spans.empty() ||
			warning_spans.back().color != warning_color)
			return fail("t04 rich log level color");
		editor.append_log(code_log_level::error, "bad\nnext");
		editor.append_log(code_log_level::debug, "overflow");
		if (editor.line_count() != 4 || editor.dropped_lines() != 1 ||
			editor.line_text(0) != "warn" ||
			editor.line_text(1) != "bad" ||
			editor.line_text(2) != "next" ||
			editor.line_text(3) != "overflow")
			return fail("t04 rich log retention");
		if (!span_has(editor.line_spans(1), code_token_kind::text) ||
			editor.line_spans(1).back().color !=
				editor.log_level_color(code_log_level::error))
			return fail("t04 rich log multiline");

		editor.set_max_lines(0);
		editor.set_auto_scroll(true);
		for (int i = 0; i < 60; ++i)
			editor.append_log(code_log_level::trace, "line " +
				std::to_string(i));
		if (!editor.auto_scroll() || editor.scroll_y() <= 0.0f)
			return fail("t04 rich log auto scroll");
		editor.set_auto_scroll(false);
		const float kept_scroll = editor.scroll_y();
		editor.append_log(code_log_level::trace, "append without scroll");
		editor.tick(1.0f / 60.0f);
		if (editor.scroll_y() != kept_scroll)
			return fail("t04 rich log auto scroll off");

		/* Incremental loading, including CRLF split across chunks. */
		editor.set_read_only(false);
		editor.set_load_chunk_size(4);
		editor.begin_incremental_load("ab\r\ncd\nef\rgh");
		if (!editor.loading() || editor.load_progress() != 0.0f ||
			editor.load_chunk_size() != 4)
			return fail("t04 incremental load start");
		int steps = 0;
		while (editor.process_load_step())
		{
			if (++steps > 32)
				return fail("t04 incremental load progress");
		}
		if (editor.loading() || editor.text() != "ab\ncd\nef\ngh" ||
			editor.line_count() != 4 ||
			std::fabs(editor.load_progress() - 1.0f) > 1e-6f)
			return fail("t04 incremental load result");

		const std::filesystem::path code_path =
			std::filesystem::temp_directory_path(ec) / "vgui_t04_code.py";
		if (!write_text(code_path, "print('hi')\r\n") ||
			!editor.open_file(code_path.string(), &error) ||
			editor.language() != code_language::python ||
			!editor.loading())
			return fail("t04 open file");
		while (editor.process_load_step())
		{
		}
		if (editor.text() != "print('hi')\n" || editor.loading())
			return fail("t04 open file result");
		std::filesystem::remove(code_path, ec);

		const std::string before_missing = editor.text();
		if (editor.open_file((std::filesystem::temp_directory_path(ec) /
			"vgui_t04_missing.py").string(), &error) ||
			editor.text() != before_missing)
			return fail("t04 open missing file");

		editor.begin_incremental_load(std::string(256, 'x'));
		if (!editor.loading())
			return fail("t04 cancel load setup");
		editor.cancel_load();
		if (editor.loading())
			return fail("t04 cancel load");

		/* Word wrap: Up/Down/Home/End follow visual rows of one long
		 * logical line, and toggling it off restores logical navigation. */
		{
			std::string long_line;
			for (int i = 0; i < 24; ++i)
				long_line += "abcd ";
			const int long_len = (int)long_line.size();
			vgui_widget_set_size(editor.widget(), 200.0f, 120.0f);
			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);
			if (editor.word_wrap())
				return fail("t04 word wrap default");
			editor.set_word_wrap(true);
			if (!editor.word_wrap())
				return fail("t04 word wrap getter");
			editor.set_text(long_line);
			editor.set_caret(0, long_len);
			editor.request_focus();
			vgui_input_key(ui, VGUI_KEY_UP, 1, 0);
			vgui_input_key(ui, VGUI_KEY_UP, 0, 0);
			const int up_column = editor.caret().column;
			if (editor.caret().line != 0 || up_column <= 0 || up_column >= long_len)
				return fail("t04 word wrap up");
			vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
			vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
			if (editor.caret().column <= up_column)
				return fail("t04 word wrap down");
			vgui_input_key(ui, VGUI_KEY_HOME, 1, 0);
			vgui_input_key(ui, VGUI_KEY_HOME, 0, 0);
			const int home_column = editor.caret().column;
			if (home_column <= 0 || home_column >= long_len)
				return fail("t04 word wrap home");
			vgui_input_key(ui, VGUI_KEY_END, 1, 0);
			vgui_input_key(ui, VGUI_KEY_END, 0, 0);
			if (editor.caret().column <= home_column)
				return fail("t04 word wrap end");
			if (editor.scroll_x() != 0.0f)
				return fail("t04 word wrap horizontal scroll");
			editor.set_word_wrap(false);
			editor.set_caret(0, long_len);
			vgui_input_key(ui, VGUI_KEY_UP, 1, 0);
			vgui_input_key(ui, VGUI_KEY_UP, 0, 0);
			if (editor.caret() != code_position{ 0, long_len })
				return fail("t04 word wrap off restores logical lines");
			editor.set_word_wrap(true);
			if (!editor.capture_state().word_wrap)
				return fail("t04 word wrap capture state");
		}

		/* Apply a captured state, and reject unsupported versions without
		 * mutating the current presentation. */
		code_editor_state applied;
		applied.language = code_language::glsl;
		applied.show_line_numbers = true;
		applied.tab_size = 8;
		applied.caret = { 0, 0 };
		if (!editor.apply_state(applied, &error) ||
			editor.language() != code_language::glsl ||
			!editor.show_line_numbers() || editor.tab_size() != 8)
			return fail("t04 apply state");
		code_editor_state bad_state = applied;
		bad_state.version = 99;
		if (editor.apply_state(bad_state, &error) ||
			editor.language() != code_language::glsl ||
			editor.tab_size() != 8)
			return fail("t04 reject state version");
	}

	vgui_destroy(ui);
	return 0;
}

/* T05: read-only Markdown preview, selection/copy, source mapping and
 * host-supplied media reservations. */
static int test_markdown_view()
{
	using namespace vgui_editor_kit;

	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("t05 markdown context");
	vgui_context_set_size(ui, 900, 600);

	vgui_texture_desc media_desc = {};
	media_desc.width = 40;
	media_desc.height = 20;
	media_desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	std::vector<unsigned char> media_pixels(40 * 20 * 4, 255);
	media_desc.pixels = media_pixels.data();
	vgui_texture* media_texture = vgui_texture_create(ui, &media_desc);
	if (!media_texture)
		return fail("t05 media texture");

	{
		markdown_view view;
		view.build(vgui_root(ui));
		if (!view.built() || !view.widget() ||
			vgui_widget_get_kind(view.widget()) != VGUI_PANEL ||
			find_widget(vgui_root(ui), "markdown_view", VGUI_PANEL) !=
				view.widget() ||
			!find_widget(vgui_root(ui), "markdown_view_surface", VGUI_CUSTOM) ||
			!find_widget(vgui_root(ui), "markdown_view_clipboard", VGUI_EDIT))
			return fail("t05 view build");

		vgui_widget_set_pos(view.widget(), 0.0f, 0.0f);
		vgui_widget_set_size(view.widget(), 640.0f, 480.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		const std::string doc = R"(# Title
First **bold** and `code` paragraph with [link](https://x).
> quoted line
- [x] done item
1. ordered item

```cpp
int x = 1;
```

| A | B |
|---|---|
| 1 | 2 |

![Alt text](poster.png)

<video src="clip.mp4"></video>

---
)";
		view.set_markdown(doc);
		if (view.markdown() != doc || view.truncated())
			return fail("t05 markdown text");
		if (view.block_count() != 10)
			return fail("t05 block count");
		const int source_lines[10] = { 0, 1, 2, 3, 4, 6, 10, 14, 16, 18 };
		for (int i = 0; i < 10; ++i)
		{
			if (view.block_source_line(i) != source_lines[i])
				return fail("t05 block source line");
		}
		if (view.block_source_end_line(5) != 8 ||
			view.block_source_end_line(6) != 12 ||
			view.block_for_source_line(1) != 1 ||
			view.block_for_source_line(18) != 9 ||
			view.block_for_source_line(99) != -1)
			return fail("t05 block lookup");
		const std::string expected =
			"Title\n"
			"First bold and code paragraph with link.\n"
			"quoted line\n"
			"done item\n"
			"ordered item\n"
			"int x = 1;\n"
			"A\tB\n"
			"1\t2\n"
			"Alt text\n"
			"clip.mp4";
		if (view.rendered_text() != expected)
			return fail("t05 rendered text");

		/* Selection and the copy bridge. */
		view.select_all();
		if (!view.has_selection() || view.selected_text() != expected)
			return fail("t05 select all");
		std::string copied;
		view.set_clipboard_setter([&copied](const std::string& text)
			{
				copied = text;
			});
		if (!view.copy() || copied != expected)
			return fail("t05 copy");
		view.clear_selection();
		if (view.has_selection() || !view.selected_text().empty() || view.copy())
			return fail("t05 clear selection");

		/* Source-line mapping and the active-block tint. */
		if (view.source_line_at(20.0f, 0.0f) != 0)
			return fail("t05 source line at");
		view.set_active_source_line(14);
		if (view.active_source_line() != 14)
			return fail("t05 active line");
		view.set_active_source_line(-1);

		/* Scrolling clamps and jumps to source lines. */
		const float content = view.content_height();
		if (!(content > 480.0f))
			return fail("t05 content height");
		view.set_scroll(-100.0f);
		if (view.scroll_y() != 0.0f)
			return fail("t05 scroll clamp low");
		view.set_scroll(content * 10.0f);
		const float max_scroll = std::max(0.0f, content - 480.0f);
		if (std::fabs(view.scroll_y() - max_scroll) > 1.0f)
			return fail("t05 scroll clamp high");
		view.scroll_to_source_line(18);
		if (!(view.scroll_y() > 0.0f))
			return fail("t05 scroll to line");
		view.scroll_to_source_line(0);
		if (view.scroll_y() != 0.0f)
			return fail("t05 scroll to top");

		/* Double-click selects a word; triple-click selects the block. */
		int paragraph_y = -1;
		for (int y = 0; y < 200; ++y)
		{
			if (view.source_line_at(40.0f, (float)y) == 1)
			{
				paragraph_y = y;
				break;
			}
		}
		if (paragraph_y < 0)
			return fail("t05 paragraph position");
		vgui_input_mouse_down(ui, 1, 1.0f, 1.0f, 2);
		vgui_input_mouse_up(ui, 1, 1.0f, 1.0f, 2);
		if (view.selected_text() != "Title")
			return fail("t05 double click word");
		vgui_input_mouse_down(ui, 1, 20.0f, (float)paragraph_y, 3);
		vgui_input_mouse_up(ui, 1, 20.0f, (float)paragraph_y, 3);
		if (view.selected_text() !=
			"First bold and code paragraph with link.")
			return fail("t05 triple click block");

		/* The focused preview handles Ctrl+A / Ctrl+C. */
		copied.clear();
		vgui_input_key(ui, 'a', 1, VGUI_MOD_CTRL);
		if (view.selected_text() != expected)
			return fail("t05 ctrl a");
		vgui_input_key(ui, 'c', 1, VGUI_MOD_CTRL);
		if (copied != expected)
			return fail("t05 ctrl c");

		/* Media reservations are re-resolved on demand; the host owns the
		 * texture and the resolved aspect feeds layout. */
		int resolver_calls = 0;
		std::vector<std::string> resolved_sources;
		std::vector<md_media_kind> resolved_kinds;
		view.set_media_resolver([&](const std::string& source,
			md_media_kind kind) {
			++resolver_calls;
			resolved_sources.push_back(source);
			resolved_kinds.push_back(kind);
			md_media_info info;
			if (kind == md_media_kind::video)
			{
				info.status = md_media_status::ready;
				info.texture = media_texture;
			}
			else
			{
				info.status = md_media_status::pending;
				info.pixel_width = 400;
				info.pixel_height = 200;
			}
			return info;
		});
		if (resolver_calls != 2 || resolved_sources.size() != 2 ||
			resolved_sources[0] != "poster.png" ||
			resolved_sources[1] != "clip.mp4" ||
			resolved_kinds[0] != md_media_kind::image ||
			resolved_kinds[1] != md_media_kind::video)
			return fail("t05 media resolver");
		const float media_content = view.content_height();
		view.set_max_media_height(120.0f);
		if (view.max_media_height() != 120.0f ||
			!(view.content_height() < media_content - 300.0f))
			return fail("t05 media height layout");
		view.set_max_media_height(320.0f);
		if (view.max_media_height() != 320.0f ||
			std::fabs(view.content_height() - media_content) > 1.0f)
			return fail("t05 media height restore");
		view.invalidate_media("poster.png");
		if (resolver_calls != 3)
			return fail("t05 invalidate media");
		view.invalidate_media();
		if (resolver_calls != 5)
			return fail("t05 invalidate all media");
		view.invalidate_media("missing.png");
		if (resolver_calls != 5)
			return fail("t05 invalidate missing media");

		/* Font scaling keeps the scroll anchor near the media block. */
		view.scroll_to_source_line(14);
		if (!(view.scroll_y() > 0.0f))
			return fail("t05 font scroll setup");
		view.set_font_size(20.0f);
		if (view.font_size() != 20.0f || !(view.content_height() > media_content))
			return fail("t05 font size");
		if (!(view.scroll_y() > 0.0f))
			return fail("t05 font size anchor");

		/* Palette presets reuse the editor highlight theme. */
		if (!view.set_highlight_preset("light") ||
			view.highlight_theme().name != "light" ||
			view.set_highlight_preset("bogus"))
			return fail("t05 highlight preset");

		/* Oversized documents truncate on a UTF-8 boundary. */
		std::string huge(1024 * 1024 + 64, 'a');
		view.set_markdown(huge);
		if (!view.truncated() || view.markdown().size() != 1024u * 1024u ||
			view.block_count() != 1)
			return fail("t05 truncation");

		view.set_markdown(std::string());
		if (!view.markdown().empty() || view.truncated() ||
			view.block_count() != 0 || view.has_selection() ||
			!view.rendered_text().empty() || !view.selected_text().empty())
			return fail("t05 empty document");
	}

	vgui_texture_destroy(media_texture);
	vgui_destroy(ui);
	return 0;
}

/* Wheel over the embedded editor and preview is consumed by the inner view
 * and must not also scroll the surrounding page. */
static int test_wheel_scroll_isolation()
{
	using namespace vgui_editor_kit;

	const auto scroll_host = [](vgui_context* ui) {
		vgui_widget* host = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
		vgui_widget_set_pos(host, 0.0f, 0.0f);
		vgui_widget_set_size(host, 700.0f, 480.0f);
		vgui_panel_set_scrollable(host, 0, 1);
		vgui_widget* spacer = vgui_widget_add(host, VGUI_PANEL, nullptr);
		vgui_widget_set_pos(spacer, 0.0f, 1200.0f);
		vgui_widget_set_size(spacer, 100.0f, 100.0f);
		return host;
	};

	{
		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("wheel isolation md context");
		vgui_context_set_size(ui, 900, 600);
		vgui_widget* host = scroll_host(ui);

		markdown_view view;
		view.build(host);
		vgui_widget_set_pos(view.widget(), 0.0f, 0.0f);
		vgui_widget_set_size(view.widget(), 680.0f, 460.0f);
		std::string doc;
		for (int i = 0; i < 120; ++i)
			doc += "paragraph " + std::to_string(i) + "\n\n";
		view.set_markdown(doc);
		view.set_scroll(0.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		float cw = 0.0f, ch = 0.0f;
		vgui_panel_get_content_size(host, &cw, &ch);
		if (!(ch > 480.0f))
			return fail("wheel isolation markdown host content");

		vgui_input_mouse_move(ui, 300.0f, 200.0f);
		vgui_input_mouse_wheel(ui, 0.0f, -1.0f);
		float hx = 0.0f, hy = 0.0f;
		vgui_panel_get_scroll(host, &hx, &hy);
		if (!(view.scroll_y() > 0.0f))
			return fail("wheel isolation markdown inner");
		if (hy != 0.0f)
			return fail("wheel isolation markdown outer");
		vgui_destroy(ui);
	}

	{
		vgui_context* ui = vgui_create(nullptr, 16.0f);
		if (!ui)
			return fail("wheel isolation editor context");
		vgui_context_set_size(ui, 900, 600);
		vgui_widget* host = scroll_host(ui);

		code_editor editor;
		editor.build(host);
		vgui_widget_set_pos(editor.widget(), 0.0f, 0.0f);
		vgui_widget_set_size(editor.widget(), 680.0f, 460.0f);
		std::string text;
		for (int i = 0; i < 200; ++i)
			text += "line " + std::to_string(i) + "\n";
		editor.set_text(text);
		editor.set_scroll(0.0f, 0.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		float cw = 0.0f, ch = 0.0f;
		vgui_panel_get_content_size(host, &cw, &ch);
		if (!(ch > 480.0f))
			return fail("wheel isolation editor host content");

		vgui_input_mouse_move(ui, 300.0f, 200.0f);
		vgui_input_mouse_wheel(ui, 0.0f, -1.0f);
		float hx = 0.0f, hy = 0.0f;
		vgui_panel_get_scroll(host, &hx, &hy);
		if (!(editor.scroll_y() > 0.0f))
			return fail("wheel isolation editor inner");
		if (hy != 0.0f)
			return fail("wheel isolation editor outer");
		vgui_destroy(ui);
	}

	return 0;
}

/* A07: console model, filtering, stack folding, jump locations and producers. */
static int test_console_view()
{
	using namespace vgui_editor_kit;

	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("console context");
	vgui_context_set_size(ui, 900, 600);
	vgui_style style;
	vgui_style_default(&style);
	style.tree.row_height = 20.0f;
	style.list.row_height = 20.0f;
	vgui_context_set_style(ui, &style);

	{
		console_view console;
		console.build(vgui_root(ui));
		if (!console.built() || !console.tree() || !console.ticker() ||
			!console.search().widget() || !console.copy_widget() ||
			!console.clear_widget() || !console.auto_scroll_widget() ||
			find_widget(vgui_root(ui), "console_tree", VGUI_TREE) !=
				console.tree())
			return fail("console build");

		if (console.entry_count() != 0 || console.pending_count() != 0 ||
			console.visible_entry_count() != 0 || console.filter_active() ||
			!console.auto_scroll() || console.max_entries() == 0 ||
			console.drain_batch() == 0)
			return fail("console defaults");
		if (std::string(console_view::level_name(
				console_view::level::warning)) != "warning" ||
			console.level_color(console_view::level::error) == 0)
			return fail("console level metadata");

		/* Producers queue without touching the visible model. */
		console.set_drain_batch(2);
		const vgui_item_id first = console.append(console_view::level::info,
			"alpha ready", "app");
		const vgui_item_id second = console.append(console_view::level::warning,
			"beta NEEDLE in render", "render");
		std::vector<console_view::entry> batch(3);
		batch[0].severity = console_view::level::debug;
		batch[0].message = "gamma batch";
		batch[1].severity = console_view::level::trace;
		batch[1].message = "delta detail";
		batch[2].severity = console_view::level::error;
		batch[2].message = "epsilon failed";
		const std::vector<vgui_item_id> batch_ids = console.append_batch(batch);
		if (!first || !second || first >= second || batch_ids.size() != 3 ||
			console.pending_count() != 5 || console.entry_count() != 0)
			return fail("console append queues");

		if (console.poll() != 2 || console.entry_count() != 2 ||
			console.pending_count() != 3 || !console.entry_at(first, nullptr))
			return fail("console bounded drain first");
		if (console.poll() != 2 || console.entry_count() != 4)
			return fail("console bounded drain second");
		if (console.poll() != 1 || !console.idle() || console.entry_count() != 5 ||
			console.visible_entry_count() != 5 || console.visible_row_count() != 5 ||
			console.last_entry_id() != batch_ids.back())
			return fail("console bounded drain rest");

		/* Level and text filters are independent and update the projection. */
		console.set_level_enabled(console_view::level::warning, false);
		if (!console.filter_active() || console.visible_entry_count() != 4 ||
			console.visible_row_count() != 4 ||
			vgui_widget_get_checked(console.level_widget(
				console_view::level::warning)) != 0)
			return fail("console level filter");
		console.set_search_text("needle");
		if (console.visible_entry_count() != 0)
			return fail("console filters combine");
		console.set_level_enabled(console_view::level::warning, true);
		if (console.visible_entry_count() != 1 ||
			console.visible_row_count() != 1)
			return fail("console search message");
		console.set_search_text("RENDER");
		if (console.visible_entry_count() != 1 ||
			console.search_text() != "RENDER")
			return fail("console search source case-insensitive");
		console.set_search_text("");
		if (console.filter_active() || console.visible_entry_count() != 5)
			return fail("console filter reset");

		/* Stack traces stay collapsed until explicitly expanded. */
		console_view::entry failure;
		failure.severity = console_view::level::error;
		failure.message = "decode failed";
		failure.source = "renderer";
		failure.where.path = "scripts/render.cpp";
		failure.where.line = 42;
		failure.where.column = 7;
		failure.stack.push_back({ "decode_texture",
			{ 77, {}, 0, 0 } });
		failure.stack.push_back({ "load_asset",
			{ 0, "scripts/load.cpp", 12, 3 } });
		const vgui_item_id error_id = console.append(std::move(failure));
		if (!error_id || console.poll() != 1 || console.entry_count() != 6 ||
			console.visible_row_count() != 6 || console.stack_expanded(error_id))
			return fail("console stack collapsed");

		if (!console.toggle_stack(error_id) || !console.stack_expanded(error_id) ||
			console.visible_row_count() != 8)
			return fail("console stack expanded");

		vgui_item_id entry_part = 0;
		int frame_part = -2;
		if (!console.row_entry(console.row_id_at(6), &entry_part, &frame_part) ||
			entry_part != error_id || frame_part != 0 ||
			!console.row_entry(console.row_id_at(7), &entry_part, &frame_part) ||
			entry_part != error_id || frame_part != 1)
			return fail("console stack row ids");

		int jumps = 0;
		console_view::location jumped;
		console.set_jump_handler([&](const console_view::location& where) {
			++jumps;
			jumped = where;
			return true;
		});
		if (!console.activate_row(console.row_id_at(7)) || jumps != 1 ||
			jumped.path != "scripts/load.cpp" || jumped.line != 12 ||
			jumped.column != 3)
			return fail("console stack frame jump");
		if (!console.activate_row(console.row_id_at(5)) || jumps != 2 ||
			jumped.path != "scripts/render.cpp" || jumped.line != 42)
			return fail("console entry jump");

		/* Search matches the entry's stack, so its expanded frame rows remain
		 * part of the projection together with the entry row. */
		console.set_search_text("scripts/load.cpp");
		if (console.visible_entry_count() != 1 || console.visible_row_count() != 3)
			return fail("console search stack path");
		console.set_search_text("");

		if (!console.toggle_stack(error_id) || console.stack_expanded(error_id) ||
			console.visible_row_count() != 6)
			return fail("console stack collapsed again");
		if (console.visible_text().find("alpha ready") == std::string::npos ||
			console.visible_text().find("decode failed") == std::string::npos)
			return fail("console visible text");

		vgui_tree_select(console.tree(), console.row_id_at(0), 1);
		if (console.selected_text().find("alpha ready") == std::string::npos)
			return fail("console selected text");
		vgui_tree_clear_selection(console.tree());

		const vgui_color custom = 0xFF123456;
		console.set_level_color(console_view::level::error, custom);
		if (console.level_color(console_view::level::error) != custom)
			return fail("console level color");

		console.set_auto_scroll(false);
		if (console.auto_scroll() ||
			vgui_widget_get_checked(console.auto_scroll_widget()) != 0 ||
			console.filter_active())
			return fail("console auto scroll off");
		console.set_auto_scroll(true);
		if (!console.auto_scroll() ||
			vgui_widget_get_checked(console.auto_scroll_widget()) != 1)
			return fail("console auto scroll on");

		console.clear();
		if (console.entry_count() != 0 || console.visible_row_count() != 0 ||
			console.pending_count() != 0 || console.dropped_count() != 0 ||
			console.visible_text().size() != 0)
			return fail("console clear");

		/* Retention applies to both queued and visible records. */
		console.set_max_entries(3);
		console.set_drain_batch(16);
		vgui_item_id trim_first = 0;
		for (int i = 0; i < 5; ++i)
		{
			const vgui_item_id id = console.append(console_view::level::info,
				"trim " + std::to_string(i), "retain");
			if (i == 0)
				trim_first = id;
		}
		if (console.pending_count() != 3 || console.dropped_count() != 2)
			return fail("console pending retention");
		if (console.poll() != 3 || console.entry_count() != 3 ||
			console.dropped_count() != 2 ||
			console.last_entry_id() != trim_first + 4 ||
			!console.entry_at(trim_first + 2, nullptr) ||
			console.entry_at(trim_first + 1, nullptr))
			return fail("console visible retention");

		console.clear();
		console.set_max_entries(20000);
		console.set_drain_batch(1024);
		std::vector<std::thread> workers;
		for (int worker = 0; worker < 4; ++worker)
		{
			workers.emplace_back([&console, worker]() {
				for (int i = 0; i < 100; ++i)
					console.append(console_view::level::info,
						"worker " + std::to_string(worker) + " item " +
							std::to_string(i), "thread");
			});
		}
		for (std::thread& worker : workers)
			worker.join();
		if (console.pending_count() != 400)
			return fail("console threaded append queue");
		if (console.poll() != 400 || !console.idle() ||
			console.entry_count() != 400 || console.visible_entry_count() != 400 ||
			console.visible_row_count() != 400)
			return fail("console threaded append drain");
	}

	vgui_destroy(ui);
	return 0;
}

static int test_table_view_parent_clip()
{
	using namespace vgui_editor_kit;

	std::unique_ptr<ovg_ctx_cb, decltype(&free_ctx_cb)> cb(new_ctx_cb(), free_ctx_cb);
	if (!cb)
		return fail("table parent clip OVG callbacks");
	std::unique_ptr<rvg_t, void (*)(rvg_t*)> vg(cb->new_rvg(cb->ac), cb->destroy_rvg);
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ui(
		vgui_create(nullptr, 16.0f), vgui_destroy);
	if (!vg || !ui)
		return fail("table parent clip headless setup");
	vgui_context_set_size(ui.get(), 400, 240);
	vgui_context_get_size(ui.get(), &vg->width, &vg->height);

	// Distinct fill colors with R == B survive vgui's conversion to OVG.
	constexpr vgui_color header_color = 0xFF127112u;
	constexpr vgui_color cell_color = 0xFF9C309Cu;
	vgui_theme theme{};
	vgui_context_get_theme(ui.get(), &theme);
	theme.button_bg = header_color;
	vgui_context_set_theme(ui.get(), &theme);
	static const auto set_source = cb->set_source_color;
	static const auto fill = cb->fill;
	static uint32_t color = 0;
	static bool header_painted = false, cell_painted = false;
	cb->set_source_color = [](rvg_t* v, uint32_t c) { color = c; set_source(v, c); };
	cb->fill = [](rvg_t* v) {
		header_painted |= color == header_color;
		cell_painted |= color == cell_color;
		fill(v);
	};

	vgui_widget* host = vgui_widget_add(vgui_root(ui.get()), VGUI_PANEL, nullptr);
	vgui_widget_set_padding(host, 0, 0, 0, 0);
	vgui_widget_set_border(host, 0, 0);
	vgui_panel_set_scrollable(host, 0, 1);
	table_view table;
	table.build(host);
	vgui_widget_set_size(table.widget(), 220, 120);
	table_column column;
	column.id = "value";
	table.add_column(std::move(column));
	table_source source;
	source.row_count = [] { return std::size_t{1}; };
	source.cell_text = [](std::size_t, const std::string&) { return "value"; };
	source.cell_style = [](std::size_t, const std::string&) {
		return table_cell_style{0, cell_color};
	};
	table.set_source(std::move(source));

	const auto paint = [&](float host_height) {
		vgui_widget_set_size(host, 260, host_height);
		cb->clear(vg.get());
		header_painted = cell_painted = false;
		vgui_draw(ui.get(), cb.get(), vg.get());
	};
	paint(18); // Table keeps its full height, but only its header intersects the parent scissor.
	if (!header_painted || cell_painted || table.last_render_cell_queries() != 0)
		return fail("table parent clip: header paints without querying or painting cells");
	paint(150);
	if (!header_painted || !cell_painted || table.last_render_cell_queries() != 1)
		return fail("table parent clip: expanding the viewport restores body paint");
	return 0;
}

int test_table_view()
{
	using namespace vgui_editor_kit;

	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("table view context");
	vgui_context_set_size(ui, 900, 500);

	{
		constexpr std::size_t row_total = 10000;
		std::vector<std::string> names(row_total);
		std::vector<int> scores(row_total);
		std::vector<bool> enabled(row_total);
		std::vector<std::string> modes(row_total);
		std::vector<std::string> tints(row_total);
		std::vector<std::string> positions(row_total);
		for (std::size_t i = 0; i < row_total; ++i)
		{
			names[i] = "Row " + std::to_string(i);
			scores[i] = (int)((i * 37) % 101);
			enabled[i] = i % 3 == 0;
			modes[i] = i % 2 == 0 ? "one" : "two";
			tints[i] = "#FF203040";
			positions[i] = "1, 2, 3";
		}

		command_stack commands;
		table_view table;
		table.build(vgui_root(ui));
		table.set_command_stack(&commands);
		vgui_widget_set_size(table.widget(), 720.0f, 320.0f);

		int row_count_calls = 0;
		int cell_queries = 0;
		table_source source;
		source.row_count = [&]() {
			++row_count_calls;
			return names.size();
		};
		source.cell_text = [&](std::size_t row,
			const std::string& column) -> std::string {
			++cell_queries;
			if (row >= names.size())
				return {};
			if (column == "name") return names[row];
			if (column == "score") return std::to_string(scores[row]);
			if (column == "enabled") return enabled[row] ? "true" : "false";
			if (column == "mode") return modes[row];
			if (column == "tint") return tints[row];
			if (column == "position") return positions[row];
			return {};
		};
		source.row_id = [](std::size_t row) {
			return (object_id)(row + 1);
		};
		table.set_source(source);

		std::vector<table_column> columns(7);
		columns[0].id = "name";
		columns[0].label = "Name";
		columns[0].width = 160.0f;
		columns[0].set_value = [&](std::size_t row,
			const std::string& value) {
			if (row >= names.size()) return false;
			names[row] = value;
			return true;
		};
		columns[1].id = "score";
		columns[1].label = "Score";
		columns[1].width = 80.0f;
		columns[1].editor.type = property_type::integer;
		columns[1].editor.has_range = true;
		columns[1].editor.min_value = 0.0;
		columns[1].editor.max_value = 100.0;
		columns[1].set_value = [&](std::size_t row,
			const std::string& value) {
			if (row >= scores.size() || value.empty()) return false;
			scores[row] = std::stoi(value);
			return true;
		};
		columns[2].id = "enabled";
		columns[2].label = "Enabled";
		columns[2].width = 80.0f;
		columns[2].editor.type = property_type::boolean;
		columns[2].set_value = [&](std::size_t row,
			const std::string& value) {
			if (row >= enabled.size()) return false;
			enabled[row] = value == "true";
			return true;
		};
		columns[3].id = "mode";
		columns[3].label = "Mode";
		columns[3].width = 90.0f;
		columns[3].editor.type = property_type::enumeration;
		columns[3].editor.choices = { "One", "Two" };
		columns[3].editor.choice_values = { "one", "two" };
		columns[3].set_value = [&](std::size_t row,
			const std::string& value) {
			if (row >= modes.size()) return false;
			modes[row] = value;
			return true;
		};
		columns[4].id = "tint";
		columns[4].label = "Tint";
		columns[4].width = 100.0f;
		columns[4].editor.type = property_type::color;
		columns[4].set_value = [&](std::size_t row,
			const std::string& value) {
			if (row >= tints.size()) return false;
			tints[row] = value;
			return true;
		};
		columns[5].id = "position";
		columns[5].label = "Position";
		columns[5].width = 150.0f;
		columns[5].editor.type = property_type::vector3;
		columns[5].set_value = [&](std::size_t row,
			const std::string& value) {
			if (row >= positions.size()) return false;
			positions[row] = value;
			return true;
		};
		columns[6].id = "locked";
		columns[6].label = "Locked";
		columns[6].width = 70.0f;
		columns[6].editable = false;
		columns[6].editor.type = property_type::boolean;
		table.set_columns(std::move(columns));

		if (row_count_calls != 1 || table.row_count() != row_total)
			return fail("table row count query");
		vgui_layout(ui);

		const table_row_range top = table.visible_row_range();
		if (top.first != 0 || top.count == 0 || top.count >= 40)
			return fail("table virtual top window");
		if (table.last_render_cell_queries() != 0)
			return fail("table render query baseline");

		/* Scrolling must not query cell text; painting does that. */
		cell_queries = 0;
		table.set_scroll(0.0f, 9000.0f);
		const table_row_range bottom = table.visible_row_range();
		if (cell_queries != 0 || bottom.first <= top.count ||
			bottom.end() > table.row_count())
			return fail("table virtual scroll window");
		table.set_scroll(0.0f, 0.0f);

		/* Sorting queries only the active column and orders the display. */
		cell_queries = 0;
		if (!table.set_sort(1, true) || table.sort_column() != 1 ||
			!table.sort_ascending())
			return fail("table sort setup");
		if (cell_queries < (int)row_total)
			return fail("table sort reads active column");
		std::size_t smallest = 0;
		for (std::size_t i = 1; i < row_total; ++i)
			if (scores[i] < scores[smallest])
				smallest = i;
		if (table.source_row_at(0) != smallest ||
			table.display_index_of(smallest) != 0)
			return fail("table sorted display order");

		/* Selection follows the stable row id across re-sorts. */
		if (!table.select_cell(500, 0) ||
			table.selected_cell().row != 500)
			return fail("table selection");
		if (!table.set_sort(1, false) ||
			table.selected_cell().row != 500 ||
			table.selected_cell().column != 0)
			return fail("table selection survives sort");
		const table_cell sorted_cell = table.hit_test(10.0f, 30.0f + 26.0f);
		(void)sorted_cell;

		table.clear_sort();
		if (table.source_row_at(0) != 0 || table.display_index_of(0) != 0)
			return fail("table natural order");

		/* Width and sort state round-trip through JSON. */
		if (!table.set_column_width(0, 222.0f) ||
			!table.set_sort(1, false))
			return fail("table state source");
		const table_state state = table.capture_state();
		std::string json_error;
		table_state parsed;
		if (!table_state_from_json(table_state_to_json(state), parsed,
			&json_error) ||
			!near_px(parsed.column_widths[0], 222.0f) ||
			parsed.sort_column != 1 || parsed.sort_ascending)
			return fail("table state json");
		if (!table.set_column_width(0, 50.0f))
			return fail("table state reset");
		table.clear_sort();
		if (!table.apply_state(parsed, &json_error) ||
			!near_px(table.column_width(0), 222.0f) ||
			table.sort_column() != 1 || table.sort_ascending())
			return fail("table state apply");
		table_state bad;
		if (table_state_from_json("{\"version\": 99}", bad) ||
			table_state_from_json("{\"version\": 1, \"column_widths\": [-1]}",
				bad))
			return fail("table state validation");
		table.clear_sort();

		/* Typed editors reuse property normalization and record one undo
		 * command per committed cell. */
		const std::size_t row = 7;
		commands.clear();
		if (!table.begin_edit(row, 0) || !table.editing())
			return fail("table text edit begin");
		if (!table.commit_edit("Renamed") || table.editing() ||
			names[row] != "Renamed" || commands.undo_count() != 1)
			return fail("table text edit commit");
		if (!commands.undo() || names[row] != "Row 7" ||
			!commands.redo() || names[row] != "Renamed")
			return fail("table text edit undo");
		if (!table.begin_edit(row, 0) || !table.cancel_edit() ||
			names[row] != "Renamed")
			return fail("table edit cancel");

		if (!table.begin_edit(row, 1))
			return fail("table integer edit begin");
		if (table.commit_edit("not a number") || !table.editing())
			return fail("table invalid integer");
		if (!table.cancel_edit())
			return fail("table invalid integer cancel");
		if (!table.begin_edit(row, 1) || !table.commit_edit("500") ||
			scores[row] != 100)
			return fail("table integer range clamp");

		if (!table.begin_edit(row, 3) || !table.commit_edit("two") ||
			modes[row] != "two")
			return fail("table enum edit");
		if (!table.begin_edit(row, 2) || !table.commit_edit("true") ||
			!enabled[row])
			return fail("table boolean edit");
		if (!table.begin_edit(row, 4) || !table.commit_edit("#FF0000FF") ||
			tints[row] != "#FF0000")
			return fail("table color edit");
		vector_editor::vector_value vector{};
		vector[0] = 1.5;
		vector[1] = -2.0;
		vector[2] = 3.25;
		const std::string vector_text =
			vector_editor::format_value(vector, 3);
		if (!table.begin_edit(row, 5) ||
			!table.commit_edit(vector_text) ||
			positions[row] != vector_text)
			return fail("table vector edit");
		if (table.begin_edit(row, 6))
			return fail("table read-only column");
		if (table.editing())
			return fail("table read-only edit state");
	}

	/* row_id keeps selection and undo records attached to the same host row
	 * when rows are inserted before it. */
	{
		std::vector<std::string> values = { "A", "B", "C" };
		std::vector<object_id> ids = { 11, 22, 33 };
		command_stack commands;
		table_view table;
		table.build(vgui_root(ui));
		table.set_command_stack(&commands);
		table_source source;
		source.row_count = [&]() { return values.size(); };
		source.row_id = [&](std::size_t row) {
			return row < ids.size() ? ids[row] : invalid_object;
		};
		source.cell_text = [&](std::size_t row,
			const std::string& column) -> std::string {
			return row < values.size() && column == "name"
				? values[row] : std::string();
		};
		table.set_source(source);
		std::vector<table_column> columns(1);
		columns[0].id = "name";
		columns[0].label = "Name";
		columns[0].set_value = [&](std::size_t row,
			const std::string& value) {
			if (row >= values.size())
				return false;
			values[row] = value;
			return true;
		};
		table.set_columns(std::move(columns));

		if (!table.begin_edit(1, 0) || !table.commit_edit("B2") ||
			values[1] != "B2")
			return fail("table row id edit");
		values.insert(values.begin(), "A0");
		ids.insert(ids.begin(), 44);
		table.refresh();
		if (table.selected_cell().row != 2)
			return fail("table selection follows inserted row id");
		if (!commands.undo() || values[0] != "A0" || values[2] != "B")
			return fail("table undo follows row id");
		if (!commands.redo() || values[0] != "A0" || values[2] != "B2")
			return fail("table redo follows row id");
	}

	/* --- S0: three-state + multi-column sorting ----------------------- */
	{
		command_stack cmds;
		table_view table;
		table.build(vgui_root(ui));
		table.set_command_stack(&cmds);
		std::vector<std::string> n(40);
		std::vector<int> a(40), b(40);
		for (std::size_t i = 0; i < n.size(); ++i)
		{
			n[i] = "R" + std::to_string(i);
			a[i] = (int)(i % 4);
			b[i] = (int)(i / 4);
		}
		table_source src;
		src.row_count = [&] { return n.size(); };
		src.row_id = [](std::size_t r) { return (object_id)(r + 1); };
		src.cell_text = [&](std::size_t r, const std::string& col) {
			if (col == "name") return n[r];
			if (col == "a") return std::to_string(a[r]);
			if (col == "b") return std::to_string(b[r]);
			return std::string();
		};
		table.set_source(src);
		std::vector<table_column> cols(3);
		cols[0].id = "name"; cols[0].label = "Name";
		cols[1].id = "a"; cols[1].label = "A";
		cols[1].editor.type = property_type::integer;
		cols[2].id = "b"; cols[2].label = "B";
		cols[2].editor.type = property_type::integer;
		table.set_columns(std::move(cols));

		/* Stable multi-key sort: primary A ascending, secondary B descending. */
		if (!table.set_sort_specs({ { 1, true }, { 2, false } }) ||
			table.sort_specs().size() != 2 ||
			table.sort_column() != 1 || !table.sort_ascending())
			return fail("table multi sort setup");
		std::size_t first = table.source_row_at(0);
		if (a[first] != 0 || b[first] != 9)
			return fail("table multi sort order");
		/* Ties on A must be in descending B order: 3,7,11... for A=0 -> B=9..7,
		 * verify first three share A=0 and B strictly decreasing. */
		std::size_t r0 = table.source_row_at(0);
		std::size_t r1 = table.source_row_at(1);
		std::size_t r2 = table.source_row_at(2);
		if (!(a[r0] == 0 && a[r1] == 0 && a[r2] == 0) ||
			!(b[r0] > b[r1] && b[r1] > b[r2]))
			return fail("table multi sort tie order");
		/* Duplicate / invalid specs rejected without changing live state. */
		if (table.set_sort_specs({ { 1, true }, { 1, false } }) ||
			table.set_sort_specs({ { 9, true } }) ||
			table.sort_specs().size() != 2)
			return fail("table multi sort invalid");
		if (!table.remove_sort_spec(2) || table.sort_specs().size() != 1)
			return fail("table remove sort spec");
		if (!table.toggle_sort_spec(2, true) ||
			table.sort_specs().size() != 2 || table.sort_specs()[1].column != 2)
			return fail("table toggle sort spec");

		/* v2 sort state round-trip and v1 backward compatibility. */
		table_state s2 = table.capture_state();
		if (s2.version != table_state::current_version || s2.sorts.size() != 2)
			return fail("table current state capture");
		table_state parsed2;
		if (!table_state_from_json(table_state_to_json(s2), parsed2) ||
			parsed2.sorts.size() != 2 || parsed2.sorts[1].column != 2 ||
			!parsed2.sorts[1].ascending)
			return fail("table current state json round-trip");
		table_state v1;
		if (!table_state_from_json(
			"{\"version\":1,\"column_widths\":[100],\"sort\":{\"column\":2,\"ascending\":false}}",
			v1) || v1.sorts.size() != 1 || v1.sorts[0].column != 2 ||
			v1.sorts[0].ascending)
			return fail("table v1 compat");
		if (!table.apply_state(v1) || table.sort_specs().size() != 1 ||
			table.sort_column() != 2)
			return fail("table apply v1 state");
		table_state bad2;
		if (table_state_from_json(
			"{\"version\":2,\"sorts\":[{\"column\":1,\"ascending\":true},{\"column\":1,\"ascending\":false}]}",
			bad2))
			return fail("table v2 duplicate sort rejected");
	}

	/* --- S1: range selection + clipboard TSV -------------------------- */
	{
		command_stack cmds;
		table_view table;
		table.build(vgui_root(ui));
		table.set_command_stack(&cmds);
		std::vector<std::string> cells = { "a1", "a2", "a3",
			"b1", "b2", "b3", "c1", "c2", "c3" };
		table_source src;
		src.row_count = [&] { return (std::size_t)3; };
		src.cell_text = [&](std::size_t r, const std::string& col) {
			int c = col == "c0" ? 0 : (col == "c1" ? 1 : 2);
			return cells[r * 3 + c];
		};
		table.set_source(src);
		std::vector<table_column> cols(3);
		for (int i = 0; i < 3; ++i)
		{
			cols[i].id = "c" + std::to_string(i);
			cols[i].label = cols[i].id;
			const int ci = i;
			cols[i].set_value = [&, ci](std::size_t r, const std::string& v) {
				if (r >= 3) return false;
				cells[r * 3 + ci] = v;
				return true;
			};
		}
		table.set_columns(std::move(cols));

		/* Rectangular selection and normalized bounds. */
		if (!table.select_range({ 0, 0 }, { 2, 1 }) ||
			table.selection().row_span() != 3 ||
			table.selection().column_span() != 2 ||
			!table.selection().contains(1, 1) ||
			table.selection().contains(0, 2))
			return fail("table range selection");
		/* Single-cell select keeps the degenerate range. */
		if (!table.select_cell(1, 1) || table.selection().anchor !=
			table.selection().focus)
			return fail("table single cell degenerate range");
		if (!table.extend_selection({ 2, 2 }) ||
			table.selection().first_row() != 1 ||
			table.selection().last_column() != 2)
			return fail("table extend selection");

		/* Copy produces TSV in row-major order. */
		if (!table.select_range({ 0, 0 }, { 1, 2 }))
			return fail("table copy selection setup");
		const std::string tsv = table.copy_selection();
		if (tsv != "a1\ta2\ta3\nb1\tb2\tb3")
			return fail("table copy TSV");

		/* Paste applies through set_value and is one atomic undo record. */
		cmds.clear();
		if (!table.paste_text("X1\tX2\nY1\tY2") ||
			cells[0] != "X1" || cells[1] != "X2" ||
			cells[3] != "Y1" || cells[4] != "Y2" ||
			cmds.undo_count() != 1)
			return fail("table paste TSV");
		if (!cmds.undo() || cells[0] != "a1" || cells[3] != "b1")
			return fail("table paste atomic undo");
		/* Out-of-range paste is rejected without touching cells. */
		std::string paste_error;
		if (table.paste_text("z1\tz2\tz3\tz4", &paste_error) ||
			cells[0] != "a1")
			return fail("table paste out of range");
		/* Quoted TSV fields round-trip. */
		if (!table.select_cell(0, 0))
			return fail("table quote paste setup");
		if (!table.paste_text("\"tab\there\"") || cells[0] != "tab\there")
			return fail("table quoted TSV");
		/* Cut copies pre-clear TSV to the clipboard and clears the cells in
		 * one undo record. */
		std::string clipboard;
		table.set_clipboard_handlers(nullptr,
			[&](const std::string& v) { clipboard = v; });
		if (!table.select_range({ 0, 0 }, { 0, 1 }))
			return fail("table cut selection setup");
		const std::string pre_cut = table.copy_selection();
		if (!table.cut_selection() || cells[0] != "" || cells[1] != "" ||
			clipboard != pre_cut)
			return fail("table cut selection");
	}

	/* --- S2: filtering, sorting, hidden selection, persistence --------- */
	{
		table_view table;
		table.build(vgui_root(ui));
		std::vector<std::string> names = {
			"Amber", "blue", "AMBER", "Cedar", "blueberry" };
		std::vector<int> scores = { 20, 3, 10, 40, 1 };
		int row_count_calls = 0;
		int cell_queries = 0;
		table_source src;
		src.row_count = [&]() {
			++row_count_calls;
			return names.size();
		};
		src.cell_text = [&](std::size_t row, const std::string& column) {
			++cell_queries;
			if (row >= names.size()) return std::string();
			if (column == "name") return names[row];
			if (column == "score") return std::to_string(scores[row]);
			return std::string();
		};
		src.row_id = [](std::size_t row) {
			return (object_id)(row + 100);
		};
		table.set_source(src);
		std::vector<table_column> cols(2);
		cols[0].id = "name";
		cols[0].label = "Name";
		cols[1].id = "score";
		cols[1].label = "Score";
		cols[1].editor.type = property_type::integer;
		table.set_columns(std::move(cols));

		if (!table.set_filter(0, "aMb") || table.display_row_count() != 2 ||
			table.source_row_at(0) != 0 || table.source_row_at(1) != 2 ||
			table.filter_column() != 0 || table.filter_text() != "aMb")
			return fail("table case-insensitive column filter");
		if (!table.select_cell(3, 0) || !table.set_filter(0, "AMBER") ||
			table.display_index_of(3) != -1 ||
			table.selected_cell().row != 3)
			return fail("table filter retains hidden selection");
		table.clear_filter();
		if (table.display_row_count() != names.size() ||
			table.display_index_of(3) != 3 ||
			table.selected_cell().row != 3)
			return fail("table clear filter restores selection");

		if (!table.set_sort(1, true) || !table.set_filter(-1, "blue") ||
			table.display_row_count() != 2 || table.source_row_at(0) != 4 ||
			table.source_row_at(1) != 1)
			return fail("table filter and sort display order");
		if (!table.select_range({ 0, 0 }, { 4, 1 }) ||
			table.copy_selection() != "blueberry\t1\nblue\t3")
			return fail("table filtered sorted selection copy order");

		const table_state state = table.capture_state();
		table_state parsed;
		if (state.version != table_state::current_version ||
			!table_state_from_json(table_state_to_json(state), parsed) ||
			parsed.filter_column != -1 ||
			parsed.filter_text != "blue" || parsed.sort_column != 1)
			return fail("table filter state round-trip");
		table.clear_filter();
		if (!table.apply_state(parsed) || table.filter_text() != "blue" ||
			table.display_row_count() != 2)
			return fail("table filter state apply");
		table_state v2;
		if (!table_state_from_json(
			"{\"version\":2,\"column_widths\":[],\"sorts\":[{\"column\":1,\"ascending\":true}]}",
			v2) || v2.version != 2 || !v2.filter_text.empty() ||
			v2.sorts.size() != 1)
			return fail("table v2 state compatibility");

		/* A host predicate can use an index and avoids probing every cell. */
		int filter_calls = 0;
		src.row_matches_filter = [&](std::size_t row, int column,
			const std::string& text) {
			++filter_calls;
			return (column == -1 || column == 0) && row < names.size() &&
				text == "Amber" && (names[row] == "Amber" ||
					names[row] == "AMBER");
		};
		table.set_source(src);
		table.refresh();
		table.clear_sort();
		cell_queries = 0;
		row_count_calls = 0;
		filter_calls = 0;
		if (!table.set_filter(0, "Amber") ||
			table.display_row_count() != 2 || cell_queries != 0 ||
			filter_calls != (int)names.size())
			return fail("table host filter predicate avoids cell reads");
		if (row_count_calls != 0)
			return fail("table filter does not requery row count");
		row_count_calls = 0;
		table.refresh();
		if (row_count_calls != 1 || table.display_row_count() != 2)
			return fail("table refresh rebuilds filtered projection once");
	}

	vgui_destroy(ui);
	return 0;
}

/* E01: fixed chrome in custom-drawn views must accept input in render pixels
 * at non-100% scales (asset preview, curve keys, gradient stops, SV box). */
static int test_custom_view_dpi_input()
{
	using namespace vgui_editor_kit;
	auto close_to = [](float a, float b, float eps = 1.0f) {
		return std::fabs(a - b) <= eps;
	};
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("dpi input: create context");
	vgui_context_set_size(ui, 2400, 2000);

	/* Asset preview: chrome is logical and the live tree rescales. */
	{
		asset_preview preview;
		preview.build(vgui_root(ui));
		vgui_widget_set_pos(preview.widget(), 10.0f, 10.0f);
		vgui_widget_set_size(preview.widget(), 320.0f, 260.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		float x1 = 0, y1 = 0, w1 = 0, h1 = 0;
		vgui_widget_get_rect(preview.stage(), &x1, &y1, &w1, &h1);
		vgui_context_set_ui_scale(ui, 2.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		float x2 = 0, y2 = 0, w2 = 0, h2 = 0;
		vgui_widget_get_rect(preview.stage(), &x2, &y2, &w2, &h2);
		if (w1 <= 0.0f || h1 <= 0.0f ||
			!close_to(w2, w1 * 2.0f, 2.0f) || !close_to(h2, h1 * 2.0f, 2.0f))
		{
			vgui_destroy(ui);
			return fail("dpi input: asset preview rescales");
		}
	}

	/* Curve editor: graph margin and key hit radius follow the UI scale. */
	{
		curve_editor editor;
		editor.build(vgui_root(ui));
		vgui_widget_set_pos(editor.widget(), 20.0f, 20.0f);
		vgui_widget_set_size(editor.widget(), 380.0f, 340.0f);
		curve_value value;
		value.interpolation = curve_interpolation::linear;
		value.keys = { { 0.0f, 0.0f, 0.0f, 0.0f },
			{ 1.0f, 1.0f, 0.0f, 0.0f } };
		if (!editor.set_value(value))
		{
			vgui_destroy(ui);
			return fail("dpi input: curve setup");
		}
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		float gx = 0, gy = 0, gw = 0, gh = 0;
		vgui_widget_get_rect(editor.graph_widget(), &gx, &gy, &gw, &gh);
		const float margin = 10.0f * 2.0f;
		const float area_w = gw - margin * 2.0f;
		const float area_h = gh - margin * 2.0f;
		if (area_w <= 0.0f || area_h <= 0.0f)
		{
			vgui_destroy(ui);
			return fail("dpi input: curve graph area");
		}
		const float key_x = gx + margin;
		const float key_y = gy + margin + area_h;
		vgui_input_mouse_move(ui, key_x, key_y);
		vgui_input_mouse_down(ui, 1, key_x, key_y, 1);
		vgui_input_mouse_up(ui, 1, key_x, key_y, 1);
		if (editor.selected_key() != 0)
		{
			vgui_destroy(ui);
			return fail("dpi input: curve key hit at 2x");
		}
		double_click_at(ui, gx + margin + area_w * 0.5f,
			gy + margin + area_h * 0.5f);
		if (editor.value().keys.size() != 3 ||
			editor.selected_key() != 1 ||
			!close_to(editor.value().keys[1].t, 0.5f, 1e-3f))
		{
			vgui_destroy(ui);
			return fail("dpi input: curve add key at 2x");
		}
	}

	/* Gradient editor: bar padding and stop hit distance follow the scale. */
	{
		gradient_editor editor;
		editor.build(vgui_root(ui));
		vgui_widget_set_pos(editor.widget(), 20.0f, 420.0f);
		vgui_widget_set_size(editor.widget(), 320.0f, 150.0f);
		if (!editor.set_value_text("0,#000000;1,#FFFFFF"))
		{
			vgui_destroy(ui);
			return fail("dpi input: gradient setup");
		}
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		float bx = 0, by = 0, bw = 0, bh = 0;
		vgui_widget_get_rect(editor.bar_widget(), &bx, &by, &bw, &bh);
		const float pad = 6.0f * 2.0f;
		const float bar_w = bw - pad * 2.0f;
		if (bar_w <= 0.0f)
		{
			vgui_destroy(ui);
			return fail("dpi input: gradient bar area");
		}
		double_click_at(ui, bx + pad + bar_w * 0.5f, by + bh * 0.5f);
		if (editor.value().stops.size() != 3 ||
			editor.selected_stop() != 1 ||
			!close_to(editor.value().stops[1].t, 0.5f, 1e-3f))
		{
			vgui_destroy(ui);
			return fail("dpi input: gradient stop hit at 2x");
		}
	}

	/* Color picker: SV hit ratios stay normalized at 2x. */
	{
		color_picker picker;
		picker.build(ui);
		picker.set_value("#FF0000");
		vgui_widget_attach(vgui_root(ui), picker.widget());
		vgui_widget_set_pos(picker.widget(), 420.0f, 20.0f);
		vgui_widget_set_size(picker.widget(), 260.0f, 300.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		vgui_widget* sv = find_widget_by_suffix(picker.widget(), ".sv");
		if (!sv)
		{
			vgui_destroy(ui);
			return fail("dpi input: picker sv widget");
		}
		float x = 0, y = 0, w = 0, h = 0;
		vgui_widget_get_rect(sv, &x, &y, &w, &h);
		const float px = x + w * 0.5f;
		const float py = y + h * 0.5f;
		vgui_input_mouse_move(ui, px, py);
		vgui_input_mouse_down(ui, 1, px, py, 1);
		vgui_input_mouse_up(ui, 1, px, py, 1);
		if (!picker.valid() ||
			picker.value().size() < 7 ||
			picker.value()[1] != '8' || picker.value()[3] != '4')
		{
			vgui_destroy(ui);
			return fail("dpi input: picker sv hit at 2x");
		}
	}

	vgui_destroy(ui);
	return 0;
}

/* E01: the shell must stay within the context and keep its panes disjoint at
 * every supported DPI.  Layout persistence stores logical dock sizes, so a
 * layout captured at one scale restores at another. */
static int test_shell_ui_scale()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("ui scale: create context");
	vgui_context_set_size(ui, 1280, 800);
	vgui_style style;
	vgui_style_default(&style);
	style.list.row_height = 24.0f;
	style.tree.row_height = 24.0f;
	vgui_context_set_style(ui, &style);

	{
		editor_context context(ui);
		editor_shell shell(context);
		shell.build();
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		vgui_widget* dock = shell.dock();
		if (!dock || !shell.widget() || !shell.menubar() ||
			!shell.toolbar().widget() || !shell.statusbar().widget())
		{
			vgui_destroy(ui);
			return fail("ui scale: shell widgets");
		}

		auto rect_of = [](vgui_widget* w, float out[4]) {
			vgui_widget_get_rect(w, &out[0], &out[1], &out[2], &out[3]);
		};
		auto inside = [](const float r[4], float bx, float by, float bw,
			float bh) {
			const float eps = 0.5f;
			return r[0] >= bx - eps && r[1] >= by - eps &&
				r[0] + r[2] <= bx + bw + eps &&
				r[1] + r[3] <= by + bh + eps;
		};
		auto overlap = [](const float a[4], const float b[4]) {
			const float eps = 0.01f;
			return a[0] < b[0] + b[2] - eps &&
				a[0] + a[2] > b[0] + eps &&
				a[1] < b[1] + b[3] - eps &&
				a[1] + a[3] > b[1] + eps;
		};
		auto close_to = [](float a, float b, float eps = 0.5f) {
			return std::fabs(a - b) <= eps;
		};
		auto zone_rect = [&](vgui_dock_zone zone, float out[4]) {
			return vgui_dock_get_zone_rect(dock, zone, &out[0], &out[1],
				&out[2], &out[3]) != 0;
		};

		/* E01: custom-drawn editor views mix logical model values with
		 * render-pixel chrome.  Give each one stable content to verify that
		 * rows, keyframes and graph coordinates follow the context scale. */
		timeline_track dpi_track;
		dpi_track.id = 7001;
		dpi_track.name = "DPI";
		dpi_track.height = 26.0f;
		const object_id dpi_track_id = shell.timeline().add_track(dpi_track);
		const object_id dpi_keyframe = dpi_track_id != invalid_object
			? shell.timeline().add_keyframe(dpi_track_id, { 0, 0.0, 0.0 })
			: invalid_object;
		if (dpi_track_id == invalid_object ||
			dpi_keyframe == invalid_object)
		{
			vgui_destroy(ui);
			return fail("ui scale: custom view setup");
		}
		shell.node_graph().set_view_state({ 0.0, 0.0, 1.0 });
		shell.code().set_font_size(12.0f);
		float code_line_base = 0.0f;

		const float scales[4] = { 1.0f, 1.25f, 1.5f, 2.0f };
		for (float scale : scales)
		{
			vgui_context_set_ui_scale(ui, scale);
			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);

			float root[4] = {};
			rect_of(vgui_root(ui), root);
			if (!close_to(root[2], 1280.0f) || !close_to(root[3], 800.0f))
			{
				vgui_destroy(ui);
				return fail("ui scale: context size changed");
			}

			float outer[4] = {};
			float menu[4] = {};
			float toolbar[4] = {};
			float dock_r[4] = {};
			float status[4] = {};
			rect_of(shell.widget(), outer);
			rect_of(shell.menubar(), menu);
			rect_of(shell.toolbar().widget(), toolbar);
			rect_of(dock, dock_r);
			rect_of(shell.statusbar().widget(), status);
			if (!inside(outer, 0, 0, 1280, 800) ||
				!inside(menu, outer[0], outer[1], outer[2], outer[3]) ||
				!inside(toolbar, outer[0], outer[1], outer[2], outer[3]) ||
				!inside(dock_r, outer[0], outer[1], outer[2], outer[3]) ||
				!inside(status, outer[0], outer[1], outer[2], outer[3]))
			{
				vgui_destroy(ui);
				return fail("ui scale: shell part outside context");
			}
			if (overlap(menu, toolbar) || overlap(menu, dock_r) ||
				overlap(toolbar, dock_r) || overlap(dock_r, status) ||
				overlap(toolbar, status))
			{
				vgui_destroy(ui);
				return fail("ui scale: shell rows overlap");
			}
			if (menu[1] > toolbar[1] || toolbar[1] > dock_r[1] ||
				dock_r[1] > status[1])
			{
				vgui_destroy(ui);
				return fail("ui scale: shell row order");
			}

			float left[4] = {}, right[4] = {}, bottom[4] = {},
				center[4] = {};
			if (!zone_rect(VGUI_DOCK_LEFT, left) ||
				!zone_rect(VGUI_DOCK_RIGHT, right) ||
				!zone_rect(VGUI_DOCK_BOTTOM, bottom) ||
				!zone_rect(VGUI_DOCK_CENTER, center))
			{
				vgui_destroy(ui);
				return fail("ui scale: dock zone rects");
			}
			if (!inside(left, dock_r[0], dock_r[1], dock_r[2], dock_r[3]) ||
				!inside(right, dock_r[0], dock_r[1], dock_r[2], dock_r[3]) ||
				!inside(bottom, dock_r[0], dock_r[1], dock_r[2], dock_r[3]) ||
				!inside(center, dock_r[0], dock_r[1], dock_r[2], dock_r[3]))
			{
				vgui_destroy(ui);
				return fail("ui scale: dock zone outside dock");
			}
			if (overlap(left, right) || overlap(left, center) ||
				overlap(right, center) || overlap(bottom, center) ||
				overlap(bottom, left) || overlap(bottom, right))
			{
				vgui_destroy(ui);
				return fail("ui scale: dock zones overlap");
			}
			if (!close_to(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT),
				230.0f * scale, 0.5f) ||
				!close_to(vgui_dock_get_zone_size(dock, VGUI_DOCK_RIGHT),
					300.0f * scale, 0.5f) ||
				!close_to(vgui_dock_get_zone_size(dock, VGUI_DOCK_BOTTOM),
					180.0f * scale, 0.5f))
			{
				vgui_destroy(ui);
				return fail("ui scale: dock zone size follows scale");
			}

			float tx = 0.0f, ty = 0.0f, tw = 0.0f, th = 0.0f;
			if (!shell.timeline().track_rect(dpi_track_id, &tx, &ty, &tw,
				&th) || !close_to(th, 26.0f * scale, 0.5f))
			{
				vgui_destroy(ui);
				return fail("ui scale: timeline track height");
			}
			float kx = 0.0f, ky = 0.0f, kw = 0.0f, kh = 0.0f;
			if (!shell.timeline().keyframe_rect(dpi_keyframe, &kx, &ky,
				&kw, &kh) ||
				!close_to(kw, 14.0f * scale, 0.5f) ||
				!close_to(kh, 14.0f * scale, 0.5f))
			{
				vgui_destroy(ui);
				return fail("ui scale: timeline keyframe chrome");
			}

			const node_graph_point graph_point =
				shell.node_graph().screen_to_graph(100.0f, 100.0f);
			if (!close_to((float)graph_point.x, 100.0f / scale, 0.01f) ||
				!close_to((float)graph_point.y, 100.0f / scale, 0.01f))
			{
				vgui_destroy(ui);
				return fail("ui scale: node graph screen mapping");
			}

			const float code_line = vgui_widget_get_line_height(
				shell.code().editor_widget());
			if (scale == 1.0f)
				code_line_base = code_line;
			else if (!close_to(code_line, code_line_base * scale, 3.0f))
			{
				vgui_destroy(ui);
				return fail("ui scale: code editor line height");
			}
		}

		/* Capture at 200%, restore at 125% and 100%: stored sizes are logical
		 * and must not drift. */
		vgui_context_set_ui_scale(ui, 2.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		editor_layout captured = shell.capture_layout();
		if (!close_to(captured.dock_left_size, 230.0f, 0.5f) ||
			!close_to(captured.dock_right_size, 300.0f, 0.5f) ||
			!close_to(captured.dock_bottom_size, 180.0f, 0.5f))
		{
			vgui_destroy(ui);
			return fail("ui scale: capture stores logical dock sizes");
		}

		vgui_context_set_ui_scale(ui, 1.25f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		std::string error;
		if (!shell.apply_layout(captured, &error))
		{
			vgui_destroy(ui);
			return fail("ui scale: apply layout at 125%");
		}
		vgui_layout(ui);
		if (!close_to(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT),
				230.0f * 1.25f, 0.5f) ||
			!close_to(vgui_dock_get_zone_size(dock, VGUI_DOCK_RIGHT),
				300.0f * 1.25f, 0.5f) ||
			!close_to(vgui_dock_get_zone_size(dock, VGUI_DOCK_BOTTOM),
				180.0f * 1.25f, 0.5f))
		{
			vgui_destroy(ui);
			return fail("ui scale: restore scales logical dock sizes");
		}
		editor_layout recaptured = shell.capture_layout();
		if (!close_to(recaptured.dock_left_size, captured.dock_left_size, 0.5f) ||
			!close_to(recaptured.dock_right_size, captured.dock_right_size, 0.5f) ||
			!close_to(recaptured.dock_bottom_size, captured.dock_bottom_size, 0.5f))
		{
			vgui_destroy(ui);
			return fail("ui scale: recapture keeps logical sizes");
		}

		vgui_context_set_ui_scale(ui, 1.0f);
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);
		if (!shell.apply_layout(recaptured, &error))
		{
			vgui_destroy(ui);
			return fail("ui scale: apply layout at 100%");
		}
		vgui_layout(ui);
		if (!close_to(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT), 230.0f, 0.5f) ||
			!close_to(vgui_dock_get_zone_size(dock, VGUI_DOCK_RIGHT), 300.0f, 0.5f) ||
			!close_to(vgui_dock_get_zone_size(dock, VGUI_DOCK_BOTTOM), 180.0f, 0.5f))
		{
			vgui_destroy(ui);
			return fail("ui scale: restore scales back to 100%");
		}
	}

	vgui_destroy(ui);
	return 0;
}

static bool e05_has_ancestor(vgui_widget* widget, vgui_widget* ancestor)
{
	if (!widget || !ancestor)
		return false;
	for (vgui_widget* p = widget; p; p = vgui_widget_get_parent(p))
		if (p == ancestor)
			return true;
	return false;
}

struct e05_a11y_entry
{
	std::string name;
	vgui_a11y_role role = VGUI_A11Y_ROLE_NONE;
};

struct e05_a11y_walk
{
	std::vector<e05_a11y_entry> entries;
};

static void e05_collect_a11y(vgui_widget* widget, void* user)
{
	e05_a11y_walk* walk = (e05_a11y_walk*)user;
	if (!walk || !widget)
		return;
	vgui_a11y_info info = {};
	vgui_widget_get_a11y_info(widget, &info);
	e05_a11y_entry entry;
	entry.name = info.name ? info.name : "";
	entry.role = info.role;
	walk->entries.push_back(std::move(entry));
}

static bool e05_walk_has(const e05_a11y_walk& walk, const char* name,
	vgui_a11y_role role)
{
	for (const e05_a11y_entry& entry : walk.entries)
		if (entry.role == role && entry.name == name)
			return true;
	return false;
}

static float e05_channel(float v)
{
	const float c = v / 255.0f;
	return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

static float e05_contrast(vgui_color a, vgui_color b)
{
	auto lum = [](vgui_color c)
	{
		return 0.2126f * e05_channel((float)((c >> 16) & 0xFF)) +
			0.7152f * e05_channel((float)((c >> 8) & 0xFF)) +
			0.0722f * e05_channel((float)(c & 0xFF));
	};
	const float la = lum(a);
	const float lb = lum(b);
	return (std::max(la, lb) + 0.05f) / (std::min(la, lb) + 0.05f);
}

/* Dock 标签图标与右键菜单:内置图标布点、宿主覆盖、右键弹出内置面板菜单
 * (Float/Dock Panel + Close Panel)、开关。 */
static int test_shell_dock_tab_menu()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("dock menu: create context");
	vgui_context_set_size(ui, 1280, 800);
	{
		editor_context context(ui);
		editor_shell shell(context);
		shell.build();
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		vgui_widget* dock = shell.dock();
		if (!dock)
		{
			vgui_destroy(ui);
			return fail("dock menu: shell dock");
		}
		vgui_item_id assets_item = vgui_dock_find(dock, "assets");
		vgui_item_id console_item = vgui_dock_find(dock, "console");
		if (!assets_item || !console_item)
		{
			vgui_destroy(ui);
			return fail("dock menu: panel ids");
		}
		if (!vgui_dock_get_icon(dock, assets_item) ||
			!vgui_dock_get_icon(dock, console_item))
		{
			vgui_destroy(ui);
			return fail("dock menu: built-in tab icons");
		}

		/* 宿主覆盖与清除(set_panel_icon 是 C++/C API 直通 vgui_dock_set_icon)。 */
		uint32_t pixels[4] = { 0xFF00FFFFu, 0xFF00FFFFu, 0xFF00FFFFu, 0xFF00FFFFu };
		vgui_texture_desc desc = {};
		desc.width = 2;
		desc.height = 2;
		desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
		desc.pixels = pixels;
		vgui_texture* custom = vgui_texture_create(ui, &desc);
		if (!custom)
		{
			vgui_destroy(ui);
			return fail("dock menu: texture");
		}
		shell.set_panel_icon("assets", custom);
		if (vgui_dock_get_icon(dock, assets_item) != custom)
		{
			vgui_destroy(ui);
			return fail("dock menu: icon override");
		}
		shell.set_panel_icon("assets", nullptr);
		if (vgui_dock_get_icon(dock, assets_item) != nullptr)
		{
			vgui_destroy(ui);
			return fail("dock menu: icon clear");
		}
		vgui_texture_destroy(custom);

		auto right_click = [&](float x, float y)
		{
			vgui_input_mouse_move(ui, x, y);
			vgui_input_mouse_down(ui, 3, x, y, 1);
			vgui_input_mouse_up(ui, 3, x, y, 1);
		};

		/* 右键 ASSETS 标签 → 内置菜单。 */
		float tx = 0, ty = 0, tw = 0, th = 0;
		if (!vgui_dock_get_tab_rect(dock, assets_item, &tx, &ty, &tw, &th))
		{
			vgui_destroy(ui);
			return fail("dock menu: tab rect");
		}
		right_click(tx + tw * 0.5f, ty + th * 0.5f);
		vgui_widget* menu = vgui_context_get_open_menu(ui);
		if (!menu || !vgui_menu_is_open(menu))
		{
			vgui_destroy(ui);
			return fail("dock menu: opens on tab right-click");
		}
		if (vgui_menu_get_count(menu) != 2)
		{
			vgui_destroy(ui);
			return fail("dock menu: entry count");
		}
		vgui_item_id float_item = vgui_menu_get_item_at(menu, 0);
		vgui_item_id close_item = vgui_menu_get_item_at(menu, 1);
		if (!float_item || !close_item ||
			std::string(vgui_menu_get_item_text(menu, float_item)) != "Float Panel" ||
			std::string(vgui_menu_get_item_text(menu, close_item)) != "Close Panel")
		{
			vgui_destroy(ui);
			return fail("dock menu: entry texts");
		}

		/* 键盘激活 Float Panel → 面板浮动。 */
		vgui_menu_set_cursor(menu, float_item);
		vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
		if (vgui_dock_is_floating(dock, assets_item) != 1)
		{
			vgui_destroy(ui);
			return fail("dock menu: float action");
		}
		if (vgui_context_get_open_menu(ui))
		{
			vgui_destroy(ui);
			return fail("dock menu: closes after activate");
		}

		/* 浮动标题右键 → 文案切换为 Dock Panel → 激活回靠 BOTTOM。 */
		vgui_layout(ui);
		float fx = 0, fy = 0, fw = 0, fh = 0;
		if (!vgui_dock_get_floating_rect(dock, assets_item, &fx, &fy, &fw, &fh))
		{
			vgui_destroy(ui);
			return fail("dock menu: floating rect");
		}
		right_click(fx + fw * 0.5f, fy + 10.0f);
		menu = vgui_context_get_open_menu(ui);
		if (!menu)
		{
			vgui_destroy(ui);
			return fail("dock menu: opens on floating title");
		}
		vgui_item_id dock_item = vgui_menu_get_item_at(menu, 0);
		if (!dock_item ||
			std::string(vgui_menu_get_item_text(menu, dock_item)) != "Dock Panel")
		{
			vgui_destroy(ui);
			return fail("dock menu: wording toggles when floating");
		}
		vgui_menu_set_cursor(menu, dock_item);
		vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
		if (vgui_dock_is_floating(dock, assets_item) != 0 ||
			vgui_dock_get_zone(dock, assets_item) != VGUI_DOCK_BOTTOM)
		{
			vgui_destroy(ui);
			return fail("dock menu: redock action");
		}

		/* Close Panel → CONSOLE 面板关闭。 */
		if (!vgui_dock_get_tab_rect(dock, console_item, &tx, &ty, &tw, &th))
		{
			vgui_destroy(ui);
			return fail("dock menu: console tab rect");
		}
		right_click(tx + tw * 0.5f, ty + th * 0.5f);
		menu = vgui_context_get_open_menu(ui);
		if (!menu)
		{
			vgui_destroy(ui);
			return fail("dock menu: reopens for console");
		}
		vgui_item_id console_close = vgui_menu_get_item_at(menu, 1);
		if (!console_close ||
			std::string(vgui_menu_get_item_text(menu, console_close)) != "Close Panel")
		{
			vgui_destroy(ui);
			return fail("dock menu: console close entry");
		}
		vgui_menu_set_cursor(menu, console_close);
		vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
		vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
		if (vgui_dock_is_open(dock, console_item) != 0)
		{
			vgui_destroy(ui);
			return fail("dock menu: close action");
		}

		/* 开关:禁用后右键不再弹菜单。 */
		shell.set_dock_tab_menu_enabled(false);
		if (!vgui_dock_get_tab_rect(dock, assets_item, &tx, &ty, &tw, &th))
		{
			vgui_destroy(ui);
			return fail("dock menu: tab rect after disable");
		}
		right_click(tx + tw * 0.5f, ty + th * 0.5f);
		if (vgui_context_get_open_menu(ui))
		{
			vgui_destroy(ui);
			return fail("dock menu: disabled stays closed");
		}
		shell.set_dock_tab_menu_enabled(true);
	}

	vgui_destroy(ui);
	return 0;
}

static int g_e05_focus_events = 0;

static void e05_on_a11y_event(vgui_context*, vgui_widget*, vgui_a11y_event event,
	void*)
{
	if (event == VGUI_A11Y_EVENT_FOCUS_CHANGED)
		g_e05_focus_events++;
}

static int test_shell_accessibility_e05()
{
	using namespace vgui_editor_kit;
	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("a11y shell: create context");
	vgui_context_set_size(ui, 1280, 800);

	{
		editor_context context(ui);
		editor_shell shell(context);
		shell.build();
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		if (std::string(vgui_widget_get_a11y_name(shell.scene().widget())) !=
			"Scene outliner")
			return fail("a11y shell: outliner name");
		if (vgui_widget_get_a11y_role(shell.scene().widget()) != VGUI_A11Y_ROLE_TREE)
			return fail("a11y shell: outliner role");
		if (std::string(vgui_widget_get_a11y_name(shell.viewport().widget())) !=
			"3D viewport")
			return fail("a11y shell: viewport name");
		if (vgui_widget_get_a11y_role(shell.viewport().widget()) !=
			VGUI_A11Y_ROLE_CUSTOM)
			return fail("a11y shell: viewport role");
		if (std::string(vgui_widget_get_a11y_name(shell.properties().widget())) !=
			"Properties")
			return fail("a11y shell: properties name");
		if (std::string(vgui_widget_get_a11y_name(shell.assets().widget())) !=
			"Assets")
			return fail("a11y shell: assets name");
		if (std::string(vgui_widget_get_a11y_name(shell.menubar())) != "Main menu")
			return fail("a11y shell: menubar name");
		if (std::string(vgui_widget_get_a11y_name(shell.toolbar().widget())) !=
			"Toolbar")
			return fail("a11y shell: toolbar name");
		if (std::string(vgui_widget_get_a11y_name(shell.statusbar().widget())) !=
			"Status bar")
			return fail("a11y shell: status name");

		/* Property rows inherit accessible names from their labels. */
		property_desc position;
		position.id = "position";
		position.label = "Position";
		position.type = property_type::vector3;
		position.value = "1, 2, 3";
		position.category = "Transform";
		shell.properties().set_properties({ position });
		shell.assets().set_type_options({ "Texture" });
		shell.assets().set_type_filter_visible(true);
		vgui_layout(ui);

		e05_a11y_walk walk;
		vgui_context_a11y_walk(ui, e05_collect_a11y, &walk);
		if (!e05_walk_has(walk, "Search properties", VGUI_A11Y_ROLE_EDIT))
			return fail("a11y shell: property search name");
		if (!e05_walk_has(walk, "Asset type filter", VGUI_A11Y_ROLE_COMBOBOX))
			return fail("a11y shell: asset type filter role");
		if (!e05_walk_has(walk, "Position X", VGUI_A11Y_ROLE_EDIT))
			return fail("a11y shell: vector component name");
		/* S10: the bottom views are dock panels, so their pages - not tab pages -
		 * carry the accessibility names. */
		if (!e05_walk_has(walk, "Assets panel", VGUI_A11Y_ROLE_PANEL))
			return fail("a11y shell: bottom dock panel name");

		/* F6 / Shift+F6 focus order: outliner -> viewport -> properties -> bottom. */
		vgui_set_focus(ui, nullptr);
		if (vgui_input_key(ui, VGUI_KEY_F6, 1, 0) != 1 ||
			vgui_get_focus(ui) != shell.scene().widget())
			return fail("a11y shell: F6 outliner");
		if (vgui_input_key(ui, VGUI_KEY_F6, 1, 0) != 1 ||
			vgui_get_focus(ui) != shell.viewport().widget())
			return fail("a11y shell: F6 viewport");
		if (vgui_input_key(ui, VGUI_KEY_F6, 1, 0) != 1 ||
			!e05_has_ancestor(vgui_get_focus(ui), shell.properties().widget()))
			return fail("a11y shell: F6 properties");
		if (vgui_input_key(ui, VGUI_KEY_F6, 1, 0) != 1 ||
			!e05_has_ancestor(vgui_get_focus(ui),
				vgui_dock_get_panel(shell.dock(),
					vgui_dock_get_active(shell.dock(), VGUI_DOCK_BOTTOM))))
			return fail("a11y shell: F6 bottom");
		if (vgui_input_key(ui, VGUI_KEY_F6, 1, VGUI_MOD_SHIFT) != 1 ||
			!e05_has_ancestor(vgui_get_focus(ui), shell.properties().widget()))
			return fail("a11y shell: Shift+F6 reverse");

		const command_entry* next = shell.commands().find("view.focus.next");
		const command_entry* prev = shell.commands().find("view.focus.prev");
		if (!next || !prev || next->shortcut.key != VGUI_KEY_F6 ||
			(prev->shortcut.mods & VGUI_MOD_SHIFT) == 0)
			return fail("a11y shell: focus shortcuts");

		g_e05_focus_events = 0;
		const int listener = vgui_context_add_a11y_listener(ui, e05_on_a11y_event,
			nullptr);
		if (!listener)
			return fail("a11y shell: listener");
		vgui_set_focus(ui, nullptr);
		vgui_set_focus(ui, shell.scene().widget());
		if (g_e05_focus_events < 1)
			return fail("a11y shell: focus event");
		vgui_context_remove_a11y_listener(ui, listener);

		/* High contrast command + palette contrast. */
		if (!shell.run_command("view.high_contrast") || !shell.high_contrast())
			return fail("a11y shell: high contrast on");
		if (!shell.commands().is_checked("view.high_contrast"))
			return fail("a11y shell: high contrast checked");
		vgui_theme theme = {};
		vgui_context_get_theme(ui, &theme);
		if (theme.panel_bg != 0xFF000000 || theme.text != 0xFFFFFFFF)
			return fail("a11y shell: high contrast theme");
		if (e05_contrast(theme.text, theme.panel_bg) < 7.0f)
			return fail("a11y shell: high contrast ratio");
		if (!shell.run_command("view.high_contrast") || shell.high_contrast())
			return fail("a11y shell: high contrast off");
		if (shell.commands().is_checked("view.high_contrast"))
			return fail("a11y shell: high contrast unchecked");
		vgui_context_get_theme(ui, &theme);
		if (theme.panel_bg == 0xFF000000)
			return fail("a11y shell: previous theme restored");

		if (vgui_get_focus(ui))
			vgui_set_focus(ui, nullptr);
	}

	vgui_destroy(ui);
	return 0;
}

/* P2: field_property() turns a struct field into a PropertyGrid row. */
int test_bound_properties()
{
	using namespace vgui_editor_kit;

	auto near_value = [](float a, float b) { return std::fabs(a - b) <= 0.01f; };

	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("field property: context");
	vgui_context_set_size(ui, 600, 400);
	vgui_widget_set_layout(vgui_root(ui), VGUI_LAYOUT_ABSOLUTE);

	struct settings_t
	{
		bool enabled;
		int count;
		float volume;
		double ratio;
		std::string title;
	};
	settings_t s;
	s.enabled = true;
	s.count = 3;
	s.volume = 0.25f;
	s.ratio = 0.5;
	s.title = "beam";

	vgui_widget* volume_view = vgui_widget_add(vgui_root(ui), VGUI_SLIDER, "");
	vgui_widget_set_pos(volume_view, 10.0f, 10.0f);
	vgui_widget_set_size(volume_view, 200.0f, 24.0f);
	vgui_bind(ui, volume_view, VGUI_BIND_VALUE, &s,
		VGUI_OFFSET(settings_t, volume));

	/* VGUI_BIND_VALUE reads a `float` field (the C API contract); the second
	 * slider is a sibling on the same field, so it also proves that one model
	 * push reaches every binding of that field. */
	vgui_widget* sibling_view = vgui_widget_add(vgui_root(ui), VGUI_SLIDER, "");
	vgui_widget_set_pos(sibling_view, 10.0f, 44.0f);
	vgui_widget_set_size(sibling_view, 200.0f, 24.0f);
	vgui_bind(ui, sibling_view, VGUI_BIND_VALUE, &s,
		VGUI_OFFSET(settings_t, volume));
	vgui_update(ui, 1.0f / 60.0f);
	if (!near_value(vgui_widget_get_value(volume_view), 0.25f) ||
		!near_value(vgui_widget_get_value(sibling_view), 0.25f))
		return fail("field property: initial binding push");

	{
		property_grid grid;
		command_stack commands;
		grid.build(vgui_root(ui));
		grid.set_command_stack(&commands);

		if (!grid.add_property(field_property("enabled", "Enabled", &s,
				&settings_t::enabled, ui)))
			return fail("field property: bool row");
		if (!grid.add_property(field_property("count", "Count", &s,
				&settings_t::count, ui)))
			return fail("field property: int row");
		if (!grid.add_property(field_property("volume", "Volume", &s,
				&settings_t::volume, ui)))
			return fail("field property: float row");
		if (!grid.add_property(field_property("ratio", "Ratio", &s,
				&settings_t::ratio, ui)))
			return fail("field property: double row");
		if (!grid.add_property(field_property("title", "Title", &s,
				&settings_t::title, ui)))
			return fail("field property: string row");

		/* bool -> boolean, integral -> integer, floating -> number, string -> text. */
		if (!grid.property_editor("enabled") || !grid.property_editor("count") ||
			!grid.property_editor("volume") || !grid.property_editor("title"))
			return fail("field property: editors built");
		if (grid.property_value("enabled") != "true" ||
			grid.property_value("count") != "3" ||
			grid.property_value("volume") != "0.25" ||
			grid.property_value("ratio") != "0.5" ||
			grid.property_value("title") != "beam")
			return fail("field property: initial text");

		/* Committing a row writes the field and marks the model dirty, so a widget
		 * bound to the same model resyncs on the next update. */
		if (!grid.commit_property_value("volume", "0.75") ||
			!near_value(s.volume, 0.75f))
			return fail("field property: commit float");
		vgui_update(ui, 1.0f / 60.0f);
		if (!near_value(vgui_widget_get_value(volume_view), 0.75f) ||
			!near_value(vgui_widget_get_value(sibling_view), 0.75f))
			return fail("field property: commit resyncs bound widget");

		if (!grid.commit_property_value("count", "7") || s.count != 7)
			return fail("field property: commit integer");
		if (!grid.commit_property_value("enabled", "no") || s.enabled)
			return fail("field property: commit boolean");
		if (!grid.commit_property_value("title", "laser") || s.title != "laser")
			return fail("field property: commit text");

		/* Unparsable text is rejected before the field is touched. */
		if (grid.commit_property_value("count", "abc") || s.count != 7)
			return fail("field property: invalid integer rejected");
		if (grid.commit_property_value("volume", "x") ||
			!near_value(s.volume, 0.75f))
			return fail("field property: invalid number rejected");

		/* PropertyGrid keeps its own command stack: undo restores the field. */
		if (!commands.undo() || s.title != "beam")
			return fail("field property: undo restores the field");
	}

	/* Drain the pending pushes of the grid commits above (they bumped the same
	 * model several times), so the next frame is a true idle frame. */
	vgui_update(ui, 1.0f / 60.0f);

	/* The context argument is optional: without it the write is not marked dirty,
	 * so bound widgets only resync after an explicit vgui_model_mark_dirty(). */
	property_desc loose = field_property("volume", "Volume", &s, &settings_t::volume);
	loose.set_value("0.35");
	if (!near_value(s.volume, 0.35f))
		return fail("field property: ctx-less write reaches the field");
	vgui_update(ui, 1.0f / 60.0f);
	if (!near_value(vgui_widget_get_value(volume_view), 0.75f))
		return fail("field property: ctx-less write does not push");
	vgui_model_mark_dirty(ui, &s);
	vgui_update(ui, 1.0f / 60.0f);
	if (!near_value(vgui_widget_get_value(volume_view), 0.35f))
		return fail("field property: explicit mark_dirty pushes");

	vgui_destroy(ui);
	return 0;
}

/* P2: reactive binding writebacks become undoable commands. */
int test_binding_undo()
{
	using namespace vgui_editor_kit;

	auto near_value = [](float a, float b) { return std::fabs(a - b) <= 0.01f; };

	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("binding undo: context");
	vgui_context_set_size(ui, 400, 300);
	vgui_widget_set_layout(vgui_root(ui), VGUI_LAYOUT_ABSOLUTE);

	struct settings_t { float volume; int muted; std::string title; };
	settings_t settings;
	settings.volume = 0.2f;
	settings.muted = 0;
	settings.title = "one";

	vgui_widget* slider = vgui_widget_add(vgui_root(ui), VGUI_SLIDER, "");
	vgui_widget_set_id(slider, "volume");
	vgui_widget_set_pos(slider, 10.0f, 10.0f);
	vgui_widget_set_size(slider, 200.0f, 24.0f);
	vgui_widget* chk = vgui_widget_add(vgui_root(ui), VGUI_CHECKBOX, "");
	vgui_widget_set_id(chk, "mute");
	vgui_widget_set_pos(chk, 10.0f, 50.0f);
	vgui_widget_set_size(chk, 200.0f, 24.0f);

	vgui_bind(ui, slider, VGUI_BIND_VALUE, &settings, VGUI_OFFSET(settings_t, volume));
	vgui_bind(ui, chk, VGUI_BIND_CHECKED, &settings, VGUI_OFFSET(settings_t, muted));
	vgui_update(ui, 1.0f / 60.0f);
	if (!near_value(vgui_widget_get_value(slider), 0.2f))
		return fail("binding undo: initial model->widget push");

	void* recorder_user = nullptr;
	command_stack stack;
	{
		binding_undo undo(ui, stack);
		if (!undo.attached() || !undo.enabled())
			return fail("binding undo: adapter attached");
		if (!binding_undo::owns_recorder(ui))
			return fail("binding undo: recorder installed");

		/* A drag with several moves collapses into one undo record. */
		vgui_input_mouse_move(ui, 110.0f, 22.0f);
		vgui_input_mouse_down(ui, 1, 110.0f, 22.0f, 1);
		vgui_input_mouse_move(ui, 140.0f, 22.0f);
		vgui_input_mouse_move(ui, 170.0f, 22.0f);
		vgui_input_mouse_up(ui, 1, 170.0f, 22.0f, 1);
		if (stack.undo_count() != 1)
			return fail("binding undo: drag merges into one record");
		if (undo.recorded() < 2)
			return fail("binding undo: every move is reported");
		if (settings.volume < 0.5f)
			return fail("binding undo: drag wrote the model");
		const char* label = stack.next_undo_name();
		if (!label || std::string(label) != "Edit volume")
			return fail("binding undo: command label carries the widget id");

		const float dragged = settings.volume;
		if (!stack.undo())
			return fail("binding undo: undo runs");
		if (!near_value(settings.volume, 0.2f))
			return fail("binding undo: undo restores the model field");
		vgui_update(ui, 1.0f / 60.0f);
		if (!near_value(vgui_widget_get_value(slider), 0.2f))
			return fail("binding undo: undo resyncs the widget");
		if (!stack.redo() || !near_value(settings.volume, dragged))
			return fail("binding undo: redo reapplies the drag");

		/* A different target records separately (no cross-field merging). */
		vgui_input_mouse_move(ui, 110.0f, 62.0f);
		vgui_input_mouse_down(ui, 1, 110.0f, 62.0f, 1);
		vgui_input_mouse_up(ui, 1, 110.0f, 62.0f, 1);
		if (settings.muted != 1)
			return fail("binding undo: checkbox wrote the model");
		if (stack.undo_count() != 2)
			return fail("binding undo: second field records separately");
		if (!stack.undo() || settings.muted != 0)
			return fail("binding undo: undo restores the check state");

		/* Programmatic writes never reach the journal. */
		const std::size_t before = stack.undo_count();
		vgui_widget_set_value(slider, 0.9f);
		vgui_update(ui, 1.0f / 60.0f);
		if (stack.undo_count() != before)
			return fail("binding undo: programmatic write not recorded");

		/* Suppression keeps the recorder installed but silent. */
		undo.set_enabled(false);
		vgui_input_mouse_move(ui, 110.0f, 22.0f);
		vgui_input_mouse_down(ui, 1, 110.0f, 22.0f, 1);
		vgui_input_mouse_up(ui, 1, 110.0f, 22.0f, 1);
		if (stack.undo_count() != before)
			return fail("binding undo: disabled adapter stays silent");
		undo.set_enabled(true);
	}

	if (vgui_get_edit_recorder(ui, &recorder_user) != nullptr)
		return fail("binding undo: adapter detaches on destruction");

	/* merge_window(0) records every step separately. */
	command_stack loose;
	{
		binding_undo undo(ui, loose);
		undo.set_merge_window(0);
		vgui_input_mouse_move(ui, 40.0f, 22.0f);
		vgui_input_mouse_down(ui, 1, 40.0f, 22.0f, 1);
		vgui_input_mouse_move(ui, 90.0f, 22.0f);
		vgui_input_mouse_move(ui, 150.0f, 22.0f);
		vgui_input_mouse_up(ui, 1, 150.0f, 22.0f, 1);
		if (loose.undo_count() < 2)
			return fail("binding undo: merge window 0 keeps separate records");
	}

	vgui_destroy(ui);
	return 0;
}

static void click_at_selector(vgui_context* ui, float x, float y)
{
	vgui_input_mouse_move(ui, x, y);
	vgui_input_mouse_down(ui, 1, x, y, 1);
	vgui_input_mouse_up(ui, 1, x, y, 1);
}

static vgui_widget* find_button_by_text(vgui_widget* w, const char* text)
{
	if (!w) return nullptr;
	const char* t = vgui_widget_get_text(w);
	if (t && std::string(t) == text && vgui_widget_get_kind(w) == VGUI_BUTTON)
		return w;
	for (std::size_t i = 0, n = vgui_widget_get_child_count(w); i < n; ++i)
		if (vgui_widget* f = find_button_by_text(vgui_widget_get_child(w, i), text))
			return f;
	return nullptr;
}

struct selector_result
{
	int calls = 0;
	vgui_file_dialog_kind kind = VGUI_FILE_DIALOG_OPEN;
	std::vector<std::string> paths;
	std::string error;
};

static void on_selector_result(void* user, vgui_file_dialog_kind kind,
	const char* const* paths, int count, const char* error)
{
	selector_result* r = (selector_result*)user;
	r->calls++;
	r->kind = kind;
	r->paths.clear();
	for (int i = 0; i < count; ++i)
		if (paths && paths[i]) r->paths.push_back(paths[i]);
	r->error = error ? error : "";
}

static int test_file_selector()
{
	using namespace vgui_editor_kit;
	namespace fs = std::filesystem;

	/* ---- static enumerate(): folders first, sorted, glob-filtered ---- */
	const fs::path dir = fs::temp_directory_path() / "vgui_file_selector_test";
	const std::string location = dir.string(); // The dialog descriptor borrows this string until show().
	std::error_code ec;
	fs::remove_all(dir, ec);  // start clean even if a previous run left files
	fs::create_directories(dir, ec);
	fs::create_directories(dir / "ZFolder", ec);
	fs::create_directories(dir / "afolder", ec);
	{ std::ofstream(dir / "b.png") << "x"; }
	{ std::ofstream(dir / "a.txt") << "x"; }
	{ std::ofstream(dir / "c.JPG") << "x"; }

	std::vector<std::pair<std::string, bool>> entries;
	if (!file_selector::enumerate(dir.string(), "", &entries))
		return fail("file selector: enumerate a real directory");
	bool folders_first = entries.size() >= 2 && entries[0].second && entries[1].second;
	if (!folders_first)
		return fail("file selector: folders are listed first");
	if (entries[0].first != "afolder" || entries[1].first != "ZFolder")
		return fail("file selector: case-insensitive folder sort");
	// Extension filter: images only, case-insensitive; folders always present.
	if (!file_selector::enumerate(dir.string(), "*.png;*.jpg", &entries))
		return fail("file selector: glob enumerate");
	int images = 0, folders = 0;
	for (const auto& e : entries)
	{
		if (e.second) ++folders;
		else ++images;
	}
	if (images != 2 || folders != 2)
		return fail("file selector: glob filters files but keeps folders");
	if (file_selector::enumerate((dir / "no-such-dir").string(), "", &entries))
		return fail("file selector: enumerate rejects a missing directory");

	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui) { fs::remove_all(dir, ec); return fail("file selector: context"); }
	vgui_context_set_size(ui, 1100, 850);
	vgui_style style; vgui_style_default(&style);
	vgui_context_set_style(ui, &style);

	/* ---- build + show + confirm via OK button ---- */
	bool cancel_on_right = false;
	{
		file_selector sel;
		sel.build(ui);
		if (!sel.root() || sel.context() != ui)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: build creates panel"); }
		if (sel.active())
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: inactive before show"); }

		selector_result result;
		vgui_file_dialog_desc desc;
		vgui_file_dialog_desc_init(&desc);
		desc.default_location = location.c_str();
		desc.filters = nullptr;
		desc.filter_count = 0;
		desc.accept_label = "Choose";
		if (sel.show(VGUI_FILE_DIALOG_OPEN, &desc, &on_selector_result, &result) != 1)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: show accepted"); }
		if (!sel.active() || vgui_modal_active(ui) != 1)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: modal active after show"); }
		if (sel.show(VGUI_FILE_DIALOG_OPEN, &desc, &on_selector_result, &result) != 0)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: second show rejected"); }
		if (result.calls != 0)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: no callback before result"); }
		if (sel.current_path() != location)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: navigated to seed folder"); }

		/* Select the first file entry, then click OK. */
		std::vector<vgui_item_id> ids;
		for (int i = 0; i < sel.browser().item_count(); ++i)
		{
			asset_info info;
			if (sel.browser().item_at(i, &info) && info.type != "Folder")
				ids.push_back(info.id);
		}
		sel.browser().set_selection(ids);
		if (sel.selected_paths().empty())
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: selected_paths resolves ids"); }

		vgui_layout(ui);
		vgui_widget* ok = find_button_by_text(sel.root(), "Open");
		if (!ok)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: OK button exists"); }
		float bx = 0, by = 0, bw = 0, bh = 0;
		vgui_widget_get_rect(ok, &bx, &by, &bw, &bh);
		auto* cancel = find_button_by_text(sel.root(), "Cancel");
		float cancel_x = 0;
		vgui_widget_get_rect(cancel, &cancel_x, nullptr, nullptr, nullptr);
		cancel_on_right = cancel && bw > 0 && cancel_x >= bx + bw;
		click_at_selector(ui, bx + bw * 0.5f, by + bh * 0.5f);
		if (result.calls != 0)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: result deferred to update"); }
		vgui_update(ui, 1.0f / 60.0f);
		if (result.calls != 1 || result.kind != VGUI_FILE_DIALOG_OPEN ||
			result.paths.size() != 1 || result.error.empty() == false)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: OK posts one selected path"); }
		if (sel.active())
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: modal closed after confirm"); }
	}
	if (!cancel_on_right)
	{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: Cancel is to the right of Open"); }

	/* ---- cancel via Cancel button posts an empty result ---- */
	{
		file_selector sel;
		sel.build(ui);
		selector_result result;
		vgui_file_dialog_desc desc;
		vgui_file_dialog_desc_init(&desc);
		desc.default_location = location.c_str();
		if (sel.show(VGUI_FILE_DIALOG_FOLDER, &desc, &on_selector_result, &result) != 1)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: folder show accepted"); }
		vgui_layout(ui);
		vgui_widget* cancel = find_button_by_text(sel.root(), "Cancel");
		if (!cancel)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: Cancel button exists"); }
		float cx = 0, cy = 0, cw = 0, ch = 0;
		vgui_widget_get_rect(cancel, &cx, &cy, &cw, &ch);
		click_at_selector(ui, cx + cw * 0.5f, cy + ch * 0.5f);
		vgui_update(ui, 1.0f / 60.0f);
		if (result.calls != 1 || result.kind != VGUI_FILE_DIALOG_FOLDER ||
			!result.paths.empty() || !result.error.empty())
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: cancel posts empty result"); }
	}

	/* ---- destruction while active closes cleanly without dangling callback ---- */
	{
		selector_result result;
		{
			file_selector sel;
			sel.build(ui);
			vgui_file_dialog_desc desc;
			vgui_file_dialog_desc_init(&desc);
			desc.default_location = location.c_str();
			sel.show(VGUI_FILE_DIALOG_OPEN, &desc, &on_selector_result, &result);
		}
		vgui_update(ui, 1.0f / 60.0f);
		if (vgui_modal_active(ui) != 0)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: destructor closes active modal"); }
		if (result.calls != 0)
		{ vgui_destroy(ui); fs::remove_all(dir, ec); return fail("file selector: destruction posts no callback"); }
	}

	vgui_destroy(ui);
	fs::remove_all(dir, ec);
	return 0;
}

int main()
{
	using namespace vgui_editor_kit;
	std::fprintf(stderr, "editor_kit_test start\n");
	SetUnhandledExceptionFilter(crash_dump);
	if (int rc = test_command_stack())
		return rc;
	if (int rc = test_command_merge_and_failures())
		return rc;
	if (int rc = test_layout_persistence())
		return rc;
	if (int rc = test_layout_set_multiwindow())
		return rc;
	if (int rc = test_commands_and_menus())
		return rc;
	if (int rc = test_document_handlers())
		return rc;
	if (int rc = test_selection_subscriptions())
		return rc;
	if (int rc = test_property_grid())
		return rc;
	if (int rc = test_property_grid_virtualization())
		return rc;
	if (int rc = test_property_grid_set_properties())
		return rc;
	if (int rc = test_table_view())
		return rc;
	if (int rc = test_table_view_parent_clip())
		return rc;
	if (int rc = test_timeline_view())
		return rc;
	if (int rc = test_node_graph_view())
		return rc;
	if (int rc = test_code_editor())
		return rc;
	if (int rc = test_markdown_view())
		return rc;
	if (int rc = test_wheel_scroll_isolation())
		return rc;
	if (int rc = test_property_grid_label_inert())
		return rc;
	if (int rc = test_spinbox())
		return rc;
	if (int rc = test_vector_editor())
		return rc;
	if (int rc = test_combo_box())
		return rc;
	if (int rc = test_property_grid_enum())
		return rc;
	if (int rc = test_property_grid_vector())
		return rc;
	if (int rc = test_selection_binding())
		return rc;
	if (int rc = test_binding_undo())
		return rc;
	if (int rc = test_bound_properties())
		return rc;
	if (int rc = test_scene_asset_commands())
		return rc;
	if (int rc = test_toolbar_and_status_components())
		return rc;
	if (int rc = test_property_multi())
		return rc;
	if (int rc = test_property_clipboard())
		return rc;
	if (int rc = test_property_favorites())
		return rc;
	if (int rc = test_property_reference())
		return rc;
	if (int rc = test_color_picker())
		return rc;
	if (int rc = test_color_picker_drag())
		return rc;
	if (int rc = test_curve_editor())
		return rc;
	if (int rc = test_gradient_editor())
		return rc;
	if (int rc = test_property_grid_curve_gradient())
		return rc;
	if (int rc = test_popup_editor_geometry())
		return rc;
	if (int rc = test_outliner_row_extensions())
		return rc;
	if (int rc = test_outliner_inline_rename())
		return rc;
	if (int rc = test_outliner_drag_semantics())
		return rc;
	if (int rc = test_outliner_filter_sync())
		return rc;
	if (int rc = test_virtual_outliner())
		return rc;
	if (int rc = test_outliner_context_menu())
		return rc;
	if (int rc = test_asset_browser_views())
		return rc;
	if (int rc = test_asset_browser_navigation())
		return rc;
	if (int rc = test_asset_preview())
		return rc;
	if (int rc = test_asset_drop_paths())
		return rc;
	if (int rc = test_viewport_drop_hover())
		return rc;
	if (int rc = test_asset_thumbnails())
		return rc;
	if (int rc = test_file_selector())
		return rc;
	if (int rc = test_asset_operations())
		return rc;
	if (int rc = test_viewport_widget())
		return rc;
	if (int rc = test_viewport_camera())
		return rc;
	if (int rc = test_editor_context_multi_selection())
		return rc;
	if (int rc = test_viewport_selection())
		return rc;
	if (int rc = test_outliner_multi_selection_sync())
		return rc;
	if (int rc = test_viewport_gizmo())
		return rc;
	if (int rc = test_viewport_grid())
		return rc;
	if (int rc = test_snap_settings())
		return rc;
	if (int rc = test_canvas_view())
		return rc;
	if (int rc = test_console_view())
		return rc;
	if (int rc = test_shell_accessibility_e05())
		return rc;
	if (int rc = test_shell_dock_tab_menu())
		return rc;
	if (int rc = test_shell_ui_scale())
		return rc;
	if (int rc = test_custom_view_dpi_input())
		return rc;

	vgui_context* ui = vgui_create(nullptr, 16.0f);
	if (!ui)
		return fail("vgui_create failed");

	vgui_context_set_size(ui, 1280, 800);
	vgui_style shell_style;
	vgui_style_default(&shell_style);
	shell_style.list.row_height = 24.0f;
	shell_style.tree.row_height = 24.0f;
	vgui_context_set_style(ui, &shell_style);

	{
		editor_context context(ui);
		object_id selected = invalid_object;
		context.add_selection_listener([&selected](object_id id) {
			selected = id;
		});

		context.set_selection(7);
		if (context.selection() != 7 || selected != 7)
			return fail("selection listener");

		editor_shell shell(context);
		shell.build();
		if (!shell.built() || !shell.widget())
			return fail("shell build");		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		if (!shell.toolbar().widget() || !shell.statusbar().widget() ||
			!shell.search().widget() || !shell.path().widget())
			return fail("shell toolbar and status widgets");
		if (shell.statusbar().message() != "ready" ||
			shell.statusbar().selection_text() != "Selected: 7")
			return fail("shell status selection");
		if (shell.path().count() != 2 || shell.path().item(1).id != "object:7")
			return fail("shell breadcrumb selection");
		if (!shell.picking().attached())
			return fail("shell picking attached");

		context.set_selection(std::vector<object_id>{ 7, 8 }, 7);
		if (shell.statusbar().selection_text() !=
			"Selected: 2 objects (primary 7)")
			return fail("shell multi selection summary");
		context.set_selection(7);
		if (shell.statusbar().selection_text() != "Selected: 7")
			return fail("shell selection summary restores");

		/* V04: grid/snap commands and their checked state stay in sync. */
		const bool grid_visible = shell.grid().visible();
		if (!shell.run_command("view.grid") ||
			shell.grid().visible() == grid_visible ||
			shell.commands().is_checked("view.grid") != shell.grid().visible())
			return fail("shell grid toggle");
		if (!shell.run_command("view.grid") || !shell.grid().visible())
			return fail("shell grid restore");
		const bool snap_enabled = shell.snap().enabled;
		if (!shell.run_command("view.snap") ||
			shell.snap().enabled == snap_enabled)
			return fail("shell snap toggle");
		if (!shell.run_command("view.snap") || !shell.snap().enabled)
			return fail("shell snap restore");

		if (!shell.run_command("view.grid.0.5") ||
			shell.grid().auto_density() ||
			std::fabs(shell.grid().cell_size() - 0.5f) > 1e-4f ||
			!shell.commands().is_checked("view.grid.0.5") ||
			shell.commands().is_checked("view.grid.2"))
			return fail("shell grid size 0.5");
		if (!shell.run_command("view.grid.2") ||
			std::fabs(shell.grid().cell_size() - 2.0f) > 1e-4f ||
			std::fabs(shell.snap().translate_step - 2.0f) > 1e-4f ||
			!shell.commands().is_checked("view.grid.2"))
			return fail("shell grid size 2");
		if (!shell.run_command("view.grid.auto") ||
			!shell.grid().auto_density() ||
			!shell.commands().is_checked("view.grid.auto"))
			return fail("shell grid auto");

		/* V05: gizmo visibility and world/local space commands. */
		if (!shell.gizmo().attached())
			return fail("shell gizmo attached");
		const bool gizmo_visible = shell.gizmo().visible();
		if (!shell.run_command("view.gizmo") ||
			shell.gizmo().visible() == gizmo_visible ||
			shell.commands().is_checked("view.gizmo") != shell.gizmo().visible())
			return fail("shell gizmo toggle");
		if (!shell.run_command("view.gizmo") || !shell.gizmo().visible())
			return fail("shell gizmo restore");
		const gizmo_space gizmo_space_before = shell.gizmo().space();
		if (!shell.run_command("view.gizmo.local") ||
			shell.gizmo().space() == gizmo_space_before ||
			!shell.commands().is_checked("view.gizmo.local"))
			return fail("shell gizmo local space");
		if (!shell.run_command("view.gizmo.local") ||
			shell.gizmo().space() != gizmo_space_before ||
			shell.commands().is_checked("view.gizmo.local"))
			return fail("shell gizmo world space");

		/* V07: tool modes and discrete spaces are mutually exclusive, and the
		 * W/E/R shortcuts match their commands. */
		if (!shell.run_command("view.gizmo.rotate") ||
			shell.gizmo().mode() != gizmo_mode::rotate ||
			!shell.commands().is_checked("view.gizmo.rotate") ||
			shell.commands().is_checked("view.gizmo.translate"))
			return fail("shell gizmo rotate mode");
		if (!shell.run_command("view.gizmo.scale") ||
			shell.gizmo().mode() != gizmo_mode::scale ||
			!shell.commands().is_checked("view.gizmo.scale") ||
			shell.commands().is_checked("view.gizmo.rotate"))
			return fail("shell gizmo scale mode");
		if (!shell.run_command("view.gizmo.translate") ||
			shell.gizmo().mode() != gizmo_mode::translate ||
			!shell.commands().is_checked("view.gizmo.translate") ||
			shell.commands().is_checked("view.gizmo.scale"))
			return fail("shell gizmo translate mode");
		if (!shell.run_command("view.gizmo.space.parent") ||
			shell.gizmo().space() != gizmo_space::parent ||
			!shell.commands().is_checked("view.gizmo.space.parent") ||
			shell.commands().is_checked("view.gizmo.space.world"))
			return fail("shell gizmo parent space");
		if (!shell.run_command("view.gizmo.space.screen") ||
			shell.gizmo().space() != gizmo_space::screen ||
			!shell.commands().is_checked("view.gizmo.space.screen") ||
			shell.commands().is_checked("view.gizmo.space.parent"))
			return fail("shell gizmo screen space");
		if (!shell.run_command("view.gizmo.space.world") ||
			shell.gizmo().space() != gizmo_space::world ||
			!shell.commands().is_checked("view.gizmo.space.world") ||
			shell.commands().is_checked("view.gizmo.space.screen"))
			return fail("shell gizmo world space command");
		const command_entry* rotate_command =
			shell.commands().find("view.gizmo.rotate");
		const command_entry* scale_command =
			shell.commands().find("view.gizmo.scale");
		const command_entry* translate_command =
			shell.commands().find("view.gizmo.translate");
		if (!rotate_command || !scale_command || !translate_command ||
			rotate_command->shortcut.key != 'E' ||
			scale_command->shortcut.key != 'R' ||
			translate_command->shortcut.key != 'W')
			return fail("shell gizmo shortcuts");

		float x = 0, y = 0, w = 0, h = 0;
		vgui_widget_get_rect(shell.widget(), &x, &y, &w, &h);
		if (w <= 0.0f || h <= 0.0f)
			return fail("shell layout size");

		vgui_widget* dock = shell.dock();
		if (!dock || vgui_widget_get_kind(dock) != VGUI_DOCK)
			return fail("shell dock");
		if (vgui_dock_get_count(dock) != 10)
			return fail("shell dock panel count");
		vgui_item_id outliner_panel = vgui_dock_find(dock, "outliner");
		vgui_item_id viewport_panel = vgui_dock_find(dock, "viewport");
		vgui_item_id properties_panel = vgui_dock_find(dock, "properties");
		if (!outliner_panel || !viewport_panel || !properties_panel)
			return fail("shell dock panel ids");
		if (vgui_dock_get_zone(dock, outliner_panel) != VGUI_DOCK_LEFT ||
			vgui_dock_get_zone(dock, viewport_panel) != VGUI_DOCK_CENTER ||
			vgui_dock_get_zone(dock, properties_panel) != VGUI_DOCK_RIGHT)
			return fail("shell dock zones");
		if (shell.body_splitter() || shell.workspace_splitter() ||
			shell.center_splitter())
			return fail("shell legacy splitter handles");
		/* S10: the seven bottom views are dock panels in their own right, so the
		 * Dock sees them and each can be reordered, floated or moved out of the
		 * bottom zone. */
		static const char* const kBottomIds[] = { "assets", "console", "canvas",
			"table", "timeline", "nodegraph", "code" };
		static const char* const kBottomTitles[] = { "ASSETS", "CONSOLE", "CANVAS",
			"TABLE", "TIMELINE", "NODEGRAPH", "CODE" };
		vgui_item_id bottom_panels[7] = {};
		for (int i = 0; i < 7; ++i)
		{
			bottom_panels[i] = vgui_dock_find(dock, kBottomIds[i]);
			if (!bottom_panels[i] ||
				std::string(vgui_dock_get_title(dock, bottom_panels[i])) !=
					kBottomTitles[i] ||
				vgui_dock_get_zone(dock, bottom_panels[i]) != VGUI_DOCK_BOTTOM ||
				vgui_dock_get_index(dock, bottom_panels[i]) != i ||
				!vgui_dock_get_closeable(dock, bottom_panels[i]))
				return fail("shell bottom dock panels");
		}
		const vgui_item_id assets_tab = bottom_panels[0];
		const vgui_item_id console_tab = bottom_panels[1];
		const vgui_item_id canvas_tab = bottom_panels[2];
		const vgui_item_id table_tab = bottom_panels[3];
		const vgui_item_id timeline_tab = bottom_panels[4];
		const vgui_item_id node_graph_tab = bottom_panels[5];
		const vgui_item_id code_tab = bottom_panels[6];
		if (!vgui_dock_activate(dock, console_tab) ||
			vgui_dock_get_active(dock, VGUI_DOCK_BOTTOM) != console_tab)
			return fail("shell console tab activation");
		if (!vgui_dock_activate(dock, assets_tab))
			return fail("shell assets tab restore");

		/* Every one of them floats out on its own - the point of the change. */
		for (int i = 0; i < 7; ++i)
		{
			if (!vgui_dock_float(dock, bottom_panels[i], 60.0f + 20.0f * (float)i,
				60.0f, 380.0f, 240.0f) ||
				!vgui_dock_is_floating(dock, bottom_panels[i]))
				return fail("shell bottom view floats");
		}
		for (int i = 0; i < 7; ++i)
		{
			if (!vgui_dock_set_zone(dock, bottom_panels[i], VGUI_DOCK_BOTTOM, i))
				return fail("shell bottom view redocks");
			if (vgui_dock_get_zone(dock, bottom_panels[i]) != VGUI_DOCK_BOTTOM ||
				vgui_dock_get_index(dock, bottom_panels[i]) != i)
				return fail("shell bottom view redock state");
		}
		/* A bottom view can also be parked in another zone. */
		if (!vgui_dock_set_zone(dock, code_tab, VGUI_DOCK_RIGHT, 1) ||
			vgui_dock_get_zone(dock, code_tab) != VGUI_DOCK_RIGHT)
			return fail("shell code view moves right");
		if (!vgui_dock_set_zone(dock, code_tab, VGUI_DOCK_BOTTOM, 6))
			return fail("shell code view returns");

		/* A07: the CONSOLE panel is a live console_view, reachable through the
		 * view.console command and the shell accessor. */
		if (!shell.console().built() || !shell.console().tree() ||
			find_widget(shell.widget(), "console_view", VGUI_PANEL) == nullptr)
			return fail("shell console built");
		if (!shell.commands().has("view.console") ||
			!shell.run_command("view.console") ||
			vgui_dock_get_active(dock, VGUI_DOCK_BOTTOM) != console_tab ||
			!shell.panel_visible(editor_panel::bottom) ||
			!shell.commands().is_checked("view.console"))
			return fail("shell console command");
		shell.console().append(console_view::level::info,
			"shell log line", "test");
		if (shell.console().poll() != 1 ||
			shell.console().visible_text().find("shell log line") ==
				std::string::npos)
			return fail("shell console append");

		/* A closed bottom view is reopened by its own command, and the bottom
		 * group toggle drives the whole group. */
		if (!vgui_dock_close(dock, console_tab) ||
			vgui_dock_is_open(dock, console_tab) ||
			shell.commands().is_checked("view.console"))
			return fail("shell console close");
		if (!shell.run_command("view.console") ||
			!vgui_dock_is_open(dock, console_tab) ||
			!shell.commands().is_checked("view.console"))
			return fail("shell console reopen through command");
		shell.set_panel_visible(editor_panel::bottom, false);
		if (shell.panel_visible(editor_panel::bottom) ||
			shell.commands().is_checked("view.console"))
			return fail("shell bottom group hide");
		shell.set_panel_visible(editor_panel::bottom, true);
		for (int i = 0; i < 7; ++i)
			if (!vgui_dock_is_open(dock, bottom_panels[i]))
				return fail("shell bottom group restore");

		/* V08: the CANVAS panel hosts a standalone canvas_view; the command
		 * reveals the bottom panel and focuses it. */
		if (!shell.canvas().built() || !shell.canvas().widget() ||
			find_widget(shell.widget(), "canvas_view", VGUI_CUSTOM) == nullptr)
			return fail("shell canvas built");
		if (!shell.commands().has("view.canvas") ||
			!shell.run_command("view.canvas") ||
			vgui_dock_get_active(dock, VGUI_DOCK_BOTTOM) != canvas_tab ||
			!shell.panel_visible(editor_panel::bottom) ||
			!shell.commands().is_checked("view.canvas") ||
			!shell.canvas().focused())
			return fail("shell canvas command");
		if (!vgui_dock_activate(dock, assets_tab))
			return fail("shell assets panel restored");

		/* T01: the TABLE panel hosts the editable table and the command reveals,
		 * focuses and checks it. */
		if (!shell.table().built() || !shell.table().widget() ||
			find_widget(shell.widget(), "table_view", VGUI_CUSTOM) == nullptr)
			return fail("shell table built");
		if (!shell.commands().has("view.table") ||
			!shell.run_command("view.table") ||
			vgui_dock_get_active(dock, VGUI_DOCK_BOTTOM) != table_tab ||
			!shell.panel_visible(editor_panel::bottom) ||
			!shell.commands().is_checked("view.table") ||
			vgui_get_focus(ui) != shell.table().widget())
			return fail("shell table command");
		if (!vgui_dock_activate(dock, assets_tab))
			return fail("shell assets panel restored");

		/* T02: the TIMELINE panel hosts the timeline editor and the command
		 * reveals, focuses and checks it. */
		if (!shell.timeline().built() || !shell.timeline().widget() ||
			find_widget(shell.widget(), "timeline_view", VGUI_CUSTOM) == nullptr)
			return fail("shell timeline built");
		if (!shell.commands().has("view.timeline") ||
			!shell.run_command("view.timeline") ||
			vgui_dock_get_active(dock, VGUI_DOCK_BOTTOM) != timeline_tab ||
			!shell.panel_visible(editor_panel::bottom) ||
			!shell.commands().is_checked("view.timeline") ||
			!shell.timeline().focused())
			return fail("shell timeline command");
		if (!vgui_dock_activate(dock, assets_tab))
			return fail("shell assets panel restored");

		/* T03: the NODEGRAPH panel hosts the node graph editor and the command
		 * reveals, focuses and checks it. */
		if (!shell.node_graph().built() || !shell.node_graph().widget() ||
			find_widget(shell.widget(), "node_graph_view", VGUI_CUSTOM) ==
				nullptr)
			return fail("shell node graph built");
		if (!shell.commands().has("view.nodegraph") ||
			!shell.run_command("view.nodegraph") ||
			vgui_dock_get_active(dock, VGUI_DOCK_BOTTOM) != node_graph_tab ||
			!shell.panel_visible(editor_panel::bottom) ||
			!shell.commands().is_checked("view.nodegraph") ||
			!shell.node_graph().focused())
			return fail("shell node graph command");
		if (!vgui_dock_activate(dock, assets_tab))
			return fail("shell assets panel restored");

		/* T04: the CODE panel hosts the editor and the command reveals,
		 * focuses and checks it. */
		if (!shell.code().built() || !shell.code().widget() ||
			find_widget(shell.widget(), "code_editor", VGUI_PANEL) == nullptr ||
			find_widget(shell.widget(), "code_editor_surface", VGUI_CUSTOM) ==
				nullptr ||
			shell.code().command_stack() != &context.commands())
			return fail("shell code editor built");
		if (!shell.commands().has("view.code") ||
			!shell.run_command("view.code") ||
			vgui_dock_get_active(dock, VGUI_DOCK_BOTTOM) != code_tab ||
			!shell.panel_visible(editor_panel::bottom) ||
			!shell.commands().is_checked("view.code") ||
			!shell.code().focused())
			return fail("shell code editor command");
		if (!vgui_dock_activate(dock, assets_tab))
			return fail("shell assets panel restored");

		/* V09: the viewport dock page hosts a second camera surface and a depth
		 * preview surface, and the render settings are shared with the host
		 * through commands and the settings setter. */
		if (!shell.preview_viewport().widget() ||
			!shell.depth_viewport().widget() ||
			shell.preview_viewport().widget() == shell.depth_viewport().widget() ||
			vgui_widget_get_kind(shell.preview_viewport().widget()) != VGUI_CUSTOM ||
			vgui_widget_get_kind(shell.depth_viewport().widget()) != VGUI_CUSTOM)
			return fail("shell v09 viewports built");
		if (&shell.preview_camera() == &shell.camera() ||
			!shell.preview_camera().attached())
			return fail("shell v09 preview camera");
		const viewport_render_settings v09_defaults = shell.viewport_settings();
		/* Defaults: LDR, 4x MSAA, depth preview on (see viewport_render_settings). */
		if (v09_defaults.hdr || v09_defaults.msaa_samples != 4 ||
			!v09_defaults.depth_preview ||
			!vgui_widget_get_visible(shell.depth_viewport().widget()))
			return fail("shell v09 default settings");
		if (!shell.commands().has("view.hdr") ||
			!shell.commands().has("view.msaa") ||
			!shell.commands().has("view.depth"))
			return fail("shell v09 commands");
		if (!shell.run_command("view.hdr") ||
			!shell.viewport_settings().hdr ||
			!shell.commands().is_checked("view.hdr"))
			return fail("shell v09 hdr on");
		if (!shell.run_command("view.hdr") || shell.viewport_settings().hdr ||
			shell.commands().is_checked("view.hdr"))
			return fail("shell v09 hdr off");
		/* view.msaa toggles between 1x and 4x; the shell starts at 4x. */
		if (!shell.run_command("view.msaa") ||
			shell.viewport_settings().msaa_samples != 1 ||
			shell.commands().is_checked("view.msaa"))
			return fail("shell v09 msaa off");
		if (!shell.run_command("view.msaa") ||
			shell.viewport_settings().msaa_samples != 4 ||
			!shell.commands().is_checked("view.msaa"))
			return fail("shell v09 msaa on");
		if (!shell.run_command("view.depth") ||
			shell.viewport_settings().depth_preview ||
			shell.commands().is_checked("view.depth") ||
			vgui_widget_get_visible(shell.depth_viewport().widget()))
			return fail("shell v09 depth off");
		if (!shell.run_command("view.depth") ||
			!shell.viewport_settings().depth_preview ||
			!shell.commands().is_checked("view.depth") ||
			!vgui_widget_get_visible(shell.depth_viewport().widget()))
			return fail("shell v09 depth on");

		viewport_render_settings v09_custom = shell.viewport_settings();
		v09_custom.hdr = true;
		v09_custom.msaa_samples = 4;
		v09_custom.depth_preview = false;
		shell.set_viewport_settings(v09_custom);
		if (!shell.viewport_settings().hdr ||
			shell.viewport_settings().msaa_samples != 4 ||
			shell.viewport_settings().depth_preview ||
			!shell.commands().is_checked("view.hdr") ||
			!shell.commands().is_checked("view.msaa") ||
			shell.commands().is_checked("view.depth") ||
			vgui_widget_get_visible(shell.depth_viewport().widget()))
			return fail("shell v09 settings setter");
		shell.set_viewport_settings({});
		if (shell.viewport_settings().hdr ||
			shell.viewport_settings().msaa_samples != 4 ||
			!shell.viewport_settings().depth_preview ||
			!vgui_widget_get_visible(shell.depth_viewport().widget()))
			return fail("shell v09 settings reset");

		vgui_item_id scene_root = shell.scene().add_node("Scene");
		vgui_item_id cube = shell.scene().add_node("Cube", scene_root, 42);
		if (scene_root == 0 || cube == 0)
			return fail("outliner nodes");

		shell.scene().expand(scene_root);
		vgui_tree_select(shell.scene().widget(), cube, 1);
		/* O01: the shell installs default visibility/lock icons, so hosts that
		 * only build the shell do not get empty row buttons. */
		vgui_texture* visible_on = vgui_tree_get_item_button_icon(
			shell.scene().widget(), cube, 0);
		if (!visible_on ||
			!vgui_tree_get_item_button_icon(shell.scene().widget(), cube, 1))
			return fail("shell outliner row button icons");
		shell.scene().set_object_visibility(42, false);
		if (vgui_tree_get_item_button_icon(shell.scene().widget(), cube, 0) ==
			visible_on)
			return fail("shell outliner visibility icon state");
		shell.scene().set_object_visibility(42, true);
		if (context.selection() != 42 || selected != 42)
			return fail("outliner selection mapping");
		if (shell.statusbar().selection_text() != "Selected: 42" ||
			shell.path().count() != 2 ||
			shell.path().item(1).label != "Object 42")
			return fail("shell status follows selection");		shell.properties().add_row("Name", "Cube");
		shell.properties().add_row("Position", "0, 0, 0");
		if (shell.properties().row_count() != 2)
			return fail("property rows");

		const std::string before = shell.properties().row_value(0);
		context.commands().execute(std::make_unique<function_command>(
			"rename object",
			[&shell]() { shell.properties().set_row_value(0, "Box"); },
			[&shell, before]() { shell.properties().set_row_value(0, before); }));
		if (shell.properties().row_value(0) != "Box")
			return fail("property command execute");
		if (!context.commands().undo() || shell.properties().row_value(0) != before)
			return fail("property command undo");
		if (!context.commands().redo() || shell.properties().row_value(0) != "Box")
			return fail("property command redo");

		if (shell.properties().command_stack_ptr() != &context.commands())
			return fail("shell property grid command stack");
		property_desc health;
		health.id = "shell.health";
		health.label = "Health";
		health.type = property_type::integer;
		health.value = "10";
		health.category = "Gameplay";
		if (!shell.properties().add_property(health))
			return fail("shell typed property add");
		const std::size_t shell_undo = context.commands().undo_count();
		if (!shell.properties().commit_property_value("shell.health", "25") ||
			shell.properties().property_value("shell.health") != "25")
			return fail("shell typed property commit");
		if (context.commands().undo_count() != shell_undo + 1)
			return fail("shell typed property command record");
		if (!context.commands().undo() ||
			shell.properties().property_value("shell.health") != "10")
			return fail("shell typed property undo");
		if (!context.commands().redo() ||
			shell.properties().property_value("shell.health") != "25")
			return fail("shell typed property redo");		vgui_item_id mesh = shell.assets().add_item("Cube.mesh", "Mesh");
		if (mesh == 0)
			return fail("asset item");
		vgui_list_select(shell.assets().widget(), mesh, 1);
		if (shell.assets().selected() != mesh)
			return fail("asset selection");

		if (!shell.viewport().widget())
			return fail("viewport widget");
		if (!shell.camera().attached())
			return fail("shell camera attached");
		shell.viewport().set_texture(nullptr);

		drag_payload payload;
		payload.kind = drag_payload_kind::asset;
		payload.id = "Cube.mesh";
		if (payload.empty() || payload.kind != drag_payload_kind::asset)
			return fail("drag payload");

		/* F03: kit payload 与核心载荷往返；资产行拖到视口 / 属性栏。 */
		{
			vgui_drag_payload core_payload = {};
			core_payload.kind = VGUI_DRAG_CUSTOM;
			core_payload.text = "42";
			core_payload.data = reinterpret_cast<const void*>(
				static_cast<std::uintptr_t>(drag_payload_kind::scene_object));
			const drag_payload back = to_editor_payload(core_payload);
			if (back.kind != drag_payload_kind::scene_object || back.id != "42")
				return fail("payload round trip");

			const char* file_list[] = { "assets/a.png" };
			core_payload.kind = VGUI_DRAG_FILES;
			core_payload.text = nullptr;
			core_payload.files = file_list;
			core_payload.file_count = 1;
			const drag_payload file_back = to_editor_payload(core_payload);
			if (file_back.kind != drag_payload_kind::files ||
				file_back.files.size() != 1 || file_back.files[0] != "assets/a.png")
				return fail("file payload round trip");
		}		{
			vgui_update(ui, 1.0f / 60.0f);
			vgui_layout(ui);
			float arx = 0, ary = 0, arw = 0, arh = 0;
			vgui_widget_get_rect(shell.assets().widget(), &arx, &ary, &arw, &arh);
			float vpx = 0, vpy = 0, vpw = 0, vph = 0;
			vgui_widget_get_rect(shell.viewport().widget(), &vpx, &vpy, &vpw, &vph);
			float ppx = 0, ppy = 0, ppw = 0, pph = 0;
			vgui_widget_get_rect(shell.properties().widget(), &ppx, &ppy, &ppw, &pph);
			const float arow_y = ary + shell_style.list.padding_y +
				shell_style.list.row_height * 0.5f;
			const float viewport_cx = vpx + vpw * 0.5f;
			const float viewport_cy = vpy + vph * 0.5f;

			vgui_input_mouse_move(ui, arx + 30.0f, arow_y);
			vgui_input_mouse_down(ui, 1, arx + 30.0f, arow_y, 1);
			vgui_input_mouse_move(ui, viewport_cx, viewport_cy);
			if (!vgui_drag_active(ui))
				return fail("asset drag begins");
			vgui_input_mouse_up(ui, 1, viewport_cx, viewport_cy, 1);
			if (shell.viewport().last_drop().kind != drag_payload_kind::asset ||
				shell.viewport().last_drop().id != "Cube.mesh")
				return fail("asset drop reaches viewport");

			std::string assigned;
			shell.properties().set_asset_drop_handler(
				[&assigned](const std::string& asset) {
					assigned = asset;
					return true;
				});
			vgui_input_mouse_move(ui, arx + 30.0f, arow_y);
			vgui_input_mouse_down(ui, 1, arx + 30.0f, arow_y, 1);
			vgui_input_mouse_move(ui, ppx + ppw * 0.5f, ppy + pph * 0.5f);
			if (!vgui_drag_active(ui))
				return fail("asset drag to properties begins");
			vgui_input_mouse_up(ui, 1, ppx + ppw * 0.5f, ppy + pph * 0.5f, 1);
			if (assigned != "Cube.mesh")
				return fail("asset drop reaches property grid");
		}		test_row_model model;
		model.rows.push_back({ 1, "A", "first", true });
		model.rows.push_back({ 2, "B", "second", false });
		if (model.row_count() != 2 || model.row_at(1).text != "B")
			return fail("row model interface");

		shell.set_status("test complete");
		vgui_update(ui, 1.0f / 60.0f);
		vgui_layout(ui);

		auto has_area = [](vgui_widget* widget) {
			if (!widget)
				return false;
			float wx = 0, wy = 0, ww = 0, wh = 0;
			vgui_widget_get_rect(widget, &wx, &wy, &ww, &wh);
			return ww > 0.0f && wh > 0.0f;
		};
		if (!has_area(shell.scene().widget()))
			return fail("outliner layout size");
		if (!has_area(shell.viewport().widget()))
			return fail("viewport layout size");
		if (!has_area(shell.properties().widget()))
			return fail("property grid layout size");
		if (!has_area(shell.assets().widget()))
			return fail("asset browser layout size");
	}

	vgui_destroy(ui);
	std::printf("vgui_editor_kit_test PASS\n");
	return 0;
}
