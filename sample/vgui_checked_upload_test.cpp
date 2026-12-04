// Managed Vulkan integration test: upload across a real window frame boundary,
// sample through VGUI's native bridge, and verify the bytes on a separate copy.
#include <vgui/backend/vgui_checked_upload_sdl3.h>
#include <vgui/backend/vgui_sdl3.h>

#include <glm/gtc/matrix_transform.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <span>
#include <type_traits>
#include <utility>

namespace {

using pixel = std::array<uint8_t, 4>;
constexpr pixel warmup_rgba{25, 185, 82, 255};
constexpr std::array<uint8_t, 16> image_rgba{
	231, 45, 11, 255,   21, 203, 85, 128,
	23, 102, 235, 200,  250, 17, 219, 0, // Deliberately nonzero RGB under zero alpha.
};
constexpr int width = 80, height = 40, image_size = 32;
constexpr int left = 4, right = 44, top = 4;
using image_bytes = std::array<uint8_t, width * height * 4>;

static_assert(!std::is_copy_constructible_v<vgpu_uploaded_texture>);
static_assert(!std::is_copy_assignable_v<vgpu_uploaded_texture>);

[[noreturn]] void fail(const char* why)
{
	std::fprintf(stderr, "FAIL: %s (SDL: %s)\n", why, SDL_GetError());
	std::fflush(stderr);
	// In particular, don't tear down an acquired drawable or an uncertain
	// readback submission as though this were ordinary successful retirement.
	std::_Exit(1);
}

void require(bool ok, const char* why)
{
	if (!ok) fail(why);
}

void init_vulkan(app_mgr& app)
{
	require(app.init_gpu(true, true) && app.device && app.vgdev, "initialize managed Vulkan device");
	const char* driver = SDL_GetGPUDeviceDriver(app.device);
	require(driver && std::strcmp(driver, "vulkan") == 0, "select Vulkan driver");
}

vgpu_ctx_t* create_rgba_context(vgpu_device_t* owner)
{
	return vgpu_create_context(owner, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
		SDL_GPU_TEXTUREFORMAT_INVALID, SDL_GPU_SAMPLECOUNT_1);
}

void add_window_image(vgui_context* ui, vgui_texture* texture)
{
	auto* widget = vgui_widget_add(vgui_root(ui), VGUI_IMAGE, nullptr);
	require(widget, "create image widget");
	vgui_widget_set_pos(widget, 4, 4);
	vgui_widget_set_size(widget, image_size, image_size);
	vgui_widget_set_background(widget, 0);
	vgui_widget_set_border(widget, 0, 0);
	vgui_widget_set_rounding(widget, 0);
	vgui_image_set_fit(widget, VGUI_IMAGE_FIT_STRETCH);
	vgui_image_set_texture(widget, texture);
}

void expect_upload_error(const std::expected<vgpu_uploaded_texture, vgpu_upload_error>& result,
	vgpu_upload_error error, const char* why)
{
	require(!result && result.error() == error, why);
}

void present_and_check_busy(app_mgr& app, os_window& window, ovg_ctx_cb* cb,
	vgpu_ctx_t* sibling, const vgpu_uploaded_texture& warmup)
{
	auto* ui = vgui_create(nullptr, 16.0f);
	auto* canvas = cb->new_rvg(cb->ac);
	require(ui && canvas, "create window UI recording");
	auto* binding = vgui_sdl3_texture_create_native(ui, app.vgctx, warmup.get(app.vgctx), 1, 1,
		VGUI_TEXTURE_FORMAT_RGBA8);
	require(binding, "register resident window texture");
	add_window_image(ui, binding);

	SDL_PumpEvents();
	require(vgpu_acquire_swapchain(app.vgctx, &window.fbo, 1, true) == 1 && window.fbo.swapchain,
		"acquire a real window drawable");
	auto* const command = vgpu_current_command_buffer(app.vgctx);
	auto* const drawable = window.fbo.swapchain;
	require(command && !vgpu_current_command_buffer(sibling), "only the window encoder is open");

	expect_upload_error(vgpu_upload_rgba8(app.vgctx, 2, 2, image_rgba), vgpu_upload_error::busy,
		"reject upload on the open window context");
	expect_upload_error(vgpu_upload_rgba8(sibling, 2, 2, image_rgba), vgpu_upload_error::busy,
		"reject upload on an idle sibling of the open context");
	require(vgpu_current_command_buffer(app.vgctx) == command && window.fbo.swapchain == drawable,
		"busy upload did not consume the window command or drawable");

	canvas->width = static_cast<int>(window.fbo.width);
	canvas->height = static_cast<int>(window.fbo.height);
	vgui_context_set_size(ui, canvas->width, canvas->height);
	cb->clear(canvas);
	cb->reset_clip(canvas, 1);
	vgui_draw(ui, cb, canvas);
	auto frame = get_draw_list(canvas);
	frame.fbo = &window.fbo;
	require(frame.ig_count != 0, "record textured window geometry");
	require(vgpu_render_frame_checked(app.vgctx, &frame) == vgpu_frame_result::complete,
		"present textured frame using the preserved command");
	require(!vgpu_current_command_buffer(app.vgctx) && !window.fbo.swapchain,
		"checked present leaves the window encoder empty");

	cb->destroy_rvg(canvas);
	vgui_texture_destroy(binding);
	vgui_destroy(ui); // Flushes the native unregister before warmup is replaced.
}

image_bytes download(SDL_GPUDevice* device, SDL_GPUTexture* texture)
{
	require(texture, "get offscreen color attachment");
	image_bytes bytes{};
	SDL_GPUTransferBufferCreateInfo info{};
	info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
	info.size = static_cast<Uint32>(bytes.size());
	auto* transfer = SDL_CreateGPUTransferBuffer(device, &info);
	require(transfer, "create download transfer buffer");
	auto* command = SDL_AcquireGPUCommandBuffer(device);
	require(command, "acquire independent download command");
	auto* copy = SDL_BeginGPUCopyPass(command);
	if (!copy)
	{
		require(SDL_CancelGPUCommandBuffer(command), "cancel unused download command");
		fail("begin download copy pass");
	}
	SDL_GPUTextureRegion source{};
	source.texture = texture;
	source.w = width;
	source.h = height;
	source.d = 1;
	SDL_GPUTextureTransferInfo dest{};
	dest.transfer_buffer = transfer;
	SDL_DownloadFromGPUTexture(copy, &source, &dest);
	SDL_EndGPUCopyPass(copy);
	auto* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(command);
	require(fence, "submit download and acquire its own fence");
	require(SDL_WaitForGPUFences(device, true, &fence, 1), "wait for this download's fence");
	SDL_ReleaseGPUFence(device, fence);

	const void* mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
	require(mapped, "map completed download");
	std::memcpy(bytes.data(), mapped, bytes.size());
	SDL_UnmapGPUTransferBuffer(device, transfer);
	SDL_ReleaseGPUTransferBuffer(device, transfer);
	return bytes;
}

void expect_pixel(const image_bytes& bytes, int x, int y, pixel expected, const char* why,
	int tolerance = 0)
{
	const auto* p = bytes.data() + 4 * (y * width + x);
	for (std::size_t c = 0; c < expected.size(); ++c)
	{
		if (std::abs(int(p[c]) - int(expected[c])) <= tolerance) continue;
		std::fprintf(stderr, "(%d,%d): got RGBA (%d,%d,%d,%d), expected (%d,%d,%d,%d)\n",
			x, y, p[0], p[1], p[2], p[3], expected[0], expected[1], expected[2], expected[3]);
		fail(why);
	}
}

void draw_premultiplied(void* image, ovg_ctx_cb* cb, rvg_t* vg, int w, int h)
{
	cb->set_source_color(vg, 0xff604020u); // OVG packs RGBA(32, 64, 96, 255) as AABBGGRR.
	cb->rectangle(vg, right, top, image_size, image_size);
	cb->fill(vg);

	// The general VGUI_IMAGE path uses straight-alpha blending. The upload
	// already stores premultiplied RGB, so record that blend mode explicitly.
	gem_info_t state{};
	state.blendMode = blendMode_e::normal_prem;
	state.flags = depth_stencil_State::d_stenciltest_enable;
	const auto ortho = glm::ortho(0.0f, static_cast<float>(w), 0.0f, static_cast<float>(h), -1.0f, 1.0f);
	cb->set_geom_state(vg, &state, &ortho);

	// Shift by half a pixel so offsets 8, 16 and 24 land exactly at 1/4,
	// 1/2 and 3/4, respectively, in the 32-pixel image's normalized UVs.
	constexpr float uv[]{0, 0, 1, 0, 1, 1, 0, 1};
	constexpr uint32_t white[]{0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
	constexpr uint16_t indices[]{0, 1, 2, 0, 2, 3};
	constexpr float y0 = top + 0.5f, y1 = y0 + image_size;
	for (int x : {left, right})
	{
		const float x0 = x + 0.5f, x1 = x0 + image_size;
		const float xy[]{x0, y0, x1, y0, x1, y1, x0, y1};
		cb->add_geometry(vg, static_cast<vg_image_t*>(image), xy, 2 * sizeof(float),
			white, sizeof(uint32_t), uv, 2 * sizeof(float), 4, indices, 6, sizeof(uint16_t), 1);
	}
}

void check_offscreen(app_mgr& app, vgpu_ctx_t* ctx, ovg_ctx_cb* cb, const vgpu_uploaded_texture& texture)
{
	auto* ui = vgui_create(nullptr, 16.0f);
	require(ui, "create offscreen UI");
	ovg_texture_t binding{};
	// This is the same registration used by vgui_sdl3_texture_create_native.
	require(vgpu_texture_init_native(ctx, &binding, texture.get(ctx), 2, 2,
		SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM) && binding.image.id,
		"register checked upload through the native bridge");

	vgui_render_target_desc desc{};
	vgui_render_target_desc_default(&desc);
	desc.width = width;
	desc.height = height;
	desc.sample_count = 1;
	desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	auto* target = vgui_render_target_create(ui, ctx, cb, &desc);
	if (!target) fail(vgui_render_target_last_error(nullptr));
	ovg_draw_data_t frame{};
	if (!vgui_render_target_record(target, draw_premultiplied, &binding.image, &frame))
		fail(vgui_render_target_last_error(target));
	require(frame.fbo && frame.fbo->color_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
		"offscreen target has native RGBA byte order");
	require(vgpu_render_offscreen_checked(ctx, &frame) == vgpu_frame_result::complete,
		"checked offscreen frame completed");
	const auto bytes = download(app.device, vgui_render_target_native_texture(target));

	constexpr pixel tl{231, 45, 11, 255}, tr{11, 102, 43, 128};
	constexpr pixel bl{18, 80, 184, 200}, br{0, 0, 0, 0};
	expect_pixel(bytes, left + 8, top + 8, tl, "top-left opaque texel center");
	expect_pixel(bytes, left + 24, top + 8, tr, "top-right premultiplied texel center and alpha");
	expect_pixel(bytes, left + 8, top + 24, bl, "bottom-left texel center and distinct alpha");
	expect_pixel(bytes, left + 24, top + 24, br, "bottom-right hidden RGB cleared");
	expect_pixel(bytes, left + 30, top + 2, tr, "top and right edges clamp");
	expect_pixel(bytes, left + 2, top + 30, bl, "bottom and left edges clamp");
	expect_pixel(bytes, left + 16, top + 24, {9, 40, 92, 100}, "linear midpoint preserves independent alpha");
	expect_pixel(bytes, right + 24, top + 24, {32, 64, 96, 255}, "transparent texel preserves colored background");
	// Midpoint source RGB + (1 - 100/255) * background RGB.
	expect_pixel(bytes, right + 16, top + 24, {28, 79, 150, 255},
		"premultiplied linear midpoint on nonblack background", 1);

	require(vgui_render_target_try_destroy(target), "destroy offscreen target after confirmed idle");
	vgpu_texture_fini_native(ctx, &binding);
	require(!binding.image.id, "detach native registration while context and token are alive");
	vgui_destroy(ui);
}

} // namespace

int main()
{
	app_mgr app;
	if (!SDL_GPUSupportsShaderFormats(SDL_GPU_SHADERFORMAT_SPIRV, "vulkan"))
	{
		std::fprintf(stderr, "SKIP: no SDL Vulkan runtime (%s)\n", SDL_GetError());
		return 77;
	}
	init_vulkan(app);
	auto* window = app.create("Checked RGBA8 upload", 240, 140, 0, true);
	require(window && window->window && app.vgctx, "create real managed window");
	auto* sibling = create_rgba_context(app.vgdev);
	auto* cb = new_ctx_cb();
	require(sibling && cb, "create same-device offscreen context and recording callbacks");

	constexpr auto invalid = vgpu_upload_error::invalid;
	expect_upload_error(vgpu_upload_rgba8(app.vgctx, 0, 2, {}), invalid, "reject zero extent");
	expect_upload_error(vgpu_upload_rgba8(app.vgctx, 2, 2, std::span{image_rgba}.first<15>()),
		invalid, "reject short byte span");
	constexpr std::array<uint8_t, 17> extra{};
	expect_upload_error(vgpu_upload_rgba8(app.vgctx, 2, 2, extra), invalid, "reject trailing bytes");
	static constexpr std::array<uint8_t, 4097 * 4> oversized{};
	expect_upload_error(vgpu_upload_rgba8(app.vgctx, 4097, 1, oversized), invalid, "reject over-limit width");
	expect_upload_error(vgpu_upload_rgba8(app.vgctx, 1, 4097, oversized), invalid, "reject over-limit height");
	const auto at_limit = std::span{oversized}.first<4096 * 4>();
	require(vgpu_upload_rgba8(app.vgctx, 4096, 1, at_limit).has_value(), "admit the exact width limit");
	require(vgpu_upload_rgba8(app.vgctx, 1, 4096, at_limit).has_value(), "admit the exact height limit");

	vgpu_uploaded_texture resident;
	require(!resident.get(app.vgctx), "default token is empty");
	auto warmup = vgpu_upload_rgba8(app.vgctx, 1, 1, warmup_rgba);
	require(warmup && warmup->get(app.vgctx), "checked upload of window sample");
	resident = std::move(*warmup);
	require(!warmup->get(app.vgctx) && resident.get(app.vgctx), "move assignment empties its source");
	present_and_check_busy(app, *window, cb, sibling, resident);

	// Upload at the next frame boundary, without waiting for the preceding
	// window fence or draining the device in between.
	auto uploaded = vgpu_upload_rgba8(app.vgctx, 2, 2, image_rgba);
	require(uploaded && uploaded->get(app.vgctx), "checked upload after present");
	auto* const handle = uploaded->get(app.vgctx);
	vgpu_uploaded_texture moved(std::move(*uploaded));
	require(!uploaded->get(app.vgctx) && moved.get(app.vgctx) == handle, "move construction preserves the handle");
	resident = std::move(moved); // Replaces an unregistered, possibly still in-flight texture.
	require(!moved.get(app.vgctx) && resident.get(sibling) == handle,
		"move replacement preserves the same-device borrow");
	check_offscreen(app, sibling, cb, resident);
	vgpu_destroy_context(sibling);
	sibling = create_rgba_context(app.vgdev);
	require(sibling && resident.get(sibling) == handle, "context replacement preserves the same-device borrow");
	check_offscreen(app, sibling, cb, resident);
	free_ctx_cb(cb);

	// Keep both app managers alive until both GPU owners have shut down: the
	// manager's destructor also quits process-wide SDL.
	app_mgr other;
	init_vulkan(other);
	other.vgctx = create_rgba_context(other.vgdev);
	require(other.vgctx && other.device != app.device, "create a distinct managed Vulkan context");
	require(resident.get(app.vgctx) && !resident.get(other.vgctx), "live token rejects a different device");
	auto independent = vgpu_upload_rgba8(other.vgctx, 1, 1, warmup_rgba);
	require(independent && independent->get(other.vgctx) && !independent->get(app.vgctx),
		"independent token borrows only on its own device");

	require(app.prepare_gpu_retirement(), "confirm idle before retiring first GPU owner");
	require(!resident.get(app.vgctx), "retired owner no longer lends its texture");
	vgpu_destroy_context(sibling);
	app.shutdown();
	require(!app.device && !app.vgdev && !app.vgctx, "first GPU owner has shut down");
	require(!resident.get(other.vgctx) && independent->get(other.vgctx), "retired token is empty on a live device");
	resident.reset();
	resident.reset();
	independent->reset();
	independent->reset();
	require(!independent->get(other.vgctx), "live token reset is empty and repeatable");
	require(other.prepare_gpu_retirement(), "confirm idle before retiring second GPU owner");
	other.shutdown();
	std::puts("PASS: checked Vulkan upload, present, native RGBA sampling and token retirement");
}
