// GPU readback regression for COLR through OVG's production text path.
#include <glm/glm.hpp>
#include "ovg.h"
#include "ovg_fonts.h"
#include "ovg_renderer_sdl3.h"
#include "gpu_test_util.h"

#include <hb-ot.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr int width = 704, height = 464;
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
    ovg_device_t* device = nullptr;
    ovg_ctx_t* renderer = nullptr;
    vg_fbo_t fbo{};

    ~offscreen() {
        if (renderer) ovg_wait_idle(renderer);
        if (fbo.ctx) free_vgfbo_sdl3(&fbo);
        if (renderer) free_ovgctx_sdl3(renderer);
        if (device) free_sdl3gpu_device(device);
        if (gpu) SDL_DestroyGPUDevice(gpu);
        SDL_Quit();
    }
};

struct drawing {
    ovg_ctx_cb* cb = new_ctx_cb();
    rvg_t* vg = cb ? cb->new_rvg(cb->ac) : nullptr;

    ~drawing() {
        if (vg) cb->destroy_rvg(vg);
        if (cb) free_ctx_cb(cb);
    }
};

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

int check_pixels(font_familys_t* family)
{
    offscreen target;
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::printf("SKIP SDL video: %s\n", SDL_GetError());
        return 77;
    }
    target.gpu = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV, false, "vulkan");
    if (!target.gpu) {
        std::printf("SKIP Vulkan device: %s\n", SDL_GetError());
        return 77;
    }
    target.device = new_sdl3gpu_device(target.gpu);
    if (target.device) target.renderer = new_ovgctx_sdl3(target.device,
        SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT, SDL_GPU_SAMPLECOUNT_1);
    if (target.renderer) target.fbo = new_vgfbo_sdl3(target.renderer, width, height);
    auto* texture = target.fbo.ctx ? ovg_fbo_color_texture(&target.fbo) : nullptr;
    drawing draw;
    if (!texture || !draw.vg) {
        std::fprintf(stderr, "Unable to initialize offscreen OVG renderer: %s\n", SDL_GetError());
        return 2;
    }
    draw.vg->width = width;
    draw.vg->height = height;
    std::printf("OVG SDL3/%s: offscreen RGBA8, %dx%d\n", SDL_GetGPUDeviceDriver(target.gpu), width, height);

    std::vector<uint32_t> pixels;
    const auto render = [&](const char* utf8, int size, int right = width) {
        draw.cb->clear(draw.vg);
        draw.cb->reset_clip(draw.vg, 1);
        ivec4 clip{0, 0, right, height};
        if (right != width) draw.cb->set_clip_rect(draw.vg, &clip);
        text_st_t text{};
        text.pos = {text_x, text_y};
        text.size = {width - text_x, height - text_y};
        text.text = utf8;
        text.text_len = -1;
        text_style_t style{};
        style.family = family;
        style.fontsize = static_cast<float>(size);
        style.color = body_color;
        text_box_rt box{};
        box.baseline = size;
        draw.cb->add_text(draw.vg, &text, &style, &box);
        auto data = get_draw_list(draw.vg);
        data.fbo = &target.fbo;
        ovg_render_frame(target.renderer, &data, 1);
        ovg_wait_idle(target.renderer);
        return download_texture(target.gpu, texture, width, height, pixels);
    };

    bool ok = true;
    std::vector<uint32_t> unclipped;
    auto pixel_at_overlap = [&] { return sample_ink(pixels, large_px, 760, 70); };
    bool overlap_has_a = false;
    for (int size : {small_px, large_px}) {
        for (const auto& item : specimens) {
            if (!render(item.utf8, size)) {
                std::fprintf(stderr, "Framebuffer readback failed: %s\n", SDL_GetError());
                return 2;
            }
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

    if (!render("A" "\xf0\x9f\x98\x80", large_px)) return 2;
    const auto overlap = pixel_at_overlap();
    const bool a_survives = sample_ink(pixels, large_px, 200, 100) == body_color;
    const bool order_ok = a_survives && overlap_has_a && overlap == rgba(255, 0, 0);
    std::printf("%s COLRv1 drawn after overlapping A: pixel=%08x A-control=%d A-survives=%d\n",
        order_ok ? "PASS" : "FAIL", overlap, overlap_has_a, a_survives);
    return ok && clip_ok && order_ok ? 0 : 1;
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
    return check_pixels(family.get());
}
