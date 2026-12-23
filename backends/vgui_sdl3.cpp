/*
vgui sdl3实现

创建日期：2026-9-12
*/

#include <pch.h>
#include <SDL3/SDL.h>
#ifdef _WIN32
#include <WinSock2.h>
#include <windows.h>
#include <dwmapi.h>
#include <imm.h>
#pragma comment(lib,"Imm32.lib")
#pragma comment(lib, "dwmapi")
#include <commctrl.h>
#include <ole2.h>
#include <win_core.h>
#endif  
#include <typeindex>
#include <mutex>
#include <array>
#include <cmath>
#include <ovg_c.h>
#include <vgui_internal.h>
#include <vgui/backend/vgui_render_target.h>
#include <vgui/backend/vgui_sdl3.h>
#include "vgui_sdl3_dialog.h"
#include <stb_image.h>

#include <vulkan/vulkan.h>
#ifdef min
#undef min
#undef max
#endif // min

// ---------------------------------------------------------------------------
// gui_viewport: forwards backend device events into the C UI tree.  Lives in
// the backend because the type is declared in vgui_sdl3.h; the core stays
// independent of it (see VGUI_CORE_ONLY builds).
// ---------------------------------------------------------------------------

gui_viewport::~gui_viewport()
{
	if (ui)
	{
		vgui_destroy(ui);
		ui = nullptr;
	}
}

void gui_viewport::trigger(dev_event_t* e)
{
	if (!e) return;
	if (!ui)
	{
		e->ret = 0;
		return;
	}

	int consumed = vgui_dispatch_dev_event(ui, e);
	if (consumed) e->ret = 1;

	io.WantCaptureMouse = vgui_context_wants_mouse(ui) != 0;
	io.WantCaptureKey = vgui_context_wants_keyboard(ui) != 0;
	io.WantTextInput = vgui_context_wants_text_input(ui) != 0;
	vgui_context_get_text_input_rect(ui, &ime_rect.x, &ime_rect.y, &ime_rect.z, &ime_rect.w);

	if (e->type == dev_event_type_e::mouse_move_e && e->v.m)
		e->v.m->cursor = (cursor_st)vgui_context_get_cursor(ui);
}

std::string get_clipboard()
{
	std::string ret = {};
	if (SDL_HasClipboardText())
	{
		auto p = SDL_GetClipboardText();
		if (p)
		{
			ret = p;
			SDL_free((void*)p);
		}
	}
	return ret;
}

void set_clipboard(const char* str)
{
	if (str)
		SDL_SetClipboardText(str);
}

// Install the clipboard bridge (vgui_internal.h) with this translation unit's
// OS clipboard implementation.
namespace {
	struct clipboard_bridge_install
	{
		clipboard_bridge_install()
		{
			vgui_clipboard_get_fn = []() -> std::string { return get_clipboard(); };
			vgui_clipboard_set_fn = [](const char* s) { set_clipboard(s); };
		}
	};
	const clipboard_bridge_install g_clipboard_bridge_install;
} // namespace

void set_col_u8()
{
#ifdef _WIN32 
	system("color 00");
	system("CHCP 65001");
#endif

}
namespace pce {

	void set_property(SDL_Window* w, const char* str, void* p);
	void* get_property(SDL_Window* w, const char* str);


	void set_property(SDL_Window* w, const char* str, void* p)
	{
		SDL_SetPointerProperty(SDL_GetWindowProperties(w), str, p);
	}
	void* get_property(SDL_Window* w, const char* str)
	{
		return SDL_GetPointerProperty(SDL_GetWindowProperties(w), str, 0);
	}

	void* get_windowptr(SDL_Window* w)
	{
#ifdef _WIN32
		return get_property(w, SDL_PROP_WINDOW_WIN32_HWND_POINTER);// "SDL.window.win32.hwnd");
		//return systemInfo.info.win.window;
#elif __ANDROID__
		//return systemInfo.info.android.window;
		return get_property(w, "SDL.window.android.window", );
#endif
		//return &systemInfo.info;
		return 0;
	}

	void show_window(SDL_Window* ptr, bool visible) {

		if (visible)
		{
			auto flags = SDL_GetWindowFlags(ptr);
			SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, (flags & SDL_WINDOW_TOOLTIP || flags & SDL_WINDOW_POPUP_MENU) ? "0" : "1");
			SDL_ShowWindow(ptr);
		}
		else
		{
			SDL_HideWindow(ptr);
		}
	}

	uint32_t get_flags(int fgs)
	{
		uint32_t flags = 0;
		if (fgs == 0)fgs = ef_default;
		if (fgs & ef_borderless)
		{
			flags |= SDL_WINDOW_BORDERLESS;
			SDL_SetHintWithPriority("SDL_BORDERLESS_RESIZABLE_STYLE", "1", SDL_HINT_OVERRIDE);
			SDL_SetHintWithPriority("SDL_BORDERLESS_WINDOWED_STYLE", "1", SDL_HINT_OVERRIDE);

		}
		if (fgs & ef_fullscreen)
			flags |= SDL_WINDOW_FULLSCREEN;
		if (fgs & ef_resizable)
			flags |= SDL_WINDOW_RESIZABLE;
		//flags |= SDL_WINDOW_MOUSE_GRABBED;//锁定鼠标在窗口内
		flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_MOUSE_FOCUS | SDL_WINDOW_INPUT_FOCUS;

		if (fgs & ef_transparent)
			flags |= SDL_WINDOW_TRANSPARENT;
		if (fgs & ef_vulkan)
			flags |= SDL_WINDOW_VULKAN;
		//if (fgs & ef_metal)
		//	flags |= SDL_WINDOW_METAL;
		if (fgs & ef_tooltip)
			flags |= SDL_WINDOW_TOOLTIP;
		if (fgs & ef_popup)
			flags |= SDL_WINDOW_POPUP_MENU;
		else if (fgs & ef_utility)
			flags |= SDL_WINDOW_UTILITY;
		else if (fgs & ef_minimized)
			flags |= SDL_WINDOW_MINIMIZED;
		else if (fgs & ef_maximized)
			flags |= SDL_WINDOW_MAXIMIZED;
		return flags;
	}

}//!pce

/* Borderless-window drag handle.  `data` points at the owning os_window's
 * hit_top (window-points); the top strip is DRAGGABLE, the rest is NORMAL. */
SDL_HitTestResult HitTestCallback2(SDL_Window* win, const SDL_Point* area, void* data)
{
	(void)win;
	const int* top = static_cast<const int*>(data);
	if (top && area && area->y < *top)
		return SDL_HITTEST_DRAGGABLE;
	return SDL_HITTEST_NORMAL;
}





class Timer
{
public:
	float target_fps = 0.0;
	float screen_ticks_per_frame = 0.0f;
	Uint64 started_ticks = 0;
	float extra_time = 0.0;
	Timer()
		:started_ticks{ SDL_GetPerformanceCounter() }
	{}

	void restart() {
		started_ticks = SDL_GetPerformanceCounter();
	}

	float get_time() {
		return (static_cast<float>(SDL_GetPerformanceCounter() - started_ticks) / static_cast<float>(SDL_GetPerformanceFrequency()) * 1000.0f);
	}
	void set_fps(float f) {

		target_fps = f;
		screen_ticks_per_frame = 1000.0f / static_cast<float>(target_fps);
	}
	void fps_sleep()
	{}
};




// 窗口应用管理


#ifdef _WIN32

bool wMessageHook(void* userdata, MSG* msg) {
	auto app = (app_mgr*)userdata;
	if (app && msg)
	{
		switch (msg->message)
		{
		case WM_NCLBUTTONDBLCLK:
			return app->has_maximized(msg->hwnd);	// 禁用无边框双击最大化
		case WM_NCLBUTTONDOWN:
		case WM_NCRBUTTONDOWN:
		case WM_NCMBUTTONDOWN:
			app->nc_down = true;
			app->kncdown();
			break;
		default:
			break;
		}
	}
	return 1;
}
#endif


//判断“点是否在某个 popup 内”
bool point_in_popup(os_window* popup, SDL_Window* target_win, const glm::ivec2& pos) {
	if (!popup || !popup->window) return false;
	if (popup->window != target_win) return false;
	int w, h;
	SDL_GetWindowSizeInPixels(popup->window, &w, &h);
	return pos.x >= 0 && pos.x < w && pos.y >= 0 && pos.y < h;
}
bool is_child_popup(os_window* child, os_window* ancestor) {
	while (child) {
		if (child == ancestor) return true;
		child = child->parent;
	}
	return false;
}
void collect_popups_recursive(os_window* node, std::vector<os_window*>& out) {
	if (!node) return;

	if (node->type == WindowType::PopupMenu) {
		out.push_back(node);
	}

	for (auto* child : node->children) {
		collect_popups_recursive(child, out);
	}
}


os_window::~os_window() {
	disable_accessibility();
	vgpu_destroy_fbo(&fbo);
	delete viewport;
	viewport = nullptr;
	window = 0;
}

bool os_window::enable_accessibility()
{
	if (!window || !viewport || !viewport->ui)
		return false;
	SDL_PropertiesID properties = SDL_GetWindowProperties(window);
	void* hwnd = SDL_GetPointerProperty(properties,
		SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
	accessibility_enabled = vgui_uia_attach(hwnd, viewport->ui) != 0;
	return accessibility_enabled;
}

void os_window::refresh_accessibility()
{
	if (!accessibility_enabled || !window)
		return;
	SDL_PropertiesID properties = SDL_GetWindowProperties(window);
	void* hwnd = SDL_GetPointerProperty(properties,
		SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
	vgui_uia_refresh(hwnd);
}

void os_window::disable_accessibility()
{
	if (!accessibility_enabled || !window)
		return;
	SDL_PropertiesID properties = SDL_GetWindowProperties(window);
	void* hwnd = SDL_GetPointerProperty(properties,
		SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
	vgui_uia_detach(hwnd);
	accessibility_enabled = false;
}

void os_window::set_capture()
{
	SDL_CaptureMouse(1);
}
void os_window::release_capture()
{
	SDL_CaptureMouse(0);
}
void os_window::start_text_input()
{
	if (!SDL_TextInputActive(window))
		SDL_StartTextInput(window);
}
void os_window::stop_text_input()
{
	if (SDL_TextInputActive(window))
		SDL_StopTextInput(window);
}
bool os_window::text_input_active()
{
	return SDL_TextInputActive(window);
}

float os_window::content_scale() const
{
	if (!window)
		return 1.0f;
	float scale = SDL_GetWindowDisplayScale(window);
	if (!std::isfinite(scale) || scale <= 0.0f)
		scale = 1.0f;
	return scale;
}

float os_window::pixel_ratio() const
{
	if (!window)
		return 1.0f;
	int pixel_w = 0, pixel_h = 0;
	int window_w = 0, window_h = 0;
	if (!SDL_GetWindowSizeInPixels(window, &pixel_w, &pixel_h) ||
		!SDL_GetWindowSize(window, &window_w, &window_h) ||
		window_w <= 0 || window_h <= 0)
		return 1.0f;
	const float ratio = (float)pixel_w / (float)window_w;
	if (!std::isfinite(ratio) || ratio <= 0.0f)
		return 1.0f;
	return ratio;
}

bool os_window::sync_ui_scale(bool force)
{
	if (!viewport)
		return false;

	const float next_scale = viewport->ui_scale_override > 0.0f
		? viewport->ui_scale_override : content_scale();
	const float next_ratio = pixel_ratio();
	const bool changed = force ||
		std::fabs(viewport->ui_scale - next_scale) > 1e-5f ||
		std::fabs(viewport->pixel_ratio - next_ratio) > 1e-5f;
	viewport->ui_scale = next_scale;
	viewport->pixel_ratio = next_ratio;
	if (viewport->ui)
		vgui_context_set_ui_scale(viewport->ui, next_scale);
	return changed;
}

// 设置输入法坐标。输入矩形来自 vgui，使用渲染像素；SDL 使用窗口点。
void os_window::set_ime_pos(const glm::ivec4& r) {
	do
	{
		if (r.w < 1 || r.z < 1)break;
#ifdef _WIN320
		auto hWnd = (HWND)pce::get_windowptr(window);
		if (!hWnd)break;
		HIMC hIMC = ::ImmGetContext(hWnd);
		if (hIMC)
		{
			COMPOSITIONFORM cf;
			cf.dwStyle = CFS_POINT;
			RECT rc = { 0 };
			if (r.x > 0 || r.y > 0)
			{
				rc.left = r.x;
				rc.top = r.y;
			}
			cf.rcArea.top = cf.rcArea.left = cf.rcArea.right = cf.rcArea.bottom = 0;
			cf.ptCurrentPos.x = rc.left;//输入法坐标
			cf.ptCurrentPos.y = rc.top;
			::ImmSetCompositionWindow(hIMC, &cf);
			::ImmReleaseContext(hWnd, hIMC);
		}
#else 
		const float ratio = pixel_ratio();
		SDL_Rect rect = {
			(int)std::lround((float)r.x / ratio),
			(int)std::lround((float)r.y / ratio),
			(int)std::lround((float)r.z / ratio),
			(int)std::lround((float)r.w / ratio) };
		if (rect.w < 1) rect.w = 1;
		if (rect.h < 1) rect.h = 1;
		SDL_SetTextInputArea(window, &rect, 0);
#endif
	} while (0);
}
// 禁用窗口鼠标键盘操作。模态窗口用
void os_window::enable_window(bool bEnable)
{
	//#ifdef _WIN32
	//	auto hWnd = (HWND)pce::get_windowptr(window);
	//	EnableWindow(hWnd, bEnable);
	//#endif
	SDL_SetWindowModal(window, bEnable);
}
// 移动鼠标到窗口指定位置（渲染像素）
void os_window::set_mouse_pos(const glm::ivec2& pos)
{
	const float ratio = pixel_ratio();
	SDL_WarpMouseInWindow(window, (float)pos.x / ratio, (float)pos.y / ratio);
}
void os_window::set_mouse_pos_global(const glm::ivec2& pos)
{
	SDL_WarpMouseGlobal(pos.x, pos.y);
}
// 显示/隐藏鼠标
void os_window::show_cursor()
{
	SDL_ShowCursor();
}
void os_window::hide_cursor()
{
	SDL_HideCursor();
}
void os_window::set_hit_test(int top_px)
{
	hit_top = top_px > 0 ? top_px : 0;
	if (window)
		SDL_SetWindowHitTest(window, &HitTestCallback2, &hit_top);
}


app_mgr::app_mgr()
{
	uint32_t f = SDL_INIT_AUDIO | SDL_INIT_VIDEO | SDL_INIT_EVENTS
		| SDL_INIT_GAMEPAD;
#ifdef __ANDROID__
	f |= SDL_INIT_HAPTIC;
#endif
	int kr = SDL_Init(f);
	// F03: 文件 drop 事件接到 vgui 的通用拖放路由；文本 drop 仍然关闭。
	SDL_SetEventEnabled(SDL_EVENT_DROP_FILE, true);
	SDL_SetEventEnabled(SDL_EVENT_DROP_TEXT, false);
	// Enable native IME.
	SDL_SetHintWithPriority(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1", SDL_HINT_OVERRIDE);
	SDL_SetHintWithPriority(SDL_HINT_IME_IMPLEMENTED_UI, "composition", SDL_HINT_OVERRIDE);
#ifdef _DEBUG
	SDL_SetHint(SDL_HINT_RENDER_VULKAN_DEBUG, "true");
#endif
#ifdef __ANDROID__
	SDL_SetHintWithPriority(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "1", SDL_HINT_OVERRIDE);
	SDL_SetHintWithPriority(SDL_HINT_TOUCH_MOUSE_EVENTS, "1", SDL_HINT_OVERRIDE);
#endif

	UpdateMonitors();
	font_ctx = new_font_cache();
	// Native file dialogs live in their own translation unit; referencing the
	// installer here keeps it in the link and wires it into the core bridge.
	vgui_sdl3_install_file_dialog_provider();
}
app_mgr::~app_mgr() {
	shutdown();
	free_font_cache(font_ctx); font_ctx = 0;
	SDL_Quit();
}

bool app_mgr::init_gpu(bool is_vulkan)
{
	return init_gpu(is_vulkan, false);
}

bool app_mgr::init_gpu(bool is_vulkan, bool managed)
{
	if (device)return false;
	// SDL3 在部分平台（Linux）把视频驱动初始化延迟到首次建窗时，而本函数要在
	// 主窗口创建前建 GPU 设备：驱动未就绪时先建一个隐藏小窗触发初始化再销毁。
	if (!SDL_GetCurrentVideoDriver())
	{
		if (SDL_Window* probe = SDL_CreateWindow("", 1, 1, SDL_WINDOW_HIDDEN))
			SDL_DestroyWindow(probe);
	}
	bool debugmode = false;
#ifdef _DEBUG
	debugmode = true;
#endif // _DEBUG 
	// Opt-in debug/test switch: SDL picks the low-power adapter on multi-GPU
	// machines. Default remains the high-performance adapter.
	const char* low_power_hint = SDL_GetHint("SDL_RENDER_GPU_LOW_POWER");
	const bool prefer_low_power = low_power_hint && *low_power_hint == '1';
	if (is_vulkan)
	{
		SDL_PropertiesID props = SDL_CreateProperties();
		SDL_GPUVulkanOptions vo = {};
		VkPhysicalDeviceScalarBlockLayoutFeatures scalarFeatures = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES,
			.pNext = NULL,
			.scalarBlockLayout = VK_TRUE,
		};
		VkPhysicalDeviceVulkan12Features enabledFeatures12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };

		enabledFeatures12.scalarBlockLayout = VK_TRUE;
		// 1b. Vulkan 1.1 复合特性（包含 shaderDrawParameters） 
		VkPhysicalDeviceVulkan11Features vk11Features = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,	   .pNext = &enabledFeatures12, };
		// 其他 1.1 特性默认由驱动填充，我们只关心 shaderDrawParameters
		vk11Features.shaderDrawParameters = VK_TRUE;
		// 以下字段留 0，让 SDL/Vulkan 使用默认值
		vk11Features.storageBuffer16BitAccess = VK_FALSE;
		vk11Features.uniformAndStorageBuffer16BitAccess = VK_FALSE;
		vk11Features.storagePushConstant16 = VK_FALSE;
		vk11Features.storageInputOutput16 = VK_FALSE;
		vk11Features.multiview = VK_FALSE;
		vk11Features.multiviewGeometryShader = VK_FALSE;
		vk11Features.multiviewTessellationShader = VK_FALSE;
		vk11Features.variablePointersStorageBuffer = VK_FALSE;
		vk11Features.variablePointers = VK_FALSE;
		vk11Features.protectedMemory = VK_FALSE;
		// The UI renderer does not use YCbCr conversion, and Intel UHD 630
		// does not expose this optional Vulkan 1.1 feature. Requiring it would
		// make the low-power (integrated GPU) device ineligible.
		vk11Features.samplerYcbcrConversion = prefer_low_power ? VK_FALSE : VK_TRUE;
		const char* devext[] = { VK_KHR_MAINTENANCE_4_EXTENSION_NAME, VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME };
		const char* insext[] = { VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME };
		// 2. 填充 SDL_GPUVulkanOptions
		SDL_GPUVulkanOptions vkOpts = {
			.vulkan_api_version = VK_API_VERSION_1_2,  // 必须 >= 1.2 才能启用 scalarBlockLayout
			.feature_list = &vk11Features,             // pNext 链头
			.vulkan_10_physical_device_features = NULL, // 不需要额外 1.0 特性
			.device_extension_count = 2,
			.device_extension_names = devext,
			.instance_extension_count = 1,
			.instance_extension_names = insext,
		};
		SDL_SetPointerProperty(props, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_OPTIONS_POINTER, &vkOpts);
		SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, "vulkan");
		SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
		SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, debugmode);
		if (prefer_low_power)
			SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_PREFERLOWPOWER_BOOLEAN, true);
		device = SDL_CreateGPUDeviceWithProperties(props);
		SDL_DestroyProperties(props);
	}
	if (!device) {
		// Vulkan 不可用时回落自动驱动（macOS 无 MoltenVK 时选 Metal，其他平台同理）。
		device = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_MSL, debugmode, nullptr);
	}
	if (!device) {
		SDL_Log("GPU device create failed: %s", SDL_GetError());
		return false;
	}
	{
		SDL_PropertiesID props = SDL_GetGPUDeviceProperties(device);
		SDL_Log("vgui GPU device: %s (low_power=%s)",
			SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_NAME_STRING, "?"),
			low_power_hint ? low_power_hint : "0");
	}
	assert(!vgdev);
	vgdev = vgpu_create_device(device, managed);
	if (!vgdev) {
		SDL_Log("Failed to create vgui SDL3 GPU renderer: %s", SDL_GetError());
		SDL_DestroyGPUDevice(device);
		device = nullptr;
		return false;
	}
	return vgpu_device_accepts_work(vgdev);
}
SDL_GPUSampleCount get_gpusamplecount(SDL_GPUDevice* device, SDL_GPUTextureFormat color_fmt = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPUTextureFormat depth_fmt = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT)
{
	SDL_GPUSampleCount sc = SDL_GPU_SAMPLECOUNT_1;
	std::array<SDL_GPUSampleCount, 3> scs = { SDL_GPU_SAMPLECOUNT_8,SDL_GPU_SAMPLECOUNT_4,SDL_GPU_SAMPLECOUNT_2 };
	for (SDL_GPUSampleCount c : scs) {
		if (SDL_GPUTextureSupportsSampleCount(device, color_fmt, c) && SDL_GPUTextureSupportsSampleCount(device, depth_fmt, c))
		{
			sc = c;
			break;
		}
	}
	return sc;
}

namespace {
// User-facing sample count to SDL's enum: round down to the nearest supported
// power of two (3 -> 2, 6 -> 4) and treat anything below 2 as "no MSAA", so a
// sloppy settings value still produces a working context.  vgpu_create_context
// clamps further, per device support.
SDL_GPUSampleCount to_sdl_samplecount(int samples)
{
	if (samples >= 8) return SDL_GPU_SAMPLECOUNT_8;
	if (samples >= 4) return SDL_GPU_SAMPLECOUNT_4;
	if (samples >= 2) return SDL_GPU_SAMPLECOUNT_2;
	return SDL_GPU_SAMPLECOUNT_1;
}
}
void app_mgr::kncdown()
{
	if (nc_down)
	{
		for (auto& it : windows_) {
			if (it->parent) {
				pce::show_window(it->window, false);
			}
		}
		nc_down = false;
	}
}
bool app_mgr::has_maximized(void* nwptr)
{
	int ret = 1;
	for (auto& it : windows_) {
		if (pce::get_windowptr(it->window) == nwptr) {
			auto f = SDL_GetWindowFlags(it->window);
			bool v = (f & SDL_WINDOW_BORDERLESS);
			if (v)
			{
				ret = 0; break;
			}
		}
	}
	return ret;
}
os_window* app_mgr::create(const char* title, int w, int h, uint32_t iflags, bool vsync) {
	SDL_Window* window = 0;
	if (!device || !vgpu_device_accepts_work(vgdev))
		return nullptr;
	auto flags = pce::get_flags(iflags);
	SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "1");
	window = SDL_CreateWindow(title, w, h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
	os_window* p = 0;
	if (window)
	{
		auto win = std::make_unique<os_window>();
		win->window = window;
		pce::set_property(window, "osw.ptr", win.get());
		win->id = SDL_GetWindowID(window);
		win->viewport = new gui_viewport();
		win->viewport->io.mks = &win->viewport->key_state;
		win->viewport->io.ime_rect = &win->viewport->ime_rect;

		SDL_ClaimWindowForGPUDevice(device, window);
		p = win.get();
		windows_.push_back(std::move(win));
		if (!main_window) main_window = p;
		SDL_GPUPresentMode chosen = SDL_GPU_PRESENTMODE_VSYNC; // 垂直同步
		if (!vsync)
		{
			if (SDL_WindowSupportsGPUPresentMode(device, window, SDL_GPU_PRESENTMODE_MAILBOX) &&
				SDL_WindowSupportsGPUSwapchainComposition(device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR)) {
				chosen = SDL_GPU_PRESENTMODE_MAILBOX;
			}
			else if (SDL_WindowSupportsGPUPresentMode(device, window, SDL_GPU_PRESENTMODE_IMMEDIATE) &&
				SDL_WindowSupportsGPUSwapchainComposition(device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR)) {
				chosen = SDL_GPU_PRESENTMODE_IMMEDIATE;
			}
		}

		if (!SDL_SetGPUSwapchainParameters(device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, chosen)) {
			SDL_Log("SetGPUSwapchainParameters failed: %s", SDL_GetError());
		}
		else {
			SDL_Log("Present mode: %s", chosen == SDL_GPU_PRESENTMODE_MAILBOX ? "MAILBOX" : chosen == SDL_GPU_PRESENTMODE_IMMEDIATE ? "IMMEDIATE" : "VSYNC");
		}
		if (chosen == SDL_GPU_PRESENTMODE_MAILBOX) {
			SDL_SetGPUAllowedFramesInFlight(device, 2);
		}
		auto format = SDL_GetGPUSwapchainTextureFormat(device, window);
		if (!vgctx)
		{
			// The sample count is the ovg backend's only anti-aliasing control:
			// building the context with SAMPLECOUNT_1 aliases every vector edge
			// (Canvas, NodeGraph, panels) no matter what later asks for.
			samplecount = to_sdl_samplecount(msaa_samples);
			vgctx = vgpu_create_context(vgdev, format ? format : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT, samplecount);
			if (vgctx)
				samplecount = vgpu_context_samples(vgctx);	// the GPU may clamp it
			msaa_samples = (int)samplecount;
			msaa_requested = msaa_samples;
		}
		assert(vgctx);
		p->fbo = vgpu_create_fbo(vgctx, w, h, window);
		p->sync_ui_scale(true);
	}
	return p;
}
os_window* app_mgr::create2(const char* title, int x, int y, int w, int h, uint32_t iflags, os_window* parent) {
	if (!device || !vgpu_device_accepts_work(vgdev))
		return nullptr;
	SDL_Window* window = 0;
	auto flags = pce::get_flags(iflags);
	if (iflags & ef_tooltip || iflags & ef_popup)
	{
		SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
		window = SDL_CreatePopupWindow(parent ? parent->window : nullptr, x, y, w, h, flags | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_NOT_FOCUSABLE);
		SDL_SetWindowAlwaysOnTop(window, true);
	}
	else {
		SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "1");
		/* Use the flags resolved by get_flags() so ef_borderless / ef_resizable
		 * are honoured for regular windows too (not just popups/tooltips). */
		window = SDL_CreateWindow(title, w, h, flags);
	}
	os_window* p = 0;
	if (window)
	{
		auto win = std::make_unique<os_window>();
		win->window = window;
		p = win.get();
		pce::set_property(window, "osw.ptr", p);
		if (iflags & ef_borderless)
		{
			/* Borderless windows have no OS title bar, so make the top strip of
			 * the window a drag handle through SDL hit-testing.  The host sets
			 * the real strip height via os_window::set_hit_test() once it knows
			 * its title-bar geometry; until then the whole window is draggable. */
			p->hit_top = 0;
			SDL_SetWindowHitTest(window, &HitTestCallback2, &p->hit_top);
		}
		win->id = SDL_GetWindowID(window);
		win->viewport = new gui_viewport();
		win->viewport->io.mks = &win->viewport->key_state;
		win->viewport->io.ime_rect = &win->viewport->ime_rect;
		if (iflags & ef_popup)
			win->type = WindowType::PopupMenu;
		if (iflags & ef_tooltip)
			win->type = WindowType::Tooltip;

		if (parent) {
			parent->children.push_back(p);
			win->parent = parent;
		}
		SDL_ClaimWindowForGPUDevice(device, window);
		windows_.push_back(std::move(win));
		// Popups and tooltips are children, never the main window.
		if (!main_window && !(iflags & (ef_popup | ef_tooltip))) main_window = p;
		auto format = SDL_GetGPUSwapchainTextureFormat(device, window);
		if (!vgctx)
		{
			samplecount = to_sdl_samplecount(msaa_samples);
			vgctx = vgpu_create_context(vgdev, format ? format : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT, samplecount);
			if (vgctx)
				samplecount = vgpu_context_samples(vgctx);
			msaa_samples = (int)samplecount;
			msaa_requested = msaa_samples;
		}
		assert(vgctx);
		p->fbo = vgpu_create_fbo(vgctx, w, h, window);
		p->sync_ui_scale(true);
	}
	return p;
}
int app_mgr::set_msaa_samples(int samples)
{
	if (vgdev && !vgpu_device_accepts_work(vgdev))
		return msaa_samples;

	// Retired contexts outlive the rebuild by one call: the free of a host's
	// native texture is queued against the old context and runs in the next
	// vgui_draw(), so it must still be alive when that happens.
	for (vgpu_ctx_t* retired : retired_ctxs_)
		vgpu_destroy_context(retired);
	retired_ctxs_.clear();

	if (samples < 1)
		samples = 1;
	const SDL_GPUSampleCount wanted = to_sdl_samplecount(samples);

	// Hosts mirror a settings value here every frame, so the no-op path has to
	// be free: only a real change reaches the rebuild below.
	if (vgctx)
	{
		if (vgpu_context_samples(vgctx) == wanted)
		{
			msaa_requested = samples;
			return (int)wanted;
		}
		// Same request as the last rebuild, which the device already clamped
		// down: rebuilding again would recreate the context every frame for a
		// sample count this GPU cannot give.
		if (samples == msaa_requested)
			return (int)vgpu_context_samples(vgctx);
	}

	if (!vgctx)
	{
		msaa_samples = samples;
		msaa_requested = samples;
		samplecount = wanted;
		return (int)wanted;
	}

	// Every window FBO owns an MSAA color texture sized to the old sample count
	// and every recorded draw refers to the old context's pipelines and buffers,
	// so the swap is: drop the FBOs, drop the context, rebuild both.  The GPU has
	// to be idle first -- the previous frame's submission may still be sampling
	// these attachments, and vgpu releases textures immediately.
	if (device && !SDL_WaitForGPUIdle(device) &&
		vgpu_seal_context(vgctx, vgpu_fault::wait_failed, "GPU MSAA switch wait failed"))
		return msaa_samples;
	struct window_slot { os_window* win; int w; int h; };
	std::vector<window_slot> slots;
	slots.reserve(windows_.size());
	for (auto& w : windows_)
	{
		slots.push_back({ w.get(), (int)w->fbo.width, (int)w->fbo.height });
		vgpu_destroy_fbo(&w->fbo);
	}

	SDL_GPUTextureFormat format = slots.empty()
		? SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM
		: SDL_GetGPUSwapchainTextureFormat(device, slots.front().win->window);
	if (format == SDL_GPU_TEXTUREFORMAT_INVALID)
		format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;

	vgpu_ctx_t* retired = nullptr;
	if (vgctx)
	{
		// Keep the old context alive for one more call (see retired_ctxs_):
		// host-side native textures queued their release against it.
		retired = vgctx;
		retired_ctxs_.push_back(vgctx);
		vgctx = nullptr;
	}

	vgctx = vgpu_create_context(vgdev, format,
		SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT, wanted);
	if (!vgctx)
	{
		// A device that refuses the request must not leave the app without a 2D
		// context: fall back to no MSAA and report what is really in effect.
		vgctx = vgpu_create_context(vgdev, format,
			SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT, SDL_GPU_SAMPLECOUNT_1);
	}
	samplecount = vgpu_context_samples(vgctx);
	msaa_samples = (int)samplecount;
	msaa_requested = samples;

	for (const window_slot& slot : slots)
		slot.win->fbo = vgpu_create_fbo(vgctx, slot.w, slot.h, slot.win->window);

	// Offscreen vgui_render_targets bound to the retired context are rebuilt
	// against the new one right here (the GPU is idle and the old context is
	// still alive, exactly what the rebuild needs).  Host-owned native
	// textures are NOT touched -- release/sync them yourself (see the header
	// contract above and vgui_game_editor.cpp).
	vgui_render_target_rebuild_all(retired, vgctx);

	return msaa_samples;
}


os_window* app_mgr::find(uint32_t id) {
	for (auto& w : windows_)
		if (w->id == id) return w.get();
	return nullptr;
}

void app_mgr::destroy(uint32_t id) {
	if (!vgpu_device_cleanup_allowed(vgdev))
		return;
	for (auto it = windows_.begin(); it != windows_.end(); ++it) {
		if ((*it)->id == id) {
			os_window* victim = it->get();
			SDL_ReleaseWindowFromGPUDevice(device, victim->window);
			if (victim->parent == 0)
				SDL_DestroyWindow(victim->window);
			// Never leave main_window / active_viewport_ / children pointing at
			// a window that is about to be freed (multi-window hosts close
			// windows in arbitrary order).
			if (active_viewport_ == victim->viewport) active_viewport_ = nullptr;
			for (auto& w : windows_) {
				if (w.get() == victim) continue;
				for (auto cit = w->children.begin(); cit != w->children.end();)
					cit = (*cit == victim) ? w->children.erase(cit) : cit + 1;
			}
			if (main_window == victim) {
				main_window = nullptr;
				for (auto& w : windows_)
					if (!w->parent) { main_window = w.get(); break; }
			}
			windows_.erase(it);
			return;
		}
	}
}
void app_mgr::wait_gpu()
{
	if (device && vgpu_device_accepts_work(vgdev))
		SDL_WaitForGPUIdle(device);
}

bool app_mgr::prepare_gpu_retirement()
{
	if (!vgpu_prepare_device_retirement(vgdev))
		return false;
	vgui_render_target_retire_device(device);
	return true;
}

void app_mgr::shutdown() {
	if (!vgpu_device_cleanup_allowed(vgdev))
		return;
	wait_gpu();
	const auto destroy_contexts = [this] {
		for (vgpu_ctx_t* retired : retired_ctxs_)
			vgpu_destroy_context(retired);
		retired_ctxs_.clear();
		vgpu_destroy_context(vgctx); vgctx = nullptr;
		vgpu_destroy_device(vgdev); vgdev = nullptr;
	};
	const bool approved = vgpu_device_retirement_approved(vgdev);
	if (approved) {
		main_window = nullptr;
		active_viewport_ = nullptr;
		for (auto& w : windows_) {
			w->fbo.ctx = nullptr;
			w->fbo.window = nullptr;
			vgpu_destroy_fbo(&w->fbo);
			delete w->viewport;
			w->viewport = nullptr;
		}
		destroy_contexts();
	}
	for (auto& w : windows_) {
		SDL_ReleaseWindowFromGPUDevice(device, w->window);
		if (!w->parent)
			SDL_DestroyWindow(w->window);
	}
	windows_.clear();
	if (!approved) destroy_contexts();
	if (device) {
		SDL_DestroyGPUDevice(device);
		device = nullptr;
	}
}

size_t app_mgr::window_count() const { return windows_.size(); }

std::vector<std::unique_ptr<os_window>>& app_mgr::windows() { return windows_; }

void app_mgr::UpdateMonitors()
{
	WantUpdateMonitors = false;
	monitors.clear();
	int display_count = 0;
	SDL_DisplayID* displays = SDL_GetDisplays(&display_count);
	if (!displays)
		return;
	for (int n = 0; n < display_count; n++)
	{
		// Warning: the validity of monitor DPI information on Windows depends on the application DPI awareness settings, which generally needs to be set in the manifest or at runtime.
		SDL_DisplayID display_id = displays[n];
		PlatformMonitor monitor = {};
		SDL_Rect r;
		SDL_GetDisplayBounds(display_id, &r);
		monitor.MainPos = monitor.WorkPos = glm::vec2((float)r.x, (float)r.y);
		monitor.MainSize = monitor.WorkSize = glm::vec2((float)r.w, (float)r.h);
		if (SDL_GetDisplayUsableBounds(display_id, &r) && r.w > 0 && r.h > 0)
		{
			monitor.WorkPos = glm::vec2((float)r.x, (float)r.y);
			monitor.WorkSize = glm::vec2((float)r.w, (float)r.h);
		}
		monitor.DpiScale = SDL_GetDisplayContentScale(display_id); // See https://wiki.libsdl.org/SDL3/README-highdpi for details.
		monitor.PlatformHandle = (void*)(intptr_t)n;
		if (monitor.DpiScale <= 0.0f)
			continue; // Some accessibility applications are declaring virtual monitors with a DPI of 0, see #7902.
		monitors.push_back(monitor);
	}
	SDL_free(displays);

	// A monitor move/scale change can alter every window's content scale.
	sync_ui_scales();
}

void app_mgr::sync_ui_scales()
{
	for (std::unique_ptr<os_window>& window : windows_)
	{
		if (window)
			window->sync_ui_scale();
	}
}
// todo event

void et2key(const SDL_Event* e, keyboard_et* ekm)
{
	if (!e || !(e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP))return;
	int ks = 0;
	auto pk = SDL_GetKeyboardState(&ks);
	int key = (int)e->key.scancode;
	ekm->sym = (e->key.key);
	ekm->keycode = SDL_GetKeyFromScancode(e->key.scancode, e->key.mod, 1);
	ekm->scancode = key;      /**< SDL physical key code - see ::SDL_Scancode for details */
	ekm->mod = e->key.mod;                 /**< current key modifiers */
	ekm->down = e->key.down;        /**< ::SDL_PRESSED or ::SDL_RELEASED */
	ekm->repeat = e->key.repeat;       /**< Non-zero if this is a key repeat */
	static int64_t ts = 0, ts1 = 0;

	if (ekm->repeat > 0) {
		ts += (e->button.timestamp - ts1) * 0.000001;
		ekm->repeat = ekm->repeat;
		//printf("ms: %d\n", ts); ts = 0; ts1 = e->button.timestamp;
	}
	else {
		ts = 0; ts1 = e->button.timestamp;
	}
	int f1 = SDLK_F1;
	// Use the modifiers recorded in the event.  SDL_GetModState() reports the
	// *current* keyboard state, which can already differ from the event when
	// the window processes several queued key events in one frame (fast
	// Ctrl+C/Ctrl+V taps would otherwise look like plain letters).
	int ms = (int)e->key.mod;
	static int kcs[] = { SDLK_END, SDLK_DOWN, SDLK_PAGEDOWN, SDLK_LEFT, 0, SDLK_RIGHT, SDLK_HOME, SDLK_UP, SDLK_PAGEUP, SDLK_INSERT, SDLK_DELETE };
	if ((!(key<SDL_SCANCODE_KP_1 || key> SDL_SCANCODE_KP_PERIOD)) && !(ms & SDL_KMOD_NUM))
	{
		ekm->keycode = kcs[key - SDL_SCANCODE_KP_1];
	}
	//ekm->kn = SDL_GetKeyName(ekm->keycode);
	if (ms & SDL_KMOD_LCTRL || ms & SDL_KMOD_RCTRL)
	{
		ekm->kmod |= KM_CTRL;
	}
	if (ms & SDL_KMOD_LSHIFT || ms & SDL_KMOD_RSHIFT)
	{
		ekm->kmod |= KM_SHIFT;
	}
	if (ms & SDL_KMOD_LALT || ms & SDL_KMOD_RALT)
	{
		ekm->kmod |= KM_ALT;
	}
	if (ms & SDL_KMOD_LGUI || ms & SDL_KMOD_RGUI)
	{
		ekm->kmod |= KM_GUI;
	}

}
gui_io_state_t* app_mgr::io()
{
	return active_viewport_ ? &active_viewport_->io : nullptr;
}
gui_viewport* app_mgr::focus_viewport() const
{
	SDL_Window* focus = SDL_GetKeyboardFocus();
	if (!focus) focus = SDL_GetMouseFocus();
	if (focus)
	{
		for (const auto& w : windows_)
			if (w->window == focus && w->viewport && w->viewport->ui)
				return w->viewport;
	}
	if (active_viewport_ && active_viewport_->ui) return active_viewport_;
	if (main_window && main_window->viewport && main_window->viewport->ui)
		return main_window->viewport;
	return nullptr;
}
void app_mgr::process_event(const SDL_Event* e)
{
	dev_event_t dev = {};
	dev.type = dev_event_type_e::none;
	auto pw = find(e->window.windowID);
	if (pw) {
		active_viewport_ = pw->viewport;
		// Keep the retained UI in sync before converting input coordinates.
		pw->sync_ui_scale();
		/* Non-motion input (click, key, wheel, resize, DPI, ...) may change
		 * visuals without going through a vgui setter, so keep it as an
		 * unconditional dirty signal for on-demand rendering.
		 *
		 * MOUSE_MOTION is deliberately excluded: pointer movement very often
		 * leaves the picture unchanged (e.g. wiggling the mouse over a static
		 * area), and forcing a repaint on every move defeats on-demand mode.
		 * Motion-driven visual changes are covered precisely instead:
		 *   - hover entering/leaving a widget bumps paint_revision (core);
		 *   - custom widgets such as table_view mark their own hover state;
		 *   - hover_anim easing and pointer-driven drags are reported by
		 *     vgui_context_has_active_animation().
		 * should_render() consumes all of these, so a motion only repaints
		 * when something actually changed on screen. */
		if (e->type != SDL_EVENT_MOUSE_MOTION)
			pw->needs_render = true;
	}
	auto pwio = io();
	auto viewport = active_viewport_;
	if (!viewport || !pwio)
		return;
	const float pixel_ratio = viewport->pixel_ratio > 0.0f
		? viewport->pixel_ratio : 1.0f;
	dev.io = pwio;
	switch (e->type) {
	case SDL_EVENT_MOUSE_MOTION:
	{
		mouse_move_et mt = {};
		glm::vec2 window_pos = { e->motion.x,e->motion.y };
		mt.xrel = e->motion.xrel * pixel_ratio;
		mt.yrel = e->motion.yrel * pixel_ratio;	// The relative motion in the XY direction
		mt.which = e->motion.which;		// 鼠标实例 
		dev.type = dev_event_type_e::mouse_move_e;
		glm::ivec2 mouse_pos = {
			(int)std::lround(window_pos.x * pixel_ratio),
			(int)std::lround(window_pos.y * pixel_ratio) };
		mt.x = mouse_pos.x;
		mt.y = mouse_pos.y;			// 鼠标移动坐标
		//pw->hittest(mouse_pos);
		if (pwio) {
			pwio->MousePos = mouse_pos;
			pwio->MouseDelta = { mt.xrel,mt.yrel };
			//int ms = SDL_GetModState();
			//pwio->mks->KeyCtrl = (ms & SDL_KMOD_LCTRL || ms & SDL_KMOD_RCTRL);
			//pwio->mks->KeyShift = (ms & SDL_KMOD_LSHIFT || ms & SDL_KMOD_RSHIFT);
			//pwio->mks->KeyAlt = (ms & SDL_KMOD_LALT || ms & SDL_KMOD_RALT);
			//pwio->mks->KeySuper = (ms & SDL_KMOD_LGUI || ms & SDL_KMOD_RGUI);
		}
		if (viewport->_last_pos != mouse_pos)
		{
			dev.v.m = &mt;
			viewport->trigger(&dev);
		}
		viewport->_last_pos = mouse_pos;
		if ((int)mt.cursor > 0) {
			set_defcursor(mt.cursor);
		}
	}
	break;
	case SDL_EVENT_MOUSE_WHEEL:
	{
		mouse_wheel_et t = {};
		t.which = e->wheel.which;
		int dir = e->wheel.direction;
		t.x = e->wheel.x;
		t.y = e->wheel.y;
		float preciseX = e->wheel.mouse_x;
		float preciseY = e->wheel.mouse_y;
		if (pwio /*&& !pw->_HitTest*/) {
			pwio->wheel = { t.x,t.y };
		}
		dev.v.w = &t;
		dev.type = dev_event_type_e::mouse_wheel_e;
		viewport->trigger(&dev);
	}
	break;
	case SDL_EVENT_FINGER_DOWN:
	case SDL_EVENT_FINGER_UP:
	case SDL_EVENT_FINGER_MOTION:
	{
		finger_et ft = {};
		dev.type = dev_event_type_e::finger_e;
		ft.t = e->type - SDL_EVENT_FINGER_DOWN + 1;
		ft.tid = e->tfinger.fingerID;
		ft.touchId = e->tfinger.fingerID;
		ft.x = e->tfinger.x; ft.y = e->tfinger.y;
		ft.pressure = e->tfinger.pressure;
		if (e->type == SDL_EVENT_FINGER_DOWN)
		{
			//pw->hide_child();
		}
		dev.v.f = &ft;
		viewport->trigger(&dev);

	}break;
	case SDL_EVENT_MOUSE_BUTTON_DOWN:	//1
	case SDL_EVENT_MOUSE_BUTTON_UP:		//0
	{
		mouse_button_et t = {};
		dev.type = dev_event_type_e::mouse_button_e;
		t.which = e->button.which;
		t.button = e->button.button;
		t.down = e->button.down; //SDL_PRESSED; SDL_RELEASED;
		t.clicks = e->button.clicks;
		t.x = (int)std::lround(e->button.x * pixel_ratio);
		t.y = (int)std::lround(e->button.y * pixel_ratio);
		if (t.down)
		{
			pwio->clicks = 0;
		}
		else {
			pwio->clicks = t.clicks;
		}
		pwio->MouseDown[t.button - 1] = t.down;
		dev.v.b = &t;
		viewport->trigger(&dev);
		if (pw && capture_type)
		{
			if (t.down)
			{
				pw->set_capture();		// 锁定鼠标	
			}
			else {
				pw->release_capture();	// 释放鼠标			
				// 开始输入法
				if (pwio->WantTextInput)
				{
					pw->start_text_input();
					pw->set_ime_pos(*pwio->ime_rect);
				}
			}
		}
	}
	break;
	case SDL_EVENT_TEXT_INPUT:
	{
		text_input_et t = {};
		dev.type = dev_event_type_e::text_input_e;
		t.text = (char*)e->text.text;
		dev.v.t = &t;
		viewport->trigger(&dev);
		auto irc = (glm::ivec4*)&t.x;
		pw->set_ime_pos(*irc);
	}
	break;
	case SDL_EVENT_TEXT_EDITING:
	{
		text_editing_et t = {};
		dev.type = dev_event_type_e::text_editing_e;
		t.text = (char*)e->edit.text;
		t.start = e->edit.start;
		t.length = e->edit.length;
		dev.v.e = &t;
		viewport->trigger(&dev);
		auto irc = (glm::ivec4*)&t.x;
		pw->set_ime_pos(*irc);
	}
	break;
	case SDL_EVENT_KEY_DOWN:
	case SDL_EVENT_KEY_UP:
	{
		keyboard_et t = {};
		et2key(e, &t);
		dev.type = dev_event_type_e::keyboard_e;
		pwio->mks->KeysDown[t.scancode & 511] = t.down != 0;
		pwio->mks->KeysDown[SDL_SCANCODE_LSHIFT] = (t.kmod & KM_SHIFT) != 0;
		pwio->mks->KeyShift = (t.kmod & KM_SHIFT);
		pwio->mks->KeyAlt = (t.kmod & KM_ALT);
		pwio->mks->KeyCtrl = (t.kmod & KM_CTRL);
		pwio->mks->KeySuper = (t.kmod & KM_GUI);

		dev.v.k = &t;
		viewport->trigger(&dev);
	}
	break;
	case SDL_EVENT_DROP_BEGIN:
		viewport->drop_text.clear();
		viewport->drop_files.clear();
		break;
	case SDL_EVENT_DROP_POSITION:
	{
		ole_drop_et t = {};
		glm::vec2 window_pos = { e->drop.x, e->drop.y };
		dev.type = dev_event_type_e::ole_drop_e;
		t.x = (int)std::lround(window_pos.x * pixel_ratio);
		t.y = (int)std::lround(window_pos.y * pixel_ratio);
		dev.v.d = &t;
		viewport->trigger(&dev);
		//printf("pos\n");
	}break;
	case SDL_EVENT_DROP_COMPLETE:
	{
		ole_drop_et t = {};
		glm::vec2 window_pos = { e->drop.x, e->drop.y };

		dev.type = dev_event_type_e::ole_drop_e;
		t.x = (int)std::lround(window_pos.x * pixel_ratio);
		t.y = (int)std::lround(window_pos.y * pixel_ratio);
		// F03: 文件列表走通用拖放路由（fmt==1）。
		if (!viewport->drop_files.empty())
		{
			viewport->drop_file_ptrs.clear();
			viewport->drop_file_ptrs.reserve(viewport->drop_files.size());
			for (const std::string& f : viewport->drop_files)
				viewport->drop_file_ptrs.push_back(f.c_str());
			t.str = viewport->drop_file_ptrs.data();
			t.count = (int)viewport->drop_file_ptrs.size();
			t.fmt = 1;
			dev.v.d = &t;
			viewport->trigger(&dev);
			viewport->drop_files.clear();
			viewport->drop_file_ptrs.clear();
			break;
		}
		if (viewport->drop_text.size()) {
			if ('\n' == *viewport->drop_text.rbegin())
				viewport->drop_text.pop_back();
			auto str = viewport->drop_text.data();
			t.str = (const char**)&str;
			t.count = 1;
			dev.v.d = &t;
			viewport->trigger(&dev);
		}
	}break;
	case SDL_EVENT_DROP_TEXT:
	{
		if (e->drop.data)
		{
			viewport->drop_text += (char*)e->drop.data;	viewport->drop_text.push_back('\n');
		}
	}
	break;
	case SDL_EVENT_DROP_FILE:
	{
		// F03: 聚合本批次文件路径，COMPLETE 时一次性交付。
		if (e->drop.data)
		{
			viewport->drop_files.push_back((char*)e->drop.data);
		}
	}
	break;
	case SDL_EVENT_WINDOW_FOCUS_LOST:
	{
		// V01: 窗口切走时结束仍按住的交互（相机导航、Gizmo、行拖拽等），
		// 避免回到窗口后控件以为鼠标还按着。没有进行中的交互时是空操作。
		if (pw && pw->viewport && pw->viewport->ui)
			vgui_input_cancel(pw->viewport->ui);
	}
	break;
	}

}
// R2-2: gamepad -> focus/activation input.  Opens the first connected pad,
// maps face buttons to the keyboard/cancel path and dpad+left stick to
// vgui_focus_navigate with a 350/140ms repeat cadence.  Degrades to a no-op
// without a pad.
void app_mgr::pump_gamepad()
{
	if (!gamepad)
	{
		int count = 0;
		SDL_JoystickID* pads = SDL_GetGamepads(&count);
		if (pads)
		{
			if (count > 0)
				gamepad = SDL_OpenGamepad(pads[0]);
			SDL_free(pads);
		}
		if (!gamepad)
			return;
	}
	if (!SDL_GamepadConnected(gamepad))
	{
		SDL_CloseGamepad(gamepad);
		gamepad = nullptr;
		return;
	}

	// Follow the focused OS window instead of hard-coding the first one:
	// gamepad navigation must land in the window the user is looking at.
	gui_viewport* vp = focus_viewport();
	if (!vp || !vp->ui)
		return;
	vgui_context* ui = vp->ui;
	const Uint64 now = SDL_GetTicks();

	// Face buttons (edge triggered): A -> Enter (activates the focused
	// widget), B -> Escape/cancel, Y -> menu key, Start -> F10 menubar.
	const struct { SDL_GamepadButton btn; int key; bool cancel; } face[4] = {
		{ SDL_GAMEPAD_BUTTON_SOUTH, VGUI_KEY_ENTER, false },
		{ SDL_GAMEPAD_BUTTON_EAST, 0, true },
		{ SDL_GAMEPAD_BUTTON_WEST, VGUI_KEY_MENU, false },
		{ SDL_GAMEPAD_BUTTON_START, VGUI_KEY_F10, false },
	};
	for (int i = 0; i < 4; ++i)
	{
		const bool down = SDL_GetGamepadButton(gamepad, face[i].btn) != 0;
		if (down && !gamepad_prev_btn[i])
		{
			if (face[i].cancel)
			{
				// Escape may close an overlay or cancel a popup edit on key-down.
				// Do not send key-up to the newly exposed control.
				if (!vgui_input_key(ui, VGUI_KEY_ESCAPE, 1, 0))
					vgui_input_cancel(ui);
			}
			else
				vgui_input_key(ui, face[i].key, 1, 0);
		}
		else if (!down && gamepad_prev_btn[i] && !face[i].cancel)
		{
			vgui_input_key(ui, face[i].key, 0, 0);
		}
		gamepad_prev_btn[i] = down;
	}

	// Directions: dpad OR left stick (dead-zone 0.35, dominant axis), routed
	// to vgui_focus_navigate with a 350ms initial delay and 140ms repeat.
	const bool dpad[4] = {
		SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_DPAD_UP) != 0,
		SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_DPAD_DOWN) != 0,
		SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_DPAD_LEFT) != 0,
		SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) != 0,
	};
	const float lx = SDL_GetGamepadAxis(gamepad,
		SDL_GAMEPAD_AXIS_LEFTX) / 32768.0f;
	const float ly = SDL_GetGamepadAxis(gamepad,
		SDL_GAMEPAD_AXIS_LEFTY) / 32768.0f;
	bool stick[4] = {};
	if (std::fabs(lx) > 0.35f || std::fabs(ly) > 0.35f)
	{
		if (std::fabs(ly) >= std::fabs(lx))
			stick[ly < 0.0f ? 0 : 1] = true;
		else
			stick[lx < 0.0f ? 2 : 3] = true;
	}
	const vgui_nav_direction dirs[4] = { VGUI_NAV_UP, VGUI_NAV_DOWN,
		VGUI_NAV_LEFT, VGUI_NAV_RIGHT };
	for (int d = 0; d < 4; ++d)
	{
		const bool held = dpad[d] || stick[d];
		if (held && !gamepad_dir_held[d])
		{
			vgui_focus_navigate(ui, dirs[d]);
			gamepad_next_repeat[d] = now + 350;
		}
		else if (held && now >= gamepad_next_repeat[d])
		{
			vgui_focus_navigate(ui, dirs[d]);
			gamepad_next_repeat[d] = now + 140;
		}
		gamepad_dir_held[d] = held;
	}
}

int app_mgr::get_event()
{
	int ts = 0;
	SDL_Event e = {};
	while (SDL_PollEvent(&e) != 0)
	{
		if (e.type == SDL_EVENT_QUIT) {
			ts = -1; break;
		}
		switch (e.type)
		{
		case SDL_EVENT_DISPLAY_ORIENTATION:
		case SDL_EVENT_DISPLAY_ADDED:
		case SDL_EVENT_DISPLAY_REMOVED:
		case SDL_EVENT_DISPLAY_MOVED:
		case SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED:
		{
			WantUpdateMonitors = true;
			UpdateMonitors();
			break;
		}
		case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
		{
			/* The backend does not own window lifetime: it only records the
			 * request on the os_window so a multi-window host can destroy the
			 * window and drop its slot.  Single-window hosts are unaffected --
			 * SDL still emits SDL_EVENT_QUIT when the last window closes. */
			os_window* win = find(e.window.windowID);
			if (win)
				win->pending_close = true;
			break;
		}
		}
		process_event(&e);
	}
	// Hosts normally call get_event() once per frame.  Re-syncing here also
	// covers content-scale changes delivered without a window event.
	sync_ui_scales();
	for (const std::unique_ptr<os_window>& window : windows_)
		if (window)
			window->refresh_accessibility();
	pump_gamepad();
	return ts;
}

void app_mgr::set_render_on_change(bool enabled)
{
	if (render_on_change == enabled) return;
	render_on_change = enabled;
	/* Whichever direction, force one repaint so the mode change itself is
	 * visible and every window has a fresh revision snapshot. */
	request_render(nullptr);
}

bool app_mgr::should_render(const os_window* w) const
{
	if (!w) return false;
	if (!render_on_change) return true;              /* master off: legacy path */
	if (!w->render_on_change) return true;           /* per-window opt-out */
	if (w->needs_render || w->settle_frames > 0) return true;
	const vgui_context* ui = w->viewport ? w->viewport->ui : nullptr;
	if (!ui) return false;                           /* no UI -> nothing changes */
	if (vgui_context_paint_revision(ui) != w->last_paint_revision)
		return true;
	if (vgui_context_has_active_animation(ui))
		return true;
	return false;
}

void app_mgr::note_rendered(os_window* w)
{
	if (!w) return;
	w->needs_render = false;
	if (w->settle_frames > 0) --w->settle_frames;
	const vgui_context* ui = w->viewport ? w->viewport->ui : nullptr;
	if (ui)
		w->last_paint_revision = vgui_context_paint_revision(ui);
}

void app_mgr::request_render(os_window* w)
{
	if (w) { w->request_render(); return; }
	for (auto& p : windows_)
		if (p) p->request_render();
}

void app_mgr::set_syscursor(int type)
{
	if (type < 0)type = 0;
	if (type < SDL_SYSTEM_CURSOR_COUNT)
	{
		auto& psc = system_cursor[type];
		if (!psc)
			psc = SDL_CreateSystemCursor((SDL_SystemCursor)type);
		if (psc)
		{
			SDL_SetCursor(psc);
		}
	}
}
void app_mgr::set_defcursor(cursor_st t)
{
	switch (t)
	{
	case cursor_st::cursor_arrow:
		set_syscursor(SDL_SYSTEM_CURSOR_DEFAULT);
		break;
	case cursor_st::cursor_ibeam:
		set_syscursor(SDL_SYSTEM_CURSOR_TEXT);
		break;
	case cursor_st::cursor_wait:
		set_syscursor(SDL_SYSTEM_CURSOR_WAIT);
		break;
	case cursor_st::cursor_no:
		set_syscursor(SDL_SYSTEM_CURSOR_NOT_ALLOWED);
		break;
	case cursor_st::cursor_hand:
		set_syscursor(SDL_SYSTEM_CURSOR_POINTER);
		break;
	case cursor_st::cursor_size_h:
		set_syscursor(SDL_SYSTEM_CURSOR_EW_RESIZE);
		break;
	case cursor_st::cursor_size_v:
		set_syscursor(SDL_SYSTEM_CURSOR_NS_RESIZE);
		break;
	default:
		break;
	}
}

FpsCounter::FpsCounter()
{}

FpsCounter::~FpsCounter()
{}
float FpsCounter::tick()
{
	float delta = 0.0f;
	do {
		uint32_t curr_time = SDL_GetTicks();
		if (prev_time > 0)
		{
			delta = (float)(curr_time - prev_time) / 1000.0f;
			avg_delta = avg_delta * (1.0 - talpha) + delta * talpha;
			cfps = 1.0 / avg_delta;
			cfps1 = 1.0 / delta;
		}
		prev_time = curr_time;
	} while (0);
	return delta;
}

int FpsCounter::get_fps()
{
	return cfps;
}
const char* FpsCounter::c_str()
{
	str = std::to_string(cfps);
	return str.c_str();
}

draw_datas_cx::draw_datas_cx()
{}

draw_datas_cx::~draw_datas_cx()
{}
void draw_datas_cx::clear()
{
	v.clear(); data.clear();
}
void draw_datas_cx::set(vg_fbo_t* p)
{
	fbo = p;
}
void draw_datas_cx::add(rvg_t* p)
{
	if (p)
	{
		v.push_back(p);
		auto d = get_draw_list(p);
		d.fbo = fbo;
		data.push_back(d);
	}
}
void draw_datas_cx::render(vgpu_ctx_t* ctx)
{
	if (!ctx || !fbo || data.empty())return;
	vgpu_render_frame(ctx, data.data(), data.size());
}

//----------------------------------------------------------------------------
// 原生 GPU 纹理桥
//----------------------------------------------------------------------------

static SDL_GPUTextureFormat vgui_sdl3_texture_format(vgui_texture_format format)
{
	switch (format)
	{
	case VGUI_TEXTURE_FORMAT_RGBA8:      return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
	case VGUI_TEXTURE_FORMAT_BGRA8:      return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
	case VGUI_TEXTURE_FORMAT_RGBA8_SRGB: return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
	case VGUI_TEXTURE_FORMAT_BGRA8_SRGB: return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
	case VGUI_TEXTURE_FORMAT_RGBA16F:    return SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
	case VGUI_TEXTURE_FORMAT_RGBA32F:    return SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
	case VGUI_TEXTURE_FORMAT_R16F:       return SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
	case VGUI_TEXTURE_FORMAT_R32F:       return SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
	default:                             return SDL_GPU_TEXTUREFORMAT_INVALID;
	}
}

static void vgui_sdl3_release_native(vgui_texture* texture)
{
	if (!texture) return;
	auto* gpu_ctx = static_cast<vgpu_ctx_t*>(texture->native_ctx);
	if (gpu_ctx)
		vgpu_texture_fini_native(gpu_ctx, &texture->native);
	texture->image.id = 0;
	texture->native_ctx = nullptr;
	texture->native_texture = nullptr;
}

vgui_texture* vgui_sdl3_texture_create_native(vgui_context* ui, vgpu_ctx_t* gpu_ctx,
	SDL_GPUTexture* native_texture, int width, int height, vgui_texture_format format)
{
	if (!ui || !gpu_ctx || !native_texture || width <= 0 || height <= 0)
		return nullptr;
	const SDL_GPUTextureFormat sdl_format = vgui_sdl3_texture_format(format);
	if (sdl_format == SDL_GPU_TEXTUREFORMAT_INVALID)
		return nullptr;

	vgui_texture* texture = vgui_texture_create_native_internal(ui, width, height, format);
	if (!texture)
		return nullptr;

	ovg_texture_t native = {};
	if (!vgpu_texture_init_native(gpu_ctx, &native, native_texture,
		width, height, sdl_format))
	{
		vgui_texture_destroy(texture);
		return nullptr;
	}

	texture->stride = width * vgui_texture_bpp(format);
	vgui_texture_bind_native(texture, &native, gpu_ctx, native_texture, vgui_sdl3_release_native);
	return texture;
}

int vgui_sdl3_texture_update_native(vgui_texture* texture, vgpu_ctx_t* gpu_ctx,
	SDL_GPUTexture* native_texture, int width, int height, vgui_texture_format format)
{
	if (!texture || texture->cpu || !gpu_ctx || !native_texture || width <= 0 || height <= 0)
		return 0;
	const SDL_GPUTextureFormat sdl_format = vgui_sdl3_texture_format(format);
	if (sdl_format == SDL_GPU_TEXTUREFORMAT_INVALID)
		return 0;
	if (texture->native_ctx && texture->native_ctx != gpu_ctx)
		return 0;

	if (texture->native.image.id == 0)
	{
		ovg_texture_t native = {};
		if (!vgpu_texture_init_native(gpu_ctx, &native, native_texture,
			width, height, sdl_format))
			return 0;
	texture->width = width;
	texture->height = height;
	texture->stride = width * vgui_texture_bpp(format);
	texture->format = format;
	vgui_texture_bind_native(texture, &native, gpu_ctx, native_texture,
		vgui_sdl3_release_native);
}
	else
	{
		if (!vgpu_texture_update_native(gpu_ctx, &texture->native, native_texture,
			width, height, sdl_format))
			return 0;
		texture->width = width;
		texture->height = height;
		texture->stride = width * vgui_texture_bpp(format);
		texture->format = format;
		texture->image = texture->native.image;
		texture->image.valid = false;
		texture->native_texture = native_texture;
	}

	vgui_texture_mark_layout_dirty(texture);
	return 1;
}

//----------------------------------------------------------------------------
// SDL3 backend bridge: SDL key/mod translation and the dev_event_t adapter.
// Owns the SDL3-specific mapping; the core exposes portable vgui_key codes
// through vgui_input_key().  Declarations in vgui_internal.h.
//----------------------------------------------------------------------------

namespace {

	static int vgui_translate_sdl_key(int keycode)
	{
		switch (keycode)
		{
		case SDLK_BACKSPACE: return VGUI_KEY_BACKSPACE;
		case SDLK_TAB: return VGUI_KEY_TAB;
		case SDLK_RETURN:
		case SDLK_KP_ENTER: return VGUI_KEY_ENTER;
		case SDLK_ESCAPE: return VGUI_KEY_ESCAPE;
		case SDLK_DELETE: return VGUI_KEY_DELETE;
		case SDLK_LEFT: return VGUI_KEY_LEFT;
		case SDLK_RIGHT: return VGUI_KEY_RIGHT;
		case SDLK_UP: return VGUI_KEY_UP;
		case SDLK_DOWN: return VGUI_KEY_DOWN;
		case SDLK_HOME: return VGUI_KEY_HOME;
		case SDLK_END: return VGUI_KEY_END;
		case SDLK_PAGEUP: return VGUI_KEY_PAGE_UP;
		case SDLK_PAGEDOWN: return VGUI_KEY_PAGE_DOWN;
		case SDLK_INSERT: return VGUI_KEY_INSERT;
		case SDLK_F1: return VGUI_KEY_F1;
		case SDLK_F2: return VGUI_KEY_F2;
		case SDLK_F3: return VGUI_KEY_F3;
		case SDLK_F4: return VGUI_KEY_F4;
		case SDLK_F5: return VGUI_KEY_F5;
		case SDLK_F6: return VGUI_KEY_F6;
		case SDLK_F7: return VGUI_KEY_F7;
		case SDLK_F8: return VGUI_KEY_F8;
		case SDLK_F9: return VGUI_KEY_F9;
		case SDLK_F10: return VGUI_KEY_F10;
		case SDLK_F11: return VGUI_KEY_F11;
		case SDLK_F12: return VGUI_KEY_F12;
		default: break;
		}

		if (keycode >= SDLK_A && keycode <= SDLK_Z)
			return 'A' + (keycode - SDLK_A);
		if (keycode >= SDLK_0 && keycode <= SDLK_9)
			return '0' + (keycode - SDLK_0);
		if (keycode > 0 && keycode < 128)
			return keycode;
		return 0;
	}

	static int vgui_translate_kmod(int kmod)
	{
		int mods = VGUI_MOD_NONE;
		if (kmod & KM_SHIFT) mods |= VGUI_MOD_SHIFT;
		if (kmod & KM_CTRL) mods |= VGUI_MOD_CTRL;
		if (kmod & KM_ALT) mods |= VGUI_MOD_ALT;
		if (kmod & KM_GUI) mods |= VGUI_MOD_GUI;
		return mods;
	}

	static void vgui_ime_rect_to_event(vgui_context* ctx, int* x, int* y, int* w, int* h)
	{
		vgui_context_get_text_input_rect(ctx, x, y, w, h);
	}

} // anonymous namespace

int vgui_dispatch_dev_event(vgui_context* ctx, dev_event_t* e)
{
	if (!ctx || !e) return 0;

	int ret = 0;
	switch (e->type)
	{
	case dev_event_type_e::mouse_move_e:
	{
		mouse_move_et* m = e->v.m;
		if (!m) break;
		ret = vgui_input_mouse_move(ctx, (float)m->x, (float)m->y);
		m->cursor = (cursor_st)vgui_context_get_cursor(ctx);
		break;
	}
	case dev_event_type_e::mouse_button_e:
	{
		mouse_button_et* b = e->v.b;
		if (!b) break;
		if (b->down)
			ret = vgui_input_mouse_down(ctx, (int)b->button, (float)b->x, (float)b->y, (int)b->clicks);
		else
			ret = vgui_input_mouse_up(ctx, (int)b->button, (float)b->x, (float)b->y, (int)b->clicks);
		break;
	}
	case dev_event_type_e::mouse_wheel_e:
	{
		mouse_wheel_et* w = e->v.w;
		if (!w) break;
		ret = vgui_input_mouse_wheel(ctx, (float)w->x, (float)w->y);
		break;
	}
	case dev_event_type_e::keyboard_e:
	{
		keyboard_et* k = e->v.k;
		if (!k) break;
		int key = vgui_translate_sdl_key(k->keycode ? k->keycode : k->sym);
		int mods = vgui_translate_kmod(k->kmod);
		ret = vgui_input_key(ctx, key, k->down ? 1 : 0, mods);
		break;
	}
	case dev_event_type_e::text_input_e:
	{
		text_input_et* t = e->v.t;
		if (!t) break;
		ret = vgui_input_text(ctx, t->text ? t->text : "");
		vgui_ime_rect_to_event(ctx, &t->x, &t->y, &t->w, &t->h);
		break;
	}
	case dev_event_type_e::text_editing_e:
	{
		text_editing_et* t = e->v.e;
		if (!t) break;
		ret = vgui_input_editing(ctx, t->text ? t->text : "", t->start, t->length);
		vgui_ime_rect_to_event(ctx, &t->x, &t->y, &t->w, &t->h);
		break;
	}
	case dev_event_type_e::finger_e:
	{
		finger_et* f = e->v.f;
		if (!f) break;
		float fx = f->x, fy = f->y;
		if (fx >= 0.0f && fx <= 1.0f && fy >= 0.0f && fy <= 1.0f)
		{
			// Normalized touch coordinates scale to the context size through
			// the public API; the backend never sees the context struct.
			int ui_w = 0, ui_h = 0;
			vgui_context_get_size(ctx, &ui_w, &ui_h);
			fx *= (float)(ui_w > 0 ? ui_w : 1);
			fy *= (float)(ui_h > 0 ? ui_h : 1);
		}
		if (f->t == 1)
			ret = vgui_input_mouse_down(ctx, 1, fx, fy, 1);
		else if (f->t == 2)
			ret = vgui_input_mouse_up(ctx, 1, fx, fy, 1);
		else
			ret = vgui_input_mouse_move(ctx, fx, fy);
		break;
	}
	case dev_event_type_e::ole_drop_e:
	{
		// F03: OS 文件拖入桥接到通用拖放路由（fmt==1 文件列表）。
		ole_drop_et* d = e->v.d;
		if (!d || d->fmt != 1 || !d->str || d->count <= 0) break;
		ret = vgui_input_drop_files(ctx, d->str, d->count, d->x, d->y);
		break;
	}
	default:
		break;
	}

	if (ret) e->ret = 1;
	return ret;
}

