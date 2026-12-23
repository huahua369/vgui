/*
 * vgui_renderer_sdl3.cpp
 * vgui 的 SDL3 GPU 2D 矢量渲染后端实现。
 *
 * 设计目标：
 *   1. 只使用 SDL3 GPU API，不直接依赖 Vulkan/D3D12 调用；
 *   2. 消费 OVG 已经打包好的 ovg_draw_data_t，不修改 OVG 的绘制数据格式；
 *   3. 资源生命周期集中在本文件：设备、上下文、FBO、纹理、GPU 缓冲；
 *   4. 不申请 depth/stencil 附件，矩形裁剪使用 scissor。
 *
 * 与 third_party/ovg/ovg/ovg_renderer_sdl3.cpp 的差异：
 *   - 去掉了 3D、实例化、compute、路径模板裁剪和管线状态缓存中的
 *     depth/stencil 分支；
 *   - 保留 vgui 需要的填充/描边、渐变、文本图集、图片、矩形裁剪、MSAA
 *     和多 FBO/窗口交换链；
 *   - 使用独立前缀 vgpu_，不会和 OVG 自带渲染器产生符号冲突。
 */

#include <vgui/backend/vgui_renderer_sdl3.h>
#include <vgui/backend/vgui_checked_upload_sdl3.h>
#include "ovg_colr_gradient.h"
#include "ovg_color_glyph_sdl3.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
#include "ovg_colr.h"
#include "ovg_colr_sdl3.h"
#include "ovg_scoped_atlas_sdl3.h"
#include "ovg_text_gradient.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_inverse.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#include "shaders/spv_c/a_vg.vert.h"
#include "shaders/spv_c/a_vg.frag.h"
#include "shaders/spv_c/a_base3d.vert.h"
#include "shaders/spv_c/a_base3d.frag.h"
// 特效：mask 覆盖度写入 + compute 两趟模糊 + 合成（与 OVG 渲染器共用着色器）
#include "shaders/spv_c/effect_mask.frag.h"
#include "shaders/spv_c/effect_present.vert.h"
#include "shaders/spv_c/effect_present.frag.h"
#include "shaders/spv_c/blur.spv.h"
// MSL 版本（同一 Slang 源经 gen_msl.py 生成）：无 Vulkan 时回落 Metal 设备时使用。
#include "shaders/msl_c/vg_vert.msl.h"
#include "shaders/msl_c/vg_frag.msl.h"
#include "shaders/msl_c/a_base3d_vert.msl.h"
#include "shaders/msl_c/a_base3d_frag.msl.h"
#include "shaders/msl_c/a_effect_mask_frag.msl.h"
#include "shaders/msl_c/a_effect_present_vert.msl.h"
#include "shaders/msl_c/a_effect_present_frag.msl.h"
#include "shaders/msl_c/a_blur_comp.msl.h"

#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif

// 纹理句柄是公共头文件中的前置声明类型，必须定义在全局命名空间。
struct vgpu_texture_t {
	SDL_GPUTexture* texture = nullptr;
	SDL_GPUSampler* sampler = nullptr;
	SDL_GPUDevice* device = nullptr;
	SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_INVALID;
	SDL_GPUTextureUsageFlags usage = 0;
	SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1;
	int width = 0;
	int height = 0;
	uint32_t id = 0;
	uint32_t references = 1;
	// External textures are borrowed from the application; the renderer must
	// never release them.
	bool owns_texture = true;
	bool owns_sampler = true; // Nearest native aliases borrow the device's clamp sampler.
	// Legacy sampled images are not ready until an upload in this or an
	// earlier acknowledged submission. Native bindings have their own owner.
	bool image_ready = false;
};

namespace {

constexpr uint32_t FULLSCREEN_BIT = 0x10000000u;
constexpr uint32_t SRCTYPE_MASK = 0x000000FFu;

constexpr uint32_t OVG_VERTEX_SIZE = sizeof(ovgVertex);
constexpr uint32_t GEOM_VERTEX_SIZE = sizeof(geomVertex1);

inline size_t align_up(size_t value, size_t alignment)
{
	return (value + alignment - 1) / alignment * alignment;
}

inline SDL_GPUTextureFormat to_sdl_format(vg_format_t format)
{
	switch (format) {
	case VG_FORMAT_RGBA8:      return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
	case VG_FORMAT_BGRA8:      return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
	case VG_FORMAT_RGBA8_SRGB: return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
	case VG_FORMAT_BGRA8_SRGB: return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
	case VG_FORMAT_RGBA16F:    return SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
	case VG_FORMAT_RGBA32F:    return SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
	default:                   return SDL_GPU_TEXTUREFORMAT_INVALID;
	}
}

inline uint32_t format_bpp(vg_format_t format)
{
	switch (format) {
	case VG_FORMAT_RGBA16F: return 8;
	case VG_FORMAT_RGBA32F: return 16;
	default:                return 4;
	}
}

SDL_GPUShaderFormat detect_shader_format(SDL_GPUDevice* device)
{
	const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device);
	if (formats & SDL_GPU_SHADERFORMAT_SPIRV)
		return SDL_GPU_SHADERFORMAT_SPIRV;
	if (formats & SDL_GPU_SHADERFORMAT_MSL)
		return SDL_GPU_SHADERFORMAT_MSL;
	return SDL_GPU_SHADERFORMAT_INVALID;
}

// 一份着色器模块的双格式源码：SPIR-V（Vulkan）与 MSL（Metal），按设备选择。
struct ShaderSource
{
	const uint32_t* spirv;
	size_t spirv_size;
	const char* msl;
	const char* msl_entry;
};

// 按设备格式选出实际字节码与入口名（MSL 入口经 Slang 重命名，如 main_0）。
bool select_shader_code(SDL_GPUDevice* device, const ShaderSource& source,
	const Uint8*& code, size_t& code_size, const char*& entrypoint, SDL_GPUShaderFormat& format)
{
	format = detect_shader_format(device);
	if (format == SDL_GPU_SHADERFORMAT_SPIRV) {
		code = reinterpret_cast<const Uint8*>(source.spirv);
		code_size = source.spirv_size;
		entrypoint = "main";
		return true;
	}
	if (format == SDL_GPU_SHADERFORMAT_MSL) {
		code = reinterpret_cast<const Uint8*>(source.msl);
		code_size = std::strlen(source.msl);
		entrypoint = source.msl_entry;
		return true;
	}
	return false;
}

SDL_GPUShader* compile_shader(SDL_GPUDevice* device, SDL_GPUShaderStage stage,
	const ShaderSource& source,
	int samplers, int uniform_buffers, int storage_buffers, int storage_textures)
{
	const Uint8* code = nullptr;
	size_t code_size = 0;
	const char* entrypoint = nullptr;
	SDL_GPUShaderFormat format = SDL_GPU_SHADERFORMAT_INVALID;
	if (!select_shader_code(device, source, code, code_size, entrypoint, format)) {
		SDL_LogError(SDL_LOG_CATEGORY_GPU,
			"vgui sdl3 renderer requires SPIR-V or MSL shader support");
		return nullptr;
	}

	SDL_GPUShaderCreateInfo info = {};
	info.stage = stage;
	info.format = format;
	info.code = code;
	info.code_size = code_size;
	info.entrypoint = entrypoint;
	info.num_samplers = samplers;
	info.num_uniform_buffers = uniform_buffers;
	info.num_storage_buffers = storage_buffers;
	info.num_storage_textures = storage_textures;

	SDL_GPUShader* shader = SDL_CreateGPUShader(device, &info);
	if (!shader) {
		SDL_LogError(SDL_LOG_CATEGORY_GPU, "vgui: failed to create %s shader: %s",
			stage == SDL_GPU_SHADERSTAGE_VERTEX ? "vertex" : "fragment",
			SDL_GetError());
	}
	return shader;
}

// OVG 的默认混合。保留参考实现中的 normal_prem 分支，确保颜色结果不变。
void set_blend_state(SDL_GPUColorTargetBlendState& blend, int mode)
{
	blend = {};
	blend.enable_color_write_mask = true;
	blend.color_write_mask = SDL_GPU_COLORCOMPONENT_R |
		SDL_GPU_COLORCOMPONENT_G |
		SDL_GPU_COLORCOMPONENT_B |
		SDL_GPU_COLORCOMPONENT_A;

	switch (static_cast<blendMode_e>(mode)) {
	case blendMode_e::none:
		blend.enable_blend = false;
		blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
		blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
		blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
		blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
		break;
	case blendMode_e::normal:
		blend.enable_blend = true;
		blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
		blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
		blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
		blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
		blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
		break;
	case blendMode_e::additive:
		blend.enable_blend = true;
		blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
		blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
		blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
		blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
		break;
	case blendMode_e::multiply:
		blend.enable_blend = true;
		blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_DST_COLOR;
		blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
		blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
		blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
		blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
		break;
	case blendMode_e::modulate:
		blend.enable_blend = true;
		blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
		blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_COLOR;
		blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
		blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
		blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
		break;
	case blendMode_e::screen:
		blend.enable_blend = true;
		blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
		blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
		blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
		blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
		break;
	case blendMode_e::additive_prem:
		blend.enable_blend = true;
		blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
		blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
		blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
		break;
	case blendMode_e::normal_prem:
	default:
		blend.enable_blend = true;
		blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
		blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
		blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
		blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
		break;
	}
}

struct geom_pipeline_t {
	SDL_GPUGraphicsPipeline* pipeline = nullptr;
};

// One full vg pipeline set (one per vg_operator_t) for a specific
// (color format, sample count) combination.  The context's own format lives
// in vgpu_ctx_t::vg_pipelines; this cache only holds alternate formats
// requested by offscreen FBOs with an explicit color-format override.
struct vg_pipeline_set {
	SDL_GPUGraphicsPipeline* pipelines[4] = {};
	bool legacy_initialized = false;
};

struct gpu_buffer_t {
	enum class allocation { ready, failed, wait_failed };
	SDL_GPUBuffer* buffer = nullptr;
	size_t capacity = 0;

	void release(SDL_GPUDevice* device)
	{
		if (buffer && device)
			SDL_ReleaseGPUBuffer(device, buffer);
		buffer = nullptr;
		capacity = 0;
	}

	allocation ensure(SDL_GPUDevice* device, size_t size, SDL_GPUBufferUsageFlags usage, bool managed)
	{
		if (size == 0)
			return allocation::ready;
		if (buffer && capacity >= size)
			return allocation::ready;

		if (buffer) {
			// 仅在新旧缓冲尺寸跨越一帧时重建；等待 GPU 完成后释放旧句柄。
			if (!SDL_WaitForGPUIdle(device) && managed)
				return allocation::wait_failed;
			SDL_ReleaseGPUBuffer(device, buffer);
			buffer = nullptr;
			capacity = 0;
		}

		SDL_GPUBufferCreateInfo info = {};
		info.usage = usage;
		info.size = static_cast<Uint32>(align_up(size, 256));
		buffer = SDL_CreateGPUBuffer(device, &info);
		if (!buffer) {
			SDL_LogError(SDL_LOG_CATEGORY_GPU, "vgui: failed to create GPU buffer: %s", SDL_GetError());
			return allocation::failed;
		}
		capacity = info.size;
		return allocation::ready;
	}
};

} // namespace

// 特效（vg_effect_t）离屏资源：mask 是路径覆盖度（R8），模糊链在 R16F 上跑
// 两趟（水平 + 垂直），合成时两者一起采样。尺寸是 ROI（包围盒 + sigma 外扩）。
constexpr size_t FX_MAX_TEXTURE_BYTES = 96ull << 20;

struct fx_set_t {
	vgpu_texture_t* mask = nullptr;
	vgpu_texture_t* tmp = nullptr;
	vgpu_texture_t* blur = nullptr;
	int width = 0;
	int height = 0;
	bool need_blur = false;
	size_t bytes = 0;
};

// 一条 draw 命令预先算好的特效结果；tex/mask 指向本帧借用的 fx_set。
struct fx_result_t {
	vgpu_texture_t* tex = nullptr;		// 模糊后的覆盖度（无模糊时即 mask）
	vgpu_texture_t* mask = nullptr;		// 原始覆盖度
	glm::vec4 rect = {};				// ROI：x, y, w, h（设备像素）
	glm::vec4 color = {};				// 直通 RGBA
	glm::vec2 offset = {};
	float spread = 0.0f;
	float opacity = 1.0f;
	int mode = 0;						// 0 外发光 / 1 内发光 / 2 阴影
	SDL_GPUGraphicsPipeline* pipeline = nullptr; // borrowed from the context cache
};

enum class gpu_stop { none, wait_failed, ambiguous, scoped_atlas };

struct vgpu_uploaded_texture_state {
	vgpu_device_t* owner = nullptr;
	SDL_GPUTexture* texture = nullptr;
	SDL_GPUFence* fence = nullptr;
};

struct vgpu_device_t {
	SDL_GPUDevice* gpu_device = nullptr;
	std::atomic<gpu_stop> stopped{gpu_stop::none};
	bool managed = false;
	bool retirement_approved = false;
	vgpu_ctx_t* managed_contexts = nullptr;
	SDL_GPUShader* vg_vert = nullptr;
	SDL_GPUShader* vg_frag = nullptr;
	SDL_GPUShader* geom_vert = nullptr;
	SDL_GPUShader* geom_frag = nullptr;
	vgpu_texture_t* empty_texture = nullptr;
	SDL_GPUTransferBuffer* bootstrap_transfer = nullptr;
	ovg_sdl3_color_tiles::retirement* retired_color_tiles = nullptr;
	// Register before SDL can accept work. Failed uploads remain here without
	// a public token. Device teardown invalidates any surviving ready tokens.
	std::unordered_map<vgpu_uploaded_texture_state*, std::shared_ptr<vgpu_uploaded_texture_state>> uploads;
	SDL_GPUTransferBuffer* image_transfer = nullptr;
	Uint32 image_transfer_capacity = 0;
	bool image_transfer_growth_failed = false;
};

struct vgpu_ctx_t {
	vgpu_device_t* device = nullptr;
	vgpu_ctx_t* next_managed = nullptr;
	SDL_GPUTextureFormat color_format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
	SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1;

	SDL_GPUGraphicsPipeline* vg_pipelines[4] = {};
	std::unordered_map<uint64_t, geom_pipeline_t> geom_pipelines;
	std::unordered_map<uint64_t, vg_pipeline_set> alt_vg_pipelines;

	std::unordered_map<uint32_t, vgpu_texture_t*> textures;
	ovg_sdl3_scoped_atlases<vgpu_texture_t> scoped_atlases;
	ovg_sdl3_color_tiles color_tiles;
	std::vector<vgpu_texture_t*> pending_destroy;
	uint32_t next_image_id = 1;

	gpu_buffer_t vbo;
	gpu_buffer_t ibo;

	// SDL3 的 transfer buffer 每次创建都会申请一块专用显存，而被释放的缓冲
	// 要等后续提交推进才真正回收；窗口最小化/纯离屏帧没有交换链提交时，
	// 逐帧“创建-释放”转移缓冲会让显存单调增长。这里改为复用一组暂存槽位。
	struct staging_slot_t {
		SDL_GPUTransferBuffer* buffer = nullptr;
		uint32_t capacity = 0;
		bool busy = false;
	};
	// 一次提交的栅栏及该帧占用的槽位。fence 为 nullptr 表示它已被
	// vgpu_take_frame_fence() 交给 resize 退休队列，槽位改由“更晚的提交
	// 已完成”这一顺序保证归还。
	struct staging_flight_t {
		SDL_GPUFence* fence = nullptr;
		std::vector<uint32_t> slots;
		// 该次提交用到的特效纹理集合；栅栏完成后归还 fx_pool。
		std::vector<fx_set_t*> fx_sets;
	};
	std::vector<staging_slot_t> staging;
	std::vector<staging_flight_t> staging_flights;
	std::vector<uint32_t> staging_frame;

	SDL_GPUCommandBuffer* current_cmd = nullptr;
	SDL_GPURenderPass* pass = nullptr;
	bool swapchain_acquired = false;
	// Fence of the most recent real submission (nullptr when taken by a retire
	// queue or none was made yet).  Submissions on the same queue complete in
	// order, so this one fence guards all earlier work.  It is borrowed from
	// the matching staging flight, which owns and releases it.
	SDL_GPUFence* last_frame_fence = nullptr;

	// ------------------------------------------------------------------
	// 特效管线（对应 OVG 渲染器里的 fxSupported / pipeEffectMask /
	// pipeEffectComposite / comp_pipe[blur] 与纹理池）。
	// 本后端按设计去掉了 compute 与路径模板裁剪，这里补的是特效需要的那部分：
	//   mask 写入 R8 → compute 两趟模糊到 R16F → 在主 pass 里合成。
	// 硬件不支持时 fx_supported 保持 false，所有特效静默跳过（不崩、不报错）。
	// ------------------------------------------------------------------
	bool fx_capable = false;
	bool fx_supported = false;
	SDL_GPUTextureFormat fx_mask_format = SDL_GPU_TEXTUREFORMAT_R8_UNORM;
	SDL_GPUTextureFormat fx_blur_format = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
	SDL_GPUSampler* fx_sampler = nullptr;
	SDL_GPUGraphicsPipeline* fx_mask_pipeline = nullptr;		// 写入 mask 格式
	std::unordered_map<uint64_t, SDL_GPUGraphicsPipeline*> fx_present_pipelines;
	SDL_GPUComputePipeline* fx_blur_pipeline = nullptr;
	// 空闲集合池：按 (w, h, need_blur) 复用，避免每帧为按钮重建纹理。
	std::vector<fx_set_t*> fx_pool;
	// 本帧正在使用的集合；提交时随栅栏一起交给 staging_flight，等 GPU 完成
	// 后才归还池子——否则下一帧可能写进 GPU 还在读的纹理。
	std::vector<fx_set_t*> fx_in_use;
	size_t fx_texture_bytes = 0; // estimated total of pooled, active and in-flight sets
};

namespace {

void stop_gpu(vgpu_device_t* device, gpu_stop reason, const char* operation)
{
	auto previous = device->stopped.load();
	while (previous == gpu_stop::none ||
		(previous == gpu_stop::wait_failed && reason != gpu_stop::wait_failed)) {
		if (device->stopped.compare_exchange_weak(previous, reason)) {
			if (previous == gpu_stop::none && operation)
				SDL_LogError(SDL_LOG_CATEGORY_GPU, "%s: %s", operation, SDL_GetError());
			return;
		}
	}
}

bool reject_render(vgpu_device_t* device)
{
	if (device->stopped == gpu_stop::scoped_atlas)
		ovg_atlas_rebuild_error();
	return device->stopped != gpu_stop::none || device->retirement_approved;
}

void release_upload_fence(vgpu_uploaded_texture_state& state)
{
	if (state.fence)
		SDL_ReleaseGPUFence(state.owner->gpu_device, std::exchange(state.fence, nullptr));
}

void release_upload(vgpu_uploaded_texture_state& state)
{
	release_upload_fence(state);
	if (state.texture)
		SDL_ReleaseGPUTexture(state.owner->gpu_device, std::exchange(state.texture, nullptr));
	state.owner = nullptr;
}

// ---------------------------------------------------------------------------
// 帧提交栅栏与暂存槽位
// ---------------------------------------------------------------------------

void fx_trim_pool(vgpu_ctx_t* ctx, size_t reserve_bytes = 0);

// 放弃本帧已编码的上传（命令缓冲被取消）：没有 GPU 工作会读取这些槽位。
void staging_release_frame(vgpu_ctx_t* ctx)
{
	for (uint32_t index : ctx->staging_frame)
		ctx->staging[index].busy = false;
	ctx->staging_frame.clear();
	for (fx_set_t* set : ctx->fx_in_use)
		ctx->fx_pool.push_back(set);
	ctx->fx_in_use.clear();
	fx_trim_pool(ctx);
}

// 归还已完成提交占用的槽位。同队列提交按序完成：最新提交的栅栏触发时，
// 所有更早的提交（包括栅栏已交给 resize 退休队列的）都已完成。
void staging_collect(vgpu_ctx_t* ctx)
{
	SDL_GPUDevice* device = ctx->device->gpu_device;
	const bool latest_done = ctx->last_frame_fence &&
		SDL_QueryGPUFence(device, ctx->last_frame_fence);

	for (size_t i = ctx->staging_flights.size(); i-- > 0;)
	{
		vgpu_ctx_t::staging_flight_t& flight = ctx->staging_flights[i];
		if (flight.fence)
		{
			if (!SDL_QueryGPUFence(device, flight.fence))
				continue;
			if (flight.fence == ctx->last_frame_fence)
				ctx->last_frame_fence = nullptr;
			SDL_ReleaseGPUFence(device, flight.fence);
			flight.fence = nullptr;
		}
		else if (!latest_done)
		{
			// 栅栏已被退休队列取走，且还没有可证明完成的更晚提交。
			continue;
		}

		for (uint32_t index : flight.slots)
			ctx->staging[index].busy = false;
		for (fx_set_t* set : flight.fx_sets)
			ctx->fx_pool.push_back(set);
		ctx->staging_flights.erase(
			ctx->staging_flights.begin() + static_cast<std::ptrdiff_t>(i));
	}
	fx_trim_pool(ctx);
}

SDL_GPUTransferBuffer* staging_acquire(vgpu_ctx_t* ctx, size_t size)
{
	for (size_t i = 0; i < ctx->staging.size(); ++i)
	{
		vgpu_ctx_t::staging_slot_t& slot = ctx->staging[i];
		if (slot.busy || slot.capacity < size)
			continue;
		slot.busy = true;
		ctx->staging_frame.push_back(static_cast<uint32_t>(i));
		return slot.buffer;
	}

	SDL_GPUTransferBufferCreateInfo info = {};
	info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
	info.size = static_cast<Uint32>(size);
	SDL_GPUTransferBuffer* buffer =
		SDL_CreateGPUTransferBuffer(ctx->device->gpu_device, &info);
	if (!buffer)
		return nullptr;
	ctx->staging.push_back({ buffer, static_cast<uint32_t>(size), true });
	ctx->staging_frame.push_back(
		static_cast<uint32_t>(ctx->staging.size() - 1));
	return buffer;
}

// Submits a command buffer and keeps its fence as the context's "latest
// frame" fence: any resource retired from this point on can be guarded by
// it, because submissions on one queue complete in order.  The fence is
// owned by a staging flight (which may have no slots) and released by
// staging_collect() once the submission is known complete.
void quarantine_atlas_staging(vgpu_ctx_t* ctx)
{
	// Separate these slots from ordinary frame reclamation. They stay busy
	// and cannot be remapped before their SDL handles are released.
	const auto detached = std::exchange(ctx->staging_frame, {});
	ctx->scoped_atlases.quarantine_staging(std::count_if(detached.begin(), detached.end(),
		[ctx](uint32_t index) { return ctx->staging[index].busy; }));
	stop_gpu(ctx->device, gpu_stop::scoped_atlas, nullptr);
}

bool submit_with_fence(vgpu_ctx_t* ctx, SDL_GPUCommandBuffer* cmd, bool atlas_frame = false)
{
	staging_collect(ctx);
	// A live managed fence must not be lost to vector growth after submission.
	if (ctx->device->managed)
		ctx->staging_flights.reserve(ctx->staging_flights.size() + 1);
	SDL_GPUFence* fence =
		SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
	if (atlas_frame) ctx->scoped_atlases.note_submit(fence != nullptr);
	ctx->color_tiles.submitted(fence != nullptr);
	if (!fence)
	{
		if (atlas_frame && ctx->scoped_atlases.is_vulkan()) {
			quarantine_atlas_staging(ctx);
			return ovg_atlas_rebuild_error();
		}
		if (ctx->device->managed) {
			stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU frame submission failed");
			return false;
		}
		staging_release_frame(ctx);
		return false;
	}
	ctx->staging_flights.push_back({ fence, std::move(ctx->staging_frame) });
	ctx->staging_flights.back().fx_sets = std::move(ctx->fx_in_use);
	ctx->fx_in_use.clear();
	ctx->staging_frame.clear();
	ctx->last_frame_fence = fence;
	return true;
}

void cancel_frame(vgpu_ctx_t* ctx, SDL_GPUCommandBuffer* cmd)
{
	if (!SDL_CancelGPUCommandBuffer(cmd) && ctx->device->managed)
		stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU frame cancellation failed");
	else
		staging_release_frame(ctx);
}

// ---------------------------------------------------------------------------
// 纹理与采样器
// ---------------------------------------------------------------------------

	SDL_GPUSampler* create_sampler(SDL_GPUDevice* device)
{
	SDL_GPUSamplerCreateInfo info = {};
	info.min_filter = SDL_GPU_FILTER_NEAREST;
	info.mag_filter = SDL_GPU_FILTER_NEAREST;
	info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
	info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
	info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
	info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
	info.max_anisotropy = 1.0f;
	SDL_GPUSampler* s = SDL_CreateGPUSampler(device, &info);
	return s;
}

// 原生纹理默认采样器：linear + clamp。CPU 纹理保持 nearest，避免改变
// 现有 UI 图集的采样行为。
SDL_GPUSampler* create_sampler_linear(SDL_GPUDevice* device)
{
	SDL_GPUSamplerCreateInfo info = {};
	info.min_filter = SDL_GPU_FILTER_LINEAR;
	info.mag_filter = SDL_GPU_FILTER_LINEAR;
	info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
	info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
	info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
	info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
	info.max_anisotropy = 1.0f;
	SDL_GPUSampler* s = SDL_CreateGPUSampler(device, &info);
	return s;
}

vgpu_texture_t* create_texture(vgpu_device_t* device, int width, int height,
	SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage,
	SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1)
{
	if (!vgpu_device_accepts_work(device))
		return nullptr;
	if (width <= 0 || height <= 0 ||
		format == SDL_GPU_TEXTUREFORMAT_INVALID)
		return nullptr;

	auto* texture = new vgpu_texture_t();
	texture->device = device->gpu_device;
	texture->format = format;
	texture->usage = usage;
	texture->samples = samples;
	texture->width = width;
	texture->height = height;

	SDL_GPUTextureCreateInfo info = {};
	info.format = format;
	info.type = SDL_GPU_TEXTURETYPE_2D;
	info.width = static_cast<Uint32>(width);
	info.height = static_cast<Uint32>(height);
	info.layer_count_or_depth = 1;
	info.num_levels = 1;
	info.sample_count = samples;
	info.usage = usage;
	texture->texture = SDL_CreateGPUTexture(device->gpu_device, &info);
	if (!texture->texture) {
		// SDL Vulkan may have failed its implicit layout-transition submit.
		if (device->managed)
			stop_gpu(device, gpu_stop::ambiguous, "GPU texture creation could not be confirmed");
		else
			SDL_LogError(SDL_LOG_CATEGORY_GPU, "vgui: failed to create texture: %s", SDL_GetError());
		delete texture;
		return nullptr;
	}
	{
		char tex_name[64];
		snprintf(tex_name, sizeof(tex_name), "vgpu_tex_%dx%d_s%d",
			width, height, (int)samples);
		SDL_SetGPUTextureName(device->gpu_device, texture->texture, tex_name);
	}

	if (samples == SDL_GPU_SAMPLECOUNT_1 && (usage & SDL_GPU_TEXTUREUSAGE_SAMPLER)) {
		texture->sampler = create_sampler(device->gpu_device);
		if (!texture->sampler) {
			SDL_ReleaseGPUTexture(device->gpu_device, texture->texture);
			delete texture;
			return nullptr;
		}
	}
	return texture;
}

void destroy_texture(vgpu_texture_t* texture)
{
	if (!texture || --texture->references != 0)
		return;
	if (texture->sampler && texture->owns_sampler)
		SDL_ReleaseGPUSampler(texture->device, texture->sampler);
	if (texture->texture && texture->owns_texture)
		SDL_ReleaseGPUTexture(texture->device, texture->texture);
	delete texture;
}

vgpu_texture_t* create_empty_texture(vgpu_device_t* device)
{
	auto* texture = create_texture(device, 1, 1,
		SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
		SDL_GPU_TEXTUREUSAGE_SAMPLER);
	if (!texture) return nullptr;

	const auto abandon_upload = [device, texture](SDL_GPUTransferBuffer* transfer) -> vgpu_texture_t* {
		// The SDL texture was already created, which may have submitted its
		// Vulkan layout transition even when our own upload never started.
		if (device->managed && !SDL_WaitForGPUIdle(device->gpu_device)) {
			device->bootstrap_transfer = transfer;
			stop_gpu(device, gpu_stop::wait_failed, "GPU bootstrap cleanup wait failed");
			return texture;
		}
		if (transfer) SDL_ReleaseGPUTransferBuffer(device->gpu_device, transfer);
		destroy_texture(texture);
		return nullptr;
	};

	const uint32_t white = 0xFFFFFFFFu;
	SDL_GPUTransferBufferCreateInfo transfer_info = {};
	transfer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
	transfer_info.size = sizeof(white);
	SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(device->gpu_device, &transfer_info);
	if (!transfer) return abandon_upload(nullptr);

	void* mapped = SDL_MapGPUTransferBuffer(device->gpu_device, transfer, false);
	if (!mapped) return abandon_upload(transfer);
	std::memcpy(mapped, &white, sizeof(white));
	SDL_UnmapGPUTransferBuffer(device->gpu_device, transfer);

	SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device->gpu_device);
	if (!cmd) {
		if (!device->managed) return abandon_upload(transfer);
		device->bootstrap_transfer = transfer;
		stop_gpu(device, gpu_stop::ambiguous, "GPU bootstrap command acquisition failed");
		return texture;
	}
	SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
	if (!copy) {
		if (!SDL_CancelGPUCommandBuffer(cmd) && device->managed) {
			device->bootstrap_transfer = transfer;
			stop_gpu(device, gpu_stop::ambiguous, "GPU bootstrap cancellation failed");
			return texture; // Owned by the sealed wrapper, not available for rendering.
		}
		return abandon_upload(transfer);
	}
	SDL_GPUTextureTransferInfo src = {};
	src.transfer_buffer = transfer;
	src.offset = 0;
	src.pixels_per_row = 1;
	src.rows_per_layer = 1;
	SDL_GPUTextureRegion dst = {};
	dst.texture = texture->texture;
	dst.w = 1;
	dst.h = 1;
	dst.d = 1;
	SDL_UploadToGPUTexture(copy, &src, &dst, false);
	SDL_EndGPUCopyPass(copy);
	if (!SDL_SubmitGPUCommandBuffer(cmd) && device->managed) {
		device->bootstrap_transfer = transfer;
		stop_gpu(device, gpu_stop::ambiguous, "GPU bootstrap submission failed");
		return texture;
	}
	if (!SDL_WaitForGPUIdle(device->gpu_device) && device->managed) {
		device->bootstrap_transfer = transfer;
		stop_gpu(device, gpu_stop::wait_failed, "GPU bootstrap wait failed");
		return texture;
	}
	SDL_ReleaseGPUTransferBuffer(device->gpu_device, transfer);
	return texture;
}

// ---------------------------------------------------------------------------
// 管线
// ---------------------------------------------------------------------------

SDL_GPUGraphicsPipeline* create_pipeline(
	vgpu_device_t* device,
	SDL_GPUShader* vert, SDL_GPUShader* frag,
	SDL_GPUTextureFormat color_format,
	SDL_GPUSampleCount samples,
	SDL_GPUPrimitiveType topology,
	int blend_mode,
	uint32_t vertex_stride,
	const SDL_GPUVertexAttribute* attributes,
	uint32_t attribute_count,
	SDL_GPUFillMode fill_mode,
	SDL_GPUCullMode cull_mode,
	SDL_GPUFrontFace front_face)
{
	SDL_GPUColorTargetDescription color_target = {};
	color_target.format = color_format;
	set_blend_state(color_target.blend_state, blend_mode);

	SDL_GPUDepthStencilState depth_stencil = {};
	depth_stencil.enable_depth_test = false;
	depth_stencil.enable_depth_write = false;
	depth_stencil.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
	depth_stencil.enable_stencil_test = false;
	depth_stencil.front_stencil_state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
	depth_stencil.front_stencil_state.pass_op = SDL_GPU_STENCILOP_KEEP;
	depth_stencil.front_stencil_state.fail_op = SDL_GPU_STENCILOP_KEEP;
	depth_stencil.front_stencil_state.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
	depth_stencil.back_stencil_state = depth_stencil.front_stencil_state;
	depth_stencil.compare_mask = 0;
	depth_stencil.write_mask = 0;

	SDL_GPURasterizerState rasterizer = {};
	rasterizer.fill_mode = fill_mode;
	rasterizer.cull_mode = cull_mode;
	rasterizer.front_face = front_face;
	rasterizer.enable_depth_bias = false;
	rasterizer.enable_depth_clip = false;

	SDL_GPUMultisampleState multisample = {};
	multisample.sample_count = samples;
	multisample.sample_mask = 0;

	SDL_GPUVertexBufferDescription vertex_buffer = {};
	vertex_buffer.slot = 0;
	vertex_buffer.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
	vertex_buffer.pitch = vertex_stride;

	SDL_GPUVertexInputState vertex_input = {};
	vertex_input.num_vertex_buffers = 1;
	vertex_input.vertex_buffer_descriptions = &vertex_buffer;
	vertex_input.num_vertex_attributes = attribute_count;
	vertex_input.vertex_attributes = attributes;

	SDL_GPUGraphicsPipelineCreateInfo info = {};
	info.vertex_shader = vert;
	info.fragment_shader = frag;
	info.vertex_input_state = vertex_input;
	info.primitive_type = topology;
	info.rasterizer_state = rasterizer;
	info.multisample_state = multisample;
	info.depth_stencil_state = depth_stencil;
	info.target_info.has_depth_stencil_target = false;
	info.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_INVALID;
	info.target_info.num_color_targets = 1;
	info.target_info.color_target_descriptions = &color_target;

	SDL_GPUGraphicsPipeline* pipeline = SDL_CreateGPUGraphicsPipeline(device->gpu_device, &info);
	if (!pipeline) {
		SDL_LogError(SDL_LOG_CATEGORY_GPU, "vgui: failed to create graphics pipeline: %s", SDL_GetError());
	}
	return pipeline;
}

// Build one operator for the target's (color format, sample count).
SDL_GPUGraphicsPipeline* create_vg_pipeline(vgpu_ctx_t* ctx,
	SDL_GPUTextureFormat format, SDL_GPUSampleCount samples, int op)
{
	static const SDL_GPUVertexAttribute attributes[] = {
		{ 0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, 0 },
		{ 1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, 8 },
		{ 2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, 16 },
	};

	// 只有 CLEAR 使用无混合；其余操作保持参考实现的预乘 OVER 结果。
	const int blend = (op == static_cast<int>(vg_operator_t::VG_OPERATOR_CLEAR))
		? static_cast<int>(blendMode_e::none)
		: static_cast<int>(blendMode_e::normal_prem);
	return create_pipeline(ctx->device, ctx->device->vg_vert, ctx->device->vg_frag,
		format, samples, SDL_GPU_PRIMITIVETYPE_TRIANGLELIST, blend,
		OVG_VERTEX_SIZE, attributes, 3, SDL_GPU_FILLMODE_FILL,
		SDL_GPU_CULLMODE_NONE, SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE);
}

bool create_vg_pipeline_set(vgpu_ctx_t* ctx, SDL_GPUTextureFormat format,
	SDL_GPUSampleCount samples, vg_pipeline_set* out)
{
	for (int op = 0; op < 4; ++op) {
		if (!out->pipelines[op])
			out->pipelines[op] = create_vg_pipeline(ctx, format, samples, op);
		if (!out->pipelines[op])
			return false;
	}
	return true;
}

void create_vg_pipelines(vgpu_ctx_t* ctx)
{
	vg_pipeline_set set = {};
	create_vg_pipeline_set(ctx, ctx->color_format, ctx->samples, &set);
	for (int op = 0; op < 4; ++op)
		ctx->vg_pipelines[op] = set.pipelines[op];
}

SDL_GPUGraphicsPipeline* get_vg_pipeline(vgpu_ctx_t* ctx, vg_fbo_t* fbo, int op, bool exact = false)
{
	if (op < 0 || op >= 4)
		op = static_cast<int>(vg_operator_t::VG_OPERATOR_OVER);
	// Pipelines must match the color attachment format (and sample count) of
	// the pass they are bound in.  The context's own format/count uses the
	// eagerly created set; alternates are built lazily on first use.
	const SDL_GPUSampleCount samples = fbo ? fbo->samples : ctx->samples;
	const SDL_GPUTextureFormat format =
		(fbo && fbo->color_format != SDL_GPU_TEXTUREFORMAT_INVALID)
			? fbo->color_format
			: ctx->color_format;
	if (format == ctx->color_format && samples == ctx->samples) {
		if (!ctx->vg_pipelines[op] && !exact)
			return ctx->vg_pipelines[static_cast<int>(vg_operator_t::VG_OPERATOR_OVER)];
		return ctx->vg_pipelines[op];
	}

	const uint64_t key = (static_cast<uint64_t>(format) << 8) |
		static_cast<uint64_t>(samples);
	auto& set = ctx->alt_vg_pipelines.try_emplace(key).first->second;
	if (!exact && !set.legacy_initialized) {
		set.legacy_initialized = true;
		create_vg_pipeline_set(ctx, format, samples, &set);
	}
	if (exact && !set.pipelines[op])
		set.pipelines[op] = create_vg_pipeline(ctx, format, samples, op);
	if (!set.pipelines[op] && !exact)
		return set.pipelines[static_cast<int>(vg_operator_t::VG_OPERATOR_OVER)];
	return set.pipelines[op];
}

uint64_t make_geom_key(const gem_info_t* info, SDL_GPUTextureFormat format,
	SDL_GPUSampleCount samples)
{
	// 只把真正影响管线状态的字段放进 key，避免 flags/lineWidth 造成无谓的
	// 管线变体。shader 目前只用 a_base3d，但保留在 key 中便于以后扩展。
	// 颜色格式与采样数决定管线的 target 兼容性，同样入 key。
	uint64_t key = static_cast<uint8_t>(info->blendMode);
	key |= static_cast<uint64_t>(info->topology) << 8;
	key |= static_cast<uint64_t>(info->polygon) << 16;
	key |= static_cast<uint64_t>(info->frontFace) << 24;
	key |= static_cast<uint64_t>(info->cullMode) << 32;
	key |= static_cast<uint64_t>(info->shader) << 40;
	key |= static_cast<uint64_t>(format) << 48;
	key |= static_cast<uint64_t>(samples) << 56;
	return key;
}

SDL_GPUGraphicsPipeline* create_geom_pipeline(vgpu_ctx_t* ctx, const gem_info_t* info,
	SDL_GPUTextureFormat format, SDL_GPUSampleCount samples)
{
	static const SDL_GPUVertexAttribute attributes[] = {
		{ 0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 0 },
		{ 1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, 12 },
		{ 2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, 20 },
	};

	SDL_GPUPrimitiveType topology = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
	if (info->topology <= SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP)
		topology = static_cast<SDL_GPUPrimitiveType>(info->topology);

	SDL_GPUFillMode fill = info->polygon == 1 ? SDL_GPU_FILLMODE_LINE : SDL_GPU_FILLMODE_FILL;
	SDL_GPUFrontFace front = info->frontFace ? SDL_GPU_FRONTFACE_CLOCKWISE : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
	SDL_GPUCullMode cull = SDL_GPU_CULLMODE_NONE;
	switch (info->cullMode) {
	case 1: cull = SDL_GPU_CULLMODE_FRONT; break;
	case 2: cull = SDL_GPU_CULLMODE_BACK; break;
	case 3: cull = SDL_GPU_CULLMODE_BACK; break;
	default: break;
	}

	return create_pipeline(
		ctx->device, ctx->device->geom_vert, ctx->device->geom_frag,
		format, samples,
		topology, info->blendMode,
		GEOM_VERTEX_SIZE, attributes, 3,
		fill, cull, front);
}

SDL_GPUGraphicsPipeline* get_geom_pipeline(vgpu_ctx_t* ctx, vg_fbo_t* fbo,
	const gem_info_t* info, ovg_text_gradient_frame_metrics* metrics, bool retry = false)
{
	const SDL_GPUSampleCount samples = fbo ? fbo->samples : ctx->samples;
	const SDL_GPUTextureFormat format =
		(fbo && fbo->color_format != SDL_GPU_TEXTUREFORMAT_INVALID)
			? fbo->color_format
			: ctx->color_format;
	const uint64_t key = make_geom_key(info, format, samples);
	auto it = ctx->geom_pipelines.find(key);
	if (it != ctx->geom_pipelines.end() && (it->second.pipeline || !retry))
		return it->second.pipeline;

	SDL_GPUGraphicsPipeline* pipeline = create_geom_pipeline(ctx, info, format,
		samples);
	ctx->geom_pipelines.insert_or_assign(key, geom_pipeline_t{ pipeline });
	if (metrics && pipeline)
		++metrics->geometry_pipeline_creations;
	return pipeline;
}

// ---------------------------------------------------------------------------
// 上传
// ---------------------------------------------------------------------------

size_t upload_image_desc(vgpu_ctx_t* ctx, SDL_GPUCommandBuffer* cmd, SDL_GPUCopyPass*& copy,
	const vg_image_desc_t& desc, const vgpu_texture_t* texture, bool fail_upload)
{
	if (!desc.pixels || !texture)
		return 0;

	const uint32_t bpp = format_bpp(static_cast<vg_format_t>(desc.format));
	const uint32_t stride = desc.stride ? desc.stride : desc.width * bpp;
	const uint32_t x = (std::min)(desc.x, desc.width);
	const uint32_t y = (std::min)(desc.y, desc.height);
	uint32_t w = desc.w ? desc.w : desc.width;
	uint32_t h = desc.h ? desc.h : desc.height;
	w = (std::min)(w, desc.width - x);
	h = (std::min)(h, desc.height - y);
	if (w == 0 || h == 0 || stride < w * bpp)
		return 0;

	const size_t row_bytes = static_cast<size_t>(w) * bpp;
	const size_t total_bytes = row_bytes * h;
	if (total_bytes == 0)
		return 0;

	SDL_GPUTransferBuffer* transfer = fail_upload ? nullptr : staging_acquire(ctx, total_bytes);
	if (!transfer)
		return 0;

	void* mapped = SDL_MapGPUTransferBuffer(ctx->device->gpu_device, transfer, false);
	if (!mapped)
		return 0;

	const auto* source = static_cast<const uint8_t*>(desc.pixels) +
		static_cast<size_t>(y) * stride + static_cast<size_t>(x) * bpp;
	auto* destination = static_cast<uint8_t*>(mapped);
	for (uint32_t row = 0; row < h; ++row) {
		std::memcpy(destination + static_cast<size_t>(row) * row_bytes,
			source + static_cast<size_t>(row) * stride, row_bytes);
	}
	SDL_UnmapGPUTransferBuffer(ctx->device->gpu_device, transfer);

	if (!copy) {
		copy = SDL_BeginGPUCopyPass(cmd);
		if (!copy)
			return 0;
	}

	SDL_GPUTextureTransferInfo src = {};
	src.transfer_buffer = transfer;
	src.offset = 0;
	src.pixels_per_row = w;
	src.rows_per_layer = h;

	SDL_GPUTextureRegion dst = {};
	dst.texture = texture->texture;
	dst.x = x;
	dst.y = y;
	dst.w = w;
	dst.h = h;
	dst.d = 1;
	SDL_UploadToGPUTexture(copy, &src, &dst, false);
	if (desc.idx == ovg_scoped_atlas_tag)
		ctx->scoped_atlases.copy_encoded(dst.w < desc.width || dst.h < desc.height, total_bytes, dst.texture);
	return total_bytes;
}

bool process_image_descs(vgpu_ctx_t* ctx, SDL_GPUCommandBuffer* cmd,
	const std::vector<ovg_draw_data_t*>& items, bool scoped, bool fail_upload, rvg_t* atlas_canvas,
	ovg_text_gradient_frame_metrics* metrics, bool atlas_only)
{
	struct copy_scope {
		SDL_GPUCopyPass* pass = nullptr;
		void end() {
			if (pass)
				SDL_EndGPUCopyPass(std::exchange(pass, nullptr));
		}
		~copy_scope() { end(); }
	} copy;
	bool complete = true;

	for (ovg_draw_data_t* data : items) {
		if (!data)
			continue;

		for (size_t i = 0; i < data->image_desc_count; ++i) {
			vg_image_desc_t* desc = data->image_desc[i];
			if (!desc || !desc->img)
				continue;
			const bool private_atlas = atlas_canvas && desc->idx == ovg_scoped_atlas_tag;
			if (atlas_only != private_atlas) continue;
			if (private_atlas) {
				const auto format = static_cast<vg_format_t>(desc->format);
				auto* page = ctx->scoped_atlases.prepare(atlas_canvas, *desc, to_sdl_format(format),
					format_bpp(format), [ctx, &copy](int w, int h, SDL_GPUTextureFormat fmt) {
						copy.end();
						return create_texture(ctx->device, w, h, fmt, SDL_GPU_TEXTUREUSAGE_SAMPLER);
					}, destroy_texture);
				if (reject_render(ctx->device))
					return false;
				size_t uploaded_bytes = 0;
				if (page) {
					auto upload = *desc; // Keep the canonical page descriptor intact.
					if (const auto& dirty = page->region) {
						upload.x = dirty->x;
						upload.y = dirty->y;
						upload.w = dirty->w;
						upload.h = dirty->h;
					}
					uploaded_bytes = upload_image_desc(ctx, cmd, copy.pass, upload, page->texture, fail_upload);
					page->upload_pending = uploaded_bytes == 0;
				}
				if (metrics) {
					// prepare() returns null also on a hot hit. find() still
					// exposes that referenced page without counting a new upload.
					const auto* entry = ctx->scoped_atlases.find(desc->img);
					if (entry && !entry->upload_pending) {
						const auto bytes = size_t(desc->width) * desc->height * format_bpp(format);
						metrics->gpu_atlas_nominal_bytes += bytes; // Matching sampled SDL texture.
						metrics->atlas_upload_bytes += uploaded_bytes;
					}
				}
				continue;
			}
			if (desc->idx == ovg_color_tile_tag) {
				if (auto tile = ovg_find_color_tile(desc->img)) {
					copy.end();
					if (!ctx->color_tiles.prepare(ctx->device->gpu_device, cmd, ctx->device->retired_color_tiles, tile) &&
						ctx->device->managed) {
						stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU glyph texture creation could not be confirmed");
						return false;
					}
					continue;
				}
			}

			vgpu_texture_t* texture = nullptr;
			const uint32_t old_id = desc->img->id;
			auto found = ctx->textures.find(old_id);
			if (found != ctx->textures.end())
				texture = found->second;

			if (desc->is_destroy) {
				if (texture && texture != ctx->device->empty_texture) {
					ctx->pending_destroy.push_back(texture);
					ctx->textures.erase(old_id);
				}
				desc->img->id = 0;
				continue;
			}

			const SDL_GPUTextureFormat format = to_sdl_format(static_cast<vg_format_t>(desc->format));
			if (format == SDL_GPU_TEXTUREFORMAT_INVALID || desc->width == 0 || desc->height == 0) {
				if (texture) texture->image_ready = false;
				complete = false;
				continue;
			}

			const bool needs_new = !texture ||
				texture == ctx->device->empty_texture ||
				texture->width != static_cast<int>(desc->width) ||
				texture->height != static_cast<int>(desc->height) ||
				texture->format != format;

			if (needs_new) {
				if (texture && texture != ctx->device->empty_texture) {
					ctx->pending_destroy.push_back(texture);
					ctx->textures.erase(old_id);
				}

				uint32_t id = old_id;
				if (id == 0) {
					id = ctx->next_image_id++;
					if (id == 0)
						id = ctx->next_image_id++;
				}
				else if (id >= ctx->next_image_id)
				{
					/* The descriptor re-uses an id that lives in the ovg state
					 * (e.g. the shared font atlas) rather than one handed out
					 * by the counter.  Advance the counter past it, otherwise
					 * a later fresh image / native texture gets the same id
					 * and silently overwrites this entry in ctx->textures,
					 * leaking the overwritten GPU texture. */
					ctx->next_image_id = id + 1;
				}
				copy.end();
				texture = create_texture(ctx->device,
					static_cast<int>(desc->width), static_cast<int>(desc->height),
					format, SDL_GPU_TEXTUREUSAGE_SAMPLER);
				if (!texture) {
					desc->img->id = 0;
					if (reject_render(ctx->device)) return false;
					complete = false;
					continue;
				}
				texture->id = id;
				desc->img->id = id;
				ctx->textures[id] = texture;
			}

			const auto bytes = upload_image_desc(ctx, cmd, copy.pass, *desc, texture, fail_upload);
			const size_t pixel_bytes = format_bpp(static_cast<vg_format_t>(desc->format));
			// A partial patch does not initialize a blank or previously
			// corrupted image. A full upload can restore readiness.
			const bool full_upload = desc->x == 0 && desc->y == 0 &&
				bytes / pixel_bytes / desc->height == desc->width;
			texture->image_ready = bytes && (texture->image_ready || full_upload);
			if (!texture->image_ready)
				complete = false;
			if (!bytes)
				continue;
			if (scoped)
				desc->dirty = false; // Copy recorded; the scope still needs a successful submission.
			else
				desc->img->valid = false;
		}
	}

	return complete;
}

bool upload_buffers(vgpu_ctx_t* ctx, SDL_GPUCommandBuffer* cmd,
	const std::vector<ovg_draw_data_t*>& items, ovg_text_gradient_frame_metrics* metrics, bool checked)
{
	size_t vbo_bytes = 0;
	size_t ibo_bytes = 0;
	// SDL buffer capacity, copy ranges and the packed transfer offsets are
	// Uint32, including the backend's rounding of each GPU buffer to 256 bytes.
	constexpr size_t max_buffer = (std::numeric_limits<Uint32>::max)() & ~size_t{255};
	const auto append = [checked](size_t& total, size_t count, size_t stride, const void* data) {
		if (checked && count && (!data || count > (max_buffer - total) / stride))
			return false;
		total = align_up(total + count * stride, 4);
		return true;
	};

	for (ovg_draw_data_t* data : items) {
		if (!data)
			continue;
		data->vg_offset.x = static_cast<uint32_t>(vbo_bytes);
		if (!append(vbo_bytes, data->v_count, sizeof(ovgVertex), data->vg_vertex)) return false;

		data->vg_offset.y = static_cast<uint32_t>(ibo_bytes);
		if (!append(ibo_bytes, data->i_count, sizeof(uint32_t), data->vg_indices)) return false;

		data->geom_offset.x = static_cast<uint32_t>(vbo_bytes);
		if (!append(vbo_bytes, data->v1_count, sizeof(geomVertex1), data->vertex1)) return false;

		// v2 在本后端不绘制，但仍保留偏移，避免数据布局和 OVG 不一致。
		data->geom_offset.y = static_cast<uint32_t>(vbo_bytes);
		if (!append(vbo_bytes, data->v2_count, sizeof(geomVertex2), data->vertex2)) return false;

		data->geom_offset.z = static_cast<uint32_t>(ibo_bytes);
		if (!append(ibo_bytes, data->ig_count, sizeof(uint32_t), data->geom_indices)) return false;
	}
	if (checked && ibo_bytes > (std::numeric_limits<Uint32>::max)() - vbo_bytes)
		return false;

	const auto ensure = [ctx](gpu_buffer_t& buffer, size_t bytes, SDL_GPUBufferUsageFlags usage) {
		const auto result = buffer.ensure(ctx->device->gpu_device, bytes, usage, ctx->device->managed);
		if (result == gpu_buffer_t::allocation::wait_failed)
			stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU buffer growth wait failed with an open command");
		return result == gpu_buffer_t::allocation::ready;
	};
	if (!ensure(ctx->vbo, vbo_bytes, SDL_GPU_BUFFERUSAGE_VERTEX))
		return false;
	if (!ensure(ctx->ibo, ibo_bytes, SDL_GPU_BUFFERUSAGE_INDEX))
		return false;
	if (vbo_bytes == 0 && ibo_bytes == 0)
		return true;

	SDL_GPUTransferBuffer* transfer = staging_acquire(ctx, vbo_bytes + ibo_bytes);
	if (!transfer)
		return false;

	void* mapped = SDL_MapGPUTransferBuffer(ctx->device->gpu_device, transfer, false);
	if (!mapped)
		return false;

	auto* base = static_cast<uint8_t*>(mapped);
	for (ovg_draw_data_t* data : items) {
		if (!data)
			continue;
		if (data->v_count && data->vg_vertex) {
			std::memcpy(base + data->vg_offset.x, data->vg_vertex,
				data->v_count * sizeof(ovgVertex));
		}
		if (data->i_count && data->vg_indices) {
			std::memcpy(base + vbo_bytes + data->vg_offset.y, data->vg_indices,
				data->i_count * sizeof(uint32_t));
		}
		if (data->v1_count && data->vertex1) {
			std::memcpy(base + data->geom_offset.x, data->vertex1,
				data->v1_count * sizeof(geomVertex1));
		}
		if (data->v2_count && data->vertex2) {
			std::memcpy(base + data->geom_offset.y, data->vertex2,
				data->v2_count * sizeof(geomVertex2));
		}
		if (data->ig_count && data->geom_indices) {
			std::memcpy(base + vbo_bytes + data->geom_offset.z, data->geom_indices,
				data->ig_count * sizeof(uint32_t));
		}
	}
	SDL_UnmapGPUTransferBuffer(ctx->device->gpu_device, transfer);

	SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
	if (!copy)
		return false;
	if (vbo_bytes > 0) {
	SDL_GPUTransferBufferLocation src = {};
	src.transfer_buffer = transfer;
	src.offset = 0;
	SDL_GPUBufferRegion dst = {};
	dst.buffer = ctx->vbo.buffer;
	dst.offset = 0;
	dst.size = static_cast<Uint32>(vbo_bytes);
	// NOTE: cycle=false is deliberate.  SDL3's buffer cycling rotated the
	// backing storage on this machine/driver in a way that blanked the window
	// content entirely (verified by A/B capture); frames are drained by vsync
	// so the offset-0 overwrite race is not hit in practice.  Revisit with a
	// vgpu-side ring buffer before ever running multiple submissions per
	// frame with heavy overlap.
	SDL_UploadToGPUBuffer(copy, &src, &dst, false);
	}
	if (ibo_bytes > 0) {
		SDL_GPUTransferBufferLocation src = {};
		src.transfer_buffer = transfer;
		src.offset = static_cast<Uint32>(vbo_bytes);
		SDL_GPUBufferRegion dst = {};
		dst.buffer = ctx->ibo.buffer;
		dst.offset = 0;
		dst.size = static_cast<Uint32>(ibo_bytes);
		SDL_UploadToGPUBuffer(copy, &src, &dst, false);
	}
	SDL_EndGPUCopyPass(copy);
	if (metrics) {
		metrics->vertex_payload_bytes = vbo_bytes;
		metrics->index_payload_bytes = ibo_bytes;
	}
	return true;
}

// ---------------------------------------------------------------------------
// 绘制
// ---------------------------------------------------------------------------

void bind_vertex_buffer(SDL_GPURenderPass* pass, gpu_buffer_t& buffer, uint32_t offset)
{
	if (!buffer.buffer)
		return;
	SDL_GPUBufferBinding binding = {};
	binding.buffer = buffer.buffer;
	binding.offset = offset;
	SDL_BindGPUVertexBuffers(pass, 0, &binding, 1);
}

void bind_index_buffer(SDL_GPURenderPass* pass, gpu_buffer_t& buffer, uint32_t offset)
{
	if (!buffer.buffer)
		return;
	SDL_GPUBufferBinding binding = {};
	binding.buffer = buffer.buffer;
	binding.offset = offset;
	SDL_BindGPUIndexBuffer(pass, &binding, SDL_GPU_INDEXELEMENTSIZE_32BIT);
}

// ---------------------------------------------------------------------------
// 特效（vg_effect_t）：mask 离屏 → compute 两趟模糊 → 主 pass 合成
//
// 对应 OVG 渲染器里的 pipeEffectMask / pipeEffectComposite / comp_pipe[blur]
// 与 fx 纹理池。本后端按设计砍掉了 compute 与路径模板裁剪，这里补的正是特效
// 需要的那部分；硬件不支持（R16F 不能做 compute 写、也没有 R8/RGBA8 可渲染
// 格式）时整体关闭，特效静默失效，但主体绘制完全不受影响。
// ---------------------------------------------------------------------------

struct fx_blur_params_t {
	glm::vec2 texel;
	float sigma;
	int axis;
};

void set_viewport2d(SDL_GPURenderPass* pass, int w, int h)
{
	SDL_GPUViewport vp = {};
	vp.x = 0.0f;
	vp.y = static_cast<float>(h);
	vp.w = static_cast<float>(w);
	vp.h = -static_cast<float>(h);
	vp.min_depth = 0.0f;
	vp.max_depth = 1.0f;
	SDL_SetGPUViewport(pass, &vp);
}

void destroy_fx_set(vgpu_device_t* device, fx_set_t* set)
{
	if (!set)
		return;
	(void)device;
	destroy_texture(set->mask);
	destroy_texture(set->tmp);
	destroy_texture(set->blur);
	delete set;
}

// A composite PSO is specific to the target format, sample count and blend.
SDL_GPUGraphicsPipeline* get_fx_present_pipeline(vgpu_ctx_t* ctx,
	SDL_GPUTextureFormat format, SDL_GPUSampleCount samples, bool additive, bool checked = false)
{
	const uint64_t key = (static_cast<uint64_t>(format) << 16) |
		(static_cast<uint64_t>(samples) << 8) | static_cast<uint64_t>(additive);
	auto it = ctx->fx_present_pipelines.find(key);
	if (it != ctx->fx_present_pipelines.end() && (it->second || !checked))
		return it->second;

	SDL_GPUDevice* device = ctx->device->gpu_device;
	SDL_GPUShader* vert = compile_shader(device, SDL_GPU_SHADERSTAGE_VERTEX,
		{a_effect_present_vert, sizeof(a_effect_present_vert), a_effect_present_vert_msl, a_effect_present_vert_msl_entry}, 0, 0, 0, 0);
	SDL_GPUShader* frag = compile_shader(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
		{a_effect_present_frag, sizeof(a_effect_present_frag), a_effect_present_frag_msl, a_effect_present_frag_msl_entry}, 2, 1, 0, 0);
	SDL_GPUGraphicsPipeline* pipeline = nullptr;
	if (vert && frag) {
		SDL_GPUColorTargetDescription ct = {};
		ct.format = format;
		// The shader already weights RGB by coverage, color alpha and opacity.
		// ADD adds that RGB once and leaves destination alpha unchanged.
		set_blend_state(ct.blend_state, static_cast<int>(additive
			? blendMode_e::additive_prem : blendMode_e::normal_prem));

		SDL_GPUDepthStencilState ds = {};
		ds.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
		ds.front_stencil_state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
		ds.front_stencil_state.pass_op = SDL_GPU_STENCILOP_KEEP;
		ds.front_stencil_state.fail_op = SDL_GPU_STENCILOP_KEEP;
		ds.front_stencil_state.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
		ds.back_stencil_state = ds.front_stencil_state;

		SDL_GPURasterizerState rs = {};
		rs.fill_mode = SDL_GPU_FILLMODE_FILL;
		rs.cull_mode = SDL_GPU_CULLMODE_NONE;
		rs.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;

		SDL_GPUMultisampleState ms = {};
		ms.sample_count = samples;

		// 全屏三角形不需要顶点输入：显式 0 个 buffer / 0 个 attribute。
		SDL_GPUVertexInputState vi = {};

		SDL_GPUGraphicsPipelineCreateInfo info = {};
		info.vertex_shader = vert;
		info.fragment_shader = frag;
		info.vertex_input_state = vi;
		info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
		info.rasterizer_state = rs;
		info.multisample_state = ms;
		info.depth_stencil_state = ds;
		info.target_info.num_color_targets = 1;
		info.target_info.color_target_descriptions = &ct;
		pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
		if (!pipeline) {
			SDL_LogError(SDL_LOG_CATEGORY_GPU,
				"vgui: failed to create fx present pipeline: %s", SDL_GetError());
		}
	}
	if (vert) SDL_ReleaseGPUShader(device, vert);
	if (frag) SDL_ReleaseGPUShader(device, frag);
	// Legacy draws keep the cached fallback; a checked frame may retry a miss.
	ctx->fx_present_pipelines.insert_or_assign(key, pipeline);
	return pipeline;
}

// Check capability once; observable allocation failures do not change it.
bool detect_fx_capability(vgpu_ctx_t* ctx)
{
	SDL_GPUDevice* device = ctx->device->gpu_device;

	const bool mask_r8 = SDL_GPUTextureSupportsFormat(device,
		SDL_GPU_TEXTUREFORMAT_R8_UNORM, SDL_GPU_TEXTURETYPE_2D,
		SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
	const bool mask_rgba8 = SDL_GPUTextureSupportsFormat(device,
		SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTURETYPE_2D,
		SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
	const bool blur_r16 = SDL_GPUTextureSupportsFormat(device,
		SDL_GPU_TEXTUREFORMAT_R16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
		SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
	if ((!mask_r8 && !mask_rgba8) || !blur_r16)
		return false;
	ctx->fx_mask_format = mask_r8 ? SDL_GPU_TEXTUREFORMAT_R8_UNORM
		: SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
	ctx->fx_blur_format = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
	return true;
}

bool ensure_fx_resources(vgpu_ctx_t* ctx, bool need_blur)
{
	SDL_GPUDevice* device = ctx->device->gpu_device;
	if (!ctx->fx_sampler)
		ctx->fx_sampler = create_sampler(device);
	if (!ctx->fx_sampler)
		return false;

	// mask：与 a_vg 顶点布局相同，片元只输出覆盖度 alpha，单采样、无混合。
	if (!ctx->fx_mask_pipeline) {
		SDL_GPUShader* mask_frag = compile_shader(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
			{a_effect_mask_frag, sizeof(a_effect_mask_frag), a_effect_mask_frag_msl, a_effect_mask_frag_msl_entry}, 0, 0, 0, 0);
		if (!mask_frag)
			return false;
		static const SDL_GPUVertexAttribute attributes[] = {
			{ 0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, 0 },
			{ 1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, 8 },
			{ 2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, 16 },
		};
		SDL_GPUColorTargetDescription ct = {};
		ct.format = ctx->fx_mask_format;
		set_blend_state(ct.blend_state, static_cast<int>(blendMode_e::none));
		// 只需要覆盖度：R 单通道写入，省带宽也避免 RGBA8 回退时的多余填充。
		ct.blend_state.color_write_mask = SDL_GPU_COLORCOMPONENT_R;

		SDL_GPUDepthStencilState ds = {};
		ds.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
		ds.front_stencil_state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
		ds.front_stencil_state.pass_op = SDL_GPU_STENCILOP_KEEP;
		ds.front_stencil_state.fail_op = SDL_GPU_STENCILOP_KEEP;
		ds.front_stencil_state.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
		ds.back_stencil_state = ds.front_stencil_state;

		SDL_GPURasterizerState rs = {};
		rs.fill_mode = SDL_GPU_FILLMODE_FILL;
		rs.cull_mode = SDL_GPU_CULLMODE_NONE;
		rs.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;

		SDL_GPUVertexBufferDescription vbd = {};
		vbd.slot = 0;
		vbd.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
		vbd.pitch = OVG_VERTEX_SIZE;
		SDL_GPUVertexInputState vi = {};
		vi.num_vertex_buffers = 1;
		vi.vertex_buffer_descriptions = &vbd;
		vi.num_vertex_attributes = 3;
		vi.vertex_attributes = attributes;

		SDL_GPUMultisampleState ms = {};
		ms.sample_count = SDL_GPU_SAMPLECOUNT_1;

		SDL_GPUGraphicsPipelineCreateInfo info = {};
		info.vertex_shader = ctx->device->vg_vert;
		info.fragment_shader = mask_frag;
		info.vertex_input_state = vi;
		info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
		info.rasterizer_state = rs;
		info.multisample_state = ms;
		info.depth_stencil_state = ds;
		info.target_info.num_color_targets = 1;
		info.target_info.color_target_descriptions = &ct;
		ctx->fx_mask_pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
		SDL_ReleaseGPUShader(device, mask_frag);
		if (!ctx->fx_mask_pipeline)
			return false;
	}

	// 模糊：blur.comp 每次处理 8x8，读写各一张纹理。参数来自 device 的
	// threadcount 约定（8,8,1）。
	if (need_blur && !ctx->fx_blur_pipeline) {
		SDL_GPUComputePipelineCreateInfo cp = {};
		const ShaderSource blur_source{a_blur_comp, sizeof(a_blur_comp), a_blur_comp_msl, a_blur_comp_msl_entry};
		if (!select_shader_code(device, blur_source, cp.code, cp.code_size, cp.entrypoint, cp.format))
			return false;
		cp.num_samplers = 1;
		cp.num_uniform_buffers = 1;
		cp.num_readwrite_storage_textures = 1;
		cp.threadcount_x = 8;
		cp.threadcount_y = 8;
		cp.threadcount_z = 1;
		ctx->fx_blur_pipeline = SDL_CreateGPUComputePipeline(device, &cp);
		if (!ctx->fx_blur_pipeline)
			return false;
	}

	return true;
}

void destroy_fx_resources(vgpu_ctx_t* ctx)
{
	if (!ctx)
		return;
	SDL_GPUDevice* device = ctx->device ? ctx->device->gpu_device : nullptr;
	for (fx_set_t* set : ctx->fx_pool)
		destroy_fx_set(ctx->device, set);
	ctx->fx_pool.clear();
	for (fx_set_t* set : ctx->fx_in_use)
		destroy_fx_set(ctx->device, set);
	ctx->fx_in_use.clear();
	if (!device)
		return;
	if (ctx->fx_mask_pipeline) {
		SDL_ReleaseGPUGraphicsPipeline(device, ctx->fx_mask_pipeline);
		ctx->fx_mask_pipeline = nullptr;
	}
	for (auto& kv : ctx->fx_present_pipelines) {
		if (kv.second)
			SDL_ReleaseGPUGraphicsPipeline(device, kv.second);
	}
	ctx->fx_present_pipelines.clear();
	if (ctx->fx_blur_pipeline) {
		SDL_ReleaseGPUComputePipeline(device, ctx->fx_blur_pipeline);
		ctx->fx_blur_pipeline = nullptr;
	}
	if (ctx->fx_sampler) {
		SDL_ReleaseGPUSampler(device, ctx->fx_sampler);
		ctx->fx_sampler = nullptr;
	}
	ctx->fx_supported = false;
}

// 取一套与 (w, h, need_blur) 匹配的空闲纹理集合；池里没有就新建。
// 池里保存的都是 GPU 已确认写完的集合（由 staging_flight 归还）。
fx_set_t* fx_acquire(vgpu_ctx_t* ctx, int w, int h, bool need_blur)
{
	const size_t pixel_bytes = (ctx->fx_mask_format == SDL_GPU_TEXTUREFORMAT_R8_UNORM ? 1 : 4)
		+ (need_blur ? 4 : 0); // two R16_FLOAT textures
	if (static_cast<size_t>(w) > FX_MAX_TEXTURE_BYTES / pixel_bytes / static_cast<size_t>(h))
		return nullptr;
	const size_t bytes = static_cast<size_t>(w) * h * pixel_bytes;
	for (size_t i = 0; i < ctx->fx_pool.size(); ++i) {
		fx_set_t* set = ctx->fx_pool[i];
		if (set->width == w && set->height == h && set->need_blur == need_blur) {
			ctx->fx_pool.erase(ctx->fx_pool.begin() + static_cast<std::ptrdiff_t>(i));
			return set;
		}
	}

	// Evict only completed sets. Don't stall or overcommit when the GPU is behind.
	fx_trim_pool(ctx, bytes);
	if (bytes > FX_MAX_TEXTURE_BYTES - ctx->fx_texture_bytes)
		return nullptr;

	auto* set = new fx_set_t();
	set->bytes = bytes;
	set->width = w;
	set->height = h;
	set->need_blur = need_blur;
	const SDL_GPUTextureUsageFlags mask_usage =
		SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
	set->mask = create_texture(ctx->device, w, h, ctx->fx_mask_format, mask_usage);
	if (!set->mask) {
		delete set;
		return nullptr;
	}
	if (need_blur) {
		const SDL_GPUTextureUsageFlags blur_usage =
			SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
		set->tmp = create_texture(ctx->device, w, h, ctx->fx_blur_format, blur_usage);
		if (set->tmp)
			set->blur = create_texture(ctx->device, w, h, ctx->fx_blur_format, blur_usage);
		if (!set->tmp || !set->blur) {
			// On an implicit-submit failure the managed process retains the
			// unproved handles instead of releasing them on this command path.
			if (vgpu_device_cleanup_allowed(ctx->device)) destroy_fx_set(ctx->device, set);
			return nullptr;
		}
	}
	ctx->fx_texture_bytes += bytes;
	return set;
}

// Retain a small cache, and free idle textures to make room for different ROIs.
void fx_trim_pool(vgpu_ctx_t* ctx, size_t reserve_bytes)
{
	constexpr size_t kMaxSets = 16;
	while (!ctx->fx_pool.empty() && (ctx->fx_pool.size() > kMaxSets ||
		reserve_bytes > FX_MAX_TEXTURE_BYTES - ctx->fx_texture_bytes)) {
		ctx->fx_texture_bytes -= ctx->fx_pool.front()->bytes;
		destroy_fx_set(ctx->device, ctx->fx_pool.front());
		ctx->fx_pool.erase(ctx->fx_pool.begin());
	}
}

// bounds 是录制阶段 apply_effect_bounds() 算好的包围盒（已含 3*sigma 外扩）。
bool fx_roi_from_bounds(const vgcmd_t* c, const vg_fbo_t* fbo, glm::ivec4& roi)
{
	if (!c || !fbo || !(c->bounds.z > 0.0f) || !(c->bounds.w > 0.0f))
		return false;
	const float fx0 = (std::max)(c->bounds.x, 0.0f);
	const float fy0 = (std::max)(c->bounds.y, 0.0f);
	const float fx1 = (std::min)(c->bounds.x + c->bounds.z, static_cast<float>(fbo->width));
	const float fy1 = (std::min)(c->bounds.y + c->bounds.w, static_cast<float>(fbo->height));
	if (!(fx1 > fx0) || !(fy1 > fy0))
		return false;
	const int x0 = static_cast<int>(std::floor(fx0));
	const int y0 = static_cast<int>(std::floor(fy0));
	const int x1 = static_cast<int>(std::ceil(fx1));
	const int y1 = static_cast<int>(std::ceil(fy1));
	if (x1 <= x0 || y1 <= y0)
		return false;
	roi = glm::ivec4(x0, y0, x1 - x0, y1 - y0);
	return true;
}

// 把这条 fill/stroke 的几何重画到 R8 mask 上：viewport 取 ROI 尺寸，几何整体
// 平移 -roi.xy（平移落在 mat3 的第三列）。没有 stencil，裁剪靠 ROI 本身。
bool render_effect_mask(vgpu_ctx_t* ctx, SDL_GPUCommandBuffer* cmd,
	ovg_draw_data_t* kd, vgcmd_t* c, vgpu_texture_t* mask, const glm::ivec4& roi)
{
	if (!ctx || !cmd || !kd || !c || !c->state || !mask || !mask->texture)
		return false;
	SDL_GPUColorTargetInfo ct = {};
	ct.texture = mask->texture;
	ct.load_op = SDL_GPU_LOADOP_CLEAR;
	ct.store_op = SDL_GPU_STOREOP_STORE;
	ct.clear_color = { 0.0f, 0.0f, 0.0f, 0.0f };
	SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &ct, 1, nullptr);
	if (!pass)
		return false;

	set_viewport2d(pass, roi.z, roi.w);
	SDL_Rect sc = { 0, 0, roi.z, roi.w };
	SDL_SetGPUScissor(pass, &sc);
	SDL_BindGPUGraphicsPipeline(pass, ctx->fx_mask_pipeline);
	bind_vertex_buffer(pass, ctx->vbo, kd->vg_offset.x);
	bind_index_buffer(pass, ctx->ibo, kd->vg_offset.y);

	push_constants_t pc = c->state->pushConsts;
	pc.size = { static_cast<float>(roi.z), static_cast<float>(roi.w) };
	pc.mat[2].x -= static_cast<float>(roi.x);
	pc.mat[2].y -= static_cast<float>(roi.y);
	pc.source = { 1.0f, 1.0f, 1.0f, 1.0f };
	pc.fsq_patternType = static_cast<uint32_t>(vg_pattern_type_t::VG_PATTERN_TYPE_SOLID);
	pc.opacity = 1.0f;
	SDL_PushGPUVertexUniformData(cmd, 0, &pc, sizeof(pc));

	if (c->index.y > 0) {
		SDL_DrawGPUIndexedPrimitives(pass, static_cast<Uint32>(c->index.y), 1,
			static_cast<Uint32>(c->index.x), static_cast<int32_t>(c->vertex.x), 0);
	}
	else {
		SDL_DrawGPUPrimitives(pass, static_cast<Uint32>(c->vertex.y), 1,
			static_cast<Uint32>(c->vertex.x), 0);
	}
	SDL_EndGPURenderPass(pass);
	return true;
}

bool dispatch_fx_blur(vgpu_ctx_t* ctx, SDL_GPUCommandBuffer* cmd,
	vgpu_texture_t* dst, vgpu_texture_t* src, const fx_blur_params_t& params,
	int w, int h)
{
	if (!ctx || !cmd || !ctx->fx_blur_pipeline || !dst || !dst->texture ||
		!src || !src->texture || w <= 0 || h <= 0)
		return false;
	SDL_GPUStorageTextureReadWriteBinding rw = {};
	rw.texture = dst->texture;
	rw.layer = 0;
	rw.mip_level = 0;
	rw.cycle = false;
	SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &rw, 1, nullptr, 0);
	if (!pass)
		return false;
	SDL_BindGPUComputePipeline(pass, ctx->fx_blur_pipeline);
	SDL_GPUTextureSamplerBinding binding = { src->texture, ctx->fx_sampler };
	SDL_BindGPUComputeSamplers(pass, 0, &binding, 1);
	SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
	SDL_DispatchGPUCompute(pass,
		static_cast<Uint32>((w + 7) / 8), static_cast<Uint32>((h + 7) / 8), 1);
	SDL_EndGPUComputePass(pass);
	return true;
}

// 主 pass 之前把一条命令的特效算好：mask → 水平模糊 → 垂直模糊。
bool prepare_effect(vgpu_ctx_t* ctx, SDL_GPUCommandBuffer* cmd,
	ovg_draw_data_t* kd, vgcmd_t* c, vg_fbo_t* fbo, fx_result_t* out, bool checked)
{
	out->tex = nullptr;
	const vg_effect_t& e = c->state->effect;
	if (c->ref < 0 || e.type == VG_EFFECT_NONE || e.opacity <= 0.0f)
		return true;
	if (((e.color >> 24) & 0xFF) == 0)
		return true;
	if (c->index.y == 0 && c->vertex.y == 0)
		return true;
	glm::ivec4 roi;
	if (!fx_roi_from_bounds(c, fbo, roi))
		return true;
	const bool need_blur = e.sigma > 0.01f;
	if (checked && !ensure_fx_resources(ctx, need_blur))
		return false;
	// 合成管线绑定在目标 pass 上，格式/采样数必须对得上；对不上就跳过特效，
	// 主体照常绘制（HDR 或自定义采样的离屏 FBO 走这条路）。
	const SDL_GPUTextureFormat target_format = (fbo->color_format != SDL_GPU_TEXTUREFORMAT_INVALID)
		? fbo->color_format : ctx->color_format;
	SDL_GPUGraphicsPipeline* pipeline = get_fx_present_pipeline(ctx, target_format,
		fbo->samples, e.blend == VG_EFFECT_BLEND_ADD, checked);
	if (!pipeline)
		return false;

	const int w = roi.z;
	const int h = roi.w;

	fx_set_t* set = fx_acquire(ctx, w, h, need_blur);
	if (!set)
		return false;
	ctx->fx_in_use.push_back(set);
	if (!render_effect_mask(ctx, cmd, kd, c, set->mask, roi))
		return false;

	if (need_blur) {
		fx_blur_params_t bp = {};
		bp.texel = { 1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h) };
		bp.sigma = e.sigma;
		bp.axis = 0;
		if (!dispatch_fx_blur(ctx, cmd, set->tmp, set->mask, bp, w, h))
			return false;
		bp.axis = 1;
		if (!dispatch_fx_blur(ctx, cmd, set->blur, set->tmp, bp, w, h))
			return false;
	}

	out->pipeline = pipeline;
	out->tex = need_blur ? set->blur : set->mask;
	out->mask = set->mask;
	out->rect = glm::vec4(static_cast<float>(roi.x), static_cast<float>(roi.y),
		static_cast<float>(w), static_cast<float>(h));
	out->color = glm::vec4(
		static_cast<float>(e.color & 0xFF) / 255.0f,
		static_cast<float>((e.color >> 8) & 0xFF) / 255.0f,
		static_cast<float>((e.color >> 16) & 0xFF) / 255.0f,
		static_cast<float>((e.color >> 24) & 0xFF) / 255.0f);
	out->offset = e.offset;
	out->spread = e.spread;
	out->opacity = e.opacity;
	out->mode = (e.type == VG_EFFECT_OUTER_GLOW) ? 0
		: (e.type == VG_EFFECT_INNER_GLOW) ? 1 : 2;
	return true;
}

// 在目标 pass 里叠一层特效：scissor 到 ROI ∩ 当前裁剪，画一个全屏三角形，
// 由 effect_present.frag 按 mode 合成，结束后把 scissor 还给调用方。
void draw_effect_quad(vg_fbo_t* fbo, SDL_GPURenderPass* pass,
	const fx_result_t* fx, SDL_Rect* clip, ovg_text_gradient_frame_metrics* metrics)
{
	if (!fbo || !pass || !fx || !fx->tex)
		return;
	vgpu_ctx_t* ctx = fbo->ctx;
	if (!ctx || !ctx->fx_sampler)
		return;

	int x0 = static_cast<int>(fx->rect.x);
	int y0 = static_cast<int>(fx->rect.y);
	int x1 = x0 + static_cast<int>(fx->rect.z);
	int y1 = y0 + static_cast<int>(fx->rect.w);
	if (clip && clip->w > 0 && clip->h > 0) {
		x0 = (std::max)(x0, clip->x);
		y0 = (std::max)(y0, clip->y);
		x1 = (std::min)(x1, clip->x + clip->w);
		y1 = (std::min)(y1, clip->y + clip->h);
	}
	x0 = (std::max)(x0, 0);
	y0 = (std::max)(y0, 0);
	x1 = (std::min)(x1, static_cast<int>(fbo->width));
	y1 = (std::min)(y1, static_cast<int>(fbo->height));
	if (x1 <= x0 || y1 <= y0)
		return;
	SDL_Rect rc = { x0, y0, x1 - x0, y1 - y0 };
	SDL_SetGPUScissor(pass, &rc);
	SDL_BindGPUGraphicsPipeline(pass, fx->pipeline);

	SDL_GPUTextureSamplerBinding bindings[2] = {
		{ fx->mask->texture, ctx->fx_sampler },
		{ fx->tex->texture, ctx->fx_sampler },
	};
	SDL_BindGPUFragmentSamplers(pass, 0, bindings, 2);

	// 与 effect_present.frag 的 Params 布局逐字段对齐（56 字节）。
	struct fx_present_params_t {
		int mode;
		float spread;
		float opacity;
		float pad0;
		float offset[2];
		float color[4];
		float rect[4];
	};
	static_assert(sizeof(fx_present_params_t) == 56, "fx_present_params_t must match effect_present.frag");
	fx_present_params_t pu = {};
	pu.mode = fx->mode;
	pu.spread = fx->spread;
	pu.opacity = fx->opacity;
	pu.offset[0] = fx->offset.x;
	pu.offset[1] = fx->offset.y;
	pu.color[0] = fx->color.x;
	pu.color[1] = fx->color.y;
	pu.color[2] = fx->color.z;
	pu.color[3] = fx->color.w;
	pu.rect[0] = fx->rect.x;
	pu.rect[1] = fx->rect.y;
	pu.rect[2] = fx->rect.z;
	pu.rect[3] = fx->rect.w;
	SDL_PushGPUFragmentUniformData(fbo->cmd, 0, &pu, sizeof(pu));
	if (metrics) metrics->fragment_uniform_bytes += sizeof(pu);
	SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);

	// 恢复调用方的裁剪状态，否则后续文字/图形会被 ROI 裁掉。
	if (clip && clip->w > 0 && clip->h > 0)
		SDL_SetGPUScissor(pass, clip);
	else {
		SDL_Rect full = { 0, 0, static_cast<int>(fbo->width), static_cast<int>(fbo->height) };
		SDL_SetGPUScissor(pass, &full);
	}
}

void apply_scissor(vg_fbo_t* fbo, SDL_GPURenderPass* pass,
	const glm::vec4* rect, SDL_Rect* current)
{
	SDL_Rect result = { 0, 0, static_cast<int>(fbo->width), static_cast<int>(fbo->height) };
	if (rect) {
		int x = static_cast<int>(rect->x);
		int y = static_cast<int>(rect->y);
		int w = static_cast<int>(rect->z);
		int h = static_cast<int>(rect->w);
		if (w < 0 || h < 0) {
			result = { 0, 0, static_cast<int>(fbo->width), static_cast<int>(fbo->height) };
		}
		else {
			const int max_x = (std::max)(static_cast<int>(fbo->width) - 1, 0);
			const int max_y = (std::max)(static_cast<int>(fbo->height) - 1, 0);
			int x0 = (std::min)((std::max)(x, 0), max_x);
			int y0 = (std::min)((std::max)(y, 0), max_y);
			int x1 = (std::clamp)(x + w, x0 + 1, static_cast<int>(fbo->width));
			int y1 = (std::clamp)(y + h, y0 + 1, static_cast<int>(fbo->height));
			result.x = x0;
			result.y = y0;
			result.w = (std::max)(x1 - x0, 1);
			result.h = (std::max)(y1 - y0, 1);
		}
	}
	SDL_SetGPUScissor(pass, &result);
	if (current)
		*current = result;
}

void draw_ct(SDL_GPURenderPass* pass, vgcmd_t* cmd)
{
	if (cmd->index.y > 0) {
		SDL_DrawGPUIndexedPrimitives(pass, static_cast<Uint32>(cmd->index.y), 1,
			static_cast<Uint32>(cmd->index.x), static_cast<int32_t>(cmd->vertex.x), 0);
	}
	else {
		SDL_DrawGPUPrimitives(pass, static_cast<Uint32>(cmd->vertex.y), 1,
			static_cast<Uint32>(cmd->vertex.x), 0);
	}
}

void sort_gradient_stops(vg_gradient_t* gradient, float* stops, uint32_t count)
{
	auto* colors = gradient->colors;
	for (uint32_t i = 1; i < count; ++i) {
		const float key_stop = stops[i];
		const glm::vec4 key_color = colors[i];
		int j = static_cast<int>(i) - 1;
		while (j >= 0 && stops[j] > key_stop) {
			stops[j + 1] = stops[j];
			colors[j + 1] = colors[j];
			--j;
		}
		stops[j + 1] = key_stop;
		colors[j + 1] = key_color;
	}
}

void transform_gradient(vg_gradient_t* gradient, int type,
	const glm::mat3& mat, const glm::mat3& pattern_mat)
{
	glm::vec3 cp0[2] = {
		glm::vec3(gradient->cp[0].x, gradient->cp[0].y, 1.0f),
		glm::vec3(gradient->cp[0].z, gradient->cp[0].w, 1.0f)
	};
	glm::vec3 cp1[2] = {
		glm::vec3(gradient->cp[1].x, gradient->cp[1].y, 1.0f),
		glm::vec3(gradient->cp[1].z, gradient->cp[1].w, 1.0f)
	};

	const glm::mat3 m = mat * glm::inverse(pattern_mat);
	cp0[0] = m * cp0[0];
	if (type == static_cast<int>(vg_pattern_type_t::VG_PATTERN_TYPE_LINEAR)) {
		cp0[1] = m * cp0[1];
	}
	else {
		cp1[0] = m * cp1[0];
		cp0[1].z = 0.0f;
		cp0[1] = m * cp0[1];
		cp1[1].z = 0.0f;
		cp1[1] = m * cp1[1];
	}

	gradient->cp[0] = glm::vec4(glm::vec2(cp0[0]), glm::vec2(cp0[1]));
	gradient->cp[1] = glm::vec4(glm::vec2(cp1[0]), glm::vec2(cp1[1]));
	sort_gradient_stops(gradient, gradient->stops, gradient->count);
}

void draw_vg(vg_fbo_t* fbo, SDL_GPURenderPass* pass, vgcmd_t* cmd,
	SDL_Rect* current_scissor, const glm::uvec2& offset,
	const fx_result_t* fx, ovg_text_gradient_frame_metrics* metrics, ovg_text_atlas_draw_counts* masks,
	bool checked)
{
	if (!cmd || !fbo || !fbo->ctx)
		return;

	vgpu_ctx_t* ctx = fbo->ctx;
	if (checked) {
		// Clip and clear are state/pass operations, not mesh draws.
		if (cmd->type == 2) {
			if (static_cast<int>(cmd->bounds.z) && static_cast<int>(cmd->bounds.w))
				apply_scissor(fbo, pass, &cmd->bounds, current_scissor);
			return;
		}
		if (cmd->type == 4 || (cmd->type <= 1 && !cmd->index.y && !cmd->vertex.y))
			return;
	}

	// 外发光/阴影叠在主体之前，内发光叠在主体之后（neon 那种“描边自己发亮”
	// 就是 outer glow，文字发光仍靠上层叠副本，见 sample/vgui_demo.cpp）。
	const bool fx_valid = fx && fx->tex && fx->mask;
	if (fx_valid && fx->mode != 1)
		draw_effect_quad(fbo, pass, fx, current_scissor, metrics);
	bind_vertex_buffer(pass, ctx->vbo, offset.x);
	bind_index_buffer(pass, ctx->ibo, offset.y);

	vg_state_save_t* state = cmd->state;
	push_constants_t pc = {};
	vg_gradient_t gradient = {};
	SDL_GPUTextureSamplerBinding binding = {
		fbo->ctx->device->empty_texture->texture,
		fbo->ctx->device->empty_texture->sampler
	};

	if (state) {
		pc = state->pushConsts;
		pc.size = { static_cast<float>(fbo->width), static_cast<float>(fbo->height) };
		glm::mat3x3 inverse_matrix = pc.mat;
		pc.matInv = glm::inverse(inverse_matrix);

		if (state->pattern && state->pattern->type != vg_pattern_type_t::VG_PATTERN_TYPE_SOLID) {
			const float smax = static_cast<float>((std::max)(fbo->width, fbo->height));
			pc.source = { smax, smax, 0.0f, 0.0f };

			if (state->pattern->type == vg_pattern_type_t::VG_PATTERN_TYPE_SURFACE) {
				auto* texture = static_cast<vgpu_texture_t*>(state->pattern->data);
				if (texture && texture->texture) {
					binding.texture = texture->texture;
					binding.sampler = texture->sampler ? texture->sampler : fbo->ctx->device->empty_texture->sampler;
					pc.source.z = static_cast<float>(fbo->width);
					pc.source.w = static_cast<float>(fbo->height);
					if (state->pattern->hasMatrix)
						pc.matInv = pc.matInv * glm::mat3(state->pattern->matrix);
				}
			}
		}

		uint32_t pattern_type = state->pattern
			? static_cast<uint32_t>(state->pattern->type)
			: static_cast<uint32_t>(vg_pattern_type_t::VG_PATTERN_TYPE_SOLID);
		if (state->pattern && state->pattern->data &&
			state->pattern->type != vg_pattern_type_t::VG_PATTERN_TYPE_SURFACE) {
			gradient = *static_cast<const vg_gradient_t*>(state->pattern->data);
			if (state->pattern->type == vg_pattern_type_t::VG_PATTERN_TYPE_LINEAR &&
				gradient.type == ovg_colr_linear) {
				pattern_type = ovg_colr_linear;  // Affine t is already in the mesh UV.x.
			}
			else if (const auto* page = ovg_text_atlas_page(*cmd)) {
				const auto* atlas = ctx->scoped_atlases.find(page);
				if (!atlas || atlas->upload_pending) return; // Checked before submitting the render pass.
				binding = {atlas->texture->texture, atlas->texture->sampler};
				pattern_type = ovg_text_atlas_linear;
			}
			else {
				glm::mat3 pattern_matrix = glm::mat3(1.0f);
				if (state->pattern->hasMatrix)
					pattern_matrix = state->pattern->matrix;
				transform_gradient(&gradient, static_cast<int>(state->pattern->type),
					pc.mat, pattern_matrix);
			}
		}

		pc.fsq_patternType = (pc.fsq_patternType & FULLSCREEN_BIT) | (pattern_type & SRCTYPE_MASK);
	}

	SDL_GPUGraphicsPipeline* vg_pipeline = get_vg_pipeline(ctx, fbo,
		state ? static_cast<int>(state->curOperator) : static_cast<int>(vg_operator_t::VG_OPERATOR_OVER), checked);
	if (!vg_pipeline)
		return;
	SDL_BindGPUGraphicsPipeline(pass, vg_pipeline);
	SDL_PushGPUVertexUniformData(fbo->cmd, 0, &pc, sizeof(pc));
	SDL_PushGPUFragmentUniformData(fbo->cmd, 0, &gradient, sizeof(gradient));
	if (metrics) {
		metrics->vertex_uniform_bytes += sizeof(pc);
		metrics->fragment_uniform_bytes += sizeof(gradient);
	}
	SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);

	switch (cmd->type) {
	case 0:
	case 1:
		draw_ct(pass, cmd);
		if (masks && (pc.fsq_patternType & SRCTYPE_MASK) == ovg_text_atlas_linear) {
			++masks->draws;
			masks->indices += cmd->index.y;
		}
		if (metrics) {
			++metrics->primary_draws;
			if ((pc.fsq_patternType & SRCTYPE_MASK) == ovg_colr_linear) ++metrics->gradient_draws;
		}
		break;
	case 2: {
		const int w = static_cast<int>(cmd->bounds.z);
		const int h = static_cast<int>(cmd->bounds.w);
		if (w != 0 && h != 0) {
			apply_scissor(fbo, pass, &cmd->bounds, current_scissor);
		}
		// bounds 为 0 且存在几何数据时，是路径模板裁剪。本后端不支持，
		// vgui 不使用该路径；保留 scissor 状态即可。
		break;
	}
	case 3: {
		pc.fsq_patternType |= FULLSCREEN_BIT;
		SDL_PushGPUVertexUniformData(fbo->cmd, 0, &pc, sizeof(pc));
		SDL_DrawGPUPrimitives(pass, 3, 1, static_cast<Uint32>(cmd->full_screen_quad), 0);
		pc.fsq_patternType &= ~FULLSCREEN_BIT;
		SDL_PushGPUVertexUniformData(fbo->cmd, 0, &pc, sizeof(pc));
		if (metrics) {
			++metrics->primary_draws;
			metrics->vertex_uniform_bytes += 2 * sizeof(pc);
		}
		break;
	}
	case 4:
		// clear 由 render pass 的 LOADOP_CLEAR 负责。
		break;
	default:
		break;
	}

	// 内发光画在主体之后：掩码在主体覆盖区域内侧，先画光再画主体会被盖住。
	if (fx_valid && fx->mode == 1 && (cmd->type == 0 || cmd->type == 1))
		draw_effect_quad(fbo, pass, fx, current_scissor, metrics);
}

void draw_geom(vg_fbo_t* fbo, SDL_GPURenderPass* pass, geom_cmd_t* cmd,
	const glm::uvec3& offset, bool scoped_atlas, ovg_text_gradient_frame_metrics* metrics, bool checked)
{
	if (!cmd || !fbo || !fbo->ctx)
		return;
	if (checked && !cmd->elemCount)
		return;

	vgpu_ctx_t* ctx = fbo->ctx;
	auto* image = static_cast<vg_image_t*>(cmd->texture);
	const auto* atlas = scoped_atlas && image ? ctx->scoped_atlases.find(image) : nullptr;
	if (atlas && atlas->upload_pending)
		return;
	if (cmd->v_offset != 0 || cmd->texture_mask || cmd->instance_count > 1) {
		// 双面、蒙版和实例化需要参考实现中的额外管线；vgui 不使用。
		return;
	}

	SDL_GPUGraphicsPipeline* pipeline = get_geom_pipeline(ctx, fbo, &cmd->state, metrics);
	if (!pipeline)
		return;

	SDL_BindGPUGraphicsPipeline(pass, pipeline);
	bind_vertex_buffer(pass, ctx->vbo, offset.x);
	bind_index_buffer(pass, ctx->ibo, offset.z);

	SDL_GPUTextureSamplerBinding binding = {
		ctx->device->empty_texture->texture,
		ctx->device->empty_texture->sampler
	};
	if (atlas) {
		binding = {atlas->texture->texture, atlas->texture->sampler};
	}
	else if (image) {
		if (!ctx->color_tiles.bind(image, binding)) {
			const auto it = ctx->textures.find(image->id);
			if (it != ctx->textures.end() && it->second->texture) {
				binding.texture = it->second->texture;
				binding.sampler = it->second->sampler ? it->second->sampler : ctx->device->empty_texture->sampler;
			}
		}
	}
	SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);

	struct PushConstants {
		glm::mat4 mvp;
		uint32_t instance_pos;
	};
	PushConstants pc = { cmd->mat, cmd->instance_ssbo_pos };
	SDL_PushGPUVertexUniformData(fbo->cmd, 0, &pc, sizeof(pc));

	// OVG reserves UINT32_MAX for non-indexed draw data.
	const bool indexed = !checked || cmd->firstIndex != (std::numeric_limits<uint32_t>::max)();
	if (indexed) {
		SDL_DrawGPUIndexedPrimitives(pass, cmd->elemCount, 1,
			static_cast<Uint32>(cmd->firstIndex), cmd->vertexOffset, 0);
	}
	else {
		SDL_DrawGPUPrimitives(pass, cmd->elemCount, 1, cmd->vertexOffset, 0);
	}
	if (metrics) {
		metrics->vertex_uniform_bytes += sizeof(pc);
		++metrics->primary_draws;
		if (atlas) {
			++metrics->atlas_draws;
			if (indexed) metrics->atlas_indices += cmd->elemCount;
		}
	}
}

// Checked hosts use one draw list. Resolve all fallible primary draw
// dependencies before touching the destination; encode uses these same caches.
vgpu_frame_result check_draws(vgpu_ctx_t* ctx, ovg_draw_data_t& data, bool allow_clear_only)
{
	auto* fbo = data.fbo;
	if ((data.count && !data.d) || !fbo->width || !fbo->height ||
		(fbo->samples != SDL_GPU_SAMPLECOUNT_1 &&
			(!fbo->color_msaa_tex || !fbo->color_msaa_tex->texture)))
		return vgpu_frame_result::incomplete;
	const auto in_range = [](size_t first, size_t count, size_t total) {
		return first <= total && count <= total - first;
	};
	auto result = vgpu_frame_result::complete;
	bool has_draw = false;
	for (size_t i = 0; i < data.count; ++i) {
		const auto& command = data.d[i];
		if (command.g.stype == DRAW_VG) {
			const auto& draw = command.vg;
			switch (draw.type) {
			case 0:
			case 1:
				if (!draw.index.y && !draw.vertex.y) continue;
				if (!in_range(draw.vertex.x, draw.vertex.y, data.v_count) ||
					!in_range(draw.index.x, draw.index.y, data.i_count))
					return vgpu_frame_result::incomplete;
				break;
			case 2:
				if (draw.vertex.y || draw.index.y) // Path stencil is not supported.
					return vgpu_frame_result::incomplete;
				continue;
			case 3:
				if (!in_range(draw.full_screen_quad, 3, data.v_count))
					return vgpu_frame_result::incomplete;
				break;
			case 4: continue;
			default: return vgpu_frame_result::incomplete;
			}
			// VGUI's checked 2D images are indexed geometry, not OVG surface patterns.
			const auto* state = draw.state;
			if (state && state->pattern &&
				state->pattern->type == vg_pattern_type_t::VG_PATTERN_TYPE_SURFACE)
				return vgpu_frame_result::incomplete;
			const auto op = state ? state->curOperator : vg_operator_t::VG_OPERATOR_OVER;
			if (!get_vg_pipeline(ctx, fbo, static_cast<int>(op), true))
				return vgpu_frame_result::incomplete;
			has_draw = true;
		}
		else if (command.g.stype == DRAW_GEOM) {
			const auto& draw = command.g;
			if (!draw.elemCount) continue;
			if (draw.v_offset || draw.texture_mask || draw.instance_count > 1 ||
				static_cast<size_t>(draw.vertexOffset) >= data.v1_count)
				return vgpu_frame_result::incomplete;
			if (draw.firstIndex == (std::numeric_limits<uint32_t>::max)()) {
				if (!in_range(draw.vertexOffset, draw.elemCount, data.v1_count))
					return vgpu_frame_result::incomplete;
			}
			else if (!in_range(draw.firstIndex, draw.elemCount, data.ig_count))
				return vgpu_frame_result::incomplete;
			if (!get_geom_pipeline(ctx, fbo, &draw.state, nullptr, true))
				return vgpu_frame_result::incomplete;
			has_draw = true;
			if (const auto* image = static_cast<const vg_image_t*>(draw.texture)) {
				SDL_GPUTextureSamplerBinding tile{};
				if (ctx->color_tiles.bind(image, tile)) {
					if (!tile.texture || !tile.sampler)
						result = vgpu_frame_result::glyph_fallback;
				}
				else {
					const auto it = ctx->textures.find(image->id);
					if (it == ctx->textures.end() || !it->second->texture ||
						(it->second->owns_texture && !it->second->image_ready))
						return vgpu_frame_result::incomplete;
				}
			}
		}
		else
			return vgpu_frame_result::incomplete;
	}
	return has_draw || (allow_clear_only && fbo->clear) ? result : vgpu_frame_result::incomplete;
}

// ---------------------------------------------------------------------------
// FBO / pass
// ---------------------------------------------------------------------------

void begin_pass(vgpu_ctx_t* ctx, vg_fbo_t* fbo, bool clear)
{
	if (!ctx || !fbo || !ctx->current_cmd)
		return;

	SDL_GPUTexture* target = fbo->swapchain;
	if (!target && fbo->color_tex)
		target = fbo->color_tex->texture;
	if (!target)
		return;

	SDL_GPUTexture* render_target = fbo->color_msaa_tex
		? fbo->color_msaa_tex->texture
		: target;

	// Load-op over MSAA: the host wrote its scene into the swapchain, but the
	// pass renders into the separate MSAA texture and the resolve at the end
	// overwrites the swapchain wholesale.  Without preloading, the UI pass
	// would LOAD an undefined MSAA buffer and every frame would present random
	// background content (flicker).  Copy the swapchain content into the MSAA
	// texture first so LOAD sees the host's frame.
	if (fbo->color_msaa_tex && !clear && fbo->swapchain) {
		SDL_GPUBlitInfo preload = {};
		preload.source.texture = fbo->swapchain;
		preload.source.w = fbo->width;
		preload.source.h = fbo->height;
		preload.destination.texture = fbo->color_msaa_tex->texture;
		preload.destination.w = fbo->width;
		preload.destination.h = fbo->height;
		preload.load_op = SDL_GPU_LOADOP_DONT_CARE;
		preload.filter = SDL_GPU_FILTER_LINEAR;
		SDL_BlitGPUTexture(ctx->current_cmd, &preload);
	}

	SDL_GPUColorTargetInfo color_info = {};
	color_info.texture = render_target;
	color_info.load_op = clear ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
	color_info.store_op = fbo->color_msaa_tex ? SDL_GPU_STOREOP_RESOLVE : SDL_GPU_STOREOP_STORE;
	color_info.clear_color = { 0.0f, 0.0f, 0.0f, 0.0f };
	// Offscreen targets rewritten every frame are sampled later in the same
	// command buffer; cycling prevents a write/write race against the still
	// pending previous frame.  Never cycle the swapchain (SDL owns it).
	color_info.cycle = fbo->cycle_target;
	if (fbo->color_msaa_tex) {
		color_info.resolve_texture = target;
		color_info.resolve_mip_level = 0;
		color_info.resolve_layer = 0;
	}

	SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(ctx->current_cmd, &color_info, 1, nullptr);
	if (!pass)
		return;

	fbo->cmd = ctx->current_cmd;
	ctx->pass = pass;

	SDL_GPUViewport viewport = {};
	viewport.x = 0.0f;
	viewport.y = static_cast<float>(fbo->height);
	viewport.w = static_cast<float>(fbo->width);
	viewport.h = -static_cast<float>(fbo->height);
	viewport.min_depth = 0.0f;
	viewport.max_depth = 1.0f;
	SDL_SetGPUViewport(pass, &viewport);

	SDL_Rect scissor = { 0, 0, static_cast<int>(fbo->width), static_cast<int>(fbo->height) };
	SDL_SetGPUScissor(pass, &scissor);
}

void end_pass(vgpu_ctx_t* ctx, vg_fbo_t* fbo)
{
	if (ctx && ctx->pass) {
		SDL_EndGPURenderPass(ctx->pass);
		ctx->pass = nullptr;
	}
	if (fbo)
		fbo->cmd = nullptr;
}

bool ensure_swapchain(vgpu_ctx_t* ctx, SDL_GPUCommandBuffer* cmd, vg_fbo_t* fbo, bool wait)
{
	if (!fbo->window)
		return fbo->color_tex != nullptr;

	if (fbo->swapchain) {
		ctx->swapchain_acquired = true;
		return true;
	}

	SDL_GPUTexture* swapchain = nullptr;
	Uint32 width = 0;
	Uint32 height = 0;
	const bool ok = wait
		? SDL_WaitAndAcquireGPUSwapchainTexture(cmd, fbo->window, &swapchain, &width, &height)
		: SDL_AcquireGPUSwapchainTexture(cmd, fbo->window, &swapchain, &width, &height);
	if (swapchain && ctx->device->managed)
		ctx->swapchain_acquired = true;
	if (!ok && ctx->device->managed) {
		// A false result can include a failed swapchain wait/recreation.
		// Only true + null is the documented no-image, retryable result.
		stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU swapchain acquisition failed");
		return false;
	}
	if (!ok || !swapchain)
		return false;
	if (width == 0 || height == 0) {
		if (ctx->device->managed) {
			ctx->swapchain_acquired = true;
			SDL_SetError("acquired a swapchain texture without a drawable size");
			stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU swapchain unusable");
		}
		return false;
	}

	if (width != fbo->width || height != fbo->height) {
		if (!SDL_WaitForGPUSwapchain(ctx->device->gpu_device, fbo->window) && ctx->device->managed) {
			ctx->swapchain_acquired = true;
			stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU swapchain resize wait failed");
			return false;
		}
		vgpu_reset_fbo(fbo, static_cast<int>(width), static_cast<int>(height));
		if (reject_render(ctx->device))
			return false;
	}
	fbo->swapchain = swapchain;
	fbo->display_size = { static_cast<int>(width), static_cast<int>(height) };
	ctx->swapchain_acquired = true;
	return true;
}

} // namespace

// ---------------------------------------------------------------------------
// 公共接口
// ---------------------------------------------------------------------------

vgpu_device_t* vgpu_create_device(SDL_GPUDevice* gpu_device)
{
	return vgpu_create_device(gpu_device, false);
}

vgpu_device_t* vgpu_create_device(SDL_GPUDevice* gpu_device, bool managed)
{
	if (!gpu_device)
		return nullptr;

	auto* device = new vgpu_device_t();
	device->gpu_device = gpu_device;
	device->managed = managed;
	device->retired_color_tiles = ovg_sdl3_color_tiles::retirement::attach(gpu_device);

	device->vg_vert = compile_shader(gpu_device, SDL_GPU_SHADERSTAGE_VERTEX,
		{vg_vert, sizeof(vg_vert), vg_vert_msl, vg_vert_msl_entry}, 0, 1, 0, 0);
	device->vg_frag = compile_shader(gpu_device, SDL_GPU_SHADERSTAGE_FRAGMENT,
		{vg_frag, sizeof(vg_frag), vg_frag_msl, vg_frag_msl_entry}, 1, 1, 0, 0);
	device->geom_vert = compile_shader(gpu_device, SDL_GPU_SHADERSTAGE_VERTEX,
		{a_base3d_vert, sizeof(a_base3d_vert), a_base3d_vert_msl, a_base3d_vert_msl_entry}, 0, 1, 0, 0);
	device->geom_frag = compile_shader(gpu_device, SDL_GPU_SHADERSTAGE_FRAGMENT,
		{a_base3d_frag, sizeof(a_base3d_frag), a_base3d_frag_msl, a_base3d_frag_msl_entry}, 1, 0, 0, 0);

	if (!device->vg_vert || !device->vg_frag || !device->geom_vert || !device->geom_frag) {
		// Only CPU-side shader handles were created; no command is in flight.
		device->retirement_approved = managed;
		vgpu_destroy_device(device);
		return nullptr;
	}

	device->empty_texture = create_empty_texture(device);
	if (!device->empty_texture) {
		if (device->managed && vgpu_device_fault(device) != vgpu_fault::none)
			return device;
		// A managed pre-submit failure returned null only after proving idle.
		device->retirement_approved = managed;
		vgpu_destroy_device(device);
		return nullptr;
	}
	return device;
}

void vgpu_destroy_device(vgpu_device_t* device)
{
	if (!device || !vgpu_device_cleanup_allowed(device))
		return;
	if (device->gpu_device) {
		if (device->retirement_approved) {
			if (device->retired_color_tiles) device->retired_color_tiles->reclaim_idle(device->gpu_device);
		} else if (device->retired_color_tiles) device->retired_color_tiles->detach(device->gpu_device);
		else SDL_WaitForGPUIdle(device->gpu_device);
	}
	if (device->bootstrap_transfer)
		SDL_ReleaseGPUTransferBuffer(device->gpu_device, device->bootstrap_transfer);
	for (auto& entry : device->uploads)
		release_upload(*entry.second);
	if (device->image_transfer)
		SDL_ReleaseGPUTransferBuffer(device->gpu_device, device->image_transfer);
	if (device->empty_texture) {
		destroy_texture(device->empty_texture);
		device->empty_texture = nullptr;
	}
	if (device->gpu_device) {
		if (device->vg_vert)
			SDL_ReleaseGPUShader(device->gpu_device, device->vg_vert);
		if (device->vg_frag)
			SDL_ReleaseGPUShader(device->gpu_device, device->vg_frag);
		if (device->geom_vert)
			SDL_ReleaseGPUShader(device->gpu_device, device->geom_vert);
		if (device->geom_frag)
			SDL_ReleaseGPUShader(device->gpu_device, device->geom_frag);
	}
	delete device;
}

bool vgpu_device_retirement_approved(const vgpu_device_t* device)
{
	return device && device->retirement_approved;
}

vgpu_fault vgpu_device_fault(const vgpu_device_t* device)
{
	if (!device || device->stopped == gpu_stop::none)
		return vgpu_fault::none;
	return device->stopped == gpu_stop::wait_failed
		? vgpu_fault::wait_failed : vgpu_fault::ambiguous;
}

bool vgpu_device_accepts_work(const vgpu_device_t* device)
{
	return device && device->gpu_device && !device->retirement_approved &&
		(!device->managed || vgpu_device_fault(device) == vgpu_fault::none);
}

bool vgpu_device_cleanup_allowed(const vgpu_device_t* device)
{
	if (!device || !device->managed)
		return true;
	const auto fault = vgpu_device_fault(device);
	return fault == vgpu_fault::none ||
		(fault == vgpu_fault::wait_failed && device->retirement_approved);
}

bool vgpu_prepare_device_retirement(vgpu_device_t* device)
{
	if (!device || !device->managed || vgpu_device_fault(device) == vgpu_fault::ambiguous)
		return false;
	if (device->retirement_approved)
		return true;
	for (auto* ctx = device->managed_contexts; ctx; ctx = ctx->next_managed) {
		if (ctx->current_cmd || ctx->pass || ctx->swapchain_acquired) {
			stop_gpu(device, gpu_stop::ambiguous, nullptr);
			return false;
		}
	}
	if (!SDL_WaitForGPUIdle(device->gpu_device)) {
		stop_gpu(device, gpu_stop::wait_failed, "GPU retirement wait failed");
		return false;
	}
	device->retirement_approved = true;
	// Return all of the contexts' borrowed submission fences before the
	// owner destroys retained targets and the resources referenced by them.
	for (auto* ctx = device->managed_contexts; ctx; ctx = ctx->next_managed) {
		for (auto& flight : ctx->staging_flights) {
			if (flight.fence) SDL_ReleaseGPUFence(device->gpu_device, flight.fence);
			flight.fence = nullptr;
		}
		ctx->last_frame_fence = nullptr;
	}
	return true;
}

vgpu_uploaded_texture::vgpu_uploaded_texture(std::shared_ptr<vgpu_uploaded_texture_state> state) noexcept
	: state_(std::move(state))
{
}

vgpu_uploaded_texture& vgpu_uploaded_texture::operator=(vgpu_uploaded_texture&& other) noexcept
{
	if (this != &other) {
		reset();
		state_ = std::move(other.state_);
	}
	return *this;
}

vgpu_uploaded_texture::~vgpu_uploaded_texture()
{
	reset();
}

SDL_GPUTexture* vgpu_uploaded_texture::get(vgpu_ctx_t* ctx) const noexcept
{
	if (!state_ || !state_->owner || !ctx || ctx->device != state_->owner ||
		!vgpu_device_accepts_work(state_->owner))
		return nullptr;
	return state_->texture;
}

void vgpu_uploaded_texture::reset() noexcept
{
	auto state = std::move(state_);
	if (!state || !state->owner || !vgpu_device_cleanup_allowed(state->owner))
		return;
	auto* owner = state->owner;
	release_upload(*state);
	owner->uploads.erase(state.get());
}

std::expected<vgpu_uploaded_texture, vgpu_upload_error> vgpu_upload_rgba8(
	vgpu_ctx_t* ctx, uint32_t width, uint32_t height, std::span<const uint8_t> rgba)
{
	using error = vgpu_upload_error;
	if (!vgpu_context_managed(ctx))
		return std::unexpected(error::unsupported);
	auto* owner = ctx->device;
	if (!vgpu_device_accepts_work(owner))
		return std::unexpected(error::stopped);
	if (width == 0 || height == 0 || width > vgpu_upload_max_dimension ||
		height > vgpu_upload_max_dimension || rgba.size() != size_t{width} * height * 4)
		return std::unexpected(error::invalid);
	for (auto* current = owner->managed_contexts; current; current = current->next_managed) {
		if (current->current_cmd || current->pass || current->swapchain_acquired)
			return std::unexpected(error::busy);
	}
	const bool grow_staging = rgba.size() > owner->image_transfer_capacity;
	if (grow_staging && owner->image_transfer_growth_failed)
		return std::unexpected(error::staging_unavailable);
	auto* gpu = owner->gpu_device;
	const char* driver = SDL_GetGPUDeviceDriver(gpu);
	constexpr auto format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
	if (!driver || std::strcmp(driver, "vulkan") != 0 ||
		!SDL_GPUTextureSupportsFormat(gpu, format, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER))
		return std::unexpected(error::unsupported);

	std::shared_ptr<vgpu_uploaded_texture_state> state;
	try {
		state = std::make_shared<vgpu_uploaded_texture_state>();
		state->owner = owner;
		owner->uploads.emplace(state.get(), state);
	} catch (const std::bad_alloc&) {
		SDL_OutOfMemory();
		return std::unexpected(error::retryable);
	}
	// This local token is never exposed on error. Its destructor releases
	// retryable failures but leaves sealed resources with the device.
	vgpu_uploaded_texture texture(state);

	if (grow_staging) {
		// Vulkan allocates dedicated backing per transfer buffer and may not
		// reclaim empty blocks until a present. Grow geometrically, and only
		// reuse this private slot when the preceding upload did not seal us.
		SDL_GPUTransferBufferCreateInfo transfer_info = {};
		transfer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
		transfer_info.size = std::bit_ceil((std::max)(Uint32{4096}, static_cast<Uint32>(rgba.size())));
		auto* next = SDL_CreateGPUTransferBuffer(gpu, &transfer_info);
		if (!next) {
			// On both approved test SDKs Vulkan may retain a backing block
			// when its internal persistent map fails. Bound failed growth
			// as well as successful growth, without sealing normal rendering.
			owner->image_transfer_growth_failed = true;
			return std::unexpected(error::staging_unavailable);
		}
		auto* old = std::exchange(owner->image_transfer, next);
		owner->image_transfer_capacity = transfer_info.size;
		if (old)
			SDL_ReleaseGPUTransferBuffer(gpu, old);
	}
	auto* transfer = owner->image_transfer;
	auto* pixels = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(gpu, transfer, false));
	if (!pixels)
		return std::unexpected(error::retryable);
	for (size_t i = 0; i < rgba.size(); i += 4) {
		const unsigned alpha = rgba[i + 3];
		pixels[i] = static_cast<uint8_t>((rgba[i] * alpha + 127) / 255);
		pixels[i + 1] = static_cast<uint8_t>((rgba[i + 1] * alpha + 127) / 255);
		pixels[i + 2] = static_cast<uint8_t>((rgba[i + 2] * alpha + 127) / 255);
		pixels[i + 3] = rgba[i + 3];
	}
	SDL_UnmapGPUTransferBuffer(gpu, transfer);

	const auto ambiguous = [owner](const char* operation) {
		stop_gpu(owner, gpu_stop::ambiguous, operation);
		return std::unexpected(error::stopped);
	};
	SDL_GPUTextureCreateInfo info = {};
	info.type = SDL_GPU_TEXTURETYPE_2D;
	info.format = format;
	info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
	info.width = width;
	info.height = height;
	info.layer_count_or_depth = 1;
	info.num_levels = 1;
	info.sample_count = SDL_GPU_SAMPLECOUNT_1;
	state->texture = SDL_CreateGPUTexture(gpu, &info);
	if (!state->texture)
		return ambiguous("GPU image texture creation could not be confirmed");
	auto* cmd = SDL_AcquireGPUCommandBuffer(gpu);
	if (!cmd)
		return ambiguous("GPU image upload command acquisition failed");
	auto* copy = SDL_BeginGPUCopyPass(cmd);
	if (!copy) {
		if (!SDL_CancelGPUCommandBuffer(cmd))
			return ambiguous("GPU image upload cancellation failed");
		return std::unexpected(error::retryable);
	}
	SDL_GPUTextureTransferInfo src = {};
	src.transfer_buffer = transfer;
	src.pixels_per_row = width;
	src.rows_per_layer = height;
	SDL_GPUTextureRegion dst = {};
	dst.texture = state->texture;
	dst.w = width;
	dst.h = height;
	dst.d = 1;
	SDL_UploadToGPUTexture(copy, &src, &dst, false);
	SDL_EndGPUCopyPass(copy);

	state->fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
	if (!state->fence)
		return ambiguous("GPU image upload submission failed");
	if (!SDL_WaitForGPUFences(gpu, true, &state->fence, 1)) {
		stop_gpu(owner, gpu_stop::wait_failed, "GPU image upload wait failed");
		return std::unexpected(error::stopped);
	}
	release_upload_fence(*state);
	return texture;
}

vgpu_ctx_t* vgpu_create_context(vgpu_device_t* device,
	SDL_GPUTextureFormat color_format,
	SDL_GPUTextureFormat depth_format,
	SDL_GPUSampleCount samples)
{
	(void)depth_format;
	if (!vgpu_device_accepts_work(device))
		return nullptr;

	if (color_format == SDL_GPU_TEXTUREFORMAT_INVALID)
		color_format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;

	auto* ctx = new vgpu_ctx_t();
	ctx->device = device;
	ctx->color_format = color_format;

	ctx->samples = SDL_GPU_SAMPLECOUNT_1;
	if (samples > SDL_GPU_SAMPLECOUNT_1) {
		static constexpr SDL_GPUSampleCount candidates[] = {
			SDL_GPU_SAMPLECOUNT_8,
			SDL_GPU_SAMPLECOUNT_4,
			SDL_GPU_SAMPLECOUNT_2,
		};
		for (SDL_GPUSampleCount candidate : candidates) {
			if (candidate <= samples &&
				SDL_GPUTextureSupportsSampleCount(device->gpu_device, color_format, candidate)) {
				ctx->samples = candidate;
				break;
			}
		}
	}

	create_vg_pipelines(ctx);
	for (SDL_GPUGraphicsPipeline* pipeline : ctx->vg_pipelines) {
		if (!pipeline) {
			vgpu_destroy_context(ctx);
			return nullptr;
		}
	}
	// Preserve the legacy optional effect path; checked draws distinguish an
	// unsupported format from a failure creating resources on a capable device.
	ctx->fx_capable = detect_fx_capability(ctx);
	ctx->fx_supported = ctx->fx_capable && ensure_fx_resources(ctx, true) &&
		get_fx_present_pipeline(ctx, ctx->color_format, ctx->samples, false);
	ctx->textures[0] = device->empty_texture;
	if (device->managed) {
		ctx->next_managed = device->managed_contexts;
		device->managed_contexts = ctx;
	}
	return ctx;
}

void vgpu_destroy_context(vgpu_ctx_t* ctx)
{
	if (!ctx || !vgpu_context_cleanup_allowed(ctx))
		return;

	SDL_GPUDevice* device = ctx->device ? ctx->device->gpu_device : nullptr;
	if (ctx->device && ctx->device->managed) {
		auto** link = &ctx->device->managed_contexts;
		while (*link && *link != ctx)
			link = &(*link)->next_managed;
		if (*link)
			*link = ctx->next_managed;
	}

	if (ctx->pass) {
		SDL_EndGPURenderPass(ctx->pass);
		ctx->pass = nullptr;
	}
	if (ctx->current_cmd && device) {
		if (ctx->swapchain_acquired)
			SDL_SubmitGPUCommandBuffer(ctx->current_cmd);
		else
			SDL_CancelGPUCommandBuffer(ctx->current_cmd);
		ctx->current_cmd = nullptr;
	}
	ctx->swapchain_acquired = false;
	if (device) ctx->color_tiles.close(device, ctx->device->retired_color_tiles, true,
		ctx->device->retirement_approved);
	ctx->scoped_atlases.clear(destroy_texture);

	for (SDL_GPUGraphicsPipeline* pipeline : ctx->vg_pipelines) {
		if (pipeline && device)
			SDL_ReleaseGPUGraphicsPipeline(device, pipeline);
	}
	// last_frame_fence 只是最近一次提交的借用指针，所有权在对应的 flight 上。
	for (vgpu_ctx_t::staging_flight_t& flight : ctx->staging_flights) {
		if (flight.fence && device)
			SDL_ReleaseGPUFence(device, flight.fence);
		// 还在飞行中的特效纹理：归还到 in_use，由 destroy_fx_resources() 统一销毁。
		for (fx_set_t* set : flight.fx_sets)
			ctx->fx_in_use.push_back(set);
		flight.fx_sets.clear();
	}
	ctx->staging_flights.clear();
	ctx->last_frame_fence = nullptr;
	for (vgpu_ctx_t::staging_slot_t& slot : ctx->staging) {
		if (slot.buffer && device)
			SDL_ReleaseGPUTransferBuffer(device, slot.buffer);
	}
	ctx->staging.clear();
	ctx->staging_frame.clear();
	for (auto& [key, set] : ctx->alt_vg_pipelines) {
		for (SDL_GPUGraphicsPipeline* pipeline : set.pipelines) {
			if (pipeline && device)
				SDL_ReleaseGPUGraphicsPipeline(device, pipeline);
		}
	}
	ctx->alt_vg_pipelines.clear();
	for (auto& [key, pipeline] : ctx->geom_pipelines) {
		if (pipeline.pipeline && device)
			SDL_ReleaseGPUGraphicsPipeline(device, pipeline.pipeline);
	}

	// 特效资源：纹理池 + 三条管线 + 采样器。
	destroy_fx_resources(ctx);

	vgpu_texture_t* empty_texture = ctx->device ? ctx->device->empty_texture : nullptr;
	for (auto& [id, texture] : ctx->textures) {
		if (texture && texture != empty_texture)
			destroy_texture(texture);
	}
	for (vgpu_texture_t* texture : ctx->pending_destroy) {
		if (texture && texture != empty_texture)
			destroy_texture(texture);
	}

	ctx->vbo.release(device);
	ctx->ibo.release(device);
	delete ctx;
}

// SDL_GPUSampleCount is an ordinal enum (1->0, 2->1, 4->2, 8->3): a raw
// sample count must be mapped, not cast, or the value is out of range and
// SDL silently degrades the texture.
SDL_GPUSampleCount to_sdl_sample_count(int count)
{
	switch (count)
	{
	case 1:
		return SDL_GPU_SAMPLECOUNT_1;
	case 2:
		return SDL_GPU_SAMPLECOUNT_2;
	case 4:
		return SDL_GPU_SAMPLECOUNT_4;
	case 8:
		return SDL_GPU_SAMPLECOUNT_8;
	default:
		return SDL_GPU_SAMPLECOUNT_1;
	}
}

vg_fbo_t vgpu_create_fbo(vgpu_ctx_t* ctx, int width, int height,
	SDL_Window* window, int depth, SDL_GPUTextureFormat color_format,
	int sample_count)
{
	if (!vgpu_context_accepts_work(ctx))
		return {};
	vg_fbo_t fbo = {};
	fbo.ctx = ctx;
	fbo.window = window;
	fbo.width = static_cast<uint32_t>((std::max)(width, 1));
	fbo.height = static_cast<uint32_t>((std::max)(height, 1));
	fbo.display_size = { static_cast<int>(fbo.width), static_cast<int>(fbo.height) };
	fbo.upsize = true;
	// Window FBOs render into the swapchain, which was created with the
	// context's color format; only offscreen FBOs honor the overrides.
	fbo.color_format = (ctx && color_format != SDL_GPU_TEXTUREFORMAT_INVALID &&
		!window) ? color_format : ctx->color_format;
	// Effective MSAA count: explicit override (1 disables MSAA) or the
	// context's count.  Window FBOs always follow the context.
	fbo.samples = (ctx && (sample_count == 1 || sample_count == 2 ||
		sample_count == 4 || sample_count == 8) && !window)
		? to_sdl_sample_count(sample_count)
		: ctx->samples;

	if (!ctx || !ctx->device)
		return fbo;

	if (!window) {
		fbo.color_tex = create_texture(ctx->device,
			static_cast<int>(fbo.width), static_cast<int>(fbo.height),
			fbo.color_format,
			SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
		if (fbo.color_tex && fbo.color_tex->texture)
			SDL_SetGPUTextureName(ctx->device->gpu_device, fbo.color_tex->texture,
				"fbo_color_offscreen");
	}
	if (fbo.samples != SDL_GPU_SAMPLECOUNT_1) {
		fbo.color_msaa_tex = create_texture(ctx->device,
			static_cast<int>(fbo.width), static_cast<int>(fbo.height),
			fbo.color_format, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, fbo.samples);
		if (fbo.color_msaa_tex && fbo.color_msaa_tex->texture)
			SDL_SetGPUTextureName(ctx->device->gpu_device, fbo.color_msaa_tex->texture,
				"fbo_color_msaa");
	}
	// Optional depth attachment for the host's own 3D passes.  Only offscreen
	// FBOs carry one (swapchains come with their own depth handling); the MSAA
	// sample count must match the color target.  Failure leaves the FBO
	// without depth -- callers that require it check vgpu_fbo_depth_texture().
	if (!window && depth) {
		const SDL_GPUTextureFormat kDepthFormat = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
		if (fbo.samples == SDL_GPU_SAMPLECOUNT_1 ||
			SDL_GPUTextureSupportsSampleCount(ctx->device->gpu_device,
				kDepthFormat, fbo.samples)) {
			fbo.depth_tex = create_texture(ctx->device,
				static_cast<int>(fbo.width), static_cast<int>(fbo.height),
				kDepthFormat, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET,
				fbo.samples);
			if (fbo.depth_tex && fbo.depth_tex->texture)
				SDL_SetGPUTextureName(ctx->device->gpu_device,
					fbo.depth_tex->texture, "fbo_depth_offscreen");
		}
	}
	if (fbo.depth_tex)
		fbo.depth_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
	return fbo;
}

SDL_GPUTexture* vgpu_fbo_color_texture(vg_fbo_t* fbo)
{
	if (!fbo) return nullptr;
	if (fbo->swapchain) return fbo->swapchain;
	if (fbo->color_tex) return fbo->color_tex->texture;
	return nullptr;
}

static bool offscreen_bound(const vg_fbo_t* fbo)
{
	if (!fbo || fbo->window || fbo->swapchain || !fbo->width || !fbo->height ||
		!fbo->ctx || !fbo->ctx->device || fbo->ctx->current_cmd || fbo->ctx->pass)
		return false;
	const auto* device = fbo->ctx->device->gpu_device;
	const auto matches = [fbo, device](const vgpu_texture_t* tex, SDL_GPUTextureFormat format,
		SDL_GPUTextureUsageFlags usage, SDL_GPUSampleCount samples) {
		return device && tex && tex->texture && tex->owns_texture && tex->device == device &&
			tex->format == format && (tex->usage & usage) && tex->samples == samples &&
			tex->width > 0 && static_cast<uint32_t>(tex->width) == fbo->width &&
			tex->height > 0 && static_cast<uint32_t>(tex->height) == fbo->height;
	};
	const auto format = fbo->color_format == SDL_GPU_TEXTUREFORMAT_INVALID
		? fbo->ctx->color_format : fbo->color_format;
	return matches(fbo->color_tex, format, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, SDL_GPU_SAMPLECOUNT_1) &&
		(fbo->samples == SDL_GPU_SAMPLECOUNT_1 ? !fbo->color_msaa_tex :
			matches(fbo->color_msaa_tex, format, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, fbo->samples)) &&
		(!fbo->depth_tex || matches(fbo->depth_tex, fbo->depth_format,
			SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET, fbo->samples));
}

namespace {
struct retained_offscreen_fbo {
	explicit retained_offscreen_fbo(const vg_fbo_t* fbo)
	{
		if (!offscreen_bound(fbo))
			return;
		value = *fbo;
		for (auto* tex : {value.color_tex, value.color_msaa_tex, value.depth_tex})
			if (tex) ++tex->references;
	}
	~retained_offscreen_fbo() { vgpu_destroy_fbo(&value); }
	retained_offscreen_fbo(const retained_offscreen_fbo&) = delete;
	retained_offscreen_fbo& operator=(const retained_offscreen_fbo&) = delete;
	vg_fbo_t* get() { return value.ctx ? &value : nullptr; }

private:
	vg_fbo_t value = {};
};
}

bool vgpu_colr_target_eligible(vg_fbo_t* fbo, bool srgb_byte_blend)
{
	// Only the baseline set is eagerly initialized. Alternates may still
	// submit O1, but are not a guaranteed OVER pipeline for vector admission.
	constexpr int over = static_cast<int>(vg_operator_t::VG_OPERATOR_OVER);
	return srgb_byte_blend && offscreen_bound(fbo) &&
		fbo->color_tex->format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM &&
		fbo->color_tex->format == fbo->ctx->color_format && fbo->samples == fbo->ctx->samples &&
		fbo->ctx->vg_pipelines[over];
}

static bool vgpu_render_frame_impl(vgpu_ctx_t*, ovg_draw_data_t*, size_t,
	bool scoped, bool fail_upload, rvg_t* atlas_canvas = nullptr, ovg_text_gradient_frame_metrics* metrics = nullptr,
	ovg_text_atlas_draw_counts* masks = nullptr, bool require_pass = false,
	vgpu_frame_result* receipt = nullptr, bool allow_clear_only = false);

static bool submit_offscreen_frame(ovg_draw_data_t& data, bool fail_upload, rvg_t* atlas_canvas = nullptr,
	ovg_text_gradient_frame_metrics* metrics = nullptr, ovg_text_atlas_draw_counts* masks = nullptr,
	const ovg_text_atlas_test_options* atlas_options = nullptr)
{
	if (!data.fbo) return false;
	auto* ctx = data.fbo->ctx;
	if (ctx->current_cmd || ctx->pass) return false;
	if (atlas_canvas) ctx->scoped_atlases.begin_frame(ctx->device->gpu_device, atlas_options, destroy_texture);
	const bool submitted = vgpu_render_frame_impl(ctx, &data, 1, true, fail_upload, atlas_canvas, metrics, masks);
	if (atlas_canvas) ctx->scoped_atlases.finish_frame();
	return submitted;
}

void vgpu_colr_render_sdl3(rvg_t* rvg, vg_fbo_t* fbo, bool srgb_byte_blend,
	void (*draw)(void*, rvg_t*), void* user, const ovg_colr_sdl3_observer* observer)
{
	if (!rvg || !draw)
		return;
	if (fbo && fbo->ctx && !vgpu_context_accepts_work(fbo->ctx))
		return;

	retained_offscreen_fbo retained(fbo);
	auto* target = retained.get();
	struct callbacks {
		void (*draw)(void*, rvg_t*);
		void* user;
		ovg_colr_sdl3_observer observer;
	} cb{draw, user, observer ? *observer : ovg_colr_sdl3_observer{}};
	ovg_colr_encode_frame(rvg, target, vgpu_colr_target_eligible(target, srgb_byte_blend),
		[](void* opaque, rvg_t* canvas) {
			auto& cb = *static_cast<callbacks*>(opaque);
			cb.draw(cb.user, canvas);
		},
		[](void* opaque, ovg_draw_data_t& data) {
			auto& cb = *static_cast<callbacks*>(opaque);
			if (cb.observer.inspect) {
				cb.observer.inspect(cb.user, data);
				return false;
			}
			return submit_offscreen_frame(data,
				cb.observer.options && cb.observer.options->fail_atlas_upload);
		}, &cb, cb.observer.options);
}

static bool render_text_gradient(rvg_t* rvg, vg_fbo_t* fbo, bool srgb_byte_blend,
	void (*draw)(void*, rvg_t*), void* user, bool enable_colr, ovg_text_gradient_frame_metrics* metrics,
	ovg_text_atlas_draw_counts* masks = nullptr, const ovg_text_atlas_test_options* atlas_options = nullptr)
{
	if (!rvg || !draw) return false;
	if (fbo && fbo->ctx && fbo->ctx->device && reject_render(fbo->ctx->device))
		return false;

	retained_offscreen_fbo retained(fbo);
	auto* target = retained.get();
	if (!target || target->cmd) return false;

	auto* ctx = target->ctx;
	// Check the pipeline selected by draw_vg(), including for valid alternate targets.
	constexpr int over = static_cast<int>(vg_operator_t::VG_OPERATOR_OVER);
	if (!get_vg_pipeline(ctx, target, over)) return false;

	const char* driver = SDL_GetGPUDeviceDriver(ctx->device->gpu_device);
	const bool eligible = srgb_byte_blend && driver && std::strcmp(driver, "vulkan") == 0 &&
		target->samples == SDL_GPU_SAMPLECOUNT_1 &&
		target->color_tex->format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
	const bool colr_eligible = enable_colr && vgpu_colr_target_eligible(target, srgb_byte_blend);
	using clock = std::chrono::steady_clock;
	using us = std::chrono::duration<double, std::micro>;
	struct callbacks {
		void (*draw)(void*, rvg_t*);
		void* user;
		rvg_t* canvas;
		ovg_text_gradient_frame_metrics* metrics;
		ovg_text_atlas_draw_counts* masks;
		const ovg_text_atlas_test_options* atlas_options;
		clock::time_point start;
	} cb{draw, user, rvg, metrics, masks, atlas_options, metrics ? clock::now() : clock::time_point{}};
	const auto encode = [](void* opaque, rvg_t* canvas) {
		auto& cb = *static_cast<callbacks*>(opaque);
		cb.draw(cb.user, canvas);
	};
	const auto submit = [](void* opaque, ovg_draw_data_t& data) {
		auto& cb = *static_cast<callbacks*>(opaque);
		if (!cb.metrics) return submit_offscreen_frame(data, false, cb.canvas, nullptr, cb.masks, cb.atlas_options);
		const auto begin = clock::now();
		cb.metrics->encode_us = us(begin - cb.start).count();
		const bool ok = submit_offscreen_frame(data, false, cb.canvas, cb.metrics);
		cb.metrics->submit_host_us = us(clock::now() - begin).count();
		return ok;
	};
	if (metrics) // Measured route deliberately never enables O2.
		return ovg_encode_text_gradient_frame_measured(rvg, target, eligible, encode, submit, &cb, *metrics);
	return ovg_encode_text_gradient_frame(rvg, target, eligible, colr_eligible, encode, submit, &cb);
}

bool vgpu_text_gradient_render_sdl3(rvg_t* rvg, vg_fbo_t* fbo, bool srgb_byte_blend,
	void (*draw)(void*, rvg_t*), void* user, bool enable_colr, ovg_text_atlas_draw_counts* masks,
	const ovg_text_atlas_test_options* atlas_options)
{
	if (masks) *masks = {};
	if (atlas_options && atlas_options->uploads) *atlas_options->uploads = {};
	return render_text_gradient(rvg, fbo, srgb_byte_blend, draw, user, enable_colr, nullptr, masks, atlas_options);
}

bool vgpu_text_gradient_render_sdl3_measured(rvg_t* rvg, vg_fbo_t* fbo, bool srgb_byte_blend,
	void (*draw)(void*, rvg_t*), void* user, ovg_text_gradient_frame_metrics& metrics)
{
	metrics = {};
	return render_text_gradient(rvg, fbo, srgb_byte_blend, draw, user, false, &metrics);
}

SDL_GPUTexture* vgpu_fbo_depth_texture(vg_fbo_t* fbo)
{
	if (!fbo || !fbo->depth_tex) return nullptr;
	return fbo->depth_tex->texture;
}

SDL_GPUTextureFormat vgpu_fbo_color_format(vg_fbo_t* fbo)
{
	if (!fbo)
		return SDL_GPU_TEXTUREFORMAT_INVALID;
	if (fbo->color_format != SDL_GPU_TEXTUREFORMAT_INVALID)
		return fbo->color_format;
	return fbo->ctx ? fbo->ctx->color_format : SDL_GPU_TEXTUREFORMAT_INVALID;
}

SDL_GPUSampleCount vgpu_fbo_samples(vg_fbo_t* fbo)
{
	// vgpu_create_fbo/acquire_swapchain always store the effective count.
	return fbo ? fbo->samples : SDL_GPU_SAMPLECOUNT_1;
}

int vgpu_supports_color_format(vgpu_ctx_t* ctx, SDL_GPUTextureFormat format,
	SDL_GPUSampleCount samples)
{
	if (!vgpu_context_accepts_work(ctx) ||
		format == SDL_GPU_TEXTUREFORMAT_INVALID)
		return 0;
	if (!SDL_GPUTextureSupportsFormat(ctx->device->gpu_device, format,
		SDL_GPU_TEXTURETYPE_2D,
		SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET))
		return 0;
	if (samples != SDL_GPU_SAMPLECOUNT_1 &&
		!SDL_GPUTextureSupportsSampleCount(ctx->device->gpu_device, format,
			samples))
		return 0;
	return 1;
}

int vgpu_effects_supported(vgpu_ctx_t* ctx)
{
	return (ctx && ctx->fx_supported) ? 1 : 0;
}

SDL_GPUCommandBuffer* vgpu_current_command_buffer(vgpu_ctx_t* ctx)
{
	if (ctx && ctx->device && reject_render(ctx->device))
		return nullptr;
	return ctx ? ctx->current_cmd : nullptr;
}

SDL_GPUTextureFormat vgpu_color_format(vgpu_ctx_t* ctx)
{
	return ctx ? ctx->color_format : SDL_GPU_TEXTUREFORMAT_INVALID;
}

SDL_GPUDevice* vgpu_context_device(vgpu_ctx_t* ctx)
{
	return (ctx && ctx->device) ? ctx->device->gpu_device : nullptr;
}

bool vgpu_context_accepts_work(const vgpu_ctx_t* ctx)
{
	return ctx && vgpu_device_accepts_work(ctx->device);
}

bool vgpu_context_cleanup_allowed(const vgpu_ctx_t* ctx)
{
	return !ctx || vgpu_device_cleanup_allowed(ctx->device);
}

bool vgpu_context_managed(const vgpu_ctx_t* ctx)
{
	return ctx && ctx->device->managed;
}

bool vgpu_seal_context(vgpu_ctx_t* ctx, vgpu_fault fault, const char* operation)
{
	if (!ctx || !ctx->device->managed || fault == vgpu_fault::none)
		return false;
	stop_gpu(ctx->device, fault == vgpu_fault::wait_failed &&
		!ctx->current_cmd && !ctx->pass && !ctx->swapchain_acquired
		? gpu_stop::wait_failed : gpu_stop::ambiguous, operation);
	return true;
}

bool vgpu_has_frame_fence(const vgpu_ctx_t* ctx)
{
	return vgpu_context_accepts_work(ctx) && ctx->last_frame_fence != nullptr;
}

SDL_GPUFence* vgpu_take_frame_fence(vgpu_ctx_t* ctx)
{
	if (!vgpu_has_frame_fence(ctx))
		return nullptr;
	SDL_GPUFence* fence = ctx->last_frame_fence;
	// 所有权转交给调用方（resize 退休队列）：对应 flight 保留槽位，之后由
	// 任意一次更晚提交的完成来证明它们可以归还。
	for (vgpu_ctx_t::staging_flight_t& flight : ctx->staging_flights) {
		if (flight.fence == fence) {
			flight.fence = nullptr;
			break;
		}
	}
	ctx->last_frame_fence = nullptr;
	return fence;
}

SDL_GPUSampleCount vgpu_context_samples(vgpu_ctx_t* ctx)
{
	return ctx ? ctx->samples : SDL_GPU_SAMPLECOUNT_1;
}

void vgpu_destroy_fbo(vg_fbo_t* fbo)
{
	if (!fbo)
		return;
	if (fbo->color_tex) {
		destroy_texture(fbo->color_tex);
		fbo->color_tex = nullptr;
	}
	if (fbo->color_msaa_tex) {
		destroy_texture(fbo->color_msaa_tex);
		fbo->color_msaa_tex = nullptr;
	}
	if (fbo->depth_tex) {
		destroy_texture(fbo->depth_tex);
		fbo->depth_tex = nullptr;
	}
	fbo->depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
	fbo->swapchain = nullptr;
	fbo->cmd = nullptr;
}

static bool texture_init_native(vgpu_ctx_t* ctx, ovg_texture_t* tex,
	SDL_GPUTexture* texture, int width, int height, SDL_GPUTextureFormat format, bool nearest) try
{
	if (!vgpu_context_accepts_work(ctx) || !tex || !texture || width <= 0 || height <= 0 ||
		format == SDL_GPU_TEXTUREFORMAT_INVALID)
		return false;
	if (tex->image.id != 0)
		return false;

	auto native = std::make_unique<vgpu_texture_t>();
	native->texture = texture;
	native->device = ctx->device->gpu_device;
	native->format = format;
	native->width = width;
	native->height = height;
	native->owns_texture = false;
	uint32_t id = ctx->next_image_id++;
	if (id == 0)
		id = ctx->next_image_id++;
	native->id = id;
	const auto [entry, inserted] = ctx->textures.try_emplace(id, nullptr);
	if (!inserted)
		return false;
	if (nearest) {
		// The context (and all of its bindings) is destroyed before the
		// device's empty texture, whose sampler is already nearest + clamp.
		native->sampler = ctx->device->empty_texture->sampler;
		native->owns_sampler = false;
	}
	else native->sampler = create_sampler_linear(ctx->device->gpu_device);
	if (!native->sampler) {
		ctx->textures.erase(entry);
		return false;
	}
	entry->second = native.release();

	tex->image.id = id;
	tex->image.width = width;
	tex->image.height = height;
	tex->image.valid = false;
	tex->image.copy_status = false;
	return true;
}
catch (const std::bad_alloc&)
{
	return false;
}

bool vgpu_texture_init_native(vgpu_ctx_t* ctx, ovg_texture_t* tex,
	SDL_GPUTexture* texture, int width, int height, SDL_GPUTextureFormat format)
{
	return texture_init_native(ctx, tex, texture, width, height, format, false);
}

bool vgpu_texture_init_native_nearest(vgpu_ctx_t* ctx, ovg_texture_t* tex,
	SDL_GPUTexture* texture, int width, int height, SDL_GPUTextureFormat format)
{
	return texture_init_native(ctx, tex, texture, width, height, format, true);
}

bool vgpu_texture_update_native(vgpu_ctx_t* ctx, ovg_texture_t* tex,
	SDL_GPUTexture* texture, int width, int height, SDL_GPUTextureFormat format)
{
	if (!vgpu_context_accepts_work(ctx) || !tex || tex->image.id == 0 || !texture || width <= 0 || height <= 0 ||
		format == SDL_GPU_TEXTUREFORMAT_INVALID)
		return false;
	auto it = ctx->textures.find(tex->image.id);
	if (it == ctx->textures.end() || !it->second || it->second->owns_texture)
		return false;

	vgpu_texture_t* native = it->second;
	native->texture = texture;
	native->format = format;
	native->width = width;
	native->height = height;
	tex->image.width = width;
	tex->image.height = height;
	tex->image.valid = false;
	return true;
}

void vgpu_blit_texture(vgpu_ctx_t* ctx, SDL_GPUTexture* dst, int dst_w,
	int dst_h, SDL_GPUTexture* src, int src_w, int src_h) try
{
	if (!ctx || !ctx->device || !ctx->device->gpu_device ||
		!dst || !src || dst_w <= 0 || dst_h <= 0 || src_w <= 0 || src_h <= 0)
		return;
	if (reject_render(ctx->device))
		return;

	SDL_GPUBlitInfo blit = {};
	blit.source.texture = src;
	blit.source.w = static_cast<Uint32>(src_w);
	blit.source.h = static_cast<Uint32>(src_h);
	blit.destination.texture = dst;
	blit.destination.w = static_cast<Uint32>(dst_w);
	blit.destination.h = static_cast<Uint32>(dst_h);
	blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
	blit.filter = SDL_GPU_FILTER_LINEAR;
	SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(
		ctx->device->gpu_device);
	if (!cmd)
		return;
	SDL_BlitGPUTexture(cmd, &blit);
	// BlitGPUTexture 只编码：此处提交。fence 供后续 retire 队列使用。
	submit_with_fence(ctx, cmd);
}
catch (const std::bad_alloc&)
{
	if (!ctx->device->managed) throw;
	SDL_SetError("out of memory while encoding or submitting a GPU blit");
	stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU blit interrupted");
}

void vgpu_texture_fini_native(vgpu_ctx_t* ctx, ovg_texture_t* tex) noexcept
{
	if (!ctx || !tex || tex->image.id == 0)
		return;
	auto it = ctx->textures.find(tex->image.id);
	if (it != ctx->textures.end() && it->second && !it->second->owns_texture &&
		vgpu_context_cleanup_allowed(ctx))
	{
		vgpu_texture_t* native = it->second;
		ctx->textures.erase(it);
		// CPU bindings are gone. SDL tracks encoded sampler references and
		// defers freeing the sampler itself until those references retire.
		destroy_texture(native);
	}
	// A stopped device retains its wrapper in the map until authorized teardown.
	tex->image.id = 0;
	tex->image.width = 0;
	tex->image.height = 0;
	tex->image.valid = false;
}

void vgpu_reset_fbo(vg_fbo_t* fbo, int width, int height)
{
	if (!fbo || !vgpu_context_accepts_work(fbo->ctx))
		return;

	vgpu_ctx_t* ctx = fbo->ctx;
	SDL_Window* window = fbo->window;
	// A pre-existing depth_format marks an FBO that wants its depth attachment
	// recreated along with the color targets; color_format carries the explicit
	// color-format override through the reset.  The effective sample count is
	// preserved as-is (window FBOs are refreshed by acquire_swapchain).
	const SDL_GPUTextureFormat want_depth = fbo->depth_format;
	const SDL_GPUTextureFormat want_color =
		(fbo->color_format != SDL_GPU_TEXTUREFORMAT_INVALID) ? fbo->color_format
			: ctx->color_format;
	const SDL_GPUSampleCount want_samples = fbo->samples;
	vgpu_destroy_fbo(fbo);
	fbo->ctx = ctx;
	fbo->window = window;
	fbo->width = static_cast<uint32_t>((std::max)(width, 1));
	fbo->height = static_cast<uint32_t>((std::max)(height, 1));
	fbo->display_size = { static_cast<int>(fbo->width), static_cast<int>(fbo->height) };
	fbo->upsize = true;
	fbo->color_format = want_color;
	fbo->samples = want_samples;

	if (!window) {
		fbo->color_tex = create_texture(ctx->device,
			static_cast<int>(fbo->width), static_cast<int>(fbo->height),
			want_color,
			SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
	}
	if (fbo->samples != SDL_GPU_SAMPLECOUNT_1) {
		fbo->color_msaa_tex = create_texture(ctx->device,
			static_cast<int>(fbo->width), static_cast<int>(fbo->height),
			want_color, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, fbo->samples);
	}
	if (!window && want_depth != SDL_GPU_TEXTUREFORMAT_INVALID) {
		fbo->depth_tex = create_texture(ctx->device,
			static_cast<int>(fbo->width), static_cast<int>(fbo->height),
			want_depth, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET, fbo->samples);
		if (fbo->depth_tex)
			fbo->depth_format = want_depth;
	}
}

int vgpu_acquire_swapchain(vgpu_ctx_t* ctx, vg_fbo_t* fbo, int count, bool wait) try
{
	if (!ctx || !ctx->device || !ctx->device->gpu_device || !fbo || count < 1)
		return 0;
	if (reject_render(ctx->device))
		return 0;

	SDL_GPUDevice* device = ctx->device->gpu_device;
	if (ctx->current_cmd) {
		if (ctx->swapchain_acquired)
			submit_with_fence(ctx, ctx->current_cmd);
		else
			cancel_frame(ctx, ctx->current_cmd);
		ctx->current_cmd = nullptr;
		ctx->swapchain_acquired = false;
		if (reject_render(ctx->device))
			return 0;
	}

	SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device);
	if (!cmd) {
		if (ctx->device->managed)
			stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU window command acquisition failed");
		return 0;
	}

	int acquired = 0;
	for (int i = 0; i < count; ++i) {
		vg_fbo_t* current = fbo + i;
		if (!current->ctx)
			current->ctx = ctx;
		current->color_format = ctx->color_format;
		current->samples = ctx->samples;
		// 每次 acquire 都获取新的 swapchain，避免复用上一帧已提交的纹理。
		current->swapchain = nullptr;
		if (!ensure_swapchain(ctx, cmd, current, wait)) {
			current->swapchain = nullptr;
			if (reject_render(ctx->device)) {
				ctx->current_cmd = cmd;
				return 0;
			}
			continue;
		}
		++acquired;
	}

	if (acquired == 0) {
		cancel_frame(ctx, cmd);
		ctx->swapchain_acquired = false;
		return 0;
	}
	ctx->current_cmd = cmd;
	return acquired;
}
catch (const std::bad_alloc&)
{
	if (!ctx->device->managed) throw;
	SDL_SetError("out of memory while acquiring a GPU frame");
	stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU frame interrupted");
	return 0;
}

static bool vgpu_render_frame_impl(vgpu_ctx_t* ctx, ovg_draw_data_t* data, size_t count,
	bool scoped, bool fail_upload, rvg_t* atlas_canvas, ovg_text_gradient_frame_metrics* metrics,
	ovg_text_atlas_draw_counts* masks, bool require_pass, vgpu_frame_result* receipt, bool allow_clear_only)
{
	const bool checked = receipt != nullptr;
	if (!ctx || !ctx->device || !ctx->device->gpu_device)
		return false;
	if (reject_render(ctx->device))
		return false;

	const auto tiles = ctx->color_tiles.collect_result(ctx->device->gpu_device, ctx->device->retired_color_tiles);
	if (tiles == ovg_sdl3_color_tiles::collection::failed &&
		vgpu_seal_context(ctx, vgpu_fault::wait_failed, "GPU color tile retirement wait failed"))
		return false;
	staging_collect(ctx);

	if (count == 0 || !data) {
		if (ctx->current_cmd) {
			if (ctx->swapchain_acquired)
				submit_with_fence(ctx, ctx->current_cmd);
			else
				cancel_frame(ctx, ctx->current_cmd);
			ctx->current_cmd = nullptr;
			ctx->swapchain_acquired = false;
		}
		if (data) {
			for (size_t i = 0; i < count; ++i) {
				if (data[i].fbo)
					data[i].fbo->swapchain = nullptr;
			}
		}
		return false;
	}

	if (!ctx->current_cmd) {
		ctx->current_cmd = SDL_AcquireGPUCommandBuffer(ctx->device->gpu_device);
		if (!ctx->current_cmd) {
			if (checked)
				stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU frame command acquisition failed");
			return false;
		}
	}

	std::vector<ovg_draw_data_t*> items;
	items.reserve(count);
	for (size_t i = 0; i < count; ++i) {
		ovg_draw_data_t* item = data + i;
		if (!item->fbo)
			continue;
		if (item->fbo->window && !item->fbo->swapchain) {
			if (!ensure_swapchain(ctx, ctx->current_cmd, item->fbo, true)) {
				if (reject_render(ctx->device))
					return false;
				continue;
			}
		}
		if (!item->fbo->window && !item->fbo->color_tex)
			continue;
		items.push_back(item);
	}

	if (items.empty()) {
		if (ctx->swapchain_acquired)
			submit_with_fence(ctx, ctx->current_cmd);
		else
			cancel_frame(ctx, ctx->current_cmd);
		ctx->current_cmd = nullptr;
		ctx->swapchain_acquired = false;
		for (size_t i = 0; i < count; ++i) {
			if (data[i].fbo)
				data[i].fbo->swapchain = nullptr;
		}
		return false;
	}

	if (atlas_canvas) {
		// Validate required copies before mutating the legacy image or O1 tile caches.
		process_image_descs(ctx, ctx->current_cmd, items, scoped, fail_upload, atlas_canvas, metrics, true);
		if (reject_render(ctx->device))
			return false;
		ctx->scoped_atlases.sample_previous_fence(ctx->device->gpu_device, ctx->last_frame_fence);
		if (!ctx->scoped_atlases.ready(atlas_canvas, *data) || ctx->scoped_atlases.inject_cancel()) {
			const bool cancelled = SDL_CancelGPUCommandBuffer(ctx->current_cmd) && !ctx->scoped_atlases.inject_failed_cancel();
			ctx->scoped_atlases.note_cancel(cancelled);
			ctx->current_cmd = nullptr;
			if (cancelled || !ctx->scoped_atlases.is_vulkan())
				staging_release_frame(ctx);
			else {
				quarantine_atlas_staging(ctx);
				return ovg_atlas_rebuild_error();
			}
			return false;
		}
		if (ctx->scoped_atlases.inject_copies_only()) {
			submit_with_fence(ctx, ctx->current_cmd, true);
			ctx->current_cmd = nullptr;
			return false; // No final pass, but the atlas copy may have submitted.
		}
	}
	const bool images_ready = process_image_descs(ctx, ctx->current_cmd, items,
		scoped, fail_upload, atlas_canvas, metrics, false);
	if (reject_render(ctx->device))
		return false;
	const bool geometry_ready = (!checked || images_ready) &&
		upload_buffers(ctx, ctx->current_cmd, items, metrics, checked);
	if (reject_render(ctx->device))
		return false;

	if (checked)
		*receipt = geometry_ready ? check_draws(ctx, *data, allow_clear_only) : vgpu_frame_result::incomplete;
	const auto draw_ready = [&] { return !checked || *receipt == vgpu_frame_result::complete; };

	// 特效必须在主 pass 之前算完：每条带 vg_effect_t 的 fill/stroke 先渲染
	// mask、跑两趟 compute 模糊，结果按命令的 ref 槽位存好，绘制时查表合成。
	// ref 由录制阶段的 apply_effect_bounds() 分配，这里是同一个 vgcmd_t。
	// 用 item 指针做键：下面会按 FBO 顺序 stable_sort，按下标存会错位。
	std::unordered_map<const ovg_draw_data_t*, std::vector<fx_result_t>> fx_by_item;
	if ((checked ? ctx->fx_capable : ctx->fx_supported) && draw_ready()) {
		for (ovg_draw_data_t* item : items) {
			int max_slot = -1;
			for (size_t i = 0; i < item->count; ++i) {
				gcmd_t& command = item->d[i];
				if (static_cast<cmd_type_e>(command.g.stype) != cmd_type_e::DRAW_VG)
					continue;
				vgcmd_t& cc = command.vg;
				if ((cc.type == 0 || cc.type == 1) && cc.state &&
					cc.state->effect.type != VG_EFFECT_NONE && cc.ref >= 0)
					max_slot = (std::max)(max_slot, static_cast<int>(cc.ref));
			}
			if (max_slot < 0)
				continue;
			std::vector<fx_result_t>& slot =
				fx_by_item.emplace(item, std::vector<fx_result_t>()).first->second;
			slot.assign(static_cast<size_t>(max_slot) + 1, fx_result_t{});
			for (size_t i = 0; i < item->count; ++i) {
				gcmd_t& command = item->d[i];
				if (static_cast<cmd_type_e>(command.g.stype) != cmd_type_e::DRAW_VG)
					continue;
				vgcmd_t& cc = command.vg;
				if ((cc.type == 0 || cc.type == 1) && cc.state &&
					cc.state->effect.type != VG_EFFECT_NONE && cc.ref >= 0) {
					const bool prepared = prepare_effect(ctx, ctx->current_cmd, item, &cc, item->fbo,
						&slot[static_cast<size_t>(cc.ref)], checked);
					if (reject_render(ctx->device))
						return false;
					if (checked && !prepared) {
						*receipt = vgpu_frame_result::incomplete;
						break;
					}
				}
			}
		}
	}

	// Encode one pass per FBO, in order of first appearance, so a caller that
	// submits several draw data entries in one frame (offscreen HUD pass and
	// then a window composite, say) gets the passes in that order and SDL3's
	// automatic barriers connect them inside one command buffer.
	std::vector<vg_fbo_t*> pass_order;
	for (ovg_draw_data_t* item : items) {
		if (std::find(pass_order.begin(), pass_order.end(), item->fbo) == pass_order.end())
			pass_order.push_back(item->fbo);
	}
	std::stable_sort(items.begin(), items.end(), [&pass_order](const ovg_draw_data_t* a, const ovg_draw_data_t* b) {
		const size_t ia = std::find(pass_order.begin(), pass_order.end(), a->fbo) - pass_order.begin();
		const size_t ib = std::find(pass_order.begin(), pass_order.end(), b->fbo) - pass_order.begin();
		return ia < ib;
	});
	vg_fbo_t* current_fbo = nullptr;
	bool pass_started = false;
	for (ovg_draw_data_t* item : items) {
		if (!draw_ready()) break;
		vg_fbo_t* fbo = item->fbo;
		if (fbo != current_fbo) {
			if (current_fbo)
				end_pass(ctx, current_fbo);
			current_fbo = fbo;
			begin_pass(ctx, fbo, fbo->clear);
		}
		SDL_GPURenderPass* pass = ctx->pass;
		if (!pass) {
			if (checked) *receipt = vgpu_frame_result::incomplete;
			continue;
		}
		pass_started = true;

		// 每个 draw data 是独立 rvg 的绘制列表，裁剪状态在列表边界复位。
		SDL_Rect scissor = { 0, 0, static_cast<int>(fbo->width), static_cast<int>(fbo->height) };
		SDL_SetGPUScissor(pass, &scissor);

		for (size_t i = 0; i < item->count; ++i) {
			gcmd_t& command = item->d[i];
			switch (static_cast<cmd_type_e>(command.g.stype)) {
			case cmd_type_e::DRAW_VG: {
				// ref 是 stencil ref 与 fx 槽位共用的字段，必须同时确认这条命令
				// 确实带着特效状态，否则裁剪/裁剪透传命令也会命中同一槽位。
				const fx_result_t* fx = nullptr;
				if (!fx_by_item.empty() && (command.vg.type == 0 || command.vg.type == 1) &&
					command.vg.ref >= 0 && command.vg.state &&
					command.vg.state->effect.type != VG_EFFECT_NONE) {
					auto it = fx_by_item.find(item);
					if (it != fx_by_item.end() &&
						static_cast<size_t>(command.vg.ref) < it->second.size())
						fx = &it->second[static_cast<size_t>(command.vg.ref)];
				}
				draw_vg(fbo, pass, &command.vg, &scissor, item->vg_offset, fx, metrics, masks, checked);
				break;
			}
			case cmd_type_e::DRAW_GEOM:
				draw_geom(fbo, pass, &command.g, item->geom_offset, atlas_canvas != nullptr, metrics, checked);
				break;
			}
		}
	}

	if (current_fbo)
		end_pass(ctx, current_fbo);

	bool submitted = false;
	// Recorded legacy image updates may already have consumed CPU dirty bits.
	// Even on rejected geometry, submit those uploads; cancellation would
	// make the next frame reuse a never-initialized atlas/texture.
	if (draw_ready() || ctx->swapchain_acquired || data->image_desc_count != 0)
		submitted = submit_with_fence(ctx, ctx->current_cmd, atlas_canvas != nullptr);
	else
		cancel_frame(ctx, ctx->current_cmd);
	ctx->current_cmd = nullptr;
	ctx->pass = nullptr;
	ctx->swapchain_acquired = false;

	for (size_t i = 0; i < count; ++i) {
		if (data[i].fbo)
			data[i].fbo->swapchain = nullptr;
	}

	if (reject_render(ctx->device))
		return false;
	if (!ctx->pending_destroy.empty()) {
		if (!SDL_WaitForGPUIdle(ctx->device->gpu_device) && ctx->device->managed) {
			stop_gpu(ctx->device, gpu_stop::wait_failed, "GPU texture retirement wait failed");
			return false;
		}
		for (vgpu_texture_t* texture : ctx->pending_destroy) {
			if (texture && texture != ctx->device->empty_texture)
				destroy_texture(texture);
		}
		ctx->pending_destroy.clear();
	}
	return submitted && ((!atlas_canvas && !require_pass && !checked) || (pass_started && draw_ready()));
}

void vgpu_render_frame(vgpu_ctx_t* ctx, ovg_draw_data_t* data, size_t count) try
{
	vgpu_render_frame_impl(ctx, data, count, false, false);
}
catch (const std::bad_alloc&)
{
	if (!ctx->device->managed) throw;
	SDL_SetError("out of memory while recording or submitting a GPU frame");
	stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU frame interrupted");
}

static vgpu_frame_result render_checked(vgpu_ctx_t* ctx, ovg_draw_data_t* data,
	bool offscreen, bool allow_clear_only) try
{
	if (!vgpu_context_managed(ctx))
		return vgpu_frame_result::incomplete;
	if (!vgpu_context_accepts_work(ctx))
		return vgpu_frame_result::stopped;
	if (offscreen && (ctx->current_cmd || ctx->pass || ctx->swapchain_acquired)) {
		SDL_SetError("checked offscreen rendering requires an idle encoder");
		vgpu_seal_context(ctx, vgpu_fault::ambiguous, "GPU offscreen frame rejected");
		return vgpu_frame_result::stopped;
	}
	if (!data || !data->fbo || data->fbo->ctx != ctx ||
		offscreen == (data->fbo->window != nullptr)) {
		if (ctx->current_cmd) {
			SDL_SetError("invalid target while a checked frame owns an encoder");
			vgpu_seal_context(ctx, vgpu_fault::ambiguous, "GPU frame rejected");
			return vgpu_frame_result::stopped;
		}
		return vgpu_frame_result::incomplete;
	}

	vgpu_frame_result result = vgpu_frame_result::incomplete;
	const bool submitted = vgpu_render_frame_impl(ctx, data, 1,
		false, false, nullptr, nullptr, nullptr, true, &result, allow_clear_only);
	if (reject_render(ctx->device))
		return vgpu_frame_result::stopped;
	if (!submitted)
		return result == vgpu_frame_result::complete ? vgpu_frame_result::incomplete : result;
	if (offscreen) {
		// Only the complete branch can use the flight from this submission.
		SDL_GPUFence* fence = ctx->last_frame_fence;
		if (!SDL_WaitForGPUFences(ctx->device->gpu_device, true, &fence, 1)) {
			vgpu_seal_context(ctx, vgpu_fault::wait_failed, "GPU offscreen frame wait failed");
			return vgpu_frame_result::stopped;
		}
	}
	return vgpu_frame_result::complete;
}
catch (const std::bad_alloc&)
{
	SDL_SetError("out of memory while preparing a checked frame");
	stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU frame interrupted");
	return vgpu_frame_result::stopped;
}

vgpu_frame_result vgpu_render_frame_checked(vgpu_ctx_t* ctx, ovg_draw_data_t* data)
{
	return render_checked(ctx, data, false, false);
}

vgpu_frame_result vgpu_render_offscreen_checked(vgpu_ctx_t* ctx, ovg_draw_data_t* data, bool allow_clear_only)
{
	return render_checked(ctx, data, true, allow_clear_only);
}

bool vgpu_render_offscreen_wait(vgpu_ctx_t* ctx, ovg_draw_data_t* data) try
{
	if (!vgpu_context_accepts_work(ctx) || !data || !data->fbo ||
		data->fbo->ctx != ctx || data->fbo->window)
		return false;
	if (ctx->current_cmd || ctx->pass || ctx->swapchain_acquired) {
		SDL_SetError("offscreen rendering requires an idle encoder");
		vgpu_seal_context(ctx, vgpu_fault::ambiguous, "GPU offscreen frame rejected");
		return false;
	}
	if (!vgpu_render_frame_impl(ctx, data, 1, false, false, nullptr, nullptr, nullptr, true))
		return false;

	// A successful submission above set this to its own fence. The flight
	// still owns it, including when the wait returns false.
	SDL_GPUFence* fence = ctx->last_frame_fence;
	if (!SDL_WaitForGPUFences(ctx->device->gpu_device, true, &fence, 1)) {
		vgpu_seal_context(ctx, vgpu_fault::wait_failed, "GPU offscreen frame wait failed");
		return false;
	}
	return true;
}
catch (const std::bad_alloc&)
{
	if (!ctx->device->managed) throw;
	SDL_SetError("out of memory while recording or submitting an offscreen frame");
	stop_gpu(ctx->device, gpu_stop::ambiguous, "GPU offscreen frame interrupted");
	return false;
}

bool vgpu_wait_idle_checked(vgpu_ctx_t* ctx)
{
	if (!ctx || !ctx->device || !ctx->device->gpu_device)
		return false;
	if (!vgpu_context_accepts_work(ctx))
		return ctx->device->retirement_approved;
	return ctx->color_tiles.collect(ctx->device->gpu_device, ctx->device->retired_color_tiles, true);
}

void vgpu_wait_idle(vgpu_ctx_t* ctx)
{
	(void)vgpu_wait_idle_checked(ctx);
}
