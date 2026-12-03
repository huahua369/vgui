/*
 * vgui_render_target.cpp
 * SDL3 backend: persistent offscreen vector/UI render target.
 *
 * The implementation deliberately keeps one rvg_t per target.  A target is
 * expected to be recorded once per frame; record() reuses the canvas and
 * clears it so the returned ovg_draw_data_t only contains that pass.
 *
 * Lifetime of the native bridge:
 *   vgpu_create_fbo() creates the color texture with SAMPLER | COLOR_TARGET.
 *   vgui_sdl3_texture_create_native() registers a borrowed native entry in the
 *   vgpu context and returns the stable vgui_texture exposed by the target.
 *   resize() recreates the FBO and updates that wrapper in place, so image
 *   widgets keep the same vgui_texture pointer.
 */

#include <vgui/backend/vgui_render_target.h>

#include <vgui/backend/vgui_sdl3.h>
#include <vgui_internal.h>

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

struct vgui_render_target
{
	vgui_context* owner = nullptr;
	vgpu_ctx_t* gpu_ctx = nullptr;

	vgui_texture* texture = nullptr;
	SDL_GPUTransferBuffer* held_download = nullptr;
	ovg_ctx_cb* cb = nullptr;
	rvg_t* vg = nullptr;

	vg_fbo_t fbo = {};
	int width = 0;
	int height = 0;
	vgui_texture_format format = VGUI_TEXTURE_FORMAT_RGBA8;
	// SDL format of the color attachment; INVALID follows the gpu context.
	SDL_GPUTextureFormat sdl_format = SDL_GPU_TEXTUREFORMAT_INVALID;
	// MSAA override as given in the desc (0 = follow context), and the
	// resolved effective count used for validation.
	int sample_override = 0;
	SDL_GPUSampleCount target_samples = SDL_GPU_SAMPLECOUNT_1;
	bool clear = true;
	bool depth = false;

	std::string error;
};

namespace {

// All create() diagnostics are string literals. Keep only a constant-
// initialized pointer in TLS: on MSVC Debug, constructing an empty string
// can allocate even when a late OS thread starts after CRT heap-lock teardown.
thread_local const char* g_create_error = "";

void set_create_error(const char* literal)
{
	g_create_error = literal;
}

// Live target registry: lets vgui_render_target_rebuild_all() walk every
// target bound to a dying vgpu context (app_mgr::set_msaa_samples recreates
// the shared context on MSAA switches).  Single-threaded by contract.
std::vector<vgui_render_target*>& live_targets()
{
	static std::vector<vgui_render_target*> targets;
	return targets;
}

// Async resize retirement: FBOs whose GPU work may still be in flight wait
// on the fence captured from the last frame submission. Polling and drainage
// only touch the calling target's device.
struct retired_fbo
{
	vg_fbo_t fbo;
	SDL_GPUFence* fence = nullptr;
	SDL_GPUDevice* device = nullptr;
};

std::vector<retired_fbo>& retired_fbos()
{
	static std::vector<retired_fbo> list;
	return list;
}

void drain_retired_fbos(SDL_GPUDevice* device, bool idle = false)
{
	auto& list = retired_fbos();
	for (auto it = list.begin(); it != list.end();)
	{
		if (it->device != device || (!idle && !SDL_QueryGPUFence(device, it->fence)))
		{
			++it;
			continue;
		}
		SDL_ReleaseGPUFence(it->device, it->fence);
		vgpu_destroy_fbo(&it->fbo);
		it = list.erase(it);
	}
}

// vgui_texture_format -> SDL_GPUTextureFormat for the color attachment
// override (desc.format).  Mirrors vgui_sdl3.cpp's vgui_sdl3_texture_format.
SDL_GPUTextureFormat to_sdl_texture_format(vgui_texture_format format)
{
	switch (format)
	{
	case VGUI_TEXTURE_FORMAT_RGBA8:
		return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
	case VGUI_TEXTURE_FORMAT_BGRA8:
		return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
	case VGUI_TEXTURE_FORMAT_RGBA8_SRGB:
		return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
	case VGUI_TEXTURE_FORMAT_BGRA8_SRGB:
		return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
	case VGUI_TEXTURE_FORMAT_RGBA16F:
		return SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
	case VGUI_TEXTURE_FORMAT_RGBA32F:
		return SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
	case VGUI_TEXTURE_FORMAT_R16F:
		return SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
	case VGUI_TEXTURE_FORMAT_R32F:
		return SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
	default:
		return SDL_GPU_TEXTUREFORMAT_INVALID;
	}
}

bool to_vgui_texture_format(SDL_GPUTextureFormat format,
	vgui_texture_format* out)
{
	if (!out)
		return false;
	switch (format)
	{
	case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM:
		*out = VGUI_TEXTURE_FORMAT_RGBA8;
		return true;
	case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM:
		*out = VGUI_TEXTURE_FORMAT_BGRA8;
		return true;
	case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB:
		*out = VGUI_TEXTURE_FORMAT_RGBA8_SRGB;
		return true;
	case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB:
		*out = VGUI_TEXTURE_FORMAT_BGRA8_SRGB;
		return true;
	case SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT:
		*out = VGUI_TEXTURE_FORMAT_RGBA16F;
		return true;
	case SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT:
		*out = VGUI_TEXTURE_FORMAT_RGBA32F;
		return true;
	case SDL_GPU_TEXTUREFORMAT_R16_FLOAT:
		*out = VGUI_TEXTURE_FORMAT_R16F;
		return true;
	case SDL_GPU_TEXTUREFORMAT_R32_FLOAT:
		*out = VGUI_TEXTURE_FORMAT_R32F;
		return true;
	default:
		return false;
	}
}

void destroy_partial(vgui_render_target* target)
{
	if (!target)
		return;
	if (target->cb && target->vg)
		target->cb->destroy_rvg(target->vg);
	target->vg = nullptr;
	// target->cb is borrowed and owned by the host; do not free it here.
	target->cb = nullptr;
	if (vgpu_context_cleanup_allowed(target->gpu_ctx))
		vgpu_destroy_fbo(&target->fbo);
	delete target;
}

void record_context_draw(void* user, ovg_ctx_cb* cb, rvg_t* vg,
	int /*width*/, int /*height*/)
{
	vgui_draw(static_cast<vgui_context*>(user), cb, vg);
}

int record_internal(vgui_render_target* target,
	vgui_render_target_draw_fn draw, void* user,
	ovg_draw_data_t* out_data)
{
	if (out_data)
		*out_data = {};
	if (!target)
		return 0;
	if (!vgpu_context_accepts_work(target->gpu_ctx))
	{
		target->error = "GPU does not accept render target work";
		return 0;
	}
	if (!out_data)
	{
		target->error = "out_data is NULL";
		return 0;
	}
	if (!draw)
	{
		target->error = "draw callback is NULL";
		return 0;
	}
	if (!target->cb || !target->vg)
	{
		target->error = "recording canvas is not initialized";
		return 0;
	}
	if (target->width <= 0 || target->height <= 0)
	{
		target->error = "target has no valid size";
		return 0;
	}

	// One drain per frame: release retired FBOs whose fence has signalled
	// (async resize garbage collection).
	drain_retired_fbos(vgpu_context_device(target->gpu_ctx));

	target->vg->width = target->width;
	target->vg->height = target->height;
	target->cb->clear(target->vg);
	target->cb->reset_clip(target->vg, 1);
	draw(user, target->cb, target->vg, target->width, target->height);

	*out_data = get_draw_list(target->vg);
	out_data->fbo = &target->fbo;
	target->error.clear();
	return 1;
}

} // namespace

void vgui_render_target_desc_default(vgui_render_target_desc* desc)
{
	if (!desc)
		return;
	std::memset(desc, 0, sizeof(*desc));
	desc->struct_size = static_cast<uint32_t>(sizeof(*desc));
	desc->clear = 1;
	desc->depth = 0;
	desc->format = 0;
	desc->sample_count = 0;
}

vgui_render_target* vgui_render_target_create(vgui_context* owner,
	vgpu_ctx_t* gpu_ctx, ovg_ctx_cb* cb,
	const vgui_render_target_desc* desc)
{
	set_create_error("");
	if (!owner)
	{
		set_create_error("owner context is NULL");
		return nullptr;
	}
	if (!gpu_ctx)
	{
		set_create_error("gpu context is NULL");
		return nullptr;
	}
	if (!vgpu_context_accepts_work(gpu_ctx))
	{
		set_create_error("GPU does not accept render target work");
		return nullptr;
	}
	if (!cb)
	{
		set_create_error("ovg callback is NULL");
		return nullptr;
	}
	if (!desc)
	{
		set_create_error("desc is NULL");
		return nullptr;
	}

	vgui_render_target_desc settings;
	vgui_render_target_desc_default(&settings);
	std::size_t bytes = sizeof(settings);
	if (desc->struct_size && desc->struct_size < bytes)
		bytes = desc->struct_size;
	std::memcpy(&settings, desc, bytes);

	if (settings.width <= 0 || settings.height <= 0)
	{
		set_create_error("width and height must be > 0");
		return nullptr;
	}

	vgui_texture_format format = VGUI_TEXTURE_FORMAT_RGBA8;
	SDL_GPUTextureFormat sdl_color_format = SDL_GPU_TEXTUREFORMAT_INVALID;
	if (settings.format != 0)
	{
		// Explicit color attachment override (HDR/sRGB targets).  Validate up
		// front so a target is never left half-created; the vgpu pipelines
		// used for this format are built lazily at first draw.
		sdl_color_format = to_sdl_texture_format(
			static_cast<vgui_texture_format>(settings.format));
		if (sdl_color_format == SDL_GPU_TEXTUREFORMAT_INVALID)
		{
			set_create_error("unsupported target color format");
			return nullptr;
		}
		if (!vgpu_supports_color_format(gpu_ctx, sdl_color_format,
			vgpu_context_samples(gpu_ctx)))
		{
			set_create_error("color format not supported for color target");
			return nullptr;
		}
		format = static_cast<vgui_texture_format>(settings.format);
	}
	else if (!to_vgui_texture_format(vgpu_color_format(gpu_ctx), &format))
	{
		set_create_error("unsupported gpu color format");
		return nullptr;
	}

	// MSAA sample count override: 0 follows the context, 1 disables MSAA
	// (no resolve -- useful for readback targets), 2/4/8 are explicit.
	SDL_GPUSampleCount target_samples = SDL_GPU_SAMPLECOUNT_1;
	switch (settings.sample_count)
	{
	case 0:
		target_samples = vgpu_context_samples(gpu_ctx);
		break;
	case 1:
		target_samples = SDL_GPU_SAMPLECOUNT_1;
		break;
	case 2:
		target_samples = SDL_GPU_SAMPLECOUNT_2;
		break;
	case 4:
		target_samples = SDL_GPU_SAMPLECOUNT_4;
		break;
	case 8:
		target_samples = SDL_GPU_SAMPLECOUNT_8;
		break;
	default:
		set_create_error("invalid sample count");
		return nullptr;
	}
	if (!vgpu_supports_color_format(gpu_ctx,
		sdl_color_format != SDL_GPU_TEXTUREFORMAT_INVALID ? sdl_color_format
			: vgpu_color_format(gpu_ctx), target_samples))
	{
		set_create_error("sample count not supported for color target");
		return nullptr;
	}

	vgui_render_target* target = new vgui_render_target();
	target->owner = owner;
	target->gpu_ctx = gpu_ctx;
	target->width = settings.width;
	target->height = settings.height;
	target->format = format;
	target->sdl_format = sdl_color_format;
	target->sample_override = settings.sample_count;
	target->target_samples = target_samples;
	target->clear = settings.clear != 0;
	target->depth = settings.depth != 0;

	target->fbo = vgpu_create_fbo(gpu_ctx, settings.width, settings.height,
		nullptr, target->depth ? 1 : 0, target->sdl_format,
		target->sample_override);
	target->fbo.clear = target->clear;
	target->fbo.cycle_target = target->clear;
	if (!vgpu_context_accepts_work(gpu_ctx))
	{
		set_create_error("GPU target creation could not be confirmed");
		destroy_partial(target);
		return nullptr;
	}
	if (!vgpu_fbo_color_texture(&target->fbo))
	{
		set_create_error("failed to create offscreen fbo");
		destroy_partial(target);
		return nullptr;
	}
	if (target->depth && !vgpu_fbo_depth_texture(&target->fbo))
	{
		set_create_error("failed to create depth attachment");
		destroy_partial(target);
		return nullptr;
	}

	target->cb = cb;
	target->vg = cb->new_rvg(cb->ac);
	if (!target->vg)
	{
		set_create_error("failed to create recording canvas");
		destroy_partial(target);
		return nullptr;
	}

	target->texture = vgui_sdl3_texture_create_native(owner, gpu_ctx,
		vgpu_fbo_color_texture(&target->fbo), settings.width, settings.height,
		format);
	if (!target->texture)
	{
		set_create_error("failed to create native vgui_texture");
		destroy_partial(target);
		return nullptr;
	}

	live_targets().push_back(target);
	return target;
}

void vgui_render_target_destroy(vgui_render_target* target)
{
	(void)vgui_render_target_try_destroy(target);
}

bool vgui_render_target_try_destroy(vgui_render_target* target, bool idle_confirmed)
{
	if (!target)
		return true;
	if (!vgpu_context_cleanup_allowed(target->gpu_ctx))
		return false;
	if (vgpu_context_managed(target->gpu_ctx) && vgpu_current_command_buffer(target->gpu_ctx)) {
		SDL_SetError("cannot destroy a render target during a GPU frame");
		vgpu_seal_context(target->gpu_ctx, vgpu_fault::ambiguous, "GPU target destruction rejected");
		return false;
	}
	// No submitted GPU work may still reference the FBO or native entry.
	if (idle_confirmed || vgpu_wait_idle_checked(target->gpu_ctx))
		drain_retired_fbos(vgpu_context_device(target->gpu_ctx), true);
	else if (vgpu_seal_context(target->gpu_ctx, vgpu_fault::wait_failed, "GPU target destruction wait failed"))
		return false;

	{
		auto& live = live_targets();
		for (auto it = live.begin(); it != live.end(); ++it)
		{
			if (*it == target)
			{
				live.erase(it);
				break;
			}
		}
	}

	if (target->held_download)
		SDL_ReleaseGPUTransferBuffer(vgpu_context_device(target->gpu_ctx), target->held_download);

	if (target->texture)
	{
		// Detach the backend handle immediately.  Widgets that still retain the
		// vgui_texture will simply draw nothing instead of sampling a freed
		// SDL_GPUTexture.
		if (target->texture->release_native)
		{
			target->texture->release_native(target->texture);
			target->texture->release_native = nullptr;
		}
		vgui_texture_destroy(target->texture);
		target->texture = nullptr;
	}

	if (target->cb && target->vg)
		target->cb->destroy_rvg(target->vg);
	target->vg = nullptr;
	// target->cb is borrowed and owned by the host; do not free it here.
	target->cb = nullptr;

	vgpu_destroy_fbo(&target->fbo);
	delete target;
	return true;
}

int vgui_render_target_resize(vgui_render_target* target, int width, int height)
{
	if (!target)
		return 0;
	if (width <= 0 || height <= 0)
	{
		target->error = "width and height must be > 0";
		return 0;
	}
	if (width == target->width && height == target->height)
		return 1;
	if (!vgpu_context_accepts_work(target->gpu_ctx))
	{
		target->error = "GPU does not accept render target work";
		return 0;
	}

	const bool retire_async = vgpu_has_frame_fence(target->gpu_ctx);
	if (retire_async)
		retired_fbos().reserve(retired_fbos().size() + 1);
	else if (!vgpu_wait_idle_checked(target->gpu_ctx))
	{
		vgpu_seal_context(target->gpu_ctx, vgpu_fault::wait_failed, "GPU resize wait failed");
		target->error = "failed to wait for previous render target work";
		return 0;
	}

	// Build the replacement first so a failed resize leaves the old target
	// intact.
	vg_fbo_t next = vgpu_create_fbo(target->gpu_ctx, width, height, nullptr,
		target->depth ? 1 : 0, target->sdl_format, target->sample_override);
	if (!vgpu_context_accepts_work(target->gpu_ctx))
	{
		target->error = "GPU target resize could not be confirmed";
		return 0;
	}
	next.clear = target->fbo.clear;
	next.cycle_target = target->fbo.cycle_target;
	if (!vgpu_fbo_color_texture(&next))
	{
		target->error = "failed to create offscreen fbo";
		vgpu_destroy_fbo(&next);
		return 0;
	}
	if (target->depth && !vgpu_fbo_depth_texture(&next))
	{
		target->error = "failed to create depth attachment";
		vgpu_destroy_fbo(&next);
		return 0;
	}

	if (!target->texture)
	{
		target->error = "target has no native texture";
		vgpu_destroy_fbo(&next);
		return 0;
	}

	drain_retired_fbos(vgpu_context_device(target->gpu_ctx));
	if (!vgui_sdl3_texture_update_native(target->texture, target->gpu_ctx,
		vgpu_fbo_color_texture(&next), width, height, target->format))
	{
		target->error = "failed to update native vgui_texture";
		vgpu_destroy_fbo(&next);
		return 0;
	}

	// Retire the old FBO instead of idling: the fence taken from the last
	// frame submission guards the in-flight work that referenced it (a
	// submission on the same queue completes in order).  Without a pending
	// fence there is either no prior submission at all (nothing can reference
	// the old FBO) or an earlier retire consumed it -- fall back to an idle
	// and destroy immediately in that case.
	if (retire_async)
	{
		retired_fbos().push_back({ target->fbo, vgpu_take_frame_fence(target->gpu_ctx),
			vgpu_context_device(target->gpu_ctx) });
	}
	else
		vgpu_destroy_fbo(&target->fbo);
	target->fbo = next;
	target->width = width;
	target->height = height;
	target->error.clear();
	return 1;
}

void vgui_render_target_set_clear(vgui_render_target* target, int clear)
{
	if (!target)
		return;
	target->clear = clear != 0;
	target->fbo.clear = target->clear;
	target->fbo.cycle_target = target->clear;
}

void vgui_render_target_get_size(const vgui_render_target* target,
	int* width, int* height)
{
	if (width)
		*width = target ? target->width : 0;
	if (height)
		*height = target ? target->height : 0;
}

vgui_texture* vgui_render_target_texture(vgui_render_target* target)
{
	return target ? target->texture : nullptr;
}

SDL_GPUTexture* vgui_render_target_native_texture(vgui_render_target* target)
{
	return target ? vgpu_fbo_color_texture(&target->fbo) : nullptr;
}

SDL_GPUTexture* vgui_render_target_native_depth_texture(
	vgui_render_target* target)
{
	return target ? vgpu_fbo_depth_texture(&target->fbo) : nullptr;
}

int vgui_render_target_bytes_per_pixel(vgui_render_target* target)
{
	if (!target)
		return 0;
	switch (target->format)
	{
	case VGUI_TEXTURE_FORMAT_RGBA8:
	case VGUI_TEXTURE_FORMAT_BGRA8:
	case VGUI_TEXTURE_FORMAT_RGBA8_SRGB:
	case VGUI_TEXTURE_FORMAT_BGRA8_SRGB:
	case VGUI_TEXTURE_FORMAT_R32F:
		return 4;
	case VGUI_TEXTURE_FORMAT_RGBA16F:
		return 8;
	case VGUI_TEXTURE_FORMAT_RGBA32F:
		return 16;
	case VGUI_TEXTURE_FORMAT_R16F:
		return 2;
	default:
		return 0;
	}
}

size_t vgui_render_target_download(vgui_render_target* target, void* out,
	size_t cap)
{
	if (!target)
		return 0;
	if (!vgpu_context_accepts_work(target->gpu_ctx))
	{
		target->error = "GPU does not accept download work";
		return 0;
	}
	const int bpp = vgui_render_target_bytes_per_pixel(target);
	const size_t want = (size_t)target->width * (size_t)target->height *
		(size_t)(bpp > 0 ? bpp : 0);
	if (bpp <= 0 || !out || cap < want)
	{
		target->error = "download buffer too small or invalid target";
		return 0;
	}
	SDL_GPUDevice* device = vgpu_context_device(target->gpu_ctx);
	if (!device || !vgpu_fbo_color_texture(&target->fbo))
	{
		target->error = "download requires a gpu context and color texture";
		return 0;
	}
	if (vgpu_context_managed(target->gpu_ctx) && vgpu_current_command_buffer(target->gpu_ctx))
	{
		target->error = "cannot download during a GPU frame";
		SDL_SetError("cannot download during a GPU frame");
		vgpu_seal_context(target->gpu_ctx, vgpu_fault::ambiguous, "GPU download rejected");
		return 0;
	}

	SDL_GPUTransferBufferCreateInfo transfer_info = {};
	transfer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
	transfer_info.size = (Uint32)want;
	SDL_GPUTransferBuffer* transfer =
		SDL_CreateGPUTransferBuffer(device, &transfer_info);
	if (!transfer)
	{
		target->error = "failed to create download transfer buffer";
		return 0;
	}

	SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device);
	if (!cmd)
	{
		SDL_ReleaseGPUTransferBuffer(device, transfer);
		target->error = "failed to acquire a command buffer for download";
		return 0;
	}
	SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
	if (!copy)
	{
		const bool cancelled = SDL_CancelGPUCommandBuffer(cmd);
		if (!cancelled && vgpu_seal_context(target->gpu_ctx, vgpu_fault::ambiguous, "GPU download cancellation failed"))
			target->held_download = transfer;
		else
			SDL_ReleaseGPUTransferBuffer(device, transfer);
		target->error = "failed to begin the GPU download copy";
		return 0;
	}
	SDL_GPUTextureRegion src = {};
	src.texture = vgpu_fbo_color_texture(&target->fbo);
	src.w = (Uint32)target->width;
	src.h = (Uint32)target->height;
	src.d = 1;
	SDL_GPUTextureTransferInfo dst = {};
	dst.transfer_buffer = transfer;
	dst.offset = 0;
	dst.pixels_per_row = 0;
	dst.rows_per_layer = 0;
	SDL_DownloadFromGPUTexture(copy, &src, &dst);
	SDL_EndGPUCopyPass(copy);
	if (!SDL_SubmitGPUCommandBuffer(cmd))
	{
		if (vgpu_seal_context(target->gpu_ctx, vgpu_fault::ambiguous, "GPU download submission failed"))
			target->held_download = transfer;
		else
			SDL_ReleaseGPUTransferBuffer(device, transfer);
		target->error = "failed to submit GPU download";
		return 0;
	}
	if (!vgpu_wait_idle_checked(target->gpu_ctx))
	{
		if (vgpu_seal_context(target->gpu_ctx, vgpu_fault::wait_failed, "GPU download wait failed"))
			target->held_download = transfer;
		else
			SDL_ReleaseGPUTransferBuffer(device, transfer);
		target->error = "failed to wait for GPU download";
		return 0;
	}

	void* mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
	if (!mapped)
	{
		SDL_ReleaseGPUTransferBuffer(device, transfer);
		target->error = "failed to map the download transfer buffer";
		return 0;
	}
	std::memcpy(out, mapped, want);
	SDL_UnmapGPUTransferBuffer(device, transfer);
	SDL_ReleaseGPUTransferBuffer(device, transfer);
	drain_retired_fbos(device, true);
	target->error.clear();
	return want;
}

void vgui_render_target_retire_device(SDL_GPUDevice* device)
{
	drain_retired_fbos(device, true);
}

int vgui_render_target_rebuild(vgui_render_target* target,
	vgpu_ctx_t* new_ctx)
{
	if (!target || !vgpu_context_accepts_work(new_ctx) ||
		!vgpu_context_accepts_work(target->gpu_ctx))
		return 0;
	if (target->gpu_ctx == new_ctx)
		return 1;	// already bound: nothing to do

	vgpu_ctx_t* old_ctx = target->gpu_ctx;
	if (vgpu_context_managed(old_ctx) && vgpu_current_command_buffer(old_ctx)) {
		SDL_SetError("cannot rebuild a render target during a GPU frame");
		vgpu_seal_context(old_ctx, vgpu_fault::ambiguous, "GPU target rebuild rejected");
		return 0;
	}
	if (vgpu_wait_idle_checked(old_ctx))
		drain_retired_fbos(vgpu_context_device(old_ctx), true);
	else if (vgpu_seal_context(old_ctx, vgpu_fault::wait_failed, "GPU target rebuild wait failed"))
		return 0;
	// Release the native bridge while the old context is still alive; the
	// follow-up update_native then takes the fresh-registration branch
	// (update_native refuses to rebind across contexts).
	if (target->texture && target->texture->release_native)
		target->texture->release_native(target->texture);

	// Build the replacement first.  On failure the target still moves to
	// new_ctx (the old context may be dying) and is marked unusable.
	vg_fbo_t next = vgpu_create_fbo(new_ctx, target->width, target->height,
		nullptr, target->depth ? 1 : 0, target->sdl_format,
		target->sample_override);
	next.clear = target->fbo.clear;
	next.cycle_target = target->fbo.cycle_target;
	if (!vgpu_context_accepts_work(new_ctx))
	{
		// The replacement's handles belong to the sealed device. If the old
		// owner is independent and still healthy, retire its drained FBO and
		// leave no reference to a context the caller can now destroy.
		if (vgpu_context_cleanup_allowed(old_ctx)) {
			vgpu_destroy_fbo(&target->fbo);
			target->fbo = next;
			target->gpu_ctx = new_ctx;
		}
		target->error = "GPU target rebuild could not be confirmed";
		return 0;
	}
	bool ok = vgpu_fbo_color_texture(&next) != nullptr &&
		(!target->depth || vgpu_fbo_depth_texture(&next) != nullptr);
	if (ok && target->texture)
	{
		ok = vgui_sdl3_texture_update_native(target->texture, new_ctx,
			vgpu_fbo_color_texture(&next), target->width, target->height,
			target->format) != 0;
	}
	vgpu_destroy_fbo(&target->fbo);
	target->fbo = next;
	target->gpu_ctx = new_ctx;	// never keep a pointer to a dying context
	if (!ok)
	{
		target->error =
			"failed to rebuild the offscreen fbo after context recreation";
		return 0;
	}
	target->error.clear();
	return 1;
}

int vgui_render_target_rebuild_all(vgpu_ctx_t* old_ctx, vgpu_ctx_t* new_ctx)
{
	if (!old_ctx || !new_ctx || old_ctx == new_ctx)
		return 0;
	int rebuilt = 0;
	for (vgui_render_target* target : live_targets())
	{
		if (target->gpu_ctx == old_ctx &&
			vgui_render_target_rebuild(target, new_ctx))
			++rebuilt;
	}
	return rebuilt;
}

const char* vgui_render_target_last_error(const vgui_render_target* target)
{
	if (!target)
		return g_create_error;
	return target->error.c_str();
}

int vgui_render_target_record(vgui_render_target* target,
	vgui_render_target_draw_fn draw, void* user,
	ovg_draw_data_t* out_data)
{
	return record_internal(target, draw, user, out_data);
}

int vgui_render_target_record_context(vgui_render_target* target,
	vgui_context* ui, ovg_draw_data_t* out_data)
{
	if (out_data)
		*out_data = {};
	if (!target)
		return 0;
	if (!ui)
	{
		target->error = "context is NULL";
		return 0;
	}

	int width = 0;
	int height = 0;
	vgui_context_get_size(ui, &width, &height);
	if (width != target->width || height != target->height)
	{
		target->error =
			"context size mismatch: call vgui_context_set_size(ui, target_w, target_h)";
		return 0;
	}

	return record_internal(target, record_context_draw, ui, out_data);
}

int vgui_render_target_submit(vgui_render_target* target,
	vgui_render_target_draw_fn draw, void* user)
{
	ovg_draw_data_t data;
	if (!record_internal(target, draw, user, &data))
		return 0;
	vgpu_render_frame(target->gpu_ctx, &data, 1);
	return 1;
}

int vgui_render_target_submit_context(vgui_render_target* target,
	vgui_context* ui)
{
	ovg_draw_data_t data;
	if (!vgui_render_target_record_context(target, ui, &data))
		return 0;
	vgpu_render_frame(target->gpu_ctx, &data, 1);
	return 1;
}
