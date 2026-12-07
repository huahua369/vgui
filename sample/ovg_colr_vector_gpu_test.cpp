// O2.3: Exercise the actual SDL3/Vulkan submission, not the command observer.
#include <glm/glm.hpp>
#include "ovg.h"
#include "ovg_color_glyph.h"
#include "ovg_colr.h"
#include "ovg_colr_sdl3.h"
#include "ovg_fonts.h"
#ifdef TEST_VGUI_SDL3
#include <vgui/backend/vgui_renderer_sdl3.h>
#else
#include "ovg_renderer_sdl3.h"
#endif
#include "gpu_test_util.h"
#include "vulkan_test_device.h"

#include <hb-ot.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

constexpr char v0[] = "\xf0\x9f\x98\x83", v1[] = "\xf0\x9f\x98\x84";
constexpr auto format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
#ifdef TEST_VGUI_SDL3
constexpr const char* backend = "VGUI";
using device_t = vgpu_device_t;
using renderer_t = vgpu_ctx_t;
constexpr auto destroy_fbo = vgpu_destroy_fbo;
constexpr auto color_texture = vgpu_fbo_color_texture;
constexpr auto render_colr = vgpu_colr_render_sdl3;
constexpr auto target_eligible = vgpu_colr_target_eligible;
#else
constexpr const char* backend = "OVG";
using device_t = ovg_device_t;
using renderer_t = ovg_ctx_t;
constexpr auto destroy_fbo = free_vgfbo_sdl3;
constexpr auto color_texture = ovg_fbo_color_texture;
constexpr auto render_colr = ovg_colr_render_sdl3;
constexpr auto target_eligible = ovg_colr_target_eligible;
#endif

int failures = 0;

bool check(bool ok, const char* label, const char* detail)
{
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL %s / %s: %s\n", backend, label, detail);
    }
    return ok;
}

struct frame {
    int width = 0, height = 0;
    std::vector<uint32_t> pixels;
    uint32_t at(int x, int y) const { return pixels[static_cast<size_t>(y) * width + x]; }
};

bool pixel(const frame& f, const char* label, int x, int y, uint32_t expected, int tol = 0)
{
    if (!check(x >= 0 && y >= 0 && x < f.width && y < f.height && !f.pixels.empty(), label, "sample in readback bounds"))
        return false;
    const uint32_t actual = f.at(x,y);
    for (int i = 0; i != 32; i += 8) {
        if (std::abs(int((actual >> i) & 255) - int((expected >> i) & 255)) > tol) {
            ++failures;
            std::fprintf(stderr, "FAIL %s / %s: (%d,%d) ABGR=%08x expected=%08x tolerance=%d\n",
                backend, label, x, y, actual, expected, tol);
            return false;
        }
    }
    return true;
}

struct fixture {
    std::unique_ptr<font_cache_cx, decltype(&free_font_cache)> cache{new_font_cache(), free_font_cache};
    std::vector<unsigned char> bytes;
    font_familys_t* family = nullptr;

    explicit fixture(const char* filename) {
        std::ifstream file(std::string(OVG_COLR_FIXTURE_DIR) + "/" + filename, std::ios::binary | std::ios::ate);
        const std::streamoff n = file.tellg();
        if (!cache || n <= 0 || n > (std::numeric_limits<long>::max)()) return;
        bytes.resize(static_cast<size_t>(n));
        if (file.seekg(0).read(reinterpret_cast<char*>(bytes.data()), n) &&
            load_font_from_memory(cache.get(), bytes.data(), static_cast<long>(n), "ColrGpuFixture"))
            family = new_font_family(cache.get(), "ColrGpuFixture", nullptr);
    }
    ~fixture() { if (family) delete_font_family(family); }
    bool valid() const { return family && family->count == 1; }
    size_t tile_bytes() const { return cache->color_tile_budget->cpu_bytes.load(); }
};

struct scene {
    ovg_ctx_cb* cb;
    rvg_t* vg;

    void rect(float x, float y, float w, float h, uint32_t color) {
        cb->new_path(vg);
        cb->set_source_color(vg, color);
        cb->rectangle(vg, x, y, w, h);
        cb->fill(vg);
    }
    void text(const fixture& font, const char* utf8, int size, int x, int y, uint32_t color = 0xffffffffu,
        float lineheight = 0, int wrap = 0) {
        text_st_t t{};
        t.text = utf8;
        t.text_len = -1;
        t.pos = {x,y};
        text_style_t style{};
        style.family = font.family;
        style.fontsize = static_cast<float>(size);
        style.color = color;
        style.lineheight = lineheight;
        text_box_rt box{};
        box.baseline = size;
        box.word_wrap = wrap;
        cb->add_text(vg, &t, &style, &box);
    }
    void clip(int x, int y, int w, int h) {
        glm::ivec4 r(x,y,w,h);
        cb->set_clip_rect(vg, &r);
    }
    void unclip() {
        clip(0,0,-1,-1); // Reset scissor separately from the stencil bit.
        cb->reset_clip(vg, 1);
    }
};

struct probe {
    SDL_GPUDevice* gpu = nullptr;
    device_t* device = nullptr;
    renderer_t* renderer = nullptr;
    vg_fbo_t fbo{};
    ovg_ctx_cb* cb = new_ctx_cb();
    rvg_t* canvas = cb ? cb->new_rvg(cb->ac) : nullptr;
    unsigned sequence = 0;

    bool open() {
        if (!check(canvas && SDL_Init(SDL_INIT_VIDEO), "initialization", SDL_GetError())) return false;
        gpu = create_offscreen_vulkan_device(false);
        if (!check(gpu && std::string(SDL_GetGPUDeviceDriver(gpu)) == "vulkan", "Vulkan device", SDL_GetError()))
            return false;
#ifdef TEST_VGUI_SDL3
        device = vgpu_create_device(gpu);
        if (device) renderer = vgpu_create_context(device, format, SDL_GPU_TEXTUREFORMAT_INVALID, SDL_GPU_SAMPLECOUNT_1);
#else
        constexpr auto usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
        constexpr auto type = SDL_GPU_TEXTURETYPE_2D;
        const auto depth = SDL_GPUTextureSupportsFormat(gpu, SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT, type, usage)
            ? SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT : SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
        if (!check(SDL_GPUTextureSupportsFormat(gpu, depth, type, usage), "stencil device", SDL_GetError())) return false;
        device = new_sdl3gpu_device(gpu);
        if (device) renderer = new_ovgctx_sdl3(device, format, depth, SDL_GPU_SAMPLECOUNT_1);
#endif
        return check(renderer, "renderer creation", SDL_GetError());
    }

    ~probe() {
        if (gpu) SDL_WaitForGPUIdle(gpu);
        if (fbo.ctx) destroy_fbo(&fbo);
#ifdef TEST_VGUI_SDL3
        if (renderer) vgpu_destroy_context(renderer);
        if (device) vgpu_destroy_device(device);
#else
        if (renderer) free_ovgctx_sdl3(renderer);
        if (device) free_sdl3gpu_device(device);
#endif
        if (gpu) SDL_DestroyGPUDevice(gpu);
        SDL_Quit();
        if (canvas) cb->destroy_rvg(canvas);
        if (cb) free_ctx_cb(cb);
    }

    bool resize(int w, int h) {
        if (fbo.ctx && fbo.width == static_cast<unsigned>(w) && fbo.height == static_cast<unsigned>(h)) return true;
        if (!SDL_WaitForGPUIdle(gpu)) return false;
        if (fbo.ctx) destroy_fbo(&fbo);
#ifdef TEST_VGUI_SDL3
        fbo = vgpu_create_fbo(renderer, w, h, nullptr, 0, format, 1);
        fbo.clear = true;
#else
        fbo = new_vgfbo_sdl3(renderer, w, h);
#endif
        return color_texture(&fbo) != nullptr;
    }

    bool read(frame& out, int w, int h) {
        SDL_GPUTransferBufferCreateInfo info{};
        info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        info.size = static_cast<Uint32>(w*h*4);
        auto release = [this](SDL_GPUTransferBuffer* p) { SDL_ReleaseGPUTransferBuffer(gpu, p); };
        const std::unique_ptr<SDL_GPUTransferBuffer, decltype(release)> transfer(SDL_CreateGPUTransferBuffer(gpu, &info), release);
        if (!transfer) return false;
        auto* cmd = SDL_AcquireGPUCommandBuffer(gpu);
        if (!cmd) return false;
        auto* copy = SDL_BeginGPUCopyPass(cmd);
        if (!copy) { SDL_CancelGPUCommandBuffer(cmd); return false; }
        SDL_GPUTextureRegion source{};
        source.texture = color_texture(&fbo);
        source.w = w;
        source.h = h;
        source.d = 1;
        SDL_GPUTextureTransferInfo dest{};
        dest.transfer_buffer = transfer.get();
        SDL_DownloadFromGPUTexture(copy, &source, &dest);
        SDL_EndGPUCopyPass(copy);
        auto* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        if (!fence) return false;
        const bool ok = SDL_WaitForGPUFences(gpu, true, &fence, 1);
        SDL_ReleaseGPUFence(gpu, fence);
        if (!ok) return false;
        out.width = w;
        out.height = h;
        out.pixels.resize(static_cast<size_t>(w)*h);
        auto* mapped = static_cast<const uint8_t*>(SDL_MapGPUTransferBuffer(gpu, transfer.get(), false));
        if (!mapped) return false;
        for (auto& p : out.pixels) { p = rgba(mapped[0],mapped[1],mapped[2],mapped[3]); mapped += 4; }
        SDL_UnmapGPUTransferBuffer(gpu, transfer.get());
        return true;
    }

    bool render(const char* label, frame& out, const std::function<void(scene&)>& draw,
        bool srgb_bytes = true, const ovg_colr_test_options* opt = nullptr, int width = 900, int height = 520) {
        if (!check(resize(width,height) && target_eligible(&fbo,true), label, "compatible actual Vulkan attachment")) return false;
        canvas->width = width;
        canvas->height = height;
        struct request {
            ovg_ctx_cb* cb;
            const std::function<void(scene&)>& draw;
            uint32_t marker;
        } req{cb, draw, rgba(++sequence, 17, 239)};
        const ovg_colr_sdl3_observer observer{.options = opt}; // No inspect: submit on the actual renderer.
        render_colr(canvas, &fbo, srgb_bytes, [](void* user, rvg_t* vg) {
            const auto& r = *static_cast<request*>(user);
            scene s{r.cb, vg};
            s.unclip();
            s.rect(4,4,4,4,r.marker);
            r.draw(s);
        }, &req, opt ? &observer : nullptr);
        return check(read(out,width,height), label, "Vulkan readback submission and fence") &&
            pixel(out,label,6,6,req.marker); // A missing/stale submission never satisfies the case.
    }
};

// Align a fixture's independent local sample at a physical pixel center.
// Positive fixtures use these two table translations and the engine flips Y once.
constexpr glm::vec2 local_midpoint{550,250};
constexpr glm::vec2 local_equal_line{420,420};
constexpr glm::vec2 font_shift{44,66};
constexpr int pen_x = 36, pen_y = 24;

glm::vec2 place(glm::vec2 local, float size)
{
    return glm::vec2(pen_x,pen_y + size) + (local + font_shift) * glm::vec2(size/1000,-size/1000);
}

glm::mat3x2 align_sample(glm::mat3x2 m, glm::vec2 local, int size)
{
    const auto pos = m * glm::vec3(place(local,float(size)),1);
    m[2] += glm::floor(pos) + glm::vec2(.5f) - pos;
    return m;
}

void sample(const frame& f, const char* label, const glm::mat3x2& m, glm::vec2 local, int size,
    uint32_t color, int tol = 3)
{
    const auto pos = m * glm::vec3(place(local,float(size)),1);
    pixel(f,label,int(std::floor(pos.x)),int(std::floor(pos.y)),color,tol);
}

void check_gradient_pixels(probe& p)
{
    using fixture_kind = ovg_colr_pixel_fixture;
    constexpr int size = 400;
    constexpr auto white_linear_mid = 188;
    // At 400px this matrix separates the two probes by exactly (82,64)
    // physical pixels, so aligning the midpoint also centers the t=0 probe.
    const auto affine = align_sample(glm::mat3x2({1.25f,.25f},{.25f,.75f},{46,20}), local_midpoint, size);
    for (auto [file, variant, midpoint] : {
        std::tuple{"gpu-opaque.ttf", fixture_kind::opaque, rgba(white_linear_mid,white_linear_mid,white_linear_mid)},
        std::tuple{"gpu-alpha.ttf", fixture_kind::alpha, rgba(117,117,117,192)},
        std::tuple{"gpu-transparent.ttf", fixture_kind::transparent, rgba(128,0,0,128)}}) {
        fixture font(file);
        if (!check(font.valid(),file,"register fixed GPU font")) continue;
        ovg_colr_result actual{};
        const ovg_colr_test_options opts{.exact_font = font.bytes, .gid = 4, .result = &actual, .pixel_fixture = variant};
        const auto render_one = [&](frame& out, bool green = false, int w = 900, int h = 520) {
            return p.render(file,out,[&](scene& s) {
                if (green) s.rect(12,12,float(w-12),float(h-12),rgba(0,255,0));
                s.cb->set_matrix(s.vg,&affine);
                s.text(font,v1,size,pen_x,pen_y);
            },true,&opts,w,h) && check(actual == ovg_colr_result::published,file,"actual submission selected vector route");
        };
        frame base;
        if (!render_one(base)) continue;
        sample(base,file,affine,local_midpoint,size,midpoint);
        sample(base,file,affine,local_equal_line,size,variant == fixture_kind::transparent ? rgba(255,0,0) : rgba(0,0,0));
        sample(base,"quadratic counter remains transparent",affine,{510,340},size,0,0);
        sample(base,"outside bounded outline",affine,{340,330},size,0,0);
        check(font.tile_bytes() == 0,file,"large vector body did not generate an O1 tile");
        if (variant == fixture_kind::opaque) {
            // t=1/15 and t=.3, encoded from linear light. The first probe
            // would be outside a straight chord; the second has winding -2.
            sample(base,"inside the quadratic bulge",affine,{370,330},size,rgba(73,73,73));
            sample(base,"same-direction contours remain filled",affine,{600,420},size,rgba(149,149,149));
            frame resized;
            if (render_one(resized,false,1160,700)) {
                size_t differing = 0;
                // Interior points away from tessellation edges conflict with any
                // accidental normalization by the changing framebuffer size.
                const glm::ivec2 center(glm::floor(affine * glm::vec3(place(local_midpoint,size),1)));
                for (int y = center.y - 4; y <= center.y + 4; ++y)
                    for (int x = center.x - 6; x <= center.x + 6; ++x) {
                        const auto a = base.at(x,y), b = resized.at(x,y);
                        if ((a >> 24) != 255 || (b >> 24) != 255 ||
                            std::abs(int(a&255)-int(b&255)) > 1 ||
                            std::abs(int((a>>8)&255)-int((b>>8)&255)) > 1 ||
                            std::abs(int((a>>16)&255)-int((b>>16)&255)) > 1)
                            ++differing;
                    }
                check(differing == 0,"resized target","opaque interior patch is stable for 900x520 and 1160x700");
                sample(resized,"resized target",affine,local_midpoint,size,midpoint);
            }
        } else if (variant == fixture_kind::transparent) {
            frame green;
            if (render_one(green,true)) sample(green,"transparent blue over green",affine,local_midpoint,size,rgba(128,127,0));
        }
    }
}

void check_scales(probe& p)
{
    constexpr auto file = "gpu-alpha.ttf";
    fixture font(file);
    if (!check(font.valid(),file,"register DPI fixture")) return;
    for (int dpi : {1,2}) for (int size : {12,32,64,400}) {
        auto label = "scale " + std::to_string(dpi) + "x, " + std::to_string(size) + "px";
        auto m = align_sample(glm::mat3x2({float(dpi),0},{0,float(dpi)},{0,0}),local_midpoint,size);
        ovg_colr_result route{};
        const ovg_colr_test_options opts{.exact_font = font.bytes, .gid = 4,
            .result = &route, .pixel_fixture = ovg_colr_pixel_fixture::alpha};
        frame f;
        if (!p.render(label.c_str(),f,[&](scene& s) {
            s.cb->set_matrix(s.vg,&m);
            s.text(font,v1,size,pen_x,pen_y);
        },true,&opts,480*dpi,440*dpi)) continue;
        check(route == ovg_colr_result::published,label.c_str(),"small and large glyphs use the vector path");
        sample(f,label.c_str(),m,local_midpoint,size,rgba(117,117,117,192));
    }
}

void check_clip(probe& p, const fixture& font)
{
    // Same curved area has an opaque red background in this fixture. The
    // hole shows the earlier red layer, not a cleared pixel.
    constexpr int size = 400;
    constexpr auto name = "external clipping and following draw";
    constexpr int edge_x = 252;
    const auto sentinel = rgba(100,204,17);
    const auto draw = [&](scene& s) { s.text(font,v1,size,pen_x,pen_y); };
    ovg_colr_result route{};
    unsigned layers = 0;
    // Observe routing without overriding the stock fixture's authorization
    // or intercepting the renderer submission.
    const ovg_colr_test_options opts{.result = &route, .collected_layers = &layers};
    const auto render_vector = [&](const char* label, frame& out, const auto& paint) {
        return p.render(label,out,paint,true,&opts) &&
            check(route == ovg_colr_result::published && layers == 2,label,"clipping case drew both O2 layers");
    };
    frame baseline;
    if (!render_vector("multilayer baseline",baseline,draw)) return;
    const glm::mat3x2 identity(1);
    sample(baseline,"hole shows earlier red layer",identity,{510,340},size,rgba(255,0,0),0);
    sample(baseline,"later gradient overlays red",identity,local_midpoint,size,rgba(128,64,192),3);
    frame scissor;
    if (render_vector(name,scissor,[&](scene& s) {
        s.clip(16,40,edge_x-16,408);
        draw(s);
        s.rect(244,74,20,12,sentinel); // Cross the still-active scissor.
        s.unclip();
        s.rect(425,285,22,22,rgba(7,181,233));
    })) {
        pixel(scissor,name,235,286,baseline.at(235,286));
        check((baseline.at(235,286)&0xffffffu) != (rgba(255,0,0)&0xffffffu),name,"inside scissor samples the accent, not just solid backdrop");
        check((baseline.at(270,286)>>24) == 255,name,"negative scissor point has unclipped ink");
        pixel(scissor,name,270,286,0);
        pixel(scissor,name,247,80,sentinel);
        pixel(scissor,name,258,80,0);
        pixel(scissor,name,435,295,rgba(7,181,233));
    }
#ifndef TEST_VGUI_SDL3
    frame stencil;
    constexpr auto mask_name = "triangular stencil intersected with scissor";
    if (render_vector(mask_name,stencil,[&](scene& s) {
        s.cb->reset_clip(s.vg,0);
        s.cb->new_path(s.vg);
        s.cb->move_to(s.vg,178,172);
        s.cb->line_to(s.vg,315,172);
        s.cb->line_to(s.vg,178,386);
        s.cb->close_path(s.vg);
        s.cb->clip(s.vg);
        s.clip(178,172,edge_x - 178,214);
        draw(s);
        s.rect(192,185,12,12,sentinel);
        s.rect(219,296,30,10,sentinel); // Cross the triangle, wholly inside the scissor.
        s.unclip();
        s.rect(425,285,22,22,rgba(7,181,233));
    })) {
        // (226,290) is inside both; (246,304) fails only the triangle;
        // (269,223) fails only the scissor. All three have unclipped ink.
        pixel(stencil,mask_name,226,290,baseline.at(226,290));
        for (const auto q : {glm::ivec2{226,290}, {246,304}, {269,223}})
            check((baseline.at(q.x,q.y)>>24) == 255 && baseline.at(q.x,q.y) != rgba(255,0,0),
                mask_name,"three control points cover the unclipped gradient");
        pixel(stencil,mask_name,246,304,0);
        pixel(stencil,mask_name,269,223,0);
        pixel(stencil,mask_name,198,191,sentinel);
        pixel(stencil,mask_name,225,301,sentinel);
        pixel(stencil,mask_name,244,301,0);
        pixel(stencil,mask_name,435,295,rgba(7,181,233));
    }
#endif
}

#include "ovg_colr_gpu_fallback.h"
} // namespace

int main()
{
    probe p;
    if (!p.open()) return 1;
    std::printf("%s SDL GPU driver: %s\n",backend,SDL_GetGPUDeviceDriver(p.gpu));
    fixture primary("OvgColrFixture.ttf");
    if (!check(primary.valid(),"main fixture","register fixed two-layer TrueType font")) return 1;
    check_gradient_pixels(p);
    check_scales(p);
    check_clip(p,primary);
    check_fallback_pixels(p,primary);
    if (!failures) std::printf("PASS %s Vulkan COLR vector pixel acceptance\n",backend);
    return failures ? 1 : 0;
}
