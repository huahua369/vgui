#define NOMINMAX
#include <windows.h>
#include <CommCtrl.h>
#include <UIAutomation.h>
#include <UIAutomationCore.h>
#include <UIAutomationCoreApi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <vgui/backend/vgui_uia.h>

namespace {
	constexpr UINT kMsgRefresh = WM_APP + 0x4A0;
	constexpr UINT kMsgAction = WM_APP + 0x4A1;
	constexpr UINT kMsgDetach = WM_APP + 0x4A2;
	constexpr UINT_PTR kSubclassId = 0x56475549u;

	enum class action_kind : UINT
	{
		focus,
		invoke,
		set_value,
		toggle,
		select,
		add_to_selection,
		remove_from_selection,
		expand,
		collapse
	};

	struct node_info
	{
		uint64_t id = 0;
		uint64_t parent_id = 0;
		uint64_t container_id = 0;
		std::vector<uint64_t> children;
		vgui_widget* widget = nullptr;
		vgui_item_id item = 0;
		vgui_a11y_role role = VGUI_A11Y_ROLE_NONE;
		std::string name;
		std::string value;
		std::string automation_id;
		std::string help_text;
		int states = 0;
		float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
		bool enabled = true;
		bool focusable = false;
		bool item_node = false;
		bool tree_item = false;
		bool expandable = false;
		bool offscreen = false;
		bool can_select_multiple = false;
	};

	struct item_key
	{
		vgui_widget* widget = nullptr;
		vgui_item_id item = 0;
		bool tree = false;
		bool operator==(const item_key& other) const noexcept
		{
			return widget == other.widget && item == other.item && tree == other.tree;
		}
	};

	struct item_key_hash
	{
		size_t operator()(const item_key& key) const noexcept
		{
			const size_t a = std::hash<void*>{}(key.widget);
			const size_t b = std::hash<vgui_item_id>{}(key.item);
			return a ^ (b + 0x9e3779b9u + (a << 6) + (a >> 2)) ^
				(key.tree ? 0x85ebca6bu : 0u);
		}
	};

	struct action_request
	{
		action_kind kind = action_kind::focus;
		uint64_t node_id = 0;
		std::string value;
		HRESULT result = UIA_E_ELEMENTNOTAVAILABLE;
	};

	struct bridge_state;
	class provider;

	std::mutex g_states_mutex;
	std::unordered_map<HWND, std::shared_ptr<bridge_state>> g_states;
	std::atomic<uint64_t> g_next_node_id{1};

	std::wstring utf8_to_wide(const std::string& text)
	{
		if (text.empty()) return {};
		const int count = MultiByteToWideChar(CP_UTF8, 0, text.data(),
			(int)text.size(), nullptr, 0);
		if (count <= 0) return {};
		std::wstring result((size_t)count, L'\0');
		MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(),
			result.data(), count);
		return result;
	}

	std::string wide_to_utf8(LPCWSTR text)
	{
		if (!text || !*text) return {};
		const int count = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0,
			nullptr, nullptr);
		if (count <= 1) return {};
		std::string result((size_t)count, '\0');
		WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), count,
			nullptr, nullptr);
		result.pop_back();
		return result;
	}

	BSTR make_bstr(const std::string& text)
	{
		const std::wstring wide = utf8_to_wide(text);
		return SysAllocStringLen(wide.data(), (UINT)wide.size());
	}

	long control_type(vgui_a11y_role role)
	{
		switch (role)
		{
		case VGUI_A11Y_ROLE_PANEL: return UIA_PaneControlTypeId;
		case VGUI_A11Y_ROLE_LABEL: return UIA_TextControlTypeId;
		case VGUI_A11Y_ROLE_BUTTON: return UIA_ButtonControlTypeId;
		case VGUI_A11Y_ROLE_TOGGLE: return UIA_CheckBoxControlTypeId;
		case VGUI_A11Y_ROLE_RADIO: return UIA_RadioButtonControlTypeId;
		case VGUI_A11Y_ROLE_SLIDER: return UIA_SliderControlTypeId;
		case VGUI_A11Y_ROLE_PROGRESS: return UIA_ProgressBarControlTypeId;
		case VGUI_A11Y_ROLE_EDIT:
		case VGUI_A11Y_ROLE_MULTILINE_EDIT: return UIA_EditControlTypeId;
		case VGUI_A11Y_ROLE_LIST: return UIA_ListControlTypeId;
		case VGUI_A11Y_ROLE_LIST_ITEM: return UIA_ListItemControlTypeId;
		case VGUI_A11Y_ROLE_TREE: return UIA_TreeControlTypeId;
		case VGUI_A11Y_ROLE_TREE_ITEM: return UIA_TreeItemControlTypeId;
		case VGUI_A11Y_ROLE_TAB: return UIA_TabItemControlTypeId;
		case VGUI_A11Y_ROLE_TAB_PANEL: return UIA_TabControlTypeId;
		case VGUI_A11Y_ROLE_MENU: return UIA_MenuControlTypeId;
		case VGUI_A11Y_ROLE_MENU_ITEM: return UIA_MenuItemControlTypeId;
		case VGUI_A11Y_ROLE_MENUBAR: return UIA_MenuBarControlTypeId;
		case VGUI_A11Y_ROLE_COMBOBOX: return UIA_ComboBoxControlTypeId;
		case VGUI_A11Y_ROLE_IMAGE: return UIA_ImageControlTypeId;
		case VGUI_A11Y_ROLE_CUSTOM: return UIA_CustomControlTypeId;
		default: return UIA_CustomControlTypeId;
		}
	}

	struct bridge_state : std::enable_shared_from_this<bridge_state>
	{
		HWND hwnd = nullptr;
		vgui_context* context = nullptr;
		DWORD owner_thread = 0;
		int listener = 0;
		std::atomic<bool> closed{ false };
		mutable std::mutex mutex;
		std::unordered_map<uint64_t, node_info> nodes;
		std::unordered_map<vgui_widget*, uint64_t> widget_ids;
		std::unordered_map<item_key, uint64_t, item_key_hash> item_ids;
		uint64_t root_id = 0;
		int context_width = 0;
		int context_height = 0;
		uint64_t snapshot_revision = 0;
		bool snapshot_valid = false;

		uint64_t widget_id(vgui_widget* widget)
		{
			std::lock_guard<std::mutex> lock(mutex);
			auto found = widget_ids.find(widget);
			if (found != widget_ids.end()) return found->second;
			const uint64_t id = g_next_node_id.fetch_add(1,
				std::memory_order_relaxed);
			widget_ids.emplace(widget, id);
			return id;
		}

		uint64_t item_id(vgui_widget* widget, vgui_item_id item, bool tree)
		{
			std::lock_guard<std::mutex> lock(mutex);
			const item_key key{ widget, item, tree };
			auto found = item_ids.find(key);
			if (found != item_ids.end()) return found->second;
			const uint64_t id = g_next_node_id.fetch_add(1,
				std::memory_order_relaxed);
			item_ids.emplace(key, id);
			return id;
		}

		bool get_node(uint64_t id, node_info& out) const
		{
			std::lock_guard<std::mutex> lock(mutex);
			auto found = nodes.find(id);
			if (closed || found == nodes.end()) return false;
			out = found->second;
			return true;
		}

		uint64_t id_for_widget(vgui_widget* widget) const
		{
			std::lock_guard<std::mutex> lock(mutex);
			auto found = widget_ids.find(widget);
			return found == widget_ids.end() ? 0 : found->second;
		}
	};

	void add_child(std::unordered_map<uint64_t, node_info>& nodes,
		uint64_t parent, uint64_t child)
	{
		auto found = nodes.find(parent);
		if (found == nodes.end() || !nodes.count(child)) return;
		auto& children = found->second.children;
		if (std::find(children.begin(), children.end(), child) == children.end())
			children.push_back(child);
	}

	void collect_widget(vgui_widget* widget, void* user)
	{
		if (widget)
			static_cast<std::vector<vgui_widget*>*>(user)->push_back(widget);
	}

	HRESULT make_provider(const std::shared_ptr<bridge_state>& state,
		uint64_t id, IRawElementProviderFragment** out);
	HRESULT make_provider_simple(const std::shared_ptr<bridge_state>& state,
		uint64_t id, IRawElementProviderSimple** out);

	void raise_property(const std::shared_ptr<bridge_state>& state,
		uint64_t node_id, PROPERTYID property, const VARIANT& old_value,
		const VARIANT& new_value)
	{
		IRawElementProviderFragment* fragment = nullptr;
		if (FAILED(make_provider(state, node_id, &fragment))) return;
		IRawElementProviderSimple* simple = nullptr;
		if (SUCCEEDED(fragment->QueryInterface(IID_IRawElementProviderSimple,
			reinterpret_cast<void**>(&simple))))
		{
			UiaRaiseAutomationPropertyChangedEvent(simple, property,
				old_value, new_value);
			simple->Release();
		}
		fragment->Release();
	}

	void raise_automation_event(const std::shared_ptr<bridge_state>& state,
		uint64_t node_id, EVENTID event_id)
	{
		IRawElementProviderFragment* fragment = nullptr;
		if (FAILED(make_provider(state, node_id, &fragment))) return;
		IRawElementProviderSimple* simple = nullptr;
		if (SUCCEEDED(fragment->QueryInterface(IID_IRawElementProviderSimple,
			reinterpret_cast<void**>(&simple))))
		{
			UiaRaiseAutomationEvent(simple, event_id);
			simple->Release();
		}
		fragment->Release();
	}

	void raise_structure_changed(const std::shared_ptr<bridge_state>& state,
		uint64_t root_id)
	{
		IRawElementProviderFragment* fragment = nullptr;
		if (FAILED(make_provider(state, root_id, &fragment))) return;
		IRawElementProviderSimple* simple = nullptr;
		if (SUCCEEDED(fragment->QueryInterface(IID_IRawElementProviderSimple,
			reinterpret_cast<void**>(&simple))))
		{
			UiaRaiseStructureChangedEvent(simple,
				StructureChangeType_ChildrenInvalidated, nullptr, 0);
			simple->Release();
		}
		fragment->Release();
	}

	void refresh_snapshot(const std::shared_ptr<bridge_state>& state)
	{
		if (!state || state->closed || !state->context ||
			GetCurrentThreadId() != state->owner_thread)
			return;
		const uint64_t revision = vgui_context_paint_revision(state->context);
		if (state->snapshot_valid && revision == state->snapshot_revision)
			return;

		std::vector<vgui_widget*> widgets;
		vgui_context_a11y_walk(state->context, collect_widget, &widgets);
		if (widgets.empty()) return;

		std::unordered_map<vgui_widget*, uint64_t> current_widget_ids;
		std::unordered_map<item_key, uint64_t, item_key_hash> current_item_ids;
		std::unordered_map<uint64_t, node_info> next;
		std::unordered_map<vgui_widget*, vgui_a11y_info> widget_infos;
		current_widget_ids.reserve(widgets.size());
		next.reserve(widgets.size() * 2);

		uint64_t root_id = 0;
		const vgui_widget* root_widget = vgui_root(state->context);
		for (vgui_widget* widget : widgets)
		{
			const uint64_t id = state->widget_id(widget);
			current_widget_ids.emplace(widget, id);
			if (widget == root_widget) root_id = id;
			node_info node;
			node.id = id;
			node.widget = widget;
			node.role = vgui_widget_get_a11y_role(widget);
			vgui_a11y_info info = {};
			vgui_widget_get_a11y_info(widget, &info);
			widget_infos.emplace(widget, info);
			node.name = info.name ? info.name : "";
			node.value = info.value ? info.value : "";
			node.states = info.states;
			node.x = info.x;
			node.y = info.y;
			node.w = info.w;
			node.h = info.h;
			node.enabled = vgui_widget_get_enabled(widget) != 0;
			node.focusable = vgui_widget_get_focusable(widget) != 0;
			node.automation_id = vgui_widget_get_id(widget)
				? vgui_widget_get_id(widget) : "";
			const vgui_widget_kind kind = vgui_widget_get_kind(widget);
			if (kind == VGUI_LIST)
				node.can_select_multiple = vgui_list_get_selection_mode(widget) ==
					VGUI_SELECTION_MULTIPLE;
			else if (kind == VGUI_TREE)
				node.can_select_multiple = vgui_tree_get_selection_mode(widget) ==
					VGUI_SELECTION_MULTIPLE;
			next.emplace(id, std::move(node));
		}

		if (!root_id)
			root_id = current_widget_ids.begin()->second;
		int context_width = 0, context_height = 0;
		vgui_context_get_size(state->context, &context_width, &context_height);
		for (auto& [id, node] : next)
			if (!node.item_node)
				node.offscreen = node.x + node.w <= 0.0f || node.y + node.h <= 0.0f ||
					node.x >= context_width || node.y >= context_height;

		for (vgui_widget* widget : widgets)
		{
			const uint64_t id = current_widget_ids[widget];
			node_info& node = next[id];
			vgui_widget* parent = vgui_widget_get_parent(widget);
			if (parent == widget)
				parent = nullptr;
			auto parent_id = current_widget_ids.find(parent);
			if (widget != root_widget)
				node.parent_id = parent_id == current_widget_ids.end()
					? root_id : parent_id->second;
			if (node.parent_id)
				add_child(next, node.parent_id, id);
		}

		for (vgui_widget* widget : widgets)
		{
			const uint64_t container_id = current_widget_ids[widget];
			const vgui_widget_kind kind = vgui_widget_get_kind(widget);
			if (kind == VGUI_LIST)
			{
				const int count = vgui_list_get_count(widget);
				for (int i = 0; i < count; ++i)
				{
					const vgui_item_id item = vgui_list_get_item_at(widget, i);
					if (!item) continue;
					const item_key key{ widget, item, false };
					const uint64_t id = state->item_id(widget, item, false);
					current_item_ids.emplace(key, id);
					node_info node;
					node.id = id;
					node.parent_id = container_id;
					node.container_id = container_id;
					node.widget = widget;
					node.item = item;
					node.role = VGUI_A11Y_ROLE_LIST_ITEM;
					node.name = vgui_list_get_item_text(widget, item)
						? vgui_list_get_item_text(widget, item) : "";
					node.help_text = vgui_list_get_item_detail(widget, item)
						? vgui_list_get_item_detail(widget, item) : "";
					node.states = vgui_list_is_selected(widget, item)
						? VGUI_A11Y_SELECTED : 0;
					if (!vgui_list_get_item_enabled(widget, item))
						node.states |= VGUI_A11Y_DISABLED;
					node.enabled = vgui_list_get_item_enabled(widget, item) != 0;
					node.item_node = true;
					node.focusable = true;
					if (!vgui_list_get_item_rect(widget, item, &node.x, &node.y, &node.w, &node.h))
					{
						node.x = widget_infos[widget].x;
						node.y = widget_infos[widget].y;
						node.w = widget_infos[widget].w;
						node.h = widget_infos[widget].h;
					}
					const vgui_a11y_info& bounds = widget_infos[widget];
					const float right = std::min(node.x + node.w, bounds.x + bounds.w);
					const float bottom = std::min(node.y + node.h, bounds.y + bounds.h);
					node.x = std::max(node.x, bounds.x);
					node.y = std::max(node.y, bounds.y);
					node.w = std::max(0.0f, right - node.x);
					node.h = std::max(0.0f, bottom - node.y);
					node.offscreen = node.w <= 0.0f || node.h <= 0.0f;
					next.emplace(id, std::move(node));
					add_child(next, container_id, id);
				}
			}
			else if (kind == VGUI_TREE)
			{
				std::vector<uint64_t> ancestors;
				const int count = vgui_tree_get_visible_count(widget);
				for (int i = 0; i < count; ++i)
				{
					const vgui_item_id item = vgui_tree_get_visible_item_at(widget, i);
					if (!item) continue;
					const item_key key{ widget, item, true };
					const uint64_t id = state->item_id(widget, item, true);
					const int depth = std::max(0, vgui_tree_get_depth(widget, item));
					const uint64_t parent_id = depth > 0 &&
						(size_t)(depth - 1) < ancestors.size()
						? ancestors[(size_t)(depth - 1)] : container_id;
					if (ancestors.size() > (size_t)depth)
						ancestors.resize((size_t)depth);
					current_item_ids.emplace(key, id);
					node_info node;
					node.id = id;
					node.parent_id = parent_id;
					node.container_id = container_id;
					node.widget = widget;
					node.item = item;
					node.role = VGUI_A11Y_ROLE_TREE_ITEM;
					node.name = vgui_tree_get_item_text(widget, item)
						? vgui_tree_get_item_text(widget, item) : "";
					node.states = vgui_tree_is_selected(widget, item)
						? VGUI_A11Y_SELECTED : 0;
					if (vgui_tree_get_item_expanded(widget, item))
						node.states |= VGUI_A11Y_EXPANDED;
					node.expandable = vgui_tree_item_has_children(widget, item) != 0;
					if (!vgui_tree_get_item_enabled(widget, item))
						node.states |= VGUI_A11Y_DISABLED;
					node.enabled = vgui_tree_get_item_enabled(widget, item) != 0;
					node.item_node = true;
					node.tree_item = true;
					node.focusable = true;
					if (!vgui_tree_get_item_rect(widget, item, &node.x, &node.y, &node.w, &node.h))
					{
						node.x = widget_infos[widget].x;
						node.y = widget_infos[widget].y;
						node.w = widget_infos[widget].w;
						node.h = widget_infos[widget].h;
					}
					const vgui_a11y_info& bounds = widget_infos[widget];
					const float right = std::min(node.x + node.w, bounds.x + bounds.w);
					const float bottom = std::min(node.y + node.h, bounds.y + bounds.h);
					node.x = std::max(node.x, bounds.x);
					node.y = std::max(node.y, bounds.y);
					node.w = std::max(0.0f, right - node.x);
					node.h = std::max(0.0f, bottom - node.y);
					node.offscreen = node.w <= 0.0f || node.h <= 0.0f;
					next.emplace(id, std::move(node));
					add_child(next, parent_id, id);
					ancestors.push_back(id);
				}
				if (!vgui_tree_is_virtual(widget))
				{
					std::function<uint64_t(vgui_item_id,
						std::unordered_set<vgui_item_id>&)> add_selected_path =
						[&](vgui_item_id item,
							std::unordered_set<vgui_item_id>& path_seen) -> uint64_t
					{
						if (!item || !path_seen.insert(item).second) return container_id;
						const item_key key{ widget, item, true };
						const uint64_t id = state->item_id(widget, item, true);
						if (next.count(id)) return id;
						const vgui_item_id parent_item = vgui_tree_get_parent(widget, item);
						const uint64_t parent_id = parent_item
							? add_selected_path(parent_item, path_seen) : container_id;
						current_item_ids.emplace(key, id);
						node_info node;
						node.id = id;
						node.parent_id = parent_id;
						node.container_id = container_id;
						node.widget = widget;
						node.item = item;
						node.role = VGUI_A11Y_ROLE_TREE_ITEM;
						node.name = vgui_tree_get_item_text(widget, item)
							? vgui_tree_get_item_text(widget, item) : "";
						node.states = vgui_tree_is_selected(widget, item)
							? VGUI_A11Y_SELECTED : 0;
						if (vgui_tree_get_item_expanded(widget, item))
							node.states |= VGUI_A11Y_EXPANDED;
						node.expandable = vgui_tree_get_child_count(widget, item) > 0;
						if (!vgui_tree_get_item_enabled(widget, item))
							node.states |= VGUI_A11Y_DISABLED;
						node.enabled = vgui_tree_get_item_enabled(widget, item) != 0;
						node.item_node = true;
						node.tree_item = true;
						node.focusable = true;
						if (vgui_tree_get_item_rect(widget, item, &node.x, &node.y,
							&node.w, &node.h))
						{
							const vgui_a11y_info& bounds = widget_infos[widget];
							const float right = std::min(node.x + node.w,
								bounds.x + bounds.w);
							const float bottom = std::min(node.y + node.h,
								bounds.y + bounds.h);
							node.x = std::max(node.x, bounds.x);
							node.y = std::max(node.y, bounds.y);
							node.w = std::max(0.0f, right - node.x);
							node.h = std::max(0.0f, bottom - node.y);
						}
						node.offscreen = node.w <= 0.0f || node.h <= 0.0f;
						next.emplace(id, std::move(node));
						add_child(next, parent_id, id);
						return id;
					};
					const int selected_count = vgui_tree_get_selected_count(widget);
					for (int i = 0; i < selected_count; ++i)
					{
						std::unordered_set<vgui_item_id> path_seen;
						add_selected_path(vgui_tree_get_selected(widget, i), path_seen);
					}
				}
			}
		}

		std::unordered_map<uint64_t, node_info> previous;
		{
			std::lock_guard<std::mutex> lock(state->mutex);
			previous.swap(state->nodes);
			state->nodes = next;
			state->root_id = root_id;
			state->context_width = context_width;
			state->context_height = context_height;
			state->widget_ids = std::move(current_widget_ids);
			state->item_ids = std::move(current_item_ids);
			state->snapshot_revision = revision;
			state->snapshot_valid = true;
		}

		bool structure_changed = previous.size() != next.size();
		for (const auto& [id, node] : next)
		{
			auto old = previous.find(id);
			if (old == previous.end())
			{
				structure_changed = true;
				continue;
			}
			const node_info& before = old->second;
			if (before.parent_id != node.parent_id ||
				before.children != node.children)
				structure_changed = true;

			if (before.name != node.name)
			{
				VARIANT old_value, new_value;
				VariantInit(&old_value); VariantInit(&new_value);
				old_value.vt = VT_BSTR; old_value.bstrVal = make_bstr(before.name);
				new_value.vt = VT_BSTR; new_value.bstrVal = make_bstr(node.name);
				raise_property(state, id, UIA_NamePropertyId, old_value, new_value);
				VariantClear(&old_value); VariantClear(&new_value);
			}
			if (before.value != node.value)
			{
				VARIANT old_value, new_value;
				VariantInit(&old_value); VariantInit(&new_value);
				old_value.vt = VT_BSTR; old_value.bstrVal = make_bstr(before.value);
				new_value.vt = VT_BSTR; new_value.bstrVal = make_bstr(node.value);
				raise_property(state, id, UIA_ValueValuePropertyId,
					old_value, new_value);
				VariantClear(&old_value); VariantClear(&new_value);
			}
			if (before.enabled != node.enabled)
			{
				VARIANT old_value, new_value;
				VariantInit(&old_value); VariantInit(&new_value);
				old_value.vt = VT_BOOL; old_value.boolVal = before.enabled
					? VARIANT_TRUE : VARIANT_FALSE;
				new_value.vt = VT_BOOL; new_value.boolVal = node.enabled
					? VARIANT_TRUE : VARIANT_FALSE;
				raise_property(state, id, UIA_IsEnabledPropertyId,
					old_value, new_value);
			}
			if ((before.states & VGUI_A11Y_CHECKED) !=
				(node.states & VGUI_A11Y_CHECKED))
			{
				VARIANT old_value, new_value;
				VariantInit(&old_value); VariantInit(&new_value);
				old_value.vt = VT_I4;
				old_value.lVal = (before.states & VGUI_A11Y_CHECKED)
					? ToggleState_On : ToggleState_Off;
				new_value.vt = VT_I4;
				new_value.lVal = (node.states & VGUI_A11Y_CHECKED)
					? ToggleState_On : ToggleState_Off;
				raise_property(state, id, UIA_ToggleToggleStatePropertyId,
					old_value, new_value);
			}
			if ((before.states & VGUI_A11Y_EXPANDED) !=
				(node.states & VGUI_A11Y_EXPANDED))
			{
				VARIANT old_value, new_value;
				VariantInit(&old_value); VariantInit(&new_value);
				old_value.vt = VT_I4;
				old_value.lVal = (before.states & VGUI_A11Y_EXPANDED)
					? ExpandCollapseState_Expanded : ExpandCollapseState_Collapsed;
				new_value.vt = VT_I4;
				new_value.lVal = (node.states & VGUI_A11Y_EXPANDED)
					? ExpandCollapseState_Expanded : ExpandCollapseState_Collapsed;
				raise_property(state, id,
					UIA_ExpandCollapseExpandCollapseStatePropertyId,
					old_value, new_value);
			}
			if (!(before.states & VGUI_A11Y_FOCUSED) &&
				(node.states & VGUI_A11Y_FOCUSED))
				raise_automation_event(state, id,
					UIA_AutomationFocusChangedEventId);
			if (!(before.states & VGUI_A11Y_SELECTED) &&
				(node.states & VGUI_A11Y_SELECTED) && node.item_node)
				raise_automation_event(state, id,
					UIA_SelectionItem_ElementSelectedEventId);
			if ((before.states & VGUI_A11Y_SELECTED) &&
				!(node.states & VGUI_A11Y_SELECTED) && node.item_node)
				raise_automation_event(state, id,
					UIA_SelectionItem_ElementRemovedFromSelectionEventId);
		}
		if (structure_changed)
			raise_structure_changed(state, root_id);
	}

	void a11y_listener(vgui_context*, vgui_widget* widget,
		vgui_a11y_event event, void* user)
	{
		bridge_state* raw = static_cast<bridge_state*>(user);
		if (!raw || raw->closed) return;
		const uint64_t node_id = widget ? raw->id_for_widget(widget) : 0;
		PostMessageW(raw->hwnd, kMsgRefresh, (WPARAM)event,
			(LPARAM)node_id);
	}

	std::shared_ptr<bridge_state> find_state(HWND hwnd)
	{
		std::lock_guard<std::mutex> lock(g_states_mutex);
		auto found = g_states.find(hwnd);
		return found == g_states.end() ? nullptr : found->second;
	}

	HRESULT perform_action(const std::shared_ptr<bridge_state>& state,
		action_request& request)
	{
		if (!state || state->closed || !state->context)
			return UIA_E_ELEMENTNOTAVAILABLE;
		refresh_snapshot(state);
		node_info node;
		if (!state->get_node(request.node_id, node))
			return UIA_E_ELEMENTNOTAVAILABLE;
		if (!node.enabled)
			return UIA_E_ELEMENTNOTENABLED;

		vgui_widget* widget = node.widget;
		if (!widget) return UIA_E_ELEMENTNOTAVAILABLE;
		vgui_context* context = state->context;
		if (node.item_node)
		{
			if (request.kind == action_kind::focus)
			{
				if (node.tree_item)
				{
					vgui_tree_set_cursor(widget, node.item);
					vgui_tree_scroll_to_node(widget, node.item, VGUI_SCROLL_ALIGN_NEAREST);
				}
				else
				{
					vgui_list_set_cursor(widget, node.item);
					vgui_list_scroll_to_item(widget, node.item, VGUI_SCROLL_ALIGN_NEAREST);
				}
				vgui_set_focus(context, widget);
				if (!state->closed) refresh_snapshot(state);
				return S_OK;
			}
			if (request.kind == action_kind::expand ||
				request.kind == action_kind::collapse)
			{
				if (!node.tree_item || !node.expandable)
					return UIA_E_NOTSUPPORTED;
				const int changed = request.kind == action_kind::expand
					? vgui_tree_expand(widget, node.item)
					: vgui_tree_collapse(widget, node.item);
				if (state->closed) return UIA_E_ELEMENTNOTAVAILABLE;
				refresh_snapshot(state);
				return changed ? S_OK : UIA_E_NOTSUPPORTED;
			}
			if (request.kind == action_kind::select ||
				request.kind == action_kind::add_to_selection ||
				request.kind == action_kind::remove_from_selection)
			{
				const bool selected = request.kind !=
					action_kind::remove_from_selection;
				if (request.kind != action_kind::remove_from_selection)
				{
					if (node.tree_item)
					{
						vgui_tree_set_cursor(widget, node.item);
						vgui_tree_scroll_to_node(widget, node.item, VGUI_SCROLL_ALIGN_NEAREST);
					}
					else
					{
						vgui_list_set_cursor(widget, node.item);
						vgui_list_scroll_to_item(widget, node.item, VGUI_SCROLL_ALIGN_NEAREST);
					}
					vgui_set_focus(context, widget);
				}
				if (state->closed) return UIA_E_ELEMENTNOTAVAILABLE;
				if (node.tree_item)
					vgui_tree_select(widget, node.item, selected ? 1 : 0);
				else
					vgui_list_select(widget, node.item, selected ? 1 : 0);
				if (!state->closed) refresh_snapshot(state);
				return state->closed ? UIA_E_ELEMENTNOTAVAILABLE : S_OK;
			}
			return UIA_E_NOTSUPPORTED;
		}

		if (request.kind == action_kind::focus)
		{
			vgui_set_focus(context, widget);
			return S_OK;
		}
		if (request.kind == action_kind::set_value)
		{
			if (node.role != VGUI_A11Y_ROLE_EDIT &&
				node.role != VGUI_A11Y_ROLE_MULTILINE_EDIT)
				return UIA_E_NOTSUPPORTED;
			if (node.states & VGUI_A11Y_READONLY)
				return UIA_E_NOTSUPPORTED;
			vgui_set_focus(context, widget);
			if (state->closed) return UIA_E_ELEMENTNOTAVAILABLE;
			vgui_edit_set_text(widget, request.value.c_str());
			if (state->closed) return UIA_E_ELEMENTNOTAVAILABLE;
			vgui_edit_set_cursor(widget, (int)request.value.size());
			if (!state->closed) refresh_snapshot(state);
			return state->closed ? UIA_E_ELEMENTNOTAVAILABLE : S_OK;
		}
		if (request.kind == action_kind::invoke ||
			request.kind == action_kind::toggle)
		{
			if (node.role != VGUI_A11Y_ROLE_BUTTON &&
				node.role != VGUI_A11Y_ROLE_TOGGLE &&
				node.role != VGUI_A11Y_ROLE_RADIO &&
				node.role != VGUI_A11Y_ROLE_TAB &&
				node.role != VGUI_A11Y_ROLE_MENU_ITEM)
				return UIA_E_NOTSUPPORTED;
			const float x = node.x + node.w * 0.5f;
			const float y = node.y + node.h * 0.5f;
			vgui_input_mouse_move(context, x, y);
			if (state->closed) return UIA_E_ELEMENTNOTAVAILABLE;
			vgui_input_mouse_down(context, 1, x, y, 1);
			if (state->closed) return UIA_E_ELEMENTNOTAVAILABLE;
			vgui_input_mouse_up(context, 1, x, y, 1);
			if (!state->closed) refresh_snapshot(state);
			return state->closed ? UIA_E_ELEMENTNOTAVAILABLE : S_OK;
		}
		return UIA_E_NOTSUPPORTED;
	}

	LRESULT CALLBACK subclass_proc(HWND hwnd, UINT message, WPARAM wparam,
		LPARAM lparam, UINT_PTR, DWORD_PTR ref_data)
	{
		bridge_state* raw_state = reinterpret_cast<bridge_state*>(ref_data);
		std::shared_ptr<bridge_state> state;
		if (raw_state)
			state = raw_state->shared_from_this();
		if (message == WM_GETOBJECT && lparam == UiaRootObjectId && state &&
			!state->closed)
		{
			refresh_snapshot(state);
			uint64_t root_id = 0;
			{
				std::lock_guard<std::mutex> lock(state->mutex);
				root_id = state->root_id;
			}
			IRawElementProviderFragment* fragment = nullptr;
			if (root_id && SUCCEEDED(make_provider(state, root_id, &fragment)))
			{
				IRawElementProviderSimple* simple = nullptr;
				const LRESULT result = SUCCEEDED(fragment->QueryInterface(
					IID_IRawElementProviderSimple,
					reinterpret_cast<void**>(&simple)))
					? UiaReturnRawElementProvider(hwnd, wparam, lparam, simple) : 0;
				if (simple) simple->Release();
				fragment->Release();
				return result;
			}
		}
		if (message == kMsgRefresh && state && !state->closed)
		{
			refresh_snapshot(state);
			if (wparam == VGUI_A11Y_EVENT_ALERT)
			{
				uint64_t root_id = 0;
				{
					std::lock_guard<std::mutex> lock(state->mutex);
					root_id = state->root_id;
				}
				if (root_id)
				{
					raise_automation_event(state, root_id,
						UIA_LiveRegionChangedEventId);
					using raise_notification_fn = HRESULT(WINAPI*)(
						IRawElementProviderSimple*, NotificationKind,
						NotificationProcessing, BSTR, BSTR);
					auto raise_notification = reinterpret_cast<raise_notification_fn>(
						GetProcAddress(GetModuleHandleW(L"uiautomationcore.dll"),
							"UiaRaiseNotificationEvent"));
					const char* announcement =
						vgui_context_get_a11y_announcement(state->context);
					if (raise_notification && announcement && *announcement)
					{
						IRawElementProviderSimple* simple = nullptr;
						if (SUCCEEDED(make_provider_simple(state, root_id, &simple)))
						{
							BSTR text = make_bstr(announcement);
							BSTR activity = SysAllocString(L"vgui");
							if (text && activity)
								raise_notification(simple, NotificationKind_Other,
									NotificationProcessing_ImportantMostRecent,
									text, activity);
							SysFreeString(text);
							SysFreeString(activity);
							simple->Release();
						}
					}
				}
			}
			return 0;
		}
		if (message == kMsgAction && state && lparam && !state->closed)
		{
			action_request* request =
				reinterpret_cast<action_request*>(lparam);
			request->result = perform_action(state, *request);
			return 1;
		}
		if (message == kMsgDetach && state)
		{
			if (state->listener)
				vgui_context_remove_a11y_listener(state->context,
					state->listener);
			state->listener = 0;
			state->closed = true;
			{
				std::lock_guard<std::mutex> lock(g_states_mutex);
				g_states.erase(hwnd);
			}
			RemoveWindowSubclass(hwnd, subclass_proc, kSubclassId);
			return 0;
		}
		if (message == WM_NCDESTROY && state)
		{
			if (state->listener)
				vgui_context_remove_a11y_listener(state->context,
					state->listener);
			state->listener = 0;
			state->closed = true;
			{
				std::lock_guard<std::mutex> lock(g_states_mutex);
				g_states.erase(hwnd);
			}
			RemoveWindowSubclass(hwnd, subclass_proc, kSubclassId);
		}
		return DefSubclassProc(hwnd, message, wparam, lparam);
	}

	class provider final : public IRawElementProviderSimple,
		public IRawElementProviderFragment,
		public IRawElementProviderFragmentRoot,
		public IInvokeProvider,
		public IValueProvider,
		public IToggleProvider,
		public ISelectionProvider,
		public ISelectionItemProvider,
		public IExpandCollapseProvider
	{
	public:
		provider(std::shared_ptr<bridge_state> state, uint64_t id)
			: state_(std::move(state)), id_(id) {}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
		{
			if (!out) return E_POINTER;
			*out = nullptr;
			if (iid == IID_IUnknown || iid == IID_IRawElementProviderSimple)
				*out = static_cast<IRawElementProviderSimple*>(this);
			else if (iid == IID_IRawElementProviderFragment)
				*out = static_cast<IRawElementProviderFragment*>(this);
			else if (iid == IID_IRawElementProviderFragmentRoot)
				*out = static_cast<IRawElementProviderFragmentRoot*>(this);
			else if (iid == IID_IInvokeProvider)
				*out = static_cast<IInvokeProvider*>(this);
			else if (iid == IID_IValueProvider)
				*out = static_cast<IValueProvider*>(this);
			else if (iid == IID_IToggleProvider)
				*out = static_cast<IToggleProvider*>(this);
			else if (iid == IID_ISelectionProvider)
				*out = static_cast<ISelectionProvider*>(this);
			else if (iid == IID_ISelectionItemProvider)
				*out = static_cast<ISelectionItemProvider*>(this);
			else if (iid == IID_IExpandCollapseProvider)
				*out = static_cast<IExpandCollapseProvider*>(this);
			else
				return E_NOINTERFACE;
			AddRef();
			return S_OK;
		}

		ULONG STDMETHODCALLTYPE AddRef() override
		{
			return ++refs_;
		}

		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG remaining = --refs_;
			if (!remaining) delete this;
			return remaining;
		}

		HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* value) override
		{
			if (!value) return E_POINTER;
			*value = ProviderOptions_ServerSideProvider;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID pattern,
			IUnknown** value) override
		{
			if (!value) return E_POINTER;
			*value = nullptr;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			if (pattern == UIA_InvokePatternId &&
				(node.role == VGUI_A11Y_ROLE_BUTTON ||
				 node.role == VGUI_A11Y_ROLE_TAB ||
				 node.role == VGUI_A11Y_ROLE_MENU_ITEM))
				*value = static_cast<IUnknown*>(static_cast<IInvokeProvider*>(this));
			else if (pattern == UIA_TogglePatternId &&
				(node.role == VGUI_A11Y_ROLE_TOGGLE ||
				 node.role == VGUI_A11Y_ROLE_RADIO))
				*value = static_cast<IUnknown*>(static_cast<IToggleProvider*>(this));
			else if (pattern == UIA_ValuePatternId &&
				(node.role == VGUI_A11Y_ROLE_EDIT ||
				 node.role == VGUI_A11Y_ROLE_MULTILINE_EDIT))
				*value = static_cast<IUnknown*>(static_cast<IValueProvider*>(this));
			else if (pattern == UIA_SelectionPatternId &&
				(node.role == VGUI_A11Y_ROLE_LIST ||
				 node.role == VGUI_A11Y_ROLE_TREE))
				*value = static_cast<IUnknown*>(static_cast<ISelectionProvider*>(this));
			else if (pattern == UIA_SelectionItemPatternId && node.item_node)
				*value = static_cast<IUnknown*>(static_cast<ISelectionItemProvider*>(this));
			else if (pattern == UIA_ExpandCollapsePatternId && node.tree_item &&
				node.expandable)
				*value = static_cast<IUnknown*>(static_cast<IExpandCollapseProvider*>(this));
			if (*value) (*value)->AddRef();
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID property,
			VARIANT* value) override
		{
			if (!value) return E_POINTER;
			VariantInit(value);
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			switch (property)
			{
			case UIA_ControlTypePropertyId:
				value->vt = VT_I4; value->lVal = control_type(node.role); break;
			case UIA_NamePropertyId:
				value->vt = VT_BSTR; value->bstrVal = make_bstr(node.name); break;
			case UIA_AutomationIdPropertyId:
				value->vt = VT_BSTR;
				value->bstrVal = make_bstr(node.automation_id); break;
			case UIA_HelpTextPropertyId:
				value->vt = VT_BSTR; value->bstrVal = make_bstr(node.help_text); break;
			case UIA_IsEnabledPropertyId:
				value->vt = VT_BOOL;
				value->boolVal = node.enabled ? VARIANT_TRUE : VARIANT_FALSE; break;
			case UIA_HasKeyboardFocusPropertyId:
				value->vt = VT_BOOL;
				value->boolVal = (node.states & VGUI_A11Y_FOCUSED)
					? VARIANT_TRUE : VARIANT_FALSE; break;
			case UIA_IsKeyboardFocusablePropertyId:
				value->vt = VT_BOOL;
				value->boolVal = node.focusable ? VARIANT_TRUE : VARIANT_FALSE; break;
			case UIA_IsControlElementPropertyId:
			case UIA_IsContentElementPropertyId:
				value->vt = VT_BOOL;
				value->boolVal = node.role == VGUI_A11Y_ROLE_NONE
					? VARIANT_FALSE : VARIANT_TRUE; break;
			case UIA_IsInvokePatternAvailablePropertyId:
				value->vt = VT_BOOL;
				value->boolVal = (node.role == VGUI_A11Y_ROLE_BUTTON ||
					node.role == VGUI_A11Y_ROLE_TAB ||
					node.role == VGUI_A11Y_ROLE_MENU_ITEM)
					? VARIANT_TRUE : VARIANT_FALSE; break;
			case UIA_IsTogglePatternAvailablePropertyId:
				value->vt = VT_BOOL;
				value->boolVal = (node.role == VGUI_A11Y_ROLE_TOGGLE ||
					node.role == VGUI_A11Y_ROLE_RADIO)
					? VARIANT_TRUE : VARIANT_FALSE; break;
			case UIA_IsValuePatternAvailablePropertyId:
				value->vt = VT_BOOL;
				value->boolVal = (node.role == VGUI_A11Y_ROLE_EDIT ||
					node.role == VGUI_A11Y_ROLE_MULTILINE_EDIT)
					? VARIANT_TRUE : VARIANT_FALSE; break;
			case UIA_IsSelectionPatternAvailablePropertyId:
				value->vt = VT_BOOL;
				value->boolVal = (node.role == VGUI_A11Y_ROLE_LIST ||
					node.role == VGUI_A11Y_ROLE_TREE)
					? VARIANT_TRUE : VARIANT_FALSE; break;
			case UIA_IsSelectionItemPatternAvailablePropertyId:
				value->vt = VT_BOOL;
				value->boolVal = node.item_node ? VARIANT_TRUE : VARIANT_FALSE; break;
			case UIA_IsExpandCollapsePatternAvailablePropertyId:
				value->vt = VT_BOOL;
				value->boolVal = node.tree_item && node.expandable
					? VARIANT_TRUE : VARIANT_FALSE; break;
			case UIA_ExpandCollapseExpandCollapseStatePropertyId:
				if (node.tree_item)
				{
					value->vt = VT_I4;
					value->lVal = !node.expandable ? ExpandCollapseState_LeafNode :
						(node.states & VGUI_A11Y_EXPANDED
							? ExpandCollapseState_Expanded : ExpandCollapseState_Collapsed);
				}
				break;
			case UIA_IsOffscreenPropertyId:
				value->vt = VT_BOOL;
				value->boolVal = node.offscreen ? VARIANT_TRUE : VARIANT_FALSE; break;
			case UIA_ToggleToggleStatePropertyId:
				if (node.role == VGUI_A11Y_ROLE_TOGGLE ||
					node.role == VGUI_A11Y_ROLE_RADIO)
				{
					value->vt = VT_I4;
					value->lVal = (node.states & VGUI_A11Y_CHECKED)
						? ToggleState_On : ToggleState_Off;
				}
				break;
			case UIA_ValueValuePropertyId:
				if (node.role == VGUI_A11Y_ROLE_EDIT ||
					node.role == VGUI_A11Y_ROLE_MULTILINE_EDIT)
				{
					value->vt = VT_BSTR; value->bstrVal = make_bstr(node.value);
				}
				break;
			case UIA_LiveSettingPropertyId:
				if (current_id_is_root())
				{
					value->vt = VT_I4; value->lVal = Polite;
				}
				break;
			case UIA_NativeWindowHandlePropertyId:
				if (current_id_is_root())
				{
					value->vt = VT_I4;
					value->lVal = (LONG)(LONG_PTR)state_->hwnd;
				}
				break;
			default:
				break;
			}
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(
			IRawElementProviderSimple** value) override
		{
			if (!value) return E_POINTER;
			*value = nullptr;
			if (!current_id_is_root()) return S_OK;
			return UiaHostProviderFromHwnd(state_->hwnd, value);
		}

		HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection direction,
			IRawElementProviderFragment** value) override
		{
			if (!value) return E_POINTER;
			*value = nullptr;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			uint64_t target = 0;
			if (direction == NavigateDirection_Parent)
				target = node.parent_id;
			else if (direction == NavigateDirection_FirstChild &&
				!node.children.empty() && (!node.tree_item ||
					(node.states & VGUI_A11Y_EXPANDED)))
				target = node.children.front();
			else if (direction == NavigateDirection_LastChild &&
				!node.children.empty() && (!node.tree_item ||
					(node.states & VGUI_A11Y_EXPANDED)))
				target = node.children.back();
			else if (direction == NavigateDirection_NextSibling ||
				direction == NavigateDirection_PreviousSibling)
			{
				node_info parent;
				if (node.parent_id && state_->get_node(node.parent_id, parent))
				{
					auto it = std::find(parent.children.begin(),
						parent.children.end(), id_);
					if (it != parent.children.end())
					{
						if (direction == NavigateDirection_NextSibling &&
							++it != parent.children.end()) target = *it;
						else if (direction == NavigateDirection_PreviousSibling &&
							it != parent.children.begin()) target = *--it;
					}
				}
			}
			return target ? make_provider(state_, target, value) : S_OK;
		}

		HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** value) override
		{
			if (!value) return E_POINTER;
			*value = nullptr;
			if (!current_id_is_root())
			{
				node_info node;
				if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			}
			SAFEARRAY* ids = SafeArrayCreateVector(VT_I4, 0, 3);
			if (!ids) return E_OUTOFMEMORY;
			LONG index = 0;
			LONG value0 = UiaAppendRuntimeId;
			LONG value1 = (LONG)(id_ & 0xFFFFFFFFu);
			LONG value2 = (LONG)(id_ >> 32);
			SafeArrayPutElement(ids, &index, &value0); ++index;
			SafeArrayPutElement(ids, &index, &value1); ++index;
			SafeArrayPutElement(ids, &index, &value2);
			*value = ids;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect* value) override
		{
			if (!value) return E_POINTER;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			RECT client = {};
			POINT origin = {};
			if (!GetClientRect(state_->hwnd, &client) ||
				!ClientToScreen(state_->hwnd, &origin))
				return UIA_E_ELEMENTNOTAVAILABLE;
			int width = 0, height = 0;
			{
				std::lock_guard<std::mutex> lock(state_->mutex);
				width = state_->context_width;
				height = state_->context_height;
			}
			const double sx = std::max(0.0001, width > 0
				? (double)(client.right - client.left) / width : 1.0);
			const double sy = std::max(0.0001, height > 0
				? (double)(client.bottom - client.top) / height : 1.0);
			if (node.offscreen)
			{
				value->left = value->top = value->width = value->height = 0.0;
				return S_OK;
			}
			value->left = origin.x + node.x * sx;
			value->top = origin.y + node.y * sy;
			value->width = node.w * sx;
			value->height = node.h * sy;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** value) override
		{
			if (!value) return E_POINTER;
			*value = nullptr;
			return current_id_is_root() || current_id_exists()
				? S_OK : UIA_E_ELEMENTNOTAVAILABLE;
		}

		HRESULT STDMETHODCALLTYPE SetFocus() override
		{
			return do_action(action_kind::focus);
		}

		HRESULT STDMETHODCALLTYPE get_FragmentRoot(
			IRawElementProviderFragmentRoot** value) override
		{
			if (!value) return E_POINTER;
			*value = nullptr;
			uint64_t root = 0;
			{
				std::lock_guard<std::mutex> lock(state_->mutex);
				root = state_->root_id;
			}
			if (!root || state_->closed) return UIA_E_ELEMENTNOTAVAILABLE;
			provider* result = new (std::nothrow) provider(state_, root);
			if (!result) return E_OUTOFMEMORY;
			*value = static_cast<IRawElementProviderFragmentRoot*>(result);
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE ElementProviderFromPoint(double x, double y,
			IRawElementProviderFragment** value) override
		{
			if (!value) return E_POINTER;
			*value = nullptr;
			if (!current_id_is_root()) return UIA_E_ELEMENTNOTAVAILABLE;
			POINT origin = {};
			RECT client = {};
			if (!ClientToScreen(state_->hwnd, &origin) ||
				!GetClientRect(state_->hwnd, &client))
				return UIA_E_ELEMENTNOTAVAILABLE;
			int width = 0, height = 0;
			std::vector<node_info> nodes;
			{
				std::lock_guard<std::mutex> lock(state_->mutex);
				width = state_->context_width;
				height = state_->context_height;
				nodes.reserve(state_->nodes.size());
				for (const auto& [id, node] : state_->nodes)
					nodes.push_back(node);
			}
			const double sx = std::max(0.0001, width > 0
				? (double)(client.right - client.left) / width : 1.0);
			const double sy = std::max(0.0001, height > 0
				? (double)(client.bottom - client.top) / height : 1.0);
			const double local_x = (x - origin.x) / sx;
			const double local_y = (y - origin.y) / sy;
			uint64_t found_id = id_;
			double found_area = std::numeric_limits<double>::max();
			for (const node_info& node : nodes)
			{
				if (local_x < node.x || local_y < node.y ||
					local_x >= node.x + node.w || local_y >= node.y + node.h)
					continue;
				const double area = (double)node.w * node.h;
				if (area < found_area || (node.item_node && area == found_area))
				{
					found_area = area;
					found_id = node.id;
				}
			}
			return make_provider(state_, found_id, value);
		}

		HRESULT STDMETHODCALLTYPE GetFocus(IRawElementProviderFragment** value) override
		{
			if (!value) return E_POINTER;
			*value = nullptr;
			if (!current_id_is_root()) return UIA_E_ELEMENTNOTAVAILABLE;
			uint64_t found = 0;
			{
				std::lock_guard<std::mutex> lock(state_->mutex);
				for (const auto& [id, node] : state_->nodes)
					if (!node.item_node && (node.states & VGUI_A11Y_FOCUSED))
					{
						found = id;
						break;
					}
				if (!found) found = state_->root_id;
			}
			return found ? make_provider(state_, found, value)
				: UIA_E_ELEMENTNOTAVAILABLE;
		}

		HRESULT STDMETHODCALLTYPE Invoke() override
		{
			return do_action(action_kind::invoke);
		}

		HRESULT STDMETHODCALLTYPE SetValue(LPCWSTR value) override
		{
			if (!value) return E_INVALIDARG;
			return do_action(action_kind::set_value, wide_to_utf8(value));
		}

		HRESULT STDMETHODCALLTYPE get_Value(BSTR* value) override
		{
			if (!value) return E_POINTER;
			*value = nullptr;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			if (node.role != VGUI_A11Y_ROLE_EDIT &&
				node.role != VGUI_A11Y_ROLE_MULTILINE_EDIT)
				return UIA_E_NOTSUPPORTED;
			*value = make_bstr(node.value);
			return *value || node.value.empty() ? S_OK : E_OUTOFMEMORY;
		}

		HRESULT STDMETHODCALLTYPE get_IsReadOnly(BOOL* value) override
		{
			if (!value) return E_POINTER;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			if (node.role != VGUI_A11Y_ROLE_EDIT &&
				node.role != VGUI_A11Y_ROLE_MULTILINE_EDIT)
				return UIA_E_NOTSUPPORTED;
			*value = (node.states & VGUI_A11Y_READONLY) ? TRUE : FALSE;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE Toggle() override
		{
			return do_action(action_kind::toggle);
		}

		HRESULT STDMETHODCALLTYPE get_ToggleState(ToggleState* value) override
		{
			if (!value) return E_POINTER;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			if (node.role != VGUI_A11Y_ROLE_TOGGLE &&
				node.role != VGUI_A11Y_ROLE_RADIO)
				return UIA_E_NOTSUPPORTED;
			*value = (node.states & VGUI_A11Y_CHECKED)
				? ToggleState_On : ToggleState_Off;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE GetSelection(SAFEARRAY** value) override
		{
			if (!value) return E_POINTER;
			*value = nullptr;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			if (node.role != VGUI_A11Y_ROLE_LIST &&
				node.role != VGUI_A11Y_ROLE_TREE)
				return UIA_E_NOTSUPPORTED;
			std::vector<uint64_t> selected;
			{
				std::lock_guard<std::mutex> lock(state_->mutex);
				for (const auto& [id, child] : state_->nodes)
					if (child.container_id == id_ && child.item_node &&
						(child.states & VGUI_A11Y_SELECTED))
						selected.push_back(id);
			}
			SAFEARRAY* result = SafeArrayCreateVector(VT_UNKNOWN, 0,
				(ULONG)selected.size());
			if (!result) return E_OUTOFMEMORY;
			LONG index = 0;
			for (uint64_t item_id : selected)
			{
				IRawElementProviderFragment* item = nullptr;
				if (FAILED(make_provider(state_, item_id, &item)))
				{
					SafeArrayDestroy(result);
					return UIA_E_ELEMENTNOTAVAILABLE;
				}
				IRawElementProviderSimple* simple = nullptr;
				const HRESULT qi = item->QueryInterface(IID_IRawElementProviderSimple,
					reinterpret_cast<void**>(&simple));
				item->Release();
				if (FAILED(qi))
				{
					SafeArrayDestroy(result);
					return qi;
				}
				IUnknown* unknown = static_cast<IUnknown*>(simple);
				const HRESULT hr = SafeArrayPutElement(result, &index, unknown);
				++index;
				simple->Release();
				if (FAILED(hr))
				{
					SafeArrayDestroy(result);
					return hr;
				}
			}
			*value = result;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE get_CanSelectMultiple(BOOL* value) override
		{
			if (!value) return E_POINTER;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			if (node.role != VGUI_A11Y_ROLE_LIST &&
				node.role != VGUI_A11Y_ROLE_TREE)
				return UIA_E_NOTSUPPORTED;
			*value = node.can_select_multiple ? TRUE : FALSE;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE get_IsSelectionRequired(BOOL* value) override
		{
			if (!value) return E_POINTER;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			if (node.role != VGUI_A11Y_ROLE_LIST &&
				node.role != VGUI_A11Y_ROLE_TREE)
				return UIA_E_NOTSUPPORTED;
			*value = FALSE;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE Select() override
		{
			return do_action(action_kind::select);
		}

		HRESULT STDMETHODCALLTYPE AddToSelection() override
		{
			return do_action(action_kind::add_to_selection);
		}

		HRESULT STDMETHODCALLTYPE RemoveFromSelection() override
		{
			return do_action(action_kind::remove_from_selection);
		}

		HRESULT STDMETHODCALLTYPE get_IsSelected(BOOL* value) override
		{
			if (!value) return E_POINTER;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			if (!node.item_node) return UIA_E_NOTSUPPORTED;
			*value = (node.states & VGUI_A11Y_SELECTED) ? TRUE : FALSE;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE get_SelectionContainer(
			IRawElementProviderSimple** value) override
		{
			if (!value) return E_POINTER;
			*value = nullptr;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			if (!node.item_node || !node.container_id)
				return UIA_E_NOTSUPPORTED;
			return make_provider_simple(state_, node.container_id, value);
		}

		HRESULT STDMETHODCALLTYPE Expand() override
		{
			return do_action(action_kind::expand);
		}

		HRESULT STDMETHODCALLTYPE Collapse() override
		{
			return do_action(action_kind::collapse);
		}

		HRESULT STDMETHODCALLTYPE get_ExpandCollapseState(
			ExpandCollapseState* value) override
		{
			if (!value) return E_POINTER;
			node_info node;
			if (!current(node)) return UIA_E_ELEMENTNOTAVAILABLE;
			if (!node.tree_item) return UIA_E_NOTSUPPORTED;
			if (!node.expandable)
				*value = ExpandCollapseState_LeafNode;
			else
				*value = (node.states & VGUI_A11Y_EXPANDED)
					? ExpandCollapseState_Expanded : ExpandCollapseState_Collapsed;
			return S_OK;
		}

	private:
		bool current(node_info& node) const
		{
			return state_ && state_->get_node(id_, node);
		}

		bool current_id_exists() const
		{
			node_info ignored;
			return current(ignored);
		}

		bool current_id_is_root() const
		{
			if (!state_ || state_->closed) return false;
			std::lock_guard<std::mutex> lock(state_->mutex);
			return state_->root_id == id_ && state_->nodes.count(id_) != 0;
		}

		HRESULT do_action(action_kind kind, std::string value = {})
		{
			if (!state_ || state_->closed) return UIA_E_ELEMENTNOTAVAILABLE;
			action_request request;
			request.kind = kind;
			request.node_id = id_;
			request.value = std::move(value);
			if (GetCurrentThreadId() == state_->owner_thread)
				return perform_action(state_, request);
			DWORD_PTR result = 0;
			if (!SendMessageTimeoutW(state_->hwnd, kMsgAction, 0,
				(LPARAM)&request, SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, &result))
				return UIA_E_ELEMENTNOTAVAILABLE;
			return request.result;
		}

		std::atomic<ULONG> refs_{1};
		std::shared_ptr<bridge_state> state_;
		uint64_t id_ = 0;
	};

	HRESULT make_provider(const std::shared_ptr<bridge_state>& state,
		uint64_t id, IRawElementProviderFragment** out)
	{
		if (!out) return E_POINTER;
		*out = nullptr;
		if (!state || state->closed) return UIA_E_ELEMENTNOTAVAILABLE;
		node_info node;
		if (!state->get_node(id, node)) return UIA_E_ELEMENTNOTAVAILABLE;
		provider* result = new (std::nothrow) provider(state, id);
		if (!result) return E_OUTOFMEMORY;
		*out = static_cast<IRawElementProviderFragment*>(result);
		return S_OK;
	}

	HRESULT make_provider_simple(const std::shared_ptr<bridge_state>& state,
		uint64_t id, IRawElementProviderSimple** out)
	{
		if (!out) return E_POINTER;
		*out = nullptr;
		if (!state || state->closed) return UIA_E_ELEMENTNOTAVAILABLE;
		node_info node;
		if (!state->get_node(id, node)) return UIA_E_ELEMENTNOTAVAILABLE;
		provider* result = new (std::nothrow) provider(state, id);
		if (!result) return E_OUTOFMEMORY;
		*out = static_cast<IRawElementProviderSimple*>(result);
		return S_OK;
	}
}

extern "C" int vgui_uia_attach(void* native_window, vgui_context* context)
{
	HWND hwnd = static_cast<HWND>(native_window);
	if (!hwnd || !IsWindow(hwnd) || !context) return 0;
	const DWORD thread = GetWindowThreadProcessId(hwnd, nullptr);
	if (thread != GetCurrentThreadId()) return 0;
	vgui_uia_detach(hwnd);
	auto state = std::make_shared<bridge_state>();
	state->hwnd = hwnd;
	state->context = context;
	state->owner_thread = thread;
	if (!SetWindowSubclass(hwnd, subclass_proc, kSubclassId,
		(DWORD_PTR)state.get()))
		return 0;
	{
		std::lock_guard<std::mutex> lock(g_states_mutex);
		g_states[hwnd] = state;
	}
	state->listener = vgui_context_add_a11y_listener(context, a11y_listener,
		state.get());
	if (!state->listener)
	{
		vgui_uia_detach(hwnd);
		return 0;
	}
	refresh_snapshot(state);
	return 1;
}

extern "C" void vgui_uia_refresh(void* native_window)
{
	HWND hwnd = static_cast<HWND>(native_window);
	auto state = find_state(hwnd);
	if (!state || state->closed) return;
	if (GetCurrentThreadId() == state->owner_thread)
		refresh_snapshot(state);
	else
		PostMessageW(hwnd, kMsgRefresh, VGUI_A11Y_EVENT_NONE, 0);
}

extern "C" void vgui_uia_detach(void* native_window)
{
	HWND hwnd = static_cast<HWND>(native_window);
	auto state = find_state(hwnd);
	if (!state) return;
	if (GetCurrentThreadId() != state->owner_thread)
	{
		PostMessageW(hwnd, kMsgDetach, 0, 0);
		return;
	}
	if (state->listener)
		vgui_context_remove_a11y_listener(state->context, state->listener);
	state->listener = 0;
	state->closed = true;
	RemoveWindowSubclass(hwnd, subclass_proc, kSubclassId);
	std::lock_guard<std::mutex> lock(g_states_mutex);
	g_states.erase(hwnd);
}
