// sample/vgui_model_test.cpp: list / tree / menu model self-test (headless)
//
// Exercises the public C API without a window or GPU:
//   * stable item ids, insertion/removal, text/detail/user data
//   * single and multiple selection, mouse and keyboard navigation
//   * tree expansion, flattening, selection and subtree removal
//   * menu items, check state, submenus, activation, keyboard navigation
//   * outside-click consumption while a menu is open
//   * theme/style migration and input-state cleanup
//
// Run the executable directly; it returns 0 when every check passes.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "pch.h"		// glm etc. (required by ovg_c.h)
#include <ovg_c.h>		// OVG font cache
#include <vgui/binding/collection.h>	// P3: std::vector<Row> -> vgui_row_source
#include <vgui/binding/expression.h>	// P4: string expression DSL + auto deps
#include <vgui/file_dialog.h>
#include <vgui/richtext.h>	// core rich-text span primitives
#include <vgui/vgui.h>		// public C API
#include "../gui/vgui_internal.h"	// authored navigation links
#ifndef VGUI_CORE_ONLY
#include "../backends/vgui_sdl3_dialog.h"
#endif

static int g_fail = 0;
static int g_pass = 0;

static void check(bool ok, const char* what)
{
	if (ok)
	{
		g_pass++;
		printf("PASS %s\n", what);
	}
	else
	{
		g_fail++;
		printf("FAIL %s\n", what);
	}
}

static bool near(float a, float b, float eps = 0.01f)
{
	return std::fabs(a - b) <= eps;
}

struct cb_state
{
	int selects = 0;
	int deselects = 0;
	int activates = 0;
	vgui_item_id last_select = 0;
	vgui_item_id last_activate = 0;
};

static void on_select(vgui_widget*, vgui_item_id item, int selected, void* user)
{
	cb_state* s = (cb_state*)user;
	if (selected)
	{
		s->selects++;
		s->last_select = item;
	}
	else
	{
		s->deselects++;
	}
}

static void on_activate(vgui_widget*, vgui_item_id item, void* user)
{
	cb_state* s = (cb_state*)user;
	s->activates++;
	s->last_activate = item;
}

static void on_menu_open(vgui_widget*, void* user)
{
	((cb_state*)user)->selects++;
}

static void on_menu_close(vgui_widget*, void* user)
{
	((cb_state*)user)->deselects++;
}

static void on_button_click(vgui_widget*, const vgui_event*, void* user)
{
	(*(int*)user)++;
}

static void on_button_click_only(vgui_widget*, const vgui_event* event, void* user)
{
	if (event && event->type == VGUI_EVENT_CLICK) (*(int*)user)++;
}

static void click_at(vgui_context* ui, float x, float y, int clicks = 1)
{
	vgui_input_mouse_move(ui, x, y);
	vgui_input_mouse_down(ui, 1, x, y, clicks);
	vgui_input_mouse_up(ui, 1, x, y, clicks);
}

struct value_cb
{
	int changes = 0;
	float last = 0.0f;
};

static void on_value_changed(vgui_widget*, float value, void* user)
{
	value_cb* s = (value_cb*)user;
	s->changes++;
	s->last = value;
}

struct tab_cb
{
	int selects = 0;
	int closes = 0;
	vgui_item_id last_select = 0;
	vgui_item_id last_close = 0;
	int remove_on_close = 1;
};

static void on_tab_select(vgui_widget*, vgui_item_id item, void* user)
{
	tab_cb* s = (tab_cb*)user;
	s->selects++;
	s->last_select = item;
}

static void on_tab_close(vgui_widget* tabs, vgui_item_id item, void* user)
{
	tab_cb* s = (tab_cb*)user;
	s->closes++;
	s->last_close = item;
	if (s->remove_on_close)
		vgui_tab_remove(tabs, item);
}

struct tab_event_cb
{
	int right_downs = 0;
	vgui_item_id item = 0;
};

static void on_tab_event(vgui_widget*, const vgui_event* event, void* user)
{
	tab_event_cb* s = (tab_event_cb*)user;
	if (event && event->type == VGUI_EVENT_MOUSE_DOWN && event->button == 3)
	{
		s->right_downs++;
		s->item = event->item;
	}
}

static void test_list(vgui_context* ui, const vgui_style& style)
{
	vgui_widget* list = vgui_widget_add(vgui_root(ui), VGUI_LIST, nullptr);
	vgui_widget_set_id(list, "model-list");
	vgui_widget_set_pos(list, 10.0f, 10.0f);
	vgui_widget_set_size(list, 240.0f, 200.0f);

	cb_state cb;
	vgui_list_on_select(list, on_select, &cb);
	vgui_list_on_activate(list, on_activate, &cb);

	vgui_item_id a = vgui_list_add_item(list, "Alpha", (void*)0x11);
	vgui_item_id b = vgui_list_add_item(list, "Beta", (void*)0x22);
	vgui_item_id c = vgui_list_add_item(list, "Gamma", (void*)0x33);
	check(a && b && c && a != b && b != c, "list: add assigns unique ids");
	check(vgui_list_get_count(list) == 3, "list: count after add");
	check(vgui_list_get_item_at(list, 1) == b, "list: item-at returns stable id");
	check(std::string(vgui_list_get_item_text(list, b)) == "Beta", "list: item text");
	check(vgui_list_get_item_user(list, b) == (void*)0x22, "list: item user data");

	vgui_list_set_item_detail(list, b, "detail");
	check(std::string(vgui_list_get_item_detail(list, b)) == "detail", "list: item detail");

	vgui_item_id bb = vgui_list_insert_item(list, 1, "Bravo", nullptr);
	check(vgui_list_get_count(list) == 4, "list: count after insert");
	check(vgui_list_get_item_at(list, 1) == bb, "list: insert position");
	check(vgui_list_get_item_at(list, 2) == b, "list: insert keeps ids stable");
	check(vgui_list_remove_item(list, bb) == 1, "list: remove inserted item");
	check(vgui_list_get_count(list) == 3, "list: count after remove");

	vgui_list_set_item_enabled(list, b, 0);
	check(vgui_list_get_item_enabled(list, b) == 0, "list: disable item");
	vgui_list_set_item_enabled(list, b, 1);
	check(vgui_list_get_item_enabled(list, b) == 1, "list: enable item");

	check(vgui_list_get_selection_mode(list) == VGUI_SELECTION_SINGLE, "list: default single selection");
	vgui_list_select(list, a, 1);
	vgui_list_select(list, b, 1);
	check(vgui_list_get_selected_count(list) == 1, "list: single selection replaces");
	check(vgui_list_is_selected(list, a) == 0 && vgui_list_is_selected(list, b) == 1,		"list: single selection contents");

	vgui_list_set_selection_mode(list, VGUI_SELECTION_MULTIPLE);
	check(vgui_list_get_selection_mode(list) == VGUI_SELECTION_MULTIPLE, "list: set multiple selection");
	vgui_list_select(list, c, 1);
	check(vgui_list_get_selected_count(list) == 2, "list: multiple selection adds");
	vgui_list_select(list, b, 0);
	check(vgui_list_get_selected_count(list) == 1 && vgui_list_is_selected(list, c),		"list: multiple selection removes");

	// Switch back and exercise mouse selection.  Row coordinates come from the
	// public style, so the test does not depend on font metrics.
	vgui_list_set_selection_mode(list, VGUI_SELECTION_SINGLE);
	vgui_list_clear_selection(list);
	vgui_update(ui, 0.016f);
	float lx = 0.0f, ly = 0.0f, lw = 0.0f, lh = 0.0f;
	vgui_widget_get_rect(list, &lx, &ly, &lw, &lh);
	(void)lw;
	(void)lh;
	float row_h = style.list.row_height;
	check(row_h > 0.0f, "list: test style has fixed row height");
	float row0_y = ly + style.list.padding_y + row_h * 0.5f;
	float row1_y = row0_y + row_h;
	click_at(ui, lx + 30.0f, row0_y);
	check(vgui_list_is_selected(list, a) && vgui_list_get_selected_count(list) == 1,		"list: mouse selects first row");
	check(cb.selects >= 2, "list: select callback fired");
	check(vgui_list_get_cursor(list) == a, "list: mouse updates cursor");

	click_at(ui, lx + 30.0f, row1_y, 2);
	check(vgui_list_is_selected(list, b) && vgui_list_get_selected_count(list) == 1,		"list: double click selects second row");
	check(cb.activates == 1 && cb.last_activate == b, "list: double click activates item");

	// Keyboard navigation.
	vgui_set_focus(ui, list);
	int handled = vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
	vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
	check(handled == 1, "list: key down handled");
	check(vgui_list_get_cursor(list) == c, "list: keyboard moves cursor");
	check(vgui_list_is_selected(list, c), "list: keyboard selects cursor row");

	// Insert/remove while selected and clear the model.
	vgui_list_clear(list);
	check(vgui_list_get_count(list) == 0, "list: clear removes all items");
	check(std::string(vgui_list_get_item_text(list, a)).empty(), "list: cleared id is invalid");
}

/* ---------------------------- virtual row source ------------------------- */

struct virtual_rows
{
	int count = 0;
};

static int vrows_count(void* user)
{
	return ((virtual_rows*)user)->count;
}

static int vrows_info(void* user, int index, const char** text, const char** detail,
	void** item_user)
{
	(void)user;
	static char buf[32];
	std::snprintf(buf, sizeof(buf), "row %d", index);
	if (text) *text = buf;
	if (detail) *detail = nullptr;
	if (item_user) *item_user = nullptr;
	return 1;
}

static vgui_item_id vrows_id(void* user, int index)
{
	(void)user;
	return (vgui_item_id)(index + 1);
}

static int vrows_index(void* user, vgui_item_id item)
{
	(void)user;
	return item >= 1 ? (int)item - 1 : -1;
}

static void test_list_virtual(vgui_context* ui)
{
	vgui_widget* list = vgui_widget_add(vgui_root(ui), VGUI_LIST, nullptr);
	vgui_widget_set_id(list, "virtual-list");
	vgui_widget_set_pos(list, 10.0f, 260.0f);
	vgui_widget_set_size(list, 240.0f, 200.0f);

	virtual_rows rows;
	rows.count = 1000000;

	vgui_row_source src = {};
	src.row_count = vrows_count;
	src.row_info = vrows_info;
	src.row_id = vrows_id;
	src.row_id_index = vrows_index;
	src.user = &rows;
	vgui_list_set_row_source(list, &src);

	check(vgui_list_is_virtual(list) == 1, "virtual: is_virtual reports attached source");
	check(vgui_list_get_count(list) == 1000000, "virtual: count comes from the source");
	check(vgui_list_get_item_at(list, 123) == 124, "virtual: item_at uses row_id");
	check(std::string(vgui_list_get_item_text(list, 124)) == "row 123",		"virtual: item text comes from row_info");
	check(vgui_list_get_item_at(list, -1) == 0, "virtual: negative index rejected");
	check(vgui_list_get_item_at(list, 1000000) == 0, "virtual: out-of-range index rejected");

	check(vgui_list_add_item(list, "x", nullptr) == 0, "virtual: add_item is a no-op");
	check(vgui_list_get_count(list) == 1000000, "virtual: count unchanged after add");
	vgui_list_set_item_text(list, 124, "changed");
	check(std::string(vgui_list_get_item_text(list, 124)) == "row 123",		"virtual: set_item_text is a no-op");
	vgui_list_clear(list);
	check(vgui_list_get_count(list) == 1000000, "virtual: clear is a no-op");

	// Layout must derive the scrollable height from the source count.
	vgui_update(ui, 0.016f);
	float cw = 0.0f, ch = 0.0f;
	vgui_panel_get_content_size(list, &cw, &ch);
	(void)cw;
	check(ch >= 1000000.0f, "virtual: content height covers every row");

	// Selection and cursor stay id-based in virtual mode.
	vgui_list_select(list, 500, 1);
	check(vgui_list_is_selected(list, 500), "virtual: selection by id");
	check(vgui_list_get_selected_count(list) == 1, "virtual: single selection count");

	// Detaching returns the control to the materialized model.
	vgui_list_set_row_source(list, nullptr);
	check(vgui_list_is_virtual(list) == 0, "virtual: detach clears virtual mode");
	check(vgui_list_get_count(list) == 0, "virtual: empty after detach");
	check(vgui_list_get_item_at(list, 0) == 0, "virtual: detached list has no rows");
}

/* Tree virtual mode: rows are the flattened visible rows, the host owns
 * expansion state and calls vgui_tree_source_changed() after it changes. */

struct virtual_tree_rows
{
	int expanded = 0;		// 宿主控制的展开状态
	int disabled_index = -1;	// 该行返回 enabled=0
	int toggles = 0;		// row_toggle 被调用的次数
};

constexpr int kVirtualTreeChildRows = 50;

static int vtrows_count(void* user)
{
	return ((virtual_tree_rows*)user)->expanded ? kVirtualTreeChildRows : 1;
}

static int vtrows_info(void* user, int index, const char** text, const char** detail,
	void** item_user)
{
	(void)user;
	static char buf[32];
	if (index == 0)
		std::snprintf(buf, sizeof(buf), "root");
	else
		std::snprintf(buf, sizeof(buf), "child %d", index);
	if (text) *text = buf;
	if (detail) *detail = nullptr;
	if (item_user) *item_user = nullptr;
	return 1;
}

static vgui_item_id vtrows_id(void* user, int index)
{
	(void)user;
	return (vgui_item_id)(100 + index);
}

static int vtrows_index(void* user, vgui_item_id item)
{
	(void)user;
	return item >= 100 ? (int)item - 100 : -1;
}

static int vtrows_depth(void* user, int index)
{
	(void)user;
	return index == 0 ? 0 : 1;
}

static int vtrows_has_children(void* user, int index)
{
	(void)user;
	return index == 0 ? 1 : 0;
}

static int vtrows_expanded(void* user, int index)
{
	return (index == 0 && ((virtual_tree_rows*)user)->expanded) ? 1 : 0;
}

static void vtrows_toggle(void* user, int index)
{
	virtual_tree_rows* rows = (virtual_tree_rows*)user;
	if (index != 0) return;
	rows->toggles++;
	rows->expanded ^= 1;
}

static int vtrows_enabled(void* user, int index)
{
	return index == ((virtual_tree_rows*)user)->disabled_index ? 0 : 1;
}

static float vtrows_max_width(void* user)
{
	(void)user;
	return 333.0f;
}

static void test_tree_virtual(vgui_context* ui, const vgui_style& style)
{
	vgui_widget* tree = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
	vgui_widget_set_id(tree, "virtual-tree");
	vgui_widget_set_pos(tree, 300.0f, 260.0f);
	vgui_widget_set_size(tree, 240.0f, 200.0f);

	virtual_tree_rows rows;

	vgui_row_source src = {};
	src.row_count = vtrows_count;
	src.row_info = vtrows_info;
	src.row_id = vtrows_id;
	src.row_id_index = vtrows_index;
	src.row_depth = vtrows_depth;
	src.row_has_children = vtrows_has_children;
	src.row_expanded = vtrows_expanded;
	src.row_toggle = vtrows_toggle;
	src.row_enabled = vtrows_enabled;
	src.user = &rows;
	vgui_tree_set_row_source(tree, &src);

	// ---- 只读查询 ------------------------------------------------------
	check(vgui_tree_is_virtual(tree) == 1, "tree virtual: is_virtual reports attached source");
	check(vgui_tree_get_node_count(tree) == 1, "tree virtual: count is the visible row count");
	check(vgui_tree_get_item_enabled(tree, 100) == 1, "tree virtual: row enabled from source");
	check(std::string(vgui_tree_get_item_text(tree, 100)) == "root",		"tree virtual: text comes from row_info");
	check(vgui_tree_get_depth(tree, 101) == 1, "tree virtual: depth query is safe");
	check(vgui_tree_get_depth(tree, 100) == 0, "tree virtual: root depth");
	check(vgui_tree_get_item_expanded(tree, 100) == 0, "tree virtual: collapsed by default");

	// ---- 虚拟模式下模型修改接口无效，展开接口改走宿主 row_toggle ------
	check(vgui_tree_add_node(tree, 0, "x", nullptr) == 0, "tree virtual: add_node is a no-op");
	check(vgui_tree_get_node_count(tree) == 1, "tree virtual: count unchanged after add");
	check(vgui_tree_toggle(tree, 100) == 1, "tree virtual: toggle drives the host row toggle");
	check(rows.toggles == 1 && rows.expanded == 1,
		"tree virtual: toggle flips the host expansion state");
	check(vgui_tree_toggle(tree, 100) == 1 && rows.expanded == 0,
		"tree virtual: toggle collapses again");
	vgui_tree_expand_all(tree);
	check(vgui_tree_get_node_count(tree) == 1, "tree virtual: expand_all is a no-op");
	vgui_tree_set_item_expanded(tree, 100, 1);
	check(rows.expanded == 1 && vgui_tree_get_item_expanded(tree, 100) == 1,
		"tree virtual: set_item_expanded drives the host state");
	vgui_tree_set_item_expanded(tree, 100, 0);
	check(rows.expanded == 0 && vgui_tree_get_item_expanded(tree, 100) == 0,
		"tree virtual: set_item_expanded clears the host state");
	check(vgui_tree_expand(tree, 100) == 1 && rows.expanded == 1,
		"tree virtual: expand uses the host toggle");
	check(vgui_tree_collapse(tree, 100) == 1 && rows.expanded == 0,
		"tree virtual: collapse uses the host toggle");
	rows.toggles = 0;
	vgui_tree_clear(tree);
	check(vgui_tree_get_node_count(tree) == 1, "tree virtual: clear is a no-op");

	// ---- 命中测试、箭头展开与选择 ---------------------------------------
	vgui_update(ui, 0.016f);
	float tx = 0.0f, ty = 0.0f, tw = 0.0f, th = 0.0f;
	vgui_widget_get_rect(tree, &tx, &ty, &tw, &th);
	(void)tw; (void)th;
	float row_h = style.tree.row_height;
	check(row_h > 0.0f, "tree virtual: test style has fixed row height");
	float row0_y = ty + style.tree.padding_y + row_h * 0.5f;
	float arrow_x = tx + style.tree.padding_x + style.tree.arrow_size * 0.5f;

	cb_state sels;
	vgui_tree_on_select(tree, on_select, &sels);

	click_at(ui, arrow_x, row0_y);
	check(rows.toggles == 1, "tree virtual: arrow click calls row_toggle");
	check(rows.expanded == 1, "tree virtual: host expansion state flipped");
	check(vgui_tree_get_selected_count(tree) == 0, "tree virtual: arrow click does not select");
	vgui_update(ui, 0.016f);
	check(vgui_tree_get_node_count(tree) == kVirtualTreeChildRows,		"tree virtual: visible rows grow after expand");

	float row1_y = row0_y + row_h;
	click_at(ui, tx + 40.0f, row1_y);
	check(vgui_tree_get_cursor(tree) == 101, "tree virtual: click sets cursor to row id");
	check(vgui_tree_is_selected(tree, 101), "tree virtual: click selects row id");
	check(sels.last_select == 101, "tree virtual: select callback gets the row id");

	// ---- 键盘导航 ------------------------------------------------------
	vgui_set_focus(ui, tree);
	vgui_input_key(ui, VGUI_KEY_HOME, 1, 0);
	vgui_input_key(ui, VGUI_KEY_HOME, 0, 0);
	check(vgui_tree_get_cursor(tree) == 100, "tree virtual: HOME moves cursor to first row");

	vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
	vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
	check(vgui_tree_get_cursor(tree) == 101, "tree virtual: DOWN moves to next row");

	vgui_input_key(ui, VGUI_KEY_END, 1, 0);
	vgui_input_key(ui, VGUI_KEY_END, 0, 0);
	check(vgui_tree_get_cursor(tree) == 100 + kVirtualTreeChildRows - 1,		"tree virtual: END moves cursor to last row");

	// 禁用行必须被键盘导航跳过。
	rows.disabled_index = 2;
	vgui_input_key(ui, VGUI_KEY_HOME, 1, 0);
	vgui_input_key(ui, VGUI_KEY_HOME, 0, 0);
	vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
	vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
	vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
	vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
	check(vgui_tree_get_cursor(tree) == 103, "tree virtual: keyboard skips disabled rows");

	// ---- Ctrl+A 全选 ---------------------------------------------------
	vgui_tree_set_selection_mode(tree, VGUI_SELECTION_MULTIPLE);
	vgui_tree_clear_selection(tree);
	vgui_input_key(ui, 'A', 1, VGUI_MOD_CTRL);
	vgui_input_key(ui, 'A', 0, VGUI_MOD_CTRL);
	check(vgui_tree_get_selected_count(tree) == kVirtualTreeChildRows - 1,		"tree virtual: ctrl+A selects every enabled visible row");

	// ---- 空格展开/折叠 ------------------------------------------------
	vgui_tree_set_selection_mode(tree, VGUI_SELECTION_SINGLE);
	vgui_input_key(ui, VGUI_KEY_HOME, 1, 0);
	vgui_input_key(ui, VGUI_KEY_HOME, 0, 0);
	vgui_input_key(ui, ' ', 1, 0);
	vgui_input_key(ui, ' ', 0, 0);
	check(rows.toggles == 2, "tree virtual: space calls row_toggle");
	check(rows.expanded == 0, "tree virtual: space collapses host state");
	vgui_update(ui, 0.016f);
	check(vgui_tree_get_node_count(tree) == 1, "tree virtual: collapsed row count");

	// ---- 内容尺寸与滚动 -----------------------------------------------
	rows.disabled_index = -1;
	rows.expanded = 1;
	vgui_tree_source_changed(tree);
	vgui_update(ui, 0.016f);
	float cw = 0.0f, ch = 0.0f;
	vgui_panel_get_content_size(tree, &cw, &ch);
	(void)cw;
	check(ch >= (float)kVirtualTreeChildRows, "tree virtual: content height covers visible rows");

	vgui_tree_scroll_to_node(tree, 100 + kVirtualTreeChildRows - 1, VGUI_SCROLL_ALIGN_BOTTOM);
	float sx = 0.0f, sy = 0.0f;
	vgui_panel_get_scroll(tree, &sx, &sy);
	check(sy > 0.0f, "tree virtual: scroll to last row scrolls the view");

	// ---- 层级查询在虚拟模式下为空 ---------------------------------------
	check(vgui_tree_get_root_count(tree) == 0, "tree virtual: hierarchy queries are empty");
	check(vgui_tree_get_parent(tree, 101) == 0, "tree virtual: parent is unknown");
	check(vgui_tree_get_child_count(tree, 100) == 0, "tree virtual: child count is empty");

	// ---- 最宽行回调与缺省回退 -------------------------------------------
	vgui_widget* plain = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
	vgui_widget_set_pos(plain, 560.0f, 260.0f);
	vgui_widget_set_size(plain, 0.0f, 200.0f);	// 自动宽度才会计算 content_w
	vgui_tree_set_row_source(plain, &src);
	vgui_update(ui, 0.016f);
	float pcw = 0.0f, pch = 0.0f;
	vgui_panel_get_content_size(plain, &pcw, &pch);
	(void)pch;
	check(pcw >= style.tree.req_width - 1.0f,		"tree virtual: content width falls back to the style width");

	vgui_widget* wide = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
	vgui_widget_set_pos(wide, 760.0f, 260.0f);
	vgui_widget_set_size(wide, 0.0f, 200.0f);
	vgui_row_source wsrc = src;
	wsrc.row_max_width = vtrows_max_width;
	vgui_tree_set_row_source(wide, &wsrc);
	vgui_update(ui, 0.016f);
	float wcw = 0.0f, wch = 0.0f;
	vgui_panel_get_content_size(wide, &wcw, &wch);
	(void)wch;
	check(wcw > 330.0f, "tree virtual: row_max_width feeds the content width");

	// The style fallback is for auto sizing; only the hint gives a scroll range.
	vgui_widget_set_size(plain, 100.0f, 200.0f);
	vgui_widget_set_size(wide, 100.0f, 200.0f);
	vgui_panel_set_scroll(plain, 80.0f, 0.0f);
	vgui_panel_set_scroll(wide, 80.0f, 0.0f);
	vgui_panel_get_scroll(plain, &sx, nullptr);
	check(near(sx, 0.0f), "tree virtual: no horizontal range without a width hint");
	vgui_panel_get_scroll(wide, &sx, nullptr);
	check(sx > 0.0f, "tree virtual: width hint gives a horizontal range");

	vgui_tree_set_row_source(wide, nullptr);
	vgui_tree_set_row_source(plain, nullptr);

	// ---- 解除数据源 ----------------------------------------------------
	vgui_tree_set_row_source(tree, nullptr);
	check(vgui_tree_is_virtual(tree) == 0, "tree virtual: detach clears virtual mode");
	check(vgui_tree_get_node_count(tree) == 0, "tree virtual: empty after detach");
	check(vgui_tree_get_selected_count(tree) == 0, "tree virtual: detach clears selection");
}

static void test_tree_virtual_edges(vgui_context* ui, const vgui_style& style)
{
	// ---- 空数据源 ------------------------------------------------------
	vgui_widget* empty = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
	vgui_widget_set_pos(empty, 300.0f, 480.0f);
	vgui_widget_set_size(empty, 240.0f, 120.0f);
	vgui_tree_set_empty_text(empty, "empty");

	vgui_row_source esrc = {};
	esrc.row_count = [](void*) -> int { return 0; };
	esrc.row_info = [](void*, int, const char**, const char**, void**) -> int { return 0; };
	esrc.row_id = [](void*, int) -> vgui_item_id { return 0; };
	vgui_tree_set_row_source(empty, &esrc);

	check(vgui_tree_is_virtual(empty) == 1, "tree virtual edge: empty source is virtual");
	check(vgui_tree_get_node_count(empty) == 0, "tree virtual edge: empty source has no rows");
	check(std::string(vgui_tree_get_item_text(empty, 1)).empty(),		"tree virtual edge: unknown id returns empty text");
	vgui_update(ui, 0.016f);
	float eh = 0.0f, ecw = 0.0f;
	vgui_panel_get_content_size(empty, &ecw, &eh);
	(void)ecw;
	check(eh <= 0.0f, "tree virtual edge: empty source has no content height");
	vgui_tree_set_row_source(empty, nullptr);

	// ---- 没有 row_toggle 时的箭头点击 ----------------------------------
	vgui_widget* noToggle = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
	vgui_widget_set_pos(noToggle, 560.0f, 480.0f);
	vgui_widget_set_size(noToggle, 240.0f, 120.0f);

	virtual_tree_rows rows;
	vgui_row_source nsrc = {};
	nsrc.row_count = vtrows_count;
	nsrc.row_info = vtrows_info;
	nsrc.row_id = vtrows_id;
	nsrc.row_id_index = vtrows_index;
	nsrc.row_depth = vtrows_depth;
	nsrc.row_has_children = vtrows_has_children;
	nsrc.row_expanded = vtrows_expanded;
	nsrc.user = &rows;	// 故意不设置 row_toggle
	vgui_tree_set_row_source(noToggle, &nsrc);

	vgui_update(ui, 0.016f);
	float nx = 0.0f, ny = 0.0f, nw = 0.0f, nh = 0.0f;
	vgui_widget_get_rect(noToggle, &nx, &ny, &nw, &nh);
	(void)nw; (void)nh;
	float nrow_y = ny + style.tree.padding_y + style.tree.row_height * 0.5f;
	float narrow_x = nx + style.tree.padding_x + style.tree.arrow_size * 0.5f;
	click_at(ui, narrow_x, nrow_y);
	check(rows.toggles == 0 && rows.expanded == 0,		"tree virtual edge: arrow click without row_toggle is a no-op");
	check(vgui_tree_get_node_count(noToggle) == 1,		"tree virtual edge: row count unchanged without row_toggle");
	vgui_tree_set_row_source(noToggle, nullptr);

	// ---- 解除后重新挂载 -------------------------------------------------
	virtual_tree_rows rows2;
	vgui_widget* recycle = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
	vgui_widget_set_pos(recycle, 800.0f, 480.0f);
	vgui_widget_set_size(recycle, 240.0f, 120.0f);

	vgui_row_source rsrc = {};
	rsrc.row_count = vtrows_count;
	rsrc.row_info = vtrows_info;
	rsrc.row_id = vtrows_id;
	rsrc.row_id_index = vtrows_index;
	rsrc.row_depth = vtrows_depth;
	rsrc.row_has_children = vtrows_has_children;
	rsrc.row_expanded = vtrows_expanded;
	rsrc.row_toggle = vtrows_toggle;
	rsrc.user = &rows2;

	vgui_tree_set_row_source(recycle, &rsrc);
	vgui_tree_select(recycle, 100, 1);
	vgui_tree_set_row_source(recycle, nullptr);
	check(vgui_tree_get_selected_count(recycle) == 0, "tree virtual edge: detach drops selection");

	vgui_tree_set_row_source(recycle, &rsrc);
	check(vgui_tree_is_virtual(recycle) == 1, "tree virtual edge: re-attach restores virtual mode");
	check(vgui_tree_get_node_count(recycle) == 1, "tree virtual edge: re-attach restores row count");
	check(vgui_tree_get_selected_count(recycle) == 0, "tree virtual edge: re-attach starts clean");
	vgui_tree_set_row_source(recycle, nullptr);
}

/* F04 row extensions: per-row icons, text color overrides and trailing inline
 * buttons in both the full model and the virtual row source modes.  Inline
 * buttons must never change the row selection. */

struct row_button_state
{
	int clicks = 0;
	vgui_item_id last_item = 0;
	int last_button = -1;
	int source_clicks = 0;
	int last_source_row = -1;
	vgui_texture* icon0 = nullptr;
	vgui_texture* icon1 = nullptr;
	virtual_rows rows;				// 复用 test_list_virtual 的数据源
	virtual_tree_rows tree_rows;	// 复用 test_tree_virtual 的数据源
};

static void on_row_button(vgui_widget*, vgui_item_id item, int button, void* user)
{
	row_button_state* s = (row_button_state*)user;
	s->clicks++;
	s->last_item = item;
	s->last_button = button;
}

static void on_source_row_button(void* user, int index, int button)
{
	row_button_state* s = (row_button_state*)user;
	s->source_clicks++;
	s->last_source_row = index;
	s->last_button = button;
}

/* 数据源回调包装：把 user 从 row_button_state 偏移到内嵌的数据结构。 */
static int rext_count(void* user)
{
	return vrows_count(&((row_button_state*)user)->rows);
}

static int rext_info(void* user, int index, const char** text, const char** detail,
	void** item_user)
{
	return vrows_info(&((row_button_state*)user)->rows, index, text, detail, item_user);
}

static vgui_item_id rext_id(void* user, int index)
{
	return vrows_id(&((row_button_state*)user)->rows, index);
}

static int rext_index(void* user, vgui_item_id item)
{
	return vrows_index(&((row_button_state*)user)->rows, item);
}

static int rext_tree_count(void* user)
{
	return vtrows_count(&((row_button_state*)user)->tree_rows);
}

static int rext_tree_info(void* user, int index, const char** text, const char** detail,
	void** item_user)
{
	return vtrows_info(&((row_button_state*)user)->tree_rows, index, text, detail, item_user);
}

static vgui_item_id rext_tree_id(void* user, int index)
{
	return vtrows_id(&((row_button_state*)user)->tree_rows, index);
}

static int rext_tree_index(void* user, vgui_item_id item)
{
	return vtrows_index(&((row_button_state*)user)->tree_rows, item);
}

static int rext_tree_depth(void* user, int index)
{
	return vtrows_depth(&((row_button_state*)user)->tree_rows, index);
}

static int rext_tree_has_children(void* user, int index)
{
	return vtrows_has_children(&((row_button_state*)user)->tree_rows, index);
}

static int rext_tree_expanded(void* user, int index)
{
	return vtrows_expanded(&((row_button_state*)user)->tree_rows, index);
}

static void rext_tree_toggle(void* user, int index)
{
	vtrows_toggle(&((row_button_state*)user)->tree_rows, index);
}

static int rext_icon(void* user, int index, vgui_texture** out_texture)
{
	row_button_state* s = (row_button_state*)user;
	if (out_texture) *out_texture = (index % 2 == 0) ? s->icon0 : s->icon1;
	return 1;
}

static vgui_color rext_text_color(void* user, int index)
{
	(void)user;
	return (index == 1) ? 0xFF00FF00u : 0;
}

static int rext_buttons(void* user, int index)
{
	(void)user;
	return (index == 1) ? 2 : 0;
}

static int rext_button_icon(void* user, int index, int button, vgui_texture** out_texture)
{
	(void)index;
	row_button_state* s = (row_button_state*)user;
	if (out_texture) *out_texture = (button == 0) ? s->icon0 : s->icon1;
	return 1;
}

static void test_list_row_extensions(vgui_context* ui, const vgui_style& style)
{
	uint32_t pixels[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
	vgui_texture_desc desc = {};
	desc.width = 2;
	desc.height = 2;
	desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	desc.pixels = pixels;
	vgui_texture* tex = vgui_texture_create(ui, &desc);
	check(tex != nullptr, "row ext: texture created");

	/* Full model mode. */
	{
		vgui_widget* list = vgui_widget_add(vgui_root(ui), VGUI_LIST, nullptr);
		vgui_widget_set_id(list, "row-ext-list");
		vgui_widget_set_pos(list, 10.0f, 10.0f);
		vgui_widget_set_size(list, 240.0f, 200.0f);

		cb_state cb;
		vgui_list_on_select(list, on_select, &cb);
		row_button_state bs;
		bs.icon0 = tex;
		bs.icon1 = tex;
		vgui_list_on_item_button(list, on_row_button, &bs);

		vgui_item_id a = vgui_list_add_item(list, "Alpha", nullptr);
		vgui_item_id b = vgui_list_add_item(list, "Beta", nullptr);
		vgui_item_id c = vgui_list_add_item(list, "Gamma", nullptr);

		vgui_list_set_item_icon(list, a, tex);
		vgui_list_set_item_text_color(list, b, 0xFF00FF00u);
		vgui_list_set_item_buttons(list, a, 2);
		vgui_list_set_item_button_icon(list, a, 0, tex);
		check(vgui_list_get_item_icon(list, a) == tex, "list row ext: icon setter/getter");
		check(vgui_list_get_item_text_color(list, b) == 0xFF00FF00u,			"list row ext: text color setter/getter");
		check(vgui_list_get_item_text_color(list, c) == 0,			"list row ext: default text color is zero");
		check(vgui_list_get_item_buttons(list, a) == 2, "list row ext: button count");
		check(vgui_list_get_item_button_icon(list, a, 0) == tex,			"list row ext: button icon");
		check(vgui_list_get_item_button_icon(list, a, 1) == nullptr,			"list row ext: unset button icon is null");
		vgui_list_set_item_buttons(list, a, 99);
		check(vgui_list_get_item_buttons(list, a) == VGUI_MAX_ROW_BUTTONS,			"list row ext: button count clamped");
		vgui_list_set_item_buttons(list, a, 2);

		// Insert/remove must not lose an id-based selection.
		vgui_list_select(list, b, 1);
		vgui_item_id inserted = vgui_list_insert_item(list, 0, "Head", nullptr);
		check(vgui_list_is_selected(list, b), "list row ext: insert keeps selection");
		vgui_list_remove_item(list, inserted);
		check(vgui_list_is_selected(list, b), "list row ext: remove keeps selection");

		// Click positions: trailing buttons sit at the right edge of the content
		// box (inside the widget's right padding).  Item a is back at row 0
		// after the insert/remove round-trip, and the list has no visible
		// scrollbar here, so no bar reserve shifts the buttons.
		vgui_update(ui, 0.016f);
		float lx = 0.0f, ly = 0.0f, lw = 0.0f, lh = 0.0f;
		vgui_widget_get_rect(list, &lx, &ly, &lw, &lh);
		(void)lh;
		const float row_h = style.list.row_height;
		const float row0_y = ly + style.list.padding_y + row_h * 0.5f;
		const float bsize = std::max(10.0f, std::min(18.0f, row_h - 8.0f));
		const float content_right = lx + lw - style.list.padding_x;
		const float btn0_x = content_right - 4.0f - bsize - (bsize + 4.0f);
		const float btn1_x = content_right - 4.0f - bsize;

		click_at(ui, btn0_x, row0_y);
		check(bs.clicks == 1 && bs.last_item == a && bs.last_button == 0,			"list row ext: first button click fires callback");
		check(vgui_list_is_selected(list, a) == 0,			"list row ext: button click does not select");

		click_at(ui, btn1_x, row0_y);
		check(bs.clicks == 2 && bs.last_button == 1, "list row ext: second button click");

		click_at(ui, btn0_x + bsize + 2.0f, row0_y);	// gap between buttons
		check(bs.clicks == 2, "list row ext: gap between buttons is inert");
		check(vgui_list_is_selected(list, a),			"list row ext: gap click behaves as a row click");

		const int selects_before_text = cb.selects;
		vgui_list_clear_selection(list);
		click_at(ui, lx + 30.0f, row0_y);
		check(cb.selects == selects_before_text + 1 && vgui_list_is_selected(list, a),			"list row ext: text area still selects");
		check(bs.clicks == 2, "list row ext: text area not a button");
	}

	/* Virtual mode: the same extensions come from the row source callbacks. */
	{
		vgui_widget* list = vgui_widget_add(vgui_root(ui), VGUI_LIST, nullptr);
		vgui_widget_set_id(list, "row-ext-vlist");
		vgui_widget_set_pos(list, 400.0f, 10.0f);
		vgui_widget_set_size(list, 240.0f, 200.0f);

		row_button_state bs;
		bs.icon0 = tex;
		bs.icon1 = tex;
		bs.rows.count = 1000000;
		cb_state cb;
		vgui_list_on_select(list, on_select, &cb);

		vgui_row_source src = {};
		src.row_count = rext_count;
		src.row_info = rext_info;
		src.row_id = rext_id;
		src.row_id_index = rext_index;
		src.row_icon = rext_icon;
		src.row_text_color = rext_text_color;
		src.row_buttons = rext_buttons;
		src.row_button_icon = rext_button_icon;
		src.row_button_click = on_source_row_button;
		src.user = &bs;
		vgui_list_set_row_source(list, &src);

		check(vgui_list_get_item_icon(list, 2) == tex,			"list row ext: virtual icon from row_icon");
		check(vgui_list_get_item_text_color(list, 1) == 0,			"list row ext: virtual text color defaults to zero");
		check(vgui_list_get_item_text_color(list, 2) == 0xFF00FF00u,			"list row ext: virtual text color override (row 1)");
		check(vgui_list_get_item_buttons(list, 2) == 2,			"list row ext: virtual button count (row 1)");
		check(vgui_list_get_item_buttons(list, 1) == 0,			"list row ext: virtual button count default");
		check(vgui_list_get_item_button_icon(list, 2, 1) == tex,			"list row ext: virtual button icon");
		vgui_list_set_item_buttons(list, 2, 3);
		check(vgui_list_get_item_buttons(list, 2) == 2,			"list row ext: virtual setters are no-ops");

		// Hover must only materialize the hovered row, not walk the source.
		vgui_update(ui, 0.016f);
		float lx = 0.0f, ly = 0.0f, lw = 0.0f, lh = 0.0f;
		vgui_widget_get_rect(list, &lx, &ly, &lw, &lh);
		(void)lh;
		const float row_h = style.list.row_height;
		const float row1_y = ly + style.list.padding_y + row_h + row_h * 0.5f;
		const float bsize = std::max(10.0f, std::min(18.0f, row_h - 8.0f));
		// 长列表有可见滚动条，按钮向内避让 bar 命中区。
		const float bar = style.panel.scrollbar_width + style.panel.scrollbar_inset
			+ style.panel.scrollbar_hit_padding + 2.0f;
		const float content_right = lx + lw - style.list.padding_x;
		const float btn0_x = content_right - bar - 4.0f - bsize - (bsize + 4.0f);
		click_at(ui, btn0_x, row1_y);
		check(bs.source_clicks == 1 && bs.last_source_row == 1 && bs.last_button == 0,			"list row ext: virtual row_button_click fires");
		check(vgui_list_get_selected_count(list) == 0,			"list row ext: virtual button click does not select");

		// Fine-grained invalidation is safe and keeps the virtual contract.
		vgui_list_source_rows_changed(list, 1, 1);
		check(vgui_list_is_virtual(list) == 1, "list row ext: rows_changed keeps virtual mode");
		check(vgui_list_get_count(list) == 1000000, "list row ext: rows_changed keeps count");
		vgui_list_source_rows_changed(list, -5, 0);	// 边界参数不允许破坏状态
		check(vgui_list_get_count(list) == 1000000, "list row ext: rows_changed tolerates odd range");
	}
}

static void test_tree_row_extensions(vgui_context* ui, const vgui_style& style)
{
	uint32_t pixels[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
	vgui_texture_desc desc = {};
	desc.width = 2;
	desc.height = 2;
	desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	desc.pixels = pixels;
	vgui_texture* tex = vgui_texture_create(ui, &desc);
	check(tex != nullptr, "tree row ext: texture created");

	/* Full model mode. */
	{
		vgui_widget* tree = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
		vgui_widget_set_id(tree, "row-ext-tree");
		vgui_widget_set_pos(tree, 10.0f, 260.0f);
		vgui_widget_set_size(tree, 240.0f, 200.0f);

		cb_state cb;
		vgui_tree_on_select(tree, on_select, &cb);
		row_button_state bs;
		bs.icon0 = tex;
		bs.icon1 = tex;
		vgui_tree_on_item_button(tree, on_row_button, &bs);

		vgui_item_id root = vgui_tree_add_node(tree, 0, "Root", nullptr);
		vgui_item_id child = vgui_tree_add_node(tree, root, "Child", nullptr);
		check(root && child, "tree row ext: nodes added");

		vgui_tree_set_item_icon(tree, root, tex);
		vgui_tree_set_item_text_color(tree, child, 0xFFFF8040u);
		vgui_tree_set_item_buttons(tree, root, 2);
		vgui_tree_set_item_button_icon(tree, root, 0, tex);
		check(vgui_tree_get_item_icon(tree, root) == tex, "tree row ext: icon setter/getter");
		check(vgui_tree_get_item_text_color(tree, child) == 0xFFFF8040u,			"tree row ext: text color setter/getter");
		check(vgui_tree_get_item_buttons(tree, root) == 2, "tree row ext: button count");
		check(vgui_tree_get_item_button_icon(tree, root, 0) == tex,			"tree row ext: button icon");

		vgui_update(ui, 0.016f);
		float tx = 0.0f, ty = 0.0f, tw = 0.0f, th = 0.0f;
		vgui_widget_get_rect(tree, &tx, &ty, &tw, &th);
		(void)th;
		const float row_h = style.tree.row_height;
		const float row0_y = ty + style.tree.padding_y + row_h * 0.5f;
		const float bsize = std::max(10.0f, std::min(18.0f, row_h - 8.0f));
		const float content_right = tx + tw - style.tree.padding_x;
		const float btn1_x = content_right - 4.0f - bsize;

		// Buttons must not toggle expansion either.
		vgui_tree_set_item_expanded(tree, root, 0);
		click_at(ui, btn1_x, row0_y);
		check(bs.clicks == 1 && bs.last_item == root && bs.last_button == 1,			"tree row ext: button click fires callback");
		check(vgui_tree_is_selected(tree, root) == 0,			"tree row ext: button click does not select");
		check(vgui_tree_get_item_expanded(tree, root) == 0,			"tree row ext: button click does not toggle");

		click_at(ui, tx + 30.0f, row0_y);
		check(cb.selects == 1 && vgui_tree_is_selected(tree, root),			"tree row ext: text area still selects");
	}

	/* Virtual mode. */
	{
		vgui_widget* tree = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
		vgui_widget_set_id(tree, "row-ext-vtree");
		vgui_widget_set_pos(tree, 400.0f, 260.0f);
		vgui_widget_set_size(tree, 240.0f, 200.0f);

		row_button_state bs;
		bs.icon0 = tex;
		bs.icon1 = tex;
		bs.tree_rows.expanded = 1;
		cb_state cb;
		vgui_tree_on_select(tree, on_select, &cb);

		vgui_row_source src = {};
		src.row_count = rext_tree_count;
		src.row_info = rext_tree_info;
		src.row_id = rext_tree_id;
		src.row_id_index = rext_tree_index;
		src.row_depth = rext_tree_depth;
		src.row_has_children = rext_tree_has_children;
		src.row_expanded = rext_tree_expanded;
		src.row_toggle = rext_tree_toggle;
		src.row_icon = rext_icon;
		src.row_text_color = rext_text_color;
		src.row_buttons = rext_buttons;
		src.row_button_icon = rext_button_icon;
		src.row_button_click = on_source_row_button;
		src.user = &bs;
		vgui_tree_set_row_source(tree, &src);

		check(vgui_tree_get_item_icon(tree, 100) == tex,			"tree row ext: virtual icon from row_icon");
		check(vgui_tree_get_item_text_color(tree, 101) == 0xFF00FF00u,			"tree row ext: virtual text color (row 1)");
		check(vgui_tree_get_item_buttons(tree, 101) == 2,			"tree row ext: virtual button count (row 1)");
		check(vgui_tree_get_item_buttons(tree, 100) == 0,			"tree row ext: virtual button count default");

		vgui_update(ui, 0.016f);
		float tx = 0.0f, ty = 0.0f, tw = 0.0f, th = 0.0f;
		vgui_widget_get_rect(tree, &tx, &ty, &tw, &th);
		(void)th;
		const float row_h = style.tree.row_height;
		const float row1_y = ty + style.tree.padding_y + row_h + row_h * 0.5f;
		const float bsize = std::max(10.0f, std::min(18.0f, row_h - 8.0f));
		// 51 行超出视口，滚动条可见，按钮向内避让。
		const float bar = style.panel.scrollbar_width + style.panel.scrollbar_inset
			+ style.panel.scrollbar_hit_padding + 2.0f;
		const float content_right = tx + tw - style.tree.padding_x;
		const float btn0_x = content_right - bar - 4.0f - bsize - (bsize + 4.0f);
		click_at(ui, btn0_x, row1_y);
		check(bs.source_clicks >= 1 && bs.last_button == 0,			"tree row ext: virtual row_button_click fires");
		check(vgui_tree_get_selected_count(tree) == 0,			"tree row ext: virtual button click does not select");

		vgui_tree_source_rows_changed(tree, 1, 1);
		check(vgui_tree_is_virtual(tree) == 1, "tree row ext: rows_changed keeps virtual mode");
		check(vgui_tree_get_node_count(tree) == kVirtualTreeChildRows,			"tree row ext: rows_changed keeps row count");
	}
}

static void test_tree(vgui_context* ui, const vgui_style& style)
{
	vgui_widget* tree = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
	vgui_widget_set_id(tree, "model-tree");
	vgui_widget_set_pos(tree, 300.0f, 10.0f);
	vgui_widget_set_size(tree, 240.0f, 200.0f);

	cb_state cb;
	vgui_tree_on_select(tree, on_select, &cb);
	vgui_tree_on_activate(tree, on_activate, &cb);

	vgui_item_id a = vgui_tree_add_node(tree, 0, "Root A", nullptr);
	vgui_item_id a1 = vgui_tree_add_node(tree, a, "Child A1", nullptr);
	vgui_item_id a2 = vgui_tree_add_node(tree, a, "Child A2", nullptr);
	vgui_item_id b = vgui_tree_add_node(tree, 0, "Root B", nullptr);
	check(a && a1 && a2 && b && a != a1, "tree: add assigns unique ids");
	check(vgui_tree_get_node_count(tree) == 4, "tree: node count");
	check(vgui_tree_get_root_count(tree) == 2, "tree: root count");
	check(vgui_tree_get_root(tree, 0) == a && vgui_tree_get_root(tree, 1) == b,		"tree: root order");
	check(vgui_tree_get_child_count(tree, a) == 2, "tree: child count");
	check(vgui_tree_get_child(tree, a, 1) == a2, "tree: child order");
	check(vgui_tree_get_parent(tree, a1) == a, "tree: parent lookup");
	check(vgui_tree_get_depth(tree, a1) == 1, "tree: depth");
	check(vgui_tree_get_item_expanded(tree, a) == 0, "tree: starts collapsed");

	// Expanding reveals children; the cursor/selection works on a flattened row.
	vgui_tree_expand(tree, a);
	check(vgui_tree_get_item_expanded(tree, a) == 1, "tree: expand");
	vgui_update(ui, 0.016f);

	float tx = 0.0f, ty = 0.0f, tw = 0.0f, th = 0.0f;
	vgui_widget_get_rect(tree, &tx, &ty, &tw, &th);
	(void)tw;
	(void)th;
	float row_h = style.tree.row_height;
	check(row_h > 0.0f, "tree: test style has fixed row height");
	float arrow_x = tx + style.tree.padding_x + style.tree.arrow_size * 0.5f;
	float root_y = ty + style.tree.padding_y + row_h * 0.5f;
	float child_y = root_y + row_h;

	// Click the arrow first: this collapses without changing selection.
	click_at(ui, arrow_x, root_y);
	check(vgui_tree_get_item_expanded(tree, a) == 0, "tree: arrow click collapses");
	click_at(ui, arrow_x, root_y);
	check(vgui_tree_get_item_expanded(tree, a) == 1, "tree: arrow click expands");
	vgui_update(ui, 0.016f);

	click_at(ui, tx + style.tree.indent + 24.0f, child_y);
	check(vgui_tree_is_selected(tree, a1), "tree: mouse selects child row");
	check(vgui_tree_get_selected_count(tree) == 1, "tree: single selection");
	check(vgui_tree_get_cursor(tree) == a1, "tree: child cursor");

	vgui_tree_collapse(tree, a);
	check(vgui_tree_get_item_expanded(tree, a) == 0, "tree: collapse");
	check(vgui_tree_is_selected(tree, a1), "tree: hidden selection is retained");
	vgui_tree_expand_to(tree, a1);
	check(vgui_tree_get_item_expanded(tree, a) == 1, "tree: expand-to opens ancestors");

	vgui_tree_set_selection_mode(tree, VGUI_SELECTION_MULTIPLE);
	vgui_tree_select(tree, b, 1);
	check(vgui_tree_get_selected_count(tree) == 2, "tree: multiple selection");
	vgui_tree_set_selection_mode(tree, VGUI_SELECTION_SINGLE);

	vgui_set_focus(ui, tree);
	vgui_tree_collapse(tree, a);
	vgui_tree_set_cursor(tree, a);
	vgui_update(ui, 0.016f);
	int handled = vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
	vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
	check(handled == 1, "tree: key down handled");
	check(vgui_tree_get_cursor(tree) == b, "tree: keyboard skips hidden children");

	check(vgui_tree_remove_node(tree, a) == 1, "tree: remove subtree");
	check(vgui_tree_get_node_count(tree) == 1, "tree: node count after subtree removal");
	check(vgui_tree_get_root_count(tree) == 1, "tree: root count after subtree removal");
	check(std::string(vgui_tree_get_item_text(tree, a1)).empty(), "tree: descendant removed");
	check(vgui_tree_remove_node(tree, b) == 1, "tree: remove last root");
	check(vgui_tree_get_node_count(tree) == 0, "tree: empty tree");
}

static void test_tree_horizontal_scroll(vgui_context* ui, const vgui_style& style)
{
	vgui_widget* tree = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
	const float narrow_w = 136.0f;
	const float row_h = style.tree.row_height;
	const float height = 4.0f * row_h + 2.0f * style.tree.padding_y;
	vgui_widget_set_pos(tree, 10.0f, 10.0f);
	vgui_widget_set_size(tree, narrow_w, height);

	// main() supplies DejaVu Sans; only the wide child needs horizontal space.
	const std::string wide_label(36, 'W');
	const vgui_item_id root = vgui_tree_add_node(tree, 0, "Root", nullptr);
	vgui_tree_add_node(tree, root, "Short", nullptr);
	const vgui_item_id child = vgui_tree_add_node(tree, root, wide_label.c_str(), nullptr);
	const vgui_item_id next = vgui_tree_add_node(tree, root, "Short", nullptr);
	for (int i = 0; i < 7; ++i)
		vgui_tree_add_node(tree, root, "Short", nullptr);
	vgui_tree_expand(tree, root);
	vgui_update(ui, 0.016f);

	float tx = 0.0f, ty = 0.0f, tw = 0.0f, th = 0.0f;
	vgui_widget_get_rect(tree, &tx, &ty, &tw, &th);
	float content_w = 0.0f;
	vgui_panel_get_content_size(tree, &content_w, nullptr);
	check(content_w > tw, "tree hscroll: wide visible child exceeds the viewport");

	const float bar_y = ty + th - style.panel.scrollbar_inset - style.panel.scrollbar_width * 0.75f;
	const float thumb_x = tx + style.tree.padding_x + 4.0f;
	vgui_input_mouse_move(ui, thumb_x, bar_y);
	vgui_input_mouse_down(ui, 1, thumb_x, bar_y, 1);
	vgui_input_mouse_move(ui, thumb_x + 16.0f, bar_y);
	vgui_input_mouse_up(ui, 1, thumb_x + 16.0f, bar_y, 1);
	float sx = 0.0f, sy = 0.0f;
	vgui_panel_get_scroll(tree, &sx, &sy);
	check(sx > 0.0f && near(sy, 0.0f), "tree hscroll: thumb drag scrolls horizontally only");
	const float dragged_x = sx;

	click_at(ui, tx + tw * 0.75f, bar_y);
	vgui_panel_get_scroll(tree, &sx, &sy);
	check(sx > dragged_x && near(sy, 0.0f), "tree hscroll: track click moves the horizontal thumb");
	check(vgui_tree_get_selected_count(tree) == 0, "tree hscroll: scrollbar input does not select a row");
	const float track_x = sx;

	const float mid_x = tx + tw * 0.5f;
	const float child_y = ty + style.tree.padding_y + 2.5f * row_h;
	vgui_input_mouse_move(ui, mid_x, child_y);
	vgui_input_mouse_wheel(ui, 0.0f, -1.0f);
	vgui_panel_get_scroll(tree, &sx, &sy);
	check(sy > 0.0f && near(sx, track_x), "tree hscroll: vertical scrolling preserves the horizontal offset");
	click_at(ui, mid_x, child_y - sy);
	check(vgui_tree_is_selected(tree, child), "tree hscroll: mouse selects the expected row after scrolling");

	vgui_tree_collapse(tree, root);
	vgui_panel_get_scroll(tree, &sx, &sy);
	check(near(sx, 0.0f) && near(sy, 0.0f), "tree hscroll: collapse clears both scroll offsets");

	vgui_tree_expand(tree, root);
	vgui_input_mouse_move(ui, mid_x, child_y);
	vgui_input_mouse_wheel(ui, -1.0f, 0.0f);
	vgui_panel_get_scroll(tree, &sx, nullptr);
	check(sx > 0.0f, "tree hscroll: horizontal wheel scrolls after re-expansion");
	vgui_widget_set_size(tree, 800.0f, height);
	vgui_panel_get_scroll(tree, &sx, nullptr);
	check(near(sx, 0.0f), "tree hscroll: widening to fit clears horizontal offset");
	click_at(ui, mid_x, bar_y);
	check(vgui_tree_is_selected(tree, next), "tree hscroll: former track area selects a row after widening");

	vgui_widget_set_size(tree, narrow_w, height);
	vgui_input_mouse_move(ui, mid_x, child_y);
	vgui_input_mouse_wheel(ui, -1.0f, 0.0f);
	vgui_panel_get_scroll(tree, &sx, nullptr);
	check(sx > 0.0f, "tree hscroll: narrowing restores the horizontal range");
	vgui_tree_set_item_text(tree, child, "Short");
	vgui_panel_get_scroll(tree, &sx, nullptr);
	check(near(sx, 0.0f), "tree hscroll: renaming the widest row clears horizontal offset");

	float normal_width = 0.0f, decorated_width = 0.0f;
	vgui_panel_get_content_size(tree, &normal_width, nullptr);
	const unsigned char pixel[] = {255, 255, 255, 255};
	const vgui_texture_desc desc{1, 1, 0, VGUI_TEXTURE_FORMAT_RGBA8, pixel};
	auto* icon = vgui_texture_create(ui, &desc);
	vgui_tree_set_item_icon(tree, child, icon);
	vgui_tree_set_item_buttons(tree, child, 4);
	vgui_panel_get_content_size(tree, &decorated_width, nullptr);
	check(icon && decorated_width > normal_width && decorated_width > tw,
		"tree hscroll: icon and inline buttons invalidate the cached width");
	vgui_tree_set_item_icon(tree, child, nullptr);
	vgui_tree_set_item_buttons(tree, child, 0);
	vgui_texture_destroy(icon);

	vgui_tree_add_node(tree, child, wide_label.c_str(), nullptr);
	vgui_tree_expand(tree, child);
	vgui_context_set_direction(ui, VGUI_DIRECTION_RTL);
	vgui_input_mouse_move(ui, mid_x, child_y);
	vgui_input_mouse_wheel(ui, -0.3f, 0.0f); // Move 12 pixels towards the trailing edge.
	vgui_panel_get_scroll(tree, &sx, nullptr);
	const float old_arrow_right = tx + tw - style.tree.padding_x - style.tree.indent;
	click_at(ui, old_arrow_right + 3.0f, child_y);
	check(sx > 0.0f && !vgui_tree_get_item_expanded(tree, child),
		"tree hscroll: RTL clicks the translated arrow instead of its old position");
	vgui_context_set_direction(ui, VGUI_DIRECTION_LTR);
	vgui_widget_destroy(tree);
}

static void test_scroll_frame(font_familys_t* fonts, const vgui_style& style)
{
	std::unique_ptr<ovg_ctx_cb, decltype(&free_ctx_cb)> cb(new_ctx_cb(), free_ctx_cb);
	std::unique_ptr<rvg_t, void (*)(rvg_t*)> vg(cb->new_rvg(cb->ac), cb->destroy_rvg);
	// The context borrows the OVG callbacks for recording cleanup.
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ctx(vgui_create(fonts, 16.0f), vgui_destroy);
	auto* ui = ctx.get();
	vg->width = 900;
	vg->height = 700;
	vgui_context_set_size(ui, vg->width, vg->height);
	vgui_context_set_style(ui, &style);
	vgui_widget_set_layout(vgui_root(ui), VGUI_LAYOUT_ABSOLUTE);

	// Capture the scissor active for real OVG draw commands, not just layout.
	struct draw { char kind; uint32_t color; ivec4 clip; };
	static std::vector<draw> commands;
	static uint32_t color = 0;
	static const auto get_clip = cb->get_clip_rect;
	static const auto source = cb->set_source_color;
	static const auto fill = cb->fill;
	static const auto stroke = cb->stroke;
	cb->set_source_color = [](rvg_t* v, uint32_t c) { color = c; source(v, c); };
	cb->fill = [](rvg_t* v) {
		draw cmd{'f', color, {}};
		get_clip(v, &cmd.clip);
		commands.push_back(cmd);
		fill(v);
	};
	cb->stroke = [](rvg_t* v) {
		draw cmd{'s', color, {}};
		get_clip(v, &cmd.clip);
		commands.push_back(cmd);
		stroke(v);
	};

	constexpr vgui_color frame_color = 0xffaa22aa;
	constexpr vgui_color body_color = 0xff33cc33;
	constexpr vgui_color track_color = 0xff992299;
	vgui_theme theme{};
	vgui_context_get_theme(ui, &theme);
	theme.row_selected = body_color;
	theme.track = track_color;
	theme.menu_hover = body_color;
	vgui_context_set_theme(ui, &theme);

	constexpr int x = 20, y = 30, w = 170, h = 125;
	for (auto kind : {VGUI_PANEL, VGUI_TREE, VGUI_LIST, VGUI_MENU, VGUI_TABVIEW})
	{
		const bool tree = kind == VGUI_TREE;
		const bool list = kind == VGUI_LIST;
		const bool menu = kind == VGUI_MENU;
		const bool tabs = kind == VGUI_TABVIEW;
		const bool vertical_only = list || menu;
		float vx = x, vy = y, vw = w, vh = h;
		vgui_item_id first_tab = 0;
		float first_tab_x = 0;
		auto* view = vgui_widget_add(vgui_root(ui), kind, nullptr);
		vgui_widget_set_pos(view, x, y);
		vgui_widget_set_size(view, w, h);
		vgui_widget_set_rounding(view, 0);
		const int border = menu ? 8 : 4;
		vgui_widget_set_border(view, frame_color, border);
		if (!tabs) vgui_panel_set_scrollable(view, !vertical_only, 1);
		vgui_panel_set_scrollbar_size(view, 8, 7, 0);
		vgui_widget* child = nullptr;
		int nested_draws = 0;
		if (tree || list)
		{
			vgui_widget_set_padding(view, 0, 0, 0, 0);
			for (int i = 0; i < 10; ++i)
			{
				const char* label = "A row too wide to fit in the narrow viewport";
				const auto row = tree ? vgui_tree_add_node(view, 0, label, nullptr) : vgui_list_add_item(view, label, nullptr);
				if (i == 2)
				{
					if (tree) vgui_tree_select(view, row, 1);
					else vgui_list_select(view, row, 1);
				}
			}
		}
		else if (menu)
		{
			for (int i = 0; i < 12; ++i) vgui_menu_add_item(view, "Long menu entry");
			vgui_menu_set_max_height(view, h);
			vgui_menu_open(view, x, y);
			vgui_widget_get_rect(view, &vx, &vy, &vw, &vh);
		}
		else if (tabs)
		{
			vgui_widget_set_padding(view, 0, 0, 0, 0);
			for (int i = 0; i < 6; ++i)
			{
				auto* page = vgui_widget_create(ui, VGUI_PANEL, nullptr);
				vgui_widget_set_background(page, body_color);
				const auto id = vgui_tab_add(view, "Long tab title", page);
				if (i == 0) first_tab = id;
			}
			vgui_layout(ui);
			vgui_tab_get_rect(view, first_tab, &first_tab_x, nullptr, nullptr, nullptr);
		}
		else
		{
			vgui_widget_set_padding(view, 7, 9, 14, 16);
			vgui_widget_set_layout(view, VGUI_LAYOUT_ABSOLUTE);
			child = vgui_widget_add(view, VGUI_PANEL, nullptr);
			vgui_widget_set_size(child, 280, 240);
			vgui_widget_set_background(child, body_color);
			vgui_widget_set_layout(child, VGUI_LAYOUT_ABSOLUTE);
			vgui_widget_set_padding(child, 0, 0, 0, 0);
			for (const auto& pos : {ivec2{0, 60}, ivec2{60, 0}})
			{
				auto* row = vgui_widget_add(child, VGUI_PANEL, nullptr);
				vgui_widget_set_pos(row, (float)pos.x, (float)pos.y);
				vgui_widget_set_size(row, 16, 16);
				vgui_widget_set_padding(row, 0, 0, 0, 0);
				auto* cell = vgui_widget_add(row, VGUI_CUSTOM, nullptr);
				vgui_widget_set_size(cell, 16, 16);
				vgui_custom_set_draw(cell, [](vgui_widget*, ovg_ctx_cb*, rvg_t*, float, float, float, float, float, void* user) {
					++*static_cast<int*>(user);
				}, &nested_draws);
			}
		}

		ivec4 first_clip{};
		for (const auto offset : {0.f, 25.f})
		{
			if (tabs)
			{
				if (offset) {
					vgui_input_mouse_move(ui, x + 20, y + 20);
					vgui_input_mouse_wheel(ui, -1, 0);
				}
				float tx, ty;
				vgui_tab_get_rect(view, first_tab, &tx, &ty, nullptr, nullptr);
				check(near(ty, y + border) && (offset ? tx < first_tab_x : near(tx, x + border)),
					"scroll frame: tab strip scrolls horizontally from inside its frame");
			}
			else
			{
				vgui_panel_set_scroll(view, vertical_only ? 0.f : offset, offset);
				vgui_layout(ui);
				float sx, sy;
				vgui_panel_get_scroll(view, &sx, &sy);
				check(near(sx, vertical_only ? 0.f : offset) && near(sy, offset),
					"scroll frame: scroll offsets are applied on the enabled axes");
				if (menu) vgui_input_mouse_move(ui, vx + 30, vy + vh / 2 + offset / 10);
			}
			cb->clear(vg.get());
			commands.clear();
			nested_draws = 0;
			vgui_draw(ui, cb.get(), vg.get());
			if (child)
				check(nested_draws == (offset == 0 ? 2 : 0),
					"scroll frame: no draw submitted for nested content wholly outside either axis");
			const auto body = std::find_if(commands.begin(), commands.end(), [](const auto& cmd) {
				return cmd.kind == 'f' && cmd.color == body_color;
			});
			const auto frame = std::find_if(commands.begin(), commands.end(), [](const auto& cmd) {
				return cmd.kind == 's' && cmd.color == frame_color;
			});
			check(body != commands.end() && frame != commands.end() && body < frame,
				"scroll frame: the stationary frame is painted after the scrolling content");
			if (body != commands.end())
			{
				const auto rc = body->clip;
				if (offset == 0) first_clip = rc;
				check(rc == first_clip, "scroll frame: the content scissor does not move with the rows");
				if (tree)
					check(rc.x == x + 4 && rc.y == y + 4 && rc.z > 0 && rc.w > 0 &&
						rc.x + rc.z <= x + w - 4 - 7 && rc.y + rc.w <= y + h - 4 - 8,
						"scroll frame: tree rows are clipped inside the border and both tracks");
				else if (list || menu)
					check(rc == ivec4(vx + border, vy + border, vw - 2 * border, vh - 2 * border),
						"scroll frame: list or popup rows are clipped inside the frame");
				else if (tabs)
					check(rc.x == x + border && rc.z == w - 2 * border && rc.y > y + border &&
						rc.y + rc.w == y + h - border, "scroll frame: tab page stays inside the frame");
				else
					check(rc == ivec4(27, 39, 149, 100), "scroll frame: panel rows are clipped to the padded viewport");
			}
			if (frame != commands.end())
			{
				const auto rc = frame->clip;
				check((menu && rc.z < 0 && rc.w < 0) || (rc.x <= vx && rc.y <= vy && rc.x + rc.z >= vx + vw && rc.y + rc.w >= vy + vh),
					"scroll frame: the outer border is not drawn under the content scissor");
			}
			check(std::count_if(commands.begin(), frame, [](const auto& cmd) {
				return cmd.kind == 'f' && cmd.color == track_color;
			}) == (tabs ? 0 : vertical_only ? 1 : 2),
				"scroll frame: enabled scrollbar tracks are painted before the outer border");
		}
		if (child)
		{
			check(vgui_hit_test(ui, x + 5, y + 20) == view && vgui_hit_test(ui, x + 20, y + 5) == view,
				"scroll frame: clipped panel children do not intercept hits in left or top padding");
			check(vgui_hit_test(ui, x + 20, y + 20) == child,
				"scroll frame: the visible scrolling child remains interactive");
		}
		if (list)
			check(vgui_list_item_at_point(view, 1, h / 2) == 0 && vgui_list_item_at_point(view, 20, h / 2) != 0,
				"scroll frame: list frame does not select a scrolled row");
		if (menu) vgui_menu_close(view);
		vgui_widget_destroy(view);
	}
}

static void test_menu(vgui_context* ui, const vgui_style& style)
{
	vgui_widget* menu = vgui_widget_create(ui, VGUI_MENU, nullptr);
	vgui_widget_set_id(menu, "model-menu");
	check(vgui_widget_get_parent(menu) == nullptr, "menu: not a layout child");

	vgui_widget* added_menu = vgui_widget_add(vgui_root(ui), VGUI_MENU, nullptr);
	check(added_menu && vgui_widget_get_parent(added_menu) == nullptr,		"menu: widget_add stays detached");
	vgui_widget_destroy(added_menu);

	cb_state cb;
	vgui_menu_on_activate(menu, on_activate, &cb);
	vgui_menu_on_open(menu, on_menu_open, &cb);
	vgui_menu_on_close(menu, on_menu_close, &cb);
	vgui_item_id check_item = vgui_menu_add_check_item(menu, "Check me", 0);
	vgui_item_id normal = vgui_menu_add_item(menu, "Normal");
	vgui_item_id sep = vgui_menu_add_separator(menu);
	vgui_widget* submenu = nullptr;
	vgui_item_id sub_item = vgui_menu_add_submenu(menu, "More", &submenu);
	check(check_item && normal && sep && sub_item && submenu, "menu: add items");
	check(vgui_menu_get_count(menu) == 4, "menu: item count");
	check(vgui_menu_get_item_type(menu, check_item) == VGUI_MENU_ITEM_NORMAL, "menu: check item type");
	check(vgui_menu_get_item_type(menu, sep) == VGUI_MENU_ITEM_SEPARATOR, "menu: separator type");
	check(vgui_menu_get_item_type(menu, sub_item) == VGUI_MENU_ITEM_SUBMENU, "menu: submenu type");
	check(vgui_menu_get_submenu(menu, sub_item) == submenu, "menu: submenu lookup");
	check(vgui_menu_get_item_checkable(menu, check_item) == 1, "menu: check item checkable");
	check(vgui_menu_get_item_checked(menu, check_item) == 0, "menu: check item starts unchecked");

	vgui_menu_set_item_shortcut(menu, normal, "Ctrl+N");
	check(std::string(vgui_menu_get_item_shortcut(menu, normal)) == "Ctrl+N", "menu: shortcut text");
	vgui_menu_set_item_checked(menu, check_item, 1);
	check(vgui_menu_get_item_checked(menu, check_item) == 1, "menu: set checked");
	vgui_menu_set_item_checked(menu, check_item, 0);

	vgui_item_id sub_child = vgui_menu_add_item(submenu, "Sub action");
	check(sub_child != 0, "menu: add submenu child");
	vgui_menu_on_activate(submenu, on_activate, &cb);

	vgui_menu_open(menu, 100.0f, 100.0f);
	check(vgui_menu_is_open(menu) == 1, "menu: open");
	check(vgui_context_get_open_menu(ui) == menu, "menu: context tracks open menu");
	check(cb.selects == 1, "menu: open callback");
	check(vgui_context_wants_mouse(ui) == 1, "menu: wants mouse while open");
	check(vgui_context_wants_keyboard(ui) == 1, "menu: wants keyboard while open");
	check(vgui_context_wants_text_input(ui) == 0, "menu: does not want text input while open");

	float mx = 0.0f, my = 0.0f, mw = 0.0f, mh = 0.0f;
	vgui_widget_get_rect(menu, &mx, &my, &mw, &mh);
	check(mw >= style.menu.min_width - 0.5f, "menu: minimum width");
	check(mh > 0.0f, "menu: measured height");
	(void)mw;

	float row0 = my + style.menu.padding_y + style.menu.item_height * 0.5f;
	float row1 = row0 + style.menu.item_height;
	float row2 = row1 + style.menu.item_height;
	float row3 = row2 + style.menu.separator_height;

	// Activate the check item.  It toggles and closes the menu by default.
	click_at(ui, mx + 30.0f, row0);
	check(vgui_menu_get_item_checked(menu, check_item) == 1, "menu: click toggles check item");
	check(cb.activates == 1 && cb.last_activate == check_item, "menu: click activates item");
	check(vgui_menu_is_open(menu) == 0, "menu: click closes menu");
	check(vgui_context_get_open_menu(ui) == nullptr, "menu: close clears context");
	check(cb.deselects == 1, "menu: close callback");

	// Open the submenu by clicking its row.
	vgui_menu_open(menu, 100.0f, 100.0f);
	vgui_widget_get_rect(menu, &mx, &my, &mw, &mh);
	row0 = my + style.menu.padding_y + style.menu.item_height * 0.5f;
	row1 = row0 + style.menu.item_height;
	row2 = row1 + style.menu.item_height;
	row3 = row2 + style.menu.separator_height;
	click_at(ui, mx + 30.0f, row3);
	check(vgui_menu_is_open(menu) == 1, "menu: parent stays open for submenu");
	check(vgui_menu_is_open(submenu) == 1, "menu: click opens submenu");
	check(vgui_context_get_open_menu(ui) == menu, "menu: context keeps parent as root");

	float sx = 0.0f, sy = 0.0f, sw = 0.0f, sh = 0.0f;
	vgui_widget_get_rect(submenu, &sx, &sy, &sw, &sh);
	check(sw >= style.menu.min_width - 0.5f, "menu: submenu width");
	(void)sh;
	click_at(ui, sx + 30.0f, sy + style.menu.padding_y + style.menu.item_height * 0.5f);
	check(cb.activates == 2 && cb.last_activate == sub_child, "menu: submenu item activates");
	check(vgui_menu_is_open(submenu) == 0, "menu: submenu closes after activation");
	check(vgui_menu_is_open(menu) == 0, "menu: activation closes the whole chain");

	// Escape closes the whole chain (reopen first).
	vgui_menu_open(menu, 100.0f, 100.0f);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
	check(vgui_menu_is_open(menu) == 0, "menu: escape closes");
	check(vgui_context_get_open_menu(ui) == nullptr, "menu: escape clears context");

	// The keyboard cursor can be positioned explicitly (used by combo boxes)
	// and ignores separators.
	vgui_menu_open(menu, 100.0f, 100.0f);
	vgui_menu_set_cursor(menu, normal);
	check(vgui_menu_get_cursor(menu) == normal, "menu: set cursor");
	vgui_menu_set_cursor(menu, sep);
	check(vgui_menu_get_cursor(menu) == normal, "menu: separator cursor rejected");
	vgui_menu_close(menu);

	// Keyboard navigation: Down moves to the second item, Enter activates it.
	vgui_menu_open(menu, 100.0f, 100.0f);
	int handled = vgui_input_key(ui, VGUI_KEY_DOWN, 1, 0);
	vgui_input_key(ui, VGUI_KEY_DOWN, 0, 0);
	check(handled == 1, "menu: key down handled");
	handled = vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
	check(handled == 1, "menu: enter handled");
	check(cb.activates == 3 && cb.last_activate == normal, "menu: keyboard activates item");
	check(vgui_menu_is_open(menu) == 0, "menu: activation closes keyboard menu");

	// Open below an anchor.
	vgui_widget* anchor = vgui_widget_add(vgui_root(ui), VGUI_BUTTON, "Anchor");
	vgui_widget_set_pos(anchor, 10.0f, 300.0f);
	vgui_widget_set_size(anchor, 120.0f, 32.0f);
	vgui_update(ui, 0.016f);
	vgui_menu_open_below(menu, anchor);
	vgui_widget_get_rect(menu, &mx, &my, &mw, &mh);
	float ax = 0.0f, ay = 0.0f, aw = 0.0f, ah = 0.0f;
	vgui_widget_get_rect(anchor, &ax, &ay, &aw, &ah);
	check(near(mx, ax) && my >= ay + ah - 0.5f, "menu: open below anchor");
	vgui_menu_close(menu);
	(void)mx;
	(void)my;
	(void)mw;
	(void)mh;
	(void)aw;

	// Outside clicks are consumed: the button underneath must not fire.
	int button_clicks = 0;
	vgui_widget_on_event(anchor, on_button_click, &button_clicks);
	vgui_menu_open(menu, 100.0f, 100.0f);
	int down = vgui_input_mouse_down(ui, 1, ax + 10.0f, ay + 10.0f, 1);
	int up = vgui_input_mouse_up(ui, 1, ax + 10.0f, ay + 10.0f, 1);
	check(down == 1 && up == 1, "menu: outside press is consumed");
	check(button_clicks == 0, "menu: outside press does not reach button");
	check(vgui_menu_is_open(menu) == 0, "menu: outside press closes menu");

	// Input clear closes a menu and resets transient state.
	vgui_menu_open(menu, 100.0f, 100.0f);
	vgui_input_clear(ui);
	check(vgui_menu_is_open(menu) == 0, "menu: input clear closes");
	check(vgui_context_get_open_menu(ui) == nullptr, "menu: input clear clears context");

	vgui_menu_clear(menu);
	check(vgui_menu_get_count(menu) == 0, "menu: clear removes items");
	vgui_widget_destroy(menu);
}

static void test_menubar(vgui_context* ui, const vgui_style& style)
{
	vgui_widget* bar = vgui_widget_add(vgui_root(ui), VGUI_MENUBAR, nullptr);
	vgui_widget_set_pos(bar, 20.0f, 20.0f);
	vgui_widget_set_size(bar, 360.0f, 30.0f);
	check(vgui_widget_get_kind(bar) == VGUI_MENUBAR, "menubar: kind");
	check(vgui_menubar_get_count(bar) == 0, "menubar: starts empty");

	vgui_widget* file_menu = vgui_widget_create(ui, VGUI_MENU, nullptr);
	vgui_item_id save = vgui_menu_add_item(file_menu, "Save");
	vgui_widget* edit_menu = vgui_widget_create(ui, VGUI_MENU, nullptr);
	vgui_item_id undo = vgui_menu_add_item(edit_menu, "Undo");
	cb_state cb;
	vgui_menu_on_activate(file_menu, on_activate, &cb);
	vgui_menu_on_activate(edit_menu, on_activate, &cb);

	vgui_item_id file = vgui_menubar_add_menu(bar, "File", file_menu);
	vgui_item_id edit = vgui_menubar_add_menu(bar, "Edit", edit_menu);
	check(file && edit && file != edit, "menubar: add menus");
	check(vgui_menubar_get_count(bar) == 2, "menubar: item count");
	check(vgui_menubar_get_item_at(bar, 0) == file, "menubar: item at index");
	check(std::string(vgui_menubar_get_item_text(bar, file)) == "File", "menubar: title");
	check(vgui_menubar_get_menu(bar, file) == file_menu, "menubar: menu handle");
	check(vgui_widget_get_parent(file_menu) == nullptr, "menubar: popup stays detached");
	check(vgui_widget_get_parent(bar) == vgui_root(ui), "menubar: layout child");

	vgui_layout(ui);
	float fx = 0, fy = 0, fw = 0, fh = 0;
	check(vgui_menubar_get_item_rect(bar, file, &fx, &fy, &fw, &fh) == 1,		"menubar: item rect");
	check(fw > 0.0f && fh > 0.0f && fx >= 20.0f && fy >= 20.0f,		"menubar: item rect is absolute");
	check(vgui_menubar_item_at(bar, fx - 20.0f + fw * 0.5f, fy - 20.0f + fh * 0.5f) == file,		"menubar: local hit test");
	check(vgui_menubar_item_at(bar, -10.0f, -10.0f) == 0, "menubar: outside hit test");

	// Clicking a title opens its popup below the bar.
	click_at(ui, fx + fw * 0.5f, fy + fh * 0.5f);
	check(vgui_menu_is_open(file_menu) == 1, "menubar: click opens menu");
	check(vgui_menubar_get_active(bar) == file, "menubar: click sets active title");
	check(vgui_context_get_open_menu(ui) == file_menu, "menubar: popup is the open menu");

	// Hovering another title switches menus without a click.
	float ex = 0, ey = 0, ew = 0, eh = 0;
	check(vgui_menubar_get_item_rect(bar, edit, &ex, &ey, &ew, &eh) == 1,		"menubar: edit rect");
	vgui_input_mouse_move(ui, ex + ew * 0.5f, ey + eh * 0.5f);
	check(vgui_menu_is_open(edit_menu) == 1, "menubar: hover switches menu");
	check(vgui_menu_is_open(file_menu) == 0, "menubar: previous menu closes on hover");
	check(vgui_menubar_get_active(bar) == edit, "menubar: hover sets active title");

	// Clicking the active title toggles the menu closed.
	click_at(ui, ex + ew * 0.5f, ey + eh * 0.5f);
	check(vgui_menu_is_open(edit_menu) == 0, "menubar: click closes active menu");
	check(vgui_menubar_get_active(bar) == 0, "menubar: closed menu clears active");

	// Arrow keys walk the titles while a menu is open.
	check(vgui_menubar_open_item(bar, edit) == 1, "menubar: open item");
	check(vgui_menubar_get_active(bar) == edit, "menubar: open item sets active");
	int handled = vgui_input_key(ui, VGUI_KEY_RIGHT, 1, 0);
	vgui_input_key(ui, VGUI_KEY_RIGHT, 0, 0);
	check(handled == 1 && vgui_menu_is_open(file_menu), "menubar: right switches title");
	check(vgui_menubar_get_active(bar) == file, "menubar: right active title");
	vgui_input_key(ui, VGUI_KEY_LEFT, 1, 0);
	vgui_input_key(ui, VGUI_KEY_LEFT, 0, 0);
	check(vgui_menu_is_open(edit_menu), "menubar: left switches title");
	check(vgui_menubar_get_active(bar) == edit, "menubar: left active title");

	// Activating a menu item closes the chain and clears the active title.
	float mx = 0, my = 0, mw = 0, mh = 0;
	vgui_widget_get_rect(edit_menu, &mx, &my, &mw, &mh);
	click_at(ui, mx + 20.0f, my + style.menu.padding_y + style.menu.item_height * 0.5f);
	check(cb.activates == 1 && cb.last_activate == undo, "menubar: menu item activates");
	check(vgui_menubar_get_active(bar) == 0, "menubar: activation clears active");
	check(vgui_context_get_open_menu(ui) == nullptr, "menubar: activation closes popup");
	(void)save;
	(void)mw;
	(void)mh;

	// Escape closes and clears the active title.
	check(vgui_menubar_open_item(bar, file) == 1, "menubar: reopen item");
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
	check(vgui_menu_is_open(file_menu) == 0, "menubar: escape closes");
	check(vgui_menubar_get_active(bar) == 0, "menubar: escape clears active");

	// Disabled titles cannot open.
	vgui_menubar_set_item_enabled(bar, edit, 0);
	check(vgui_menubar_get_item_enabled(bar, edit) == 0, "menubar: disable item");
	check(vgui_menubar_open_item(bar, edit) == 0, "menubar: disabled item does not open");
	vgui_menubar_set_item_enabled(bar, edit, 1);

	// An item created without a menu still owns an empty popup.
	vgui_item_id auto_item = vgui_menubar_add_item(bar, "Auto");
	check(auto_item != 0 && vgui_menubar_get_menu(bar, auto_item) != nullptr,		"menubar: add item creates a menu");
	check(vgui_menubar_remove_item(bar, auto_item) == 1, "menubar: remove item");
	check(vgui_menubar_get_count(bar) == 2, "menubar: remove updates count");

	// A popup can only belong to one bar item at a time.
	vgui_widget* temp_menu = vgui_widget_create(ui, VGUI_MENU, nullptr);
	vgui_menu_add_item(temp_menu, "Temp Item");
	vgui_item_id temp = vgui_menubar_add_menu(bar, "Temp", temp_menu);
	check(temp != 0 && vgui_menubar_get_count(bar) == 3, "menubar: add explicit menu");
	check(vgui_menubar_add_menu(bar, "Temp2", temp_menu) == 0,		"menubar: popup cannot be attached twice");

	// Destroying an attached popup removes its title and clears the active state.
	check(vgui_menubar_open_item(bar, temp) == 1, "menubar: open temp menu");
	vgui_widget_destroy(temp_menu);
	vgui_update(ui, 0.016f);
	check(vgui_menubar_get_count(bar) == 2, "menubar: destroyed popup detaches title");
	check(vgui_menubar_get_active(bar) == 0, "menubar: destroyed popup clears active");

	check(vgui_menubar_remove_item(bar, file) == 1, "menubar: remove file menu");
	check(vgui_menubar_get_count(bar) == 1, "menubar: remove file count");
	check(vgui_menubar_get_menu(bar, file) == nullptr, "menubar: removed menu handle is gone");

	vgui_menubar_clear(bar);
	check(vgui_menubar_get_count(bar) == 0, "menubar: clear removes items");
	vgui_widget_destroy(bar);
}

struct key_filter_state
{
	int downs = 0;
	int ups = 0;
	int order[4] = {};
	int order_count = 0;
	int last_key = 0;
};

static int on_key_filter_a(vgui_context*, int key, int down, int, void* user)
{
	key_filter_state* st = (key_filter_state*)user;
	st->order[st->order_count++] = 1;
	if (down) st->downs++;
	else st->ups++;
	st->last_key = key;
	return 0;
}

static int on_key_filter_b(vgui_context*, int key, int down, int, void* user)
{
	key_filter_state* st = (key_filter_state*)user;
	st->order[st->order_count++] = 2;
	if (down) st->downs++;
	else st->ups++;
	st->last_key = key;
	return 1;
}

static void test_key_handlers(vgui_context* ui)
{
	vgui_set_focus(ui, nullptr);
	check(vgui_context_wants_keyboard(ui) == 0, "key handler: no handler, no focus");

	key_filter_state st;
	int token_a = vgui_context_add_key_handler(ui, on_key_filter_a, &st);
	check(token_a > 0, "key handler: register");
	check(vgui_context_wants_keyboard(ui) == 1, "key handler: requests keyboard");

	int handled = vgui_input_key(ui, 'J', 1, 0);
	vgui_input_key(ui, 'J', 0, 0);
	check(handled == 0, "key handler: unconsumed key passes through");
	check(st.downs == 1 && st.ups == 1, "key handler: sees down and up");
	check(st.last_key == 'J', "key handler: receives key code");

	int token_b = vgui_context_add_key_handler(ui, on_key_filter_b, &st);
	check(token_b > 0 && token_b != token_a, "key handler: second token");
	st.order_count = 0;
	handled = vgui_input_key(ui, 'K', 1, VGUI_MOD_CTRL);
	vgui_input_key(ui, 'K', 0, VGUI_MOD_CTRL);
	check(handled == 1, "key handler: last registered consumes");
	check(st.order_count >= 1 && st.order[0] == 2, "key handler: reverse registration order");

	vgui_context_remove_key_handler(ui, token_b);
	st.order_count = 0;
	handled = vgui_input_key(ui, 'K', 1, VGUI_MOD_CTRL);
	vgui_input_key(ui, 'K', 0, VGUI_MOD_CTRL);
	check(handled == 0 && st.order_count >= 1 && st.order[0] == 1,		"key handler: removal restores previous handler");

	vgui_context_remove_key_handler(ui, token_a);
	vgui_context_remove_key_handler(ui, token_a);
	check(vgui_context_wants_keyboard(ui) == 0, "key handler: removal drops keyboard request");
	handled = vgui_input_key(ui, 'J', 1, 0);
	check(handled == 0, "key handler: no handlers after removal");
}

static void test_texture_image(vgui_context* ui)
{
	uint32_t pixels[4] = { 0xFFFFFFFFu, 0xFF00FF00u, 0xFFFF0000u, 0xFF0000FFu };
	vgui_texture_desc desc = {};
	desc.width = 2;
	desc.height = 2;
	desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	desc.pixels = pixels;
	vgui_texture* tex = vgui_texture_create(ui, &desc);
	check(tex != nullptr, "texture: create");
	check(vgui_texture_get_width(tex) == 2 && vgui_texture_get_height(tex) == 2,		"texture: size");

	uint8_t bgra[2 * 16] = {};
	vgui_texture_desc update = {};
	update.width = 3;
	update.height = 2;
	update.stride = 16;
	update.format = VGUI_TEXTURE_FORMAT_BGRA8;
	update.pixels = bgra;
	check(vgui_texture_update(tex, &update) == 1, "texture: update with stride");
	check(vgui_texture_get_width(tex) == 3 && vgui_texture_get_height(tex) == 2,		"texture: updated size");

	vgui_texture_desc empty = {};
	empty.width = 4;
	empty.height = 1;
	empty.format = VGUI_TEXTURE_FORMAT_RGBA8;
	vgui_texture* empty_tex = vgui_texture_create(ui, &empty);
	check(empty_tex != nullptr && vgui_texture_get_width(empty_tex) == 4,		"texture: empty data is valid");

	vgui_texture_desc bad = {};
	bad.width = 0;
	bad.height = 1;
	bad.format = VGUI_TEXTURE_FORMAT_RGBA8;
	check(vgui_texture_create(ui, &bad) == nullptr, "texture: rejects zero width");
	bad.width = 1;
	bad.format = (vgui_texture_format)99;
	check(vgui_texture_create(ui, &bad) == nullptr, "texture: rejects bad format");

	vgui_widget* image = vgui_widget_add(vgui_root(ui), VGUI_IMAGE, nullptr);
	check(image && vgui_widget_get_kind(image) == VGUI_IMAGE, "image: create kind");
	vgui_widget_set_size(image, 120.0f, 80.0f);
	vgui_image_set_texture(image, tex);
	vgui_image_set_source(image, 0, 0, 2, 2);
	vgui_image_set_fit(image, VGUI_IMAGE_FIT_CONTAIN);
	vgui_image_set_tint(image, 0xFF80C0FFu);
	vgui_image_set_flip(image, 1, 1);
	vgui_image_set_pixel_snap(image, 1);

	float x = 0, y = 0, w = 0, h = 0;
	vgui_widget_get_rect(image, &x, &y, &w, &h);
	check(near(w, 120.0f) && near(h, 80.0f), "image: requested size");

	// With an explicit size cleared, a textured image adopts its source size.
	vgui_widget_set_size(image, 0.0f, 0.0f);
	vgui_layout(ui);
	vgui_widget_get_rect(image, &x, &y, &w, &h);
	check(near(w, 2.0f) && near(h, 2.0f), "image: auto size uses source dimensions");

	// A texture update that changes dimensions must dirty layout for auto-size
	// images even without touching the widget.
	vgui_image_set_source(image, 0, 0, 0, 0);
	uint8_t larger[4 * 3 * 4] = {};
	vgui_texture_desc larger_desc = {};
	larger_desc.width = 4;
	larger_desc.height = 3;
	larger_desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	larger_desc.pixels = larger;
	check(vgui_texture_update(tex, &larger_desc) == 1, "texture: grow update");
	vgui_layout(ui);
	vgui_widget_get_rect(image, &x, &y, &w, &h);
	check(near(w, 4.0f) && near(h, 3.0f), "image: auto size follows texture updates");

	// The image retains the texture.  Destroying the caller's reference must
	// not invalidate the widget binding.
	vgui_texture_destroy(tex);
	vgui_image_set_texture(image, nullptr);
	vgui_texture_destroy(empty_tex);
	vgui_widget_destroy(image);
}

static vgui_widget* add_wrap_child(vgui_widget* panel, const char* id,
	float x, float y, float w, float h)
{
	vgui_widget* child = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_id(child, id);
	vgui_widget_set_pos(child, x, y);
	vgui_widget_set_size(child, w, h);
	return child;
}

static void test_wrap(vgui_context* ui)
{
	vgui_widget* panel = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_layout(panel, VGUI_LAYOUT_WRAP);
	vgui_widget_set_padding(panel, 0, 0, 0, 0);
	vgui_widget_set_gap(panel, 10.0f);
	vgui_widget_set_size(panel, 100.0f, 100.0f);
	vgui_widget_set_align_items(panel, VGUI_ALIGN_START);
	vgui_widget_set_align_content(panel, VGUI_ALIGN_CONTENT_START);

	vgui_widget* a = add_wrap_child(panel, "wrap-a", 0, 0, 30, 20);
	vgui_widget* b = add_wrap_child(panel, "wrap-b", 0, 0, 30, 20);
	vgui_widget* c = add_wrap_child(panel, "wrap-c", 0, 0, 30, 20);
	vgui_widget* d = add_wrap_child(panel, "wrap-d", 0, 0, 30, 20);

	vgui_layout(ui);
	float ax = 0, ay = 0, bx = 0, by = 0, cx = 0, cy = 0, dx = 0, dy = 0;
	vgui_widget_get_rect(a, &ax, &ay, nullptr, nullptr);
	vgui_widget_get_rect(b, &bx, &by, nullptr, nullptr);
	vgui_widget_get_rect(c, &cx, &cy, nullptr, nullptr);
	vgui_widget_get_rect(d, &dx, &dy, nullptr, nullptr);
	check(near(ax, 0) && near(ay, 0) && near(bx, 40) && near(by, 0),		"wrap: first line positions");
	check(near(cx, 0) && near(cy, 30) && near(dx, 40) && near(dy, 30),		"wrap: second line positions");

	// Three 25px items plus two 10px gaps fit exactly in 95px, so they must
	// stay on one line even though the trailing-gap approximation is used.
	vgui_widget* exact = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_layout(exact, VGUI_LAYOUT_WRAP);
	vgui_widget_set_padding(exact, 0, 0, 0, 0);
	vgui_widget_set_gap(exact, 10.0f);
	vgui_widget_set_size(exact, 100.0f, 40.0f);
	vgui_widget* e1 = add_wrap_child(exact, "wrap-e1", 0, 0, 25, 20);
	vgui_widget* e2 = add_wrap_child(exact, "wrap-e2", 0, 0, 25, 20);
	vgui_widget* e3 = add_wrap_child(exact, "wrap-e3", 0, 0, 25, 20);
	vgui_layout(ui);
	float e1x = 0, e1y = 0, e2x = 0, e2y = 0, e3x = 0, e3y = 0;
	vgui_widget_get_rect(e1, &e1x, &e1y, nullptr, nullptr);
	vgui_widget_get_rect(e2, &e2x, &e2y, nullptr, nullptr);
	vgui_widget_get_rect(e3, &e3x, &e3y, nullptr, nullptr);
	check(near(e1x, 0) && near(e2x, 35) && near(e3x, 70) &&
		near(e1y, 0) && near(e2y, 0) && near(e3y, 0),		"wrap: gap-aware line breaking");
	vgui_widget_destroy(exact);

	// Center the single line horizontally and vertically.
	vgui_widget_set_size(panel, 120.0f, 100.0f);
	vgui_widget_set_justify(panel, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_align_content(panel, VGUI_ALIGN_CONTENT_CENTER);
	vgui_widget_set_align_items(panel, VGUI_ALIGN_CENTER);
	vgui_widget_set_visible(c, 0);
	vgui_widget_set_visible(d, 0);
	vgui_layout(ui);
	vgui_widget_get_rect(a, &ax, &ay, nullptr, nullptr);
	vgui_widget_get_rect(b, &bx, &by, nullptr, nullptr);
	check(near(ax, 25) && near(bx, 65) && near(ay, 40) && near(by, 40),		"wrap: center justify and align-content");

	// Grow consumes the remaining line width.
	vgui_widget_set_justify(panel, VGUI_JUSTIFY_START);
	vgui_widget_set_visible(a, 1);
	vgui_widget_set_visible(b, 1);
	vgui_widget_set_visible(c, 0);
	vgui_widget_set_visible(d, 0);
	vgui_widget_set_gap(panel, 10.0f);
	vgui_widget_set_grow(a, 1.0f);
	vgui_layout(ui);
	float aw = 0, bw = 0;
	vgui_widget_get_rect(a, nullptr, nullptr, &aw, nullptr);
	vgui_widget_get_rect(b, nullptr, nullptr, &bw, nullptr);
	check(near(aw, 80.0f) && near(bw, 30.0f), "wrap: grow distributes free width");

	// align-content stretch grows the line, and auto-height children with
	// align-items stretch fill the stretched line.
	vgui_widget_set_grow(a, 0.0f);
	vgui_widget_set_size(a, 30.0f, 0.0f);
	vgui_widget_set_size(b, 30.0f, 0.0f);
	vgui_widget_set_align_items(panel, VGUI_ALIGN_STRETCH);
	vgui_widget_set_align_content(panel, VGUI_ALIGN_CONTENT_STRETCH);
	vgui_layout(ui);
	float ah = 0, bh = 0;
	vgui_widget_get_rect(a, nullptr, nullptr, nullptr, &ah);
	vgui_widget_get_rect(b, nullptr, nullptr, nullptr, &bh);
	check(near(ah, 100.0f) && near(bh, 100.0f),		"wrap: align-content stretch stretches auto-height children");

	vgui_widget_destroy(panel);
}

static void test_radio_groups(vgui_context* ui)
{
	vgui_widget* panel = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget* nested = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	value_cb callbacks;
	auto add_radio = [&](vgui_widget* parent, const char* group) {
		vgui_widget* radio = vgui_widget_add(parent, VGUI_RADIO, nullptr);
		vgui_widget_on_value(radio, on_value_changed, &callbacks);
		vgui_widget_on_event(radio, [](vgui_widget*, const vgui_event* event, void* user) {
			if (event->type == VGUI_EVENT_VALUE_CHANGED) ++((value_cb*)user)->changes;
		}, &callbacks);
		if (group) vgui_radio_set_group(radio, group);
		return radio;
	};
	char name[] = "Choice";
	vgui_widget* named1 = add_radio(panel, name);
	name[0] = 'c'; // the radio owns a copy of "Choice"
	vgui_widget* named2 = add_radio(panel, "Choice");
	vgui_widget* other_name = add_radio(panel, name);
	vgui_widget* unnamed1 = add_radio(panel, nullptr);
	vgui_widget* unnamed2 = add_radio(panel, "");
	vgui_widget* other_parent = add_radio(nested, "Choice");
	vgui_widget* checkbox = vgui_widget_add(panel, VGUI_CHECKBOX, nullptr);
	vgui_radio_set_group(checkbox, "Choice");
	vgui_widget_set_checked(checkbox, 1);

	vgui_widget_set_checked(named1, 1);
	vgui_widget_set_value(other_name, 1.0f);
	vgui_widget_set_checked(unnamed1, 1);
	vgui_widget_set_checked(other_parent, 1);
	check(vgui_widget_get_checked(named1) && vgui_widget_get_checked(other_name) &&
		vgui_widget_get_checked(unnamed1) && vgui_widget_get_checked(other_parent),
		"radio groups: exact names, the default group, and different parents are independent");

	vgui_widget_set_value(named2, 0.5f);
	check(vgui_widget_get_checked(named2) && !vgui_widget_get_checked(named1) &&
		vgui_widget_get_checked(other_name) && vgui_widget_get_checked(unnamed1) &&
		vgui_widget_get_checked(other_parent) && vgui_widget_get_checked(checkbox),
		"radio groups: value setter unchecks only same-name radios with the same parent");
	vgui_widget_set_checked(unnamed2, 1);
	check(vgui_widget_get_checked(unnamed2) && !vgui_widget_get_checked(unnamed1) &&
		vgui_widget_get_checked(named2), "radio groups: empty and unset names share the legacy group");

	const uint64_t revision = vgui_context_paint_revision(ui);
	vgui_radio_set_group(named2, "choice");
	check(vgui_widget_get_checked(named2) && !vgui_widget_get_checked(other_name) &&
		vgui_widget_get_checked(unnamed2) && vgui_widget_get_checked(other_parent),
		"radio groups: moving a checked radio makes it the selection in the destination group");
	check(vgui_context_paint_revision(ui) > revision,
		"radio groups: unchecking the destination peer schedules a repaint");

	vgui_radio_set_group(named2, nullptr);
	check(vgui_widget_get_checked(named2) && !vgui_widget_get_checked(unnamed2),
		"radio groups: NULL resets a checked radio to the legacy group");
	vgui_radio_set_group(named1, "");
	check(!vgui_widget_get_checked(named1) && vgui_widget_get_checked(named2),
		"radio groups: moving an unchecked radio leaves the destination selection intact");
	vgui_widget_set_value(named2, 0.0f);
	check(!vgui_widget_get_checked(named2) && !vgui_widget_get_checked(named1),
		"radio groups: programmatic deselection need not select another radio");
	check(callbacks.changes == 0, "radio groups: programmatic value and group changes are silent");

	vgui_widget_destroy(panel);
}

static void test_splitter(vgui_context* ui)
{
	vgui_widget* splitter = vgui_widget_add(vgui_root(ui), VGUI_SPLITTER, nullptr);
	vgui_widget_set_pos(splitter, 20.0f, 20.0f);
	vgui_widget_set_size(splitter, 400.0f, 300.0f);
	vgui_splitter_set_sash_size(splitter, 4.0f);
	vgui_splitter_set_ratio(splitter, 0.25f);

	vgui_widget* left = vgui_widget_add(splitter, VGUI_PANEL, nullptr);
	vgui_widget* right = vgui_widget_add(splitter, VGUI_PANEL, nullptr);
	value_cb cb;
	vgui_widget_on_value(splitter, on_value_changed, &cb);

	vgui_layout(ui);
	float lx = 0, ly = 0, lw = 0, lh = 0;
	float rx = 0, ry = 0, rw = 0, rh = 0;
	vgui_widget_get_rect(left, &lx, &ly, &lw, &lh);
	vgui_widget_get_rect(right, &rx, &ry, &rw, &rh);
	check(near(lw, 99.0f) && near(lh, 300.0f), "splitter: horizontal ratio");
	check(near(rx, lx + lw + 4.0f) && near(rw, 297.0f), "splitter: sash separates panes");

	vgui_widget_set_min_size(left, 150.0f, 0.0f);
	vgui_splitter_set_ratio(splitter, 0.1f);
	vgui_layout(ui);
	vgui_widget_get_rect(left, nullptr, nullptr, &lw, nullptr);
	check(near(lw, 150.0f), "splitter: minimum width clamps ratio");

	vgui_widget_set_min_size(left, 0.0f, 0.0f);
	vgui_splitter_set_ratio(splitter, 0.0f);
	vgui_layout(ui);
	vgui_widget_get_rect(left, nullptr, nullptr, &lw, nullptr);
	vgui_widget_get_rect(right, nullptr, nullptr, &rw, nullptr);
	check(near(lw, 0.0f) && near(rw, 396.0f), "splitter: zero ratio collapses first pane");

	vgui_splitter_set_ratio(splitter, 1.0f);
	vgui_layout(ui);
	vgui_widget_get_rect(left, nullptr, nullptr, &lw, nullptr);
	vgui_widget_get_rect(right, nullptr, nullptr, &rw, nullptr);
	check(near(lw, 396.0f) && near(rw, 0.0f), "splitter: full ratio collapses second pane");

	vgui_splitter_set_ratio(splitter, 0.25f);
	vgui_layout(ui);
	vgui_widget_get_rect(left, &lx, &ly, &lw, &lh);

	float sash_x = lx + lw;
	vgui_input_mouse_move(ui, sash_x + 2.0f, ly + 20.0f);
	vgui_input_mouse_down(ui, 1, sash_x + 2.0f, ly + 20.0f, 1);
	vgui_input_mouse_move(ui, sash_x + 102.0f, ly + 20.0f);
	vgui_input_mouse_up(ui, 1, sash_x + 102.0f, ly + 20.0f, 1);
	vgui_layout(ui);
	vgui_widget_get_rect(left, &lx, &ly, &lw, &lh);
	check(lw > 180.0f, "splitter: dragging sash resizes panes");
	check(cb.changes >= 1 && cb.last > 0.4f, "splitter: drag notifies value callback");

	float new_sash = lx + lw;
	click_at(ui, new_sash + 2.0f, ly + 20.0f, 2);
	vgui_layout(ui);
	vgui_widget_get_rect(left, nullptr, nullptr, &lw, nullptr);
	check(near(lw, 198.0f) && near(vgui_splitter_get_ratio(splitter), 0.5f),		"splitter: double-click resets ratio");

	vgui_splitter_set_vertical(splitter, 1);
	vgui_splitter_set_ratio(splitter, 0.5f);
	vgui_layout(ui);
	vgui_widget_get_rect(left, &lx, &ly, &lw, &lh);
	vgui_widget_get_rect(right, &rx, &ry, &rw, &rh);
	check(near(lh, 148.0f) && near(rh, 148.0f), "splitter: vertical ratio");
	check(near(ry, ly + lh + 4.0f), "splitter: vertical sash separates panes");

	vgui_widget_set_min_size(left, 0.0f, 120.0f);
	vgui_splitter_set_ratio(splitter, 0.1f);
	vgui_layout(ui);
	vgui_widget_get_rect(left, nullptr, nullptr, nullptr, &lh);
	check(near(lh, 120.0f), "splitter: minimum height clamps ratio");

	vgui_widget_destroy(splitter);

	// Nested splitters are ordinary children and keep their own sash/ratio.
	vgui_widget* outer = vgui_widget_add(vgui_root(ui), VGUI_SPLITTER, nullptr);
	vgui_widget_set_pos(outer, 450.0f, 20.0f);
	vgui_widget_set_size(outer, 300.0f, 300.0f);
	vgui_splitter_set_sash_size(outer, 4.0f);
	vgui_splitter_set_ratio(outer, 0.5f);
	vgui_widget* inner = vgui_widget_add(outer, VGUI_SPLITTER, nullptr);
	vgui_splitter_set_sash_size(inner, 4.0f);
	vgui_splitter_set_ratio(inner, 0.5f);
	vgui_widget* inner_left = vgui_widget_add(inner, VGUI_PANEL, nullptr);
	vgui_widget* inner_right = vgui_widget_add(inner, VGUI_PANEL, nullptr);
	vgui_widget_add(outer, VGUI_PANEL, nullptr);
	vgui_layout(ui);

	float ix = 0, iy = 0, iw = 0, ih = 0;
	float ilw = 0, irw = 0;
	vgui_widget_get_rect(inner, &ix, &iy, &iw, &ih);
	vgui_widget_get_rect(inner_left, nullptr, nullptr, &ilw, nullptr);
	vgui_widget_get_rect(inner_right, nullptr, nullptr, &irw, nullptr);
	check(near(iw, 148.0f) && near(ih, 300.0f), "splitter: nested pane size");
	check(near(ilw, 72.0f) && near(irw, 72.0f), "splitter: nested ratio and sash");

	vgui_widget_destroy(outer);
}

struct scroll_probe
{
	int calls = 0;
	float x = 0.0f;
	float y = 0.0f;
};

static void on_panel_scroll(vgui_widget* widget, float x, float y, void* user)
{
	(void)widget;
	auto* probe = static_cast<scroll_probe*>(user);
	if (!probe) return;
	probe->calls++;
	probe->x = x;
	probe->y = y;
}

static void test_scroll_listener(vgui_context* ui)
{
	vgui_widget* panel = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_pos(panel, 20.0f, 20.0f);
	vgui_widget_set_size(panel, 200.0f, 100.0f);
	vgui_panel_set_scrollable(panel, 0, 1);
	vgui_widget* content = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_size(content, 200.0f, 400.0f);
	vgui_layout(ui);

	scroll_probe probe;
	vgui_panel_set_scroll_listener(panel, on_panel_scroll, &probe);
	vgui_panel_set_scroll(panel, 0.0f, 30.0f);
	check(probe.calls == 1 && near(probe.x, 0.0f) && near(probe.y, 30.0f),		"scroll listener: programmatic scroll");

	vgui_panel_scroll_by(panel, 0.0f, 10.0f);
	check(probe.calls == 2 && near(probe.y, 40.0f), "scroll listener: scroll_by");

	vgui_input_mouse_move(ui, 120.0f, 70.0f);
	vgui_input_mouse_wheel(ui, 0.0f, -1.0f);
	check(probe.calls == 3 && probe.y > 40.0f, "scroll listener: wheel");

	vgui_panel_set_scroll_listener(panel, nullptr, nullptr);
	vgui_panel_set_scroll(panel, 0.0f, 0.0f);
	check(probe.calls == 3, "scroll listener: removal");

	vgui_widget_destroy(panel);
}

static void test_tabview(vgui_context* ui)
{
	vgui_widget* tabs = vgui_widget_add(vgui_root(ui), VGUI_TABVIEW, nullptr);
	vgui_widget_set_pos(tabs, 20.0f, 360.0f);
	vgui_widget_set_size(tabs, 340.0f, 220.0f);
	vgui_tab_set_tab_height(tabs, 28.0f);

	tab_cb cb;
	tab_event_cb ecb;
	vgui_tab_on_select(tabs, on_tab_select, &cb);
	vgui_tab_on_close(tabs, on_tab_close, &cb);
	vgui_widget_on_event(tabs, on_tab_event, &ecb);

	vgui_widget* pa = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget* pb = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget* pc = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_item_id ida = vgui_tab_add(tabs, "Alpha", pa);
	vgui_item_id idb = vgui_tab_add(tabs, "Beta", pb);
	vgui_item_id idc = vgui_tab_add(tabs, "Gamma", pc);
	check(ida && idb && idc && ida != idb && idb != idc, "tab: add assigns unique ids");
	check(vgui_tab_get_count(tabs) == 3, "tab: count after add");
	check(vgui_tab_get_at(tabs, 1) == idb && vgui_tab_get_index(tabs, idc) == 2,		"tab: stable order and index");
	check(std::string(vgui_tab_get_title(tabs, idb)) == "Beta", "tab: title");
	check(vgui_tab_get_active(tabs) == ida, "tab: first tab is active");
	check(vgui_widget_get_parent(pa) == tabs, "tab: page is attached");
	check(vgui_widget_get_visible(pa) == 1 && vgui_widget_get_visible(pb) == 0,		"tab: only active page is visible");

	vgui_layout(ui);
	float px = 0, py = 0, pw = 0, ph = 0;
	vgui_widget_get_rect(pa, &px, &py, &pw, &ph);
	check(pw > 0.0f && ph > 0.0f, "tab: active page is laid out");

	float ax = 0, ay = 0, aw = 0, ah = 0;
	float bx = 0, by = 0, bw = 0, bh = 0;
	float cx = 0, cy = 0, cw = 0, ch = 0;
	check(vgui_tab_get_rect(tabs, ida, &ax, &ay, &aw, &ah) &&
		vgui_tab_get_rect(tabs, idb, &bx, &by, &bw, &bh) &&
		vgui_tab_get_rect(tabs, idc, &cx, &cy, &cw, &ch),		"tab: get-rect returns tab geometry");

	vgui_input_mouse_move(ui, ax + aw * 0.5f, ay + ah * 0.5f);
	vgui_input_mouse_down(ui, 3, ax + aw * 0.5f, ay + ah * 0.5f, 1);
	vgui_input_mouse_up(ui, 3, ax + aw * 0.5f, ay + ah * 0.5f, 1);
	check(ecb.right_downs == 1 && ecb.item == ida,		"tab: right-click emits item event for host menu");

	check(vgui_tab_set_active(tabs, idb) == 1, "tab: set active");
	check(cb.selects == 1 && cb.last_select == idb, "tab: select callback");
	vgui_layout(ui);
	check(vgui_widget_get_visible(pa) == 0 && vgui_widget_get_visible(pb) == 1,		"tab: switching hides old page");

	click_at(ui, ax + aw * 0.5f, ay + ah * 0.5f);
	check(vgui_tab_get_active(tabs) == ida && cb.selects == 2,		"tab: mouse click changes active tab");

	vgui_tab_set_enabled(tabs, idb, 0);
	click_at(ui, bx + bw * 0.5f, by + bh * 0.5f);
	check(vgui_tab_get_active(tabs) == ida && cb.selects == 2,		"tab: disabled tab cannot be activated");
	vgui_tab_set_enabled(tabs, idb, 1);

	vgui_tab_set_unsaved(tabs, idb, 1);
	check(vgui_tab_get_unsaved(tabs, idb) == 1, "tab: unsaved marker");
	vgui_tab_set_closeable(tabs, idb, 0);
	vgui_layout(ui);
	vgui_tab_get_rect(tabs, idb, &bx, &by, &bw, &bh);
	click_at(ui, bx + bw - 14.0f, by + bh * 0.5f);
	check(vgui_tab_get_active(tabs) == idb && cb.closes == 0,		"tab: non-closeable tab has no close hit");
	vgui_tab_set_closeable(tabs, idb, 1);

	vgui_layout(ui);
	vgui_tab_get_rect(tabs, idc, &cx, &cy, &cw, &ch);
	click_at(ui, cx + cw - 14.0f, cy + ch * 0.5f);
	check(cb.closes == 1 && cb.last_close == idc, "tab: close callback");
	check(vgui_tab_get_count(tabs) == 2 && vgui_tab_get_page(tabs, idc) == nullptr,		"tab: close removes page");

	vgui_set_focus(ui, tabs);
	int handled = vgui_input_key(ui, VGUI_KEY_RIGHT, 1, 0);
	vgui_input_key(ui, VGUI_KEY_RIGHT, 0, 0);
	check(handled == 1 && vgui_tab_get_active(tabs) == ida,		"tab: keyboard right wraps to next tab");
	vgui_input_key(ui, VGUI_KEY_LEFT, 1, 0);
	vgui_input_key(ui, VGUI_KEY_LEFT, 0, 0);
	check(vgui_tab_get_active(tabs) == idb, "tab: keyboard left selects previous tab");

	// Drag the first tab over the second to reorder.  The click selects it,
	// while the move past the midpoint commits the new order.
	vgui_layout(ui);
	vgui_tab_get_rect(tabs, ida, &ax, &ay, &aw, &ah);
	vgui_tab_get_rect(tabs, idb, &bx, &by, &bw, &bh);
	vgui_input_mouse_move(ui, ax + aw * 0.5f, ay + ah * 0.5f);
	vgui_input_mouse_down(ui, 1, ax + aw * 0.5f, ay + ah * 0.5f, 1);
	vgui_input_mouse_move(ui, bx + bw * 0.75f, by + bh * 0.5f);
	vgui_input_mouse_up(ui, 1, bx + bw * 0.75f, by + bh * 0.5f, 1);
	check(vgui_tab_get_at(tabs, 0) == idb && vgui_tab_get_at(tabs, 1) == ida,		"tab: dragging reorders tabs");

	// Add enough tabs to overflow and scroll the strip with the wheel.
	vgui_tab_add(tabs, "Delta", vgui_widget_create(ui, VGUI_PANEL, nullptr));
	vgui_tab_add(tabs, "Epsilon", vgui_widget_create(ui, VGUI_PANEL, nullptr));
	vgui_item_id idf = vgui_tab_add(tabs, "Zeta", vgui_widget_create(ui, VGUI_PANEL, nullptr));
	vgui_layout(ui);
	float fx0 = 0, fy0 = 0, fw0 = 0, fh0 = 0;
	vgui_tab_get_rect(tabs, idf, &fx0, &fy0, &fw0, &fh0);
	float tab_x = 0, tab_y = 0, tab_w = 0, tab_h = 0;
	vgui_widget_get_rect(tabs, &tab_x, &tab_y, &tab_w, &tab_h);
	vgui_input_mouse_move(ui, tab_x + 10.0f, tab_y + 5.0f);
	vgui_input_mouse_wheel(ui, 0.0f, -1.0f);
	vgui_layout(ui);
	float fx1 = 0, fy1 = 0, fw1 = 0, fh1 = 0;
	vgui_tab_get_rect(tabs, idf, &fx1, &fy1, &fw1, &fh1);
	check(fx1 < fx0 - 1.0f, "tab: wheel scrolls overflowing tab strip");

	handled = vgui_input_key(ui, 'W', 1, VGUI_MOD_CTRL);
	vgui_input_key(ui, 'W', 0, VGUI_MOD_CTRL);
	check(handled == 1 && cb.closes == 2, "tab: ctrl+w closes active tab");
	check(vgui_tab_get_count(tabs) == 4, "tab: close keeps remaining tabs");

	vgui_widget_destroy(tabs);
}

/* ------------------------------- tooltip --------------------------------- */

struct tooltip_virtual_rows
{
	int count = 4;
};

static int tip_rows_count(void* user)
{
	return ((tooltip_virtual_rows*)user)->count;
}

static int tip_rows_info(void* user, int index, const char** text, const char** detail,
	void** item_user)
{
	(void)user;
	static char buf[32];
	std::snprintf(buf, sizeof(buf), "row %d", index);
	if (text) *text = buf;
	if (detail) *detail = nullptr;
	if (item_user) *item_user = nullptr;
	return 1;
}

static vgui_item_id tip_rows_id(void* user, int index)
{
	(void)user;
	return (vgui_item_id)(index + 1);
}

static int tip_rows_index(void* user, vgui_item_id item)
{
	(void)user;
	return item >= 1 ? (int)item - 1 : -1;
}

static const char* tip_rows_tooltip(void* user, int index)
{
	(void)user;
	static char buf[40];
	std::snprintf(buf, sizeof(buf), "virtual row help %d", index);
	return buf;
}

static int g_tooltip_provider_calls = 0;

static const char* tooltip_provider(vgui_widget*, void* user)
{
	g_tooltip_provider_calls++;
	return (const char*)user;
}

static void test_tooltip(vgui_context* ui, const vgui_style& base)
{
	vgui_style style = base;
	style.tooltip.delay = 0.2f;
	vgui_context_set_style(ui, &style);

	vgui_widget* tip = vgui_widget_add(vgui_root(ui), VGUI_BUTTON, "Tip");
	vgui_widget_set_pos(tip, 560.0f, 600.0f);
	vgui_widget_set_size(tip, 120.0f, 30.0f);
	vgui_widget_set_tooltip(tip, "Static help");
	check(std::string(vgui_widget_get_tooltip(tip)) == "Static help",		"tooltip: static text stored");

	vgui_layout(ui);
	float tx = 0, ty = 0, tw = 0, th = 0;
	vgui_widget_get_rect(tip, &tx, &ty, &tw, &th);
	(void)tw;
	(void)th;

	// Delay: hovering does not show immediately, update() starts the timer.
	vgui_input_mouse_move(ui, tx + 30.0f, ty + 15.0f);
	vgui_update(ui, 0.1f);
	check(vgui_context_tooltip_visible(ui) == 0,		"tooltip: hidden before the hover delay elapses");
	vgui_update(ui, 0.15f);
	check(vgui_context_tooltip_visible(ui) == 1,		"tooltip: appears after the hover delay");
	check(std::string(vgui_context_tooltip_text(ui)) == "Static help",		"tooltip: reports its text");
	check(vgui_context_tooltip_owner(ui) == tip,		"tooltip: reports its owner widget");

	float rx = 0, ry = 0, rw = 0, rh = 0;
	check(vgui_context_tooltip_rect(ui, &rx, &ry, &rw, &rh) == 1,		"tooltip: rect is available while visible");
	check(near(rx, tx + 30.0f + style.tooltip.pointer_offset_x) &&
		near(ry, ty + 15.0f + style.tooltip.pointer_offset_y),		"tooltip: pointer anchor uses the configured offset");
	check(rw > 0.0f && rh > 0.0f, "tooltip: measured rect is non-empty");

	// Leaving the widget hides the overlay immediately.
	vgui_input_mouse_move(ui, 10.0f, 690.0f);
	check(vgui_context_tooltip_visible(ui) == 0,		"tooltip: moving away hides immediately");

	// Provider callbacks take precedence over the static text.
	g_tooltip_provider_calls = 0;
	vgui_widget_set_tooltip_provider(tip, tooltip_provider, (void*)"Dynamic help");
	vgui_input_mouse_move(ui, tx + 30.0f, ty + 15.0f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_visible(ui) &&
		std::string(vgui_context_tooltip_text(ui)) == "Dynamic help",		"tooltip: provider text is used");
	check(g_tooltip_provider_calls > 0, "tooltip: provider is invoked");
	vgui_widget_set_tooltip_provider(tip, nullptr, nullptr);

	// Keyboard input dismisses the overlay but pointer movement re-arms it.
	vgui_input_key(ui, 'A', 1, 0);
	vgui_input_key(ui, 'A', 0, 0);
	check(vgui_context_tooltip_visible(ui) == 0,		"tooltip: key input hides the overlay");
	vgui_input_mouse_move(ui, tx + 40.0f, ty + 15.0f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_visible(ui) == 1,		"tooltip: pointer movement re-arms after input");

	// Explicit hide cancels the hover until the pointer moves again.
	vgui_context_hide_tooltip(ui);
	check(vgui_context_tooltip_visible(ui) == 0,		"tooltip: explicit hide");
	vgui_update(ui, 0.3f);
	check(vgui_context_tooltip_visible(ui) == 0,		"tooltip: explicit hide is not undone by update");

	// Disabled widgets show tooltips by default, and can opt out.
	vgui_widget_set_enabled(tip, 0);
	vgui_input_mouse_move(ui, 10.0f, 690.0f);
	vgui_input_mouse_move(ui, tx + 30.0f, ty + 15.0f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_visible(ui) == 1,		"tooltip: disabled widget shows help by default");
	vgui_widget_set_tooltip_when_disabled(tip, 0);
	vgui_context_hide_tooltip(ui);
	vgui_input_mouse_move(ui, 10.0f, 690.0f);
	vgui_input_mouse_move(ui, tx + 30.0f, ty + 15.0f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_visible(ui) == 0,		"tooltip: disabled widget can suppress help");
	vgui_widget_set_enabled(tip, 1);
	vgui_widget_set_tooltip_when_disabled(tip, 1);

	// Widget anchor: centred below the control.
	vgui_widget_set_tooltip_anchor(tip, VGUI_TOOLTIP_ANCHOR_WIDGET);
	vgui_input_mouse_move(ui, 10.0f, 690.0f);
	vgui_input_mouse_move(ui, tx + 30.0f, ty + 15.0f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_rect(ui, &rx, &ry, &rw, &rh) == 1,		"tooltip: widget anchor visible");
	check(ry >= ty + th + style.tooltip.widget_gap - 0.1f,		"tooltip: widget anchor sits below the control");
	check(near(rx, tx + (120.0f - rw) * 0.5f),		"tooltip: widget anchor is horizontally centred");

	// A control near the bottom edge flips the tooltip above itself.
	vgui_widget* low = vgui_widget_add(vgui_root(ui), VGUI_BUTTON, "Low");
	vgui_widget_set_pos(low, 560.0f, 655.0f);
	vgui_widget_set_size(low, 120.0f, 26.0f);
	vgui_widget_set_tooltip(low, "Low help");
	vgui_widget_set_tooltip_anchor(low, VGUI_TOOLTIP_ANCHOR_WIDGET);
	vgui_layout(ui);
	float lx = 0, ly = 0, lw = 0, lh = 0;
	vgui_widget_get_rect(low, &lx, &ly, &lw, &lh);
	vgui_input_mouse_move(ui, lx + 40.0f, ly + 13.0f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_rect(ui, &rx, &ry, &rw, &rh) == 1,		"tooltip: edge anchor visible");
	check(ry + rh <= 700.0f - style.tooltip.margin + 0.01f,		"tooltip: edge anchor stays inside the context");
	check(ry < ly, "tooltip: edge anchor flips above the control");

	// Pointer anchor clamps at the right/bottom context edge.
	vgui_widget_set_tooltip(vgui_root(ui), "Edge help");
	vgui_input_mouse_move(ui, 895.0f, 695.0f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_rect(ui, &rx, &ry, &rw, &rh) == 1,		"tooltip: edge pointer tooltip visible");
	check(rx >= style.tooltip.margin - 0.01f &&
		ry >= style.tooltip.margin - 0.01f &&
		rx + rw <= 900.0f - style.tooltip.margin + 0.01f &&
		ry + rh <= 700.0f - style.tooltip.margin + 0.01f,		"tooltip: pointer tooltip is clamped inside the context");
	vgui_widget_set_tooltip(vgui_root(ui), nullptr);

	// Newlines produce multiple lines and a taller box.
	vgui_widget_set_tooltip_anchor(tip, VGUI_TOOLTIP_ANCHOR_POINTER);
	vgui_widget_set_tooltip(tip, "single line");
	vgui_input_mouse_move(ui, tx + 30.0f, ty + 15.0f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_rect(ui, &rx, &ry, &rw, &rh) == 1,		"tooltip: single-line tooltip visible");
	float single_h = rh;
	vgui_widget_set_tooltip(tip, "first line\nsecond line");
	check(vgui_context_tooltip_rect(ui, &rx, &ry, &rw, &rh) == 1,		"tooltip: multiline tooltip visible");
	check(rh > single_h + style.tooltip.padding_y,		"tooltip: newline increases the measured height");

	// Per-item list tooltips and local row hit testing.
	vgui_widget* list = vgui_widget_add(vgui_root(ui), VGUI_LIST, nullptr);
	vgui_widget_set_pos(list, 560.0f, 300.0f);
	vgui_widget_set_size(list, 220.0f, 120.0f);
	vgui_item_id item0 = vgui_list_add_item(list, "One", nullptr);
	vgui_item_id item1 = vgui_list_add_item(list, "Two", nullptr);
	vgui_list_set_item_tooltip(list, item1, "Item help");
	check(std::string(vgui_list_get_item_tooltip(list, item1)) == "Item help",		"tooltip: list item tooltip stored");
	vgui_layout(ui);
	float lx0 = 0, ly0 = 0, lw0 = 0, lh0 = 0;
	vgui_widget_get_rect(list, &lx0, &ly0, &lw0, &lh0);
	(void)lw0;
	(void)lh0;
	float row_h = style.list.row_height;
	float y_item1 = style.list.padding_y + row_h * 1.5f;
	check(vgui_list_item_at_point(list, 30.0f, y_item1) == item1,		"tooltip: list item_at_point resolves a row");
	check(vgui_list_item_at_point(list, 30.0f, style.list.padding_y * 0.5f) == 0,		"tooltip: list item_at_point rejects padding");
	vgui_input_mouse_move(ui, lx0 + 30.0f, ly0 + y_item1);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_visible(ui) &&
		std::string(vgui_context_tooltip_text(ui)) == "Item help" &&
		vgui_context_tooltip_owner(ui) == list,		"tooltip: list row tooltip is used");
	vgui_input_mouse_move(ui, lx0 + 30.0f, ly0 + style.list.padding_y + row_h * 0.5f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_visible(ui) == 0,		"tooltip: rows without tooltip stay quiet");
	(void)item0;

	// Virtual rows provide tooltips through row_tooltip.
	tooltip_virtual_rows rows;
	vgui_row_source src = {};
	src.row_count = tip_rows_count;
	src.row_info = tip_rows_info;
	src.row_id = tip_rows_id;
	src.row_id_index = tip_rows_index;
	src.row_tooltip = tip_rows_tooltip;
	src.user = &rows;
	vgui_widget* vlist = vgui_widget_add(vgui_root(ui), VGUI_LIST, nullptr);
	vgui_widget_set_pos(vlist, 10.0f, 510.0f);
	vgui_widget_set_size(vlist, 240.0f, 96.0f);
	vgui_list_set_row_source(vlist, &src);
	vgui_layout(ui);
	float vx = 0, vy = 0, vw = 0, vh = 0;
	vgui_widget_get_rect(vlist, &vx, &vy, &vw, &vh);
	(void)vw;
	(void)vh;
	float vy1 = style.list.padding_y + row_h * 1.5f;
	check(vgui_list_item_at_point(vlist, 20.0f, vy1) == 2,		"tooltip: virtual item_at_point returns the row id");
	vgui_input_mouse_move(ui, vx + 20.0f, vy + vy1);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_visible(ui) &&
		std::string(vgui_context_tooltip_text(ui)) == "virtual row help 1",		"tooltip: virtual row_tooltip is used");

	// Tree nodes reuse the same mechanism.
	vgui_widget* tree = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
	vgui_widget_set_pos(tree, 600.0f, 20.0f);
	vgui_widget_set_size(tree, 240.0f, 120.0f);
	vgui_item_id root = vgui_tree_add_node(tree, 0, "Root", nullptr);
	vgui_item_id child = vgui_tree_add_node(tree, root, "Child", nullptr);
	vgui_tree_set_item_tooltip(tree, child, "Node help");
	check(std::string(vgui_tree_get_item_tooltip(tree, child)) == "Node help",		"tooltip: tree node tooltip stored");
	vgui_tree_expand(tree, root);
	vgui_layout(ui);
	float qx = 0, qy = 0, qw = 0, qh = 0;
	vgui_widget_get_rect(tree, &qx, &qy, &qw, &qh);
	(void)qw;
	(void)qh;
	float node_y = style.tree.padding_y + style.tree.row_height * 1.5f;
	check(vgui_tree_item_at_point(tree, 30.0f, node_y) == child,		"tooltip: tree item_at_point resolves a visible row");
	vgui_input_mouse_move(ui, qx + 30.0f, qy + node_y);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_visible(ui) &&
		std::string(vgui_context_tooltip_text(ui)) == "Node help" &&
		vgui_context_tooltip_owner(ui) == tree,		"tooltip: tree node tooltip is used");

	// Destroying the owner drops the overlay and its references.
	vgui_widget* doomed = vgui_widget_add(vgui_root(ui), VGUI_BUTTON, "Doomed");
	vgui_widget_set_pos(doomed, 800.0f, 600.0f);
	vgui_widget_set_size(doomed, 80.0f, 24.0f);
	vgui_widget_set_tooltip(doomed, "Gone soon");
	vgui_layout(ui);
	float dx = 0, dy = 0, dw = 0, dh = 0;
	vgui_widget_get_rect(doomed, &dx, &dy, &dw, &dh);
	(void)dw;
	(void)dh;
	vgui_input_mouse_move(ui, dx + 20.0f, dy + 12.0f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_visible(ui) == 1,		"tooltip: doomed owner tooltip visible");
	vgui_widget_destroy(doomed);
	check(vgui_context_tooltip_visible(ui) == 0,		"tooltip: destroying the owner hides the overlay");

	// The context switch disables all overlay behaviour.
	vgui_input_mouse_move(ui, tx + 30.0f, ty + 15.0f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_visible(ui) == 1,		"tooltip: visible before disabling the context");
	vgui_context_set_tooltip_enabled(ui, 0);
	check(vgui_context_tooltip_visible(ui) == 0,		"tooltip: context switch hides immediately");
	vgui_input_mouse_move(ui, 10.0f, 690.0f);
	vgui_input_mouse_move(ui, tx + 30.0f, ty + 15.0f);
	vgui_update(ui, 0.25f);
	check(vgui_context_tooltip_visible(ui) == 0,		"tooltip: context switch prevents new tooltips");
	vgui_context_set_tooltip_enabled(ui, 1);
}

struct modal_cb
{
	int closes = 0;
	int result = -1;
	vgui_widget* panel = nullptr;
	int active_at_close = -1;
	int panel_rect_valid = 0;
	vgui_widget* focus_at_close = nullptr;
};

static void on_modal_close(vgui_context* ctx, vgui_widget* panel, int result,
	void* user)
{
	modal_cb* s = (modal_cb*)user;
	s->closes++;
	s->result = result;
	s->panel = panel;
	s->active_at_close = vgui_modal_active(ctx);
	s->focus_at_close = vgui_get_focus(ctx);
	if (panel)
	{
		float x = 0, y = 0, w = 0, h = 0;
		vgui_widget_get_rect(panel, &x, &y, &w, &h);
		s->panel_rect_valid = (w > 0.0f && h > 0.0f);
	}
}

static void test_modal_drag_and_overlays()
{
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ctx(vgui_create(nullptr, 16.0f), vgui_destroy);
	vgui_context* ui = ctx.get();
	vgui_context_set_size(ui, 500, 360);
	vgui_widget* panel = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget_set_size(panel, 200, 130);
	vgui_widget* handle = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_size(handle, 160, 42);
	vgui_widget* label = vgui_widget_add(handle, VGUI_LABEL, "Title");
	vgui_widget_set_size(label, 90, 24);
	vgui_widget* button = vgui_widget_add(panel, VGUI_BUTTON, "OK");
	vgui_widget_set_pos(button, 20, 65);
	vgui_widget_set_size(button, 80, 30);
	int clicks = 0;
	vgui_widget_on_event(button, on_button_click_only, &clicks);
	vgui_modal_options opts;
	vgui_modal_options_default(&opts);
	opts.close_on_backdrop = 1;
	check(vgui_modal_show(ui, panel, &opts) == 1, "modal drag: show");
	vgui_modal_set_drag_handle(ui, handle);

	auto center = [](vgui_widget* w, float& x, float& y) {
		float width = 0, height = 0;
		vgui_widget_get_rect(w, &x, &y, &width, &height);
		x += width * 0.5f;
		y += height * 0.5f;
	};
	auto at = [&](float x, float y) {
		float px = 0, py = 0;
		vgui_widget_get_rect(panel, &px, &py, nullptr, nullptr);
		return near(px, x) && near(py, y);
	};
	float x = 0, y = 0;
	check(at(150, 115), "modal drag: opens centered");
	center(label, x, y);
	vgui_input_mouse_down(ui, 1, x, y, 1);
	const uint64_t revision = vgui_context_paint_revision(ui);
	check(vgui_input_mouse_move(ui, x + 120, y + 100) == 1 && at(270, 215) &&
		vgui_context_paint_revision(ui) > revision, "modal drag: label captures motion beyond old title");
	check(vgui_input_mouse_up(ui, 1, 540, 450, 1) == 1 && at(300, 230) &&
		vgui_modal_active(ui) && vgui_get_focus(ui) == button && clicks == 0,
		"modal drag: outside release clamps position without backdrop close or click");
	vgui_input_mouse_move(ui, 75, 75);
	check(at(300, 230), "modal drag: release ends capture");
	vgui_context_set_size(ui, 420, 300);
	check(at(220, 170), "modal drag: resize reclamps position");
	center(button, x, y);
	click_at(ui, x, y);
	check(clicks == 1, "modal drag: controls hit at new position");

	center(label, x, y);
	vgui_input_mouse_down(ui, 1, x, y, 1);
	vgui_input_mouse_move(ui, x - 70, y - 45);
	vgui_input_cancel(ui);
	vgui_input_mouse_move(ui, 10, 10);
	vgui_input_mouse_up(ui, 1, 10, 10, 1);
	check(at(150, 125), "modal drag: focus-loss cancellation stops motion");
	center(label, x, y);
	vgui_input_mouse_down(ui, 1, x, y, 1);
	vgui_modal_set_drag_handle(ui, nullptr);
	vgui_input_mouse_up(ui, 1, 10, 10, 1);
	check(at(150, 125), "modal drag: disabling cancels without recentering");
	vgui_modal_close(ui, VGUI_MODAL_RESULT_CANCEL);
	check(vgui_modal_show(ui, panel, &opts) == 1, "modal drag: reopen");
	center(label, x, y);
	vgui_input_mouse_down(ui, 1, x, y, 1);
	vgui_input_mouse_move(ui, x - 55, y - 55);
	vgui_input_mouse_up(ui, 1, x - 55, y - 55, 1);
	check(at(110, 85), "modal drag: reopening resets both position and handle");

	auto escape = [&]() {
		// Gamepad B uses Escape down only: an up event could reach the surface
		// exposed by this press instead of the one being dismissed.
		check(vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0) == 1, "modal overlays: Escape consumed");
	};
	vgui_widget* menu = vgui_widget_create(ui, VGUI_MENU, nullptr);
	vgui_menu_add_item(menu, "Choice");
	vgui_menu_open(menu, 100, 100);
	escape();
	check(!vgui_menu_is_open(menu) && vgui_modal_active(ui), "modal overlays: Escape closes menu only");
	vgui_widget* content = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget_set_size(content, 160, 70);
	vgui_widget* edit = vgui_widget_add(content, VGUI_EDIT, nullptr);
	vgui_widget_set_size(edit, 100, 28);
	check(vgui_popup_open(ui, content, 100, 100) == 1, "modal overlays: open popup");
	center(edit, x, y);
	click_at(ui, x, y);
	check(vgui_get_focus(ui) == edit, "modal overlays: focus popup edit");
	escape();
	check(vgui_get_focus(ui) == nullptr && vgui_popup_active(ui) && vgui_modal_active(ui),
		"modal overlays: first Escape cancels edit only");
	escape();
	check(!vgui_popup_active(ui) && vgui_modal_active(ui), "modal overlays: next Escape closes popup only");
	escape();
	check(!vgui_modal_active(ui) && vgui_modal_result(ui) == VGUI_MODAL_RESULT_CANCEL,
		"modal overlays: Escape closes modal after overlays");
}

static void test_modal_focus_lifecycle()
{
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ctx(vgui_create(nullptr, 16.0f), vgui_destroy);
	vgui_context* ui = ctx.get();
	vgui_context_set_size(ui, 400, 300);
	vgui_widget* parent = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_size(parent, 120, 80);
	vgui_widget* bg = vgui_widget_add(parent, VGUI_BUTTON, "Background");
	vgui_widget_set_size(bg, 80, 30);

	vgui_widget* panel = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget_set_size(panel, 180, 110);
	vgui_widget* hidden = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_add(hidden, VGUI_BUTTON, "Hidden ancestor");
	vgui_widget_set_visible(hidden, 0);
	vgui_widget* disabled = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_add(disabled, VGUI_BUTTON, "Disabled ancestor");
	vgui_widget_set_enabled(disabled, 0);
	vgui_widget* first = vgui_widget_add(panel, VGUI_BUTTON, "Ready");
	modal_cb closed;
	vgui_modal_options opts;
	vgui_modal_options_default(&opts);
	opts.on_close = on_modal_close;
	opts.user = &closed;
	auto open = [&]() {
		vgui_set_focus(ui, bg);
		closed = {};
		check(vgui_modal_show(ui, panel, &opts) == 1 && vgui_get_focus(ui) == first,
			"modal focus: initial search skips hidden and disabled branches");
	};
	auto close_with_focus = [&](vgui_widget* expected, const char* message) {
		vgui_modal_close(ui, VGUI_MODAL_RESULT_CONFIRM);
		check(!vgui_modal_active(ui) && closed.closes == 1 && closed.panel == panel &&
			closed.focus_at_close == expected && vgui_get_focus(ui) == expected, message);
	};

	open();
	close_with_focus(bg, "modal focus: restores a valid nested target before the callback");

	open();
	vgui_widget_set_visible(parent, 0);
	close_with_focus(nullptr, "modal focus: does not restore through a hidden ancestor");
	vgui_widget_set_visible(parent, 1);

	open();
	vgui_widget_set_enabled(parent, 0);
	close_with_focus(nullptr, "modal focus: does not restore through a disabled ancestor");
	vgui_widget_set_enabled(parent, 1);

	open();
	vgui_widget_set_focusable(bg, 0);
	close_with_focus(nullptr, "modal focus: does not restore a target made non-focusable");
	vgui_widget_set_focusable(bg, 1);

	open();
	vgui_widget_set_pos(bg, 200, 0);
	close_with_focus(nullptr, "modal focus: uses current layout and rejects a clipped target");
	vgui_widget_set_pos(bg, 0, 0);

	open();
	vgui_widget_remove(parent);
	close_with_focus(nullptr, "modal focus: does not restore into a detached subtree");
	vgui_widget_attach(vgui_root(ui), parent);

	open();
	vgui_widget* popup = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget_set_size(popup, 100, 55);
	vgui_widget* edit = vgui_widget_add(popup, VGUI_EDIT, nullptr);
	vgui_widget_set_size(edit, 80, 28);
	int popup_reason = -1;
	vgui_popup_on_close(ui, [](void* user, int reason) { *static_cast<int*>(user) = reason; }, &popup_reason);
	check(vgui_popup_open(ui, popup, 100, 100) == 1, "modal focus: opens a popup above the modal");
	float x = 0, y = 0;
	vgui_widget_get_rect(edit, &x, &y, nullptr, nullptr);
	click_at(ui, x + 10, y + 10);
	check(vgui_get_focus(ui) == edit, "modal focus: popup edit owns focus before programmatic close");
	close_with_focus(bg, "modal focus: programmatic close restores focus from the popup");
	check(!vgui_popup_active(ui) && popup_reason == VGUI_POPUP_CLOSE_EXPLICIT,
		"modal focus: programmatic close closes the popup and notifies its listener");

	open();
	vgui_widget* menu = vgui_widget_create(ui, VGUI_MENU, nullptr);
	vgui_widget* submenu = nullptr;
	vgui_menu_add_submenu(menu, "More", &submenu);
	vgui_menu_add_item(submenu, "Item");
	vgui_menu_open(menu, 100, 100);
	vgui_input_key(ui, VGUI_KEY_RIGHT, 1, 0);
	check(vgui_menu_is_open(menu) && vgui_menu_is_open(submenu), "modal focus: menu and submenu above modal");
	close_with_focus(bg, "modal focus: programmatic close restores focus from the menu");
	check(!vgui_menu_is_open(menu) && !vgui_menu_is_open(submenu),
		"modal focus: programmatic close closes the menu chain");

	// Allocators may recycle the old widget's address while the modal is open.
	open();
	const auto old_address = reinterpret_cast<uintptr_t>(bg);
	vgui_widget_destroy(bg);
	for (int i = 0; i < 16; ++i)
	{
		auto* replacement = vgui_widget_add(parent, VGUI_BUTTON, "Replacement");
		if (reinterpret_cast<uintptr_t>(replacement) == old_address) break;
	}
	close_with_focus(nullptr, "modal focus: does not restore a destroyed or recycled previous widget");

	bg = vgui_widget_add(parent, VGUI_BUTTON, "Pending ancestor");
	open();
	struct close_from_input { vgui_context* ui; vgui_widget* parent; } state{ui, parent};
	vgui_widget_on_event(first, [](vgui_widget*, const vgui_event* event, void* user) {
		if (event->type != VGUI_EVENT_KEY_DOWN || event->key != VGUI_KEY_ENTER) return;
		auto& s = *static_cast<close_from_input*>(user);
		vgui_widget_destroy(s.parent);
		vgui_modal_close(s.ui, VGUI_MODAL_RESULT_CONFIRM);
	}, &state);
	vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
	check(!vgui_modal_active(ui) && closed.closes == 1 && closed.focus_at_close == nullptr,
		"modal focus: does not restore through an ancestor pending destruction during input");
}

static void test_modal(vgui_context* ui)
{
	test_modal_drag_and_overlays();
	test_modal_focus_lifecycle();
	vgui_modal_close(ui, 0);
	vgui_set_focus(ui, nullptr);
	vgui_toast_clear(ui);
	vgui_update(ui, 0.016f);

	int bg_clicks = 0;
	vgui_widget* bg = vgui_widget_add(vgui_root(ui), VGUI_BUTTON, "Background");
	vgui_widget_set_id(bg, "modal-bg");
	vgui_widget_set_pos(bg, 20.0f, 20.0f);
	vgui_widget_set_size(bg, 140.0f, 32.0f);
	vgui_widget_on_event(bg, on_button_click, &bg_clicks);
	vgui_layout(ui);
	vgui_set_focus(ui, bg);
	check(vgui_get_focus(ui) == bg, "modal: background focus before show");

	check(vgui_modal_show(ui, nullptr, nullptr) == 0, "modal: rejects null panel");
	check(vgui_modal_show(ui, vgui_root(ui), nullptr) == 0, "modal: rejects the root");

	int ok_clicks = 0;
	vgui_widget* panel = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget_set_id(panel, "modal-panel");
	vgui_widget_set_size(panel, 320.0f, 180.0f);
	vgui_widget_set_background(panel, 0xFF202020);
	vgui_widget* ok = vgui_widget_add(panel, VGUI_BUTTON, "OK");
	vgui_widget_set_pos(ok, 20.0f, 20.0f);
	vgui_widget_set_size(ok, 90.0f, 30.0f);
	vgui_widget_on_event(ok, on_button_click_only, &ok_clicks);
	vgui_widget* other = vgui_widget_add(panel, VGUI_BUTTON, "Other");
	vgui_widget_set_pos(other, 20.0f, 70.0f);
	vgui_widget_set_size(other, 90.0f, 30.0f);

	vgui_modal_options opts;
	vgui_modal_options_default(&opts);
	check(opts.close_on_escape == 1 && opts.close_on_backdrop == 0 &&
		opts.dim_background == 1 && opts.destroy_on_close == 0 &&
		opts.margin < 0.0f && opts.backdrop_alpha < 0.0f,		"modal: option defaults");

	modal_cb mc;
	opts.on_close = on_modal_close;
	opts.user = &mc;
	check(vgui_modal_show(ui, panel, &opts) == 1, "modal: show");
	check(vgui_modal_active(ui) == 1, "modal: active after show");
	check(vgui_modal_panel(ui) == panel, "modal: panel accessor");
	check(vgui_modal_result(ui) == VGUI_MODAL_RESULT_NONE,		"modal: result reset on show");
	check(vgui_get_focus(ui) == ok, "modal: first focusable receives focus");
	check(vgui_modal_show(ui, panel, nullptr) == 0,		"modal: rejects a second modal");

	vgui_layout(ui);
	float px = 0, py = 0, pw = 0, ph = 0;
	vgui_widget_get_rect(panel, &px, &py, &pw, &ph);
	check(near(pw, 320.0f) && near(ph, 180.0f),		"modal: panel keeps its requested size");
	check(near(px, (900.0f - 320.0f) * 0.5f) &&
		near(py, (700.0f - 180.0f) * 0.5f),		"modal: panel is centred in the context");

	// The background tree is inert while the modal is open.
	click_at(ui, 90.0f, 36.0f);
	check(bg_clicks == 0, "modal: background click is blocked");
	check(vgui_get_focus(ui) == ok, "modal: background click cannot move focus");
	check(vgui_modal_active(ui) == 1,		"modal: backdrop click does not close by default");

	vgui_set_focus(ui, bg);
	check(vgui_get_focus(ui) == ok,		"modal: public focus rejects background widgets");

	// Tab cannot escape the modal panel.
	vgui_input_key(ui, VGUI_KEY_TAB, 1, 0);
	check(vgui_get_focus(ui) == other, "modal: Tab moves to the next control");
	vgui_input_key(ui, VGUI_KEY_TAB, 1, 0);
	check(vgui_get_focus(ui) == ok, "modal: Tab wraps inside the modal");
	vgui_input_key(ui, VGUI_KEY_TAB, 1, VGUI_MOD_SHIFT);
	check(vgui_get_focus(ui) == other, "modal: Shift+Tab reverses inside the modal");

	float bx = 0, by = 0, bw = 0, bh = 0;
	vgui_widget_get_rect(ok, &bx, &by, &bw, &bh);
	click_at(ui, bx + bw * 0.5f, by + bh * 0.5f);
	check(ok_clicks == 1, "modal: modal control receives clicks");
	check(vgui_modal_active(ui) == 1, "modal: control click keeps the modal open");

	// Context key handlers are background input and stay bypassed.
	key_filter_state ks = {};
	int token = vgui_context_add_key_handler(ui, on_key_filter_a, &ks);
	vgui_input_key(ui, 'A', 1, 0);
	vgui_input_key(ui, 'A', 0, 0);
	check(ks.downs == 0 && ks.ups == 0, "modal: background key handlers are blocked");
	vgui_context_remove_key_handler(ui, token);

	check(vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0) == 1, "modal: Esc is consumed");
	check(vgui_modal_active(ui) == 0, "modal: Esc closes");
	check(vgui_modal_result(ui) == VGUI_MODAL_RESULT_CANCEL, "modal: Esc result");
	check(mc.closes == 1 && mc.result == VGUI_MODAL_RESULT_CANCEL,		"modal: close callback result");
	check(mc.panel == panel && mc.active_at_close == 0,		"modal: callback sees a detached panel after deactivation");
	check(mc.panel_rect_valid == 1, "modal: callback panel is still valid");
	check(vgui_get_focus(ui) == bg, "modal: focus restored after close");
	vgui_update(ui, 0.016f);
	vgui_widget_destroy(panel);

	// Backdrop closing, a custom result and disabled Esc.
	vgui_widget* panel2 = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget_set_size(panel2, 200.0f, 100.0f);
	vgui_widget* one = vgui_widget_add(panel2, VGUI_BUTTON, "One");
	vgui_widget_set_size(one, 80.0f, 28.0f);
	modal_cb mc2;
	vgui_modal_options o2;
	vgui_modal_options_default(&o2);
	o2.close_on_escape = 0;
	o2.close_on_backdrop = 1;
	o2.backdrop_result = 7;
	o2.on_close = on_modal_close;
	o2.user = &mc2;
	check(vgui_modal_show(ui, panel2, &o2) == 1, "modal: second modal show");
	check(vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0) == 1,		"modal: Esc is consumed when closing is disabled");
	check(vgui_modal_active(ui) == 1,		"modal: close_on_escape=0 keeps the modal open");
	click_at(ui, 5.0f, 5.0f);
	check(vgui_modal_active(ui) == 0, "modal: backdrop click closes when enabled");
	check(vgui_modal_result(ui) == 7 && mc2.result == 7, "modal: backdrop result");
	check(vgui_get_focus(ui) == bg, "modal: focus restored after backdrop close");
	vgui_update(ui, 0.016f);
	vgui_widget_destroy(panel2);

	// destroy_on_close keeps focus out of the panel and removes it afterwards.
	vgui_widget* panel3 = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget_set_size(panel3, 200.0f, 100.0f);
	vgui_widget* bye = vgui_widget_add(panel3, VGUI_BUTTON, "Bye");
	vgui_widget_set_size(bye, 80.0f, 28.0f);
	modal_cb mc3;
	vgui_modal_options o3;
	vgui_modal_options_default(&o3);
	o3.destroy_on_close = 1;
	o3.on_close = on_modal_close;
	o3.user = &mc3;
	check(vgui_modal_show(ui, panel3, &o3) == 1, "modal: destroy-on-close show");
	vgui_modal_close(ui, VGUI_MODAL_RESULT_CONFIRM);
	check(vgui_modal_active(ui) == 0, "modal: explicit close");
	check(vgui_modal_result(ui) == VGUI_MODAL_RESULT_CONFIRM,		"modal: explicit close result");
	check(mc3.closes == 1 && mc3.result == VGUI_MODAL_RESULT_CONFIRM,		"modal: explicit close callback");
	check(vgui_get_focus(ui) == bg,		"modal: focus restored after destroy-on-close");
	vgui_update(ui, 0.016f);
	check(vgui_modal_panel(ui) == nullptr, "modal: panel accessor empty after close");

	int before = vgui_modal_result(ui);
	vgui_modal_close(ui, VGUI_MODAL_RESULT_CANCEL);
	check(vgui_modal_result(ui) == before,		"modal: closing without a modal is a no-op");

	vgui_widget_destroy(bg);
	vgui_set_focus(ui, nullptr);
	vgui_update(ui, 0.016f);
}

struct dialog_cb
{
	int closes = 0;
	int result = -1;
	std::string text;
	int active_at_close = -1;
};

static void on_dialog_result(vgui_context* ctx, int result, const char* text,
	void* user)
{
	dialog_cb* s = (dialog_cb*)user;
	s->closes++;
	s->result = result;
	s->text = text ? text : "";
	s->active_at_close = vgui_modal_active(ctx);
}

static vgui_widget* dialog_button_row(vgui_widget* panel)
{
	if (!panel) return nullptr;
	size_t count = vgui_widget_get_child_count(panel);
	if (count == 0) return nullptr;
	return vgui_widget_get_child(panel, count - 1);
}

static void click_widget(vgui_context* ui, vgui_widget* widget)
{
	if (!ui || !widget) return;
	float x = 0, y = 0, w = 0, h = 0;
	vgui_widget_get_rect(widget, &x, &y, &w, &h);
	click_at(ui, x + w * 0.5f, y + h * 0.5f);
}

static void test_dialog(vgui_context* ui)
{
	vgui_modal_close(ui, 0);
	vgui_set_focus(ui, nullptr);
	vgui_update(ui, 0.016f);

	vgui_dialog_desc desc;
	vgui_dialog_desc_default(&desc);
	check(desc.kind == VGUI_DIALOG_ALERT && desc.danger == 0 &&
		near(desc.width, 0.0f), "dialog: desc defaults");

	// Alert: one button, Enter/click confirms, Esc cancels.
	dialog_cb dc;
	vgui_widget* alert = vgui_dialog_alert(ui, "Alert", "Something happened",
		on_dialog_result, &dc);
	check(alert != nullptr && vgui_modal_active(ui) == 1, "dialog: alert opens");
	check(vgui_dialog_input(ui) == nullptr, "dialog: alert has no input");
	vgui_widget* focus = vgui_get_focus(ui);
	check(focus && vgui_widget_get_kind(focus) == VGUI_BUTTON,		"dialog: alert focuses a button");
	check(std::string(vgui_widget_get_text(focus)) == "OK",		"dialog: alert confirm text");
	check(vgui_dialog_alert(ui, "Again", "Nested", nullptr, nullptr) == nullptr,		"dialog: rejects a second dialog");

	vgui_layout(ui);
	vgui_widget* row = dialog_button_row(alert);
	check(row != nullptr && vgui_widget_get_child_count(row) == 1,		"dialog: alert has one button");
	vgui_widget* confirm = vgui_widget_get_child(row, 0);
	click_widget(ui, confirm);
	check(vgui_modal_active(ui) == 0, "dialog: alert confirm closes");
	check(dc.closes == 1 && dc.result == VGUI_MODAL_RESULT_CONFIRM,		"dialog: alert confirm result");
	check(dc.text.empty(), "dialog: alert result text is empty");
	check(dc.active_at_close == 0, "dialog: result callback runs after deactivation");
	vgui_update(ui, 0.016f);

	dc = dialog_cb();
	vgui_widget* alert2 = vgui_dialog_alert(ui, "Alert", "Esc closes",
		on_dialog_result, &dc);
	check(alert2 != nullptr, "dialog: alert reopen");
	check(vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0) == 1,		"dialog: Esc is consumed");
	check(vgui_modal_active(ui) == 0 && dc.result == VGUI_MODAL_RESULT_CANCEL,		"dialog: Esc cancels");
	check(dc.closes == 1 && dc.text.empty(), "dialog: Esc callback text");
	vgui_update(ui, 0.016f);

	const auto cancel_on_right = [&](vgui_widget* cancel, vgui_widget* ok) {
		float cancel_x = 0, ok_x = 0, ok_w = 0;
		vgui_widget_get_rect(cancel, &cancel_x, nullptr, nullptr, nullptr);
		vgui_widget_get_rect(ok, &ok_x, nullptr, &ok_w, nullptr);
		return cancel && ok && ok_w > 0 && cancel_x >= ok_x + ok_w;
	};

	// Confirm: OK and Cancel, Enter confirms the default button.
	dc = dialog_cb();
	vgui_widget* confirm_panel = vgui_dialog_confirm(ui, "Delete",		"Are you sure?", 1, on_dialog_result, &dc);
	check(confirm_panel != nullptr && vgui_modal_active(ui) == 1,		"dialog: confirm opens");
	focus = vgui_get_focus(ui);
	check(focus && vgui_widget_get_kind(focus) == VGUI_BUTTON &&
		std::string(vgui_widget_get_text(focus)) == "OK",		"dialog: confirm focuses OK");
	vgui_layout(ui);
	row = dialog_button_row(confirm_panel);
	check(row != nullptr && vgui_widget_get_child_count(row) == 2,		"dialog: confirm has cancel and OK");
	vgui_widget* cancel = vgui_widget_get_child(row, 1);
	check(std::string(vgui_widget_get_text(cancel)) == "Cancel",		"dialog: cancel text");
	check(cancel_on_right(cancel, focus), "dialog: Cancel is to the right of OK");
	click_widget(ui, cancel);
	check(vgui_modal_active(ui) == 0 && dc.result == VGUI_MODAL_RESULT_CANCEL,		"dialog: cancel button result");
	check(dc.text.empty(), "dialog: confirm callback text is empty");
	vgui_update(ui, 0.016f);

	dc = dialog_cb();
	vgui_widget* confirm2 = vgui_dialog_confirm(ui, "Go", "Continue?", 0,
		on_dialog_result, &dc);
	check(confirm2 != nullptr, "dialog: confirm reopen");
	check(vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0) == 1,		"dialog: Enter is consumed");
	check(vgui_modal_active(ui) == 0 && dc.result == VGUI_MODAL_RESULT_CONFIRM,		"dialog: Enter confirms");
	vgui_update(ui, 0.016f);

	// Prompt: edit accessor, initial text, typing and the result string.
	dc = dialog_cb();
	vgui_widget* prompt = vgui_dialog_prompt(ui, "Name", "Enter a name",		"Bob", on_dialog_result, &dc);
	check(prompt != nullptr && vgui_modal_active(ui) == 1, "dialog: prompt opens");
	vgui_widget* input = vgui_dialog_input(ui);
	check(input && vgui_widget_get_kind(input) == VGUI_EDIT,		"dialog: prompt input accessor");
	check(std::string(vgui_edit_get_text(input)) == "Bob",		"dialog: prompt initial text");
	check(vgui_get_focus(ui) == input, "dialog: prompt focuses the edit box");
	vgui_edit_set_text(input, "Alice");
	check(vgui_input_text(ui, "X") == 1, "dialog: prompt accepts typed text");
	check(std::string(vgui_edit_get_text(input)) == "AliceX",		"dialog: prompt stores typed text");
	check(vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0) == 1,		"dialog: prompt Enter is consumed");
	check(vgui_modal_active(ui) == 0, "dialog: prompt Enter closes");
	check(dc.closes == 1 && dc.result == VGUI_MODAL_RESULT_CONFIRM &&
		dc.text == "AliceX", "dialog: prompt result text");
	check(vgui_dialog_input(ui) == nullptr,		"dialog: input accessor is empty after close");
	vgui_update(ui, 0.016f);

	dc = dialog_cb();
	prompt = vgui_dialog_prompt(ui, "Name", "Cancel keeps text", "Bob",
		on_dialog_result, &dc);
	input = vgui_dialog_input(ui);
	vgui_edit_set_text(input, "Carol");
	vgui_layout(ui);
	row = dialog_button_row(prompt);
	cancel = vgui_widget_get_child(row, 1);
	check(cancel_on_right(cancel, vgui_widget_get_child(row, 0)), "dialog: prompt Cancel is to the right of OK");
	click_widget(ui, cancel);
	check(vgui_modal_active(ui) == 0 && dc.result == VGUI_MODAL_RESULT_CANCEL,		"dialog: prompt cancel result");
	check(dc.text == "Carol", "dialog: prompt cancel reports the text");
	vgui_update(ui, 0.016f);

	// A small requested width is clamped to the style minimum.
	vgui_dialog_desc narrow;
	vgui_dialog_desc_default(&narrow);
	narrow.kind = VGUI_DIALOG_ALERT;
	narrow.title = "Narrow";
	narrow.message = "Body";
	narrow.width = 40.0f;
	vgui_widget* narrow_panel = vgui_dialog_show(ui, &narrow);
	check(narrow_panel != nullptr, "dialog: custom width opens");
	vgui_layout(ui);
	float nx = 0, ny = 0, nw = 0, nh = 0;
	vgui_widget_get_rect(narrow_panel, &nx, &ny, &nw, &nh);
	check(nw >= 219.0f, "dialog: width clamps to the style minimum");
	vgui_modal_close(ui, VGUI_MODAL_RESULT_CANCEL);
	vgui_update(ui, 0.016f);

	vgui_set_focus(ui, nullptr);
}

static void test_toast(vgui_context* ui, const vgui_style& base)
{
	vgui_toast_clear(ui);
	vgui_modal_close(ui, 0);
	vgui_update(ui, 0.016f);

	vgui_toast_options def;
	vgui_toast_options_default(&def);
	check(def.position == VGUI_TOAST_TOP_RIGHT &&
		def.level == VGUI_TOAST_INFO && def.duration < 0.0f,		"toast: option defaults");

	vgui_style style = base;
	style.toast.duration = 0.5f;
	style.toast.max_visible = 2;
	style.toast.margin = 10.0f;
	style.toast.gap = 6.0f;
	style.toast.max_width = 300.0f;
	vgui_context_set_style(ui, &style);

	check(vgui_toast_show(ui, nullptr, nullptr) == 0,		"toast: rejects null text");
	check(vgui_toast_show(ui, "", nullptr) == 0, "toast: rejects empty text");
	check(vgui_toast_count(nullptr) == 0, "toast: null context count");
	check(vgui_toast_get_rect(nullptr, 1, nullptr, nullptr, nullptr, nullptr) == 0,		"toast: null context rect");

	vgui_toast_id first = vgui_toast_show(ui, "Saved", nullptr);
	check(first != 0, "toast: show returns an id");
	check(vgui_toast_count(ui) == 1, "toast: count after show");

	float x = 0, y = 0, w = 0, h = 0;
	check(vgui_toast_get_rect(ui, first, &x, &y, &w, &h) == 1,		"toast: rect available");
	check(w > 0.0f && h > 0.0f, "toast: rect is non-empty");
	check(near(x + w, 900.0f - 10.0f) && near(y, 10.0f),		"toast: top-right placement");

	vgui_toast_options sticky_opts;
	vgui_toast_options_default(&sticky_opts);
	sticky_opts.duration = 0.0f;
	sticky_opts.position = VGUI_TOAST_BOTTOM_LEFT;
	sticky_opts.level = VGUI_TOAST_SUCCESS;
	vgui_toast_id sticky = vgui_toast_show(ui, "Sticky", &sticky_opts);
	check(sticky != 0 && vgui_toast_count(ui) == 2, "toast: sticky toast added");
	float sx = 0, sy = 0, sw = 0, sh = 0;
	check(vgui_toast_get_rect(ui, sticky, &sx, &sy, &sw, &sh) == 1,		"toast: sticky rect available");
	check(near(sx, 10.0f) && near(sy + sh, 700.0f - 10.0f),		"toast: bottom-left placement");

	vgui_update(ui, 0.2f);
	check(vgui_toast_count(ui) == 2, "toast: not expired before duration");
	vgui_update(ui, 0.4f);
	check(vgui_toast_count(ui) == 1, "toast: expires after duration");
	check(vgui_toast_get_rect(ui, first, nullptr, nullptr, nullptr, nullptr) == 0,		"toast: expired id has no rect");
	check(vgui_toast_get_rect(ui, sticky, nullptr, nullptr, nullptr, nullptr) == 1,		"toast: sticky toast survives updates");
	vgui_update(ui, 10.0f);
	check(vgui_toast_count(ui) == 1, "toast: duration 0 never expires");
	check(vgui_toast_dismiss(ui, sticky) == 1, "toast: dismiss");
	check(vgui_toast_count(ui) == 0, "toast: count after dismiss");
	check(vgui_toast_dismiss(ui, sticky) == 0, "toast: dismiss unknown id");

	// Every corner and centre anchor.
	vgui_toast_options o;
	vgui_toast_options_default(&o);
	o.duration = 0.0f;
	o.position = VGUI_TOAST_TOP_LEFT;
	vgui_toast_id tl = vgui_toast_show(ui, "TL", &o);
	vgui_toast_get_rect(ui, tl, &x, &y, &w, &h);
	check(near(x, 10.0f) && near(y, 10.0f), "toast: top-left placement");
	vgui_toast_clear(ui);

	o.position = VGUI_TOAST_TOP_CENTER;
	vgui_toast_id tc = vgui_toast_show(ui, "TC", &o);
	vgui_toast_get_rect(ui, tc, &x, &y, &w, &h);
	check(near(x, (900.0f - w) * 0.5f) && near(y, 10.0f),		"toast: top-center placement");
	vgui_toast_clear(ui);

	o.position = VGUI_TOAST_BOTTOM_RIGHT;
	vgui_toast_id br = vgui_toast_show(ui, "BR", &o);
	vgui_toast_get_rect(ui, br, &x, &y, &w, &h);
	check(near(x + w, 900.0f - 10.0f) && near(y + h, 700.0f - 10.0f),		"toast: bottom-right placement");
	vgui_toast_clear(ui);

	o.position = VGUI_TOAST_BOTTOM_CENTER;
	vgui_toast_id bc = vgui_toast_show(ui, "BC", &o);
	vgui_toast_get_rect(ui, bc, &x, &y, &w, &h);
	check(near(x, (900.0f - w) * 0.5f) && near(y + h, 700.0f - 10.0f),		"toast: bottom-center placement");
	vgui_toast_clear(ui);

	// Same-corner toasts stack with the configured gap.
	o.position = VGUI_TOAST_TOP_RIGHT;
	vgui_toast_id t1 = vgui_toast_show(ui, "One", &o);
	vgui_toast_id t2 = vgui_toast_show(ui, "Two", &o);
	float x1 = 0, y1 = 0, w1 = 0, h1 = 0, x2 = 0, y2 = 0;
	vgui_toast_get_rect(ui, t1, &x1, &y1, &w1, &h1);
	vgui_toast_get_rect(ui, t2, &x2, &y2, nullptr, nullptr);
	check(near(x2, x1) && near(y2, y1 + h1 + 6.0f), "toast: stack with gap");
	vgui_toast_clear(ui);

	// max_visible hides extra toasts but they still age out.
	o.duration = 0.5f;
	vgui_toast_id m1 = vgui_toast_show(ui, "M1", &o);
	vgui_toast_id m2 = vgui_toast_show(ui, "M2", &o);
	vgui_toast_id m3 = vgui_toast_show(ui, "M3", &o);
	check(m1 && m2 && m3 && vgui_toast_count(ui) == 3,		"toast: hidden toasts remain in the model");
	check(vgui_toast_get_rect(ui, m1, nullptr, nullptr, nullptr, nullptr) == 1 &&
		vgui_toast_get_rect(ui, m2, nullptr, nullptr, nullptr, nullptr) == 1,		"toast: visible slots");
	check(vgui_toast_get_rect(ui, m3, nullptr, nullptr, nullptr, nullptr) == 0,		"toast: max_visible hides extra toasts");
	vgui_update(ui, 0.6f);
	check(vgui_toast_count(ui) == 0, "toast: hidden toasts still expire");
	vgui_toast_clear(ui);

	// A legacy theme with zeroed toast colours falls back to the palette.
	vgui_theme saved_theme;
	vgui_context_get_theme(ui, &saved_theme);
	vgui_theme old = {};
	old.text = 0xFFEEEEEE;
	old.panel_bg = 0xFF202020;
	old.button_border = 0xFF555555;
	old.menu_bg = 0xFF282828;
	old.menu_border = 0xFF4A4A4A;
	old.accent = 0xFF409EFF;
	old.modal_danger = 0xFFD9544D;
	vgui_context_set_theme(ui, &old);
	vgui_theme got;
	vgui_context_get_theme(ui, &got);
	check(got.toast_bg == old.menu_bg, "toast: theme fallback background");
	check(got.toast_border == old.menu_border, "toast: theme fallback border");
	check(got.toast_text == old.text, "toast: theme fallback text");
	check(got.toast_info == old.accent, "toast: theme fallback info colour");
	check(got.toast_success != 0 && got.toast_warning != 0 &&
		got.toast_error == old.modal_danger,		"toast: theme fallback level colours");
	vgui_toast_id themed = vgui_toast_show(ui, "Themed", nullptr);
	check(vgui_toast_get_rect(ui, themed, &x, &y, &w, &h) == 1 && w > 0.0f,		"toast: layout works with a legacy theme");
	vgui_toast_clear(ui);
	vgui_context_set_theme(ui, &saved_theme);

	// A style from before the overlay controls existed restores both blocks.
	vgui_style zeroed = base;
	zeroed.modal = {};
	zeroed.toast = {};
	vgui_context_set_style(ui, &zeroed);
	vgui_style got_style;
	vgui_context_get_style(ui, &got_style);
	check(near(got_style.modal.dialog_width, 360.0f) &&
		near(got_style.modal.backdrop_alpha, 0.45f),		"toast: zeroed modal style restores defaults");
	check(near(got_style.toast.duration, 3.0f) &&
		got_style.toast.max_visible == 3,		"toast: zeroed toast style restores defaults");
	vgui_context_set_style(ui, &base);
	vgui_toast_clear(ui);
}

/* --------------------------------- dock ---------------------------------- */

struct dock_cb
{
	int activates = 0;
	int closes = 0;
	int changes = 0;
	vgui_item_id last_activate = 0;
	vgui_item_id last_close = 0;
};

struct dock_event_log
{
	int count = 0;
	int button = 0;
	vgui_item_id item = 0;
	int index = -1;
};

static void on_dock_event_log(vgui_widget* w, const vgui_event* e, void* user)
{
	(void)w;
	dock_event_log* log = (dock_event_log*)user;
	if (e->type == VGUI_EVENT_MOUSE_DOWN)
	{
		log->count++;
		log->button = e->button;
		log->item = e->item;
		log->index = e->index;
	}
}

static void on_dock_activate(vgui_widget*, vgui_item_id item, void* user)
{
	dock_cb* cb = (dock_cb*)user;
	cb->activates++;
	cb->last_activate = item;
}

static void on_dock_close(vgui_widget*, vgui_item_id item, void* user)
{
	dock_cb* cb = (dock_cb*)user;
	cb->closes++;
	cb->last_close = item;
}

static void on_dock_change(vgui_widget*, vgui_item_id, void* user)
{
	((dock_cb*)user)->changes++;
}

static void test_dock(vgui_context* ui, const vgui_style& base)
{
	vgui_style style = base;
	style.dock.left_width = 140.0f;
	style.dock.right_width = 140.0f;
	style.dock.bottom_height = 120.0f;
	style.dock.gap = 4.0f;
	style.dock.tab_height = 24.0f;
	style.dock.tab_padding = 8.0f;
	style.dock.tab_gap = 2.0f;
	style.dock.tab_min_width = 40.0f;
	style.dock.tab_max_width = 90.0f;
	style.dock.close_size = 12.0f;
	style.dock.floating_title_height = 24.0f;
	style.dock.floating_width = 240.0f;
	style.dock.floating_height = 160.0f;
	style.dock.floating_min_width = 120.0f;
	style.dock.floating_min_height = 80.0f;
	style.dock.floating_rounding = 4.0f;
	style.dock.floating_border_width = 1.0f;
	style.dock.shadow = 4.0f;
	style.dock.drag_threshold = 4.0f;
	vgui_context_set_style(ui, &style);

	vgui_widget* dock = vgui_widget_add(vgui_root(ui), VGUI_DOCK, nullptr);
	vgui_widget_set_pos(dock, 20.0f, 20.0f);
	vgui_widget_set_size(dock, 600.0f, 420.0f);

	vgui_dock_panel_desc desc;
	vgui_dock_panel_desc_default(&desc);
	check(desc.zone == VGUI_DOCK_CENTER && desc.index == -1 && desc.closeable == 1 &&
		desc.open == 1 && !desc.id && !desc.panel, "dock: descriptor defaults");

	vgui_widget* pa = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget* pb = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget* pr = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget* pc = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget* pm = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	auto add = [&](const char* id, const char* title, vgui_dock_zone zone, vgui_widget* page)
		{
			vgui_dock_panel_desc d;
			vgui_dock_panel_desc_default(&d);
			d.id = id;
			d.title = title;
			d.zone = zone;
			d.panel = page;
			return vgui_dock_add(dock, &d);
		};
	vgui_item_id ia = add("a", "A", VGUI_DOCK_LEFT, pa);
	vgui_item_id ib = add("b", "B", VGUI_DOCK_LEFT, pb);
	vgui_item_id ir = add("r", "R", VGUI_DOCK_RIGHT, pr);
	vgui_item_id icons = add("c", "C", VGUI_DOCK_BOTTOM, pc);
	vgui_item_id im = add("m", "M", VGUI_DOCK_CENTER, pm);
	check(ia && ib && ir && icons && im && ia != ib && ib != ir && ir != icons &&
		icons != im, "dock: add assigns unique ids");
	check(vgui_dock_get_count(dock) == 5, "dock: count after add");
	check(vgui_dock_get_at(dock, 0) == ia && vgui_dock_get_at(dock, 4) == im,		"dock: stable add order");
	check(vgui_dock_find(dock, "b") == ib, "dock: find by string id");
	check(std::string(vgui_dock_get_id(dock, ib)) == "b", "dock: string id query");
	check(std::string(vgui_dock_get_title(dock, ib)) == "B", "dock: title query");
	check(vgui_dock_get_panel(dock, ib) == pb, "dock: page query");
	check(vgui_widget_get_parent(pa) == dock, "dock: page is attached");
	check(vgui_dock_get_zone(dock, ia) == VGUI_DOCK_LEFT &&
		vgui_dock_get_zone(dock, ir) == VGUI_DOCK_RIGHT &&
		vgui_dock_get_zone(dock, icons) == VGUI_DOCK_BOTTOM &&
		vgui_dock_get_zone(dock, im) == VGUI_DOCK_CENTER,		"dock: zone queries");
	check(vgui_dock_get_zone_count(dock, VGUI_DOCK_LEFT) == 2 &&
		vgui_dock_get_zone_at(dock, VGUI_DOCK_LEFT, 0) == ia &&
		vgui_dock_get_zone_at(dock, VGUI_DOCK_LEFT, 1) == ib,		"dock: zone order");
	check(vgui_dock_get_index(dock, ia) == 0 && vgui_dock_get_index(dock, ib) == 1,		"dock: index query");
	check(vgui_dock_get_active(dock, VGUI_DOCK_LEFT) == ib &&
		vgui_dock_get_active(dock, VGUI_DOCK_RIGHT) == ir &&
		vgui_dock_get_active(dock, VGUI_DOCK_BOTTOM) == icons &&
		vgui_dock_get_active(dock, VGUI_DOCK_CENTER) == im,		"dock: last added panel is active");

	vgui_dock_panel_desc dup;
	vgui_dock_panel_desc_default(&dup);
	dup.panel = pa;
	check(vgui_dock_add(dock, &dup) == 0, "dock: duplicate page rejected");
	vgui_widget* temp = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	dup.panel = temp;
	dup.id = "a";
	check(vgui_dock_add(dock, &dup) == 0, "dock: duplicate string id rejected");
	vgui_widget_destroy(temp);

	vgui_layout(ui);
	float x = 0, y = 0, w = 0, h = 0;
	check(vgui_dock_get_zone_rect(dock, VGUI_DOCK_LEFT, &x, &y, &w, &h) &&
		near(x, 20.0f) && near(y, 20.0f) && near(w, 140.0f) && near(h, 420.0f),		"dock: left zone geometry");
	check(vgui_dock_get_zone_rect(dock, VGUI_DOCK_RIGHT, &x, &y, &w, &h) &&
		near(x, 480.0f) && near(y, 20.0f) && near(w, 140.0f) && near(h, 420.0f),		"dock: right zone geometry");
	check(vgui_dock_get_zone_rect(dock, VGUI_DOCK_CENTER, &x, &y, &w, &h) &&
		near(x, 164.0f) && near(y, 20.0f) && near(w, 312.0f) && near(h, 296.0f),		"dock: centre zone geometry");
	check(vgui_dock_get_zone_rect(dock, VGUI_DOCK_BOTTOM, &x, &y, &w, &h) &&
		near(x, 164.0f) && near(y, 320.0f) && near(w, 312.0f) && near(h, 120.0f),		"dock: bottom zone geometry");
	check(vgui_widget_get_visible(pa) == 0 && vgui_widget_get_visible(pb) == 1,		"dock: only active left page is visible");
	check(vgui_widget_get_visible(pr) == 1 && vgui_widget_get_visible(pc) == 1 &&
		vgui_widget_get_visible(pm) == 1, "dock: active pages in other zones are visible");
	vgui_widget_get_rect(pb, &x, &y, &w, &h);
	check(near(x, 20.0f) && near(y, 44.0f) && near(w, 140.0f) && near(h, 396.0f),		"dock: active page fills zone content");
	float tx = 0, ty = 0, tw = 0, th = 0;
	check(vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th) && tw > 0.0f &&
		near(th, 24.0f), "dock: tab geometry");

	vgui_dock_set_zone_size(dock, VGUI_DOCK_LEFT, 160.0f);
	check(near(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT), 160.0f),		"dock: zone size override");
	vgui_layout(ui);
	check(vgui_dock_get_zone_rect(dock, VGUI_DOCK_LEFT, &x, &y, &w, &h) && near(w, 160.0f),		"dock: overridden zone geometry");
	check(vgui_dock_get_zone_rect(dock, VGUI_DOCK_CENTER, &x, &y, &w, &h) &&
		near(x, 184.0f) && near(w, 292.0f), "dock: centre follows zone size");
	vgui_dock_set_zone_size(dock, VGUI_DOCK_LEFT, -1.0f);
	check(near(vgui_dock_get_zone_size(dock, VGUI_DOCK_LEFT), 140.0f),		"dock: negative zone size restores default");
	vgui_layout(ui);

	dock_cb cb;
	vgui_dock_on_activate(dock, on_dock_activate, &cb);
	vgui_dock_on_close(dock, on_dock_close, &cb);
	vgui_dock_on_change(dock, on_dock_change, &cb);

	check(vgui_dock_activate(dock, ia) == 1 &&
		vgui_dock_get_active(dock, VGUI_DOCK_LEFT) == ia, "dock: activate selects panel");
	check(cb.activates == 1 && cb.last_activate == ia, "dock: activate callback");
	vgui_layout(ui);
	check(vgui_widget_get_visible(pa) == 1 && vgui_widget_get_visible(pb) == 0,		"dock: activation switches visible page");

	vgui_layout(ui);
	check(vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th), "dock: tab rect for click");
	click_at(ui, tx + tw * 0.5f, ty + th * 0.5f);
	check(vgui_dock_get_active(dock, VGUI_DOCK_LEFT) == ib && cb.activates == 2,		"dock: clicking a tab activates it");

	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th);
	click_at(ui, tx + tw - 10.0f, ty + th * 0.5f);
	check(vgui_dock_is_open(dock, ib) == 0 && cb.closes == 1 && cb.last_close == ib,		"dock: tab close glyph closes panel");
	check(vgui_dock_get_active(dock, VGUI_DOCK_LEFT) == ia,		"dock: closing activates another zone panel");
	check(vgui_dock_get_zone_count(dock, VGUI_DOCK_LEFT) == 2 &&
		vgui_dock_get_index(dock, ib) == 1, "dock: closed panel stays in zone order");
	check(vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th) == 0,		"dock: closed panel has no tab rect");
	vgui_layout(ui);
	check(vgui_widget_get_visible(pb) == 0, "dock: closed panel stays hidden");

	check(vgui_dock_restore(dock, ib) == 1 && vgui_dock_is_open(dock, ib) == 1 &&
		vgui_dock_get_active(dock, VGUI_DOCK_LEFT) == ib, "dock: restore reopens panel");
	check(cb.activates == 3, "dock: restore emits activate callback");
	vgui_layout(ui);
	check(vgui_widget_get_visible(pb) == 1, "dock: restored panel is visible");

	vgui_dock_set_title(dock, ib, "Bee");
	check(std::string(vgui_dock_get_title(dock, ib)) == "Bee", "dock: set title");
	vgui_dock_set_title(dock, ib, "B");

	// 标签图标:宽度预留 + set/get/clear 往返。
	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th);
	float width_no_icon = tw;
	check(vgui_dock_get_icon(dock, ib) == nullptr, "dock: icon defaults to null");
	uint32_t icon_pixels[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
	vgui_texture_desc icon_desc = {};
	icon_desc.width = 2;
	icon_desc.height = 2;
	icon_desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	icon_desc.pixels = icon_pixels;
	vgui_texture* icon_tex = vgui_texture_create(ui, &icon_desc);
	check(icon_tex != nullptr, "dock: icon texture created");
	vgui_dock_set_icon(dock, ib, icon_tex);
	check(vgui_dock_get_icon(dock, ib) == icon_tex, "dock: set/get icon");
	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th);
	check(near(tw, width_no_icon + 22.0f),
		"dock: tab width reserves icon area (16+6)");
	vgui_dock_set_icon(dock, ib, nullptr);
	check(vgui_dock_get_icon(dock, ib) == nullptr, "dock: clear icon");
	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th);
	check(near(tw, width_no_icon), "dock: tab width restored after clear");
	vgui_dock_set_emoji(dock, ib, "\xe2\x9a\x99");
	check(std::string(vgui_dock_get_emoji(dock, ib)) == "\xe2\x9a\x99",
		"dock: set/get emoji");
	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th);
	check(near(tw, width_no_icon + 22.0f), "dock: emoji reserves the same area");
	vgui_dock_set_emoji(dock, ib, nullptr);
	check(vgui_dock_get_emoji(dock, ib) != nullptr &&
		std::string(vgui_dock_get_emoji(dock, ib)).empty(), "dock: clear emoji");
	vgui_texture_destroy(icon_tex);

	// 右键标签/浮动标题:事件携带 item(TabView 同款契约),宿主据此建菜单。
	dock_event_log log;
	vgui_widget_on_event(dock, on_dock_event_log, &log);
	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th);
	vgui_input_mouse_move(ui, tx + tw * 0.5f, ty + th * 0.5f);
	vgui_input_mouse_down(ui, 3, tx + tw * 0.5f, ty + th * 0.5f, 1);
	vgui_input_mouse_up(ui, 3, tx + tw * 0.5f, ty + th * 0.5f, 1);
	check(log.count == 1 && log.button == 3 && log.item == ib && log.index == 1,
		"dock: right-click tab carries item and zone index");
	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th);
	vgui_input_mouse_down(ui, 1, tx + tw * 0.5f, ty + th * 0.5f, 1);
	vgui_input_mouse_up(ui, 1, tx + tw * 0.5f, ty + th * 0.5f, 1);
	check(log.count == 2 && log.button == 1 && log.item == ib,
		"dock: left-click tab also carries item (TabView parity)");

	vgui_dock_set_closeable(dock, ib, 0);
	check(vgui_dock_get_closeable(dock, ib) == 0, "dock: clear closeable");
	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th);
	int closes_before = cb.closes;
	click_at(ui, tx + tw - 10.0f, ty + th * 0.5f);
	check(vgui_dock_is_open(dock, ib) == 1 && cb.closes == closes_before,		"dock: non-closeable tab ignores close glyph");
	vgui_dock_set_closeable(dock, ib, 1);

	check(vgui_dock_close(dock, ib) == 1 && vgui_dock_is_open(dock, ib) == 0 &&
		cb.closes == closes_before + 1, "dock: API close");
	check(vgui_dock_restore(dock, ib) == 1 && vgui_dock_is_open(dock, ib) == 1,		"dock: API restore");

	int activates_before = cb.activates;
	check(vgui_dock_set_zone(dock, ia, VGUI_DOCK_RIGHT, 0) == 1,		"dock: move panel to another zone");
	check(vgui_dock_get_zone(dock, ia) == VGUI_DOCK_RIGHT &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_LEFT) == 1 &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_RIGHT) == 2,		"dock: zone counts after move");
	check(vgui_dock_get_zone_at(dock, VGUI_DOCK_RIGHT, 0) == ia &&
		vgui_dock_get_active(dock, VGUI_DOCK_RIGHT) == ia,		"dock: moved panel takes requested index and becomes active");
	check(cb.activates == activates_before + 1, "dock: move emits activate callback");
	check(vgui_dock_set_zone(dock, ia, VGUI_DOCK_LEFT, 1) == 1 &&
		vgui_dock_get_zone_at(dock, VGUI_DOCK_LEFT, 0) == ib &&
		vgui_dock_get_zone_at(dock, VGUI_DOCK_LEFT, 1) == ia &&
		vgui_dock_get_active(dock, VGUI_DOCK_LEFT) == ia,		"dock: move back to requested index");

	vgui_layout(ui);
	float ax = 0, ay = 0, aw = 0, ah = 0;
	float bx = 0, by = 0, bw = 0, bh = 0;
	vgui_dock_get_tab_rect(dock, ia, &ax, &ay, &aw, &ah);
	vgui_dock_get_tab_rect(dock, ib, &bx, &by, &bw, &bh);
	vgui_input_mouse_move(ui, ax + aw * 0.5f, ay + ah * 0.5f);
	vgui_input_mouse_down(ui, 1, ax + aw * 0.5f, ay + ah * 0.5f, 1);
	vgui_input_mouse_move(ui, bx + bw * 0.25f, by + bh * 0.5f);
	vgui_input_mouse_up(ui, 1, bx + bw * 0.25f, by + bh * 0.5f, 1);
	check(vgui_dock_get_zone_at(dock, VGUI_DOCK_LEFT, 0) == ia &&
		vgui_dock_get_zone_at(dock, VGUI_DOCK_LEFT, 1) == ib,		"dock: dragging a tab reorders within its zone");

	activates_before = cb.activates;
	check(vgui_dock_float(dock, ir, 100.0f, 100.0f, 240.0f, 160.0f) == 1,		"dock: float panel");
	check(vgui_dock_is_floating(dock, ir) == 1 &&
		vgui_dock_get_zone(dock, ir) == VGUI_DOCK_FLOATING &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_RIGHT) == 0 &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_FLOATING) == 1,		"dock: floating panel leaves its zone");
	check(cb.activates == activates_before + 1, "dock: float emits activate callback");
	float fx = 0, fy = 0, fw = 0, fh = 0;
	check(vgui_dock_get_floating_rect(dock, ir, &fx, &fy, &fw, &fh) &&
		near(fx, 100.0f) && near(fy, 100.0f) && near(fw, 240.0f) && near(fh, 160.0f),		"dock: floating rect");
	vgui_layout(ui);
	vgui_widget_get_rect(pr, &x, &y, &w, &h);
	check(near(x, 100.0f) && near(y, 124.0f) && near(w, 240.0f) && near(h, 136.0f),		"dock: floating page content rect");

	vgui_dock_set_floating_rect(dock, ir, -100.0f, -100.0f, 240.0f, 160.0f);
	vgui_dock_get_floating_rect(dock, ir, &fx, &fy, &fw, &fh);
	check(near(fx, 20.0f) && near(fy, 20.0f), "dock: floating rect is clamped to dock");
	vgui_dock_set_floating_rect(dock, ir, 100.0f, 100.0f, 240.0f, 160.0f);

	check(vgui_dock_float(dock, icons, 0.0f, 0.0f, 0.0f, 0.0f) == 1,		"dock: float with default size");
	vgui_dock_get_floating_rect(dock, icons, &fx, &fy, &fw, &fh);
	check(near(fx, 200.0f) && near(fy, 150.0f) && near(fw, 240.0f) && near(fh, 160.0f),		"dock: origin centres default floating frame");
	check(vgui_dock_get_zone_count(dock, VGUI_DOCK_BOTTOM) == 0 &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_FLOATING) == 2,		"dock: multiple floating panels");

	vgui_dock_activate(dock, ir);
	check(vgui_dock_get_zone_at(dock, VGUI_DOCK_FLOATING, 1) == ir &&
		vgui_dock_get_active(dock, VGUI_DOCK_FLOATING) == ir,		"dock: activating floating panel raises it");

	// Restoring a closed frame that is not topmost must raise it again.
	vgui_dock_activate(dock, icons);
	check(vgui_dock_get_zone_at(dock, VGUI_DOCK_FLOATING, 1) == icons,		"dock: activating the other floating panel raises it");
	vgui_dock_activate(dock, ir);
	check(vgui_dock_close(dock, icons) == 1 && vgui_dock_is_open(dock, icons) == 0,		"dock: close lower floating panel");
	check(vgui_dock_restore(dock, icons) == 1 &&
		vgui_dock_get_zone_at(dock, VGUI_DOCK_FLOATING, 1) == icons &&
		vgui_dock_get_active(dock, VGUI_DOCK_FLOATING) == icons,		"dock: restoring a floating panel raises it");
	vgui_dock_activate(dock, ir);

	vgui_layout(ui);
	vgui_dock_get_floating_rect(dock, ir, &fx, &fy, &fw, &fh);
	closes_before = cb.closes;
	click_at(ui, fx + fw - 10.0f, fy + 12.0f);
	check(vgui_dock_is_open(dock, ir) == 0 && cb.closes == closes_before + 1,		"dock: floating close glyph closes panel");
	check(vgui_dock_get_zone_count(dock, VGUI_DOCK_FLOATING) == 2 &&
		vgui_dock_get_tab_rect(dock, ir, &tx, &ty, &tw, &th) == 0,		"dock: closed floating panel stays in float order");
	check(vgui_dock_restore(dock, ir) == 1 && vgui_dock_is_open(dock, ir) == 1 &&
		vgui_dock_get_active(dock, VGUI_DOCK_FLOATING) == ir,		"dock: restore floating panel");

	vgui_layout(ui);
	vgui_dock_get_floating_rect(dock, ir, &fx, &fy, &fw, &fh);
	vgui_input_mouse_move(ui, fx + 30.0f, fy + 10.0f);
	vgui_input_mouse_down(ui, 1, fx + 30.0f, fy + 10.0f, 1);
	vgui_input_mouse_move(ui, fx + 60.0f, fy + 40.0f);
	vgui_input_mouse_up(ui, 1, fx + 60.0f, fy + 40.0f, 1);
	vgui_dock_get_floating_rect(dock, ir, &fx, &fy, &fw, &fh);
	check(near(fx, 130.0f) && near(fy, 130.0f),		"dock: dragging the floating title moves the frame");

	vgui_layout(ui);
	vgui_dock_get_floating_rect(dock, ir, &fx, &fy, &fw, &fh);
	int log_before = log.count;
	vgui_input_mouse_move(ui, fx + fw * 0.5f, fy + 10.0f);
	vgui_input_mouse_down(ui, 3, fx + fw * 0.5f, fy + 10.0f, 1);
	vgui_input_mouse_up(ui, 3, fx + fw * 0.5f, fy + 10.0f, 1);
	check(log.count == log_before + 1 && log.button == 3 && log.item == ir &&
		log.index == -1, "dock: right-click floating title carries item");

	vgui_layout(ui);
	vgui_dock_get_floating_rect(dock, ir, &fx, &fy, &fw, &fh);
	vgui_input_mouse_move(ui, fx + 30.0f, fy + 10.0f);
	vgui_input_mouse_down(ui, 1, fx + 30.0f, fy + 10.0f, 1);
	vgui_input_mouse_move(ui, 155.0f, 32.0f);
	vgui_input_mouse_up(ui, 1, 155.0f, 32.0f, 1);
	check(vgui_dock_is_floating(dock, ir) == 0 &&
		vgui_dock_get_zone(dock, ir) == VGUI_DOCK_LEFT &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_LEFT) == 3,		"dock: dragging a frame to a tab bar redocks it");
	check(vgui_dock_get_active(dock, VGUI_DOCK_LEFT) == ir &&
		vgui_dock_get_zone_at(dock, VGUI_DOCK_LEFT, 2) == ir,		"dock: redocked panel is active at the drop index");

	// Persistence round trip: zone order and floating geometry are public state.
	float saved_fx = 0, saved_fy = 0, saved_fw = 0, saved_fh = 0;
	vgui_dock_get_floating_rect(dock, icons, &saved_fx, &saved_fy, &saved_fw, &saved_fh);
	int saved_index = vgui_dock_get_index(dock, ir);
	vgui_widget* dock2 = vgui_widget_add(vgui_root(ui), VGUI_DOCK, nullptr);
	vgui_widget_set_pos(dock2, 20.0f, 20.0f);
	vgui_widget_set_size(dock2, 600.0f, 420.0f);
	auto add2 = [&](const char* id, const char* title, vgui_dock_zone zone, vgui_widget* page)
		{
			vgui_dock_panel_desc d;
			vgui_dock_panel_desc_default(&d);
			d.id = id;
			d.title = title;
			d.zone = zone;
			d.panel = page;
			return vgui_dock_add(dock2, &d);
		};
	vgui_item_id jb = add2("b", "B", VGUI_DOCK_LEFT, vgui_widget_create(ui, VGUI_PANEL, nullptr));
	vgui_item_id ja = add2("a", "A", VGUI_DOCK_LEFT, vgui_widget_create(ui, VGUI_PANEL, nullptr));
	vgui_item_id jr = add2("r", "R", VGUI_DOCK_LEFT, vgui_widget_create(ui, VGUI_PANEL, nullptr));
	vgui_dock_panel_desc fd;
	vgui_dock_panel_desc_default(&fd);
	fd.id = "c";
	fd.title = "C";
	fd.panel = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	fd.zone = VGUI_DOCK_FLOATING;
	fd.x = saved_fx;
	fd.y = saved_fy;
	fd.width = saved_fw;
	fd.height = saved_fh;
	vgui_item_id jc = vgui_dock_add(dock2, &fd);
	check(jb && ja && jr && jc, "dock: recreated panels get ids");
	check(vgui_dock_get_zone_count(dock2, VGUI_DOCK_LEFT) == 3 &&
		vgui_dock_get_zone_at(dock2, VGUI_DOCK_LEFT, 2) == jr &&
		vgui_dock_get_index(dock2, jr) == saved_index,		"dock: persistence restores zone order");
	check(vgui_dock_get_floating_rect(dock2, jc, &x, &y, &w, &h) &&
		near(x, saved_fx) && near(y, saved_fy) && near(w, saved_fw) && near(h, saved_fh),		"dock: persistence restores floating rect");
	vgui_dock_clear(dock2);
	vgui_widget_destroy(dock2);

	// Collapse every side zone, then drop tabs near the dock edges.  Only
	// collapsed zones use positional inference.
	vgui_dock_float(dock, ia, 0.0f, 0.0f, 0.0f, 0.0f);
	vgui_dock_float(dock, ir, 300.0f, 160.0f, 0.0f, 0.0f);
	vgui_dock_set_zone(dock, ib, VGUI_DOCK_CENTER, 0);
	vgui_layout(ui);
	check(vgui_dock_get_zone_rect(dock, VGUI_DOCK_LEFT, &x, &y, &w, &h) == 0 &&
		vgui_dock_get_zone_rect(dock, VGUI_DOCK_RIGHT, &x, &y, &w, &h) == 0 &&
		vgui_dock_get_zone_rect(dock, VGUI_DOCK_BOTTOM, &x, &y, &w, &h) == 0,		"dock: empty side zones collapse");

	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th);
	vgui_input_mouse_move(ui, tx + tw * 0.5f, ty + th * 0.5f);
	vgui_input_mouse_down(ui, 1, tx + tw * 0.5f, ty + th * 0.5f, 1);
	vgui_input_mouse_move(ui, 30.0f, 200.0f);
	vgui_input_mouse_up(ui, 1, 30.0f, 200.0f, 1);
	check(vgui_dock_get_zone(dock, ib) == VGUI_DOCK_LEFT &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_LEFT) == 1,		"dock: drop infers a collapsed left zone");

	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th);
	vgui_input_mouse_move(ui, tx + tw * 0.5f, ty + th * 0.5f);
	vgui_input_mouse_down(ui, 1, tx + tw * 0.5f, ty + th * 0.5f, 1);
	vgui_input_mouse_move(ui, 610.0f, 200.0f);
	vgui_input_mouse_up(ui, 1, 610.0f, 200.0f, 1);
	check(vgui_dock_get_zone(dock, ib) == VGUI_DOCK_RIGHT &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_RIGHT) == 1,		"dock: drop infers a collapsed right zone");

	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, ib, &tx, &ty, &tw, &th);
	vgui_input_mouse_move(ui, tx + tw * 0.5f, ty + th * 0.5f);
	vgui_input_mouse_down(ui, 1, tx + tw * 0.5f, ty + th * 0.5f, 1);
	vgui_input_mouse_move(ui, 300.0f, 410.0f);
	vgui_input_mouse_up(ui, 1, 300.0f, 410.0f, 1);
	check(vgui_dock_get_zone(dock, ib) == VGUI_DOCK_BOTTOM &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_BOTTOM) == 1,		"dock: drop infers a collapsed bottom zone");

	// Wide tabs overflow the centre strip.  Wheel scrolling must survive the
	// next layout instead of snapping the active tab back into view.
	vgui_style wide = style;
	wide.dock.tab_min_width = 100.0f;
	wide.dock.tab_max_width = 100.0f;
	vgui_context_set_style(ui, &wide);
	vgui_item_id wheel_last = 0;
	for (int i = 0; i < 7; ++i)
	{
		char title[8];
		char sid[8];
		std::snprintf(title, sizeof(title), "T%d", i + 1);
		std::snprintf(sid, sizeof(sid), "t%d", i + 1);
		vgui_widget* page = vgui_widget_create(ui, VGUI_PANEL, nullptr);
		vgui_dock_panel_desc d;
		vgui_dock_panel_desc_default(&d);
		d.id = sid;
		d.title = title;
		d.panel = page;
		d.zone = VGUI_DOCK_CENTER;
		vgui_item_id added = vgui_dock_add(dock, &d);
		if (i == 6) wheel_last = added;
	}
	check(wheel_last != 0 && vgui_dock_get_zone_count(dock, VGUI_DOCK_CENTER) == 8,		"dock: centre tabs overflow");
	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, wheel_last, &tx, &ty, &tw, &th);
	float before_wheel_x = tx;
	vgui_dock_get_zone_rect(dock, VGUI_DOCK_CENTER, &x, &y, &w, &h);
	vgui_input_mouse_move(ui, x + 10.0f, y + 12.0f);
	vgui_input_mouse_wheel(ui, 0.0f, 1.0f);
	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, wheel_last, &tx, &ty, &tw, &th);
	check(tx > before_wheel_x + 1.0f, "dock: wheel scrolls the tab strip");
	float wheel_x = tx;
	vgui_layout(ui);
	vgui_dock_get_tab_rect(dock, wheel_last, &tx, &ty, &tw, &th);
	check(near(tx, wheel_x), "dock: wheel scroll is not reset by layout");

	int count_before = vgui_dock_get_count(dock);
	vgui_widget* detached = vgui_dock_detach(dock, im);
	check(detached == pm && vgui_dock_get_count(dock) == count_before - 1,		"dock: detach removes panel");
	check(vgui_widget_get_parent(pm) == nullptr && vgui_widget_get_visible(pm) == 1 &&
		vgui_dock_get_panel(dock, im) == nullptr && vgui_dock_find(dock, "m") == 0,		"dock: detach returns page ownership");
	vgui_widget_destroy(pm);

	count_before = vgui_dock_get_count(dock);
	vgui_item_id first_center = vgui_dock_get_zone_at(dock, VGUI_DOCK_CENTER, 0);
	check(vgui_dock_remove(dock, first_center) == 1 &&
		vgui_dock_get_count(dock) == count_before - 1 &&
		vgui_dock_get_panel(dock, first_center) == nullptr,		"dock: remove destroys panel");

	vgui_dock_clear(dock);
	check(vgui_dock_get_count(dock) == 0, "dock: clear removes all panels");
	check(vgui_dock_get_zone_count(dock, VGUI_DOCK_LEFT) == 0 &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_RIGHT) == 0 &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_BOTTOM) == 0 &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_CENTER) == 0 &&
		vgui_dock_get_zone_count(dock, VGUI_DOCK_FLOATING) == 0,		"dock: clear resets zone orders");
	vgui_widget_destroy(dock);

	// A style block from before the dock existed restores every default.
	vgui_style zeroed = wide;
	zeroed.dock = {};
	vgui_context_set_style(ui, &zeroed);
	vgui_style got_style;
	vgui_context_get_style(ui, &got_style);
	check(near(got_style.dock.left_width, 200.0f) &&
		near(got_style.dock.right_width, 220.0f) &&
		near(got_style.dock.bottom_height, 180.0f) &&
		near(got_style.dock.tab_height, 30.0f) &&
		near(got_style.dock.floating_width, 360.0f) &&
		near(got_style.dock.floating_height, 260.0f) &&
		near(got_style.dock.drag_threshold, 4.0f),		"dock: zeroed style restores defaults");

	// A legacy theme with zeroed dock colours falls back to the palette.
	vgui_theme saved_theme;
	vgui_context_get_theme(ui, &saved_theme);
	vgui_theme old = {};
	old.text = 0xFFEEEEEE;
	old.panel_bg = 0xFF202020;
	old.panel_border = 0xFF555555;
	old.button_bg = 0xFF303030;
	old.button_border = 0xFF555555;
	old.menu_bg = 0xFF282828;
	old.menu_border = 0xFF4A4A4A;
	vgui_context_set_theme(ui, &old);
	vgui_theme got_theme;
	vgui_context_get_theme(ui, &got_theme);
	check(got_theme.dock_bg == old.panel_bg &&
		got_theme.dock_border == old.panel_border &&
		got_theme.dock_tab_bg == old.button_bg &&
		got_theme.dock_tab_active == old.panel_bg &&
		got_theme.dock_tab_text == old.text &&
		got_theme.dock_floating_bg == old.menu_bg &&
		got_theme.dock_floating_border == old.menu_border &&
		got_theme.dock_floating_title == old.button_bg,		"dock: legacy theme fallback colours");
	vgui_context_set_theme(ui, &saved_theme);
	vgui_context_set_style(ui, &base);
}

/* F03 generic drag & drop: row drag sources, drop target routing, accept /
 * reject feedback and the OS file drop bridge. */

struct drag_state
{
	int accepts = 0;
	int hovers = 0;
	int drops = 0;
	int drag_calls = 0;
	bool reject = false;
	std::string last_text;
	std::vector<std::string> last_files;
	vgui_drop_hint last_hint = {};
};

static int dd_can_accept(void* user, const vgui_drag_payload* payload)
{
	drag_state* s = (drag_state*)user;
	if (s->reject || !payload) return 0;
	if (payload->kind == VGUI_DRAG_TEXT || payload->kind == VGUI_DRAG_FILES)
	{
		s->accepts++;
		return 1;
	}
	return 0;
}

static void dd_hover(void* user, const vgui_drag_payload* payload, float x, float y,
	vgui_drop_hint* hint)
{
	(void)payload;
	(void)x;
	drag_state* s = (drag_state*)user;
	s->hovers++;
	if (hint)
	{
		hint->kind = VGUI_DROP_HINT_LINE;
		hint->x = 0.0f;
		hint->y = y;
		hint->w = 100.0f;
		hint->h = 2.0f;
		s->last_hint = *hint;
	}
}

static int dd_drop(void* user, const vgui_drag_payload* payload, float x, float y)
{
	(void)x;
	(void)y;
	drag_state* s = (drag_state*)user;
	s->drops++;
	if (payload)
	{
		s->last_text = payload->text ? payload->text : "";
		s->last_files.clear();
		for (int i = 0; i < payload->file_count; ++i)
		{
			if (payload->files && payload->files[i])
				s->last_files.push_back(payload->files[i]);
		}
	}
	return 1;
}

static int dd_row_drag(void* user, vgui_item_id item, int index, vgui_drag_payload* out)
{
	(void)item;
	(void)index;
	static const char* kDraggedText = "dragged row";
	((drag_state*)user)->drag_calls++;
	if (out)
	{
		out->kind = VGUI_DRAG_TEXT;
		out->text = kDraggedText;
	}
	return 1;
}

static void test_drag_drop(vgui_context* ui, const vgui_style& style)
{
	vgui_widget* list = vgui_widget_add(vgui_root(ui), VGUI_LIST, nullptr);
	vgui_widget_set_id(list, "drag-list");
	vgui_widget_set_pos(list, 10.0f, 10.0f);
	vgui_widget_set_size(list, 200.0f, 150.0f);
	vgui_list_add_item(list, "one", nullptr);
	vgui_list_add_item(list, "two", nullptr);
	vgui_list_add_item(list, "three", nullptr);

	drag_state ds;
	vgui_list_set_row_drag(list, dd_row_drag, &ds);

	vgui_widget* zone = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_id(zone, "drop-zone");
	vgui_widget_set_pos(zone, 400.0f, 10.0f);
	vgui_widget_set_size(zone, 200.0f, 150.0f);

	vgui_drop_target target = {};
	target.can_accept = dd_can_accept;
	target.hover = dd_hover;
	target.drop = dd_drop;
	target.user = &ds;
	vgui_widget_set_drop_target(zone, &target);

	vgui_update(ui, 0.016f);
	float lx = 0.0f, ly = 0.0f, lw = 0.0f, lh = 0.0f;
	vgui_widget_get_rect(list, &lx, &ly, &lw, &lh);
	(void)lw;
	(void)lh;
	float zx = 0.0f, zy = 0.0f, zw = 0.0f, zh = 0.0f;
	vgui_widget_get_rect(zone, &zx, &zy, &zw, &zh);
	const float row0_y = ly + style.list.padding_y + style.list.row_height * 0.5f;
	const float zone_cx = zx + zw * 0.5f;
	const float zone_cy = zy + zh * 0.5f;

	// Sub-threshold moves do not start a drag.
	vgui_input_mouse_move(ui, lx + 30.0f, row0_y);
	vgui_input_mouse_down(ui, 1, lx + 30.0f, row0_y, 1);
	vgui_input_mouse_move(ui, lx + 32.0f, row0_y + 2.0f);
	check(vgui_drag_active(ui) == 0 && ds.drag_calls == 0,		"drag: threshold suppresses tiny moves");

	// Crossing the threshold starts the drag and routes the hover.
	vgui_input_mouse_move(ui, zone_cx, zone_cy);
	check(vgui_drag_active(ui) == 1 && ds.drag_calls == 1,		"drag: row drag starts past the threshold");
	check(vgui_drag_hover_target(ui) == zone, "drag: hover target resolves");
	check(ds.accepts == 1 && ds.hovers >= 1, "drag: accept + hover callbacks");
	check(ds.last_hint.kind == VGUI_DROP_HINT_LINE, "drag: hover hint recorded");
	{
		vgui_drop_hint live = {};
		check(vgui_drag_hint(ui, &live) == 1 &&
			live.kind == ds.last_hint.kind && live.w == ds.last_hint.w &&
			live.x == ds.last_hint.x, "drag: live hint query");
		check(vgui_drag_hint(ui, nullptr) == 0, "drag: null hint rejected");
	}

	// Release delivers the payload and ends the drag.
	vgui_input_mouse_up(ui, 1, zone_cx, zone_cy, 1);
	check(ds.drops == 1 && ds.last_text == "dragged row",		"drag: drop delivers the payload");
	check(vgui_drag_active(ui) == 0, "drag: release ends the drag");
	check(vgui_drag_hint(ui, &ds.last_hint) == 0,		"drag: hint query clears after drop");

	// A rejected payload never reaches drop.
	ds.reject = true;
	vgui_input_mouse_move(ui, lx + 30.0f, row0_y);
	vgui_input_mouse_down(ui, 1, lx + 30.0f, row0_y, 1);
	vgui_input_mouse_move(ui, zone_cx, zone_cy);
	check(vgui_drag_active(ui) == 1 && vgui_drag_hover_target(ui) == nullptr,		"drag: rejected payload has no hover target");
	vgui_input_mouse_up(ui, 1, zone_cx, zone_cy, 1);
	check(ds.drops == 1, "drag: rejected drop is not delivered");

	// begin/cancel via the C API.
	vgui_drag_payload payload = {};
	payload.kind = VGUI_DRAG_TEXT;
	payload.text = "manual";
	check(vgui_begin_drag(ui, list, &payload) == 1, "drag: begin_drag starts");
	check(vgui_drag_active(ui) == 1, "drag: manual drag is active");
	vgui_cancel_drag(ui);
	check(vgui_drag_active(ui) == 0, "drag: cancel ends the drag");
	payload.kind = VGUI_DRAG_NONE;
	check(vgui_begin_drag(ui, list, &payload) == 0, "drag: none payload rejected");

	// The descriptor is copied: a stack-local vgui_drop_target that leaves
	// scope right after attaching must keep routing (the demo and the SDL3
	// host both attach from a build function's frame).
	vgui_widget* zone2 = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_id(zone2, "drop-zone-copy");
	vgui_widget_set_pos(zone2, 400.0f, 300.0f);
	vgui_widget_set_size(zone2, 200.0f, 150.0f);
	drag_state ds2;
	{
		vgui_drop_target scoped = {};
		scoped.can_accept = dd_can_accept;
		scoped.hover = dd_hover;
		scoped.drop = dd_drop;
		scoped.user = &ds2;
		vgui_widget_set_drop_target(zone2, &scoped);
	}
	vgui_update(ui, 0.016f);
	float z2x = 0.0f, z2y = 0.0f, z2w = 0.0f, z2h = 0.0f;
	vgui_widget_get_rect(zone2, &z2x, &z2y, &z2w, &z2h);
	const float z2cx = z2x + z2w * 0.5f;
	const float z2cy = z2y + z2h * 0.5f;
	const char* one_file[] = { "assets/copy.png" };
	check(vgui_input_drop_files(ui, one_file, 1, z2cx, z2cy) == 1,
		"drag: target survives its descriptor's scope");
	check(ds2.drops == 1 && ds2.last_files.size() == 1,
		"drag: scoped target delivers the payload");
	vgui_widget_set_drop_target(zone2, nullptr);
	check(vgui_input_drop_files(ui, one_file, 1, z2cx, z2cy) == 0,
		"drag: null detaches the target");

	// OS file drop bridge: one-shot hover + drop over the zone.
	ds.reject = false;
	const char* files[] = { "assets/texture.png", "assets/model.glb" };
	check(vgui_input_drop_files(ui, files, 2, zone_cx, zone_cy) == 1,		"drag: file drop accepted");
	check(ds.last_files.size() == 2 && ds.last_files[1] == "assets/model.glb",		"drag: file payload carried through");
	check(vgui_input_drop_files(ui, files, 2, 100.0f, 600.0f) == 0,		"drag: file drop outside any target is refused");
	check(vgui_drag_active(ui) == 0, "drag: file drop leaves no drag state");
}

/* Nested-layout drag & drop, mirroring the demo card (scrollable column page
 * -> card -> row -> list + growing zone).  The drop descriptor is attached from
 * an inner scope and the stack is clobbered afterwards: the core must keep its
 * own copy, otherwise the callbacks dangle (this crashed the demo). */
struct nested_drop_state
{
	vgui_widget* info = nullptr;
	int drops = 0;
	std::string text;
};

static volatile int g_stack_sink = 0;

static void clobber_stack()
{
	volatile unsigned char buf[4096];
	for (size_t i = 0; i < sizeof(buf); ++i) buf[i] = (unsigned char)(i * 31u + 7u);
	g_stack_sink += buf[1024];
}

static int nd_can_accept(void* user, const vgui_drag_payload* payload)
{
	(void)user;
	return payload && payload->kind == VGUI_DRAG_TEXT ? 1 : 0;
}

static void nd_hover(void* user, const vgui_drag_payload* payload, float x, float y,
	vgui_drop_hint* hint)
{
	(void)user;
	(void)payload;
	(void)x;
	(void)y;
	if (hint)
	{
		hint->kind = VGUI_DROP_HINT_RECT;
		hint->x = 0.0f;
		hint->y = 0.0f;
		hint->w = 10.0f;
		hint->h = 10.0f;
	}
}

static int nd_drop(void* user, const vgui_drag_payload* payload, float x, float y)
{
	(void)x;
	(void)y;
	nested_drop_state* s = (nested_drop_state*)user;
	if (!s) return 0;
	s->drops++;
	s->text = (payload && payload->text) ? payload->text : "";
	if (s->info)
		vgui_widget_set_text(s->info, s->text.c_str());
	return 1;
}

static void test_drag_drop_nested(vgui_context* ui, const vgui_style& style)
{
	vgui_widget* page = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_pos(page, 0.0f, 0.0f);
	vgui_widget_set_size(page, 1080.0f, 860.0f);
	vgui_widget_set_layout(page, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_padding(page, 14, 14, 14, 14);
	vgui_widget_set_gap(page, 10);
	vgui_widget_set_align_items(page, VGUI_ALIGN_STRETCH);
	vgui_panel_set_scrollable(page, 0, 1);

	vgui_widget* c = vgui_widget_add(page, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(c, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_padding(c, 12, 10, 12, 12);
	vgui_widget_set_gap(c, 8);
	vgui_widget_set_align_items(c, VGUI_ALIGN_STRETCH);
	vgui_widget_add(c, VGUI_LABEL, "Drag & Drop");
	vgui_widget_add(c, VGUI_LABEL, "drag a row onto the zone");

	vgui_widget* r = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(r, VGUI_LAYOUT_ROW);
	vgui_widget_set_background(r, 0);
	vgui_widget_set_border(r, 0, 0);
	vgui_widget_set_padding(r, 0, 0, 0, 0);
	vgui_widget_set_gap(r, 10);
	vgui_widget_set_align_items(r, VGUI_ALIGN_STRETCH);

	vgui_widget* list = vgui_widget_add(r, VGUI_LIST, nullptr);
	vgui_widget_set_id(list, "nested-drag-list");
	vgui_widget_set_size(list, 220, 120);
	vgui_list_add_item(list, "drag me", nullptr);
	vgui_list_add_item(list, "material", nullptr);
	drag_state ds;
	vgui_list_set_row_drag(list, dd_row_drag, &ds);

	vgui_widget* zone = vgui_widget_add(r, VGUI_PANEL, nullptr);
	vgui_widget_set_id(zone, "nested-drop-zone");
	vgui_widget_set_grow(zone, 1.0f);
	vgui_widget_set_min_size(zone, 220, 120);
	vgui_widget_set_layout(zone, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_padding(zone, 10, 10, 10, 10);
	vgui_widget_set_align_items(zone, VGUI_ALIGN_CENTER);
	nested_drop_state nst;
	nst.info = vgui_widget_add(zone, VGUI_LABEL, "drop here");
	{
		vgui_drop_target target = {};
		target.can_accept = nd_can_accept;
		target.hover = nd_hover;
		target.drop = nd_drop;
		target.user = &nst;
		vgui_widget_set_drop_target(zone, &target);
	}
	clobber_stack();

	vgui_update(ui, 0.016f);
	float lx = 0.0f, ly = 0.0f, lw = 0.0f, lh = 0.0f;
	vgui_widget_get_rect(list, &lx, &ly, &lw, &lh);
	float zx = 0.0f, zy = 0.0f, zw = 0.0f, zh = 0.0f;
	vgui_widget_get_rect(zone, &zx, &zy, &zw, &zh);
	check(lw > 200.0f && zw > lw, "drag nested: zone grows beside the list");

	const float row_y = ly + style.list.padding_y + style.list.row_height * 0.5f;
	const float zcx = zx + zw * 0.5f;
	const float zcy = zy + zh * 0.5f;
	vgui_input_mouse_move(ui, lx + 30.0f, row_y);
	vgui_input_mouse_down(ui, 1, lx + 30.0f, row_y, 1);
	vgui_input_mouse_move(ui, zcx, zcy);
	check(vgui_drag_active(ui) == 1 && vgui_drag_hover_target(ui) == zone,
		"drag nested: row drag reaches the nested zone");
	vgui_input_mouse_up(ui, 1, zcx, zcy, 1);
	check(nst.drops == 1 && nst.text == "dragged row",
		"drag nested: copied target delivers the payload");
	check(std::string(vgui_widget_get_text(nst.info)) == "dragged row",
		"drag nested: drop updates the zone label");

	vgui_widget_set_drop_target(zone, nullptr);
	vgui_widget_destroy(page);
}

static void test_i18n_rtl(vgui_context* ui)
{
	// ---- string table + text-key bindings ----
	vgui_context_set_string(ui, "en", "greeting", "Hello");
	vgui_context_set_string(ui, "zh", "greeting", "你好");
	vgui_context_set_string(ui, "en", "fallback.only", "Fallback");
	vgui_context_set_language(ui, "en");
	vgui_widget* label = vgui_widget_add(vgui_root(ui), VGUI_LABEL, nullptr);
	vgui_widget_set_text_key(label, "greeting");
	check(std::string(vgui_widget_get_text(label)) == "Hello", "i18n: key uses the en default");
	check(std::string(vgui_widget_get_text_key(label)) == "greeting", "i18n: key is queryable");

	vgui_context_set_language(ui, "zh");
	check(std::string(vgui_widget_get_text(label)) == "你好",		"i18n: language switch re-applies keys");
	vgui_context_set_language(ui, "ar");
	check(std::string(vgui_widget_get_text(label)) == "Hello",		"i18n: missing language falls back to en");
	check(std::string(vgui_context_translate(ui, "fallback.only")) == "Fallback",		"i18n: translate falls back to en");
	check(std::string(vgui_context_translate(ui, "no.such.key")) == "no.such.key",		"i18n: unknown key returns itself");

	vgui_widget_set_text(label, "literal");
	vgui_context_set_language(ui, "zh");
	check(std::string(vgui_widget_get_text(label)) == "literal",		"i18n: set_text clears the key binding");
	vgui_widget_set_text_key(label, "greeting");
	check(std::string(vgui_widget_get_text(label)) == "你好",		"i18n: rebinding applies the active language");
	vgui_context_set_language(ui, "");
	check(std::string(vgui_widget_get_text(label)) == "greeting",		"i18n: empty language shows the key verbatim");
	vgui_widget_destroy(label);

	// ---- RTL row: the first child moves to the right edge ----
	vgui_widget* row = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
	vgui_widget_set_pos(row, 10.0f, 10.0f);
	vgui_widget_set_size(row, 200.0f, 40.0f);
	vgui_widget_set_padding(row, 0, 0, 0, 0);
	vgui_widget_set_gap(row, 10.0f);
	vgui_widget* a = vgui_widget_add(row, VGUI_PANEL, nullptr);
	vgui_widget* b = vgui_widget_add(row, VGUI_PANEL, nullptr);
	vgui_widget* c = vgui_widget_add(row, VGUI_PANEL, nullptr);
	vgui_widget_set_size(a, 40, 20);
	vgui_widget_set_size(b, 60, 20);
	vgui_widget_set_size(c, 30, 20);

	vgui_context_set_direction(ui, VGUI_DIRECTION_LTR);
	check(vgui_context_get_direction(ui) == VGUI_DIRECTION_LTR,		"rtl: context reports LTR");
	vgui_layout(ui);
	float ax = 0, bx = 0, cx = 0;
	vgui_widget_get_rect(a, &ax, nullptr, nullptr, nullptr);
	vgui_widget_get_rect(b, &bx, nullptr, nullptr, nullptr);
	vgui_widget_get_rect(c, &cx, nullptr, nullptr, nullptr);
	check(near(ax, 10) && near(bx, 60) && near(cx, 130), "rtl: LTR row order");

	vgui_context_set_direction(ui, VGUI_DIRECTION_RTL);
	check(vgui_context_get_direction(ui) == VGUI_DIRECTION_RTL,		"rtl: context reports RTL");
	vgui_layout(ui);
	vgui_widget_get_rect(a, &ax, nullptr, nullptr, nullptr);
	vgui_widget_get_rect(b, &bx, nullptr, nullptr, nullptr);
	vgui_widget_get_rect(c, &cx, nullptr, nullptr, nullptr);
	check(near(ax, 170) && near(bx, 100) && near(cx, 60), "rtl: row is mirrored");

	// ---- column cross-axis alignment flips START/END ----
	vgui_widget* col = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_layout(col, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_pos(col, 10.0f, 60.0f);
	vgui_widget_set_size(col, 200.0f, 100.0f);
	vgui_widget_set_padding(col, 0, 0, 0, 0);
	vgui_widget_set_align_items(col, VGUI_ALIGN_START);
	vgui_widget* c1 = vgui_widget_add(col, VGUI_PANEL, nullptr);
	vgui_widget_set_size(c1, 40, 20);
	vgui_layout(ui);
	float c1x = 0;
	vgui_widget_get_rect(c1, &c1x, nullptr, nullptr, nullptr);
	check(near(c1x, 170), "rtl: column START alignment moves to the right");

	// ---- wrap lines mirror their x positions ----
	vgui_widget* wrap = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_layout(wrap, VGUI_LAYOUT_WRAP);
	vgui_widget_set_pos(wrap, 10.0f, 200.0f);
	vgui_widget_set_size(wrap, 100.0f, 100.0f);
	vgui_widget_set_padding(wrap, 0, 0, 0, 0);
	vgui_widget_set_gap(wrap, 10.0f);
	vgui_widget* w1 = vgui_widget_add(wrap, VGUI_PANEL, nullptr);
	vgui_widget* w2 = vgui_widget_add(wrap, VGUI_PANEL, nullptr);
	vgui_widget_set_size(w1, 30, 20);
	vgui_widget_set_size(w2, 30, 20);
	vgui_layout(ui);
	float w1x = 0, w2x = 0;
	vgui_widget_get_rect(w1, &w1x, nullptr, nullptr, nullptr);
	vgui_widget_get_rect(w2, &w2x, nullptr, nullptr, nullptr);
	check(near(w1x, 80) && near(w2x, 40), "rtl: wrap line starts on the right");

	// ---- menubar item order ----
	vgui_widget* bar = vgui_widget_add(vgui_root(ui), VGUI_MENUBAR, nullptr);
	vgui_widget_set_pos(bar, 0.0f, 400.0f);
	vgui_widget_set_size(bar, 300.0f, 30.0f);
	vgui_item_id m1 = vgui_menubar_add_item(bar, "One");
	vgui_item_id m2 = vgui_menubar_add_item(bar, "Two");
	vgui_layout(ui);
	float m1x = 0, m1w = 0, m2x = 0, m2w = 0;
	vgui_menubar_get_item_rect(bar, m1, &m1x, nullptr, &m1w, nullptr);
	vgui_menubar_get_item_rect(bar, m2, &m2x, nullptr, &m2w, nullptr);
	check(m2x < m1x && near(m2x + m2w + 2.0f, m1x) && near(m1x + m1w, 296.0f),		"rtl: menubar items start at the right");

	// ---- tab strip order ----
	vgui_widget* tabs = vgui_widget_add(vgui_root(ui), VGUI_TABVIEW, nullptr);
	vgui_widget_set_pos(tabs, 0.0f, 450.0f);
	vgui_widget_set_size(tabs, 400.0f, 120.0f);
	vgui_item_id ta = vgui_tab_add(tabs, "Alpha", vgui_widget_create(ui, VGUI_PANEL, nullptr));
	vgui_item_id tb = vgui_tab_add(tabs, "Beta", vgui_widget_create(ui, VGUI_PANEL, nullptr));
	vgui_layout(ui);
	float tax = 0, tbx = 0;
	vgui_tab_get_rect(tabs, ta, &tax, nullptr, nullptr, nullptr);
	vgui_tab_get_rect(tabs, tb, &tbx, nullptr, nullptr, nullptr);
	check(tax > tbx, "rtl: tabs start at the right");

	vgui_context_set_direction(ui, VGUI_DIRECTION_LTR);
	vgui_context_set_language(ui, "");
	vgui_widget_destroy(row);
	vgui_widget_destroy(col);
	vgui_widget_destroy(wrap);
	vgui_widget_destroy(bar);
	vgui_widget_destroy(tabs);
}

//----------------------------------------------------------------------------
// tree filter / match highlight / item rect / edit cancel / focus listener
//----------------------------------------------------------------------------

static bool contains_ci(const char* hay, const char* needle)
{
	if (!hay || !needle || !*needle) return false;
	const std::string h(hay), n(needle);
	for (size_t i = 0; i + n.size() <= h.size(); ++i)
	{
		size_t j = 0;
		auto lower = [](char c) { return (c >= 'A' && c <= 'Z') ? char(c + 32) : c; };
		while (j < n.size() && lower(h[i + j]) == lower(n[j])) ++j;
		if (j == n.size()) return true;
	}
	return false;
}

struct tree_filter_user
{
	const char* needle = "";
};

static int match_contains(vgui_widget* tree, vgui_item_id node, void* user)
{
	tree_filter_user* f = (tree_filter_user*)user;
	return contains_ci(vgui_tree_get_item_text(tree, node), f->needle) ? 1 : 0;
}

struct edit_event_counter
{
	int cancels = 0;
	int submits = 0;
};

static void on_edit_event(vgui_widget*, const vgui_event* e, void* user)
{
	edit_event_counter* c = (edit_event_counter*)user;
	if (e->type == VGUI_EVENT_CANCEL) c->cancels++;
	if (e->type == VGUI_EVENT_SUBMIT) c->submits++;
}

struct focus_change_counter
{
	int changes = 0;
	vgui_widget* last_old = nullptr;
	vgui_widget* last_new = nullptr;
};

static void on_focus_change(vgui_context*, vgui_widget* old_w, vgui_widget* new_w, void* user)
{
	focus_change_counter* c = (focus_change_counter*)user;
	c->changes++;
	c->last_old = old_w;
	c->last_new = new_w;
}

static void test_text_shaping_word_wrap(font_familys_t* fonts)
{
	// OVG interprets text_box_rt::word_wrap as a UBreakIteratorType. A zero
	// value (the zero-init default) is UBRK_CHARACTER, which splits Arabic
	// into per-letter shaping segments and breaks joining/ligatures.
	std::unique_ptr<ovg_ctx_cb, decltype(&free_ctx_cb)> cb(new_ctx_cb(), free_ctx_cb);
	std::unique_ptr<rvg_t, void (*)(rvg_t*)> vg(cb->new_rvg(cb->ac), cb->destroy_rvg);
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ctx(vgui_create(fonts, 16.0f), vgui_destroy);
	vg->width = 320;
	vg->height = 240;
	vgui_context_set_size(ctx.get(), vg->width, vg->height);
	auto* root = vgui_root(ctx.get());
	vgui_widget_set_layout(root, VGUI_LAYOUT_ABSOLUTE);
	auto* label = vgui_widget_add(root, VGUI_LABEL, "\xd8\xa7\xd9\x84\xd8\xb9\xd8\xb1\xd8\xa8\xd9\x8a\xd8\xa9");
	vgui_widget_set_pos(label, 20, 30);

	static int submitted_wrap = -1;
	submitted_wrap = -1;
	cb->add_text = [](rvg_t*, text_st_t*, text_style_t*, text_box_rt* b) {
		if (b) submitted_wrap = (int)b->word_wrap;
	};
	vgui_draw(ctx.get(), cb.get(), vg.get());
	check(submitted_wrap != 0,
		"text shaping: vgui submits a non-character break iterator so Arabic joining is preserved");
}

static void test_shaped_caret_metrics(font_familys_t* fonts)
{
	// The caret map must come from the same shaped runs the renderer draws:
	// Arabic logical start sits at the visual right edge, Latin at the left.
	text_box_rt box = {};
	box.word_wrap = 2;
	const char* arabic = "\xd8\xa7\xd9\x84\xd8\xb9\xd8\xb1\xd8\xa8\xd9\x8a\xd8\xa9";
	int arabic_len = (int)strlen(arabic);
	std::vector<float> arabic_x((size_t)arabic_len + 1, -1.0f);
	float arabic_w = vg_measure_text_carets(fonts, 16, arabic, arabic_len,
		&box, arabic_x.data());
	check(arabic_w > 1.0f && arabic_x[0] > arabic_x[(size_t)arabic_len] + 1.0f,
		"caret metrics: Arabic logical start maps to the visual right edge");
	check(near(arabic_x[0], arabic_w, 0.5f) && near(arabic_x[(size_t)arabic_len], 0.0f, 0.5f),
		"caret metrics: Arabic line ends span the shaped width");
	check(near(arabic_x[1], arabic_x[0], 0.001f),
		"caret metrics: UTF-8 continuation bytes share their character caret");

	const char latin[] = "abc";
	std::vector<float> latin_x(sizeof(latin), -1.0f);
	float latin_w = vg_measure_text_carets(fonts, 16, latin, 3, &box, latin_x.data());
	check(near(latin_x[0], 0.0f, 0.5f) && near(latin_x[3], latin_w, 0.5f),
		"caret metrics: Latin boundaries advance left to right");
}

static void test_mixed_selection_span(font_familys_t* fonts)
{
	// A selected RTL run inside an LTR line: its logical start caret sits at the
	// visual right edge and its logical end caret near the same place (before
	// the trailing Latin glyph). Endpoint-only min/max would paint a sliver;
	// the band must expand over every caret boundary in the selected range.
	std::unique_ptr<ovg_ctx_cb, decltype(&free_ctx_cb)> cb(new_ctx_cb(), free_ctx_cb);
	std::unique_ptr<rvg_t, void (*)(rvg_t*)> vg(cb->new_rvg(cb->ac), cb->destroy_rvg);
	vg->width = 640;
	vg->height = 120;
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ctx(vgui_create(fonts, 16.0f), vgui_destroy);
	vgui_context_set_size(ctx.get(), vg->width, vg->height);
	vgui_widget_set_layout(vgui_root(ctx.get()), VGUI_LAYOUT_ABSOLUTE);

	const char* arabic = "\xd8\xa7\xd9\x84\xd8\xb9\xd8\xb1\xd8\xa8\xd9\x8a\xd8\xa9";
	const int arabic_len = (int)strlen(arabic);
	std::string text = std::string("A") + arabic + "B";

	vgui_widget* edit = vgui_widget_add(vgui_root(ctx.get()), VGUI_EDIT, nullptr);
	vgui_widget_set_pos(edit, 20, 20);
	vgui_widget_set_size(edit, 400, 40);
	vgui_widget_set_padding(edit, 0, 0, 0, 0);
	vgui_edit_set_text(edit, text.c_str());
	vgui_edit_set_selection_rounding(edit, 0);
	constexpr vgui_color sel_color = 0xff00ff00;
	vgui_edit_set_selection_color(edit, sel_color);
	vgui_edit_select(edit, 1, 1 + arabic_len);
	vgui_update(ctx.get(), 0.016f);
	vgui_set_focus(ctx.get(), edit);

	static std::vector<float> path_x;
	static uint32_t cur_color = 0;
	static float sel_x0 = 0.0f, sel_x1 = 0.0f;
	static bool got_sel = false;
	path_x.clear();
	got_sel = false;
	static const auto orig_move = cb->move_to;
	static const auto orig_line = cb->line_to;
	static const auto orig_quad = cb->quadratic_to;
	static const auto orig_curve = cb->curve_to;
	static const auto orig_color = cb->set_source_color;
	static const auto orig_fill = cb->fill;
	static uint32_t target = 0xff00ff00;
	cb->move_to = [](rvg_t* v, float x, float y) { path_x.push_back(x); orig_move(v, x, y); };
	cb->line_to = [](rvg_t* v, float x, float y) { path_x.push_back(x); orig_line(v, x, y); };
	cb->quadratic_to = [](rvg_t* v, float x1, float y1, float x2, float y2) {
		path_x.push_back(x1); path_x.push_back(x2); orig_quad(v, x1, y1, x2, y2);
	};
	cb->curve_to = [](rvg_t* v, float x1, float y1, float x2, float y2, float x3, float y3) {
		path_x.push_back(x1); path_x.push_back(x2); path_x.push_back(x3);
		orig_curve(v, x1, y1, x2, y2, x3, y3);
	};
	cb->set_source_color = [](rvg_t* v, uint32_t c) { cur_color = c; orig_color(v, c); };
	cb->fill = [](rvg_t* v) {
		if (cur_color == target && !path_x.empty())
		{
			sel_x0 = *std::min_element(path_x.begin(), path_x.end());
			sel_x1 = *std::max_element(path_x.begin(), path_x.end());
			got_sel = true;
		}
		path_x.clear();
		orig_fill(v);
	};

	vgui_draw(ctx.get(), cb.get(), vg.get());

	text_box_rt box = {};
	box.word_wrap = 2;
	std::vector<float> x((size_t)text.size() + 1, -1.0f);
	vg_measure_text_carets(fonts, 16, text.data(), (int)text.size(), &box, x.data());
	const int sb = 1 + arabic_len;
	float endpoints = std::fabs(x[(size_t)sb] - x[1]);
	float lo = 1.0e9f, hi = -1.0e9f;
	for (int i = 1; i <= sb; ++i)
	{
		lo = std::min(lo, x[(size_t)i]);
		hi = std::max(hi, x[(size_t)i]);
	}
	const float full = hi - lo;
	check(got_sel, "mixed selection: selection polygon captured");
	check(full > endpoints + 5.0f,
		"mixed selection: interior RTL caret boundaries extend well past the two endpoints");
	check(got_sel && (sel_x1 - sel_x0) > full - 2.0f,
		"mixed selection: highlight band spans the full visual interval of the RTL run");
}

static void test_rtl_edit_caret_map(font_familys_t* fonts)
{
	// Click mapping must invert logical order for an RTL line. The widget has
	// zero padding so its inner box matches the public rect exactly.
	std::unique_ptr<ovg_ctx_cb, decltype(&free_ctx_cb)> cb(new_ctx_cb(), free_ctx_cb);
	std::unique_ptr<rvg_t, void (*)(rvg_t*)> vg(cb->new_rvg(cb->ac), cb->destroy_rvg);
	vg->width = 320;
	vg->height = 240;
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ctx(vgui_create(fonts, 16.0f), vgui_destroy);
	vgui_context_set_size(ctx.get(), vg->width, vg->height);
	vgui_widget_set_layout(vgui_root(ctx.get()), VGUI_LAYOUT_ABSOLUTE);
	vgui_context_set_direction(ctx.get(), VGUI_DIRECTION_RTL);
	vgui_widget* edit = vgui_widget_add(vgui_root(ctx.get()), VGUI_EDIT, nullptr);
	vgui_widget_set_pos(edit, 20, 30);
	vgui_widget_set_size(edit, 200, 30);
	vgui_widget_set_padding(edit, 0, 0, 0, 0);
	const char* arabic = "\xd8\xa7\xd9\x84\xd8\xb9\xd8\xb1\xd8\xa8\xd9\x8a\xd8\xa9";
	vgui_edit_set_text(edit, arabic);
	vgui_update(ctx.get(), 0.016f);
	vgui_set_focus(ctx.get(), edit);

	float ex = 0, ey = 0, ew = 0, eh = 0;
	vgui_widget_get_rect(edit, &ex, &ey, &ew, &eh);
	float cy = ey + eh * 0.5f;
	click_at(ctx.get(), ex + ew - 2.0f, cy);
	check(vgui_edit_get_cursor(edit) == 0,
		"RTL edit hit test: clicking the visual right edge places the caret at logical start");
	click_at(ctx.get(), ex + 2.0f, cy);
	check(vgui_edit_get_cursor(edit) == (int)strlen(arabic),
		"RTL edit hit test: clicking the visual left edge places the caret at logical end");

	vgui_edit_set_cursor(edit, 0);
	vgui_input_key(ctx.get(), VGUI_KEY_LEFT, 1, 0);
	vgui_input_key(ctx.get(), VGUI_KEY_LEFT, 0, 0);
	check(vgui_edit_get_cursor(edit) == 2,
		"RTL edit keys: visual Left advances to the next logical character");
	vgui_input_key(ctx.get(), VGUI_KEY_RIGHT, 1, 0);
	vgui_input_key(ctx.get(), VGUI_KEY_RIGHT, 0, 0);
	check(vgui_edit_get_cursor(edit) == 0,
		"RTL edit keys: visual Right returns to the previous logical character");
	vgui_context_set_direction(ctx.get(), VGUI_DIRECTION_LTR);
}

static void test_tree_filter_and_focus(vgui_context* ui, const vgui_style& style)
{
	vgui_widget* tree = vgui_widget_add(vgui_root(ui), VGUI_TREE, nullptr);
	vgui_widget_set_id(tree, "filter-tree");
	vgui_widget_set_pos(tree, 10.0f, 480.0f);
	vgui_widget_set_size(tree, 240.0f, 200.0f);

	vgui_item_id alpha = vgui_tree_add_node(tree, 0, "Alpha", nullptr);
	vgui_item_id beta = vgui_tree_add_node(tree, 0, "Beta", nullptr);
	vgui_item_id alpha_child = vgui_tree_add_node(tree, alpha, "alpha-child", nullptr);
	vgui_item_id beta_child = vgui_tree_add_node(tree, beta, "gamma", nullptr);
	check(alpha && beta && alpha_child && beta_child, "tree filter: nodes added");
	vgui_tree_set_item_expanded(tree, alpha, 1);
	// beta 保持折叠,gamma 不可见。

	vgui_tree_select(tree, beta, 1);
	check(vgui_tree_is_selected(tree, beta), "tree filter: selection set");

	tree_filter_user match;
	match.needle = "alp";
	vgui_tree_set_match_text(tree, "alp");
	vgui_tree_set_filter(tree, match_contains, &match);
	vgui_update(ui, 0.016f);

	float tx = 0, ty = 0, tw = 0, th = 0;
	vgui_widget_get_rect(tree, &tx, &ty, &tw, &th);
	(void)th;
	const float row_h = style.tree.row_height;
	const auto row_at = [&](int row) {
		// item_at_point 接收控件局部坐标。
		return vgui_tree_item_at_point(tree, 30.0f,
			style.tree.padding_y + row_h * (float)row + row_h * 0.5f);
	};
	// 过滤后只保留 Alpha / alpha-child;折叠的 beta 行被过滤隐藏,但其折叠
	// 后代的命中测试行 2 应为 0(无第三行)。
	check(row_at(0) == alpha, "tree filter: matching root kept");
	check(row_at(1) == alpha_child, "tree filter: matching child kept");
	check(row_at(2) == 0, "tree filter: non-matching rows hidden");
	// beta 被过滤隐藏,但选择仍保留(节点未销毁)。
	check(vgui_tree_is_selected(tree, beta), "tree filter: hidden selection preserved");
	// 过滤忽略折叠状态:折叠的 beta 若命中也应显示其后代。换过滤词需
	// 重新 set_filter 触发行投影重建(match 文本只影响绘制)。
	vgui_tree_set_match_text(tree, "gam");
	match.needle = "gam";
	vgui_tree_set_filter(tree, match_contains, &match);
	vgui_update(ui, 0.016f);
	check(row_at(0) == beta, "tree filter: ancestor of match shown");
	check(row_at(1) == beta_child, "tree filter: match under collapsed node shown");

	// 清除过滤:行投影恢复,展开状态未被动过(beta 仍折叠)。
	vgui_tree_set_match_text(tree, nullptr);
	vgui_tree_set_filter(tree, nullptr, nullptr);
	vgui_update(ui, 0.016f);
	check(row_at(0) == alpha, "tree filter: clear restores rows");
	check(row_at(1) == alpha_child, "tree filter: clear keeps expansion of alpha");
	check(row_at(2) == beta, "tree filter: clear keeps beta collapsed");
	check(vgui_tree_is_selected(tree, beta), "tree filter: clear keeps selection");

	// 行矩形:可见行返回内容区矩形,折叠后代返回 0。
	float rx = 0, ry = 0, rw = 0, rh = 0;
	check(vgui_tree_get_item_rect(tree, alpha_child, &rx, &ry, &rw, &rh) == 1,		"tree rect: visible row returns rect");
	check(near(rx, tx + style.tree.padding_x) && near(rw, tw - 2 * style.tree.padding_x)
		&& near(ry, ty + style.tree.padding_y + row_h) && near(rh, row_h),		"tree rect: rect values");
	check(vgui_tree_get_item_rect(tree, beta_child, &rx, &ry, &rw, &rh) == 0,		"tree rect: hidden row returns 0");
	vgui_widget_destroy(tree);

	// 编辑取消事件 + 焦点监听。
	vgui_widget* edit = vgui_widget_add(vgui_root(ui), VGUI_EDIT, nullptr);
	vgui_widget_set_id(edit, "cancel-edit");
	vgui_widget_set_pos(edit, 10.0f, 700.0f);
	vgui_widget_set_size(edit, 200.0f, 28.0f);
	vgui_edit_set_text(edit, "x");
	edit_event_counter events;
	vgui_widget_on_event(edit, on_edit_event, &events);
	focus_change_counter focus;
	vgui_context_set_focus_listener(ui, on_focus_change, &focus);
	vgui_update(ui, 0.016f);

	vgui_set_focus(ui, edit);
	std::fprintf(stderr, "DBG focus: changes=%d new==edit:%d old==null:%d old_id=%s", focus.changes, (int)(focus.last_new == edit), (int)(focus.last_old == nullptr), focus.last_old ? vgui_widget_get_id(focus.last_old) : "(null)");
	check(focus.changes == 1 && focus.last_new == edit && focus.last_old == nullptr,		"focus listener: focus gained");
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
	check(events.cancels == 1, "edit cancel: Escape fires CANCEL");
	check(vgui_get_focus(ui) == nullptr, "edit cancel: Escape clears focus");
	check(focus.changes == 2 && focus.last_old == edit && focus.last_new == nullptr,		"focus listener: blur reported");

	vgui_set_focus(ui, edit);
	vgui_input_key(ui, VGUI_KEY_ENTER, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ENTER, 0, 0);
	check(events.submits == 1 && events.cancels == 1, "edit cancel: Enter still submits");
	vgui_context_set_focus_listener(ui, nullptr, nullptr);
	vgui_widget_destroy(edit);
}

//----------------------------------------------------------------------------
// multi-click opt-in (double / triple click)
//----------------------------------------------------------------------------

struct multi_click_log
{
	int clicks = 0;		// VGUI_EVENT_CLICK count
	int doubles = 0;
	int triples = 0;
	int last_count = 0;	// event->clicks of the last click event
};

static void on_multi_click(vgui_widget*, const vgui_event* event, void* user)
{
	multi_click_log* log = (multi_click_log*)user;
	if (!log || !event) return;
	switch (event->type)
	{
	case VGUI_EVENT_CLICK:        log->clicks++;  log->last_count = event->clicks; break;
	case VGUI_EVENT_DOUBLE_CLICK: log->doubles++; log->last_count = event->clicks; break;
	case VGUI_EVENT_TRIPLE_CLICK: log->triples++; log->last_count = event->clicks; break;
	default: break;
	}
}

static void test_multi_click(vgui_context* ui, const vgui_style& style)
{
	vgui_widget* page = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_id(page, "multi-click-page");
	vgui_widget_set_pos(page, 0.0f, 0.0f);
	vgui_widget_set_size(page, 420.0f, 260.0f);
	vgui_widget_set_layout(page, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_padding(page, 10, 10, 10, 10);
	vgui_widget_set_gap(page, 8);
	vgui_widget_set_align_items(page, VGUI_ALIGN_START);

	vgui_widget* b = vgui_widget_add(page, VGUI_BUTTON, "double");
	vgui_widget_set_id(b, "multi-click-button");
	vgui_widget_set_size(b, 140.0f, 30.0f);

	vgui_widget* list = vgui_widget_add(page, VGUI_LIST, nullptr);
	vgui_widget_set_id(list, "multi-click-list");
	vgui_widget_set_size(list, 200.0f, 120.0f);
	vgui_list_add_item(list, "row a", nullptr);
	vgui_list_add_item(list, "row b", nullptr);

	multi_click_log blog, llog;
	vgui_widget_on_event(b, on_multi_click, &blog);
	vgui_widget_on_event(list, on_multi_click, &llog);

	vgui_update(ui, 0.016f);

	float bx = 0.0f, by = 0.0f, bw = 0.0f, bh = 0.0f;
	vgui_widget_get_rect(b, &bx, &by, &bw, &bh);
	const float bcx = bx + bw * 0.5f;
	const float bcy = by + bh * 0.5f;

	/* 默认关闭：连击次数照常计入 clicks，但事件类型仍是 CLICK。 */
	check(vgui_widget_get_multi_click_enabled(b) == 0,		"multi-click: off by default");
	check(vgui_widget_get_multi_click_flags(b) == VGUI_MULTI_CLICK_NONE,		"multi-click: no flag bits by default");
	click_at(ui, bcx, bcy);
	click_at(ui, bcx, bcy, 2);
	check(blog.clicks == 2 && blog.doubles == 0,		"multi-click: double stays CLICK while disabled");
	check(blog.last_count == 2,		"multi-click: disabled still reports clicks=2");
	click_at(ui, bcx, bcy, 3);
	check(blog.clicks == 3 && blog.doubles == 0 && blog.triples == 0,		"multi-click: triple stays CLICK while disabled");

	/* 只开双击：第三次仍然退回 CLICK，不会串到三击。 */
	vgui_widget_set_double_click_enabled(b, 1);
	check(vgui_widget_get_multi_click_flags(b) == VGUI_MULTI_CLICK_DOUBLE,		"multi-click: double bit set alone");
	click_at(ui, bcx, bcy, 2);
	check(blog.doubles == 1 && blog.last_count == 2,		"multi-click: double delivered alone");
	click_at(ui, bcx, bcy, 3);
	check(blog.triples == 0 && blog.clicks == 4 && blog.last_count == 3,		"multi-click: triple stays CLICK when only double is on");

	/* 只开三击：第二次仍是 CLICK，第三次才升级。 */
	vgui_widget_set_double_click_enabled(b, 0);
	vgui_widget_set_triple_click_enabled(b, 1);
	check(vgui_widget_get_multi_click_flags(b) == VGUI_MULTI_CLICK_TRIPLE,		"multi-click: triple bit set alone");
	click_at(ui, bcx, bcy, 2);
	check(blog.doubles == 1 && blog.clicks == 5,		"multi-click: double stays CLICK when only triple is on");
	click_at(ui, bcx, bcy, 3);
	check(blog.triples == 1 && blog.last_count == 3,		"multi-click: triple delivered alone");

	/* 两个都开：逐级升级；随后清掉立刻退回 CLICK。 */
	vgui_widget_set_multi_click_enabled(b, 1);
	check(vgui_widget_get_multi_click_flags(b) == VGUI_MULTI_CLICK_ALL,		"multi-click: convenience enables both bits");
	click_at(ui, bcx, bcy);
	check(blog.clicks == 6 && blog.doubles == 1,		"multi-click: single click unaffected");
	click_at(ui, bcx, bcy, 2);
	check(blog.doubles == 2,		"multi-click: double with both enabled");
	click_at(ui, bcx, bcy, 3);
	check(blog.triples == 2,		"multi-click: triple with both enabled");
	vgui_widget_set_multi_click_flags(b, VGUI_MULTI_CLICK_DOUBLE);
	click_at(ui, bcx, bcy, 3);
	check(blog.triples == 2 && blog.clicks == 7,		"multi-click: clearing the triple bit drops it back to CLICK");
	vgui_widget_set_multi_click_enabled(b, 0);
	click_at(ui, bcx, bcy, 2);
	check(blog.clicks == 8 && blog.doubles == 2 && blog.triples == 2,		"multi-click: toggling back restores CLICK");

	/* 列表行：默认只给 CLICK，但双击激活（核心行为）不受影响。 */
	float lx = 0.0f, ly = 0.0f, lw = 0.0f, lh = 0.0f;
	vgui_widget_get_rect(list, &lx, &ly, &lw, &lh);
	(void)lw;
	(void)lh;
	const float row_y = ly + style.list.padding_y + style.list.row_height * 0.5f;
	click_at(ui, lx + 30.0f, row_y);
	click_at(ui, lx + 30.0f, row_y, 2);
	check(llog.clicks == 2 && llog.doubles == 0,		"multi-click: list rows stay CLICK by default");
	check(vgui_list_get_selected_count(list) == 1,		"multi-click: double-click activation still runs");
	vgui_widget_set_multi_click_enabled(list, 1);
	click_at(ui, lx + 30.0f, row_y, 2);
	check(llog.doubles == 1 && llog.last_count == 2,		"multi-click: list rows upgrade once opted in");

	vgui_widget_set_multi_click_enabled(list, 0);
	vgui_widget_destroy(page);
}

//----------------------------------------------------------------------------
// context-level popup
//----------------------------------------------------------------------------

static void test_popup(vgui_context* ui)
{
	/* detached 内容面板:一个按钮子控件。 */
	vgui_widget* content = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget_set_id(content, "popup-content");
	vgui_widget_set_size(content, 160.0f, 90.0f);
	vgui_widget_set_background(content, 0xFF202020);
	vgui_widget_set_border(content, 0xFF404040, 1.0f);
	vgui_widget* btn = vgui_widget_add(content, VGUI_BUTTON, "inside");
	vgui_widget_set_pos(btn, 10.0f, 10.0f);
	vgui_widget_set_size(btn, 80.0f, 26.0f);
	int clicks = 0;
	vgui_widget_on_event(btn, [](vgui_widget*, const vgui_event* e, void* u) {
		if (e->type == VGUI_EVENT_CLICK) (*(int*)u)++;
	}, &clicks);

	int closes = 0;
	vgui_popup_on_close(ui, [](void* u, int) { (*(int*)u)++; }, &closes);

	/* 打开:激活、内容定位、钳制。 */
	vgui_widget_set_pos(vgui_root(ui), 0.0f, 0.0f);
	check(vgui_popup_open(ui, content, 500.0f, 400.0f) == 1, "popup: open");
	check(vgui_popup_active(ui) == 1 && vgui_popup_content(ui) == content,		"popup: active");
	vgui_update(ui, 0.016f);
	vgui_layout(ui);
	float px = 0, py = 0, pw = 0, ph = 0;
	vgui_widget_get_rect(content, &px, &py, &pw, &ph);
	std::fprintf(stderr, "DBG popup rect %.1f %.1f %.1f %.1f\n", px, py, pw, ph);
	check(near(px, 500.0f) && near(py, 400.0f) && near(pw, 160.0f),		"popup: positioned at anchor");

	/* 边缘钳制:超出窗口右下角时收回窗口内。 */
	vgui_popup_open(ui, content, 1200.0f, 900.0f);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);
	vgui_widget_get_rect(content, &px, &py, &pw, &ph);
	check(px + pw <= 900.0f + 0.5f && py + ph <= 700.0f + 0.5f,		"popup: clamped to window");

	/* 下方放不下就向上翻:点锚点,底边贴锚点 y。 */
	vgui_popup_open(ui, content, 100.0f, 660.0f);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);
	vgui_widget_get_rect(content, &px, &py, &pw, &ph);
	check(near(py, 570.0f) && near(py + ph, 660.0f),		"popup: flips above a low point anchor");

	/* 矩形锚点:先放在控件下方留 gap;底部放不下时翻到控件上方。 */
	vgui_popup_open_anchored(ui, content, 300.0f, 300.0f, 200.0f, 24.0f, 4.0f);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);
	vgui_widget_get_rect(content, &px, &py, &pw, &ph);
	check(near(px, 300.0f) && near(py, 328.0f),			"popup: rect anchor opens below");
	vgui_popup_open_anchored(ui, content, 300.0f, 600.0f, 200.0f, 24.0f, 4.0f);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);
	vgui_widget_get_rect(content, &px, &py, &pw, &ph);
	check(near(py + ph, 596.0f) && py >= 8.0f - 0.5f,	"popup: rect anchor flips above near bottom");

	/* 内容大于窗口:框保持内容尺寸(边框穿过内容的回归),只钳位置。 */
	vgui_widget_set_size(content, 1200.0f, 900.0f);
	vgui_popup_open(ui, content, 100.0f, 100.0f);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);
	vgui_widget_get_rect(content, &px, &py, &pw, &ph);
	check(near(pw, 1200.0f) && near(ph, 900.0f),		"popup: frame never smaller than content");
	check(px >= 8.0f - 0.5f && py >= 8.0f - 0.5f,		"popup: oversized keeps position clamp");
	vgui_widget_set_size(content, 160.0f, 90.0f);
	vgui_popup_open(ui, content, 1200.0f, 900.0f);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);
	vgui_widget_get_rect(content, &px, &py, &pw, &ph);

	/* 内容内点击正常路由(不关闭)。 */
	click_at(ui, px + 30.0f, py + 20.0f);
	check(clicks == 1 && vgui_popup_active(ui) == 1,		"popup: inside click routes to content");

	/* 外点关闭并吞掉(背景按钮不收到该次点击)。 */
	click_at(ui, 30.0f, 30.0f);
	check(vgui_popup_active(ui) == 0 && closes == 1,		"popup: outside click closes");

	/* 重新打开后 Esc 关闭(焦点不在内容内)。 */
	vgui_popup_open(ui, content, 100.0f, 100.0f);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
	check(vgui_popup_active(ui) == 0 && closes == 2, "popup: escape closes");

	/* 内容内 edit:焦点进入,Esc 先取消编辑(清焦点),再按才关 popup。 */
	vgui_widget* edit = vgui_widget_add(content, VGUI_EDIT, nullptr);
	vgui_widget_set_pos(edit, 10.0f, 50.0f);
	vgui_widget_set_size(edit, 120.0f, 24.0f);
	vgui_popup_open(ui, content, 100.0f, 100.0f);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);
	vgui_widget_get_rect(content, &px, &py, &pw, &ph);
	click_at(ui, px + 30.0f, py + 62.0f);
	check(vgui_get_focus(ui) == edit, "popup: edit inside takes focus");
	vgui_input_text(ui, "abc");
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
	check(vgui_popup_active(ui) == 1 && vgui_get_focus(ui) == nullptr,		"popup: first escape cancels edit only");
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0);
	vgui_input_key(ui, VGUI_KEY_ESCAPE, 0, 0);
	check(vgui_popup_active(ui) == 0 && closes == 3,		"popup: second escape closes");

	/* 菜单与 popup 互斥:开菜单关 popup。 */
	vgui_widget* menu = vgui_widget_create(ui, VGUI_MENU, nullptr);
	vgui_menu_add_item(menu, "item");
	vgui_popup_open(ui, content, 100.0f, 100.0f);
	vgui_menu_open(menu, 300.0f, 300.0f);
	check(vgui_popup_active(ui) == 0 && closes == 4,		"popup: menu opening closes popup");
	vgui_menu_close(menu);
	vgui_widget_destroy(menu);

	/* 滚轮在外:关闭。 */
	vgui_popup_open(ui, content, 100.0f, 100.0f);
	vgui_update(ui, 0.016f);
	vgui_layout(ui);
	vgui_widget_get_rect(content, &px, &py, &pw, &ph);
	vgui_input_mouse_move(ui, 20.0f, 20.0f);
	vgui_input_mouse_wheel(ui, 0.0f, 1.0f);
	check(vgui_popup_active(ui) == 0 && closes == 5,		"popup: outside wheel closes");

	/* 重复打开同一内容仅更新锚点,不触发 close 回调。 */
	vgui_popup_open(ui, content, 100.0f, 100.0f);
	vgui_popup_open(ui, content, 200.0f, 200.0f);
	check(vgui_popup_active(ui) == 1 && closes == 5,		"popup: reopen same content keeps session");
	vgui_popup_close(ui);
	check(closes == 6, "popup: explicit close notifies");

	/* 挂到树上的控件拒绝作为 popup 内容。 */
	vgui_widget* attached = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	check(vgui_popup_open(ui, attached, 10.0f, 10.0f) == 0,		"popup: attached widget rejected");
	vgui_widget_destroy(attached);
	vgui_widget_destroy(content);
}

	/* E01: UI scale keeps logical inputs stable while effective geometry, style
	 * and fonts scale with the monitor DPI. */
	struct ui_scale_state
	{
		int calls = 0;
		float last = 0.0f;
	};

	static void on_ui_scale(vgui_context*, float scale, void* user)
	{
		auto* state = static_cast<ui_scale_state*>(user);
		if (!state)
			return;
		state->calls++;
		state->last = scale;
	}

	// R2-1: directional focus navigation on a fixed-coordinate button grid.
// Runs in its own context so leftover widgets from earlier tests cannot
// become navigation candidates (the wrap rule picks the farthest widget).
static void test_focus_navigate(vgui_context* ui, font_familys_t* familys)
{
	(void)ui;
	vgui_context* ctx = vgui_create(familys, 16.0f);
	vgui_context_set_size(ctx, 300, 560);
	vgui_widget* grid[3][3] = {};
	for (int r = 0; r < 3; ++r)
	{
		for (int c = 0; c < 3; ++c)
		{
			char name[16] = {};
			std::snprintf(name, sizeof(name), "nav_%d%d", r, c);
			grid[r][c] = vgui_widget_add(vgui_root(ctx), VGUI_BUTTON, name);
			vgui_widget_set_pos(grid[r][c], (float)(c * 120),
				(float)(400 + r * 50));
			vgui_widget_set_size(grid[r][c], 100.0f, 40.0f);
		}
	}

	// Start from the centre cell.
	vgui_set_focus(ctx, grid[1][1]);
	check(vgui_get_focus(ctx) == grid[1][1], "nav: centre focused");

	vgui_focus_navigate(ctx, VGUI_NAV_DOWN);
	check(vgui_get_focus(ctx) == grid[2][1], "nav: DOWN to nav_21");
	vgui_focus_navigate(ctx, VGUI_NAV_UP);
	check(vgui_get_focus(ctx) == grid[1][1], "nav: UP back to nav_11");
	vgui_focus_navigate(ctx, VGUI_NAV_RIGHT);
	check(vgui_get_focus(ctx) == grid[1][2], "nav: RIGHT to nav_12");
	vgui_focus_navigate(ctx, VGUI_NAV_LEFT);
	check(vgui_get_focus(ctx) == grid[1][1], "nav: LEFT back to nav_11");

	// Edge wrap: UP twice from the centre wraps to the bottom row.
	vgui_focus_navigate(ctx, VGUI_NAV_UP);
	vgui_focus_navigate(ctx, VGUI_NAV_UP);
	check(vgui_get_focus(ctx) == grid[2][1], "nav: UP wraps to bottom row");
	vgui_focus_navigate(ctx, VGUI_NAV_DOWN);
	vgui_focus_navigate(ctx, VGUI_NAV_DOWN);
	check(vgui_get_focus(ctx) == grid[1][1], "nav: DOWN wraps back");

	// Disabled widgets are skipped (nav_12 disabled -> RIGHT goes to the
	// next candidate in the cone or wraps).
	vgui_widget_set_enabled(grid[1][2], 0);
	vgui_focus_navigate(ctx, VGUI_NAV_RIGHT);
	check(vgui_get_focus(ctx) != grid[1][2], "nav: disabled skipped");
	vgui_widget_set_enabled(grid[1][2], 1);

	// Hidden widgets are skipped too.
	vgui_widget_set_visible(grid[1][2], 0);
	vgui_focus_navigate(ctx, VGUI_NAV_RIGHT);
	check(vgui_get_focus(ctx) != grid[1][2], "nav: hidden skipped");
	vgui_widget_set_visible(grid[1][2], 1);

	// No focus: a direction key focuses the first candidate.
	vgui_set_focus(ctx, nullptr);
	check(vgui_focus_navigate(ctx, VGUI_NAV_DOWN) == 1, "nav: focuses from scratch");
	check(vgui_get_focus(ctx) != nullptr, "nav: focus set from scratch");

	focus_change_counter focus;
	vgui_context_set_focus_listener(ctx, on_focus_change, &focus);
	const auto expect_peek = [&](vgui_nav_direction dir, vgui_widget* target, int expected_authored, const char* what)
	{
		vgui_layout(ctx);
		auto* before = vgui_get_focus(ctx);
		const int changes = focus.changes;
		const uint64_t revision = vgui_context_paint_revision(ctx);
		int authored = -1;
		check(vgui_focus_peek(ctx, dir, &authored) == target && authored == expected_authored, what);
		check(vgui_focus_peek(ctx, dir, nullptr) == target, "nav peek: authored output is optional");
		check(vgui_get_focus(ctx) == before && focus.changes == changes &&
			vgui_context_paint_revision(ctx) == revision, "nav peek: no focus, listener or paint changes");
		check(vgui_focus_navigate(ctx, dir) == (target != nullptr) &&
			vgui_get_focus(ctx) == (target ? target : before), "nav peek: actual move matches preview");
	};

	auto* root = vgui_root(ctx);
	vgui_navigation_set_start(root, grid[1][1]);
	vgui_navigation_set_direction(root, grid[1][1], VGUI_NAV_RIGHT, grid[0][2]);
	vgui_set_focus(ctx, nullptr);
	expect_peek(VGUI_NAV_DOWN, grid[1][1], 1, "nav peek: authored start overrides tree order");
	expect_peek(VGUI_NAV_RIGHT, grid[0][2], 1, "nav peek: authored link overrides nearer geometry");

	vgui_widget_set_enabled(grid[0][2], 0);
	vgui_set_focus(ctx, grid[1][1]);
	expect_peek(VGUI_NAV_RIGHT, grid[1][2], 0, "nav peek: ineligible authored link falls back to geometry");
	expect_peek(static_cast<vgui_nav_direction>(4), nullptr, 0, "nav peek: invalid direction");

	auto* modal = vgui_widget_create(ctx, VGUI_PANEL, nullptr);
	auto* modal_button = vgui_widget_add(modal, VGUI_BUTTON, "Modal");
	check(vgui_modal_show(ctx, modal, nullptr) == 1, "nav peek: show modal");
	vgui_set_focus(ctx, nullptr);
	expect_peek(VGUI_NAV_DOWN, modal_button, 0, "nav peek: initial target is inside the active modal");
	expect_peek(VGUI_NAV_RIGHT, nullptr, 0, "nav peek: only candidate is already focused");
	vgui_modal_close(ctx, VGUI_MODAL_RESULT_CANCEL);
	vgui_context_set_focus_listener(ctx, nullptr, nullptr);

	vgui_destroy(ctx);
}

static void test_dock_collapsed_rail(font_familys_t* fonts, const vgui_style& base)
{
	std::unique_ptr<ovg_ctx_cb, decltype(&free_ctx_cb)> cb(new_ctx_cb(), free_ctx_cb);
	std::unique_ptr<rvg_t, void (*)(rvg_t*)> vg(cb->new_rvg(cb->ac), cb->destroy_rvg);
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ctx(vgui_create(fonts, 16.0f), vgui_destroy);
	auto* ui = ctx.get();
	vg->width = 900;
	vg->height = 700;
	vgui_context_set_size(ui, vg->width, vg->height);
	vgui_widget_set_layout(vgui_root(ui), VGUI_LAYOUT_ABSOLUTE);
	vgui_style style = base;
	style.dock.tab_height = 28.0f;
	style.dock.tab_min_width = 42.0f;
	style.dock.tab_max_width = 64.0f; // All four tabs fit horizontally after expansion.
	vgui_context_set_style(ui, &style);

	// Capture real text submissions on the CPU, independent of the theme or atlas.
	struct text_draw { std::string text; float y; };
	static std::vector<text_draw> calls;
	cb->add_text = [](rvg_t*, text_st_t* text, text_style_t*, text_box_rt*) {
		if (text->text && text->text_len > 0)
			calls.push_back({std::string(text->text, text->text_len), text->pos.y});
	};

	struct rect {
		float x = 0, y = 0, w = 0, h = 0;
		float right() const { return x + w; }
		float bottom() const { return y + h; }
	};
	constexpr float x = 20, y = 30, width = 760, tall = 440;
	for (auto zone : {VGUI_DOCK_LEFT, VGUI_DOCK_RIGHT})
	{
		const bool left = zone == VGUI_DOCK_LEFT;
		const float preferred = left ? 300.0f : 330.0f;
		auto* dock = vgui_widget_add(vgui_root(ui), VGUI_DOCK, nullptr);
		vgui_widget_set_pos(dock, x, y);
		vgui_widget_set_size(dock, width, tall);
		vgui_widget_set_padding(dock, 0, 0, 0, 0);
		vgui_dock_set_zone_size(dock, zone, preferred);
		auto* arrow = vgui_widget_add(dock, VGUI_BUTTON, left ? ">" : "<");
		vgui_dock_set_side_button(dock, zone, arrow);
		vgui_widget_on_event(arrow, [](vgui_widget* button, const vgui_event* e, void* user) {
			if (e->type == VGUI_EVENT_CLICK)
				vgui_dock_set_side_collapsed(vgui_widget_get_parent(button), *static_cast<vgui_dock_zone*>(user), 0);
		}, &zone);

		const auto add = [&](const char* title, int index = -1) {
			vgui_dock_panel_desc d;
			vgui_dock_panel_desc_default(&d);
			d.title = title;
			d.zone = zone;
			d.index = index;
			d.panel = vgui_widget_create(ui, VGUI_PANEL, nullptr);
			return vgui_dock_add(dock, &d);
		};
		// Insert the first title ahead of an earlier-created panel. The two short
		// titles each have two code points, but different UTF-8 byte lengths.
		const auto second = add("\xe2\x98\x85" "m");
		const auto closed = add("Closed");
		const auto first = add("J\xc3\xa9", 0);
		const auto floating = add("Floating");
		const auto overflow = add("ZXCVBNMASDFG");
		const auto tail = add("T");
		check(vgui_dock_close(dock, closed) && vgui_dock_float(dock, floating, 320, 160, 220, 125) &&
			vgui_dock_activate(dock, overflow), "dock rail: closed, floating and active-overflow fixtures");
		const auto tab_rect = [&](vgui_item_id id, rect& r) {
			return vgui_dock_get_tab_rect(dock, id, &r.x, &r.y, &r.w, &r.h) != 0;
		};
		const auto zone_rect = [&](rect& r) {
			return vgui_dock_get_zone_rect(dock, zone, &r.x, &r.y, &r.w, &r.h) != 0;
		};
		vgui_dock_set_side_collapsed(dock, zone, 1);
		vgui_layout(ui);
		rect rail, button, first_tab, second_tab, long_tab, tail_tab, floating_tab;
		vgui_widget_get_rect(arrow, &button.x, &button.y, &button.w, &button.h);
		check(zone_rect(rail) && near(rail.w, style.dock.tab_height) && near(rail.y, y) && near(rail.h, tall) &&
			(left ? near(rail.x, x) : near(rail.right(), x + width)), "dock rail: narrow strip at the dock edge");
		check(vgui_widget_get_visible(arrow) && near(button.x, rail.x) && near(button.y, rail.y) &&
			near(button.w, rail.w) && button.h > 0, "dock rail: arrow stays at the top");
		const auto in_rail = [&](const rect& tab) {
			return tab.w > 0 && tab.h > 0 && tab.x >= rail.x && tab.right() <= rail.right() &&
				tab.y >= button.bottom() && tab.bottom() <= rail.bottom();
		};
		const bool have_first = tab_rect(first, first_tab), have_second = tab_rect(second, second_tab);
		const bool have_long = tab_rect(overflow, long_tab), have_tail = tab_rect(tail, tail_tab);
		check(have_first && have_second && have_long && have_tail && in_rail(first_tab) &&
			in_rail(second_tab) && in_rail(long_tab) && in_rail(tail_tab) && near(first_tab.h, second_tab.h) &&
			first_tab.bottom() < second_tab.y && second_tab.bottom() < long_tab.y && long_tab.bottom() < tail_tab.y,
			"dock rail: open tabs are separated vertically in dock order below the arrow");
		check(!vgui_dock_get_tab_rect(dock, closed, nullptr, nullptr, nullptr, nullptr) &&
			tab_rect(floating, floating_tab) && (left ? floating_tab.x >= rail.right() : floating_tab.right() <= rail.x),
			"dock rail: closed tab is absent and floating tab stays in its frame");
		check(vgui_dock_get_active(dock, zone) == overflow && near(vgui_dock_get_zone_size(dock, zone), preferred) &&
			!vgui_widget_get_visible(vgui_dock_get_panel(dock, overflow)), "dock rail: collapse hides the active page without losing it or the preferred width");

		// Leave room for another short tab but not the whole long title. A later
		// short title must be omitted too, rather than jumping the queue.
		const float short_h = have_long ? std::floor(long_tab.y - rail.y + long_tab.h * 0.5f) : 150.0f;
		check(have_long && have_tail && short_h > long_tab.y - rail.y + tail_tab.h,
			"dock rail: short-height fixture has room for the trailing short tab alone");
		vgui_widget_set_size(dock, width, short_h);
		rect short_first, short_second, omitted;
		const bool short_has_first = tab_rect(first, short_first), short_has_second = tab_rect(second, short_second);
		check(short_has_first && short_has_second && !tab_rect(overflow, omitted) && !tab_rect(tail, omitted),
			"dock rail: short height hides the entire non-fitting suffix");
		check(vgui_dock_get_active(dock, zone) == overflow && near(vgui_dock_get_zone_size(dock, zone), preferred),
			"dock rail: overflow preserves active tab and preferred width");

		cb->clear(vg.get());
		calls.clear();
		vgui_draw(ui, cb.get(), vg.get());
		calls.erase(std::remove_if(calls.begin(), calls.end(), [](const text_draw& call) {
			return call.text == ">" || call.text == "<" || call.text == "Floating";
		}), calls.end());
		std::sort(calls.begin(), calls.end(), [](const text_draw& a, const text_draw& b) { return a.y < b.y; });
		const char* expected[] = {"J", "\xc3\xa9", "\xe2\x98\x85", "m"};
		bool stacked = short_has_first && short_has_second && calls.size() == 4;
		for (size_t i = 0; stacked && i < calls.size(); ++i)
		{
			const rect& tab = i < 2 ? short_first : short_second;
			stacked = calls[i].text == expected[i] && calls[i].y >= tab.y && calls[i].y < tab.bottom() &&
				(i == 0 || calls[i].y > calls[i - 1].y);
		}
		check(stacked, "dock rail: only fitting titles submit whole UTF-8 characters from top to bottom");
		calls.clear();

		if (short_has_first) click_at(ui, short_first.x + short_first.w * 0.5f, short_first.y + short_first.h * 0.5f);
		check(vgui_dock_get_active(dock, zone) == first && vgui_dock_get_side_collapsed(dock, zone) &&
			!vgui_widget_get_visible(vgui_dock_get_panel(dock, first)), "dock rail: clicking a title selects without expanding");
		click_at(ui, button.x + button.w * 0.5f, button.y + button.h * 0.5f);
		vgui_layout(ui);
		rect expanded;
		check(!vgui_dock_get_side_collapsed(dock, zone) && zone_rect(expanded) && near(expanded.w, preferred) &&
			vgui_dock_get_active(dock, zone) == first && vgui_widget_get_visible(vgui_dock_get_panel(dock, first)),
			"dock rail: top arrow restores preferred width and shows selected page");
		bool horizontal = true;
		float next_x = expanded.x;
		for (auto id : {first, second, overflow, tail})
		{
			rect tab;
			horizontal = horizontal && tab_rect(id, tab) && near(tab.y, expanded.y) &&
				near(tab.h, style.dock.tab_height) && tab.x >= next_x;
			next_x = tab.right();
		}
		check(horizontal, "dock rail: expansion restores horizontal order including overflow tabs");
		vgui_widget_destroy(dock);
	}
}

// Regression probe: for each drop target (LEFT/RIGHT/CENTER/FLOATING),
// drag the BOTTOM panel there and then back to the BOTTOM zone.
static void test_dock_bottom_roundtrip(vgui_context* ui, const vgui_style& base)
{
	vgui_style style = base;
	style.dock.left_width = 140.0f;
	style.dock.right_width = 140.0f;
	style.dock.bottom_height = 120.0f;
	style.dock.gap = 4.0f;
	style.dock.tab_height = 24.0f;
	style.dock.tab_padding = 8.0f;
	style.dock.tab_gap = 2.0f;
	style.dock.tab_min_width = 40.0f;
	style.dock.tab_max_width = 90.0f;
	style.dock.close_size = 12.0f;
	style.dock.drag_threshold = 4.0f;
	style.dock.floating_title_height = 24.0f;
	style.dock.floating_width = 240.0f;
	style.dock.floating_height = 160.0f;
	vgui_context_set_style(ui, &style);

	struct target_t { const char* name; vgui_dock_zone zone; bool floating; };
	const target_t targets[] = {
		{ "LEFT", VGUI_DOCK_LEFT, false },
		{ "RIGHT", VGUI_DOCK_RIGHT, false },
		{ "CENTER", VGUI_DOCK_CENTER, false },
		{ "FLOATING", VGUI_DOCK_FLOATING, true },
	};

	for (const target_t& t : targets)
	{
		vgui_widget* dock = vgui_widget_add(vgui_root(ui), VGUI_DOCK, nullptr);
		vgui_widget_set_pos(dock, 20.0f, 20.0f);
		vgui_widget_set_size(dock, 600.0f, 420.0f);

		vgui_widget* pc = vgui_widget_create(ui, VGUI_PANEL, nullptr);
		vgui_widget* pm = vgui_widget_create(ui, VGUI_PANEL, nullptr);
		vgui_dock_panel_desc d;
		vgui_dock_panel_desc_default(&d);
		d.id = "c"; d.title = "C"; d.zone = VGUI_DOCK_BOTTOM; d.panel = pc;
		vgui_item_id ic = vgui_dock_add(dock, &d);
		d.id = "m"; d.title = "M"; d.zone = VGUI_DOCK_CENTER; d.panel = pm;
		vgui_item_id im = vgui_dock_add(dock, &d);
		vgui_layout(ui);

		// 1) drag C's tab from BOTTOM to the target.  Empty zones collapse,
		// so aim at the fallback band inside the content rect instead of the
		// zone rect.
		float tx = 0, ty = 0, tw = 0, th = 0;
		check(vgui_dock_get_tab_rect(dock, ic, &tx, &ty, &tw, &th) && tw > 0.0f,			"roundtrip: bottom tab rect");
		float fx0 = 0, fy0 = 0, fw0 = 0, fh0 = 0;
		vgui_dock_get_zone_rect(dock, VGUI_DOCK_CENTER, &fx0, &fy0, &fw0, &fh0);
		vgui_input_mouse_move(ui, tx + tw * 0.5f, ty + th * 0.5f);
		vgui_input_mouse_down(ui, 1, tx + tw * 0.5f, ty + th * 0.5f, 1);
		vgui_input_mouse_move(ui, tx + tw * 0.5f + 12.0f, ty + th * 0.5f);
		float out_x = fx0 + fw0 * 0.5f, out_y = fy0 + fh0 * 0.5f;
		if (t.zone == VGUI_DOCK_LEFT) { out_x = fx0 + 40.0f; out_y = fy0 + fh0 * 0.5f; }
		else if (t.zone == VGUI_DOCK_RIGHT) { out_x = fx0 + fw0 - 40.0f; out_y = fy0 + fh0 * 0.5f; }
		else if (t.zone == VGUI_DOCK_BOTTOM) { out_x = fx0 + fw0 * 0.5f; out_y = fy0 + fh0 - 20.0f; }
		/* The dead centre of the centre zone is the float button, so docking a
		 * tab into the centre group aims above it. */
		else if (t.zone == VGUI_DOCK_CENTER) { out_x = fx0 + fw0 * 0.5f; out_y = fy0 + fh0 * 0.25f; }
		else if (t.floating) { out_x = 640.0f; out_y = 60.0f; }
		vgui_input_mouse_move(ui, out_x, out_y);
		vgui_input_mouse_up(ui, 1, out_x, out_y, 1);
		const vgui_dock_zone want_zone = t.floating
			? VGUI_DOCK_FLOATING : t.zone;
		check(vgui_dock_get_zone(dock, ic) == want_zone,			"roundtrip: C moved out to target");

		vgui_layout(ui);

		// 2) drag C back to the BOTTOM zone.
		float fx = 0, fy = 0, fw2 = 0, fh2 = 0;
		if (t.floating)
			check(vgui_dock_get_floating_rect(dock, ic, &fx, &fy, &fw2, &fh2),				"roundtrip: floating rect");
		else
			check(vgui_dock_get_tab_rect(dock, ic, &fx, &fy, &fw2, &fh2),				"roundtrip: tab rect after move");
		const float press_x = fx + fw2 * 0.5f;
		const float press_y = t.floating ? fy + 12.0f : fy + fh2 * 0.5f;
		vgui_input_mouse_move(ui, press_x, press_y);
		vgui_input_mouse_down(ui, 1, press_x, press_y, 1);
		vgui_input_mouse_move(ui, press_x + 12.0f, press_y);

		// The BOTTOM zone is empty now: aim at the bottom fallback band of
		// the content area (a strip above the dock's bottom edge).
		float bx = 0, by = 0, bw = 0, bh = 0;
		vgui_dock_get_zone_rect(dock, VGUI_DOCK_CENTER, &bx, &by, &bw, &bh);
		vgui_dock_get_zone_rect(dock, VGUI_DOCK_BOTTOM, &bx, &by, &bw, &bh);
		const float drop_x = bx + bw * 0.5f;
		const float drop_y = by + bh - 20.0f;
		vgui_input_mouse_move(ui, drop_x, drop_y);
		vgui_input_mouse_up(ui, 1, drop_x, drop_y, 1);

		char what[96] = {};
		std::snprintf(what, sizeof(what),			"roundtrip[%s]: C returns to BOTTOM", t.name);
		check(vgui_dock_get_zone(dock, ic) == VGUI_DOCK_BOTTOM, what);

		// The probe docks leak (same convention as test_dock), but their
		// focus must not leak into the next test's focus listener.
		vgui_set_focus(ui, nullptr);
	}

	vgui_context_set_style(ui, &base);
}

// The centre zone is the only drop target for a single tab when the dock fills
// the window, so the compass punches a float button into its middle.
static void test_dock_float_square(vgui_context* ui, const vgui_style& base)
{
	vgui_style style = base;
	style.dock.left_width = 140.0f;
	style.dock.right_width = 140.0f;
	style.dock.bottom_height = 120.0f;
	style.dock.gap = 4.0f;
	style.dock.tab_height = 24.0f;
	style.dock.tab_padding = 8.0f;
	style.dock.tab_gap = 2.0f;
	style.dock.tab_min_width = 40.0f;
	style.dock.tab_max_width = 90.0f;
	style.dock.close_size = 12.0f;
	style.dock.drag_threshold = 4.0f;
	style.dock.floating_title_height = 24.0f;
	style.dock.floating_width = 240.0f;
	style.dock.floating_height = 160.0f;
	vgui_context_set_style(ui, &style);

	vgui_widget* dock = vgui_widget_add(vgui_root(ui), VGUI_DOCK, nullptr);
	vgui_widget_set_pos(dock, 20.0f, 20.0f);
	vgui_widget_set_size(dock, 600.0f, 420.0f);
	vgui_dock_panel_desc d;
	vgui_dock_panel_desc_default(&d);
	d.id = "solo";
	d.title = "Solo";
	d.zone = VGUI_DOCK_CENTER;
	d.panel = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_item_id id = vgui_dock_add(dock, &d);
	vgui_layout(ui);

	float zx = 0, zy = 0, zw = 0, zh = 0;
	check(vgui_dock_get_zone_rect(dock, VGUI_DOCK_CENTER, &zx, &zy, &zw, &zh) &&
		zw > 0.0f && zh > 0.0f, "float square: centre zone fills the dock");
	float tx = 0, ty = 0, tw = 0, th = 0;
	check(vgui_dock_get_tab_rect(dock, id, &tx, &ty, &tw, &th) && tw > 0.0f,
		"float square: single tab has a tab rect");

	auto drag_to = [&](float px, float py)
		{
			vgui_input_mouse_move(ui, tx + tw * 0.5f, ty + th * 0.5f);
			vgui_input_mouse_down(ui, 1, tx + tw * 0.5f, ty + th * 0.5f, 1);
			vgui_input_mouse_move(ui, tx + tw * 0.5f + 12.0f, ty + th * 0.5f);
			vgui_input_mouse_move(ui, px, py);
			vgui_input_mouse_up(ui, 1, px, py, 1);
			vgui_set_focus(ui, nullptr);
		};

	// Just beside the button the tab still joins the centre group.
	drag_to(zx + zw * 0.5f, zy + zh * 0.25f);
	check(vgui_dock_get_zone(dock, id) == VGUI_DOCK_CENTER &&
		!vgui_dock_is_floating(dock, id), "float square: beside it docks centre");

	vgui_layout(ui);
	drag_to(zx + zw * 0.5f, zy + zh * 0.5f);
	check(vgui_dock_is_floating(dock, id) == 1 &&
		vgui_dock_get_zone(dock, id) == VGUI_DOCK_FLOATING,
		"float square: single tab dragged onto it floats");

	vgui_dock_clear(dock);
	vgui_widget_destroy(dock);
	vgui_context_set_style(ui, &base);
}

static void test_dock_document_tabs(vgui_context* ui, const vgui_style& style)
{
	vgui_widget* dock = vgui_widget_add(vgui_root(ui), VGUI_DOCK, nullptr);
	vgui_widget_set_pos(dock, 20.0f, 20.0f);
	vgui_widget_set_size(dock, 700.0f, 480.0f);
	vgui_dock_set_document_tabs(dock, 1);
	vgui_dock_set_zone_size(dock, VGUI_DOCK_LEFT, 140.0f);
	vgui_dock_panel_desc d;
	vgui_dock_panel_desc_default(&d);
	d.title = "Outline";
	d.zone = VGUI_DOCK_LEFT;
	const vgui_item_id tool = vgui_dock_add(dock, &d);
	d.title = "Page A";
	d.zone = VGUI_DOCK_CENTER;
	const vgui_item_id a = vgui_dock_add(dock, &d);
	d.title = "Page B";
	d.panel = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(d.panel, VGUI_LAYOUT_ABSOLUTE);
	vgui_widget* child = vgui_widget_add(d.panel, VGUI_BUTTON, "Child");
	vgui_widget_set_pos(child, 8.0f, 8.0f);
	vgui_widget_set_size(child, 80.0f, 24.0f);
	const vgui_item_id b = vgui_dock_add(dock, &d);
	vgui_layout(ui);

	const auto drag_title = [&](vgui_item_id item, float x, float y) {
		float tx = 0, ty = 0, tw = 0, th = 0;
		vgui_layout(ui);
		check(vgui_dock_get_tab_rect(dock, item, &tx, &ty, &tw, &th), "document dock: title geometry");
		vgui_input_mouse_move(ui, tx + tw * 0.25f, ty + th * 0.5f);
		vgui_input_mouse_down(ui, 1, tx + tw * 0.25f, ty + th * 0.5f, 1);
		vgui_input_mouse_move(ui, x, y);
		vgui_input_mouse_up(ui, 1, x, y, 1);
	};
	float zx = 0, zy = 0, zw = 0, zh = 0;
	vgui_dock_get_zone_rect(dock, VGUI_DOCK_CENTER, &zx, &zy, &zw, &zh);
	drag_title(tool, zx + zw * 0.5f, zy + zh * 0.5f);
	check(vgui_dock_get_zone(dock, tool) == VGUI_DOCK_LEFT, "document dock: tool tabs do not drag");
	vgui_input_key(ui, VGUI_KEY_LEFT, 1, 0);
	vgui_input_key(ui, VGUI_KEY_LEFT, 0, 0);
	check(vgui_dock_get_active(dock, VGUI_DOCK_CENTER) == a, "document dock: focused arrows select centre tabs");

	vgui_widget_set_tooltip_delay(dock, 0.2f);
	vgui_widget_set_tooltip_anchor(dock, VGUI_TOOLTIP_ANCHOR_WIDGET);
	const auto hover_title = [&](vgui_item_id item) {
		float tx = 0, ty = 0, tw = 0, th = 0;
		vgui_layout(ui);
		check(vgui_dock_get_tab_rect(dock, item, &tx, &ty, &tw, &th), "document dock: title hover geometry");
		vgui_input_mouse_move(ui, tx + tw * 0.25f, ty + th * 0.5f);
		return ty + th;
	};
	const float tab_bottom = hover_title(a);
	vgui_update(ui, 0.3f);
	float tooltip_y = 0.0f;
	check(vgui_context_tooltip_owner(ui) == dock &&
		std::string(vgui_context_tooltip_text(ui)) == "Page A" &&
		vgui_context_tooltip_rect(ui, nullptr, &tooltip_y, nullptr, nullptr) && tooltip_y >= tab_bottom,
		"document dock: hover shows the full title and anchors to the tab rather than the dock");
	hover_title(b);
	vgui_update(ui, 0.1f);
	check(!vgui_context_tooltip_visible(ui), "document dock: moving between tabs starts a new hover delay");
	vgui_dock_set_tooltip(dock, b, "B/project/Page B.vgui.json");
	vgui_update(ui, 0.3f);
	check(std::string(vgui_context_tooltip_text(ui)) == "B/project/Page B.vgui.json" &&
		vgui_dock_get_active(dock, VGUI_DOCK_CENTER) == a,
		"document dock: a pending tooltip uses updated text without activating the hovered tab");

	vgui_dock_set_unsaved(dock, a, 1);
	vgui_dock_float(dock, b, zx + 160.0f, zy, 240.0f, 160.0f); // Cover part of the centre strip.
	vgui_update(ui, 0.3f);
	check(!vgui_context_tooltip_visible(ui), "document dock: moving the tab away dismisses its stale path");
	hover_title(b);
	vgui_update(ui, 0.3f);
	check(std::string(vgui_context_tooltip_text(ui)) == "B/project/Page B.vgui.json",
		"document dock: floating title retains the same path");
	vgui_dock_set_tooltip(dock, b, "B/renamed.vgui.json");
	check(std::string(vgui_context_tooltip_text(ui)) == "B/renamed.vgui.json",
		"document dock: changing the displayed path refreshes a visible tooltip");
	drag_title(a, zx + 120.0f, zy + zh * 0.65f);
	float fy = 0;
	check(vgui_dock_get_zone_count(dock, VGUI_DOCK_CENTER) == 0 &&
		vgui_dock_get_floating_rect(dock, a, nullptr, &fy, nullptr, nullptr) && fy >= zy + style.dock.tab_height,
		"document dock: last tab floats below the strip");

	vgui_item_id activated = 0;
	vgui_dock_on_activate(dock, [](vgui_widget*, vgui_item_id id, void* user) {
		*static_cast<vgui_item_id*>(user) = id;
	}, &activated);
	vgui_layout(ui);
	float cx = 0, cy = 0;
	vgui_widget_get_rect(child, &cx, &cy, nullptr, nullptr);
	vgui_input_mouse_move(ui, cx + 4.0f, cy + 4.0f);
	vgui_input_mouse_down(ui, 1, cx + 4.0f, cy + 4.0f, 1);
	vgui_input_mouse_up(ui, 1, cx + 4.0f, cy + 4.0f, 1);
	check(activated == b && vgui_get_focus(ui) == child &&
		vgui_dock_get_active(dock, VGUI_DOCK_FLOATING) == b, "document dock: a child press raises its frame and reaches the child");

	drag_title(a, zx + 200.0f, zy + style.dock.tab_height * 0.5f);
	check(vgui_dock_get_active(dock, VGUI_DOCK_CENTER) == a && vgui_dock_get_unsaved(dock, a) &&
		std::string(vgui_dock_get_title(dock, a)) == "Page A", "document dock: redock on the covered empty strip with state intact");

	vgui_item_id requested = 0;
	vgui_dock_on_close_request(dock, [](vgui_widget*, vgui_item_id id, void* user) {
		*static_cast<vgui_item_id*>(user) = id;
	}, &requested);
	vgui_layout(ui);
	float bx = 0, by = 0, bw = 0, bh = 0;
	vgui_dock_get_tab_rect(dock, b, &bx, &by, &bw, &bh);
	const float x = bx + bw - (style.dock.close_size + style.dock.tab_padding) * 0.5f;
	const float y = by + bh * 0.5f;
	vgui_input_mouse_down(ui, 1, x, y, 1);
	vgui_input_mouse_up(ui, 1, x, y, 1);
	check(requested == b && vgui_dock_is_open(dock, b), "document dock: floating X requests close without hiding");
	requested = 0;
	check(vgui_dock_close(dock, b) && !vgui_dock_is_open(dock, b) && !requested,
		"document dock: programmatic close bypasses the request handler");

	vgui_set_focus(ui, nullptr);
	vgui_widget_destroy(dock);
}

static void test_ui_scale(vgui_context* ui)
	{
		vgui_context_set_ui_scale(ui, 1.0f);

		vgui_widget* box = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
		vgui_widget_set_pos(box, 10.0f, 20.0f);
		vgui_widget_set_size(box, 100.0f, 40.0f);
		vgui_widget_set_padding(box, 5.0f, 6.0f, 7.0f, 8.0f);
		vgui_widget_set_font_size(box, 20.0f);
		vgui_layout(ui);

		float x = 0, y = 0, w = 0, h = 0;
		vgui_widget_get_rect(box, &x, &y, &w, &h);
		check(near(x, 10.0f) && near(y, 20.0f) && near(w, 100.0f) &&
			near(h, 40.0f), "ui_scale: 100% keeps logical geometry");
		check(near(vgui_widget_get_font_size(box), 20.0f),			"ui_scale: widget font at 100%");

		vgui_style base_style;
		vgui_style_default(&base_style);

		vgui_context_set_ui_scale(ui, 2.0f);
		vgui_layout(ui);
		check(near(vgui_context_get_ui_scale(ui), 2.0f),			"ui_scale: context reports 200%");
		check(near(vgui_context_get_font_size(ui), 32.0f),			"ui_scale: context font doubles");
		check(near(vgui_widget_get_font_size(box), 40.0f),			"ui_scale: widget font follows scale");

		vgui_style effective;
		vgui_context_get_style(ui, &effective);
		check(near(effective.panel.padding, base_style.panel.padding * 2.0f),			"ui_scale: effective style doubles");
		check(near(effective.animation_speed, base_style.animation_speed),			"ui_scale: timing style is unchanged");

		vgui_widget_get_rect(box, &x, &y, &w, &h);
		check(near(x, 20.0f) && near(y, 40.0f) && near(w, 200.0f) &&
			near(h, 80.0f), "ui_scale: live tree rescales to 200%");

		/* Logical setters at a non-1.0 scale must not compound. */
		vgui_widget_set_pos(box, 15.0f, 25.0f);
		vgui_widget_set_size(box, 50.0f, 30.0f);
		vgui_layout(ui);
		vgui_widget_get_rect(box, &x, &y, &w, &h);
		check(near(x, 30.0f) && near(y, 50.0f) && near(w, 100.0f) &&
			near(h, 60.0f), "ui_scale: setters take logical units");

		vgui_context_set_ui_scale(ui, 1.25f);
		vgui_layout(ui);
		vgui_widget_get_rect(box, &x, &y, &w, &h);
		check(near(x, 18.75f) && near(y, 31.25f) && near(w, 62.5f) &&
			near(h, 37.5f), "ui_scale: rescale keeps logical size at 125%");

		vgui_context_set_ui_scale(ui, 1.0f);
		vgui_layout(ui);
		vgui_widget_get_rect(box, &x, &y, &w, &h);
		check(near(x, 15.0f) && near(y, 25.0f) && near(w, 50.0f) &&
			near(h, 30.0f), "ui_scale: returning to 100% restores geometry");
		check(near(vgui_widget_get_font_size(box), 20.0f),			"ui_scale: explicit font base survives rescaling");

		/* Listener add/remove. */
		ui_scale_state state;
		const int token = vgui_context_add_ui_scale_listener(ui,
			&on_ui_scale, &state);
		check(token > 0, "ui_scale: listener token");
		vgui_context_set_ui_scale(ui, 1.5f);
		check(state.calls == 1 && near(state.last, 1.5f),			"ui_scale: listener sees new scale");
		vgui_context_remove_ui_scale_listener(ui, token);
		vgui_context_set_ui_scale(ui, 1.0f);
		check(state.calls == 1, "ui_scale: removed listener is silent");

		/* Clamp and invalid handling. */
		vgui_context_set_ui_scale(ui, 10.0f);
		check(near(vgui_context_get_ui_scale(ui), 4.0f),			"ui_scale: clamps above 400%");
		vgui_context_set_ui_scale(ui, 0.1f);
		check(near(vgui_context_get_ui_scale(ui), 0.25f),			"ui_scale: clamps below 25%");
		vgui_context_set_ui_scale(ui, 0.0f);
		check(near(vgui_context_get_ui_scale(ui), 1.0f),			"ui_scale: zero falls back to 100%");
		vgui_context_set_ui_scale(ui, std::nanf(""));
		check(near(vgui_context_get_ui_scale(ui), 1.0f),			"ui_scale: non-finite falls back to 100%");

		/* A stack layout must not overlap at any supported scale. */
		vgui_widget* column = vgui_widget_add(vgui_root(ui), VGUI_PANEL,
			nullptr);
		vgui_widget_set_pos(column, 40.0f, 40.0f);
		vgui_widget_set_size(column, 200.0f, 100.0f);
		vgui_widget_set_layout(column, VGUI_LAYOUT_COLUMN);
		vgui_widget_set_padding(column, 0, 0, 0, 0);
		vgui_widget_set_gap(column, 0);
		vgui_widget* rows[3] = {};
		for (int i = 0; i < 3; ++i)
		{
			rows[i] = vgui_widget_add(column, VGUI_PANEL, nullptr);
			vgui_widget_set_size(rows[i], 0.0f, 20.0f);
			vgui_widget_set_align_self(rows[i], VGUI_ALIGN_STRETCH);
		}

		const float scales[4] = { 1.0f, 1.25f, 1.5f, 2.0f };
		for (float scale : scales)
		{
			vgui_context_set_ui_scale(ui, scale);
			vgui_layout(ui);
			float cx = 0, cy = 0, cw = 0, ch = 0;
			vgui_widget_get_rect(column, &cx, &cy, &cw, &ch);
			check(near(cw, 200.0f * scale) && near(ch, 100.0f * scale),				"ui_scale: stack keeps its logical box");
			float prev_bottom = cy;
			for (int i = 0; i < 3; ++i)
			{
				float rx = 0, ry = 0, rw = 0, rh = 0;
				vgui_widget_get_rect(rows[i], &rx, &ry, &rw, &rh);
				check(near(rh, 20.0f * scale),					"ui_scale: stack rows scale their height");
				check(ry >= prev_bottom - 0.01f &&
					ry + rh <= cy + ch + 0.01f &&
					rx >= cx - 0.01f && rx + rw <= cx + cw + 0.01f,					"ui_scale: stack rows stay inside and do not overlap");
				prev_bottom = ry + rh;
			}
		}

		vgui_context_set_ui_scale(ui, 1.0f);
		vgui_layout(ui);
		vgui_widget_destroy(column);
		vgui_widget_destroy(box);

		vgui_style scaled;
		vgui_style_default(&scaled);
		const float padding = scaled.panel.padding;
		const float rounding = scaled.button.rounding;
		vgui_style_scale(&scaled, 2.0f);
		check(near(scaled.panel.padding, padding * 2.0f) &&
			near(scaled.button.rounding, rounding * 2.0f),			"ui_scale: style_scale scales geometry");
		check(scaled.animation_speed == base_style.animation_speed,			"ui_scale: style_scale leaves timing alone");
	}

static void test_absolute_anchors(font_familys_t* fonts)
{
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ctx(vgui_create(fonts, 16.0f), vgui_destroy);
	auto* ui = ctx.get();
	auto* root = vgui_root(ui);
	vgui_context_set_size(ui, 320, 200);
	auto check_rect = [](vgui_widget* widget, float x, float y, float w, float h, const char* what)
	{
		float ax, ay, aw, ah;
		vgui_widget_get_rect(widget, &ax, &ay, &aw, &ah);
		check(near(ax, x) && near(ay, y) && near(aw, w) && near(ah, h), what);
	};

	auto* panel = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_pos(panel, 12, 10);
	vgui_widget_set_size(panel, 200, 130);
	vgui_widget_set_padding(panel, 8, 6, 12, 10);
	auto* legacy = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_pos(legacy, 9, 7);
	vgui_widget_set_size(legacy, 30, 20);
	vgui_widget_set_margin(legacy, 3, 4, 7, 8);
	check_rect(legacy, 32, 27, 30, 20, "anchor: default absolute geometry is unchanged");
	vgui_widget_set_anchor(legacy, VGUI_ANCHOR_START, VGUI_ANCHOR_START, 99, 99, 0);
	check_rect(legacy, 32, 27, 30, 20, "anchor: START ignores trailing insets");

	auto* aligned = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_size(aligned, 50, 30);
	vgui_widget_set_max_size(aligned, 40, 26);
	vgui_widget_set_margin(aligned, 3, 4, 7, 8);
	vgui_widget_set_pos(aligned, -16, 5);
	vgui_widget_set_anchor(aligned, VGUI_ANCHOR_END, VGUI_ANCHOR_CENTER, 0, 0, 0);
	check_rect(aligned, 137, 63, 40, 26, "anchor: END and CENTER use final size, margins and signed offsets");

	auto* safe_start = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_size(safe_start, 7, 9);
	vgui_widget_set_anchor(safe_start, VGUI_ANCHOR_START, VGUI_ANCHOR_START, 0, 0, 1);
	auto* stretch = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_pos(stretch, 5, 3);
	vgui_widget_set_size(stretch, 110, 100);
	vgui_widget_set_margin(stretch, 2, 4, 6, 8);
	vgui_widget_set_anchor(stretch, VGUI_ANCHOR_STRETCH, VGUI_ANCHOR_STRETCH, 11, 7, 1);
	vgui_context_set_safe_area(ui, 32, 24, 40, 84);
	check_rect(safe_start, 32, 24, 7, 9, "anchor: START can opt into the safe area");
	check_rect(stretch, 39, 31, 144, 70, "anchor: stretch intersects asymmetric safe area and nested padding");
	float cw, ch;
	vgui_panel_get_content_size(panel, &cw, &ch);
	check(near(cw, 169) && near(ch, 93), "anchor: content extent uses arranged geometry");

	vgui_context_set_ui_scale(ui, 1.25f);
	check_rect(stretch, 48.75f, 38.75f, 180, 37.5f, "anchor: non-integer DPI scales offsets, insets and padding");
	vgui_context_set_ui_scale(ui, 1.0f);
	check_rect(stretch, 39, 31, 144, 70, "anchor: DPI round trip preserves logical geometry");
	vgui_context_set_safe_area(ui, 195, 24, 124, 84);
	check_rect(stretch, 202, 31, 0, 70, "anchor: safe-area change relayouts and zero width is not auto");
	vgui_widget_set_min_size(stretch, 6, 0);
	vgui_widget_set_max_size(stretch, 0, 50);
	check_rect(stretch, 202, 31, 6, 50, "anchor: stretch honors min and max without moving its leading edge");
	vgui_widget_set_min_size(stretch, 0, 0);
	vgui_widget_set_max_size(stretch, 0, 0);
	vgui_context_set_safe_area(ui, 1000, 24, 40, 84);
	check_rect(stretch, 207, 31, 0, 70, "anchor: empty safe intersection collapses at the parent edge");

	vgui_context_set_safe_area(ui, 32, 24, 40, 84);
	auto* spacer = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_pos(spacer, 234, 156);
	vgui_widget_set_size(spacer, 20, 20);
	vgui_panel_set_scrollable(panel, 1, 1);
	vgui_panel_set_scroll(panel, 25, 30);
	check_rect(stretch, 14, 1, 144, 70, "anchor: absolute anchors scroll with the parent's content");
	auto* root_spacer = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_pos(root_spacer, 370, 260);
	vgui_widget_set_size(root_spacer, 10, 10);
	vgui_panel_set_scrollable(root, 1, 1);
	vgui_panel_set_scroll(root, 15, 15);
	check_rect(stretch, 14, 1, 129, 69, "anchor: nested safe intersection follows ancestor scrolling");

	vgui_panel_set_scrollable(root, 0, 0);
	vgui_panel_set_scrollable(panel, 0, 0);
	vgui_widget_set_layout(panel, VGUI_LAYOUT_ROW);
	check_rect(stretch, 112, 20, 110, 100, "anchor: automatic layouts ignore anchor settings");

	auto* fit = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_pos(fit, 40, 40);
	vgui_widget_set_padding(fit, 0, 0, 0, 0);
	auto* fixed_child = vgui_widget_add(fit, VGUI_PANEL, nullptr);
	vgui_widget_set_size(fixed_child, 30, 20);
	vgui_widget_set_pos(fixed_child, -16, -5);
	vgui_widget_set_anchor(fixed_child, VGUI_ANCHOR_END, VGUI_ANCHOR_CENTER, 0, 0, 0);
	auto* fill_child = vgui_widget_add(fit, VGUI_PANEL, nullptr);
	vgui_widget_set_size(fill_child, 200, 200);
	vgui_widget_set_pos(fill_child, 2, 1);
	vgui_widget_set_anchor(fill_child, VGUI_ANCHOR_STRETCH, VGUI_ANCHOR_STRETCH, 3, 4, 0);
	check_rect(fit, 40, 40, 46, 30, "anchor: auto-sized parent fits aligned content, ignoring stretch requests");
	check_rect(fill_child, 42, 41, 41, 25, "anchor: non-safe stretch uses the parent content box");
}

	struct a11y_walk_capture
{
	vgui_widget* edit = nullptr;
	vgui_widget* checkbox = nullptr;
	vgui_widget* hidden = nullptr;
	int total = 0;
	bool saw_edit = false;
	bool saw_checkbox = false;
	bool saw_hidden = false;
};

static void on_a11y_walk(vgui_widget* widget, void* user)
{
	a11y_walk_capture* s = (a11y_walk_capture*)user;
	if (!s || !widget) return;
	s->total++;
	if (widget == s->edit) s->saw_edit = true;
	if (widget == s->checkbox) s->saw_checkbox = true;
	if (widget == s->hidden) s->saw_hidden = true;
}

struct a11y_event_capture
{
	int focus = 0;
	int value = 0;
	int state = 0;
	int selection = 0;
	int alert = 0;
};

static void on_a11y_event(vgui_context*, vgui_widget* widget,
	vgui_a11y_event event, void* user)
{
	a11y_event_capture* s = (a11y_event_capture*)user;
	if (!s) return;
	switch (event)
	{
	case VGUI_A11Y_EVENT_FOCUS_CHANGED: if (widget) s->focus++; break;
	case VGUI_A11Y_EVENT_VALUE_CHANGED: if (widget) s->value++; break;
	case VGUI_A11Y_EVENT_STATE_CHANGED: if (widget) s->state++; break;
	case VGUI_A11Y_EVENT_SELECTION_CHANGED: if (widget) s->selection++; break;
	case VGUI_A11Y_EVENT_ALERT: if (!widget) s->alert++; break;
	default: break;
	}
}

static float srgb_linear(uint8_t v)
{
	const float c = (float)v / 255.0f;
	return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

static float contrast_ratio(vgui_color a, vgui_color b)
{
	auto luminance = [](vgui_color c)
	{
		const float r = srgb_linear((uint8_t)((c >> 16) & 0xFF));
		const float g = srgb_linear((uint8_t)((c >> 8) & 0xFF));
		const float bl = srgb_linear((uint8_t)(c & 0xFF));
		return 0.2126f * r + 0.7152f * g + 0.0722f * bl;
	};
	const float la = luminance(a);
	const float lb = luminance(b);
	const float hi = std::max(la, lb);
	const float lo = std::min(la, lb);
	return (hi + 0.05f) / (lo + 0.05f);
}

static void test_accessibility_e05(vgui_context* ui)
{
	vgui_widget_clear(vgui_root(ui));
	vgui_set_focus(ui, nullptr);

	vgui_widget* page = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_pos(page, 20, 20);
	vgui_widget_set_size(page, 420, 340);
	vgui_widget_set_layout(page, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_padding(page, 8, 8, 8, 8);
	vgui_widget_set_gap(page, 4);

	vgui_widget* label = vgui_widget_add(page, VGUI_LABEL, "Name");
	vgui_widget* edit = vgui_widget_add(page, VGUI_EDIT, "");
	vgui_widget_set_a11y_name(edit, "Name field");
	vgui_edit_set_text(edit, "hello");
	vgui_widget* checkbox = vgui_widget_add(page, VGUI_CHECKBOX, "Enabled");
	vgui_widget_set_checked(checkbox, 1);
	vgui_widget* button = vgui_widget_add(page, VGUI_BUTTON, "Save");
	vgui_widget* list = vgui_widget_add(page, VGUI_LIST, nullptr);
	vgui_widget* hidden = vgui_widget_add(page, VGUI_LABEL, "Hidden");
	vgui_widget_set_visible(hidden, 0);
	const vgui_item_id alpha = vgui_list_add_item(list, "Alpha", nullptr);
	const vgui_item_id beta = vgui_list_add_item(list, "Beta", nullptr);

	vgui_layout(ui);

	vgui_a11y_info info = {};
	vgui_widget_get_a11y_info(label, &info);
	check(info.role == VGUI_A11Y_ROLE_LABEL, "a11y: label role");
	check(info.name && std::strcmp(info.name, "Name") == 0, "a11y: label name");

	vgui_widget_get_a11y_info(edit, &info);
	check(info.role == VGUI_A11Y_ROLE_EDIT, "a11y: edit role");
	check(info.name && std::strcmp(info.name, "Name field") == 0, "a11y: explicit name");
	check(info.value && std::strcmp(info.value, "hello") == 0, "a11y: edit value");

	vgui_widget_get_a11y_info(checkbox, &info);
	check(info.role == VGUI_A11Y_ROLE_TOGGLE, "a11y: checkbox toggle role");
	check((info.states & VGUI_A11Y_CHECKED) != 0, "a11y: checked state");
	check(info.value && std::strcmp(info.value, "on") == 0, "a11y: toggle value on");

	vgui_set_focus(ui, edit);
	vgui_widget_get_a11y_info(edit, &info);
	check((info.states & VGUI_A11Y_FOCUSED) != 0, "a11y: focused state");
	vgui_edit_set_readonly(edit, 1);
	vgui_widget_get_a11y_info(edit, &info);
	check((info.states & VGUI_A11Y_READONLY) != 0, "a11y: readonly state");
	vgui_edit_set_readonly(edit, 0);

	vgui_widget_set_enabled(checkbox, 0);
	vgui_widget_get_a11y_info(checkbox, &info);
	check((info.states & VGUI_A11Y_DISABLED) != 0, "a11y: disabled state");
	vgui_widget_set_enabled(checkbox, 1);

	vgui_list_select(list, beta, 1);
	vgui_list_set_cursor(list, beta);
	vgui_widget_get_a11y_info(list, &info);
	check(info.role == VGUI_A11Y_ROLE_LIST, "a11y: list role");
	check(info.item == beta, "a11y: list current item");
	check(info.value && std::strcmp(info.value, "Beta") == 0, "a11y: list value");
	check((info.states & VGUI_A11Y_SELECTED) != 0, "a11y: list selected state");
	(void)alpha;

	vgui_widget_set_a11y_name(button, "Save button");
	vgui_widget_set_a11y_role(button, VGUI_A11Y_ROLE_SLIDER);
	check(std::strcmp(vgui_widget_get_a11y_name(button), "Save button") == 0,		"a11y: name override round-trip");
	check(vgui_widget_get_a11y_role(button) == VGUI_A11Y_ROLE_SLIDER,		"a11y: role override round-trip");
	vgui_widget_set_a11y_role(button, VGUI_A11Y_ROLE_NONE);
	check(vgui_widget_get_a11y_role(button) == VGUI_A11Y_ROLE_BUTTON,		"a11y: role falls back to derived");

	a11y_walk_capture walk;
	walk.edit = edit;
	walk.checkbox = checkbox;
	walk.hidden = hidden;
	vgui_context_a11y_walk(ui, on_a11y_walk, &walk);
	check(walk.total > 0, "a11y: walk visits widgets");
	check(walk.saw_edit && walk.saw_checkbox, "a11y: walk sees visible widgets");
	check(!walk.saw_hidden, "a11y: walk skips hidden widgets");

	a11y_event_capture events;
	const int token = vgui_context_add_a11y_listener(ui, on_a11y_event, &events);
	check(token != 0, "a11y: listener registered");
	vgui_set_focus(ui, nullptr);
	vgui_set_focus(ui, edit);
	check(events.focus == 1, "a11y: focus event");
	vgui_set_focus(ui, checkbox);
	vgui_input_key(ui, ' ', 1, 0);
	check(events.state == 1, "a11y: toggle state event");
	vgui_list_select(list, alpha, 1);
	check(events.selection >= 1, "a11y: selection event");
	vgui_context_announce(ui, "saved");
	check(events.alert == 1, "a11y: alert event");
	check(std::strcmp(vgui_context_get_a11y_announcement(ui), "saved") == 0,		"a11y: announcement text");
	vgui_context_remove_a11y_listener(ui, token);
	vgui_context_announce(ui, "ignored");
	check(events.alert == 1, "a11y: listener removal stops events");

	/* Focus trap: Tab cycles inside the trapped panel. */
	vgui_widget* trap = vgui_widget_add(vgui_root(ui), VGUI_PANEL, nullptr);
	vgui_widget_set_pos(trap, 460, 20);
	vgui_widget_set_size(trap, 200, 100);
	vgui_widget_set_layout(trap, VGUI_LAYOUT_COLUMN);
	vgui_widget* a1 = vgui_widget_add(trap, VGUI_BUTTON, "A1");
	vgui_widget* a2 = vgui_widget_add(trap, VGUI_BUTTON, "A2");
	vgui_widget_set_focus_trap(trap, 1);
	check(vgui_widget_get_focus_trap(trap) == 1, "focus trap: getter");
	vgui_layout(ui);
	vgui_set_focus(ui, a1);
	vgui_input_key(ui, VGUI_KEY_TAB, 1, 0);
	check(vgui_get_focus(ui) == a2, "focus trap: Tab moves inside");
	vgui_input_key(ui, VGUI_KEY_TAB, 1, 0);
	check(vgui_get_focus(ui) == a1, "focus trap: Tab wraps inside");
	vgui_input_key(ui, VGUI_KEY_TAB, 1, VGUI_MOD_SHIFT);
	check(vgui_get_focus(ui) == a2, "focus trap: Shift+Tab reverses inside");
	vgui_widget_set_focus_trap(trap, 0);
	check(vgui_widget_get_focus_trap(trap) == 0, "focus trap: clear");

	/* Floating Dock pages trap focus automatically. */
	vgui_widget* dock = vgui_widget_add(vgui_root(ui), VGUI_DOCK, nullptr);
	vgui_widget_set_pos(dock, 460, 140);
	vgui_widget_set_size(dock, 300, 200);
	vgui_widget* dock_page = vgui_widget_create(ui, VGUI_PANEL, nullptr);
	vgui_dock_panel_desc desc;
	vgui_dock_panel_desc_default(&desc);
	desc.id = "trap_test";
	desc.title = "Trap";
	desc.panel = dock_page;
	desc.zone = VGUI_DOCK_CENTER;
	const vgui_item_id dock_item = vgui_dock_add(dock, &desc);
	check(dock_item != 0, "focus trap: dock panel added");
	check(vgui_dock_float(dock, dock_item, 460, 140, 300, 200) == 1,		"focus trap: dock float");
	check(vgui_widget_get_focus_trap(dock_page) == 1,		"focus trap: floating dock page traps");
	check(vgui_dock_set_zone(dock, dock_item, VGUI_DOCK_CENTER, 0) == 1,		"focus trap: dock re-dock");
	check(vgui_widget_get_focus_trap(dock_page) == 0,		"focus trap: docked page does not trap");

	/* F10 opens the first MenuBar title using the keyboard only. */
	vgui_widget* bar = vgui_widget_add(vgui_root(ui), VGUI_MENUBAR, nullptr);
	vgui_widget_set_pos(bar, 20, 380);
	vgui_widget_set_size(bar, 300, 26);
	vgui_widget* menu = vgui_widget_create(ui, VGUI_MENU, nullptr);
	vgui_menu_add_item(menu, "Save");
	const vgui_item_id file_item = vgui_menubar_add_menu(bar, "File", menu);
	check(file_item != 0, "keyboard menu: menubar title");
	vgui_set_focus(ui, button);
	check(vgui_input_key(ui, VGUI_KEY_F10, 1, 0) == 1,		"keyboard menu: F10 opens");
	check(vgui_menu_is_open(menu) == 1, "keyboard menu: menu is open");
	check(vgui_menubar_get_active(bar) == file_item,		"keyboard menu: active title");
	check(vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0) == 1,		"keyboard menu: Esc closes");
	check(vgui_menu_is_open(menu) == 0, "keyboard menu: menu closed");

	/* High contrast palette: WCAG contrast for core surfaces. */
	vgui_theme hc = {};
	vgui_theme_high_contrast(&hc);
	check(contrast_ratio(hc.text, hc.panel_bg) >= 7.0f,		"high contrast: text/panel >= 7:1");
	check(contrast_ratio(hc.row_text, hc.list_bg) >= 7.0f,		"high contrast: row text/list >= 7:1");
	check(contrast_ratio(hc.row_selected_text, hc.row_selected) >= 7.0f,		"high contrast: selected row >= 7:1");
	check(contrast_ratio(hc.accent, hc.panel_bg) >= 4.5f,		"high contrast: accent/panel >= 4.5:1");
	check(contrast_ratio(hc.disabled, hc.panel_bg) >= 4.5f,		"high contrast: disabled/panel >= 4.5:1");

	vgui_set_focus(ui, nullptr);
	vgui_widget_clear(vgui_root(ui));
}

//-- reactive data binding (docs/data_binding_roadmap.md, Phase 0) -----------
struct bind_cb_model { int flag; };

static void bind_cb_get(void* user, vgui_bind_kind kind, void* out)
{
	(void)kind;
	*(int*)out = ((bind_cb_model*)user)->flag;
}

static void bind_cb_set(void* user, vgui_bind_kind kind, const void* in)
{
	(void)kind;
	((bind_cb_model*)user)->flag = (*(const int*)in) != 0;
}

/* P2 edit journal: keeps the last change plus stable copies of its text sides
 * (the pointers inside vgui_bind_change are only valid during the callback). */
struct bind_journal
{
	int count = 0;
	vgui_bind_change last = {};
	std::string old_text;
	std::string new_text;
};

static int bind_journal_record(vgui_context* ctx, const vgui_bind_change* change, void* user)
{
	(void)ctx;
	bind_journal* journal = (bind_journal*)user;
	journal->count++;
	journal->last = *change;
	journal->old_text = change->old_text ? change->old_text : "";
	journal->new_text = change->new_text ? change->new_text : "";
	return 1;
}

/* P3 derived binding: a value computed from several fields.  The dependency
 * models make the core re-run get() when any of them is marked dirty. */
struct derived_model
{
	float a = 0.0f;
	float b = 0.0f;
	std::string text;	/* scratch buffer handed to the control */
	int reads = 0;
};

static void derived_get(void* user, vgui_bind_kind kind, void* out)
{
	(void)kind;
	derived_model* m = (derived_model*)user;
	m->reads++;
	char buf[64] = {};
	snprintf(buf, sizeof(buf), "%.2f", (double)(m->a + m->b));
	m->text = buf;
	*(const char**)out = m->text.c_str();
}

static void test_binding(font_familys_t* familys)
{
	vgui_context* ctx = vgui_create(familys, 16.0f);
	vgui_context_set_size(ctx, 400, 300);
	vgui_widget_set_layout(vgui_root(ctx), VGUI_LAYOUT_ABSOLUTE);

	struct model_t { float volume; int flag; int sel; std::string name; };
	model_t m;
	m.volume = 0.25f;
	m.flag = 1;
	m.sel = 0;
	m.name = "Hello";

	vgui_widget* root = vgui_root(ctx);
	vgui_widget* s1 = vgui_widget_add(root, VGUI_SLIDER, "");
	vgui_widget* s2 = vgui_widget_add(root, VGUI_SLIDER, "");
	vgui_widget* chk = vgui_widget_add(root, VGUI_CHECKBOX, "");
	vgui_widget* lbl = vgui_widget_add(root, VGUI_LABEL, "");
	vgui_widget_set_pos(s1, 10.0f, 10.0f);   vgui_widget_set_size(s1, 200.0f, 24.0f);
	vgui_widget_set_pos(s2, 10.0f, 50.0f);   vgui_widget_set_size(s2, 200.0f, 24.0f);
	vgui_widget_set_pos(chk, 10.0f, 90.0f);  vgui_widget_set_size(chk, 200.0f, 24.0f);
	vgui_widget_set_pos(lbl, 10.0f, 130.0f); vgui_widget_set_size(lbl, 200.0f, 24.0f);

	vgui_binding* b1 = vgui_bind(ctx, s1, VGUI_BIND_VALUE, &m, VGUI_OFFSET(model_t, volume));
	vgui_bind(ctx, s2, VGUI_BIND_VALUE, &m, VGUI_OFFSET(model_t, volume));
	vgui_bind(ctx, chk, VGUI_BIND_CHECKED, &m, VGUI_OFFSET(model_t, flag));
	vgui_bind(ctx, lbl, VGUI_BIND_TEXT, &m, VGUI_OFFSET(model_t, name));

	// bind() initializes widgets from the model immediately.
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(s1), 0.25f), "binding: slider1 initialized from model");
	check(near(vgui_widget_get_value(s2), 0.25f), "binding: slider2 initialized from model");
	check(vgui_widget_get_checked(chk) == 1, "binding: checkbox initialized from model");
	check(std::string(vgui_widget_get_text(lbl)) == "Hello", "binding: label text initialized from model");

	// model -> widget flush, triggered only by a version bump.
	m.volume = 0.7f;
	m.flag = 0;
	m.name = "World";
	vgui_model_mark_dirty(ctx, &m);
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(s1), 0.7f), "binding: model->widget flush (value)");
	check(near(vgui_widget_get_value(s2), 0.7f), "binding: model->widget flush (second widget)");
	check(vgui_widget_get_checked(chk) == 0, "binding: model->widget flush (checked)");
	check(std::string(vgui_widget_get_text(lbl)) == "World", "binding: model->widget flush (text)");

	// An idle update (no version bump) must not re-push anything.
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(s1), 0.7f), "binding: idle update is a no-op");

	// widget -> model writeback through a real user drag.
	vgui_input_mouse_move(ctx, 110.0f, 22.0f);
	vgui_input_mouse_down(ctx, 1, 110.0f, 22.0f, 1);
	vgui_input_mouse_move(ctx, 160.0f, 22.0f);
	vgui_input_mouse_up(ctx, 1, 160.0f, 22.0f, 1);
	check(m.volume > 0.5f, "binding: widget->model writeback on drag");
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(s2), vgui_widget_get_value(s1)),
		"binding: writeback syncs sibling without echo");

	// Checkbox click writes back to the model too.
	vgui_input_mouse_move(ctx, 110.0f, 102.0f);
	vgui_input_mouse_down(ctx, 1, 110.0f, 102.0f, 1);
	vgui_input_mouse_up(ctx, 1, 110.0f, 102.0f, 1);
	check(m.flag == 1, "binding: checkbox click writes back");

	// unbind stops future model->widget sync for that binding only.
	vgui_unbind(ctx, b1);
	m.volume = 0.1f;
	vgui_model_mark_dirty(ctx, &m);
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(s2), 0.1f), "binding: sibling still bound after unbind");

	// callback binding + invalidate resync.
	bind_cb_model cm = { 1 };
	vgui_widget* chk2 = vgui_widget_add(root, VGUI_CHECKBOX, "");
	vgui_widget_set_pos(chk2, 10.0f, 170.0f);
	vgui_widget_set_size(chk2, 200.0f, 24.0f);
	vgui_binding* cb = vgui_bind_cb(ctx, chk2, VGUI_BIND_CHECKED, &cm, bind_cb_get, bind_cb_set);
	vgui_update(ctx, 0.016f);
	check(vgui_widget_get_checked(chk2) == 1, "binding: cb initialized from model");
	cm.flag = 0;
	vgui_binding_invalidate(cb);
	vgui_update(ctx, 0.016f);
	check(vgui_widget_get_checked(chk2) == 0, "binding: cb invalidate -> resync");

	// ---- SELECTION binding (list row index, both directions) ----
	vgui_widget* list = vgui_widget_add(root, VGUI_LIST, nullptr);
	vgui_widget_set_pos(list, 250.0f, 10.0f);
	vgui_widget_set_size(list, 140.0f, 160.0f);
	vgui_item_id li0 = vgui_list_add_item(list, "row0", nullptr);
	vgui_item_id li1 = vgui_list_add_item(list, "row1", nullptr);
	vgui_item_id li2 = vgui_list_add_item(list, "row2", nullptr);

	m.sel = 1;
	vgui_bind(ctx, list, VGUI_BIND_SELECTION, &m, VGUI_OFFSET(model_t, sel));
	vgui_update(ctx, 0.016f);
	check(vgui_list_get_selected_count(list) == 1, "binding: selection initialized (count)");
	check(vgui_list_get_selected(list, 0) == li1, "binding: selection initialized (row 1)");

	m.sel = 2;
	vgui_model_mark_dirty(ctx, &m);
	vgui_update(ctx, 0.016f);
	check(vgui_list_get_selected(list, 0) == li2, "binding: selection model->widget");
	check(m.sel == 2, "binding: model->widget selection does not echo back");

	m.sel = -1;
	vgui_model_mark_dirty(ctx, &m);
	vgui_update(ctx, 0.016f);
	check(vgui_list_get_selected_count(list) == 0, "binding: selection cleared by -1");

	// widget -> model: selecting a row writes its index back.
	vgui_list_select(list, li0, 1);
	check(m.sel == 0, "binding: selection writeback (row 0)");
	vgui_list_select(list, li0, 0);
	check(m.sel == -1, "binding: selection writeback (deselect -> -1)");

	// ---- C++ member-pointer sugar (vgui::bind) ----
	vgui_widget* s3 = vgui_widget_add(root, VGUI_SLIDER, "");
	vgui_widget_set_pos(s3, 250.0f, 200.0f);
	vgui_widget_set_size(s3, 200.0f, 24.0f);
	m.volume = 0.4f;
	vgui::bind(ctx, s3, VGUI_BIND_VALUE, &m, &model_t::volume);
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(s3), 0.4f), "binding: C++ sugar initializes widget");
	m.volume = 0.9f;
	vgui_model_mark_dirty(ctx, &m);
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(s3), 0.9f), "binding: C++ sugar model->widget");

	// ---- P2: edit journal (undo integration) ----
	bind_journal jr;
	void* rec_user = nullptr;
	vgui_set_edit_recorder(ctx, bind_journal_record, &jr);
	check(vgui_get_edit_recorder(ctx, &rec_user) == &bind_journal_record && rec_user == &jr,
		"journal: recorder installed");

	// Programmatic writes and model->widget flushes are never reported.
	int record_base = jr.count;
	vgui_widget_set_value(s1, 0.33f);
	vgui::model_write(ctx, &m, &model_t::volume) = 0.44f;
	vgui_update(ctx, 0.016f);
	check(jr.count == record_base, "journal: programmatic writes not recorded");
	check(near(vgui_widget_get_value(s2), 0.44f), "journal: model_write pushes to bound widgets");

	// A real drag reports the field with both sides of the change.  s2 is the
	// bound slider here (s1 was unbound earlier).
	vgui_input_mouse_move(ctx, 110.0f, 62.0f);
	vgui_input_mouse_down(ctx, 1, 110.0f, 62.0f, 1);
	vgui_input_mouse_move(ctx, 170.0f, 62.0f);
	vgui_input_mouse_up(ctx, 1, 170.0f, 62.0f, 1);
	check(jr.count > record_base, "journal: drag recorded");
	check(jr.last.model == &m && jr.last.offset == VGUI_OFFSET(model_t, volume) &&
		jr.last.value_type == VGUI_BINDV_FLOAT,
		"journal: change identifies the field");
	check(jr.last.old_number < jr.last.new_number, "journal: change carries old/new value");

	// Undo replay: raw write restores the model, bound widgets follow, and the
	// replay itself is not recorded (no recursive undo entries).
	const double dragged_to = jr.last.new_number;
	const double dragged_from = jr.last.old_number;
	int after_drag = jr.count;
	vgui_model_write_raw(ctx, &m, VGUI_OFFSET(model_t, volume), VGUI_BINDV_FLOAT,
		dragged_from, nullptr);
	check(near(m.volume, (float)dragged_from), "journal: raw write restores the model");
	check(jr.count == after_drag, "journal: raw write is not recorded");
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(s3), (float)dragged_from),
		"journal: undo resyncs the sibling widget");
	vgui_model_write_raw(ctx, &m, VGUI_OFFSET(model_t, volume), VGUI_BINDV_FLOAT,
		dragged_to, nullptr);
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(s3), (float)dragged_to), "journal: redo restores the drag");

	// TEXT changes carry both strings; typing into a bound edit is a user edit.
	vgui_widget* ed = vgui_widget_add(root, VGUI_EDIT, "");
	vgui_widget_set_pos(ed, 10.0f, 250.0f);
	vgui_widget_set_size(ed, 200.0f, 24.0f);
	m.name = "abc";
	vgui_bind(ctx, ed, VGUI_BIND_TEXT, &m, VGUI_OFFSET(model_t, name));
	vgui_update(ctx, 0.016f);
	check(std::string(vgui_widget_get_text(ed)) == "abc", "binding: edit initialized from model");
	jr.count = 0;
	vgui_set_focus(ctx, ed);
	vgui_input_text(ctx, "d");
	check(jr.count == 1, "journal: typed text recorded once");
	check(jr.old_text == "abc" && jr.new_text == "abcd",
		"journal: text change carries both sides");
	check(m.name == "abcd", "journal: typed text written back to the model");

	vgui_model_write_raw(ctx, &m, VGUI_OFFSET(model_t, name), VGUI_BINDV_TEXT, 0.0, "abc");
	check(m.name == "abc", "journal: raw text write restores the model");
	check(jr.count == 1, "journal: raw text write is not recorded");
	vgui_update(ctx, 0.016f);
	check(std::string(vgui_widget_get_text(ed)) == "abc", "journal: undo resyncs the edit widget");

	// Recorder suppression and removal.
	vgui_set_edit_record_enabled(ctx, 0);
	vgui_input_text(ctx, "z");
	check(jr.count == 1, "journal: disabled recorder stays silent");
	vgui_set_edit_record_enabled(ctx, 1);
	vgui_set_edit_recorder(ctx, nullptr, nullptr);
	check(vgui_get_edit_recorder(ctx, &rec_user) == nullptr && rec_user == nullptr,
		"journal: recorder removed");

	// ---- P3: derived (computed) binding driven by dependencies ----
	derived_model dm;
	dm.a = 1.0f;
	dm.b = 2.0f;
	vgui_widget* dl = vgui_widget_add(root, VGUI_LABEL, "");
	vgui_binding* expr = vgui_bind_cb(ctx, dl, VGUI_BIND_TEXT, &dm, derived_get, nullptr);
	vgui_binding_add_dependency(expr, &dm);
	vgui_update(ctx, 0.016f);
	check(std::string(vgui_widget_get_text(dl)) == "3.00",
		"derived: computed value initialized");

	dm.a = 4.0f;
	vgui_model_mark_dirty(ctx, &dm);
	vgui_update(ctx, 0.016f);
	check(std::string(vgui_widget_get_text(dl)) == "6.00",
		"derived: dependency change recomputes");
	int reads = dm.reads;
	dm.a = 9.0f;	/* not marked dirty */
	vgui_update(ctx, 0.016f);
	check(std::string(vgui_widget_get_text(dl)) == "6.00" && dm.reads == reads,
		"derived: idle frame does not recompute");
	vgui_model_mark_dirty(ctx, &dm);
	vgui_update(ctx, 0.016f);
	check(std::string(vgui_widget_get_text(dl)) == "11.00",
		"derived: mark_dirty refreshes the computed value");

	/* Flush diagnostics: idle frames push nothing. */
	check(vgui_binding_count(ctx) > 0, "binding: live count diagnostic");
	vgui_update(ctx, 0.016f);
	check(vgui_binding_last_flush_count(ctx) == 0, "binding: idle flush count is zero");
	/* A dirty model whose computed value did not change re-evaluates but writes
	 * nothing, so it must not count as a push. */
	vgui_model_mark_dirty(ctx, &dm);
	vgui_update(ctx, 0.016f);
	check(vgui_binding_last_flush_count(ctx) == 0, "binding: unchanged push writes nothing");
	dm.a = 12.0f;
	vgui_model_mark_dirty(ctx, &dm);
	vgui_update(ctx, 0.016f);
	check(std::string(vgui_widget_get_text(dl)) == "14.00" &&
		vgui_binding_last_flush_count(ctx) >= 1, "binding: flush count tracks pushes");

	vgui_destroy(ctx);
}

/* P3: std::vector<Row> rendered through a virtual row source. */
struct entity_row
{
	std::string name;
	std::string kind;
	bool locked = false;
};

static void test_binding_collection(font_familys_t* familys)
{
	vgui_context* ctx = vgui_create(familys, 16.0f);
	vgui_context_set_size(ctx, 400, 300);
	vgui_widget_set_layout(vgui_root(ctx), VGUI_LAYOUT_ABSOLUTE);

	std::vector<entity_row> data;
	data.push_back({ "Cube", "Mesh", false });
	data.push_back({ "Sun", "Light", true });

	vgui::vector_rows<entity_row> rows(&data,
		[](const entity_row& r) { return r.name; },
		[](const entity_row& r) { return r.kind; },
		[](const entity_row& r) -> vgui_item_id {
			/* Stable per name, independent of vector order. */
			vgui_item_id h = 1469598103u;
			for (char c : r.name) h = (h ^ (vgui_item_id)(unsigned char)c) * 1099511628211u;
			return h ? h : 1;
		},
		[](const entity_row& r) { return !r.locked; });

	vgui_widget* list = vgui_widget_add(vgui_root(ctx), VGUI_LIST, nullptr);
	vgui_widget_set_pos(list, 10.0f, 10.0f);
	vgui_widget_set_size(list, 200.0f, 120.0f);
	rows.attach(list);
	vgui_update(ctx, 0.016f);

	check(vgui_list_is_virtual(list) == 1, "collection: vector_rows installs a virtual source");
	check(vgui_list_get_count(list) == 2, "collection: row count follows the vector");

	vgui_item_id first = vgui_list_get_item_at(list, 0);
	check(first != 0, "collection: row id from the accessor");
	check(std::string(vgui_list_get_item_text(list, first)) == "Cube",
		"collection: row label from the accessor");
	check(vgui_list_get_item_enabled(list, first) == 1, "collection: enabled row");
	vgui_item_id second = vgui_list_get_item_at(list, 1);
	check(vgui_list_get_item_enabled(list, second) == 0, "collection: disabled row");

	data.push_back({ "Spark", "Fx", false });
	rows.refresh();
	vgui_update(ctx, 0.016f);
	check(vgui_list_get_count(list) == 3, "collection: refresh picks up new rows");

	data[0].name = "Cube.001";
	rows.invalidate_rows(0, 1);
	vgui_update(ctx, 0.016f);
	check(std::string(vgui_list_get_item_text(list, vgui_list_get_item_at(list, 0))) == "Cube.001",
		"collection: invalidate_rows refreshes content");

	/* detach() releases the source before the adapter dies: the control must not
	 * keep pointing at the (soon to be gone) callback table. */
	rows.detach();
	vgui_update(ctx, 0.016f);
	check(vgui_list_is_virtual(list) == 0, "collection: detach clears the row source");

	vgui_destroy(ctx);
}

//-- P4: string expression DSL + automatic dependency analysis ---------------
struct expr_order
{
	float price = 2.0f;
	int qty = 3;
	std::string name = "Widget";
	float volume = 0.75f;
	int unrelated = 0;
	int getter_reads = 0;
	std::string getter_scratch;
};

/* A custom getter variable that also records how often it is evaluated. */
static void expr_custom_get(void* user, int value_type, void* out)
{
	expr_order* m = (expr_order*)user;
	(void)value_type;
	m->getter_reads++;
	m->getter_scratch = "PREMIUM";
	*(const char**)out = m->getter_scratch.c_str();
}

/* Independent counter for the second (no-dep) getter, so a mark_dirty that
 * legitimately recomputes 'grade' cannot be mistaken for recomputing 'tag'. */
struct expr_tag_state { int reads = 0; std::string scratch = "TAG"; };
static void expr_tag_get(void* user, int value_type, void* out)
{
	expr_tag_state* t = (expr_tag_state*)user;
	(void)value_type;
	t->reads++;
	*(const char**)out = t->scratch.c_str();
}

static void test_binding_expr(font_familys_t* familys)
{
	vgui_context* ctx = vgui_create(familys, 16.0f);
	vgui_context_set_size(ctx, 400, 300);
	vgui_widget_set_layout(vgui_root(ctx), VGUI_LAYOUT_ABSOLUTE);

	expr_order m;
	vgui_expr_scope* scope = vgui_expr_scope_create(ctx);
	vgui_expr_scope_add_field(scope, "price", &m, VGUI_OFFSET(expr_order, price), VGUI_BINDV_FLOAT);
	vgui_expr_scope_add_field(scope, "qty", &m, VGUI_OFFSET(expr_order, qty), VGUI_BINDV_INT);
	vgui_expr_scope_add_field(scope, "name", &m, VGUI_OFFSET(expr_order, name), VGUI_BINDV_TEXT);
	vgui_expr_scope_add_field(scope, "volume", &m, VGUI_OFFSET(expr_order, volume), VGUI_BINDV_FLOAT);
	/* unrelated is deliberately NOT registered as a variable. */
	check(vgui_expr_scope_var_count(scope) == 4, "expr: registered variable count");

	char err[256];

	// Numeric expression -> VALUE widget, initialized once.
	vgui_widget* total = vgui_widget_add(vgui_root(ctx), VGUI_LABEL, "");
	vgui_binding* bt = vgui_bind_expr(ctx, total, VGUI_BIND_VALUE, scope, "price * qty", err, sizeof err);
	check(bt != nullptr && err[0] == '\0', "expr: numeric expression compiles");
	check(near(vgui_widget_get_value(total), 6.0f), "expr: numeric value initialized (2*3)");

	// TEXT expression with a function + string concatenation.
	vgui_widget* label = vgui_widget_add(vgui_root(ctx), VGUI_LABEL, "");
	vgui_binding* bl = vgui_bind_expr(ctx, label, VGUI_BIND_TEXT, scope,
		"'Total: ' + price * qty + ' (' + upper(name) + ')'", err, sizeof err);
	check(bl != nullptr && err[0] == '\0', "expr: text expression compiles");
	check(std::string(vgui_widget_get_text(label)) == "Total: 6 (WIDGET)",
		"expr: text expression evaluates (concat + upper)");

	// PROGRESS expression with clamp().
	vgui_widget* prog = vgui_widget_add(vgui_root(ctx), VGUI_PROGRESS, nullptr);
	vgui_binding* bp = vgui_bind_expr(ctx, prog, VGUI_BIND_PROGRESS, scope,
		"clamp(volume, 0, 1)", err, sizeof err);
	check(bp != nullptr, "expr: clamp expression compiles");
	check(near(vgui_widget_get_value(prog), 0.75f), "expr: clamp() result bound");

	// Percentage text for a thin bar whose built-in label is hidden (demo uses
	// this exact shape on the right of its progress bar).
	vgui_widget* pct = vgui_widget_add(vgui_root(ctx), VGUI_LABEL, "");
	vgui_binding* bpc = vgui_bind_expr(ctx, pct, VGUI_BIND_TEXT, scope,
		"round(clamp(volume, 0, 1) * 100) + '%'", err, sizeof err);
	check(bpc != nullptr && err[0] == '\0', "expr: percentage text compiles");
	check(std::string(vgui_widget_get_text(pct)) == "75%",
		"expr: percentage text formats as integer + percent");

	// Comparison + logic -> CHECKED.
	vgui_widget* chk = vgui_widget_add(vgui_root(ctx), VGUI_CHECKBOX, "");
	vgui_binding* bc = vgui_bind_expr(ctx, chk, VGUI_BIND_CHECKED, scope,
		"qty > 2 && len(name) >= 6", err, sizeof err);
	check(bc != nullptr, "expr: boolean expression compiles");
	check(vgui_widget_get_checked(chk) == 1, "expr: comparison + logic -> checked");

	// ---- automatic dependency analysis ----
	m.price = 5.0f;
	m.qty = 4;
	m.name = "Gadget";
	m.volume = 0.4f;
	vgui_model_mark_dirty(ctx, &m);
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(total), 20.0f), "expr: referenced model change recomputes value");
	check(std::string(vgui_widget_get_text(label)) == "Total: 20 (GADGET)",
		"expr: referenced model change recomputes text");
	check(near(vgui_widget_get_value(prog), 0.4f), "expr: referenced model change recomputes clamp");

	// Idle frame: no recompute, no writes.
	int flush_before = vgui_binding_last_flush_count(ctx);
	vgui_update(ctx, 0.016f);
	check(vgui_binding_last_flush_count(ctx) == 0 && flush_before >= 0,
		"expr: idle frame does no work");

	// A model that no expression references: mark dirty must not push anything.
	m.unrelated = 42;
	vgui_model_mark_dirty(ctx, &m);
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(total), 20.0f) &&
		vgui_binding_last_flush_count(ctx) == 0,
		"expr: unrelated field change does not recompute (auto deps are exact)");

	// Recompute whose result is unchanged writes nothing.
	m.qty = 4; m.price = 5.0f;
	vgui_model_mark_dirty(ctx, &m);
	vgui_update(ctx, 0.016f);
	check(vgui_binding_last_flush_count(ctx) == 0, "expr: unchanged result writes nothing");

	// ---- getter variable with dep_model ----
	m.getter_reads = 0;
	vgui_widget* ggetter = vgui_widget_add(vgui_root(ctx), VGUI_LABEL, "");
	vgui_binding* bg = vgui_bind_expr(ctx, ggetter, VGUI_BIND_TEXT, scope, "grade", err, sizeof err);
	check(bg == nullptr && err[0] != '\0', "expr: undefined variable fails to compile");
	vgui_expr_scope_add_getter(scope, "grade", VGUI_BINDV_TEXT, expr_custom_get, &m, &m);
	vgui_binding* bg2 = vgui_bind_expr(ctx, ggetter, VGUI_BIND_TEXT, scope, "grade + ' TIER'", err, sizeof err);
	check(bg2 != nullptr, "expr: getter variable compiles");
	check(std::string(vgui_widget_get_text(ggetter)) == "PREMIUM TIER",
		"expr: getter variable evaluates");
	check(m.getter_reads >= 1, "expr: getter was evaluated");
	int reads_after_init = m.getter_reads;
	vgui_model_mark_dirty(ctx, &m);
	vgui_update(ctx, 0.016f);
	check(m.getter_reads > reads_after_init, "expr: getter dep_model retriggers evaluation");

	// getter with dep_model=NULL -> only invalidate() pushes.
	expr_tag_state tag_state;
	vgui_expr_scope_add_getter(scope, "tag", VGUI_BINDV_TEXT, expr_tag_get, &tag_state, nullptr);
	vgui_widget* tagw = vgui_widget_add(vgui_root(ctx), VGUI_LABEL, "");
	vgui_binding* btag = vgui_bind_expr(ctx, tagw, VGUI_BIND_TEXT, scope, "tag", err, sizeof err);
	check(btag != nullptr, "expr: getter (no dep) compiles");
	/* A newly bound cb binding has seen==0 and re-applies on the first update;
	 * settle that before measuring. */
	vgui_update(ctx, 0.016f);
	int tag_reads = tag_state.reads;
	vgui_model_mark_dirty(ctx, &m);
	vgui_update(ctx, 0.016f);
	check(tag_state.reads == tag_reads, "expr: getter (no dep) is not retriggered by mark_dirty");
	vgui_binding_invalidate(btag);
	vgui_update(ctx, 0.016f);
	check(tag_state.reads > tag_reads, "expr: getter (no dep) retriggers on invalidate");

	// ---- error handling ----
	vgui_widget* bad = vgui_widget_add(vgui_root(ctx), VGUI_LABEL, "");
	check(vgui_bind_expr(ctx, bad, VGUI_BIND_TEXT, scope, "(price * qty", err, sizeof err) == nullptr &&
		err[0] != '\0', "expr: unbalanced paren reports error");
	check(vgui_bind_expr(ctx, bad, VGUI_BIND_TEXT, scope, "nosuchvar + 1", err, sizeof err) == nullptr &&
		err[0] != '\0', "expr: unknown variable reports error");
	check(vgui_bind_expr(ctx, bad, VGUI_BIND_TEXT, scope, "mystery(1)", err, sizeof err) == nullptr &&
		err[0] != '\0', "expr: unknown function reports error");
	check(vgui_bind_expr(ctx, bad, VGUI_BIND_TEXT, scope, "", err, sizeof err) == nullptr &&
		err[0] != '\0', "expr: empty expression reports error");
	check(std::string(vgui_expr_scope_last_error(scope)).size() > 0,
		"expr: last error retained for diagnostics");

	// ---- read-only: expression bindings have no setter / no edit-journal record ----
	/* A genuine checkbox edit must not write back or be reported: the expression
	 * binding installs set=NULL, so there is no model field or journal entry. */
	bind_journal expr_journal;
	vgui_set_edit_recorder(ctx, bind_journal_record, &expr_journal);
	vgui_widget_set_pos(chk, 10.0f, 220.0f);
	vgui_widget_set_size(chk, 180.0f, 24.0f);
	vgui_input_mouse_move(ctx, 20.0f, 232.0f);
	vgui_input_mouse_down(ctx, 1, 20.0f, 232.0f, 1);
	vgui_input_mouse_up(ctx, 1, 20.0f, 232.0f, 1);
	vgui_update(ctx, 0.016f);
	check(expr_journal.count == 0, "expr: read-only binding produces no edit record");
	vgui_set_edit_recorder(ctx, nullptr, nullptr);

	// unbind engine, scope still owns ASTs; destroying ctx first is the contract.
	vgui_unbind(ctx, bt);
	vgui_unbind(ctx, bl);
	vgui_destroy(ctx);
	vgui_expr_scope_destroy(scope);
}

// A slider/progress bound with a non-default range must speak the model's
// actual units, not the widget's normalised [0,1] value.  Otherwise a model
// value of 12.5 on a [0,50] slider is written verbatim into w->value, clamps
// to 1.0 at paint time and parks the knob against the right edge (half of it
// clipped) - and dragging writes 0..1 back into the model.
static void test_binding_slider_range(font_familys_t* familys)
{
	vgui_context* ctx = vgui_create(familys, 16.0f);
	vgui_context_set_size(ctx, 400, 300);
	vgui_widget_set_layout(vgui_root(ctx), VGUI_LAYOUT_ABSOLUTE);

	struct range_model { float price; float ratio; };
	range_model m = { 12.5f, 25.0f };

	vgui_widget* sl = vgui_widget_add(vgui_root(ctx), VGUI_SLIDER, "");
	vgui_widget_set_pos(sl, 10.0f, 10.0f);
	vgui_widget_set_size(sl, 200.0f, 24.0f);
	vgui_widget_set_range(sl, 0.0f, 50.0f);
	vgui_binding* bs = vgui_bind(ctx, sl, VGUI_BIND_VALUE, &m, VGUI_OFFSET(range_model, price));

	vgui_widget* pg = vgui_widget_add(vgui_root(ctx), VGUI_PROGRESS, nullptr);
	vgui_widget_set_pos(pg, 10.0f, 50.0f);
	vgui_widget_set_size(pg, 200.0f, 10.0f);
	vgui_widget_set_range(pg, 0.0f, 100.0f);
	vgui_bind(ctx, pg, VGUI_BIND_PROGRESS, &m, VGUI_OFFSET(range_model, ratio));

	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(sl), 12.5f),
		"range binding: slider apply maps model 12.5 into [0,50] (not clamped to 1)");
	check(near(vgui_widget_get_value(pg), 25.0f),
		"range binding: progress apply maps model 25 into [0,100]");
	// Paint uses clamp(w->value,0,1); with a correct 0.25 normalised value the
	// knob sits at a quarter of the track instead of clipping at the edge.
	check(vgui_widget_get_value(sl) < 50.0f,
		"range binding: slider knob not parked at the clipped right edge");

	// model -> widget flush stays in real units.
	m.price = 37.5f;
	m.ratio = 80.0f;
	vgui_model_mark_dirty(ctx, &m);
	vgui_update(ctx, 0.016f);
	check(near(vgui_widget_get_value(sl), 37.5f), "range binding: model->widget flush in units");
	check(near(vgui_widget_get_value(pg), 80.0f), "range binding: progress flush in units");

	// widget -> model writeback through a real drag: drop at x=110 (half the
	// 200px track) must write ~25 into the [0,50] model, not ~0.5.
	vgui_input_mouse_move(ctx, 110.0f, 22.0f);
	vgui_input_mouse_down(ctx, 1, 110.0f, 22.0f, 1);
	vgui_input_mouse_up(ctx, 1, 110.0f, 22.0f, 1);
	check(m.price > 20.0f && m.price < 30.0f,
		"range binding: drag writeback in model units (not normalised 0..1)");

	(void)bs;
	vgui_destroy(ctx);
}

static void test_zero_width_text(font_familys_t* fonts)
{
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ctx(vgui_create(fonts, 24), vgui_destroy);
	vgui_context_set_size(ctx.get(), 320, 180);
	auto* root = vgui_root(ctx.get());
	vgui_widget_set_layout(root, VGUI_LAYOUT_ABSOLUTE);
	// DejaVu Sans assigns a nonzero nominal advance to U+00AD.
	const char text[] = "A\u00AD" "Z";
	auto* label = vgui_widget_add(root, VGUI_LABEL, "AZ");
	float plain_width = 0, control_width = 0;
	vgui_widget_get_rect(label, nullptr, nullptr, &plain_width, nullptr);
	vgui_widget_set_text(label, text);
	vgui_widget_get_rect(label, nullptr, nullptr, &control_width, nullptr);
	check(plain_width > 0 && near(plain_width, control_width),
		"zero width text: a soft hyphen does not grow a label's intrinsic width");

	auto* edit = vgui_widget_add(root, VGUI_EDIT, nullptr);
	vgui_widget_set_pos(edit, 8, 40);
	vgui_widget_set_size(edit, 160, 30);
	vgui_edit_set_text(edit, text);
	vgui_layout(ctx.get()); // Establish the viewport before caret auto-scroll.
	vgui_set_focus(ctx.get(), edit);
	vgui_edit_set_cursor(edit, 1);
	int before = -1, after = -2;
	const bool before_rect = vgui_context_get_text_input_rect(ctx.get(), &before, nullptr, nullptr, nullptr) != 0;
	vgui_input_key(ctx.get(), VGUI_KEY_RIGHT, 1, 0);
	const bool after_rect = vgui_context_get_text_input_rect(ctx.get(), &after, nullptr, nullptr, nullptr) != 0;
	check(vgui_edit_get_cursor(edit) == 3 && std::string(vgui_edit_get_text(edit)) == text,
		"zero width text: cursor crosses the preserved UTF-8 bytes");
	if (before != after) std::fprintf(stderr, "zero width text: IME x moved from %d to %d\n", before, after);
	check(before_rect && after_rect && before == after,
		"zero width text: crossing the control does not move the IME x coordinate");
}

static void test_label_orientation(font_familys_t* fonts)
{
	std::unique_ptr<ovg_ctx_cb, decltype(&free_ctx_cb)> cb(new_ctx_cb(), free_ctx_cb);
	std::unique_ptr<rvg_t, void (*)(rvg_t*)> vg(cb->new_rvg(cb->ac), cb->destroy_rvg);
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ctx(vgui_create(fonts, 16.0f), vgui_destroy);
	vg->width = 320;
	vg->height = 240;
	vgui_context_set_size(ctx.get(), vg->width, vg->height);
	auto* root = vgui_root(ctx.get());
	vgui_widget_set_layout(root, VGUI_LAYOUT_ABSOLUTE);
	auto* label = vgui_widget_add(root, VGUI_LABEL, "WiWi");
	vgui_widget_set_pos(label, 20, 30);
	vgui_widget_set_padding(label, 3, 4, 5, 6);
	const float line = vgui_widget_get_line_height(label);
	float w = 0, h = 0;
	vgui_widget_get_rect(label, nullptr, nullptr, &w, &h);
	check(vgui_label_get_text_orientation(label) == VGUI_LABEL_TEXT_HORIZONTAL &&
		near(w, vgui_widget_measure_text(label, "WiWi") + 8) && near(h, line + 10),
		"label orientation: horizontal is the default with unchanged intrinsic size");

	// Use combining acute and a woman-technologist emoji ZWJ sequence: each
	// is one row even if the fixture font does not cover the whole cluster.
	const char* expected[] = {"e\xcc\x81", "\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb", "i"};
	const std::string text = std::string(expected[0]) + "\r\n" + expected[1] + "\n\r" + expected[2];
	vgui_widget_set_text(label, text.c_str());
	vgui_label_set_text_orientation(label, VGUI_LABEL_TEXT_VERTICAL);
	float column_width = 0;
	for (const char* cluster : expected)
		column_width = std::max(column_width, vgui_widget_measure_text(label, cluster));
	vgui_widget_get_rect(label, nullptr, nullptr, &w, &h);
	check(vgui_label_get_text_orientation(label) == VGUI_LABEL_TEXT_VERTICAL &&
		near(w, column_width + 8) && near(h, 6 * line + 10),
		"label orientation: autosize uses the widest grapheme and one row per grapheme or hard break");

	struct text_draw { std::string text; glm::vec2 pos; float width, align_x; uint32_t color; glm::ivec4 clip; };
	static std::vector<text_draw> calls;
	static const auto get_clip = cb->get_clip_rect;
	cb->add_text = [](rvg_t* v, text_st_t* t, text_style_t* s, text_box_rt* b) {
		text_draw draw{std::string(t->text, t->text_len), t->pos, (float)b->rc.z, b->text_align.x, s->color, {}};
		get_clip(v, &draw.clip);
		calls.push_back(std::move(draw));
	};
	const auto draw = [&] {
		cb->clear(vg.get());
		calls.clear();
		vgui_draw(ctx.get(), cb.get(), vg.get());
	};
	vgui_widget_set_size(label, 80, 55); // shorter than the natural column
	vgui_widget_set_text_align(label, 0.25f, 0.75f);
	vgui_widget_set_text_color(label, 0xFF123456u);
	vgui_label_set_text_orientation(label, VGUI_LABEL_TEXT_HORIZONTAL);
	vgui_widget_set_recording_hint(root, 1);
	vgui_widget_set_recording_hint(label, 1); // nested hint does not capture separately
	draw();
	const bool horizontal = calls.size() == 1 && calls[0].text == text;
	draw();
	check(horizontal && calls.empty(), "label orientation: the fixed horizontal label is submitted once and then replayed");
	vgui_label_set_text_orientation(label, VGUI_LABEL_TEXT_VERTICAL);

	const auto matches_column = [&](float ax) {
		float x, y, width, height;
		vgui_widget_get_rect(label, &x, &y, &width, &height);
		const float left = x + 3 + (width - 8 - column_width) * ax;
		const float top = y + 4 + (height - 10 - 6 * line) * 0.75f;
		const int rows[] = {0, 2, 5};
		const glm::ivec4 clip((int)x + 3, (int)y + 4, 72, 45);
		if (calls.size() != 3 || !(top < y)) return false;
		for (size_t i = 0; i < calls.size(); ++i)
		{
			const auto& c = calls[i];
			if (c.text != expected[i] || !near(c.pos.x, left) || !near(c.pos.y, top + rows[i] * line) ||
				!near(c.width, column_width) || !near(c.align_x, 0.5f) || c.color != 0xFF563412u || c.clip != clip)
				return false;
		}
		return true;
	};
	draw();
	check(matches_column(0.25f), "label orientation: switch invalidates the cached ancestor; upright graphemes are centered and clipped");
	vgui_context_set_direction(ctx.get(), VGUI_DIRECTION_RTL);
	draw();
	check(matches_column(0.75f), "label orientation: RTL mirrors column alignment without reversing row order");

	vgui_context_set_string(ctx.get(), "en", "label", "AB");
	vgui_context_set_language(ctx.get(), "en");
	vgui_widget_set_text_key(label, "label");
	draw();
	check(calls.size() == 2 && calls.front().text == "A" && calls.back().text == "B",
		"label orientation: a localized label uses the translated text");
	vgui_context_set_string(ctx.get(), "en", "label", "W");
	draw();
	check(calls.size() == 1 && calls.front().text == "W",
		"label orientation: active translation changes invalidate both layout and the cached recording");
	vgui_widget_set_size(label, 0, 0);
	vgui_widget_set_font_size(label, 24);
	vgui_widget_get_rect(label, nullptr, nullptr, &w, &h);
	check(near(w, vgui_widget_measure_text(label, "W") + 8) && near(h, vgui_widget_get_line_height(label) + 10) && h > line + 10,
		"label orientation: font size and localization update intrinsic geometry");
	calls.clear();
}

// ---------------------------------------------------------------------------
// Core rich-text span primitives: byte-ranged spans -> styled runs, measured
// and laid out without a renderer.  These are headless assertions on the
// measurement/line-height contracts that the draw callback uses.
// ---------------------------------------------------------------------------
static void test_richtext_spans(font_familys_t* familys)
{
	vgui_context* ctx = vgui_create(familys, 16.0f);
	vgui_context_set_size(ctx, 400, 300);
	vgui_widget* label = vgui_widget_add(vgui_root(ctx), VGUI_LABEL, "");
	vgui_widget_set_font_size(label, 16.0f);

	const char* text = "abcXYZ";
	const float base_w = vgui_widget_measure_text(label, text);
	const float base_lh = vgui_widget_get_line_height(label);

	// No spans == plain measurement; empty/NULL spans are equivalent.
	check(near(vgui_widget_measure_text_spans(label, text, nullptr, 0, 0.0f), base_w),
		"richtext: no spans measures like plain text");
	vgui_text_span empty[1] = { { 0, 0, 0xFF112233u, 0.0f, 0 } };
	check(near(vgui_widget_measure_text_spans(label, text, empty, 1, 0.0f), base_w),
		"richtext: zero-length span is ignored");

	// Full-cover single span inherits font size -> same width.
	vgui_text_span full[1] = { { 0, 6, 0xFF112233u, 0.0f, 0 } };
	check(near(vgui_widget_measure_text_spans(label, text, full, 1, 0.0f), base_w),
		"richtext: full span with inherited font keeps width");
	check(near(vgui_widget_get_line_height_spans(label, full, 1, 0.0f), base_lh),
		"richtext: inherited font keeps line height");

	// Larger font in a span -> wider and taller line box.
	vgui_text_span big[1] = { { 0, 3, 0, 32.0f, 0 } };
	check(vgui_widget_measure_text_spans(label, text, big, 1, 0.0f) > base_w,
		"richtext: larger span font widens the run");
	check(vgui_widget_get_line_height_spans(label, big, 1, 0.0f) > base_lh,
		"richtext: line box grows to the tallest run");

	// Splitting into adjacent spans sums to the whole (within rounding).
	vgui_text_span split[2] = {
		{ 0, 3, 0xFF112233u, 0.0f, 0 },
		{ 3, 3, 0xFF445566u, 0.0f, 0 }
	};
	float split_w = vgui_widget_measure_text_spans(label, text, split, 2, 0.0f);
	check(std::fabs(split_w - base_w) < 0.5f,
		"richtext: adjacent spans sum to the plain width");

	// Unsorted spans are sorted; overlaps are resolved by later span, not double counted.
	vgui_text_span unordered[3] = {
		{ 3, 3, 0xFF445566u, 0.0f, 0 },
		{ 0, 3, 0xFF112233u, 0.0f, 0 },
		{ 1, 4, 0xFF778899u, 0.0f, 0 }   // overlaps both, comes last
	};
	float unordered_w = vgui_widget_measure_text_spans(label, text, unordered, 3, 0.0f);
	check(std::fabs(unordered_w - base_w) < 0.5f,
		"richtext: unsorted overlapping spans never double count");

	// UTF-8: a cut inside a 3-byte character is snapped to its boundary and
	// still covers the whole string (no dropped/duplicated bytes).
	const char* u8 = "中文ab";
	const float u8_w = vgui_widget_measure_text(label, u8);
	vgui_text_span u8_spans[2] = {
		{ 0, 4, 0xFF112233u, 0.0f, 0 },   // cuts after first byte of 文 (E6 96 87)
		{ 4, 4, 0xFF445566u, 0.0f, 0 }
	};
	float u8_spans_w = vgui_widget_measure_text_spans(label, u8, u8_spans, 2, 0.0f);
	check(std::fabs(u8_spans_w - u8_w) < 0.5f,
		"richtext: UTF-8 byte cuts snap to character boundaries");

	// Out-of-range and negative spans are clamped / ignored, never crash.
	vgui_text_span odd[3] = {
		{ -4, 2, 0, 0.0f, 0 },    // partially before start
		{ 5, 100, 0, 0.0f, 0 },   // runs past end
		{ 2, -1, 0, 0.0f, 0 }     // negative length
	};
	float odd_w = vgui_widget_measure_text_spans(label, text, odd, 3, 0.0f);
	check(odd_w > 0.0f && odd_w < base_w * 2.0f,
		"richtext: out-of-range spans are clamped");

	// Decoration bits are accepted and do not affect measurement.
	vgui_text_span decor[1] = { { 1, 4, 0xFF112233u, 0.0f,
		VGUI_TEXT_DECOR_UNDERLINE | VGUI_TEXT_DECOR_STRIKETHROUGH } };
	check(std::fabs(vgui_widget_measure_text_spans(label, text, decor, 1, 0.0f) - base_w) < 0.5f,
		"richtext: decoration bits do not change metrics");

	// Draw callback path with a null renderer must be a safe no-op.
	vgui_custom_draw_text_spans(label, nullptr, nullptr, text, full, 1,
		0.0f, 0.0f, 100.0f, 20.0f, 0xFFFFFFFFu, 0.0f, 0.5f, 0.0f);
	check(true, "richtext: draw with null renderer is a safe no-op");

	check((VGUI_TEXT_DECOR_UNDERLINE & VGUI_TEXT_DECOR_STRIKETHROUGH) == 0,
		"richtext: decoration bits are distinct");

	vgui_destroy(ctx);
}

// ---------------------------------------------------------------------------
// File dialogs: the platform bridge is provider based, so a fake provider can
// exercise the whole path (request -> result -> update dispatch) headless.
// ---------------------------------------------------------------------------

struct file_dialog_probe
{
	int shows = 0;
	vgui_file_dialog_kind kind = VGUI_FILE_DIALOG_OPEN;
	std::string title;
	int filter_count = -1;
	std::string first_filter;
	std::string first_pattern;
	std::string default_location;
	int allow_many = -1;
	vgui_file_dialog_fn fn = nullptr;
	void* user = nullptr;
};

static int fake_dialog_provider(void* provider_user, vgui_file_dialog_kind kind,
	const vgui_file_dialog_desc* desc, vgui_file_dialog_fn fn, void* user)
{
	file_dialog_probe* probe = (file_dialog_probe*)provider_user;
	probe->shows++;
	probe->kind = kind;
	probe->title = (desc && desc->title) ? desc->title : "";
	probe->default_location =
		(desc && desc->default_location) ? desc->default_location : "";
	probe->filter_count = desc ? desc->filter_count : -1;
	probe->allow_many = desc ? desc->allow_many : -1;
	probe->first_filter = (desc && desc->filters && desc->filter_count > 0 &&
		desc->filters[0].name) ? desc->filters[0].name : "";
	probe->first_pattern = (desc && desc->filters && desc->filter_count > 0 &&
		desc->filters[0].pattern) ? desc->filters[0].pattern : "";
	probe->fn = fn;
	probe->user = user;
	return 1;	// accepted; the result is posted later, like a real platform
}

struct file_dialog_log
{
	int calls = 0;
	vgui_file_dialog_kind kind = VGUI_FILE_DIALOG_OPEN;
	std::vector<std::string> paths;
	std::string error;
	int filter_index = -1;
};

static void on_file_dialog(void* user, vgui_file_dialog_kind kind,
	const char* const* paths, int count, const char* error)
{
	file_dialog_log* log = (file_dialog_log*)user;
	log->calls++;
	log->kind = kind;
	log->paths.clear();
	for (int i = 0; i < count; ++i)
		if (paths && paths[i]) log->paths.push_back(paths[i]);
	log->error = error ? error : "";
	log->filter_index = vgui_file_dialog_filter_index();
}

static void test_file_dialog(vgui_context* ctx)
{
	/* Test the native installer when linked and the same fake async provider
	 * in both configurations. Restore the original provider afterwards. */
#ifndef VGUI_CORE_ONLY
	vgui_sdl3_install_file_dialog_provider();
#endif
	void* saved_user = nullptr;
	vgui_file_dialog_provider_fn saved = vgui_file_dialog_get_provider(&saved_user);
#ifdef VGUI_CORE_ONLY
	check(saved == nullptr, "file dialog: core-only starts without a native provider");
#else
	check(saved != nullptr, "file dialog: backend installs a provider");
#endif

	file_dialog_probe probe;
	vgui_file_dialog_set_provider(fake_dialog_provider, &probe);
	check(vgui_file_dialog_available() == 1, "file dialog: available with a provider");

	vgui_file_dialog_desc desc;
	vgui_file_dialog_desc_init(&desc);
	check(desc.title == nullptr && desc.default_location == nullptr &&
		desc.filters == nullptr && desc.filter_count == 0 && desc.allow_many == 0,
		"file dialog: desc_init clears the descriptor");

	vgui_file_filter filters[2] = {
		{ "Scene JSON", "*.json" },
		{ "Scene CBOR", "*.cbor" }
	};
	desc.title = "Export scene";
	desc.default_location = "E:/work";
	desc.default_name = "scene.json";
	desc.accept_label = "Export";
	desc.filters = filters;
	desc.filter_count = 2;
	desc.allow_many = 1;

	file_dialog_log log;
	check(vgui_file_dialog_save(&desc, on_file_dialog, &log) == 1,
		"file dialog: save request accepted");
	check(probe.shows == 1 && probe.kind == VGUI_FILE_DIALOG_SAVE,
		"file dialog: provider sees the kind");
	check(probe.title == "Export scene" && probe.filter_count == 2 &&
		probe.first_filter == "Scene JSON" && probe.first_pattern == "*.json",
		"file dialog: descriptor reaches the provider");
	check(probe.fn == on_file_dialog && probe.user == &log,
		"file dialog: callback is forwarded to the provider");
	check(log.calls == 0, "file dialog: callback waits for a result");

	const char* picked[2] = { "E:/work/scene.json", nullptr };
	// The same pathname can be returned for either selected format. Its
	// suffix is deliberately different from the selected CBOR filter.
	std::thread([&] {
		vgui_file_dialog_post_result_with_filter(VGUI_FILE_DIALOG_SAVE, probe.fn, probe.user, picked, 1, nullptr, 1);
	}).join();
	check(vgui_file_dialog_pending() == 1 && vgui_file_dialog_filter_index() == -1,
		"file dialog: worker queues a filter without exposing it outside the callback");
	check(log.calls == 0, "file dialog: result is not delivered inline");
	vgui_update(ctx, 1.0f / 60.0f);
	check(log.calls == 1 && log.paths.size() == 1 &&
		log.paths[0] == "E:/work/scene.json" && log.error.empty() && log.filter_index == 1,
		"file dialog: C callback reports CBOR despite the JSON suffix");
	check(vgui_file_dialog_pending() == 0 && vgui_file_dialog_filter_index() == -1,
		"file dialog: queue drains and callback filter is cleared");

	vgui::file_dialog_options options;
	options.filters = {{"Scene JSON", "*.json"}, {"Scene CBOR", "*.cbor"}};
	std::vector<vgui::file_dialog_result> results;
	for (int selection : {0, 1, -1})
	{
		check(vgui::save_file(options, [&](const vgui::file_dialog_result& result) { results.push_back(result); }),
			"file dialog: C++ save request accepted");
		if (selection < 0)
			vgui_file_dialog_post_result(VGUI_FILE_DIALOG_SAVE, probe.fn, probe.user, picked, 1, nullptr);
		else
			vgui_file_dialog_post_result_with_filter(VGUI_FILE_DIALOG_SAVE, probe.fn, probe.user, picked, 1, nullptr, selection);
	}
	vgui_update(ctx, 1.0f / 60.0f);
	check(results.size() == 3 && results[0].ok() && results[0].filter_index == 0 &&
		results[1].ok() && results[1].filter_index == 1 && results[1].path() == results[0].path() &&
		results[2].ok() && results[2].filter_index == -1,
		"file dialog: queued C++ results preserve both indices and the legacy unknown value");

	log = file_dialog_log{};
	check(vgui_file_dialog_open(nullptr, on_file_dialog, &log) == 1,
		"file dialog: null descriptor uses defaults");
	check(probe.kind == VGUI_FILE_DIALOG_OPEN && probe.filter_count == 0 &&
		probe.title.empty(), "file dialog: defaults have no filters");
	vgui_file_dialog_post_result_with_filter(VGUI_FILE_DIALOG_OPEN, probe.fn, probe.user, nullptr, 0, nullptr, 1);
	vgui_update(ctx, 1.0f / 60.0f);
	check(log.calls == 1 && log.paths.empty() && log.error.empty() && log.filter_index == -1,
		"file dialog: cancel reported as empty, without a filter or error");

	log = file_dialog_log{};
	check(vgui_file_dialog_open(nullptr, on_file_dialog, &log) == 1,
		"file dialog: open request accepted before reporting an error");
	vgui_file_dialog_post_result_with_filter(VGUI_FILE_DIALOG_OPEN, probe.fn, probe.user, nullptr, 0, "boom", 1);
	vgui_update(ctx, 1.0f / 60.0f);
	check(log.calls == 1 && log.error == "boom" && log.paths.empty() && log.filter_index == -1,
		"file dialog: errors are forwarded without a filter");
	log = file_dialog_log{};
	check(vgui_file_dialog_select_folder(nullptr, on_file_dialog, &log) == 1,
		"file dialog: folder request accepted");
	const char* folder[] = { "E:/work", nullptr };
	vgui_file_dialog_post_result_with_filter(VGUI_FILE_DIALOG_FOLDER, probe.fn, probe.user, folder, 1, nullptr, 1);
	vgui_update(ctx, 1.0f / 60.0f);
	check(log.calls == 1 && log.paths.size() == 1 && log.filter_index == -1,
		"file dialog: folder selection never reports a file filter");

	/* Invalid requests never reach the provider and never call back. */
	int shows_before = probe.shows;
	log = file_dialog_log{};
	check(vgui_file_dialog_show(VGUI_FILE_DIALOG_OPEN, &desc, nullptr, nullptr) == 0,
		"file dialog: null callback rejected");
	check(vgui_file_dialog_show((vgui_file_dialog_kind)99, &desc, on_file_dialog, &log) == 0,
		"file dialog: unknown kind rejected");
	check(probe.shows == shows_before,
		"file dialog: rejected requests never reach the provider");

	vgui_file_dialog_set_provider(nullptr, nullptr);
	check(vgui_file_dialog_available() == 0, "file dialog: provider can be removed");
	check(vgui_file_dialog_open(&desc, on_file_dialog, &log) == 0,
		"file dialog: no provider fails");
	vgui_update(ctx, 1.0f / 60.0f);
	check(log.calls == 0, "file dialog: failed request never calls back");

	vgui_file_dialog_set_provider(saved, saved_user);
	void* restored_user = nullptr;
	check(vgui_file_dialog_get_provider(&restored_user) == saved && restored_user == saved_user &&
		vgui_file_dialog_available() == (saved != nullptr), "file dialog: original provider state restored");
}

static void test_recent_dirs(vgui_context* ctx)
{
	/* Isolate the process-wide MRU: disable auto-record so this test's own
	 * dialog probes do not pollute the assertions, then clear. */
	vgui_recent_dirs_set_enabled(0);
	vgui_recent_dirs_clear();
	check(vgui_recent_dirs_enabled() == 0, "recent dirs: toggle off");
	check(vgui_recent_dirs_count() == 0, "recent dirs: clear empties the list");
	check(vgui_recent_dirs_at(0) == nullptr && vgui_recent_dirs_at(-1) == nullptr,
		"recent dirs: out-of-range index returns null");

	/* add() records a folder verbatim (trim trailing separators), dedupes and
	 * moves repeated entries to the front. */
	vgui_recent_dirs_add("E:/proj/alpha");
	vgui_recent_dirs_add("E:/proj/beta/");
	check(vgui_recent_dirs_count() == 2, "recent dirs: add two folders");
	check(std::string(vgui_recent_dirs_at(0)) == "E:/proj/beta" &&
		std::string(vgui_recent_dirs_at(1)) == "E:/proj/alpha",
		"recent dirs: most recent first, trailing slash trimmed");
	vgui_recent_dirs_add("E:/proj/alpha");
	check(vgui_recent_dirs_count() == 2 &&
		std::string(vgui_recent_dirs_at(0)) == "E:/proj/alpha",
		"recent dirs: re-add dedupes and promotes to front");
	vgui_recent_dirs_add("bare-filename.png");
	vgui_recent_dirs_add("C:/");
	check(vgui_recent_dirs_count() == 2,
		"recent dirs: bare filename and drive root are rejected");

	/* Capped at 12 entries. */
	for (int i = 0; i < 20; ++i)
	{
		char buf[64];
		std::snprintf(buf, sizeof(buf), "F:/dir/%02d", i);
		vgui_recent_dirs_add(buf);
	}
	check(vgui_recent_dirs_count() == 12, "recent dirs: LRU capped at 12");
	check(std::string(vgui_recent_dirs_at(0)) == "F:/dir/19" &&
		std::string(vgui_recent_dirs_at(11)) == "F:/dir/08",
		"recent dirs: oldest entries evicted");

	/* JSON round trip preserves order and content. */
	const int needed = vgui_recent_dirs_to_json(nullptr, 0);
	std::vector<char> json((std::size_t)needed);
	check(vgui_recent_dirs_to_json(json.data(), needed) == needed &&
		json[needed - 1] == '\0', "recent dirs: to_json size query and NUL");
	const std::string json_text(json.data());
	check(json_text.find("\"version\":1") != std::string::npos &&
		json_text.find("F:/dir/19") != std::string::npos,
		"recent dirs: JSON carries version and folders");
	vgui_recent_dirs_clear();
	check(vgui_recent_dirs_from_json(json_text.c_str()) == 12 &&
		std::string(vgui_recent_dirs_at(0)) == "F:/dir/19",
		"recent dirs: from_json restores order");
	check(vgui_recent_dirs_from_json("{\"version\":9,\"dirs\":[]}") == -1 &&
		vgui_recent_dirs_count() == 12, "recent dirs: version mismatch rejected atomically");
	check(vgui_recent_dirs_from_json("not json") == -1 &&
		vgui_recent_dirs_count() == 12, "recent dirs: malformed JSON rejected atomically");
	check(vgui_recent_dirs_from_json("{\"version\":1,\"dirs\":[\"E:/a\",5]}") == -1,
		"recent dirs: non-string folder rejected");

	/* File persistence round trip via a temp file. */
	const char* tmp = "vgui_recent_dirs_test.json";
	check(vgui_recent_dirs_save_file(tmp) == 1, "recent dirs: save_file writes snapshot");
	vgui_recent_dirs_clear();
	check(vgui_recent_dirs_load_file(tmp) == 12 &&
		std::string(vgui_recent_dirs_at(0)) == "F:/dir/19",
		"recent dirs: load_file restores snapshot");
	check(vgui_recent_dirs_load_file("vgui_no_such_recent_dirs_file.json") == -1,
		"recent dirs: load_file fails cleanly for a missing file");
	std::remove(tmp);

	/* Dialog injection: with auto-record off and a seeded MRU, a dialog with
	 * no explicit location starts from the newest folder; an explicit location
	 * always wins; disabling the feature removes injection. */
	void* saved_user = nullptr;
	vgui_file_dialog_provider_fn saved =
		vgui_file_dialog_get_provider(&saved_user);
	file_dialog_probe probe;
	vgui_file_dialog_set_provider(fake_dialog_provider, &probe);
	file_dialog_log log;

	vgui_recent_dirs_clear();
	vgui_recent_dirs_add("G:/seed/folder");
	vgui_recent_dirs_set_enabled(1);
	check(vgui_file_dialog_open(nullptr, on_file_dialog, &log) == 1 &&
		probe.default_location == "G:/seed/folder/" &&
		std::string_view(vgui_recent_dirs_at(0)) == "G:/seed/folder",
		"recent dirs: inject a folder-only location without altering the stored MRU");

	vgui_file_dialog_desc desc;
	vgui_file_dialog_desc_init(&desc);
	desc.default_location = "H:/explicit/path";
	check(vgui_file_dialog_open(&desc, on_file_dialog, &log) == 1 &&
		probe.default_location == "H:/explicit/path",
		"recent dirs: explicit default_location wins over MRU");

	vgui_recent_dirs_set_enabled(0);
	check(vgui_file_dialog_open(nullptr, on_file_dialog, &log) == 1 &&
		probe.default_location.empty(),
		"recent dirs: disabled feature injects nothing");

	/* Automatic record from a successful result: OPEN records the parent,
	 * FOLDER records the chosen directory itself.  Cancelled / failed results
	 * record nothing. */
	vgui_recent_dirs_clear();
	vgui_recent_dirs_set_enabled(1);
	const char* picked[2] = { "I:/images/photo.png", nullptr };
	vgui_file_dialog_post_result(VGUI_FILE_DIALOG_OPEN, probe.fn, probe.user,
		picked, 1, nullptr);
	vgui_update(ctx, 1.0f / 60.0f);
	check(vgui_recent_dirs_count() == 1 &&
		std::string(vgui_recent_dirs_at(0)) == "I:/images",
		"recent dirs: OPEN selection records the parent folder");

	const char* folder_picked[2] = { "J:/projects/level", nullptr };
	vgui_file_dialog_post_result(VGUI_FILE_DIALOG_FOLDER, probe.fn, probe.user,
		folder_picked, 1, nullptr);
	vgui_update(ctx, 1.0f / 60.0f);
	check(vgui_recent_dirs_count() == 2 &&
		std::string(vgui_recent_dirs_at(0)) == "J:/projects/level",
		"recent dirs: FOLDER selection records the folder itself");

	const int before = vgui_recent_dirs_count();
	vgui_file_dialog_post_result(VGUI_FILE_DIALOG_OPEN, probe.fn, probe.user,
		nullptr, 0, nullptr);
	vgui_file_dialog_post_result(VGUI_FILE_DIALOG_OPEN, probe.fn, probe.user,
		picked, 1, "boom");
	vgui_update(ctx, 1.0f / 60.0f);
	check(vgui_recent_dirs_count() == before,
		"recent dirs: cancelled and failed results record nothing");

	vgui_file_dialog_set_provider(saved, saved_user);
	vgui_recent_dirs_clear();
	vgui_recent_dirs_set_enabled(1);
}

// Two vgui_context instances can each own a Dock.  This locks down the
// ownership boundaries documented in docs/dock_multiwindow_assessment.md:
// item ids are local to each dock and pages cannot cross contexts.
static void test_dock_multi_context(font_familys_t* familys)
{
	vgui_context* a = vgui_create(familys, 16.0f);
	vgui_context* b = vgui_create(familys, 16.0f);
	vgui_context_set_size(a, 900, 700);
	vgui_context_set_size(b, 900, 700);
	vgui_widget_set_layout(vgui_root(a), VGUI_LAYOUT_ABSOLUTE);
	vgui_widget_set_layout(vgui_root(b), VGUI_LAYOUT_ABSOLUTE);

	vgui_widget* da = vgui_widget_add(vgui_root(a), VGUI_DOCK, nullptr);
	vgui_widget* db = vgui_widget_add(vgui_root(b), VGUI_DOCK, nullptr);
	vgui_widget_set_pos(da, 0, 0); vgui_widget_set_size(da, 900, 700);
	vgui_widget_set_pos(db, 0, 0); vgui_widget_set_size(db, 900, 700);

	vgui_dock_panel_desc d;
	vgui_dock_panel_desc_default(&d);
	d.id = "pa"; d.title = "PA"; d.panel = vgui_widget_add(vgui_root(a), VGUI_PANEL, nullptr);
	vgui_item_id ia = vgui_dock_add(da, &d);
	vgui_dock_panel_desc_default(&d);
	d.id = "pb"; d.title = "PB"; d.panel = vgui_widget_add(vgui_root(b), VGUI_PANEL, nullptr);
	vgui_item_id ib = vgui_dock_add(db, &d);

	check(ia != 0 && ib != 0, "dock: two contexts each own a dock");
	check(ia == ib, "dock: item ids are local to their dock");
	const char* alias = vgui_dock_get_title(db, ia);
	check(alias && std::strcmp(alias, "PB") == 0,
		"dock: local ids collide across docks (never pass them between windows)");

	vgui_dock_panel_desc_default(&d);
	d.id = "cross"; d.title = "CROSS";
	d.panel = vgui_widget_add(vgui_root(b), VGUI_PANEL, nullptr);
	check(vgui_dock_add(da, &d) == 0, "dock: refuses a page from another context");

	vgui_dock_float(da, ia, 5000, 5000, 400, 300);
	float fx = 0, fy = 0, fw = 0, fh = 0;
	vgui_dock_get_floating_rect(da, ia, &fx, &fy, &fw, &fh);
	check(fx >= 0 && fy >= 0 && fx + fw <= 900.5f && fy + fh <= 700.5f,
		"dock: floating frames stay inside the dock rectangle");

	vgui_widget* detached = vgui_dock_detach(da, ia);
	vgui_dock_panel_desc_default(&d);
	d.id = "moved"; d.title = "MOVED"; d.panel = detached;
	check(vgui_dock_add(db, &d) == 0, "dock: detached page still belongs to its context");
	check(vgui_dock_get_count(db) == 1, "dock: context B is unaffected by context A");

	vgui_destroy(a);
	vgui_destroy(b);
}

int main()
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	auto* font_cache = new_font_cache();
	const char* fixture = VGUI_SOURCE_DIR "/sample/res/fonts/DejaVuSans.ttf";
	if (!load_font_from_path(font_cache, fixture, "VguiModelTest"))
	{
		fprintf(stderr, "Cannot load model test font: %s\n", fixture);
		free_font_cache(font_cache);
		return 1;
	}
	font_familys_t* familys = new_font_family(font_cache, "VguiModelTest", nullptr);
	vgui_context* ui = vgui_create(familys, 16.0f);
	vgui_context_set_size(ui, 900, 700);
	vgui_widget_set_layout(vgui_root(ui), VGUI_LAYOUT_ABSOLUTE);

	check(std::string(vgui_version()) == "0.3.0", "version is 0.3.0");

	// Fixed geometry makes mouse hit tests independent of font metrics.
	vgui_style style;
	vgui_style_default(&style);
	style.list.row_height = 24.0f;
	style.tree.row_height = 24.0f;
	style.menu.item_height = 26.0f;
	style.menu.separator_height = 10.0f;
	vgui_context_set_style(ui, &style);

	test_list(ui, style);
	test_tree(ui, style);
	test_tree_horizontal_scroll(ui, style);
	test_scroll_frame(familys, style);
	test_menu(ui, style);
	test_menubar(ui, style);
	test_key_handlers(ui);
	test_texture_image(ui);
	test_wrap(ui);
	test_radio_groups(ui);
	test_splitter(ui);
	test_scroll_listener(ui);
	test_tabview(ui);
	test_list_virtual(ui);
	test_tree_virtual(ui, style);
	test_tree_virtual_edges(ui, style);
	test_list_row_extensions(ui, style);
	test_tree_row_extensions(ui, style);
	test_drag_drop(ui, style);
	test_drag_drop_nested(ui, style);
	test_tooltip(ui, style);
	test_modal(ui);
	test_dialog(ui);
	test_toast(ui, style);
	test_dock(ui, style);
	test_dock_collapsed_rail(familys, style);
	test_dock_bottom_roundtrip(ui, style);
	test_dock_float_square(ui, style);
	test_dock_document_tabs(ui, style);
	test_dock_multi_context(familys);
	test_i18n_rtl(ui);
	test_text_shaping_word_wrap(familys);
	test_shaped_caret_metrics(familys);
	test_mixed_selection_span(familys);
	test_rtl_edit_caret_map(familys);
	test_tree_filter_and_focus(ui, style);
	test_popup(ui);
	test_multi_click(ui, style);
	test_accessibility_e05(ui);
	test_ui_scale(ui);
	test_absolute_anchors(familys);
	test_focus_navigate(ui, familys);
	test_binding(familys);
	test_binding_collection(familys);
	test_binding_expr(familys);
	test_binding_slider_range(familys);
	test_zero_width_text(familys);
	test_label_orientation(familys);
	test_richtext_spans(familys);
	test_file_dialog(ui);
	test_recent_dirs(ui);

	vgui_destroy(ui);
	delete_font_family(familys);
	free_font_cache(font_cache);

	printf("\n%d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
