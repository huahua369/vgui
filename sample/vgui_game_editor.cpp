// sample/vgui_game_editor.cpp: 游戏编辑器 dogfood 示例
//
// 用 vgui_editor_kit 搭一个持续 dogfood 的场景编辑器。当前覆盖：
//   * editor_shell：Dock、菜单/快捷键、工具栏/状态栏、场景搜索与布局 API
//   * M3 Outliner：类型图标、可见/锁定按钮、行内重命名、拖放重排/改父子、
//     过滤高亮、多选同步、右键菜单
//   * M4 Assets：目录导航、防抖搜索/类型过滤、异步缩略图/LRU/磁盘缓存、
//     视口/树/属性栏落点、OS 文件导入与资产操作
//   * M5 Viewport V01-V09：FBO resize、相机导航、点击/框选、网格/吸附、
//     平移/旋转/缩放 Gizmo、资产落点预览、HDR/MSAA/深度预览
//   * M6/M7 页签：Canvas、Table、Timeline、NodeGraph、CodeEditor、Console 与命令栈
//   * E01：启动时同步 ui_scale，所有面板遵守逻辑单位
//   * S08：File New/Open/Save/Save As/Exit 操作真实场景 JSON 文档
//
// 常用操作：MMB 平移 / RMB 轨道旋转 / 滚轮缩放 / F 取景；左键点选或框选；
// W/E/R 切换 Gizmo；F2 重命名，Delete 删除，Ctrl+D 复制；Esc 取消手势；
// Ctrl+N/O/S/Shift+S 新建/打开/保存/另存为。资产库和命令历史仍在内存中。
//
// 窗口与事件由 SDL3 后端(include/vgui/backend/vgui_sdl3.h)提供。

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "pch.h"		// glm 等基础类型(ovg_c.h 依赖)
#include <vgui/backend/vgui_sdl3.h>	// app_mgr / gui_viewport / draw_datas_cx
#include <vgui/backend/vgui_multiwindow.h>	// 多窗口帧循环（每窗口独立 rvg / 一帧一次提交）
#include <vgui/backend/vgui_dock_windows.h>	// 面板拖出/合并引擎（Dock B 第一步）
#include <vgui/backend/vgui_crosswindow_dock.h>	// 跨窗口 drop 命中（Dock C / 宿主接线范例）
#include <vgui/vgui.h>
#include <vgui/editor/vgui_editor_kit.h>
#include "ovg_main.h"
#include "phase0_renderer.h"
#include "editor_transform.h"

using namespace vgui_editor_kit;

//---------------------------------------------------------------------------
// 玩具场景模型:宿主拥有数据,kit 只见稳定 id
//---------------------------------------------------------------------------

struct scene_object
{
	object_id id = invalid_object;
	std::string name;
	object_id parent = invalid_object;
	std::vector<object_id> children;
	bool visible = true;
	bool locked = false;
	/* V05/V07: world transform used by the viewport demo (gizmo + renderer). */
	camera_vec3 position{};
	glm::quat rotation{ 1.0f, 0.0f, 0.0f, 0.0f };
	camera_vec3 scale{ 1.0f, 1.0f, 1.0f };
	/* V06: viewport-dropped objects (and the demo cube) are drawn/pickable. */
	bool renderable = false;
	/* 属性面板演示值(P08 多选编辑的批量目标)。 */
	std::map<std::string, std::string> props;
};

struct game_scene
{
	std::map<object_id, scene_object> objects;
	std::vector<object_id> roots;
	object_id next_id = 1;

	object_id add(const char* name, object_id parent)
	{
		scene_object o;
		o.id = next_id++;
		o.name = name;
		if (parent == invalid_object)
			roots.push_back(o.id);
		else
		{
			o.parent = parent;
			objects[parent].children.push_back(o.id);
		}
		objects[o.id] = o;
		return o.id;
	}

	object_id parent_of(object_id id) const
	{
		auto it = objects.find(id);
		return it == objects.end() ? invalid_object : it->second.parent;
	}

	void set_parent(object_id id, object_id parent)
	{
		auto it = objects.find(id);
		if (it == objects.end())
			return;
		if (it->second.parent == parent)
			return;
		if (it->second.parent == invalid_object)
		{
			auto r = std::find(roots.begin(), roots.end(), id);
			if (r != roots.end())
				roots.erase(r);
		}
		else
		{
			auto& siblings = objects[it->second.parent].children;
			auto s = std::find(siblings.begin(), siblings.end(), id);
			if (s != siblings.end())
				siblings.erase(s);
		}
		it->second.parent = parent;
		if (parent == invalid_object)
		{
			if (std::find(roots.begin(), roots.end(), id) == roots.end())
				roots.push_back(id);
		}
		else
			objects[parent].children.push_back(id);
	}

	void place(object_id id, object_id parent, std::size_t index)
	{
		set_parent(id, parent);
		std::vector<object_id>& siblings = parent == invalid_object
			? roots : objects[parent].children;
		auto it = std::find(siblings.begin(), siblings.end(), id);
		if (it != siblings.end())
			siblings.erase(it);
		index = std::min(index, siblings.size());
		siblings.insert(siblings.begin() + (std::ptrdiff_t)index, id);
	}

	bool is_ancestor(object_id ancestor, object_id node) const
	{
		object_id walk = node;
		while (walk != invalid_object)
		{
			if (walk == ancestor)
				return true;
			walk = parent_of(walk);
		}
		return false;
	}

	object_id duplicate(object_id src, object_id parent)
	{
		const scene_object& o = objects[src];
		const std::string name = o.name + " copy";
		const object_id copy = add(name.c_str(), parent);
		objects[copy].visible = o.visible;
		objects[copy].locked = o.locked;
		objects[copy].position = o.position;
		objects[copy].rotation = o.rotation;
		objects[copy].scale = o.scale;
		objects[copy].renderable = o.renderable;
		for (object_id c : o.children)
			duplicate(c, copy);
		return copy;
	}
};

//---------------------------------------------------------------------------
// 编辑器状态
//---------------------------------------------------------------------------

static bool load_demo_thumbnail(const thumbnail_cache::request& req,
	thumbnail_cache::image* out);
static bool read_demo_thumbnail_disk(const thumbnail_cache::request& req,
	thumbnail_cache::image* out);
static bool write_demo_thumbnail_disk(const thumbnail_cache::request& req,
	const thumbnail_cache::image& img);

/* V09: borrows a phase0 attachment as a vgui native texture.  The UI texture is
 * only updated when the GPU handle or the attachment size changes, so a
 * stable frame does not dirty the UI layout. */
struct native_view_texture
{
	vgui_texture* texture = nullptr;
	SDL_GPUTexture* source = nullptr;
	int width = 0;
	int height = 0;

	/* Drops the vgui texture registered against the current 2D context.  The
	 * context is rebuilt whenever the MSAA sample count changes, and its texture
	 * table goes with it, so the host lets go of these handles first and sync()
	 * re-registers them on the next frame. */
	void release()
	{
		if (texture)
		{
			vgui_texture_destroy(texture);
			texture = nullptr;
		}
		source = nullptr;
		width = 0;
		height = 0;
	}

	bool sync(vgui_context* ui, vgpu_ctx_t* gpu_ctx, viewport_view& surface,
		SDL_GPUTexture* next_source, int next_width, int next_height)
	{
		if (!ui || !gpu_ctx || !next_source || next_width <= 0 ||
			next_height <= 0)
			return false;
		if (texture && source == next_source && width == next_width &&
			height == next_height)
			return false;

		if (!texture)
		{
			texture = vgui_sdl3_texture_create_native(ui, gpu_ctx,
				next_source, next_width, next_height,
				VGUI_TEXTURE_FORMAT_RGBA8);
			if (!texture)
				return false;
			surface.set_texture(texture);
		}
		else if (!vgui_sdl3_texture_update_native(texture, gpu_ctx,
			next_source, next_width, next_height, VGUI_TEXTURE_FORMAT_RGBA8))
		{
			return false;
		}

		source = next_source;
		width = next_width;
		height = next_height;
		return true;
	}
};

/* 多窗口（docs/dock_multiwindow_assessment.md 目标 A）：副窗口是一个独立的
 * OS 窗口 + 独立 vgui_context + 独立 rvg 画布，里面挂一棵自己的 Dock。它显示
 * 预览相机（game view）的实时图像和一行统计。
 *
 * 与主窗口共享的只有 GPU 纹理句柄本身：预览相机的颜色附件按 vgui_context 注册
 * 一份原生纹理，所以 MSAA 重建 vgpu 上下文后必须先 release_texture()，等重建
 * 完成再按新句柄 create 一遍。 */
struct gameview_window
{
	os_window* window = nullptr;
	vgui_context* ui = nullptr;
	/* 副窗口自己的 Dock，仅用于自检/诊断计数。 */
	vgui_widget* dock = nullptr;
	/* 预览图像：VGUI_CUSTOM 自绘，直接用 vgui_custom_draw_texture()。
	 * 没有它就不存在「纹理没绑定成功」这种中间态。 */
	vgui_widget* surface = nullptr;
	vgui_widget* line1 = nullptr;
	vgui_widget* line2 = nullptr;
	vgui_texture* texture = nullptr;
	SDL_GPUTexture* source = nullptr;
	int width = 0;
	int height = 0;
	std::string stats1;
	std::string stats2;

	void release_texture()
	{
		if (texture)
		{
			vgui_texture_destroy(texture);
			texture = nullptr;
		}
		source = nullptr;
		width = 0;
		height = 0;
	}

	/* Mirrors a phase0 attachment into this window's context.  Returns true
	 * when the texture was (re)created or rebound. */
	bool sync_texture(vgui_context* owner, vgpu_ctx_t* gpu_ctx,
		SDL_GPUTexture* next_source, int next_width, int next_height)
	{
		if (!owner || !gpu_ctx || !next_source || next_width <= 0 ||
			next_height <= 0)
			return false;
		if (texture && source == next_source && width == next_width &&
			height == next_height)
			return false;

		if (!texture)
		{
			texture = vgui_sdl3_texture_create_native(owner, gpu_ctx,
				next_source, next_width, next_height,
				VGUI_TEXTURE_FORMAT_RGBA8);
			if (!texture)
				return false;
		}
		else if (!vgui_sdl3_texture_update_native(texture, gpu_ctx,
			next_source, next_width, next_height,
			VGUI_TEXTURE_FORMAT_RGBA8))
		{
			return false;
		}

		source = next_source;
		width = next_width;
		height = next_height;
		return true;
	}

	void set_stats(const std::string& a, const std::string& b)
	{
		if (a != stats1)
		{
			stats1 = a;
			if (line1)
				vgui_widget_set_text(line1, stats1.c_str());
		}
		if (b != stats2)
		{
			stats2 = b;
			if (line2)
				vgui_widget_set_text(line2, stats2.c_str());
		}
	}
};

/* 游戏视图面板拖出后，浮动窗口/主 Dock 里的页面由 dock_floater_host 的
 * 钩子构建（见 main() 里的 hooks 接线）；真实 3D 预览在面板所在的那个
 * vgui_context 里重建。 */

struct editor_state
{
	game_scene scene;
	editor_context* context = nullptr;
	editor_shell* shell = nullptr;
	vgui_context* ui = nullptr;
	/* A02 资产目录由宿主提供,浏览器只按 path id 取快照。 */
	std::map<std::string, asset_browser::asset_directory> asset_directories;
	/* A04 资产索引:按名称解析属性引用/拖放载荷,目录与预览共用。 */
	std::map<std::string, asset_info> assets;
	vgui_item_id next_asset = 100;
	/* Browse 菜单项 → 资产名(菜单回调只带 item id)。 */
	std::map<vgui_item_id, std::string> browse_assets;
	/* T01: stable object ids backing the TABLE tab rows. */
	std::vector<object_id> table_rows;
	/* E02: row icons are created once and shared by the virtual outliner
	 * source; the tree never owns per-row icon copies in this mode. */
	vgui_texture* outliner_icon_scene = nullptr;
	vgui_texture* outliner_icon_group = nullptr;
	vgui_texture* outliner_icon_object = nullptr;
	object_id outliner_scene_root = invalid_object;
	/* V01/V09: 共享 3D 渲染器、每个相机视口独立的 view 与 UI 原生纹理。 */
	phase0_renderer* renderer = nullptr;
	phase0_view* main_view = nullptr;
	phase0_view* preview_view = nullptr;
	/* 多窗口：副窗口 GAME VIEW 的专属离屏视图（窗口关闭时销毁）。 */
	phase0_view* gameview_view = nullptr;
	native_view_texture viewport_texture;
	native_view_texture preview_texture;
	native_view_texture depth_texture;
	/* 面板拖出/合并：游戏视图默认合并在主窗口的 Dock 内；把它拖出主窗口会
	 * 生成无边框浮动窗口渲染它，拖回主窗口（或关掉浮动窗口）自动合并回主
	 * 窗口的 Dock。window/ui 为空表示当前合并在主窗口内。
	 * 引擎由后端组件 dock_floater_host 承载（Dock B 第一步，见
	 * docs/dock_multiwindow_assessment.md §12），宿主只提供生命周期钩子。 */
	gameview_window gameview;
	/* gameview 在主窗口 Dock 中的面板 id（由 vgui_dock_add 返回）。 */
	vgui_item_id gameview_panel = 0;
	/* 面板拖出/合并引擎（tear-off 入队、浮动窗口生命周期、合并回收）。 */
	dock_floater_host floater;
	/* 跨窗口 drop 命中组件（Dock C）。默认只注册主 Dock，行为安全退化为
	 * B 的“拖回即合并”；VGUI_XDOCK_AUX=1 时额外创建下面这个带 Dock 的
	 * 副窗口并注册为 target，跨窗口迁移 / 一次连续拖放即可真实触发。 */
	std::unique_ptr<crosswindow_dock_host> xdock;
	/* 可选的第二个常驻 Dock 窗口（跨窗口停靠演示目标）。窗口归 app_mgr，
	 * context 归 viewport；关闭副窗口前先把 GAME VIEW 搬回主 Dock，避免
	 * 页面随副 context 一起销毁。 */
	os_window* aux_window = nullptr;
	vgui_context* aux_ui = nullptr;
	vgui_widget* aux_dock = nullptr;
	/* 主机/后端句柄缓存（main() 启动时填充，供 tear_off 回调与浮动窗口工厂
	 * 使用）。 */
	app_mgr* wg = nullptr;
	multiwindow_host* host = nullptr;
	font_familys_t* familys = nullptr;
	os_window* main_window = nullptr;
	viewport_render_settings render_settings{};
	bool render_settings_initialized = false;
	/* MSAA sample count currently built into the shared 2D vector context.  The
	 * editor's View > MSAA setting drives both the 3D viewports and this context;
	 * this caches what the 2D context actually got so a change can be detected
	 * without asking the backend every frame. */
	int ui_msaa = 1;
	/* V03: 视口里唯一可见的立方体对应的场景对象。 */
	/* V05/V07: gizmo drag snapshots (before = pre-drag, start = preview base). */
	std::map<object_id, editor_transform::transform> gizmo_before_transforms;
	std::map<object_id, editor_transform::transform> gizmo_start_transforms;
	/* V06: host-side drop preview resolved from the viewport hover. */
	bool drop_preview_active = false;
	camera_vec3 drop_preview_position{};
	std::string drop_preview_asset;
	std::string drop_preview_type;
	/* V08: the canvas uses a fixed 20-unit grid, independent of the 3D
	 * viewport's camera-dependent snap cell. */
	snap_settings canvas_snap;
	/* T03: suffix for nodes created through the NODEGRAPH context menu. */
	int next_graph_node = 1;
	/* S08: the scene doubles as a real in-memory document.  document_path is
	 * empty until the first Save As; New/Open reset it. */
	std::string document_path;
	std::string document_name = "Untitled.scene";
	bool exit_requested = false;

	void new_document();
	void open_document();
	void save_document();
	void save_document_as();
	bool save_document_to(const std::string& path, std::string* error = nullptr);
	bool load_document_from(const std::string& path, std::string* error = nullptr);
	/* S08: delete whole subtrees through one undoable command. */
	bool delete_objects(const std::vector<object_id>& ids);

	bool valid_selection() const
	{
		return context->selection() != invalid_object &&
			scene.objects.count(context->selection()) != 0;
	}

	const asset_info* find_asset(const std::string& name) const
	{
		auto it = assets.find(name);
		return it == assets.end() ? nullptr : &it->second;
	}

	void add_asset(const std::string& path_id, const asset_info& info)
	{
		auto directory = asset_directories.find(path_id);
		if (directory != asset_directories.end())
		{
			auto& items = directory->second.items;
			auto it = std::find_if(items.begin(), items.end(),
				[&](const asset_info& item) { return item.name == info.name; });
			if (it == items.end())
				items.push_back(info);
			else
				*it = info;
		}
		assets[info.name] = info;
	}

	void remove_asset(const std::string& path_id, const std::string& name)
	{
		auto directory = asset_directories.find(path_id);
		if (directory != asset_directories.end())
		{
			auto& items = directory->second.items;
			items.erase(std::remove_if(items.begin(), items.end(),
				[&](const asset_info& item) { return item.name == name; }),
				items.end());
		}
		assets.erase(name);
	}

	std::string unique_asset_name(const std::string& base) const
	{
		if (!assets.count(base) && !base.empty())
			return base;
		std::string stem = base.empty() ? "Imported" : base;
		std::string extension;
		const std::size_t dot = stem.find_last_of('.');
		if (dot != std::string::npos && dot > 0)
		{
			extension = stem.substr(dot);
			stem = stem.substr(0, dot);
		}
		for (int suffix = 2; ; ++suffix)
		{
			const std::string name = stem + " (" + std::to_string(suffix) +
				")" + extension;
			if (!assets.count(name))
				return name;
		}
	}

	/* A04: 重做/创建命令用同一稳定 id 重新插入对象。 */
	void insert_object(const scene_object& snapshot, std::size_t index)
	{
		if (scene.objects.count(snapshot.id))
			return;
		scene.objects[snapshot.id] = snapshot;
		std::vector<object_id>* siblings = nullptr;
		if (snapshot.parent == invalid_object)
			siblings = &scene.roots;
		else
		{
			auto parent = scene.objects.find(snapshot.parent);
			if (parent != scene.objects.end())
				siblings = &parent->second.children;
			else
				siblings = &scene.roots;
		}
		index = std::min(index, siblings->size());
		siblings->insert(siblings->begin() + (std::ptrdiff_t)index,
			snapshot.id);
	}

	void erase_object(object_id id)
	{
		auto it = scene.objects.find(id);
		if (it == scene.objects.end())
			return;
		std::vector<object_id>& siblings = it->second.parent == invalid_object
			? scene.roots : scene.objects[it->second.parent].children;
		auto found = std::find(siblings.begin(), siblings.end(), id);
		if (found != siblings.end())
			siblings.erase(found);
		scene.objects.erase(it);
	}

	/* A04: 资产拖入场景 -> 新建叶子对象,返回快照供命令重做。
	 * V06: 视口落点会传入世界位置,并让对象进入渲染/拾取集合。 */
	object_id add_asset_object(const std::string& asset, object_id parent,
		std::size_t index, scene_object* out_snapshot,
		const camera_vec3* position = nullptr)
	{
		std::string name = asset;
		const std::size_t dot = name.find_last_of('.');
		if (dot != std::string::npos && dot > 0)
			name = name.substr(0, dot);
		if (name.empty())
			name = "Asset";
		const object_id id = scene.add(name.c_str(), parent);
		scene.place(id, parent, index);
		const asset_info* info = find_asset(asset);
		scene.objects[id].props["tint"] = "#FF80C0FF";
		if (info && info->type == "Mesh")
			scene.objects[id].props["mesh"] = asset;
		else
			scene.objects[id].props["asset"] = asset;
		if (position)
		{
			scene.objects[id].position = *position;
			scene.objects[id].renderable = true;
		}
		if (out_snapshot)
			*out_snapshot = scene.objects[id];
		return id;
	}

	void push_create_command(const scene_object& snapshot, std::size_t index);

	/* A04: OS 文件导入与宿主导入入口共用此路径;整批一个可撤销命令。 */
	bool import_assets(const std::vector<std::string>& files,
		const std::string& path_id);

	/* A06: 宿主资产数据库;浏览器只发结构化请求,这里负责冲突/只读/占用
	 * 检查、整批应用以及可撤销快照。 */
	bool asset_operation(const asset_browser::operation_request& request,
		asset_browser::operation_result* result);
	std::vector<asset_browser::asset_dependency> asset_dependencies(
		vgui_item_id item) const;
	std::vector<asset_browser::asset_move_target> asset_move_targets() const;

	bool locate_asset(vgui_item_id id, std::string* path_id,
		asset_info* out) const
	{
		for (const auto& directory : asset_directories)
		{
			for (const asset_info& item : directory.second.items)
			{
				if (item.id != id)
					continue;
				if (path_id)
					*path_id = directory.first;
				if (out)
					*out = item;
				return true;
			}
		}
		return false;
	}

	std::string asset_user_list(const std::string& name) const
	{
		std::vector<std::string> users;
		for (const auto& entry : scene.objects)
		{
			for (const auto& prop : entry.second.props)
			{
				if (prop.second != name)
					continue;
				if (std::find(users.begin(), users.end(), entry.second.name) ==
					users.end())
					users.push_back(entry.second.name);
			}
		}
		std::string text;
		for (std::size_t i = 0; i < users.size(); ++i)
		{
			if (i)
				text += ", ";
			text += users[i];
		}
		return text;
	}

	void rename_asset_references(const std::string& old_name,
		const std::string& new_name)
	{
		for (auto& entry : scene.objects)
		{
			for (auto& prop : entry.second.props)
			{
				if (prop.second == old_name)
					prop.second = new_name;
			}
		}
	}

	static std::string file_basename(const std::string& path);
	static std::string asset_type_for_path(const std::string& path);
	static vgui_color asset_base_color(const std::string& type);
	static vgui_color asset_accent_color(const std::string& type);

	/* E02: the virtual tree pulls rows from the model on demand.  Only the
	 * outliner's own flag mirror is pushed back, and only for objects whose
	 * value actually differs, so a structural change does not restamp every
	 * row button. */
	void sync_outliner_flags()
	{
		if (!shell)
			return;
		outliner_view& outliner = shell->scene();
		for (const auto& entry : scene.objects)
		{
			const scene_object& object = entry.second;
			if (outliner.object_visibility(entry.first) != object.visible)
				outliner.set_object_visibility(entry.first, object.visible);
			if (outliner.object_locked(entry.first) != object.locked)
				outliner.set_object_locked(entry.first, object.locked);
		}
	}

	/* T01: refresh the single table row backed by this object. */
	void refresh_table_row(object_id id)
	{
		if (!shell || id == invalid_object)
			return;
		const auto it = std::find(table_rows.begin(), table_rows.end(), id);
		if (it != table_rows.end())
			shell->table().refresh_row(
				(std::size_t)(it - table_rows.begin()));
	}

	/* E02: name/flag edits refresh one projected row instead of clearing and
	 * rebuilding the whole tree.  Structural changes use rebuild_outliner(). */
	void refresh_outliner_row(object_id id)
	{
		if (!shell || id == invalid_object)
			return;
		outliner_view& outliner = shell->scene();
		if (outliner.is_virtual())
			outliner.scene_row_changed(id);
		else
			rebuild_outliner();
		refresh_table_row(id);
	}

	void rebuild_outliner()
	{
		outliner_view& outliner = shell->scene();
		if (outliner.is_virtual())
			outliner.scene_changed();
		else
		{
			outliner.clear();
			std::function<void(object_id, vgui_item_id)> add = [&](object_id id,
				vgui_item_id parent_item)
			{
				const scene_object& o = scene.objects[id];
				const vgui_item_id item = outliner.add_node(o.name.c_str(),
					parent_item, id);
				for (object_id c : o.children)
					add(c, item);
			};
			for (object_id id : scene.roots)
				add(id, 0);
		}
		sync_outliner_flags();
		refresh_table_rows();
	}

	void refresh_table_rows()
	{
		table_rows.clear();
		table_rows.reserve(scene.objects.size());
		for (const auto& entry : scene.objects)
			table_rows.push_back(entry.first);
		if (shell)
			shell->table().refresh();
	}

	scene_object* table_object(std::size_t row)
	{
		if (row >= table_rows.size())
			return nullptr;
		auto found = scene.objects.find(table_rows[row]);
		return found == scene.objects.end() ? nullptr : &found->second;
	}

	/* T01: the object list doubles as the demo DataGrid model.  Values are
	 * pulled lazily per visible row and edits go through typed cell editors
	 * shared with PropertyGrid. */
	void configure_table()
	{
		if (!shell)
			return;
		table_view& table = shell->table();
		table_source source;
		source.row_count = [this]() { return table_rows.size(); };
		source.row_id = [this](std::size_t row) {
			return row < table_rows.size() ? table_rows[row] : invalid_object;
		};
		source.cell_text = [this](std::size_t row,
			const std::string& column) -> std::string {
			scene_object* object = table_object(row);
			if (!object)
				return {};
			if (column == "name")
				return object->name;
			if (column == "parent")
			{
				auto parent = scene.objects.find(object->parent);
				return object->parent == invalid_object || parent == scene.objects.end()
					? std::string("-") : parent->second.name;
			}
			if (column == "visible")
				return object->visible ? "true" : "false";
			if (column == "locked")
				return object->locked ? "true" : "false";
			if (column == "position")
			{
				vector_editor::vector_value value{};
				value[0] = object->position.x;
				value[1] = object->position.y;
				value[2] = object->position.z;
				return vector_editor::format_value(value, 3);
			}
			if (column == "tint")
			{
				auto tint = object->props.find("tint");
				return tint == object->props.end() ? std::string("#9FB0C4")
					: tint->second;
			}
			if (column == "mesh")
			{
				auto mesh = object->props.find("mesh");
				if (mesh != object->props.end())
					return mesh->second;
				auto asset = object->props.find("asset");
				return asset == object->props.end() ? std::string()
					: asset->second;
			}
			return {};
		};
		table.set_source(source);

		/* S1: wire the system clipboard so Ctrl+C/X/V work in the TABLE panel.
		 * The table stays backend-agnostic; the host supplies SDL's clipboard. */
		table.set_clipboard_handlers(
			[]() -> std::string { return get_clipboard(); },
			[](const std::string& text) { set_clipboard(text.c_str()); });

		std::vector<table_column> columns(7);
		columns[0].id = "name";
		columns[0].label = "Name";
		columns[0].width = 160.0f;
		columns[0].editor.type = property_type::text;
		columns[0].set_value = [this](std::size_t row,
			const std::string& value) {
			scene_object* object = table_object(row);
			if (!object || value.empty())
				return false;
			object->name = value;
			refresh_outliner_row(object->id);
			return true;
		};

		columns[1].id = "parent";
		columns[1].label = "Parent";
		columns[1].width = 120.0f;
		columns[1].editable = false;
		columns[1].editor.type = property_type::text;

		columns[2].id = "visible";
		columns[2].label = "Visible";
		columns[2].width = 80.0f;
		columns[2].editor.type = property_type::boolean;
		columns[2].set_value = [this](std::size_t row,
			const std::string& value) {
			scene_object* object = table_object(row);
			if (!object)
				return false;
			object->visible = value == "true";
			sync_outliner_flags();
			return true;
		};

		columns[3].id = "locked";
		columns[3].label = "Locked";
		columns[3].width = 80.0f;
		columns[3].editor.type = property_type::boolean;
		columns[3].set_value = [this](std::size_t row,
			const std::string& value) {
			scene_object* object = table_object(row);
			if (!object)
				return false;
			object->locked = value == "true";
			sync_outliner_flags();
			return true;
		};

		columns[4].id = "position";
		columns[4].label = "Position";
		columns[4].width = 180.0f;
		columns[4].editor.type = property_type::vector3;
		columns[4].editor.semantic = vector_semantic::position;
		columns[4].set_value = [this](std::size_t row,
			const std::string& value) {
			scene_object* object = table_object(row);
			vector_editor::vector_value parsed{};
			if (!object ||
				!vector_editor::parse_value(value, 3, parsed))
				return false;
			object->position = { (float)parsed[0], (float)parsed[1],
				(float)parsed[2] };
			return true;
		};

		columns[5].id = "tint";
		columns[5].label = "Tint";
		columns[5].width = 110.0f;
		columns[5].editor.type = property_type::color;
		columns[5].set_value = [this](std::size_t row,
			const std::string& value) {
			scene_object* object = table_object(row);
			if (!object)
				return false;
			object->props["tint"] = value;
			return true;
		};

		columns[6].id = "mesh";
		columns[6].label = "Mesh / Asset";
		columns[6].width = 170.0f;
		columns[6].editor.type = property_type::text;
		columns[6].set_value = [this](std::size_t row,
			const std::string& value) {
			scene_object* object = table_object(row);
			if (!object)
				return false;
			object->props["mesh"] = value;
			return true;
		};

		table.set_columns(std::move(columns));
		table.set_edit_listener([this](const table_cell& cell,
			const std::string& value) {
			if (shell)
				shell->set_status("table row " + std::to_string(cell.row + 1) +
					" = " + value);
		});
	}

	/* T02: animation timeline demo.  The timeline owns tracks/keyframes while
	 * the host samples the playhead each frame and writes the animated transform
	 * back into the scene.  Playback is driven by the main loop tick(), which
	 * also proves playhead synchronization with the external clock. */
	void configure_timeline(object_id cube)
	{
		if (!shell)
			return;
		timeline_view& timeline = shell->timeline();

		timeline_track height;
		height.name = "Cube Height";
		height.color = 0xFF5FA8FF;
		height.keyframes = {
			{ 0, 0.0, 1.0, timeline_interpolation::smooth },
			{ 0, 1.0, 2.5, timeline_interpolation::smooth },
			{ 0, 2.0, 1.0, timeline_interpolation::smooth },
			{ 0, 3.0, 2.5, timeline_interpolation::smooth }
		};
		const object_id height_track = timeline.add_track(height);

		timeline_track yaw;
		yaw.name = "Cube Yaw";
		yaw.color = 0xFFD9A441;
		yaw.keyframes = {
			{ 0, 0.0, 0.55, timeline_interpolation::linear },
			{ 0, 3.0, 6.833185, timeline_interpolation::linear }
		};
		const object_id yaw_track = timeline.add_track(yaw);

		timeline.set_duration(3.0);
		timeline.set_frame_rate(30.0);
		timeline.set_loop(true);
		timeline.set_playhead(0.0);
		timeline.set_selected_track(height_track);
		timeline.set_selection_listener([this](const std::vector<object_id>& ids) {
			if (!shell)
				return;
			shell->set_status(ids.empty()
				? "timeline: click or marquee keyframes"
				: "timeline: " + std::to_string(ids.size()) +
					" keyframe(s) selected");
		});
		timeline.set_playhead_listener([this, cube, height_track,
			yaw_track](double time) {
			auto found = scene.objects.find(cube);
			if (found == scene.objects.end() || !shell)
				return;
			timeline_view& view = shell->timeline();
			found->second.position.y =
				(float)view.evaluate(height_track, time);
			found->second.rotation = glm::angleAxis(
				(float)view.evaluate(yaw_track, time),
				glm::vec3(0.0f, 1.0f, 0.0f));
		});
		timeline.play();
	}

	/* T03: node graph demo.  A tiny material graph shows typed ports,
	 * bezier links, selection feedback and the host-provided Add Node
	 * handler; dragging, connecting and editing are all undoable through the
	 * shell command stack. */
	void configure_node_graph()
	{
		if (!shell)
			return;
		node_graph_view& graph = shell->node_graph();
		auto make_port = [](const std::string& name, node_port_direction direction,
			node_port_type type) {
			node_port port;
			port.name = name;
			port.direction = direction;
			port.type = type;
			return port;
		};
		auto add_node = [&](node_node node) {
			return graph.add_node(std::move(node));
		};
		auto connect = [&](const node_node& from, std::size_t output,
			const node_node& to, std::size_t input) {
			if (output >= from.outputs.size() || input >= to.inputs.size())
				return invalid_object;
			node_connection connection;
			connection.from_node = from.id;
			connection.from_port = from.outputs[output].id;
			connection.to_node = to.id;
			connection.to_port = to.inputs[input].id;
			return graph.add_connection(connection);
		};

		node_node scene_color;
		scene_color.title = "Scene Color";
		scene_color.category = "Input";
		scene_color.x = 40.0;
		scene_color.y = 72.0;
		scene_color.width = 220.0;
		scene_color.accent = 0xFF5FA8FFu;
		scene_color.outputs.push_back(make_port("Color",
			node_port_direction::output, node_port_type::color));
		const object_id scene_color_id = add_node(scene_color);

		node_node time_node;
		time_node.title = "Time";
		time_node.category = "Input";
		time_node.x = 48.0;
		time_node.y = 248.0;
		time_node.width = 200.0;
		time_node.accent = 0xFF8FD16Au;
		time_node.outputs.push_back(make_port("Seconds",
			node_port_direction::output, node_port_type::number));
		const object_id time_id = add_node(time_node);

		node_node multiply;
		multiply.title = "Multiply";
		multiply.category = "Math";
		multiply.x = 336.0;
		multiply.y = 120.0;
		multiply.width = 230.0;
		multiply.accent = 0xFFD9A441u;
		multiply.inputs.push_back(make_port("Tint",
			node_port_direction::input, node_port_type::color));
		multiply.inputs.push_back(make_port("Factor",
			node_port_direction::input, node_port_type::number));
		multiply.outputs.push_back(make_port("Color",
			node_port_direction::output, node_port_type::color));
		const object_id multiply_id = add_node(multiply);

		node_node surface;
		surface.title = "Surface Output";
		surface.category = "Output";
		surface.x = 656.0;
		surface.y = 72.0;
		surface.width = 230.0;
		surface.accent = 0xFFE06060u;
		surface.inputs.push_back(make_port("Surface",
			node_port_direction::input, node_port_type::color));
		const object_id surface_id = add_node(surface);

		const node_node* color_node = graph.find_node(scene_color_id);
		const node_node* time_source = graph.find_node(time_id);
		const node_node* math_node = graph.find_node(multiply_id);
		const node_node* output_node = graph.find_node(surface_id);
		if (!color_node || !time_source || !math_node || !output_node)
			return;
		connect(*color_node, 0, *math_node, 0);
		connect(*time_source, 0, *math_node, 1);
		connect(*math_node, 0, *output_node, 0);

		/* The bottom panel starts at ~180 px, so use a demo-friendly framing;
		 * Home / F still fit the whole graph or the current selection. */
		graph.set_view_state({ 40.0, 32.0, 1.0 });
		graph.set_selection({ multiply_id }, multiply_id);
		graph.set_selection_listener([this](const std::vector<object_id>& ids) {
			if (!shell)
				return;
			shell->set_status(ids.empty()
				? "nodegraph: LMB select / drag, MMB pan, wheel zoom, RMB menu"
				: "nodegraph: " + std::to_string(ids.size()) +
					" object(s) selected");
		});
		shell->set_status("nodegraph: Scene Color / Time / Multiply / Surface Output");
		graph.set_create_node_handler([this](node_node& node) {
			node.title = "Utility " + std::to_string(next_graph_node++);
			node.category = "Utility";
			node.width = 180.0;
			node.accent = 0xFFB07CE8u;
			node_port input;
			input.name = "Color";
			input.direction = node_port_direction::input;
			input.type = node_port_type::color;
			node.inputs.push_back(input);
			node_port output;
			output.name = "Color";
			output.direction = node_port_direction::output;
			output.type = node_port_type::color;
			node.outputs.push_back(output);
			return true;
		});
	}

	/* T04: code editor demo.  The CODE tab is a full editable script view with
	 * syntax highlighting, line numbers, find/replace (Ctrl+F), undo/redo and
	 * caret/selection handling.  The same widget doubles as a read-only rich
	 * log when a host calls set_read_only(true) and append_log(). */
	void configure_code()
	{
		if (!shell)
			return;
		code_editor& code = shell->code();
		code.set_language(code_language::cpp);
		code.set_text(
			"// vgui game editor - T04 code editor demo\n"
			"#include \"scene.h\"\n"
			"\n"
			"namespace demo {\n"
			"\n"
			"struct frame_stats\n"
			"{\n"
			"\tfloat delta = 0.0f;\n"
			"\tint draw_calls = 0;\n"
			"};\n"
			"\n"
			"// Rotate the cube around the world Y axis.\n"
			"void tick(scene& world, float delta)\n"
			"{\n"
			"\tconst float speed = 0.55f;\n"
			"\tworld.cube.rotation.y += speed * delta;\n"
			"\tconst char* label = \"cube yaw\";\n"
			"\tif (world.cube.rotation.y > 6.283185f)\n"
			"\t\tworld.cube.rotation.y -= 6.283185f;\n"
			"\tlog_info(\"%s: %.3f\", label, world.cube.rotation.y);\n"
			"}\n"
			"\n"
			"} // namespace demo\n");
		code.set_caret(12, 4);
		code.set_change_listener([this]() {
			if (shell)
				shell->set_status("code: document edited (Ctrl+Z undo)");
		});
		shell->set_status("code: Ctrl+F find/replace, Tab indent, drag to select");
	}
};

static editor_state g;

//---------------------------------------------------------------------------
// S08: scene document serialization
//---------------------------------------------------------------------------

static njson vec3_to_json(const camera_vec3& value)
{
	return { value.x, value.y, value.z };
}

static camera_vec3 vec3_from_json(const njson& value,
	const camera_vec3& fallback = {})
{
	if (!value.is_array() || value.size() < 3)
		return fallback;
	return { value[0].get<float>(), value[1].get<float>(),
		value[2].get<float>() };
}

static njson quat_to_json(const glm::quat& value)
{
	return { value.w, value.x, value.y, value.z };
}

static glm::quat quat_from_json(const njson& value)
{
	if (!value.is_array() || value.size() < 4)
		return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
	glm::quat result(value[3].get<float>(), value[0].get<float>(),
		value[1].get<float>(), value[2].get<float>());
	const float length = glm::length(result);
	if (!(length > 0.0f) || !std::isfinite(length))
		return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
	return result / length;
}

static njson scene_to_json(const game_scene& scene)
{
	njson root;
	root["format"] = "vgui-game-scene";
	root["version"] = 1;
	root["next_id"] = scene.next_id;
	root["roots"] = scene.roots;

	njson objects = njson::array();
	for (const auto& entry : scene.objects)
	{
		const scene_object& object = entry.second;
		njson item;
		item["id"] = object.id;
		item["name"] = object.name;
		item["parent"] = object.parent;
		item["children"] = object.children;
		item["visible"] = object.visible;
		item["locked"] = object.locked;
		item["renderable"] = object.renderable;
		item["position"] = vec3_to_json(object.position);
		item["rotation"] = quat_to_json(object.rotation);
		item["scale"] = vec3_to_json(object.scale);
		item["props"] = object.props;
		objects.push_back(std::move(item));
	}
	root["objects"] = std::move(objects);
	return root;
}

static bool scene_from_json(const njson& root, game_scene* out)
{
	if (!out || !root.is_object() ||
		root.value("format", std::string()) != "vgui-game-scene")
		return false;
	if (root.value("version", 0) > 1)
		return false;

	const auto objects = root.find("objects");
	if (objects == root.end() || !objects->is_array())
		return false;

	game_scene scene;
	object_id max_id = invalid_object;
	std::vector<object_id> serialized_roots;
	std::map<object_id, std::vector<object_id>> serialized_children;
	for (const njson& item : *objects)
	{
		if (!item.is_object())
			return false;
		const object_id id = item.value("id", invalid_object);
		if (id == invalid_object || scene.objects.count(id))
			return false;

		scene_object object;
		object.id = id;
		object.name = item.value("name", std::string("Object"));
		object.parent = item.value("parent", invalid_object);
		object.visible = item.value("visible", true);
		object.locked = item.value("locked", false);
		object.renderable = item.value("renderable", false);
		if (item.contains("position"))
			object.position = vec3_from_json(item["position"]);
		if (item.contains("rotation"))
			object.rotation = quat_from_json(item["rotation"]);
		if (item.contains("scale"))
			object.scale = vec3_from_json(item["scale"],
				{ 1.0f, 1.0f, 1.0f });
		if (item.contains("props") && item["props"].is_object())
		{
			for (const auto& prop : item["props"].items())
			{
				if (prop.value().is_string())
					object.props[prop.key()] = prop.value().get<std::string>();
			}
		}
		if (item.contains("children") && item["children"].is_array())
		{
			auto& children = serialized_children[id];
			for (const njson& child : item["children"])
				if (child.is_number_unsigned())
					children.push_back(child.get<object_id>());
		}
		scene.objects[id] = std::move(object);
		max_id = std::max(max_id, id);
	}

	if (root.contains("roots") && root["roots"].is_array())
	{
		for (const njson& item : root["roots"])
			if (item.is_number_unsigned())
				serialized_roots.push_back(item.get<object_id>());
	}

	/* Validate parent links, then rebuild roots/children from the parent
	 * field so a hand-edited or truncated file cannot leave dangling ids.
	 * Serialized roots/children order is preserved; objects missing from
	 * those arrays are appended in stable id order. */
	for (auto& entry : scene.objects)
	{
		scene_object& object = entry.second;
		if (object.parent != invalid_object &&
			!scene.objects.count(object.parent))
			object.parent = invalid_object;
	}

	for (auto& entry : scene.objects)
	{
		std::set<object_id> visited;
		for (object_id id = entry.first; id != invalid_object;)
		{
			if (!visited.insert(id).second)
				return false;
			auto found = scene.objects.find(id);
			if (found == scene.objects.end())
				break;
			id = found->second.parent;
		}
	}

	std::set<object_id> attached;
	auto attach = [&](object_id parent, object_id child) {
		auto found = scene.objects.find(child);
		if (found == scene.objects.end() || found->second.parent != parent ||
			!attached.insert(child).second)
			return;
		if (parent == invalid_object)
			scene.roots.push_back(child);
		else
			scene.objects[parent].children.push_back(child);
	};
	for (object_id id : serialized_roots)
		attach(invalid_object, id);
	for (const auto& entry : serialized_children)
		for (object_id child : entry.second)
			attach(entry.first, child);
	for (const auto& entry : scene.objects)
		attach(entry.second.parent, entry.first);

	const object_id next = root.value("next_id", invalid_object);
	scene.next_id = std::max(next, max_id + 1);
	*out = std::move(scene);
	return true;
}

bool editor_state::save_document_to(const std::string& path, std::string* error)
{
	if (path.empty())
	{
		if (error)
			*error = "empty document path";
		return false;
	}

	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	if (!file)
	{
		if (error)
			*error = "cannot open " + path;
		return false;
	}
	try
	{
		file << scene_to_json(scene).dump(2) << '\n';
	}
	catch (const std::exception& exception)
	{
		if (error)
			*error = std::string("serialize failed: ") + exception.what();
		return false;
	}
	if (!file.good())
	{
		if (error)
			*error = "write failed for " + path;
		return false;
	}

	document_path = path;
	document_name = file_basename(path);
	if (shell)
	{
		shell->set_status("saved " + document_name);
		shell->console().append(console_view::level::info,
			"saved document: " + path, "document");
	}
	return true;
}

bool editor_state::load_document_from(const std::string& path,
	std::string* error)
{
	std::ifstream file(path, std::ios::binary);
	if (!file)
	{
		if (error)
			*error = "cannot open " + path;
		return false;
	}

	njson root;
	try
	{
		file >> root;
	}
	catch (const std::exception& exception)
	{
		if (error)
			*error = std::string("invalid JSON: ") + exception.what();
		return false;
	}

	game_scene loaded;
	bool valid = false;
	try
	{
		valid = scene_from_json(root, &loaded);
	}
	catch (const std::exception& exception)
	{
		if (error)
			*error = std::string("invalid scene: ") + exception.what();
		return false;
	}
	if (!valid)
	{
		if (error)
			*error = "not a vgui-game-scene document";
		return false;
	}

	scene = std::move(loaded);
	outliner_scene_root = scene.roots.empty() ? invalid_object : scene.roots.front();
	document_path = path;
	document_name = file_basename(path);
	if (context)
	{
		context->commands().clear();
		context->clear_selection();
	}
	if (shell)
	{
		rebuild_outliner();
		shell->properties().refresh();
		shell->refresh_commands();
		shell->set_status("opened " + document_name);
		shell->console().append(console_view::level::info,
			"opened document: " + path, "document");
	}
	return true;
}

void editor_state::new_document()
{
	scene = game_scene{};
	const object_id world = scene.add("World", invalid_object);
	scene.add("Camera", world);
	scene.add("Light", world);
	outliner_scene_root = world;
	document_path.clear();
	document_name = "Untitled.scene";
	if (context)
	{
		context->commands().clear();
		context->clear_selection();
	}
	if (shell)
	{
		rebuild_outliner();
		shell->properties().refresh();
		shell->refresh_commands();
		shell->set_status("new document");
		shell->console().append(console_view::level::info,
			"new document: Untitled.scene", "document");
	}
}

void editor_state::open_document()
{
	if (!ui || !shell)
		return;
	vgui_dialog_prompt(ui, "Open Scene",
		"Enter a vgui-game-scene JSON path", document_path.c_str(),
		[](vgui_context*, int result, const char* text, void*) {
			if (result != VGUI_MODAL_RESULT_CONFIRM || !text || !*text ||
				!g.shell)
				return;
			std::string error;
			if (!g.load_document_from(text, &error))
				g.shell->set_status("open failed: " + error);
		}, nullptr);
}

void editor_state::save_document()
{
	if (document_path.empty())
	{
		save_document_as();
		return;
	}
	std::string error;
	if (!save_document_to(document_path, &error) && shell)
		shell->set_status("save failed: " + error);
}

void editor_state::save_document_as()
{
	if (!ui || !shell)
		return;
	const std::string initial = document_path.empty()
		? std::string("scene.vgui.json") : document_path;
	vgui_dialog_prompt(ui, "Save Scene As",
		"Enter a vgui-game-scene JSON path", initial.c_str(),
		[](vgui_context*, int result, const char* text, void*) {
			if (result != VGUI_MODAL_RESULT_CONFIRM || !text || !*text ||
				!g.shell)
				return;
			std::string error;
			if (!g.save_document_to(text, &error))
				g.shell->set_status("save failed: " + error);
		}, nullptr);
}

bool editor_state::delete_objects(const std::vector<object_id>& ids)
{
	if (!context || !shell || ids.empty())
		return false;

	std::set<object_id> remove;
	std::function<void(object_id)> collect = [&](object_id id) {
		auto found = scene.objects.find(id);
		if (found == scene.objects.end() || !remove.insert(id).second)
			return;
		for (object_id child : found->second.children)
			collect(child);
	};
	for (object_id id : ids)
		collect(id);
	if (remove.empty())
		return false;

	const game_scene before = scene;
	const std::vector<object_id> before_selection = context->selection_ids();
	const object_id before_primary = context->selection();

	for (object_id id : remove)
	{
		auto found = scene.objects.find(id);
		if (found == scene.objects.end())
			continue;
		std::vector<object_id>& siblings = found->second.parent == invalid_object
			? scene.roots : scene.objects[found->second.parent].children;
		auto sibling = std::find(siblings.begin(), siblings.end(), id);
		if (sibling != siblings.end())
			siblings.erase(sibling);
	}
	for (object_id id : remove)
		scene.objects.erase(id);

	const game_scene after = scene;
	const std::size_t count = remove.size();
	context->clear_selection();
	rebuild_outliner();
	shell->set_status("deleted " + std::to_string(count) + " object(s)");

	context->commands().push(std::make_unique<function_command>(
		"Delete " + std::to_string(count) + " object(s)",
		[after, count]() {
			g.scene = after;
			if (g.context)
				g.context->clear_selection();
			if (g.shell)
			{
				g.rebuild_outliner();
				g.shell->set_status("deleted " + std::to_string(count) +
					" object(s)");
			}
		},
		[before, before_selection, before_primary, count]() {
			g.scene = before;
			if (g.context)
			{
				std::vector<object_id> restored;
				for (object_id id : before_selection)
					if (g.scene.objects.count(id))
						restored.push_back(id);
				g.context->set_selection(restored, before_primary);
			}
			if (g.shell)
			{
				g.rebuild_outliner();
				g.shell->set_status("restored " + std::to_string(count) +
					" object(s)");
			}
		}));
	shell->refresh_commands();
	return true;
}

/* A06 Import...: 平台文件对话框由核心 vgui_file_dialog_* 提供（SDL3 后端）；
 * 结果在 vgui_update 里回到 UI 线程，随后走与 OS 拖入完全相同的入口。 */
static void on_native_import(void* user, vgui_file_dialog_kind kind,
	const char* const* paths, int count, const char* error)
{
	(void)user;
	(void)kind;
	if (error || count <= 0 || !g.shell) return;
	std::vector<std::string> files;
	files.reserve((size_t)count);
	for (int i = 0; i < count; ++i)
		if (paths && paths[i]) files.emplace_back(paths[i]);
	if (!files.empty())
		(void)g.shell->assets().import_files(files);
}

/* 没有 provider（CORE_ONLY 构建）时的退路：路径输入框模拟对话框。 */
static void on_demo_import_prompt(vgui_context* ctx, int result,
	const char* text, void* user)
{
	(void)ctx;
	(void)user;
	if (result != VGUI_MODAL_RESULT_CONFIRM || !text || !*text || !g.shell)
		return;
	(void)g.shell->assets().import_files({ std::string(text) });
}

std::string editor_state::file_basename(const std::string& path)
{
	const std::size_t slash = path.find_last_of("/\\");
	return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string editor_state::asset_type_for_path(const std::string& path)
{
	std::string extension = file_basename(path);
	const std::size_t dot = extension.find_last_of('.');
	extension = dot == std::string::npos ? "" : extension.substr(dot + 1);
	for (char& c : extension)
		c = (char)std::tolower((unsigned char)c);
	if (extension == "mesh" || extension == "glb" || extension == "gltf" ||
		extension == "obj" || extension == "fbx")
		return "Mesh";
	if (extension == "png" || extension == "jpg" || extension == "jpeg" ||
		extension == "bmp" || extension == "tga" || extension == "dds")
		return "Texture";
	if (extension == "mat" || extension == "material")
		return "Material";
	return "File";
}

vgui_color editor_state::asset_base_color(const std::string& type)
{
	if (type == "Mesh") return 0xFF6E9ED8u;
	if (type == "Texture") return 0xFF6CC878u;
	if (type == "Material") return 0xFFC8A050u;
	return 0xFF8FA8C8u;
}

vgui_color editor_state::asset_accent_color(const std::string& type)
{
	if (type == "Mesh") return 0xFF355C8Cu;
	if (type == "Texture") return 0xFF327E42u;
	if (type == "Material") return 0xFF705820u;
	return 0xFF3A4658u;
}

void editor_state::push_create_command(const scene_object& snapshot,
	std::size_t index)
{
	if (!context)
		return;
	context->commands().push(std::make_unique<function_command>(
		"Create " + snapshot.name,
		[snapshot, index]() {
			g.insert_object(snapshot, index);
			if (g.shell)
				g.rebuild_outliner();
			if (g.context)
				g.context->set_selection(snapshot.id);
		},
		[snapshot]() {
			if (g.context && g.context->selection() == snapshot.id)
				g.context->clear_selection();
			g.erase_object(snapshot.id);
			if (g.shell)
				g.rebuild_outliner();
		}));
	if (shell)
		shell->refresh_commands();
}

bool editor_state::import_assets(const std::vector<std::string>& files,
	const std::string& path_id)
{
	if (!context || !shell || files.empty() ||
		!asset_directories.count(path_id))
		return false;

	std::vector<asset_info> imported;
	for (const std::string& path : files)
	{
		const std::string base = file_basename(path);
		asset_info info;
		info.name = unique_asset_name(base);
		info.type = asset_type_for_path(path);
		info.id = next_asset++;
		add_asset(path_id, info);
		imported.push_back(info);
	}
	if (imported.empty())
		return false;

	asset_browser& browser = shell->assets();
	browser.reload();
	browser.set_selection({ imported.back().id });
	shell->set_status("imported " + std::to_string(imported.size()) +
		" asset(s) into " + path_id);
	shell->console().append(console_view::level::info,
		"imported " + std::to_string(imported.size()) + " asset(s) into " +
			path_id, "assets");

	context->commands().push(std::make_unique<function_command>(
		"Import assets",
		[path_id, imported]() {
			for (const asset_info& info : imported)
				g.add_asset(path_id, info);
			g.shell->assets().reload();
			g.shell->set_status("reimported " +
				std::to_string(imported.size()) + " asset(s)");
		},
		[path_id, imported]() {
			for (const asset_info& info : imported)
				g.remove_asset(path_id, info.name);
			g.shell->assets().reload();
			g.shell->set_status("undid import");
		}));
	return true;
}

bool editor_state::asset_operation(
	const asset_browser::operation_request& request,
	asset_browser::operation_result* result)
{
	if (!result)
		return false;
	result->error = asset_browser::operation_error::none;
	result->message.clear();
	result->undoable = false;
	result->undo = {};
	result->redo = {};
	result->select.clear();
	result->created.clear();

	const auto fail = [result](asset_browser::operation_error error,
		std::string message) {
		result->error = error;
		result->message = std::move(message);
		return false;
	};

	struct entry
	{
		std::string path_id;
		asset_info info;
	};
	std::vector<entry> entries;
	entries.reserve(request.items.size());
	for (vgui_item_id id : request.items)
	{
		entry found;
		if (!locate_asset(id, &found.path_id, &found.info) ||
			found.path_id.empty())
			return fail(asset_browser::operation_error::not_found,
				"asset " + std::to_string(id) + " no longer exists");
		entries.push_back(std::move(found));
	}
	if (entries.empty())
		return fail(asset_browser::operation_error::no_selection,
			"no assets selected");

	/* Ghost.mesh 演示只读资产:所有破坏性操作都必须给出同一类错误。 */
	for (const entry& item : entries)
	{
		if (item.info.type == "Folder")
			return fail(asset_browser::operation_error::unsupported,
				"folders are managed by the host database");
		if (item.info.name == "Ghost.mesh")
			return fail(asset_browser::operation_error::read_only,
				"Ghost.mesh is marked read-only");
	}

	const auto before_dirs = asset_directories;
	const auto before_assets = assets;

	auto capture_command = [this, &before_dirs, &before_assets, result](
		const std::map<object_id, std::map<std::string, std::string>>*
			props_before = nullptr,
		const std::map<object_id, std::map<std::string, std::string>>*
			props_after = nullptr)
	{
		const auto after_dirs = asset_directories;
		const auto after_assets = assets;
		result->undoable = true;
		result->undo = [this, before_dirs, before_assets, props_before]() {
			asset_directories = before_dirs;
			assets = before_assets;
			if (props_before)
			{
				for (const auto& entry : *props_before)
				{
					auto object = scene.objects.find(entry.first);
					if (object != scene.objects.end())
						object->second.props = entry.second;
				}
			}
			if (shell)
				shell->set_status("undid asset operation");
			return true;
		};
		result->redo = [this, after_dirs, after_assets, props_after]() {
			asset_directories = after_dirs;
			assets = after_assets;
			if (props_after)
			{
				for (const auto& entry : *props_after)
				{
					auto object = scene.objects.find(entry.first);
					if (object != scene.objects.end())
						object->second.props = entry.second;
				}
			}
			if (shell)
				shell->set_status("redid asset operation");
			return true;
		};
	};

	switch (request.kind)
	{
	case asset_browser::operation::rename:
	{
		if (entries.size() != 1)
			return fail(asset_browser::operation_error::invalid_name,
				"rename expects exactly one asset");
		const std::string clean = request.name;
		if (clean.empty() || clean.find_first_of("/\\") != std::string::npos)
			return fail(asset_browser::operation_error::invalid_name,
				"name cannot be empty or contain path separators");
		const entry& item = entries.front();
		if (clean == item.info.name)
			return true;
		auto existing = assets.find(clean);
		if (existing != assets.end() && existing->second.name != item.info.name)
			return fail(asset_browser::operation_error::conflict,
				"an asset named '" + clean + "' already exists");
		std::map<object_id, std::map<std::string, std::string>> props_before_map;
		for (const auto& object : scene.objects)
			props_before_map[object.first] = object.second.props;

		auto directory = asset_directories.find(item.path_id);
		if (directory == asset_directories.end())
			return fail(asset_browser::operation_error::not_found,
				"directory " + item.path_id + " no longer exists");
		auto slot = std::find_if(directory->second.items.begin(),
			directory->second.items.end(),
			[&](const asset_info& info) { return info.id == item.info.id; });
		if (slot == directory->second.items.end())
			return fail(asset_browser::operation_error::not_found,
				"asset disappeared from its directory");
		assets.erase(item.info.name);
		slot->name = clean;
		assets[clean] = *slot;
		rename_asset_references(item.info.name, clean);
		result->select.push_back(item.info.id);

		std::map<object_id, std::map<std::string, std::string>> props_after_map;
		for (const auto& object : scene.objects)
			props_after_map[object.first] = object.second.props;
		capture_command(&props_before_map, &props_after_map);
		return true;
	}
	case asset_browser::operation::remove:
	{
		for (const entry& item : entries)
		{
			const std::string users = asset_user_list(item.info.name);
			if (!users.empty())
				return fail(asset_browser::operation_error::in_use,
					"'" + item.info.name + "' is used by " + users);
		}
		for (const entry& item : entries)
			remove_asset(item.path_id, item.info.name);
		capture_command();
		return true;
	}
	case asset_browser::operation::duplicate:
	{
		for (const entry& item : entries)
		{
			asset_info copy = item.info;
			copy.name = unique_asset_name(item.info.name);
			copy.id = next_asset++;
			add_asset(item.path_id, copy);
			result->created.push_back(copy.id);
			result->select.push_back(copy.id);
		}
		capture_command();
		return true;
	}
	case asset_browser::operation::move:
	{
		if (request.target_path_id.empty() ||
			request.target_path_id == request.path_id)
			return fail(asset_browser::operation_error::invalid_target,
				"choose a different destination folder");
		auto target = asset_directories.find(request.target_path_id);
		if (target == asset_directories.end())
			return fail(asset_browser::operation_error::invalid_target,
				"destination folder no longer exists");
		for (const entry& item : entries)
		{
			for (const asset_info& existing : target->second.items)
			{
				if (existing.name == item.info.name)
					return fail(asset_browser::operation_error::conflict,
						"'" + item.info.name +
						"' already exists in the destination folder");
			}
		}
		for (const entry& item : entries)
		{
			remove_asset(item.path_id, item.info.name);
			add_asset(request.target_path_id, item.info);
		}
		capture_command();
		return true;
	}
	case asset_browser::operation::reimport:
	{
		if (entries.size() == 1 && entries.front().info.name == "Broken.mesh")
			return fail(asset_browser::operation_error::io_error,
				"Broken.mesh failed to decode; the source file is corrupt");
		/* Reimport only refreshes derived data and intentionally serves as the
		 * demo's non-undoable operation. */
		result->select = request.items;
		result->message = "refreshed from disk; no undo snapshot";
		return true;
	}
	}
	return fail(asset_browser::operation_error::unsupported,
		"unhandled asset operation");
}

std::vector<asset_browser::asset_dependency> editor_state::asset_dependencies(
	vgui_item_id item) const
{
	std::vector<asset_browser::asset_dependency> deps;
	std::string path_id;
	asset_info info;
	if (!locate_asset(item, &path_id, &info))
		return deps;
	for (const auto& entry : scene.objects)
	{
		bool used = false;
		for (const auto& prop : entry.second.props)
		{
			if (prop.second == info.name)
			{
				used = true;
				break;
			}
		}
		if (!used)
			continue;
		asset_browser::asset_dependency dep;
		dep.name = entry.second.name;
		dep.type = "Scene Object";
		dep.path_id = "scene";
		deps.push_back(std::move(dep));
	}
	return deps;
}

std::vector<asset_browser::asset_move_target> editor_state::asset_move_targets() const
{
	std::vector<asset_browser::asset_move_target> targets;
	for (const auto& directory : asset_directories)
	{
		asset_browser::asset_move_target target;
		for (std::size_t i = 0; i < directory.second.path.size(); ++i)
		{
			if (i)
				target.label += " / ";
			target.label += directory.second.path[i].label;
		}
		if (target.label.empty())
			target.label = directory.first;
		target.path_id = directory.first;
		targets.push_back(std::move(target));
	}
	return targets;
}

/* 类型图标:2x2 纯色 CPU 纹理,按类型着色(无外部资源)。 */
static vgui_texture* make_type_texture(vgui_context* ui, uint32_t color)
{
	uint32_t pixels[4] = { color, color, color, color };
	vgui_texture_desc desc = {};
	desc.width = 2;
	desc.height = 2;
	desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	desc.pixels = pixels;
	return vgui_texture_create(ui, &desc);
}

/* A05 缩略图加载器:在后台线程生成 16x16 棋盘格 CPU 像素。
 * "Broken.mesh" 前两次故意失败,第三次成功,用来演示自动重试。 */
static bool demo_thumbnail_failure(const std::string& name)
{
	if (name != "Broken.mesh")
		return false;
	static std::mutex mutex;
	static std::map<std::string, int> attempts;
	std::lock_guard<std::mutex> lock(mutex);
	return ++attempts[name] <= 2;
}

static std::filesystem::path demo_thumbnail_file(const std::string& key)
{
	const std::size_t hash = std::hash<std::string>{}(key);
	return std::filesystem::temp_directory_path() /
		"vgui_game_editor_thumbs" / (std::to_string(hash) + ".thumb");
}

static void render_demo_thumbnail(const thumbnail_cache::request& req,
	thumbnail_cache::image* out)
{
	const int size = 16;
	out->width = size;
	out->height = size;
	out->stride = size * 4;
	out->format = VGUI_TEXTURE_FORMAT_RGBA8;
	out->pixels.resize((std::size_t)size * size * 4u);

	uint32_t hash = 2166136261u;
	for (unsigned char ch : req.name)
		hash = (hash ^ ch) * 16777619u;
	const int cell = 2 + (int)(hash % 4);
	const int shine = 18 + (int)(hash % 13);
	const vgui_color base = editor_state::asset_base_color(req.type);
	const vgui_color accent = editor_state::asset_accent_color(req.type);

	for (int y = 0; y < size; ++y)
	{
		for (int x = 0; x < size; ++x)
		{
			const bool checker = ((x / cell) + (y / cell)) % 2 == 0;
			const bool highlight = x + y >= shine && x + y <= shine + 4;
			const vgui_color color = highlight ? 0xFFFFFFFFu
				: (checker ? base : accent);
			unsigned char* p = out->pixels.data() +
				((std::size_t)y * size + x) * 4u;
			p[0] = (unsigned char)((color >> 16) & 0xFF);
			p[1] = (unsigned char)((color >> 8) & 0xFF);
			p[2] = (unsigned char)(color & 0xFF);
			p[3] = (unsigned char)((color >> 24) & 0xFF);
		}
	}
}

static bool load_demo_thumbnail(const thumbnail_cache::request& req,
	thumbnail_cache::image* out)
{
	/* 模拟真实解码/采样耗时,让占位与取消在演示里可见。 */
	std::this_thread::sleep_for(std::chrono::milliseconds(24));
	if (demo_thumbnail_failure(req.name))
	{
		out->error = "simulated corrupt thumbnail";
		return false;
	}
	render_demo_thumbnail(req, out);
	return true;
}

static bool read_demo_thumbnail_disk(const thumbnail_cache::request& req,
	thumbnail_cache::image* out)
{
	if (req.name == "Broken.mesh")
		return false;	/* 每次运行都演示一次失败重试 */
	try
	{
		std::ifstream in(demo_thumbnail_file(req.key), std::ios::binary);
		if (!in)
			return false;
		std::int32_t header[4] = {};
		in.read(reinterpret_cast<char*>(header), sizeof(header));
		if (!in || header[0] <= 0 || header[1] <= 0 || header[2] <= 0 ||
			header[0] > 4096 || header[1] > 4096 ||
			header[3] < 0 || header[3] > (std::int32_t)VGUI_TEXTURE_FORMAT_BGRA8_SRGB)
			return false;
		const std::size_t bytes = (std::size_t)header[2] *
			(std::size_t)header[1];
		if (bytes == 0 || bytes > 4u * 1024u * 1024u)
			return false;
		out->width = header[0];
		out->height = header[1];
		out->stride = header[2];
		out->format = (vgui_texture_format)header[3];
		out->pixels.resize(bytes);
		in.read(reinterpret_cast<char*>(out->pixels.data()),
			(std::streamsize)bytes);
		return (bool)in;
	}
	catch (...)
	{
		return false;
	}
}

static bool write_demo_thumbnail_disk(const thumbnail_cache::request& req,
	const thumbnail_cache::image& img)
{
	if (req.name == "Broken.mesh")
		return false;
	try
	{
		const std::filesystem::path file = demo_thumbnail_file(req.key);
		std::filesystem::create_directories(file.parent_path());
		std::ofstream out(file, std::ios::binary | std::ios::trunc);
		if (!out)
			return false;
		const std::int32_t header[4] = { img.width, img.height, img.stride,
			(std::int32_t)img.format };
		out.write(reinterpret_cast<const char*>(header), sizeof(header));
		out.write(reinterpret_cast<const char*>(img.pixels.data()),
			(std::streamsize)img.pixels.size());
		return (bool)out;
	}
	catch (...)
	{
		return false;
	}
}

/* A03 预览加载器在后台线程运行:只读请求与静态数据,绝不调用 vgui。 */
static asset_preview::image_data make_preview_image(int size, vgui_color base,
	vgui_color accent, bool checker)
{
	asset_preview::image_data image;
	image.width = size;
	image.height = size;
	image.stride = size * 4;
	image.format = VGUI_TEXTURE_FORMAT_RGBA8;
	image.pixels.resize((std::size_t)size * (std::size_t)size * 4u);
	const unsigned br = (base >> 16) & 0xFF, bg = (base >> 8) & 0xFF, bb = base & 0xFF;
	const unsigned ar = (accent >> 16) & 0xFF, ag = (accent >> 8) & 0xFF, ab = accent & 0xFF;
	for (int y = 0; y < size; ++y)
	{
		for (int x = 0; x < size; ++x)
		{
			float t = (float)(x + y) / (float)(size * 2);
			unsigned r = (unsigned)(br + (ar - br) * t);
			unsigned g = (unsigned)(bg + (ag - bg) * t);
			unsigned b = (unsigned)(bb + (ab - bb) * t);
			if (checker && (((x / 8) + (y / 8)) & 1))
			{
				r = (r + 235u) / 2u;
				g = (g + 235u) / 2u;
				b = (b + 235u) / 2u;
			}
			const float dx = (float)x - (float)size * 0.5f;
			const float dy = (float)y - (float)size * 0.5f;
			const float dist = std::sqrt(dx * dx + dy * dy);
			if (dist < (float)size * 0.27f)
			{
				r = (r + 255u) / 2u;
				g = (g + 255u) / 2u;
				b = (b + 255u) / 2u;
			}
			const std::size_t p = ((std::size_t)y * (std::size_t)size + (std::size_t)x) * 4u;
			image.pixels[p] = (unsigned char)std::min(255u, r);
			image.pixels[p + 1] = (unsigned char)std::min(255u, g);
			image.pixels[p + 2] = (unsigned char)std::min(255u, b);
			image.pixels[p + 3] = 255;
		}
	}
	return image;
}

static bool load_demo_preview(const asset_preview::request& req,
	asset_preview::data* out)
{
	if (!out)
		return false;
	using kind = asset_preview::preview_kind;
	out->name = req.name;
	out->type = req.type;

	if (req.type == "Folder")
	{
		out->kind = kind::none;
		out->detail = "Folder";
		out->fields.push_back({ "Type", "Folder" });
		out->fields.push_back({ "Open", "Double-click" });
		return true;
	}

	if (req.name == "Broken.mesh")
	{
		out->kind = kind::model;
		out->error = "Corrupt mesh header (0x0BADC0DE)";
		out->fields.push_back({ "Error", out->error });
		out->fields.push_back({ "Hint", "Re-import or repair the file" });
		return false;
	}

	if (req.type == "Texture")
	{
		/* Deliberately slow enough to show the loading state without blocking
		 * the editor thread. */
		std::this_thread::sleep_for(std::chrono::milliseconds(90));
		const bool checker = req.name == "checker.png";
		out->kind = kind::image;
		out->detail = "RGBA8 texture";
		out->accent = checker ? 0xFFC8A050u : 0xFF6CC878u;
		out->secondary = checker ? 0xFF705820u : 0xFF327E42u;
		out->image = make_preview_image(96,
			checker ? 0xFFC8A050u : 0xFF6CC878u,
			checker ? 0xFF705820u : 0xFF327E42u, checker);
		out->fields.push_back({ "Size", "96 x 96" });
		out->fields.push_back({ "Format", "RGBA8" });
		out->fields.push_back({ "Filter", "Linear / repeat" });
		return true;
	}

	if (req.type == "Mesh")
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(60));
		out->kind = kind::model;
		const bool sphere = req.name == "Sphere.mesh";
		out->detail = sphere ? "Sphere · 482 tris" : "Static mesh · 12 tris";
		out->accent = sphere ? 0xFF6E9ED8u : 0xFFC08A4Eu;
		out->secondary = sphere ? 0xFF355C8Cu : 0xFF7A5428u;
		out->fields.push_back({ "Vertices", sphere ? "242" : "8" });
		out->fields.push_back({ "Triangles", sphere ? "482" : "12" });
		out->fields.push_back({ "Bounds", sphere ? "1.0 x 1.0 x 1.0" : "1.0 x 1.0 x 1.0" });
		out->fields.push_back({ "Material", "Steel.mat" });
		return true;
	}

	if (req.type == "Material")
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(70));
		out->kind = kind::material;
		out->detail = "PBR material";
		out->accent = 0xFF8FA8C8u;
		out->secondary = 0xFF3A4658u;
		out->swatches = { 0xFF8FA8C8u, 0xFF3A4658u, 0xFFE0B040u, 0xFF202830u };
		out->fields.push_back({ "Shader", "Standard PBR" });
		out->fields.push_back({ "Metallic", "0.85" });
		out->fields.push_back({ "Roughness", "0.28" });
		out->fields.push_back({ "Textures", "albedo, normal, orm" });
		return true;
	}

	out->kind = kind::none;
	out->detail = "No preview available";
	out->fields.push_back({ "Type", req.type.empty() ? std::string("-") : req.type });
	return true;
}

//---------------------------------------------------------------------------
// V03: 示例级拾取——射线/AABB/投影数学留在宿主，kit 只负责手势与选择同步
//---------------------------------------------------------------------------

static glm::vec3 to_glm(const camera_vec3& value)
{
	return glm::vec3(value.x, value.y, value.z);
}

static camera_vec3 from_glm(const glm::vec3& value)
{
	return { value.x, value.y, value.z };
}

static const scene_object* find_scene_object(object_id id)
{
	auto it = g.scene.objects.find(id);
	return it == g.scene.objects.end() ? nullptr : &it->second;
}

static editor_transform::transform object_transform(const scene_object& object)
{
	editor_transform::transform transform;
	transform.position = object.position;
	transform.rotation = object.rotation;
	transform.scale = object.scale;
	return transform;
}

static void write_object_transform(scene_object& object,
	const editor_transform::transform& transform)
{
	object.position = transform.position;
	object.rotation = transform.rotation;
	object.scale = transform.scale;
}

static void content_size(int* width, int* height)
{
	int w = 1, h = 1;
	if (g.shell)
	{
		float cx = 0, cy = 0, cw = 0, ch = 0;
		g.shell->viewport().get_content_rect(&cx, &cy, &cw, &ch);
		w = std::max(1, (int)std::lround(cw));
		h = std::max(1, (int)std::lround(ch));
	}
	if (width)
		*width = w;
	if (height)
		*height = h;
}

/* Content-local screen point -> world ray.  V03/V05 share the same camera
 * math; only the input structs differ. */
static bool screen_ray(float x, float y, int width, int height,
	glm::vec3* origin, glm::vec3* direction)
{
	if (!g.shell || !origin || !direction || width <= 0 || height <= 0)
		return false;
	const viewport_camera& camera = g.shell->camera();
	const camera_state state = camera.get_state();
	const float nx = (x / (float)width) * 2.0f - 1.0f;
	const float ny = 1.0f - (y / (float)height) * 2.0f;
	const float tan_half = std::tan(glm::radians(state.fov_deg) * 0.5f);
	const float aspect = (float)width / (float)height;
	*origin = to_glm(camera.position());
	*direction = glm::normalize(to_glm(camera.forward()) +
		to_glm(camera.right()) * (nx * tan_half * aspect) +
		to_glm(camera.up()) * (ny * tan_half));
	return true;
}

static bool viewport_ray(const selection_point_query& query, glm::vec3* origin,
	glm::vec3* direction)
{
	return screen_ray(query.x, query.y, query.width, query.height, origin,
		direction);
}

/* Ray/box in the object's local space, so rotated/scaled cubes still pick
 * accurately.  Returns the entry distance for nearest-hit ordering. */
static bool ray_box_distance(const glm::vec3& origin,
	const glm::vec3& direction, const editor_transform::transform& transform,
	float* out_distance)
{
	constexpr float kHalfExtent = 1.0f;
	const glm::mat4 inverse = glm::inverse(
		editor_transform::matrix(transform));
	const glm::vec3 local_origin = glm::vec3(inverse *
		glm::vec4(origin, 1.0f));
	const glm::vec3 local_direction = glm::vec3(inverse *
		glm::vec4(direction, 0.0f));

	float t_min = -1e30f;
	float t_max = 1e30f;
	for (int axis = 0; axis < 3; ++axis)
	{
		const float o = local_origin[axis];
		const float d = local_direction[axis];
		if (std::fabs(d) < 1e-8f)
		{
			if (o < -kHalfExtent || o > kHalfExtent)
				return false;
			continue;
		}
		float t1 = (-kHalfExtent - o) / d;
		float t2 = (kHalfExtent - o) / d;
		if (t1 > t2)
			std::swap(t1, t2);
		t_min = std::max(t_min, t1);
		t_max = std::min(t_max, t2);
		if (t_min > t_max)
			return false;
	}
	if (t_max < 0.0f)
		return false;
	if (out_distance)
		*out_distance = t_min > 0.0f ? t_min : 0.0f;
	return true;
}

static bool camera_matrices(const camera_state& state, int width, int height,
	glm::mat4* view, glm::mat4* projection)
{
	if (!g.shell || !view || !projection || width <= 0 || height <= 0)
		return false;
	const viewport_camera& camera = g.shell->camera();
	*view = glm::lookAt(to_glm(camera.position()), to_glm(state.target),
		glm::vec3(0.0f, 1.0f, 0.0f));
	*projection = glm::perspectiveRH_ZO(glm::radians(state.fov_deg),
		(float)width / (float)height, 0.1f, 100.0f);
	return true;
}

static bool project_screen(const glm::mat4& mvp, int width, int height,
	const glm::vec3& world, float* sx, float* sy)
{
	if (!sx || !sy || width <= 0 || height <= 0)
		return false;
	const glm::vec4 clip = mvp * glm::vec4(world, 1.0f);
	if (clip.w <= 1e-4f)
		return false;
	*sx = ((clip.x / clip.w) * 0.5f + 0.5f) * (float)width;
	*sy = (1.0f - ((clip.y / clip.w) * 0.5f + 0.5f)) * (float)height;
	return std::isfinite(*sx) && std::isfinite(*sy);
}

static bool project_box(const camera_state& state, int width, int height,
	const editor_transform::transform& transform, glm::vec4* out)
{
	if (!out)
		return false;
	glm::mat4 view(1.0f), projection(1.0f);
	if (!camera_matrices(state, width, height, &view, &projection))
		return false;
	const glm::mat4 mvp = projection * view;
	const glm::mat4 model = editor_transform::matrix(transform);
	constexpr float kHalfExtent = 1.0f;
	float min_x = 1e30f, min_y = 1e30f;
	float max_x = -1e30f, max_y = -1e30f;
	for (int i = 0; i < 8; ++i)
	{
		const glm::vec3 corner((i & 1) ? kHalfExtent : -kHalfExtent,
			(i & 2) ? kHalfExtent : -kHalfExtent,
			(i & 4) ? kHalfExtent : -kHalfExtent);
		const glm::vec3 world = glm::vec3(model * glm::vec4(corner, 1.0f));
		float sx = 0.0f, sy = 0.0f;
		if (!project_screen(mvp, width, height, world, &sx, &sy))
			return false;
		min_x = std::min(min_x, sx);
		max_x = std::max(max_x, sx);
		min_y = std::min(min_y, sy);
		max_y = std::max(max_y, sy);
	}
	*out = glm::vec4(min_x, min_y, max_x, max_y);
	return true;
}

static bool project_world(const camera_vec3& world, float* x, float* y)
{
	if (!g.shell)
		return false;
	int width = 0, height = 0;
	content_size(&width, &height);
	const camera_state state = g.shell->camera().get_state();
	glm::mat4 view(1.0f), projection(1.0f);
	if (!camera_matrices(state, width, height, &view, &projection))
		return false;
	return project_screen(projection * view, width, height, to_glm(world),
		x, y);
}

static bool gizmo_ray_at(float x, float y, gizmo_ray* out)
{
	if (!out)
		return false;
	int width = 0, height = 0;
	content_size(&width, &height);
	glm::vec3 origin(0.0f), direction(0.0f);
	if (!screen_ray(x, y, width, height, &origin, &direction))
		return false;
	out->origin = from_glm(origin);
	out->direction = from_glm(direction);
	return true;
}

/* V06: absolute cursor point -> ground-plane drop position.  The returned
 * point is the object centre one unit above the grid plane, so the cube proxy
 * sits on the ground. */
static bool viewport_drop_point(float x, float y, camera_vec3* out)
{
	if (!g.shell || !out)
		return false;
	float wx = 0, wy = 0, ww = 0, wh = 0;
	vgui_widget_get_rect(g.shell->viewport().widget(), &wx, &wy, &ww, &wh);
	(void)ww;
	(void)wh;
	float ox = 1.0f, oy = 1.0f, cw = 0.0f, ch = 0.0f;
	g.shell->viewport().get_content_rect(&ox, &oy, &cw, &ch);
	const int width = std::max(1, (int)std::lround(cw));
	const int height = std::max(1, (int)std::lround(ch));
	glm::vec3 origin(0.0f), direction(0.0f);
	if (!screen_ray(x - wx - ox, y - wy - oy, width, height, &origin,
		&direction))
		return false;
	const float plane_y = g.shell->grid().plane_height();
	if (!(direction.y < -1e-4f))
		return false;
	const float t = (plane_y - origin.y) / direction.y;
	if (!(t > 0.0f) || !std::isfinite(t))
		return false;
	const glm::vec3 hit = origin + direction * t;
	if (!std::isfinite(hit.x) || !std::isfinite(hit.z))
		return false;
	*out = { hit.x, plane_y + 1.0f, hit.z };
	return true;
}

static void update_drop_preview()
{
	const std::string previous_asset = g.drop_preview_asset;
	g.drop_preview_active = false;
	g.drop_preview_asset.clear();
	g.drop_preview_type.clear();
	if (!g.shell)
		return;
	float x = 0.0f, y = 0.0f;
	drag_payload payload;
	if (!g.shell->viewport().drop_hover(&x, &y, &payload) ||
		payload.kind != drag_payload_kind::asset)
		return;
	const asset_info* info = g.find_asset(payload.id);
	camera_vec3 point;
	if (!info || !viewport_drop_point(x, y, &point))
		return;
	if (previous_asset != payload.id)
		g.shell->set_status("drop " + payload.id + " (" + info->type + ")");
	g.drop_preview_active = true;
	g.drop_preview_position = point;
	g.drop_preview_asset = payload.id;
	g.drop_preview_type = info->type;
}

static object_id pick_object_at(const selection_point_query& query)
{
	if (!g.shell)
		return invalid_object;
	glm::vec3 origin(0.0f);
	glm::vec3 direction(0.0f);
	if (!viewport_ray(query, &origin, &direction))
		return invalid_object;

	object_id best = invalid_object;
	float best_distance = 1e30f;
	for (const auto& entry : g.scene.objects)
	{
		const scene_object& object = entry.second;
		if (!object.renderable || !object.visible)
			continue;
		float distance = 0.0f;
		if (ray_box_distance(origin, direction, object_transform(object),
			&distance) && distance < best_distance)
		{
			best = entry.first;
			best_distance = distance;
		}
	}
	if (best != invalid_object)
		g.shell->set_status("picked " + g.scene.objects[best].name);
	return best;
}

static std::vector<object_id> pick_objects_in_box(const selection_box_query& query)
{
	std::vector<object_id> out;
	if (!g.shell)
		return out;
	const camera_state state = g.shell->camera().get_state();
	for (const auto& entry : g.scene.objects)
	{
		const scene_object& object = entry.second;
		if (!object.renderable || !object.visible)
			continue;
		glm::vec4 box(0.0f);
		if (!project_box(state, query.width, query.height,
			object_transform(object), &box))
			continue;
		if (box.x >= query.x1 || box.z <= query.x0 ||
			box.y >= query.y1 || box.w <= query.y0)
			continue;
		out.push_back(entry.first);
	}
	if (!out.empty())
		g.shell->set_status("box selected " + std::to_string(out.size()) +
			" object(s)");
	return out;
}

static std::vector<selection_box> highlight_selection(
	const std::vector<object_id>& ids)
{
	std::vector<selection_box> out;
	if (!g.shell)
		return out;
	int width = 0, height = 0;
	content_size(&width, &height);
	const camera_state state = g.shell->camera().get_state();
	for (object_id id : ids)
	{
		const scene_object* object = find_scene_object(id);
		if (!object || !object->renderable || !object->visible)
			continue;
		glm::vec4 box(0.0f);
		if (!project_box(state, width, height, object_transform(*object),
			&box))
			continue;
		selection_box item;
		item.id = id;
		item.x = box.x;
		item.y = box.y;
		item.width = box.z - box.x;
		item.height = box.w - box.y;
		out.push_back(item);
	}
	return out;
}

//---------------------------------------------------------------------------
// V05/V07: 平移/旋转/缩放 Gizmo——kit 负责手势/绘制，宿主提供帧、投影、
// 射线与命令栈；所有变换结果写回同一份场景数据，属性面板只读取该数据。
//---------------------------------------------------------------------------

static gizmo_frame gizmo_frame_for_selection()
{
	gizmo_frame frame;
	if (!g.shell || !g.context)
		return frame;
	const std::vector<object_id>& ids = g.context->selection_ids();
	if (ids.empty())
		return frame;

	camera_vec3 center{};
	int count = 0;
	for (object_id id : ids)
	{
		const scene_object* object = find_scene_object(id);
		if (!object)
			continue;
		center.x += object->position.x;
		center.y += object->position.y;
		center.z += object->position.z;
		++count;
	}
	if (!count)
		return frame;
	center.x /= (float)count;
	center.y /= (float)count;
	center.z /= (float)count;

	object_id primary = g.context->selection() != invalid_object
		? g.context->selection() : ids.front();
	const scene_object* primary_object = find_scene_object(primary);
	const gizmo_space space = g.shell->gizmo().space();

	frame.valid = true;
	frame.origin = center;
	frame.screen_length = 80.0f;

	if (space == gizmo_space::screen)
	{
		/* Screen space: the rings face the camera; axis[2] is the view
		 * direction (back), keeping right/up/back right-handed. */
		const viewport_camera& camera = g.shell->camera();
		frame.axis[0] = camera.right();
		frame.axis[1] = camera.up();
		frame.axis[2] = from_glm(-to_glm(camera.forward()));
		return frame;
	}

	glm::quat orientation(1.0f, 0.0f, 0.0f, 0.0f);
	if (space == gizmo_space::local && primary_object)
		orientation = primary_object->rotation;
	else if (space == gizmo_space::parent && primary_object &&
		primary_object->parent != invalid_object)
	{
		if (const scene_object* parent =
			find_scene_object(primary_object->parent))
			orientation = parent->rotation;
	}
	orientation = glm::normalize(orientation);
	frame.axis[0] = from_glm(orientation * glm::vec3(1.0f, 0.0f, 0.0f));
	frame.axis[1] = from_glm(orientation * glm::vec3(0.0f, 1.0f, 0.0f));
	frame.axis[2] = from_glm(orientation * glm::vec3(0.0f, 0.0f, 1.0f));
	return frame;
}

static std::map<object_id, editor_transform::transform>
capture_selected_transforms()
{
	std::map<object_id, editor_transform::transform> out;
	if (!g.context)
		return out;
	for (object_id id : g.context->selection_ids())
	{
		const scene_object* object = find_scene_object(id);
		if (object)
			out[id] = object_transform(*object);
	}
	return out;
}

static void apply_transform_map(
	const std::map<object_id, editor_transform::transform>& transforms)
{
	for (const auto& entry : transforms)
	{
		auto it = g.scene.objects.find(entry.first);
		if (it != g.scene.objects.end())
			write_object_transform(it->second, entry.second);
	}
	if (g.shell)
		g.shell->properties().refresh();
}

static void apply_gizmo_delta(
	const std::map<object_id, editor_transform::transform>& base,
	const gizmo_transform& delta)
{
	for (const auto& entry : base)
	{
		auto it = g.scene.objects.find(entry.first);
		if (it == g.scene.objects.end())
			continue;
		editor_transform::transform transform = entry.second;
		editor_transform::apply(delta, &transform);
		write_object_transform(it->second, transform);
	}
	if (g.shell)
		g.shell->properties().refresh();
}

static const char* gizmo_axis_name(gizmo_handle handle)
{
	switch (handle)
	{
	case gizmo_handle::rotate_x:
	case gizmo_handle::scale_x:
	case gizmo_handle::axis_x:
	case gizmo_handle::plane_yz:
		return "X";
	case gizmo_handle::rotate_y:
	case gizmo_handle::scale_y:
	case gizmo_handle::axis_y:
	case gizmo_handle::plane_zx:
		return "Y";
	case gizmo_handle::rotate_z:
	case gizmo_handle::scale_z:
	case gizmo_handle::axis_z:
	case gizmo_handle::plane_xy:
		return "Z";
	default:
		return "uniform";
	}
}

static void report_gizmo_commit(const gizmo_transform& delta)
{
	if (!g.shell)
		return;
	char text[160] = {};
	switch (delta.mode)
	{
	case gizmo_mode::translate:
		std::snprintf(text, sizeof(text),
			"translated %.2f %.2f %.2f", delta.translation.x,
			delta.translation.y, delta.translation.z);
		break;
	case gizmo_mode::rotate:
	{
		const float angle = std::sqrt(delta.rotation.x * delta.rotation.x +
			delta.rotation.y * delta.rotation.y +
			delta.rotation.z * delta.rotation.z) * 57.2957795f;
		std::snprintf(text, sizeof(text), "rotated %.1f deg around %s",
			angle, gizmo_axis_name(delta.handle));
		break;
	}
	case gizmo_mode::scale:
		if (delta.handle == gizmo_handle::scale_uniform)
			std::snprintf(text, sizeof(text), "scaled uniformly %.3f",
				delta.scale.x);
		else
			std::snprintf(text, sizeof(text), "scaled %s %.3f",
				gizmo_axis_name(delta.handle),
				delta.handle == gizmo_handle::scale_x ? delta.scale.x
					: delta.handle == gizmo_handle::scale_y ? delta.scale.y
					: delta.scale.z);
		break;
	}
	g.shell->set_status(text);
}

static void setup_gizmo()
{
	if (!g.shell || !g.context)
		return;
	viewport_gizmo& gizmo = g.shell->gizmo();
	gizmo.set_frame_provider(&gizmo_frame_for_selection);
	gizmo.set_projection(&project_world);
	gizmo.set_ray_provider(&gizmo_ray_at);
	gizmo.set_transform_handler([](gizmo_phase phase,
		const gizmo_transform& delta)
	{
		if (!g.shell || !g.context)
			return;
		switch (phase)
		{
		case gizmo_phase::begin:
			g.gizmo_before_transforms = capture_selected_transforms();
			g.gizmo_start_transforms = g.gizmo_before_transforms;
			break;
		case gizmo_phase::preview:
			apply_gizmo_delta(g.gizmo_start_transforms, delta);
			break;
		case gizmo_phase::commit:
		{
			apply_gizmo_delta(g.gizmo_start_transforms, delta);
			if (editor_transform::changed(delta) &&
				!g.gizmo_before_transforms.empty())
			{
				std::map<object_id, editor_transform::transform> before =
					g.gizmo_before_transforms;
				std::map<object_id, editor_transform::transform> after =
					capture_selected_transforms();
				const char* name = delta.mode == gizmo_mode::rotate
					? "Rotate"
					: delta.mode == gizmo_mode::scale ? "Scale"
					: "Translate";
				g.context->commands().push(
					std::make_unique<function_command>(name,
						[after]() { apply_transform_map(after); },
						[before]() { apply_transform_map(before); }));
			}
			report_gizmo_commit(delta);
			/* The command was pushed directly, so refresh Undo/Redo enabled
			 * state in the toolbar and menus. */
			g.shell->refresh_commands();
			break;
		}
		case gizmo_phase::cancel:
			apply_transform_map(g.gizmo_before_transforms);
			g.shell->set_status("gizmo cancelled");
			break;
		}
	});
}

static void setup_editor(vgui_context* ui)
{
	g.ui = ui;
	g.context = new editor_context(ui);
	g.shell = new editor_shell(*g.context);
	g.shell->build();
	g.shell->preview().set_load_handler(&load_demo_preview);

	/* V01: 视口表面——尺寸变化与跨边界拖拽/失焦取消的状态反馈。真实 3D FBO
	 * 由宿主按 resize 回调重建（见 phase0 示例），这里先验证控件的交互边界。 */
	g.shell->viewport().set_resize_listener([](int w, int h) {
		if (g.shell)
			g.shell->set_status("viewport surface " + std::to_string(w) +
				"x" + std::to_string(h));
	});
	g.shell->viewport().set_event_listener([](const vgui_event* event) -> bool {
		if (!g.shell || !event)
			return false;
		if (event->type == VGUI_EVENT_MOUSE_DOWN)
			g.shell->set_status("viewport: MMB pan / RMB orbit / wheel zoom / F frame");
		else if (event->type == VGUI_EVENT_CANCEL)
			g.shell->set_status("viewport: gesture cancelled (focus lost)");
		return false;
	});

	/* V02: 相机导航——F 取景当前选中对象；状态栏跟随相机状态。 */
	g.shell->camera().set_focus_provider([](camera_focus* out) -> bool {
		if (!out || !g.valid_selection())
			return false;
		const scene_object* object =
			find_scene_object(g.context->selection());
		if (!object)
			return false;
		out->center = object->position;
		const float extent = std::max({ object->scale.x, object->scale.y,
			object->scale.z, 0.25f });
		out->radius = 2.5f * extent;
		g.shell->set_status("camera: frame " + object->name);
		return true;
	});
	g.shell->camera().set_change_listener([] {
		if (!g.shell)
			return;
		const camera_state state = g.shell->camera().get_state();
		char text[128] = {};
		std::snprintf(text, sizeof(text),
			"camera yaw %.2f pitch %.2f dist %.2f",
			state.yaw, state.pitch, state.distance);
		g.shell->set_status(text);
	});

	/* V09: 第二视口从俯视角度观察同一场景，并拥有独立的轨道相机。 */
	{
		camera_state state = g.shell->preview_camera().get_state();
		state.yaw = 0.0f;
		state.pitch = 1.45f;
		state.distance = 9.0f;
		g.shell->preview_camera().set_state(state);
	}
	g.shell->preview_camera().set_change_listener([] {
		if (!g.shell)
			return;
		const camera_state state = g.shell->preview_camera().get_state();
		char text[128] = {};
		std::snprintf(text, sizeof(text),
			"preview camera yaw %.2f pitch %.2f dist %.2f",
			state.yaw, state.pitch, state.distance);
		g.shell->set_status(text);
	});

	/* V03: 左键拾取/框选与屏幕空间选中高亮；几何求交留在宿主。 */
	g.shell->picking().set_point_picker(&pick_object_at);
	g.shell->picking().set_box_picker(&pick_objects_in_box);
	g.shell->picking().set_highlight_provider(&highlight_selection);
	/* V05: 平移 Gizmo 的帧/投影/射线与命令栈接线。 */
	setup_gizmo();

	command_stack& commands = g.context->commands();
	outliner_view& outliner = g.shell->scene();
	outliner.set_command_stack(&commands);

	/* 初始场景:World { Camera, Light }, Terrain, Enemies { Slime, Bat }。 */
	const object_id world = g.scene.add("World", invalid_object);
	const object_id camera = g.scene.add("Camera", world);
	const object_id light = g.scene.add("Light", world);
	g.scene.add("Terrain", invalid_object);
	const object_id enemies = g.scene.add("Enemies", invalid_object);
	const object_id slime = g.scene.add("Slime", enemies);
	const object_id bat = g.scene.add("Bat", enemies);
	/* P08 演示:对象间值不同 → 多选时属性行进入混合态。 */
	g.scene.objects[camera].props["tint"] = "#FFFFFFFF";
	g.scene.objects[camera].props["mesh"] = "Cube.mesh";
	/* A06 依赖/占用演示:材质被相机使用,删除 Steel.mat 会被宿主拒绝。 */
	g.scene.objects[camera].props["material"] = "Steel.mat";
	g.scene.objects[light].props["tint"] = "#FFE0B040";
	g.scene.objects[slime].props["tint"] = "#FF60E060";
	g.scene.objects[slime].props["mesh"] = "Sphere.mesh";
	g.scene.objects[bat].props["tint"] = "#FF8060C0";
	/* V03: 视口里唯一可见的立方体对应一个可拾取对象。 */
	const object_id cube = g.scene.add("Cube", invalid_object);
	g.scene.objects[cube].props["mesh"] = "Cube.mesh";
	/* V05/V07: 立方体落在网格上，并带一点偏航角以区分局部/世界空间。 */
	g.scene.objects[cube].position = { 0.0f, 1.0f, 0.0f };
	g.scene.objects[cube].rotation = glm::angleAxis(0.55f,
		glm::vec3(0.0f, 1.0f, 0.0f));
	/* V06: 渲染/拾取集合由 renderable 标记驱动。 */
	g.scene.objects[cube].renderable = true;
	g.configure_table();
	g.configure_timeline(cube);
	g.configure_node_graph();
	g.configure_code();

	/* 类型图标:场景根(青)、容器组(红)、普通对象(灰蓝),2x2 纯色 CPU
	 * 纹理,不依赖外部资源。E02:虚拟 scene_source 按需返回图标,树不再为
	 * 每个节点保存一份行级图标。 */
	g.outliner_icon_scene = make_type_texture(ui, 0xFF40E0D0u);
	g.outliner_icon_group = make_type_texture(ui, 0xFFE06060u);
	g.outliner_icon_object = make_type_texture(ui, 0xFF7090C0u);
	g.outliner_scene_root = world;

	outliner_view::scene_source source;
	source.root_count = []() { return g.scene.roots.size(); };
	source.root_at = [](std::size_t index) {
		return index < g.scene.roots.size() ? g.scene.roots[index]
			: invalid_object;
	};
	source.child_count = [](object_id id) -> std::size_t {
		const auto it = g.scene.objects.find(id);
		return it == g.scene.objects.end() ? 0 : it->second.children.size();
	};
	source.child_at = [](object_id id, std::size_t index) -> object_id {
		const auto it = g.scene.objects.find(id);
		return it == g.scene.objects.end() ||
			index >= it->second.children.size()
			? invalid_object : it->second.children[index];
	};
	source.name = [](object_id id) {
		const auto it = g.scene.objects.find(id);
		return it == g.scene.objects.end() ? std::string() : it->second.name;
	};
	source.parent_of = [](object_id id) { return g.scene.parent_of(id); };
	source.icon = [](object_id id) -> vgui_texture* {
		const auto it = g.scene.objects.find(id);
		if (it == g.scene.objects.end())
			return nullptr;
		if (id == g.outliner_scene_root && !it->second.children.empty())
			return g.outliner_icon_scene;
		return it->second.children.empty() ? g.outliner_icon_object
			: g.outliner_icon_group;
	};
	outliner.set_scene_source(std::move(source));
	/* 初始结构只投影一次;之后移动/新建/删除走 scene_changed(),名称与
	 * 可见性/锁定编辑走 scene_row_changed()。 */
	g.rebuild_outliner();

	/* 移动:拒绝放进自己的子树。 */
	outliner.set_move_handler([&](object_id node, object_id parent,
		std::size_t index)
	{
		if (parent != invalid_object &&
			(g.scene.is_ancestor(node, parent) || node == parent))
			return false;
		g.scene.place(node, parent, index);
		g.rebuild_outliner();
		g.shell->set_status("moved object " + std::to_string(node));
		return true;
	});

	/* 重命名:空名/超长拒绝,重名追加后缀。 */
	outliner.set_rename_handler([&](object_id node, const std::string& name)
	{
		if (name.empty() || name.size() > 64)
			return false;
		g.scene.objects[node].name = name;
		g.refresh_outliner_row(node);
		return true;
	});

	/* O06 动作:新建/删除/复制/聚焦由宿主实现,可包命令。 */
	outliner.set_action_handler([&](outliner_view::action kind,
		const std::vector<object_id>& nodes)
	{
		switch (kind)
		{
		case outliner_view::action::new_child:
		{
			if (nodes.empty())
				return false;
			const object_id created = g.scene.add("New Object", nodes.front());
			g.rebuild_outliner();
			g.context->set_selection(created);
			g.shell->set_status("new child of " + std::to_string(nodes.front()));
			return true;
		}
		case outliner_view::action::duplicate:
		{
			if (nodes.empty())
				return false;
			const object_id src = nodes.front();
			const object_id parent = g.scene.parent_of(src);
			const object_id copy = g.scene.duplicate(src, parent);
			g.rebuild_outliner();
			g.context->set_selection(copy);
			g.shell->set_status("duplicated object " + std::to_string(src));
			return true;
		}
		case outliner_view::action::remove:
			/* S08: route Outliner deletes through the same undoable command
			 * used by Edit > Delete. */
			return g.delete_objects(nodes);
		case outliner_view::action::focus:
			g.shell->set_status("focus object " +
				(nodes.empty() ? std::string("-")
					: std::to_string(nodes.front())));
			return true;
		default:
			return false;
		}
	});

	/* 可见性/锁定反馈到状态栏,并写回宿主模型;行按钮由 outliner 就地
	 * 刷新(scene_row_changed),不重建整棵树。 */
	outliner.set_visibility_listener([](object_id id, bool visible) {
		auto it = g.scene.objects.find(id);
		if (it != g.scene.objects.end())
			it->second.visible = visible;
		g.refresh_table_row(id);
		g.shell->set_status(std::string(visible ? "show " : "hide ") +
			(it != g.scene.objects.end() ? it->second.name
				: std::to_string(id)));
	});
	outliner.set_lock_listener([](object_id id, bool locked) {
		auto it = g.scene.objects.find(id);
		if (it != g.scene.objects.end())
			it->second.locked = locked;
		g.refresh_table_row(id);
		g.shell->set_status(std::string(locked ? "lock " : "unlock ") +
			(it != g.scene.objects.end() ? it->second.name
				: std::to_string(id)));
	});

	/* ---- M2 属性编辑 dogfood:选中对象 → 类型化属性行 ---- */
	property_grid& props = g.shell->properties();
	props.set_command_stack(&commands);

	/* 资产表:query 解析;browse 用菜单做简易选择列表(popup 由核心
	 * 菜单承载,足够 MVP)。 */
	props.set_asset_query([](const std::string& id, const std::string&,
		property_grid::asset_info* out)
	{
		const asset_info* asset = g.find_asset(id);
		if (!asset)
			return false;
		out->name = asset->name;
		out->kind = asset->type;
		out->thumbnail = asset->thumbnail;
		return true;
	});
	/* A04:mesh 行只接受 Mesh 资产,悬停/落点反馈会明确拒绝其它类型。 */
	props.set_asset_filter_check([](const std::string& id,
		const std::string& filter)
	{
		const asset_info* asset = g.find_asset(id);
		if (!asset)
			return false;
		if (filter == "mesh")
			return asset->type == "Mesh";
		if (filter == "material")
			return asset->type == "Material";
		return true;
	});
	props.set_asset_browse_handler([ui](const std::string& current,
		const std::string& filter)
	{
		vgui_widget* menu = vgui_widget_create(ui, VGUI_MENU, nullptr);
		g.browse_assets.clear();
		const vgui_item_id none = vgui_menu_add_item(menu, "(None)");
		g.browse_assets[none] = "";
		for (const auto& entry : g.assets)
		{
			if (filter == "mesh" && entry.second.type != "Mesh")
				continue;
			if (filter == "material" && entry.second.type != "Material")
				continue;
			const vgui_item_id item = vgui_menu_add_item(menu,
				entry.first.c_str());
			g.browse_assets[item] = entry.first;
		}
		vgui_menu_on_activate(menu, [](vgui_widget*, vgui_item_id item, void*) {
			auto found = g.browse_assets.find(item);
			if (found == g.browse_assets.end())
				return;
			g.shell->properties().commit_property_value("mesh", found->second);
		}, nullptr);
		(void)current;
		vgui_menu_open(menu, 400.0f, 300.0f);
	});
	props.set_object_activated_handler([](object_id id) {
		g.context->set_selection(id);	/* 点击引用名跳转选择 */
	});
	props.set_missing_asset_handler([](const std::string& id,
		const std::string&)
	{
		g.shell->set_status("missing asset on " + id);
	});

	/* 多目标 getter/setter:Transform 读场景字段,其余值存在对象 props
	 * 里(name 特殊)。E02:只安装一次,选择切换时由 set_properties() 内联
	 * 读取,避免每次重建行时重新挂接回调。 */
	property_grid& props_grid = g.shell->properties();
	props_grid.set_multi_getter([](const std::string& pid, object_id obj)
		-> std::string
	{
		auto it = g.scene.objects.find(obj);
		if (it == g.scene.objects.end())
			return "";
		if (pid == "name")
			return it->second.name;
		if (pid == "position")
			return editor_transform::vec3_text(it->second.position);
		if (pid == "rotation")
			return editor_transform::euler_text(it->second.rotation);
		if (pid == "scale")
			return editor_transform::vec3_text(it->second.scale);
		auto pit = it->second.props.find(pid);
		return pit == it->second.props.end() ? "" : pit->second;
	});
	props_grid.set_multi_setter([](const std::string& pid, object_id obj,
		const std::string& value)
	{
		auto it = g.scene.objects.find(obj);
		if (it == g.scene.objects.end())
			return;
		if (pid == "position" || pid == "rotation" || pid == "scale")
		{
			camera_vec3 parsed;
			if (!editor_transform::parse_vec3(value, &parsed))
				return;
			if (pid == "position")
				it->second.position = parsed;
			else if (pid == "rotation")
				it->second.rotation =
					editor_transform::from_euler_degrees(parsed);
			else
				it->second.scale = {
					editor_transform::clamp_scale(parsed.x),
					editor_transform::clamp_scale(parsed.y),
					editor_transform::clamp_scale(parsed.z) };
			return;
		}
		if (pid == "name")
		{
			it->second.name = value;
			/* E02:批量重命名只刷新被改的行,树结构不变。 */
			g.refresh_outliner_row(it->first);
		}
		else
		{
			it->second.props[pid] = value;
		}
	});
	/* E02:change listener 同样只安装一次,选择切换不重新挂接。 */
	props_grid.set_change_listener([](const std::string& pid,
		const std::string& value)
	{
		/* 多目标模式写入走 multi_setter;这里只做状态反馈与
		 * 单选时的模型写回。 */
		object_id sel = g.context->selection();
		if (sel == invalid_object || !g.scene.objects.count(sel))
			return;
		if (pid == "position" || pid == "rotation" || pid == "scale" ||
			pid == "mesh" || pid == "target" || pid == "tint" ||
			pid == "idle_curve" || pid == "color_ramp")
		{
			g.shell->set_status(pid + " = " + (value.empty()
				? std::string("(none)") : value));
		}
	});

	/* 选中变化 → 重建属性行(名称/颜色/网格/目标)。 */
	/* 选中变化 → 重建属性行;Outliner 多选(P08)时进入多目标模式,
	 * 值不同的行显示混合态,提交批量写入所有选中对象。 */
	/* V03: 监听完整选择集——视口框选/Outliner 多选都走同一条路径。
	 * E02:set_properties() 按 id+type 复用行 widget,同 schema 的对象切换
	 * 不再 clear/add,滚动位置、分类折叠与正在编辑的输入框都保持。 */
	g.context->add_selection_set_listener([](const std::vector<object_id>& selection)
	{
		property_grid& grid = g.shell->properties();
		const object_id id = g.context->selection();

		std::vector<object_id> targets = selection;
		if (targets.size() <= 1 || !g.scene.objects.count(id))
			targets.clear();
		grid.set_multi_targets(targets);

		std::vector<property_desc> rows;
		if (id != invalid_object && g.scene.objects.count(id))
		{
			const scene_object& o = g.scene.objects[id];

			auto prop_of = [&](const std::string& pid,
				const std::string& fallback) -> std::string
			{
				auto it = g.scene.objects[id].props.find(pid);
				return it == g.scene.objects[id].props.end() ? fallback
					: it->second;
			};

			property_desc name;
			name.id = "name";
			name.label = "Name";
			name.type = property_type::text;
			name.value = o.name;
			name.category = "Object";
			name.default_value = o.name;
			name.has_default = true;
			rows.push_back(std::move(name));

			/* V07: Transform rows read the same scene state the gizmo writes, so a
			 * gizmo drag and a numeric edit converge on identical values. */
			property_desc position;
			position.id = "position";
			position.label = "Position";
			position.type = property_type::vector3;
			position.semantic = vector_semantic::position;
			position.value = editor_transform::vec3_text(o.position);
			position.category = "Transform";
			position.get_value = [oid = id]() -> std::string {
				auto it = g.scene.objects.find(oid);
				return it == g.scene.objects.end() ? std::string()
					: editor_transform::vec3_text(it->second.position);
			};
			position.set_value = [oid = id](const std::string& value) {
				camera_vec3 parsed;
				auto it = g.scene.objects.find(oid);
				if (it != g.scene.objects.end() &&
					editor_transform::parse_vec3(value, &parsed))
					it->second.position = parsed;
			};
			rows.push_back(std::move(position));

			property_desc rotation;
			rotation.id = "rotation";
			rotation.label = "Rotation";
			rotation.type = property_type::vector3;
			rotation.value = editor_transform::euler_text(o.rotation);
			rotation.category = "Transform";
			rotation.tooltip = "Euler degrees (XYZ)";
			rotation.get_value = [oid = id]() -> std::string {
				auto it = g.scene.objects.find(oid);
				return it == g.scene.objects.end() ? std::string()
					: editor_transform::euler_text(it->second.rotation);
			};
			rotation.set_value = [oid = id](const std::string& value) {
				camera_vec3 parsed;
				auto it = g.scene.objects.find(oid);
				if (it != g.scene.objects.end() &&
					editor_transform::parse_vec3(value, &parsed))
					it->second.rotation =
						editor_transform::from_euler_degrees(parsed);
			};
			rows.push_back(std::move(rotation));

			property_desc scale;
			scale.id = "scale";
			scale.label = "Scale";
			scale.type = property_type::vector3;
			scale.value = editor_transform::vec3_text(o.scale);
			scale.category = "Transform";
			scale.tooltip = "Per-axis scale";
			scale.get_value = [oid = id]() -> std::string {
				auto it = g.scene.objects.find(oid);
				return it == g.scene.objects.end() ? std::string()
					: editor_transform::vec3_text(it->second.scale);
			};
			scale.set_value = [oid = id](const std::string& value) {
				camera_vec3 parsed;
				auto it = g.scene.objects.find(oid);
				if (it != g.scene.objects.end() &&
					editor_transform::parse_vec3(value, &parsed))
				{
					it->second.scale = { editor_transform::clamp_scale(parsed.x),
						editor_transform::clamp_scale(parsed.y),
						editor_transform::clamp_scale(parsed.z) };
				}
			};
			rows.push_back(std::move(scale));

			property_desc color;
			color.id = "tint";
			color.label = "Tint";
			color.type = property_type::color;
			color.value = prop_of("tint", "#FFFFFFFF");
			color.category = "Rendering";
			color.tooltip = "Light tint (HSV picker)";
			rows.push_back(std::move(color));

			property_desc mesh;
			mesh.id = "mesh";
			mesh.label = "Mesh";
			mesh.type = property_type::asset;
			mesh.value = prop_of("mesh", "");
			mesh.asset_filter = "mesh";
			mesh.category = "Rendering";
			mesh.tooltip = "Drag from ASSETS or use ...";
			/* A04:拖放/浏览提交写回宿主模型;undo/redo 经同一 setter 同步。 */
			mesh.set_value = [oid = id](const std::string& value) {
				auto it = g.scene.objects.find(oid);
				if (it != g.scene.objects.end())
					it->second.props["mesh"] = value;
			};
			rows.push_back(std::move(mesh));

			property_desc target;
			target.id = "target";
			target.label = "Target";
			target.type = property_type::object_ref;
			target.value = prop_of("target", "");
			target.category = "AI";
			target.tooltip = "Click the name to select";
			rows.push_back(std::move(target));

			/* P09:曲线 / 渐变自定义编辑器。行内显示紧凑预览,点击打开
			 * popup;预览与 popup 共用同一撤销记录。 */
			property_desc idle_curve;
			idle_curve.id = "idle_curve";
			idle_curve.label = "Idle Curve";
			idle_curve.type = property_type::curve;
			idle_curve.value = prop_of("idle_curve",
				"cubic;0,0,0,0;0.5,1,0,0;1,0,0,0");
			idle_curve.category = "Animation";
			idle_curve.tooltip = "Double-click the graph to add keys; edit tangents";
			idle_curve.set_value = [oid = id](const std::string& value) {
				auto it = g.scene.objects.find(oid);
				if (it != g.scene.objects.end())
					it->second.props["idle_curve"] = value;
			};
			rows.push_back(std::move(idle_curve));

			property_desc color_ramp;
			color_ramp.id = "color_ramp";
			color_ramp.label = "Color Ramp";
			color_ramp.type = property_type::gradient;
			color_ramp.value = prop_of("color_ramp",
				"0,#FF6A00;0.5,#FFD000;1,#FFFFFF");
			color_ramp.category = "Rendering";
			color_ramp.tooltip = "Drag stops, double-click to add, apply presets";
			color_ramp.set_value = [oid = id](const std::string& value) {
				auto it = g.scene.objects.find(oid);
				if (it != g.scene.objects.end())
					it->second.props["color_ramp"] = value;
			};
			rows.push_back(std::move(color_ramp));
		}

		/* 同 schema 时 set_properties 返回 0:行 widget、滚动与折叠状态
		 * 全部保留;多目标混合态在函数内即时同步。 */
		grid.set_properties(std::move(rows));
		grid.refresh();
	});

	/* A02 资产浏览器:宿主按 path id 提供面包屑与目录内容,双击文件夹进入;
	 * 返回/前进恢复该目录的选择与滚动,搜索/类型过滤在本地视图上生效。 */
	asset_browser& assets = g.shell->assets();
	static const struct
	{
		const char* name;
		const char* type;
		const char* folder;
	} kDemoAssets[] = {
		{ "Cube.mesh", "Mesh", "models" },
		{ "Sphere.mesh", "Mesh", "models" },
		{ "Ghost.mesh", "Mesh", "models" },
		{ "Broken.mesh", "Mesh", "models" },
		{ "icon.png", "Texture", "textures" },
		{ "checker.png", "Texture", "textures" },
		{ "Steel.mat", "Material", "materials" },
	};
	g.asset_directories.clear();

	asset_browser::asset_directory root;
	root.path.push_back({ "Root", "root" });
	root.items.push_back({ "Models", "Folder", nullptr, 1 });
	root.items.push_back({ "Textures", "Folder", nullptr, 2 });
	root.items.push_back({ "Empty", "Folder", nullptr, 3 });
	root.items.push_back({ "Materials", "Folder", nullptr, 4 });
	g.asset_directories["root"] = root;

	asset_browser::asset_directory models;
	models.path.push_back({ "Root", "root" });
	models.path.push_back({ "Models", "models" });
	g.asset_directories["models"] = models;

	asset_browser::asset_directory textures;
	textures.path.push_back({ "Root", "root" });
	textures.path.push_back({ "Textures", "textures" });
	g.asset_directories["textures"] = textures;

	asset_browser::asset_directory empty;
	empty.path.push_back({ "Root", "root" });
	empty.path.push_back({ "Empty", "empty" });
	empty.empty_text = "No assets in this folder";
	g.asset_directories["empty"] = empty;

	asset_browser::asset_directory materials;
	materials.path.push_back({ "Root", "root" });
	materials.path.push_back({ "Materials", "materials" });
	g.asset_directories["materials"] = materials;

	vgui_item_id first_asset = 0;
	for (const auto& item : kDemoAssets)
	{
		asset_info info;
		info.name = item.name;
		info.type = item.type;
		info.id = g.next_asset++;
		g.asset_directories[item.folder].items.push_back(info);
		g.assets[info.name] = info;
		if (!first_asset)
			first_asset = info.id;
	}

	assets.set_type_options({ "Folder", "Mesh", "Texture", "Material" });

	/* A05 异步缩略图:worker 线程生成/读盘,主线程只上传纹理。
	 * 可见范围变化时取消过期请求;LRU 限制内存中的纹理数量。 */
	thumbnail_cache& thumbnails = assets.thumbnails();
	thumbnail_cache::options cache_options;
	cache_options.memory_limit = 96;
	cache_options.max_attempts = 3;
	cache_options.retry_delay = 0.45f;
	cache_options.disk_cache = true;
	thumbnails.set_options(cache_options);
	thumbnails.set_load_handler(&load_demo_thumbnail);
	thumbnails.set_disk_cache(&read_demo_thumbnail_disk,
		&write_demo_thumbnail_disk);
	assets.set_navigate_handler([](const std::string& path_id,
		asset_browser::asset_directory* out) {
		auto found = g.asset_directories.find(path_id);
		if (found == g.asset_directories.end() || !out)
			return false;
		*out = found->second;
		return true;
	});
	assets.set_path_listener([](const std::string& path_id) {
		g.shell->set_status("assets: " + path_id);
	});
	assets.set_activate_listener([](vgui_item_id item) {
		if (item == 1)
		{
			(void)g.shell->assets().navigate_to("models");
			return;
		}
		if (item == 2)
		{
			(void)g.shell->assets().navigate_to("textures");
			return;
		}
		if (item == 3)
		{
			(void)g.shell->assets().navigate_to("empty");
			return;
		}
		if (item == 4)
		{
			(void)g.shell->assets().navigate_to("materials");
			return;
		}
		asset_browser& browser = g.shell->assets();
		const int index = browser.index_of(item);
		asset_info info;
		if (index >= 0 && browser.item_at(index, &info))
			g.shell->set_status("open asset: " + info.name);
	});
	(void)assets.navigate_to("models");
	if (first_asset)
		assets.set_selection({ first_asset });
	assets.set_view(asset_browser::view_mode::grid);

	/* ---- A04 三条资产拖放路径 + OS 文件导入 ----------------------------- */

	/* 1) Viewport:落点处新建对象;新建走命令栈,undo 删除、redo 原 id 重建。 */
	g.shell->viewport().set_drop_listener([](const drag_payload& payload,
		float x, float y) -> bool
	{
		const asset_info* info = g.find_asset(payload.id);
		if (payload.kind != drag_payload_kind::asset || !info)
			return false;
		camera_vec3 point;
		if (!viewport_drop_point(x, y, &point))
			return false;
		object_id parent = g.context->selection();
		if (!g.scene.objects.count(parent))
			parent = invalid_object;
		const std::size_t index = parent == invalid_object
			? g.scene.roots.size() : g.scene.objects[parent].children.size();
		scene_object snapshot;
		const object_id created = g.add_asset_object(payload.id, parent, index,
			&snapshot, &point);
		g.rebuild_outliner();
		g.context->set_selection(created);
		g.push_create_command(snapshot, index);
		g.drop_preview_active = false;
		char text[192] = {};
		std::snprintf(text, sizeof(text),
			"created %s (%s) at %.2f %.2f %.2f", snapshot.name.c_str(),
			info->type.c_str(), point.x, point.y, point.z);
		g.shell->set_status(text);
		g.shell->console().append(console_view::level::info, text,
			"viewport");
		return true;
	});

	/* 2) Outliner:落点解析为 parent/index,建立父子/兄弟关系。 */
	outliner.set_asset_drop_handler([](const std::string& asset,
		object_id parent, std::size_t index) -> bool
	{
		if (!g.find_asset(asset))
			return false;
		scene_object snapshot;
		const object_id created = g.add_asset_object(asset, parent, index,
			&snapshot);
		g.rebuild_outliner();
		g.context->set_selection(created);
		g.push_create_command(snapshot, index);
		g.shell->set_status("parented " + snapshot.name + " under " +
			(parent == invalid_object ? std::string("root")
				: std::to_string(parent)));
		return true;
	});

	/* 3) PropertyGrid:行级 drop 由 kit 处理;落点不在行上时仍按 Mesh 赋值。 */
	props.set_asset_drop_handler([](const std::string& asset) -> bool
	{
		const asset_info* info = g.find_asset(asset);
		if (!info || info->type != "Mesh" || !g.valid_selection())
			return false;
		if (!g.shell->properties().commit_property_value("mesh", asset))
			return false;
		g.shell->set_status("assigned " + asset + " to mesh");
		return true;
	});

	/* 4) OS 文件拖入与导入入口一致:整批可撤销,写入当前目录。 */
	assets.set_import_handler([](const std::vector<std::string>& files,
		const std::string& path_id) -> bool
	{
		return g.import_assets(files, path_id);
	});

	/* ---- A06 资产操作:右键菜单/快捷键 + 宿主数据库事务 ------------------ */
	assets.set_command_stack(&commands);
	assets.set_operation_handler([](const asset_browser::operation_request& request,
		asset_browser::operation_result* result) -> bool
	{
		return g.asset_operation(request, result);
	});
	assets.set_notice_listener([](const std::string& message,
		asset_browser::operation_error error)
	{
		if (!g.shell)
			return;
		const char* prefix = error == asset_browser::operation_error::none
			? "assets: " : "asset error: ";
		g.shell->set_status(prefix + message);
		g.shell->console().append(
			error == asset_browser::operation_error::none
				? console_view::level::info : console_view::level::warning,
			message, "assets");
	});
	assets.set_move_targets_handler([]() {
		return g.asset_move_targets();
	});
	assets.set_dependency_handler([](vgui_item_id item) {
		return g.asset_dependencies(item);
	});
	assets.set_import_prompt_handler([]() {
		if (vgui_file_dialog_available())
		{
			static const vgui_file_filter filters[] = {
				{ "Assets", "*.mesh;*.glb;*.gltf;*.obj;*.fbx;*.png;*.jpg;*.mat" },
				{ "All files", "*" }
			};
			vgui_file_dialog_desc desc;
			vgui_file_dialog_desc_init(&desc);
			desc.title = "Import Assets";
			desc.accept_label = "Import";
			desc.filters = filters;
			desc.filter_count = 2;
			desc.allow_many = 1;
			vgui_file_dialog_open(&desc, &on_native_import, nullptr);
			return;
		}
		vgui_dialog_prompt(g.ui, "Import Asset",
			"File path (simulated OS dialog):", "NewAsset.png",
			&on_demo_import_prompt, nullptr);
	});
	/* F2 / Delete / Ctrl+D / F5 / Ctrl+I 与右键菜单共用同一 dispatch。 */
	assets.enable_context_menu();

	/* ---- A07 日志控制台:分级日志、堆栈折叠与错误跳转 ------------------- */
	console_view& console = g.shell->console();
	console.set_jump_handler([](const console_view::location& where) -> bool {
		if (where.asset_id != 0)
		{
			std::string path_id;
			asset_info info;
			if (g.locate_asset(where.asset_id, &path_id, &info))
			{
				if (!path_id.empty())
					(void)g.shell->assets().navigate_to(path_id);
				g.shell->assets().set_selection({ where.asset_id });
				g.shell->run_command("view.console");
				g.shell->set_status("console jump: " + info.name);
				return true;
			}
		}
		if (!where.path.empty())
		{
			std::string text = where.path;
			if (where.line > 0)
			{
				text += ":" + std::to_string(where.line);
				if (where.column > 0)
					text += ":" + std::to_string(where.column);
			}
			g.shell->set_status("console jump: " + text);
			return true;
		}
		return false;
	});
	console.append(console_view::level::trace, "console initialized",
		"console");
	console.append(console_view::level::debug,
		"producers queue on any thread; tick drains a bounded batch",
		"console");
	console.append(console_view::level::info,
		"editor ready: 7 demo assets, 4 asset folders", "app");
	console.append(console_view::level::warning,
		"Broken.mesh is intentionally corrupt for the A06 error demo",
		"assets");
	console_view::entry failure;
	failure.severity = console_view::level::error;
	failure.message = "Failed to decode Broken.mesh";
	failure.source = "renderer";
	if (const asset_info* broken = g.find_asset("Broken.mesh"))
		failure.where.asset_id = broken->id;
	failure.stack.push_back({ "decode_texture",
		{ 0, "assets/codec/png.cpp", 128, 9 } });
	failure.stack.push_back({ "load_asset",
		{ 0, "assets/asset_database.cpp", 87, 5 } });
	console.append(std::move(failure));
	console.poll();

	/* ---- V08: 独立 2D Canvas:UI 场景示例 ---------------------------------
	 * 画布拥有自己的轻量 item 模型;宿主只提供展示数据并把命令栈交给 shell。
	 * 拖动/缩放/旋转各提交一条命令,可直接用 Edit > Undo/Redo 验证。 */
	canvas_view& canvas = g.shell->canvas();
	g.canvas_snap.translate_step = 20.0f;
	g.canvas_snap.rotate_step_deg = 15.0f;
	canvas.set_snap_settings(&g.canvas_snap);
	canvas.set_grid_step(20.0f);
	canvas.set_zoom_limits(0.25f, 6.0f);
	canvas.reset_view();
	auto add_canvas_item = [&canvas](float x, float y, float w, float h,
		canvas_shape shape, vgui_color fill, vgui_color border,
		const char* label, float radius) {
		canvas_item item;
		item.bounds = { x, y, w, h };
		item.shape = shape;
		item.fill = fill;
		item.border = border;
		item.label = label;
		item.corner_radius = radius;
		return canvas.add_item(std::move(item));
	};
	const object_id canvas_backdrop = add_canvas_item(10.0f, 10.0f, 400.0f,
		290.0f, canvas_shape::rectangle, 0xFF141C26, 0xFF2E4054, "", 6.0f);
	canvas_item backdrop = *canvas.find_item(canvas_backdrop);
	backdrop.locked = true;
	canvas.update_item(backdrop);
	const object_id canvas_panel = add_canvas_item(40.0f, 40.0f, 220.0f,
		130.0f, canvas_shape::rectangle, 0xFF1E2A3A, 0xFF4A6A92,
		"Scene Panel", 10.0f);
	add_canvas_item(70.0f, 200.0f, 140.0f, 44.0f, canvas_shape::rectangle,
		0xFF2D6CDF, 0xFF6EA8FF, "Play", 8.0f);
	add_canvas_item(320.0f, 60.0f, 90.0f, 90.0f, canvas_shape::ellipse,
		0xFF3A2E5A, 0xFF9A7BE0, "Avatar", 0.0f);
	add_canvas_item(330.0f, 210.0f, 90.0f, 70.0f, canvas_shape::diamond,
		0xFF4A3A20, 0xFFD9A441, "Badge", 0.0f);

	canvas.set_selection_listener([](const std::vector<object_id>& ids) {
		if (!g.shell)
			return;
		if (ids.empty())
			g.shell->set_status("canvas: click an item or drag a marquee");
		else if (ids.size() == 1)
			g.shell->set_status("canvas: drag to move / handles resize / circle rotates");
		else
			g.shell->set_status("canvas: " + std::to_string(ids.size()) +
				" items selected");
	});
	canvas.set_selection({ canvas_panel });

	/* S08: connect the shell's File menu/shortcuts to the in-memory document.
	 * New/Open/Save/Save As/Exit now operate on real scene JSON; Edit > Delete
	 * removes the selected subtrees through one undoable command. */
	document_handlers handlers;
	handlers.new_document = []() { g.new_document(); };
	handlers.open_document = []() { g.open_document(); };
	handlers.save_document = []() { g.save_document(); };
	handlers.save_document_as = []() { g.save_document_as(); };
	handlers.exit_editor = []() {
		g.exit_requested = true;
		if (g.shell)
			g.shell->set_status("exit requested");
	};
	handlers.delete_selection = [](const std::vector<object_id>& ids) {
		return g.delete_objects(ids);
	};
	g.shell->set_document_handlers(std::move(handlers));

	g.shell->set_status("V08: CANVAS tab drag/resize/rotate; V03 viewport: LMB pick / box / Esc");
}

/* 副窗口的预览图像：直接画原生纹理，没有纹理时给出占位提示。 */
static void gameview_draw(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
	float abs_x, float abs_y, float abs_w, float abs_h,
	float delta_time, void* user)
{
	(void)delta_time;
	(void)user;
	if (!widget || !cb || !vg || abs_w <= 0.0f || abs_h <= 0.0f)
		return;
	if (g.gameview.texture)
	{
		vgui_custom_draw_texture(widget, cb, vg, g.gameview.texture,
			abs_x, abs_y, abs_w, abs_h, 0xFFFFFFFF);
		return;
	}
	vgui_theme theme = {};
	if (vgui_context* ctx = vgui_widget_get_context(widget))
		vgui_context_get_theme(ctx, &theme);
	vgui_custom_draw_text(widget, cb, vg, "3D 预览不可用",
		abs_x, abs_y, abs_w, abs_h, theme.disabled, 0.5f, 0.5f);
}

/* 副窗口：独立 vgui_context + 自己的 Dock（GAME VIEW / STATS 两个面板）。
 * 返回 false 时调用方退回单窗口模式，不影响主窗口。 */
/* 把游戏视图页面（3D 预览 surface + 两行 STATS）构建进 `dock` 所在上下文，
 * 返回页面 widget 并刷新 g.gameview.surface / line1 / line2。 */
static vgui_widget* build_gameview_page(vgui_context* ui, vgui_widget* dock)
{
	vgui_widget* page = vgui_widget_add(dock, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(page, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_padding(page, 0, 0, 0, 0);
	vgui_widget_set_gap(page, 0);
	vgui_widget_set_background(page, 0xFF0B0E13);

	g.gameview.surface = vgui_widget_add(page, VGUI_CUSTOM, nullptr);
	vgui_widget_set_grow(g.gameview.surface, 1.0f);
	vgui_widget_set_align_self(g.gameview.surface, VGUI_ALIGN_STRETCH);
	vgui_widget_set_min_size(g.gameview.surface, 120, 80);
	vgui_widget_set_background(g.gameview.surface, 0xFF0E1116);
	vgui_widget_set_a11y_name(g.gameview.surface, "game view");
	vgui_custom_set_draw(g.gameview.surface, &gameview_draw, nullptr);

	vgui_widget* stats = vgui_widget_add(page, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(stats, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_padding(stats, 10, 8, 10, 8);
	vgui_widget_set_gap(stats, 4);
	vgui_widget_set_background(stats, 0xFF12161C);
	g.gameview.line1 = vgui_widget_add(stats, VGUI_LABEL, "…");
	vgui_widget_set_size(g.gameview.line1, 0, 20);
	vgui_widget_set_align_self(g.gameview.line1, VGUI_ALIGN_STRETCH);
	vgui_widget_set_text_color(g.gameview.line1, 0xFFD6DEE8);
	g.gameview.line2 = vgui_widget_add(stats, VGUI_LABEL, "…");
	vgui_widget_set_size(g.gameview.line2, 0, 20);
	vgui_widget_set_align_self(g.gameview.line2, VGUI_ALIGN_STRETCH);
	vgui_widget_set_text_color(g.gameview.line2, 0xFF8A98A8);
	return page;
}

/* ---- Layout v9: Dock arrangement + floating OS window rectangles ----
 *
 * The shell persists its dock/panel state through editor_layout; the vgui
 * game editor adds one v9 window slot ("main") whose "floaters" array stores
 * the stable dock panel id plus the floater's outer screen rectangle.  The
 * default path lives under SDL's per-user pref directory; VGUI_EDITOR_LAYOUT
 * overrides it (empty or "0" disables persistence).  Bounded probe runs
 * (VGUI_EDITOR_FRAMES) ignore the default file so a saved layout cannot change
 * their dock state; an explicit VGUI_EDITOR_LAYOUT is still honored. */
static std::string editor_layout_path(int max_frames)
{
	if (const char* env = std::getenv("VGUI_EDITOR_LAYOUT"))
	{
		if (!*env || std::strcmp(env, "0") == 0)
			return {};
		return env;
	}
	if (max_frames > 0)
		return {};
	char* pref = SDL_GetPrefPath("vgui", "game_editor");
	if (!pref)
		return "vgui_game_editor_layout.json";
	std::string path(pref);
	SDL_free(pref);
	if (!path.empty() && path.back() != '/' && path.back() != '\\')
		path += '/';
	path += "layout.json";
	return path;
}

/* 主窗口 OS 矩形持久化（宿主职责：libvgui 不拥有窗口代码）。
 * 采集用 SDL_GetWindowPosition/Size，与 dock_floater_rect 的口径一致——屏幕点、
 * 含窗口边框。最小化窗口 SDL 会返回特殊坐标（如 -32000），必须过滤掉，否则
 * 会把主窗口"存到"屏幕外。 */
static bool capture_window_rect(os_window* win, int& x, int& y,
	int& w, int& h)
{
	if (!win || !win->window || SDL_GetWindowFlags(win->window) & SDL_WINDOW_MINIMIZED)
		return false;
	SDL_GetWindowPosition(win->window, &x, &y);
	SDL_GetWindowSize(win->window, &w, &h);
	return w > 0 && h > 0;
}

/* 恢复矩形前做显示器边界校验：用户换分辨率 / 拔外接屏后，保存的坐标可能落在
 * 所有显示器之外。此时保持窗口当前位置不变（不应用保存值），而不是把主窗口
 * 放到看不见的地方。矩形只要与任意显示器的可见区域有交集就认为有效。 */
static bool restore_window_rect(os_window* win, int x, int y, int w, int h)
{
	if (!win || !win->window || w <= 0 || h <= 0)
		return false;
	int count = 0;
	SDL_DisplayID* displays = SDL_GetDisplays(&count);
	bool visible = false;
	if (displays)
	{
		for (int i = 0; i < count; ++i)
		{
			SDL_Rect usable = {};
			if (!SDL_GetDisplayUsableBounds(displays[i], &usable) ||
				usable.w <= 0 || usable.h <= 0)
				continue;
			/* 窗口左上角落在显示器可见区内，或与可见区有实质重叠。 */
			if (x + w > usable.x && x < usable.x + usable.w &&
				y + h > usable.y && y < usable.y + usable.h)
			{
				visible = true;
				break;
			}
		}
		SDL_free(displays);
	}
	if (!visible)
		return false;
	SDL_SetWindowSize(win->window, w, h);
	SDL_SetWindowPosition(win->window, x, y);
	return true;
}

static void load_editor_layout(editor_state& state, const std::string& path)
{
	if (path.empty() || !state.shell)
		return;
	std::error_code ec;
	if (!std::filesystem::exists(path, ec) || ec)
		return;

	editor_layout_set set;
	std::string error;
	if (!editor_layout_set_load_file(path, set, &error))
	{
		fprintf(stderr, "layout load failed: %s\n", error.c_str());
		return;
	}
	const editor_window_layout* window = set.find_window("main");
	if (!window)
		return;
	/* 先恢复主窗口 OS 矩形，再应用 Dock 布局：host.begin_frame() 每帧从窗口
	 * 像素尺寸同步 UI context，所以本帧稍后就会按新尺寸布局各 Dock 区。 */
	if (window->has_rect)
	{
		if (restore_window_rect(state.main_window, window->x, window->y,
				window->width, window->height))
			printf("INFO layout restored main window rect=(%d,%d %dx%d)\n",
				window->x, window->y, window->width, window->height);
		else
			printf("INFO layout ignored off-screen main window rect "
				"(%d,%d %dx%d)\n", window->x, window->y,
				window->width, window->height);
	}
	if (!state.shell->apply_layout(window->layout, &error))
	{
		fprintf(stderr, "layout apply failed: %s\n", error.c_str());
		return;
	}

	/* request_tear_off() now queues one panel per tick(), so every saved
	 * floater can be restored in the same startup pass. */
	size_t queued = 0;
	for (const editor_floater_layout& saved : window->floaters)
	{
		const vgui_item_id panel = vgui_dock_find(state.shell->dock(),
			saved.panel.c_str());
		if (!panel)
			continue;
		if (saved.has_rect && saved.width > 0 && saved.height > 0)
			state.floater.request_tear_off(panel, saved.x, saved.y,
				saved.width, saved.height);
		else
			state.floater.request_tear_off(panel);
		++queued;
	}
	printf("INFO layout loaded: %s (floaters=%zu)\n", path.c_str(), queued);
	fflush(stdout);
}

static void save_editor_layout(editor_state& state, const std::string& path)
{
	if (path.empty() || !state.shell)
		return;

	editor_layout_set set;
	editor_window_layout& window = set.ensure_window("main");
	window.layout = state.shell->capture_layout();
	/* 主窗口 OS 矩形随布局一起持久化（最小化时不采集，避免存进屏幕外坐标）。 */
	int wx = 0, wy = 0, ww = 0, wh = 0;
	if (capture_window_rect(state.main_window, wx, wy, ww, wh))
	{
		window.has_rect = true;
		window.x = wx;
		window.y = wy;
		window.width = ww;
		window.height = wh;
	}
	for (const dock_floater_rect& floater : state.floater.capture_floaters())
	{
		if (floater.id.empty())
			continue;
		editor_floater_layout saved;
		saved.panel = floater.id;
		saved.has_rect = floater.width > 0 && floater.height > 0;
		saved.x = floater.x;
		saved.y = floater.y;
		saved.width = floater.width;
		saved.height = floater.height;
		window.floaters.push_back(std::move(saved));
	}

	const std::filesystem::path file(path);
	if (file.has_parent_path())
	{
		std::error_code ec;
		std::filesystem::create_directories(file.parent_path(), ec);
	}
	std::string error;
	if (!editor_layout_set_save_file(path, set, &error))
	{
		fprintf(stderr, "layout save failed: %s\n", error.c_str());
		return;
	}
	printf("INFO layout saved: %s (floaters=%zu)\n", path.c_str(),
		window.floaters.size());
	fflush(stdout);
}

/* 副窗口关闭 / 进程退出前，把迁移过去的 GAME VIEW 搬回主 Dock，避免页面
 * 随副 context 一起销毁；其余面板在副 Dock 里只是占位页，直接随之释放。 */
static void return_gameview_to_main(editor_state& state)
{
	if (!state.shell || !state.aux_dock || state.gameview.dock != state.aux_dock)
		return;
	state.gameview.release_texture();
	vgui_widget* page = build_gameview_page(state.ui, state.shell->dock());
	if (!page)
		return;
	vgui_dock_panel_desc desc;
	vgui_dock_panel_desc_default(&desc);
	desc.id = "gameview";
	desc.title = "GAME VIEW";
	desc.panel = page;
	desc.zone = VGUI_DOCK_RIGHT;
	const vgui_item_id panel = vgui_dock_add(state.shell->dock(), &desc);
	if (!panel)
	{
		vgui_widget_destroy(page);
		return;
	}
	state.gameview_panel = panel;
	state.gameview.ui = state.ui;
	state.gameview.window = nullptr;
	state.gameview.dock = nullptr;
}

int main()
{
	// ---- 后端初始化 ----
	auto* wg = new app_mgr();
	font_familys_t* familys = new_font_family(wg->font_ctx,
		"微软雅黑,Tahoma,Arial Unicode MS,Segoe UI,Arial,Consolas,Segoe UI Emoji", 0);
	auto* cb = new_ctx_cb();

	if (!wg->init_gpu(true))
	{
		fprintf(stderr, "init_gpu 失败\n");
		return -1;
	}

	const int win_w = 1280, win_h = 800;
	os_window* form = wg->create("vgui 游戏编辑器示例", win_w, win_h, 0, true);
	if (!form)
	{
		fprintf(stderr, "创建窗口失败\n");
		return -1;
	}

	/* V01/V09: 视口离屏渲染器（失败时视口显示占位文本，编辑器仍可用）。
	 * 默认 view 给主相机，额外 view 给第二相机；两者共享着色器/管线/立方体
	 * 缓冲，但各自拥有相机、实例、网格与颜色/深度附件。游戏视图面板无论挂
	 * 在主窗口还是浮动窗口，都用同一个 gameview_view 离屏渲染（见启动处）。 */
	g.renderer = phase0_renderer_create(wg->device);
	if (!g.renderer)
		fprintf(stderr, "3D 渲染器不可用，视口将显示占位内容\n");
	else
	{
		g.main_view = phase0_renderer_default_view(g.renderer);
		g.preview_view = phase0_renderer_create_view(g.renderer);
	}

	// ---- 创建 UI 上下文并挂到窗口 viewport ----
	vgui_context* ui = vgui_create(familys, 16.0f);
	vgui_context_set_size(ui, win_w, win_h);
	setup_editor(ui);
	// ---- 面板拖出 / 合并：游戏视图默认合并在主窗口的 Dock 内；把它拖出主
	// 窗口会生成无边框浮动窗口渲染它，拖回主窗口（或关掉浮动窗口）自动合并。
	// 环境变量：
	//   VGUI_EDITOR_FRAMES=N         渲染 N 帧后退出（无头自检）
	int max_frames = 0;
	if (const char* env = std::getenv("VGUI_EDITOR_FRAMES"); env && *env)
		max_frames = std::atoi(env);
	const std::string layout_path = editor_layout_path(max_frames);

	multiwindow_host host(wg, cb);
	if (!host.attach(form, ui))
	{
		fprintf(stderr, "无法为主窗口分配录制画布\n");
		vgui_destroy(ui);
		form->viewport->ui = nullptr;
		delete_font_family(familys);
		free_ctx_cb(cb);
		delete wg;
		return -1;
	}
	// E01: adopt the monitor/DPI scale before the first frame.  The backend
	// re-syncs on monitor changes; this only avoids a one-frame flash.
	form->sync_ui_scale(true);

	/* 把主窗口 / 后端句柄缓存进 editor_state，供 tear_off 回调与浮动窗口
	 * 工厂使用。 */
	g.wg = wg;
	g.host = &host;
	g.familys = familys;
	g.main_window = form;

	/* 游戏视图的离屏渲染视图：默认就存在（无论面板挂在主窗口还是浮动窗
	 * 口），面板所在窗口的尺寸变化会重建它的附件。 */
	if (g.renderer)
		g.gameview_view = phase0_renderer_create_view(g.renderer);

	/* 默认把 GAME VIEW 作为面板构建进主 Dock 的 RIGHT 区；任意面板拖出主
	 * 窗口的引擎由 dock_floater_host 组件承载（生命周期钩子见下）。 */
	if (g.shell)
	{
		vgui_dock_panel_desc desc;
		vgui_dock_panel_desc_default(&desc);
		desc.id = "gameview";
		desc.title = "GAME VIEW";
		desc.panel = build_gameview_page(g.ui, g.shell->dock());
		desc.zone = VGUI_DOCK_RIGHT;
		g.gameview_panel = vgui_dock_add(g.shell->dock(), &desc);
		g.gameview.ui = g.ui;
	}

	/* 可选的第二个常驻 Dock 窗口：VGUI_XDOCK_AUX=1 开启。放在主窗口右侧，
	 * 有自己的 vgui_context 与 Dock；默认不创建，保持既有单窗口行为。 */
	if (std::getenv("VGUI_XDOCK_AUX"))
	{
		const int aux_w = 720, aux_h = 520;
		os_window* aux = wg->create("vgui 跨窗口停靠目标", aux_w, aux_h, 0, true);
		if (aux)
		{
			int mx = 0, my = 0, mw = 0, mh = 0;
			SDL_GetWindowPosition(form->window, &mx, &my);
			SDL_GetWindowSize(form->window, &mw, &mh);
			SDL_SetWindowPosition(aux->window, mx + mw + 24, my + 40);

			vgui_context* aux_ui = vgui_create(familys, 16.0f);
			vgui_context_set_size(aux_ui, aux_w, aux_h);
			vgui_widget* root = vgui_root(aux_ui);
			vgui_widget_set_layout(root, VGUI_LAYOUT_COLUMN);
			vgui_widget_set_padding(root, 0, 0, 0, 0);
			vgui_widget_set_gap(root, 0);
			vgui_widget_set_align_items(root, VGUI_ALIGN_STRETCH);
			g.aux_dock = vgui_widget_add(root, VGUI_DOCK, nullptr);
			vgui_widget_set_grow(g.aux_dock, 1.0f);
			vgui_widget_set_align_self(g.aux_dock, VGUI_ALIGN_STRETCH);
			vgui_dock_set_zone_size(g.aux_dock, VGUI_DOCK_BOTTOM, 120.0f);
			const struct { const char* id; const char* title; uint32_t color; } aux_pages[] = {
				{ "aux-outliner", "AUX OUTLINER", 0xFF1B243A },
				{ "aux-console", "AUX CONSOLE", 0xFF243A24 },
			};
			for (const auto& page : aux_pages)
			{
				vgui_widget* body = vgui_widget_create(aux_ui, VGUI_PANEL, nullptr);
				vgui_widget_set_layout(body, VGUI_LAYOUT_COLUMN);
				vgui_widget_set_padding(body, 12, 12, 12, 12);
				vgui_widget_set_background(body, page.color);
				vgui_widget* label = vgui_widget_add(body, VGUI_LABEL, page.title);
				vgui_widget_set_size(label, 0, 24);
				vgui_widget_set_text_color(label, 0xFFE6EDF5);
				vgui_dock_panel_desc desc;
				vgui_dock_panel_desc_default(&desc);
				desc.id = page.id;
				desc.title = page.title;
				desc.panel = body;
				desc.zone = VGUI_DOCK_CENTER;
				vgui_dock_add(g.aux_dock, &desc);
			}
			if (host.attach(aux, aux_ui))
			{
				g.aux_window = aux;
				g.aux_ui = aux_ui;
			}
			else
			{
				vgui_destroy(aux_ui);
				if (aux->viewport) aux->viewport->ui = nullptr;
				wg->destroy(aux->id);
				g.aux_dock = nullptr;
			}
		}
	}

	/* 跨窗口命中组件：主 Dock 总是 target；副窗口存在时一并注册，下方的
	 * 跨窗口钩子无需改动即可把面板迁移到它。显式传 ui，不依赖 viewport
	 * ->ui 的赋值时机。 */
	g.xdock = std::make_unique<crosswindow_dock_host>(wg);
	g.xdock->register_target(form, g.shell->dock(), "main", ui);
	if (g.aux_window)
		g.xdock->register_target(g.aux_window, g.aux_dock, "aux", g.aux_ui);

	/* 面板拖出/合并引擎接线：GAME VIEW 面板的页面在面板所在 context 里
	 * 重建（remove 模式），其余面板 detach 保留真实页 + 内置占位页。 */
	dock_floater_host::hooks fhooks = {};
	fhooks.build_user = &g;
	fhooks.lifecycle_user = &g;
	fhooks.merged_user = &g;
	fhooks.build_page = +[](vgui_context* ui, vgui_widget* dock,
		const dock_floater_info& info, void* user) -> vgui_widget*
	{
		auto* st = static_cast<editor_state*>(user);
		if (info.id && std::strcmp(info.id, "gameview") == 0)
		{
			st->gameview.ui = ui;
			st->gameview.window = info.window;
			st->gameview.dock = dock;
			return build_gameview_page(ui, dock);
		}
		return nullptr;	/* 其余面板用组件内置占位页 */
	};
	fhooks.teardown_page = +[](const dock_floater_info& info, void* user)
	{
		auto* st = static_cast<editor_state*>(user);
		if (info.id && std::strcmp(info.id, "gameview") == 0)
			st->gameview.release_texture();
	};
	fhooks.remove_page = +[](const dock_floater_info& info,
		void* user) -> bool
	{
		(void)user;
		return info.id && std::strcmp(info.id, "gameview") == 0;
	};
	fhooks.restore_page = +[](vgui_widget* main_dock,
		const dock_floater_info& info, vgui_widget* orphan_page,
		void* user) -> vgui_widget*
	{
		auto* st = static_cast<editor_state*>(user);
		(void)orphan_page;
		if (info.id && std::strcmp(info.id, "gameview") == 0)
			return build_gameview_page(st->ui, main_dock);
		return nullptr;	/* 其余面板挂回保留的真实页 */
	};
	fhooks.floater_closing = +[](const dock_floater_info& info, void* user)
	{
		auto* st = static_cast<editor_state*>(user);
		if (info.id && std::strcmp(info.id, "gameview") == 0)
			st->gameview.release_texture();
	};
	fhooks.merged = +[](const dock_floater_info& info, vgui_item_id panel,
		vgui_widget* page, void* user)
	{
		auto* st = static_cast<editor_state*>(user);
		(void)page;
		if (info.id && std::strcmp(info.id, "gameview") == 0)
		{
			st->gameview_panel = panel;
			st->gameview.ui = st->ui;
			st->gameview.window = nullptr;
			st->gameview.dock = nullptr;
		}
	};

	/* 跨窗口迁移钩子（Dock C）。resolve 转发给命中组件；migrate_page 在
	 * 目标 context 重建 GAME VIEW 真实页（widget 不能跨 context，且原生
	 * 纹理已由 teardown_page 在源侧释放、下一帧 sync_texture 按新 owner
	 * 重绑）；migrated 同步 GAME VIEW 的归属指针。VGUI_XDOCK_AUX=1 开启
	 * 第二个 Dock 后，这些钩子被真实拖放 / 确定性探针触发。 */
	fhooks.crosswindow_user = &g;
	fhooks.resolve_target = +[](float sx, float sy,
		crosswindow_drop_result& out, void* user) -> bool
	{
		auto* st = static_cast<editor_state*>(user);
		return st && st->xdock && st->xdock->resolve_drop(sx, sy, out);
	};
	fhooks.migrate_page = +[](vgui_context* target_ui,
		vgui_widget* target_dock, const dock_floater_info& info,
		const crosswindow_drop_result& drop, void* user) -> vgui_widget*
	{
		(void)drop;
		auto* st = static_cast<editor_state*>(user);
		if (st && info.id && std::strcmp(info.id, "gameview") == 0)
		{
			st->gameview.ui = target_ui;
			st->gameview.window = drop.window;
			st->gameview.dock = target_dock;
			return build_gameview_page(target_ui, target_dock);
		}
		return nullptr;	/* 其余面板用组件内置占位页 */
	};
	fhooks.migrated = +[](const dock_floater_info& info,
		const crosswindow_drop_result& drop, vgui_item_id panel,
		vgui_widget* page, void* user)
	{
		(void)page;
		auto* st = static_cast<editor_state*>(user);
		if (st && info.id && std::strcmp(info.id, "gameview") == 0)
		{
			st->gameview_panel = panel;
			st->gameview.ui = drop.ui;
			st->gameview.window = drop.window;
			st->gameview.dock = drop.dock;
		}
	};

	dock_floater_opts fopts;
	/* VGUI_XDOCK_WIRING=1 显式开启一次连续拖放；默认关闭，保持既有 B 的
	 * 两段式行为与所有现有自测不变。只有同时开了 VGUI_XDOCK_AUX 才有
	 * 第二个 Dock 可迁，否则仍安全退化为合并。 */
	fopts.continuous_docking = (std::getenv("VGUI_XDOCK_WIRING") != nullptr);
	g.floater.attach(wg, &host, g.shell->dock(), form, familys, 16.0f,
		fopts, fhooks);

	/* Restore Dock arrangement and floater rectangles after every panel
	 * exists and the floater host is attached; queued tear-offs are created
	 * by the following frame ticks. */
	load_editor_layout(g, layout_path);

	printf("windows=%zu gameview=merged-in-main floaters=%zu\n", host.size(),
		g.floater.floater_count());
	fflush(stdout);

	// ---- 主循环 ----
	FpsCounter fps;
	runtime_cx rtc = {};
	bool running = true;
	int frame = 0;
	while (running && !g.exit_requested)
	{
		float delta = fps.tick();
		if (wg->get_event() < 0)
			running = false;

		/* 关闭请求：主窗口关闭即退出；浮动窗口关闭只销毁它自己，编辑器
		 * 继续跑（多窗口下 SDL 不会因为关掉非最后一个窗口发 QUIT）。 */
		if (form->pending_close)
			running = false;

		/* 副窗口关闭：先把可能迁过去的 GAME VIEW 搬回主 Dock，再销毁它的
		 * UI context / rvg / OS 窗口；跨窗口注册表同步摘掉该 target。 */
		if (g.aux_window && g.aux_window->pending_close)
		{
			return_gameview_to_main(g);
			if (g.xdock)
				g.xdock->unregister_target(g.aux_window);
			host.detach(g.aux_window);
			vgui_destroy(g.aux_ui);
			if (g.aux_window->viewport)
				g.aux_window->viewport->ui = nullptr;
			wg->destroy(g.aux_window->id);
			g.aux_window = nullptr;
			g.aux_ui = nullptr;
			g.aux_dock = nullptr;
		}

		/* 有副 Dock 时，用确定性探针把 GAME VIEW 从主 Dock 直接迁到它，
		 * 覆盖真正的跨窗口 tab 命中 / 目标 ctx 重建 / 归属指针同步路径。 */
		if (max_frames > 0 && g.aux_window && frame == max_frames / 3)
		{
			float sx = 0, sy = 0;
			if (g.xdock->screen_point_for(g.aux_window, g.aux_dock,
					VGUI_DOCK_CENTER, -1, sx, sy))
			{
				g.floater.request_direct_migrate(g.gameview_panel, sx, sy);
				printf("PROBE queued direct migration to aux dock at frame %d\n",
					frame);
				fflush(stdout);
			}
		}

		/* 面板拖出/合并引擎：处理入队的 tear-off（建无边框浮动窗口）、实时
		 * 拖动跟随、浮动窗口合并回收。放在 begin_frame 之前，建出的窗口
		 * 当帧就得到更新；一次 host.end_frame() 覆盖主窗口 + 全部浮动窗口。 */
		g.floater.tick();
		if (max_frames > 0 && g.aux_window && frame == max_frames / 3 + 2)
		{
			printf("INFO xdock aux: targets=%zu windows=%zu panel_in_aux=%d "
				"gameview_ui_is_aux=%d panel=%llu\n",
				g.xdock->target_count(), host.size(),
				vgui_dock_get_index(g.aux_dock, g.gameview_panel) >= 0 ? 1 : 0,
				g.gameview.ui == g.aux_ui ? 1 : 0,
				(unsigned long long)g.gameview_panel);
			fflush(stdout);
		}

		/* 视口抗锯齿：2D 矢量上下文（ovg）唯一的抗锯齿开关就是 MSAA 采样数，
		 * Canvas / NodeGraph / 所有面板的斜边和圆点都靠它平滑。把 View > MSAA
		 * 的设置同步过去，必须放在本帧开始录制之前——切换会重建 vgpu 上下文
		 * 和所有窗口的 FBO（主窗口 + 副窗口），而这个上下文正是接下来要用来
		 * 录制的。各窗口的原生纹理都挂在旧上下文上，先释放，sync() 会在本帧
		 * 稍后按新上下文重建它们。 */
		if (g.shell)
		{
			const int requested_msaa = g.shell->viewport_settings().msaa_samples;
			if (requested_msaa != g.ui_msaa)
			{
				/* Unbind before releasing: the viewports hold raw texture pointers
				 * and the new context cannot sample the old handles. */
				g.shell->viewport().set_texture(nullptr);
				g.shell->preview_viewport().set_texture(nullptr);
				g.shell->depth_viewport().set_texture(nullptr);
				g.viewport_texture.release();
				g.preview_texture.release();
				g.depth_texture.release();
				/* 副窗口的原生纹理同样挂在旧 vgpu 上下文上，必须一起放掉。 */
				g.gameview.release_texture();
			}
			/* Called every frame on purpose: when the count is unchanged it is a
			 * single compare, and it lets the backend retire the previous
			 * context exactly one frame after the rebuild -- the window the
			 * queued native-texture frees need.  ui_msaa caches the *requested*
			 * value, so a device that clamps it does not re-trigger a rebuild
			 * (wg->msaa_samples holds what is actually in effect). */
			wg->set_msaa_samples(requested_msaa);
			g.ui_msaa = requested_msaa;
		}

		rtc.begin();
		/* 多窗口宿主：同步每个窗口的像素尺寸、清空它自己的 rvg 画布，并
		 * 推进该窗口的 UI 树。交换链不在录制前获取——它由 end_frame() 里的
		 * vgpu_render_frame() 按 FBO 统一获取并提交（vgpu 只有一份
		 * current_cmd，逐窗口 acquire 会提前提交上一份命令缓冲）。 */
		host.begin_frame(delta);
		{
			/* A07: drain the console every frame even when its tab is hidden,
			 * so producers never accumulate an unbounded queue. */
			if (g.shell)
			{
				g.shell->console().tick(delta);
				/* T02: advance the timeline from the external frame clock; the
				 * playhead listener writes the sampled pose into the scene. */
				g.shell->timeline().tick(delta);
				/* T04: drive incremental file loading and log auto-scroll. */
				g.shell->code().tick(delta);
			}
			/* V01/V09: 布局完成后取每个相机视口的渲染尺寸，宿主在此原地重建
			 * 3D 附件并更新原生纹理；旧纹理在新纹理就绪前一直保持绑定，不会
			 * 闪空白。深度预览视口直接复用主视口的深度可视化纹理。 */
			if (g.shell)
			{
				g.shell->viewport().poll_resize();
				g.shell->preview_viewport().poll_resize();
			}
			/* V06: resolve the current asset hover into a world-space drop
			 * preview before building the frame. */
			update_drop_preview();
			if (g.renderer && g.shell)
			{
				int rw = 0, rh = 0;
				g.shell->viewport().get_render_size(&rw, &rh);
				int pw = 0, ph = 0;
				g.shell->preview_viewport().get_render_size(&pw, &ph);
				if (g.main_view && rw > 0 && rh > 0)
					phase0_view_resize(g.main_view, rw, rh);
				if (g.preview_view && pw > 0 && ph > 0)
					phase0_view_resize(g.preview_view, pw, ph);

				/* 多窗口：副窗口里的 GAME VIEW 有自己的离屏视图，按面板实际
				 * 像素尺寸重建附件——直接放大主窗口的预览纹理会糊。 */
				int gw = 0, gh = 0;
				if (g.gameview.surface)
				{
					float sx = 0, sy = 0, sw = 0, sh = 0;
					vgui_widget_get_rect(g.gameview.surface, &sx, &sy, &sw, &sh);
					gw = (int)std::lround(sw);
					gh = (int)std::lround(sh);
				}
				if (g.gameview_view && gw > 0 && gh > 0)
					phase0_view_resize(g.gameview_view, gw, gh);

				/* V09: runtime HDR / MSAA / depth preview.  Both camera views
				 * share pipelines for the same format/sample count, but keep
				 * independent attachments and camera state. */
				const viewport_render_settings requested =
					g.shell->viewport_settings();
				if (!g.render_settings_initialized ||
					requested.hdr != g.render_settings.hdr ||
					requested.msaa_samples != g.render_settings.msaa_samples ||
					requested.depth_preview != g.render_settings.depth_preview)
				{
					g.render_settings = requested;
					g.render_settings_initialized = true;

					phase0_view_options options =
						phase0_view_get_options(g.main_view);
					options.hdr = requested.hdr;
					options.msaa_samples = requested.msaa_samples;
					options.depth_preview = requested.depth_preview;
					phase0_view_set_options(g.main_view, &options);

					options = phase0_view_get_options(g.preview_view);
					options.hdr = requested.hdr;
					options.msaa_samples = requested.msaa_samples;
					options.depth_preview = false;
					phase0_view_set_options(g.preview_view, &options);

					if (g.gameview_view)
					{
						options = phase0_view_get_options(g.gameview_view);
						options.hdr = requested.hdr;
						options.msaa_samples = requested.msaa_samples;
						options.depth_preview = false;
						phase0_view_set_options(g.gameview_view, &options);
					}

					/* The device may clamp MSAA; reflect the effective value so
					 * the menu check does not claim an unsupported mode. */
					const int effective_msaa =
						phase0_view_get_options(g.main_view).msaa_samples;
					if (effective_msaa != requested.msaa_samples)
					{
						viewport_render_settings actual =
							g.shell->viewport_settings();
						actual.msaa_samples = effective_msaa;
						g.shell->set_viewport_settings(actual);
					}
				}

				auto make_camera = [](const viewport_camera& source)
				{
					const camera_vec3 eye = source.position();
					const camera_state state = source.get_state();
					phase0_camera camera = {};
					camera.eye[0] = eye.x;
					camera.eye[1] = eye.y;
					camera.eye[2] = eye.z;
					camera.target[0] = state.target.x;
					camera.target[1] = state.target.y;
					camera.target[2] = state.target.z;
					camera.fov_deg = state.fov_deg;
					return camera;
				};
				const camera_state camera_view =
					g.shell->camera().get_state();
				const camera_state preview_camera_view =
					g.shell->preview_camera().get_state();
				const phase0_camera main_camera =
					make_camera(g.shell->camera());
				const phase0_camera preview_camera =
					make_camera(g.shell->preview_camera());
				phase0_view_set_camera(g.main_view, &main_camera);
				phase0_view_set_camera(g.preview_view, &preview_camera);
				/* 副窗口跟随预览相机（与主窗口的预览条同源）。 */
				if (g.gameview_view)
					phase0_view_set_camera(g.gameview_view, &preview_camera);

				/* V06: all renderable scene objects become cube proxies; the
				 * drop preview adds one translucent ghost instance.  Both
				 * cameras share the instance list but render it into their own
				 * attachments. */
				std::vector<phase0_instance> instances;
				for (const auto& entry : g.scene.objects)
				{
					const scene_object& object = entry.second;
					if (!object.renderable || !object.visible)
						continue;
					phase0_instance instance = {};
					instance.position[0] = object.position.x;
					instance.position[1] = object.position.y;
					instance.position[2] = object.position.z;
					const glm::quat rotation = glm::normalize(
						object.rotation);
					instance.rotation[0] = rotation.x;
					instance.rotation[1] = rotation.y;
					instance.rotation[2] = rotation.z;
					instance.rotation[3] = rotation.w;
					instance.scale[0] =
						editor_transform::clamp_scale(object.scale.x);
					instance.scale[1] =
						editor_transform::clamp_scale(object.scale.y);
					instance.scale[2] =
						editor_transform::clamp_scale(object.scale.z);
					instance.ghost = false;
					instances.push_back(instance);
				}
				if (g.drop_preview_active)
				{
					phase0_instance ghost = {};
					ghost.position[0] = g.drop_preview_position.x;
					ghost.position[1] = g.drop_preview_position.y;
					ghost.position[2] = g.drop_preview_position.z;
					ghost.rotation[3] = 1.0f;
					ghost.scale[0] = 1.0f;
					ghost.scale[1] = 1.0f;
					ghost.scale[2] = 1.0f;
					ghost.ghost = true;
					instances.push_back(ghost);
				}
				phase0_view_set_instances(g.main_view,
					instances.empty() ? nullptr : instances.data(),
					(int)instances.size());
				phase0_view_set_instances(g.preview_view,
					instances.empty() ? nullptr : instances.data(),
					(int)instances.size());
				if (g.gameview_view)
					phase0_view_set_instances(g.gameview_view,
						instances.empty() ? nullptr : instances.data(),
						(int)instances.size());

				/* V04: grid geometry (kit) -> renderer line quads (host).
				 * V06 appends a ground marker under the drop preview.  Each
				 * view receives its own grid buffer built for its camera. */
				auto append_drop_marker = [&](std::vector<viewport_grid_line>& lines)
				{
					if (!g.drop_preview_active)
						return;
					const float px = g.drop_preview_position.x;
					const float pz = g.drop_preview_position.z;
					const float y = g.shell->grid().plane_height() + 0.02f;
					const float half = 1.0f;
					const vgui_color color =
						editor_state::asset_accent_color(g.drop_preview_type);
					auto marker = [&](float ax, float az, float bx, float bz)
					{
						viewport_grid_line line;
						line.a = { ax, y, az };
						line.b = { bx, y, bz };
						line.color = color;
						line.width = 0.06f;
						lines.push_back(line);
					};
					marker(px - half, pz - half, px + half, pz - half);
					marker(px + half, pz - half, px + half, pz + half);
					marker(px + half, pz + half, px - half, pz + half);
					marker(px - half, pz + half, px - half, pz - half);
				};
				auto upload_grid = [](phase0_view* view,
					const std::vector<viewport_grid_line>& lines)
				{
					if (!view)
						return;
					if (lines.empty())
					{
						phase0_view_set_grid(view, nullptr, 0);
						return;
					}
					std::vector<phase0_grid_line> render_lines;
					render_lines.reserve(lines.size());
					for (const viewport_grid_line& line : lines)
					{
						phase0_grid_line out = {};
						out.a[0] = line.a.x;
						out.a[1] = line.a.y;
						out.a[2] = line.a.z;
						out.b[0] = line.b.x;
						out.b[1] = line.b.y;
						out.b[2] = line.b.z;
						/* vgui 0xAARRGGBB -> vertex colour 0xAABBGGRR. */
						const uint32_t c = line.color;
						out.color = (c & 0xFF00FF00u) |
							((c & 0x000000FFu) << 16) |
							((c >> 16) & 0x000000FFu);
						out.width = line.width;
						render_lines.push_back(out);
					}
					phase0_view_set_grid(view, render_lines.data(),
						(int)render_lines.size());
				};

				const int grid_w = rw > 0 ? rw : 1;
				const int grid_h = rh > 0 ? rh : 1;
				std::vector<viewport_grid_line> grid_lines;
				g.shell->grid().build(camera_view, grid_w, grid_h, &grid_lines);
				append_drop_marker(grid_lines);
				upload_grid(g.main_view, grid_lines);

				if (g.preview_view)
				{
					const int preview_grid_w = pw > 0 ? pw : 1;
					const int preview_grid_h = ph > 0 ? ph : 1;
					std::vector<viewport_grid_line> preview_lines;
					g.shell->grid().build(preview_camera_view,
						preview_grid_w, preview_grid_h, &preview_lines);
					append_drop_marker(preview_lines);
					upload_grid(g.preview_view, preview_lines);
				}

				/* 副窗口的网格按它自己的像素尺寸和相机重新生成：grid.build()
				 * 的密度依赖视口尺寸，直接复用预览条的网格会过密。 */
				if (g.gameview_view && gw > 0 && gh > 0)
				{
					std::vector<viewport_grid_line> game_lines;
					g.shell->grid().build(preview_camera_view, gw, gh,
						&game_lines);
					append_drop_marker(game_lines);
					upload_grid(g.gameview_view, game_lines);
				}

				/* Auto grid keeps the translation snap in step with the cell. */
				if (g.shell->grid().auto_density())
				{
					const float cell = g.shell->grid().effective_cell_size(
						camera_view.distance, grid_h, camera_view.fov_deg);
					if (cell > 0.0f)
						g.shell->snap().translate_step = cell;
				}

				phase0_renderer_render(g.renderer, (float)SDL_GetTicks() / 1000.0f);

				/* V09: bind the freshly rendered attachments.  The UI textures
				 * are only updated when the GPU handle or size changed, so the
				 * runtime HDR/MSAA switches rebind without sampling a stale
				 * texture on the frame after the attachment swap. */
				g.viewport_texture.sync(ui, wg->vgctx,
					g.shell->viewport(),
					phase0_view_color_texture(g.main_view), rw, rh);
				g.preview_texture.sync(ui, wg->vgctx,
					g.shell->preview_viewport(),
					phase0_view_color_texture(g.preview_view), pw, ph);
				if (g.render_settings.depth_preview)
				{
					g.depth_texture.sync(ui, wg->vgctx,
						g.shell->depth_viewport(),
						phase0_view_depth_preview_texture(g.main_view), rw, rh);
				}
				/* 多窗口：把副窗口专属视图的颜色附件绑定到它自己的上下文。 */
				if (g.gameview.ui && g.gameview_view && gw > 0 && gh > 0)
				{
					g.gameview.sync_texture(g.gameview.ui, wg->vgctx,
						phase0_view_color_texture(g.gameview_view), gw, gh);
				}
			}

			/* 游戏视图统计：面板在浮动窗口或主窗口里都刷新（文本不变时不
			 * 调用 set_text，避免每帧重排）。 */
			if (g.gameview.ui)
			{
				char line_a[128];
				char line_b[192];
				int prw = 0, prh = 0;
				if (g.shell)
					g.shell->preview_viewport().get_render_size(&prw, &prh);
				const int uw = host.slots().empty()
					? 0 : host.slots().front().width;
				const int uh = host.slots().empty()
					? 0 : host.slots().front().height;
				std::snprintf(line_a, sizeof line_a, "FPS %d   %.2f ms   MSAA %dx",
					fps.get_fps(), delta * 1000.0f, wg->msaa_samples);
				std::snprintf(line_b, sizeof line_b,
					"对象 %zu   窗口 %zu   编辑器 %dx%d   预览 %dx%d",
					g.scene.objects.size(), host.size(), uw, uh, prw, prh);
				g.gameview.set_stats(line_a, line_b);
			}

			rtc.end();
			/* 两个窗口的录制已经各自完成，这里一次性提交：每个 draw data
			 * 自带所属窗口的 fbo，vgpu_render_frame 在同一个命令缓冲里按
			 * FBO 分 pass。 */
			host.draw_all();
			host.end_frame();
		}

		++frame;
		if (max_frames > 0 && frame == 3)
		{
			ovg_draw_data_t editor = get_draw_list(host.slots().front().canvas);
			printf("INFO draw commands: editor=%zu floaters=%zu\n",
				editor.count, g.floater.floater_count());
			printf("INFO gameview: panel=%llu surface=%s texture=%s\n",
				(unsigned long long)g.gameview_panel,
				g.gameview.surface ? "yes" : "no",
				g.gameview.texture ? "bound" : "none");
			fflush(stdout);
		}
		/* 几何规则自检（rect 判定）已随原型引擎迁移进 dock_floater_host，
		 * 由 vgui_dock_floater_demo 的自测覆盖。 */
		/* 无头自检：用推送的 SDL 鼠标事件走【真实的 vgui 拖动管线】——按下
		 * 游戏视图 tab、一路拖出主窗口右边界、松开——验证 drag_out 回调 /
		 * tear_off 兜底会真正触发（不像 ALLOW_TEAROFF 那样直接入队，绕过
		 * 拖动状态机）。 */
		if (max_frames > 0 && frame == max_frames / 6 && g.shell &&
			g.floater.floater_count() == 0 && std::getenv("VGUI_SIM_DRAG"))
		{
			/* 取值为面板字符串 id（如 "nodegraph"）；未知名则退回游戏视图。 */
			const char* want = std::getenv("VGUI_SIM_DRAG");
			vgui_item_id target = 0;
			if (want && want[0] && !(want[0] == '1' && !want[1]))
			{
				const char* wid = nullptr;
				const vgui_item_id found = vgui_dock_find(g.shell->dock(), want);
				if (found) { target = found; wid = want; }
				if (target)
				{
					printf("PROBE sim drag target id=%s panel=%llu\n", wid,
						(unsigned long long)target);
					fflush(stdout);
				}
			}
			if (!target) target = g.gameview_panel;
			float tx = 0, ty = 0, tw = 0, th = 0;
			if (target && vgui_dock_get_tab_rect(g.shell->dock(), target,
					&tx, &ty, &tw, &th) && tw > 0.0f)
			{
				const float pr = form->pixel_ratio() > 0.0f
					? form->pixel_ratio() : 1.0f;
				const float cx = (tx + tw * 0.5f) / pr;
				const float cy = (ty + th * 0.5f) / pr;
				SDL_Event ev = {};
				ev.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
				ev.button.windowID = form->id;
				ev.button.button = 1;
				ev.button.down = true;
				ev.button.clicks = 1;
				ev.button.x = cx;
				ev.button.y = cy;
				SDL_PushEvent(&ev);
				for (int i = 1; i <= 10; ++i)
				{
					SDL_Event mv = {};
					mv.type = SDL_EVENT_MOUSE_MOTION;
					mv.motion.windowID = form->id;
					mv.motion.x = cx + 60.0f * (float)i;
					mv.motion.y = cy + 6.0f * (float)i;
					mv.motion.xrel = 60.0f;
					mv.motion.yrel = 6.0f;
					mv.motion.state = SDL_BUTTON_LMASK;
					SDL_PushEvent(&mv);
				}
				SDL_Event up = {};
				up.type = SDL_EVENT_MOUSE_BUTTON_UP;
				up.button.windowID = form->id;
				up.button.button = 1;
				up.button.down = false;
				up.button.clicks = 1;
				up.button.x = cx + 620.0f;
				up.button.y = cy + 62.0f;
				SDL_PushEvent(&up);
				printf("PROBE sim drag: tab at (%.0f,%.0f) size %.0fx%.0f, "
					"pushed down + 10 motions + up\n", cx, cy, tw, th);
				fflush(stdout);
			}
		}
		/* 无头自检：中途切一次 MSAA，验证「两个窗口的 FBO + 两套 vgui_context
		 * 的原生纹理」都能跟着重建，不会留下悬挂纹理。同时模拟一次「拖出」——
		 * 直接给浮动窗口工厂入队一个 tear-off 请求（等价于把面板拖出主窗口
		 * 落到其外），下一帧顶部会据此生成无边框浮动窗口承载游戏视图。 */
		if (max_frames > 0 && frame == max_frames / 3 && g.shell)
		{
			viewport_render_settings probe_settings =
				g.shell->viewport_settings();
			probe_settings.msaa_samples =
				probe_settings.msaa_samples == 4 ? 2 : 4;
			g.shell->set_viewport_settings(probe_settings);
			printf("PROBE request MSAA %dx at frame %d\n",
				probe_settings.msaa_samples, frame);
			if (g.gameview_panel && g.floater.floater_count() == 0 &&
				std::getenv("VGUI_ALLOW_TEAROFF"))
			{
				g.floater.request_tear_off(g.gameview_panel);
				printf("PROBE request tear-off of gameview panel at frame %d\n",
					frame);
			}
			fflush(stdout);
		}
		/* 重建后确认两套上下文的原生纹理都已按新句柄重新注册。 */
		if (max_frames > 0 && frame == max_frames / 3 + 3)
		{
			printf("INFO after MSAA rebuild: gameview texture=%s floaters=%zu\n",
				g.gameview.texture ? "bound" : "none",
				g.floater.floater_count());
			fflush(stdout);
		}
		/* 无头自检：若已有浮动窗口，向它投递一次关闭请求，走真实的
		 * SDL_EVENT_WINDOW_CLOSE_REQUESTED → pending_close → 合并回主 Dock
		 * 路径，验证关掉浮动窗口后编辑器继续渲染且面板回到主 Dock。 */
		if (max_frames > 0 && frame == max_frames * 2 / 3
			&& std::getenv("VGUI_ALLOW_MERGE"))
		{
			if (g.floater.floater_count() > 0)
			{
				if (os_window* fw_win = g.floater.floater_window(g.gameview_panel))
				{
					SDL_Event ev = {};
					ev.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
					ev.window.windowID = fw_win->id;
					SDL_PushEvent(&ev);
				}
				printf("PROBE pushed close request for a floating window "
					"(floaters=%zu)\n", g.floater.floater_count());
			}
			else if (g.aux_window)
			{
				SDL_Event ev = {};
				ev.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
				ev.window.windowID = g.aux_window->id;
				SDL_PushEvent(&ev);
				printf("PROBE pushed close request for the aux dock window\n");
			}
			fflush(stdout);
		}
		/* 合并 / 副窗口关闭后确认：浮动窗口或 aux 已销毁、面板回到主 Dock
		 * （gameview.ui 指回主上下文），游戏视图纹理仍绑定。 */
		if (max_frames > 0 && frame == max_frames * 2 / 3 + 3)
		{
			printf("INFO after merge: floaters=%zu aux_alive=%d "
				"gameview_ui_is_main=%d panel=%llu texture=%s\n",
				g.floater.floater_count(),
				g.aux_window ? 1 : 0,
				g.gameview.ui == g.ui ? 1 : 0,
				(unsigned long long)g.gameview_panel,
				g.gameview.texture ? "bound" : "none");
			fflush(stdout);
		}
		if (max_frames > 0 && frame >= max_frames)
			running = false;
	}

	// ---- 清理 ----
	/* 迁移到副 Dock 的 GAME VIEW 先回主 Dock，布局保存才能记录真实归属。 */
	return_gameview_to_main(g);
	/* Save before the shell and floater windows are torn down: capture_layout()
	 * reads the live dock and capture_floaters() samples the OS rectangles. */
	save_editor_layout(g, layout_path);
	/* editor_state is static: its dock_floater_host would otherwise be
	 * destroyed after main() returns, when app_mgr and the window registry are
	 * gone.  Close floaters explicitly while the backend is alive. */
	g.floater.close_all();
	/* The floater contexts that owned the GAME VIEW page are gone (the native
	 * texture was released by floater_closing); drop the cached page
	 * pointers so teardown/diagnostics never see a destroyed context. */
	g.gameview.window = nullptr;
	g.gameview.ui = nullptr;
	g.gameview.dock = nullptr;
	g.gameview.surface = nullptr;
	g.gameview.line1 = nullptr;
	g.gameview.line2 = nullptr;
	const size_t windows_at_exit = host.size();
	const bool gameview_closed = (g.gameview.window == nullptr);
	wg->wait_gpu();
	delete g.shell;
	g.shell = nullptr;
	delete g.context;
	g.context = nullptr;
	/* 纹理按 vgui_context 注册，必须在销毁上下文之前放掉。 */
	g.gameview.release_texture();
	g.viewport_texture.release();
	g.preview_texture.release();
	g.depth_texture.release();
	for (const multiwindow_slot& slot : host.slots())
	{
		vgui_destroy(slot.ui);
		if (slot.window && slot.window->viewport)
			slot.window->viewport->ui = nullptr;
	}
	if (g.renderer)
	{
		phase0_renderer_destroy(g.renderer);
		g.renderer = nullptr;
		g.main_view = nullptr;
		g.preview_view = nullptr;
		g.gameview_view = nullptr;
	}
	/* multiwindow_host 析构时要销毁每窗口的 rvg，必须发生在 free_ctx_cb
	 * 之前；这里显式摘掉所有槽位，不依赖 main 退出时的局部对象顺序。 */
	{
		std::vector<os_window*> attached;
		for (const multiwindow_slot& slot : host.slots())
			attached.push_back(slot.window);
		for (os_window* win : attached)
			host.detach(win);
	}
	delete_font_family(familys);
	free_ctx_cb(cb);
	delete wg;
	printf("frames=%d windows_at_exit=%zu gameview_closed=%d\n", frame,
		windows_at_exit, gameview_closed ? 1 : 0);
	return 0;
}
