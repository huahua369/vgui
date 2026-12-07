// GPU readback regression for COLR through OVG's production text path.
#include <glm/glm.hpp>
#include "ovg.h"
#include "ovg_fonts.h"
#include "ovg_color_glyph_sdl3.h"
#ifdef TEST_VGUI_SDL3
#include <vgui/backend/vgui_renderer_sdl3.h>
#include <vgui/vgui.h>
#else
#include "ovg_renderer_sdl3.h"
#endif
#include "gpu_test_util.h"
#include "vulkan_test_device.h"

#include <hb-ot.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr int width = 704, height = 464;
constexpr int target_height = height + 8; // Reserve a strip for a per-frame submission marker.
constexpr int small_px = 64, large_px = 400;
constexpr int text_x = 24, text_y = 16, clip_right = 244;
const uint32_t body_color = rgba(225, 193, 41);

struct specimen {
    const char* label;
    const char* utf8;
    hb_codepoint_t unicode;
    int colr_version; // -1 is a monochrome control from the same face.
    bool outline;
};

constexpr std::array specimens{
    specimen{"ordinary A", "A", 0x41, -1, true},
    specimen{"COLRv0", "\xf0\x9f\x98\x83", 0x1f603, 0, true},
    specimen{"COLRv1 / outline", "\xf0\x9f\x98\x80", 0x1f600, 1, true},
    specimen{"COLRv1 / no outline", "\xf0\x9f\x98\x84", 0x1f604, 1, false},
};

bool check_fixture(font_familys_t* family, const font_cache_cx& cache)
{
    if (!family || family->count != 1) return false;
    auto* font = family->familys[0]->font;
    auto* face = hb_font_get_face(font);
    const std::unique_ptr<hb_draw_funcs_t, decltype(&hb_draw_funcs_destroy)> outline(
        hb_draw_funcs_create(), hb_draw_funcs_destroy);
    hb_draw_funcs_set_move_to_func(outline.get(),
        [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, float, float, void*) {
            *static_cast<bool*>(data) = true;
        }, nullptr, nullptr);

    for (const auto& item : specimens) {
        hb_codepoint_t glyph = 0;
        if (!hb_font_get_nominal_glyph(font, item.unicode, &glyph) || !glyph) return false;
        const bool has_v1 = hb_ot_color_glyph_has_paint(face, glyph);
        const bool has_v0 = hb_ot_color_glyph_get_layers(face, glyph, 0, nullptr, nullptr) != 0;
        if (has_v1 != (item.colr_version == 1) || has_v0 != (item.colr_version == 0)) return false;
        bool has_outline = false;
        hb_font_set_scale(font, 1000, 1000);
        hb_font_draw_glyph(font, glyph, outline.get(), &has_outline);
        // A's advance is shorter than its ink, so the following glyph overlaps
        // it even in the production shaping path (which disables kerning).
        if (has_outline != item.outline ||
            hb_font_get_glyph_h_advance(font, glyph) != (item.colr_version < 0 ? 600 : 1000)) return false;
        // Compare visible glyph extents, not just the requested font sizes.
        if (item.colr_version >= 0) {
            for (int size : {small_px, large_px}) {
                hb_font_set_scale(font, size, size);
                hb_glyph_extents_t ink{};
                if (!hb_font_get_glyph_extents(font, glyph, &ink)) return false;
                const int extent = std::max(ink.width, -ink.height);
                if (extent <= 0 || (extent > cache.max_raster_size) != (size == large_px)) return false;
                std::printf("fixture %-20s %3d px, largest ink extent = %d\n", item.label, size, extent);
            }
        }
    }
    return true;
}

struct offscreen {
    SDL_GPUDevice* gpu = nullptr;
#ifdef TEST_VGUI_SDL3
    vgpu_device_t* device = nullptr;
    vgpu_ctx_t* renderer = nullptr;
    static constexpr const char* backend = "VGUI";
#else
    ovg_device_t* device = nullptr;
    ovg_ctx_t* renderer = nullptr;
    static constexpr const char* backend = "OVG";
#endif
    vg_fbo_t fbo{};
    SDL_GPUTransferBuffer* readback = nullptr;

    SDL_GPUTexture* create(SDL_GPUTextureFormat format, SDL_GPUTextureFormat depth) {
#ifdef TEST_VGUI_SDL3
        device = vgpu_create_device(gpu);
        if (device) renderer = vgpu_create_context(device, format, depth, SDL_GPU_SAMPLECOUNT_1);
        if (renderer) fbo = vgpu_create_fbo(renderer, width, target_height, nullptr, 0, format, 1);
        return fbo.ctx ? vgpu_fbo_color_texture(&fbo) : nullptr;
#else
        device = new_sdl3gpu_device(gpu);
        if (device) renderer = new_ovgctx_sdl3(device, format, depth, SDL_GPU_SAMPLECOUNT_1);
        if (renderer) fbo = new_vgfbo_sdl3(renderer, width, target_height);
        return fbo.ctx && fbo.depthStencilTex ? ovg_fbo_color_texture(&fbo) : nullptr;
#endif
    }

    void render(ovg_draw_data_t& data) {
        data.fbo = &fbo;
#ifdef TEST_VGUI_SDL3
        vgpu_render_frame(renderer, &data, 1);
#else
        ovg_render_frame(renderer, &data, 1);
#endif
    }

    void wait_idle() {
#ifdef TEST_VGUI_SDL3
        if (renderer) vgpu_wait_idle(renderer);
#else
        if (renderer) ovg_wait_idle(renderer);
#endif
    }

    ~offscreen() {
        wait_idle();
        if (readback) SDL_ReleaseGPUTransferBuffer(gpu, readback);
#ifdef TEST_VGUI_SDL3
        if (fbo.ctx) vgpu_destroy_fbo(&fbo);
        if (renderer) vgpu_destroy_context(renderer);
        if (device) vgpu_destroy_device(device);
#else
        if (fbo.ctx) free_vgfbo_sdl3(&fbo);
        if (renderer) free_ovgctx_sdl3(renderer);
        if (device) free_sdl3gpu_device(device);
#endif
        if (gpu) SDL_DestroyGPUDevice(gpu);
        SDL_Quit();
    }
};

bool gpu_failure(const char* stage)
{
    std::fprintf(stderr, "GPU probe %s failed: %s\n", stage, SDL_GetError());
    return false;
}

bool read_frame(const offscreen& target, SDL_GPUTexture* texture, std::vector<uint32_t>& pixels)
{
    auto* cmd = SDL_AcquireGPUCommandBuffer(target.gpu);
    if (!cmd) return gpu_failure("readback command acquisition");
    auto* copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy) {
        gpu_failure("readback copy pass");
        SDL_CancelGPUCommandBuffer(cmd);
        return false;
    }
    SDL_GPUTextureRegion src{};
    src.texture = texture;
    src.w = width;
    src.h = target_height;
    src.d = 1;
    SDL_GPUTextureTransferInfo dst{};
    dst.transfer_buffer = target.readback; // Zero pitches mean tightly packed rows.
    SDL_DownloadFromGPUTexture(copy, &src, &dst);
    SDL_EndGPUCopyPass(copy);
    auto* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!fence) return gpu_failure("readback submission");
    const bool waited = SDL_WaitForGPUFences(target.gpu, true, &fence, 1);
    if (!waited) gpu_failure("readback fence wait");
    SDL_ReleaseGPUFence(target.gpu, fence);
    if (!waited) return false;
    const auto* mapped = static_cast<const uint8_t*>(SDL_MapGPUTransferBuffer(target.gpu, target.readback, false));
    if (!mapped) return gpu_failure("readback mapping");
    pixels.resize(width * target_height);
    for (auto& pixel : pixels) {
        pixel = rgba(mapped[0], mapped[1], mapped[2], mapped[3]);
        mapped += 4;
    }
    SDL_UnmapGPUTransferBuffer(target.gpu, target.readback);
    return true;
}

struct drawing {
    ovg_ctx_cb* cb = new_ctx_cb();
    rvg_t* vg = cb ? cb->new_rvg(cb->ac) : nullptr;

    ~drawing() {
        if (vg) cb->destroy_rvg(vg);
        if (cb) free_ctx_cb(cb);
    }
};

#ifdef TEST_VGUI_SDL3
bool check_vgui_recording(font_familys_t* family)
{
    drawing draw;
    const std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ui(vgui_create(family, 16), vgui_destroy);
    if (!draw.vg || !ui) return false;
    draw.vg->width = width;
    draw.vg->height = height;
    vgui_context_set_size(ui.get(), width, height);
    auto* root = vgui_root(ui.get());
    vgui_widget_set_layout(root, VGUI_LAYOUT_ABSOLUTE);
    struct state {
        font_familys_t* family;
        const char* text;
        int calls = 0;
    } colored{family, "A"}, sibling{family, "A"};
    const auto paint = [](vgui_widget*, ovg_ctx_cb* cb, rvg_t* vg, float x, float y,
                          float, float, float, void* user) {
        auto& state = *static_cast<struct state*>(user);
        ++state.calls;
        text_st_t text{};
        text.pos = {x, y};
        text.text = state.text;
        text.text_len = -1;
        text_style_t style{};
        style.fontsize = large_px;
        style.color = body_color;
        style.family = state.family;
        text_box_rt box{};
        box.baseline = large_px;
        cb->add_text(vg, &text, &style, &box);
    };
    auto* first = vgui_widget_add(root, VGUI_CUSTOM, "");
    auto* second = vgui_widget_add(root, VGUI_CUSTOM, "");
    if (!first || !second) return false;
    vgui_widget_set_size(first, 400, height);
    vgui_widget_set_size(second, 180, height);
    vgui_widget_set_pos(second, 420, 0);
    vgui_custom_set_draw(first, paint, &colored);
    vgui_custom_set_draw(second, paint, &sibling);
    vgui_widget_set_recording_hint(first, 1);
    vgui_widget_set_recording_hint(second, 1);
    const auto frame = [&] {
        draw.cb->clear(draw.vg);
        vgui_draw(ui.get(), draw.cb, draw.vg);
    };
    frame();
    frame();
    const bool both_cached = colored.calls == 1 && sibling.calls == 1;
    colored.text = specimens[3].utf8;
    vgui_widget_invalidate_recording(first);
    frame();
    frame();
    const auto data = get_draw_list(draw.vg);
    const bool pass = both_cached && colored.calls == 3 && sibling.calls == 1 &&
        data.image_desc_count == 1 && data.image_desc[0]->idx == ovg_color_tile_tag;
    std::printf("%s VGUI redraws a hinted COLR widget without invalidating its recorded sibling (%d/%d)\n",
        pass ? "PASS" : "FAIL", colored.calls, sibling.calls);
    return pass;
}
#endif

std::shared_ptr<ovg_color_tile> make_probe_tile()
{
    auto tile = ovg_new_color_tile();
    tile->width = tile->height = tile->raster_size = 16;
    tile->budget = std::make_shared<ovg_color_tile_budget>();
    tile->pixels.resize(16 * 16);
    tile->budget->cpu_bytes = tile->pixels.size() * 4;
    return tile;
}

bool check_failed_submission(SDL_GPUDevice* device)
{
    auto tile = make_probe_tile();
    const size_t bytes = tile->pixels.size() * 4;
    auto& budget = *tile->budget;
    ovg_sdl3_color_tiles pool, next;
    auto* retired = ovg_sdl3_color_tiles::retirement::attach(device);
    if (!retired) return gpu_failure("fault probe retirement ledger");
    auto* cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!cmd) return gpu_failure("fault probe command acquisition");
    pool.prepare(device, cmd, retired, tile);
    SDL_GPUTextureSamplerBinding binding{};
    const bool encoded = pool.bind(tile.get(), binding) && binding.texture && budget.gpu_bytes == bytes;
    // Do not submit the copy. Fault-inject the adjacent renderer callback
    // result without trying to induce a device loss on the real GPU.
    const bool cancelled = SDL_CancelGPUCommandBuffer(cmd);
    pool.submitted(false);
    cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!cmd) {
        pool.close(device, retired);
        return gpu_failure("fault probe redraw acquisition");
    }
    pool.prepare(device, cmd, retired, tile);
    binding = {};
    const bool placeholder = pool.bind(tile.get(), binding) && !binding.texture && budget.upload_failures == 1;
    const bool cancelled_redraw = SDL_CancelGPUCommandBuffer(cmd);
    pool.submitted(false);
    pool.close(device, retired, false); // Inject a failed close-time idle wait.
    const bool charged = budget.gpu_bytes == bytes;
    next.collect(device, retired);
    const bool reclaimed = budget.gpu_bytes == 0;
    const bool pass = encoded && cancelled && cancelled_redraw && placeholder && charged && reclaimed;
    std::printf("%s unsubmitted upload stays a placeholder and retires after safe idle\n", pass ? "PASS" : "FAIL");
    return pass;
}

#ifndef TEST_VGUI_SDL3
bool check_device_teardown()
{
    std::unique_ptr<SDL_GPUDevice, decltype(&SDL_DestroyGPUDevice)> device(
        SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV, false, "vulkan"), SDL_DestroyGPUDevice);
    if (!device) return gpu_failure("retirement probe device creation");
    auto* gpu = device.get();
    auto* retired = ovg_sdl3_color_tiles::retirement::attach(gpu);
    if (!retired || retired != ovg_sdl3_color_tiles::retirement::attach(gpu))
        return gpu_failure("retirement probe shared ledger");
    auto tile = make_probe_tile();
    auto& budget = *tile->budget;
    const auto bytes = budget.cpu_bytes.load();
    ovg_sdl3_color_tiles first, replacement;
    const auto draw = [&](auto& pool, bool expect_bound) {
        auto* cmd = SDL_AcquireGPUCommandBuffer(gpu);
        if (!cmd) return gpu_failure("retirement probe command acquisition");
        pool.prepare(gpu, cmd, retired, tile);
        SDL_GPUTextureSamplerBinding binding{};
        const bool bound = pool.bind(tile.get(), binding) && (binding.texture != nullptr) == expect_bound;
        const bool submitted = SDL_SubmitGPUCommandBuffer(cmd);
        pool.submitted(submitted);
        return bound && submitted;
    };
    budget.gpu_limit = bytes;
    const bool exhausted = draw(first, true) && draw(replacement, false) && draw(replacement, false) &&
        budget.gpu_budget_misses == 1 && budget.upload_failures == 0;
    first.close(gpu, retired);
    const bool recovered = budget.gpu_bytes == 0 && draw(replacement, true) && budget.gpu_bytes == bytes;
    budget.gpu_limit = 2 * bytes;
    const bool duplicate = draw(first, true) && budget.gpu_bytes == 2 * bytes;
    first.close(gpu, retired, false);
    replacement.close(gpu, retired, false);
    retired->detach(gpu, false); // Inject a second idle failure, now at wrapper teardown.
    const bool charged = budget.gpu_bytes == 2 * bytes;
    // The tile and its font budget outlive the owning SDL device.
    device.reset();
    const bool pass = exhausted && recovered && duplicate && charged && budget.gpu_bytes == 0;
    std::printf("%s overlapping contexts recover budget; device teardown refunds both retired textures\n",
        pass ? "PASS" : "FAIL");
    return pass;
}
#endif

struct counts {
    int ink = 0, red = 0, green = 0, blue = 0, body = 0, white = 0;
    int right_of_clip = 0;
};

counts inspect(const std::vector<uint32_t>& pixels, int clip_right)
{
    counts result;
    for (size_t i = 0; i < pixels.size(); ++i) {
        const auto p = pixels[i];
        if ((p >> 24) == 0) continue;
        ++result.ink;
        if (i % width >= static_cast<size_t>(clip_right)) ++result.right_of_clip;
        if ((p >> 24) < 224) continue; // Ignore antialiased edges for color classification.
        const int r = p & 0xffu, g = (p >> 8) & 0xffu, b = (p >> 16) & 0xffu;
        if (r >= 140 && r >= g + 65 && r >= b + 65) ++result.red;
        if (g >= 140 && g >= r + 65 && g >= b + 65) ++result.green;
        if (b >= 140 && b >= r + 65 && b >= g + 65) ++result.blue;
        if (p == body_color) ++result.body;
        if (p == rgba(255, 255, 255)) ++result.white;
    }
    return result;
}

uint32_t sample_ink(const std::vector<uint32_t>& pixels, int size, int em_x, int em_y)
{
    const int x = text_x + em_x * size / 1000;
    const int y = text_y + size - em_y * size / 1000;
    return pixels[y * width + x];
}

bool check_ink_points(const std::vector<uint32_t>& pixels, int size, const specimen& item)
{
    const auto at = [&](int x, int y) { return sample_ink(pixels, size, x, y); };
    const auto red = rgba(255, 0, 0), green = rgba(0, 255, 0), blue = rgba(0, 0, 255);
    switch (item.unicode) {
    case 0x41: return at(200, 100) == body_color && at(500, 425) == 0;
    case 0x1f603: return at(200, 100) == red && at(500, 350) == blue;
    case 0x1f600: return at(200, 100) == red && at(800, 100) == blue && at(500, 320) == green;
    case 0x1f604: return at(200, 100) == green && at(675, 475) == blue;
    }
    return false;
}

bool near_pixel(uint32_t actual, uint32_t expected)
{
    for (int shift = 0; shift < 32; shift += 8) {
        const int a = (actual >> shift) & 0xffu, e = (expected >> shift) & 0xffu;
        if (a < e - 2 || a > e + 2) return false;
    }
    return true;
}

int check_pixels(font_cache_cx& cache, font_familys_t* family, font_familys_t* mixed_family)
{
    offscreen target;
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::printf("SKIP SDL video: %s\n", SDL_GetError());
        return 77;
    }
    target.gpu = create_offscreen_vulkan_device(false);
    if (!target.gpu) {
        std::printf("SKIP Vulkan device: %s\n", SDL_GetError());
        return 77;
    }
    constexpr auto color_format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    const auto supports = [&](SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage) {
        return SDL_GPUTextureSupportsFormat(target.gpu, format, SDL_GPU_TEXTURETYPE_2D, usage);
    };
    if (!supports(color_format, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET) ||
        !supports(SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER)) {
        std::puts("SKIP Vulkan device lacks required color formats");
        return 77;
    }
    auto depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
#ifndef TEST_VGUI_SDL3
    constexpr auto depth_usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    depth_format = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    if (!supports(depth_format, depth_usage)) depth_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
    if (!supports(depth_format, depth_usage)) {
        std::puts("SKIP Vulkan device lacks a depth-stencil format for OVG");
        return 77;
    }
#endif
    auto* texture = target.create(color_format, depth_format);
    drawing draw;
    if (!texture || !draw.vg) {
        std::fprintf(stderr, "Unable to initialize offscreen %s renderer: %s\n", target.backend, SDL_GetError());
        return 2;
    }
    SDL_GPUTransferBufferCreateInfo transfer{};
    transfer.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    transfer.size = width * target_height * sizeof(uint32_t);
    target.readback = SDL_CreateGPUTransferBuffer(target.gpu, &transfer);
    if (!target.readback) {
        gpu_failure("readback buffer creation");
        return 2;
    }
    draw.vg->width = width;
    draw.vg->height = target_height;
    std::printf("%s SDL3/%s: offscreen RGBA8, %dx%d\n", target.backend, SDL_GetGPUDeviceDriver(target.gpu),
        width, target_height);

    std::vector<uint32_t> pixels;
    uint8_t frame = 0;
    using glyph_layers = std::array<const void*, 2>; // nullptr for a vector layer.
    const auto render = [&](const char* utf8, int size, int right = width,
                            text_style_t style = {}, glyph_layers* layers = nullptr,
                            bool reset_font_cache = false, bool transformed = false,
                            bool stencil_clip = false, bool* recording_rejected = nullptr) {
        draw.cb->clear(draw.vg);
        draw.cb->reset_clip(draw.vg, 1);
        // ovg_render_frame returns void. Check a fresh marker in the rendered
        // frame so a failed submission (or stale readback) can't look like bad glyphs.
        const auto marker = rgba(++frame, 67, 123);
        draw.cb->save(draw.vg);
        draw.cb->new_path(draw.vg);
        draw.cb->set_source_color(draw.vg, marker);
        draw.cb->rectangle(draw.vg, 4, height + 2, 4, 4);
        draw.cb->fill(draw.vg);
        draw.cb->restore(draw.vg);
        if (stencil_clip) {
            draw.cb->reset_clip(draw.vg, 0);
            draw.cb->new_path(draw.vg);
            draw.cb->move_to(draw.vg, 145, 180);
            draw.cb->line_to(draw.vg, 270, 180);
            draw.cb->line_to(draw.vg, 145, 355);
            draw.cb->close_path(draw.vg);
            draw.cb->clip(draw.vg);
        }
        ivec4 clip{0, 0, right, height};
        if (right != width) draw.cb->set_clip_rect(draw.vg, &clip);
        text_st_t text{};
        text.pos = {text_x, text_y};
        text.size = {width - text_x, height - text_y};
        text.text = utf8;
        text.text_len = -1;
        if (!style.family) style.family = family;
        style.fontsize = static_cast<float>(size);
        if (!style.color) style.color = body_color;
        text_box_rt box{};
        box.baseline = size;
        if (layers) {
            // Two overlapping glyphs in ONE add_text call, not separately
            // ordered draws that bypass the run's atlas/vector batching.
            style.lineheight = 1;
            box.word_wrap = 2; // ICU line break (newline retained in the first segment).
        }
        const auto text_begin = layers ? get_draw_list(draw.vg).count : 0;
        if (transformed) {
            draw.cb->translate(draw.vg, 100, 22);
            draw.cb->scale(draw.vg, .75f, .75f);
        }
        if (recording_rejected) draw.cb->start_recording(draw.vg);
        draw.cb->add_text(draw.vg, &text, &style, &box);
        if (recording_rejected) {
            auto* rec = draw.cb->stop_recording(draw.vg, nullptr);
            *recording_rejected = rec == nullptr;
            if (rec) draw.cb->recording_destroy(rec);
        }
        auto data = get_draw_list(draw.vg);
        if (layers) {
            *layers = {};
            if (data.count == text_begin + layers->size()) {
                for (size_t i = 0; i < layers->size(); ++i) {
                    const auto& cmd = data.d[text_begin + i];
                    if (cmd.g.stype == DRAW_GEOM) (*layers)[i] = cmd.g.texture;
                }
            }
        }
        if (reset_font_cache) cache.clear_load(); // The frame must own its tile until submission.
        target.render(data);
        if (!SDL_WaitForGPUIdle(target.gpu)) return gpu_failure("render wait");
        if (!read_frame(target, texture, pixels)) return false;
        const auto actual_marker = pixels[(height + 4) * width + 6];
        if (actual_marker != marker) {
            std::fprintf(stderr, "GPU probe did not read the submitted OVG frame: marker=%08x expected=%08x\n",
                actual_marker, marker);
            return false;
        }
        pixels.resize(width * height);
        return true;
    };

    bool ok = check_failed_submission(target.gpu);
#ifdef TEST_VGUI_SDL3
    ok &= check_vgui_recording(family);
#else
    ok &= check_device_teardown();
#endif
    std::vector<uint32_t> unclipped;
    auto pixel_at_overlap = [&] { return sample_ink(pixels, large_px, 760, 70); };
    bool overlap_has_a = false;
    for (int size : {small_px, large_px}) {
        for (const auto& item : specimens) {
            if (!render(item.utf8, size)) return 2;
            const auto count = inspect(pixels, clip_right);
            if (size == large_px && item.unicode == 0x1f600) unclipped = pixels;
            if (size == large_px && item.unicode == 0x41) overlap_has_a = pixel_at_overlap() == body_color;
            const int min_ink = size * size / 100;
            const bool colors_ok = item.colr_version < 0
                ? count.body >= min_ink && !count.white && !count.red && !count.green && !count.blue
                : (!item.outline || count.red >= min_ink) &&
                  (item.colr_version == 0 || count.green >= min_ink) && count.blue >= min_ink && !count.body;
            const bool points_ok = check_ink_points(pixels, size, item);
            const bool pass = colors_ok && points_ok;
            std::printf("%s %-20s %3d px: ink=%d red=%d green=%d blue=%d body-tint=%d white=%d points=%d\n",
                pass ? "PASS" : "FAIL", item.label, size, count.ink, count.red, count.green, count.blue,
                count.body, count.white, points_ok);
            ok &= pass;
        }
    }

    if (!render(specimens[2].utf8, large_px, clip_right)) return 2;
    const auto clipped = inspect(pixels, clip_right);
    const auto wide = inspect(unclipped, clip_right);
    int changed_inside = 0;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < clip_right; ++x)
            changed_inside += pixels[y * width + x] != unclipped[y * width + x];
    const bool clip_ok = wide.right_of_clip && clipped.red > 0 && !clipped.right_of_clip && !changed_inside;
    std::printf("%s large COLRv1 clipped: red=%d outside=%d uncut-outside=%d changed-inside=%d\n",
        clip_ok ? "PASS" : "FAIL", clipped.red, clipped.right_of_clip, wide.right_of_clip, changed_inside);

    const auto green = rgba(0, 255, 0);
    if (!render(specimens[3].utf8, large_px, width, {}, nullptr, false, true)) return 2;
    const bool transformed = pixels[304 * width + 178] == green &&
        pixels[304 * width + 248] == green && pixels[376 * width + 104] == 0;
    std::printf("%s transformed COLRv1\n", transformed ? "PASS" : "FAIL");
    ok &= transformed;
#ifndef TEST_VGUI_SDL3
    if (!render(specimens[3].utf8, large_px, width, {}, nullptr, false, true, true)) return 2;
    const bool stencil_clipped = pixels[304 * width + 178] == green &&
        pixels[304 * width + 248] == 0;
    std::printf("%s triangular stencil clip\n", stencil_clipped ? "PASS" : "FAIL");
    ok &= stencil_clipped;
#endif

    if (!render("A" "\xf0\x9f\x98\x80", large_px)) return 2;
    const auto overlap = pixel_at_overlap();
    const bool a_survives = sample_ink(pixels, large_px, 200, 100) == body_color;
    const bool order_ok = a_survives && overlap_has_a && overlap == rgba(255, 0, 0);
    std::printf("%s COLRv1 drawn after overlapping A: pixel=%08x A-control=%d A-survives=%d\n",
        order_ok ? "PASS" : "FAIL", overlap, overlap_has_a, a_survives);

    // Palette colors keep their own alpha. For A, premultiplied 50%-opaque
    // body over opaque red adds (113,97,21) to the remaining red (127,0,0).
    // The hyphen is a legacy atlas glyph. Half-black isolates order/alpha
    // without depending on whether that shader premultiplies tinted RGB.
    const auto red = rgba(255, 0, 0);
    struct blend_case {
        const char* label;
        const char* plain;
        bool vector;
        int x, y;
        uint32_t tint, plain_pixel, plain_last_pixel;
    };
    const std::array blends{
        blend_case{"fallback atlas / A vector", "A", true, 200, 100,
            rgba(225, 193, 41, 128), rgba(113, 97, 21, 128), rgba(240, 97, 21)},
        blend_case{"fallback atlas / legacy hyphen atlas", "-", false, 200, 270,
            rgba(0, 0, 0, 128), rgba(0, 0, 0, 128), rgba(127, 0, 0)},
    };
    for (const auto& test : blends) {
        text_style_t style{};
        style.family = mixed_family;
        style.color = test.tint;
        const auto at = [&] { return sample_ink(pixels, large_px, test.x, test.y); };
        if (!render(test.plain, large_px, width, style)) return 2;
        const auto plain = at();
        if (!render(specimens[2].utf8, large_px, width, style)) return 2;
        const auto color = at();
        const auto color_last = std::string(test.plain) + '\n' + specimens[2].utf8;
        const auto plain_last = std::string(specimens[2].utf8) + '\n' + test.plain;
        glyph_layers color_last_layers{}, plain_last_layers{};
        if (!render(color_last.c_str(), large_px, width, style, &color_last_layers)) return 2;
        const auto over_plain = at();
        if (!render(plain_last.c_str(), large_px, width, style, &plain_last_layers)) return 2;
        const auto over_color = at();
        // Check the recorded submission order separately from pixel colors.
        // In particular, the atlas/atlas sample must use two distinct textures.
        const bool routes_ok = color_last_layers[1] &&
            color_last_layers[0] != color_last_layers[1] &&
            (color_last_layers[0] == nullptr) == test.vector &&
            plain_last_layers[0] == color_last_layers[1] && plain_last_layers[1] == color_last_layers[0];
        const bool inputs_ok = near_pixel(plain, test.plain_pixel) && near_pixel(color, red);
        const bool ordered = near_pixel(over_plain, red) && near_pixel(over_color, test.plain_last_pixel);
        const bool pass = routes_ok && inputs_ok && ordered;
        std::printf("%s %-36s: routes=%d inputs=%d ordered=%d plain=%08x COLR=%08x COLR-last=%08x plain-last=%08x\n",
            pass ? "PASS" : "FAIL", test.label, routes_ok, inputs_ok, ordered,
            plain, color, over_plain, over_color);
        ok &= pass;
    }

    text_style_t effects{};
    // Black has identical meaning for an outline and for a legacy color
    // atlas multiplied by the requested tint. It still catches accidental
    // replay of the colored body into the shadow/offset-stroke passes.
    effects.color_shadow = rgba(0, 0, 0);
    effects.shadow_pos = {20, 18};
    for (int size : {small_px, large_px}) {
        for (float stroke : {4.0f, -4.0f}) {
            effects.stroke = stroke;
            effects.color_stroke = stroke > 0 ? rgba(197, 43, 150) : rgba(0, 0, 0);
            if (!render(specimens[2].utf8, size, width, effects)) return 2;
            const auto shadow = pixels[(text_y + size + 10) * width + text_x + size / 4 + 20];
            const auto outline = pixels[(text_y + size - size / 2) * width + text_x + size / 10 - 2];
            const auto body = sample_ink(pixels, size, 200, 100);
            const bool pass = near_pixel(shadow, effects.color_shadow) &&
                near_pixel(outline, effects.color_stroke) && body == red;
            std::printf("%s COLRv1 %3d px effects, stroke=%+.0f: shadow=%08x outline=%08x body=%08x\n",
                pass ? "PASS" : "FAIL", size, stroke, shadow, outline, body);
            ok &= pass;
        }
    }
    auto& budget = *cache.color_tile_budget;
    const size_t previously_uploaded = budget.gpu_bytes.load();
    bool vector_recording_rejected = false, color_recording_rejected = false;
    if (!render(specimens[0].utf8, large_px, width, {}, nullptr, false, false, false,
                &vector_recording_rejected)) return 2;
    if (!render(specimens[3].utf8, large_px, width, {}, nullptr, true, false, false,
                &color_recording_rejected)) return 2;
    const bool recording_ok = !vector_recording_rejected && color_recording_rejected;
    std::printf("%s color-tile recording rejected; vector recording accepted\n", recording_ok ? "PASS" : "FAIL");
    const bool retained = check_ink_points(pixels, large_px, specimens[3]) &&
        budget.gpu_bytes > 0 && budget.gpu_bytes < previously_uploaded && budget.cpu_bytes > 0;
    draw.cb->clear(draw.vg);
    target.wait_idle();
    const bool released = budget.cpu_bytes == 0 && budget.gpu_bytes == 0;
    std::printf("%s font-cache reset with a queued tile: retained=%d released=%d\n",
        retained && released ? "PASS" : "FAIL", retained, released);

    const std::string path = std::string(VGUI_SOURCE_DIR) +
        "/sample/res/fonts/ovg-color-glyph-fixture/OvgColorGlyphFixture.ttf";
    const std::unique_ptr<font_familys_t, decltype(&delete_font_family)> reloaded(
        load_font_from_path(&cache, path.c_str(), "ColorReload")
            ? new_font_family(&cache, "ColorReload", nullptr) : nullptr, delete_font_family);
    if (!reloaded || reloaded->count != 1) return 2;
    text_style_t fallback{};
    fallback.family = reloaded.get();
    budget.cpu_limit = 12 * 1024; // The first glyph downscales before paint; the next cannot fit.
    if (!render(specimens[3].utf8, large_px, clip_right, fallback)) return 2;
    const auto reduced = inspect(pixels, clip_right);
    const bool downscaled = reduced.green > 0 && !reduced.right_of_clip &&
        sample_ink(pixels, large_px, 200, 100) == rgba(0, 255, 0) &&
        budget.cpu_bytes > 0 && budget.cpu_bytes <= budget.cpu_limit;
    const auto prior_rejections = budget.rejected.load();
    if (!render(specimens[2].utf8, large_px, clip_right, fallback)) return 2;
    const auto no_raster = inspect(pixels, clip_right);
    const bool raster_placeholder = no_raster.body > 0 && !no_raster.red && !no_raster.right_of_clip &&
        budget.rejected == prior_rejections + 1;
    budget.cpu_limit = 4 * 1024 * 1024;
    budget.gpu_limit = budget.gpu_bytes.load(); // Leave no capacity for a different tile.
    const auto prior_upload_failures = budget.upload_failures.load();
    const auto prior_gpu_misses = budget.gpu_budget_misses.load();
    if (!render(specimens[1].utf8, large_px, clip_right, fallback)) return 2;
    const auto no_upload = inspect(pixels, clip_right);
    const auto failed_upload_pixels = pixels;
    if (!render(specimens[1].utf8, large_px, clip_right, fallback)) return 2;
    const bool stable_placeholder = pixels == failed_upload_pixels &&
        budget.gpu_budget_misses == prior_gpu_misses + 1;
    budget.gpu_limit = 4 * 1024 * 1024;
    if (!render(specimens[1].utf8, large_px, clip_right, fallback)) return 2;
    const bool upload_placeholder = no_upload.white > 0 && !no_upload.red && !no_upload.right_of_clip &&
        budget.upload_failures == prior_upload_failures && stable_placeholder &&
        check_ink_points(pixels, large_px, specimens[1]) && !inspect(pixels, clip_right).right_of_clip;
    const bool budget_ok = downscaled && raster_placeholder && upload_placeholder;
    std::printf("%s constrained fallback: downscale=%d raster-placeholder=%d upload-placeholder=%d\n",
        budget_ok ? "PASS" : "FAIL", downscaled, raster_placeholder, upload_placeholder);
    cache.clear_load();
    const std::unique_ptr<font_familys_t, decltype(&delete_font_family)> smaller(
        load_font_from_path(&cache, path.c_str(), "ColorGpuDownscale")
            ? new_font_family(&cache, "ColorGpuDownscale", nullptr) : nullptr, delete_font_family);
    if (!smaller || smaller->count != 1) return 2;
    fallback.family = smaller.get();
    budget.gpu_limit = 64 * 1024;
    const auto failures_at_recovery = budget.upload_failures.load();
    if (!render(specimens[2].utf8, large_px, clip_right, fallback)) return 2;
    const auto small_upload = inspect(pixels, clip_right);
    const bool gpu_downscaled = small_upload.red > 0 && !small_upload.right_of_clip &&
        sample_ink(pixels, large_px, 200, 100) == red && budget.cpu_bytes > budget.gpu_limit &&
        budget.gpu_bytes > 0 && budget.gpu_bytes <= budget.gpu_limit &&
        budget.upload_failures == failures_at_recovery;
    std::printf("%s reduced GPU texture with full CPU raster\n", gpu_downscaled ? "PASS" : "FAIL");
    return ok && clip_ok && order_ok && retained && released && recording_ok &&
        budget_ok && gpu_downscaled ? 0 : 1;
}

} // namespace

int main()
{
    const std::unique_ptr<font_cache_cx, decltype(&free_font_cache)> cache(new_font_cache(), free_font_cache);
    const std::string path = std::string(VGUI_SOURCE_DIR) + "/sample/res/fonts/ovg-color-glyph-fixture/OvgColorGlyphFixture.ttf";
    const std::unique_ptr<font_familys_t, decltype(&delete_font_family)> family(
        cache && load_font_from_path(cache.get(), path.c_str(), "OvgColorGlyphFixture")
            ? new_font_family(cache.get(), "OvgColorGlyphFixture", nullptr) : nullptr, delete_font_family);
    if (!cache || !check_fixture(family.get(), *cache)) {
        std::fprintf(stderr, "Missing or incompatible COLR fixture: %s\n", path.c_str());
        return 2;
    }
    const std::string sans_path = std::string(VGUI_SOURCE_DIR) + "/sample/res/fonts/DejaVuSans.ttf";
    const std::unique_ptr<font_familys_t, decltype(&delete_font_family)> mixed_family(
        load_font_from_path(cache.get(), sans_path.c_str(), "ColorOrderSans")
            ? new_font_family(cache.get(), "OvgColorGlyphFixture,ColorOrderSans", nullptr) : nullptr,
        delete_font_family);
    if (!mixed_family || mixed_family->count != 2) {
        std::fprintf(stderr, "Missing order control font: %s\n", sans_path.c_str());
        return 2;
    }
    return check_pixels(*cache, family.get(), mixed_family.get());
}
